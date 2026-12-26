// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Present's page flips over every CRTC that shows the screen (poulsback_present.c check_flip, flip,
 * unflip, flip_event and poulsback_present_settle) on X server stand-ins (xorg-mocks) and a
 * two-pipe KMS page-flip model: a pipe takes one flip at a time (EBUSY while one is pending), maps a
 * typed framebuffer id of its own pipe only, and sends its flip's event when the test latches it
 * (each pipe its own vblank sequence and time).
 * - Clone: one flip flips both pipes, each to the pixmap's id for its pipe; Present hears of it
 *   once, after both events, with the reference CRTC's ust and msc in either event order.
 * - A refusal on pipe B after pipe A took the flip fails it (Present copies); A flips back to its
 *   home framebuffer at its event without Present hearing of it, and the pixmap is referenced until
 *   A shows home again; an unflip meanwhile takes over that group.
 * - settle waits for both pipes' events; unflip flips both back and Present hears once; a refused
 *   unflip flip falls back to a mode set on that CRTC.
 * - check_flip refuses when any enabled CRTC is rotated by a shadow or extended (off position 0, in
 *   another size than the screen, or showing its own shadow), each counted under its reason in the
 *   exit line; a DPMS-off CRTC is flipped too.
 * - References: the driver holds one on the pixmap of Present's flip in flight and of the last one
 *   done, takes none for a refused flip and drops each once, at the event that replaces the pixmap.
 *   When the server ends with that event unread, Present's drop at CloseScreen is not the last one:
 *   EXA's privates are gone by then, and the server aborts in the last drop.
 * - Re-entry: a notification the server answers with an unflip (whose mode set settles, reading
 *   the fd inside the handler) or a flip, while the outer read still has an event to dispatch.
 * - One CRTC: as before (one flip, one event, one notification).
 * The other server, libdrm and DDX functions are never reached. CPU only. */
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int mock_poll(struct pollfd *fds, nfds_t n, int timeout);
#define poll mock_poll
/* The monotonic clock in ms: a poll that times out moves it by its timeout, an event by 1 ms. */
static long long mock_ms;
static int mock_clock_gettime(clockid_t id, struct timespec *ts);
#define clock_gettime mock_clock_gettime
#include "poulsback_present.c"

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#define UNREACHED() (fprintf(stderr, "FAIL: %s called\n", __func__), exit(1))

#define CRTC0_ID 30u
#define CRTC1_ID 31u
/* Framebuffer ids name their pipe: id % 10 is pipe + 1. The front's (home) ids per pipe. */
#define HOME_A 11u
#define HOME_B 12u
#define FB_PIPE(id) ((int)((id) % 10u) - 1)

/* A pipe of the KMS model: what it shows, the flip it holds (its target and event data), whether
 * its event is latched, its vblank sequence and the errno it refuses flips with (0: none). */
struct mock_pipe {
    uint32_t crtc_id, shown, flip_to;
    void *flip_data;
    Bool flip_pending, latched;
    uint32_t seq;
    int refuse, flips;
};
static struct mock_pipe pipes[2];

static struct poulsback model_pb;
static ScreenRec model_screen;
static ScrnInfoRec model_scrn;
static struct poulsback_crtc private_crtc[2];
static xf86CrtcRec model_crtc[2];
static RRCrtcRec rr_crtc[2];
static xf86CrtcPtr crtcs[2] = {&model_crtc[0], &model_crtc[1]};
static xf86CrtcConfigRec config = {.num_crtc = 2, .crtc = crtcs};
static xf86CrtcFuncsRec crtc_funcs;

/* A client pixmap: its framebuffer ids per pipe, made at its first check there. */
struct mock_pixmap {
    PixmapRec pixmap;
    uint32_t fb[POULSBACK_PIPES];
    int base, destroys, released, freed;
};
static struct mock_pixmap client, second;
/* X has freed EXA's privates (dixFreeScreenSpecificPrivates). */
static Bool privates_gone;
static int refuse_scanout_pipe = -1, flushes, set_modes, polls;
/* poll latches every pending flip (a pipe in stuck never sends its event), or one per call. */
static Bool poll_latches_one;
static int stuck = -1;

/* Present's notifications: how many, the last one. */
static int notifies;
static uint64_t notified_id, notified_ust, notified_msc;
/* What the server does inside present_event_notify, as Present's flip_notify (an unflip) or
 * flip_try_ready (the next flip) do; reset after one call. */
static void (*on_notify)(uint64_t event_id);

/* Present's own references and events, for the tests that flip through it (present_*): the pixmap
 * on the screen, the one of the flip in flight, and whether that flip is aborted. */
static struct {
    struct mock_pixmap *shown, *pending;
    uint64_t next_id, flip_id, unflip_id;
    Bool abort;
} server;

/* Vblank events the driver queued: their pipe and signal, latched when due. */
struct mock_vblank {
    int pipe;
    unsigned long signal;
    Bool queued, latched;
};
static struct mock_vblank vblanks[4];

static struct mock_pipe *pipe_of(uint32_t crtc_id)
{
    CHECK(crtc_id == CRTC0_ID || crtc_id == CRTC1_ID);
    return &pipes[crtc_id == CRTC1_ID];
}

static int pipe_index(xf86CrtcPtr crtc)
{
    return (int)((struct poulsback_crtc *)crtc->driver_private)->index;
}

