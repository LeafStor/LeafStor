# LeafStor progress

[Home](README.md) · [Roadmap](ROADMAP.md) · [M1 requirements](docs/first-milestone.md) · [Development guide](docs/development.md)

**M1 process-restart checks pass on a physical NVMe SSD, including the accelerated CRC32C worker.** The [December 28 SSD comparison](docs/validation/2026-12-28-ssd-crc.md) passed both old and new workers' recovery checks and 80 measured trials. Acceleration improved LeafStor latency by 3.1–9.7×. Its 1 MiB direct GET had 28.8% lower latency than accelerated XFS, with about 19% more process CPU; XFS won the other 11 latency cases. Power-loss durability remains unverified. The [original SSD baseline](docs/validation/2026-12-26-ssd.md) and earlier [M1 record](docs/validation/2026-12-26-m1.md) remain separate evidence.

Development continues on `m2-object-operations`, named for [M2 · Object operations](ROADMAP.md). The branch starts with the Ubuntu/SSD validation and performance baseline recorded below. Multi-page trees, extent paths, range reads, HEAD, DELETE, LIST, bounded caching and safe reclamation remain implementation work; this baseline does not complete M2.

**Resuming work:** read the [M2 handoff](docs/m2-handoff.md) for the planned cache, implementation priorities, correctness constraints and evidence to carry into the next session.

**CRC32C now uses runtime CPU detection.** The earlier [WSL2 profile](docs/validation/2026-12-27-crc.md) measured 31–33× faster checksum calls and about 4× faster simulated GETs, with inconclusive SPDK image timing. The subsequent [EPYC host profile](docs/validation/2026-12-28-ubuntu-crc.md) measured 98–117× faster checksums and 7–9× faster simulated GETs; the physical results above measure the actual SSD effect.

The [December 28 Ubuntu server review](docs/validation/2026-12-28-ubuntu-crc.md) repeated all 51 portable tests in debug/release, the native and image suites, version/backend interchange, and 22 supervisor/report checks. Both physical repeats then completed with the reviewed supervisor. Each used the same checksum implementation in LeafStor and its filesystem comparison worker.

## First merge review

