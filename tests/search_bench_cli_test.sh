#!/usr/bin/env bash
# Regression check for the in-process search benchmark.
# Verifies: deterministic query selection, per-class throughput/percentile output,
# and that the hit-ID checksums are identical across two runs.
# Usage: search_bench_cli_test.sh <search_bench-binary> <scratch-parent-dir>
set -euo pipefail

bin=$1
root=$(mktemp -d "$2/search-bench.XXXXXX")
cleanup() {
  rm -rf -- "$root"
}
trap cleanup EXIT
fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# expect_fail <exit-code> [args...]: fails cleanly with a "search_bench:" message.
expect_fail() {
  local code=$1 rc=0
  shift
  "$bin" "$@" >/dev/null 2>"$root/err" || rc=$?
  [[ $rc == "$code" ]] && grep -q "^search_bench:" "$root/err" || fail "expected exit $code: $* (got $rc)"
}

# checksum <file> <class>: extract the 16-hex checksum from a class= line.
checksum() {
  sed -n "s/^class=$2 .*checksum=\([0-9a-f]\{16\}\)$/\1/p" "$1"
}

printf '1\tapple banana banana banana banana\n2\tbanana cherry cherry cherry cherry\n3\tbanana cherry cherry cherry cherry\n4\tbanana cherry cherry cherry cherry\n5\tbanana cherry cherry cherry cherry\n' \
  >"$root/corpus.tsv"

# Deterministic term selection: apple is the rarest term, banana the most common.
"$bin" --input "$root/corpus.tsv" --iterations 200 >"$root/run1"
"$bin" --input "$root/corpus.tsv" --iterations 200 >"$root/run2"

grep -q '^rare_term=apple rare_df=1$' "$root/run1" || fail "rare term selection differs"
grep -q '^common_term=banana common_df=5$' "$root/run1" || fail "common term selection differs"

for class in rare common mixed; do
  c1=$(checksum "$root/run1" "$class")
  c2=$(checksum "$root/run2" "$class")
  [[ -n $c1 && -n $c2 ]] || fail "missing checksum for class $class"
  [[ $c1 == "$c2" ]] || fail "checksum mismatch for class $class ($c1 vs $c2)"
  grep -q "^class=$class .*qps=[0-9]" "$root/run1" || fail "missing qps for class $class"
  grep -q "^class=$class .*p50_us=[0-9]" "$root/run1" || fail "missing p50 for class $class"
  grep -q "^class=$class .*p99_us=[0-9]" "$root/run1" || fail "missing p99 for class $class"

  "$bin" --input "$root/corpus.tsv" --iterations 200 --class "$class" >"$root/selected"
  [[ $(grep -c '^class=' "$root/selected") == 1 ]] || fail "expected one selected class"
  [[ $(checksum "$root/selected" "$class") == "$c1" ]] || fail "selected checksum differs"
done

# Exercise the same control handshake as perf without requiring perf privileges.
mkdir "$root/perf"
mkfifo "$root/perf/ctl" "$root/perf/ack"
exec {ctl_fd}<>"$root/perf/ctl"
exec {ack_fd}<>"$root/perf/ack"
(
  for expected in enable disable; do
    read -r -t 5 -u "$ctl_fd" command || fail "missing perf $expected command"
    [[ $command == "$expected" ]] || fail "expected perf $expected, got $command"
    printf 'ack\n\0' >&"$ack_fd"
  done
) &
controller=$!
"$bin" --input "$root/corpus.tsv" --class common --iterations 200 --perf-control "$root/perf" \
  >"$root/profile"
wait "$controller"
grep -Eq '^class=common iterations=200 elapsed_us=[0-9]+ total_hits=1000$' "$root/profile" ||
  fail "incorrect profile totals"

# Test stat parsing and automatic sampling lengths on CI machines without perf.
cat >"$root/fake-perf" <<'EOF'
#!/usr/bin/env bash
set -eu
mode=$1
shift
case "$mode" in
  --version) echo "mock perf"; exit ;;
  report) echo "mock report"; exit ;;
esac
while [[ $1 != -- ]]; do
  if [[ $1 == -o ]]; then output=$2; fi
  shift
done
shift
while (( $# )); do
  case "$1" in
    --class) query_class=$2 ;;
    --iterations) queries=$2 ;;
  esac
  shift
done
if [[ $mode == stat ]]; then
  printf '1200;;cycles:u;1;100.00;;\n60;;cache-misses:u;1;100.00;;\n' >"$output"
else
  # The measured time below is 1000 us/query, so recording needs 1001 queries.
  [[ $mode == record && $queries == 1001 ]] || exit 1
fi
echo "class=$query_class iterations=$queries elapsed_us=$((queries * 1000)) total_hits=1"
EOF
chmod +x "$root/fake-perf"
PERF="$root/fake-perf" SEARCH_BENCH="$bin" ITERATIONS=3 RARE_ITERATIONS=6 RECORD_ITERATIONS= \
  bash "$(dirname "$0")/../scripts/search_perf.sh" "$root/output" "$root/corpus.tsv" >"$root/summary"
grep -qx $'rare\t6\t200.000000\t10.000000' "$root/summary" || fail "bad rare counters"
grep -qx $'common\t3\t400.000000\t20.000000' "$root/summary" || fail "bad common counters"
grep -qx 'mock report' "$root/output/mixed.report.txt" || fail "missing mixed report"

# Every term sharing one document frequency leaves rare/common indistinguishable.
printf '1\talpha beta gamma\n2\talpha beta gamma\n3\talpha beta gamma\n' >"$root/novar.tsv"
expect_fail 1 --input "$root/novar.tsv"

expect_fail 2
expect_fail 2 --input "$root/corpus.tsv" --iterations 0
expect_fail 2 --input "$root/corpus.tsv" --k 0
expect_fail 2 --input "$root/corpus.tsv" --class invalid
expect_fail 2 --input "$root/corpus.tsv" --perf-control "$root/perf"
expect_fail 1 --input "$root/corpus.tsv" --class common --perf-control "$root/missing"
expect_fail 1 --input "$root/missing.tsv"

echo "search_bench CLI OK"
