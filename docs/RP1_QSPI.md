# RP1 QSPI controller prerequisite

The network driver uses the Linux SPI API. It does not implement a controller or load any controller automatically.

Reference controller source:

- Repository: https://github.com/espressif/esp-hosted-linux
- Pinned commit: `55c186fb96b003489e204bcb1c760a189d2c0998`
- Helper: `host/rpi5_spi_hd/build-rp1-quad-modules.sh`
- Adapter: `host/rpi5_spi_hd/kernel-patches-mainline/0003-spi-dw-rp1-generic-enhanced-dma.patch`

The helper and patches belong to the controller layer and can be used without loading the ESP network driver. This W6300 repository does not vendor their code. It is downloaded and executed only when you run `install-qspi.sh` or follow the manual steps below.

## Automated setup

`install-qspi.sh` in the repository root performs the steps on this page and then installs the W6300 driver in QSPI mode:

```sh
bash install-qspi.sh
sudo reboot
bash install-qspi.sh --status
```

It prints warnings and asks for confirmation before changing anything. It then fetches the pinned commit above (and stops if the checkout differs), runs the helper, installs the two built controller modules under the running kernel's `updates/` directory, runs `depmod` and verifies that `spi_dw` and `spi_dw_mmio` resolve to the new files. It does not use the helper's `--load` live replacement; the patched modules are loaded at the next boot. The distribution's original module files are left in place.

The helper requires kernel source with exactly the running kernel version. When it finds none, `install-qspi.sh` stops unless you pass `--kernel-source DIR` or explicitly accept a same-series source with `--allow-backport`. See the README for all options and for recovery steps.

The rest of this page describes the same procedure by hand.

## Build first

On the Pi, prepare headers and the matching full kernel source revision:

```sh
git clone https://github.com/espressif/esp-hosted-linux.git
git -C esp-hosted-linux checkout --detach 55c186fb96b003489e204bcb1c760a189d2c0998
cd esp-hosted-linux/host
export SPI_DW_SOURCE_DIR=/path/to/matching/raspberrypi-linux
bash rpi5_spi_hd/build-rp1-quad-modules.sh
```

Set `SPI_DW_SOURCE_DIR` to a real matching source tree, not a header-only package. The helper checks the running release and patch contexts. Read its output and resolve compatibility errors before loading. No exact Raspberry Pi kernel release has been hardware-qualified for this W6300 driver yet.

The helper normally places built controller modules in:

```text
~/.cache/esp-hosted-rpi5-spi-hd/qspi-modules-<kernel-release>/
```

To replace the running controller modules after confirming the SPI bus is idle:

```sh
bash rpi5_spi_hd/build-rp1-quad-modules.sh --load
```

Run this before enabling the W6300 overlay/device. Its built-in rollback checks may refuse replacement if the original loaded modules cannot be recovered. Keep the original modules and do not use forced unloads. This is an in-memory replacement and does not survive reboot. For persistent installation, install the two built controller modules under the matching kernel's `updates/` directory, run `depmod`, and reboot before enabling QSPI. Do not replace the distribution's original files. Confirm which copies `modinfo -n spi_dw` and `modinfo -n spi_dw_mmio` resolve to.

Do not run ESP firmware, `rpi_init.sh`, or the ESP overlay for this W6300 project.

## Required controller contract

The controller must preserve CS throughout one `spi_message` and accept:

1. A single-line instruction transfer, 1 byte, 8 bits per word.
2. A quad-line transmit transfer, 3 bytes: address high, address low, zero dummy.
3. A quad-line TX-only or RX-only payload, 8 bits per word.

All phases use one clock rate. There are no phase delays or `cs_change` transitions. DT configures **native CS0**, because the reference adapter gates the native SER register to prime DMA before starting clocks.

The third byte of phase 2 is deliberately part of the controller's address word. On the W6300 wire it is the required two-clock dummy phase. This bypasses the adapter's unsupported quad-write WAIT_CYCLES path. That is a code-level compatibility argument, not a hardware test result.

Small register transfers may use the controller's bounded FIFO path. Larger transfers use DMA when the controller can map them. Payload sizes are never padded just to satisfy DMA; arbitrary 8-bit lengths must be supported. Check 1, 2, 3, 5-byte transfers as well as large RX bursts on hardware.
