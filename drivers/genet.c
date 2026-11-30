#include "genet.h"
#include "uart.h"
#include "mmu.h"

// ---------------------------------------------------------------------------
// BCM2711 GENET v5 + BCM54213PE driver (see genet.h).
//
// The bring-up sequence follows U-Boot's drivers/net/bcmgenet.c (a polled,
// bare-metal-style driver known to work on the Pi 4); register layout, RX/TX
// ring indexing and the RGMII mode follow Linux's bcmgenet (and Circle's port
// of it). Everything is UART-logged because none of it runs under QEMU.
//
// Ring model (one ring per direction: queue 16, the "default" ring, using all
// 256 hardware descriptors):
//   - each descriptor is 3 words IN THE CONTROLLER'S REGISTER SPACE: length +
//     status, buffer address low, buffer address high. No descriptor memory in
//     RAM, so only the packet buffers need cache maintenance.
//   - RX: the MAC fills buffers and advances RDMA_PROD_INDEX; we consume in
//     order and hand them back by advancing RDMA_CONS_INDEX. The buffers are
//     permanently attached to their descriptors (we copy nothing on RX).
//   - TX: we fill a descriptor and advance TDMA_PROD_INDEX; the MAC advances
//     TDMA_CONS_INDEX as frames leave. Both indices are free-running 16-bit.
//
// Buffers are ordinary cached RAM, cache-line (64 B) aligned so no unrelated
// data shares their lines: TX buffers are cleaned before the DMA reads them, RX
// buffers invalidated before the CPU reads what the DMA wrote. The GENET sits
// on the ARM side of the SoC, so it DMAs to plain physical addresses (no
// VideoCore 0xC0000000 bus alias, unlike the mailbox/framebuffer).
// ---------------------------------------------------------------------------

#define GENET_BASE   0xFD580000UL          // low-peripheral mode ARM address

#define RD(off)      (*(volatile uint32_t *)(GENET_BASE + (off)))
#define WR(off, v)   (*(volatile uint32_t *)(GENET_BASE + (off)) = (uint32_t)(v))

// --- system / ext / interrupt / rbuf blocks ---------------------------------
#define SYS_REV_CTRL          0x0000
#define SYS_PORT_CTRL         0x0004
#define  PORT_MODE_EXT_GPHY   3
#define SYS_RBUF_FLUSH_CTRL   0x0008
#define SYS_TBUF_FLUSH_CTRL   0x000C

#define EXT_RGMII_OOB_CTRL    0x008C
#define  RGMII_LINK           (1u << 4)
#define  OOB_DISABLE          (1u << 5)
#define  RGMII_MODE_EN        (1u << 6)
#define  ID_MODE_DIS          (1u << 16)

#define INTRL2_0              0x0200
#define INTRL2_1              0x0240
#define  INTRL2_CPU_CLEAR     0x08
#define  INTRL2_CPU_MASK_SET  0x10

#define RBUF_CTRL             0x0300
#define  RBUF_64B_EN          (1u << 0)    // prepend a 64-byte receive status block
#define  RBUF_ALIGN_2B        (1u << 1)    // 2 pad bytes so the IP header is 4-aligned
#define RBUF_OVFL_CNT         0x0394       // v3+: RX buffer overflow counter
#define RBUF_ERR_CNT          0x0398       // v3+: RX buffer error counter
#define RBUF_TBUF_SIZE_CTRL   0x03B4
#define TBUF_CTRL             0x0600       // v4/v5 tbuf_offset 0x600 (Linux hw_params_v4)
#define  TBUF_64B_EN          (1u << 0)    // expect a 64-byte TX status block

// --- UniMAC -----------------------------------------------------------------
#define UMAC_CMD              0x0808
#define  CMD_TX_EN            (1u << 0)
#define  CMD_RX_EN            (1u << 1)
#define  CMD_SPEED_SHIFT      2
#define  CMD_SPEED_MASK       3
#define  CMD_SPEED_10         0
#define  CMD_SPEED_100        1
#define  CMD_SPEED_1000       2
#define  CMD_PROMISC          (1u << 4)
#define  CMD_RX_PAUSE_IGNORE  (1u << 8)
#define  CMD_HD_EN            (1u << 10)
#define  CMD_SW_RESET         (1u << 13)
#define  CMD_LCL_LOOP_EN      (1u << 15)
#define  CMD_TX_PAUSE_IGNORE  (1u << 28)
#define UMAC_MAC0             0x080C
#define UMAC_MAC1             0x0810
#define UMAC_MAX_FRAME_LEN    0x0814
#define UMAC_TX_FLUSH         0x0B34
#define UMAC_MIB_CTRL         0x0D80
#define  MIB_RESET_RX         (1u << 0)
#define  MIB_RESET_RUNT       (1u << 1)
#define  MIB_RESET_TX         (1u << 2)
#define UMAC_MDIO_CMD         0x0E14
#define  MDIO_START_BUSY      (1u << 29)
#define  MDIO_READ_FAIL       (1u << 28)
#define  MDIO_RD              (2u << 26)
#define  MDIO_WR              (1u << 26)
#define  MDIO_PMD_SHIFT       21
#define  MDIO_REG_SHIFT       16
#define UMAC_MDF_CTRL         0x0E50
#define UMAC_MDF_ADDR         0x0E54       // 17 filters x 2 words
#define MAX_MDF_FILTER        17

// UniMAC MIB counters (UMAC + 0x400 RX, + 0x480 TX; struct bcmgenet_mib_counters).
#define MIB_RX(i)             (0x0C00 + 4 * (i))
#define MIB_TX(i)             (0x0C80 + 4 * (i))
#define  MIBR_PKT             10           // every frame seen by the MAC
#define  MIBR_BCA             13
#define  MIBR_FCS             14           // FCS errors (bad RGMII RX timing shows here)
#define  MIBR_ALN             18
#define  MIBR_CDE             20           // code errors
#define  MIBR_OVR             22
#define  MIBR_POK             25           // good frames
#define  MIBR_UC              26
#define  MIBT_PKT             10
#define  MIBT_BCA             12
#define  MIBT_POK             27

// 1500 payload + 14 header + 4 VLAN + 6 Broadcom tag + 4 FCS + 8 pad (Linux/U-Boot).
#define ENET_MAX_MTU_SIZE     1536

// --- DMA --------------------------------------------------------------------
#define TOTAL_DESCS           256
#define DESC_SIZE             12           // 3 words per descriptor (v4+)
#define DEFAULT_Q             16           // the default ring
#define RING_REGS_SIZE        0x40

#define GENET_RX_OFF          0x2000                       // RX descriptors
#define GENET_TX_OFF          0x4000                       // TX descriptors
#define RDMA_REG_OFF          (GENET_RX_OFF + TOTAL_DESCS * DESC_SIZE)
#define TDMA_REG_OFF          (GENET_TX_OFF + TOTAL_DESCS * DESC_SIZE)
#define RDMA_RING             (RDMA_REG_OFF + DEFAULT_Q * RING_REGS_SIZE)   // ring 16 regs
#define TDMA_RING             (TDMA_REG_OFF + DEFAULT_Q * RING_REGS_SIZE)
#define RDMA_CTRL_BASE        (RDMA_REG_OFF + (DEFAULT_Q + 1) * RING_REGS_SIZE)
#define TDMA_CTRL_BASE        (TDMA_REG_OFF + (DEFAULT_Q + 1) * RING_REGS_SIZE)

