// Checks the cache flush of the USB mass storage driver
// (ctt_storage_flush_invocation in modules/storage/msd/functions.c) against
// a bulk-only disk modelled in the USB transfer doubles below.
//
// The model takes each command block (CBW), answers REQUEST SENSE with the
// sense data the test sets, and ends every command with a status block (CSW)
// whose status the test sets per command. The production sources of the
// command path and of the bulk-only transport are compiled into this file.
// The UFI transport is a double that only records the commands it is given.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef MSD_FUNCTIONS_SOURCE
#define MSD_FUNCTIONS_SOURCE "../modules/storage/msd/functions.c"
#endif
#include MSD_FUNCTIONS_SOURCE
#include "../modules/storage/msd/protocols/bulk.c"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define TEST_DEVICE_ID   7
#define TEST_POOL_HANDLE 33
#define MAX_COMMANDS     16

// How the modelled disk ends a command.
enum TestCommandEnd {
    // A valid CSW with status 0.
    TestEndPassed,
    // A valid CSW with status 1 (command failed). Sense data follows.
    TestEndFailed,
    // A valid CSW with status 2 (phase error).
    TestEndPhaseError,
    // A CSW with status 1 but a wrong signature.
    TestEndFailedBadSignature,
    // A CSW with status 1 but a tag that belongs to no command block.
    TestEndFailedBadTag,
    // The command block transfer fails with a STALL.
    TestEndCommandStall
};

static MSDDevice_t g_device;
static UsbDevice_t g_usbDevice;
static usb_endpoint_descriptor_t g_in;
static usb_endpoint_descriptor_t g_out;

// The commands the disk received, in order, and the last SYNCHRONIZE CACHE.
static uint8_t           g_commands[MAX_COMMANDS];
static int               g_commandCount;
static MsdCommandBlock_t g_syncBlock;

// How SYNCHRONIZE CACHE ends, and how REQUEST SENSE ends.
static enum TestCommandEnd g_syncEnd;
static enum TestCommandEnd g_senseEnd;
static uint8_t             g_sense[sizeof(ScsiSense_t)];

// The stage the next IN transfer belongs to, set by the last command block.
static bool g_senseDataPending;

// The last transfer prepared by UsbTransferInitialize.
static enum USBTransferDirection g_transferDirection;
static size_t                    g_transferOffset;
static size_t                    g_transferLength;

static bool    g_commandLocked;
static int     g_flushAnswers;
static oserr_t g_flushResult;
static int     g_warnings;

void
spinlock_init(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format,
    ...)
{
    va_list arguments;

    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    putchar('\n');
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
}

BufferPool_t*
UsbRetrievePool(void)
{
    return (BufferPool_t*)1;
}

oserr_t
BufferPoolAllocate(
    _In_  BufferPool_t* pool,
    _In_  size_t        length,
    _Out_ void**        addressOut)
{
    CHECK(pool == (BufferPool_t*)1);
    *addressOut = calloc(1, length);
    return *addressOut != NULL ? OS_EOK : OS_EOOM;
}

oserr_t
BufferPoolFree(
    _In_ BufferPool_t* pool,
    _In_ void*         address)
{
    CHECK(pool == (BufferPool_t*)1);
    free(address);
    return OS_EOK;
}

uuid_t
BufferPoolHandle(
    _In_ BufferPool_t* pool)
{
    CHECK(pool == (BufferPool_t*)1);
    return TEST_POOL_HANDLE;
}

// The model reads and writes pool memory directly, so the offset is the
// CPU address.
size_t
BufferPoolOffset(
    _In_ BufferPool_t* pool,
    _In_ void*         address)
{
    CHECK(pool == (BufferPool_t*)1);
    return (size_t)(uintptr_t)address;
}

void
UsbTransferInitialize(
    _In_ USBTransfer_t*             transfer,
    _In_ usb_device_context_t*      device,
    _In_ usb_endpoint_descriptor_t* endpoint,
    _In_ enum USBTransferType       type,
    _In_ enum USBTransferDirection  direction,
    _In_ unsigned int               flags,
    _In_ uuid_t                     dataBufferHandle,
    _In_ size_t                     dataBufferOffset,
    _In_ size_t                     dataLength)
{
    (void)transfer;
    (void)flags;
    CHECK(device == &g_usbDevice.DeviceContext && type == USBTRANSFER_TYPE_BULK);
    CHECK(endpoint == (direction == USBTRANSFER_DIRECTION_IN ? &g_in : &g_out));
    CHECK(dataBufferHandle == TEST_POOL_HANDLE);
    g_transferDirection = direction;
    g_transferOffset = dataBufferOffset;
    g_transferLength = dataLength;
}

