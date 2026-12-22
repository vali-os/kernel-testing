/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The driver search of Mesa for Vali (librt/mesa/src/vali/vali_driver_search.c)
 * against a stand-in for the device manager (v3d_vali_deviced.h), over a real
 * host connection with the generated sys_device bindings. The V3D device
 * layer searches with it for the graphics protocol, and the display client
 * for the display protocol. Both searches are run here.
 *
 * The program links with --wrap for the five sys_device client functions the
 * search calls. The wrappers record the order of the calls and can make one
 * of them fail, so each test checks that the search unsubscribes and removes
 * its event table on every path.
 */
#include "v3d_vali_deviced.h"
#include "v3d_vali_fixture.h"
#include <ctt_display_service.h>
#include <sys_device_service_client.h>
#include <vali_driver_search.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// The protocol the search looks for: the graphics protocol, as on Vali.
#define __GRAPHICS SERVICE_CTT_GRAPHICS_ID
// Two other protocols. The first has the same low byte as the graphics
// protocol, so a search that compares only 8 bits takes its device.
#define __OTHER    ((uint16_t)(__GRAPHICS ^ 0x0100))
#define __NETWORK  ((uint16_t)0x10)
// The protocol the display client of Mesa looks for.
#define __DISPLAY  SERVICE_CTT_DISPLAY_ID

#define __NSEC_PER_MSEC UINT64_C(1000000)
// The deadline of a search that is expected to find a device. Long enough
// never to pass on a loaded machine, so a pass shows the search returned
// when the event arrived.
#define __FIND_DEADLINE_NS (UINT64_C(5000) * __NSEC_PER_MSEC)
// The deadline of a search that finds nothing, and when an event of another
// protocol arrives during that search: 30 ms before its deadline.
#define __EMPTY_DEADLINE_NS (UINT64_C(300) * __NSEC_PER_MSEC)
#define __LATE_NOISE_MS     270U

// The byte a test writes over the state of a finished search.
#define __POISON 0xA5

// Calls the wrappers record, one letter each.
#define __MAX_CALLS 16U

/**
 * What the wrappers of the sys_device client functions saw and do.
 * Calls: The calls in order: R register, S subscribe, Q
 *        get_devices_by_protocol, X unsubscribe, U unregister.
 * FailRegister, FailSubscribe, FailQuestion: Make the next call of that
 *        function fail without sending anything.
 */
static struct {
    char Calls[__MAX_CALLS + 1];
    int  FailRegister;
    int  FailSubscribe;
    int  FailQuestion;
} g_calls;

// The events a test's own table counted. See __CountEvent.
static uint32_t g_countedEvents;

int  __real_sys_device_client_register(gracht_client_t* client, const struct sys_device_client_events* events);
void __real_sys_device_client_unregister(gracht_client_t* client);
int  __real_sys_device_subscribe(gracht_client_t* client, struct gracht_message_context* context);
int  __real_sys_device_unsubscribe(gracht_client_t* client, struct gracht_message_context* context);
int  __real_sys_device_get_devices_by_protocol(gracht_client_t* client, struct gracht_message_context* context,
    const uint16_t protocolId);

static void
__RecordCall(
    _In_ char call)
{
    size_t length = strlen(g_calls.Calls);

    assert(length < __MAX_CALLS);
    g_calls.Calls[length] = call;
}

int
__wrap_sys_device_client_register(
    _In_ gracht_client_t*                       client,
    _In_ const struct sys_device_client_events* events)
{
    __RecordCall('R');
    if (g_calls.FailRegister) {
        g_calls.FailRegister = 0;
        errno = EINVAL;
        return -1;
    }
    return __real_sys_device_client_register(client, events);
}

void
__wrap_sys_device_client_unregister(
    _In_ gracht_client_t* client)
{
    __RecordCall('U');
    __real_sys_device_client_unregister(client);
}

int
__wrap_sys_device_subscribe(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    __RecordCall('S');
    if (g_calls.FailSubscribe) {
        g_calls.FailSubscribe = 0;
        errno = EPIPE;
        return -1;
    }
    return __real_sys_device_subscribe(client, context);
}

int
__wrap_sys_device_unsubscribe(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    __RecordCall('X');
    return __real_sys_device_unsubscribe(client, context);
}

int
__wrap_sys_device_get_devices_by_protocol(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ const uint16_t                 protocolId)
{
    __RecordCall('Q');
    if (g_calls.FailQuestion) {
        g_calls.FailQuestion = 0;
        errno = EPIPE;
        return -1;
    }
    return __real_sys_device_get_devices_by_protocol(client, context, protocolId);
}

