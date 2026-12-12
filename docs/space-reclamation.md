# Space reclamation and compaction

[Allocation and admission](space-allocation.md#reserves-and-admission) · [Commit and restart](recovery.md) · [Volume format](format.md) · [Fault cases](verification.md)

**Design for M2 and later.** M1 retains retired allocations until reopen. M2 should first recover unreachable blocks without copying live values. Introduce optional relocation only if measured allocation failures or read costs justify its extra writes. Neither path changes volume membership or returns physical capacity to a pool.

## When a run becomes free

A successful DELETE removes a name from the new view. A successful overwrite replaces its locator. In either case the old data, extent pages and namespace path can still belong to another view. A completion acknowledges publication, with no promise of immediate free space.

Use the [full trace](recovery.md#a-reader-that-outlives-two-commits) as the first correctness baseline. A retirement list or an owner hint can schedule a trace. Only validated reachability can authorize reuse.

```text
reclaim():
    pause writer and maintenance admissions
    drain staging, callbacks and private I/O
    under publication lock:
        hold both slot roots and all pinned views, including scanner views
    build a fresh map with permanent exclusions
    validate and mark all held graphs, including payload runs
    check overlap and ownership within and across views
    invalidate old cache handles before exposing newly free LBAs
    rebuild aligned reserves and summaries from the verified map
    atomically install the map and its summaries
    release trace holds and resume eligible admissions
```

Readers acquire the root and its pin together. New readers during the trace can only select the frozen current view. A cancelled request keeps its pin until all transfers and cache fills have finished. A trace hold also covers the trace's own I/O. Key cached pages by volume ID, pinned generation and page LBA. Drop all frames on reopen. Never expose private pages to the committed cache.

The same immutable page can appear in several generations. An unchanged payload run must have the same owner, key bytes, object version, logical interval, stored location, length and checksum wherever shared. Reject partial overlap, conflicting interpretations and duplicate references within a single view. Budget validation state in addition to the bitmap. On resource exhaustion abandon the pass, release its holds after draining and keep the old conservative map. Integrity errors or uncertain I/O fence writes. An interrupted trace has no persistent effects.

## Root advance under pressure

Consider a volume with just enough aligned emergency pages for a DELETE. After publication, the previous slot can still protect all the pages that could replenish that reserve. Requiring a second ordinary mutation to retire the old slot can leave the writer stuck.

Allow **one root advance** under the serialized writer when a validated trace shows that dropping the older slot can release needed space or replenish a reserve. Exclude runs still reachable through the current view or pins from the projected gain. Recheck both slot identities and the protected views under writer ownership if the trace released the writer. Prefer an ordinary funded commit if one is ready. If pins alone prevent progress, wait within policy or report pressure. Avoid repeated advances without useful gain.

1. Require two healthy slots, a verified writable volume, unchanged mapping epoch and a fully validated current graph. Apply the [reopen barrier](recovery.md#first-write-after-reopen) before the first write. Preflight generation overflow. A plan relying on a DELETE and an advance from generation `g` requires room through `g + 2`.
2. Keep the current catalog LBA and CRC. Complete flush 1, write the older slot with the next generation and recomputed slot checksum, then complete flush 2. Publish the new view under the pin lock. Report maintenance success only now. All keys, object tags, modification times and data locations stay unchanged.
3. Trace again before reuse. Refill the depleted reserves from verified eligible runs before admitting another loan. Keep ordinary writes throttled if the required aligned headroom cannot be restored. An acknowledged DELETE remains committed even if this later maintenance operation fails.

The [version 1 header](format.md#shared-metadata-header) permits an immutable page born in an earlier generation. The advance costs one fixed 4 KiB slot write and two commit barriers, with zero fresh metadata pages. Both slots now depend on the same catalog. A damaged catalog can invalidate both views. Test that failure explicitly and refuse writable recovery. This trade-off avoids needing another aligned page at the point of exhaustion.

For example, DELETE at generation 11 rewrites one root leaf and a catalog. Generation 10 still protects both old pages. An advance to 12 can release those two aligned pages after a trace if no other view needs them. A crash before the new slot persists may leave generations 10 and 11. Recovery must then count both pages as occupied. The deletion remains visible in generation 11.

A split caused by a longer separator during DELETE can consume more metadata than the deletion retires. Pinned views, quarantined writes, a damaged slot, a depleted reserve or the format height limit may still block further work. No pressure threshold weakens the reuse rule.

## Optional compaction

Compaction moves live extents to improve the shape of free space. A move between equal-sized runs conserves payload block count. Budget additional copy-on-write pages and temporary coexistence of both copies. Start with **one whole extent per transaction**, an unchanged extent count and no metadata-page relocation. A window blocked by a metadata page is ineligible for this first experiment.

### Find a useful move

After reclamation, look for repeated short allocations or failed requests for a target run of `k` blocks. Sample bounded windows in data groups where total free space could satisfy the request. Prefer a window with a single live blocking extent, few bytes to copy and a small matching destination hole elsewhere. Simulate the change in the number of disjoint eligible `k`-block runs across **both** source and destination, accounting for alignment, temporary reservations and reserve refill. Skip nonpositive gain. Score positive gains per estimated byte written, including path copies and any needed root advance.

Pin a current catalog and walk its namespace and extent records. Retain only owners that overlap the candidate windows. Record the volume ID, mapping epoch, generation, bucket ID, length-delimited key, object tag, logical byte offset, source LBA, length and CRC. Check both slots and outstanding pins for other blockers. Scanning can cost a full metadata traversal even for one move. Cap the owner buffer, scan I/O and pin lifetime. Discard incomplete candidates when a limit is reached. Consider a rebuildable reverse index only if measurements show that repeated discovery dominates. An index hit always requires forward validation.

### Publish the move

```text
relocate(candidate):
    take serialized writer ownership
    pin current view and verify the candidate's generation and binding
    look up the exact forward descriptor again and compare every field
    recheck window, predicted gain and budgets
    reserve a disjoint destination and all private pages outside the window
    read the full source extent, verify CRC and tail padding
    stabilize recovered roots if this is the first write after reopen
    copy the bytes and rebuild the locator path and catalog privately
    commit through the normal two barriers and alternate slot
    drain I/O, release move pins and writer ownership
    reclaim only through a later protected-root trace
```

Stop on any failed precondition. A stale hint, including an LBA reused for the same key after another PUT, triggers rediscovery. Never replay a saved move after reopen. For direct mode copy the namespace path. For tree mode also copy the affected extent leaf and its ancestors. Preserve logical offsets, sizes, checksums, keys, tags and timestamps. Never publish a partial extent or synthesize a successful PUT. A later format supporting inline descriptors would copy their containing namespace path.

Charge reads, writes, scan traffic and barriers to explicit background operation and byte budgets. Bound queue depth, staging memory and the time spent holding the writer. Check budgets before starting a move. Yield between moves when foreground tail latency, queue depth or pin age exceeds policy. Stop admitting moves on low reserve, maintenance conflicts, degraded authority or unavailable scratch space. Drain an admitted publication to a known result or fence it on uncertainty. Use separate compaction space. Never borrow the DELETE reserve.

### Worked move with a pinned GET

A direct 32 KiB object blocks a 1 MiB window of volume LBAs `[4096, 4352)`. It occupies `[4200, 4208)`. The rest of that window is free. An isolated eight-block destination `[270000, 270008)` fits exactly. Assume a two-page namespace path and available maintenance headroom.

| Event | Protected roots | Source status |
| --- | --- | --- |
| GET pins generation 40 | Slots 39 and 40 | GET reads the source. |
| Move publishes 41 | Slots 40 and 41 | Both copies remain protected. A new GET uses the destination. |
| Another commit publishes 42 | Slots 41 and 42, reader at 40 | The source remains protected even after cancellation until the last I/O drains. |
| Reader releases 40 and a trace succeeds | Slots 41 and 42 | The source can join its neighbors if no other reference remains. |

The move writes `32 + 2 × 16 + 16 + 4 = 84 KiB` at the volume boundary, or `2.625×` the relocated payload. A separate pressure-driven root advance would add 4 KiB and two more barriers. Count actual source bytes freed only after the trace. Measure total host write amplification separately as total volume bytes written, including maintenance, divided by committed client payload bytes. For intervals with no client writes, report absolute traffic.

## Interruptions and restart

| Failure point | Required behavior |
| --- | --- |
| Before slot submission, including a partial metadata page or interrupted flush 1 | The previous root remains authoritative. Drain private I/O. Fence on I/O failure. |
| Slot submission through uncertain flush 2 | Stop service and quarantine both versions. Reopen to determine which complete generation survived. A torn slot leaves the validated survivor read-only pending authorized recovery. |
| Successful flush 2 before publication or reply | Recovery selects the new generation even if no completion was delivered. |
| During tracing, reserve refill or owner discovery | Discard volatile work and start from validated roots. Never infer a free run from missing bookkeeping. |

These rules apply to PUT, overwrite, DELETE, movement and root advance. A torn advance can lose the older slot, while the already published current slot still names the same logical contents. On restart establish exclusive block ownership first, fence or drain prior I/O, then follow the [recovery procedure](recovery.md#recovery-procedure). Rebuild from every surviving graph. A warm restart can retain volatile slot writes. No new writer, including maintenance, may reuse a block before the recovered roots have been stabilized.
