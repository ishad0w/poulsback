# Device metrics

This registry defines every `Metric ID` allowed in per-device measurement tables under
[Devices](../devices/index.md). Each ID fixes its owning section, its unit and the procedure that
produces it
so tables from different device pages can be aggregated directly without unit conversion or text
parsing.

## Measurement rules

- **Latest value only:** each `(Metric ID, Variant, OS / stack, Conditions)` key holds one row
  with the latest verified median; earlier values stay in the page's history across releases.
- **Scalar values:** `Value` holds a single decimal number (median) or `—` when no median is
  recorded yet. Put sample counts, ranges and context in `Notes`.
- **Canonical conditions:** run on AC power, with `debug=0`, the `performance` CPU frequency
  governor where available, warm runs after boot activity settles, no background polling and stock
  clocks/hardware. Write `baseline` in `Conditions` when those hold. Any deviation or hardware
  nuance is written as comma-separated, alphabetically sorted `key=value` tokens (for example
  `compositor=labwc`, `fast-strings=off`, `gpu-clock=266MHz`, `prochot=off`, `readback=cpu`).
- **Applicable hardware:** on Cedar Trail, which has no 2D core, metrics of the 2D core do
  not apply.
- **Lifecycle:** `active` metrics are current; `deprecated` metrics remain valid for existing
  device rows whose hardware was not re-tested, while new submissions use the replacement metric.
- **A/B rationales stay in component docs:** before-and-after experiments that justify a driver
  design choice remain in `docs/hardware/` and `docs/internals/`; device pages record the shipping
  driver's current numbers.

## Metric catalog

