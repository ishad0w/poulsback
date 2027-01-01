# Vertex programs

The vertex backend compiles a GL vertex shader into a USE program and the PDS
program that feeds it. It sits under the Gallium driver's `create_vs` (see
[GPU vertex shading](../mesa/draw-state.md#gpu-vertex-shading)) and beside the
fragment backend described in the [compiler overview](index.md).

`vertex_nir_adapter.c` and `vertex.c` consume a private clone of the state
tracker's NIR. Inputs and outputs become vec4 slots. The adapter lowers ALU to
scalar operations and retains supported branches and loops.

This page describes, in order: the supported arithmetic, comparisons and
selects, indexed arrays, control flow and task mode, uniforms, attributes and
outputs, linking, the PDS, local memory, and vertex texture reads. Hardware
terms (PDS, USE, TA) are in the [glossary](../../reference/glossary.md#other-terms).
SA registers hold a draw's constants (SECONDARY PDS loads them); PA registers
hold the vertex inputs.

## Supported arithmetic

The adapter's arithmetic includes:

- float moves/vectors, add/multiply/MAD, source negate/absolute, min/max,
  reciprocal, reciprocal square root, exp2/log2, fract/floor/ceil (FRC),
  sign/trunc and dot products; saturation, square root, pow, division,
  interpolation, sin and cos as both stages lower them (`nir_lowering.h`);
- float less-than/greater-or-equal and equality/inequality, Boolean-to-float,
  Boolean NOT/AND/OR and `bcsel`/`fcsel`;
- integer add, subtract, multiply, negate, absolute value, sign, min/max, compares
  and division as F32 values (exact below 2^24; `nir_lower_int_to_float`); see
  [integer division](#integer-division);
- direct attributes and F32 uniform loads from CB0, including indexed dwords.

### Integer division

The quotient of the magnitudes is floored from a Newton-refined reciprocal and
moved one step by its exact remainder. The pass's own `ftrunc(x * frcp(y))` is a
step low where the reciprocal's rounding falls under an exact quotient.

Cost: a non-constant divisor takes about 22 USE instructions per component
(`ivec3 / ivec3` 90, `ivec4 / ivec4` 117).

Exactness. The quotient is exact for |x| and |y| below 2^24 when FRCP's
relative error is at most about 2^-12. A host C model of the exact sequence, the
product of each MAD rounded, shows no failure at 2^-12 and below, and failures at
2^-11 and above. The sequence also requires:

- FRCP must have the right sign and be finite for 1 <= |y| < 2^24;
- FRC must be an exact floor below 2^24;
- the remainder MAD is exact while |q * y| <= 2^24.

At |x| = 2^24 the product can round and the division can be one too large
(x = 2^24, y = 97: 2^24 + 1 rounds to 2^24, the remainder reads 0 and the step
down never fires).

FRCP on GMA 500 was measured in the fragment stage only (`1.0 / n` of a uniform, 15 n
from 1 to 65535): correctly rounded for 14 n and one ulp low for n = 1000, so its relative
error is about 2^-23, far inside 2^-12. The other conditions are not measured.

Both stages run this one lowering (`nir_lowering.h`). A zero divisor, which GLSL
leaves undefined, gives 0 as NIR's own division does.

## Comparisons, selects and moves

Comparisons produce 0.0 or 1.0 through arithmetic steps. For comparisons of two
variable float values, separate operand scaling preserves the ordering of
adjacent normal values even if their unscaled difference underflows.

A value compared with itself takes no steps: `x != x` is max(min(-|x|, 1), 0), 1 for a NaN alone, as
MIN and MAX return the operand that is not a NaN, and `x == x` one minus that. The fragment stage
[answers alike](fragment.md#comparisons).

A select is TEST p0 on its condition, then a move of one side and a
p0-predicated move of the other. So an unselected NaN or infinity (a spotlight's
pow outside its cone, atan's 1/0, refract's sqrt of a negative) never reaches
the result.

Other rules:

- 1-bit Boolean equality, inequality and xor use the steps.
- NIR's sign-bit idioms (atan's copysign) become float ops as in the fragment
  adapter, so a zero's sign is not kept.
- `pow(x, y)` is exp2(log2(x) * y), a NaN for x = y = 0, which GLSL leaves undefined. LIT asks
  for 1 there. In the LIT of an ARB program of either stage and in the specular term of the fixed
  function's lighting, Mesa therefore writes the logarithm as at least -2^100
  ([lit-zero-power.patch](../../development/building.md#mesa)); this stage does the same for a
  `POW` of an ARB program, unless its base is a literal 0. It costs one MAX where the exponent is
  not a constant. An exponent other than 0 but within 1e-32 of it also gives about 1 from 0; at
  1e-28 the result is about 1e-38.
- A move takes no modifiers, so a register write of a negated or absolute value
  (a phi after a branch) is the MAX of the value with itself.

This is the implemented lowering, not a general IEEE special-value guarantee.

## Indexed temporaries and arrays

Indexed temporaries reach the adapter (the screen's `indirect_temp_addr`).

The adapter lowers them in three ways:

| Array | Lowering |
| --- | --- |
| Read-only F32 array with a non-constant index | Memory words, as in the fragment front end (`nir_arrays.h`) |
| Other indexed temporaries | If-else trees of direct accesses, then selects |
| Array with a non-constant index that the trees do not hold, or hold in a longer program | The instance's scratch area (local memory) |

### Memory words

One LOAD4 reads the word at the index clamped to the array; the draw's CB0 copy
holds the words first. A read whose index becomes a constant is the word itself, a literal. In
[the last program](#the-last-program) tables of integers and Booleans are memory words too. The
fetch keeps `.skipinv` in task-uniform code, the only measured form, so a task-uniform branch may
not read it: [arrays a branch condition reads](#arrays-a-branch-condition-reads).

### If-else trees

Other indexed temporaries become if-else trees of direct accesses, then selects.

The trees are refused when they pass the IR or temporary limits (a nest of two
loops over a vec4[11] is), or take the IR but not the link (the outputs' emits
and moves pass the IR limit, or their values the temporaries that the first step of
the [link](#linking-and-scheduling) may take).

### Scratch arrays

An array with a non-constant index that the trees do not hold, written or
not, goes to the instance's scratch area (`arrays_to_local` in `nir_arrays.h`).
A program has one form with its F32 arrays and matrices there, and one with all: arrays of integers
and Booleans, which lie there as the F32 values the program computes with, and arrays in a struct,
each an array of its own then. A read-only array goes too when the attempt that moves it to memory
words was refused.

An F32 matrix temporary is such an array of its columns (a mat4 is a vec4[4], a
mat3 a vec3[3]: the same scratch words). One that no non-constant index reaches
stays out of scratch as an array does.

Addressing:

- Every access of every such array, a constant index too, is one scratch load or
  store at a dword address: the arrays one after another in the area, plus the
  deref's offset.
- The index is clamped to the array first. The clamp is an imin and an imax that
  the integer-to-float lowering makes fmin and fmax.
- An index in range stays in the instance's slice, and a finite one past the
  array reaches its nearest element, as in the trees (GLSL leaves an
  out-of-range index undefined).
- A NaN does not pass the clamp: the hardware's MIN and MAX return the operand
  that is not a NaN (two NaNs: the second), so the clamp's bound is the result.
- The address mask is the second bound: the next power of two over the slice's
  dwords less one, with the three components after it. That is 66 dwords for a
  vec4[11], whose slice is 44. It stays inside the area (the last instance's
  farthest access and 16 bytes of slack) but alone would reach another
  instance's slice.

Emitted IR (the operations are described under
[vertex IR local memory](#vertex-ir-local-memory)):

- one `LOCAL_AREA` with one `SGX535_VERTEX_LOCAL` constant: the stride, 4 bytes
  a dword of all the arrays; never sa0, and a second area is refused;
- per access, one `LOCAL_INDEX`: the address under an SA mask (the next power of
  two over the area's dwords, less one); a constant address shares the block's
  index of dword 0;
- per component, one `LOCAL_LOAD` or `LOCAL_STORE` with an SA literal
  stride << 16 | 4 c.

These keep the trees' refusal: a stride past 1020 bytes, any other use of the
array (passed on, copied whole), or an index that is not 32 bits.

Order of attempts. `sgx535_nir_vertex_ir` tries scratch, for the F32 arrays alone, only after the
trees are refused. `poulsback_vertex.c` also keeps the scratch program of a shader the trees took.
Where the [first step](#linking-and-scheduling) of the link takes a layout of both, the faster
program draws (`faster`), unless a round of its loops takes longer. The count before the link does
not tell: an access is one IR instruction and [several](#scratch-arrays) of the GPU. Neither does
the count after it: a memory access, an `idf` or a `wdf` takes about as long as three other
instructions on a GMA 500 and a GMA 600. So the link counts those three times (`weight`), and
those in loops four times over, as a loop of up to three rounds is unrolled. A layout for
which the first step links none tries them all again with each later step.

The form with all arrays there takes that place when there is no program for the F32 ones alone.
Beside one it is linked before the trees' program where it has fewer IR instructions, in all and in
a round of its loops, and else not kept; the faster of the three draws. It cannot replace the
others: a [branch condition](#arrays-a-branch-condition-reads) may not read an array in scratch,
and the sum of all arrays may pass the stride.

A shader that all of these refuse takes the [last program](#the-last-program).

The order matters for speed. `vs-matrix-write-dynamic.vert` is 214 instructions with 16 loads in
scratch and 360 without loads as the trees' program. A frame of a test of its shape kept the GPU
busy for 33.5 ms as the first and 124.2 ms as the second on a GMA 500, for 17.3 ms and 62.1 ms on a
GMA 600.

Each variant is one of these programs; the draw's constants, area and memory are those of the
program returned last.

How to check: `vertex_array_link` and `vertex_array_kinds` in `test_blitter_fs.c`.

Cost:

| Access | Instructions |
| --- | --- |
| vec4 read at a computed index | 11: the index's `pck` and `and`, an `imae` and an `ldld` for each component, one `wdf` for up to four loads |
| vec4 write of a value already in a temporary | 10, plus the `idf` and `wdf` that fence it before the next load |
| vec4 write otherwise | one `mov` per component more: `a[i] = gl_Vertex` costs 14 |

Constant addresses share the block's index. The loop's body does not grow with
the array's size.

## Loops and control flow

The vertex frontend retains vector SSA for the ordered-array proof.

Loop unrolling. A loop is unrolled when it runs at most 3 rounds and Mesa's instruction cost of all
its rounds together is at most 78. A loop with a known round count whose counter indexes an input,
output or temporary array at least that long needs only the round limit. This is not
an API loop limit; other loops remain native TEST/BR control flow. Straight conditionals become
selects.

Registers. Ordinary 16-slot allocation retains priority. A register refusal can
then reuse mutable values by CFG liveness within the 48 physical
temporaries that a link ordinarily has, shared with SSA values. This retry sends only single-use comparisons
with unmodified operands and a finite constant directly to TEST, branching on the
original predicate; other comparisons retain their arithmetic lowering.

Loop cap. The rounds of every retained loop count into one register zeroed at
the program's start, and any loop leaves at the draw's loop cap
([loop budget](index.md#loop-budget)). So nested loops share the bound instead
of multiplying it. The values read behind the loop are then those of
[whole rounds](index.md#counting-rounds).

Only [the last program](#the-last-program) takes a branch condition computed from a
texel (the texel, an operation on it or a phi of it). The reason: an invalid
instance never writes its texel, while NIR's divergence analysis calls a read at
uniform coordinates and LOD uniform. A task-uniform decision would then take a
register some instances never wrote.

Other control flow, indirect temporaries and unsupported intrinsics refuse with a
named site. Outputs are kept by location, up to 16.

### Task mode

Task mode follows final retained machine control flow:

- A conditional branch whose decision may differ by vertex selects per-instance
  mode.
- A proven uniform decision keeps parallel mode.
- A branch whose target is its next instruction adds no retained choice.

The primary task receives this metadata through DOUTU1 bit26 (SGX545: bit 1 of the
task's second word); parallel primary tasks and SECONDARY tasks leave it clear. PA, phase-maximum TEMP, SA and output
partition budgets remain separate.

Not measured: task grouping and the execution of invalid instances.

## Uniforms and constants

Each directly referenced uniform word or literal receives an SA slot, starting
at sa1.

### Indexed F32 uniforms

Indexed F32 uniform loads read a padded CB0 copy in the frame stream:

1. The draw places the address of its leading pad word in sa0, because FETCH
   starts one dword past the computed address.
2. It also provides an SA index mask.
3. The vertex code applies the mask before computing a byte address.
4. It then waits for the four-word load before reading its components.

### Uniforms that do not fit SA

When a program reads more float uniform dwords than SA has room for:

- the dwords a branch condition is computed from, then the ones read most
  (ties: the lower dword), stay SA registers: the fragment stage's plan
  (`sgx535_spill.h`), down to none when only the fetch mask fits;
- each other is read from the draw's copy of the constant buffer, as the indexed
  loads are: one four-dword load per vec4 (`ldad.fetch4`), emitted at its first
  use and reused within the block, from an index the program holds in a
  temporary (`SGX535_VERTEX_INDEX`, a `limm`).

Dwords read as integers or Booleans stay in SA (the copy holds raw bits; SA
words convert at the upload), but in [the last program](#the-last-program).

A fetched dword in a branch condition (one the registers have no room for) is refused (the fetch
skips invalid instances), but in the last program.

### Arrays a branch condition reads

A fetch leaves an invalid instance's register as it was, and a task-uniform branch could take that
register. So an indexed array a branch condition is computed from is read as selects among direct
reads of its elements, which are SA registers or literals (at most 192 elements, the last the
default; `nir_uniform_selects.h`, which the fragment backend shares).

A shader has up to three programs, and each draw layout takes the first that links for it, or a
faster one behind it where either has [arrays in scratch](#scratch-arrays). When none links, all
three are tried again in the same order with each [later step](#linking-and-scheduling) of the link:

1. the shorter program (`sgx535_nir_vertex_ir_shorter`), if there is one: only the uniforms the
   conditions read are selects, found after the optimizer, so an if that became selects does not
   count. Constant tables become [if-else trees](#if-else-trees) only when the program is refused or
   does not link with them fetched, all its outputs written and signed 16-bit attributes. A shader
   without one can have the program with [all its arrays in scratch](#scratch-arrays) here;
2. the first program (`sgx535_nir_vertex_ir`): one such read makes every indexed array selects,
   constant tables included;
3. the [scratch program](#scratch-arrays) of the first one.

The first and the scratch program do not depend on the shorter one, and what a draw asks about the
shader before the link (inputs, units, passed positions) is answered from the first. So a shader or
a layout they link is linked whatever becomes of the shorter program.

When the first program is refused, the shorter one takes its place, but only if it links with the
varyings its fragment shader reads, in the shortest form a draw may have (colours not clamped, any
element width). Without and with scratch it is first tried with the link's first step, then with
each later one, whose constant tables also stay fetched when no earlier step links them. Otherwise
the [last program](#the-last-program) is tried by the same rule. When that does not link either, its
reason or its size is reported, and `glLinkProgram` can fail with it. That also refuses a shader
whose tables, fetched, would link for a few layouts only: its other draws would be skipped without
an error of GL. Texture reads count as the unit's alone, the shortest a sampler can ask for. The
varyings are known only for a shader linked together with its fragment shader, whose link leaves the
components it reads. The program of any other shader (linked alone, or before fixed-function
fragments) is taken unchecked.

The shorter program is kept only when it has fewer IR instructions than the first, its loops cost no
more, and it reads the same inputs and units. An array of a few elements often gives none: its fetch
takes more instructions than its selects. It costs more compiles, for these shaders alone: one, or
two when the constant tables are tried as trees; up to four when the first program is refused or
uses scratch, as the shorter one is then tried in scratch too. A refused one whose tables do not
link fetched is compiled again for the second to the fourth step, up to sixteen in all. Each is
repeated when it runs out of registers or constants.

An index outside its array is undefined in GLSL. It may read another element than the first program
would: selects give the last element, a fetch the nearest.

Its selects also take the stride of a loop's phi (`affine_through_phi`): Mesa turns a multiplied
loop index into a phi of its own, and without the stride every dword in reach is an element. A
shader whose first program lacks such a stride gets a shorter program for that too. The fragment
backend does not use these strides.

How to check: `vertex_shorter_link`, `vertex_replacement_link` and `vertex_later_steps` in
`test_blitter_fs.c`, `loop_selects` and `bounded_phi_selects` in `test_shader_indices.c`, and the
`vs-lights*.vert`, `vs-skin*.vert` and `vs-index-bounded.vert` programs of `tests/compiler` in the
[fs-pins gate](../../development/tests.md#fs-pins-gate).

On a GMA 500 a scene of 20,000 vertices with one or eight lights takes 29 to 43 % of its earlier
time. Not measured: a fetch without `.skipinv`, which could leave these arrays in memory.

### Indexed integer and Boolean uniforms

An indexed integer or Boolean uniform is always selects among integer dwords of the
uniform variable's type:

- those its offset's stride reaches (a member of a struct array: the struct's
  size apart);
- or all, when several indexes make no one stride.

The upload converts a dword that is read as an integer for all its reads. The
stride of an integer array in a struct reaches the struct's floats too, and one of
them among the selects would lose its value everywhere. So the layout comes from
the shader's uniform variables, which the driver keeps for this stage.

A layout the type does not give is refused (`indirect
integer uniform`), and so is a read whose offset arithmetic may wrap when
its stride reaches more than 192 elements. [The last program](#the-last-program) reads all of these.

### The last program

A shader whose first program is refused, and for which no [shorter
one](#arrays-a-branch-condition-reads) links, is compiled once more by `sgx535_nir_vertex_ir_last`
(`last_program` in `poulsback_vertex.c`), with limits that no other attempt lifts:

- it may have 4095 IR instructions;
- indexed integers and Booleans, uniforms or constant tables, are fetched as floats are. The copy
  holds an integer as it is, so the program converts the dword behind the fetch (an S32 unpack,
  `fetched_dword`), to the float the upload would have put in SA (past 2^24 cut off, not rounded to
  the nearest);
- where SA lacks room, integer dwords and literals count as float dwords do in the
  [plan](#uniforms-that-do-not-fit-sa), and the ones left out are fetched. A literal then takes a
  memory word (`literals_to_memory`). One that something else than an ALU instruction reads stays;
- a branch may be decided by a fetched word or a texel. The program then takes every value and
  branch as different between the instances (`each_instance`) and runs in per-instance
  [task mode](#task-mode), where no instance decides for another. So no array becomes selects.

It comes last so that a program that fits the usual limits keeps its words, and its arrays' place:
trees that fill a page would else come before arrays in scratch. Here the order is the other way
round: arrays in scratch first, then trees.

Like the shorter program it is taken only if it links with the varyings of the linked fragment
shader. Else the shader is refused: for the last program's own reason, or for its size when it
compiles but does not link.

### Refusals at creation

A program is refused at creation, and its draws are skipped, when its other
constants still exceed SA (the memory words, tables and literals together, are at most 1024), or its
last fetched dword lies past index 65535. A draw whose constant buffer ends before that dword is
skipped as well.

A linked GLSL program's compile (`report_compile_error`) is refused instead when
the reason is a resource limit (`poulsback_link_limit`: the instructions,
registers, constant registers, attributes, more than 16 outputs, memory), with the reason in
`error_message`, which fails the link.

Any other refusal (a vertex texture form) links,
and its draws are skipped and named, as in the [fragment
stage](fragment.md#draw-compilation).

For a program without texture reads, the compile also links the least every draw
contains (no texture coordinates, clip planes or point size) with F32 elements of
four, three, two and one components, the same width for every element, and refuses
the program only when
none of them fits (`SGX535_VERTEX_RANGE` from each of the shader's programs by
[every step of the link](#linking-and-scheduling)): a size, so that refusal fails the link.

A narrower element matters: its missing components read GL's defaults (0, 0, 0,
1), and the link joins a multiply-add by 1.0 with the product it adds, whose own
addend must read 0.0 (`fuse`), so a program can fit with vec3 elements and not
with vec4 ones.

Mixed widths are not tried. A program that reads a texture is not tried: its
words depend on the draw's sampler forms.

## Attributes and outputs

### Attribute layouts

Per-layout linking supplies missing attribute components as `(0,0,0,1)` and
unpacks UNORM8 RGBA/BGRA with `unpckf32u8.scale`.

Packed integer layouts cover normalized/scaled 8-, 16- and 32-bit components plus
signed 16.16 FIXED. Dword integer conversion unpacks the two exact halfwords,
scales the high half by 65536 and adds the low half before optional
normalization. Its factors use local immediate temporaries; linking adds no SA
labels. A half float takes one unpack (`UNPACK_F16`) for each component that the
program reads, without arithmetic. Pure integer attributes remain unsupported.

The link drops an instruction whose result nothing in the link reads, and the writes of a register
that nothing in it reads: a loop hands every value on that code behind it reads
([counting rounds](index.md#counting-rounds)), but a draw may take fewer outputs. This looks at all
of the program at once, so a register read anywhere keeps all its writes.

Single-use multiply/add pairs may become one MAD.

A MAD's first factor is a temporary or an attribute, so 1.0 times a constant plus a value (a matrix
column under a missing w, or `constant - x`) is linked as the value times 1.0 plus the constant,
without a move. Both products are exact, so the bits are the same for every operand.

After that joining, the link drops what a missing component's 0.0 multiplies
(`forward_constant_factors`): a two-component position by a matrix costs what its x, y and the
matrix's last column do. NIR has already folded a 0.0 the shader writes. The result is the MAD's
except where:

- the other factor is infinite or NaN: the product counts as nothing, where the MAD gives NaN
  (GL leaves such arithmetic undefined, OpenGL 2.1 section 2.1.1);
- the sum of 0.0 and -0.0 is -0.0 instead of 0.0.

Which MADs go depends on the instructions and the draw's layout alone, not on the varyings the
fragment program reads. The same position arithmetic over the same layout therefore gives equal
coordinates in every program (a zero's sign may differ where one program reads a product again),
which passes with `GL_EQUAL` depth rely on.

The IR also records which inputs the vertex colours are computed from and which
inputs every other output reads, through data and branch conditions. A flat draw
uses the two sets; where they overlap, it may take a program made of the shader's
body twice, once for the colours
([flat shading](../mesa/draw-state.md#constants-flat-shading-and-ownership)).

### Output layout

The vertex outputs are written in this order:

1. POSITION writes o0–o3.
2. The link then writes the texture coordinates the fragment program iterates,
   in its order and of the sizes it reads (a three-component one as four
   ([UVST](../../re/register.md#hw-tex-003--texture-coordinate-sizes)) and a
   one-component one as two), up to ten 4-DWORD slots (the vertex colours
   COLOR0, COLOR1, BFC0 and BFC1 clamped to [0,1], a component without the clamp where it is the
   constant 0.0 or 1.0 or an unmodified [UNORM8 unpack](../../hardware/shaders.md#unpack-to-f32),
   which are inside).
3. A point draw's size follows.
4. Then a dword for each enabled
   [user clip plane](../mesa/draw-state.md#user-clip-planes). On SGX545 they come before the size.

### More than ten varyings

A fragment program may need more than ten slots (fixed function with eight texture units, both
colours and fog: GL's MAX_TEXTURE_COORDS is 8).

It then iterates a one-component fog or generic varying as a guest in the r or q dword that a
4-dword texture or generic coordinate of the same interpolation does not read (a projective
coordinate's r). The link writes the guest's value there (`sgx535_fs_guest`).

### Split coordinate pairs

A smooth slot whose x, y and z, w are each read only as 2D texture coordinates at the implicit
LOD (two vec2 coordinates the GLSL linker packed) splits into two
two-component slots when a slot is free.

The second iterates the location's z and w (`sgx535_fs_nir.varying_component`,
`SGX535_VERTEX_FROM_Z` in the link), so both reads can be the pixel PDS's own (`split_pairs` in
`fs_nir.c`). A flat or centroid slot, any other use and a projective read keep one slot.

### Output size limit

A draw of points links its size as one more dword after the coordinates, so a fragment program may
use all ten slots there too.

A vertex holds at most 51 output dwords on GMA 500: the position, ten such slots of four
components, a point size and six clip planes, which is all that a GL draw can ask for. Triangle
lists, strips and points with vertices of 45, 48, 50 and 51 dwords were observed to come out right
there. The output partition of 64 dwords holds one such vertex, as it does one of 44: it holds
two only up to 32 dwords.

On GMA 600 a vertex holds 44 (`poulsback_vertex_shader_limit_outputs`), the most that were observed
to be right there: ten slots of three or four components plus a point size or a clip plane exceed
them. That draw is refused by name when it is drawn (the GLSL link succeeds).

## Limits

| Resource | Limit |
| --- | --- |
| Temporaries | 64 without spills (last-use allocation); more than 48 only by the [last three steps](#linking-and-scheduling) of a link |
| Encoded USE instructions per link | 4096, the emit included: a 32 KiB code page, which the USE program counter's 12 bits keep a program inside. More than 2048 only by the [last two steps](#linking-and-scheduling) of a link |
| A relative branch | -2048..2047 instructions: a longer one refuses its program |
| IR instructions | 4095, counted before a link fuses or drops any; more than 1023 only in the [last program](#the-last-program) and the last two steps of a link |
| Inputs | 32 logical vec4 inputs (128 PA words) |
| SA | 128 SA words |
| PDS DMA | eight DMA descriptors, each transferring 1–16 words |
| PDS direct path | four moving-stride slots |

Layouts wider than eight inputs or four distinct moving strides are read in place when
neighbouring inputs share enough DMA spans, else through raw coalesced input storage, with the same
component/unpack semantics
([direct and staged inputs](../mesa/draw-state.md#direct-and-staged-inputs)).

The screen reports 192 instructions for the vertex stage (what an ARB program may declare, in vec4
instructions). So many fit of most, but not of these, whose draws are then skipped with the reason:
SLT and SGE of two variables take 32 to 34 instructions each, so that 119 to 127 of them fill the
page; 120 reads of `c[a.x + n]` do not fit the page either; and 189 MAD, DP4 or XPD that go through
90 parameters twice need more than the 64 temporaries, because a fetched parameter keeps its
registers up to its last reader. Mesa answers `PROGRAM_UNDER_NATIVE_LIMITS_ARB` with true for these
too. The screen also reports the stage's 64 temporaries, a 64 KiB constant buffer (16384 components)
and `indirect_const_addr`: an indexed uniform reaches the adapter as an indexed load, never as st's
if-else trees.

## Linking and scheduling

A link has two forms of the program: as the adapter gave it, and with the snapshots of registers
read from the register itself, where it is not written before the reader. One that runs out of
temporaries can be encoded again with each output's values computed just before the output, but not
a program with branches, registers, scratch accesses or loads of four dwords.

A link has five steps (`enum sgx535_vertex_step`). `poulsback_vertex.c` takes a later one only for
a layout that no program of the shader links by the ones before, so that arrays in scratch come
before if-else trees that need it ([order of attempts](#scratch-arrays)):

1. The first of these that encodes: the first form within 48 temporaries, or reordered within
   eleven; the second form within eleven, also reordered; the first form reordered within 48, then
   the second. For a program with registers the second form in its own order then replaces the one
   found when it is shorter with no more temporaries (`link_shorter`).
2. The second form in its own order within 48.
3. The second form within all 64 temporaries, in its own order or reordered. Typical are skinning
   that computes the whole position before the whole normal (`vs-skin-position-first.vert`) and
   fixed-function lighting of both sides by many lights.
4. The same past 1023 IR or 2048 USE instructions, up to the page (`vs-long.vert`).
5. The same with a packed element's components unpacked anew ahead of each reader (`unpack_again`).
   The other steps unpack each component once, first, and hold it to its last reader: sixteen
   four-component elements that the position and then a colour read need 64 temporaries for that
   alone. Unpacked anew, a component costs one instruction for each reader (three for SNORM) and no
   temporary between them.

A vertex task has [192 temporaries](../../hardware/shaders.md#vertex-task-instances) for its
instances: four of 48 each, three of more than that. The words of a layout that links by an earlier
step do not depend on the later ones.

A draw can still change its program by them. Where the context first asks for a layout with biased
or scaled coordinates and takes the plain one only when that does not link, the asked layout may
link by a later step alone. The draw then runs it with up to 64 temporaries, though the plain layout
links within 48. Both draw the same; the biased one saves the fragment program's work on the
coordinates. The fifth step is tried for the plain layout alone: neither for a biased or scaled one
nor for one with [coordinates of their own](../mesa/resources.md#coordinates-of-their-own), in whose
place the fragment program itself draws. Without a packed element it would repeat the fourth, so it
is left out there.

Failed attempts leave the caller's output untouched. The shader remembers the last eight layouts
that did not link, so draws that take turns with up to eight of them link nothing again
(`vertex_refused_beside` in `test_blitter_fs.c`).

## PDS and task words

In the vertex PDS, source addresses, DMA descriptors and task constants precede
the code; index × stride is computed from the low 16 index bits. SECONDARY PDS
transfers the constant block in bounded lines and starts `nop.end`. The task
waits for the PDS DMA and ends with `emitvtx.end.freep`.

`sgx535_vertex_dma.c` encodes the DMA descriptors of both programs and of the self-contained
packets in `src/raster`. The two users have different words for the same transfer, and
`enum sgx535_vertex_dma_form` in its header names the form and its differences.

The same builders write the SGX545's programs. `sgx_pds_target[]` in `sgx535_pds_words.h` holds the
two differences: a program's data alternate between the two banks by rows of two dwords instead of
eight, so programs are shorter, and a DMA descriptor's line distance lies one bit higher. The task
words are its own (`sgx545_vertex_task`): the code bank and the address with the temporaries in
fours over them. A draw without constants still names a program that starts a task.

[The recovered vertex contract](../../re/findings/vertex-fetch-and-output.md)
owns the field meanings;
[GPU vertex shading](../mesa/draw-state.md#gpu-vertex-shading) owns draw
eligibility and BO lifetime.

The vertex encoder emits its instructions through `use_encode.c`, as the fragment
backend does.

A draw of the driver's own that passes its inputs through (the load draw, a volume slice, the X
driver's Render draws and the video draw) takes `sgx535_vertex_passthrough`: one repeated move for
each sixteen dwords, then that terminal word. The packets in `src/raster` use the same generator
(`sgx535_vertex_use.c`).

## Local memory encoding

`use_encode.c` also assembles the forms of per-instance local memory (the vertex
IR below carries them; the adapter emits them for indexed arrays, above). Each is a
sequence of instruction records through `sgx535_use_encode`, like every other
instruction.

The forms:

- `sgx535_use_index` is the first half of the constant-memory read (`pcku16f32`
  and `and`, the dword index masked by an SA word).
- `sgx535_use_local` is the second: `imae` of that index by #4 plus an SA word
  (stride << 16 | byte offset), then one `ldld` or `stld` per dword (AMODE local;
  a load also `bpcache`, DRC0 and never predicated; the offset always a register).
  All words of an access and of its base carry `.skipinv`, or none, for a fragment
  program that runs its quad's
  [invalid pixels](fragment.md#invalid-instances).
- `sgx535_use_pipe_base` adds 64 strides per USE pipe to the base once (`limm`,
  `and` of g17 with the number of pipes less one, `imae`), because the instance
  number covers 64 instances per pipe.
- `idf` (the ST path) and `wdf` fence a store before a later load and at the
  program's end.

The address is the base (a temporary or an SA word) plus the stride times the
instance number plus the byte offset.

Every local load has `bpcache` and none an immediate offset
([HW-SHADER-016](../../re/register.md#hw-shader-016--local-memory-words)). The base for
each pipe keeps the pipes' areas apart.

The USE model of the unit tests (`tests/unit/sgx535_use_sim.c`) refuses code that breaks these
rules, a load without `bpcache` or a missing fence included.

## Vertex IR local memory

The vertex IR carries local memory as four operations (`sgx535_vertex.h`):

| Operation | Meaning |
| --- | --- |
| `LOCAL_AREA` | Names the SA word that holds the area's address and gives the stride in bytes (a multiple of four, at most 1020, so that 64 strides fit the low half of the `imae`; one per program, defining nothing). |
| `LOCAL_INDEX` | Makes the dword index of an F32 under an SA mask. |
| `LOCAL_LOAD`, `LOCAL_STORE` | Move one dword at that index plus an SA byte offset, so a vec4 is four of each. |

The encoder keeps the pipe-adjusted base in a temporary after the registers
(three instructions ahead of the program, only when something accesses the
area).

Fences. Stores stay pending until the encoder emits `idf` and `wdf`:

- before the next load;
- before the end.

Every branch target of a program with a store counts as having stores pending (a back edge may
carry one), so the first load after it is fenced too.

Consecutive loads share one `wdf`, at most four of them. From the study
of vendor material, not measured on a device, the USE allows up to seven
asynchronous operations (loads, samples, fences) outstanding on each of its two
DRC registers; four on DRC0 is this encoder's choice, not that limit
([HW-SHADER-H002](../../re/register.md#hw-shader-h002)). A program that issues
more loads on one counter before one `wdf` and compares every loaded value with
memory would test it.

Local accesses keep `.skipinv` whatever the instruction's uniform flag says. A
load never writes an output or a register directly: the link moves its value.

## Vertex texture reads

Vertex shaders can read 1D, 2D, cube and 3D textures. This section covers the IR
operations, the adapter that produces them, the reads USE makes itself and the LOD cutoff
for one filter pair.

### IR operations

The vertex IR also carries one texture read, `SAMPLE` (`sgx535_vertex.h`):
`smp2d` with an explicit LOD (mode REPLACE) on the sampler's state words, three or
[four on SGX545](index.md#two-instruction-sets). Those words sit in consecutive SA registers as the
fragment stage's dependent reads have them, with u and v moved to two consecutive
temporaries first.

It defines the texel as one packed dword that `UNPACK` reads a byte at a time
(`unpckf32u8.scale`; the sources of an unpack are PA registers, a texel or a fetched dword).

The task keeps one sample in flight. The encoder emits `wdf drc0`:

- before the first read of the texel;
- before the next sample;
- before a branch and its target;
- before the end.

It keeps `.skipinv` whatever the instruction's uniform flag says.

`SAMPLE_CUBE` reads a cube map the same way: `smp3d` (CDIM 2, the fragment
stage's form for a cube) on the direction `s, t, r` moved to three consecutive
temporaries, the LOD its fourth source, and the texture unit selects the face.
Four temporaries are live while it issues (the direction and the texel), a fifth
for a LOD with modifiers or a cutoff.

### Tests and device results

`test_sgx535_vertex.c` runs the words of both reads on its own word model and on the USE model.
On GMA 500 the dEQP-GLES2 vertex texture cases for 2D and cube textures ran on two machines
with the same results.

One failure is open: texturecubelod at LOD 7 and above reads wrong values, cause not found.

### Adapter

The adapter reads a `txl` of a 2D sampler as one `SAMPLE`, and of a cube sampler as
one `SAMPLE_CUBE` of the three components of the direction as NIR gives them (the
texture unit selects the face, as for the fragment stage's cube reads). A 3D
sampler's `txl` is a `SAMPLE_CUBE` of its three coordinates too: the volume's words
take CDIM 2 as the fragment stage's volume reads do.

Each has a `CHANNEL` placeholder for each component of the result the program reads.

A read without a LOD is read at LOD 0, and a projective or 1D read is made a 2D one
(`nir_lower_tex`). So is a rectangle read, whose coordinate is divided by the texture's size:
`SGX535_VERTEX_STATE` constants (the fragment stage's `TEXSIZE`), which the draw fills.

A sampler array's element (GLSL 1.20 indexes one by a constant or a loop index; st passes the
array's first unit and the index as a texture and sampler offset) is one unit's read:

- A constant index is folded into the unit (`nir_lower_tex`).
- An index left at run time after unrolling becomes an if-else tree on it with one read of
  each of the array's units (`unit_offsets`; the array's sampler uniform gives its first unit
  and length, and a shader without its uniforms reads each unit it declares from the array's
  first).

An index past the array reads its last unit.

A read with gradients of its own (`texture2DGradARB` and the like) is one at the LOD
[made of them](fragment.md#lod-and-level-selection), as in a fragment program.

The sampler's state words are `SGX535_VERTEX_TEXTURE` constants
(`sampler << 2 | word`), appended together so that they are consecutive SA
registers, the first of them the sample's target. The draw supplies them from
the textures it captures for the units `poulsback_vertex_shader_samplers` names
([sampler ownership](../mesa/resources.md#surface-and-sampler-ownership)).

Refused by name:

- fetches, other size and level queries, gathers, and the shadow compare of a cube
  or a volume;
- other dimensions (1D and external reads are 2D ones above, an RGB
  EGLImage being a 2D texture);
- array (cube arrays too) and integer samplers;
- offsets;
- a unit past `SGX535_VERTEX_SAMPLERS`.

### Channel forms

`sgx535_vertex_nir_link_forms` resolves each `CHANNEL` for its sampler's form
(`struct sgx535_vertex_sampler`: the texel class and the GL swizzle). Each
channel becomes either:

- the `UNPACK` of the byte of the texel dword that holds the component (R, G, B,
  A of a U8X4 texel in bytes 2, 1, 0, 3; the R of U8 in byte 0, R and G of U88 in
  bytes 0 and 1); or
- a move of 0.0 or 1.0 for a channel the texel lacks (alpha 1.0) and for a
  swizzle's zero and one.

A program that reads a texture does not link without forms, and a shader's variant is keyed by
them (`poulsback_vertex_shader_program_biased`). The screen reports
`POULSBACK_VERTEX_TEXTURE_UNITS` (8) vertex samplers of the program's `SGX535_VERTEX_SAMPLERS`
(16).

Eight, because a program reading every published unit with each read expanded must still link:
eight reads of an RGBA8 2D level with LINEAR and CLAMP_TO_BORDER take 713 IR instructions and 87 of
the 128 SA constants, twelve do not fit. Heavier forms stay bounded by the program's
limits at any unit count.

### Expanded reads

A read the texture unit does not make alone from vertex state words is rewritten
in USE before the link (`sgx535_vertex_nir_texture`, `vertex_texture.c`). Its
sampler's form has `expand` set, with the texture's target (2D, cube or 3D), the
wrap of each coordinate, the filter and whether USE computes the LOD. The
arithmetic is the fragment stage's for the same form (`fs_emit.c`), so both
stages read the same values from the same words:

- GL's lambda: the program's LOD plus the sampler's bias within its limit,
  clamped to MIN_LOD and MAX_LOD (`LOD`: bias, MIN_LOD, MAX_LOD, the bias
  limit); then the cutoff above. The words carry no bias.
- REPEAT, MIRRORED_REPEAT and GL_CLAMP made on the coordinate, through words
  that clamp to the edge; a border axis selects the border colour (`BORDER`)
  where the coordinate is outside [0, 1).
- A bilinear filter over nearest taps at level 0: the texel centres around
  `u w - 1/2` (a volume's eight taps), each tap wrapped and bordered alone.
- One read per plane: RGBA16F reads two F1616 planes (`UNPACK_F16`: R G then
  B A, low half first), RGBA32F four F32 planes (a move of each dword).
- An sRGB texture (`decode`): its storage read through words without the gamma
  read and with nearest filters (`TEXTURE_DECODE`), R, G and B of each texel
  decoded (IEC 61966-2-1, `c / 12.92` below 0.04045, else
  `((c + 0.055) / 1.055)^2.4` as `exp2(2.4 log2)`) before any filtering.
- A 2D depth compare (`compare`, GL's function plus one): each tap's depth
  against the reference clamped to [0, 1], 1.0 or 0.0 in R, then the bilinear
  weights and the swizzle (the depth mode).

    The adapter makes a 2D shadow `txl` a `SAMPLE_COMPARE` (s, t, the reference,
    the LOD), which only the expansion takes: the link refuses it, so the
    texture unit never reads 2D words as a cube.

    Outside a bordered axis the depth is the border colour's R (GL 4.6 8.14.2),
    read from the `BORDER` constant of a channel that shows R.

    A depth chain compares each tap of each level read before the levels'
    weights; a chain's GL_CLAMP takes the border in its bilinear level reads,
    which follow `min_linear` and `mag_linear`.

    A one-level read whose min and mag filters differ is a chain of one level
    (`levels` 1), of any format.

- GL's level (`levels`, `mip`, `min_linear`, `mag_linear`): each level of a
  stride, depth or volume chain read through its own words and sizes
  (`TEXTURE_STRIDE_LEVEL`, `LEVEL_SIZE`), nearest or
  bilinear by GL's min or mag filter.

    Under `NEAREST_MIPMAP_*` (`mip` 1) the level with lambda above k - 1/2 is
    selected; under `LINEAR_MIPMAP_*` (`mip` 2) each level is weighted by `max(0,
    1 - |clamp(lambda, 0, q) - k|)`. The mag filter's read is selected where
    lambda is at most the cutoff (0.5 with `lod_cutoff`, else 0).

- A padded volume (`volume`): each coordinate of level k mapped into the stored
  texels after its wrap, `clamp(c n_k / p_k, 1 / 2p_k, (n_k - 1/2) / p_k)`,
  where `n_k = max(n >> k, 1)` and `1 / p_k = min(2^k / p, 1)` (`VOLUME_SCALE`).
- A level choice (`select`): an sRGB chain under a NEAREST_MIPMAP_NEAREST min filter
  and a LINEAR mag filter, the unit's nearest read of GL's level through words
  without gamma, or level 0's bilinear read where lambda is at most 0.5.
- A padded cube (`cube`, the fragment's map): the face by the major axis (z over
  y over x on a tie), the direction scaled by `n / 2 |major|` and clamped to
  `(n - 1) / 2`, then into the stored face's texels (`CUBE_SCALE`). A chain
  (`CHAIN`, and a power-of-two cube viewed from a level above 0, `POT_BASE`)
  selects GL's nearest level by lambda.

The taps of a bilinear read are folded as they are read, so at most four tap
results are live. A read whose expansion is past the program's limits (4095
instructions, 128 SA words, the temporaries) is refused by name for its draw; for the
SA words only when moving uniforms out of them, below, does not help. One read of a
2048-sided trilinear chain fits, of RGBA8, sRGB, RGBA16F or depth, wrapped in USE or
not; the trilinear sRGB one is 2352 instructions.

The new reads name `SGX535_VERTEX_STATE` constants (the fragment stage's
constant kind and value), which the draw fills as the fragment stage fills that
constant from the same capture. The first state words that the reads of a unit name take the place
of the unit's `SGX535_VERTEX_TEXTURE` constants, which no read uses any more. A sampler without
`expand` keeps the read above.

The adapter does not know a texture's format, so it may have filled SA with uniforms, and an RGBA32F
texture needs three reads' words more than its first: a skinned vertex with lights and shadows that
reads its bones from one. Such a program is expanded with uniforms read from the draw's copy, as
those past SA are (`sgx535_vertex_nir_texture_spill`):

- It takes one vec4 of CB0 after another until the constants fit, first the one that frees the most
  words, then the one with the fewest reads, a read inside a loop counted four times.
- Each block of code loads a vec4 once, six instructions and a move for each dword that it reads.
- A uniform stays in SA if the position or an output copies it, or if an instruction that is the
  same for the whole task reads it: a branch may depend on that value, and a load leaves the invalid
  instances out.

Only the plain layout of a draw comes to this, after all of its programs were refused by every step
of the [link](#linking-and-scheduling), so no draw that links otherwise changes its program. A
program whose constants fit does not come to it, and one whose expansion runs out of instructions on
the way is refused there, since a further fetch only adds to the expansion.

### LOD cutoff for NEAREST_MIPMAP with LINEAR magnification

A sampler whose min filter is `NEAREST_MIPMAP_*` and mag filter `LINEAR` has
`lod_cutoff` set in its form, for a texture of one level too.

The problem: GL (ES 2.0 3.7.7) reads an LOD up to 0.5 as magnification for that
pair, but the texture unit's magnification ends at LOD 0, so in (0, 0.5] it
filters as minification: on GMA 500 a cube read at LOD 0.376 gave a blend of levels 0 and 1
where GL has bilinear level 0.

The fix: the link sets the `SAMPLE`'s `CONDITION` to 1, and the encoder:

1. moves the LOD into a temporary;
2. `fmad` 2 x LOD in the sample's own result register;
3. `test.le` of it against c52 (1.0) into p0;
4. `fmax` of -c52 twice under p0.

The unit gets -1.0 (level 0, magnified) unless the LOD is above 0.5. Every other
sample is unchanged.

GL decides by the sampler's biased, clamped LOD. Under a LOD bias or clamp the read
is an [expanded read](#expanded-reads) whose USE lambda comes first, so the test sees
GL's lambda.
