#!/bin/sh
# Exercise the real updater with regular files for NAND, fake sysfs and a
# recorded boot environment. No cross build or access to MTD devices needed.
set -eu
base=$(mktemp -d)
trap 'rm -rf "$base"' EXIT
base=$(cd "$base" && pwd)
sed 's|/sys/|$T/sys/|g; s|/proc/|$T/proc/|g; s|/run/|$T/run/|g; s|/tmp/|$T/tmp/|g; s|/dev/mtd|$T/dev/mtd|g; s|/dev/ubi2|$T/dev/ubi2|g' \
	board/lx06/rootfs-overlay/usr/sbin/lx06-update > "$base/update"
cd "$base"
echo lx06-ab-v1 > layout
printf '\320\015\376\355test kernel' > boot.itb
printf 'hsqstest root' > rootfs.squashfs
sha256sum layout boot.itb rootfs.squashfs > SHA256SUMS
tar -cf bundle.tar SHA256SUMS layout boot.itb rootfs.squashfs

fw_printenv() { awk -v key="$2" '$1==key {v=$2} END {print v}' "$T/env"; }
fw_setenv() {
	cat "$2" >> "$T/env"
	order=$(awk '$1=="BOOT_ORDER" {print $2,$3}' "$2")
	echo "select $order $(fw_printenv -n BOOT_${target}_LEFT)" >> "$T/writes"
}
ubiattach() {
	echo "attach $2" >> "$T/writes"
	mkdir "$u/ubi2"
	echo "$2" > "$u/ubi2/mtd_num"
	echo 0 > "$u/ubi2/volumes_count"
	echo 0 > "$u/ubi2/avail_eraseblocks"
	if [ "$scenario" != empty ]; then
		ubimkvol
		if [ "$cur_slot" = B ]; then echo 36 > "$u/ubi2/avail_eraseblocks"; fi
	fi
}
ubimkvol() {
	mkdir "$u/ubi2_0"
	echo 1 > "$u/ubi2/volumes_count"
	echo rootfs > "$u/ubi2_0/name"
	echo 37584896 > "$u/ubi2_0/data_bytes"
}
ubirsvol() { echo resize >> "$T/writes"; }
ubiupdatevol() {
	cp "$2" "$1"
	if [ "$scenario" = bad-root ]; then echo corrupt > "$1"; fi
}
ubidetach() { echo "detach $2" >> "$T/writes"; }
flash_erase() { echo "erase $2" >> "$T/writes"; }
nandwrite() { cp "$4" "$3"; }
nanddump() {
	if [ "$scenario" = bad-fit ]; then echo corrupt; else cat "$3"; fi
}
sync() { :; }

partition() {
	d=$T/sys/class/mtd/mtd$1
	mkdir -p "$d"
	echo "$2" > "$d/name"
	echo "$3" > "$d/offset"
	echo "$4" > "$d/size"
	echo "$5" > "$d/bad_blocks"
	echo 131072 > "$d/erasesize"
	echo 0x400 > "$d/flags"
}

check() {
	cur_slot=$1 scenario=$2
	T=$base/$1-$2
	u=$T/sys/class/ubi
	mkdir -p "$T/tmp" "$T/run" "$T/proc" "$T/dev" "$u/ubi0" "$u/ubi1"
	partition 3 boot0 16777216 5242880 0
	partition 4 boot1 23068672 6291456 0
	partition 5 system0 29360128 41943040 0
	partition 6 env 22020096 1048576 0
	partition 7 system1 71303168 42205184 2
	case $cur_slot in
		A) target=B; source=5; system=7; fit=4 ;;
		B) target=A; source=7; system=5; fit=3 ;;
	esac
	echo "rauc.slot=$cur_slot root=/dev/ubiblock0_0 lx06.ab=1" > "$T/proc/cmdline"
	echo 'ubi1:data /data ubifs rw,noatime 0 0' > "$T/proc/mounts"
	echo "$source" > "$u/ubi0/mtd_num"
	echo 8 > "$u/ubi1/mtd_num"
	echo 'UBI#' > "$T/dev/mtd$system"
	printf 'BOOT_A_LEFT 3\nBOOT_B_LEFT 3\n' > "$T/env"
	: > "$T/writes"
	set -- "$base/bundle.tar"
	case $scenario in
		wrong-root) echo "$system" > "$u/ubi0/mtd_num" ;;
		check) set -- -n "$@" ;;
	esac
	# Run in a separate shell context with errexit active even on expected failures.
	set +e
	(trap - EXIT; set -e; . "$base/update") > "$T/log" 2>&1
	status=$?
	set -e
	case $scenario in
		check|wrong-root)
			if [ "$scenario" = check ]; then [ "$status" = 0 ]; else [ "$status" != 0 ]; fi
			[ ! -s "$T/writes" ] && [ "$(wc -l < "$T/env")" = 2 ] || exit 1
			return ;;
	esac
	grep -qx "BOOT_${target}_LEFT 0" "$T/env"
	case $scenario in
		bad-*)
			[ "$status" != 0 ]
			grep -q 'read-back mismatch' "$T/log"
			[ "$(fw_printenv -n BOOT_${target}_LEFT)" = 0 ] ;;
		*)
			[ "$status" = 0 ]
			cmp boot.itb "$T/dev/mtd$fit"
			cmp rootfs.squashfs "$T/dev/ubi2_0"
			grep -qx "BOOT_ORDER $target $cur_slot" "$T/env"
			[ "$(fw_printenv -n BOOT_${target}_LEFT)" = 1 ] ;;
	esac
	{
		echo "select $cur_slot $target 0"
		echo "attach $system"
		if [ "$cur_slot" = B ]; then echo resize; fi
		echo "detach $system"
		if [ "$scenario" != bad-root ]; then echo "erase $T/dev/mtd$fit"; fi
		case $scenario in bad-*) ;; *) echo "select $target $cur_slot 1" ;; esac
	} | cmp - "$T/writes"
}

for slot in A B; do
	for case_name in check wrong-root ok bad-root bad-fit; do check "$slot" "$case_name"; done
done
check A empty
echo 'lx06-update: A/B selection, empty UBI, preflight and read-back failures passed'
