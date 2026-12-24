/* SPDX-License-Identifier: MIT */
/* Force the first publication timer to return over a full period late.
 * Linked only into the delayed-tick integration binary. */
#define _POSIX_C_SOURCE 200809L
#include <stdbool.h>
#include <time.h>

int __real_clock_nanosleep(clockid_t clock_id, int flags,
                           const struct timespec *request, struct timespec *remain);

int __wrap_clock_nanosleep(clockid_t clock_id, int flags,
                           const struct timespec *request, struct timespec *remain)
{
    static bool delayed;
    struct timespec wake = *request;
    if (!delayed && clock_id == CLOCK_MONOTONIC && flags == TIMER_ABSTIME) {
        delayed = true;
        wake.tv_nsec += 230000000L;
        if (wake.tv_nsec >= 1000000000L) {
            wake.tv_sec++;
            wake.tv_nsec -= 1000000000L;
        }
    }
    return __real_clock_nanosleep(clock_id, flags, &wake, remain);
}
