# Developing the block and object layers

[Home](../README.md) · [Block contract](block-storage.md) · [M1](first-milestone.md) · [Decision 008](decisions/README.md#008--use-rust-and-ironspdk-for-the-data-path)

Build and test the Rust block and object layers on Linux. The reference development environment is Ubuntu 24.04 LTS. The repository pins Rust **1.100.1** in [rust-toolchain.toml](../rust-toolchain.toml) and dependencies in [Cargo.lock](../Cargo.lock). Run the simulator first, then the disposable image harnesses. See [project progress](../PROGRESS.md) for results and verification limits.

Hardware experiments and future releases target Linux servers with NVMe or SAS SSDs. Windows can host a development agent, with WSL2 for local Linux regression tests. Record hardware acceptance on the Linux server for each storage interface separately. The [current supervisor](ssd-testing.md) accepts only NVMe namespaces. SAS device identification, ownership checks and hardware acceptance remain pending.

## Layout and interfaces

| Path | Responsibility |
| --- | --- |
| [`src/block.rs`](../src/block.rs) | Volume API, backend contract, geometry, checked mapping, sequential splitting and admission fencing |
| [`src/sim.rs`](../src/sim.rs) and [`tests/block.rs`](../tests/block.rs) | Deterministic volatile/durable model and independent block checks |
| [`src/object.rs`](../src/object.rs) | Serialized initialization, recovery, bucket creation, PUT, GET and root publication |
| [`src/format.rs`](../src/format.rs) and [`src/allocator.rs`](../src/allocator.rs) | Version 1 codecs, validation, protected runs and first-fit allocation |
| [`tests/format.rs`](../tests/format.rs), [`tests/format_adversarial.rs`](../tests/format_adversarial.rs) and [`tests/object.rs`](../tests/object.rs) | Codec, namespace, recovery, cancellation and failure tests |
| [`src/file.rs`](../src/file.rs) | Disposable-file binding, ownership checks and persistent file I/O |
| [`crates/leafstor-ironspdk`](../crates/leafstor-ironspdk) | ironspdk runtime, DMA buffers and private native I/O bridge |
| [`src/image.rs`](../src/image.rs) | Shared block/object image commands |
| [`scripts/build-spdk.sh`](../scripts/build-spdk.sh) | Fetch and build the pinned SPDK dependency |
| [`scripts/spdk-smoke.sh`](../scripts/spdk-smoke.sh) and [`scripts/object-smoke.sh`](../scripts/object-smoke.sh) | Synthetic fixtures, fresh-process checks and independent image oracle |

The volume API takes 4 KiB LBAs. The backend API takes member byte offsets and lengths, including the 4 MiB reserve displacement. One owner thread may have one volume request outstanding. Calls return futures; accepted native requests own their transfer buffers and callback state independently of the caller. Ordinary slices need no DMA address alignment. Dropping a pending operation fences its handle, and `close().await` drains accepted work. Write completion is not a persistence acknowledgment.

## Core tests

The default workspace members build without ironspdk, SPDK headers or libraries, hugepages, root privileges or a block device. With Rust installed, run from the LeafStor checkout:

```sh
cargo test --locked
cargo clippy --locked --all-targets -- -D warnings
cargo fmt --all --check
```

The checks cover mapping, first/last block, reserve preservation, invalid ranges, sector alignment, identity mismatch, unsupported geometry/barriers, splitting, cancellation and failure fencing. The simulator allows tests to inspect accepted requests and complete each command explicitly. It keeps volatile and durable arrays; a successful flush copies completed writes to durable storage, while an injected failed flush can persist a prefix. Object tests exercise interrupted commits, torn slots and a restart that preserves cached writes. These are selected outcomes of the [failure model](recovery.md#failure-model), not hardware results.

Run both image suites through the file backend without SPDK:

```sh
cargo build --locked --bin leafstor-image
bash scripts/spdk-smoke.sh target/debug/leafstor-image
bash scripts/object-smoke.sh target/debug/leafstor-image
```

The block smoke script's name is shared by both backends; the supplied binary determines which backend runs. If `CARGO_TARGET_DIR` is set, use the corresponding binary path.

## CRC32C profiling

The portable [format code](../src/format.rs) uses the safe API of `crc32c` 0.6.9. It selects SSE4.2 at runtime on capable x86-64 CPUs and has a software fallback. Leave CPU features at the release defaults. Both the object engine and the filesystem comparison worker use this function. Metadata verification chains the prefix, four zero bytes and suffix. The [v1 format](format.md) and checksum coverage are unchanged.

Run the [in-memory profile](../examples/crc-profile.rs) on an available Linux CPU. It requires neither SPDK nor a disk. The CSV reports elapsed nanoseconds for each batch. Divide by the call count to obtain nanoseconds per call.

```sh
CARGO_PROFILE_RELEASE_DEBUG=1 cargo build --locked --release --example crc-profile
profile="${CARGO_TARGET_DIR:-target}/release/examples/crc-profile"
taskset -c 0 "$profile"
```

The optional `get-4k` and `get-1m` arguments extend one simulated GET workload for sampling. With Linux perf available to the current user, the following captures user-space samples after a startup delay. Check that fixture creation has finished before interpreting a sample on a slower host.

```sh
perf record --all-user --no-bpf-event --no-buildid --no-buildid-cache \
  -e cpu-clock:u -F 997 -D 1200 -- taskset -c 0 "$profile" get-4k
perf report --stdio --sort dso,symbol
```

The [paired measurements](validation/2026-12-27-crc.md) include the baseline build procedure and an optional [image comparison](../scripts/profile-crc-images.py). Keep these development measurements separate from [physical SSD testing](ssd-testing.md).

## SPDK image integration

The adapter uses ironspdk **0.2.7** and SPDK **v26.09**, commit `0bbb7fe4dccfb31e8d446da8822360704949d1e9`. Its native build tools compile SPDK, the ironspdk-sys bindings and a private C ABI bridge; the block and object engine remains Rust. Install the Ubuntu native prerequisites separately. The repository scripts do not invoke a package manager or `sudo`.

```sh
sudo apt-get install build-essential git pkg-config python3 python3-pyelftools python3-tabulate \
    meson ninja-build nasm libaio-dev libssl-dev libnuma-dev uuid-dev \
    autoconf automake libtool help2man libclang-dev
```

Keep the dependency outside the repository in a path without spaces:

```sh
SPDK_DIR="$HOME/.cache/leafstor/spdk-v26.09"
bash scripts/build-spdk.sh "$SPDK_DIR"
make spdk SPDK_DIR="$SPDK_DIR"
bash scripts/spdk-smoke.sh target/debug/leafstor-spdk-image
bash scripts/object-smoke.sh target/debug/leafstor-spdk-image
python3 scripts/backend-compat.py target/debug/leafstor-image target/debug/leafstor-spdk-image
```

Without a directory argument, the dependency build script uses `.deps/spdk`. It refuses a different commit or tracked source modifications instead of replacing an existing checkout. `JOBS` controls build parallelism and defaults to two. `make spdk` configures `SPDK` and `PKG_CONFIG_PATH` for the separate adapter crate.

The native adapter's explicitly selected tests run inside its SPDK application:

```sh
SPDK="$SPDK_DIR" PKG_CONFIG_PATH="$SPDK_DIR/build/lib/pkgconfig" \
    cargo test --locked -p leafstor-ironspdk --lib -- --ignored --test-threads=1
```

Their presence does not establish a passing result; consult [project progress](../PROGRESS.md) for executions and limits.

The harness disables PCI discovery, hugepages and automatic bdev examination. It creates one AIO bdev from the already verified disposable file and acquires SPDK's single-writer claim. Each process uses its own DPDK runtime directory. Do not run SPDK's device setup script for these image tests: it can change device-driver bindings.

Create images on a filesystem supporting direct I/O, such as ext4. Set `TMPDIR` if necessary. The fixture manifest identifies the expected inode, geometry, member identity and, for object tests, volume UUID. An advisory lock prevents competing cooperating harnesses; unrelated programs can ignore it. These checks do not establish raw-device exclusivity or physical-power-loss behavior.

The block smoke script creates a private 16 MiB whole-member image with a 4 MiB sentinel reserve. It checks rejected identity and competing ownership, writes the first/last volume blocks, flushes, and verifies them in a new process. A Python oracle compares the entire image. Fixtures are removed on success and retained with a printed path on failure.

The adapter's accepted requests retain their DMA buffers, channel and descriptor until native completion, including after a waiting future is dropped. Drain those requests before stopping the runtime. See the [SPDK bdev guide](https://spdk.io/doc/bdev.html) and [event framework](https://spdk.io/doc/event.html).

## Object image test

Run `bash scripts/object-smoke.sh BINARY` with either image binary. The script creates a private 16 MiB member and manifest, runs each command in a new process, and checks every GET against independently generated bytes. It prints observed volume LBAs and deliberately damages only its disposable fixture in the final test.

The first three arguments after the image binary are the image path, manifest path and expected member ID. Append:

| Arguments | Effect |
| --- | --- |
| `init UUID_HEX` | Scan for a blank volume and explicitly initialize both root slots. |
| `create UUID_HEX BUCKET` | Publish a new bucket with an empty root leaf. |
| `put UUID_HEX BUCKET KEY_HEX SIZE` | Read exactly SIZE bytes from standard input followed by EOF; insert or replace the key. |
| `get UUID_HEX BUCKET KEY_HEX` | Return only the verified value on standard output; diagnostics go to standard error. |

Both IDs are 16 random bytes encoded as 32 lowercase hex digits. The object manifest has one ASCII line, `LEAFSTOR-OBJECT-1 DEV INO SIZE MEMBER_HEX UUID_HEX`, with decimal file identity and size. It contains no key, payload or locator. KEY_HEX preserves UTF-8 key bytes, including embedded NUL. For example, `logs/2026/a.bin` is `6c6f67732f323032362f612e62696e`.

The [`Store` API](../src/object.rs) takes a verified, exclusively assigned volume and expected UUID. Await `initialize()` or `open()` once, then await each operation in sequence. Values are buffered up to 1 MiB; one root leaf per bucket limits key count by encoded size. OPEN validates every surviving catalog/leaf and performs no writes. GET exposes bytes only after payload verification. A canceled operation or unknown commit outcome requires a fresh binding and recovery before deciding whether to retry. Closing the volume drains I/O but does not flush.

## Disposable zram process test

The optional [supervisor](../scripts/m1-zram.py) creates one new 16 MiB [zram device](https://docs.kernel.org/admin-guide/blockdev/zram.html#add-remove-zram-devices) on 64-bit Linux. It takes no device path. Run only with explicit authorization for that fresh memory-backed device on a test host. This is separate from the unprivileged Cargo and SPDK image suites.

Build the [worker](../examples/m1-zram.rs) as an ordinary user. Review the supervisor before using root. The Linux host needs Python 3, the zram control interface or its loadable module, and the disk sequence ioctl. The tested environment used x86-64 Ubuntu under WSL2.

```sh
export CARGO_TARGET_DIR="$HOME/.cache/leafstor/writer-fence-target"
cargo build --locked --example m1-zram
worker="$CARGO_TARGET_DIR/debug/examples/m1-zram"
sudo /usr/bin/python3 -I -B -u scripts/m1-zram.py --new-16m-zram "$worker"
```

The supervisor loads zram with zero preallocated devices if needed and reads `hot_add` once. It checks the new device's identity, size, mounts, swap, holders and backing state. It requires a blank device and confirms a second [exclusive open](https://man7.org/linux/man-pages/man2/open.2.html) fails. Each operation gets a fresh exclusive descriptor. The worker runs under the build owner's unprivileged UID and uses the LeafStor backend interface. The supervisor checks the reserved 4 MiB after each operation and removes its device after verifying the instance again. An identity mismatch stops the run. Inspect any cleanup failure before proceeding.

The five intentional worker kills exercise process restart while Linux continues running. The [recorded results](validation/2026-12-26-m1.md) distinguish this from the file injector's simulated persistence loss. Never use this harness for physical disks.

## Physical SSD comparison

The opt-in [SSD acceptance and performance workflow](ssd-testing.md) adds a supervised raw-block binding behind the existing ironspdk adapter. It compares LeafStor with atomic XFS objects using file and directory fsync. Its image self-test, regression checks and [authorized physical-SSD repeats](validation/2026-12-28-ssd-crc.md) passed with both the original and accelerated checksum workers. Each hardware run requires explicit authorization for the named disposable SSD. The worker never accepts a writable device pathname.

## Recording evidence

Report the revision, toolchain, backend and native dependency versions, filesystem, commands and results. Use the [backend compatibility checks](system-verification.md#backend-compatibility) for each adapter and distinguish these results:

| Check | What a successful run establishes | What it does not establish |
| --- | --- | --- |
| Core and simulator tests | Exercised block, format and recovery rules hold under selected outcomes | Actual SPDK behavior or hardware durability |
| File image checks | Fresh processes recover synthetic data through the file backend | SPDK behavior or physical power-loss survival |
| Linux zram | Kernel block I/O, exclusive claim and independent-process restart on a memory-backed device | Physical-media persistence, device power loss or SPDK device I/O |
| SPDK image/native checks | Exercised adapter operations, ownership and native completions on disposable images | Raw-device acceptance or the complete M1 gate |
| Backend interchange | Each tested adapter reopens the other's image without format conversion | Every failure ordering or hardware persistence |

Compare the [M1 exit criteria](first-milestone.md#exit-evidence) with the [recorded results](validation/2026-12-26-m1.md#exit-checks).
