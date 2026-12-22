// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `engine` host suite's stand-in for <linux/iopoll.h>: the kernel's two
 * poll loops on the suite's clock (each read moves it 1 us); a sleep under the
 * engine IRQ lock aborts in usleep_range. */
#include "../engine_kernel_mocks.h"

#define read_poll_timeout(op, val, cond, sleep_us, timeout_us, sleep_before_read, ...)             \
    __extension__({                                                                                \
        u64 timeout_us_ = (timeout_us);                                                            \
        unsigned long sleep_us_ = (sleep_us);                                                      \
        u64 timeout_ = ktime_get_ns() + timeout_us_ * 1000;                                        \
        if (sleep_us_ && mock_in_irq)                                                              \
            abort(); /* might_sleep_if */                                                          \
        if ((sleep_before_read) && sleep_us_)                                                      \
            usleep_range((sleep_us_ >> 2) + 1, sleep_us_);                                         \
        for (;;) {                                                                                 \
            (val) = op(__VA_ARGS__);                                                               \
            if (cond)                                                                              \
                break;                                                                             \
            if (timeout_us_ && ktime_get_ns() > timeout_) {                                        \
                (val) = op(__VA_ARGS__);                                                           \
                break;                                                                             \
            }                                                                                      \
            if (sleep_us_)                                                                         \
                usleep_range((sleep_us_ >> 2) + 1, sleep_us_);                                     \
            cpu_relax();                                                                           \
        }                                                                                          \
        (cond) ? 0 : -ETIMEDOUT;                                                                   \
    })

#define read_poll_timeout_atomic(op, val, cond, delay_us, timeout_us, delay_before_read, ...)      \
    __extension__({                                                                                \
        u64 timeout_us_ = (timeout_us);                                                            \
        unsigned long delay_us_ = (delay_us);                                                      \
        u64 timeout_ = ktime_get_ns() + timeout_us_ * 1000;                                        \
        if ((delay_before_read) && delay_us_)                                                      \
            udelay(delay_us_);                                                                     \
        for (;;) {                                                                                 \
            (val) = op(__VA_ARGS__);                                                               \
            if (cond)                                                                              \
                break;                                                                             \
            if (timeout_us_ && ktime_get_ns() > timeout_) {                                        \
                (val) = op(__VA_ARGS__);                                                           \
                break;                                                                             \
            }                                                                                      \
            if (delay_us_)                                                                         \
                udelay(delay_us_);                                                                 \
            cpu_relax();                                                                           \
        }                                                                                          \
        (cond) ? 0 : -ETIMEDOUT;                                                                   \
    })

#define readl_poll_timeout(addr, val, cond, delay_us, timeout_us)                                  \
    read_poll_timeout(readl, val, cond, delay_us, timeout_us, false, addr)
