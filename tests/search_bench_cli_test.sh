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
done

# Every term sharing one document frequency leaves rare/common indistinguishable.
printf '1\talpha beta gamma\n2\talpha beta gamma\n3\talpha beta gamma\n' >"$root/novar.tsv"
expect_fail 1 --input "$root/novar.tsv"

expect_fail 2
expect_fail 2 --input "$root/corpus.tsv" --iterations 0
expect_fail 2 --input "$root/corpus.tsv" --k 0
expect_fail 1 --input "$root/missing.tsv"

echo "search_bench CLI OK"
