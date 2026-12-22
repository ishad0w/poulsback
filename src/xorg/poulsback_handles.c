// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_handles.h"
#include <stdio.h>
#include <stdlib.h>

struct poulsback_handle_ref {
    struct poulsback_handle_ref *next;
    uint32_t handle, refs;
};

void poulsback_handles_init(struct poulsback_handles *handles,
                            void (*close)(void *owner, uint32_t handle), void *owner)
{
    *handles = (struct poulsback_handles){.close = close, .owner = owner};
}

bool poulsback_handles_ref(struct poulsback_handles *handles, uint32_t handle)
{
    struct poulsback_handle_ref *ref;
    for (ref = handles->list; ref; ref = ref->next) {
        if (ref->handle == handle) {
            ref->refs++;
            return true;
        }
    }
    ref = calloc(1, sizeof(*ref));
    if (!ref)
        return false;
    *ref = (struct poulsback_handle_ref){.next = handles->list, .handle = handle, .refs = 1};
    handles->list = ref;
    handles->opened++;
    return true;
}

bool poulsback_handles_release(struct poulsback_handles *handles, uint32_t handle)
{
    struct poulsback_handle_ref **link, *ref;
    for (link = &handles->list; (ref = *link); link = &ref->next) {
        if (ref->handle != handle)
            continue;
        if (!--ref->refs) {
            *link = ref->next;
            free(ref);
            handles->close(handles->owner, handle);
            handles->closed++;
        }
        return true;
    }
    return false;
}

struct poulsback_handle_count poulsback_handles_finish(struct poulsback_handles *handles)
{
    struct poulsback_handle_count count = {.opened = handles->opened, .closed = handles->closed};
    struct poulsback_handle_ref *ref;
    while ((ref = handles->list)) {
        handles->list = ref->next;
        handles->close(handles->owner, ref->handle);
        free(ref);
        count.left++;
    }
    handles->opened = handles->closed = 0;
    return count;
}

int poulsback_handles_line(const struct poulsback_handle_count *count, char *out, size_t size)
{
    return snprintf(out, size, "BO handles: %lu opened, %lu closed, %lu left open", count->opened,
                    count->closed, count->left);
}
