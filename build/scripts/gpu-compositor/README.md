<!-- SPDX-License-Identifier: MIT -->
# GPU compositor test packages

The kernel and app_server changes live in this tree. The patches here
supply the matching EGL, GL and RADV components for the x86_64 test image.
They are local changes against the RenkuOS ports. No port source is
fetched by Jam.

Use the Mesa tree at `73977123969bb1e62d56873ed8e1c66cc4f1d0a9` from
`mesa/amdgpu-nctx` (Mesa 26.3.1-12, RenkuOSPorts `5994b5013`). For
libglvnd use 1.7.0-5 after the Haiku port patches. The SHA-256 of its
unmodified `src/HGL/GLView.cpp` must be
`b0b54f2716c020c26953e70c1519ab76d0acd504abeb8fc85c60ff89cbb79a0b`.
Both diffs have zero context and require exactly those bases. With
`patches` set to the absolute path to this directory, apply each in the
corresponding source directory.

```sh
git -C "$mesa" apply --unidiff-zero "$patches/mesa-73977123969b.patch"
git -C "$glvnd" apply --unidiff-zero "$patches/libglvnd-1.7.0-5.patch"
```

Build libglvnd as in the port. Use the port dependencies in an x86_64
guest for Mesa. The test configuration used these options.

```sh
meson setup build -Degl=enabled -Dglvnd=enabled -Dglx=disabled \
    -Dplatforms=haiku -Dgallium-rusticl=false \
    -Dgallium-drivers=softpipe,radeonsi,virgl -Damdgpu-haiku=true \
    -Damdgpu-virtio=true -Damd-use-llvm=false -Dvirgl-haiku=true \
    -Dvulkan-drivers=amd -Dllvm=disabled -Dvulkan-icd-dir="$out/icd" \
    --buildtype=release -Doptimization=1 --prefix="$out" \
    --libdir=lib --includedir=include/os/opengl
ninja -C build
```

Use an absolute staging prefix for `out`. The packages replace
`lib/libGL.so.1.0.0`, `add-ons/opengl/egl_vendor.d/libEGL_mesa.so.0.0.0`
and `add-ons/vulkan/icd.d/libvulkan_radeon.so` in libglvnd, mesa_eglvnd
and mesa_radv respectively. Install the matching system and graphics
packages together on a test image. The 2D configuration uses the original
graphics libraries.

Check the renderer and GPU scanout messages in syslog. Run
`CompositorWindowTest` on all devices and `RenderShareTest` on the 3D
devices. Exercise GLTeapot and check the direct swap counts. For RADV
use the installed Radeon ICD with the windowed Renku surface test.
The EGL scanout entry points and the render node grants are private to
these builds. The client bitmap path remains available without a GPU.

## Capture on a Linux SPICE host

Use a single 1280×800 output and a local test domain with SPICE graphics.
Select the render node used by QEMU for the accelerated test. For example,

```sh
cc -O2 -Wall capture.c -o capture $(pkg-config --cflags --libs spice-client-glib-2.0 gbm libvirt)
COMPOSITOR_RENDER_NODE=/dev/dri/renderD129 ./capture renkuos-comp-virgl test.raw 13200
```

Each record holds a host monotonic timestamp in microseconds (native
int64) followed by 800 rows of 1280 native 32-bit pixels. Preserve the
scanout's row order and pixel format when comparing frames. The client
records each SPICE invalidation or GL draw. It reports mapping counts on
stderr and fails on an empty capture, a missed GL map or a write error.

## Host display and pacing

Use the RenkuOS QEMU 11.1.4-1.4 series through 96fce388c3. Patches
0005 through 0007 keep one virtio flush together in SPICE, account
for the horizontal offset of a blob scanout once, and keep the current
D-Bus scanout active when the old page is released.

The measured KVM domains use `ioeventfd=on` on virtio-vga or
virtio-vga-gl. This routes queue notifications through KVM's eventfd
mechanism. For a libvirt domain with an existing QEMU frontend override
on the video device, add this property to that frontend.

```xml
<qemu:property name='ioeventfd' type='bool' value='true'/>
```

For multi-output testing, set `max_outputs` to 2 or 3 and request
1024×768 on each output with QEMU D-Bus SetUIInfo. Check for a combined
2048×768 or 3072×768 desktop. Disable the middle head on the three-head
device, enable it again, resize, and drag a window through each boundary.
Check both the source and destination at each crossing. The scanouts
share the completed frame and presentation clock.
