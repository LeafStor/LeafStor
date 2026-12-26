# Cross-layer verification plan

[System](architecture.md) · [M1 exit evidence](first-milestone.md#exit-evidence) · [Object cases](verification.md) · [Roadmap](../ROADMAP.md)

These cases are proposed tests. Each needs an independent oracle, a reproducible initial state and a failure trace. Keep M1 focused on the single-device tests. Run the later cases when the corresponding interfaces exist.

The [Rust block tests and image harnesses](development.md) exercise selected single-device behaviors from B01 and B02. The [M1 exit record](validation/2026-12-26-m1.md#exit-checks) lists the checks that ran and which backend supplied each result.

## Volume and protection

| ID | Inject or arrange | Required outcome |
| --- | --- | --- |
| B01 | Write the first and last volume blocks, then request one block beyond the end and an overflowing range. | Correct translation, rejection of invalid ranges and no write to the member reserve or outside the volume. |
| B02 | Reuse a device path for a different identity. Restore a claim after GET observes its loss. Separately simulate a short transfer and a failed flush. | No access using stale identity. The old store stays fenced and submits no I/O after the claim returns. No partial request becomes successful. Uncertain persistence fences writes. |
| B03 | Attach two ranges to a volume and write across the join. Attempt an overlapping pool allocation and a stale-handle write. | Correct fragment placement and flush coverage. Reject overlap and stale epoch before mutation. |
| B04 | Reclaim a deleted object and separately inspect pool accounting. | Free bytes change within the volume after reader-safe reuse. Thick pool reservation is unchanged. |
| B05 | In a future [offline range move](block-storage.md#coarse-volume-placement), cut during copy, destination flush, map publication and old-range retirement. Retry with an old handle. | Import the verified old or new mapping or fence. Reject stale writes, preserve both destinations while uncertain and keep every object locator unchanged. |
| P01 | A mirror member fails each write or flush in turn, including during slot publication. | Success requires all required durable copies. Uncertain commits stay fenced. Never select a replica by its object generation alone. |
| P02 | Remove one member from a healthy mirror, then reattach an old member with a higher local counter. | Allow reads only when authority is known and keep writes fenced. Otherwise refuse import. A stale member receives no reads. |
| P03 | Interrupt rebuild after a data write, after verification and before publishing membership. | Resume only from a validated checkpoint with matching identities and epoch. Ignore unverified ranges. |
| P04 | Corrupt one member silently, then corrupt both. | Return an integrity failure without trusted repair evidence. Preserve divergent bytes until authority is established. |
| P05 | Fail the remaining source during rebuild or present it as the proposed replacement. | Pause safely or reject the invalid action. No target promotion, spurious redundancy or write admission. |

## Backend compatibility

Use these checks to evaluate [decision 009](decisions/README.md#009--keep-storage-backends-replaceable). Record each backend and its results separately in [project progress](../PROGRESS.md#current-checks); the requirements below are not evidence that every case has run.

1. **Build independently.** Build the core and run `cargo test --locked` without SPDK headers, libraries or runtime initialization. Build each persistent adapter with only its own storage dependencies.
2. **Run the same block contract tests.** Exercise B01 and B02 on each backend. Check that a rejected submission issues no I/O. An accepted native request completes once on the owner thread and owns its buffers through completion, even if its caller drops the future. Check cancellation, removal and drain-before-close behavior. A short transfer or uncertain flush fences the volume. Report which failures required injection.
3. **Reopen across backends.** On a blank disposable whole-member image, write distinct patterns to the first and last volume blocks through backend A. Wait for both writes to complete, then flush and wait for success. Drain, close and release ownership. In a fresh process, use backend B to verify the same member identity, geometry, mapping and exclusive ownership. Reopen without formatting and read back both blocks. Independently compare the entire image with the expected bytes, including the untouched 4 MiB reserve. Repeat with the backends reversed and fresh patterns.
4. **Reject incompatible bindings.** Try a mismatched identity, a competing writer and a backend without the required flush guarantee. Each attempt must leave the image unchanged.

Use the file and ironspdk AIO backends with `python3 scripts/backend-compat.py A B`, supplying the two image binary paths. Repeat the [object round trip](first-milestone.md#demonstration-trace) across adapters and verify the volume UUID, committed generation, key, checksum and bytes. Check that the [first flush after reopen](recovery.md#first-write-after-reopen) stabilizes cached writes from the previous binding.

The [ownership regression](validation/2026-12-26-writer-fence.md) used the simulator for the writer handoff and the file backend for path restoration. The [interchange run](validation/2026-12-26-m1.md#reproduction) covered file and ironspdk AIO in both directions. The [zram run](validation/2026-12-26-m1.md#device-run) checked process restart independently. Physical-media acceptance and power-loss testing remain open.

## Management and monitoring

| ID | Inject or arrange | Required outcome |
| --- | --- | --- |
| A01 | Submit a replacement as a viewer, then retry an authorized request with the same request ID. | Deny and audit the viewer. Deduplicate the retry. Reject the same ID with a different payload. |
| A02 | Exchange a disk after preview and before execution. | Reject stale revision or identity. The newly attached disk receives no write. |
| A03 | Restart the controller after a side effect but before its job checkpoint. | Reconcile against actual membership. Never blindly repeat destructive operations. |
| A04 | Stop the UI, controller and metrics backend separately during valid data I/O. | Healthy, exclusively owned storage continues serving requests. Missing telemetry is unknown. Lost ownership still fences writes. |
| A05 | Issue a million different synthetic keys and force a collector timeout. | Series count stays bounded by configured dimensions. No key leaks. Scraping performs no synchronous volume walk. |
| A06 | Close the browser during a rebuild and restart the Web service. | The same job remains queryable. Progress reflects verified bytes. Completion requires committed membership. |
| A07 | Make the object volume unavailable and leave management bootstrap storage intact. | Inventory, failure cause and recovery job history remain accessible without mounting the failed object volume. |

For crash tests, archive the device identities, known mapping epoch, root slots, acknowledged operations and each operation's possible outcomes. Correlate these with audit and telemetry records. Dashboard state alone cannot prove recovery correctness.
