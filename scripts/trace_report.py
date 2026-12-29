#!/usr/bin/env python3
"""Join per-run KRetrieve trace logs and report the slowest sampled queries.

Joins coordinator and shard records by internal req_id and endpoint port, and
optionally joins loadgen CSV rows by client_id = seq + 1. Uses local monotonic
microseconds only: it never sums parallel shard durations or subtracts
timestamps across processes/hosts. Refuses ambiguous (req_id, port) joins when
multiple attempts share a port for the same req_id or duplicate shard records
exist.

Usage:
  scripts/trace_report.py --traces bench/results/run-250.traces \
      [--csv bench/results/run-250.csv] [--top 10]
"""

import argparse
import csv
import glob
import os
import sys
from collections import Counter, defaultdict

COORD_REQUIRED_INT = ("req_id", "client_id", "queue_us", "shards", "missing", "hits", "merge_us", "total_us")
COORD_SHARD_REQUIRED_INT = (
    "req_id",
    "client_id",
    "shard",
    "port",
    "submit_us",
    "start_us",
    "pool_wait_us",
    "end_us",
    "rpc_us",
    "primary_port",
    "primary_start_us",
    "primary_end_us",
)
COORD_SHARD_REQUIRED_STR = ("mode", "winner", "outcome", "primary_outcome")
REPLICA_INT = ("replica_port", "replica_start_us", "replica_end_us")
SHARD_REQUIRED_INT = ("req_id", "port", "queue_us", "delay_us", "search_us", "total_us", "hits")
SHARD_REQUIRED_STR = ("outcome",)


def parse_kv_line(line):
    """Parse a single key=value trace line. Returns dict or None if non-trace/malformed."""
    line = line.strip()
    if not line.startswith("trace="):
        return None
    fields = {}
    for token in line.split():
        if "=" not in token:
            return None
        key, value = token.split("=", 1)
        if not key or not value:
            return None
        fields[key] = value
    return fields


def _coerce_record(fields, int_keys, str_keys):
    record = {"trace": fields["trace"]}
    for key in int_keys:
        if key not in fields:
            return None
        record[key] = int(fields[key])
    for key in str_keys:
        if key not in fields:
            return None
        record[key] = fields[key]
    return record


def expand_trace_paths(paths):
    """Expand directories to *.log files inside them, preserving explicit files."""
    files = []
    for path in paths:
        if os.path.isdir(path):
            files.extend(sorted(glob.glob(os.path.join(path, "*.log"))))
        else:
            files.append(path)
    return files


def load_traces(paths):
    """Load coordinator, coord_shard, and shard records from trace log files."""
    coords = {}
    coord_shards = defaultdict(dict)  # req_id -> shard_idx -> record
    shards = defaultdict(list)  # (req_id, port) -> [records]
    malformed = 0
    missing_files = 0
    duplicate_coords = 0
    duplicate_shards = 0

    for path in expand_trace_paths(paths):
        if not os.path.isfile(path):
            missing_files += 1
            continue
        with open(path, encoding="utf-8", errors="replace") as f:
            for raw in f:
                if not raw.lstrip().startswith("trace="):
                    continue
                fields = parse_kv_line(raw)
                if fields is None:
                    malformed += 1
                    continue
                kind = fields.get("trace")
                try:
                    if kind == "coord":
                        rec = _coerce_record(fields, COORD_REQUIRED_INT, ("status",))
                        if rec is None:
                            malformed += 1
                            continue
                        if rec["req_id"] in coords:
                            duplicate_coords += 1
                        coords[rec["req_id"]] = rec
                    elif kind == "coord_shard":
                        rec = _coerce_record(fields, COORD_SHARD_REQUIRED_INT, COORD_SHARD_REQUIRED_STR)
                        if rec is None:
                            malformed += 1
                            continue
                        if any(k in fields for k in REPLICA_INT) or "replica_outcome" in fields:
                            rep = _coerce_record(fields, REPLICA_INT, ("replica_outcome",))
                            if rep is None:
                                malformed += 1
                                continue
                            rec.update(rep)
                        coord_shards[rec["req_id"]][rec["shard"]] = rec
                    elif kind == "shard":
                        rec = _coerce_record(fields, SHARD_REQUIRED_INT, SHARD_REQUIRED_STR)
                        if rec is None:
                            malformed += 1
                            continue
                        key = (rec["req_id"], rec["port"])
                        if shards[key]:
                            duplicate_shards += 1
                        shards[key].append(rec)
                    else:
                        malformed += 1
                except ValueError:
                    malformed += 1

    return {
        "coords": coords,
        "coord_shards": dict(coord_shards),
        "shards": dict(shards),
        "malformed": malformed,
        "missing_files": missing_files,
        "duplicate_coords": duplicate_coords,
        "duplicate_shards": duplicate_shards,
    }


