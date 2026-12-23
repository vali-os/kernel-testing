/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests of the start and the unload in module/main.c, which this file
 * includes, with the rest of the module and the stand-ins of module_host.c and
 * monitor_host.c. They check that the detection job runs apart from the request
 * that registers the last node, that the display service starts after it
 * whatever it finds, and that an unload during the detection leaves nothing.
 * After the start they run the rounds of the detection job: what wakes it, how long it
 * sleeps, the poll when a line is missing, the wait for a second EDID read, and an
 * unload while the job sleeps or works.
 */

#include <assert.h>
#include <errno.h>
#include <event.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <stdio.h>
#include <string.h>

// The host build of libds has a lock type of the same name as that of libos,
// which main.c uses.
#define spinlock __HostDsSpinlock
#include <ds/shared.h>
#undef spinlock

// The event descriptors of the module are not real ones. The module opens that of the
// frame interrupt first.
#define __FRAME_EVENT   900
#define __HOTPLUG_EVENT 902

uint32_t ModuleHostTakeSignals(int descriptor);
bool     ModuleHostLineReserved(void);

static int g_closed;
static int g_eventReads;

static void
__CheckDescriptor(int descriptor)
{
    assert(descriptor == __FRAME_EVENT || descriptor == __HOTPLUG_EVENT);
}

static int
__HostIoctl(int descriptor, unsigned long request, void* argument)
{
    __CheckDescriptor(descriptor);
    if (request == FIONREAD) {
        // The module reads the event when something is in it.
        *(int*)argument = (int)sizeof(unsigned int);
    }
    return 0;
}

static int
__HostRead(int descriptor, void* buffer, unsigned int length)
{
    __CheckDescriptor(descriptor);
    assert(length == sizeof(unsigned int));
    *(unsigned int*)buffer = ModuleHostTakeSignals(descriptor);
    g_eventReads++;
    return (int)length;
}

static int
__HostClose(int descriptor)
{
    __CheckDescriptor(descriptor);

    // A line could still signal the event.
    assert(!ModuleHostLineReserved());
    g_closed++;
    return 0;
}

#include <ioctl.h>
#define ioctl __HostIoctl
#define close __HostClose
#define read  __HostRead
#include "main.c"
#undef ioctl
#undef close
#undef read

#include "module_host.h"
#include "monitor_host.h"

static int g_announced;
static int g_protocolAnswers;

// The events the module opened, and the one that eventd refuses (0 for none).
static int g_opened;
static int g_refusedEvent;

// Runs once in the middle of the next unload, as another job would.
static void (*g_duringUnload)(void);

/////////////////////////////////////////////////////////////////////////////
// The calls only main.c makes.

gracht_protocol_t ctt_driver_server_protocol;

gracht_server_t*
__crt_get_module_server(void)
{
    return NULL;
}

gracht_handle_t
gracht_server_get_aio_handle(gracht_server_t* server)
{
    (void)server;
    return 901;
}

int
gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
    (void)server;
    (void)protocol;
    return 0;
}

int
eventd(unsigned int initialValue, unsigned int flags)
{
    (void)initialValue;
    (void)flags;
    g_opened++;
    if (g_opened == g_refusedEvent) {
        errno = ENOMEM;
        return -1;
    }
    return g_opened == 1 ? __FRAME_EVENT : __HOTPLUG_EVENT;
}

int
ioset_ctrl(int evt_iod, int op, int iod, struct ioset_event* event)
{
    (void)evt_iod;
    (void)op;
    (void)event;
    __CheckDescriptor(iod);
    return 0;
}

int
sys_device_client_register(gracht_client_t* client, const struct sys_device_client_events* events)
{
    (void)client;
    (void)events;
    return 0;
}

void
sys_device_client_unregister(gracht_client_t* client)
{
    void (*action)(void) = g_duringUnload;

    (void)client;
    g_duringUnload = NULL;
    if (action != NULL) {
        action();
    }
}

int
ctt_driver_event_device_protocol_all(gracht_server_t* server, const uuid_t deviceId, const char* protocolName,
                                     const uint16_t protocolId)
{
    (void)server;
    (void)protocolName;
    (void)protocolId;
    assert(deviceId == MODULE_HOST_HVS_ID);
    g_announced++;
    return 0;
}

int
ctt_driver_event_device_protocol_single(gracht_server_t* server, const gracht_conn_t client, const uuid_t deviceId,
                                        const char* protocolName, const uint16_t protocolId)
{
    (void)server;
    (void)client;
    (void)deviceId;
    (void)protocolName;
    (void)protocolId;
    g_protocolAnswers++;
    return 0;
}

int
ctt_driver_ioctl_response(struct gracht_message* message, uint8_t* in, uint32_t in_count, oserr_t result)
{
    (void)message;
    (void)in;
    (void)in_count;
    (void)result;
    return 0;
}

oserr_t
DisplayAuthenticateVali(const struct gracht_message* message, struct DisplayCaller* callerOut)
{
    (void)message;
    (void)callerOut;
    return OS_ENOTSUPPORTED;
}

