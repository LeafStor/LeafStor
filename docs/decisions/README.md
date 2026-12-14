# Design decisions

[Home](../../README.md) · [Architecture](../architecture.md) · [Experiments](../evaluation.md)

Decisions 001–004 cover the object subsystem through M2. Decisions 005–007 define system boundaries and record later proposals. Decision 008 selects Rust and ironspdk for implementation. Decision 009 keeps storage backends replaceable. [Decision 010](010-object-space.md) sets the direction for fragmentation and space management after M1. A proposal that supersedes a decision should preserve the original rationale, link the replacement and identify its verification cases.

## 001 · Keep full keys in one ordered B+ tree per bucket

The engine needs exact matches, arbitrary byte-prefix scans and cheap grouping. A whole-key hash can locate a candidate quickly but loses order. Keeping a second sorted index would couple every mutation to two structures. A compressed radix tree naturally shares prefixes, though a direct translation of small in-memory nodes into separate device reads risks long dependent paths.

Choose a high-fan-out B+ tree with page-local prefix compression. Store the key losslessly in the leaf alongside listing metadata. Use full internal separators initially. Revisit separator truncation or a DRAM-only accelerator if measured fan-out or point-read latency demands it. See [F02–F06 and L01–L06](../verification.md).

## 002 · Give names and payloads different layouts

Fixed-size path slots waste space. A detached string heap can add another dependent read to every cold lookup. Slotted pages put variable suffixes with compact fixed fields. Adjacent keys can refer to unrelated data runs. Direct extents avoid a mapping read for a contiguous small object. An offset-ordered extent tree keeps range lookup independent of an object's number of preceding fragments.

The 16 KiB metadata page and 1 MiB extent cap trade fan-out and checksum cost against write amplification and small-range reads. Vary both before stabilizing the layout. See [F01 and R02](../verification.md).

## 003 · Publish immutable paths through two root slots

In-place updates would require a replay protocol covering data, tree changes and allocation state. Copy-on-write makes a generation reachable with one catalog pointer. Its costs are copied ancestors, two barriers per mutation and delayed reuse. Restart reconstructs allocation by tracing protected roots. This can be slow at high object counts.

A physical next-leaf link can still point to an old page after a split. Rewriting the predecessor can force further copies. Use a stack of ancestor positions for ordered traversal instead. Revisit sibling links only with a proof covering old readers. See [L06 and C01–C07](../verification.md).

## 004 · Bound the metadata cache and keep allocation explicit

Keep committed pages on persistent media and fill immutable cache entries on demand. Pinned views and a bounded scan pool protect correctness and hot reads. A volatile bitmap costs one bit per logical block. The first allocator uses address-ordered first fit, choosing a run up to 1 MiB for payloads and four aligned blocks for a metadata page. M1 requires a complete direct run. M2 may shorten a run at fragmentation boundaries and use an extent tree. Revisit the allocator when the [memory and fragmentation measurements](../evaluation.md) justify an on-disk free-space index.

## 005 · Address objects within a volume

The device layer, pool and volume are project responsibilities. A direct member LBA in an object leaf would tie every replacement or remap to a namespace rewrite. Use volume-relative addresses in all object metadata and isolate membership metadata from the exported volume. M1 uses a fixed mapping and checks its [end-to-end device trace](../first-milestone.md). The cost is an additional address translation and an independent mapping recovery contract.

## 006 · Propose a mirror before parity protection

Start the protection experiment with two complete replicas, require both members for acknowledged writes and fence writes during degraded operation and rebuild. This sacrifices write availability and capacity efficiency. It makes the first safety question explicit. Can the system prove which member is authoritative after each interrupted update? [The RAID proposal](../block-storage.md) remains open until assembly, replacement and recovery have a verified protocol.

## 007 · Separate observed health from write authority

Use one management API for CLI and Web actions. Persist job intent before side effects and reconcile against the block service after restart. Expose metrics through bounded snapshots. A delayed dashboard or a lost scrape has no authority to resume writes, mark a member healthy or change a job result. The extra control state requires its own bootstrap and recovery plan. See [management and monitoring](../management.md).

## 008 · Use Rust and ironspdk for the data path

