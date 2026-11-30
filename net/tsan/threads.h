/**
 * Host-test replacement for the C11 <threads.h> mutex functions. The C library
 * implements them without going through the pthread entry points that
 * ThreadSanitizer watches, so a lock taken with them is invisible to it and
 * every protected access is reported as a race. These wrappers call pthread
 * directly, and only cover what the production sources use.
 */

#ifndef __NET_TEST_THREADS_H__
#define __NET_TEST_THREADS_H__

#include <pthread.h>

typedef pthread_mutex_t mtx_t;

enum {
    thrd_success = 0,
    thrd_error = 2
};

enum {
    mtx_plain = 0
};

static inline int
mtx_init(
    mtx_t* mutex,
    int    type)
{
    return pthread_mutex_init(mutex, NULL) == 0 ? thrd_success : thrd_error;
}

static inline int
mtx_lock(
    mtx_t* mutex)
{
    return pthread_mutex_lock(mutex) == 0 ? thrd_success : thrd_error;
}

static inline int
mtx_unlock(
    mtx_t* mutex)
{
    return pthread_mutex_unlock(mutex) == 0 ? thrd_success : thrd_error;
}

static inline void
mtx_destroy(
    mtx_t* mutex)
{
    pthread_mutex_destroy(mutex);
}

#endif //!__NET_TEST_THREADS_H__
