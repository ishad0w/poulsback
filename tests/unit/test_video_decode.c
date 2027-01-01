// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* tests/device/video-decode.c on a kernel without hardware: each picture's submission passes the
 * kernel's validator, names the stream's slices and the pictures it predicts from, right pictures
 * pass, and each fault is found. Of a case file the kernel here knows the parameters alone, so it
 * writes pictures of its own, and a copy of the file gets their sums. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "msvdx_validate.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_va.h"
#include "poulsback_video_uapi.h"
#include <drm.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fake_ioctl(int fd, unsigned long request, void *arg);
static void *fake_mmap(void *at, size_t bytes, int protection, int flags, int fd, off_t offset);
static int fake_munmap(void *at, size_t bytes);
static int fake_clock(clockid_t clock, struct timespec *now);

#define ioctl fake_ioctl
#define mmap fake_mmap
#define munmap fake_munmap
#define clock_gettime fake_clock
#define main video_decode
#include "../device/video-decode.c"
#undef main
#undef clock_gettime
#undef munmap
#undef mmap
#undef ioctl

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
            exit(4);                                                                               \
        }                                                                                          \
        ++checks;                                                                                  \
    } while (0)

static enum fault {
    NONE,
    NOT_READY,
    BYTE,     /* one byte of chroma is off by one */
    BY_THREE, /* or by three, in the last picture */
    ALL,      /* all of brightness is off by one */
    COLOUR,   /* or all of chroma is */
    /* In the second picture, which has two steps: */
    AT_PEAK,     /* a byte is off by the most that is allowed, */
    OVER_PEAK,   /* or by one more */
    AT_MEAN,     /* as many bytes of both planes are off by one as the mean square allows, */
    OVER_LUMA,   /* or one more of brightness, */
    OVER_CHROMA, /* or of chroma */
    NOTHING,     /* the fence signals but nothing was written */
    ROWS,        /* the rows below the picture, up to the 32nd, are written: allowed */
    BEHIND,      /* one byte behind them is written */
    BEFORE,      /* one byte before the surface is written */
    FIRST,       /* the first byte of the guard there is */
    LAST,        /* the last one is */
    FENCE,       /* the job fails */
    SLOW,        /* and does not end */
    LATE,        /* its interrupt is lost, and the kernel completes it after two seconds */
    SECOND,      /* or after one */
    HELD,        /* the job never ends, and the kernel gives the decoder up */
    BUSY,        /* so it was given up while the picture was built */
    LOST,        /* and before the program started */
    SWITCH,      /* the job before asked for a reset, which comes before the first picture */
    TWO,         /* it asked for two of them, */
    THREE,       /* or three */
    BOTH,        /* or a picture failed beside the one */
    RESENT,      /* each picture is sent twice, with a reset between */
    AGAIN,       /* the third one is */
    FAILED,      /* another client's picture failed meanwhile */
    BYTE_FAILED, /* it did, and a byte is off by one, too */
    BYTE_LATE,   /* or the interrupt is lost, and a byte is */
} fault;
/* What the kernel tells of the decoder. */
static uint32_t submits, resets = 7, failed = 3, waited;
static bool held;
/* What the program decodes. It is read before the fork and has the same place after it. */
static const struct sequence *sequence;
static const struct picture *current;
static const uint8_t
    *looks[MAX_PICTURES]; /* also of the pictures the program has only the sums of */
/* The picture is written when somebody waits for it. */
static uint8_t *target;
static uint32_t stride, chroma_at;
static uint8_t *surface_cpu[MAX_SURFACES];  /* in the order they are made */
static uint8_t *surface_copy[MAX_SURFACES]; /* as the decoder left it */

/* What every platform offers. */
#define STRIDES                                                                                    \
    (POULSBACK_VIDEO_STRIDE_512 | POULSBACK_VIDEO_STRIDE_1024 | POULSBACK_VIDEO_STRIDE_2048 |      \
     POULSBACK_VIDEO_STRIDE_4096)
#define FIRST_VA 0x60000000u
#define VA_STEP 0x400000u
static struct {
    uint32_t bytes, class;
    uint8_t *cpu;
} bo[128];                    /* by handle */
static uint32_t bo_count = 1; /* handle 0 is none */

static uint32_t word(const uint8_t *at)
{
    uint32_t value;

    memcpy(&value, at, 4);
    return value;
}

/* The bitstream descriptors of the command buffer point at the picture's slices, in order. */
static void check_slices(const struct picture *p, const uint8_t *cmd, uint32_t bytes)
{
    uint32_t at = bytes / 8u * 6u;

    for (uint32_t i = 0; i + 1u < p->part_count; i++) {
        const VASliceParameterBufferMPEG2 *slices = p->parts[i].data;
        const uint8_t *data = p->parts[i + 1u].data;

        if (p->parts[i].type != VASliceParameterBufferType)
            continue;
        CHECK(p->parts[i + 1u].type == VASliceDataBufferType);
        for (uint32_t k = 0; k < p->parts[i].count; k++) {
            uint32_t from, handle, left = slices[k].slice_data_size;

            data = p->parts[i + 1u].data;
            data += slices[k].slice_data_offset;
            while (left) { /* one descriptor or more */
                while (at < bytes / 8u * 7u && word(cmd + at + 8) != 0x820u)
                    at += MSVDX_LLDMA_DESC_BYTES;
                CHECK(at < bytes / 8u * 7u);
                from = word(cmd + at + 24) - FIRST_VA;
                handle = from / VA_STEP;
                const uint32_t size = word(cmd + at + 4) & 0xffffu;

                CHECK(size && size <= left && handle < bo_count);
                CHECK(!memcmp(bo[handle].cpu + from % VA_STEP, data, size));
                left -= size;
                CHECK(word(cmd + at + 4) >> 31 == !left); /* the list ends with the slice */
                data += size;
                at += MSVDX_LLDMA_DESC_BYTES;
            }
        }
    }
}

