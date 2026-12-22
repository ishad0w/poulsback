// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The caps-dump device client: the ledger dump (test_ledger_dump.c) of the
 * screen poulsback_drm_screen_create publishes on the device's own DRM node,
 * a render node first. It creates the screen and destroys it: no context, no
 * GPU job. Standard output holds the "ledger" lines only; exit 0 after the
 * whole dump, 1 when no poulsback node opens or the screen is refused. */
#include "poulsback_public.h"
#include "test_ledger_dump.h"
#include "pipe/p_screen.h"
#include "util/macros.h"
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <xf86drm.h>

/* A poulsback node of the first device that has one, render before primary;
 * -1 when there is none. */
static int open_node(void)
{
    static const int types[] = {DRM_NODE_RENDER, DRM_NODE_PRIMARY};
    drmDevicePtr devices[8];
    int count = drmGetDevices2(0, devices, ARRAY_SIZE(devices)), fd = -1;
    for (int d = 0; d < count && fd < 0; d++)
        for (unsigned t = 0; t < ARRAY_SIZE(types) && fd < 0; t++) {
            if (!(devices[d]->available_nodes & (1 << types[t])))
                continue;
            fd = open(devices[d]->nodes[types[t]], O_RDWR | O_CLOEXEC);
            if (fd >= 0 && poulsback_drm_identify(fd) != POULSBACK_DRM_NATIVE_UNQUALIFIED) {
                close(fd);
                fd = -1;
            }
        }
    if (count > 0)
        drmFreeDevices(devices, count);
    return fd;
}

int main(void)
{
    struct pipe_screen *screen;
    int fd = open_node();
    if (fd < 0) {
        fprintf(stderr, "poulsback-caps-dump: no poulsback DRM node\n");
        return 1;
    }
    screen = poulsback_drm_screen_create(fd, NULL);
    if (!screen) {
        fprintf(stderr, "poulsback-caps-dump: the screen was refused\n");
        close(fd);
        return 1;
    }
    ledger_dump(screen);
    fflush(stdout);
    screen->destroy(screen);
    close(fd);
    return 0;
}
