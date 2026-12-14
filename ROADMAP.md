# Roadmap

[Home](README.md) · [System architecture](docs/architecture.md) · [First milestone](docs/first-milestone.md) · [Contribute](CONTRIBUTING.md)

Each milestone defines a deliverable and the evidence required to complete it. See [project progress](PROGRESS.md) for the current implementation, test results and next steps.

LeafStor uses Rust, with ironspdk behind the [replaceable storage backend interface](docs/decisions/README.md#009--keep-storage-backends-replaceable). The core and deterministic simulator build without SPDK.

| Stage | Deliverable | Exit evidence |
| --- | --- | --- |
| M1 · One device | Local block layer, one volume, catalog, root leaf, PUT, GET and two-slot recovery | [M1-01 through M1-05](docs/first-milestone.md#exit-evidence), including a real disposable block-device round trip. Use images for repeatable failure injection. |
| M2 · Object operations | Multi-page B+ tree, extent tree, range reads, HEAD, DELETE, LIST, bounded cache and safe reclamation | [Object cases](docs/verification.md) and a reproducible [cost comparison](docs/evaluation.md) with equivalent durability. |
| M3 · Block management | Stable membership, pool allocation, multiple thick volumes, exclusive ownership and durable configuration | [B01–B04](docs/system-verification.md), non-overlap proof, restartable imports and a read-only inventory API. |
| M4 · Protection | Two-member mirror, fencing, degraded reads, rebuild with writes paused and scrub | [P01–P05](docs/system-verification.md) and a reviewed protocol for partial publication and ambiguous imports. No parity RAID claim. |
| M5 · Operate the system | Management API, CLI, durable jobs, access control, audit, metrics, alerts and Web console | [A01–A07](docs/system-verification.md), a complete drive-replacement rehearsal and an outage exercise with unavailable monitoring. |

Local counters and failure diagnostics belong in M1. A read-only UI and metrics prototype can start once inventory exists. M5 brings those pieces together with safe administrative actions. A network object protocol can develop alongside the local system once its semantics are specified. Neither a full S3 service nor an external block protocol is a prerequisite for M1.

## Order of work on fragmented volumes

Keep [M1](docs/first-milestone.md) small. Preserve its direct run, reopen and crash fixtures as regression tests. [Decision 010](docs/decisions/010-object-space.md) orders later work by the evidence each step needs.

1. Build an independent allocator model on synthetic bitmaps. Check alignment, run accounting, complete reservation, rollback and reserve exhaustion against [S01–S05](docs/space-validation.md#failure-campaign). Keep first fit as a control.
2. Add version 1 multi-page namespace and extent paths, streaming PUT and verified range GET. Track allocation cost and fragmentation locally. Validate ordinary admission before exposing DELETE under pressure.
3. Protect pinned readers, trace both slots, enforce DELETE headroom and test recovery from a pressure-driven root advance. Exercise HEAD, LIST, DELETE, overwrite and cache limits together. Require the M2 object cases.
4. Compare grouped placement against first fit on identical histories. Evaluate a new inline format, optional live compaction and placement hints independently. None is a prerequisite for M1. Introduce expiration hints only with defined lifecycle semantics.

Coarse placement belongs to M3 or later. Keep protection, replacement and management at their existing milestones. Collect bounded local measurements before exporting monitoring data in M5.

## Good first reviews

- **Can M1 survive a crash?** Track the 4,097-byte object and its 8,193-byte replacement across both flushes. Identify exactly when success becomes safe.
- **Can an object overwrite a disk label?** Translate the first and last volume LBAs to member blocks. Try ranges that overflow or cross a volume boundary.
- **Can LIST drop an object?** Give an example with a delimiter group, a key exactly at its successor and a limit of one. Show each cursor position.
- **Can two copies disagree?** Trace a completed first-member slot write and a failed second-member flush. State what evidence would make reads safe after restart.

## Beyond the first local system

Parity layouts, online rebuild with foreground writes, thin provisioning, multi-node ownership, distributed replication, S3 versioning and network block exports each require a separate design decision. Distributed consistency requires a separate ownership and commit protocol across hosts.
