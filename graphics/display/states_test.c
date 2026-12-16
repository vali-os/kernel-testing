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
 * Display states test
 * - check_state, apply_state and present, the presented and released events
 *   and when they come, repeated presents, backend failures, and images
 *   whose width or height differs from the mode.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "fixture.h"

// Frame times the test reports with the lists, in nanoseconds.
#define __FIRST_TIME 1000U
#define __SECOND_TIME 2000U
#define __THIRD_TIME 3000U

static void
__TestCheckState(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image)
{
    struct ctt_displaystate     state;
    struct ctt_displayobjectref stale = *image;

    // A good state passes and reaches nothing but the backend's tables.
    state = DisplayTestShowState(0, image);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EOK);
    state = DisplayTestOffState();
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EOK);

    state = DisplayTestShowState(0, image);
    assert(DisplayTestCheckState(fixture, peer, session, DISPLAY_TEST_OUTPUTS, &state) == OS_ENOENT);
    state.Kind = 0;
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EINVALPARAMS);
    state.Kind = 3;
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EINVALPARAMS);

    // An off state has zero in its other fields.
    state = DisplayTestOffState();
    state.Mode = 1;
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EINVALPARAMS);
    state = DisplayTestOffState();
    state.Image = *image;
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EINVALPARAMS);

    // The mode must exist, the image must be one of the session, and the
    // image must have the size of the mode.
    state = DisplayTestShowState(2, image);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_ENOENT);
    stale.Generation++;
    state = DisplayTestShowState(0, &stale);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_ENOENT);
    state = DisplayTestShowState(1, image);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EINVALPARAMS);
    fixture->Backend.FailDescribe = OS_EDEVFAULT;
    state = DisplayTestShowState(0, image);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EDEVFAULT);

    assert(fixture->Backend.ApplyCalls == 0 && fixture->Backend.PresentCalls == 0);
}

/**
 * apply_state answers when the backend has the list, presented comes when
 * the hardware took it, and released comes only for an older image once a
 * later list was taken.
 */
static void
__TestShowAndPresent(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  first,
    _In_ const struct ctt_displayobjectref*  second)
{
    struct ctt_displaystate       state = DisplayTestShowState(0, first);
    const struct DisplayTestList* newest;
    struct DisplayTestEvents*     events = &peer->Events;

    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    assert(fixture->Backend.ApplyCalls == 1);
    newest = DisplayTestBackendNewest(&fixture->Backend, 0);
    assert(newest != NULL && newest->Sequence == 1 && newest->Storage == &fixture->Backend.Storages[0]);
    assert(newest->ModeIndex == 0);

    // Nothing is presented before the hardware took the list. While it has
    // not, another list is refused, and a check still passes.
    DisplayTestPumpEvents(peer);
    assert(events->PresentedCount == 0);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EBUSY);
    assert(DisplayTestPresent(fixture, peer, session, 0, second, 1) == OS_EBUSY);
    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EOK);
    assert(fixture->Backend.ApplyCalls == 1 && fixture->Backend.PresentCalls == 0);

    assert(DisplayTestTakeNewest(fixture, 0, __FIRST_TIME) == 1);
    DisplayTestPumpEvents(peer);
    assert(events->PresentedCount == 1 && events->ReleasedCount == 0);
    assert(events->Presented[0].Output == 0 && events->Presented[0].Sequence == 1);
    assert(events->Presented[0].Time == __FIRST_TIME && DisplayTestSameImage(&events->Presented[0].Image, first));

    // A present answers once taken. The old image is not released yet: the
    // hardware may still read it until it took the new list.
    assert(DisplayTestPresent(fixture, peer, session, 0, second, 1) == OS_EOK);
    assert(fixture->Backend.PresentCalls == 1);
    newest = DisplayTestBackendNewest(&fixture->Backend, 0);
    assert(newest->Sequence == 2 && newest->Storage == &fixture->Backend.Storages[1] && newest->ModeIndex == 0);
    DisplayTestPumpEvents(peer);
    assert(events->PresentedCount == 1 && events->ReleasedCount == 0);

    assert(DisplayTestTakeNewest(fixture, 0, __SECOND_TIME) == 2);
    DisplayTestPumpEvents(peer);
    assert(events->PresentedCount == 2 && events->ReleasedCount == 1);
    assert(events->Presented[1].Sequence == 2 && events->Presented[1].Time == __SECOND_TIME);
    assert(DisplayTestSameImage(&events->Presented[1].Image, second));
    assert(DisplayTestSameImage(&events->Released[0], first));
    assert(strcmp(events->Order, "PPR") == 0);

    // A repeated present is answered and shows nothing more. Changed values
    // are refused, and so are older or zero IDs.
    assert(DisplayTestPresent(fixture, peer, session, 0, second, 1) == OS_EOK);
    assert(DisplayTestPresent(fixture, peer, session, 0, first, 1) == OS_EPROTOCOL);
    assert(DisplayTestPresent(fixture, peer, session, 1, second, 1) == OS_EPROTOCOL);
    assert(DisplayTestPresent(fixture, peer, session, 0, first, 0) == OS_EINVALPARAMS);
    assert(fixture->Backend.PresentCalls == 1);

    // Showing the image that is on the screen again releases nothing.
    assert(DisplayTestPresent(fixture, peer, session, 0, second, 2) == OS_EOK);
    assert(DisplayTestPresent(fixture, peer, session, 0, first, 1) == OS_ENOENT);
    assert(DisplayTestTakeNewest(fixture, 0, __THIRD_TIME) == 3);
    DisplayTestPumpEvents(peer);
    assert(events->PresentedCount == 3 && events->ReleasedCount == 1);

    // The first image can be shown again after its release.
    assert(DisplayTestPresent(fixture, peer, session, 0, first, 3) == OS_EOK);
    assert(DisplayTestTakeNewest(fixture, 0, __THIRD_TIME) == 4);
    DisplayTestPumpEvents(peer);
    assert(events->PresentedCount == 4 && events->ReleasedCount == 2);
    assert(DisplayTestSameImage(&events->Released[1], second));
}

