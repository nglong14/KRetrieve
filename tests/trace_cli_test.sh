#!/usr/bin/env bash
# End-to-end tracing test: --trace-every sampling, injected delay, hedging, loadgen
# send_delay_us column, and scripts/trace_report.py joining logs without query text.
# Usage: trace_cli_test.sh <kretrieve-binary> <scratch-parent-dir>
set -euo pipefail

bin=$1
root=$(mktemp -d "$2/trace-cli.XXXXXX")
repo=$(cd "$(dirname "$0")/.." && pwd)
pids=()
cleanup() {
  for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
  wait 2>/dev/null || true
  rm -rf -- "$root"
}
trap cleanup EXIT
fail() {
  echo "FAIL: $*" >&2
  exit 1
}

expect_usage() {
  local rc=0
  "$bin" "$@" >/dev/null 2>&1 || rc=$?
  [[ $rc == 2 ]] || fail "expected usage error from: $* (got $rc)"
}

expect_usage shard --stats x --partition y --port 0 --trace-every -1
expect_usage shard --stats x --partition y --port 0 --trace-every abc
expect_usage coordinator --shards a:1 --port 0 --trace-every -1
expect_usage coordinator --shards a:1 --port 0 --trace-every abc

start() {
  local name=$1 err=$2
  shift 2
  "$bin" "$@" --port 0 >"$root/$name.out" 2>"$err" &
  pids+=($!)
  for _ in $(seq 50); do
    grep -q '^listening on ' "$root/$name.out" && break
    sleep 0.1
  done
  port=$(sed -n 's/^listening on .*:\([0-9][0-9]*\)$/\1/p' "$root/$name.out")
  [[ -n $port ]] || fail "$name did not report a port"
}

printf '10\tcat cat dog\n20\tdog bird\n30\tcat bird bird\n' >"$root/corpus.tsv"
"$bin" prepare --input "$root/corpus.tsv" --output "$root/prepared" --shards 3 >/dev/null
printf 'cat dog secretquery\n' >"$root/queries.txt"

# Run 1: trace-every 1 with an injected delay on shard 1 + loadgen CSV.
mkdir -p "$root/run1"
ports=()
for s in 0 1 2; do
  extra=()
  if [[ $s == 1 ]]; then extra=(--latency-ms 40); fi
  start "shard$s" "$root/run1/shard$s.log" shard \
    --stats "$root/prepared/global_stats.bin" \
    --partition "$root/prepared/shard-$s.tsv" \
    --trace-every 1 "${extra[@]}"
  ports+=("$port")
done
start coord "$root/run1/coordinator.log" coordinator --workers 2 --trace-every 1 \
  --shards "127.0.0.1:${ports[0]},127.0.0.1:${ports[1]},127.0.0.1:${ports[2]}"
coord_port=$port

"$bin" loadgen --port "$coord_port" --qps 2 --duration 1 --queries "$root/queries.txt" \
  --connections 2 --budget-us 500000 --out "$root/run1.csv" >/dev/null 2>&1

head -n 1 "$root/run1.csv" | grep -qx 'seq,due_us,latency_us,status,missing,hits,send_delay_us' ||
  fail "missing send_delay_us header: $(head -n 1 "$root/run1.csv")"
! grep -rq 'secretquery' "$root/run1" || fail "query text leaked into trace logs"
grep -q 'trace=coord req_id=1 client_id=1 ' "$root/run1/coordinator.log" ||
  fail "missing coord trace for client_id=1"
grep -q "trace=shard req_id=1 port=${ports[1]} " "$root/run1/shard1.log" ||
  fail "missing shard1 trace for req_id=1"

delay_us=$(sed -n 's/.*trace=shard req_id=1 port='"${ports[1]}"'.* delay_us=\([0-9][0-9]*\).*/\1/p' \
  "$root/run1/shard1.log" | head -n 1)
[[ -n $delay_us && $delay_us -ge 30000 ]] || fail "expected slow shard delay_us>=30000, got '$delay_us'"

report1=$(python3 "$repo/scripts/trace_report.py" --traces "$root/run1" --csv "$root/run1.csv" --top 2)
echo "$report1" | grep -q 'summary sampled=2 incomplete=0 missing_shard_logs=0' ||
  fail "unexpected report1 summary:"$'\n'"$report1"
