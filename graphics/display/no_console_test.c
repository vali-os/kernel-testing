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
 * Display test without a console session
 * - One control client after another goes through the calls that a console
 *   session has a part in: showing, turning off, a failed start, a new list of
 *   modes, the end of the client and a present after it.
 * - Every answer, backend call and event is written into a trace. The expected
 *   traces were recorded with display-common as it was before it had a console
 *   session, so a difference here is a change for a system without one.
 */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "fixture.h"

#define __TRACE_BYTES 1024U

// Two clients that end while their picture is on the screen, after a first try that
// the backend refuses. See __Step for the fields of a line.
static const char g_shownAtEnd[] =
    "open:0 a0 p0 d0 none \n"
    "present-first:4 a0 p0 d0 none \n"
    "apply:0 a1 p0 d2 #1 i0 m0 \n"
    "apply-busy:10 a0 p0 d2 #1 i0 m0 \n"
    "collect:0 a0 p0 d0 #1 i0 m0 P\n"
    "present:0 a0 p1 d0 #2 i0 m0 \n"
    "old-list:3 a0 p0 d1 #2 i0 m0 P\n"
    "refused:24 a1 p0 d2 #2 i0 m0 \n"
    "stopped:24 a1 p0 d2 none R\n"
    "collect:0 a0 p0 d0 none \n"
    "again:0 a1 p0 d2 #3 i1 m1 \n"
    "end-refused:24 a1 p0 d0 #3 i1 m1 P\n"
    "end:0 a1 p0 d0 #4 off \n"
    "collect:0 a0 p0 d0 #4 off \n"
    "open:0 a0 p0 d0 #4 off \n"
    "present-first:4 a0 p0 d0 #4 off \n"
    "apply:0 a1 p0 d2 #5 i2 m0 \n"
    "apply-busy:10 a0 p0 d2 #5 i2 m0 \n"
    "collect:0 a0 p0 d0 #5 i2 m0 P\n"
    "present:0 a0 p1 d0 #6 i2 m0 \n"
    "old-list:3 a0 p0 d1 #6 i2 m0 P\n"
    "refused:24 a1 p0 d2 #6 i2 m0 \n"
    "stopped:24 a1 p0 d2 none R\n"
    "collect:0 a0 p0 d0 none \n"
    "again:0 a1 p0 d2 #7 i3 m1 \n"
    "end-refused:24 a1 p0 d0 #7 i3 m1 P\n"
    "end:0 a1 p0 d0 #8 off \n"
    "collect:0 a0 p0 d0 #8 off \n";

// Two clients that turn the output off before they end.
static const char g_offAtEnd[] =
    "open:0 a0 p0 d0 none \n"
    "present-first:4 a0 p0 d0 none \n"
    "apply:0 a1 p0 d2 #1 i0 m0 \n"
    "apply-busy:10 a0 p0 d2 #1 i0 m0 \n"
    "collect:0 a0 p0 d0 #1 i0 m0 P\n"
    "present:0 a0 p1 d0 #2 i0 m0 \n"
    "old-list:3 a0 p0 d1 #2 i0 m0 P\n"
    "refused:24 a1 p0 d2 #2 i0 m0 \n"
    "stopped:24 a1 p0 d2 none R\n"
    "collect:0 a0 p0 d0 none \n"
    "again:0 a1 p0 d2 #3 i1 m1 \n"
    "off:0 a1 p0 d0 #4 off P\n"
    "end:0 a0 p0 d0 #4 off R\n"
    "collect:0 a0 p0 d0 #4 off \n"
    "open:0 a0 p0 d0 #4 off \n"
    "present-first:4 a0 p0 d0 #4 off \n"
    "apply:0 a1 p0 d2 #5 i2 m0 \n"
    "apply-busy:10 a0 p0 d2 #5 i2 m0 \n"
    "collect:0 a0 p0 d0 #5 i2 m0 P\n"
    "present:0 a0 p1 d0 #6 i2 m0 \n"
    "old-list:3 a0 p0 d1 #6 i2 m0 P\n"
    "refused:24 a1 p0 d2 #6 i2 m0 \n"
    "stopped:24 a1 p0 d2 none R\n"
    "collect:0 a0 p0 d0 none \n"
    "again:0 a1 p0 d2 #7 i3 m1 \n"
    "off:0 a1 p0 d0 #8 off P\n"
    "end:0 a0 p0 d0 #8 off R\n"
    "collect:0 a0 p0 d0 #8 off \n";

