#!/usr/bin/env bash
# Usage: scripts/worker_sweep.sh <label>
# SWEEP_DURATION and SWEEP_REPEATS shorten the experiment for smoke tests.
set -euo pipefail

label=${1:?usage: scripts/worker_sweep.sh <label>}
if [[ $# != 1 || ! $label =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]]; then
  echo "provide one label containing only letters, digits, dots, underscores or hyphens" >&2
  exit 2
fi
duration=${SWEEP_DURATION-30}
repeats=${SWEEP_REPEATS-3}
if [[ ! $duration =~ ^[1-9][0-9]*$ || ! $repeats =~ ^[1-9][0-9]*$ ]]; then
  echo "SWEEP_DURATION and SWEEP_REPEATS must be positive integers" >&2
  exit 2
fi

cd "$(dirname "$0")/.."
labels=()
for ((repeat = 1; repeat <= repeats; ++repeat)); do
  for workers in 4 8 16 32; do
    for mode in off on; do
      run_label="$label-w$workers-r$repeat-$mode"
      for suffix in csv cpu traces perf; do
        path="bench/results/$run_label-1000.$suffix"
        if [[ -e $path ]]; then
          echo "artifact already exists (use a fresh label): $path" >&2
          exit 1
        fi
      done
      labels+=("$run_label")
    done
  done
done

for run_label in "${labels[@]}"; do
  settings=${run_label#"$label-w"}
  workers=${settings%%-*}
  trace_every=0
  if [[ $run_label == *-on ]]; then trace_every=100; fi
  QPS=1000 DURATION=$duration BUDGET_US=200000 HEDGE_MS= \
    TRACE_EVERY=$trace_every BENCH_WORKERS=$workers BENCH_CPU=1 BENCH_PERF= \
    scripts/bench.sh "$run_label"
done
