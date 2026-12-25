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
- [Native 3D](../../hardware/3d.md#task-images-and-launch-contracts) owns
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

### Operations and numerical scope

The table lists what each path can construct and how far that construction is
integrated today.

| Path | Implemented construction | Current integration boundary |
| --- | --- | --- |
| Vertex backend | Float ALU, reciprocal/root/log/exp, comparisons, Boolean logic and selects; loops, indexed arrays, scratch memory and texture reads; direct attributes and CB0 constants | GPU execution for accepted triangle, line and point draws; a named refusal skips the draw. |
| Fragment backend | Float ALU, comparisons/selects, derivatives, uniform flow and isolated varying loops, texture operations, colour/depth/discard outputs and epilogues | GPU draws admit the backend's programs with the bounded samplers, varyings and output state in [Graphics](../mesa/draw-state.md#fragment-state-and-blits). Library features beyond those are not screen capabilities. |
| Fixed window programs | Four fixed sequences: a solid fill and three colour forms (below) | Built by the raster for its window meshes; no NIR reaches them. |
| Instruction/PDS codecs | Typed fields, checked register/code spans and deterministic word emission | Codecs neither allocate resources nor submit GPU work. |

Some published screen capabilities name operations that still refuse at draw
time. [Screen admission](../mesa/index.md#screen-admission) describes the
executable subset. [Component limits](../../using/limits.md) own API coverage.

A finite rendered shader does not qualify all NaNs, signed zeros, denormals,
precision modes or instruction combinations.

## Fixed window programs

The raster builds its window-mesh fragment programs without a compiler.
`src/raster/sgx535_window_programs.c` encodes four fixed instruction sequences
with `sgx535_use_encode`. Their C structures are internal interfaces; the kernel
receives BOs and register entries.

| Program | Contract |
| --- | --- |
| Solid | Four uniform words in SA 1..4 (SA0 reserved), which its callers keep in [0, 1] (the GL clears clamp on the CPU), packed by two two-byte packs without a clamp; no INPUT. |
| Colour, primary family | COLOR0 in PRIMARY 2/1/0/3, clamped and packed. |
| Colour, F32 family | COLOR0 in PRIMARY 0/1/2/3, clamped and packed. |
| Varying packet | PRIMARY 2/1/0/3 packed without a clamp. |
| Code-bank/PDS link | Full code extent inside a 512-KiB bank; code start, task entry and last byte lie in one 32-KiB block, with the entry 16-byte aligned. |

The request carries no program. The mesh's no-input interpolation selects
the solid program; otherwise the io family the mesh is built for (primary
colour or generic F32) selects the colour program (`sgx535_mesh.h`).

`tests/unit/test_sgx535_window_programs.c` pins the words, register counts and
uniform bitmap of every program as literals. It also pins the ordered objects
built around them.

### Bounded fragment transport

`sgx535_fragment_instruction` (`src/compiler/sgx535_fragment.h`) is a scalar
node record whose sources refer to earlier nodes; unused fields are zero.
Nothing builds, reads or compiles it: the driver uses only the header's limits.

The colour programs clamp each channel with MAX(+0) and MIN(+1) and pack scaled
bytes 2/1/0/3 of output 0. The numerical conversion, rounding, nonfinite
behaviour and PBE delivery stay unqualified.

The solid program maps logical uniform `i` to SA(`i+1`), reserving SA0. It packs
them as the fragment epilogue packs an F32 colour (G, R into bytes 1, 2; B, A
into bytes 0, 3), two instructions per pixel.

### Uniform layouts

These rules govern how NIR adapters address uniforms:

- NIR adapters take explicit DWORD or vec4-slot units.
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

The driver caps the number of loop rounds a shader may run per draw and adds
up loop work per frame job. This section gives the cap formula, how rounds are
counted, how a frame is split across jobs, and the gaps that remain open.

### The per-draw cap

A loop program reads its round cap from one SA word the draw supplies
(`SGX535_FS_CONSTANT_LOOP_CAP` or `SGX535_VERTEX_LOOP_CAP`).

The draw computes the cap from the charged instruction cost K of the loop
bodies. A fragment loop's local-memory instructions that wait for memory (`ldld`, `stld`, `idf`,
`wdf`) count four times each (`LOCAL_WEIGHT` in `fs_emit.c`; their latency is not measured), a
vertex loop's once. Vertex draws use the largest cost among their linked variants. Every
cycle passes a loop's counter, so between two counts an instance runs each
instruction at most once.

For N instances (the pixels of the draw's mask: the viewport and the scissor inside the
target, which the hardware's mask cuts; the call's vertices) the cap is
`clamp(floor(B * R / (N' *
K)), 0, 65536)` rounds with N' = max(N, N_occ) (`sgx535_loop_budget.h`), where:

| Symbol | Value |
| --- | --- |
| R | 4.778e8 instance-instructions/s, the lower rate of two GMA 500 machines (`gfx.sgx.usse-inst-rate` in [Device metrics](../../development/device-metrics.md)) |
| B | 0.75 s per draw |
| N_occ | 16 instances (`SGX535_LOOP_N_OCC`) |

R holds for a full USE. A draw of few instances leaves it mostly idle, and each instance runs
each round slower. The slowdown falls steeply from one instance to a few and levels off near
twice R's time from 16 instances (`gfx.sgx.loop-occupancy-alu` and `-tex` in [Device
metrics](../../development/device-metrics.md)); at 4 it is well past that.

