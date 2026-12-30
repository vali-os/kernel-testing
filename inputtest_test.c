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
 * Runs the input board test (testing/target/inputtest) on a Linux host.
 *
 * The program is built unchanged. This file stands in for the clock, the jobs, the log, and
 * for deviced and the input drivers. The model of the two services keeps to their rules:
 * - deviced sends protocol_device and device_update only to a program that has subscribed. It
 *   sends protocol_device for every protocol. A question names one protocol and gets one
 *   event for each of its devices that has a driver.
 * - A driver sends events only to a program that has subscribed to it. It answers stat for a
 *   device it does not know, or has not set up yet, with the type INVALID.
 * - A message to a driver that has ended cannot be sent.
 * No event arrives while the program sends or holds the lock. Events arrive while it waits,
 * as on Vali, where the event loop is another job of the same execution unit.
 *
 * The time only moves when the program waits. testing/inputtest_test.py builds and runs it.
 */

#include <ctt_input_service_client.h>
#include <ddk/service/service.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <os/keycodes.h>
#include <os/syslog.h>
#include <os/time.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys_device_service_client.h>
#include <sys/wait.h>
#include <unistd.h>

#include "devices.h"
#include "key_names.h"
#include "modifiers.h"
#include "options.h"
#include "summary.h"

#define __DEVICED      5U
#define __DRIVER_USB   70U
#define __DRIVER_OTHER 71U
#define __KEYBOARD     21U
#define __MOUSE        22U
#define __LATE         30U

#define __MAX_LINES   512U
#define __LINE_BYTES  256U
#define __MAX_DEVICES 48U
#define __MAX_QUEUE   256U

// The program waits this long before it starts, and listens this long. The second build of the
// test has options (inputtest_test.py) and only runs the cases for a screen.
#define __START_MS 10000U
#ifdef INPUTTEST_ARGUMENTS
#define __END_MS   130000U
#define __LEVEL    OSSYSLOGLEVEL_DEBUG
#else
#define __END_MS   70000U
#define __LEVEL    OSSYSLOGLEVEL_TRACE
#endif

#define CHECK(condition) __Check((condition), #condition, __LINE__)

enum ActionKind {
    ActionArrive,       // a driver takes the device
    ActionRemove,       // the device is removed, its driver runs on
    ActionKey,          // button_event: First is the key code, Second the modifiers
    ActionPointer,      // cursor_event: First, Second and Third are x, y and z
    ActionEndDriver     // the process of the driver ends, no message reaches it any more
};

/** Something that happens at a time. */
struct Action {
    uint32_t        AtMs;
    enum ActionKind Kind;
    uuid_t          Device;
    int             First;
    int             Second;
    int             Third;
};

/** A device of the model. ReadyMs: when its driver has set it up. */
struct ModelDevice {
    uuid_t   Id;
    uuid_t   Driver;
    uint16_t Protocol;
    uint32_t Types;
    uint64_t ReadyMs;
    bool     IsPresent;
};

/** An event on its way to the program. */
struct Event {
    enum { EventDevice, EventGone, EventType } Kind;
    uuid_t   Device;
    uuid_t   Driver;
    uint16_t Protocol;
    int      Type;
};

/** Which call of the program fails. */
enum Fault {
    FaultNone,
    FaultDevicedMissing,
    FaultDevicedSubscribe,
    FaultRegister,
    FaultInputSubscribeOnce,
    FaultStatOnce,
    FaultSleep
};

static struct {
    uint64_t             NowMs;
    enum Fault           Fault;
    struct ModelDevice   Devices[__MAX_DEVICES];
    uint32_t             DeviceCount;
    const struct Action* Actions;
    uint32_t             ActionCount;
    uint32_t             NextAction;
    struct Event         Queue[__MAX_QUEUE];
    uint32_t             QueueCount;
    bool                 DevicedSubscribed;
    uint32_t             Subscriptions[2];
    uint32_t             Unsubscriptions[2];
    uint32_t             Stats;
    bool                 DriverEnded;
    bool                 IsLocked;
    char                 Lines[__MAX_LINES][__LINE_BYTES];
    uint32_t             LineCount;
} g_model;

static const struct sys_device_client_events* g_deviceEvents;
static const struct ctt_input_client_events*  g_inputEvents;
static usched_task_fn                         g_entry;
static const char*                            g_case = "";

extern void ServiceInitialize(struct ServiceStartupOptions*);

static void
__Check(bool condition, const char* text, int line)
{
    uint32_t i;

    if (!condition) {
        for (i = 0; i < g_model.LineCount; i++) {
            printf("  %s\n", g_model.Lines[i]);
        }
        printf("FAIL %s: line %i: %s\n", g_case, line, text);
        exit(EXIT_FAILURE);
    }
}

/////////////////////////////////////////////////////////////////////////////
// The system

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    // Only a fault has another level.
    CHECK(level == __LEVEL || level >= OSSYSLOGLEVEL_WARNING);
    CHECK(!g_model.IsLocked && g_model.LineCount < __MAX_LINES);
    va_start(arguments, format);
    CHECK(vsnprintf(g_model.Lines[g_model.LineCount++], __LINE_BYTES, format, arguments) < (int)__LINE_BYTES);
    va_end(arguments);
}

oserr_t
OSGetTime(enum OSTimeSource source, OSTimestamp_t* time)
{
    CHECK(source == OSTimeSource_MONOTONIC);
    time->Seconds = (int64_t)(g_model.NowMs / 1000U);
    time->Nanoseconds = (int64_t)(g_model.NowMs % 1000U) * 1000000;
    return OS_EOK;
}

