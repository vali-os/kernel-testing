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
 * Display lifetime test
 * - Images on the screen while the client releases them, closes its session
 *   or goes away. Their storage must stay until the hardware took a later
 *   list, and then be freed exactly once. The outputs of a control session
 *   are turned off when it ends, also when that first fails.
 * - The fixture checks at the end that no storage was freed while the
 *   hardware model could read it.
 */

#include <assert.h>
#include <stdio.h>
#include "fixture.h"

/**
 * @brief Shows an image on output 0 and lets the hardware take the list.
 */
static void
__Show(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image)
{
    struct ctt_displaystate state = DisplayTestShowState(0, image);

    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, 0);
}

static void
__TestReleaseOnScreen(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    struct ctt_displayobjectref  first;
    struct ctt_displayobjectref  second;
    struct DisplayTestStorage*   storage;

    DisplayTestConnect(fixture, &peer);
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    first = DisplayTestMakeImage(fixture, &peer, &session, 1);
    second = DisplayTestMakeImage(fixture, &peer, &session, 2);
    storage = &fixture->Backend.Storages[fixture->Backend.StorageCount - 2];
    __Show(fixture, &peer, &session, &first);

    // The reference goes at once, the storage stays while it is shown.
    assert(DisplayTestReleaseImage(fixture, &peer, &session, &first) == OS_EOK);
    assert(DisplayTestReleaseImage(fixture, &peer, &session, &first) == OS_ENOENT);
    assert(storage->State == DisplayTestStorageLive && storage->DestroyCalls == 0);

    // A present of another image does not free it either. Only the taken
    // list does, and a released image gets no event.
    assert(DisplayTestPresent(fixture, &peer, &session, 0, &second, 1) == OS_EOK);
    assert(storage->State == DisplayTestStorageLive);
    DisplayTestTakeNewest(fixture, 0, 0);
    assert(storage->State == DisplayTestStorageFreed && storage->DestroyCalls == 1);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.ReleasedCount == 0);

    // A storage that the backend fails to free after the list was taken is
    // freed by collect.
    assert(DisplayTestReleaseImage(fixture, &peer, &session, &second) == OS_EOK);
    storage = &fixture->Backend.Storages[fixture->Backend.StorageCount - 1];
    first = DisplayTestMakeImage(fixture, &peer, &session, 3);
    fixture->Backend.FailDestroy = OS_EDEVFAULT;
    assert(DisplayTestPresent(fixture, &peer, &session, 0, &first, 2) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, 0);
    assert(storage->State == DisplayTestStorageLive && storage->DestroyCalls == 1);
    assert(DisplayServiceCollect(fixture->Service) == OS_EOK);
    assert(storage->State == DisplayTestStorageFreed && storage->DestroyCalls == 2);

    assert(DisplayTestClose(fixture, &peer, &session) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, 0);
    DisplayTestDisconnect(fixture, &peer);
    assert(DisplayTestLiveStorages(&fixture->Backend) == 0);
}

/**
 * Closing the control session turns its output off. The images stay until
 * the hardware took that list, also an image that was given to the hardware
 * and not taken yet.
 */
static void
__TestCloseOnScreen(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer        peer;
    struct ctt_displaysessionref  session;
    struct ctt_displaysessionref  closed;
    struct ctt_displayobjectref   first;
    struct ctt_displayobjectref   second;
    const struct DisplayTestList* newest;
    uint32_t                      storage;
    uint32_t                      applyCalls;

    DisplayTestConnect(fixture, &peer);
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    first = DisplayTestMakeImage(fixture, &peer, &session, 1);
    second = DisplayTestMakeImage(fixture, &peer, &session, 2);
    storage = fixture->Backend.StorageCount - 2;
    __Show(fixture, &peer, &session, &first);
    assert(DisplayTestPresent(fixture, &peer, &session, 0, &second, 1) == OS_EOK);

    applyCalls = fixture->Backend.ApplyCalls;
    closed = session;
    assert(DisplayTestClose(fixture, &peer, &session) == OS_EOK);
    assert(fixture->Backend.ApplyCalls == applyCalls + 1);
    newest = DisplayTestBackendNewest(&fixture->Backend, 0);
    assert(newest->Storage == NULL);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageLive);
    assert(fixture->Backend.Storages[storage + 1].State == DisplayTestStorageLive);
    assert(DisplayTestClose(fixture, &peer, &closed) == OS_ENOENT);

    // The hardware takes the off list: both images are freed, and the
    // client that closed gets no event.
    DisplayTestTakeNewest(fixture, 0, 0);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageFreed);
    assert(fixture->Backend.Storages[storage + 1].State == DisplayTestStorageFreed);
    DisplayTestPumpEvents(&peer);
    assert(peer.Events.ReleasedCount == 0 && peer.Events.PresentedCount == 1);
    DisplayTestDisconnect(fixture, &peer);
}

/**
 * A client that goes away while its image is on the screen. A new control
 * session can open at once, and its first list waits for the off list.
 */
