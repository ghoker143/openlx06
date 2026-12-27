#!/bin/sh
set -eu
OUT=${TMPDIR:-/tmp}/lx06-dlna-tests
export OUT
mkdir -p "$OUT"
M=package/lx06-dlna/Cargo.toml
sh package/lx06-assistant/tests/build.sh &
build=$!
cargo test -q --locked --manifest-path $M
cargo build -q --locked --manifest-path $M
wait $build
python3 package/lx06-dlna/tests/dlna_test.py package/lx06-dlna/target/debug/lx06-dlna "$OUT/lx06-assistant" "$OUT/lx06-sound"
