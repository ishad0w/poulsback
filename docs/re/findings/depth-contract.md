# Depth and storage

The depth comparison, write enable, viewport transform and storage controls
have different consumers. The project represents depth comparison and
depth-write control separately in the ISP state and selects load/store
behavior from the typed attachment. Its CPU tests establish field construction.
[ISP constructor](../../../src/raster/sgx535_isp_words.c) and
[ISP fixture](../../../tests/unit/test_sgx535_isp_words.c)

## Frontend state reaches the compiler

OpenGL depth predicates and depth-write enable are distinct inputs. A draw can
compare depth while leaving the attachment unchanged. The driver's state path
must also preserve the requested depth range. The matching legacy observations
are scoped to selected Linux EMGD state changes (B). [Source
profile](../sources.md#linux-emgd-18) and
[DepthRange evidence](../../hardware/shaders.md#viewport-coordinates)

## Compare and write-disable lowering

The project places the comparison selector in ISPA bits 24:22 and disables
depth writes with bit 20 (S). The host fixture checks the independent
compare and write-disable fields.

[ISP fixture](../../../tests/unit/test_sgx535_isp_words.c)

## The compiled word is bound and serialized

The project uploads the ISP state through a per-draw MTE state object. Stencil,
viewport, clipping and pixel-task groups are separately selected. The state
object's size and the PDS/DMA transport capacities have different units.

[MTE state interface](../../../src/raster/sgx535_mte_state.h) and
[HW-PDS-005](../register.md#hw-pds-005--state-allocation)

## ZLS publication and the selected firmware store block

An ISP depth comparison is separate from the ZLS addresses and controls
used to load or store an attachment. The driver's launch path programs
the scene and the intended ZLS backing before kicking the raster (S).
The host tests for a partial render check when depth is loaded from the
attachment and when it is stored to a separate continuation plane.

[SPM fixture](../../../tests/unit/test_sgx535_spm.c)

The matched legacy command exposes state pointing at a separate render
resource (B). Its private pointer chain does not resolve a live depth
attachment through every path. An inferred pointer or a task wait cannot prove
that the fixed-function depth store was visible or that the backing retired.

[Kernel execution](../../internals/kernel/execution.md) and
[kernel lifetime](../../internals/kernel/memory.md#memory-locking-and-lifetime)

## Storage and quantization

The selected ZLS setup loads and stores packed 24-bit depth with 8-bit stencil. A format
name does not specify conversion precision, rounding, tiling or stencil
initialization. ZLOADEN/SLOADEN, ZSTOREEN/SSTOREEN, FORCEZLOAD/FORCEZSTORE and
load/store masks have separate roles; an implementation must bind their values
to the intended attachment lifetime rather than infer them from a format name.

Through Mesa on the [VAIO P](../../devices/umpc/sony-vaio-p-gen-2.md#graphics), a D24 attachment stores
`floor(z * 2^24)` for window depth `z`, clamped to `2^24 - 1`, from vertex depth and `gl_FragDepth`
alike (T). Of the models that scale by `2^24` or `2^24 - 1` and round down, to nearest or up, only
this one fits all eight measured words; two of them, `0x3E800001` and `0x3E800003`, lie two ulps
apart and store 4194304 and 4194305.

The rule predicts the stored values for the earlier `1/8` and `1/4` writes and the clear value `1`.

At `3/4` the rule gives 12582912. The earlier far
draw at `3/4` failed its depth comparison and left the previous depth in place.

In a later [Dell](../../devices/netbooks/dell-inspiron-1210.md#graphics) exact-grid Mesa capture,
all 96 samples on the constant
`3/4` plateau stored `0xc00000` (T). The original `2^24 - 1` nearest-even
reference missed those samples by one. Its X and Y gradients and background
matched. Both precomputed `2^24` alternatives matched that plane and agreed
with each other there.

This comparison does not change the verdict on the original
failure. That capture alone does not
establish the value delivered to the quantizer, its internal arithmetic
precision or its rounding rule; the VAIO P words above give the value and
the rule.

A valid numerical comparison needs authenticated vertex/state inputs, the
complete stored plane, explicit depth/stencil interpretation and a model
selected before observing the output. A matching colour image is not an
independent depth observation. Numerical agreement also supplies no resource
release or display-last-use contract.

## Selecting a pre-D24 observation

Passing a copy of window position through an ordinary varying observes that
varying's iterator and primary-attribute path. A scalar pre-D24 diagnostic
would first need to identify the depth producer and the actual received native
operand.

A position input may occupy a different register after packing the
selected inputs. A coefficient input is a separate observation from an
evaluated window Z.

The matched viewport implementations (B) establish normalized range
coefficients, and the project's [ISP fixture](../../../tests/unit/test_sgx535_isp_words.c)
checks comparison and independent write-disable fields (S). Neither
observes an intermediate scalar depth.

<a id="separating-observed-depth-values"></a>

Through Mesa on the VAIO P, window depth reaches the D24 conversion without
loss (T): each of the eight measured words, written through vertex depth and
through `gl_FragDepth`, stored the value the
[D24 rule](#storage-and-quantization) gives for that exact word, among them
`3/4` and `0x3F000001` (0.5 + 2^-24), where one ulp is one D24 step.

Carrying evaluated window Z to a diagnostic output needs two observations. Establish the operand as
the evaluated depth in the selected task, then establish that the output preserves its bits. The
driver has no raw vec4 output that could carry them: its
[colour programs](../../internals/compiler/index.md#bounded-fragment-transport) pack each channel
into a byte (S).

A known-pattern control must verify mapping, lanes and byte order and detect arithmetic, target
conversion or blending. Even a verified F32 output leaves higher internal precision open.

With the feed and output verified, compare depth plateaus and independent strict-interior X/Y ramps
against the complete stored plane. The plateau isolates the constant-depth path from the varying
interpolation tested by the ramps.

Specify both the delivered value and the rounding rule in each prediction. Exact dyadic inputs can
distinguish scale factors under the same rounding rule. Additional inputs on opposite sides of a
candidate threshold can distinguish rounding predictions.

A coefficient
input is a different observable from evaluated window Z.

## Applying the recovered contract

Apply the clip-to-window depth transform once. Keep clear geometry, stencil,
compare, write disable and attachment initialization distinct. Qualify D16
and D24S8 separately, with the requested sample grid and complete storage
extents. The D24 model is [measured](#storage-and-quantization); for another format,
inspect the actual depth plane when selecting a quantization model.

[HW-VIEWPORT-001](../register.md#hw-viewport-001--depth-viewport)

## Observed depth state and storage

Selected Linux EMGD and Windows EMGD paths show that the frontend depth
comparison and write mask can share a state update before separate native fields
are built (B).

Follow the compare and write controls into ISP, then establish
ZLS enable, address and accessible allocation extent. Attachment presence does
not prove that load and store are active. A clear result does not establish a
rounding rule for other fragments. A different framebuffer, sample count or depth
format needs corresponding viewport and storage evidence.

The selected PSB DRI profile uses two bytes per D16 element and four per D24S8
element, with width and height rounded up to 32 pixels (B). The current driver
encodes depth pitch in groups of 16 pixels minus one (S). A requester-relative
relocation has to select the intended attachment and address family.

The selected PSB clear supplies the clear value as Z and one as W (B).
Window-space clear geometry already carries its viewport convention. Match the
clear value, extent and format with the bound ZLS surface before interpreting
the storage. To distinguish depth rounding, compare the active depth plane
against independently chosen inputs, and check stencil and padding separately.

The [frame golden test](../../../tests/unit/test_poulsback_frame_golden.c) pins the driver's depth
clear words (S).

The raw raster request and effective sample count also have separate owners.
For example, a raw minimum-sample or attachment count of zero can accompany an
effective single-sample operation. Attribute the selected Windows raster tuple
only to its observed allocation profile (B). Keep the derived state and actual
emitted sample state with the measurement.

A pixel match alone may leave the hardware
conversion unresolved; the stored words measured for D24 resolve it. [Matched
sources](../sources.md#windows-emgd-3398), [viewport
coefficients](../../hardware/shaders.md#viewport-coordinates) and [depth
storage](#storage-and-quantization).

## How we know this

[Viewport coefficients](../register.md#hw-viewport-001--depth-viewport),
[ISP and depth state](../register.md#hw-shader-012--fragments-and-window-state)
and [pre-D24 observation](../register.md#hw-depth-h001).
