# Space allocation inside an object volume

[Decision 010](decisions/010-object-space.md) · [Format](format.md) · [Reclamation](space-reclamation.md) · [Sizing](space-model.md) · [Verification](space-validation.md)

**Target for M2.** Keep one writer. Allocate in 4 KiB volume blocks. Keep 16 KiB pages aligned to four blocks. Never feed a member address, object byte offset or pool offset to this allocator. The [M1 allocator](../src/object_alloc.c) still uses address-ordered first fit, a bitmap, at most three pending runs and conservative retention until reopen. This design changes none of its bytes.

## Pick a search strategy

| Candidate | Work and failure mode | Decision |
| --- | --- | --- |
| Address-ordered first fit | Simple and deterministic. Repeated small requests scan the same busy prefix and can break long runs. | Retain as control. |
| Exact best fit | Can preserve big holes. Exhaustive search grows with run count and can leave tiny tails. | Use a bounded local approximation for small values. |
| Buddy | Splitting and merging power-of-two runs is cheap. A single 129-block request can tie up 256 blocks, or need several descriptors to avoid rounding. | No rounding of payload runs to powers of two. |
| Free-extent trees | Index by address for coalescing and length for selection. Good for a few long runs. Alternating holes can require one record per two blocks. Persistent roots need their own recovery. | Revisit if bitmap RAM or trace time is the measured limit. |
| Grouped hierarchical bitmap | Predictable base size, fast skipping by run class, implicit coalescing. Summary upkeep and unhelpful candidates cost CPU. | First M2 allocator. Measure both update and search traffic. |

```mermaid
flowchart TD
    R["Mutation and pinned source view"] --> P["Plan namespace and payload runs"]
    P --> G["Group summaries and eligible size classes"]
    G --> B["Check exact bitmap and aligned pages"]
    B --> A{"Whole transaction fits?"}
    A -->|Yes| C["Reserve and write private graph"]
    C --> F["Two flushes and publish alternate root"]
    F --> T["Trace both slots and pinned views when needed"]
    T --> G
    A -->|No| D["Release plan and diagnose pressure"]
```

## Group geometry and memory

Use 1 GiB groups as an initial experiment. Group `i` begins at volume LBA `i × 262144`. Clip the final group to the exported capacity. Permanently exclude LBAs 0–3 and every out-of-range bit. Neither the 4 MiB member reserve nor device geometry enters these calculations. Check multiplication, ceiling division and `count ≤ capacity − start` before indexing.

| Volatile state | Initial budget | Meaning |
| --- | ---: | --- |
| Group bitmap | 32 KiB per full group | One bit per block. Set for unavailable blocks, including permanent, live, retained and privately held space. |
| Group descriptor | 128 B target | Free count, longest eligible run, prefix and suffix lengths, count of disjoint aligned pages, 19 run counters, flags and revision. Use 32-bit counts. |
| Volume directory | Ten bitsets over groups | Nine lower bounds of 1, 2, 4, …, 256 blocks plus eligibility for an aligned metadata page. Index nonempty words recursively. |
| Hot group detail | 1,024 × 8 B per cached group | One summary per 256-block chunk. Four 16-bit fields hold prefix, suffix, maximum run and aligned page count. Evict details within a quota. |
| Classes and holds | Charge separately | Per-chunk role bits, explicit ranges for exceptional grants and reserves, planning workspace, in-flight holds and validation scratch. |

Compute run bins by `floor(log2(blocks))` from 0 through 18, within the group's eligible data space. Count each maximal run once. Combine adjacent summaries with `max(left.max, right.max, left.suffix + right.prefix)`. Extend a prefix or suffix only across a wholly eligible neighbor. Aligned page counts add across four-block-aligned boundaries. A length-four run at LBA 5 has zero complete pages. Sum full aligned windows inside `[start,end)` using `max(0, floor(end/4) − ceil(start/4))`.

Keep separate eligibility for data and metadata, excluding other classes' holds. Under the writer lock, remove the prior maximal runs from the histogram, change the bits, then insert the resulting runs, including both neighbors on free. Repair summary paths or invalidate and rebuild the affected group before relying on it. Coalesce adjacent free space across chunk edges. Consider the last suffix and next prefix explicitly at group edges for a run of at most 256 blocks. Recheck both sides under one writer. A group-local histogram alone cannot describe that fit.

Use directory entries as hints. Verify class, range and all exact bits before marking a run. Reject stale revisions and rebuild suspect summaries. An inconsistent ownership map stops allocation until a fresh protected-root trace succeeds. Never persist these accelerators as independent authority.

