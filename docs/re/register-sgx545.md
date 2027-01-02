# SGX545 and Cedarview claims

This page links each main claim about the PowerVR SGX545 and about Cedarview, Cedar Trail's display
controller, to the page that explains it. It continues the [claim register](register.md), with its marks:

- **T:** a project trace or experiment.
- **S:** a public specification or an open implementation.
- **B:** evidence from a vendor driver or its firmware.

A row can have several: **S** or **B** says where a name, a number or the idea was read, and **T** that a
measurement of ours shows what the row claims. Without a **T** nothing of ours proves it; where such a
row tells of a trial, that is how far we went. An ID never changes. The rows stand by subject, so the
numbers do not run in order.

Every **T** here was measured on Fujitsu STYLISTIC Q552 tablets (GMA 3600, `8086:0be1`) by
[poulsback-remote-lab](../devices/index.md#remote-lab), many on one of them alone. Their SGX545 is
revision 1.0.13. No other model and no other revision was tried.

The sources of the **S** marks are Intel's kernel driver for Cedar Trail and Linux's gma500
([open sources](sources.md#open-reference-sources)) and Intel's datasheet for the Atom D2000 and N2000,
volume 2, 326137-003. Those of the **B** marks are Intel's closed drivers for Cedar Trail, for Windows 7
and for Linux, which we analysed and did not run ([vendor material](sources.md#other-vendor-material)).

These are the main facts, not all: what a page says beyond them has no ID yet.

## PowerVR SGX545

### Core, start and faults

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-545-001"></a>HW-545-001 | Identity `0x01150000` at `0x01C` and the revision at `0x020`, read as 1.0.13, with the core at BAR 0 + `0x80000` | S, T | [Core profile](../architecture/gpu-cores.md#the-core-profile), [Cedar Trail](../hardware/platforms.md#cedar-trail) |
| <a id="hw-545-002"></a>HW-545-002 | Two PDS pipes, 16 page directories and no 2D core | S | [GPU cores](../architecture/gpu-cores.md) |
| <a id="hw-545-003"></a>HW-545-003 | Four USE pipes, which share the pixel tasks of a raster | S, B, T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-004"></a>HW-545-004 | The two clock words `0x00AAAAAA` and `0xA6AA`, with which the DPM's clock alone runs at rest | S, B, T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-005"></a>HW-545-005 | Six units in `SOFT_RESET`; the reset needs no BIF pause | S, T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-006"></a>HW-545-006 | `BIF_CTRL` bits 15:8 name requesters that skip the page tables (S); after a reset they read 0 (T) | S, T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-007"></a>HW-545-007 | The bits of `EVENT_STATUS` and `EVENT_STATUS2` that a scene waits for | S, T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-008"></a>HW-545-008 | The start-up leaves `EVENT_STATUS2` bit 10 once; acknowledged, it does not come back | T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-009"></a>HW-545-009 | A page fault raises no event: `BIF_INT_STAT` alone shows it, the requester in bits 15:0 and the kind in 18:16; bit 19 is set at rest | S, T | [A core without a fault event](../internals/kernel/execution.md#a-core-without-a-fault-event), [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-010"></a>HW-545-010 | Task slots and task counters of the four pipes at rest, and the counters' idle bit 16 | B, T | [SGX545 registers](../internals/kernel/diagnostics.md#the-sgx545s-registers) |
| <a id="hw-545-011"></a>HW-545-011 | A reset brings the core back after a page fault and after a TA or a raster that has stopped | T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-049"></a>HW-545-049 | The 40 start-up writes, among them the shares of tasks and partitions | B | [Plans](../hardware/3d.md#the-sgx545s-plans) |
| <a id="hw-545-051"></a>HW-545-051 | `0x23C`, `0x240`, `0x244`, `0x400` and `0x4DC` take one value each; what another would do is not known | B | [Registers](../internals/kernel/engine.md#registers) |
| <a id="hw-545-052"></a>HW-545-052 | Which registers change while a TA or a raster works | B | [SGX545 registers](../internals/kernel/diagnostics.md#the-sgx545s-registers) |

### Memory and parameter storage

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-545-012"></a>HW-545-012 | The page tables are the SGX535's | S, T | [GPU cores](../architecture/gpu-cores.md) |
| <a id="hw-545-013"></a>HW-545-013 | Code windows of 512 KiB, each reached through a bank of its own for vertices and for pixels | S, B, T | [Core profile](../architecture/gpu-cores.md#the-core-profile), [Fixed layout](../internals/kernel/memory.md#fixed-layout) |
| <a id="hw-545-014"></a>HW-545-014 | Images lie from `0xF0000000` up, as the texture unit may read from a wrong address; no wrong read was seen inside that range or outside it | S | [Fixed layout](../internals/kernel/memory.md#fixed-layout) |
| <a id="hw-545-015"></a>HW-545-015 | The table of free parameter pages names each page's two neighbours before a load | B, T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-016"></a>HW-545-016 | Each of the two free lists reports its load by its own event bit | S, T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-017"></a>HW-545-017 | A scene's raster gives its pages back by the state that its TA left | T | [Plans](../hardware/3d.md#the-sgx545s-plans) |
| <a id="hw-545-018"></a>HW-545-018 | The second DPM context takes its state address from `0x674` | B, T | [The limit](../internals/kernel/engine.md#the-limit-on-sgx545) |
| <a id="hw-545-019"></a>HW-545-019 | A scene that runs out of parameter memory is rendered in parts, with or without depth and stencil planes | B, T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-020"></a>HW-545-020 | The limit of the free list can be raised in the middle of a scene and taken back at its end; tried by force alone | B, T | [The limit](../internals/kernel/engine.md#the-limit-on-sgx545), [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-046"></a>HW-545-046 | A TA that stops while its vertex unit alone asks for a page is ended only at its next stop. Ended at the first stop of one scene, the raster of the next part stopped; the cause is not known | T | [The limit](../internals/kernel/engine.md#the-limit-on-sgx545) |
| <a id="hw-545-047"></a>HW-545-047 | `0x24C` = 9 drops the tail pointers of the scene before | B | [Plans](../hardware/3d.md#the-sgx545s-plans) |
| <a id="hw-545-048"></a>HW-545-048 | A split scene can leave `EVENT_STATUS2` bit 12 set | B | [The limit](../internals/kernel/engine.md#the-limit-on-sgx545) |

### Tiles, TA and raster

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-545-021"></a>HW-545-021 | A tile has 32 × 16 pixels | B, T | [Plans](../hardware/3d.md#the-sgx545s-plans) |
| <a id="hw-545-022"></a>HW-545-022 | Region headers of 12 bytes for every tile of all macrotiles, and tail pointers for a square that holds them | B, T | [Plans](../hardware/3d.md#the-sgx545s-plans) |
| <a id="hw-545-050"></a>HW-545-050 | Two macrotiles on an axis for fewer pixels than 640 × 480 and four from there on, with sides of a multiple of four tiles | B | [Plans](../hardware/3d.md#the-sgx545s-plans) |
| <a id="hw-545-023"></a>HW-545-023 | A raster-only job walks a box of tiles; two bits turn the order of its columns and rows | B, T | [Registers](../internals/kernel/engine.md#registers) |
| <a id="hw-545-024"></a>HW-545-024 | A tile without an object is left out unless `0x414` bit 8 is set | B, T | [Frames](../hardware/3d.md#frames-of-the-sgx545) |
| <a id="hw-545-025"></a>HW-545-025 | A raster starts without a reset pulse before it | T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-026"></a>HW-545-026 | After a raster without a TA the last tile is in memory when its end is reported | T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-027"></a>HW-545-027 | Scenes of up to 2048 × 2048 pixels, and 21,845 triangles in one | T | [Core profile](../architecture/gpu-cores.md#the-core-profile) |
| <a id="hw-545-028"></a>HW-545-028 | The opening triangle clears colour and depth of a target | T | [Frames](../hardware/3d.md#frames-of-the-sgx545) |
| <a id="hw-545-029"></a>HW-545-029 | Colour targets: the store has a number for each form, and a tiled target takes whole tiles of 16 × 16 pixels | B, T | [Frames](../hardware/3d.md#frames-of-the-sgx545) |
| <a id="hw-545-055"></a>HW-545-055 | The store lays its tiles in rows as long as the frame, whatever the target's words say | T | [Frames](../hardware/3d.md#frames-of-the-sgx545) |
| <a id="hw-545-056"></a>HW-545-056 | The program at a tile's end names the first pixel to store, which leaves out the columns before it; copies from each of the first 16 columns were right | T | [Frames](../hardware/3d.md#frames-of-the-sgx545) |
| <a id="hw-545-053"></a>HW-545-053 | After a visible point the core loses triangles that it has to cut, in the scenes of other clients too, until it draws a triangle or a line without a cut | T | [Draws](../hardware/3d.md#draws-of-the-sgx545) |
| <a id="hw-545-054"></a>HW-545-054 | A user clip plane keeps the side where the distance is not negative; it cuts a line, and a point is drawn whole or not at all | T | [User clip planes](../internals/mesa/draw-state.md#user-clip-planes) |
| <a id="hw-545-075"></a>HW-545-075 | In a bottom-up target the edge flags of an outline's index list name the edges in order, where those of an SGX535 are turned by one | T | [Points and outlines](../hardware/3d.md#points-and-outlines) |
| <a id="hw-545-057"></a>HW-545-057 | The width of a line or a point is in `ISPB` 15:8, in sixteenths of a pixel | B | [Raster state words](../hardware/3d.md#raster-state-words) |

### Shader and PDS programs

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-545-030"></a>HW-545-030 | PDS data alternate between the two banks in rows of two DWORDs | S, T | [Pixel state](../hardware/3d.md#pixel-state-of-the-sgx545) |
| <a id="hw-545-031"></a>HW-545-031 | A pixel state's constants program has to start a task, or the pixel tasks stop | T | [Draws](../hardware/3d.md#draws-of-the-sgx545) |
| <a id="hw-545-063"></a>HW-545-063 | Some of Intel's drivers wait for a draw's constants in the task that loads them; a trial without the wait showed no failure | B | [Constants task](../hardware/3d.md#the-end-of-a-constants-task-on-the-sgx545) |
| <a id="hw-545-032"></a>HW-545-032 | Every program begins with a `phas`; a program of two phases runs | B, T | [SGX545 instructions](../hardware/microkernel-isa.md#sgx545-instructions) |
| <a id="hw-545-033"></a>HW-545-033 | A branch follows the first pixel of four unless the instances run one after the other; the task sets that for the first phase, a phase word for the next (B: our programs never set it) | B, T | [Phases](../internals/compiler/index.md#phases) |
| <a id="hw-545-034"></a>HW-545-034 | Arithmetic and its repeats, a dot product's result register, a NaN in minimum, maximum and tests, packs, hardware constants and the pipe's number give the results of our model of the USE | B, T | [Two instruction sets](../internals/compiler/index.md#two-instruction-sets) |
| <a id="hw-545-035"></a>HW-545-035 | Opcode 3 is a clamp with three sources | B, T | [SGX545 instructions](../hardware/microkernel-isa.md#sgx545-instructions) |
| <a id="hw-545-060"></a>HW-545-060 | `fmad16` multiplies and adds on both halves at once, in one iteration | B, T | [SGX545 instructions](../hardware/microkernel-isa.md#sgx545-instructions) |
| <a id="hw-545-064"></a>HW-545-064 | The places where the instruction words differ from the SGX535's (the forms that no board has run are B, and the page names them) | B, T | [SGX545 instructions](../hardware/microkernel-isa.md#sgx545-instructions) |
| <a id="hw-545-065"></a>HW-545-065 | A task that declares a multiple of 16 temporaries runs multiply-adds at about half the speed, unless its pixels run one after the other | T | [Declared temporaries](../hardware/shaders.md#declared-temporaries) |
| <a id="hw-545-061"></a>HW-545-061 | Each of the four pipes runs up to 64 instances at once, so an area of local memory holds 256 | B | [Two instruction sets](../internals/compiler/index.md#two-instruction-sets) |
| <a id="hw-545-062"></a>HW-545-062 | A texture read takes its state words, its gradients and a LOD beside three coordinates after its issue, so their registers stay as they are until the `wdf` | B | [Two instruction sets](../internals/compiler/index.md#two-instruction-sets) |
| <a id="hw-545-058"></a>HW-545-058 | A pixel task of four instances may take half of a store of twelve parts of 64 DWORDs: 96 attributes beside up to 64 constants, 80 beside up to 128 | B | [Pixel state](../hardware/3d.md#pixel-state-of-the-sgx545) |
| <a id="hw-545-059"></a>HW-545-059 | A draw's constants, inputs and outputs share the vertex side's store, so their sizes decide how many vertices a task and a partition hold | B | [Draws](../hardware/3d.md#draws-of-the-sgx545) |
| <a id="hw-545-036"></a>HW-545-036 | A draw's state and constants stay for the draws after it, and state left out comes from the scene before, whichever client's it was | T | [Draws](../hardware/3d.md#draws-of-the-sgx545) |
| <a id="hw-545-037"></a>HW-545-037 | Only the vertex's two colours can be flat, as four bytes in the order of a B8G8R8A8 target; a coordinate set is always interpolated | B, T | [Draws](../hardware/3d.md#draws-of-the-sgx545) |

### Textures

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-545-068"></a>HW-545-068 | A level is rows of square twiddled tiles of at most 16 × 16 texels, so levels, cubes and volumes of any size read right | B, T | [Texture memory](../hardware/3d.md#texture-memory-of-the-sgx545) |
| <a id="hw-545-069"></a>HW-545-069 | From one face of a cube with several levels to the next the unit steps by a multiple of 4 bytes (measured with texels of 2 bytes) | T | [Texture memory](../hardware/3d.md#texture-memory-of-the-sgx545) |
| <a id="hw-545-070"></a>HW-545-070 | A texture in rows never repeats or mirrors | T | [Texture memory](../hardware/3d.md#texture-memory-of-the-sgx545) |
| <a id="hw-545-071"></a>HW-545-071 | A DXT3 or DXT5 block whose first end colour is not the larger number is mixed as in DXT1 | T | [Texture memory](../hardware/3d.md#texture-memory-of-the-sgx545) |
| <a id="hw-545-072"></a>HW-545-072 | A depth plane reads right as rows of single floats | T | [Texture memory](../hardware/3d.md#texture-memory-of-the-sgx545) |

### Visibility, depth and stencil

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-545-038"></a>HW-545-038 | A program that discards or tests alpha runs in pass type 4 for a triangle, 2 where it blends, and 5 for a line, a point or a sprite, and goes on only if a task has run at the pass's end | B, T | [Frames](../hardware/3d.md#frames-of-the-sgx545) |
| <a id="hw-545-066"></a>HW-545-066 | Intel's drivers put a visibility test without feedback only before a `depthf` | B | [Two instruction sets](../internals/compiler/index.md#two-instruction-sets) |
| <a id="hw-545-039"></a>HW-545-039 | The visibility counters leave out objects of pass types 4 and 5 and count an object without a tag | T | [Which draws count](../internals/mesa/draw-state.md#which-draws-count) |
| <a id="hw-545-040"></a>HW-545-040 | Depth is a plane of 32-bit floats and stencil a plane of bytes, in rows of whole 32 pixels | B, T | [Frames](../hardware/3d.md#frames-of-the-sgx545), [Depth word](../internals/kernel/engine.md#depth-word-of-the-sgx545) |
| <a id="hw-545-041"></a>HW-545-041 | The draw mask lies in bit 31 of the stored depth, set where a pixel may be drawn | B, T | [Depth word](../internals/kernel/engine.md#depth-word-of-the-sgx545) |
| <a id="hw-545-067"></a>HW-545-067 | The draw mask holds back the stencil's writes, those of a failed test too | T | [Two instruction sets](../internals/compiler/index.md#two-instruction-sets) |
| <a id="hw-545-042"></a>HW-545-042 | The order of a tiled plane: 16 × 16 pixels, Y in the even places of the number and X in the odd ones | B, T | [Depth word](../internals/kernel/engine.md#depth-word-of-the-sgx545) |
| <a id="hw-545-043"></a>HW-545-043 | Without `ZLSCTL` bits 1 and 15 the bits 13 and 14 load nothing | T | [Depth word](../internals/kernel/engine.md#depth-word-of-the-sgx545) |
| <a id="hw-545-044"></a>HW-545-044 | An object of pass type 7 over the whole target sets the polygon offset for the draws after it | B, T | [Raster state words](../hardware/3d.md#raster-state-words) |
| <a id="hw-545-045"></a>HW-545-045 | A unit of the offset is one step of the depth's own float, and a factor keeps its fraction | T | [Raster state words](../hardware/3d.md#raster-state-words) |

### Event tasks

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-545-073"></a>HW-545-073 | The two events of a raster's end can start a task each | T | [One event task at a time](../hardware/microkernel.md#one-event-task-at-a-time) |
| <a id="hw-545-074"></a>HW-545-074 | An event program takes three task words, and its last attribute is sent three times | B, T | [The SGX545's image](../hardware/microkernel.md#the-sgx545s-image) |
| <a id="hw-545-077"></a>HW-545-077 | IR1 of an event task can name no event: seen once, in the second task of a raster whose 3D memory free stood in `EVENT_STATUS` 0.6 s later | T | [Which event started a task](../hardware/microkernel.md#which-event-started-a-task) |

## Cedarview

| ID | Claim | Evidence | Details |
| --- | --- | --- | --- |
| <a id="hw-cdv-001"></a>HW-CDV-001 | The registers and the order of a mode set; tried on pipe B alone | S, T | [Mode set](../internals/kernel/display.md#mode-set) |
| <a id="hw-cdv-002"></a>HW-CDV-002 | The outputs' pipes and clock limits | S | [Outputs](../internals/kernel/display.md#outputs-and-limits) |
| <a id="hw-cdv-003"></a>HW-CDV-003 | The PLL's dividers go over the display sideband, and the lock takes about 0.1 ms | S | [Mode set](../internals/kernel/display.md#mode-set) |
| <a id="hw-cdv-004"></a>HW-CDV-004 | HDMI lanes take their reference from an alternate path; with the other one they may stay dead on a cold machine | S | [Mode set](../internals/kernel/display.md#mode-set) |
| <a id="hw-cdv-005"></a>HW-CDV-005 | A panel of 1280 × 800 on pipe B, with page flips | T | [Cedar Trail](../using/limits.md#cedar-trail), [Cedarview](../internals/kernel/display.md#cedarview) |
| <a id="hw-cdv-006"></a>HW-CDV-006 | The panel scaler's words for all three scaling modes are taken; how the pictures look was not judged | S, T | [Outputs](../internals/kernel/display.md#outputs-and-limits) |
| <a id="hw-cdv-007"></a>HW-CDV-007 | The port dithers for an 18-bit panel, by `LVDS` bit 25 | S | [Outputs](../internals/kernel/display.md#outputs-and-limits) |
| <a id="hw-cdv-008"></a>HW-CDV-008 | The FIFO words `DSPFW4` to `DSPFW6` lie at `0x70070` to `0x70078` | S, T | [Watermarks](../internals/kernel/display.md#watermarks-vblank-and-power) |
| <a id="hw-cdv-009"></a>HW-CDV-009 | The frame counter has 16 bits, in `PIPExFRAMEHIGH` alone, and steps on the last line before the vertical blank; a line counter lies at `PIPExCONF` - 8 | T | [Vblank](../internals/kernel/display.md#watermarks-vblank-and-power) |
| <a id="hw-cdv-010"></a>HW-CDV-010 | `PGETBL_CTL` reads back without its enable bit while the table is in use | T | [Watermarks](../internals/kernel/display.md#watermarks-vblank-and-power) |
| <a id="hw-cdv-011"></a>HW-CDV-011 | The firmware can leave the power islands' I/O range and the display's self-refresh off | T | [Power](../internals/kernel/display.md#watermarks-vblank-and-power) |
| <a id="hw-cdv-012"></a>HW-CDV-012 | The backlight is the display's own PWM; in the combination mode PCI byte `0xF4` scales it | S | [Power](../internals/kernel/display.md#watermarks-vblank-and-power) |
| <a id="hw-cdv-013"></a>HW-CDV-013 | The overlay has the older chips' engine and register page; five YUV formats were shown, and NV12 enlarged up to twice and made smaller down to a half | S, T | [Overlay](../internals/kernel/overlay.md#cedarview) |
| <a id="hw-cdv-014"></a>HW-CDV-014 | A write to `OVADD` alone turns the overlay on, and after `DOVSTA` bit 31 no read of the picture before was seen | T | [Overlay](../internals/kernel/overlay.md#cedarview) |
| <a id="hw-cdv-015"></a>HW-CDV-015 | Where the video decoder's registers lie, its reset and its row strides; short clips were decoded | S, T | [Decoder record](../internals/video/va-driver.md#decoder-record), [Cedar Trail](../using/limits.md#cedar-trail) |
| <a id="hw-cdv-016"></a>HW-CDV-016 | On the tablets the decoder's power port is closed, so the decoder is on, as at reset | T | [Decoder record](../internals/video/va-driver.md#decoder-record) |
