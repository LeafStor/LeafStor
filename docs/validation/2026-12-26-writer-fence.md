# Writer fencing and overwrite recovery · 2026-12-26

[Progress](../../PROGRESS.md) · [Cases C13 and C14](../verification.md#durability-pressure-and-replay) · [M1 exit evidence](../first-milestone.md#exit-evidence)

Revision `7f27735` includes the admission fix at `3462137`. All 46 portable tests passed in debug and release builds on Ubuntu 24.04.5 LTS under WSL2 with Rust 1.100.1. The image harnesses used synthetic data and disposable regular files on ext4.

## C13 · Loss of ownership

For the control run, a temporary checkout combined the implementation at `e04566a` with the tests at `7f27735`. Both [simulator cases](../../tests/object.rs) and the [file case](../../tests/file.rs) failed on that implementation and passed with the fix.

| Sequence | Control | Fixed |
| --- | --- | --- |
| A PUT observes lost exclusivity. | PUT returned Closed but the volume remained Open. | The volume entered Fenced. Restoring the flag allowed no GET, PUT or bucket creation through the old store. A fresh binding could write. |
| A GET observes the loss at generation 3. Another writer adds a key at generation 4, closes and verifies it on reopen. The stale writer attempts a PUT. | The stale PUT succeeded with 17 simulator submissions. After cache loss the new key was missing at generation 4. | The stale PUT returned Closed with zero submissions. Both keys survived at generation 4. |
| A disposable file moves away from its path during GET admission and returns before the next PUT. | The old handle remained Open. | The old handle stayed fenced even though the backend was healthy again. A fresh binding recovered the original value. |

The fix covers binding loss observed at admission. An adapter must still maintain exclusive ownership between checks. The simulated handoff used sequential I/O. The file test kept the original inode locked throughout.

## C14 · Repeated overwrites

The [histories](../../tests/object/history.rs) start at generation 7 on a 96-block volume with four keys in two buckets. Attempt number selects the name, tag, timestamp and payload, cycling through 0, 1, 4,095, 4,096, 4,097, 8,192 and 8,193 bytes. Two maps track expected versions. A separate graph walk uses the v1 codecs and compares each surviving root with its map, including key bytes, metadata, payload and padding. The test subtracts the 4 MiB member reserve from traced write offsets before comparing volume LBAs with protected runs.

- **Space pressure.** 128 successful replacements reached generation 135. Each of 19 NoSpace responses left the view intact and issued no write or flush. Alternating simulated cache loss and warm restart allowed the same request to succeed. Of the private block writes, 1,116 targeted an LBA written earlier in the sequence. This count includes repeated uses of the same LBA. No write reused a protected run.
- **Interrupted publication.** Twelve nine-attempt cycles mixed normal acknowledgments, interruption during private writes or after flush 1, slot I/O failure, failed flush 2 with different persistence outcomes and interruption after flush 2 before acknowledgment. Each cycle advanced the recovered generation five times. After 108 attempts, a final torn slot left generation 67 readable and the store rejected writes.

The [commit protocol](../recovery.md#format-and-publication) is unchanged. PUT acknowledges only after both commit flushes and publication. After a warm restart, the first write also requires a successful stabilization flush. M1 serializes operations and retains retired runs until reopen. Reuse must exclude both surviving roots and any pending work. Concurrent reader pins remain outside this test.

## Reproduction

Run from the repository root with the [pinned SPDK build](../development.md#spdk-image-integration) available for the second group. The default Cargo target directory also works.

```sh
cargo test --locked --test object ownership_loss_
cargo test --locked --test file restoring_the_image_path
cargo test --locked --test object history -- --nocapture --test-threads=1
cargo test --locked
cargo test --locked --release
cargo fmt --all --check
cargo clippy --locked --all-targets -- -D warnings
make image-test
```

```sh
export SPDK="$HOME/.cache/leafstor/spdk-v26.09"
export PKG_CONFIG_PATH="$SPDK/build/lib/pkgconfig"
bin="${CARGO_TARGET_DIR:-target}/debug"
make spdk SPDK_DIR="$SPDK"
cargo clippy --locked --all-targets -p leafstor-ironspdk -- -D warnings
cargo test --locked -p leafstor-ironspdk --lib -- --ignored --test-threads=1
bash scripts/spdk-smoke.sh "$bin/leafstor-spdk-image"
bash scripts/object-smoke.sh "$bin/leafstor-spdk-image"
python3 scripts/backend-compat.py "$bin/leafstor-image" "$bin/leafstor-spdk-image"
```

Formatting and both Clippy checks passed. File and ironspdk 0.2.7 over SPDK v26.09 passed block and object image checks, including fresh-process byte comparisons and corruption rejection. The native AIO test passed cancellation, drain, writer claim and injected flush failure checks. Both directions of [backend interchange](../system-verification.md#backend-compatibility) passed. The long fault histories ran only on the simulator. Raw devices, physical power loss and arbitrary write reordering remain unverified.