static enum TestCommandEnd
__CommandEnd(
    _In_ uint8_t command)
{
    return command == SCSI_SYNC_CACHE ? g_syncEnd : g_senseEnd;
}

// A command block goes out, then sense data comes in for REQUEST SENSE, and
// a status block ends each command. Every transfer of a flush has its time limit.
oserr_t
UsbTransferQueue(
    _In_  usb_device_context_t* deviceContext,
    _In_  USBTransfer_t*        transfer,
    _In_  uint32_t              timeoutMs,
    _Out_ enum USBTransferCode* transferResultOut,
    _Out_ size_t*               bytesTransferredOut)
{
    MsdCommandBlock_t*  block;
    MsdCommandStatus_t* status;
    uint8_t             command;

    (void)deviceContext;
    (void)transfer;
    CHECK(timeoutMs == MSD_FLUSH_TRANSFER_TIMEOUT_MS && g_commandLocked);
    *transferResultOut = USBTRANSFERCODE_SUCCESS;
    *bytesTransferredOut = g_transferLength;

    if (g_transferDirection == USBTRANSFER_DIRECTION_OUT) {
        block = (MsdCommandBlock_t*)(uintptr_t)g_transferOffset;
        CHECK(g_transferLength == sizeof(MsdCommandBlock_t) && block->Signature == MSD_CBW_SIGNATURE);
        CHECK(g_commandCount < MAX_COMMANDS);
        command = block->CommandBytes[0];
        g_commands[g_commandCount++] = command;
        if (command == SCSI_SYNC_CACHE) {
            g_syncBlock = *block;
        }
        if (__CommandEnd(command) == TestEndCommandStall) {
            *transferResultOut = USBTRANSFERCODE_STALL;
            *bytesTransferredOut = 0;
            return OS_EOK;
        }
        g_senseDataPending = command == SCSI_REQUEST_SENSE;
        return OS_EOK;
    }

    if (g_senseDataPending) {
        CHECK(g_transferLength == sizeof(ScsiSense_t));
        memcpy((void*)(uintptr_t)g_transferOffset, g_sense, sizeof(g_sense));
        g_senseDataPending = false;
        return OS_EOK;
    }

    // The status block of the last command.
    CHECK(g_commandCount > 0 && g_transferLength == sizeof(MsdCommandStatus_t));
    command = g_commands[g_commandCount - 1];
    status = (MsdCommandStatus_t*)(uintptr_t)g_transferOffset;
    status->Signature = MSD_CSW_OK_SIGNATURE;
    status->Tag = MSD_TAG_SIGNATURE | command;
    status->DataResidue = 0;
    switch (__CommandEnd(command)) {
        case TestEndFailed:
            status->Status = MSD_CSW_FAIL;
            break;
        case TestEndPhaseError:
            status->Status = MSD_CSW_PHASE_ERROR;
            break;
        case TestEndFailedBadSignature:
            status->Signature = MSD_CBW_SIGNATURE;
            status->Status = MSD_CSW_FAIL;
            break;
        case TestEndFailedBadTag:
            status->Tag = 0x12345600U | command;
            status->Status = MSD_CSW_FAIL;
            break;
        default:
            status->Status = MSD_CSW_OK;
            break;
    }
    return OS_EOK;
}

enum USBTransferCode
UsbExecutePacket(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               direction,
    _In_ uint8_t               type,
    _In_ uint8_t               valueLow,
    _In_ uint8_t               valueHigh,
    _In_ uint16_t              index,
    _In_ uint16_t              length,
    _In_ void*                 buffer)
{
    (void)deviceContext;
    (void)direction;
    (void)type;
    (void)valueLow;
    (void)valueHigh;
    (void)index;
    (void)length;
    (void)buffer;
    return USBTRANSFERCODE_SUCCESS;
}

enum USBTransferCode
UsbClearFeature(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               target,
    _In_ uint16_t              index,
    _In_ uint16_t              feature)
{
    (void)deviceContext;
    (void)target;
    (void)index;
    (void)feature;
    return USBTRANSFERCODE_SUCCESS;
}

oserr_t
UsbEndpointReset(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               endpointAddress)
{
    (void)deviceContext;
    (void)endpointAddress;
    return OS_EOK;
}

// The UFI transport. Every command it is given is recorded and succeeds.
static oserr_t
__UfiInitialize(
    _In_ MSDDevice_t* device)
{
    (void)device;
    return OS_EOK;
}

