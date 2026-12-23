// The client receive callback must not issue any blocking USB control request.
#include "../modules/serial/usb/hub/events.c"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static usched_task_fn g_worker;
static void*         g_context;
static unsigned int  g_queued;
static unsigned int  g_handled;
static unsigned int  g_recovery;
static unsigned int  g_joins;
static unsigned int  g_scans;
static bool          g_failQueue;
static bool          g_inCallback;
static uint8_t       g_changes[3][32];

// The results of the three steps of a stall recovery, and the lines it logs.
static enum USBTransferCode g_clearResult = USBTRANSFERCODE_SUCCESS;
static oserr_t              g_resetResult = OS_EOK;
static oserr_t              g_restartResult = OS_EOK;
static unsigned int         g_warnings;
static unsigned int         g_errors;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    } else if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

void
HubEnumeratePorts(
    _In_ HubDevice_t* hub)
{
    CHECK(!g_inCallback);
    g_scans++;
}

uuid_t
usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void*         argument)
{
    g_queued++;
    if (g_failQueue) {
        return UUID_INVALID;
    }
    g_worker = entry;
    g_context = argument;
    return 17;
}

int
usched_job_join(
    _In_ uuid_t job,
    _Out_ int*  exitCode)
{
    CHECK(job == 17 && exitCode != NULL);
    g_joins++;
    g_worker(g_context, NULL);
    *exitCode = 0;
    return 0;
}

enum USBTransferCode
UsbClearFeature(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               target,
    _In_ uint16_t              index,
    _In_ uint16_t              feature)
{
    CHECK(!g_inCallback && g_recovery++ == 0);
    CHECK(target == USBPACKET_DIRECTION_ENDPOINT && index == 1 && feature == USB_FEATURE_HALT);
    return g_clearResult;
}

oserr_t
UsbEndpointReset(
    _In_ usb_device_context_t* context,
    _In_ uint8_t               endpoint)
{
    CHECK(!g_inCallback && g_recovery++ == 1 && endpoint == 1);
    return g_resetResult;
}

oserr_t
UsbTransferResetPeriodic(
    _In_ usb_device_context_t* context,
    _In_ uuid_t                transferId)
{
    CHECK(!g_inCallback && g_recovery++ == 2 && transferId == 23);
    return g_restartResult;
}

void
HubInterrupt(
    _In_ HubDevice_t*   hub,
    _In_ const uint8_t* changes)
{
    CHECK(!g_inCallback && g_handled < 3);
    memcpy(g_changes[g_handled++], changes, 32);
    if (g_handled == 1) {
        // Model the receive loop delivering another bitmap during a control RPC.
        ((uint8_t*)hub->Buffer)[0] = 0x80;
        HubEventsQueue(hub, USBTRANSFERCODE_SUCCESS, 0);
        CHECK(changes[0] == 0x0a && g_queued == 1);
    }
}

// Stalls the status endpoint of a running hub and lets the job recover it. Every
// step runs, whatever the one before answered.
static void
__Recover(
    _In_ HubDevice_t*         hub,
    _In_ enum USBTransferCode clearResult,
    _In_ oserr_t              resetResult,
    _In_ oserr_t              restartResult)
{
    g_clearResult = clearResult;
    g_resetResult = resetResult;
    g_restartResult = restartResult;
    g_warnings = g_errors = 0;
    g_recovery = 0;
    // The status change that comes with the stall is none of the three that
    // main counts.
    g_handled = 1;
    HubEventsQueue(hub, USBTRANSFERCODE_STALL, 0);
    g_worker(g_context, NULL);
    CHECK(g_recovery == 3 && g_handled == 2 && hub->Events.Job == UUID_INVALID);
}

