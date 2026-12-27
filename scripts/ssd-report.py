#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Summarize a completed hardware run; refuse image or incomplete evidence."""
import argparse
import csv
import json
import math
from pathlib import Path
import statistics

WORKERS = {"leafstor": "leafstor-spdk-aio", "filesystem": "filesystem-atomic-fsync"}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def percentile(values, q):
    return sorted(values)[max(0, math.ceil(len(values) * q) - 1)]


def check_trial(record, env):
    """Check the worker's own labels against the supervisor's workload schedule."""
    candidate, size, trial = record["candidate"], record["size"], record["trial"]
    result = record["result"]
    label = f"{candidate} size={size} trial={trial}"
    require(candidate in WORKERS and result.get("candidate") == WORKERS[candidate],
            f"candidate mismatch for {label}")
    require(type(trial) is int and 0 <= trial <= env["trials"], f"invalid trial for {label}")
    require(record.get("warmup") is (trial == 0), f"warmup mismatch for {label}")
    require(type(size) is int and size in env["sizes"] and result["size"] == size,
            f"size mismatch for {label}")
    # Recompute independently so even two matching but misplaced results fail.
    seed = 20261226 + trial * 10000 + size
    require(type(result.get("seed")) is int and result["seed"] == seed,
            f"seed mismatch for {label}")
    require(result["count"] == record["verification"]["verified"] == env["count"],
            f"verification mismatch for {label}")
    return candidate, size, trial


