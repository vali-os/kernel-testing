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
 * Input board test: reads the keyboard and the mouse and logs what they send. A test program,
 * never part of the normal system. testing/sdtransfer_image.py --program inputtest builds it
 * and puts it into a test image. processd starts it during boot as a service. It takes no
 * arguments and needs no capability.
 *
 * It finds the devices the way the Vioarr server will (4.8 of docs/vioarr-design.md):
 * 1. It waits for __QUIET_SECONDS, so that its lines do not get lost between those of the
 *    boot.
 * 2. It registers the events of deviced and of the input contract, and subscribes to deviced.
 *    Only then does it ask for the devices of the input protocol, so a device that comes in
 *    between is not missed.
 * 3. For the time of its options (options.h) it logs each event, or on a screen the moves of
 *    __MOVES_MS together. The event handlers run on the job of the event
 *    loop and only note new devices. The test job subscribes to their drivers and asks for
 *    their types (devices.h).
 *    Two seconds after the start it says what the person at the board has to do with the
 *    devices that were found, and again when a new kind of device comes later.
 * 4. It ends the subscriptions, writes what it saw, and says whether it passed. A keyboard
 *    and a mouse are only checked when they were found.
 *
 * README.md lists the lines.
 */

#include <ctt_input_service_client.h>
#include <ddk/service/service.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/keycodes.h>
#include <os/services/lookup.h>
#include <os/syslog.h>
#include <os/time.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdio.h>
#include <sys_device_service_client.h>
#include <time.h>

#include "devices.h"
#include "key_names.h"
#include "modifiers.h"
#include "options.h"
#include "summary.h"

#define __QUIET_SECONDS   10U
#define __DEVICED_WAIT_MS 10000U

// How long the drivers get to name the types of the devices that are there at the start,
// before the person is told what to do.
#define __INSTRUCT_MS 2000U

// On a screen the moves of this time share one line. A pointer sends more than a hundred events
// in a second.
#define __MOVES_MS 2000U

// The options, which testing/sdtransfer_image.py --arguments builds into the program.
#ifndef INPUTTEST_ARGUMENTS
#define INPUTTEST_ARGUMENTS ""
#endif

// Logs a line at the level that the reader of the options sees.
#define __SAY(...) OSSysLogWrite(g_test.Options.Output == InputOutputScreen ? \
                                 OSSYSLOGLEVEL_DEBUG : OSSYSLOGLEVEL_TRACE, __VA_ARGS__)

// A set of kinds that was never told to the person.
#define __NOTHING_TOLD UINT32_MAX

#define __US_PER_SECOND   1000000U

// Room for the names of all types of a device.
#define __TYPES_BYTES 64U

/** Where the test stands. An event is only looked at while it listens. */
enum __TestState {
    __TestStarting,
    __TestListening,
    __TestEnded
};

/**
 * @brief The test, shared between the test job and the event handlers.
 * Lock: Guards everything below. It is never held over a send.
 * Changed: Signalled when a new device is on the list.
 * Options: Set before the test listens, and read without the lock.
 */
struct __InputTest {
    struct usched_mtx   Lock;
    struct usched_cnd   Changed;
    enum __TestState    State;
    struct InputDevices Devices;
    struct InputSummary Summary;
    struct InputOptions Options;
};

static struct __InputTest g_test;

/////////////////////////////////////////////////////////////////////////////
// The events. Each handler changes the test with the lock held and logs afterwards.

static const char*
__TypeName(
    _In_ enum ctt_input_type type)
{
    switch (type) {
        case CTT_INPUT_TYPE_MOUSE:    return "mouse";
        case CTT_INPUT_TYPE_JOYSTICK: return "joystick";
        case CTT_INPUT_TYPE_GAMEPAD:  return "gamepad";
        case CTT_INPUT_TYPE_KEYBOARD: return "keyboard";
        case CTT_INPUT_TYPE_KEYPAD:   return "keypad";
        default:                      return "unknown type";
    }
}