static oserr_t
__UfiSendCommand(
    _In_  MSDDevice_t*          device,
    _In_  uint8_t               command,
    _In_  uint64_t              sector,
    _In_  size_t                length,
    _Out_ enum USBTransferCode* transferCodeOut)
{
    (void)device;
    (void)sector;
    (void)length;
    CHECK(g_commandCount < MAX_COMMANDS);
    g_commands[g_commandCount++] = command;
    *transferCodeOut = USBTRANSFERCODE_SUCCESS;
    return OS_EOK;
}

static oserr_t
__UfiGetStatus(
    _In_  MSDDevice_t*          device,
    _Out_ enum USBTransferCode* transferCodeOut)
{
    (void)device;
    *transferCodeOut = USBTRANSFERCODE_SUCCESS;
    return OS_EOK;
}

MSDOperations_t UfiOperations = {
    __UfiInitialize,
    __UfiSendCommand,
    NULL,
    NULL,
    __UfiGetStatus,
    NULL
};

// main.c counts the requests that use a disk.
// The command lock of the disk. No case runs two commands at once.
void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    CHECK(mutex == &g_device.CommandLock && !g_commandLocked);
    g_commandLocked = true;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    CHECK(mutex == &g_device.CommandLock && g_commandLocked);
    g_commandLocked = false;
}

oserr_t
MsdDeviceBeginUse(
    _In_  uuid_t        deviceId,
    _Out_ MSDDevice_t** msdDeviceOut)
{
    if (deviceId != TEST_DEVICE_ID) {
        return OS_ENOENT;
    }
    g_device.Users++;
    *msdDeviceOut = &g_device;
    return OS_EOK;
}

void
MsdDeviceGiveUp(
    _In_ MSDDevice_t* msdDevice)
{
    (void)msdDevice;
    CHECK(!"every transfer of this test is answered");
}

void
MsdDeviceEndUse(
    _In_ MSDDevice_t* msdDevice)
{
    CHECK(msdDevice == &g_device && g_device.Users == 1 && !g_commandLocked);
    g_device.Users--;
}

// The disk may be freed while the answer is sent, so its use has ended by then.
int
ctt_storage_flush_response(
    _In_ struct gracht_message* message,
    _In_ const oserr_t          result)
{
    (void)message;
    CHECK(g_device.Users == 0);
    g_flushAnswers++;
    g_flushResult = result;
    return 0;
}

static void
__SetupDevice(
    _In_ MsdProtocolType_t protocol)
{
    free(g_device.CommandBlock);
    free(g_device.StatusBlock);
    memset(&g_device, 0, sizeof(g_device));
    g_device.Device = &g_usbDevice;
    g_device.Protocol = protocol;
    g_device.State = MSD_DEVICE_READY;
    g_device.Operations = protocol == ProtocolBulk ? &BulkOperations : &UfiOperations;
    g_device.Descriptor.DeviceID = TEST_DEVICE_ID;
    g_device.Descriptor.SectorSize = 512;
    g_device.CommandBlock = calloc(1, sizeof(MsdCommandBlock_t));
    g_device.StatusBlock = calloc(1, sizeof(MsdCommandStatus_t));
    g_device.In = &g_in;
    g_device.Out = &g_out;
    CHECK(g_device.CommandBlock != NULL && g_device.StatusBlock != NULL);
}

// Fixed format sense data (response code 0x70) with the given key and code.
static void
__SetFixedSense(
    _In_ uint8_t key,
    _In_ uint8_t code)
{
    ScsiSense_t* sense = (ScsiSense_t*)g_sense;

    memset(g_sense, 0, sizeof(g_sense));
    sense->ResponseStatus = 0x70;
    sense->Flags = key;
    sense->AdditionalLength = 10;
    sense->AdditionalSenseCode = code;
}

// Clears the record of commands and runs one flush. Returns its answer.
static oserr_t
__Flush(
    _In_ uuid_t deviceId)
{
    int answers = g_flushAnswers;

    g_commandCount = 0;
    ctt_storage_flush_invocation(NULL, deviceId);
    CHECK(g_flushAnswers == answers + 1);
    return g_flushResult;
}

static void
__TestFlushSent(void)
{
    int i;

    // An unknown disk.
    __SetupDevice(ProtocolBulk);
    CHECK(__Flush(TEST_DEVICE_ID + 1) == OS_ENOENT && g_commandCount == 0);

    // The disk takes SYNCHRONIZE CACHE (10) without a data phase, for the
    // whole medium and without IMMED.
    g_syncEnd = TestEndPassed;
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EOK);
    CHECK(g_commandCount == 1 && g_commands[0] == SCSI_SYNC_CACHE);
    CHECK(g_syncBlock.Length == 10 && g_syncBlock.Flags == MSD_CBW_OUT && g_syncBlock.DataLength == 0);
    for (i = 1; i < 10; i++) {
        CHECK(g_syncBlock.CommandBytes[i] == 0);
    }

    // The UFI transports have no SYNCHRONIZE CACHE. Nothing is sent.
    __SetupDevice(ProtocolCB);
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EOK && g_commandCount == 0);
    __SetupDevice(ProtocolCBI);
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EOK && g_commandCount == 0);
    puts("MSD flush: SYNCHRONIZE CACHE sent, unknown disk and UFI transports passed");
}

