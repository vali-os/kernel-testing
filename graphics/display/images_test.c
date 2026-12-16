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
 * Display images test
 * - The checks of create_image, its grant token, repeated creates, the image
 *   limit, release_image, and backend failures while images are made and
 *   freed.
 */

#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include "fixture.h"

/**
 * @brief Creates an image that must fail with the given status, and checks
 * that the answer carries zero outputs and the backend made nothing.
 */
static void
__CreateFails(
    _In_ struct DisplayTestFixture*                fixture,
    _In_ struct DisplayTestPeer*                   peer,
    _In_ const struct ctt_displaysessionref*       session,
    _In_ uint64_t                                  creationId,
    _In_ const struct ctt_displayimagedescription* description,
    _In_ oserr_t                                   expected)
{
    struct ctt_displayobjectref image;
    struct sys_grant_token      token;
    uint64_t                    size;
    uint32_t                    createCalls = fixture->Backend.CreateCalls;

    assert(DisplayTestCreateImage(fixture, peer, session, creationId, description, &image, &token, &size) ==
           expected);
    assert(image.Slot == 0 && image.Generation == 0 && token.export_id == 0 && size == 0);
    assert(fixture->Backend.CreateCalls == createCalls);
}

static void
__TestDescriptionChecks(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayimagedescription description;

    description = DisplayTestDescription(64, 32);
    description.Format = 3;
    __CreateFails(fixture, peer, session, 1, &description, OS_ENOTSUPPORTED);
    description.Format = 0;
    __CreateFails(fixture, peer, session, 1, &description, OS_ENOTSUPPORTED);
    description.Format = 40;
    __CreateFails(fixture, peer, session, 1, &description, OS_ENOTSUPPORTED);

    // Linear only. Value 2 stands for a tiled layout such as the V3D's UIF.
    description = DisplayTestDescription(64, 32);
    description.Layout = 2;
    __CreateFails(fixture, peer, session, 1, &description, OS_ENOTSUPPORTED);

    description = DisplayTestDescription(64, 32);
    description.Width = 0;
    __CreateFails(fixture, peer, session, 1, &description, OS_EINVALPARAMS);
    description = DisplayTestDescription(64, 32);
    description.Height = 0;
    __CreateFails(fixture, peer, session, 1, &description, OS_EINVALPARAMS);

    // The stride holds a whole row, and is a multiple of the alignment.
    description = DisplayTestDescription(64, 32);
    description.Stride = 64 * DISPLAY_BYTES_PER_PIXEL - DISPLAY_TEST_STRIDE_ALIGNMENT;
    __CreateFails(fixture, peer, session, 1, &description, OS_EINVALPARAMS);
    description = DisplayTestDescription(64, 32);
    description.Stride += DISPLAY_BYTES_PER_PIXEL;
    __CreateFails(fixture, peer, session, 1, &description, OS_EINVALPARAMS);

    // Offset plus stride times height stays within MaxImageBytes, also when
    // the numbers are chosen to wrap around.
    description = DisplayTestDescription(64, 32);
    description.Offset = DISPLAY_TEST_MAX_IMAGE_BYTES - description.Stride * description.Height + 1;
    __CreateFails(fixture, peer, session, 1, &description, OS_EINVALPARAMS);
    description.Offset = UINT64_MAX - 10;
    __CreateFails(fixture, peer, session, 1, &description, OS_EINVALPARAMS);
    description = DisplayTestDescription(64, 0xFFFFFFFFU);
    description.Stride = 0xFFFFFFC0U;
    __CreateFails(fixture, peer, session, 1, &description, OS_EINVALPARAMS);

    // A zero creation ID is never valid.
    description = DisplayTestDescription(64, 32);
    __CreateFails(fixture, peer, session, 0, &description, OS_EINVALPARAMS);
}

