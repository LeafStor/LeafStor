# Commit, recovery and reclamation

[Architecture](architecture.md) · [On-disk format](format.md) · [Fault cases](verification.md)

**Invariant.** After a successful mutation, a restart must expose that mutation or a later committed replacement. A mutation interrupted before acknowledgment may be wholly absent or wholly present. Seeing new metadata with uncommitted data is always a failure.

## Recovery boundary

This protocol publishes object state within one [logical volume](block-storage.md). It assumes the block layer has established the correct volume identity, exclusive ownership, stable mapping and valid protection policy. Validate the expected volume ID against the opened binding. A valid object checksum cannot make a stale array member authoritative. Never assemble a mirror by independently choosing whichever member has the largest object generation.

M1 serializes operations and rebuilds allocation on reopen. Dropping an operation while it awaits I/O stops further admission on that store. Accepted native I/O may still complete, and a mutation may already have committed. Concurrent pins and live reclamation below are part of M2.

### Recovering after a lost binding

If object admission observes a lost claim, an unhealthy backend or changed geometry, it fences the volume even when the request needs no I/O. The object call returns `Closed`. Restoring the path or claim cannot revive that store. The backend must still maintain exclusivity between checks.

In the [ownership regression](validation/2026-12-26-writer-fence.md), writer A observes a lost claim during GET at generation 3. Writer B then adds a key at generation 4. A still has the generation 3 allocation map, so a PUT through A could overwrite blocks protecting B's key. The fence rejects that PUT before any submission.

After a fence or cancellation, drain accepted I/O, close the old handle and obtain a fresh, verified exclusive binding. Reopen the volume and reconstruct the protected runs from the surviving roots before serving requests. If publication returned `Unknown`, check the recovered value before deciding whether to retry. A later `Closed` response says nothing about the earlier mutation's outcome.

## Failure model

