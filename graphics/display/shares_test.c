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
 * Display shares test
 * - share_image: the shared token (receiver Any, read and write, the whole
 *   storage, not the client's token), one token per image, the sessions and
 *   images that may ask, and backend failures.
 * - The revoke of the shared token: at release_image, also while scanout
 *   still reads the image, at close and at disconnect, before the storage is
 *   freed, and again from collect when it failed.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "fixture.h"

static bool
__SameWireToken(
    _In_ const struct sys_grant_token* left,
    _In_ const struct sys_grant_token* right)
{
    return left->version == right->version && left->export_id == right->export_id &&
        left->resource_type == right->resource_type && left->data0 == right->data0 &&
        left->data1 == right->data1 && left->target_id == right->target_id &&
        left->scope == right->scope && left->target_type == right->target_type &&
        left->flags == right->flags && left->secret0 == right->secret0 &&
        left->secret1 == right->secret1 && left->secret2 == right->secret2 &&
        left->secret3 == right->secret3;
}

static bool
__EmptyWireToken(
    _In_ const struct sys_grant_token* token)
{
    struct sys_grant_token empty = { 0 };

    return __SameWireToken(token, &empty);
}

/** The test storage of an image: the backend makes them in order. */
static struct DisplayTestStorage*
__NewestStorage(
    _In_ struct DisplayTestFixture* fixture)
{
    assert(fixture->Backend.StorageCount != 0);
    return &fixture->Backend.Storages[fixture->Backend.StorageCount - 1];
}

/** Creates an image and returns its client token too. */
static struct ctt_displayobjectref
__MakeImage(
    _In_  struct DisplayTestFixture*          fixture,
    _In_  struct DisplayTestPeer*             peer,
    _In_  const struct ctt_displaysessionref* session,
    _In_  uint64_t                            creationId,
    _Out_ struct sys_grant_token*             clientTokenOut)
{
    struct ctt_displayimagedescription description = DisplayTestDescription(64, 32);
    struct ctt_displayobjectref        image;
    uint64_t                           size;

    assert(DisplayTestCreateImage(fixture, peer, session, creationId, &description, &image, clientTokenOut,
        &size) == OS_EOK);
    return image;
}

static void
__TestShare(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayobjectref image;
    struct DisplayTestStorage*  storage;
    struct sys_grant_token      clientToken;
    struct sys_grant_token      token;
    struct sys_grant_token      again;

    image = __MakeImage(fixture, peer, session, 1, &clientToken);
    storage = __NewestStorage(fixture);

    // A second token for the whole storage, read and write, for any receiver,
    // and not the client's token.
    assert(DisplayTestShareImage(fixture, peer, session, &image, &token) == OS_EOK);
    assert(storage->ShareCalls == 1 && storage->Share == DisplayTestShared);
    assert(token.export_id == storage->SharedToken.ExportGlobalHandleID);
    assert(token.export_id != clientToken.export_id);
    assert(token.target_type == GrantTokenTargetTypeAny && token.target_id == 0);
    assert(token.scope == (GrantTokenScopeRead | GrantTokenScopeWrite));
    assert(token.resource_type == GrantTokenResourceTypeSHM && token.data1 == storage->Size);

    // One token per image. A repeat gets the same one and makes nothing new.
    assert(DisplayTestShareImage(fixture, peer, session, &image, &again) == OS_EOK);
    assert(__SameWireToken(&token, &again) && storage->ShareCalls == 1);

    // release_image revokes it before the storage is freed.
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_EOK);
    assert(storage->UnshareCalls == 1 && storage->Share == DisplayTestNotShared);
    assert(storage->State == DisplayTestStorageFreed && storage->FreedWhileShared == 0);
    assert(DisplayTestShareImage(fixture, peer, session, &image, &again) == OS_ENOENT);
    assert(__EmptyWireToken(&again));

    // An image that was never shared needs no revoke.
    image = __MakeImage(fixture, peer, session, 2, &clientToken);
    storage = __NewestStorage(fixture);
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_EOK);
    assert(storage->UnshareCalls == 0 && storage->State == DisplayTestStorageFreed);
}

