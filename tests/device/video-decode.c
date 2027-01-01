// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Decodes known pictures with the VA driver's own code and the kernel's video requests, and
 * compares every byte of them. It needs no libva, X server or Mesa on the machine and is made for every core:
 *
 *   gcc -std=c11 -static -pthread -O2 -march=bonnell -Iinclude/uapi/poulsback -Isrc/va \
 *      -Isrc/video -Isrc/raster $(pkg-config --cflags libdrm libva) tests/device/video-decode.c \
 *      src/va/codec_*.c src/va/va_{bob,driver,drm,surface,vpp,x11,xv_wire}.c \
 *      src/video/msvdx_{cmd,proto,vlc,vlc_mpeg4,vlc_vc1,vlc_vc1_codes}.c -o video-decode
 *
 *   video-decode [--device NODE] [--class general|images] [--until info|build|decode]
 *                [--repeat COUNT] [--save FILE] [--stream FILE]
 *                [CASE | --case FILE [--pictures FILE]]
 *
 * --until info only asks what the decoder is; the first such question since the driver was loaded
 * starts the decoder's firmware. build makes everything but does not send it. --save
 * writes the surface's whole buffer, --stream the picture as a stream for another decoder; it needs
 * no device.
 *
 * --case reads pictures that belong together, with the checksum of each one, and --pictures the
 * pictures themselves: they show where a wrong one is wrong, and MPEG-2 and MPEG-4, which leave
 * the inverse transform to the decoder, are judged with them (compare).
 *
 * A picture passes when its bytes and those before and behind it are right, its interrupt came and
 * the decoder was not reset for it. Exit 0: every picture passed; 1: the first failure; 2: a wrong
 * argument; 3: HOLD, the decoder is lost until the machine is restarted. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "poulsback_bo_uapi.h"
#include "poulsback_va.h"
#include "poulsback_video_uapi.h"
#include <drm.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
/* What the buffer holds before the decoder writes; no expected byte has this value. */
#define PATTERN 5u
/* Before the surface and behind the picture's last row, in the same buffer. */
#define GUARD_BYTES 65536u
#define DECODE_TIMEOUT_NS UINT64_C(5000000000)
/* The kernel looks after 2 s for a finished picture whose interrupt it has not got, and completes
 * it. A picture of these sizes takes milliseconds. */
#define LOST_INTERRUPT_NS UINT64_C(1000000000)

#define MAX_SURFACES 32u
#define MAX_PICTURES 512u
#define MAX_PARTS 1024u

struct part {
    VABufferType type;
    uint32_t size, count;
    void *data;
};

struct picture {
    uint32_t surface; /* a place in the sequence's list, as in the parts (name_surfaces) */
    uint32_t part_count;
    const struct part *parts;
    enum { COMPARED, FIRST_FIELD, REFUSED } judge; /* a frame is compared after its second field */
    VAStatus status;                               /* what the driver refuses the picture with */
    /* Predictions in a row up to it and one more, or 0: every byte has to be right. */
    uint32_t steps;
    uint64_t sum;
    const uint8_t *expected; /* NV12 without padding, or NULL: the sum alone */
};

struct sequence {
    const char *what;
    VAProfile profile;
    uint32_t width, height, surface_count, picture_count;
    const struct picture *pictures; /* in the order they are decoded */
    const uint8_t *stream;          /* or NULL */
    uint32_t stream_bytes;
};

static struct {
    const char *node, *save, *stream, *file, *pictures;
    uint32_t class, repeat;
    enum { INFO, BUILD, DECODE } until;
} options = {.node = "/dev/dri/renderD128", .repeat = 1, .until = DECODE};

static void say(const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
}

static _Noreturn void fail(const char *format, ...)
{
    va_list args;

    printf("FAIL: ");
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
    exit(1);
}

/* The kernel sends the decoder nothing more, and neither does the program. */
static _Noreturn void hold(void)
{
    say("HOLD: the decoder is lost, restart the machine");
    exit(3);
}

static bool write_file(const char *path, const uint8_t *bytes, size_t count)
{
    FILE *file = fopen(path, "wb");
    bool written = file && fwrite(bytes, 1, count, file) == count;

    if (file && fclose(file))
        written = false;
    if (written)
        say("%s: %zu bytes", path, count);
    else
        say("%s is not written: %s", path, strerror(errno));
    return written;
}

/* The MPEG-2 intra picture. Every block has a DC coefficient alone, a multiple of 8, and mismatch
 * control adds at most a quarter to a pixel: the exact values are that near to DC / 8. A decoder
 * whose transform errs by less than a quarter makes these bytes; IEEE 1180 alone does not ask it. */

#define MPEG2_COLUMNS 11u
#define MPEG2_ROWS 9u

struct bits {
    uint8_t *bytes;
    uint32_t count;
};

static void put(struct bits *b, uint32_t length, uint32_t value)
{
    while (length--) {
        if (!(b->count & 7u))
            b->bytes[b->count / 8u] = 0;
        b->bytes[b->count / 8u] |= (uint8_t)((value >> length & 1u) << (7u - (b->count & 7u)));
        b->count++;
    }
}

static void start_code(struct bits *b, uint32_t code)
{
    b->count = (b->count + 7u) & ~7u;
    put(b, 32, 0x100u | code);
}

