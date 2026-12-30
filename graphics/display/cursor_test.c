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
 * Display cursor tests
 * - Checks DISPLAY_FEATURE_CURSOR reporting, ENOTSUPPORTED without callbacks,
 *   access control, parameter validation, image lifetime across replace/hide,
 *   and automatic cursor teardown (with retry) on session end.
 */

#include <assert.h>
#include <stdio.h>

#include "fixture.h"

static struct ctt_displayimagedescription
__CursorDescription(void)
{
    struct ctt_displayimagedescription description = {
        .Format = CTT_DISPLAYFORMAT_ARGB8888,
        .Layout = CTT_DISPLAYLAYOUT_LINEAR,
        .Width = DISPLAY_CURSOR_WIDTH,
        .Height = DISPLAY_CURSOR_HEIGHT,
        .Stride = DISPLAY_CURSOR_STRIDE,
        .Offset = 0
    };
    return description;
}

static struct ctt_displayobjectref
__MakeCursorImage(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint64_t                            creationId)
{
    struct ctt_displayimagedescription description = __CursorDescription();
    struct ctt_displayobjectref        image;
    struct sys_grant_token             token;
    uint64_t                           size;

    assert(DisplayTestCreateImage(fixture, peer, session, creationId, &description,
                                  &image, &token, &size) == OS_EOK);
    return image;
}

static struct ctt_displaycursorstate
__CursorOff(void)
{
    struct ctt_displaycursorstate cursor = {
        .Kind = CTT_DISPLAYCURSORKIND_OFF
    };
    return cursor;
}

static struct ctt_displaycursorstate
__CursorShow(
    _In_ const struct ctt_displayobjectref* image,
    _In_ int32_t                            x,
    _In_ int32_t                            y,
    _In_ uint32_t                           hotX,
    _In_ uint32_t                           hotY)
{
    struct ctt_displaycursorstate cursor = {
        .Kind = CTT_DISPLAYCURSORKIND_IMAGE,
        .Image = *image,
        .X = x,
        .Y = y,
        .HotX = hotX,
        .HotY = hotY
    };
    return cursor;
}

static void
__TestWithoutCursorOps(void)
{
    struct DisplayTestFixture     fixture;
    struct DisplayTestPeer        peer;
    struct ctt_displaydeviceinfo  info;
    struct ctt_displaysessionref  session;
    struct ctt_displaycursorstate off = __CursorOff();

    DisplayTestStart(&fixture, "cursor-none");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestGetDevice(&fixture, &peer, 0, &info) == OS_EOK);
    assert((info.Features & DISPLAY_FEATURE_CURSOR) == 0);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    assert(DisplayTestSetCursor(&fixture, &peer, &session, 0, &off) == OS_ENOTSUPPORTED);
    assert(DisplayTestMoveCursor(&fixture, &peer, &session, 0, 10, 20) == OS_ENOTSUPPORTED);
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestStop(&fixture);
}

