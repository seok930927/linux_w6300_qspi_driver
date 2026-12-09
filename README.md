# W6300 Linux SPI/QSPI Ethernet Driver

An out-of-tree kernel module that exposes the W6300 as a Linux network interface on the Raspberry Pi 5.
It applies the **collect received data in bulk → split frames in host memory** design of [W5500_Driver](https://github.com/seok930927/W5500_Driver) to the W6300.

**Status: initial implementation, not validated on hardware.** The module build and the protocol boundary tests were checked against Linux 6.12 headers. The ARM64 build on a Raspberry Pi 5, QSPI waveforms, DHCP and real TX/RX performance have not been measured yet. See the [validation record](docs/VALIDATION.md) for test details.

## What does this driver provide?

```mermaid
flowchart TD
    A[Linux TCP/IP and applications] <--> B[W6300 MACRAW network driver]
    B <--> C[Linux SPI API]
    C <--> D[RP1 SPI0 controller and DMA]
    D <--> E[W6300 Ethernet]
```

- Loading `w6300.ko` and registering the device creates an interface such as `eth1` or `enx...`. The actual name depends on OS policy.
- TCP/UDP/IPv4/IPv6 are handled by the **Linux network stack**. This driver does not expose the W6300 TOE socket API.
- QSPI uses the RP1 hardware SPI0. No user-space `piolib`/PIO program is used.
- Plain SPI is also supported. If the DT TX/RX bus widths are both 1 the driver uses SPI; if both are 4 it uses QSPI. It never switches transfer mode on its own after a failure.
- **Plain SPI is the default.** Despite the repository name, QSPI is enabled only when the QSPI overlay is selected.

## Implementation

| Item | Implementation |
|---|---|
| W6300 init | Checks major CIDR `0x6100` and minor CIDR2 `0x11`, soft reset, MAC setup |
| MACRAW | Socket 0, RX 32 KiB / TX 32 KiB, all other sockets disabled |
| RX | Stable read of the received size, bulk data collection, cached RX_RD, receive space returned in batches |
| Frame splitting | 2-byte PACKET INFO, partial header/frame retained, length validation |
| Ring buffer | Split at the 32 KiB boundary, 16-bit RX/TX pointer wrap |
| TX | One SEND in flight, statistics and queue wake on SENDOK, short-frame padding |
| Interrupt | Active-low INTn; no SPI calls in hard IRQ context |
| Recovery | Re-initialization and retry on SPI error, invalid length or TX timeout |
| Link | Periodic PHYSR link check, reflected in carrier state |

VLAN/jumbo frames, checksum offload, TOE, suspend/resume and WOL are out of scope for this version. The maximum MTU is 1500. The hardware MAC filter is left off and Linux filters received frames.

## Raspberry Pi 5 wiring

The table uses BCM GPIO numbers. Check the actual pin names and power requirements of your W6300 module. The module's HOST MODE pins must be set to the SPI interface.

| W6300 | Pi BCM GPIO | Header pin |
|---|---:|---:|
| SCLK | 11 | 23 |
| CSn | 8 | 24 |
| QD0 / MOSI | 10 | 19 |
| QD1 / MISO | 9 | 21 |
| QD2 — used in QSPI | 1 | 28 |
| QD3 — used in QSPI | 0 | 27 |
| INTn | 25 | 22 |
| RSTn | 24 | 18 |
| GND | GND | e.g. 20 |

GPIO0/1 are also used for the HAT EEPROM. If another device is connected to those lines it can conflict with QSPI. Signals are 3.3 V; keep the wiring short. Follow your module's schematic for the INTn pull-up and the reset/power circuit.

The default overlay assumes RSTn is connected. If you use an external reset circuit, remove `reset-gpios`, the reset pinctrl reference and the reset pin node from `overlays/w6300-rpi5-common.dtsi` and rebuild. When changing the IRQ/reset pins, update the GPIO properties and pinctrl together.

## Build

You need **headers matching the running kernel** on the Raspberry Pi.

```sh
sudo apt update
sudo apt install build-essential raspberrypi-kernel-headers device-tree-compiler
make KDIR=/lib/modules/$(uname -r)/build W=1
make overlays
make test
```

Depending on the OS, the header package may be named `linux-headers-rpi-2712`. Make sure `/lib/modules/$(uname -r)/build` points to the correct kernel. Do not copy a `.ko` built on another machine to a Pi with a different architecture or kernel.

After a kernel update, `w6300.ko` must be rebuilt against the new kernel headers and installed again. DKMS registration is not provided.

## QSPI controller preparation

**Installing this network module alone does not give the RP1 QSPI capability.** The SPI0 controller driver must support TX-quad, RX-quad and the contiguous phase transfer below.

The current implementation targets Espressif's RP1 generic enhanced-message adapter and this waveform:

| Phase | Lanes | Length | Clocks |
|---|---:|---:|---:|
| Instruction | 1 | 8 bits | 8 |
| Address | 4 | 16 bits | 4 |
| Dummy | 4 | 8 bits | 2 |
| Data | 4 | N bytes | 2 × N |

The 2 address bytes and the 1 dummy byte are sent as a single **3-byte quad address transfer**. This avoids the adapter's quad-write `WAIT_CYCLES` limitation while keeping the W6300 dummy clocks. The actual waveform still needs to be verified.

`install-qspi.sh` automates this preparation; see [Install QSPI with the script](#install-qspi-with-the-script). [Controller preparation](docs/RP1_QSPI.md) lists the pinned upstream revision and the manual build procedure. Do not replace the controller modules while existing SPI devices are in use. After changing the controller, it must be rebuilt on every kernel update.

## Install and start

The recommended order is to verify device identification and basic communication with the plain SPI overlay first, then switch to the QSPI overlay after preparing the controller.

### Install with the script

Clone the repository on the Raspberry Pi 5 and run `install.sh`. It builds, installs the module and overlays, and configures `config.txt` in one step.

```sh
git clone https://github.com/seok930927/linux_w6300_qspi_driver.git
cd linux_w6300_qspi_driver
bash install.sh
sudo reboot
```

| Command | Action |
|---|---|
| `bash install.sh` | Install in plain SPI mode at 10 MHz |
| `bash install.sh qspi` | Install in QSPI mode |
| `bash install.sh spi --speed 20000000` | Install with a given clock ceiling |
| `bash install.sh --uninstall` | Remove the `config.txt` entry, the overlays and the module |
| `bash install.sh --help` | Show the options |

- Before changing anything the script prints warnings (SPI0 becomes exclusive, the GPIOs it takes, other changes) and asks for confirmation. Pass `--yes` to skip the question.
- A **reboot is required after every run**.
- To switch between SPI and QSPI or change the speed, run it again with the options you want. Only one block, wrapped in marker comments, is kept in `config.txt`.
- Missing build tools and kernel headers are installed with `apt-get`, so a network connection is required.
- `config.txt` is backed up as `config.txt.w6300.bak` on the first run.
- If `config.txt` contains a hand-written `dtoverlay=w6300-rpi5-...` line, the script stops to avoid applying the overlay twice. Remove that line and run it again.
- `bash install.sh qspi` only switches the overlay to QSPI; it does not prepare the controller. Without the patched controller the probe fails. To set up QSPI in one step, use `install-qspi.sh` below.
- After a kernel update, run the script again to rebuild the module.

The checks after the reboot are the same as in "After the reboot" below.

### Install QSPI with the script

`install-qspi.sh` does everything QSPI needs in one run: it builds the patched RP1 SPI controller modules, installs them, and then installs the W6300 driver in QSPI mode (by running `install.sh qspi`). Wire QD2/QD3 first.

```sh
git clone https://github.com/seok930927/linux_w6300_qspi_driver.git
cd linux_w6300_qspi_driver
bash install-qspi.sh
sudo reboot
bash install-qspi.sh --status
```

| Command | Action |
|---|---|
| `bash install-qspi.sh` | Replace the controller and install the driver in QSPI mode at 10 MHz |
| `bash install-qspi.sh --speed 20000000` | Same, with a given clock ceiling |
| `bash install-qspi.sh --status` | Show whether the patched controller is installed and loaded, and whether the W6300 is bound |
| `bash install-qspi.sh --uninstall` | Remove the patched controller, the driver, the overlays and the `config.txt` entry |
| `bash install-qspi.sh --kernel-source DIR` | Build the controller from a full kernel source tree you provide |
| `bash install-qspi.sh --allow-backport` | Allow building from a same-series kernel source when no exact version match is found |
| `bash install-qspi.sh --yes` | Skip the confirmation question |
| `bash install-qspi.sh --help` | Show the options |

What it does:

1. Prints warnings and asks for confirmation.
2. Downloads [espressif/esp-hosted-linux](https://github.com/espressif/esp-hosted-linux) at the pinned commit `55c186fb96b003489e204bcb1c760a189d2c0998` and refuses to continue if the checkout differs.
3. Runs Espressif's helper, which downloads the Raspberry Pi kernel source, applies the controller patches and builds `spi-dw.ko` and `spi-dw-mmio.ko` against the running kernel.
4. Installs the two modules to `/lib/modules/<kernel>/updates/` and checks that the system now resolves to them. The stock modules are not deleted.
5. Runs `install.sh qspi`.

Read this before using it:

- **The controller driver is shared by all SPI buses (SPI0–SPI5), not only the W6300.** Devices on other SPI buses will run on the patched controller and may stop working. Devices on SPI0 stop working in any case, because the overlay takes over SPI0.
- **The kernel source version must match.** The helper requires source with exactly the running kernel version, but it downloads the newest source of that kernel series. If your kernel is not the newest, the build stops with `Kernel source X does not match`. Either pass `--kernel-source DIR` with matching source, or pass `--allow-backport` to accept the same-series source. Backport is off by default because it builds a driver used by every SPI bus from a different source version.
- The controller is not swapped live. The patched modules are loaded at the next boot.
- After a kernel update the new kernel has no patched controller, so QSPI stops working until you run the script again.
- If the Pi does not boot or SPI misbehaves afterwards, put the SD card in another computer and delete the `dtoverlay=w6300-rpi5-qspi` line from `config.txt` on the boot partition. With no SPI bus enabled the controller modules are not loaded. Then run `bash install-qspi.sh --uninstall`.
- Build files are kept under `~/.cache/w6300-driver/`.
- This path has not been validated on hardware yet.

### Manual install

```sh
sudo make install
sudo install -m 644 overlays/w6300-rpi5-*.dtbo /boot/firmware/overlays/
```

Add **only one** of the following to `/boot/firmware/config.txt`. On older OS releases the path is `/boot/config.txt`.

```ini
# Plain SPI: verify first, without the controller quad patch
dtoverlay=w6300-rpi5-spi,speed=10000000

# QSPI: remove the SPI line above and use this after preparing controller quad support
# dtoverlay=w6300-rpi5-qspi,speed=10000000
```

Both overlays take over SPI0 and disable spidev0/1. Do not combine them with another SPI0 overlay. The default speed is 10 MHz; raise it after validating your board. The actual clock is quantized by the controller.

After the reboot:

```sh
sudo modprobe w6300
dmesg | grep -i w6300
ip -br link
ethtool -i eth1
sudo ip link set eth1 up
```

The registration message in `dmesg` shows which mode is in use.

```text
w6300 spi0.0: eth1: W6300 MACRAW, SPI 1-1-1, clock ceiling 10000000 Hz
w6300 spi0.0: eth1: W6300 MACRAW, QSPI 1-4-4, clock ceiling 10000000 Hz
```

Replace `eth1` with the name that was actually created. Configure DHCP with **the one network manager your OS uses**, such as NetworkManager or systemd-networkd. For example, with NetworkManager:

```sh
sudo nmcli device connect eth1
ip -br addr show eth1
```

If no MAC is given in the DT, a random one is generated. For a fixed MAC, set a unique per-device address in the DT `local-mac-address` property, or set it with `ip link set ... address ...` while the interface is down.

## Verification

1. In plain SPI mode, check the `6100:11` identification, link cable plug/unplug, DHCP and ping.
2. After switching to QSPI, measure CSn/SCLK/QD0–3. Check Instruction 8 clocks + Address 4 clocks + Dummy 2 clocks and the data order.
3. Check bidirectional iperf3, ARP, IPv6, short packets, continuous RX and ring boundary crossings.
4. Check repeated `ip link set down/up`, module unload/reload, cable removal and recovery from SPI errors.

Until measurements are available, no claim is made about a speed-up over the W5500 or about the maximum stable QSPI clock.

## Troubleshooting

Causes for the messages shown by `dmesg | grep -i w6300`.

| Message / symptom | Cause | What to check |
|---|---|---|
| `unexpected chip ID xxxx:xx (expected 6100:11)` | The chip ID was read incorrectly | Wiring, power, reset, HOST MODE pins, clock speed. In QSPI, the controller's phase/dummy handling |
| `controller needs both TX-quad and RX-quad support` | The SPI0 controller does not support quad transfers | Whether the patched controller is installed and loaded: `bash install-qspi.sh --status`. See [controller preparation](docs/RP1_QSPI.md) |
| `INTn interrupt is required` | No interrupt in the DT | Whether the overlay is applied, the `interrupts` property |
| Probe fails without a message (`-EINVAL`) | TX/RX bus widths differ or are not 1/4, or the SPI mode is not 0/3 | `spi-tx-bus-width`, `spi-rx-bus-width`, `spi-cpol`/`spi-cpha` in the DT |
| Probe fails without a message (`-EMSGSIZE`) | The controller's maximum transfer size is too small | The controller driver's transfer/message size limits |
| `I/O or framing error N; resetting` | SPI error, invalid packet length or TX timeout during operation | If it repeats: wiring length, clock speed, power noise |
| `using a random MAC; ...` | Not an error. No MAC in the DT, so a random address is used | Set `local-mac-address` if a fixed one is needed |
| No message at all | The module is not loaded or the overlay is not applied | `lsmod`, the `dtoverlay` line in `config.txt`, where the `.dtbo` is installed |

## Known issues

Found in code review and not fixed yet.

- **IRQ mask race.** If the interrupt handler and the service worker overlap on different CPUs, the mask flag and the real IRQ state can get out of sync. The kernel then prints an `Unbalanced enable for IRQ` warning and INTn stays disabled, leaving the driver running on 1 s polling only (10 ms while a transmit is pending). Taking the interface down/up does not recover it; the module must be reloaded.
- **Re-initialization when TX space runs out.** If the free TX buffer space is smaller than the frame, the driver re-initializes the chip instead of retrying. Since only one frame is sent at a time, this is unlikely to happen in practice.
- **TX is handled frame by frame.** The driver waits for SENDOK on each frame before accepting the next one. Unlike RX this is not batched, so transmit throughput is expected to be lower than receive.

## References

- [Original W5500 batch-RX driver](https://github.com/seok930927/W5500_Driver)
- [Earlier RPi5 PIO experiment / iperf_TEST](https://github.com/seok930927/RPI5_PIO_TEST_example/tree/iperf_TEST)
- [W6300 Datasheet v1.0.2](https://docs.wiznet.io/assets/files/W6300_DS_V102E-1d6cfcc8dbe24107e15184b989b9428a.pdf)
- [WIZnet ioLibrary W6300](https://github.com/WIZnet/ioLibrary_Driver/tree/master/Ethernet/W6300)
- [Espressif RP1 QSPI controller implementation](https://github.com/espressif/esp-hosted-linux/tree/55c186fb96b003489e204bcb1c760a189d2c0998/host/rpi5_spi_hd)

License: GPL-2.0-only.
