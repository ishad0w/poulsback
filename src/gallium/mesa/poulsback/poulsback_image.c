// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define _FILE_OFFSET_BITS 64
#include "poulsback_image.h"
#include "poulsback_scanout.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_engine.h"
#include "poulsback_fence.h"
#include "poulsback_lost.h"
#include "poulsback_metrics.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_public.h"
#include "poulsback_refuse.h"
#include "poulsback_slab.h"
#include "sgx535_zls_tiles.h"
#include "poulsback_texture.h"
#include "pipe/p_screen.h"
#include "util/os_time.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>

struct poulsback_ws {
    pthread_mutex_t lock;
    struct poulsback_ws_image *images;
    struct poulsback_ws_render *renders;
    struct poulsback_ws_depth *depths;
    int fd, kms_fd;
    /* 0 x 0 unless kms_fd is an empty lease */
    uint32_t lease_cursor_width, lease_cursor_height;
    /* set under the resource domain's lock (poulsback_ws_creation_nowait) */
    bool creation_nowait;
    /* The last job number (poulsback_slab.h), one sequence for all renders. A render's open frame
     * reserves the number its job will get. */
    uint64_t sequence;
    /* the own images by GEM handle, for a submit to number those that its job names */
    struct poulsback_ws_image **own_image;
    uint32_t own_images;
    /* One weak candidate per page count. Only the views own the BO. */
    struct poulsback_ws_image *pack[POULSBACK_SAMPLE_MAX / 4096u + 1u];
};

struct poulsback_ws_image {
    struct poulsback_ws *ws;
    struct poulsback_ws_image *next;
    struct poulsback_ws_storage_info storage;
    struct poulsback_ws_layout layout; /* zero for byte backing */
    unsigned refs, gpu_refs;
    void *mapping;
    uint32_t kms_handle;
    bool mapped, private_texture, write_combined, cursor;
    /* Made here and never exported, imported or given to KMS, so that no other client's job uses
     * it. LAST_USE, the number of its last frame job, then says whether one still samples it. */
    bool own;
    uint64_t last_use;
    uint64_t gpu_va, mmap_offset;
    struct poulsback_ws_image *parent;
    unsigned slot; /* view's bit in its parent's masks */
    unsigned live, used;
};

static int checked_layout(const struct poulsback_ws_layout *layout)
{
    uint64_t extent;
    if (!layout || !layout->width || !layout->height ||
        layout->modifier != POULSBACK_IMAGE_MOD_LINEAR || layout->offset ||
        (layout->format != POULSBACK_IMAGE_FORMAT_XRGB8888 &&
         layout->format != POULSBACK_IMAGE_FORMAT_ARGB8888) ||
        !layout->stride || (layout->stride & 127U) || (uint64_t)layout->width * 4U > layout->stride)
        return -EINVAL;
    extent = (uint64_t)layout->stride * layout->height;
    return extent <= POULSBACK_IMAGE_MAX_BYTES ? 0 : -E2BIG;
}

static int close_image_handles(struct poulsback_ws_image *image)
{
    int ret;
    if (image->storage.handle) {
        ret = poulsback_bo_close(image->ws->fd, image->storage.handle);
        if (ret)
            return ret;
        if (image->own)
            image->ws->own_image[image->storage.handle] = NULL;
        image->storage.handle = 0;
    }
    if (image->kms_handle) {
        ret = poulsback_bo_close(image->ws->kms_fd, image->kms_handle);
        if (ret)
            return ret;
        image->kms_handle = 0;
    }
    return 0;
}

static int open_namespace(int fd)
{
    struct stat original, reopened;
    char path[64];
    int anchor, owned, ret;
    anchor = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (anchor < 0)
        return -errno;
    if (fstat(anchor, &original)) {
        ret = -errno;
        close(anchor);
        return ret;
    }
    if (!S_ISCHR(original.st_mode)) {
        close(anchor);
        return -ENODEV;
    }
    /* A dup would share the file's GEM namespace, and so close the caller's handles; reopening its
     * /proc entry makes a new drm_file. */
    (void)snprintf(path, sizeof(path), "/proc/self/fd/%d", anchor);
    owned = open(path, O_RDWR | O_CLOEXEC);
    ret = owned < 0 ? -errno : 0;
    /* A DRI3 client's render-node fd was opened for it by the X server, and it may lack the access
     * to reopen it. The fd is the client's alone and only this driver makes GEM handles on it, so
     * sharing its namespace is safe. */
    if (ret == -EACCES && drmGetNodeTypeFromFd(anchor) == DRM_NODE_RENDER) {
        owned = fcntl(anchor, F_DUPFD_CLOEXEC, 0);
        ret = owned < 0 ? -errno : 0;
    }
    if (owned >= 0) {
        if (fstat(owned, &reopened))
            ret = -errno;
        else if (!S_ISCHR(reopened.st_mode) || reopened.st_rdev != original.st_rdev ||
                 poulsback_drm_identify(owned) != POULSBACK_DRM_NATIVE_UNQUALIFIED)
            ret = -ENODEV;
        if (ret)
            close(owned);
    }
    close(anchor);
    return ret ? ret : owned;
}

/* Imports may be GENERAL BOs, as VA surfaces are. */
static int image_info(struct poulsback_ws *ws, uint32_t handle,
                      const struct poulsback_ws_layout *layout, uint64_t required,
                      struct poulsback_ws_image *image)
{
    struct poulsback_bo_info bo = {.abi = POULSBACK_BO_ABI, .handle = handle};
    if (drmIoctl(ws->fd, DRM_IOCTL_PB_BO_INFO, &bo))
        return -errno;
    if ((bo.bo_class != POULSBACK_BO_CLASS_2D && bo.bo_class != POULSBACK_BO_CLASS_GENERAL) ||
        bo.size < required || bo.size > SIZE_MAX)
        return -EPROTO;
    image->storage = (struct poulsback_ws_storage_info){handle, bo.size};
    if (layout)
        image->layout = *layout;
    image->gpu_va = bo.gpu_va;
    image->mmap_offset = bo.mmap_offset;
    image->write_combined = (bo.flags & POULSBACK_BO_CPU_WC) != 0;
    return 0;
}

int poulsback_ws_create(int fd, struct poulsback_ws **out)
{
    struct poulsback_ws *ws;
    int owned, ret;
    if (!out || fd < 0)
        return -EINVAL;
    owned = open_namespace(fd);
    if (owned < 0)
        return owned;
    ws = calloc(1, sizeof(*ws));
    if (!ws) {
        close(owned);
        return -ENOMEM;
    }
    ret = pthread_mutex_init(&ws->lock, NULL);
    if (ret) {
        free(ws);
        close(owned);
        return -ret;
    }
    ws->fd = owned;
    ws->kms_fd = -1;
    if (drmGetNodeTypeFromFd(fd) == DRM_NODE_PRIMARY) {
        ws->kms_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (ws->kms_fd < 0) {
            ret = -errno;
            pthread_mutex_destroy(&ws->lock);
            close(owned);
            free(ws);
            return ret;
        }
        /* An empty lessee's GET_LEASE lists no objects and a master's lists every mode object; a
         * non-master is refused. */
        struct drm_mode_get_lease lease = {0};
        struct drm_get_cap width = {.capability = DRM_CAP_CURSOR_WIDTH};
        struct drm_get_cap height = {.capability = DRM_CAP_CURSOR_HEIGHT};
        if (!drmIoctl(ws->kms_fd, DRM_IOCTL_MODE_GET_LEASE, &lease) && !lease.count_objects &&
            !drmIoctl(ws->kms_fd, DRM_IOCTL_GET_CAP, &width) &&
            !drmIoctl(ws->kms_fd, DRM_IOCTL_GET_CAP, &height) && width.value <= UINT32_MAX &&
            height.value <= UINT32_MAX) {
            ws->lease_cursor_width = (uint32_t)width.value;
            ws->lease_cursor_height = (uint32_t)height.value;
        }
    }
    *out = ws;
    return 0;
}

void poulsback_ws_lease_cursor_size(const struct poulsback_ws *ws, uint32_t *width,
                                    uint32_t *height)
{
    *width = ws->lease_cursor_width;
    *height = ws->lease_cursor_height;
}

/* Asked each time, since a RandR resize changes the mode. */
bool poulsback_ws_scanout_matches(const struct poulsback_ws *ws,
                                  const struct poulsback_ws_layout *layout)
{
    struct poulsback_display_info info = {.abi = POULSBACK_BO_ABI};
    return !drmIoctl(ws->fd, DRM_IOCTL_PB_DISPLAY_INFO, &info) &&
           poulsback_scanout_layout_matches(layout->width, layout->height, layout->stride,
                                            layout->format, info.width, info.height, info.stride,
                                            info.format);
}

bool poulsback_ws_has_kms(const struct poulsback_ws *ws)
{
    return ws && ws->kms_fd >= 0;
}

/* count_modes is never 0, which would make a master's GETCONNECTOR probe (EDID reads). The modes
 * are fetched again when the list grew between the calls. */
static bool connector_lists_mode(int fd, uint32_t id, uint32_t width, uint32_t height)
{
    struct drm_mode_modeinfo one, *modes = &one;
    uint32_t room = 1;
    bool found = false;
    for (int tries = 0; tries < 3; tries++) {
        struct drm_mode_get_connector c = {
            .connector_id = id, .modes_ptr = (uintptr_t)modes, .count_modes = room};
        if (drmIoctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || c.connection != 1 /* connected */ ||
            !c.count_modes)
            break;
        if (c.count_modes <= room) {
            for (uint32_t i = 0; i < c.count_modes && !found; i++)
                found = modes[i].hdisplay == width && modes[i].vdisplay == height;
            break;
        }
        if (modes != &one)
            free(modes);
        room = c.count_modes;
        modes = calloc(room, sizeof(*modes));
        if (!modes)
            return false;
    }
    if (modes != &one)
        free(modes);
    return found;
}

static bool cursor_sized(int fd, const struct poulsback_ws_layout *layout)
{
    struct drm_get_cap width = {.capability = DRM_CAP_CURSOR_WIDTH};
    struct drm_get_cap height = {.capability = DRM_CAP_CURSOR_HEIGHT};
    return !drmIoctl(fd, DRM_IOCTL_GET_CAP, &width) && width.value == layout->width &&
           !drmIoctl(fd, DRM_IOCTL_GET_CAP, &height) && height.value == layout->height;
}

