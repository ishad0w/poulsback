# Shader compiler

The compiler sits between Mesa and the GPU. It turns Mesa NIR (Mesa's shader
intermediate representation) into SGX535 USSE words, the instructions the USE
shader engine runs. It also constructs the PDS programs that fetch attributes,
load constants and dispatch those words. PDS, USE and the other hardware terms
used here are explained in the [glossary](../../reference/glossary.md#other-terms).

Responsibilities are split as follows:

- Mesa owns shader objects and uploads.
- The kernel accepts BOs and validated register tables, rather than shader IR.
- [Graphics](../mesa/index.md#frame-path) owns the integration with Mesa.
- [Native 3D](../../hardware/3d.md#emitted-words-and-launch-contracts) owns
  packet/state construction.

GPU-shaded window draws use the structured fragment backend where both the
shader and draw are accepted. A shader or draw it refuses is skipped, named and
counted. No CPU vertex route exists, and fragments are never evaluated on the
CPU for rendering. The raster's window programs are fixed instruction
sequences, not compiled.

This page covers the program roles, the components and their data flow, the
fixed window programs, verification and the loop budget. The vertex backend
has its own page, [vertex programs](vertex.md).

## Program roles

| Program | Role |
| --- | --- |
| Vertex PDS | Fetch attributes by DMA and dispatch the vertex USE task. |
| Vertex USE | Execute vertex arithmetic. |
| SECONDARY PDS / USE | DMA a draw's constants into SA; the accompanying USE program is `nop.end`. |
| Pixel PDS | Deliver interpolated inputs and supported texture reads, then dispatch the fragment USE task. |
| Fragment USE | Compute colour and execute the linked output epilogue, including visibility feedback for supported depth and discard forms. |
| Event PDS / USE | Finish tile/output work and supply PBE messages. Dispatch alone does not establish final resource use. |

Units used throughout:

- A DWORD is 32 bits.
- F32 is IEEE binary32.
- Register indices, byte addresses and encoded entry units remain distinct.

[Hardware](../../re/register.md#use-banks-and-pds-addressing) owns their shared
address and task contracts.

## Components and data flow

The compiler has two front ends, one per stage. Both feed one frame writer,
which places programs and state in BOs for a validated SUBMIT.

Both stages run the same USSE instruction set, yet each has its own scalar IR,
NIR lowering, register allocator and emitter, written around its stage's own
pipeline: the vertex program's PDS task and its outputs to the tiler, the
fragment program's iteration, sampling and pixel epilogues.

They share the instruction encoder (`src/compiler/use_encode.c`) and the NIR
passes in `src/compiler/nir_*.h`. Features both stages have (indexed arrays,
loops and their caps, local memory, texture reads) are therefore built and
tested twice.

The encoder can write the instructions of two cores, SGX535 and SGX545. A
program's key names its core, and `sgx_use_target` in
`src/compiler/use_encode.c` holds one record per core for the encoder and the
fragment emitter: [Two instruction sets](#two-instruction-sets).

```mermaid
flowchart LR
    NIR[Mesa NIR] --> VS[vertex adapter and encoder]
    NIR --> FS[fragment adapter, IR and emitter]
    VS --> Writer[frame writer]
    FS --> Writer
    Writer --> BO[programs and state in BOs]
    BO --> Submit[validated SUBMIT]
```

Build and failure behaviour:

- The C-only libraries build without Mesa; NIR adapters build against the locked
  Mesa tree.
- Builders validate their inputs and preserve outputs on failure as specified by
  their headers.

A CPU word test checks construction and numerical models. It does not by itself
establish physical execution, API conformance or resource retirement.
[Result scopes](../../architecture/index.md#result-scopes) apply to every
compiler family.

### Two instruction sets

Mesa builds each program for the core of its device. A zero `core` in an instruction,
a fragment key, a vertex program and a compiled program names the SGX535. The core is
part of what is compiled, so a draw never asks for it. For SGX545 the same instruction gives
that core's word or a refusal:

| In the compiler | On SGX545 |
| --- | --- |
| `FMAD`, `FFRC`, gradients | At most four iterations and no write mask. src0 has no negation: a product's goes to src1 |
| `FMIN`, `FMAX` | A clamp with a third source, which is a temporary or PA register. The encoder puts either operand there. Where neither fits, a move brings one to a temporary first |
| `FDP` | Three or four iterations |
| `FMAD16` | One iteration, never the last instruction |
| Texture reads | Four state words from src1 on, DRC 0 or 1, and `#0` in place of an absent LOD. Beside three coordinates a LOD or bias stands in a register, not in a constant. State words and gradients in temporaries, and the LOD beside three coordinates, stay as they are until the `wdf`: an instruction that would write one waits first |
| Loads, stores | The bit that bypasses the data cache is bit 1 of word 1, not bit 19. Every store has it, as the kernel refuses another |
| `BR`, `BA` | 18-bit targets |
| `EMITVTX`, `EMITST` | The outputs go to the vertex buffer first (`_BUFFER`), then to the MTE. A state program steps to the outputs' next part between the two (`NEXT_OUTPUTS`) |
| `PHASE` | SGX545's alone: opens each [phase](#phases) |
| Depth values | ZABS fills three PA, not four, and `pcoeff` reads from the first of them on |
| Attributes | At most 96 PA, or 80 beside more than 64 constants |
| Temporaries | Declared in fours, and given out in sixteens for a block. A program whose pixels run together [leaves 16, 32 and 48](../../hardware/shaders.md#declared-temporaries), on SGX535 only if it multiplies with a constant |
| Local memory | Four pipes: the pipe's number has two bits, and an area holds 256 instances |
| Visibility | A test without feedback only before a `DEPTHF`, so a [translucent alpha test](fragment.md#translucent-alpha-test) takes two phases as any other. A line's or point's discard or alpha test [feeds back its depth](fragment.md#depth-output) |
| Flat colours | A coordinate set is never flat: an input that Mesa made flat because it is [alike on every vertex](../mesa/draw-state.md#constants-flat-shading-and-ownership) is iterated smooth. Under `GL_FLAT` the first two slots, which are colours, come as four bytes each (`packed`), which the hardware holds to [0, 1]. The flat colours must begin with the first slot and be two at most: a third one is refused, and so is a flat colour of a triangle or line beside `gl_PointCoord`, which has the first slot. A point has one vertex, so its colours stay smooth |
| A point's own coordinate | A texture read at it stays in the program, as no [direct read](fragment.md#texture-reads-and-derivatives) takes that coordinate |
| Clip distances | The dot product that sets a [plane's flag](../mesa/draw-state.md#user-clip-planes) has four terms, not two, and a point's size stands behind the distances |
| [`stencil_pt`](fragment.md#stencil-workaround-stencil_pt) | Without effect: the draw mask holds back the stencil's writes, those of a failed test too |

All other instructions have the same word on both.

The words are checked on the CPU, against words packed by hand and in the model
of the USE. SGX545 gives the model's results for arithmetic and its repeats, for
the register that `FDP` writes, for a NaN in a minimum, a maximum, a test or a
conditional move, for packs, gradients, hardware constants, branches and loops,
the pipe's number, the integer blends and a program of two phases. Texture reads
before a pixel program and in it are right ([which
ones](../../hardware/3d.md#texture-memory-of-the-sgx545)), also at a LOD or with
a bias of the program's own, and so are a vertex's reads. Loads, stores and the
phases that wait for a visibility test have run there, too, and so has the phase
that waits for culling, in every vertex program. Not yet compared there are
reads with gradients of the program's own and the mix with a border's colour.

A program that loads constants has no instructions of ours on either core. On
SGX545 one that had some would need a load and a fence before them.

#### Phases

An SGX545 program is a chain of phases. The first instruction of each is a
`PHASE`, which says where the next one begins, what it waits for and how many
temporaries it has. `END` closes a phase,
not the program: the chain ends where a `PHASE` waits for `LAST`. The place is
an instruction's number in the program, to which the draw adds the program's own.
Only instruction 0 holds one: a program has two phases at most, and its branches
are relative.

A branch that instances take differently needs them to run in turn. Else the first
of four decides for all. The task's word says so for the first phase
(`per_instance`), and bit 13 of a `PHASE` for the one after it. Ours leaves the bit
clear, as only first phases have branches.

- **Vertex program**: the body and the emit to the vertex buffer, then, after the
  vertices are culled, the emit to the MTE.
- **Pixel program**: one phase. With a discard, an alpha test or a depth output
  there are two: the body up to the visibility test, then, after its answer, the
  colour. Without a colour to write the second is one empty `PHASE`.

Temporaries end with their phase. The colour goes to the second one in pa0, as on
SGX535, and a blend takes temporaries of the second phase's own. The model of the
USE follows the chain and clears the temporaries between two phases.

### Operations and numerical scope

The table lists what each path can construct and how far that construction is
integrated today.

| Path | Implemented construction | Current integration boundary |
| --- | --- | --- |
| Vertex backend | Float ALU, reciprocal/root/log/exp, comparisons, Boolean logic and selects; loops, indexed arrays, scratch memory and texture reads; direct attributes and CB0 constants | GPU execution for accepted triangle, line and point draws; a named refusal skips the draw. |
| Fragment backend | Float ALU, comparisons/selects, derivatives, uniform flow and isolated varying loops, texture operations, colour/depth/discard outputs and epilogues | GPU draws admit the backend's programs with the bounded samplers, varyings and output state in [Graphics](../mesa/draw-state.md#fragment-state-and-blits). Library features beyond those are not screen capabilities. |
| Fixed window programs | Two fixed sequences: a solid fill and a colour form (below) | Built for the frame writer's own kinds of draw; no NIR reaches them. |
| Instruction/PDS codecs | Typed fields, checked register/code spans and deterministic word emission | Codecs neither allocate resources nor submit GPU work. |

Some published screen capabilities name operations that still refuse at draw
time. [Screen admission](../mesa/index.md#screen-admission) describes the
executable subset. [Component limits](../../using/limits.md) own API coverage.

A finite rendered shader does not qualify all NaNs, signed zeros, denormals,
precision modes or instruction combinations.

## Fixed window programs

The frame writer's own kinds of draw take their fragment programs without a compiler.
`src/raster/sgx535_window_programs.c` encodes two fixed instruction sequences
with `sgx535_use_encode`.

| Program | Contract |
| --- | --- |
| Solid | Four uniform words in SA 1..4 (SA0 reserved), which its callers keep in [0, 1] (the GL clears clamp on the CPU), packed by two two-byte packs without a clamp; no INPUT. |
| Colour | The colour, TC0's four F32 components, in PRIMARY 0/1/2/3, clamped and packed. |
| Code-bank/PDS link | Full code extent inside a 512-KiB bank; code start, task entry and last byte lie in one 32-KiB block, with the entry 16-byte aligned. |

A solid draw has no input and takes the solid program, any other the colour program
(`enum poulsback_frame_shade`).

`tests/unit/test_sgx535_window_programs.c` pins the words of both as literals.

### Bounded fragment transport

The colour program clamps each channel with MAX(+0) and MIN(+1) and packs scaled
bytes 2/1/0/3 of output 0. The numerical conversion, rounding, nonfinite
behaviour and PBE delivery stay unqualified.

The solid program maps logical uniform `i` to SA(`i+1`), reserving SA0. It packs
them as the fragment epilogue packs an F32 colour (G, R into bytes 1, 2; B, A
into bytes 0, 3), two instructions per pixel.

### Uniform layouts

These rules govern how NIR adapters address uniforms:

- Uniform addresses are dwords (`packed_uniforms`).
- Constant offsets are checked for overflow and against the original declared
  uniform extent.
- Signed and Boolean metadata must survive lowering until their matching upload
  converts values.

## Verification

Compiler output is checked in three ways:

- The C suites decode and evaluate emitted words and check selected PDS and
  epilogue vectors.
- The [NIR fixture source](../../../tests/unit/test_fs_nir.cpp) compares backend
  word evaluation with Mesa's own evaluation for shader inputs.
- The [GPU frame fixture](../../../src/gallium/mesa/poulsback/tests/test_frame_gpu.c)
  inspects words reachable from submitted register tables, including state
  changes, constants and job splits.

The NIR and GPU frame sources require the matching Mesa development
dependencies; they are separate from the C-only suites.

[Tests](../../development/tests.md#graphics-apis) owns runnable checks and their
scopes. [Hardware](../../re/register.md#varyings-fragment-programs-and-depth)
owns GPU contracts. Host coverage of a library feature never raises an API
capability.

## Loop budget

The driver prices a draw's loops, draws them in parts that fit a job of the GPU, and caps the rounds
a shader may run. This section gives the price and the cap, how rounds are counted, how a frame is
split across jobs, and the gaps that remain open.

### The per-draw cap

A loop program reads its round cap from one SA word the draw supplies
(`SGX535_FS_CONSTANT_LOOP_CAP` or `SGX535_VERTEX_LOOP_CAP`).

The draw computes the cap and the price of a round from the instruction count K of the loop bodies
and, in a fragment program, the count of their texture reads. A fragment loop's local-memory
instructions that wait for memory (`ldld`, `stld`, `idf`, `wdf`) count four times each
(`LOCAL_WEIGHT` in `fs_emit.c`; their latency is not measured), a vertex loop's once. Vertex draws
use the largest cost among their linked variants. Every cycle passes a loop's counter, so between
two counts an instance runs each instruction at most once.

The instances N are the pixels of the draw's mask (the viewport and the scissor inside the target,
which the hardware's mask cuts; twice them for a polygon pair, whose faces each count the same), or
the call's vertices as the hardware draws them, as lists (`list_vertices`: a strip or fan of n
vertices runs 3 (n - 2)). The indices of a list count as if each ran the program: how many share a
vertex the driver does not know, so a mesh is priced too high rather than too low.

| Symbol (`sgx535_loop_budget.h`) | Value |
| --- | --- |
| R | 4.778e8 instance-instructions/s, the lower rate of two GMA 500 machines (`gfx.sgx.usse-inst-rate` in [Device metrics](../../development/device-metrics.md)) |
| R_v | 1.48e8, the slowest vertex loop measured on a GMA 500, one over an array in local memory (`gfx.sgx.vertex-loop-rate`) |
| B | 0.75 s |
| J | `SGX535_LOOP_JOB`, a job's charges: 1.0 s at R |
| P | the charges of a part with loops. All of their bounds [known](#known-bounds): J / 4 (`SGX535_LOOP_PART`), or J where both programs have loops. One unknown: 5/2 J (`SGX535_LOOP_LEAST`) |
| N_occ | 16 instances (`SGX535_LOOP_N_OCC`) |

**Price.** A round costs an instance (`sgx535_loop_pixel_price`, `sgx535_loop_vertex_price`):

- a pixel 5/2 x (K + 60 x reads). Loops of pixels run 3.9e8 instructions a second, and a read that
  misses the cache takes as long as 60 of them. The driver cannot tell which reads miss, so it takes
  all of them to;
- a vertex 13/2 x K. A texture read of a vertex loop carries no weight of its own, so a slice whose
  short rounds each miss the cache can take several times its price.

That is twice the time a round takes, in instructions at R. So J holds 0.5 s of loops, or 1.0 s of
other code, and J / 4 an eighth of a second. At least 32 pixels count
(`SGX535_LOOP_PRICE_OCC`): a draw of few leaves the USE mostly idle and runs each round slower, and
4 x 4 pixels take as long as 32 of a full USE (`gfx.sgx.loop-occupancy-alu` and `-tex`). Of vertices
at least 16 count (`SGX535_LOOP_N_OCC`): 16 take no longer than their share of a draw of 4096.

**Cap** (`sgx535_loop_draw`):

- A loop whose bound the driver [knows](#known-bounds) runs whole while its draw's price stays
  within 20 J (`SGX535_LOOP_JOBS`), that is 10 s. The cap is then its rounds. Past 20 J it gets the
  rounds that they hold.
- Any other loop, and one that never ends, gets the rounds that B holds:
  `clamp(floor(B * R / (N' * K)), 0, 65536)` with N' = max(N, N_occ) (`sgx535_loop_cap`). For a
  fragment program N is at most the pixels of a band that holds B / 4 of the code outside the loops
  and one round (`sgx535_loop_pixel_cap`): each such band has B to itself. That is 0.75 s at R, and
  up to 2.4 s of a vertex loop or more of one with reads that miss: the draw then goes in parts, by
  its price. A known bound never gets fewer rounds than this.
- Where both programs of a draw loop, each band runs the vertex program's loops again, and each
  slice of the indices the fragment program's. So the vertex program's known bounds get no more than
  the rounds of unknown ones, up to 2.4 s, and beside vertex loops charged V the fragment program's
  known bounds get 5 J x J / V (`sgx535_loop_room`), with which the parts together charge about 20 J.
- No loop gets fewer rounds than one of an unknown bound, though. So a draw with two dear programs
  can take several times 10 s, as can one of a fragment program with much code outside its loops and
  many reads in them. Two things are not in V: the vertex program's code outside its loops, which
  each band runs again too, and the parts of a polygon pair, which goes a primitive at a time.
- The cap is never more than the smallest part of the draw can run in 5/2 J, that is 1.25 s
  (`SGX535_LOOP_LEAST`): a band of two rows, the fewest vertices that count, or a whole polygon of a
  pair, which no slice cuts. Where both programs loop, each gets half of that. The rest of the job's
  2 s is left to the code beside the loops. A vertex loop's reads have no price, so many that miss
  the cache can take the few vertices past it. Apart from loops in both programs, only this cuts a
  known bound within 10 s: on a row of 1366 pixels from about 175,000 instructions a pixel on.

The cap is the same for all parts of a draw.

### Counting rounds

- The rounds of all a program's loops count together.
- Every pass of a loop top counts, the one whose condition ends the loop too: a
  cap of C lets the first C tops run their bodies.
- So two nested loops of a and b iterations pass a + 1 + a x (b + 1) tops in
  all.
- The top that passes C ends every loop. A program whose loops pass T tops in
  all is not cut when T <= C. Past it, the loops' values are those of fewer
  rounds, and when T is C + 1 and the last top would only have ended its loop,
  they are still those of the whole program.
- A draw is charged the tops its loops pass: those of a known bound, or one more than the cap.

A loop the cap ends leaves with the values its rounds handed on, not with those of a round half
done. In a fragment program:

- The top reads the values handed on before it tests the cap. So a cap of C gives a single loop's
  values after C rounds, and a cap of 0 those from before it.
- Where the loop has several exits with values of their own, or its condition stands at the round's
  end, no exit has stored the values the code behind the loop reads. Stores that act only when the
  count has passed the cap (`capped_exit`) then give each the value of the loop's first exit, as
  the top found it, or 0 when no round hands that value on. A constant that exit gives stands as it
  is, though no round may have run. These stores and their test stand behind the loop and cost
  nothing per round. Where an exit stands behind a part of the round, it can also store each value
  inside the loop.
- When an outer loop leaves by its own exit in the round in which the cap ended an inner one, the
  values its rounds hand on are those of that round's top.

In a vertex program every value of a loop that the code behind it reads is copied on the way out,
and the cap's way out has copies of its own (`cap_break`), with the same values: those of the loop's
first exit as the top found them, or 0. What every round computes alike is computed ahead of the
loop. The copies stand behind the loop, and only the cap's way passes them. A round itself has a
move more only for a value that it computes anew and the code behind the loop reads: the new value
and the one the top found then exist side by side. When an outer loop
leaves by its own exit in the round in which the cap ended an inner one, its values are the exit's.

A fragment value that a round computes anew and does not hand on has no value behind a loop that was
entered with the cap used up: by an earlier or an outer loop, or at a cap of 0 any loop. When the
draw cannot know the bound of all the program's loops, a register holds such a value
(`keep_values`): 0 from in front of the outermost loop it is read behind, then what each round
stores. The values that every whole round of the program's first outermost loop makes, outside its
inner loops, need none, since every draw gives that loop a round: only one with more than 100 reads
a round (`SGX535_LOOP_SURE_READS`, each texture instruction counted as the most reads it can become)
could get a cap of 0, and it keeps them (`sure_loop`). The code behind the loop reads what the last
round stored, or 0 where none did. That costs an instruction in front of the loop, one a round and a
temporary for each such component; a uniform needs none, and neither do the parts of a vector that
the rounds hand on: the vector is put together behind the loop (`vectors_behind`). Under an `if`
that pixels decide alone around loops that they run alike, the values are in registers already:
those that only the rounds write get the 0 in front of the outermost loop (`keep_registers`), at
most an instruction for each component and none in the rounds. Only the registers that a round reads
before all its other code are read before the top tests the cap; one read later is a value that the
round computes (`ahead_of_cap`).

A loop the cap ends does not leave every value as one and the same round had it. The top hands the
values of the next round on before it tests the cap. So a copy of such a value (`h = a; a = f(a);`)
is the newest one behind the loop, as `a` is, and not the one before it. And where no round ran, a
value is 0 or the one from before the loops, whichever its variable held: an outer loop hands what
it has to the inner one before it tests the cap, and an `if` that became an exit of the loop leaves
NIR no value from before it.

Two gaps remain, where such a value is undefined behind a loop that no round entered. Only a draw
whose rounds pass the cap meets them.

- A program whose loops all have known bounds does not pay for this. Its draw is reported.
- A program that has no room for these registers goes without all of them (`drop_kept`): where it
  would be refused with them, or would need [local memory](fragment.md#temporaries-by-spill), it
  computes what it would if no value were held; its registers and a few moves may differ. The
  instructions that hold them bear a mark in the IR, so that this is decided for each compile, and
  only a program that has some is compiled again.

### Known bounds

After unrolling, the NIR loop analysis of each remaining loop (`nir_loop_trips.h`) exports the
tops it needs into the program's IR (`sgx535_loop_trips`, beside its LOOP_CAP constant). A program
of more than 16 loops (`SGX535_LOOP_TRIPS`) has no known bound. In any other, a loop has one when:

- its counter starts at an integer constant and adds an integer constant each round, neither
  past 2^23, with no `continue` that could skip the add (a phi, or a register where an adapter's NIR
  is out of SSA: the vertex adapter's, and the fragment adapter's outer-guard path);
- one break at its top level, alone in its block's end, compares the counter (or the counter plus a
  constant of at most 2^23, or the counter behind its step) against any 32-bit float constant or a
  limit that uniforms and constants bound ([below](#limits-computed-from-uniforms)). The comparison
  may be one of several conditions any of which ends the loop;
- its body's loops are known too.

The count is an upper bound: what else ends a loop only makes it shorter. Where constants alone make
it 2^40 or more, as ten nested loops of 16 rounds, the program has no known bound: most likely
a branch skips such a nest or something else ends it.

Sequential loops add. For each loop:

- A loop of n rounds whose break is its first statement passes n + 1 tops and enters its inner
  loops n times (so nested loops of a and b rounds pass a + 1 + a x (b + 1) tops).
- A loop whose break comes later in its body may enter them in its last round too, so it counts
  (n + 1) x (1 + its inner loops' tops).
- A loop with several breaks, or inner loops inside an `if`, is counted as if every round ran
  them all: the count can only be too high, so a known bound may report a draw the cap did not
  cut, never miss one.
- Anything else (a counter with another update, a limit that no uniform bounds, an indirect uniform)
  makes the whole program's bound unknown.

At each draw the context evaluates the tops from the bound uniform values (`sgx535_loop_tops`;
a limit no float compare reaches counts as endless, and so does a counter that ends past 2^23, where
its sum with a constant may leave F32's exact integers).

#### Limits computed from uniforms

A blur's radius from its width, `int(ceil(1.5 * sigma)) * 2`, is a limit that the shader computes
and the draw can know. The adapter exports what it is computed from: at most 32 values for a
program's loops (`SGX535_LOOP_VALUES`), each one of `enum sgx535_loop_limit` over earlier ones:

- direct float and integer uniform dwords and constants;
- sums, products, MIN, MAX, negation, magnitude, `fract`, reciprocals, `<`, `>=` and a choice by
  them; `floor`, `ceil` and `trunc` are made of these;
- "any number, or a NaN" for everything else.

The limit is taken when these give the end that bounds the rounds: an upper one for a counter that
rises, a lower one for one that falls (`sgx535_nir_trip_bounded`). So `min(u, x)` bounds a counter
that rises whatever x is, and `max(u, x)` does not.

The draw works the values out as ranges in which the USSE's own result lies
(`sgx535_loop_limit.h`). The count of rounds takes the end that gives more of them:

- A sum or product of two single numbers is the USSE's, bit for bit
  ([arithmetic](fragment.md#the-usses-arithmetic)). With ranges it is wider by four units of the
  last place, a reciprocal by 2^-16 of itself.
- A denormal is anything between it and zero, also as a constant limit.
- An infinity or a NaN, from a uniform or an overflow, is any number or a NaN, and so is a product
  or a sum with one. MIN and MAX return the operand that is no NaN, so their other end holds.
- A compare that is open for its ranges is 0.0 or 1.0, and a choice by it either value.

A limit that stays without that end is endless: the draw gets the cap of an unknown bound.

How to check: `loop_limits` in `test_sgx535_fs.c` holds random expressions, with everything rolled
that is open in the USSE's result, against their ranges; `check_loop_trips` and
`check_vertex_loop_trips` in `test_fs_nir.cpp` compare the tops with the loops' own rounds.

### Truncation reports

A draw whose loops the cap cuts short is reported: the counter `loop_truncated`
([metrics](../../development/diagnostics.md#run-metrics)) counts it, and the first report of
each program writes one line to stderr naming it (stage, NIR name and source hash; the first 32
programs of the process, later ones only count). The report does not change the draw. Some
programs stay silent (below).

- A known bound counts once per call and stage, before its job runs: the context compares its tops
  with the cap (`struct sgx535_loop_draw`, CUT). As the bound is an upper one, a loop that another
  exit ends earlier, or that a branch skips, can be reported though nothing was cut. So can one
  whose counter passes 2^23.
- An unknown fragment bound in uniform flow counts once per program and frame, after the frame's
  jobs end, or once for each job that a split of the frame makes. The program keeps its round count
  to the end, and when it passed the cap (rounds > C, which holds exactly when the cap ended a loop)
  stores it with one absolute `stad` to the draw's witness dword (`SGX535_FS_CONSTANT_WITNESS`).
  Every instance stores to the same address.

    The engine hands out one zeroed dword per program per frame (`poulsback_engine_witness`) in a
    small BO of the frame's slot, which only that slot's jobs list. They list it as written;
    since the slot's last frame has ended before the slot is used again and every job of a frame
    writes its target, the listing orders a job after nothing it was not already ordered after.

    The engine reads the dwords as soon as it knows the frame's jobs ended:

    - at the context's flush and its waits for its jobs (a client that reads its pixels and exits
      reports);
    - at the slot's next frame;
    - when another context's code reclaim frees the utility ring;
    - at the engine's end.

    A frame's 17th and later programs share the 16th's dword, whose report then names the 16th
    "or a later program of the frame".

    That the store works is a hypothesis ([HW-SHADER-H003](../../re/register.md#hw-shader-h003)).

- An unknown fragment bound in per-pixel flow stays silent, as does a program the witness's
  temporary, SA word and six words would push past a compiler limit, or past 59 SA words
  (`SGX535_FS_OPTIONAL_CONSTANTS`). It compiles as it would without the witness.
  The store and its fence in per-pixel flow, where instances branch apart, are not measured. Both count in `loop_unwitnessed`.
- A draw whose frame could not make its witness BO (asked once a frame, without the kernel's
  reclaim wait) stores to a sink dword past the query slots that nothing reads; the frame's jobs
  list the query BO as written. The draw goes on, unreported, and counts in `loop_unwitnessed`.
- A frame refused for capacity and kept for its one resubmission is not read until that job
  ends.
- The reads need the frame's jobs to have ended when the context last looks: a client that ends
  with a swap and exits, without reading its pixels or destroying its context, can lose its last
  frames' reports.
- An unknown vertex bound stays silent ([limits](../../using/limits.md#loop-caps)).

### Splitting a frame into jobs

The context charges each GPU operation, in instance-instructions at R (`gpu_operation`):

- its vertex invocations (its slice of the call's indices, twice for a polygon pair): the loops at
  their price, and the code outside them once each;
- its fragment loops at their price (`sgx535_loop_charge`), for each pixel of its mask and each face
  of a pair;
- its fragment code outside the loops, once a pixel (each face's for a pair); a program unrolled to
  its loops' static bound is all such code and has no cap.

An operation too dear for a job is drawn in parts, each an operation of its own. The parts draw what
the whole would, in the same order for each pixel, so blending, depth, stencil and queries stay.

- **Slices of its indices**, when its vertex code outside the loops passes B / 8
  (`SGX535_LOOP_VERTEX`) or its vertex loops pass P, or J with an unknown bound: half the indices
  each time, down to one primitive. One primitive whose code outside the loops still passes B / 8 is
  refused by name ("a primitive's vertex code past one draw's budget"). Loops ask for no slice of 16
  vertices or fewer, whose slices would cost as much each, nor of a polygon pair, whose primitives
  go alone already.
- **Bands of its mask's rows** (`gpu_banded`), when its fragment code outside the loops passes B / 4
  (`SGX535_LOOP_BAND`), or when it has fragment loops and all of its charge passes P. The bands lie
  at multiples of their height: whole tiles of 16 rows where that many fit, else even rows, so no
  2 x 2 quad straddles two. Each band runs the vertex program again.

A draw with loops in both programs is cut both ways: each slice counts the whole mask and goes in
bands of its own, so it takes more jobs than its time needs. The [cap](#loop-budget) counts them.
Its bands hold P and its slices P / 2, or J with an unknown bound. P is larger there, as each part
runs loops of the others again.

A run of sub-draws that would band draws its parts alone, each banded on its own.

The job keeps the sum of its operations' charges, the fragment code outside the loops from B / 8
(`SGX535_LOOP_SUMMED`) and always for an unrolled program. The fragment loops of a draw with an
unknown bound count half their price, the time they take. An operation that would take the sum past
J, or past P when all its loops have known bounds, starts another job first (the sum resets as the
frame closes). So small draws with short loops share a job.

An operation whose loops of known bounds charge more than P / 4 waits, when it starts another job,
until the submitted frames have ended (`poulsback_ws_render_idle`). The GPU runs jobs in the order
of their submission, so another program's picture waits for all that are submitted before its own:
beside a long draw for one of its parts, not for one in each of the frame slots. The first job of a
frame does not wait, so short frames with loops follow each other as others do, and neither do small
draws that only together pass P: the wait would idle the CPU while the GPU draws them. On a GMA 500
a further job costs 0.5 to 0.8 ms on a target without depth; with a depth buffer it also stores and
loads the depth of the whole target.

A loop of an unknown bound is charged its whole cap, though few such loops reach it. So its parts
are large and nothing waits between them: a draw of a short program without texture reads in its
loop is one job or a few, whatever its size, and small ones share one. A vertex loop's slices are
smaller than a fragment loop's bands: its cap lets it run longer, up to 2.4 s.

A run of sub-draws is charged once, as one operation; the unindexed lists of open calls,
which need no run, go alone where the code outside the loops is charged. The sub-draws of a
fragment program with loops, or of an unrolled one, never merge into one run.

Below B / 8 the code outside the loops stays out of the sum: N is the mask's pixels for every
operation, so summing it would split ordinary frames of many small draws at every few dozen
draws; many such operations of one job could only be summed with their coverage, the same
open gap as overdraw (below).

### Splits and depth precision

The colour a split stores and loads again is exact. A depth or stencil
attachment is exact only through the engine's scratch:

- The split job stores the depth there as F32Z and the next job loads it back.
- The chain's last job stores it to the attachment again, unless it ends at a swap that
  [discards the window's depth](../mesa/frames.md#discarded-window-depth).
- The attachment's own D24S8 store, by contrast, rounds it.

So a frame with a depth buffer splits through the scratch when the engine makes
it (`poulsback_engine_split_ready`). The scratch size is the attachment's depth
plane in F32Z, doubled with a stencil plane, at most the DEPTH class's 20 MiB
BO: a 1536 x 1536 or 1920 x 1200 frame with a stencil plane splits exactly.

A larger frame (about 1620 x 1620 and more with a stencil plane, up to the
2048 x 2048 frame's 32 MiB) still splits at the loop budget, through the
attachment's own store: its depth is rounded to 24 bits once per split. That
rounding is taken instead of a job past the GPU timeout.

Partial renders after a parameter-buffer overflow inside a job still store the
attachment's own format ([partial renders](../kernel/engine.md#out-of-memory-and-partial-renders)).

### Open: overdraw inside one draw

N counts each pixel once. A draw, however, shades a pixel once per layer
wherever hidden-surface removal cannot drop a layer (blending, discard, no depth
write). So L such layers of a part's loops take L x 0.125 s, 2 s from 16 layers on. The larger parts
get there sooner: from 4 layers on where both programs have loops of known bounds, and from 2 on
where the smallest part takes all that its cap allows, or where loops of an unknown bound with
texture reads run to theirs.

The layers need the draw's geometry, which the context does not have (vertex
shading is on the GPU). Counting primitives instead would double the price of a
plain rectangle, which is two triangles.

Triangles of a few pixels shade the rest of their 2 x 2 quads too, which N does not count either.

The same gap holds across draws: operations whose code outside the loops stays below B / 8
are not summed into their job (above), so many of them in one job can together pass the
timeout. A sound sum needs each operation's coverage, which the context does not have either.

### Mip-filtered padded volume reads

A mip-filtered padded volume's read is charged at its own rate. Its draw costs the mask's
pixels times the bound program's instructions (each
face's for a polygon pair) times 11/4 in the job's sum.

A draw whose charge with its own loops' time passes B is refused by name ("a mip-filtered padded
volume draw estimated past one draw's budget"). There the vertex program's loops count as 0.25 s at
most and the fragment program's as 0.5 s, though the smallest parts may take longer. A draw that
goes in bands is charged for its highest band, before the first is drawn. So the read alone never
passes B there; beside long loops it can. A mipmap pass goes in no bands: it is refused past 162,277
pixels at the largest 803 instructions.

The 11/4 is R over the read's measured rate: 1.76e8 to 1.94e8
instance-instructions/s on GMA 500, 2.47 to 2.72 times R's time.

Limits of this charge:

- The whole job time is charged to the read.
- Assumed: the program that ran had the host-compiled form's instruction count.
- The smp3d taps (16 a pixel) are not in the charge apart from that rate.

The same gaps stay open:

- the overdraw above (blended slice stacks, the usual 3D-texture draw, shade L
  layers, so three at B pass 2 s);
- code outside the loops below B / 8 is not summed into its job, so many such operations of
  one job can together pass 2 s (the overdraw class above);
- code outside the loops is charged at R, though a texture read that misses the cache, or an
  emulated one, runs slower (only a mip-filtered padded volume's read is charged its own rate). So
  a loop's reads lose their weight when the loop is unrolled.
