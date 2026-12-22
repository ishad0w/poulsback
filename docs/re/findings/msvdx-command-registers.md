# MSVDX command registers

This page links the open descriptor and
[validator contract](msvdx-validator-registers.md) (S) to the sources and
selected device observations that inform it. In the facts table, CMDS offsets count from the CMDS
block at `0x1000` of the MSVDX register window, and the codecs' front-end and back-end offsets from
the VEC block at `0x0800`; the MTX port `0x0350` and the offsets in the text below count from the
window itself. RENDEC writes reach the CMDS block and the back-end registers; front-end register
writes give the window offset plus the MTX bus base `0x04800000`.

## Sources

- **AOSP `psb_video` `dfc4b4b`** (Intel and Imagination, MIT-style; Moorestown,
  Medfield and later chips, no Poulsbo identifier): `src/hwdefs/msvdx_cmds_io2.h`,
  `msvdx_vec_{h264,mpeg4,vc1}_reg_io2.h`, `msvdx_mtx_reg_io2.h`, `lldma_defs.h`
  and the LLDMA profile table in `src/psb_cmdbuf.c` (S for those chips).
- **EMGD 1.18** open Linux kernel source (SGX535 family): `drm/emgd/include/msvdx.h` and
  `drm/emgd/video/msvdx/msvdx_init.c` (S).
- **PSB kernel 4.41** `psb_msvdx.c`/`psb_msvdx.h` ([source profile](../sources.md)):
  the render message and firmware ring (S).
