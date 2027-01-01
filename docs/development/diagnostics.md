# Diagnostics

Diagnostics should explain an operation's state without changing that state.
Prefer bounded retained snapshots and immutable captures over unrestricted
register access. Record request identity, source epoch, phase, primary error,
cleanup error, retained resources and the established completion outcome.

Debug output is opt-in. Correctness experiments may use detailed capture. Performance measurements
must state whether debug and tracing were enabled.

GPU frequency, temperature and energy require observations of the GPU itself.

Read [modes and outputs](../using/troubleshooting.md#modes-and-outputs), [platform observations](#platform-observations),
[cached kernel logging](#cached-kernel-logging) and
[source-led hardware experiments](#source-led-hardware-experiments).
[Kernel diagnostics](../internals/kernel/diagnostics.md) describes the module's diagnostic outputs.

## Platform observations

The inherited `core_freq` value comes from a chipset selector decoder and is used in display
backlight calculations and, on Oak Trail, as the reference clock of the panel's pixel PLL. It is not
a measured SGX clock or a performance counter. Record the decoder, raw input and stepping when
available; a value from a different firmware policy does not justify programming a clock.

Even a message-bus read request writes its selector and needs the device's access and
synchronization contract.

Preserve power-supply attribute names and units. Charge/current and energy/power are different
quantities; AC online can reflect an EC/ACPI fallback or delayed notification.

Correlate these records and kernel errors with monotonic time, without treating them as GPU power
measurements or excusing image corruption. The
[kernel handoff](../internals/kernel/display.md#firmware-and-display-handoff) owns panel and
firmware input provenance.

The [BIOS and power reference](../hardware/display.md#clocks-and-power)
owns the competing clock decoders, ACPI unit paths and retained telemetry limits.
Those source findings explain how to interpret a value; they provide no
authorization for a new selector access or clock change.

## Embedded controller access

The project kernel builds the `ec_sys` module (`CONFIG_ACPI_EC_DEBUGFS=m`) for
reading the embedded controller (fan, battery and thermal state) while diagnosing
a board. Nothing loads it by default.

- **Read-only.** This gives a read-only `/sys/kernel/debug/ec/ec0/io`:

    ```sh
    modprobe ec_sys
    ```

- **Writable.** This makes that file writable. Writes go straight to the embedded controller, which
  drives the fan, the battery charger and thermal shutdown; they are at your own risk and can leave
  the machine overheating or unable to charge.

    ```sh
    modprobe ec_sys write_support=1
    ```

## Cached kernel logging

The current [kernel diagnostics guide](../internals/kernel/diagnostics.md) owns the exact
`debug` bitmask, errsite format, cached lifecycle log and engine debugfs fields.
The `debug` parameter defaults to 0 and is root-writable at runtime.
It selects diagnostic outputs, and GPU execution and admission follow their own controls.

The cached lifecycle producer is the source-epoch layer: bind/unbind, claim,
quiesce, loss and PM transitions produce epoch and lease records. There is no
per-job transcript in that cache. The opt-in `mmu` category gates the
BO, VM, context, job and hardware-fence `pr_debug` callsites, which also need dynamic debug.
Refused requests log under `submit`. The flip timing ring fills under `display`.

`/proc/sgx535_cached_lifecycle` is a root-only cached snapshot with no MMIO. The bounded ring
retains errors and reason records regardless of the selected mask. Its `errors` counter counts
either a nonzero error or a nonzero reason; a reason on a successful transition is not automatically
a GPU fault.

The ring's seen, delivery and drop counters identify incomplete observation.

Deferred tracepoint/dmesg delivery happens outside producer locks; console rate limiting can omit
messages, and a printk timestamp is delivery time.

The engine's debugfs file is different: it combines counters under the engine
lock with live reads of the documented registers. Consult
[engine debugfs](../internals/kernel/diagnostics.md#engine-debugfs) before interpreting it.
Error-site records identify the source line that produced an error; they do
not by themselves classify GPU completion or authorize resource release.

For userspace, `POULSBACK_TRACE=1` enables Mesa driver decision and timing
messages on stderr, among them each vertex program's and each linked fragment variant's
instruction words (`vs: program`, `fs: variant`; a fragment variant with its epilogue key's
blend, alpha test, logic, stencil_pt, `two_sided` where it is set, target and colour mask,
marked `(alpha-dead body)` for that body).

Refusals also report their origin, in every build and with no variable:

- `poulsback: refused (ERRNO) in FUNCTION:LINE` once per site and errno;
- the same line with `, N calls here` at each power of ten;
- at exit one `poulsback: refused N times with errno E in this client` per errno that repeated.

A skipped draw, clear or texture map names its reason once per fragment CSO
(`poulsback: draw skipped: REASON`), as does a blit skipped because the frame or the framebuffer
around it was refused. A draw skipped for `the frame writer's refusal` is named once per context.
A blit or texture copy that no route takes names its reason when it differs
from the context's previous one of this kind; where Mesa's blitter had a draw for it that was
refused, that is the draw's reason.

An application that turns on `GL_DEBUG_OUTPUT` (`GL_KHR_debug`) gets the same text as a debug
message of source API, type OTHER and severity NOTIFICATION: in its callback, or in the message log
without one. The type is not ERROR, because no GL error is set and X servers log ERROR messages as GL
errors. Each distinct text is sent once per context and at most 16 are, so a skip in every frame does
not flood it; a skip made while debug output is off is not sent later. No link result changes.

The driver may draw a call later than the application made it
([open calls](../internals/mesa/draw-state.md#open-calls)), so the message can arrive during a later
GL call, with `GL_DEBUG_OUTPUT_SYNCHRONOUS` too. The driver's own teardown of a context sends none.

At exit:

- `poulsback: skipped_draws N in this client` (and the other skip counters of the metrics table
  below) gives every skip's count;
- `poulsback: skipped_draws N: REASON` gives its count per reason (the first 32 kind and reason
  pairs; later ones count only in their kind's total).

At `vaTerminate` with `POULSBACK_TRACE=1`, the VA backend prints
`poulsback trace: vaPutSurface overlay N, 3D N (...)`. These counters track X11 `vaPutSurface`
frames sent to the overlay or the 3D path. A line with zero counters can appear when that X11 path
was unused. Check decode results and Wayland presentation separately.

The line also lists why the overlay did not take frames (`no port`, `ineligible`, `translucent`,
`grabbed`, `other window`, `backoff`, `BadAlloc`, `BadMatch`, `BadValue`, `failed`). It also
records:

- imports;
- release waits and their maximum in microseconds;
- writers refused while a surface was shown, and decode targets given a fresh buffer (`orphans`)
  because theirs was shown;
- then the refused `vaPutSurface` calls;
- the windows' present rings opened, their buffer resizes and the waits for a free buffer.

The X server log counts BT.709 frames shown with the BT.601 compatibility fallback when
the kernel overlay plane lacks BT.709.

A second line, `poulsback trace: VA times (...)`, gives the call count, maximum duration in
milliseconds and the number of calls in the bins up to 1, 5, 10, 20 and 40 ms and longer for:

- `BeginPicture` and `RenderPicture`;
- `EndPicture`, and inside it the wait for its command ring slot's previous job and the waits for
  its target: the display's release, and a VPP or skipped VC-1 target's earlier picture;
- `SyncSurface` and `PutSurface`;
- `GetImage`, the CPU reads and direct maps of derived images in `MapBuffer`, and the 2D core's read
  copies.

The `PutSurface` breakdown includes decode waits before an overlay put, `XvPutImage`, waits for
another put, 3D ring slot waits, other X round trips and the remaining work.

A `poulsback trace: VA pictures` line counts the
[pictures submitted and the H.264 reference losses](../internals/video/va-driver.md).

A `poulsback trace: VA refusals: ...` line counts the refused requests by reason (`profile`,
`size`, `format`, `operation`, `MPEG-4 packets`, `MPEG-4 GMC`), and then the growths of the command
buffer, the extra submissions of split pictures and the video processing jobs.

Another line, `poulsback trace: VA reads through the 2D core (...)`, counts the reads staged
through the 2D core, refused before the copy and failed, and the skipped VC-1 pictures copied by
the 2D core and by the CPU (a [CPU route](../internals/mesa/index.md#va-api)).

Count refusals and skips from those totals, not from the number of lines. Preserve those messages
alongside the loaded runtime identity and frame results. Tracing adds work; record whether it was
enabled when comparing performance.

### Withholding the continuation

`POULSBACK_NO_CONTINUATION` is a test option that only a driver built from a self-check Mesa archive
reads (Mesa configured with `-Dpoulsback-selfcheck=true`, see [building](building.md)); the release
build ignores it. The driver reads it once a process, when it creates its first engine.

When the option is nonempty and does not begin with `0`, Mesa names no
[continuation](../internals/mesa/frames.md#what-the-writer-builds) for a frame without a sampled
load. A frame with a sampled load still names its own background.

A scene without a sampled load, past the parameter buffer, takes the kernel's one
[reserve resume](../internals/kernel/engine.md#no-raster-running-or-queued) instead of splitting,
and its next out of memory holds the GPU. A region frame also ignores its continuation's pitch,
because it has none to sample.

The option exists so that a test can reach the reserve path; never set it on a system in use. Any
client can send the kernel such a `SUBMIT` itself, so this HOLD is a known limit between clients
([isolation between clients](../using/limits.md#isolation-between-clients)).

### Run metrics

These are the client's Mesa counters. The kernel's own counters (budget, engine busy time,
fence latency, per-client usage) are the
[kernel run metrics](../internals/kernel/diagnostics.md#run-metrics);
[configuration](../reference/configuration.md) lists the client environment variables.

`POULSBACK_METRICS=PATH` makes each GL client write to `PATH.PID`: one JSON object per line, every
100 swaps, when a context is destroyed and at normal exit (`final` is 1).

It is off by default: without it the driver keeps only plain counts on its allocation, upload and
refusal paths and takes no clock and no file at a swap. The per-route keys below exist only with it:
off, each draw and flush pays one branch, and the upload callbacks are not wrapped.

Reading a sample queries no fence, reaps no job and reports no completion, so a measured client
reclaims what an unmeasured one does.

Counts are cumulative; a reader takes per-frame rates from `frame` and `t_us`.

| Keys | Meaning |
| --- | --- |
| `frame`, `t_us`, `pid` | Swaps so far (end-of-frame flushes of all the client's contexts), monotonic time |
| `slab_kept_entries`, `slab_kept_bytes` | Buffer storage freed by the client that a job may still read |
| `slab_reclaim_bytes` | The part of that whose last job has retired: kept only because completion was not yet reported to the slab |
| `slab_live_entries`, `slab_bos`, `slab_bo_bytes` | Buffers held, and the BOs behind buffer storage |
| `slab_allocs`, `slab_frees`, `slab_rolls` | Buffer storage calls; a roll is an allocation of a whole slab or more, as a stream uploader's next buffer |
| `upload_bytes` | Bytes written into buffers through explicit flushes and mapped writes, counted at the unmap: those of a `glBegin` program arrive in lumps of up to 512 KiB, as Mesa keeps that buffer mapped from draw to draw |
| `ws_completed_seq`, `slab_completed_seq` | Job completion the last reap recorded, and the slab's last report |
| `refused_eN`, `refused_total` | `POULSBACK_REFUSED` calls by errno N, present when nonzero; `refused_e0` holds a value that is no errno |
| `skipped_draws`, `skipped_clears`, `skipped_blits`, `skipped_maps`, `programs_refused`, `context_stops` | Work with no path, counted per call. A blit may be a draw of Mesa's blitter. When that draw is refused and the CPU makes the copy, none of these counts it; without a copy the blit counts once, in `skipped_blits`, for the draw's reason. A mipmap level's draw is no blit: refused, it counts in `skipped_draws`, though the CPU makes the level |
| `frame_worst_gap_us`, `frame_stalls` | Largest gap between swaps, and gaps of 100 ms or more, since the start |
| `frame_window_worst_us`, `frame_gap_p99_us` | Largest and 99th-percentile (nearest rank) gap since the previous sample |
| `draws_gpu`, `vertices_gpu` | The vertex route: the USSE ([GPU vertex shading](../internals/mesa/draw-state.md#gpu-vertex-shading)) counts each accepted subdraw and its vertices. There is no CPU vertex route; a refused vertex program's draws are `skipped_draws` |
| `cpu_ns_vertex_gpu`, `cpu_ns_frame_writer`, `cpu_ns_upload`, `cpu_ns_fs_fold` and `cpu_calls_*` | Monotonic ns and calls: a draw's GPU-route preparation (a call that searches the [kept draws](../internals/mesa/draw-state.md#kept-draws) and finds none counts two calls, the search and the preparation); the frame's close and submission at each flush; buffer/texture subdata, each with the unmap inside it, and every other unmap; a uniform-value variant's compile, before that preparation |
| `box_taken` | Fragment units whose NPOT texture could be read [inside the texel-centre box](../internals/mesa/resources.md#npot-repeat-inside-the-box), or whose container [within one period](../internals/mesa/resources.md#npot-chain-within-one-period): read so |
| `box_program` | Such units that keep the wrap in USE because a read, the varying or the vertex program is no copy |
| `box_data` | The wrap in USE kept: the element or buffer is not one the scan reads |
| `box_cap` | The wrap in USE kept: the call passes the scan's vertices (8,192, or 256 for a container) or indices |
| `box_outside` | The wrap in USE kept: a coordinate lies outside the box or the period, a container's lies too far from zero, or a primitive lies wholly on the period's upper end |
| `box_link` | The wrap in USE kept: the biased vertex program does not link |
| `box_declined` | Units of `box_taken` that USE wrapped after all, the call drawn again: the container could not be held, or the fragment program with the unit's own reads was refused |
| `box_vertices` | The vertices the scans read |
| `bias_vertex` | Fragment units whose texture takes the [linear coordinate bias](../internals/mesa/resources.md#linear-coordinate-bias), per draw: their varying took the vertex bias (a POT stride image's 1/128 texel, or an NPOT texture's whose reads then stay the PDS's). A draw that takes a [kept one](../internals/mesa/draw-state.md#kept-draws) is counted in `kept_draws` alone, here and in the next two |
| `bias_none` | Such units, per draw: no varying of theirs did (another use, reader or size) |
| `bias_link` | Such units, per draw: the biased vertex program did not link |
| `bias_map` | Unit captures of an NPOT texture, which take the USE map unless the draw's vertex bias covers every read |
| `mask_changes` | Draw-mask changes emitted (a viewport or scissor cut entered, moved or left, or [its box](../internals/mesa/draw-state.md#the-box-of-a-draw-mask) grown, including the box set again for a stencil setup, a clear outside the cut and re-entry after a frame load), once per emitted operation (a plan refused for room counts when it is emitted) |
| `mask_objects`, `mask_pixels` | Their mask objects and the pixels those cover, once per emitted operation: entering a cut from the whole target clears its box and sets the cut, moving it clears the old cut and what the box grows by and sets the new cut, leaving it sets the box again. The box is the whole target but under a small viewport; each object over the whole target costs about a full-screen ISP pass |
| `colour_loads_draw`, `colour_loads_sampled`, `colour_loads_covered` | Frame parts whose colour the job loads from the target: by a load draw; by the sampled background; and none, because the part's first draw writes every pixel ([covering first draw](../internals/mesa/frames.md#covering-first-draw)) |
| `colour_chained_draws` | Every GPU draw whose pixel program packs COL0 under a chained colour word (two SOP2s, scaled by at most 2), such as Quake's view model (GL_ADD after a MODULATE unit) and Quake 3's lightmapped surfaces (two MODULATE units; [compiler](../internals/compiler/fragment.md)) |
| `fog_draws` | GPU draws whose program has the fog shape the compiler recognises (C f + F (1 - f) after the colour, as st's fog lowering gives it, or GLSL's `mix()` of the two with a clamped factor; fogged programs outside that shape are not counted) |
| `fog_byte_draws` | of those, draws whose program blends the fog in bytes (fog colour in [0, 1]; [compiler](../internals/compiler/index.md)) |
| `open_joins`, `open_kept`, `open_vb_absorbed` | [Calls of one state](../internals/mesa/draw-state.md#open-calls): calls that joined the open calls; state calls that left the bound state as it was and returned before ending them; vertex-buffer calls taken into them (every buffer moved by the same whole number of vertices, or user pointers into open calls of user pointers) |
| `open_vb_closed_buffers`, `open_vb_closed_stride`, `open_vb_closed_back`, `open_vb_closed_span` | vertex-buffer calls that ended the open calls instead: another count, buffer or a user pointer; an offset that is no whole number of the same vertices; offsets moved back; and a vertex-buffer call or a join the summed shift would take past 32 bits |
| `open_map_kept`, `open_map_closed_usage`, `open_map_closed_overlap`, `open_join_closed_transfer` | [Buffer maps beside the open calls](../internals/mesa/draw-state.md#maps-beside-open-calls): maps of a buffer they read that kept them; maps that ended them because the map may read, waits or discards the whole buffer, or because its box meets the bytes they fetch and it names its writes with no explicit flushes; and calls that did not join because an open transfer does not spare the bytes they add |
| `kept_stores`, `kept_draws` | [Kept draws](../internals/mesa/draw-state.md#kept-draws): draws whose resolved state was kept for later ones, and draws that took a kept one |
| `fetch_beside_map`, `fetch_refused_usage`, `fetch_refused_overlap` | Vertex fetches of a buffer with transfers open, the joins' checks among them (a refused join also counts here), unless each of these transfers is an unsynchronized write-only map without a discard that names its writes with explicit flushes, as that of `glBegin` vertices: such a fetch is served and not counted. Served (every transfer an unsynchronized write-only map that is disjoint from the fetch or names its writes with explicit flushes), not served for a transfer of another kind, not served for one without such flushes whose box meets the fetch. The last two count looks, not refusals: a fetch that waits for another thread's unmap looks again after each unmap, so one that is served in the end counts in them too |
| `fs_body_compiles`, `vs_links` | Backend compiles the draw path ran: fragment bodies (a body that also tries its packed COL0 form counts two) and vertex program links for a layout (each attempt). A client whose states the body and variant caches hold adds none after warm-up; a steady rate is a cache that thrashes |
| `fs_fold_compiles`, `cpu_ns_fs_fold`, `cpu_calls_fs_fold`, `fs_fold_generic` | [Uniform-value variants](../internals/mesa/draw-state.md#uniform-value-variants): compiles (their bodies count in `fs_body_compiles` too) and their CPU time; draws whose key folds uniforms that ran the program instead, or were skipped where the program is refused (the first frame of a value that is not the program's first, the compile budget spent, or the variant refused; not the draw of a program refused at its creation whose variant only the draw's state refuses) |
| `texture_renames`, `texture_renamed_bytes` | A write into a texture whose current storage the open frame samples: renamed ([texture rename](../internals/mesa/index.md#cpu-routes)) and the storage bytes taken |
| `shadow_retires` | Such a write: the texture's shadow given up when the frame samples only the shadow (the write in place; its bytes count against the frame budget but reach no byte counter) |
| `rename_flush_busy` | Such a write, the frame flushed instead: a queued job writes or copies from the texture, a slice owns it, or another context's open frame or copy not yet submitted writes it |
| `rename_flush_size` | The frame flushed instead: the texture is over 1 MiB or the frame's 4 MiB budget |
| `rename_flush_transfer` | The frame flushed instead: a transfer is open |
| `rename_flush_alloc` | The frame flushed instead: no storage came without a wait |
| `rename_flush_other` | The frame flushed instead: the texture is shared, it is depth planes (no image to rename), the copy failed or the fence query of a shadow give-up failed (a domain error) |
| `shadow_copies`, `shadow_copy_bytes` | A POT shadow or apron copy that a submitted job samples, copied whole into fresh storage before the written boxes are refreshed in it, and the bytes copied |
| `texture_moves`, `texture_moved_bytes`, `texture_returns`, `texture_returned_bytes` | A laid-out texture's own storage copied into [write-combined memory](../internals/mesa/resources.md#write-combined-texture-memory) in the second picture that draws it or as a target, into a shared BO there or out of it, and back before the CPU's next use, and the storage bytes of each, also where a write of every texel spares the copy |
| `target_copies`, `target_copy_bytes` | A colour level without target words copied into its stride image before a frame or back after it ([CPU routes](../internals/mesa/index.md#cpu-routes)), and the bytes copied |
| `sampled_draws_fN`, `sampled_vertices_fN`, `use_filter_draws_fN`, `use_filter_vertices_fN` | Per hardware texture format N (DOUTT1 28:24, e.g. 12 B8G8R8A8), present when some accepted draw sampled it: each fragment texture unit a draw reads counts the draw and its vertices once; `use_filter_*` counts the units whose filter the USE runs (`sgx535_fs_sampler.linear`: nearest hardware reads blended by the program), a subset. Counts only |
| `region_parts`, `region_whole` | Frame parts the context asked to render as their drawn region ([region frames](../internals/mesa/frames.md#region-frames)): rendered so, and rendered at the whole extent instead: declined by the engine (the job would load depth or stencil, or belongs to a split chain) or refused by the writer before publication. Counted always; `POULSBACK_TRACE=1` names each whole one |
| `region_declined_*` | Frame parts whose drawn box rounds to a rectangle smaller than the target that the context did not ask to render as a [region](../internals/mesa/frames.md#region-frames), by the first condition they failed ([below](#declined-regions)). Counted always; `POULSBACK_TRACE=1` names the first and every tenfold count of each |
| `zfree_parts`, `zfree_whole` | Frame parts with a depth attachment that used no depth or stencil ([Z-free frames](../internals/mesa/frames.md#z-free-frames)): rendered with the engine's scratch as their depth, and kept on their attachment instead (a split chain held the scratch, or it was not sized). Counted always |
| `mixed_frames` | Published frames of mixed framebuffers, colour and depth attachments of different sizes ([surface ownership](../internals/mesa/resources.md#surface-and-sampler-ownership)), once per frame at its last job (a split frame whose last job is refused is not counted). Counted always |
| `loop_truncated` | Loops the round cap cut short ([truncation reports](../internals/compiler/index.md#truncation-reports)): once per call and stage for a known bound past its cap, before its job runs; once per program and frame, or job of a split frame, for an unknown fragment bound in uniform flow whose witness dword was written, after the jobs end. The first report of each of the process's first 32 programs also writes one stderr line naming it; later programs only count. Counted always |
| `loop_unwitnessed` | Fragment bodies compiled without the truncation witness their unknown loop bound asked for (per-pixel flow, or a program the witness did not fit), and draws whose frame could not make its witness BO: their cut loops are not reported. Counted always |
| `work_given_up` | Draws whose [work on uniforms](../internals/compiler/fragment.md#work-on-uniforms) the fragment program does itself, once a pixel, for a denormal, an infinity or a NaN in it. A draw that repeats the last one is not counted again. Counted always |
| `texture_room_holds`, `texture_room_deleted` | New textures the open frame had no room for, which end it before the operation runs again ([engine frames](../internals/mesa/frames.md#engine-frames)): its 160 texture holds were taken, or the textures it samples that the application deleted passed 32 MiB. Counted always |
| `pot_hits`, `pot_rebuilds` | POT shadows, the power-of-two twiddled copies that sampled-only textures are read from (a mipmapped NPOT chain's [rescaled levels](../internals/mesa/index.md#cpu-routes), a one-level power-of-two stride image): acquisitions (about one per sampled draw), and builds, the first and each rebuild of dirty levels. Reported with the `slab_*` keys |
| `apron_hits`, `apron_rebuilds`, `apron_bytes` | Apron copies of one-level NPOT REPEAT textures ([texture memory](../hardware/3d.md#texture-memory)): acquisitions (about one per sampled draw), rebuilds after the first build, and the bytes allocated for them since the start |

#### Declined regions

The first condition the frame part failed, by key:

| Key | Condition |
| --- | --- |
| `region_declined_colour` | The part did not begin from the target's colour |
| `region_declined_zs_load` | Its depth or stencil would need a load |
| `region_declined_mixed` | A mixed framebuffer |
| `region_declined_msaa` | Samples |
| `region_declined_twiddled` | A twiddled target |
| `region_declined_offset` | A target away from its storage's base |
| `region_declined_pitch` | Attachments of different pitches |
| `region_declined_format` | A format other than BGRA8 |

#### Reading the counts

The `slab_*`, `upload_bytes` and `*_seq` keys are absent from a sample taken while another thread
holds the buffer domain or after the screen is gone.

A draw that Gallium's `u_vbuf` drops because its upload buffer was refused never reaches the driver:
it appears as a refusal, not in `skipped_draws`.

A gap measures a client's pace, so a client that redraws only on demand also records long gaps.

Kernel logs are evaluated relative to a before-run baseline. Taint, interrupt counts, ACPI events
and runtime PM observations need their own interpretation; they are not pixel correctness or GPU
completion oracles.

Prefer errsites, normal kernel logging and opt-in function tracing when a device run needs more
observation. Use the [test guide](tests.md) for experimental procedures and evidence scope.

For image-producing work, retain raw results and compare them with an independent oracle. A
framebuffer screenshot establishes readable memory bytes. It does not by itself establish optical
LCD output, tearing, timing or hardware rendering.

On an unknown GPU outcome, stop submissions and keep resources in HOLD; a diagnostic error grants no
retry, reset, unload or release.

## Source-led hardware experiments

Freeze the question, inputs, selected source/build, expected output and comparison policy before a
device run. Retain the actual command invocation and child status, not only a wrapper result.

An oracle must not derive its expected image from the image under test. State any dependency on
earlier captures explicitly.

Alternative models remain diagnostic unless selected prospectively by a new experiment; they cannot
erase the original failure.
