#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Build and install the W6300 driver on a Raspberry Pi 5, then select the
# SPI or QSPI overlay in config.txt. Run it on the Pi, from this repository.
set -euo pipefail

MODE=spi
SPEED=10000000
ACTION=install
FORCE=0
BEGIN_MARK="# >>> w6300 driver (managed by install.sh) >>>"
END_MARK="# <<< w6300 driver <<<"

usage() {
	cat <<'EOF'
Usage: bash install.sh [spi|qspi] [--speed HZ] [--force]
       bash install.sh --uninstall

  spi          Plain SPI (default). Works with the stock SPI0 controller.
  qspi         QSPI. Needs QD2/QD3 wired and the RP1 quad controller modules
               from docs/RP1_QSPI.md; this script does not build those.
  --speed HZ   SPI clock ceiling in Hz (default 10000000).
  --force      Skip the Raspberry Pi 5 (BCM2712) check.
  --uninstall  Remove the config.txt entry, the overlays and the module.

Run the script again with the other mode to switch between SPI and QSPI.
A reboot is required after every run.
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
	spi | qspi) MODE=$1 ;;
	--speed)
		[ $# -ge 2 ] || die "--speed needs a value"
		SPEED=$2
		shift
		;;
	--speed=*) SPEED=${1#*=} ;;
	--uninstall) ACTION=uninstall ;;
	--force) FORCE=1 ;;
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
[ -f source/w6300.c ] || die "run this script from the driver repository"

if [ "$(id -u)" -eq 0 ]; then
	SUDO=""
else
	command -v sudo >/dev/null || die "sudo is required when not running as root"
	SUDO="sudo"
fi

if [ -f /boot/firmware/config.txt ]; then
	BOOT=/boot/firmware
elif [ -f /boot/config.txt ]; then
	BOOT=/boot
else
	die "config.txt not found under /boot/firmware or /boot"
fi
CONFIG=$BOOT/config.txt
OVERLAY_DIR=$BOOT/overlays
KREL=$(uname -r)
KDIR=/lib/modules/$KREL/build

if [ "$FORCE" -eq 0 ] && [ "$ACTION" = install ]; then
	if ! tr '\0' '\n' </proc/device-tree/compatible 2>/dev/null | grep -q 'bcm2712'; then
		die "this is not a BCM2712 board (Raspberry Pi 5); use --force to continue anyway"
	fi
fi

# Remove only the block this script wrote earlier.
strip_block() {
	if grep -qF "$BEGIN_MARK" "$CONFIG"; then
		grep -qF "$END_MARK" "$CONFIG" ||
			die "$CONFIG has the w6300 begin marker without its end marker; fix it by hand"
		$SUDO sed -i "\|^$BEGIN_MARK\$|,\|^$END_MARK\$|d" "$CONFIG"
	fi
}

if [ "$ACTION" = uninstall ]; then
	step "Removing the w6300 entry from $CONFIG"
	strip_block
	step "Removing overlays"
	$SUDO rm -f "$OVERLAY_DIR/w6300-rpi5-spi.dtbo" "$OVERLAY_DIR/w6300-rpi5-qspi.dtbo"
	step "Removing the module"
	MODPATH=$(modinfo -n w6300 2>/dev/null || true)
	case "$MODPATH" in
	/lib/modules/*/w6300.ko*)
		$SUDO rm -f "$MODPATH"
		$SUDO depmod -a
		;;
	*) echo "w6300 module is not installed for kernel $KREL" ;;
	esac
	echo
	echo "Done. Reboot to finish: sudo reboot"
	exit 0
fi

# A w6300 line outside the managed block would load a second overlay.
if sed "\|^$BEGIN_MARK\$|,\|^$END_MARK\$|d" "$CONFIG" |
	grep -q '^[[:space:]]*dtoverlay=w6300-rpi5-'; then
	die "$CONFIG already has a hand-written dtoverlay=w6300-rpi5-... line; remove it first"
fi

step "Checking build tools and kernel headers ($KREL)"
PKGS=""
command -v make >/dev/null || PKGS="$PKGS build-essential"
command -v gcc >/dev/null || PKGS="$PKGS build-essential"
command -v dtc >/dev/null || PKGS="$PKGS device-tree-compiler"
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

step "Building the module and overlays"
make KDIR="$KDIR" modules
make overlays

step "Installing the module"
$SUDO make KDIR="$KDIR" install

step "Installing overlays to $OVERLAY_DIR"
$SUDO install -m 644 overlays/w6300-rpi5-spi.dtbo overlays/w6300-rpi5-qspi.dtbo "$OVERLAY_DIR/"

step "Selecting $MODE at $SPEED Hz in $CONFIG"
if [ ! -e "$CONFIG.w6300.bak" ]; then
	$SUDO cp -p "$CONFIG" "$CONFIG.w6300.bak"
	echo "Backup of the original saved as $CONFIG.w6300.bak"
fi
strip_block
printf '\n%s\n[all]\ndtoverlay=w6300-rpi5-%s,speed=%s\n%s\n' \
	"$BEGIN_MARK" "$MODE" "$SPEED" "$END_MARK" | $SUDO tee -a "$CONFIG" >/dev/null

echo
echo "Done. Mode: $MODE, clock ceiling: $SPEED Hz."
echo "Both overlays take over SPI0 and disable spidev0.0/0.1; remove any other SPI0 overlay."
if [ "$MODE" = qspi ]; then
	echo
	echo "QSPI also needs:"
	echo "  - QD2 on GPIO1 (pin 28) and QD3 on GPIO0 (pin 27)"
	echo "  - the RP1 quad controller modules from docs/RP1_QSPI.md, installed"
	echo "    persistently; without them probe fails with"
	echo "    'controller needs both TX-quad and RX-quad support'."
fi
echo
echo "Reboot, then check:"
echo "  sudo reboot"
echo "  dmesg | grep -i w6300"
echo "  ip -br link"
