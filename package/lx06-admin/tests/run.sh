#!/bin/sh
set -eu
M=package/lx06-admin/Cargo.toml
cargo test -q --locked --manifest-path $M
cargo build -q --locked --manifest-path $M
python3 package/lx06-admin/tests/admin_test.py package/lx06-admin/target/debug/lx06-admin