static uint32_t slice_count(const struct picture *p)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < p->part_count; i++)
        count += p->parts[i].type == VASliceParameterBufferType ? p->parts[i].count : 0;
    return count;
}

static bool is_mpeg2(void)
{
    return sequence->profile == VAProfileMPEG2Main || sequence->profile == VAProfileMPEG2Simple;
}

/* The surfaces a picture predicts from, a bit for each, as the file has them. */
static uint32_t references[MAX_PICTURES];

static uint32_t bit(VASurfaceID place)
{
    return place == VA_INVALID_SURFACE ? 0 : 1u << place;
}

/* What the lists of its slices name. The picture keeps more references than that for later ones. */
static uint32_t h264_references(const struct picture *p)
{
    uint32_t found = 0;

    for (uint32_t i = 0; i < p->part_count; i++) {
        const VASliceParameterBufferH264 *slices = p->parts[i].data;

        if (p->parts[i].type != VASliceParameterBufferType)
            continue;
        for (uint32_t k = 0; k < p->parts[i].count; k++) {
            const uint32_t type = slices[k].slice_type % 5u; /* 0: P, 1: B */

            for (uint32_t n = 0; type < 2u && n <= slices[k].num_ref_idx_l0_active_minus1; n++)
                found |= bit(slices[k].RefPicList0[n].picture_id);
            for (uint32_t n = 0; type == 1u && n <= slices[k].num_ref_idx_l1_active_minus1; n++)
                found |= bit(slices[k].RefPicList1[n].picture_id);
        }
    }
    return found;
}

static void find_references(void)
{
    for (uint32_t i = 0; i < sequence->picture_count; i++) {
        const struct picture *p = &sequence->pictures[i];
        const void *data = p->parts[0].data;

        CHECK(p->parts[0].type == VAPictureParameterBufferType);
        if (is_mpeg2()) {
            const VAPictureParameterBufferMPEG2 *pic = data;

            references[i] =
                bit(pic->forward_reference_picture) | bit(pic->backward_reference_picture);
            CHECK(!!references[i] == (pic->picture_coding_type != 1));
        } else if (p->parts[0].size == sizeof(VAPictureParameterBufferMPEG4)) {
            const VAPictureParameterBufferMPEG4 *pic = data;

            references[i] =
                bit(pic->forward_reference_picture) | bit(pic->backward_reference_picture);
        } else if (p->parts[0].size == sizeof(VAPictureParameterBufferVC1)) {
            const VAPictureParameterBufferVC1 *pic = data;

            references[i] =
                bit(pic->forward_reference_picture) | bit(pic->backward_reference_picture);
        } else {
            references[i] = h264_references(p);
        }
    }
}

static uint8_t *row_of(uint8_t *surface, uint32_t y)
{
    const uint32_t height = sequence->height;

    return surface + (y < height ? y * stride : chroma_at + (y - height) * stride);
}

/* The surface has PATTERN before a picture, and a reference is as the decoder left it. */
static void check_surface(uint32_t place, bool write)
{
    const uint32_t end = chroma_at * 3u / 2u;

    if (write) {
        CHECK(place == current->surface);
        if (current != sequence->pictures && current[-1].judge == FIRST_FIELD) {
            CHECK(surface_copy[place] && !memcmp(surface_cpu[place], surface_copy[place], end));
            return;
        }
        for (int k = -(int)GUARD_BYTES; k < (int)(end + GUARD_BYTES); k++)
            CHECK(surface_cpu[place][k] == PATTERN);
        return;
    }
    CHECK(surface_copy[place] && !memcmp(surface_cpu[place], surface_copy[place], end));
}

/* The commands name the picture's two planes, and nothing in the guard before them. */
static void check_place(const uint8_t *cmd, uint32_t bytes, uint32_t surface)
{
    const uint32_t luma = surface + GUARD_BYTES, chroma = luma + chroma_at;
    bool lumas = false, chromas = false;

    for (uint32_t at = 0; at + 4u <= bytes; at += 4) {
        const uint32_t value = word(cmd + at);

        CHECK(value < surface || value >= luma);
        lumas |= value == luma;
        chromas |= value == chroma;
    }
    CHECK(lumas && chromas);
}

