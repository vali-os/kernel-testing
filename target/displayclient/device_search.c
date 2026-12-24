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
 * The search for device drivers through deviced (device_search.h).
 */

#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/syslog.h>
#include <os/time.h>
#include <sys_device_service_client.h>
#include <time.h>

#include "device_search.h"

// The searches of the program, set once by DeviceSearchStart.
static struct DeviceSearch* g_searches;
static uint32_t             g_searchCount;

static void
__OnProtocolDevice(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uuid_t     driverId,
    _In_ const uint16_t   protocolId)
{
    struct DeviceSearch* search;
    uint32_t             i;

    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    // Both the answer to the question and the broadcast can report the same device. The
    // program uses the first one of each protocol.
    for (i = 0; i < g_searchCount; i++) {
        search = &g_searches[i];
        if (search->ProtocolId != protocolId) {
            continue;
        }
        usched_mtx_lock(&search->Lock);
        if (search->State == DeviceSearchWaiting) {
            search->DeviceId = deviceId;
            search->DriverId = driverId;
            search->State = DeviceSearchFound;
            usched_cnd_notify_all(&search->Changed);
        }
        usched_mtx_unlock(&search->Lock);
    }
}

static const struct sys_device_client_events g_deviceEvents = {
    .protocol_device = __OnProtocolDevice
};

oserr_t
DeviceSearchStart(
    _In_ struct DeviceSearch* searches,
    _In_ uint32_t             count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        usched_mtx_init(&searches[i].Lock, USCHED_MUTEX_PLAIN);
        usched_cnd_init(&searches[i].Changed);
        searches[i].State = DeviceSearchWaiting;
    }
    g_searches = searches;
    g_searchCount = count;
    if (sys_device_client_register(GetGrachtClient(), &g_deviceEvents) != 0) {
        ERROR("device-search: registering the events of deviced failed: %i", errno);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

oserr_t
DeviceSearchSubscribe(void)
{
    struct vali_link_message msg;
    oserr_t                  status;

    status = OSServiceWaitForDevice(DEVICE_SEARCH_DEVICED_WAIT_MS);
    if (status != OS_EOK) {
        return status;
    }

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    if (sys_device_subscribe(GetGrachtClient(), &msg.base) != 0) {
        ERROR("device-search: sending subscribe to deviced failed: %i", errno);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

oserr_t
DeviceSearchFind(
    _In_  struct DeviceSearch* search,
    _Out_ uuid_t*              deviceIdOut,
    _Out_ uuid_t*              driverIdOut)
{
    struct vali_link_message msg = VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    struct timespec          deadline;
    OSTimestamp_t            now;
    oserr_t                  status;

    if (sys_device_get_devices_by_protocol(GetGrachtClient(), &msg.base, search->ProtocolId) != 0) {
        ERROR("device-search: asking deviced for protocol %u failed: %i", search->ProtocolId, errno);
        return OS_EPROTOCOL;
    }

    status = OSGetTime(OSTimeSource_MONOTONIC, &now);
    if (status != OS_EOK) {
        ERROR("device-search: reading the monotonic clock failed: %u", status);
        return status;
    }
    deadline.tv_sec = (time_t)(now.Seconds + (int64_t)DEVICE_SEARCH_WAIT_SECONDS);
    deadline.tv_nsec = (long)now.Nanoseconds;

    usched_mtx_lock(&search->Lock);
    while (search->State == DeviceSearchWaiting) {
        if (usched_cnd_timedwait(&search->Changed, &search->Lock, &deadline) != 0) {
            break;
        }
    }
    status = search->State == DeviceSearchFound ? OS_EOK : OS_ETIMEOUT;
    if (status == OS_EOK) {
        *deviceIdOut = search->DeviceId;
        *driverIdOut = search->DriverId;
    }
    usched_mtx_unlock(&search->Lock);
    return status;
}