/////////////////////////////////////////////////////////////////////////////
// Loading and unloading the module.

// Holds the nodes that the stand-ins make at a reset. main.c has its own.
static struct BcmDisplayDevice g_unused;

static void
__Load(void)
{
    static uint8_t blocks[EDID_BLOCK_BYTES];

    memset(&g_device, 0, sizeof(g_device));
    g_device.EventDescriptor = -1;
    g_device.Hotplug.Descriptor = -1;
    g_event = (struct __Event) { .Name = "frame interrupt", .Descriptor = -1 };
    g_hotplugEvent = (struct __Event) { .Name = "hot plug", .Descriptor = -1 };
    g_opened = 0;
    g_refusedEvent = 0;
    g_eventReads = 0;
    g_announced = 0;
    g_protocolAnswers = 0;
    g_closed = 0;

    ModuleHostReset(&g_unused);
    ModuleHostSetClock(UINT64_C(55000000000));
    ModuleHostSetHotplug(1U);
    memset(&blocks[1], 0xFF, 6);
    blocks[18] = 1;
    blocks[EDID_BLOCK_BYTES - 1U] = 5;
    MonitorHostSetBlocks(blocks, 1U);

    ModuleHostUseDevice(NULL);
    assert(OnLoad() == OS_EOK);
    ModuleHostUseDevice(&g_device);
}

static void
__Register(uuid_t deviceId, const char* compatible)
{
    struct sys_device description;

    sys_device_init(&description);
    description.content_type = SYS_DEVICE_CONTENT_PLATFORM;
    description.content.platform.version = PLATFORM_DEVICE_VERSION;
    description.content.platform.id = deviceId;
    description.content.platform.compatibles = (uint8_t*)compatible;
    description.content.platform.compatibles_count = (uint32_t)strlen(compatible) + 1U;
    ctt_driver_register_device_invocation(NULL, &description);
}

static void
__RegisterAll(void)
{
    __Register(MODULE_HOST_PV_ID, "brcm,bcm2711-pixelvalve2");
    __Register(MODULE_HOST_HVS_ID, "brcm,bcm2711-hvs");
    assert(g_device.Stage == BcmDisplayDeviceCollecting && g_detect == UUID_INVALID);
    __Register(MODULE_HOST_HDMI_ID, "brcm,bcm2711-hdmi0");
}

static void
__CheckServing(void)
{
    assert(g_device.Stage == BcmDisplayDeviceServing && g_announced == 1);
    assert(ModuleHostCount(HostServiceCreate, true, UINT64_C(55000000000)) == 1U);
    assert(ModuleHostLogContains("HDMI0 display service ready") == 1U);
}

static void
__Unload(void)
{
    assert(ModuleHostLockFaults() == 0U && ModuleHostWaitFaults() == 0U);
    OnUnload();
    assert(g_detect == UUID_INVALID && g_worker == UUID_INVALID && g_setup == UUID_INVALID);
    assert(g_device.Stage == BcmDisplayDeviceStopped && g_device.StartStep == BcmDisplayStartNone);
    assert(g_device.ServiceStep == BcmDisplayServiceNone && g_device.Detection == NULL);
    for (uint32_t i = 0; i < BcmDisplayNodeCount; i++) {
        assert(g_device.Nodes[i] == NULL);
    }
    assert(g_closed == g_opened - (g_refusedEvent != 0 ? 1 : 0));
    assert(!ModuleHostLineReserved());
    ModuleHostDestroy(&g_unused);
}

/////////////////////////////////////////////////////////////////////////////

// The request that registers the last node ends before the monitor is looked
// for, and the service starts after it.
static void
__TestServiceFollowsDetection(void)
{
    __Load();
    __RegisterAll();
    assert(g_device.Stage == BcmDisplayDeviceDetecting && g_device.StartStep == BcmDisplayStartHardwareInit);
    assert(ModuleHostJobQueued(g_detect) && !ModuleHostLockHeld());
    assert(ModuleHostCount(HostHwReadHotplug, false, 0) == 0U && ModuleHostCount(HostI2cTransfer, false, 0) == 0U);
    assert(ModuleHostCount(HostServiceCreate, false, 0) == 0U && g_announced == 0);

    // Nobody is told about the display before it serves.
    ctt_driver_get_device_protocols_invocation(NULL, MODULE_HOST_HVS_ID);
    assert(g_protocolAnswers == 0);

    ModuleHostStartJob(g_detect);
    __CheckServing();
    assert(ModuleHostFind(HostHwReadHotplug, 0) > ModuleHostFind(HostHwInitScaler, 0));
    assert(ModuleHostFind(HostServiceCreate, 0) > ModuleHostFindLast(HostI2cAwait));
    assert(ModuleHostCount(HostI2cTransfer, false, 0) == 1U && MonitorHostFaults() == 0U);
    assert(g_device.Detection != NULL && g_device.Detection->BlockCount == 1U);
    __Unload();
}

