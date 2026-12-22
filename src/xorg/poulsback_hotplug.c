// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_display.h"
#include "xf86RandR12.h"
#include <errno.h>
#include <linux/netlink.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* The kernel's uevent group is readable without privileges, so a server without root gets the
 * events too, with no udev library. The event names the card by MAJOR and MINOR. */
static Bool uevent_ours(const char *msg, size_t len, dev_t card)
{
    Bool change = FALSE, drm = FALSE, hotplug = FALSE;
    /* The header rules out the frequent events of other devices cheaply. */
    if (strncmp(msg, "change@", 7) || !strstr(msg, "/drm/card"))
        return FALSE;
    long major_no = -1, minor_no = -1;
    for (size_t at = 0; at < len; at += strlen(msg + at) + 1) {
        const char *field = msg + at;
        if (!strcmp(field, "ACTION=change"))
            change = TRUE;
        else if (!strcmp(field, "SUBSYSTEM=drm"))
            drm = TRUE;
        else if (!strcmp(field, "HOTPLUG=1"))
            hotplug = TRUE;
        else if (!strncmp(field, "MAJOR=", 6))
            major_no = strtol(field + 6, NULL, 10);
        else if (!strncmp(field, "MINOR=", 6))
            minor_no = strtol(field + 6, NULL, 10);
    }
    return change && drm && hotplug && major_no == (long)major(card) &&
           minor_no == (long)minor(card);
}

static void uevent_readable(int fd, int ready, void *data)
{
    ScrnInfoPtr scrn = data;
    struct poulsback *pb = pb_of(scrn);
    char msg[4097];
    struct sockaddr_nl from;
    socklen_t from_len = sizeof(from);
    Bool ours = FALSE;
    ssize_t n;
    (void)ready;
    for (;;) {
        n = recvfrom(fd, msg, sizeof(msg) - 1, MSG_DONTWAIT, (struct sockaddr *)&from, &from_len);
        const Bool kernel =
            from_len == sizeof(from) && from.nl_family == AF_NETLINK && !from.nl_pid;
        from_len = sizeof(from);
        /* The socket's queue overflowed: one of the lost events may be ours. */
        if (n < 0 && errno == ENOBUFS) {
            ours = TRUE;
            continue;
        }
        if (n <= 0)
            break;
        msg[n] = 0;
        if (kernel)
            ours = ours || uevent_ours(msg, (size_t)n, pb->card);
    }
    if (!ours)
        return;
    pb->hotplugs++;
    /* Off the VT RandR's probe does nothing; xf86RandR12EnterVT probes when X comes back. */
    RRGetInfo(xf86ScrnToScreen(scrn), TRUE);
    RRTellChanged(xf86ScrnToScreen(scrn));
}

/* Without the socket, outputs are probed when a RandR client asks. */
void poulsback_hotplug_start(ScrnInfoPtr scrn, struct poulsback *pb)
{
    struct sockaddr_nl group = {.nl_family = AF_NETLINK, .nl_groups = 1};
    struct stat card;
    int fd = -1;
    if (!fstat(pb->fd, &card) &&
        (fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                     NETLINK_KOBJECT_UEVENT)) >= 0 &&
        !bind(fd, (struct sockaddr *)&group, sizeof(group)) &&
        SetNotifyFd(fd, uevent_readable, X_NOTIFY_READ, scrn)) {
        pb->uevent_fd = fd;
        pb->uevents = TRUE;
        pb->card = card.st_rdev;
        return;
    }
    xf86DrvMsg(scrn->scrnIndex, X_WARNING, "no hotplug events: %s\n", strerror(errno));
    if (fd >= 0)
        close(fd);
}

void poulsback_hotplug_stop(ScrnInfoPtr scrn, struct poulsback *pb)
{
    if (!pb->uevents)
        return;
    RemoveNotifyFd(pb->uevent_fd);
    close(pb->uevent_fd);
    pb->uevents = FALSE;
    xf86DrvMsg(scrn->scrnIndex, X_INFO, "hotplug: %lu events\n", pb->hotplugs);
}
