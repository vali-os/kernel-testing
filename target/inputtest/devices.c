/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Input board test: the list of input devices. See devices.h.
 */

#include <stddef.h>

#include "devices.h"

/** Finds the entry of a device, also of one that left. */
static struct InputDevice*
__FindEntry(
    _In_ struct InputDevices* devices,
    _In_ uuid_t               deviceId)
{
    uint32_t i;

    for (i = 0; i < devices->Count; i++) {
        if (devices->Devices[i].Id == deviceId) {
            return &devices->Devices[i];
        }
    }
    return NULL;
}

static bool
__IsSubscribed(
    _In_ const struct InputDevices* devices,
    _In_ uuid_t                     driverId)
{
    uint32_t i;

    for (i = 0; i < devices->DriverCount; i++) {
        if (devices->Drivers[i] == driverId) {
            return true;
        }
    }
    return false;
}

enum InputArrival
InputDevicesArrive(
    _InOut_ struct InputDevices* devices,
    _In_    uuid_t               deviceId,
    _In_    uuid_t               driverId)
{
    struct InputDevice* device = __FindEntry(devices, deviceId);

    if (device != NULL && device->State == InputDevicePresent && device->DriverId == driverId) {
        return InputArrivalKnown;
    }
    if (device == NULL) {
        if (devices->Count == INPUT_DEVICES_MAX) {
            return InputArrivalNoRoom;
        }
        device = &devices->Devices[devices->Count++];
    }
    *device = (struct InputDevice) {
        .Id = deviceId,
        .DriverId = driverId,
        .State = InputDevicePresent
    };
    return InputArrivalNew;
}

bool
InputDevicesLeave(
    _InOut_ struct InputDevices* devices,
    _In_    uuid_t               deviceId)
{
    struct InputDevice* device = InputDevicesFind(devices, deviceId);

    if (device == NULL) {
        return false;
    }
    device->State = InputDeviceLeft;
    device->Held = 0;
    return true;
}

struct InputDevice*
InputDevicesFind(
    _In_ struct InputDevices* devices,
    _In_ uuid_t               deviceId)
{
    struct InputDevice* device = __FindEntry(devices, deviceId);

    return device != NULL && device->State == InputDevicePresent ? device : NULL;
}

uint16_t
InputDevicesHeld(
    _In_ const struct InputDevices* devices)
{
    uint16_t held = 0;
    uint32_t i;

    for (i = 0; i < devices->Count; i++) {
        held |= devices->Devices[i].Held;
    }
    return held;
}

uint32_t
InputDevicesTypes(
    _In_ const struct InputDevices* devices)
{
    uint32_t types = 0;
    uint32_t i;

    for (i = 0; i < devices->Count; i++) {
        types |= devices->Devices[i].Types;
    }
    return types;
}

bool
InputDevicesNextQuestion(
    _InOut_ struct InputDevices*  devices,
    _In_    uint64_t              nowMs,
    _Out_   struct InputQuestion* questionOut)
{
    struct InputDevice* device;
    uint32_t            i;

    for (i = 0; i < devices->Count; i++) {
        device = &devices->Devices[i];
        if (device->State != InputDevicePresent || device->Types != 0 || device->Asks == INPUT_DEVICES_ASKS ||
            nowMs < device->NextAskMs) {
            continue;
        }
        device->Asks++;
        device->NextAskMs = nowMs + INPUT_DEVICES_ASK_MS;
        *questionOut = (struct InputQuestion) {
            .DeviceId = device->Id,
            .DriverId = device->DriverId,
            .Subscribe = !__IsSubscribed(devices, device->DriverId)
        };
        return true;
    }
    return false;
}

void
InputDevicesSubscribed(
    _InOut_ struct InputDevices* devices,
    _In_    uuid_t               driverId)
{
    // Each driver has a device on the list when it is added, but a device can change its
    // driver. A driver without room here is subscribed to again, which changes nothing.
    if (devices->DriverCount < INPUT_DEVICES_MAX && !__IsSubscribed(devices, driverId)) {
        devices->Drivers[devices->DriverCount++] = driverId;
    }
}
