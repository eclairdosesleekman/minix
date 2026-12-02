#!/usr/bin/env python3
"""Summarize MFS4 Phase 5 benchmark CSVs and evaluate provisional targets."""

from __future__ import annotations

import argparse
import csv
import statistics
import sys
from collections import defaultdict
from pathlib import Path


def load_bench(path: Path):
    groups = defaultdict(list)
    with path.open(newline="", encoding="utf-8") as stream:
        reader = csv.DictReader(stream)
        if not reader.fieldnames:
            raise ValueError(f"{path}: missing CSV header")
        # Phase 0/older mfs4_fs_bench CSVs used a 'format' column and had no
        # run/cache-state fields. Retain compatibility, but treat those rows
        # as warm samples; collection conditions still need external review.
        label_field = ("filesystem" if "filesystem" in reader.fieldnames else
                       "format" if "format" in reader.fieldnames else None)
        if label_field is None:
            raise ValueError(f"{path}: expected filesystem or legacy format column")
        for index, row in enumerate(reader, 1):
            try:
                row["filesystem"] = row[label_field]
                row["cache_state"] = row.get("cache_state") or "warm"
                row["elapsed_us"] = float(row["elapsed_us"])
                row["ops_per_sec"] = float(row["ops_per_sec"])
                row["mib_per_sec"] = float(row["mib_per_sec"])
                row["run"] = int(row.get("run") or index)
            except (KeyError, TypeError, ValueError) as exc:
                raise ValueError(f"{path}: invalid benchmark row {row}") from exc
            groups[(row["filesystem"], row["cache_state"], row["workload"])].append(row)
    return groups


def median_mad(rows, field):
    values = [row[field] for row in rows]
    med = statistics.median(values)
    mad = statistics.median(abs(value - med) for value in values)
    return med, mad


def latest_group(groups, label, workload, cache_state="warm"):
    return groups.get((label, cache_state, workload), [])


def evaluate_ratio(name, observed, target, relation, details, results):
    passed = observed >= target if relation == ">=" else observed <= target
    status = "PASS" if passed else "FAIL"
    results.append((name, observed, target, status, details))
    print(f"{name}: {status} (observed={observed:.3f}, target {relation} {target:.3f}; {details})")
    return passed


def load_install(path: Path):
    groups = defaultdict(list)
    with path.open(newline="", encoding="utf-8") as stream:
        for row in csv.DictReader(stream):
            if row.get("phase") != "total":
                continue
            try:
                row["elapsed_s"] = float(row["elapsed_s"])
            except (TypeError, ValueError) as exc:
                raise ValueError(f"{path}: invalid installer timing row {row}") from exc
            groups[row["filesystem"]].append(row)
    return groups


