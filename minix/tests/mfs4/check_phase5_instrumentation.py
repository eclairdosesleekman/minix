#!/usr/bin/env python3
"""Static consistency checks for MFS4 Phase 5 counter and installer hooks."""

from pathlib import Path
import sys


ROOT = Path(__file__).resolve().parents[3]


def read(relative):
    try:
        return (ROOT / relative).read_text(encoding="utf-8")
    except OSError as exc:
        raise AssertionError(f"cannot read {relative}: {exc}") from exc


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def main():
    journal = read("minix/fs/mfs/mfs4_journal.c")
    for field in (
        "tx_commit_barrier_ok",
        "journal_bytes",
        "lmfs_flush_ticks",
        "device_flush_ticks",
        "recovery_ticks",
        "write_chunk_bytes",
        "write_chunk_barriers",
        "barrier_B1",
        "barrier_B2",
        "barrier_B3",
        "barrier_B4",
        "MFS4_PERF_IMAGE",
        "MFS4_PERF_CHUNK",
    ):
        require(field in journal, f"server diagnostics missing {field}")

    core = read("minix/fs/mfs/mfs4_journal_core.c")
    for field in (
        "tx_commit_count",
        "tx_commit_success_count",
        "tx_commit_barrier_success_count",
        "tx_abort_count",
        "image_count_histogram",
        "barrier_flush_count[0]",
        "barrier_flush_count[1]",
        "barrier_flush_count[2]",
        "barrier_flush_count[3]",
        "journal_bytes_written",
        "write_chunk_barrier_count",
    ):
        require(field in core, f"portable journal counter missing {field}")

    table = read("minix/fs/mfs/table.c")
    require("mfs4_journal_note_write_chunk((size_t)result)" in table,
            "committed MFS4 write path must record actual chunk lengths")

    installer = read("distrib/amd64/installer/install.sh")
    require("INSTALL_TIMING_ENABLED=no" in installer,
            "installer measurement must be opt-in")
    require('PAX_DIRECT_EXTRACT=1 pax -rzv -pe -f "$set_file"' in installer,
            "installer must retain the direct pax extraction path")
    for phase in ("partition", "mkfs", "bootloader", "post_install", "total"):
        require(f"install_timer_record {phase}" in installer or
                f"install_timer_record_range {phase}" in installer,
                f"installer timing phase missing {phase}")
    require('install_timer_record "pax_$set_name"' in installer,
            "installer must record each pax set separately")
    require('"$INSTALL_TREE_STATS" "$MNT" "$INSTALL_TIMING_LABEL"' in installer,
            "installer must invoke the installed-tree statistics collector")

    print("MFS4 Phase 5 instrumentation consistency: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"MFS4 Phase 5 instrumentation consistency: FAIL: {exc}",
              file=sys.stderr)
        sys.exit(1)