static void
__OnProtocolDevice(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uuid_t     driverId,
    _In_ const uint16_t   protocolId)
{
    enum InputArrival arrival = InputArrivalKnown;
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    // deviced tells its subscribers about the devices of every protocol.
    if (protocolId != SERVICE_CTT_INPUT_ID) {
        return;
    }

    usched_mtx_lock(&g_test.Lock);
    if (g_test.State == __TestListening) {
        arrival = InputDevicesArrive(&g_test.Devices, deviceId, driverId);
        if (arrival == InputArrivalNew) {
            usched_cnd_notify_all(&g_test.Changed);
        }
    }
    usched_mtx_unlock(&g_test.Lock);

    if (arrival == InputArrivalNew) {
        __SAY("inputtest: device %u: found, driver %u", deviceId, driverId);
    } else if (arrival == InputArrivalNoRoom) {
        ERROR("inputtest: device %u: left out, the list has only room for %u devices", deviceId, INPUT_DEVICES_MAX);
    }
}

static void
__OnDeviceUpdate(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uint8_t    connected)
{
    bool left = false;
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    // deviced only sends connected false (device.gr), for a device of any protocol.
    if (connected) {
        return;
    }
    usched_mtx_lock(&g_test.Lock);
    if (g_test.State == __TestListening) {
        left = InputDevicesLeave(&g_test.Devices, deviceId);
    }
    usched_mtx_unlock(&g_test.Lock);
    if (left) {
        __SAY("inputtest: device %u: gone", deviceId);
    }
}

static void
__OnStats(
    _In_ gracht_client_t*          client,
    _In_ void*                     context,
    _In_ const uuid_t              deviceId,
    _In_ const enum ctt_input_type type)
{
    struct InputDevice* device = NULL;
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    // CTT_INPUT_TYPE_INVALID means that the driver has not finished the setup of the
    // device. The device keeps no type, so it is asked again.
    usched_mtx_lock(&g_test.Lock);
    if (g_test.State == __TestListening) {
        device = InputDevicesFind(&g_test.Devices, deviceId);
        if (device != NULL && type != CTT_INPUT_TYPE_INVALID) {
            device->Types |= 1U << type;
        }
    }
    usched_mtx_unlock(&g_test.Lock);
    if (device == NULL) {
        return;
    }
    if (type == CTT_INPUT_TYPE_INVALID) {
        __SAY("inputtest: device %u: has no type yet", deviceId);
    } else {
        __SAY("inputtest: device %u: is a %s", deviceId, __TypeName(type));
    }
}

static void
__OnButtonEvent(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uint8_t    keyCode,
    _In_ const uint16_t   modifiers)
{
    bool                pressed = (modifiers & VK_MODIFIER_RELEASED) == 0;
    char                heldText[INPUT_MODIFIERS_TEXT_BYTES];
    struct InputDevice* device;
    uint16_t            held;
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    usched_mtx_lock(&g_test.Lock);
    if (g_test.State != __TestListening) {
        usched_mtx_unlock(&g_test.Lock);
        return;
    }
    device = InputDevicesFind(&g_test.Devices, deviceId);
    if (device != NULL) {
        device->Held = InputModifiersAfter(device->Held, keyCode, pressed);
        InputSummaryAddButton(&g_test.Summary, keyCode, pressed);
    }
    held = InputDevicesHeld(&g_test.Devices);
    usched_mtx_unlock(&g_test.Lock);

    if (device == NULL) {
        WARNING("inputtest: device %u: not on the list, key 0x%x with modifiers 0x%04x is not counted", deviceId,
                keyCode, modifiers);
    } else if (InputIsMouseButton(keyCode)) {
        __SAY("inputtest: device %u: button %s %s, modifiers 0x%04x", deviceId, InputButtonName(keyCode),
               pressed ? "pressed" : "released", modifiers);
    } else {
        InputModifiersText(held, heldText, sizeof(heldText));
        __SAY("inputtest: device %u: key %s (0x%02x) %s, modifiers 0x%04x, held %s", deviceId,
               InputKeyName(keyCode), keyCode, pressed ? "pressed" : "released", modifiers, heldText);
    }
}

