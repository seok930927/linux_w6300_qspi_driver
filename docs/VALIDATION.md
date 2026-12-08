# Validation status

## Performed (2026-12-08)

- Built `w6300.ko` with Debian Linux **6.12.117+deb13-amd64** headers, GCC 14.2 and `W=1`.
- Compiled both Raspberry Pi 5 overlays with device-tree-compiler 1.7.2.
- Applied each overlay to the Raspberry Pi firmware repository's Pi 5 base DTB. Checked the resulting bus widths, native CS0, INTn and disabled spidev nodes with `fdtget`.
- Ran the shared wire/ring/frame helpers under AddressSanitizer and UndefinedBehaviorSanitizer.
- Tested instruction/address/dummy bytes for SPI and QSPI.
- Tested 32 KiB RX/TX ring boundaries and 16-bit pointer wrap.
- Tested all 1,681 split positions of a three-frame stream, including splits within PACKET INFO and maximum-size Ethernet frames.
- Tested invalid/oversized packet lengths and incomplete headers.

The native build disables optional module BTF generation because the validation environment does not provide `pahole`. It still compiles the module, runs modpost and links the ELF module. This x86-64 validation module is **not** a Raspberry Pi binary and is not distributed as a ready-to-load Pi module.

The test process runs in a traced environment; LeakSanitizer is disabled there using `ASAN_OPTIONS=detect_leaks=0`. AddressSanitizer and UndefinedBehaviorSanitizer remain enabled. Tests allocate no dynamic memory.

## Not yet performed

- ARM64 build against the user's actual Raspberry Pi kernel.
- Load/unload on a Pi; lockdep/KASAN under traffic; IRQ rearm and error-recovery stress.
- Physical CIDR read, reset timing, link/carrier and DHCP.
- QSPI phase direction/turnaround, dummy clocks, native CS and DMA behavior.
- Arbitrary payload sizes, SPI controller limits and actual divider/clock settings.
- Sustained bidirectional traffic and packet integrity across ring wraps.
- TCP/UDP throughput, CPU use, loss and latency measurements.

No performance or board-level success claim is made by these host tests.

## First hardware test log

Record the following with the results:

```text
Pi model:
OS / uname -a:
Kernel source commit:
RP1 controller patch commit:
W6300 board / revision / power:
SPI or QSPI / requested clock / measured clock:
Logic-analyzer capture:
CIDR / CIDR2:
DHCP / ping / IPv6:
iperf3 TX / RX / bidirectional:
Repeated up/down / unload / recovery:
```
