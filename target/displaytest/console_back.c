/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * Display board test, the console-back mode (console_back.h).
 */

#include <ddk/utils.h>
#include <string.h>

#include "console_back.h"

#define __NSEC_PER_SEC  UINT64_C(1000000000)
#define __NSEC_PER_MSEC UINT64_C(1000000)

// Each client has one image, in the first slot.
#define __SLOT 0U

// The numbers of the pictures, which are their counts of blocks.
#define __PROGRAM_PICTURE 1U
#define __CHILD_PICTURE   2U

// The number of the first and of the last line that the client of a picture writes.
#define __FIRST_LINE(picture) (((picture) - 1U) * DISPLAY_CONSOLE_BACK_LINES + 1U)
#define __LAST_LINE(picture)  ((picture) * DISPLAY_CONSOLE_BACK_LINES)

/** One step. Name says in the FAIL line what failed. */
struct __Step {
    const char* Name;
    oserr_t     (*Run)(const struct DisplayConsoleBackCalls* calls);
};

bool
DisplayConsoleBackIsChild(
    _In_ const char* commandLine)
{
    return strstr(commandLine, DISPLAY_CONSOLE_BACK_CHILD_OPTION) != NULL;
}

/////////////////////////////////////////////////////////////////////////////
// The steps of both clients.

static oserr_t
__ReadMode(
    _In_  const struct DisplayConsoleBackCalls* calls,
    _In_  uint32_t                              index,
    _Out_ struct DisplayModesMode*              modeOut)
{
    oserr_t status = calls->Modes.ReadMode(calls->Modes.Context, index, modeOut);

    if (status != OS_EOK) {
        ERROR("displaytest: console-back: get_mode answered %u for mode %u", status, index);
    }
    return status;
}

/**
 * @brief Makes an image for the first mode of another size than the console's. A mode whose
 * image cannot be made is passed over. When none is left the image is for mode 0.
 */
static oserr_t
__MakeImage(
    _In_  const struct DisplayConsoleBackCalls* calls,
    _In_  uint32_t                              modeCount,
    _Out_ uint32_t*                             indexOut,
    _Out_ struct DisplayModesMode*              modeOut,
    _Out_ struct DisplayModesImage*             imageOut)
{
    const struct DisplayModesCalls* modes = &calls->Modes;
    oserr_t                         status;

    for (uint32_t i = 0; i < modeCount; i++) {
        status = __ReadMode(calls, i, modeOut);
        if (status != OS_EOK) {
            return status;
        }
        if (modeOut->Width == DISPLAY_CONSOLE_BACK_WIDTH && modeOut->Height == DISPLAY_CONSOLE_BACK_HEIGHT) {
            continue;
        }
        status = modes->MakeImage(modes->Context, __SLOT, modeOut->Width, modeOut->Height, imageOut);
        if (status == OS_EOK) {
            *indexOut = i;
            return OS_EOK;
        }
        WARNING("displaytest: console-back: mode %u: %ux%u is passed over, its image could not be made: %u",
                i, modeOut->Width, modeOut->Height, status);
    }

    WARNING("displaytest: console-back: no usable mode of another size than %ux%u, mode 0 is shown",
            DISPLAY_CONSOLE_BACK_WIDTH, DISPLAY_CONSOLE_BACK_HEIGHT);
    *indexOut = 0U;
    status = __ReadMode(calls, 0U, modeOut);
    if (status != OS_EOK) {
        return status;
    }
    status = modes->MakeImage(modes->Context, __SLOT, modeOut->Width, modeOut->Height, imageOut);
    if (status != OS_EOK) {
        ERROR("displaytest: console-back: the image of mode 0 could not be made: %u", status);
    }
    return status;
}