/* ISO/IEC 13818-2 tables B.12 and B.13: length and code of dct_dc_size. */
static const uint8_t dc_codes[2][9][2] = {
    {{3, 4}, {2, 0}, {2, 1}, {3, 5}, {3, 6}, {4, 14}, {5, 30}, {6, 62}, {7, 126}},
    {{2, 0}, {2, 1}, {2, 2}, {3, 6}, {4, 14}, {5, 30}, {6, 62}, {7, 126}, {8, 254}},
};

static void put_dc(struct bits *b, bool chroma, int difference)
{
    const uint32_t magnitude = (uint32_t)abs(difference);
    uint32_t size = 0;

    while (magnitude >> size)
        size++;
    put(b, dc_codes[chroma][size][0], dc_codes[chroma][size][1]);
    put(b, size, difference < 0 ? (1u << size) - 1u - magnitude : magnitude);
    put(b, 2, 2); /* end of block */
}

/* The level of a block: PLANE 0 luma, in blocks of the whole picture, 1 and 2 chroma. Neighbours in
 * both directions, and the planes, differ. */
static uint8_t block_level(uint32_t plane, uint32_t x, uint32_t y)
{
    static const uint8_t step[3][2] = {{37, 101}, {71, 29}, {43, 113}};

    return (uint8_t)(16u + (plane * 90u + x * step[plane][0] + y * step[plane][1]) % 220u);
}

static const struct sequence *mpeg2_intra(void)
{
    enum { WIDTH = 16 * MPEG2_COLUMNS, HEIGHT = 16 * MPEG2_ROWS };
    static uint8_t stream[8192], expected[WIDTH * HEIGHT * 3 / 2];
    static VAPictureParameterBufferMPEG2 pic;
    static VAIQMatrixBufferMPEG2 matrix; /* loads none: the default ones */
    static VASliceParameterBufferMPEG2 slices[MPEG2_ROWS];
    static struct part parts[] = {
        {VAPictureParameterBufferType, sizeof(pic), 1, &pic},
        {VAIQMatrixBufferType, sizeof(matrix), 1, &matrix},
        {VASliceParameterBufferType, sizeof(slices[0]), MPEG2_ROWS, slices},
        {VASliceDataBufferType, 0, 1, NULL},
    };
    static const struct picture picture = {
        .parts = parts, .part_count = COUNT(parts), .expected = expected};
    static struct sequence sequence = {
        .what = "MPEG-2, I picture",
        .profile = VAProfileMPEG2Main,
        .width = WIDTH,
        .height = HEIGHT,
        .surface_count = 1,
        .picture_count = 1,
        .pictures = &picture,
        .stream = stream,
    };
    const uint32_t scale = 2;
    struct bits b = {stream, 0};
    uint32_t data;

    pic.horizontal_size = WIDTH;
    pic.vertical_size = HEIGHT;
    pic.forward_reference_picture = pic.backward_reference_picture = VA_INVALID_SURFACE;
    pic.picture_coding_type = 1;
    pic.f_code = 0xffff;
    pic.picture_coding_extension.bits.picture_structure = 3;
    pic.picture_coding_extension.bits.frame_pred_frame_dct = 1;
    pic.picture_coding_extension.bits.progressive_frame = 1;
    pic.picture_coding_extension.bits.is_first_field = 1;

    start_code(&b, 0xb3); /* sequence */
    put(&b, 12, WIDTH);
    put(&b, 12, HEIGHT);
    put(&b, 8, 0x13);              /* square pixels, 25 pictures a second */
    put(&b, 18, 1000);             /* bit rate */
    put(&b, 14, 0x2000 | 20 << 3); /* buffer size, no matrices */
    start_code(&b, 0xb5);          /* its extension: Main profile, progressive, 4:2:0 */
    put(&b, 16, 0x148a);
    put(&b, 16, 0x0001);
    put(&b, 16, 0);
    start_code(&b, 0); /* picture 0, type I */
    put(&b, 10, 0);
    put(&b, 3, 1);
    put(&b, 16, 0xffff);
    put(&b, 1, 0);
    start_code(&b, 0xb5); /* its extension: the fields of PIC */
    put(&b, 4, 8);
    put(&b, 16, 0xffff);
    put(&b, 14, 0x0d06);
    start_code(&b, 1);
    data = b.count / 8u - 4u;
    for (uint32_t row = 0; row < MPEG2_ROWS; row++) {
        int before[3] = {128, 128, 128};
        uint32_t start;

        if (row)
            start_code(&b, row + 1u);
        start = b.count / 8u - 4u - data;
        put(&b, 5, scale);
        put(&b, 1, 0);
        slices[row] = (VASliceParameterBufferMPEG2){
            .slice_data_offset = start,
            .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
            .macroblock_offset = 38,
            .slice_vertical_position = row,
            .quantiser_scale_code = (int)scale,
        };
        for (uint32_t column = 0; column < MPEG2_COLUMNS; column++) {
            put(&b, 2, 3); /* the next macroblock, intra */
            for (uint32_t block = 0; block < 6; block++) {
                const uint32_t plane = block < 4 ? 0 : block - 3;
                const uint32_t x = plane ? column : column * 2u + (block & 1u);
                const uint32_t y = plane ? row : row * 2u + (block >> 1);
                const uint8_t level = block_level(plane, x, y);

                put_dc(&b, plane, level - before[plane]);
                before[plane] = level;
                for (uint32_t i = 0; i < 64; i++) {
                    const uint32_t px = x * 8u + i % 8u, py = y * 8u + i / 8u;

                    expected[plane ? WIDTH * (HEIGHT + py) + px * 2u + plane - 1u
                                   : WIDTH * py + px] = level;
                }
            }
        }
        b.count = (b.count + 7u) & ~7u;
        slices[row].slice_data_size = b.count / 8u - data - start;
    }
    parts[3].data = stream + data;
    parts[3].size = b.count / 8u - data;
    start_code(&b, 0xb7);
    sequence.stream_bytes = b.count / 8u;
    return &sequence;
}

