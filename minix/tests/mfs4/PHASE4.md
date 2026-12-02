# MFS4 4.1 Phase 4 integration tests

Phase 4 is the cross-layer acceptance phase in the MFS4 4.1 detailed design:
MFS3 regression, MFS4 namespace/data operations, crash/restart recovery, and
device flush behavior. Portable host tests are necessary but do not prove that
the live VFS -> MFS -> LMFS -> block-driver path has passed.

## 1. Portable checks (host CI)

From the repository root:

    make -C minix/tests/mfs4 clean test
    python3 minix/tests/mfs4/check_phase4_device_flush.py

The journal test includes a four-barrier crash/restart matrix. It models loss
of volatile device cache at each barrier and restarts from the durable image;
the next mount must derive EMPTY or COMMITTED from the on-disk Commit Record,
replay when required, and return to EMPTY only after the clear flush.

The device-flush Python check is a source-contract regression check. It verifies
that the MFS4 adapter drains LMFS before DIOCFLUSH, that virtio-blk fails closed
when the host does not advertise VIRTIO_BLK_F_FLUSH, and that AHCI propagates
the ATA FLUSH CACHE result. It does not emulate a controller or prove power-loss
durability.

## 2. Live MFS3/MFS4 syscall workload (inside MINIX)

Build the guest executable in a MINIX build:

    make -C minix/tests/mfs4 mfs4_phase4_fs_test

Mount an unchanged MFS3 golden image and an MFS4 format-v1 test image on
separate mountpoints. Run the exact same workload against each:

    ./mfs4_phase4_fs_test /mnt/mfs3 MFS3
    ./mfs4_phase4_fs_test /mnt/mfs4 MFS4

Each invocation must print its matching PHASE4_FS_OK line and exit zero.
The workload exercises create, 300 KiB write/read across the 256 KiB chunk
boundary, fsync, descriptor and path truncate, sparse-hole/tail reads, stat,
utime, rename, hard link/link count, unlink, symlink/lstat/readlink, mkdir,
rmdir, and open-unlink-close orphan behavior.

After each run, inspect the test volume with the normal read-only filesystem
check tool. No MFS3 image bytes or behavior should change as a result of
running the regression workload. Keep the MFS3 image as a golden fixture; do
not reformat it as part of this test.

## 3. QEMU and device matrix

Run the live guest workload and a clean reboot/remount on each supported
combination. Keep the guest image, host, CPU/memory, partition layout, and
mount options fixed while varying only the row under test.

| Filesystem | Host image | Controller | Required checks |
| --- | --- | --- | --- |
| MFS3 golden | raw | virtio-blk | RO/RW mount and syscall regression |
| MFS4 v1 | raw | virtio-blk | syscall workload, sync, reboot, fsck |
| MFS4 v1 | qcow2 | virtio-blk | syscall workload, sync, reboot, fsck |
| MFS4 v1 | raw | AHCI | syscall workload, sync, reboot, fsck |
| MFS4 v1 | qcow2 | AHCI | syscall workload, sync, reboot, fsck |

For virtio-blk, run once with host FLUSH support and once with the feature
unavailable. The unsupported case must reject the writable mount/flush with
EOPNOTSUPP; it must never be treated as a successful no-op. Use a test host or
emulator configuration that actually withholds VIRTIO_BLK_F_FLUSH and record
the negotiated feature bits. Do not infer this from the image format alone.

For AHCI, verify that the device identifies and executes ATA FLUSH CACHE and
that a command error/timeout is returned to MFS. A device that cannot satisfy
the flush contract must not be used for a writable MFS4 volume.

Never use unsafe write-cache settings to make the tests pass. In particular,
do not use QEMU cache=unsafe.

## 4. Crash and restart acceptance

The host crash matrix covers B1, B2, B3, and B4 with a volatile/durable mock
device. For live QEMU/device acceptance, inject an abrupt guest/device failure
at the same four boundaries (including flush/write errors), reboot from the
same backing image, and check:

* B1 failure or power loss before B2: no uncommitted metadata reaches home.
* B2 success followed by failure: mount discovers the committed record and
  replays valid images.
* B3 completion followed by failure before B4: replay is idempotent.
* B4 is not considered complete until its device flush succeeds.
* A failed flush leaves the volume read-only until restart/recovery; restart
  discards volatile state and rescans the disk.

Also create an open-unlinked inode, force an abrupt server/device restart
before last-close cleanup completes, and verify orphan recovery on the next
writable mount. Run read-only filesystem checks after each recovery.

## 5. Evidence and release gate

For every row, archive the QEMU command line, guest console log, negotiated
virtio features or AHCI identify data, flush errors, reboot/recovery log, and
post-recovery filesystem-check output. Record raw and qcow2 separately.

The source changes in this phase add reproducible host crash tests, a live
syscall exerciser, and driver-contract checks. They do not claim that physical
AHCI devices, a host without virtio FLUSH, or real QEMU power cuts have already
been exercised. Phase 4 remains an acceptance gate until the matrix above is
run on the target MINIX build and its evidence is attached to the PR.
