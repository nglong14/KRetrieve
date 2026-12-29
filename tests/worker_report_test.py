#!/usr/bin/env python3
"""Worker sweep metrics and trace coverage tests."""

import csv
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import worker_report  # noqa: E402


class WorkerReportTest(unittest.TestCase):
    def test_goodput_latency_and_rejection_denominators(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "loadgen.csv"
            with path.open("w", newline="", encoding="utf-8") as source:
                writer = csv.writer(source)
                writer.writerow(("seq", "due_us", "latency_us", "status", "missing", "hits",
                                 "send_delay_us"))
                writer.writerow((0, 0, 50000, 0, 0, 5, 0))
                writer.writerow((1, 1000, 50001, 0, 0, 5, 500))
                writer.writerow((2, 2000, 70000, 0, 1, 5, 1500))
                writer.writerow((3, 3000, 10000, 3, 0, 0, 9000))
                for seq in range(4, 1000):
                    writer.writerow((seq, seq * 1000, 1000, -1, 0, 0, -1))
            _, metrics = worker_report.read_loadgen(path, 1)
            self.assertEqual(metrics, {
                "goodput": 1, "rejected_pct": 0.1, "partial_pct": 0.1,
                "send_p99_ms": 1.5, "client_p99_ms": 70,
            })
            with self.assertRaisesRegex(ValueError, "2000 unique scheduled request rows"):
                worker_report.read_loadgen(path, 2)
            with path.open("a", encoding="utf-8") as source:
                source.write("0,0,49999,0,0,5,0\n")
            with self.assertRaisesRegex(ValueError, "1000 unique scheduled request rows"):
                worker_report.read_loadgen(path, 1)

    def test_reports_all_and_matched_rpc_separately(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            coord = (
                "trace=coord req_id={} client_id={} queue_us={} shards=1 missing=0 hits=10 "
                "merge_us=20 total_us=5000 status=ok\n"
            )
            rpc = (
                "trace=coord_shard req_id={} client_id={} shard=0 port=9000 submit_us=0 "
                "start_us=3 pool_wait_us=3 end_us={} rpc_us={} mode=direct winner=primary "
                "outcome=ok primary_port=9000 primary_start_us=3 primary_end_us={} "
                "primary_outcome=ok\n"
            )
            shard = (
                "trace=shard req_id={} port=9000 queue_us=230 delay_us=0 search_us=500 "
                "total_us=520 hits=5 outcome=ok\n"
            )
            (path / "coord.log").write_text(
                coord.format(1, 7, 33) + rpc.format(1, 7, 2003, 2000, 2003)
                + coord.format(2, 8, 200) + rpc.format(2, 8, 3003, 3000, 3003)
                + coord.format(3, 9, 1000) + rpc.format(3, 9, 4003, 4000, 4003),
                encoding="utf-8",
            )
            (path / "shard.log").write_text(
                shard.format(1) + shard.format(2) * 2, encoding="utf-8",
            )
            clients = {i: {"latency_us": i * 1000} for i in range(7, 10)}
            metrics = worker_report.read_traces(path, clients)
            self.assertEqual(metrics["coord_queue_p99_ms"], 1)
            self.assertEqual(metrics["sampled_queries"], 3)
            self.assertEqual(metrics["issues"]["missing_shard_logs"], 1)
            self.assertEqual(metrics["issues"]["ambiguous_joins"], 1)
            self.assertEqual(metrics["shards"][0], {
                "rpc_p99_ms": 4, "matched_rpc_p99_ms": 2, "queue_p99_ms": 0.23,
                "search_p99_ms": 0.5, "rpc_samples": 3, "matched_samples": 1,
            })
            self.assertIsNone(metrics["shards"][1]["search_p99_ms"])

    def test_cpu_reports_multicore_use_and_switches(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "loadgen.cpu"
            path.write_text(
                "role,elapsed_s,cpu_s,voluntary_switches,involuntary_switches,fanout_threads\n"
                "coordinator,30,75,500,200,24\n"
                "shard0,30,15,200,75,\n"
                "shard1,30,10,150,50,\n"
                "shard2,30,20,250,100,\n",
                encoding="utf-8",
            )
            cpu, fanout = worker_report.read_cpu(path)
            self.assertEqual(fanout, 24)
            self.assertEqual(cpu["coordinator"], {
                "cpu_pct": 250, "voluntary": 500, "involuntary": 200,
            })

    def test_median_range_marks_missing_percentiles(self):
        self.assertEqual(worker_report.median_range([2, 5, 3], 0), "3 [2, 5]")
        self.assertEqual(worker_report.median_range([2, None, 5], 1), "3.5 [2.0, 5.0] (2/3 runs)")
        self.assertEqual(worker_report.median_range([None, None]), "n/a")


if __name__ == "__main__":
    unittest.main()
