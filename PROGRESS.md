# LeafStor progress

[Home](README.md) · [Roadmap](ROADMAP.md) · [M1 requirements](docs/first-milestone.md) · [Development guide](docs/development.md)

**M1 process-restart checks now pass on a physical NVMe SSD.** The [SSD report](docs/validation/2026-12-26-ssd.md) records byte-for-byte recovery, five process-kill checkpoints and a matched XFS/fsync comparison. XFS had lower mean latency in 11 of 12 comparable workloads; LeafStor's 1 MiB direct GET was 2.7% lower in latency with higher CPU cost. Power-loss durability remains unverified. The earlier [M1 record](docs/validation/2026-12-26-m1.md) preserves the simulator, image and zram evidence separately.

Development continues on `m2-object-operations`, named for [M2 · Object operations](ROADMAP.md). The branch starts with the Ubuntu/SSD validation and performance baseline recorded below. Multi-page trees, extent paths, range reads, HEAD, DELETE, LIST, bounded caching and safe reclamation remain implementation work; this baseline does not complete M2.

**CRC32C now uses runtime CPU detection.** The [Linux profile](docs/validation/2026-12-27-crc.md) measured 31–33× faster checksum calls and about 4× faster simulated GETs. SPDK image latency varied too much to establish a gain. The physical NVMe results above predate this change.

## First merge review