| Metric ID | Section | Unit | Status | Procedure and notes |
| --- | --- | --- | --- | --- |
| `display.panel.refresh` | Display | Hz | active | Active LVDS panel refresh rate from firmware timing or measured frame period. |
| `display.panel.msc-interval` | Display | us | active | Measured vblank interval between consecutive MSC ticks. |
| `gfx.2d.x11-copy` | Graphics | ops/s | active | `2D/x11-copy` throughput from the [benchmark collection](../../benchmark/README.md). |
| `gfx.3d.gears-metrics` | Graphics | fps | active | `3D/metrics` 10 s swap-interval-0 rate from the [benchmark collection](../../benchmark/README.md). |
| `gfx.3d.poulscube-timed` | Graphics | fps | active | `3D/poulscube-timed` 24 s target run median FPS from the [benchmark collection](../../benchmark/README.md). |
| `gfx.mesa.texsubimage-l8-720p` | Graphics | ms | active | Median `glTexSubImage2D` L8 upload time for a 1280×720 texture. |
| `gfx.mesa.texsubimage-l8-1080p` | Graphics | ms | active | Median `glTexSubImage2D` L8 upload time for a 1920×1080 texture. |
| `gfx.mesa.draw-20k-rebase` | Graphics | ms | active | Median draw time for a 20,000-triangle buffer with vertex rebase. |
| `gfx.x11.gtk3-frame-uncomp` | Graphics | ms | active | Median uncomposited GTK 3 X11 frame time. |
| `gfx.sgx.usse-inst-rate` | Graphics | Minst/s | active | Measured SGX535 USSE throughput in millions of instructions per second. |
| `gfx.sgx.vertex-loop-rate` | Graphics | Minst/s | active | Instructions a second of a vertex program's loop over an array in local memory, all instances together, from the time of two round counts; vertex loops are priced by it ([loop budget](../internals/compiler/index.md#the-per-draw-cap)). |
| `gfx.sgx.loop-occupancy-alu` | Graphics | x | active | Per-round time of a capped ALU-body loop drawn as 16 pixel instances (4 x 4), over its time per instance at full occupancy (64 x 64 and larger); the cap's N_occ rests on it ([loop budget](../internals/compiler/index.md#the-per-draw-cap)). |
| `gfx.sgx.loop-occupancy-tex` | Graphics | x | active | The same ratio for a texture-body loop whose reads miss the cache. |
| `gfx.mk.poll-iter` | Graphics | ns | active | Measured resident microkernel poll-loop iteration period. |
| `video.wc-read.sse2` | Video | MB/s | active | Median 720p NV12 read from a write-combined BO with 16-byte SSE2 loads. |
| `video.wc-read.glibc-memcpy` | Video | MB/s | active | Median 720p NV12 read from a write-combined BO via glibc `memcpy`. |
| `video.wc-read.rep-movsl` | Video | MB/s | active | Median 720p NV12 read from a write-combined BO via `rep movsl`. |
| `video.wc-read.rep-movsb` | Video | MB/s | active | Median 720p NV12 read from a write-combined BO via `rep movsb`. |
| `video.readback.2d-720p` | Video | ms | active | Median 2D-staged readback submission to signal, 720p NV12 (stride 2048). |
| `video.readback.2d-1080p` | Video | ms | active | Median 2D-staged readback submission to signal, 1080p NV12 (stride 2048). |
| `video.readback.wc-720p` | Video | ms | active | Median CPU 16-byte SSE2 read from WC memory, 720p NV12. |
| `video.readback.wc-1080p` | Video | ms | active | Median CPU 16-byte SSE2 read from WC memory, 1080p NV12. |
| `video.readback.wb-memcpy-720p` | Video | ms | active | Median CPU `memcpy` out of the write-back stage, 720p NV12. |
| `video.readback.wb-memcpy-1080p` | Video | ms | active | Median CPU `memcpy` out of the write-back stage, 1080p NV12. |
| `video.gst-x11.720p-va-fps` | Video | fps | active | GStreamer `vah264dec` into `xvimagesink sync=false`, 720p30 H.264, 12 s warm run. |
| `video.gst-x11.720p-va-cpu` | Video | % | active | Whole-system CPU busy during GStreamer 720p30 VA playback into `xvimagesink`. |
| `video.gst-x11.720p-sw-fps` | Video | fps | active | GStreamer software H.264 decode into `xvimagesink`, 720p30 comparison. |
| `video.gst-x11.1080p-va-fps` | Video | fps | active | GStreamer `vah264dec` into `xvimagesink sync=false`, 1080p30 H.264, 12 s warm run. |
| `video.ffmpeg.hwdownload-720p-cpu` | Video | s | active | FFmpeg `-hwaccel vaapi -vf hwdownload` CPU time over 300 frames of 720p H.264. |
| `video.ffmpeg.hwdownload-1080p-wall` | Video | s | active | FFmpeg `-hwaccel vaapi -vf hwdownload` wall time over 300 frames of 1080p H.264. |
| `video.mpv.vaapi-copy-720p-wall` | Video | s | active | mpv `vaapi-copy` wall time over 300 frames of 720p H.264. |
| `video.msvdx.bit26-resubmit` | Video | ms | active | Median recovery time for an MSVDX bit-26 resubmit. |
| `video.msvdx.mtx-clock` | Video | MHz | active | Measured MSVDX MTX clock frequency. |
| `video.msvdx.ev-poll` | Video | ns | active | Measured MSVDX slice-engine event-poll loop period. |
| `power.gpu.idle-save` | Sleep and power | mW | active | Whole-board idle power reduction with the GPU island powered off. |
| `power.gpu.island-wake` | Sleep and power | ms | active | Latency to power up the GPU island from idle. |
| `sleep.s3.resume` | Sleep and power | s | active | Wall time from S3 wake until graphics are ready. |

## Table schema

Measurement tables placed inside `Display`, `Graphics`, `Video` or `Sleep and power` on a device
page must use these exact eight columns:

```text
| Metric ID | Variant | Value | Unit | OS / stack | Conditions | Version / Commit | Notes |
```

- `Variant` matches an entry in `Observed variants`, or `—` when the page has one variant or the
  measurement applies across variants.
- `Version / Commit` holds the first release that contains the measured code, as its
  release/package version such as `0.20261217.39941` or `v0.1.0`, or `—`. Commit hashes are
  refused: the public history is not the development history, so a hash would name nothing.
- `Unit` cells intentionally use plain ASCII symbols (such as `us` for microseconds) so scripts can
  match them reliably; prose and `Notes` may use typographic units (`µs`).
- Every row's `(Metric ID, Variant, OS / stack, Conditions)` tuple must be unique on its page.