// Opens a control session, shows a picture and waits until it is on the screen.
static oserr_t
__ShowPicture(
    _In_ const struct DisplayConsoleBackCalls* calls,
    _In_ uint32_t                              picture)
{
    const struct DisplayModesCalls* modes = &calls->Modes;
    struct DisplayModesMode         mode = { 0 };
    struct DisplayModesImage        image = { 0 };
    uint32_t                        modeCount = 0;
    uint32_t                        index = 0;
    uint64_t                        sentAt;
    oserr_t                         status;

    status = calls->Open(calls->Context, &modeCount);
    if (status != OS_EOK) {
        ERROR("displaytest: console-back: opening the control session for picture %u failed: %u", picture, status);
        return status;
    }
    status = __MakeImage(calls, modeCount, &index, &mode, &image);
    if (status != OS_EOK) {
        return status;
    }
    DisplayModesPaint(&image, picture);

    sentAt = modes->Now(modes->Context);
    status = modes->Apply(modes->Context, __SLOT, index, mode.RefreshMillihertz);
    if (status != OS_EOK) {
        ERROR("displaytest: console-back: apply_state of picture %u answered %u", picture, status);
        return status;
    }
    status = modes->WaitShown(modes->Context, __SLOT);
    if (status != OS_EOK) {
        ERROR("displaytest: console-back: no presented event for picture %u: %u", picture, status);
        return status;
    }
    NOTICE("displaytest: console-back: picture %u shown in mode %u, %ux%u @ %u mHz, after %llu ms", picture, index,
           mode.Width, mode.Height, mode.RefreshMillihertz,
           (unsigned long long)((modes->Now(modes->Context) - sentAt) / __NSEC_PER_MSEC));
    return OS_EOK;
}

/**
 * @brief Holds the picture that is on the screen, and writes the numbered lines of its
 * client in the middle of that time. syslogd has long stopped drawing by then. Lines
 * written right after the switch could still get into the frame that was on the screen
 * before.
 */
static void
__HoldPicture(
    _In_ const struct DisplayConsoleBackCalls* calls,
    _In_ uint32_t                              picture)
{
    const struct DisplayModesCalls* modes = &calls->Modes;

    modes->Sleep(modes->Context, DISPLAY_CONSOLE_BACK_HOLD_NS / 2U);
    for (uint32_t line = __FIRST_LINE(picture); line <= __LAST_LINE(picture); line++) {
        DEBUG("displaytest: console-back: line %u, written while picture %u is on the screen", line, picture);
    }
    modes->Sleep(modes->Context, DISPLAY_CONSOLE_BACK_HOLD_NS / 2U);
}

/////////////////////////////////////////////////////////////////////////////
// The program.

// Says that the log should be back with the lines of a client, and leaves it there.
static void
__LeaveLogOnScreen(
    _In_ const struct DisplayConsoleBackCalls* calls,
    _In_ uint32_t                              picture)
{
    DEBUG("displaytest: console-back: the log should be BACK on the screen now with the lines %u to %u, for %llu s",
          __FIRST_LINE(picture), __LAST_LINE(picture),
          (unsigned long long)(DISPLAY_CONSOLE_BACK_LOG_NS / __NSEC_PER_SEC));
    calls->Modes.Sleep(calls->Modes.Context, DISPLAY_CONSOLE_BACK_LOG_NS);
}

static oserr_t
__WaitBeforeClient(
    _In_ const struct DisplayConsoleBackCalls* calls)
{
    DEBUG("displaytest: console-back: the log should be on the screen now, for %llu s, "
          "no client has opened the display",
          (unsigned long long)(DISPLAY_CONSOLE_BACK_LOG_NS / __NSEC_PER_SEC));
    calls->Modes.Sleep(calls->Modes.Context, DISPLAY_CONSOLE_BACK_LOG_NS);
    return OS_EOK;
}

static oserr_t
__ShowOwnPicture(
    _In_ const struct DisplayConsoleBackCalls* calls)
{
    return __ShowPicture(calls, __PROGRAM_PICTURE);
}

static oserr_t
__HoldOwnPicture(
    _In_ const struct DisplayConsoleBackCalls* calls)
{
    __HoldPicture(calls, __PROGRAM_PICTURE);
    return OS_EOK;
}

static oserr_t
__CloseSession(
    _In_ const struct DisplayConsoleBackCalls* calls)
{
    oserr_t status;

    // The image needs the session for its release, so it goes first. Its picture stays on
    // the screen until the session ends. The mapping must be gone before the child makes an
    // image, as the memory is only free then.
    calls->Modes.DropImage(calls->Modes.Context, __SLOT);
    status = calls->Close(calls->Context);
    if (status != OS_EOK) {
        ERROR("displaytest: console-back: closing the control session failed: %u", status);
        return status;
    }
    __LeaveLogOnScreen(calls, __PROGRAM_PICTURE);
    return OS_EOK;
}

