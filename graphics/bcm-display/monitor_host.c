/**
 * Copyright 2026, Philip Meulengracht
 *
 * Stand-in for the monitor on HDMI0, the I2C driver and the shared buffer
 * (monitor_host.h).
 */

#include <assert.h>
#include <ctt_i2c_service_client.h>
#include <errno.h>
#include <gracht/client.h>
#include <gracht/link/vali.h>
#include <os/convert/grants.h>
#include <os/memory.h>
#include <os/shm.h>
#include <string.h>

#include "module_host.h"
#include "monitor_host.h"

#define __BUFFER_ID  7950U
#define __GRANT_ID   7960U
#define __PAGE_BYTES 4096U
#define __MAX_BLOCKS 256U
#define __MAX_FAULTS 8U

// The longest message of the BSC driver that another message may follow.
#define __STEP_BYTES 32U

#define __SEGMENT_ADDRESS 0x30U
#define __EDID_ADDRESS    0x50U

// Whether the shared buffer or its grant exists.
enum __ObjectState {
    __ObjectNone = 0,
    __ObjectLive
};

// Where the last call to the driver is.
// Idle: No call waits for its answer.
// Sent: The call was sent and not awaited yet.
// Answered: The answer can be read.
// Abandoned: The wait ran out. The driver may still write into the buffer.
enum __CallState {
    __CallIdle = 0,
    __CallSent,
    __CallAnswered,
    __CallAbandoned
};

struct __FaultRange {
    uint32_t          First;
    uint32_t          Count;
    enum MonitorFault Fault;
};

struct __Answer {
    oserr_t             Result;
    enum ctt_i2c_status Status;
    uint32_t            Completed;
    uint32_t            Written;
    uint32_t            Read;
};

struct __Monitor {
    enum MonitorConnection Connection;
    uint8_t                Blocks[__MAX_BLOCKS * EDID_BLOCK_BYTES];
    uint32_t               BlockCount;
    struct __FaultRange    Faults[__MAX_FAULTS];
    uint32_t               FaultCount;
    uint64_t               TransferNs;
    struct MonitorTransfer Transfers[MONITOR_MAX_TRANSFERS];
    uint32_t               TransferCount;
    enum __CallState       Call;
    struct __Answer        Answer;
    uint32_t               RuleFaults;
    uint32_t               Refusals;
    bool                   FailBuffer;
    bool                   FailGrant;
    enum __ObjectState     Buffer;
    enum __ObjectState     Grant;
    uint8_t                Memory[__PAGE_BYTES];
};

static struct __Monitor g_monitor;

/////////////////////////////////////////////////////////////////////////////
// Test controls.

void
MonitorHostReset(void)
{
    memset(&g_monitor, 0, sizeof(g_monitor));
}

void
MonitorHostSetBlocks(const uint8_t* blocks, uint32_t count)
{
    assert(count <= __MAX_BLOCKS);
    memcpy(g_monitor.Blocks, blocks, (size_t)count * EDID_BLOCK_BYTES);
    g_monitor.BlockCount = count;
}

void
MonitorHostSetConnection(enum MonitorConnection connection)
{
    g_monitor.Connection = connection;
}

void
MonitorHostSetFault(uint32_t first, uint32_t count, enum MonitorFault fault)
{
    assert(g_monitor.FaultCount < __MAX_FAULTS);
    g_monitor.Faults[g_monitor.FaultCount++] = (struct __FaultRange) { first, count, fault };
}

void
MonitorHostSetTransferTime(uint64_t nanoseconds)
{
    g_monitor.TransferNs = nanoseconds;
}

void
MonitorHostFailBuffer(void)
{
    g_monitor.FailBuffer = true;
}

void
MonitorHostFailGrant(void)
{
    g_monitor.FailGrant = true;
}

const struct MonitorTransfer*
MonitorHostTransfers(uint32_t* countOut)
{
    *countOut = g_monitor.TransferCount;
    return g_monitor.Transfers;
}

uint32_t
MonitorHostFaults(void)
{
    return g_monitor.RuleFaults;
}

uint32_t
MonitorHostRefusals(void)
{
    return g_monitor.Refusals;
}

bool
MonitorHostBufferLeft(void)
{
    return g_monitor.Buffer != __ObjectNone || g_monitor.Grant != __ObjectNone;
}

/////////////////////////////////////////////////////////////////////////////
// deviced: the connections of HDMI0.

