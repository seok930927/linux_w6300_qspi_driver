#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# One-step QSPI setup for a Raspberry Pi 5:
#   1. build the patched RP1 SPI controller modules (spi_dw, spi_dw_mmio)
#      with Espressif's pinned helper and install them under updates/
#   2. build and install the W6300 driver and select the QSPI overlay
#      (by running install.sh qspi)
#
# The controller modules serve every SPI bus on the Pi, not only the W6300.
# Run it on the Pi, from this repository.
set -euo pipefail

ESP_REPO=https://github.com/espressif/esp-hosted-linux.git
ESP_COMMIT=55c186fb96b003489e204bcb1c760a189d2c0998
HELPER=host/rpi5_spi_hd/build-rp1-quad-modules.sh

SPEED=10000000
ACTION=install
YES=0
FORCE=0
BACKPORT=0
KSRC=""

usage() {
	cat <<'EOF'
Usage: bash install-qspi.sh [--speed HZ] [--yes] [--allow-backport]
                            [--kernel-source DIR] [--force]
       bash install-qspi.sh --status
       bash install-qspi.sh --uninstall

  --speed HZ           SPI clock ceiling in Hz (default 10000000).
  --yes                Do not ask for confirmation.
  --kernel-source DIR  Full kernel source tree matching the running kernel.
                       Without it the helper looks for local sources, then
                       downloads the current raspberrypi/linux branch.
  --allow-backport     If no source with the exact running kernel version is
                       found, build the controller from the newest source of
                       the same kernel series against the running kernel's
                       headers. Off by default.
  --force              Skip the Raspberry Pi 5 (BCM2712) check.
  --status             Show whether the patched controller is installed and
                       loaded. Use it after the reboot.
  --uninstall          Remove the patched controller, the W6300 driver, the
                       overlays and the config.txt entry.

What it changes:
  /lib/modules/<kernel>/updates/spi-dw.ko, spi-dw-mmio.ko  (stock files stay)
  everything install.sh changes (w6300.ko, overlays, config.txt)

A reboot is required afterwards. After a kernel update run it again.
EOF
}

die() {
	echo "error: $*" >&2
	exit 1
}

step() {
	echo
	echo "==> $*"
}

while [ $# -gt 0 ]; do
	case "$1" in
	--speed)
		[ $# -ge 2 ] || die "--speed needs a value"
		SPEED=$2
		shift
		;;
	--speed=*) SPEED=${1#*=} ;;
	--kernel-source)
		[ $# -ge 2 ] || die "--kernel-source needs a directory"
		KSRC=$2
		shift
		;;
	--kernel-source=*) KSRC=${1#*=} ;;
	--allow-backport) BACKPORT=1 ;;
	--yes | -y) YES=1 ;;
	--force) FORCE=1 ;;
	--status) ACTION=status ;;
	--uninstall) ACTION=uninstall ;;
	-h | --help)
		usage
		exit 0
		;;
	*)
		usage >&2
		die "unknown argument: $1"
		;;
	esac
	shift
done

case "$SPEED" in
'' | *[!0-9]*) die "--speed must be a number in Hz, got '$SPEED'" ;;
esac

cd "$(dirname "$(readlink -f "$0")")"
[ -f source/w6300.c ] && [ -f install.sh ] || die "run this script from the driver repository"

if [ "$(id -u)" -eq 0 ]; then
	SUDO=""
else
	command -v sudo >/dev/null || die "sudo is required when not running as root"
	SUDO="sudo"
fi

KREL=$(uname -r)
KMM=$(printf '%s' "$KREL" | sed -n 's/^\([0-9]*\.[0-9]*\).*/\1/p')
KDIR=/lib/modules/$KREL/build
UPDATES=/lib/modules/$KREL/updates
WORK=${XDG_CACHE_HOME:-$HOME/.cache}/w6300-driver
ESP_DIR=$WORK/esp-hosted-linux
export CACHE_DIR=$WORK/rp1-quad
OUT=$CACHE_DIR/qspi-modules-$KREL

