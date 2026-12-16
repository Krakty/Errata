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
