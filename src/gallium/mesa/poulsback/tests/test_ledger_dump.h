// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The advertised surface of a published screen as "ledger" lines on standard
 * output (test_ledger_dump.c), in a fixed format that readers of the dump rely on. */
#ifndef POULSBACK_TEST_LEDGER_DUMP_H
#define POULSBACK_TEST_LEDGER_DUMP_H

struct pipe_screen;

void ledger_dump(struct pipe_screen *screen);

#endif