int
usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    uint64_t end = g_model.NowMs + microseconds / 1000U;

    until->tv_sec = (time_t)(end / 1000U);
    until->tv_nsec = (long)(end % 1000U) * 1000000;
    return 0;
}

int
usched_job_sleep_us(uint64_t microseconds)
{
    CHECK(!g_model.IsLocked);
    if (g_model.Fault == FaultSleep) {
        errno = EIO;
        return -1;
    }
    g_model.NowMs += microseconds / 1000U;
    return 0;
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    (void)argument;
    g_entry = entry;
    return 1;
}

void
usched_mtx_init(struct usched_mtx* mutex, int type)
{
    (void)mutex;
    (void)type;
}

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    (void)mutex;
    CHECK(!g_model.IsLocked);
    g_model.IsLocked = true;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    (void)mutex;
    CHECK(g_model.IsLocked);
    g_model.IsLocked = false;
}

void
usched_cnd_init(struct usched_cnd* condition)
{
    (void)condition;
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    (void)condition;
    CHECK(g_model.IsLocked);
}

/////////////////////////////////////////////////////////////////////////////
// deviced and the drivers

static struct ModelDevice*
__FindDevice(uuid_t id)
{
    uint32_t i;

    for (i = 0; i < g_model.DeviceCount; i++) {
        if (g_model.Devices[i].Id == id) {
            return &g_model.Devices[i];
        }
    }
    return NULL;
}

static void
__AddDevice(uuid_t id, uuid_t driver, uint16_t protocol, uint32_t types, bool isPresent)
{
    CHECK(g_model.DeviceCount < __MAX_DEVICES);
    g_model.Devices[g_model.DeviceCount++] = (struct ModelDevice) {
        .Id = id, .Driver = driver, .Protocol = protocol, .Types = types, .IsPresent = isPresent
    };
}

static void
__Send(struct Event event)
{
    CHECK(g_model.QueueCount < __MAX_QUEUE);
    g_model.Queue[g_model.QueueCount++] = event;
}

static uint32_t
__DriverIndex(uuid_t driver)
{
    CHECK(driver == __DRIVER_USB || driver == __DRIVER_OTHER);
    return driver - __DRIVER_USB;
}

/** Hands the program every event that is on its way. A handler may cause no new one. */
static bool
__DeliverQueue(void)
{
    uint32_t count = g_model.QueueCount;
    uint32_t i;

    for (i = 0; i < count; i++) {
        const struct Event* event = &g_model.Queue[i];

        switch (event->Kind) {
            case EventDevice:
                g_deviceEvents->protocol_device(NULL, NULL, event->Device, event->Driver, event->Protocol);
                break;
            case EventGone:
                g_deviceEvents->device_update(NULL, NULL, event->Device, 0);
                break;
            case EventType:
                g_inputEvents->stats(NULL, NULL, event->Device, (enum ctt_input_type)event->Type);
                break;
        }
    }
    CHECK(g_model.QueueCount == count);
    g_model.QueueCount = 0;
    return count != 0;
}

static void
__Act(const struct Action* action)
{
    struct ModelDevice* device = __FindDevice(action->Device);
    bool                hears;

    CHECK(device != NULL);
    hears = device->Protocol == SERVICE_CTT_INPUT_ID && g_model.Subscriptions[__DriverIndex(device->Driver)] != 0;
    switch (action->Kind) {
        case ActionArrive:
            device->IsPresent = true;
            if (g_model.DevicedSubscribed) {
                __Send((struct Event) { EventDevice, device->Id, device->Driver, device->Protocol, 0 });
            }
            break;
        case ActionRemove:
            device->IsPresent = false;
            if (g_model.DevicedSubscribed) {
                __Send((struct Event) { EventGone, device->Id, 0, 0, 0 });
            }
            break;
        case ActionKey:
            if (hears) {
                g_inputEvents->button_event(NULL, NULL, device->Id, (uint8_t)action->First, (uint16_t)action->Second);
            }
            break;
        case ActionPointer:
            if (hears) {
                g_inputEvents->cursor_event(NULL, NULL, device->Id, 0, (int16_t)action->First, (int16_t)action->Second,
                                            (int16_t)action->Third);
            }
            break;
        case ActionEndDriver:
            g_model.DriverEnded = true;
            break;
    }
}

/** Waits: the next event or the next action ends the wait, or its time runs out. */
int
usched_cnd_timedwait(struct usched_cnd* condition, struct usched_mtx* mutex, const struct timespec* restrict until)
{
    uint64_t untilMs = (uint64_t)until->tv_sec * 1000U + (uint64_t)until->tv_nsec / 1000000U;
    bool     delivered;

    (void)condition;
    CHECK(g_model.IsLocked && untilMs > g_model.NowMs);
    usched_mtx_unlock(mutex);
    delivered = __DeliverQueue();
    if (!delivered && g_model.NextAction < g_model.ActionCount &&
        g_model.Actions[g_model.NextAction].AtMs <= untilMs) {
        if (g_model.Actions[g_model.NextAction].AtMs > g_model.NowMs) {
            g_model.NowMs = g_model.Actions[g_model.NextAction].AtMs;
        }
        __Act(&g_model.Actions[g_model.NextAction++]);
        delivered = true;
    }
    usched_mtx_lock(mutex);
    if (delivered) {
        return 0;
    }
    g_model.NowMs = untilMs;
    errno = ETIME;
    return -1;
}