static const struct {
    const char *name;
    const struct sequence *(*make)(void);
} cases[] = {
    {"mpeg2-i", mpeg2_intra},
};

/* A case file: the head, then each picture with its parts, all little endian. The bytes of a part
 * follow it and are filled up to a multiple of 4. The parts are the buffers that a client gives a
 * VA driver, whose structures hold no pointer and are the same for i386 and amd64. */
struct case_head {
    char magic[8]; /* PBVCASE1 */
    uint32_t profile, width, height, surfaces, pictures, reserved;
    char what[96];
};
struct case_picture {
    uint64_t sum;
    uint32_t surface, parts, judge, steps, status, reserved;
};
struct case_part {
    uint32_t type, size, count;
};
_Static_assert(sizeof(struct case_head) == 128 && sizeof(struct case_picture) == 32, "file");

struct file {
    const char *path;
    uint8_t *bytes;
    size_t size, at;
};

static struct file read_file(const char *path)
{
    struct file f = {.path = path};
    FILE *file = fopen(path, "rb");
    long size = -1;

    if (file && !fseek(file, 0, SEEK_END))
        size = ftell(file);
    if (size < 0 || size > 1 << 30 || fseek(file, 0, SEEK_SET))
        fail("%s: cannot be read", path);
    f.size = (size_t)size;
    f.bytes = malloc(f.size + 1u);
    if (!f.bytes || fread(f.bytes, 1, f.size, file) != f.size)
        fail("%s: cannot be read", path);
    (void)fclose(file);
    return f;
}

static void *take_bytes(struct file *f, size_t count)
{
    void *const bytes = f->bytes + f->at;

    if (count > f->size - f->at)
        fail("%s: ends within a picture", f->path);
    f->at += count;
    return bytes;
}

/* FNV-1a with 64 bits. */
static uint64_t add_sum(uint64_t sum, const uint8_t *bytes, size_t count)
{
    while (count--)
        sum = (sum ^ *bytes++) * UINT64_C(0x100000001b3);
    return sum;
}
#define NO_BYTES UINT64_C(0xcbf29ce484222325)

/* The size of a part, 1 for any, or 0: PROFILE has no such part. */
static size_t part_size(uint32_t profile, uint32_t type)
{
    static const size_t sizes[4][3] = {
        {sizeof(VAPictureParameterBufferMPEG2), sizeof(VAIQMatrixBufferMPEG2),
         sizeof(VASliceParameterBufferMPEG2)},
        {sizeof(VAPictureParameterBufferMPEG4), sizeof(VAIQMatrixBufferMPEG4),
         sizeof(VASliceParameterBufferMPEG4)},
        {sizeof(VAPictureParameterBufferH264), sizeof(VAIQMatrixBufferH264),
         sizeof(VASliceParameterBufferH264)},
        {sizeof(VAPictureParameterBufferVC1), 0, sizeof(VASliceParameterBufferVC1)},
    };
    uint32_t codec;

    switch (profile) {
    case VAProfileMPEG2Simple:
    case VAProfileMPEG2Main:
        codec = 0;
        break;
    case VAProfileMPEG4Simple:
    case VAProfileMPEG4AdvancedSimple:
        codec = 1;
        break;
    case VAProfileH264ConstrainedBaseline:
    case VAProfileH264Main:
    case VAProfileH264High:
        codec = 2;
        break;
    case VAProfileVC1Simple:
    case VAProfileVC1Main:
    case VAProfileVC1Advanced:
        codec = 3;
        break;
    default:
        return 0;
    }
    switch (type) {
    case VAPictureParameterBufferType:
        return sizes[codec][0];
    case VAIQMatrixBufferType:
        return sizes[codec][1];
    case VASliceParameterBufferType:
        return sizes[codec][2];
    case VABitPlaneBufferType:
        return codec == 3;
    case VASliceDataBufferType:
        return 1;
    default:
        return 0;
    }
}

static void name_surface(VASurfaceID *surface, uint32_t count, const VASurfaceID *ids)
{
    if (*surface == VA_INVALID_SURFACE)
        return;
    if (*surface >= count)
        fail("a picture names surface %u of %u", *surface, count);
    if (ids)
        *surface = ids[*surface];
}