/**
 * The trace of one run.
 * ApplyCalls, PresentCalls, DescribeCalls: The counts of the backend at the last
 *                                          step.
 */
struct __Trace {
    char     Text[__TRACE_BYTES];
    size_t   Length;
    uint32_t ApplyCalls;
    uint32_t PresentCalls;
    uint32_t DescribeCalls;
};

static void
__Write(
    _In_ struct __Trace* trace,
    _In_ const char*     format, ...)
{
    va_list arguments;
    int     written;

    va_start(arguments, format);
    written = vsnprintf(&trace->Text[trace->Length], sizeof(trace->Text) - trace->Length, format, arguments);
    va_end(arguments);
    assert(written >= 0 && (size_t)written < sizeof(trace->Text) - trace->Length);
    trace->Length += (size_t)written;
}

/**
 * @brief Writes one step: its name, its answer, the calls of Apply, Present and
 * the two describe calls since the last step, the newest list of output 0
 * (sequence, storage, mode) and the events the client got.
 */
static void
__Step(
    _In_ struct __Trace*            trace,
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct DisplayTestPeer*    peer,
    _In_ const char*                name,
    _In_ oserr_t                    status)
{
    const struct DisplayTestBackend* backend = &fixture->Backend;
    const struct DisplayTestList*    newest = DisplayTestBackendNewest(backend, 0);

    __Write(trace, "%s:%u a%u p%u d%u", name, status, backend->ApplyCalls - trace->ApplyCalls,
            backend->PresentCalls - trace->PresentCalls, backend->DescribeCalls - trace->DescribeCalls);
    trace->ApplyCalls = backend->ApplyCalls;
    trace->PresentCalls = backend->PresentCalls;
    trace->DescribeCalls = backend->DescribeCalls;
    if (newest == NULL) {
        __Write(trace, " none");
    } else if (newest->Storage == NULL) {
        __Write(trace, " #%u off", (uint32_t)newest->Sequence);
    } else {
        __Write(trace, " #%u i%u m%u", (uint32_t)newest->Sequence,
                (uint32_t)(newest->Storage - backend->Storages), newest->ModeIndex);
    }
    if (peer->Client != NULL) {
        DisplayTestPumpEvents(peer);
        __Write(trace, " %s", peer->Events.Order);
        peer->Events = (struct DisplayTestEvents) { 0 };
    }
    __Write(trace, "\n");
}

// How a client ends.
enum __EndKind {
    __EndClose,
    __EndDied
};

static oserr_t
__End(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ enum __EndKind                      kind)
{
    if (kind == __EndClose) {
        return DisplayTestClose(fixture, peer, session);
    }
    return DisplayTestCloseSessionHandle(fixture, peer);
}

/**
 * @brief One client that shows a picture, presents, meets a new list of modes,
 * switches the mode, fails a start and recovers, and ends.
 * @param offAtEnd Whether the client turned the output off before it ends.
 */
