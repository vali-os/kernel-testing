/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * The machine behind the EGL platform tests
 * - One display service (the real display-common with the test backend of
 *   testing/graphics/display), which the real display client of Mesa reaches
 *   over a socket. Output 0 has the mode of the boards, 1920x1080 at 60 Hz,
 *   until a test gives it another one (MachineChangeMode).
 * - A model of the graphics service: jobs with request IDs, and the progress
 *   the display service reads. It refuses an attach of an image that no live
 *   graphics session imported, and one for another device, as the graphics
 *   service does.
 * - A clock. The display client reads it through vali_clock_now, which the
 *   programs wrap, and the transport of the display harness reads it instead
 *   of the host's (MachineClockGetTime). Only refreshes move it. So a test
 *   sees waits of seconds without spending them, and a slow host does not
 *   change a result.
 * - Refreshes. Each time the client waits for an event, one refresh passes: the
 *   scaler takes the pending list, jobs end, and the service gives a held
 *   present to the backend. A client that never waits sees no refresh pass,
 *   so a missing wait shows.
 * - A trace of what the client does, one letter for each step.
 */

#ifndef __EGL_WINDOW_MACHINE_H__
#define __EGL_WINDOW_MACHINE_H__

#include <stdbool.h>
#include <vali_display.h>
#include "fixture.h"
#include "mesa_transport.h"
#include "os_host.h"

#define MACHINE_WIDTH           1920U
#define MACHINE_HEIGHT          1080U
#define MACHINE_REFRESH_NS      UINT64_C(16666667)
#define MACHINE_GRAPHICS_DEVICE 5U
#define MACHINE_TRACE_LENGTH    32768U

/**
 * The letters of the trace.
 * Flush: dri_flush of the window. RenderPoint: dri2_query_render_point.
 * Wait: vali_display_read_event with a deadline ahead. Poll: with a deadline
 * that has passed. Create, Share, Import, Attach: the steps of a new buffer.
 * Apply: apply_state. Present: present_rendered. Invalidate:
 * dri_invalidate_drawable. Release: release_image. Destroy: the image of the
 * driver. Close: vali_display_close. Screen: driDestroyScreen. Spare:
 * dri_create_image, the image of the driver that no display knows. SoftwareSwap:
 * driSwapBuffers. PlainPresent: vali_display_present.
 */
enum MachineTrace {
    MachineTraceFlush = 'F',
    MachineTraceRenderPoint = 'q',
    MachineTraceWait = 'W',
    MachineTracePoll = 'p',
    MachineTraceCreate = 'C',
    MachineTraceShare = 's',
    MachineTraceImport = 'i',
    MachineTraceAttach = 'a',
    MachineTraceApply = 'A',
    MachineTracePresent = 'P',
    MachineTraceInvalidate = 'v',
    MachineTraceRelease = 'R',
    MachineTraceDestroy = 'D',
    MachineTraceClose = 'X',
    MachineTraceScreen = 'Z',
    MachineTraceSpare = 'S',
    MachineTraceSoftwareSwap = 'B',
    MachineTracePlainPresent = 'n'
};

/** Whether the scaler takes lists. */
enum MachineScaler {
    MachineScalerRuns,
    MachineScalerStopped
};

/**
 * How the display driver behaves.
 * DisplayDriverRuns: It answers.
 * DisplayDriverHangs: It answers nothing, and its worker does nothing. The
 *     calls wait in its queue. It handles them in their order once it runs
 *     again, as the one loop of the module does, and the client drops the
 *     answers, which come too late.
 * DisplayDriverGone: Its process ended. The kernel finds no receiver for a
 *     message any more, so every send fails (__AllocateMessage in
 *     kernel/ipc.c), and no event comes.
 */
enum MachineDisplayDriver {
    MachineDisplayDriverRuns,
    MachineDisplayDriverHangs,
    MachineDisplayDriverGone
};

/** Whether the Mesa build has a software driver. */
enum MachineSoftware {
    MachineSoftwareMissing,
    MachineSoftwareBuilt
};

/** What happens to the released events of the service. */
enum MachineReleases {
    MachineReleasesSent,
    /** They are kept back until MachineSendReleases. */
    MachineReleasesHeld
};

/**
 * Graphics, DisplayDriver: OS_EOK, or the error with which the driver cannot
 *                          be opened.
 * GraphicsFound: Whether a graphics driver was found since the start, also one that
 *                failed. OS_ENOENT in Graphics means that there is none.
 * Software: Whether the build has a software driver.
 * RowPixels, Rows: What putImage names more than the window has, or less when
 *                  negative. 0 for the size of the window.
 * Driver: How the display driver behaves while the display is open. Set it with
 *         MachineSetDriver.
 * HangAt: The driver starts to hang when the client sends this call, a letter
 *         of the trace. 0 for never. Cleared when it happens.
 * HangRefreshes: How long the driver hangs, in refreshes. 0 for no end.
 * FailCreateAt: The create_image with this number fails, counted from 1 since
 *               Creates was set to 0. 0 for none.
 * StallEvery: When not 0, the client's thread is held up after each present with
 *             a number that this divides, for StallRefreshes refreshes. The
 *             display goes on, so its events are there when the client goes on.
 * DropAt: The present with this number is refused by the hardware when the
 *         service gives it, counted from 1. 0 for none.
 * Client: The display that the client opened last.
 * SwitchRefreshes: How long the display takes to set the mode of an apply_state, in
 *                  refreshes. It answers after that.
 * ScalerStopRefreshes: How long a stopped scaler stays so, in refreshes. 0 for no
 *                      end.
 * JobRefreshes: How many refreshes a job takes. A job with 0 ends at once.
 * CloseAnswer: What the service answers when it learns that the session handle
 *              was closed and the session was not: OS_EBUSY while a frame
 *              waits, otherwise OS_EOK.
 * AttachStatus: OS_EOK, or the status the next attach reports.
 * Accepted, Ended: Request IDs of the graphics session.
 * EndsAt: The refresh at which the job with an ID ends (a ring).
 * Refreshes: The refreshes that passed.
 * Clock: The time in nanoseconds.
 * ClockLooks: The times the transport looked at it since the last refresh.
 * ClientWaits: The times the client waited for its own rendering.
 * WrongDraws: Draws into an image that the display still uses.
 * PresentsHeld: Presents that the service held for a running job.
 * FirstPictureBlack: 1 when the image of the last apply_state was black, 0
 *                    when it was not.
 * ScreenCreates: Calls of driCreateNewScreen3 for the V3D. Each one is a search for a
 *                graphics driver.
 * SoftwareCreates: Calls of it for the software driver.
 * EglWarnings: Warnings that EGL logged.
 * EglWarning: The texts of all of them, one in a line. The oldest ones stay when there
 *             is no more room.
 */
