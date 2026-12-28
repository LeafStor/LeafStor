# [![LeafStor](docs/assets/leafstor-banner.jpeg)](docs/assets/leafstor-banner.jpeg)

[Progress](PROGRESS.md) · [Roadmap](ROADMAP.md) · [Architecture](docs/architecture.md) · [On-disk format](docs/format.md) · [Contribute](CONTRIBUTING.md)

**LeafStor is an open-source storage system written in Rust, currently in development.** The banner shows the planned architecture, from block I/O to the operator's console.

LeafStor targets Linux servers with NVMe or SAS SSDs for experiments and future releases. The [hardware test harness](docs/ssd-testing.md) currently supports NVMe namespaces only. SAS support and acceptance are pending.

I want to build the block layer, manage disks and volumes, protect data with RAID, and serve objects directly from that storage. The same system should let an operator see a failed drive, understand which volumes are affected and follow a replacement through rebuild and verification.

**First milestone.** Put one object on one block device. Restart the process. Read back every byte. The [M1 specification](docs/first-milestone.md) defines the smallest slice that can demonstrate this.

The Rust engine stores keys, metadata and payloads directly in a LeafStor block volume. The [physical NVMe test](docs/validation/2026-12-26-ssd.md) recovered exact object bytes after five process-kill checkpoints on an exclusively claimed disposable SSD partition. The earlier [zram test](docs/validation/2026-12-26-m1.md) remains separate memory-backed evidence. Physical power-loss durability is unverified.

The [Ubuntu image test](docs/development.md#object-image-test) uses an ironspdk adapter over SPDK AIO to supply a disposable block member. The core also runs with a deterministic simulator and a file backend, without SPDK. The object engine uses no per-object files or host directory index.

The [updated SSD comparison](docs/validation/2026-12-28-ssd-crc.md) measured 3.1–9.7× LeafStor speedups after checksum acceleration. Against filesystem objects using the same accelerated checksum, LeafStor's 1 MiB direct reads had 28.8% lower latency with about 19% more process CPU. XFS/fsync still led the other 11 comparable workloads. The current prototype demonstrates recovery, backend independence and a specific large-read advantage; general performance advantage remains an open goal. The [test workflow](docs/ssd-testing.md) is opt-in and requires an explicitly authorized disposable device.

The CPU profiles on [WSL2](docs/validation/2026-12-27-crc.md) and the [EPYC server](docs/validation/2026-12-28-ubuntu-crc.md) measure checksum and simulator costs separately from the physical SSD results.

See [project progress](PROGRESS.md) for the [first merge checklist](PROGRESS.md#first-merge-review) and [decision 009](docs/decisions/README.md#009--keep-storage-backends-replaceable) for the replaceable I/O backend contract.

## Why I started this

My background is in block storage, including distributed storage systems, all-flash arrays and SSD firmware. As I explore object storage, I keep coming back to what happens after a PUT.

If the engine already knows the key, the size and when a new object should become visible, why turn that key into a filesystem path and ask another layer to manage it all over again? I want to see how much we can simplify by owning placement, indexing and recovery together. I also want to measure what that choice costs.

Using AI feels like having a small team of my own. Whenever I have spare AI tokens, I use them to keep building LeafStor.

You're welcome to join in. One good counterexample can save us a month of building the wrong thing. While the ground rules are still taking shape, please be your own first reviewer. Read every line you submit, check your claims and be ready to explain what could break. I hold myself to the same standard.

## How the system fits together

```mermaid
flowchart TD
    O["Object service"] --> V["Block volumes"]
    V --> P["Storage pool"]
    P --> R["Single device or RAID group"]
    R --> D["Physical block devices"]
    U["Web console and CLI"] --> A["Management API and jobs"]
    A --> V
    A --> R
    O -.-> H["Health and metrics"]
    R -.-> H
    H --> A
    M["Prometheus"] -->|scrapes| H
```

The first volume has a fixed mapping to a single device. Later, a storage pool can map the same volume addresses onto a protected group. The object service keeps its keys and block references when a drive is replaced. The console can report degraded protection even if reads still succeed.

## Where the name comes from

The **Leaf** in LeafStor comes from the leaf pages of a B+ tree. **Stor** is short for storage. A leaf entry holds an object's key and a **logical block address** (LBA) within its volume. The leaf can store `photo/2026/` once and keep just `a.jpg` and `b.jpg` in its entries. The two payloads can be thousands of blocks apart.

The following examples describe the intended object service across M1 and M2.

| Request | What the engine would do |
| --- | --- |
| GET `photo/2026/b.jpg` | Seek the exact key, check the full name and read its extent at LBA 32768. |
| LIST `photo/2026/` | Seek the lower bound and walk adjacent keys. The leaf holds the listing fields. |
| LIST `photo/` with delimiter `/` | Emit `photo/2026/` once and seek past that entire group. |
| Overwrite `a.jpg` | Write new data and replacement pages, then publish one new catalog root. Existing readers keep their old view. |

The object design uses **16 KiB metadata pages**, **4 KiB logical blocks** and copy-on-write publication. M2 adds a bounded metadata cache. These are testable choices. The main risk is that copying an entire path for a small PUT may outweigh the savings from bypassing the filesystem.

## Where to start

| If you want to know… | Read |
| --- | --- |
| Which components own data, policy and health | [System architecture](docs/architecture.md) |
| What to build first and how to demonstrate it | [One object on one device](docs/first-milestone.md) |
| How a volume maps to disks and survives a replacement | [Block storage and RAID proposal](docs/block-storage.md) |
| How operators check health and manage a rebuild | [Management, monitoring and Web UI](docs/management.md) |
| How a key resolves to a volume LBA | [Object store](docs/object-store.md) |
| How to use fragmented space and still leave room for DELETE | [Space allocation decision](docs/decisions/010-object-space.md) and [cost model](docs/space-model.md) |
| Exactly where the path string lives | [Page layout and a byte-level example](docs/format.md) |
| Prefix scans, pagination and overwrites | [Operations and examples](docs/operations.md) |
| When old blocks are safe to reuse after a crash | [Commit, recovery and reclamation](docs/recovery.md) |
| How much RAM the tree needs and what to measure | [Memory model and experiments](docs/evaluation.md) |
| Which alternatives we considered | [Design decisions](docs/decisions/README.md) |
| What would falsify the design | [Object cases](docs/verification.md), [system cases](docs/system-verification.md) and [roadmap](ROADMAP.md) |

## Help test the idea

A useful first contribution is a small example that breaks a design rule. Try a prefix boundary, a failed mirror flush or a drive replacement after a stale inventory check. [Open a focused issue or pull request](CONTRIBUTING.md). Please keep confidential material and real device images out of the repository.

The project is maintained through review. Spam, harassment, unreviewed bulk changes and attempts to bypass review may be closed or restricted. See the [code of conduct](CODE_OF_CONDUCT.md) and [security policy](SECURITY.md).

## License

Copyright 2026 LeafStor contributors. Licensed under the [Apache License, Version 2.0](LICENSE). See [NOTICE](NOTICE).
