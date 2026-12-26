#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Opt-in M1 process-restart check on exactly one newly allocated Linux zram."""
import errno
import fcntl
import os
from pathlib import Path
import secrets
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import time

CONTROL = Path("/sys/class/zram-control")
SIZE = 16 * 1024**2
RESERVE = 4 * 1024**2
FLAGS = os.O_RDWR | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def check_unused(disk):
    dev = (disk / "dev").read_text().strip()
    require(not any((disk / "holders").iterdir()), "device has holders")
    for line in Path("/proc/self/mountinfo").read_text().splitlines():
        require(line.split()[2] != dev, "device mounted")
    for line in Path("/proc/swaps").read_text().splitlines()[1:]:
        require(line.split()[0] != f"/dev/{disk.name}", "device used as swap")
    backing = disk / "backing_dev"
    require(not backing.exists() or backing.read_text().strip() == "none", "unexpected backing")


def exercise(disk, sequence, worker, manifest):
    node = Path("/dev") / disk.name
    major, minor = map(int, (disk / "dev").read_text().split(":"))
    member = struct.pack("<IIQ", major, minor, sequence).hex()
    uuid = secrets.token_hex(16)
    manifest.write_text(f"{member} {uuid} {SIZE}\n", encoding="ascii")
    for _ in range(100):
        if node.exists():
            break
        time.sleep(0.02)

    def claim():
        require(int((disk / "diskseq").read_text()) == sequence, "device instance changed")
        check_unused(disk)
        entry = node.lstat()
        require(stat.S_ISBLK(entry.st_mode) and entry.st_rdev == os.makedev(major, minor),
                "node changed")
        fd = os.open(node, FLAGS)
        try:
            info = os.fstat(fd)
            require(stat.S_ISBLK(info.st_mode) and info.st_rdev == os.makedev(major, minor),
                    "opened the wrong device")
            # Linux 64-bit BLKGETDISKSEQ and BLKGETSIZE64 on the claimed descriptor.
            actual, = struct.unpack("=Q", fcntl.ioctl(fd, 0x80081280, bytes(8)))
            size, = struct.unpack("=Q", fcntl.ioctl(fd, 0x80081272, bytes(8)))
            require((actual, size) == (sequence, SIZE), "identity or size mismatch")
            return os.fdopen(fd, "r+b", buffering=0)
        except BaseException:
            os.close(fd)
            raise

    with claim() as device:
        try:
            competing = os.open(node, FLAGS)
        except OSError as e:
            if e.errno != errno.EBUSY:
                raise
        else:
            os.close(competing)
            raise RuntimeError("second exclusive open succeeded")
        require(device.read(SIZE) == bytes(SIZE), "device is not blank")
        os.fsync(device.fileno())
        sectors = [(disk / "queue" / f"{field}_block_size").read_text().strip()
                   for field in ("logical", "physical")]
        print(f"Claimed fresh {disk.name}, {SIZE} bytes, sectors {sectors}, competing open busy")

    def run(op, generation, expected=b"", cut="none", code=0):
        require(manifest.read_text().split() == [member, uuid, str(SIZE)], "manifest changed")
        with claim() as device:
            result = worker(device, member, uuid, op, cut)
            require(os.pread(device.fileno(), RESERVE, 0) == bytes(RESERVE), "reserve changed")
        stderr = result.stderr.decode(errors="replace")
        if cut != "none":
            code = -signal.SIGKILL
            count = {"private": 1, "prepared": 2, "slot": 2, "durable": 3, "ack": 3}[cut]
            line = f"cut={cut} flushes={count}"
        else:
            count = 2 if op == "init" else 0 if op.startswith("get") or op == "miss" else 3
            line = f"generation={generation} flushes={count} read_only=false"
        require(result.returncode == code and line in stderr.splitlines(),
                f"{op}/{cut} exit={result.returncode}, expected {code} and {line}, got {stderr}")
        require(result.stdout == expected, f"{op}/{cut} returned unexpected bytes")
        print(f"PASS {op} {line} bytes={len(result.stdout)}")

    first = bytes(i % 251 for i in range(4097))
    replacement = bytes(255 - i % 251 for i in range(8193))
    run("init", 1)
    run("create", 2)
    run("first", 3)
    run("get", 3, first)
    run("miss", 3, code=3)
    for point in ("private", "prepared"):
        run("replace", 3, cut=point)
        run("get", 3, first)
    # SIGKILL retains the completed slot write in the Linux cache. This
    # specific process restart expects the new view even before flush 2.
    run("replace", 3, cut="slot")
    run("get", 4, replacement)
    run("first", 4, cut="durable")
    run("get", 5, first)
    run("replace", 5, cut="ack")
    run("get", 6, replacement)
    run("get", 6, replacement)
    run("empty", 7)
    run("large", 8)
    run("get-empty", 8)
    run("get-large", 8, bytes(range(256)) * 4096)
    run("get", 8, replacement)
    run("first", 9)
    run("get", 9, first)
    run("replace", 10)
    run("get", 10, replacement)


def main():
    if len(sys.argv) != 3 or sys.argv[1] != "--new-16m-zram":
        raise SystemExit("Usage: m1-zram.py --new-16m-zram PATH_TO_BUILT_WORKER")
    require(os.geteuid() == 0 and struct.calcsize("P") == 8, "requires 64-bit Linux root")
    binary = Path(sys.argv[2]).resolve(strict=True)
    owner = binary.stat()
    require(stat.S_ISREG(owner.st_mode) and owner.st_uid != 0 and owner.st_gid != 0
            and not owner.st_mode & 0o6022,
            "use an unprivileged user's non-setid worker")

    def worker(device, *args):
        return subprocess.run([binary, *args], stdin=device, capture_output=True, timeout=60,
                              user=owner.st_uid, group=owner.st_gid, extra_groups=[], cwd="/",
                              env={"PATH": "/usr/bin:/bin"})

    # Check the worker before allocating anything. Never pass root to it.
    probe = worker(subprocess.DEVNULL, "01" * 16, "02" * 16, "init", "none")
    require(probe.returncode == 1 and b"expected an inherited zram" in probe.stderr,
            "worker failed its descriptor check")
    if not CONTROL.exists():
        subprocess.run(["/usr/sbin/modprobe", "zram", "num_devices=0"], check=True)
    # Reading hot_add creates a new instance. Never select an existing device.
    number = int((CONTROL / "hot_add").read_text())
    disk = Path(f"/sys/devices/virtual/block/zram{number}")
    inode = disk.stat().st_ino
    sequence = int((disk / "diskseq").read_text())
    try:
        require(sequence > 0 and int((disk / "disksize").read_text()) == 0, "unexpected new disk")
        check_unused(disk)
        (disk / "disksize").write_text(str(SIZE))
        with tempfile.TemporaryDirectory(prefix="leafstor-m1-", dir="/tmp") as tmp:
            exercise(disk, sequence, worker, Path(tmp) / "member.manifest")
    finally:
        require(disk.stat().st_ino == inode and int((disk / "diskseq").read_text()) == sequence,
                "device changed, refusing removal")
        check_unused(disk)
        (CONTROL / "hot_remove").write_text(str(number))
        require(not disk.exists(), "zram removal unconfirmed")
        print(f"Removed {disk.name}")


if __name__ == "__main__":
    main()
