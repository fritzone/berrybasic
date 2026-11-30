# Running BerryBasic on a real Raspberry Pi 4

BerryBasic is developed under QEMU (`make run`) but also runs on real Pi 4
hardware. This document explains how to build a bootable SD card and what works
/ doesn't on real silicon.

## Build a bootable SD-card image

```sh
make            # build build/kernel8.img
make sdimage    # build berrybasic-sd.img (downloads Pi 4 firmware on first run)
make flash      # interactively flash that image to a removable card (safe picker)
```

`make sdimage` produces `berrybasic-sd.img`: an MBR disk with one bootable FAT32
partition containing

| file          | what it is                                            |
|---------------|-------------------------------------------------------|
| `start4.elf`  | Pi 4 GPU firmware (fetched from raspberrypi/firmware) |
| `fixup4.dat`  | companion linker data for `start4.elf`                |
| `config.txt`  | boot configuration (`boot/config.txt`)                |
| `kernel8.img` | our bare-metal kernel                                 |
| `*.BAS`       | any programs in `examples/` (and your saved programs) |

The Pi 4 boot ROM + on-board EEPROM load `start4.elf`, which reads `config.txt`
and runs `kernel8.img`. No `bootcode.bin` is needed on the Pi 4 (it lives in the
SoC). The same FAT32 partition is what BASIC `SAVE`/`LOAD`/`CAT` use, so the card
is also your disk.

## Flash it

The easy, safe way - an interactive helper that lists removable devices (size /
bus / model), **excludes the disk your system is running from**, makes you
re-type the device name to confirm, then wipes old partition tables and writes
the image:

```sh
make flash        # builds the image if needed, then runs tools/flashsd.sh
```

Pick the device whose **SIZE matches your real card** (a "32 GB" card shows as
~29.7G). This avoids the classic trap of flashing a USB stick while the Pi boots
a different SD card.

<details>
<summary>Manual way (if you prefer raw <code>dd</code>)</summary>

```sh
# find your card with lsblk; BE SURE of the device name!  (/dev/sda is often
# the system disk - confirm size/TRAN: lsblk -o NAME,SIZE,TRAN,MODEL /dev/sdX)
sudo wipefs -a /dev/sdX                        # erase any old MBR/GPT signatures
sudo sgdisk --zap-all /dev/sdX 2>/dev/null || true   # nuke leftover GPT (incl. backup)
sudo dd if=berrybasic-sd.img of=/dev/sdX bs=4M conv=fsync status=progress
sudo sync
```
</details>

The `wipefs`/`sgdisk` step matters on cards that previously held a GPT (most
pre-formatted / ex-Raspberry-Pi-OS cards): a 256 MiB image written with `dd`
does **not** erase the backup GPT header at the end of a large card, and that
leftover is enough to make the Pi boot ROM read the wrong (empty) filesystem
and print **"Firmware not found"**. See *Troubleshooting* below.

Verify before booting - this must show exactly one `0x0c` partition at sector
2048 and **no** "GPT" warning:

```sh
sudo fdisk -l /dev/sdX
```

Insert the card, connect a display (HDMI0, the port nearest USB-C) and power up.

### Reading the card on your PC (mounting)

The filesystem lives in a **partition**, not at the start of the disk, so you
cannot `mount -o loop berrybasic-sd.img` directly - that hits the MBR and fails
with *"wrong fs type, bad superblock"*. Use one of:

```sh
# the .img file: mount the partition by its 1 MiB offset (2048 * 512)
sudo mount -o loop,offset=1048576 berrybasic-sd.img /mnt/raspimg

# a flashed card: mount the partition device (note the trailing 1), not the disk
sudo mount /dev/sdX1 /mnt/raspimg
```

Or skip mounting entirely and use mtools against the image:

```sh
MTOOLS_SKIP_CHECK=1 mdir  -i berrybasic-sd.img@@1048576 ::
MTOOLS_SKIP_CHECK=1 mcopy -i berrybasic-sd.img@@1048576 ::BOOTLOG.TXT .
```

> After `dd`, if the kernel can't re-read the partition table (`partprobe` says
> *"device is in use"* / `BLKRRPART: busy`), an old partition of the card is
> still mounted - `sudo umount /dev/sdX*` then re-insert the card.

## What works on real hardware