bool poulsback_ws_master_cursor_sized(const struct poulsback_ws *ws,
                                      const struct poulsback_ws_layout *layout)
{
    struct drm_mode_get_lease lease = {0};
    return ws->kms_fd >= 0 && cursor_sized(ws->kms_fd, layout) &&
           !drmIoctl(ws->kms_fd, DRM_IOCTL_MODE_GET_LEASE, &lease) && lease.count_objects;
}

/* A lease with objects means the current master, EACCES a file that is none: an empty lease has its
 * own rule. */
bool poulsback_ws_scanout_size_listed(const struct poulsback_ws *ws,
                                      const struct poulsback_ws_layout *layout)
{
    struct drm_mode_get_lease lease = {0};
    struct drm_mode_card_res res = {0};
    uint32_t ids[32];
    bool found = false;
    if (!ws || !layout || ws->kms_fd < 0 || !layout->width || !layout->height)
        return false;
    if (drmIoctl(ws->kms_fd, DRM_IOCTL_MODE_GET_LEASE, &lease)) {
        if (errno != EACCES)
            return false;
        if (cursor_sized(ws->kms_fd, layout))
            return true;
    } else if (!lease.count_objects)
        return false;
    if (drmIoctl(ws->kms_fd, DRM_IOCTL_MODE_GETRESOURCES, &res) || !res.count_connectors)
        return false;
    const uint32_t asked = res.count_connectors < 32 ? res.count_connectors : 32;
    res = (struct drm_mode_card_res){.connector_id_ptr = (uintptr_t)ids, .count_connectors = asked};
    if (drmIoctl(ws->kms_fd, DRM_IOCTL_MODE_GETRESOURCES, &res))
        return false;
    for (uint32_t i = 0; i < asked && i < res.count_connectors && !found; i++)
        found = connector_lists_mode(ws->kms_fd, ids[i], layout->width, layout->height);
    return found;
}

int poulsback_ws_destroy(struct poulsback_ws *ws)
{
    if (!ws)
        return -EINVAL;
    pthread_mutex_lock(&ws->lock);
    /* images whose handle failed to close (publish_image); one that fails again keeps the winsys */
    for (struct poulsback_ws_image **at = &ws->images; *at;) {
        struct poulsback_ws_image *image = *at;
        if (image->refs || close_image_handles(image)) {
            at = &image->next;
            continue;
        }
        *at = image->next;
        free(image);
    }
    if (ws->images || ws->renders || ws->depths) {
        pthread_mutex_unlock(&ws->lock);
        return -EBUSY;
    }
    pthread_mutex_unlock(&ws->lock);
    /* Linux's close consumes the descriptor even on EINTR. */
    close(ws->fd);
    if (ws->kms_fd >= 0)
        close(ws->kms_fd);
    pthread_mutex_destroy(&ws->lock);
    free(ws->own_image);
    free(ws);
    return 0;
}

/* Lists IMAGE by its handle. Without memory it is not an own image. */
static void own_image_add(struct poulsback_ws *ws, struct poulsback_ws_image *image)
{
    const uint32_t handle = image->storage.handle;
    if (handle >= ws->own_images) {
        const uint32_t count = handle + 256u;
        struct poulsback_ws_image **grown = realloc(ws->own_image, count * sizeof(*grown));
        if (!grown)
            return;
        memset(grown + ws->own_images, 0, (count - ws->own_images) * sizeof(*grown));
        ws->own_image = grown;
        ws->own_images = count;
    }
    ws->own_image[handle] = image;
    image->own = true;
}
static int publish_image(struct poulsback_ws *ws, uint32_t handle,
                         const struct poulsback_ws_layout *layout, uint64_t required,
                         struct poulsback_ws_image *image, struct poulsback_ws_image **out)
{
    struct poulsback_ws_image *existing;
    int ret;
    for (existing = ws->images; existing; existing = existing->next) {
        if (existing->storage.handle != handle)
            continue;
        if (!existing->refs) {
            free(image);
            return -EBUSY;
        }
        ret = existing->private_texture == image->private_texture
                  ? image_info(ws, handle, layout, required, image)
                  : -EPROTO;
        /* a storage import (no layout) shares the BO whatever layout its holder has */
        if (!ret && (existing->storage.bytes != image->storage.bytes ||
                     (layout && memcmp(&existing->layout, &image->layout, sizeof(image->layout)))))
            ret = -EPROTO;
        if (!ret && existing->refs == UINT_MAX)
            ret = -EOVERFLOW;
        if (!ret) {
            existing->refs++;
            *out = existing;
        }
        free(image);
        return ret;
    }
    image->ws = ws;
    image->storage.handle = handle;
    ret = image_info(ws, handle, layout, required, image);
    /* An image whose handle cannot be closed stays listed without a reference: importing the handle
     * is refused with -EBUSY, and poulsback_ws_destroy closes it again. */
    if (ret) {
        if (!close_image_handles(image)) {
            free(image);
            return ret;
        }
        image->refs = 0;
    } else {
        image->refs = 1;
    }
    image->next = ws->images;
    ws->images = image;
    if (!ret)
        *out = image;
    return ret;
}

static int create_image(struct poulsback_ws *ws, const struct poulsback_ws_layout *layout,
                        uint64_t required, uint32_t flags, bool private_texture,
                        struct poulsback_ws_image **out)
{
    struct poulsback_ws_image *image;
    struct poulsback_frame_bo bo;
    const uint64_t bytes = (required + 4095u) & ~UINT64_C(4095);
    int ret;
    image = calloc(1, sizeof(*image));
    if (!image)
        return -ENOMEM;
    image->private_texture = private_texture;
    pthread_mutex_lock(&ws->lock);
    ret = poulsback_bo_create(ws->fd, POULSBACK_BO_CLASS_2D,
                              flags | (ws->creation_nowait ? POULSBACK_BO_NO_WAIT : 0u), bytes,
                              PROT_NONE, &bo);
    if (!ret)
        ret = publish_image(ws, bo.handle, layout, required, image, out);
    else
        free(image);
    if (!ret)
        own_image_add(ws, *out);
    pthread_mutex_unlock(&ws->lock);
    return ret;
}

/* Counted from the list, which holds an image exactly as long as its BO. */
static bool cursors_full(const struct poulsback_ws *ws)
{
    unsigned count = 0;
    for (const struct poulsback_ws_image *image = ws->images; image; image = image->next)
        count += image->cursor;
    return count >= POULSBACK_WS_CURSORS;
}

/* The KMS handle is new, not a PRIME import into the caller's namespace (the exception:
 * kms_import_locked), so closing it takes nothing from the caller. The renderer imports the BO into
 * its own file. */
static int create_scanout_image(struct poulsback_ws *ws, const struct poulsback_ws_layout *layout,
                                bool cursor, struct poulsback_ws_image **out)
{
    struct poulsback_ws_image *image = calloc(1, sizeof(*image));
    uint64_t required = (uint64_t)layout->stride * layout->height;
    uint64_t bytes = (required + 4095u) & ~UINT64_C(4095);
    struct poulsback_bo_create bo = {
        .abi = POULSBACK_BO_ABI, .bo_class = POULSBACK_BO_CLASS_2D, .size = bytes};
    uint32_t handle = 0;
    int fd = -1, ret;
    if (!image)
        return -ENOMEM;
    image->ws = ws;
    image->cursor = cursor;
    pthread_mutex_lock(&ws->lock);
    if (cursor && cursors_full(ws)) {
        ret = -ENOSPC;
        free(image);
        goto done;
    }
    bo.flags = POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC |
               (ws->creation_nowait ? POULSBACK_BO_NO_WAIT : 0u);
    if (drmIoctl(ws->kms_fd, DRM_IOCTL_PB_BO_CREATE, &bo)) {
        ret = poulsback_lost_note(-errno);
        free(image);
        goto done;
    }
    image->kms_handle = bo.handle;
    if (!bo.handle || bo.size < bytes || bo.size > SIZE_MAX)
        ret = -EPROTO;
    else if (drmPrimeHandleToFD(ws->kms_fd, bo.handle, DRM_CLOEXEC | DRM_RDWR, &fd))
        ret = -errno;
    else if (drmPrimeFDToHandle(ws->fd, fd, &handle))
        ret = -errno;
    else
        ret = 0;
    if (fd >= 0)
        close(fd);
    if (!ret) {
        ret = publish_image(ws, handle, layout, required, image, out);
        goto done;
    }
    if (close_image_handles(image)) {
        image->next = ws->images;
        ws->images = image;
    } else {
        free(image);
    }
done:
    pthread_mutex_unlock(&ws->lock);
    return ret;
}

int poulsback_ws_image_create(struct poulsback_ws *ws, const struct poulsback_ws_layout *layout,
                              enum poulsback_ws_placement placement,
                              struct poulsback_ws_image **out)
{
    /* The 2D class even when never flipped: the display server copies from the image with the 2D
     * core. */
    const bool cursor = placement == POULSBACK_WS_PLACEMENT_CURSOR,
               scanout = cursor || placement == POULSBACK_WS_PLACEMENT_SCANOUT;
    const uint32_t flags = scanout ? POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC
                           : placement == POULSBACK_WS_PLACEMENT_WC ? POULSBACK_BO_CPU_WC
                                                                    : 0;
    const int ret = !ws || !out ? -EINVAL : checked_layout(layout);
    if (!ret && scanout && ws->kms_fd >= 0)
        return create_scanout_image(ws, layout, cursor, out);
    return ret ? ret
               : create_image(ws, layout, (uint64_t)layout->stride * layout->height, flags, false,
                              out);
}

int poulsback_ws_image_create_storage(struct poulsback_ws *ws, uint32_t bytes,
                                      enum poulsback_ws_placement placement,
                                      struct poulsback_ws_image **out)
{
    const bool private_texture = bytes > POULSBACK_IMAGE_MAX_BYTES;
    if (!ws || !out || !bytes || (bytes & 127u) || bytes > POULSBACK_IMAGE_TOTAL_BYTES)
        return -EINVAL;
    return create_image(ws, NULL, bytes,
                        placement == POULSBACK_WS_PLACEMENT_WC ? POULSBACK_BO_CPU_WC : 0,
                        private_texture, out);
}