static void
__TestPresentChecks(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  first)
{
    struct ctt_displayimagedescription description = DisplayTestDescription(32, 16);
    struct ctt_displayobjectref        small;
    struct ctt_displayobjectref        stale = *first;
    struct ctt_displaystate            state;
    struct sys_grant_token             token;
    uint64_t                           size;

    // Output 1 has had no list yet, so it has no mode to keep.
    assert(DisplayTestPresent(fixture, peer, session, 1, first, 10) == OS_EINVALPARAMS);
    assert(DisplayTestPresent(fixture, peer, session, DISPLAY_TEST_OUTPUTS, first, 10) == OS_ENOENT);
    stale.Generation++;
    assert(DisplayTestPresent(fixture, peer, session, 0, &stale, 10) == OS_ENOENT);

    // In the 32x16 mode a 64x32 image does not fit.
    assert(DisplayTestCreateImage(fixture, peer, session, 5, &description, &small, &token, &size) == OS_EOK);
    state = DisplayTestShowState(1, &small);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    assert(DisplayTestBackendNewest(&fixture->Backend, 0)->ModeIndex == 1);
    DisplayTestTakeNewest(fixture, 0, __FIRST_TIME);
    assert(DisplayTestPresent(fixture, peer, session, 0, first, 10) == OS_EINVALPARAMS);
    assert(DisplayTestPresent(fixture, peer, session, 0, &small, 10) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, __FIRST_TIME);

    // Off: the next taken list releases the image, and presents nothing.
    state = DisplayTestOffState();
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    assert(DisplayTestBackendNewest(&fixture->Backend, 0)->Storage == NULL);
    DisplayTestPumpEvents(peer);
    peer->Events = (struct DisplayTestEvents) { 0 };
    DisplayTestTakeNewest(fixture, 0, __SECOND_TIME);
    DisplayTestPumpEvents(peer);
    assert(peer->Events.PresentedCount == 0 && peer->Events.ReleasedCount == 1);
    assert(DisplayTestSameImage(&peer->Events.Released[0], &small));
    assert(DisplayTestPresent(fixture, peer, session, 0, &small, 11) == OS_EINVALPARAMS);
    assert(DisplayTestReleaseImage(fixture, peer, session, &small) == OS_EOK);
}

/**
 * A backend that refuses a list leaves everything as it was: no list waits,
 * no image counts a use, and the sequence has no gap.
 */
