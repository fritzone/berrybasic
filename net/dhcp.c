#include "inet_int.h"

// ---------------------------------------------------------------------------
// DHCP client (RFC 2131 / 2132).
//
//   INIT -> SELECTING (DISCOVER) -> REQUESTING (REQUEST) -> BOUND
//   BOUND -T1-> RENEWING (unicast REQUEST) -T2-> REBINDING (broadcast) -> expiry: INIT
//   link up again with a lease -> REBOOTING (broadcast REQUEST for the same address)
//
// Retransmissions back off 2, 4, 8, 16 s (capped, with jitter). We ask for the
// broadcast flag, so replies arrive before we have an address. Options used:
// subnet mask, router, DNS servers, lease / T1 / T2, server id; we send a
// client id (the MAC), a host name ("berrybasic") and a parameter request list.
// ---------------------------------------------------------------------------

#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68
#define MAGIC            0x63825363u

enum { D_OFF, D_INIT, D_SELECTING, D_REQUESTING, D_BOUND, D_RENEWING, D_REBINDING, D_REBOOTING };

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM };

static int       g_st = D_OFF;
static uint32_t  g_xid;
static int       g_tries;
static uint64_t  g_next;         // next (re)transmission
static uint64_t  g_t1, g_t2, g_expire;
static uint64_t  g_started;      // when this exchange began (the "secs" field)
static inet_ip g_offer, g_server;
static inet_ip g_lease_ip;     // address of the current/last lease (0 = none)
static uint8_t   g_msg[548];

static const char HOSTNAME[] = "berrybasic";

static void schedule(void) {
    int s = 2 << (g_tries < 4 ? g_tries : 4);         // 2, 4, 8, 16, 32 s
    if (s > 16) s = 16;
    g_next = g_now + (uint64_t)s * 1000000 + (net_rand() % 1000000);
    g_tries++;
}

static int put_opt(uint8_t *o, int i, int code, const void *v, int n) {
    o[i++] = (uint8_t)code; o[i++] = (uint8_t)n;
    net_copy(o + i, v, n);
    return i + n;
}

static void send_msg(int type, inet_ip ciaddr, inet_ip req_ip, inet_ip server, inet_ip dst) {
    uint8_t *m = g_msg;
    net_zero(m, sizeof g_msg);
    m[0] = 1; m[1] = 1; m[2] = 6; m[3] = 0;           // BOOTREQUEST, Ethernet
    wr32(m + 4, g_xid);
    uint64_t secs = (g_now - g_started) / 1000000;
    wr16(m + 8, (uint32_t)(secs > 65535 ? 65535 : secs));
    wr16(m + 10, ciaddr ? 0 : 0x8000);                // broadcast replies until we have an address
    wr32(m + 12, ciaddr);
    net_copy(m + 28, eth_mac(), 6);                   // chaddr
    wr32(m + 236, MAGIC);
    int i = 240;
    uint8_t t = (uint8_t)type;
    i = put_opt(m, i, 53, &t, 1);
    uint8_t cid[7]; cid[0] = 1; net_copy(cid + 1, eth_mac(), 6);
    i = put_opt(m, i, 61, cid, 7);
    uint8_t ip4[4];
    if (req_ip) { wr32(ip4, req_ip); i = put_opt(m, i, 50, ip4, 4); }
    if (server) { wr32(ip4, server); i = put_opt(m, i, 54, ip4, 4); }
    uint8_t mx[2]; wr16(mx, 1500);
    i = put_opt(m, i, 57, mx, 2);
    i = put_opt(m, i, 12, HOSTNAME, (int)sizeof HOSTNAME - 1);
    static const uint8_t prl[] = { 1, 3, 6, 15, 51, 58, 59 };
    i = put_opt(m, i, 55, prl, (int)sizeof prl);
    m[i++] = 255;
    if (i < 300) i = 300;                             // BOOTP minimum
    udp_output(DHCP_CLIENT_PORT, dst, DHCP_SERVER_PORT, m, i);
}