static void
__TestDisconnectOnScreen(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer       peer;
    struct DisplayTestPeer       next;
    struct ctt_displaysessionref session;
    struct ctt_displaysessionref nextSession;
    struct ctt_displayobjectref  image;
    struct ctt_displayobjectref  nextImage;
    struct ctt_displaystate      state;
    uint32_t                     storage;

    DisplayTestConnect(fixture, &peer);
    DisplayTestConnect(fixture, &next);
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    image = DisplayTestMakeImage(fixture, &peer, &session, 1);
    storage = fixture->Backend.StorageCount - 1;
    __Show(fixture, &peer, &session, &image);

    DisplayTestDisconnect(fixture, &peer);
    assert(DisplayTestBackendNewest(&fixture->Backend, 0)->Storage == NULL);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageLive);

    assert(DisplayTestOpen(fixture, &next, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &nextSession) == OS_EOK);
    nextImage = DisplayTestMakeImage(fixture, &next, &nextSession, 1);
    state = DisplayTestShowState(0, &nextImage);
    assert(DisplayTestApplyState(fixture, &next, &nextSession, 0, &state) == OS_EBUSY);
    DisplayTestTakeNewest(fixture, 0, 0);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageFreed);
    assert(fixture->Backend.Storages[storage].DestroyCalls == 1);
    assert(DisplayTestApplyState(fixture, &next, &nextSession, 0, &state) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, 0);

    // The new session's image was not affected by the old one's end.
    DisplayTestPumpEvents(&next);
    assert(next.Events.PresentedCount == 1 && next.Events.ReleasedCount == 0);
    assert(DisplayTestClose(fixture, &next, &nextSession) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, 0);
    DisplayTestDisconnect(fixture, &next);
    assert(DisplayTestLiveStorages(&fixture->Backend) == 0);
}

/**
 * The output cannot be turned off. The session stays closing: only close
 * works, control stays taken, and the images stay held. A second close and
 * collect after a disconnect both finish it.
 */
static void
__TestTurnOffFails(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer       peer;
    struct DisplayTestPeer       other;
    struct ctt_displaysessionref session;
    struct ctt_displaysessionref again;
    struct ctt_displaysessionref otherSession;
    struct ctt_displayobjectref  image;
    struct ctt_displayoutputinfo output;
    uint32_t                     storage;

    DisplayTestConnect(fixture, &peer);
    DisplayTestConnect(fixture, &other);
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    image = DisplayTestMakeImage(fixture, &peer, &session, 1);
    storage = fixture->Backend.StorageCount - 1;
    __Show(fixture, &peer, &session, &image);

    fixture->Backend.FailApply = OS_EDEVFAULT;
    assert(DisplayTestClose(fixture, &peer, &session) == OS_EDEVFAULT);
    assert(DisplayTestGetOutput(fixture, &peer, &session, 0, &output) == OS_EBUSY);
    assert(DisplayTestPresent(fixture, &peer, &session, 0, &image, 1) == OS_EBUSY);
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &again) == OS_EBUSY);
    assert(DisplayTestOpen(fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &otherSession) == OS_EBUSY);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageLive);

    assert(DisplayTestClose(fixture, &peer, &session) == OS_EOK);
    assert(DisplayTestBackendNewest(&fixture->Backend, 0)->Storage == NULL);
    DisplayTestTakeNewest(fixture, 0, 0);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageFreed);

    // The same through a disconnect, which collect finishes.
    assert(DisplayTestOpen(fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &otherSession) == OS_EOK);
    image = DisplayTestMakeImage(fixture, &other, &otherSession, 1);
    storage = fixture->Backend.StorageCount - 1;
    __Show(fixture, &other, &otherSession, &image);
    fixture->Backend.FailApply = OS_EDEVFAULT;
    DisplayTestDisconnect(fixture, &other);
    assert(DisplayTestBackendNewest(&fixture->Backend, 0)->Storage != NULL);
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &again) == OS_EBUSY);
    assert(DisplayServiceCollect(fixture->Service) == OS_EOK);
    assert(DisplayTestBackendNewest(&fixture->Backend, 0)->Storage == NULL);
    DisplayTestTakeNewest(fixture, 0, 0);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageFreed);
    assert(fixture->Backend.Storages[storage].DestroyCalls == 1);
    DisplayTestDisconnect(fixture, &peer);
}

/**
 * A session whose images scanout still reads keeps its slot. The next
 * session gets the slot only after the storage is freed, with another
 * generation.
 */