static void
__TestBackendFailures(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  first,
    _In_ const struct ctt_displayobjectref*  second)
{
    struct ctt_displaystate state = DisplayTestShowState(0, first);
    uint64_t                last = DisplayTestBackendNewest(&fixture->Backend, 0)->Sequence;
    uint32_t                errors = g_displayTestErrors;

    fixture->Backend.FailApply = OS_EDEVFAULT;
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EDEVFAULT);
    assert(g_displayTestErrors == errors + 1);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    assert(DisplayTestTakeNewest(fixture, 0, __FIRST_TIME) == last + 1);

    fixture->Backend.FailPresent = OS_EDEVFAULT;
    assert(DisplayTestPresent(fixture, peer, session, 0, second, 20) == OS_EDEVFAULT);
    assert(DisplayTestPresent(fixture, peer, session, 0, second, 20) == OS_EOK);
    assert(DisplayTestTakeNewest(fixture, 0, __FIRST_TIME) == last + 2);

    // The report of a list that does not wait changes nothing.
    errors = g_displayTestErrors;
    assert(DisplayServiceListTaken(fixture->Service, 0, last + 2, 0) == OS_ENOENT);
    assert(DisplayServiceListTaken(fixture->Service, 0, last + 9, 0) == OS_ENOENT);
    assert(DisplayServiceListTaken(fixture->Service, DISPLAY_TEST_OUTPUTS, 1, 0) == OS_ENOENT);
    assert(g_displayTestErrors == errors + 3);

    // The image that failed to show holds no use: once released, nothing of
    // it remains, while the image on the screen stays.
    state = DisplayTestOffState();
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, __SECOND_TIME);
    assert(DisplayTestReleaseImage(fixture, peer, session, first) == OS_EOK);
    assert(DisplayTestReleaseImage(fixture, peer, session, second) == OS_EOK);
    assert(DisplayTestLiveStorages(&fixture->Backend) == 0);
}

/**
 * @brief Checks that an image of a size other than the mode's is refused by
 * check_state, apply_state and present, and that nothing reaches the backend.
 * The image passes every other check, so only the size rule can refuse it.
 */
static void
__RefuseSize(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image,
    _In_ uint64_t                            requestId)
{
    struct ctt_displaystate state = DisplayTestShowState(0, image);
    uint32_t                applyCalls = fixture->Backend.ApplyCalls;
    uint32_t                presentCalls = fixture->Backend.PresentCalls;

    assert(DisplayTestCheckState(fixture, peer, session, 0, &state) == OS_EINVALPARAMS);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EINVALPARAMS);
    assert(DisplayTestPresent(fixture, peer, session, 0, image, requestId) == OS_EINVALPARAMS);
    assert(fixture->Backend.ApplyCalls == applyCalls && fixture->Backend.PresentCalls == presentCalls);
}

/**
 * Mode 0 of output 0 is 64x32. An image that differs from it in the height
 * only, or in the width only, is refused.
 */
static void
__TestSizeAgainstMode(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayimagedescription description;
    struct ctt_displayobjectref        fitting;
    struct ctt_displayobjectref        lower;
    struct ctt_displayobjectref        narrower;
    struct ctt_displaystate            state;
    struct sys_grant_token             token;
    uint64_t                           size;

    // present keeps the mode of the output, so the output shows a fitting
    // image in mode 0 first.
    fitting = DisplayTestMakeImage(fixture, peer, session, 50);
    state = DisplayTestShowState(0, &fitting);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, __FIRST_TIME);

    description = DisplayTestDescription(64, 16);
    assert(DisplayTestCreateImage(fixture, peer, session, 51, &description, &lower, &token, &size) == OS_EOK);
    description = DisplayTestDescription(32, 32);
    assert(DisplayTestCreateImage(fixture, peer, session, 52, &description, &narrower, &token, &size) == OS_EOK);
    __RefuseSize(fixture, peer, session, &lower, 30);
    __RefuseSize(fixture, peer, session, &narrower, 30);

    state = DisplayTestOffState();
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, __SECOND_TIME);
    assert(DisplayTestReleaseImage(fixture, peer, session, &fitting) == OS_EOK);
    assert(DisplayTestReleaseImage(fixture, peer, session, &lower) == OS_EOK);
    assert(DisplayTestReleaseImage(fixture, peer, session, &narrower) == OS_EOK);
    assert(DisplayTestLiveStorages(&fixture->Backend) == 0);
}

int
main(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    struct ctt_displayobjectref  first;
    struct ctt_displayobjectref  second;

    DisplayTestStart(&fixture, "states");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    first = DisplayTestMakeImage(&fixture, &peer, &session, 1);
    second = DisplayTestMakeImage(&fixture, &peer, &session, 2);
    __TestCheckState(&fixture, &peer, &session, &first);
    __TestShowAndPresent(&fixture, &peer, &session, &first, &second);
    __TestPresentChecks(&fixture, &peer, &session, &first);
    __TestBackendFailures(&fixture, &peer, &session, &first, &second);
    __TestSizeAgainstMode(&fixture, &peer, &session);
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestStop(&fixture);
    puts("display states: checks, lists, presented, released and backend failures passed");
    return 0;
}