def load_csv_by_client_id(path):
    """Load loadgen CSV rows keyed by client_id = seq + 1."""
    rows = {}
    malformed = 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for row in csv.DictReader(f):
            try:
                seq = int(row["seq"])
                entry = {
                    "seq": seq,
                    "due_us": int(row["due_us"]),
                    "latency_us": int(row["latency_us"]),
                    "status": int(row["status"]),
                    "missing": int(row["missing"]),
                    "hits": int(row["hits"]),
                }
                if "send_delay_us" in row and row["send_delay_us"] != "":
                    entry["send_delay_us"] = int(row["send_delay_us"])
                client_id = seq + 1
                if client_id in rows:
                    malformed += 1
                    continue
                rows[client_id] = entry
            except (KeyError, TypeError, ValueError):
                malformed += 1
    return rows, malformed


def _iter_attempt_specs(cs):
    yield ("primary", cs["primary_port"], cs["primary_start_us"], cs["primary_end_us"], cs["primary_outcome"])
    if "replica_port" in cs:
        yield ("replica", cs["replica_port"], cs["replica_start_us"], cs["replica_end_us"], cs["replica_outcome"])


def build_report(trace_data, csv_rows=None, top=10):
    """Join traces (and optional CSV) and return structured report + summary counts."""
    coords = trace_data["coords"]
    coord_shards = trace_data["coord_shards"]
    shards = trace_data["shards"]

    joined = []
    seen_shard_keys = set()
    incomplete_traces = 0
    missing_shard_logs = 0
    ambiguous_joins = 0
    hedged_queries = 0
    failover_queries = 0
    missing_csv_rows = 0

    for req_id, coord in coords.items():
        cs_map = coord_shards.get(req_id, {})
        logical_shards = []
        trace_incomplete = len(cs_map) < coord["shards"]
        has_hedge = False
        has_failover = False

        # Count how many attempts reference each port for this req_id. If >1, a
        # (req_id, port) shard record cannot be uniquely attributed across hosts/copies.
        port_counts = Counter(port for cs in cs_map.values() for _, port, _, _, _ in _iter_attempt_specs(cs))

        for idx in sorted(cs_map):
            cs = cs_map[idx]
            has_hedge = has_hedge or cs["mode"] == "hedge"
            has_failover = has_failover or cs["mode"] == "failover"

            attempts = []
            for copy, port, start_us, end_us, outcome in _iter_attempt_specs(cs):
                key = (req_id, port)
                candidates = shards.get(key, [])
                if candidates:
                    seen_shard_keys.add(key)
                ambiguous = port_counts[port] > 1 or len(candidates) > 1
                shard_log = None
                if ambiguous:
                    ambiguous_joins += 1
                elif candidates:
                    shard_log = candidates[0]
                elif outcome not in ("connect_err", "deadline"):
                    missing_shard_logs += 1

                attempts.append(
                    {
                        "copy": copy,
                        "port": port,
                        "start_us": start_us,
                        "end_us": end_us,
                        "duration_us": end_us - start_us,
                        "outcome": outcome,
                        "ambiguous": ambiguous,
                        "shard_log": shard_log,
                    }
                )

            logical_shards.append(
                {
                    "shard": idx,
                    "port": cs["port"],
                    "submit_us": cs["submit_us"],
                    "start_us": cs["start_us"],
                    "pool_wait_us": cs["pool_wait_us"],
                    "end_us": cs["end_us"],
                    "rpc_us": cs["rpc_us"],
                    "mode": cs["mode"],
                    "winner": cs["winner"],
                    "outcome": cs["outcome"],
                    "attempts": attempts,
                }
            )

        if trace_incomplete:
            incomplete_traces += 1
        if has_hedge:
            hedged_queries += 1
        if has_failover:
            failover_queries += 1

        # Critical path is the latest completing logical shard on the coordinator clock.
        critical = max(logical_shards, key=lambda s: s["end_us"]) if logical_shards else None
        # Compute only as an observation flag; never report as end-to-end duration.
        has_parallel_overlap = len(logical_shards) > 1 and sum(
            s["rpc_us"] for s in logical_shards
        ) > (critical["end_us"] - min(s["start_us"] for s in logical_shards))

        client = None
        if csv_rows is not None:
            client = csv_rows.get(coord["client_id"])
            if client is None:
                missing_csv_rows += 1

        if client is not None:
            rank_metric = "client_latency_us"
            rank_us = client["latency_us"]
        else:
            # coord["total_us"] already spans receipt through response encoding (incl. queue_us).
            rank_metric = "coord_total_us"
            rank_us = coord["total_us"]

        joined.append(
            {
                "req_id": req_id,
                "client_id": coord["client_id"],
                "coord": coord,
                "client": client,
                "rank_metric": rank_metric,
                "rank_us": rank_us,
                "incomplete_trace": trace_incomplete,
                "critical_shard": critical,
                "has_parallel_overlap": has_parallel_overlap,
                "shards": logical_shards,
            }
        )

    orphan_shards = sum(len(v) for k, v in shards.items() if k not in seen_shard_keys)
    joined.sort(key=lambda item: item["rank_us"], reverse=True)
    return {
        "summary": {
            "sampled_queries": len(coords),
            "incomplete_traces": incomplete_traces,
            "missing_shard_logs": missing_shard_logs,
            "ambiguous_joins": ambiguous_joins,
            "orphan_shard_records": orphan_shards,
            "malformed_lines": trace_data["malformed"],
            "missing_files": trace_data["missing_files"],
            "duplicate_coords": trace_data["duplicate_coords"],
            "duplicate_shards": trace_data["duplicate_shards"],
            "missing_csv_rows": missing_csv_rows,
            "hedged_queries": hedged_queries,
            "failover_queries": failover_queries,
        },
        "slowest": joined[:top] if top > 0 else [],
    }


