# Fragment state and textures

<a id="captured-emgd-fragments-textures-and-render-state"></a>

This chapter explains captured texture, fragment-state and FBO behavior of
Linux EMGD 1.8 Build 2032 on SGX535. The
[source profile](../sources.md#linux-emgd-18) identifies its OGL, Services,
initializer and kernel components. Captured fields interpreted on the host are
separate from inferred behavior and device qualification of poulsback.

The texture and pipeline observations below are scoped to the captured profile
(B). The linked project encoders and host checks describe the fields the current
driver builds and tests (S); they do not reproduce the captured device results.
See [evidence availability](../methods.md#checking-a-hardware-claim).

## Reading a capture

First match the render target and depth attachment, then follow the
ISP, pixel task, input descriptors and result storage for the same
draw. Similar screen output can use a different program or route. A
matching PDS task and final image can establish the selected data
path without exposing the numerical intermediate in each PRIMARY
register.

[Fragment tasks](../../hardware/shaders.md#fragment-inputs-and-texture-issues)

A register that chooses a sample grid and an image that reaches a
single-sample target each support a scoped observation. They do not
show the exact resolve program or every depth plane written.

[Pixel back end](../../hardware/shaders.md#pixel-back-end)

## Textures

A nondependent read issues DOUTI/DOUTT from pixel PDS. A dependent read uses
the same three texture words from pixel SECONDARY registers and a USE sample
with its DRC wait. Cube, volume, projective, biased and shadow reads take this
second route in the captured programs.

| Word | Selected fields and units |
| --- | --- |
| DOUTT0 | Channel replication, gamma, LOD bias in eighths, mip clamp, anisotropy, min/mag/mip filters and U/V/R addressing. MIPMAPCLAMP limits the sampled levels. The selected one-level form uses 15. |
| DOUTT1 | Texture type and format. POT forms store logarithmic dimensions; stride forms store width minus one and height minus one. The captured POT form is authoritative for this build. |
| DOUTT2 | Surface byte address, masked at bits 31:2; rebasing can name a mip level rather than the allocation's first texel. |

Captured RGBA8 storage is B8G8R8A8; RGBA4 and RGB5_A1 become A4R4G4B4 and
A1R5G5B5. L8/A8/I8 use U8 with channel replication, LA88 uses U88. RGBA16F
uses two F1616 planes, RGBA32F four F32 planes, with one issue per plane and a
USE merge. DXT1 and DXT5 use formats 20 and 22 in this EMGD build.

A format name does not establish its upload conversion or renderability.

POT 2D textures are Morton-twiddled with Y in the low bit. Rectangles consist
of squares along the long axis. DXT twiddles by compressed block. Mip levels
follow consecutively without padding to 1×1; cube faces follow in GL order;
3D twiddles Y, X, Z.

An NPOT clamp texture without mipmaps can use linear
rows padded to 32 texels. DOUTT names the sampled twiddled copy, not a retained
linear staging copy.

Border colour is stored in border-map texels; mipmapped
and rectangular border-map cases were not captured.

The [project descriptor encoder](../../../src/raster/sgx535_texture_words.c)
uses clamp value 0 for an ordinary multi-level layout with no mip filter.
Its explicit-pitch stride form repurposes bits of the clamp and address-mode
fields for pitch (S). See [texture delivery](../../hardware/shaders.md#texture-delivery)
for the static chain and address units.

Captured layout does
not establish general filtering precision, cache visibility or safe feedback.

## ISP state and epilogues

| Mechanism | Captured contract |
| --- | --- |
| Depth | ISPA selects comparison and no-depth-write. Viewport Z centre/scale implements DepthRange. |
| Stencil | ISPC carries comparison, sfail/zfail/zpass, compare mask and write mask. Two-sided state adds back-face ISP groups. Window Y orientation swaps GL front/back relative to these groups. |
| Offset and colour mask | ISPB has signed five-bit offset factor/units and UPASSCTL byte enables. A colour mask alone uses opaque pass type 0. |
| Scissor | Region clip is an inclusive tile box. Pixel-exact scissor uses viewport-pass objects to clear/set a draw mask; it is not only a tile rejection. |
| Clears | Pretransformed geometry carries clear values. A background object alone does not provide a stencil clear. |
| Facing | USE special register g16 bit 0 carries back-face state in the captured window orientation, independently of two-sided ISP enable. |

Depth testing and stencil are ISP state; blending, logic operations, alpha
test/discard and depth feedback have USE epilogues. Packed colour uses B,G,R,A
byte order. SOP2/ASOP2 select colour/alpha factors and equations; SOP2WM and
UPASSCTL provide masked writes. Constant blend colour and feedback words are
SECONDARY data, not a reason to regenerate code for each reference value.

Alpha test and discard use punch-through pass types; explicit fragment depth
uses depth feedback. A first USE phase supplies the ISP verdict and ends;
DOUTU1 names a second phase at a 16-byte boundary which writes colour, with
blending if required. An END on phase one is not the final colour store.

The fragment program and its pixel PDS upload must agree on SECONDARY
placement. The captured GLSL and fixed-function paths use different layouts
for uniforms, sampler words and feedback values.

The current [epilogue
builder](../../../src/compiler/fs_epilogue.c) and [fragment program
interface](../../../src/compiler/sgx535_fs.h) document the project's layout.

## Render targets and MSAA

The selected window and FBO observations link each EOT program to the pixel
backend words it emits. The observed target layouts include twiddled storage.
Each new format needs the descriptor, program and matching device validation.

The project constructs two PBE emits. Their state separates pack mode,
memory layout, line stride, target address, origin and last pixel (S).

[HW-TEX-004](../register.md#hw-tex-004--pbe-target-forms)

The captured multisample scene uses a 4× window visual. Against 1× it sets TE_AA's
X/Y bits, 3D_AA_MODE and sample positions `0xeaa26e26`; region-header and TPC
storage grow fourfold (B).

The selected scene presents into a single-sample
X buffer and enables no depth store. The scope is the captured EMGD 4×
window setup. The available register and image observations leave the
exact resolve program unverified.

## EMGD departures from GL

The selected GL probes compared the matched legacy implementation with explicit API expectations
(B). For the tested repeat and mipmapped NPOT textures, it resampled the input to POT. In the facing
probe `gl_FrontFacing` always returned true while `gl_BackColor` worked. The tested occlusion
queries counted discarded fragments.

These results describe the selected workloads. The project follows the API requirements and
qualifies each path separately.

## Limits

Sampling and framebuffer accuracy have separate validation. For example,
correct window color can coexist with unverified depth and stencil plane
storage, and orientation changes need consistent viewport, scissor and facing.
The GL rule or a verified result defines those expectations. Match the layout
and filtering behavior before attributing a sampling result to a descriptor.

Captured uniforms, descriptors and state supplement static chains; they do not resolve every
compiler producer. Transcendental/derivative precision, divergent flow, bottom-up FBO facing,
uncaptured epilogues, generic ZLS layouts, all PBE formats and final resource use retain separate
tests.

For the driver's own paths the [edge-tie rule](../register.md#hw-raster-007--edge-tie-rule),
[PACK rounding](../register.md#hw-raster-h002) and
[D24 storage](depth-contract.md#storage-and-quantization) are measured on Poulsbo. Current backend
and API admission belong to [compiler](../../internals/compiler/index.md),
[graphics](../../internals/mesa/index.md).

## How we know this

[Fragments and window state](../register.md#hw-shader-012--fragments-and-window-state),
[texture coordinate sizes](../register.md#hw-tex-003--texture-coordinate-sizes)
and [PBE forms](../register.md#hw-tex-004--pbe-target-forms).
