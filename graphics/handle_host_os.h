/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_HANDLE_HOST_OS_H__
#define __GRAPHICS_HANDLE_HOST_OS_H__

/**
 * The libos calls of the session handles on the host, over the model of
 * handle_host.h: the notification queue, the registration, the resources, the
 * import, the cleanup read and the release, and the usched calls of the
 * cleanup job. The grant calls go through libos and the system call switch
 * of shm_host.c. Each call runs as the current security group of the SHM
 * model (GraphicsShmHostSwitchGroup), like every other kernel call there.
 * - A post of the registration, or the first queued ID, gives the queue one
 *   wakeup. A wait takes it. A read that leaves IDs behind, or fails, gives
 *   another one, as HandleProviderGetEvents does.
 * - A wait without a wakeup stops the test, as it would wait for ever. So do
 *   a wait outside a job (without an asynchronous context), a wait or a
 *   sleep with a mutex held, and a second lock of a held mutex.
 */
#include "handle_host.h"
#include <os/types/handle.h>

/** Whether the queue or the registration exists. */
enum GraphicsHandleHostObject {
    GraphicsHandleHostObjectNone,
    GraphicsHandleHostObjectLive,
    GraphicsHandleHostObjectClosed
};

/**
 * Fault controls and state.
 * FailQueue, FailRegister, FailRead: As the controls of
 *             GraphicsHandleHostState.
 * FailJob: The next usched_job_queue queues nothing.
 * Queue, Registration: The two objects of the service.
 * Jobs: Jobs that were queued.
 * ReleaseCalls: Releases of handles that are no SHM attachment, also of an
 *             empty handle. libos answers OS_EOK for an empty handle and makes
 *             no kernel call, so only this count shows that a caller released
 *             a handle it never got.
 */
struct GraphicsHandleHostOsState {
    oserr_t                       FailQueue;
    oserr_t                       FailRegister;
    oserr_t                       FailRead;
    bool                          FailJob;
    enum GraphicsHandleHostObject Queue;
    enum GraphicsHandleHostObject Registration;
    uint32_t                      Jobs;
    uint32_t                      ReleaseCalls;
};

extern struct GraphicsHandleHostOsState g_graphicsHandleHostOs;

/** @brief Forget the queue and the registration. GraphicsShmHostReset calls it. */
void
GraphicsHandleHostOsReset(void);

/**
 * @brief Run the next calls as a usched job does, with an asynchronous
 * context, or stop doing so. The cleanup job may wait only inside.
 */
void
GraphicsHandleHostEnterJob(void);

/** @brief See GraphicsHandleHostEnterJob. */
void
GraphicsHandleHostLeaveJob(void);

/**
 * @brief OSHandleRelease for a handle that is no SHM attachment: a session
 * handle, the registration or the cleanup queue. Clears the handle on
 * success.
 */
oserr_t
GraphicsHandleHostRelease(
    _InOut_ OSHandle_t* handle);

#endif