gracht_client_t*
GetGrachtClient(void)
{
    return (gracht_client_t*)&g_model;
}

oserr_t
OSServiceWaitForDevice(size_t timeout)
{
    CHECK(timeout != 0);
    return g_model.Fault == FaultDevicedMissing ? OS_ETIMEOUT : OS_EOK;
}

uuid_t
OSServiceGetDevice(void)
{
    return __DEVICED;
}

/** The receiver of a message. A message must not be sent with the lock held. */
static uuid_t
__Receiver(gracht_client_t* client, const struct gracht_message_context* context)
{
    const struct vali_link_message* message = (const struct vali_link_message*)context;

    CHECK(client == GetGrachtClient() && !g_model.IsLocked);
    CHECK(message->address.Type == IPC_ADDRESS_HANDLE);
    return message->address.Data.GlobalHandleID;
}

static int
__Refuse(void)
{
    errno = EPIPE;
    return -1;
}

int
sys_device_client_register(gracht_client_t* client, const struct sys_device_client_events* events)
{
    (void)client;
    if (g_model.Fault == FaultRegister) {
        return __Refuse();
    }
    g_deviceEvents = events;
    return 0;
}

int
ctt_input_client_register(gracht_client_t* client, const struct ctt_input_client_events* events)
{
    (void)client;
    g_inputEvents = events;
    return 0;
}

int
sys_device_subscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    CHECK(__Receiver(client, context) == __DEVICED && g_deviceEvents != NULL);
    if (g_model.Fault == FaultDevicedSubscribe) {
        return __Refuse();
    }
    g_model.DevicedSubscribed = true;
    return 0;
}

int
sys_device_get_devices_by_protocol(gracht_client_t* client, struct gracht_message_context* context,
    const uint16_t protocolId)
{
    uint32_t i;

    // A device that comes after the answer would be missed without the subscription.
    CHECK(__Receiver(client, context) == __DEVICED && g_model.DevicedSubscribed);
    for (i = 0; i < g_model.DeviceCount; i++) {
        const struct ModelDevice* device = &g_model.Devices[i];

        if (device->IsPresent && device->Protocol == protocolId) {
            __Send((struct Event) { EventDevice, device->Id, device->Driver, device->Protocol, 0 });
        }
    }
    return 0;
}

int
ctt_input_subscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    uint32_t index = __DriverIndex(__Receiver(client, context));

    CHECK(g_inputEvents != NULL);
    if (g_model.Fault == FaultInputSubscribeOnce) {
        g_model.Fault = FaultNone;
        return __Refuse();
    }
    g_model.Subscriptions[index]++;
    return 0;
}

int
ctt_input_unsubscribe(gracht_client_t* client, struct gracht_message_context* context)
{
    uint32_t index = __DriverIndex(__Receiver(client, context));

    if (g_model.DriverEnded && index == 0) {
        return __Refuse();
    }
    CHECK(g_model.Subscriptions[index] != 0);
    g_model.Unsubscriptions[index]++;
    return 0;
}

int
ctt_input_stat(gracht_client_t* client, struct gracht_message_context* context, const uuid_t deviceId)
{
    uuid_t                    driver = __Receiver(client, context);
    const struct ModelDevice* device = __FindDevice(deviceId);
    int                       type;

    CHECK(device != NULL && device->Driver == driver);
    if (g_model.Fault == FaultStatOnce) {
        g_model.Fault = FaultNone;
        return __Refuse();
    }
    // The answer is an event, which only a subscriber gets a handler for.
    CHECK(g_model.Subscriptions[__DriverIndex(driver)] != 0);
    g_model.Stats++;
    if (!device->IsPresent || g_model.NowMs < device->ReadyMs) {
        __Send((struct Event) { EventType, deviceId, 0, 0, CTT_INPUT_TYPE_INVALID });
        return 0;
    }
    for (type = CTT_INPUT_TYPE_MOUSE; type <= CTT_INPUT_TYPE_KEYPAD; type++) {
        if ((device->Types & (1U << type)) != 0) {
            __Send((struct Event) { EventType, deviceId, 0, 0, type });
        }
    }
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// The runs of the whole program

static uint32_t
__Count(const char* text)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < g_model.LineCount; i++) {
        count += strstr(g_model.Lines[i], text) != NULL;
    }
    return count;
}

static const char*
__LastLine(void)
{
    CHECK(g_model.LineCount != 0);
    return g_model.Lines[g_model.LineCount - 1U];
}

static void
__Run(const struct Action* actions, uint32_t count)
{
    g_model.Actions = actions;
    g_model.ActionCount = count;
    ServiceInitialize(NULL);
    CHECK(g_entry != NULL && g_model.LineCount == 0);
    g_entry(NULL, NULL);
    CHECK(!g_model.IsLocked);
}

#define RUN(...) \
    __Run((const struct Action[]) { __VA_ARGS__ }, \
          sizeof((const struct Action[]) { __VA_ARGS__ }) / sizeof(struct Action))

static void
__AddKeyboardAndMouse(void)
{
    __AddDevice(__KEYBOARD, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_KEYBOARD, true);
    __AddDevice(__MOUSE, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_MOUSE, true);
}

