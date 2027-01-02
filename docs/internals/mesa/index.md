# Mesa and Gallium

Poulsback's OpenGL support is a Mesa overlay: a set of files added to a locked Mesa tree. It
builds GLX/EGL/GBM/DRIL frontends, Gallium context/resource callbacks and a DRM
[winsys](../../reference/glossary.md#winsys). The published DRM screen renders through the kernel's
[execution engine](../kernel/engine.md#p3-engine), in Xorg with the [poulsback DDX](../xorg.md) or
under a Wayland compositor.

This page follows a frame from the application to the display, then covers the locked sources,
how Mesa opens and owns the device, how window-system images are stored, what the screen admits,
and every place where work runs on the CPU instead of the GPU ([CPU routes](#cpu-routes)).

## Frame path

A GL frame passes through Mesa's state tracker to the GPU backends, is written into buffer objects
and submitted, and is shown by Present.

```mermaid
flowchart LR
    App[OpenGL application] --> GLX[Mesa GLX / DRI3]
    GLX --> ST[Mesa state tracker]
    ST --> GPU[GPU vertex backend]
    GPU --> Writer[frame writer: BOs and SUBMIT]
    Writer --> SGX[SGX535 TA / raster / fragments / depth]
    SGX --> Present[Xorg Present: flip or 2D copy]
    Present --> KMS[KMS scanout]
```

- Vertex shaders execute on the USSE.
- A vertex program the backend refuses is refused at create or at the draw. Every draw that uses it
  is skipped, named and counted (`skipped_draws`); no draw reaches a CPU vertex route (see
  [CPU routes](#cpu-routes)). A linked GLSL program past one of the
  [limits checked at the link](../compiler/vertex.md#refusals-at-creation) fails its link instead.
- MTE performs viewport, clipping and culling.
- Fragment/raster/depth work executes on the GPU. The fragment backend supplies per-draw
  [ISP](../../reference/glossary.md#other-terms) state and linked output epilogues.

Other pages own the contracts this path relies on:

- The [kernel lifetime invariant](../kernel/memory.md#memory-locking-and-lifetime) governs shared
  resources.
- [Compiler](../compiler/index.md#operations-and-numerical-scope) owns shader semantics.
- [Native 3D](../../hardware/3d.md#emitted-words-and-launch-contracts) owns packet/state construction.

[Result scopes](../../architecture/index.md#result-scopes) distinguish these implementation
contracts from API qualification.

## Locked sources and selected programs

The driver builds against pinned upstream sources. `src/gallium/graphics.lock.json` pins the
Mesa archive and the Xorg server version the DDX builds against.
[Building](../../development/building.md#mesa) owns versions and recipes.

Mesa is patched. `src/gallium/mesa/patches/` holds every change to the Mesa source, applied in the
order of its `series` file; each patch says what it changes in its `Description` line, and
`Forwarded: no` marks a driver-agnostic fix that is a candidate for upstream Mesa.
[Building](../../development/building.md#mesa) lists the patches.

`poulsback-driver.patch` registers the ordinary DRM descriptor, pipe loader, Gallium target and DRIL
entrypoints. The driver stays out of Mesa's `with_gallium_drm` list, which would build the KMSRO
winsys and install the DRI names of unrelated display drivers.

The loader's PCI map selects `poulsback` for every device the `poulsback` kernel driver is bound to;
a device without a map entry would log a warning at every screen creation.
The screen then asks the kernel for the [core](../../reference/uapi.md#gpu_info) and is refused on any
but an SGX535 or an SGX545 with an engine (`poulsback_drm_identify`).

## Real glamor startup requirements

Glamor is the X server's GL-based 2D renderer. The supported Xorg and XLibre DDX does not use it:
it uses EXA and the server's framebuffer implementation.
See [Xorg and XLibre internals](../xorg.md).

## Standard Mesa integration and fd ownership

This section covers how the screen is created, which DRM file each object uses, and the lifetime
rules between screens, contexts and resources.

### Screen creation

The published `poulsback_drm_screen_create` accepts an identified poulsback DRM FD and creates the
resource domain, fence callbacks and ordinary pipe screen. Contexts require the engine ABI and
native fences. A context that cannot be made leaves a `poulsback: context: create with flags`
line with its own error and the screen's first resource error.

What the screen runs and exposes is under [admission](#screen-admission).

### File descriptors and handle namespaces

- The loader FD is borrowed.
- The image client reopens its `/proc` FD path into an independent DRM file and checks exact
  device/driver identity. A duplicate would share the caller's GEM handle namespace, so it is taken
  only for a render node whose path the process may not open (`EACCES`).
- Resources and rendering share the private namespace.
- A newly created flippable scanout image on a primary node owns a separate, newly allocated handle
  in the loader's namespace and imports the same BO into its private rendering namespace. Any other
  write-combined image, an import of one and an imported video plane get a handle there when one is
  asked for; a write-back image gets none
  ([KMS handles](resources.md#colour-resources-and-export)).

### Lifetimes

Screen and context lifetimes must outlive their resources, transfers and retained cleanup owners.
A failed final domain destroy keeps its owner rather than freeing live state.

### Program cache

The screen's `get_disk_shader_cache` hands Mesa a cache for linked GLSL programs (`disk_cache`,
`poulsback_screen.c`). The driver itself stores nothing in it.

What a program found there skips and what it does not:

| Work | Cached |
| --- | --- |
| GLSL parsing, compiling and linking, and the NIR passes st/mesa runs at link | yes |
| `create_vs_state` and `create_fs_state`, for the program's first variant | no |
| st/mesa's further variants for a state (user clip planes, two-sided colour), made at a draw | no |
| Fixed-function and ARB assembly programs, and the shaders Mesa builds for its own blits | no |
| Fragment bodies, epilogues and vertex links, made at a draw | no |

In a context that shares its objects with no other, a hit moves no work from the link to a draw:
st/mesa still makes the first variant at link. In a share group the first draw in each context makes
it, for a program from the cache as for one from a program binary
([`late-cached-program.patch`](../../development/building.md#mesa)).

The key of every entry holds:

- the build id of the library the driver is in, so no build reads another's programs. A library
  without a build id has no cache. Mesa's own helper would use the file's time instead, which two
  builds can share;
- the chip's name and device ID, and from Mesa the pointer size, so 32-bit and 64-bit libraries
  share a directory;
- `NIR_SKIP`, which drops compiler passes in a build with assertions;
- Mesa's own inputs: the sources, the API and GLSL versions, attribute bindings, driconf options and
  `MESA_EXTENSION_OVERRIDE`.

A new option that changes what `create_vs_state` receives has to join the key. `POULSBACK_TRACE` and
`POULSBACK_METRICS` change no program.

Only a program that linked is stored, so one the link check refuses
([fragment programs](../compiler/fragment.md)) is refused again on every run. That check does not
run for a program from the cache, which passed it when it was stored; if memory runs out while its
GPU program is made, its draws are skipped instead of the link failing.

Mesa opens the cache with the screen: an index file of 2 MiB is made and mapped, and a background
thread, up to four while programs wait, writes each new program to its own file (one or two
kilobytes for an ordinary one). A directory that cannot be written and a setuid process each end in
an ordinary compile. So does a damaged program file, which is then replaced
([`disk-cache-damaged-entry.patch`](../../development/building.md#mesa)).

Mesa's record that a source compiled needs
[`glsl-cache-compile-key.patch`](../../development/building.md#mesa) to tell stages and APIs apart.

What an application can see of the cache, besides the time:

- A program from the cache has an empty info log, without the warnings of its first link.
- `glCompileShader` reports success for a source that compiled before, and the compile runs only if
  the link needs it. If that link is made in another context of the share group whose API refuses
  the source, it fails; without the cache such a link succeeds.
- Mesa reports one program binary format. `glProgramBinary` checks a binary against the library's
  build id, the chip, `NIR_SKIP` and the pointer size, not against the API or the options it was
  linked under.
- EGL advertises `EGL_ANDROID_blob_cache`. An application that sets its two functions there replaces
  the files: Mesa then reads and writes that display's programs only through them, also under
  `MESA_SHADER_CACHE_DISABLE`. It calls them from its background threads too. Such an entry has no
  checksum, so the application has to return what it was given.

Loader symbols, source restoration and isolated packaging are covered by
[Building](../../development/building.md#mesa) and [Tests](../../development/tests.md#graphics-apis).

## Owned image client

The image client creates and imports the images that windows, GBM and compositors share with the
GPU. This section covers which layouts it accepts, when an image is placed in write-combined (WC)
or scanout memory instead of write-back (WB) memory, how CPU reads of WC images are staged, and
how video planes and one- and two-channel formats are handled.

### Accepted layouts

`poulsback_image.c` validates:

- LINEAR XRGB8888/ARGB8888;
- zero offset;
- pitch divisible by 128 (an import up to 2048 a side with wider rows than its width needs
  [is no render target](resources.md#plain-2d-images));
- a page-rounded extent.

Images use the 2D BO class; imports accept 2D or GENERAL BOs. Self-imports share one reference
object and close one GEM handle. Unsupported metadata/exporters refuse.

### Scanout placement

An XRGB8888 or ARGB8888 window-system image can use a WC SCANOUT BO when its size and pitch match
the display and it is bound for scanout or shared. Display matching ignores the alpha byte. The DDX
has its own separate [pixmap flip rules](../xorg.md#present-and-display-release).

A Wayland compositor may put an eligible fullscreen window on the primary plane. Direct scanout
needs a framebuffer backed by a SCANOUT BO even when dma-buf feedback did not request it. The
compositor can instead compose into its own display buffer.

#### GBM buffers

GBM marks every buffer it creates through Gallium shared. (Its dumb buffers, for GBM_BO_USE_WRITE
or without dma-buf export, are not Gallium images.) So every mode-sized XRGB8888/ARGB8888 GBM
buffer (Xwayland pixmaps, a compositor's offscreen or screencopy buffers) is a WC SCANOUT BO too:

- It is read slowly by the CPU.
- It is charged to the display reserve on the master's node.
- One whose SCANOUT creation is refused, and that was not bound for scanout, stays WB with a
  `poulsback: SCANOUT image ... refused` line. A refusal for room (`ENOSPC`: the display reserve or
  the BO budget) has no such fallback: the creation is tried once more, waiting for the GPU's jobs,
  and then fails.

#### Wayland EGL back buffers

A Wayland EGL window's back buffer is a WC BO without SCANOUT at any other size, and so is an
X11 window's DRI3 back buffer under Xwayland. The [Mesa patch](../../development/building.md#mesa)
marks the images of Wayland EGL windows, and the DRI3 back buffers of windows on a server with the
`XWAYLAND` extension (Xwayland 23.1 and later), with `__DRI_IMAGE_USE_POULSBACK_WL_WINDOW` and
passes the mark to their creation as `PIPE_BIND_CUSTOM`.

A shared XRGB8888/ARGB8888 image with that mark, bound for scanout (a compositor's scanout
tranche, or DRI3, which binds every back buffer) or not, takes write-combined pages the GPU does
not snoop: the GPU draws it, its compositor samples it or shows it on a plane, and the CPU reads
it rarely; a large read is staged (below).

X11 DRI3 back buffers on Xorg or XLibre carry no mark and stay write-back (clients read them
back). So do a window's fake front (never shown by the compositor), a pixmap's or pbuffer's
image, and a window's back buffers under an older Xwayland.

- At the mode's layout it is a WC SCANOUT BO as above.
- A refused SCANOUT creation retries it as a WC BO (the line ends `write-combined`), except for an
  image bound for scanout at the mode's layout, which needs a SCANOUT BO, and for a refusal for
  room (`ENOSPC`): there the creation fails.
- A WC creation has no write-back fallback.

Other windows and GBM buffers retain WB storage.

#### Primaries made before the first modeset

On the current DRM master's file, an XRGB8888/ARGB8888 image bound for scanout is also a WC
SCANOUT BO, under the same rules as the mode's layout, when its size is a mode that a connected
connector lists from its last probe (Mesa starts no probe) but no CRTC shows yet.

This covers Weston's DRM backend, which makes its output's primaries before its first modeset,
while the console's mode is lit.

Other sizes on that file (glamor's and kmscube's pixmaps) keep the mode rule and stay out of the
display reserve, except the cursor plane's.

#### Pointer images on the master's file

KWin 5 draws its pointer into images it makes on the master's file, and shows them on the cursor
plane. There an XRGB8888/ARGB8888 image bound for scanout at the cursor plane's size
(`DRM_CAP_CURSOR_WIDTH`/`HEIGHT`) is a WC SCANOUT BO while fewer than eight such images exist
(`POULSBACK_WS_CURSORS`) on the screen. Eight are enough for two outputs with four buffers each.

Glamor binds the pixmaps it makes exportable for scanout, so those of that size take these places
too. The limit keeps them from filling the display reserve. An image above it, or one whose SCANOUT
creation is refused for any reason (`ENOSPC` too), is WB without a line on stderr: a framebuffer
cannot be made of it, and KWin then draws the pointer into the picture. A place is free again when
the screen closes its image; a framebuffer or an import elsewhere can keep the buffer for longer.

#### A card file that is no master

KWin from 6.0 allocates its buffers on a second open of the card node, which is neither the DRM
master nor a lease, and hands them to the master's file as dma-bufs. There an XRGB8888/ARGB8888
image bound for scanout is a WC SCANOUT BO, under the rules of the mode's layout, when its size
is:

- a mode that a connected connector lists, as on the master's file;
- the cursor plane's (`DRM_CAP_CURSOR_WIDTH`/`HEIGHT`).

`EACCES` from `DRM_IOCTL_MODE_GET_LEASE` marks such a file: the DRM core gives it to a primary-node
file for this master-only ioctl exactly when the file is not the current master or its lease
(`drm_ioctl_permit`), and the ioctl's handler has no `EACCES` of its own. A compositor's own file
that lost the display to another VT gets it too, where the same sizes are as harmless; so does a
render node, which is never asked.

Such a BO is an ordinary charge: only the master's own file reaches the
[display reserve](../kernel/memory.md#backing-budget). Any other size keeps the mode rule.

#### Empty DRM leases

On an empty DRM lease (wlroots' allocator file, whose SCANOUT BOs are 2D charges, not the display
reserve) an XRGB8888/ARGB8888 image bound for scanout is a WC SCANOUT BO at any size. As a result:

- An output's primaries made while no CRTC is lit (output power on) or for a new mode can be added
  as framebuffers.
- So can its hardware cursor images, which the kernel copies into the cursor's memory
  ([display](../kernel/display.md)).

When its SCANOUT creation is refused, a primary for a mode that is not lit stays WB with that line.
A primary at the lit mode's layout and an image of the cursor plane's size
(`DRM_CAP_CURSOR_WIDTH`/`HEIGHT`) fail, as ADDFB2 would refuse a write-back one, and so does any
image refused for room (`ENOSPC`).

### Staged reads of write-combined images

A plain read-only CPU map (`PIPE_MAP_READ` alone) of 4096 pixels or more inside an image whose BO
is write-combined reads a snapshot. This covers the SCANOUT images and window back buffers above,
or an import of a WC BO, by BO_INFO's flags; and glReadPixels, a PBO readback, `gbm_bo_map` for
reading or the CPU copy's source.

The 2D core copies the box into the context's WB stage:

- The stage is grow-only and kept for the context's life, as the DDX's staging pixmap.
- It is replaced by a new or grown one only once its copy is submitted.
- A box-sized temporary is used while a map holds the stage or when it cannot grow.
- A read of the other format replaces it.

The read waits for that job and reaps it (another job of the context still running is no failure),
so the stage's map submits no open frame. An open frame that writes or samples the image is
submitted before the copy.

| Case | Result |
| --- | --- |
| A smaller, outside or absent box; any other usage; a stopped context; a GPU [without a 2D core](../../architecture/gpu-cores.md#without-a-2d-core) | Reads the WC pages directly |
| A copy a healthy render refuses before submission (the 2D core's refusal, capacity, no WB image, an open CPU map of the image) | Reads the WC pages directly |
| A copy failed before submission for another reason (a kernel EINVAL, -EIO) or after it; a held render; a failed wait; a failed stage map | Stops the context with no direct read |

The staged read changes no placement. A smaller box reads the WC pages through st's own copy
([reading GPU memory](../kernel/memory.md#reading-gpu-memory-on-atom)).

Limit: another process's own mmap of an exported WC buffer (a Wayland window's back buffer among
them) reads WC pages.

### Video plane imports

Video planes import as byte backing with no image layout
(`poulsback_ws_image_import_storage`): an R8 (Y) or R8G8 (interleaved UV) plane at the dma-buf's
offset and stride, in a 2D or GENERAL BO (a VA surface).

Mesa lowers an 8-bit YUV dma-buf (EGL's NV12, I420, NV16, YUV444, ...) into R8 and R8G8 planes
(packed YUYV and YVYU into R8G8 and B8G8R8A8), one resource each, linked by the resource's `next`.
It samples them as an external image (`samplerExternalOES`).

A VA export's separate layers import as R8 and GR88 images of their own.

A 16-bit RGB dma-buf (RGB565, ARGB1555, ARGB4444), which EGL lists as a sampled format,
imports the same way as one plane of its own format.

RGBA16F (two planes in our layout) is neither listed nor imported: the driver refuses a dma-buf of
it, and a [Mesa patch](../../development/building.md#mesa) keeps it out of EGL's format list.

Plane layout:

- Each plane is a one-level 2D stride texture with the plane's own pitch
  (`sgx535_texture_layout_pitched`, the explicit DOUTT0 stride when it is not the implicit one, see
  [native-3d](../../hardware/3d.md)).
- Its words take the BO's address plus the plane's offset, which must be 4-byte aligned.
- The pitch must be a multiple of 4, at most 16 KiB and 8192 texels.
- GL's wraps are taken in USE, as for any stride texture (the words always clamp to the edge, which
  the explicit stride requires).

Planes are sampled only:

- CPU maps, views, rendering and FD export refuse. A refused draw is counted (`skipped_draws`); a
  refused map or export writes a line.
- The one handle a plane gives is its BO's KMS handle on a primary node, for a compositor's
  framebuffer of it ([Wayland desktop](wayland.md#wayland-desktop)).
- Since R8, R8G8 and the 16-bit RGB forms render, Mesa's dma-buf import asks for a render target
  with framebuffer-write usage; the plane takes the request and keeps the sampler bind alone.
- This holds for every import of this section, a single R8, GR88 or 16-bit RGB image too. Mesa
  judges a framebuffer by its format, so one on such an image is still complete to GL, but its
  draws and clears are skipped and named in the log, with no GL error (the surface refuses the
  plane).

The sampled BO enters the job's list as a read, so the kernel's implicit fences order the read
after the decoder's write.

LINEAR is the modifier named for R8, R8G8 and every YUV format (external only). The 16-bit RGB
formats name none, since a window of such a format would then be one with modifiers; an import of
one may still say LINEAR. Mesa offers a YUV format only when its planes' formats are claimed (UYVY
and AYUV need ABGR8888, which is not).

### R8 and R8G8 textures and targets

Sampling R8 also moves st's glBitmap texture from A8 to R8, the same one-byte read.

R8 and R8G8 are also 2D render targets (GL's RED and RG textures and renderbuffers,
ARB_texture_rg):

- A one-level texture or renderbuffer is a stride level, which the PBE packs as MONO8 and MONO16
  with the final emit's SRCSEL 1 (src/raster/poulsback_frame.h).
- MONO16 SRCSEL 1 stores the tile word's bits 7:0 then 15:8, so an R8G8 target's draws, loads,
  clears, blend colour and colour mask carry R and B exchanged (poulsback_scene_color_swap_rb;
  the draws' programs through the fragment key's
  [`swap_rb`](../compiler/fragment.md#exchanged-red-and-blue)).
- Its raster-only covering copies take the TA path.
- A mip chain stays twiddled so that it samples across levels. A level has no twiddled target
  words (the PBE packs no MONO8 or MONO16 twiddled level), so a draw into it is drawn into a
  one-level stride image of its format and size, which is then copied into the level (the colour
  copy, as for A8 levels).

    Cube and 3D R8/R8G8 textures do not exist: the screen claims R8 and R8G8 in 2D only, and st
    stores the others as BGRA8.

Imported planes stay sample-only.

### Texture hints

Texture creation accepts Mesa's texturing and unsynchronized-map hints. Neither changes the native
layout, allocation, bind restrictions or CPU/GPU ownership. Staging textures use the same checked
transfers; maps retain the existing synchronization and alias exclusions.

Mesa reads a compressed texture back (`glGetTexImage`) by a blit into a staging render target. One of
A8 or of a 16-bit form is not made without the sampler bind; Mesa then converts on the CPU, and only
`POULSBACK_TRACE` names it.

### CPU access and cleanup

A CPU access waits for the jobs that it would race. The mapping is made at the image's first access
and kept until its last reference goes.

- **An own image** was made here and never exported, imported or given to KMS, so only this
  winsys's jobs use it. Each submit numbers the own images that its job names, and the access
  compares that number with the completed jobs. An idle image needs no system call.
- **Any other image**, or an own one that a job still uses, is asked of the kernel:
  `DMA_BUF_SYNC_START` on a temporary CLOEXEC dma-buf waits on the BO's reservation. The kernel's
  dma-bufs have no CPU access hooks and the CPU's cache is snooped, so START does nothing else and
  no END follows.

A failed final GEM close retains its reference and is tried again. This is not GPU recovery. The
kernel's [BO/PRIME contract](../kernel/memory.md#buffer-object-prime-and-cpu-access) owns physical
storage, reservations and publication.

## Screen admission

This section states what the published screen runs, which formats and extensions it exposes, and how
it behaves on robustness and device loss.

### Checked applications

The published DRM screen executes accepted draws on the SGX and counts vertex program refusals.
What was checked on each board is under [Devices](../../devices/index.md). See
[Graphics API verification](../../development/tests.md#graphics-apis) for the test suite.

### OpenGL ES 1.1

EGL also offers OpenGL ES-CM 1.1 contexts through `libGLESv1_CM`. Mesa's state tracker translates
their fixed-function state into ordinary shaders for the same native backend.

### Formats and shaders

- X11 window-system colour buffers use B8G8R8A8 or B8G8R8X8.
- The draw path uses single-sampled targets and supports logical Z16, Z24X8 and Z24S8 depth
  formats.
- Texture, framebuffer and other resource bindings have their own format rules. See
  [surface and sampler ownership](resources.md#surface-and-sampler-ownership),
  and [compiler scope](../compiler/index.md#operations-and-numerical-scope).

Shaders are not shareable (`shareable_shaders` off): a context finds its CSOs in its own list, so
st/mesa creates a share group's shaders once per context.

### GL extension policy

The driver's GL extension policy uses the acceptance set, its recorded exclusions and additional
names with passing conformance evidence. The screen hides the rest through Mesa's
`mesa_extension_override`
([poulsback_extensions.c](../../../src/gallium/mesa/poulsback/poulsback_extensions.c)), ahead of
any user value. `MESA_EXTENSION_OVERRIDE` in the environment, even empty, replaces that whole
setting, so every hidden name is listed again, also the one
[hidden from ioquake3](#names-hidden-from-one-program), unless the variable takes it out itself.

Some names stay visible regardless:

- Names that Mesa enables for every driver cannot be hidden this way; they stay visible without
  evidence (class `mesa-always-on`: the driver does not patch Mesa to hide such a name).
- Names sharing an enable with an advertised one stay too. GL_OES_vertex_half_float would be one; a
  [Mesa patch](../../development/building.md#mesa) gives it an enable of its own. It works and is
  hidden all the same (`es_hidden` in the file below), because GTK 4 draws with OpenGL ES 2 where it
  is listed, and its programs start sooner with their own drawing. A user's
  `+GL_OES_vertex_half_float` lists it. The `poulsback-half-floats` fixture checks both.
- GL_ARB_shader_texture_lod is visible on the host fixtures that draw its functions (class
  `host-tested`). On the VAIO P (GMA 500), both `arb_shader_texture_lod-texgrad` and
  `arb_shader_texture_lod-texgradcube` pass, as do the eleven execution shaders tested with
  Debian's i386 package `piglit 0~git20220119-124bca3c9-1`. The separate
  `tex-miplevel-selection` cases with known limits
  are under `known_failures` in the file below.
- GL_NVX_gpu_memory_info and GL_ATI_meminfo follow the kernel's answer (class `memory-size`,
  [video memory](#video-memory)).
- GL_EXT_EGL_image_storage (with GL_EXT_EGL_image_storage_compression, which shares its enable) is
  visible as the immutable form of the GL_OES_EGL_image import. For `GL_TEXTURE_2D`,
  `glEGLImageTargetTexStorageEXT` and `glEGLImageTargetTexture2DOES` make the same state-tracker
  call (`st_bind_egl_image`), so the sampled resource, format and swizzle are the import's. Core
  Mesa adds the immutable state (one level) and the extension's errors. Imported resources are
  never fixed-rate compressed.

    mpv 0.40 and later use this name for VA-API zero-copy on desktop OpenGL.

    The `poulsback-extensions` fixture checks that the screen's override keeps the name, and
    `poulsback-private-mip` checks that an R8 and a GR88 layer import gives one resource sampled
    with the base swizzle and no allocation (class `egl-image`).

#### Names hidden from one program

ioquake3's OpenGL 2 renderer renders its world into RGBA16F textures wherever it finds
GL_ARB_texture_float. Such a framebuffer is unsupported here
([limits](../../using/limits.md)); the renderer only logs that and draws on, and the world stays
black. Without the name it takes RGBA8 textures, so the driver hides the name from that program.
GL_ATI_texture_float goes with it, as the two share an enable. Every other program keeps both,
since float textures can be read.

The program is known by its file name up to the first dot: `ioquake3`, which Debian's `openarena`
starts too, or `ioquake3_opengl2`, the build with the renderer linked in. An OpenGL 1 renderer
under the same name loses nothing by it. The names stand in
[poulsback_extensions.c](../../../src/gallium/mesa/poulsback/poulsback_extensions.c) and not in a
driconf file, because the packages that sit beside the system's Mesa install no such file. The
entry comes ahead of the user's `mesa_extension_override`, so `+GL_ARB_texture_float` for the
program in `~/.drirc` brings the name back.

#### Other names

Mesa's EGL frontend sets its platform and client extension names itself. One of them,
`EGL_ANDROID_blob_cache`, follows from the driver's [program cache](#program-cache).

[gl-extensions.json](../../../src/gallium/mesa/poulsback/gl-extensions.json) gives each GL
name a class, with a note where the class does not say why, and lists the known piglit failures of
visible names and the always-on EGL names. The `poulsback-extensions` fixture compares its GL names
with what a compatibility context lists, with the driver's override and without;
`tests/project/test_gl_extensions.py` checks the file itself.

### Robustness and device loss

A GPU loss holds the engine for the boot, or the kernel recovers it with an SGX core reset
([recovery](../../architecture/lifetime.md#sgx-recovery)). Mesa learns either from a job's or an
engine ioctl's `-EIO`: the context stops at that first error and never resubmits, and a robust
context's reset callback and status report `GL_UNKNOWN_CONTEXT_RESET` once.

A recovery fails the jobs waiting in the engine too, so every context with work there stops;
contexts idle at the loss go on.

The losses are a count per process (`poulsback_lost.c`; a failed job counts once however often its
fence is read, `poulsback_fence_lost`). A context's waits and queries count it, and so do a CPU
map's wait, which stops no context, the reap that frees finished jobs' storage and the check before
a KMS handle is given.

A context's other failed jobs count no more once a reap or that check has counted one of them, or
once the context, with a loss counted since its creation, has stopped or reported the reset: a
context created after that does not report them. The destroy of a context that has not stopped first
finishes an open frame or slice, which counts as any flush does; the release of its jobs after that
does not. A context records the count at creation and reports only a later loss, so a robust client
that recreates its context after a recovery goes on.

A loss an older context first reads after a new context was created counts for the new one too
(one report; a count per device file is not implemented). So does another failed job of an older
context whose CPU map has read the loss, when the new context is created before the older one has
reported the reset.

Robust buffer access is taken ([index copies](draw-state.md#gpu-vertex-shading)) and reported
through `robust_buffer_access_behavior`.

- A robust context's out-of-range draw is skipped before submission.
- Indexed uniform reads are masked to their copies.
- EGL and GLX offer robust contexts.
- The state tracker adds ARB/KHR_robust_buffer_access_behavior, KHR_robustness and, on ES,
  EXT_robustness.

The kernel retains every resource the GPU could still reach after an unknown outcome. The DDX can
keep an unaccelerated desktop after device loss under its documented limits.

### Video memory

The screen asks the kernel for its limit of ordinary buffers and the room left in it
([`BO_BUDGET`](../kernel/memory.md#backing-budget)). The limit is 288 MiB on a machine with 1 GiB of
RAM. All clients share it, so it is what one program can have while no other needs memory.

- `GLX_RENDERER_VIDEO_MEMORY_MESA` of GLX_MESA_query_renderer, `glxinfo -B`'s "Video memory", is the
  limit in whole MiB. On a kernel without the query it is 0, unknown.
- GL_NVX_gpu_memory_info and GL_ATI_meminfo answer in KiB: the limit as the dedicated and the total
  memory, and what is free of it at the time of the question. There is no other kind of memory, and
  nothing is evicted: those figures are 0. On a kernel without the query both names are absent.

The free figure is that of the kernel's account. Memory that the process itself
[keeps for its next buffers](resources.md#buffer-storage) counts as used there, so a program can have somewhat more
than it reads.

Wine takes the memory of its Direct3D adapter from these answers: from GLX_MESA_query_renderer, or
from GL_NVX_gpu_memory_info where it draws through EGL, which has no such query. Without an answer
Wine uses the size in its own table of cards, and a program that needs more than that refuses to
start.

Nothing else in Mesa follows the size. Upstream sizes the pool of display-list buffers by it, and
[a patch](../../development/building.md#mesa) keeps that pool as it is.

### GLX

The DRI2-based AIGLX provider supplies the server's framebuffer configs and extension data. Direct
clients render through DRI3.
[Xorg and XLibre internals](../xorg.md#client-dri3-and-server-dri2).

Poulsback also enables GLX_ARB_create_context_robustness in Mesa's client GLX override so the
advertised names reflect the contexts the client can create
([client extension override](../../../src/gallium/mesa/poulsback/poulsback_extensions.c)).

The same override hides the names the client would list without a path or test:

| Hidden name | Reason |
| --- | --- |
| GLX_ARB_fbconfig_float, GLX_EXT_fbconfig_packed_float, GLX_ARB_framebuffer_sRGB, GLX_EXT_framebuffer_sRGB | No float or sRGB render target, so no such fbconfig |
| GLX_EXT_create_context_es_profile | GLX_EXT_create_context_es2_profile stays |
| GLX_MESA_gl_interop | No OpenCL |

The packaged libglvnd GLX vendor and Poulsback AIGLX provider refuse indirect GLX contexts. Builds
without libglvnd retain Mesa's software and indirect screen paths.
[Mesa build](../../development/building.md#mesa).

### Advertised target size

A frame's extent is 1…2048 pixels per axis, the SGX535's render-size maximum. `target_refusal`
skips a draw or clear into a target outside it as `the frame's size`, and a depth-only
frame has the same bound.

The locked Mesa 26.3.3 state tracker derives the renderbuffer and viewport limits from its
rectangle texture size. Poulsback reports 2048 through `max_texture_2d_size`.

A window system's buffer is the window's size. A window larger than 2048 (fullscreen on a screen
wider than 2048, such as an extended 3200×1080) up to 4064 × 4095 and 16 MiB draws through the [wide
window stage](frames.md#wide-window-stage): every frame targets a stage of at most 2048 × 2048 and
the 2D core copies it to and from the window.

Its draws use the advertised 2048 viewport: a fullscreen application wider than 2048 draws its scene
into 2048 columns and only clears the rest.

A larger drawable is still skipped as `the frame's size`, and one the stage cannot bind
(an import past the 2D core's rows, or any on a GPU without that core) as `a drawable over 2048
pixels`, both counted.

A window within 2048 on such a screen, such as fullscreen on one of its monitors, draws as on any
other.

One frame holds a 2048 × 2048 target: 128 tiles per axis.

## CPU routes

This section lists every operation that can run on the CPU instead of the GPU, with the condition,
the reason and where it is counted.

### Placement rule

- The GPU (3D or 2D core) is used by default.
- The CPU is used where the hardware lacks a route or where it was measured faster on the supported
  boards.
- Each route uses an admission predicate, preserves the oracle and is counted.
- A known refusal before submission may take a CPU route; an unknown GPU outcome never does
  ([HOLD](../../reference/glossary.md#hold)).
- Capacity errors flush, wait, retry or split; only EIO or an unknown GPU state stops a context.
- A legal request on an advertised path is never silently skipped.

### Reason codes

The Reason column starts with one of these codes:

| Code | Meaning |
| --- | --- |
| **H** | The hardware cannot (source cited) |
| **M** | Measured faster |
| **K** | Known refusal before submission or device loss |
| **S** | Mesa core's shared software path |
| **O** | Owed: does not meet the rule yet (GPU route, cite or applicable measurement missing) |

In the tables, *fb* is the X server's software framebuffer implementation, WB is write-back and WC
is write-combined memory. Costs measured on GMA 500 boards are the ones the driver's tables hold.

### X drawing and pixmaps

| Operation | Predicate | Reason | Counted |
| --- | --- | --- | --- |
| X fills and copies | WB pixmaps; points, thin lines and solid fills the policy keeps; stippled GXcopy fills on WC written without reads | M: the CPU fills and copies WB memory faster than the 2D core | Xorg log at exit |
| X copies, images and whole fills between idle WB pixmaps | GXcopy; from 512 KiB past the cache; a fill of a whole pixmap waits until something reads it ([how](../xorg.md#copies-between-xs-own-pixmaps)) | M: X's part of a GTK 3 browser's frame with no compositor (three whole fills, an image put, the frame drawn bottom row first, a copy to the window) takes about a third of the time. Under xfwm4's compositor it gains little, since most of X's time there goes to blends of the translucent window and of the whole screen | Xorg log at exit |
| A large opaque picture drawn bottom row first over a whole pixmap (GTK 3's draw of an OpenGL frame) | A transform that only reverses the rows, an xRGB source, idle WB pixmaps, from 512 KiB | M: a copy of its rows; the GPU drawing it as a quad was slower on both chips | Xorg log at exit |
| X `GetImage` and GL read maps of write-combined images | Fewer than 4,096 pixels, or an image the 2D core's staging does not serve or whose copy is refused ([X](../xorg.md#cpu-access-and-readback), [GL](#staged-reads-of-write-combined-images)) | M: below 4,096 pixels the CPU's own read is faster than the copy and its wait (measured for X, GL uses the same limit); K for a refused copy | Xorg log at exit counts the staged ones (staged GetImages); GL O |
| X 2D job | `SUBMIT_2D` refuses it before submission (pixel cap, budget) | K: drawn by fb, Overs and turned copies by pixman; `ENOMEM` and `ENOSPC` wait for the GPU and submit once more; only `EIO`, `ENODEV` or `EBUSY` (the engine is closed) turns 2D off | Xorg log (fb fallbacks of jobs) |
| X pixmap moved to scanout memory (`poulsback_exa_promote_scanout`) | Once per X pixmap Present asks to flip (a compositor's root buffer, about two per session), at the first check once it holds a client's pixels (a copy or composite from a client's buffer, such as Present's copy of a GL client's frame into its window pixmap, or from a pixmap holding them, marks the destination); before that, and on an XRender-only desktop, the pixmap stays WB and Present copies it (Present line at exit: nogpu). K: once promoted, xfwm4's shadow ring for a 400x260 window (34,560 px, over the fb cap) is one GPU job a frame that fb then waits for, which misses vblanks that copies do not; a mark lasts 2,000 ms (`POULSBACK_CLIENT_PIXELS_MS`, a GL client at 1 frame a second or more): a promoted pixmap whose last client pixels are older moves back to a WB BO at a flip check (Present's check or its flip) when no CRTC on either pipe shows it, no pipe of the flip in flight flips to it, what every CRTC that is on shows is known, and no client holds it (shared or listed) (one 2D-core copy into a new WB pixmap's BO, which the pixmap takes over with that job's fence, so nothing waits at the check; a refused job is drawn by fb's CPU copy, and a WB BO without a dma-buf for that fence keeps the pixmap promoted; EXA line at exit: back to WB, time from the WB pixmap's creation to the old BO's release), and Present copies it until a new mark promotes it again. Before that move: its pixels, up to 4 MiB, copied WB -> WC into the new SCANOUT BO after its queued jobs are flushed and their fence waited for; a pending BO always has that fence (a job whose BO got no dma-buf is drawn by fb instead). A refused SCANOUT BO (asked without waiting) leaves the pixmap copied by Present, asked for again at a later check after a capacity error (`ENOSPC`, `ENOMEM`; the same for a refused framebuffer) and never after another refusal | O: no 2D-core or CPU measurement of the promotion's WB -> WC copy; one CPU WB -> WC copy per promotion and one 2D-core WC -> WB copy per demotion (4 MiB each at 1280x800) | Xorg log at exit (EXA: pixmaps moved to scanout memory) |
| X on a GPU without a 2D core | Fills of an idle pixmap, and those that read the target; copies with a function other than GXcopy; copies, and composites onto a target, over 2048 either way ([how](../xorg.md#without-a-2d-core)) | Fills M: a solid drawn by the 3D core is slower than fb at every size up to 512 × 512 (Render's Src on GMA 500, idle target); O for those that read a busy target, which fb waits for. Over 2048 H: the 3D core's render and texture maximum. O: a GPU route for the other functions | Xorg log at exit (Solid and Copy declined) |
| X on a GPU without a 2D core | A GXcopy out of an idle write-combined pixmap into an idle one, while its rectangles together cost no more than a job with its band and are at most 48,000 pixels | K: 42 ns a pixel at the CPU's best WC read of 95 MB/s against 80 µs for a job and 11.4 ns a pixel of its band, all measured on GMA 500 boards; the crossover itself O. The cap is about 2 ms in which X does nothing else, where a job would run beside it: a choice, O | Xorg log at exit (CPU copies between pixmaps) |
| X's copies and fills on a GPU without a 2D core | The 3D job is refused before submission | K: fb draws the operations that were not submitted; `ENOMEM` and `ENOSPC` wait for the GPU and submit once more | Xorg log at exit (refused operations) |
| X after device loss | Device lost with X running | K: unaccelerated desktop | Xorg log |

### Render

The Render rows are grouped by target: WB pixmaps, a pixmap moved to scanout memory, the front,
targets over 2048, and the families with no GPU route. [EXA Render](x-rendering.md#exa-render)
describes the route table that applies them.

| Operation | Predicate | Reason | Counted |
| --- | --- | --- | --- |
| Render composites | Idle WB operands onto a WB target | M: the GPU is slower than fb at every size from 4 × 4 to 512 × 512, 3 to 12 times at 512 × 512 | Xorg log |
| Render composites onto an X pixmap moved to scanout memory (`poulsback_route_gpu_promoted`) | A family without a row (xfwm4's shadows: an A8-masked Over of a 1x1 repeat, about 6.5 quads a job) in a job of up to 16,384 pixels, whatever its quad count, also while the target itself is busy (fb waits for its fences); a source or mask that needs the GPU, a larger job and the measured families but the 2D core's Over (below) keep the front's rule | K: on the GPU these jobs make the compositor's flips wait, and each costs about 0.8 ms of CPU; fb draws the cap in about 2 ms | Xorg log at exit (Render route: the 3D core's jobs onto a promoted root buffer: those left to fb, those drawn by reason and the largest over the cap) |
| Render composites onto the front | Over, ARGB source, no mask or repeat, idle operands, blending data: fb while 54 ns × px ≤ 80 µs + 11.4 ns × band px, where px are the pixels of one Composite call's rectangles and band px the rows they touch, in whole 32-row groups, at the target's width (a square quad flips at about 92k px) | M: fb 113 ns per quad pixel against the GPU's 59 ns plus the job cost. The threshold is for queued composites; when each one is read back the GPU repays only about 20 % later | Xorg log (quads on fb by the size gate) |
| Render composites onto the front or a promoted root buffer, drawn by the 2D core | Over, ARGB source, no mask or repeat, a target without alpha, between BOs the 2D core addresses, on a kernel with `POULSBACK_BO_FEATURE_2D_OVER`; the row above is for the others. Idle operands, blending data: fb while 98 ns × px ≤ 225 µs (about 2,300 px, a square of 48), and up to 16,384 px onto a promoted root buffer ([how](x-rendering.md#composites-on-the-2d-core)) | M (GMA 500): fb 113 ns per quad pixel against 14 to 15 on the 2D core, plus a fixed cost of about 250 µs for one that is waited for, of which fb has some 25 of its own. Queued, its fixed cost is about 20 µs: in a trial on a GMA 500 one of 32 × 32 took 33 µs there and 139 on fb. But the first Over of a queue looks like one that is waited for, which would lose. The cap on a promoted root buffer is O | Xorg log at exit (Render on the 2D core; quads on fb by the size gate) |
| Render turned copies | Src through a turn by 180 degrees: an idle write-back source, or a rectangle that reads past the source's edge | O: fb reads write-back memory at cache speed, not compared with the 2D core; past the edge None repeat writes zeros, which the 2D core's clip does not | Xorg log at exit: past the edge as quads on fb by the size gate, an idle source not at all; Render on the 2D core counts the turned copies that it drew |
| Render composites onto the front | Over, solid source, A8 mask, no repeat (text; the A8 masks of trapezoids and triangles), idle operands, blending data: the same rule with 54 ns per px (about 92k px; a glyph, a line of glyphs and a 200 × 200 mask stay on fb) | M: fb 111 ns per quad pixel through the route's own fb path against the GPU's 57 ns. EXA's own decline path takes about twice as long and is not used here | Xorg log |
| Render composites onto the front | Over, solid source with alpha below one, no mask or repeat, idle operands, blending data: the same rule with 100 ns per px (about 31k px) | M: fb 102 ns per quad pixel against the GPU's 2 ns. The threshold follows from the costs; its sweep is O | Xorg log |
| Render composites onto the front | Over, ARGB source repeating Normal, no mask (a tile of any size, measured 8 × 8; a 1×1 source lands here too, though pixman treats it as a solid: not measured), idle operands, blending data: the same rule with 94 ns per px (about 35k px) | M: fb 119 ns per quad pixel against the GPU's 25 ns. The threshold follows from the costs; its sweep is O | Xorg log |
| Render composites onto the front, every rectangle of the job reading inside its source and mask | Over of an ARGB source that the 2D core does not take, a solid under an A8 mask, the BLEND row (A8 source Over, ARGB Atop), None repeat: their inside twins (`POULSBACK_ROUTE_*_INSIDE`), the same rule and data gate with the GPU at 8, 15 and 10 ns per px (square quads flip at about 28.6k, 33.5k and 30.6k px); a job with any rectangle reading past an edge keeps the row above. The same rows apply onto a promoted root buffer | M: the twins draw Pad's program, which gives the same bytes where every pixel centre is inside: Over ARGB is the blend alone. The thresholds follow from the costs; their sweep is O | Xorg log (Render coverage: quads drawn by the twins) |
| Render composites onto the front | Over, opaque solid source (pixman's own test: alpha 0xffff), no mask, idle operands: fb | Inferred M: pixman reduces it to the Src solid fill, which writes without reading and is faster than the GPU at any size; the Over itself was not measured | Xorg log (requests declined) |
| Render composites onto the front | Src of an ARGB source under an A8 mask, Src of a Normal-repeating tile (any size, measured 8 × 8), Src of a solid without a mask, Src of an A8 or an xBGR source without a mask, Add of an ARGB source, Over with an ARGB or an xRGB source under an A8 mask, Over of an ARGB source under an ARGB mask, idle operands | M: the 3D job is slower than fb at every size up to 512 × 512, from 1.2 times (Over under a mask) to over 20 times (Src of an A8 source). These are declined at prepare and drawn by EXA's own fb path, an unmasked Src tile by its tiled fill. Onto a window away from the screen's origin, where that fill [misplaces the tile](x-rendering.md#exa-render), fb composites it | Xorg log (requests declined) |
| Render composites onto the front | The rows above and below for an ARGB source (under Over or Atop), an A8 source (under Over) or a tile that does not all blend (an ARGB pixmap's pixels cannot be told at prepare time; the flush reads 256 groups of the four source pixels that land on one aligned group of four destination pixels, hashed positions spread over the job's source rectangles by area, a tile of up to 1,024 pixels and a width of a multiple of four whole, without counting an access window): the sized rule, run only when the table's own rule already says GPU, with fb at 8 ns + 105 ns × the share of groups that blend (103 ns for Atop and the A8 source, a tile 31 + 88 ns; a group blends unless its four alphas are one or its four pixels are zero, which is how pixman's SSE2 Over takes the groups that start where the destination is a multiple of four pixels from the row's start); a source with no blending group stays on fb at every size | M: pixman copies an opaque pixel and skips a transparent one, so the rows above, measured with every pixel blending, overstate fb for such data: an opaque ARGB source costs it about 7 ns per quad pixel and an opaque tile about 31. The rule meets the measured cost within a few per cent where half of the pixels blend and is about 27 % low at a tenth, where fb wins anyway | Xorg log |
| Render composites onto the front | Over of an A8 source or Atop of an ARGB source (both under the data gate above), no mask or repeat, idle operands: fb while 50 ns × px ≤ 80 µs + 11.4 ns × band px (a square quad flips at about 106k px) | M: fb 111 ns per quad pixel against the GPU's 61. Onto the opaque front pixman turns Atop into Over, and an A8 source under Over combines in the same groups, so a source of which no group blends costs fb a copy | Xorg log (quads on fb by the size gate) |
| Render composites onto the front | Every other operator, xRGB and (but for the two rows above) xBGR and A8 sources, an xRGB source but under an A8 mask (an unmasked Over or Src of one reaches fb as a copy), an xRGB mask or an ARGB mask under another source, any repeat but the tile row's, an unmasked ARGB Src (EXA copies it before the driver sees it), a target with alpha | M for a job of one quad of up to 2,048 pixels, not measured otherwise: fb draws them, the GPU the rest. A GPU quad costs 250-520 µs of CPU in the GPU hooks whatever the family, against fb's 0.24 ms for 2,048 pixels at the dearest measured rate (119 ns per pixel). An operand the CPU could not touch freely keeps the GPU, at any size | Xorg log (quads on fb by the size gate) |
| Render composites of the 3D core onto a target over 2048 (an extended screen's front) | The rows above, drawn through the stage: a 2D-core copy of each tile's touched box in and back around the 3D jobs | H: the 3D core cannot draw into a window of the front at the front's pitch, whatever the window's width: SGX535's pixel back end holds the line stride in ten bits of pairs of 4-byte pixels, at most 8,192 bytes (2,048 px; `src/raster/sgx535/sgx535_frame_emit.c`), and a 3200-wide front's rows are 12,800 bytes apart. The two copies slow text by about a quarter and a 500 × 500 composite from a pixmap by about half | Xorg log at exit (Render stage tiles, GPU quads) |
| Render composites | Saturate, disjoint/conjoint, component alpha, transforms (but for the reversed rows [above](#x-drawing-and-pixmaps) and turned copies), convolution filters, gradients, other formats, window source views, alpha maps | M: no GPU route; fb draws them, at 110 to 320 ns per quad pixel for component alpha, scaling and gradients and 530 to 900 for Saturate, disjoint and conjoint operators | Xorg log |
| Render copies from a window that sticks out of its pixmap | A rectangle that lies in the source window but not all of it in the pixmap behind it | K: EXA would [copy from outside the pixmap](x-rendering.md#exa-render); fb draws transparent texels there when the picture does not repeat | Xorg log at exit (EXA hooks: copies declined, with every other declined copy) |
| Render trapezoids, triangles | Mask rasterization on every route; zero-source-effect operators and maskless shapes on fb | M: the CPU rasterizes the mask and the shape then composites as an A8 mask by the rules above, which is 1.6 to 2.5 times faster than fb from 64 × 64 up. The mask is about a tenth of the cost at 256 × 256 and less above, the most a GPU rasterizer would save. Maskless shapes stay on fb because the GPU path needs a mask; a mask rasterized in the DDX for them is O | Xorg log |
| Render batch | A known-unpublished failure | K: fb through the existing map/fence access | Xorg log |

### Xv

| Operation | Predicate | Reason | Counted |
| --- | --- | --- | --- |
| Xv ReputImage read-back | The overlay's last frame no longer fits the plane (after a move or clip change) and no new frame came: read back from the ring's CPU_WC buffer, or a PBS1 surface's BO, for the textured port | O: a GPU route (the ring's buffer sampled directly, fenced against its next write) owed; once per such change, since the plane is off after it and later calls return at once | Xorg log (Xv overlay: read back) |
| Xv PutImage | A known refusal after Render's one retry (the draw, the target or a plane without a usable BO), or acceleration off after a device loss | K: BadAlloc to the client, counted; the CPU has no YUV conversion in the driver, and an unknown GPU outcome stays HOLD | Xorg log (Xv refused) |

### VA-API

| Operation | Predicate | Reason | Counted |
| --- | --- | --- | --- |
| `vaGetImage` read-back | A read that the 2D core did not stage: its copy into a write-back buffer is refused or failed, or staging is off (`POULSBACK_VA_READBACK=cpu`, a GPU without a 2D core, or an earlier failure). The requested box of the surface's WC BO goes into the image with 16-byte loads ([reading decoded surfaces](../video/va-driver.md#reading-decoded-surfaces)) | K: known refusal before submission; after a failed copy the WC pages, which that job only read, serve the read. The copy from the stage to the image is always the CPU's: the image is CPU memory the caller asked for | `POULSBACK_TRACE` (GetImage; staged reads, refusals and failures) |
| Derived image read-only map | `vaMapBuffer2` with `VA_MAPBUFFER_FLAG_READ` alone on a `vaDeriveImage` buffer, not staged as above: on GMA 500 the image's rows are copied into its snapshot, on GMA 600 the map is the surface's own WC pages | K: as `vaGetImage`. M for the snapshot: the CPUs beside GMA 500 read WC memory slowly with the copies that consumers use | `POULSBACK_TRACE` (MapBuffer derived read; on GMA 600 with staging off, MapBuffer derived direct) |
| VC-1 skipped-picture copy | Only without a 2D route (no 2D core, no 2D context, no view of either surface or co-located BO, or a stride or size the 2D core cannot take, or a 2D submission refused before queueing): the forward picture's planes and co-located parameters copied out of WC memory after both pictures' waits. The 2D route is one 2D-core job with no CPU wait ([skipped pictures](../video/va-driver.md#vc-1-skipped-pictures)) | K: known refusal before submission | `POULSBACK_TRACE` (skipped VC-1 pictures copied by the CPU) |

### GL

| Operation | Predicate | Reason | Counted |
| --- | --- | --- | --- |
| GL texture copy (`cpu_copy`) | Same format, unscaled: through `pipe->blit` with a texture in EMGD's layouts on either side (into a volume also between sRGB and linear storage where the blit reads and writes both as linear, which keeps the texels: `same_texels`); through `resource_copy_region` (`copy_region`) between any two textures. Copies through `pipe->blit` from or into a twiddled [square](resources.md#drawn-squares) are util_blitter's, but for small ones and those into a volume ([Blits](draw-state.md#blits), `copy_drawn`) | H for the 2D core with EMGD's layouts: no copy into them; O for `resource_copy_region` between two one-level BGRA8 or BGRX8 images, which the 2D core could copy; against util_blitter's 3D draw O (measurement) | O |
| GL buffer copy and clear (`resource_copy_region`, `clear_buffer`) | Every one ([buffer callbacks](resources.md#buffer-callbacks)) | O: neither a 2D-core route nor a measurement | O |
| GL depth mip attachment transfer | Equal-format whole-level import and resolve between a packed Z16/Z24X8/Z24S8 mip and its private native depth attachment | H for the 2D core: no copy into EMGD's layouts; exact native-depth-to-packed-level GPU resolve O | O |
| GL flipped or converting blit (`cpu_copy`) | Unscaled and unblended, inside the blit's scissor, into a destination util_blitter's draw cannot reach (`blitter_reaches`): a colour level or slice with no PBE target words (below), a texture with no render-target bind, an import up to 2048 a side with wider rows than its width needs, a surface without a render form (`poulsback_surface_form`: a laid-out rectangle, a view in a format other than the resource's or its linear twin), an image over 2048 on a GPU [without a 2D core](../../architecture/gpu-cores.md#without-a-2d-core), a stencil in the mask; or from a source its draw cannot sample: a side over 2048 (a wide window copied into a texture); or whose draw was refused by name. The frame's size limit is not repeated there: it is the texture limit (2048), so no level is larger than a frame. The box may run the other way up (a negative height or width). The destination is read as the resource's own format or the one st reads it as (its linear form, L8 and I8 as R8, L8A8 as R8A8); any other format of its size is refused. Colour formats of single pixels are converted by `util_format_translate` (not between sRGB and linear, nor integer and normalized; every channel of the destination in the mask); equal formats copy their words (the Z24S8 planes, both in the mask). Depth alone between Z24S8 and Z24X8 words, or stencil alone between Z24S8 ones, is copied into the word and leaves its other part: stencil always, depth where its draw is refused, as that of a plain copy is on the SGX545 (unscaled, not turned over, no scissor, equal formats): it reads a depth buffer as floats, which the draw of such a copy does not take. `resource_copy_region` is a raw copy and takes equal formats only. A blit util_blitter itself refuses (`util_blitter_is_blit_supported`, no blitter) goes to the CPU too. A pair it does not do, a destination box its level lacks or a map that fails, is skipped, named | H: the PBE targets of the next row and no shader stencil export; the rows are the same oracle as util_blitter's draw | `skipped_blits` for the skip; the copies O |
| GL draw into the front and the back buffer (`fanout_depth`) | A draw under `GL_FRONT_AND_BACK` that writes depth or stencil on a window with Z24S8: its depth and stencil copied by the flipped or converting row above, before the first such draw after a clear, a flush or another write of the depth | H: no shader stencil export, so no utility draw writes stencil; the 2D core's copy of the planes O | O |
| GL NPOT DXT texture | A DXT texture with a side not a power of two | H: no witnessed stored form; EMGD twiddles blocks on power-of-two sides | O |
| GL sampling of linear RGB imports with a foreign pitch (`poulsback_resource_copy_acquire`) | A sampled one-level BGRA8/BGRX8 2D import (not a video plane), up to 2048 per side, whose stride differs from the width rounded to 32 texels. At the first sampling draw of each frame, wait for the jobs on the import's BO (any process's) and copy its rows on the CPU into a naturally pitched image | O: the only words that take another pitch, explicit-pitch mode, admit clamp-to-edge alone and are programmed only for video planes and imported 16-bit RGB images ([texture memory](../../hardware/3d.md#texture-memory)); a GPU route (those words for clamped reads, a 2D-core copy otherwise) is owed. The sampler uses the copy. Export and CPU mapping keep the original image and pitch; as a direct render target the import [is refused](resources.md#plain-2d-images). Imported video planes have their own sampling route | O (no dedicated count) |
| GL texture upload and read (`texture_transfer_modes = 0`) | `glTexImage`, `glTexSubImage`, `glGetTexImage` and `glReadPixels`, with the program's memory or a pixel buffer: Mesa copies or converts the texels in a map of the texture (`texture_map`). Only a compressed texture is read by a blit. A large read of a write-combined image is [staged](#staged-reads-of-write-combined-images) | M, for an upload that converts: eight `GL_BGRA` pieces of 128 x 16 written into a 1024 x 1024 `GL_RGB8` texture and one draw take 9 to 11 ms in a map and 70 to 108 ms by blits (GMA 500 and GMA 600). By blits each upload that converts is a staging texture and a draw that first loads the target. M for a volume: the slice route rewrites the whole physical mip per layer (a 64-layer upload into a 128^3 volume is 64 staging, 1,024 raw and 64 GXcopy jobs). S: the conversion is Mesa's own. O: a read in a map is not measured against a blit. A blit into a texture also rules out its POT shadow or apron copy (below), which the CPU makes from the texels; an upload in a map keeps it | `cpu_ns_upload`, `cpu_calls_upload` (POULSBACK_METRICS) |
| GL blit into a texture level | The flipped or converting row above, into a level with no source-backed PBE target form: non-square, A8, R8 or R8G8 twiddled, a format the PBE does not pack (L8, LA8, DXT), a volume in another format than BGRA8, BGRX8 and their sRGB twins, on an SGX545 any volume and each level below 16×16 (`poulsback_context_level_target`, the rules of `poulsback_context_target_place`) | H: PBE targets are witnessed only for square twiddled levels from 16, BGRA8/BGRX8 up to 8 and one-row BGRA8; slices of those volumes use the GPU staging/scratch/copy path (an upload is the CPU's, row above), square levels from 16 and cube faces stay on util_blitter, non-square from 16 needs a prediction for its GPU route | O |
| GL draw into a texture level without target words (`poulsback_context_copied_target`) | A level or face of a 2D or cube texture in EMGD's twiddled layouts, in a format the PBE packs (BGRA8, BGRX8, RGB565, RGB5A1, RGBA4, A8, R8, R8G8), that `poulsback_context_target_place` refuses (non-square, A8, R8 or R8G8, small, on an SGX545 each below 16×16 or larger than the frame): its frames draw into a one-level stride image of its format and the level's size (a mixed framebuffer's into the top-left part of it); the level is copied into it (`poulsback_resource_stage_copy`) before the first frame after a bind or a CPU access, and back after the frames that drew there, at the next flush, CPU access to the texture, framebuffer change or context end. Formats the PBE does not pack keep the "colour surface" refusal | H: the blit row above (no witnessed PBE target for these levels; no 2D-core copy into EMGD's layouts); the equal-format copy is exact. A GPU route for non-square levels from 16 needs a prediction | `target_copies`, `target_copy_bytes` (POULSBACK_METRICS); one "drawn through a stride copy" line per context |
| GL mipmap generation | Shapes and formats outside the [GPU route](resources.md#gpu-mipmap-generation), on an SGX545 every one | O: GPU route per format owed | O |
| GL mipmap generation after a refused level | A level of the GPU route queues nothing (its draw refused; its job refused before `SUBMIT` queued it): the whole range, from the base, after the submitted levels' jobs | K: known refusal before submission, the same box filter as the row above | `skipped_draws` for a draw, `frames dropped` (capacity line) for a job |
| GL sampled NPOT mipmap POT shadow (`poulsback_resource_pot_acquire`) | Resampling a sampled-only, non-scanout, non-shared 2D colour NPOT stride mip chain (of a DXT texture the decoded levels) once (or per-dirty level) into a private POT twiddled storage so SGX535 filters mip levels in hardware; a one-level stride image of the same kind with power-of-two sides up to 2048, read with REPEAT or MIRRORED_REPEAT on an axis and no CLAMP_TO_BORDER or filtered GL_CLAMP on the other, is copied into such storage texel for texel, so that the texture unit wraps it (exact, no rescale and no LOD bias); on an [SGX545](resources.md#textures-by-core) such an image of any size is copied so, and one under different minification and magnification filters, too, as its rows hold one filter; CPU writes, uploads among them, texture copies and the texture's own GPU mipmap generation mark levels dirty, any other render or blit into it disqualifies it, and so does its export (the holder's writes are not seen): the shadow and its spares are dropped. A read map keeps it. A sampler reading the shadow takes a LOD bias of -log2 of the smaller rescale ratio, so levels are chosen for the logical size. Under NEAREST image filters the shadow is a container instead (`poulsback_resource_container_acquire`): each level copied unscaled into the top-left of its POT level, its last column and row repeated, and the read scales its coordinates by N/P (`SGX535_FS_APRON_CONTAINER`) with the unit's own LOD where it wraps both axes and the sampler's LOD clamps leave the view whole (its lambda from the scaled coordinates is GL's to 1/64; a sampler's bias joins the shader's, and without either the read is implicit). The unit wraps an axis that clamps, or whose size is a power of two (whole at every level); with REPEAT or MIRRORED_REPEAT on another axis, no sampler bias and an implicit read, it is the unit's gradient read (`smp2dgrad`) of the unwrapped coordinates' derivatives scaled by N/P; otherwise GL's lambda computed in USE (bias and LOD clamps from the sampler, explicit-LOD read). A draw [within one period](resources.md#npot-chain-within-one-period) scales the coordinates in the vertex program instead, and the unit reads without USE. A filtered read of the same chain turns its shadow into the resampled one for good | O: SGX535 STRIDE mode has no mipmaps (`DOUTT0[19]`), so each level is rescaled to a power of two (bilinear, 8-bit weights) and filtered in hardware. A GL deviation, not exact: the texels are resampled, and the same texture read as a stride chain in USE (once it is rendered to or shared) filters differently. The container is exact at every level k with N/2^k whole on both axes; deeper levels read texels up to one apart from GL's. For the one-level image H: the texture unit takes REPEAT on a stride image only after USE wraps the coordinate, before a dependent read (hardware cite O), and there is no 2D-core copy into EMGD's layouts. For the copy under two filters H, too: its core has no 2D core, and the 3D core's store into tiles has no words here yet. | `pot_hits`, `pot_rebuilds`; a shadow a submitted job samples, copied before its written boxes are refreshed: `shadow_copies`, `shadow_copy_bytes` (POULSBACK_METRICS) |
| GL NPOT REPEAT apron copy (`poulsback_resource_apron_acquire`) | A fragment read of a one-level NPOT BGRA8/BGRX8 2D image (not sRGB, scanout or shared) under REPEAT on both axes and equal LINEAR filters, whose copy fits 2048 per side, in a draw that is not [inside the box](resources.md#npot-repeat-inside-the-box): the CPU builds a (w + 2) × (h + 2) stride copy whose one-texel border holds the wrapped neighbours ([wrap modes](resources.md#wrap-modes-and-filtering)). It is kept, dirtied and disqualified as the POT shadow above; written boxes of rows that do not wrap refresh only the band of rows around them. A copy rebuilt twice within eight completed jobs of its previous build is dropped for good, and its reads keep the USE filter | H for the wrap: the texture unit takes REPEAT on a stride image only after USE wraps the coordinate, before a dependent read, so without the copy USE filters four wrapped taps (hardware cite O); O for the CPU build: a 2D-core build of the copy is owed, measured against it | `apron_hits`, `apron_rebuilds`, `apron_bytes`, `shadow_copies` (POULSBACK_METRICS) |
| GL texture rename (`poulsback_resource_texture_rename`) | A write map of a private texture (stride image or EMGD layout, at most 1 MiB when its bytes are kept) whose current storage the open frame samples, within the frame's 4 MiB rename budget: a CPU copy of every byte into new storage (none when the write replaces them all), instead of a split; when the frame samples only its POT shadow or apron copy, the shadow is given up and the image written in place (`poulsback_resource_shadow_retire`, no copy) | H for the textures in EMGD's layouts (no 2D-core copy into them); O for stride images: a 2D-core copy is owed, measured against the CPU copy | `texture_renames`, `texture_renamed_bytes`, `shadow_retires`, `rename_flush_*` (POULSBACK_METRICS) |
| GL texture move (`poulsback_resource_texture_move`) | A laid-out texture's own storage of over 16 KiB and up to 6 MiB in the second picture that draws it, within the picture's 3 MiB, or as a target: a CPU copy of every byte into write-combined storage, and once back before the CPU's next read, or write of up to 1 MiB, without a copy when that write replaces every texel ([the rule](resources.md#write-combined-texture-memory)). After a job that nearly filled its BO list, also a sampled 2D texture of up to 128 KiB, however small, into a BO that it shares, within 256 KiB a picture (`poulsback_resource_pack_held`), and out of it before a job writes it | H: no 2D-core copy into or out of EMGD's layouts | `texture_moves`, `texture_moved_bytes`, `texture_returns`, `texture_returned_bytes` (POULSBACK_METRICS) |
| GL NPOT REPEAT box scan (`poulsback_vertex_input_bounds`) | A draw whose fragment unit could read an NPOT REPEAT image [inside the box](resources.md#npot-repeat-inside-the-box): the CPU reads the s and t of every vertex its sub-draws can fetch, at most 8,192 per unit and call; a call outside the box scans and still takes the apron (no verdict cache). The same scan, of at most 256 vertices and 1,536 indices, for a draw that reads an NPOT chain's container [within one period](resources.md#npot-chain-within-one-period), whose primitives it reads again when the range ends at a whole number of periods | H: the box and the period are properties of the draw's vertex data, which no GPU stage reports before the 3D phase; the scan replaces a dependent USE read per pixel | `box_*`, `box_vertices` (POULSBACK_METRICS) |
| GL vertex rows copied by the CPU (`poulsback_vertex_elements_prepare`) | Unaligned elements, strides past 16 bits, client arrays, more elements or strides than the vertex PDS program takes, and slices whose rows lie more than 16 bits apart or whose span would pass the frame's vertex bytes ([direct and staged inputs](draw-state.md#direct-and-staged-inputs)); raw bytes, no conversion | H: the PDS multiplies a 16-bit index by a 16-bit stride and takes dword-aligned addresses; O: eight descriptors and four strides are the limits of our vertex PDS program | O |
| GL flat colours (`poulsback_vertex_indices_flat`) | Every flat draw whose fragment program reads a colour is scanned, and gathered where a colour input differs within a primitive and the clipper may cut one. Whether it may is a test of the shape's bounds against the view volume in every draw; the bounds and the rows are kept per shape ([flat shading](draw-state.md#constants-flat-shading-and-ownership)) | H: SGX535 has no per-varying flat mode for a vertex the clip generates | O |
| GL line stipple (`poulsback_vertex_stipple_lines`) | Every line draw with `GL_LINE_STIPPLE` on: the CPU transforms the end points, cuts them to the view volume, counts the fragments and writes a list of separate lines with each one's place in the pattern; the GPU transforms, draws and discards ([line stipple](draw-state.md#line-stipple)) | H: no GPU stage counts along a line, and a strip's pattern runs on from line to line, which takes the length of every line before | O |
| GL covering first draw (`first_draw_covers`) | The first draw of a frame part that no clear began, under every condition of the [covering first draw](frames.md#covering-first-draw): the CPU reads its 4 or 6 position vertices (`poulsback_vertex_input_xy`) to see whether their rectangle contains the target | H: whether a draw covers its target is a property of its vertex data, which no GPU stage reports before the 3D phase; a covering draw replaces the part's colour load (a load draw or the sampled background) | `colour_loads_covered` (POULSBACK_METRICS) |
| GL double vertex arrays (u_vbuf) | `R64*_FLOAT` elements, which `is_format_supported` refuses for vertex buffers | O: the vertex program has no form for a 64-bit float | O |
| GL fragment arithmetic on uniforms (`work_done`) | Sums, products, compares and selects of uniforms, literals and texture sizes alone, when one of them has changed; not where a value is a denormal, an infinity or a NaN ([work on uniforms](../compiler/fragment.md#work-on-uniforms)) | O: once a draw instead of once a pixel, with the USSE's bits; from how many pixels it gains is not measured on a board | draws that gave it up: `work_given_up` (POULSBACK_METRICS) |
| GL vertex shading | A vertex program or draw the USSE backend refuses (an operation or a texture read without a form, more than 16 outputs, instructions, registers, constant size; [what fails the link](../compiler/vertex.md#refusals-at-creation)) | O: refused at create or at the draw, so the draw is skipped, named and counted in `skipped_draws`; a CPU vertex route is owed only beyond a cited hardware limit | `skipped_draws` |
| GL selection, feedback, accumulation | Mesa core | S: shared by every Gallium driver | Coverage ledger |