/** A protocol_device handler of the test's own, which only counts. */
static void
__CountEvent(
    _In_ gracht_client_t* client,
    _In_ void*            context,
    _In_ const uuid_t     device,
    _In_ const uuid_t     driver,
    _In_ const uint16_t   protocol)
{
    (void)client;
    (void)context;
    (void)device;
    (void)driver;
    (void)protocol;
    g_countedEvents++;
}

static const struct sys_device_client_events g_countingEvents = {
    .protocol_device = __CountEvent
};

static uint64_t
__Now(void)
{
    struct timespec now;

    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

/** Start the stand-in with a clean record of calls. */
static void
__Start(
    _In_ const char* name)
{
    memset(&g_calls, 0, sizeof(g_calls));
    g_countedEvents = 0;
    V3DTestDevicedStart(name);
}

/** Run one search for a protocol on client, whose context is search. */
static int
__SearchFor(
    _In_  struct vali_driver_search* search,
    _In_  gracht_client_t*           client,
    _In_  uint16_t                   protocol,
    _In_  uint64_t                   timeoutNs,
    _Out_ uuid_t*                    device,
    _Out_ uuid_t*                    driver)
{
    return vali_driver_search_run(search, client, &V3DTestDevicedOps, &g_v3dTestDeviced, protocol,
        __Now() + timeoutNs, device, driver);
}

/** Run one search for the graphics protocol, as the V3D device layer does. */
static int
__Search(
    _In_  struct vali_driver_search* search,
    _In_  gracht_client_t*           client,
    _In_  uint64_t                   timeoutNs,
    _Out_ uuid_t*                    device,
    _Out_ uuid_t*                    driver)
{
    return __SearchFor(search, client, __GRAPHICS, timeoutNs, device, driver);
}

/** Pump the stand-in and the client a few times, so whatever was sent arrives. */
static void
__Settle(
    _In_ gracht_client_t* client)
{
    uint32_t i;

    for (i = 0; i < 10; i++) {
        (void)V3DTestDevicedPump(client, 5);
    }
}

/**
 * One graphics device: the search finds it at once, asks once for the
 * graphics protocol, subscribes before it asks, and cleans up.
 */
static void
__FindsOneDevice(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uint64_t                  started;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("one");
    V3DTestDevicedAddDevice(11, 101, __GRAPHICS);
    client = V3DTestDevicedConnect(&search);

    started = __Now();
    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == 0);
    assert(__Now() - started < __FIND_DEADLINE_NS / 2);
    assert(device == 11 && driver == 101);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);
    assert(g_v3dTestDeviced.Questions == 1 && g_v3dTestDeviced.LastProtocol == __GRAPHICS);
    assert(g_v3dTestDeviced.Prepares == 3);
    assert(search.state == VALI_DRIVER_SEARCH_ENDED);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/** Two graphics devices: the first one the device manager reports is taken. */
static void
__TakesTheFirstOfTwo(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("two");
    V3DTestDevicedAddDevice(11, 101, __GRAPHICS);
    V3DTestDevicedAddDevice(12, 102, __GRAPHICS);
    client = V3DTestDevicedConnect(&search);

    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == 0);
    assert(device == 11 && driver == 101);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/**
 * No graphics device: the device manager only knows a device of another
 * protocol, and drivers of a third protocol announce themselves, one of them
 * shortly before the deadline. Each of their events wakes the search. It
 * fails with ENODEV once the deadline has passed, and cleans up.
 */
static void
__NoDeviceEndsAtTheDeadline(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uint64_t                  started;
    uint64_t                  elapsed;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("none");
    V3DTestDevicedAddDevice(13, 103, __OTHER);
    V3DTestDevicedAddEarlyBroadcast(14, 104, __NETWORK);
    V3DTestDevicedAddLateBroadcast(15, 105, __NETWORK, __LATE_NOISE_MS);
    client = V3DTestDevicedConnect(&search);

    started = __Now();
    errno = 0;
    assert(__Search(&search, client, __EMPTY_DEADLINE_NS, &device, &driver) == -1);
    elapsed = __Now() - started;
    assert(errno == ENODEV);
    assert(elapsed >= __EMPTY_DEADLINE_NS);
    assert(elapsed < __EMPTY_DEADLINE_NS + UINT64_C(2000) * __NSEC_PER_MSEC);
    assert(device == UUID_INVALID && driver == UUID_INVALID);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);
    assert(search.events == 2);
    assert(g_v3dTestDeviced.ReceiveSteps > 1);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/** Events of two other protocols arrive before the graphics device: they are dropped. */
