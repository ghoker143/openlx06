#!/bin/sh
# Generate board/lx06/linux/lx06_defconfig, the kernel configuration Buildroot takes, from allnoconfig and the
# commented options in lx06.fragment. Fails when an option does not survive: renamed, or a dependency is missing.
#
# usage: make linux-source && tools/mk-kconfig.sh    (after a change of the fragment or the kernel version)
#
# OUT = Buildroot's output directory with the toolchain, default output/lx06
set -e
TOP=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-$TOP/output/lx06}
LINUX=$TOP/board/lx06/linux
VER=$(sed -n 's/^BR2_LINUX_KERNEL_CUSTOM_VERSION_VALUE="\(.*\)"/\1/p' "$TOP/configs/lx06_defconfig")
TAR=${BR2_DL_DIR:-$TOP/dl}/linux/linux-$VER.tar.xz
[ -f "$TAR" ] || { echo "missing $TAR: make linux-source" >&2; exit 1; }

# A tree of its own, as Buildroot builds in the source tree. Our patches add options too.
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir "$W/src" "$W/out"
tar -xf "$TAR" -C "$W/src" --strip-components=1
for p in "$TOP"/board/lx06/patches/linux/*.patch; do patch -s -p1 -d "$W/src" < "$p"; done

export ARCH=arm64 CROSS_COMPILE="$OUT/host/bin/aarch64-linux-"
kmake() { make -s -C "$W/src" O="$W/out" "$@"; }
kmake allnoconfig
"$W/src/scripts/kconfig/merge_config.sh" -m -O "$W/out" "$W/out/.config" "$LINUX/lx06.fragment" >/dev/null
kmake olddefconfig

grep -E '^(CONFIG_[A-Z0-9_]+=|# CONFIG_[A-Z0-9_]+ is not set$)' "$LINUX/lx06.fragment" > "$W/want"
bad=0
while IFS= read -r l; do
	sym=${l#\# }
	sym=${sym%%[= ]*}
	got=$(grep -E "^(# )?$sym(=| is not set$)" "$W/out/.config" || true)
	[ "$got" = "$l" ] || { echo "unmet: $l -> ${got:-absent}" >&2; bad=1; }
done < "$W/want"
[ $bad = 0 ]

kmake savedefconfig
cp "$W/out/defconfig" "$LINUX/lx06_defconfig"
echo "board/lx06/linux/lx06_defconfig: Linux $VER, $(wc -l < "$LINUX/lx06_defconfig") lines"