static void
__TestFlushRejected(void)
{
    ScsiSense_t* sense = (ScsiSense_t*)g_sense;
    int          warnings;

    // ILLEGAL REQUEST with invalid opcode: the flush succeeds, the reason is
    // logged once, and later flushes skip the command.
    __SetupDevice(ProtocolBulk);
    g_syncEnd = TestEndFailed;
    g_senseEnd = TestEndPassed;
    __SetFixedSense(__SENSE_KEY_ILLEGAL_REQUEST, 0x20);
    warnings = g_warnings;
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EOK);
    CHECK(g_commandCount == 2 && g_commands[0] == SCSI_SYNC_CACHE && g_commands[1] == SCSI_REQUEST_SENSE);
    CHECK(g_warnings == warnings + 1 && g_device.SyncCache == MsdSyncCacheRejected);
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EOK && g_commandCount == 0 && g_warnings == warnings + 1);

    // The same answer in descriptor format sense data.
    __SetupDevice(ProtocolBulk);
    memset(g_sense, 0, sizeof(g_sense));
    sense->ResponseStatus = 0x72;
    g_sense[1] = __SENSE_KEY_ILLEGAL_REQUEST;
    g_sense[2] = 0x20;
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EOK && g_device.SyncCache == MsdSyncCacheRejected);
    puts("MSD flush: ILLEGAL REQUEST answered as nothing to flush, logged once passed");
}

static void
__TestFlushErrors(void)
{
    // Another sense key fails the flush, and the next flush sends the
    // command again.
    __SetupDevice(ProtocolBulk);
    g_syncEnd = TestEndFailed;
    g_senseEnd = TestEndPassed;
    __SetFixedSense(0x3, 0x11);
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EDEVFAULT && g_commandCount == 2);
    CHECK(g_device.SyncCache == MsdSyncCacheSend);
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EDEVFAULT && g_commands[0] == SCSI_SYNC_CACHE);

    // Unknown sense data, or sense data that cannot be read.
    memset(g_sense, 0, sizeof(g_sense));
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EDEVFAULT && g_device.SyncCache == MsdSyncCacheSend);
    __SetFixedSense(__SENSE_KEY_ILLEGAL_REQUEST, 0x20);
    g_senseEnd = TestEndPhaseError;
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EDEVFAULT && g_device.SyncCache == MsdSyncCacheSend);

    // A phase error is not a rejected command, so no sense data is read.
    g_senseEnd = TestEndPassed;
    g_syncEnd = TestEndPhaseError;
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EDEVFAULT && g_commandCount == 1);

    // Neither is a CSW that says "failed" with a wrong signature or tag. The
    // sense data would call it ILLEGAL REQUEST, but it is never read.
    g_syncEnd = TestEndFailedBadSignature;
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EDEVFAULT && g_commandCount == 1);
    CHECK(g_device.SyncCache == MsdSyncCacheSend);
    g_syncEnd = TestEndFailedBadTag;
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EDEVFAULT && g_commandCount == 1);
    CHECK(g_device.SyncCache == MsdSyncCacheSend);

    // A stalled command block fails the flush. A failed status block left
    // from an earlier command must not be taken for this command's status.
    g_device.StatusBlock->Signature = MSD_CSW_OK_SIGNATURE;
    g_device.StatusBlock->Tag = MSD_TAG_SIGNATURE | SCSI_SYNC_CACHE;
    g_device.StatusBlock->Status = MSD_CSW_FAIL;
    g_syncEnd = TestEndCommandStall;
    __SetFixedSense(__SENSE_KEY_ILLEGAL_REQUEST, 0x20);
    CHECK(__Flush(TEST_DEVICE_ID) == OS_EDEVFAULT && g_commandCount == 1);
    CHECK(g_device.SyncCache == MsdSyncCacheSend);
    puts("MSD flush: other sense keys, unreadable sense, phase error, bad CSW signature or tag and stalled "
         "command passed");
}

int
main(void)
{
    __TestFlushSent();
    __TestFlushRejected();
    __TestFlushErrors();
    free(g_device.CommandBlock);
    free(g_device.StatusBlock);
    return 0;
}