static int submit(const struct poulsback_video_submit *s)
{
    static uint8_t shadow[PB_VA_CMDBUF_MAX_BYTES], messages[PB_VA_CMDBUF_MSG_CAP * 32u];
    const struct poulsback_video_bo *bos = (const struct poulsback_video_bo *)(uintptr_t)s->bos;
    struct msvdx_validate_bo listed[PB_VA_SUBMIT_MAX_BOS];
    struct msvdx_validate_out out = {.shadow_buf = shadow, .msgs_out = messages};
    const uint32_t cmd = s->cmd_bo_handle, n = submits % sequence->picture_count;
    uint32_t reads = 0, slices, codec;

    current = &sequence->pictures[n];
    target = NULL;
    CHECK(!held);
    CHECK(s->abi == POULSBACK_VIDEO_ABI && cmd < bo_count && s->bo_count <= COUNT(listed));
    for (uint32_t i = 0; i < s->bo_count; i++) {
        const uint32_t handle = bos[i].handle;
        const bool write = bos[i].flags & POULSBACK_VIDEO_BO_WRITE;
        bool surface = false;

        CHECK(handle && handle < bo_count);
        if (bo[handle].class != POULSBACK_BO_CLASS_GENERAL) {
            errno = EINVAL;
            return -1;
        }
        listed[i] = (struct msvdx_validate_bo){
            .gpu_va = FIRST_VA + handle * VA_STEP, .size = bo[handle].bytes, .write = write};
        for (uint32_t k = 0; k < sequence->surface_count; k++) {
            if (bo[handle].cpu + GUARD_BYTES != surface_cpu[k])
                continue;
            surface = true;
            check_surface(k, write);
            check_place(bo[cmd].cpu, bo[cmd].bytes, FIRST_VA + handle * VA_STEP);
            if (write)
                target = surface_cpu[k];
            else
                reads |= 1u << k;
        }
        CHECK(!write || surface || !is_mpeg2()); /* the others keep vectors and rows, too */
    }
    CHECK(reads == references[n]);
    const struct msvdx_validate_in in = {
        .stride_mask = STRIDES,
        .cmd_data = bo[cmd].cpu,
        .cmd_va = FIRST_VA + cmd * VA_STEP,
        .cmd_size = bo[cmd].bytes,
        .msg_offset = s->msg_offset,
        .msg_bytes = s->msg_bytes,
        .msg_count = s->msg_count,
        .bos = listed,
        .bo_count = s->bo_count,
        .shadow_va = 0x4a280000u,
        .shadow_cap = sizeof(shadow),
        .state_va = 0x4a380000u,
    };
    CHECK(msvdx_validate_submit(&in, &out) == MSVDX_OK && target);
    codec = is_mpeg2() ? MSVDX_VALIDATE_CODEC_MPEG2
            : current->parts[0].size == sizeof(VAPictureParameterBufferMPEG4)
                ? MSVDX_VALIDATE_CODEC_MPEG4
            : current->parts[0].size == sizeof(VAPictureParameterBufferVC1)
                ? MSVDX_VALIDATE_CODEC_VC1
                : MSVDX_VALIDATE_CODEC_H264;
    CHECK(out.codec == codec);
    slices = slice_count(current);
    if (s->msg_count == slices)
        check_slices(current, bo[cmd].cpu, bo[cmd].bytes);
    else /* a message for each video packet, which the driver finds itself */
        CHECK(codec == MSVDX_VALIDATE_CODEC_MPEG4 && s->msg_count > slices);
    submits++;
    if (fault == RESENT || (fault == SWITCH && submits == 1) || (fault == AGAIN && submits == 3))
        resets++;
    if (submits == 1)
        resets += fault == TWO ? 2 : fault == THREE ? 3 : fault == BOTH;
    failed += fault == FAILED || fault == BYTE_FAILED || fault == FENCE ||
              (fault == BOTH && submits == 1);
    return 0;
}

/* The first COUNT bytes of a plane are off by one. */
static void change_bytes(uint32_t plane, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        row_of(target, plane * sequence->height + i / sequence->width)[i % sequence->width]++;
}

static void write_picture(void)
{
    const struct picture *p = current;
    const uint32_t luma = sequence->width * sequence->height;
    const bool first = p->judge == FIRST_FIELD;
    const bool second = p != sequence->pictures && p[-1].judge == FIRST_FIELD;

    if (fault == NOTHING || held)
        return;
    /* Of two fields the first one has the rows with even numbers. */
    for (uint32_t y = 0; y < sequence->height * 3u / 2u; y++)
        if (y % 2u ? !first : !second)
            memcpy(row_of(target, y), looks[p - sequence->pictures + first] + y * sequence->width,
                   sequence->width);
    if (first)
        return;
    if (fault == BYTE || fault == BYTE_FAILED || fault == BYTE_LATE)
        target[chroma_at + 3u * stride + 5u]++;
    if (fault == BY_THREE && p == &sequence->pictures[sequence->picture_count - 1u])
        target[chroma_at + 3u * stride + 5u] += 3;
    if (fault == ALL)
        change_bytes(0, luma);
    if (fault == COLOUR)
        change_bytes(1, luma / 2u);
    if (p == sequence->pictures + 1 && (fault == AT_PEAK || fault == OVER_PEAK))
        target[0] = (uint8_t)(target[0] + 2u * p->steps + (fault == OVER_PEAK));
    if (p == sequence->pictures + 1 && fault >= AT_MEAN && fault <= OVER_CHROMA) {
        const uint32_t percent = 8u * p->steps * p->steps;

        change_bytes(0, luma * percent / 100u + (fault == OVER_LUMA));
        change_bytes(1, luma / 2u * percent / 100u + (fault == OVER_CHROMA));
    }
    if (fault == ROWS)
        memset(target + sequence->height * stride, 0x80, 16u * stride);
    if (fault == BEHIND)
        target[chroma_at * 3u / 2u + 7u] = 0;
    if (fault == BEFORE)
        target[-9] = 0;
    if (fault == FIRST)
        target[-(int)GUARD_BYTES] = 0;
    if (fault == LAST)
        target[-1] = 0;
}