Protect the volatile bitmap and class and hold records with a revision and checksum per bounded region. Include volume identity, region index and allocation epoch in the check. Verify a region before trusting or editing it, then refresh its check under writer ownership. A mismatch fences allocation, drains claims and triggers reconstruction from protected graphs. Never bless a suspect region by simply recomputing its checksum. This catches selected accidental faults. Arbitrary memory corruption, undetected collisions and coherent damage to both state and check remain outside the failure model. Charge these checks and records to the allocator budget.

Budget the entire bitmap, trace replacement, validation records, directory, cache and writer scratch before writable use. Hot detail can be rebuilt from resident bits. Evicting the only safe copy of a group's bits would require a full reachability walk or a new recoverable index. If the baseline cannot fit, fail admission explicitly. The [capacity model](space-model.md) shows why this matters before targeting PiB volumes. A later paging experiment needs checked snapshots, replay of intervening claims, cold miss budgets and fallback to the same trace oracle.

## Selection and placement

1. Prefer existing metadata chunks for pages. Grow them from intact free chunks while alignment is plentiful. For data choose the largest useful target up to 256 blocks. Search first for the full target, using the next **lower** power-of-two threshold and checking actual lengths.
2. For small requests, sample eligible holes beginning with short size classes. Pick the smallest fitting hole, preferring fewer newly broken aligned windows, then the lowest LBA. Place at an edge. For long streams prefer adjacency, then full checksum spans, then the longest eligible partial run. Try other groups before fragmenting a direct candidate.
3. Bound candidate groups, bitmap words and CPU per scheduling slice. Preserve a cursor for a deferred exact pass, including group joins. If the budget expires, return retryable pressure or continue off the foreground path. A sampled miss cannot prove exhaustion. Confirm shortages against the eligible sets and report the missing resource. A chosen layout may fail even if another packing exists.
4. For M2 allow a shorter run down to one block. Combine adjacent logical and volume runs before computing checksums when the result stays within 1 MiB. A larger contiguous stream still needs distinct checksum descriptors. Only the last run can have a partial block. M1 must reject any need for a second run.

The fast path searches the directory and bounded candidates. A cold group can require scanning all 4,096 64-bit bitmap words to rebuild detail. An exhaustive pass can still scan every group. Record words visited, rebuilds, retries, CPU and latency separately from device commands. No hard latency bound follows from the directory.

## Reserves and admission

Protect **actual aligned page locations**. A fixed metadata-only fraction can strand space on large-object workloads. A fully shared pool lets single-block writes destroy every aligned page. Use expandable metadata regions within groups. Prefer dedicating a free 1 MiB chunk (64 pages), then whole groups when sustained demand warrants it. On small or mixed volumes classify smaller batches of verified aligned pages. Exclude them from payload allocation immediately. Trim only wholly free surplus grants above the refill target with no reservations or I/O. Classes are volatile placement choices. Existing data and pages keep their positions on reopen.

| Claim | How much to hold | Who can spend it |
| --- | --- | --- |
| Fixed anchors | Volume LBAs 0–3 | Only the slot protocol writes 0–1. |
| Ordinary transaction | All new rounded data, extent pages, changed namespace pages including splits and catalog | Its single writer. No credit for future retirement. |
| DELETE emergency | 67 aligned pages for the version 1 bound below, plus budgeted writer and trace memory | One serialized space-releasing DELETE when ordinary aligned space is insufficient. No PUT, growth, placement or compaction loans. |
| Optional compaction | One suitable destination up to 256 blocks plus a separate aligned path budget and I/O buffers | One validated whole-extent move. Disable the worker if it cannot fund the move and maintain its configured reserve. |

Let `h` be the namespace path page count including leaf and root, at most 33 (level 32). Restrict the first writer to single-key path copying without sibling rebalancing. Verify by dry encoding that each affected page yields at most two pages and that the resulting level is legal. Otherwise abort the plan before writes.