/* LAYOUT is NULL for byte backing. */
static int import_fd(struct poulsback_ws *ws, int fd, const struct poulsback_ws_layout *layout,
                     uint64_t bytes, struct poulsback_ws_image **out)
{
    struct poulsback_ws_image *image;
    uint32_t handle;
    int ret;
    image = calloc(1, sizeof(*image));
    if (!image)
        return -ENOMEM;
    pthread_mutex_lock(&ws->lock);
    ret = drmPrimeFDToHandle(ws->fd, fd, &handle) ? -errno : 0;
    if (!ret)
        ret = publish_image(ws, handle, layout, bytes, image, out);
    else
        free(image);
    pthread_mutex_unlock(&ws->lock);
    return ret;
}

int poulsback_ws_image_import(struct poulsback_ws *ws, int fd,
                              const struct poulsback_ws_layout *layout,
                              struct poulsback_ws_image **out)
{
    int ret;
    if (!ws || !out || fd < 0)
        return -EINVAL;
    ret = checked_layout(layout);
    return ret ? ret : import_fd(ws, fd, layout, (uint64_t)layout->stride * layout->height, out);
}

int poulsback_ws_image_import_storage(struct poulsback_ws *ws, int fd, uint64_t bytes,
                                      struct poulsback_ws_image **out)
{
    if (!ws || !out || fd < 0 || !bytes || bytes > POULSBACK_IMAGE_MAX_BYTES)
        return -EINVAL;
    return import_fd(ws, fd, NULL, bytes, out);
}

int poulsback_ws_image_ref(struct poulsback_ws_image *image)
{
    int ret = 0;
    if (!image)
        return -EINVAL;
    pthread_mutex_lock(&image->ws->lock);
    if (!image->storage.handle)
        ret = -EIO;
    else if (image->refs == UINT_MAX)
        ret = -EOVERFLOW;
    else
        image->refs++;
    pthread_mutex_unlock(&image->ws->lock);
    return ret;
}

static int image_cpu_release(struct poulsback_ws_image *image);
static bool own_idle_reaped(struct poulsback_ws_image *image);
static int image_unref_locked(struct poulsback_ws_image *image)
{
    struct poulsback_ws_image **link;
    struct poulsback_ws *ws;
    int ret = 0;
    if (!image)
        return -EINVAL;
    ws = image->ws;
    if (image->mapped && image->refs <= 2) {
        /* the access holds the other reference, which its end drops: the last one must outlive
         * it */
        ret = -EBUSY;
    } else if (image->refs > 1) {
        image->refs--;
    } else if (image->mapped) {
        ret = -EBUSY;
    } else if (image->parent) {
        struct poulsback_ws_image *bo = image->parent;
        struct poulsback_ws_image **pack = &ws->pack[image->storage.bytes / 4096u];
        if (bo->refs == 1) {
            if (*pack == bo)
                *pack = NULL;
        } else {
            bo->live &= ~image->slot;
            if (!*pack)
                *pack = bo;
        }
        ret = image_unref_locked(bo);
        if (!ret)
            free(image);
    } else if (!(ret = image_cpu_release(image)) && !(ret = close_image_handles(image))) {
        for (link = &ws->images; *link != image; link = &(*link)->next) {
        }
        *link = image->next;
        free(image);
    }
    return ret;
}

int poulsback_ws_image_unref(struct poulsback_ws_image *image)
{
    struct poulsback_ws *ws;
    int ret;
    if (!image)
        return -EINVAL;
    ws = image->ws;
    pthread_mutex_lock(&ws->lock);
    ret = image_unref_locked(image);
    pthread_mutex_unlock(&ws->lock);
    return ret;
}

int poulsback_ws_image_info(struct poulsback_ws_image *image, struct poulsback_image_info *out)
{
    struct poulsback_ws_storage_info storage;
    int ret;
    if (!out)
        return -EINVAL;
    ret = poulsback_ws_image_storage_info(image, &storage);
    if (ret)
        return ret;
    if (!image->layout.width)
        return -EOPNOTSUPP;
    *out = (struct poulsback_image_info){.handle = storage.handle,
                                         .size = storage.bytes,
                                         .modifier = image->layout.modifier,
                                         .width = image->layout.width,
                                         .height = image->layout.height,
                                         .stride = image->layout.stride,
                                         .format = image->layout.format};
    return 0;
}

int poulsback_ws_image_storage_info(struct poulsback_ws_image *image,
                                    struct poulsback_ws_storage_info *out)
{
    if (!image || !out)
        return -EINVAL;
    if (!image->storage.handle)
        return -EIO;
    *out = image->storage;
    return 0;
}

int poulsback_ws_image_gpu(struct poulsback_ws_image *image, uint32_t *handle, uint64_t *gpu_va)
{
    if (!image || !handle || !gpu_va || !image->gpu_va)
        return -EINVAL;
    if (!image->storage.handle)
        return -EIO;
    *handle = image->storage.handle;
    *gpu_va = image->gpu_va;
    return 0;
}

/* Another client's jobs may use IMAGE from here on. */
static void image_shared_locked(struct poulsback_ws_image *image)
{
    if (image->own)
        image->ws->own_image[image->storage.handle] = NULL;
    image->own = false;
}
int poulsback_ws_image_export(struct poulsback_ws_image *image, int *fd)
{
    int exported, ret;
    if (!image || !fd)
        return -EINVAL;
    if (image->private_texture)
        return -EOPNOTSUPP;
    pthread_mutex_lock(&image->ws->lock);
    ret = !image->storage.handle ? -EIO : -EBUSY;
    if (image->storage.handle && !image->mapped) {
        image_shared_locked(image);
        ret = drmPrimeHandleToFD(image->ws->fd, image->storage.handle, DRM_CLOEXEC | DRM_RDWR,
                                 &exported)
                  ? -errno
                  : 0;
    }
    if (!ret)
        *fd = exported;
    pthread_mutex_unlock(&image->ws->lock);
    return ret;
}

static bool gpu_busy(struct poulsback_ws *ws, const unsigned *gpu_refs)
{
    bool busy;
    pthread_mutex_lock(&ws->lock);
    busy = *gpu_refs != 0;
    pthread_mutex_unlock(&ws->lock);
    return busy;
}
bool poulsback_ws_image_gpu_busy(struct poulsback_ws_image *image)
{
    return image && gpu_busy(image->ws, &image->gpu_refs);
}
bool poulsback_ws_image_write_combined(const struct poulsback_ws_image *image)
{
    return image && image->write_combined;
}
bool poulsback_ws_image_sole(struct poulsback_ws_image *image)
{
    bool sole;
    if (!image)
        return false;
    pthread_mutex_lock(&image->ws->lock);
    sole = image->refs == 1u && !image->mapped;
    pthread_mutex_unlock(&image->ws->lock);
    return sole;
}
/* The mapping is kept from the first map to the last unref, so a later map costs no mmap and no
 * page faults. The dma-buf fd is not: a process with a thousand mapped textures would run out of
 * descriptors. */
static int image_cpu_cache(struct poulsback_ws_image *image)
{
    void *mapping;
    if (image->mapping)
        return 0;
    mapping = mmap(NULL, (size_t)image->storage.bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                   image->ws->fd, (off_t)image->mmap_offset);
    if (mapping == MAP_FAILED)
        return -errno;
    image->mapping = mapping;
    return 0;
}
uint64_t poulsback_ws_image_retained(const struct poulsback_ws_image *image)
{
    return image->parent ? image->parent->storage.bytes : image->storage.bytes;
}
bool poulsback_ws_packed(const struct poulsback_ws_image *image)
{
    return image && image->parent;
}
static bool own_idle(const struct poulsback_ws_image *image);
/* Views keep the parent mapping and handle alive. A fresh slot has never been
 * sampled. Reusing a released slot also needs completion of the BO's jobs:
 * a submit can drop the last view reference while the GPU still reads it. */
int poulsback_ws_pack_sample(struct poulsback_ws *ws, const void *data, uint32_t size,
                             uint32_t storage, struct poulsback_ws_image **out)
{
    if (!ws || !data || !size || !out || size > storage || storage > POULSBACK_SAMPLE_MAX)
        return -EINVAL;
    const uint32_t span = (storage + 4095u) & ~4095u;
    /* One remaining view may pin at most 192 KiB of empty slots. */
    const unsigned count = MIN2(4u, 1u + (192u << 10) / span);
    const unsigned full = (1u << count) - 1u;
    struct poulsback_ws_image *view = calloc(1, sizeof(*view));
    if (!view)
        return -ENOMEM;
    pthread_mutex_lock(&ws->lock);
    struct poulsback_ws_image **pack = &ws->pack[span / 4096u];
    struct poulsback_ws_image *bo = *pack;
    if (bo && bo->used != bo->live && own_idle(bo))
        bo->used = bo->live;
    if (bo && bo->used != full) {
        bo->refs++;
    } else {
        pthread_mutex_unlock(&ws->lock);
        int ret =
            poulsback_ws_image_create_storage(ws, span * count, POULSBACK_WS_PLACEMENT_WC, &bo);
        if (ret) {
            free(view);
            return ret;
        }
        pthread_mutex_lock(&ws->lock);
        ret = image_cpu_cache(bo);
        if (ret) {
            (void)image_unref_locked(bo);
            pthread_mutex_unlock(&ws->lock);
            free(view);
            return ret;
        }
    }
    unsigned index = 0;
    while (bo->used & (1u << index))
        index++;
    view->slot = 1u << index;
    bo->live |= view->slot;
    bo->used |= view->slot;
    *pack = bo->live == full ? NULL : bo;
    view->ws = ws;
    view->refs = 1;
    view->parent = bo;
    view->private_texture = true;
    view->write_combined = true;
    view->storage = (struct poulsback_ws_storage_info){bo->storage.handle, span};
    view->gpu_va = bo->gpu_va + span * index;
    view->mapping = (uint8_t *)bo->mapping + span * index;
    pthread_mutex_unlock(&ws->lock);
    memcpy(view->mapping, data, size);
    *out = view;
    return 0;
}
static int image_cpu_release(struct poulsback_ws_image *image)
{
    if (!image->mapping)
        return 0;
    if (munmap(image->mapping, (size_t)image->storage.bytes))
        return POULSBACK_REFUSED(-errno);
    image->mapping = NULL;
    return 0;
}
/* Waits for the jobs whose use of IMAGE excludes ACCESS: START does nothing else, as the kernel's BO
 * dma-bufs have no CPU access hooks, and so it needs no END. */
