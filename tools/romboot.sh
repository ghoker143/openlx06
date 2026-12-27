#!/bin/sh
# Boot from RAM through the USB mode of the BootROM, when BL2 in the NAND does not start. Writes nothing.
#
# usage: tools/romboot.sh [BL2 [FIP]]     default: images/bl2.bin and images/fip.bin of the last build
#
# USB mode: micro-USB to the host, short IO pins of the NAND at power-on, let go once the host sees the device.
# The first run of BL2 sets up the DRAM and returns to the BootROM, the second boots the FIP loaded there.
# With vol- held, U-Boot stays in the rescue mode: tools/lx06-rescue.
# U = Amlogic's USB tool ("update" of https://github.com/Stane1983/aml-linux-usb-burn).
set -e
IMAGES=$(cd "$(dirname "$0")/.." && pwd)/output/lx06/images
BL2=${1:-$IMAGES/bl2.bin} FIP=${2:-$IMAGES/fip.bin}
U=${U:-update}
[ -f "$BL2" ] && [ -f "$FIP" ] || { sed -n '4s/^# //p' "$0" >&2; exit 1; }

usb() { timeout 5 "$U" identify 7 2>/dev/null | grep -q '3-1-0-0'; }
bl2() { timeout 10 "$U" cwr "$BL2" 0xfffc0000 >/dev/null && timeout 5 "$U" run 0xfffc0000 >/dev/null; }

usb || { echo 'no speaker in the USB mode of the BootROM' >&2; exit 1; }
bl2
sleep 2
i=0
until usb; do
	i=$((i + 1))
	[ $i -lt 20 ] || { echo 'BL2 did not come back from the DRAM setup' >&2; exit 1; }
	sleep 0.3
done
timeout 20 "$U" write "$FIP" 0x200c000 >/dev/null
bl2
echo 'BL2 started'
