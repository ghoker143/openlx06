#!/bin/sh
# Buildroot does not see that a source file has changed. Print the targets that make it build a package again:
#   changed.sh dirclean OUTPUT   from the start: a patch has changed, or the sources of one of our C programs (they
#                                have no incremental build, and a file that was removed here would stay there)
#   changed.sh rebuild OUTPUT    with what is there: our Rust programs, Linux and U-Boot
# A package that was never built needs neither.
set -eu
cd "$(dirname "$0")/.."
build=$2/build

# newer PACKAGE STEP FILE...: is one of the files newer than the last time the package got to this step?
newer() {
	stamp=
	# with its version: linux-7.3 but not linux-firmware-2026; those of our own packages are commits
	case "$1" in lx06-*) version='-*' ;; *) version='-[0-9v]*' ;; esac
	for s in "$build/$1"/.stamp_$2 "$build/$1"$version/.stamp_$2; do
		[ -e "$s" ] && { [ -z "$stamp" ] || [ "$s" -nt "$stamp" ]; } && stamp=$s
	done
	shift 2
	[ -n "$stamp" ] && [ -n "$(find "$@" -name tests -prune -o -name target -prune -o \
		-type f -newer "$stamp" -print | head -n 1)" ]
}

for dir in package/*; do
	p=$(basename "$dir")
	how=dirclean
	[ ! -e "$dir/Cargo.toml" ] || how=rebuild
	[ "$how" = "$1" ] || continue
	# the step that took the sources, not the build: that may have failed
	step=rsynced
	grep -q 'SITE_METHOD = local' "$dir/$p.mk" || step=patched
	# with the directories of other packages and of the board that its .mk file takes files from
	used=$(grep -ohE '(package/lx06-[a-z]+/src|board/lx06/(dts|uboot))' "$dir/$p.mk" | sort -u)
	# shellcheck disable=SC2086 # we need the word splitting
	newer "$p" "$step" "$dir" $used && echo "$p-$how"
done

case "$1" in
dirclean)
	for dir in board/lx06/patches/*; do
		p=$(basename "$dir")
		newer "$p" patched "$dir" && echo "$p-dirclean"
	done
	;;
rebuild)
	newer linux built board/lx06/dts board/lx06/linux && echo linux-rebuild
	newer uboot built board/lx06/dts board/lx06/uboot && echo uboot-rebuild
	;;
esac
exit 0