static void
__TestAccessAndValidation(void)
{
    struct DisplayTestFixture         fixture;
    struct DisplayTestPeer            control;
    struct DisplayTestPeer            reader;
    struct DisplayTestPeer            console;
    struct ctt_displaydeviceinfo      info;
    struct ctt_displaysessionref      controlSession;
    struct ctt_displaysessionref      readerSession;
    struct ctt_displaysessionref      consoleSession;
    struct ctt_displayobjectref       cursorImage;
    struct ctt_displayobjectref       wrongFormat;
    struct ctt_displayobjectref       wrongSize;
    struct ctt_displayobjectref       wrongOffset;
    struct ctt_displayimagedescription badDesc;
    struct ctt_displaycursorstate     state;
    struct sys_grant_token            token;
    uint64_t                          size;

    DisplayTestStartWithCursor(&fixture, "cursor-check");
    DisplayTestConnect(&fixture, &control);
    DisplayTestConnect(&fixture, &reader);
    DisplayTestConnect(&fixture, &console);

    assert(DisplayTestGetDevice(&fixture, &control, 0, &info) == OS_EOK);
    assert((info.Features & DISPLAY_FEATURE_CURSOR) != 0);
    assert(DisplayTestOpen(&fixture, &control, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &controlSession) == OS_EOK);
    assert(DisplayTestOpen(&fixture, &reader, DISPLAY_COMMON_VERSION, 0, &readerSession) == OS_EOK);
    assert(DisplayTestOpen(&fixture, &console, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONSOLE, &consoleSession) == OS_EOK);

    cursorImage = __MakeCursorImage(&fixture, &control, &controlSession, 1);

    // Read-only and console sessions cannot touch the cursor plane.
    state = __CursorOff();
    assert(DisplayTestSetCursor(&fixture, &reader, &readerSession, 0, &state) == OS_EPERMISSIONS);
    assert(DisplayTestMoveCursor(&fixture, &reader, &readerSession, 0, 1, 2) == OS_EPERMISSIONS);
    assert(DisplayTestSetCursor(&fixture, &console, &consoleSession, 0, &state) == OS_EPERMISSIONS);
    assert(DisplayTestMoveCursor(&fixture, &console, &consoleSession, 0, 1, 2) == OS_EPERMISSIONS);

    // Output bounds and move before visible.
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, DISPLAY_TEST_OUTPUTS, &state) == OS_ENOENT);
    assert(DisplayTestMoveCursor(&fixture, &control, &controlSession, DISPLAY_TEST_OUTPUTS, 0, 0) == OS_ENOENT);
    assert(DisplayTestMoveCursor(&fixture, &control, &controlSession, 0, 5, 6) == OS_EINVALPARAMS);

    // OFF requires zero fields.
    state = __CursorOff();
    state.X = 1;
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, 0, &state) == OS_EINVALPARAMS);
    state = __CursorOff();
    state.HotY = 1;
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, 0, &state) == OS_EINVALPARAMS);
    state = __CursorOff();
    state.Image = cursorImage;
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, 0, &state) == OS_EINVALPARAMS);

    // Invalid kind.
    state = __CursorOff();
    state.Kind = (enum ctt_displaycursorkind)99;
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, 0, &state) == OS_EINVALPARAMS);

    // Hotspot bounds.
    state = __CursorShow(&cursorImage, 0, 0, DISPLAY_CURSOR_WIDTH, 0);
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, 0, &state) == OS_EINVALPARAMS);
    state = __CursorShow(&cursorImage, 0, 0, 0, DISPLAY_CURSOR_HEIGHT);
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, 0, &state) == OS_EINVALPARAMS);

    // Bad format, size, and offset.
    badDesc = __CursorDescription();
    badDesc.Format = CTT_DISPLAYFORMAT_XRGB8888;
    assert(DisplayTestCreateImage(&fixture, &control, &controlSession, 2, &badDesc,
                                  &wrongFormat, &token, &size) == OS_EOK);
    state = __CursorShow(&wrongFormat, 0, 0, 0, 0);
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, 0, &state) == OS_EINVALPARAMS);

    badDesc = __CursorDescription();
    badDesc.Width = 32;
    badDesc.Height = 32;
    badDesc.Stride = 128;
    assert(DisplayTestCreateImage(&fixture, &control, &controlSession, 3, &badDesc,
                                  &wrongSize, &token, &size) == OS_EOK);
    state = __CursorShow(&wrongSize, 0, 0, 0, 0);
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, 0, &state) == OS_EINVALPARAMS);

    // Replace with valid offset != 0 image (release one first since MaxImagesPerSession is 3).
    assert(DisplayTestReleaseImage(&fixture, &control, &controlSession, &wrongFormat) == OS_EOK);
    badDesc = __CursorDescription();
    badDesc.Offset = 64;
    assert(DisplayTestCreateImage(&fixture, &control, &controlSession, 4, &badDesc,
                                  &wrongOffset, &token, &size) == OS_EOK);
    state = __CursorShow(&wrongOffset, 0, 0, 0, 0);
    assert(DisplayTestSetCursor(&fixture, &control, &controlSession, 0, &state) == OS_EINVALPARAMS);

    assert(fixture.Backend.Cursor.SetCalls == 0);
    assert(fixture.Backend.Cursor.MoveCalls == 0);

    assert(DisplayTestClose(&fixture, &control, &controlSession) == OS_EOK);
    assert(DisplayTestClose(&fixture, &reader, &readerSession) == OS_EOK);
    assert(DisplayTestClose(&fixture, &console, &consoleSession) == OS_EOK);
    DisplayTestDisconnect(&fixture, &control);
    DisplayTestDisconnect(&fixture, &reader);
    DisplayTestDisconnect(&fixture, &console);
    DisplayTestStop(&fixture);
}