def load_perf_log(path: Path):
    # The MFS server emits one key=value record when an MFS4 volume cleanly
    # unmounts. Repeated mounts may produce several records; use the last one.
    latest = None
    with path.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if not line.startswith("MFS4_PERF,"):
                continue
            fields = {}
            for token in line.strip().split(",")[1:]:
                if "=" in token:
                    key, value = token.split("=", 1)
                    fields[key] = value
            latest = fields
    return latest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("benchmark_csv", type=Path)
    parser.add_argument("--baseline", default="MFS4_0")
    parser.add_argument("--candidate", default="MFS4_1")
    parser.add_argument("--installer-csv", type=Path)
    parser.add_argument("--mfs3-reference", type=Path,
                        help="Phase 0 MFS3 benchmark CSV for regression comparison")
    parser.add_argument("--perf-log", type=Path,
                        help="MFS4 server console log containing MFS4_PERF records")
    parser.add_argument("--baseline-barrier-log", type=Path,
                        help="isolated 1 MiB write log from a diagnostic MFS4 4.0 baseline")
    parser.add_argument("--candidate-barrier-log", type=Path,
                        help="isolated 1 MiB write log from the MFS4 4.1 candidate")
    parser.add_argument("--summary-csv", type=Path)
    args = parser.parse_args()

    groups = load_bench(args.benchmark_csv)
    summary_rows = []
    results = []
    incomplete = False
    failed = False

    print("MFS4 4.1 Phase 5 performance acceptance")
    print(f"baseline={args.baseline}, candidate={args.candidate}")

    # Phase 5 requires at least five warm-cache samples per compared workload.
    workload_metrics = [
        ("sequential_write_1m", "mib_per_sec", 2.0,
         "continuous-write throughput ratio (candidate / baseline)"),
        ("create_unlink", "elapsed_us", 1.05,
         "metadata workload elapsed-time ratio (candidate / baseline)"),
        ("rename", "elapsed_us", 1.05,
         "metadata workload elapsed-time ratio (candidate / baseline)"),
    ]
    for workload, field, target, description in workload_metrics:
        base_rows = latest_group(groups, args.baseline, workload)
        cand_rows = latest_group(groups, args.candidate, workload)
        if len(base_rows) < 5 or len(cand_rows) < 5:
            print(f"{workload}: INCOMPLETE (need >=5 warm samples; "
                  f"baseline={len(base_rows)}, candidate={len(cand_rows)})")
            incomplete = True
            continue
        base_med, base_mad = median_mad(base_rows, field)
        cand_med, cand_mad = median_mad(cand_rows, field)
        ratio = (cand_med / base_med) if base_med else float("inf")
        relation = ">=" if field == "mib_per_sec" else "<="
        ok = evaluate_ratio(workload, ratio, target, relation,
                            f"baseline median={base_med:.3f}, MAD={base_mad:.3f}; "
                            f"candidate median={cand_med:.3f}, MAD={cand_mad:.3f}",
                            results)
        failed = failed or not ok
        summary_rows.append((args.baseline, args.candidate, workload,
                             len(base_rows), base_med, base_mad,
                             len(cand_rows), cand_med, cand_mad, ratio))

    # The design requires no significant MFS3 regression but defines no
    # numeric tolerance. Report medians/MAD for human release review rather
    # than inventing a threshold and returning an automatic PASS.
    if args.mfs3_reference:
        ref_groups = load_bench(args.mfs3_reference)
        for workload, field in (("sequential_write_1m", "mib_per_sec"),
                                ("create_unlink", "elapsed_us"),
                                ("rename", "elapsed_us"),
                                ("small_write_4k", "mib_per_sec"),
                                ("write_fsync_4k", "mib_per_sec")):
            ref_rows = latest_group(ref_groups, "MFS3", workload)
            now_rows = latest_group(groups, "MFS3", workload)
            if len(ref_rows) < 5 or len(now_rows) < 5:
                print(f"MFS3 {workload}: INCOMPLETE (need >=5 warm samples)")
                incomplete = True
                continue
            ref_med, ref_mad = median_mad(ref_rows, field)
            now_med, now_mad = median_mad(now_rows, field)
            ratio = now_med / ref_med if ref_med else float("inf")
            detail = (f"reference median={ref_med:.3f}, MAD={ref_mad:.3f}; "
                      f"current median={now_med:.3f}, MAD={now_mad:.3f}; "
                      f"ratio={ratio:.3f}")
            print(f"MFS3_{workload}: REVIEW ({detail})")
            summary_rows.append(("MFS3_PHASE0", "MFS3_CURRENT", workload,
                                 len(ref_rows), ref_med, ref_mad,
                                 len(now_rows), now_med, now_mad, ratio))
        print("MFS3 functional/performance regression: MANUAL REVIEW REQUIRED")
        incomplete = True
    else:
        print("MFS3 regression: NOT EVALUATED (supply --mfs3-reference)")
        incomplete = True

    if args.installer_csv:
        install_groups = load_install(args.installer_csv)
        base = install_groups.get(args.baseline, [])
        cand = install_groups.get(args.candidate, [])
        if len(base) < 5 or len(cand) < 5:
            print(f"installer_elapsed: INCOMPLETE (need >=5 installs; "
                  f"baseline={len(base)}, candidate={len(cand)})")
            incomplete = True
        else:
            base_med, base_mad = median_mad(base, "elapsed_s")
            cand_med, cand_mad = median_mad(cand, "elapsed_s")
            ratio = cand_med / base_med if base_med else float("inf")
            ok = evaluate_ratio("installer_elapsed", ratio, 0.50, "<=",
                                f"baseline median={base_med:.2f}s, MAD={base_mad:.2f}s; "
                                f"candidate median={cand_med:.2f}s, MAD={cand_mad:.2f}s",
                                results)
            failed = failed or not ok
    else:
        print("installer_elapsed: NOT EVALUATED (supply --installer-csv)")
        incomplete = True

    if args.baseline_barrier_log and args.candidate_barrier_log:
        base_perf = load_perf_log(args.baseline_barrier_log)
        cand_perf = load_perf_log(args.candidate_barrier_log)
        if not base_perf or not cand_perf:
            print("1m_write_barriers: INCOMPLETE (missing baseline or candidate counter log)")
            incomplete = True
        else:
            try:
                base_barriers = int(base_perf["write_chunk_barriers"])
                cand_barriers = int(cand_perf["write_chunk_barriers"])
                cand_chunks = int(cand_perf["write_chunks"])
                cand_bytes = int(cand_perf["write_chunk_bytes"])
            except (KeyError, ValueError):
                print("1m_write_barriers: INCOMPLETE (missing write counters)")
                incomplete = True
            else:
                ratio = cand_barriers / base_barriers if base_barriers else float("inf")
                ok = evaluate_ratio(
                    "1m_write_barriers", ratio, 0.10, "<=",
                    f"baseline barriers={base_barriers}; candidate barriers={cand_barriers}; "
                    f"candidate committed chunks={cand_chunks}, bytes={cand_bytes}",
                    results)
                if cand_chunks != 4 or cand_bytes != 1024 * 1024 or cand_barriers != 16:
                    print("1m_write_shape: FAIL (expected four 256 KiB chunks and 16 barriers)")
                    failed = True
                failed = failed or not ok
    else:
        print("1m_write_barriers: NOT EVALUATED (supply --baseline-barrier-log and --candidate-barrier-log)")
        incomplete = True

    if args.perf_log:
        perf = load_perf_log(args.perf_log)
        if not perf:
            print("journal_barriers: INCOMPLETE (no MFS4_PERF record found)")
            incomplete = True
        else:
            barrier_keys = ("barrier_B1", "barrier_B2", "barrier_B3", "barrier_B4")
            try:
                barrier_values = [int(perf[key]) for key in barrier_keys]
                tx_ok = int(perf["tx_commit_barrier_ok"])
            except (KeyError, ValueError):
                print("journal_barriers: INCOMPLETE (incomplete MFS4_PERF record)")
                incomplete = True
            else:
                passed = (len(set(barrier_values)) == 1 and
                          barrier_values[0] == tx_ok)
                status = "PASS" if passed else "FAIL"
                detail = f"B1..B4={barrier_values}, non-empty durable commits={tx_ok}"
                print(f"journal_barriers: {status} ({detail})")
                results.append(("journal_barriers", barrier_values[0], tx_ok,
                                status, detail))
                failed = failed or not passed
    else:
        print("journal_barriers: NOT EVALUATED (supply --perf-log)")
        incomplete = True

    if args.summary_csv:
        with args.summary_csv.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.writer(stream)
            writer.writerow(("baseline", "candidate", "workload",
                             "baseline_samples", "baseline_median",
                             "baseline_mad", "candidate_samples",
                             "candidate_median", "candidate_mad", "ratio"))
            writer.writerows(summary_rows)

    if failed:
        return 1
    if incomplete:
        return 2
    print("Phase 5 provisional acceptance metrics: PASS")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError) as exc:
        print(f"mfs4_perf_compare: {exc}", file=sys.stderr)
        sys.exit(2)