static void
__OtherProtocolsComeFirst(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("other");
    V3DTestDevicedAddEarlyBroadcast(21, 201, __OTHER);
    V3DTestDevicedAddEarlyBroadcast(22, 202, __NETWORK);
    V3DTestDevicedAddDevice(23, 203, __GRAPHICS);
    client = V3DTestDevicedConnect(&search);

    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == 0);
    assert(device == 23 && driver == 203);
    assert(search.events == 3);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/**
 * The driver is not up when the search asks. It announces the protocol while
 * the search waits, and its broadcast ends the search. This is why the
 * search subscribes.
 */
static void
__AnnouncedDuringTheSearch(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("announce");
    V3DTestDevicedAddLateBroadcast(31, 301, __GRAPHICS, 50);
    client = V3DTestDevicedConnect(&search);

    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == 0);
    assert(device == 31 && driver == 301);
    assert(g_v3dTestDeviced.ReceiveSteps > 1);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/**
 * Events after the search has returned never reach its state: neither while
 * the state is still allocated (its bytes stay as the test wrote them), nor
 * after it was freed (AddressSanitizer would report the write). The
 * subscription is gone at the device manager too: a broadcast does not reach
 * the client any more, while an event sent to the client directly does.
 */
static void
__LateEventsAreDropped(void)
{
    struct vali_driver_search* search;
    unsigned char              poisoned[sizeof(struct vali_driver_search)];
    gracht_client_t*           client;
    uuid_t                     device = UUID_INVALID;
    uuid_t                     driver = UUID_INVALID;

    __Start("late");
    V3DTestDevicedAddDevice(41, 401, __GRAPHICS);
    search = malloc(sizeof(*search));
    assert(search != NULL);
    client = V3DTestDevicedConnect(search);

    assert(__Search(search, client, __FIND_DEADLINE_NS, &device, &driver) == 0);
    assert(device == 41 && driver == 401);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);

    // While the state is still allocated.
    memset(search, __POISON, sizeof(*search));
    memset(poisoned, __POISON, sizeof(poisoned));
    V3DTestDevicedSendToClient(42, 402, __GRAPHICS);
    __Settle(client);
    assert(memcmp(search, poisoned, sizeof(poisoned)) == 0);

    // After it was freed.
    free(search);
    V3DTestDevicedSendToClient(43, 403, __GRAPHICS);
    __Settle(client);

    // The device manager no longer sends broadcasts to the client. The
    // test's own table shows that events still arrive when sent directly.
    assert(sys_device_client_register(client, &g_countingEvents) == 0);
    V3DTestDevicedBroadcast(44, 404, __GRAPHICS);
    __Settle(client);
    assert(g_countedEvents == 0);
    V3DTestDevicedSendToClient(45, 405, __GRAPHICS);
    __Settle(client);
    assert(g_countedEvents == 1);
    sys_device_client_unregister(client);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/**
 * The subscribe cannot be sent, once because the message cannot be prepared
 * and once because the send fails. The search fails with EIO without asking,
 * and still unsubscribes and removes its table.
 */
static void
__SubscribeFails(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("subscribe");
    V3DTestDevicedAddDevice(51, 501, __GRAPHICS);
    client = V3DTestDevicedConnect(&search);

    g_v3dTestDeviced.FailPrepares = 1;
    errno = 0;
    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == -1);
    assert(errno == EIO);
    assert(strcmp(g_calls.Calls, "RXU") == 0);
    assert(g_v3dTestDeviced.Prepares == 2);

    memset(g_calls.Calls, 0, sizeof(g_calls.Calls));
    g_calls.FailSubscribe = 1;
    errno = 0;
    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == -1);
    assert(errno == EIO);
    assert(strcmp(g_calls.Calls, "RSXU") == 0);

    __Settle(client);
    assert(g_v3dTestDeviced.Questions == 0);
    assert(device == UUID_INVALID && driver == UUID_INVALID);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/** The question cannot be sent: EIO without waiting, and the search cleans up. */
static void
__QuestionFails(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uint64_t                  started;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("question");
    V3DTestDevicedAddDevice(52, 502, __GRAPHICS);
    client = V3DTestDevicedConnect(&search);

    g_calls.FailQuestion = 1;
    started = __Now();
    errno = 0;
    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == -1);
    assert(errno == EIO);
    assert(__Now() - started < __FIND_DEADLINE_NS / 2);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);
    assert(g_v3dTestDeviced.Receives == 0);

    __Settle(client);
    assert(g_v3dTestDeviced.Questions == 0);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/** The link fails while the search waits: EIO, and the search cleans up. */
static void
__ReceiveFails(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("receive");
    client = V3DTestDevicedConnect(&search);

    g_v3dTestDeviced.FailReceives = 1;
    errno = 0;
    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == -1);
    assert(errno == EIO);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);
    assert(g_v3dTestDeviced.Receives == 1);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/**
 * The event table cannot be registered: the search fails with that errno and
 * sends nothing. There is no table to remove and no subscription to end.
 */
