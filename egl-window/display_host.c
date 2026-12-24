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
 * Vali's side of the board program gleswindow on the host. See display_host.h.
 */

#include <assert.h>
#include <device_search.h>
#include <errno.h>
#include <gleswindow.h>
#include <internal/_utils.h>
#include <string.h>
#include "display_host.h"
#include "machine.h"
#include "private.h"

// The driver of the display service. The host has one connection to it, so the number is
// only checked and not used.
#define __DRIVER 41U

// Turns of the event loop a call may take. The service answers at the first one.
#define __TURNS 100U

/** How far the program got with the search. deviced answers only after a subscribe. */
enum __Search {
    __SearchNone,
    __SearchStarted,
    __SearchSubscribed
};

struct DisplayHost g_displayHost;

static struct DisplayTestPeer g_peer;
static enum __Search          g_search;

void
DisplayHostStart(void)
{
    memset(&g_displayHost, 0, sizeof(g_displayHost));
    DisplayTestConnect(&g_machine.Fixture, &g_peer);
}

/** Counts the sessions of the service that are open. */
static uint32_t
__OpenSessions(void)
{
    const struct DisplayService* service = g_machine.Fixture.Service;
    uint32_t                     count = 0;
    uint32_t                     i;

    for (i = 0; i < service->Info.MaxSessions; i++) {
        count += service->Sessions[i].State == DisplaySessionStateOpen;
    }
    return count;
}

void
DisplayHostStop(void)
{
    DisplayTestDisconnect(&g_machine.Fixture, &g_peer);
}

gracht_client_t*
GetGrachtClient(void)
{
    return g_peer.Client;
}

/** Runs the server and the program's event loop until the answer is there. */
int
__wrap_gracht_client_await_timeout(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                   flags,
    _In_ uint32_t                       timeoutMs)
{
    uint32_t i;

    assert(client == g_peer.Client && flags == GRACHT_AWAIT_ASYNC && timeoutMs != 0);
    for (i = 0; i < __TURNS && gracht_client_get_status(client, context) == GRACHT_MESSAGE_INPROGRESS; i++) {
        DisplayMesaPumpServer(1);
        while (gracht_client_wait_message(client, NULL, 0) == 0) {
        }
    }
    if (gracht_client_get_status(client, context) != GRACHT_MESSAGE_COMPLETED) {
        errno = ETIMEDOUT;
        return -1;
    }
    return 0;
}

oserr_t
DeviceSearchStart(
    _In_ struct DeviceSearch* searches,
    _In_ uint32_t             count)
{
    assert(g_search == __SearchNone && count == 1U && searches->ProtocolId == SERVICE_CTT_DISPLAY_ID);
    g_search = __SearchStarted;
    return OS_EOK;
}

oserr_t
DeviceSearchSubscribe(void)
{
    assert(g_search == __SearchStarted);
    g_search = __SearchSubscribed;
    return OS_EOK;
}

oserr_t
DeviceSearchFind(
    _In_  struct DeviceSearch* search,
    _Out_ uuid_t*              deviceIdOut,
    _Out_ uuid_t*              driverIdOut)
{
    assert(g_search == __SearchSubscribed && search->ProtocolId == SERVICE_CTT_DISPLAY_ID);
    if (g_displayHost.FindStatus != OS_EOK) {
        return g_displayHost.FindStatus;
    }
    *deviceIdOut = DISPLAY_TEST_DEVICE_ID;
    *driverIdOut = __DRIVER;
    return OS_EOK;
}

oserr_t __real_GlesWindowReadMode(uint32_t width, uint32_t height, struct GlesWindowMode* modeOut,
    const char** stepOut);

/**
 * The program leaves no session and no handle behind when it asked. The kernel reports the
 * closed handle, whose session is gone already.
 */
oserr_t
__wrap_GlesWindowReadMode(
    _In_  uint32_t               width,
    _In_  uint32_t               height,
    _Out_ struct GlesWindowMode* modeOut,
    _Out_ const char**           stepOut)
{
    uint32_t open = __OpenSessions();
    uint32_t imports = g_displayOsHost.Imports;
    uint32_t releases = g_displayOsHost.Releases;
    uint32_t made;
    oserr_t  status;

    g_displayHost.Reads++;
    if (g_displayHost.Change != NULL) {
        g_displayHost.Change();
    }
    made = g_machine.Fixture.Handles.CreateCalls;
    status = __real_GlesWindowReadMode(width, height, modeOut, stepOut);
    made = g_machine.Fixture.Handles.CreateCalls - made;
    if (g_displayHost.Restore != NULL) {
        g_displayHost.Restore();
    }
    assert(__OpenSessions() == open);
    // The service made a handle for each session. The program imported and closed it.
    assert(g_displayOsHost.Imports - imports == made && g_displayOsHost.Releases - releases == made);
    (void)DisplayTestDeliverReported(&g_machine.Fixture, OS_ENOENT);
    return status;
}