static void begin(int st) {
    g_st = st;
    g_tries = 0;
    g_xid = net_rand();
    g_started = g_now;
    g_next = g_now;                                   // transmit at the next tick
}

static void drop_lease(void) {
    if (g_ip) net_log("DHCP: lease lost");
    inet_set_addr(0, 0, 0, 0, 0);
    g_lease_ip = 0;
}

static const char *msg_name(int t) {
    static const char *n[] = { "?", "DISCOVER", "OFFER", "REQUEST", "DECLINE", "ACK", "NAK", "RELEASE", "INFORM" };
    return t >= 1 && t <= 8 ? n[t] : n[0];
}

static void transmit(void) {
    static const char *st_name[] = { "off", "init", "selecting", "requesting", "bound",
                                     "renewing", "rebinding", "rebooting" };
    {
        char b[64]; int n = 0;
        const char *p = "DHCP: transmit, state ";
        while (*p) b[n++] = *p++;
        for (p = st_name[g_st]; *p; ) b[n++] = *p++;
        for (p = ", try "; *p; ) b[n++] = *p++;
        b[n] = 0;
        net_log_num(b, (long)g_tries + 1);
    }
    switch (g_st) {
        case D_SELECTING:
            send_msg(DISCOVER, 0, g_lease_ip, 0, 0xFFFFFFFFu);
            break;
        case D_REQUESTING:
            if (g_tries >= 4) { begin(D_SELECTING); send_msg(DISCOVER, 0, 0, 0, 0xFFFFFFFFu); break; }
            send_msg(REQUEST, 0, g_offer, g_server, 0xFFFFFFFFu);
            break;
        case D_REBOOTING:
            if (g_tries >= 3) { drop_lease(); begin(D_SELECTING); send_msg(DISCOVER, 0, 0, 0, 0xFFFFFFFFu); break; }
            send_msg(REQUEST, 0, g_lease_ip, 0, 0xFFFFFFFFu);
            break;
        case D_RENEWING:
            send_msg(REQUEST, g_ip, 0, 0, g_server);
            break;
        case D_REBINDING:
            send_msg(REQUEST, g_ip, 0, 0, 0xFFFFFFFFu);
            break;
    }
    schedule();
}