static int image_sync(struct poulsback_ws_image *image, enum poulsback_ws_cpu_access access)
{
    struct dma_buf_sync sync = {.flags = (uint64_t)access | DMA_BUF_SYNC_START};
    int fd, ret;
    if (drmPrimeHandleToFD(image->ws->fd, image->storage.handle, DRM_CLOEXEC | DRM_RDWR, &fd))
        return -errno;
    ret = drmIoctl(fd, DMA_BUF_IOCTL_SYNC, &sync) ? -errno : 0;
    close(fd);
    return ret;
}
int poulsback_ws_image_cpu_begin(struct poulsback_ws_image *image,
                                 enum poulsback_ws_cpu_access access, void **address,
                                 uint64_t *size)
{
    int ret;
    if (!image || !address || !size || access < POULSBACK_WS_CPU_READ ||
        access > POULSBACK_WS_CPU_READ_WRITE)
        return -EINVAL;
    pthread_mutex_lock(&image->ws->lock);
    ret = -EIO;
    if (!image->storage.handle)
        goto done;
    ret = -EBUSY;
    if (image->mapped || image->gpu_refs)
        goto done;
    ret = -EOVERFLOW;
    if (image->refs == UINT_MAX)
        goto done;
    ret = image_cpu_cache(image);
    if (ret)
        goto done;
    if (!own_idle_reaped(image))
        ret = image_sync(image, access);
    if (ret) /* the mapping stays cached */
        goto done;
    image->mapped = true;
    image->refs++;
    *address = image->mapping;
    *size = image->storage.bytes;
done:
    pthread_mutex_unlock(&image->ws->lock);
    return ret;
}

void poulsback_ws_image_cpu_end(struct poulsback_ws_image *image)
{
    pthread_mutex_lock(&image->ws->lock);
    image->mapped = false;
    image->refs--;
    pthread_mutex_unlock(&image->ws->lock);
}

static int buffer_alloc(void *data, uint64_t bytes, struct poulsback_slab_bo *out)
{
    struct poulsback_ws *ws = data;
    struct poulsback_frame_bo bo;
    /* write-back pages, snooped GPU access (HW-CACHE-002) */
    int ret = poulsback_bo_create(ws->fd, POULSBACK_BO_CLASS_GENERAL,
                                  ws->creation_nowait ? POULSBACK_BO_NO_WAIT : 0u, bytes,
                                  PROT_READ | PROT_WRITE, &bo);
    if (ret)
        return POULSBACK_REFUSED(ret);
    *out = (struct poulsback_slab_bo){bo.handle, bo.gpu_va, bo.size, bo.map};
    return 0;
}
static void buffer_free(void *data, struct poulsback_slab_bo *bo)
{
    struct poulsback_ws *ws = data;
    if (munmap(bo->map, (size_t)bo->size))
        (void)POULSBACK_REFUSED(-errno);
    (void)poulsback_bo_close(ws->fd, bo->handle);
}
void poulsback_ws_buffer_ops(struct poulsback_ws *ws, struct poulsback_slab_ops *out)
{
    *out = (struct poulsback_slab_ops){ws, buffer_alloc, buffer_free};
}

struct poulsback_ws_depth {
    struct poulsback_ws *ws;
    struct poulsback_ws_depth *next;
    uint32_t handle, width, height;
    unsigned refs, gpu_refs;
    int error;
    bool held;
    uint64_t gpu_va, size;
    uint32_t *mapping;
    /* PINS: renders whose kept job or open chain names the tiled planes (render_pin), which no map
     * may make linear meanwhile. STAGING: the linear copy that such a map gets instead. */
    bool tiled, floats, staged_write;
    uint32_t stencil_at; /* where the stencil plane of FLOATS begins, 0: none */
    unsigned pins;
    uint32_t *staging;
    struct poulsback_ws_box staged_box; /* the pixels of the planes that the staged map covers */
};
struct render_job {
    struct render_job *next;
    struct poulsback_ws_image *target, *source; /* source: a copy's, NULL within one image */
    struct poulsback_ws_depth *depth;
    uint64_t id, sequence; /* sequence: the frame's buffer job number, or 0 */
    bool retired;
    struct pipe_fence_handle *fence;
};
struct poulsback_ws_render {
    struct poulsback_ws_render *next;
    struct poulsback_ws *ws;
    struct render_job *jobs;
    struct render_job *prepared_jobs;
    unsigned prepared_count;
    int error;
    bool held;
    bool loss_noted; /* its context has noted a GPU loss: its other failed jobs count no more */
    struct poulsback_engine *engine;
    uint64_t engine_jobs, open_sequence;
    /* the depth that its kept job or open chain names (render_pin) */
    struct poulsback_ws_depth *tiled_pin;
};
static int render_hold(struct poulsback_ws_render *r, int error)
{
    if (!r->error)
        r->error = error;
    r->held = true;
    for (struct render_job *job = r->jobs; job; job = job->next)
        if (job->depth) {
            job->depth->held = true;
            if (!job->depth->error)
                job->depth->error = error;
        }
    return error;
}

/* A failed job of R's context, read by whichever context asks: its loss counts unless that context
 * has noted one, which would reach a context created since. */
static int job_lost_locked(struct poulsback_ws_render *r, const struct render_job *job, int error)
{
    if (r->loss_noted)
        return error;
    r->loss_noted = error == -EIO;
    return poulsback_fence_lost(job->fence, error);
}
void poulsback_ws_render_loss_noted(struct poulsback_ws_render *r)
{
    if (!r)
        return;
    pthread_mutex_lock(&r->ws->lock);
    r->loss_noted = true;
    pthread_mutex_unlock(&r->ws->lock);
}

/* Whether a running job of the image has failed. A pending one is no obstacle: the KMS commit waits
 * for the BO's writers. */
static int kms_jobs_locked(struct poulsback_ws_image *image)
{
    unsigned found = 0;
    for (struct poulsback_ws_render *r = image->ws->renders; r; r = r->next) {
        for (struct render_job *job = r->jobs; job; job = job->next) {
            int status, ret;
            if (job->target != image && job->source != image)
                continue;
            found++;
            if (r->held || r->error)
                return r->error ? r->error : -EIO;
            if (job->retired || !job->fence)
                return -EBUSY;
            ret = poulsback_fence_completion(job->fence, &status);
            if (ret == -EINTR)
                return ret;
            if (ret || status < 0)
                return render_hold(r, job_lost_locked(r, job, ret ? ret : status));
        }
    }
    return found == image->gpu_refs ? 0 : -EIO;
}

/* Imports the image into the KMS fd, for a compositor that adds a client's buffer as a framebuffer.
 * GEM handles are per file and not counted per import: if the caller itself, or a second screen on
 * that fd, imported the same dma-buf, it would share this handle and lose it when the image closes
 * it (docs/internals/mesa/wayland.md#wayland-desktop). All imports into this winsys are one
 * image. */
static int kms_import_locked(struct poulsback_ws_image *image)
{
    uint32_t handle;
    int fd, ret;
    image_shared_locked(image);
    if (drmPrimeHandleToFD(image->ws->fd, image->storage.handle, DRM_CLOEXEC, &fd))
        return -errno;
    ret = drmPrimeFDToHandle(image->ws->kms_fd, fd, &handle) ? -errno : 0;
    close(fd);
    if (!ret)
        image->kms_handle = handle;
    return ret;
}

int poulsback_ws_image_kms_handle(struct poulsback_ws_image *image, uint32_t *handle)
{
    int ret;
    if (!image || !handle)
        return -EINVAL;
    pthread_mutex_lock(&image->ws->lock);
    /* a write-back image can be no framebuffer */
    if (image->parent)
        ret = -EOPNOTSUPP;
    else if (!image->kms_handle &&
             (image->ws->kms_fd < 0 || (image->layout.width && !image->write_combined)))
        ret = -EOPNOTSUPP;
    else if (!image->storage.handle)
        ret = -EIO;
    else
        ret = image->mapped ? -EBUSY : kms_jobs_locked(image);
    if (!ret && !image->kms_handle)
        ret = kms_import_locked(image);
    if (!ret)
        *handle = image->kms_handle;
    pthread_mutex_unlock(&image->ws->lock);
    return ret;
}

int poulsback_ws_render_publication_prepare(struct poulsback_ws_render *r, bool copy)
{
    int ret;
    if (!r || !r->engine)
        return -EINVAL;
    pthread_mutex_lock(&r->ws->lock);
    ret = r->held ? -EIO : poulsback_engine_publication_prepare(r->engine, false);
    if (!ret && copy)
        ret = poulsback_engine_publication_prepare(r->engine, true);
    while (!ret && r->prepared_count < (copy ? 2u : 1u)) {
        struct render_job *job = calloc(1, sizeof(*job));
        if (!job) {
            ret = -ENOMEM;
            break;
        }
        job->next = r->prepared_jobs;
        r->prepared_jobs = job;
        r->prepared_count++;
    }
    pthread_mutex_unlock(&r->ws->lock);
    return ret;
}
static struct render_job *job_allocate(struct poulsback_ws_render *r)
{
    struct render_job *job = r->prepared_jobs;
    if (!job)
        return calloc(1, sizeof(*job));
    r->prepared_jobs = job->next;
    r->prepared_count--;
    job->next = NULL;
    return job;
}

