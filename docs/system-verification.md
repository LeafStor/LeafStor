# Cross-layer verification plan

[System](architecture.md) · [M1 exit evidence](first-milestone.md#exit-evidence) · [Object cases](verification.md) · [Roadmap](../ROADMAP.md)

These cases are proposed tests. Each needs an independent oracle, a reproducible initial state and a failure trace. Keep M1 focused on the single-device tests. Run the later cases when the corresponding interfaces exist.

The current [block tests and SPDK image harness](development.md) exercise selected single-device behaviors from B01 and B02. Report the individual checks and backend actually run; their existence does not mark either whole system case or M1 as complete.

## Volume and protection

| ID | Inject or arrange | Required outcome |
| --- | --- | --- |
| B01 | Write the first and last volume blocks, then request one block beyond the end and an overflowing range. | Correct translation, rejection of invalid ranges and no write to the member reserve or outside the volume. |
| B02 | Reuse a device path for a different identity, simulate a short transfer and fail flush independently. | No access using stale identity. No partial request becomes successful. Uncertain persistence fences writes. |
| B03 | Attach two ranges to a volume and write across the join. Attempt an overlapping pool allocation and a stale-handle write. | Correct fragment placement and flush coverage. Reject overlap and stale epoch before mutation. |
| B04 | Reclaim a deleted object and separately inspect pool accounting. | Free bytes change within the volume after reader-safe reuse. Thick pool reservation is unchanged. |
| P01 | A mirror member fails each write or flush in turn, including during slot publication. | Success requires all required durable copies. Uncertain commits stay fenced. Never select a replica by its object generation alone. |
| P02 | Remove one member from a healthy mirror, then reattach an old member with a higher local counter. | Allow reads only when authority is known and keep writes fenced. Otherwise refuse import. A stale member receives no reads. |
| P03 | Interrupt rebuild after a data write, after verification and before publishing membership. | Resume only from a validated checkpoint with matching identities and epoch. Ignore unverified ranges. |
| P04 | Corrupt one member silently, then corrupt both. | Return an integrity failure without trusted repair evidence. Preserve divergent bytes until authority is established. |
| P05 | Fail the remaining source during rebuild or present it as the proposed replacement. | Pause safely or reject the invalid action. No target promotion, spurious redundancy or write admission. |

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