// Whatever fails in the detection, the display serves.
static void
__TestServiceAfterFailures(void)
{
    for (uint32_t step = 0; step < 5U; step++) {
        __Load();
        switch (step) {
            case 0U: ModuleHostSetHotplug(0U); break;
            case 1U: ModuleHostFailCall(HostHwReadHotplug, 1U, OS_ETIMEOUT); break;
            case 2U: MonitorHostSetConnection(MonitorConnectionUnsupported); break;
            case 3U: MonitorHostSetFault(1U, UINT32_MAX, MonitorNoAnswer); break;
            default: MonitorHostSetFault(1U, UINT32_MAX, MonitorNack); break;
        }
        __RegisterAll();
        ModuleHostStartJob(g_detect);
        __CheckServing();
        assert(g_device.Detection->List == BcmDisplayModeListFallback && MonitorHostFaults() == 0U);
        __Unload();
    }
}

// Without its job the detection is left out.
static void
__TestServiceWithoutJob(void)
{
    __Load();

    // OnLoad has queued three jobs.
    ModuleHostFailCall(HostJobQueue, 4U, OS_EOOM);
    __RegisterAll();
    __CheckServing();
    assert(ModuleHostLogContains("queueing detection job failed") == 1U);
    assert(ModuleHostLogContains("the only mode is 1920x1080 @ 60 Hz") == 1U);
    assert(g_device.Detection == NULL && ModuleHostCount(HostHwReadHotplug, false, 0) == 0U);
    __Unload();
}

static void
__TestUnloadDuringDetection(void)
{
    // The unload asks the job to end while it waits for the I2C driver.
    __Load();
    MonitorHostSetFault(1U, UINT32_MAX, MonitorNack);
    __RegisterAll();
    ModuleHostCancelDuring(HostI2cAwait, 1U);
    ModuleHostStartJob(g_detect);
    assert(ModuleHostCount(HostI2cTransfer, false, 0) == 1U);
    assert(ModuleHostCount(HostServiceCreate, false, 0) == 0U && g_announced == 0);
    __Unload();

    // The unload comes before the job ran.
    __Load();
    __RegisterAll();
    __Unload();
    assert(ModuleHostCount(HostServiceCreate, false, 0) == 0U);
    assert(ModuleHostCount(HostI2cTransfer, false, 0) == 0U && g_announced == 0);
}

static void
__RegisterHdmi(void)
{
    __Register(MODULE_HOST_HDMI_ID, "brcm,bcm2711-hdmi0");
}

// A node that arrives while the module unloads starts nothing.
static void
__TestNoStartDuringUnload(void)
{
    g_duringUnload = __RegisterHdmi;
    __Load();
    __Register(MODULE_HOST_PV_ID, "brcm,bcm2711-pixelvalve2");
    __Register(MODULE_HOST_HVS_ID, "brcm,bcm2711-hvs");
    __Unload();
    assert(g_duringUnload == NULL && ModuleHostCount(HostSetStagePrepare, false, 0) == 0U);
}

// Moves the clock, as the wait for the lock does while another job switches the mode.
static void
__PassTime(void* context)
{
    ModuleHostAdvanceClock(*(const uint64_t*)context);
}

// The worker waits for the lock while a mode switch runs. It reads the time after
// that wait, so the step does not get a time from before the switch.
static void
__TestWorkerReadsTimeUnderLock(void)
{
    uint64_t waited = UINT64_C(1300000000);
    uint32_t reads;

    __Load();
    __RegisterAll();
    ModuleHostStartJob(g_detect);
    __CheckServing();
    ModuleHostSetClock(UINT64_C(60000000000));
    g_event.WakeRequested = true;
    ModuleHostDuringLock(__PassTime, &waited);
    ModuleHostCancelDuring(HostRenderProgress, 1U);
    ModuleHostRunJob(g_worker);
    assert(ModuleHostCount(HostRenderProgress, true, UINT64_C(61300000000)) == 1U);
    assert(!ModuleHostLockHeld() && ModuleHostLockFaults() == 0U);

    // The job has ended, so the unload has no worker to cancel.
    g_worker = UUID_INVALID;
    __Unload();

    // Without a time there is no step, and the worker does not keep the lock.
    __Load();
    __RegisterAll();
    ModuleHostStartJob(g_detect);
    g_event.WakeRequested = true;
    reads = ModuleHostCount(HostGetTime, false, 0);
    ModuleHostFailCall(HostGetTime, reads + 1U, OS_EUNKNOWN);
    ModuleHostCancelDuring(HostGetTime, reads + 1U);
    ModuleHostRunJob(g_worker);
    assert(ModuleHostCount(HostRenderProgress, false, 0) == 0U && ModuleHostSleeps() == 1U);
    assert(!ModuleHostLockHeld());
    g_worker = UUID_INVALID;
    __Unload();
}

/////////////////////////////////////////////////////////////////////////////
// The rounds of the detection job after the start.

#define __SECOND_NS UINT64_C(1000000000)
#define __START_NS  (55U * __SECOND_NS)

// The hot plug lines in the HDMI0 node of the Raspberry Pi 4.
#define __CONNECTED_ENTRY 4U
#define __REMOVED_ENTRY   5U