int poulsback_ws_render_create(struct poulsback_ws *ws, void (*reclaim)(void *data), void *data,
                               struct poulsback_ws_render **out)
{
    struct poulsback_ws_render *r;
    int ret;
    if (!ws || !out)
        return -EINVAL;
    r = calloc(1, sizeof(*r));
    if (!r)
        return -ENOMEM;
    ret = poulsback_engine_create_reclaiming(ws->fd, reclaim, data, &r->engine);
    if (ret) {
        free(r);
        return ret;
    }
    poulsback_engine_witness_report(r->engine, poulsback_metrics_loop_truncated);
    r->ws = ws;
    pthread_mutex_lock(&ws->lock);
    r->next = ws->renders;
    ws->renders = r;
    pthread_mutex_unlock(&ws->lock);
    *out = r;
    return 0;
}
static bool canonical_depth(struct poulsback_ws *ws, struct poulsback_ws_depth *depth)
{
    for (struct poulsback_ws_depth *p = ws->depths; p; p = p->next)
        if (p == depth)
            return p->refs && p->refs < UINT_MAX && p->gpu_refs < UINT_MAX && p->handle && !p->held;
    return false;
}
int poulsback_ws_depth_create(struct poulsback_ws_render *r, uint32_t width, uint32_t height,
                              enum poulsback_ws_depth_form form, struct poulsback_ws_depth **out)
{
    const uint64_t words = poulsback_frame_depth_bytes(width, height);
    struct poulsback_ws_depth *d;
    int ret;
    if (!r || !out || *out || !width || !height || width > 2048 || height > 2048)
        return -EINVAL;
    pthread_mutex_lock(&r->ws->lock);
    if (r->held || r->error) {
        ret = r->error ? r->error : -EIO;
        goto done;
    }
    d = calloc(1, sizeof(*d));
    if (!d) {
        ret = -ENOMEM;
        goto done;
    }
    d->ws = r->ws;
    d->width = width;
    d->height = height;
    d->tiled = form == POULSBACK_WS_DEPTH_TILED;
    d->floats = form >= POULSBACK_WS_DEPTH_FLOATS;
    d->stencil_at = form == POULSBACK_WS_DEPTH_FLOATS_STENCIL ? (uint32_t)words : 0;
    d->refs = 1;
    d->next = r->ws->depths;
    r->ws->depths = d;
    /* Write-combined: the CPU touches depth rarely. */
    struct poulsback_frame_bo bo;
    ret = poulsback_bo_create(r->ws->fd, POULSBACK_BO_CLASS_DEPTH, POULSBACK_BO_CPU_WC,
                              words + (d->stencil_at ? words / 4u : 0), PROT_NONE, &bo);
    /* A refused BO_CREATE made no handle. After -EFAULT (DRM's copy-out) there may be one, and -EIO
     * is the loss. */
    if (ret && ret != -EFAULT && ret != -EIO) {
        r->ws->depths = d->next;
        free(d);
    } else if (ret) {
        d->held = true;
        d->error = ret;
        render_hold(r, ret);
    } else {
        d->handle = bo.handle;
        d->gpu_va = bo.gpu_va;
        d->size = bo.size;
        *out = d;
    }
done:
    pthread_mutex_unlock(&r->ws->lock);
    return ret;
}
int poulsback_ws_depth_gpu(struct poulsback_ws_depth *d, uint32_t *handle, uint64_t *gpu_va)
{
    if (!d || !handle || !gpu_va || !d->gpu_va)
        return -EINVAL;
    *handle = d->handle;
    *gpu_va = d->gpu_va;
    return 0;
}
int poulsback_ws_depth_ref(struct poulsback_ws_depth *d)
{
    int ret = 0;
    if (!d)
        return -EINVAL;
    pthread_mutex_lock(&d->ws->lock);
    if (!canonical_depth(d->ws, d))
        ret = d->error ? d->error : -EINVAL;
    else
        ++d->refs;
    pthread_mutex_unlock(&d->ws->lock);
    return ret;
}
static int depth_unref_locked(struct poulsback_ws_depth *d)
{
    struct poulsback_ws_depth **link;
    int ret;
    if (d->refs > 1) {
        --d->refs;
        return 0;
    }
    if (!d->refs || d->gpu_refs || d->held || d->mapping)
        return d->error ? d->error : -EBUSY;
    ret = poulsback_bo_close(d->ws->fd, d->handle);
    if (ret) {
        d->held = true;
        d->error = ret;
        return ret;
    }
    for (link = &d->ws->depths; *link != d; link = &(*link)->next) {
    }
    *link = d->next;
    free(d);
    return 0;
}
int poulsback_ws_depth_unref(struct poulsback_ws_depth *d)
{
    struct poulsback_ws *ws;
    int ret;
    if (!d)
        return -EINVAL;
    ws = d->ws;
    pthread_mutex_lock(&ws->lock);
    ret = depth_unref_locked(d);
    pthread_mutex_unlock(&ws->lock);
    return ret;
}
bool poulsback_ws_depth_gpu_busy(struct poulsback_ws_depth *d)
{
    return d && gpu_busy(d->ws, &d->gpu_refs);
}
/* Makes D's planes, of PITCH words by ROWS at MAPPING, linear for good. FALSE without memory. No
 * job may hold them, nor a pin. */
static bool detile(struct poulsback_ws_depth *d, uint32_t *mapping, uint32_t pitch, uint32_t rows)
{
    uint32_t *linear = malloc((size_t)pitch * rows * 4u);
    if (!linear)
        return false;
    sgx535_zls_relayout(linear, mapping, pitch, rows, 0);
    memcpy(mapping, linear, (size_t)pitch * rows * 4u);
    free(linear);
    d->tiled = false;
    return true;
}
/* NULL with *RET set when it cannot be mapped. */
static uint32_t *depth_map_locked(struct poulsback_ws_depth *d, int *ret)
{
    struct poulsback_bo_info bo = {.abi = POULSBACK_BO_ABI, .handle = d->handle};
    void *mapping;
    *ret = d->held ? (d->error ? d->error : -EIO) : d->gpu_refs || d->mapping ? -EBUSY : 0;
    if (!*ret && drmIoctl(d->ws->fd, DRM_IOCTL_PB_BO_INFO, &bo))
        *ret = -errno;
    if (*ret)
        return NULL;
    mapping = mmap(NULL, (size_t)d->size, PROT_READ | PROT_WRITE, MAP_SHARED, d->ws->fd,
                   (off_t)bo.mmap_offset);
    if (mapping == MAP_FAILED) {
        *ret = -errno;
        return NULL;
    }
    return mapping;
}
/* BOX of the planes of floats at MAPPING, as D24S8 words of its place in COPY, or with BACK the
 * words into the planes. */
static void floats_convert(const struct poulsback_ws_depth *d, void *mapping, uint32_t *copy,
                           const struct poulsback_ws_box *box, bool back)
{
    const uint32_t pitch = (d->width + 31u) & ~31u;
    for (uint32_t y = box->y; y < box->y + box->height; y++) {
        float *depth = (float *)mapping + (size_t)y * pitch;
        uint8_t *stencil =
            d->stencil_at ? (uint8_t *)mapping + d->stencil_at + (size_t)y * pitch : NULL;
        uint32_t *word = copy + (size_t)y * pitch;
        for (uint32_t x = box->x; x < box->x + box->width; x++) {
            const uint32_t z24 = z24_of_float(depth[x]);
            if (!back) {
                word[x] = z24 | (stencil ? (uint32_t)stencil[x] << 24 : 0);
                continue;
            }
            if ((word[x] & Z24_MAX) != z24)
                depth[x] = float_of_z24(word[x] & Z24_MAX);
            if (stencil)
                stencil[x] = (uint8_t)(word[x] >> 24);
        }
    }
}
int poulsback_ws_depth_cpu_access(struct poulsback_ws_depth *d, bool write,
                                  const struct poulsback_ws_box *box, void **address,
                                  uint32_t *stride)
{
    uint32_t *mapping;
    int ret;
    if (!d || !box || !address || !stride)
        return -EINVAL;
    pthread_mutex_lock(&d->ws->lock);
    mapping = depth_map_locked(d, &ret);
    if (mapping) {
        const uint32_t pitch = (d->width + 31u) & ~31u, rows = (d->height + 31u) & ~31u;
        /* a pin needs the planes to stay tiled: the map gets a linear copy */
        const bool copied = d->floats || (d->tiled && d->pins);
        uint32_t *copy = copied ? malloc((size_t)pitch * rows * 4u) : NULL;
        if (copy) {
            if (d->floats)
                floats_convert(d, mapping, copy, box, false);
            else
                sgx535_zls_relayout(copy, mapping, pitch, rows, 0);
            d->staging = copy;
            d->staged_write = write;
            d->staged_box = *box;
        }
        if ((copied && !copy) || (d->tiled && !d->pins && !detile(d, mapping, pitch, rows))) {
            if (munmap(mapping, (size_t)d->size))
                (void)POULSBACK_REFUSED(-errno);
            ret = -ENOMEM;
        } else {
            d->mapping = mapping;
            *address = copy ? copy : mapping;
            *stride = pitch * 4u;
        }
    }
    pthread_mutex_unlock(&d->ws->lock);
    return ret;
}
int poulsback_ws_depth_untile(struct poulsback_ws_depth *d)
{
    uint32_t *mapping;
    int ret = 0;
    if (!d)
        return -EINVAL;
    pthread_mutex_lock(&d->ws->lock);
    if (d->tiled && d->pins)
        ret = -EBUSY;
    else if (d->tiled && (mapping = depth_map_locked(d, &ret))) {
        if (!detile(d, mapping, (d->width + 31u) & ~31u, (d->height + 31u) & ~31u))
            ret = -ENOMEM;
        if (munmap(mapping, (size_t)d->size))
            (void)POULSBACK_REFUSED(-errno);
    }
    pthread_mutex_unlock(&d->ws->lock);
    return ret;
}
bool poulsback_ws_depth_tiled(const struct poulsback_ws_depth *d)
{
    return d && d->tiled;
}
int poulsback_ws_depth_cpu_end(struct poulsback_ws_depth *d)
{
    int ret;
    if (!d)
        return -EINVAL;
    pthread_mutex_lock(&d->ws->lock);
    if (d->mapping && d->staging) {
        const uint32_t pitch = (d->width + 31u) & ~31u;
        const struct poulsback_ws_box b = d->staged_box;
        if (d->floats && d->staged_write)
            floats_convert(d, d->mapping, d->staging, &b, true);
        for (uint32_t r = b.y; !d->floats && d->staged_write && r < b.y + b.height; r++)
            for (uint32_t x = b.x; x < b.x + b.width; x++)
                d->mapping[sgx535_zls_tiled_index(pitch, x, r)] = d->staging[r * pitch + x];
        free(d->staging);
        d->staging = NULL;
    }
    ret = !d->mapping                           ? -EINVAL
          : munmap(d->mapping, (size_t)d->size) ? POULSBACK_REFUSED(-errno)
                                                : 0;
    if (!ret)
        d->mapping = NULL;
    pthread_mutex_unlock(&d->ws->lock);
    return ret;
}
/* Drops a completed job's reference. A failed cleanup keeps the slot and the count, for the next
 * reap. */