The first implementation was merged in [PR #1](https://github.com/LeafStor/LeafStor/pull/1) at `613560c`. The following checks track the original merge criteria and the subsequent M1 recovery tests.

- [x] **Write the first object.** The [object tests](tests/object.rs) verify that publication and success follow both commit flushes.
- [x] **Read it back after restart.** The [image test](scripts/object-smoke.sh) independently verifies original, replacement, empty and 1 MiB values in fresh processes on both file and ironspdk backends.
- [x] **Pass the key recovery tests.** Deterministic tests cover interrupted private writes, torn slots, both flush failures, corruption, cached roots across restart, cancellation and conservative reuse. The ironspdk test also exercises real pending AIO cancellation/drain, a competing writer and injected flush-completion failures.
- [x] **Fence a stale writer and protect both roots.** The [ownership and recovery checks](docs/validation/2026-12-26-writer-fence.md) passed at `7f27735`. A rejected writer stayed fenced after a simulated handoff. Overwrites survived 19 space exhaustion cycles and a separate series of interrupted commits.
- [x] **Exercise interrupted publication on a block device.** The [device run at `c54f42a`](docs/validation/2026-12-26-m1.md#device-run) checked five process kills and byte-for-byte recovery. The memory-backed device was removed after verification.
- [x] **Repeat on a physical SSD.** The [authorized NVMe run](docs/validation/2026-12-26-ssd.md#correctness-and-recovery) passed original/replacement/empty/1 MiB recovery and all five process-kill checkpoints. Every benchmark trial passed fresh-process verification. This does not extend to host reboot or physical power loss.

The [Ubuntu 22.04 host repeat at `72110d0`](docs/validation/2026-12-26-ubuntu.md) passed the portable fault tests and both file/ironspdk image suites, including byte-for-byte process restart and backend interchange. That main-branch run was image-only. The subsequent [physical NVMe run](docs/validation/2026-12-26-ssd.md) used the supervisor recorded in `255a6d6`. The later supervisor and report checks below used synthetic fixtures. The acceptance and benchmark changes are ready for maintainer review.

## What works

The [object engine](src/object.rs) supports initialization, reopen, up to 128 buckets, PUT, replacement and exact GET. Each bucket has one prefix-compressed root leaf. Values range from empty to 1 MiB in one contiguous extent. A full leaf or insufficient space leaves the old root intact. Reopen validates both graphs and rebuilds allocation state. Retired blocks stay reserved until reopen.

The [block layer](src/block.rs) maps 4 KiB volume blocks onto one member, preserving the first 4 MiB. The core and simulator build without SPDK. The [ironspdk adapter](crates/leafstor-ironspdk/src/lib.rs) isolates runtime, DMA and device handles; its private ABI bridge supplies SPDK operations absent from the wrapper.

## Current checks

The [main-branch validation](docs/validation/2026-12-26-ubuntu.md) tested `72110d0` with Rust 1.100.1 on Ubuntu 22.04.5 LTS, kernel 6.14.6, using synthetic data and disposable ext4 file images. The validation changes now on `m2-object-operations` repeated those regressions, added adapter-only raw binding and completed the [physical SSD run](docs/validation/2026-12-26-ssd.md). The portable core, format and commit protocol are unchanged. The zram evidence is from the earlier `c54f42a` run on Ubuntu 24.04.5 LTS under WSL2.

| Check | Result |
| --- | --- |
| `cargo test --locked` and `cargo test --locked --release` | All 51 tests passed in each build across 20 block, 5 file, 7 format, 3 adversarial parser and 16 object/recovery cases. |
| [CRC32C compatibility](docs/validation/2026-12-27-crc.md#compatibility-and-checks) | Independent checksum and unaligned metadata checks passed. The two file versions reopened each other's images. All ten format and parser tests passed with SSE4.2 disabled in QEMU. |
| Recovery fault injection | All 2,048 subsets of eleven private block writes recovered the original value in the simulator. Fresh processes checked four [failed-flush image outcomes](tests/file/recovery.rs). |
| Linux zram (earlier WSL2 run) | A new 16 MiB device rejected a competing exclusive open. Fresh workers verified the original, replacement, empty and 1 MiB values. The worker built on the Ubuntu 22.04 host, but its supervisor was not run there. |
| Rust formatting and Clippy | Formatting checked; portable and ironspdk targets passed Clippy with warnings denied. |
| File backend | Block and object image tests passed, including independent whole-member/format checks, identity/lock rejection and corruption with no partial GET output. |
| ironspdk 0.2.7 / SPDK v26.09 | The same image checks passed. The separately enabled AIO contract test passed cancellation/drain, descriptor lifetime, writer claim and injected first/final flush failures. |
| Backend compatibility | The [two-way script](scripts/backend-compat.py) passed file ↔ ironspdk block/object reopening, replacement, empty/1 MiB values and incompatible binding rejection. No reformatting occurs during a handoff. |
| Physical NVMe acceptance | Authorized 1 GiB partition; exclusive claim, direct AIO, five process kills, reserve checks and byte-for-byte fresh-process recovery passed. No power cycle occurred. |
| SSD comparison | 40 measured candidate trials plus eight warm-ups passed verification. XFS won 11 of 12 comparable latency cases and used less process CPU throughout. [Data and interpretation](docs/validation/2026-12-26-ssd.md#performance-results). |
| SSD runner safeguards | The original hardware run exercised the resume path after the first attempt stopped on a detected device user. The updated [supervisor tests](scripts/test-ssd-lab.py) passed 11 cases, including partitions appearing during a claim and changes to the adopted partition. |
| SSD reports | All 11 [synthetic report tests](scripts/test-ssd-report.py) passed. They check worker labels, workload seeds, warm-ups, phase sizes and complete pairs before output. |

On 2026-12-27, Ubuntu 24.04.5 LTS under WSL2 passed both Python suites, the 51 portable tests in each build, formatting, Clippy, the three adapter/worker tests, the native AIO contract, both image suites and two-way interchange. The [image self-test](docs/ssd-testing.md#build-and-non-destructive-checks) passed all five process-kill checkpoints. The revised supervisor and accelerated workers still need a Linux hardware run. The original server's raw JSONL was unavailable for replay.

The SPDK adapter and separate zram harness require Linux. Physical testing used SPDK AIO through the Linux NVMe driver, not direct userspace NVMe. Power loss, RAID, concurrent readers, large namespaces and steady-state reclamation remain unverified.

## Current priorities

- Keep the [deterministic histories](tests/object/history.rs) and single-device checks as regression tests. The subset sweep covers one direct replacement with whole private blocks.
- Keep the storage backend boundary independent of ironspdk and SPDK.
- [Decision 010](docs/decisions/010-object-space.md) records the post-M1 fragmentation strategy. Grouped allocation, multi-extent values, online reclamation and optional compaction remain design work.
- Repeat the [physical SSD comparison](docs/validation/2026-12-26-ssd.md#cpu-memory-and-observed-io-costs) with the shared CRC32C change in both candidates. Investigate repeated leaf decoding and allocation for small GETs and separate buffer copies from device costs for large GETs.
- RAID, drive replacement, steady-state performance and physical power-loss acceptance remain separate work.
