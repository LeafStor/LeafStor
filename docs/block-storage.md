# Block storage and protection

[System](architecture.md) · [M1](first-milestone.md) · [Volume format](format.md) · [System tests](system-verification.md)

The block subsystem owns the mapping from a volume address to media. It can be exercised without creating a bucket. Its Rust core uses a replaceable backend; ironspdk supplies runtime and DMA integration for SPDK bdev transport. The volume, allocation and protection policies belong to LeafStor.

## Volume contract

| Operation | Promise to the caller |
| --- | --- |
| Open | Bind an exclusive writer to a verified target identity, capacity, logical block size and mapping epoch. Return a read-only handle or fail when write authority is absent. |
| Read | Return exactly the requested consecutive blocks in order or an explicit error. Treat unexpected short reads as I/O errors. |
| Write | Accept whole 4 KiB logical blocks inside the volume. Completion means transfer completion. Persistence requires a successful flush. |
| Flush | Include all prior completed writes on that handle and required lower-layer mapping updates. Return success only when the active protection policy is durable. |
| Drain and close | Stop admission, wait for outstanding I/O and release ownership. Closing cannot convert an uncertain write into a known success. |
| Query | Expose geometry, capacity, writable state, protection state, epoch and last failure without scanning the device. |

For a nonempty request, require `start < capacity` and `count ≤ capacity − start`. Reject zero-length block requests. Check byte conversion overflow, maximum transfer size and sector alignment. Split transfers when required and preserve the caller's completion and flush order. Reject unsupported geometry, unsafe cache behavior or a conflicting owner. An unverified hot-plug replacement cannot inherit a handle because its path matches.

Distinguish bad input, unsupported operation, stale handle, read-only, busy, out-of-space, integrity failure, device I/O error and unknown durability. An uncertain barrier fences the writer until the affected state is reconciled. The object service must propagate uncertainty through its [two-flush protocol](recovery.md).

### M1 I/O boundaries

Use an exclusively owned device handle. Verify that each physical sector divides the 4 KiB engine block size, or reject the device in M1. Enforce transfer limits and sector alignment. Ordinary Rust slices need no DMA address alignment; the adapter owns aligned transfer buffers and retains them until native completion. File-based injection and raw I/O share the same range checks and error model. At the volume boundary, distinguish a rejected request with no issued writes from a transfer that may have partially reached media.

### Current implementation boundary

The [block implementation](development.md) serializes operations on one owner thread and permits one outstanding volume request. Transfer splitting is sequential. The backend interface uses member byte offsets; the public volume API uses 4 KiB LBAs. Calls return futures. Accepted native requests own their resources until completion, independently of the caller's future. A write completion does not acknowledge durability; the writer must await a successful flush after prior transfers finish. The SPDK owner thread must not block waiting for its own work.

The implementation rejects unsupported geometry or barriers and fences admission after uncertain I/O or cancellation while awaiting a backend operation. Dropping a future does not undo an accepted write. `close().await` stops admission and drains accepted work before resources can be released; close never implies flush. The file harness checks a separate fixture manifest and holds the backing inode open with an advisory lock. This establishes cooperative ownership of a disposable test image, not exclusive ownership of a raw device against the kernel or unrelated programs. A bdev name or UUID alone does not establish backing-device identity.

The [object engine](object-store.md) checks the volume binding at request admission, even for a GET that will issue no I/O. If admission detects lost ownership, changed geometry or an unhealthy backend, the volume stays fenced. Restoring the path or ownership flag cannot revive that handle. Drain and close it, establish a fresh exclusive binding and recover the store. A status query alone cannot establish continuous ownership between checks.