static void
__OnCursorEvent(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     deviceId,
    _In_ const uint16_t   flags,
    _In_ const int16_t    relX,
    _In_ const int16_t    relY,
    _In_ const int16_t    relZ)
{
    struct InputDevice* device;
    _CRT_UNUSED(client);
    _CRT_UNUSED(context);

    usched_mtx_lock(&g_test.Lock);
    if (g_test.State != __TestListening) {
        usched_mtx_unlock(&g_test.Lock);
        return;
    }
    device = InputDevicesFind(&g_test.Devices, deviceId);
    if (device != NULL) {
        InputSummaryAddPointer(&g_test.Summary, relY, relZ);
        device->Moves.Events++;
        device->Moves.X += relX;
        device->Moves.Y += relY;
        device->Moves.Z += relZ;
    }
    usched_mtx_unlock(&g_test.Lock);

    if (device == NULL) {
        WARNING("inputtest: device %u: not on the list, pointer x %d, y %d, z %d is not counted", deviceId, relX, relY,
                relZ);
    } else if (g_test.Options.Output == InputOutputSerial) {
        __SAY("inputtest: device %u: pointer flags 0x%04x, x %d, y %d, z %d", deviceId, flags, relX, relY, relZ);
    }
}

static const struct sys_device_client_events g_deviceEvents = {
    .protocol_device = __OnProtocolDevice,
    .device_update = __OnDeviceUpdate
};

static const struct ctt_input_client_events g_inputEvents = {
    .stats = __OnStats,
    .button_event = __OnButtonEvent,
    .cursor_event = __OnCursorEvent
};

/////////////////////////////////////////////////////////////////////////////
// The test job.

/** Registers the events and asks deviced for the input devices. */
static oserr_t
__StartListening(void)
{
    struct vali_link_message msg;
    oserr_t                  status;

    if (sys_device_client_register(GetGrachtClient(), &g_deviceEvents) != 0) {
        ERROR("inputtest: registering the events of deviced failed: %i", errno);
        return OS_EPROTOCOL;
    }
    if (ctt_input_client_register(GetGrachtClient(), &g_inputEvents) != 0) {
        ERROR("inputtest: registering the input events failed: %i", errno);
        return OS_EPROTOCOL;
    }
    status = OSServiceWaitForDevice(__DEVICED_WAIT_MS);
    if (status != OS_EOK) {
        ERROR("inputtest: deviced did not come: %u", status);
        return status;
    }

    usched_mtx_lock(&g_test.Lock);
    g_test.State = __TestListening;
    usched_mtx_unlock(&g_test.Lock);

    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    if (sys_device_subscribe(GetGrachtClient(), &msg.base) != 0) {
        ERROR("inputtest: subscribing to deviced failed: %i", errno);
        return OS_EPROTOCOL;
    }
    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(OSServiceGetDevice());
    if (sys_device_get_devices_by_protocol(GetGrachtClient(), &msg.base, SERVICE_CTT_INPUT_ID) != 0) {
        ERROR("inputtest: asking deviced for the input devices failed: %i", errno);
        return OS_EPROTOCOL;
    }
    return OS_EOK;
}

/** Subscribes to a driver when it is new, and asks it for the types of a device. */
static void
__Ask(
    _In_ const struct InputQuestion* question)
{
    struct vali_link_message msg;

    // A send that failed is tried again with the next question for the device.
    if (question->Subscribe) {
        msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(question->DriverId);
        if (ctt_input_subscribe(GetGrachtClient(), &msg.base) != 0) {
            ERROR("inputtest: device %u: subscribing to driver %u failed: %i", question->DeviceId,
                  question->DriverId, errno);
            return;
        }
        usched_mtx_lock(&g_test.Lock);
        InputDevicesSubscribed(&g_test.Devices, question->DriverId);
        usched_mtx_unlock(&g_test.Lock);
    }
    msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(question->DriverId);
    if (ctt_input_stat(GetGrachtClient(), &msg.base, question->DeviceId) != 0) {
        ERROR("inputtest: device %u: asking driver %u for the type failed: %i", question->DeviceId,
              question->DriverId, errno);
    }
}

static oserr_t
__NowMs(
    _Out_ uint64_t* nowOut)
{
    OSTimestamp_t now;
    oserr_t       status;

    status = OSGetTime(OSTimeSource_MONOTONIC, &now);
    if (status != OS_EOK) {
        ERROR("inputtest: reading the monotonic clock failed: %u", status);
        return status;
    }
    *nowOut = (uint64_t)now.Seconds * 1000U + (uint64_t)now.Nanoseconds / 1000000U;
    return OS_EOK;
}

