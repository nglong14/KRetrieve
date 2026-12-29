# Search and coordinator profiling

[LON-36](https://linear.app/longprojects/issue/LON-36) investigates why the coordinator
queue grows at 1,000 offered QPS. Each coordinator worker holds a request until the
[shard futures](../src/coordinator.cpp#L355-L382) return. That interval can include
CPU execution, socket waits in the fan-out pool and time waiting for the scheduler.

## What happened at 1,000 QPS

**Keep the current eight workers for the next comparison.** In the
[24-run sweep](worker-sweep.md), four workers delivered 420 good searches/s at the
median and eight delivered 408. Their ranges overlapped substantially. Sixteen workers
reduced the median coordinator queue p99 from 47.9 to 33.5 ms compared with eight,
but goodput fell to 259/s. The three shards' median RPC p99s rose from 28.5–31.2 ms
to 39.9–40.7 ms. Their queue p99s rose from 7.4–8.6 ms to 12.5–13.3 ms.

At 32 workers the coordinator could hold as many requests as the 48 synchronous
client connections (32 active plus 16 queued). Rejections fell to zero. The
[senders](../src/loadgen.cpp#L61-L78) fell behind schedule as they waited for replies.
The median send-delay p99 was 8.02 s, client p99 was 8.09 s, and only 1.43 complete
searches/s met 50 ms. The 200 ms server budget starts after the client-side wait.
Completing the untraced runs took 37.0–41.7 s including drain. Fifteen shard logs
were missing across the three traced runs at 32 workers. The report shows how many
replies could be matched for each shard.

The coordinator consumed roughly 1.1 logical CPUs at all four settings. Each shard
rose from about 2.0 to 3.1 CPUs. From eight to 16 workers, involuntary switches per
shard rose from roughly 21,000 to 32,000 per run. This is consistent with contention
and more concurrent shard work. The host was shared, the settings always ran in
ascending order, and runs varied substantially. Three repeats cannot establish a
winner among four, eight and 16 workers.

Measured on 2026-12-28 with GCC 13.3 (`-O2 -g -DNDEBUG`), base revision `4cc26ac`,
Linux 6.6.87.2 under WSL2, AMD Ryzen 5 5500U, 12 logical CPUs. All processes ran
on the same host over loopback with 12 workers per shard. The default 100,000-document
corpus and 2,000 queries had SHA-256 prefixes `36b92c8fce1e6845` and `f8e2a0b1b5e67d3f`.

## Where the workers waited

The 99 Hz user-space cycle profiles at eight workers put 47.76% of coordinator
cycles in `ask_shard` including callees, compared with 4.54% in `merge_top_k`.
On all three shards, `InvertedIndex::search` accounted for 97.94–98.03% including
callees. The score map's rehash function alone accounted for 7.21–7.61% of shard
cycles. These percentages describe CPU execution and exclude time asleep.

In a separate eight-worker run, 6,139 of 14,916 coordinator thread samples (41.2%)
were in `do_sys_poll`, consistent with [waiting for shard sockets](../src/coordinator.cpp#L302).
Another 6,760 (45.3%) were in `futex_wait_queue`. These include both request and
fan-out threads. Idle workers and workers waiting on futures can look alike.
Each shard had 65–66% of its samples in futex waits. The installed perf lacked
scheduler tracing support and the host restricted tracefs access, so we could
not directly measure runnable delay. Context-switch counts alone cannot quantify it.

## Isolated baseline and milestone 2 experiment

One warmed, single-threaded run per class on the unsharded index, top 10,
perf 6.8.1. Each row repeats the same query. This gives a baseline for comparing
implementations on this host. The distributed run uses a broader query mix and
smaller indexes.

| Query | Documents matching each term | Searches | Cycles/search | Cache misses/search |
| --- | ---: | ---: | ---: | ---: |
| Rare `t35363` | 1 | 1,000,000 | 854.06 | 0.124 |
| Common `t1` | 97,729 | 200 | 243,513,551 | 2,081,924 |
| Mixed `t35363 t1` | 1 and 97,729 | 200 | 249,554,938 | 2,073,909 |

The score map's `_M_rehash` accounted for 24.69% of self cycles in the common
profile and 24.54% in mixed. Including callees, its shares were 38.97% and
38.74%. Rare search spent 36.26% in tokenization including callees. Hardware
counts cover the entire loop, so these profiles cannot attribute cache misses
to a specific function.

**Hypothesis for milestone 2.** Reserve the score map once using the largest
posting list in the query before [accumulation](../src/index.cpp#L62). This should
avoid repeated bucket growth on common and mixed searches while keeping allocations
small for rare terms. Change only the reservation strategy. Compare checksums, cycles,
cache misses and rehash samples across three runs per class. Look for lower common
and mixed cycles with unchanged results and no repeatable rare-query slowdown.
Then check goodput at eight workers. Reservation leaves per-node allocation and
socket waits in place, so the end-to-end benefit remains uncertain.

## Reproduce the measurements

Run on a quiet Linux host from the repository root. Use a fresh label for each experiment.
Keep the same host, binary, corpus and query file across runs. Use the three partitions
and global statistics from the same preparation run. The sweep generates the default
dataset and prepares it if absent. Raw files stay under the ignored `bench/results/`.

```bash
cmake -S . -B build-perf -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=OFF
cmake --build build-perf -j
export BIN=build-perf/kretrieve SEARCH_BENCH=build-perf/search_bench
scripts/worker_sweep.sh baseline36
python3 scripts/worker_report.py baseline36 >bench/results/baseline36.md
scripts/search_perf.sh bench/results/isolated36
```

The [sweep](../scripts/worker_sweep.sh) runs three rounds of 4, 8, 16 and 32 workers.
Each setting starts a fresh cluster for 30 seconds untraced and another for 30 seconds
with every hundredth admitted request traced. Allow 12 minutes plus cluster startup.
Each run offers 30,000 requests with 48 client connections, three primary shards, no
hedges, a 16-entry coordinator queue and a 200 ms budget. The shard worker default
depends on the host. The fan-out pool has [three threads per coordinator worker](../src/main.cpp#L287).
Changing both pools together limits attribution to either pool alone.

The [report](worker-sweep.md) summarizes per-run results. The `.cpu` files contain
process CPU time and context-switch deltas across all server threads from Linux
`/proc`, measured around the load generator including startup and drain. Goodput uses
the scheduled 30 seconds. Queue and RPC percentiles describe the sampled requests
that entered the coordinator. Immediate rejections have no such trace. Shard calls
overlap, and independently computed p99 values can describe different requests.

For a quick pipeline check use `SWEEP_DURATION=1 SWEEP_REPEATS=1` on the sweep and
`--duration 1 --repeats 1` on the report. Short runs can have too few samples for a
meaningful tail percentile.

### Search in isolation

Use Linux perf with permission to count user-space cycles and cache misses. The
[wrapper](../scripts/search_perf.sh) runs each query class separately. It starts
perf disabled, then uses acknowledged enable and disable commands around the search
loop after building the unsharded index and warming up 100 times. The loop counts
returned hits and destroys results. It excludes per-query timers, checksum generation,
index construction and reporting. Two clock reads and the control boundary add a
small fixed cost. This mode complements the ordinary latency and checksum benchmark.

`summary.tsv` contains user-space event counts divided by the number of searches.
`RARE_ITERATIONS` defaults to 1,000,000 and `ITERATIONS` to 200 for common and mixed.
A separate `perf record` run estimates enough repetitions for about a second of
sampling per class. Inspect `*.report.txt` or use `perf report -i` on a `*.perf.data`
file. Cache event definitions are processor-specific. Compare runs on the same host.

### Server profiles

Keep these diagnostic runs separate from the throughput comparison. The CPU mode
attaches a separate user-space cycle sampler to each server and records DWARF call
graphs. The wait mode samples Linux thread wait channels about every 50 ms.

```bash
export QPS=1000 DURATION=30 TRACE_EVERY=0 BENCH_WORKERS=8 BENCH_CPU=1
export BUDGET_US=200000 HEDGE_MS=
BENCH_PERF=cpu scripts/bench.sh cpu36
for role in coordinator shard0 shard1 shard2; do
  perf report --stdio -i "bench/results/cpu36-1000.perf/$role.data"
done
BENCH_PERF=wait scripts/bench.sh wait36
cat bench/results/wait36-1000.perf/wait.csv
```

Wait samples cover every thread in each process, including idle workers. Channel
`0` can mean running, runnable or unavailable. A futex wait can reflect an idle
pool or a pending future. These samples cannot isolate scheduling delay. On hosts
that support and permit system-wide scheduler tracing, run
`BENCH_PERF=sched scripts/bench.sh sched36` separately. Inspect
`perf sched timehist -i bench/results/sched36-1000.perf/sched.data` using the
server PIDs in the adjacent `processes.csv`. Keep system-wide recordings private.
