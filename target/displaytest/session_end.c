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
 * Display board test, the session-end mode (session_end.h).
 */

#include <ddk/utils.h>
#include <stdio.h>
#include <string.h>

#include "session_end.h"

static const char* const g_caseNames[DisplaySessionEndCases] = { "exit", "crash" };

static const uint32_t g_childColors[DisplaySessionEndCases] = {
    DISPLAY_SESSION_END_EXIT_CHILD_COLOR,
    DISPLAY_SESSION_END_CRASH_CHILD_COLOR
};

const char*
DisplaySessionEndCaseName(
    _In_ enum DisplaySessionEndCase which)
{
    if (which >= DisplaySessionEndCases) {
        return "unknown";
    }
    return g_caseNames[which];
}

oserr_t
DisplaySessionEndCaseFromName(
    _In_  const char*                 name,
    _In_  size_t                      length,
    _Out_ enum DisplaySessionEndCase* whichOut)
{
    for (uint32_t i = 0; i < DisplaySessionEndCases; i++) {
        if (strlen(g_caseNames[i]) == length && strncmp(name, g_caseNames[i], length) == 0) {
            *whichOut = (enum DisplaySessionEndCase)i;
            return OS_EOK;
        }
    }
    return OS_EINVALPARAMS;
}

oserr_t
DisplaySessionEndChildArguments(
    _In_  enum DisplaySessionEndCase which,
    _Out_ char*                      buffer,
    _In_  size_t                     length)
{
    int written;

    written = snprintf(buffer, length, "--api-path %s%s %s %s", DISPLAY_SESSION_END_CHILD_API_PATH,
                       DisplaySessionEndCaseName(which), DISPLAY_SESSION_END_CHILD_OPTION,
                       DisplaySessionEndCaseName(which));
    if (written < 0 || (size_t)written >= length) {
        return OS_EBUFFER;
    }
    return OS_EOK;
}

oserr_t
DisplaySessionEndChildCase(
    _In_  const char*                 commandLine,
    _Out_ enum DisplaySessionEndCase* whichOut)
{
    const char* option = strstr(commandLine, DISPLAY_SESSION_END_CHILD_OPTION " ");
    const char* name;
    size_t      length;

    if (option == NULL) {
        return OS_ENOENT;
    }

    // The name runs to the next space or the end of the line.
    name = option + strlen(DISPLAY_SESSION_END_CHILD_OPTION " ");
    length = strcspn(name, " ");
    return DisplaySessionEndCaseFromName(name, length, whichOut);
}

oserr_t
DisplaySessionEndCheckReport(
    _In_ const char*                           mode,
    _In_ enum DisplaySessionEndCase            which,
    _In_ const struct DisplaySessionEndReport* report)
{
    const char* name = DisplaySessionEndCaseName(which);

    if (which == DisplaySessionEndExit &&
        (report->Ending != DisplaySessionEndExited || report->ExitCode != 0)) {
        ERROR("displaytest: FAIL %s case %s: the child ended with exit code %i%s, not with exit(0) "
              "after its last step", mode, name, report->ExitCode,
              report->Ending == DisplaySessionEndCrashed ? " and a crash report" : "");
        return OS_EUNKNOWN;
    }
    if (which == DisplaySessionEndCrash && report->Ending != DisplaySessionEndCrashed) {
        ERROR("displaytest: FAIL %s case %s: the child ended with exit code %i and no crash report, "
              "not with abort() after its last step", mode, name, report->ExitCode);
        return OS_EUNKNOWN;
    }
    NOTICE("displaytest: %s case %s: processd reported the end of the child: exit code %i, %s",
           mode, name, report->ExitCode, report->Ending == DisplaySessionEndCrashed ? "crashed" : "exited");
    return OS_EOK;
}

/**
 * @brief Tries open until it succeeds, while it answers OS_EBUSY, up to
 * DISPLAY_SESSION_END_OPEN_WAIT_NS from now.
 */
