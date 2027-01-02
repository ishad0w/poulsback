/* SPDX-License-Identifier: MIT */
/* SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors */
#ifndef POULSBACK_SELFCHECK_H
#define POULSBACK_SELFCHECK_H
/* Re-verification of the driver's own data; inputs are validated once at the trust boundary
 * whatever this says. It also gates the Mesa test option POULSBACK_NO_CONTINUATION
 * (docs/development/diagnostics.md). On by default; the product kernel module and Mesa driver set
 * 0. Use it as `if (POULSBACK_SELFCHECK && ...)`, which keeps the checks compiled and
 * type-checked. A function that only such checks of other files call is left out by `#if`: a product
 * build would keep it without a caller. */
#ifndef POULSBACK_SELFCHECK
#define POULSBACK_SELFCHECK 1
#endif
#endif
