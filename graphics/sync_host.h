/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_SYNC_HOST_H__
#define __GRAPHICS_SYNC_HOST_H__

#include <os/futex.h>

/**
 * The host stand-in of OSFutex (sync_host.c). Without a function set, it
 * answers a wake with OS_ENOENT, as the kernel does when no waiter is queued
 * on the word (FutexWake in kernel/sync/futex.c), and it stops the test on a
 * wait, as the service executor must never wait for itself. A test that must
 * see the wakes, or that needs a real futex shared by two processes, sets a
 * function of its own, and sets NULL again when it is done.
 */
typedef oserr_t (*GraphicsHostFutexFn)(
    _In_ OSFutexParameters_t* parameters,
    _In_ OSAsyncContext_t*    async);

// The notification handle of a usched job of the tests, see
// usched_notification_handle in sync_host.c.
#define GRAPHICS_HOST_JOB_NOTIFICATION 66U

/** Sets the function the stand-in of OSFutex calls, or NULL for the default. */
void
GraphicsHostSetFutex(
    _In_ GraphicsHostFutexFn futex);

#endif //!__GRAPHICS_SYNC_HOST_H__