static void
__TestCursorLifetimeAndMove(void)
{
    struct DisplayTestFixture     fixture;
    struct DisplayTestPeer        peer;
    struct ctt_displaysessionref  session;
    struct ctt_displayobjectref   first;
    struct ctt_displayobjectref   second;
    struct ctt_displaycursorstate state;

    DisplayTestStartWithCursor(&fixture, "cursor-life");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);

    first = __MakeCursorImage(&fixture, &peer, &session, 1);
    second = __MakeCursorImage(&fixture, &peer, &session, 2);

    // Show first cursor, move it, and replace it with itself.
    state = __CursorShow(&first, 12, 34, 3, 5);
    assert(DisplayTestSetCursor(&fixture, &peer, &session, 0, &state) == OS_EOK);
    assert(fixture.Backend.Cursor.Visible == 1);
    assert(fixture.Backend.Cursor.X == 12 && fixture.Backend.Cursor.Y == 34);
    assert(fixture.Backend.Cursor.HotX == 3 && fixture.Backend.Cursor.HotY == 5);
    assert(fixture.Backend.Storages[0].State == DisplayTestStorageLive);

    assert(DisplayTestMoveCursor(&fixture, &peer, &session, 0, -4, 77) == OS_EOK);
    assert(fixture.Backend.Cursor.X == -4 && fixture.Backend.Cursor.Y == 77);
    assert(fixture.Backend.Cursor.MoveCalls == 1);

    // Replacing with the same image must keep it alive.
    state = __CursorShow(&first, 20, 40, 1, 2);
    assert(DisplayTestSetCursor(&fixture, &peer, &session, 0, &state) == OS_EOK);
    assert(fixture.Backend.Storages[0].State == DisplayTestStorageLive);

    // Release while cursor is active: storage must remain live until replaced.
    assert(DisplayTestReleaseImage(&fixture, &peer, &session, &first) == OS_EOK);
    assert(fixture.Backend.Storages[0].State == DisplayTestStorageLive);

    // Replacing with second frees first.
    state = __CursorShow(&second, 50, 60, 0, 0);
    assert(DisplayTestSetCursor(&fixture, &peer, &session, 0, &state) == OS_EOK);
    assert(fixture.Backend.Storages[0].State == DisplayTestStorageFreed);
    assert(fixture.Backend.Storages[1].State == DisplayTestStorageLive);

    // Closing the session hides the cursor and frees second.
    fixture.Backend.FailSetCursor = OS_EBUSY;
    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EBUSY);
    assert(fixture.Backend.Cursor.Visible == 1);
    assert(fixture.Backend.Storages[1].State == DisplayTestStorageLive);

    assert(DisplayTestClose(&fixture, &peer, &session) == OS_EOK);
    assert(fixture.Backend.Cursor.Visible == 0);
    assert(fixture.Backend.Storages[1].State == DisplayTestStorageFreed);
    assert(DisplayTestMoveCursor(&fixture, &peer, &session, 0, 1, 1) == OS_ENOENT);

    DisplayTestDisconnect(&fixture, &peer);
    DisplayTestStop(&fixture);
}

static void
__TestCursorOffAndDisconnect(void)
{
    struct DisplayTestFixture     fixture;
    struct DisplayTestPeer        peer;
    struct ctt_displaysessionref  session;
    struct ctt_displayobjectref   image;
    struct ctt_displaycursorstate state;

    DisplayTestStartWithCursor(&fixture, "cursor-disc");
    DisplayTestConnect(&fixture, &peer);
    assert(DisplayTestOpen(&fixture, &peer, DISPLAY_COMMON_VERSION, DISPLAY_OPEN_CONTROL, &session) == OS_EOK);
    image = __MakeCursorImage(&fixture, &peer, &session, 1);

    state = __CursorShow(&image, 10, 10, 2, 2);
    assert(DisplayTestSetCursor(&fixture, &peer, &session, 0, &state) == OS_EOK);
    state = __CursorOff();
    assert(DisplayTestSetCursor(&fixture, &peer, &session, 0, &state) == OS_EOK);
    assert(fixture.Backend.Cursor.Visible == 0);
    assert(DisplayTestMoveCursor(&fixture, &peer, &session, 0, 1, 1) == OS_EINVALPARAMS);

    // Show again and disconnect: cursor must be hidden automatically.
    state = __CursorShow(&image, 5, 5, 0, 0);
    assert(DisplayTestSetCursor(&fixture, &peer, &session, 0, &state) == OS_EOK);
    assert(fixture.Backend.Cursor.Visible == 1);
    DisplayTestDisconnect(&fixture, &peer);
    assert(fixture.Backend.Cursor.Visible == 0);
    assert(fixture.Backend.Storages[0].State == DisplayTestStorageFreed);

    DisplayTestStop(&fixture);
}

int
main(void)
{
    __TestWithoutCursorOps();
    __TestAccessAndValidation();
    __TestCursorLifetimeAndMove();
    __TestCursorOffAndDisconnect();
    puts("Display cursor: feature bit, validation, lifetime, move and teardown passed");
    return 0;
}
