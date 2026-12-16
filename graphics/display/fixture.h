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
 * Display test fixture
 * - One display service with the test backend, served on a real Gracht
 *   server over a socket, and clients that call it through the generated
 *   client code. The test drives the server itself, one message at a time,
 *   so no test depends on timing.
 * - Every call helper sends one request, lets the server handle it and
 *   returns the status of the answer.
 */

#ifndef __DISPLAY_TEST_FIXTURE_H__
#define __DISPLAY_TEST_FIXTURE_H__

#include <ctt_display_service_client.h>
#include <display/protocol.h>
#include "backend.h"

// Errors display-common logged since the test started.
extern uint32_t g_displayTestErrors;

#define DISPLAY_TEST_EVENTS 16U

struct DisplayTestPresented {
    uint32_t                    Output;
    struct ctt_displayobjectref Image;
    uint64_t                    Sequence;
    uint64_t                    Time;
};

struct DisplayTestChanged {
    uint32_t                    Output;
    enum ctt_displayoutputstate State;
};

/**
 * The events one client received.
 * Order: One letter for each event in the order they came: P for presented,
 *        R for released and C for output_changed.
 */
struct DisplayTestEvents {
    char                        Order[DISPLAY_TEST_EVENTS * 3 + 1];
    uint32_t                    OrderLength;
    struct DisplayTestPresented Presented[DISPLAY_TEST_EVENTS];
    uint32_t                    PresentedCount;
    struct ctt_displayobjectref Released[DISPLAY_TEST_EVENTS];
    uint32_t                    ReleasedCount;
    struct DisplayTestChanged   Changed[DISPLAY_TEST_EVENTS];
    uint32_t                    ChangedCount;
};

/** The client side and the server side of one connection. */
struct DisplayTestPeer {
    gracht_client_t*         Client;
    gracht_conn_t            Endpoint;
    struct DisplayTestEvents Events;
};

struct DisplayTestFixture {
    struct DisplayTestBackend Backend;
    struct DisplayTestControl Control;
    struct DisplayService*    Service;
    gracht_server_t*          Server;
    int                       Listener;
    char                      Name[80];
};

/**
 * @brief Creates the service and its server. The socket name contains the
 * suite name and the PID, so test programs can run side by side.
 */
void
DisplayTestStart(
    _Out_ struct DisplayTestFixture* fixture,
    _In_  const char*                suite);

/**
 * @brief DisplayTestStart with other device limits.
 */
void
DisplayTestStartWith(
    _Out_ struct DisplayTestFixture*      fixture,
    _In_  const char*                     suite,
    _In_  const struct DisplayDeviceInfo* info);

/**
 * @brief DisplayTestStart with another control check in place of the test
 * check, such as the capability check of display-common. Control in the
 * fixture is then not used.
 */
void
DisplayTestStartWithCheck(
    _Out_ struct DisplayTestFixture*        fixture,
    _In_  const char*                       suite,
    _In_  const struct DisplayControlCheck* control);

/**
 * @brief Detaches the contract and destroys the service. While scanout
 * still reads images, it lets the hardware model take its newest lists.
 * Checks that every storage was freed exactly once, and never while the
 * hardware model could read it.
 */
void
DisplayTestStop(
    _In_ struct DisplayTestFixture* fixture);

void
DisplayTestConnect(
    _In_  struct DisplayTestFixture* fixture,
    _Out_ struct DisplayTestPeer*    peer);

/**
 * @brief Closes the client's socket and lets the server see the hangup, as
 * when a client process ends.
 */
void
DisplayTestDisconnect(
    _In_ struct DisplayTestFixture* fixture,
    _In_ struct DisplayTestPeer*    peer);

/**
 * @brief Reads every event that waits for the client.
 */
void
DisplayTestPumpEvents(
    _In_ struct DisplayTestPeer* peer);

/**
 * @brief Lets the hardware model of an output take its newest list, and
 * reports that to the service.
 * @return The sequence of the list.
 */
uint64_t
DisplayTestTakeNewest(
    _In_ struct DisplayTestFixture* fixture,
    _In_ uint32_t                   output,
    _In_ uint64_t                   time);

/**
 * @brief A linear XRGB8888 description of width by height pixels, with the
 * smallest stride the test device accepts and offset zero.
 */
struct ctt_displayimagedescription
DisplayTestDescription(
    _In_ uint32_t width,
    _In_ uint32_t height);

struct ctt_displaystate
DisplayTestShowState(
    _In_ uint32_t                           mode,
    _In_ const struct ctt_displayobjectref* image);

struct ctt_displaystate
DisplayTestOffState(void);

oserr_t
DisplayTestGetDevice(
    _In_  struct DisplayTestFixture*     fixture,
    _In_  struct DisplayTestPeer*        peer,
    _In_  uint32_t                       index,
    _Out_ struct ctt_displaydeviceinfo*  infoOut);

oserr_t
DisplayTestOpen(
    _In_  struct DisplayTestFixture*     fixture,
    _In_  struct DisplayTestPeer*        peer,
    _In_  uint32_t                       version,
    _In_  uint32_t                       flags,
    _Out_ struct ctt_displaysessionref*  sessionOut);

oserr_t
DisplayTestClose(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session);

oserr_t
DisplayTestGetOutput(
    _In_  struct DisplayTestFixture*          fixture,
    _In_  struct DisplayTestPeer*             peer,
    _In_  const struct ctt_displaysessionref* session,
    _In_  uint32_t                            index,
    _Out_ struct ctt_displayoutputinfo*       infoOut);

oserr_t
DisplayTestGetMode(
    _In_  struct DisplayTestFixture*          fixture,
    _In_  struct DisplayTestPeer*             peer,
    _In_  const struct ctt_displaysessionref* session,
    _In_  uint32_t                            output,
    _In_  uint32_t                            index,
    _Out_ struct ctt_displaymode*             modeOut);

oserr_t
DisplayTestCreateImage(
    _In_  struct DisplayTestFixture*                fixture,
    _In_  struct DisplayTestPeer*                   peer,
    _In_  const struct ctt_displaysessionref*       session,
    _In_  uint64_t                                  creationId,
    _In_  const struct ctt_displayimagedescription* description,
    _Out_ struct ctt_displayobjectref*              imageOut,
    _Out_ struct sys_grant_token*                   tokenOut,
    _Out_ uint64_t*                                 sizeOut);

oserr_t
DisplayTestReleaseImage(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image);

oserr_t
DisplayTestCheckState(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint32_t                            output,
    _In_ const struct ctt_displaystate*      state);

oserr_t
DisplayTestApplyState(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint32_t                            output,
    _In_ const struct ctt_displaystate*      state);

oserr_t
DisplayTestPresent(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint32_t                            output,
    _In_ const struct ctt_displayobjectref*  image,
    _In_ uint64_t                            requestId);

/**
 * @brief Creates one 64x32 image with the given creation ID. It must
 * succeed.
 */
struct ctt_displayobjectref
DisplayTestMakeImage(
    _In_ struct DisplayTestFixture*          fixture,
    _In_ struct DisplayTestPeer*             peer,
    _In_ const struct ctt_displaysessionref* session,
    _In_ uint64_t                            creationId);

/**
 * @brief Tells whether two wire references are the same.
 */
bool
DisplayTestSameImage(
    _In_ const struct ctt_displayobjectref* left,
    _In_ const struct ctt_displayobjectref* right);

#endif //!__DISPLAY_TEST_FIXTURE_H__
