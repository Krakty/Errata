<!-- SPDX-License-Identifier: MIT -->
# GPU compositor test packages

The kernel and app_server changes live in this tree. The matching EGL,
GL and RADV components come from the ports tree: `sys-libs/libglvnd`
1.7.0-6 and `sys-libs/mesa` 26.3.1-16 or later carry them as recipe
patches (`mesa-26.3.1-compositor.patchset` and the third patch of
`libglvnd-1.7.0.patchset`), and haikuporter builds the packages. The
loose patches that used to be here are those recipe patches; the recipe
also has a later fix (vertices held by the frontend were missing from a
direct swap). No port source is fetched by Jam.

Install `mesa`, `mesa_eglvnd`, `mesa_lavapipe`, `mesa_radv`,
`mesa_venus`, `libglvnd`, `llvm21_libs`, `gcc_syslibs` 15 and
`vulkan_loader` in place of the image's Mesa 22 packages. The recipe
builds llvmpipe, radeonsi and virgl, with these options on x86_64.

```sh
meson build -Degl=enabled -Dglvnd=enabled -Dglx=disabled \
    -Dplatforms=haiku -Dgallium-rusticl=false \
    -Dgallium-drivers=llvmpipe,radeonsi,virgl -Damdgpu-haiku=true \
    -Damdgpu-virtio=true -Damd-use-llvm=false -Dvirgl-haiku=true \
    -Dvulkan-drivers=swrast,amd,virtio
```

The packages replace `lib/libGL.so.1.0.0`,
`add-ons/opengl/egl_vendor.d/libEGL_mesa.so.0.0.0` and
`add-ons/vulkan/icd.d/libvulkan_radeon.so` in libglvnd, mesa_eglvnd
and mesa_radv respectively. Install the matching system and graphics
packages together on a test image. Without a render node (virtio-gpu 2D,
VESA, framebuffer) app_server composes on the CPU with either Mesa.

Check the renderer and GPU scanout messages in syslog. Run
`CompositorWindowTest` on all devices and `RenderShareTest` on the 3D
devices. Exercise GLTeapot and check the direct swap counts. For RADV
use the installed Radeon ICD with the windowed Renku surface test.
The EGL scanout entry points and the render node grants are private
interfaces between these packages and this tree. The client bitmap path
remains available without a GPU.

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
