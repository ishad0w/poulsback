# Pictures for video-decode

Case files of [video-decode.c](../../device/video-decode.c): what a client gives a VA driver for
pictures that belong together, and the checksum of each decoded one. They are data under the root
MIT licence (`LICENSE`), made from pictures that a program draws. `MANIFEST.sha256` pins them. How
the program judges them is in [tests.md](../../../docs/development/tests.md#case-files).

| File | Pictures | What it tests that the ones above do not |
| --- | --- | --- |
| `mpeg2-i-ac.case` | 1 I | AC coefficients: the codes of run and level, the whole inverse transform |
| `mpeg2-p.case` | 4, I and P | prediction from one surface, half-pixel vectors, residuals |
| `mpeg2-b.case` | 7, I, P and B | prediction from two surfaces and their mean; decoding order is not display order |
| `mpeg2-interlaced.case` | 4, I, P and B | interlaced frames: prediction and transform by field, alternate scan |
| `h264-i.case` | 1 I | CAVLC, intra prediction, the integer transform, deblocking inside the picture |
| `h264-p.case` | 4, I and P | quarter-pixel vectors, partitions of a macroblock |
| `h264-p-slices.case` | 4, I and P | three slices a picture, a choice of two references |
| `h264-cabac-i.case` | 1 I | Main profile: CABAC |
| `h264-cabac-p.case` | 4, I and P | CABAC's second table of contexts, two references |
| `h264-cabac-b.case` | 7, I, P and B | two lists of one reference each, so list 0 against list 1 but no order within a list, spatial direct prediction, the third table |
| `h264-b-temporal.case` | 9, I, P and B | temporal direct prediction, B pictures as references, up to four of them kept |
| `h264-weights.case` | 7, I, P and B | a fade: explicit weights in P, implicit ones in B; a reference is in the list three times, and a wrong weight shows for the first and, in few bytes, the second entry, not for the third |
| `h264-high-i.case` | 1 I | High profile: 8x8 transform and 8x8 intra prediction |
| `h264-high-b.case` | 9, I, P and B | the 8x8 transform with all of the above, offsets of the deblocking filter, a reference that is in the list three times, where a wrong weight shows for the second and third entry (picture 6) |
| `h264-high-lists.case` | 4, I, P and B | eight scaling lists of which no two are alike, another chroma offset for Cr than for Cb |
| `h264-640x360.case` | 3, I, P and B | a line of 1024 bytes in the surface, slices that begin within a row, eight rows that are not shown |
| `h264-720p.case` | 3, I, P and B | 1280x720: a line of 2048 bytes, four slices of whole rows |
| `h264-mbaff.case` | 5, I, P and B | interlaced frames in which each pair of macroblocks is coded as frame or as field |
| `mpeg4-i.case` | 1 I | prediction of AC and DC coefficients |
| `mpeg4-p.case` | 4, I and P | vectors, with the rounding that changes from picture to picture; a wrong one can stay within the tolerance |
| `mpeg4-p-packets.case` | 4, I and P | video packets, each a message of its own |
| `mpeg4-partitions.case` | 1, refused | data partitioning: `UNSUPPORTED_PROFILE` |
| `mpeg4-asp-packets.case` | 1, refused | video packets in Advanced Simple profile: `DECODING_ERROR` |
| `mpeg4-gmc.case` | 1, refused | global motion of three warping points: `DECODING_ERROR` |
| `vc1-i.case` | 1 I | Advanced profile, overlapped transform, loop filter |
| `vc1-p.case` | 4, I and P | quarter-pixel vectors, prediction from a filtered picture |

FFmpeg 7.1.6's encoders made the streams of MPEG-2 and MPEG-4, x264 0.164.3095 those of H.264, and a
generator of our own those of VC-1. `mpeg4-gmc.case` is an encoded I picture whose header was
changed afterwards, so that it claims global motion. For the parameters FFmpeg decoded each stream
through VA-API, with a library below it that decodes nothing and writes down the buffers it is
given; then the surfaces in them were numbered from 0.

All but the two named by their size are 176x144. The sums are those of FFmpeg 7.1.6's software
decoder without assembly, with `-idct simple` and the factor `W4` of
`libavcodec/simple_idct_template.c` set to 16384, its true value, so that exact halves are rounded
up:

```sh
ffmpeg -flags +bitexact -idct simple -i STREAM -f rawvideo -pix_fmt nv12 PICTURES
```

The pictures of the Main and High profile cases are also, byte for byte, those of Apple's
VideoToolbox, a decoder whose code is not FFmpeg's, and the encoder's own reconstruction. `h264-high-lists.case` has no such
reconstruction: its scaling lists were written into the stream after the encoder had finished. The
other decoder takes no interlaced pictures, so `h264-mbaff.case` has the encoder's reconstruction
alone. For `mpeg2-interlaced.case` there is no second witness: both its stream and its pictures are
FFmpeg's.

A right decoder may differ from these pictures in MPEG-2 and MPEG-4, and in nothing else. To judge
that, the program needs the pictures, which are too large for this directory.

A file has, little endian: the head (`PBVCASE1`, VA profile, width, height, surfaces, pictures, a
reserved word and a text of 96 bytes), then each picture (64-bit FNV-1a of its NV12 bytes without
padding, surface, parts, judge, steps, VA status, a reserved word) with its parts (buffer type,
size, count, then the bytes, filled up to a multiple of 4). Surfaces in the buffers are their
numbers in the file. Judge 0: the picture is compared; 1: the first field of a frame, compared with
the second one; 2: the driver has to refuse it with the VA status. Steps: predictions in a row up to
the picture and one more, or 0 where every byte has to be right.

No case covers these yet:

- pictures that are single fields, in any codec
- interlaced MPEG-4 and VC-1
- MPEG-2: dual prime, the second table of intra codes, a DC precision above 8 bits, quantiser
  matrices of the stream's own
- H.264: B pictures or the 8x8 transform with CAVLC; spatial direct prediction and explicit weights
  in MBAFF pictures; direct prediction from 4x4 blocks (`direct_8x8_inference_flag` 0); partitions
  below 8x8; constrained intra prediction; deblocking that stops at the edge of a slice
  (`disable_deblocking_filter_idc` 2); explicit weights in B pictures; long-term references; PCM
  macroblocks
- MPEG-4: four vectors in a macroblock, B pictures, quantiser matrices, Advanced Simple pictures
  that are decoded
- VC-1: B pictures, slices, Simple and Main profile
