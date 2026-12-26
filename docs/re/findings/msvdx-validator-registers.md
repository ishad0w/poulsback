# MSVDX validator registers

Every register the [submission validator](../../internals/video/va-driver.md#hardware-decode-path) accepts,
one row per range, with its class and the source of that class. The rows match
`val_regs[]` in `src/video/msvdx_validate.c` one for one;
`tests/unit/test_msvdx_register_table.py` fails when either side has a row the other
lacks. A register outside the table is refused.

The table is the checked admission contract for the open submission
validator (S). Each row's final column identifies its origin.

AOSP
sources explain the selected fields on supported reference hardware.
Device comparisons establish the observed decode only for the checked
codec, picture and path. An unconfirmed field retains its stated
restriction and is not a new qualification.

- **Space:** FE registers are written by REGVALPAIR (offset from the MTX bus base
  0x04800000); RENDEC rows are RENDEC chunk destinations (MSVDX register offsets).
- **Class:**

    - `data` takes any value;
    - `mode` is an enable or mode word whose pinned bits must be 0;
    - `entdec` is an entropy decoder control word whose pinned bits must be 0 and whose codec mode
      (bits 2:0) must equal the picture's codec in OPERATING_MODE;
    - `bound` sets the extents and keeps one value per picture;
    - `address`, `col-cur` and `col-ref` are GPU addresses, each value bounded against a listed BO
      (`col-cur` written, `col-ref` read);
    - `bitplane` is the VC-1 packed bitplane base, a 4 KiB aligned GPU address (the register holds
      bits 31:12) from which one byte per macroblock of the coded picture, rounded up to 4 KiB, must
      be readable.

    RENDEC writes, slice headers (`CMD_HEADER`, `CMD_HEADER_VC1`), `SR_SETUP` and the front end's
    `geometry` writes may not sit inside a conditional-skip body.

    `geometry` covers the picture's macroblock size, its frame, field or MBAFF structure and the
    slice's first macroblock, as the front end and the back end each hold them, and the VC-1
    motion-vector pullback limits. Every slice supplies these values unconditionally, one value per
    register, and they must agree with each other, with the render message and with the checked coded
    size ([slice geometry](#slice-geometry)) before the slice can run. Pinned bits must be 0.

- **Required:** every register of a `yes` row is written by each picture outside a conditional-skip
  body (REGVALPAIR or RENDEC, the same register either way), before the slice that may use it, so no
  value an earlier job left applies.

    Every `entdec`, `bound`, `address`, `col-cur`, `col-ref`, `bitplane` and `geometry` row is
    required, but for the MPEG-4 short-header PPS0: only a slice whose SPS0 enables short video
    headers must write it.

    So are the VC-1 FE PPS1, whose bitplane layout bit selects the bases a job reads, and the MPEG-2
    and MPEG-4 data words that hold the picture coding type or repeat the front end's PPS0.

- **Sources:** "AOSP" is AOSP `psb_video` `dfc4b4b` `src/hwdefs/` (Moorestown and later chips).

    For the rows marked “Poulsbo decode,” the H.264, MPEG-2 and MPEG-4 Part 2 device tests decoded
    bit-exactly or within the normative bounds with these writes. VC-1 decode checks cover the
    packed-bitplane path.

    Bounds beyond the table include the VC-1 header's range-map bases, 1 MiB of AUX/MSB room and 128
    bytes per macroblock in the parameter buffers. See the
    [register sources](msvdx-command-registers.md#vc-1).

| Space | Codecs | Class | First | Last | Pinned bits | Required | Meaning | Source |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| FE | any | data | 0x0700 | 0x07fc | - | - | Inverse-quantiser matrix RAM | Our IQ uploads (MPEG-2, H.264); Poulsbo decode |
| FE | any | entdec | 0x080c | 0x0810 | 0xffffffe0 | yes | Entropy decoder front/back-end control: codec mode (bits 2:0, the picture's codec), profile (bits 4:3); extended mode (bit 5) and the rest off | AOSP `msvdx_vec_reg_io2.h:115, 133-136, 144, 151-152`; Poulsbo decode |
| FE | any | data | 0x08ec | 0x0940 | - | - | VLC table address, width and initial opcode (offsets in VLC RAM, not memory); ends at INITIAL_OPCODE1, the last register named before RENDEC_CONTEXT0 (0x0950) | AOSP `msvdx_vec_reg_io2.h:595, 945, 1027, 1104`; Poulsbo decode |
| FE | H.264 | geometry | 0x0a00 | 0x0a00 | - | yes | H.264 FE SPS0, width | AOSP `msvdx_vec_h264_reg_io2.h:176`; Poulsbo decode |
| FE | H.264 | geometry | 0x0a04 | 0x0a04 | 0x00000070 | yes | H.264 FE PPS0; slice groups (bits 6:4) off, their map base 0x0a14 is never written | AOSP `msvdx_vec_h264_reg_io2.h:213, 220-223, 341`; Poulsbo decode |
| FE | H.264 | geometry | 0x0a08 | 0x0a10 | - | yes | H.264 FE current picture (structure, rows, macroblocks) and slice words 0, 1 (start column and row) | AOSP `msvdx_vec_h264_reg_io2.h:245`; Poulsbo decode |
| FE | H.264 | geometry | 0x0a18 | 0x0a18 | - | yes | H.264 FE slice word 2, start macroblock | AOSP `msvdx_vec_h264_reg_io2.h:348`; Poulsbo decode |
| FE | VC-1 | data | 0x0c00 | 0x0c00 | - | - | VC-1 FE SPS0 | AOSP `msvdx_vec_vc1_reg_io2.h` 0x0400, `mrst/psb_VC1.c:2322` |
| FE | VC-1 | geometry | 0x0c04 | 0x0c04 | - | yes | VC-1 FE PPS0, dimensions, first slice row and frame/field mode | AOSP `msvdx_vec_vc1_reg_io2.h:65-88`, `mrst/psb_VC1.c:2364-2368`; `codec_vc1.c` |
| FE | VC-1 | mode | 0x0c08 | 0x0c08 | 0x20000000 | yes | VC-1 FE PPS1; the three-plane bitplane layout (bit 29) off, so only bitplane base 0 is read; bits 28:26 name the planes present | AOSP `msvdx_vec_vc1_reg_io2.h:93-100`, `vc1_defs.h:51`; unconfirmed |
| FE | VC-1 | data | 0x0c0c | 0x0c0c | - | - | VC-1 FE PPS2 | AOSP `mrst/psb_VC1.c:2391-2412` |
| FE | VC-1 | geometry | 0x0c10 | 0x0c10 | - | yes | VC-1 FE MVD_LITE0, X and frame-height Y pullback limits | AOSP `msvdx_vec_vc1_reg_io2.h:221-229`, `mrst/psb_VC1.c:2424-2425`; `codec_vc1.c` |
| FE | VC-1 | data | 0x0c14 | 0x0c14 | - | - | VC-1 FE MVD_LITE1 | AOSP `mrst/psb_VC1.c:2427-2437` |
| FE | VC-1 | bitplane | 0x0c18 | 0x0c18 | - | yes | VC-1 packed bitplane base 0 (4 bits per macroblock) | AOSP `msvdx_vec_vc1_reg_io2.h:278-283`, `mrst/psb_VC1.c:2445-2461`; unconfirmed |
| FE | MPEG-2 | geometry | 0x0e0c | 0x0e0c | - | yes | MPEG-2 FE PPS0, picture structure | AOSP `msvdx_vec_mpeg2_reg_io2.h:46`; Poulsbo decode |
| FE | MPEG-2 | data | 0x0e10 | 0x0e10 | - | yes | MPEG-2 FE PPS1, picture coding type and motion vector codes | AOSP `msvdx_vec_mpeg2_reg_io2.h`; Poulsbo decode |
| FE | MPEG-2 | geometry | 0x0e14 | 0x0e14 | - | yes | MPEG-2 FE slice, start row | AOSP `msvdx_vec_mpeg2_reg_io2.h:115`; Poulsbo decode |
| FE | MPEG-4 | geometry | 0x0e00 | 0x0e00 | - | yes | MPEG-4 FE SPS0, width and short video header | AOSP `msvdx_vec_mpeg4_reg_io2.h:46`; Poulsbo decode |
| FE | MPEG-4 | geometry | 0x0e04 | 0x0e04 | 0x00000006 | yes | MPEG-4 FE VOP SPS0, height and interlacing; data partitioning (bit 1) and reversible VLC (bit 2) off, so no job may use their bases from 0x0e14; only the firmware writes those | AOSP `msvdx_vec_mpeg4_reg_io2.h:85-93`; Poulsbo decode |
| FE | MPEG-4 | data | 0x0e08 | 0x0e08 | - | yes | MPEG-4 FE VOP PPS0, VOP coding type | AOSP `msvdx_vec_mpeg4_reg_io2.h`; Poulsbo decode |
| FE | MPEG-4 | geometry | 0x0e0c | 0x0e0c | - | - | MPEG-4 FE short-header PPS0, macroblock groups; required with short video headers | AOSP `msvdx_vec_mpeg4_reg_io2.h`; our packing codec_mpeg4.c; unconfirmed |
| FE | MPEG-4 | geometry | 0x0e10 | 0x0e10 | - | yes | MPEG-4 FE slice 0, start column and row | AOSP `msvdx_vec_mpeg4_reg_io2.h:144`; Poulsbo decode |
| RENDEC | any | data | 0x0700 | 0x07fc | - | - | Inverse-quantiser matrix RAM | Our IQ uploads; Poulsbo decode |
| RENDEC | any | entdec | 0x0810 | 0x0810 | 0xffffffe0 | yes | Entropy decoder back-end control: codec mode (bits 2:0, the picture's codec), profile (bits 4:3); extended mode (bit 5) and the rest off | AOSP `msvdx_vec_reg_io2.h:144, 151-152`; Poulsbo decode |
| RENDEC | H.264 | data | 0x0a50 | 0x0ad4 | - | - | H.264 BE field order counts | AOSP `msvdx_vec_h264_reg_io2.h:379`; Poulsbo decode |
| RENDEC | H.264 | geometry | 0x0ad8 | 0x0ae8 | - | yes | H.264 BE SPS0, PPS0, current picture and slice words 0, 1: the front end's words | AOSP `msvdx_vec_h264_reg_io2.h`; our packing codec_h264.c; Poulsbo decode |
| RENDEC | H.264 | col-cur | 0x0aec | 0x0aec | - | yes | H.264 BE current-picture parameter base | AOSP `msvdx_vec_h264_reg_io2.h:563`; Poulsbo decode |
| RENDEC | H.264 | data | 0x0af0 | 0x0af4 | - | - | H.264 BE co-located picture words | AOSP `msvdx_vec_h264_reg_io2.h`; Poulsbo decode |
| RENDEC | H.264 | col-ref | 0x0af8 | 0x0af8 | - | yes | H.264 BE co-located picture base | AOSP `msvdx_vec_h264_reg_io2.h:594`; Poulsbo decode |
| RENDEC | H.264 | data | 0x0afc | 0x0b58 | - | - | H.264 BE reference lists and their inverses | AOSP `msvdx_vec_h264_reg_io2.h:64`; Poulsbo decode |
| RENDEC | VC-1 | data | 0x0c50 | 0x0c50 | - | - | VC-1 BE SPS0 | AOSP `msvdx_vec_vc1_reg_io2.h:306` |
| RENDEC | VC-1 | geometry | 0x0c54 | 0x0c58 | - | yes | VC-1 BE SPS1 and SPS2, effective height and width | AOSP `msvdx_vec_vc1_reg_io2.h:328-340`, `mrst/psb_VC1.c:2151-2158`; `codec_vc1.c` |
| RENDEC | VC-1 | data | 0x0c5c | 0x0c60 | - | - | VC-1 BE parameter words through PPS2 | AOSP `msvdx_vec_vc1_reg_io2.h:342` |
| RENDEC | VC-1 | geometry | 0x0c64 | 0x0c64 | - | yes | VC-1 BE PPS0, frame/field mode | AOSP `msvdx_vec_vc1_reg_io2.h:405-409`; `codec_vc1.c` |
| RENDEC | VC-1 | data | 0x0c68 | 0x0c70 | - | - | VC-1 BE PPS1, MVD0 and MVD1 | AOSP `msvdx_vec_vc1_reg_io2.h:424-471` |
| RENDEC | VC-1 | geometry | 0x0c74 | 0x0c7c | - | yes | VC-1 BE MVD2/MVD3 pullback limits and MVD4 first slice row | AOSP `msvdx_vec_vc1_reg_io2.h:474-491`, `mrst/psb_VC1.c:2212-2217`; `codec_vc1.c` |
| RENDEC | VC-1 | data | 0x0c80 | 0x0c80 | - | - | VC-1 BE MVD5 | AOSP `msvdx_vec_vc1_reg_io2.h:493` |
| RENDEC | VC-1 | col-cur | 0x0cec | 0x0cec | - | yes | VC-1 BE parameter base | AOSP `msvdx_vec_vc1_reg_io2.h`; unconfirmed |
| RENDEC | VC-1 | col-ref | 0x0cf8 | 0x0cf8 | - | yes | VC-1 BE co-located parameter base | AOSP `msvdx_vec_vc1_reg_io2.h`; unconfirmed |
| RENDEC | MPEG-2 | geometry | 0x0e50 | 0x0e54 | - | yes | MPEG-2 BE SPS0 and SPS1, width and height | AOSP `msvdx_vec_mpeg2_reg_io2.h:152`; Poulsbo decode |
| RENDEC | MPEG-2 | data | 0x0e58 | 0x0e5c | - | yes | MPEG-2 BE PPS0 and PPS1 | AOSP `msvdx_vec_mpeg2_reg_io2.h`; Poulsbo decode |
| RENDEC | MPEG-2 | geometry | 0x0e60 | 0x0e64 | - | yes | MPEG-2 BE PPS2, picture structure, and slice, start row | AOSP `msvdx_vec_mpeg2_reg_io2.h`; Poulsbo decode |
| RENDEC | MPEG-4 | geometry | 0x0e50 | 0x0e54 | - | yes | MPEG-4 BE SPS0, short video header, and SPS1, width and height | AOSP `msvdx_vec_mpeg4_reg_io2.h:189`; Poulsbo decode |
| RENDEC | MPEG-4 | data | 0x0e58 | 0x0e58 | - | - | MPEG-4 BE VOP SPS0 | AOSP `msvdx_vec_mpeg4_reg_io2.h`; Poulsbo decode |
| RENDEC | MPEG-4 | geometry | 0x0e5c | 0x0e5c | 0x00000002 | yes | MPEG-4 BE VOP SPS1, interlacing; data partitioning (bit 1) off, as in the FE | AOSP `msvdx_vec_mpeg4_reg_io2.h`; our packing codec_mpeg4.c; Poulsbo decode |
| RENDEC | MPEG-4 | data | 0x0e60 | 0x0e6c | - | - | MPEG-4 BE VOP PPS0, short-header PPS0 and GMC | AOSP `msvdx_vec_mpeg4_reg_io2.h`; Poulsbo decode |
| RENDEC | MPEG-4 | geometry | 0x0e70 | 0x0e70 | - | yes | MPEG-4 BE slice 0, start column and row | AOSP `msvdx_vec_mpeg4_reg_io2.h:315`; Poulsbo decode |
| RENDEC | MPEG-4 | data | 0x0e74 | 0x0e7c | - | - | MPEG-4 BE TRB and TRD | AOSP `msvdx_vec_mpeg4_reg_io2.h`; Poulsbo decode |
| RENDEC | MPEG-4 | col-cur | 0x0eec | 0x0eec | - | yes | MPEG-4 BE parameter base | AOSP `msvdx_vec_mpeg4_reg_io2.h:355`; Poulsbo decode |
| RENDEC | MPEG-4 | col-ref | 0x0ef8 | 0x0ef8 | - | yes | MPEG-4 BE co-located parameter base | AOSP `msvdx_vec_mpeg4_reg_io2.h:369`; Poulsbo decode |
| RENDEC | any | bound | 0x1000 | 0x1008 | - | yes | Display size, coded size, operating mode (stride, codec) | AOSP `msvdx_cmds_io2.h:516, 528`; Poulsbo decode |
| RENDEC | any | address | 0x100c | 0x1014 | - | yes | Reconstructed Y/UV bases, AUX/MSB base | AOSP `msvdx_cmds_io2.h:605, 612, 619`; Poulsbo decode |
| RENDEC | H.264 | address | 0x1018 | 0x1018 | - | yes | Intra buffer base (H.264 reference cache) | AOSP `msvdx_cmds_io2.h:626`; Poulsbo decode |
| RENDEC | MPEG-2 | address | 0x1018 | 0x1018 | - | yes | Intra buffer base | AOSP `msvdx_cmds_io2.h:626`; Poulsbo decode |
| RENDEC | MPEG-4 | address | 0x1018 | 0x1018 | - | yes | Intra buffer base | AOSP `msvdx_cmds_io2.h:626`; Poulsbo decode |
| RENDEC | any | data | 0x101c | 0x1024 | - | - | MC cache configuration, VC-1 intensity, weight denominator | AOSP `msvdx_cmds_io2.h:633, 689`; Poulsbo decode |
| RENDEC | any | address | 0x1028 | 0x102c | - | yes | VC-1 range-map Y/UV bases | AOSP `msvdx_cmds_io2.h:701, 708`; written per picture by every codec |
| RENDEC | any | data | 0x1030 | 0x1034 | - | - | Range-map flags, VC-1 intensity | AOSP `msvdx_cmds_io2.h:715`; Poulsbo decode |
| RENDEC | any | address | 0x1100 | 0x117c | - | yes | 16 reference Y/UV base pairs | AOSP `msvdx_cmds_io2.h:165`; Poulsbo decode |
| RENDEC | H.264 | data | 0x1200 | 0x13fc | - | - | H.264 weights and offsets | AOSP `msvdx_cmds_io2.h:174-247`; Poulsbo decode |
| RENDEC | any | data | 0x1400 | 0x1400 | - | - | Slice parameters | AOSP `msvdx_cmds_io2.h:737`; Poulsbo decode |

## Slice geometry

W and H are the coded size in macroblocks. `slice_geometry_ok` holds each slice to these rules, and
`test_slice_geometry` breaks them one at a time in H.264, MPEG-2 and MPEG-4 slices that pass
unchanged, or leaves a register out.

| Codec | Rule |
| --- | --- |
| H.264 | The five front-end words equal the back end's. SPS0 holds W - 1; the current picture holds the field and MBAFF bits, R - 1 rows and W × R - 1 macroblocks, with R = H / 2 for a field, else H. A field or MBAFF picture has an even H and is not both. The start column and row lie in W × R, in the upper row of a pair under MBAFF, and name the same macroblock as slice word 2. |
| MPEG-2 | The width and height are the frame's, for a field too. Both ends name one picture structure, not 0, and one start row, below H for a frame and H / 2 for a field of an even H. |
| MPEG-4 | Both ends name W, H, the interlacing of `OPERATING_MODE`, one start macroblock inside the picture and one short-header enable. With short headers, the macroblocks per group times the groups fit W × H. |
| VC-1 | Both ends name W, the field's or frame's rows, the frame/field mode of `OPERATING_MODE`, one first row inside the picture and the pullback limits of the display size. |

The render message names the last macroblock of the picture (of the field for H.264; of the frame or
of the field for MPEG-2, where [the right one is open](../../hardware/video-firmware.md#open-items))
and, for H.264, the slice's first; MPEG-2 and MPEG-4 pass 0 there. For VC-1 both macroblocks only
have to lie inside the frame or field, the first not behind the last. The message's MBAFF flag is
the current picture's.

## How we know this

[Register interpretation and supporting observations](../register.md#hw-msvdx-004)
and [validation by picture](../register.md#hw-msvdx-005).

The [table fixture](../../../tests/unit/test_msvdx_register_table.py)
requires every row to agree with the open implementation.