/* The surfaces that the parts name are places in a list of COUNT; IDS puts the driver's own there. */
static void name_surfaces(VAProfile profile, const struct part *p, uint32_t count,
                          const VASurfaceID *ids)
{
    const size_t size = p->size;

    if (p->type == VASliceParameterBufferType && size == sizeof(VASliceParameterBufferH264)) {
        VASliceParameterBufferH264 *slices = p->data;

        for (uint32_t i = 0; i < p->count * 32u; i++) {
            name_surface(&slices[i / 32u].RefPicList0[i % 32u].picture_id, count, ids);
            name_surface(&slices[i / 32u].RefPicList1[i % 32u].picture_id, count, ids);
        }
    }
    if (p->type != VAPictureParameterBufferType)
        return;
    if (profile == VAProfileMPEG2Simple || profile == VAProfileMPEG2Main) {
        VAPictureParameterBufferMPEG2 *pic = p->data;

        name_surface(&pic->forward_reference_picture, count, ids);
        name_surface(&pic->backward_reference_picture, count, ids);
    } else if (profile == VAProfileMPEG4Simple || profile == VAProfileMPEG4AdvancedSimple) {
        VAPictureParameterBufferMPEG4 *pic = p->data;

        name_surface(&pic->forward_reference_picture, count, ids);
        name_surface(&pic->backward_reference_picture, count, ids);
    } else if (size == sizeof(VAPictureParameterBufferH264)) {
        VAPictureParameterBufferH264 *pic = p->data;

        name_surface(&pic->CurrPic.picture_id, count, ids);
        for (uint32_t i = 0; i < COUNT(pic->ReferenceFrames); i++)
            name_surface(&pic->ReferenceFrames[i].picture_id, count, ids);
    } else {
        VAPictureParameterBufferVC1 *pic = p->data;

        name_surface(&pic->forward_reference_picture, count, ids);
        name_surface(&pic->backward_reference_picture, count, ids);
        name_surface(&pic->inloop_decoded_picture, count, ids);
    }
}

static struct part *read_parts(struct file *f, const struct case_head *head, uint32_t count)
{
    struct part *parts = calloc(count, sizeof(*parts));

    if (!parts)
        fail("no memory");
    for (uint32_t i = 0; i < count; i++) {
        struct case_part part;
        size_t size;

        memcpy(&part, take_bytes(f, sizeof(part)), sizeof(part));
        size = part_size(head->profile, part.type);
        if (!size || !part.size || (size > 1 && part.size != size) || !part.count ||
            (part.count > 1 && part.type != VASliceParameterBufferType) ||
            part.count > PB_VA_MAX_SLICE_BUFS || part.size > PB_VA_BS_RING_MAX_BYTES)
            fail("%s: a part of type %u with %u times %u bytes", f->path, part.type, part.count,
                 part.size);
        parts[i] = (struct part){(VABufferType)part.type, part.size, part.count, NULL};
        parts[i].data = take_bytes(f, (size_t)part.size * part.count);
        (void)take_bytes(f, -((size_t)part.size * part.count) & 3u);
        name_surfaces((VAProfile)head->profile, &parts[i], head->surfaces, NULL);
    }
    return parts;
}

/* MPEG-2 and MPEG-4 leave the inverse transform to the decoder, the others define every byte. */
static bool may_differ(uint32_t profile)
{
    return profile == VAProfileMPEG2Simple || profile == VAProfileMPEG2Main ||
           profile == VAProfileMPEG4Simple || profile == VAProfileMPEG4AdvancedSimple;
}

/* The pictures of the file FROM, and what they look like from the file PIXELS, if there is one. */
static const struct sequence *read_case(const char *from, const char *pixels)
{
    static struct picture pictures[MAX_PICTURES];
    static struct sequence sequence = {.pictures = pictures};
    struct file f = read_file(from), looks = {.path = pixels};
    const struct case_head *head = take_bytes(&f, sizeof(*head));
    uint32_t bytes;

    if (memcmp(head->magic, "PBVCASE1", sizeof(head->magic)))
        fail("%s: no case file", from);
    if (!part_size(head->profile, VAPictureParameterBufferType) || head->width < 16 ||
        head->width > PB_VA_MAX_WIDTH || head->width % 2 || head->height < 16 ||
        head->height > PB_VA_MAX_HEIGHT || head->height % 2 || !head->surfaces ||
        head->surfaces > MAX_SURFACES || !head->pictures || head->pictures > MAX_PICTURES ||
        !memchr(head->what, 0, sizeof(head->what)))
        fail("%s: profile %u, %ux%u, %u surfaces, %u pictures", from, head->profile, head->width,
             head->height, head->surfaces, head->pictures);
    bytes = head->width * head->height * 3u / 2u;
    if (pixels)
        looks = read_file(pixels);
    sequence.what = head->what;
    sequence.profile = (VAProfile)head->profile;
    sequence.width = head->width;
    sequence.height = head->height;
    sequence.surface_count = head->surfaces;
    sequence.picture_count = head->pictures;
    for (uint32_t i = 0; i < head->pictures; i++) {
        struct picture *p = &pictures[i];
        struct case_picture of;

        memcpy(&of, take_bytes(&f, sizeof(of)), sizeof(of));
        /* A picture has one step more than its references, so at most as many as its number. */
        if (of.surface >= head->surfaces || !of.parts || of.parts > MAX_PARTS ||
            of.judge > REFUSED || of.steps > i + 1u || (of.steps && !may_differ(head->profile)) ||
            (of.judge == REFUSED) != !!of.status)
            fail("%s: picture %u: surface %u, %u parts, judge %u, %u steps, status 0x%x", from,
                 i + 1u, of.surface, of.parts, of.judge, of.steps, of.status);
        /* A first field is compared with the second one, which has to follow. That both are fields
         * is the file's word: a whole frame with this judge is not compared. */
        if (i && p[-1].judge == FIRST_FIELD &&
            (of.judge != COMPARED || of.surface != p[-1].surface))
            fail("%s: picture %u is not the second field of the one before", from, i + 1u);
        if (of.judge == FIRST_FIELD && i + 1u == head->pictures)
            fail("%s: the last picture is a first field", from);
        *p = (struct picture){.surface = of.surface,
                              .part_count = of.parts,
                              .judge = of.judge,
                              .status = (VAStatus)of.status,
                              .steps = of.steps,
                              .sum = of.sum};
        p->parts = read_parts(&f, head, of.parts);
        if (!pixels || p->judge != COMPARED)
            continue;
        p->expected = take_bytes(&looks, bytes);
        if (add_sum(NO_BYTES, p->expected, bytes) != p->sum)
            fail("%s: picture %u is not the one of %s", pixels, i + 1u, from);
    }
    if (f.at != f.size || looks.at != looks.size)
        fail("%s: more bytes than pictures", f.at != f.size ? from : pixels);
    return &sequence;
}