- **Display** – HDMI framebuffer (800x600 by default; override with
  `make CFLAGS_EXTRA="-DFB_WIDTH=1024 -DFB_HEIGHT=768"`). The framebuffer region
  is mapped non-cacheable (`mmu_set_noncached`) so CPU writes are coherent with
  the GPU scan-out.
- **SD card LOAD/SAVE** – the driver probes the Pi 4 EMMC2 controller
  (`0xFE340000`) first, falling back to the legacy controller QEMU uses. Mailbox
  buffers get cache maintenance (`dcache_clean_inval`) so GPU/CPU stay coherent.
- **Serial console** – `enable_uart=1` gives a 115200 8N1 console on GPIO14/15
  (pins 8/10). Useful for headless bring-up.

## USB keyboard, mouse and touchpad

Two USB paths are tried at boot:

1. **USB-C port** via the **DWC2 OTG controller** (this is also what QEMU
   emulates). Tried first. It handles a keyboard and a mouse plugged straight
   in, or behind one *full-speed* hub. It has no split transactions, so a
   keyboard or mouse behind a *high-speed* (USB 2.0) hub does **not** work
   here; the boot log says so (`[HUB] ... not supported on the USB-C port`).
2. **USB-A ports** via the **VL805 xHCI controller on PCIe**: `drivers/pcie.c`
   brings up the BCM2711 PCIe root complex, and `drivers/xhci.c` enumerates
   every device through hubs at any depth. The USB-A ports themselves sit behind
   an onboard hub, and a laptop shell such as the CrowView Note adds its own hub
   with the keyboard and touchpad behind it. Tried if no USB-C keyboard is found.

On the USB-A path:

- **Keyboards**: any number, boot protocol or (via the report descriptor)
  report protocol, including N-key-rollover keyboards.
- **Pointers**: boot mice, and anything whose report descriptor describes a
  pointer. That covers touchpads (in their default mouse mode, or as a
  digitizer), tablets and touch screens (absolute position).
  `drivers/hid_parse.c` reads the report descriptor.
- **Hot-plug** at any depth: devices plugged in or out after boot are noticed
  within a second (a corner toast says so). Unplugging a hub removes everything
  behind it.
- **Hub ports** are brought up the way RISC OS, NetBSD and Linux do it
  (`drivers/hub_port.c`). The connection is debounced and given 300 ms in all to
  power up, and after a reset the driver waits for the hub to report it over
  (`C_PORT_RESET`) before reading the port. Failed resets are retried and the
  port is power-cycled as a last resort. A device that still won't come up is
  retried in the background at 2, 4, 8, 16 and then every 30 s, until it is
  unplugged. Each device takes about half a second to bring up.
- **Port changes** come from each hub's status-change endpoint, as on Linux and
  RISC OS, and are acted on within about 0.1 s. Ports are not polled, except
  on a hub without that endpoint (once a second).
