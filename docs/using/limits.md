# Support limits

Use the component guide that owns the operation you are trying to run. A graphics context, a
decoded surface and a displayed frame establish different things about the stack.

## Hardware and API scope

The kernel matches Intel GMA 500 (Poulsbo) and GMA 600 (Oak Trail and Tunnel Creek)
devices from the [platform profiles](../hardware/platforms.md#graphics-identity). A matching PCI ID is a starting
point. The core revision, board wiring and boot configuration still govern admission and
which outputs have been exercised. Compare your board with [Devices](../devices/index.md).
Cedar Trail (GMA 3600/3650) has [a section of its own](#cedar-trail).

Tunnel Creek is experimental: one board with Linux 6.1 has run the driver. It has no system sleep or
hibernation, backlight control or plane rotation: X's turn by 180 degrees goes through a
copy, which was not tried on this board. HDMI works through an SDVO receiver. A monitor that comes or
goes is noticed within 10 seconds; one exchanged for another faster than that, only when a program asks
(`xrandr`). Without an EDID X offers at most 1024x768. The monitor may also be connected after the
start; the text console then stays at 1024x768 until the next start with it. 1080p video plays at 30 fps
through the overlay plane; where the 3D engine draws it on a full 1920x1080 screen, it stays below that
([details](../hardware/platforms.md#tunnel-creek)).

Mesa exposes OpenGL 2.1 compatibility and OpenGL ES 2.0 contexts, with OpenGL ES-CM 1.1
through the fixed-function state tracker. OpenGL 3.0 and Vulkan are outside this driver.
See the [graphics admission guide](../internals/mesa/index.md#screen-admission) for compiler and draw
limits.

OpenGL ES 2.0 does not list `GL_OES_vertex_half_float`, though the driver draws from half-float
vertices, as desktop OpenGL's `GL_ARB_half_float_vertex` says. GTK 4 draws its windows with OpenGL
ES where the name is listed and on the processor where it is not, and its programs start sooner with
their own drawing. The driconf option `mesa_extension_override` with the value
`+GL_OES_vertex_half_float` lists it.

Poulsback has not gone through the Khronos conformance process. The version numbers name the API
level that Mesa exposes, not a certified implementation.

A viewport may lie anywhere, also where the hardware holds no vertex (outside the pixels -1024 to
3071 of the target). A draw whose vertex program has no room for the four instructions that such a
viewport adds is skipped (`a viewport past the vertex range`).

A render target (a texture or renderbuffer) can be up to 2048 pixels on each axis. With a 2D core a
window that spans monitors draws up to 4064 pixels wide and 4095 high, with at most 16 MiB in its
colour buffer (4064 × 1032, or 2560 × 1638; a larger one gets no back buffer).

The viewport of such a window's scene stays within 2048 columns and rows, as GL's maximum viewport:
a fullscreen application wider than 2048 draws its scene into 2048 columns and clears the rest.
Full width is not supported yet. The output's scanout extent has separate limits.

A compositing manager that draws with OpenGL on X11 is such an application: its window spans the
whole desktop. With outputs side by side past 2048 columns it squeezes every output's picture into
the first 2048 and clears the rest. Turn its OpenGL compositing off, or place the outputs so that the
desktop stays within 2048 columns and rows.

In such a window these operations are refused, counted and named on stderr instead of drawing
wrong pixels; the rest of the frame draws:

| Operation in a window over 2048 | Refusal |
| --- | --- |
| A depth or stencil test or write over pixels drawn at another stage origin since the last whole depth or stencil clear (views more than about 2048 apart that overlap) | `depth drawn at an overlapping wide stage` |
| The same over pixels whose depth left with a replaced stage plane (more than four origins drawn since a whole clear), or over any pixel of a window depth another context drew or cleared since this context last did, or that this context drew before it bound another wide window's depth (until a whole depth or stencil clear) | `depth drawn at a wide stage origin no longer held` |
| A scissored depth or stencil clear wider than one stage (a masked colour clear is drawn as Mesa's clear quad; the colour refusal guards a masked clear call Mesa does not make) | `a masked colour clear across the wide stage`, `a part depth or stencil clear across the wide stage` |
| A draw over the whole window's viewport that is not one filled rectangle with linear attributes under a pass-through program whose other outputs are linear in its inputs, or whose vertex colour varies outside 0 to 1 or, flat-shaded, varies at all (the `GALLIUM_HUD` overlay; Mesa's own quads, blits and clears draw) | `a draw past the wide stage` |
| A draw under `glDrawBuffer(GL_FRONT_AND_BACK)` that writes depth or stencil | `a depth or stencil write into two colour targets` |
| `glReadPixels`, `glBlitFramebuffer` or `glCopyPixels` of the window's depth or stencil | `a map of a wide window's depth` |
| Any draw or clear into an imported buffer over 2048 whose rows the 2D core cannot move (past 16256 bytes), or into any such window on a GPU without a 2D core | `a drawable over 2048 pixels` |

Mesa keeps linked GLSL programs on disk between runs, in `~/.cache/mesa_shader_cache` (under
`$XDG_CACHE_HOME`, if set). The GPU code made from them is not kept: every process start compiles
it again, and so does the first draw under a new combination of state, which can still cause a short
stutter. An update of the driver starts the cache afresh; the old files stay until the cache
reaches its size limit, 1 GB by default. It is safe to delete the directory while no OpenGL program
runs.

These Mesa variables change it: `MESA_SHADER_CACHE_DISABLE=true` turns it off,
`MESA_SHADER_CACHE_MAX_SIZE` sets the limit (`64M`) and `MESA_SHADER_CACHE_DIR` the place.

A program taken from the cache has an empty info log: compiler and linker warnings appear only when
it is first built.

Smooth lines and polygons (`GL_LINE_SMOOTH`, `GL_POLYGON_SMOOTH`) are drawn aliased: the hardware has
no coverage for them, and the driver draws their pixels without the smoothed edge. A smooth line has
the width asked for, 1 to 16 whole pixels like an aliased one.

Smooth points (`GL_POINT_SMOOTH`) of 1 to 16 pixels are round, with a soft edge under blending. They
are squares without it where a program has a derivative beside a loop that each pixel leaves by
itself, reads ten varyings, needs almost every temporary or is drawn only by a variant for its
uniforms' values, and always as the corners of a polygon in mode `GL_POINT`. Each `glBegin(GL_POINTS)`
is a draw of its own under `GL_POINT_SMOOTH`: many short ones take more processor time than aliased
points, which are joined.

While `GL_VERTEX_PROGRAM_POINT_SIZE` is on, points drawn without a vertex program are one pixel large
instead of the size from `glPointSize`. Turn it off for such draws.

Under a viewport smaller than the window or framebuffer, wide points and lines are drawn past the
viewport's edge as OpenGL has it. The viewport's edge cuts their width in these cases only: the wide
outlines and points of the polygon modes `GL_LINE` and `GL_POINT`, a window wider or higher than 2048
pixels, and a vertex program without room for four more constants and instructions. Points and lines
whose centre lies outside the viewport may then show inside it. OpenGL ES 2.0 cuts them there by its
own rules.

In polygon mode `GL_LINE`, an edge flag turned off (`glEdgeFlag(GL_FALSE)`) is exact while the
primitive lies inside the view volume. When the view volume clips the primitive, the hidden edge
can move.

On the near plane (measured on one GMA 500 board, one edge cut) the edge the clip creates is drawn,
the edge that should be hidden is drawn and its neighbour is not. Other planes and primitives with
two edges cut were not measured. The clip happens on the GPU after the vertex program, so the driver
cannot detect it.

An occlusion query also counts the pixels that a fragment program discards. On SGX545, for draws
with a program that discards, tests alpha or writes the depth:

- where primitives of one draw overlap, the count can differ from the pixels that pass;
- where a failed stencil or depth test changes the stencil, the count also has the pixels that fail
  the stencil test. A draw with a visible pixel does not count 0 for this;
- where the program writes the depth, the count has the pixels that fail the depth test, too.

In a frame that holds such draws the count of any other draw can also come out too large on SGX545,
even above the number of its pixels. The cause is not known. No count was too small, and the
pictures were right.

A GLSL program fails its link only for a resource limit: more instructions, uniform words, varyings
or vertex outputs than the GPU has, more constants or temporaries in a vertex program, more values
carried across branches and loops in a fragment program, or no memory. The other temporaries of a
fragment program are treated as described below. The link's info log names it ("poulsback: fragment
program cannot run on the GPU: instructions").

A program with a construct the GPU path does not run links, and its draws are skipped, each named in
the log, so that an application which ends on a failed link (glamor) keeps running. With
`GL_DEBUG_OUTPUT` on, the application gets the reason as a
[debug message](../development/diagnostics.md) too.

Some state of OpenGL 2.1 has no GPU path either. The draws in this table are skipped and named in
the same way, not drawn differently; the lines that are drawn with another stipple than OpenGL's
come after it. The table has the common cases; the guide lists every refusal of
[polygon modes](../internals/mesa/draw-state.md#refusals) and
[stippled lines](../internals/mesa/draw-state.md#line-stipple), and describes those of
[vertex texture reads](../internals/mesa/resources.md#vertex-texture-reads):

| State | Draws that are skipped |
| --- | --- |
| `GL_LINE_STIPPLE` | Polygons in polygon mode `GL_LINE`. Lines whose vertex shader computes the position other than as a matrix times an attribute, and lines whose fragment shader reads all ten varyings or is drawn only with the values of its uniforms compiled in. |
| Polygon mode `GL_LINE` or `GL_POINT` | With user clip planes. `GL_POINT` also with edge flags given per vertex on separate triangles, quads and polygons, with a point size written by the program and with point sprite coordinates. |
| Different polygon modes for front and back faces, neither culled | As above for each face's mode, and with polygon stipple where one of them is `GL_FILL`. |
| A stencil write under a viewport or scissor smaller than the target | With a fragment program so long, or with so many constants or temporaries, that the driver's stencil workaround finds no room beside it. |
| Point sprites under a stencil write into a part of the target, or under an alpha test, with a texture coordinate that the sprite replaces | With a fragment program that has an `if` around its loops, taken for some of the pixels only. |
| A stencil write together with a blend or logic op that reads the target | Over the whole target, on SGX545 also under a smaller viewport or scissor, with a fragment program whose loops run a different number of times for each pixel and which neither discards nor writes depth, and without an alpha test. |
| User clip planes, or a point size written by the program, on GMA 600 | When a vertex then takes more than 44 words: 4 for its position, 4 for each varying of three or four components, 1 for each plane and 1 for the point size. Ten such varyings alone take 44. |
| User clip planes on SGX545 | With ten varyings, or with nine and more than four planes. Two texture coordinates that share a varying can count as two. |
| `GL_FLAT` on SGX545 | With two-sided colours and a secondary colour together: lighting under `GL_LIGHT_MODEL_TWO_SIDE` with `GL_SEPARATE_SPECULAR_COLOR` or `GL_COLOR_SUM`, or a shader that reads `gl_Color` and `gl_SecondaryColor` under `GL_VERTEX_PROGRAM_TWO_SIDE`. The GPU has two flat colours. Also triangles and lines whose fragment shader reads `gl_PointCoord`, which has a value in points only, beside such a colour. |
| Textures in a vertex shader | sRGB cube maps and 3D textures under a linear filter; 1D and 2D textures with many mipmap levels that are sRGB or have a side that is not a power of two, under `GL_LINEAR_MIPMAP_NEAREST` or `GL_LINEAR_MIPMAP_LINEAR`, when a program reads more of them than it has room for (it has room for one sRGB texture with a side of 2048, for two with a side of 64, or for three others with a side of 60); and most reads that [a fragment shader is refused](#texture-forms-not-supported-yet). |

With flat shading, a primitive that is cut at the edge of the view has interpolated colours instead
of flat ones when the colours depend on an input that the position uses too, as under a positional
light, and the vertex program does not fit twice. So does a `GL_POLYGON` of more than 21,847 corners
whose front and back faces have different polygon modes, neither of them culled
([details](../internals/mesa/draw-state.md#constants-flat-shading-and-ownership)).

On SGX545 a varying that has one value on the whole triangle, as one that only hands a uniform on, can
be a tiny bit off in the fragment shader. A shader that compares it with `==`, or compares
`floor(v + 0.5)` with a whole number, then takes the wrong branch in some pixels. `int(v + 0.5)` is
right, and so is the uniform itself
([details](../internals/mesa/draw-state.md#constants-flat-shading-and-ownership)).

Some stippled lines are drawn, but the pattern is not where OpenGL has it
([details](../internals/mesa/draw-state.md#where-the-count-differs-from-gls)):

- In a display list, a line strip beside other lines, or a line loop that comes after them: the
  pattern starts again at every vertex.
- A strip or loop between `glBegin` and `glEnd` with very many vertices, or in whose middle an
  attribute (a texture coordinate, for example) is given for the first time: the pattern starts
  again where Mesa divides it.
- With user clip planes: the pattern also counts the part of a line that they cut away.

A program that takes derivatives (`dFdx`, `dFdy`, `fwidth`) draws into every target and in every
state and may read every kind of texture. Where its registers do not suffice, it keeps values in
memory; a draw for which that is not enough is skipped. Not every loop may stand beside them. The
[compiler's guide](../internals/compiler/fragment.md#native-derivatives) lists what the program may hold.

A program with a derivative inside a loop that each pixel leaves by itself, or beside one, draws only
by a variant for the values of its whole-number and boolean uniforms: one in which the loop has a
known number of rounds. With polygon stipple, line stipple or point sprite coordinates it is not
drawn.

Such a variant is made when its combination of values is first drawn, within a
[budget](../internals/mesa/draw-state.md#programs-refused-at-their-creation), and a draw that comes
when the budget is spent is skipped. An application that draws every frame shows the picture later;
one that draws it once only never does:

- More than 16 new combinations in one frame, in all programs of this kind together and beside the
  first of each: those after the 16th are missing in that frame. One that cannot be drawn at all
  counts as four.
- More than eight combinations of one program that come back in turn, in one frame or over several:
  after 16 compiles the program has one more every 64 frames, and until then draws only the eight
  that it keeps.

Textures with mipmap levels whose sides are not powers of two take three constant words a level
where the shader has to pick the level itself. A
fragment program that reads more of them than fit is skipped and named (`constants`): five of 100 x
100 pixels fit, or three of 1000 x 1000.

An application that links a GLSL program after `glTransformFeedbackVaryings`, although the driver
does not offer transform feedback, loses its GL context for good: the link succeeds, but nothing is
drawn from then on, and the next read answers `GL_OUT_OF_MEMORY`.

An image of an imported R8, RG8 or 16-bit RGB dma-buf is sampled only: draws into it and clears of
it are skipped. The same holds for a 32-bit RGB one of up to 2048 pixels a side whose rows are
longer than its width needs (padded to 32 pixels)
([plain 2D images](../internals/mesa/resources.md#plain-2d-images)).

KDE Plasma's pie charts (KQuickCharts) run a loop over their segments. With a viewport of 1024 x 600
pixels, pies of up to 39 segments draw whole, and a smaller viewport allows more (computed from the
program's length). A pie with more passes its [loop cap](#loop-caps): the segments left over are
missing. A pie costs about 105
instructions a pixel for each segment up to 16, about 153 beyond.

A browser that clips a moving layer to boxes with round corners runs about 200 instructions a pixel
for each box around the layer, in the variant made for that number of boxes. With one box such a
draw over a whole 1024 x 600 screen takes about 0.3 s of the GPU's time (computed from its rate, not
measured), one over 300 x 200 pixels about 0.03 s; each further box adds as much. The program itself
draws where no variant does: eight boxes or more, six or seven with a texture that the shader
filters or whose coordinate it maps (and from then on that number with any texture), more than four
different numbers at once, or the first frame of any number but the program's first. It runs about
294 instructions a pixel for each box, so a draw with eight boxes over the whole screen can take
some seconds. It is drawn in parts, and every box clips on up to about 1.2 million pixels (computed),
more than 1366 x 768; on a larger area the last of the boxes do not.

A draw from a buffer that another thread of the program has mapped waits for the unmap, up to 2 s.
If the buffer is still mapped then, or the drawing thread itself has it mapped, the program can lose
its GL context for good: its later drawing fails until it is started again. A buffer copy
(`glCopyBufferSubData`) waits in the same way; if the buffer stays mapped, the copy is skipped with a
line on stderr and the context goes on.

A fragment program with more than 64 live scalar temporaries (16 vec4 values) runs with some of
them kept in memory. A value read once costs seven instructions, the waits for the memory among
them, and each further read three. At about 200 values, or 150 that are read several
times, the program gets too long and its draws are skipped as below. With branches or loops on
per-pixel values that the compiler does not turn into selects it cannot do that: past the register
budget it still links or loads, but its draws are skipped, each named in the log.

OpenGL reports eight textures for a fragment program. A GLSL program with up to sixteen links and
draws all the same, but a program with more than about ten can take several times as long a pixel
as one with eight. An ARB fragment program has eight.

A vertex program has no spill. With more than 64 live scalar temporaries (fewer in one with loops) it
does not link. If it reads a texture, or if only the values of its varyings pass the limit, it links,
but its draws are skipped, each named in the log. The same holds for an ARB vertex program near the
192 instructions the driver reports, if most of them are `SLT` or `SGE` of two variables or read
`c[a.x + n]`, or if they read dozens of parameters twice. So are draws with fixed-function lighting
of both sides by more lights than fit: how many do depends on the kinds of the lights, on the
specular exponent and on `GL_COLOR_MATERIAL`.

A frame with more than about 2 s of GPU work on one render target, for example several dozen
full-screen blended draws with long shaders, passes the job timeout.

The driver then stops that application's GPU access (its later calls fail) and resets the GPU core.
Applications with GPU work in flight at that moment, a busy desktop session included, lose their GPU
context too, and applications idle at that moment go on
([isolation between clients](#isolation-between-clients)).

The applications measured so far stay far from the timeout: their longest 3D jobs took less than
about 150 ms.

## Loop caps

The driver draws a long loop in parts that fit the GPU's job timeout
([loop budget](../internals/compiler/index.md#loop-budget)). A shader's loops still run at most a
round cap per draw. A loop that needs more rounds is cut short, and its pixels or vertices are
wrong:

- where the driver knows the rounds, from a constant or a uniform, a draw may take about 10 s of the
  GPU's time by the driver's estimate, which counts every texture read as a slow one. Where the
  vertex and the fragment program both have loops it is less: about 2.4 s for the vertex program's,
  and for the fragment program's the less the longer those are;
- where it does not, 0.75 s, by an estimate without the reads, for each band of rows that a draw
  with a long shader goes in. A loop of known rounds gets at least as many, so a large draw with a
  long shader can take longer than 10 s;
- a few vertices, or two rows of pixels, cannot go in smaller parts: they get about 1.25 s by the
  estimate, and half of it each where the vertex and the fragment program both have loops.

When the driver can tell that it cut a loop, it says so: the `loop_truncated` count in the
[run metrics](../development/diagnostics.md#run-metrics) and one stderr line naming the program.

- Loops whose bound is a constant or a uniform are reported when a draw passes the cap, in
  fragment and vertex programs alike.
- A fragment loop whose bound the driver cannot know is reported after its frame has run, unless
  the program branches per pixel (`loop_unwitnessed` counts those).

    The driver reads these reports when it next looks at finished frames: when the application reads
    pixels back, waits for or flushes its work, or destroys its context. An application that ends
    with a buffer swap and exits without any of those can lose the reports of its last frames.

- A vertex program loop whose bound the driver cannot know runs at most the loop cap without a
  report.
- A loop the cap ends leaves each value as a whole round made it, not always the same round. Where
  no round ran, it is 0 or what it was before the loop. In fragment programs whose bounds are all
  known, and in those that have no registers left for it, a value that each round computes anew is
  undefined where no round ran
  ([counting rounds](../internals/compiler/index.md#counting-rounds)).

## Integers in shaders

A shader computes integers as floats, so they are exact up to 16,777,216 (2^24) and rounded past it.
GLSL 1.20 and GLSL ES 1.00 ask for 16 bits. `glGetShaderPrecisionFormat` answers 24 24 0.

## Comparisons with a NaN

A shader's comparison with a NaN, such as 0.0 / 0.0, does not answer as IEEE 754 says, and the two
kinds of shader differ. OpenGL 2.1 and GLSL 1.20 leave the answer open:

| Comparison of a NaN | `<`, `>` | `<=`, `>=` | `==` | `!=` |
| --- | --- | --- | --- | --- |
| In a vertex shader | false | true | true | false |
| In a fragment shader, with a variable | false | false | true | false |
| In a fragment shader, with a constant | false | false | false | true |

A value compared with itself does answer right: `x != x` is true for a NaN alone, and `x == x` false
for it alone. Mesa may join such a test with another comparison of the same value into one of the
table, so keep it in an `if` of its own. An `if` of a vertex shader may take `>=` with a constant as
false, and the compiler may turn a comparison round and swap what depends on it: do not rely on any
of the table's answers. Two equal infinities compare as equal numbers do, but for `<=` and `>=` in a
fragment shader, which are false.

## Polygon offset

`glPolygonOffset` moves a surface in depth, so that decals and shadows show on the wall they lie on.
On SGX545 the factor counts as OpenGL has it, with its fraction, and every unit moves the surface by
64 steps of a 32-bit float of its depth, which are smaller nearer to 0. On SGX535 the numbers do not
count as OpenGL has them:

- The factor is a whole number from −16 to 15; its fraction is dropped: 1.5 is 1, and 0.5 is 0.
- Every unit moves the surface by one step of the depth buffer. Whole units from −16 to 15 move it
  farther: on a surface with the same depth everywhere by 64 steps more of a 24-bit depth buffer at
  depths from 0.5, and by half as many each time the depth halves below that. On a slanted surface
  the units inside the range do not move every pixel alike, so there a few pixels can move less with
  more units; so can a surface that lies just beyond a depth of 1/2, 1/4 and so on, moved towards the
  eye. With a 24-bit depth buffer two offsets past the range need about 10 units between them to be
  told apart in every pixel of surfaces with the same corners. Measured on GMA 500 and GMA 600, where
  only a steep surface needed as many; no calculation guarantees the number. One unit of a 16-bit
  depth buffer is 256 of those steps.
- An offset reaches farther than its units say, so that a decal can show through an object close
  before it: −600 moves a surface at depths from 0.5 by 1624 steps of a 24-bit depth buffer, not by
  600.
- Units without a factor do not hold in every pixel of a steep surface if what lies on it has corners
  of its own, as a decal smaller than its wall. With a factor of 1 every pixel measured was right, on
  the same two.
- The near plane gives a surface that reaches through it new corners at depth 0. The hardware cuts
  their moved depth to 0, so towards that cut an offset loses the one step of each unit.
- A surface at depth 1 that an offset moves away is compared as lying past 1, where OpenGL cuts it to
  1: against a depth of 1, `GL_LEQUAL` and `GL_EQUAL` do not draw it, and `GL_GREATER` does.

## Depth after a whole-screen swap

OpenGL on X11 (GLX) keeps a window's depth and stencil from one frame to the next. While a window
covers the whole screen, this driver stops writing them to memory once the program has needed
nothing of an earlier frame's depth in 300 frames in a row: each cleared, the whole window or a
rectangle of it, what it then used, as many games do. That saves memory bandwidth. If the program
then uses the depth of an earlier frame after all, also outside that rectangle, **depth can be wrong
until the program's next full redraw**:

- a frame that tests against old depth without a clear finds the farthest depth or an older frame's;
- a test against old stencil finds an undefined value until the program writes stencil again;
- `glReadPixels`, `glCopyPixels` and `glCopyTexImage2D` of depth or stencil return what an older frame
  left.

From that moment on the program's context keeps both at every swap, so it happens at most once in each
context. Windows that do not cover the whole screen, programs on EGL and framebuffer objects are not
affected.

For games on the Quake III engine (`ioquake3` and `openarena`) the driver does not wait for clean
frames, because the engine's tests come out the same whatever an earlier frame left. There only a
read or copy of depth or stencil ends it, so a game whose 2D pictures use a material with
`depthFunc equal`, which OpenArena's do not, or with `deformVertexes` can be wrong in every frame.

The driconf option `poulsback_keep_swapped_depth` turns this off, for one run as an environment
variable (`poulsback_keep_swapped_depth=true program`) or for good in `~/.drirc`:

```xml
<driconf>
  <device driver="poulsback">
    <application name="Program" executable="program">
      <option name="poulsback_keep_swapped_depth" value="true"/>
    </application>
  </device>
</driconf>
```

It goes ahead of `poulsback_drop_swapped_depth`, which has the driver treat another program as it
does the Quake III engine. The conditions are in
[Frames](../internals/mesa/frames.md#glx-swaps-over-the-whole-screen).

## Cedar Trail

Support for the GMA 3600/3650 (Atom N2000/D2000, PowerVR SGX545) is experimental. It has run on two
[Fujitsu STYLISTIC Q552](../devices/tablets/fujitsu-stylistic-q552.md) tablets alone, with Linux 6.1,
one i386 and one amd64, so keep another kernel in the boot menu. The results below are tested by
[poulsback-remote-lab](../devices/index.md#remote-lab). Both tablets have revision 1.0.13 of the GPU;
the driver does not load on another one.
Install the kernel and Mesa packages of one release: an older Mesa does not know this GPU.

- Works there: the panel at 1280x800, its brightness, which the firmware sets, page flips, the cursor,
  the screen's power off and on, and the driver's unload and load.
- Not tested: HDMI and VGA, and how a smaller mode looks when it is scaled to the panel.
- OpenGL 2.1 in windows ran on the amd64 tablet, under Xfce's window manager: gears, Quake and
  OpenArena. Their pictures were looked at, not compared with a reference. Some of what OpenGL allows
  is [not drawn](#what-opengl-skips-on-cedar-trail).
- Video decoding ran on the i386 tablet: H.264 (Baseline, Main and High), VC-1, MPEG-4 and MPEG-2, up
  to 1920x1080, in short clips. H.264 and VC-1 matched a software decoder in every byte. At 1920x1080
  the decoder needed 6.5 ms (MPEG-2) to 13.8 ms (MPEG-4) a picture.
- mpv played H.264, MPEG-2 and VC-1 from 360p to 1080p on the i386 tablet with VA-API and
  `--vo=gpu`, without a dropped picture, and took 42 to 55 % of one processor thread. Through the
  overlay, with `--vo=vaapi`, 720p and 1080p took 25 and 26 %
  ([how](playback.md#least-processor-time-on-x11-the-overlay-straight-from-mpv)). Interlaced MPEG-2
  (576i) played there as 50 pictures a second; its pixels were not compared.
- Two whole sessions of Debian 12 ran on the i386 tablet: Xfce on X.Org, and sway on Wayland with a
  program through Xwayland. Login, windows, OpenGL programs, a film, the text console and back, and
  the logout worked. Under sway the 3D core draws the film instead of the overlay: at 720p and 30 fps
  it dropped about 90 pictures in 35 s.
- Not tested: whole or damaged films, and video decoding on amd64.
- The [Debian 12 amd64 packages](install.md) for Xorg were installed on a tablet as the page says, used
  and removed again: the driver starts by itself, and OpenGL works, in windows and over the whole screen.
  Small i386 programs ran there on the i386 Mesa without packages. The packages for XLibre and for
  Wayland have not been tried on a tablet. The patched `poulsback-xfwm4` exists for i386 alone.
- There is no 2D core. The 3D core or the CPU does its work
  ([which](../architecture/gpu-cores.md#without-a-2d-core)), and an OpenGL window over 2048 pixels wide
  or high is not drawn.
- The outputs are an LVDS panel and one monitor, on VGA or HDMI. DisplayPort and eDP do not work.
  When the firmware lights only such an output, as on a netbook with an eDP panel, the driver does not
  load and the firmware's console stays; `dmesg` says `only DisplayPort or eDP is lit`. When VGA, HDMI
  or an LVDS panel is lit as well, the driver loads and the DisplayPort monitor or eDP panel goes dark.
- A DisplayPort socket can be listed as a `DVI-D` connector. It sends no DisplayPort signal.
- The overlay plane has shown pictures in each of its five YUV formats on the panel of a tablet.
  Other outputs than the panel, and two displays at once, have not been tried. It takes no RGB
  picture and shrinks one to half its width and height at most. Xv uses it through our Xorg
  driver, for pictures made no smaller than half; a smaller one is drawn by the 3D core.
- No suspend and no hibernation: no board has slept with this driver, so it
  [refuses both](#when-suspend-is-refused) and the machine stays on.
- No plane turns its picture. X's turn by 180 degrees (`xrandr --rotate inverted`) goes through a copy
  by the processor, which was not tried there.

[Cedarview](../internals/kernel/display.md#cedarview) has the outputs' limits.

### What OpenGL skips on Cedar Trail

These draws work on the GMA 500 and GMA 600 and are skipped on the GMA 3600/3650. The program gets no
OpenGL error and goes on, with what it draws missing from the picture; each reason is named once in a
[debug message](../development/diagnostics.md).

| Skipped | Named as |
| --- | --- |
| Rendering into a slice of a 3D texture | `a volume's slice` |
| Triangles with a polygon mode other than `GL_FILL` on one face or both, with a fragment program that discards or writes the depth (`gl_FragDepth`), or under an alpha test | `a discard or a written depth with a polygon mode`, `a visibility test on a polygon with one face filled` |
| The same programs, or an alpha test, in filled polygons during an occlusion query, when front and back faces have different stencil references or masks | `a discard with a stencil for each face under an occlusion query` |
| A texture with one or two bytes a texel (such as `GL_ALPHA8`, `GL_RG8` or `GL_RGB565`) and mipmaps, read from a base level above 0 that begins at an address the GPU cannot name; small levels alone can do so | `a texture's image or words` |
| `GL_FLAT` with more than two flat colours | `a third flat colour`: [the cases](#hardware-and-api-scope) |

`glGenerateMipmap` works; the CPU makes the levels.

## Isolation between clients

Any program that can open the render node (`/dev/dri/renderD*`) can submit GPU work, and the
driver checks every request at the ioctl. The sections below describe known limits between clients.

### One client can reset the GPU for all, and stop acceleration until reboot

A client makes the driver reset the GPU core ([recovery](../architecture/lifetime.md#sgx-recovery))
with any of these:

- a 3D or 2D job that runs past the 2 s job timeout (for example a shader program too slow for even
  one band of a frame's tiles to finish in time);
- a GPU access in its own address space that hits no mapping (a BIF fault);
- a `SUBMIT` whose scene cannot be split and runs out of parameter memory: twice on SGX535, once on
  SGX545;
- a scene drawn in parts for which the GPU asks for parameter memory again after the driver ended a part;
- a scene that goes on after it was drawn in 1024 parts, as a command stream without an end does.

A job can be split only when it names a continuation and its depth and stencil bases
([split scenes](../internals/kernel/engine.md#split-scenes)). On SGX545 its depth word also has bit 20
set and rows at least as long as the frame is wide; or the job has no depth word and no base, and
then no draw may need the depth or stencil of an earlier one. Mesa names a
continuation for every frame except a linear target whose row pitch suits neither of the texture
unit's stride reads ([frames](../internals/mesa/frames.md#what-the-writer-builds)) or, on SGX545, a
target in A8 or R8, or when `POULSBACK_NO_CONTINUATION` withholds it in a self-check build.

Only clients idle at the moment of the reset go on.

The others are affected like this:

| Client | What the reset does to it |
| --- | --- |
| The client that caused the reset, and every other client with a job on the GPU at that moment (a display server's 2D blit beside the hung frame, for example) | It loses its GPU access until it opens the device again. |
| A client with a job waiting in the engine | It sees that job fail with `-EIO`, which stops its GL context; a robust context gets the reset notification, any other application has to start again. |
| An X server whose 2D work was caught (on stock XFCE the only GPU user besides the applications) | It runs without acceleration until it restarts. OpenGL applications that still have the GPU go on, and new ones start. If its blit was on the GPU at that moment, a new or resized OpenGL window is copied to the screen by the CPU instead of flipped, also in full screen. |
| A GL compositor (glamor, Wayland) | It loses its context, and its session has to restart, without a reboot. |

Any of these keeps the GPU in [HOLD](../architecture/lifetime.md#sgx-recovery):

- a sixth such loss within 60 s;
- a loss that would hold more than 16 address spaces in the boot's recoveries;
- a recovery that fails;
- an outcome the reset does not cover.

3D and 2D acceleration then stay off for every client until reboot, and system sleep is refused; the
display goes on without acceleration.

Each recovery keeps the memory of the address spaces it held until reboot.

Mesa splits a frame's jobs at the loop budget to stay under the job timeout: a frame of about
1620 x 1620 or more with a stencil plane that splits at the loop budget rounds its depth to 24 bits
at each split
([splits and depth precision](../internals/compiler/index.md#splits-and-depth-precision)).

### A 3D job can read another client's geometry

Every client's address space maps the device's one 32 MiB parameter buffer, whose pages the GPU
hands out again without clearing them. A crafted 3D job can therefore read parameter pages that
another client's scene wrote, its transformed geometry.

The list of the free parameter pages is not shared: each address space has its own, and a job of
another one cannot write to it.

### A 3D job on SGX545 can take over another client's state

The core keeps the state of the last draw from one job to the next. A crafted job that leaves state out
draws with what another client's scene left there: its viewport, clip, output form and the address of
its pixel program. That address leads to the job's own memory, never to the other client's; if the job
has nothing there, it is lost and the driver
[recovers the GPU](../architecture/lifetime.md#sgx-recovery). The driver's own frames
[send all of it](../hardware/3d.md#draws-of-the-sgx545).

### PDS programs are not checked

The kernel writes and checks a client's shader code
([checked code](../internals/kernel/memory.md#checked-code)), but not its PDS programs or the code
bank they select. Whether a client can make the GPU run code it did not write this way is not
measured. A GPU write into shader code is stopped only by the page's read-only bit, whose effect is
not measured either.

## Sleep and hibernation

The driver supports suspend to RAM (S3) and hibernation (suspend to disk) on the same
[machines](../internals/kernel/execution.md#accepted-machines-and-states).

On Oak Trail both are enabled on every board whose power ports the driver could read and check at
load and whose graphics memory is laid out as on the Q550, and suspend is qualified only on the
[Fujitsu STYLISTIC Q550](../devices/tablets/fujitsu-stylistic-q550.md#sleep-and-power)
([what to report](troubleshooting.md#system-sleep-on-oak-trail)).

Hibernation is verified on the four machines in the [device pages](../devices/index.md). On the Q550
set `HibernateMode=shutdown`: its firmware changes the memory map on a wake from S4, and Linux then
refuses the image.

### What hibernation needs

Hibernation writes memory to swap and powers the machine off. The packages do not set it up,
because that means changing the disk layout or the boot entry. It needs:

- A swap partition or swap file with free room for the memory in use. Swap as large as RAM and
  mostly unused is enough. zram swap does not count.
- A resume device the initramfs knows. Debian's initramfs-tools picks a swap partition it finds
  when the initramfs is built. With more than one, name the right one in
  `/etc/initramfs-tools/conf.d/resume` (`RESUME=UUID=<swap partition>`), followed by:

    ```sh
    sudo update-initramfs -u -k all
    ```

    With dracut, or for a swap file, add `resume=UUID=<...>` (and for a file `resume_offset=<...>`)
    to the kernel command line yourself.

- The same kernel at the next boot. Choose it in the boot menu if it is not the default entry.
  Another kernel with hibernation may load the image too, but that is not tested.

Hibernation then works, and desktops offer it:

```sh
systemctl hibernate
```

A lit HDMI output on Oak Trail refuses hibernation as it refuses suspend: turn it off first.

On Oak Trail the GPU powers down after a second without work. While a CPU is offline it stays
powered instead, because the Q550 hangs otherwise ([why](../internals/kernel/engine.md#cpu-hotplug)).
If you turn SMT off for good (TLP's `SMT` setting, powertop, or
`echo off > /sys/devices/system/cpu/smt/control`), the GPU never powers down and idle power use
is higher. The same holds for booting with `nosmt` or `maxcpus=`.

The kernel log says which applies:

```sh
journalctl -k | grep 'idle power-down held'
```

On a critical battery UPower uses hybrid sleep or hibernation when the system offers it, and
otherwise powers the machine off. The system offers it from the swap space alone: it does not
know that the resume device is missing, or that the driver will refuse.

Try `systemctl hibernate` once before you rely on it, and save open work when the battery warning
appears.

### When suspend is refused

The driver refuses suspend in a few cases, and the machine then stays on, also with its lid
closed in a bag. It names the reason in the kernel log:

```sh
journalctl -k -b | grep -E 'System sleep refused|display still in use'
```

A line `System sleep: display still in use after ... ms` is a refusal too: something was still using
the display when sleep began, and the next attempt usually works.

| Reason in the log | What it means | What restores suspend |
| --- | --- | --- |
| `held`, `engine`, `video`, `display` | An earlier GPU, video or display error in this boot left the hardware held: its state is unknown, so the driver keeps its memory and will not power it down ([HOLD](../architecture/lifetime.md)). | A reboot. Save the first error for a report ([troubleshooting](troubleshooting.md#collect-logs-for-a-report)). |
| `s2idle`, `state` | The system selected suspend-to-idle (s2idle) or another sleep state than deep suspend (S3). The driver supports only S3 and hibernation. | [Select deep suspend](#select-deep-suspend). |
| `board` | A Tunnel Creek board, where the driver does not support sleep; a [Cedar Trail](#cedar-trail) board, where no sleep has been tried; or an Oak Trail board whose power ports the driver could not read at load, or whose graphics memory is laid out in a way the driver cannot suspend. | Nothing on this board yet; on Oak Trail please [report it](troubleshooting.md#system-sleep-on-oak-trail). |
| `busy` | A client's image was still on a display plane, or the GPU had more than 10 seconds of work queued, when sleep began. | Usually the next attempt; it is not kept. If it repeats, close the program that keeps the GPU busy. If every attempt is refused and the text consoles stay blank, the session most likely started over a graphical boot splash: remove `splash` from the [kernel command line](install.md#boot-and-check-the-stack) and reboot. |
| `hdmi` | The HDMI output is lit on Oak Trail. | Turn it off first; the next attempt then suspends. |

Before it sleeps, the driver lets the GPU finish the work already queued. That is normally well under
a second. While a program renders about one frame per second or less, it can take up to 10 seconds
with the picture standing still.

<a id="select-deep-suspend"></a>
To select deep suspend, first see the current choice; it stands in brackets:

```sh
cat /sys/power/mem_sleep
```

Select deep until the next boot:

```sh
echo deep | sudo tee /sys/power/mem_sleep
```

To keep it, add `mem_sleep_default=deep` to the kernel command line.

The notice the packages install (`/usr/libexec/poulsback/notice`, run by a udev rule) writes the
reason to the journal too, except for `busy`, which only the kernel log has. Of the refusals that
last until reboot it writes only the first of a boot:

```sh
journalctl -t poulsback
```

The first refusal of a boot that lasts until reboot (`held`, `engine`, `video`, `display`, `board`)
also takes a sleep inhibitor under systemd-logind or elogind that says why, for example "sleep
unavailable: the GPU is held after an error; a reboot restores it". A refused sleep state or a lit
HDMI output takes none, so suspend to RAM keeps working.

With the inhibitor, desktops stop offering suspend or show that reason, and `systemctl suspend`
prints it instead of failing silently. At the next desktop login a notification repeats it. This
lists it:

```sh
systemd-inhibit --list
```

Closing the lid still tries to suspend, because logind ignores inhibitors for the lid switch by
default, and the driver refuses again.

Without logind only the log lines remain. Without udev (Alpine's default setup uses mdev) the notice
does not run at all, and only the kernel's own line names the reason:

```sh
sudo dmesg | grep -E 'System sleep refused|display still in use'
```

Which cases refuse is not changed by any of this.

## Texture forms not supported yet

These GL-legal texture forms get an honest error or a named refusal instead of pixels. Each refusal
names the sampler form on stderr and skips the draw that needs it; the rest of the frame draws.

The section describes GMA 500 and GMA 600. GMA 3600/3650 keeps textures of any size as they are, so
what follows about sides that are not a power of two does not hold there; the
[differences by core](../internals/mesa/resources.md#textures-by-core) are listed apart.

A texture is **stored by rows** when it is a 1D, 2D or rectangle texture and one of these holds:

- a side is not a power of two;
- it has only one level, whatever its size, in one of these formats: `GL_RGBA8` and `GL_RGB8` (sRGB
  too), the packed 16-bit RGB and RGBA formats, `GL_ALPHA8`, `GL_R8` and `GL_RG8`.

`GL_CLAMP` with a linear filter clamps to the edge (`GL_CLAMP_TO_EDGE`, as NVIDIA's drivers do by
default) on cube maps and on RGBA16F 3D textures. Other textures with power-of-two sides that are
not stored by rows do the same, unless both filters are `GL_LINEAR`, without a mipmap filter, at
base level 0 ([GL_CLAMP on levels](../internals/mesa/resources.md#gl_clamp-on-levels)).

A cube map with mipmaps and power-of-two sides can read up to one level too high or too low in
blocks of 2×2 pixels across a face's edge, when a linear filter takes part: any but `GL_NEAREST`
with `GL_NEAREST_MIPMAP_NEAREST`. In these reads a minimum LOD between 0 and 1 counts as 0. Every
other pixel has the level that OpenGL asks for. The exact level at the edges would cost 39
instructions a pixel: a sky over 1280×800 pixels that takes 13 ms on a GMA 500 and 7 ms on a GMA 600
would take 113 ms and 57 ms (measured). With both nearest filters, outside an `if` or a loop, and
from a base level above 0 or with a minimum LOD of 1 or more, a read has the exact level
([power-of-two cubes](../internals/mesa/resources.md#npot-cubes)).

A cube map with power-of-two sides under `GL_REPEAT` (the default) or `GL_MIRRORED_REPEAT` and a
linear filter blends the neighbouring face into the outer half texel of a face, where OpenGL 2.1
repeats or mirrors the face itself. With `GL_CLAMP_TO_EDGE` a read stays within its face ([cube map
edges](../internals/mesa/resources.md#cube-map-edges)).

An sRGB DXT texture is decoded to BGRA8 sRGB when it is uploaded: it takes four times the memory of
its blocks (eight times for DXT1), and a magnified edge between two block colours reads up to 15 of
255 darker than a decode-first filter
([Gamma and DXT decoding](../internals/mesa/resources.md#gamma-and-dxt-decoding)).

A DXT texture with a side that is not a power of two is stored decoded, at four bytes a texel,
beside its blocks. When it has mipmaps, the first draw that reads them through a mipmap filter also
makes a copy with power-of-two sides, as it does for uncompressed textures: up to four times the
decoded size (5.6 MB for 1000 x 600), made anew where the program writes the texture, and freed with
it. `GL_NEAREST_MIPMAP_NEAREST` with `GL_NEAREST` magnification needs no copy. Under a linear filter
the copy is scaled, so the picture is a little softer than GL's.

The same holds for every other 2D colour texture with mipmaps and such a side that is read from a
copy. On a picture of hard edges the scaled copy is usually 15 to 30 steps of 255 off GL's on
average and at most 134; a single pixel can be any colour of the picture. An sRGB texture is scaled
on its encoded values, so that its edges also come out darker. Where the LOD range leaves one level
of it under a mipmap filter that does not blend levels (a minimum and a maximum LOD of 1.5), it
needs no copy and is exact. Clamped to its edges, with a mipmap filter that blends levels, a linear
filter, a whole minimum LOD and a maximum LOD before the next level (3 and 3.5), it needs none
either: it is exact up to the minimum LOD, and above it stays on that one level, where OpenGL blends
a part of the next in.

In this table the first row that fits a texture counts. "Equal filters" means `GL_NEAREST` or
`GL_LINEAR` for both minification and magnification, without a mipmap filter; "different filters"
means that one of the two is linear and the other nearest. The last column is for fragment shaders
that read without a LOD or bias argument, and for GL's default base level, LOD range and LOD bias.
The largest LOD bias (`GL_MAX_TEXTURE_LOD_BIAS`) is 3.875 levels up or down; a larger one counts as
that. GL limits the sum of the texture's bias and the bias argument of a shader's read. Where the
texture unit chooses the mipmap level, as it does for most textures, the driver limits the texture's
part alone: a read with a bias argument can be at another level than GL's when one of the two or
their sum is past 3.875. A cube map under `GL_NEAREST` and `GL_NEAREST_MIPMAP_NEAREST` gets GL's
level outside an `if` or a loop.

The texture unit takes a minimum and a maximum LOD in whole levels only. On 1D and 2D colour textures
the driver honours a fraction outside an `if` or a loop, and inside one in a read whose shader names
the level, or gradients of its own. It does so with a LOD bias too, as far as the program fits: a
read costs about 20 instructions more than one without a fraction. A texture with a side that is not
a power of two has it where it is read from its copy (above). In other reads the fraction can be
dropped, and the level be up to one away from GL's:

- of a texture that the program reads inside an `if` or a loop without naming the level or gradients,
  or at all where it has a loop that each pixel leaves by itself, in its reads outside it too;
- of half-float textures, cube maps and 3D textures;
- under `GL_CLAMP_TO_BORDER`, but of a `GL_RGBA8` texture with a side that is not a power of two;
- of `GL_NEAREST_MIPMAP_LINEAR` beside `GL_LINEAR` magnification, the maximum LOD's, and the minimum
  LOD's up to 0.5;
- a maximum LOD below 1 of a texture with a side that is not a power of two (`GL_RGBA8` with equal
  filters has it), and of an sRGB texture under linear filters: level 0 alone is read;
- where the LOD range leaves one whole level and a fraction of the next, of which the driver reads the
  whole one (an sRGB texture clamped to its edges, as above; a cube map with a side that is not a
  power of two).

Where it is dropped, an sRGB texture under `GL_NEAREST_MIPMAP_LINEAR` and `GL_NEAREST` magnification
is off by a share of what its levels differ: on a picture of hard edges usually 50 to 90 steps of 255
on average and at most 158, a single pixel by up to 230; under `GL_CLAMP_TO_BORDER` usually 8 steps
and at most 57. A minimum LOD under `GL_NEAREST_MIPMAP_NEAREST` or `GL_LINEAR_MIPMAP_NEAREST` starts
at the level that OpenGL reads there. Only where the fraction is dropped do some reads from level 3
on, or from a lower one with a negative LOD bias, start one level before it.

A read whose fragment shader names the level, or gradients of its own, is refused under a minimum LOD
from about 4 on, or a lower one with a negative LOD bias, that leaves more than one level: of
half-float and 3D textures, under `GL_CLAMP_TO_BORDER`, in a program without room for the few
instructions and constants that it takes elsewhere, and inside an `if` or a loop of a shader with a
loop that each pixel leaves by itself.

A read with different filters is refused where the LOD range leaves one of them and more of the levels
than the driver can read with it:

- a fraction of level 1 (a maximum LOD below 1 with `GL_NEAREST_MIPMAP_LINEAR` or
  `GL_LINEAR_MIPMAP_LINEAR`) of a cube map with a side that is not a power of two, and of a 1D or 2D
  texture with such a side, unless that clamps to its edges (the GMA 3600/3650 draws them, but for a
  1D or 2D texture under `GL_CLAMP_TO_BORDER`: of the cube map it reads level 0 alone, as of any cube
  map, and a 1D or 2D texture has the fraction as one with power-of-two sides has it);
- more than one level, the last one whole or a fraction, of such a 1D or 2D texture under `GL_CLAMP`
  or `GL_CLAMP_TO_BORDER`, and under the repeating wraps once it was rendered to or shared with
  another process, or when memory for its copy runs out (clamped to its edges it is then refused only
  where more than one whole level is left);
- under `GL_CLAMP_TO_BORDER`, of a mipmapped 2D texture with power-of-two sides, a fraction of any
  level with one of those two filters, and with the other mipmap filters a minimum LOD such as 3.75,
  where the texture unit cannot start at the nearest level;
- of a mipmapped RGBA32F texture, but a cube map, such a minimum LOD where it leaves `GL_NEAREST`.

A 2D `GL_RGBA8` texture with a side that is not a power of two is read in all of these with
`GL_NEAREST_MIPMAP_LINEAR` or `GL_LINEAR_MIPMAP_LINEAR`, also inside an `if` or a loop. There, one
that clamps to its edges is read from the level of the minimum LOD alone where that is whole and the
maximum LOD lies before the next level (3 and 3.5). With `GL_LINEAR_MIPMAP_LINEAR` beside `GL_LINEAR`
a read from the copy drops the fraction there; with `GL_NEAREST_MIPMAP_LINEAR` beside `GL_NEAREST`
the fraction is kept.

With `GL_LINEAR` magnification beside `GL_NEAREST_MIPMAP_NEAREST` or `GL_NEAREST_MIPMAP_LINEAR`,
OpenGL magnifies up to a LOD of 0.5. Where the texture unit chooses between the two filters, it can
minify from a LOD of 0 on: a fragment shader's read at 1 to 1.4 texels a pixel then takes the nearest
texel, where OpenGL filters. For a texture stored by rows the change lies within an eighth of a level
of a LOD of 0, whatever the two filters are, and earlier only under a LOD bias below about -2.9
([two filters over rows](../internals/mesa/resources.md#two-filters-over-rows)).

A fragment program with a loop that each pixel leaves by itself, and that stays a loop because the
compiler knows no bound for its rounds or the program with the rounds written out does not fit,
reads less than the table says, in the whole program: only 1D, 2D and rectangle textures in
`GL_RGBA8`, `GL_RGB8`, a packed 16-bit colour format, a DXT format or a single 8-bit channel, not
sRGB, that the texture unit filters by itself; without a LOD argument only where one level is read,
with equal filters; and never with a bias argument. Its draws with any other texture or read are
skipped (`varying loop read form`, `varying loop effect or flow`).

An `if` that each pixel decides by itself, around a loop that stays a loop, leaves still less: every
draw of a program with both and with a read without a LOD argument is skipped, whatever the texture
is, a plain 64x64 `GL_RGBA8` one too, and also where the read lies outside the `if`
(`per-pixel branch (not yet qualified on the device)`). Such an `if` asks for a varying,
`gl_FrontFacing` or `gl_PointCoord`, alone or together with a uniform. One that asks for uniforms
alone is none, and neither is one around a loop that the compiler writes out, as it does with a few
rounds of a constant number.

The table holds for all other programs, inside an `if` or a loop as outside.

How each kind is read:
[wrap modes and filtering](../internals/mesa/resources.md#wrap-modes-and-filtering).

| Texture | What can be refused | What always draws |
| --- | --- | --- |
| RGBA16F or RGBA32F cube map or 3D texture with a side that is not a power of two | Creating it: `GL_OUT_OF_MEMORY` | None; use power-of-two sides |
| RGBA16F or RGBA32F as a colour attachment | The framebuffer: `GL_FRAMEBUFFER_UNSUPPORTED`. The pixel back end has no float format and stores 32 bits a pixel, so every draw would have to run two or four times, which the driver does not do. ioquake3's OpenGL 2 renderer, which OpenArena can use too, does not act on that answer, so the driver [gives it 8-bit targets](../internals/mesa/index.md#names-hidden-from-one-program) | `GL_RGBA8` as the colour attachment |
| RGBA32F | Reads of several levels other than by `GL_NEAREST` with `GL_NEAREST_MIPMAP_NEAREST`; cube maps and 3D textures also with any linear filter that the LOD range leaves in use. OpenGL ES and WebGL do not advertise `OES_texture_float_linear`: there a linear filter makes the texture incomplete, as the specification requires | `GL_NEAREST` for both filters; of a 1D, 2D or rectangle texture every filter where one level is read: a texture without mipmaps, or `GL_TEXTURE_BASE_LEVEL` equal to `GL_TEXTURE_MAX_LEVEL` (desktop OpenGL) |
| sRGB 3D texture, a side not a power of two | Reads with any linear filter or a mipmap filter | `GL_NEAREST` for both filters |
| Any other sRGB texture, read by a vertex program | Of a cube map or a 3D texture, reads with any linear filter; of a mipmapped 1D or 2D texture, more reads with `GL_LINEAR_MIPMAP_NEAREST` or `GL_LINEAR_MIPMAP_LINEAR` than the program has room for; also what the rows below refuse | `GL_NEAREST` for both filters; of a 1D or 2D texture with one level also `GL_LINEAR` for both |
| Depth | Reads with anisotropic filtering | Every filter and wrap mode, as far as the program fits (a read of a mipmapped texture takes up to 550 instructions) |
| Cube map, power-of-two side | Reads from a base level above 0 under different filters, unless the minimum LOD is above 0.5; a vertex program's reads from a base level above 0 also under any linear filter | Every filter from base level 0; else equal filters, in a vertex program `GL_NEAREST` or `GL_NEAREST_MIPMAP_NEAREST` |
| Cube map, other side | Reads with different filters, from a base level above 0, or with a mipmap filter other than `GL_NEAREST_MIPMAP_NEAREST` beside `GL_NEAREST`; a fragment program's with that one, too, with a bias argument | Equal filters; also `GL_NEAREST_MIPMAP_NEAREST` beside `GL_NEAREST` |
| 3D, a side not a power of two | Reads with different filters or a mipmap filter, or with a bias argument | Equal filters |
| Mipmapped 1D or 2D, a side not a power of two | Reads with different filters or a mipmap filter | Equal filters |
| One level, stored by rows | Nothing, but in the programs with per-pixel loops and `if`s above | Every filter and wrap mode |
| Any other 1D, 2D or 3D texture | Reads of several levels under `GL_CLAMP_TO_BORDER`, or of one level above the first that the LOD range leaves, with a linear filter; of one level under it, in 3D also with different filters and in RGBA16F with any linear filter | Every filter with the other wrap modes; under `GL_CLAMP_TO_BORDER` one level (a texture without mipmaps, or `GL_TEXTURE_BASE_LEVEL` equal to `GL_TEXTURE_MAX_LEVEL`): every filter in 1D and 2D, equal filters in 3D (RGBA16F: `GL_NEAREST`) |

## Look up an operation

| Question | Where to check |
| --- | --- |
| Can this window or render target fit? | [Render-target dimensions and tiling](../internals/mesa/index.md#advertised-target-size), including a window spanning monitors. |
| Can an X11 fill or copy use the blitter? | [Clipping and overlap](../hardware/2d.md#clipping-and-overlap) and the [Xorg DDX](../internals/xorg.md). |
| Can this shader run on the native path? | [Compiler operations and numerical scope](../internals/compiler/index.md#operations-and-numerical-scope). |
| Can several looped draws in one large depth+stencil frame pass the GPU's 2 s job limit? | No: they split into jobs. Frames up to about 1620 x 1620 (the 20 MiB split scratch) keep exact depth; larger ones round their depth to 24 bits at each split ([splits and depth precision](../internals/compiler/index.md#splits-and-depth-precision)). |
| Which output is connected on this board? | [Devices](../devices/index.md) and [display hardware](../hardware/display.md). |
| Can X11 turn an output by 90 or 270 degrees, mirror it or scale it (`xrandr --rotate left`, `--reflect`, `--scale`)? | No: RandR offers 0 degrees, and 180 for an output that shows the whole desktop, and refuses a transform, because neither the display plane nor the DDX's shadow framebuffer does more ([rotation](../internals/xorg.md#rotation)). |
| Can another program change the screen's mode while X or a compositor sleeps on another terminal? | Not always: the sleeping server's images can still be mapped, and the driver then refuses (`EBUSY`) a program that shows a plain (dumb) framebuffer or sets another mode with one. End the sleeping server first ([finish before a legacy change](../internals/kernel/display.md#static-source-and-cache-custody)). |
| Does the driver decode this profile? | [Reported codecs and observed output](../internals/video/va-driver.md#reported-codecs-and-observed-output). |
| Why does a video show a brief wrong block, or play in software? | [Known decode limits](playback.md#what-plays-in-hardware-and-known-limits). |
| Why do GStreamer players decode in hardware, and how do I turn that off? | The `gstreamer-va` [environment set](environment.md) (on by default) lets GStreamer's `va` plugin use the driver; `poulsback-env disable --user gstreamer-va` turns it off for you. On X11 GStreamer copies the decoded frames and stays below 30 fps at 1080p; Weston with `waylandsink` plays at full rate ([GStreamer](playback.md#gstreamer-with-the-va-plugin)). |
| Why does mpv decode MPEG-4 Part 2 in software? | [MPEG-4 Part 2 under mpv](playback.md#mpeg-4-part-2-under-mpv). |
| Why does a decoder reset appear in the log during video playback on a compositing desktop? | [MSVDX bit 26](../hardware/memory-bus.md#msvdx-bit-26-mtx-command-timeout): most likely memory contention with the 3D core (it is load-gated by compositing); the kernel resubmits the picture up to twice (for H.264, VC-1 and MPEG-4 only when the failed job starts its picture). A VC-1 picture can also fail with [another word](../internals/video/va-driver.md#vc-1-a-failed-picture-beside-3d); the kernel resubmits that once. A later part of a split picture, or a picture whose last resubmit fails too, fails with a decode error ([when the player copies](playback.md#when-the-player-copies)). |
| Why is an RGB window composited on the [Q550](../devices/tablets/fujitsu-stylistic-q550.md#display) panel while HDMI is on? | The Oak Trail overlay shows XRGB8888 up to 960x1080, and on the panel only while HDMI is off ([overlay formats](../internals/kernel/overlay.md#formats)). |
| Is a scaled fullscreen game shown without a composite pass? | On Poulsbo with Weston 16, wlroots 0.19 or later (labwc, sway) or mutter 46 or later, a game image of at most 960x1080: the overlay scales it ([a primary plane's scaled image](../internals/kernel/overlay.md#a-primary-planes-scaled-image)). Older wlroots composites it; Oak Trail and Tunnel Creek have no scaled primary. |
| How many GL contexts can a process keep on one screen? | On GMA 500 and GMA 600 they share 3 MiB of shader code. A context between frames gives its cached code back when another needs room, and makes it again at its next frame. A new context is refused (`EGL_BAD_ALLOC`) only when the frames other contexts have open at that moment fill it; the kernel allows 64 contexts a file ([shader code shared between contexts](../internals/mesa/frames.md#shader-code-shared-between-contexts)). |
| Does a fullscreen client learn when its page flip was not shown? | No. When the kernel cannot program a flip (the pipe was turned off, the display is held after an error, or the base update fails), the flip event still arrives: Present reports the frame as shown while the screen keeps the previous one ([flip sequence](../internals/xorg.md#flip-sequence)). |
| Can a decoded picture be presented without another copy or draw? | [Video presentation limits](../internals/video/va-driver.md#known-presentation-limits). |
| When can a client reuse a buffer after a failure? | [Resource lifetime](../architecture/lifetime.md) and [kernel execution](../internals/kernel/execution.md#the-loss). |

For an unexpected result, record the platform, output, client renderer and operation, then
use [troubleshooting](troubleshooting.md) to select the relevant observation.