static void
__TestDrainingSlot(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer       peers[DISPLAY_TEST_SESSIONS + 1];
    struct ctt_displaysessionref sessions[DISPLAY_TEST_SESSIONS + 1];
    struct ctt_displayobjectref  image;
    uint32_t                     i;

    for (i = 0; i < DISPLAY_TEST_SESSIONS + 1; i++) {
        DisplayTestConnect(fixture, &peers[i]);
    }
    assert(DisplayTestOpen(fixture, &peers[0], DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &sessions[0]) == OS_EOK);
    for (i = 1; i < DISPLAY_TEST_SESSIONS; i++) {
        assert(DisplayTestOpen(fixture, &peers[i], DISPLAY_COMMON_VERSION, 0, &sessions[i]) == OS_EOK);
    }
    image = DisplayTestMakeImage(fixture, &peers[0], &sessions[0], 1);
    __Show(fixture, &peers[0], &sessions[0], &image);
    assert(DisplayTestClose(fixture, &peers[0], &sessions[0]) == OS_EOK);

    assert(DisplayTestOpen(fixture, &peers[DISPLAY_TEST_SESSIONS], DISPLAY_COMMON_VERSION, 0,
                           &sessions[DISPLAY_TEST_SESSIONS]) == OS_EBUSY);
    DisplayTestTakeNewest(fixture, 0, 0);
    assert(DisplayTestOpen(fixture, &peers[DISPLAY_TEST_SESSIONS], DISPLAY_COMMON_VERSION, 0,
                           &sessions[DISPLAY_TEST_SESSIONS]) == OS_EOK);
    assert(sessions[DISPLAY_TEST_SESSIONS].Slot == sessions[0].Slot);
    assert(sessions[DISPLAY_TEST_SESSIONS].Generation != sessions[0].Generation);

    for (i = 0; i < DISPLAY_TEST_SESSIONS + 1; i++) {
        DisplayTestDisconnect(fixture, &peers[i]);
    }
}

/**
 * The client releases an image while the list that shows it is not taken
 * yet. When the hardware takes that list, no presented event names the
 * released reference, and the storage stays until a later list is taken.
 */
static void
__TestReleaseWhilePending(
    _In_ struct DisplayTestFixture* fixture)
{
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    struct ctt_displayobjectref  first;
    struct ctt_displayobjectref  second;
    struct ctt_displaystate      state;
    struct DisplayTestStorage*   storage;
    uint32_t                     i;

    DisplayTestConnect(fixture, &peer);
    assert(DisplayTestOpen(fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    first = DisplayTestMakeImage(fixture, &peer, &session, 1);
    second = DisplayTestMakeImage(fixture, &peer, &session, 2);
    storage = &fixture->Backend.Storages[fixture->Backend.StorageCount - 1];
    __Show(fixture, &peer, &session, &first);
    DisplayTestPumpEvents(&peer);
    peer.Events = (struct DisplayTestEvents) { 0 };

    assert(DisplayTestPresent(fixture, &peer, &session, 0, &second, 1) == OS_EOK);
    assert(DisplayTestReleaseImage(fixture, &peer, &session, &second) == OS_EOK);
    DisplayTestTakeNewest(fixture, 0, 0);
    DisplayTestPumpEvents(&peer);
    for (i = 0; i < peer.Events.PresentedCount; i++) {
        assert(!DisplayTestSameImage(&peer.Events.Presented[i].Image, &second));
    }
    assert(peer.Events.PresentedCount == 0);
    assert(storage->State == DisplayTestStorageLive);

    // A later list frees it, exactly once.
    state = DisplayTestOffState();
    assert(DisplayTestApplyState(fixture, &peer, &session, 0, &state) == OS_EOK);
    assert(storage->State == DisplayTestStorageLive);
    DisplayTestTakeNewest(fixture, 0, 0);
    assert(storage->State == DisplayTestStorageFreed && storage->DestroyCalls == 1);

    assert(DisplayTestClose(fixture, &peer, &session) == OS_EOK);
    DisplayTestDisconnect(fixture, &peer);
    assert(DisplayTestLiveStorages(&fixture->Backend) == 0);
}

/**
 * The service is freed only when scanout no longer reads any image.
 */
static void
__TestDestroyOnScreen(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    struct ctt_displayobjectref  image;

    DisplayTestStart(&fixture, "destroy");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    image = DisplayTestMakeImage(&fixture, &peer, &session, 1);
    __Show(&fixture, &peer, &session, &image);
    DisplayTestDisconnect(&fixture, &peer);
    assert(DisplayServiceDestroy(fixture.Service) == OS_EBUSY);
    assert(DisplayTestLiveStorages(&fixture.Backend) == 1);

    // The stop of the fixture takes the off list, and destroys the service.
    DisplayTestStop(&fixture);
}

int
main(void)
{
    struct DisplayTestFixture fixture;

    DisplayTestStart(&fixture, "lifetime");
    __TestReleaseOnScreen(&fixture);
    __TestCloseOnScreen(&fixture);
    __TestDisconnectOnScreen(&fixture);
    __TestTurnOffFails(&fixture);
    __TestDrainingSlot(&fixture);
    __TestReleaseWhilePending(&fixture);
    DisplayTestStop(&fixture);
    __TestDestroyOnScreen();
    puts("display lifetime: release, close, disconnect and turning outputs off passed");
    return 0;
}