def summarize(root):
    require((root / "COMPLETE").is_file(), "hardware run has not completed")
    env = json.loads((root / "environment.json").read_text())
    records = [json.loads(line) for line in (root / "results.jsonl").read_text().splitlines()]
    require(any(r.get("acceptance") == "passed" and r.get("process_kills") == 5 for r in records),
            "no passing hardware acceptance record")
    require(env["sizes"] == [0, 4096, 65536, 1048576] and env["count"] == 128
            and type(env["trials"]) is int and 5 <= env["trials"] <= 10,
            "unexpected hardware workload")
    trials = [r for r in records if "trial" in r]
    require(len(trials) == len(env["sizes"]) * (env["trials"] + 1) * len(WORKERS),
            "missing or unexpected trial records")
    seen, rows = set(), []
    for r in trials:
        identity = check_trial(r, env)
        require(identity not in seen, f"duplicate trial {identity}")
        seen.add(identity)
        result = r["result"]
        names = ["create", "overwrite", "get-direct"]
        if r["candidate"] == "filesystem":
            names.append("get-warm")
        require(sorted(p["phase"] for p in result["phases"]) == sorted(names), "missing phase")
        for p in result["phases"]:
            require(p.get("object_bytes") == r["size"], f"phase size mismatch for {identity}")
            expected = env["count"] * {"create": 1, "overwrite": 2, "get-direct": 4, "get-warm": 4}[p["phase"]]
            lat = p["latency_ns"]
            require(p["operations"] == expected == len(lat) and min(lat) > 0
                    and p["service_ns"] == sum(lat) and p["wall_ns"] >= p["service_ns"], "invalid timing")
            if r["trial"] == 0:
                continue
            rows.append(dict(candidate=r["candidate"], size=r["size"], trial=r["trial"], phase=p["phase"],
                             operations=expected, mean_us=p["service_ns"] / expected / 1000,
                             p50_us=percentile(lat, .50) / 1000, p95_us=percentile(lat, .95) / 1000,
                             p99_us=percentile(lat, .99) / 1000,
                             service_ops_s=expected * 1e9 / p["service_ns"],
                             wall_ops_s=expected * 1e9 / p["wall_ns"],
                             service_mib_s=expected * r["size"] * 1e9 / p["service_ns"] / (1 << 20),
                             cpu_us_per_op=p["cpu_ns"] / expected / 1000,
                             peak_rss_kib=result["peak_rss_kib"]))
    with (root / "summary.csv").open("w") as f:
        writer = csv.DictWriter(f, fieldnames=rows[0].keys())
        writer.writeheader()
        writer.writerows(rows)
    text = ["# LeafStor versus XFS on one NVMe", "",
            "All recorded hardware correctness gates and fresh-process byte comparisons passed. "
            "This report describes a short, single-core, queue-depth-one workload. It does not establish power-loss durability or steady-state performance.", "",
            f"Device: {env['device']['model']}; {env['device']['bytes']:,} bytes; "
            f"{env['device']['logical']}-byte sectors. Kernel `{env['kernel']}`. "
            f"One 1 GiB test partition, CPU {env['cpu']}, {env['count']} keys, "
            f"one recorded warm-up and {env['trials']} measured trials per candidate/size. "
            "Candidate order alternates. Both candidates verify every read and all final objects in a new process.", "",
            "LeafStor uses SPDK AIO through the Linux NVMe driver with direct I/O. XFS objects use "
            "a 64-byte size/time/tag/checksum header stored without tail padding. Writes create a temporary file, "
            "fsync it, rename it over the destination and fsync the directory. Names and payloads are prepared outside timing. "
            "Filesystem direct reads bypass the page cache; filesystem warm reads are reported separately.", "",
            "## Latency and operation rates", "",
            "Values below are medians of per-trial statistics. The range is the minimum/maximum trial mean. "
            "Timed-operation rate excludes byte comparisons; wall rate and CPU include comparisons and loop overhead. "
            "Read counts are 512, creates 128 and overwrites 256 per trial. p99 is retained in the CSV but is too sparse for strong tail claims.", "",
            "| Bytes | Operation | Candidate | Mean µs (range) | p50 µs | p95 µs | Timed ops/s | Wall ops/s | MiB/s | CPU µs/op |",
            "| ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"]
    if env.get("resume"):
        text[2:2] = [f"This completed run resumed the verified test partition from `{env['resume']['previous_results']}`. "
                     "The earlier incomplete attempt is retained separately and contributes no performance samples.", ""]
    def group(candidate, size, phase):
        return sorted((r for r in rows if (r["candidate"], r["size"], r["phase"]) == (candidate, size, phase)), key=lambda r: r["trial"])
    for size in env["sizes"]:
        for phase in ["create", "overwrite", "get-direct", "get-warm"]:
            for candidate in ["leafstor", "filesystem"]:
                g = group(candidate, size, phase)
                if not g:
                    continue
                med = lambda k: statistics.median(r[k] for r in g)
                means = [r["mean_us"] for r in g]
                text.append(f"| {size} | {phase} | {candidate} | {med('mean_us'):.2f} ({min(means):.2f}–{max(means):.2f}) "
                            f"| {med('p50_us'):.2f} | {med('p95_us'):.2f} | {med('service_ops_s'):.0f} "
                            f"| {med('wall_ops_s'):.0f} | {med('service_mib_s'):.2f} | {med('cpu_us_per_op'):.2f} |")
    text += ["", "## Paired comparison", "",
             "Ratio = filesystem mean latency / LeafStor mean latency for the same trial. "
             "Above 1 favors LeafStor; below 1 favors XFS. Ranges show all measured repetitions, not confidence intervals. "
             "Do not combine these workloads into one score without a workload weighting.", "",
             "| Bytes | Operation | Median ratio | Trial range | Direction across trials |",
             "| ---: | --- | ---: | ---: | --- |"]
    directions = []
    for size in env["sizes"]:
        for phase in ["create", "overwrite", "get-direct"]:
            a, b = group("leafstor", size, phase), group("filesystem", size, phase)
            ratios = [y["mean_us"] / x["mean_us"] for x, y in zip(a, b)]
            direction = "LeafStor lower mean in every trial" if min(ratios) > 1 else "XFS lower mean in every trial" if max(ratios) < 1 else "Variable"
            directions.append(direction)
            text.append(f"| {size} | {phase} | {statistics.median(ratios):.2f}× | {min(ratios):.2f}–{max(ratios):.2f}× | {direction} |")
    text += ["", "The table identifies where this implementation helps or costs more on this workload. "
             "Tail latency, CPU and cached filesystem reads must be considered alongside mean latency; "
             "these results do not justify a general storage-system winner.", "",
             "## Scope and evidence", "",
             "- Five process-kill checkpoints exercise private writes, prepared data, slot completion, final flush and acknowledgment. "
             "A process kill leaves the kernel and SSD running; host reboot and power loss were not tested.",
             "- Every trial begins with a fresh 1 GiB layout. LeafStor retains retired blocks until reopen. "
             "This excludes online reclamation, steady-state overwrite load, large namespaces and fragmentation.",
             "- This tests one SSD, one core and QD1. It does not test RAID, concurrency scaling, full-drive throughput or direct userspace NVMe. "
             "Formatting does not reset the SSD's internal garbage collection or cache history.",
             "- LeafStor backend request counts are not NVMe command counts. Whole-worker diskstats include initialization and "
             "all phases, while verification occurs afterward; they cannot isolate per-phase physical write amplification. "
             "SMART temperatures and counters are retained in the raw evidence.",
             "- Process CPU omits work performed by unrelated kernel threads. Peak RSS includes all three versions of fixture data "
             "(384 MiB at the largest size) and framework allocations; it is not engine-only memory.",
             "- Raw per-operation samples, warm-ups, verification counts and device counters are in `results.jsonl`; "
             "`summary.csv` contains per-trial statistics. `environment.json` records device identity and binary/supervisor hashes. "
             "`worker-*.stderr.txt` and `mkfs.txt` preserve diagnostics.", "",
             f"Worker SHA-256: `{env['worker_sha256']}`", "",
             f"Supervisor SHA-256: `{env['supervisor_sha256']}`", ""]
    (root / "report.md").write_text("\n".join(text))
    return root / "report.md"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("results", type=Path)
    print(summarize(parser.parse_args().results))