static int fake_ioctl(int fd, unsigned long request, void *arg)
{
    (void)fd;
    if (request == DRM_IOCTL_PB_VIDEO_INFO) {
        struct poulsback_video_info *i = arg;

        CHECK(i->abi == POULSBACK_VIDEO_ABI && !i->caps);
        i->caps = POULSBACK_VIDEO_CAP_PRESENT | POULSBACK_VIDEO_CAP_RESET_GEN |
                  POULSBACK_VIDEO_CAP_SUBMIT_LIMITS | POULSBACK_VIDEO_CAP_CODEC_MPEG2 |
                  POULSBACK_VIDEO_CAP_CODEC_H264 | POULSBACK_VIDEO_CAP_CODEC_MPEG4 |
                  POULSBACK_VIDEO_CAP_CODEC_VC1 |
                  (fault == LOST || held ? POULSBACK_VIDEO_CAP_WEDGED
                   : fault == NOT_READY  ? 0
                                         : POULSBACK_VIDEO_CAP_FW_READY);
        i->reset_gen = resets;
        i->failed_count = failed;
        i->stride_mask = STRIDES;
        i->max_msgs = POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE;
        i->max_cmd_bytes = POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES_LARGE;
    } else if (request == DRM_IOCTL_PB_GPU_INFO) {
        errno = EINVAL; /* a kernel without this question: an SGX535 */
        return -1;
    } else if (request == DRM_IOCTL_PB_BO_CREATE) {
        struct poulsback_bo_create *b = arg;

        CHECK(bo_count < COUNT(bo) && b->size <= VA_STEP);
        b->size = (b->size + 4095u) & ~UINT64_C(4095);
        b->handle = bo_count++;
        b->gpu_va = FIRST_VA + b->handle * VA_STEP;
        b->mmap_offset = (uint64_t)b->handle << 12;
        bo[b->handle].bytes = (uint32_t)b->size;
        bo[b->handle].class = b->bo_class;
        bo[b->handle].cpu = calloc(1, (size_t)b->size);
        CHECK(bo[b->handle].cpu);
        if (making_surface)
            surface_cpu[surface_map_count] = bo[b->handle].cpu + GUARD_BYTES;
    } else if (request == DRM_IOCTL_PB_VIDEO_SUBMIT) {
        if (fault == BUSY) {
            held = true;
            errno = EIO;
            return -1;
        }
        return submit(arg);
    } else if (request == DRM_IOCTL_SYNCOBJ_CREATE) {
        ((struct drm_syncobj_create *)arg)->handle = 1;
    } else if (request == DRM_IOCTL_SYNCOBJ_WAIT) {
        if (fault == SLOW) {
            errno = ETIME;
            return -1;
        }
        held = fault == HELD;
        waited += fault == LATE || fault == BYTE_LATE || held ? 2 : fault == SECOND;
        write_picture();
        if (!surface_copy[current->surface])
            surface_copy[current->surface] = malloc(chroma_at * 3u / 2u);
        CHECK(surface_copy[current->surface]);
        memcpy(surface_copy[current->surface], target, chroma_at * 3u / 2u);
    } else if (request == DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD) {
        ((struct drm_syncobj_handle *)arg)->fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    } else if (request == SYNC_IOC_FILE_INFO) {
        struct sync_file_info *i = arg;

        i->status = fault == FENCE || held ? -EIO : 1;
        if (i->num_fences)
            ((struct sync_fence_info *)(uintptr_t)i->sync_fence_info)->status = i->status;
        i->num_fences = 1;
    } else {
        CHECK(request == DRM_IOCTL_GEM_CLOSE || request == DRM_IOCTL_SYNCOBJ_DESTROY);
    }
    return 0;
}

static void *fake_mmap(void *at, size_t bytes, int protection, int flags, int fd, off_t offset)
{
    const uint32_t handle = (uint32_t)(offset >> 12);

    (void)at, (void)protection, (void)flags, (void)fd;
    CHECK(handle && handle < bo_count && bytes == bo[handle].bytes);
    return bo[handle].cpu;
}

static int fake_munmap(void *at, size_t bytes)
{
    (void)bytes;
    for (uint32_t i = 1; i < bo_count; i++)
        if (bo[i].cpu == at)
            bo[i].cpu = NULL;
    free(at);
    return 0;
}

static int fake_clock(clockid_t clock, struct timespec *now)
{
    const int ret = clock_gettime(clock, now);

    now->tv_sec += (time_t)waited;
    return ret;
}

/* The program with WORDS on a kernel with FAULT exits with STATUS and says TEXT. */
static void run(enum fault with, const char *words, int status, const char *text)
{
    static char output[262144];
    char copy[512], *argv[16] = {(char *)(uintptr_t)"video-decode"};
    int ends[2], argc = 1, ended;
    size_t length = 0;
    ssize_t got;
    pid_t child;

    snprintf(copy, sizeof(copy), "--device /dev/null %s", words);
    for (char *w = strtok(copy, " "); w; w = strtok(NULL, " "))
        argv[argc++] = w;
    CHECK(!pipe(ends));
    fflush(NULL);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        dup2(ends[1], STDOUT_FILENO);
        dup2(ends[1], STDERR_FILENO);
        close(ends[0]);
        close(ends[1]);
        fault = with;
        exit(video_decode(argc, argv));
    }
    close(ends[1]);
    while ((got = read(ends[0], output + length, sizeof(output) - 1u - length)) > 0)
        length += (size_t)got;
    close(ends[0]);
    output[length] = 0;
    CHECK(waitpid(child, &ended, 0) == child);
    if (!WIFEXITED(ended) || WEXITSTATUS(ended) != status || !strstr(output, text)) {
        fprintf(stderr, "FAIL '%s' fault %d: status 0x%x, wanted %d and '%s'\n%s", words, (int)with,
                (unsigned)ended, status, text, output);
        exit(1);
    }
    checks++;
}

static uint32_t take(const uint8_t *bytes, uint32_t *at, uint32_t length)
{
    uint32_t value = 0;

    for (; length--; ++*at)
        value = value << 1 | ((uint32_t)bytes[*at / 8u] >> (7u - (*at & 7u)) & 1u);
    return value;
}

static uint32_t behind_code(const struct sequence *q, uint32_t code, uint32_t from)
{
    for (uint32_t at = from; at + 4u <= q->stream_bytes; at++) {
        const uint8_t *b = q->stream + at;

        if (!b[0] && !b[1] && b[2] == 1 && b[3] == code)
            return at + 4u;
    }
    CHECK(!"a start code");
    return 0;
}

/* The parameters say what the stream's headers say, field by field (ISO/IEC 13818-2, 6.2.3 to
 * 6.2.4). */
