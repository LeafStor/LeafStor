#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
repo_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
binary=${1:-"$repo_dir/target/debug/leafstor-spdk-image"}
if [[ $# -gt 1 || $(uname -s) != Linux || ! -x $binary ]]; then
    echo "Usage: bash scripts/spdk-smoke.sh [PATH_TO_BUILT_LINUX_BINARY]" >&2
    exit 2
fi

python3 - "$binary" <<'PY'
# SPDX-License-Identifier: Apache-2.0
import fcntl
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve(strict=True))
directory = Path(tempfile.mkdtemp(prefix="leafstor-spdk-"))
image = directory / "member.img"
manifest = directory / "fixture.manifest"
identity = secrets.token_hex(16)
size, reserve, block = 16 * 1024 * 1024, 4 * 1024 * 1024, 4096
print(f"Disposable fixture: {directory}", flush=True)

def run(mode, expected=0, identity_arg=identity):
    # Give each DPDK process a private runtime directory.
    with tempfile.TemporaryDirectory(dir=directory) as runtime:
        result = subprocess.run([binary, str(image), str(manifest), identity_arg, mode],
                                env=dict(os.environ, XDG_RUNTIME_DIR=runtime),
                                check=False, timeout=60)
    if result.returncode != expected:
        raise RuntimeError(f"{mode}: expected exit {expected}, got {result.returncode}")

try:
    fd = os.open(image, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        os.posix_fallocate(fd, 0, size)
        sentinel = bytes([0xA5]) * reserve
        with os.fdopen(os.dup(fd), "r+b", buffering=0) as target:
            if target.write(sentinel) != len(sentinel):
                raise RuntimeError("short sentinel setup write")
        os.fsync(fd)
        st = os.fstat(fd)
    finally:
        os.close(fd)
    manifest_fd = os.open(manifest, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    with os.fdopen(manifest_fd, "w", encoding="ascii") as output:
        output.write(f"LEAFSTOR-IMAGE-1 {st.st_dev} {st.st_ino} {st.st_size} {identity}\n")
        output.flush()
        os.fsync(output.fileno())

    baseline = image.read_bytes()
    if baseline != sentinel + bytes(size - reserve):
        raise RuntimeError("new fixture is not the expected sentinel plus zeroed volume")
    wrong_id = ("0" if identity[0] != "0" else "1") + identity[1:]
    run("write", expected=2, identity_arg=wrong_id)
    with image.open("r+b", buffering=0) as held:
        fcntl.flock(held, fcntl.LOCK_EX | fcntl.LOCK_NB)
        run("write", expected=2)
    if image.read_bytes() != baseline:
        raise RuntimeError("rejected identity/ownership changed the image")

    # This model is independent of the adapter and compares the WHOLE member.
    expected_image = bytearray(baseline)
    expected_image[reserve:reserve + block] = bytes((i + 17) % 251 for i in range(block))
    last = size - block
    expected_image[last:size] = bytes((i + 93) % 251 for i in range(block))
    run("write")
    if image.read_bytes() != expected_image:
        raise RuntimeError("full-member oracle mismatch after flushed write")
    run("verify")  # New process: no surviving SPDK/cache/volume state.
    if image.read_bytes() != expected_image:
        raise RuntimeError("read-only verification changed the image")
    print(f"Backend executable: {binary}")
    print("PASS: image first/last block, range rejection, identity, busy lock,")
    print("      flush + new-process reopen, and independent whole-member comparison.")
    print("This is an image/process-restart test, not hardware or power-loss acceptance.")
except BaseException:
    print(f"FAILED: fixture preserved at {directory}", file=sys.stderr)
    raise
else:
    # Only these two files created in our private directory are removed.
    image.unlink()
    manifest.unlink()
    directory.rmdir()
PY
