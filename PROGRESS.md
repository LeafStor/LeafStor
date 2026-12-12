# LeafStor progress

[Home](README.md) · [Roadmap](ROADMAP.md) · [M1 requirements](docs/first-milestone.md) · [Development guide](docs/development.md)

**2026-12-12 · First object round trip verified on a disposable image.** LeafStor now stores keys, metadata and values in a block volume. A fresh process can recover the index and return the exact bytes without opening a file for each object.

## First merge review

**Ready to review a PR from `spdk-block-foundation` into `main`.** The three checks below passed at `2069121`. The maintainer decides when to open the PR and merge. Continue work on this branch until then.

- [x] **Write the first object.** PUT the 4,097-byte fixture into bucket `lab` under key `logs/2026/a.bin`. [The completion followed both commit flushes and publication of generation 3](docs/validation/2026-12-12-object-round-trip.md#deterministic-recovery-tests).
- [x] **Read it back after restart.** [Independent processes verified](docs/validation/2026-12-12-object-round-trip.md#image-round-trip) the length, CRC32C and every byte of the original and its 8,193-byte replacement.
- [x] **Pass the key recovery tests.** [Simulator checks](docs/validation/2026-12-12-object-round-trip.md#deterministic-recovery-tests) exercised C01–C04, the C09 flush failures, a torn slot and reopening with a volatile cache. No mixed value or premature success was observed.

Keep this checklist tied to the tested revision, backend, commands and results. Reopen a check if it regresses. [Full M1 acceptance](docs/first-milestone.md#exit-evidence) still requires an authorized disposable block device and further fault coverage.

## What works

The [object engine](docs/object-store.md#current-implementation) supports initialization, reopen, up to 128 buckets, PUT, replacement and exact GET. Each bucket has one prefix-compressed root leaf. Values range from empty to 1 MiB in one contiguous extent. A full leaf or insufficient space leaves the old root intact. Reopen validates both graphs and rebuilds the allocation bitmap. Retired blocks stay reserved until reopen.

The C17 [block layer](docs/block-storage.md#current-implementation-boundary) maps 4 KiB volume blocks onto one member, preserving the first 4 MiB. SPDK AIO is the only persistent adapter tested. The core and simulator run without SPDK.

## Tested on Ubuntu 24.04.5 LTS

| Check | Result |
| --- | --- |
| GCC and Clang with sanitizers | 15 block, 5 format and 9 object test groups passed in the GCC build and in the Clang build with ASan, leak detection and UBSan. |
| SPDK v26.09 AIO | Separate processes verified the original, replacement, empty and 1 MiB objects. Damage to a payload caused GET to return no bytes and an integrity error. |

See the [object validation record](docs/validation/2026-12-12-object-round-trip.md) and [earlier block checks](docs/validation/2026-12-12-block-foundation.md). No performance benchmarks have been published.

## Current priorities

- Keep the focus on object correctness. Expand fault coverage and verify recovery across more sequences of overwrites and reopens.
- [Decision 010](docs/decisions/010-object-space.md) records the post-M1 fragmentation strategy. Start with a deterministic free-space model and [pressure cases](docs/space-validation.md). Grouped allocation, multi-extent values, online reclamation and optional compaction remain design work. The estimates are analytical.
- Device I/O development, RAID, drive failures and replacement are on hold. Raw devices and physical power loss remain unverified.
- Preserve [backend independence](docs/decisions/README.md#009--keep-storage-backends-replaceable). The [two-way POSIX and SPDK image experiment](docs/system-verification.md#backend-compatibility) remains pending.