static void check_parameters(const struct sequence *q)
{
    const struct picture *p = q->pictures;
    const VAPictureParameterBufferMPEG2 *pic = p->parts[0].data;
    const VAIQMatrixBufferMPEG2 *matrix = p->parts[1].data;
    const VASliceParameterBufferMPEG2 *slices = p->parts[2].data;
    const uint8_t *data = p->parts[3].data;
    const uint32_t picture = behind_code(q, 0, 0);
    uint32_t at = behind_code(q, 0xb3, 0) * 8u;

    CHECK(take(q->stream, &at, 12) == pic->horizontal_size && pic->horizontal_size == q->width);
    CHECK(take(q->stream, &at, 12) == pic->vertical_size && pic->vertical_size == q->height);
    at += 8 + 18 + 1 + 10 + 1; /* aspect and rate, bit rate, marker, buffer, constrained */
    CHECK(take(q->stream, &at, 1) == (uint32_t)matrix->load_intra_quantiser_matrix);
    CHECK(take(q->stream, &at, 1) == (uint32_t)matrix->load_non_intra_quantiser_matrix);
    CHECK(!matrix->load_intra_quantiser_matrix && !matrix->load_non_intra_quantiser_matrix);
    at = picture * 8u + 10u;
    CHECK(take(q->stream, &at, 3) == (uint32_t)pic->picture_coding_type);
    at = behind_code(q, 0xb5, picture) * 8u;
    CHECK(take(q->stream, &at, 4) == 8);
    CHECK(take(q->stream, &at, 16) == (uint32_t)pic->f_code);
#define SAME(length, field)                                                                        \
    CHECK(take(q->stream, &at, length) == pic->picture_coding_extension.bits.field)
    SAME(2, intra_dc_precision);
    SAME(2, picture_structure);
    SAME(1, top_field_first);
    SAME(1, frame_pred_frame_dct);
    SAME(1, concealment_motion_vectors);
    SAME(1, q_scale_type);
    SAME(1, intra_vlc_format);
    SAME(1, alternate_scan);
    SAME(1, repeat_first_field);
    at++; /* chroma_420_type */
    SAME(1, progressive_frame);
#undef SAME
    /* A frame has no second field; the headers do not carry it. */
    CHECK(pic->picture_coding_extension.bits.is_first_field);
    for (uint32_t i = 0; i < p->parts[2].count; i++) {
        const uint8_t *slice = data + slices[i].slice_data_offset;

        at = 0;
        CHECK(take(slice, &at, 24) == 1);
        CHECK(take(slice, &at, 8) == slices[i].slice_vertical_position + 1u);
        CHECK(take(slice, &at, 5) == (uint32_t)slices[i].quantiser_scale_code);
        CHECK(!take(slice, &at, 1)); /* no intra_slice_flag, no extra information */
        CHECK(at == slices[i].macroblock_offset && !slices[i].slice_horizontal_position);
        CHECK(!slices[i].intra_slice_flag);
        /* It ends where the next one begins, the last one with the data. */
        CHECK(slices[i].slice_data_offset + slices[i].slice_data_size ==
              (i + 1u < p->parts[2].count ? slices[i + 1u].slice_data_offset : p->parts[3].size));
    }
}

static uint32_t sum(const uint8_t *bytes, uint32_t count)
{
    uint32_t hash = 2166136261u;

    while (count--)
        hash = (hash ^ *bytes++) * 16777619u;
    return hash;
}

static void use(const struct sequence *q)
{
    sequence = q;
    stride = q->width <= 512u ? 512u : q->width <= 1024u ? 1024u : 2048u;
    chroma_at = (q->height + 31u) / 32u * 32u * stride;
    for (uint32_t i = 0; i < q->picture_count; i++)
        looks[i] = q->pictures[i].expected;
    find_references();
}

static char folder[] = "/tmp/video-decode.XXXXXX", case_path[64], pictures_path[64];

static void save_file(const char *path, const void *bytes, size_t count)
{
    FILE *file = fopen(path, "wb");

    CHECK(file && fwrite(bytes, 1, count, file) == count && !fclose(file));
}

/* A copy of the case file, whose pictures are made here. */
static struct file with_pictures(const char *name)
{
    char path[128];
    struct file f;
    struct case_head *head;
    uint8_t *pictures, *at;
    uint32_t seed = 1;

    snprintf(path, sizeof(path), "tests/vectors/video-decode/%s.case", name);
    use(read_case(path, NULL));
    f = read_file(path);
    head = take_bytes(&f, sizeof(*head));
    const size_t bytes = head->width * head->height * 3u / 2u;

    at = pictures = malloc(bytes * head->pictures);
    CHECK(pictures);
    for (uint32_t i = 0; i < head->pictures; i++) {
        uint8_t *const place = take_bytes(&f, sizeof(struct case_picture));
        struct case_picture p;

        memcpy(&p, place, sizeof(p));
        if (p.judge == COMPARED) {
            for (size_t k = 0; k < bytes; k++) {
                seed = seed * 1103515245u + 12345u;
                at[k] = (uint8_t)(16u + (seed >> 16) % 220u);
            }
            p.sum = add_sum(NO_BYTES, at, bytes);
            memcpy(place, &p, sizeof(p));
            at += bytes;
        }
        for (uint32_t k = 0; k < p.parts; k++) {
            struct case_part part;

            memcpy(&part, take_bytes(&f, sizeof(part)), sizeof(part));
            (void)take_bytes(&f, (part.size * part.count + 3u) & ~3u);
        }
    }
    CHECK(f.at == f.size);
    save_file(case_path, f.bytes, f.size);
    save_file(pictures_path, pictures, (size_t)(at - pictures));
    free(pictures);
    use(read_case(case_path, pictures_path));
    return f;
}

