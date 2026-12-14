# What eight storage designs teach us about fragmentation

[Space allocation](space-allocation.md) · [Design decisions](decisions/README.md) · [Recovery](recovery.md)

The systems below face different constraints. An allocator that can reuse a single free block has a different reason to move data than a log that needs an empty segment. This review separates the mechanisms described in the sources from the design choices they inform in LeafStor. It makes no performance claims for LeafStor.

## Finding space without losing the ability to commit

### Ceph BlueStore

Ceph built [BlueStore to manage raw devices](https://www.usenix.org/publications/login/mar20/aghayev). Its [extent map](https://raw.githubusercontent.com/ceph/ceph/v19.2.0/src/os/bluestore/BlueStore.h) associates logical ranges with blobs, whose [descriptors](https://raw.githubusercontent.com/ceph/ceph/v19.2.0/src/os/bluestore/bluestore_types.h) can hold multiple physical extents. Ceph's [HybridAllocator in v19.2.0](https://raw.githubusercontent.com/ceph/ceph/v19.2.0/src/os/bluestore/HybridAllocator.cc) can try its bitmap first when a request is smaller than the shortest run in its AVL tree. BlueStore also has a [RocksDB metadata store](https://docs.ceph.com/en/latest/rados/configuration/bluestore-config-ref/).

**LeafStor choice.** Test the value of preserving long runs by directing small writes into short holes. Hold object mapping constant while varying allocation policy. The free-space index and the encoding of an object's extents answer independent questions. Adopting a second persistent metadata engine would require a protocol to coordinate its durable state with our catalog.

### XFS

XFS indexes an allocation group's free extents by both block number and length. Its [index repair procedure](https://www.kernel.org/doc/html/latest/filesystems/xfs/xfs-online-fsck-design.html) reconstructs free ranges from gaps in reverse mappings and budgets blocks for the replacement trees. The [Linux 6.12 allocator](https://raw.githubusercontent.com/torvalds/linux/v6.12/fs/xfs/libxfs/xfs_alloc.c) explicitly withholds space for free-list replenishment and mapping tree splits.

**LeafStor choice.** Track both location and run size. Start with group bitmaps and summaries to avoid maintaining two persistent indices. Reserve aligned metadata pages before admitting a mutation. A DELETE may have to copy an entire path before any of its former blocks can become eligible for reuse. Derive its budget from LeafStor's page layout and protected roots.

### OpenZFS

OpenZFS can [load a space map into a range tree](https://raw.githubusercontent.com/openzfs/zfs/zfs-2.3.0/module/zfs/space_map.c) and unload inactive metaslabs. Its [metaslab allocator](https://raw.githubusercontent.com/openzfs/zfs/zfs-2.3.0/module/zfs/metaslab.c) adjusts histogram weights for space whose reuse is deferred. Condensing the space map rewrites the allocation record itself.

**LeafStor choice.** Use summaries to rank groups, then check exact eligible blocks before reserving. Exclude retired and reserved ranges even if a stale histogram suggests a fit. Report memory for detailed maps separately from group summaries. Evicting a map requires a proven reconstruction path. Measure the cost of reconstructing one group from protected roots before depending on eviction at scale.

### Btrfs

The [Btrfs extent tree](https://btrfs.readthedocs.io/en/latest/dev/dev-btrees.html) tracks references back to the owners of extents. Block groups constrain placement by type. A [balance operation](https://btrfs.readthedocs.io/en/latest/btrfs-balance.html) can select groups by utilization and still run out of workspace while relocating live data.

**LeafStor choice.** Budget destination blocks and copied metadata before moving anything. Keep the emergency DELETE budget separate. Start with an owner search over a pinned view and revalidate against the current mapping before publication. Consider persistent back references only if search cost justifies updating and recovering another index on each mutation.

## When moving live data pays

### Sprite LFS

Rosenblum and Ousterhout use segment summaries to find candidate owners, check which blocks remain live and weigh segment age against utilization when selecting cleaning victims. Their recovery design describes checkpoints and scanning the subsequent log. See [The Design and Implementation of a Log-Structured File System, sections 3–4](https://people.eecs.berkeley.edu/~prabal/teaching/resources/eecs582/rosenblum92lfs.pdf).

**LeafStor choice.** Ignoring metadata, moving 256 MiB of live data from a 1 GiB log segment can make the whole segment writable at a destination cost of 256 MiB. In an object allocator where the other 768 MiB were already reusable, that move creates no net payload capacity after old references drain. Measure the gain in usable run lengths [across both locations](space-reclamation.md#find-a-useful-move) and the extra metadata writes. Skip the move if existing holes already serve the workload.

### F2FS

F2FS separates writes by temperature. Its segment summaries identify owners, its validity maps narrow the scan and the cleaner checks parent references before copying data. Checkpoints record which metadata copies are valid. See the [FAST 2015 paper](https://www.usenix.org/conference/fast15/technical-sessions/presentation/lee) and the [kernel layout and cleaning description](https://docs.kernel.org/filesystems/f2fs.html).

**LeafStor choice.** Compare size-only placement with grouping objects by overwrite frequency or expected expiration. Include incorrect predictions and delayed expiration. Cap the number of partially filled groups and allow placement to fall back under pressure. A predicted expiration never authorizes deletion or reuse. Preserve catalog publication and reader pins during relocation.

## Deciding where translation belongs

### SPDK FTL

The [SPDK FTL design](https://spdk.io/doc/ftl.html) combines a cached logical-to-physical map, sequential bands, reverse maps, validity tracking and spare capacity. Its recovery procedure uses sequence information and reverse mappings, including records for bands still open when power failed. Cleaning copies surviving blocks so the allocator can recycle entire bands.

**LeafStor choice.** Evaluate a global mapping proposal with its dirty restart, cache misses and relocation reserve included. Enlarging the virtual address range cannot supply free destination blocks. Keep the object format independent of the ironspdk adapter and SPDK bdev. Compare host writes and, where measurable, device-internal writes separately when studying the interaction with SSD firmware.

### Device Mapper thin provisioning

The [Linux thin-pool implementation](https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/md/dm-thin-metadata.c) uses a hierarchical mapping keyed by thin device and virtual block. The [thin provisioning guide](https://docs.kernel.org/admin-guide/device-mapper/thin-provisioning.html) describes fixed allocation units, distinct low-water events and different failure handling for data and metadata exhaustion.

**LeafStor choice.** Keep future coarse remapping in the pool and volume service. Larger mapping units reduce entry count but can tie up backing space for sparse writes. A deleted object frees eligible blocks inside its volume. A pool can release the corresponding backing unit only after every block in the unit is dispensable and a separately ordered mapping update is durable. Report the two kinds of free space independently.
