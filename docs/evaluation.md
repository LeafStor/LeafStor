# Memory budget and evaluation plan

[Architecture](architecture.md) · [Format](format.md) · [Verification](verification.md)

These experiments evaluate the single-device object path after M1. The estimates below count object-volume traffic. Future protected layouts must also measure physical member traffic, verification and rebuild overhead at the same logical workload.

The numbers below are arithmetic examples or proposed test settings. The separate [initial cost experiment](validation/2026-12-13-object-cost.md) reports measured serial PUT/GET costs for small namespaces on WSL ext4; it does not validate the broader M2 workloads proposed here. No performance advantage was established in that run. The design is worth keeping only if measurements justify its complexity.

The [fragmentation model](space-model.md) extends this baseline through 1 PiB. It compares object trees, global mapping and short inline lists. Use the [workload matrix](space-validation.md#workload-matrix) and [allocation measurements](management.md#object-space-observations) to separate encoding costs from placement and reclamation.

## What has to stay in RAM?

The catalog, active root handles, writer reservations and the allocation bitmap have explicit budgets. Keep the top levels of busy buckets warm within a fixed quota. Load lower metadata pages on demand. Do not pin every bucket's entire tree.

- Key cached pages by volume, view generation and LBA. The simple key prevents stale hits when an LBA is reused. It also loses cross-generation hits on unchanged pages. Measure that cost under frequent PUTs before attempting shared immutable-page identities.
- Use a bounded CLOCK cache. A hit sets the reference bit. Eviction skips pinned and loading frames, clears a set bit on the first pass and chooses an unreferenced clean frame. Coalesce simultaneous misses for a page into one read. On load failure wake every waiter with the same error and remove the failed placeholder.
- Keep a small separate pool for one-pass LIST and maintenance reads. Promote to the general pool only on reuse. Record hit rates by level and operation. Unpin a page after extracting a stable cursor position.
- A clean committed frame can be dropped without writing. Private writer pages use their own bounded staging buffers. A new page may be written to reserved space before commit, but cannot become visible through the read cache. If no frame is evictable, apply backpressure or return a resource error. Do not depend on OS swap to enforce the budget.

### One billion keys in one bucket

Consider a synthetic dataset of 128-byte keys. Suppose each leaf holds 128 records with a 100-byte shared prefix and 28-byte suffixes. The leaf consumes `128 + 100 + 128 × (4 + 64 + 28) = 12,516` bytes. Internal pages store full separators. An average fan-out of 80 occupies `128 + 79 × (4 + 16 + 128) = 11,820` bytes. Both fit 16 KiB, with room for variation.

Compute leaf count as the ceiling of keys divided by leaf occupancy. Repeat ceiling division by fan-out until one root remains.

| Level | Pages | Size of those pages |
| --- | ---: | ---: |
| Root | 1 | 16 KiB |
| Internal 1 | 16 | 256 KiB |
| Internal 2 | 1,221 | 19.08 MiB |
| Internal 3 | 97,657 | 1,525.89 MiB |
| Leaves | 7,812,500 | 119.21 GiB |

With the catalog cached and the top three tree levels resident, **19.34 MiB of tree pages** leaves two dependent metadata page reads on a cold lookup in this model. Caching all internal pages takes about 1,545.23 MiB and leaves one. This excludes extent lookups, payload reads, allocator data, cache bookkeeping, active views and scratch buffers. One logical page read need not equal one hardware command.

A 1 TiB volume with 4 KiB blocks needs 32 MiB for a one-bit-per-block allocation map. A 100 TiB volume needs 3.125 GiB. A full rebuild can temporarily require a second map plus validation state. Reserve that memory separately. At larger sizes the allocator can dominate the pinned index. A paged free-space structure is a candidate for a later experiment.

### Write cost that could disprove the idea

In the five-level example, replacing one direct 4 KiB value with no split copies five tree pages and a catalog. It also writes a 4 KiB slot and the new data. The logical device writes total **104 KiB for 4 KiB of user data**, or **26×**, plus two durability barriers. Device-internal writes and background reclamation are additional costs. This is a strong reason to measure batching or smaller pages before tuning the I/O submission API.

## Controlled comparison

Use synthetic data and disposable storage. Record the device and firmware, CPU, RAM, filesystem options, kernel, queue depth, I/O mode, power-loss protection, run seed, cache state, durability rules and exact revision. For virtual media, include host caching and flush propagation. Avoid production devices.

| Candidate | What it isolates |
| --- | --- |
| One object per file on XFS, with durable replacement and an equivalent ordered-listing contract | Cost of per-object filesystem metadata and directory operations |
| LeafStor inside one preallocated XFS file | Impact of changing the object layout while keeping the filesystem |
| Same LeafStor layout on a disposable raw device | Incremental impact of removing the mounted filesystem |

Define the file baseline's reversible key encoding and any side index before beginning. Include the cost of that index, directory synchronization and listing. Confirm that a key like `a` can coexist with `a/b`. Match acknowledgment and crash guarantees. Document any unmatched semantics and withhold comparative claims that depend on them.

1. Generate shared date prefixes, random keys, nearly identical 1,024-byte keys and a skewed hot set. Include empty objects, 4 KiB, 64 KiB, 1 MiB and 64 MiB payloads.
2. Run HEAD, GET, 4 KiB range GET, PUT, overwrite, DELETE, recursive LIST and grouped LIST independently. Then mix small overwrites with a long scan at 50%, 80% and 95% occupancy.
3. Sweep 4, 16 and 32 KiB metadata pages as **separate experimental formats**. Sweep the metadata budget, writer batch size and concurrency separately. Compare cold startup with warm steady state. Run at least five measured trials after a recorded warm-up.
4. Report request rate and p50, p95, p99 and p99.9 latency with sample counts. Include CPU time per operation, peak RSS, index and allocator bytes, logical device bytes per user byte, metadata I/O per request, flush latency, page splits, reclaim pauses and time to reopen.
5. Publish raw counters and the spread across trials. Distinguish host write amplification from NAND write amplification. Claim the latter only with appropriate device telemetry.

## Decision rules

A failed integrity or crash test invalidates the performance run. If the image and raw adapters perform similarly under matched durability, retain the safer image path for development. If random keys erase compression gains, report that workload separately. If write traffic dominates, evaluate group commit and page size with the same crash oracle. Do not add a second index without a measured bottleneck and an atomic update plan.