echo "$report1" | grep -q 'critical_path: shard=1 ' ||
  fail "expected shard 1 on critical path:"$'\n'"$report1"
echo "$report1" | grep -q 'client(local): send_delay_us=' ||
  fail "expected client send_delay_us in report1:"$'\n'"$report1"
! echo "$report1" | grep -q 'secretquery' || fail "query text leaked into report"

# Run 2: trace-every 100 emits nothing for a single query (req_id=1).
mkdir -p "$root/run2"
start coord100 "$root/run2/coordinator.log" coordinator --workers 2 --trace-every 100 \
  --shards "127.0.0.1:${ports[0]},127.0.0.1:${ports[1]},127.0.0.1:${ports[2]}"
"$bin" query --port "$port" --k 10 --query "cat dog" >/dev/null
! grep -q 'trace=' "$root/run2/coordinator.log" || fail "trace-every 100 should not trace req_id=1"

# Run 3: hedged query with slow primary shard 1 and fast replica 1.
mkdir -p "$root/run3"
start rep1 "$root/run3/replica1.log" shard \
  --stats "$root/prepared/global_stats.bin" \
  --partition "$root/prepared/shard-1.tsv" --trace-every 1
rep1_port=$port
start coordh "$root/run3/coordinator.log" coordinator --workers 2 --hedge-ms 10 --trace-every 1 \
  --shards "127.0.0.1:${ports[0]},127.0.0.1:${ports[1]},127.0.0.1:${ports[2]}" \
  --replicas "127.0.0.1:${ports[0]},127.0.0.1:$rep1_port,127.0.0.1:${ports[2]}"
"$bin" query --port "$port" --k 10 --query "cat dog" --budget-us 500000 >/dev/null
report3=$(python3 "$repo/scripts/trace_report.py" --traces "$root/run3" "$root/run1/shard0.log" \
  "$root/run1/shard1.log" "$root/run1/shard2.log" --top 1)
echo "$report3" | grep -q 'hedged=1' || fail "expected hedged=1:"$'\n'"$report3"
echo "$report3" | grep -q 'mode=hedge winner=replica' || fail "expected hedge replica win:"$'\n'"$report3"

# bench.sh safety: reject unsafe label, bad QPS, and trace dir collisions without deleting.
expect_bench_fail() {
  local rc=0
  "$@" >/dev/null 2>&1 || rc=$?
  [[ $rc != 0 ]] || fail "expected bench.sh failure from: $*"
}
expect_bench_fail env BIN="$bin" QPS=10 TRACE_EVERY=1 bash "$repo/scripts/bench.sh" "../escape"
expect_bench_fail env BIN="$bin" QPS=10 TRACE_EVERY=1 bash "$repo/scripts/bench.sh" "a/b"
expect_bench_fail env BIN="$bin" QPS=10 TRACE_EVERY=1 bash "$repo/scripts/bench.sh" "-bad"
expect_bench_fail env BIN="$bin" QPS="abc" TRACE_EVERY=1 bash "$repo/scripts/bench.sh" "oklabel"
expect_bench_fail env BIN="$bin" QPS="0" TRACE_EVERY=1 bash "$repo/scripts/bench.sh" "oklabel"
expect_bench_fail env BIN="$bin" QPS="" TRACE_EVERY=1 bash "$repo/scripts/bench.sh" "oklabel"

# Collision check inside an isolated copy of scripts/bench.sh repo layout.
bench_tmp=$(mktemp -d "$root/bench-safe.XXXXXX")
mkdir -p "$bench_tmp/scripts" "$bench_tmp/bench/results/collide-10.traces"
cp "$repo/scripts/bench.sh" "$bench_tmp/scripts/bench.sh"
echo "keep-me" >"$bench_tmp/bench/results/collide-10.traces/sentinel.txt"
expect_bench_fail env BIN="$bin" QPS=10 TRACE_EVERY=1 bash "$bench_tmp/scripts/bench.sh" "collide"
[[ -f "$bench_tmp/bench/results/collide-10.traces/sentinel.txt" ]] ||
  fail "bench.sh deleted existing trace directory!"
[[ $(cat "$bench_tmp/bench/results/collide-10.traces/sentinel.txt") == "keep-me" ]] ||
  fail "bench.sh modified existing trace directory!"

echo "trace CLI OK"