/* Both CRTCs (or only the first) enabled in a 1024x768 mode at 0,0, showing the front. */
static void reset_model(int ncrtc)
{
    memset(&model_pb, 0, sizeof(model_pb));
    memset(pipes, 0, sizeof(pipes));
    memset(private_crtc, 0, sizeof(private_crtc));
    memset(model_crtc, 0, sizeof(model_crtc));
    memset(&client, 0, sizeof(client));
    memset(&second, 0, sizeof(second));
    memset(&server, 0, sizeof(server));
    privates_gone = FALSE;
    xorg_list_init(&model_pb.vblanks);
    model_pb.accel = TRUE;
    model_pb.width = 1024;
    model_pb.height = 768;
    model_scrn.driverPrivate = &model_pb;
    model_scrn.pScreen = &model_screen;
    model_scrn.vtSema = TRUE;
    config.num_crtc = ncrtc;
    for (int i = 0; i < 2; i++) {
        const uint32_t home = i ? HOME_B : HOME_A;
        private_crtc[i].id = i ? CRTC1_ID : CRTC0_ID;
        private_crtc[i].index = (uint32_t)i;
        private_crtc[i].front = private_crtc[i].shown = home;
        model_crtc[i].scrn = &model_scrn;
        model_crtc[i].driver_private = &private_crtc[i];
        model_crtc[i].funcs = &crtc_funcs;
        model_crtc[i].enabled = i < ncrtc;
        model_crtc[i].mode.HDisplay = 1024;
        model_crtc[i].mode.VDisplay = 768;
        model_crtc[i].randr_crtc = &rr_crtc[i];
        rr_crtc[i].devPrivate = &model_crtc[i];
        pipes[i].crtc_id = private_crtc[i].id;
        pipes[i].shown = home;
        pipes[i].seq = i ? 500 : 100;
    }
    client.pixmap.drawable.width = 1024;
    client.pixmap.drawable.height = 768;
    client.pixmap.drawable.pScreen = &model_screen;
    client.pixmap.refcnt = 1;
    client.base = 100;
    second = client;
    second.base = 200;
    memset(vblanks, 0, sizeof(vblanks));
    refuse_scanout_pipe = stuck = -1;
    flushes = set_modes = polls = notifies = 0;
    poll_latches_one = FALSE;
    on_notify = NULL;
}

/* The pipe's vblank latched its flip: its event, read as X reads the DRM fd. */
static void event_on(int pipe)
{
    CHECK(pipes[pipe].flip_pending);
    pipes[pipe].latched = TRUE;
    drm_readable(model_pb.fd, 0, &model_pb);
}

/* Polls a signal cuts short (EINTR after 5 ms), before any event. */
static int poll_interrupts;
static int mock_clock_gettime(clockid_t id, struct timespec *ts)
{
    CHECK(id == CLOCK_MONOTONIC);
    ts->tv_sec = (time_t)(mock_ms / 1000);
    ts->tv_nsec = (long)(mock_ms % 1000) * 1000000;
    return 0;
}
static int mock_poll(struct pollfd *fds, nfds_t n, int timeout)
{
    Bool any = FALSE;
    CHECK(n == 1 && fds->fd == model_pb.fd && timeout > 0 && timeout <= 100);
    polls++;
    if (poll_interrupts) {
        poll_interrupts--;
        mock_ms += 5;
        errno = EINTR;
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        if (pipes[i].flip_pending && i != stuck && !(poll_latches_one && any))
            pipes[i].latched = TRUE;
        any = any || pipes[i].latched;
    }
    mock_ms += any ? 1 : timeout;
    return any;
}

/* One read of the fd takes every latched event (vblanks first, then flips by pipe) and then
 * dispatches them: an event latched while a handler runs is a later read's, as with the kernel's
 * event queue and drmHandleEvent's buffer. */
int drmHandleEvent(int fd, drmEventContextPtr context)
{
    int taken[6], n = 0;
    CHECK(fd == model_pb.fd && context->page_flip_handler == flip_event &&
          context->vblank_handler == vblank_event);
    for (int i = 0; i < 4; i++)
        if (vblanks[i].latched) {
            vblanks[i].latched = vblanks[i].queued = FALSE;
            taken[n++] = i;
        }
    for (int i = 0; i < 2; i++)
        if (pipes[i].latched) {
            pipes[i].latched = FALSE;
            taken[n++] = 4 + i;
        }
    for (int k = 0; k < n; k++) {
        if (taken[k] < 4) {
            const struct mock_vblank *v = &vblanks[taken[k]];
            context->vblank_handler(fd, pipes[v->pipe].seq, 9, pipes[v->pipe].seq,
                                    (void *)v->signal);
            continue;
        }
        const int i = taken[k] - 4;
        struct mock_pipe *p = &pipes[i];
        p->flip_pending = FALSE;
        p->shown = p->flip_to;
        p->seq++;
        context->page_flip_handler(fd, p->seq, 7, (unsigned)(i * 100000) + p->seq, p->flip_data);
    }
    return 0;
}

int drmModePageFlip(int fd, uint32_t crtc_id, uint32_t fb_id, uint32_t flags, void *user_data)
{
    struct mock_pipe *p = pipe_of(crtc_id);
    CHECK(fd == model_pb.fd && flags == DRM_MODE_PAGE_FLIP_EVENT);
    if (p->refuse) {
        errno = p->refuse;
        return -1;
    }
    if (p->flip_pending) {
        errno = EBUSY;
        return -1;
    }
    /* A typed framebuffer id maps into one pipe only. */
    if (FB_PIPE(fb_id) != (int)(p - pipes)) {
        errno = EXDEV;
        return -1;
    }
    p->flip_pending = TRUE;
    p->flip_to = fb_id;
    p->flip_data = user_data;
    p->flips++;
    return 0;
}

int drmWaitVBlank(int fd, drmVBlankPtr vbl)
{
    const int i = (vbl->request.type & DRM_VBLANK_SECONDARY) ? 1 : 0;
    CHECK(fd == model_pb.fd);
    if (vbl->request.type & DRM_VBLANK_EVENT) {
        int k = 0;
        while (k < 4 && vblanks[k].queued)
            k++;
        CHECK(k < 4);
        vblanks[k] = (struct mock_vblank){.pipe = i, .signal = vbl->request.signal, .queued = TRUE};
        return 0;
    }
    vbl->reply.sequence = pipes[i].seq;
    vbl->reply.tval_sec = 9;
    vbl->reply.tval_usec = pipes[i].seq;
    return 0;
}