// Per-ring registers (offset within a ring block). RX and TX differ in the
// first four and at 0x28/0x2C.
#define RDMA_WRITE_PTR        0x00
#define RDMA_WRITE_PTR_HI     0x04
#define RDMA_PROD_INDEX       0x08
#define RDMA_CONS_INDEX       0x0C
#define TDMA_READ_PTR         0x00
#define TDMA_READ_PTR_HI      0x04
#define TDMA_CONS_INDEX       0x08
#define TDMA_PROD_INDEX       0x0C
#define DMA_RING_BUF_SIZE     0x10
#define DMA_START_ADDR        0x14
#define DMA_START_ADDR_HI     0x18
#define DMA_END_ADDR          0x1C
#define DMA_END_ADDR_HI       0x20
#define DMA_MBUF_DONE_THRESH  0x24
#define RDMA_XON_XOFF_THRESH  0x28
#define TDMA_FLOW_PERIOD      0x28
#define RDMA_READ_PTR         0x2C
#define TDMA_WRITE_PTR        0x2C
#define RDMA_READ_PTR_HI      0x30
#define TDMA_WRITE_PTR_HI     0x30

// DMA-wide registers (offset within the ctrl block after the 17 ring blocks).
#define DMA_RING_CFG          0x00
#define DMA_CTRL              0x04
#define DMA_STATUS            0x08
#define DMA_SCB_BURST_SIZE    0x0C
#define  DMA_EN               (1u << 0)
#define  DMA_DISABLED         (1u << 0)    // DMA_STATUS: engine idle
#define  DMA_RING_BUF_EN_SHIFT 1
#define DMA_MAX_BURST_LENGTH  0x08         // BCM2711 needs 8 (Linux bcm2711_plat_data)

// Descriptor words.
#define DESC_LEN_STAT         0x00
#define DESC_ADDR_LO          0x04
#define DESC_ADDR_HI          0x08
#define DMA_BUFLENGTH_SHIFT   16
#define DMA_BUFLENGTH_MASK    0x0FFF
#define DMA_RING_SIZE_SHIFT   16
#define DMA_EOP               0x4000
#define DMA_SOP               0x2000
#define DMA_TX_APPEND_CRC     0x0040
#define DMA_TX_QTAG_SHIFT     7
#define DMA_RX_LG             0x0010       // frame too long
#define DMA_RX_NO             0x0008       // odd nibble count
#define DMA_RX_RXER           0x0004       // PHY signalled a receive error
#define DMA_RX_CRC_ERROR      0x0002
#define DMA_RX_OV             0x0001       // FIFO overflow
#define DMA_RX_ERR_MASK       (DMA_RX_LG | DMA_RX_NO | DMA_RX_RXER | DMA_RX_CRC_ERROR | DMA_RX_OV)

#define DMA_FC_THRESH_HI      (TOTAL_DESCS >> 4)
#define DMA_FC_THRESH_LO      5

#define RX_DESC(i)            (GENET_RX_OFF + (uint32_t)(i) * DESC_SIZE)
#define TX_DESC(i)            (GENET_TX_OFF + (uint32_t)(i) * DESC_SIZE)

// --- MII / PHY ---------------------------------------------------------------
#define MII_BMCR              0x00
#define  BMCR_RESET           0x8000
#define  BMCR_LOOPBACK        0x4000
#define  BMCR_FULLDPLX        0x0100
#define  BMCR_SPEED1000       0x0040
#define  BMCR_ANENABLE        0x1000
#define  BMCR_ANRESTART       0x0200
#define MII_BMSR              0x01
#define  BMSR_ANEGCOMPLETE    0x0020
#define  BMSR_LSTATUS         0x0004
#define MII_PHYSID1           0x02
#define MII_PHYSID2           0x03
#define MII_ADVERTISE         0x04
#define MII_LPA               0x05
#define  ADV_SELECTOR_8023    0x0001
#define  ADV_10HALF           0x0020
#define  ADV_10FULL           0x0040
#define  ADV_100HALF          0x0080
#define  ADV_100FULL          0x0100
#define  ADV_PAUSE_MASK       0x0C00
#define MII_CTRL1000          0x09
#define  ADV_1000FULL         0x0200
#define  ADV_1000HALF         0x0100
#define MII_STAT1000          0x0A
#define  LPA_1000FULL         0x0800

// Broadcom vendor registers (Linux brcmphy.h / bcm-phy-lib.c).
#define MII_BCM54XX_RECERR    0x12         // receive error counter (wire side)
#define MII_BCM54XX_AUX_CTL   0x18
#define  AUXCTL_SHDWSEL_MISC  0x0007
#define  AUXCTL_READ_SHIFT    12
#define  AUXCTL_MISC_WREN     0x8000
#define  AUXCTL_MISC_RGMII_SKEW_EN 0x0100  // PHY delays RXC (the "rxid" part)
#define MII_BCM54XX_AUX_STAT  0x19         // aux status summary (resolved speed/duplex)
#define MII_BCM54XX_SHD       0x1C
#define  SHD_WRITE            0x8000
#define  SHD_VAL(x)           (((x) & 0x1F) << 10)
#define  SHD_DATA(x)          ((x) & 0x3FF)
#define  SHD_CLK_CTL          0x03
#define  SHD_CLK_GTXCLK_EN    (1u << 9)    // PHY delays GTXCLK (TX)

#define PI4_PHY_ADDR          1            // BCM54213PE strap address on the Pi 4

// RGMII clock delays at 1000 Mbit/s (10/100 do not care). The 2 ns TX delay
// can come from the MAC (ID_MODE_DIS clear) or the PHY (GTXCLK delay); the RX
// delay only from the PHY (RGMII skew). U-Boot (for "rgmii-rxid") and Circle
// both SET ID_MODE_DIS and keep the PHY's power-on delays, and both are known
// to work on the Pi 4, so that is the default. Getting it wrong is silent: the
// link comes up at 1000 but every frame we send is garbled on the wire.
// genet_init() verifies the choice with a PHY-loopback self-test and falls
// back to the other settings (and finally to 100 Mbit/s) if frames are lost.
#define GENET_ID_MODE_DIS     1
#ifndef GENET_SELFTEST
#define GENET_SELFTEST        1
#endif

// --- buffers ------------------------------------------------------------------
#define RX_BUF_LEN            2048
#define RX_BUF_OFFSET         2            // RBUF_ALIGN_2B pad in front of each frame
#define TX_BUFS               32           // frames in flight at most
#define TX_BUF_LEN            2048
#define ETH_ZLEN              60           // minimum frame (without FCS)

static uint8_t rx_bufs[TOTAL_DESCS][RX_BUF_LEN] __attribute__((aligned(64)));
static uint8_t tx_bufs[TX_BUFS][TX_BUF_LEN]     __attribute__((aligned(64)));

// --- driver state -------------------------------------------------------------
static int         g_ready;        // genet_init succeeded
static int         g_phy = -1;     // PHY MDIO address
static uint32_t    g_phy_id;
static uint8_t     g_mac[6];
static genet_link  g_link;
static genet_stats g_stats;

static uint32_t rx_c_index;        // free-running 16-bit consumer index
static uint32_t rx_rd;             // next RX descriptor (0..255)
static uint32_t rx_discard_seen;   // last HW discard counter value
static int      rx_pending;        // a frame is out with the caller

static uint32_t tx_p_index;        // free-running 16-bit producer index
static uint32_t tx_wr;             // next TX descriptor (0..255)

