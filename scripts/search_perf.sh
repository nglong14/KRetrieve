#!/usr/bin/env bash
# Usage: scripts/search_perf.sh <new-output-dir> [corpus.tsv]
# Env: SEARCH_BENCH (default build-rel/search_bench), ITERATIONS (200),
#      RARE_ITERATIONS (1000000),
#      RECORD_ITERATIONS (default estimated to sample about one second per class),
#      K (10), PERF (perf).
set -euo pipefail
export LC_ALL=C

repo=$(cd "$(dirname "$0")/.." && pwd)
if (( $# < 1 || $# > 2 )); then
  echo "usage: scripts/search_perf.sh <new-output-dir> [corpus.tsv]" >&2
  exit 2
fi
output=$1
corpus=${2:-$repo/bench/data/corpus.tsv}
bench=${SEARCH_BENCH:-$repo/build-rel/search_bench}
perf_bin=${PERF:-perf}
iterations=${ITERATIONS:-200}
rare_iterations=${RARE_ITERATIONS:-1000000}
record_iterations=${RECORD_ITERATIONS:-}
k=${K:-10}

[[ -x $bench ]] || { echo "build an optimized search_bench with debug symbols: $bench" >&2; exit 1; }
[[ -r $corpus ]] || { echo "cannot read corpus: $corpus" >&2; exit 1; }
command -v -- "$perf_bin" >/dev/null || { echo "cannot find perf: $perf_bin" >&2; exit 1; }
[[ $iterations =~ ^[1-9][0-9]*$ && $rare_iterations =~ ^[1-9][0-9]*$ && $k =~ ^[1-9][0-9]*$ &&
   ( -z $record_iterations || $record_iterations =~ ^[1-9][0-9]*$ ) ]] ||
  { echo "ITERATIONS, RARE_ITERATIONS, RECORD_ITERATIONS and K must be positive integers" >&2; exit 2; }

mkdir -- "$output"
fifo_dir=$(mktemp -d)
trap 'rm -f -- "$fifo_dir/ctl" "$fifo_dir/ack"; rmdir -- "$fifo_dir"' EXIT
mkfifo -- "$fifo_dir/ctl" "$fifo_dir/ack"
exec {ctl_fd}<>"$fifo_dir/ctl"
exec {ack_fd}<>"$fifo_dir/ack"
control=(--delay=-1 "--control=fd:$ctl_fd,$ack_fd")

{
  uname -a
  "$perf_bin" --version
  printf 'search_bench=%s\niterations=%s\nrare_iterations=%s\nrecord_iterations=%s\nk=%s\n' \
    "$bench" "$iterations" "$rare_iterations" "${record_iterations:-auto}" "$k"
  sha256sum -- "$corpus" "$bench"
} >"$output/run.txt"

printf 'class\tqueries\tcycles_per_query\tcache_misses_per_query\n' >"$output/summary.tsv"
for class in rare common mixed; do
  queries=$iterations
  if [[ $class == rare ]]; then
    queries=$rare_iterations
  fi
  workload=("$bench" --input "$corpus" --k "$k" --class "$class" --perf-control "$fifo_dir")
  # :u keeps the baseline focused on userspace search and works on hosts that
  # restrict access to kernel performance events.
  "$perf_bin" stat "${control[@]}" --no-big-num -x ';' -e cycles:u,cache-misses:u \
    -o "$output/$class.stat" -- "${workload[@]}" --iterations "$queries" >"$output/$class.stat.txt"
  if ! grep -q "^class=$class iterations=$queries " "$output/$class.stat.txt"; then
    echo "search benchmark did not finish the $class measurement; see $output/$class.stat.txt" >&2
    exit 1
  fi

  # Perf may emit a PMU-qualified event on heterogeneous CPUs. Sum counts over
  # those PMUs and reject unsupported or missing counters.
  if ! awk -F ';' -v class="$class" -v queries="$queries" '
    $1 ~ /^[0-9]+([.][0-9]+)?$/ {
      if ($3 ~ /(^|\/)cycles(:u|\/u)?$/) { cycles += $1; got_cycles = 1 }
      if ($3 ~ /(^|\/)cache-misses(:u|\/u)?$/) { misses += $1; got_misses = 1 }
    }
    END {
      if (!got_cycles || !got_misses) exit 1
      printf "%s\t%s\t%.6f\t%.6f\n", class, queries, cycles / queries, misses / queries
    }' <"$output/$class.stat" >>"$output/summary.tsv"; then
    echo "perf did not count cycles and cache misses for $class; see $output/$class.stat" >&2
    exit 1
  fi
done

for class in rare common mixed; do
  samples=$record_iterations
  if [[ -z $samples ]]; then
    # Rare queries can finish too quickly for useful sampling with the stat
    # iteration count. Estimate a separate loop length from its measured time.
    samples=$(awk '
      /^class=/ {
        split($2, count, "=")
        split($3, elapsed, "=")
        us = elapsed[2] > 100 ? elapsed[2] : 100
        queries = int(count[2] * 1000000 / us) + 1
        printf "%.0f\n", (queries > 10000000 ? 10000000 : queries)
      }' <"$output/$class.stat.txt")
  fi
  "$perf_bin" record "${control[@]}" -e cycles:u -g --call-graph dwarf \
    -o "$output/$class.perf.data" -- "$bench" --input "$corpus" --k "$k" --class "$class" \
    --perf-control "$fifo_dir" --iterations "$samples" >"$output/$class.record.txt"
  "$perf_bin" report --stdio -i "$output/$class.perf.data" >"$output/$class.report.txt"
done

cat -- "$output/summary.tsv"
