#!/usr/bin/env python3
"""Summarize the LON-36 worker sweep as Markdown using the raw run artifacts."""

import argparse
import csv
import math
import re
import statistics
from collections import defaultdict
from pathlib import Path

from plot import GOOD_LATENCY_US, OK, OVERLOADED, percentile
from trace_report import build_report, load_csv_by_client_id, load_traces

QPS = 1000
WORKERS = (4, 8, 16, 32)
SHARDS = ("shard0", "shard1", "shard2")
ROLES = ("coordinator", *SHARDS)


def p99_ms(values):
    return percentile(sorted(values), 0.99) / 1000 if values else None


def read_loadgen(path, duration):
    rows, malformed = load_csv_by_client_id(path)
    expected = QPS * duration
    if malformed or len(rows) != expected or set(rows) != set(range(1, expected + 1)):
        raise ValueError(f"{path} must contain {expected} unique scheduled request rows")

    ok = [row for row in rows.values() if row["status"] == OK]
    good = sum(row["missing"] == 0 and row["latency_us"] <= GOOD_LATENCY_US for row in ok)
    rejected = sum(row["status"] == OVERLOADED for row in rows.values())
    return rows, {
        "goodput": good / duration,
        "rejected_pct": 100 * rejected / expected,
        "partial_pct": 100 * sum(row["missing"] > 0 for row in ok) / expected,
        "send_p99_ms": p99_ms([row["send_delay_us"] for row in ok
                               if row.get("send_delay_us", -1) >= 0]),
        "client_p99_ms": p99_ms([row["latency_us"] for row in ok]),
    }


def read_cpu(path):
    processes = {}
    fanout_threads = None
    with path.open(newline="", encoding="utf-8") as source:
        for row in csv.DictReader(source):
            try:
                role = row["role"]
                elapsed_s = float(row["elapsed_s"])
                cpu_s = float(row["cpu_s"])
                voluntary = int(row["voluntary_switches"])
                involuntary = int(row["involuntary_switches"])
                if role == "coordinator":
                    fanout_threads = int(row["fanout_threads"])
            except (KeyError, TypeError, ValueError) as error:
                raise ValueError(f"{path} contains a malformed process sample") from error
            if (role in processes or not math.isfinite(elapsed_s) or elapsed_s <= 0
                    or not math.isfinite(cpu_s) or cpu_s < 0 or min(voluntary, involuntary) < 0):
                raise ValueError(f"{path} contains an invalid sample for {role}")
            processes[role] = {
                "cpu_pct": 100 * cpu_s / elapsed_s,
                "voluntary": voluntary,
                "involuntary": involuntary,
            }
    if set(processes) != set(ROLES) or fanout_threads is None or fanout_threads <= 0:
        raise ValueError(f"{path} must record the coordinator, three shards, and fan-out size")
    return processes, fanout_threads


def read_traces(path, clients):
    if not path.is_dir():
        raise ValueError(f"missing trace directory {path}")
    traces = load_traces([path])
    report = build_report(traces, csv_rows=clients, top=len(traces["coords"]))
    summary = report["summary"]
    queue_us = []
    rpc_us = defaultdict(list)
    shard_queue_us = defaultdict(list)
    search_us = defaultdict(list)
    matched_rpc_us = defaultdict(list)
    for request in report["slowest"]:
        queue_us.append(request["coord"]["queue_us"])
        for shard in request["shards"]:
            index = shard["shard"]
            rpc_us[index].append(shard["rpc_us"])
            for attempt in shard["attempts"]:
                record = attempt["shard_log"]
                if (record is not None and shard["outcome"] == "ok"
                        and attempt["copy"] == shard["winner"] and record["outcome"] == "ok"):
                    matched_rpc_us[index].append(shard["rpc_us"])
                    shard_queue_us[index].append(record["queue_us"])
                    search_us[index].append(record["search_us"])

    return {
        "coord_queue_p99_ms": p99_ms(queue_us),
        "sampled_queries": summary["sampled_queries"],
        "issues": {key: summary[key] for key in (
            "incomplete_traces", "missing_shard_logs", "ambiguous_joins",
            "orphan_shard_records", "malformed_lines", "missing_files",
            "duplicate_coords", "duplicate_shards", "missing_csv_rows",
        ) if summary[key]},
        "shards": [{
            "rpc_p99_ms": p99_ms(rpc_us[index]),
            "matched_rpc_p99_ms": p99_ms(matched_rpc_us[index]),
            "queue_p99_ms": p99_ms(shard_queue_us[index]),
            "search_p99_ms": p99_ms(search_us[index]),
            "rpc_samples": len(rpc_us[index]),
            "matched_samples": len(search_us[index]),
        } for index in range(len(SHARDS))],
    }


def load_sweep(results, label, workers, repeats, duration):
    sweep = {}
    for count in workers:
        off, on = [], []
        fanouts = set()
        for repeat in range(1, repeats + 1):
            stem = f"{label}-w{count}-r{repeat}"
            off_stem = results / f"{stem}-off-{QPS}"
            on_stem = results / f"{stem}-on-{QPS}"
            _, performance = read_loadgen(f"{off_stem}.csv", duration)
            cpu, fanout = read_cpu(Path(f"{off_stem}.cpu"))
            clients, _ = read_loadgen(f"{on_stem}.csv", duration)
            off.append({**performance, "cpu": cpu})
            on.append(read_traces(Path(f"{on_stem}.traces"), clients))
            fanouts.add(fanout)
        if fanouts != {count * len(SHARDS)}:
            raise ValueError(f"inconsistent fan-out pool for {count} coordinator workers: {fanouts}")
        sweep[count] = {"fanout": fanouts.pop(), "off": off, "on": on}
    return sweep