static int      g_idm = GENET_ID_MODE_DIS;   // ID_MODE_DIS in use (1 = no MAC TX delay)
static int      g_skew = -1;       // PHY RGMII RX skew: -1 = power-on default, 0/1 forced
static int      g_max_speed = 1000;// 100 after a failed 1000 Mbit/s self-test
static int      g_promisc;         // promiscuous mode on (asked for, or auto-enabled)

// Link-up watchdog (genet_watch): catches "the MAC sees frames but none reach us".
static uint32_t g_up_t;            // clo() at link up
static uint32_t g_up_mib_rx;       // MIB good-RX count at link up
static uint32_t g_up_rx_prod;      // RDMA producer index at link up
static int      g_watch_done;

// --- helpers ------------------------------------------------------------------
static inline uint32_t clo(void) { return *(volatile uint32_t *)0xFE003004UL; }

static void udelay(uint32_t us) {
    uint32_t t = clo();
    while (clo() - t < us) { }
}

static inline void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static uint64_t pa(const void *p) { return (uint64_t)(uintptr_t)p; }

static void rmw(uint32_t off, uint32_t clr, uint32_t set) {
    WR(off, (RD(off) & ~clr) | set);
}

// --- log lines (uart_hex/uart_dec print one value per line; diagnostics need many) ---
typedef struct { char b[200]; int n; } lbuf;
static void lb_s(lbuf *l, const char *s) { while (*s && l->n < 196) l->b[l->n++] = *s++; }
static void lb_d(lbuf *l, uint32_t v) {
    char d[12]; int k = 0;
    do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k && l->n < 196) l->b[l->n++] = d[--k];
}
static void lb_x(lbuf *l, uint32_t v, int digits) {
    static const char hx[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0 && l->n < 196; i--) l->b[l->n++] = hx[(v >> (i * 4)) & 15];
}
static void lb_kd(lbuf *l, const char *k, uint32_t v) { lb_s(l, k); lb_d(l, v); }
static void lb_kx(lbuf *l, const char *k, uint32_t v, int digits) { lb_s(l, k); lb_x(l, v, digits); }
static void lb_end(lbuf *l) { l->b[l->n++] = '\n'; l->b[l->n] = 0; uart_puts(l->b); l->n = 0; }

// --- MDIO (UniMAC MDIO controller at UMAC+0x614) --------------------------------
static int mdio_wait(void) {
    uint32_t t = clo();
    while (RD(UMAC_MDIO_CMD) & MDIO_START_BUSY)
        if (clo() - t > 10000) return -1;           // 10 ms: a transaction takes ~30 us
    return 0;
}

static int mdio_read(int phy, int reg) {
    WR(UMAC_MDIO_CMD, MDIO_RD | ((uint32_t)phy << MDIO_PMD_SHIFT) | ((uint32_t)reg << MDIO_REG_SHIFT));
    WR(UMAC_MDIO_CMD, RD(UMAC_MDIO_CMD) | MDIO_START_BUSY);
    if (mdio_wait() < 0) return -1;
    uint32_t v = RD(UMAC_MDIO_CMD);
    if (v & MDIO_READ_FAIL) return -1;
    return (int)(v & 0xFFFF);
}

static int mdio_write(int phy, int reg, uint16_t val) {
    WR(UMAC_MDIO_CMD, MDIO_WR | ((uint32_t)phy << MDIO_PMD_SHIFT) |
                      ((uint32_t)reg << MDIO_REG_SHIFT) | val);
    WR(UMAC_MDIO_CMD, RD(UMAC_MDIO_CMD) | MDIO_START_BUSY);
    return mdio_wait();
}

static uint32_t phy_read_id(int addr) {
    int hi = mdio_read(addr, MII_PHYSID1);
    int lo = mdio_read(addr, MII_PHYSID2);
    if (hi < 0 || lo < 0) return 0;
    uint32_t id = ((uint32_t)hi << 16) | (uint32_t)lo;
    return (id == 0xFFFFFFFFu) ? 0 : id;
}

// Broadcom shadow registers (bcm54xx_auxctl_read / bcm_phy_read_shadow in Linux).
static int phy_misc_read(void) {
    if (mdio_write(g_phy, MII_BCM54XX_AUX_CTL,
                   AUXCTL_SHDWSEL_MISC | (AUXCTL_SHDWSEL_MISC << AUXCTL_READ_SHIFT)) < 0) return -1;
    return mdio_read(g_phy, MII_BCM54XX_AUX_CTL);
}
static int phy_misc_write(int v) {
    return mdio_write(g_phy, MII_BCM54XX_AUX_CTL,
                      (uint16_t)(AUXCTL_SHDWSEL_MISC | AUXCTL_MISC_WREN | (uint32_t)v));
}
static int phy_shadow_read(int sh) {
    if (mdio_write(g_phy, MII_BCM54XX_SHD, (uint16_t)SHD_VAL(sh)) < 0) return -1;
    int v = mdio_read(g_phy, MII_BCM54XX_SHD);
    return v < 0 ? v : SHD_DATA(v);
}

// Force the PHY's RGMII RX skew on/off (-1: leave the power-on value).
static void phy_set_rx_skew(int on) {
    if (on < 0) return;
    int v = phy_misc_read();
    if (v < 0) return;
    v = on ? (v | AUXCTL_MISC_RGMII_SKEW_EN) : (v & ~AUXCTL_MISC_RGMII_SKEW_EN);
    phy_misc_write(v);
}

static void log_phy_delays(const char *when) {
    int misc = phy_misc_read();
    int clk  = phy_shadow_read(SHD_CLK_CTL);
    lbuf l = { .n = 0 };
    lb_s(&l, "[GENET] PHY delays ("); lb_s(&l, when); lb_s(&l, "): misc=");
    if (misc < 0) lb_s(&l, "ERR"); else lb_x(&l, (uint32_t)misc, 4);
    lb_s(&l, " RX-skew=");
    lb_s(&l, misc < 0 ? "?" : (misc & AUXCTL_MISC_RGMII_SKEW_EN) ? "on" : "off");
    lb_s(&l, " clkctl=");
    if (clk < 0) lb_s(&l, "ERR"); else lb_x(&l, (uint32_t)clk, 3);
    lb_s(&l, " GTXCLK-delay=");
    lb_s(&l, clk < 0 ? "?" : (clk & SHD_CLK_GTXCLK_EN) ? "on" : "off");
    lb_kx(&l, " | MAC OOB=", RD(EXT_RGMII_OOB_CTRL), 8);
    lb_s(&l, (RD(EXT_RGMII_OOB_CTRL) & ID_MODE_DIS) ? " (MAC TX delay off)" : " (MAC TX delay on)");
    lb_end(&l);
}

static void set_id_mode_dis(int on) {
    g_idm = on;
    rmw(EXT_RGMII_OOB_CTRL, on ? 0 : ID_MODE_DIS, on ? ID_MODE_DIS : 0);
}

// Locate the PHY: the Pi 4 straps it at address 1; scan the bus otherwise (CM4
// carrier boards may differ).
static int phy_find(void) {
    if ((g_phy_id = phy_read_id(PI4_PHY_ADDR)) != 0) return PI4_PHY_ADDR;
    for (int a = 0; a < 32; a++)
        if (a != PI4_PHY_ADDR && (g_phy_id = phy_read_id(a)) != 0) return a;
    return -1;
}

