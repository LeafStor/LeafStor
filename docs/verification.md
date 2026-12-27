# Acceptance cases

[Operations](operations.md) · [Recovery](recovery.md) · [Evaluation](evaluation.md) · [Roadmap](../ROADMAP.md)

These cases specify the object subsystem across M1 and M2. See [current Rust validation](../PROGRESS.md#current-checks) for executed checks, the [M1 gate](first-milestone.md#exit-evidence) and [cross-layer verification](system-verification.md) for the other boundaries. The [earlier object validation record](validation/2026-12-12-object-round-trip.md) preserves its own execution context. A useful contribution can be a smaller counterexample, a missing failure point or a more precise oracle.

## Reference model

Use an independent sorted map from bucket and raw key bytes to complete payloads and immutable summaries. Model each accepted mutation as a new view. For LIST, scan the reference map, filter by prefix and collapse equal groups without the engine's range-skip optimization. Verify concatenated pages against that simple result for a fixed view. Generate deterministic histories and retain the seed, operation sequence, injected fault and smallest failing image.

## Format and namespace

| ID | Fixture or action | Required observation |
| --- | --- | --- |
| F01 | Encode the [two-key leaf](format.md#worked-leaf-at-lba-100) and decode it independently. | Offsets 16315 and 16246, free bounds 147 and 16246. The second key ends with bytes from [16310,16315). |
| F02 | Add `photo/2025/z.jpg` to F01 and remove it again. | The shared prefix contracts to `photo/202` then expands to `photo/2026/`. All original keys survive. |
| F03 | Use a single key, a key equal to its page prefix, and two UTF-8 keys encoded as `e4 b8 80` (U+4E00) and `e4 b8 81` (U+4E01). | Empty suffixes round-trip. The last pair shares bytes `e4 b8`, which alone do not form complete UTF-8. |
| F04 | Flip a checksum bit. Separately, recompute valid checksums over overlapping slots, bad lengths, an invalid child LBA and a cycle. | Reject each page or traversal safely, without an out-of-bounds read, loop or unbounded allocation. |
| F05 | Try 0, 1, 1,024 and 1,025 key bytes. Preserve `a//b`, `a/../b`, embedded zero and both Unicode normalization forms of é. | Accept exactly the permitted lengths and valid encodings. Distinct byte strings remain distinct keys. |
| F06 | Insert enough nearly identical long keys to split a leaf, internal page and root. Delete the first key of an interior subtree. | Re-encoding fits every page. Each separator equals its right subtree minimum. All leaves remain at the same depth. |
| F07 | Fill 128 buckets, request a duplicate and a 129th distinct name. | Return distinct duplicate and capacity errors. No partial catalog write becomes visible. |
| F08 | Encode a page with an unsupported version or features and a valid checksum. | Reject before traversing children or accepting any write. |
| F09 | Compare [CRC32C](../tests/format.rs) with a bit-at-a-time oracle across unaligned payloads, block and page boundaries and 1 MiB. Read independently sealed records with and without SSE4.2. | All paths agree on v1 bytes, including the four zero bytes in place of the checksum. Earlier and current binaries reopen each other's images without conversion. |

## Reading and listing

| ID | Fixture or action | Required observation |
| --- | --- | --- |
| R01 | PUT a zero-byte object, HEAD, GET, DELETE twice, then GET. | Metadata exists, GET is empty, both deletes succeed and final GET misses. |
| R02 | Read the [cross-extent range](operations.md#range-get-across-a-boundary). Corrupt a byte outside the requested range in the second touched extent. | Return 8 KiB before corruption. After corruption report a checksum error, never a successful complete response. |
| R03 | Look up a missing key whose lower bound is a real, larger key. | Exact GET misses and LIST can still find that neighbor. |
| L01 | Use the seven rows in the [LIST example](operations.md#example-with-a-folder-marker-and-an-adjacent-key), limit two. | Pages contain marker and 2025 group, then `photo/20250` and 2026 group, then `photo/readme`. Only the first two pages are truncated. |
| L02 | Run the same prefix with no delimiter, then the partial prefix `photo/202`, then an empty prefix. | Return six, four and seven object entries respectively. No payload read is issued. |
| L03 | Test successor of empty bytes, hex `61 ff ff`, and `ff ff`. | Unbounded, hex `62`, unbounded. Binary boundaries need no UTF-8 decoding. |
| L04 | Place one delimiter group across many leaves with a real key exactly at its upper bound. | Emit one group, then the boundary key. Count a seek past the group instead of a visit to every descendant. |
| L05 | Resume a cursor in a different bucket or with another prefix. Separately change the tree between calls. | Reject mismatched scope. A valid cursor resumes by key even after a split. No cross-call snapshot is promised. |
| L06 | Hold a LIST view, split the next leaf and delete a different key in a later generation. | The pinned call completes in original order with no duplicate, missing or newly inserted key. |

## Durability, pressure and replay

Inject faults before and after each transfer, between 4 KiB pieces of a metadata page, at both flushes, at root publication and at acknowledgment. Simulate volatile caches, reordered writes, torn slot writes, short transfers, permanent I/O errors and a clean restart. A process kill alone cannot model a device that loses its write cache.

| ID | Cut point or condition | Required observation |
| --- | --- | --- |
| C01 | Stop during payload, namespace or catalog writes, before slot submission. | Old view only. Abandoned reservations become reclaimable after recovery. |
| C02 | Tear the inactive slot or lose power between slot submission and the second successful flush. | Recover a whole old or new view. A torn slot fails validation. No mixed view or premature success. |
| C03 | Stop after flush 2 but before publication or acknowledgment. | New generation is durable. The client may have observed no response. |
| C04 | Stop immediately after acknowledgment, reopen twice. | The acknowledged value survives both recoveries. Generation never moves backwards under the failure model. |
| C05 | Give the newest checksum-valid slot a corrupt catalog or child. Then test two invalid slots. | Refuse writable recovery, preserve the image and report the failed reference. |
| C06 | Hold a generation-10 GET across commits 11 and 12. Force reclamation twice. | Original bytes survive until the last I/O drains. Reuse becomes possible only after the pin and other references disappear. |
| C07 | Exhaust staging space during overwrite and DELETE. Cancel a write with pending I/O. | The published view stays intact. Pending blocks cannot be handed to another writer until drained. |
| C08 | Read the same uncached page concurrently, fail the fill, then reuse the LBA in another generation. | One in-flight fill for the original handle. All waiters see the error. Later access returns only the new page. |
| C09 | Supply a body shorter or longer than declared and force a flush error in a separate trial. | Body mismatch aborts before slot submission. An uncertain slot outcome stops service until recovery. |
| C10 | Run a large LIST with a small cache and simultaneous point reads. | Resident memory respects recorded component budgets. Pin exhaustion yields backpressure or a resource error without deadlock. |
| C11 | Fail flush 2 without persisting the new slot, restart the process with the volatile slot intact, then attempt another PUT. Persist only a block reused from the previous slot and simulate cache loss. | A successful pre-write flush protects the recovered generation. A failed pre-write flush allows no new writes. OPEN and GET alone issue no flush. |
| C12 | Corrupt a live leaf after OPEN. Separately, give an extent a valid leaf checksum but overlap the other slot's catalog. | A reader reports the damaged leaf and subsequent publication stops. Recovery refuses the conflicting allocation. |
| C13 | Let a GET or PUT observe lost ownership, then restore the binding attributes. Let a fresh writer commit a different key before retrying the stale handle. | Admission fences the old volume. The old handle submits no further I/O. Reopen preserves both keys and the new writer's generation. |
| C14 | Repeatedly overwrite keys in two buckets. Alternate warm restarts and cache loss under space pressure, then run a separate sequence of interrupted commits. | No private write overlaps either protected graph. Exhaustion issues no writes or flushes. Every recovered graph matches its expected keys, metadata and payloads. A torn slot leaves only read access. |
| C15 | Fail the first commit flush for the M1 replacement. Persist each subset of the eleven completed 4 KiB private writes independently of submission order. | All 2,048 outcomes recover generation 3 and the original bytes without writes. After the fully persisted private set, reopen permits first fit to allocate those abandoned runs again. |
| C16 | Fail the first or final commit flush on disposable images. Persist zero, 48 or all 4,096 bytes of the new slot at the failed final barrier. | The writer stays fenced. Two independent GET processes recover the expected version and leave the image untouched. Only the torn case is read-only. |

For every recovered image, run a separate graph walker. Compare every summary and payload against the allowed committed views. Assert that the free set is disjoint from all protected pages and extents. Validate both slots, even when only one is selected. Report the failing invariant and exact operation history before investigating throughput.

The planned [S01–S11 pressure and failure campaign](space-validation.md#failure-campaign) extends these cases to fragmented placement, metadata headroom, root advance, stale ownership, compaction and alternative mappings. Run each applicable case before accepting a performance comparison.