static void
__TestCreate(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayimagedescription description = DisplayTestDescription(64, 32);
    struct ctt_displayimagedescription changed;
    struct ctt_displayobjectref        image;
    struct ctt_displayobjectref        again;
    struct sys_grant_token             token;
    struct sys_grant_token             tokenAgain;
    uint64_t                           size;
    uint64_t                           sizeAgain;
    uint64_t                           bytes;

    // The largest offset that still fits is accepted.
    description.Offset = 128;
    bytes = description.Offset + (uint64_t)description.Stride * description.Height;
    assert(DisplayTestCreateImage(fixture, peer, session, 2, &description, &image, &token, &size) == OS_EOK);
    assert(image.Slot != 0 && image.Generation != 0 && image.Type == CTT_DISPLAYOBJECTTYPE_IMAGE);
    assert(size == bytes + DISPLAY_TEST_STORAGE_SLACK);

    // The token covers the storage and only the caller may attach it.
    assert(token.export_id != 0 && token.data1 == size);
    assert(token.target_id == (uint32_t)getpid());
    assert(fixture->Backend.Storages[0].Receiver == (uint64_t)getpid());
    assert(fixture->Backend.CreateCalls == 1);

    // A repeat returns the same image, token and size, and makes nothing.
    assert(DisplayTestCreateImage(fixture, peer, session, 2, &description, &again, &tokenAgain, &sizeAgain) ==
           OS_EOK);
    assert(DisplayTestSameImage(&image, &again) && sizeAgain == size);
    assert(tokenAgain.export_id == token.export_id && tokenAgain.secret0 == token.secret0);
    assert(fixture->Backend.CreateCalls == 1);

    // A repeat with another description is refused, an old ID that made no
    // image names nothing.
    changed = description;
    changed.Offset = 0;
    assert(DisplayTestCreateImage(fixture, peer, session, 2, &changed, &again, &tokenAgain, &sizeAgain) ==
           OS_EPROTOCOL);
    assert(again.Slot == 0);
    changed = description;
    changed.Format = CTT_DISPLAYFORMAT_ARGB8888;
    assert(DisplayTestCreateImage(fixture, peer, session, 2, &changed, &again, &tokenAgain, &sizeAgain) ==
           OS_EPROTOCOL);
    assert(DisplayTestCreateImage(fixture, peer, session, 1, &description, &again, &tokenAgain, &sizeAgain) ==
           OS_ENOENT);

    // After a release the ID is gone for good, as is the reference.
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_EOK);
    assert(fixture->Backend.Storages[0].State == DisplayTestStorageFreed);
    assert(fixture->Backend.Storages[0].DestroyCalls == 1);
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_ENOENT);
    assert(DisplayTestCreateImage(fixture, peer, session, 2, &description, &again, &tokenAgain, &sizeAgain) ==
           OS_ENOENT);

    // A wrong type or slot names nothing.
    again = image;
    again.Type = 2;
    assert(DisplayTestReleaseImage(fixture, peer, session, &again) == OS_ENOENT);
    again.Type = CTT_DISPLAYOBJECTTYPE_IMAGE;
    again.Slot = DISPLAY_TEST_IMAGES + 1;
    assert(DisplayTestReleaseImage(fixture, peer, session, &again) == OS_ENOENT);
}

static void
__TestLimit(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayimagedescription description = DisplayTestDescription(64, 32);
    struct ctt_displayobjectref        images[DISPLAY_TEST_IMAGES];
    struct ctt_displayobjectref        again;
    struct sys_grant_token             token;
    uint64_t                           size;
    uint32_t                           i;

    for (i = 0; i < DISPLAY_TEST_IMAGES; i++) {
        images[i] = DisplayTestMakeImage(fixture, peer, session, 10 + i);
        assert(images[i].Generation != 0);
    }
    __CreateFails(fixture, peer, session, 20, &description, OS_EBUSY);

    // A repeat is answered also when the table is full.
    assert(DisplayTestCreateImage(fixture, peer, session, 10, &description, &again, &token, &size) == OS_EOK);
    assert(DisplayTestSameImage(&again, &images[0]));

    // A released slot is reused with a new generation.
    assert(DisplayTestReleaseImage(fixture, peer, session, &images[1]) == OS_EOK);
    again = DisplayTestMakeImage(fixture, peer, session, 20);
    assert(again.Slot == images[1].Slot && again.Generation != images[1].Generation);
    for (i = 0; i < DISPLAY_TEST_IMAGES; i++) {
        if (i != 1) {
            assert(DisplayTestReleaseImage(fixture, peer, session, &images[i]) == OS_EOK);
        }
    }
    assert(DisplayTestReleaseImage(fixture, peer, session, &again) == OS_EOK);
    assert(DisplayTestLiveStorages(&fixture->Backend) == 0);
}