uint32_t poulsback_pixmap_scanout(void *crtc, PixmapPtr pixmap)
{
    struct mock_pixmap *m = (struct mock_pixmap *)pixmap;
    const int pipe = pipe_index(crtc);
    CHECK(m == &client || m == &second);
    if (pipe == refuse_scanout_pipe)
        return 0;
    if (!m->fb[pipe])
        m->fb[pipe] = (uint32_t)m->base + (uint32_t)pipe + 1;
    return m->fb[pipe];
}

uint32_t poulsback_display_home_fb(void *crtc)
{
    return pipe_index(crtc) ? HOME_B : HOME_A;
}

void poulsback_exa_flush(struct poulsback *pb)
{
    CHECK(pb == &model_pb);
    flushes++;
}

/* A mode set puts the front on the CRTC after the flips in flight end (crtc_set_mode_major); the
 * kernel refuses it while refuse_mode_set. */
static Bool refuse_mode_set;
static Bool mock_set_mode_major(xf86CrtcPtr crtc, DisplayModePtr mode, Rotation rotation, int x,
                                int y)
{
    const int pipe = pipe_index(crtc);
    CHECK(mode == &crtc->mode);
    set_modes++;
    if (!poulsback_present_settle(&model_pb) || refuse_mode_set)
        return FALSE;
    pipes[pipe].shown = ((struct poulsback_crtc *)crtc->driver_private)->shown =
        poulsback_display_home_fb(crtc);
    return TRUE;
}
static xf86CrtcFuncsRec crtc_funcs = {.set_mode_major = mock_set_mode_major};

/* The server or its client drops the reference, not the driver. */
static Bool server_drops;
/* The driver's is the only reference left: the orphan of a client that is gone. */
static Bool driver_drops_last;

void exa_pixmap_destroyed(PixmapPtr pixmap)
{
    ((struct mock_pixmap *)pixmap)->released++;
}

static Bool mock_destroy_pixmap(PixmapPtr pixmap)
{
    struct mock_pixmap *m = (struct mock_pixmap *)pixmap;
    CHECK((m == &client || m == &second) && pixmap->refcnt > 0);
    /* The driver's references go before Present's, which frees the pixmap. */
    CHECK(pixmap->refcnt > 1 || server_drops || driver_drops_last);
    /* The last drop looks up EXA's private of the pixmap. */
    CHECK(pixmap->refcnt > 1 || !privates_gone);
    m->freed += !--pixmap->refcnt;
    CHECK(m->released == m->freed);
    m->destroys++;
    return TRUE;
}
static ScreenRec model_screen = {.DestroyPixmap = mock_destroy_pixmap};
static ScrnInfoRec model_scrn = {.driverPrivate = &model_pb, .pScreen = &model_screen};

static void server_drop(struct mock_pixmap *m)
{
    server_drops = TRUE;
    dixDestroyPixmap(&m->pixmap, 0);
    server_drops = FALSE;
}

static void present_unflip(void)
{
    CHECK(!server.pending && !server.unflip_id);
    server.unflip_id = ++server.next_id;
    unflip(&model_screen, server.unflip_id);
}

/* The pixmap on the screen is idle: Present's reference goes. */
static void present_idle(void)
{
    if (server.shown)
        server_drop(server.shown);
    server.shown = NULL;
}

static void present_done(uint64_t event_id)
{
    if (event_id == server.unflip_id) {
        server.unflip_id = 0;
        present_idle();
        return;
    }
    CHECK(server.pending && event_id == server.flip_id);
    present_idle();
    server.shown = server.pending;
    server.pending = NULL;
    if (server.abort) {
        server.abort = FALSE;
        present_unflip();
    }
}

void present_event_notify(uint64_t event_id, uint64_t ust, uint64_t msc)
{
    void (*answer)(uint64_t) = on_notify;
    notifies++;
    notified_id = event_id;
    notified_ust = ust;
    notified_msc = msc;
    on_notify = NULL;
    if (server.next_id)
        present_done(event_id);
    if (answer)
        answer(event_id);
}

xf86CrtcConfigPtr XF86_CRTC_CONFIG_PTR(ScrnInfoPtr s)
{
    CHECK(s == &model_scrn);
    return &config;
}
ScrnInfoPtr xf86ScreenToScrn(ScreenPtr screen)
{
    CHECK(screen == &model_screen);
    return &model_scrn;
}
void xf86DrvMsg(int index, MessageType type, const char *format, ...)
{
    (void)index;
    (void)type;
    (void)format;
}
/* The last log line (the exit line's counters). */
static char logged[1024];
void xf86Msg(MessageType type, const char *format, ...)
{
    va_list args;
    (void)type;
    va_start(args, format);
    vsnprintf(logged, sizeof(logged), format, args);
    va_end(args);
}
Bool present_screen_init(ScreenPtr screen, present_screen_info_rec *info)
{
    UNREACHED();
}
Bool SetNotifyFd(int fd, NotifyFdProcPtr notify, int mask, void *data)
{
    UNREACHED();
}
void RemoveNotifyFd(int fd)
{
    CHECK(fd == model_pb.fd);
}
_Noreturn void FatalError(const char *format, ...)
{
    UNREACHED();
}

/* What a pipe shows, by the model and by X's record. */
static Bool shows(int pipe, uint32_t fb)
{
    return pipes[pipe].shown == fb && private_crtc[pipe].shown == fb;
}

