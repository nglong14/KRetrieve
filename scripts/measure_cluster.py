#!/usr/bin/env python3
"""Record per-process CPU use and context switches while loadgen runs."""

import argparse
from collections import Counter
from contextlib import contextmanager, ExitStack
import csv
import os
from pathlib import Path
import signal
import subprocess
import time


def snapshot(pid):
    proc = Path("/proc") / pid
    # /proc/PID/stat reports CPU time summed across the process's threads.
    # Skip the parenthesized comm field before counting stat fields.
    stat = (proc / "stat").read_text().rsplit(")", 1)[1].split()
    ticks = int(stat[11]) + int(stat[12])
    switches = [0, 0]
    # /proc/PID/status only reports switches for the thread-group leader.
    for thread in (proc / "task").iterdir():
        status = (thread / "status").read_text()
        for line in status.splitlines():
            key, _, value = line.partition(":")
            if key == "voluntary_ctxt_switches":
                switches[0] += int(value)
            elif key == "nonvoluntary_ctxt_switches":
                switches[1] += int(value)
    return (ticks, *switches)


@contextmanager
def measure(processes, output, fanout_threads):
    ticks_per_second = os.sysconf("SC_CLK_TCK")
    before = {role: snapshot(pid) for role, pid in processes}
    start = time.monotonic()
    yield
    elapsed = time.monotonic() - start
    rows = []
    for role, pid in processes:
        ticks, voluntary, involuntary = (
            end - base for end, base in zip(snapshot(pid), before[role])
        )
        rows.append((
            role, f"{elapsed:.6f}", ticks / ticks_per_second, voluntary, involuntary,
            fanout_threads if role == "coordinator" else "",
        ))
    with output.open("x", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow((
            "role", "elapsed_s", "cpu_s", "voluntary_switches", "involuntary_switches",
            "fanout_threads",
        ))
        writer.writerows(rows)


@contextmanager
def cpu_profiles(processes, output):
    recorders = {}
    exited_early = []
    try:
        for role, pid in processes:
            with (output / f"{role}.log").open("w") as log:
                recorders[role] = subprocess.Popen([
                    "perf", "record", "-e", "cycles:u", "-F", "99", "--call-graph", "dwarf",
                    "-p", pid, "-o", str(output / f"{role}.data"),
                ], stdout=log, stderr=log)
        # Allow perf to attach to the server threads before starting loadgen.
        time.sleep(0.15)
        for recorder in recorders.values():
            if recorder.poll() is not None:
                raise RuntimeError(f"perf exited before load started; see {output}/*.log")
        yield
    finally:
        for role, recorder in recorders.items():
            if recorder.poll() is None:
                recorder.send_signal(signal.SIGINT)
            else:
                exited_early.append(role)
        for recorder in recorders.values():
            recorder.wait()
    failed = exited_early + [
        role for role, recorder in recorders.items()
        if role not in exited_early and recorder.returncode not in (0, -signal.SIGINT)
    ]
    if failed:
        raise RuntimeError(f"perf recording failed for {', '.join(failed)}; see {output}/*.log")


def sample_wait(command, processes, output):
    counts = Counter()
    with subprocess.Popen(command) as load:
        try:
            while load.poll() is None:
                for role, pid in processes:
                    for thread in (Path("/proc") / pid / "task").iterdir():
                        channel = (thread / "wchan").read_text().strip()
                        counts[role, channel] += 1
                # Sample after load starts, using a separate diagnostic run.
                try:
                    load.wait(timeout=0.05)
                except subprocess.TimeoutExpired:
                    pass
        except BaseException:
            load.terminate()
            raise
        if load.returncode != 0:
            raise subprocess.CalledProcessError(load.returncode, command)

    with output.open("x", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(("role", "wait_channel", "thread_samples"))
        writer.writerows((role, channel, count) for (role, channel), count in sorted(counts.items()))


def run(command, processes, args):
    if args.profile:
        args.profile_dir.mkdir()
        with (args.profile_dir / "processes.csv").open("w", newline="") as stream:
            writer = csv.writer(stream, lineterminator="\n")
            writer.writerow(("role", "pid"))
            writer.writerows(processes)
    if args.profile == "sched":
        command = [
            "perf", "sched", "record", "-a", "-o", str(args.profile_dir / "sched.data"),
            "--", *command,
        ]

    with ExitStack() as stack:
        if args.profile == "cpu":
            stack.enter_context(cpu_profiles(processes, args.profile_dir))
        if args.cpu:
            stack.enter_context(measure(processes, args.cpu, args.fanout_threads))
        if args.profile == "wait":
            sample_wait(command, processes, args.profile_dir / "wait.csv")
        else:
            subprocess.run(command, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--process", action="append", required=True)
    parser.add_argument("--cpu", type=Path)
    parser.add_argument("--fanout-threads", type=int)
    parser.add_argument("--profile", choices=("cpu", "sched", "wait"))
    parser.add_argument("--profile-dir", type=Path)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    processes = []
    roles = set()
    for value in args.process:
        role, _, pid = value.partition(":")
        if not role.isascii() or not role.isalnum() or not pid.isascii() or not pid.isdecimal():
            parser.error(f"expected an alphanumeric role and a PID, got {value!r}")
        if role in roles:
            parser.error(f"duplicate process role {role!r}")
        roles.add(role)
        processes.append((role, pid))
    if not args.command or args.command[0] != "--" or len(args.command) == 1:
        parser.error("expected a load command following --")
    if bool(args.profile) != bool(args.profile_dir):
        parser.error("--profile and --profile-dir must be given together")
    if args.cpu and (args.fanout_threads is None or args.fanout_threads < 1):
        parser.error("--cpu requires a positive --fanout-threads")
    try:
        run(args.command[1:], processes, args)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"measure_cluster: {exc}\n")


if __name__ == "__main__":
    main()