static void
__TestRefusals(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ struct DisplayTestPeer*             reader,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displaysessionref readOnly;
    struct ctt_displayobjectref  image;
    struct ctt_displayobjectref  stale;
    struct sys_grant_token       clientToken;
    struct sys_grant_token       token;
    uint32_t                     shareCalls;

    image = __MakeImage(fixture, peer, session, 10, &clientToken);
    shareCalls = __NewestStorage(fixture)->ShareCalls;

    // A read-only session may not share, and a reference with another
    // generation or type names no image.
    assert(DisplayTestOpen(fixture, reader, DISPLAY_COMMON_VERSION, 0, &readOnly) == OS_EOK);
    assert(DisplayTestShareImage(fixture, reader, &readOnly, &image, &token) == OS_EPERMISSIONS);
    assert(__EmptyWireToken(&token));
    stale = image;
    stale.Generation++;
    assert(DisplayTestShareImage(fixture, peer, session, &stale, &token) == OS_ENOENT);
    stale = image;
    stale.Type = 2;
    assert(DisplayTestShareImage(fixture, peer, session, &stale, &token) == OS_ENOENT);
    assert(__EmptyWireToken(&token) && __NewestStorage(fixture)->ShareCalls == shareCalls);
    assert(DisplayTestClose(fixture, reader, &readOnly) == OS_EOK);
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_EOK);
}

static void
__TestBackendFailures(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayobjectref image;
    struct DisplayTestStorage*  storage;
    struct sys_grant_token      clientToken;
    struct sys_grant_token      token;
    uint32_t                    errors;

    // A failed share leaves nothing behind, and the next one works.
    image = __MakeImage(fixture, peer, session, 20, &clientToken);
    storage = __NewestStorage(fixture);
    errors = g_displayTestErrors;
    fixture->Backend.FailShare = OS_EOOM;
    assert(DisplayTestShareImage(fixture, peer, session, &image, &token) == OS_EOOM);
    assert(__EmptyWireToken(&token) && g_displayTestErrors == errors + 1);
    assert(storage->Share == DisplayTestNotShared);
    assert(DisplayTestShareImage(fixture, peer, session, &image, &token) == OS_EOK);
    assert(storage->ShareCalls == 2);

    // A failed revoke keeps the token and the storage. The reference is gone
    // at once, and collect revokes the token and then frees the storage.
    fixture->Backend.FailUnshare = OS_EDEVFAULT;
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_EOK);
    assert(storage->Share == DisplayTestShared && storage->State == DisplayTestStorageLive);
    assert(storage->DestroyCalls == 0);
    assert(DisplayServiceCollect(fixture->Service) == OS_EOK);
    assert(storage->UnshareCalls == 2 && storage->Share == DisplayTestNotShared);
    assert(storage->State == DisplayTestStorageFreed && storage->FreedWhileShared == 0);
}

/**
 * The image is on the screen when it is released: the shared token goes at
 * once, the storage only after the hardware took a later list.
 */
static void
__TestReleaseWhileShown(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayobjectref image;
    struct ctt_displayobjectref next;
    struct ctt_displaystate     state;
    struct DisplayTestStorage*  storage;
    struct DisplayTestStorage*  nextStorage;
    struct sys_grant_token      clientToken;
    struct sys_grant_token      token;

    image = __MakeImage(fixture, peer, session, 30, &clientToken);
    storage = __NewestStorage(fixture);
    next = __MakeImage(fixture, peer, session, 31, &clientToken);
    nextStorage = __NewestStorage(fixture);
    state = DisplayTestShowState(0, &image);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(fixture, 0, 1000);
    assert(DisplayTestShareImage(fixture, peer, session, &image, &token) == OS_EOK);

    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_EOK);
    assert(storage->Share == DisplayTestNotShared && storage->State == DisplayTestStorageLive);

    // A revoke that fails while the image is shown is retried by collect,
    // also before scanout lets go of the image.
    assert(DisplayTestShareImage(fixture, peer, session, &next, &token) == OS_EOK);
    state = DisplayTestShowState(0, &next);
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(fixture, 0, 2000);
    assert(storage->State == DisplayTestStorageFreed);
    fixture->Backend.FailUnshare = OS_EDEVFAULT;
    assert(DisplayTestReleaseImage(fixture, peer, session, &next) == OS_EOK);
    assert(nextStorage->Share == DisplayTestShared);
    assert(DisplayServiceCollect(fixture->Service) == OS_EOK);
    assert(nextStorage->Share == DisplayTestNotShared && nextStorage->State == DisplayTestStorageLive);

    state = DisplayTestOffState();
    assert(DisplayTestApplyState(fixture, peer, session, 0, &state) == OS_EOK);
    (void)DisplayTestTakeNewest(fixture, 0, 3000);
    assert(nextStorage->State == DisplayTestStorageFreed);
}