/* One flip on both pipes, each to the pixmap's id for its pipe; one notification after the last
 * event, timed by the reference CRTC's event in either order. */
static void test_clone_flip(void)
{
    for (int order = 0; order < 2; order++) {
        reset_model(2);
        CHECK(check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE));
        CHECK(client.fb[0] == 101 && client.fb[1] == 102);
        CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
        CHECK(pipes[0].flip_to == 101 && pipes[1].flip_to == 102 && flushes == 1);
        CHECK(model_pb.flip.pending == 3u && model_pb.flips == 1);
        /* Both events carry the group's serial and their pipe. */
        CHECK((uintptr_t)pipes[0].flip_data == (uintptr_t)(model_pb.flip.serial << 1));
        CHECK((uintptr_t)pipes[1].flip_data == (uintptr_t)((model_pb.flip.serial << 1) | 1u));
        /* No second group while one is pending. */
        CHECK(!flip(&rr_crtc[0], 8, 0, &client.pixmap, TRUE) && model_pb.flips_refused == 1);
        event_on(order ? 0 : 1);
        CHECK(!notifies && model_pb.flip.pending == (order ? 2u : 1u));
        CHECK(shows(order ? 0 : 1, order ? 101 : 102));
        event_on(order ? 1 : 0);
        CHECK(notifies == 1 && notified_id == 7 && !model_pb.flip.pending);
        /* The reference CRTC's (pipe A's) time and msc, not the last event's. */
        CHECK(notified_msc == 101 && notified_ust == 7000000u + 101);
        CHECK(shows(0, 101) && shows(1, 102) && client.pixmap.refcnt == 2);
    }
    /* Present's reference CRTC may be pipe B's. */
    reset_model(2);
    CHECK(flip(&rr_crtc[1], 9, 0, &client.pixmap, TRUE));
    event_on(0);
    event_on(1);
    CHECK(notifies == 1 && notified_id == 9 && notified_msc == 501);
}

/* Pipe B refuses after pipe A took the flip: Present copies, A goes home at its event and the
 * pixmap stays referenced until it does; an unflip meanwhile takes over the group. */
static void test_partial_refusal(void)
{
    for (int with_unflip = 0; with_unflip < 2; with_unflip++) {
        reset_model(2);
        pipes[1].refuse = EINVAL;
        CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
        CHECK(pipes[0].flip_pending && pipes[0].flip_to == 101 && !pipes[1].flip_pending);
        CHECK(model_pb.flip.orphan == &client.pixmap && client.pixmap.refcnt == 2);
        CHECK(model_pb.flip.back == 1u && !model_pb.flip.notify && !model_pb.flips);
        pipes[1].refuse = 0;
        if (with_unflip) {
            /* Present unflips the window it copies: B shows home already, A is in the group. */
            unflip(&model_screen, 8);
            CHECK(!notifies && pipes[1].flips == 0 && model_pb.flip.notify);
        }
        event_on(0);
        /* A showed the client's buffer for a frame and flips home now. */
        CHECK(pipes[0].flip_pending && pipes[0].flip_to == HOME_A && !notifies);
        CHECK(private_crtc[0].shown == 101 && client.pixmap.refcnt == 2);
        event_on(0);
        CHECK(shows(0, HOME_A) && shows(1, HOME_B) && !model_pb.flip.pending);
        CHECK(!model_pb.flip.orphan && client.pixmap.refcnt == 1 && client.destroys == 1);
        CHECK(notifies == with_unflip);
        CHECK(!with_unflip || (notified_id == 8 && notified_msc == 102));
        /* The next flip is a fresh group again. */
        CHECK(flip(&rr_crtc[0], 9, 0, &client.pixmap, TRUE));
        event_on(0);
        event_on(1);
        CHECK(notifies == with_unflip + 1 && notified_id == 9);
    }
    /* The client frees its pixmap while A still shows it: the driver's drop releases the buffer. */
    reset_model(2);
    pipes[1].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    server_drop(&client);
    event_on(0);
    CHECK(shows(0, 101) && model_pb.flip.orphan == &client.pixmap && !client.released);
    driver_drops_last = TRUE;
    event_on(0);
    driver_drops_last = FALSE;
    CHECK(!model_pb.flip.orphan && client.released == 1 && client.freed == 1);
    /* A refusal before any pipe flipped (pipe B's id): no orphan, nothing in flight. */
    reset_model(2);
    refuse_scanout_pipe = 1;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    CHECK(!pipes[0].flip_pending && !model_pb.flip.pending && !model_pb.flip.orphan);
    /* A flip back refused, and the mode set after it: the orphan stays held while A shows it, and
     * the next flip sends A home first (Present copies meanwhile). */
    reset_model(2);
    pipes[1].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    pipes[1].refuse = 0;
    pipes[0].refuse = EINVAL;
    pipes[0].latched = TRUE;
    refuse_mode_set = TRUE;
    drm_readable(model_pb.fd, 0, &model_pb);
    refuse_mode_set = FALSE;
    CHECK(shows(0, 101) && !model_pb.flip.pending && client.pixmap.refcnt == 2 && set_modes == 1);
    pipes[0].refuse = 0;
    CHECK(!flip(&rr_crtc[0], 8, 0, &client.pixmap, TRUE));
    CHECK(pipes[0].flip_pending && pipes[0].flip_to == HOME_A);
    event_on(0);
    CHECK(shows(0, HOME_A) && client.pixmap.refcnt == 1 && !model_pb.flip.orphan && !notifies);
    CHECK(flip(&rr_crtc[0], 9, 0, &client.pixmap, TRUE));
}

/* A refused flip home after a partial refusal: at pipe A's event a mode set puts the front there
 * (alone, or inside an unflip's group before the unflip completes) and the orphan goes. With the
 * orphan an earlier refused flip back and mode set left on A, an unflip whose flip home is refused
 * puts the front there by a mode set and lets the orphan go when it completes. */