static int release_job_image(struct poulsback_ws_image **slot)
{
    struct poulsback_ws_image *image = *slot;
    int ret;
    if (!image)
        return 0;
    --image->gpu_refs;
    if ((ret = image_unref_locked(image))) {
        ++image->gpu_refs;
        return ret;
    }
    *slot = NULL;
    return 0;
}
/* The kernel is asked once for all jobs, so a reap costs one system call while they run. COUNT: a
 * job's -EIO is noted as a loss (job_lost_locked), for the reset status; the render's destroy does
 * not count, as the engine's waits there do not (owner_wait in poulsback_engine.c). */
static int reap_locked(struct poulsback_ws_render *r, bool count)
{
    struct render_job **link, *job;
    bool asked = false;
    int ret, first = 0;
    if (r->held)
        return r->error ? r->error : -EIO;
    for (link = &r->jobs; (job = *link);) {
        if (!job->retired) {
            int status = 0;
            ret = poulsback_fence_completion_of(job->fence, &asked, &status);
            if ((ret && ret != -EINTR) || status < 0) {
                ret = ret ? ret : status;
                return render_hold(r, count ? job_lost_locked(r, job, ret) : ret);
            }
            if (ret == -EINTR || !status) {
                first = -EBUSY;
                link = &job->next;
                continue;
            }
            poulsback_fence_reference(&job->fence, NULL);
            job->retired = true;
        }
        if ((ret = release_job_image(&job->target)) || (ret = release_job_image(&job->source)))
            return ret;
        if (job->depth) {
            --job->depth->gpu_refs;
            ret = depth_unref_locked(job->depth);
            if (ret) {
                ++job->depth->gpu_refs;
                return ret;
            }
            job->depth = NULL;
        }
        *link = job->next;
        if (r->prepared_count < 2u) {
            memset(job, 0, sizeof(*job));
            job->next = r->prepared_jobs;
            r->prepared_jobs = job;
            r->prepared_count++;
        } else {
            free(job);
        }
    }
    return first;
}
int poulsback_ws_render_reap(struct poulsback_ws_render *r)
{
    int ret;
    if (!r)
        return -EINVAL;
    pthread_mutex_lock(&r->ws->lock);
    ret = reap_locked(r, true);
    pthread_mutex_unlock(&r->ws->lock);
    return ret;
}
/* The per-draw calls take no lock, since only the render's own context makes them; ws->lock guards
 * the jobs, references and sequences that other contexts read. A held render refuses at the
 * submit. */
int poulsback_ws_render_draw(struct poulsback_ws_render *r,
                             const struct poulsback_frame_shape *shape,
                             const struct poulsback_frame_vertices *vertices)
{
    if (!r || !r->engine)
        return -EINVAL;
    return poulsback_engine_draw(r->engine, shape, vertices);
}
int poulsback_ws_render_draw_gpu(struct poulsback_ws_render *r,
                                 const struct poulsback_frame_shape *shape,
                                 const struct poulsback_frame_gpu_draw *draw)
{
    if (!r || !r->engine)
        return -EINVAL;
    return poulsback_engine_draw_gpu(r->engine, shape, draw);
}
int poulsback_ws_render_draw_gpu_pair(struct poulsback_ws_render *r,
                                      const struct poulsback_frame_shape *const shape[2],
                                      const struct poulsback_frame_gpu_draw draw[2])
{
    if (!r || !r->engine)
        return -EINVAL;
    return poulsback_engine_draw_gpu_pair(r->engine, shape, draw);
}
int poulsback_ws_render_stream(struct poulsback_ws_render *r, uint32_t bytes, uint32_t alignment,
                               void **cpu, uint64_t *address, uint32_t *handle)
{
    if (!r || !r->engine)
        return -EINVAL;
    return poulsback_engine_stream(r->engine, bytes, alignment, cpu, address, handle);
}
bool poulsback_ws_render_local_fits(struct poulsback_ws_render *r, uint32_t vertex_stride,
                                    uint32_t fragment_stride)
{
    /* the preparation that follows refuses instead */
    return !r || !r->engine ||
           poulsback_engine_local_fits(r->engine, vertex_stride, fragment_stride);
}
int poulsback_ws_render_local(struct poulsback_ws_render *r, enum poulsback_local_stage stage,
                              uint32_t stride, uint32_t bytes, uint64_t *address)
{
    if (!r || !r->engine)
        return -EINVAL;
    return poulsback_engine_local(r->engine, stage, stride, bytes, address);
}
int poulsback_ws_render_witness(struct poulsback_ws_render *r, const char *name, uint32_t *address)
{
    if (!r || !r->engine)
        return -EINVAL;
    return poulsback_engine_witness(r->engine, name, address);
}
void poulsback_ws_render_witnesses_done(struct poulsback_ws_render *r)
{
    if (r && r->engine)
        poulsback_engine_witnesses_done(r->engine);
}
int poulsback_ws_render_prepare(struct poulsback_ws_render *r,
                                const struct poulsback_frame_space *space,
                                const struct poulsback_frame_prepare *items, uint32_t count)
{
    if (!r || !r->engine)
        return -EINVAL;
    return poulsback_engine_prepare(r->engine, space, items, count);
}

void poulsback_ws_render_sequence(struct poulsback_ws_render *r, uint64_t *address,
                                  uint32_t *handle)
{
    poulsback_engine_sequence(r->engine, address, handle);
}
uint64_t poulsback_ws_render_frame_sequence(struct poulsback_ws_render *r)
{
    /* only the render's own thread changes it, under the lock for the others' reads */
    if (!r->open_sequence) {
        pthread_mutex_lock(&r->ws->lock);
        r->open_sequence = ++r->ws->sequence;
        pthread_mutex_unlock(&r->ws->lock);
    }
    return r->open_sequence;
}
static uint64_t completed_locked(const struct poulsback_ws *ws)
{
    uint64_t low = UINT64_MAX;
    for (const struct poulsback_ws_render *r = ws->renders; r; r = r->next) {
        for (struct render_job *job = r->jobs; job; job = job->next)
            if (job->sequence && !job->retired && job->sequence < low)
                low = job->sequence;
    }
    return low == UINT64_MAX ? ws->sequence : low - 1u;
}
uint64_t poulsback_ws_render_open_frame(const struct poulsback_ws_render *r)
{
    return r->open_sequence;
}
bool poulsback_ws_frame_open(struct poulsback_ws *ws, uint64_t sequence)
{
    bool open = false;
    pthread_mutex_lock(&ws->lock);
    for (const struct poulsback_ws_render *r = ws->renders; r && !open; r = r->next)
        open = r->open_sequence == sequence;
    pthread_mutex_unlock(&ws->lock);
    return open;
}
static void reap_all_locked(struct poulsback_ws *ws)
{
    for (struct poulsback_ws_render *r = ws->renders; r; r = r->next)
        (void)reap_locked(r, true);
}
/* Whether IMAGE is an own one that no submitted job uses, as of the last reap. */
static bool own_idle(const struct poulsback_ws_image *image)
{
    return image->own && !image->gpu_refs && image->last_use <= completed_locked(image->ws);
}
static bool own_idle_reaped(struct poulsback_ws_image *image)
{
    if (!image->own || own_idle(image))
        return image->own;
    reap_all_locked(image->ws);
    return own_idle(image);
}
int poulsback_ws_image_jobs(struct poulsback_ws_image *image, bool *busy)
{
    struct pipe_fence_handle *fence = NULL;
    int ret;
    pthread_mutex_lock(&image->ws->lock);
    const bool own = image->own;
    *busy = !own_idle(image);
    pthread_mutex_unlock(&image->ws->lock);
    if (own)
        return 0;
    ret = poulsback_ws_storage_fence(image->ws, image, NULL, NULL, &fence);
    *busy = fence != NULL;
    poulsback_fence_reference(&fence, NULL);
    return ret;
}
uint64_t poulsback_ws_completed(struct poulsback_ws *ws)
{
    uint64_t done;
    pthread_mutex_lock(&ws->lock);
    reap_all_locked(ws);
    done = completed_locked(ws);
    pthread_mutex_unlock(&ws->lock);
    return done;
}
int poulsback_ws_storage_fence(struct poulsback_ws *ws, struct poulsback_ws_image *image,
                               struct poulsback_ws_depth *depth,
                               const struct poulsback_slab_entry *buffer,
                               struct pipe_fence_handle **out)
{
    /* every fence, as gpu_refs count readers and writers alike */
    struct dma_buf_export_sync_file sync = {.flags = DMA_BUF_SYNC_RW, .fd = -1};
    struct pipe_fence_handle *f = NULL;
    uint32_t handle;
    int buf, ret, status = 0;
    if (!out)
        return -EINVAL;
    *out = NULL;
    ws = image ? image->ws : depth ? depth->ws : ws;
    handle = image ? image->storage.handle : depth ? depth->handle : buffer ? buffer->handle : 0;
    if (!ws || !handle)
        return -EINVAL;
    if (image) {
        pthread_mutex_lock(&ws->lock);
        const bool idle = own_idle_reaped(image);
        pthread_mutex_unlock(&ws->lock);
        if (idle)
            return 0;
    }
    if (drmPrimeHandleToFD(ws->fd, handle, DRM_CLOEXEC, &buf))
        return -errno;
    ret = drmIoctl(buf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &sync) ? -errno : 0;
    close(buf);
    if (!ret && (ret = poulsback_fence_prepare_native(&f)))
        close(sync.fd);
    if (!ret && !(ret = poulsback_fence_bind_native(f, sync.fd)))
        ret = poulsback_fence_completion(f, &status);
    if (!ret && status <= 0) /* pending, or failed: the wait reports it */
        *out = f;
    else
        poulsback_fence_reference(&f, NULL);
    return ret;
}
int poulsback_ws_fence_wait(struct pipe_screen *screen, struct pipe_fence_handle *fence)
{
    const int ret = poulsback_fence_wait(screen, fence);
    poulsback_fence_reference(&fence, NULL);
    return ret;
}
uint64_t poulsback_ws_completed_seen(struct poulsback_ws *ws)
{
    uint64_t done;
    pthread_mutex_lock(&ws->lock);
    done = completed_locked(ws);
    pthread_mutex_unlock(&ws->lock);
    return done;
}
void poulsback_ws_creation_nowait(struct poulsback_ws *ws, bool nowait)
{
    ws->creation_nowait = nowait;
}
void poulsback_ws_render_retry(struct poulsback_ws_render *r)
{
    if (r && r->engine)
        poulsback_engine_wait_next(r->engine);
}
void poulsback_ws_render_retried(struct poulsback_ws_render *r)
{
    if (r && r->engine)
        poulsback_engine_wait_done(r->engine);
}
static void render_pin(struct poulsback_ws_render *r, struct poulsback_ws_depth *depth);
void poulsback_ws_render_discard(struct poulsback_ws_render *r)
{
    if (!r || !r->engine)
        return;
    pthread_mutex_lock(&r->ws->lock);
    if (!r->held) {
        poulsback_engine_discard(r->engine);
        r->open_sequence = 0;
        render_pin(r, r->tiled_pin);
    }
    pthread_mutex_unlock(&r->ws->lock);
}
void poulsback_ws_render_frame_start(struct poulsback_ws_render *r)
{
    if (r && r->engine)
        *poulsback_engine_frame_use(r->engine) = (struct poulsback_frame_use){0};
}
void poulsback_ws_render_clear(struct poulsback_ws_render *r, bool zs)
{
    poulsback_ws_render_discard(r);
    if (r && r->engine) {
        struct poulsback_frame_use *use = poulsback_engine_frame_use(r->engine);
        use->whole = true;
        use->zs |= zs;
        use->zs_written |= zs;
    }
}
void poulsback_ws_render_frame_use(struct poulsback_ws_render *r, struct poulsback_frame_use *out)
{
    *out = r && r->engine
               ? *poulsback_engine_frame_use(r->engine)
               : (struct poulsback_frame_use){.whole = true, .zs = true, .zs_written = true};
    out->zs |= out->zs_before;
}
bool poulsback_ws_render_zs_taken(struct poulsback_ws_render *r)
{
    if (!r || !r->engine)
        return true;
    struct poulsback_frame_use *use = poulsback_engine_frame_use(r->engine);
    const bool zs = use->zs;
    use->zs_before |= zs;
    use->zs = false;
    return zs;
}
void poulsback_ws_render_utility(struct poulsback_ws_render *r, bool utility)
{
    if (r && r->engine)
        poulsback_engine_utility(r->engine, utility);
}
bool poulsback_ws_render_utility_open(struct poulsback_ws_render *r)
{
    return r && r->engine && poulsback_engine_utility_open(r->engine);
}
int poulsback_ws_render_load(struct poulsback_ws_render *r, bool sampled)
{
    if (!r || !r->engine)
        return -EINVAL;
    return poulsback_engine_load(r->engine, sampled);
}
void poulsback_ws_render_offset(struct poulsback_ws_render *r, const uint32_t words[3])
{
    if (r && r->engine)
        poulsback_engine_offset(r->engine, words);
}
int poulsback_ws_render_query(struct poulsback_ws_render *r, uint8_t mask, uint32_t slot)
{
    return r && r->engine ? poulsback_engine_query(r->engine, mask, slot) : -EINVAL;
}
void poulsback_ws_render_query_counts(struct poulsback_ws_render *r, uint32_t slot,
                                      uint32_t counts[8])
{
    if (r && r->engine)
        poulsback_engine_query_counts(r->engine, slot, counts);
    else
        memset(counts, 0, 8 * sizeof(*counts));
}
uint32_t poulsback_ws_render_draws(struct poulsback_ws_render *r)
{
    return r && r->engine ? poulsback_engine_draws(r->engine) : 0;
}
bool poulsback_ws_render_frame_kept(const struct poulsback_ws_render *r)
{
    return poulsback_engine_resubmittable(r->engine) || poulsback_engine_draws(r->engine);
}
bool poulsback_ws_render_nostore_split(const struct poulsback_ws_render *r)
{
    return r && r->engine && poulsback_engine_nostore_split(r->engine);
}
bool poulsback_ws_render_has_2d(const struct poulsback_ws_render *r)
{
    return r && r->engine && poulsback_engine_has_2d(r->engine);
}
static bool image_ref_available(const struct poulsback_ws_image *image)
{
    return !image->mapped && image->refs < UINT_MAX && image->gpu_refs < UINT_MAX;
}
static void capture_job(struct poulsback_ws_render *r, struct render_job *job,
                        struct poulsback_ws_image *target, struct poulsback_ws_image *source,
                        struct poulsback_ws_depth *depth, uint64_t sequence)
{
    job->target = target;
    ++target->refs;
    ++target->gpu_refs;
    if (source && source != target) {
        job->source = source;
        ++source->refs;
        ++source->gpu_refs;
    }
    job->depth = depth;
    if (depth) {
        ++depth->refs;
        ++depth->gpu_refs;
    }
    job->sequence = sequence;
    job->next = r->jobs;
    r->jobs = job;
}
/* Pins DEPTH while R's engine keeps a refused job or has a chain open, which was written with
 * DEPTH's tiling and runs later; in any other state the pin goes. */
