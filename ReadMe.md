<!-- SPDX-License-Identifier: MIT -->
# Errata
*Corrections to a running system.*

Errata is a development fork of [RenkuOS](https://github.com/RenkuOS/Source), descended from Haiku and BeOS. We investigate failures in the kernel, filesystems, drivers and desktop, then keep the smallest useful reproducer alongside the change.

[Bug and fix registry](https://github.com/Krakty/ErrataRegistry) · [Development reports](https://github.com/Krakty/ErrataRegistry/tree/main/reports) · [Errata Ports](https://github.com/Krakty/ErrataPorts) · [Build instructions](ReadMe.Compiling.md)

## Start with a failure

| Symptom | Diagnosis and change | Reproduce it |
|---|---|---|
| A filesystem repair frees blocks belonging to its own log | [Track allocations during the BFS bitmap walk](https://github.com/Krakty/Errata/commit/1141828e68) | [Concurrent repair test](src/tests/add-ons/kernel/file_systems/bfs/bfs_checkfs_concurrent_test.c) on a disposable device. **The test erases it.** |
| A package download discovers the disk is full by filling it | [Check the destination before writing](https://github.com/Krakty/Errata/commit/770ed61b0f) | [Request a 200 MiB file on a 64 MiB volume](src/tests/kits/package/download_free_space_test.cpp), then try a small file. |
| A dual-stack host waits on unusable IPv6 | [Order addresses using the available source addresses](https://github.com/Krakty/Errata/commit/a453044ff5) | [Change the guest’s IPv6 configuration](src/tests/system/network/getaddrinfo_rfc6724_order_test.c) and repeat with both hosts-file orders. |

The [first report](https://github.com/Krakty/ErrataRegistry/blob/main/reports/2026-12-17.md) gives the controls, measured results and limitations. A successful build tells us the compiler has no further objections. The regression test gets the next word.

## Branches and provenance

You are reading the development branch, `renkuos/integration`. [main](https://github.com/Krakty/Errata/tree/main) tracks upstream. Topic branches preserve the individual changes and their test history. This tree is a development snapshot. Upstream nightly images have their own build history.

See [licensing](License.md) and the notices in individual files. Imported code retains its original terms and attribution. The [original RenkuOS introduction](https://github.com/Krakty/Errata/blob/main/ReadMe.md) is available on the mirror.
