# Fragmentation and recovery experiments

[Decision 010](decisions/010-object-space.md) · [Cost model](space-model.md) · [Evaluation protocol](evaluation.md) · [Object cases](verification.md)

**Planned after M1.** These cases define experiments and pass conditions. The [current Rust checks](../PROGRESS.md#current-checks) provide no benchmark or multi-extent evidence.

## Workload matrix

Replay seeded synthetic histories on disposable images. Compare the [storage-design candidates](space-model.md): direct-or-tree layout A and staged hybrid C with identical version 1 encoding, varying only allocation. Then freeze placement and compare hybrid C against the experimental C4 inline layout. Include global virtual mapping B only with recoverable sparse mappings. Match exported capacity, durability, payloads, key order, operation sequence, concurrency, queue depth, CPU and total DRAM. Charge maintenance I/O, reserves, caches, reverse maps and recovery scratch to each candidate.

| Axis | Trials |
| --- | --- |
| Exported volume | 1 TiB, 10 TiB, 100 TiB and 1 PiB. Start with the model. Label scaled simulations, infeasible pairs and unrun cases explicitly. |
| Value sizes | Empty, 4, 16 and 128 KiB, 1 and 10 MiB, 1 and 100 GiB, 1 TiB. Include block and extent boundaries ±1 byte, enforcing the object limit. |
| Pressure | 50%, 70%, 80%, 90%, 95% and 99% unavailable. Count the union of protected, staged, withheld and fixed blocks once. |
| Layout | Sequential fill, alternating holes, independent random scatter as a null model, then fragmentation produced by churn. Start with 1 GiB groups and 1 MiB metadata chunks. |
| Memory | Cold process restart, cold metadata cache after recovery and warm replay. Constrain DRAM below, at and above the calculated rebuild budget. |

For equal offered work, report achieved occupancy and admission failures. Separately match starting occupancy and report the different logical bytes stored. Preserve each history's seed, fill order, fault schedule and image identity. Measure time to first verified GET and writable admission separately. Under memory pressure require safe refusal or bounded progress. Count logical page reads, backend submissions and observed device commands separately. Apply the [controlled comparison](evaluation.md#controlled-comparison) with at least five paired trials and a recorded warm-up.

- Write once and repeatedly GET small random and large sequential objects. Add random 4 KiB ranges straddling extent boundaries and long prefix LISTs.
- Alternate PUT and DELETE, then repeatedly overwrite a hot subset beside long-lived cold objects. Mix sizes and lifetimes. Compare accurate, shuffled and missing expiration hints.
- Sustain near-full churn for a preset number of attempted volume rewrites. Test intermittent idle periods and continuous saturation with delayed readers. Report completed work and rejected bytes so early refusal cannot masquerade as higher throughput.

## Failure campaign

Extend [C01–C12](verification.md#durability-pressure-and-replay) with faults around payload and page transfers, both barriers, slot submission, publication and reply. Include partial 4 KiB writes, reordered persistence, failed and interrupted flushes, warm restarts and loss of volatile state. Repeat on PUT, DELETE, overwrite, relocation and root advance.

Before slot submission only the previous view may survive. From submission until flush 2 succeeds either complete view may survive. Uncertain publication fences service. After flush 2 the new view must survive even without a reply. Acknowledge only after publication. Reopen twice. Compare every key, summary, requested range and payload with the independent reference. Walk both surviving graphs and compare protected intervals, pins and outstanding I/O with every reservation and reuse decision.

Apply that oracle starting with a stable previous view. During [warm restart](recovery.md#first-write-after-reopen), a cached slot from an earlier uncertain publication can still be lost. Cut before, during and after stabilization. Before it succeeds, allow the earlier operation's legal outcomes and require zero new private writes. After success the recovered view must survive the next loss.

| ID | Arrange | Require |
| --- | --- | --- |
| S01 | Offer only isolated blocks, then four free blocks starting at volume LBA 5. Grow metadata using smaller aligned batches when a whole chunk cannot fit. | Reject both invalid page layouts. In a third trial with aligned space, verify reserve ownership and no double allocation after growth. |
| S02 | Hide the sole fitting run beyond the search budget. Inject stale size hints, then coalesce adjacent eligible runs after tracing. | Distinguish search limit from proven shortage. Exhaustive search agrees with an independent bitmap. Stale hints never grant ownership. |
| S03 | PUT 10 GiB with 100 GiB free. Force 1 MiB runs, then isolated 4 KiB runs. Withhold the last required page separately. | Packed trees require 22 or 5,168 pages plus namespace and catalog. Underfunded mutations preserve the previous view. |
| S04 | Force 0–5 runs, then 508 and 509. Change page prefix, split a leaf and corrupt descriptor counts, offsets or CRCs. | Version 1 retains mode 2 for trees and rejects inline records. Check experimental format isolation, threshold transitions, exact coverage and cross-run reads. |
| S05 | Withhold 67 aligned [emergency pages](space-allocation.md#reserves-and-admission), saturate ordinary writes and cause separator growth on DELETE. Test a 66-page reserve separately, then withhold one page from a concrete dry-encoded plan. | Respect the 67-page policy floor before lending. Actual legal paths can need fewer pages. Reject unsupported height growth or an unfunded plan before publication. |
| S06 | DELETE at 11, then [advance to 12](space-reclamation.md#root-advance-under-pressure). Lose, tear or persist the advancing slot. Repeat with a pin at 10 and no other eligible gain. Corrupt the shared catalog separately. | Deletion survives. Slots 10/11 retain old blocks. A torn slot allows validated read-only access. Block a useless advance while pinned. With 11/12, trace before refill. Shared catalog damage blocks writable recovery. |
| S07 | Interrupt a trace, exhaust scratch memory or corrupt a reachable page. Flip a live allocation bit to free at the exact candidate or damage its class record. Restart with an unflushed cached slot. | Discard partial maps. Detect the bad region before reuse, fence and reconstruct. A failed reopen barrier permits no private write. |
| S08 | Pin GET at 40, relocate at 41, commit 42 and cancel GET with pending I/O. | Protect the source through the last completion and pin release. Verify tags, timestamps and bytes, then trace before reuse. |
| S09 | Overwrite or delete between owner scan and move. Inject a stale reverse entry, damaged source or lost mapping epoch. | Abort movement. Preserve committed data. Reject conflicting ownership and stop on lost authority. |
| S10 | Remove compaction scratch space or exhaust background limits. Repeat with a destination that offsets the gain. | Skip unhelpful moves, preserve emergency pages and bound admissions. Drain active work safely. |
| S11 | For B, crash during counter lease, map publication and segment cleaning. Test counter overflow, cold keys spanning ring rotation, inconsistent reverse entries and pinned old maps. | Reject overlapping rotation. Never reissue monotonic leases. Recover matching roots or fence. Rebuild validity before reuse and reject ambiguous leases. |

## Decision gates

Require zero integrity violations. Predeclare latency, memory, recovery and write budgets per workload. Report paired differences and 95% confidence intervals across independent seeds. Treat an interval spanning zero as inconclusive for an improvement claim.

- Keep grouped search if p99 allocation time falls without increasing the capacity failure rate. Measure probes and fallback scans.
- Require lower total metadata bytes per live key for inline lists while respecting GET and LIST latency limits and the write budget for splits.
- Require positive net gain in target runs after trace and fewer failed requests or lower read cost for compaction. Charge owner searches, copied paths and reserve refill. Tune thresholds on separate seeds and confirm on held-out histories.
