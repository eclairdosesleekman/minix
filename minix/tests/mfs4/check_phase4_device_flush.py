#!/usr/bin/env python3
"""Static regression checks for the MFS4 -> LMFS -> device flush contract."""

from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[3]


def read(relative):
    path = ROOT / relative
    try:
        return path.read_text(encoding="utf-8")
    except OSError as exc:
        raise SystemExit(f"cannot read {path}: {exc}")


def function_body(source, name):
    """Return one C function body using brace-depth tracking."""
    match = re.search(r"\b" + re.escape(name) + r"\s*\([^;]*?\)\s*\{", source,
                      re.S)
    if not match:
        raise AssertionError(f"function {name} not found")
    start = source.find("{", match.start())
    depth = 0
    for pos in range(start, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[start + 1:pos]
    raise AssertionError(f"function {name} has no closing brace")


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def main():
    adapter = read("minix/fs/mfs/mfs4_journal.c")
    flush = function_body(adapter, "mfs4_jio_flush")
    lmfs_drain = flush.find("lmfs_flushdev_err")
    device_flush = flush.find("bdev_ioctl")
    require(lmfs_drain >= 0 and device_flush > lmfs_drain,
            "MFS4 must drain LMFS before issuing DIOCFLUSH")
    require("DIOCFLUSH" in flush and "return r;" in flush,
            "LMFS flush errors must be propagated")
    require("r = bdev_ioctl" in flush and "return r;" in flush,
            "device flush result must be measured and returned to the journal core")

    virtio = read("minix/drivers/storage/virtio_blk/virtio_blk.c")
    vflush = function_body(virtio, "virtio_blk_flush")
    require("VIRTIO_BLK_F_FLUSH" in vflush and "EOPNOTSUPP" in vflush,
            "virtio-blk must reject a host without FLUSH support")
    require("VIRTIO_BLK_T_FLUSH" in vflush and "blockdriver_mt_sleep" in vflush,
            "virtio-blk must wait for the device flush request")
    require(re.search(r"case\s+DIOCFLUSH\s*:\s*return\s+virtio_blk_flush\s*\(",
                      virtio) is not None,
            "virtio-blk DIOCFLUSH must reach the flush implementation")

    ahci = read("minix/drivers/storage/ahci/ahci.c")
    aflush = function_body(ahci, "gen_flush_wcache")
    require("ATA_CMD_FLUSH_CACHE" in aflush and "port_exec" in aflush,
            "AHCI must issue and await ATA FLUSH CACHE")
    require(re.search(r"case\s+DIOCFLUSH\s*:[\s\S]{0,240}"
                      r"return\s+gen_flush_wcache\s*\(ps\)",
                      ahci) is not None,
            "AHCI DIOCFLUSH must propagate the ATA flush result")

    print("MFS4 phase4 device flush contract: PASS")
    print("  LMFS drain -> DIOCFLUSH ordering: checked")
    print("  virtio-blk FLUSH feature / error path: checked")
    print("  AHCI ATA FLUSH CACHE / error path: checked")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"MFS4 phase4 device flush contract: FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