// What a client can see of the module, and the transfers to the monitor.
static struct {
    struct BcmDisplayDetection* Kept;
    uint32_t                    ListNumber;
    uint32_t                    Transfers;
    uint32_t                    Events;
} g_visible;

static void
__NoteVisible(void)
{
    assert(g_device.Detection != NULL);
    g_visible.Kept = g_device.Detection;
    g_visible.ListNumber = g_device.Detection->ListNumber;
    g_visible.Transfers = ModuleHostCount(HostI2cTransfer, false, 0);
    g_visible.Events = ModuleHostCount(HostOutputChanged, false, 0);
}

// Checks that the list is the one of __NoteVisible, and how many transfers and events
// came since then.
static void
__CheckSameList(uint32_t transfers, uint32_t events)
{
    assert(g_device.Detection == g_visible.Kept && g_device.Detection->ListNumber == g_visible.ListNumber);
    assert(ModuleHostCount(HostI2cTransfer, false, 0) == g_visible.Transfers + transfers);
    assert(ModuleHostCount(HostOutputChanged, false, 0) == g_visible.Events + events);
    assert(ModuleHostCount(HostOutputStopped, false, 0) == 0U && g_announced == 1);
    assert(ModuleHostLockFaults() == 0U && ModuleHostWaitFaults() == 0U && !ModuleHostLockHeld());
    assert(MonitorHostFaults() == 0U);
}

// The state that the last event reported.
static bool
__LastEventIs(enum DisplayOutputState state)
{
    uint32_t                      count;
    const struct ModuleHostEvent* events = ModuleHostEvents(&count);
    int                           last = ModuleHostFindLast(HostOutputChanged);

    return last >= 0 && events[last].Value == (uint64_t)state;
}

static uint32_t
__Reads(void)
{
    return ModuleHostCount(HostHwReadHotplug, false, 0);
}

static oserr_t
__Signal(int descriptor)
{
    return OnEvent(&(struct ioset_event) { .events = IOSETSYN, .data.iod = descriptor });
}

// Fires a hot plug line and lets the event loop of the module see it.
static void
__Fire(uint32_t entry)
{
    assert(ModuleHostDeliver(MODULE_HOST_HDMI_ID, entry));
    assert(__Signal(__HOTPLUG_EVENT) == OS_EOK);
}

// Runs the start and the first look. The job then sleeps.
static void
__Serve(void)
{
    __RegisterAll();
    ModuleHostStartJob(g_detect);
    __CheckServing();
    __NoteVisible();
}

// Checks when the sleeping job looks again without a wake, 0 for never.
static void
__CheckNextRound(uint64_t expected)
{
    uint64_t until;

    assert(ModuleHostJobWaits(g_detect, &until));
    assert(until == expected);
}

static void
__TestInterruptRunsOneRound(void)
{
    __Load();
    __Serve();
    assert(g_device.Hotplug.Lines == BcmDisplayHotplugLinesTaken && __Reads() == 1U);
    assert(g_device.Hotplug.Round == 1U && ModuleHostCount(HostOutputChanged, false, 0) == 0U);

    // Both lines work, so only an interrupt wakes the job.
    __CheckNextRound(0U);
    assert(!ModuleHostWakeJob(g_detect));

    // The cable is pulled.
    ModuleHostSetHotplug(0U);
    ModuleHostSetClock(__START_NS + __SECOND_NS);
    __Fire(__REMOVED_ENTRY);
    assert(g_eventReads == 1);
    assert(ModuleHostWakeJob(g_detect));
    assert(__Reads() == 2U);
    assert(ModuleHostLogContains("bcm-display: hot plug round 2: 0 hpd-connected and 1 hpd-removed interrupts, "
                                 "monitor not connected, was connected (hot plug register 0x00000000), "
                                 "1000 ms after the last round") == 1U);
    __CheckNextRound(0U);
    __CheckSameList(0U, 1U);
    assert(__LastEventIs(DisplayOutputDisconnected));

    // It comes back. The line bounces, and the job runs once for all of it.
    ModuleHostSetHotplug(1U);
    ModuleHostAdvanceClock(__SECOND_NS / 4U);
    __Fire(__CONNECTED_ENTRY);
    __Fire(__REMOVED_ENTRY);
    __Fire(__CONNECTED_ENTRY);
    assert(ModuleHostWakeJob(g_detect));
    assert(!ModuleHostWakeJob(g_detect));
    assert(__Reads() == 3U);
    assert(ModuleHostLogContains("bcm-display: hot plug round 3: 2 hpd-connected and 1 hpd-removed interrupts, "
                                 "monitor connected, was not connected (hot plug register 0x00000001), "
                                 "250 ms after the last round") == 1U);
    assert(ModuleHostLogContains("without an interrupt") == 0U);
    __CheckNextRound(0U);
    __CheckSameList(1U, 2U);
    assert(__LastEventIs(DisplayOutputConnected));
    __Unload();
}