- **Project device observations** (T) apply to the paths in
  [scope of device evidence](#scope-of-device-evidence).

## Facts

| Field or descriptor | Reference evidence | Open validator scope (S) |
| --- | --- | --- |
| MTX port `0x0350` is the core DMA data port. | EMGD 1.18 `msvdx.h:59`, `msvdx_init.c:585` (S). AOSP `msvdx_mtx_reg_io2.h:283`, `psb_cmdbuf.c:1145–1215` give later-chip context (S). | H.264 and VC-1 use the port for preload SAVE/RESTORE. |
| H.264 preload, MPEG-4 front-end state and VC-1 preload have separate SAVE and RESTORE LLDMA types. | AOSP `lldma_defs.h:37–43` (S, later chips). | Direction 1 saves to the kernel-owned state page. Direction 0 restores from it. MPEG-4 uses the VEC RAM path. |
| CMDS `0x0014` AUX/MSB buffer base and `0x0018` intra buffer base are addresses. | AOSP `msvdx_cmds_io2.h:619,626` (S, later chips). | The validator checks these bases and backing allowances for the admitted codecs. |
| CMDS `0x0028`/`0x002c` are VC-1 luma/chroma range-map addresses in bits 31:12. `0x0030` holds flags. | AOSP `msvdx_cmds_io2.h:701–715` (S, later chips). | Address and flag words have separate constraints. |
| CMDS `0x0100`–`0x017c` hold 16 luma/chroma reference base pairs. `0x0200`–`0x03fc` hold H.264 weights and offsets. | AOSP `msvdx_cmds_io2.h:165–247` (S, later chips). | The reference pairs need address checks. The weights and offsets are data. |
| H.264 back-end `0x02ec` current-picture and `0x02f8` co-located base are addresses. | AOSP `msvdx_vec_h264_reg_io2.h:563,594` (S, later chips). | Each admitted base needs bounded backing. |
| Reference H.264 producers allocate co-located buffers as `(macroblocks + 100) * 128` bytes, rounded to 4 KiB. The reason for the margin remains open. | AOSP `mrst/psb_H264.c:667`, `pnw_H264.c:603` (S, later chips). | Poulsback requires `(macroblocks + 100) * 128` bytes of room at each base. |
| H.264 front-end `0x0214` names the slice-group map base in the later-chip reference. | AOSP `msvdx_vec_h264_reg_io2.h:341` (S, later chips). | The validator refuses this field. |
| MPEG-4 back-end `0x06ec` parameter and `0x06f8` co-located parameter bases are addresses. | AOSP `msvdx_vec_mpeg4_reg_io2.h:355,369` (S, later chips). | The validator checks the corresponding backing. |
| VC-1 front-end `0x0418`–`0x0420` are bitplane bases, with addresses in bits 31:12. | AOSP `msvdx_vec_vc1_reg_io2.h:278–297` (S, later chips). | The packed-bitplane case uses base 0. The validator refuses bases 1 and 2. |

The [open descriptor validator](../../../src/video/msvdx_validate.c) checks the transfer direction
and replaces the memory-side address in both directions with the kernel-owned state page. SAVE
writes that page from the MTX port or, for MPEG-4, from the front-end state in VEC RAM. RESTORE
reads the page and sends the data back to the corresponding device endpoint.

The MPEG-4 repack retains the VEC RAM offset within the state page.

## VC-1

Every row here comes from AOSP `psb_video` (`src/mrst/psb_VC1.c`, `src/vc1_defs.h`,
`src/hwdefs/`), a Moorestown producer. The table describes the validator's
access limits (S). Device evidence for the packed form concerns base 0.

| Fact | Source | What the validator does with it |
| --- | --- | --- |
| A VC-1 slice starts with a 6-word header (opcode 0x9): luma range-map base with the range-map flag byte in bits 7:0, chroma range-map base, slice parameters, preload SAVE and RESTORE descriptors | `hwdefs/dxva_fw_ctrl.h:80, 99-110`; `mrst/psb_VC1.c:2468-2490` | Required in every codec-2 slice and refused elsewhere; both bases non-zero, 4 KiB aligned, written, with the luma and chroma extents |
| The preload is 12 bytes moved through the MTX DMA port, as the H.264 preload is | `mrst/psb_VC1.c:69-73, 2481-2488` | SAVE/RESTORE point at the kernel state page; at most 0x200 bytes |
| Bitplanes reach the hardware as one packed plane, 4 bits per macroblock (the VA buffer layout), at bitplane base 0 when FE PPS1 bit 29 is 0; bases 1 and 2 belong to the three-plane layout | `vc1_defs.h:51`; `mrst/psb_VC1.c:2372-2389, 2445-2461`; `hwdefs/msvdx_vec_vc1_reg_io2.h:93-100, 278-297` | Bit 29 pinned 0; base 0 required, 4 KiB aligned, one byte per macroblock rounded up to 4 KiB readable (twice the packed size: where the fetch stops is not established); bases 1 and 2 refused |
| Render flag 0x8000 tells the firmware a bitplane is present | `hwdefs/dxva_fw_flags.h:57`; `mrst/psb_VC1.c:2569-2571` | Accepted with codec 2 only |
| The parameter (co-located) buffers hold 128 bytes per macroblock; a second field starts one 4 KiB-rounded picture further | `vc1_defs.h:170`; `mrst/psb_VC1.c:799-804, 1849-1853` | (macroblocks + 1) * 128 bytes of room from every base written |
| The producer gives VC-1 a 1 MiB AUX/MSB buffer | `mrst/psb_VC1.c:66, 487-492, 1992` | 1 MiB of room at the AUX base for codec 2; the extent the hardware uses is not established |
| OPERATING_MODE also packs interlaced (bit 11), overlap (10), CONDOVER (9:8) and PQUANT (4:0) for VC-1 | `hwdefs/msvdx_rendec_vc1_reg_io2.h` (SEQUENCE01) | Inside the allowed mask; one value per picture |

### Scope of device evidence

In a selected [Dell](../../devices/netbooks/dell-inspiron-1210.md#video) Poulsbo ordered-decode comparison
with [Intel's MSVDX image](../sources.md#vendor-msvdx-firmware), not the built-in one (T), H.264
matched all eight frame hashes. The MPEG-2 and MPEG-4 Part 2 clips passed their per-frame error
oracles. Both had a maximum sample difference of two and minimum PSNRs of 69.122 and 61.184 dB,
respectively.

The selected VC-1 Main clip matched 25 frame hashes. The selected Advanced clip matched 30 captured
output hashes from 14 submitted decoder jobs.

These observations cover the exercised clips,
paths and firmware. For VC-1 bitplanes the packed path only exercises
base 0. A whole output comparison leaves the exact fetched byte ranges
unresolved.

### Retained register hypothesis

The validator requires each picture to initialize its own address words (S). The
[retention hypothesis](../register.md#hw-msvdx-h001) concerns the CMDS intra-buffer base at `0x1018`
in a selected H.264 job (H).

When the programmed base differs from the established idle default, retention predicts the
programmed value after picture completion and firmware idle, before the next command, reset or
reload. Reinitialization predicts the idle default. A read at that boundary leaves use in a later
decode unresolved.

A device
experiment follows the [source-backed procedure requirements](../../../AGENTS.md#boundaries).

## How we know this

[Command registers and field grounding](../register.md#hw-msvdx-004),
[per-picture validator contract](../register.md#hw-msvdx-005) and
[retained register state](../register.md#hw-msvdx-h001).
