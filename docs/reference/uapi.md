# Userspace API

Poulsback’s DRM ioctls let a client allocate storage, submit work and find out when the GPU, decoder
or display has finished using it. The client addresses a buffer by a handle on its DRM file.

The [BO header](../../include/uapi/poulsback/poulsback_bo_uapi.h) and
[execution header](../../include/uapi/poulsback/poulsback_exec_uapi.h) define ABI version 1. The
[video header](../../include/uapi/poulsback/poulsback_video_uapi.h) defines version 2.

Use the header declarations for the complete field layout. Initialize reserved fields to zero. All
requests listed here are available on DRM render nodes; a [device without `CAP_ENGINE`](#gpu_info)
has none and answers `GPU_INFO` alone, on its primary node. No device has that with this driver.

## Versions and feature bits

The interface promises no stability before it is submitted upstream. The kernel, Mesa, the X
driver and the VA driver come from one Poulsback release and are upgraded together: the kernel
refuses any `abi` value other than its own with `EINVAL`. The packages keep older userspace off a newer
kernel; newer userspace on the kernel kept from before reads the feature bits below ([different
releases](../development/building.md#kernel-and-userspace-of-different-releases)).

The ioctls use driver slots 46 to 60. The slots below 46 are unassigned: a request on one gets
`EINVAL`. Ioctl macros carry the
`DRM_IOCTL_PB_` prefix, structures and flags `poulsback_` and `POULSBACK_`.

No package installs the headers: Mesa, the X driver and the VA driver include them from this
repository at build time. Each header wraps its declarations in `extern "C"` for C++, as the DRM
headers do.

[`GPU_INFO`](#gpu_info) needs no buffer or context: it names the core and says which requests the device
serves. Within one ABI version these bits say what the kernel offers:

| Bit | Reported in | Meaning |
| --- | --- | --- |
| `POULSBACK_GPU_CAP_ENGINE` | `GPU_INFO` `caps` | The driver runs this core: a render node, buffer objects, contexts and `SUBMIT`. |
| `POULSBACK_GPU_CAP_2D` | `GPU_INFO` `caps` | The device has a 2D core: `SUBMIT_2D`. |
| `POULSBACK_BO_FEATURE_DISPLAY_WAIT` | `BO_INFO` `features` | `BO_DISPLAY_WAIT` exists. |
| `POULSBACK_BO_FEATURE_NOSTORE_SPLIT` | `BO_INFO` `features` | `SUBMIT` also splits a job whose raster `ZLSCTL` has no store bit; without it only a job with its store bits splits. |
| `POULSBACK_BO_FEATURE_2D_VIEW` | `BO_INFO` `features` | `BO_CREATE` takes `POULSBACK_BO_VIEW_2D`. |
| `POULSBACK_BO_FEATURE_CODE_WRITE` | `BO_INFO` `features` | `BO_CODE_WRITE` exists, and the CPU writes a CODE buffer only through it. |
| `POULSBACK_BO_FEATURE_2D_TURN` | `BO_INFO` `features` | `SUBMIT_2D` takes `POULSBACK_2D_TURN_180`. |
| `POULSBACK_BO_FEATURE_2D_OVER` | `BO_INFO` `features` | `SUBMIT_2D` takes `POULSBACK_2D_OVER`. |
| `POULSBACK_BO_FEATURE_CONTEXT_STATUS` | `BO_INFO` `features` | `CONTEXT_STATUS` exists. |
| `POULSBACK_VIDEO_CAP_PRESENT` | `VIDEO_INFO` `caps` | The decoder is bound. |
| `POULSBACK_VIDEO_CAP_FW_READY` | `VIDEO_INFO` `caps` | Its firmware is loaded and ready for pictures. |
| `POULSBACK_VIDEO_CAP_WEDGED` | `VIDEO_INFO` `caps` | The decoder is in HOLD until reboot. |
| `POULSBACK_VIDEO_CAP_STRIDE_1280` | `VIDEO_INFO` `caps` | The 1280-byte NV12 stride is supported (Oak Trail). |
| `POULSBACK_VIDEO_CAP_CODECS` | `VIDEO_INFO` `caps` | Set with `FW_READY`: the `CODEC_*` bits name the codecs the firmware decodes. |
| `POULSBACK_VIDEO_CAP_CODEC_MPEG2`, `_H264`, `_MPEG4`, `_VC1` | `VIDEO_INFO` `caps` | The firmware decodes that codec. |
| `POULSBACK_VIDEO_CAP_RESET_GEN` | `VIDEO_INFO` `caps` | `reset_gen` and `CAP_RETAINED` are reported. |
| `POULSBACK_VIDEO_CAP_RETAINED` | `VIDEO_INFO` `caps` | A failed picture's buffers are still owned by the decoder until `reset_gen` changes. |
| `POULSBACK_VIDEO_CAP_SUBMIT_LIMITS` | `VIDEO_INFO` `caps` | `max_msgs` and `max_cmd_bytes` give the submit limits. |

`BO_BUDGET` has no bit: a kernel without it answers `EINVAL`.

`BO_INFO` needs the handle of a buffer the client made; the current kernel sets all seven of its
bits. `VIDEO_INFO` always sets `RESET_GEN` and `SUBMIT_LIMITS`, and `CODECS` with `FW_READY`.

`VIDEO_SUBMIT` accepts the 1280-byte stride for every codec, but an H.264 MBAFF picture decodes wrongly at
it ([HW-MSVDX-009](../re/register.md#hw-msvdx-009)): a client gives such a picture another stride.

## GPU_INFO

`GPU_INFO` tells a client which [GPU core](../architecture/gpu-cores.md) it has, before the client
creates anything. Set `abi` to `POULSBACK_GPU_INFO_ABI` and every other field to zero. This version is
the query's own and never changes; a later answer goes into the reserved words.

| Field | Answer |
| --- | --- |
| `core_id` | The core's identity register: `POULSBACK_GPU_CORE_SGX535` or `POULSBACK_GPU_CORE_SGX545` |
| `core_revision` | Its revision register: `0x00010201` is 1.2.1 |
| `caps` | The two `POULSBACK_GPU_CAP_` bits above |

| | SGX535 | SGX545 |
| --- | --- | --- |
| `caps` | `ENGINE`, `2D` | `ENGINE` |

- The answer comes from what the probe read and from its profile. The query reads no register,
  wakes nothing and cannot wait.
- `-EINVAL` from a kernel that has no such request means SGX535 with both capabilities: no kernel
  without the query drives another core. Any other error says nothing about the core.
- A client refuses a core it has no code for. Mesa and the X driver drive an SGX535 and an
  SGX545 with an engine; without `CAP_2D` X copies with the 3D core. The VA driver asks for `CAP_2D`
  alone, and does not start after any error but `-EINVAL`.

## Buffer and display requests

The ioctl names below use the common prefix `DRM_IOCTL_PB_`. The buffer's class selects its
range in the file's graphics address space. A file handle, a GPU virtual address and an offset
for mapping through the DRM file serve different purposes.
[Buffer objects and per-file address spaces](../internals/kernel/memory.md#buffer-objects-and-per-file-address-spaces).

| Request | Input | What the client receives |
| --- | --- | --- |
| `BO_CREATE` | Size, address class and allocation flags | A handle, GPU address and mapping offset. For a typed XRGB8888 or ARGB8888 primary or cursor framebuffer, use SCANOUT with CPU_WC in a permitted class. A CODE buffer needs CPU_WC. A SCANOUT buffer over `POULSBACK_BO_SCANOUT_MAX_BYTES` (16 MiB) is refused with `-EINVAL`, a DEPTH buffer over `POULSBACK_BO_DEPTH_MAX_BYTES` (20 MiB) with `-E2BIG`. A size over its address class's limit gets `-E2BIG` first. YUV overlay framebuffers instead accept page-backed CPU_WC BOs or eligible non-stolen gma500 objects; their layout has separate limits. With `VIEW_2D`, a [2D view](#bo_create-with-view_2d). |
| `BO_INFO` | Handle, with output fields zero on entry | Size, class, flags, GPU address and mapping offset, plus the kernel's [feature bits](#versions-and-feature-bits). Check those bits before relying on a newer behaviour within ABI 1. |
| `BO_CODE_WRITE` | Handle of a CODE buffer, offset, size and user pointer; offset and size are multiples of 8, the output fields zero | The instructions stored, each [checked](../internals/kernel/memory.md#checked-code) first. [A refused instruction](#bo_code_write) is reported by its offset and high word. |
| `BO_BUDGET` | ABI version; the two outputs and the reserved fields zero on input | The most bytes that buffers outside the display's reserve, and scenes, can hold together, and how many of them are left at that moment for further creations together, each within its address class's limit: the [backing budget](../internals/kernel/memory.md#backing-budget) less that reserve, and less what all clients hold. No figure is one client's own. Another client can take the room before the caller's next creation does. |
| `DISPLAY_INFO` | ABI version; all output and reserved fields zero on input | Mode width and height, the actual pitch and the format (always XRGB8888) of an eligible current primary on an enabled CRTC. All four fields are zero if none qualifies. The [answer is advisory](#display_info). |
| `BO_DISPLAY_WAIT` | Handle and relative timeout in nanoseconds | Available when BO_INFO reports `POULSBACK_BO_FEATURE_DISPLAY_WAIT`; waits for the last display pin to retire. A zero timeout polls; a negative timeout waits without a deadline. A finite timeout returns `-ETIMEDOUT` if the pin remains. A held display unit may never retire it, so use a finite limit. A signal interrupts the wait; the returned remaining time can be used on retry. |

### BO_CREATE with VIEW_2D

With `VIEW_2D`, the 2D class and the `parent` handle of a CPU_WC GENERAL BO (its size), the client
receives a [2D view](../internals/kernel/memory.md#2d-views) of the parent's pages for the 2D core.
The errors are:

- `-ENOENT` for no such parent;
- `-EBUSY` while the parent has a view;
- `-EINVAL` for any other parent, size or flag;
- otherwise the errors of any `BO_CREATE`.

### BO_CODE_WRITE

The CPU writes a CODE buffer only this way: `mmap` of one answers `-EINVAL`, its export as a dma-buf
`-EOPNOTSUPP`, and `SUBMIT` answers `-EINVAL` when it is listed `WRITE`. The GPU's own writes are
kept out only by the read-only bit of the buffer's page table entries, whose effect is [not
measured](../internals/kernel/memory.md#checked-code).

The kernel copies, checks and stores one page of the buffer at a time. The errors are:

- `-EINVAL` with a nonzero `refused_word`: the instruction at `refused_offset` in the buffer, whose
  high word that is, is not allowed. The buffer's pages before that one are stored; that page and the
  later ones are unchanged;
- `-EINVAL` with `refused_word` zero: a bad field, a range outside the buffer or a buffer of another
  class. A structure used again after a refusal must have its output fields cleared first: they are a
  bad field, and still show the old refusal;
- `-ENOENT`: the handle names no Poulsback buffer;
- `-EFAULT`: the client's memory cannot be read; earlier pages may be stored;
- `-ENOMEM`: no kernel page to check in; nothing is stored;
- `-EINTR`: a signal came while another thread's write held that page; nothing is stored (libdrm's
  `drmIoctl` asks again);
- `-EIO`: the file's address space is held after a loss;
- `-ENODEV`: the device is gone.

### DISPLAY_INFO

The current primary must have one linear XRGB8888 or ARGB8888 plane at offset zero. The query
reports XRGB8888 in either case. The kernel prefers a typed Poulsback framebuffer, otherwise the
first eligible CRTC.

The answer is advisory: it describes one CRTC as it is at the call, a kernel may answer all zeros,
and it does not guarantee that a buffer can be flipped. Treat an error or zeros as "no match" and
leave the decision to KMS admission.

Mesa uses it only to check whether an image's layout matches the current scanout; the X driver also
takes a successful call as proof that the kernel speaks its buffer ABI.

## Graphics execution

A context groups work from one client. Input and output sync objects express ordering. A buffer's
reservation fences also order accesses by other users of the same storage.

[Engine and client contract](../internals/kernel/execution.md#uapi-and-clients).

| Request | Client contract |
| --- | --- |
| `CONTEXT_CREATE`, `CONTEXT_DESTROY` | Create a context handle on this file or release it. Published jobs retain the resources they need to retire. |
| `SUBMIT` | Supply the context, target dimensions, BO access list and raster registers; a TA job also supplies its TA registers. Raster-only submissions must have zero TA entries. Address fields refer to a listed BO and an offset. A CODE buffer listed `WRITE` is `-EINVAL`. The kernel supplies engine-owned state. |
| `SUBMIT_2D` | Supply ordered fills, copies (turned by 180 degrees if asked) and Overs of a premultiplied ARGB source, linear surface views and the referenced BOs. The driver derives read and write access from each operation. |
| `CONTEXT_FENCE` | Install a fence in a valid output sync object for work published on the context through the snapshot boundary. A previous job error remains visible on subsequent snapshots. |
| `CONTEXT_STATUS` | Context handle; every other field zero | The last number up to which every 3D job, and every 2D job, of the context has ended, and the error of one of its failed jobs, or 0; once not 0 it stays so. Each kind's jobs are numbered from 1 in the order they were queued. With `error` 0 all jobs up to those numbers succeeded; with it set only a job's own fence tells whether that job did. The request does not wait. Available when BO_INFO reports `POULSBACK_BO_FEATURE_CONTEXT_STATUS` ([context status](../internals/kernel/execution.md#context-status)). |

For graphics, 2D and video submission, input and output sync object handles are independently optional:
zero omits the respective object. BO reservation fences still order shared storage. A successful
submit queues the job; when an output sync object is supplied, its fence reports the outcome.

An error
from the ioctl can require different handling from an error on that fence. In particular,
a userspace copy fault can occur after a job has been queued. Follow the
[submission result contract](../internals/kernel/execution.md#submission-results) when deciding whether
a client can retry or release memory.

## Video decode

| Request | Client contract |
| --- | --- |
| `VIDEO_INFO` | Set ABI and zero every other field on input. The first query can initialize the firmware. Read chip and core identity, firmware readiness, codec and stride capabilities, failure count and busy time. Check the capability bits before interpreting optional fields such as the reset generation. |
| `VIDEO_SUBMIT` | Submit one picture. Name the command buffer and message range, list the file's buffers and their access, supply the video context ID, and optionally provide synchronization objects. A supplied output object receives a fence for completion or failure. |

The video kernel validates the messages and command streams against the listed storage and
executes its private copy. Decoder state and surface ownership after an error are part of the
[video lifetime contract](../internals/video/va-driver.md#ownership-and-error-handling).

An unknown device outcome is not a safe retry or release point. The affected engine retains its
reachable resources in HOLD until reboot.

An SGX recovery holds the address spaces of the jobs that reached the GPU: their files' queued jobs
complete with fence error `-EIO`, and their `SUBMIT`, `SUBMIT_2D` and `BO_CREATE` return `-EIO`
([recovery](../internals/kernel/execution.md#recovery)). See
[the SGX loss contract](../internals/kernel/execution.md#the-loss) and
[video ownership](../internals/video/va-driver.md#ownership-and-error-handling).

A wait timeout alone is not proof of completion or permission to release a display buffer.

## Between packages: the PBS1 Xv image

The VA driver and the DDX are separate packages. They share one userspace interface that is not a
kernel ioctl: PBS1, a private Xv image whose payload names a DRI3 pixmap over a decoded surface, so
the overlay plane shows the surface without a copy.

The [PBS1 header](../../include/poulsback/poulsback_pbs1.h) is the frozen wire format; a change is a
new fourcc. The protocol, the checks and the colour flag:
[PBS1: VA surfaces on the plane](../internals/mesa/x-rendering.md#pbs1-va-surfaces-on-the-plane).