/* The driver's requests on their way to the kernel: the surface's buffer gets its class and its
 * guard, and the video requests and all errors are told. */

static bool within_tolerance; /* a picture passed that is not byte for byte the expected one */
static bool making_surface;
static bool refusal; /* the driver has to refuse the picture, so nothing may be sent */
static struct {
    int64_t offset;
    uint8_t *cpu;
} surface_maps[MAX_SURFACES]; /* where the driver sees a surface: GUARD_BYTES into its buffer */
static uint32_t surface_map_count;
static struct {
    uint32_t va, bytes;
} buffers[256]; /* by handle */

static void tell_submit(const struct poulsback_video_submit *s)
{
    const struct poulsback_video_bo *bos = (const struct poulsback_video_bo *)(uintptr_t)s->bos;

    say("SUBMIT: context %u, %u messages at 0x%x of buffer %u, %u buffers", s->context_id,
        s->msg_count, s->msg_offset, s->cmd_bo_handle, s->bo_count);
    for (uint32_t i = 0; i < s->bo_count; i++) {
        const uint32_t handle = bos[i].handle;

        if (handle < COUNT(buffers))
            say("  buffer %u: 0x%08x, %u bytes, %s", handle, buffers[handle].va,
                buffers[handle].bytes,
                bos[i].flags & POULSBACK_VIDEO_BO_WRITE ? "written" : "read");
    }
}

static int told_ioctl(int fd, unsigned long request, void *arg)
{
    const bool create = request == DRM_IOCTL_PB_BO_CREATE;
    int ret;

    if (create && making_surface) {
        struct poulsback_bo_create *bo = arg;

        bo->bo_class = options.class;
        bo->size += 2u * GUARD_BYTES;
    }
    if (request == DRM_IOCTL_PB_VIDEO_SUBMIT) {
        tell_submit(arg);
        if (refusal)
            fail("the driver sends a picture that it has to refuse");
        if (options.until == BUILD) {
            say("PASS: built, not sent");
            exit(0);
        }
    }
    ret = ioctl(fd, request, arg);
    if (ret) {
        const int error = errno;

        if (error != EINTR)
            say("%s: %s",
                create                                 ? "BO_CREATE"
                : request == DRM_IOCTL_PB_VIDEO_INFO   ? "VIDEO_INFO"
                : request == DRM_IOCTL_PB_VIDEO_SUBMIT ? "SUBMIT"
                : request == DRM_IOCTL_SYNCOBJ_WAIT    ? "the fence"
                                                       : "another request",
                strerror(error));
        errno = error;
    } else if (create) {
        struct poulsback_bo_create *bo = arg;

        if (making_surface) {
            surface_maps[surface_map_count++].offset = (int64_t)bo->mmap_offset;
            bo->gpu_va += GUARD_BYTES;
            bo->size -= GUARD_BYTES;
        }
        if (bo->handle < COUNT(buffers)) {
            buffers[bo->handle].va = (uint32_t)bo->gpu_va;
            buffers[bo->handle].bytes = (uint32_t)bo->size;
        }
    } else if (request == DRM_IOCTL_PB_VIDEO_INFO) {
        const struct poulsback_video_info *i = arg;

        say("VIDEO_INFO: caps 0x%x chip 0x%04x core 0x%08x revision 0x%08x strides 0x%x failed %u "
            "busy %llu ns resets %u limits %u %u",
            i->caps, i->chip_id, i->core_id, i->core_rev, i->stride_mask, i->failed_count,
            (unsigned long long)i->busy_ns, i->reset_gen, i->max_msgs, i->max_cmd_bytes);
    } else if (request == SYNC_IOC_FILE_INFO) {
        say("the fence: status %d", ((const struct sync_file_info *)arg)->status);
    }
    return ret;
}

static void *plain_mmap(void *at, size_t bytes, int protection, int flags, int fd, int64_t offset)
{
    uint32_t i = 0;
    void *map;

    while (i < surface_map_count && surface_maps[i].offset != offset)
        i++;
    if (i == surface_map_count)
        return mmap(at, bytes, protection, flags, fd, (off_t)offset);
    map = mmap(at, bytes + GUARD_BYTES, protection, flags, fd, (off_t)offset);
    if (map == MAP_FAILED)
        return map;
    surface_maps[i].cpu = (uint8_t *)map + GUARD_BYTES;
    return surface_maps[i].cpu;
}

static int plain_munmap(void *at, size_t bytes)
{
    for (uint32_t i = 0; i < surface_map_count; i++)
        if (at == surface_maps[i].cpu)
            return munmap(surface_maps[i].cpu - GUARD_BYTES, bytes + GUARD_BYTES);
    return munmap(at, bytes);
}

static int plain_close(int fd)
{
    return close(fd);
}

static int clock_ns(uint64_t *ns)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return -1;
    *ns = (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
    return 0;
}

static int poll_sync_file(int fd, int timeout_ms)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    const int ret = poll(&p, 1, timeout_ms);

    return ret < 0 ? -errno : ret;
}

