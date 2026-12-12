# Roadmap

[Home](README.md) · [System architecture](docs/architecture.md) · [First milestone](docs/first-milestone.md) · [Contribute](CONTRIBUTING.md)

**Current state · design review.** All milestones are planned. The first milestone is to write an object to one block device and read it back after restart. Start the data path now. Management and monitoring have defined interfaces so they can grow without changing that first success criterion.

| Stage | Deliverable | Exit evidence |
| --- | --- | --- |
| M1 · One device | Local block layer, one volume, catalog, root leaf, PUT, GET and two-slot recovery | [M1-01 through M1-05](docs/first-milestone.md#exit-evidence), including a real disposable block-device round trip. Use images for repeatable failure injection. |
| M2 · Object operations | Multi-page B+ tree, extent tree, range reads, HEAD, DELETE, LIST, bounded cache and safe reclamation | [Object cases](docs/verification.md) and a reproducible [cost comparison](docs/evaluation.md) with equivalent durability. |
| M3 · Block management | Stable membership, pool allocation, multiple thick volumes, exclusive ownership and durable configuration | [B01–B04](docs/system-verification.md), non-overlap proof, restartable imports and a read-only inventory API. |
| M4 · Protection | Two-member mirror, fencing, degraded reads, rebuild with writes paused and scrub | [P01–P05](docs/system-verification.md) and a reviewed protocol for partial publication and ambiguous imports. No parity RAID claim. |
| M5 · Operate the system | Management API, CLI, durable jobs, access control, audit, metrics, alerts and Web console | [A01–A07](docs/system-verification.md), a complete drive-replacement rehearsal and an outage exercise with unavailable monitoring. |

Local counters and failure diagnostics belong in M1. A read-only UI and metrics prototype can start once inventory exists. M5 brings those pieces together with safe administrative actions. A network object protocol can develop alongside the local system once its semantics are specified. Neither a full S3 service nor an external block protocol is a prerequisite for M1.

## Good first reviews

- **Can M1 survive a crash?** Track the 4,097-byte object and its 8,193-byte replacement across both flushes. Identify exactly when success becomes safe.
- **Can an object overwrite a disk label?** Translate the first and last volume LBAs to member blocks. Try ranges that overflow or cross a volume boundary.
- **Can LIST drop an object?** Give an example with a delimiter group, a key exactly at its successor and a limit of one. Show each cursor position.
- **Can two copies disagree?** Trace a completed first-member slot write and a failed second-member flush. State what evidence would make reads safe after restart.

## Beyond the first local system

Parity layouts, online rebuild with foreground writes, thin provisioning, multi-node ownership, distributed replication, S3 versioning and network block exports each require a separate design decision. Distributed consistency requires a separate ownership and commit protocol across hosts.
