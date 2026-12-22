// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The DDX's GLX and DRI2 view of the screen (poulsback_dri2.c) on X server stand-ins
 * (xorg-mocks): PreInit collects the screen's options and names "poulsback" as its
 * GlxVendorLibrary unless the configuration names one; ScreenInit hands DRI2 a version-3 record
 * with the driver name AIGLX loads (poulsback_glx_dri.so) and libva < 2.20 loads its
 * VA driver by, not the DRM driver's name, the
 * card node DRI2Connect answers with and X's fd, which DRI2's drmAuthMagic uses; a buffer request
 * gets none, so DRI2 answers BadAlloc, and the calls DRI2 makes only with a buffer change nothing.
 * CPU only. */
#include "poulsback_dri2.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x);                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* The option list: one name and value. */
struct _XF86OptionRec {
    char name[32], value[32];
};
static struct _XF86OptionRec configured = {"GlxVendorLibrary", "mesa"}, added;
static XF86OptionPtr config_options;
static ScrnInfoRec scrn;
static int collected, adds;

void xf86CollectOptions(ScrnInfoPtr s, XF86OptionPtr extra)
{
    CHECK(s == &scrn && !extra);
    /* the server's xf86CollectOptions reads monitor->options and display->options: PreInit calls it
     * only after xf86SetDepthBpp has set the display (a NULL one crashed Xorg on device) */
    CHECK(s->monitor && s->display);
    s->options = config_options;
    collected++;
}

const char *xf86FindOptionValue(XF86OptionPtr list, const char *name)
{
    CHECK(collected);
    return list && !strcmp(list->name, name) ? list->value : NULL;
}

XF86OptionPtr xf86AddNewOption(XF86OptionPtr list, const char *name, const char *value)
{
    CHECK(!list);
    snprintf(added.name, sizeof(added.name), "%s", name);
    snprintf(added.value, sizeof(added.value), "%s", value);
    adds++;
    return &added;
}

static ScreenRec screen;
static DRI2InfoRec given;
static int inits;
static Bool init_result;

Bool DRI2ScreenInit(ScreenPtr s, DRI2InfoPtr info)
{
    CHECK(s == &screen);
    given = *info;
    inits++;
    return init_result;
}

static void glx_vendor(void)
{
    static MonRec monitor;
    static DispRec display;
    scrn.monitor = &monitor; /* as PreInit leaves them before the call */
    scrn.display = &display;
    /* No configured vendor: the DDX names ours. */
    poulsback_dri2_pre_init(&scrn);
    CHECK(collected == 1 && adds == 1);
    CHECK(scrn.options == &added);
    CHECK(!strcmp(added.name, "GlxVendorLibrary") && !strcmp(added.value, "poulsback"));

    /* A configured vendor stays as the user wrote it. */
    config_options = &configured;
    poulsback_dri2_pre_init(&scrn);
    CHECK(collected == 2 && adds == 1);
    CHECK(scrn.options == &configured && !strcmp(configured.value, "mesa"));
}

static void connect_only(void)
{
    char card[] = "/dev/dri/card0";
    struct poulsback pb = {.fd = 7, .card_node = card};
    DrawableRec draw = {.type = DRAWABLE_WINDOW, .width = 64, .height = 64, .pScreen = &screen};
    DRI2BufferRec buffer = {0};
    RegionRec region = {.extents = {0, 0, 64, 64}};

    init_result = TRUE;
    CHECK(poulsback_dri2_screen_init(&screen, &pb));
    CHECK(inits == 1);
    CHECK(given.version >= 3);
    CHECK(given.fd == 7);
    CHECK(!strcmp(given.driverName, "poulsback_glx"));
    CHECK(given.deviceName == card);
    /* DRI2ScreenInit takes them as they are, and GetBuffers and SwapBuffers call them. */
    CHECK(given.CreateBuffer && given.DestroyBuffer && given.CopyRegion);
    CHECK(!given.CreateBuffer(&draw, 0 /* DRI2BufferFrontLeft */, 0));
    CHECK(!given.CreateBuffer(&draw, 1 /* DRI2BufferBackLeft */, 32));
    given.DestroyBuffer(&draw, &buffer);
    given.CopyRegion(&draw, &region, &buffer, &buffer);
    CHECK(!buffer.name && !buffer.driverPrivate);

    /* DRI2's refusal fails ScreenInit, and X stops. */
    init_result = FALSE;
    CHECK(!poulsback_dri2_screen_init(&screen, &pb));
    CHECK(inits == 2);
}

int main(void)
{
    glx_vendor();
    connect_only();
    printf("PASS: DDX GLX vendor and DRI2 connection (%lu checks)\n", checks);
    return 0;
}
