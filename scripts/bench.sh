#!/usr/bin/env bash
# Run a QPS sweep against 3 shards + a coordinator and write one CSV per rate.
# Usage: scripts/bench.sh <label> [extra shard flags, e.g. --latency-ms 20-100 --latency-prob 0.1]
# Env: BIN (default build/kretrieve), QPS ("100 250 500 1000 2000 4000"), DURATION (s, 10),
#      BUDGET_US (200000), HEDGE_MS (unset; set it to add one replica per shard, with the
#      same shard flags, and hedge to it after that many ms), TRACE_EVERY (0; when > 0,
#      passes --trace-every to all servers and saves stderr logs under
#      bench/results/<label>-<qps>.traces/). Starts a fresh cluster per QPS rate for both
#      TRACE_EVERY=0 and TRACE_EVERY>0 so runs stay comparable and IDs never mix.
#      BENCH_WORKERS (coordinator workers, 8), BENCH_CPU (0; set to 1 for per-process CPU
#      and context switches in <label>-<qps>.cpu), BENCH_PERF (empty; cpu, sched or wait).
set -euo pipefail

label=${1:?usage: scripts/bench.sh <label> [shard flags...]}
shift
cd "$(dirname "$0")/.."
bin=${BIN:-build/kretrieve}
qps_list=${QPS-100 250 500 1000 2000 4000}
duration=${DURATION-10}
budget_us=${BUDGET_US-200000}
trace_every=${TRACE_EVERY-0}
workers=${BENCH_WORKERS-8}
measure_cpu=${BENCH_CPU-0}
profile=${BENCH_PERF-}
data=bench/data
results=bench/results

# Validate inputs before any filesystem writes or directory creation.
[[ $label =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]] || {
  echo "invalid label (use [A-Za-z0-9][A-Za-z0-9._-]*): $label" >&2
  exit 2
}
[[ $trace_every =~ ^[0-9]+$ ]] || { echo "TRACE_EVERY must be a non-negative integer" >&2; exit 2; }
[[ $workers =~ ^[1-9][0-9]*$ ]] || { echo "BENCH_WORKERS must be a positive integer" >&2; exit 2; }
[[ $measure_cpu == 0 || $measure_cpu == 1 ]] || { echo "BENCH_CPU must be 0 or 1" >&2; exit 2; }
case $profile in
  ''|cpu|sched|wait) ;;
  *) echo "BENCH_PERF must be empty, cpu, sched or wait" >&2; exit 2 ;;
esac
if [[ $profile == cpu || $profile == sched ]] && ! command -v perf >/dev/null; then
  echo "BENCH_PERF requires Linux perf" >&2
  exit 1
fi
[[ -n ${qps_list// /} ]] || { echo "QPS must not be empty" >&2; exit 2; }
for qps in $qps_list; do
  [[ $qps =~ ^[1-9][0-9]*$ ]] || { echo "invalid QPS (want positive integer): $qps" >&2; exit 2; }
done
[[ -x $bin ]] || { echo "build $bin first" >&2; exit 1; }

for qps in $qps_list; do
  base="$results/$label-$qps"
  if [[ $trace_every != 0 && -e $base.traces ]]; then
    echo "trace directory already exists (use a fresh label): $base.traces" >&2
    exit 1
  fi
  for path in "$base.cpu" "$base.perf"; do
    if [[ -e $path ]]; then
      echo "artifact already exists (use a fresh label): $path" >&2
      exit 1
    fi
  done
  if [[ ( $measure_cpu == 1 || -n $profile ) && -e $base.csv ]]; then
    echo "artifact already exists (use a fresh label): $base.csv" >&2
    exit 1
  fi
done

mkdir -p "$results"

[[ -f $data/corpus.tsv ]] || python3 scripts/gen_corpus.py --out "$data"
[[ -d $data/prepared ]] || "$bin" prepare --input "$data/corpus.tsv" --output "$data/prepared" --shards 3

run=$(mktemp -d)
qps_run=
pids=()
processes=()
stop_cluster() {
  for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
  wait 2>/dev/null || true
  pids=()
  processes=()
}
cleanup() {
  stop_cluster
  rm -rf -- "$run"
}
trap cleanup EXIT

trace_dir=
trace_flags=()
if [[ $trace_every != 0 ]]; then
  trace_flags=(--trace-every "$trace_every")
fi

# start <name> <role> [args...]: run in background; sets $port once listening.
start() {
  local name=$1
  local out="$qps_run/$name.out"
  shift
  if [[ -n $trace_dir ]]; then
    "$bin" "$@" --port 0 >"$out" 2>"$trace_dir/$name.log" &
  else
    "$bin" "$@" --port 0 >"$out" &
  fi
  pids+=("$!")
  processes+=(--process "$name:$!")
  for _ in $(seq 600); do # index builds take a few seconds
    grep -q '^listening on ' "$out" && break
    kill -0 "${pids[-1]}" 2>/dev/null || { echo "$name exited" >&2; exit 1; }
    sleep 0.1
  done
  port=$(sed -n 's/^listening on .*:\([0-9][0-9]*\)$/\1/p' "$out")
  [[ -n $port ]] || { echo "$name did not start" >&2; exit 1; }
}

# start_shards <name> [shard flags...]: start shards 0-2; sets $addrs to "host:port,...".
start_shards() {
  local name=$1 list=()
  shift
  for s in 0 1 2; do
    start "$name$s" shard --stats "$data/prepared/global_stats.bin" \
      --partition "$data/prepared/shard-$s.tsv" "${trace_flags[@]}" "$@"
    list+=("127.0.0.1:$port")
  done
  addrs=$(IFS=,; echo "${list[*]}")
}

start_cluster() {
  start_shards shard "$@"
  local coord_flags=(--shards "$addrs" "${trace_flags[@]}")
  if [[ -n ${HEDGE_MS:-} ]]; then
    start_shards replica "$@"
    coord_flags+=(--replicas "$addrs" --hedge-ms "$HEDGE_MS")
  fi
  # Small worker pool and queue so the top rates show Overloaded rather than unbounded waits.
  start coordinator coordinator --workers "$workers" --max-queue 16 "${coord_flags[@]}"
}

for qps in $qps_list; do
  # Fresh temp dir per QPS avoids stale readiness files from earlier iterations.
  qps_run=$(mktemp -d "$run/qps.XXXXXX")
  if [[ $trace_every != 0 ]]; then
    trace_dir="$results/$label-$qps.traces"
    mkdir -- "$trace_dir"
  fi
  start_cluster "$@"
  printf '%s qps=%s: ' "$label" "$qps"
  runner=()
  if [[ $measure_cpu == 1 || -n $profile ]]; then
    runner=(python3 scripts/measure_cluster.py "${processes[@]}")
    if [[ $measure_cpu == 1 ]]; then
      runner+=(--cpu "$results/$label-$qps.cpu" --fanout-threads "$((3 * workers))")
    fi
    if [[ -n $profile ]]; then
      runner+=(--profile "$profile" --profile-dir "$results/$label-$qps.perf")
    fi
    runner+=(--)
  fi
  "${runner[@]}" "$bin" loadgen --port "$port" --qps "$qps" --duration "$duration" \
    --queries "$data/queries.txt" --budget-us "$budget_us" --connections 48 \
    --out "$results/$label-$qps.csv" 2>&1 | sed 's/^loadgen: //'
  stop_cluster
done
