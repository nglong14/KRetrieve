#!/usr/bin/env python3
"""Regression check for scripts/plot.py summarize(): within_50ms_pct.

Counts only Ok, complete (missing 0) replies that arrive within 50 ms of their
scheduled send time, as a share of every offered request. Four rows:
  - complete at exactly 50000 us  -> within (passes)
  - complete at 50001 us          -> outside (1 us over)
  - fast but partial (missing 1)  -> outside
  - rejection (Overloaded)        -> outside
One of four passes, so within_50ms_pct must be 25.0.
"""
import csv
import os
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir, "scripts"))
import plot  # noqa: E402


def check(cond, message):
    if not cond:
        raise SystemExit(f"FAIL: {message}")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "four.csv")
        with open(path, "w", newline="") as f:
            writer = csv.writer(f)
            writer.writerow(["seq", "due_us", "latency_us", "status", "missing", "hits"])
            writer.writerow([0, 0, 50000, 0, 0, 10])     # complete, exactly 50 ms -> within
            writer.writerow([1, 4000, 50001, 0, 0, 10])  # complete, 1 us over -> outside
            writer.writerow([2, 8000, 1000, 0, 1, 9])    # fast but partial -> outside
            writer.writerow([3, 12000, 100, 3, 0, 0])    # rejection -> outside
        summary = plot.summarize(path)
    check(summary["samples"] == 4, f"samples={summary['samples']} expected 4")
    check(summary["within_50ms_pct"] == 25.0,
          f"within_50ms_pct={summary['within_50ms_pct']} expected 25.0")
    check(summary["incomplete_pct"] == 25.0, f"incomplete_pct={summary['incomplete_pct']}")
    check(summary["overloaded_pct"] == 25.0, f"overloaded_pct={summary['overloaded_pct']}")
    check(summary["error_pct"] == 0.0, f"error_pct={summary['error_pct']}")
    print("plot summarize OK")


if __name__ == "__main__":
    main()