- **Multi-TT hubs** (one transaction translator per port, such as the CrowView
  Note's Terminus FE2.1) are switched to multi-TT mode, as Linux, Windows and
  macOS do. If a device behind such a hub won't come up in that mode, a single
  TT is used from then on (the hub's log line says which mode is in use). In
  testing, the CrowView's hub was much less stable with a single TT.
- **Keyboard and pointer endpoints** keep several transfers queued at all
  times, and their doorbells are rung only when a transfer is queued. An older
  version also re-rang them after every 64 ms of quiet; behind a hub's TT that
  can start a split transaction while the hub still holds a pending one, and
  the CrowView's hub dropped off the bus when data arrived after a quiet spell.
- **Recovery**: a device that drops off the bus and comes back, or whose port
  its hub disables, is enumerated again. So is a device whose transfers fail
  for a whole second: its port is reset first. If its hub has stopped
  answering too, the hub is recovered from its own parent port (the onboard
  hub from its root port). Recovery is limited to 5 times a minute per port,
  with the log line saying why it happened, how long the device had been up
  and what its port's status was.
- **Power**: the firmware's under-voltage flags are checked once a second and
  logged when they change (`[BOARD] power flags`, bit 0 = under-voltage now,
  bit 16 = since the last check). A hub browning out drops off the bus, so
  match these lines against any drops.

So a keyboard in any USB-A port should work. If it doesn't, the **UART serial
console** always works as a fallback terminal.

> **Reading the boot log:** the PCIe + xHCI bring-up can only run on real
> hardware (QEMU's `raspi4b` has no PCIe). Every device gets one line with its
> port path, speed, VID:PID and class, e.g. `[USB] 1.3.2 LS 258a:002a class 00`
> (root port 1, onboard-hub port 3, then port 2 of the next hub). Before it, a
> `[HUB] ... port N:` line traces the port's reset as `status/change@ms`
> samples (USB 2.0 hub port status bits, e.g. `0503` = connected, enabled,
> powered, high speed; change `0010` = reset over); a port that fails gets one
> such line per reset. Then
> `[HID] ...` lines say what each HID interface was taken for. A report-protocol
> device's report descriptor is logged in hex, and so are a pointer's first
> reports. A `[USB] device tree:` summary follows. The PCIe outbound window is
> mapped at CPU `0x6_00000000`, which is why the MMU uses a 39-bit VA (`mmu.c`,
> `T0SZ=25`).

**Testing without a Pi.** `drivers/test/xhci/run.sh` runs the real
`drivers/xhci.c` on QEMU's `virt` machine, whose generic xHCI controller stands
in for the VL805. It covers nested hubs, keyboard, mouse and tablet, hot-plug
(through the hubs' status-change endpoints), a device that drops off the bus and
comes straight back, and STALL recovery (32 checks, about 3 minutes). QEMU's
hubs are full speed, so multi-TT mode cannot be tested there. They also reset instantly, so
`drivers/test/hub/run.sh` tests the hub port bring-up on the host against
simulated hubs: slow ones, devices that drop off during the reset, refused
requests, dead ports. One case reproduces the Pi 4 onboard hub failing to
bring up the CrowView Note's hub under the old reset loop.
`drivers/test/hid/run.sh` unit-tests the report descriptor parser on the host.

## Ethernet and networking

The onboard Gigabit port is the BCM2711's **GENET v5** MAC (`0xFD580000`) with
a **BCM54213PE** PHY at MDIO address 1. `drivers/genet.c` is a polled driver
(one RX and one TX DMA ring, 256 descriptors each); `drivers/eth.c` is the
Ethernet layer above it (`include/eth.h`), and `net/` is BerryBasiC's own IPv4
stack on top (ARP, ICMP, UDP, TCP, DHCP, DNS). The whole picture, the BASIC
`NET…` keywords and the C `<net.h>` API are in **[Networking.md](Networking.md)**.

- The MAC address comes from the firmware (mailbox tag `0x00010003`).
- Boot only starts autonegotiation and DHCP and waits for neither. The link and
  the address arrive a few seconds later and are picked up from the input loop
  (like USB hot-plug), so plugging the cable in later works too. Toasts show the
  link speed and then the address; unplugging shows *Ethernet cable unplugged*.
- `NETSTAT` shows the state; `ping <router>` (the `/SYS/PING.POD` command) checks the path out. Every step logs a `[GENET]` / `[ETH]` / `[NET]`
  line, written to `BOOTLOG.TXT` (also on each link or address change):
  controller revision, PHY id (`600D84A2`), link speed, the DHCP lease, gateway
  and DNS server.
- A USB CDC-ECM Ethernet adapter on the USB-C (DWC2) port is used when the onboard
  port cannot be brought up (`drivers/usb_net.c`); this is also how `make run`
  gives QEMU a network.
- GENET exists only on real hardware: QEMU's `raspi4b` has no model of it, so
  there the network comes from that USB adapter (`make run` adds QEMU's
  `usb-net`), or is loopback-only without one (`localhost` still works).

**Testing it** from a Linux PC on the same LAN: `ping` the address `NETSTAT`
shows, or run `/EXAMPLES/NETWORK/CHATSRV.BAS` and `telnet <pi> 2323`. Below IP,
the Ethernet layer also answers raw frames of the experimental EtherType
`0x88B5` (`BBPING…` → `BBPONG…`) and broadcasts a `BBHELLO <mac> <speed>` frame
whenever its link comes up - useful if IP itself misbehaves:

```bash
sudo tools/ethtest.py eth0                  # broadcast pings; prints the Pi's MAC + RTT
sudo tools/ethtest.py eth0 dc:a6:32:xx:xx:xx -n 200 -s 1400   # unicast, full-size frames
sudo tools/ethtest.py eth0 --listen         # then replug the Pi's cable: shows BBHELLO
```

If pings time out at 1000 Mbit/s but work when the PC forces 100 Mbit/s, try
`GENET_ID_MODE_DIS 1` in `drivers/genet.c` (RGMII TX clock delay; see the
comment there).

## Reading the boot log without a serial cable

The kernel writes the entire boot log to **`BOOTLOG.TXT`** in the root of the SD
card's FAT partition on every boot. So to diagnose the USB-A keyboard (or
anything else) with no serial adapter:

1. Power on the Pi, wait a few seconds, power off.
2. Move the SD card to your PC and open **`BOOTLOG.TXT`**.

It contains everything that would have gone to the serial console — the `[BOOT]`,
`[SD]`, `[USB]`, `[PCIE]` and `[XHCI]` lines. The log is flushed:

- after the keyboard probe (so you always get boot + SD + USB even if USB-A
  detection just quietly fails), and
- again after the USB-A bring-up (the full log), and
- on USB plug events, network changes and USB diagnostics, and
- once the log has been quiet for 5 seconds (so waiting 5 s before pulling the
  power keeps everything, typed text included), and
- from the exception handler if the kernel crashes (the fault details land in the
  file too).

If `BOOTLOG.TXT` doesn't appear at all, the SD write path itself failed — which
is itself useful information (it means the EMMC2 driver, not USB, is the problem).

Paste the contents back and the failing stage can be pinpointed.

## Troubleshooting boot

The Pi 4 prints two very different kinds of log to the HDMI screen, and it helps
to know which one you're looking at:

1. **The GPU bootloader / EEPROM** (Pi firmware) runs *first*. It reads the SD
   card, loads `start4.elf`, then `config.txt`, then `kernel8.img`. Its log
   looks like `SD: card detected ...`, `part: 0 mbr [...]`, `fw: start.elf
   fixup.dat`, `Boot mode: ...`, `USB2 root HUB ...`. **This is not our code.**
2. **Our kernel** (`kernel8.img`) runs only after the firmware hands off, and
   only *then* do `BOOTLOG.TXT` and the `[BOOT]`/`[SD]`/`[PCIE]`/`[XHCI]` lines
   appear.

So if you see firmware log but **no `BOOTLOG.TXT` is written**, the firmware
never reached our kernel - it's a *firmware-loading* problem, not a kernel bug.
Common cases:

| symptom in the firmware log | cause | fix |
|---|---|---|
| `part: 0 mbr [0xee:...]` | sector 0 is a **GPT protective MBR** - leftover GPT from the card's old format | `wipefs -a` + `sgdisk --zap-all`, then re-flash (see *Flash it*) |
| `root dir ... entries 0` + a huge `c-count` | firmware is reading the **wrong/empty** filesystem (the old big partition), not our 255 MiB one | same as above |
| `Firmware not found` | `start4.elf`/`fixup4.dat` not found in the partition the firmware read | same as above; verify `fdisk -l` shows one `0x0c` part at 2048 |
| `HUB ... init` / `xHC-CMD err: ... type: 11` after "Firmware not found" | the **firmware's** own fallback "boot from USB mass storage" attempt - *not* our xHCI driver | irrelevant; fix the SD boot above |

The fastest way to confirm the card is bootable: with it in your PC,
`sudo fdisk -l /dev/sdX` must show exactly one bootable `W95 FAT32 (LBA)`
partition at sector 2048 and no GPT warning, and `start4.elf` + `config.txt` +
`kernel8.img` must be visible in that partition.

## Differences from QEMU (for the curious)

QEMU's `raspi4b` doesn't model the CPU caches and wires the SD card to the legacy
SDHCI controller, so a few things differ on real silicon. These are all handled:

| concern            | QEMU                | real Pi 4            | handled by                         |
|--------------------|---------------------|----------------------|------------------------------------|
| SD controller      | legacy `0xFE300000` | EMMC2 `0xFE340000`   | `sd_init` probes both              |
| SD base clock      | lenient             | real rate            | mailbox `query_base_clock`         |
| framebuffer cache  | coherent            | needs non-cacheable  | `mmu_set_noncached` on the FB      |
| mailbox cache      | coherent            | needs maintenance    | `dcache_clean_inval` in `mbox_call`|
| exception level    | EL2/EL1             | EL2                  | `boot.S` drops EL3/EL2 -> EL1      |