static void test_refused_flip_home(void)
{
    reset_model(2);
    pipes[1].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    pipes[1].refuse = 0;
    unflip(&model_screen, 8);
    CHECK(!notifies && model_pb.flip.notify);
    pipes[0].refuse = EINVAL;
    event_on(0);
    CHECK(set_modes == 1 && shows(0, HOME_A) && shows(1, HOME_B) && !model_pb.flip.pending);
    CHECK(notifies == 1 && notified_id == 8 && !model_pb.flip.orphan);
    CHECK(client.pixmap.refcnt == 1 && client.destroys == 1);
    pipes[0].refuse = 0;
    /* Without an unflip: Present copies; A goes home at its event all the same. */
    reset_model(2);
    pipes[1].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    pipes[1].refuse = 0;
    pipes[0].refuse = EINVAL;
    event_on(0);
    CHECK(set_modes == 1 && shows(0, HOME_A) && !model_pb.flip.orphan && !notifies);
    CHECK(client.pixmap.refcnt == 1);
    pipes[0].refuse = 0;
    /* The same event after LeaveVT (not master: the flip home refused), after the GPU loss: no
     * mode set, which would fail and stop X; EnterVT's mode sets put the front back. */
    reset_model(2);
    pipes[1].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    pipes[1].refuse = 0;
    model_scrn.vtSema = FALSE;
    model_pb.accel = FALSE;
    pipes[0].refuse = EACCES;
    event_on(0);
    CHECK(!set_modes && shows(0, 101) && model_pb.flip.orphan && !model_pb.flip.pending);
    pipes[0].refuse = 0;
    model_pb.accel = TRUE;
    model_scrn.vtSema = TRUE;
    /* The orphan an earlier refused flip back and mode set left on pipe A. */
    reset_model(2);
    pipes[1].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    pipes[1].refuse = 0;
    pipes[0].refuse = EINVAL;
    refuse_mode_set = TRUE;
    event_on(0);
    refuse_mode_set = FALSE;
    CHECK(shows(0, 101) && !model_pb.flip.pending && model_pb.flip.orphan && set_modes == 1);
    unflip(&model_screen, 9);
    CHECK(set_modes == 2 && shows(0, HOME_A) && notifies == 1 && notified_id == 9);
    CHECK(!model_pb.flip.orphan && client.pixmap.refcnt == 1 && client.destroys == 1);
    pipes[0].refuse = 0;
}

/* settle reads events until no pipe of the group is pending: both pipes, one event a poll. */
static void test_settle(void)
{
    reset_model(2);
    CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    poll_latches_one = TRUE;
    CHECK(poulsback_present_settle(&model_pb));
    CHECK(polls == 2 && notifies == 1 && shows(0, 101) && shows(1, 102));
    /* Pipe B's event never comes: settle gives up after its 100 ms, Present not told. */
    reset_model(2);
    CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    stuck = 1;
    long long start = mock_ms;
    CHECK(!poulsback_present_settle(&model_pb));
    CHECK(polls == 2 && mock_ms - start == 100 && !notifies && model_pb.flip.pending == 2u);
    /* Signals cut ten polls short: the wait still lasts its 100 ms, and pipe A's event is read. */
    reset_model(2);
    CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    stuck = 1;
    poll_interrupts = 10;
    start = mock_ms;
    CHECK(!poulsback_present_settle(&model_pb));
    CHECK(mock_ms - start == 100 && polls == 12 && !poll_interrupts && shows(0, 101) &&
          model_pb.flip.pending == 2u);
    /* An orphan's flip home counts too. */
    reset_model(2);
    pipes[1].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    pipes[1].refuse = 0;
    CHECK(poulsback_present_settle(&model_pb));
    CHECK(polls == 2 && shows(0, HOME_A) && client.pixmap.refcnt == 1 && !notifies);
}

/* Unflip on both pipes: two flips home, one notification after both; a refused one falls back to a
 * mode set on its CRTC. */
static void test_unflip(void)
{
    reset_model(2);
    CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    event_on(1);
    event_on(0);
    CHECK(notifies == 1);
    unflip(&model_screen, 8);
    CHECK(pipes[0].flip_to == HOME_A && pipes[1].flip_to == HOME_B && model_pb.unflips == 1);
    event_on(0);
    CHECK(notifies == 1);
    event_on(1);
    CHECK(notifies == 2 && notified_id == 8 && notified_msc == 102);
    CHECK(shows(0, HOME_A) && shows(1, HOME_B));
    /* Shown home already: completes now, timed by a query on the first enabled CRTC. */
    unflip(&model_screen, 9);
    CHECK(notifies == 3 && notified_id == 9 && notified_msc == 102 && !model_pb.flip.pending);
    /* Pipe B refuses its flip home: a mode set puts the front there after A's flip ended. */
    reset_model(2);
    CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    event_on(0);
    event_on(1);
    pipes[1].refuse = EINVAL;
    unflip(&model_screen, 8);
    CHECK(set_modes == 1 && polls == 1 && shows(0, HOME_A) && shows(1, HOME_B));
    CHECK(notifies == 2 && notified_id == 8 && !model_pb.flip.pending);
    pipes[1].refuse = 0;
}

/* A mode set (RandR's, EnterVT's) puts the front back on CRTC I, then the display code tells
 * Present. */
static void mode_set_home(int i)
{
    CHECK(crtc_funcs.set_mode_major(&model_crtc[i], &model_crtc[i].mode, RR_Rotate_0, 0, 0));
    poulsback_present_display_change(&model_pb);
}

