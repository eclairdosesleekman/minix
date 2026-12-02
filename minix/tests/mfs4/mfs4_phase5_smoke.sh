#!/bin/sh
# Host smoke test for the Phase 5 benchmark and install-tree tools.
set -eu

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

./mfs4_fs_bench "$tmp" HOST_SMOKE 2 1 warm 1 all > "$tmp/all.csv"
grep -q 'many_small_files' "$tmp/all.csv"
grep -q 'chunk_write_256k' "$tmp/all.csv"

./mfs4_fs_bench "$tmp" HOST_SMOKE 1 1 warm 2 1m_write > "$tmp/one-mib.csv"
grep -q 'sequential_write_1m' "$tmp/one-mib.csv"

./mfs4_install_tree_stats "$tmp" HOST_SMOKE > "$tmp/tree.csv"
grep -q 'HOST_SMOKE' "$tmp/tree.csv"

echo "MFS4 Phase 5 benchmark smoke test: PASS"
