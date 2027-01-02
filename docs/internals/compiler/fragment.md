# Fragment backend

The fragment backend is the part of the shader compiler that turns a
GLSL or fixed-function fragment shader into SGX535
[USE](../../reference/glossary.md#other-terms) code. It takes NIR from
Mesa's state tracker (st/mesa) and produces a program body plus a linked
output variant that the GPU draw path submits.

The work is split across four files:

| File | Role |
| --- | --- |
| `fs_nir.c` | lowers a private clone of st/mesa NIR to the scalar IR in `sgx535_fs.h` |
| `fs_emit.c` | emits through `use_encode.c` |
| `fs_flow.c` | admits per-pixel flow |
| `fs_epilogue.c` | links an output variant |

The library and the window integration have different scopes.
[Library contracts](#library-contracts) describe what the backend library
accepts and how it lowers, emits and links a program.
[Window integration](#window-integration) describes the narrower set that
GPU-shaded draws use today.

Register names used below: PA registers hold iterated inputs, SA
registers hold constants and TEMP registers hold temporaries.

## Library contracts

This part covers the backend library: its IR, lowering, emission,
constants, local memory, output epilogues, the byte-colour fast paths,
the uniform-keyed variants and texture sampling.

### IR

Instructions define scalar values; source modifiers stay explicit.

Per-pixel conditions become 1.0/0.0 values for selects and kills.

#### Uniform and per-pixel control flow

Branches and loop conditions are uniform per task, except in per-pixel
flow programs (MODE1, `fs_flow.c`). Those programs admit:

- loops with a per-pixel exit, nested or in sequence, and uniform loops round, inside or beside them;
- ifs, breaks and continues inside loops;
- 2D texture reads at an explicit LOD, inside the loops and after them, since such a read takes no
  other pixel's coordinate, and implicit ones where
  [every LOD reads level 0](#level-0-in-per-pixel-flow);
- [indexed uniform reads](#indexed-uniform-reads) as fetches, inside the loops, in their exits and
  after them (measured on GMA 500 and GMA 600);
- `gl_FragCoord`, `gl_FrontFacing` and a discard, inside the loops and after them;
- terminal colour and depth outputs.

The unit filters the read, of a texel in one dword of four bytes or one. USE may wrap its coordinate
(REPEAT, MIRRORED_REPEAT) and map it (the APRON constants). A sampler whose filter, border, level,
sRGB decode or compare USE makes, or a wider texel, refuses the body as "varying loop read form".

The adapter also admits one per-pixel outer guard around uniform loops and a terminal colour merge.
Not measured: that form with mixed and helper lanes, and a second phase behind it. So a discard, a
written depth or a memory fetch beside such a guard is refused. A program that is refused so, or
that has another if round a loop, takes the if as the loop's
[first exit](#a-guard-as-a-loops-first-exit). An alpha test and the stencil workaround are not the
program's but a draw's key, and a link of them behind the guard is refused. Such a draw takes a form
of its own, adapted once with the if as the loop's first exit; without that form it is skipped, "a
second phase behind a guard round per-pixel loops". Other reads and quad effects are refused for
this family.

Without a guard its epilogue is any other body's: the words follow the loops, in the pixel's own
instance. Blends and logic ops, and the second phase of an alpha test, a discard, a written depth or
the [stencil workaround](#stencil-workaround-stencil_pt), are drawn (measured on GMA 500 and GMA
600). A stencil write beside a blend or a logic op that reads the target needs two phases. A
discard, an alpha test or a written depth gives them, and so does the stencil workaround where the
draw does not cover the target. Without any of these it is refused, as the form with one phase is
not measured.

Compares and selects are admitted inside its loops and after them. They need no predicate unless the
temporaries run short ([conditions](#conditions)); p0 never holds a test across a loop's end, and p1
may hold a discard's verdict there. A predicate is the pixel's own: one that is set ahead of a
per-pixel loop holds through the loop and behind it, also where the pixels of a quad leave the loop
at different rounds (measured on GMA 500 and GMA 600).

#### Level 0 in per-pixel flow

An implicit read takes its LOD from the quad's four coordinates, which pixels that have left the loop
no longer give. Where the LOD changes nothing, the read needs none: without a mip filter, or from a
view of one level, each LOD reads level 0, and with the same minification and magnification filter it
reads it in one way. The draw's sampler and view decide that (`poulsback_fragment_texture.level0`), for
each unit that an implicit 2D read of the program names. The key's `level0` holds those units, and
the read becomes an `smp2d` at LOD 0 (`SGX535_FS_TEX_LEVEL0`) through the words of the implicit read.

A change of the sampler that changes this gives another body. A draw with any other sampler is
refused as "varying loop effect or flow". The adapter knows no sampler, so it unrolls a bounded loop
with an implicit read as before.

#### Levels and filters made in USE

Where USE picks the level or the filter of a read (a chain in rows, two filters on one level, a
padded volume or cube, a cube from a level above its first), it takes the coordinate's gradients.
Uniform flow admits these reads in an if and in a loop. Every pixel of the quad runs the same way
there, the invalid ones too: a program with such a read has no `.skipinv`, so its counters and
conditions hold in them, a discarded pixel runs to the end, and the loop cap counts the rounds of
the whole quad alike.

Such a read leaves nothing behind for another arm or round. It makes its state words in temporaries
of its own right before it, a branch waits for the samples in flight, and p0 ends at a branch. How
to check: `level_reads_in_uniform_flow` in `test_sgx535_fs.c`.

In a program with per-pixel flow the pixels of a quad may be in different places, also in an if on a
uniform inside a per-pixel loop. Its reads stay as named above.

Two reads keep the unit's own level in uniform flow: a power-of-two cube's from level 0, whose level
in USE costs 39 instructions more, and one under a
[fraction of a LOD clamp](#lod-and-level-selection). The BGRA8 chain that the clamps hold at one
level keeps its shorter form
([stride chains](../mesa/resources.md#bgra8-stride-mip-chains-with-a-linear-mip-filter)).

#### Branch padding and comparisons

The backend pads branches that would share one instruction pair (hypothesis: such
a pair misbehaves). Inserting a coefficient-fetch instruction can require an
extra pad to preserve branch pairing.

An ordered comparison that controls the sole discard keeps the fragment
when the difference is unordered. The less-than test is assumed to treat
either sign of zero as zero.

VAR loads and stores carry values across merges and loop iterations.
A store with imm 1 acts only when the draw's cap has ended a loop
([counting rounds](index.md#counting-rounds)).

#### Size limits

| Item | Limit |
| --- | --- |
| IR instructions accepted by the compiler | up to 2,048 |
| emitted body | up to 2,047 USE instructions in 4,094 words |
| temporaries | 64 |
| SA words | 128, including reserved sa0 |

### FMAD fusion and reads

After optimization Mesa's late algebraic pass fuses a product that only
feeds adds into one FMAD with its add; a precise add (no contraction)
keeps both.

The USSE's FMAD rounds its product before the add (measured on GMA 500 and GMA 600:
`MAD(a, b, c) = MAD(MAD(a, b, 0), 1, c)`; [the two roundings](#work-on-uniforms)). So fusion
changes no result but the sign of a zero sum (a MUL is an FMAD adding
+0). NIR still folds an ffma with one rounding.

How the byte-colour searches read an FMAD:

- A colour's byte forms read an FMAD of byte sources as its product plus
  the source.
- The uniform colour's search (`sgx535_fs_color_uniform`) reads its
  factors and source as a sum's.
- An FMAD with a factor of 1.0, as a [folded uniform](#products-with-uniforms-of-0-and-1)
  leaves it, is to both the sum of its other factor and the source.
- A source modifier on the FMAD keeps the F32 body.

#### Texture reads in flight

A read whose coordinates are consecutive components of one varying, from
any first one (two vec2 coordinates the linker packs into one slot),
reads them at that varying's PA registers.

Outside flow up to seven USE reads are in flight on drc0 before one
`wdf`. The adapter binds a read's lanes at their first use in the block,
and a lane waits only while its own read is in flight. A shader whose
held results exhaust the temporaries is refused, not waited earlier.

The backend writes the registers of a read's coordinates, LOD and
gradients again without a wait. Static evidence, not measured on a
board, says that the unit takes them at issue and that only the result
waits for the `wdf`
([HW-SHADER-H004](../../re/register.md#hw-shader-h004)). Coordinates
staged in primary attributes are the exception: the backend waits for
the reads under way before it writes them. A draw with two reads at
computed coordinates, beside the same draw with a `wdf` between the
reads, would test it.

### NIR lowering

This section lists the NIR lowerings and the retry paths that adapt a
program again when its first form is refused.

The tries of one program share the beginning of the lowering, up to its first
optimization: it runs once, and each try goes on from a copy of its own
(`begun_once`). A try whose choice changes that beginning, loops kept or
bounded, an outer guard, arrays in scratch memory or as selects, runs it anew.
Nothing of it is kept after the compile
([fs-tries-table.frag](../../../tests/compiler/fs-tries-table.frag)).

#### Shared lowerings

The lowerings both stages share (`nir_lowering.h`: division, pow, sqrt,
saturation, interpolation, the sign of an integer and related operations; sin/cos as one
degree-5 polynomial in U^2 on [-pi, pi], within 1e-6 there), plus sign,
which this backend has no form for. The state tracker's fragment options
take the same set, so its passes run on those forms too. A trunc is
lowered by the adapter, once NIR has dropped those of whole numbers.

#### Control flow

- Per-pixel ifs are flattened into selects/kills, including their
  texture reads, which then run for every pixel.
- A loop with a constant bound unrolls up to 16 rounds, and up to 128 when that leaves no control
  flow. Where the unrolled program has too many constants,
  [uniforms](#bodies-with-too-many-uniforms) come from the draw's copy and
  [literals](#bodies-with-too-many-literals) are made where they are read. So 64 rounds over 256
  uniform dwords unroll
  ([fs-loop-long-uniforms.frag](../../../tests/compiler/fs-loop-long-uniforms.frag)), and so do 120
  rounds with a literal each: 1552 instructions, against a price of 2862 as a loop
  ([fs-loop-long-literals.frag](../../../tests/compiler/fs-loop-long-literals.frag)).
- A program that still does not fit, in the instructions, the registers or the constants, is adapted
  once more with its long loops kept (`KEEP_LOOPS`), and uniforms leave the registers beside them,
  too. 30 rounds of 4 sines, 4 cosines and a `normalize` are 129 instructions so
  ([fs-loop-kept.frag](../../../tests/compiler/fs-loop-kept.frag),
  [fs-loop-kept-literals.frag](../../../tests/compiler/fs-loop-kept-literals.frag),
  [fs-loop-kept-uniforms.frag](../../../tests/compiler/fs-loop-kept-uniforms.frag)). It is the last
  form tried: where [fetches](#indexed-uniform-reads) in place of selects make the unrolled program
  fit, it unrolls ([fs-loop-long-fetches.frag](../../../tests/compiler/fs-loop-long-fetches.frag)).
- A dominant inequality-break against an iteration-invariant value also
  bounds a pure loop to one body when its finite constant F32 induction
  step provably changes the initial value. Without the bound such a
  loop on a per-pixel value stays a loop
  ([fs-loop-one-round.frag](../../../tests/compiler/fs-loop-one-round.frag)).
- Mesa's upper-bound unroller preserves zero/one-body outputs and exit
  phis.
- Booleans retain their canonical representation through control-flow
  optimization.
- A remaining divergent branch outside the per-pixel flow contract
  refuses.

If ordinary lowering refuses an outer guard, a retry keeps its uniform
loops rolled and Mesa coalesces phi webs into the existing bounded VARs;
the same loop budget still applies. A program that the ordinary path
accepts keeps it.

#### Unrolling a per-pixel loop

A program with per-pixel flow is adapted again with its innermost per-pixel loops unrolled, and so is
one that the adapter refuses for a per-pixel branch or exit, or for an indexed uniform in a per-pixel
loop or in a branch condition. The unrolled form replaces a refused one, and also:

- one that reads a texture, as the unrolled form takes every sampler form;
- one whose loops do not compile: per-pixel flow's contract refuses it (`fs_flow.c`: a size query, a
  derivative or a scratch access in the same program, or the loop inside a uniform if), or its
  values do not fit the temporaries, since per-pixel flow cannot spill and the unrolled form can;
- one whose loops compile, when the unrolled form needs no spill and its price is so far below the
  price with the loops that it is likely the shorter way (`straight_pays`, below).

A program's price (`sgx535_fs_program.price`) is what a pixel runs that stays in each loop up to
that loop's own static bound: a nested loop's rounds count for each round of the one round it, a
loop without a static bound counts for 16, and an instruction that waits for memory (a local
access's, or a fetch's from the draw's copy) counts as four.
[Work on uniforms](#work-on-uniforms) that the draw does counts nothing.
It tells the time of both forms within 7 % on GMA 500 and on GMA 600 (measured with loops of 18 and
24 rounds). How soon the pixels leave decides the rest:

| Rounds a pixel runs | Time of the loop against the unrolled form (GMA 500, GMA 600) |
| --- | --- |
| all | 2.2 to 2.3 times |
| a quarter | 0.82 to 0.85 times |

The compiler cannot count those rounds. It takes the form of the exits as the sign
(`exits_on_computed`, `straight_pays`):

- Every exit compares counters, or what they alone fetch, with values that no round changes: the
  pixels run some share of the rounds, none to all. A counter is a value to which each round adds,
  or which it multiplies by, something that every round has alike: a literal, a uniform, an input,
  a value from before the loop, or what is calculated from these. The unrolled form is taken below
  two thirds of the price with the loops, about the time of a pixel that runs half of the rounds or
  a little more.
- An exit reads what the rounds compute from one another: a fractal, an iteration that converges, a
  march along a ray without a texture. Most pixels leave such a loop long before its bound, so the
  unrolled form has to cost no more than a quarter of the price with the loops. A root by Newton's
  rule in 20 rounds is 28 instructions as a loop, of price 465, and 201 unrolled: it stays a loop
  ([fs-loop-converge.frag](../../../tests/compiler/fs-loop-converge.frag),
  [fs-loop-escape.frag](../../../tests/compiler/fs-loop-escape.frag),
  [fs-loop-march.frag](../../../tests/compiler/fs-loop-march.frag)).

The sign can be wrong: pixels inside a fractal's set run every round, a ray that sums opacity until
little is left may run most of them, and a loop left by its counter can be left in its first round by
every pixel. It also stands for the whole program: one exit on a computed value keeps a loop beside
it that is left by its counter, too. Mesa's own unrolling goes first, up to 16 rounds, whatever the
exits read, and a program that reads a texture is unrolled wherever its loops have static bounds.

Example: with a sum and a compare of the counter a round, 24 rounds have a price of 147 unrolled
and of 484 as a loop, so they unroll. A loop that is left by its counter stays:

- past the temporaries: with 40 such rounds
  ([fs-loop-bounded-spill.frag](../../../tests/compiler/fs-loop-bounded-spill.frag)), or with 17
  that change eight values, as an unrolled round has a select for each
  ([fs-loop-bounded-selects.frag](../../../tests/compiler/fs-loop-bounded-selects.frag));
- when its body is so long that the count and the exit are little beside it
  ([fs-loop-bounded-body.frag](../../../tests/compiler/fs-loop-bounded-body.frag)).

Each unrolled loop has a static trip bound whose NIR cost times that
bound stays within 2,048. Mesa's unroller keeps the per-pixel exit as
ifs, which flatten. The result replaces the program only when no
per-pixel flow is left and its body compiles.

Its loops then run to their bound with no loop cap. So a draw charges its whole program per
pixel of its mask to the job's loop sum, and past a quarter of one draw's budget it is drawn in
bands ([splitting a frame into jobs](index.md#splitting-a-frame-into-jobs)). A pixel that leaves such
a loop early runs the rest of it, too.

#### A guard as a loop's first exit

Per-pixel flow takes ifs inside loops only, but for its one outer guard. A program that no other
form takes, or whose per-pixel form does not compile, is adapted once more with every if round a
loop, uniform or per-pixel, moved into the loop (`guards_into_loops`):

- both sides of the if run, one behind the other, and a select takes each merged value;
- each loop of a side gets a first exit for the pixels that would not have come to it. What the loop
  leaves such a pixel is undefined, and no select takes it;
- a discard of a side gets the side's condition.

Of the ifs in a loop that all pixels leave together, those by pixel move, into the loops they stand
round. In a loop that each pixel leaves by itself they stay, as per-pixel flow takes them there.

An [indexed uniform](#indexed-uniform-reads) that a loop under such an if reads is a fetch then,
where selects over its array do not go into the form.

An if whose sides write something else, or jump, stays, and then so does the refusal. The price is
that every pixel runs what stands beside the loops on both sides.

A program that keeps its outer guard is adapted this way too for the draws that test alpha or write
stencil (`sgx535_fs_from_nir_unguarded`); the others keep the shorter guard
([draws under a cut mask](../mesa/draw-state.md#stencil-writes-under-a-cut-draw-mask)).

How to check: [fs-guard-loop-in-loop.frag](../../../tests/compiler/fs-guard-loop-in-loop.frag),
[fs-guard-loop-index.frag](../../../tests/compiler/fs-guard-loop-index.frag),
[fs-guard-loop-nested.frag](../../../tests/compiler/fs-guard-loop-nested.frag),
[fs-guard-loop-pixel.frag](../../../tests/compiler/fs-guard-loop-pixel.frag),
[fs-guard-loop-uniform.frag](../../../tests/compiler/fs-guard-loop-uniform.frag),
[fs-outer-guard-discard.frag](../../../tests/compiler/fs-outer-guard-discard.frag).

#### Indexed temporaries

A read-only F32 array of three dwords or more with an index that is no
constant once the unrolled loops have folded becomes constant memory (below),
unless a per-pixel loop is left, or any loop under a guard only some pixels
pass: such an array keeps its trees. A loop whose exit reads such an array
counts as per-pixel here. A copy of the program that is optimized, its loop
nests unrolled whole, tells which arrays keep such an index
(`move_arrays`). Every element read at an index that folds is a literal, also
of an array in constant memory.

An array that a loop's counter indexes goes to memory as well where the loop still
stands at that point, as the outer loops of a nest do: only the innermost ones have
unrolled. So does one read behind the loops at an index that they computed. A read of memory is one
instruction for the unroller, a tree as many as the array has elements. So a nest over a table of 25
vec4 unrolls and has the instructions of the sum written out by hand, and one that is too long to
unroll fetches in each round.

Only for a program with an array that moves for this reason alone, in the first form tried or in the
one that `best_form` ends with, is the form with that array a variable made as well
(`COUNTED_TREES`). `from_nir` takes that second form where it compiles, unless the one with the array
in memory compiles too and has the lower [price](#unrolling-a-per-pixel-loop), or at the same price
the shorter IR. Prices compare the forms only where every pixel runs the rounds they count. So the
variable stays where a loop without a static bound is left in either form, or per-pixel flow is: how
early pixels leave is not known, and a loop of trees that most leave at once runs less than all its
rounds unrolled.

How to check:

- only the array in memory compiles: [fs-array-const-nest.frag](../../../tests/compiler/fs-array-const-nest.frag),
  [fs-array-const-nest-long.frag](../../../tests/compiler/fs-array-const-nest-long.frag);
- both do, and memory is taken: [fs-array-const-nest-memory.frag](../../../tests/compiler/fs-array-const-nest-memory.frag);
- both do, and the variable is taken: [fs-array-const-nest-skip.frag](../../../tests/compiler/fs-array-const-nest-skip.frag) by its price,
  [fs-array-const-nest-early.frag](../../../tests/compiler/fs-array-const-nest-early.frag) and
  [fs-array-const-nest-leave.frag](../../../tests/compiler/fs-array-const-nest-leave.frag) for their per-pixel exits,
  [fs-array-const-nest-selects.frag](../../../tests/compiler/fs-array-const-nest-selects.frag) and
  [fs-array-const-nest-fetch.frag](../../../tests/compiler/fs-array-const-nest-fetch.frag) beside an indexed uniform.

An array of integers or Booleans keeps its trees in the first form. Where that leaves such an array
that memory can take (`integer_tables`), the program is made once more with these arrays in memory
too, each word the value as F32 (`INTEGER_TABLES`), and takes that form where the first does not
compile, or where both have rounds known as above and memory has the lower price. It is not made for
an array that is written in a loop, whose every index has folded, or that only the counters of loops
index in a program that has no loop left. With `COUNTED_TREES` a program has three forms at most:
beside a table of floats that asked for that variable, it is not tried again for the integers.
Every compile of a program goes this way, also that of a variant for its uniforms' values, which a
draw starts.

The words become F32 only once the reads whose index folds are literals (`integers_to_f32`), also where
the index is computed from another such read (`memory_literals`): these are the integers themselves,
also 16777217 and the largest one, which F32 does not hold.

A table of 64 integers and one of 16 Booleans take 35 instructions in memory, two of them fetches,
and 167 as trees ([fs-array-integers-const.frag](../../../tests/compiler/fs-array-integers-const.frag)).
With 400 elements each
([fs-array-integers-large.frag](../../../tests/compiler/fs-array-integers-large.frag)) only memory
compiles. [fs-array-integers-exact.frag](../../../tests/compiler/fs-array-integers-exact.frag) has a loop
that reads such long integers beside the pixel's own index. None is measured on a board.

Other indexed temporaries become if-else trees of direct accesses, which the screen's
`indirect_temp_addr` leaves to this front end.

A program those trees exhaust (phis, instructions, or temporaries with its own key,
where a body that compiles only by [spilling](#temporaries-by-spill)
counts as exhausted: each value there costs a store and a load) is adapted
again without them, and only then:

- An array used in one block that runs once forwards its stores to its
  loads as selects, the oldest store the default, and holds no
  temporaries.
- Any other F32 array keeps each component in a VAR, read and written
  through a compare and select beside each use.

An index past the array, or an element no store wrote, is undefined in
GLSL and differs from the trees' result. Both fit the same 64
temporaries; if neither does, the first reason stands.

#### Arrays in scratch memory

An F32 array with a non-constant index that the source writes inside a
loop is also built in the instance's scratch area (`arrays_to_local`,
the vertex stage's pass), after the program above. The pass also moves
an F32 matrix temporary, as an array of its columns, but only in a
program with such an array. When the loop writes an array of integers or
Booleans or one in a struct, a second scratch program has those there
too, and replaces the first by the same rule. Layout:

- the index is clamped to the array;
- one scratch access per component at a dword address;
- the arrays lie one after another in a stride of four bytes a dword,
  1020 at most.

The scratch program replaces the first program when that program is
refused, or when it compiles and a round of its loops costs less
([loop budget](index.md#loop-budget)). Example: two nested loops over a
vec4[11] hold 583 instructions with the trees and 92 in scratch, so a job
holds more than six times as many of their rounds.

These keep the first program, its words and its reason:

- a tie;
- a stride past the limit;
- a condition computed from a loaded value (NIR counts it per-pixel, so
  a branch is refused unless it flattens).

The adapter makes one `LOCAL_INDEX` of a scalar address for the accesses
after it in the same block with that address. A constant address is
dword 0 of the block's index, its place in the offset. The mask is the
next power of two over the arrays' dwords less one. Per component there
is a `LOCAL_LOAD` or `LOCAL_STORE` at `stride << 16 | 4 (address + c)`.

#### Indexed uniform reads

An indexed read of the uniform space is a `load_uniform` at a dword
offset that is no constant once the unrolled loops have folded and the
phis whose sources are all one value are gone. The
screen's `indirect_const_addr` brings it here instead of st's if-else
trees. It is one `FETCH` of the draw's copy of the constant buffer
([Constants](#constants)), in a quad program too, where it also runs in the
[invalid pixels](#invalid-instances) (exact results are recorded for GMA 500
only).

A read of one of two scalars is a compare and a select between their SA
registers, fewer instructions than the fetch.

From three elements on the fetch is the faster one, though it waits for memory and its
instructions are as many as those of selects among six scalars. Its time is the same at every
size. Selects take 1.1 times as long as it among 3 elements, 2.4 times among 8 and 4.2 times among
16, on GMA 500 and GMA 600 alike. The draw copies the buffer for it.

Integers and Booleans are fetched as floats are, since the copy holds their values as floats. But a
read of up to eight of them at an index that uniforms alone give is selects: the
[work done at the draw](#work-on-uniforms) then leaves one constant of it.

Selects are among direct reads of the elements (the vertex stage's pass, `nir_uniform_selects.h`:
at most 192 elements, the last the default, every element an SA register). A read takes them too
where it cannot be a fetch:

- a branch condition;
- an array that the program also fetches as another type, as the members of a struct:
  the copy holds one value of a dword (`indexed uniform of two types`);
- an integer array of structs whose fetch leaves too few constant registers: the floats among its
  integers have to stay in them. That is so where the program does not compile otherwise, and where
  a draw wants [more room](../mesa/draw-state.md#more-room-for-constants) than it leaves
  ([fs-uniforms-selects-room.frag](../../../tests/compiler/fs-uniforms-selects-room.frag)).

In a per-pixel loop, and in a branch condition, it is a fetch only in a form of its own, as it then
runs in the invalid pixels.

This stage has no uniform variables, so an integer array in a struct selects among
the struct's floats too, where its stride reaches them. That costs instructions and
registers, not values: a dword has an SA register for each kind it is read as.

When signed offset arithmetic can wrap, the selector considers all reachable
in-range offsets if the layout and element limit permit it. An integer read
without that layout keeps the array stride.

When even the stride passes the limit, the read stays an indexed load and is
refused by name: the elements from the constant offset alone would miss those a
negative base reaches.

A read in a loop, in a condition or of two types is refused first, named (`indexed uniform in a
per-pixel loop`, `... in a branch condition`), and the program is adapted again, first with the
integer and Boolean reads of up to eight elements as selects at any index, then with all of these,
then with every indexed uniform.
If the adapter refuses that retry too (more elements than the pass takes, another construct), more
forms are tried:

- a read in a branch condition: a fetch that also runs in the invalid pixels
  ([invalid instances](#invalid-instances));
- a read in a per-pixel loop, or in its exit: the loop [unrolled](#unrolling-a-per-pixel-loop), or a
  fetch in the loop (`PIXEL_FETCH`), whichever [costs less](#unrolling-a-per-pixel-loop). In
  per-pixel flow every word runs in the invalid pixels, and a fetch's address stays inside the copy
  whatever its index
  ([fs-uniform-index-pixel-exit.frag](../../../tests/compiler/fs-uniform-index-pixel-exit.frag)).

A read in a branch condition that is refused there too has a last form, with Mesa's global code
motion. What several arms compute is then computed once, in front of them, so a loop whose every
return repeats the same arithmetic can get short enough to unroll, and its indexes become constants
([fs-uniform-index-stops.frag](../../../tests/compiler/fs-uniform-index-stops.frag)). Other programs
do without it: it can make a loop longer, as it copies the values a loop ends with.

If the last form is refused too, the first reason stands.

Selects hold the whole array in registers. When the adapter takes them and the backend refuses the
program (temporaries, code size), or a later step does, it is adapted again without them, and the
fetches (for a read in a per-pixel loop, in the loop or unrolled) are taken when that form compiles
(`fetch_choice`). If that form does not compile either, the selects' reason stands. In a program
with per-pixel loops the fetches also replace selects that compile, where their price is lower
([fs-uniform-index-pixel-loop.frag](../../../tests/compiler/fs-uniform-index-pixel-loop.frag)).

The other way round, a fetched integer range keeps the floats inside it, the other members of a
struct, in registers, as the copy holds the range as integers. A program that does not compile
so takes the integers' selects when it compiles with them (`roomier`), and the floats can
leave the registers.

A program that does not fit its registers can still compile by a search for values to spill, a few
compiles more ([temporaries by spill](#temporaries-by-spill)). So the forms are
tried in this order: the selects in registers, the fetches in registers, the selects with that
search, the fetches with it.

An index past the table is undefined in GLSL: a fetch reads the
variable's first or last dwords, the selects the last element.

#### Arrays of samplers

A texture read, or a size query, of an array of samplers at an index that is no constant once the
unrolled loops have folded is one read of each element and selects by the index
(`sampler_selects`). Every pixel makes every read, also in a loop, so the index may differ by pixel,
and an implicit level of detail comes of each element's own size. The state tracker holds the index
under the array's length, so one past it reads the last element.

An index without a known bound, or with one past the 16 units, stays refused by name (`texture
source`, `dynamic texture size query`).

How to check: [fs-sampler-array.frag](../../../tests/compiler/fs-sampler-array.frag),
[fs-sampler-array-loop.frag](../../../tests/compiler/fs-sampler-array-loop.frag),
[fs-sampler-array-rect.frag](../../../tests/compiler/fs-sampler-array-rect.frag),
[fs-sampler-array-shadow.frag](../../../tests/compiler/fs-sampler-array-shadow.frag),
[fs-sampler-array-struct.frag](../../../tests/compiler/fs-sampler-array-struct.frag).

#### Integer arithmetic

Integer and Boolean arithmetic is lowered to float for the GLSL 1.20
range; this is not general integer arithmetic.

A `floor` is one FRC, whose first source is -0 in place of x: -0 - floor(x), read negated. A `ceil`
is the same instruction at -x, and a `trunc`, or the cut of an integer, takes the floor of |x|. The
result is a whole number, which an F32 holds exactly.

Mesa would take a floor apart into x - fract(x), two instructions, and its algebra then regroups the
parts with a sum around them: floor(x) + 1 becomes (x + 1) - fract(x). Where x + 1 passes a power of
two, x loses its last bit there, and the result may be no whole number. An index formed so reads the
wrong element of an array or the wrong sampler, and an `==` is false. So the state tracker's options
leave a floor, a ceil and a trunc whole, which no pass can regroup.

A texture, a compare and a vector take no negation for free. Where one of them reads a floor, one
MOV after the FRC serves all its reads (`read_plain`, `fs_nir.c`).

How to check: [fs-integer-whole.frag](../../../tests/compiler/fs-integer-whole.frag),
[fs-floor-below-zero.frag](../../../tests/compiler/fs-floor-below-zero.frag),
[fs-floor-compared.frag](../../../tests/compiler/fs-floor-compared.frag) and the random integers of
the [fs-pins gate](../../development/tests.md#fs-pins-gate).

### Emission

This section describes dead values, register allocation, the loop count, comparison
forms, texture waits and derivatives in emitted code.

#### Dead values

A value that nothing reads, or that only such values read, becomes a constant before anything is
decided about the program (`analyse` in `fs_emit.c`), texture reads and gradients included. It costs
no instruction, temporary or SA word, its varying no iteration, and it keeps no program from
`.skipinv`. Mesa removes dead code from the NIR, but the driver also changes the IR behind it: a
coordinate that moves to the vertex stage leaves its product here, [key `alpha_dead`](#dead-alpha)
the alpha's values, and a [product with a uniform of 0](#products-with-uniforms-of-0-and-1) its other
factor, which may be a texture read.

How to check: `unread_chains` in `test_sgx535_fs.c`.

#### Registers and loops

Last-use TEMP allocation, PA inputs and SA constants. A value used
inside a loop lives through the loop's end.

Every round of every loop, uniform or per-pixel, adds one to a single
count zeroed at the program's start, and any loop leaves at the draw's
loop cap ([loop budget](index.md#loop-budget)). So nested loops share
the bound instead of multiplying it.

#### Comparisons

A compare is the difference d = a - b of its operands and a test of d against zero, made by the
conditional move `movc` (`dst = src0 meets the test ? src1 : src2`) or by TEST, which sets a
predicate for a branch, a sole discard or [predicated moves](#conditions). inf - inf is NaN, which
tests unequal. So `==` and `!=` of two float operands that are not finite constants test max(|d|, 0)
instead (MAX returns the non-NaN operand):

- inf equals inf, and a NaN operand compares equal to any other value, as in the
  vertex stage.
- The compare costs one more instruction, the MAX, and by TEST two, the difference and the MAX.

A value compared with itself is a program's own test for a NaN, and answers as IEEE 754 says in both
stages: `x != x` holds for a NaN alone. The adapter makes `|x| >= 0` of `x == x`, false for a NaN
alone, and `max(|x|, -1) < 0` of `x != x`: MAX gives -1 for a NaN and a number not below 0 for all
else, an infinity too. Neither costs more than the difference and the MAX. How to check:
`check_own_nan` in `test_fs_nir.cpp`, both stages.

TEST takes any two operands. A difference made for `movc` or MAX costs a copy of the first one where
neither is a temporary or PA (two uniforms).

These keep the plain difference:

- A finite constant operand: its NaN is a NaN operand and compares
  unequal.
- The compares of integers and Booleans, and of a float with a converted
  integer or Boolean, which the adapter marks (`mark_finite_compares`).
  A compare a later NIR pass builds anew is unmarked and takes the float
  form.
- `>=`: `inf >= inf` is false.

`movc` tests `< 0`, `>= 0`, `== 0` or `!= 0`. Of these a NaN meets `!= 0` alone, so `<`, `>=` and a
finite constant's `==` are false for it, as IEEE 754 asks; GLSL leaves the result of 0.0 / 0.0
undefined. A denormal counts as zero, and an infinity by its sign. TEST decides alike
([HW-SHADER-018](../../re/register.md#hw-shader-018--movc-tests), measured on GMA 500 and GMA 600:
all four tests on normals, denormals, infinities, NaNs and zeros of either sign; `== 0` and `!= 0`
also without `skipinv`, on a PA operand, with arms in constant registers and in a loop).

#### Conditions

What reads a compare decides what is made of it (`plan_conditions`):

| Readers | Made at the compare | Made at the reader |
| --- | --- | --- |
| Any that takes its value | The difference, then `movc` to 1.0 or 0.0 | Selects, discards and branches test the value `!= 0` |
| Selects and discards, perhaps branches | The difference | One `movc` each by the compare's own test, a TEST for a branch |
| Branches and predicated moves alone | Nothing | TEST of the operands, then the branch or the moves |
| Several of them, of an `==` or `!=` that needs the MAX | The difference | TEST of it, then the branch or the moves |

A discard outside branches and loops that is the program's only one, by a compare that nothing else
reads, is the compare's own TEST. Where the other operand is 0.0, a temporary or PA operand is
itself the difference and costs nothing. For `<` and `>=` its sign has to fit: `0.0 < x` and a
negated operand take a copy. The difference, the operand in its place or the operands of a TEST live
up to the last reader.

`movc` takes no operand modifiers, and its tested operand has to be a temporary or PA:

- A condition in a constant register (a Boolean uniform, a compare that the draw
  [computes](#work-on-uniforms)) is copied to a temporary once for all of them: at the first one, or
  behind the condition's definition where a branch or a loop holds that reader, which need not run.
- A negated or absolute arm costs a copy, the first one to the result's own register where that is
  new.

A select whose one arm is a temporary that nothing reads later puts its result there.

So a row of selects by one condition can be shorter by a TEST and predicated moves: an arm that dies
stays where it is and the other one, with its modifier, is moved over it, as in `on ? s : -v`. The
backend counts both forms of each row (`plan_row`) and takes the moves where they are no longer, as
they need no temporary for a copy. A row ends at a branch, an effect or a texture read, and
predicate p0 holds one condition through it. A program with [per-pixel
flow](#uniform-and-per-pixel-control-flow) has no such rows.

A program that finds too few temporaries with `movc` is compiled again with every select and discard
by predicated moves, the form that needs the fewest (`compile_once`): with [coordinates in
pairs](#texture-reads-and-derivatives) and then without. A read needs its temporaries side by side,
and either form may be the one that has them free.

The adapter turns AND and OR of a compare that nothing else reads into a select by it
(`logic_to_select`): `a < b && c` is `a < b ? c : false`, which spares the compare its 1.0 and 0.0.
Of two such compares it takes the one that is not made of uniforms and constants alone, whose number
the draw supplies.

How to check: `conditions` (every pair of the special values above, each compare, kind of operand
and set of readers), `condition_words` (the instructions each form costs), `condition_in_flow`,
`condition_held`, `condition_lifetime`, `select_in_place`, `selects_short_of_temporaries` and
`last_form_of_temporaries` in `test_sgx535_fs.c`, `check_logic_of_uniforms` in `test_fs_nir.cpp`,
[fs-selects-one-compare.frag](../../../tests/compiler/fs-selects-one-compare.frag) and
[fs-condition-logic.frag](../../../tests/compiler/fs-condition-logic.frag).

#### Texture reads and derivatives

Texture reads issue `smp` and `wdf` before first use. A read without a
lane is a [dead value](#dead-values) and must not be issued: its result
register would be free at once and nothing would wait for the texel,
which could land in the register's next value.

A direct read is the pixel PDS's own: a 2D read at the implicit LOD whose
coordinates are the first two components of a smooth varying, in a form that needs
no USE instructions. Each takes one of the PDS program's twelve iterations
and two of its 24 outputs
([pixel PDS words](../../hardware/3d.md#pixel-pds-and-isp-words)); a varying that
the USE reads and the position take one iteration each. In a program with more
to issue the USE makes some of these reads (`assign_reads` in `fs_emit.c`) until the rest fits,
so no draw is refused for its iterations. First go reads of a varying that the USE reads
already, then those of the varying with the most reads. Reads of an sRGB unit go last:
the USE would have to decode them, or has no form for them and the draw would be skipped.

A program reads up to sixteen textures (`POULSBACK_FRAME_FRAGMENT_TEXTURES`). A unit that the USE
reads takes its three state words in SA, so sixteen of them hold 48 of the 128 words. GL reports
eight (`GL_MAX_TEXTURE_IMAGE_UNITS`), and a program with more links all the same
([linked-samplers.patch](../../development/building.md#mesa)). The number is what a sprite batch
sizes its shader by: a chain of `if`s that picks one of N textures by a varying reads all N and
keeps one. It has 95 instructions for 8 textures, 145 for 12, 206 for 14, 244 for 15 and 282 for 16.
The last three also keep values in local memory: above ten or so textures the USE makes most reads
itself, and their results are live together. A program that brings its own chain of more than eight
still pays that. How to check: `every_unit` in `test_polygon_stipple.c`, `samplers` in
`test_program_reload.c`,
[fs-sixteen-textures.frag](../../../tests/compiler/fs-sixteen-textures.frag).

The other reads take their coordinates from neighbouring registers. Where the shader computes the two
of a 2D read that needs no wrap or container arithmetic, `pair_coordinates` makes the values side by
side at once: the first of them keeps a temporary for the other (`value_temp`), and the read copies
nothing. A value has one neighbour, its first read's, and the two may lie at most 24 IR instructions
apart, since the kept temporary is unused between them. A program that runs out of temporaries is
compiled again without such pairs before anything else is given up. Any other read copies its
coordinates into temporaries of its own; REPEAT and MIRRORED in USE make theirs from the value itself.

How to check: `coordinates_in_place` in `test_sgx535_fs.c`,
[fs-tex-dependent.frag](../../../tests/compiler/fs-tex-dependent.frag).

A visibility test's ZABS needs an iteration too. A program that discards keeps one free. For an
alpha test or the stencil workaround on a program that fills all twelve, the driver takes a second
body that keeps one free (key `zabs`), and other draws keep the first. How to check:
`iteration_limit` in `test_sgx535_fs.c` and in `test_stencil_scissor.c`, `pixel_pds_outputs` in
`test_blitter_fs.c`.

Derivative, implicit-LOD and biased-read programs avoid `.skipinv` up to the last such read
([invalid instances](#invalid-instances)).
FDSX and FDSY use the hardware's native axes with
SYNCSTART clear. They are coarse (one value per quad: FDSX top right -
top left, FDSY bottom left - top left), which GLSL's `dFdx`/`dFdy` allow
and the host models follow.

The result describes USE words, iterations, constants and the
colour/depth/kill operands.

#### Isolated varying loop

A program with [per-pixel flow](#uniform-and-per-pixel-control-flow) computes in the invalid lanes
too and uses relative branches with SYNCEND clear. `per_instance` goes through the linked variant and
the frame writer to bit 26 of the pixel task's DOUTU1 (SGX545: bit 1 of its second word), beside bit 24 when the epilogue has a second
phase ([the two together](../../re/findings/vertex-fetch-and-output.md#per-instance-mode-with-a-second-phase)).
Nothing makes the pixels of a quad meet again, so a program with a derivative takes no such loop.

### Constants

This section describes how uniforms, literals and other constants reach
the program: as SA registers or through a copy of the constant buffer in
the frame stream.

#### Constant kinds

Uniforms, literals, texture words/sizes, orientation/facing and epilogue
data carry distinct kinds.

- A uniform, literal or texture size that nothing reads takes no SA word.
- Integer uniforms convert to F32 at upload.
- Any nonzero Boolean uniform becomes F32 1.0, zero becomes 0.0.
- Uniform addresses are dwords (`packed_uniforms`).
- A result of the draw's own arithmetic ([work on uniforms](#work-on-uniforms)) is a word as a
  uniform is; the uniforms only it reads take none.
- Constants 0.0, 1.0 and 0.25 use c48, c52 and c15, with a negate modifier for a negative one.
- `gl_FragCoord` is the window's: y is `height - y` (`FRAG_Y`, `FRAG_YSIGN`) and x is `x + FRAG_X`,
  the target's column 0 in the window, on a wide window stage away from column 0 only (the key's
  `frag_origin`, [wide window stage](../mesa/frames.md#wide-window-stage)): one FMAD there; every
  other target reads x from the position register with no code.

#### Constant memory

Constant memory is the vertex backend's indexed read: the program's
array words in a padded copy in the frame stream, sa0 the copy's base, a
mask word in SA, and `pcku16f32`, `and`, `imae`, `ldad.fetch4` and
`wdf`. The front end clamps the index to the array; the mask bounds the
address. Its words hold integers and Booleans as floats, and the forms carry
`.skipinv` except where the program runs its [invalid
pixels](#invalid-instances).

The copy holds the array words, then the constant buffer. Indexed
uniform reads and the uniform dwords past SA
([vertex programs](vertex.md#vertex-programs)) use the same forms, the
latter at a dword index (after the array words) that `limm` places in a
temporary. That index is a compile-time constant below the buffer size
the draw checks.

#### Indexed uniform FETCH

A fragment indexed uniform read is a `FETCH` at a register index:

1. The offset is clamped by `min` to the variable's last load.
2. It is clamped by `max` 0 (always, as no negative F32 is left to the
   index conversion).
3. It is moved behind its first dword and the array words by `add`, as
   the arrays' reads are.

The clamp is on the dword offset. An index out of range reads the
variable's first or last dwords: the nearest element of an array of vec4
but not of a matrix's column or a struct's member (GLSL leaves it
undefined). A range shorter than the load is refused (`indexed uniform
range`). The buffer needed ends at the variable's last dword, up to the
8,192 the adapter takes.

#### Constant offsets outside a uniform

A uniform read at a constant offset before or behind its variable is 0, lane by
lane (`outside_uniform`). GLSL leaves the value undefined, but the program is
legal where no pixel uses it: in the last round of a loop over all of `s` that
reads `s[i + 1]` behind an exit every pixel takes before. Such a dword is no
constant of the draw, so the buffer need not hold it, and the uniform that lies
there is not read. The read keeps the lanes inside alone: before the first uniform there
is no dword at all
([fs-uniform-struct-below.frag](../../../tests/compiler/fs-uniform-struct-below.frag)).

This is told by the variable's size, before the offset joins its first dword.
A large nest of loops can fold an offset only after integers have become floats, as each
optimization run ends after 64 rounds. So both steps run once before that change and once after the
last constant folding, where the offset is read as a float
([fs-uniform-array-late-offset.frag](../../../tests/compiler/fs-uniform-array-late-offset.frag),
[fs-uniform-array-late-below.frag](../../../tests/compiler/fs-uniform-array-late-below.frag)).

Any other uniform dword that a draw's buffer does not hold, of an array too,
skips the draw (`a constant a draw cannot supply`), as does one of a read whose
variable has no known size.

#### Bodies with too many uniforms

A fragment body with no room for its constants and three words more, which
most epilogues take, when its uniform dwords alone take half of SA, is adapted again in
two steps:

1. With every uniform dword that may move read from the copy (the floats, and in a second try the
   integers and Booleans too), to count the other SA words (sa0, the mask, literals, textures).
2. Then with the dwords a branch condition is computed from, and after
   them the dwords read most (ties: the lower dword), kept as SA
   registers in the room that leaves beside those three words;
   with no such room, none (every dword fetched).

The first step is a count only: its program is never the body. When
the backend refuses the count under the body's own key, the second step
keeps no dword (a draw's key may still compile it, and the backend then
gives the count's own reason).

A body whose constants fit, but not beside the epilogue's words, stays as
it is when the second step's program does not compile.

A draw's epilogue can want more words: four where a stencil update tells two
faces apart, and one for a constant blend colour. So can its textures. Such a
draw has the program made again with a number of words reserved
([more room for constants](../mesa/draw-state.md#more-room-for-constants),
`sgx535_fs_from_nir_reserved`): the room of the second step is smaller by
them, and so is the half of SA that the uniforms must take. The body's key
(`reserved`) then asks the same of the literals.

The vertex stage ranks its dwords by the same plan (`sgx535_spill.h`,
[vertex uniforms](vertex.md#uniforms-that-do-not-fit-sa)).

Each other dword is one lane of a `FETCH` with a constant index (no SA
word: a `limm` into its first temporary) of its vec4. The block's next
read of the same vec4, right after it, shares the `FETCH`. A component nothing reads starts no
`FETCH` and takes no SA register, though a `FETCH` always loads the whole vec4 into four
temporaries.

The copy holds the value of a dword that is read there as an integer or a Boolean as a float, as
its SA word would (`cb_int`, `cb_bool`, converted at the draw by `sgx535_fs_nir_integers`). A
dword read as two types stays an SA register for each.

Integers and Booleans leave the registers only when the floats alone do not make room, also after
[literals](#bodies-with-too-many-literals) have moved: selects read each element of an array once
and compare with a literal each. A literal that moves costs an instruction at each read, a dword a
fetch. Where these fetches make the program longer than there is room for, the form with only the
floats moved stays: it is short of constants, and a draw's values may still make it fit.

#### Bodies with too many literals

When the constants of a body do not fit SA, its literals make room (`literal_round`): as many of
them as words are missing, counted with the three of an epilogue and those that its key reserves. A
body that fits by itself keeps its literals until a draw finds no room for its epilogue. A literal
that goes is made in a temporary, by one `limm` ahead of each instruction that reads it, and the
body is compiled again. Each read costs an instruction, so those with the fewest reads go first, and
those read in a loop last. A blur of 64 reads with a literal weight and offset each takes 768
instructions this way.

Only the program's own literals go, not the numbers that a texture read in USE needs. When there
are fewer of them than missing words the refusal stands ("constants"). A body that also has too
few temporaries [spills](#temporaries-by-spill) in the same way, one compile after the other. A
body with too many uniforms is counted as above, with the literals that remain in SA.

#### Invalid instances

A program keeps `.skipinv` on its words unless it needs the quad's invalid
pixels: then no word carries it (derivatives, an implicit-LOD or biased read
that is not direct, any read that chooses its texture words in USE, per-pixel flow).

The texture unit reads in the invalid pixels as well: an SMP never carries `.skipinv`. Its
coordinates and LOD may be stale there, since nothing takes the result. Its three state words may
not, because they hold the texture's address. In SA they are the same for every pixel. The
read of a chain in rows, a depth chain or a padded volume's chain (`words_in_temporaries`) copies
the chosen level's words to temporaries, so at an explicit LOD too the program computes them in
every pixel. How to check: `sample_state_valid` in
`test_sgx535_fs.c`, which every program of that test passes through.

In a program without control flow, the words after the last derivative or such read feed
none, so they carry `.skipinv` again, as the epilogue does. With control flow the whole program
stays without it: a loop can carry a later value back to the read, and a branch takes its
condition in every pixel.

That holds for the fetch and its address arithmetic too: an instruction whose
result reaches a gradient has to run in the invalid pixels, and the fetch's
address is the index under the memory mask, valid in every pixel.

On GMA 500, memory fetches without `.skipinv` in a quad program return exact
values in every form tested (a constant index, a per-pixel index, and a fetch
whose value reaches a derivative).

Local loads and stores run there as well, with the base they are taken from
([local memory](#local-memory)).

A fetch with `.skipinv` would leave the invalid pixels' lanes stale, and a
task-uniform branch may take their value. A board test of one such case, a branch decided by
an element of a constant table that a fetch with `.skipinv` read, showed no wrong pixel on GMA 500
and GMA 600.

So a branch condition that reads a fetched dword (a condition's dword that
does not fit the registers, also where the other SA words leave none, an
indexed uniform the selects cannot hold, or an element of a read-only array)
marks its fetches (`FETCH` imm 1), and the backend then runs the whole
program without `.skipinv` (`fetch_condition`). A quad program's fetches run
there too, up to its last derivative or sample.

These forms are taken only where the program was refused before or its body leaves the epilogue's
words no room in SA. For an array of uniforms the adapter first tries the selects over it, then,
where those are refused or do not compile, fetches in the invalid pixels (`FETCH_INVALID`). A program
that still does not fit is refused.

A constant-colour blend reads its colour as a SOP2 source, which reaches
SA 0-63 only: past a body of 64 or more words the colour's word is moved
into a temporary first.

#### Per-draw buffer copy

A body that fetches buffer dwords gets its copy in the frame's stream at
each draw: the array words, then the buffer's dwords up to the highest
it fetches. The buffer may change between draws, so such a body never
reuses the per-frame copy that a body with array words only shares. A
draw whose bound buffer ends before them is refused as `constants`.

#### Uniform range limits

- The adapter takes the uniform dwords below 8,192
  (`SGX535_FS_UNIFORM_DWORDS`), and as many words in a draw's copy, the
  array words among them: at most 32,784 bytes. A read past either is
  refused, named (`uniform words`).
- The screen reports half of that for the fragment stage: 4,096
  components (16 KiB, 1,024 vec4) of constant buffer 0, and the GLSL
  link refuses a program past them. The state that Mesa adds stands behind
  them: `gl_FragCoord` beside 1,024 vec4 reads the dwords from 4,096.
- A context binds up to 64 KiB in either stage, as Mesa binds a
  program's whole parameter list, its state variables too.
- Mesa keeps read-only arrays out of the uniform space
  (`prefer_imm_arrays_as_constbuf` off), for both stages.

### Local memory

The three IR operations `LOCAL_INDEX`, `LOCAL_LOAD` and `LOCAL_STORE`
(`sgx535_fs.h`) are the [vertex stage's](vertex.md#vertex-ir-local-memory) without `LOCAL_AREA`.

- The stride is in every access (`stride << 16 | byte offset`, equal in
  all of them, a multiple of four, at most
  `SGX535_USE_LOCAL_MAX_STRIDE`, 1020).
- The area's SA word is a `LOCAL` constant the draw fills with the
  area's address (never sa0, one at most).

The base is that word plus 64 strides for each USE pipe before the program's own,
three instructions. g17 is the USE pipe-number register in every task type; SGX535
has two USE pipes per ISP, striped in X, and SGX545 four.

Inferred, not observed: a pixel task's instance number is 0 to 63 within its
pipe and unique among the program's live instances, so the per-pipe base gives
each live pixel instance its own slot, as for vertex tasks.

The base is made once, ahead of the program's code, and only when a
store or a load something reads accesses the area; a load nothing reads
emits nothing.

The offset register is the masked index times four plus the access's literal. Where the index is a
constant dword 0 (a constant address, every spilled value) it is the literal alone, by one `limm`:
the access takes two instructions and no SA word, and the index has no code.

A program that runs its invalid pixels ([invalid instances](#invalid-instances)) runs the base, the
offsets and the accesses in them too, all without `.skipinv`: a value read back may reach a gradient
or a texture coordinate, which take the invalid pixels' values. One word of the base with
`.skipinv` is enough to go wrong, since the invalid pixels then store and load at an address from a
stale register. The unit tests check that no word ahead of the last derivative or sample carries the
bit (`local_quads`).

On GMA 500 and GMA 600 the accesses without `.skipinv` returned the right values in every form
tested: a gradient of kept values, an implicit-LOD read at kept coordinates, and an array written
by a loop and read at a per-pixel index with its gradient, beside such a read and as the scale of
one. Those forms made each offset from the index. The offset by one `limm`, straight ahead of the
load or the store, returned the right values too, with and without `.skipinv`: spilled values, a
gradient of them, an implicit-LOD read at them, and arrays at constant places.

Per-pixel flow takes no local access (its flow check refuses it).

#### Temporaries by spill

A body with per-pixel flow keeps its refusal for its temporaries: it takes no [local
access](#local-memory). Any other body refused for them is compiled again with values kept in the
instance's local area (`compile_spilling`, under the key it is compiled with, the adapter's or a
draw's). A value that moves gets a store after its definition and a load before each instruction
that reads it, one dword past the program's own local words (the stride grows by four; every access
takes the new one). A store and a load take two instructions each; the fences below come on top, so
a value read once costs seven, and each further read three.

A compile round moves one value at the instruction where the temporaries ran out, then one wherever
more values are live than the refused compile has held at once, at instructions like that one only
(`spill_round`): a texture read filtered in USE needs many temporaries of its own, and what does not
fit beside it does fit elsewhere. At such a read as many go at once as leave it what it takes in a
program of its own, which one short compile tells (`read_temporaries`). It wants registers side by
side, so more may have to go: one in each of the next two rounds at the same read, then two, three
and so on. This repeats until the body compiles, refuses for another reason, or the stride reaches
its limit; then the first refusal stands. Two or three rounds are enough for most programs, and for
200 values live at once. In random programs with a read filtered in USE it took up to 17, both
choices of the values together.

Of the values defined before an instruction and read after it goes the one with the most
instructions up to its next read (`spill_one`). The body is compiled twice, once with that number
divided by the square of the value's reads, each of which is a load, and the shorter program is
kept; a body refused the first time is not tried again. Division makes programs whose values are
read two to five times up to a fifth shorter; without it, a value read often but late frees its
register for longer.

A colour that has a byte form is compiled in that form first. If the registers run out there, the
F32 body is compiled from the start, with none of them held, so the spill sees where that body
itself runs out.

Only computed one-dword values spill, single lanes of a texture read or a fetch among them. The
whole result of a read or a fetch, a local index, a uniform, a constant, an input and a system value
do not.

Whether an implicit-LOD read at a smooth varying's x and y is direct (any other coordinates never
are) depends on the draw's sampler form: the
adapter's key has none, so there the read is direct, while a form the texture
unit cannot read directly (`sgx535_fs_direct`: a wrap, an apron map or a filter
in USE, more than one plane, a decoded or stride chain) makes the same program a
quad program. Both spill, the second usually more: its filter and wrap hold temporaries of their
own.

The fences are the vertex stage's:

- A load waits for a sample in flight (one DRC0 serves both), and after a store for `idf` and `wdf`
  too.
- Every branch target (a loop's back edge, an IF's end) of a program with a store counts as having
  stores pending, so the first load after it is fenced.
- Stores still pending are fenced before the end of the code.
- Consecutive loads share one `wdf`, at most four, and the group is
  waited for before the first statement that is not a load.

None of these fences was observed on a device. The group of four is this
encoder's choice, below the limit of seven that was not measured
([HW-SHADER-H002](../../re/register.md#hw-shader-h002)).

### Epilogues

The epilogue is the output stage linked after the fragment body. Packed
B8G8R8A8 colour, blending, colour masks, logic ops, alpha/discard and
depth feedback are linked to the fragment body. Visibility and colour
can run in two phases; the pixel PDS names phase 2 through EXE1, or on SGX545 the
program's first instruction ([Phases](index.md#phases)).

#### Punch-through layout

Punch-through iterates ZABS (three dwords) last, at the PA that follows
the program's other issues (odd after a one-dword direct texture read),
after a POSITION issue when the program iterates nothing else. Its
`pcoeff` names the PA before and the PA after the first coefficient.

Every issue takes the PA right after the one before it, varyings and
position included. An even start leaves a gap the hardware does not: on GMA 500
a packed colour's texel landed at pa1 and was read from pa2.

The colour packs into PA0 in two steps; a B, A or depth source that is
read after the first step and lives in PA0 (the first varying) is copied
first.

#### Translucent alpha test

An alpha test that changes colour only needs no visibility feedback. A
draw of filled triangles sets the key's `alpha_translucent` when it has:

- no depth test (or ALWAYS without a depth write),
- no stencil test, and
- no occlusion query counter

(`poulsback_fragment_alpha_translucent`); GL writes no depth with the
test off.

A body without discard or depth output, unblended and without a logic op
(after COPY and ONE, ZERO fold away), then links as one pass type 1
phase:

1. the pack into PA0;
2. `atst8` without feedback writing its verdict to p1;
3. `!p1 mov pa0, o0`;
4. the ordinary colour write or colour mask from PA0.

A failing pixel stores back the target o0 holds in a translucent pass
(blending reads it there), so the bytes equal the punch-through form's.
There is no `pcoeff`, ZABS issue or second phase. A key without colour
omits the task (it has no effect).

Every other key ignores the bit and keeps pass type 4, 2 or 5: a depth
test or write, a stencil test or a query need the ISP verdict, and a
blend or logic op of the target with itself is not the target. Points,
lines and polygon-mode objects keep the punch-through form too: the
translucent one is not measured for them.

#### Depth output

A program that writes `gl_FragDepth` is a pass type 5 object whatever
its colour state: phase 1 ends in `depthf.end`, and phase 2 is the
ordinary colour epilogue, blending, logic op and mask included. The ISP
pass types have no other depth-output type.

- A discard predicates the `depthf` on its keep predicate p1.
- An alpha test runs as an `atst8` without feedback that writes its
  verdict to p1 first.
- A pixel whose `depthf` predicate is false is killed.
- This link has no `pcoeff` or ZABS issue.

On SGX545 a line or point with a discard or an alpha test takes this pass type too, as
only a triangle has the other one there. It feeds back the depth it has: z of the position,
iterated by the body or by the link.

Measured on GMA 500 for an opaque object, then a discarding or alpha-tested
depth writer over it in the same tile, with and without blend, and with a logic
op or colour mask: killed pixels keep the earlier object's colour and depth.

GL cuts a written depth to 0..1 before the depth test, and the ISP does not cut what `depthf` gives
it: a depth past 1 is compared as it is and stored as the farthest one, a negative one loses its
sign. So the body cuts the value (`cut_depth` in `src/compiler/fs_nir.c`): two instructions, or one
where Mesa knows that it is not negative. A value that Mesa's range analysis finds in 0..1 needs
none: a constant, the program's own clamp, a choice between such values. Nor does Mesa's own program
(`info.internal`), which copies a texel of a depth texture. `gl_FragCoord.z` is cut, because a
polygon offset can move it out of the range.

Under two-sided stencil the `depthf` takes the [option for two
faces](#stencil-operations-of-two-faces).

The draw's alpha reference and ISP feedback words are SA data, rather
than shader variants. The GPU draw integration links these variants
within the restrictions below.

#### Suppressed colour and occlusion queries

Suppressed colour writes do not remove discard, alpha-test or
depth-output work. Such variants retain the ordinary
visibility/second-phase program; their effective ISP UPASSCTL byte
enables are zero.

A task is omitted only when neither colour nor visibility has an effect
and no occlusion query counts it: ISPA NO_TAG_WRITE, which the omitted
task takes, is not counted.

While a query counter is active the draw sets the epilogue key's
`keep_tag` for such a key (`sgx535_fs_epilogue_no_color`: a zero colour
mask, logic NOOP, blend ZERO and ONE). The link then emits an opaque
pass type 0 object with its tag kept:

- the masked write of mask 0 and UPASSCTL 0;
- the pack into PA0;
- `sop2wm.end o0.bytemask0000, pa0, pa0, max`;
- o0 keeps the target.

The colour under the query survives the opaque object (measured for a flat quad
drawn earlier with one or more query layers over it).

The object is not a translucent (pass type 1) one: on GMA 500 such an object
moved 32 samples of a partially occluded query to the next query of the same
frame, with ISP_IPFMISC UPASSSTART 0 (UPASSCTL 0 or 0xf) and with 15. The
opaque object counted exactly
([occlusion queries](../mesa/draw-state.md#occlusion-queries)). Any
other key ignores the bit. Existing combined-feedback refusals remain in
force.

#### Stencil operations of two faces

The feedback words of a visibility test hold one stencil reference, value mask and write mask, and
the function and operations of both faces. The instruction that hands them to the ISP, `atst8` or
`depthf`, has a two-sided option (bit 5 of its second word). The link sets it for a program that
discards, tests alpha or writes depth under the key's `two_sided`: the faces' functions or
operations differ, their reference and masks do not. Without the option a passing pixel of either
face takes the operation of the first face in the words, the same under a discard, an alpha test and
a written depth. With it each face takes its own, by `atst8` and by `depthf`.

- The first face is GL's counter-clockwise one in a texture target and its clockwise one in a window,
  whichever of them is front (`sgx535_isp_main_face`).
- Points and lines have no face to choose by. The draw gives them the front face's state for both, so
  they never have the bit.
- The option changes this one bit: no instruction, constant or temporary more, and equal faces keep
  their words.
- A program without a visibility test ignores the bit, and the draw takes it out of such a program's
  key, so that it has one variant for equal and different faces.
- An `atst8` without feedback, which gives an alpha test's verdict to a predicate, never has it.

Measured for triangles in a texture target and in a window, without culling and with either face
culled. Hypothesis: the function and the operations of a pixel that fails go by the same face.

#### Stencil workaround (`stencil_pt`)

The key's `stencil_pt` selects the driver's workaround for a draw that
writes stencil under a viewport or scissor smaller than the target. The
draw becomes a punch-through object whose `atst8` has an always-pass
verdict and hands the ISP's stencil state back.

The link emits the alpha test's words without the test:

1. `pcoeff` first;
2. the colour packed into pa0;
3. `atst8.end` over the draw's feedback words;
4. phase 2 at an even instruction.

It uses pass type 4, or 2 for blending, a logic op and a key that writes
no colour, whose second phase is the masked write of mask 0 (o0 keeps
what the pass loaded). This `atst8` has the [two-sided option](#stencil-operations-of-two-faces) on
every draw, also of equal faces.

A body with a discard, an alpha test or a depth output ignores the bit and keeps its link;
`sgx535_fs_variant.stencil_pt` says whether it applied. The GPU draw
sets the bit for a stencil write under a cut draw mask
([fragment state](../mesa/draw-state.md#fragment-state-and-blits)).

With `stencil_pt`, the key's `two_face` is for faces that feed back
different references, value masks or write masks, which one set of words
cannot hold. The linked program chooses the front or back references and
masks before its stencil operation. It needs two more SA words and two
temporaries.

A link without room for the workaround is refused, never made without it. For a program that uses
all twelve iterations the draw takes the body that keeps one free.

`sgx535_fs_variant.two_face` says whether it applied; the bit means
nothing without an applied `stencil_pt`.

Not measured: whether a clipped two-sided draw updates only covered pixels and
applies each face's stencil state. Points and lines have the front face's state
alone and never set `two_face`.

#### Blend rounding

The epilogue key's zero-valued rounding policy retains the GL blend
path. `SGX535_FS_ROUND_TERMS` rounds each scaled UNORM8 product before
the equation.

- When both contributions are fractional, the existing SOPWM form stores
  the destination product in a temporary before overwriting packed PA0
  with the source product, preserving both original alphas.
- The final equation uses unit factors.
- Zero/unit contributions need no extra rounding; nonconstant factors
  consume no blend-colour SA.

Callers include the rounding policy in program identity.

### Colour in bytes

Colours of the shapes below can be computed directly on
UNORM8 bytes with `sop2` instructions instead of F32 arithmetic. This
section lists the shapes that qualify, their exactness and the packed
COL0 input.

#### Byte forms

A straight-line body whose four colour channels are each one of these
needs no F32:

- a UNORM8 source;
- the sum of two;
- a product of up to three sources times a scale of 1, 2, 4 or 8
  (GL_COMBINE's RGB_SCALE and ALPHA_SCALE, clamped after the scale;
  R, G and B alike);
- a [blend](#blends-of-sources) of two sources by a third.

One factor of an unscaled product may be a source's alpha in R, G and B: a mask's texel, or a colour
times its own alpha. A discard and the arithmetic of a texture coordinate stay F32
beside the colour's bytes ([byte sources](#byte-sources)).

`color_word` gives one `sop2` (or `mov`) that the epilogue completes
with its destination, `o0`, or `pa0` before a blend, mask or `atst8`
(`sgx535_fs_color_form`).

| Shape | Form | Exactness |
| --- | --- | --- |
| scale 2 | that `sop2` adding the product (or a lone source) to itself, rounded once | exact (`color_word_combine`, every byte pair) |
| a third source or a scale of 4 | a second `sop2` (`SGX535_FS_COLOR_CHAINED_WORD`): the first writes a temporary with the other factors, the second multiplies the third source in, scaled, or adds the temporary to itself | a half where both round is within one step of the F32 program |
| scale 8, where those two forms fail | adds `sop2`s between them that double the first's temporary into another | within two steps of the F32 program and of GL |

The table's bounds are for exact bytes: texels, and a flat packed COL0 of a byte array. A uniform,
an F32 colour or a smooth packed COL0 is rounded to a byte first, and the scale multiplies that, so
some of these stay F32 ([rounding](#rounding)).

For scale 8 (`color_doubles`: R plus R, R alone in a half not doubled
there; never before the second multiplies the third source in):

- one doubling for two sources (2 a b, then 4, then 8);
- two beside a third source the second adds or that is a half alone.

The first's rounding doubles twice: within two steps of the F32 program and of
GL. The forms of fewer `sop2`s are tried first.

#### Exchanged red and blue

Under key `swap_rb` the R and B outputs trade places before the program is analysed, so every colour
form has them exchanged at no instruction. An R8G8 target needs it: its store reads red from the
colour word's first byte, where B8G8R8A8 has blue
([R8 and R8G8 targets](../mesa/index.md#r8-and-r8g8-textures-and-targets)). A fogged colour then
takes the F32 fog.

#### Dead alpha

A colour that has no byte form only because of its alpha (a fourth
source, for example texel x lightmap x 8 plus a second texel with a uniform
alpha) compiles F32 and marks `alpha_dead_bytes`.

A draw whose epilogue never reads the alpha (`sgx535_fs_alpha_dead`: no
alpha test, logic op, stencil-erratum object or blend whose colour factors take
the source's alpha, and an RGB8 target or a colour mask without alpha) then
takes a second body under key `alpha_dead`. There the alpha is R's term, its
half never doubled.

A straight-line program marks `alpha_values` when only COLOR0's alpha reads
some of its arithmetic or texel lanes, or when its byte colour is two `sop2` or
fogged, where the alpha may cost one of its own. A draw of it that writes colour takes that body
too where the body and its colour (`sgx535_fs_color_instructions`) have fewer
instructions. For example, a texel x lightmap whose alpha is the current colour's takes one `sop2`
in place of two.

Under key `alpha_dead` the backend turns the alpha into 1.0 before it analyses the program
(`drop_alpha` in `fs_emit.c`), which leaves those values [dead](#dead-values).

An X8 target's X byte then holds that 1.0 or R's term, as it holds any value after a clear. No
reader takes it for an alpha: the epilogue blends with a destination alpha of one
(`substitute` in `fs_epilogue.c`), an X8 view returns 1.0, a readback of an RGB buffer gives one,
and X and the display take a depth-24 pixmap as XRGB. A dma-buf exported as X8 and
imported as ARGB would show it.

A texture read stays while another channel of it is read; a program with control flow or VARs keeps
its alpha. Only the alpha is dropped; a colour mask without R, G or B keeps those channels' code.

Where that body or its variant refuses, the draw keeps the F32 one. A colour
that is one source outside fog keeps its byte form under that key, its alpha 1.0
where only the alpha read its values.

The driver compiles that body once for each ordinary one and keeps the answer with it
(`body_dead` in `poulsback_fragment.c`): the shorter body, or that there is none. It takes none of
the program's four body slots, and goes with its ordinary body when another state takes the slot.
How to check: `poulsback-fragment-bodies` (the choice for every state, the searches and compiles of
a draw).

#### Blends of sources

`blend_term` in `fs_emit.c` multiplies a channel out into products of sources and matches the sum,
so the nesting does not matter: `x + w (y - x)`, `x (1 - w) + y w` and `y w + (x - x w)` are one
colour. It takes X and Y, each times 1, the weight W or 1 - W, with at least one of them weighted:
GL_DECAL, `mix()`, a texel over another (`y + x (1 - w)`), or `x (1 - w)` alone. W is a source's
channel, or its alpha in R, G and B.

| Weight | Form |
| --- | --- |
| X's or Y's own | one `sop2` |
| a third source's alpha, or a scalar uniform | two (`byte_weighted`): the first moves X's colour and W into one temporary, the second blends that with Y by the temporary's alpha. X and Y are either way round; the temporary has lost X's alpha, so the colour's alpha must be unread or need no more than W and Y |

Either rounds once, so the bytes are the F32 program's on every pair of X and Y
(`color_word_shapes`). A blend whose alpha is another sum of three sources stays F32 unless a draw
leaves the [alpha unread](#dead-alpha).

#### GL_ADD after MODULATE

A channel may also be the clamped sum of such a product of two (scale 1
or 2, a clamp around a scale-1 product looked through) and a third
source, GL_ADD after a MODULATE unit:

- the first `sop2` writes the product;
- the second adds the source (ONE and ONE).

The product's clamp adds nothing below the sum's, so it equals GL's
value on bytes, within one step of the F32 program.

For example, a texel x COL0 x 2 with a second texel added takes 2 instructions
in place of 35, and 3 PA in place of 6.
Under a key whose colour is F32 (unpacked) the body packs it into a temporary
before the two `sop2`s of a chain; a scale of 4 or 8 keeps the F32 program.

A product's factor that the view reads as 1 (an RGB texture's alpha,
B8G8R8X8) is no factor, so those programs keep the byte forms.

#### Byte sources

Sources are:

- a direct U8X4 read with no swizzle, compare or decode (its texel dword
  holds the channels' bytes), whose alpha may also stand in R, G and B;
- the same read made in USE (`dword_read` in `fs_emit.c`): a container, coordinates the shader
  computes, a bias or a LOD. The texel is the unit's dword in a temporary, which the epilogue keeps
  (`color_temps`). Not a texel that USE decodes, filters or weights with a border. A texel of one
  or two bytes (L8, A8, I8, L8A8) does not hold the four channels in their places and stays F32,
  read either way;
- a packed colour;
- an F32 varying of four values the key's `unorm` marks, which is packed first. Alone it is
  a source only under fog, whose blend needs its bytes (smooth shading: 6 instructions with LINEAR
  fog);
- a vec4 uniform the key's `unorm_uniform` names
  (`sgx535_fs_color_uniform`; Mesa's fixed-function colour without a
  colour array is one);
- one scalar uniform, where no vec4 fits (below).

For the vec4 uniform, the draw keys the body on the values of the
channels COLOR0 reads lying in [0, 1], and the key's `unorm_channels`
names those channels. So a byte source of any other channel compiles F32
(the other dwords of that vec4 are other uniforms: a GLSL float beside
bools, whose Mesa true ~0 is a NaN).

The draw uploads all four as one packed SA word
(`SGX535_FS_CONSTANT_UNIFORM_U8X4`; an unread channel's byte is never
read).

Where no vec4 fits, one scalar uniform every reading channel takes (a
compositor's global alpha: wlroots' `texture2D(tex, uv) * alpha`, and
`vec4(texel.rgb, 1.0) * alpha`) is a source too
(`SGX535_FS_UNIFORM_SCALAR` in `unorm_channels`). The draw checks its
one dword and uploads its byte four times
(`SGX535_FS_CONSTANT_UNIFORM_U8X1`). It is the same `sop2` as the
vec4's, pixel for pixel the F32 program's on every alpha and texel byte.

A discard or a read in USE needs F32 statements. `color_bytes` closes the set of those they read
(`close_need`) and emits it alone, in the program's order, before the colour's `sop2`s. It is a part
of what the F32 program emits, so a body that has no room for it has none for that one either
without a spill: the F32 body is then compiled from the start and may
[spill](#temporaries-by-spill). Control flow, and a discard under fog, keep the whole program F32.

The factors are the blend's: a product is `s2`/`s2a` against `zero`, a
source alone or a sum `zero.comp` (ONE). GL_REPLACE is
`mov.end o0, pa0`; GL_MODULATE one `sop2` (three instructions with an
F32 colour).

#### Rounding

One `sop2` rounds `c t / 255` once, which is exact for byte inputs and within
one step of the F32 program for an F32 colour. Measured on GMA 500 for every
`sop2` selector and op on random bytes.

These bounds hold for exact bytes. The byte of a uniform, an F32 colour or a smooth
[packed COL0](#packed-col0) is up to half a step off, and a scale multiplies that: red 0.1 is the
byte 26, and 26 x 8 is 208 where 0.8 is 204. For the packed COL0 half a step is taken, not measured:
V0 can round one step apart from `PCKU8F32`.
`rounding_bounded` counts what a colour can lose in half steps: the scale for each such factor, one
for such a source added, and the `sop2`s' own roundings. More than five, which could end further than
two steps off, compile F32:

| Colour, U a uniform, T a texel and C an F32 colour or a smooth packed COL0 | In bytes | F32 |
| --- | --- | --- |
| U alone | x 1, 2 and 4 | x 8 |
| T x U, also plus a second texel | x 1 and 2 | x 4 and 8 |
| U x U | x 1 and 2 | x 4 and 8 |
| T x a second texel x U | x 1 and 2 | (no form past 2) |
| T x U x C | x 1 | x 2 |

C stays F32 beside any scale of 4 or 8. A flat packed COL0 counts as exact, as a colour array of
bytes is; one of floats is rounded too, but no body the draw packs with it can pass two steps: as
its only issue it stands beside no texel. Texels alone, texel x lightmap x 8 also plus a
uniform, and blends keep their bytes. Every form left is within two steps of the exact value for
sources between two bytes, by the host tests `color_word_rounded` and, for a smooth packed COL0,
`packed_col0_rounding`, and not measured on a board.

The same bounds hold for a texel that USE reads, by the host tests
`color_word_container` and `color_word_statements` and not measured on a
board: the coordinates, the read and the texel are the F32 program's bit for bit. What the rounding
makes of a pixel is the same for a direct read and a container's. Beside
the F32 program, in steps of 255:

- one SOP2 of bytes: none;
- an F32 colour, a smooth packed COL0 or a uniform between two bytes: one, or two where a scale or
  a second such source adds to it;
- a form that rounds twice (three sources, a scale of 4 or 8): as the table
  above says, with exact bytes too;
- fog: one more, so three for a form that is two off without it;
- a SRC_ALPHA, ONE_MINUS_SRC_ALPHA blend: the alpha's steps on top of the
  colour's, so two for an F32 colour;
- an alpha test: the whole pixel, where the step crosses the reference;
- a logic op: up to 255, as it works on the bits.

The packed SA word uses Mesa's `float_to_ubyte`, as the blend colour
does. The F32 program's `PCKU8F32` (modelled as `lrint(c x 255)`)
differs from it by one step on 128 of the 1.07e9 floats in [0, 1],
those nearest `(k + .5) / 255`, which the double rounding packs one
lower. Every `k / 255` is exact, and one step is within GL's precision.

Gallium marks `unorm`:

- COL0 while `clamp_vertex_color` holds (GL 2.1 2.14.9 keeps a clamped
  colour at the framebuffer's precision);
- a varying of four components that the vertex program copies unchanged
  from an attribute of four normalized bytes, RGBA or BGRA
  (`poulsback_vertex_shader_passed`), where COLOR0 reads it through sums,
  products and clamps alone, each channel its own component or the alpha
  (`sgx535_fs_color_varyings`). GL gives such a varying no reduced
  precision, but its values lie in [0, 1], so the program's result keeps the
  bounds above: one step for an unscaled product with exact bytes, two at most for every
  product, sum and blend before the epilogue, and more where the epilogue
  blends, under fog, an alpha test or a logic op. The attribute's format is the
  bound vertex elements', so one program can hold both forms; the context works
  the mask out when a vertex program or vertex elements are bound. A varying that is a texture
  coordinate, is flat or carries another output in its fourth component stays
  F32.

The mark refuses no program: a colour without a byte form is compiled in F32
under the same key. Each form is a body of its own among the four a program
keeps, and the least recently drawn one gives way; each has its own
[form without the alpha](#dead-alpha), which takes none of the four.

#### Packed COL0

A packed colour (`sgx535_fs_varying.packed` 10 or 11) iterates V0/V1 as
one PA dword. F32 reads of it unpack its bytes in the texel's lane
order, which the read-backs of the packed forms below agree with. It
takes no TC slot: later varyings iterate from one TC lower
(`sgx535_fs_tc`).

The draw packs a smooth COL0 when all of these hold:

- the colour is clamped and the first varying;
- every other issue of the body is a texture read (the layouts measured on GMA 500:
  a smooth V0, texture reads and the alpha test's ZABS each right after the
  one before);
- the packed body's colour word combines it with another source (one
  `sop2`, or the chained form's two without doublings). A chain scaled by 4 or 8
  (`color_scale`) keeps the F32 colour: the scale would multiply V0's
  rounding. So does texel x uniform x COL0 x 2, which the [rounding](#rounding)
  bound refuses in either form. Not a `mov` of the colour alone, whose
  pixels would show the V0 conversion's one-step rounding difference
  from `PCKU8F32`;
- that body is no longer and no wider than the F32 one.

Against the COL0 byte form that packs four F32 words (`unorm`):

| Program | Instructions, F32 COL0 / packed | PA | Pixels per task |
| --- | --- | --- | --- |
| texel x COL0 | 3 / 1 | 5 / 2 | 12 / 24 |
| with the alpha test | 7 / 5 | 9 / 6 | 8 / 12 |

The vertex program and its outputs stay as they are, since the colour
already follows POSITION; the writer names those four outputs BASE and
the coordinates after them TC0 up.

A flat colour packs only as the draw's one issue (`0x09c0a00f`: V0 at the
provoking vertex, four bytes, one PA), of filled triangles: where the issue after a flat V0 lands
is not known. On GMA 500 a texel read two dwords on was right after a flat V0 and
wrong after a smooth one. So a flat COL0 beside a texture read, another varying,
`gl_FragCoord`, a discard, the alpha test or the stencil punch-through (their
ZABS) stays F32, as do lines and points.

Alone it is the pixel, because nothing interpolates it: V0 converts the
provoking vertex's colour to the nearest byte
([iterators](../../hardware/shaders.md#iterators-and-texture-issues)), as
`PCKU8F32` does. By that rule the two are equal for an unlit colour attribute of
bytes or shorts, whose c x 255 stays at least 1/514 from a half. A float or lit
colour may differ by one step where c x 255 is a half (c = 0.5) or within an F32
rounding of one: which way V0 rounds a tie is not measured. As the only issue a
flat V0 gave every byte value in each channel exactly, and one of the two
neighbours at the halves, on GMA 500 and GMA 600.
COL0 alone then takes one `mov` instead of two packs, and one PA instead of four.

### GL's fog in bytes

GL's fog can be blended in the byte domain after a byte
colour. This section gives the matched shape, the exception and the
error bound.

#### Matched shape

The backend matches the shape of st's fog lowering
(`st_nir_lower_fog`; GLSL that spells it out matches too) after a byte
colour:

- RGB = C f + F (1 - f), with F the fog colour (three dwords of a uniform);
- f a clamped F32 scalar of varyings, uniforms and arithmetic (LINEAR
  `sat(FOGC p.x + p.y)`; EXP and EXP2 an `exp2` under `min 1`);
- the alpha C's.

GLSL usually writes the same blend as `mix()`, which arrives as a base plus
f times a difference. These match too, with f or 1 - f as the factor:

- `mix(F, C, f)`, F + f (C - F);
- `mix(C, F, f)`, C + f (F - C), where f weighs the fog colour instead;
- either with C a product that Mesa's late fusion took into the sums.

The two spellings are equal in real numbers for every f, so the byte form has
the same [error bound](#exactness) for both. The clamp stays a condition: with
an f outside [0, 1] `mix()` extrapolates, which bytes cannot, so that program
is F32.

It is matched in the IR (`fs_emit.c fog_shape`) when the key's
`unorm_fog` names the fog colour's dword (`sgx535_fs_fog_uniform`; the
draw keys it on its three values lying in [0, 1]). The dword after them may
hold anything: in GLSL a vec3's is the next uniform.

#### Unclamped colours

The colour stays any byte form above, with one exception: a colour that
can pass 1 (a product scaled by 2, 4 or 8, a sum) and has no clamp to 1
around it in the IR (`clamped_to_one`).

GL blends that whole value and clamps after, while the colour's `sop2`
would cut it at 1 before the blend. So it compiles the F32 program
(the cut colour would be off by up to 183 steps).

Mesa's texture environments clamp after a scale and after a sum, so
their programs keep the bytes; a colour sum, an ARB program and GLSL
need not clamp.

#### Emitted code

- The body computes f in F32 (LINEAR one `fmad`; a product fuses into
  the sum only when the sum is its one reader).
- It packs the fog colour's R, G, B and f into a temporary by the
  epilogue's pair (masks 0110 and 1001; the pack's saturation is f's
  clamp, NaN to 0).
- The epilogue writes the colour word to a temporary and one `sop2`
  blends: colour `s2a` and `s2a.comp`, alpha `zero.comp` and `zero`
  (`fogged_word`). Where f weighs the fog colour, the colour's two selectors
  trade their complements.

There is no new instruction form, PDS word or iteration. A body that
does not fit compiles the F32 program (`sgx535_fs_compile` drops
`unorm_fog`), never a refused draw.

#### Exactness

For every colour form, fog mode and spelling, with fog coordinates past both
clamps, an F32 COL0 and fog colours off the byte grid, the result is:

- at most one step further from GL's value than the [colour alone](#rounding)
  can be, for f's byte, F's byte and the `sop2`'s rounding:
    - one for exact bytes in one `sop2`;
    - two for most colours with a uniform or an F32 colour (COL0 or a varying
      marked `unorm`), and for exact bytes where two `sop2`s round;
    - three where the colour alone may be two off, for example texel x lightmap
      x 8, or texel x lightmap x a uniform or an F32 colour x 2;
- the alpha is the form's without fog, byte for byte.

The draw counts `fog_draws` and `fog_byte_draws`
([diagnostics](../../development/diagnostics.md)). A packed COL0 with
the fog coordinate after it is not chosen (`body_packed` needs every
later issue a texture read), so the fogged colour packs four F32 words.

### Uniform-value variants

Some programs test uniform values in discards, selects or branches.
This section describes how a draw keys a variant on those values so the
decided code folds away.

A program whose discard, selects or branches test uniforms, or whose
`exp2` takes one, compiles value-blind. Its discard makes every object
punch-through (pass type 4) and the guarded reads and the fog run on
every pixel.

#### Fold candidates

`sgx535_fs_fold_candidates` names at most eight (`SGX535_FS_FOLDS`)
constant-buffer dwords on the program's IR:

1. first those a KILL's condition is computed from;
2. then a SEL's, an IF's or an EXP2's operand, in program order, and before a SEL's own the
   arm that is a bool or a compare of uniforms alone where the other arm is a constant: of
   `a < b && on` [conditions](#conditions) make `a < b ? on : false`, and folding `on` removes more
   than folding `b`. The flags of a table that is read by selects are no such arms: its index, once
   known, leaves one of them;
3. then the index of a FETCH, for some of them.

The walk goes through MOV, ADD, MUL, MAD, MIN, MAX, FRACT (a floor or a ceil too), the compares and
SEL to UNIFORM reads (a texture read, a varying or a fetch ends the walk). An int or a bool that
[left the registers](#bodies-with-too-many-uniforms) is one lane of a fetch and counts as before:
the adapter marks the lane (`FETCHC`) with the dword and its kind.

A fetch whose index is known becomes a literal or an SA word. Its index counts when it is computed
from constants, ints and bools alone, and

- the program has a derivative or a texture read whose LOD the quad's derivatives give or bias, or
- the fetch is from a constant table and the program had a loop when the table moved to memory, also
  if the loop unrolled after that (the adapter marks these fetches). No table's index counts so
  where one of the tables is also read at the counters of loops that unroll, and at no other index
  that uniforms alone do not give: each value's variant would save little more than that fetch, for
  a compile. (An index more than eight operations from its uniforms is taken for one they do not
  give.)

Most of these reads would be selects if they were not fetched, and a select's index is a candidate
as well. The index of an array too large for selects is a candidate too, beside a derivative.

An index that a loop's counter is part of is none while the loop stands: for `t[k + i]` in a loop to
a uniform bound the bound is a candidate, `k` is not, and the variant, unrolled, still fetches.

Any other indexed read names none: an index that changes with each object would only take variants
from the discards and the fog, as every candidate is part of one key.

A program that the adapter or the derivative check refuses has no IR to read them from.
`sgx535_fs_nir_fold_candidates` makes one for this alone: the adapter runs once more, takes per-pixel
branches and loops and the fetches in their conditions as if they had a form, and stops at the first
construct that has none in this mode either. The candidates are the ints and bools among those of the
IR up to there. A float is none here: a gradient's transform and stops fill all eight places before
the loop's bound comes, and each pattern of zeros among them would need its own variant. None are
found where the refusal comes before any IR, as for an integer operation without a form.

An index into an array of samplers that uniforms give is a candidate as well: the selects between
the [reads of its elements](#arrays-of-samplers) compare it, and the variant has the one read.

A program that is accepted with fetches in its per-pixel loops, or with a guard moved into them,
takes these candidates too (`folds_counts`): with the loop's bound known it unrolls into less, and
the floats would fill the places before it.

A draw keys a variant on their values:

| Type | Keyed on |
| --- | --- |
| bool | being nonzero |
| int | its bits |
| float | only on its bits being +0.0 or 1.0 |

#### Folding

`sgx535_fs_nir_fold` replaces the reads of those dwords at constant
offsets (`uniform_first`'s dword rule) in a clone of the program's NIR
by the key: a bool's bool reads by NIR's true or false, every read of an
int by its bits, every read of a float by +0.0 or 1.0.

The adapter's own `optimize()` then removes what the values decide
(constant folding, dead control flow, the algebraic rules under GLSL's
fast math); there is no folding pass of its own. The fold is exact
whatever the walk chose, since a draw takes the variant only when its
constant buffer holds the key.

#### Results

A variant links to the existing forms:

- Without the discard it is word for word the program written without
  the guards and what they guard (pass type 0 where nothing else needs feedback).
- With the guard true it is the program with the unconditional alpha
  test (pass type 4).

A density of +0.0 removes the fog, its `exp2` and its varying, as NIR's fast
math makes `x * 0` zero. The draw's side is in
[graphics](../mesa/draw-state.md#uniform-value-variants).

### Work on uniforms

What a program computes from uniforms, literals and texture sizes alone is the same in every pixel:
a product of two matrices, 1 minus an opacity, a colour times a brightness. Under the key `compute`
the backend leaves it to the draw, which does it once on the CPU and supplies the results as SA
words (`SGX535_FS_CONSTANT_COMPUTED`). A pixel gets the same bits as from the program that does it
all.

#### What leaves the program

`plan_work` in `fs_emit.c` writes the steps into the program's `struct sgx535_fs_work`: at most 128,
of at most 128 different inputs. A step is a MOV, ADD, MUL, MAD, MIN, MAX, a compare or a SEL whose
sources are all inputs or earlier steps. It may stand anywhere, in a branch or a loop too, since it
has no effect but its result.

- A MAD of two such factors and any other addend leaves only its product: the program adds it, which
  frees a temporary or lets the sum read two SA words. The step adds -0.0, which changes no
  product, not even a zero's sign.
- RCP, RSQ, LOG2, EXP2 and FRACT stay in the program, and with them whatever reads their result: how
  the USSE rounds them is not known to the bit.
- The compare that a sole discard takes over stays, as it costs the program nothing.
- [Fog in bytes](#matched-shape) packs f without its clamp and the fog colour without its share.
  Where the draw makes both, the pack is what reads them (`fog_body`).

The form with the key is taken where it compiles at the first attempt and with at most 59 SA words.
Else the backend compiles the program without it, so the key costs no program its other optional
forms and refuses none.

#### The USSE's arithmetic

`sgx535_f32.h` holds the two operations as measured on GMA 500 and GMA 600, which agree in every bit
([HW-SHADER-017](../../re/register.md#hw-shader-017--fmad-rounding)):

- **Sum.** The smaller number is moved to the greater one's exponent and keeps one bit below its
  last place. The sum of these is cut off toward zero. x - x is +0.
- **Product.** The 24 by 24 bit product is made without its 18 lowest columns; 25/32 of the last
  place (as a product below 2 has it) is added, and the rest is cut off.
- **FMAD.** The product by this rule, then the sum by its rule. A MUL adds +0, an ADD multiplies by
  1.
- **FRC.** 564 fractions x - floor(x) were read, 442 of them for an x in (-1, 0), where x + 1 can
  have more bits than an F32. All fit the rule of the sum, and other rules fit them as well. The
  nearest F32 and the exact fraction cut off do not. For x just below 0 the fraction is 1.0.
- A denormal counts as zero, as an operand and as a result.

Many results differ from the nearest F32 in the last place, so the draw's are not the host's float
arithmetic.

`sgx535_fs_compute` runs the steps and gives up at any value whose bits these rules do not settle:
an operand or a result that is a denormal, an infinity or a NaN. MIN and MAX take -0 as below +0, in
either order ([HW-SHADER-019](../../re/register.md#hw-shader-019--min-and-max), measured on GMA 500
and GMA 600).

#### At a draw

`poulsback_fragment.c` compiles its bodies with the key. `work_done` reads the inputs and runs the
steps only when an input or the body has changed; a program without steps pays one test. Where
`sgx535_fs_compute` gives up, or the draw cannot supply an input, the draw takes the body's form
without the key: it draws, or is refused, as if there were no steps. That form is compiled once in
the body's life and takes none of the program's four places (`body_form`), so such draws push out no
body. The steps run before the body is linked for the draw's output state, so a draw that gives them
up links that form alone.

A draw that differs from the program's last one only in the words of its constants keeps body and
variant, and its frame gets the new words (`fragment_last_matches`). It chooses its body again where
the last one did the work itself, as values chose that form.

A program with too many uniforms for some output states ([size](#bodies-with-too-many-uniforms))
may draw with them once its sums are the draw's, and is refused as before where a uniform is a
denormal.

The CPU pays about 120 instructions for a step, the GPU saves one instruction in each pixel
([CPU routes](../mesa/index.md#gl)).

How to check: `work_arithmetic` (results of the USSE), `work_plan` and `color_word_fog_computed` in
`test_sgx535_fs.c`, where every other program is also run with and without the key and must give the
same bits; `work_on_uniforms`, `work_given_up_in_turn`, `links_of_work` and `changed_words` in
`test_fragment_bodies.c` for the draw.
`poulsback-fs-nir` compares the two forms bit for bit too.

### Products with uniforms of 0 and 1

A uniform that holds +0.0 or 1.0 leaves arithmetic without effect: a colour matrix that is the
identity, or exchanges red and blue. A draw finds it by itself, and the fold stores the same bytes
as the whole program where the program's inputs are finite. At a coordinate that is NaN or infinite,
as behind a division by 0, a filter in USE gives a NaN, whose product with 0 the whole program
stores as 0 and the folded one leaves out.

`sgx535_fs_products` names at most 32 float uniform dwords of a program without control flow that
multiply, in a MUL or a MAD, a finite factor, or that a sum adds to such a product. Every use of the
result reaches COLOR0 only through MOV, ADD, MUL, MAD, MIN, MAX and a SEL's values. A finite factor
is a constant, a texel channel, or products and sums of those with uniforms (`bound`). A dword that
multiplies in several places counts where one of the products is a term of a sum, as a tap of a
blur's kernel is. Else it is not named: that is an opacity or a brightness, which passes 0 and 1
while it changes, and each time would ask for a program of its own.

A draw sets bit k of the key `zero_uniforms` where dword k holds +0.0 and of `one_uniforms` where it
holds 1.0 (by its bits: not -0.0, not NaN). It sets none (`sgx535_fs_product_bits`,
`sgx535_fs_sampler_finite`) where

- a uniform in a finite factor passes 2^16 or is NaN, or
- a texture in one stores floats or is read with a border colour.

Under the keys `sgx535_fs_fold_products`, once and on the program as written (one that
[spills](#temporaries-by-spill) has other products), writes the constants in place of those reads and drops a
product with 0, a factor of 1 in a product alone and a term of 0. A finite value times +0.0 is a
zero, so the folded values differ at most in a zero's sign or a NaN's payload, which those uses pass
on as such and COLOR0's byte pack removes (+-0.0 and every NaN pack to 0). A 1.0 before a sum stays
in its MAD, which costs what the ADD would; the byte forms of a colour read it as the ADD.

`sgx535_fs_compile` keeps the folded program only when it links no longer and no wider than the
unfolded one for a plain colour write.

#### Reductions

Three of the draw's checks look at the program's shape: the [F16x2 matrix](#f16x2-colour-matrix), an
alpha that is 1.0, which needs no blend, and the uniform colour. Behind a matrix that a fold removes
they find more, so `poulsback_fragment.c` keeps them for each form of the program
(`struct reduction`): the whole one, and one for each pair of keys a draw asked for. A texel through
an identity and an opacity is one instruction then, and two planes of video through their own matrix
and an identity take the F16x2 form.

A program has at most three such pairs in its life, the first three its draws ask for, and the whole
program as the fourth form (`REDUCTIONS`), as many as it keeps bodies. A draw with another pair
takes the kept one that folds the most of what it may fold, else the whole program. So uniforms that
change from draw to draw alone cost a program three bodies more, and then no more. Each is compiled
once, and once more for each form its draws ask for: [without the alpha](#dead-alpha), or with [all
of its work](#work-on-uniforms). Each pair needs a body for every other part of the body's key that
changes, as a texture's form: where more than four bodies take turns, they replace each other and
compile again.

1.0 counts for less in four places, which saves a pair:

- a uniform colour in [0, 1] that may enter in bytes takes one instruction whatever it holds, and
  fades pass 1.0. Only the channels that the colour reads are meant: a light colour whose fourth
  dword is another uniform, the alpha, is no part of it. The driver must see that bytes can take
  the whole colour: each channel is sums and products of that uniform, texels and varyings alone, or
  a constant as the alpha of an opaque colour (`bytes` of `sgx535_fs_color_uniform`), which a target
  without alpha does not read. Bytes take more than that, as (1.0 - texel) x colour, whose 1.0s are
  folded all the same, at the price of their pairs. Video's fill colour behind its matrix is none,
  so its 1.0 is folded. A fade there asks for one pair more where all channels leave 1.0 together,
  else for one for each mix of 1.0 and less, up to the three;
- the same where the program has such a colour only once the uniforms that it adds are 0, as a
  wall's texel x (ambient + light map x diffuse). While they are 0 and the colour lies in [0, 1],
  its 1.0s count together or not at all, so a light that fades channel by channel asks for one pair
  more and not for each mix. The same holds for a colour that bytes can take only beside other
  products that are folded, as in texel x tint + glow x its colour while that one is 1.0 or 0: a
  tint of (1, 1, 0.75) stays whole there. Else, and where a channel of the colour is 0 and folded,
  the program computes in F32, where each 1.0 alone saves its product;
- a uniform colour in [0, 1] whose 1.0 leaves every instruction, though bytes cannot take it: it is
  only added, or the factor of a product that is one FMAD with its sum (`idle_ones` of
  `sgx535_fs_products`). A column of video's matrix that leaves 1.0 then compiles nothing. The
  uniforms beside it in its four dwords count too, but not where a sum of products is a factor
  itself (`lit`): bytes may take that sum once each 1.0 is folded;
- a matrix that the whole program computes in F16x2 needs its coefficients of 1.0.

Each form looks for its uniform colour itself, as the fold of a light colour leaves the alpha as the
only one. It takes another uniform than the whole program's only where bytes can take the form's
whole colour. The fold of a channel can hide the shape of a fog, and the search then finds the fog's
own colour, with which neither the form nor the whole program has bytes. The draw checks the
channels that the whole program reads too, since the compile may keep that one.

How to check: `zero_uniform_products`, `wall_of_ones`, `random_products`, `colour_matrix_of_0_and_1`
and `kernel_taps_of_0` in `test_sgx535_fs.c`, `colour_matrix_turns`, `uniform_colour_turns`,
`wall_colours`, `lit_ones`, `wall_folds`, `filled_matrix` and `summed_ones` in `test_blitter_fs.c`.

### F16x2 colour matrix

This form is not exact but bounded. It computes a colour matrix with
half-precision (F16) pairs.

#### Recognition

`sgx535_fs_color_matrix` recognises COLOR0 whose R, G and B are each an
affine map (MOV, ADD, MUL, MAD without modifiers, saturation) of at most
three channels of implicit 2D reads, with a constant alpha, every
coefficient and constant a float uniform or a finite literal.

A draw sets key `color_matrix_f16` where `sgx535_fs_color_matrix_f16`
accepts the matrix with its constant buffer, keyed in the body cache and
the last-draw check.

#### Error bound

The check bounds, per row, the binary16 rounding of each coefficient and
the constant, of each channel's b/255, of each product and of each sum
(every partial sum lies between the constant plus the negative and plus
the positive coefficients), each at half an ulp of its magnitude. It
accepts the row when:

- the sum stays below 2/255 (2 LSB of a byte);
- every value is finite;
- each coefficient is at most 64;
- no partial sum's magnitude, plus 1/32, passes 1024;
- the alpha is within +-2.

The bound assumes round-to-nearest F16 arithmetic; no source states
FMAD16's rounding or fusion, and both are inside it.

#### Emitted code

Under the key `color_matrix_f16` emits, for reads of U8X4, U8 or U88
that are all the PDS's (direct):

- one `unpckf16u8.scale` per channel pair;
- then `fmad16`s into (G, R) and (B, A) halves, or, where two rows each
  skip a different channel, five `fmad16`s two rows at a time;
- the epilogue packs the halves with two `pcku8f16.scale`
  (`SGX535_FS_COLOR_F16`, `color_lane`).

Uniform pairs are `SGX535_FS_CONSTANT_UNIFORM_F16X2` words converted at
draw time (`sgx535_fs_f32_to_f16`, nearest even), literal pairs plain
words.

These keep the F32 program: float or sRGB reads, a fourth channel, a
mixed literal and uniform pair other than 0 or 1, or a temporary or code
limit.

The encoder takes `unpckf16u8` only with destination mask 0xf (src1 low
half, src2 high): which source feeds a single-half unpack is not measured.

### Fractional colour LOD

The unit's words hold whole levels of MIN_LOD and MAX_LOD. A 2D twiddled chain of one plane, of any
format that the unit decodes and with it the [power-of-two
copy](../mesa/resources.md#bgra8-stride-mip-chains-with-a-linear-mip-filter) of a chain in rows, has
a fraction in USE (`fractional_lod_clamp`) where it matters:

- a MIN_LOD or a MAX_LOD with a fraction under a linear mip filter;
- a MIN_LOD under a nearest one, where the words start below the level that GL reads (3.75, or 2.75
  with a sampler bias of -1).

The chain then has second words, of the whole view, without a bias. A read outside control flow
computes lambda from the texture's own size, adds the shader's bias and the sampler's within the
limit of their sum, clamps, and samples at that explicit LOD. One at a LOD of its own does so from
that LOD, inside uniform control flow too. That is 18 instructions more than the unit's own implicit
read of a coordinate made in USE and 20 more than one of an iterated coordinate, 5 more with a
sampler bias or one of the read. A read at an explicit LOD takes 3 more, 8 with a sampler bias, and
2 more again where its coordinate is made in USE.

Where the first words only lack the bias that a read at a LOD of its own needs (a MIN_LOD that starts
them at level 4 or above without a sampler bias, at a lower one with a negative one, with more than
one level left), the second words serve such reads alone, inside uniform control flow too. Every
other read of the sampler stays the unit's, with the words, the level and the length that it has in
a program without them (`fractional_lod_clamp` 3, and 4 with a sampler bias). Under
`NEAREST_MIPMAP_*` a clamp at a half (3.5) is given to USE 1/64 lower: the unit
[rounds a half up](../../hardware/shaders.md#a-lod-of-a-half), where GL takes the lower level.

The first words stay for the reads that have no such form:

- all of a sampler that the program also reads inside control flow without a LOD of the read's own,
  the reads outside it too, since a gradient made there does not serve the clamp;
- in a program with per-pixel flow all of a sampler that it reads inside control flow at any LOD;
- all of a program that has no registers or constants left for it;
- a NEAREST minification with a LINEAR magnification filter;
- a wrap, a filter or a decode that USE makes;
- a chain in rows without a copy, a nearest read's
  [container](../mesa/resources.md#bgra8-stride-mip-chains-with-a-linear-mip-filter), whose lambda
  is USE's already, RGBA16F, a cube and a volume.

They start at a whole level (`words_min_lod`):

- Under `NEAREST_MIPMAP_*` that is the level that GL reads at MIN_LOD, the
  nearest one, a half rounded down (0.5: level 0; 0.75 and 1.5: level 1).
  MIN_LOD's whole part counts where the level above it would leave a read with a
  LOD of its own without a bias in the words (3.75: level 3 without a sampler
  bias), and on a cube, whose words name level 0 and whose fraction USE has
  ([`padded_min`](#the-level-of-a-power-of-two-cube)). A resampled copy's words
  hold two such biases, the sampler's and the one with the copy's part: they
  start lower only where neither has room (33 x 33 texels start at level 4 for
  3.75, and at 3 for 2.75).
- Under linear mip filtering, where GL blends two levels, it is MIN_LOD's whole
  part.
- Where MIN_LOD lies between 0.5 and 1 and nothing in the words holds it, a LINEAR
  magnification filter beside NEAREST stays in them, though GL magnifies
  nothing there. Beside GL's blend of levels 0 and 1, level 0 filtered is nearer
  than its nearest texel on noise, about as near on hard edges, and further off
  on a smooth ramp. RGBA32F keeps NEAREST, as the unit does not filter it, and so does
  compressed sRGB on an SGX535, where USE
  [decodes it texel by texel](../mesa/resources.md#gamma-and-dxt-decoding).
- A fractional MAX_LOD under linear mip filtering is its whole part.
- Under `NEAREST_MIPMAP_*` the view ends at the level GL's nearest rule
  reaches for MAX_LOD (1.5: level 1; 1.6: level 2).

### Sampling

This section describes the texture read forms the library emits: result
classes, filtering done in USE, LOD selection, shadow compares and
volume reads.

#### Size queries and keys

A level-zero size query uses the texture index and marks that unit for
capture, even when the shader never samples it. Dynamic texture
selection and nonzero query levels refuse.

Sampling keys hold the stored result class, swizzle, shadow comparison
and NPOT wrapping. DOUTT words come from `sgx535_texture_words`.

#### Result classes

- U8/U88/U16/F32 and packed or multi-plane float results have explicit
  conversions.
- A BGRA gamma read samples one plane and returns two adjacent words in
  B/G then R/A halfword order.
- A key may instead decode sRGB in USE from the storage's bytes; alpha
  is not decoded. Such a key may also choose between its implicit read
  and a bilinear read of level 0 per pixel (`lod_select`).
- A stride chain's NEAREST_MIPMAP_NEAREST read chooses among its levels'
  own words the same way, reading each plane per level and keeping the
  selected result span (`stride_levels`). A biased read (`texture2D(s,
  uv, bias)`) scales rho squared by 2^(2 bias) first, so the thresholds
  see lambda plus the bias.
- A D24S8 result is a depth plane's word read as U8X4. Its depth is
  rebuilt from bytes 0-2 by multiply-adds, so such a read is nearest.
- Current shadow forms compare normalized depth and clamp the reference
  to [0,1] first. F32 is normalized depth stored as a float, as the SGX545 keeps it, not a
  floating-depth API format; floating-depth formats remain unadvertised.

#### Filtering in USE

Nearest NPOT REPEAT/MIRRORED_REPEAT can wrap in USE.

A key's `linear` read of one level takes four nearest taps and weights
them in USE. A one-plane volume's takes eight, four on each of the
slices z0 = floor(r d - 1/2) and z0 + 1, and lerps the slices by the
fraction of r d - 1/2.

A multi-plane float result (RGBA16F two planes, RGBA32F four) reads every plane
of each tap, 4 x planes reads and as many tap temporaries, and decodes each
tap's channels before weighting.

The taps' reads join those in flight as any read does (up to seven before one
`wdf`, [reads in flight](#texture-reads-in-flight)); one `wdf` before the
weighting waits for them.

A bilinear read refuses a texture-unit gamma (U16X4) result and a shadow compare
other than 2D.

A bilinear shadow read (GL 2.1 3.8.14 lets r weight the passes of more than one
texel) clamps the reference once, decodes channel 0 of each tap (depth24 for
D24S8), sets the tap to 1.0 where the reference passes GL's function (table
3.27) and 0.0 otherwise, and weights that one channel alone.

A bordered one (CLAMP_TO_BORDER, or GL_CLAMP under the bilinear read) weights
each tap by its inside flag and adds the outside weight times the pass against
the border depth: the border colour's component that the swizzle reads channel 0
from, one SA word. The value then holds the border's share, so its texc adds
none.

A nearest shadow read with a border flags the coordinate outside as a colour read does, and there
compares the border depth in place of the texel's: 14 instructions more on both axes, 10 on one.

The integrated resource path is narrower than this library: see
[surface and sampler ownership](../mesa/resources.md#surface-and-sampler-ownership).

A packed-depth chain (`depth_levels`) selects three descriptor words and
two level sizes from SA into adjacent TEMP registers. The same four-tap
emitter accepts those operands and returns decoded depth channels;
nearest image filtering selects one tap's weight, while linear filtering
weights all four.

#### One level under two filters

A 2D read of one level whose min and mag filters differ (`depth_levels` 1), of any format and
wrap, is the bilinear read with GL's choice before it: the lambda of
[a chain](#lod-and-level-selection), biased and clamped, sets a flag where the filter it takes is
nearest, and the flag moves the place to that texel and its weights to 0. That is at most 40
instructions more than the bilinear read.

#### LOD and level selection

Implicit derivatives or explicit LOD produce a view-relative lambda.

1. The sum of object, unit and shader bias is clamped to the screen's
   bias limit before addition.
2. Sampler MIN/MAX_LOD and view-extent clamps follow.

The texture unit reads max(LOD + bias, 0) levels above the first level that
its words name, and MIN_LOD, as a whole level m, moves that first level. An implicit
LOD is then less by m, since the first level is smaller. An explicit one is
not: such a read has state words of its own (`SGX535_FS_TEXTURE_EXPLICIT`),
whose bias the draw lowers by m, so that the level is
max(LOD + bias, m). For one level in rows under two filters the draw gives back
what it took off the bias for implicit LODs
([two filters over rows](../mesa/resources.md#two-filters-over-rows)). A unit read in both ways takes both triples. The words have
no bias below -3.875: a draw that needs one is refused, unless m leaves one
level, which every LOD reads.

GL magnifies up to a LOD of 0, or of 0.5 where a LINEAR magnification filter
stands beside `NEAREST_MIPMAP_*`. A MIN_LOD above that leaves only the
minification filter and a MAX_LOD up to it only the magnification filter, which
the draw then takes for both (`clamped_filter`): the words have no fraction of a
MIN_LOD, and a read under equal filters is the cheaper one. Such a read is refused
where its words cannot hold what the clamps leave
([which reads](../mesa/resources.md#lod-clamps-that-leave-one-of-two-filters)). Two
reads keep the form of the two filters:

- a mipmapped chain in rows whose MIN_LOD leaves the nearest one, but under
  GL_CLAMP or CLAMP_TO_BORDER, and but for an sRGB one that reads one level of
  its own rows: it stays with
  the [resampled copy](../mesa/resources.md#bgra8-stride-mip-chains-with-a-linear-mip-filter)
  (where both are described), which the texture unit reads at its own LOD or at the program's;
- a volume with a side that is not a power of two, under a mip filter and a
  MAX_LOD: USE clamps its LOD, and no other form takes a shader's bias.

Where USE chooses a level or a filter from gradients, a read at a LOD of its own takes that LOD
instead: in every form of a 2D chain, of a volume and of a cube. It needs no gradients. Where the
choice compares rho squared, 2 · 4^(k − 1) for level k, the explicit read compares its LOD with
k − 1/2 (`level_edge`). A shader's bias has fewer forms.

Clamps that leave one level of a chain in rows make a read of one level: the
words and the `TEXSIZE` constants that USE filters with name that level.

GLSL 1.20 fragment programs name a LOD only through `GL_ARB_shader_texture_lod` (the screen's
`fragment_shader_texture_lod` cap; Mesa has no form of it for OpenGL ES). A program can ask for the
extension and has another way without it, so an explicit read should draw wherever its implicit one
does. It is refused by name where the words lack its bias, as above, and the sampler has no second
words: under CLAMP_TO_BORDER, for RGBA16F and for a volume, in a program without room for them, and
inside control flow of a program with per-pixel flow.

When both gradients are the coordinate's own coarse derivatives, Mesa's `optimize_txd` can use
the texture unit's implicit LOD, including its cube face projection. The screen sets
`coarse_ddx` for the quad derivatives above. `texture-gradients.patch` runs this check before the
framebuffer Y transform changes the derivative operand. A read with a projector
(`texture2DProjGradARB`) keeps its gradients: GLSL takes them as those of the divided coordinate,
which the derivatives of the undivided one are not. The `poulsback-extensions` fixture checks
that a cube read takes this path and that a scaled gradient or a projector keeps the explicit read.

Other reads with gradients of their own (`texture2DGradARB` and the like) become reads at the LOD that
`nir_lower_tex` makes of the gradients and the texture's size, raised to −30 where it is less:
gradients of zero would make it minus infinity. That costs one instruction for each read, and none
where the gradients are the constant zero. The size is that of the view's first level (`TEXSIZE`),
also where the words name a cube's chain from level 0 (`POT_BASE`). The state tracker divides a
rectangle texture's coordinates by its size, but not its gradients: their LOD is made without the
size (`sgx535_nir_gradient_level`).

An explicit LOD still takes object/unit bias, but not the part of the words' bias that makes up for
the larger levels of a
[resampled copy](../mesa/resources.md#bgra8-stride-mip-chains-with-a-linear-mip-filter): only
gradients see those (`lod_copy`). GL 2.1 magnification uses only the base level, with its 0.5
crossover for mag LINEAR and either `NEAREST_MIPMAP_*` min filter. Nearest mip selection in USE keeps
the lower level at an exact half-level tie; where the unit chooses the level, a LOD of exactly
k + 1/2 that a program names reads
[one level higher](../../hardware/shaders.md#a-lod-of-a-half) than OpenGL says. Linear mip selection
blends two reads by the fractional lambda.

A shadow compare (GL table 3.27) on a chain passes per tap inside each level's
read as the bilinear shadow read above (a nearest filter weights one tap), and a
linear mip filter blends the two levels' results.

A bordered depth chain weights each level's taps by their inside flags; compared,
each level's read holds the border's share, and uncompared, the levels blend the
two weights beside the channels. GL_CLAMP is a border's under a linear filter
only. With both filters NEAREST the draw gives it as the edge's. Where they
differ, the nearest read's coordinate ends half a texel below the level's size,
so 1 is the last texel.

The chain uses at most eight nearest texture reads, independent of its level
count; admission retains the shared instruction, TEMP and SA limits without
truncation.

#### Volume reads

A volume's nearest border form tests the original S/T/R coordinates,
reads with bordered axes clamped to [0, 1], and selects the same decoded
border constants as a 2D read. Nearest BORDER uses [0, 1): coordinate 1
selects the border, while 0 selects the first texel. Only a volume sets
the R override; cube directions keep hardware addressing.

A one-plane volume's linear read takes BORDER and GL_CLAMP on any axis,
R included:

- each slice flags its R centre once and clamps it;
- each tap flags and clamps S and T;
- every tap is the nearest volume read of three coordinates and no LOD.

A single-plane NPOT volume's nearest or linear read, implicit or at a LOD, wraps each
logical axis in USE, scales each nearest tap to the stored extent, and
bounds it to logical texel centres. Linear weights and border flags use
logical coordinates before that mapping.

Under mixed filters (`SGX535_FS_VOLUME_MIN_LINEAR`, `_MAG_LINEAR`) the
read first takes rho squared from the coarse gradients of all three
coordinates at the logical size; at most 1 magnifies, as a LOD of the read's own does up to 0. A
NEAREST choice
runs the linear read with its fractions zeroed (tap 0 at floor(u N)).

Under a mip filter (`SGX535_FS_VOLUME_MIP`, `volume_levels`,
`volume_filter`):

- lambda is 0.5 log2 of that rho squared, or the read's own LOD, plus the sampler's bias and a
  biased read's own (`texture3D(s, p, bias)`), clamped to the
  LOD range (`LOD`; the view keeps the whole chain, since a
  fractional MAX_LOD reads the level above it);
- GL's c (0.5 for mag LINEAR under NEAREST_MIPMAP_*), the nearest flag
  and the level clamp are a depth chain's;
- each read (two under a LINEAR mip filter, blended by the fraction of
  lambda) selects level d's words (`TEXTURE_STRIDE_LEVEL`, into TEMP:
  the SMP's state operand) and 2^-d, 2^d by the thresholds of a stride
  chain;
- it derives N_d = max(floor(N 2^-d), 1) and 1 / P_d = min(2^d / P, 1)
  (`VOLUME_SCALE` part 3 holds 1 / P) and the level's map, and runs the
  linear read at N_d through it.

This takes about 300 to 803 instructions, at most 50 temporaries.
Mipmapped volume borders and a linear volume of more than one plane
remain refused.

### Padded cube reads

A key whose sampler holds `padded_cube` reads a cube of a side that is
not a power of two, stored as the cube of the side above it
([HW-TEX-005](../../re/register.md#hw-tex-005--a-cube-of-a-side-that-is-not-a-power-of-two)).

Its body:

1. finds the face (Z, then Y, then X on a tie);
2. clamps the in-face coordinate to the logical texel centres;
3. rebuilds the direction in the stored cube's scale;
4. issues one cube SMP.

The level sizes are `CUBE_SCALE` constants the draw copies from the
view.

#### Forms

| Form | Use |
| --- | --- |
| `REMAP` | one level whose filters agree (the unit's LOD does not matter) |
| `FILTER` | a one-level cube whose min and mag filters differ (a mipmapped cube under them is refused by name), with the LOD of the quotient rule (plus the read's bias, or the read's own LOD) replacing the unit's |
| `CHAIN` | min and mag NEAREST under NEAREST_MIPMAP_NEAREST over 2 to 11 levels, the level chosen in USE from thresholds of rho squared, or of the read's own LOD, and read with that level as the LOD |

A chain takes no bias. Texture compare, 2D reads and bordered wraps are refused.

#### The level of a power-of-two cube

The unit's own LOD is a level off, either way, in a 2×2 quad whose pixels lie on more than one face.
So USE computes GL's lambda, and the unit reads the chain at it (`replace`), with its own filters
and the program's direction. Two forms, in `padded_cube` too:

| Form | Use |
| --- | --- |
| `POT_CHAIN` | a chain from level 0 |
| `POT_BASE` | a chain viewed from a level above 0, or under a MIN_LOD of at least 1 |

`cube_lambda` takes the gradients of the three components, dQ. On the pixel's own face, whose major
component is M, a coordinate Q / M changes by (dQ − Q dM / M) / M, and M's own by zero, so the
squares of all three may be added without asking which two are the face's. Lambda is half the log2
of the larger of the x and the y sum, plus log2(N / 2) for the side N, the draw's `TEXSIZE` constant
of dimension 3. A read costs 39 instructions more than the unit's own, and 11 temporaries; it is the
same program for a chain of any length.

A `POT_CHAIN`'s words are the unit read's, the sampler's bias included, in eighths, which the unit
adds to a replaced LOD, and only the whole part of MIN_LOD. A fraction that changes the level read
(`padded_min`) is one FMAX more in USE. With a bias in the shader, USE adds the sum of both biases
within the limit, takes the sampler's off, within the limit too, and clamps. The draw's `LOD` bias
is the sampler's own, since a shader's may take back what is past the limit; its clamps are less by
the bias that the words hold. A read at a LOD of its own is the unit's, but for `padded_min`, where
USE raises the LOD to MIN_LOD. The level is up to 1/16 off under a sampler bias between eighths. A
read whose level USE does not make (from gradients inside control flow), and every such read
of a program that does not fit, is the unit's.

`POT_BASE` applies, where the minification and magnification filters agree, to a view that starts
above level 0, and to one from level 0 under a mipmap filter with a MIN_LOD of at least 1, unless
MAX_LOD leaves level 0 alone. Without a mipmap filter, or under such a MAX_LOD, a view from level 0
reads that level, the unit's read.

- The unit finds face f at f times the bytes of the chain its words name
  ([HW-TEX-001](../../re/register.md#hw-tex-001--a-mipmapped-cubes-face-step)),
  and the faces are the whole chain apart.
- So the words name the chain from level 0 (no bias, no minimum LOD), and USE makes lambda at the
  size of the first level (`padded_first`), adds the shader and sampler bias within the bias limit,
  clamps to MIN/MAX_LOD (`LOD`) and adds the first level again.
- Without a mipmap filter, or on a one-level view, its levels end at the
  first, which it reads without gradients.
- A LOD of the read's own counts from the first level already: USE adds the sampler's bias, clamps
  and adds the first level, without gradients.
- No unit read stands in.

#### Evidence

[The recovered fragment contract](../../re/findings/fragment-state-and-textures.md)
explains iteration, ISP state, texture words and epilogues.

## Window integration

This part describes how GPU-shaded draws use the backend library, and
the narrower set of programs and state they accept.

### Draw compilation

`poulsback_fragment.c` connects the backend to GPU-shaded draws. Creation
(`create_fs`) builds the backend program from the NIR.

The backend is the only fragment compiler: a program it refuses is a refused
shader object. Its draws run a
[variant for their uniform values](../mesa/draw-state.md#programs-refused-at-their-creation) where
these give one that compiles; the others are skipped with the refusal named and counted.

A linked GLSL program's compile (st sets `report_compile_error`) gets no object
instead when the refusal is a resource limit (`poulsback_link_limit`: the
instructions, phis, uniform words, more than 10 varyings, memory):
`error_message` ("poulsback: fragment program cannot run on the GPU:" and the
reason) fails the link, and the context stays usable. GL 2.1 §2.15.2 and GLSL ES
1.00 Appendix A §7 allow a link to fail for resource limits.

Any other refusal, a construct or form the GPU path does not take (an indexed
uniform in a branch condition, derivatives it cannot place, an unsupported input
or operation), links: the program is a refused shader object, as without the
flag. An application may treat a failed link as fatal (glamor's
`glamor_link_glsl_prog` ends the X server): only the draws are lost.

Without a message (no memory for it) the refused object is made as without the
flag.

The draw compiles a body for its colour interpolation and sampled-result
forms, then links the output-state variant. Bodies and linked variants
have bounded per-program caches.

Inputs may be smooth or flat. Flat ones take the triangle's last vertex,
which GL's first-vertex convention (`flatshade_first`) makes the first
one by rotating each triangle's indices. On SGX545 [only colours](index.md) are flat.

The draw supplies uniforms, literals, orientation/facing, texture and
feedback constants. COL0 uses the current vertex/PBE channel convention.

Mesa's link packs a program's varyings, those of four components first if the
program reads at most five slots
([varying-whole-vec4.patch](../../development/building.md#mesa)).
The varyings take texture-coordinate slots in location order, except
`gl_PointCoord`, which is the first (TC0, two components: the sprite
coordinate the ISP fills,
[HW-PNT-001](../../re/register.md#hw-pnt-001--point-sprite-coordinates));
the colour then iterates from its own slot.

### Native derivatives

Native derivatives take F32 `dFdx` and `dFdy` expressions. Desktop GLSL has them, and OpenGL ES 2
contexts get them through `GL_OES_standard_derivatives` (the screen's `fragment_shader_derivatives`
cap). The same backend checks apply to both.

A gradient is the difference of two pixels of a quad, and a pixel outside the triangle is as good
as one inside. So every word that computes a gradient's operand, a coordinate of a read with an
implicit LOD or a branch's condition runs in the quad's
[invalid pixels](#invalid-instances), too: without `.skipinv`. The fixture walks the words of each
form below backwards from every gradient and read (`derivative_shapes` in `test_blitter_fs.c`).

What the program may hold beside a derivative (`derivative_ir`):

- values and arrays in [local memory](#local-memory): a program with more live values than
  registers, and an array written in a loop or at an index;
- smooth varyings of any kind, `gl_TexCoord`, `gl_Color`, `gl_SecondaryColor`, the fog coordinate
  and `gl_PointCoord` as well as the program's own;
- `gl_FragCoord` (the window's Y words, height and −1, on the window and
  on an FBO alike, as every program reads it) and `gl_FrontFacing`;
- uniforms, also those and the read-only arrays that are read from [memory](#constant-memory), and
  constants;
- scalar ALU, on vector components, swizzles, modifiers and other derivatives alike;
- [texture reads](#derivatives-with-sampling) of every kind and size queries;
- loops and branches that every pixel runs alike;
- a colour with any of its channels written, a discard and a written depth.

Where the source calls a derivative does not matter: the check is on the
backend IR. Per-pixel conditionals around it, its operands or its results are accepted once they
flatten into selects, and per-pixel loops once they unroll. A derivative from a flattened
branch or an unrolled loop is then computed in every pixel of the quad, like any other. The program
is refused as "derivatives" with:

- per-pixel flow that the IR keeps;
- a flat input;
- a fine or coarse form. An operand that is not F32 is refused before that, as "derivative size".

The draw takes any primitive, any target and any tests: the alpha test, a stencil that tests or
writes, the depth test, blending, a logic op and a colour mask. A window, an imported buffer and an
FBO of any format or with a depth attachment alone are one path. A gradient comes from the quad's
values, and the epilogue, the tests and the target only decide what becomes of the pixel; a pixel
that the program discards runs to the program's end, so its neighbours find its values. Every path
uses the framebuffer's actual dimensions and the ordinary validated viewport; derivative
instructions do not encode image sizes. The derivative of a colour under flat shading is 0.

Mesa lowers Y derivatives by multiplying the operand by the X component
of its framebuffer-orientation uniform: −1 for a top-down window, +1 for
a bottom-up FBO. That multiplication remains in the shader's ALU graph
and its CB0 reads have the same bounds checks as user uniforms. The
binder does not infer the identity of a state word from an expression's
shape.

### Derivatives with sampling

A program with derivatives reads textures of every dimension, with an implicit or an explicit LOD, a
bias or a shadow reference, at any coordinate. The coordinate and the LOD may be another texel or
hold a derivative, and a derivative may be a texel's. The coordinate's own `dFdx` and `dFdy` can
give an implicit read. Other gradients supply the explicit level. The texel may have any
format, and what USE makes of it (the unpacking, a wrap, a border, a filter, a comparison, the
choice of the level) runs in the quad's invalid pixels too where a gradient takes it. A program whose
reads need more registers than it has [spills](#temporaries-by-spill) for that draw, its stores and
loads in the invalid pixels as well.

The primaries of a smooth F32 varying that is dead before the first sample
stage computed coordinates without increasing the primary budget; values kept
for outputs or read later prevent that reuse, and the coordinates then take
temporaries. So do reads inside loops and branches, wrapped coordinates and one-byte texels. Other
live primary ranges are preserved.

### Draw state

Each accepted backend draw supplies its own ISP groups: depth
comparison and write mask, Z24S8 stencil, two-sided stencil and bounded
polygon offset. The writer adds
the pixel PDS, SECONDARY block and TA state task, reusing equal pixel
state within the frame. See [frame writer](../mesa/frames.md#frame-writer)
for ownership and limits.

The GPU context also connects blend, colour-mask, logic/alpha/discard
and depth feedback variants, bounded 2D samplers, scissor and
target-load objects. The exact
[draw and resource restrictions](../mesa/draw-state.md#fragment-state-and-blits)
remain part of admission: this is not the library's complete feature set
or full API qualification. A draw the backend refuses is skipped and
counted; unsupported state must not silently disappear.