/* A CRTC whose flip home and fallback mode set are both refused still shows the client's buffer:
 * the unflip does not complete (no idle pixmap, the orphan kept) until a later mode set shows the
 * front there; then it completes once. Direct (no flip pending), with the other pipe's flip home
 * pending, and in the deferred back-to-front branch of an orphan group the unflip took over. A
 * flip meanwhile is refused without disturbing the waiting unflip. */
static void test_unflip_retains_pixmap_until_home(void)
{
    /* Pipe A flips home, B refuses both. */
    reset_model(2);
    CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    event_on(0);
    event_on(1);
    CHECK(notifies == 1);
    pipes[1].refuse = EINVAL;
    refuse_mode_set = TRUE;
    unflip(&model_screen, 8); /* B's mode set settles A's flip home first */
    CHECK(set_modes == 1 && polls == 1 && shows(1, 102) && notifies == 1);
    CHECK(shows(0, HOME_A) && shows(1, 102) && notifies == 1 && model_pb.flip.notify);
    poulsback_present_display_change(&model_pb); /* B still not home */
    CHECK(notifies == 1);
    CHECK(!flip(&rr_crtc[0], 9, 0, &client.pixmap, TRUE) && model_pb.flip.notify);
    CHECK(!pipes[0].flip_pending && notifies == 1);
    refuse_mode_set = FALSE;
    pipes[1].refuse = 0;
    mode_set_home(1);
    CHECK(notifies == 2 && notified_id == 8 && !model_pb.flip.notify);
    poulsback_present_display_change(&model_pb);
    CHECK(notifies == 2);
    /* Both refuse with no flip pending: nothing completes now. */
    reset_model(2);
    CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    event_on(0);
    event_on(1);
    pipes[0].refuse = pipes[1].refuse = EINVAL;
    refuse_mode_set = TRUE;
    unflip(&model_screen, 8);
    CHECK(set_modes == 2 && notifies == 1 && model_pb.flip.notify && !model_pb.flip.pending);
    refuse_mode_set = FALSE;
    pipes[0].refuse = pipes[1].refuse = 0;
    mode_set_home(0);
    CHECK(notifies == 1);
    mode_set_home(1);
    CHECK(notifies == 2 && notified_id == 8 && shows(0, HOME_A) && shows(1, HOME_B));
    /* The deferred branch: an orphan group the unflip took over, A's flip home and mode set
     * refused at its event; the orphan stays referenced while A shows it. */
    reset_model(2);
    pipes[1].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    pipes[1].refuse = 0;
    unflip(&model_screen, 8);
    CHECK(!notifies && model_pb.flip.notify);
    pipes[0].refuse = EINVAL;
    refuse_mode_set = TRUE;
    event_on(0);
    CHECK(set_modes == 1 && shows(0, 101) && !notifies && model_pb.flip.orphan);
    CHECK(client.pixmap.refcnt == 2);
    refuse_mode_set = FALSE;
    pipes[0].refuse = 0;
    mode_set_home(0);
    CHECK(notifies == 1 && notified_id == 8 && !model_pb.flip.orphan);
    CHECK(client.pixmap.refcnt == 1 && client.destroys == 1);
}

/* The server's answers to a notification, run inside the event's handler. */
static void server_unflips(uint64_t event_id)
{
    CHECK(event_id == 20);
    unflip(&model_screen, 8);
}
static void server_flips(uint64_t event_id)
{
    CHECK(event_id == 20);
    CHECK(flip(&rr_crtc[0], 9, 0, &client.pixmap, TRUE));
}

/* Both vblanks are due in one read of the fd; the first one's notification unflips, pipe B
 * refuses its flip home, and the mode set there settles: drm_readable runs again inside the
 * handler and reads pipe A's event. The outer read then dispatches the second vblank. Likewise a
 * flip from inside the handler. */
static void test_reentry(void)
{
    for (int flips = 0; flips < 2; flips++) {
        reset_model(2);
        CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
        event_on(0);
        event_on(1);
        CHECK(notifies == 1);
        if (flips) {
            unflip(&model_screen, 8);
            event_on(0);
            event_on(1);
            CHECK(notifies == 2 && shows(0, HOME_A) && shows(1, HOME_B));
        }
        CHECK(queue_vblank(&rr_crtc[0], 20, 102) == Success);
        CHECK(queue_vblank(&rr_crtc[1], 21, 502) == Success);
        vblanks[0].latched = vblanks[1].latched = TRUE;
        on_notify = flips ? server_flips : server_unflips;
        pipes[1].refuse = flips ? 0 : EINVAL;
        drm_readable(model_pb.fd, 0, &model_pb);
        CHECK(!on_notify && notified_id == 21 && model_pb.vblanks.next == &model_pb.vblanks);
        if (!flips) {
            /* The unflip: A flipped home and its event came inside; B got a mode set. */
            CHECK(set_modes == 1 && polls == 1 && notifies == 4);
            CHECK(shows(0, HOME_A) && shows(1, HOME_B) && !model_pb.flip.pending);
            continue;
        }
        /* The flip: pending on both pipes; their events end it. */
        CHECK(notifies == 4 && model_pb.flip.pending == 3u);
        event_on(0);
        event_on(1);
        CHECK(notifies == 5 && notified_id == 9 && shows(0, 101) && shows(1, 102));
    }
}

/* A request Present flips: FALSE when the driver refuses it, and Present copies. */
static Bool present_flip(struct mock_pixmap *m)
{
    CHECK(!server.pending && !server.unflip_id);
    server.flip_id = ++server.next_id;
    if (!flip(&rr_crtc[0], server.flip_id, 0, &m->pixmap, TRUE))
        return FALSE;
    m->pixmap.refcnt++;
    server.pending = m;
    return TRUE;
}

static void both_events(void)
{
    event_on(0);
    event_on(1);
}

/* The server's end up to CloseScreen: the client goes with its window and its references, Present
 * unflips a flip done or aborts one in flight, and no event is read any more. */
