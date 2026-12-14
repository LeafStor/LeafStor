# Object storage subsystem

[Home](../README.md) · [Format](format.md) · [Operations](operations.md) · [Recovery](recovery.md)

**Decision under test.** One ordered index per bucket can serve point reads and prefix scans while a separate allocator places data on a block device. We will compare it with both per-object files and the same engine hosted in a single preallocated file.

## Current implementation

The [Rust `Store<B>` API](../src/object.rs) supports explicit initialize, open, create bucket, PUT and exact GET through async methods. Its backend parameter implements the portable LeafStor contract; object operations do not depend on ironspdk types or its executor. The engine addresses [volume blocks](block-storage.md) exclusively. A catalog entry selects the bucket's single 16 KiB root leaf. A binary search finds the exact key by comparing its reconstructed bytes. An empty object has no payload blocks. A nonempty object has one contiguous extent of up to 1 MiB.

PUT stages a bounded value and builds a new leaf and catalog in private blocks. It publishes the alternate slot through the [commit protocol](recovery.md). GET reads the entire extent into a private buffer, verifies CRC32C and padding, then copies only the logical bytes to the caller. An integrity failure exposes no partial value. A damaged live leaf also prevents further commits on that handle.

The [image test](development.md#object-image-test) starts a new process per command, checks payload bytes and reports observed block placements. Its manifest supplies identities only. All lookup and allocation state comes from the volume. See [current validation](../PROGRESS.md#current-checks) for the backends actually tested.

## Contract across M1 and M2

The object store consumes one exclusively assigned [logical volume](block-storage.md). It uses 4,096-byte units from the start of that volume. Only the block subsystem translates addresses to member sectors. A single local process serializes writers. M1 can serialize all requests. M2 allows concurrent readers.

[M1](first-milestone.md) exercises an image for fault injection and an exclusively owned disposable block device for the end-to-end result. It uses one root leaf per bucket and direct or empty payloads. The table below describes the **combined M1 and M2 scope**.

| In scope | Deliberately deferred |
| --- | --- |
| Create a bucket, PUT, GET, byte-range GET, HEAD, DELETE and LIST | HTTP, authentication, IAM and wire-compatible S3 responses |
| Latest committed value per key, atomic replacement, consistent view per request | Version IDs, delete markers, multipart uploads, retention and lifecycle |
| Checksummed pages and payload extents, bounded cache, restart and offline verification | Replication, erasure coding, distributed placement, online repair and multi-writer concurrency |

Bucket names are 1–63 lowercase ASCII letters, digits or hyphens, beginning and ending with a letter or digit. This deliberately narrow prototype grammar and the 128-bucket limit simplify the catalog. Keys are 1–1,024 bytes of valid UTF-8. Compare their **unsigned bytes**. Preserve case, embedded zero bytes, repeated slashes, dot segments and normalization form. An empty prefix is valid. A slash has meaning only when a caller supplies it as a delimiter. No code in the engine resolves a key against a host path.

M1 accepts values up to 1 MiB if a contiguous run is available. M2 extends the limit to 1 TiB using an extent tree. A PUT declares its size in advance and supplies exactly that many bytes. The writer stages data in bounded chunks. Short and excess bodies both fail before publication. A bucket name is unique within this volume. Recreating or dropping buckets is outside the first prototype.

## Ownership and lookup

```mermaid
flowchart TD
    API["Engine operations"] --> V["Pin a committed generation"]
    V --> C["Catalog · bucket name to root LBA"]
    C --> T["Ordered B+ tree · full key bytes"]
    T --> L["Slotted leaf · name, size, time, tag and locator"]
    L --> M["HEAD and LIST metadata"]
    L --> D["Single extent"]
    L --> E["Extent tree · logical offset to extent"]
    E --> P["Payload blocks"]
    D --> P
    W["Single writer"] --> A["Private block reservations"]
    A --> N["New payloads, pages and catalog"]
    N --> S["Flush and publish alternate superblock"]
    S --> V
```

| Component | Owns | Must preserve |
| --- | --- | --- |
| Block volume | Range checks, alignment, full transfers, stable-storage barriers across required members | A failed or short write cannot be treated as durable. |
| Catalog | A sorted vector of bucket names, IDs and root LBAs | A published catalog names a complete generation. No hash collision can alias a bucket. |
| Namespace tree | Key ordering, separator keys, compressed leaf pages | Every visible key has exactly one entry in its bucket. |
| Extent map | The object's logical byte ranges | No hole, overlap or address outside the volume. |
| Allocator | Free runs, staging reservations and reader-safe reclamation | A block reachable through a protected root cannot be allocated. |
| Cache | Decoded or raw immutable metadata pages, concurrent fills and pins | A reused LBA must never return a page from an earlier allocation. |
| Commit manager | Single-writer sequencing, barriers, generation publication and root pins | A reader sees an entire old view or an entire new view. |

The catalog fits in one metadata page for now. A binary search over a small, sorted vector saves us a second persistent hash table. At larger bucket counts we can replace that vector with a tree without changing the per-bucket key order.

## Two independent address translations

1. **Name to object.** The catalog selects a root. Internal nodes compare the search key against separator bytes. The leaf stores the full key as page prefix plus entry suffix. Lookup can verify equality even if a future cache uses a fingerprint. One leaf entry contains all fields for a basic listing.
2. **Object offset to volume address.** An empty value has no blocks. A single extent lives directly in the leaf descriptor. For multiple extents, an ordered extent index maps logical starts to runs of blocks. Only the affected ranges need to be found for a byte-range read.

The object name is stored in the namespace tree even when a hash is used in a cache. This preserves prefix order and keeps recovery independent of DRAM.

A 16 KiB metadata page occupies four consecutive engine blocks. A data extent holds at most 1 MiB of logical bytes. That cap bounds checksum verification overhead on a small range read. It also makes the cost of a tiny random read into a large object an explicit benchmark question.

For [M2 placement](space-allocation.md), the number of validated runs selects the version 1 locator. Zero uses empty mode, one uses direct mode, and two or more use an extent tree. A fragmented small object can therefore need a tree. The [inline list experiment](format.md#inline-list-experiment) would change leaf density and requires a future version. Allocation group IDs, placement hints and reverse owner hints never become part of a key or a caller's address.

## What the design gives up

The object store owns free space inside its volume, object-level crash recovery, payload integrity and the namespace format. The block layer owns member placement and protection. The kernel still owns its block layer, and an SSD can still remap LBAs internally. Copying pages for each commit adds write traffic. Readers can delay reuse of old blocks. The initial allocator rebuild reads all reachable metadata on startup. None of those costs disappear by removing a mounted filesystem.

The first implementation should use the simplest correct mechanism at each boundary. See [why these choices were made](decisions/README.md), [how to challenge them](evaluation.md) and [the staged roadmap](../ROADMAP.md).
