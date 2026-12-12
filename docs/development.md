# Developing the block foundation

[Home](../README.md) · [Block contract](block-storage.md) · [M1](first-milestone.md) · [Decision 008](decisions/README.md#008--use-c-and-spdk-bdev-for-the-first-data-path)

Build and test the C17 block layer on Ubuntu 24.04 LTS. Run the simulator first, then use SPDK bdev to test a disposable image. See [project progress](../PROGRESS.md) for results and remaining M1 work.

## Layout and interfaces

| Path | Responsibility |
| --- | --- |
| `include/leafstor/block.h` | Volume API, backend contract, geometry and explicit error states |
| `src/block.c` | Range checks, fixed member mapping, sequential transfer splitting and admission fencing |
| `tests/sim.c` and `tests/test_block.c` | Deterministic volatile/durable model and independent block checks |
| `app/spdk_image.c` | SPDK AIO adapter and disposable-image round trip |
| `scripts/build-spdk.sh` | Fetch and build the pinned SPDK dependency |
| `scripts/spdk-smoke.sh` | Create a synthetic fixture and run the SPDK image check |

The volume API takes 4 KiB LBAs. The backend API takes member byte offsets and lengths, including the 4 MiB reserve displacement. One owner thread may have one volume request outstanding. Buffers and callback contexts remain alive until completion. A rejected submission issues no I/O and produces no callback; an accepted request produces one deferred completion. Write completion is not a persistence acknowledgment.

## Core tests

The core tests run without SPDK, hugepages, root privileges or a block device. Install the compiler and Make, then run the following checks from the LeafStor checkout.

```sh
sudo apt-get update
sudo apt-get install build-essential clang libclang-rt-dev
make test
make sanitize CC=clang
```

The checks cover the fixed mapping, first/last block, reserve preservation, invalid ranges, alignment, identity mismatch, unsupported geometry/barriers, transfer splitting and failure fencing. The simulator makes callbacks explicit so tests can inspect outstanding requests and verify drain-before-close behavior.

The simulator keeps volatile and durable byte arrays. Its selected crash scenario discards unflushed data; a successful flush copies the completed state into the durable array. Separate fault cases allow a failed flush to persist part of the data. This is a deterministic subset of the failure model. It does not yet enumerate arbitrary write reordering or implement torn object-superblock recovery.

Sanitizers help detect invalid memory access and undefined behavior in exercised paths. They do not prove durability or replace explicit unsigned-overflow checks. See [AddressSanitizer](https://clang.llvm.org/docs/AddressSanitizer.html) and [UndefinedBehaviorSanitizer](https://clang.llvm.org/docs/UndefinedBehaviorSanitizer.html).

## SPDK image integration

The selected dependency is SPDK **v26.09**, commit `0bbb7fe4dccfb31e8d446da8822360704949d1e9`. Install the Ubuntu build prerequisites separately. The repository scripts do not invoke a package manager or `sudo`.

```sh
sudo apt-get install build-essential git pkg-config python3 python3-pyelftools python3-tabulate \
    meson ninja-build nasm libaio-dev libssl-dev libnuma-dev uuid-dev \
    autoconf automake libtool help2man
```

Run these commands from the LeafStor checkout. This example keeps the pinned dependency outside the repository. The directory must not contain spaces:

```sh
SPDK_DIR="$HOME/.cache/leafstor/spdk-v26.09"
bash scripts/build-spdk.sh "$SPDK_DIR"
make spdk SPDK_DIR="$SPDK_DIR"
bash scripts/spdk-smoke.sh
```

Without a directory argument, the dependency build script uses `.deps/spdk`. It refuses a different commit or tracked source modifications instead of replacing an existing checkout. `JOBS` controls parallel build jobs and defaults to two. The SPDK application is built separately as `build/leafstor-spdk-image`.

The harness runs with PCI discovery and hugepages disabled. It creates one AIO bdev from a disposable regular file and disables automatic examination so other SPDK modules cannot open the fixture to probe their metadata. The harness opens a read-only descriptor and acquires write access through SPDK's single-writer claim. The smoke script gives each process a private DPDK runtime directory. Do not run SPDK's device setup script for these image tests. That script can change device-driver bindings.

Create the image on a filesystem that supports direct I/O, such as ext4. Set `TMPDIR` to a directory on that filesystem if the default temporary directory is unsuitable. Raw device access and physical power-loss behavior require separate hardware tests.

The harness validates the fixture's separate manifest, file identity and geometry, and holds the image inode open with an advisory lock. This prevents competing instances of the cooperating harness from writing the same image. It is not protection against unrelated programs that ignore the lock. The image's random fixture identity is not an object-volume UUID; volume-format validation belongs to the next implementation step.

The smoke script creates a private 16 MiB whole-member image with a 4 MiB sentinel reserve. It checks rejected identity and competing-owner cases, writes the first and last volume blocks, flushes, and starts a separate process to verify them. A Python oracle independently compares the entire member image. The script removes its own fixture on success and prints the retained path on failure. To choose a different application binary, pass its path as the script's first argument.

See the [SPDK bdev guide](https://spdk.io/doc/bdev.html) for the AIO backend and the [SPDK event framework](https://spdk.io/doc/event.html) for callback execution. The adapter must drain callbacks before releasing its DMA buffers, I/O channel and descriptor.

## Recording evidence

For each run, record the LeafStor revision, Ubuntu release, CPU architecture, compiler, backend and its version or commit, filesystem, commands and results. Use the [backend compatibility plan](system-verification.md#backend-compatibility) when adding an adapter. The [block validation record](validation/2026-12-12-block-foundation.md) shows how to document each check separately.

| Check | What a successful run establishes | What it does not establish |
| --- | --- | --- |
| Core tests | The exercised volume rules hold under the deterministic backend's chosen outcomes | Actual SPDK behavior, object recovery or hardware durability |
| Sanitizer run | No selected sanitizer detected a fault on those exercised paths | Absence of all memory errors or storage correctness |
| SPDK image check | The tested SPDK/file path transfers and flushes synthetic blocks that a new process can read back | Physical power-loss survival, raw-device ownership or the complete M1 gate |

See the [M1 exit criteria](first-milestone.md#exit-evidence) for the object, recovery and device tests required to complete the milestone.