static void clients_end(void)
{
    if (server.pending)
        server.abort = TRUE;
    else if (server.shown && !server.unflip_id)
        present_unflip();
    server_drop(&client);
    server_drop(&second);
    privates_gone = TRUE;
}

static void flip_second_inside(uint64_t event_id)
{
    (void)event_id;
    CHECK(present_flip(&second));
}

/* The driver's references beside Present's and the client's own: two while a pixmap is Present's,
 * each dropped once at the event that replaces the pixmap, none left once nothing flips. */
static void test_references(void)
{
    reset_model(2);
    CHECK(present_flip(&client) && client.pixmap.refcnt == 3);
    both_events();
    CHECK(server.shown == &client && client.pixmap.refcnt == 3 && !client.destroys);
    /* The next flip: the first pixmap stays held until both pipes show the second. */
    CHECK(present_flip(&second) && second.pixmap.refcnt == 3);
    event_on(0);
    CHECK(client.pixmap.refcnt == 3 && !client.destroys);
    event_on(1);
    CHECK(client.pixmap.refcnt == 1 && client.destroys == 2 && second.pixmap.refcnt == 3);
    /* The same pixmap again. */
    CHECK(present_flip(&second) && second.pixmap.refcnt == 5);
    both_events();
    CHECK(second.pixmap.refcnt == 3 && second.destroys == 2);
    /* The unflip's event leaves nothing held. */
    present_unflip();
    CHECK(second.pixmap.refcnt == 3);
    both_events();
    CHECK(second.pixmap.refcnt == 1 && second.destroys == 4 && client.destroys == 2);
    CHECK(!model_pb.flip.next && !model_pb.flip.held && !server.shown);
    /* The pixmap's last reference is Present's, whose drop frees it. */
    reset_model(2);
    CHECK(present_flip(&client));
    server_drop(&client);
    both_events();
    present_unflip();
    event_on(0);
    CHECK(!client.freed);
    event_on(1);
    CHECK(client.freed == 1 && client.destroys == 3);
    /* An unflip that waits for a mode set holds the pixmap a CRTC still shows. */
    reset_model(2);
    CHECK(present_flip(&client));
    both_events();
    pipes[1].refuse = EINVAL;
    refuse_mode_set = TRUE;
    present_unflip();
    CHECK(shows(1, 102) && client.pixmap.refcnt == 3 && server.unflip_id);
    refuse_mode_set = FALSE;
    pipes[1].refuse = 0;
    mode_set_home(1);
    CHECK(client.pixmap.refcnt == 1 && client.destroys == 2 && !server.unflip_id);
    /* Off the VT an unflip completes at once. */
    reset_model(2);
    CHECK(present_flip(&client));
    CHECK(poulsback_present_settle(&model_pb));
    model_scrn.vtSema = FALSE;
    present_unflip();
    CHECK(client.pixmap.refcnt == 1 && client.destroys == 2 && !model_pb.flip.held);
    model_scrn.vtSema = TRUE;
}

/* A flip refused before or after the first pipe took it, or while another is in flight, takes no
 * reference but an orphan's, and leaves the shown pixmap's alone. */
static void test_refused_flip_references(void)
{
    reset_model(2);
    CHECK(present_flip(&client));
    CHECK(!flip(&rr_crtc[0], 90, 0, &second.pixmap, TRUE) && second.pixmap.refcnt == 1);
    both_events();
    pipes[0].refuse = pipes[1].refuse = EINVAL;
    CHECK(!present_flip(&second) && second.pixmap.refcnt == 1);
    pipes[0].refuse = pipes[1].refuse = 0;
    refuse_scanout_pipe = 1;
    CHECK(!present_flip(&second) && second.pixmap.refcnt == 1);
    refuse_scanout_pipe = -1;
    CHECK(client.pixmap.refcnt == 3 && !model_pb.flip.next);
    /* The orphan's own reference. */
    pipes[1].refuse = EINVAL;
    CHECK(!present_flip(&second) && second.pixmap.refcnt == 2);
    CHECK(model_pb.flip.orphan == &second.pixmap && !model_pb.flip.next);
    pipes[1].refuse = 0;
    present_unflip();
    CHECK(client.pixmap.refcnt == 3);
    event_on(0);
    event_on(0);
    event_on(1);
    CHECK(client.pixmap.refcnt == 1 && client.destroys == 2);
    CHECK(second.pixmap.refcnt == 1 && second.destroys == 1);
}

/* Present unflips an aborted flip and tries the next one inside the notification. */
static void test_references_inside_notification(void)
{
    reset_model(2);
    CHECK(present_flip(&client));
    both_events();
    CHECK(present_flip(&second));
    server.abort = TRUE;
    both_events();
    CHECK(server.unflip_id && client.pixmap.refcnt == 1 && client.destroys == 2);
    CHECK(second.pixmap.refcnt == 3 && model_pb.flip.held == &second.pixmap);
    both_events();
    CHECK(second.pixmap.refcnt == 1 && second.destroys == 2 && !model_pb.flip.held);
    /* The unflip completes inside the notification too (both flips home are refused). */
    reset_model(2);
    CHECK(present_flip(&client));
    server.abort = TRUE;
    event_on(0);
    pipes[0].refuse = pipes[1].refuse = EINVAL;
    event_on(1);
    CHECK(set_modes == 2 && !server.unflip_id && !server.shown);
    CHECK(client.pixmap.refcnt == 1 && client.destroys == 2 && !model_pb.flip.held);
    /* The unflip's notification flips the next request. */
    reset_model(2);
    CHECK(present_flip(&client));
    both_events();
    present_unflip();
    event_on(0);
    on_notify = flip_second_inside;
    event_on(1);
    CHECK(client.pixmap.refcnt == 1 && second.pixmap.refcnt == 3);
    CHECK(model_pb.flip.next == &second.pixmap && !model_pb.flip.held);
    both_events();
    CHECK(second.pixmap.refcnt == 3 && model_pb.flip.held == &second.pixmap);
}