static const struct {
    const char *name;
    uint32_t pictures, steps; /* of the last picture */
    VAStatus refused;
} files[] = {
    {"mpeg2-i-ac", 1, 1, VA_STATUS_SUCCESS},
    {"mpeg2-p", 4, 4, VA_STATUS_SUCCESS},
    {"mpeg2-b", 7, 4, VA_STATUS_SUCCESS},
    {"mpeg2-interlaced", 4, 3, VA_STATUS_SUCCESS},
    {"h264-i", 1, 0, VA_STATUS_SUCCESS},
    {"h264-p", 4, 0, VA_STATUS_SUCCESS},
    {"h264-p-slices", 4, 0, VA_STATUS_SUCCESS},
    {"h264-cabac-i", 1, 0, VA_STATUS_SUCCESS},
    {"h264-cabac-p", 4, 0, VA_STATUS_SUCCESS},
    {"h264-cabac-b", 7, 0, VA_STATUS_SUCCESS},
    {"h264-b-temporal", 9, 0, VA_STATUS_SUCCESS},
    {"h264-weights", 7, 0, VA_STATUS_SUCCESS},
    {"h264-high-i", 1, 0, VA_STATUS_SUCCESS},
    {"h264-high-b", 9, 0, VA_STATUS_SUCCESS},
    {"h264-high-lists", 4, 0, VA_STATUS_SUCCESS},
    {"h264-640x360", 3, 0, VA_STATUS_SUCCESS},
    {"h264-720p", 3, 0, VA_STATUS_SUCCESS},
    {"h264-mbaff", 5, 0, VA_STATUS_SUCCESS},
    {"mpeg4-i", 1, 1, VA_STATUS_SUCCESS},
    {"mpeg4-p", 4, 4, VA_STATUS_SUCCESS},
    {"mpeg4-p-packets", 4, 4, VA_STATUS_SUCCESS},
    {"mpeg4-partitions", 1, 0, VA_STATUS_ERROR_UNSUPPORTED_PROFILE},
    {"mpeg4-asp-packets", 1, 0, VA_STATUS_ERROR_DECODING_ERROR},
    {"mpeg4-gmc", 1, 0, VA_STATUS_ERROR_DECODING_ERROR},
    {"vc1-i", 1, 0, VA_STATUS_SUCCESS},
    {"vc1-p", 4, 0, VA_STATUS_SUCCESS},
};

/* HEAD, the count of a picture's bytes and TAIL. */
static const char *of_bytes(const char *head, const char *tail)
{
    static char text[96];

    snprintf(text, sizeof(text), "%s%u%s", head, sequence->width * sequence->height * 3u / 2u,
             tail);
    return text;
}

static void check_files(void)
{
    char words[160];

    for (uint32_t i = 0; i < COUNT(files); i++) {
        const bool refused = files[i].refused != VA_STATUS_SUCCESS;

        free(with_pictures(files[i].name).bytes);
        CHECK(sequence->picture_count == files[i].pictures);
        CHECK(sequence->pictures[files[i].pictures - 1u].steps == files[i].steps);
        snprintf(words, sizeof(words), "--case %s", case_path);
        run(NONE, words, 0,
            refused ? "refused as it has to be: VA status 0x"
                    : of_bytes("; 0 of ", " bytes hold the pattern"));
        run(NONE, words, 0, "\nPASS\n");
        if (refused)
            continue;
        run(NONE, words, 0, "judged by the checksum");
        run(BYTE, words, 1, "FAIL: the picture is wrong");
        run(NOTHING, words, 1, of_bytes("; ", " of "));
        run(BEHIND, words, 1, "changed 7 bytes behind the last row");
        snprintf(words, sizeof(words), "--repeat 3 --case %s --pictures %s", case_path,
                 pictures_path);
        run(NONE, words, 0, "\nPASS\n");
        run(SWITCH, words, 0, "one more round");
        run(NOTHING, words, 1, "FAIL: the picture is wrong");
        run(ALL, words, 1, "by 1 at most");
        if (files[i].steps) {
            run(NONE, words, 0, of_bytes("picture: 0 of ", " bytes differ, by 0 at most"));
            run(NONE, words, 0,
                "judged with the picture: mean square 0.0000 and 0.0000; allowed: ");
            run(BYTE, words, 0, of_bytes("picture: 1 of ", " bytes differ, by 1 at most"));
            run(BYTE, words, 0, "\nPASS, within the tolerance\n");
            run(ALL, words, 1, "mean square 1.0000 and 0.0000; allowed: ");
            run(COLOUR, words, 1, "mean square 0.0000 and 1.0000; allowed: ");
        } else {
            run(BYTE, words, 1, "V x 2 y 3: ");
            run(NONE, words, 0, "judged with the picture: no byte may differ");
        }
        /* After two predictions in a row the last picture may be off by three. */
        run(BY_THREE, words, files[i].steps < 2,
            of_bytes("picture: 1 of ", " bytes differ, by 3 at most"));
    }
}

/* Changes the 32-bit word AT of the case file and runs the program on it. */
static void run_changed(const struct file *f, size_t at, uint32_t value, int status,
                        const char *text)
{
    char words[160];
    uint32_t old;

    memcpy(&old, f->bytes + at, 4);
    memcpy(f->bytes + at, &value, 4);
    save_file(case_path, f->bytes, f->size);
    memcpy(f->bytes + at, &old, 4);
    snprintf(words, sizeof(words), "--case %s", case_path);
    run(NONE, words, status, text);
}

/* The limits of a picture that is predicted once. */
static void check_limits(void)
{
    char words[160];

    free(with_pictures("mpeg2-p").bytes);
    CHECK(sequence->pictures[1].steps == 2);
    snprintf(words, sizeof(words), "--case %s --pictures %s", case_path, pictures_path);
    run(AT_PEAK, words, 0, "1 of 38016 bytes differ, by 4 at most");
    run(AT_PEAK, words, 0, "\nPASS, within the tolerance\n");
    run(OVER_PEAK, words, 1, "1 of 38016 bytes differ, by 5 at most");
    run(AT_MEAN, words, 0, "mean square 0.3200 and 0.3200; allowed: 0.32");
    run(AT_MEAN, words, 0, "\nPASS, within the tolerance\n");
    run(OVER_LUMA, words, 1, "picture: 12166 of 38016 bytes differ, by 1 at most");
    run(OVER_CHROMA, words, 1, "picture: 12166 of 38016 bytes differ, by 1 at most");
}

