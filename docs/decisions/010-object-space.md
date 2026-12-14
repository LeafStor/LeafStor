# 010 · Allocate by object and protect metadata space

[Decisions](README.md) · [Allocator](../space-allocation.md) · [Reclamation](../space-reclamation.md) · [Cost model](../space-model.md) · [Test plan](../space-validation.md) · [Sources](../space-references.md)

**Accepted direction for work after M1 · 2026-12-12.** Keep the ordered namespace and object-owned volume extents. Adopt the staged hybrid (candidate C below), starting with the direct-or-tree layout's version 1 encoding, grouped free-space search, aligned metadata reserves and nonmoving reclamation. Keep a direct locator for one run. Use the version 1 extent tree from two runs onwards in M2. Test inline lists separately before spending a format version on them. Keep live data movement optional. This refines decisions 002 and 004 and preserves 003, 005 and 009.

## What breaks first

- **An object needs more than a large hole.** With 100 GiB free and a largest run of 1 MiB, a 10 GiB PUT needs at least 10,240 descriptors even on an ideal placement under the 1 MiB checksum limit. Packed trees need 22 aligned pages at that count. At one 4 KiB block per run they need 5,168 pages. Neither the free byte count nor the longest run says how many metadata pages will fit.
- **DELETE also allocates.** Alternating occupied and free 4 KiB blocks can leave half the data area free and zero usable 16 KiB pages. Even a run of four blocks starting at LBA 5 cannot hold an aligned page. An overwrite needs the old and new graphs to coexist. A deletion can grow an internal separator and split a page. The surviving older slot can retain the deleted value after success.
- **The second run is expensive.** In version 1 a split 8 KiB value needs a dedicated 16 KiB extent page on top of its namespace entry. But adding descriptors to every affected leaf can increase split rates, LIST traffic and cache misses. Measure the distribution of runs per key before changing the decoder.
- **Rebuild cost limits scale.** A bitmap alone costs 32 GiB per PiB. Reconstructing ownership, holding old views and validating cross-generation sharing require separate memory. A fast group directory does not remove this cost.

M1's [first fit](../../src/allocator.rs) and reopen-only reuse remain the baseline. The [current Rust checks](../../PROGRESS.md#current-checks) establish no performance or long-running fragmentation result.

## Candidates under the same contract

The letters A, B and C identify storage-design candidates for the Rust engine: direct or per-object tree, global virtual mapping, and a staged hybrid, respectively.

Use the same synthetic keys, logical bytes, exported volume capacity, checksum spans, ordered listing, two-slot durability, protection policy, pinned readers, total memory limit and occupancy history. Charge every persistent index, cache, spare block, background write and barrier. Keep a common namespace record budget in the [arithmetic](../space-model.md). Give B an ordered sparse **range** map. Use the same free-space policy for A and C when comparing encodings. Vary the allocator independently against M1 first fit.

| Operation | A · Direct or per-object tree | B · Virtual range and global translation | C · Staged hybrid |
| --- | --- | --- | --- |
| Small PUT | One leaf locator for one run. Second run adds one tree page | Allocate virtual interval, update global ranges and cleaning metadata | Same as A today. Inline candidate adds 16 bytes per extra run for 2–4 runs |
| Small GET | Direct needs no extent page | One translation path even for one block on a cold cache | Direct and experimental inline need no extent page |
| Large PUT | Build private extent pages sequentially by offset | Sequential backing writes possible. Persist global map changes and reverse ownership | Same tree as A. Prefer longer reusable runs |
| Large GET | Walk only this object's mapping in offset order | Scan its virtual interval. Physical reads may scatter | Same as A above the inline threshold |
| Random range GET | Predecessor seek, verify full touched extents | Seek in global tree, verify equivalent checksums | Short list scan or A's seek. Same checksum cost |
| Prefix LIST | Namespace only | Namespace only if size and tag stay there | Larger inline cells can touch more leaves |
| DELETE | Publish removal, trace old references later | Retire interval and its backing runs only after all protected map views expire | A plus reserved DELETE workspace and pressure recovery |
| Overwrite | New payload, object map and path. Old view survives | New virtual range and mapping version coexist with old | A plus size-aware placement and protected headroom |

