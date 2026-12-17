<!-- SPDX-License-Identifier: MIT -->
# HAMMER2

The disk structures come from The DragonFly Project, including work by
Matthew Dillon and Venkatesh Srinivas. The source is DragonFlyBSD commit
`bc9d911ab60fd71452f0615de0474c0b71075e8d`, under `sys/vfs/hammer2`.

* `hammer2_disk.h` retains its BSD-3-Clause notice. The port uses a 16-byte
  UUID, omits the network message definitions, and adapts packing and a
  C++ keyword without changing the layout.
* `hammer2_lz4*` and `xxhash/xxhash.*` (here in this directory) are
  Yann Collet's BSD-2-Clause implementations as distributed by DragonFly.
  The port changes includes and heap allocation for RenkuOS.

The full notices and disclaimers appear in the respective files and must
accompany binary distributions. New RenkuOS code is MIT licensed.

## Mounted writes and image exchange

A writable mount has a single flush worker. A filesystem sync, clean unmount
or idle flush writes the tree and allocation map, issues a drive barrier,
publishes the next native header and issues a second barrier. The allocator
protects the active tree, snapshots and other PFS roots, previous header
slots, open unlinked files and query cursors. A drive I/O failure during
publication leaves the mount read-only and is reported to sync callers.

New RenkuOS volumes advertise a short run of file-sync roots with the
RH2ROOT1 magic, native transaction and starting offset in the first three
reserved00A0 words of the volume header. A file sync that fits in a single
contiguous write can seal its new blocks and super-root together. Each
record begins at a 16 KiB boundary and includes an XXH64 checksum over
the record after its checksum word, filesystem UUID, next transaction,
byte count, parent block-reference digest and new super-root reference.
The worker waits for the drive barrier before releasing the callers.
After at most 64 such records of up to 256 KiB each, the next publication
uses the full native path. Discontiguous transactions also take that path.
The loader, kernel and utilities select the last intact consecutive root.
The native freemap covers the last full checkpoint. Uncheckpointed units
remain reserved until the next full publication.

**Cleanly unmount before moving a device between systems.** DragonFly
does not interpret these short records or maintain RenkuOS indexes. After
an interrupted write, mount and cleanly unmount on RenkuOS before moving
the disk to DragonFly. DragonFly-formatted volumes use full checkpoints.
A writable RenkuOS mount checks the index transaction against the volume
transaction and rebuilds stale indexes before the first query or flush.
