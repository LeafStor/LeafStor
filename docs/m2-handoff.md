# M2 handoff

[Progress](../PROGRESS.md) · [Roadmap](../ROADMAP.md) · [Development workflow](development.md) · [SSD runbook](ssd-testing.md)

Last updated: **2026-12-28**. Active development branch: **`m2-object-operations`**. Latest tested implementation: **`5eee09c`**. Check the current branch, working tree and subsequent commits before treating this snapshot as current.

## Status to preserve across sessions

**LeafStor is an unfinished storage prototype. M2 is not complete. The bounded metadata cache is planned but not implemented.** Passing the M1 recovery checks and recommending review of the CRC/testing changes do not mean the project or M2 is finished.

The maintainer wants a storage system for real Linux SSDs and evidence of its practical value against filesystem objects with fsync. Windows/WSL and disposable images support development; they do not replace physical-device acceptance. The current hardware path uses SPDK AIO through the Linux NVMe driver. Direct userspace NVMe and SAS acceptance remain unverified.

The current engine has serialized operations, one 16 KiB root leaf per bucket, PUT/replacement and exact GET, and contiguous values up to 1 MiB. GET rereads and decodes the leaf. Allocation is rebuilt on reopen; retired runs remain reserved until then. Concurrent reader pins and online reclamation are still M2 work.

