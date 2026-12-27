#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare two release lab workers with 4 KiB objects on disposable files."""
import argparse
import csv
import os
from pathlib import Path
import runpy
import secrets
import sys
import tempfile

lab = runpy.run_path(str(Path(__file__).with_name("ssd-lab.py")))
SIZE = 4096
KEYS = 64  # Three versions plus retired metadata must fit in the 12 MiB volume.


def trial(writer, reader, seed):
    with tempfile.TemporaryDirectory(prefix="leafstor-crc-") as temp:
        root = Path(temp)
        image = root / "member.img"
        manifest = root / "fixture.manifest"
        member, uuid = secrets.token_hex(16), secrets.token_hex(16)
        with image.open("x+b") as f:
            os.fchmod(f.fileno(), 0o600)
            os.posix_fallocate(f.fileno(), 0, 16 << 20)
            lab["reset_raw"](f, 16 << 20)
            st = os.fstat(f.fileno())
        manifest.write_text(f"LEAFSTOR-OBJECT-1 {st.st_dev} {st.st_ino} {st.st_size} {member} {uuid}\n")
        manifest.chmod(0o600)
        directory = root / "objects"
        directory.mkdir(mode=0o700)
        for candidate, prefix, verify in [
                ("leafstor-spdk-aio", ["image", image, manifest, member, uuid], "bench-verify"),
                ("filesystem-atomic-fsync", ["fs", directory], "verify")]:
            result = writer.run(prefix + ["bench", SIZE, KEYS, seed], parse=True)
            checked = reader.run(prefix + [verify, SIZE, KEYS, seed], parse=True)
            if (result["candidate"], result["size"], result["count"], result["seed"],
                    checked["verified"]) != (candidate, SIZE, KEYS, seed, KEYS):
                raise ValueError("worker result or verification mismatch")
            expected = {"create": KEYS, "overwrite": 2 * KEYS, "get-direct": 4 * KEYS}
            if candidate == "filesystem-atomic-fsync":
                expected["get-warm"] = 4 * KEYS
            for phase in result["phases"]:
                if (phase["object_bytes"] != SIZE or expected.pop(phase["phase"]) != phase["operations"]
                        or phase["service_ns"] != sum(phase["latency_ns"])):
                    raise ValueError("worker phase mismatch")
                yield [candidate, phase["phase"], phase["operations"], phase["service_ns"], phase["cpu_ns"]]
            if expected:
                raise ValueError("missing worker phase")
        with image.open("rb") as f:
            if f.read(lab["RESERVE"]) != b"\xa5" * lab["RESERVE"]:
                raise ValueError("image reserve changed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    args = parser.parse_args()
    if os.geteuid() == 0:
        parser.error("run as the ordinary build owner")
    if args.before.samefile(args.after):
        parser.error("supply distinct baseline and candidate workers")
    with tempfile.TemporaryDirectory(prefix="leafstor-crc-logs-") as tmp:
        runners = [lab["Runner"](path, Path(tmp) / name, False)
                   for name, path in [("old", args.before), ("new", args.after)]]
        rows = []
        for i in range(7):  # Pair zero warms up both workers.
            for index in ([0, 1] if i % 2 else [1, 0]):
                for row in trial(runners[index], runners[1 - index], 20261227 + i):
                    rows.append([i, ("old", "new")[index], *row])
        output = csv.writer(sys.stdout, lineterminator="\n")
        output.writerow(["trial", "version", "candidate", "phase", "operations", "service_ns", "cpu_ns"])
        output.writerows(rows)


if __name__ == "__main__":
    main()
