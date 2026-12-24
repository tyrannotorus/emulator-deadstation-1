#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
#
# Deadstation 1 for NextUI on the TrimUI Brick (tg5040) and the Anbernic H700 handhelds (h700). NextUI passes the game picked
# in Roms: a disc (.chd, .cue, .pbp) or an .m3u naming its discs.
PAK_DIR="$(cd "$(dirname "$0")" && pwd)"
PAK_NAME="$(basename "$PAK_DIR")"
PAK_NAME="${PAK_NAME%.*}"

rm -f "$LOGS_PATH/$PAK_NAME.txt"
exec >>"$LOGS_PATH/$PAK_NAME.txt" 2>&1
echo "$0" "$@"
cd "$PAK_DIR" || exit 1

ROM="$1"
if [ ! -f "$ROM" ]; then
	echo "Deadstation: no game at $ROM"
	exit 1
fi
case "$PLATFORM" in
tg5040 | h700) ;;
*)
	echo "Deadstation: not for PLATFORM=$PLATFORM"
	exit 1
	;;
esac

# Memory cards are kept in DEADSTATION_HOME. The BIOS is read from the pak's own bios/ when it holds
# one, else from the firmware's Bios/PS; without either the core's own BIOS runs.
export DEADSTATION_HOME="$USERDATA_PATH/$PAK_NAME"
export HOME="$DEADSTATION_HOME"
mkdir -p "$DEADSTATION_HOME" "$PAK_DIR/bios"
if [ -n "$(ls -A "$PAK_DIR/bios" 2>/dev/null)" ]; then
	export DEADSTATION_BIOS="$PAK_DIR/bios"
else
	export DEADSTATION_BIOS="$BIOS_PATH/PS"
fi

# For the menu: the game's name
export DEADSTATION_ROM="$ROM"

cleanup() {
	rm -f /tmp/stay_awake
	[ -n "$CONSOLE_LEVEL" ] && echo "$CONSOLE_LEVEL" >/proc/sys/kernel/printk
	sync
}
trap cleanup EXIT INT TERM HUP QUIT

# no auto sleep while playing
echo 1 >/tmp/stay_awake
# The kernel's messages off the serial console while playing (dmesg still has them): they hold up the display's flip,
# and a weak Wi-Fi link's reconnects stalled frames up to 200 ms
CONSOLE_LEVEL="$(cut -f1 /proc/sys/kernel/printk)"
echo 1 >/proc/sys/kernel/printk || echo "Deadstation: the kernel's console is still on: frames can stall on its messages"
# NextUI starts paks at its performance clock; run at its Auto, as its own emulators do
sh "$SYSTEM_PATH/bin/governor.sh" auto
# an H700: NextUI's display mode and page, to put back should deadstation be killed before restoring them (NextUI draws
# without panning: a page left shown past its own stays on the screen)
if [ "$PLATFORM" = h700 ]; then
	FB_GEOMETRY="$(fbset | sed -n 's/^[[:space:]]*geometry //p')"
	FB_PAN="$(cat /sys/class/graphics/fb0/pan)"
	# NextUI's own rows (its two pages) and a page's
	FB_ROWS="$(cut -d, -f2 /sys/class/graphics/fb0/virtual_size)"
	FB_HEIGHT="$(sed -n '1s/^[^x]*x\([0-9]*\).*/\1/p' /sys/class/graphics/fb0/modes)"
fi

# exit 86: the game's other core chosen in Options (Emulator or its recomp module): started again, deadstation hosting the
# module when that is the core (ui/src/host.h), as often as the player switches (each exit 86 is a press in a menu)
while :; do
	"$PAK_DIR/deadstation" "$ROM"
	code=$?
	echo "Deadstation: deadstation exited with $code"
	[ "$code" = 86 ] || break
done
# NextUI's display mode again, should deadstation have been killed before restoring it
if [ "$PLATFORM" = h700 ]; then
	SHOWN="$(cut -d, -f2 /sys/class/graphics/fb0/pan)"
	# shellcheck disable=SC2086
	[ -n "$FB_GEOMETRY" ] && fbset -g $FB_GEOMETRY
	# The rule Deadstation's own end follows (Panel::restoreMode: what the screen shows stays up until NextUI draws), as far
	# as a shell can, which only pans (its read of fb0 can be stale, so it copies no picture): a page within NextUI's two is
	# left on the screen; one past them (deadstation killed before putting NextUI's back): NextUI's page as found, or its
	# first if that one is past its mode's (the kernel refuses it)
	if [ -n "$SHOWN" ] && [ -n "$FB_ROWS" ] && [ -n "$FB_HEIGHT" ] && [ "$SHOWN" -le "$FB_HEIGHT" ] \
		&& [ $((SHOWN + FB_HEIGHT)) -le "$FB_ROWS" ]; then
		echo "0,$SHOWN" > /sys/class/graphics/fb0/pan 2> /dev/null
	else
		{ [ -n "$FB_PAN" ] && echo "$FB_PAN" > /sys/class/graphics/fb0/pan; } 2> /dev/null || echo 0,0 > /sys/class/graphics/fb0/pan
	fi
else
	command -v fbset > /dev/null && fbset -g 1024 768 1024 16384 32
fi
# and the panel's own rate (core/deadstation/panel.cpp)
"$PAK_DIR/deadstation" --restore-panel
# the rest is the Brick's own: the link (core/deadstation/link.cpp) never runs on an H700
[ "$PLATFORM" = tg5040 ] || exit 0
# the USB ports as they were, should it have been killed with its USB link up (core/deadstation/link.cpp):
# ADB alone on the bottom port, and the port a device again if deadstation made it a host
G=/sys/kernel/config/usb_gadget/g1
if [ -e "$G/configs/c.1/ffs.deadstation" ]; then
	echo >"$G/UDC"
	rm -f "$G/configs/c.1/ffs.deadstation"
	umount /dev/usb-ffs/deadstation
	rmdir /dev/usb-ffs/deadstation "$G/functions/ffs.deadstation"
	sleep 0.3
	[ -n "$(cat "$G/UDC")" ] || ls /sys/class/udc >"$G/UDC"
fi
if [ -f /tmp/deadstation-link-host ]; then
	# reading this file is what switches the port (Allwinner's driver)
	cat /sys/devices/platform/soc/usbc0/usb_device >/dev/null
	rm -f /tmp/deadstation-link-host
fi
# and the top port's 5 V, off while a Brick there ran on its own battery
if [ -f /tmp/deadstation-link-top-off ]; then
	D=/sys/kernel/debug/sunxi_pinctrl
	echo r_pio >$D/dev_name
	echo PL8 >$D/sunxi_pin
	echo 'PL8 1' >$D/data
	rm -f /tmp/deadstation-link-top-off
fi