/* The server ends with an event unread: an unflip's, a flip's over a shown pixmap, or the first
 * flip's. Present's CloseScreen, before the driver's or after it, drops its reference on the shown
 * pixmap, never the last one, and nothing is destroyed. The next generation starts empty. */
static void test_server_end_references(void)
{
    for (int when = 0; when < 3; when++)
        for (int driver_first = 0; driver_first < 2; driver_first++) {
            struct mock_pixmap *shown = when < 2 ? &client : NULL;
            reset_model(2);
            CHECK(present_flip(&client));
            if (shown)
                both_events();
            if (when == 1)
                CHECK(present_flip(&second));
            clients_end();
            CHECK(!shown || shown->pixmap.refcnt == 2);
            if (driver_first)
                poulsback_present_close_screen(&model_pb);
            present_idle();
            if (!driver_first)
                poulsback_present_close_screen(&model_pb);
            CHECK(!shown || shown->pixmap.refcnt == 1);
            CHECK(!client.freed && second.freed == (when != 1));
            CHECK(!model_pb.flip.next && !model_pb.flip.held && !model_pb.flip.pending);
        }
}

/* check_flip asks every enabled CRTC; a DPMS-off one is flipped too. */
static void test_check_flip(void)
{
    reset_model(2);
    model_crtc[1].rotatedData = &private_crtc[1].rotated;
    CHECK(!check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE) && model_pb.flip_rej[4] == 1);
    model_crtc[1].rotatedData = NULL;
    /* Extended: at an offset, in another size, or still showing its shadow (a screen resized to
     * its mode's size around it). */
    model_crtc[1].x = 8;
    CHECK(!check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE) && model_pb.flip_rej[5] == 1);
    model_crtc[1].x = 0;
    model_crtc[1].mode.HDisplay = 800;
    CHECK(!check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE) && model_pb.flip_rej[5] == 2);
    model_crtc[1].mode.HDisplay = 1024;
    private_crtc[1].ext.front.handle = 7;
    CHECK(!check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE) && model_pb.flip_rej[5] == 3);
    private_crtc[1].ext.front.handle = 0;
    poulsback_present_close_screen(&model_pb);
    CHECK(strstr(logged, " rotated 1 extended 3 nobo 0 ") != NULL);
    private_crtc[1].front = 0; /* a refused mode set: the legacy framebuffer */
    CHECK(!check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE) && model_pb.flip_rej[3] == 1);
    private_crtc[1].front = HOME_B;
    refuse_scanout_pipe = 1;
    CHECK(!check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE));
    refuse_scanout_pipe = -1;
    /* A disabled CRTC is not asked. */
    model_crtc[1].enabled = FALSE;
    model_crtc[1].x = 8;
    CHECK(check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE));
    model_crtc[1].enabled = TRUE;
    model_crtc[1].x = 0;
    /* DPMS off on either CRTC (an HDMI pipe stops, a panel's runs on): Present copies until DPMS
     * on, not a flip pipe B refuses and an orphan on A every frame. */
    for (int off = 0; off < 2; off++) {
        private_crtc[off].off = TRUE;
        CHECK(!check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE));
        CHECK(model_pb.flip_rej[15] == (unsigned long)off + 1 && !pipes[0].flip_pending);
        private_crtc[off].off = FALSE;
    }
    poulsback_present_close_screen(&model_pb);
    CHECK(strstr(logged, " nogpu 0 dpmsoff 2") != NULL);
    CHECK(check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE));
    CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE) && pipes[1].flip_pending);
    event_on(0);
    event_on(1);
    CHECK(notifies == 1);
}

/* One CRTC: one flip, one event, one notification; the unflip likewise. */
static void test_single_crtc(void)
{
    reset_model(1);
    CHECK(check_flip(&rr_crtc[0], NULL, &client.pixmap, TRUE) && !client.fb[1]);
    CHECK(flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    CHECK(model_pb.flip.pending == 1u && !pipes[1].flip_pending && pipes[0].flip_to == 101);
    event_on(0);
    CHECK(notifies == 1 && notified_id == 7 && notified_msc == 101 && shows(0, 101));
    unflip(&model_screen, 8);
    CHECK(pipes[0].flip_to == HOME_A && notifies == 1);
    event_on(0);
    CHECK(notifies == 2 && notified_id == 8 && notified_msc == 102 && shows(0, HOME_A));
    CHECK(!pipes[1].flips && client.pixmap.refcnt == 1);
    /* A refused flip leaves nothing in flight and no orphan. */
    pipes[0].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 9, 0, &client.pixmap, TRUE));
    CHECK(!model_pb.flip.pending && !model_pb.flip.orphan && client.pixmap.refcnt == 1);
    /* The screen's close lets a held orphan go without destroying it. */
    reset_model(2);
    pipes[1].refuse = EINVAL;
    CHECK(!flip(&rr_crtc[0], 7, 0, &client.pixmap, TRUE));
    poulsback_present_close_screen(&model_pb);
    CHECK(!model_pb.flip.pending && !model_pb.flip.orphan && !client.destroys);
}

int main(void)
{
    test_clone_flip();
    test_partial_refusal();
    test_settle();
    test_refused_flip_home();
    test_unflip();
    test_unflip_retains_pixmap_until_home();
    test_check_flip();
    test_reentry();
    test_references();
    test_refused_flip_references();
    test_references_inside_notification();
    test_server_end_references();
    test_single_crtc();
    printf("PASS: DDX Present flips on every CRTC (%lu checks)\n", checks);
    return 0;
}