static void render_pin(struct poulsback_ws_render *r, struct poulsback_ws_depth *depth)
{
    struct poulsback_ws_depth *old = r->tiled_pin;
    const bool keep =
        depth && r->engine &&
        (poulsback_engine_resubmittable(r->engine) || poulsback_engine_chain_open(r->engine));
    if (keep && old == depth)
        return;
    r->tiled_pin = keep ? depth : NULL;
    if (keep)
        ++depth->refs, ++depth->pins;
    if (old) {
        --old->pins;
        /* a held, failed or mapped depth keeps the pin's reference */
        (void)depth_unref_locked(old);
    }
}
static int record_job(struct poulsback_ws_render *r, struct render_job *job,
                      enum poulsback_publication publication, int error,
                      struct pipe_fence_handle **completion, uint64_t *identity)
{
    if (error || publication != POULSBACK_PUBLICATION_CONFIRMED || !job->fence)
        return render_hold(r, error ? error : -EPROTO);
    job->id = ++r->engine_jobs;
    if (identity)
        *identity = job->id;
    poulsback_fence_reference(completion, job->fence);
    return 0;
}
/* SEQUENCE is the last use of the own images that R's published job names. */
static void number_images(const struct poulsback_ws_render *r, uint64_t sequence)
{
    const struct poulsback_ws *ws = r->ws;
    uint32_t count;
    const struct poulsback_submit_bo *bos = poulsback_engine_job_bos(r->engine, &count);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t handle = bos[i].handle;
        struct poulsback_ws_image *image = handle < ws->own_images ? ws->own_image[handle] : NULL;
        if (image && image->last_use < sequence)
            image->last_use = sequence;
    }
}
/* For a job that queued nothing: the reap drops its references. A failed cleanup is kept apart from
 * the submit's error. */
static void cancel_job(struct poulsback_ws_render *r, struct render_job *job)
{
    job->retired = true;
    job->sequence = 0;
    (void)reap_locked(r, true);
}
/* In bytes; 0: the frame's width. */
static uint32_t depth_stride(const struct poulsback_ws_depth *depth,
                             const struct poulsback_ws_target *place)
{
    return place->mixed_pitch ? ((depth->width + 31u) & ~31u) * 4u : 0;
}

int poulsback_ws_render_split_ready(struct poulsback_ws_render *r,
                                    const struct poulsback_ws_depth *depth,
                                    const struct poulsback_ws_target *place, bool stencil)
{
    int ret;
    if (!r || !r->engine || !depth || !place)
        return -EINVAL;
    pthread_mutex_lock(&r->ws->lock);
    ret = r->held ? -EIO
                  : poulsback_engine_split_ready(r->engine, depth->width, depth->height,
                                                 depth_stride(depth, place), stencil);
    pthread_mutex_unlock(&r->ws->lock);
    return ret;
}

int poulsback_ws_render_mask_ready(struct poulsback_ws_render *r, uint32_t width, uint32_t height)
{
    int ret;
    if (!r || !r->engine)
        return -EINVAL;
    pthread_mutex_lock(&r->ws->lock);
    ret = r->held ? -EIO : poulsback_engine_mask_ready(r->engine, width, height);
    pthread_mutex_unlock(&r->ws->lock);
    return ret;
}