static void
__RegisterFails(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("register");
    V3DTestDevicedAddDevice(53, 503, __GRAPHICS);
    client = V3DTestDevicedConnect(&search);

    g_calls.FailRegister = 1;
    errno = 0;
    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == -1);
    assert(errno == EINVAL);
    assert(strcmp(g_calls.Calls, "R") == 0);
    assert(g_v3dTestDeviced.Prepares == 0);
    assert(search.state == VALI_DRIVER_SEARCH_ENDED);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/**
 * The search, then a device opened at the driver it found. The host has no
 * IPC handles, so the test routes the driver handle to a socket name: only
 * the handle the stand-in gave the graphics driver leads to the fixture's
 * graphics service. A device of another protocol, with another driver, is
 * reported first and must not be used.
 */
static void
__OpensTheFoundDriver(void)
{
    const struct {
        uuid_t      Driver;
        const char* Name;
    } routes[] = {
        { 42, g_v3dTest.Name }
    };
    struct vali_driver_search search;
    struct V3DTestDevice      opened;
    gracht_client_t*          client;
    const char*               route = NULL;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;
    size_t                    i;

    V3DTestStart("discovery");
    __Start("open");
    V3DTestDevicedAddEarlyBroadcast(61, 7, __OTHER);
    V3DTestDevicedAddDevice(62, 42, __GRAPHICS);
    client = V3DTestDevicedConnect(&search);

    assert(__Search(&search, client, __FIND_DEADLINE_NS, &device, &driver) == 0);
    assert(device == 62 && driver == 42);
    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();

    for (i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        if (routes[i].Driver == driver) {
            route = routes[i].Name;
        }
    }
    assert(route != NULL && strcmp(route, g_v3dTest.Name) == 0);

    V3DTestOpenOrAbort(&opened);
    assert(opened.Context.Type == CTT_GRAPHICSOBJECTTYPE_CONTEXT);
    V3DTestClose(&opened);
    V3DTestStop();
}

/**
 * The search of the display client: the device manager knows a graphics
 * device and a display device. The search for the display protocol asks for
 * it, takes the display device, never the graphics one, and cleans up.
 */
static void
__FindsTheDisplayDriver(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("display");
    V3DTestDevicedAddDevice(71, 701, __GRAPHICS);
    V3DTestDevicedAddDevice(72, 702, __DISPLAY);
    client = V3DTestDevicedConnect(&search);

    assert(__SearchFor(&search, client, __DISPLAY, __FIND_DEADLINE_NS, &device, &driver) == 0);
    assert(device == 72 && driver == 702);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);
    assert(g_v3dTestDeviced.Questions == 1 && g_v3dTestDeviced.LastProtocol == __DISPLAY);
    assert(search.protocol == __DISPLAY && search.state == VALI_DRIVER_SEARCH_ENDED);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

/**
 * The display client finds no display driver within its limit: the device
 * manager only knows a graphics device. The search fails with ENODEV at the
 * deadline and cleans up, as the open of the display client expects.
 */
static void
__NoDisplayDriverEndsAtTheDeadline(void)
{
    struct vali_driver_search search;
    gracht_client_t*          client;
    uint64_t                  started;
    uint64_t                  elapsed;
    uuid_t                    device = UUID_INVALID;
    uuid_t                    driver = UUID_INVALID;

    __Start("no-display");
    V3DTestDevicedAddDevice(73, 703, __GRAPHICS);
    client = V3DTestDevicedConnect(&search);

    started = __Now();
    errno = 0;
    assert(__SearchFor(&search, client, __DISPLAY, __EMPTY_DEADLINE_NS, &device, &driver) == -1);
    elapsed = __Now() - started;
    assert(errno == ENODEV);
    assert(elapsed >= __EMPTY_DEADLINE_NS);
    assert(device == UUID_INVALID && driver == UUID_INVALID);
    assert(strcmp(g_calls.Calls, "RSQXU") == 0);
    assert(g_v3dTestDeviced.LastProtocol == __DISPLAY);
    // The device manager answers with devices of the protocol asked for only.
    assert(search.events == 0);

    V3DTestDevicedDisconnect(client);
    V3DTestDevicedStop();
}

int
main(void)
{
    __FindsOneDevice();
    __TakesTheFirstOfTwo();
    __NoDeviceEndsAtTheDeadline();
    __OtherProtocolsComeFirst();
    __AnnouncedDuringTheSearch();
    __LateEventsAreDropped();
    __SubscribeFails();
    __QuestionFails();
    __ReceiveFails();
    __RegisterFails();
    __OpensTheFoundDriver();
    __FindsTheDisplayDriver();
    __NoDisplayDriverEndsAtTheDeadline();
    printf("v3d vali discovery tests passed\n");
    return 0;
}