/**
 * @brief Waits until a new device is on the list, or until the next look at the list is due.
 * The caller holds the lock.
 */
static oserr_t
__WaitForChange(
    _In_ uint64_t waitMs)
{
    struct timespec until;

    if (usched_deadline_after_us(waitMs * 1000U, &until) != 0) {
        ERROR("inputtest: the time to wait until could not be read: %i", errno);
        return OS_EUNKNOWN;
    }
    // A wait that ran out is no failure. The caller looks at the clock again.
    (void)usched_cnd_timedwait(&g_test.Changed, &g_test.Lock, &until);
    return OS_EOK;
}

/**
 * The kinds of device that were found so far (summary.h). The caller holds the lock, or the
 * test has ended.
 */
static uint32_t
__FoundKinds(void)
{
    uint32_t types = InputDevicesTypes(&g_test.Devices);
    uint32_t kinds = 0;

    if ((types & (1U << CTT_INPUT_TYPE_KEYBOARD)) != 0) {
        kinds |= INPUT_KIND_KEYBOARD;
    }
    if ((types & (1U << CTT_INPUT_TYPE_MOUSE)) != 0) {
        kinds |= INPUT_KIND_MOUSE;
    }
    return kinds;
}

/** Logs the moves since the last call, one line for each device that moved. */
static void
__LogMoves(void)
{
    struct InputMoves moves;
    uuid_t            deviceId;
    uint32_t          i;

    // An entry stays on the list for good, so the count can be read without the lock.
    for (i = 0; i < g_test.Devices.Count; i++) {
        usched_mtx_lock(&g_test.Lock);
        deviceId = g_test.Devices.Devices[i].Id;
        moves = g_test.Devices.Devices[i].Moves;
        g_test.Devices.Devices[i].Moves = (struct InputMoves) { 0 };
        usched_mtx_unlock(&g_test.Lock);

        if (moves.Events != 0) {
            __SAY("inputtest: device %u: %u pointer events, moved x %d, y %d, z %d", deviceId, moves.Events, moves.X,
                  moves.Y, moves.Z);
        }
    }
}

/** Asks the devices that arrive, until the time of the test is over. */
static void
__Listen(void)
{
    struct InputQuestion question;
    uint64_t             now;
    uint64_t             start;
    uint64_t             end;
    uint64_t             wait;
    uint64_t             nextMoves;
    uint32_t             kinds;
    uint32_t             told = __NOTHING_TOLD;
    bool                 isDue;

    if (__NowMs(&now) != OS_EOK) {
        return;
    }
    start = now;
    end = start + g_test.Options.Seconds * 1000U;
    nextMoves = start + __MOVES_MS;
    while (now < end) {
        usched_mtx_lock(&g_test.Lock);
        isDue = InputDevicesNextQuestion(&g_test.Devices, now, &question);
        if (!isDue) {
            wait = end - now < INPUT_DEVICES_ASK_MS ? end - now : INPUT_DEVICES_ASK_MS;
            if (__WaitForChange(wait) != OS_EOK) {
                usched_mtx_unlock(&g_test.Lock);
                return;
            }
        }
        kinds = __FoundKinds();
        usched_mtx_unlock(&g_test.Lock);

        if (isDue) {
            __Ask(&question);
        }
        if (__NowMs(&now) != OS_EOK) {
            return;
        }
        if (kinds != told && now >= start + __INSTRUCT_MS) {
            __SAY("inputtest: now %s", InputInstruction(kinds));
            told = kinds;
        }
        if (g_test.Options.Output == InputOutputScreen && (now >= nextMoves || now >= end)) {
            __LogMoves();
            nextMoves = now + __MOVES_MS;
        }
    }
}

