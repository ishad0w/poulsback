# Clocks and render state

<a id="captured-emgd-render-state-clocks-and-presentation"></a>

This chapter explains captured Linux EMGD 1.8 render state on the
[Dell Inspiron 1210](../../devices/netbooks/dell-inspiron-1210.md#identity). The
[source profile](../sources.md#linux-emgd-18) identifies its
matched libraries and module.

ISR-time samples, host power calls and map flags supplement the
[BIOS/clock decoder analysis](../../hardware/platforms.md#poulsbo-timing).
The observations apply to this stack and its workloads (B).

Raw traces and full reports remain separately retained
([evidence](../methods.md#checking-a-hardware-claim)).

## Clock and power

The selected SGX EVENT_TIMER reload is 200000 core clocks. Counting
observed timer wraps over an interval without power-off gives
`frequency = delta_wraps * 200000 / elapsed_time` (B). The measurement
requires a matched timer reload and elapsed-time clock.

The selected render profile has CLKGATECTL `0x00111111`, with SGX blocks
manual-on, and CLKGATECTLOVR zero. Host writes enable blocks at power-on and
clear them at power-off. Inter-frame power transitions depend on the workload;
this policy does not authorize a clock change or establish GPU power/temperature.

## Render state and memory

| Field | Captured gears value |
| --- | --- |
| USE load redirect / store range | 0 / `0xffffffff`. |
| TSP configuration | 1. |
| Background object | BGOBJTAG contains an allocation-dependent object address; BGOBJ is `0x300` and BGOBJDEPTH F32 1.0 in the selected profile. |
| RENDBOX1 and RENDBOX2 | Both zero. |
| PIXELBE / IPFMISC | `0x00ffff80` / `0x000f0000`. |
| DMS_CTRL | Mostly `0x093f8200`, four vertex and four pixel partitions. |
| Tile extents | Last indices, not tile counts: ZLS extent 39 at 640 and 18 at 300; TE_SCREEN at 640 is `0x00027027`. |

The observed 3D parameter and 2D mappings lack the coherence flag
present on some general, PDS and shader mappings (B). CPU PAT
attributes alone cannot describe the GPU's access path. See the
project's separate [coherence evidence](../register.md#hw-cache-003--wb-vertex-and-index-reads).

<a id="interpreting-the-trace"></a>

The program, address space and resource contracts determine how a driver
uses these register values. An ISR-time register is the last sampled value, so temporary changes within
a render may be invisible. The
[fragment/EOT contract](./fragment-state-and-textures.md#render-targets-and-msaa)
supplies the corresponding program words.

## Presentation

The captured EMGD displayclass flip and vblank-request paths are inactive under the selected X
stack: fullscreen and windowed GLX and fullscreen EGL presented by copy. Fullscreen gears had the
same measured rate at swap intervals zero and one.

Thus these observations supply no reference for hardware flip latching or post-flip last use.
Poulsback's KMS flip and old-buffer lifetime need their own
[display contract](../../internals/kernel/display.md).

The [X11 routing contract](../../hardware/2d.md#captured-x11-routing) identifies the
server's swap copy as native 2D. Copy presentation, application FPS, GPU time
and physical refresh are separate measures.

## Limits

Tracing adds observer cost. A clock calculation must retain its timer reload,
elapsed-clock domain and power-state assumptions; it does not resolve the
VBIOS/Linux decoder disagreement or qualify runtime PM teardown. Comparable
performance needs fixed application, size, formats, swap/presentation settings,
source identity and observer overhead
([measurement interpretation](../../development/performance.md)).

## How we know this

[Captured clock and render state](../register.md#hw-fw-008),
[clock decoder disagreement](../register.md#hw-fw-002) and
[the project's vertex-read coherence observation](../register.md#hw-cache-003--wb-vertex-and-index-reads).