// Soft-reset the PHY (this also ends a loopback test).
static int phy_reset(void) {
    if (mdio_write(g_phy, MII_BMCR, BMCR_RESET) < 0) return -1;
    uint32_t t = clo();
    for (;;) {
        udelay(1000);
        int bmcr = mdio_read(g_phy, MII_BMCR);
        if (bmcr >= 0 && !(bmcr & BMCR_RESET)) break;
        if (clo() - t > 500000) { uart_puts("[GENET] PHY reset timeout\n"); return -1; }
    }
    phy_set_rx_skew(g_skew);                       // a soft reset may restore the strap value
    return 0;
}

// Soft-reset the PHY and (re)start autonegotiation advertising 10/100 half +
// full and (unless limited to 100) 1000 full. Pause frames are not advertised
// (the MAC ignores them).
static int phy_start_aneg(void) {
    if (phy_reset() < 0) return -1;

    int adv = mdio_read(g_phy, MII_ADVERTISE);
    if (adv < 0) return -1;
    adv &= ~(ADV_10HALF | ADV_10FULL | ADV_100HALF | ADV_100FULL | ADV_PAUSE_MASK);
    adv |= ADV_SELECTOR_8023 | ADV_10HALF | ADV_10FULL | ADV_100HALF | ADV_100FULL;
    mdio_write(g_phy, MII_ADVERTISE, (uint16_t)adv);

    int c1000 = mdio_read(g_phy, MII_CTRL1000);
    if (c1000 < 0) return -1;
    c1000 &= ~(ADV_1000FULL | ADV_1000HALF);
    if (g_max_speed >= 1000) c1000 |= ADV_1000FULL;
    mdio_write(g_phy, MII_CTRL1000, (uint16_t)c1000);

    return mdio_write(g_phy, MII_BMCR, BMCR_ANENABLE | BMCR_ANRESTART);
}

// Resolve the negotiated speed/duplex from our and the partner's abilities.
static void phy_resolve(genet_link *l) {
    int c1000 = mdio_read(g_phy, MII_CTRL1000);
    int s1000 = mdio_read(g_phy, MII_STAT1000);
    int adv   = mdio_read(g_phy, MII_ADVERTISE);
    int lpa   = mdio_read(g_phy, MII_LPA);
    l->speed = 0; l->full_duplex = 0;
    if (c1000 >= 0 && s1000 >= 0 && (c1000 & ADV_1000FULL) && (s1000 & LPA_1000FULL)) {
        l->speed = 1000; l->full_duplex = 1; return;
    }
    if (adv < 0 || lpa < 0) return;
    int common = adv & lpa;
    if      (common & ADV_100FULL) { l->speed = 100; l->full_duplex = 1; }
    else if (common & ADV_100HALF) { l->speed = 100; }
    else if (common & ADV_10FULL)  { l->speed = 10;  l->full_duplex = 1; }
    else if (common & ADV_10HALF)  { l->speed = 10; }
}

// --- MAC ------------------------------------------------------------------------
static void umac_reset(void) {
    uint32_t reg = RD(SYS_RBUF_FLUSH_CTRL);
    WR(SYS_RBUF_FLUSH_CTRL, reg | (1u << 1));
    udelay(10);
    WR(SYS_RBUF_FLUSH_CTRL, reg & ~(1u << 1));
    udelay(10);
    WR(SYS_RBUF_FLUSH_CTRL, 0);
    udelay(10);

    WR(UMAC_CMD, 0);
    WR(UMAC_CMD, CMD_SW_RESET | CMD_LCL_LOOP_EN);   // loopback keeps rxclk stable in reset
    udelay(2);
    WR(UMAC_CMD, 0);

    WR(UMAC_MIB_CTRL, MIB_RESET_RX | MIB_RESET_TX | MIB_RESET_RUNT);   // clear counters
    WR(UMAC_MIB_CTRL, 0);

    WR(UMAC_MAX_FRAME_LEN, ENET_MAX_MTU_SIZE);

    rmw(RBUF_CTRL, RBUF_64B_EN, RBUF_ALIGN_2B);     // no status block, 2-byte IP align
    rmw(TBUF_CTRL, TBUF_64B_EN, 0);                  // and none on TX (a netboot may leave it)
    WR(RBUF_TBUF_SIZE_CTRL, 1);
}

