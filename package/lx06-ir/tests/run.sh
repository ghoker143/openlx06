#!/bin/sh
set -eu
T=${TMPDIR:-/tmp}/lx06-test-ir
# shellcheck disable=SC2086
${CC:-cc} -std=gnu11 -O2 -Wall -Wextra -Werror ${CFLAGS:-} -fsanitize=address,undefined -fno-omit-frame-pointer -o "$T" \
	package/lx06-ir/src/ir.c package/lx06-ir/src/ircode.c -lcjson
python3 package/lx06-ir/tests/hold_test.py "$T"