// Each event wakes its own job.
static void
__TestEventsWakeTheirJobs(void)
{
    __Load();
    __Serve();
    ModuleHostStartJob(g_worker);
    assert(ModuleHostDeliver(MODULE_HOST_PV_ID, 0U));
    assert(__Signal(__FRAME_EVENT) == OS_EOK);
    assert(!ModuleHostWakeJob(g_detect));
    assert(ModuleHostWakeJob(g_worker));
    __Fire(__CONNECTED_ENTRY);
    assert(!ModuleHostWakeJob(g_worker));
    assert(ModuleHostWakeJob(g_detect));
    assert(__Signal(77) == OS_ENOENT);
    __Unload();

    // Nobody listens to an event that is closed.
    assert(__Signal(__FRAME_EVENT) == OS_ENOENT && __Signal(__HOTPLUG_EVENT) == OS_ENOENT);
}

static void
__FireDuringRead(void* context)
{
    (void)context;
    __Fire(__CONNECTED_ENTRY);
}

// A cable that moves during the first look, or during a round, gets one more round.
static void
__TestInterruptDuringARound(void)
{
    __Load();
    __RegisterAll();
    ModuleHostDuringCall(HostHwReadHotplug, __FireDuringRead, NULL);
    ModuleHostStartJob(g_detect);
    __CheckServing();
    assert(__Reads() == 2U && g_device.Hotplug.Round == 2U);
    assert(ModuleHostLogContains("hot plug round 2: 1 hpd-connected and 0 hpd-removed interrupts") == 1U);
    ModuleHostDuringCall(HostHwReadHotplug, __FireDuringRead, NULL);
    __Fire(__REMOVED_ENTRY);
    assert(ModuleHostWakeJob(g_detect));
    assert(__Reads() == 4U && g_device.Hotplug.Round == 4U);
    assert(ModuleHostLogContains("hot plug round 3: 0 hpd-connected and 1 hpd-removed interrupts") == 1U);
    assert(ModuleHostLogContains("hot plug round 4: 1 hpd-connected and 0 hpd-removed interrupts") == 1U);
    __Unload();
}

// Three rounds of the poll: nothing new, the cable pulled, and the cable back.
static void
__CheckPoll(void)
{
    uint32_t round = g_device.Hotplug.Round;
    uint32_t reads = __Reads();
    uint32_t lines = ModuleHostLogContains("");
    uint32_t changes = ModuleHostLogContains("the state changed without an interrupt");

    // Without a change the round reads the register and nothing else.
    __NoteVisible();
    __CheckNextRound(g_device.Hotplug.LastRoundAt + 2U * __SECOND_NS);
    ModuleHostPassDeadline(g_detect);
    assert(g_device.Hotplug.Round == round + 1U && __Reads() == reads + 1U);
    assert(ModuleHostLogContains("") == lines);
    __CheckSameList(0U, 0U);

    ModuleHostSetHotplug(0U);
    ModuleHostPassDeadline(g_detect);
    assert(g_device.Hotplug.Round == round + 2U && __Reads() == reads + 2U);
    assert(ModuleHostLogContains("0 hpd-connected and 0 hpd-removed interrupts, monitor not connected, was connected "
                                 "(hot plug register 0x00000000), 2000 ms after the last round, "
                                 "the state changed without an interrupt") == changes + 1U);
    __CheckSameList(0U, 1U);

    __CheckNextRound(g_device.Hotplug.LastRoundAt + 2U * __SECOND_NS);
    ModuleHostSetHotplug(1U);
    ModuleHostPassDeadline(g_detect);
    __CheckSameList(1U, 2U);
}

struct __HotplugFailure {
    enum ModuleHostCall Call;
    uint32_t            Occurrence;
    const char*         Line;
};

// The first call of each kind is that of the frame interrupt.
static const struct __HotplugFailure g_hotplugFailures[] = {
    { HostFirmwareNode, 1, "reading the HDMI0 firmware node failed (9), the hot plug state is polled" },
    { HostInterruptSelect, 2, "selecting hot plug line hpd-connected failed (9), the state is polled" },
    { HostInterruptSelect, 3, "selecting hot plug line hpd-removed failed (9), the state is polled" },
    { HostInterruptAllocate, 2, "reserving hot plug line hpd-connected failed (9), the state is polled" },
    { HostInterruptAllocate, 3, "reserving hot plug line hpd-removed failed (9), the state is polled" },
    { HostInterruptSetDescriptor, 2, "setting the event of hot plug line hpd-connected failed (9)" },
    { HostInterruptSetHandler, 3, "setting the handler of hot plug line hpd-removed failed (9)" },
    { HostInterruptAddMemory, 2, "adding the counters of hot plug line hpd-connected failed (9)" },
    { HostInterruptEnable, 2, "enabling hot plug line hpd-connected failed (9), the state is polled" },
    { HostInterruptEnable, 3, "enabling hot plug line hpd-removed failed (9), the state is polled" }
};

