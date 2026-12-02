# MFS4 4.1 Phase 5 performance acceptance

This phase implements the measurement and comparison harness described in
MFS4 4.1 Detailed Design §12 (Tables 16 and 17). It intentionally does not
change the on-disk format, four-barrier ordering, fail-closed behavior, or
installer default. Performance targets are provisional release targets, not
claims about results measured in this repository's CI environment.

## 1. Runtime diagnostic counters

The MFS4 journal adapter emits the following records to the MINIX server
console when a writable MFS4 volume is cleanly unmounted:

- MFS4_PERF: transaction counts, cached begins, Commit Record reads, journal
  bytes written, B1/B2/B3/B4 flush calls, separate LMFS and device flush ticks,
  mount recovery ticks, committed write chunk bytes/counts, and committed
  write-chunk barrier count.
- MFS4_PERF_IMAGE: one histogram row per non-zero unique metadata-image count.
- MFS4_PERF_CHUNK: one histogram row per non-zero committed write-chunk size
  bucket (<=32 KiB, <=64 KiB, <=128 KiB, <=256 KiB, >256 KiB).

The hz field gives the MINIX clock frequency for converting tick totals.
Journal byte accounting includes journal Header, Image, and Commit Record
blocks written by the commit path. Recovery time covers mount-time journal
scan/validation, replay, orphan recovery, and the writable-mount clean-marker
transaction. The counters are volatile diagnostics and do not alter disk format
v1.

write_chunk_barriers associates the actual number of barrier callbacks in
each successful write transaction with the committed chunk reported by the
MFS4 write path. This makes the isolated 1 MiB write measurement independent
of non-write metadata transactions performed by mount and unmount.

## 2. Filesystem benchmark matrix

Build mfs4_fs_bench with the MINIX target compiler for use inside the guest.
The repository Makefile can also build a host binary for CI smoke tests.
The comparison script runs on the host with Python 3:

    make -C minix/tests/mfs4 mfs4_fs_bench
    python3 minix/tests/mfs4/mfs4_perf_compare.py --help

Build mfs4_install_tree_stats with the MINIX target compiler and stage that
target binary on the installation media. A host-built Linux binary cannot be
executed by the MINIX installer.

The benchmark retains the detailed-design workloads:
create_unlink, rename, small_write_4k, sequential_write_1m, and
write_fsync_4k. It also includes many_small_files and a request-size sweep
for 32 KiB, 64 KiB, 128 KiB, 256 KiB, and 1 MiB write requests. The extra
workloads help expose metadata scaling and chunk-boundary behavior; they do
not replace the five named baseline workloads.

On the running MINIX guest, change to minix/tests/mfs4 (or set
MFS4_BENCH_BIN to the full executable path), run the matrix once per filesystem
image, and append all samples to a common CSV. Keep a single mountpoint path,
for example /mnt/test, while remounting each image between runs:

    sh mfs4_perf_matrix.sh /tmp/mfs4-raw.csv 200 64 /mnt/test MFS3
    sh mfs4_perf_matrix.sh /tmp/mfs4-raw.csv 200 64 /mnt/test MFS4_0
    sh mfs4_perf_matrix.sh /tmp/mfs4-raw.csv 200 64 /mnt/test MFS4_1

Use the same labels exactly: MFS3, MFS4_0, and MFS4_1. The runner emits
one initial sample followed by five warm samples by default. Override the
number of warm samples only when intentionally collecting a different sample
count:

    MFS4_WARM_RUNS=5 sh mfs4_perf_matrix.sh /tmp/mfs4-raw.csv 200 64 /mnt/test MFS4_1

initial means the first benchmark invocation after the selected guest boot
and mount; it is not a claim that host or device caches have been forcibly
cleared. warm samples run in the same guest session after the first sample.
Record guest reboot/cache preparation separately and do not combine initial and
warm samples when calculating medians.

Repeat the same series for qcow2 and record the qcow2 preallocation policy.
Keep these controls fixed within each comparison: QEMU binary/version,
CPU/memory, controller (virtio-blk or AHCI), host storage device and cache
policy, guest image capacity, partition geometry, mount options, backing-file
location, host free space, and fragmentation. Stop unrelated host I/O during
HDD tests. Record image growth before/after each run. writeback and none
host cache policies may be compared as separate datasets; never use QEMU
cache=unsafe or any configuration that ignores flush requests.

For each filesystem/controller/image-format combination, retain raw benchmark
CSV, QEMU command line, guest/host details, mount options, image-size/growth
information, and console log. Compare medians and median absolute deviations
(MAD), not a best single run.

## 3. Isolated 1 MiB write barrier measurement

The Table 17 target is the number of journal barriers needed by one 1 MiB
contiguous write. Use a fresh MFS4 mount, run exactly one 1 MiB write, then
cleanly unmount so the server emits its MFS4_PERF record:

    ./mfs4_fs_bench /mnt/test MFS4_1 1 1 warm 1 1m_write
    umount /mnt/test

For MFS4 4.1, the isolated run must report:

- write_chunks=4
- write_chunk_bytes=1048576
- write_chunk_barriers=16

The four committed chunks must each be 256 KiB and each use four barriers.
The mount/unmount clean-marker transactions are not included in
write_chunk_barriers.

