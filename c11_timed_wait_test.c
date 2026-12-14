/* Check the C11 timed waits (mtx_timedlock and cnd_timedwait in
 * librt/libc/threads/timed.c) with fake clocks and fake usched waits.
 * C11 gives the deadline as a TIME_UTC time. usched takes a TIME_MONOTONIC
 * time, so the call turns the deadline into the monotonic time that is the
 * same distance from now. A deadline in the past becomes now, and one too far
 * to add becomes the largest time. */
#ifndef TIMED_SOURCE
#define TIMED_SOURCE "../librt/libc/threads/timed.c"
#endif
#include TIMED_SOURCE

extern int printf(const char* format, ...);
extern void exit(int status);

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The two clocks. The wall clock is far ahead of the monotonic clock, as on
// AMD64 after the RTC sync. A clock that fails sets errno to g_clockError.
static struct timespec g_monotonic;
static struct timespec g_utc;
static int             g_failingBase;

// What the last usched wait got, and what it returns.
static const struct timespec* g_until;
static struct timespec        g_untilValue;
static int                    g_waits;
static int                    g_waitResult;
static int                    g_waitErrno;
static errno_t                g_errno;

errno_t*
__errno(void)
{
    return &g_errno;
}

int
timespec_get(
    _In_ struct timespec* ts,
    _In_ int              base)
{
    if (base == g_failingBase) {
        g_errno = EIO;
        return 0;
    }
    CHECK(base == TIME_UTC || base == TIME_MONOTONIC);
    *ts = base == TIME_UTC ? g_utc : g_monotonic;
    return base;
}

static int
__Wait(
    _In_ const struct timespec* until)
{
    g_waits++;
    g_until = until;
    if (until != NULL) {
        g_untilValue = *until;
    }
    if (g_waitResult != 0) {
        g_errno = g_waitErrno;
    }
    return g_waitResult;
}

int
usched_mtx_timedlock(
    _In_ struct usched_mtx*                  mutex,
    _In_ const struct timespec *restrict until)
{
    (void)mutex;
    return __Wait(until);
}

int
usched_cnd_timedwait(
    _In_ struct usched_cnd*                  condition,
    _In_ struct usched_mtx*                  mutex,
    _In_ const struct timespec *restrict until)
{
    (void)condition;
    (void)mutex;
    return __Wait(until);
}

static void
__Reset(void)
{
    g_monotonic = (struct timespec) { .tv_sec = 100, .tv_nsec = 900000000 };
    g_utc = (struct timespec) { .tv_sec = 850000000, .tv_nsec = 200000000 };
    g_failingBase = -1;
    g_until = NULL;
    g_waits = 0;
    g_waitResult = 0;
    g_waitErrno = 0;
    g_errno = 0;
}

int
main(void)
{
    mtx_t           mutex;
    cnd_t           condition;
    struct timespec deadline;

    // 2.5 s ahead on the wall clock is 2.5 s ahead on the monotonic clock,
    // with the nanoseconds carried into the seconds.
    __Reset();
    deadline = (struct timespec) { .tv_sec = 850000002, .tv_nsec = 700000000 };
    CHECK(mtx_timedlock(&mutex, &deadline) == thrd_success);
    CHECK(g_waits == 1 && g_until != &deadline);
    CHECK(g_untilValue.tv_sec == 103 && g_untilValue.tv_nsec == 400000000);

    __Reset();
    // 0.3 s ahead, without a carry.
    deadline = (struct timespec) { .tv_sec = 850000000, .tv_nsec = 500000000 };
    CHECK(cnd_timedwait(&condition, &mutex, &deadline) == thrd_success);
    CHECK(g_untilValue.tv_sec == 101 && g_untilValue.tv_nsec == 200000000);

    // A deadline in the past, or before the epoch, times out at once.
    __Reset();
    deadline = (struct timespec) { .tv_sec = 5, .tv_nsec = 0 };
    CHECK(cnd_timedwait(&condition, &mutex, &deadline) == thrd_success);
    CHECK(g_untilValue.tv_sec == 100 && g_untilValue.tv_nsec == 900000000);
    deadline = (struct timespec) { .tv_sec = -5, .tv_nsec = 0 };
    CHECK(mtx_timedlock(&mutex, &deadline) == thrd_success);
    CHECK(g_untilValue.tv_sec == 100 && g_untilValue.tv_nsec == 900000000);
    deadline = g_utc;
    CHECK(mtx_timedlock(&mutex, &deadline) == thrd_success);
    CHECK(g_untilValue.tv_sec == 100 && g_untilValue.tv_nsec == 900000000);

    // A deadline too far to add saturates instead of wrapping, also when only
    // the carry of the nanoseconds would overflow.
    __Reset();
    g_utc = (struct timespec) { .tv_sec = 0, .tv_nsec = 0 };
    deadline = (struct timespec) { .tv_sec = (time_t)INT64_MAX, .tv_nsec = 999999999 };
    CHECK(cnd_timedwait(&condition, &mutex, &deadline) == thrd_success);
    CHECK(g_untilValue.tv_sec == (time_t)INT64_MAX && g_untilValue.tv_nsec == 0);

    // No deadline stays no deadline.
    __Reset();
    CHECK(mtx_timedlock(&mutex, NULL) == thrd_success && g_waits == 1 && g_until == NULL);
    CHECK(cnd_timedwait(&condition, &mutex, NULL) == thrd_success && g_waits == 2 && g_until == NULL);

    // The usched results are passed on.
    __Reset();
    g_waitResult = -1;
    g_waitErrno = ETIME;
    deadline = (struct timespec) { .tv_sec = 850000001, .tv_nsec = 0 };
    CHECK(cnd_timedwait(&condition, &mutex, &deadline) == thrd_timedout);
    g_waitErrno = EBUSY;
    CHECK(mtx_timedlock(&mutex, &deadline) == thrd_busy);

    // A clock that cannot be read is an error, and nothing waits.
    __Reset();
    g_failingBase = TIME_UTC;
    CHECK(mtx_timedlock(&mutex, &deadline) == thrd_error && g_waits == 0);
    g_failingBase = TIME_MONOTONIC;
    CHECK(cnd_timedwait(&condition, &mutex, &deadline) == thrd_error && g_waits == 0);

    printf("C11 timed waits: TIME_UTC deadlines turned into monotonic ones, past and far deadlines, "
           "no deadline, results and clock failures passed\n");
    return 0;
}
