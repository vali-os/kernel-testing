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
 * Input board test: the list of input devices.
 *
 * deviced names each device with the event protocol_device, once as the answer to a question
 * and once more when a driver starts later. A program can get both for one device. The list
 * decides what an event changes, and which question the program sends next:
 * - Every driver gets one subscription, also when it serves several devices.
 * - Every device is asked for its types (stat of the input contract). A driver answers with
 *   no type while it still sets the device up, so the question is sent again until a type
 *   comes, INPUT_DEVICES_ASKS times at most.
 *
 * Nothing here calls the system. The caller holds a lock over every call.
 */

#ifndef __INPUTTEST_DEVICES_H__
#define __INPUTTEST_DEVICES_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stdint.h>

#define INPUT_DEVICES_MAX 32U

// How often a device is asked for its types, and the time between two questions.
#define INPUT_DEVICES_ASKS   10U
#define INPUT_DEVICES_ASK_MS 1000U

enum InputDeviceState {
    InputDevicePresent,
    // The device was removed, or its driver has ended. The entry stays for the summary.
    InputDeviceLeft
};

/**
 * @brief The moves of a device since they were last logged: how many events, and their sums.
 */
struct InputMoves {
    uint32_t Events;
    int32_t  X;
    int32_t  Y;
    int32_t  Z;
};

/**
 * @brief One device.
 * DriverId: The IPC handle of its driver.
 * Types: A bit for each type the driver named, 1 << enum ctt_input_type.
 * Held: The modifier keys that are held on this device (modifiers.h).
 * Asks, NextAskMs: The questions for its types so far, and when the next one is due.
 * Moves: Only used for a screen (options.h).
 */
struct InputDevice {
    uuid_t                Id;
    uuid_t                DriverId;
    enum InputDeviceState State;
    uint32_t              Types;
    uint16_t              Held;
    uint32_t              Asks;
    uint64_t              NextAskMs;
    struct InputMoves     Moves;
};

/**
 * @brief The list. Set it to zero before the first use.
 * Drivers: The drivers that the program has subscribed to.
 */
struct InputDevices {
    struct InputDevice Devices[INPUT_DEVICES_MAX];
    uint32_t           Count;
    uuid_t             Drivers[INPUT_DEVICES_MAX];
    uint32_t           DriverCount;
};

/** What the event protocol_device changed. */
enum InputArrival {
    // The device is new, or it is back, or another driver serves it now.
    InputArrivalNew,
    // The list has the device already.
    InputArrivalKnown,
    // The list has no room.
    InputArrivalNoRoom
};

/**
 * @brief The next thing to ask.
 * Subscribe: The program must subscribe to the driver first.
 */
struct InputQuestion {
    uuid_t DeviceId;
    uuid_t DriverId;
    bool   Subscribe;
};

/** @brief Notes a device that deviced named. */
__EXTERN enum InputArrival
InputDevicesArrive(
    _InOut_ struct InputDevices* devices,
    _In_    uuid_t               deviceId,
    _In_    uuid_t               driverId);

/**
 * @brief Notes a device that left. Its held keys are released, as their release never comes.
 * @return true when the list had the device and it was present.
 */
__EXTERN bool
InputDevicesLeave(
    _InOut_ struct InputDevices* devices,
    _In_    uuid_t               deviceId);

/** @brief Finds a device that is present. Returns NULL when there is none. */
__EXTERN struct InputDevice*
InputDevicesFind(
    _In_ struct InputDevices* devices,
    _In_ uuid_t               deviceId);

/** @brief The modifier keys that are held on any device. */
__EXTERN uint16_t
InputDevicesHeld(
    _In_ const struct InputDevices* devices);

/** @brief The types of all devices, also of those that left. The bits are those of Types. */
__EXTERN uint32_t
InputDevicesTypes(
    _In_ const struct InputDevices* devices);

/**
 * @brief Picks the next question that is due, and counts it.
 * @param nowMs The time on the monotonic clock.
 * @param questionOut Receives the question. Unchanged when there is none.
 * @return true when a question is due.
 */
__EXTERN bool
InputDevicesNextQuestion(
    _InOut_ struct InputDevices*  devices,
    _In_    uint64_t              nowMs,
    _Out_   struct InputQuestion* questionOut);

/** @brief Notes that the subscription to a driver was sent. */
__EXTERN void
InputDevicesSubscribed(
    _InOut_ struct InputDevices* devices,
    _In_    uuid_t               driverId);

#endif //!__INPUTTEST_DEVICES_H__
