# Video decode and presentation

The VA-API backend prepares pictures for MSVDX. The kernel validates and schedules the
jobs, and the built-in MTX firmware runs the decoder. Start with the
[hardware decode path](#hardware-decode-path) for command submission and completion,
and [ownership and error handling](#ownership-and-error-handling) for reuse and HOLD.
The CPU planners and the firmware loader have separate host checks.

## Decoder admission and evidence

### Reported codecs and observed output

The kernel reports the active firmware's codec bits through `DRM_IOCTL_PB_VIDEO_INFO`. On
Poulsbo (8086:8108), Lincroft (8086:4102) and Tunnel Creek (8086:4108), the built-in firmware exposes MPEG-2
Simple/Main, H.264 Constrained Baseline/Main/High, MPEG-4 Part 2 Simple/Advanced Simple and
VC-1 Simple/Main/Advanced through VA-API VLD.

The backend filters profile enumeration against the reported bits, and the kernel refuses an
unsupported codec. A kernel whose `VIDEO_INFO` lacks `CAP_RESET_GEN` or `CAP_SUBMIT_LIMITS`, which
every release with the decoder sets, is refused: `vaInitialize` fails and reports that the
kernel module is older than the driver.

Profile enumeration, the decoded planes and the presented image require independent checks.

The [selected decoder observations](../../re/findings/msvdx-command-registers.md) give the measured
scope. See [NV12 plane bounds](protocol.md#nv12-surface-bounds) for storage and
the [VC-1 input contract](#vc-1-input-contract) for codec-specific limits.

### Firmware profiles and transport

The kernel loads the built-in [MTX firmware](../../hardware/video-firmware.md) and caches the
image for resume and recovery. The [envelope and ring contract](protocol.md)
describes message units, reply classification and the boundary between CPU planning
and physical publication.

<a id="windows-decoder-contracts"></a>
<a id="legacy-decoder-contracts"></a>

### Decoder comparisons

Embedded 3398, retail 2030 and Linux EMGD are separate comparison implementations. Their
advertised capabilities, VLD/MC split and reported callback results apply to each named
profile. See the [Windows embedded](../../re/sources.md#windows-emgd-3398) and
[Windows retail](../../re/sources.md#windows-retail-2030) profiles.

Intel's Windows 7 EMGD v1.18 guide
([472133-012](../../reference/public-documents.md#chipset-and-processor), §§5.7–5.8) lists VLD for
MPEG-2 and H.264 in
Windows Media Player 12 and PowerDVD 8 build 3204. For VC-1 and WMV9 it lists MC in Windows Media
Player and VLD in PowerDVD. Intel's feature matrix lists hardware decode on US15W and reserves
its hardware-encode rows for E6xx. The guide explicitly excludes hardware encode on US15W.

These are vendor declarations about those configurations. Encode exports in a multi-device
package do not establish a US15W hardware encoder.

In the examined retail 2030 host path (B), the H.264 VLD callbacks hand work to a
context-backed submission queue. The queue records resource uses and dependencies.
The kernel's event acknowledgement records acceptance. EndFrame can report success
after a failed flush, and the host can signal the event in software when its wait
expires. These observations establish host behavior. Decoded output and safe reuse
require separate evidence.

The [PSB comparison profiles](../../re/sources.md#psb-source-and-runtime-profiles) distinguish
open source contracts (S) from observations and inferences about matched legacy drivers or their
firmware (B). The matched Linux EMGD loader consumes a packed descriptor with seven fields. The
PSB loader uses a four-word file header. The formats select different payloads and destinations.

The examined legacy completion counter can advance on COMPLETED, CMD_FAILED or HW_PANIC, so its
movement alone is insufficient to establish success.

The [picture and owner contract](protocol.md#picture-and-owner-contract) describes the inputs and
surfaces used by Poulsback. See the [evidence methods](../../re/methods.md) for what each source
class establishes.

## Components

- `msvdx_proto` encodes or decodes one envelope, classifies one reply, and plans one
  host-ring insertion, including any wrap padding. Its stamping helper walks the
  already validated render envelopes and updates their page-directory, context, fence and
  interim reply fields.
  Whole-picture validation and bounds belong to `msvdx_validate`.
  The [envelope and descriptor contract](protocol.md) and
  [reference vectors](../../../tests/vectors/msvdx-video/README.md) cover the CPU helpers.
- `msvdx_firmware.h` has the addresses of the firmware's memory that the kernel, the validator and
  the firmware's sources share. See [firmware
  loading](../../hardware/video-firmware.md#loading).
- `msvdx_s3` is the safety rule S3 compare over a register reader, built into both the module
  and the host tests, with its RENDEC re-read exception
  ([firmware safety rules](../../hardware/video-firmware.md#failures-and-safety)).

## Hardware decode path

`kernel/video/` drives MSVDX and owns the [video UAPI](../../../include/uapi/poulsback/poulsback_video_uapi.h);
`src/va/` is the VA-API backend (`poulsback_drv_video.so`) that builds the command streams.
The [register and descriptor sources](../../re/findings/msvdx-command-registers.md) attribute each
hardware fact the validator relies on.

The host admits a picture and binds its private directory before the firmware receives its
render messages. A firmware reply supplies evidence for completion. The host handles the
job's fence and keeps ownership until the corresponding release condition.

The decoder is driven through the GPU's DRM device rather than a V4L2 stateless decoder. MSVDX is
part of the same PCI graphics device as the SGX (its registers and interrupt come through gma500's)
and runs firmware that takes render messages, which `src/va/` builds and the kernel validates, much
as decoders inside other PCI GPUs take command streams through their DRM drivers.

A decoded surface is a buffer object of the client's DRM file, with the same reservation fences
that the 3D core, the 2D core and the display planes use, so a picture reaches the screen or a GL
texture without a copy; players reach it through VA-API.

<a id="surfaces"></a>A surface is of the general class on a GPU with a 2D core, where the decoder may
write only there, and that core reads it through a view. Without one a surface is of the class of
images, where the 3D core's textures belong ([layout](../kernel/memory.md#fixed-layout)), and the CPU
does the 2D core's copies. The driver asks the kernel (`GPU_INFO`'s `CAP_2D`) when it starts, and does
not start where the answer is an error other than `EINVAL`, that of a kernel from before the question.
Command, bitstream, table and co-located buffers are of the general class on every GPU.

A V4L2 driver would build the firmware's messages in the kernel from parsed codec controls and
share its pictures with the GPU through dma-buf.

```mermaid
flowchart LR
    A[VA builds messages and commands] --> B[Kernel validates and repacks]
    B --> C[Bind decoder directory and publish messages]
    C --> D[MTX runs the picture and replies]
    D --> E[Kernel checks completion or retains owners]
```

The presentation paths use the decoded surface as follows.

- **mpv.** With `GL_ARB_framebuffer_object` advertised mpv's zero-copy `--hwdec=vaapi` shows
  correct colours on OpenGL 2.1. mpv 0.40 and later take that path on desktop OpenGL only when
  GL_EXT_EGL_image_storage is listed ([GL extension policy](../mesa/index.md#gl-extension-policy));
  older releases need GL_OES_EGL_image.

    On OpenGL ES 2.0, stock mpv before 0.42 has no texture format for the chroma plane and shows
    wrong colours; play with `--hwdec=vaapi-copy` there, or `hwdec=auto-safe` and never
    `--opengl-es=yes`.

    Zero-copy is the main presentation path, selected explicitly in mpv with `--hwdec=vaapi`.

    The copy path did not keep up with the tested 1080p30 H.264 clip: decode plus the CPU's reads
    ran at about 0.55x real time, so audio ran ahead although mpv dropped frames. The tested 720p
    copy stayed in sync. Zero-copy at 1080p30 can drop occasional frames on the slowest Atoms, where
    the 3D conversion and scaling pass takes longer than a frame period.

- **dma-buf export for EGL importers.** `vaExportSurfaceHandle` (`DRM_PRIME_2`) exports the
  surface's BO as one linear object: separate `R8` and `GR88` layers, or one composed `NV12` layer
  with `VA_EXPORT_SURFACE_COMPOSED_LAYERS`.

    Flags without a layer flag export separate layers, and flags without an access mode export for
    reading, as the Mesa, i965 and iHD drivers take them; VLC 3.0's EGL converter (`gl` output
    with `egl`) passes flags 0 and imports one plane per layer.

    Only a write access (`VA_EXPORT_SURFACE_WRITE_ONLY` or `READ_WRITE`) runs the [writer
    checks](#ownership-and-error-handling); both layer flags together are refused.

    `vaQuerySurfaceAttributes` lists the memory types `VA` and `DRM_PRIME_2` as gettable, not
    settable: surfaces are created, never imported. Export callers (mpv, FFmpeg, Chromium,
    Firefox, GStreamer's `va` plugin) call `vaExportSurfaceHandle` without reading the list;
    GStreamer reads the `DRM_PRIME_2` bit for its DMABuf caps.

    The smallest width it lists is 16, and 80 for an H.264 config
    ([why](#h264-narrower-than-80-pixels)). The other values are the same for every config.

    An import (an external-buffer descriptor, or a memory type other than those two) is refused
    with `VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE` before anything is allocated; a `DRM_PRIME_2`
    memory type without a descriptor creates an ordinary surface, as the Mesa driver takes that
    export hint.

    `vaAcquireBufferHandle` gives the buffer of a `vaDeriveImage` image as a
    `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME` fd of the surface's whole BO, with no copy: the image's
    pitches and offsets place the planes and `mem_size` is the BO size. VLC 3.0 probes its picture
    pool this way, and gstreamer-vaapi exports its dma-buf output this way.

    The call waits for the surface's pending decode as `vaSyncSurface` does (a wait that times out
    exports nothing), and the importer's access counts as a read.

    Acquires of one buffer share one fd, which the backend owns: the last `vaReleaseBufferHandle`
    closes it, or `vaDestroyImage` when the image goes first, and a release without an acquire
    returns `VA_STATUS_ERROR_INVALID_BUFFER`. The handle stays valid after `vaDestroySurfaces`,
    because the derived image keeps the BO.

    The other error cases:

    - A `vaCreateImage` buffer (CPU memory) returns `VA_STATUS_ERROR_INVALID_BUFFER`.
    - Other buffer types return `VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE`.
    - A request without `DRM_PRIME` (`KERNEL_DRM` flink names) returns
      `VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE`.

    Not measured: playback through VLC's or gstreamer-vaapi's EGL path.

- **CPU copies.** A player that copies decoded frames into its own memory (mpv and FFmpeg with
  `vaapi-copy` or `hwdownload`, GStreamer's `va` decoder ahead of `xvimagesink` or
  `glimagesink`) reads the surface through the backend's [WC read path](#reading-decoded-surfaces).

- **Wayland compositors.** labwc 0.5.3 composites every frame, as that release has no direct
  scanout, so fullscreen video drops frames on slower machines. Sway can scan out an eligible
  fullscreen window directly when its buffer and output meet the scanout requirements.
- **Zero-copy sync.** A read-only export of an in-flight surface can carry its fence without a
  CPU wait. The target BO's reservation carries the scheduler's WRITE fence. Same-device import
  shares that reservation, so a 3D sample waits for decode and a later decode waits for previous
  readers.

    An error fence can unblock a previously queued 3D consumer. The image contents can be
    undefined. Display release and [decoder custody](#ownership-and-error-handling) have their
    own conditions.

- **X11 `vaPutSurface` on the overlay plane.** A frame goes to the overlay plane with no copy and
  no 3D draw when:

    - it is progressive, without clip rectangles;
    - its crop is even (the plane's source starts and sizes are even);
    - its surface is up to 1920x1088;
    - the window manager keeps its window opaque (no `_NET_WM_WINDOW_OPACITY` below opaque on the
      window or its ancestors up to the frame).

    The opacity property is read once per window, again after each Present `ConfigureNotify` and at
    most a second after the last read, as a change of the property sends no event the driver
    selects.

    An odd surface size is sent rounded up to even (its padding row or column), cropped as asked.

    The backend:

    - finds the Xv overlay adaptor's port (the one listing the private image `PBS1`, [wire
      format](../../../include/poulsback/poulsback_pbs1.h)) once per display (none: probed again
      after 10 s);
    - imports each surface's BO once as a DRI3 pixmap (depth 24, 32 bpp, the NV12 pitch as stride,
      the whole BO);
    - finishes the surface's decode, and sends a checked `XvPutImage` of `PBS1` naming that pixmap.

    The Xv requests are encoded over core libxcb, so the backend needs no libxcb-xv.

    The plane shows one window of an X connection at a time, also across the VA displays of one
    process (two `vaapisink`s): another window's frames take the 3D path until the plane's window
    stops, or until it is gone or unmapped (a window the player replaced: asked at most once a
    second; a shown window without frames, as a paused player's, keeps the plane).

    The port is grabbed while the plane shows a frame of the process and ungrabbed when it stops,
    so other Xv clients get the adaptor meanwhile; a port another client holds, or a grab without
    a reply, leaves the frames on the 3D path and is asked for again after a second (the server
    would answer an ungrabbed put with Success and drop it).

    The put's round trip runs with the backend's lock released (the X server may wait up to one
    refresh for the plane's previous load), so decoding threads go on; another thread's put
    meanwhile waits for its answer.

    A `VA_SRC_BT709` frame carries the `PBS1` BT.709 flag and the plane converts it with the
    BT.709 matrix, which the overlay plane's `COLOR_ENCODING` offers
    ([HW-OVL-005](../../re/register.md#display-overlay)); under a kernel without it the frame
    shows through BT.601 with slightly shifted colours, counted in the Xorg log.

    The plane converts limited range only and no VA flag carries a source's range, so a
    full-range source (as some MJPEG and H.264 streams) shows with crushed blacks and whites, on
    the 3D path too (its conversion is limited range as well).

    The adaptor's answer decides the route:

    - `BadAlloc` draws this frame and the next 15 on the 3D path (a Present `ConfigureNotify`
      ends that early);
    - `BadMatch` or any other error keeps the window on the 3D path;
    - `BadValue` sends this frame to the 3D path.

    A frame drawn into the plane's window (fields, clip rectangles, odd crops) stops the plane
    first, and a put that its clip rectangles clip away entirely stops it too. A surface's pixmap
    is freed at `vaDestroySurfaces`, except the plane's current image, whose pixmap goes when the
    plane shows another image or stops; `vaTerminate` stops the plane.

    Before a surface the plane showed is written again (its decode or VPP pass at `vaEndPicture`,
    `vaPutImage`, a writable map of a derived image or a `vaGetImage` into one, or a writable
    export), the backend waits with its lock released for the display pin.
    `DRM_IOCTL_PB_BO_DISPLAY_WAIT` has a 50 ms wait limit here.

    For a decode target (`vaEndPicture`, non-VPP) whose BO is unshared (no derived image aliases
    it) and not retained in HOLD, a still-pinned BO is orphaned instead of failing the picture:

    - the surface gets a fresh BO of the same layout;
    - its old overlay pixmap stays owned by the overlay (if current/in-flight) or is queued for
      deferred X11 free on the next `vaPutSurface` or `vaTerminate`;
    - the decode writes the new BO without touching the scanned-out one.

    When that decode target is still the plane's current or in-flight image, only a non-blocking
    pin check runs before orphaning so decode pacing does not stall 50 ms.

    All other writers (`vaPutImage`, a writable map of a derived image or a `vaGetImage` into one, a
    writable export, a VPP target, a retained surface, or a decode target whose BO is shared with a
    derived image) are refused with `VA_STATUS_ERROR_SURFACE_BUSY` on a timeout or ambiguous result.

    The CPU writers (`vaPutImage`, a writable map of a derived image or a `vaGetImage` into one,
    also after its surface is destroyed, a writable export) then wait, with the lock held, for
    every GPU job still reading or writing the surface's BO (its `vaPutSurface` draw, a VPP pass
    reading it, an importer's job), up to 2 s. A timeout returns `VA_STATUS_ERROR_TIMEDOUT`, and a
    failed wait or a job that ended with a fence error `VA_STATUS_ERROR_OPERATION_FAILED`.

    Decode and VPP targets need no such wait: the kernel orders a GPU writer behind the BO's
    readers.

    `vaDeriveImage` waits for a pending producer and leaves the display-writer check to mapping.
    `vaMapBuffer` has no access mode and is treated as writable. Read-only `vaMapBuffer2` with
    `VA_MAPBUFFER_FLAG_READ` (libva 2.21 and later) skips the display-writer wait.

    A caller holding a mapping or writable export across a later show must prevent concurrent
    writes. The backend sends requests over the application's X display connection. If a client
    calls VA under `XLockDisplay`, apply that locking consistently across its threads.

    A VA call waiting for the X socket can deadlock against a thread holding the display lock
    and waiting for VA. gstreamer-vaapi holds the display lock around each VA call.

### Decoder record

The chips share the decoder core, its registers and the firmware; how a chip wires the core up is
one `struct poulsback_msvdx_platform`
([poulsback_msvdx_platform.h](../../../kernel/video/poulsback_msvdx_platform.h)), which the chip's
`psb_ops` name. The video code reads its fields and never asks which chip it runs on. A chip without
a record has no decoder here: the video ioctls are refused before anything touches the unit.

| Field | Poulsbo | Oak Trail | Tunnel Creek | Cedarview | Read by |
| --- | --- | --- | --- | --- | --- |
| `mmio_base`, `mmio_size` | `0x50000`, 32 KiB | `0x90000`, 64 KiB | As Oak Trail | As Oak Trail | The register mapping |
| `stride_mask` | 512, 1024, 2048, 4096 | The same and 1280 | As Poulsbo | As Poulsbo | The validator and `VIDEO_INFO` ([row strides](#row-strides)) |
| `vdc_clock_gate` | 0 | `0x101FF` | `0x101FF` | `0x1FF`: bit 16 reads back 0; that these bits open the gate here is inferred from the older chips | Each firmware load, which sets these bits to open the gate and therefore pins the display's power if it is on; the timeout report |
| `power_islands` | No | Yes | No | No | Whether the gate's register answers only with the display and decoder islands on; without them the gate opens before the unit's first register access too ([HW-TNC-011](../../re/register.md#hw-tnc-011)) |
| `idle_clocks` | Yes | No | No | No | Whether the clocks drop to the minimum while the firmware idles |
| `kick_drain` | No | Yes | Yes | Yes | Whether a read follows the write that starts the firmware on a message |
| `reset_pulse` | No | No | No | Yes | Each soft reset: the units' bits as a pulse, then the core's, and reads left in flight are HOLD ([reset order](../../hardware/video-firmware.md#failures-and-safety)) |
| `rendec_at_load` | No | No | No | Yes | A change of file: whether the RENDEC registers stay as the load programmed them, so that only its pages are cleared ([the change of file](#command-and-codec-state-storage)) |
| `ram_banks` | No | No | No | Yes | Each firmware load: whether the MTX's RAM is measured with the number of banks and the last one's size ([loading](../../hardware/video-firmware.md#loading)) |
| `fuses` | No | No | No | PCI configuration `0xB4` | The first use, before the unit gets power or an access: bit 0 set means a part without a decoder, bit 1 one for standard definition only. Both are refused by name; a limit on the size would need an answer that VA can read |

The switch of the decoder's power island is not in the record: it is the chip's `msvdx_power` call,
which a chip without one leaves out. The validator in `src/video/` gets only the stride mask. A
further chip adds its record and names it.

On Cedarview the call switches nothing. The chip has a power port for the decoder, APM at PUnit
offset `0x7a`. It is closed on the two boards seen: no request can reach the island, so it is on, as
at reset. But the record serves every ID from `0x0be0` to `0x0bef`, and where the port is open, a
read of a unit that is off can hang the bus. So the call reads the port over the message bus before
the first access, and an open one refuses video, with one line in the log; the display and the engine
go on. A port that is open only after a system sleep is a decoder that does not come back: HOLD, and
the wake fails.

### Submission and validation

The kernel and the VA backend must agree on the video ABI (2), so upgrade them together.
`DRM_IOCTL_PB_VIDEO_SUBMIT` carries render messages, their command BO
and every BO the picture touches. The private MSVDX directory copies the whole 4 MiB windows of those
BOs, so each must lie where a window holds nothing but BOs of the submitting file: in the GENERAL
class, or, on a core without a 2D core, in the
[range of images and depth buffers](../kernel/memory.md#fixed-layout). With a 2D core the images'
first window also holds the file's 2D scratch page, and a BO there is refused.

The kernel validates a copy using [the open validator](../../../src/video/msvdx_validate.c) before
queueing. It checks render envelopes, flags, macroblock ranges, conditional-skip targets, LLDMA
descriptors, FE register writes and RENDEC chunks.

The [register table](../../re/findings/msvdx-validator-registers.md) identifies permitted fields
and their individual bounds. Each written address must fit a listed BO with the required access. A
bound-setting register keeps one value per picture, and RENDEC writes stay outside conditional
skips.

A submission that finds no working decoder fails before that: `ENODEV` when the device is removed or
its decoder is refused, `EIO` for a unit without a core ID or in HOLD, which a failed firmware load
enters too.

Each slice's `SR_SETUP` byte count must equal the total bytes of its bitstream LLDMA chain
exactly and be below 2^24, and its bit offset must lie inside those bytes and below 2^17, which
holds any slice header and a VC-1 picture's coded bitplanes. A slice has one `SR_SETUP`, and a
bitstream LLDMA outside it is refused.

The firmware sees only the count, not the chain behind it: a count past the chain stalls the
shift register, and one short of it leaves channel 2 holding data, so the next slice's DMA wait
expires and the decoder enters HOLD. The VA backend always sets the count from the chain it builds.
Host test `test_sr_setup_counts`.

Each VLC table is one LLDMA link, and a slice's tables together hold at most the 1024 entries of the
VLC RAM. `ASYNC_MODE` in `OPERATING_MODE` is the codec's own: 1 for MPEG-2 and MPEG-4, else 0. Host
test `test_vlc_totals`.

The validator requires the reconstruction, AUX, both range-map and all 32 reference bases, plus
codec-specific parameters. MPEG-2, H.264 and MPEG-4 Part 2 also supply the intra-buffer base. The
VA backend writes defaults that point to the target surface.

Every slice also writes the registers that name the picture's size, its frame, field or MBAFF
structure and the slice's first macroblock, in both the front end and the back end. The validator
holds them to each other, to the render message and to the coded size, so they all
describe the picture whose buffers were checked
([slice geometry](../../re/findings/msvdx-validator-registers.md#slice-geometry)). The VA backend
refuses an MPEG-4 slice that starts past the last macroblock before its submission. Host tests
`test_slice_geometry` and `test_h264_field_and_mbaff_slices`.

Register retention across jobs is a scoped
[hypothesis](../../re/findings/msvdx-command-registers.md#retained-register-hypothesis). The
validator requires its per-picture fields regardless of that hypothesis. It refuses slice-group,
data-partitioning and reversible-VLC enables whose corresponding bases are outside this contract.

For MPEG-4 Part 2, data partitioning and reversible VLC return
`VA_STATUS_ERROR_UNSUPPORTED_PROFILE` (counted in `refused_op`). A `quant_precision` outside 3 to 9
is taken as 5, both in the front end's registers and where the backend reads a video packet header.

The backend refuses packetized B-VOPs and packetized VOPs outside Simple profile before
submission, returning `VA_STATUS_ERROR_DECODING_ERROR` and incrementing `refused_mpeg4_packets`.
Several slice elements count as a packetized VOP. Simple-profile I/P packets stay on hardware.

The reason is in [MPEG-4 Part 2: video packets](#mpeg-4-part-2-video-packets).

The packet scan reads one slice element's bytes, so a VOP of a stream with resync markers sent in
fragments (`VA_SLICE_DATA_FLAG_BEGIN` and later parts) returns `VA_STATUS_ERROR_INVALID_PARAMETER`
(counted in `refused_op`); FFmpeg and GStreamer send whole slices.

A slice whose macroblocks would start past its data (an H.264 `slice_data_bit_offset`, an MPEG-2
or MPEG-4 `macroblock_offset`, or a VC-1 `macroblock_offset` of at least eight times
`slice_data_size`) is refused before submission with `VA_STATUS_ERROR_INVALID_PARAMETER`
(counted in `refused_op`).

MSVDX warps an MPEG-4 S-VOP by one global motion vector (`BE_GMC_X`, `BE_GMC_Y`), and its
warping-point count is one bit, so it decodes translational global motion compensation (one
warping point) only.

A picture whose VOL declares GMC with more warping points returns
`VA_STATUS_ERROR_DECODING_ERROR` before submission, I-VOPs and P-VOPs included, and is counted
in `refused_mpeg4_gmc`. Xvid `-gmc` streams, which code three warping points with zoom and
rotation, take this path.

Refusing the whole stream from its first picture lets a player with a software fallback switch
at once: mpv falls back after three failed frames in a row, at the stream's first pictures (with
its default `hwdec-codecs`, mpv decodes MPEG-4 Part 2 in software anyway).

A client without a fallback loses those frames: `ffmpeg -hwaccel vaapi` reports each as a failed
frame and drops it, so decode such a stream with the software decoder. Host test
`test_mpeg4_gmc`.

An MPEG-2 picture has `ceil(h/16)` macroblock rows in a progressive sequence and `2*ceil(h/32)` in
an interlaced one (ISO/IEC 13818-2 6.3.3). The counts differ for 360 and 720 lines (23 against 24,
45 against 46).

VA carries no `progressive_sequence`, and FFmpeg and GStreamer create every context with
`VA_PROGRESSIVE`, so the backend takes the interlaced count for:

- a field picture;
- a frame with `progressive_frame` 0;
- a frame whose slices start in the extra row (soft telecine).

A slice that starts below the last row is refused before submission; the firmware would stop the
picture with CMD_FAILED. Host test `test_mpeg2_interlaced_rows`.

A stream's first frame can be an I field and a P field, which has no earlier frame to name: clients
send `VA_INVALID_SURFACE` or surface 0. The P field then reads its own frame's I field
alone. Any other MPEG-2 picture without a reference it needs is refused.

One submission holds at most `VIDEO_INFO.max_msgs` render messages (one per slice or MPEG-4 video
packet) and a command BO of `max_cmd_bytes`, of which the control words take 3/4. This kernel
reports 1024 messages and 512 KiB.

A 1080p picture of 300 slices (about 640 bytes of commands each) goes in one submission. The
kernel's 16-envelope feed window normally keeps its next slices queued, so the firmware does not
save the context in the middle of it; an interim reply serviced late can still let it save and
restore there ([context save and
restore](../../hardware/video-firmware.md#context-save-and-restore)).

A picture with more slices than the limits goes in several submissions, split between slices: only
the first carries `FIRST_SLICE`, and the firmware restores the context's decoder state before a
later one's first slice, as after another context's job.

Every submission is built once before the first is sent, so a refusal anywhere in the picture (an
unknown H.264 reference in a late slice, say) leaves the picture unsubmitted, as for one submission.
The picture's bitstream stays in one ring slot.

The kernel replaces the surface's syncobj fence at each submission, so each earlier submission's
fence moves into a syncobj of its own on the surface (through a sync file). They are not merged: a
sync-file merge keeps one fence per scheduler context, and every MSVDX job of a file shares one, so
a failed part still running at the merge would be lost.

`vaSyncSurface` waits for the last submission's fence, then reads each earlier one's error (the
queue finishes them in order), and reports any one's. One still running, another engine's, is waited
for too, within what is left of `vaSyncSurface2`'s timeout.

Several threads may wait for one picture. The first whose wait ends settles it, and the others report
the same result. The surface keeps the result of the last settled picture (`settled_seq`,
`settled_failed`), so a waiter that returns when the surface already holds the next picture still
reports its own. If that result is gone too, or the surface was destroyed, a picture of several
submissions is reported as a decoding error: only its last fence is known.

Limit: the kernel looks up the fence when the wait request starts, after the driver has let go of its
lock. If another thread sends the surface's next picture in between, the waiter waits for that one,
and reports it unless its own was settled. A client that syncs a surface before it decodes into it
again never gets there.

A picture that stops after some of its submissions (a later submit failing, or an earlier fence that
cannot be kept) is reported by `vaEndPicture` and again by `vaSyncSurface` as a decoding error.

So is one whose first submission fails while the surface still holds an earlier, unsynced picture:
`vaSyncSurface` waits for that picture's fence and then reports the refused one, whatever the
earlier one's outcome.

`picture_splits` counts the extra submissions.

A picture takes up to 1024 slice parameter buffers and the backend keeps up to 4096 VA buffers: one
parameter and one data buffer per slice, as FFmpeg sends them, for x264 `slice-max-size` streams
with 294 slices in a 1080p picture. Host test `test_h264_many_slices`.

An MPEG-4 VOP whose video packets (one slice element) exceed one submission still returns
`VA_STATUS_ERROR_ALLOCATION_FAILED`.

MSVDX names an H.264 reference by its DPB slot: in the list words, the inverse list-0 table, the
field order counts and reference bases of a picture, and in the co-located store each picture leaves
for later temporal direct B pictures.

Each context keeps a slot map. A surface keeps its slot while it stays in `ReferenceFrames`,
whatever its position there (FFmpeg puts the newest reference first), and a new reference takes the
lowest free slot.

A slot taken from the position would move under the co-located store and break every temporal direct
B picture. The host test `test_h264_stable_dpb_slots` checks the map.

An H.264 picture returns `VA_STATUS_ERROR_INVALID_SURFACE` before submission when its
`ReferenceFrames` names a surface that is not live or not of the target's stride and height, or when
an active `RefPicList0`/`RefPicList1` entry names a surface outside that DPB, the current picture
included: a second field that reads its frame's first field has the frame in `ReferenceFrames`.
MSVDX would otherwise predict from an unset DPB entry. The refusal is counted in `refused_op` and in
the context's `unknown_refs`.

An active entry that names no picture (FFmpeg's missing reference) is decoded with the entry unset
and counted in `missing_refs`, once per slice and entry however often the picture is built.

Either case writes one `poulsback: va:` line to stderr per context, at most every 10 s.

### Command and codec-state storage

The validator repacks the streams into a 512 KiB kernel-only command range at
`POULSBACK_VM_MSVDX_CMD_VA`. The hardware reads that copy. Each of two decoder directory
sets has its own page directory, command pages and page table. The kernel prepares the
unbound set with the listed BOs and the selected state page, then binds it and publishes
render messages under the IRQ lock after the final READY check.

Until its release each queued job keeps its own copy of the repacked commands, its messages and
its buffer list. A file's queued jobs may hold 4 MiB of these copies, seven jobs of the largest
size: a submission past that waits, interruptibly, until the file's earlier jobs are released
(a signal restarts the ioctl; a HOLD ends the wait with `EIO`), and a file with nothing queued
always queues one job.

A job of another DRM file than the job before it, or the first job after load, reload or resume,
clears the shared RENDEC pages. Each page is admitted while READY. A page whose clear has been
admitted may finish after a loss decision.

Then the RENDEC's registers are programmed again, which starts the ring over. On a chip whose record
has `rendec_at_load` they stay as the load left them, and the ring goes on where the last job ended.
On Cedarview only the reset starts both ends of the ring over (inferred: programmed a second time, it
returned no token to the back end, and the picture never ended). Files that take turns decode there
with the ring left running, for more data than the RENDEC's two buffers hold together (2 MiB and
512 KiB), estimated from the size of the streams; how far each was filled is not measured.

A separate READY check under the IRQ lock gates the clock and RENDEC register writes. The old
directory stays bound if HOLD wins before the new bind. The old address-space reference can drop
after the bind invalidates the prior translations.

The kernel allocates a zeroed 4 KiB state page per `(DRM file, context_id)` and takes a reference
for each job. A change of that pair, or of the codec between two jobs of one pair, gets a new
nonzero hardware context tag.

The firmware's `CONDITIONAL_SKIP` skips a body only when the tag matches the last completed
job's, and VA gives a freed context slot's ID to the next context whatever its codec, so a codec
change must not keep the tag.

The tag also lets a slice skip what its context loaded last. H.264 and MPEG-2 slices put their VLC
register block and table upload under `CONDITIONAL_SKIP` with `SAME_CONTEXT`, as MPEG-4 does for
every slice and video packet (its table is the context's) and VC-1 for each slice after a
submission's first (its selection changes with the picture), so the firmware loads them once until
another context's job, a codec change or a reload runs.

That saves an MPEG-2 picture a table transfer per slice, and with them some of the memory traffic
behind [bit 26](../../hardware/memory-bus.md#msvdx-bit-26-mtx-command-timeout).

Scaling lists are never skipped: every H.264 slice sends its own, and one of a profile without them
sends flat ones. The engine keeps the last lists it was sent, whichever clip they belong to, and the
flat-lists bit of the sequence register does not undo them: on GMA 500 and GMA 600 a Main clip after
or beside a High one with lists of its own decoded wrong from the first picture. With flat lists in
its own slices it is bit-exact there on both. Host test `test_h264_scaling_lists`.

The selected page is mapped at `POULSBACK_VM_MSVDX_STATE_VA`. Every H.264, VC-1 and MPEG-4 slice
carries a header with both descriptor addresses, neither of them 0. The validator repacks the one-link
LLDMA state transfers to that page and holds each to its direction and exact size: 0x198 bytes for
H.264, 12 for VC-1 and 0x440 for MPEG-4. Host test `test_state_transfers`.

SAVE writes decoder state into the page (direction 1). RESTORE reads the page back to the decoder
(direction 0). H.264 and VC-1 preload transfers use the MTX core DMA port. MPEG-4 front-end state
uses VEC RAM.

The file owns its state page, and queued or retained pictures keep their own references. [State
descriptor contract](protocol.md#picture-and-owner-contract).

### Row strides

A decode surface is linear NV12. Its row stride is the smallest of 512, 1024, 2048 and 4096
bytes that holds the 16-aligned width, and the operating mode names that stride's `ROW_STRIDE`
code. The chroma plane starts after the 32-aligned rows, so an interlaced or MBAFF picture's
last macroblock pair fits (720 lines take 736). Surfaces, `vaCreateImage` images and exported
planes share that layout.

On Oak Trail the kernel also offers a 1280-byte stride (`ROW_STRIDE` mode 2,
`POULSBACK_VIDEO_CAP_STRIDE_1280`), and the validator accepts it. VA does not use it. At that
stride the GMA 600 decoder predicts the last macroblock column of an H.264 MBAFF picture
wrongly ([HW-MSVDX-009](../../re/register.md#hw-msvdx-009)); a 1280-wide surface therefore takes
2048 bytes per row on every chip.

- **What goes wrong at 1280.** The right-hand macroblock column of an MBAFF picture (and the one
  before it in P pictures) gets wrong chroma blocks and wrong luma lines, and every picture that
  refers back to it carries the damage on.
- **How we know.** Measured on one GMA 600 machine with a 1280x720 MBAFF stream: every frame
  differs from the software decode at 1280 and matches it at 2048.
  [Intel's MSVDX image](../../re/sources.md#vendor-msvdx-firmware), measured the same
  way, matched ours frame for frame at each stride, so the decoder hardware, not our firmware,
  behaves this way. No other stream showed the fault, but none of them shows that stride safe
  either.
- **What it costs.** A 720p surface takes 2.2 MiB instead of 1.4 MiB. Decoding 720p H.264 takes
  slightly longer, and reading every frame back on the CPU more so.

### Codec switches

The driver reloads the firmware before a non-H.264 job that follows H.264 MBAFF, and before VC-1
after MPEG-4 Part 2 (`switch_reloads` in debugfs, about 15 ms). Without the reload:

- **After MBAFF:** the first MPEG-4 picture could fail (measured on one GMA 500 machine).
- **After MPEG-4:** VC-1 Advanced could decode some intra blocks incorrectly, with
  Poulsback's firmware and with Intel's (measured on one GMA 600 machine).

Both cases decoded correctly directly after a firmware load. Clearing the VEC's local RAM
(0x000 to 0x73f), writing CMDS 0x1018 or rewriting the VLR layout instead did not help.
Inferred: what MBAFF leaves is held in the engine or the firmware, as every address, size and mode
register is written per picture. Other codecs cannot set the MBAFF render flag.

In an interleaved MPEG-2/MPEG-4 test on one GMA 500 machine, the first skip-heavy MPEG-4 B-VOP
after MPEG-2 failed with CMD_FAILED and a firmware panic, both with an earlier build of
Poulsback's firmware and with Intel's MSVDX image. Another machine decoded the picture on the same MSVDX
identification. A reload before the job and delays up to 20 ms did not change the result. The
failure recovered with a video-only reset; the [recovery rules](#completion-recovery-and-hold)
govern which failures permit that reset.

### Completion, recovery and HOLD

The scheduler runs one decoder job at a time. A file's scheduler entity is flushed and finished
when the file closes, but its memory stays until the file's last pushed job is released: the
scheduler still completes the entity's idle signal after that job's `run_job` returns.

Each file state pins the module until its RCU free; an unload waits up to 3 s for the states of
closed files (a killed client's queued jobs are released by the scheduler's kill work after the
close) and otherwise keeps the decoder until reboot.

The IRQ handler acknowledges the MSVDX route before reading the unit's interrupt status. It reads
only complete reply envelopes within the sampled write index. A partially published reply leaves
the read index and fence unchanged.

The host asks for an intermediate COMPLETED at every eighth render envelope that is not the last,
and keeps at most 16 envelopes queued past the last acknowledged one. A matching intermediate reply
lets it feed more. The final matching reply and successful programmed-state check (S3) allow the
host to signal success.

On a matching CMD_FAILED, the host runs S3 first. If it succeeds, the kernel marks the decoder
for reset and transfers the picture's BOs, VM and state-page references to the decoder before
signalling the fences with `-EIO`. A failed S3 check puts the picture into terminal HOLD with its
resources retained.

A paired HW_PANIC can leave that reset pending only while no job is active and no later job has
reached hardware admission. An ioctl can already be queued. A panic reporting an expired DMA wait
enters HOLD even in that sequence, except after an MMU fault that already failed the picture.

**Resubmits.** Two failure classes are resubmitted instead. The first is INTERRUPT_STATUS bit
26 (`MTX_COMMAND_TIMEOUT`) alone. It is load-gated by a compositing desktop and most likely an
internal bus timeout under memory contention with SGX
([shared memory bus](../../hardware/memory-bus.md#msvdx-bit-26-mtx-command-timeout)). The resubmit
applies when all of these hold:

- the CMD_FAILED status is exactly `0x04000000`, and S3 passed;
- the job is MPEG-2, or an H.264, VC-1 or MPEG-4 job whose first envelope starts its picture
  (`FIRST_SLICE`).

    MPEG-2 jobs write no codec-state page, and they predict only from other surfaces or from the
    other field of their own frame, which they do not write.

    A picture-start job of the other codecs restores no slice state from before the job; the kernel
    saves the first 0x440 bytes of its codec-state page at the first launch and puts them back
    before each resubmit, because MPEG-4 restores its front end from the page at every picture and
    the failed attempt saved over it.

    A job that continues a split picture restores a save the failed attempt may have overwritten,
    so it is not resubmitted;

- the picture has been resubmitted fewer than twice (`VIDEO_RETRY_MAX`); a second resubmit waits 5
  ms (`VIDEO_RETRY_DELAY_US`);
- for its first resubmit, fewer than three jobs in a row needed one (`VIDEO_RETRY_STORM_RUN`); a job
  that completes at once ends the row.

The second is a VC-1 picture whose status has no other bits than 1, 2 and 12
(`MSVDX_IRQ_VC1_PASSING`): sound pictures [fail so](#vc-1-a-failed-picture-beside-3d) while the 3D
engine works. It too must pass S3 and start with its job, and it must not have been resubmitted
before. Its row of three is counted apart from that of bit 26. A damaged picture can end with the same
words; it is then decoded twice, with one more reset, before it fails. When the second try of a sound
or damaged picture ends by bit 26 instead, the first class's rule gives it the third and last try.

The limit of three holds for a row. A client that sends a good picture after each damaged VC-1 picture
gets a resubmit, and so two resets, for every damaged one. Each picture stays bounded by its tries and
its job timeout, and other clients keep their turns.

The kernel then takes the picture off the unit before the HW_PANIC behind it is read; an active job
at that panic would be HOLD. The picture keeps its own references and its fences stay unsignalled;
the one-credit scheduler runs no other job meanwhile.

When the panic names `CTRL_E_DECODE` with the same status, a work item runs the pending reset and
feeds the whole picture again from its first envelope, with a new hardware fence and a RENDEC wipe.

Userspace sees only the final outcome: success, or `-EIO` from the plain failure path. That path is
also taken for:

- a failure past the last resubmit;
- any other panic or status;
- a storm;
- a CMD_FAILED whose panic never arrives (the job timeout then fails it).

A HOLD while the resubmit is pending keeps the picture held. The system-sleep quiesce runs a
pending resubmit before it waits for the active job.

The `poulsback_video` debugfs file and the [metrics](../kernel/diagnostics.md#run-metrics) (as
`video.` keys) count:

- `retries` (each resubmit);
- `retry_ok` and `retry_failed` (pictures);
- `retry_storms`;
- `retry_again` (resubmits after a picture's first).

They also keep each resubmitted picture's cost, from its last CMD_FAILED to its end, as
`retry_us_max` and `retry_us_sum`. `retries` less `retry_again`, `retry_ok` and `retry_failed` is
the number pending or held by a HOLD.

The job's 2 s timeout covers every attempt, so a replay still running at that deadline is a job
timeout and HOLD.

The panic line ends `reset and resubmit the picture (codec=...)`. Each resubmitted picture logs one
rate-limited `MSVDX resubmit` line when its last replay ends, with the fences of the last failed
attempt and of the last replay, the
outcome, the cost and its reset-and-feed part, the attempt (2 for the first resubmit, 3 for the
second) and the codec.

A job rejected before its hardware use can release its own references normally when it has no
retained custody.

A reload checks for HOLD under the IRQ lock before masking the unit's interrupts. It closes and
drains the display-controller IRQ route, services pending status, and checks the programmed state
while firmware is running. A HOLD found there bars the reset. A failure or decode-error panic of
the old firmware serviced there asks for no second reset: the reset replaces that firmware, and
the job that took the reset runs on the new image.

An admitted reset pauses the MSVDX MMU and waits up to 1 ms for its outstanding reads, then
checks that the MTX and DMA writers stopped, pauses again and waits up to 1 ms more before the
soft reset ([reset order](../../hardware/video-firmware.md#failures-and-safety)). Each wait logs
any remainder and the reset continues, but on a chip whose record has `reset_pulse`, where it is HOLD. That read-drain warning is distinct from failure to stop a
writer, which enters HOLD.

Suspend also checks for HOLD after draining the route and before stopping writers or powering
off. A successful checked reset or suspension releases non-HOLD retained owners after the writers
stop and advances `reset_gen`. This includes the checked suspension used by successful unmap.

From the power-off request on, the kernel touches no decoder register: an Oak Trail island whose
request failed may be off or on, and the decoder enters HOLD without the usual interrupt mask. Host
test `test_power_off_failure`.

An MMU fault of the running job on a page its bound directory maps fails that job and resets
before the next one ([MMU fault reset](../../hardware/video-firmware.md#failures-and-safety)); a
repeat within 16 jobs does not. Any other MMU fault, a timeout of an active job or an otherwise
unknown outcome enters HOLD. A stale timeout for an already completed picture does not create a new
HOLD.

The interrupt service clears the reply's status bit and then reads the status again for a fault. By
its documentation the display controller latches an edge of the unit's output, and a fault that
rises while the reply's bit is still set raises none: without the second read the unit would run on
with its MMU faulted until the job timeout. Host test `test_fault_during_reply`.

The first job after a bit-26 reset sometimes faults on its first command fetch (the mapped command
page) with no MSVDX interrupt reaching the display controller.

A job timeout of the job the unit runs (the active one, or a picture whose CMD_FAILED came without
its HW_PANIC) therefore dumps the unit's state, then services an MSVDX status pending without an
interrupt as the interrupt handler would, and logs `pending without an interrupt; serviced` with
the `irq_missed` count.

A serviced fault fails that picture and resets before the next job; only a job still running after
the service is a timeout. A stale timeout services nothing.

A job that ended inside its timeout goes back to the scheduler, which is woken to free it: at once,
or when the end of a suspend restarts it. At an unload the driver frees it. The next timeout then
belongs to the job that runs, not to the finished one.

The faulted unit's reads also hold the shared memory bus, and SGX can time out as well ("GPU lost")
before the 2 s, while a fault serviced within milliseconds leaves both engines running ([shared
memory bus](../../hardware/memory-bus.md)).

So the first job after a reset for a failed picture is watched: every 4 ms until the unit's first
reply for it, `INTERRUPT_STATUS` is read and anything enabled that is pending is serviced as the
handler would, counted in `irq_missed`, with `fault serviced by the post-reset watch` logged for a
fault.

A reply the interrupt delivers ends the watch too, and other jobs are not polled; the watch stops
after 500 polls, about the 2 s job timeout.

The decoder keeps its hardware and active or previously retained picture resources. It holds the
current address space and any old space still tracked during a switch, then fails the affected
fences. Those spaces keep their mappings and page-table contents.

This is a decoder HOLD and leaves unrelated SGX address spaces available. The module stays
pinned, suspend and shared shutdown teardown refuse, and these owners remain held until reboot.
See [resource lifetime](../../architecture/lifetime.md#completion-loss-and-reuse) and the [PCI
shutdown policy](../kernel/execution.md#reboot-and-power-off).

### Reading decoded surfaces

Decoded surfaces live in write-combined (WC) BOs, which the display and the 3D core read without a
cache flush. The CPU reads them uncached and slowly
([reading GPU memory](../kernel/memory.md#reading-gpu-memory-on-atom)), so the backend first asks
the 2D core for a [staged read](#staged-reads-through-the-2d-core). Its CPU route is:

- **`vaGetImage`** copies the requested box with aligned 16-byte loads, which are
  fast on every CPU here.
- **A read-only map of a derived image** (`vaMapBuffer2` with `VA_MAPBUFFER_FLAG_READ` alone)
  returns a snapshot on GMA 500: a CPU copy of the image's rows, read the same way at each such
  map (the bytes past the image's width are undefined). A consumer's own copy out of WC memory
  often uses `rep movs`, which is slow on the Atom Z5xx.

    On GMA 600 the map returns the surface's own pages, as the Atom Z670's `rep movs` reads them as
    fast as 16-byte loads do ([measured](../kernel/memory.md#reading-gpu-memory-on-atom)). The Atom E6xx
    is treated alike, without a measurement of its own.

- **Every other map of a derived image** (`vaMapBuffer`, or `vaMapBuffer2` with `WRITE`) and every
  export gives the surface's own pages on every chip.

These reads run with the driver's lock dropped, so another thread's decode or presentation does not
wait for them. The read holds a reference on the surface's BO, and the image's buffer stays until
the read ends: a `vaDestroyImage` meanwhile frees it then, and a read-only map whose image is
destroyed meanwhile fails. A `vaGetImage` into a derived image writes a surface: its staged read
drops the lock too, but the check of that surface and the CPU's copy into it run under one hold of
the lock.

One snapshot of a buffer is taken at a time; two `vaGetImage` calls into one image are the client's
race.

While a `vaGetImage` reads a surface shown on the overlay, a decode into that surface waits for the
plane instead of moving to a new BO at once.

Players create or derive an image per frame, and 32-bit glibc maps an allocation of that size
afresh each time. So the driver keeps the largest memory of a destroyed image or snapshot for the
next one, until `vaTerminate`. `POULSBACK_TRACE` reports the time of each `vaGetImage` and derived
map (read-only and direct).

#### Staged reads through the 2D core

- **What.** Before reading WC pages, `vaGetImage` and a read-only map of a derived image ask the
  2D core to copy the rows into a write-back (snooped) BO, the stage, and the CPU reads that. The
  2D core reaches a surface through its 2D view ([2D views](../kernel/memory.md#2d-views)), made
  on the first staged read of the surface.

    One `SUBMIT_2D` on the driver's 2D context carries two GXcopy rectangles (luma, then chroma)
    as ARGB8888 pixels, the box's x and width rounded out to 4 bytes; the read waits on its
    out-syncobj with the driver's lock dropped.

    A read-only derived map returns the stage itself on every chip; `vaGetImage` copies its box
    out of the stage. A buffer keeps its stage across maps, and a destroyed buffer parks it as the
    driver's one spare.

- **Why.** The 2D core reads the surface several times faster than the CPU does, its writes into
  snooped memory need no flush, and the CPU then reads cached memory. Surfaces stay GENERAL BOs.
  Without a 2D core there are no views and no stages, and [surfaces are images](#surfaces).
  The view shares the surface's reservation, so the copy orders after the decode that writes it.
- **Outcomes.**

    | Case | Result |
    | --- | --- |
    | Capacity or an interruption before submission (`ENOSPC`, `ENOMEM`, `EINTR`, `EAGAIN`), or another file's view of the surface (`EBUSY`) | This read takes the CPU route; staging stays on |
    | A retained surface (MSVDX may still write it) | The CPU route |
    | Any other refusal before submission, no view feature, no 2D context | The CPU route; staging off for the driver |
    | A GPU [without a 2D core](../../architecture/gpu-cores.md#without-a-2d-core), which `GPU_INFO` tells when the display is opened | The CPU route, and nothing of the 2D core is asked for |
    | A failure after submission (the wait's error or time-out, or `EFAULT`) | The CPU route; staging off; that stage is never read or reused again, and stays mapped for an earlier map of its buffer until the buffer ends |

    For a map, the CPU route is the snapshot on GMA 500 and the surface's own pages on GMA 600.
    `POULSBACK_VA_READBACK=cpu` turns staging off. `POULSBACK_TRACE` counts staged reads,
    refusals and failures and reports the copy's time ("2D read copy").

- **What it gains.** Measured on Poulsbo and Oak Trail with GStreamer, FFmpeg and mpv: less CPU time at 720p
  (level in one GStreamer setup), and more frames or a shorter run at 1080p. The exception is 720p
  playback on GMA 500, where GStreamer shows up to 3 % fewer frames (cause not measured).
- **What it costs.** One stage, a surface's size of write-back memory, per buffer with a read-only
  derived map, and one spare; one 2D view per surface read (page-table entries only); one SGX
  context per driver.

### Zero-copy playback on X11

A player using `vaPutSurface` can show eligible decoded surfaces on the overlay without a
copy or 3D draw. On Debian 12 that path is available through GStreamer's
`vaapisink`. gstreamer-vaapi uses only the VA drivers on its built-in list and refuses this one
unless `GST_VAAPI_ALL_DRIVERS=1` is set; no package sets it. Name `vaapisink` explicitly, and
either let `playbin` build the pipeline:

```sh
GST_VAAPI_ALL_DRIVERS=1 gst-play-1.0 --videosink=vaapisink /path/to/clip.mp4
```

```sh
GST_VAAPI_ALL_DRIVERS=1 gst-launch-1.0 playbin uri=file:///path/to/clip.mp4 video-sink=vaapisink
```

or write it with a `queue` between the decoder and `vaapisink`:

```sh
GST_VAAPI_ALL_DRIVERS=1 gst-launch-1.0 filesrc location=/path/to/clip.mp4 ! qtdemux name=d \
    d.video_0 ! queue ! h264parse ! vaapih264dec ! \
    queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 ! vaapisink \
    d.audio_0 ! queue ! decodebin ! audioconvert ! audioresample ! autoaudiosink
```

The queue is there for the decoder's QoS. Without it the decoder and the sink share one streaming
thread, so the sink's wait for each frame's time and the decode of the next frame take turns.

An H.264 decoder that reorders B-frames hands its frames out in pairs after a long decode, and
the second of a pair reaches the sink with almost no slack: a render a fraction of a millisecond
late makes the sink report lateness, and GStreamer's video decoder drops the next frame to catch
up. The queue gives the sink its own thread, so decoding goes on while the sink waits.

`playbin` puts the same three-buffer queue before every video sink.

The backend uses the 3D path for:

- a window transformed by scaling the plane cannot do;
- a translucent window (`_NET_WM_WINDOW_OPACITY` below opaque); once the driver has read
  that, its puts do not wait for the decode first, also when the property is due to be read again;
- a second window of the same X connection while the plane shows the first;
- a window across two outputs, or on a cloned output;
- interlaced output (`VA_TOP_FIELD`, `VA_BOTTOM_FIELD`), clip rectangles and odd crops.

The 3D path can return a presentation error, including when drawing fails or the
X server rejects the Present request.

A depth-24 window that a compositing window manager redirects keeps the plane: the X server
paints the plane's colour key through the window into its pixmap, the compositor copies it to the
screen with the rest of the window, and the plane shows the video wherever the key arrives (the
[overlay adaptor's key pass-through](../mesa/x-rendering.md#overlay-adaptor)).

While only the plane changes, the compositor has nothing to copy per frame. A compositor that
blends or scales the window (opacity, dimming, previews, zoom) shows key-coloured pixels there
instead.

A BT.709 source (most HD video) is converted as BT.709 on both paths: by the plane, whose
`COLOR_ENCODING` offers BT.709 ([HW-OVL-005](../../re/register.md#display-overlay);
under a kernel without it the plane shows the frame as BT.601, with a slight colour shift,
counted in the Xorg log), and by the 3D draw.

With `POULSBACK_TRACE=1` the player's stderr gets one `poulsback trace: vaPutSurface` line at
exit and a second line:

- **First line:** the frames on the overlay, the frames on the 3D path by reason and the release
  waits.
- **Second line:** the time each VA entry point took, `PutSurface` split into its decode wait,
  the `XvPutImage` round trip, the wait for another thread's put, the 3D slot waits, the other X
  round trips and the rest ([diagnostics](../../development/diagnostics.md)).

With the same variable each display also prints a `poulsback trace: VA pictures` line at
`vaTerminate`. It holds the pictures submitted and the H.264 reference counts of its contexts,
refused pictures and list entries without a picture. A `poulsback trace: VA refusals` line counts
the refused requests by reason, the command buffer's growths, the submissions after a picture's
first and the video processing jobs.

### Zero-copy playback on Wayland

Weston 10's DRM backend can put an eligible fullscreen client's dma-buf on the overlay plane on
Poulsbo and Oak Trail, subject to buffer and plane requirements ([Wayland
desktop](../mesa/wayland.md#wayland-desktop)). When it takes this path, `vaapisink` shows VA
surfaces with no copy or 3D draw.

wlroots 0.15 (Debian 12's sway and labwc) never uses overlay planes. It composites video or scans
out an eligible buffer from the primary plane.

Run Weston with kiosk-shell, which makes the player's toplevel fullscreen, and the player in its
session with a plain `vaapisink`:

```sh
weston --backend=drm-backend.so --shell=kiosk-shell.so
```

```sh
GST_VAAPI_ALL_DRIVERS=1 gst-launch-1.0 filesrc location=/path/to/clip.mp4 ! qtdemux ! \
    h264parse ! vaapih264dec ! queue max-size-buffers=3 max-size-bytes=0 max-size-time=0 ! \
    vaapisink
```

Do not set `fullscreen=true`: gstreamer-vaapi 1.22 then asks for fullscreen before its
xdg-shell toplevel exists and crashes; kiosk-shell or another fullscreen shell sizes the window
instead. Weston may set its own mode at its first commit, also on an output the console lit.
[Display](../kernel/display.md) describes that mode-set boundary.

### Known decode limits

Each limit below has the same parts: what you see, when it happens, why, how we know, what the
driver does, and what you can do. **Measured** means a decode on a GMA 500 machine, compared frame
by frame with FFmpeg's software decoder. **Inferred** means a reading of other drivers or a model
that has not been run on a device. None of these limits hangs the decoder or the desktop, and none
reports an error to the player unless the section says so.

#### H.264: narrower than 80 pixels

*What you see.* Nothing: the player decodes the film in software. Only thumbnails and test clips are
this small.

*When it happens.* The coded picture has fewer than five macroblocks in a row.

*Why.* In rows of two to four macroblocks the first macroblock of a later row comes out wrong, by up
to 157 of 255, from the first I picture on. The cause is not known.

*How we know.* **Measured** on GMA 500, GMA 600 and Tunnel Creek, every run: 32x32, 48x48 and 64x48 are
wrong, and 80, 96 and 128 pixels by 48 are exact. 16x16 is exact, too; the driver refuses it with the
rest, since one macroblock in a row is no size of a film. Pictures higher than 48 were not measured at
these widths, so the driver refuses those by their width alone.

*What the driver does.* `vaQuerySurfaceAttributes` lists 80 as the smallest width of an H.264 config,
and `vaCreateContext` refuses less with `VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED`. A shown width of
65 to 79 is accepted there, since its coded picture has five macroblocks in a row. A picture narrower
than its own context is not refused. The other codecs start at 16 pixels.

*What you can do.* Use a player with a fallback, or decode in software.

#### H.264: a vector far above the picture

*What you see.* A small patch of slightly wrong pixels, a few levels off: the lower half of one
16x16 block, then the blocks after it along the same row and the edge of the row below. It can sit
anywhere in the picture below the top 256 lines. The patch stays until the next picture that does
not refer back to the damaged one.

*When it happens.* A 16x16 partition has a vertical motion vector below about -256 lines and
its reference block starts above the top row of the picture. H.264 allows vectors that long
only from level 3.1 up, which mostly means 720p and larger streams, and an encoder uses them
only where its motion search reaches far up.

Blocks that start above row 0 with a smaller vector decode correctly, and so do long vectors
whose block stays inside the picture.

*Why.* In plain words: when the decoder fetches a reference block that starts above the picture, it
must repeat row 0 for the missing rows. For such a far vector it can repeat row 0 for the whole
lower half too.

The rule as far as it is known: luma rows 8-15 (and chroma rows 4-7) of the partition are predicted
as if every reference row were row 0, when the lower half's reference rows, with the interpolation
filter's two extra rows, start at or above row 0.

Intra prediction then carries the wrong pixels into the next macroblocks of the slice, and
deblocking into the row below.

In a 720p test clip the decoder also keeps those wrong rows in its motion-compensation cache: later
macroblocks that read the same reference area get them again.

*How we know.*

- Measured: Intel's MSVDX image ([how it was used](../../re/sources.md#vendor-msvdx-firmware)),
  which the driver does not load, decodes the 720p and 1080p test clips identically, md5 per
  frame and a full-frame dump of the wrong 1080p frames.
- Measured: all nine `MC_CACHE_CONFIGURATION` layouts we tried, `0/0` to `144/8`, give the
  same output at the same speed.
- Model: a software decoder with the rule above reproduces the wrong frames of the 1080p test clip
  bit-exactly. It is
  not a complete rule: in a 720p clip some blocks with the same geometry decode correctly, so the
  decoder's cache state is involved too.
- Inferred: our command packets match the other drivers for this hardware field for field.

*What the driver does.* Nothing: the vectors come from the bitstream, which the hardware
parses itself, and the driver sends no per-partition field. The fetch happens inside the
decoder. We treat it as a hardware erratum.

*What you can do.* Nothing is needed for normal viewing: the error is a few levels and lasts
a fraction of a second. For a bit-exact decode of an affected file, decode it in software:

```sh
mpv --hwdec=no FILE
```

#### VC-1 Main profile: B pictures and loop-filter edges

*What you see.* Some pictures differ slightly from the specification. Most differ by 1 or 2 levels
on a few dozen pixels, which is invisible. Some B pictures have a block that is clearly wrong, a
brief flicker. P and I pictures carry only the small differences, and B pictures are not
references, so nothing builds up.

*When it happens.* Windows Media Video 9 and VC-1 Main profile streams with B pictures and
the loop filter on. Simple profile (no B pictures)
and Advanced profile decode exactly.

*Why.* In plain words: the decoder works out some details of Main-profile pictures itself from
its own macroblock parse, and in three cases it works them out differently from the
specification. The exact rules:

- P pictures, loop filter: on the vertical edge between luma blocks 2 and 3, the decoder takes
  the left side's coded-subblock flags from block 1.
- P pictures, loop filter: a 4x4-transform block with any coded subblock counts as fully
  coded.
- B pictures, direct mode: the co-located anchor vector is clamped as if a macroblock were half
  its size. This matters only where the anchor points well outside the picture.

*How we know.*

- Measured: Intel's MSVDX image decodes our 360p, 720p and 1080p test clips identically, md5 per
  frame.
- Model: a software decoder with the three rules leaves 7 of the 110 frames of a 360p clip
  different, against 55 without them.
- Measured: B pictures deblocked with the I-picture rule match the device exactly when they
  start from the device's own reference pictures, so the B-picture loop filter is not involved.
- Inferred: the Windows driver's bitstream (VLD) path programs the same fields as ours, with no
  Main-profile or B-picture workaround (static reading of its user-mode drivers).

*What the driver does and cannot do.* The loop-filter bit, PQUANT and the range-reduction bits
are passed through, and the pullback limits are `64*mb_count - 4`, which covers the whole
picture. None of the three rules depends on a field the driver sets.

The Windows driver also has a motion-compensation-only path, which Windows Media Player uses.
There the player's own software decoder parses the bitstream, works out the edges and vectors,
and hands them to the hardware, so the hardware never derives them.

That route would avoid the errors, but it needs a second, host-side VC-1 parser and another
hardware mode. Refusing these streams would be worse: above 360p the Atom cannot decode them in
software in real time.

*What you can do.* Nothing is needed for normal viewing. For a bit-exact decode at 360p, decode
in software:

```sh
mpv --hwdec=no FILE
```

#### VC-1: a failed picture beside 3D

Status: open. The cause is not known. The kernel decodes such a picture a second time, which worked
every time it was measured.

*What you see.* Now and then one VC-1 picture fails to decode. The kernel log shows
`MSVDX CMD_FAILED` and `MSVDX firmware panic reason=9`. When the second try decodes, that is all.
When it fails too, the picture is damaged; most players show what its surface holds. So are the
pictures that predict from it, up to the next I picture. A player that stops on a decode error,
such as `ffmpeg -hwaccel vaapi`, stops there.

*When it happens.* On GMA 500, with Main and Advanced profile clips, SD and HD, progressive and
interlaced.

- **In a window, a film of 1280x720 at 24 pictures a second drawn through GL:** on all three GMA 500
  machines, in every run, between 1 and 34 of 96 first tries. Nearly all are B pictures, and seldom two
  pictures in a row.
- **The same film over the whole screen:** no failure.
- **Decoding alone:** one machine (Atom Z530, deep CPU idle states on) failed at its full 1.6 GHz
  between about one picture in 600 and one in 7,000. A second one failed once; a third GMA 500
  machine and one GMA 600 machine have not failed (11,840 pictures each).

The failing picture is a different one each time.

*Why.* Unknown. The decoder reports an error in a valid stream (interrupt status `0x4`, `0x2` or
`0x1000`), and the firmware stops with a decode error.

The VC-1 state the VA driver keeps belongs to the context: it sends the VLC tables again for
every submission, zeroes the auxiliary buffer when it creates the context and writes the whole
bitplane buffer again for every picture.
Earlier decodes can therefore reach a VC-1 picture only through state the whole device shares,
such as what the decoder and its firmware keep between jobs.

In a window, the failures of a run lie at one moment of the 41.7 ms from one picture to the next, most
of them within half a millisecond, so the best lead is what the 3D and 2D engines do at that moment.
For decoding alone it is the CPU's deep idle states (C2 and deeper), but the second machine's one
failure happened with them off. Neither is proven.

*How we know.*

- Measured with the film in a window, 2,880 pictures on the three GMA 500 machines: 493 first tries
  failed, and the second try decoded every one of these pictures.
- Measured on the machine that fails most: no failure in about 6,000 pictures with the CPU limited
  to C1E, 3 in about 6,250 without the limit. Chance alone gives such a clean set about 1 time in 10
  to 1 in 20.
- Measured on the same machine with its CPU held at 800 MHz: 1 failure in about 51,000 pictures, in
  the first seconds of a run, while the CPU still ran at 1.6 GHz.
- Ruled out on it: bad memory (1,344 MiB tested, five patterns, three passes) and high buffer
  addresses (the decoder's buffers and page tables come from low memory).
- Measured: keeping the decoder's clocks on between jobs does not prevent it.
- Measured: no failure in about 16,100 H.264, MPEG-2 and MPEG-4 pictures on that machine.
- Measured: Intel's MSVDX image fails the same way: 2 failures in one run.
- Inferred: the VC-1 buffers the host writes (bitstream and bitplanes) use the same
  write-combined mapping and the same ring-slot wait as the other codecs.

*What the driver does.* It resets the decoder and [resubmits](#completion-recovery-and-hold) the
picture once; if the second try ends by [bit 26](#completion-recovery-and-hold), once more. When the
last try fails too, `vaSyncSurface` returns `VA_STATUS_ERROR_DECODING_ERROR`.

*What you can do.* Nothing is needed for normal viewing. For an exact decode, use software:

```sh
mpv --hwdec=no FILE
```

On these CPUs it keeps up in real time only at small sizes.

There is no proven way to avoid the failure in hardware. If you see it, please report the
board, the CPU and the kernel log lines.

#### MPEG-4 Part 2: global motion compensation with more than one warping point

*What you see.* The stream plays in software, not in hardware. A player without a software
fallback loses frames.

*When it happens.* MPEG-4 Advanced Simple streams whose VOL header declares global motion
compensation (GMC) with two or three warping points. Xvid's `-gmc` option produces them. One
warping point (pure translation) decodes in hardware.

*Why.* The decoder has one global motion vector per picture, and its warping-point count is
one bit, so it can only translate the whole picture. Zoom and rotation, which need two or
three points, cannot be programmed.

*How we know.* Measured: without the refusal, Xvid GMC clips decode visibly wrong. Inferred: the
register layout above, from the register definitions and the other drivers for this hardware.

*What the driver does.* This is a decision, not an erratum: the driver refuses every picture of
such a stream, from its first one, with `VA_STATUS_ERROR_DECODING_ERROR`
([MPEG-4 GMC](#submission-and-validation)). A player with a software fallback switches early:
mpv falls back after three failed frames in a row, at the start of the stream. With its default
`hwdec-codecs`, mpv decodes MPEG-4 Part 2 in software anyway.

*What you can do.* Use a player with a fallback, or decode in software. `ffmpeg -hwaccel vaapi`
has no fallback: it drops every refused frame, so leave `-hwaccel` out for these files.

#### MPEG-4 Part 2: video packets

*What you see.* The stream plays in software, not in hardware. A player without a software
fallback loses frames.

*When it happens.* MPEG-4 Advanced Simple streams whose pictures are split into video packets by
resync markers. Such a Simple-profile stream decodes in hardware, unless it breaks its profile with a
packetized B-VOP, which is refused as well.

*Why.* A B-VOP split into video packets once stopped the decoder. Advanced Simple streams can hold
B-VOPs, so the driver refuses one at its first packetized VOP.

*How we know.* One observation on a GMA 500 machine, with a firmware the driver no longer loads: the
decoder stopped without an error report, and only a reboot brought it back. No packetized B-VOP
has been tried with the built-in firmware, which may decode it.

*What the driver does.* It refuses the picture before submission with
`VA_STATUS_ERROR_DECODING_ERROR` ([submission](#submission-and-validation)).

*What would settle it.* An Advanced Simple clip with B-VOPs and resync markers, decoded on a board
with the refusal taken out.

*What you can do.* Use a player with a fallback, or decode in software.

#### MPEG-4 Part 2: interlaced B-VOPs

*What you see.* Moving parts of the picture tear and flicker in most B-VOPs. Single pixels are off by
up to 177 of 255. No error is reported.

*When it happens.* MPEG-4 Advanced Simple streams that are interlaced and have B-VOPs with
field-predicted macroblocks. Interlaced streams without B-VOPs decode correctly, and so did a clip
whose B-VOPs only use the field transform.

*Why.* The errors follow a rule. In a B-VOP the decoder predicts the bottom field's vector
from an old value: a macroblock that codes no bottom vector leaves the predictor as it was, where
ISO/IEC 14496-2 7.7.2.2 sets it anew after a frame-predicted one. In the top row and the last column
the predictor is the mean of the top and the bottom one if the macroblock to the left is
field-predicted. In some rows that begin with a field-predicted macroblock the decoder also loses that
macroblock's top vector, so the result changes from run to run.

It is most likely the decoder itself: the driver sends one set of parameters per picture and nothing
between the rows, and it never sees a vector.

*What is not known.* Direct mode where the co-located macroblock is field-predicted: most of these
macroblocks are wrong, the same way in every run, and no rule fits them. The driver supplies `TRB`,
`TRD` and the co-located buffer for this mode, so its own mistake is possible there. Nor is it proven
that no register changes the prediction.

*How we know.*

- Measured on a GMA 500 and a GMA 600 machine: one 320x240 clip, three runs each, ten B-VOPs compared
  whole with a software decode and with a model of the rule. With the lost top vectors counted in, the
  rule gives the decoded pixels, within 4 levels, for 1,182 of 1,204 field-predicted macroblocks and
  for all 1,745 others that are not in direct mode over fields. Of the 51 in that mode, 44 are wrong.
- Measured: the 22 exceptions all lie in the top row. Of 150 rows 14 had two results over the six
  runs, never a third.
- Inferred: the lost top vector is a matter of time inside the decoder. The part of the rule for the
  last column was found in these same pictures and not yet tried on another clip.

*What the driver does.* It decodes such streams and does not refuse them.

*What you can do.* Decode the file in software. With its default `hwdec-codecs`, mpv does so anyway.

#### H.264 without chroma

*What you see.* Not measured. A monochrome (4:0:0) H.264 stream may play with wrong colours: green, or
the colours an earlier picture left in the surface.

*Why.* The driver programs the decoder for luma only and does not touch the surface's chroma plane.
Whether the decoder writes that plane for such a picture is not known.

*What would settle it.* One 8-bit 4:0:0 High profile clip on a board, its chroma read back.

*What you can do.* If the colours are wrong, decode the file in software.

#### MPEG-4 Part 2: quantiser steps in B-VOPs

*What you see.* Not measured. In a B-VOP that changes its quantiser between macroblocks, the picture
may differ slightly from a software decode after a macroblock whose `dbquant` is -2.

*Why it is open.* The driver's VLC table gives that code (`10`) the symbol 4. As a 3-bit two's
complement number -2 is 6, as the symbol 2 is +2, so 6 may be the right one.

*What would settle it.* An Advanced Simple clip with B-VOPs and adaptive quantisation, compared frame
by frame with a software decoder.

#### Slices per picture

*What you see.* Nothing for H.264, VC-1 and MPEG-2: a picture with more slices than one
submission holds is split over several. An MPEG-4 Part 2 picture whose video packets do not
fit one submission fails with `VA_STATUS_ERROR_ALLOCATION_FAILED`, and the player falls back
to software or drops that picture.

*When it happens.* One submission holds up to 1024 slices or video packets and 512 KiB of
commands, about 600 slices of a 1080p picture at about 640 bytes of commands each. Streams cut into
small slices for network
transport, such as x264 `slice-max-size=1200` at 1080p (about 300 slices), fit in one.

*Why.* The kernel copies and checks every command before the decoder reads it, into a
fixed kernel-only window; the limit is that window's size.

*How we know.* Measured: a 1080p H.264 stream with 340 slices per picture decodes bit-exactly
in one submission per picture.

*What the driver does.* It splits H.264, VC-1 and MPEG-2 pictures between slices, as described
in [submission and validation](#submission-and-validation). An MPEG-4 video packet cannot be
split.

*What you can do.* Nothing for H.264, VC-1 and MPEG-2. For an MPEG-4 file that fails, decode in
software.

#### MPEG-2 macroblock rows: a note on other drivers

This is not a limit of these chips. Another driver lineage, for a later chip, writes
`BE_VERTICAL_SIZE_MINUS1` without the minus one and derives the last macroblock row
differently. Poulsback follows ISO/IEC 13818-2 6.3.3 ([MPEG-2 rows](#submission-and-validation))
and the measured output on Poulsbo and Lincroft. That lineage is not a reference for these
chips.

### Known presentation limits

- xfwm4 4.18 composites without vsync in a user's first session, although the X server offers
  Present, GLX and SYNC, and can tear there
  ([X11 desktops](../../using/playback.md#x11-desktops)). Its XRender compositor uses the EXA CPU path for
  window sources, and a fullscreen transition can cost a few frames at the start of playback.
- Weston's GL composition reached about 6 to 10 frames per second with the tested 1080p30 video
  that missed the overlay.
- On one GMA 600 machine, an overlay left bound to HDMI when its pipe stopped sometimes showed the
  key colour instead of video. After overlay use the driver can power-cycle the display island at
  the master's drop, which briefly blanks the screen. If bad status persists, it stops using
  the overlay and refuses it until the next drop (on Tunnel Creek, whose overlay nothing can reset,
  until the machine restarts), so playback can use the 3D path. If the
  display-island transition becomes uncertain, the driver holds display admission closed and
  keeps its owners. See [overlay recovery](../../hardware/display.md#oak-trail-overlay-recovery).

### Video processing (deinterlacing)

The driver's `VAProfileNone` offers `VAEntrypointVideoProc` with one filter,
`VAProcFilterDeinterlacing`, algorithm `VAProcDeinterlacingBob` (`src/va/va_vpp.c`), as
ffmpeg's `deinterlace_vaapi=mode=bob` uses it.

- **Pipeline.** NV12 in and out, no scaling: the output region is the input region's size at (0,
  0), and NULL regions are whole surfaces. The VideoProc config's surfaces are the decoder's (up
  to 1920x1088), so `vaapidecodebin` links its `vaapipostproc` for 720p and 1080p decodes and
  passes progressive video through without VPP work.

    Bob input is at most 720x576 (`VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED` above it with no GPU
    work, also reported in the pipeline caps of a pipeline with the filter): 1080i would draw
    exactly, but a frame costs more than a field period.

    A client that deinterlaces larger interlaced video through VideoProc (`vaapipostproc`,
    `vadeinterlace`, `deinterlace_vaapi`) gets that error at its first frame.

    A copy (no filter) takes any region up to the surface size. Bob and the copy share these
    limits:

    - The region's x and y are multiples of 4 (the texture base is in 4-byte units), at least 2x3
      pixels.
    - A width that is no multiple of 4 only as the output's whole width (the targets store pixel
      pairs, so the last pair lands in the row padding).
    - Strides are at most 2048 bytes.
    - Input and output colour standards must be equal (nothing is converted).

- **Bob.** Each call makes one frame from one field: `VA_DEINTERLACING_BOTTOM_FIELD` picks the
  field, `BOTTOM_FIELD_FIRST` only orders the client's calls. Two 3D jobs per frame, one per
  plane (`src/va/va_bob.c`): the plane's field rows are read as a view at twice the surface
  pitch, NEAREST, and written into an R8 (luma) or R8G8 (chroma) target over the output's plane.

    Rows of the field are copied; a row between two field rows is `(a + b + 1) >> 1` of them,
    exactly; the field's first and last rows repeat at the edges. Chroma rows are treated like
    their luma field (no siting correction).

- **Refused** (`VA_STATUS_ERROR_UNSUPPORTED_FILTER` or `_INVALID_PARAMETER`, counted in
  `refused_op`, no GPU work): other filters or algorithms, `ONE_FIELD`, `FMD_ENABLE`, a field
  bit without a filter, rotation, mirroring, blending, additional outputs, unequal colour
  standards, scaling. Input and output in one buffer are refused with
  `VA_STATUS_ERROR_INVALID_SURFACE`, counted too. Decode buffers on a VPP context are
  `VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE`.
- **Buffers.** A buffer destroyed after `vaRenderPicture` and before `vaEndPicture` (as
  gstreamer-vaapi does, on decode and VPP contexts alike) stays allocated until the picture ends;
  it can no longer be rendered or destroyed again.
- **Zero-copy presentation.** VideoProc outputs are ordinary NV12 surfaces:
  `vaExportSurfaceHandle` (`DRM_PRIME_2`, separate `R8`+`GR88` or composed `NV12`,
  `DRM_FORMAT_MOD_LINEAR`) exports the output BO with no CPU wait, and its `dma_resv` carries
  both bob passes' WRITE fences for an EGL/Mesa importer.

    On X11 `vaPutSurface`, `VA_TOP_FIELD` and `VA_BOTTOM_FIELD` (mutually exclusive, up to
    720x576) run the same two-pass SGX bob into a per-drawable scratch NV12 BO before the
    NV12-to-BGRX Present draw, ordered by implicit fences with no CPU wait; inputs above 720x576
    return `VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED`, and surface strides above 2048 bytes
    `VA_STATUS_ERROR_INVALID_PARAMETER`.

- **Sync and errors.** The output's syncobj takes the output BO's pending writes (its
  reservation's write fences, a fence array when other contexts write it too), so `vaSyncSurface`
  and CPU image reads wait for completion. A read-only export carries the reservation fences.

    A failure after luma submission waits for that pass to settle when the engine can still
    report its state.

    An input whose decode is already known to have failed (a sync of it reported the error, or its
    submission failed) returns `VA_STATUS_ERROR_DECODING_ERROR` before any VPP work. An input
    still being decoded only orders the draw: sync the input to learn that its decode failed.

    A failed VPP job marks its output failed.

    Both passes' geometry, texture words and programs are checked before submission. Each VPP
    context has its own engine and the draw runs with the driver lock released.

    When the import of the output's fence fails after both passes were queued, the passes are
    waited for before the output is marked failed, so a later CPU write of it (which then skips
    the wait) cannot race them. If that wait fails, the passes may still run: the engine is held
    and no writer touches the output, as after a HOLD.

    On an unknown SGX outcome the driver keeps reachable resources under the [SGX HOLD
    policy](../kernel/execution.md#the-loss), including after VA context destruction.

### VC-1 input contract

The VC-1 VLD backend supports the Simple, Main and Advanced profiles of
SMPTE ST 421:2013 within the following input limits.

Simple and Main sequence metadata sets `Reserved4` and `Reserved6` to one (Annex J.2, Table 263).
Standard variable-sized transforms include per-macroblock `TTMB` when `VSTRANSFORM` is enabled
and `TTMBF` is zero (§§7.1.1.40–41, 7.1.3.10 and 8.3.6.2).

VA-API carries the standard transform flags and compressed slice data. Its picture parameters
omit the original sequence flag that selects the legacy interpretation, so pre-standard WMV3
streams that require that interpretation are outside this input contract.

Simple and Main support full-resolution pictures when `MULTIRES` is set.
Nonzero `RESPIC` selects scaled macroblock geometry (ST 421:2013 §§7.1.1.10
and 8.1.1.3), which the driver refuses with `VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED`.

A P picture uses intensity compensation when `mv_mode` is `VAMvModeIntensityCompensation`, or, for
an interlaced frame picture, when `intensity_compensation` (the bitstream's `INTCOMP`) is set. The
flag counts for no other picture: a client may leave it set from an earlier one, and a field
or progressive picture that took it would read its reference through a (0, 0) pair, an inverting map.

A frame B picture applies the compensation of its backward anchor P to its forward
reference, as SMPTE ST 421 and FFmpeg do; after an I picture, a P picture without it or a
skipped P picture (an anchor without compensation), B pictures apply none. Host test
`test_vc1_intensity_comp`.

A new anchor of any kind (frame, field pair or skipped P) ends the compensation of the anchor before
it, because the parameters belong to the reference picture they were sent for (SMPTE ST 421). No
stream that shows the difference has been compared on a board. Host test `test_vc1_field_b_ic`.

A P field picture compensates the fields `intensity_compensation_field` names (SMPTE ST 421
Table 109).

- For both fields the second pair is `luma_scale2`/`luma_shift2` as given: (0, 0) is a legal
  pair (ST 421 10.3.8), never read as unset.
- For the bottom field alone the bitstream codes one pair. A client may pass it as the first pair with
  the second zero, or as the second: the driver takes the second pair unless
  it is zero.

A B field pair after a compensated P field anchor has two fields that need different settings.

- **First field.** It predicts forward from both fields of the forward anchor, so the driver
  compensates both through `MODE_CONFIG[1:0]` and VC1SLICE01, as for a P field picture.
  `PREV_INT_COMP` stays off: with it on, one field would be compensated twice.
- **Second field.** It predicts from the anchor field of its own polarity and from the first
  field of its own frame, and that first field must stay uncompensated. So the driver sets only
  the single `PREV_INT_COMP` field.

Measured on GMA 500 with one bottom-field-first stream: this split decodes its B field pair
bit-exactly. Host test `test_vc1_field_b_ic`.

Other combinations may not follow the standard, so their B fields can come out too bright or too
dark. No stream with them has been compared on a board:

- `BACK_INT_COMP` names a field of the backward anchor, but the driver fills it from the forward one,
  in both field orders. A backward anchor whose second field compensated its
  first is sent nothing.
- The second B field of a top-field-first pair never compensates the forward anchor's bottom field.
- A field that two P fields compensated one after the other gets only one of the two maps.

An interlaced fade in each field order, compared with a software decoder, would settle them.

Frame and field coding mixed around one compensated anchor is not covered. B pictures then use an
uncompensated reference, and the brightness of the parts they predict from it can be wrong, for:

- a frame B picture after a compensated P field anchor;
- a B field pair after a compensated frame P picture;
- a frame picture whose reference is a field pair that compensated its own first field.

How the fields' two pairs apply to a frame picture, and a frame's one pair to the second B field, is not
established: a stream with such a mix, compared with a software decoder, would show it.

#### VLC tables

The driver compiles each codebook into 16-bit VLC RAM entries, `op << 12 | width << 9 | value`. A
table's slot registers give its address and its first `op` and `width`.

| `op` | Name in `msvdx_vlc.h` | Meaning |
| --- | --- | --- |
| 0 | `DIRECT` | The next `width + 1` bits index a table `value` entries after this one. |
| 1, 2 | `CL1`, `CL0` | A run of up to `width + 1` ones (`CL1`) or zeros (`CL0`) indexes that table. |
| 3 | `INVALID` | No codeword starts this way. |
| 4 | `SYMBOL` | The symbol is `value`; the codeword used `width + 1` bits of this step. |
| 5, 6, 7 | `PACK_EVEN`, `PACK_ODD`, `PACK_EVEN_HI` | `width + 1` more bits are added to `2 * value`, plus 0, 1 or 0x400. |

A VC-1 picture loads 12 slots. A slot its syntax never reads repeats the CBPCY table.

| Slot | Codebook | Symbol |
| --- | --- | --- |
| 0 | CBPCY | The standard's index |
| 1, 2 | 4MVBP, 2MVBP | The block pattern |
| 3 | Motion vectors | The standard's index |
| 4 | Macroblock mode | Bits 1:0 vector type (0 1MV, 1 2MV field, 2 4MV, 3 4MV field), bit 2 intra, bit 3 CBP present, bit 4 field transform, bit 5 vector data present |
| 5 | TTMB | Transform type `<< 3`, macroblock level `<< 2`, sub-blocks in bits 1:0 |
| 6 | TTBLK | Transform type `<< 2`, sub-blocks in bits 1:0 |
| 7 | SUBBLKPAT | The standard's index |
| 8, 9 | AC, intra and inter | Twice the run/level index plus the sign; 508 is the escape |
| 10, 11 | DC, luma and chroma | The standard's index; 254 is the escape |

The transform types are 0 for 8x8, 1 for 8x4, 2 for 4x8 and 3 for 4x4. Sub-block bit 1 is the top or
left one, bit 0 the bottom or right one.

Three bits of the macroblock mode depend on more than their name says:

- Bit 5 is set only for 1MV. The 2MV and 4MV types always have it 0.
- An intra macroblock of a frame picture is bit 2 alone, so its bit 3 does not tell whether a CBP is
  present. In a field picture bit 3 tells it.
- In a frame picture, a field vector type without a CBP also has bit 4 set.

This describes what the driver's tables contain. Host test `test_msvdx_vlc.c` decodes them with a
software model of the same format, so it does not show how the decoder itself reads an entry.

#### VC-1 skipped pictures

A skipped picture repeats its forward picture, co-located parameters included. Later B pictures'
direct mode reads those, so it scales the older picture's vectors. SMPTE ST 421 (8.4.1, 10.7.1 and
10.8.1) sets them to zero: after motion, such a B picture can be wrong.
No stream that shows it has been compared on a board. The driver queues one 2D-core job for the
skipped picture and does not wait on the CPU:

- The planes are copied between the two surfaces' 2D views. The co-located parameters are
  copied as rows of 4,096 bytes between the two co-located BOs' views.
- The views share their parents' reservations, so the job runs after the forward picture's
  decode and after the target's earlier users.
- The target's fence is the job's. The forward picture's fences (its earlier parts' too) join
  the target's earlier-part fences, so a failed forward decode, or a forward picture that
  stopped part way, fails the skipped picture's `vaSyncSurface` with
  `VA_STATUS_ERROR_DECODING_ERROR`. A forward picture already known to have failed makes
  `vaEndPicture` return `VA_STATUS_ERROR_INVALID_SURFACE`.
- The target's earlier picture, if never synced, is synced before the copy: the 2D core is not
  ordered against MSVDX after a failed decode, and the copy's fence would otherwise replace that
  picture's error.
- Each co-located BO keeps one 2D view while it lives (the kernel allows one view per BO), so a
  run of skipped pictures stays on the 2D route.
- A job that may have been queued without its fence counts as a failed picture.

Without a 2D route the driver uses a counted CPU route ([CPU routes](../mesa/index.md#va-api)).
It waits for the source's prior GPU writers and the destination's prior readers and writers,
then copies out of write-combined memory with `memcpy` ([reading GPU
memory](../kernel/memory.md#reading-gpu-memory-on-atom)).

A 2D route is missing when the GPU has no 2D core (asked once, when the display is opened), when
there is no 2D context, a view cannot be made, or the 2D core cannot take the stride or size; once
the transport shows it has no views, 2D contexts or 2D submission, later skipped pictures go
straight to the CPU route.

The `POULSBACK_TRACE` line counts both routes. Clients finish external use of exported
surfaces before resubmitting them to VA-API. Host test `test_vc1_end_picture_e2e`.

## Ownership and error handling

An error fence wakes a client but can leave the decoder holding a failed picture. `VIDEO_INFO`
can report both `CAP_RETAINED` and `CAP_WEDGED` if HOLD follows retention. With `CAP_RETAINED`
alone, a later checked reset or suspension can release the owners; a changed `reset_gen` witnesses
that release.

At a failed fence the VA backend asks `VIDEO_INFO`: `CAP_WEDGED`, or no answer, keeps the surface
busy for good; a unit that is not ready or reports `CAP_RETAINED` makes the surface wait for a
reset, recording `reset_gen`.

Every writer of the surface except a decode (`vaPutImage`, a writable map or a `vaGetImage` into a
derived image, including one that outlives its surface, a writable export, a VPP target and the VC-1
skipped-picture copy) asks again under the backend lock it keeps for the write: a changed
`reset_gen`, or a ready unit with nothing retained, ends the wait; until then the writer gets
`VA_STATUS_ERROR_SURFACE_BUSY`.

A decode into the surface is not refused, because the kernel resets the decoder before feeding
it, and a successful job on the surface ends the wait. A waiting surface that gets no further
submission stays busy until the next reset or suspension. The backend separately checks the
display pin when the surface has been shown.

A decode submitted to MSVDX is ordered by the kernel with its pending reset. A surface implicated
in HOLD remains busy. See [completion and recovery](#completion-recovery-and-hold).

### CPU planner ownership

The metadata and every declared byte span must stay valid and unchanged during a call; the caller
pins the backing allocations.

The ring planner receives a coherent exclusive read/write-index snapshot;
accepting those numbers does not prove that snapshot was coherent. The plan
contains host-order word values. Physical ring publication, ordering, visibility,
firmware admission and completion require a device provider.

The stateless planners preserve affected outputs on error. None of these components allocates
GPU memory, accesses MMIO, executes a vendor library or certifies physical fence completion.

## Verification

See [video tests](../../development/tests.md#video) for CPU suites, plane oracles, codec matrices
and decode/presentation procedures, and [notices](../../../NOTICES.md) for source and
firmware licensing boundaries.
