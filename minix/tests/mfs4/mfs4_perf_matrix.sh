#!/bin/sh
# Run the filesystem benchmark once in initial-cache state and five warm runs.
# Usage: mfs4_perf_matrix.sh output.csv iterations sequential-MiB mountpoint label [...]
set -eu

if [ "$#" -lt 5 ]; then
	echo "usage: $0 output.csv iterations sequential-MiB mountpoint label [...]" >&2
	exit 2
fi

output=$1
iterations=$2
sequential_mib=$3
shift 3

case "$iterations" in ''|*[!0-9]*|0) echo "invalid iterations" >&2; exit 2 ;; esac
case "$sequential_mib" in ''|*[!0-9]*|0) echo "invalid sequential MiB" >&2; exit 2 ;; esac
case "$#" in 0|1) echo "at least one mountpoint/label pair is required" >&2; exit 2 ;; esac
[ $(( $# % 2 )) -eq 0 ] || {
	echo "mountpoint and label arguments must be pairs" >&2
	exit 2
}

bench=${MFS4_BENCH_BIN:-./mfs4_fs_bench}
warm_runs=${MFS4_WARM_RUNS:-5}
workload=${MFS4_BENCH_WORKLOAD:-all}
case "$workload" in all|1m_write) ;; *) echo "MFS4_BENCH_WORKLOAD must be all or 1m_write" >&2; exit 2 ;; esac
case "$warm_runs" in ''|*[!0-9]*|0) echo "MFS4_WARM_RUNS must be positive" >&2; exit 2 ;; esac
[ -x "$bench" ] || { echo "benchmark executable not found: $bench" >&2; exit 1; }

tmp="$output.tmp.$$"
trap 'rm -f "$tmp"' EXIT HUP INT TERM

if [ ! -s "$output" ]; then
	echo "filesystem,cache_state,run,workload,operations,bytes,elapsed_us,ops_per_sec,mib_per_sec" > "$output"
fi

while [ "$#" -gt 0 ]; do
	mountpoint=$1
	label=$2
	shift 2
	[ -d "$mountpoint" ] || { echo "not a directory: $mountpoint" >&2; exit 1; }
	case "$label" in ''|*,*|*'
'*) echo "invalid filesystem label: $label" >&2; exit 2 ;; esac

	run=1
	"$bench" "$mountpoint" "$label" "$iterations" "$sequential_mib" initial "$run" "$workload" > "$tmp"
	sed -n '2,$p' "$tmp" >> "$output"

	run=2
	while [ "$run" -le "$((warm_runs + 1))" ]; do
		"$bench" "$mountpoint" "$label" "$iterations" "$sequential_mib" warm "$run" "$workload" > "$tmp"
		sed -n '2,$p' "$tmp" >> "$output"
		run=$((run + 1))
	done
done

echo "MFS4 benchmark rows appended to $output"