static void on_reply(inet_ip src, int sport, const uint8_t *m, int len) {
    (void)sport;
    static int ignored;
    if (len < 240 || m[0] != 2 || rd32(m + 4) != g_xid || rd32(m + 236) != MAGIC) {
        if (ignored < 8) { ignored++; net_log_ip("DHCP: ignored a reply (not for our xid) from ", src); }
        return;
    }
    for (int k = 0; k < 6; k++) if (m[28 + k] != eth_mac()[k]) {
        if (ignored < 8) { ignored++; net_log_ip("DHCP: ignored a reply (other chaddr) from ", src); }
        return;
    }
    int type = 0;
    inet_ip mask = 0, router = 0, dns0 = 0, dns1 = 0, server = 0;
    uint32_t lease = 0, t1 = 0, t2 = 0;
    for (int i = 240; i < len;) {
        int c = m[i];
        if (c == 255) break;
        if (c == 0) { i++; continue; }
        if (i + 1 >= len) break;
        int n = m[i + 1];
        const uint8_t *v = m + i + 2;
        if (i + 2 + n > len) break;
        switch (c) {
            case 53: if (n >= 1) type = v[0]; break;
            case 1:  if (n >= 4) mask = rd32(v); break;
            case 3:  if (n >= 4) router = rd32(v); break;
            case 6:  if (n >= 4) dns0 = rd32(v); if (n >= 8) dns1 = rd32(v + 4); break;
            case 51: if (n >= 4) lease = rd32(v); break;
            case 58: if (n >= 4) t1 = rd32(v); break;
            case 59: if (n >= 4) t2 = rd32(v); break;
            case 54: if (n >= 4) server = rd32(v); break;
        }
        i += 2 + n;
    }
    inet_ip yi = rd32(m + 16);
    {
        char b[48]; int n = 0;
        const char *p = "DHCP: got ";
        while (*p) b[n++] = *p++;
        for (p = msg_name(type); *p; ) b[n++] = *p++;
        for (p = " from "; *p; ) b[n++] = *p++;
        b[n] = 0;
        net_log_ip(b, server ? server : src);
        if (yi) net_log_ip("DHCP:   offered/assigned address ", yi);
    }

    if (type == OFFER && g_st == D_SELECTING && yi) {
        g_offer = yi;
        g_server = server;
        g_st = D_REQUESTING;
        g_tries = 0;
        transmit();
        return;
    }
    if (type == NAK && (g_st == D_REQUESTING || g_st == D_REBOOTING ||
                        g_st == D_RENEWING || g_st == D_REBINDING)) {
        net_log("DHCP: NAK, starting over");
        drop_lease();
        begin(D_SELECTING);
        return;
    }
    if (type == ACK && g_st >= D_REQUESTING && yi) {
        if (!mask) mask = (yi >> 24) < 128 ? 0xFF000000u : (yi >> 24) < 192 ? 0xFFFF0000u : 0xFFFFFF00u;
        if (!lease) lease = 3600;
        if (lease == 0xFFFFFFFFu) lease = 0x7FFFFFFF;  // "infinite"
        if (!t1 || t1 >= lease) t1 = lease / 2;
        if (!t2 || t2 >= lease || t2 <= t1) t2 = lease - lease / 8;
        int changed = yi != g_ip;
        if (server) g_server = server;
        g_lease_ip = yi;
        g_st = D_BOUND;
        g_t1 = g_now + (uint64_t)t1 * 1000000;
        g_t2 = g_now + (uint64_t)t2 * 1000000;
        g_expire = g_now + (uint64_t)lease * 1000000;
        inet_set_addr(yi, mask, router, dns0, dns1);
        if (changed) {
            net_log_ip("DHCP: address ", yi);
            net_log_ip("DHCP: gateway ", router);
            net_log_ip("DHCP: DNS ", dns0);
            net_log_num("DHCP: lease seconds ", (long)lease);
            arp_announce();
        }
    }
}

void dhcp_start(void) {
    if (g_st == D_OFF) {
        udp_unbind_cb(DHCP_CLIENT_PORT);
        udp_bind_cb(DHCP_CLIENT_PORT, on_reply);
    }
    g_lease_ip = 0;
    begin(eth_link_up() ? D_SELECTING : D_INIT);
}

void dhcp_stop(void) {
    if (g_st == D_OFF) return;
    udp_unbind_cb(DHCP_CLIENT_PORT);
    g_st = D_OFF;
}

int dhcp_running(void) { return g_st != D_OFF; }
int dhcp_state(void)   { return g_st; }

void dhcp_link(int up) {
    if (g_st == D_OFF) return;
    if (!up) {                                        // wait; keep the lease for a REBOOT
        if (g_st != D_INIT) g_st = D_INIT;
        return;
    }
    if (g_lease_ip && g_now < g_expire) begin(D_REBOOTING);
    else { g_lease_ip = 0; begin(D_SELECTING); }
}

void dhcp_tick(void) {
    if (g_st == D_OFF || g_st == D_INIT || !eth_link_up()) return;
    if (g_st >= D_BOUND && g_st != D_REBOOTING) {
        if (g_now >= g_expire) { drop_lease(); begin(D_SELECTING); return; }
        if (g_st == D_BOUND && g_now >= g_t1) { g_st = D_RENEWING; g_tries = 0; g_next = g_now; g_xid = net_rand(); g_started = g_now; }
        if (g_st == D_RENEWING && g_now >= g_t2) { g_st = D_REBINDING; g_tries = 0; g_next = g_now; }
        if (g_st == D_BOUND) return;
    }
    if (g_now >= g_next) transmit();
}
