#!/usr/bin/env python3
"""Unit tests for scripts/trace_report.py."""
import csv
import os
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir, "scripts"))
import trace_report  # noqa: E402


def check(cond, message):
    if not cond:
        raise SystemExit(f"FAIL: {message}")


def write_file(path, text):
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def test_join_critical_path_and_client_wait():
    with tempfile.TemporaryDirectory() as tmp:
        coord_log = os.path.join(tmp, "coordinator.log")
        shard0_log = os.path.join(tmp, "shard0.log")
        shard1_log = os.path.join(tmp, "shard1.log")
        csv_path = os.path.join(tmp, "run.csv")
        write_file(
            coord_log,
            "\n".join(
                [
                    "trace=coord req_id=100 client_id=10 queue_us=50 shards=2 missing=0 hits=10 merge_us=20 total_us=5000 status=ok",
                    "trace=coord_shard req_id=100 client_id=10 shard=0 port=9000 submit_us=5 start_us=10 pool_wait_us=5 end_us=3000 rpc_us=2990 mode=direct winner=primary outcome=ok primary_port=9000 primary_start_us=11 primary_end_us=2999 primary_outcome=ok",
                    "trace=coord_shard req_id=100 client_id=10 shard=1 port=9001 submit_us=6 start_us=12 pool_wait_us=6 end_us=4900 rpc_us=4888 mode=direct winner=primary outcome=ok primary_port=9001 primary_start_us=13 primary_end_us=4899 primary_outcome=ok",
                    "trace=coord req_id=200 client_id=20 queue_us=10 shards=2 missing=0 hits=5 merge_us=5 total_us=1000 status=ok",
                    "trace=coord_shard req_id=200 client_id=20 shard=0 port=9000 submit_us=2 start_us=4 pool_wait_us=2 end_us=900 rpc_us=896 mode=direct winner=primary outcome=ok primary_port=9000 primary_start_us=5 primary_end_us=899 primary_outcome=ok",
                    "trace=coord_shard req_id=200 client_id=20 shard=1 port=9001 submit_us=3 start_us=5 pool_wait_us=2 end_us=800 rpc_us=795 mode=direct winner=primary outcome=ok primary_port=9001 primary_start_us=6 primary_end_us=799 primary_outcome=ok",
                ]
            )
            + "\n",
        )
        write_file(
            shard0_log,
            "trace=shard req_id=100 port=9000 queue_us=20 delay_us=0 search_us=500 total_us=520 hits=5 outcome=ok\n"
            "trace=shard req_id=200 port=9000 queue_us=5 delay_us=0 search_us=100 total_us=110 hits=3 outcome=ok\n",
        )
        write_file(
            shard1_log,
            "trace=shard req_id=100 port=9001 queue_us=30 delay_us=4000 search_us=300 total_us=4350 hits=5 outcome=ok\n"
            "trace=shard req_id=200 port=9001 queue_us=4 delay_us=0 search_us=90 total_us=100 hits=2 outcome=ok\n",
        )
        with open(csv_path, "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["seq", "due_us", "latency_us", "status", "missing", "hits", "send_delay_us"])
            # seq=9 -> client_id=10 (fast client wait, slower coord)
            w.writerow([9, 1000, 6000, 0, 0, 10, 50])
            # seq=19 -> client_id=20 (huge client wait, faster coord -> slowest client latency!)
            w.writerow([19, 2000, 25000, 0, 0, 5, 23000])

        td = trace_report.load_traces([tmp])
        rows, bad = trace_report.load_csv_by_client_id(csv_path)
        check(bad == 0, f"unexpected csv malformed: {bad}")
        report = trace_report.build_report(td, csv_rows=rows, top=2)
        check(report["summary"]["sampled_queries"] == 2, "expected 2 sampled queries")
        check(report["summary"]["incomplete_traces"] == 0, "expected 0 incomplete")
        check(report["summary"]["missing_shard_logs"] == 0, "expected 0 missing shard logs")
        # Ranking with CSV puts client_id=20 (25000 us including 23000 us client wait) first.
        check(report["slowest"][0]["client_id"] == 20, "expected client_id=20 ranked slowest")
        check(report["slowest"][0]["critical_shard"]["shard"] == 0, "expected shard 0 critical for req 200")
        # For req 100, critical path is shard 1 (end_us=4900), NOT 2990+4888=7878!
        req100 = report["slowest"][1]
        check(req100["req_id"] == 100, "expected req_id=100 second")
        check(req100["critical_shard"]["shard"] == 1, "expected shard 1 critical for req 100")
        check(req100["critical_shard"]["end_us"] == 4900, "expected end_us=4900")
        check(req100["has_parallel_overlap"], "expected parallel_overlap flag")
        text = trace_report.format_report(report)
        check("send_delay_us=23000" in text, "missing client send_delay_us")
        check("delay_us=4000" in text, "missing shard injected delay_us")
        check("7878" not in text, "must not sum parallel shard rpc_us")
        check("538" not in text, "must not subtract shard total_us from coord rpc_us")


def test_hedge_failover_and_incomplete_logs():
    with tempfile.TemporaryDirectory() as tmp:
        coord_log = os.path.join(tmp, "coordinator.log")
        replica_log = os.path.join(tmp, "replica0.log")
        write_file(
            coord_log,
            "\n".join(
                [
                    "failover shard=0 result=success failover_ms=1.234",
                    "trace=coord req_id=1 client_id=1 queue_us=10 shards=2 missing=0 hits=4 merge_us=3 total_us=12000 status=ok",
                    "trace=coord_shard req_id=1 client_id=1 shard=0 port=9100 submit_us=1 start_us=2 pool_wait_us=1 end_us=11900 rpc_us=11898 mode=hedge winner=replica outcome=ok primary_port=9000 primary_start_us=2 primary_end_us=11900 primary_outcome=cancelled replica_port=9100 replica_start_us=10002 replica_end_us=11900 replica_outcome=ok",
                    # shard=1 intentionally missing to verify incomplete_trace handling
                    "trace=coord req_id=2 client_id=2 queue_us=5 shards=1 missing=0 hits=1 merge_us=1 total_us=500 status=ok",
                    "trace=coord_shard req_id=2 client_id=2 shard=0 port=9100 submit_us=1 start_us=1 pool_wait_us=0 end_us=490 rpc_us=489 mode=failover winner=replica outcome=ok primary_port=9000 primary_start_us=1 primary_end_us=50 primary_outcome=connect_err replica_port=9100 replica_start_us=51 replica_end_us=490 replica_outcome=ok",
                    "trace=coord req_id=bad_truncated",
                ]
            )
            + "\n",
        )
        write_file(
            replica_log,
            "\n".join(
                [
                    "trace=shard req_id=1 port=9100 queue_us=12 delay_us=0 search_us=400 total_us=420 hits=4 outcome=ok",
                    "trace=shard req_id=2 port=9100 queue_us=4 delay_us=0 search_us=100 total_us=110 hits=1 outcome=ok",
                    "trace=shard req_id=999 port=9100 queue_us=1 delay_us=0 search_us=50 total_us=55 hits=1 outcome=ok",
                ]
            )
            + "\n",
        )
        td = trace_report.load_traces([tmp, os.path.join(tmp, "does_not_exist.log")])
        report = trace_report.build_report(td, top=5)
        s = report["summary"]
        check(s["sampled_queries"] == 2, f"sampled={s['sampled_queries']}")
        check(s["incomplete_traces"] == 1, f"incomplete={s['incomplete_traces']}")
        check(s["missing_shard_logs"] == 1, f"missing_shard_logs={s['missing_shard_logs']}")
        check(s["orphan_shard_records"] == 1, f"orphan_shards={s['orphan_shard_records']}")
        check(s["malformed_lines"] == 1, f"malformed={s['malformed_lines']}")
        check(s["missing_files"] == 1, f"missing_files={s['missing_files']}")
        check(s["hedged_queries"] == 1, f"hedged={s['hedged_queries']}")
        check(s["failover_queries"] == 1, f"failovers={s['failover_queries']}")
        text = trace_report.format_report(report)
        check("mode=hedge winner=replica" in text, "missing hedge details")
        check("mode=failover winner=replica" in text, "missing failover details")
        check("attempt=primary port=9000" in text and "attempt=replica port=9100" in text, "missing attempts")
        check("incomplete_trace" in text, "missing incomplete_trace flag")
        # Without CSV, ranking uses coord_total_us (does not double-count queue_us).
        check(report["slowest"][0]["rank_metric"] == "coord_total_us", "expected coord_total_us rank_metric")
        check(report["slowest"][0]["rank_us"] == 12000, f"expected 12000, got {report['slowest'][0]['rank_us']}")


def test_ambiguous_same_port_joins_refused():
    # Case 1: Two shards attempt the same port (e.g. hostA:9000 and hostB:9000) for one
    # req_id, with ONLY ONE shard log present. Must refuse to attribute it to either shard.
    with tempfile.TemporaryDirectory() as tmp:
        write_file(
            os.path.join(tmp, "coordinator.log"),
            "\n".join(
                [
                    "trace=coord req_id=10 client_id=10 queue_us=5 shards=2 missing=0 hits=2 merge_us=1 total_us=500 status=ok",
                    "trace=coord_shard req_id=10 client_id=10 shard=0 port=9000 submit_us=1 start_us=2 pool_wait_us=1 end_us=400 rpc_us=398 mode=direct winner=primary outcome=ok primary_port=9000 primary_start_us=2 primary_end_us=399 primary_outcome=ok",
                    "trace=coord_shard req_id=10 client_id=10 shard=1 port=9000 submit_us=1 start_us=2 pool_wait_us=1 end_us=450 rpc_us=448 mode=direct winner=primary outcome=ok primary_port=9000 primary_start_us=2 primary_end_us=449 primary_outcome=ok",
                ]
            )
            + "\n",
        )
        write_file(
            os.path.join(tmp, "shard_a.log"),
            "trace=shard req_id=10 port=9000 queue_us=1 delay_us=0 search_us=200 total_us=205 hits=1 outcome=ok\n",
        )
        td = trace_report.load_traces([tmp])
        report = trace_report.build_report(td, top=5)
        check(report["summary"]["ambiguous_joins"] == 2, f"ambiguous_joins={report['summary']['ambiguous_joins']}")
        check(report["summary"]["missing_shard_logs"] == 0, "ambiguous join must not count as missing")
        for sh in report["slowest"][0]["shards"]:
            check(sh["attempts"][0]["ambiguous"], "expected attempt marked ambiguous")
            check(sh["attempts"][0]["shard_log"] is None, "must not attach ambiguous shard log")
        text = trace_report.format_report(report)
        check("WARNING: ambiguous (req_id, port)" in text, "missing explicit ambiguity warning")
        check("shard(local): ambiguous" in text, "missing per-attempt ambiguity marker")

    # Case 2: Primary and replica share the same port for one req_id with one shard log.
    with tempfile.TemporaryDirectory() as tmp:
        write_file(
            os.path.join(tmp, "coordinator.log"),
            "\n".join(
                [
                    "trace=coord req_id=20 client_id=20 queue_us=5 shards=1 missing=0 hits=2 merge_us=1 total_us=500 status=ok",
                    "trace=coord_shard req_id=20 client_id=20 shard=0 port=9000 submit_us=1 start_us=2 pool_wait_us=1 end_us=400 rpc_us=398 mode=hedge winner=replica outcome=ok primary_port=9000 primary_start_us=2 primary_end_us=400 primary_outcome=cancelled replica_port=9000 replica_start_us=100 replica_end_us=400 replica_outcome=ok",
                ]
            )
            + "\n",
        )
        write_file(
            os.path.join(tmp, "shard.log"),
            "trace=shard req_id=20 port=9000 queue_us=1 delay_us=0 search_us=50 total_us=55 hits=2 outcome=ok\n",
        )
        td = trace_report.load_traces([tmp])
        report = trace_report.build_report(td, top=5)
        check(report["summary"]["ambiguous_joins"] == 2, "expected both primary and replica ambiguous")
        text = trace_report.format_report(report)
        check("WARNING: ambiguous (req_id, port)" in text, "missing ambiguity warning for hedge")

    # Case 3: Duplicate (req_id, port) shard records from two shard logs.
    with tempfile.TemporaryDirectory() as tmp:
        write_file(
            os.path.join(tmp, "coordinator.log"),
            "\n".join(
                [
                    "trace=coord req_id=30 client_id=30 queue_us=5 shards=1 missing=0 hits=2 merge_us=1 total_us=500 status=ok",
                    "trace=coord_shard req_id=30 client_id=30 shard=0 port=9000 submit_us=1 start_us=2 pool_wait_us=1 end_us=400 rpc_us=398 mode=direct winner=primary outcome=ok primary_port=9000 primary_start_us=2 primary_end_us=399 primary_outcome=ok",
                ]
            )
            + "\n",
        )
        write_file(
            os.path.join(tmp, "host_a.log"),
            "trace=shard req_id=30 port=9000 queue_us=1 delay_us=0 search_us=100 total_us=105 hits=2 outcome=ok\n",
        )
        write_file(
            os.path.join(tmp, "host_b.log"),
            "trace=shard req_id=30 port=9000 queue_us=2 delay_us=0 search_us=200 total_us=205 hits=2 outcome=ok\n",
        )
        td = trace_report.load_traces([tmp])
        report = trace_report.build_report(td, top=5)
        check(report["summary"]["duplicate_shards"] == 1, "expected duplicate_shards=1")
        check(report["summary"]["ambiguous_joins"] == 1, "expected ambiguous_joins=1")
        check(report["slowest"][0]["shards"][0]["attempts"][0]["shard_log"] is None, "must not attach duplicate")
        text = trace_report.format_report(report)
        check("WARNING: ambiguous (req_id, port)" in text, "missing ambiguity warning for duplicate")


def main():
    test_join_critical_path_and_client_wait()
    test_hedge_failover_and_incomplete_logs()
    test_ambiguous_same_port_joins_refused()
    print("trace report OK")


if __name__ == "__main__":
    main()
