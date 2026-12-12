# LeafStor progress

[Home](README.md) · [Roadmap](ROADMAP.md) · [M1 requirements](docs/first-milestone.md) · [Development guide](docs/development.md)

**2026-12-12 · M1 in progress.** LeafStor can write blocks to a disposable image through SPDK, flush them and read them back in a new process. The first object engine task is to initialize a volume and reopen it safely.

## First merge review

**Keep developing on `spdk-block-foundation`.** The [current results](docs/validation/2026-12-12-block-foundation.md) cover block I/O only. Recommend a PR into `main` when all three checks below pass.

- [ ] **Write the first object.** PUT the [4,097-byte fixture](docs/first-milestone.md#demonstration-trace) into bucket `lab` under key `logs/2026/a.bin`. Verify that success follows both flushes and publication of the new root.
- [ ] **Read it back after restart.** Reopen the same volume in a fresh process. GET the object and compare its length, checksum and every byte against the independent fixture.
- [ ] **Pass the key recovery tests.** Interrupt the 8,193-byte replacement around both flushes and the slot write. Include a torn slot and flush errors. Verify the allowed version at each interruption, with no mixed bytes or premature success. See [C01–C04 and the flush error in C09](docs/verification.md#durability-pressure-and-replay).

Link each checked item to a validation record with the tested revision, backend, commands and results. Reopen a check if it regresses. A disposable image can support this review. [Full M1 acceptance](docs/first-milestone.md#exit-evidence) also requires an authorized disposable block device.

## What works

The C17 [block layer](docs/block-storage.md#current-implementation-boundary) maps 4 KiB volume blocks onto one member and leaves its first 4 MiB untouched. One writer submits one request at a time. The volume rejects invalid ranges before issuing I/O and stops accepting requests after an uncertain transfer or flush.

## Tested on Ubuntu 24.04.5 LTS

| Check | Result |
| --- | --- |
| Block simulator | All 15 tests passed, including short transfers, ownership loss and failed flushes. |
| Memory and undefined behavior checks | The same 15 tests passed with AddressSanitizer, leak detection and UndefinedBehaviorSanitizer. |
| SPDK v26.09 AIO | A new process read back the first and last volume blocks. A comparison of the entire 16 MiB image confirmed that only those two blocks changed. |

The [validation record](docs/validation/2026-12-12-block-foundation.md) documents partial coverage of [M1-01](docs/first-milestone.md#exit-evidence). Raw device ownership and physical power-loss behavior remain unverified. No performance benchmarks have been published.

## Backend portability

The simulator runs without SPDK. SPDK AIO is the only persistent backend tested so far. The next proposed experiment for [decision 009](docs/decisions/README.md#009--keep-storage-backends-replaceable) is a POSIX file adapter with deferred completions. Run the [same block tests](docs/system-verification.md#backend-compatibility) on both adapters, then write through SPDK and read through POSIX on the same image. Repeat in reverse. This experiment is pending and leaves the first merge criteria unchanged.

## Remaining M1 work

1. **Initialize and reopen a volume.** Write both root slots at generation 1 during explicit initialization. On reopen, verify the volume UUID and validate the slots before allowing writes. Leave an unfamiliar image untouched.
2. **Store one object.** Create bucket `lab`, write `logs/2026/a.bin` with 4,097 bytes and compare every byte after restart. Repeat with an 8,193-byte replacement, an empty object and a 1 MiB object.
3. **Test recovery and errors.** Interrupt the [two-flush commit](docs/recovery.md), simulate torn slot writes and check allocation recovery. Exercise size, capacity and integrity errors.
4. **Verify the device path.** Repeat the [M1 demonstration](docs/first-milestone.md#demonstration-trace) on an explicitly authorized disposable block device after confirming its identity and exclusive ownership.
