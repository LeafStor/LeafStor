# LeafStor progress

[Home](README.md) · [Roadmap](ROADMAP.md) · [M1 requirements](docs/first-milestone.md) · [Development guide](docs/development.md)

The Rust block and object engine supports a deterministic simulator, a disposable-file backend and an ironspdk 0.2.7 adapter over SPDK v26.09. Objects survive independent-process reopen with the same version 1 format. Raw-device acceptance is pending.

## First merge review

The first implementation was merged in [PR #1](https://github.com/LeafStor/LeafStor/pull/1) at `613560c`. The current implementation is ready for a maintainer merge review based on the checks below. Opening or merging a PR remains the maintainer's decision.

- [x] **Write the first object.** The [object tests](tests/object.rs) verify that publication and success follow both commit flushes.
- [x] **Read it back after restart.** The [image test](scripts/object-smoke.sh) independently verifies original, replacement, empty and 1 MiB values in fresh processes on both file and ironspdk backends.
- [x] **Pass the key recovery tests.** Deterministic tests cover interrupted private writes, torn slots, both flush failures, corruption, cached roots across restart, cancellation and conservative reuse. The ironspdk test also exercises real pending AIO cancellation/drain, a competing writer and injected flush-completion failures.
- [x] **Fence a stale writer and protect both roots.** The [ownership and recovery checks](docs/validation/2026-12-26-writer-fence.md) passed at `7f27735`. A rejected writer stayed fenced after a simulated handoff. Overwrites survived 19 space exhaustion cycles and a separate series of interrupted commits.

Full M1 acceptance still requires an authorized disposable block device and further fault coverage. Process restart and simulated persistence loss do not establish physical power-loss survival.

## What works

The [object engine](src/object.rs) supports initialization, reopen, up to 128 buckets, PUT, replacement and exact GET. Each bucket has one prefix-compressed root leaf. Values range from empty to 1 MiB in one contiguous extent. A full leaf or insufficient space leaves the old root intact. Reopen validates both graphs and rebuilds allocation state. Retired blocks stay reserved until reopen.

The [block layer](src/block.rs) maps 4 KiB volume blocks onto one member, preserving the first 4 MiB. The core and simulator build without SPDK. The [ironspdk adapter](crates/leafstor-ironspdk/src/lib.rs) isolates runtime, DMA and device handles; its private ABI bridge supplies SPDK operations absent from the wrapper.

## Current checks

Verified with Rust 1.100.1 on Ubuntu 24.04.5 LTS under WSL2, using synthetic data and disposable regular files.

| Check | Result |
| --- | --- |
| `cargo test --locked` | All 46 tests passed across 19 block, 4 file binding, 5 format, 3 adversarial parser and 15 object/recovery cases. |
| Rust formatting and Clippy | Formatting checked; portable and ironspdk targets passed Clippy with warnings denied. |
| File backend | Block and object image tests passed, including independent whole-member/format checks, identity/lock rejection and corruption with no partial GET output. |
| ironspdk 0.2.7 / SPDK v26.09 | The same image checks passed. The separately enabled AIO contract test passed cancellation/drain, descriptor lifetime, writer claim and injected first/final flush failures. |
| Backend compatibility | The [two-way script](scripts/backend-compat.py) passed file ↔ ironspdk block/object reopening, replacement, empty/1 MiB values and incompatible binding rejection. No reformatting occurs during a handoff. |

The SPDK adapter remains Linux-only. No raw-device, physical-power-loss, RAID or concurrent-reader acceptance is claimed. No performance improvement is established by these correctness checks.

## Current priorities

- Extend the [deterministic histories](tests/object/history.rs) to additional failure orderings, including reordered private writes. Keep device acceptance separate.
- Keep the storage backend boundary independent of ironspdk and SPDK.
- [Decision 010](docs/decisions/010-object-space.md) records the post-M1 fragmentation strategy. Grouped allocation, multi-extent values, online reclamation and optional compaction remain design work.
- RAID, drive replacement and raw-device acceptance remain separate work.
