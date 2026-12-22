// Host form of the usched condition wait that the userspace OS layer of
// ACPICA (osvaliuxf.c) and deviced's AML thread (namespace.c) call, and of
// the deadline helper of namespace.c. osl_host_usched.h declares the wait,
// and os/usched/usched.h the helper. The runners that build osvaliuxf.c on
// the host link this file with it.
#include <errno.h>
#include <stdint.h>
#include <threads.h>
#include <time.h>
#include "osl_host_usched.h"

// The host C11 wait takes a TIME_UTC time, so the monotonic time that is
// left is added to the current UTC time. A NULL until waits without a limit.
int
usched_cnd_timedwait(cnd_t* cond, mtx_t* mutex, const struct timespec* until)
{
    struct timespec monotonicNow;
    struct timespec utcDeadline;
    long long       remaining;
    int             status;

    // Without a deadline the wait has no time limit, as on Vali.
    if (until == NULL) {
        status = cnd_wait(cond, mutex);
        if (status != thrd_success) {
            errno = EINVAL;
            return -1;
        }
        return 0;
    }

    if (timespec_get(&monotonicNow, TIME_MONOTONIC) != TIME_MONOTONIC ||
        timespec_get(&utcDeadline, TIME_UTC) != TIME_UTC) {
        errno = EINVAL;
        return -1;
    }
    remaining = (long long)(until->tv_sec - monotonicNow.tv_sec) * 1000000000LL +
                (until->tv_nsec - monotonicNow.tv_nsec);
    if (remaining < 0) {
        remaining = 0;
    }
    remaining += utcDeadline.tv_nsec;
    utcDeadline.tv_sec += (time_t)(remaining / 1000000000LL);
    utcDeadline.tv_nsec = (long)(remaining % 1000000000LL);

    status = cnd_timedwait(cond, mutex, &utcDeadline);
    if (status == thrd_success) {
        return 0;
    }
    errno = status == thrd_timedout ? ETIME : EINVAL;
    return -1;
}

// The time that lies microseconds after now on the monotonic clock, as
// usched_deadline_after_us of librt/libos/uthreads/deadline.c gives it.
int
usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    struct timespec now;
    uint64_t        nanoseconds;

    if (until == NULL || timespec_get(&now, TIME_MONOTONIC) != TIME_MONOTONIC) {
        errno = EINVAL;
        return -1;
    }
    nanoseconds = (uint64_t)now.tv_nsec + (microseconds % 1000000ULL) * 1000ULL;
    until->tv_sec = now.tv_sec + (time_t)(microseconds / 1000000ULL + nanoseconds / 1000000000ULL);
    until->tv_nsec = (long)(nanoseconds % 1000000000ULL);
    return 0;
}