/** Ends the subscriptions. No handler changes the test any more after this. */
static void
__StopListening(void)
{
    struct vali_link_message msg;
    uint32_t                 i;

    usched_mtx_lock(&g_test.Lock);
    g_test.State = __TestEnded;
    usched_mtx_unlock(&g_test.Lock);

    // Only this job adds drivers, so the list can be read without the lock. A driver that has
    // ended takes no message.
    for (i = 0; i < g_test.Devices.DriverCount; i++) {
        msg = (struct vali_link_message)VALI_MSG_INIT_HANDLE(g_test.Devices.Drivers[i]);
        if (ctt_input_unsubscribe(GetGrachtClient(), &msg.base) != 0) {
            WARNING("inputtest: ending the subscription to driver %u failed: %i", g_test.Devices.Drivers[i], errno);
        }
    }
}

/** Writes the types of a device, for example "keyboard, mouse". */
static void
__TypesText(
    _In_  uint32_t types,
    _Out_ char*    text,
    _In_  size_t   textBytes)
{
    size_t length = 0;
    int    type;

    snprintf(text, textBytes, "type not known");
    for (type = CTT_INPUT_TYPE_MOUSE; type <= CTT_INPUT_TYPE_KEYPAD && length < textBytes; type++) {
        if ((types & (1U << type)) != 0) {
            length += (size_t)snprintf(&text[length], textBytes - length, "%s%s", length != 0 ? ", " : "",
                                       __TypeName((enum ctt_input_type)type));
        }
    }
}

/** Writes what the test saw. The last line says whether it passed. */
static void
__LogSummary(void)
{
    const struct InputDevices* devices = &g_test.Devices;
    const struct InputSummary* summary = &g_test.Summary;
    uint32_t                   kinds = __FoundKinds();
    enum InputVerdict          verdict = InputSummaryVerdict(summary, devices->Count, kinds);
    char                       types[__TYPES_BYTES];
    char                       buttons[INPUT_SUMMARY_BUTTONS_BYTES];
    uint32_t                   i;

    __SAY("inputtest: summary: %u input devices", devices->Count);
    for (i = 0; i < devices->Count; i++) {
        __TypesText(devices->Devices[i].Types, types, sizeof(types));
        __SAY("inputtest: summary: device %u: %s%s", devices->Devices[i].Id, types,
               devices->Devices[i].State == InputDeviceLeft ? ", gone" : "");
    }
    InputSummaryButtons(summary, buttons, sizeof(buttons));
    __SAY("inputtest: summary: %u key events, %u pointer events", summary->Keys, summary->Pointers);
    __SAY("inputtest: summary: mouse buttons: %s, wheel: %s", buttons,
           summary->WheelMoved ? "moved" : "no event");
    if (summary->FirstVertical != 0) {
        __SAY("inputtest: summary: first vertical move: %d, so %s counts as up if the mouse was moved up first",
               summary->FirstVertical, summary->FirstVertical < 0 ? "negative" : "positive");
    } else {
        __SAY("inputtest: summary: first vertical move: none");
    }

    if (verdict == InputVerdictPass) {
        __SAY("inputtest: %s", InputVerdictText(verdict, kinds));
    } else {
        ERROR("inputtest: %s", InputVerdictText(verdict, kinds));
    }
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    if (usched_job_sleep_us((uint64_t)__QUIET_SECONDS * __US_PER_SECOND) != 0) {
        WARNING("inputtest: waiting for the end of the boot failed: %i, starting at once", errno);
    }
    __SAY("inputtest: started, every key and pointer event is logged for %u seconds", g_test.Options.Seconds);

    // A failure is logged. The summary then says that there was no input device.
    if (__StartListening() == OS_EOK) {
        __Listen();
    }
    __StopListening();
    __LogSummary();
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    usched_mtx_init(&g_test.Lock, USCHED_MUTEX_PLAIN);
    usched_cnd_init(&g_test.Changed);
    if (!InputOptionsRead(INPUTTEST_ARGUMENTS, &g_test.Options)) {
        ERROR("inputtest: FAIL: the options \"%s\" are not \"<seconds> [screen]\"", INPUTTEST_ARGUMENTS);
        return;
    }

    // ServiceInitialize must return quickly, so the test runs in its own job.
    if (usched_job_queue(__TestMain, NULL) == UUID_INVALID) {
        ERROR("inputtest: FAIL: the test job could not be queued");
    }
}