def median_range(values, digits=3):
    observed = [value for value in values if value is not None]
    if not observed:
        return "n/a"
    coverage = f" ({len(observed)}/{len(values)} runs)" if len(observed) != len(values) else ""
    return (f"{statistics.median(observed):.{digits}f} "
            f"[{min(observed):.{digits}f}, {max(observed):.{digits}f}]{coverage}")


def summarize(runs, *keys, digits=3):
    values = []
    for run in runs:
        for key in keys:
            run = run[key]
        values.append(run)
    return median_range(values, digits)


def format_report(sweep, label, duration, repeats):
    lines = [
        f"# Worker sweep `{label}`",
        "",
        f"{QPS:,} offered QPS, {duration} s of offered load per run, "
        f"{repeats} {'repeat' if repeats == 1 else 'repeats'} per setting.",
        "Cells show the median [minimum, maximum] across runs. Each p99 uses nearest rank.",
        "",
        "## Untraced performance",
        "",
        "Goodput counts complete Ok replies within 50 ms of scheduled send per second of offered",
        "load. Rejection and partial rates use all offered requests. Both percentiles use Ok",
        "replies including partials. Send delay measures from scheduled send to just before",
        "the socket write. Client latency includes this delay.",
        "",
        "| Workers | Fan-out threads | Goodput (QPS) | Rejected (%) | Partial (%) |"
        " Send delay p99 (ms) | Client p99 (ms) |",
        "| ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for workers, runs in sweep.items():
        keys = ("goodput", "rejected_pct", "partial_pct", "send_p99_ms", "client_p99_ms")
        metrics = [summarize(runs["off"], key) for key in keys]
        lines.append(f"| {workers} | {runs['fanout']} | " + " | ".join(metrics) + " |")

    lines.extend([
        "",
        "CPU is the process CPU time divided by the wall measurement interval, with 100%",
        "representing one fully used logical CPU. Context switches are counts per run.",
        "",
        "| Workers | Process | CPU (%) | Voluntary switches | Involuntary switches |",
        "| ---: | --- | ---: | ---: | ---: |",
    ])
    for workers, runs in sweep.items():
        for role in ROLES:
            cpu = summarize(runs["off"], "cpu", role, "cpu_pct")
            voluntary = summarize(runs["off"], "cpu", role, "voluntary", digits=1)
            involuntary = summarize(runs["off"], "cpu", role, "involuntary", digits=1)
            lines.append(f"| {workers} | {role} | {cpu} | {voluntary} | {involuntary} |")

    lines.extend([
        "",
        "## Traced latency (1% sampling configured)",
        "",
        "| Workers | Sampled coordinator requests | Coordinator queue p99 (ms) |",
        "| ---: | ---: | ---: |",
    ])
    for workers, runs in sweep.items():
        sampled = summarize(runs["on"], "sampled_queries", digits=1)
        queue = summarize(runs["on"], "coord_queue_p99_ms")
        lines.append(f"| {workers} | {sampled} | {queue} |")

    lines.extend([
        "",
        "Matched RPC, queue, and search percentiles use the same successfully joined shard replies.",
        "All RPC p99 keeps timed-out and failed logical shard calls in the sample.",
        "Search time is elapsed time on the shard worker and can include scheduling delays.",
        "Each p99 summarizes its own stage. Use paired per-request durations to estimate overhead.",
        "",
        "| Workers | Shard | RPC samples | Joined replies | All RPC p99 (ms) |"
        " Matched RPC p99 (ms) | Shard queue p99 (ms) | Search p99 (ms) |",
        "| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |",
    ])
    for workers, runs in sweep.items():
        for index, role in enumerate(SHARDS):
            keys = ("rpc_samples", "matched_samples", "rpc_p99_ms", "matched_rpc_p99_ms",
                    "queue_p99_ms", "search_p99_ms")
            metrics = [summarize(runs["on"], "shards", index, key, digits=1 if i < 2 else 3)
                       for i, key in enumerate(keys)]
            lines.append(f"| {workers} | {role} | " + " | ".join(metrics) + " |")
    for workers, runs in sweep.items():
        for repeat, run in enumerate(runs["on"], 1):
            if run["issues"]:
                issues = ", ".join(f"{key}={count}" for key, count in run["issues"].items())
                lines.extend(["", f"Trace diagnostics for {workers} workers, repeat {repeat}. {issues}"])
    return "\n".join(lines)


def positive_int(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return number


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("label", help="Worker sweep label prefix")
    parser.add_argument("--results", type=Path, default=Path("bench/results"))
    parser.add_argument("--duration", type=positive_int, default=30)
    parser.add_argument("--repeats", type=positive_int, default=3)
    parser.add_argument("--workers", nargs="+", type=int, choices=WORKERS, default=WORKERS)
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", args.label):
        parser.error("invalid label")
    if len(set(args.workers)) != len(args.workers):
        parser.error("duplicate worker count")
    try:
        sweep = load_sweep(args.results, args.label, args.workers, args.repeats, args.duration)
    except (OSError, ValueError, csv.Error) as error:
        parser.exit(1, f"worker_report: {error}\n")
    print(format_report(sweep, args.label, args.duration, args.repeats))


if __name__ == "__main__":
    main()
