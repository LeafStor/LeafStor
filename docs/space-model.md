# What fragmentation costs

[Decision 010](decisions/010-object-space.md) · [Allocation design](space-allocation.md) · [Version 1 layout](format.md) · [Evaluation plan](evaluation.md) · [Recovery](recovery.md)

**Analytical estimates only.** The [current Rust checks](../PROGRESS.md#current-checks) cover M1 single-extent objects. These estimates size a future engine. Aligned metadata pages can run out before payload space. With packed trees, a 10 GiB PUT can need 22 to 5,168 such pages just to describe its payload.

Compare the storage-design candidates from [decision 010](decisions/010-object-space.md#candidates-under-the-same-contract) for the Rust engine. Use one bucket on the same exported volume with the same keys, payload runs, per-run checksums, immutable 16 KiB pages, 4 KiB blocks and [publication guarantees](recovery.md#format-and-publication). Vary the allocator separately.

- **A · Direct or per-object tree** uses the version 1 direct locator or a per-object extent tree.
- **B · Global virtual mapping** uses a monotonically allocated virtual range and a shared sparse forward map. Assume the same 32-byte run descriptors and 16-byte internal entries as A. Charge every nonempty value a mapping, even a single run. Price reverse indexing separately.
- **C · Staged hybrid** uses A with the proposed group allocator. Where marked **C4 · Inline experiment**, also assume the experimental inline format for two to four runs. Until that format is approved, C and A have identical mapping costs for a given placement.

## Run count and page demand

For a nonempty object of `S` bytes, the run count `E` lies between `ceil(S / 1 MiB)` and `ceil(S / 4 KiB)`. An empty object uses zero runs. A data extent can end with a partial block only at the end of the object, so the payload always consumes `ceil(S / 4096)` blocks.

For a packed tree, start with `ceil(E / 508)` leaves. Repeatedly divide by 1,017, rounding up, until one page remains. Sum all levels for page count and count the levels for height, including the leaf. Direct and inline mappings use zero extra pages. For B, apply this recurrence **once** to the sum of the mapped runs. Partially filled trees can require more pages.

| Object size | Fewest runs | A pages / height | Most runs | A pages / height | C4 pages at maximum fragmentation |
| --- | ---: | ---: | ---: | ---: | ---: |
| 4 KiB | 1 | 0 / 0 | 1 | 0 / 0 | 0 |
| 16 KiB | 1 | 0 / 0 | 4 | 1 / 1 | 0 |
| 128 KiB | 1 | 0 / 0 | 32 | 1 / 1 | 1 |
| 1 MiB | 1 | 0 / 0 | 256 | 1 / 1 | 1 |
| 10 MiB | 10 | 1 / 1 | 2,560 | 7 / 2 | 7 |
| 1 GiB | 1,024 | 4 / 2 | 262,144 | 518 / 2 | 518 |
| 10 GiB | 10,240 | 22 / 2 | 2,621,440 | 5,168 / 3 | 5,168 |
| 100 GiB | 102,400 | 203 / 2 | 26,214,400 | 51,656 / 3 | 51,656 |
| 1 TiB | 1,048,576 | 2,069 / 3 | 268,435,456 | 528,938 / 3 | 528,938 |

**100 GiB free, largest hole 1 MiB.** If 10,240 separate 1 MiB holes are available for data, the 10 GiB PUT needs another 21 extent leaves and one root, or 352 KiB. If every selected hole is 4 KiB, the map needs 5,161 leaves, six internal pages and a root, or 80.75 MiB. At the 1 TiB object limit, the latter pattern needs `528,417 + 520 + 1` pages, about 8.071 GiB. A 1 TiB volume cannot hold a 1 TiB object.

Check both the run inventory and the aligned page inventory before admission. Count the new namespace path, splits and catalog too. Deduct anchors, both protected graphs, pins, staging and withheld reserves from available space, counting overlaps once. Never count on releasing the old object during its replacement.

## Namespace density and cache pressure

Use the [one billion key model](evaluation.md#one-billion-keys-in-one-bucket) with 128-byte keys, a 100-byte page prefix, 28-byte suffixes and internal fan-out 80. With the first locator in the fixed record, each additional inline run occupies 16 bytes. Cell plus slot bytes are `96 + 16 × (inline runs − 1)`, or 96 for A and B. Divide 16,156 available bytes by this cost for the hard limit. Assume a common 12,288-byte cell and slot budget for modeled occupancy, rounding both down.

| Layout | Bytes per entry | Hard limit | Modeled keys per leaf | Namespace GiB at one billion keys | Leaves for 1,000 keys |
| --- | ---: | ---: | ---: | ---: | ---: |
| A, B or no inline entries | 96 | 168 | 128 | 120.72 | 8 |
| All inline, two runs | 112 | 144 | 109 | 141.76 | 10 |
| All inline, three runs | 128 | 126 | 96 | 160.96 | 11 |
| All inline, four runs | 144 | 112 | 85 | 181.79 | 12 |

Each case has five namespace levels. The 1,000-key LIST starts on a leaf boundary and excludes lookahead, new ancestor reads and delimiter seeks. LIST and HEAD skip payload maps. At four runs, C4 avoids a separate 16 KiB extent leaf per object, while growing the namespace by about 66 bytes per key including internal levels. At 50 million keys the same assumptions give A four levels and C4 five if all keys use four runs. Measure extra splits, prefix changes and cache misses on the same trace before choosing an inline limit. With a 128 MiB leaf-only cache, 8,192 frames cover at most 0.49% of the 1,677,722 leaves in the 1 TiB capacity example below under uniform independent access. A warm cache on skewed keys can behave very differently.

## Capacity and translation

Each row uses one 4 KiB value per key, consuming 80% of exported bytes in **payload alone**. For capacity `V` bytes, set `N = floor(0.8 × V / 4096)`. The namespace uses 128 entries per leaf. Apply the ceiling recurrence above with internal fan-out 80. A and C need no separate map here. B stores one forward entry per object. Sizes include page slack from rounding. They exclude alternate generations, catalog, anchors and reservations.

| Volume | Keys | Namespace pages / height | Namespace GiB | Sparse B pages / height | Sparse B GiB | Flat 8-byte map GiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 TiB | 214,748,364 | 1,698,962 / 5 | 25.92 | 423,150 / 3 | 6.46 | 2 |
| 10 TiB | 2,147,483,648 | 16,989,588 / 5 | 259.24 | 4,231,494 / 4 | 64.57 | 20 |
| 100 TiB | 21,474,836,480 | 169,895,861 / 6 | 2,592.41 | 42,314,910 / 4 | 645.67 | 200 |
| 1 PiB | 219,902,325,555 | 1,739,733,591 / 6 | 26,546.23 | 433,304,657 / 4 | 6,611.70 | 2,048 |

A flat address-only array costs `8 × V / 4096` bytes at 1× address space. Triple it for 3×. Indexing all 64-bit LBAs would take 128 EiB before checksums or validity. A sparse tree depends on retained mappings. At 1 TiB and the same payload fraction, using 1 MiB objects in full runs reduces its 423,150 pages to 1,655. A hypothetical reverse record of 16 bytes per mapped run adds 3.2 GiB in the 4 KiB case, before indexes and protection.

For the existing [pool map](block-storage.md#pools-and-volumes-after-m1), 32 bytes per entry covering 16, 64 or 256 MiB would cost 2 GiB, 512 MiB or 128 MiB per PiB, respectively. This assumes fixed units without coalescing, tree overhead or redundancy. Migrating a whole unit for one hot block can move 4,096 to 65,536 blocks.

## RAM and allocation search

A 1 GiB group has 262,144 blocks, a 32 KiB bitmap, a 128-byte descriptor and ten bits in the group selection directory. A hot group's 1,024 chunk summaries add 8 KiB on demand.

| Volume | Groups | All bitmaps | Descriptors | Ten group bitsets |
| --- | ---: | ---: | ---: | ---: |
| 1 TiB | 1,024 | 32 MiB | 128 KiB | 1.25 KiB |
| 10 TiB | 10,240 | 320 MiB | 1.25 MiB | 12.5 KiB |
| 100 TiB | 102,400 | 3.125 GiB | 12.5 MiB | 125 KiB |
| 1 PiB | 1,048,576 | 32 GiB | 128 MiB | 1.25 MiB |

Add upper directory levels, bookkeeping, validation state, caches and writer buffers. A second complete rebuild bitmap alone adds another 32 GiB at 1 PiB. Caching 4,096 chunk-summary arrays adds 32 MiB. Grouping can reduce search work while keeping the one-bit-per-block cost. For limited DRAM, bound volume size until a paging and restart design has been validated.

Scanning one group can examine 4,096 bitmap words of 64 bits each. Scanning a flat bitmap for a failed fit on 1 PiB can examine 4,294,967,296 words. A single threshold bitset spans 16,384 words there. Exact summaries can skip unsuitable groups, but threshold rounding can still produce false candidates. Measure groups, chunks and words inspected per run, including retries. A bounded probe that gives up early cannot prove exhaustion.

### Why leave room for metadata?

In a deliberately scattered mixed group, suppose each block is independently unavailable with probability `u`. Set `f = 1 − u`. Each disjoint aligned four-block window is usable with probability `p = f⁴`. Across `M = 65,536` windows, the expected number of fits is `M × p`. A naive scan stops on success or at the end of the group. Its expected probe count is `(1 − (1 − p)^M) / p`.

| Unavailable | Mean free GiB per TiB | Mean aligned fits per GiB | Mean probes | Probability of zero fits per GiB |
| ---: | ---: | ---: | ---: | ---: |
| 50% | 512 | 4,096 | 16 | <0.001% |
| 70% | 307.2 | 530.84 | 123 | <0.001% |
| 80% | 204.8 | 104.86 | 625 | <0.001% |
| 90% | 102.4 | 6.55 | 9,986 | 0.142% |
| 95% | 51.2 | 0.4096 | 53,774 | 66.39% |
| 99% | 10.24 | 0.00065536 | 65,515 | 99.93% |

At 99%, even a whole scattered TiB has `(1 − 0.01⁴)^(2^26) ≈ 51.1%` probability of **no aligned page**. At 50%, an alternating used/free pattern has exactly zero fits. Contiguous placement and protected page reserves change this distribution. Compare those cases at equal occupancy. Do not infer a safe watermark from average free bytes.

## Read and write traffic

Assume a single device, a resident catalog, no payload cache, one request per page or run, no retries, merging or prefetch. For a maximum transfer of `Q` blocks, a request for `b` blocks takes `ceil(b / Q)` commands in this model. A metadata miss costs `ceil(4 / Q)` commands. Count flushes separately. Actual [backend splitting](block-storage.md#volume-contract) and device behavior require measurement.

Consider 100 million 16 KiB objects on 10 TiB, each in four isolated blocks. Namespace height is five for every candidate. A uses one extent leaf per object. B packs 400 million runs into a three-level tree, with each object's four records in one leaf. C4 inlines them.

| Space in the current generation | A | B | C4 |
| --- | ---: | ---: | ---: |
| Namespace pages | 791,142 | 791,142 | 1,191,365 |
| Extra forward-map pages | 100,000,000 | 788,178 | 0 |
| Combined GiB | 1,537.95 | 24.10 | 18.18 |

B benefits from packing these short lists but adds 5.96 GiB if it stores a 16-byte reverse record per run. Compare a full GET and a fresh PUT without page splits. Assume B copies one shared-map path and stores the new map root with the catalog. Reverse updates and segment bookkeeping would add to B.

| Commands per operation | A | B | C4 |
| --- | ---: | ---: | ---: |
| Expected GET, 128 KiB maximum transfers, 80% hit probability per metadata page | 5.2 | 5.6 | 5.0 |
| Cold GET, 128 KiB maximum transfers | 10 | 12 | 9 |
| Cold GET, worst split into one-block transfers | 28 | 36 | 24 |
| PUT writes, 128 KiB maximum transfers, excluding lookup reads and two flushes | 12 | 14 | 11 |
| PUT bytes written, KiB | 132 | 164 | 116 |

The expected GET adds four payload commands to the sum of miss probabilities over six, eight or five pages. For cold caches, measure misses by level. PUT writes the payload, those pages, a catalog page and a 4 KiB slot. A 4 KiB direct replacement on the same five-level namespace writes 104 KiB, or 26×, without a split. DELETE still needs copy-on-write pages. The first write after reopen also pays the [stabilization flush](recovery.md#first-write-after-reopen).

In a mixed workload, sum bytes by size and operation before dividing by committed payload bytes. For example, between traces, 10,000 such overwrites reserve about 976.56 MiB of fresh blocks even for one hot key. Each consumes 100 KiB beyond the fixed slots. A no-split DELETE that rewrites the same path and catalog reserves 96 KiB before any reuse. Cold objects with no mutations add no such churn but can keep holes apart. Compare these estimates against the [workload matrix](space-validation.md#workload-matrix).

For a full cold A or C read, walk each extent page once with the ancestor stack retained. With five namespace levels and 128 KiB maximum transfers, the two 10 GiB layouts cost `5 + 22 + 81,920 = 81,947` and `5 + 5,168 + 2,621,440 = 2,626,613` commands. Under the same packed-tree assumptions, the most fragmented 1 TiB object and one-block transfers require `4 × (5 + 528,938) + 268,435,456 = 270,551,228` commands. These extremes assume a successful read and enough memory for traversal.

For a uniform aligned 4 KiB range over block-aligned runs of lengths `bᵢ` blocks, expected payload commands are `Σ(bᵢ × ceil(bᵢ / Q)) / Σbᵢ`. Lookup adds the namespace path and, for a tree mapping, one map path on a cold miss. With `Q = 32`, verifying a full 1 MiB run takes eight 128 KiB transfers. An unaligned 4 KiB range straddling two such runs can fetch 2 MiB, or 512× in payload bytes alone, and touch two map paths.

## Reclamation, cleaning and restart

Reusing safe holes incurs zero payload copies. Moving the live fraction `v` out of a segment of size `D` requires `vD` destination bytes before the old segment can be released. Once all references drain, a sequential cleaner unlocks `(1 − v)D` bytes for new writes. If every new byte depends on cleaning, steady-state payload write amplification is `1 / (1 − v)`. At victim live fractions of 50%, 70%, 80%, 90%, 95% and 99%, that gives 2×, 3.33×, 5×, 10×, 20× and 100×. Victim liveness can differ sharply from volume occupancy. A and C can [compact to join holes](space-reclamation.md#optional-compaction) with no net increase in free bytes. Report bytes moved, gain in usable run lengths, metadata rewrites and device-internal amplification separately.

For each surviving root, count reachable metadata pages `P` and run references `R`. A full traversal with a cold cache reads two slots plus the sum of page counts if each graph is visited once. For the 1 PiB small-object example, even one namespace spans about 25.92 TiB. Add B's forward map and any durable reverse index. A page scan with measured bandwidth `W` bytes/s and service rate `I` pages/s takes at least `max(16384 × P / W, P / I)` seconds. Dependencies, validation and bitmap reconstruction add work.

With fixed-size pages, a bitmap pass takes `O(P + R + V / (4096 × 64))` work for traversal and word marking, counting each covered word once per root plus run boundaries. Sorting ownership intervals for overlap validation adds `O(K log K)` work and `O(K)` records for `K` checked intervals, including any metadata intervals. Budget scratch separately. Startup checks payload references and verifies payload checksums on read. A full data scrub is a separate measurement.

At 1 PiB in the 4 KiB case, even a hypothetical 16-byte interval per payload would consume `219,902,325,555 × 16` bytes, about **3.2 TiB per graph**, before keys, metadata intervals and sorting costs. The [prototype](../src/allocator.rs) records much more owner detail. Limit writable scale to a proven recovery budget. One bounded-memory alternative is to validate disjoint LBA windows in successive walks, clipping intersecting intervals to each window while comparing their complete original descriptors. This trades RAM for repeated traversal. Validate every window and all graph invariants before enabling reuse. Benchmark recovery time before raising the limit.