int poulsback_ws_render_submit_engine(struct poulsback_ws_render *r,
                                      struct poulsback_ws_image *target,
                                      const struct poulsback_ws_target *place,
                                      struct poulsback_ws_depth *depth, bool split,
                                      struct pipe_fence_handle **completion, uint64_t *job_id,
                                      enum poulsback_publication *publication, bool *rejected)
{
    struct poulsback_engine_buffer t, d;
    struct render_job *job = NULL;
    bool captured = false;
    unsigned outcome;
    int ret;
    uint64_t span;
    if (!completion || !job_id || !publication || !rejected)
        return -EINVAL;
    *completion = NULL;
    *job_id = 0;
    *publication = POULSBACK_PUBLICATION_NOT;
    *rejected = false;
    if (!r || !r->engine)
        return -EINVAL;
    pthread_mutex_lock(&r->ws->lock);
    if (r->held) {
        ret = r->error ? r->error : -EIO;
        goto done;
    }
    if (!target || target->parent || target->ws != r->ws || (depth && depth->ws != r->ws) ||
        !place || (place->mixed_pitch && !depth) || place->offset >= target->storage.bytes ||
        (place->offset & 3u)) {
        ret = -EINVAL;
        goto unpublished;
    }
    if (!image_ref_available(target) ||
        (depth && (depth->held || depth->refs == UINT_MAX || depth->gpu_refs == UINT_MAX))) {
        ret = -EBUSY;
        goto unpublished;
    }
    span = place->span;
    if (!span && target->layout.width) {
        const uint64_t extent = (uint64_t)target->layout.stride * target->layout.height;
        if (place->offset < extent)
            span = extent - place->offset;
    }
    if (!span || span > target->storage.bytes - place->offset) {
        ret = -EINVAL;
        goto unpublished;
    }
    job = job_allocate(r);
    if (!job) {
        ret = -ENOMEM;
        goto unpublished;
    }
    capture_job(r, job, target, NULL, depth,
                r->open_sequence ? r->open_sequence : ++r->ws->sequence);
    captured = true;
    t = (struct poulsback_engine_buffer){target->storage.handle,
                                         place->stride ? place->stride : target->layout.stride,
                                         target->gpu_va + place->offset,
                                         span,
                                         place->twiddled,
                                         place->format,
                                         .region_width = place->region_width,
                                         .region_height = place->region_height,
                                         .region_x = place->region_x,
                                         .region_y = place->region_y,
                                         .mask_cut = place->mask_cut};
    t.level_width = place->level_width;
    t.level_height = place->level_height;
    if (depth)
        d = (struct poulsback_engine_buffer){depth->handle,
                                             depth_stride(depth, place),
                                             depth->gpu_va,
                                             depth->size,
                                             .no_depth_load = place->no_depth_load,
                                             .no_depth_store = place->no_depth_store,
                                             .tiled = depth->tiled,
                                             .stencil_at = depth->stencil_at,
                                             .zfree = place->zfree};
    ret = split
              ? poulsback_engine_submit_split(r->engine, &t, depth ? &d : NULL, &job->fence,
                                              publication)
              : poulsback_engine_submit(r->engine, &t, depth ? &d : NULL, &job->fence, publication);
    *rejected = poulsback_engine_rejected(r->engine);
    if (*publication == POULSBACK_PUBLICATION_NOT)
        goto unpublished;
    number_images(r, job->sequence);
    /* counted for the job that publishes, since a refused one is submitted again */
    outcome = poulsback_engine_outcome(r->engine);
    if (outcome & POULSBACK_ENGINE_REGION)
        poulsback_metrics_region(outcome & POULSBACK_ENGINE_REGION_WHOLE);
    if (outcome & POULSBACK_ENGINE_ZFREE)
        poulsback_metrics_zfree(outcome & POULSBACK_ENGINE_ZFREE_KEPT);
    if (place->mixed && !split)
        poulsback_metrics_mixed_frame();
    /* A Z-free job does not touch the attachment, so a CPU map of it does not wait for the job. */
    if (depth && poulsback_engine_depth_spared(r->engine)) {
        --depth->gpu_refs;
        --depth->refs;
        job->depth = NULL;
    }
    r->open_sequence = 0;
    ret = record_job(r, job, *publication, ret, completion, job_id);
    job = NULL;
    goto done;
unpublished:
    /* a capacity refusal keeps the frame and its sequence for a resubmission */
    if (!poulsback_engine_resubmittable(r->engine)) {
        poulsback_engine_discard(r->engine);
        r->open_sequence = 0;
    }
    if (captured) {
        cancel_job(r, job);
        job = NULL;
    }
done:
    if (!r->held)
        render_pin(r, depth);
    pthread_mutex_unlock(&r->ws->lock);
    free(job);
    return ret;
}
static struct poulsback_engine_image engine_image(const struct poulsback_ws_image *image)
{
    return (struct poulsback_engine_image){image->storage.handle,
                                           image->layout.stride,
                                           image->layout.width,
                                           image->layout.height,
                                           image->layout.format == POULSBACK_IMAGE_FORMAT_ARGB8888
                                               ? POULSBACK_2D_ARGB8888
                                               : POULSBACK_2D_XRGB8888,
                                           0};
}
static int render_copy(struct poulsback_ws_render *r, struct poulsback_ws_image *dst,
                       struct poulsback_ws_image *src, const struct poulsback_engine_image *d,
                       const struct poulsback_engine_image *s,
                       const struct poulsback_engine_copy *copy,
                       struct pipe_fence_handle **completion,
                       enum poulsback_publication *publication)
{
    struct render_job *job = NULL;
    int ret;
    if (!completion || !publication)
        return -EINVAL;
    *completion = NULL;
    *publication = POULSBACK_PUBLICATION_NOT;
    if (!r || !r->engine || !dst || !src || !copy || dst->ws != r->ws || src->ws != r->ws)
        return -EINVAL;
    pthread_mutex_lock(&r->ws->lock);
    if (r->held) {
        ret = r->error ? r->error : -EIO;
        goto done;
    }
    if (!image_ref_available(dst) || !image_ref_available(src)) {
        ret = -EBUSY;
        goto done;
    }
    job = job_allocate(r);
    if (!job) {
        ret = -ENOMEM;
        goto done;
    }
    capture_job(r, job, dst, src, NULL, 0);
    ret = poulsback_engine_copy(r->engine, d, s, copy, &job->fence, publication);
    if (*publication == POULSBACK_PUBLICATION_NOT)
        cancel_job(r, job); /* keeps an open 3D frame */
    else
        ret = record_job(r, job, *publication, ret, completion, NULL);
    job = NULL;
    if (!ret)
        POULSBACK_TRACE("copy: %ux%u at %d,%d from %d,%d, va %llx from %llx\n", copy->width,
                        copy->height, copy->x, copy->y, copy->src_x, copy->src_y,
                        (unsigned long long)dst->gpu_va, (unsigned long long)src->gpu_va);
done:
    pthread_mutex_unlock(&r->ws->lock);
    free(job);
    return ret;
}
static bool copy_result_prepare(struct pipe_fence_handle **completion,
                                enum poulsback_publication *publication)
{
    if (!completion || !publication)
        return false;
    *completion = NULL;
    *publication = POULSBACK_PUBLICATION_NOT;
    return true;
}
int poulsback_ws_render_copy(struct poulsback_ws_render *r, struct poulsback_ws_image *dst,
                             struct poulsback_ws_image *src,
                             const struct poulsback_engine_copy *copy,
                             struct pipe_fence_handle **completion,
                             enum poulsback_publication *publication)
{
    if (!copy_result_prepare(completion, publication))
        return -EINVAL;
    if (!dst || !src)
        return -EINVAL;
    if (!dst->layout.width || !src->layout.width)
        return -EOPNOTSUPP;
    const struct poulsback_engine_image d = engine_image(dst), s = engine_image(src);
    return render_copy(r, dst, src, &d, &s, copy, completion, publication);
}
static bool copy_view_valid(const struct poulsback_ws_image *image,
                            const struct poulsback_ws_copy_view *view)
{
    uint64_t extent;
    if (!image || !view || !view->width || view->width > POULSBACK_2D_MAX_WIDTH_32BPP ||
        !view->height || view->height > POULSBACK_2D_MAX_DIM || (view->offset & 7u) ||
        !view->stride || (view->stride & (POULSBACK_2D_STRIDE_ALIGN - 1u)) ||
        view->stride > POULSBACK_2D_MAX_STRIDE || (uint64_t)view->width * 4u > view->stride ||
        view->offset > image->storage.bytes || !view->span ||
        view->span > image->storage.bytes - view->offset)
        return false;
    extent = (uint64_t)(view->height - 1u) * view->stride + (uint64_t)view->width * 4u;
    return extent <= view->span;
}
int poulsback_ws_render_copy_views(struct poulsback_ws_render *r, struct poulsback_ws_image *dst,
                                   const struct poulsback_ws_copy_view *dst_view,
                                   struct poulsback_ws_image *src,
                                   const struct poulsback_ws_copy_view *src_view,
                                   struct pipe_fence_handle **completion,
                                   enum poulsback_publication *publication)
{
    if (!copy_result_prepare(completion, publication))
        return -EINVAL;
    if (!dst || !src || dst->parent || src->parent || dst == src ||
        dst->storage.handle == src->storage.handle || !copy_view_valid(dst, dst_view) ||
        !copy_view_valid(src, src_view) || dst_view->width != src_view->width ||
        dst_view->height != src_view->height)
        return -EINVAL;
    const struct poulsback_engine_image d = {dst->storage.handle,   dst_view->stride,
                                             dst_view->width,       dst_view->height,
                                             POULSBACK_2D_ARGB8888, dst_view->offset};
    const struct poulsback_engine_image s = {src->storage.handle,   src_view->stride,
                                             src_view->width,       src_view->height,
                                             POULSBACK_2D_ARGB8888, src_view->offset};
    const struct poulsback_engine_copy copy = {.width = dst_view->width,
                                               .height = dst_view->height};
    return render_copy(r, dst, src, &d, &s, &copy, completion, publication);
}
int poulsback_ws_render_error(struct poulsback_ws_render *r)
{
    int ret;
    if (!r)
        return -EINVAL;
    pthread_mutex_lock(&r->ws->lock);
    ret = r->error;
    pthread_mutex_unlock(&r->ws->lock);
    return ret;
}
int poulsback_ws_render_check_owner(struct poulsback_ws_render *r, struct poulsback_ws *ws)
{
    struct poulsback_ws_render *candidate;
    int ret = -EXDEV;
    if (!r || !ws)
        return -EINVAL;
    pthread_mutex_lock(&ws->lock);
    for (candidate = ws->renders; candidate; candidate = candidate->next)
        if (candidate == r) {
            ret = candidate->ws != ws ? -ESTALE
                  : candidate->error  ? candidate->error
                  : candidate->held   ? -EIO
                                      : 0;
            break;
        }
    pthread_mutex_unlock(&ws->lock);
    return ret;
}
int poulsback_ws_render_idle(struct poulsback_ws_render *r)
{
    return r && r->engine ? poulsback_engine_frames_idle(r->engine) : 0;
}
int poulsback_ws_render_destroy(struct poulsback_ws_render *r)
{
    struct poulsback_ws_render **link;
    struct poulsback_ws *ws;
    int ret, status;
    if (!r)
        return -EINVAL;
    ws = r->ws;
    /* waits without the lock; what failed is kept below */
    if (r->engine)
        (void)poulsback_engine_idle(r->engine);
    pthread_mutex_lock(&ws->lock);
    /* A failed job keeps the engine and its buffers. */
    ret = reap_locked(r, false);
    if (ret && ret != -EBUSY)
        goto done;
    ret = poulsback_engine_destroy(r->engine, &status);
    if (ret || status != 1) {
        if (!ret)
            ret = status < 0 ? render_hold(r, status) : -EBUSY;
        else
            ret = render_hold(r, ret);
        goto done;
    }
    r->engine = NULL;
    render_pin(r, NULL);
    ret = reap_locked(r, false);
    if (!ret) {
        for (link = &ws->renders; *link != r; link = &(*link)->next) {
        }
        *link = r->next;
        while (r->prepared_jobs) {
            struct render_job *job = r->prepared_jobs;
            r->prepared_jobs = job->next;
            free(job);
        }
        free(r);
    }
done:
    pthread_mutex_unlock(&ws->lock);
    return ret;
}
