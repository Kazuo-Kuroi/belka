# XFS V4 compatibility and extended timestamps

Design proposal, 2026-12-02. This develops the
[filesystem direction](decisions.md#file-systems) in Belka's design record.
It specifies a format direction and integration stages. The first
[native format revision](#stage-4-native-read-path) records the
superblock and journal identifiers.

## Two disk formats, one filesystem implementation

Keep the XFS V4 allocation groups, free-space and inode B+trees, inode forks,
extent records, version 2 directories, and internal version 2 journal
geometry. Implement a common engine with separate format validation,
timestamp codecs, and log item codecs. Use original MIT-licensed code
written from the public disk-format documentation and observations of
fixtures. Use stock XFS implementations and tools as interoperability
oracles. [XFS disk-format documentation](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/)

**GPL sources must not be used.** Do not read, copy, paraphrase, or cite
GPL-licensed XFS code when designing or writing Belka's XFS, its tools,
or this document. That includes the Linux kernel's `fs/xfs` (`libxfs`
included) and xfsprogs (`mkfs.xfs`, `xfs_db`, `xfs_logprint`,
`xfs_repair`). The permitted sources are the XFS disk-format
documentation (CC BY-SA, not GPL), and behaviour observed by running stock
binaries on disposable images: formatters, inspectors, repair, and
a Linux kernel in a virtual machine. Record such findings as
observations of named fixtures, not as references to source files. Where
the documentation is silent, establish the behaviour from fixtures.

| Volume on disk | Belka's target behavior | Stock V4 software |
| --- | --- | --- |
| Stock XFS V4, `XFSB` and version 4 | Read and write the supported feature profile with stock encodings and journal items. | Can mount, replay, and check that profile. |
| Belka's V4-derived format, private superblock magic | Read and write with extended inode timestamps and Belka's tagged journal codec. | Ordinary mounts and repair probes must reject the format. |
| Stock XFS V5 | Reject during format detection with `EOPNOTSUPP` and a diagnostic that names V5. | Governed by the stock implementation. |

The superblock identifies the codec for the entire mount. A mount option
may restrict the accepted format or set a legacy timestamp policy. It
cannot reinterpret timestamp bytes or upgrade the filesystem. Keep the
existing V4 superblock offsets and geometry. Assign a distinct magic at
offset zero in **every** AG superblock, including the primary. For the
first native revision, the magic alone selects this version of the
timestamp format. Check primary and secondary format identity together
and reject an inconsistent volume. Test that stock repair cannot recover
an extended volume by finding a secondary superblock after damage to
the primary. Audit the format signature before assigning its value.
Run stock `xfs_repair` against damaged disposable images as the oracle.
[XFS superblock layout](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/allocation_groups.asciidoc)

When the kernel reads a primary superblock with stock `XFSB` magic and
version 5, return `EOPNOTSUPP` and log
`xfs: <device>: unsupported XFS on-disk format version 5`.
Apply this to both read-only and read-write mount requests. Classify
the volume from the common superblock header before interpreting V4
metadata, attempting journal replay, or issuing any disk writes.
Keep the diagnostic distinct from an invalid superblock or an
unsupported feature on a V4 volume. The mount frontend should preserve
this distinction when reporting a detected V5 volume.

The first migration path is a filesystem-aware copy or dump and restore
into a newly made volume. Verify hard links, sparse ranges, IDs, modes,
symlink targets, and supported attributes and ACLs. State the tool's
ability to preserve each timestamp, especially ctime, which ordinary file
copying cannot set. Require a separate design for offline, restartable
in-place conversion. Changing the magic or flipping a feature bit by
itself would leave existing inodes and journal records encoded with the
old epoch.

## The inode timestamp change

Stock V4 stores each of atime, mtime, and ctime as big-endian signed
32-bit seconds and a 32-bit nanosecond field. The 96-byte V4 inode core
is followed by the four-byte AG inode-unlink pointer. The legacy
data fork starts at byte 100. The extended format occupies the same
three eight-byte slots in a version 2 inode, with the same inode stride,
fork placement, and inline capacities.

| Field | Byte offset in V2 disk inode | Stock V4 | Belka extension |
| --- | ---: | --- | --- |
| `di_atime` | 32 | Seconds and nanoseconds | Big-endian unsigned 64-bit nanoseconds |
| `di_mtime` | 40 | Seconds and nanoseconds | Big-endian unsigned 64-bit nanoseconds |
| `di_ctime` | 48 | Seconds and nanoseconds | Big-endian unsigned 64-bit nanoseconds |

Use 1901-12-13 20:45:52 UTC, the earliest stock V4 instant, as the
extended epoch. Borrow this packing idea from the published XFS
timestamp design. It fits the V4 slots and needs neither extra inode
space nor an attribute fork lookup. Specify the full unsigned range
for this format, through **2486-07-02 20:20:25.709551615 UTC**. Native
zero is the extended epoch and Unix epoch has a nonzero encoding.
Every in-use inode in a native volume uses this encoding.
[XFS inode layout](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/ondisk_inode.asciidoc)
[XFS timestamp design](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/32259aaddabfb6296494f564e75cad8f4845b8aa/design/XFS_Filesystem_Structure/timestamps.asciidoc)

```text
raw = (unix_seconds + 2147483648) * 1000000000 + nanoseconds
unix_seconds = raw / 1000000000 - 2147483648
nanoseconds = raw % 1000000000
```

Before encoding, require seconds at or after the native epoch and
nanoseconds from 0 through 999999999. Check that the epoch-relative seconds fit
`(UINT64_MAX - nanoseconds) / 1000000000` before multiplication. Decode
the quotient into signed 64-bit arithmetic before subtracting the epoch
offset. Use explicit endian loads and stores. Keep `struct timespec`
in memory. Belka's kernel `time_t` and native `stat` already have
64-bit seconds.

| Unix seconds | Nanoseconds | Native bytes, big-endian hex |
| ---: | ---: | --- |
| -2147483648 | 0 | `0000000000000000` |
| -1 | 999999999 | `1dcd64ffffffffff` |
| 0 | 0 | `1dcd650000000000` |
| 2147483647 | 999999999 | `3b9ac9ffffffffff` |
| 2147483648 | 0 | `3b9aca0000000000` |
| 16299260425 | 709551615 | `ffffffffffffffff` |

Quota expiration is a separate disk field, with an unsigned 32-bit
legacy seconds counter and a 2106 boundary. Initial native volumes
have quotas disabled. Define quota timer encoding and recovery
separately before enabling quotas. Keep ctime's status-change meaning.
[XFS quota timers](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/32259aaddabfb6296494f564e75cad8f4845b8aa/design/XFS_Filesystem_Structure/timestamps.asciidoc)

### Stock V4 writes after the rollover

For a stock V4 volume, explicit timestamps outside
`INT32_MIN..INT32_MAX` seconds fail with `EOVERFLOW` without changing
the file. Validate all timestamps and other changes in a compound
operation before mutating anything. Invalid nanoseconds are a separate
input error.

- **Default policy.** With the clock outside the disk format's range,
  refuse a stock V4 read-write mount. If the clock crosses the boundary
  after mount, reject new mutations that require an automatic timestamp.
  Reads can continue without refreshing atime. Sync and unmount must
  still drain previously accepted work and its already validated times.
- **Explicit legacy compatibility policy.** A later mount option can
  saturate filesystem-generated times to the nearest representable
  endpoint, keeping stock V4 writable after 2038 for interchange. An
  explicit out-of-range time still fails. Report the policy at mount.
  Operations near the boundary must validate the timestamp selected for
  the transaction, including delayed writeback. Do not silently wrap
  or round an application-supplied timestamp.

Belka's `vn_utimes` resolves `UTIME_NOW` before the filesystem receives
the attribute update. Keep the initial strict behavior for
`VOP_SETATTR`. When adding saturation, carry timestamp intent across
that boundary if `UTIME_NOW` is to participate. Audit shared writable
mappings before enabling them for legacy volumes. A page already
writable to userspace has no synchronous syscall in which to reject a
new out-of-range mtime.

### Journal compatibility and durability

Legacy read-write mounts must emit stock V4 log records, including
the approved log ABI's inode items and endianness. The inode item is a
separate logged representation from the big-endian home inode. The
initial interop target is Linux little-endian V4 with an internal log
v2. Add other dirty-log ABIs, such as IRIX, only against reproducible
replay fixtures. Clean volumes are evaluated against the disk feature
matrix independently of the dirty-log ABI.

For native volumes, retain the V2 journal envelope and recovery
model. Assign a private log format identifier and specify a
fixed little-endian inode log item with the same packed timestamp
values in its timestamp slots. Specify each logged field explicitly.
Validate log format, volume UUID, cycles, lengths, and supported item
types before replay. Do not feed native inode log items to a stock
V4 replay path. Stock checkers are oracles for stock V4, and native
volumes need matching Belka formatter, checker, and recovery tooling.
[XFS journal format](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/journaling_log.asciidoc)

Reserve log space and metadata blocks before publishing a change.
Prevent ordinary buffer writeback and eviction from writing uncommitted
metadata. Make the commit durable before home metadata writeback, and
checkpoint home writes before reclaiming their space in the log.
Reservation waits and log forces must not deadlock against pageout,
buffer reclamation, or a lock needed by the commit worker. Start with
serialized metadata transactions. Writeback through `bdwrite` and
`bflush` alone supplies neither log pinning nor media ordering.
A writable XFS device must report a successful `blkdev_flush` at each
durability boundary. The block layer propagates driver errors through
partitions. A read-only mount requires a clean journal.

## Improvements using the V4 structures

| Area | Implementation opportunity | Measure or verify |
| --- | --- | --- |
| Allocation | Spread independent directories and their files across AGs. Pick an AG with locality and free space, then search the existing by-block and by-size free-space trees. Reserve blocks for metadata progress near ENOSPC. | Parallel create scaling, free-space fragmentation and allocation retries at high occupancy. |
| Contention | Put inode/extent maps and allocation work behind per-inode and per-AG locks once transaction ordering is stable. Define lock order for cross-AG changes and rename. | 1, 2, 4, and 8 workers, same-directory and separate-directory cases, lock wait time and tail latency. |
| Data I/O | Use Belka's unified page cache for regular file data. Map runs of extents, coalesce I/O and read ahead. Add delayed allocation and unwritten extent conversion after reservations and replay work. Select alignment from validated geometry. | Sequential throughput, I/O sizes, write amplification, extent count and absence of stale data after a crash. |
| Metadata I/O | Cache hot AG and B+tree blocks. Batch independent commits and checkpoint asynchronously. Support existing V4 lazy superblock counters where the profile uses them. | Flushes per commit, fsync latency, recovery time, and live space accounting. |
| Validation | Check geometry, arithmetic, pointers, tree levels, forks, and extent invariants while reading. Add offline cross-checks for AG space, inode allocation, and directory references. | Reject damaged fixtures without modifying them. V4 home metadata has no per-block CRC or self-identifying ownership fields. |

Measure the simple implementation first and compare changes against the
same media and images. Reflink, reverse mapping, and V5 metadata
checksums would require a separate on-disk design. A versioned native
log checksum can be considered independently of home metadata.
[XFS allocation groups](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/728d229c0c67ee41f8ac9e67ec7356d0235d8d0a/design/XFS_Filesystem_Structure/allocation_groups.asciidoc)
[XFS delayed logging](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/delayed_logging.asciidoc)

### Ordered data and the journal body

File growth, unwritten-extent conversion, mapped overwrites and shared
page writeback submit their data before entering the log writer. The
log writer submits the checkpoint body, flushes both sets of writes,
then submits and flushes the header. A single-sector checkpoint has
no separate body. If the caller ordered data, the writer still flushes
before submitting that header. A failed ordering flush leaves the old
head recoverable and prevents further transactions on the live log.

The home metadata flush still precedes the next checkpoint. Each new
checkpoint sets its tail to its own sequence number, which retires the
preceding redo record. Deferring home writeback would require the log
to retain that record until its home writes were durable. Recovery and
clean-marker publication retain their existing flush sequences.

### Recovery parser in Stage 2

The kernel and host inspector share the V2 record header decoder,
CRC32C verification, and cycle-word restoration. The kernel uses
these for both the final clean-unmount record and the active recovery
window. The host inspector opens an
offline image read-only, locates the active tail-to-head span, and
follows the record chain across the end of the ring. For little-endian
Linux checkpoints it assembles split regions by transaction ID and
counts buffer and inode items only after a complete commit. In stock
Linux fixtures decoded by `xfs_logprint`, a checkpoint header counts log
vectors, including a buffer item's data regions. [XFS delayed logging](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/delayed_logging.asciidoc)

Run `make test-xfs-log` for the host-only format tests. Use
`build/tools/xfs-logcheck path/to/image` to compare head, tail, and
item counts against `xfs_logprint -t`. The inspector requires a
complete final journal record.

Use `build/tools/xfs-logcheck --replay output.img input.img` to apply
ordinary metadata buffer items to a disposable copy of an offline image.
Replay validates destinations and 128-byte dirty bitmap runs and assembles
all committed checkpoints before publishing an output. It matches
cancellations by starting block and length. A committed cancellation
suppresses writes from its checkpoint and from earlier checkpoints.
A later checkpoint may reuse that range. Incomplete checkpoints have
no effect. The destination must be a new pathname. The tool keeps the
source read-only and retains the original journal bytes in the test
copy so they can be compared or inspected.

Replay also handles 64-bit little-endian Linux inode log descriptors
for V2 inode cores and their local, extent-list, and B+tree fork regions. It
derives the inode's home address from the allocation group geometry and
checks the logged buffer and offset against it. Within each checkpoint,
ordinary metadata buffers precede inode items. The V4 flush counter
filters out logged versions older than their home inode, including the
wrap case. The inode item preserves the on-disk unlinked-list pointer.
A mixed checkpoint from stock Linux produced byte-identical inode
records in Belka's test copy and after Linux recovery.

The logged B+tree root uses a long BMAP header. Replay writes the compact
root and places its child pointers according to the available slots in
the destination fork, preserving the gaps between live entries. A stock
Linux V4 checkpoint that grew a file from inline extents into a B+tree
produced the same 256-byte inode and all 16 extent mappings as Linux
recovery. Synthetic checkpoints cover the attribute root and malformed
keys and child pointers.

Replay installs logged inode allocation buffers before the inode items
that use them. It applies buffers carrying the inode-unlink flag after
inode items, taking only the four-byte next-unlinked field from each
marked inode core. The buffer must lie within one allocation group, and
each next pointer must be null or address another inode slot in that
group. The usual buffer cancellation rules apply. Two newly allocated
inode buffers from a stock V4 checkpoint matched Linux recovery
byte-for-byte. A separate stock checkpoint restored the allocation
group's unlinked bucket head and the link between two open, unlinked
inodes. Linux also reclaimed those inodes during mount recovery.

Use `build/tools/xfs-logcheck --check-unlinked image` to walk the
unlinked chains in the image's home metadata. With
`--check-unlinked --replay output.img input.img`, the tool checks the
replayed metadata before publishing the copy. The check validates the
AGI headers and bucket membership, confirms that every chain member is
an allocated V2 inode with zero links, and detects cycles. It reports
the number of nonempty chains and member inodes without reclaiming them.

Use `build/tools/xfs-logcheck --check-intents image` to match committed
extent-free intents (EFIs) to their completion records (EFDs) in the active
journal. Both 12-byte and 16-byte extent entries are supported in the
little-endian Linux log. Matching uses the intent ID in commit order.
An EFD with no active EFI is counted separately because the intent may
precede the log tail. The check lists each pending EFI's encoded
filesystem block ranges. Plain replay accepts completed pairs and stops
before publishing a copy when any EFI remains pending. For a stock V4 truncation,
`xfs-logcheck` and `xfs_logprint -t` identified 1,081 matching pairs.
Cutting the test copy of that journal between an EFI and its EFD left
one pending intent covering two extents.

Use `build/tools/xfs-logcheck --apply-intents --replay output.img input.img`
to complete pending frees on an offline copy. After metadata replay,
the tool checks both trees, their keys and sibling
links, the AGF counters, and the active AGFL entries. It coalesces adjacent
free ranges, distributes the ordered records across existing leaves, and
updates ancestor keys and AGF counters. It also updates the primary
superblock free-block count on volumes with eager counters. The on-disk
lazy counter is left for clean-unmount accounting. When the record count
requires a resize, the tool plans the block count at each level from
the leaves up. It preserves existing blocks where their occupancy
allows and can add or collapse a root. Each tree block moved between
a tree and the AGFL updates the AGF accounting. If a split
needs more blocks than the AGFL holds, replay takes them from the edge
of a previously free extent. It updates both free-space trees and
counts the transfer in the AGF. Moving an entire free extent can
reduce the record count enough to avoid the split. Running out of
eligible reserve blocks or slots, exceeding the supported tree depth,
or overlapping free or reserved space prevents
publication. The output retains the journal and is an intermediate
recovery fixture.

Root-leaf and two-level stock V4 fixtures matched Linux recovery for
free-space records, AGF counters, and inode mappings. The two-level
fixture contained 946 free-space records in each tree after recovery.
Two further stock crash cuts exercised root splitting. The recovered
inode mappings and the union of free extents, AGFL entries, and
free-space tree blocks matched Linux. Linux also rebalances the AGFL
before freeing extents, so individual counters and tree shapes can
differ. A prepared stock fixture with the logged AGFL reduced to one
entry verified that on-demand replenishment preserved the recovered
inode mapping and the same allocator-managed blocks. Synthetic fixtures
cover root collapse, leaf growth and contraction, AGFL capacity failures,
and replenishment with an empty reserve. Sparse fixtures exercise a full
two-level tree growing a third level and a three-level tree collapsing
to two levels. Each fixture reopens the resized tree to apply a second
extent free.

Use `xfs-logcheck --reclaim-unlinked --check-unlinked --replay output.img input.img`
to reclaim unlinked V2 regular files with inline or B+tree extent maps. Add
`--apply-intents` when the journal also contains pending extent frees.
Reclaim runs after extent-intent completion. It returns each mapped
extent to its allocation group, frees the inode in the inode allocation
tree, advances the inode generation, empties the AGI bucket and updates
the AG and eager superblock free-inode counts. A failure anywhere in
the chain prevents publication. The journal remains dirty on a dirty
input, so the output is still an intermediate recovery fixture.

For a stock crash image with two open files in one unlink bucket,
the resulting inode slots, AGI, allocation tree roots and free extent
list matched Linux recovery. A synthetic image also checks eager
counter updates and rejection of an unsupported second inode.

When the last allocated inode in a 64-inode chunk is reclaimed and the
inode tree consists of a root leaf, replay removes its chunk record and
returns the chunk's blocks to the free-space trees. The AG loses 64
inodes, including 63 previously free inodes. Eager superblock counters
track the same changes. The root leaf stays allocated even when it has
no records. A synthetic chain exercises two successive chunk removals,
including compaction of the leaf and coalescing the returned space.
In a stock crash fixture with one open, unlinked file left in a chunk,
Linux recovery retained the AGI last-allocation hint after deleting the
chunk. Offline replay preserves that hint. The recovered AGI, inode
tree records, AGF fields and free extents matched Linux.

For multi-level inode trees, replay validates the tree, compacts the leaf
and updates affected ancestor keys. An underfull node borrows a boundary
entry from an adjacent child under the same parent when one can spare
an entry. Otherwise replay merges the nodes and repairs the sibling links.
An internal-node merge can propagate to the root. If the root is left
with one child, replay promotes the child. Removed tree blocks return to
the free-space trees. Sparse three-level fixtures exercised internal
redistribution in both directions and a cascading merge that collapsed
the root.

For B+tree extent maps, replay validates the node levels, keys, sibling
chains and inode block counts before returning data and tree blocks to
free space. It rejects overlapping runs, including overlaps with the
inode's own chunk. On a stock crash image with 33 extents and one
extent-tree block, the freed inode core, AGI counts and free extent
list matched Linux recovery.

Replay can also discard short-form extended attributes stored in the
inode. It checks the fork length, entry count and each name and value
boundary before discarding the fork. On a stock crash image with a
short-form user attribute, the freed inode core, AGI counts and free
extent list matched Linux recovery. A truncated entry is rejected
before the output image is published.

For external attribute forks, replay walks their extent lists or B+trees
and returns the mapped attribute blocks and any mapping nodes to free
space. Data and attribute ranges are checked together for physical
overlap and against the inode's total block count before any extent is
released. A stock V4 crash image with a 10,000-byte remote attribute
matched Linux's recovered inode core, AGI counts and free extent list.
Synthetic fixtures also cover an attribute mapping B+tree and reject a
block shared by the data and attribute forks.

Unlinked symlinks can be reclaimed from inline or remote form. Replay
checks the inline target bounds or the single written block mapping for
a remote target on a 4 KiB V4 volume. Both forms matched Linux recovery
on a stock crash image containing two open, unlinked symlinks.

Replay can reclaim an empty short-form directory after validating its
header, parent inode encoding and lack of directory entries. A stock V4
crash image with an open directory removed by `rmdir` matched Linux's
recovered inode core, AGI counts and free extents.

Replay also supports an empty V4 block-format directory on a volume
with 4 KiB directory blocks. It checks the single written mapping,
both dot entries, free record boundaries and the live index entries.
The synthetic fixture exercises a stale index slot and releases the
directory and external attribute blocks together. Separate directory
data and index blocks, larger directory blocks, other inode types,
flagged inodes and quota accounting remain open.
Use `build/tools/xfs-logcheck --finalize --replay output.img input.img`
to publish a clean offline copy. This mode replays committed metadata,
completes pending extent frees, drains the unlinked buckets, and
rebuilds lazy primary-superblock counters from the allocation groups.
It appends a checksummed V2 unmount record at the recovered head and
verifies the result before publishing an output file. A replay error
prevents publication. Finalizing the resulting clean copy is idempotent.

Stock 512-byte and 4 KiB sector crash images and a stock truncation
journal cut with an outstanding extent-free intent passed
`xfs_logprint -t` and `xfs_repair -n` after finalization. A prepared
stock-based fixture placed the new unmount record across the journal
boundary. Belka mounted that copy and the recovered 4 KiB sector image
read-only in QEMU. The host suite covers eager and lazy counters,
ring wrap, pending intents, and failure before publication.

The block-device registry now serializes claims by disk range. A mount,
swap activation or raw write excludes conflicting claims on the same
disk or an overlapping partition. Disjoint sibling partitions can be
used independently. The VFS acquires a claim before probing a
filesystem and holds it through buffer teardown. The exclusive recovery
claim also excludes raw reads and partition probing. Normal mounts
continue to permit raw reads.

The block flush API reports unsupported operations and propagates
device errors. VirtIO requires its negotiated FLUSH feature, and USB
mass storage returns the command status. NVMe can complete without a
command when the controller advertises no volatile write cache. Future
on-device recovery must use the exclusive claim and treat any failed
flush as a failed durability boundary.

The kernel recovery write path acquires the exclusive device claim
before reading the superblock and journal. It reserves room for the
clean marker outside the active log. It accepts only ascending,
non-overlapping home after-images aligned to the filesystem sector,
with all destinations outside the journal. Before publishing the
clean marker, it flushes the home writes and, for a marker spanning
multiple device sectors, flushes the body before writing the header.
A preflight flush rejects devices that cannot supply the first
durability boundary. A failed write or flush stops the sequence.

Recovery can restart if the clean marker's entire body reached disk
and its header sector still carries the previous cycle stamp. Under the
exclusive claim it reconstructs the expected body from the last dirty
record, checks every body byte, and verifies the original head with just
those reserved sectors masked. It reuses the same reservation for redo
and clean publication. Ordinary mounts still require a complete clean
record.

Kernel self-tests model volatile and durable writes and exercise restart
both with and without ring wrap. They also reject a changed body and a
header sector that already carries the new stamp.

Before it will write, the kernel recovery path must walk the active V2
journal under the same exclusive claim. It validates record order,
cycle stamps and checksums, and assembles little-endian Linux
checkpoints by transaction ID. It delivers complete checkpoints to an
in-memory staging callback in commit order and discards incomplete
transactions at the head. If any record or callback fails, the caller
discards the staged result and the writer remains disabled. Tests cover
split regions across a ring wrap, an interleaved incomplete transaction,
and invalid record linkage, checksums and continuations.

Ordinary metadata buffer items can now be staged as private, sorted
filesystem-sector after-images. A first walk validates destinations and
dirty runs and records the latest cancellation for each exact buffer
range. A second walk skips that checkpoint and older writes to the same
range, and applies later writes to the shared sector images. Overlapping
buffer shapes share the same staged sectors. Clean 128-byte chunks
within a touched sector retain their home bytes. A malformed item or a
failed staging read leaves recovery writes disabled.

Kernel staging also handles Linux V2 inode items and inode buffers. It
checks the inode number against the logged home address and honors
the V4 flush counter. Within a checkpoint it stages inode-allocation
buffers first, inode cores and forks next, and unlinked pointers last.
Inode items share their endian codec with the offline tool. Staging
accepts local and extent-list forks and translates logged long B+tree
roots to compact on-disk roots. Tests exercise an inode allocation
followed by a core update and unlink pointer in the same checkpoint,
as well as stale cores, invalid addresses and malformed unlink pointers.

Journal replay also accepts V2 core-only inode frees. A free core has an
empty extent fork, no links and no allocated blocks. It can retain the size
of a former inline object. After staging the journal, recovery checks that
any inode still free has its free bit set in the inode allocation tree and
has been removed from the AGI unlinked chain. A later checkpoint can reuse
the inode. Tests cover that replay order and reject a free core whose
allocation bit or unlink pointers still show the old state.
[XFS inode log item](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/journaling_log.asciidoc#Inode_Log_Item)

Kernel staging matches committed extent-free intents and completions in
checkpoint order. It validates both V4 item layouts and checks each
intent's ranges against the allocation groups and internal journal. It
accepts a completion for an intent preceding the active tail. An
unmatched intent or a nonempty AGI unlinked bucket prevents home writes
and publication of the clean marker.
Recovery walks each chain using the replayed AGI, inode cores and inode
allocation tree. It checks bucket membership, inode allocation, zero
link counts, cycles, and bounds within the allocation group. Corrupt
chains fail the metadata checks. When each chunk retains another allocated
inode, the kernel can prepare an orphan checkpoint for regular V2 inodes with
inline or B+tree extent maps, V2 symbolic links with inline or single-block
targets, empty V2 directories in short form, in one directory block, or in
leaf or node format with an extent-list mapping, and
V2 device nodes, FIFOs and socket inodes. The checkpoint updates the inode
cores, allocation bits, AGI buckets and free-inode counts.
Recovery must stage the published checkpoint again before writing home
blocks. Eager counters update in the checkpoint and lazy counters are
rebuilt from the replayed AG headers. When both types of work are pending,
recovery validates the orphan chains before publishing the extent-free
checkpoint. Pending frees must avoid the inode chunks and inode-tree
blocks that the chain walk uses. The orphan planner restages the journal
and can publish its checkpoint under the same device claim. Home writes wait
until both operations have been replayed. Kernel self-tests cover
reopening between the checkpoints, interruption during the second
append, and insufficient room for the orphan checkpoint.

Recovery can also release an inode chunk when its last allocated inode
is unlinked. A single-leaf inode allocation tree must retain another chunk.
In a two-level tree, a leaf at minimum occupancy can take one record from
an adjacent leaf with a record to spare. If neither neighbor can donate,
recovery merges two leaves, repairs the outer sibling link, and removes the
old child from the root. If one child remains, the AGI names that leaf as
the new root. Recovery includes the retired tree blocks in the same
extent-free intent as the inode chunk. In deeper trees, recovery can remove
a record if the leaf retains enough records, borrow from a neighboring
leaf, or merge two leaves. Borrowing and merging can cross parent
boundaries. Recovery prefers a merge whose parent keeps its minimum
occupancy. Otherwise the parent that loses a child falls below its
minimum and is rebalanced at its own level. It takes one child pointer
from a sibling with one to spare, right sibling first, or merges with a
sibling at the minimum. The merge removes a pointer from the next level
up, which is rebalanced the same way. A root left with one child gives
way to it: the AGI names the child as the new root, the tree loses a
level, and the old root is retired with the other emptied blocks.
Self-tests start from a three-level tree with both parents at the
minimum, where the parents merge and the tree drops to two levels, and
from one where the right parent has a pointer to spare and lends it.
Recovery checks the leaf records, sibling links at every level, parent keys,
allocation-group counters, and the chunk's physical bounds. A change to a
leaf's first key propagates through ancestors whose first key also changes.
Later reclaims in the same checkpoint follow the updated keys to find moved
records. The reclaim checkpoint removes the record, subtracts 64 inode
slots from the counters, and records the chunk's blocks in an extent-free
intent. The next checkpoint completes that intent.
The reclaim checkpoint cancels earlier inode and buffer redo using each
item's original disk range. Overlapping ranges get their own cancellations,
and matching ranges share one. If the same checkpoint reclaims several
inodes in the chunk, recovery drops their staged inode-core writes when
it retires the chunk. It keeps the unlink, allocation, and extent-free
updates for all reclaimed inodes. Recovery drops staged writes to retired
tree blocks and rejects redo ranges that cross retirement boundaries.
[XFS inode allocation trees](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/f512c164a1d0e83a54eabf757be689c3f8bc54a7/design/XFS_Filesystem_Structure/allocation_groups.asciidoc#Inode_Btrees)

For an orphan with data blocks, the reclaim checkpoint also contains an
extent-free intent for its written and unwritten extents and any external
mapping blocks. It checks B+tree levels, separator keys, sibling links,
and extent and block counts in the replayed view. Buffer cancellations
suppress earlier logged writes to freed mapping blocks, remote symlink
targets and directory blocks. Recovery checks the target length and bytes
for symbolic links. For directories it checks the parent inode address and
verifies emptiness from the short-form header or from the dot entries and
their leaf index in the replayed block. The extent list must cover that
directory block without holes. A directory block can span 4 to 64 KiB and
use multiple physical extents. Recovery reads it in logical order and
cancels the journal buffer for each mapped segment. Reclaim checks the fork
split and validates short-form attribute entries. External attribute forks
share the extent and B+tree walkers and contribute their blocks to the same
free intent as the data fork. Before appending the intent, recovery validates
the pending frees against the inode metadata and the free-space trees, and
checks space for the reclaim checkpoint, the extent completion and the clean
marker.
Recovery can reopen after detaching the extents and finish their release
from the durable intent.
Home writes wait for the completion checkpoint.

Directory inactivation can log a zero inode size before its extent frees
finish. Journal replay accepts that size only for an unlinked directory.
Orphan recovery accepts an extent-format directory at zero size after all
data extents have been detached, and still checks and frees its attribute
fork. If the data fork still holds one complete directory block, recovery
checks its dot entries and leaf index before releasing it. Any separate
extent-free intent completes before orphan reclaim proceeds.
An empty directory in leaf or node format has blocks in the leaf space,
and may also have blocks in the free-index space. Recovery reads every
mapped directory block in logical order. Data blocks may hold only the
directory's own "." record and its "..", once each, and leaf blocks may
index only those two records, with a stale count that matches their
unused entries. Node and free-index blocks are checked by magic number.
A nonzero size must end at the last data block. Each directory block must
lie within one extent. Recovery frees all of them with the inode and
cancels earlier logged writes to each block. With a B+tree mapping,
recovery takes the extent records from the tree leaves while it collects
the tree blocks, and frees those blocks too.
[XFS directory layout](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/directories.asciidoc)

Special inodes have a device-format data fork with no data extents. The
journal can supply a device number in the inode item header, alongside an
independent attribute fork update. Recovery uses the inode's attribute
fork to account for and release any blocks held by a special inode.

The shared V2 codec can encode a complete Linux little-endian
checkpoint containing full metadata buffers and extent-free completions.
It packs cycle words across extended headers and ring wrap, and reserves
room for both the checkpoint and its subsequent clean record outside the
original active log. Host fixtures cover 512-byte and 4 KiB alignment,
extended headers, failed reservation and checksum errors. Kernel tests
replay a generated completion checkpoint against an earlier intent and
verify the clean record emitted after its home write. Linux recovered
generated AGI buffer updates on disposable stock V4 images of both
sector sizes, and both images passed `xfs_repair -n`.

The kernel recovery interface can publish a prepared checkpoint while
holding the exclusive claim. It selects a transaction ID that does
not collide with an incomplete transaction, reserves the checkpoint
and following clean marker together, then flushes the checkpoint body
before writing and flushing its header. It invalidates the old staging
result and requires metadata to be staged again from the updated log
before any home writes. Tests inject failures at all append steps,
exercise a wrapped checkpoint, and verify that a reopened log replays
the durable completion before it writes or cleans the home image.

If an interrupted append left the checkpoint header unpublished, the
restart interface can rebuild the checkpoint under an exclusive claim
from the previous active window. Until verification succeeds the
planner can only stage in memory. At least one body sector must match
the rebuilt record exactly. Each other body sector must either match
or still carry the old cycle stamps, and the header sector must carry
the old stamps. Recovery then rechecks the original journal frontier
with just the reserved body sectors masked before retrying publication.
Tests cover a complete body, a partially persisted wrapped body, a
changed on-disk body and a different reconstruction.

The kernel allocator can prepare one extent-free checkpoint for multiple
outstanding EFIs and extents across V4 allocation groups. It reads staged
metadata and validates both free-space trees in each affected group. It
rejects overlap between pending extents or with existing free space, AG
headers, tree roots, blocks on the AGFL or the journal. It merges each
group's pending extents before checking leaf capacity.

For one- and two-level indexes, recovery can resize the trees. For internal roots,
it validates child pointers, sibling chains, separator keys and leaf
occupancy. It compares both ordered indexes and checks that tree blocks do
not overlap free space or AGFL entries. It redistributes the merged
records and chooses each tree's shape independently. A root leaf grows
children only when its records exceed leaf capacity. A tree that needs
more leaves takes blocks from the AGFL head. When that reserve falls
short, recovery moves blocks from the largest previously free range
to the AGFL tail and recalculates both tree shapes. The pending EFI
extents stay free, and removing a whole old record can avoid a split.
A tree that needs fewer leaves returns trailing leaves at the AGFL
tail. An internal root collapses
when its records fall below the minimum occupancy for two children.
At exactly that minimum, an allocation group can retain a root leaf in
one index and an internal root in the other. The checkpoint includes
the updated links, keys and AGF counters. It also includes the AGFL
sector when recovery refills it or returns retired leaves. Each retired
block gets a buffer cancellation so earlier logged writes to it are
skipped during replay.
[XFS buffer log item](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/journaling_log.asciidoc#Buffer_Log_Item)

When either tree has three levels or the merged records exceed the
capacity of the two-level roots, recovery uses a traversal that
validates the full trees and stages only changed blocks. It preserves
existing leaf boundaries where occupancy allows and propagates new
separator keys through their ancestors. When an index needs more leaves,
recovery splits overflowing leaves until the records fit. It prefers a
parent with a spare pointer. If the parent is full and the root has room,
recovery splits the parent first and moves half
of its child pointers to a new internal block. If a two-level index has
a full root, recovery moves its pointers into two new intermediate
blocks, then splits the overflowing leaf. The AGF records the new depth
and keeps the original root block. Both indexes can grow to three
levels in the same checkpoint. Growth uses the AGFL reserve. If it
falls short, recovery takes blocks from the largest previously free
extent and recalculates both indexes' occupancy. It can refill again if
a later split needs another internal block. Recovery stages the growth
of both indexes before rewriting their leaves, so a late refill can
change the records assigned to either index. A refill can remove a whole
extent and make a split unnecessary. The same checkpoint updates
both indexes, the AGFL and the AGF counters. The refill transfers
already free blocks, so the global free count increases only by the
space returned by the completed intents. When an index needs fewer leaves,
recovery merges adjacent leaves that fit in one block until the remaining
leaves can meet minimum occupancy. If a retiring leaf's parent can lose
a pointer, recovery removes that pointer directly. If the parent is at minimum occupancy,
recovery can instead merge it with an adjacent parent when their
remaining child pointers fit together. If these are the root's only two
children, recovery moves the leaf pointers directly into the original
root block, retires both intermediate blocks and lowers that index's
depth in the AGF. It returns the retired blocks to the AGFL and cancels
older logged writes to those blocks in the same checkpoint. A block
staged during one merge can be retired by a later merge. Its cancellation
is retained and its obsolete afterimage is discarded. The checkpoint
includes the AGF, roots and changed descendants. A small
free can fit within one journal record even when the trees contain
hundreds of blocks. The same path supports an allocation group with
a three-level index and a shallower index.

The checkpoint emits the allocator buffers in group number order,
followed by an EFD for each EFI with its original ID and extent list.
For eager counters, one primary-superblock update accounts for all
groups. Recovery validates the whole batch and reserves space for the
checkpoint and clean record before writing to the device. It rebuilds
the same vectors after an unpublished append and stages the journal
again before writing home sectors.
When the pending intents do not all fit in one journal record, the
checkpoint completes whole intents in bucket order while there is room,
and `free_remaining` tells the caller to publish it and build another.
An EFD must name its intent's whole extent list, so a single intent is
never split. An intent whose own groups and completion overflow the
record still fails with `ENOSPC`. Before a partial batch, recovery
checks that no two pending extents in any group overlap. Otherwise a
later batch could fail on a conflict after an earlier one had been
published. The orphan preflight still requires its intent to fit whole.
[XFS allocation-group layout](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/728d229c0c67ee41f8ac9e67ec7356d0235d8d0a/design/XFS_Filesystem_Structure/allocation_groups.asciidoc)
[XFS journal format](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/journaling_log.asciidoc)

Before cleaning a lazy-counter filesystem, recovery recalculates the
primary inode totals from the staged AGI headers and the free-block total
from the staged AGF counts for free extents, AGFL entries and free-space
tree blocks. It stages any corrected superblock with the other home writes,
which are flushed before the clean marker. This also applies to recovery
without a deferred free. The self-tests use stale home counters in two
allocation groups, including a short final group, and exercise restart
after the checkpoint body flush and after the home flush.
[XFS superblock counters](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/allocation_groups.asciidoc)

### Mount-time recovery

A read-only mount replays a dirty journal only when asked:
`mount -F xfs -o ro,recover /dev/<device> /mountpoint`. Without
`recover`, a dirty journal refuses the mount, and the console message
names the option. `mount` passes a versioned `struct xfs_mount_data`
(`<sys/mount.h>`) as the mount data argument. The kernel rejects an
unknown version, unknown flags or a size mismatch with `EINVAL`, and
`mount` refuses `recover` for other filesystem types.

For a recovery mount, `xfs_mountfs` drops its ordinary device claim,
invalidates cached buffers and runs `xfs_recover`, which takes the
exclusive recovery claim. It then reclaims the ordinary claim,
invalidates the cache again and requires a clean journal before it
mounts. If another claimant takes the device in between, the mount
fails without touching it.

`xfs_recover` (`sys/fs/xfs/xfs_recover.c`) composes the recovery steps
described above. If the journal ends in an unpublished checkpoint from
an earlier interrupted recovery, it first rebuilds and publishes that
checkpoint with the extent-free planner, then with the orphan planner.
It then stages the journal. While staging reports outstanding
extent-free intents, it publishes free checkpoints until
`free_remaining` is clear. While it reports open unlinked inodes, it
publishes a reclaim checkpoint. Each publish is followed by a fresh
staging pass. Once staging succeeds, it writes the home after-images
and the clean record. A clean journal needs no writes. Any other
refusal from staging ends recovery with its error, and a bound on the
number of rounds stops a cycle with `EIO`. A self-test drives
`xfs_recover` over an image with both an outstanding intent and an
open unlinked inode, in both sector sizes and with lazy counters. It
injects a crash at every write of the sequence, reverting the image to
its last flushed state, and requires a second run to complete the same
result. A corrupt image is refused with no writes.

`make test-xfs` also recovers stock images. `tools/mkxfs-test.sh` builds a
512-byte and a 4 KiB sector V4 image with stock `mkfs.xfs`, which
`xfs_repair -n` must accept. It then gives each image the state a crash
leaves after an unlink and a truncate commit but before either completes.
`xfs_db -x` removes `/orphan/victim`'s name and links and `/crash/freed`'s
only extent at home. `xfs-logcheck --inject-crash` then appends one
checkpoint after the clean record. The checkpoint logs the AGI sector
with the victim on its unlinked list and an extent-free intent for the
detached blocks. Only the journal holds that pointer and intent, so the
image is consistent only after replay. Stock `xfs_logprint -t` decodes
the record. The orphan is in allocation group 1, the intent is in group 0
and the journal is in group 2.

The console test refuses a plain read-only mount of the 512-byte copy and
then mounts it with `recover`. It reads the surviving file and checks that
the orphan directory is empty and the truncated file has no data. After
the boot, `xfs_repair -n` must accept the image.

`tools/xfs-crash-test.sh` then cuts power at every write of recovery.
Each copy of either image is on its own NVMe namespace behind QEMU's
`blkdebug` driver. The driver fails every write from the Kth on, so the
device keeps exactly the first K-1. One boot runs recovery into the cuts.
A second boot without them must finish recovery on every copy and find
the same files. On the host, `xfs_repair -n` must accept every copy, its
journal must be clean, and its bytes outside the journal must match the
copy whose recovery finished before its cut. Batches of 24 cut points per
sector size continue until a copy finishes before its cut. Recovery made
60 writes on the 512-byte image and 17 on the 4 KiB image. Before the
head scan below accepted unpublished bodies, a kernel with the
interrupted-checkpoint resume disabled failed this sweep.

The stock images exposed one refusal. Stock prototype files carry the
preallocation flag, and orphan reclaim had refused any inode flags.
Reclaim now refuses only the realtime flag, whose extents are not on the
data device. It clears the flags of an inode it frees, as it already
clears the mode, size and fork fields.

The [stock-kernel exchange](#stage-3-stock-kernel-exchange) also cuts
Belka's recovery after it has logged an extent-free completion. Stock
Linux finishes recovery on both sector sizes.

### Unpublished record bodies

A writer flushes a record's body before it writes the header sector, so a
crash between the two leaves sectors stamped with the new cycle just past
the head, while the header's slot still carries the previous lap's stamp.
That body was never published. Belka's live writer (Stage 3) leaves this
pattern, and so can a stock writer. The strict head scan rejects it.

A tolerant scan reads the stamps of the whole ring as runs and looks for the
one head that explains them. Blocks from the head to the end of the ring
must carry the previous lap's stamp and blocks before it the head's lap.
Within one maximal record (520 basic blocks, or half the ring if that is
smaller) after the head, but never at it, a block may instead carry the
stamp it would be published with. Exactly one head must fit. The last
record must then end exactly at that head, so a published record with a
missing body sector is still refused. The scan finds that record's header
by searching back from the head over the same span.

The clean-journal check at mount uses the tolerant scan, since leftovers
after a clean record change nothing. Recovery first tries the strict scan
and, when it fails, the resume of its own interrupted checkpoint. If
neither applies, it starts again with the tolerant scan. Before it writes
anything, it restamps the leftovers with the stamp a never-written block
there carries, and flushes; the writer's open does the same on a clean
journal. A record written at the head could otherwise end just before
them, so that the stamps fit two heads (a stock head search would back
up over that record instead). Self-tests place leftovers after a dirty
and a clean record, wrapped to the start of the ring and at the edge of
the span. They reject a leftover in the header's slot, one block past the
span and a cycle no writer has reached. `xfs_recover` finishes an image
with a leftover body past its head, after which the strict scan agrees,
and a writer's open on a clean journal restamps one.

### V4 driver limitations

The V4 driver does not handle the following cases. Recovery fails
before it writes any home metadata, and the mount is refused. A
checkpoint that an earlier batch already published stays valid. Such a
volume needs stock Linux recovery or `xfs_repair`.

- **Torn journal records.** A published record whose header or body
  fails the cycle-stamp and byte checks is rejected rather than truncated
  at the last good record. Only an unpublished body past the head is
  accepted (see "Unpublished record bodies").
- **Deep free-space trees.** Recovery resizes free-space indexes of up
  to three levels. A tree that would need a fourth level fails.
- **Oversized extent-free intents.** An EFD must name its intent's
  whole extent list, so an intent whose groups and completion do not
  fit in one journal record fails with `ENOSPC`. Batches of smaller
  intents are split across checkpoints.

Live transaction reservations belong to the Stage 3 writer.
[XFS symlink layout](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/symbolic_links.asciidoc)
[XFS directory layout](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/directories.asciidoc)
[XFS short-form attribute layout](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/extended_attributes.asciidoc)
[XFS inode item format](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/journaling_log.asciidoc#Inode_Log_Item)
[XFS extent B+tree layout](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/data_extents.asciidoc)
[XFS inode core](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/ondisk_inode.asciidoc)
[XFS journal items](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/journaling_log.asciidoc)
[XFS allocation-group free-space trees](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/728d229c0c67ee41f8ac9e67ec7356d0235d8d0a/design/XFS_Filesystem_Structure/allocation_groups.asciidoc#AG_Free_Space_Btrees)
[XFS allocation-group inode information](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/728d229c0c67ee41f8ac9e67ec7356d0235d8d0a/design/XFS_Filesystem_Structure/allocation_groups.asciidoc#Inode_Information)
[XFS buffer item format](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/journaling_log.asciidoc#Buffer_Log_Item)

## Integration stages

The initial read-only implementation lives in
[`sys/fs/xfs`](../../sys/fs/xfs). Mount it with
`mount -F xfs -o ro /dev/<device> /mountpoint`. It accepts regular files,
directories, symlinks, device nodes, FIFOs and sockets with V2 inodes. It
checks the journal's current cycle for a valid final unmount record,
including records that span the journal ring boundary. With
`-o ro,recover` it replays a dirty journal first (see "Mount-time
recovery" above).

Stage 1 reader details (2026-12-06):

- Data forks may be extent lists or B+trees with holes and unwritten
  extents. Holes and unwritten ranges read as zeros. Every device read is
  checked against the AG geometry, including a short last AG.
- Device inodes use the device fork format. The 32-bit device number
  holds a 14-bit major above an 18-bit minor, as observed from stock
  `mkfs.xfs` prototype entries, and `getattr` reports it as `va_rdev`.
  Opening a device node returns `ENXIO`, because Belka reaches devices
  through devfs. FIFOs open through fifofs, and only regular files,
  directories and symlinks refuse write access with `EROFS`.
- Lookups in block, leaf and node directories use the hash index. The
  name hash rotates the running value left by seven bits and folds in
  each byte, checked against `xfs_db hash`. Node blocks lead to the first
  child whose hash bound is at or above the name's hash, and runs of equal
  hashes continue through right siblings. The index must be in hash
  order, its stale count must match its zero addresses, and each address
  probed must land on a live data entry whose name has the indexed hash.
  Otherwise the lookup fails with `EIO`. `readdir` still walks the data
  blocks in offset order.
- Attribute forks are read in short form, leaf, node and remote-value
  layouts, with namespace flags `0x02` (trusted) and `0x04` (secure)
  observed in fixtures. Inodes with attributes are accepted. Belka does
  not evaluate access control lists yet, so an inode whose trusted
  namespace holds `SGI_ACL_FILE`, the access-list name that
  `xfs_repair` reports, returns `EOPNOTSUPP`. A default list
  (`SGI_ACL_DEFAULT`) only affects new files and is accepted. No system
  call exposes attributes yet.

`make test-xfs MKFS_XFS=/path/to/mkfs.xfs` generates disposable stock
images with a V4-capable version of xfsprogs, tests both sector sizes
and both V5 rejection paths, and compares pre- and post-boot hashes.
It is an opt-in target because it depends on a V4-capable host formatter.
The prototype file supplies files with holes and several extents, a
600-extent B+tree data fork, block, leaf and node directories with a
hash collision, device nodes and a FIFO. The 512-byte-sector image uses
120 MiB AGs, which leaves a 40 MiB last AG holding several of the test
directories. `xfs_db -x` from the same xfsprogs then marks an extent
unwritten, turns a FIFO into a socket and sets attributes in each
layout, and `xfs_repair -n` must accept the result. Deliberate damage
follows: placeholder access lists, an unmapped remote value and a
block-directory index entry that points into the middle of an entry.
`XFS_DB` and `XFS_REPAIR` override the tool paths.
The console test then checks the rest of the Stage 1 gate. Thirteen
mutating commands, covering create, mkdir, rmdir, remove, unlink, hard
and symbolic links, rename, chmod, chown, utimes, append, truncate and
mkfifo, must each fail with `EROFS`. `usr/tests/maptest`, installed on
the V4 images and run from them, so that exec also maps XFS pages,
compares shared, private and offset read-only mappings with `read()`
for holes, unwritten extents and the B+tree fork. It also checks that
private writes stay out of the file and that shared writable mappings
of a read-only descriptor are refused. Both run on the 512-byte and
4 KiB sector images.

| Stage | Belka work | Exit gate |
| --- | --- | --- |
| 0. Format and fixtures | Create original endian-safe parsers and a host inspector. Start with 4 KiB blocks, checked 512-byte and 4 KiB device sectors, V2 inodes and directories, one data device, an internal V2 log, and no realtime or quota state. Record shipped V4 flag sets, including `ftype`, `attr2`, unwritten extents, and lazy counters, and gate unsupported cases by feature and operation. | Parse stock images built with a pinned V4-capable `mkfs.xfs`. Compare geometry, inode identity, fork contents and directory entries against `xfs_db`. Reject unknown flags and malformed geometry. Include a stock V5 fixture. |
| 1. Read-only stock V4 | Put machine-independent code in `sys/fs/xfs`, register in `vfssw` and amd64 `files.mk`, and extend the block-device mount dispatch for an explicit `mount -F xfs -o ro`. Add `VFS_MOUNT`, `ROOT`, `STATVFS`, `SYNC` and `UNMOUNT`. Implement `VOP_LOOKUP`, `READDIR`, `GETATTR`, `ACCESS`, `READLINK`, `READ`, `GETPAGE`, `INACTIVE` and `RECLAIM`. | Mount clean stock images with shortform, block, leaf and node directories, inline and remote symlinks, extent lists, B+tree forks, sparse holes and unwritten extents. Verify all VOP mutations fail `EROFS`, read-only mmap works, and whole images hash identically after use. The V5 fixture must return `EOPNOTSUPP` with the version-specific kernel diagnostic in both mount modes, with zero block writes. |
| 2. Recovery and transaction substrate | Implement log scanning, replay into a test backing store, log reservations and ordered metadata buffer ownership. Cover inode buffer replay, stale/cancelled buffers, unlinked inode recovery, tail advancement, and I/O failure handling. Establish exclusive block-device ownership and verified flush support. | Crash and recover stock fixture transactions in both directions on the supported log ABI. Test power cuts around log writes, barriers, commit, checkpoint and clean unmount. Keep production mounts read-only until writer gates pass. |
| 3. Stock V4 writer | Implement free-space and inode tree updates, extent growth and truncation, directory mutation and inode deletion. Connect `WRITE`, `SETATTR`, `CREATE`, `REMOVE`, `LINK`, `RENAME`, `MKDIR`, `RMDIR`, `SYMLINK`, `PUTPAGE` and `FSYNC`. Maintain link counts, AG orphan chains and namespace atomicity. Enable exported writes only for the complete supported profile. | Exchange clean volumes with stock Linux in both directions. On disposable images have each side replay the other's dirty log, then run `xfs_repair -n` after clean unmount. Cover ENOSPC, fsync, open-unlink, hard links, rename replacement, range errors, and shared mmap before enabling it. |
| 4. Native format | Add the private volume and log identifiers and extended timestamp codec. Add native image creation and checking, including all secondary superblocks and journal state. Keep stock V4 as an independent mount path. | Verify codec boundary vectors, reads and writes past 2038, crash replay of extended times, and refusal by stock tools. Verify the migration path and explicit handling of times that exceed the destination range. |
| 5. Concurrency and adoption | Introduce per-AG parallelism, extent-aware writeback, delayed allocation and commit batching individually. Consider boot-root selection and installer integration once recovery and repair are usable. | Publish comparative workloads and crash regressions for each optimization. Keep ext2 available in the installer and recovery environment. |

For vnode identity, cache by mount and full inode number. Reuse the
shared vnode lifecycle and the generic name cache, and invalidate names
at namespace changes. Keep directory cookies stable under the VOP
contract and expose full inode numbers through `vattr` and `dirent`.
Keep regular data in the vnode page cache and give metadata buffers
one canonical cache key per disk range to avoid aliasing. Align the
locking plan with the VM fault path, which can enter `VOP_GETPAGE`
under the address-space lock. Document ordering and the unmount drain
before adding locks. The read-only mount uses `MS_RDONLY`. Its one option, `recover`, travels
in the mount data argument as the versioned, validated
`struct xfs_mount_data`.
[Belka VFS operations](../../sys/sys/vfs.h)
[Belka vnode operations](../../sys/sys/vnode.h)
[Belka lock order](lock-order.md)

For the first legacy writer, create an explicit allowlist of accepted
superblock flags and permitted inode formats. Preserve recognized data
whose writer is deferred, and reject write access when the driver
cannot preserve it. ACLs are permission inputs. Support them before
accepting ACL-bearing volumes, or reject those volumes. Read-only
mounts also need correct access checks. Other candidates for later
profile expansion include V1 inodes, external logs, realtime volumes,
quotas, and uncommon historical feature combinations.

The compatibility suite should include multi-AG images with a short
last AG, both V4 directory type settings, inode and directory tree
splits, dirty internal log fixtures, and synthetic bad metadata. Store
fixture recipes and expected results. Keep sector-level fault injection
on disposable images and run normal mount and syscall tests in QEMU.
Validate the legacy path with explicitly pinned tools and a kernel
that still supports V4.
[Stock Linux V4 support and deprecation](https://www.kernel.org/doc/html/latest/admin-guide/xfs.html)

### Stage 3 writer: the gate and live commits

During development, the writer was enabled by
`mount -F xfs -o writer /dev/<device> /mountpoint`. The option travels as
`XFS_MOUNT_WRITER` in `struct xfs_mount_data`, and `ro,writer` fails with
`EINVAL`. The writer requires a clock inside the stock timestamp range
and the superblock's inode-alignment feature. See the
[ordinary write profile](#stage-3-ordinary-write-profile) below. It opens the journal only when it is clean (after
`recover` if asked) and the device reports a working cache flush.
Until each operation is written, a writer mount fails it with
`EOPNOTSUPP`, while a read-only mount keeps `EROFS`. So far only
`VOP_SETATTR` is written, for mode, owner, group, times and the size of
a regular file (see "Stage 3 writer: truncation"). A writer mount opens
regular files for writing, so that `ftruncate` and `O_TRUNC` work;
`VOP_WRITE` still fails.

Each transaction commits synchronously, one at a time under the
journal mutex:

1. Encode one checkpoint at the head. Its tail is its own address and
   its previous-record field names the newest record.
2. Write the body, flush, write the header sector, flush. A crash
   before the header leaves an unpublished body (see "Unpublished record
   bodies").
3. Write the home metadata through the buffer cache, then flush.

The newest record stays intact while the next is appended, because a
crash in between replays it again. The head only needs one record's
room, so the ring never fills. Unmount appends a clean record after
the last commit's home flush. A failed append or home write stops
further commits on that mount and leaves the journal dirty for
recovery. This is the serialized starting point that the journal
compatibility section calls for. Batching, delayed home writes and
reservations come later.

An attribute change logs a Linux 64-bit inode item with only the core,
little-endian, and writes the same core home. The item names the inode's
8 KiB cluster, counted from the start of its 64-inode chunk, the shape
expected of stock writers. A Linux replay of a cut commit would confirm
it. The flush counter is logged as it stands at
home, so replay never takes the core for an older one. Explicit times
outside signed 32-bit seconds fail with `EOVERFLOW` before anything
changes, and so does any change while the clock is out of range.

A kernel self-test changes the attributes of an inode on the recovered
mixed fixture and unmounts, in both sector sizes, with a crash at every
write. After recovery the inode is either old or new, and new at every
crash point after the first that kept it. A completed change leaves the
fork bytes alone and the journal clean, and the journal reopens. In
`make test-xfs` the console test refuses a plain read-write mount and
`ro,writer`, then changes mode, owner and modification time of a file
and the mode of a directory on a copy of the 512-byte stock image, and
the owner and mode of a file on a copy of the 4 KiB image. The copies are
taken after `xfs_repair -n` accepts the images and before the deliberate
damage. It reads them
back after a plain read-only remount and checks that creating a file and
appending fail with `EOPNOTSUPP`. On the host,
`tools/xfs-writer-check.sh` requires both copies to pass `xfs_repair -n`
with a clean journal, and reads the new attributes back with `xfs_db`.
The [stock-kernel exchange](#stage-3-stock-kernel-exchange) exercises the
same inode-core transaction in both replay directions.

### Stage 3 writer: truncation

A size change of a regular file runs in its own transactions before any
other attribute in the same request, under the inode's rwlock (readers
and page faults take it shared) and the journal mutex. Blocks are kept
up to the end of the smaller of the old and new sizes, rounded up to a
block:

- **Shrink.** One inode-core transaction sets the new size, modification
  and change times. Then each extent, or part of an extent, mapped past
  the kept blocks is freed in one transaction of its own, last extent
  first. A crash in between leaves blocks mapped past the end of file,
  which a stock volume allows, never data inside the file that is gone.
- **Grow.** Blocks mapped past the old end, such as preallocation, are
  freed the same way. The rest of the old last block, if it is mapped
  and written, is zeroed with a direct data write and a flush (data is
  not journalled). Then one inode-core transaction sets the size and
  times. A crash before that leaves the old size, with only bytes past
  the end zeroed, so the new range always reads as zeros.

A free transaction logs the inode item with the core and, if any extents
remain, the data fork extent list (`XFS_ILOG_DEXT`), and the free-space
changes described in "Stage 3 writer: free space". After a change, cached pages from the old or new last
page on are dropped. Truncation refuses with `ETXTBSY` while the file is
mapped and with `EPERM` on an immutable or append-only inode.

A volume whose sector size differs from the device's fails with
`EOPNOTSUPP` before any change; a B+tree data fork is cut back as
described in "Stage 3 writer: B+tree data forks". A free that would
need more buffers than one transaction holds or a journal record fits
is refused before its own transaction. A grow then fails with the old
size; a shrink has already committed its size, so it succeeds, leaves
the rest of the blocks mapped past the end and says so on the console.

A kernel self-test truncates a file of two extents on the recovered
mixed fixture, whose free-space trees are single leaves, to 10 bytes.
That frees one extent whole and the second block of the other. It then
grows the file to 10000 bytes, in both sector sizes, with a crash at
every write. The crashes include those between a free's body and its
header, which the stale-sector restamp (see "Unpublished record
bodies") makes recoverable. After recovery the image shows one of the
steps, never an earlier step than a crash at an earlier write showed.
In every step both trees hold the same records, in order and apart, and
the free extents, the AGFL and the tree blocks, as the AGF and
superblock count them, account for exactly the blocks that the inode
gave up. The grown file's first block is zero past byte 10. In
`make test-xfs` the console test shrinks and grows `/data/extents` on
the 512-byte writer copy with `dd`; its group's free-space trees have
two levels, because `/data/btree` fragments it. The test empties
`/data/prealloc` (written and unwritten extents) with `O_TRUNC`, sees
`/data/btree` refused, and empties `/data/extents` on the 4 KiB copy. `tools/xfs-writer-check.sh`
now takes path, `xfs_db` field and value triples and checks the sizes
and block counts after `xfs_repair -n` accepts the free space.

### Stage 3 writer: free space

`xfs_alloc.c` changes one AG's free-space B+trees inside a transaction.
`xfs_alloc_begin()` reads the superblock, AGF and AGFL sectors and checks
the AGF and the AGFL ring. Each tree block it then reads is checked for
its magic, its level and its record count, and is kept with a map of
the 128-byte chunks the transaction changed. At commit, each changed
buffer is logged as a buffer item covering only those chunks, one
region per run of changed chunks, which Linux and Belka replay alike.
The home writes go out after the checkpoint is durable, as for inode
items. A transaction holds up to 24 tree blocks. One that needs more,
or whose items do not fit one journal record, is refused with
`EOPNOTSUPP` before anything is written.

A free of an extent:

1. **Refills the AGFL** to one block per level of each tree plus two:
   enough for a split at every level of both trees and a new root on
   each. The blocks come from the end of the longest free extent, which
   shrinks or leaves both trees. An AG with too little free space puts
   blocks from the start of the extent being freed on the list instead.
   They still count as free in the superblock.
2. **Merges** the extent with the free extents just before and after it,
   which may sit in a sibling leaf. The merged neighbours leave the
   by-count tree, the by-block tree updates one neighbour in place (or
   inserts the extent) and drops the other, and the merged extent goes
   into the by-count tree.
3. **Updates** the AGF's free count and longest extent (the last
   by-count record), and the superblock's free count. The superblock is
   logged even with lazy counters, so that a clean unmount leaves counts
   that a stock mount, which trusts them, gets right.

An allocation of between a minimum and a maximum length also refills the
AGFL first. It then takes the blocks at the hint when the free extent
there runs long enough past it. Otherwise it takes them from the start
of the shortest extent of the maximum length or more (the first such
by-count record), or else from the longest extent if that reaches the
minimum. When none does, it fails with `ENOSPC` and changes nothing.
What remains of the extent on either side stays free, so a cut from the
middle adds a record to each tree. The AGF and superblock counts drop by
the length taken. `xfs_alloc_extent()` runs one allocation as its own
transaction for the self-test. Writes log the file's new mapping in the
same transaction as the allocation (see "Stage 3 writer: writes").

An insert into a full block splits it in half. The new right block comes
from the AGFL, the sibling links on both sides follow, and its first key
goes into the parent, which splits the same way when full. A full root
gets a new root above it, and the AGF records the new root and depth. A
delete that leaves a block other than the root below half full takes
one entry from its left sibling under the same parent, or else from the
right one. If neither has one to spare, it joins the pair into the left
block, returns the right one to the AGFL and deletes its entry from the
parent, which may underflow in turn. A root node left with one child is
freed, and the child becomes the root. When a block's first key
changes, the keys above it follow. The AGF's count of tree blocks
(`btreeblks`, all tree blocks except the two roots) follows every new
and freed block. So the free extents, the AGFL and those blocks always
add up to the superblock's free count.

A kernel self-test grows the recovered mixed fixture to one AG of 1280
blocks whose two trees are full single leaves: 509 one-block extents and
one long one. Five one-block frees then split both roots, take entries
from siblings, join the leaves and collapse both roots. A second case
frees ten blocks into an AG with one free block, so that three of them
refill the AGFL. A third makes four allocations from the full leaves:
one at a hint that leaves free space on both sides and so splits both
roots, a whole one-block extent, the shortest extent that fits with no
usable hint, and five blocks from the middle of an extent. An allocation
longer than any free extent then fails with `ENOSPC` and writes nothing. Both run in both sector sizes, with a crash at every
write. Its fake disk copies only the ranges written since the last
flush into the durable image, which keeps the sweep to a few seconds.
After each recovery a checker walks both trees from the AGF:
ordering, keys, sibling links, levels and minimum fill, the same
extents in both and none adjacent, the AGF counts, an AGFL of distinct
blocks that are neither free nor tree blocks, and the superblock count.
The image shows a prefix of the changes, never a shorter one than a crash
at an earlier write left. The test does not reach a node split, which
takes about 87,000 free extents.

### Stage 3 writer: writes

`VOP_WRITE` on a regular file writes synchronously, through the page
cache, under the inode's rwlock for update and the journal mutex. Data
is never journalled. It goes straight to its blocks, and is flushed
before any transaction that makes it part of the file:

- **Mapped blocks.** The page is read in if it is not cached (zeros past
  the size), the bytes are copied in, and the whole page is written to
  its block. A size that grows inside the last mapped block, and the
  new times, are committed after a flush once the write is done.
- **Holes.** A run of up to 1 MiB is allocated, preferring the block
  after the extent that ends just before the hole, then near the inode,
  then any group in turn. The data is written into the new blocks (the
  rest of a partial block as zeros) and flushed. Then one transaction
  logs the allocation, the extent list (the extent before or after grows
  when the new blocks continue it, or a record is inserted), the block
  count, the size reached and the times.
- **Unwritten blocks.** Blocks inside an unwritten extent take the data
  the same way (zeros where it does not reach, as the extent reads).
  After a flush, one transaction of the inode alone marks them written:
  the extent splits into up to three records, and pieces of the same
  state that continue each other merge, so filling the blocks between
  two written pieces leaves one written extent.
- **Growing.** A write that ends past the end of file first frees any
  blocks mapped past it, as a grow by truncation does, so that every
  block the file gains holds data or zeros. A write that starts past the
  end also zeroes the rest of the old last block; the gap between stays
  a hole.

A crash therefore leaves the file as one of the transactions left it.
Overwritten bytes in blocks that were already mapped may be new before
their times are, as on any stock writer. A failed data write or flush
commits nothing more, and the cached pages from the write's start on are
dropped. A copy fault, `ENOSPC` or the file size limit part way is a
short write. A write by anyone but root clears the set-user-ID and
set-group-ID bits. `IO_APPEND` writes at the end; an append-only inode
takes nothing else, and an immutable one nothing at all.

A data fork that outgrows the inode becomes a B+tree; see "Stage 3
writer: B+tree data forks". Creation and removal are described next;
directories and links come later.

File writes stage physically contiguous pages in batches of up to
64 KiB. The block layer splits batches to the device's request limit.
A growth transaction can cover multiple batches and publishes the
mapping only after all of its initialized blocks reach disk. A short
copy into a new extent zeroes the other blocks in that allocation.

A kernel self-test writes to a two-block file on the grown fixture, in
both sector sizes, with a crash at every write: an overwrite inside a
block, an append that fills the last block and continues the extent into
a new block, a write past a gap of holes into a block of its own, and an
overwrite that runs from a mapped block on into two holes that the first
extent then covers. A second case writes into an eight-block unwritten
extent whose blocks hold stale bytes: its first block, two in the
middle (a three-way split), then those between, which merge into one
written extent. After recovery the size, extents and
times name a step no earlier than before, free space checks as in the
allocation test, and every byte inside the size is the step's or, in an
already mapped block, the next step's. The self-test's inode has no
vnode, so its writes go through a scratch page rather than the page
cache. In `make test-xfs` the console test appends to `/small/hello` on
both writer copies, appends a line and then 160 KiB to the
holey `/data/extents`, and writes the emptied `/data/prealloc` afresh;
On the 4 KiB copy it writes into `/data/prealloc`'s unwritten
extent. `xfs_repair -n` accepts the images and `xfs_db` reads the new
sizes, block counts and extent counts.

### Stage 3 writer: file creation

`VOP_CREATE` of a regular file in a short-form directory takes the
directory's rwlock for update and the journal mutex, reads the
directory inode from its home, and refuses a name that is there
(`EEXIST`, which an open without `O_EXCL` turns into a lookup). The new
inode comes from an existing inode chunk. The inode B+tree of the
directory's group, then of each other group in turn, is walked from its
leftmost leaf through the right siblings to the first record with a free
inode, whose free count must match its mask. Its lowest free inode is
taken: the mask bit is cleared and the record's, the AGI's and the
superblock's free counts drop by one. The inode's free image at home
must have the inode magic, version 2 and mode 0. Its generation is
raised by one, and the rest becomes an empty regular file in extent
format with the caller's mode, owner, group and times and one link.

The entry goes after the last one, at the block-form offset past the
highest in use, with the file type byte on volumes that have one and the
inode number in the directory's width. The directory's size, mtime and
ctime change with it. One transaction logs the directory's core and its
local data (`XFS_ILOG_DDATA` at the data's exact length, in a region
padded to four bytes), the new inode's core, and the AGI, the leaf and
the superblock as partial buffers. The homes are written and flushed
after it, as with the other transactions.

Not yet: a narrow short-form directory and an inode number past
32 bits; and special files. Symbolic links are described below. All fail with
`EOPNOTSUPP` before any change. Lookups and `readdir` now hold the
directory's rwlock shared. Directories past short form, and `mkdir`,
are described under "Stage 3 writer: directories". A volume with no
free inode gets a new chunk first, as "Stage 3 writer: new inode
chunks" describes.

A kernel self-test turns inode 194 of the grown fixture into a
short-form directory with one entry and creates three names in it, in
both sector sizes, with a crash at every write. After recovery the
directory lists the first names in order, each naming a distinct inode
that was free in the B+tree and is now an empty regular file of the
given mode and owner with a raised generation. The leaf's masks lose
exactly those inodes, the record, AGI and superblock free counts agree,
and the step is no earlier than a crash at an earlier write left. With
no crash, the existing and new names give `EEXIST`. In `make test-xfs`
the console test creates `/small/new`, appends to it and lists the
directory, reads the file back after a read-only remount, and creates
`/small/new4k` on the 4 KiB copy. `xfs_repair -n` accepts both images
and `xfs_db` reads the new files' mode, size, owner and block count.

### Stage 3 writer: removal

`VOP_REMOVE` looks the name up, then takes the directory's rwlock for
update and the journal mutex, and checks again that the name still
names the same file. One transaction logs the directory without the
entry (the entries after it move up and keep their offsets) and the
file's core with one link fewer and a new ctime. When that was the last
link, the same transaction puts the inode at the head of its group's AGI
unlinked bucket (agino modulo 64): the AGI as a partial buffer and the
inode's old next-unlinked pointer as an inode buffer item. The item
covers the inode's cluster with the inode-unlink flag and marks only the
128-byte chunk where the inode starts; replay takes the four pointer
bytes from it after the inode items.

The file stays readable through references that are open. When the last
one goes, `VOP_INACTIVE` frees it: its blocks one extent at a time, as a
truncation to zero does, then one transaction that logs the free core
(no mode, links, size, blocks or forks, as replay accepts for a free),
sets its bit in the inode B+tree leaf, raises the record's, the AGI's
and the superblock's free counts, and takes it off its list. The bucket
takes its next pointer when it is the head; otherwise the chain is
walked from the head through the homes, and the inode before it takes
its next pointer, logged as another inode buffer item. Its own pointer
becomes null the same way. The chunk stays allocated when it is all
free, which a stock volume allows.

A crash at any point leaves an orphan on its bucket at worst, with some
of its blocks freed. Journal recovery reclaims it as it does Linux
orphans (see "Mount-time recovery"). A free that fails
on a live mount leaves the inode on its list. Unmount leaves the journal
dirty so a later recovery can finish reclamation.

Not yet: special files; a file with an attribute
fork outside the inode or a data B+tree deeper than the writer supports;
a short-form directory
with eight-byte inode numbers. All fail with `EOPNOTSUPP` before any
change. An immutable or append-only file gives `EPERM`. Removal from a
block-form directory, and `VOP_RMDIR`, are described below.

A kernel self-test starts from the creation test's image with its three
files made, one of them given four blocks by a write, and removes the
names and frees the inodes, in both sector sizes, with a crash at every
write. After recovery the directory lists the names not yet removed in
order; each removed inode has a free core and its free bit, every AGI
bucket is empty, and the AGI, superblock and free-space counts have
taken back exactly what the removed files held. A name not in the
directory gives `ENOENT`. In `make test-xfs` the console test removes a
file it holds open on the 512-byte copy, reads it through the open
descriptor and lists the directory, and creates and removes a file on
the 4 KiB copy; `xfs_repair -n` accepts both images.

### Stage 3 writer: directories

A short-form directory whose next entry would not fit the inode's
literal area (or its 255-entry count) becomes a block-form directory
first, in a transaction of its own: a new block, in the directory's
group near the inode when there is room, holds "." and "..", then every
entry at the offset it had in short form, unused regions in the gaps
and up to the index, and the hash index of all the entries in order. The
inode's data fork becomes one extent of that block and its size the
block size. The transaction logs the inode with its extent list
(`XFS_ILOG_DEXT`), the whole block as a directory-block buffer item
(type 10, `XFS_BLFT_DIR_BLOCK`) and the allocation; the name is then
added as in a block-form directory. A crash between the two leaves the
converted directory without the name.

In a block-form directory (one block, with directory blocks the size of
a filesystem block), `sys/fs/xfs/xfs_dirw.c` edits the block's bytes:

- **Add.** Stale index entries are dropped first, and the space they
  held joins the unused region before the index. The entry goes in the
  first unused region that holds it, after eight bytes for its index
  entry are taken from the region before the index; the index entry is
  inserted in hash order, after any of the same hash. A block with no
  unused region before the index, or no region that holds the entry,
  has no room: the directory becomes a leaf directory (see "Stage 3
  writer: leaf directories").
- **Remove.** The entry's index entry goes stale (address zero, stale
  count up) and its bytes join the unused regions on either side.
- **Best free.** After each change the header's three slots are
  rewritten from the unused regions, longest first, the earlier region
  first among equals; unused slots are zero.

Entries never move, so readdir offsets and index addresses stay valid.
One transaction logs the directory's core and the 128-byte chunks of
the block that changed, with the new or removed inode's changes as for
short form. Directories with larger directory blocks, and node
directories, fail with `EOPNOTSUPP`.

`VOP_MKDIR` creates a directory in a short-form or block-form directory
the same way: the new inode is a short-form directory with no entries
and the parent as its four-byte parent (a parent past 32 bits fails with
`EOPNOTSUPP`), two links, and its six bytes of local data logged with
its core. The parent gains a link in the same transaction, up to
2^31 - 1 (then `EMLINK`).

A kernel self-test edits a block on its own, with and without file type
bytes: one made from short-form data, filled until it has no room,
every third name removed and added again, then emptied. After each round
the index is in hash order with live addresses on entries of that hash
and a stale count that matches, the data tiles the space before the
index with tags, the best-free slots name the three longest unused
regions, and the block holds exactly the model's names. A second test
creates six 19-byte names in inode 194 of the grown fixture, which
outgrows the inode partway, makes a subdirectory and removes one file
from the block, in both sector sizes with a crash at every write. After
recovery the directory holds a step's names, each a live inode of the
right kind; the removed file is free; the directory's links count the
subdirectory; and the AGI, superblock and free-space counts match, less
one block once the directory has its block. In `make test-xfs` the
console test makes `/small/sub` with a file in it and twelve long names
in `/small`, which then has a block, removes one, and reads them back
after a read-only remount; on the 4 KiB copy it makes `/small/d4k`.
`xfs_repair -n` accepts both images, and `xfs_db` reads `/small` as one
4096-byte extent with three links.

### Stage 3 writer: rmdir, links and rename

The namespace operations share two editors in `sys/fs/xfs/xfs_trans.c`.
A directory editor reads a directory's home inode and, in block form,
its block; it looks names up, adds, removes and repoints entries, reads
and sets the parent, and logs the core with the local data or the
128-byte chunks of the block that changed. An inode editor reads an
inode's core, changes its links, and puts it on its AGI unlinked bucket
when the last one goes. One transaction logs every directory and inode
an operation changed, with the AGI when an inode joined a bucket, then
writes them home. When a short-form directory must grow past the inode,
it becomes a block-form directory first, in a transaction of its own,
as for creation.

`VOP_RMDIR` takes the parent's and the child's rwlocks for update, in
inode number order, then the journal mutex. The child must still be the
named directory, name the parent as its parent, and hold nothing but "."
and ".." (else `ENOTEMPTY`). One transaction removes the name, takes the
parent's link for the child's "..", and logs the child with no links at
the head of its bucket. When the last reference goes, `VOP_INACTIVE`
frees it: a block-form directory first logs its core with size, blocks
and extent list at zero together with a cancel item for its block
(`XFS_BLF_CANCEL`), so that replay never writes the block's earlier
logged chunks over its next use, and frees the block in the same
transaction; then the inode is freed as a file is. Recovery reclaims a
directory left on its bucket at either point. The root, a mount point
and a name other than a directory give `EBUSY` and `ENOTDIR`.

`VOP_LINK` adds a name for a regular file and raises its link count in
one transaction: up to 2^31 - 1 (then `EMLINK`); a directory gives
`EPERM`, and a file that has lost its last name `ENOENT`.

`VOP_RENAME` looks both names up again under the mount's rename mutex,
which keeps directories from moving while it checks that a directory
does not move below itself (`EINVAL`): it walks ".." from the target
directory to the root, reading each inode from its home under the
journal mutex. It then takes the rwlocks of the source and target
directories, the moved directory and a replaced directory, in inode
number order, and the journal mutex, and checks that the names still
name the same files. A directory replaces only an empty directory
(`ENOTEMPTY`), a file only a file (`ENOTDIR`, `EISDIR`); two names for
the same file leave both. One transaction adds or repoints the new name,
removes the old one, points a moved directory's ".." at its new parent
(the old parent loses a link, the new one gains it), and takes a
replaced file's link, or all of a replaced directory's and its parent's
link for it, putting it on its bucket at none.

Lock order: the rename mutex, then directory rwlocks in inode number
order, then the journal mutex. Symbolic links and special files, and the
cases that removal lists, still fail with `EOPNOTSUPP`.

A kernel self-test runs 33 operations on inode 194 of the grown fixture:
directories made and nested, a file linked and renamed across
directories and over another file, a directory moved and renamed over an
empty directory, six names that turn a directory into a block that
then has names renamed within it, out of it and over each other, linked
and removed, and every directory removed again, block form included; in
both sector sizes with a crash at every write. Each step's image is
summarised as its tree of names with each inode's mode, links and size,
the inode B+tree leaf records, the AGI and superblock counts, and the
free blocks plus directory blocks; links must match the names that
count them, every bucket must be empty and free space must check. The
operations run in five phases, each from the clean image the phase
before left, and the test disk restores only the blocks a run wrote.
After each crash, recovery must reach the summary of a step of the
phase no earlier than the last crash's, and the run ends where it
started. Refused operations
(`EEXIST`, `EPERM`, `ENOTEMPTY`, `ENOTDIR`, `EISDIR`, `EINVAL` for a
loop, `ENOENT`) leave the image as it was. In `make test-xfs` the
console test links, moves and renames files and directories on the
512-byte copy and reads them back after a read-only remount, and links,
renames and removes a directory on the 4 KiB copy.

### Stage 3 writer: leaf directories

A block-form directory whose block has no room for a new name becomes a
leaf directory, in a transaction of its own. The block becomes the first
data block (magic `XD2D`): its index and counts become unused space,
joined to any unused region before them, and the best-free slots are
rewritten. A new leaf block (magic 0xd2f1) at the start of the leaf
space (byte offset 2^35) holds the live index entries in hash order,
their count and stale count, and at its end the best-free table: the
longest unused region of each data block, and how many there are. The
inode gains the leaf's extent; the size stays at the end of the data
blocks. The transaction logs the inode with its extent list, the data
block's changed chunks (buffer type 11, `XFS_BLFT_DIR_DATA`) and the
whole leaf (type 13, `XFS_BLFT_DIR_LEAF1`).

A leaf directory whose data blocks have no unused region long enough
for the new entry gains an empty data block first, also in a
transaction of its own: one unused region after the header, a new
best-free entry (the table grows down into the space before it, after
the leaf drops its stale entries if it must), and the size one block
further. The block extends the last data extent when it follows it on
disk, else it takes a new extent before the leaf's; an extent list that
would outgrow the inode fails with `EOPNOTSUPP`. A crash between either
of these transactions and the name's own leaves a valid directory
without the name; Linux leaves the same shapes.

Names then go into the first data block whose best-free entry holds
them, and an index entry goes into the leaf after any of the same hash
(stale entries are dropped first when the leaf is full). Removal frees
the entry's bytes, joining them to unused regions on either side, and
makes its index entry stale. Rename repoints an entry in place. Each
change logs the changed chunks of the data blocks it read and of the
leaf, and the best-free entry of the data block it changed. Data blocks
that become empty stay until the directory is removed. A leaf that
cannot index one more name grows into node form as described below.

Removing a leaf directory frees its data blocks and its leaf together
when the last reference goes: one transaction logs the core with size,
blocks and extent list at zero, a cancel item for every block, and the
free space, so recovery never sees a leaf directory without its leaf.
Blocks spread over more than one group, or more than 64 of them, are
left on the unlinked list for recovery to reclaim, as it already can.

Lookups on a mount (`sys/fs/xfs/xfs_dir.c`) took a directory whose size
is one block to be in block form. A leaf directory has that size until
it needs a second data block, as on Linux, so lookups now decide by the
first block's magic.

The namespace self-test continues past its first 33 operations with a
leaf directory: 30 links to one file under 255-byte names make it a
block at the first, a leaf directory with a second data block at the
15th and give it a third at the 30th, which the test checks. Renames
within it and out of it, a refused `rmdir` (`ENOTEMPTY`), removal of
the names in an interleaved order, `rmdir` of the directory with its
four blocks, and removal of the file follow. Crashes are swept through
every write of the operations that change a directory's form and of a
sample of the rest, which run once otherwise. The test reads leaf
directories from the image itself and checks that the leaf indexes
every entry and that the best-free table has one entry per data block.
In `make test-xfs` the console test makes `/small/big` a leaf
directory with 40 links under 200-byte names, removes two, renames one
out and reads them back after a read-only remount; makes another and
removes it; and `xfs_repair -n` accepts the image. The 4 KiB copy has
16 KiB directory blocks, which the writer does not change.

### Stage 3 writer: B+tree data forks

Writes, truncation and the free of an unlinked file now take a data fork
that is a B+tree as well as an extent list. `sys/fs/xfs/xfs_bmap.c`
reads every record of the fork into one sorted array at the start of
each transaction: from the inode, or from each leaf that the root in the
inode names, checking the leaves' magic, level, counts, sibling links
and the root's keys. A tree deeper than one level below the root fails
with `EOPNOTSUPP`. Each transaction then makes one edit to the array (a
mapped hole, written unwritten blocks, or the last extent cut back) and
lays the array out again:

- **In the inode while it fits.** An extent list that outgrows the
  inode (nine records in a 256-byte inode) moves whole into a new leaf
  block, and the inode takes a root of one level with one key and one
  pointer. A tree whose records fit the inode again, which only a single
  leaf can, goes back into it and frees the leaf.
- **Only the leaves the edit reached.** The leaves that held the
  changed records take the new ones evenly, in as few leaves as hold
  them (254 records each with 4 KiB blocks). A leaf that would overflow
  splits in two, with a new block; one that would fall below half full
  (127 records) takes in its right neighbour, or its left one at the
  end, and the pair is laid out again, which joins them when one block
  holds both and frees the other. The leaf after a changed run follows
  with its back pointer. The root's keys and pointers are rewritten from
  the array; a root with no room for another leaf fails with
  `EOPNOTSUPP` before any change.
- **One group.** New leaves come from the group that the transaction's
  free-space changes are already in (the data's, for a write into a
  hole or a free), or from the inode's or the old leaf's group. A
  change that would free a leaf in another group fails with
  `EOPNOTSUPP` before any change, as a free past one group already did.

The transaction logs the inode with its core and the root in long form
(`XFS_ILOG_DBROOT`: the 24-byte header, keys and pointers, which replay
turns into the inode's compact root), a new leaf whole, the changed
chunks of the others (buffer type 4, `XFS_BLFT_BTREE`) and a cancel item
for a freed one. The inode's block count includes the leaves. The
extent-list case logs exactly what it logged before.

A kernel self-test runs two cases on the grown fixture, in both sector
sizes, with a crash at every write. In the first, a file of eight
records whose last is a three-block unwritten extent takes a write into
its middle block: ten records, which move into a new leaf. A truncation
then frees the last two blocks: the first free takes the records back
into the inode and frees the leaf. In the second, a file of 381 records
in two leaves, the first full and the second at the minimum, takes a
write into a hole of the first leaf, which splits it; a truncation that
frees the last record then joins the last two leaves. After recovery the
image shows one of the steps, no earlier than before: the tree is well
formed (one level, linked leaves in key order, keys that match, no leaf
but an only one below half full), the free space is well formed and
short by exactly the data and leaf blocks the file holds, none of them
free, and the written block holds the data. In `make test-xfs` the
console test fills 130 holes of `/data/btree` (600 one-block extents
under a B+tree root) on the 512-byte writer copy, reads it back, cuts
it to 300 blocks and reads it back again, then empties it on the 4 KiB
copy, which frees its leaves and takes it back to an empty extent list.
`xfs_repair -n` accepts both images and `xfs_db` reads the new format,
size and counts.

### Stage 3 writer: shared mappings

A writer mount sets `VFS_MAPWRITE`, so `mmap` gives a writable
`MAP_SHARED` mapping of a regular file opened for writing (any other
file system, and a descriptor opened read-only, still gets `EACCES`).
The VM maps a shared page read-only until the first store faults; the
fault marks the page dirty and makes the translation writable. Dirty
pages are written back by `VOP_PUTPAGE`, which bdflush calls for pages
dirty for a while, sync and unmount call for all, and `VOP_FSYNC`
calls for the file. A write and a truncation write the file's dirty
pages first, under the rwlock they hold, because both may drop pages.

Writeback holds the file's rwlock for update and the journal mutex. It
takes each dirty page busy, removes all its translations, copies it,
zeroes the copy past the end of file, and writes the copy:

- over a written block, in place and unjournalled, as an overwrite by
  `VOP_WRITE` is;
- over a hole, into a new block that one transaction maps, as a write
  into a hole does (the allocation, the mapping, a B+tree leaf if the
  fork needs one, and the times);
- inside an unwritten extent, into its block, which one transaction
  then marks written.

Then a flush, and one commit of the modification and change times.
The size never changes, since a mapping cannot reach past the end of
file. A page that a mapping keeps (its address space is soft-locked
for a read or write in progress) is written and stays dirty, to be
written again later. A truncation still refuses with `ETXTBSY` while
the file is mapped.

In `make test-xfs`, `maptest -w` maps a six-page file on the 512-byte
writer copy whose first block is written and the rest holes, writes a
line at the start of every page through the mapping, calls `fsync`
and compares the file through `read()`; it then writes the first and
last pages again through the same mapping and unmaps without `fsync`.
After the unmount the read-only mount shows the second lines. The same
runs on `/data/prealloc` on the 4 KiB copy, which has written,
unwritten and converted blocks. `xfs_repair -n` accepts both images.

### Stage 3 writer: new inode chunks

When no group has a free inode in an existing chunk, a create first
gives the volume a new chunk of 64 inodes, in a transaction of its own,
and then takes the chunk's lowest inode as before. A crash between the
two leaves a chunk of free inodes, which a stock volume allows.

The chunk's blocks (four for 256-byte inodes) start at a multiple of the
superblock's inode alignment, `inoalignmt`, and the chunk's first inode
is the first inode of its first block. The directory's own group is
tried first, at or after the directory's inode; then each other group,
at or after its AGI's newest chunk. In a group the allocation takes the
aligned run at that place when it is free, else the first aligned run
in the free extents taken shortest first from the by-count tree. Only
groups whose inode numbers stay below 2^32 are used. When the inodes
would pass the volume's share for inodes (`imax_pct`), or no group has
room, the create fails with `ENOSPC`.

The transaction allocates the blocks from free space as any allocation
does, inserts the chunk's record in the leaf of the group's inode
B+tree where it belongs (64 free, every free bit set), lowers the keys
above it when it goes before every other record, and raises the AGI's
count and free count by 64 and the superblock's likewise. The AGI's
newest-chunk field names it. Each inode of the chunk is written free:
the inode magic, version 2, a generation from the clock, a null
unlinked pointer and zeros elsewhere, as stock chunks have them. The
chunk's blocks are logged whole as inode buffers (`XFS_BLFT_DINO`),
since the blocks held something else before; replay checks the magic
and version at the start of every inode. Their homes are written after
the checkpoint with the free-space and inode B+tree changes.

A full inode B+tree block splits. Its new sibling and any new root
come from the same allocation group's free-space trees. The checkpoint
includes those blocks, changed sibling pointers, parent keys and the
AGI's root and level when they change. It can allocate the first chunk
of an empty root leaf as well. A chunk transaction that exceeds the log
record size returns `EOPNOTSUPP`, including on a 32 KiB record with
inodes larger than 256 bytes. Entirely free chunks stay allocated.

The power-cut test also fills the root leaf so the next chunk must
split it. It checks both children, their sibling pointers, the new
root's keys and that all six blocks were removed from free space. A
fragmented fixture with no aligned four-block run fails a create with
`ENOSPC` without publishing a transaction.

A kernel self-test takes the create test's image, marks every inode in
use and creates three files, in both sector sizes, with a crash at
every write. The first create allocates the chunk at block 200 (inode
3200), the first aligned run of four free blocks. After recovery the
image shows either no chunk, or the chunk with the first k of the files:
its record has exactly those inodes taken, the AGI and superblock count
it, its blocks are no longer free, the taken inodes are the files the
directory names, and the rest are free inodes with null unlinked
pointers. In `make test-xfs` the console test creates 100 files in a
new directory on the 512-byte writer copy and 91 files in seven
short-form directories on the 4 KiB copy, more than either has free, and
reads them back after a remount; `xfs_repair -n` accepts both images
and the superblocks count one more chunk.


### Stage 3 writer for symbolic links

`VOP_SYMLINK` shares the inode and name creation transaction used for
regular files and directories. The V4 inode holds a short target in its
literal area. A longer target uses one filesystem block. The writer
flushes the raw target before publishing the inode extent, allocation
and directory entry together. A crash before publication leaves the
block free; replay of a published name sees the complete target.
Hard links, rename and unlink use the same namespace paths as regular
files. The last unlink leaves the complete symlink on its unlinked list
until the transaction that frees its inode and remote block together.
Last unlink of a stock remote target in another allocation group returns
`EOPNOTSUPP`.

### Stage 3 writer for node directories

A LEAF1 with no room moves its best-free table to a free-index block and
becomes LEAFN. When that leaf fills, the writer splits it into two sibling
leaves and puts a level-one node at the original index address. Later
splits update the adjacent sibling and the root's upper hash bounds in the
same checkpoint. Shape changes are separate transactions so the name
operation can commit atomically after space is available. Directory data,
index and free-index mappings use the extent writer, including its
single-level B+tree extent maps.

Name operations use the root's bounds and continue across neighboring
leaves on hash collisions. Removal leaves a stale index entry available
for compaction on subsequent insertions. Empty data blocks and index
leaves stay allocated until directory removal. Empty directories can
release their metadata blocks and extent-map leaves with cancel items in
one checkpoint, within the existing single-group reclamation limit.

The writer supports 4 KiB directory blocks, one free-index block and one
level of directory index nodes. Growing past those bounds returns
`EOPNOTSUPP`. Stock directory formats outside those bounds remain
readable.
[XFS directory format](https://kernel.googlesource.com/pub/scm/fs/xfs/xfs-documentation/+/master/design/XFS_Filesystem_Structure/directories.asciidoc#Node_Directories)


### Stage 3 stock-kernel exchange

`make test-xfs-interop MKFS_XFS=/usr/sbin/mkfs.xfs` runs the standard XFS
suite and then uses disposable copies of the 512-byte and 4 KiB sector
writer images. It needs an installed Linux kernel with
`CONFIG_XFS_SUPPORT_V4=y`, matching installed modules, BusyBox and cpio.
The defaults are the running kernel release and `/boot/vmlinuz-$(uname -r)`.
Set `XFS_LINUX_RELEASE`, `XFS_LINUX_KERNEL` or `XFS_LINUX_BUSYBOX` to use
different installed versions. Output and images are in the XFS test
directory's `interop` subdirectory.

1. Linux mounts the Belka writer images, checks data Belka wrote and
   adds a file to each image before clean unmount. Belka then mounts those
   images for writing and checks the new files.
2. A QEMU write fault leaves Belka's committed inode mode changes in
   the journal while the home inodes retain their old modes. Linux
   mounts and replays the changes.
3. Linux changes the same mode on separate copies, fsyncs the inodes,
   and resets without unmounting. Belka replays the pending changes.

The same exchange creates a remote symlink on each side. Its committed
journal covers the new directory entry, inode and allocation of its
target block. The host checks that each journal is dirty and the
name absent before replay. Either kernel can then read the target and
unmount cleanly, with one allocated target block on disk. The suite
checks `xfs_repair -n` on all replayed images. These checks passed with
Linux `7.0.2-6-pve`.

The test also starts with 255 full inode chunks in the root leaf
of an allocation group. A cut leaves Belka's committed chunk and root
split in the log. Linux replays it, and the host checks the two-level
tree, 64 additional free inodes and a clean repair check. A separate
cut during Belka's recovery leaves an extent-free completion in each
journal. Linux finishes both recoveries and both images pass
`xfs_repair -n`.

The live-commit power-cut self-test also exercises the signed 32-bit
timestamp endpoints on both sector sizes. Explicit times one second
past either endpoint fail with `EOVERFLOW` before any disk write,
including when the same request asks to truncate the file.


### Stage 3 ordinary write profile

An ordinary read-write V4 mount supports 4 KiB filesystem and directory
blocks, 256-byte aligned inodes, a volume entirely addressable by
32-bit inode numbers, and 512-byte or 4 KiB sectors that match the
device. The Linux little-endian internal V2 journal needs records of
at least 32 KiB and working cache flushes. The clock must fit the V4
timestamp range. Read-only mounting and explicit recovery retain the
reader's larger geometry. `-o writer` still opts into experimental
writes outside the ordinary profile.

The implementation limits for individual data and directory forks
still apply. New inode creation in a directory with a default ACL
returns `EOPNOTSUPP` because Belka cannot yet inherit that ACL. Reading
the directory and operations that add a name for an existing inode
do not require ACL inheritance.

The console suite exercises a plain read-write mount on the 512-byte
writer fixture and refusal of a plain read-write mount on the 4 KiB
sector fixture with 16 KiB directory blocks. The stock inode-tree
split fixtures use 4 KiB directory blocks on both sector sizes. After
Linux replays the split, Belka mounts both normally for writing,
creates a file and unmounts. The host checks those files and both
filesystems again.


### Stage 4 native read path

The revision 1 superblock magic is `BLKX` (big-endian `0x424c4b58`).
It replaces `XFSB` at offset 0 in every allocation group. The version
and feature words retain the V4 layout and the version nibble remains
4. With a native primary, the reader checks every secondary for the
same magic, UUID and geometry before using the journal or inode data.
The stock V4 reader retains its existing geometry and timestamp codec.

A native V2 journal uses `BLT1` (big-endian `0x424c5431`) in the format
word at offset 300 of every record header. Native records use the
checksum computed with 328 bytes of the primary header. The initial
clean record begins at log block 0 in cycle 1. It has an eight-byte
little-endian unmount item and the normal V2 operation header. Stock
V4 superblocks and native journal tags cannot be combined, and a native
superblock cannot use a stock journal record.

The initial reader mounted clean native volumes read-only and read all
three packed timestamps. The [native writer](#stage-4-native-writes-and-recovery)
now supplies the corresponding journal codec. The standalone stock
journal checker rejects native journal records.

The kernel tests cover the epoch, pre-1970 times, the V4 boundary, the
first second past that boundary, the full unsigned endpoint and
one-nanosecond overflow. Both 512-byte and 4 KiB sector fixtures exercise
the native inode reader, missing or mismatched format identity, and
rejection of a damaged log checksum. In separate disposable
`native-512` and `native-4096` fixtures, stock `xfs_repair -n` accepted
the fresh V4 scaffolds. After writing native identifiers and inode
timestamps it rejected both images, including copies with the primary
magic erased. It found no stock secondary superblock.

Belka mounted both disposable images in QEMU and returned mtime
`2147483648` through `stat`. The read-only mounts and rejected write
and recovery requests left both image hashes unchanged.

### Stage 4 native writes and recovery

Native volumes use the Stage 3 writer's geometry and operation limits.
On disk, the V2 inode core stores each timestamp as one big-endian
64-bit value. In a `BLT1` inode log item, each timestamp uses one
little-endian 64-bit value in the same slot. This preserves all
nanosecond bits across journal replay. The stock inode core and log
item retain their separate 32-bit seconds and nanoseconds fields.
Belka checks timestamps against the selected codec before committing
changes.

Live checkpoints, recovery checkpoints and clean markers use the
volume's journal format. Recovery validates each active record against
that format and retains the native magic when validating the replayed
superblock. Use `mount -F xfs -o recover` to replay a dirty native journal
and mount read-write, or `-o ro,recover` to replay and then mount read-only.

Kernel self-tests cut power at every I/O step of an inode update and
clean unmount on both sector sizes. They exercise a timestamp beyond
2038, the last representable nanosecond and rejection of an overflow
before any truncation or metadata write.

On disposable 512-byte and 4 KiB sector images in QEMU, a writable
mount created a directory and file, appended to the file, renamed it,
created links and removed the hard link. A read-only remount verified
the resulting names, file contents through the symlink and the file's
2040 modification time.

### Stage 4 native image tools

Build the host tools with `make xfs-native-tools`.

```sh
build/tools/mkfs-blkx -s 4096 -m 256 native.img
build/tools/xfs-logcheck --native native.img
```

`mkfs-blkx` creates a new sparse regular file with four allocation
groups, 4 KiB filesystem blocks, 256-byte V2 inodes and an 8 MiB
internal journal. The default is 256 MiB with 512-byte sectors.
`-m` accepts multiples of 4 MiB between 64 MiB and 1 TiB.
Expose the same sector size to Belka when attaching the file.
The formatter creates all metadata directly and publishes the
completed image through an exclusive link to the requested path.

Run the checker with the image offline. It opens the image read-only
and validates native superblocks, the active journal, both free-space
indexes, the AG freelists, the inode allocation trees and chunks,
the root inode, and eager counters. A recognized dirty journal returns
status 2 and defers the allocation checks until Belka replays it.
Invalid or unsupported metadata returns status 1.

On clean images, the checker walks each allocated inode's data and
attribute forks, including unwritten extents and extent B+tree blocks.
It compares the walk with the inode's block count and accounts for each
filesystem block against the free-space indexes, allocation metadata,
journal and inode forks. It reports duplicate or missing ownership.

The directory check covers short-form, block, leaf and node
directories. It verifies live entries against the lookup indexes,
validates inode references and link counts, and checks that every
directory has one parent chain to the root. Checks are read-only.
Offline repair and full validation of attribute contents are outside
this checker.

`make test-xfs-native` covers both sector sizes, protection of existing
files, rejection of damaged metadata, ownership conflicts, broken
directory indexes, disconnected ancestry cycles and classification of
a dirty native journal.

### Stage 4 migration by copying files

Create a fresh destination volume. In Belka, mount the source read-only
and the destination read-write. As root, copy the contents of the source
mount using the installed `pax`:

```sh
(cd /mnt/source && pax -rw -pe . /mnt/destination)
```

The copy preserves regular file contents, hard links within the
selected tree, symlink targets, logical sparse data, modes, and numeric
owners and groups. This `pax` preserves atime and mtime to whole seconds.
It creates new ctimes as it sets destination metadata. Extended
attributes and ACLs require a separate metadata-aware migration path.

When copying to stock V4, an atime or mtime outside signed 32-bit
seconds causes `pax` to report a timestamp error and exit nonzero.
The kernel rejects the timestamp update before changing the inode's
times. File creation and content copying may already have succeeded,
so treat a destination from a failed copy as incomplete. Keep the
source until the copy succeeds, the destination unmounts cleanly,
and its offline checker accepts it.

`make test-xfs-migration MKFS_XFS=/usr/sbin/mkfs.xfs` exercises
stock V4 to native and native back to stock on 512-byte and 4 KiB
sectors. It checks the copied tree, including a pre-1970 directory
mtime and a file mtime at the last stock V4 second. It also exercises
a native copy of a 2040 mtime and the failure to transfer that time
to stock V4.