static const struct pb_va_drm_syscalls calls = {
    .ioctl_fn = told_ioctl,
    .mmap_fn = plain_mmap,
    .munmap_fn = plain_munmap,
    .close_fn = plain_close,
    .clock_ns_fn = clock_ns,
    .poll_sync_file_fn = poll_sync_file,
};

/* The driver's ways to the 3D core and to X, which the program leaves out. */

int pb_va_draw_nv12(void *user, int drm_fd, void **state, const struct pb_va_draw *draw)
{
    (void)user, (void)drm_fd, (void)state, (void)draw;
    return -EOPNOTSUPP;
}

int pb_va_draw_bob(void *user, int drm_fd, void **state, const struct pb_va_bob_draw *bob)
{
    (void)user, (void)drm_fd, (void)state, (void)bob;
    return -EOPNOTSUPP;
}

int pb_va_draw_bob_check(void *user, void *state, bool wait)
{
    (void)user, (void)state, (void)wait;
    return -EOPNOTSUPP;
}

void pb_va_draw_release(void *user, void *state)
{
    (void)user, (void)state;
}

const struct pb_va_x11_ops *pb_va_x11_xcb_ops(void)
{
    return NULL;
}

static void driver_error(VADriverContextP va, const char *message)
{
    (void)va;
    printf("%s", message);
}

static void check(VAStatus status, const char *what)
{
    if (status != VA_STATUS_SUCCESS)
        fail("%s: VA status 0x%x", what, (unsigned)status);
}

/* A picture without EXPECTED has the right sum or not.
 *
 * H.264 and VC-1 define every byte. MPEG-2 and MPEG-4 leave the inverse transform to the decoder,
 * within IEEE 1180: for the random blocks of its test it is off by at most 1 from the exact one, and
 * by 0.02 in the mean square. The limits here are chosen after that: twice and four times as much
 * for two decoders, and for STEPS predictions in a row STEPS times and the square of it. They are
 * not proved by it, as the blocks of a picture are not random: a right decoder may be outside where
 * many values are exact halves, and a fault that changes the last bit alone, as a wrong rounding of
 * vectors, may be inside. */
static bool compare_picture(const struct sequence *q, const struct picture *p,
                            const struct pb_va_surface *s)
{
    const uint32_t bytes = q->width * q->height * 3u / 2u;
    uint32_t wrong = 0, largest = 0, untouched = 0;
    uint64_t squares[2] = {0, 0}, sum = NO_BYTES;
    bool right;

    for (uint32_t i = 0; i < bytes; i++) {
        const uint32_t x = i % q->width, row = i / q->width;
        const bool chroma = row >= q->height;
        const uint32_t y = row - (chroma ? q->height : 0);
        const uint8_t got =
            ((const uint8_t *)s->bo.cpu)[(chroma ? s->chroma_offset : 0) + y * s->stride + x];
        uint32_t off;

        untouched += got == PATTERN;
        sum = add_sum(sum, &got, 1);
        if (!p->expected)
            continue;
        off = (uint32_t)abs((int)got - (int)p->expected[i]);
        if (!off)
            continue;
        if (off > largest)
            largest = off;
        squares[chroma] += off * off;
        if (wrong++ < 10)
            say("  %s x %u y %u: 0x%02x, expected 0x%02x",
                !chroma  ? "Y"
                : x & 1u ? "V"
                         : "U",
                chroma ? x / 2u : x, y, got, p->expected[i]);
    }
    if (!p->expected) {
        right = sum == p->sum;
        say("picture: sum %016llx, expected %016llx; %u of %u bytes hold the pattern",
            (unsigned long long)sum, (unsigned long long)p->sum, untouched, bytes);
        say("judged by the checksum");
        if (!right && p->steps)
            say("another inverse transform may be right, too: --pictures tells");
        return right;
    }
    say("picture: %u of %u bytes differ, by %u at most; %u hold the pattern", wrong, bytes, largest,
        untouched);
    if (!p->steps) {
        say("judged with the picture: no byte may differ");
        return !wrong;
    }
    say("judged with the picture: mean square %.4f and %.4f; allowed: %.2f, and %u at most",
        (double)squares[0] / (bytes / 3u * 2u), (double)squares[1] / (bytes / 3u),
        0.08 * p->steps * p->steps, 2u * p->steps);
    right = largest <= 2u * p->steps;
    for (uint32_t chroma = 0; chroma < 2; chroma++)
        right = right && squares[chroma] * 100u <=
                             (uint64_t)8 * p->steps * p->steps * (bytes / 3u * (2u - chroma));
    within_tolerance |= right && wrong;
    return right;
}

/* False: a byte before the surface or behind its last row is changed. */
static bool compare_around(const struct sequence *q, const struct pb_va_surface *s)
{
    const uint8_t *const got = s->bo.cpu;
    const uint32_t rows = s->chroma_offset / s->stride, end = s->chroma_offset * 3u / 2u;
    uint32_t beside = 0, below = 0, before = 0, behind = 0;

    for (uint32_t at = 0; at < end; at++) {
        const bool chroma = at >= s->chroma_offset;

        if (at / s->stride - (chroma ? rows : 0) >= q->height >> chroma)
            below += got[at] != PATTERN;
        else if (at % s->stride >= q->width)
            beside += got[at] != PATTERN;
    }
    for (uint32_t at = 0; at < GUARD_BYTES; at++) {
        if (got[(int)at - (int)GUARD_BYTES] == PATTERN)
            continue;
        if (!before++)
            say("  changed %u bytes before the surface", GUARD_BYTES - at);
    }
    for (uint32_t at = end; at < s->bo.size; at++) {
        if (got[at] == PATTERN)
            continue;
        if (!behind++)
            say("  changed %u bytes behind the last row", at - end);
    }
    say("changed around it: %u bytes beside, %u below to the 32nd row, %u of %u before, "
        "%u of %u behind",
        beside, below, before, GUARD_BYTES, behind, s->bo.size - end);
    return !before && !behind;
}