def format_report(report):
    """Format report as plain text keeping client, coordinator, and shard clocks separate."""
    s = report["summary"]
    lines = [
        (
            f"summary sampled={s['sampled_queries']} incomplete={s['incomplete_traces']} "
            f"missing_shard_logs={s['missing_shard_logs']} ambiguous_joins={s['ambiguous_joins']} "
            f"orphan_shards={s['orphan_shard_records']} malformed={s['malformed_lines']} "
            f"missing_files={s['missing_files']} hedged={s['hedged_queries']} "
            f"failovers={s['failover_queries']}"
        )
    ]
    if s["ambiguous_joins"] or s["duplicate_shards"]:
        lines.append(
            "WARNING: ambiguous (req_id, port) join(s) detected; refused to attribute "
            "shard logs across same-port attempts or duplicate records"
        )
    if s["missing_csv_rows"]:
        lines.append(f"note: {s['missing_csv_rows']} sampled queries had no matching CSV row")

    for rank, item in enumerate(report["slowest"], start=1):
        c = item["coord"]
        flags = []
        if item["incomplete_trace"]:
            flags.append("incomplete_trace")
        if item["has_parallel_overlap"]:
            flags.append("parallel_overlap")
        flag_str = f" flags={','.join(flags)}" if flags else ""
        lines.append(
            f"\n#{rank} req_id={item['req_id']} client_id={item['client_id']} "
            f"rank_by={item['rank_metric']} rank_us={item['rank_us']} "
            f"missing={c['missing']} hits={c['hits']}{flag_str}"
        )
        if item["client"] is not None:
            cl = item["client"]
            send_delay = cl.get("send_delay_us")
            delay_str = f"send_delay_us={send_delay}" if send_delay is not None else "send_delay_us=n/a"
            lines.append(
                f"  client(local): {delay_str} latency_us={cl['latency_us']} "
                f"status={cl['status']} missing={cl['missing']}"
            )
        lines.append(
            f"  coord(local):  queue_us={c['queue_us']} total_us={c['total_us']} "
            f"merge_us={c['merge_us']} shards={c['shards']} status={c['status']}"
        )
        crit = item["critical_shard"]
        if crit is not None:
            lines.append(
                f"  critical_path: shard={crit['shard']} mode={crit['mode']} "
                f"winner={crit['winner']} port={crit['port']} outcome={crit['outcome']} "
                f"coord_interval=[{crit['start_us']}..{crit['end_us']}]us "
                f"pool_wait_us={crit['pool_wait_us']} rpc_us={crit['rpc_us']}"
            )
        for sh in item["shards"]:
            marker = " *" if crit is not None and sh["shard"] == crit["shard"] else "  "
            lines.append(
                f"  {marker} shard={sh['shard']} mode={sh['mode']} winner={sh['winner']} "
                f"outcome={sh['outcome']} submit_us={sh['submit_us']} "
                f"start_us={sh['start_us']} pool_wait_us={sh['pool_wait_us']} "
                f"end_us={sh['end_us']} rpc_us={sh['rpc_us']}"
            )
            for att in sh["attempts"]:
                sl = att["shard_log"]
                if att["ambiguous"]:
                    shard_str = (
                        f"shard(local): ambiguous (refused join for req_id={item['req_id']} "
                        f"port={att['port']})"
                    )
                elif sl is not None:
                    shard_str = (
                        f"shard(local): queue_us={sl['queue_us']} delay_us={sl['delay_us']} "
                        f"search_us={sl['search_us']} total_us={sl['total_us']} "
                        f"hits={sl['hits']} outcome={sl['outcome']}"
                    )
                else:
                    shard_str = "shard(local): missing"
                lines.append(
                    f"       attempt={att['copy']} port={att['port']} "
                    f"coord_interval=[{att['start_us']}..{att['end_us']}]us "
                    f"outcome={att['outcome']} | {shard_str}"
                )
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description="Join KRetrieve trace logs and show slowest queries.")
    parser.add_argument("--traces", nargs="+", required=True, help="Trace log directories or files.")
    parser.add_argument("--csv", help="Optional loadgen CSV for this exact run (client_id=seq+1).")
    parser.add_argument("--top", type=int, default=10, help="Number of slowest queries to display.")
    args = parser.parse_args(argv)

    trace_data = load_traces(args.traces)
    csv_rows = None
    if args.csv:
        csv_rows, csv_malformed = load_csv_by_client_id(args.csv)
        trace_data["malformed"] += csv_malformed
    report = build_report(trace_data, csv_rows=csv_rows, top=args.top)
    print(format_report(report))
    return 0


if __name__ == "__main__":
    sys.exit(main())
