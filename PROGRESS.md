# LeafStor progress

[Home](README.md) · [Roadmap](ROADMAP.md) · [M1 requirements](docs/first-milestone.md) · [Development guide](docs/development.md)

**M1 process-restart checks passed on Linux zram.** The [M1 record](docs/validation/2026-12-26-m1.md) maps M1-01 through M1-05 to the simulator, file images, ironspdk AIO and one authorized memory-backed block device. Physical-disk acceptance remains separate.

## First merge review

The first implementation was merged in [PR #1](https://github.com/LeafStor/LeafStor/pull/1) at `613560c`. The following checks track the original merge criteria and the subsequent M1 recovery tests.

- [x] **Write the first object.** The [object tests](tests/object.rs) verify that publication and success follow both commit flushes.
- [x] **Read it back after restart.** The [image test](scripts/object-smoke.sh) independently verifies original, replacement, empty and 1 MiB values in fresh processes on both file and ironspdk backends.
- [x] **Pass the key recovery tests.** Deterministic tests cover interrupted private writes, torn slots, both flush failures, corruption, cached roots across restart, cancellation and conservative reuse. The ironspdk test also exercises real pending AIO cancellation/drain, a competing writer and injected flush-completion failures.
- [x] **Fence a stale writer and protect both roots.** The [ownership and recovery checks](docs/validation/2026-12-26-writer-fence.md) passed at `7f27735`. A rejected writer stayed fenced after a simulated handoff. Overwrites survived 19 space exhaustion cycles and a separate series of interrupted commits.
- [x] **Exercise interrupted publication on a block device.** The [device run at `c54f42a`](docs/validation/2026-12-26-m1.md#device-run) checked five process kills and byte-for-byte recovery. The memory-backed device was removed after verification.

## What works

The [object engine](src/object.rs) supports initialization, reopen, up to 128 buckets, PUT, replacement and exact GET. Each bucket has one prefix-compressed root leaf. Values range from empty to 1 MiB in one contiguous extent. A full leaf or insufficient space leaves the old root intact. Reopen validates both graphs and rebuilds allocation state. Retired blocks stay reserved until reopen.

The [block layer](src/block.rs) maps 4 KiB volume blocks onto one member, preserving the first 4 MiB. The core and simulator build without SPDK. The [ironspdk adapter](crates/leafstor-ironspdk/src/lib.rs) isolates runtime, DMA and device handles; its private ABI bridge supplies SPDK operations absent from the wrapper.

## Current checks

Revision `c54f42a` was tested with Rust 1.100.1 on Ubuntu 24.04.5 LTS under WSL2. The tests used synthetic data, disposable file images and one explicitly authorized 16 MiB zram device.

| Check | Result |
| --- | --- |
| `cargo test --locked` and `cargo test --locked --release` | All 49 tests passed in each build across 20 block, 5 file, 5 format, 3 adversarial parser and 16 object/recovery cases. |
| Recovery fault injection | All 2,048 subsets of eleven private block writes recovered the original value in the simulator. Fresh processes checked four [failed-flush image outcomes](tests/file/recovery.rs). |
| Linux zram | A new 16 MiB device rejected a competing exclusive open. Fresh workers verified the original, replacement, empty and 1 MiB values. |
| Rust formatting and Clippy | Formatting checked; portable and ironspdk targets passed Clippy with warnings denied. |
| File backend | Block and object image tests passed, including independent whole-member/format checks, identity/lock rejection and corruption with no partial GET output. |
| ironspdk 0.2.7 / SPDK v26.09 | The same image checks passed. The separately enabled AIO contract test passed cancellation/drain, descriptor lifetime, writer claim and injected first/final flush failures. |
| Backend compatibility | The [two-way script](scripts/backend-compat.py) passed file ↔ ironspdk block/object reopening, replacement, empty/1 MiB values and incompatible binding rejection. No reformatting occurs during a handoff. |

The SPDK image adapter and the separate zram harness require Linux. The zram run used the kernel block interface. It provides no evidence for physical power loss, media persistence, RAID, concurrent readers or performance.

## Current priorities

- Keep the [deterministic histories](tests/object/history.rs) and single-device checks as regression tests. The subset sweep covers one direct replacement with whole private blocks.
- Keep the storage backend boundary independent of ironspdk and SPDK.
- [Decision 010](docs/decisions/010-object-space.md) records the post-M1 fragmentation strategy. Grouped allocation, multi-extent values, online reclamation and optional compaction remain design work.
- RAID, drive replacement and acceptance on a dedicated physical test disk remain separate work.