oserr_t
DeviceConnectionsQuery(uuid_t device, uint32_t index, struct DeviceConnectionsRequest* answer)
{
    uint32_t count = 1U;
    uint32_t i2cIndex = 0U;
    oserr_t  status;

    status = ModuleHostNoteCall(HostConnectionsQuery, index);
    if (status != OS_EOK) {
        return status;
    }
    if (device != MODULE_HOST_HDMI_ID) {
        return OS_ENOENT;
    }
    if (g_monitor.Connection == MonitorConnectionUnsupported) {
        return OS_ENOTSUPPORTED;
    }
    if (g_monitor.Connection == MonitorConnectionNone) {
        count = 0U;
    } else if (g_monitor.Connection == MonitorConnectionSecond) {
        count = 2U;
        i2cIndex = 1U;
    }
    if (index != DEVICE_CONNECTIONS_DEVICE &&
        (index >= count || g_monitor.Connection == MonitorConnectionLost)) {
        return OS_ENOENT;
    }

    memset(answer, 0, sizeof(*answer));
    answer->Version = DEVICE_CONNECTIONS_VERSION;
    answer->Index = index;
    answer->ConnectionCount = count;
    if (index == DEVICE_CONNECTIONS_DEVICE) {
        return OS_EOK;
    }

    answer->Connection.InterruptIndex = DEVICE_CONNECTION_NO_INTERRUPT;
    answer->Connection.ControllerId = MONITOR_CONTROLLER_ID;
    answer->Connection.ControllerDriver = MONITOR_DRIVER_ID;
    if (g_monitor.Connection == MonitorConnectionOther || index != i2cIndex) {
        answer->Connection.Kind = DeviceConnectionGpioIo;
        answer->Connection.ControllerId += 50U;
        answer->Connection.ControllerDriver += 50U;
        return OS_EOK;
    }
    answer->Connection.Kind = DeviceConnectionI2c;
    if (g_monitor.Connection == MonitorConnectionEnded || g_monitor.Connection == MonitorConnectionNoController) {
        answer->Connection.ControllerId = UUID_INVALID;
    }
    if (g_monitor.Connection == MonitorConnectionEnded || g_monitor.Connection == MonitorConnectionNoDriver) {
        answer->Connection.ControllerDriver = UUID_INVALID;
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The I2C driver.

// Checks the form of a call as __AddMessage and __RunCall of the I2C library
// and the BSC engine do.
static oserr_t
__CheckCall(
    uuid_t                         deviceId,
    const struct ctt_i2c_message*  messages,
    uint32_t                       messageCount,
    uint32_t                       writeCount,
    const struct sys_shm_transfer* readBuffer)
{
    SHMTransfer_t transfer;
    uint32_t      written = 0;
    uint32_t      read = 0;

    if (messageCount == 0 || messageCount > CTT_I2C_LIMIT_MESSAGES) {
        return OS_EINVALPARAMS;
    }
    for (uint32_t i = 0; i < messageCount; i++) {
        bool      isRead = messages[i].direction == CTT_I2C_DIRECTION_READ;
        uint32_t* sum = isRead ? &read : &written;
        uint32_t  limit = isRead ? CTT_I2C_LIMIT_READ_BYTES : CTT_I2C_LIMIT_WRITE_BYTES;

        if (messages[i].address < 0x08U || messages[i].address > 0x77U ||
            (!isRead && messages[i].direction != CTT_I2C_DIRECTION_WRITE) ||
            messages[i].length == 0 || messages[i].length > limit - *sum) {
            return OS_EINVALPARAMS;
        }
        *sum += messages[i].length;
    }
    if (written != writeCount) {
        return OS_EINVALPARAMS;
    }
    if (read != 0) {
        if (__FromSysSHMTransfer(readBuffer, &transfer) != OS_EOK || transfer.RequestedLength < read ||
            transfer.Token.ExportGlobalHandleID != __GRANT_ID || g_monitor.Grant != __ObjectLive ||
            (transfer.Token.Options.Scope & (GrantTokenScopeRead | GrantTokenScopeWrite)) !=
                (GrantTokenScopeRead | GrantTokenScopeWrite)) {
            return OS_EINVALPARAMS;
        }
    }
    if (deviceId != MONITOR_CONTROLLER_ID) {
        return OS_ENOENT;
    }
    for (uint32_t i = 0; i + 1U < messageCount; i++) {
        if (messages[i].length > __STEP_BYTES) {
            return OS_ENOTSUPPORTED;
        }
    }
    return OS_EOK;
}

// Notes which block the transfer reads. A monitor only knows this form of a
// read: the segment, the offset and the bytes.
static void
__NoteTransfer(
    const struct ctt_i2c_message* messages,
    uint32_t                      messageCount,
    const uint8_t*                writeData)
{
    struct MonitorTransfer* transfer = &g_monitor.Transfers[g_monitor.TransferCount - 1U];
    uint32_t                segment = 0;
    uint32_t                next = 0;

    transfer->Messages = messageCount;
    transfer->Block = UINT32_MAX;
    if (messages[0].address == __SEGMENT_ADDRESS && messages[0].direction == CTT_I2C_DIRECTION_WRITE &&
        messages[0].length == 1U) {
        transfer->SegmentWritten = true;
        segment = writeData[0];
        next = 1U;
    }
    if (messageCount == next + 2U && messages[next].address == __EDID_ADDRESS &&
        messages[next].direction == CTT_I2C_DIRECTION_WRITE && messages[next].length == 1U &&
        messages[next + 1U].address == __EDID_ADDRESS &&
        messages[next + 1U].direction == CTT_I2C_DIRECTION_READ &&
        messages[next + 1U].length == EDID_BLOCK_BYTES && writeData[next] % EDID_BLOCK_BYTES == 0) {
        transfer->Block = segment * 2U + writeData[next] / EDID_BLOCK_BYTES;
    }
}

static const enum MonitorFault*
__FindFault(void)
{
    for (uint32_t i = 0; i < g_monitor.FaultCount; i++) {
        const struct __FaultRange* range = &g_monitor.Faults[i];

        if (g_monitor.TransferCount >= range->First && g_monitor.TransferCount - range->First < range->Count) {
            return &range->Fault;
        }
    }
    return NULL;
}

static uuid_t
__Endpoint(struct gracht_message_context* context)
{
    return ((struct vali_link_message*)context)->address.Data.GlobalHandleID;
}

int
ctt_i2c_transfer_list(gracht_client_t* client, struct gracht_message_context* context, const uuid_t deviceId,
                      const struct ctt_i2c_message* messages, const uint32_t messages_count,
                      const uint8_t* writeData, const uint32_t writeData_count,
                      const struct sys_shm_transfer* readBuffer)
{
    const enum MonitorFault* fault;
    struct __Answer*         answer = &g_monitor.Answer;
    oserr_t                  status;

    (void)client;
    if (__Endpoint(context) != MONITOR_DRIVER_ID || ModuleHostLockHeld() || g_monitor.Call != __CallIdle) {
        g_monitor.RuleFaults++;
    }
    assert(g_monitor.TransferCount < MONITOR_MAX_TRANSFERS);
    g_monitor.TransferCount++;
    status = ModuleHostNoteCall(HostI2cTransfer, g_monitor.TransferCount);
    fault = __FindFault();
    if (status != OS_EOK || (fault != NULL && *fault == MonitorNotSent)) {
        return -1;
    }

    g_monitor.Call = __CallSent;
    memset(answer, 0, sizeof(*answer));
    answer->Result = __CheckCall(deviceId, messages, messages_count, writeData_count, readBuffer);
    if (answer->Result != OS_EOK) {
        g_monitor.Refusals++;
        return 0;
    }
    __NoteTransfer(messages, messages_count, writeData);
    answer->Completed = messages_count;
    answer->Written = writeData_count;
    answer->Read = EDID_BLOCK_BYTES;
    return 0;
}

// Ends a transfer before its last message.
static void
__FailAt(uint32_t message, uint32_t written, enum ctt_i2c_status status)
{
    g_monitor.Answer.Status = status;
    g_monitor.Answer.Completed = message;
    g_monitor.Answer.Written = written;
    g_monitor.Answer.Read = 0;
}

// Carries out the transfer that was sent last.
static void
__RunTransfer(const enum MonitorFault* fault)
{
    const struct MonitorTransfer* transfer = &g_monitor.Transfers[g_monitor.TransferCount - 1U];
    struct __Answer*              answer = &g_monitor.Answer;

    if (!ModuleHostCableIn() || transfer->Block >= g_monitor.BlockCount) {
        __FailAt(0, 0, CTT_I2C_STATUS_ADDRESS_NACK);
        return;
    }
    memcpy(g_monitor.Memory, &g_monitor.Blocks[transfer->Block * EDID_BLOCK_BYTES], EDID_BLOCK_BYTES);
    if (fault == NULL) {
        return;
    }

    switch (*fault) {
        case MonitorNack:
            __FailAt(0, 0, CTT_I2C_STATUS_ADDRESS_NACK);
            break;
        case MonitorTimeout:
            __FailAt(transfer->Messages - 1U, transfer->Messages - 1U, CTT_I2C_STATUS_TIMEOUT);
            break;
        case MonitorNackWithFullCount:
            answer->Status = CTT_I2C_STATUS_ADDRESS_NACK;
            break;
        case MonitorShortRead:
            answer->Read--;
            break;
        case MonitorShortCount:
            answer->Completed--;
            break;
        case MonitorShortWrite:
            answer->Written--;
            break;
        case MonitorBadChecksum:
            g_monitor.Memory[EDID_BLOCK_BYTES - 1U] ^= 0x10U;
            break;
        case MonitorBadHeader:
            memset(&g_monitor.Memory[1], 0, 3);
            break;
        case MonitorZeros:
            memset(g_monitor.Memory, 0, EDID_BLOCK_BYTES);
            break;
        case MonitorRefused:
            memset(answer, 0, sizeof(*answer));
            answer->Result = OS_EBUSY;
            break;
        default:
            break;
    }
}

int
MonitorHostAwait(unsigned int flags, uint32_t timeoutMs)
{
    const enum MonitorFault* fault = __FindFault();
    oserr_t                  status;

    if (!(flags & GRACHT_AWAIT_ASYNC) || timeoutMs < 12000U || ModuleHostLockHeld() ||
        g_monitor.Call != __CallSent) {
        g_monitor.RuleFaults++;
    }
    status = ModuleHostNoteCall(HostI2cAwait, g_monitor.TransferCount);
    if (status != OS_EOK || (fault != NULL && *fault == MonitorNoAnswer)) {
        ModuleHostAdvanceClock((uint64_t)timeoutMs * 1000000U);
        g_monitor.Call = __CallAbandoned;
        errno = ETIMEDOUT;
        return -1;
    }

    ModuleHostAdvanceClock(g_monitor.TransferNs);
    g_monitor.Call = __CallAnswered;
    if (g_monitor.Answer.Result == OS_EOK) {
        __RunTransfer(fault);
    }
    return 0;
}

int
ctt_i2c_transfer_list_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result_out,
                             enum ctt_i2c_status* status_out, uint32_t* completed_out, uint32_t* written_out,
                             uint32_t* read_out)
{
    const enum MonitorFault* fault = __FindFault();

    (void)client;
    if (__Endpoint(context) != MONITOR_DRIVER_ID || g_monitor.Call != __CallAnswered) {
        g_monitor.RuleFaults++;
    }
    g_monitor.Call = __CallIdle;
    if (fault != NULL && *fault == MonitorBrokenAnswer) {
        return -1;
    }
    *result_out = g_monitor.Answer.Result;
    *status_out = g_monitor.Answer.Status;
    *completed_out = g_monitor.Answer.Completed;
    *written_out = g_monitor.Answer.Written;
    *read_out = g_monitor.Answer.Read;
    return 0;
}

bool
MonitorHostIsDriver(uuid_t endpoint)
{
    return endpoint == MONITOR_DRIVER_ID;
}

/////////////////////////////////////////////////////////////////////////////
// The shared buffer.

size_t
MemoryPageSize(void)
{
    return __PAGE_BYTES;
}

oserr_t
SHMCreate(SHM_t* shm, OSHandle_t* handle)
{
    assert(shm->Size == __PAGE_BYTES && g_monitor.Buffer == __ObjectNone);
    if (g_monitor.FailBuffer) {
        return OS_EOOM;
    }
    g_monitor.Buffer = __ObjectLive;
    memset(handle, 0, sizeof(*handle));
    handle->ID = __BUFFER_ID;
    handle->Payload = g_monitor.Memory;
    return OS_EOK;
}

bool
MonitorHostIsBuffer(uuid_t handleId)
{
    return handleId == __BUFFER_ID;
}

bool
MonitorHostIsGrant(uuid_t handleId)
{
    return handleId == __GRANT_ID;
}

oserr_t
MonitorHostGrantCreate(uuid_t handleId, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    if (!MonitorHostIsBuffer(handleId) || g_monitor.Buffer != __ObjectLive) {
        return OS_ENOENT;
    }
    if (g_monitor.FailGrant) {
        return OS_EOOM;
    }
    memset(tokenOut, 0, sizeof(*tokenOut));
    tokenOut->Version = GRANT_TOKEN_VERSION;
    tokenOut->Options = *options;
    tokenOut->ExportGlobalHandleID = __GRANT_ID;
    tokenOut->ControlHandleID = __GRANT_ID;
    g_monitor.Grant = __ObjectLive;
    return OS_EOK;
}

oserr_t
MonitorHostGrantRevoke(void)
{
    if (g_monitor.Grant != __ObjectLive) {
        return OS_ENOENT;
    }
    g_monitor.Grant = __ObjectNone;
    return OS_EOK;
}

void
MonitorHostBufferRelease(OSHandle_t* handle)
{
    assert(g_monitor.Buffer == __ObjectLive);
    if (g_monitor.Grant != __ObjectNone) {
        g_monitor.RuleFaults++;
    }
    g_monitor.Buffer = __ObjectNone;
    handle->ID = UUID_INVALID;
}