static void
__TestFailedRecovery(
    _In_ HubDevice_t* hub)
{
    hub->Events.State = HUB_EVENTS_RUNNING;
    __Recover(hub, USBTRANSFERCODE_SUCCESS, OS_EOK, OS_EOK);
    CHECK(g_warnings == 0 && g_errors == 0);

    // The xHCI driver started the transfer itself, or the endpoint was not
    // halted at the controller.
    __Recover(hub, USBTRANSFERCODE_SUCCESS, OS_EOK, OS_EBUSY);
    __Recover(hub, USBTRANSFERCODE_SUCCESS, OS_EINPROGRESS, OS_EBUSY);
    CHECK(g_warnings == 0 && g_errors == 0);

    // The transfer does not run again, so the hub is silent from here on.
    __Recover(hub, USBTRANSFERCODE_SUCCESS, OS_EOK, OS_EUNKNOWN);
    CHECK(g_warnings == 0 && g_errors == 1);
    __Recover(hub, USBTRANSFERCODE_SUCCESS, OS_EOK, OS_ENOENT);
    CHECK(g_warnings == 0 && g_errors == 1);

    __Recover(hub, USBTRANSFERCODE_STALL, OS_EOK, OS_EOK);
    CHECK(g_warnings == 1 && g_errors == 0);
    __Recover(hub, USBTRANSFERCODE_SUCCESS, OS_EDEVFAULT, OS_EOK);
    CHECK(g_warnings == 1 && g_errors == 0);
}

int
main(void)
{
    uint8_t                   buffer[256] = {0};
    UsbDevice_t               device = {0};
    usb_endpoint_descriptor_t endpoint = { .Address = 0x81 };
    HubDevice_t               hub = {0};

    hub.Base = &device;
    hub.Buffer = (uintptr_t*)buffer;
    hub.Interrupt = &endpoint;
    hub.PortCount = 255;
    hub.TransferId = 23;
    hub.Events.Job = UUID_INVALID;
    g_inCallback = true;
    HubEventsStart(&hub);
    CHECK(g_scans == 0);
    buffer[32] = 2;
    buffer[63] = 0x80;
    HubEventsQueue(&hub, USBTRANSFERCODE_SUCCESS, 32);
    buffer[32] = 8;
    HubEventsQueue(&hub, USBTRANSFERCODE_SUCCESS, 32);
    HubEventsQueue(&hub, USBTRANSFERCODE_STALL, 0);
    memset(buffer, 0, sizeof(buffer));
    CHECK(g_queued == 1 && g_handled == 0 && g_recovery == 0);
    g_inCallback = false;
    g_worker(g_context, NULL);
    CHECK(g_scans == 1);
    CHECK(g_handled == 2 && g_recovery == 3 && hub.Events.Job == UUID_INVALID);
    CHECK(g_changes[0][0] == 0x0a && g_changes[0][31] == 0x80);
    CHECK(g_changes[1][0] == 0x80 && g_changes[1][31] == 0);

    // Invalid offsets cannot read beyond the periodic buffer or schedule work.
    HubEventsQueue(&hub, USBTRANSFERCODE_SUCCESS, 225);
    CHECK(g_queued == 1);
    g_failQueue = true;
    buffer[0] = 4;
    HubEventsQueue(&hub, USBTRANSFERCODE_SUCCESS, 0);
    CHECK(hub.Events.Job == UUID_INVALID && hub.Events.Changes[0] == 4);
    g_failQueue = false;
    buffer[0] = 2;
    HubEventsQueue(&hub, USBTRANSFERCODE_SUCCESS, 0);
    g_worker(g_context, NULL);
    CHECK(g_handled == 3 && g_changes[2][0] == 6);

    // Only a transfer that succeeded has written a report. The others leave what
    // the buffer had before, and nothing is queued.
    hub.Events.Pending = false;
    memset(hub.Events.Changes, 0, sizeof(hub.Events.Changes));
    memset(buffer, 0x55, sizeof(buffer));
    HubEventsQueue(&hub, USBTRANSFERCODE_CANCELLED, 0);
    HubEventsQueue(&hub, USBTRANSFERCODE_NORESPONSE, 0);
    HubEventsQueue(&hub, USBTRANSFERCODE_INVALID, 0);
    CHECK(hub.Events.Job == UUID_INVALID && !hub.Events.Pending && !hub.Events.Stalled);
    CHECK(hub.Events.Changes[0] == 0 && g_queued == 3);
    memset(buffer, 0, sizeof(buffer));

    HubEventsStart(&hub);
    HubEventsStop(&hub);
    CHECK(g_joins == 1 && g_handled == 3 && g_scans == 1 && hub.Events.Job == UUID_INVALID);
    HubEventsQueue(&hub, USBTRANSFERCODE_SUCCESS, 0);
    CHECK(g_queued == 4);
    __TestFailedRecovery(&hub);
    puts("USB hub deferred status, bitmap ownership, coalescing and teardown: PASS");
    return 0;
}