struct Machine {
    struct DisplayTestFixture Fixture;
    oserr_t                   Graphics;
    oserr_t                   DisplayDriver;
    bool                      GraphicsFound;
    enum MachineSoftware      Software;
    int32_t                   RowPixels;
    int32_t                   Rows;
    enum MachineDisplayDriver Driver;
    char                      HangAt;
    uint32_t                  HangRefreshes;
    uint32_t                  Creates;
    uint32_t                  FailCreateAt;
    uint32_t                  Presents;
    uint32_t                  StallEvery;
    uint32_t                  StallRefreshes;
    uint32_t                  DropAt;
    struct vali_display*      Client;
    enum MachineScaler        Scaler;
    uint32_t                  SwitchRefreshes;
    uint32_t                  ScalerStopRefreshes;
    enum MachineReleases      Releases;
    uint32_t                  JobRefreshes;
    oserr_t                   CloseAnswer;
    oserr_t                   AttachStatus;
    uint32_t                  AttachesReported;
    uint64_t                  Accepted;
    uint64_t                  Ended;
    uint64_t                  EndsAt[64];
    uint64_t                  Refreshes;
    uint64_t                  Clock;
    uint32_t                  ClockLooks;
    uint32_t                  ClientWaits;
    uint32_t                  WrongDraws;
    uint32_t                  FirstPictureBlack;
    uint32_t                  ScreenCreates;
    uint32_t                  SoftwareCreates;
    uint32_t                  EglWarnings;
    char                      EglWarning[4096];
    char                      Trace[MACHINE_TRACE_LENGTH];
    uint32_t                  TraceLength;
};

extern struct Machine g_machine;

/** @brief Starts the display service with room for 16 images, as bcm-display has. */
void
MachineStart(
    _In_ const char* suite);

/**
 * @brief As MachineStart, with a display that shows a copy of the images and cannot wait on
 * rendering, as fb-display is.
 */
void
MachineStartCopying(
    _In_ const char* suite);

/** @brief Stops the service and checks that nothing was left behind. */
void
MachineStop(void);

/**
 * @brief Gives output 0 a new list with one mode, as after another monitor was
 * plugged in. The refreshes have the rate of that mode from then on.
 */
void
MachineChangeMode(
    _In_ uint32_t width,
    _In_ uint32_t height,
    _In_ uint32_t refreshRate);

/** @brief Lets refreshes pass while the client does something else. */
void
MachineRefresh(
    _In_ uint32_t count);

/** @brief Changes how the display driver behaves. */
void
MachineSetDriver(
    _In_ enum MachineDisplayDriver driver);

/**
 * @brief Starts the graphics driver again after Graphics was set to an error:
 * it has no session and no jobs.
 */
void
MachineRestartGraphics(void);

/** @brief Sends the released events that were kept back. */
void
MachineSendReleases(void);

/** @brief The time of the machine in nanoseconds. */
uint64_t
MachineNow(void);

/** @brief Adds a letter to the trace. */
void
MachineTrace(
    _In_ enum MachineTrace step);

/** @brief Clears the trace. */
void
MachineTraceClear(void);

/** @brief Accepts a job of the graphics session. Returns its request ID. */
uint64_t
MachineSubmit(void);

/** @brief Lets refreshes pass until every accepted job has ended. */
void
MachineFinishJobs(void);

/** @brief The storage behind a shared token, or NULL when no live one has it. */
struct DisplayTestStorage*
MachineFindShared(
    _In_ const GrantToken_t* token);

/**
 * @brief Tells whether the display still uses a storage: a list that is held,
 * pending or on the screen names it, or its released event was not sent yet.
 */
bool
MachineIsShown(
    _In_ const struct DisplayTestStorage* storage);

/** @brief The CPU mapping of the image with a storage. NULL without one. */
const uint32_t*
MachinePixels(
    _In_ const struct DisplayTestStorage* storage);

/** @brief The number that the display client gave to the image with a storage. */
uint32_t
MachineImageNumber(
    _In_ const struct DisplayTestStorage* storage);

/** @brief The storage of the picture on the screen, or NULL. */
const struct DisplayTestStorage*
MachineOnScreen(void);

/** @brief Images that the display service holds for the session. */
uint32_t
MachineLiveImages(void);

#endif //!__EGL_WINDOW_MACHINE_H__