# SPI devices that exist now, except the W6300 itself.
other_spi_devices() {
	local d drv
	for d in /sys/bus/spi/devices/*; do
		if [ ! -e "$d" ]; then
			continue
		fi
		drv="no driver"
		if [ -L "$d/driver" ]; then
			drv=$(basename "$(readlink -f "$d/driver")")
		fi
		if [ "$drv" != w6300 ]; then
			echo "       $(basename "$d") ($drv)"
		fi
	done
	return 0
}

module_state() {
	local mod=$1 file=$2 want have
	if [ ! -f "$file" ]; then
		echo "  $mod: patched module is NOT installed ($file missing)"
		return 0
	fi
	if [ "$(modinfo -n "$mod" 2>/dev/null || true)" != "$file" ]; then
		echo "  $mod: installed, but modprobe resolves to $(modinfo -n "$mod" 2>/dev/null || echo nothing)"
		return 0
	fi
	if [ ! -d "/sys/module/$mod" ]; then
		echo "  $mod: installed, not loaded (no SPI bus is enabled, or reboot pending)"
		return 0
	fi
	want=$(modinfo -F srcversion "$file" 2>/dev/null || true)
	have=$(cat "/sys/module/$mod/srcversion" 2>/dev/null || true)
	if [ -z "$want" ] || [ -z "$have" ]; then
		echo "  $mod: installed and a $mod is loaded; cannot compare versions on this kernel"
	elif [ "$want" = "$have" ]; then
		echo "  $mod: patched module is loaded"
	else
		echo "  $mod: a DIFFERENT $mod is loaded (reboot pending, or loaded from the initramfs)"
	fi
	return 0
}

if [ "$ACTION" = status ]; then
	echo "Kernel: $KREL"
	echo "Controller:"
	module_state spi_dw "$UPDATES/spi-dw.ko"
	module_state spi_dw_mmio "$UPDATES/spi-dw-mmio.ko"
	echo "W6300:"
	FOUND=0
	for d in /sys/bus/spi/devices/*; do
		if [ -L "$d/driver" ] && [ "$(basename "$(readlink -f "$d/driver")")" = w6300 ]; then
			echo "  bound to $(basename "$d"), interface: $(ls "$d/net" 2>/dev/null | tr '\n' ' ')"
			FOUND=1
		fi
	done
	if [ "$FOUND" -eq 0 ]; then
		echo "  not bound; check: dmesg | grep -i -e w6300 -e spi"
	fi
	exit 0
fi

if [ "$ACTION" = uninstall ]; then
	step "Removing the patched controller modules"
	$SUDO rm -f "$UPDATES/spi-dw.ko" "$UPDATES/spi-dw-mmio.ko"
	$SUDO depmod -a "$KREL"
	echo "modprobe now resolves spi_dw to: $(modinfo -n spi_dw 2>/dev/null || echo nothing)"
	bash install.sh --uninstall
	exit 0
fi

if [ "$FORCE" -eq 0 ]; then
	if ! tr '\0' '\n' </proc/device-tree/compatible 2>/dev/null | grep -q 'bcm2712'; then
		die "this is not a BCM2712 board (Raspberry Pi 5); use --force to continue anyway"
	fi
fi
if [ -n "$KSRC" ]; then
	[ -s "$KSRC/drivers/spi/spi-dw-core.c" ] || die "--kernel-source: $KSRC is not a full kernel source tree"
	KSRC=$(readlink -f "$KSRC")
fi

echo "WARNING - read before continuing"
echo
echo "  1. The SPI controller driver of this Raspberry Pi (spi_dw, spi_dw_mmio)"
echo "     will be replaced with a patched build for kernel $KREL."
echo "     It is shared by ALL SPI buses (SPI0-SPI5), not only the W6300."
echo "     Devices on other SPI buses will run on the patched controller and"
echo "     may stop working."
echo
echo "  2. SPI0 will be used exclusively by the W6300."
echo "     Other devices on SPI0 (CE0 and CE1) will stop working, and"
echo "     /dev/spidev0.0 and /dev/spidev0.1 will disappear."
OTHERS=$(other_spi_devices)
if [ -n "$OTHERS" ]; then
	echo "     SPI devices present on this system right now:"
	echo "$OTHERS"
fi
echo
echo "  3. These GPIOs will be taken (BCM numbers); nothing else may use them:"
echo "       GPIO8  CSn    GPIO9  QD1    GPIO10 QD0    GPIO11 SCLK"
echo "       GPIO1  QD2    GPIO0  QD3    GPIO25 INTn   GPIO24 RSTn"
echo "     GPIO0/GPIO1 are the HAT EEPROM pins (ID_SD/ID_SC). A HAT or any"
echo "     other device on those pins will conflict."
echo
echo "  4. Other changes and limits:"
echo "       - Third-party code is downloaded and built: Espressif's helper"
echo "         (pinned commit ${ESP_COMMIT:0:12}) and Raspberry Pi kernel sources."
echo "       - config.txt is edited (the original is kept as config.txt.w6300.bak)."
echo "       - Kernel modules and overlays are installed; missing build"
echo "         packages are installed with apt-get."
echo "       - Nothing takes effect until you reboot."
echo "       - After a kernel update this script must be run again; until"
echo "         then the stock controller is used and QSPI does not work."
echo "       - This combination has not been validated on hardware yet; see"
echo "         'Known issues' in README.md."
echo
if [ "$YES" -eq 0 ]; then
	[ -t 0 ] || die "not running on a terminal; pass --yes to confirm"
	read -r -p "Continue? [y/N] " ANSWER
	case "$ANSWER" in
	y | Y | yes | YES) ;;
	*) die "aborted" ;;
	esac
fi

step "Checking build tools and kernel headers ($KREL)"
PKGS=""
command -v git >/dev/null || PKGS="$PKGS git"
command -v python3 >/dev/null || PKGS="$PKGS python3"
command -v make >/dev/null || PKGS="$PKGS build-essential"
command -v gcc >/dev/null || PKGS="$PKGS build-essential"
command -v modinfo >/dev/null || PKGS="$PKGS kmod"
if [ -n "$PKGS" ]; then
	$SUDO apt-get update
	# shellcheck disable=SC2086
	$SUDO apt-get install -y $PKGS
fi
if [ ! -e "$KDIR/Makefile" ]; then
	[ -n "$PKGS" ] || $SUDO apt-get update
	$SUDO apt-get install -y "linux-headers-$KREL" ||
		$SUDO apt-get install -y raspberrypi-kernel-headers ||
		true
fi
[ -e "$KDIR/Makefile" ] ||
	die "kernel headers for $KREL are missing ($KDIR); install them and run again"

step "Fetching the controller helper (espressif/esp-hosted-linux @ ${ESP_COMMIT:0:12})"
mkdir -p "$WORK"
if [ "$(git -C "$ESP_DIR" rev-parse HEAD 2>/dev/null || true)" != "$ESP_COMMIT" ]; then
	rm -rf -- "$ESP_DIR"
	git init -q "$ESP_DIR"
	git -C "$ESP_DIR" remote add origin "$ESP_REPO"
	git -C "$ESP_DIR" fetch -q --depth=1 origin "$ESP_COMMIT"
	git -C "$ESP_DIR" checkout -q --detach FETCH_HEAD
fi
[ "$(git -C "$ESP_DIR" rev-parse HEAD)" = "$ESP_COMMIT" ] || die "helper checkout is not the pinned commit"
[ -z "$(git -C "$ESP_DIR" status --porcelain -- host/rpi5_spi_hd)" ] ||
	die "helper files in $ESP_DIR were modified; delete that directory and run again"
[ -f "$ESP_DIR/$HELPER" ] || die "helper script not found at the pinned commit"

# Drop the helper's cached kernel checkout so it always fetches the current
# branch for this kernel series.
rm -rf -- "$CACHE_DIR/linux"

run_helper() {
	(cd "$ESP_DIR/host" && env "$@" bash rpi5_spi_hd/build-rp1-quad-modules.sh)
}

step "Building the patched controller modules"
BUILT=0
if [ -n "$KSRC" ]; then
	if run_helper SPI_DW_SOURCE_DIR="$KSRC"; then
		BUILT=1
	fi
else
	if run_helper; then
		BUILT=1
	fi
fi
if [ "$BUILT" -eq 0 ] && [ "$BACKPORT" -eq 1 ]; then
	echo
	echo "WARNING: exact-version build failed; retrying as an explicit backport"
	echo "         (controller source of another $KMM release, headers of $KREL)."
	if [ -n "$KSRC" ]; then
		run_helper SPI_DW_ALLOW_SOURCE_BACKPORT=1 SPI_DW_SOURCE_DIR="$KSRC" && BUILT=1
	else
		run_helper SPI_DW_ALLOW_SOURCE_BACKPORT=1 SPI_DW_BASE_REF="rpi-$KMM.y" && BUILT=1
	fi
fi
if [ "$BUILT" -eq 0 ]; then
	echo >&2
	echo "The controller build failed; nothing was installed." >&2
	echo "Read the helper's message above. Usual causes:" >&2
	echo "  - 'Kernel source X does not match $KREL': no source with the exact" >&2
	echo "    running version was found. Pass --kernel-source DIR, or accept a" >&2
	echo "    same-series source with --allow-backport." >&2
	echo "  - 'Incompatible controller source': the patches do not apply to" >&2
	echo "    this kernel. This kernel is not supported by the pinned helper." >&2
	exit 1
fi
[ -s "$OUT/spi-dw.ko" ] && [ -s "$OUT/spi-dw-mmio.ko" ] || die "helper reported success but $OUT has no modules"

step "Installing the controller modules to $UPDATES"
remove_controller() {
	$SUDO rm -f "$UPDATES/spi-dw.ko" "$UPDATES/spi-dw-mmio.ko"
	$SUDO depmod -a "$KREL"
}
$SUDO install -D -m 644 "$OUT/spi-dw.ko" "$UPDATES/spi-dw.ko"
$SUDO install -D -m 644 "$OUT/spi-dw-mmio.ko" "$UPDATES/spi-dw-mmio.ko"
$SUDO depmod -a "$KREL"
for PAIR in "spi_dw:spi-dw.ko" "spi_dw_mmio:spi-dw-mmio.ko"; do
	RESOLVED=$(modinfo -n "${PAIR%%:*}" 2>/dev/null || true)
	if [ "$RESOLVED" != "$UPDATES/${PAIR##*:}" ]; then
		remove_controller
		die "modprobe resolves ${PAIR%%:*} to '$RESOLVED', not to updates/; controller install was undone"
	fi
done
echo "The stock modules were left in place; updates/ takes priority."

step "Installing the W6300 driver in QSPI mode"
INSTALL_ARGS=(qspi --speed "$SPEED" --yes)
if [ "$FORCE" -eq 1 ]; then
	INSTALL_ARGS+=(--force)
fi
if ! bash install.sh "${INSTALL_ARGS[@]}"; then
	echo >&2
	echo "The W6300 driver install failed. The patched controller IS installed" >&2
	echo "and becomes active at the next reboot. To remove it:" >&2
	echo "  bash install-qspi.sh --uninstall" >&2
	exit 1
fi

echo
echo "All done. After the reboot check the result with:"
echo "  bash install-qspi.sh --status"
echo
echo "If the Pi does not boot or SPI misbehaves afterwards: put the SD card in"
echo "another computer and delete the 'dtoverlay=w6300-rpi5-qspi' line from"
echo "config.txt on the boot partition. With no SPI bus enabled the controller"
echo "modules are not loaded. Then run: bash install-qspi.sh --uninstall"