The volume may reorder writes, lose volatile writes and tear a 4 KiB superblock during power loss. A successful volume flush makes all earlier completed writes stable on every member required by its protection policy. Writing one slot must not damage the other slot or previously durable data elsewhere. The adapter must establish these properties before writable use. A CPU memory fence, command submission or a completed buffered write cannot substitute for the durability barrier. See the [Linux block-layer description of cache flushes and FUA](https://docs.kernel.org/block/writeback_cache_control.html).

The power-loss argument assumes previously durable media remain readable and checksums detect torn writes. Latent media errors, firmware that lies about persistence and undetected checksum collisions exceed this model. The M1 single-device profile has no replica to repair damaged data. Report detected damage explicitly and preserve evidence. A valid checksum alone cannot prove freshness or recover lost bytes.

## Format and publication

Formatting is a separate, explicit operation on an exclusively assigned blank test volume, backed by a disposable image or a dedicated disposable block device. It must never touch the member reserve. Create an empty catalog at generation 1, flush it, write two identical generation-1 slots and flush. Refuse to mount an unrecognized image. Opening or recovering a volume must never format it.

```mermaid
sequenceDiagram
    participant W as Writer
    participant D as Device
    participant R as Readers
    W->>D: Write fresh extents, tree pages and catalog
    W->>D: Flush 1
    D-->>W: Referenced bytes durable
    W->>D: Write alternate slot for generation g+1
    W->>D: Flush 2
    D-->>W: Slot durable
    W->>R: Publish new root under pin lock
    W-->>W: Acknowledge mutation
```

1. Serialize writers. Before the [first write after reopen](#first-write-after-reopen), stabilize the recovered roots. Select the inactive slot, normally the lower generation. With identical slots at format time, choose B first. Never wrap the 64-bit generation.
2. Reserve blocks unreachable from **both** current slots, all active reader views and all staging writes. Write new payload, extent pages, replacement namespace path and catalog. Only immutable pages may be shared across generations. Wait for every transfer to finish.
3. Complete flush 1. Only then issue the new slot write with its generation, catalog LBA and checksum. Complete flush 2.
4. Under the publication lock, change the current in-memory root and retire the overwritten slot's protection. Readers already holding a generation pin continue using their old immutable view. Acknowledge only after publishing the new root.
5. A failure before attempting the slot write leaves the old view authoritative. Drain outstanding I/O before discarding private reservations. A device or flush failure stops writes until recovery. A failure from slot submission through flush 2 has **unknown outcome**. Quarantine reservations, stop serving new requests and reopen through recovery. Do not acknowledge success or assume a retry is harmless.

No persistent free-space bitmap participates in this commit. This trades startup time for a smaller atomic state. There is no in-place update to a page reachable through a protected root.

## Recovery procedure

1. Read both slots independently. Validate magic, version, size, volume identity, generation and checksum. Refuse conflicting volume IDs or equal generations with different contents. Unsupported features and read I/O errors stop writable recovery. Refuse writable recovery if the two generations differ by more than one.
2. If neither slot validates, refuse mount. With one checksum-invalid or torn slot, recover the surviving candidate under the stated power-loss assumptions and report degraded redundancy. Only after validating the complete reachable metadata graph in steps 3 and 4, re-establish the second slot by copying the validated survivor and flushing before accepting writes. This repair requires verified write authority and explicit recovery authorization. An unexplained loss of a previously durable slot requires operator investigation before any repair.
3. Choose the highest valid generation as current. Validate **every surviving** catalog and its reachable metadata, including the older valid slot when present. If a checksum-valid slot points to corrupt or inconsistent metadata, stop writable recovery. Never silently downgrade to an older apparently healthy generation. A read-only salvage path would require explicit operator consent.
4. Walk catalogs, namespace and extent pages. Validate bounds, sorted keys, checksums, tree levels, separators, parent-child ranges and exact extent coverage. Rebuild the allocation bitmap from the union of all surviving graphs and reserved volume blocks. Shared immutable subtrees are legal across generations. Reject cycles, duplicate ownership in one generation or conflicting interpretations of any block.
5. Complete any authorized slot repair from step 2 before writable admission. If a required repair remains pending, retain read-only status. Recreate a cold cache and select the validated current root. Verify data checksums on read or by a full scrub. Before reusing unreachable blocks, establish the durability of the recovered roots as described below.

A valid older slot plus one damaged slot cannot by itself distinguish an interrupted publication from later media corruption. The operational context matters. For an unknown incident, preserve the original image and use read-only inspection.

### First write after reopen

A process restart can leave device caches intact. After a failed second flush, a new process might read generations 3 and 4 while stable media still holds 3 and 2. Rebuilding the bitmap from 3 and 4 alone could make generation 2's leaf available for reuse. If that leaf is overwritten and the cached generation-4 slot is lost, the next recovery encounters a damaged generation-2 graph.

The prototype therefore validates both graphs and requires one additional successful volume flush before the first new write after OPEN. The backend must stabilize the visible contents of the same target across bindings. A failed barrier stops the writer before any private block changes. This extra I/O occurs once per reopened writer, before the usual two-flush commit. OPEN and GET remain write-free. The [fault case C11](verification.md#durability-pressure-and-replay) models this case.

M1 serializes requests and keeps retired allocations reserved until reopen. Reuse requires that neither surviving slot nor an outstanding reader or staging operation can reach the run. The prototype exposes a single surviving slot read-only and performs no automatic repair.

## A reader that outlives two commits

| Event | Slot A | Slot B | Reader pin | Can the old payload X be reused? |
| --- | --- | --- | --- | --- |
| GET pins the current root | 10 → X | 9 → W | 10 | No |
| PUT replaces X with Y | 10 → X | 11 → Y | 10 | No, A and the reader still reach X |
| PUT replaces Y with Z | 12 → Z | 11 → Y | 10 | No, the reader still reaches X |
| GET finishes and its I/O drains | 12 → Z | 11 → Y | None | Yes, after checking all remaining roots and cache handles |

**First reclamation algorithm.** Keep a volatile allocation bitmap. Reserve immediately, free conservatively. At a low-space watermark or explicit maintenance point, pause the writer, drain staging, capture and pin both slot roots and all currently pinned reader roots under the same lock used for publication, then trace their union into a fresh bitmap. Readers starting during the trace can only select the frozen current root. Atomically replace the bitmap on success. Abandon the pass on any validation error. This full trace is expensive. It gives a correctness baseline for later incremental reclamation.

Cache entries use volume ID, pinned generation and page LBA. They hold immutable copies. Drop all cache state on reopen, never admit private pages into the committed cache and invalidate old handles before reuse. The pin covers all outstanding I/O for a view. A cache hit alone cannot keep a view valid.

If a mutation cannot reserve its complete new path and payload, report the missing resource without changing the published state. Under [M2 admission](space-allocation.md#reserves-and-admission) ordinary writes cannot consume the aligned DELETE reserve. Never free the old value early to force an overwrite through.

## Maintenance boundaries after M1

The [reclamation design](space-reclamation.md) defines an optional pressure-driven root advance. It retires the older slot by publishing the same immutable catalog at the next generation through both barriers. A later trace must still include every pin. The maintenance result is separate from the earlier DELETE. Both slots may now depend on one catalog. Its corruption must stop writable recovery.

Compaction publishes new locations through the same private graph and slot protocol as a PUT. It preserves object identity and bytes. Owner hints, summaries and retired lists are expendable. After restart, reconstruct allocation and restore reserve eligibility from validated roots before ordinary writes. Exercise these paths with [S05–S10](space-validation.md#failure-campaign).