M2 still requires multi-page namespace and extent trees, range GET, HEAD, DELETE, LIST, bounded caching and safe reclamation. Keep the allocation/reserve dependencies in [decision 010](decisions/010-object-space.md) and the [roadmap's order of work](../ROADMAP.md#order-of-work-on-fragmented-volumes). A cache experiment does not complete these operations or replace that plan.

## Cache direction and correctness

A bounded immutable **metadata** cache is an existing design choice in [decision 004](decisions/README.md#004--bound-the-metadata-cache-and-keep-allocation-explicit), the [memory plan](evaluation.md#what-has-to-stay-in-ram) and the [recovery contract](recovery.md#a-reader-that-outlives-two-commits). It is a useful next performance experiment because small GETs currently repeat a leaf read, checksum validation, decoding and allocation. The benefit is a hypothesis until measured. Payload caching and write-back acknowledgment are separate design questions.

Preserve these rules when implementing the cache:

- Key entries by volume identity, pinned view generation and page LBA. Retain immutable, validated committed pages. The retained catalog/state in today's Store is not this bounded page cache. Drop all cache state on reopen and never expose private writer pages through it.
- Bound memory explicitly, including decoded entries and bookkeeping. Budget writer staging, allocation state and scan buffers separately. Follow the planned CLOCK policy; skip pinned/loading frames and return a resource error or apply backpressure when nothing can be evicted. Do not silently grow the cache.
- Coalesce concurrent fills when concurrency is introduced. Failed loads must wake all waiters with the same error and remove the failed placeholder. Keep one-pass LIST/maintenance reads in a separately bounded pool.
- A cached page does not authorize a stale view. Continue admission/ownership checks even on hits. Reader pins must cover accepted I/O and cache fills until they drain, including after cancellation. Reuse requires that neither slot, any active reader nor staging can reach the run, with old cache handles invalidated before reuse.
- Keep both commit barriers and the acknowledgment point: referenced data durable, alternate slot durable, then root publication and success. Preserve the first-write-after-reopen stabilization barrier too. Evicting a clean cache entry writes nothing and grants no permission to reclaim its blocks.
- Implement cache behavior in the portable Rust core. SPDK buffers, runtime and FFI remain in the backend adapter; the format and public object behavior must remain backend-independent.

The current serialized Store has no concurrent-reader API. Define a reviewable implementation slice and explicitly state which concurrency/pin cases it cannot yet exercise. Do not describe planned [C08/C10 and reader/reclamation cases](verification.md) as passing tests. Any change to cache ownership, durability or scope needs the proposal described in [CONTRIBUTING.md](../CONTRIBUTING.md).

**Resolve the corruption-detection boundary before implementation.** Existing C12 checks corrupt a live leaf after OPEN and expect a reader to detect it and fence publication. A cached validated copy can delay observing later backing-media corruption until a reread. State that behavior in the cache proposal and update verification deliberately; do not silently weaken the current corruption tests.

## Next implementation and measurement steps

1. Inspect the current GET path and establish leaf-read/decode counts and bounded memory measurements. Resolve the corruption-detection question above, then add a small cache slice with explicit capacity and observable hit/miss behavior, preserving the existing serialized contract unless a separate concurrency change is reviewed.
2. Test warm hits, cold reopen, eviction under a small budget, overwrite/generation changes, failed loads, stale ownership, cancellation and eventual LBA reuse. As pins and concurrency arrive, add the outstanding-I/O and pinned-reader fault cases before enabling live reclamation.
3. Run the applicable portable, file and SPDK compatibility/recovery checks. Compare cold and warm workloads with the cache enabled and disabled, including a working set larger than the cache. Record capacity, hit rate, metadata I/O, CPU, memory and latency. Preserve the same checksum algorithm, integrity and durability guarantees, and acknowledgment point in both benchmark candidates.
4. Repeat physical comparison only through the [SSD runbook](ssd-testing.md) with device identity and exclusive ownership revalidated. Use at least the existing object sizes and five measured trials. Keep XFS direct and warm buffered reads separately labeled. Do not infer a cache speedup from the checksum speedup.
5. Continue the remaining M2 operations and allocation work. A metadata cache may reduce read/decode cost; the current copy-on-write traffic and two-flush write cost still need separate measurement and design work.

## Evidence to carry forward

The [December 28 hardware report](validation/2026-12-28-ssd-crc.md) and its [280-row comparison CSV](validation/2026-12-28-ssd-summary.csv) are the performance baseline. Both the preserved old worker and accelerated worker passed five process-kill checkpoints and fresh-process byte comparisons; all 80 measured candidate trials and 16 warm-ups passed.

| Observation | Meaning for further work |
| --- | --- |
| CRC acceleration reduced LeafStor latency by 3.1–9.7× across the measured cases | A verified CPU optimization matters on real SSDs; this does not predict a cache speedup. |
| Accelerated 1 MiB direct GET had 28.8% lower latency than accelerated XFS, with about 19% more process CPU | A specific large-read advantage was demonstrated. XFS warm buffered GET was faster. |
| XFS/fsync won the other 11 comparable latency cases | General performance advantage remains unproven. |
| A 4 KiB GET submits two reads totaling 20 KiB | The 16 KiB leaf read is a concrete cache target. These are logical backend requests, not NVMe command counts. |
| A 4 KiB PUT reads 16 KiB, writes 40 KiB in four requests and performs two flushes | Metadata caching alone cannot remove the write amplification or durability barriers. |

The [Ubuntu review record](validation/2026-12-28-ubuntu-crc.md) documents 51 portable tests passing in each of debug and release, formatting/Clippy, three adapter/worker unit tests, native AIO, file/SPDK images, two-way backend/version interchange, the image kill campaign and 22 supervisor/report tests. Its [CPU samples](validation/2026-12-28-crc-profile.csv) are separate from physical-device performance.

The physical comparison used one SSD, QD1, one client, 128 keys and a fresh 1 GiB partition. Old and new versions ran in consecutive blocks, with the new run warmer. Physical power loss, large namespaces, concurrency, RAID and steady-state reclamation remain unverified. Do not present process kills as power-loss tests or this small workload as the final architecture's performance ceiling.

Detailed raw logs and device identities remain local, ignored artifacts under `bench-results/ssd-nvme1-2026-12-28-baseline/`, `bench-results/ssd-nvme1-2026-12-28-crc/` and `bench-results/ubuntu-2026-12-28-crc/`. The committed reports, CSVs and chart preserve the shareable results. Temporary build dependencies and binaries may disappear; follow the development guide and record new provenance when rebuilding.

**Handoff recommendation:** review the completed CRC and supervisor/report changes for merge into `main`, with the linked evidence, while continuing M2 development. The maintainer decides whether to open or merge a PR. Keep this note and the progress checklist current as new capabilities and test evidence arrive.
