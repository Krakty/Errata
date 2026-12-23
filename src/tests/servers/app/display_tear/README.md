<!-- SPDX-License-Identifier: MIT -->
# Display tear detectors

Clients whose windows a capture of the screen can check for frames that
are only partly drawn, and the host-side checker.

| Program | What it shows | A partial frame is |
|---|---|---|
| `viewbmp <s>` | 480x360 at (300,150); two bitmaps presented in turn with SetViewBitmap() and Sync(), one flat colour a frame, a frame counter in the top 16 rows | more than one of the colours in one capture |
| `directbmp <s> [bands\|bands-fc]` | the same picture drawn by a BDirectWindow, under its lock, in bands, or in bands with FrameComplete() | the same |
| `drawbench <s> fill-window-sync` | an 800x600 view at (100,80) filled with a random colour, synced | two colours, one above the other |
| `winloop <cycles>`, `winloop -<s> x y` | a 400x300 magenta window that is shown, moved, minimized and closed, or held to be dragged | a magenta bounding box that is not 400x300 |
| StyledEdit with a long text, resized | | a black area of 3 columns by 40 rows or more (window not drawn yet) |

`drawbench` without a test name runs its five drawing benchmarks and
prints operations per second and the CPU time of the client, of
app_server and of the virtio_gpu update thread for each. `teamstat`
prints a team's CPU time, areas and memory and the system's semaphore,
port, thread and team counts on one line; `setcomp` edits app_server's
appearance settings (`setcomp "composited desktop" bool 0`, read when
app_server starts); `compcheck` prints whether the desktop is composited.

`check_frames.py <run directory>` takes screen dumps of a QEMU guest
through QMP (`qmp.sock` in the run directory) as fast as it can, or, when
the directory has a `spice.sock`, every display update from
`capture_socket.c` (build/scripts/gpu-compositor/capture.c for a plain
QEMU SPICE socket; QEMU can't dump the screen of a device with a GL
scanout), and counts whole, partial and absent frames for each phase the guest
names on its serial console (`serial.log` in the run directory):

    echo "PHASE viewbmp flat" > /dev/dprintf

It parks the pointer outside the test windows at each phase, and for the
`drag` and `resize` phases it drags the window, or its resize corner,
back and forth at 60 positions a second. Captures of a frame buffer that
the display reads directly (`-vga std`) show a frame being copied about
as often as the copy takes of the time; that is the same with and
without the compositor and is not something this can tell apart.

Build the capture client on the host with

    cc -O2 capture_socket.c -o capture-unix \
        $(pkg-config --cflags --libs spice-client-glib-2.0 gbm)

next to check_frames.py, and start QEMU with `-spice
unix=on,addr=<run directory>/spice.sock,disable-ticketing=on,gl=on,rendernode=...`.
