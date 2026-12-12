# Operations and worked examples

[Architecture](architecture.md) · [Disk layout](format.md) · [Commit protocol](recovery.md) · [Acceptance cases](verification.md)

These are local object operations across [M1](first-milestone.md) and M2. M1 targets create bucket, PUT and GET with a single root leaf. Multi-page operations, ranges, HEAD, LIST and DELETE follow in M2. A future protocol adapter owns credentials, URL decoding, XML escaping, public continuation tokens and HTTP status mapping. All examples below use decoded key bytes. No host filesystem path cleaning is permitted.

## Shared read path

Acquire the current catalog root and a generation pin together under the publication lock. Release the lock before device I/O. Resolve the bucket by binary search. While walking internal pages, retain the page LBA and selected child number for each level. At the leaf, binary search the reconstructed byte strings. The first key greater than or equal to the target is its **lower bound**.

When an iterator reaches the end of a leaf, ascend until a parent has an unvisited right child, then descend that child's left edge. If there is no such parent, the scan is complete. This cursor uses a stack proportional to tree height. All pages must belong to the pinned view. A copy-on-write split cannot redirect this cursor through stale sibling links.

| Operation | Result and failure boundary |
| --- | --- |
| HEAD | Exact match returns size, modification time and opaque tag. An adjacent larger key is a miss. |
| GET | Exact match selects empty, direct or extent-tree mode. Verify each touched extent before exposing its bytes. A later failure makes a streaming response incomplete. |
| Range GET | Accept a nonempty half-open interval with `0 ≤ start < end ≤ size`. Reject out-of-bounds intervals. An ordinary GET on an empty value succeeds. |
| LIST | Return ordered object summaries and grouped prefixes, limited by a single shared result count. A missing bucket is an error. |
| Missing key | GET and HEAD return key-not-found. DELETE in an existing bucket succeeds with no change. |
| Damaged metadata | Return a distinct integrity error and stop the affected request. Never translate corruption into key-not-found or an empty listing. |

A reader releases its generation pin after its final I/O completes, including cancellation and error paths. A slow client can keep old blocks alive. Apply request deadlines and account for outstanding I/O before clearing a cancelled pin.

### Range GET across a boundary

An object has a 1 MiB extent at LBA 8192 and a 12 KiB extent at LBA 32768. Its size is 1,060,864 bytes. A read of `[1044480,1052672)` spans the last 4,096 bytes of the first extent and the first 4,096 of the second. Find the greatest extent start less than or equal to the requested offset in the extent tree, then visit the next descriptor. The result is 8 KiB in logical order. Full-extent checksums require reading up to 1,060,864 payload bytes for this example. Measure this amplification separately from metadata reads.

## Prefix LIST

A byte prefix P describes a contiguous interval. The exclusive upper bound, **successor(P)**, is obtained by scanning from the right, removing trailing `0xff` bytes, incrementing the last remaining byte and discarding everything after it. The empty prefix and an all-`0xff` sequence have no finite upper bound. These bounds are internal byte strings. They do not have to decode as UTF-8.

For a prefix of `photo/2026/`, the exclusive bound is `photo/20260`. Slash is byte 0x2f and the digit zero is 0x30. The latter string is a search boundary, even if no object has that name.

1. Seek to the lower bound of P, or to the resume position described below.
2. Stop at the exclusive bound, at the end of the tree or on the first key without prefix P.
3. Without a delimiter, emit the full key and its leaf summary. With the prototype delimiter `/`, search for the **first slash after P**. If absent, emit the object. Otherwise emit the bytes through that slash as one common prefix G.
4. After an object, advance one record. After a group, seek directly to the lower bound of successor(G). This avoids reading all descendants. Stop if the group has no finite successor.
5. Count objects and groups equally. With a page limit from 1 through 1,000, look ahead for one more eligible result before reporting truncation. Never consume that result in the returned resume position.

### Example with a folder marker and an adjacent key

All rows below are in byte order. A zero-length object whose key ends in a slash is an ordinary key.

