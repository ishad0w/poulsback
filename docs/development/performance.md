# Performance

Confirm that the workload renders correctly on the hardware path before interpreting its timings.
Compare the same executable, inputs, render dimensions, display mode and swap settings.

Record CPU time, memory use, debug and trace settings, power source, temperature and
background load.

The [benchmark collection](../../benchmark/README.md) explains how to build the available
workloads and identify the measurements each one produces.

## A graphics frame

Record the application, scene, renderer, output and presentation path. Application frame time,
completed jobs and displayed frames describe different parts of the pipeline. Compare submission,
execution and presentation activity over the same interval.

For example, a gap before submission and a wait for presentation can both leave the GPU idle. Use
the [frame path](../architecture/index.md#from-a-draw-to-scanout) and
[diagnostic counters](./diagnostics.md#run-metrics) to identify where each wait occurs.

To judge a game, check that its output is correct and hardware-rendered, measure whether the CPU or
the GPU limits the frame, and account for the GPU idle time you observe. The repository holds
neither game data nor a command for it: state the build, data and options you used.

## A desktop window move

Measure whole-system CPU time during a composited XFCE window move with the panel running and stock
`vblank_mode`. Divide the CPU time by the number of moves.

Record the board and measure the first and second logins separately, at a fixed move rate, on each
board under test. The repository has no tool that moves the window; name the one you used and its
rate.

## Measurements and their boards

The standalone [benchmark tools](../../benchmark/README.md) ship in this repository; running
them on hardware needs a supported board. A measurement describes the board and configuration
that produced it, and the commit it measured; a number from one board says nothing about
another.

Mesa keeps linked GLSL programs on disk ([limits](../using/limits.md)), so the first run after an
update compiles more than the second. When start time or a first frame is compared, give each side
its own empty `MESA_SHADER_CACHE_DIR` and compare cold with cold or warm with warm.