static oserr_t
__OpenAfterChild(
    _In_ const struct DisplaySessionEndCalls* calls,
    _In_ enum DisplaySessionEndCase           which)
{
    const char* name = DisplaySessionEndCaseName(which);
    uint64_t    start = calls->Now(calls->Context);
    uint64_t    now;
    uint32_t    tries = 0;
    oserr_t     status;

    for (;;) {
        status = calls->OpenControl(calls->Context);
        tries++;
        now = calls->Now(calls->Context);
        if (status == OS_EOK) {
            NOTICE("displaytest: session-end case %s: control session open %llu ms after the child ended "
                   "(%u tries)", name, (unsigned long long)((now - start) / 1000000U), tries);
            return OS_EOK;
        }
        if (status != OS_EBUSY) {
            ERROR("displaytest: FAIL session-end case %s: open returned %u", name, status);
            return status;
        }
        if (now - start >= DISPLAY_SESSION_END_OPEN_WAIT_NS) {
            ERROR("displaytest: FAIL session-end case %s: the control session of the child still lived %llu ms "
                  "after it ended", name, (unsigned long long)((now - start) / 1000000U));
            return OS_ETIMEOUT;
        }
        calls->Sleep(calls->Context, DISPLAY_SESSION_END_OPEN_PAUSE_NS);
    }
}

/**
 * @brief One case: the child takes control and ends, then the program must
 * get control and show its picture.
 */
static oserr_t
__RunCase(
    _In_ const struct DisplaySessionEndCalls* calls,
    _In_ enum DisplaySessionEndCase           which)
{
    struct DisplaySessionEndReport report;
    const char*                    name = DisplaySessionEndCaseName(which);
    uint64_t                       deadline;
    uuid_t                         child = UUID_INVALID;
    oserr_t                        status;

    NOTICE("displaytest: session-end case %s: starting the child", name);
    status = calls->SpawnChild(calls->Context, which, &child);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL session-end case %s: starting the child returned %u", name, status);
        return status;
    }

    // The program does not open while the child runs: an open before the
    // child's would take control from it.
    deadline = calls->Now(calls->Context) + DISPLAY_SESSION_END_CHILD_WAIT_NS;
    status = calls->WaitChildExit(calls->Context, child, deadline, &report);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL session-end case %s: no child_exited for process %u within %llu s: %u", name,
              child, (unsigned long long)(DISPLAY_SESSION_END_CHILD_WAIT_NS / 1000000000U), status);
        return status;
    }
    status = DisplaySessionEndCheckReport("session-end", which, &report);
    if (status != OS_EOK) {
        return status;
    }

    status = __OpenAfterChild(calls, which);
    if (status != OS_EOK) {
        return status;
    }
    status = calls->ShowColor(calls->Context, DISPLAY_SESSION_END_PARENT_COLOR);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL session-end case %s: showing the program's picture returned %u", name, status);
        return status;
    }
    NOTICE("displaytest: session-end case %s: passed, the program shows its picture", name);
    return OS_EOK;
}

oserr_t
DisplaySessionEndRun(
    _In_ const struct DisplaySessionEndCalls* calls)
{
    oserr_t status;

    status = __RunCase(calls, DisplaySessionEndExit);
    if (status != OS_EOK) {
        return status;
    }

    // The next child needs control, so the program gives it up, and closes
    // its handle as a client does after close.
    status = calls->CloseControl(calls->Context);
    if (status != OS_EOK) {
        ERROR("displaytest: FAIL session-end: closing the program's session returned %u", status);
        return status;
    }

    status = __RunCase(calls, DisplaySessionEndCrash);
    if (status != OS_EOK) {
        return status;
    }
    NOTICE("displaytest: PASS session-end: the control session of a child that ended by exit and by a crash "
           "went to the program");
    return OS_EOK;
}

void
DisplaySessionEndChildRun(
    _In_ const struct DisplaySessionEndCalls* calls,
    _In_ enum DisplaySessionEndCase           which)
{
    const char* name = DisplaySessionEndCaseName(which);
    oserr_t     status;

    NOTICE("displaytest-child: case %s: starting", name);
    status = calls->OpenControl(calls->Context);
    if (status != OS_EOK) {
        ERROR("displaytest-child: FAIL case %s: open returned %u", name, status);
        calls->EndProcess(calls->Context, DisplaySessionEndExited, 1);
        return;
    }
    status = calls->ShowColor(calls->Context, g_childColors[which]);
    if (status != OS_EOK) {
        ERROR("displaytest-child: FAIL case %s: showing the picture returned %u", name, status);
        calls->EndProcess(calls->Context, DisplaySessionEndExited, 1);
        return;
    }

    // No close, and the handle stays open: the end of the process is all
    // the display module learns of.
    if (which == DisplaySessionEndCrash) {
        NOTICE("displaytest-child: case %s: picture shown, ending with abort() and without close", name);
        calls->EndProcess(calls->Context, DisplaySessionEndCrashed, 0);
    } else {
        NOTICE("displaytest-child: case %s: picture shown, ending with exit(0) and without close", name);
        calls->EndProcess(calls->Context, DisplaySessionEndExited, 0);
    }
}