Counting at least 16 instances keeps a small draw's capped loops within about twice B, under
the job timeout. 8 instances were not measured.

With these values a 15-instruction loop on 250 x 250 pixels gets a cap of 382
rounds, and two full-cap draws stay under the 2 s job timeout.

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
- A job is charged one pass of the loops more than the cap (`sgx535_loop_cost`).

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

Two gaps remain:

- A fragment value that a round computes anew and does not hand on is undefined behind a loop that
  was entered with the cap used up: by an earlier or an outer loop, or at a cap of 0 any loop.
- A vertex program copies the values the code behind a loop reads on the way through the top or an
  exit, and the cap's way out passes no such copy. When the cap ends its loop, a value read behind
  it can be undefined or of another round, with one exit too.

### Known bounds

After unrolling, the NIR loop analysis of each remaining loop (`nir_loop_trips.h`) exports the
tops it needs into the program's IR (`sgx535_loop_trips`, beside its LOOP_CAP constant). A program
of more than 16 loops (`SGX535_LOOP_TRIPS`) has no known bound. In any other, a loop has one when:

- its counter starts at an integer constant and adds an integer constant each round, with no
  `continue` that could skip the add (a phi, or a register where an adapter's NIR is out of SSA:
  the vertex adapter's, and the fragment adapter's outer-guard path);
- one break at its top level compares the counter (or the counter plus a constant) against any
  32-bit float constant or a direct float or integer uniform dword;
- its body's loops are known too.

Sequential loops add. For each loop:

- A loop of n rounds whose break is its first statement passes n + 1 tops and enters its inner
  loops n times (so nested loops of a and b rounds pass a + 1 + a x (b + 1) tops).
