// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What differs between Xorg (video ABI 25) and XLibre (video ABI 28), implemented once per
 * server. */
#ifndef POULSBACK_SERVER_COMPAT_H
#define POULSBACK_SERVER_COMPAT_H

#include "xorg-server.h"
#include "xf86.h"

/* Whether the running server is of the family this module was built for (a mismatch is possible
 * under -ignoreABI). FALSE logs it and sets *errmaj to LDR_MISMATCH. */
Bool poulsback_server_check_runtime(int *errmaj);

Bool poulsback_server_can_window_flip(WindowPtr win);

/* Called in CloseScreen: whether another generation follows. */
Bool poulsback_server_is_regenerating(void);

#endif