The [first write after reopen](recovery.md#first-write-after-reopen) requires a flush that can stabilize writes visible from a prior binding to the same member. SPDK Blobstore, lvol and RAID remain outside this adapter.

## Worked address translation

For the first single-device profile reserve **4 MiB at the front of the member**, or 1,024 engine blocks, outside the object volume. M1 leaves this area untouched and verifies the expected member identity through the local harness. It does not create RAID membership metadata. Record the member identity and expected volume UUID in a local fixture manifest outside the object volume. Require both to match on reopen. The reserve leaves room to design a separate member format. Its presence alone does not make a disk convertible to RAID.

Let D be usable member bytes divided by 4,096, rounded down. Require sufficient capacity for the reserve and the initial volume structures. The exported capacity is `4 × floor((D − 1024) / 4)` blocks. The [LeafStor block core](../src/block.rs) checks the volume range and adds the reserve exactly once. Every backend receives the resulting member byte offset. In this profile array block and volume block numbers are equal. Device block numbers below also use 4 KiB units, even on a 512-byte-sector drive.

| Address in the object volume | Member placement in M1 |
| --- | --- |
| Superblock A, volume LBA 0 | Device block 1024 |
| Superblock B, volume LBA 1 | Device block 1025 |
| 16 KiB page at volume LBA 100 | Device blocks 1124–1127 |
| Object data at volume LBA 8192 | Device block 9216, byte offset 37,748,736 |

A fault-injecting **whole-member image** uses this same offset. A **volume-only fixture** starts at the volume boundary and omits the member reserve. Label the fixture type explicitly. Never guess it from a failed magic check. The [object format](format.md) describes offsets relative to the volume in both cases.

## Pools and volumes after M1

A pool initially assigns thick, disjoint ranges in an array. A volume map entry contains the volume start, block count, protection-group ID and array start. Resolve the greatest start at or below the requested block, verify membership in the range and add the displacement to the array start. Split an I/O crossing a range boundary. Bind all fragments to the same epoch. Flush every affected group and all required mapping metadata.

Before enabling multiple volumes, define durable, checksummed member labels and mapping records independently of the object format. Record pool and group identities, member UUID and role, layout revision, usable bounds and epoch. Reject overlaps, gaps, duplicate identities, stale members and ambiguous import. Validate configuration on all required members before publishing volumes. M1 uses one implicit range and a fixed epoch for the lifetime of its handle.

### Coarse volume placement

Use this same range map for a future migration, tiering or rebalance experiment. Keep contiguous thick assignments as a single entry when possible. A second per-object virtual LBA space would duplicate translation work. Compare 16, 64 and 256 MiB mapping units for movable ranges. Smaller units reduce copy cost on sparse changes and increase metadata. Larger units favor sequential moves and can strand cold blocks on expensive storage. See the [map sizing](space-model.md#capacity-and-translation).

For example, a 64 MiB entry covers 16,384 volume blocks. With volume base 32768 and array base 131072, volume LBA 32775 maps to array block 131079. A new array base of 262144 would move it to block 262151 while its object locator stays 32775. The protection layer alone translates those array blocks to member sectors.

Require a separate recoverable pool protocol before enabling moves. Start offline. Fence admission and drain old handles, reserve a disjoint destination, copy and verify the full range, flush it, publish a durable new mapping epoch, then retire the source after all old references expire. A crash must recover one verified map or fence import. An object generation cannot choose between mappings. Thin release also needs proof that the whole unit is dispensable, durable deallocation ordering and defined reads after release. No M1 or M2 object free initiates a discard.

## First redundant profile under consideration

Start with **two-way mirroring (RAID 1)** and a conservative all-members write policy. The contract below is a proposal. No assembly or rebuild algorithm is approved for deployment.

| State | Read policy | Write policy |
| --- | --- | --- |
| Healthy | Select an in-sync member. Allow a retry on an explicit read error. | Require both members to complete each write and its covering flush. |
| Degraded, authority known | Read the verified surviving view. Report loss of redundancy. | Read-only until protection is restored. |
| Rebuilding | Continue reads from the verified source. Never serve unverified target ranges. | Keep foreground writes fenced for the first rebuild design. |
| Ambiguous or offline | Refuse data access until authority can be established. | Reject all writes. |

A returned member is stale until proven current. After a split write or uncertain flush, independently selecting the highest object generation found on either member is unsafe. A write to one copy may have completed before its peer failed. Recovery must identify a consistent volume view under an explicit, crash-tested membership protocol. If it cannot, stop and preserve both copies. A single readable member after an unclean restart is insufficient proof of authority.

### Replacement and scrub

1. Validate the source view, expected epoch, destination identity and usable capacity. Persist the approved replacement intent and fence foreground writes. Reject the source as a destination.
2. Copy bounded ranges from the authoritative source, then flush and verify each range before advancing a durable checkpoint. Bind checkpoints to source, destination, epoch and job identity. Resume from the last verified point only if all still match.
3. On interruption, keep the target out of the read set. A second failure or source checksum error pauses the job. A job progress counter cannot prove data correctness.
4. Verify the complete destination, publish the new membership durably and revalidate both copies before enabling writes. A scrub compares copies. If copies diverge without independent integrity evidence, preserve both copies and investigate before attempting repair.

Block replicas alone cannot identify a silently corrupted copy. The object layer verifies its own payload checksums. A later repair interface must carry independently verified evidence down to the block layer. Parity RAID needs a separate stripe consistency and interrupted-write protocol. The [Linux RAID write-hole discussion](https://docs.kernel.org/driver-api/md/raid5-cache.html) illustrates the failure class. The [Linux cache-control documentation](https://docs.kernel.org/block/writeback_cache_control.html) explains the underlying barriers.

### Decisions still required before RAID writes

Specify the member label format, who can fence a writer, the durable membership transition, the import rule after partial slot persistence and the handling of mismatched but individually valid replicas. Prove the rules with [P01–P05](system-verification.md). A credible first milestone does not depend on solving these later questions.