static void
__RunClient(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct __Trace*            trace,
    _In_ enum __EndKind             kind,
    _In_ bool                       offAtEnd)
{
    struct ctt_displayimagedescription description = DisplayTestDescription(32, 16);
    struct DisplayTestPeer             peer;
    struct ctt_displaysessionref       session;
    struct ctt_displayobjectref        large;
    struct ctt_displayobjectref        small;
    struct ctt_displaystate            state;
    struct sys_grant_token             token;
    uint64_t                           size;

    DisplayTestConnect(fixture, &peer);
    __Step(trace, fixture, &peer, "open",
           DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session));
    assert(DisplayTestImportSessionToken(fixture, &peer) == OS_EOK);
    large = DisplayTestMakeImage(fixture, &peer, &session, 1);
    assert(DisplayTestCreateImage(fixture, &peer, &session, 2, &description, &small, &token, &size) == OS_EOK);
    __Step(trace, fixture, &peer, "present-first", DisplayTestPresent(fixture, &peer, &session, 0, &large, 1));

    state = DisplayTestShowState(0, &large);
    state.ListNumber = fixture->Backend.Outputs[0].ListNumber;
    __Step(trace, fixture, &peer, "apply", DisplayTestApplyState(fixture, &peer, &session, 0, &state));
    __Step(trace, fixture, &peer, "apply-busy", DisplayTestApplyState(fixture, &peer, &session, 0, &state));
    DisplayTestTakeNewest(fixture, 0, 0);
    __Step(trace, fixture, &peer, "collect", DisplayServiceCollect(fixture->Service));
    __Step(trace, fixture, &peer, "present", DisplayTestPresent(fixture, &peer, &session, 0, &large, 1));
    DisplayTestTakeNewest(fixture, 0, 0);

    fixture->Backend.Outputs[0].ListNumber += 10;
    __Step(trace, fixture, &peer, "old-list", DisplayTestApplyState(fixture, &peer, &session, 0, &state));
    state = DisplayTestShowState(1, &small);
    state.ListNumber = fixture->Backend.Outputs[0].ListNumber;
    fixture->Backend.FailApply = OS_EDEVFAULT;
    __Step(trace, fixture, &peer, "refused", DisplayTestApplyState(fixture, &peer, &session, 0, &state));
    fixture->Backend.FailSwitch = OS_EDEVFAULT;
    __Step(trace, fixture, &peer, "stopped", DisplayTestApplyState(fixture, &peer, &session, 0, &state));
    __Step(trace, fixture, &peer, "collect", DisplayServiceCollect(fixture->Service));
    __Step(trace, fixture, &peer, "again", DisplayTestApplyState(fixture, &peer, &session, 0, &state));
    DisplayTestTakeNewest(fixture, 0, 0);
    if (offAtEnd) {
        state = DisplayTestOffState();
        __Step(trace, fixture, &peer, "off", DisplayTestApplyState(fixture, &peer, &session, 0, &state));
        DisplayTestTakeNewest(fixture, 0, 0);
    } else {
        fixture->Backend.FailApply = OS_EDEVFAULT;
        __Step(trace, fixture, &peer, "end-refused", __End(fixture, &peer, &session, __EndClose));
    }
    __Step(trace, fixture, &peer, "end", __End(fixture, &peer, &session, kind));
    if (!offAtEnd) {
        DisplayTestTakeNewest(fixture, 0, 0);
    }
    __Step(trace, fixture, &peer, "collect", DisplayServiceCollect(fixture->Service));
    assert(DisplayTestLiveStorages(&fixture->Backend) == 0);
    DisplayTestDisconnect(fixture, &peer);
}

static void
__TestTrace(
    _In_ enum __EndKind kind,
    _In_ bool           offAtEnd,
    _In_ const char*    expected)
{
    struct DisplayTestFixture fixture;
    struct __Trace            trace = { 0 };

    DisplayTestStart(&fixture, "no-console");
    __RunClient(&fixture, &trace, kind, offAtEnd);
    __RunClient(&fixture, &trace, kind, offAtEnd);
    if (strcmp(trace.Text, expected) != 0) {
        printf("expected:\n%sgot:\n%s", expected, trace.Text);
        fflush(stdout);
        assert(false);
    }
    DisplayTestStop(&fixture);
}

int
main(void)
{
    __TestTrace(__EndClose, false, g_shownAtEnd);
    __TestTrace(__EndDied, false, g_shownAtEnd);
    __TestTrace(__EndClose, true, g_offAtEnd);
    __TestTrace(__EndDied, true, g_offAtEnd);
    puts("display without a console: the answers, backend calls and events are those of before");
    return 0;
}
