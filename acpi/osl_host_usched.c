// Host form of the usched condition wait that the userspace OS layer of
// ACPICA (osvaliuxf.c) calls. osl_host_usched.h declares it. The runners that
// build osvaliuxf.c on the host link this file with it.
#include <errno.h>
#include <threads.h>
#include <time.h>
#include "osl_host_usched.h"

// The host C11 wait takes a TIME_UTC time, so the monotonic time that is
// left is added to the current UTC time.
int
usched_cnd_timedwait(cnd_t* cond, mtx_t* mutex, const struct timespec* until)
{
    struct timespec monotonicNow;
    struct timespec utcDeadline;
    long long       remaining;
    int             status;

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