Use Rust on Ubuntu Linux with [ironspdk](https://github.com/ironspdk/ironspdk) for SPDK owner-thread execution and DMA buffers. Keep the block and object core independent of that runtime. Pin ironspdk and ironspdk-sys to 0.2.7, the Rust toolchain in `rust-toolchain.toml`, and SPDK v26.09 at commit `0bbb7fe4dccfb31e8d446da8822360704949d1e9`. Review the adapter against those headers when changing the dependency.

Keep LeafStor's volume boundary, 4 MiB member reserve, object format, allocation and two-flush publication contract. Use one owner thread, one I/O channel and one outstanding volume request. A write completion only completes transfer; the writer must await a successful flush at each durability barrier. A private adapter bridge supplies native flush, exclusive claim and removal notification. Keep its FFI and library-specific handles outside the core. The owner thread must not synchronously wait for its own I/O. Uncertain completion and cancellation during pending I/O fence the volume.

The image integration uses a disposable regular-file AIO bdev. A file backend and a deterministic simulator share the volume's validation and mapping code. The simulator controls volatile and durable bytes and completion timing. SPDK Malloc bdev is volatile and cannot demonstrate restart durability. Report each backend's actual [M1](../first-milestone.md#exit-evidence) and [B01–B02](../system-verification.md) checks separately; an image run does not establish hardware durability.

The file backend supports development without SPDK. The ironspdk adapter adds native build dependencies, callback ownership and backend-specific durability checks. Rust ownership does not prove persistence or cancel a submitted command: accepted requests retain their DMA allocation, context and device until completion drains. Keep the backend interface small enough to compare implementations. Revisit the adapter if it cannot establish flush or ownership guarantees, or matched measurements show that its integration cost exceeds its benefit.

SPDK Blobstore, lvol and RAID do not become LeafStor's allocator or protection policy by this decision. Adopting one later must reconcile its metadata ownership and recovery guarantees with decisions 003–006. See the [development guide](../development.md) for the initial implementation and its evidence limits.

## 009 · Keep storage backends replaceable

**LeafStor owns the storage architecture. Storage libraries are replaceable I/O backends.** Decision 008 selects ironspdk over SPDK bdev for device I/O. The same boundary applies to any future library.

The object engine uses the LeafStor volume API. LeafStor owns volume mapping, pool allocation, membership, RAID policy, the on-disk format and the [commit and recovery protocol](../recovery.md). LeafStor decides when to flush and when to acknowledge a mutation. A backend executes reads, writes and flushes and reports their outcomes through the [LeafStor backend contract](../../src/block.rs).

Keep library headers, types, error codes, device handles, event loops, DMA allocation and startup or shutdown calls inside the adapter and its application setup. The block core, object engine and public Rust interfaces must build without any particular storage library. The object engine must never branch on the selected backend. Keep library identifiers and private metadata out of the LeafStor disk format.

Using a library's native buffers throughout the engine could save copies but would tie buffer lifetime and scheduling to that library. If measurements justify zero-copy I/O, define buffer ownership and completion in LeafStor terms so another adapter can implement them.

A compatible backend must reopen the same volume without reformatting, data migration or changes to the core. Verify identity, ownership, geometry, mapping and flush guarantees before allowing writes. Refuse an unsafe binding. Switching backends cannot resolve an uncertain commit or authorize a retry. Use the [backend compatibility tests](../system-verification.md#backend-compatibility) to evaluate each implementation.

## 010 · Allocate by object and protect metadata space

The [architecture review](010-object-space.md) compares object-owned extents, a global virtual address map and a staged hybrid. Keep the version 1 mapping for M2. Add [grouped allocation and aligned reserves](../space-allocation.md) before depending on DELETE for progress. [Reclaim unreachable runs](../space-reclamation.md) before considering relocation. Inline descriptors require a separate format decision and [measured benefit](../space-validation.md#decision-gates). This refines 002 and 004. M1 stays unchanged.

## Further reading

- [Ceph's experience building a storage backend](https://www.usenix.org/publications/login/mar20/aghayev) explains the motivation for a block-native design and its engineering trade-offs.
- [PostgreSQL page layout](https://www.postgresql.org/docs/current/storage-page-layout.html) illustrates a slot array and records growing from opposite ends of a page.
- [Adaptive Radix Tree](https://db.in.tum.de/~leis/papers/ART.pdf) explores compressed paths and adaptive nodes for in-memory indexes.
- [DFTL](https://cs.uwaterloo.ca/~brecht/courses/856-Topics-In-Computer-Systems-2009/Possible-Readings/io/dftl-flash-asplos-2009.pdf) motivates demand-based caching of address translations.
- [NVMKV](https://www.usenix.org/conference/atc15/technical-session/presentation/marmol) explores direct hashing into sparse logical address space with specialized FTL support.

These sources informed the choices. None establishes a performance result for LeafStor.