static struct poulsback_video_info ask(int fd)
{
    struct poulsback_video_info info = {.abi = POULSBACK_VIDEO_ABI};

    if (told_ioctl(fd, DRM_IOCTL_PB_VIDEO_INFO, &info))
        fail("the kernel offers no decoder");
    return info;
}

struct decoder {
    int fd;
    struct VADriverContext va;
    const struct VADriverVTable *vt;
    VAContextID context;
    VASurfaceID surfaces[MAX_SURFACES];
};

static void refuse_picture(struct decoder *d, const struct picture *p, VABufferID *ids)
{
    VAStatus status = d->vt->vaBeginPicture(&d->va, d->context, d->surfaces[p->surface]);

    if (status == VA_STATUS_SUCCESS) {
        VAStatus last;

        status = d->vt->vaRenderPicture(&d->va, d->context, ids, (int)p->part_count);
        last = d->vt->vaEndPicture(&d->va, d->context);
        if (status == VA_STATUS_SUCCESS)
            status = last;
    }
    if (status != p->status)
        fail("the driver has to refuse the picture with VA status 0x%x and says 0x%x",
             (unsigned)p->status, (unsigned)status);
    say("refused as it has to be: VA status 0x%x", (unsigned)status);
}

/* What is wrong with it, or "". */
static const char *decode_picture(struct decoder *d, const struct sequence *q,
                                  const struct picture *p, VABufferID *ids)
{
    const VASurfaceID surface = d->surfaces[p->surface];
    const struct pb_va_surface *s = pb_va_lookup_surface(d->va.pDriverData, surface);
    uint64_t start = 0, end = 0;
    bool right = true;
    VAStatus status;

    /* The second field of a frame goes between the lines of the first one. */
    if (p == q->pictures || p[-1].judge != FIRST_FIELD)
        memset((uint8_t *)s->bo.cpu - GUARD_BYTES, PATTERN, s->bo.size + GUARD_BYTES);
    check(d->vt->vaBeginPicture(&d->va, d->context, surface), "vaBeginPicture");
    check(d->vt->vaRenderPicture(&d->va, d->context, ids, (int)p->part_count), "vaRenderPicture");
    (void)clock_ns(&start);
    status = d->vt->vaEndPicture(&d->va, d->context);
    if (status != VA_STATUS_SUCCESS && ask(d->fd).caps & POULSBACK_VIDEO_CAP_WEDGED)
        hold();
    check(status, "vaEndPicture");
    say("wait for the decoder");
    status = d->vt->vaSyncSurface2(&d->va, surface, DECODE_TIMEOUT_NS);
    (void)clock_ns(&end);
    say("%s, %ux%u, %.3f ms", q->what, q->width, q->height, (double)(end - start) / 1e6);
    if (p->judge == COMPARED) {
        say("compare the surface");
        right = compare_picture(q, p, s);
        right = compare_around(q, s) && right;
    }
    if (options.save)
        (void)write_file(options.save, s->bo.cpu, s->bo.size);
    if (ask(d->fd).caps & POULSBACK_VIDEO_CAP_WEDGED)
        hold();
    if (status == VA_STATUS_ERROR_TIMEDOUT) {
        say("the decoder did not finish");
        hold();
    }
    check(status, "the decoder");
    if (end - start >= LOST_INTERRUPT_NS)
        return right ? "the interrupt was lost"
                     : "the picture is wrong, and the interrupt was lost";
    return right ? "" : "the picture is wrong";
}

