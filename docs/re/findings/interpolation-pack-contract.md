# Interpolation and packing

Varying output layout, iterator delivery and packed colour output have
different encoders. Host construction gives the requested fields. Device
arithmetic and intermediate precision need their own observations.
[HW-PDS-004](../register.md#hw-pds-004--color0-iteration)

The matched trace identifies requested formats and transmitted fields
(B). The host encoder tests identify what the current code constructs
(S). The following mathematical examples (H) compare predictions for
the same inputs. A matching result at their discriminator points
would rule out competing rows with different predictions. Some rows
agree, so matching one pair would leave multiple models possible.

The end-to-end arithmetic of the driver's routes is measured on one Poulsbo machine
([iterators](../../hardware/shaders.md#iterators-and-texture-issues),
[HW-RASTER-H002](../register.md#hw-raster-h002)). What stays open below is the value the
iterator hands to PACK.

To distinguish the hypotheses, use a specimen whose input values,
stored parameter coverage, task bindings and output alignment are
all independently known. A constant marked F32 concerns the requested
format. Show the actual delivered scalar and packed result to qualify
the arithmetic between them.

## Source and scope

The selected Linux EMGD captures show particular emitted profiles (B).
The [matched source](../sources.md#linux-emgd-18) and
[fragment-state observations](fragment-state-and-textures.md) identify their
scope. The project's [varying packet fixture](../../../tests/unit/test_sgx535_varying_packet.c)
checks its own encoder (S).

## Linux: compiled inputs reach the fragment PDS program

A varying's vertex output dimensions and iterator format must agree with its primary-attribute
allocation. In the project, the PDS setup locates the fragment program and couples the input shape
with the state and program that consume it. The fixture checks the USE task and iterator words, the
MTE state words, the section extents and the raw F32 input words.

The selected Linux capture shows generic coordinates and primary colour following different paths
(B).

[Project mesh interface](../../../src/raster/sgx535_mesh.h) and
[bounded varying transport](../../internals/compiler/index.md#bounded-fragment-transport)

## Five different numerical responsibilities

| Layer | Field or observation needed |
| --- | --- |
| Vertex parameter data | Complete primitive, actual representation and component order. |
| Iterator issue | Requested dimensionality, format and associated primary registers. |
| Fixed-function interpolation | Coefficients, evaluation order and intermediate precision. |
| Fragment instruction | Consumed operand, format, clamp, destination and write mask. |
| Output conversion | Actual pack arithmetic and the value delivered to the target. |

A format request does not establish coefficient precision. A constructed
instruction word does not expose the operand the device received.

## One small discriminator with genuinely different predictions

If further static evidence does not expose the interpolator's arithmetic, a useful
**prospective** test is one 3×4 right triangle, rather than another literal PACK test. This
example describes mathematical predictions, not a device result.

Use a 64×64 target and vertices `(8,8)`, `(11,8)`, `(8,12)`, all with W=1. Let red be `[0,1,0]`,
green/blue zero and alpha one. Authenticate stored endpoint codes `[0,255,0]`
in the complete PARAM primitive; these introduce no U8 endpoint quantization
discrepancy. A generic-F32 layout is a separate representation question.

At pixel centers `(8.5,8.5)` and `(10.5,8.5)`, the red weights are exactly `1/6` and `5/6`. Both
samples are strictly interior; the sloping edge has no pixel-center ties in this geometry.

The following models give three distinct output pairs:

| Named hypothesis | Red at pixel `(8,8)` | Red at pixel `(10,8)` |
| --- | ---: | ---: |
| Exact affine input; exact ×255; nearest-even integer output | 42 | 212 |
| Exact affine input; exact ×255; nearest-ties-up integer output | 43 | 213 |
| Affine result first rounded to binary32; exact ×255; nearest output | 43 | 212 |
| `dx * binary32(1/3)`, product rounded to binary32; exact ×255 | 43 | 213 |

The third row has PA candidates `0x3e2aaaab` and `0x3f555555`; the fourth has `0x3e2aaaab` and
`0x3f555556`. The last two rows illustrate why operation order matters. Rows two and four agree:
this small test does not identify all models uniquely. An unexpected pair stays unexplained, not
tolerated.

These predictions use exact fractions and explicit binary32 roundings, independently of a new
captured image. An executing implementation must bind actual geometry/program/state, the full
PARAM primitive and immutable spans, and check the entire target and guards. Two discriminator
samples do not replace whole-image correctness.

This test separates interpolation-plus-conversion models. It still does not prove a coefficient
format or independently identify PACK if the PA value is unknown. A bit-preserving PA readout
would address that boundary more directly, but no qualified raw-F32 output/capture mechanism was
established here; adding one is a separate contract, not an assumed capability.

## Native PACK producer: the instruction fields are now joined

The project's pixel epilogue constructs a pack operation from source and
destination formats, register operands, a write mask and scale control (S).
The [fragment fixture](../../../tests/unit/test_sgx535_fs.c) checks the
supported host model. The [epilogue implementation](../../../src/compiler/fs_epilogue.c)
owns the encodings it emits.

### The numerical boundary remains inside device execution

A word-construction check does not establish interpolation, conversion
precision or a general tie rule. Two exact scale-by-255 models agree on
all finite binary32 inputs in [0,1] when they differ only in even versus
upward ties. [Literal tie proof](#literal-pack-discriminator)

## Literal PACK discriminator

The selected Linux source links coordinate dimensionality, format and vertex
output size (B). It can emit an explicit zero TEXFLOAT value. A coordinate
format selects a different input from the primary-color iterator's mode.
The [varying packet fixture](../../../tests/unit/test_sgx535_varying_packet.c)
checks the driver's linked state, input words, PDS and extents on the host (S).

Exact scale by 255 followed by nearest-even agrees with exact scale by 255 followed by
nearest-ties-up for finite binary32 literals in [0, 1]. The tie threshold is `(2*k + 1) / 510` for
integers `0 <= k <= 254`.

A finite binary number's reduced denominator must be a power of two. The factor 255 must therefore
divide `2*k + 1`, leaving only `k = 127` and input `1/2`. Both rules return 128 at that point.

A separate rounding operation can change the comparison. The binary32 input with bits `0x3b008081`
has exact product `2147483775/4294967296`, slightly above `1/2`. Both exact rules return 1. If
multiplication first rounds to binary32, the intermediate becomes `1/2`, and nearest-even then
returns 0 while ties-up returns 1.

This supplies a mathematical discriminator. A device result has to establish the operation order and
intermediate representation before it can select a PACK rule.

## What PARAM data is actually available for this question

A TA envelope names allocations; it does not contain their dereferenced PARAM payloads. A
generic-coordinate interpretation requires the actual vertex stream and output layout,
MTE/TEXSIZE/TEXFLOAT state, iterator and fragment code, SCENE pointer and complete PARAM primitive,
including every referenced vertex span.

Keep resource bases, valid capture intervals and allocation generations in the join. A host F32
request is not a substitute for stored bytes, and packed colour fields do not by themselves expose
interpolation slopes or coefficients.

## Next observation: separate PA from PACK

Through Mesa on the [VAIO P](../../devices/umpc/sony-vaio-p-gen-2.md#graphics), the end-to-end
arithmetic of both routes is measured
([iterators](../../hardware/shaders.md#iterators-and-texture-issues), T). An intermediate
observation would add the value the iterator hands to PACK.

1. A bit-preserving **PA → retained memory** diagnostic would separate iterator output from PACK. A
   candidate is a PA MOV into an output word with the known packed-word PBE route, without clamp or
   PACK.

    This is only a candidate: prove its register/output mapping and absence of PBE conversion,
    blending or byte rearrangement using known bit patterns before treating its readback as PA. Its
    transport and output semantics require independent validation.

2. Once that route is proven, use the two strict-interior samples in the
   [3×4-triangle discriminator](#one-small-discriminator-with-genuinely-different-predictions).
   Record the PA bits **and** ordinary packed output for identical immutable
   input/state. This separates a changed iterator value from a changed PACK
   result; examining packed pixels alone cannot do so.
3. If an intermediate route remains unavailable, the already specified
   end-to-end output pairs still distinguish some models. Preserve the
   deliberately stated equivalence between the remaining models. Do not call
   that test a general rounding proof or introduce a tolerance after seeing it.

A numerical model does not grant visibility or retirement.

## How we know this

[COLOR0 iterator](../register.md#hw-pds-004--color0-iteration),
[project PBE output](../register.md#hw-tex-004--pbe-target-forms)
and [iterator precision and PACK rounding](../register.md#hw-raster-h002).
