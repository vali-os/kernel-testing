// Shared by the tests of the descriptor handles of libc:
// libc_descriptor_use_test.c, libc_descriptor_wait_test.c and
// libc_descriptor_stream_test.c. Each includes this file first.
//
// It builds the production table (core.c), number bitmap and spinlock, and
// replaces what they need: errno, the log, the memory of the table and the OS
// handles. Every lock call goes through this file, which counts how many
// spinlocks the thread holds and can run a hook after a release.

// The test starts its threads with the host functions. The target headers have
// no pthread.h, so the two functions are declared here. pthread_t is an
// unsigned long on the hosts that run the tests.
extern int pthread_create(unsigned long* thread, const void* attributes,
                          void* (*function)(void*), void* argument);
extern int pthread_join(unsigned long thread, void** result);
extern int sched_yield(void);

// The production spinlock, under other names. A thread that waits for it lets
// others run now and then, as the holder may need this core when the host is busy.
#if defined(__i386__) || defined(__x86_64__)
#include <immintrin.h>
static inline void
__PauseOrYield(void)
{
    static _Thread_local unsigned int pauses;

    _mm_pause();
    if (++pauses % 128 == 0) {
        sched_yield();
    }
}
#undef _mm_pause
#define _mm_pause() __PauseOrYield()
#endif
#define spinlock_init        __real_spinlock_init
#define spinlock_try_acquire __real_spinlock_try_acquire
#define spinlock_acquire     __real_spinlock_acquire
#define spinlock_release     __real_spinlock_release
#include "../librt/libos/spinlock.c"
#undef spinlock_init
#undef spinlock_try_acquire
#undef spinlock_acquire
#undef spinlock_release
extern void spinlock_init(spinlock_t* lock);
extern void spinlock_acquire(spinlock_t* lock);
extern void spinlock_release(spinlock_t* lock);

#ifndef STDIO_CORE_SOURCE
#define STDIO_CORE_SOURCE "../librt/libc/stdio/core/core.c"
#endif
#include STDIO_CORE_SOURCE
#include "../librt/libc/stdio/core/iod_bitmap.c"

#define CHECK(x) do { if (!(x)) { __Fail(__LINE__, #x); } } while (0)

extern int dprintf(int iod, const char* format, ...);

_Noreturn static void
__Fail(int line, const char* text)
{
    dprintf(2, "line %d: %s\n", line, text);
    _Exit(1);
}

static _Thread_local int g_errno;
static _Thread_local int g_locksHeld;
static _Atomic(int)      g_osReleases;
static int               g_failReleases;
static int               g_failTableAllocations;
static int               g_errorLines;
static int               g_warningLines;
static void            (*g_duringRelease)(void);
static spinlock_t*       g_hookLock;
static int               g_hookSkips;
static void            (*g_hook)(void);

int*
__errno(void)
{
    return &g_errno;
}

void
_assert_panic(const char* message)
{
    __Fail(__LINE__, message);
}

void
spinlock_init(spinlock_t* lock)
{
    __real_spinlock_init(lock);
}

void
spinlock_acquire(spinlock_t* lock)
{
    // A thread that waits for a lock it holds waits forever.
    CHECK(g_locksHeld == 0);
    __real_spinlock_acquire(lock);
    g_locksHeld++;
}

void
spinlock_release(spinlock_t* lock)
{
    void (*hook)(void);

    CHECK(g_locksHeld == 1);
    g_locksHeld--;
    __real_spinlock_release(lock);
    if (g_hook != NULL && g_hookLock == lock) {
        if (g_hookSkips > 0) {
            g_hookSkips--;
            return;
        }
        hook = g_hook;
        g_hook = NULL;
        hook();
    }
}

void*
dsalloc(size_t size)
{
    return g_failTableAllocations ? NULL : malloc(size);
}

void
dsfree(void* memory)
{
    free(memory);
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    (void)format;
    CHECK(g_locksHeld == 0);
    CHECK(level == OSSYSLOGLEVEL_ERROR || level == OSSYSLOGLEVEL_WARNING);
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errorLines++;
    } else {
        g_warningLines++;
    }
}

void
usched_mtx_init(struct usched_mtx* mutex, int type)
{
    (void)mutex;
    (void)type;
}

// OS handles. Every handle of the test has an ID, and a release clears it like
// the real functions do. Payload is memory that belongs to the OS handle, such as
// the rings of a socket. It is allocated by the test and freed here. The clean up
// must not run with a spinlock held.
oserr_t
OSHandleRelease(OSHandle_t* handle)
{
    void (*action)(void) = g_duringRelease;

    CHECK(g_locksHeld == 0);
    if (handle->ID == UUID_INVALID) {
        return OS_EOK;
    }
    if (g_failReleases > 0) {
        g_failReleases--;
        if (action != NULL) {
            g_duringRelease = NULL;
            action();
        }
        return OS_EBUSY;
    }
    free(handle->Payload);
    memset(handle, 0, sizeof(OSHandle_t));
    atomic_fetch_add(&g_osReleases, 1);
    g_errno = ENOENT;
    return OS_EOK;
}

void
OSHandleDestroy(OSHandle_t* handle)
{
    CHECK(OSHandleRelease(handle) == OS_EOK);
}

oserr_t
OSHandlesAcquire(OSHandle_t* handle)
{
    CHECK(handle->ID != UUID_INVALID);
    return OS_EOK;
}