The first implementation was merged in [PR #1](https://github.com/LeafStor/LeafStor/pull/1) at `613560c`. The following checks track the original merge criteria and the subsequent M1 recovery tests.

- [x] **Write the first object.** The [object tests](tests/object.rs) verify that publication and success follow both commit flushes.
- [x] **Read it back after restart.** The [image test](scripts/object-smoke.sh) independently verifies original, replacement, empty and 1 MiB values in fresh processes on both file and ironspdk backends.
- [x] **Pass the key recovery tests.** Deterministic tests cover interrupted private writes, torn slots, both flush failures, corruption, cached roots across restart, cancellation and conservative reuse. The ironspdk test also exercises real pending AIO cancellation/drain, a competing writer and injected flush-completion failures.
- [x] **Fence a stale writer and protect both roots.** The [ownership and recovery checks](docs/validation/2026-12-26-writer-fence.md) passed at `7f27735`. A rejected writer stayed fenced after a simulated handoff. Overwrites survived 19 space exhaustion cycles and a separate series of interrupted commits.
- [x] **Exercise interrupted publication on a block device.** The [device run at `c54f42a`](docs/validation/2026-12-26-m1.md#device-run) checked five process kills and byte-for-byte recovery. The memory-backed device was removed after verification.
- [x] **Repeat on a physical SSD.** The [December 28 old/new worker runs](docs/validation/2026-12-28-ssd-crc.md#experiment-and-correctness) each passed original/replacement/empty/1 MiB recovery and all five process-kill checkpoints. Every benchmark trial passed fresh-process verification. This does not extend to host reboot or physical power loss.

The [Ubuntu 22.04 host repeat at `72110d0`](docs/validation/2026-12-26-ubuntu.md) passed the portable fault tests and both file/ironspdk image suites, including byte-for-byte process restart and backend interchange. That main-branch run was image-only. The [first physical run](docs/validation/2026-12-26-ssd.md) used the supervisor recorded in `255a6d6`; the [December 28 repeats](docs/validation/2026-12-28-ssd-crc.md) exercised its revised ownership/layout checks and the accelerated worker at `5eee09c`. Recommend maintainer merge review of the CRC and supervisor/report changes with these results. M2 implementation and performance work continue.

## What works

The [object engine](src/object.rs) supports initialization, reopen, up to 128 buckets, PUT, replacement and exact GET. Each bucket has one prefix-compressed root leaf. Values range from empty to 1 MiB in one contiguous extent. A full leaf or insufficient space leaves the old root intact. Reopen validates both graphs and rebuilds allocation state. Retired blocks stay reserved until reopen.

The [block layer](src/block.rs) maps 4 KiB volume blocks onto one member, preserving the first 4 MiB. The core and simulator build without SPDK. The [ironspdk adapter](crates/leafstor-ironspdk/src/lib.rs) isolates runtime, DMA and device handles; its private ABI bridge supplies SPDK operations absent from the wrapper.

## Current checks

The [main-branch validation](docs/validation/2026-12-26-ubuntu.md) tested `72110d0` with Rust 1.100.1 on Ubuntu 22.04.5 LTS, kernel 6.14.6, using synthetic data and disposable ext4 file images. Work on `m2-object-operations` added adapter-only raw binding and completed the [first physical SSD run](docs/validation/2026-12-26-ssd.md), then accelerated the portable checksum implementation and repeated the [hardware comparison](docs/validation/2026-12-28-ssd-crc.md). The format and commit protocol are unchanged. The zram evidence is from the earlier `c54f42a` run on Ubuntu 24.04.5 LTS under WSL2.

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
| Physical NVMe acceptance | Old and accelerated workers each passed exclusive claim, direct AIO, five process kills, reserve checks and byte-for-byte fresh-process recovery on the authorized 1 GiB partition. No power cycle occurred. |
| SSD comparison | 80 measured candidate trials plus 16 warm-ups passed across both versions. Accelerated LeafStor had 28.8% lower 1 MiB direct-GET latency; XFS won the other 11 cases and used less process CPU throughout. [Data and interpretation](docs/validation/2026-12-28-ssd-crc.md). |
| SSD runner safeguards | All 11 updated [supervisor tests](scripts/test-ssd-lab.py) passed, including partition changes during a claim. Both December 28 hardware runs exercised the revised exclusive-claim checks and strict resume path. |
| SSD reports | All 11 [synthetic report tests](scripts/test-ssd-report.py) passed. The stricter reporter validated the original physical baseline and both December 28 runs, including labels, seeds, warm-ups, phase sizes and complete pairs. |

On 2026-12-27, Ubuntu 24.04.5 LTS under WSL2 passed both Python suites, the 51 portable tests in each build, formatting, Clippy, the three adapter/worker tests, the native AIO contract, both image suites and two-way interchange. The [image self-test](docs/ssd-testing.md#build-and-non-destructive-checks) passed all five process-kill checkpoints. Hardware testing was still pending then, and the original server's raw JSONL was unavailable in that environment.

On 2026-12-28, the original Ubuntu 22.04.5 SSD server repeated those checks at `5eee09c`, including all five image process kills and old/new file-format interchange. Replaying its available December 26 raw JSONL through the stricter reporter reproduced all 140 summary rows exactly. The [host record](docs/validation/2026-12-28-ubuntu-crc.md) and [completed SSD comparison](docs/validation/2026-12-28-ssd-crc.md) distinguish CPU, image and physical-device evidence.

The SPDK adapter and separate zram harness require Linux. Physical testing used SPDK AIO through the Linux NVMe driver, not direct userspace NVMe. Power loss, RAID, concurrent readers, large namespaces and steady-state reclamation remain unverified.

## Current priorities

- Keep the [deterministic histories](tests/object/history.rs) and single-device checks as regression tests. The subset sweep covers one direct replacement with whole private blocks.
- Keep the storage backend boundary independent of ironspdk and SPDK.
- [Decision 010](docs/decisions/010-object-space.md) records the post-M1 fragmentation strategy. Grouped allocation, multi-extent values, online reclamation and optional compaction remain design work.
- Use the [accelerated physical SSD comparison](docs/validation/2026-12-28-ssd-crc.md) as the performance baseline. Investigate repeated leaf decoding and allocation for small GETs and separate buffer copies from device costs for large GETs. Preserve matched checksum and durability work in both candidates.
- RAID, drive replacement, steady-state performance and physical power-loss acceptance remain separate work.
