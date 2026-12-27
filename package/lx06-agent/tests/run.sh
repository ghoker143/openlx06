#!/bin/sh
set -eu
OUT=${TMPDIR:-/tmp}/lx06-agent-tests
export OUT
mkdir -p "$OUT"
M=package/lx06-agent/Cargo.toml
sh package/lx06-assistant/tests/build.sh &
build=$!
cargo test -q --locked --manifest-path $M
cargo build -q --locked --manifest-path $M
wait $build
python3 package/lx06-agent/tests/web_test.py package/lx06-agent/target/debug/lx06-agent &
web=$!
python3 package/lx06-agent/tests/agent_test.py package/lx06-agent/target/debug/lx06-agent "$OUT/lx06-assistant" "$OUT/lx06-sound"
wait $web
