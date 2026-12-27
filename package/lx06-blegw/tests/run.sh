#!/bin/sh
set -eu

CC=${CC:-cc}
OUT=${TMPDIR:-/tmp}/lx06-blegw-tests
mkdir -p "$OUT"

if pkg-config --exists libcjson 2>/dev/null; then
	CJSON_CFLAGS=$(pkg-config --cflags libcjson)
	CJSON_LIBS=$(pkg-config --libs libcjson)
else
	CJSON_CFLAGS=
	CJSON_LIBS=-lcjson
fi

# shellcheck disable=SC2086
"$CC" -std=c11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS \
	-o "$OUT/test_beacon" package/lx06-blegw/tests/test_beacon.c $CJSON_LIBS -lcrypto
"$OUT/test_beacon"

# shellcheck disable=SC2086
"$CC" -std=c11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS \
	-o "$OUT/test_gw" package/lx06-blegw/tests/test_gw.c package/lx06-blegw/src/discovery.c \
	package/lx06-blegw/src/pb_adv.c package/lx06-blegw/src/prov.c package/lx06-blegw/src/rdt.c $CJSON_LIBS -lcrypto
"$OUT/test_gw"

# shellcheck disable=SC2086
"$CC" -std=c11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS \
	-o "$OUT/test_mesh" package/lx06-blegw/tests/test_mesh.c package/lx06-blegw/src/meshcrypto.c \
	package/lx06-blegw/src/pb_adv.c $CJSON_LIBS -lcrypto
"$OUT/test_mesh"

# shellcheck disable=SC2086
"$CC" -std=c11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} $CJSON_CFLAGS -fsanitize=address,undefined \
	-o "$OUT/test_prov" package/lx06-blegw/tests/test_prov.c package/lx06-blegw/src/prov.c \
	package/lx06-blegw/src/rdt.c $CJSON_LIBS -lcrypto
"$OUT/test_prov"
