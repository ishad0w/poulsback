# Glossary

## Buffer object

A buffer object owns storage and its synchronization state.
[Buffer object contract](../internals/kernel/memory.md#buffer-objects-and-per-file-address-spaces).

## Owner

Driver object that retains a resource, its identity and its release rules.

## Canonical object

The authoritative object retained by the driver; copying its fields does not copy its authority.

## Lease

A held reference permitting a specific use of a resource within one source epoch.

## Source epoch

The driver's one record of the bound SGX: a generation number and loss bits that stay set for the
boot. An SGX event that no owner admits, a failed system sleep, a reset and device removal record a
loss and advance the generation.

Each display GTT store group checks the epoch under its lock just before it writes (a typed window
also requires its exact generation), and a failed system sleep or removal also refuses the engine's
claim. An engine wedge leaves it as it is.
[Physical source boundary](../internals/kernel/memory.md#physical-source-transaction-boundary).

## Publication

An action that can make mappings or work visible to the device. Once it may have happened,
ordinary rollback is insufficient.

## Completion

A result associated with a particular job. Resource release also requires retirement and any
display release.

## CPU payload release

Disposal of copied input or preparation references after another owner has taken the required
custody. It does not imply queued cancellation, GPU retirement or display release.

## Worker action

Whether queue processing continues or stops with retained state. It is separate from the job's
error, fence and device-completion observations.

## Retirement

Proof that the job can no longer use its resources, including the required device drains and
mapping/cache retirement.

## HOLD

Keep the resources that hardware with an unknown outcome may still reach, with their references: no
retry, reset, unload or release.

For SGX (3D and 2D) HOLD lasts until reboot; a job timeout, BIF fault or out of memory the engine
cannot split resets the core instead, holding only the address spaces its jobs could reach
([SGX recovery](../architecture/lifetime.md#sgx-recovery)).

The decoder releases a failed picture's resources after a checked reset or suspension; when the
outcome of the decoder itself is unknown, its owners also stay held until reboot.

## Qualified

Validated for the recorded source, build, profile and test scope.

## Winsys

Gallium's interface to DRM buffers, device identity and synchronization.

## Other terms

| Term | Meaning | See |
| --- | --- | --- |
| BIF | The SGX bus interface through which graphics requesters access translated memory. | [Address translation](../hardware/memory.md) |
| Cedarview | The display controller of Cedar Trail (GMA 3600/3650). | [Kernel display](../internals/kernel/display.md#cedarview) |
| Core profile | The driver's record of what differs between its SGX cores. Code asks it for a value, never which core it runs on. | [GPU cores](../architecture/gpu-cores.md#the-core-profile) |
| CRTC | A KMS display controller with a mode and timing to which planes contribute images. | [Kernel display](../internals/kernel/display.md) |
| DDX | The X server's device-dependent display driver. | [Xorg internals](../internals/xorg.md) |
| DPM | The SGX parameter memory manager used by tiled rendering. | [Native 3D](../hardware/3d.md) |
| Fence | A completion object that can also carry an error from the work it represents. | [Execution](../internals/kernel/execution.md) |
| GTT | The graphics translation table used to map display addresses for scanout. | [Graphics and display memory](../hardware/memory.md) |
| ISP | The image synthesis processor, part of SGX rasterization and depth processing. | [3D pipeline](../hardware/3d.md) |
| KMS | Kernel mode setting, the DRM API for configuring outputs, controllers and planes. | [Kernel display](../internals/kernel/display.md) |
| MSVDX | The hardware video decoder used by Poulsback's VA-API implementation. | [Video](../internals/video/va-driver.md) |
| MTX | The processor that runs the firmware inside MSVDX. | [Video firmware](../hardware/video-firmware.md) |
| PDS | The programmable data sequencer that delivers inputs and launches shader work. | [Shader hardware](../hardware/shaders.md) |
| Phase | A part of an SGX545 shader program, which is a chain of them; each says what it waits for. | [Shader compiler](../internals/compiler/index.md#phases) |
| PRIME | The DRM interface for sharing buffer storage across file or driver boundaries using dma-buf. | [Kernel memory](../internals/kernel/memory.md) |
| Scanout | Reading an image for display as the output is refreshed. | [Display hardware](../hardware/display.md) |
| SGX535 | The graphics core of GMA 500 and GMA 600. The driver's 3D and 2D jobs run on it. | [Native 3D](../hardware/3d.md) |
| SGX545 | The graphics core of Cedar Trail (GMA 3600/3650), with [limits of its own](../using/limits.md#cedar-trail). | [GPU cores](../architecture/gpu-cores.md) |
| Sync object | A DRM object through which a client passes a fence between operations. | [Userspace ABI](uapi.md) |
| TA | The tile accelerator, which prepares geometry for rasterization in tiles. | [Native 3D](../hardware/3d.md) |
| USE | The shader execution engine of the SGX cores. | [Shader hardware](../hardware/shaders.md) |
| VLD | Variable-length decoding, the VA entry point used for compressed picture data. | [Video](../internals/video/va-driver.md) |
