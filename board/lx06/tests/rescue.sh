#!/bin/sh
# tools/lx06-rescue fip against a simulated speaker: four FIP copies, the state register, a BL2 that picks the copy
set -eu
R=$(cd "$(dirname "$0")/../../.." && pwd); W=$(mktemp -d); trap 'rm -rf "$W"' EXIT; cd "$W"
cat > fastboot <<'F'
#!/bin/sh
# state: c0-c3 flash copies, st register, con console, buf staged, back read buffer; writes logs erase and write
cd "$(dirname "$0")"
fail() { echo "FAILED (remote: '')"; exit 1; }
copy() { echo $(( (0x$1 - 0x800000) / 0x200000 )); }
case $1 in
devices) echo 'x fastboot'; exit ;;
stage) cp "$2" buf; exit ;;
oem) ;;
*) exit 1 ;;
esac
[ "$2" != console ] || { sed 's/^/(bootloader) /' con; : > con; exit; }
c=${2#run:}; [ ${#c} -le 56 ] || fail
set -- $c
case $c in
"setenv rs1 "*|"setenv rs2 "*) echo "$3" > "$2" ;;
'setenv rsha ${rs1}${rs2}') cat rs1 rs2 | tr -d '\n' > rsha ;;
"md.l 0xff6345cc 1") echo "ff6345cc: $(cat st)     ...." >> con ;;
"mw.l 0xff6345cc 0") echo 00000000 > st ;;
"nand read 0x3000000 "*) n=$(copy "$4"); [ ! -e "ecc$n" ] || fail; head -c $((0x$5)) "c$(copy "$4")" > back ;;
"nand erase "*) n=$(copy "$3"); rm -f "ecc$n"; : > "c$n"; echo "erase $n" >> writes ;;
"nand write 0x1000000 "*) n=$(copy "$4"); [ ! -e "bad$n" ] || { echo junk > "c$n"; exit 0; }; cp buf "c$n"; echo "write $n" >> writes ;;
'hash -v sha256 0x3000000 '*) [ "$(sha256sum < back | cut -d' ' -f1)" = "$(cat rsha)" ] || fail ;;
*) echo "unexpected: $c" >&2; fail ;;
esac
F
chmod +x fastboot; export FASTBOOT="$W/fastboot"
fip() { { head -c 16 /dev/zero; printf '\001\000\144\252'; head -c 5000 /dev/zero | tr '\0' "$1"; } > "$1.bin"; }
fip o; fip n; fip x
pad() { cp "$1.bin" p; head -c $((6144 - $(stat -c %s p))) /dev/zero | tr '\0' '\377' >> p; }
flash() { i=0; for k; do pad $k; cp p c$i; i=$((i+1)); done; }
holds() { i=0; for k; do pad $k; cmp -s p c$i || { echo "FAIL $T: copy $i is not $k"; cat out; exit 1; }; i=$((i+1)); done; }
run() { : > con; : > writes; r=0; sh "$R/tools/lx06-rescue" fip "$@" > out 2>&1 || r=$?; }
want() { [ $r = "$1" ] && grep -q -- "$2" out || { echo "FAIL $T: exit $r"; cat out; exit 1; }; }
untouched() { [ ! -s writes ] || { echo "FAIL $T: wrote"; cat writes; exit 1; }; }

flash o o o o; echo 4c584700 > st
T='dry run'; run n.bin; want 0 'would write: 0'; untouched
T='first run'; run n.bin --yes; want 0 'reboot'; holds n o o o
T='again without a reset'; run n.bin --yes; want 1 'has not started yet'; untouched
T='new FIP hangs'; echo 4c584701 > st; run n.bin --yes; want 1 'did not start'; untouched
T='another FIP instead'; run x.bin --yes; want 0 'reboot'; holds x o o o
T='tried, not good'; echo 4c584600 > st; run x.bin --yes; want 1 'has not started yet'; untouched
T='second run'; echo 4c584700 > st; run x.bin --yes; want 0 'copy 3 written'; holds x x x x
T='nothing to do'; run x.bin --yes; want 0 'nothing to do'; untouched
T='interrupted second run'; flash x x o o; run x.bin --yes; want 0 'copy 3 written'; holds x x x x; ! grep -q 1 writes
T='write error'; flash o o o o; : > bad0; run n.bin --yes; want 1 'copy 0 differs'; rm bad0; run n.bin --yes; want 0 reboot; holds n o o o
T='unreadable copies'; echo 4c584700 > st; flash n n n n; : > ecc2; run n.bin; want 0 'would write:  2'; run n.bin --yes; want 0 'copy 2 written'; holds n n n n
: > ecc0; run n.bin --yes; want 0 'copy 0 written'; holds n n n n
T='no FIP'; echo hello > t.bin; run t.bin --yes; want 1 'is not a FIP'; untouched
T='bad option'; run n.bin --all; want 1 usage; untouched
echo 'lx06-rescue: two-step FIP update, unproven, hanging and failed copies passed'