static void decode(const struct sequence *q, int fd, struct poulsback_video_info before)
{
    static VABufferID ids[MAX_PARTS];
    struct pb_va_ops ops = pb_va_drm_make_ops(&calls);
    struct VADriverVTable vt = {0};
    struct decoder d = {.fd = fd, .va = {.vtable = &vt, .error_callback = driver_error}, .vt = &vt};
    uint32_t rounds = options.repeat;
    VAConfigID config;

    ops.draw_nv12 = NULL;
    ops.draw_release = NULL;
    ops.draw_bob = NULL;
    ops.draw_bob_check = NULL;
    say("start the VA driver");
    check(pb_va_init_with_ops(&d.va, fd, &ops), "the VA driver");
    say("%u surfaces of the class %s", q->surface_count, options.class ? "images" : "general");
    check(vt.vaCreateConfig(&d.va, q->profile, VAEntrypointVLD, NULL, 0, &config), "the profile");
    making_surface = true;
    check(vt.vaCreateSurfaces(&d.va, (int)q->width, (int)q->height, VA_RT_FORMAT_YUV420,
                              (int)q->surface_count, d.surfaces),
          "the surfaces");
    making_surface = false;
    for (uint32_t i = 0; i < q->surface_count; i++) {
        const struct pb_va_surface *s = pb_va_lookup_surface(d.va.pDriverData, d.surfaces[i]);

        say("  0x%08x, stride %u, chroma at 0x%x, %u bytes", s->bo.gpu_va, s->stride,
            s->chroma_offset, s->bo.size);
    }
    for (uint32_t i = 0; i < q->picture_count; i++)
        for (uint32_t k = 0; k < q->pictures[i].part_count; k++)
            name_surfaces(q->profile, &q->pictures[i].parts[k], q->surface_count, d.surfaces);
    say("a context with its tables");
    check(vt.vaCreateContext(&d.va, config, (int)q->width, (int)q->height, VA_PROGRESSIVE,
                             d.surfaces, (int)q->surface_count, &d.context),
          "the context");
    for (uint32_t number = 0; number < rounds * q->picture_count; number++) {
        const struct picture *p = &q->pictures[number % q->picture_count];
        struct poulsback_video_info after;
        const char *wrong = "";
        bool disturbed;

        say("picture %u of %u: fill the surface, build the commands and send them", number + 1u,
            rounds * q->picture_count);
        for (uint32_t i = 0; i < p->part_count; i++)
            check(vt.vaCreateBuffer(&d.va, d.context, p->parts[i].type, p->parts[i].size,
                                    p->parts[i].count, p->parts[i].data, &ids[i]),
                  "a parameter buffer");
        refusal = p->judge == REFUSED;
        if (refusal)
            refuse_picture(&d, p, ids);
        else
            wrong = decode_picture(&d, q, p, ids);
        after = ask(fd);
        disturbed =
            after.reset_gen != before.reset_gen || after.failed_count != before.failed_count;
        if (*wrong)
            fail("%s%s", wrong, disturbed ? "; the decoder was reset, or a picture failed" : "");
        /* A picture of another program may have left the decoder in need of a reset, which comes
         * before the next one (msvdx_validate_switch_needs_reload). VIDEO_INFO does not tell that
         * from a picture that was sent twice, so one more round has to do without. */
        if (!number && after.reset_gen == before.reset_gen + 1u &&
            after.failed_count == before.failed_count) {
            say("the decoder was reset once, maybe for what it did before; if this picture was sent "
                "twice, the kernel log has MSVDX CMD_FAILED: one more round");
            rounds++;
        } else if (disturbed) {
            fail("the decoder was reset, or a picture failed");
        }
        before = after;
        for (uint32_t i = 0; i < p->part_count; i++)
            check(vt.vaDestroyBuffer(&d.va, ids[i]), "vaDestroyBuffer");
    }
    check(vt.vaTerminate(&d.va), "vaTerminate");
}

static _Noreturn void usage(void)
{
    fprintf(stderr, "usage: video-decode [--device NODE] [--class general|images] "
                    "[--until info|build|decode] [--repeat COUNT] [--save FILE] [--stream FILE] "
                    "[CASE | --case FILE [--pictures FILE]]\ncases:");
    for (size_t i = 0; i < COUNT(cases); i++)
        fprintf(stderr, " %s", cases[i].name);
    fputc('\n', stderr);
    exit(2);
}

static uint32_t choice(const char *word, const char *const *words, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        if (!strcmp(word, words[i]))
            return i;
    usage();
}

int main(int argc, char **argv)
{
    static const char *const classes[] = {"general", "images"};
    static const char *const steps[] = {"info", "build", "decode"};
    struct poulsback_video_info info;
    const struct sequence *sequence;
    size_t chosen = 0;
    bool named = false;
    int fd;

    for (int i = 1; i < argc; i++) {
        const char *const option = argv[i], *const value = argv[i + 1];

        if (option[0] != '-') {
            for (chosen = 0; chosen < COUNT(cases) && strcmp(option, cases[chosen].name);)
                chosen++;
            if (chosen == COUNT(cases))
                usage();
            named = true;
            continue;
        }
        if (!value)
            usage();
        if (!strcmp(option, "--device"))
            options.node = value;
        else if (!strcmp(option, "--class"))
            options.class = choice(value, classes, COUNT(classes)) ? POULSBACK_BO_CLASS_2D
                                                                   : POULSBACK_BO_CLASS_GENERAL;
        else if (!strcmp(option, "--until"))
            options.until = choice(value, steps, COUNT(steps));
        else if (!strcmp(option, "--repeat"))
            options.repeat = (uint32_t)strtoul(value, NULL, 10);
        else if (!strcmp(option, "--save"))
            options.save = value;
        else if (!strcmp(option, "--stream"))
            options.stream = value;
        else if (!strcmp(option, "--case"))
            options.file = value;
        else if (!strcmp(option, "--pictures"))
            options.pictures = value;
        else
            usage();
        i++;
    }
    if (!options.repeat || options.repeat > UINT32_MAX / MAX_PICTURES - 1u ||
        (options.file ? options.stream || named : !!options.pictures))
        usage();
    sequence = options.file ? read_case(options.file, options.pictures) : cases[chosen].make();
    if (options.stream)
        return !write_file(options.stream, sequence->stream, sequence->stream_bytes);
    say("open %s and ask for the decoder", options.node);
    fd = open(options.node, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        fail("%s: %s", options.node, strerror(errno));
    info = ask(fd);
    if (info.caps & POULSBACK_VIDEO_CAP_WEDGED)
        hold();
    if (!(info.caps & POULSBACK_VIDEO_CAP_FW_READY))
        fail("the decoder is not ready");
    if (options.until != INFO)
        decode(sequence, fd, info);
    say(within_tolerance ? "PASS, within the tolerance" : "PASS");
    return 0;
}