- A loop whose break comes later in its body may enter them in its last round too, so it counts
  (n + 1) x (1 + its inner loops' tops).
- A loop with several breaks, or inner loops inside an `if`, is counted as if every round ran
  them all: the count can only be too high, so a known bound may report a draw the cap did not
  cut, never miss one.
- Anything else (a counter with another update, a limit computed in the shader, an indirect
  uniform) makes the whole program's bound unknown.

At each draw the context evaluates the tops from the bound uniform values (`sgx535_loop_tops`;
a limit no float compare reaches, or past 2^24 rounds, counts as endless).

### Truncation reports

A draw whose loops the cap cuts short is reported: the counter `loop_truncated`
([metrics](../../development/diagnostics.md#run-metrics)) counts it, and the first report of
each program writes one line to stderr naming it (stage, NIR name and source hash; the first 32
programs of the process, later ones only count). The report does not change the draw. Some
programs stay silent (below).

- A known bound counts once per GPU operation and stage, before its job runs: the context
  compares its tops with the operation's cap (`loop_report`). A draw in bands or index slices is
  several operations.
- An unknown fragment bound in uniform flow counts once per program and frame, after the frame's
  jobs end. The program keeps its round count to the end, and when it passed the cap (rounds > C,
  which holds exactly when the cap ended a loop) stores it with one absolute `stad` to the draw's
  witness dword (`SGX535_FS_CONSTANT_WITNESS`). Every instance stores to the same address.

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
  temporary, SA word and six words would push past a compiler limit (it compiles as it would
  without the witness). The store and its fence in per-pixel flow, where instances branch apart,
  are not measured. Both count in `loop_unwitnessed`.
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

- its vertex invocations (its slice of the call's indices, twice for a polygon pair), each
  its loops at the call's cap plus the code outside them;
- its fragment loops at their cap (`sgx535_loop_cost`, N the mask's pixels; twice them for a
  pair, whose faces each cap their loops at that N, so both together stay within B);
- its fragment code outside the loops, N times its instructions (each face's for a pair); a
  program unrolled to its loops' static bound is all such code and has no cap.

The loops stay within B by their cap, but for the round past it (`sgx535_loop_cost`), which
nested loops at a small cap make large.

A vertex cap counts the call's invocations as the hardware draws them, as lists
(`list_vertices`: a strip or fan of n vertices runs 3 (n - 2)).

An operation whose vertex code outside the loops, with its loops' charge past B, passes B / 8
(`SGX535_LOOP_VERTEX`) draws its indices in smaller slices, down to one primitive. One primitive
still past it is refused by name ("a primitive's vertex code past one draw's budget").

An operation whose fragment code outside the loops, with its loops' charge past B, passes B / 4
(`SGX535_LOOP_BAND`) draws in bands of its mask's rows (`gpu_banded`; even rows at multiples of
the band height, so no 2 x 2 quad straddles two), each an operation of its own whose fewer
pixels also raise its loops' cap; the bands together shade each pixel once, as one operation
would.

A run of sub-draws that would band draws its parts alone, each banded on its own.

So no operation passes 2.375 B (1.8 s at R): each stage's loops B, the fragment code and loop
excess B / 4, the vertex code and loop excess B / 8.

A polygon pair's faces each cap their loops at twice the mask's pixels, so a pair's loops get
half the rounds of the same draw unpaired.

The job keeps the sum of its operations' charges, the fragment code outside the loops from
B / 8 (`SGX535_LOOP_SUMMED`) and always for an unrolled program. An operation that would take
the sum past `SGX535_LOOP_JOB` (1.0 s) starts another job first (the sum resets as the frame
closes). A run of sub-draws is charged once, as one operation; the unindexed lists of open calls,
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
- The chain's last job stores it to the attachment again.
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
write). So L such layers run up to L x B (past 2 s from 3 layers).

The layers need the draw's geometry, which the context does not have (vertex
shading is on the GPU). Counting primitives instead would halve the cap of a
plain rectangle, which is two triangles.

The same gap holds across draws: operations whose code outside the loops stays below B / 8
are not summed into their job (above), so many of them in one job can together pass the
timeout. A sound sum needs each operation's coverage, which the context does not have either.

### Mip-filtered padded volume reads

A mip-filtered padded volume's read is charged at its own rate. Its draw costs the mask's
pixels times the bound program's instructions (each
face's for a polygon pair) times 11/4 in the job's sum.

A draw whose charge with its own loops' cost passes B is refused by name on
every attempt and mipmap pass ("a mip-filtered padded volume draw estimated past
one draw's budget"). That happens past 162,277 pixels at its largest 803
instructions.

The 11/4 is R over the read's measured rate: 1.76e8 to 1.94e8
instance-instructions/s on GMA 500, 2.47 to 2.72 times R's time.

Limits of this charge:

- The whole job time is charged to the read.
- Assumed: the program that ran had the host-compiled form's instruction count.
- The smp3d taps (16 a pixel) are not in the charge apart from that rate.

The same gaps stay open:

- the overdraw above (blended slice stacks, the usual 3D-texture draw, shade L
  layers, so three at B pass 2 s);
- a read's draw is refused, not banded, past B;
- code outside the loops below B / 8 is not summed into its job, so many such operations of
  one job can together pass 2 s (the overdraw class above);
- code outside the loops is charged at R, though an emulated texture read runs slower (only a
  mip-filtered padded volume's read is charged its own rate).