For a valid MFS4 4.0 comparison, build a diagnostic-only 4.0 baseline that
records the same write-chunk byte and per-transaction barrier fields without
changing its functional behavior or persistence ordering. Run the exact same
isolated workload and retain its console log. The comparator evaluates the
candidate/baseline barrier ratio against the provisional <=0.10 target. Do not
substitute the arithmetic chunk-size estimate for measured baseline counters.

A general benchmark matrix run can also be used for the four-barrier invariant:
the MFS4 console log must have equal B1, B2, B3, and B4 counts, equal to the
number of successful non-empty durable commits.

## 4. Installer timing and installed-tree statistics

The amd64 guided installer supports opt-in timing. With the target-compatible
mfs4_install_tree_stats executable staged on the installation media, run:

    MFS4_INSTALL_TIMING=/tmp/install.csv \
    MFS4_INSTALL_LABEL=MFS4_1 \
    MFS4_INSTALL_TREE_STATS=/mfs4_install_tree_stats \
    minix-install

Use MFS3, MFS4_0, and MFS4_1 labels in their corresponding installer
runs. Repeat each version at least five times with the same distribution-set
archives, partition sizes, qcow2 backing/preallocation settings, controller,
host cache policy, QEMU configuration, and host storage conditions. Capture
the installer console log and both CSV outputs.

The timing CSV contains start/end epochs and elapsed seconds for the total
installation and separate partition, mkfs, bootloader, each pax_<set>,
and post_install phases. In expert mode the installer reuses the existing
partition table, so no partition-creation phase is emitted. Total time starts
at partition creation in automatic mode, or immediately before filesystem
creation in expert mode.

The installed-tree statistics are appended to
/tmp/install.csv.tree.csv and include regular-file count, directory count,
symlink count, special-node count, total regular-file bytes, and regular-file
size buckets. The statistics tool walks the installed root while /usr and
optional /home are mounted.

The installer continues to use its existing PAX_DIRECT_EXTRACT=1 direct
extraction path. The timing records measure each pax set independently; do not
assume a shell loop is the bottleneck without checking the measured phases.
The timing environment variables are opt-in. When unset, the installer follows
its normal path and does not add timing output.

## 5. Comparison and provisional acceptance

Collect at least five warm samples for every compared workload. The
comparison script reports median and MAD and applies the provisional targets
from Table 17:

- Normal MFS4 journal commit: exactly four B1/B2/B3/B4 barriers.
- Isolated 1 MiB contiguous write barrier count: candidate/baseline ratio
  <=0.10 (approximately one tenth of the MFS4 4.0 count).
- Sequential-write throughput: MFS4 4.1 median >=2x MFS4 4.0 median.
- Installer elapsed time: MFS4 4.1 median <=50% of MFS4 4.0 median under the
  same qcow2/HDD conditions.
- create_unlink and rename: MFS4 4.1 median elapsed time no more than 5%
  worse than MFS4 4.0.
- MFS3: compare its current benchmark with the Phase 0 MFS3 reference and
  review the MFS3 regression suite; require no significant functional or
  performance regression. The design specifies no numeric MFS3 tolerance.

Example comparison invocation:

    python3 mfs4_perf_compare.py /tmp/mfs4-raw.csv \
      --baseline MFS4_0 \
      --candidate MFS4_1 \
      --installer-csv /tmp/install.csv \
      --mfs3-reference /tmp/mfs3-phase0.csv \
      --perf-log /tmp/mfs4-1-matrix-console.log \
      --baseline-barrier-log /tmp/mfs4-0-1m-console.log \
      --candidate-barrier-log /tmp/mfs4-1-1m-console.log \
      --summary-csv /tmp/mfs4-phase5-summary.csv

The script returns 2 if required samples/evidence are missing or an
MFS3 manual regression review is still required, 1 when a measured numeric
target fails, and 0 only when all supplied numeric comparisons pass and no
manual review remains. Since the design sets no numeric MFS3 tolerance,
MFS3 medians/MAD are reported for manual review and do not receive an
invented automatic threshold. Missing MFS3 reference, installer records, or
isolated barrier logs must not be interpreted as a pass. Absolute
installation-time limits are deliberately not used because the detailed
design requires a fixed comparison host.

If a target is missed, classify it using the collected flush latency, image
count histogram, journal bytes/write amplification, qcow2 growth, host free
space/fragmentation, and device throughput. Document the risk and release
decision rather than changing journal ordering or weakening flush guarantees.

## 6. Release gate

This change supplies the counter instrumentation, benchmark workload, repeat
runner, result comparator, installer phase timers, and installed-tree
statistics tool. Repository host CI can compile and smoke-test those tools,
but it cannot produce representative MFS3/MFS4 QEMU, qcow2/HDD, controller, or
installer measurements. Phase 5 performance acceptance therefore remains
pending until the matrix and five-run installer comparisons above are executed
on the target environment and their logs/CSVs are attached to the PR.

Do not change the default installer format as part of this phase. The
MFS4 4.1 design explicitly keeps the default unchanged until the release gate
passes and preserves the MFS3 selection path. No disk-format, commit-order,
or Group Commit changes are included here.