/**
 * @brief Checks that the child ended by a crash, and not before it can have held its
 * picture. A child that crashes earlier has the same report as one that ran all its steps.
 * @param lifetime The time from before the start of the child to its report.
 */
static oserr_t
__CheckChildEnd(
    _In_ const struct DisplaySessionEndReport* report,
    _In_ uint64_t                              lifetime)
{
    if (report->Ending != DisplaySessionEndCrashed) {
        ERROR("displaytest: console-back: the child ended with exit code %i and no crash report", report->ExitCode);
        return OS_EUNKNOWN;
    }
    if (lifetime < DISPLAY_CONSOLE_BACK_HOLD_NS) {
        ERROR("displaytest: console-back: the child crashed after %llu ms, before it can have held its picture",
              (unsigned long long)(lifetime / __NSEC_PER_MSEC));
        return OS_EUNKNOWN;
    }
    NOTICE("displaytest: console-back: processd reported the crash of the child, exit code %i", report->ExitCode);
    return OS_EOK;
}

static oserr_t
__RunDyingClient(
    _In_ const struct DisplayConsoleBackCalls* calls)
{
    const struct DisplayModesCalls* modes = &calls->Modes;
    struct DisplaySessionEndReport  report = { 0 };
    uuid_t                          child = UUID_INVALID;
    uint64_t                        startedAt;
    oserr_t                         status;

    startedAt = modes->Now(modes->Context);
    status = calls->SpawnChild(calls->Context, &child);
    if (status != OS_EOK) {
        ERROR("displaytest: console-back: starting the child failed: %u", status);
        return status;
    }
    status = calls->WaitChildExit(calls->Context, child, startedAt + DISPLAY_CONSOLE_BACK_CHILD_WAIT_NS, &report);
    if (status != OS_EOK) {
        ERROR("displaytest: console-back: no child_exited for process %u within %llu s: %u", child,
              (unsigned long long)(DISPLAY_CONSOLE_BACK_CHILD_WAIT_NS / __NSEC_PER_SEC), status);
        return status;
    }
    status = __CheckChildEnd(&report, modes->Now(modes->Context) - startedAt);
    if (status != OS_EOK) {
        return status;
    }
    __LeaveLogOnScreen(calls, __CHILD_PICTURE);
    return OS_EOK;
}

oserr_t
DisplayConsoleBackRun(
    _In_ const struct DisplayConsoleBackCalls* calls)
{
    static const struct __Step steps[] = {
        { "console before any client", __WaitBeforeClient },
        { "picture in another mode", __ShowOwnPicture },
        { "lines while the picture is shown", __HoldOwnPicture },
        { "close the session", __CloseSession },
        { "client that dies", __RunDyingClient }
    };
    oserr_t status;

    for (uint32_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        status = steps[i].Run(calls);
        if (status != OS_EOK) {
            ERROR("displaytest: FAIL console-back: step %u (%s) failed: %u", i + 1U, steps[i].Name, status);
            return status;
        }
    }
    DEBUG("displaytest: PASS console-back: the steps of the test went as expected, the screen and the lines of "
          "syslogd are the check for the console itself");
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The child.

void
DisplayConsoleBackChildRun(
    _In_ const struct DisplayConsoleBackCalls* calls)
{
    oserr_t status;

    NOTICE("displaytest-child: console-back: starting");
    status = __ShowPicture(calls, __CHILD_PICTURE);
    if (status != OS_EOK) {
        ERROR("displaytest-child: FAIL console-back: showing the picture failed: %u", status);
        calls->EndProcess(calls->Context, DisplaySessionEndExited, 1);
        return;
    }
    __HoldPicture(calls, __CHILD_PICTURE);

    // No release and no close. The end of the process is all the display module learns of.
    NOTICE("displaytest-child: console-back: ending with abort() and without close, picture %u is on the screen",
           __CHILD_PICTURE);
    calls->EndProcess(calls->Context, DisplaySessionEndCrashed, 0);
}
