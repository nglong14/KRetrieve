#!/usr/bin/env bash
# Exercise a matched pair without touching a developer's benchmark data or requiring perf.
set -euo pipefail
export BIN=$1
root=$(mktemp -d "$2/worker-cli.XXXXXX")
trap 'rm -rf -- "$root"' EXIT
repo=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
mkdir scripts
cp "$repo"/scripts/{bench.sh,worker_sweep.sh,measure_cluster.py,worker_report.py,trace_report.py,plot.py} scripts/
mkdir -p bench/data
printf '1\talpha\n2\talpha beta\n3\tbeta\n' >bench/data/corpus.tsv
printf 'alpha\nbeta\n' >bench/data/queries.txt
export QPS=1000 DURATION=1 BENCH_WORKERS=4 BENCH_CPU=1 HEDGE_MS= BENCH_PERF=
TRACE_EVERY=0 scripts/bench.sh test-w4-r1-off
TRACE_EVERY=100 scripts/bench.sh test-w4-r1-on
python3 scripts/worker_report.py test --workers 4 --duration 1 --repeats 1 >report
grep -q '^| 4 | 12 |' report
grep -q '^| 4 | coordinator |' report
grep -q '^| 4 | shard2 |' report
test ! -e bench/results/test-w4-r1-off-1000.traces
test -s bench/results/test-w4-r1-on-1000.traces/coordinator.log

# A reused sweep label must fail before launching another cluster.
if scripts/worker_sweep.sh test >out 2>&1; then
  echo "sweep overwrote an existing run" >&2
  exit 1
fi
grep -q 'artifact already exists' out
