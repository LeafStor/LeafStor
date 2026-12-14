# Object volume format proposal

[Architecture](architecture.md) · [Operations](operations.md) · [Crash protocol](recovery.md)

The [Rust format codec](../src/format.rs) implements the M1 subset of this **experimental version 1 layout** for the [object prototype](object-store.md#current-implementation). The format is independent of ironspdk and other backend libraries. All integers are little-endian. Offsets and lengths are bytes unless a field ends in LBA. Use explicit field encoding, never the native layout of a Rust struct. Ranges below are half-open. Writers zero reserved bytes, unused space and tail padding. Readers reject unknown kinds, modes, feature bits, unsupported versions and nonzero reserved fields.

This format starts at [volume LBA 0](block-storage.md#worked-address-translation). All addresses are volume-relative. Member labels, pool metadata and RAID geometry live outside it. M1 is specified to use the catalog and a root leaf with empty or direct values. M2 adds internal nodes and extent trees. Reject any kind the running implementation cannot safely read.

## Volume anchors

The LeafStor volume exposes a multiple of four 4 KiB logical blocks. The volume identifier is 16 random bytes. The first four blocks are reserved permanently.

| LBA | Size | Use |
| --- | ---: | --- |
| 0 | 4 KiB | Superblock A |
| 1 | 4 KiB | Superblock B |
| 2–3 | 8 KiB | Reserved, always zero |
| 4 and above | Variable | Volume space for data runs and metadata pages. Only 16 KiB pages require four-block alignment. |

The object allocator can interleave data and metadata in this volume. A locator of zero means absent only where explicitly allowed. Every address calculation must use checked arithmetic and fit the exported volume. A metadata page at LBA 100 occupies LBAs 100 through 103.

### Superblock

| Offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 8 | ASCII `LEAFSTOR` |
| 8 | 2 | Format version, 1 |
| 10 | 2 | Header bytes, 80 |
| 12 | 4 | Incompatible features, zero |
| 16 | 16 | Volume ID |
| 32 | 8 | Volume length in engine blocks |
| 40 | 8 | Commit generation, starting at 1 |
| 48 | 8 | Catalog page LBA |
| 56 | 4 | Catalog page CRC32C copied from its header |
| 60 | 4 | Logical block bytes, 4096 |
| 64 | 4 | Metadata page bytes, 16384 |
| 68 | 4 | CRC32C of this complete 4 KiB slot |
| 72 | 8 | Reserved header bytes |
| 80 | 4016 | Reserved slot padding |

All checksums use CRC32C (Castagnoli, reflected polynomial `0x82f63b78`, initial and final XOR `0xffffffff`). The check value for ASCII `123456789` is `0xe3069283`. Zero the record's own checksum field before calculating a superblock or page checksum. Each checksum covers the full stored block or page, including unused bytes. CRC detects accidental damage and provides no authentication.

## Shared metadata header

All catalog, namespace and extent pages have this 128-byte header. A pointer to an immutable page may reference an earlier generation.

| Offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 4 | ASCII `LSPG` |
| 4 | 2 | Version, 1 |
| 6 | 1 | Kind. 1 catalog, 2 internal, 3 leaf, 4 extent internal, 5 extent leaf |
| 7 | 1 | Level. Leaves and catalog use 0. Each edge down a tree subtracts 1. |
| 8 | 8 | This page's LBA |
| 16 | 8 | Generation that created the page |
| 24 | 8 | Bucket ID, zero for the catalog |
| 32 | 2 | Entry count, excluding an internal node's leftmost child |
| 34 | 2 | Shared prefix length, zero outside namespace leaves |
| 36 | 2 | First free byte after directory or fixed records |
| 38 | 2 | Beginning of packed cells, 16384 for fixed records or an empty page |
| 40 | 4 | CRC32C of all 16384 bytes |
| 44 | 4 | Reserved |
| 48 | 8 | Leftmost child LBA for internal nodes, zero otherwise |
| 56 | 16 | Volume ID |
| 72 | 56 | Reserved |

Before reading entries, validate the checksum, location, volume, expected kind, owner, level and birth generation in `[1, pinned_generation]`. Check that the two free-space bounds are ordered and within the page. Verify all counts against the available bytes before allocating. Reject cycles, repeated children within a tree, overlapping cells, invalid lengths, broken key order and children outside parent bounds. Use a bounded traversal stack. Reject levels above 32 in version 1.

### Catalog, kind 1

Store up to 128 sorted 96-byte entries starting at byte 128. Each entry contains an 8-byte nonzero bucket ID, an 8-byte namespace root LBA, a 1-byte name length, a 63-byte zero-padded name area and 16 reserved bytes. IDs are unique and monotonically assigned from 1. Every bucket has a root, even when it is an empty leaf. The page has no slot array. Its first free byte is `128 + 96 × count`.

## Namespace pages, kinds 2 and 3

A slotted page packs variable-length records from the end toward the header. Immediately after the header and shared prefix comes an array of four-byte slots sorted by **reconstructed key**. Each slot contains a 16-bit absolute cell offset and a 16-bit cell length. The first free byte is `128 + prefix_length + 4 × count`. Newly encoded pages have tightly packed cells and a single free interval.

**Internal cells** hold a 16-byte fixed part followed by a separator. The fixed part contains a 16-bit separator length, six reserved bytes and an 8-byte right child LBA. Each separator is the complete minimum key of its right subtree. The header supplies child zero. Choose the rightmost separator less than or equal to the target, otherwise child zero. The first format stores full separators to simplify splits and validation.

**Leaf cells** hold a 64-byte fixed part followed by suffix bytes. The page stores the longest common byte prefix of its keys once. An empty page has no prefix. A single-key page stores that entire key as the prefix. A suffix may be empty. A prefix may end inside a UTF-8 encoding, so validate UTF-8 only after reconstructing the full key.

| Cell offset | Bytes | Meaning |
| ---: | ---: | --- |
| 0 | 2 | Suffix length. The slot length must equal 64 plus this number. |
| 2 | 1 | Locator mode. 0 empty, 1 direct extent, 2 extent tree |
| 3 | 5 | Reserved |
| 8 | 8 | Logical object size in bytes |
| 16 | 8 | Signed modification time in nanoseconds since Unix epoch |
| 24 | 16 | Opaque object tag, newly generated on each PUT. No content-digest semantics. |
| 40 | 8 | Data start LBA for mode 1 or extent root LBA for mode 2 |
| 48 | 4 | Direct extent byte length, zero for other modes |
| 52 | 4 | Direct extent CRC32C, zero for other modes |
| 56 | 8 | Reserved |
| 64 | Variable | Exact suffix bytes, with no terminator |

Mode 0 requires a zero size and zero locator fields. Mode 1 requires a positive size equal to the direct length, at most 1 MiB. Mode 2 requires at least two extents. The tag is for identifying the stored representation. A future S3 adapter must specify its own ETag contract.

### Worked leaf at LBA 100

Assume `photo/2026/a.jpg` and `photo/2026/b.jpg` each contain 4,096 bytes and use direct mode. The shared prefix `photo/2026/` occupies 11 bytes. Both suffixes occupy five. The two cells each need 69 bytes. The page starts at byte 409,600 within the volume.

| Page byte range | Stored bytes |
| --- | --- |
| [0, 128) | Header with count 2, prefix length 11, free bounds 147 and 16246 |
| [128, 139) | Literal bytes of `photo/2026/` |
| [139, 143) | Slot 0, offset 16315, length 69 |
| [143, 147) | Slot 1, offset 16246, length 69 |
| [147, 16246) | 16,099 free bytes |
| [16246, 16315) | Fixed fields pointing to LBA 32768, then `b.jpg` |
| [16315, 16384) | Fixed fields pointing to LBA 8192, then `a.jpg` |

The full name of slot 1 is available by joining page bytes `[128,139)` and `[16310,16315)`. Its payload starts at byte 134,217,728 within the volume. A LIST reads neither payload. Inserting `photo/2025/z.jpg` shortens the common prefix to `photo/202`. Recompute **every** suffix and the page's encoded size before deciding whether it fits.

## Extent pages, kinds 4 and 5

A data extent covers a nonempty run of up to 1,048,576 logical bytes in consecutive blocks. The run consumes the length rounded up to 4 KiB. Only the last extent may have an incomplete final block. Zero-pad that block. The checksum covers the unpadded logical extent. Range reads verify the entire touched extent before returning any bytes from it.

- An extent leaf stores sorted 32-byte records after the header. Each has an 8-byte logical start offset, 8-byte data LBA, 4-byte byte count, 4-byte payload CRC32C and eight reserved bytes. Capacity is 508 records.
- An extent internal page stores 16-byte pairs of logical start offset and right child LBA. Its leftmost child is in the header. Each separator is the first logical offset under its right child. Capacity is 1,016 pairs plus child zero.
- For both kinds, the first free byte is 128 plus the encoded record bytes. The cell boundary is 16384. No slots or prefix are present.
- Build the tree bottom-up from a PUT stream. Within an object, runs cover exactly `[0, size)` in order without overlap, gaps or repeated physical blocks. Payload blocks never overlap metadata.

The first format has no persistent free-space tree, sibling links or per-key version chain. The [recovery protocol](recovery.md) explains which roots protect each allocation. A format change needs an explicit compatibility decision before a writer can use it.

### Worked fragmented lookup

Use the [range example](operations.md#range-get-across-a-boundary). A version 1 mode-2 cell can name an extent leaf at volume LBA 100. In this independent example the leaf occupies LBAs 100–103 and its first free byte is 192.

| Page bytes | Logical start | Data LBA | Logical bytes | Covered volume LBAs |
| --- | ---: | ---: | ---: | --- |
| [128, 160) | 0 | 8192 | 1,048,576 | [8192, 8448) |
| [160, 192) | 1,048,576 | 32768 | 12,288 | [32768, 32771) |

Choose the greatest start no larger than the requested byte offset. Check containment by subtraction. For byte 1,049,600 the displacement is 1,024 bytes in the second run. Add the quotient by 4,096 to the volume LBA and keep the remainder as a byte offset. This gives volume LBA 32768, byte 1024. With the [single-member mapping](block-storage.md#worked-address-translation), array block 32768 maps to member block 33792, byte offset 138,413,056 from the member start, or sector 270338 on a 512-byte-sector device. The engine verifies the full 12 KiB extent before returning that byte. Advance by logical order for a range crossing runs. Check sums, end bounds and byte conversions before I/O.

## Inline list experiment

**Outside version 1.** [Decision 010](decisions/010-object-space.md) keeps modes 0, 1 and 2 unchanged. Version 1 readers must reject mode 3, a nonzero reserved count or trailing descriptor bytes. M1 also rejects mode 2. The following candidate lets a benchmark compare the same placements without silently changing an existing image.

Use a separate experimental volume with a distinct incompatible version in **both** anchors and every page header. Refuse mixed versions before writable admission. Assign no production feature bit or version in this decision. A future adoption requires a separate format decision, explicit offline copy into a new volume, full verification and rollback to the untouched source. Never upgrade a single slot in place.

| Candidate field | Encoding in a namespace leaf cell |
| --- | --- |
| Byte 2 | Mode 3 for an inline list. Mode 2 remains valid for a tree of two or more runs. |
| Bytes [3, 8) | One unsigned count `n` in [2, 4], then four zero bytes. Keep this area zero in other modes. |
| Bytes [40, 56) | First descriptor in the existing position, little-endian u64 volume LBA, u32 logical bytes and u32 CRC32C. |
| Bytes [56, 64) | Zero. |
| Bytes from 64 | Exact suffix of `s` bytes, then `n − 1` consecutive 16-byte descriptors in logical order, using the same encoding. No alignment gap. |

Require slot length `64 + s + 16 × (n − 1)` before reading descriptors. Decode unaligned integers explicitly. With five suffix bytes and two runs, the second descriptor occupies cell bytes [69, 85). The slot length is 85. Reconstruct keys only from prefix and suffix. Logical starts are checked prefix sums of run lengths. Require exact coverage of the object size, all ordinary extent bounds, non-overlap, padding and checksums. A GET scans at most four entries. HEAD and LIST need no payload lookup.

Compare inline thresholds two through four. Try the inline encoding after recomputing the page prefix, then price a tree fallback if inline would split a leaf. Rebuild the selected representation privately on replacement. Publish its path and catalog together. Protect the old representation through the [same reclamation rules](space-reclamation.md). Measure split frequency, LIST density, cache misses and total bytes using the [density model](space-model.md#namespace-density-and-cache-pressure) and [S04](space-validation.md#failure-campaign).