| Stored key | LIST with prefix `photo/` and delimiter `/` |
| --- | --- |
| `photo/` | Object `photo/` |
| `photo/2025/a.jpg` | Common prefix `photo/2025/` |
| `photo/2025/b.jpg` | Skipped with the same group |
| `photo/20250` | Object `photo/20250` exactly at the group upper bound |
| `photo/2026/a.jpg` | Common prefix `photo/2026/` |
| `photo/readme` | Object `photo/readme` |
| `photos/x` | Outside the requested interval |

Without the delimiter, the first six rows are ordinary objects. A prefix of `photo/202` also matches `photo/20250`. Grouping strictly by path components would lose this behavior.

### Continuation across calls

The engine returns an opaque cursor carrying the volume ID, bucket ID, prefix, delimiter mode and one typed position. After a regular object use **strictly after the last full key**. After a group use **at or after its exclusive upper bound**. Never store a physical page or slot in the cursor. Reject malformed positions and any mismatch with the request. An external API must authenticate cursor contents and enforce authorization independently.

In the example, a limit of two returns the marker and the 2025 group. The second call starts **inclusively** at `photo/20250`. An exclusive seek would silently drop that object. Each call pins its own generation. Under concurrent writes, new keys before the position may be missed, deleted keys may disappear and later insertions can appear. A cursor provides ordered progress, with no cross-call snapshot guarantee.

## Mutation paths

The single writer starts from the latest published root after taking the writer lock. It keeps new blocks private until the [durability protocol](recovery.md) completes. An engine error must identify whether publication was impossible or its outcome is unknown.

### Create bucket

Check the grammar and uniqueness, reserve a new ID, write an empty leaf and add the sorted catalog entry. Return a capacity error at 128 buckets. Publish both pages in one generation.

### PUT or replace

The [M1 implementation](object-store.md#current-implementation) buffers the complete value, checks its length and reserves at most one contiguous extent. If the re-encoded leaf does not fit, PUT returns a capacity error and preserves the previous root. The general procedure below includes streaming and page splits for M2.

1. Validate the bucket, key and declared size. [Plan the complete mutation](space-allocation.md#planning-rollback-and-free), including a dry run of the path changes below. Reserve data, mapping pages, namespace changes and catalog together. Stream into private extents, calculating each checksum. Reject a byte-count mismatch. Build any extent pages bottom-up.
2. Locate the existing entry or insertion position. Replace or insert exactly one key with the new time, tag and locator. Empty objects allocate no payload.
3. Rebuild the candidate leaf from the sorted keys. Recompute the shared prefix before measuring space. A short new prefix can expand every prior suffix.
4. If a page overflows, consider each legal split boundary. Re-encode each half independently. Choose the fitting boundary with the smallest difference in encoded sizes, preferring the lower boundary on a tie. Propagate the minimum of the right subtree. For internal splits, promote the dividing separator and move its child into the new right page's leftmost field.
5. Rebuild ancestors, including changed subtree minima, up to the bucket root. Split a full root by creating a new parent. Enforce the height limit. Write a replacement catalog and commit. Replaced pages remain protected while an older view can reach them.

A key longer than the supported limit fails validation. A logically valid page whose contents cannot be split into encodable children raises a format error and aborts the mutation. Never truncate keys to force a fit.

### DELETE

Remove the exact record and re-encode the leaf. Remove empty children from their parents. Update every affected separator, including changes to an ancestor's subtree minimum. A longer replacement separator can require an internal split even on deletion. Collapse a root with a single child. Keep a single empty root leaf after the last delete. Non-root internal pages may temporarily have one child to preserve equal leaf depth. Version 1 leaves sparse nonempty pages in place. Track utilization before adding a merge policy.

Dry-encode that path before reserving [aligned DELETE workspace](space-allocation.md#reserves-and-admission). A missing key in an existing bucket needs no new generation. A real deletion succeeds only after publication. Both the retired map and its data remain unavailable until [safe reclamation](space-reclamation.md#when-a-run-becomes-free). A later maintenance failure cannot revoke the deletion.

## Example sources

The design follows the [S3 key-order convention](https://docs.aws.amazon.com/AmazonS3/latest/userguide/object-keys.html) and borrows the grouping behavior of [ListObjectsV2](https://docs.aws.amazon.com/AmazonS3/latest/API/API_ListObjectsV2.html). The engine's limited delimiter support, cursor representation and range rules are local design decisions.
