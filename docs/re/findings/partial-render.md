# Partial rendering

<a id="emgd-partial-render-program"></a>

On SGX535, a parameter-pool pressure event is distinct from final raster
completion. The driver has to preserve the affected scene, backing and any
depth or stencil state across a partial raster. The current implementation is
described in [the kernel
engine](../../internals/kernel/engine.md#out-of-memory-and-partial-renders). The source and host
tests below describe the project's implementation and modeled ordering.

## Program map

The [SGX firmware chapter](../methods.md#firmware-identity) identifies the selected EMGD initializer.
The initializer's embedded programs are a comparison source. Their identities
alone do not establish entry into a program during a pool-pressure event.

In the selected static Linux EMGD path (B), a TE threshold step is separate from abort and DPM
handoff. If the TA finishes after threshold steps, a terminal handoff can raster the whole scene
from the other DPM context. Its later raster kick is completion-only.

The comparison describes control flow in that selected image; it leaves runtime branch selection and
final retirement outside its scope.

## OOM and partial-render sequence

The [engine](../../../kernel/engine/poulsback_engine.c) distinguishes a
threshold step from an abort and a partial raster. It waits for the appropriate
event before handing off the DPM context or restarting the TA. A threshold
step can make more pages available without performing a raster. Aborting the
TA for a partial raster leaves the scene live.

A partial raster needs its
scene and DPM state, plus the selected depth and stencil load/store state.
Prepare those inputs before the raster kick. The [SPM builder
fixture](../../../tests/unit/test_sgx535_spm.c) exercises the render state,
requester admission and saved plane choices on the host (S).

The whole-scene and partial paths have different completion handling. An
intermediate raster or a restarted TA does not complete the user's job.
[HW-DPM-001 and HW-DPM-002](../register.md#hw-dpm-001--device-owned-storage)
describe the memory and context ownership. The observed draw-mask behavior
across a partial render has its own scope (T).

[HW-RASTER-006](../register.md#hw-raster-006--the-draw-mask-across-a-partial-render)

### Scope of a continued scene

The open SPM builder fixture checks the chosen requester, context and depth/stencil plane
programming (S). A matched device observation on the
[Dell](../../devices/netbooks/dell-inspiron-1210.md#graphics) tracks mask membership through a split
(T): the
selected F32Z scratch preserves membership into the continuation. The packed depth comparison lacks
that bit.

The current product checks the scratch owner before accepting a cut-mask draw that can split. The
complete rules for context separation, restoration and release are independent of matching the
rendered pixels.

A scene's first partial and its final ordinary raster can have different attachment and scratch
choices. Record both, along with the specific action that produced each event.

A threshold step can resume TA without a raster. An abort starts a separate completion path and
keeps the scene reachable. One restored image does not qualify all requester combinations, retries
or final release. [Driver builder fixture](../../../tests/unit/test_sgx535_spm.c)

## Limits

The source and host fixtures establish the paths represented by this
implementation. Each hardware result applies to the named run and pressure
case. A fence signalled with an error leaves resources in custody while final
GPU use is unknown. See [kernel memory lifetime](../../internals/kernel/memory.md#memory-locking-and-lifetime)
and [evidence availability](../methods.md#checking-a-hardware-claim).

## How we know this

[DPM storage](../register.md#hw-dpm-001--device-owned-storage),
[two DPM contexts](../register.md#hw-dpm-002--the-two-dpm-contexts)
and [restored draw mask](../register.md#hw-raster-006--the-draw-mask-across-a-partial-render).
