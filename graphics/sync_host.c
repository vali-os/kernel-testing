/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include <time.h>
#include <internal/_tls.h>
#include <os/futex.h>
#include <assert.h>
#include "sync_host.h"

static _Thread_local struct thread_storage g_tls;
static GraphicsHostFutexFn                 g_futex;

struct thread_storage*
__tls_current(void)
{
    return &g_tls;
}

uuid_t
usched_notification_handle(void)
{
    // The cleanup job of the session handles is a job of its own, which waits
    // with an asynchronous context (GraphicsHandleHostEnterJob).
    if (g_tls.async_context != NULL) {
        return GRAPHICS_HOST_JOB_NOTIFICATION;
    }

    // The service executor polls private pools. Entering a blocking libos wait
    // would prevent the same executor from progressing its pending jobs.
    assert(0 && "graphics acceptance must not enter an asynchronous wait");
    return UUID_INVALID;
}

void
GraphicsHostSetFutex(
    _In_ GraphicsHostFutexFn futex)
{
    g_futex = futex;
}

oserr_t
OSFutex(
    _In_    OSFutexParameters_t* parameters,
    _In_    OSAsyncContext_t*    async)
{
    if (g_futex != NULL) {
        return g_futex(parameters, async);
    }

    // The progress records wake their readers after each change that ends a
    // job. No reader waits in these tests, and the kernel answers a wake
    // without a queued waiter with OS_ENOENT.
    if (FUTEX_FLAG_ACTION(parameters->Flags) == FUTEX_FLAG_WAKE) {
        return OS_ENOENT;
    }

    // No client can bind this private pool or add a waiter. Keep unexpected OS
    // calls observable instead of replacing fence behavior with a fake success.
    (void)async;
    assert(0 && "graphics acceptance must not wait on the service executor");
    return OS_ENOTSUPPORTED;
}
