# Configuration

The kernel module controls engine power and diagnostics. The GL or VA
client controls its own tracing, and the X server selects the DRM device. Apply a setting in
the process or module that reads it.

## Kernel module

| Parameter | Default and scope | Effect |
| --- | --- | --- |
| `cpu_power_control` | `N`, read-only, selected at module load | `Y` adds the [CPU power controls](../hardware/cpu-power.md#switching-the-controls-on) on a supported Atom CPU; off, the CPU stays as the BIOS set it. |
| `debug` | `0`, writable by an administrator | A bitmask selects diagnostic categories. Error-site counts remain available at zero. See [modes and outputs](../using/troubleshooting.md#modes-and-outputs) for the bits, outputs and costs. |
| `gpu_idle_off_ms` | `-1`, writable at runtime | On platforms with a switchable SGX power island, the default idle delay is 1000 ms. Zero keeps it powered. The parameter has no effect on Poulsbo; a positive value there is logged once per value. |
| `gpu_recovery` | Enabled, selected at module load | A job timeout, a BIF fault or an out of memory the engine cannot split resets the SGX core ([SGX recovery](../architecture/lifetime.md#sgx-recovery)). Disabled, every such loss is a HOLD until reboot, a diagnostic switch. |
| `mk` | Enabled, selected at module load | The resident SGX microkernel handles the device events. Disabling it selects the host-driven diagnostic path. |
| `video_fw` | `poulsback`, read-only, applies at the first firmware load | `poulsback`, the built-in MTX firmware, is the only accepted value. Any other value is refused with one error line and leaves video disabled. Query the running decoder for its codec capabilities. See [video firmware](../hardware/video-firmware.md). |
| `video_replay_every` | `0`, writable at runtime; probe modules only | Exists only in a self-check probe module (`tools/build-kernel.py --selfcheck`), never in the product module: every Nth completed picture that a [bit-26 resubmit](../internals/video/va-driver.md#completion-recovery-and-hold) could replay is reset (the decoder's firmware reloaded) and decoded again, so a probe can compare the two decodes. `0` turns it off. |

The [engine](../../kernel/engine/poulsback_engine.c),
[debug control](../../kernel/debug/sgx535_debug.c),
[video firmware loader](../../kernel/video/poulsback_msvdx_fw.c),
[video decoder](../../kernel/video/poulsback_video.c) and
[CPU power control](../../kernel/cpu/poulsback_cpu_power_control.c) declare the accepted settings.

## Userspace

A process that gained privileges when it started, such as an X server that keeps root rights through
the setuid `Xorg.wrap`, ignores these variables.

- `POULSBACK_TRACE` enables client diagnostic messages when nonempty and not beginning with `0`.
  Set it in the environment of the client whose activity you want to observe. See the [diagnostic guide](../development/diagnostics.md).
- `POULSBACK_METRICS` gives the base path for Gallium metrics. A nonempty value enables output.
  The client appends its process ID to the path so separate processes write separate files.
  See the [metrics writer](../../src/gallium/mesa/poulsback/poulsback_metrics.c) for the record fields.
- `POULSBACK_VA_READBACK=cpu` makes the VA driver read decoded surfaces with the CPU alone, without
  the 2D core's copy ([reading decoded
  surfaces](../internals/video/va-driver.md#reading-decoded-surfaces)).
- `POULSBACK_NO_CONTINUATION` is a test option that the release build ignores; only a driver built
  from a Mesa archive configured with `-Dpoulsback-selfcheck=true` reads it, once a process. See the
  [diagnostic guide](../development/diagnostics.md#withholding-the-continuation).

## Xorg and XLibre

The packaged X11 driver normally matches its DRM device automatically. To select a specific
card, the server's `Device` section accepts `Option "kmsdev" "/dev/dri/card0"`. Use the node
for the card that drives the intended output. The [DDX](../internals/xorg.md) owns display
and presentation decisions after the server opens the node.

## Platform and loss

Firmware and BIOS settings vary by machine; see [platform observations](../hardware/platforms.md)
and [Devices](../devices/index.md). A lost engine or
unknown hardware outcome requires its resources to remain in HOLD; settings are not a recovery
mechanism. See [engine loss](../internals/kernel/execution.md#the-loss),
[display](../internals/kernel/display.md) and [video ownership](../internals/video/va-driver.md#ownership-and-error-handling).