// What the person at the board is asked to do, as the HID driver reports it. Shift carries its
// own bit, and the key a that is pressed meanwhile carries none.
static void
__TestGoodRun(void)
{
    __AddKeyboardAndMouse();
    // A device of another protocol, which arrives while the program listens.
    __AddDevice(90U, __DRIVER_OTHER, SERVICE_CTT_INPUT_ID + 1, 0, false);
    RUN({ 12000, ActionArrive, 90U, 0, 0, 0 },
        { 15000, ActionKey, __KEYBOARD, VK_A, 0, 0 },
        { 15100, ActionKey, __KEYBOARD, VK_A, VK_MODIFIER_RELEASED, 0 },
        { 16000, ActionKey, __KEYBOARD, VK_LSHIFT, VK_MODIFIER_LSHIFT, 0 },
        { 16100, ActionKey, __KEYBOARD, VK_A, 0, 0 },
        { 16200, ActionKey, __KEYBOARD, VK_A, VK_MODIFIER_RELEASED, 0 },
        { 16300, ActionKey, __KEYBOARD, VK_LSHIFT, VK_MODIFIER_LSHIFT | VK_MODIFIER_RELEASED, 0 },
        { 17000, ActionKey, __KEYBOARD, VK_HOME, 0, 0 },
        { 20000, ActionPointer, __MOUSE, 2, 0, 0 },
        { 20010, ActionPointer, __MOUSE, 1, -3, 0 },
        { 20020, ActionPointer, __MOUSE, 0, 4, 0 },
        { 21000, ActionKey, __MOUSE, VK_LBUTTON, 0, 0 },
        { 21100, ActionKey, __MOUSE, VK_LBUTTON, VK_MODIFIER_RELEASED, 0 },
        { 22000, ActionPointer, __MOUSE, 0, 0, -1 },
        { __END_MS + 1000U, ActionKey, __KEYBOARD, VK_B, 0, 0 });

    CHECK(__Count("started, every key and pointer event is logged for 60 seconds") == 1U);
    CHECK(__Count("inputtest: now ") == 1U);
    CHECK(__Count("inputtest: now press a, shift+a, Home and Delete. Then move the mouse up, press its left button and "
                  "turn the wheel") == 1U);
    CHECK(__Count("inputtest: device 21: found, driver 70") == 1U);
    CHECK(__Count("inputtest: device 21: is a keyboard") == 1U);
    CHECK(__Count("inputtest: device 22: is a mouse") == 1U);
    CHECK(__Count("device 90") == 0);
    CHECK(__Count("inputtest: device 21: key VK_A (0x11) pressed, modifiers 0x0000, held none") == 1U);
    CHECK(__Count("inputtest: device 21: key VK_A (0x11) released, modifiers 0x1000, held none") == 1U);
    CHECK(__Count("inputtest: device 21: key VK_LSHIFT (0x50) pressed, modifiers 0x0001, held shift") == 1U);
    CHECK(__Count("inputtest: device 21: key VK_A (0x11) pressed, modifiers 0x0000, held shift") == 1U);
    CHECK(__Count("inputtest: device 21: key VK_A (0x11) released, modifiers 0x1000, held shift") == 1U);
    CHECK(__Count("inputtest: device 21: key VK_LSHIFT (0x50) released, modifiers 0x1001, held none") == 1U);
    CHECK(__Count("inputtest: device 21: key VK_HOME (0x42) pressed") == 1U);
    CHECK(__Count("inputtest: device 22: pointer flags 0x0000, x 1, y -3, z 0") == 1U);
    CHECK(__Count("inputtest: device 22: button left pressed, modifiers 0x0000") == 1U);
    CHECK(__Count("inputtest: device 22: button left released, modifiers 0x1000") == 1U);
    CHECK(__Count("inputtest: summary: 2 input devices") == 1U);
    CHECK(__Count("inputtest: summary: device 21: keyboard") == 1U);
    CHECK(__Count("inputtest: summary: device 22: mouse") == 1U);
    CHECK(__Count("inputtest: summary: 7 key events, 4 pointer events") == 1U);
    CHECK(__Count("inputtest: summary: mouse buttons: left, wheel: moved") == 1U);
    CHECK(__Count("inputtest: summary: first vertical move: -3, so negative counts as up") == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: PASS (keyboard and mouse)") == 0);

    // One subscription for the driver of both devices, and one question for each device.
    CHECK(g_model.NowMs == __END_MS && g_model.Subscriptions[0] == 1U && g_model.Subscriptions[1] == 0);
    CHECK(g_model.Unsubscriptions[0] == 1U && g_model.Stats == 2U);

    // Nothing is written after the last line, whatever still arrives.
    g_inputEvents->button_event(NULL, NULL, __KEYBOARD, VK_A, 0);
    g_inputEvents->cursor_event(NULL, NULL, __MOUSE, 0, 1, 1, 0);
    g_inputEvents->stats(NULL, NULL, __MOUSE, CTT_INPUT_TYPE_MOUSE);
    g_deviceEvents->device_update(NULL, NULL, __MOUSE, 0);
    g_deviceEvents->protocol_device(NULL, NULL, 77U, __DRIVER_USB, SERVICE_CTT_INPUT_ID);
    CHECK(strcmp(__LastLine(), "inputtest: PASS (keyboard and mouse)") == 0);
}

// The mouse arrives later, with another driver, and the keyboard leaves with shift held.
static void
__TestArriveAndLeave(void)
{
    __AddDevice(__KEYBOARD, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_KEYBOARD, true);
    __AddDevice(__LATE, __DRIVER_OTHER, SERVICE_CTT_INPUT_ID,
                (1U << CTT_INPUT_TYPE_KEYBOARD) | (1U << CTT_INPUT_TYPE_MOUSE), false);
    RUN({ 15000, ActionKey, __KEYBOARD, VK_RSHIFT, VK_MODIFIER_RSHIFT, 0 },
        { 20000, ActionArrive, __LATE, 0, 0, 0 },
        { 22000, ActionKey, __LATE, VK_A, 0, 0 },
        { 25000, ActionRemove, __KEYBOARD, 0, 0, 0 },
        { 26000, ActionKey, __LATE, VK_C, 0, 0 },
        { 27000, ActionKey, __KEYBOARD, VK_D, 0, 0 },
        { 28000, ActionPointer, __LATE, 0, 5, 0 });

    CHECK(__Count("device 30: found, driver 71") == 1U && __Count("device 30: is a mouse") == 1U);
    // The person is told again when the first mouse comes.
    CHECK(__Count("inputtest: now ") == 2U);
    CHECK(__Count("inputtest: now press a, shift+a, Home and Delete on the keyboard") == 1U);
    CHECK(__Count("inputtest: now press a, shift+a, Home and Delete. Then move the mouse up") == 1U);
    // Shift on one keyboard counts for a key on another one, until that keyboard is gone.
    CHECK(__Count("device 30: key VK_A (0x11) pressed, modifiers 0x0000, held shift") == 1U);
    CHECK(__Count("device 21: gone") == 1U);
    CHECK(__Count("device 30: key VK_C (0x13) pressed, modifiers 0x0000, held none") == 1U);
    CHECK(__Count("device 21: not on the list, key 0x14 with modifiers 0x0000 is not counted") == 1U);
    CHECK(__Count("summary: 3 key events, 1 pointer events") == 1U);
    CHECK(__Count("summary: device 21: keyboard, gone") == 1U);
    CHECK(__Count("summary: device 30: mouse, keyboard") == 1U);
    CHECK(__Count("mouse buttons: none, wheel: no event") == 1U);
    CHECK(__Count("first vertical move: 5, so positive counts as up") == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: PASS (keyboard and mouse)") == 0);
    CHECK(g_model.Subscriptions[0] == 1U && g_model.Subscriptions[1] == 1U);
    CHECK(g_model.Unsubscriptions[0] == 1U && g_model.Unsubscriptions[1] == 1U);
}

// A driver answers "no type" until it has set the device up.
static void
__TestLateType(void)
{
    __AddKeyboardAndMouse();
    g_model.Devices[0].ReadyMs = 13500U;
    RUN({ 15000, ActionKey, __KEYBOARD, VK_A, 0, 0 });
    CHECK(__Count("device 21: is a no type") == 0 && __Count("device 21: has no type yet") == 4U);
    CHECK(__Count("device 21: is a keyboard") == 1U && __Count("summary: device 21: keyboard") == 1U);
    CHECK(g_model.Stats == 6U);
    CHECK(strcmp(__LastLine(), "inputtest: FAIL: no pointer event") == 0);
}

// A driver that never names a type is not asked for ever.
static void
__TestNoType(void)
{
    __AddDevice(__MOUSE, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 0, true);
    RUN({ 15000, ActionPointer, __MOUSE, 1, 1, 0 });
    CHECK(g_model.Stats == INPUT_DEVICES_ASKS && __Count("summary: device 22: type not known") == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: FAIL: no keyboard and no mouse among the input devices") == 0);
}

static void
__TestNoDevice(void)
{
    __AddDevice(90U, __DRIVER_OTHER, SERVICE_CTT_INPUT_ID + 1, 0, true);
    __Run(NULL, 0);
    CHECK(g_model.NowMs == __END_MS && __Count("summary: 0 input devices") == 1U);
    CHECK(__Count("first vertical move: none") == 1U);
    CHECK(__Count("inputtest: now plug in a keyboard or a mouse, none was found yet") == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: FAIL: no input device") == 0);
}

// Only a mouse is there. A key is not asked for, and the pass says so.
static void
__TestMouseOnly(void)
{
    __AddDevice(__MOUSE, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_MOUSE, true);
    RUN({ 15000, ActionPointer, __MOUSE, 0, -2, 0 });
    CHECK(__Count("inputtest: now ") == 1U);
    CHECK(__Count("inputtest: now move the mouse up, press its left button and turn the wheel") == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: PASS (mouse only, no keyboard was found)") == 0);
}

// A mouse that only sends its button does not pass.
static void
__TestMouseSilent(void)
{
    __AddDevice(__MOUSE, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_MOUSE, true);
    RUN({ 15000, ActionKey, __MOUSE, VK_LBUTTON, 0, 0 });
    CHECK(strcmp(__LastLine(), "inputtest: FAIL: no pointer event") == 0);
}

static void
__TestKeyboardOnly(void)
{
    __AddDevice(__KEYBOARD, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_KEYBOARD, true);
    RUN({ 15000, ActionKey, __KEYBOARD, VK_A, 0, 0 });
    CHECK(__Count("inputtest: now ") == 1U && __Count("inputtest: now press a, shift+a, Home and Delete on the") == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: PASS (keyboard only, no mouse was found)") == 0);
}

static void
__TestKeyboardSilent(void)
{
    __AddDevice(__KEYBOARD, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_KEYBOARD, true);
    __Run(NULL, 0);
    CHECK(strcmp(__LastLine(), "inputtest: FAIL: no key event") == 0);
}

// A keyboard that comes late is asked for as well, also after it has left.
static void
__TestLateKeyboardSilent(void)
{
    __AddDevice(__MOUSE, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_MOUSE, true);
    __AddDevice(__LATE, __DRIVER_OTHER, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_KEYBOARD, false);
    RUN({ 15000, ActionPointer, __MOUSE, 1, 1, 0 },
        { 30000, ActionArrive, __LATE, 0, 0, 0 },
        { 40000, ActionRemove, __LATE, 0, 0, 0 });
    CHECK(__Count("inputtest: now ") == 2U);
    CHECK(strcmp(__LastLine(), "inputtest: FAIL: no key event") == 0);
}

// A mouse button is neither a key nor a move.
static void
__TestButtonIsNoKey(void)
{
    __AddKeyboardAndMouse();
    RUN({ 15000, ActionKey, __MOUSE, VK_RBUTTON, 0, 0 },
        { 15100, ActionPointer, __MOUSE, 3, 0, 0 });
    CHECK(__Count("mouse buttons: right, wheel: no event") == 1U && __Count("0 key events, 1 pointer events") == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: FAIL: no key event") == 0);
}

static void
__TestFaults(void)
{
    static const char* lines[] = {
        [FaultDevicedMissing] = "deviced did not come: ",
        [FaultDevicedSubscribe] = "subscribing to deviced failed: ",
        [FaultRegister] = "registering the events of deviced failed: "
    };

    CHECK(__Count(lines[g_model.Fault]) == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: FAIL: no input device") == 0);
}

static void
__RunFault(enum Fault fault)
{
    __AddKeyboardAndMouse();
    g_model.Fault = fault;
    __Run(NULL, 0);
}

static void __TestDevicedMissing(void)   { __RunFault(FaultDevicedMissing); __TestFaults(); }
static void __TestDevicedSubscribe(void) { __RunFault(FaultDevicedSubscribe); __TestFaults(); }
static void __TestRegister(void)         { __RunFault(FaultRegister); __TestFaults(); }

// A question that could not be sent is sent again a second later.
static void
__TestRetry(void)
{
    const char* line = g_model.Fault == FaultStatOnce ? "asking driver 70 for the type failed"
                                                      : "subscribing to driver 70 failed";

    __AddKeyboardAndMouse();
    RUN({ 15000, ActionKey, __KEYBOARD, VK_A, 0, 0 },
        { 15100, ActionPointer, __MOUSE, 1, 1, 0 });
    CHECK(__Count(line) == 1U);
    CHECK(g_model.Subscriptions[0] == 1U && __Count("device 21: is a keyboard") == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: PASS (keyboard and mouse)") == 0);
}

static void __TestSubscribeRetry(void) { g_model.Fault = FaultInputSubscribeOnce; __TestRetry(); }
static void __TestStatRetry(void)      { g_model.Fault = FaultStatOnce; __TestRetry(); }

// Without the first wait the test starts at once and still takes 60 seconds.
static void
__TestSleep(void)
{
    __RunFault(FaultSleep);
    CHECK(__Count("starting at once") == 1U && g_model.NowMs == __END_MS - __START_MS);
}

// The driver ends. Its last message cannot be sent, and the summary still comes.
static void
__TestDriverEnds(void)
{
    __AddKeyboardAndMouse();
    RUN({ 15000, ActionKey, __KEYBOARD, VK_A, 0, 0 },
        { 15100, ActionPointer, __MOUSE, 1, 1, 0 },
        { 16000, ActionEndDriver, __KEYBOARD, 0, 0, 0 });
    CHECK(__Count("ending the subscription to driver 70 failed") == 1U);
    CHECK(strcmp(__LastLine(), "inputtest: PASS (keyboard and mouse)") == 0);
}

/////////////////////////////////////////////////////////////////////////////
// The parts alone

static void
__TestKeyNames(void)
{
    uint32_t code;

    CHECK(strcmp(InputKeyName(VK_0), "VK_0") == 0 && strcmp(InputKeyName(VK_Z), "VK_Z") == 0);
    CHECK(strcmp(InputKeyName(VK_DELETE), "VK_DELETE") == 0 && strcmp(InputKeyName(VK_XBUTTON7), "VK_XBUTTON7") == 0);
    for (code = 0; code <= UINT8_MAX; code++) {
        bool isKey = code != VK_INVALID && code < VK_KEYCOUNT;
        CHECK((strcmp(InputKeyName((uint8_t)code), "unknown") != 0) == isKey);
    }
}

static void
__TestModifiers(void)
{
    static const struct {
        uint8_t     Key;
        uint16_t    Bit;
        const char* Text;
    } keys[] = {
        { VK_LSHIFT, VK_MODIFIER_LSHIFT, "shift" },     { VK_RSHIFT, VK_MODIFIER_RSHIFT, "shift" },
        { VK_LCONTROL, VK_MODIFIER_LCTRL, "control" },  { VK_RCONTROL, VK_MODIFIER_RCTRL, "control" },
        { VK_LALT, VK_MODIFIER_LALT, "alt" },           { VK_RALT, VK_MODIFIER_RALT, "alt" }
    };
    char     text[INPUT_MODIFIERS_TEXT_BYTES];
    uint16_t held = 0;
    uint32_t i;

    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        CHECK(InputModifiersAfter(0, keys[i].Key, true) == keys[i].Bit);
        CHECK(InputModifiersAfter(0x3F, keys[i].Key, false) == (0x3F & ~keys[i].Bit));
        InputModifiersText(keys[i].Bit, text, sizeof(text));
        CHECK(strcmp(text, keys[i].Text) == 0);
        held = InputModifiersAfter(held, keys[i].Key, true);
    }
    InputModifiersText(held, text, sizeof(text));
    CHECK(held == 0x3F && strcmp(text, "shift+control+alt") == 0);

    // One of two shift keys is released, so shift is still held.
    held = InputModifiersAfter(held, VK_LSHIFT, false);
    InputModifiersText(held & (VK_MODIFIER_LSHIFT | VK_MODIFIER_RSHIFT), text, sizeof(text));
    CHECK(strcmp(text, "shift") == 0);
    CHECK(InputModifiersAfter(held, VK_A, true) == held && InputModifiersAfter(held, VK_CAPSLOCK, true) == held);
    InputModifiersText(VK_MODIFIER_LSHIFT | VK_MODIFIER_RALT, text, sizeof(text));
    CHECK(strcmp(text, "shift+alt") == 0);
    InputModifiersText(VK_MODIFIER_RCTRL | VK_MODIFIER_LALT, text, sizeof(text));
    CHECK(strcmp(text, "control+alt") == 0);
    InputModifiersText(0, text, sizeof(text));
    CHECK(strcmp(text, "none") == 0);
}

static void
__TestDeviceList(void)
{
    static struct InputDevices devices;
    struct InputQuestion       question;
    uint32_t                   i;

    // The answer and the broadcast name the same device.
    CHECK(InputDevicesArrive(&devices, 1U, 70U) == InputArrivalNew);
    CHECK(InputDevicesArrive(&devices, 1U, 70U) == InputArrivalKnown && devices.Count == 1U);
    CHECK(InputDevicesNextQuestion(&devices, 0, &question) && question.DeviceId == 1U && question.Subscribe);
    InputDevicesSubscribed(&devices, 70U);
    InputDevicesSubscribed(&devices, 70U);
    CHECK(devices.DriverCount == 1U);

    // The next question is due after a second, and none once the type is known.
    CHECK(!InputDevicesNextQuestion(&devices, INPUT_DEVICES_ASK_MS - 1U, &question));
    CHECK(InputDevicesNextQuestion(&devices, INPUT_DEVICES_ASK_MS, &question) && !question.Subscribe);
    InputDevicesFind(&devices, 1U)->Types = 1U << CTT_INPUT_TYPE_KEYBOARD;
    CHECK(!InputDevicesNextQuestion(&devices, 100000U, &question));

    // The device comes back with another driver. It is asked again and nothing is held.
    InputDevicesFind(&devices, 1U)->Held = VK_MODIFIER_LSHIFT;
    CHECK(InputDevicesArrive(&devices, 1U, 71U) == InputArrivalNew && devices.Count == 1U);
    CHECK(InputDevicesHeld(&devices) == 0);
    CHECK(InputDevicesNextQuestion(&devices, 100000U, &question) && question.DriverId == 71U && question.Subscribe);

    // It leaves once. Without a driver nobody can answer, so no question is due.
    CHECK(InputDevicesLeave(&devices, 1U) && !InputDevicesLeave(&devices, 1U));
    CHECK(!InputDevicesLeave(&devices, 99U) && InputDevicesFind(&devices, 1U) == NULL);
    CHECK(!InputDevicesNextQuestion(&devices, 200000U, &question));
    CHECK(InputDevicesArrive(&devices, 1U, 71U) == InputArrivalNew && InputDevicesFind(&devices, 1U) != NULL);

    for (i = 2U; i <= INPUT_DEVICES_MAX; i++) {
        CHECK(InputDevicesArrive(&devices, i, 70U) == InputArrivalNew);
    }
    CHECK(InputDevicesArrive(&devices, i, 70U) == InputArrivalNoRoom && devices.Count == INPUT_DEVICES_MAX);
    for (i = 0; i < 2U * INPUT_DEVICES_MAX; i++) {
        InputDevicesSubscribed(&devices, 100U + i);
    }
    CHECK(devices.DriverCount == INPUT_DEVICES_MAX);
}

static void
__TestSummary(void)
{
    struct InputSummary summary = { 0 };
    char                text[INPUT_SUMMARY_BUTTONS_BYTES];
    int                 code;

    // Without a device the other failures say nothing. A kind that was not found is not
    // asked for.
    CHECK(InputSummaryVerdict(&summary, 0, 0) == InputVerdictNoDevice);
    CHECK(InputSummaryVerdict(&summary, 1U, 0) == InputVerdictNoKind);
    CHECK(InputSummaryVerdict(&summary, 1U, INPUT_KIND_KEYBOARD) == InputVerdictNoKey);
    CHECK(InputSummaryVerdict(&summary, 1U, INPUT_KIND_MOUSE) == InputVerdictNoPointer);
    CHECK(InputSummaryVerdict(&summary, 2U, INPUT_KIND_KEYBOARD | INPUT_KIND_MOUSE) == InputVerdictNoKey);
    summary.Keys = 1U;
    CHECK(InputSummaryVerdict(&summary, 1U, INPUT_KIND_KEYBOARD) == InputVerdictPass);
    CHECK(InputSummaryVerdict(&summary, 2U, INPUT_KIND_KEYBOARD | INPUT_KIND_MOUSE) == InputVerdictNoPointer);
    summary.Pointers = 1U;
    CHECK(InputSummaryVerdict(&summary, 2U, INPUT_KIND_KEYBOARD | INPUT_KIND_MOUSE) == InputVerdictPass);
    CHECK(InputSummaryVerdict(&summary, 1U, 0) == InputVerdictNoKind);
    CHECK(InputSummaryVerdict(&summary, 0, 0) == InputVerdictNoDevice);

    CHECK(!InputIsMouseButton(VK_LBUTTON - 1) && InputIsMouseButton(VK_LBUTTON));
    CHECK(InputIsMouseButton(VK_XBUTTON7) && !InputIsMouseButton(VK_XBUTTON7 + 1));

    // A release alone is no press.
    InputSummaryAddButton(&summary, VK_MBUTTON, false);
    CHECK(summary.Buttons == 0 && summary.Keys == 1U);
    for (code = VK_LBUTTON; code <= VK_XBUTTON7; code++) {
        InputSummaryAddButton(&summary, (uint8_t)code, true);
    }
    InputSummaryButtons(&summary, text, sizeof(text));
    CHECK(strcmp(text, "left, middle, right, extra 0, extra 1, extra 2, extra 3, extra 4, extra 5, extra 6, extra 7") ==
          0);
}

static void
__TestOptions(void)
{
    static const char*  bad[] = { "0", "3601", "screen", "60 ", "60  screen", "60 screens", "-5", " 60", "60s",
                                  "99999999999999999999" };
    struct InputOptions options;
    uint32_t            i;

    CHECK(InputOptionsRead("", &options) && options.Seconds == 60U && options.Output == InputOutputSerial);
    CHECK(InputOptionsRead("5", &options) && options.Seconds == 5U && options.Output == InputOutputSerial);
    CHECK(InputOptionsRead("3600 screen", &options) && options.Seconds == 3600U &&
          options.Output == InputOutputScreen);
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(!InputOptionsRead(bad[i], &options));
        CHECK(options.Seconds == 60U && options.Output == InputOutputSerial);
    }
}

#ifdef INPUTTEST_ARGUMENTS
// On a screen the moves of two seconds share a line for each device. Keys and buttons do not.
static void
__TestScreen(void)
{
    __AddKeyboardAndMouse();
    __AddDevice(__LATE, __DRIVER_USB, SERVICE_CTT_INPUT_ID, 1U << CTT_INPUT_TYPE_MOUSE, true);
    RUN({ 15000, ActionPointer, __MOUSE, 2, -3, 0 },
        { 15010, ActionPointer, __MOUSE, 5, -4, 0 },
        { 15020, ActionPointer, __LATE, -1, 0, 1 },
        { 15030, ActionKey, __MOUSE, VK_LBUTTON, 0, 0 },
        { 15040, ActionKey, __KEYBOARD, VK_A, 0, 0 },
        { 60000, ActionPointer, __MOUSE, 7, 7, 0 },
        { 129990, ActionPointer, __MOUSE, 9, 0, 0 });

    CHECK(__Count("is logged for 120 seconds") == 1U && g_model.NowMs == __END_MS);
    CHECK(__Count("pointer flags") == 0 && __Count("pointer events, moved") == 4U);
    CHECK(__Count("device 22: 2 pointer events, moved x 7, y -7, z 0") == 1U);
    CHECK(__Count("device 30: 1 pointer events, moved x -1, y 0, z 1") == 1U);
    CHECK(__Count("device 22: 1 pointer events, moved x 7, y 7, z 0") == 1U);
    // The last moves are not lost.
    CHECK(__Count("device 22: 1 pointer events, moved x 9, y 0, z 0") == 1U);
    CHECK(__Count("button left pressed") == 1U && __Count("key VK_A (0x11) pressed") == 1U);
    CHECK(__Count("summary: 1 key events, 5 pointer events") == 1U);
}
#endif

int
main(void)
{
    static const struct {
        const char* Name;
        void        (*Run)(void);
    } cases[] = {
#ifdef INPUTTEST_ARGUMENTS
        { "screen", __TestScreen }
#else
        { "options", __TestOptions },
        { "key-names", __TestKeyNames },
        { "modifiers", __TestModifiers },
        { "device-list", __TestDeviceList },
        { "summary", __TestSummary },
        { "good-run", __TestGoodRun },
        { "arrive-and-leave", __TestArriveAndLeave },
        { "late-type", __TestLateType },
        { "no-type", __TestNoType },
        { "no-device", __TestNoDevice },
        { "button-is-no-key", __TestButtonIsNoKey },
        { "mouse-only", __TestMouseOnly },
        { "mouse-silent", __TestMouseSilent },
        { "keyboard-only", __TestKeyboardOnly },
        { "keyboard-silent", __TestKeyboardSilent },
        { "late-keyboard-silent", __TestLateKeyboardSilent },
        { "deviced-missing", __TestDevicedMissing },
        { "deviced-subscribe", __TestDevicedSubscribe },
        { "register", __TestRegister },
        { "subscribe-retry", __TestSubscribeRetry },
        { "stat-retry", __TestStatRetry },
        { "sleep", __TestSleep },
        { "driver-ends", __TestDriverEnds }
#endif
    };
    uint32_t count = sizeof(cases) / sizeof(cases[0]);
    uint32_t i;
    int      status;
    pid_t    child;

    // The program keeps its state in static memory, so each case has a process of its own.
    for (i = 0; i < count; i++) {
        fflush(stdout);
        child = fork();
        if (child == 0) {
            g_case = cases[i].Name;
            cases[i].Run();
            exit(EXIT_SUCCESS);
        }
        if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("FAIL %s\n", cases[i].Name);
            return EXIT_FAILURE;
        }
    }
    printf("inputtest: %u cases ok\n", count);
    return EXIT_SUCCESS;
}