/** Close and disconnect revoke the shared tokens of the session's images. */
static void
__TestSessionEnds(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct ctt_displaysessionref session;
    struct ctt_displayobjectref  image;
    struct DisplayTestStorage*   storage;
    struct sys_grant_token       clientToken;
    struct sys_grant_token       token;
    int                          disconnect;

    for (disconnect = 0; disconnect < 2; disconnect++) {
        DisplayTestStart(&fixture, "shares-end");
        DisplayTestConnect(&fixture, &peer);
        assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) ==
               OS_EOK);
        image = __MakeImage(&fixture, &peer, &session, 1, &clientToken);
        storage = __NewestStorage(&fixture);
        assert(DisplayTestShareImage(&fixture, &peer, &session, &image, &token) == OS_EOK);
        if (disconnect) {
            DisplayTestDisconnect(&fixture, &peer);
        } else {
            assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
            DisplayTestDisconnect(&fixture, &peer);
        }
        assert(storage->Share == DisplayTestNotShared && storage->UnshareCalls == 1);
        assert(storage->State == DisplayTestStorageFreed);
        DisplayTestStop(&fixture);
    }
}

/** A backend without ShareImage or UnshareImage is refused. */
static void
__TestIncompleteBackend(void)
{
    struct DisplayTestBackend      backend;
    struct DisplayTestControl      control = { 0 };
    struct DisplayTestHandles      handles = { 0 };
    struct DisplayBackend          calls;
    struct DisplayBackendOps       ops;
    struct DisplayControlCheck     check;
    struct DisplaySessionHandleOps handleCalls = DisplayTestHandleCalls(&handles);
    struct DisplayDeviceInfo       info = DisplayTestDeviceInfo();
    struct DisplayService*         service = NULL;
    int                            missing;

    DisplayTestBackendInitialize(&backend);
    check = DisplayTestControlCheck(&control);
    for (missing = 0; missing < 2; missing++) {
        calls = DisplayTestBackendCalls(&backend);
        ops = *calls.Ops;
        if (missing == 0) {
            ops.ShareImage = NULL;
        } else {
            ops.UnshareImage = NULL;
        }
        calls.Ops = &ops;
        assert(DisplayServiceCreate(&info, &calls, &check, &handleCalls, DisplayProtocolEvents(), &service) ==
               OS_EINVALPARAMS);
        assert(service == NULL);
    }
}

int
main(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct DisplayTestPeer       reader;
    struct ctt_displaysessionref session;

    DisplayTestStart(&fixture, "shares");
    DisplayTestConnect(&fixture, &peer);
    DisplayTestConnect(&fixture, &reader);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    __TestShare(&fixture, &peer, &session);
    __TestRefusals(&fixture, &peer, &reader, &session);
    __TestBackendFailures(&fixture, &peer, &session);
    __TestReleaseWhileShown(&fixture, &peer, &session);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestDisconnect(&fixture, &reader);
    DisplayTestStop(&fixture);
    __TestSessionEnds();
    __TestIncompleteBackend();
    puts("display shares: shared token, repeats, refusals, revokes and backend failures passed");
    return 0;
}