// The display starts without a line, and the job polls.
static void
__TestStartWithoutALine(void)
{
    static const char names[] = "cec-tx\0hpd-removed";

    for (size_t i = 0; i < sizeof(g_hotplugFailures) / sizeof(g_hotplugFailures[0]); i++) {
        __Load();
        ModuleHostFailCall(g_hotplugFailures[i].Call, g_hotplugFailures[i].Occurrence, (oserr_t)9);
        __Serve();
        assert(g_device.Hotplug.Lines == BcmDisplayHotplugLinesMissing);
        assert(ModuleHostLogContains(g_hotplugFailures[i].Line) == 1U);
        assert(ModuleHostLogContains("state is polled") == 1U);
        assert(ModuleHostLogContains("hot plug lines taken") == 0U);
        __CheckPoll();
        __Unload();
    }

    __Load();
    ModuleHostSetInterruptNames(names, sizeof(names));
    __Serve();
    assert(ModuleHostLogContains("HDMI0 has no usable interrupt named hpd-connected") == 1U);
    __CheckPoll();

    // The line that is there still wakes the job.
    __Fire(1U);
    assert(ModuleHostWakeJob(g_detect));
    assert(ModuleHostLogContains("0 hpd-connected and 1 hpd-removed interrupts") == 1U);
    __Unload();

    // Without an event no line is taken.
    __Load();
    g_refusedEvent = 2;
    __Serve();
    assert(ModuleHostLogContains("creating hot plug event failed") == 1U);
    assert(ModuleHostLogContains("no event for the hot plug lines") == 1U);
    assert(ModuleHostLogContains("state is polled") == 1U);
    assert(ModuleHostCount(HostInterruptAllocate, false, 0) == 1U && ModuleHostCount(HostFirmwareNode, false, 0) == 0U);
    __CheckPoll();
    __Unload();
}

static void
__CancelDetection(void* context)
{
    (void)context;
    assert(usched_job_cancel(g_detect) == 0);
    __Wake(&g_hotplugEvent);
}

// Lets every transfer from now on fail, or count of them.
static void
__FailTransfers(uint32_t count)
{
    MonitorHostSetFault(ModuleHostCount(HostI2cTransfer, false, 0) + 1U, count, MonitorNack);
}

// The monitor does not answer after the cable moved. The job sleeps for a second, reads
// once more and takes the fallback list. Nobody hears of anything before that.
static void
__TestSecondRead(void)
{
    __Load();
    __Serve();
    __FailTransfers(UINT32_MAX);
    MonitorHostSetTransferTime(__SECOND_NS / 2U);
    __Fire(__CONNECTED_ENTRY);
    assert(ModuleHostWakeJob(g_detect));

    // Five transfers took 2.5 seconds. The second counts from their end.
    __CheckSameList(5U, 0U);
    __CheckNextRound(__START_NS + 7U * __SECOND_NS / 2U);

    // A signal whose interrupt an earlier round has counted reads nothing.
    assert(__Signal(__HOTPLUG_EVENT) == OS_EOK);
    assert(ModuleHostWakeJob(g_detect));
    __CheckSameList(5U, 0U);
    __CheckNextRound(__START_NS + 7U * __SECOND_NS / 2U);

    ModuleHostPassDeadline(g_detect);
    assert(ModuleHostCount(HostI2cTransfer, false, 0) == g_visible.Transfers + 10U);
    assert(ModuleHostCount(HostOutputChanged, false, 0) == 1U && __LastEventIs(DisplayOutputConnected));
    assert(g_device.Detection->ListNumber == g_visible.ListNumber + 1U);
    __CheckNextRound(0U);
    __Unload();
}

// An interrupt that comes during the wait starts a round at once. That round has a
// second read of its own.
static void
__TestInterruptDuringTheSecondWait(void)
{
    __Load();
    __Serve();
    __FailTransfers(10U);
    __Fire(__CONNECTED_ENTRY);
    assert(ModuleHostWakeJob(g_detect));
    __CheckNextRound(__START_NS + __SECOND_NS);

    ModuleHostSetClock(__START_NS + 3U * __SECOND_NS / 4U);
    __Fire(__CONNECTED_ENTRY);
    assert(ModuleHostWakeJob(g_detect));
    __CheckSameList(10U, 0U);
    __CheckNextRound(__START_NS + 7U * __SECOND_NS / 4U);

    // The monitor answers now, with the EDID it had.
    ModuleHostPassDeadline(g_detect);
    __CheckSameList(11U, 0U);
    __CheckNextRound(0U);
    __Unload();
}

