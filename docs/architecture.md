# LeafStor system architecture

[Home](../README.md) · [First milestone](first-milestone.md) · [Block storage](block-storage.md) · [Object store](object-store.md) · [Operations console](management.md)

LeafStor is a Rust storage system built from the physical devices up. It owns the device binding and I/O contract, block mapping, volume management, data protection, the object service and the tools an operator uses to run them. The initial device backend uses ironspdk over SPDK bdev for I/O transport. The first proof is a single object that can be written to one block device and read back byte for byte after restart.

This document describes the target. The [M1 contract](first-milestone.md) defines the initial deliverable. See [project progress](../PROGRESS.md) for what works today. Boxes describe responsibilities. They can share one process, one repository and one release.

## System map

```mermaid
flowchart TD
    Client["Object client"] --> Obj["Object service · keys, ranges and LIST"]
    Obj --> Vol["Block service · logical volume"]
    Vol --> Pool["Pool · volume to array ranges"]
    Pool --> Prot["Protection · single device or RAID"]
    Prot --> Dev["Device manager · identity and physical I/O"]
    Dev --> Media["Block devices"]
    UI["Web console and CLI"] --> Admin["Management API · policy, jobs and audit"]
    Admin --> Vol
    Admin --> Pool
    Admin --> Prot
    Admin --> Dev
    Obj -.-> Snap["Health and counters"]
    Vol -.-> Snap
    Prot -.-> Snap
    Dev -.-> Snap
    Snap --> Admin
    Prom["Prometheus"] -->|scrapes| Snap
    Prom --> Alerts["Alert rules and notifications"]
```

Solid arrows show calls and data exchange. Dotted arrows publish observations. A metrics scrape reads a bounded snapshot. It never starts a device scan or controls writes.

## Who owns each decision?

| Component | Owns | What survives a change below it |
| --- | --- | --- |
| Device manager | Stable member identity, exclusive claim, sector conversion, geometry, transfer errors and barriers | A device path may change without changing the member identity. |
| Protection group | Mapping array blocks to members, membership epoch, redundancy, rebuild and scrub | Replacing a member leaves array block numbers intact. |
| Storage pool | Physical capacity accounting and ownership of non-overlapping array ranges | Relocating a range must preserve its volume address and data. Online relocation is deferred. |
| Block volume | A stable, bounded LBA space, logical block size, ordered durability and I/O errors | Object references remain valid regardless of member order. |
| Object store | Bucket catalog, keys, allocation **within** the assigned volume, payload checksums, publication and reader lifetime | Changing protection needs no knowledge of keys or tree structure. |
| Management service | Desired configuration, authorization, reconciliation, jobs and audit | Restarting the console loses no committed configuration or active job identity. |
| Monitoring and Web UI | Observations, alerts, history and operator interactions | Disconnected telemetry cannot grant write authority or fabricate health. |

The block service is a component in its own right. It must pass read, write, boundary and crash tests without the object store. Its first consumer is the object store. Exporting volumes over a network would require a separate protocol and ownership decision. An object-owned volume cannot be simultaneously exposed for unrelated writable block access.

### Replaceable I/O backends

The object engine addresses a LeafStor volume in 4 KiB blocks. The block core translates each request to member byte offsets and lengths. An adapter implements the Rust [`Backend` trait](../src/block.rs) and returns LeafStor outcomes. Only the adapter and its application setup need to know which library performs the I/O.

The Rust implementation on Ubuntu runs the same volume logic with a deterministic simulator, a file backend and an ironspdk adapter over SPDK bdev. The core crate forbids unsafe Rust and builds without SPDK. Native FFI and the private ABI bridge stay inside the [ironspdk adapter crate](../crates/leafstor-ironspdk). [Decision 008](decisions/README.md#008--use-rust-and-ironspdk-for-the-data-path) defines the implementation tools. [Decision 009](decisions/README.md#009--keep-storage-backends-replaceable) defines what must stay independent of them.

## Keep the two allocators separate

The **pool** grants a volume an address range. The **object allocator** manages free blocks inside that volume. When an object is deleted, the space becomes reusable inside the volume only after its old readers and protected roots expire. The pool still owns the same physical reservation. A future thin-provisioned pool would need explicit discard, crash ordering and overcommit policies.

M1 collapses pool and protection to a fixed mapping of one volume onto one member. A structure can be implicit at this stage. Its ownership must still be unambiguous. See the [worked address translation](block-storage.md#worked-address-translation).

[Decision 010](decisions/010-object-space.md) keeps fine-grained fragmentation inside the object volume. A namespace locator resolves to volume runs, directly or through an object-specific extent tree. Allocation groups index free space without adding a translation to GET. Retain the [existing volume range map](block-storage.md#coarse-volume-placement) for any later backing migration. Live object compaction and pool relocation are separate transactions with different owners.

## Publication, configuration and service availability

A PUT uses one open volume handle and its mapping epoch from first reservation through both flushes. A topology change must stop new admissions, drain outstanding operations and establish exclusive ownership before replacing a mapping. An old handle cannot write through a new epoch. A request with uncertain persistence is never acknowledged as successful.

| Durable identity | Authority | Meaning |
| --- | --- | --- |
| Object-store generation | Alternating object superblocks inside the volume | Which namespace root readers can observe |
| Mapping or membership epoch | Block layer and protection metadata | Which member set and block mapping may serve this volume |
| Configuration revision and job ID | Management service | Which user intent was accepted and how far reconciliation progressed |

Counters in different rows cannot be compared to pick a winner. Recovery establishes an authoritative block mapping first, validates the object roots next, then reconciles management jobs against observed state. The controller must be able to discover devices and read its bootstrap state even when the managed object volume is offline.

The object data path may continue during a UI or monitoring outage while its ownership and mapping remain valid. Lost ownership, an ambiguous mapping or an uncertain flush stops writes. A green dashboard cannot override the storage layer.

## Scope and open decisions

- The initial deployment target is one host. A future multi-node design needs fencing, membership, a failure-domain model and a separate distributed commit protocol. RAID alone provides no node failover.
- The first proposed redundant layout is a two-device mirror. Parity layouts require a separate write-hole recovery design and fault campaign.
- The management API is authoritative for live state and jobs. Prometheus is proposed for metrics and alert evaluation. The Web console presents both sources with freshness information.
- Rust, Ubuntu Linux and ironspdk over SPDK bdev are selected for the data path. Network transports, the user interface framework, configuration store and packaging remain open. See the [roadmap](../ROADMAP.md) for the order in which those choices become necessary.
