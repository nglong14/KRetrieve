# KRetrieve

[![CI](https://github.com/nglong14/KRetrieve/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/nglong14/KRetrieve/actions/workflows/ci.yml)

A C++20 BM25 search engine with document shards, a TCP coordinator, deadlines, and bounded queues.

**Core idea:** every shard uses statistics from the *whole corpus*, so its scores are comparable. The coordinator requests each shard's top K and merges them. A complete reply matches the ranking of one unsharded index; a missed shard is reported as an incomplete reply.

![Demo: kill -9 a shard, partial result, then replica failover](bench/demo.gif)

Run it yourself with `./run_demo.sh`.

## Try it

1. Build and test (C++20, CMake, POSIX; the first test build downloads GoogleTest):

   ```bash
   cmake -S . -B build -DBUILD_TESTING=ON
   cmake --build build -j
   ctest --test-dir build --output-on-failure
   ```

2. Prepare three documents, then start one shard:

   ```bash
   printf '10\tcat cat dog\n20\tdog bird\n30\tcat bird bird\n' > corpus.tsv
   ./build/kretrieve prepare --input corpus.tsv --output prepared --shards 1
   ./build/kretrieve shard --stats prepared/global_stats.bin \
     --partition prepared/shard-0.tsv --port 9000
   ```

3. In another terminal, query it:

   ```bash
   ./build/kretrieve query --port 9000 --k 10 --query "cat dog"
   ```

   Expected document order: **10, 20, 30**. `--port 0` selects and prints a free port.

## How retrieval works

1. `prepare` assigns each document to `document_id % shard_count` and writes `shard-N.tsv` plus `global_stats.bin`. The output directory must not already exist. Preparation holds the corpus in memory; a failed run may leave partial files.
2. Each shard builds an immutable inverted index from its partition. **All shards must load the statistics file from that same preparation run.** The artifacts do not carry a corpus identity check.
3. Search uses BM25 (`k1 = 1.2`, `b = 0.75`) with global document count, document frequency, and average length. Queries match any term; repeated terms count once. Scores sort descending, with document ID ascending on ties.
4. The coordinator sends a query to every shard, then merges their top K. If a shard fails or misses the deadline, its hits are omitted and its position in `--shards` appears in the incomplete result. Optional static replicas recover failed primaries within the same deadline, and with `--hedge-ms` they also cover slow primaries.

Input is one `unsigned_document_id<TAB>text` per line, with unique IDs. Tokenization lowercases ASCII, splits on non-alphanumeric characters, removes built-in English stopwords, and does not stem. Empty text is allowed; an empty corpus is not.

## In-process search benchmark

`search_bench` builds one unsharded BM25 index in process, warms up, then replays a
fixed rare, common and mixed query. Construction and search are timed separately; the
returned hit IDs are folded into a deterministic FNV-1a checksum outside the timed
search loop, so consuming results never pollutes the latency figures. Per class it
prints throughput (queries/s), p50/p99 search latency in microseconds, and the checksum.

The rare query uses the term with the smallest document frequency, the common query
the term with the largest, and the mixed query combines both; a corpus whose terms all
share one document frequency is rejected. Selection is deterministic, so two runs on
the same corpus print identical checksums:

```bash
./build/search_bench --input bench/data/corpus.tsv --iterations 10000
```

For search-only hardware counters, call graphs and the 4–32 worker comparison at
1,000 offered QPS, see [Search and coordinator profiling](bench/profiling.md).
The [worker sweep results](bench/worker-sweep.md) separate untraced performance
from sampled queue, RPC and search latencies.

## Run three shards

Use the example `corpus.tsv` above. Start the shards in the background, then run the coordinator:

```bash
./build/kretrieve prepare --input corpus.tsv --output prepared-3 --shards 3
for s in 0 1 2; do
  ./build/kretrieve shard --stats prepared-3/global_stats.bin \
    --partition prepared-3/shard-$s.tsv --port $((9001 + s)) &
done
./build/kretrieve coordinator --port 8000 \
  --shards 127.0.0.1:9001,127.0.0.1:9002,127.0.0.1:9003
```

In another terminal, run `./build/kretrieve query --port 8000 --k 10 --query "cat dog"`.

For crash failover, start one additional shard process per partition with the same `global_stats.bin`, then pass its addresses in matching order with `--replicas host:port,...`. Each primary/replica pair is one logical shard. If a primary connection fails or returns a malformed or non-`Ok` reply, the coordinator tries its replica once with the same request ID and remaining budget. It logs `failover shard=<index> result=<success|failure> failover_ms=<elapsed>` on stderr. If both fail, the logical index appears once in `missing_shards`. Replication is static and covers crash-stop failures; it does not provide automatic discovery, consensus, or protection from mismatched corpus files.

To cut tail latency, add `--hedge-ms <N>` (requires `--replicas`). If a primary has not replied after N ms, the coordinator sends the same request to the replica and uses the first `Ok` reply. It then closes the other connection. Each logical shard gets at most one extra request per query. Every hedge costs one extra search on a replica, and the delay is fixed rather than adaptive. Pick N near the shard's normal p95, and expect hedging to add load when shards are already saturated.

`scripts/chaos.sh` runs three shards with replicas under load, repeatedly `kill -9`s a random shard process and restarts it on the same port, and fails if the coordinator or load generator dies or a sanitizer reports. Set `BIN` to a TSan/ASan build to hunt races (`DURATION`, `QPS`, `INTERVAL`, `DOWN`, `SEED` also apply).

The coordinator's `--budget-us` defaults to 1 second when the client sends 0; the benchmark uses 200 ms. A missing shard still produces an `Ok` reply with a missing-shard list, which the query CLI prints on stderr. Requests that exhaust their budget while queued, or arrive when the worker pool and queue are full, return `Overloaded`.

The Linux server uses epoll for socket I/O and a fixed worker pool for search. Defaults are 64 maximum connections and 16 queued requests. Shards have no authentication or encryption: use loopback or a trusted network. The wire format is defined in [src/protocol.hpp](src/protocol.hpp).

## Benchmarks

The sweep uses a seeded synthetic corpus (100,000 documents), three shards, an 8-worker coordinator with a 16-request queue, and 10 seconds per offered rate. The `slow` run adds 20–100 ms to 10% of searches **on each shard**. The `hedged` run uses the same delays, adds one replica per shard with the same delay settings, and sets `--hedge-ms 10`. All processes run on one machine.

| Run | Offered QPS | p95 of `Ok` replies | p99 of `Ok` replies | Overloaded |
|---|---:|---:|---:|---:|
| Baseline | 250 | 8.07 ms | 8.98 ms | 0% |
| Baseline | 500 | 14.67 ms | 19.38 ms | 0% |
| Baseline | 1,000 | 54.42 ms | 59.82 ms | 40.58% |
| Slow | 100 | 92.22 ms | 103.21 ms | 0% |
| Slow | 250 | 89.15 ms | 103.27 ms | 0% |
| Slow | 500 | 129.12 ms | 151.83 ms | 25.5% |
| Hedged | 100 | 18.61 ms | 53.86 ms | 0% |
| Hedged | 250 | 17.70 ms | 65.20 ms | 0% |
| Hedged | 500 | 84.09 ms | 106.63 ms | 18.84% |

**Read p99 with the overload rate.** The load generator schedules requests at the offered QPS and measures latency from each scheduled time, including client-side wait. Percentiles include only `Ok` replies; overload percentages include *all* requests. At 1,000 offered QPS, baseline serves 5,942 of 10,000 requests. By 4,000 offered QPS, it serves 5,585 and rejects 86.04%: successful throughput has levelled off while rejection grows. The overload point varies between runs on this machine: repeated 1,000 QPS runs of the same build rejected 29–41%.

**Slow shards drive the tail.** A complete query waits for its slowest shard. The injected delay raises p99 even at 100 QPS and causes overload at 500 QPS. These runs show latency and load shedding; they do not measure search relevance or shard-failure recovery.

**Hedging trims the tail.** At 100–250 QPS, hedging cuts p95 from about 90 ms to 18 ms and p99 from 103 ms to 54–65 ms. p99 does not return to baseline: both copies of a shard are slow 1% of the time, so about 3% of queries still hit a slow pair. Past saturation, hedged requests compete with normal ones, so the gain shrinks. Treat the numbers as comparisons for this machine, not production capacity.

**Chaos run.** `DURATION=600 INTERVAL=5 scripts/chaos.sh` ran 10 minutes at 200 QPS with a replica per shard. It `kill -9`'d a random shard process 79 times, restarting each after 1 s. All 120,000 requests returned `Ok` and complete (no incomplete, overloaded or errored replies); p50 4.43 ms, p95 7.41 ms, p99 10.36 ms, max 211.57 ms. The coordinator logged 23,158 failovers, and no process crashed. This ran on a normal build; the TSan build was only run for 15 s, so a long sanitizer run is still open.

![Latency and failure rate against offered load](bench/latency.png)

Run the sweep and rebuild the chart:

```bash
scripts/bench.sh baseline
scripts/bench.sh slow --latency-ms 20-100 --latency-prob 0.1
HEDGE_MS=10 scripts/bench.sh hedged --latency-ms 20-100 --latency-prob 0.1
python3 -m venv .venv
.venv/bin/pip install -r scripts/requirements.txt
.venv/bin/python scripts/plot.py
```

Results: [bench/summary.csv](bench/summary.csv) and one row per request in `bench/results/` (`seq,due_us,latency_us,status,missing,hits,send_delay_us`, where `send_delay_us` is measured immediately before `send_all` after connecting and encoding, minus scheduled `due_us`, or `-1` if the request was never sent).

### Request tracing

Pass `--trace-every N` to `shard` and `coordinator` (`0` off, default; `1` every request; `N` every admitted internal `req_id` where `req_id % N == 0`). Tracing uses local monotonic microsecond offsets only, adds no wire protocol fields or dependencies, and never logs query text. When `--trace-every 0`, no extra timestamps are taken; when enabled on the coordinator, one `steady_clock::now()` timestamp is taken at handler entry before decode so `queue_us` covers receive-to-handler-entry wait, and `total_us` spans from receipt through response encoding (including `queue_us`). Sampled records are emitted as thread-safe single-line `key=value` entries on stderr (`trace=coord`, `trace=coord_shard`, `trace=shard`).

Set `TRACE_EVERY=100` when running `scripts/bench.sh` to enable tracing on all servers and save stderr logs in `bench/results/<label>-<qps>.traces/` (gitignored). `scripts/bench.sh` validates `label` and `QPS` before writing, refuses existing `.traces/` directories rather than deleting them, and starts a fresh cluster per QPS rate for both `TRACE_EVERY=0` and `TRACE_EVERY>0` so runs stay comparable and internal `req_id` / `client_id = seq + 1` stay unique per run. Join a run's trace logs and CSV with the stdlib report script:

```bash
BIN=build-rel/kretrieve QPS="250 1000" DURATION=30 TRACE_EVERY=100 scripts/bench.sh traced-1
python3 scripts/trace_report.py --traces bench/results/traced-1-1000.traces \
  --csv bench/results/traced-1-1000.csv --top 5
```

The report joins coordinator and shard entries by `(req_id, port)` and CSV rows by `client_id = seq + 1`, identifies the critical path as the latest completing logical shard (`max(end_us)`), reports hedge/failover attempts and incomplete/malformed logs, refuses ambiguous `(req_id, port)` joins with an explicit warning (including when multiple attempts share a port for the same `req_id` even if only one shard log is present), and keeps client, coordinator, and shard clocks separate (it never sums parallel durations or subtracts timestamps across processes/hosts). When no CSV is provided, it ranks by `coord.total_us` (which already includes `queue_us`).

**Slow trace example** (from `lon35r2-on-1-1000`, 1,000 offered QPS, 156 sampled queries, 0 incomplete/missing/ambiguous/malformed):

```text
#1 req_id=500 client_id=940 rank_by=client_latency_us rank_us=145624 missing=0 hits=10 flags=parallel_overlap
  client(local): send_delay_us=9332 latency_us=145624 status=0 missing=0
  coord(local):  queue_us=88386 total_us=125325 merge_us=7 shards=3 status=ok
  critical_path: shard=2 mode=direct winner=primary port=44621 outcome=ok coord_interval=[506..33384]us pool_wait_us=194 rpc_us=32878
     shard=0 mode=direct winner=primary outcome=ok submit_us=2 start_us=82 pool_wait_us=80 end_us=12962 rpc_us=12880
       attempt=primary port=34623 coord_interval=[82..12894]us outcome=ok | shard(local): queue_us=9377 delay_us=0 search_us=381 total_us=437 hits=10 outcome=ok
     shard=1 mode=direct winner=primary outcome=ok submit_us=56 start_us=356 pool_wait_us=300 end_us=14028 rpc_us=13672
       attempt=primary port=42449 coord_interval=[357..13982]us outcome=ok | shard(local): queue_us=3866 delay_us=0 search_us=6832 total_us=6891 hits=10 outcome=ok
   * shard=2 mode=direct winner=primary outcome=ok submit_us=312 start_us=506 pool_wait_us=194 end_us=33384 rpc_us=32878
       attempt=primary port=44621 coord_interval=[506..33308]us outcome=ok | shard(local): queue_us=9385 delay_us=0 search_us=524 total_us=581 hits=10 outcome=ok
```

On this saturated query, the client waited 9.33 ms before `send_all`, the coordinator waited 88.39 ms in queue before handler entry (`total_us=125.33 ms` from receipt through response encoding, with `merge_us=7 µs`), and the critical path was shard 2 (`coord_interval=[506..33384] µs`). On shard 2's own clock, worker queue wait was 9.39 ms and `index.search` took 0.52 ms (`total_us=0.58 ms`).

**Overhead measurement** (same `RelWithDebInfo` binary `build-rel/kretrieve`, alternating `TRACE_EVERY=0` vs `TRACE_EVERY=100`, 3 repeats, 30 s per rate, identical fresh cluster starts per QPS rate for both modes; median and min–max range):

| Offered QPS | Metric | `TRACE_EVERY=0` | `TRACE_EVERY=100` | Change |
|---:|---|---:|---:|---:|
| 250 | Throughput (`Ok`/s) | 250.00 (249.47–250.00) | 250.00 (250.00–250.00) | +0.00 (+0.00%) |
| 250 | p50 (`Ok`) | 4.66 ms (4.24–5.56) | 4.34 ms (4.33–5.06) | -0.32 ms (-6.82%) |
| 250 | p99 (`Ok`) | 44.62 ms (9.44–99.57) | 12.74 ms (11.15–49.06) | -31.88 ms (-71.45%) |
| 250 | Overloaded | 0.00% (0.00–0.21%) | 0.00% (0.00–0.00%) | +0.00 pp |
| 1,000 | Throughput (`Ok`/s) | 648.50 (602.17–758.63) | 529.77 (521.20–604.57) | -118.73 (-18.31%) |
| 1,000 | p50 (`Ok`) | 35.37 ms (30.50–39.12) | 42.63 ms (39.03–42.76) | +7.26 ms (+20.51%) |
| 1,000 | p99 (`Ok`) | 69.46 ms (49.90–71.70) | 118.95 ms (66.61–140.83) | +49.49 ms (+71.25%) |
| 1,000 | Overloaded | 35.15% (24.14–39.78%) | 47.02% (39.54–47.88%) | +11.87 pp (+33.78%) |

**Limitations.** Run-to-run variance on this single shared host was large in both modes: at 250 QPS, `off-3` had 16 overloaded replies (0.21%) and p99 `99.57 ms` while `on-3` had 0 overloaded and p99 `11.15 ms`; at 1,000 QPS, `off-3` (`602.17` Ok/s, p50 `39.12 ms`, p99 `69.46 ms`) and `on-3` (`604.57` Ok/s, p50 `39.03 ms`, p99 `66.61 ms`) overlapped, while `on-1` and `on-2` were slower and included 3 and 9 incomplete replies (0.01% and 0.03%). Because the observed spread overlaps across modes and `TRACE_EVERY=100` produced ~156–181 sampled queries per 30 s, these runs do not isolate the exact cost of tracing from host variance. Raw logs and CSVs stay in gitignored `bench/results/`.

## Run with Docker

One image runs every role. Data is not baked in: mount the output of `prepare` at `/data`.

```bash
cd deploy
mkdir -p data && cp ../bench/data/corpus.tsv data/   # or any id<TAB>text corpus
docker compose run --rm prepare                      # once; fails if data/prepared exists
docker compose up --build -d                         # 3 shards + 3 replicas + coordinator
docker compose run --rm --no-deps query query --host coordinator --port 8000 --query "cat dog"
```

Use `--no-deps` when testing failures: without it, `docker compose run` restarts any stopped dependency. Only the coordinator port is published, on loopback. Shard ports carry no authentication or encryption.

## Cloud deployment (Azure)

`deploy/terraform/` creates a VNet, three VMs and an NSG that allows SSH from one IP only. Shard, replica and coordinator ports are reachable only inside the VNet. Every VM shuts down daily at 23:00 UTC as a safety net, and `terraform destroy` removes everything.

```bash
cd deploy/terraform && export ARM_SUBSCRIPTION_ID=$(az account show --query id -o tsv)
terraform apply -var allowed_ssh_cidr=$(curl -4 -s https://ifconfig.me)/32
cd ../..
scripts/cloud_cluster.sh images && scripts/cloud_cluster.sh data   # image + shards; checks global_stats.bin hashes match
scripts/remote_bench.sh cloud-baseline                              # also: cloud-slow, HEDGE_MS=10 cloud-hedged
scripts/remote_chaos.sh                                             # MODE=vm deallocates a whole shard VM
python3 scripts/plot.py bench/cloud
```

**Setup measured.** Japan East, one zone. One control VM (coordinator and load generator, `Standard_D2ds_v4`) and two shard VMs (`Standard_D2s_v4`), all 2 vCPU. The same 100,000-document corpus and 3 logical shards as above; each primary and its replica are on different VMs. Containers use host networking. Replicas run only in the hedged and chaos runs. Each benchmark was run once. The VM size is small because the subscription had a 6-vCPU quota.

| Run | Offered QPS | p95 of `Ok` replies | p99 of `Ok` replies | Overloaded |
|---|---:|---:|---:|---:|
| Baseline | 100 | 8.29 ms | 12.03 ms | 0% |
| Baseline | 250 | 15.55 ms | 20.25 ms | 0% |
| Baseline | 500 | 87.45 ms | 107.52 ms | 30.82% |
| Baseline | 1,000 | 89.06 ms | 109.48 ms | 65.1% |
| Slow | 100 | 96.13 ms | 104.87 ms | 0% |
| Slow | 250 | 200.56 ms | 201.15 ms | 30.48% |
| Hedged | 100 | 46.13 ms | 81.35 ms | 0% |
| Hedged | 250 | 168.95 ms | 200.59 ms | 22.24% |

Run details are in `bench/cloud/results/*.meta`; chart and summary are `bench/cloud/latency.png` and `bench/cloud/summary.csv`.

**Compared with one machine.** Baseline tail latency at 250 QPS is about twice as high (p95 15.55 vs 8.07 ms), and load shedding starts near 500 QPS instead of near 1,000. The cloud VMs have only 2 vCPUs each, each shard VM runs several processes, and the load generator shares the control VM with the coordinator. Hedging still lowers the tail at 100 QPS (p95 96 to 46 ms, p99 105 to 81 ms) but by less than on one machine, and at 250 QPS the cluster is already overloaded. I have not isolated why: replicas sharing VMs with primaries and injected delays holding worker threads are both candidates. Percentiles near 200 ms are the request budget, not service time, and past saturation p50 mostly measures queueing.

**Chaos run.** `scripts/remote_chaos.sh` ran 60 seconds at 200 QPS and `docker kill`ed a random shard or replica 5 times. All 12,000 requests returned `Ok`, 4 of them incomplete (0.03%). p50 5.65 ms, p95 21.68 ms, p99 47.25 ms, max 205.61 ms. The coordinator logged 3,708 failovers, roughly 3.7 s per kill, which is about the time a restarted shard needs to rebuild its index. This is a much shorter run than the 10-minute local one, so don't compare the two. Whole-VM failure (`MODE=vm`) has not been run.

## Build and release notes

CI runs normal, ASan/UBSan, and TSan builds. Use separate build directories with `-DKRETRIEVE_ASAN=ON` or `-DKRETRIEVE_TSAN=ON`; see [CONTRIBUTING.md](CONTRIBUTING.md).

[GitHub Releases](https://github.com/nglong14/KRetrieve/releases) provides the executable archive and `SHA256SUMS`. The initial supported runtime is **Ubuntu 24.04 x86-64** with standard glibc and libstdc++; the C++ library is not packaged as an SDK.