static void set_word(const struct file *f, size_t at, uint32_t value)
{
    memcpy(f->bytes + at, &value, 4);
}

/* A frame of two fields: the picture of a file twice, the first time as a field. */
static void check_fields(void)
{
    enum { PICTURE = sizeof(struct case_head) };
    const size_t judge = offsetof(struct case_picture, judge);
    struct file f = with_pictures("mpeg2-i-ac"), twice = {.size = 2u * f.size - PICTURE};
    char words[160];

    twice.bytes = malloc(twice.size);
    CHECK(twice.bytes);
    memcpy(twice.bytes, f.bytes, f.size);
    memcpy(twice.bytes + f.size, f.bytes + PICTURE, f.size - PICTURE);
    set_word(&twice, offsetof(struct case_head, surfaces), 2);
    set_word(&twice, offsetof(struct case_head, pictures), 2);
    set_word(&twice, PICTURE + judge, FIRST_FIELD);
    save_file(case_path, twice.bytes, twice.size);
    use(read_case(case_path, pictures_path));
    snprintf(words, sizeof(words), "--repeat 2 --case %s --pictures %s", case_path, pictures_path);
    run(NONE, words, 0, "\nPASS\n");
    run(NONE, words, 0, "0 of 38016 bytes differ, by 0 at most; 0 hold the pattern");
    run(BYTE, words, 0, "\nPASS, within the tolerance\n");
    run(NOTHING, words, 1, "38016 hold the pattern");
    run_changed(&twice, f.size + offsetof(struct case_picture, surface), 1, 1,
                "picture 2 is not the second field of the one before");
    run_changed(&twice, f.size + judge, FIRST_FIELD, 1,
                "picture 2 is not the second field of the one before");
    set_word(&twice, f.size + offsetof(struct case_picture, status), 0x17);
    run_changed(&twice, f.size + judge, REFUSED, 1,
                "picture 2 is not the second field of the one before");
    free(twice.bytes);
    run_changed(&f, PICTURE + judge, FIRST_FIELD, 1, "the last picture is a first field");
    free(f.bytes);
}

/* The program trusts no number of a case file. */
static void check_broken_files(void)
{
    enum { PICTURE = sizeof(struct case_head), PART = PICTURE + sizeof(struct case_picture) };
    enum { DATA = PART + sizeof(struct case_part) };
    const size_t forward = offsetof(VAPictureParameterBufferMPEG2, forward_reference_picture);
    struct file f = with_pictures("mpeg2-p"), pictures;
    char words[160];

    run_changed(&f, 0, 0, 1, "no case file");
    run_changed(&f, 8, 99, 1, "profile 99");
    run_changed(&f, 12, 4096, 1, "4096x144");
    run_changed(&f, 16, 143, 1, "176x143");
    run_changed(&f, PICTURE + offsetof(struct case_picture, steps), 2, 1, "judge 0, 2 steps");
    run_changed(&f, 20, 33, 1, "33 surfaces");
    run_changed(&f, 20, 1, 1, "surface 1");
    run_changed(&f, 24, 0, 1, "0 pictures");
    run_changed(&f, 24, 3, 1, "more bytes than pictures");
    run_changed(&f, 24, 5, 1, "ends within a picture");
    run_changed(&f, PICTURE + 8, 7, 1, "surface 7");
    run_changed(&f, PICTURE + 12, 1u << 31, 1, "2147483648 parts");
    run_changed(&f, PICTURE + 16, 3, 1, "judge 3");
    run_changed(&f, PICTURE + 16, REFUSED, 1, "status 0x0");
    run_changed(&f, PICTURE + 24, 0x17, 1, "status 0x17");
    run_changed(&f, PART, VASubsetsParameterBufferType, 1, "a part of type");
    run_changed(&f, PART + 4, 4, 1, "1 times 4 bytes");
    run_changed(&f, PART + 8, 2, 1, "a part of type 0 with 2 times");
    run_changed(&f, DATA + forward, 9, 1, "names surface 9 of");
    for (size_t size = 0; size < f.size; size += 997) {
        save_file(case_path, f.bytes, size);
        snprintf(words, sizeof(words), "--case %s", case_path);
        run(NONE, words, 1, "ends within a picture");
    }
    /* The pictures belong to another case file, or are too few or too many. */
    save_file(case_path, f.bytes, f.size);
    snprintf(words, sizeof(words), "--case %s --pictures /dev/null", case_path);
    run(NONE, words, 1, "/dev/null: ends within a picture");
    pictures = read_file(pictures_path);
    snprintf(words, sizeof(words), "--case %s --pictures %s", case_path, pictures_path);
    save_file(pictures_path, pictures.bytes, pictures.size + 1u); /* read_file has room for it */
    run(NONE, words, 1, "/pictures: more bytes than pictures");
    pictures.bytes[pictures.size - 1u] ^= 1;
    save_file(pictures_path, pictures.bytes, pictures.size);
    run(NONE, words, 1, "picture 4 is not the one of");
    free(pictures.bytes);
    /* The text has no end. */
    memset(f.bytes + offsetof(struct case_head, what), 'x', sizeof(((struct case_head *)0)->what));
    run_changed(&f, 0, word((const uint8_t *)"PBVC"), 1, "profile 1, 176x144, 3 surfaces");
    f.bytes[PICTURE - 1] = 0;
    /* A picture that the driver decodes although it has to refuse it is not sent. */
    f.bytes[PICTURE + 16] = REFUSED;
    run_changed(&f, PICTURE + 24, 0x17, 1,
                "FAIL: the driver sends a picture that it has to refuse");
    free(f.bytes);
    f = with_pictures("h264-i"); /* it has no tolerance */
    run_changed(&f, PICTURE + 20, 1, 1, "judge 0, 1 steps");
    free(f.bytes);
    f = with_pictures("vc1-i");
    run_changed(&f, PICTURE + 20, 1, 1, "judge 0, 1 steps");
    free(f.bytes);
    f = with_pictures("mpeg4-asp-packets"); /* this one has */
    run_changed(&f, PICTURE + 20, 1, 0, "refused as it has to be");
    free(f.bytes);
    f = with_pictures("mpeg4-gmc");
    run_changed(&f, PICTURE + 24, 0xc, 1, "with VA status 0xc and says 0x17");
    free(f.bytes);
}

