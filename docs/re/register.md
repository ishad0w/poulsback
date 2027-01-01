# Hardware claim register

<a id="gpu-hardware-reference"></a>

This register links each hardware claim to the page that explains its conditions,
units and limits. Each claim carries one of four evidence marks:

- **T:** a project trace or experiment.
- **S:** a public specification or an open implementation.
- **B:** evidence from a matched vendor driver or firmware.
- **H:** a hypothesis whose owner describes a discriminating observation.

An ID never changes. An `-H` ID began as a hypothesis; its evidence column holds the class it has.

The claims about the SGX545 and about Cedarview, Cedar Trail's display controller, have
[a page of their own](register-sgx545.md).

See the [evidence methods](methods.md) and
[source profiles](sources.md).

## Frame data flow

Follow [geometry to image storage](../hardware/3d.md#geometry-to-image-storage) and
[image storage to the output](../hardware/display.md#pipes-and-planes).

## Engines and reference profiles

The [platform guide](../hardware/platforms.md) identifies the chipsets behind the register, and
[Devices](../devices/index.md) lists each tested board's hardware profile and some of its witnessed
claims.

### Windows reference profiles

The [embedded Windows profile](sources.md#windows-emgd-3398) and
[retail Windows profile](sources.md#windows-retail-2030) identify their
respective driver families.

### Source selection

The [methods guide](methods.md) explains how to match producer, consumer
and device.

## Memory and address domains

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-addr-001--display-and-sgx-translation"></a>HW-ADDR-001 | Display and SGX translation | S | [Address domains](../hardware/memory.md#translation-systems) |
| <a id="hw-addr-002--sgx-pages-and-typed-va-windows"></a>HW-ADDR-002 | SGX pages and typed VA windows | S | [Address domains](../hardware/memory.md#sgx-pages-and-va-windows) |
| <a id="hw-dpm-001--device-owned-storage"></a>HW-DPM-001 | Device-owned scene storage | S | [Native 3D](../hardware/3d.md#dpm-scene-storage) |
| <a id="hw-dpm-002--the-two-dpm-contexts"></a>HW-DPM-002 | The two DPM contexts | T | [Native 3D](../hardware/3d.md#dpm-scene-storage) |
| <a id="hw-cache-002--wb-coherence-on-the-2d-core"></a>HW-CACHE-002 | WB coherence on the 2D core | T | [Address domains](../hardware/memory.md#visibility-and-handoffs) |
| <a id="hw-cache-003--wb-vertex-and-index-reads"></a>HW-CACHE-003 | WB vertex and index reads | T | [Address domains](../hardware/memory.md#visibility-and-handoffs) |
| <a id="hw-addr-003--directory-routing-and-invalidation"></a>HW-ADDR-003 | Directory routing and invalidation | T | [Address domains](../hardware/memory.md#requester-routing) |
| <a id="hw-addr-004--2d-requesters"></a>HW-ADDR-004 | 2D requester routing and address window | T | [Address domains](../hardware/memory.md#requester-routing) |
| <a id="hw-addr-005--render-to-copy-handoff"></a>HW-ADDR-005 | Render-to-copy handoff | T | [Address domains](../hardware/memory.md#visibility-and-handoffs) |
| <a id="hw-addr-006--2d-work-during-raster"></a>HW-ADDR-006 | 2D work during raster | T | [Address domains](../hardware/memory.md#requester-routing) |
| <a id="hw-addr-007--late-ta-requester-access"></a>HW-ADDR-007 | Late TA-requester access | T | [Address domains](../hardware/memory.md#requester-routing) |
| <a id="hw-addr-008--edm-protected-pages"></a>HW-ADDR-008 | EDM-protected pages | T | [Address domains](../hardware/memory.md#resident-program-protection) |
| <a id="hw-addr-009--read-only-pages"></a>HW-ADDR-009 | Read-only pages: the PTE bit's meaning | H | [Address domains](../hardware/memory.md#read-only-pages) |
| <a id="hw-addr-010--fault-causes"></a>HW-ADDR-010 | Fault status bit 14 set: no valid page | T | [Address domains](../hardware/memory.md#fault-causes) |
| <a id="hw-addr-011"></a>HW-ADDR-011 | Aperture base without a BAR | S | [Address domains](../hardware/memory.md#display-aperture) |
| <a id="hw-addr-h001"></a>HW-ADDR-H001 | Fault status bit 14 clear with a requester bit set: the page refused the access | H | [Address domains](../hardware/memory.md#fault-causes) |
| <a id="hw-2d-001--rectangle-sizes"></a>HW-2D-001 | Rectangle sizes and ROP coverage | T | [Native 2D](../hardware/2d.md#rectangle-execution) |
| <a id="hw-2d-002--signed-stride"></a>HW-2D-002 | Signed stride and encoder bounds | S | [Native 2D](../hardware/2d.md#general-raster-interface) |
| <a id="hw-2d-003--per-command-ordering"></a>HW-2D-003 | Per-command ordering | T | [Native 2D](../hardware/2d.md#command-visibility-and-completion) |
| <a id="hw-2d-004--the-scratch-tail"></a>HW-2D-004 | Scratch tail | T | [Native 2D](../hardware/2d.md#command-visibility-and-completion) |
| <a id="hw-2d-005--shared-throughput"></a>HW-2D-005 | Shared throughput | T | [Native 2D](../hardware/2d.md#rectangle-execution) |
| <a id="hw-2d-006--destination-alignment"></a>HW-2D-006 | Destination alignment | T | [Native 2D](../hardware/2d.md#rectangle-execution) |
| <a id="hw-2d-007--premultiplied-over"></a>HW-2D-007 | Premultiplied Over, with pixman's rounding | T | [Native 2D](../hardware/2d.md#measured-overs) |
| <a id="hw-2d-008--turned-copies"></a>HW-2D-008 | Copies turned by 180 degrees | T | [Native 2D](../hardware/2d.md#measured-turned-copies) |
| <a id="hw-bus-001--one-in-order-memory-controller"></a>HW-BUS-001 | One in-order memory controller, no graphics or video priority class (Poulsbo; Oak Trail assumed) | S | [Shared memory bus](../hardware/memory-bus.md#one-memory-controller-in-arrival-order) |
| <a id="hw-bus-002--decode-slows-and-fails-under-composited-load"></a>HW-BUS-002 | Decode slows and fails under composited SGX load (the vendor-firmware comparison is B) | T | [Shared memory bus](../hardware/memory-bus.md#observations) |

## Startup, execution and completion

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-boot-001--engine-identity"></a>HW-BOOT-001 | Engine identity and startup DMS configuration | S | [Platforms](../hardware/platforms.md#graphics-identity) |
| <a id="hw-boot-002--isp-reset"></a>HW-BOOT-002 | ISP reset pair | B | [Native 3D](../hardware/3d.md#raster-start-and-completion) |
| <a id="hw-boot-003--source-specific-reset-addresses"></a>HW-BOOT-003 | Windows reset-address interpretation | H | [Platforms](../hardware/platforms.md#reset-profiles) |
| <a id="hw-boot-004--reset-field-roles"></a>HW-BOOT-004 | Matched reset-field roles | B | [Platforms](../hardware/platforms.md#reset-profiles) |
| <a id="hw-boot-005--bif-pause-before-the-soft-reset"></a>HW-BOOT-005 | BIF pause before soft reset | B | [Resident microkernel](../hardware/microkernel.md#start-up) |
| <a id="hw-boot-006--core-reset-and-requester-drain"></a>HW-BOOT-006 | Core reset after a loss and the drain of requests in flight (sequence B; at least 30 recoveries on three Poulsbo boards and 4 on the Q550/C T; the drain never ran) | B | [Platforms](../hardware/platforms.md#core-reset-after-a-loss) |
| <a id="hw-boot-007--fault-latches-read-zero-in-reset"></a>HW-BOOT-007 | BIF fault and request latches read 0 while every unit is in reset | T | [Platforms](../hardware/platforms.md#core-reset-after-a-loss) |
| <a id="hw-irq-001--status-domains"></a>HW-IRQ-001 | Interrupt status domains | S | [Resident microkernel](../hardware/microkernel.md#event-ownership) |
| <a id="hw-irq-003--dell-idle-state-timing"></a>HW-IRQ-003 | Dell idle-state timing | T | [Platforms](../hardware/platforms.md#poulsbo-timing) |
| <a id="hw-irq-h001"></a>HW-IRQ-H001 | Missed HPET broadcast as a stall cause | H | [Platforms](../hardware/platforms.md#poulsbo-timing) |
| <a id="hw-comp-001--event-and-cache-fields"></a>HW-COMP-001 | Event and cache fields | S | [Resident microkernel](../hardware/microkernel.md#event-ownership) |
| <a id="hw-comp-002--2d-completion"></a>HW-COMP-002 | 2D completion | T | [Native 2D](../hardware/2d.md#command-visibility-and-completion) |
| <a id="hw-ret-001--resource-last-use"></a>HW-RET-001 | Resource last use | S | [Address domains](../hardware/memory.md#withdrawal-and-last-use) |
| <a id="hw-ret-002--windows-cleanup-acknowledgement"></a>HW-RET-002 | Windows cleanup acknowledgement | B | [Address domains](../hardware/memory.md#withdrawal-and-last-use) |

## USE banks and PDS addressing

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-link-001--code-bank-units"></a>HW-LINK-001 | Code-bank units | S | [Shaders](../hardware/shaders.md#code-banks-and-entry-units) |
| <a id="hw-link-002--engine-bank-policy"></a>HW-LINK-002 | Engine bank policy | S | [Shaders](../hardware/shaders.md#code-banks-and-entry-units) |
| <a id="hw-link-003--task-entries"></a>HW-LINK-003 | Task entries | S | [Shaders](../hardware/shaders.md#code-banks-and-entry-units) |
| <a id="hw-link-h001"></a>HW-LINK-H001 | USE programs inside one 32 KiB code window | S | [Shaders](../hardware/shaders.md#code-banks-and-entry-units) |
| <a id="hw-link-004--windows-registration"></a>HW-LINK-004 | Windows bank registration | B | [Shaders](../hardware/shaders.md#code-banks-and-entry-units) |
| <a id="hw-pds-001--pds-pointer-units"></a>HW-PDS-001 | PDS pointer units | S | [Shaders](../hardware/shaders.md#pds-addresses-and-data) |
| <a id="hw-pds-002--vertex-dma"></a>HW-PDS-002 | Vertex DMA | S | [Shaders](../hardware/shaders.md#vertex-fetch-and-outputs) |
| <a id="hw-pds-003--position-and-color-transport"></a>HW-PDS-003 | Position and colour transport | S | [Shaders](../hardware/shaders.md#vertex-fetch-and-outputs) |
| <a id="hw-pds-004--color0-iteration"></a>HW-PDS-004 | COLOR0 iteration | S | [Shaders](../hardware/shaders.md#fragment-inputs-and-texture-issues) |
| <a id="hw-pds-005--state-allocation"></a>HW-PDS-005 | State allocation | B | [Native 3D](../hardware/3d.md#state-object-extents) |

## Varyings, fragment programs and depth

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-shader-011--vertex-execution"></a>HW-SHADER-011 | Vertex execution | T | [Shaders](../hardware/shaders.md#vertex-fetch-and-outputs) |
| <a id="hw-shader-012--fragments-and-window-state"></a>HW-SHADER-012 | Fragments and window state | T | [Native 3D](../hardware/3d.md#isp-and-depth-storage) |
| <a id="hw-shader-013--vertex-task-instances"></a>HW-SHADER-013 | Vertex task instances | T | [Shaders](../hardware/shaders.md#vertex-task-instances) |
| <a id="hw-shader-014--vertex-attribute-unpack"></a>HW-SHADER-014 | Vertex attribute unpack | T | [Shaders](../hardware/shaders.md#vertex-fetch-and-outputs) |
| <a id="hw-shader-015--stencil-updates-under-a-cut-draw-mask"></a>HW-SHADER-015 | Stencil under a cut draw mask | B | [Native 3D](../hardware/3d.md#stencil-and-the-draw-mask) |
| <a id="hw-shader-h001"></a>HW-SHADER-H001 | Stencil-writing draws under a cut take punch-through | T | [Native 3D](../hardware/3d.md#stencil-and-the-draw-mask) |
| <a id="hw-shader-016--local-memory-words"></a>HW-SHADER-016 | Local-memory load, store and fence words | B | [Compiler](../internals/compiler/vertex.md#local-memory-encoding) |
| <a id="hw-shader-017--fmad-rounding"></a>HW-SHADER-017 | Rounding of FMAD's product and sum | T | [Compiler](../internals/compiler/fragment.md#the-usses-arithmetic) |
| <a id="hw-shader-018--movc-tests"></a>HW-SHADER-018 | MOVC's and TEST's four tests of special values | T | [Compiler](../internals/compiler/fragment.md#comparisons) |
| <a id="hw-shader-019--min-and-max"></a>HW-SHADER-019 | MIN and MAX of zeros of either sign, denormals and a NaN | T | [Compiler](../internals/compiler/fragment.md#the-usses-arithmetic) |
| <a id="hw-shader-020--per-instance-pixels-with-a-second-phase"></a>HW-SHADER-020 | Per-instance pixels with a second phase | T | [Vertex fetch and output](findings/vertex-fetch-and-output.md#per-instance-mode-with-a-second-phase) |
| <a id="hw-shader-021--declared-temporaries"></a>HW-SHADER-021 | The number of temporaries a task declares changes a program's speed, most at multiples of 16 | T | [Shaders](../hardware/shaders.md#declared-temporaries) |
| <a id="hw-shader-h002"></a>HW-SHADER-H002 | Local loads in flight and the pipe register | H | [Compiler](../internals/compiler/vertex.md#vertex-ir-local-memory) |
| <a id="hw-shader-h003"></a>HW-SHADER-H003 | An absolute `stad.skipinv.bpcache` in uniform flow from every pixel instance on both pipes to one dword stores without a fault or hang, and the CPU reads the value through a snooped write-back page after the job's fence | H | [Compiler](../internals/compiler/index.md#truncation-reports) |
| <a id="hw-shader-h004"></a>HW-SHADER-H004 | A texture read takes its coordinates, LOD and gradients at issue | H | [Compiler](../internals/compiler/fragment.md#fmad-fusion-and-reads) |
| <a id="hw-raster-006--the-draw-mask-across-a-partial-render"></a>HW-RASTER-006 | Draw mask across a partial render | T | [Native 3D](../hardware/3d.md#stencil-and-the-draw-mask) |
| <a id="hw-raster-002--vendor-target-state"></a>HW-RASTER-002 | Matched Windows target-state coupling | B | [Native 3D](../hardware/3d.md#geometry-and-raster-conventions) |
| <a id="hw-raster-003--clipping-and-culling"></a>HW-RASTER-003 | Clipping and culling | T | [Native 3D](../hardware/3d.md#geometry-and-raster-conventions) |
| <a id="hw-raster-007--edge-tie-rule"></a>HW-RASTER-007 | Edge-tie rule under the driver's raster state | T | [Native 3D](../hardware/3d.md#rasterization-conventions) |
| <a id="hw-raster-004--point-size"></a>HW-RASTER-004 | Point size | T | [Native 3D](../hardware/3d.md#points-and-outlines) |
| <a id="hw-pnt-001--point-sprite-coordinates"></a>HW-PNT-001 | Point-sprite coordinates | T | [Native 3D](../hardware/3d.md#points-and-outlines) |
| <a id="hw-raster-005--polygon-mode-outlines"></a>HW-RASTER-005 | Polygon mode outlines | T | [Native 3D](../hardware/3d.md#points-and-outlines) |
| <a id="hw-raster-h001"></a>HW-RASTER-H001 | Viewport sign as outline-edge selector | T | [Native 3D](../hardware/3d.md#points-and-outlines) |
| <a id="hw-viewport-001--depth-viewport"></a>HW-VIEWPORT-001 | Depth viewport | B | [Native 3D](../hardware/3d.md#geometry-and-raster-conventions) |
| <a id="hw-tex-001--a-mipmapped-cubes-face-step"></a>HW-TEX-001 | Mipmapped cube face step | T | [Shaders](../hardware/shaders.md#cube-and-volume-layout) |
| <a id="hw-tex-002--twiddled-render-targets"></a>HW-TEX-002 | Twiddled render targets | T | [Shaders](../hardware/shaders.md#pixel-back-end) |
| <a id="hw-tex-003--texture-coordinate-sizes"></a>HW-TEX-003 | Texture coordinate sizes | T | [Shaders](../hardware/shaders.md#fragment-inputs-and-texture-issues) |
| <a id="hw-tex-004--pbe-target-forms"></a>HW-TEX-004 | PBE target forms | T | [Shaders](../hardware/shaders.md#pixel-back-end) |
| <a id="hw-tex-005--a-cube-of-a-side-that-is-not-a-power-of-two"></a>HW-TEX-005 | Non-power-of-two cube layout | S | [Shaders](../hardware/shaders.md#cube-and-volume-layout) |
| <a id="hw-tex-006--a-padded-volumes-level-words"></a>HW-TEX-006 | Padded volume level words | S | [Shaders](../hardware/shaders.md#cube-and-volume-layout) |
| <a id="hw-tex-h001"></a>HW-TEX-H001 | Padded level and temporary sampler-state behavior | T | [Shaders](../hardware/shaders.md#cube-and-volume-layout) |
| <a id="hw-tex-007--linear-sub-texel-step"></a>HW-TEX-007 | LINEAR sub-texel step | T | [Shaders](../hardware/shaders.md#linear-sampling-precision) |
| <a id="hw-tex-008--srgb-under-a-linear-filter"></a>HW-TEX-008 | sRGB under a LINEAR filter | T | [Shaders](../hardware/shaders.md#srgb-under-a-linear-filter) |
| <a id="hw-tex-h002"></a>HW-TEX-H002 | Fixed-point truncation and coordinate delivery | T | [Shaders](../hardware/shaders.md#linear-sampling-precision) |
| <a id="hw-tex-h003"></a>HW-TEX-H003 | Precision of the coordinates and gradients that the pixel PDS issues | T | [Resources](../internals/mesa/resources.md#npot-chain-within-one-period) |
| <a id="hw-depth-h001"></a>HW-DEPTH-H001 | Lossless delivery of native window depth before D24 conversion | T | [Depth evidence](findings/depth-contract.md#selecting-a-pre-d24-observation) |
| <a id="hw-raster-h002"></a>HW-RASTER-H002 | Iterator precision and PACK rounding | T | [Shaders](../hardware/shaders.md#iterators-and-texture-issues) |
| <a id="hw-raster-h003"></a>HW-RASTER-H003 | A flat colour-class iteration (DOUTI FLATSHADE vertex 2, USECOLFLOAT) is exact in an MTE Gouraud-shade draw | H | [Draw state](../internals/mesa/draw-state.md#constants-flat-shading-and-ownership) |

## Firmware, display timing and power

### VBIOS and panel data

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-fw-001"></a>HW-FW-001 | VBT and connector EDID | B | [Display](../hardware/display.md#panel-timing) |
| <a id="hw-fw-004"></a>HW-FW-004 | Selected Dell panel firmware profile | B | [Display](../hardware/display.md#panel-timing) |
| <a id="hw-fw-005"></a>HW-FW-005 | Raw panel timing versus EDID template | B | [Display](../hardware/display.md#panel-timing) |

### Display GTT and stolen memory

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-fw-006"></a>HW-FW-006 | Open driver stolen-memory GTT geometry | S | [Address domains](../hardware/memory.md#translation-systems) |

### Display pipes and scanout

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-disp-001"></a>HW-DISP-001 | Dell pipe assignment and disabled reads | T | [Display](../hardware/display.md#pipes-and-planes) |
| <a id="hw-disp-002"></a>HW-DISP-002 | Dell scanout mapping | T | [Display](../hardware/display.md#scanout-mapping-and-retirement) |
| <a id="hw-disp-003"></a>HW-DISP-003 | Vblank, cursor and palette | S | [Display](../hardware/display.md#pipes-and-planes) |
| <a id="hw-disp-004"></a>HW-DISP-004 | Dell frame-counter boundary | T | [Display](../hardware/display.md#scanout-mapping-and-retirement) |
| <a id="hw-disp-005"></a>HW-DISP-005 | Dell plane-base latch | T | [Display](../hardware/display.md#scanout-mapping-and-retirement) |
| <a id="hw-disp-006"></a>HW-DISP-006 | Plane transitions on a running pipe | B | [Display](../hardware/display.md#pipes-and-planes) |
| <a id="hw-disp-007"></a>HW-DISP-007 | Framebuffer bounds | S | [Display](../hardware/display.md#pipes-and-planes) |

### Display overlay

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-ovl-001"></a>HW-OVL-001 | Overlay image load and acknowledgement | B | [Display](../hardware/display.md#overlay-latching) |
| <a id="hw-ovl-002"></a>HW-OVL-002 | Project overlay image and pixel layout | B | [Display](../hardware/display.md#overlay-image) |
| <a id="hw-ovl-003"></a>HW-OVL-003 | Overlay admission bounds | B | [Display](../hardware/display.md#overlay-image) |
| <a id="hw-ovl-004"></a>HW-OVL-004 | Overlay keying and disabled fetch | B, T | [Display](../hardware/display.md#overlay-colour-and-keying) |
| <a id="hw-ovl-005"></a>HW-OVL-005 | Overlay matrix and range | T | [Display](../hardware/display.md#overlay-colour-and-keying) |
| <a id="hw-ovl-006"></a>HW-OVL-006 | RGB overlay on Poulsbo and the Q550/C | T | [Display](../hardware/display.md#overlay-colour-and-keying) |
| <a id="hw-ovl-007"></a>HW-OVL-007 | Poulsbo FIFO split and display priority | B | [Display](../hardware/display.md#poulsbo-display-fifo) |

### Clocks, ACPI and firmware integrity

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-fw-002"></a>HW-FW-002 | Competing clock decoders | B | [Platforms](../hardware/platforms.md#poulsbo-timing) |
| <a id="hw-fw-003"></a>HW-FW-003 | ACPI power-data scope | B | [Platforms](../hardware/platforms.md#firmware-and-power-observations) |
| <a id="hw-fw-007"></a>HW-FW-007 | Firmware extraction bounds | S | [Platforms](../hardware/platforms.md#firmware-and-power-observations) |
| <a id="hw-fw-008"></a>HW-FW-008 | Captured render registers and timer wrap | B | [Render-state evidence](findings/runtime-render-state.md) |

### CPU power

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-cpu-001"></a>HW-CPU-001 | `IA32_MISC_ENABLE` bit 17 set, the CPU obeys the board's external PROCHOT#; cleared, it ignores it (VAIO P; set by the BIOS there and on the LOOX, clear on the Dell and Q550/C) | T | [CPU power](../hardware/cpu-power.md#how-it-works) |
| <a id="hw-cpu-002"></a>HW-CPU-002 | P-state value: bus ratio in bits 12:8, VID in bits 5:0, 712.5 mV + 12.5 mV per VID step (four boards, datasheet VID tables) | T | [CPU power](../hardware/cpu-power.md#how-it-works) |
| <a id="hw-cpu-003"></a>HW-CPU-003 | `IA32_PERF_STATUS` bits 47:32 and 63:48 hold the highest and lowest factory P-state values (four boards) | T | [CPU power](../hardware/cpu-power.md#how-it-works) |
| <a id="hw-cpu-004"></a>HW-CPU-004 | One Z530 runs a verifying load at 1600 MHz from 1100 down to 937.5 mV, cooler (VAIO P, about 106 s per step) | T | [CPU power](../hardware/cpu-power.md#how-it-works) |

### GMA 600 reference: Fujitsu Q550/C

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-gma600-001"></a>HW-GMA600-001 | Q550/C graphics identity | T | [Platforms](../hardware/platforms.md#graphics-identity) |
| <a id="hw-gma600-002"></a>HW-GMA600-002 | Q550/C UEFI runtime boundary | T | [Platforms](../hardware/platforms.md#firmware-and-power-observations) |
| <a id="hw-gma600-003"></a>HW-GMA600-003 | Q550/C panel data under stock gma500 | T | [Display](../hardware/display.md#panel-timing) |
| <a id="hw-gma600-004"></a>HW-GMA600-004 | Stock Q550/C HDMI DDC collision | T | [Display](../hardware/display.md#oak-trail-hdmi-discovery) |
| <a id="hw-gma600-005"></a>HW-GMA600-005 | Q550/C backlight enumeration | T | [Display](../hardware/display.md#q550c-backlight) |
| <a id="hw-gma600-006"></a>HW-GMA600-006 | Q550/C island ports and S3 | T | [Platforms](../hardware/platforms.md#oak-trail-power-and-resume) |
| <a id="hw-gma600-007"></a>HW-GMA600-007 | Oak Trail plane address and linear offset | S | [Display](../hardware/display.md#oak-trail-plane-addressing) |
| <a id="hw-gma600-008"></a>HW-GMA600-008 | Q550/C GTT enable readback | T | [Address domains](../hardware/memory.md#translation-systems) |
| <a id="hw-gma600-009"></a>HW-GMA600-009 | Q550/C plane rotation | T | [Display](../hardware/display.md#oak-trail-plane-addressing) |
| <a id="hw-gma600-010"></a>HW-GMA600-010 | Oak Trail panel PLL | T | [Display](../hardware/display.md#panel-timing) |
| <a id="hw-gma600-011"></a>HW-GMA600-011 | Q550/C post-resume island state | T | [Platforms](../hardware/platforms.md#oak-trail-power-and-resume) |
| <a id="hw-gma600-012"></a>HW-GMA600-012 | HDMI companion IRQ and polled DDC | T | [Display](../hardware/display.md#oak-trail-hdmi-discovery) |
| <a id="hw-gma600-013"></a>HW-GMA600-013 | Q550/C HDMI scanout on pipe B | T | [Display](../hardware/display.md#oak-trail-hdmi-scanout) |
| <a id="hw-gma600-017"></a>HW-GMA600-017 | Oak Trail HDMI timing and FIFO programming | S | [Display](../hardware/display.md#oak-trail-hdmi-scanout) |
| <a id="hw-gma600-014"></a>HW-GMA600-014 | Q550/C HDMI audio and ELD | T | [Display](../hardware/display.md#oak-trail-hdmi-audio) |
| <a id="hw-gma600-015"></a>HW-GMA600-015 | Q550/C overlay under single-pipe FIFO policy | T | [Display](../hardware/display.md#oak-trail-display-fifo) |
| <a id="hw-gma600-016"></a>HW-GMA600-016 | Q550/C overlay reset by display island cycle | T | [Display](../hardware/display.md#oak-trail-overlay-recovery) |

### Tunnel Creek (GMA 600, `8086:4108`)

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-tnc-001"></a>HW-TNC-001 | A GTT root of 0 left by firmware | B | [Platforms](../hardware/platforms.md#hw-tnc-001) |
| <a id="hw-tnc-002"></a>HW-TNC-002 | Display split over two PCI functions; LVDS DDC on the LPC GPIO pair | B | [Platforms](../hardware/platforms.md#hw-tnc-002) |
| <a id="hw-tnc-003"></a>HW-TNC-003 | Core clock from the fuse SKU; clock gating without a power island | B, T | [Platforms](../hardware/platforms.md#hw-tnc-003) |
| <a id="hw-tnc-004"></a>HW-TNC-004 | Device 3 identity; no ASLE or plane rotation | B | [Platforms](../hardware/platforms.md#hw-tnc-004) |
| <a id="hw-tnc-005"></a>HW-TNC-005 | A driver-owned GTT without stolen memory | B | [Platforms](../hardware/platforms.md#hw-tnc-005) |
| <a id="hw-tnc-006"></a>HW-TNC-006 | LVDS port word, panel unlock and power down on reset | B | [Platforms](../hardware/platforms.md#hw-tnc-006) |
| <a id="hw-tnc-007"></a>HW-TNC-007 | Display arbitration, priority and watermarks | B, T | [Platforms](../hardware/platforms.md#hw-tnc-007) |
| <a id="hw-tnc-008"></a>HW-TNC-008 | Device 3's GMBUS and the SDVO receiver's address | B, T | [Platforms](../hardware/platforms.md#hw-tnc-008) |
| <a id="hw-tnc-009"></a>HW-TNC-009 | The SDVO output on pipe B, split over devices 2 and 3 | B, T | [Platforms](../hardware/platforms.md#hw-tnc-009) |
| <a id="hw-tnc-010"></a>HW-TNC-010 | The GMBUS transfer ends with its own STOP and an idle bus | T | [Platforms](../hardware/platforms.md#hw-tnc-010) |
| <a id="hw-tnc-011"></a>HW-TNC-011 | The MSVDX core, its window and clock gating | B, T | [Platforms](../hardware/platforms.md#hw-tnc-011) |
| <a id="hw-tnc-012"></a>HW-TNC-012 | Pipe B's pixel counter waits inside the line before the vblank | T | [Platforms](../hardware/platforms.md#hw-tnc-012) |
| <a id="hw-tnc-013"></a>HW-TNC-013 | A display is noticed by asking the receiver | T | [Platforms](../hardware/platforms.md#hw-tnc-013) |
| <a id="hw-tnc-014"></a>HW-TNC-014 | Setting up the SDVO link's analog part | B, T | [Platforms](../hardware/platforms.md#hw-tnc-014) |
| <a id="hw-tnc-015"></a>HW-TNC-015 | The SDVO receiver takes an argument at its STOP, and has to be woken | T | [Platforms](../hardware/platforms.md#hw-tnc-015) |
| <a id="hw-tnc-016"></a>HW-TNC-016 | The overlay's register image: picture addresses split at a page, whole fetch counts, colour defaults that stretch the luma | B, T | [Platforms](../hardware/platforms.md#hw-tnc-016) |

## MSVDX boundary

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-msvdx-001"></a>HW-MSVDX-001 | Separate MTX transport and resource lifetime | S | [MSVDX firmware](../hardware/video-firmware.md#contract-with-the-host) |
| <a id="hw-msvdx-002"></a>HW-MSVDX-002 | Open MTX assembler encoding and checks (the stream framing is B) | S | [MTX assembly](../hardware/video-firmware-isa.md#instruction-stream) |
| <a id="hw-msvdx-003"></a>HW-MSVDX-003 | DMA-wait panic custody and reload gate | S | [MSVDX firmware](../hardware/video-firmware.md#failures-and-safety) |
| <a id="hw-msvdx-004"></a>HW-MSVDX-004 | Open command descriptor and validation contract | S | [Register evidence](findings/msvdx-command-registers.md#facts) |
| <a id="hw-msvdx-005"></a>HW-MSVDX-005 | Per-picture validator register admission | S | [Validator table](findings/msvdx-validator-registers.md) |
| <a id="hw-msvdx-006"></a>HW-MSVDX-006 | Bit-26 report fields and observed distribution | T | [Shared memory bus](../hardware/memory-bus.md#msvdx-bit-26-mtx-command-timeout) |
| <a id="hw-msvdx-007"></a>HW-MSVDX-007 | MTX clock, register-read cost and wait-loop durations (VAIO P) | T | [MSVDX firmware](../hardware/video-firmware.md#slice-engine) |
| <a id="hw-msvdx-008"></a>HW-MSVDX-008 | The MTX's interrupt-status store keeps other pending bits (Poulsbo) | T | [MSVDX firmware](../hardware/video-firmware.md#dispatch-and-replies) |
| <a id="hw-msvdx-009"></a>HW-MSVDX-009 | H.264 MBAFF mispredicts the last macroblock column at the 1280-byte row stride (Lincroft) | T | [VA driver](../internals/video/va-driver.md#row-strides) |
| <a id="hw-msvdx-010"></a>HW-MSVDX-010 | VC-1 pictures of valid streams fail now and then on GMA 500, with our firmware and with Intel's; Main and Advanced, SD and HD; regular on one board (Atom Z530 at 1.6 GHz: from about 1 in 600 pictures, after other codecs, to 1 in 7,000), once on a second; on all three boards in every run of a film in a window drawn through GL, none over the whole screen; cause unknown | T | [VA driver](../internals/video/va-driver.md#vc-1-a-failed-picture-beside-3d) |
| <a id="hw-msvdx-011"></a>HW-MSVDX-011 | Decoder boot values and the slice, token, flush and context sequences that the firmware must follow | B | [MSVDX firmware](../hardware/video-firmware.md#slice-engine) |
| <a id="hw-msvdx-h001"></a>HW-MSVDX-H001 | Intra buffer address retained across firmware idle | H | [Register evidence](findings/msvdx-command-registers.md#retained-register-hypothesis) |
| <a id="hw-msvdx-h002"></a>HW-MSVDX-H002 | Bit 26 is an internal bus timeout under memory contention | H | [Shared memory bus](../hardware/memory-bus.md#hypothesis-and-confidence) |
| <a id="hw-msvdx-h003"></a>HW-MSVDX-H003 | The interrupt-status store keeps other pending bits on Oak Trail too | H | [MSVDX firmware](../hardware/video-firmware.md#open-items) |
| <a id="hw-msvdx-h004"></a>HW-MSVDX-H004 | Bit 26 is an MTX access to a VEC register refused while the VEC waits for memory | H | [Shared memory bus](../hardware/memory-bus.md#hypothesis-and-confidence) |
| <a id="hw-msvdx-h005"></a>HW-MSVDX-H005 | Bit-26 events follow the time since composition started, not the slice number | H | [Shared memory bus](../hardware/memory-bus.md#hypothesis-and-confidence) |
| <a id="hw-mk-001"></a>HW-MK-001 | Event data-master assembly contract | S | [SGX assembly](../hardware/microkernel-isa.md#event-data-master-contract) |

## Unresolved hardware contracts

The [raster](../hardware/3d.md#limits) and [shader](../hardware/shaders.md#limits) chapters
own numerical unknowns. The [MSVDX](../hardware/video-firmware.md#open-items)
chapter owns firmware-specific gaps; the [shared memory bus](../hardware/memory-bus.md#open-items)
chapter owns the bit-26 gaps.

## Maintaining this reference

Keep the claim ID, anchor and evidence marks with each row. Update
the owner page for a change to conditions, units or evidence scope. Give a
proposed cause a separate hypothesis entry and testable prediction.
