#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Two-way block/object interoperability using private disposable images."""
import fcntl
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile

if len(sys.argv) != 3:
    raise SystemExit("Usage: backend-compat.py BINARY_A BINARY_B")
binaries = [str(Path(p).resolve(strict=True)) for p in sys.argv[1:]]
size, reserve, block = 16 * 1024**2, 4 * 1024**2, 4096
sentinel = b"\xa5" * reserve


def direction(writer, reader):
    root = Path(tempfile.mkdtemp(prefix="leafstor-compat-"))
    image, manifest = root / "member.img", root / "fixture.manifest"
    member, uuid = secrets.token_hex(16), secrets.token_hex(16)
    try:
        with image.open("xb") as f:
            os.fchmod(f.fileno(), 0o600)
            os.posix_fallocate(f.fileno(), 0, size)
            f.write(sentinel)
            f.flush()
            os.fsync(f.fileno())
            st = os.fstat(f.fileno())

        def bind(object_mode):
            with manifest.open("w", encoding="ascii") as f:
                os.fchmod(f.fileno(), 0o600)
                kind = "OBJECT" if object_mode else "IMAGE"
                tail = f" {uuid}" if object_mode else ""
                f.write(f"LEAFSTOR-{kind}-1 {st.st_dev} {st.st_ino} {size} {member}{tail}\n")
                f.flush()
                os.fsync(f.fileno())

        def run(binary, *args, body=b"", expected=b"", code=0, identity=member):
            before = image.read_bytes() if code or args[0] in ("get", "verify") else None
            with tempfile.TemporaryDirectory(dir=root) as runtime:
                p = subprocess.run([binary, str(image), str(manifest), identity, *args],
                                   input=body, capture_output=True, timeout=90,
                                   env=dict(os.environ, XDG_RUNTIME_DIR=runtime))
            if p.returncode != code or (args[0] == "get" and p.stdout != expected):
                raise RuntimeError(f"{binary} {args}: exit={p.returncode}, expected={code}\n{p.stderr.decode(errors='replace')}")
            if before is not None and image.read_bytes() != before:
                raise RuntimeError("read or rejected binding changed image")
            if image.stat().st_size != size or image.read_bytes()[:reserve] != sentinel:
                raise RuntimeError("member reserve or length changed")

        bind(False)
        run(writer, "write")
        run(reader, "verify")
        expected = bytearray(sentinel + bytes(size - reserve))
        expected[reserve:reserve + block] = bytes((i + 17) % 251 for i in range(block))
        expected[-block:] = bytes((i + 93) % 251 for i in range(block))
        if image.read_bytes() != expected:
            raise RuntimeError("independent whole-member block oracle mismatch")
        # Explicitly reset only this script's disposable fixture for object mode.
        with image.open("r+b") as f:
            f.seek(reserve)
            f.write(bytes(size - reserve))
            f.flush()
            os.fsync(f.fileno())
        bind(True)
        run(writer, "init", uuid)
        run(writer, "create", uuid, "lab")
        key = b"logs//../\0object".hex()
        first = bytes(i % 251 for i in range(4097))
        replacement = bytes(255 - i % 251 for i in range(8193))
        run(writer, "put", uuid, "lab", key, str(len(first)), body=first)
        run(reader, "get", uuid, "lab", key, expected=first)
        run(reader, "put", uuid, "lab", key, str(len(replacement)), body=replacement)
        run(writer, "get", uuid, "lab", key, expected=replacement)
        for name, body in [(b"empty", b""), (b"large", bytes(range(256)) * 4096)]:
            run(reader, "put", uuid, "lab", name.hex(), str(len(body)), body=body)
            run(writer, "get", uuid, "lab", name.hex(), expected=body)
        wrong = ("0" if member[0] != "0" else "1") + member[1:]
        run(reader, "get", uuid, "lab", key, code=2, identity=wrong)
        with image.open("r+b") as held:
            fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
            run(reader, "get", uuid, "lab", key, code=2)
        print(f"PASS: {writer} -> {reader} -> {writer}: block/object reopen, replacement, empty/1 MiB, binding rejection")
    except BaseException:
        print(f"FAILED fixture preserved: {root}", file=sys.stderr)
        raise
    else:
        image.unlink()
        manifest.unlink()
        root.rmdir()


direction(*binaries)
direction(*reversed(binaries))
print("Image/process-restart compatibility only; physical power loss is not tested.")