// The monitor does not answer the first look. The display serves at once with the
// fallback list, and the second read follows a second after the failed one.
static void
__TestSecondReadAfterTheStart(void)
{
    // The second read works, fails as well, or comes with an interrupt before it.
    for (uint32_t step = 0; step < 3U; step++) {
        __Load();
        __FailTransfers(step == 0U ? 5U : UINT32_MAX);
        MonitorHostSetTransferTime(__SECOND_NS / 2U);
        if (step == 1U) {
            // The time is the same when the job polls.
            ModuleHostFailCall(HostInterruptSelect, 3U, (oserr_t)9);
        }
        __Serve();

        // Serving took the time of the failed read and no more.
        __CheckNextRound(__START_NS + 7U * __SECOND_NS / 2U);
        __CheckSameList(0U, 0U);
        assert(g_visible.Transfers == 5U && g_visible.ListNumber == 2U);
        assert(g_device.Detection->List == BcmDisplayModeListFallback);

        if (step == 2U) {
            __Fire(__CONNECTED_ENTRY);
            assert(ModuleHostWakeJob(g_detect));
            __CheckSameList(5U, 0U);
            __CheckNextRound(__START_NS + 6U * __SECOND_NS);
            __Unload();
            assert(ModuleHostCount(HostI2cTransfer, false, 0) == 10U);
            continue;
        }
        ModuleHostPassDeadline(g_detect);
        assert(ModuleHostFind(HostServiceCreate, 0) < ModuleHostFindLast(HostI2cTransfer));
        if (step == 0U) {
            assert(g_device.Detection->ListNumber == 3U && g_device.Detection->BlockCount == 1U);
            assert(ModuleHostCount(HostOutputChanged, false, 0) == 1U && __LastEventIs(DisplayOutputConnected));
            __CheckNextRound(0U);
        } else {
            __CheckSameList(5U, 0U);
            __CheckNextRound(g_device.Hotplug.LastRoundAt + 2U * __SECOND_NS);
        }
        __Unload();
    }
}

static void
__TestUnloadAfterASilentMonitor(void)
{
    uint64_t until;

    // The unload comes during the wait.
    __Load();
    __FailTransfers(UINT32_MAX);
    __Serve();
    __Unload();
    assert(ModuleHostCount(HostI2cTransfer, false, 0) == 5U && ModuleHostCount(HostOutputChanged, false, 0) == 0U);

    // It comes during the second read.
    __Load();
    __FailTransfers(5U);
    __Serve();
    ModuleHostDuringCall(HostI2cAwait, __CancelDetection, NULL);
    ModuleHostPassDeadline(g_detect);
    assert(!ModuleHostJobWaits(g_detect, &until));
    __CheckSameList(1U, 0U);
    __Unload();

    // The service does not start, so there is no second read.
    __Load();
    __FailTransfers(UINT32_MAX);
    ModuleHostFailCall(HostServiceCreate, 1U, OS_EOOM);
    __RegisterAll();
    ModuleHostStartJob(g_detect);
    assert(g_device.Stage == BcmDisplayDeviceStopped && !ModuleHostJobWaits(g_detect, &until));
    assert(ModuleHostCount(HostI2cTransfer, false, 0) == 5U);
    __Unload();
}

// The second read keeps its time when the job polls, and the poll goes on after it.
static void
__TestSecondReadBesideThePoll(void)
{
    __Load();
    ModuleHostFailCall(HostInterruptSelect, 3U, (oserr_t)9);
    __Serve();
    __FailTransfers(5U);
    __Fire(__CONNECTED_ENTRY);
    assert(ModuleHostWakeJob(g_detect));
    __CheckNextRound(__START_NS + __SECOND_NS);
    ModuleHostPassDeadline(g_detect);
    __CheckSameList(6U, 0U);
    __CheckNextRound(__START_NS + 3U * __SECOND_NS);
    __Unload();
}

static void
__TestUnloadEndsTheRounds(void)
{
    uint32_t reads;
    uint64_t until;

    // The job sleeps. The join of the stand-ins stops the test when the unload does
    // not wake it.
    __Load();
    __Serve();
    reads = __Reads();
    assert(ModuleHostJobWaits(g_detect, &until));
    __Unload();
    assert(__Reads() == reads);

    // The unload comes while the job reads the register.
    __Load();
    __Serve();
    ModuleHostDuringCall(HostHwReadHotplug, __CancelDetection, NULL);
    __Fire(__CONNECTED_ENTRY);
    assert(ModuleHostWakeJob(g_detect));
    assert(!ModuleHostJobWaits(g_detect, &until) && __Reads() == reads + 1U);
    __Unload();
    assert(__Reads() == reads + 1U);

    // The unload comes while the job reads the EDID. No other transfer follows, and
    // what was read is dropped, also when the read could have ended well.
    for (uint32_t i = 0; i < 2U; i++) {
        __Load();
        __Serve();
        if (i == 0U) {
            __FailTransfers(UINT32_MAX);
        } else {
            uint8_t blocks[EDID_BLOCK_BYTES];

            memcpy(blocks, g_device.Detection->Blocks, sizeof(blocks));
            blocks[12]++;
            blocks[EDID_BLOCK_BYTES - 1U]--;
            MonitorHostSetBlocks(blocks, 1U);
        }
        ModuleHostDuringCall(HostI2cAwait, __CancelDetection, NULL);
        __Fire(__CONNECTED_ENTRY);
        assert(ModuleHostWakeJob(g_detect));
        assert(!ModuleHostJobWaits(g_detect, &until));
        __CheckSameList(1U, 0U);
        __Unload();
        assert(ModuleHostCount(HostOutputChanged, false, 0) == 0U);
    }

    // The unload comes while the job waits for the second read.
    __Load();
    __Serve();
    __FailTransfers(UINT32_MAX);
    __Fire(__CONNECTED_ENTRY);
    assert(ModuleHostWakeJob(g_detect));
    assert(ModuleHostJobWaits(g_detect, &until) && until != 0U);
    __CheckSameList(5U, 0U);
    __Unload();
    assert(ModuleHostCount(HostI2cTransfer, false, 0) == g_visible.Transfers + 5U);
    assert(ModuleHostCount(HostOutputChanged, false, 0) == 0U);

    // The lines go before HDMI0 is stopped and before their event is closed.
    assert(ModuleHostCount(HostInterruptDestroy, true, MODULE_HOST_LINE(MODULE_HOST_HDMI_ID, 4U)) == 1U);
    assert(ModuleHostCount(HostInterruptDestroy, true, MODULE_HOST_LINE(MODULE_HOST_HDMI_ID, 5U)) == 1U);
    assert(ModuleHostFindLast(HostInterruptDestroy) < ModuleHostFind(HostSetStageStop, 0));
}