- A PUT needs at most `2h + 2` namespace and catalog pages, including a new root and catalog. Add the [packed tree recurrence](space-model.md#run-count-and-page-demand) on the planned extent count if bulk-building packed pages, or the exact count for another packing. A depth-five PUT with 10,240 runs thus budgets at most `12 + 22 = 34` aligned pages, plus payload. The alternate 4 KiB slot is already excluded.
- DELETE shortens the leaf or removes it, with at most one replacement leaf, including a new empty root leaf if needed. Allow up to two pages per internal ancestor for longer separators, one possible new root and a catalog. This gives `1 + 2(h − 1) + 1 + 1 = 2h + 1 ≤ 67` pages, or 1,072 KiB. The bound overcounts impossible root growth at maximum height. Unsupported growth still fails. Deleting the key retires its whole mapping and needs no rewrite of the old extent tree.
- Relocating one extent without changing record length needs `h + t + 1` aligned pages for the namespace, the existing extent path of `t` pages (zero for direct) and the catalog. A shape change requires fresh preflight and is outside that worker. A [pressure-driven root advance](space-reclamation.md#root-advance-under-pressure) needs no new page. Both operations still pay for publication.

Preselect disjoint emergency pages when bringing a healthy volume online. Reconstruct grants after each verified trace, including restart. Backpressure ordinary mutations when the emergency budget cannot be restored. Keep verified reads available. A pressure-only root advance may still be eligible if the older slot is the obstacle. Authorize another loan only after refill. A completed DELETE need not return enough pages to replace its cost. With a pinned reader, no suitable victim or an already exhausted reserve, report pressure explicitly. Never promise indefinite DELETE progress.

Use separate watermarks for ordinary free blocks and unclaimed aligned pages **after** carving out protected reserves. Start refill and schedule a trace when either falls below a configurable low threshold. Return to normal only after both reach their higher refill targets. Make expansion or reclamation a separate drained step, then replan. A hard admission failure occurs whenever the full plan or required headroom does not fit, even above the watermarks. Set soft thresholds from measured peak demand and trace latency. Never consult scraped metrics to authorize a write.

### A fragmented 8 KiB PUT

Suppose the only eligible data blocks are 103 and 209. The bucket has a single leaf with sufficient space. Ordinary metadata can use volume LBAs [300, 312). All reserves are intact elsewhere. Dry planning selects two 4 KiB runs covering bytes [0, 4096) and [4096, 8192). Version 1 needs a fresh extent leaf at 300, a namespace leaf at 304 and a catalog at 308. This consumes 14 fresh blocks, or 56 KiB, plus a write to the inactive fixed slot. If the page at 308 is withheld and expansion fails, reject the PUT even though the payload fits. Do not borrow the DELETE reserve. The [inline experiment](format.md#inline-list-experiment) could save one page if the larger cell fits.

## Planning, rollback and free

The serialized writer can reserve a complete layout without keeping an unbounded vector of LBAs. Freeze the allocator epoch, placement inputs, class grants and writer admission. Use a bounded plan for short requests. For long streams, dry-run deterministic selection in group order against a scratch view. Finish each group before advancing and carry at most one boundary run to the next. Keep the data and page classes disjoint. Count runs, validate page shapes and ensure the complete budget fits. Replay exactly the same iterator for materialization. No other allocation, trace swap or reclassification may interleave. A scheduling yield preserves the exclusive reservation. Reject or replan before issuing private writes if the replay cannot be guaranteed.

```text
plan(request):
    serialize writer, verify binding, generation capacity and input bounds
    pin current root, freeze eligibility including both slots and all holds
    compute data layout and extent count without publishing any claim
    dry-encode changed paths and count all aligned output pages
    verify data, pages, workspace, emergency policy and staging limits
    if necessary, release plan, expand grants or trace once, then retry
    if still short, release plan and return the specific failure
    hold exclusive allocation epoch and all planned resources
    stabilize reopened roots if required before first write
    mark exact claims before their I/O, stream private pages and payload
    verify byte count, padding, checksums and plan totals
    commit using the alternate slot and both barriers, then publish
    retain old allocations until a successful trace

release(private_or_retired):
    if publication uncertain, quarantine and fence until recovery
    drain all private transfers and callbacks before undoing any claim
    if aborted before slot submission and the exact private list is complete:
        under writer ownership undo only its disjoint, unreachable claims
        restore grants, coalesce free neighbors and refresh summaries
    otherwise retain bits until a validated protected-root trace replaces them
```

Use immutable selection order for replay. Stage a bounded chunk of data and one builder page per active tree level. Reserve summary and validation buffers separately. A stale epoch, short body, excess bytes or a failed replay aborts the attempt. An uncertain write or failed barrier fences admission according to [recovery](recovery.md). A long aborted stream may require a full trace to recover its claims. A retired committed run never takes the private rollback shortcut.

## Placement hints after the baseline

Use size and sequential adjacency first. Test a bounded number of open groups for frequently replaced keys, stable objects and similar expiration intervals only when the service has an explicit source of those hints. For example, try placing a batch with the same expiration day together. If actual deletions cluster and protected views drain, a trace can expose long runs without copying survivors. Staggered retention extensions can leave isolated holes instead.

Limit active cohorts, ignore low-confidence hints and fall back to shared eligible space under pressure. Use a bounded, decaying overwrite sample. Read popularity and overwrite rate are distinct. An expiration prediction grants no right to delete, discard or bypass pins. Lifecycle semantics remain outside M2. Compare wrong hints and stranded capacity with the [size-only control](space-validation.md#workload-matrix).
