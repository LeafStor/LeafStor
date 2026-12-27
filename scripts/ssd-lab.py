#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Guarded, destructive, single-SSD experiment. Default command is read-only.

Hardware run requires a named namespace, exact serial/WWID/size, --destroy,
root in a private mount namespace, and an unprivileged prebuilt worker.
It replaces the selected namespace's partition table with ONE 1 GiB test
partition. It never selects a device automatically or binds a PCI driver.
"""
import argparse
import contextlib
import errno
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import signal
import stat
import struct
import subprocess
import tempfile
import time

SIZE = 1 << 30
RESERVE = 4 << 20
FLAGS = os.O_RDWR | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def read(path):
    return Path(path).read_text().strip()


def snapshot(name):
    require(re.fullmatch(r"nvme[0-9]+n[0-9]+", name), "only an explicit whole NVMe namespace is supported")
    p = Path("/sys/class/block") / name
    return dict(name=name, dev=read(p / "dev"), diskseq=int(read(p / "diskseq")),
                serial=read(p / "device/serial"), wwid=read(p / "wwid"),
                model=read(p / "device/model"), firmware=read(p / "device/firmware_rev"),
                bytes=int(read(p / "size")) * 512,
                logical=int(read(p / "queue/logical_block_size")),
                physical=int(read(p / "queue/physical_block_size")), ro=int(read(p / "ro")))


def expected_device(actual, serial, wwid, size):
    require(actual["serial"] == serial and actual["wwid"] == wwid and actual["bytes"] == size,
            "device identity/capacity mismatch; refusing all changes")
    require(actual["diskseq"] > 0 and actual["ro"] == 0, "read-only or invalid device instance")
    require(actual["logical"] in (512, 4096) and actual["physical"] <= 4096,
            "unsupported device sector geometry")
    require(actual["bytes"] > SIZE + (16 << 20), "device too small for bounded experiment")


class DeviceInUse(RuntimeError):
    """An observed raw-device user; a bounded wait may let it close normally."""


def expected_partition(parent, layout):
    require(len(layout) == 1, "expected exactly one disposable test partition")
    part = layout[0]
    require(part["name"] == parent + "p1" and part["parent"] == parent
            and part["start_bytes"] == 1 << 20 and part["bytes"] == SIZE,
            "partition layout differs from the disposable test layout")
    return part["dev"]


def resume_identity(previous, current):
    require(previous == current, "resume device identity/instance mismatch; stopped")


def unused(name, allow_partitions=True, own_fds=()):
    root = Path("/sys/class/block") / name
    children = [p.name for p in root.iterdir() if (p / "partition").exists()]
    require(allow_partitions or not children, "initial device has partitions; inspect it separately")
    devices = {read(Path("/sys/class/block") / n / "dev") for n in [name] + children}
    for n in [name] + children:
        require(not any((Path("/sys/class/block") / n / "holders").iterdir()), f"{n} has holders")
    # O_EXCL protects against mounts/other claims, but ordinary raw opens also
    # need checking. The operator must keep this device dedicated throughout.
    for line in Path("/proc/self/mountinfo").read_text().splitlines():
        require(line.split()[2] not in devices, "device or partition is mounted")
    for line in Path("/proc/swaps").read_text().splitlines()[1:]:
        p = Path(line.split()[0])
        m = p.stat()
        if stat.S_ISBLK(m.st_mode):
            require(f"{os.major(m.st_rdev)}:{os.minor(m.st_rdev)}" not in devices, "device used as swap")
    for proc in Path("/proc").iterdir():
        if not proc.name.isdigit():
            continue
        try:
            for fd in (proc / "fd").iterdir():
                if int(proc.name) == os.getpid() and int(fd.name) in own_fds:
                    continue
                try:
                    m = fd.stat()
                except FileNotFoundError:
                    continue  # descriptor closed during scan
                if stat.S_ISBLK(m.st_mode) and f"{os.major(m.st_rdev)}:{os.minor(m.st_rdev)}" in devices:
                    try:
                        comm = read(proc / "comm")
                    except FileNotFoundError:
                        comm = "exited during scan"
                    raise DeviceInUse(f"device is open by process {proc.name} ({comm!r}), fd {fd.name}")
        except FileNotFoundError:
            continue  # process exited during scan


def ioctl_u64(fd, code):
    return struct.unpack("=Q", fcntl.ioctl(fd, code, bytes(8)))[0]


class Device:
    def __init__(self, args, worker_owner):
        require(Path(args.device).parent == Path("/dev"), "use the literal /dev/nvmeNnN path")
        self.path = Path(args.device)
        self.initial = snapshot(self.path.name)
        expected_device(self.initial, args.serial, args.wwid, args.bytes)
        self.part = Path(str(self.path) + "p1")
        self.partdev = None
        self.worker_owner = worker_owner

    def unchanged(self):
        require(snapshot(self.path.name) == self.initial, "device instance changed; stopped")

    def wait_unused(self, own_fds=(), allow_partitions=True, timeout=20):
        deadline = time.monotonic() + timeout
        previous = None
        while True:
            self.unchanged()
            try:
                unused(self.path.name, allow_partitions=allow_partitions, own_fds=own_fds)
                return
            except DeviceInUse as error:
                if str(error) != previous:
                    print(f"Waiting for device user to close: {error}", flush=True)
                    previous = str(error)
                if time.monotonic() >= deadline:
                    raise DeviceInUse(f"device still in use after {timeout}s: {error}") from error
                time.sleep(0.2)

    def partition_layout(self):
        root = Path("/sys/class/block") / self.path.name
        layout = []
        for p in root.iterdir():
            if (p / "partition").exists():
                layout.append(dict(name=p.name, parent=p.resolve().parent.name,
                                   start_bytes=int(read(p / "start")) * 512,
                                   bytes=int(read(p / "size")) * 512,
                                   dev=os.makedev(*map(int, read(p / "dev").split(":")))))
        return layout

    def adopt_partition(self):
        self.unchanged()
        self.partdev = expected_partition(self.path.name, self.partition_layout())
        with self.claim(partition=True):
            pass

    @contextlib.contextmanager
    def claim(self, partition=False):
        # A whole-device claim is only for a fresh GPT. Keep the namespace
        # partition-free through every retry and the scan under O_EXCL.
        self.wait_unused(allow_partitions=partition)
        node = self.part if partition else self.path
        expected_size = SIZE if partition else self.initial["bytes"]
        p = Path("/sys/class/block") / node.name
        expected_rdev = os.makedev(*map(int, read(p / "dev").split(":")))
        if partition:
            require(expected_partition(self.path.name, self.partition_layout()) == self.partdev,
                    "partition layout or identity changed")
            require(self.partdev == expected_rdev, "partition identity changed")
            require(p.resolve().parent == (Path("/sys/class/block") / self.path.name).resolve(),
                    "partition parent mismatch")
            require(int(read(p / "start")) * 512 == 1 << 20, "partition offset changed")
        m = node.lstat()
        require(stat.S_ISBLK(m.st_mode) and m.st_rdev == expected_rdev, "unexpected device node")
        # SPDK AIO reopens /proc/self/fd/N as O_DIRECT. That reopen checks
        # inode permissions even for an inherited descriptor. Use a private
        # device-node alias; never chmod/chown the host's /dev node.
        with tempfile.TemporaryDirectory(prefix="leafstor-device-claim-") as temp:
            alias = Path(temp) / "member"
            os.mknod(alias, stat.S_IFBLK | 0o600, expected_rdev)
            if partition:
                os.chown(alias, self.worker_owner.st_uid, self.worker_owner.st_gid)
            fd = os.open(alias, FLAGS)
            try:
                yield from self._claimed(fd, node, expected_rdev, expected_size)
            finally:
                os.close(fd)

    def _claimed(self, fd, node, expected_rdev, expected_size):
        m = os.fstat(fd)
        require(stat.S_ISBLK(m.st_mode) and m.st_rdev == expected_rdev, "opened the wrong device")
        require(ioctl_u64(fd, 0x80081280) == self.initial["diskseq"], "descriptor instance mismatch")
        require(ioctl_u64(fd, 0x80081272) == expected_size, "descriptor size mismatch")
        # Recheck ordinary raw users while retaining the kernel exclusive claim.
        # Only our known claim descriptor is exempted from the scan.
        partition = node == self.part
        self.wait_unused(own_fds=(fd,), allow_partitions=partition)
        try:
            competing = os.open(node, FLAGS)
        except OSError as e:
            require(e.errno == errno.EBUSY, f"unexpected competing-open error: {e}")
        else:
            os.close(competing)
            raise RuntimeError("second exclusive block open succeeded")
        # The layout may have changed during the ownership scan. Check it
        # under the retained claim before handing out a writable descriptor.
        self.unchanged()
        layout = self.partition_layout()
        if partition:
            require(expected_partition(self.path.name, layout) == self.partdev,
                    "partition layout or identity changed")
        else:
            require(not layout, "initial device has partitions; inspect it separately")
        with os.fdopen(fd, "r+b", buffering=0, closefd=False) as f:
            yield f
        self.unchanged()

    def partition(self):
        with self.claim() as f:
            sectors = self.initial["logical"]
            table = f"label: gpt\nunit: sectors\n\nstart={ (1 << 20) // sectors }, size={ SIZE // sectors }, type=L\n"
            # Write through the retained exclusive descriptor. Never pass an
            # unverified alternate path to a formatter.
            subprocess.run(["/usr/sbin/sfdisk", "--no-reread", "--no-tell-kernel", "--wipe", "always",
                            "--wipe-partitions", "always", f"/proc/self/fd/{f.fileno()}"],
                           pass_fds=[f.fileno()], input=table.encode(), check=True)
            os.fsync(f.fileno())
        self.unchanged()
        subprocess.run(["/usr/sbin/blockdev", "--rereadpt", str(self.path)], check=True)
        for _ in range(100):
            if self.part.exists() and (Path("/sys/class/block") / self.part.name).exists():
                break
            time.sleep(0.05)
        self.adopt_partition()


def reset_raw(f, size):
    # Bounded writes, no discard and no global cache flushing. The whole test
    # partition is explicitly disposable. The member reserve gets a sentinel.
    zero = bytes(1 << 20)
    for off in range(0, size, len(zero)):
        data = b"\xa5" * len(zero) if off < RESERVE else zero
        require(os.pwrite(f.fileno(), data, off) == len(data), "short preparation write")
    os.fsync(f.fileno())
    os.posix_fadvise(f.fileno(), 0, size, os.POSIX_FADV_DONTNEED)


def copy_filesystem(template, f):
    # mkfs.xfs takes its own O_EXCL claim. Format a fresh regular-file template
    # instead, then copy it through our existing exclusive block descriptor.
    # The timed filesystem operates directly on the resulting SSD partition.
    with template.open("rb") as source:
        for off in range(0, SIZE, 1 << 20):
            data = source.read(1 << 20)
            require(len(data) == 1 << 20, "short filesystem template")
            require(os.pwrite(f.fileno(), data, off) == len(data), "short filesystem preparation")
    os.fsync(f.fileno())
    os.posix_fadvise(f.fileno(), 0, SIZE, os.POSIX_FADV_DONTNEED)


def pattern(size, seed):
    x = (seed + 0x9e3779b97f4a7c15) & ((1 << 64) - 1)
    out = bytearray()
    while len(out) < size:
        x ^= (x << 13) & ((1 << 64) - 1)
        x ^= x >> 7
        x ^= (x << 17) & ((1 << 64) - 1)
        out.extend(x.to_bytes(8, "little"))
    return bytes(out[:size])


class Runner:
    def __init__(self, worker, output, privileged):
        self.worker = Path(worker).resolve(strict=True)
        self.owner = self.worker.stat()
        require(stat.S_ISREG(self.owner.st_mode) and self.owner.st_uid != 0
                and self.owner.st_gid != 0 and not self.owner.st_mode & 0o6022,
                "worker must be an unprivileged user's non-setid executable")
        self.output = Path(output).resolve()
        self.output.mkdir(parents=True, exist_ok=False)
        self.privileged = privileged
        self.number = 0
        self.records = []
        require(0 in os.sched_getaffinity(0), "CPU 0 must be available for both candidates")

    def run(self, args, device=None, expected=b"", code=0, marker=None, parse=False):
        self.number += 1
        kw = dict(user=self.owner.st_uid, group=self.owner.st_gid, extra_groups=[]) if self.privileged else {}
        with tempfile.TemporaryDirectory(prefix="leafstor-runtime-") as runtime:
            if self.privileged:
                os.chown(runtime, self.owner.st_uid, self.owner.st_gid)
            with subprocess.Popen(["/usr/bin/taskset", "-c", "0", self.worker, *map(str, args)],
                                  stdin=device or subprocess.DEVNULL, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, cwd="/", start_new_session=True,
                                  env={"PATH": "/usr/bin:/bin", "XDG_RUNTIME_DIR": runtime}, **kw) as p:
                try:
                    stdout, stderr = p.communicate(timeout=300)
                except BaseException:
                    p.kill()
                    p.communicate()
                    raise
        (self.output / f"worker-{self.number:04d}.stderr.txt").write_bytes(stderr)
        require(p.returncode == code, f"worker {self.number} {args[-4:]} exit={p.returncode}, expected={code}: {stderr.decode(errors='replace')[-3000:]}")
        if marker:
            require(marker.encode() in stderr.splitlines(), f"missing checkpoint: {marker}")
        if not parse:
            require(stdout == expected, f"worker {self.number}: byte-for-byte oracle mismatch")
        return json.loads(stdout) if parse else None

    def save(self, record):
        self.records.append(record)
        with (self.output / "results.jsonl").open("a") as f:
            f.write(json.dumps(record) + "\n")
            f.flush()
            os.fsync(f.fileno())


def acceptance(run):
    first = bytes(i % 251 for i in range(4097))
    replacement = bytes(255 - i % 251 for i in range(8193))
    run("init"); run("create"); run("first"); run("get", expected=first)
    run("miss", code=3)
    for cut in ["private", "prepared"]:
        run("replace", cut, code=-signal.SIGKILL, marker=f"cut={cut} flushes={1 if cut == 'private' else 2}")
        run("get", expected=first)
    # The submitted direct write has completed at this process-only cut. The
    # running device/kernel preserves it; this is not a power-loss assertion.
    run("replace", "slot", code=-signal.SIGKILL, marker="cut=slot flushes=2")
    run("get", expected=replacement)
    run("first", "durable", code=-signal.SIGKILL, marker="cut=durable flushes=3")
    run("get", expected=first)
    run("replace", "ack", code=-signal.SIGKILL, marker="cut=ack flushes=3")
    run("get", expected=replacement); run("get", expected=replacement)
    run("empty"); run("large")
    run("get-empty"); run("get-large", expected=pattern(1048576, 99))
    run("get", expected=replacement)
    print("PASS: fresh-process original/replacement/empty/1MiB and five SIGKILL boundaries", flush=True)


def member_id(node, sequence):
    d = node.stat().st_rdev
    return struct.pack("<IIQ", os.major(d), os.minor(d), sequence).hex()


def smart(device):
    p = subprocess.run(["/usr/sbin/nvme", "smart-log", str(device), "-o", "json"], capture_output=True)
    require(p.returncode == 0, "cannot capture NVMe health/temperature")
    return json.loads(p.stdout)


@contextlib.contextmanager
def mount_workspace():
    temp = Path(tempfile.mkdtemp(prefix="leafstor-ssd-mount-"))
    try:
        yield temp
    finally:
        if os.path.ismount(temp / "xfs"):
            print(f"Unmount failed; retaining workspace without traversing it: {temp}", flush=True)
        else:
            shutil.rmtree(temp)


def hardware(args):
    require(args.destroy, "--destroy is required; no changes made")
    require(os.geteuid() == 0, "run through sudo as documented")
    require(os.stat("/proc/self/ns/mnt").st_ino != os.stat("/proc/1/ns/mnt").st_ino,
            "run inside unshare --mount --propagation private")
    subprocess.run(["/usr/bin/mount", "--make-rprivate", "/"], check=True)
    for executable in ["/usr/sbin/sfdisk", "/usr/sbin/blockdev", "/usr/sbin/mkfs.xfs",
                       "/usr/sbin/nvme", "/usr/bin/mount", "/usr/bin/umount", "/usr/bin/taskset"]:
        require(os.access(executable, os.X_OK), f"missing prerequisite: {executable}")
    runner = Runner(args.worker, args.output, True)
    device = Device(args, runner.owner)
    resume = None
    if args.resume_from:
        previous = Path(args.resume_from).resolve(strict=True)
        require(not (previous / "COMPLETE").exists(), "cannot resume a completed experiment")
        evidence = (previous / "environment.json").read_bytes()
        resume_identity(json.loads(evidence)["device"], device.initial)
        device.adopt_partition()
        resume = dict(previous_results=str(previous), environment_sha256=hashlib.sha256(evidence).hexdigest())
    # Refusal path must work before any device changes. Probe has no block fd.
    runner.run(["raw", "01" * 16, str(SIZE), "02" * 16, "init"], code=1,
               marker="expected an inherited exclusive block descriptor")
    environment = dict(device=device.initial, kernel=os.uname().release,
                       worker=str(runner.worker), worker_mtime_ns=runner.owner.st_mtime_ns,
                       worker_sha256=hashlib.sha256(runner.worker.read_bytes()).hexdigest(),
                       supervisor_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                       cpu=0, cpuinfo=Path("/proc/cpuinfo").read_text().split("\n\n")[0],
                       trials=args.trials, sizes=[0,4096,65536,1048576], count=128,
                       smart_before=smart(device.path), resume=resume)
    (runner.output / "environment.json").write_text(json.dumps(environment, indent=2))
    with mount_workspace() as temp:
        os.chmod(temp, 0o711)
        mountpoint = Path(temp) / "xfs"
        mountpoint.mkdir()
        template = Path(temp) / "baseline.img"
        with template.open("xb") as f:
            os.fchmod(f.fileno(), 0o600)
            f.truncate(SIZE)
        formatted = subprocess.run(["/usr/sbin/mkfs.xfs", "-f", "-K", "-s",
                                    f"size={device.initial['logical']}", str(template)],
                                   check=True, capture_output=True)
        (runner.output / "mkfs.txt").write_bytes(formatted.stdout + formatted.stderr)
        if not resume:
            device.partition()
        environment["partition"] = device.partition_layout()
        (runner.output / "environment.json").write_text(json.dumps(environment, indent=2))
        uuid = secrets.token_hex(16)
        prefix = ["raw", member_id(device.part, device.initial["diskseq"]), str(SIZE), uuid]
        with device.claim(partition=True) as f:
            reset_raw(f, SIZE)
            def run(*op, **kw):
                device.unchanged()
                result = runner.run(prefix + list(op), device=f, **kw)
                require(os.pread(f.fileno(), RESERVE, 0) == b"\xa5" * RESERVE, "member reserve changed")
                return result
            acceptance(run)
        # Hardware correctness gates every performance trial.
        runner.save({"acceptance": "passed", "process_kills": 5})
        for size in environment["sizes"]:
            for trial in range(args.trials + 1):  # trial zero is recorded warm-up
                seed = 20261226 + trial * 10000 + size
                order = ["leafstor", "filesystem"] if trial % 2 == 0 else ["filesystem", "leafstor"]
                for candidate in order:
                    device.unchanged()
                    health = smart(device.path)
                    start = time.monotonic_ns()
                    if candidate == "leafstor":
                        with device.claim(partition=True) as f:
                            reset_raw(f, SIZE)
                            prepared_ns = time.monotonic_ns() - start
                            before = read(Path("/sys/class/block") / device.path.name / "stat")
                            result = runner.run(prefix + ["bench", size, 128, seed], device=f, parse=True)
                            after = read(Path("/sys/class/block") / device.path.name / "stat")
                            verified = runner.run(prefix + ["bench-verify", size, 128, seed], device=f, parse=True)
                            require(os.pread(f.fileno(), RESERVE, 0) == b"\xa5" * RESERVE, "reserve changed")
                    else:
                        with device.claim(partition=True) as f:
                            copy_filesystem(template, f)
                        device.unchanged()
                        try:
                            subprocess.run(["/usr/bin/mount", "-t", "xfs", "-o", "noatime,nodev,nosuid,noexec",
                                            str(device.part), str(mountpoint)], check=True)
                            require(mountpoint.stat().st_dev == device.partdev, "mounted wrong filesystem")
                            directory = mountpoint / "objects"
                            directory.mkdir(mode=0o700)
                            os.chown(directory, runner.owner.st_uid, runner.owner.st_gid)
                            prepared_ns = time.monotonic_ns() - start
                            before = read(Path("/sys/class/block") / device.path.name / "stat")
                            result = runner.run(["fs", directory, "bench", size, 128, seed], parse=True)
                            after = read(Path("/sys/class/block") / device.path.name / "stat")
                            verified = runner.run(["fs", directory, "verify", size, 128, seed], parse=True)
                            device.unchanged()
                        finally:
                            # Do not force or lazy-unmount. A failure stops the experiment.
                            if os.path.ismount(mountpoint):
                                subprocess.run(["/usr/bin/umount", str(mountpoint)], check=True)
                    require(verified["verified"] == 128, "incomplete verification")
                    runner.save(dict(candidate=candidate, trial=trial, warmup=trial == 0, size=size,
                                     prepare_ns=prepared_ns, smart_before=health, result=result,
                                     verification=verified, disk_stat_before=before, disk_stat_after=after))
                    print(f"PASS {candidate} size={size} trial={trial} verified=128", flush=True)
    device.unchanged()
    environment["smart_after"] = smart(device.path)
    (runner.output / "environment.json").write_text(json.dumps(environment, indent=2))
    (runner.output / "COMPLETE").write_text("All correctness gates and measured trials passed.\n")
    # Keep logs readable by the worker owner; no recursive traversal of input paths.
    for p in [runner.output] + list(runner.output.iterdir()):
        os.chown(p, runner.owner.st_uid, runner.owner.st_gid)
    print(f"COMPLETE: {runner.output}; selected SSD retains the disposable GPT/test partition", flush=True)


def self_test(args):
    runner = Runner(args.worker, args.output, False)
    with tempfile.TemporaryDirectory(prefix="leafstor-lab-selftest-") as temp:
        root = Path(temp)
        image, manifest = root / "member.img", root / "fixture.manifest"
        member, uuid = secrets.token_hex(16), secrets.token_hex(16)
        with image.open("x+b") as f:
            os.fchmod(f.fileno(), 0o600)
            os.posix_fallocate(f.fileno(), 0, 16 << 20)
            reset_raw(f, 16 << 20)
            m = os.fstat(f.fileno())
        manifest.write_text(f"LEAFSTOR-OBJECT-1 {m.st_dev} {m.st_ino} {m.st_size} {member} {uuid}\n")
        manifest.chmod(0o600)
        prefix = ["image", image, manifest, member, uuid]
        def run(*op, **kw):
            result = runner.run(prefix + list(op), **kw)
            with image.open("rb") as f:
                require(f.read(RESERVE) == b"\xa5" * RESERVE, "image reserve changed")
            return result
        acceptance(run)
        for size, n in [(0,8),(4096,8),(65536,8),(1048576,2)]:
            with image.open("r+b") as f:
                reset_raw(f, 16 << 20)
            result = runner.run(prefix + ["bench", size, n, 123], parse=True)
            require(runner.run(prefix + ["bench-verify", size, n, 123], parse=True)["verified"] == n,
                    "image benchmark verification failed")
            runner.save(result)
            directory = root / f"objects-{size}"
            directory.mkdir(mode=0o700)
            runner.save(runner.run(["fs", directory, "bench", size, n, 123], parse=True))
            require(runner.run(["fs", directory, "verify", size, n, 123], parse=True)["verified"] == n,
                    "filesystem benchmark verification failed")
        runner.run(["raw", "01" * 16, SIZE, "02" * 16, "init"], code=1,
                   marker="expected an inherited exclusive block descriptor")
    (runner.output / "COMPLETE").write_text("Disposable-image and filesystem harness self-test passed; no hardware evidence.\n")
    print(f"PASS self-test: {runner.output}; no hardware was accessed", flush=True)


def main():
    def interrupted(signum, frame):
        raise KeyboardInterrupt(f"signal {signum}; stopping owned worker and unmounting")
    signal.signal(signal.SIGTERM, interrupted)
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("inspect")
    for command in ["self-test", "run"]:
        p = commands.add_parser(command)
        p.add_argument("--worker", required=True)
        p.add_argument("--output", required=True, help="new results directory; must not already exist")
        if command == "run":
            p.add_argument("--device", required=True)
            p.add_argument("--serial", required=True)
            p.add_argument("--wwid", required=True)
            p.add_argument("--bytes", type=int, required=True)
            p.add_argument("--destroy", action="store_true")
            p.add_argument("--resume-from", help="reuse the exact test partition from an incomplete run; preserve old logs")
            p.add_argument("--trials", type=int, default=5, choices=range(5, 11))
    args = parser.parse_args()
    if args.command == "inspect":
        print(json.dumps([snapshot(p.name) for p in sorted(Path("/sys/class/block").glob("nvme*n*"))
                          if re.fullmatch(r"nvme[0-9]+n[0-9]+", p.name)], indent=2))
    elif args.command == "self-test":
        self_test(args)
    else:
        hardware(args)


if __name__ == "__main__":
    main()