// Receive filter, as Linux/Circle program it: MDF entries for broadcast and our
// own address (filters 0 and 1 = enable bits 16 and 15).
static void mdf_setup(void) {
    static const uint8_t bc[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    const uint8_t *a[2] = { bc, g_mac };
    WR(UMAC_MDF_CTRL, 0);
    for (int i = 0; i < 2; i++) {
        WR(UMAC_MDF_ADDR + i * 8,     ((uint32_t)a[i][0] << 8) | a[i][1]);
        WR(UMAC_MDF_ADDR + i * 8 + 4, ((uint32_t)a[i][2] << 24) | ((uint32_t)a[i][3] << 16) |
                                      ((uint32_t)a[i][4] << 8) | a[i][5]);
    }
    WR(UMAC_MDF_CTRL, (1u << (MAX_MDF_FILTER - 1)) | (1u << (MAX_MDF_FILTER - 2)));
}

static void set_promisc(int on) {
    g_promisc = on;
    rmw(UMAC_CMD, on ? 0 : CMD_PROMISC, on ? CMD_PROMISC : 0);
}

static void write_hwaddr(const uint8_t *m) {
    WR(UMAC_MAC0, ((uint32_t)m[0] << 24) | ((uint32_t)m[1] << 16) | ((uint32_t)m[2] << 8) | m[3]);
    WR(UMAC_MAC1, ((uint32_t)m[4] << 8) | m[5]);
}

static void dma_disable(void) {
    WR(TDMA_CTRL_BASE + DMA_CTRL, 0);
    WR(RDMA_CTRL_BASE + DMA_CTRL, 0);
    uint32_t t = clo();
    while (!(RD(TDMA_CTRL_BASE + DMA_STATUS) & DMA_DISABLED) ||
           !(RD(RDMA_CTRL_BASE + DMA_STATUS) & DMA_DISABLED))
        if (clo() - t > 10000) { uart_puts("[GENET] DMA did not go idle\n"); break; }

    WR(UMAC_TX_FLUSH, 1);
    udelay(10);
    WR(UMAC_TX_FLUSH, 0);
}

static void rx_ring_init(void) {
    WR(RDMA_CTRL_BASE + DMA_SCB_BURST_SIZE, DMA_MAX_BURST_LENGTH);

    WR(RDMA_RING + DMA_START_ADDR, 0);
    WR(RDMA_RING + DMA_START_ADDR_HI, 0);
    WR(RDMA_RING + RDMA_READ_PTR,  0);
    WR(RDMA_RING + RDMA_READ_PTR_HI, 0);
    WR(RDMA_RING + RDMA_WRITE_PTR, 0);               // the MAC fills descriptor 0 first
    WR(RDMA_RING + RDMA_WRITE_PTR_HI, 0);
    WR(RDMA_RING + DMA_END_ADDR, TOTAL_DESCS * DESC_SIZE / 4 - 1);
    WR(RDMA_RING + DMA_END_ADDR_HI, 0);

    WR(RDMA_RING + RDMA_PROD_INDEX, 0);
    WR(RDMA_RING + RDMA_CONS_INDEX, 0);
    // U-Boot notes the producer index may not reset; follow wherever it is.
    uint32_t p = RD(RDMA_RING + RDMA_PROD_INDEX);
    rx_c_index = p & 0xFFFF;
    rx_discard_seen = (p >> 16) & 0xFFFF;
    WR(RDMA_RING + RDMA_CONS_INDEX, rx_c_index);
    rx_rd = 0;
    rx_pending = 0;
    if (rx_c_index) uart_hex("[GENET] note: RX producer index did not reset: ", rx_c_index);

    WR(RDMA_RING + DMA_RING_BUF_SIZE, ((uint32_t)TOTAL_DESCS << DMA_RING_SIZE_SHIFT) | RX_BUF_LEN);
    WR(RDMA_RING + RDMA_XON_XOFF_THRESH, (DMA_FC_THRESH_LO << 16) | DMA_FC_THRESH_HI);
    WR(RDMA_CTRL_BASE + DMA_RING_CFG, 1u << DEFAULT_Q);

    // Attach a buffer to every descriptor. The CPU never writes these buffers,
    // so after this one clean+invalidate they hold no dirty lines that could be
    // evicted on top of DMA data.
    dcache_clean_inval(rx_bufs, sizeof(rx_bufs));
    for (uint32_t i = 0; i < TOTAL_DESCS; i++) {
        uint64_t a = pa(rx_bufs[i]);
        WR(RX_DESC(i) + DESC_ADDR_LO, (uint32_t)a);
        WR(RX_DESC(i) + DESC_ADDR_HI, (uint32_t)(a >> 32));
        WR(RX_DESC(i) + DESC_LEN_STAT, (uint32_t)RX_BUF_LEN << DMA_BUFLENGTH_SHIFT);
    }
}

static void tx_ring_init(void) {
    WR(TDMA_CTRL_BASE + DMA_SCB_BURST_SIZE, DMA_MAX_BURST_LENGTH);

    WR(TDMA_RING + DMA_START_ADDR, 0);
    WR(TDMA_RING + DMA_START_ADDR_HI, 0);
    WR(TDMA_RING + TDMA_READ_PTR,  0);               // the MAC sends descriptor 0 first
    WR(TDMA_RING + TDMA_READ_PTR_HI, 0);
    WR(TDMA_RING + TDMA_WRITE_PTR, 0);
    WR(TDMA_RING + TDMA_WRITE_PTR_HI, 0);
    WR(TDMA_RING + DMA_END_ADDR, TOTAL_DESCS * DESC_SIZE / 4 - 1);
    WR(TDMA_RING + DMA_END_ADDR_HI, 0);

    WR(TDMA_RING + TDMA_PROD_INDEX, 0);
    WR(TDMA_RING + TDMA_CONS_INDEX, 0);
    // As for RX: align our producer with the hardware consumer if it did not reset.
    tx_p_index = RD(TDMA_RING + TDMA_CONS_INDEX) & 0xFFFF;
    WR(TDMA_RING + TDMA_PROD_INDEX, tx_p_index);
    tx_wr = 0;
    if (tx_p_index) uart_hex("[GENET] note: TX consumer index did not reset: ", tx_p_index);

    WR(TDMA_RING + DMA_MBUF_DONE_THRESH, 1);
    WR(TDMA_RING + TDMA_FLOW_PERIOD, 0);
    WR(TDMA_RING + DMA_RING_BUF_SIZE, ((uint32_t)TOTAL_DESCS << DMA_RING_SIZE_SHIFT) | TX_BUF_LEN);
    WR(TDMA_CTRL_BASE + DMA_RING_CFG, 1u << DEFAULT_Q);
}

static void dma_enable(void) {
    uint32_t ctrl = (1u << (DEFAULT_Q + DMA_RING_BUF_EN_SHIFT)) | DMA_EN;
    WR(TDMA_CTRL_BASE + DMA_CTRL, ctrl);
    WR(RDMA_CTRL_BASE + DMA_CTRL, ctrl);
}

// Program the UniMAC + RGMII block for a freshly negotiated link and turn the
// MAC's receiver and transmitter on. The speed in UMAC_CMD also selects the
// RGMII TX clock (2.5/25/125 MHz); the RX clock comes from the PHY.
static void mac_link_up(const genet_link *l) {
    uint32_t speed = l->speed == 1000 ? CMD_SPEED_1000 :
                     l->speed == 100  ? CMD_SPEED_100  : CMD_SPEED_10;

    rmw(EXT_RGMII_OOB_CTRL, OOB_DISABLE, RGMII_LINK | RGMII_MODE_EN);

    uint32_t cmd = RD(UMAC_CMD);
    cmd &= ~((CMD_SPEED_MASK << CMD_SPEED_SHIFT) | CMD_HD_EN | CMD_SW_RESET);
    cmd |= speed << CMD_SPEED_SHIFT;
    if (!l->full_duplex) cmd |= CMD_HD_EN;
    cmd |= CMD_RX_PAUSE_IGNORE | CMD_TX_PAUSE_IGNORE;   // pause was not advertised
    cmd |= CMD_TX_EN | CMD_RX_EN;
    WR(UMAC_CMD, cmd);
}

static void mac_link_down(void) {
    rmw(EXT_RGMII_OOB_CTRL, RGMII_LINK, 0);
    rmw(UMAC_CMD, CMD_TX_EN | CMD_RX_EN, 0);
}

// --- frame I/O without link checks (shared with the self-test) -----------------
static int tx_queue(const void *frame, int len) {
    // At most TX_BUFS frames in flight (each owns tx_bufs[desc % TX_BUFS]). A
    // full ring drains in well under a millisecond at any link speed.
    uint32_t t = clo();
    while (((tx_p_index - RD(TDMA_RING + TDMA_CONS_INDEX)) & 0xFFFF) >= TX_BUFS) {
        if (clo() - t > 5000) { g_stats.tx_busy++; return -3; }
    }

    uint8_t *buf = tx_bufs[tx_wr % TX_BUFS];
    const uint8_t *src = (const uint8_t *)frame;
    int i = 0;
    for (; i < len; i++) buf[i] = src[i];
    for (; i < ETH_ZLEN; i++) buf[i] = 0;             // pad runts to the 60-byte minimum
    int plen = i;
    dcache_clean_inval(buf, (uint64_t)plen);          // make the frame visible to the DMA

    uint64_t a = pa(buf);
    uint32_t ls = ((uint32_t)plen << DMA_BUFLENGTH_SHIFT) | (0x3Fu << DMA_TX_QTAG_SHIFT) |
                  DMA_TX_APPEND_CRC | DMA_SOP | DMA_EOP;
    WR(TX_DESC(tx_wr) + DESC_ADDR_LO, (uint32_t)a);
    WR(TX_DESC(tx_wr) + DESC_ADDR_HI, (uint32_t)(a >> 32));
    WR(TX_DESC(tx_wr) + DESC_LEN_STAT, ls);
    dsb();

    tx_wr = (tx_wr + 1) % TOTAL_DESCS;
    tx_p_index = (tx_p_index + 1) & 0xFFFF;
    WR(TDMA_RING + TDMA_PROD_INDEX, tx_p_index);      // go
    g_stats.tx_frames++;
    return 0;
}

static void rx_advance(void) {
    rx_c_index = (rx_c_index + 1) & 0xFFFF;
    rx_rd = (rx_rd + 1) % TOTAL_DESCS;
    WR(RDMA_RING + RDMA_CONS_INDEX, rx_c_index);      // hand the buffer back to the MAC
}

// Next good frame, or 0. The caller must rx_advance() after using it.
static int rx_take(const uint8_t **frame) {
    for (;;) {
        uint32_t p = RD(RDMA_RING + RDMA_PROD_INDEX);
        uint32_t disc = (p >> 16) & 0xFFFF;            // frames dropped for want of buffers
        if (disc != rx_discard_seen) {
            g_stats.rx_discards += (disc - rx_discard_seen) & 0xFFFF;
            rx_discard_seen = disc;
        }
        if ((p & 0xFFFF) == rx_c_index) return 0;      // ring empty
        dsb();                                         // index read before descriptor/data

        uint32_t ls  = RD(RX_DESC(rx_rd) + DESC_LEN_STAT);
        uint32_t len = (ls >> DMA_BUFLENGTH_SHIFT) & DMA_BUFLENGTH_MASK;
        uint32_t flg = ls & 0xFFFF;

        if (!(flg & DMA_SOP) || !(flg & DMA_EOP) || (flg & DMA_RX_ERR_MASK) ||
            len < RX_BUF_OFFSET + 14 || len > RX_BUF_LEN) {
            g_stats.rx_errors++;                       // fragmented / bad CRC / runt: drop
            if (g_stats.rx_errors <= 8) {
                lbuf l = { .n = 0 };
                lb_kx(&l, "[GENET] RX descriptor dropped: len/status=", ls, 8);
                lb_kd(&l, " desc=", rx_rd);
                lb_end(&l);
            }
            rx_advance();
            continue;
        }

        uint8_t *buf = rx_bufs[rx_rd];
        dcache_clean_inval(buf, len);                  // drop stale lines, read what DMA wrote
        *frame = buf + RX_BUF_OFFSET;
        g_stats.rx_frames++;
        return (int)(len - RX_BUF_OFFSET);
    }
}

// --- MIB counters --------------------------------------------------------------------
typedef struct { uint32_t rx_pkt, rx_pok, rx_fcs, tx_pkt, tx_pok; } mib_snap;

static void mib_get(mib_snap *m) {
    m->rx_pkt = RD(MIB_RX(MIBR_PKT));
    m->rx_pok = RD(MIB_RX(MIBR_POK));
    m->rx_fcs = RD(MIB_RX(MIBR_FCS));
    m->tx_pkt = RD(MIB_TX(MIBT_PKT));
    m->tx_pok = RD(MIB_TX(MIBT_POK));
}

static void lb_mib_delta(lbuf *l, const mib_snap *a, const mib_snap *b) {
    lb_kd(l, " | MIB rx +", b->rx_pkt - a->rx_pkt);
    lb_kd(l, " ok +", b->rx_pok - a->rx_pok);
    lb_kd(l, " fcs +", b->rx_fcs - a->rx_fcs);
    lb_kd(l, ", tx +", b->tx_pkt - a->tx_pkt);
    lb_kd(l, " ok +", b->tx_pok - a->tx_pok);
}

// --- self-test: loop frames back inside the MAC, then through the PHY ------------------
#if GENET_SELFTEST
#define ST_LEN    256
#define ST_FRAMES 4

static void st_build(uint8_t *f, int seq) {
    static const char tag[] = "BBSELFTEST";
    for (int i = 0; i < 6; i++) { f[i] = g_mac[i]; f[6 + i] = g_mac[i]; }
    f[12] = 0x88; f[13] = 0xB5;                       // ETHERTYPE_TEST
    for (int i = 0; i < 10; i++) f[14 + i] = (uint8_t)tag[i];
    f[24] = (uint8_t)seq;
    for (int i = 25; i < ST_LEN; i++) f[i] = (uint8_t)(i * 13 + seq * 7 + (i >> 3));
}

// Send ST_FRAMES frames to ourselves; returns how many came back intact.
// *other counts frames that arrived but did not match (corrupt / foreign).
static int st_round(int *other) {
    uint8_t f[ST_LEN];
    const uint8_t *r;
    int good = 0, n;
    *other = 0;
    while ((n = rx_take(&r)) > 0) rx_advance();       // discard anything stale
    for (int s = 0; s < ST_FRAMES; s++) {
        st_build(f, s);
        if (tx_queue(f, ST_LEN) < 0) continue;
        uint32_t t = clo();
        while (clo() - t < 20000) {
            if ((n = rx_take(&r)) <= 0) continue;
            int ok = n >= ST_LEN;
            for (int i = 0; ok && i < ST_LEN; i++) ok = r[i] == f[i];
            rx_advance();
            if (ok) { good++; break; }
            (*other)++;
        }
    }
    return good;
}

static void st_log(const char *what, int good, int other, const mib_snap *a, const mib_snap *b) {
    lbuf l = { .n = 0 };
    lb_s(&l, "[GENET] self-test "); lb_s(&l, what);
    lb_kd(&l, ": ", (uint32_t)good); lb_kd(&l, "/", ST_FRAMES);
    lb_kd(&l, " ok, other ", (uint32_t)other);
    lb_mib_delta(&l, a, b);
    lb_end(&l);
}

static int phy_loopback(int speed) {
    uint16_t bmcr = BMCR_LOOPBACK | BMCR_FULLDPLX | (speed == 1000 ? BMCR_SPEED1000 : 0x2000);
    if (mdio_write(g_phy, MII_BMCR, bmcr) < 0) return -1;
    uint32_t t = clo();
    int bmsr = -1;
    while (clo() - t < 500000) {                      // the loop "link" takes a moment
        udelay(5000);
        mdio_read(g_phy, MII_BMSR);
        bmsr = mdio_read(g_phy, MII_BMSR);
        if (bmsr >= 0 && (bmsr & BMSR_LSTATUS)) break;
    }
    udelay(10000);
    lbuf l = { .n = 0 };
    lb_kd(&l, "[GENET] self-test PHY loopback ", (uint32_t)speed);
    lb_kx(&l, " Mbit/s: BMCR=", (uint32_t)mdio_read(g_phy, MII_BMCR) & 0xFFFF, 4);
    lb_kx(&l, " BMSR=", (uint32_t)bmsr & 0xFFFF, 4);
    lb_kd(&l, " after ms ", (clo() - t) / 1000);
    lb_end(&l);
    genet_link lk = { 1, speed, 1 };
    mac_link_up(&lk);
    return 0;
}

// Verify the DMA path (MAC loopback) and the RGMII clock delays (PHY loopback
// at 1000 Mbit/s), picking the first delay setting that passes. Leaves the PHY
// in loopback; the caller resets it.
static void selftest(void) {
    mib_snap a, b;
    int other, good;

    // 1. Inside the MAC: rings, buffers, cache maintenance, the receive filter.
    genet_link lk = { 1, 1000, 1 };
    mac_link_up(&lk);
    rmw(UMAC_CMD, 0, CMD_LCL_LOOP_EN);
    udelay(1000);
    mib_get(&a);
    good = st_round(&other);
    mib_get(&b);
    st_log("MAC loopback", good, other, &a, &b);
    if (good < ST_FRAMES) {
        // Filter or DMA? Our own address should pass the MDF filter; retry
        // accepting everything.
        set_promisc(1);
        mib_get(&a);
        good = st_round(&other);
        mib_get(&b);
        st_log("MAC loopback, promiscuous", good, other, &a, &b);
        if (good == ST_FRAMES)
            uart_puts("[GENET] self-test: the receive filter rejects our own address - staying promiscuous\n");
        else
            set_promisc(0);
    }
    rmw(UMAC_CMD, CMD_LCL_LOOP_EN, 0);
    mac_link_down();
    int mac_ok = good == ST_FRAMES;

    // 2. Through the PHY: MAC TX -> RGMII -> PHY -> RGMII -> MAC RX. At 1000
    // Mbit/s this only works with a correct TX and RX clock delay.
    int misc = phy_misc_read();
    int def_skew = misc >= 0 && (misc & AUXCTL_MISC_RGMII_SKEW_EN) ? 1 : 0;
    const int def_idm = GENET_ID_MODE_DIS;
    const struct { int idm, flip_skew; } cfg[4] = {
        { def_idm, 0 }, { !def_idm, 0 }, { def_idm, 1 }, { !def_idm, 1 } };
    int found = -1;
    phy_loopback(1000);
    for (int c = 0; c < 4 && found < 0; c++) {
        int skew = cfg[c].flip_skew ? !def_skew : def_skew;
        set_id_mode_dis(cfg[c].idm);
        phy_set_rx_skew(skew);
        udelay(5000);
        mib_get(&a);
        good = st_round(&other);
        mib_get(&b);
        lbuf w = { .n = 0 };
        lb_s(&w, "1000 MAC-TX-delay="); lb_s(&w, cfg[c].idm ? "off" : "on");
        lb_s(&w, " PHY-RX-skew="); lb_s(&w, skew ? "on" : "off");
        w.b[w.n] = 0;
        st_log(w.b, good, other, &a, &b);
        if (good == ST_FRAMES) found = c;
    }
    mac_link_down();

    if (found >= 0) {
        g_idm  = cfg[found].idm;
        g_skew = cfg[found].flip_skew ? !def_skew : -1;
        uart_puts(found == 0 ? "[GENET] self-test passed with the default RGMII delays\n"
                             : "[GENET] self-test: default RGMII delays FAILED, using the passing setting above\n");
    } else {
        g_idm = def_idm; g_skew = -1;
        // Does PHY loopback work at all? At 100 Mbit/s the delays do not matter.
        phy_reset();
        set_id_mode_dis(def_idm);
        phy_loopback(100);
        mib_get(&a);
        good = st_round(&other);
        mib_get(&b);
        mac_link_down();
        st_log("100 (delay-insensitive)", good, other, &a, &b);
        if (!mac_ok) {
            uart_puts("[GENET] self-test: MAC loopback failed - DMA/MAC problem, not RGMII timing\n");
        } else if (good == ST_FRAMES) {
            g_max_speed = 100;
            uart_puts("[GENET] self-test: no RGMII delay works at 1000 Mbit/s - limiting the link to 100 Mbit/s\n");
        } else {
            uart_puts("[GENET] self-test: PHY loopback unusable here - inconclusive, keeping defaults\n");
        }
    }
    set_id_mode_dis(g_idm);
    // Leave nothing of the test behind: rings stay consistent (free-running
    // indices), only the statistics are reset.
    const uint8_t *r;
    while (rx_take(&r) > 0) rx_advance();
    genet_stats z = { 0 };
    g_stats = z;
}
#endif

// --- public API --------------------------------------------------------------------
int genet_init(const uint8_t mac[6]) {
    g_ready = 0;
    for (int i = 0; i < 6; i++) g_mac[i] = mac[i];

    // SYS_REV_CTRL major 6 == GENET v5 (the numbering is skewed: 5 means v4).
    uint32_t rev = RD(SYS_REV_CTRL);
    uint32_t major = (rev >> 24) & 0x0F;
    uart_hex("[GENET] SYS_REV_CTRL: ", rev);
    if (major != 6) {
        uart_puts("[GENET] not a GENET v5 - Ethernet disabled\n");
        return -1;
    }
    {
        lbuf l = { .n = 0 };                          // what the firmware/bootloader left
        lb_kx(&l, "[GENET] at entry: UMAC_CMD=", RD(UMAC_CMD), 8);
        lb_kx(&l, " OOB=", RD(EXT_RGMII_OOB_CTRL), 8);
        lb_kx(&l, " PORT=", RD(SYS_PORT_CTRL), 8);
        lb_kx(&l, " RBUF=", RD(RBUF_CTRL), 8);
        lb_kx(&l, " TBUF=", RD(TBUF_CTRL), 8);
        lb_kx(&l, " MDF=", RD(UMAC_MDF_CTRL), 8);
        lb_kx(&l, " RDMA_CTRL=", RD(RDMA_CTRL_BASE + DMA_CTRL), 8);
        lb_kx(&l, " TDMA_CTRL=", RD(TDMA_CTRL_BASE + DMA_CTRL), 8);
        lb_end(&l);
    }

    // Mask and clear every interrupt: this driver is polled.
    WR(INTRL2_0 + INTRL2_CPU_MASK_SET, 0xFFFFFFFFu);
    WR(INTRL2_0 + INTRL2_CPU_CLEAR,    0xFFFFFFFFu);
    WR(INTRL2_1 + INTRL2_CPU_MASK_SET, 0xFFFFFFFFu);
    WR(INTRL2_1 + INTRL2_CPU_CLEAR,    0xFFFFFFFFu);

    // External gigabit PHY over RGMII; enable the RGMII block (needed before
    // the interface carries frames) and pick the TX clock delay (see above).
    WR(SYS_PORT_CTRL, PORT_MODE_EXT_GPHY);
    rmw(EXT_RGMII_OOB_CTRL, 0, RGMII_MODE_EN);
    set_id_mode_dis(g_idm);

    // MAC soft reset with loopback for a stable RX clock (U-Boot probe), then the
    // full UniMAC reset/init.
    WR(SYS_RBUF_FLUSH_CTRL, 0);
    udelay(10);
    WR(UMAC_CMD, 0);
    WR(UMAC_CMD, CMD_SW_RESET | CMD_LCL_LOOP_EN);
    udelay(2);
    umac_reset();
    write_hwaddr(g_mac);
    mdf_setup();                // accept broadcast + our own address
    set_promisc(0);

    dma_disable();
    rx_ring_init();
    tx_ring_init();
    dma_enable();

    // PHY: find it, reset it and kick off autonegotiation. The link comes up a
    // couple of seconds later; genet_link_poll() notices and enables the MAC.
    g_phy = phy_find();
    if (g_phy < 0) {
        uart_puts("[GENET] no PHY on the MDIO bus - Ethernet disabled\n");
        return -2;
    }
    uart_dec("[GENET] PHY address: ", (uint32_t)g_phy);
    uart_hex("[GENET] PHY id: ", g_phy_id);          // BCM54213PE = 0x600D84A2
    if (phy_reset() < 0) {
        uart_puts("[GENET] PHY reset failed\n");
        return -3;
    }
    log_phy_delays("after reset");
#if GENET_SELFTEST
    selftest();
#endif
    if (phy_start_aneg() < 0) {
        uart_puts("[GENET] PHY autonegotiation start failed\n");
        return -3;
    }
    log_phy_delays("in use");
    if (g_max_speed < 1000) uart_puts("[GENET] advertising 10/100 only\n");

    g_link.up = 0; g_link.speed = 0; g_link.full_duplex = 0;
    g_ready = 1;
    uart_puts("[GENET] ready, autonegotiating\n");
    return 0;
}

int genet_link_poll(genet_link *st) {
    int changed = 0;
    if (g_ready) {
        // BMSR link status is latched-low: the first read reports a drop since the
        // last read, the second the current state.
        mdio_read(g_phy, MII_BMSR);
        int bmsr = mdio_read(g_phy, MII_BMSR);
        int up = bmsr >= 0 && (bmsr & BMSR_LSTATUS) && (bmsr & BMSR_ANEGCOMPLETE);
        if (up && !g_link.up) {
            genet_link l = { 1, 0, 0 };
            phy_resolve(&l);
            if (l.speed) {
                g_link = l;
                mac_link_up(&g_link);
                changed = 1;
                uart_dec("[GENET] link up, Mbit/s: ", (uint32_t)l.speed);
                uart_puts(l.full_duplex ? "[GENET] full duplex\n" : "[GENET] half duplex\n");
                g_up_t = clo();
                g_up_mib_rx = RD(MIB_RX(MIBR_POK));
                g_up_rx_prod = RD(RDMA_RING + RDMA_PROD_INDEX) & 0xFFFF;
                g_watch_done = 0;
                genet_diag_dump("link up");
            } else {
                static int warned;
                if (!warned++) uart_puts("[GENET] link up but no common speed resolved\n");
            }
        } else if (!up && g_link.up) {
            g_link.up = 0; g_link.speed = 0; g_link.full_duplex = 0;
            mac_link_down();
            changed = 1;
            uart_puts("[GENET] link down\n");
        }
    }
    if (st) *st = g_link;
    return changed;
}

int genet_send(const void *frame, int len) {
    if (!g_ready || !g_link.up) return -1;
    if (len < 14 || len > GENET_MAX_FRAME) return -2;
    return tx_queue(frame, len);
}

int genet_recv(const uint8_t **frame) {
    if (!g_ready) return 0;
    if (rx_pending) genet_recv_done();                // caller forgot: don't stall the ring
    int n = rx_take(frame);
    if (n > 0) rx_pending = 1;
    return n;
}

void genet_recv_done(void) {
    if (!rx_pending) return;
    rx_pending = 0;
    rx_advance();
}

void genet_set_promisc(int on) {
    if (g_ready) set_promisc(on);
}

// One-shot check 8 s after link up: the MAC counts good frames off the wire,
// but the DMA delivered none - i.e. the receive filter (or the DMA) drops
// everything, broadcasts included. Fall back to promiscuous mode (the Ethernet
// layer drops unicast frames that are not ours).
void genet_watch(void) {
    if (!g_ready || !g_link.up || g_watch_done) return;
    if (clo() - g_up_t < 8000000) return;
    g_watch_done = 1;
    uint32_t mib  = RD(MIB_RX(MIBR_POK)) - g_up_mib_rx;
    uint32_t prod = ((RD(RDMA_RING + RDMA_PROD_INDEX) & 0xFFFF) - g_up_rx_prod) & 0xFFFF;
    lbuf l = { .n = 0 };
    lb_kd(&l, "[GENET] 8 s after link up: MAC got good frames +", mib);
    lb_kd(&l, ", DMA delivered +", prod);
    lb_kd(&l, ", sent ", g_stats.tx_frames);
    lb_end(&l);
    if (mib >= 3 && prod == 0 && !g_promisc) {
        uart_puts("[GENET] receive filter drops everything - switching to promiscuous mode\n");
        genet_set_promisc(1);
    }
    if (mib == 0)
        uart_puts("[GENET] the MAC has received nothing at all - RX path (RGMII RX / PHY) suspect\n");
}

void genet_diag_dump(const char *why) {
    if (!g_ready) return;
    lbuf l = { .n = 0 };
    lb_s(&l, "[GENET] diag ("); lb_s(&l, why); lb_s(&l, "):");
    lb_kx(&l, " CMD=", RD(UMAC_CMD), 8);
    lb_kx(&l, " OOB=", RD(EXT_RGMII_OOB_CTRL), 8);
    lb_kx(&l, " PORT=", RD(SYS_PORT_CTRL), 8);
    lb_kx(&l, " RBUF=", RD(RBUF_CTRL), 8);
    lb_kx(&l, " TBUF=", RD(TBUF_CTRL), 8);
    lb_kx(&l, " MDF=", RD(UMAC_MDF_CTRL), 8);
    lb_end(&l);

    uint32_t rp = RD(RDMA_RING + RDMA_PROD_INDEX);
    lb_kd(&l, "[GENET]   rx ring: prod ", rp & 0xFFFF);
    lb_kd(&l, " hw-discard ", rp >> 16);
    lb_kd(&l, " cons ", RD(RDMA_RING + RDMA_CONS_INDEX) & 0xFFFF);
    lb_kd(&l, " ours ", rx_c_index);
    lb_kx(&l, " dma ctrl/sts ", RD(RDMA_CTRL_BASE + DMA_CTRL), 8);
    lb_kx(&l, "/", RD(RDMA_CTRL_BASE + DMA_STATUS), 8);
    lb_kd(&l, " | tx ring: prod ", RD(TDMA_RING + TDMA_PROD_INDEX) & 0xFFFF);
    lb_kd(&l, " cons ", RD(TDMA_RING + TDMA_CONS_INDEX) & 0xFFFF);
    lb_kx(&l, " dma ctrl/sts ", RD(TDMA_CTRL_BASE + DMA_CTRL), 8);
    lb_kx(&l, "/", RD(TDMA_CTRL_BASE + DMA_STATUS), 8);
    lb_end(&l);

    lb_kd(&l, "[GENET]   MIB rx: all ", RD(MIB_RX(MIBR_PKT)));
    lb_kd(&l, " good ", RD(MIB_RX(MIBR_POK)));
    lb_kd(&l, " bcast ", RD(MIB_RX(MIBR_BCA)));
    lb_kd(&l, " ucast ", RD(MIB_RX(MIBR_UC)));
    lb_kd(&l, " fcs-err ", RD(MIB_RX(MIBR_FCS)));
    lb_kd(&l, " align ", RD(MIB_RX(MIBR_ALN)));
    lb_kd(&l, " code ", RD(MIB_RX(MIBR_CDE)));
    lb_kd(&l, " oversize ", RD(MIB_RX(MIBR_OVR)));
    lb_kd(&l, " | rbuf ovfl ", RD(RBUF_OVFL_CNT));
    lb_kd(&l, " err ", RD(RBUF_ERR_CNT));
    lb_end(&l);

    lb_kd(&l, "[GENET]   MIB tx: all ", RD(MIB_TX(MIBT_PKT)));
    lb_kd(&l, " good ", RD(MIB_TX(MIBT_POK)));
    lb_kd(&l, " bcast ", RD(MIB_TX(MIBT_BCA)));
    lb_kd(&l, " | driver rx ", g_stats.rx_frames);
    lb_kd(&l, " err ", g_stats.rx_errors);
    lb_kd(&l, " discard ", g_stats.rx_discards);
    lb_kd(&l, " tx ", g_stats.tx_frames);
    lb_kd(&l, " busy ", g_stats.tx_busy);
    lb_s(&l, g_promisc ? " promisc" : "");
    lb_end(&l);

    mdio_read(g_phy, MII_BMSR);
    lb_kx(&l, "[GENET]   PHY: BMSR=", (uint32_t)mdio_read(g_phy, MII_BMSR) & 0xFFFF, 4);
    lb_kx(&l, " BMCR=", (uint32_t)mdio_read(g_phy, MII_BMCR) & 0xFFFF, 4);
    lb_kx(&l, " LPA=", (uint32_t)mdio_read(g_phy, MII_LPA) & 0xFFFF, 4);
    lb_kx(&l, " STAT1000=", (uint32_t)mdio_read(g_phy, MII_STAT1000) & 0xFFFF, 4);
    lb_kx(&l, " AUXSTAT=", (uint32_t)mdio_read(g_phy, MII_BCM54XX_AUX_STAT) & 0xFFFF, 4);
    lb_kd(&l, " wire-rx-errors(since last) ", (uint32_t)mdio_read(g_phy, MII_BCM54XX_RECERR) & 0xFFFF);
    lb_end(&l);
}

uint32_t genet_phy_id(void) { return g_ready ? g_phy_id : 0; }

const genet_stats *genet_get_stats(void) { return &g_stats; }
