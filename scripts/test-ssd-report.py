#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the hardware report with synthetic records and no device access."""
import csv
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("ssd_report", Path(__file__).with_name("ssd-report.py"))
report = importlib.util.module_from_spec(spec)
spec.loader.exec_module(report)


def trial_record(candidate, size, trial):
    counts = {"create": 128, "overwrite": 256, "get-direct": 512}
    worker = "leafstor-spdk-aio"
    if candidate == "filesystem":
        worker = "filesystem-atomic-fsync"
        counts["get-warm"] = 512
    phases = [dict(phase=name, object_bytes=size, operations=n, latency_ns=[1000] * n,
                   service_ns=1000 * n, wall_ns=1100 * n, cpu_ns=900 * n)
              for name, n in counts.items()]
    result = dict(candidate=worker, size=size, count=128, seed=20261226 + trial * 10000 + size,
                  phases=phases, peak_rss_kib=512)
    return dict(candidate=candidate, size=size, trial=trial, warmup=trial == 0,
                result=result, verification={"verified": 128})


class Report(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.env = dict(sizes=[0, 4096, 65536, 1048576], trials=5, count=128, cpu=0,
                        kernel="test", device=dict(model="synthetic", logical=4096, bytes=4 << 30),
                        worker_sha256="synthetic", supervisor_sha256="synthetic")
        self.records = [dict(acceptance="passed", process_kills=5)]
        for size in self.env["sizes"]:
            for trial in range(6):
                order = ["leafstor", "filesystem"] if trial % 2 == 0 else ["filesystem", "leafstor"]
                self.records.extend(trial_record(c, size, trial) for c in order)
        (self.root / "COMPLETE").touch()

    def summarize(self):
        (self.root / "environment.json").write_text(json.dumps(self.env))
        (self.root / "results.jsonl").write_text("\n".join(map(json.dumps, self.records)))
        return report.summarize(self.root)

    def reject(self, reason):
        with self.assertRaisesRegex(ValueError, reason):
            self.summarize()
        for filename in ("summary.csv", "report.md"):
            self.assertFalse((self.root / filename).exists())

    def test_complete_pairs_exclude_warmups(self):
        self.assertTrue(self.summarize().is_file())
        with (self.root / "summary.csv").open() as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 140)
        self.assertEqual({int(r["trial"]) for r in rows}, {1, 2, 3, 4, 5})
        self.assertEqual(sum(int(r["operations"]) for r in rows), 46080)

    def test_mismatched_seed_in_last_pair(self):
        self.records[-1]["result"]["seed"] += 1
        self.reject("seed")

    def test_same_wrong_seed_in_both_candidates(self):
        for record in self.records[-2:]:
            record["result"]["seed"] = 123
        self.reject("seed")

    def test_wrong_worker_in_warmup(self):
        self.records[1]["result"]["candidate"] = "filesystem-atomic-fsync"
        self.reject("candidate")

    def test_measured_trial_marked_as_warmup(self):
        self.records[-1]["warmup"] = True
        self.reject("warmup")

    def test_unmarked_warmup(self):
        self.records[1]["warmup"] = False
        self.reject("warmup")

    def test_missing_warmup_flag(self):
        del self.records[-1]["warmup"]
        self.reject("warmup")

    def test_wrong_phase_size(self):
        self.records[-1]["result"]["phases"][0]["object_bytes"] = 0
        self.reject("size")

    def test_truncated_matrix_even_if_environment_agrees(self):
        last_size = self.env["sizes"].pop()
        self.records = [r for r in self.records if r.get("size") != last_size]
        self.reject("workload")

    def test_duplicate_replacing_one_candidate(self):
        self.records[-1] = self.records[-2]
        self.reject("duplicate")

    def test_missing_trial(self):
        self.records.pop()
        self.reject("missing")


if __name__ == "__main__":
    unittest.main()
