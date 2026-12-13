# LeafStor progress

[Home](README.md) · [Roadmap](ROADMAP.md) · [M1 requirements](docs/first-milestone.md) · [Development guide](docs/development.md)

**2026-12-12 · First object round trip verified on a disposable image.** LeafStor now stores keys, metadata and values in a block volume. A fresh process can recover the index and return the exact bytes without opening a file for each object.

**2026-12-13 · Initial cost comparison completed.** A [serial, warm-cache experiment](docs/validation/2026-12-13-object-cost.md) found no established performance advantage over durable per-object files on ext4. Small GETs and overwrite CPU cost were higher. This is a small-namespace WSL result, not a raw-device or full M2 benchmark.

The [December 13 work log](docs/work-log/2026-12-13.md) records the architecture discussion, executed experiments and the maintainer's direction: strengthen and verify one layer at a time before expanding scope.

## First merge review

**Merged in [PR #1](https://github.com/LeafStor/LeafStor/pull/1) at `613560c`.** The three checks below passed at `2069121` and record the first-merge evidence. Subsequent work uses focused branches from `main`.

- [x] **Write the first object.** PUT the 4,097-byte fixture into bucket `lab` under key `logs/2026/a.bin`. [The completion followed both commit flushes and publication of generation 3](docs/validation/2026-12-12-object-round-trip.md#deterministic-recovery-tests).
- [x] **Read it back after restart.** [Independent processes verified](docs/validation/2026-12-12-object-round-trip.md#image-round-trip) the length, CRC32C and every byte of the original and its 8,193-byte replacement.
- [x] **Pass the key recovery tests.** [Simulator checks](docs/validation/2026-12-12-object-round-trip.md#deterministic-recovery-tests) exercised C01–C04, the C09 flush failures, a torn slot and reopening with a volatile cache. No mixed value or premature success was observed.

Keep this checklist tied to the tested revision, backend, commands and results. Reopen a check if it regresses. [Full M1 acceptance](docs/first-milestone.md#exit-evidence) still requires an authorized disposable block device and further fault coverage.

## What works

The [object engine](docs/object-store.md#current-implementation) supports initialization, reopen, up to 128 buckets, PUT, replacement and exact GET. Each bucket has one prefix-compressed root leaf. Values range from empty to 1 MiB in one contiguous extent. A full leaf or insufficient space leaves the old root intact. Reopen validates both graphs and rebuilds the allocation bitmap. Retired blocks stay reserved until reopen.

The C17 [block layer](docs/block-storage.md#current-implementation-boundary) maps 4 KiB volume blocks onto one member, preserving the first 4 MiB. SPDK AIO is the initial persistent adapter. An experiment-only buffered POSIX adapter also passed disposable-file and process-restart checks in the cost study; it is not a production backend or a completed cross-backend compatibility result. The core and simulator run without SPDK.

## Tested on Ubuntu 24.04.5 LTS

| Check | Result |
| --- | --- |
| GCC and Clang with sanitizers | 15 block, 5 format and 9 object test groups passed in the GCC build and in the Clang build with ASan, leak detection and UBSan. |
| SPDK v26.09 AIO | Separate processes verified the original, replacement, empty and 1 MiB objects. Damage to a payload caused GET to return no bytes and an integrity error. |

See the [object validation record](docs/validation/2026-12-12-object-round-trip.md) and [earlier block checks](docs/validation/2026-12-12-block-foundation.md). The separate [WSL cost experiment](docs/validation/2026-12-13-object-cost.md) records five paired trials per case, byte counters, reopen checks and overwrite exhaustion. Its production core and disk format are unchanged.

## Current priorities

- Strengthen one layer at a time. Define a narrow acceptance gate, preserve the baseline, verify the change and record limits before broadening scope.
- Keep the focus on object correctness. Expand fault coverage and verify recovery across more sequences of overwrites and reopens.
- Use the [initial cost evidence](docs/validation/2026-12-13-object-cost.md#decision) to bound the next performance investigation. Isolate repeated metadata work before assuming that more allocator or threading complexity will improve the target workload. No runtime advantage has been established yet.
- [Decision 010](docs/decisions/010-object-space.md) records the post-M1 fragmentation strategy. Start with a deterministic free-space model and [pressure cases](docs/space-validation.md). Grouped allocation, multi-extent values, online reclamation and optional compaction remain design work. The estimates are analytical.
- Device I/O development, RAID, drive failures and replacement are on hold. Raw devices and physical power loss remain unverified.
- Preserve [backend independence](docs/decisions/README.md#009--keep-storage-backends-replaceable). The [two-way POSIX and SPDK image experiment](docs/system-verification.md#backend-compatibility) remains pending.
