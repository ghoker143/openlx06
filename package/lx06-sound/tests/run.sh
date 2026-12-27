#!/bin/sh
# lx06-sound host tests under ASan/UBSan on the ALSA "null" device: live sources at both drift extremes and at a
# foreign rate (the resampler trim once overflowed inside speexdsp and crashed), a live stream's tail draining
# after its end, and a plain voice stream; every client must get its "played out" reply.
set -eu
OUT=${TMPDIR:-/tmp}/lx06-sound-tests
SRC=$(cd "$(dirname "$0")/../src" && pwd)
COMMON=$(cd "$(dirname "$0")/../../lx06-assistant/src" && pwd)
mkdir -p "$OUT"
cc -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-o "$OUT/test_aux" "$(dirname "$0")/test_aux.c" -lasound
"$OUT/test_aux"
cc -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-o "$OUT/test_volume" "$(dirname "$0")/test_volume.c" \
	-lcjson -lspeexdsp -lasound -lm
"$OUT/test_volume"
cc -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-o "$OUT/test_focus" "$(dirname "$0")/test_focus.c" \
	-lcjson -lspeexdsp -lasound -lm
"$OUT/test_focus"
cc -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-o "$OUT/snd" "$SRC/sound.c" -lcjson -lspeexdsp -lasound -lm
cc -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -o "$OUT/play" -I"$COMMON" "$SRC/lx06-play.c" \
	"$COMMON/oggopus.c" -lopus
SOCK=$OUT/s.sock
"$OUT/snd" -d null -s "$SOCK" -v > "$OUT/snd.log" 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null' EXIT
sleep 0.5
head -c 384000 /dev/urandom > "$OUT/r.raw"
for args in "-l -k 1500 -r 48000 -n 2" "-l -k -1800 -r 48000 -n 2" "-l -k 800 -r 16000 -n 2" "-r 24000 -n 1"; do
	# shellcheck disable=SC2086
	timeout 30 "$OUT/play" -s "$SOCK" -c aux $args "$OUT/r.raw" || { echo "FAIL: play $args"; cat "$OUT/snd.log"; exit 1; }
done
# Ogg Opus (the stock prompts' format), when an encoder is around to make one
if command -v ffmpeg > /dev/null; then
	ffmpeg -loglevel error -y -f lavfi -i "sine=frequency=660:duration=1.5" -ac 1 -c:a libopus "$OUT/t.opus"
	timeout 30 "$OUT/play" -s "$SOCK" -c voice "$OUT/t.opus" 2> "$OUT/play.log" || { echo "FAIL: play opus"; cat "$OUT/play.log"; exit 1; }
	grep -q 'audio 48000 Hz x1' "$OUT/snd.log" || { echo "FAIL: opus format"; cat "$OUT/snd.log"; exit 1; }
	head -c 100 /dev/urandom | { printf OggS; cat; } > "$OUT/bad.opus"
	if "$OUT/play" -s "$SOCK" "$OUT/bad.opus" 2> /dev/null; then echo "FAIL: bad opus accepted"; exit 1; fi
fi
kill $PID
wait $PID 2>/dev/null || true
trap - EXIT
if grep -q 'AddressSanitizer\|runtime error' "$OUT/snd.log"; then cat "$OUT/snd.log"; echo FAIL; exit 1; fi
echo "sound tests passed"