static void
__TestBackendFailures(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session)
{
    struct ctt_displayimagedescription description = DisplayTestDescription(64, 32);
    struct ctt_displayobjectref        image;
    struct sys_grant_token             token;
    uint64_t                           size;
    uint32_t                           errors;
    uint32_t                           storage;

    // A failed create uses no ID and no slot. The same ID works next time.
    errors = g_displayTestErrors;
    fixture->Backend.FailCreate = OS_EOOM;
    assert(DisplayTestCreateImage(fixture, peer, session, 30, &description, &image, &token, &size) == OS_EOOM);
    assert(image.Slot == 0 && g_displayTestErrors == errors + 1);
    image = DisplayTestMakeImage(fixture, peer, session, 30);
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_EOK);

    // Storage smaller than asked for is freed at once and never handed out.
    storage = fixture->Backend.StorageCount;
    fixture->Backend.ShortStorage = 1;
    assert(DisplayTestCreateImage(fixture, peer, session, 31, &description, &image, &token, &size) == OS_EUNKNOWN);
    assert(image.Slot == 0 && token.export_id == 0);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageFreed);
    image = DisplayTestMakeImage(fixture, peer, session, 31);

    // A failed free keeps the storage. The reference is gone at once, and
    // collect frees the storage later, exactly once.
    storage = fixture->Backend.StorageCount - 1;
    fixture->Backend.FailDestroy = OS_EDEVFAULT;
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_EOK);
    assert(DisplayTestReleaseImage(fixture, peer, session, &image) == OS_ENOENT);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageLive);
    assert(DisplayServiceCollect(fixture->Service) == OS_EOK);
    assert(fixture->Backend.Storages[storage].State == DisplayTestStorageFreed);
    assert(fixture->Backend.Storages[storage].DestroyCalls == 2);
    assert(DisplayServiceCollect(fixture->Service) == OS_EOK);
    assert(fixture->Backend.Storages[storage].DestroyCalls == 2);
}

/**
 * A device that lists XRGB8888 only refuses ARGB8888.
 */
static void
__TestFormatList(void)
{
    struct DisplayTestFixture          fixture;
    struct DisplayDeviceInfo           info = DisplayTestDeviceInfo();
    struct DisplayTestPeer             peer;
    struct ctt_displaysessionref       session;
    struct ctt_displayimagedescription description = DisplayTestDescription(64, 32);
    struct ctt_displayobjectref        image;

    info.Formats = DISPLAY_FORMAT_BIT(DisplayFormatXrgb8888);
    DisplayTestStartWith(&fixture, "formats", &info);
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    description.Format = CTT_DISPLAYFORMAT_ARGB8888;
    __CreateFails(&fixture, &peer, &session, 1, &description, OS_ENOTSUPPORTED);
    image = DisplayTestMakeImage(&fixture, &peer, &session, 1);
    assert(image.Generation != 0);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestStop(&fixture);
}

int
main(void)
{
    struct DisplayTestFixture    fixture;
    struct DisplayTestPeer       peer;
    struct DisplayTestPeer       other;
    struct ctt_displaysessionref session;
    struct ctt_displaysessionref otherSession;
    struct ctt_displayobjectref  image;

    DisplayTestStart(&fixture, "images");
    DisplayTestConnect(&fixture, &peer);
    DisplayTestConnect(&fixture, &other);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    __TestDescriptionChecks(&fixture, &peer, &session);
    __TestCreate(&fixture, &peer, &session);
    __TestLimit(&fixture, &peer, &session);
    __TestBackendFailures(&fixture, &peer, &session);

    // Images belong to their session. The control session's image is not
    // reachable through another session, even with the same slot.
    image = DisplayTestMakeImage(&fixture, &peer, &session, 40);
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    assert(DisplayTestOpen(&fixture, &other, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &otherSession) == OS_EOK);
    assert(DisplayTestReleaseImage(&fixture, &other, &otherSession, &image) == OS_ENOENT);
    assert(DisplayTestLiveStorages(&fixture.Backend) == 0);

    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestDisconnect(&fixture, &other);
    DisplayTestStop(&fixture);
    __TestFormatList();
    puts("display images: description checks, repeats, limits and backend failures passed");
    return 0;
}