| System cost | A | B | C |
| --- | --- | --- | --- |
| DRAM and cache | Bitmap plus demand-cached per-object paths | Global map cache, valid bits, summaries and reverse records compete with namespace | Bitmap, small group directory and bounded hot summaries. Inline competes with leaf density |
| Metadata and space amplification | Partly empty extent pages, block tails and retired runs | Can pack many short mappings together. Pay for reverse state and cleaning reserve | Avoid some sparse pages if inline wins. Pay aligned headroom and potentially more leaves |
| Read amplification | Extra page at run two | Mapping misses on all data paths | Inline may avoid one miss. Tree height and full-extent verification still matter |
| Write amplification | Copy changed paths. Relocation also changes ancestors | Shared map paths and segment cleaning. Moving a run can spare the namespace | Fewer extent writes for short lists unless splits dominate. Movement charged separately |
| Fragmentation and search | Can use isolated blocks. First fit can scan the whole bitmap | Append is cheap while empty segments last. Victim utilization controls the cliff | Group summaries skip poor candidates. Many tiny runs still cost descriptors |
| GC and compaction | Trace without copying. Find owners before moving | Sequential segment reuse may require copying survivors and checking reverse entries | Trace first. Move only for a measured improvement in usable runs |
| Restart and power loss | Validate both slot graphs. Rebuild ownership | Couple namespace, mapping, counter and cleaner recovery. Stale reverse hints cannot confer ownership | A plus regenerate summaries and restore reserve policy before ordinary writes |
| Concurrent access | Reader pins, serialized writer and publication lock | Pin matching mapping versions too. Translation updates contend with GC | A plus short group reservations. No new concurrent writers |
| Multicore growth | Independent reads. One catalog publication bottleneck | Sharding maps may help but needs coordinated commit and barriers | Partition search and observation by group. Publication remains serialized |
| RAID and replacement | Volume LBA survives member changes | Same guarantee. Extra translation cannot establish member authority | Same as A |
| Thin provisioning | Separate pool transaction and release protocol required | Sparse addressing helps express holes but still needs physical admission | Defer to the existing volume map and pool |
| Tiering and migration | Move coarse ranges below the volume or rewrite object paths | Can move small backing units independently of names | Use the existing coarse map first. Pay object rewrite only for fine movement |
| Implementation and maintenance | Few structures. Small-fragment overhead can dominate | Most coupled recovery state and coordination, especially under faults | Incremental algorithms, extra admission tests. A new format adds a compatibility burden only if adopted |

## Why a bigger virtual address space cannot ensure progress

**Circular example.** Fill a 3 TiB virtual address space over 1 TiB of backing with churn, leaving one permanent 4 KiB object at every 1 GiB boundary. Those 3,072 objects occupy just 12 MiB. No 1 GiB virtual interval is free even across wrap. Moving the backing blocks preserves the occupied virtual addresses. Sequential rotation needs a compatible hole, a mechanism to rename ranges, or a fragmented virtual allocation scheme. Multiplying capacity again merely postpones the example.

**Monotonic alternative.** A 64-bit counter in 4 KiB units spans 64 ZiB. Check ceiling division, interval end and additions without wrap. Do not convert unbounded virtual offsets to 64-bit byte addresses. An absolute no-reuse promise requires persisting a high-water mark *before handing out* a range, including across aborted PUTs. Lease batches durably, skip the unused tail after a crash, validate against every surviving mapping and fence on ambiguous state or exhaustion. Recovering the maximum live LBA forgets deleted ranges. A weaker committed-only uniqueness policy needs explicit alias and in-flight I/O rules.

B would need a stable bootstrap for its own metadata outside the mapping recursion. A sparse extent B+ tree packs live intervals better than a flat map on a sparse address axis. A radix index favors fixed aligned units but can waste nodes on isolated ranges. Either needs a consistent pair of namespace and mapping roots per view, invalidation after the last pin, and a way to reconstruct segment validity. A segment summary or physical-to-logical hint must be checked against those roots. Publish relocation and its new map with the same crash guarantees as a PUT. Keep destinations reserved until publication is settled. Extra address bits provide zero backing blocks for this work.

Defer B. Reconsider a separate mapping layer only if measured fine-grained migration or repeated namespace rewrites dominate, a coarse range map cannot meet the workload, and a prototype wins under the same memory and recovery limits. Compare host and device writes separately when software cleaning runs over an SSD. The [reference review](../space-references.md) explains the different workloads that justify continuous cleaning.

## Decision gates

1. Make the [version 1 tree](../format.md#extent-pages-kinds-4-and-5), allocation and [safe reuse](../space-reclamation.md) correct without inline lists, background copying or format changes.
2. Measure the [candidate short list](../format.md#inline-list-experiment) against the same allocator and workloads. Keep A's encoding indefinitely if the savings do not outweigh namespace churn.
3. Enable optional compaction only after the [pressure and interruption cases](../space-validation.md) demonstrate a benefit over direct reuse. Treat a persistent reverse map or a paged free-space index as a separate durability decision.
4. Keep migration and tiering within the [pool and volume contract](../block-storage.md#coarse-volume-placement). Keep storage libraries behind the existing backend interface.