// A platform start that fails late, and a service that does not start, leave no line.
static void
__TestFailedStart(void)
{
    uint64_t until;

    __Load();
    ModuleHostFailCall(HostHwInitScaler, 1U, OS_ETIMEOUT);
    __RegisterAll();
    assert(g_device.Stage == BcmDisplayDeviceStopped && g_detect == UUID_INVALID && g_closed == 2);
    assert(!ModuleHostLineReserved());
    __Unload();

    __Load();
    ModuleHostFailCall(HostServiceCreate, 1U, OS_EOOM);
    __RegisterAll();
    ModuleHostStartJob(g_detect);
    assert(g_device.Stage == BcmDisplayDeviceStopped && g_closed == 2 && !ModuleHostLineReserved());

    // The registers are gone, so the job has ended.
    assert(!ModuleHostJobWaits(g_detect, &until) && __Reads() == 1U);
    __Unload();
}

// A wake is not lost when the clock cannot be read.
static void
__TestRoundWithoutAClock(void)
{
    uint32_t times;

    __Load();
    __Serve();
    __Fire(__CONNECTED_ENTRY);
    times = ModuleHostCount(HostGetTime, false, 0);
    ModuleHostFailCall(HostGetTime, times + 1U, OS_EUNKNOWN);
    assert(ModuleHostWakeJob(g_detect));
    assert(ModuleHostSleeps() == 1U && __Reads() == 2U);
    assert(ModuleHostLogContains("hot plug round 2: 1 hpd-connected") == 1U);
    __Unload();
}

// Only one failure can be armed, so this one is armed inside the call that fails.
static void
__FailFirstDisable(void* context)
{
    (void)context;
    ModuleHostFailCall(HostInterruptDisable, 1U, OS_ETIMEOUT);
}

// Without the job nobody looks at the lines, so they are off.
static void
__TestLinesOffWithoutJob(void)
{
    __Load();
    ModuleHostFailCall(HostJobQueue, 4U, OS_EOOM);
    __RegisterAll();
    __CheckServing();
    assert(!ModuleHostLineOn(MODULE_HOST_HDMI_ID, __CONNECTED_ENTRY));
    assert(!ModuleHostLineOn(MODULE_HOST_HDMI_ID, __REMOVED_ENTRY));
    assert(ModuleHostLineOn(MODULE_HOST_PV_ID, 0U));
    assert(ModuleHostCount(HostInterruptDisable, false, 0) == 2U);
    assert(g_device.Hotplug.Lines == BcmDisplayHotplugLinesMissing);
    assert(!ModuleHostDeliver(MODULE_HOST_HDMI_ID, __CONNECTED_ENTRY));
    assert(!ModuleHostDeliver(MODULE_HOST_HDMI_ID, __REMOVED_ENTRY));
    __Unload();

    // A line that cannot be turned off is logged, and the other one still goes off.
    __Load();
    ModuleHostFailCall(HostJobQueue, 4U, OS_EOOM);
    ModuleHostDuringCall(HostInterruptDisable, __FailFirstDisable, NULL);
    __RegisterAll();
    __CheckServing();
    assert(ModuleHostLogContains("turning off hot plug line hpd-connected failed") == 1U);
    assert(!ModuleHostLineOn(MODULE_HOST_HDMI_ID, __REMOVED_ENTRY));
    __Unload();
}

int
main(void)
{
    __TestServiceFollowsDetection();
    __TestServiceAfterFailures();
    __TestServiceWithoutJob();
    __TestUnloadDuringDetection();
    __TestNoStartDuringUnload();
    __TestWorkerReadsTimeUnderLock();
    __TestInterruptRunsOneRound();
    __TestEventsWakeTheirJobs();
    __TestInterruptDuringARound();
    __TestStartWithoutALine();
    __TestSecondRead();
    __TestInterruptDuringTheSecondWait();
    __TestSecondReadBesideThePoll();
    __TestSecondReadAfterTheStart();
    __TestUnloadAfterASilentMonitor();
    __TestUnloadEndsTheRounds();
    __TestFailedStart();
    __TestRoundWithoutAClock();
    __TestLinesOffWithoutJob();
    printf("start_test: PASSED\n");
    return 0;
}