int main(int argc, char **argv)
{
    use(cases[0].make());
    const struct picture *p = sequence->pictures;

    if (argc == 3) { /* a case file that is not in the repository, and its pictures */
        char words[256];

        use(read_case(argv[1], argv[2]));
        snprintf(words, sizeof(words), "--case %s --pictures %s", argv[1], argv[2]);
        run(NONE, words, 0, "\nPASS\n");
        printf("%s: %u checks\n", sequence->what, checks);
        return 0;
    }
    /* From the stream of the first sum a software decoder makes the picture of the second. */
    CHECK(sum(sequence->stream, sequence->stream_bytes) == 0x07dd5686u);
    CHECK(sum(p->expected, sequence->width * sequence->height * 3u / 2u) == 0xd1cedec5u);
    check_parameters(sequence);
    for (uint32_t i = 0; i < sequence->width * sequence->height * 3u / 2u; i++)
        CHECK(p->expected[i] >= 16u && p->expected[i] != PATTERN);

    run(NONE, "", 0, "\nPASS\n");
    run(NONE, "--repeat 20 mpeg2-i", 0, "picture 20 of 20");
    run(NONE, "--until info", 0, "\nPASS\n");
    run(NONE, "--until build", 0, "PASS: built, not sent");
    run(ROWS, "", 0, "8192 below to the 32nd row");
    run(NOT_READY, "", 1, "FAIL: the decoder is not ready");
    run(BYTE, "", 1, "V x 2 y 3: ");
    run(BYTE, "", 1, "1 of 38016 bytes differ, by 1 at most");
    run(NOTHING, "", 1, "38016 hold the pattern");
    run(BEHIND, "", 1, "changed 7 bytes behind the last row");
    run(BEFORE, "", 1, "changed 9 bytes before the surface");
    run(FIRST, "", 1, "changed 65536 bytes before the surface");
    run(LAST, "", 1, "changed 1 bytes before the surface");
    run(BEHIND, "", 1, "0 of 65536 before, 1 of 65536 behind");
    run(FENCE, "", 1, "the fence: status -5");
    run(FENCE, "", 1, "FAIL: the decoder: VA status 0x17");
    run(SLOW, "", 3, "the decoder did not finish\nHOLD");
    run(LATE, "", 1, "FAIL: the interrupt was lost");
    run(SECOND, "", 1, "FAIL: the interrupt was lost");
    run(HELD, "--repeat 5", 3, "HOLD: the decoder is lost, restart the machine");
    run(BUSY, "", 3, "SUBMIT: Input/output error");
    run(LOST, "", 3, "HOLD: the decoder is lost, restart the machine");
    run(SWITCH, "", 0, "one more round\npicture 2 of 2");
    run(TWO, "", 1, "FAIL: the decoder was reset, or a picture failed");
    run(THREE, "", 1, "FAIL: the decoder was reset, or a picture failed");
    run(BOTH, "", 1, "FAIL: the decoder was reset, or a picture failed");
    run(RESENT, "", 1, "FAIL: the decoder was reset, or a picture failed");
    run(AGAIN, "--repeat 2", 0, "\nPASS\n");
    run(AGAIN, "--repeat 3", 1, "FAIL: the decoder was reset, or a picture failed");
    run(FAILED, "", 1, "FAIL: the decoder was reset, or a picture failed");
    run(BYTE_FAILED, "", 1,
        "FAIL: the picture is wrong; the decoder was reset, or a picture failed\n");
    run(BYTE_LATE, "", 1, "FAIL: the picture is wrong, and the interrupt was lost\n");
    run(BYTE, "", 1, "FAIL: the picture is wrong\n");
    run(NONE, "--save /nowhere/picture", 0, "/nowhere/picture is not written: No such file");
    run(NONE, "--stream /nowhere/picture", 1, "/nowhere/picture is not written: No such file");
    run(BYTE, "--save /nowhere/picture", 1, "FAIL: the picture is wrong");
    run(BYTE, "--save /dev/null", 1, "/dev/null: ");
    run(NONE, "--class images", 1, "SUBMIT: Invalid argument");
    run(NONE, "mpeg2-x", 2, "cases: mpeg2-i");
    run(NONE, "--pictures /dev/null", 2, "usage: ");
    run(NONE, "--case /nowhere/x mpeg2-i", 2, "usage: ");
    run(NONE, "mpeg2-i --case /nowhere/x", 2, "usage: ");
    run(NONE, "--case /nowhere/x --stream /nowhere/y", 2, "usage: ");
    run(NONE, "--case /nowhere/x", 1, "/nowhere/x: cannot be read");
    CHECK(mkdtemp(folder));
    snprintf(case_path, sizeof(case_path), "%s/case", folder);
    snprintf(pictures_path, sizeof(pictures_path), "%s/pictures", folder);
    check_files();
    check_limits();
    check_fields();
    check_broken_files();
    CHECK(!unlink(case_path) && !unlink(pictures_path) && !rmdir(folder));
    printf("video-decode: %u checks\n", checks);
    return 0;
}
