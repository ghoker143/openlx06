#!/bin/sh
# Assemble what the speaker boots:
#   bl2.bin          BL2 (lx06-spl), for the bootloader area of the NAND
#   fip.bin          SCP firmware, TF-A BL31 and U-Boot, for tpl: tools/lx06-rescue fip
#   boot.itb         kernel and device tree, the same for both slots
#   lx06-update.tar  boot.itb and rootfs.squashfs, for lx06-update on the speaker
#   system.ubi       rootfs.squashfs as a UBI image: tools/lx06-rescue flash
#   ramboot.itb      the whole system in RAM: tools/lx06-rescue ramboot
set -e
BOARD=$(cd "$(dirname "$0")" && pwd)
cd "$BINARIES_DIR"

fits() { # FILE LIMIT
	[ "$(stat -c %s "$1")" -le $(($2)) ] || { echo "post-image: $1 is larger than $2 bytes" >&2; exit 1; }
}
fit() { # NAME LIMIT
	cp "$BOARD/$1.its" .
	"$HOST_DIR/bin/mkimage" -f "$1.its" "$1.itb" >/dev/null
	rm "$1.its"
	fits "$1.itb" "$2"
}

cp lx06-spl.bin bl2.bin
python3 -I "$BOARD/../../tools/mkfip.py" --bl30 lx06-scp.bin --bl31 bl31.bin --bl33 u-boot.bin fip.bin
fits fip.bin 0x200000

[ Image.zst -nt Image ] || "$HOST_DIR/bin/zstd" -q -f --ultra -22 --no-check Image -o Image.zst
fit boot 0x500000	# boot0, the smaller of the two partitions
"$HOST_DIR/bin/zstd" -q -f -T0 -10 rootfs.cpio -o rootfs.cpio.zst	# only for the USB cable: fast, not small
fit ramboot 0x4000000	# the fastboot buffer

# system0: 320 blocks, less 20 for bad blocks and 4 for UBI
fits rootfs.squashfs '296 * 126976'
sed "s|BINARIES_DIR|$BINARIES_DIR|" "$BOARD/ubinize.cfg" > ubinize.cfg
"$HOST_DIR/sbin/ubinize" -o system.ubi -p 128KiB -m 2048 -s 2048 ubinize.cfg
rm ubinize.cfg
fits system.ubi 0x2800000

# lx06-update refuses a bundle for another NAND layout
echo lx06-ab-v1 > layout
sha256sum layout boot.itb rootfs.squashfs > SHA256SUMS
tar -cf lx06-update.tar --owner=0 --group=0 SHA256SUMS layout boot.itb rootfs.squashfs
rm layout SHA256SUMS
