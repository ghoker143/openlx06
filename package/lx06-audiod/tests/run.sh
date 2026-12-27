#!/bin/sh
set -eu
CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/lx06-audiod-tests
mkdir -p "$OUT"

if pkg-config --exists libcjson 2>/dev/null; then
	CJSON_CFLAGS=$(pkg-config --cflags libcjson)
	CJSON_LIBS=$(pkg-config --libs libcjson)
else
	CJSON_CFLAGS=
	CJSON_LIBS=-lcjson
fi
if pkg-config --exists alsa 2>/dev/null; then
	ALSA_CFLAGS=$(pkg-config --cflags alsa)
	ALSA_LIBS=$(pkg-config --libs alsa)
else
	ALSA_CFLAGS=
	ALSA_LIBS=-lasound
fi
if pkg-config --exists speexdsp 2>/dev/null; then
	SPEEX_CFLAGS=$(pkg-config --cflags speexdsp)
	SPEEX_LIBS=$(pkg-config --libs speexdsp)
else
	SPEEX_CFLAGS=
	SPEEX_LIBS=-lspeexdsp
fi

# speexdsp is only the reference here
# shellcheck disable=SC2086
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $SPEEX_CFLAGS \
	-Ipackage/lx06-audiod/src -o "$OUT/test_dsp" package/lx06-audiod/tests/test_dsp.c \
	package/lx06-audiod/src/aec.c package/lx06-audiod/src/dsp.c $SPEEX_LIBS -lm
"$OUT/test_dsp"

# shellcheck disable=SC2086
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS $ALSA_CFLAGS \
	-Ipackage/lx06-audiod/src -o "$OUT/test_bus" package/lx06-audiod/tests/test_bus.c \
	package/lx06-audiod/src/afe.c package/lx06-audiod/src/aec.c package/lx06-audiod/src/dsp.c \
	package/lx06-audiod/src/dnnvad.c package/lx06-audiod/src/rice.c \
	$CJSON_LIBS $ALSA_LIBS -lm
"$OUT/test_bus"

# Same capture loop and sockets, with a timed wake in place of the proprietary models.
# shellcheck disable=SC2086
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS $ALSA_CFLAGS \
	-Ipackage/lx06-audiod/src -o "$OUT/test_capture" package/lx06-audiod/tests/wake_stub.c \
	package/lx06-audiod/src/audiod.c package/lx06-audiod/src/afe.c package/lx06-audiod/src/aec.c \
	package/lx06-audiod/src/dsp.c package/lx06-audiod/src/dnnvad.c \
	$CJSON_LIBS $ALSA_LIBS -lm
python3 package/lx06-audiod/tests/test_capture.py "$OUT/test_capture"
