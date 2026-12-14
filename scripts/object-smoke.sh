#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
repo_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
binary=${1:-"$repo_dir/target/debug/leafstor-spdk-image"}
if [[ $# -gt 1 || $(uname -s) != Linux || ! -x $binary ]]; then
    echo "Usage: bash scripts/object-smoke.sh [PATH_TO_BUILT_LINUX_BINARY]" >&2
    exit 2
fi

python3 - "$binary" <<'PY'
# SPDX-License-Identifier: Apache-2.0
"""A fresh process per request, with a separate decoder for the M1 fixture."""
import os
from pathlib import Path
import secrets
import struct
import subprocess
import sys
import tempfile

if not __debug__:
    raise RuntimeError("This test requires Python assertions")
binary = str(Path(sys.argv[1]).resolve(strict=True))
root = Path(tempfile.mkdtemp(prefix="leafstor-object-"))
image = root / "member.img"
manifest = root / "fixture.manifest"
member_id, uuid = secrets.token_hex(16), secrets.token_hex(16)
block, reserve, size = 4096, 4 * 1024**2, 16 * 1024**2
capacity = (size - reserve) // block
sentinel = b"\xa5" * reserve
key = b"logs/2026/a.bin"
print(f"Disposable fixture: {root}", flush=True)


def run(op, *args, body=b"", output=b"", code=0, volume=uuid, generation=None):
    """Check GET bytes and require every read or rejection to preserve the image."""
    before = image.read_bytes() if op == "get" or code else None
    cmd = [binary, str(image), str(manifest), member_id, op, volume, *args]
    with tempfile.TemporaryDirectory(dir=root) as runtime:
        result = subprocess.run(cmd, env=dict(os.environ, XDG_RUNTIME_DIR=runtime),
                                input=body, capture_output=True, timeout=90)
    if result.returncode != code:
        sys.stderr.buffer.write(result.stderr)
        raise RuntimeError(f"{op}: expected exit {code}, got {result.returncode}")
    if op == "get":
        assert result.stdout == output, "GET content mismatch or output on failure"
    if before is not None:
        assert image.read_bytes() == before, "GET or rejected operation mutated image"
    if generation is not None:
        count = len(output) if op == "get" else len(body)
        line = f"LeafStor object generation={generation} bytes={count} read_only=0"
        assert line.encode() in result.stderr.splitlines(), result.stderr


# The reference checksum and disk parser are independent of LeafStor's codec.
table = []
for byte in range(256):
    crc = byte
    for _ in range(8):
        crc = (crc >> 1) ^ (0x82f63b78 if crc & 1 else 0)
    table.append(crc)


def crc32c(data):
    crc = 0xffffffff
    for byte in data:
        crc = table[(crc ^ byte) & 255] ^ (crc >> 8)
    return crc ^ 0xffffffff


def unpack(fmt, data, offset):
    return struct.unpack_from("<" + fmt, data, offset)


def checksum(data, pos):
    stored, = unpack("I", data, pos)
    assert stored == crc32c(data[:pos] + bytes(4) + data[pos + 4:])
    return stored


# The test has one bucket and a single leaf. Each commit writes a fresh
# catalog, a fresh leaf when present, and at most one new direct extent.
objects = {}
protected = [set(), set()]


def commit(op, generation, name=None, body=b""):
    before = image.read_bytes()
    args = [] if op == "init" else ["lab"]
    if op == "put":
        args.extend([name.hex(), str(len(body))])
        objects[name] = body
    run(op, *args, body=body, generation=generation)
    member = image.read_bytes()
    assert len(member) == size and member[:reserve] == sentinel
    volume = member[reserve:]
    assert volume[2 * block:4 * block] == bytes(2 * block)
    active = (generation - 1) % 2
    anchors = [volume[:block], volume[block:2 * block]]
    if generation == 1:
        assert anchors[0] == anchors[1]
    for i, slot in enumerate(anchors):
        checksum(slot, 68)
        assert unpack("8sHHI", slot, 0) == (b"LEAFSTOR", 1, 80, 0)
        assert slot[16:32] == bytes.fromhex(uuid)
        expected = generation if i == active else max(1, generation - 1)
        assert unpack("QQ", slot, 32) == (capacity, expected)
        assert unpack("II", slot, 60) == (block, 4 * block)

    # Track actual referenced ranges instead of predicting allocator choices.
    used, fresh = set(), set()
    written_lba = None

    def extent(lba, blocks, new):
        assert 4 <= lba and lba + blocks <= capacity
        run_blocks = set(range(lba, lba + blocks))
        assert used.isdisjoint(run_blocks)
        used.update(run_blocks)
        if new:
            fresh.update(run_blocks)
        return volume[lba * block:(lba + blocks) * block]

    def page(lba, kind, owner, count):
        assert lba % 4 == 0
        data = extent(lba, 4, True)
        assert unpack("4sHBBQQQH", data, 0) == (
            b"LSPG", 1, kind, 0, lba, generation, owner, count)
        assert data[56:72] == bytes.fromhex(uuid)
        return data, checksum(data, 40)

    catalog_lba, catalog_crc = unpack("QI", anchors[active], 48)
    catalog, stored_crc = page(catalog_lba, 1, 0, int(generation > 1))
    assert stored_crc == catalog_crc
    if generation > 1:
        bucket, leaf_lba, length = unpack("QQB", catalog, 128)
        assert bucket == 1 and length == 3 and catalog[145:148] == b"lab"
        leaf, _ = page(leaf_lba, 3, bucket, len(objects))
        prefix_len, = unpack("H", leaf, 34)
        prefix = leaf[128:128 + prefix_len]
        keys = sorted(objects)
        common = keys[0] if keys else b""
        while common and not keys[-1].startswith(common):
            common = common[:-1]
        assert prefix == common
        for i, expected_key in enumerate(keys):
            offset, cell_len = unpack("HH", leaf, 128 + prefix_len + 4 * i)
            suffix_len, mode = unpack("HB", leaf, offset)
            assert cell_len == 64 + suffix_len
            assert prefix + leaf[offset + 64:offset + cell_len] == expected_key
            value = objects[expected_key]
            assert unpack("Q", leaf, offset + 8) == (len(value),)
            lba, nbytes, crc = unpack("QII", leaf, offset + 40)
            if value:
                assert mode == 1 and nbytes == len(value) and crc == crc32c(value)
                blocks = (nbytes + block - 1) // block
                data = extent(lba, blocks, expected_key == name)
                assert data == value.ljust(blocks * block, b"\0")
                if expected_key == name:
                    written_lba = lba
            else:
                assert (mode, lba, nbytes, crc) == (0, 0, 0, 0)

    assert fresh.isdisjoint(protected[0] | protected[1]), "overwrote a protected run"
    protected[active] = used
    if generation == 1:
        protected[1] = used
    allowed = fresh | ({0, 1} if generation == 1 else {active})
    for i in range(capacity):
        if i not in allowed:
            start = reserve + i * block
            assert member[start:start + block] == before[start:start + block], i
    print(f"PASS: {op}, generation {generation}, {len(body)} bytes, independent disk check")
    if written_lba is not None:
        print(f"      Volume LBAs: catalog {catalog_lba}, leaf {leaf_lba}, "
              f"payload {written_lba} ({(len(body) + block - 1) // block} blocks)")
    return written_lba


try:
    assert crc32c(b"123456789") == 0xe3069283
    with image.open("xb") as file:
        os.fchmod(file.fileno(), 0o600)
        os.posix_fallocate(file.fileno(), 0, size)
        if file.write(sentinel) != reserve:
            raise RuntimeError("short reserve write")
        file.flush()
        os.fsync(file.fileno())
        st = os.fstat(file.fileno())

    def bind(volume):
        with manifest.open("w", encoding="ascii") as file:
            os.fchmod(file.fileno(), 0o600)
            file.write(f"LEAFSTOR-OBJECT-1 {st.st_dev} {st.st_ino} {size} {member_id} {volume}\n")
            file.flush()
            os.fsync(file.fileno())

    bind(uuid)
    run("get", "lab", key.hex(), code=6)  # Opening a blank volume never initializes it.
    commit("init", 1)
    run("init", code=5)
    wrong_uuid = ("0" if uuid[0] != "0" else "1") + uuid[1:]
    run("create", "lab", volume=wrong_uuid, code=2)
    bind(wrong_uuid)
    run("create", "lab", volume=wrong_uuid, code=4)
    bind(uuid)
    commit("create", 2)
    first = bytes(i % 251 for i in range(4097))
    commit("put", 3, key, first)
    run("get", "lab", key.hex(), output=first, generation=3)
    run("get", "lab", b"logs/2026/b.bin".hex(), code=3)
    run("put", "lab", key.hex(), "4", body=b"abc", code=2)
    run("put", "lab", key.hex(), "2", body=b"abc", code=2)
    replacement = bytes(255 - (i % 251) for i in range(8193))
    commit("put", 4, key, replacement)
    run("get", "lab", key.hex(), output=replacement, generation=4)
    commit("put", 5, b"logs/2026//../\x00empty", b"")
    large_lba = commit("put", 6, b"large", bytes(range(256)) * 4096)
    for name, value in objects.items():
        run("get", "lab", name.hex(), output=value, generation=6)
    print("PASS: independent-process GETs, replacement, missing key, empty and 1 MiB.")
    print("PASS: nonblank init, wrong UUID and body length rejection left the image intact.")

    # Damage the last logical byte of this test's private 1 MiB extent. A failed
    # GET must emit no payload, even when every preceding block is correct.
    assert large_lba is not None
    with image.open("r+b") as file:
        file.seek(reserve + large_lba * block + len(objects[b"large"]) - 1)
        if file.write(b"\x00") != 1:  # The expected last byte is 0xff.
            raise RuntimeError("short fault injection write")
        file.flush()
        os.fsync(file.fileno())
    run("get", "lab", b"large".hex(), code=6)
    print("PASS: corrupted payload rejected before returning any bytes.")
    print(f"This test uses a disposable image and process restarts: {binary}")
except BaseException:
    print(f"FAILED: fixture preserved at {root}", file=sys.stderr)
    raise
else:
    image.unlink()
    manifest.unlink()
    root.rmdir()
PY
