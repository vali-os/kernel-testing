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
 * The search for device drivers through deviced, for the board test programs that call
 * the display or the graphics service (displaytest and gleswindow).
 *
 * A program looks for the first device of a protocol. deviced answers with the event
 * protocol_device, and sends the same event when a driver registers later. The event
 * comes on the job of the program's Gracht event loop, which every service has.
 */

#ifndef __DISPLAY_CLIENT_DEVICE_SEARCH_H__
#define __DISPLAY_CLIENT_DEVICE_SEARCH_H__

#include <os/osdefs.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>

// How long a program waits for deviced, and then for the first device of a protocol.
#define DEVICE_SEARCH_DEVICED_WAIT_MS 10000U
#define DEVICE_SEARCH_WAIT_SECONDS    10U

enum DeviceSearchState {
    DeviceSearchWaiting = 0,
    DeviceSearchFound
};

/**
 * The search for the driver of one protocol, shared between the job that waits and the
 * event handler. DeviceSearchStart sets it up.
 * ProtocolId: The protocol the search waits for. The caller sets it before the start.
 * DeviceId, DriverId: The first device, and the IPC handle of its driver. Only valid in
 *                     the state DeviceSearchFound.
 */
struct DeviceSearch {
    uint16_t               ProtocolId;
    struct usched_mtx      Lock;
    struct usched_cnd      Changed;
    enum DeviceSearchState State;
    uuid_t                 DeviceId;
    uuid_t                 DriverId;
};

/**
 * @brief Registers the device events of the program's IPC client. A program calls it
 * once, with every search it makes.
 * @param searches The searches. They must stay valid until the program ends.
 * @return OS_EOK, or OS_EPROTOCOL when the events could not be registered (logged).
 */
oserr_t
DeviceSearchStart(
    _In_ struct DeviceSearch* searches,
    _In_ uint32_t             count);

/**
 * @brief Waits for deviced and subscribes to its device events. Called once, before the
 * first DeviceSearchFind.
 * @return OS_EOK, OS_ETIMEOUT when deviced did not come, or another failure. The caller
 *         logs the status.
 */
oserr_t
DeviceSearchSubscribe(void);

/**
 * @brief Asks deviced for the devices of a search's protocol and waits for the first one,
 * at most DEVICE_SEARCH_WAIT_SECONDS.
 * @return OS_EOK, OS_ETIMEOUT when no device came, or another failure. The caller logs the
 *         status.
 */
oserr_t
DeviceSearchFind(
    _In_  struct DeviceSearch* search,
    _Out_ uuid_t*              deviceIdOut,
    _Out_ uuid_t*              driverIdOut);

#endif //!__DISPLAY_CLIENT_DEVICE_SEARCH_H__
