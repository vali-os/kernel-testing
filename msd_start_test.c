// Checks the start of the USB mass storage driver (MSDDeviceStart in
// modules/storage/msd/functions.c) against a bulk-only device modelled in the
// USB transfer doubles below.
//
// The model takes each command block (CBW), sends the data of INQUIRY, READ
// CAPACITY and REQUEST SENSE, and ends every command with a status block
// (CSW). A test gives each command a list of answers, one per time the
// command arrives, and the last answer repeats. A failed command leaves sense
// data, which the next REQUEST SENSE returns. The production sources of the
// command path and of the bulk-only transport are compiled into this file.
// The UFI transport is a double that records the commands it is given.
//
// Each case checks the commands in the order they arrive, the number of
// warning and error lines, the debug lines, the waits, and the result of the
// start. The transfers of the start must queue with the time limit
// MSD_START_TRANSFER_TIMEOUT_MS. A case can make one transfer get no answer
// from the controller, to check the one error line that names the step.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef MSD_FUNCTIONS_SOURCE
#define MSD_FUNCTIONS_SOURCE "../modules/storage/msd/functions.c"
#endif
#ifndef MSD_BULK_SOURCE
#define MSD_BULK_SOURCE "../modules/storage/msd/protocols/bulk.c"
#endif
#include MSD_FUNCTIONS_SOURCE
#include MSD_BULK_SOURCE

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define TEST_DEVICE_ID    7
#define TEST_POOL_HANDLE  33
#define TEST_SECTOR_COUNT 4096
#define TEST_SECTOR_SIZE  512
#define MAX_COMMANDS      128
#define MAX_ANSWERS       8
#define MAX_BUFFERS       16

// How the modelled device ends a command.
enum TestCommandEnd {
    // A valid CSW with status 0.
    TestEndPassed,
    // A valid CSW with status 1 (command failed). Sense data follows.
    TestEndFailed,
    // The data stage stalls, then a valid CSW with status 1.
    TestEndFailedDataStall,
    // The data stage stalls, then a valid CSW with status 0.
    TestEndPassedDataStall,
    // A valid CSW with status 2 (phase error).
    TestEndPhaseError,
    // A CSW with status 1 but a wrong signature.
    TestEndFailedBadSignature,
    // A CSW with status 0 that carries the tag of TEST UNIT READY, as an old
    // status block would.
    TestEndPassedOldTag,
    // The status transfer completes without data.
    TestEndEmptyStatus,
    // Every status transfer stalls.
    TestEndStatusStall,
    // A valid CSW with status 0 that reports g_residue bytes as not moved.
    TestEndPassedResidue
};

// One answer of the device to one command. Key, Code and Qualifier are the
// sense data that a failed command leaves.
struct TestAnswer {
    enum TestCommandEnd End;
    uint8_t             Key;
    uint8_t             Code;
    uint8_t             Qualifier;
};

// The answers to one command opcode. Answer i is used the i-th time the
// command arrives, and the last answer repeats. No answers means passed.
struct TestScript {
    struct TestAnswer Answers[MAX_ANSWERS];
    int               Count;
    int               Next;
};

static MSDDevice_t g_device;
static bool        g_commandLocked;
static int         g_giveUps;
static UsbDevice_t g_usbDevice;
static usb_endpoint_descriptor_t g_in;
static usb_endpoint_descriptor_t g_out;

static struct TestScript g_scripts[256];

// The commands the device received, in order.
static uint8_t g_commands[MAX_COMMANDS];
static int     g_commandCount;

// The answer to the last command block, and whether its data stage is still
// to come.
static struct TestAnswer g_current;
static bool              g_dataPending;

// Whether the device has a status block to send. A bulk-in read when it has
// neither data nor a status block would wait for ever on a real device.
static bool g_statusPending;

// The sense data that the next REQUEST SENSE returns.
static uint8_t g_senseKey;
static uint8_t g_senseCode;
static uint8_t g_senseQualifier;

// The last transfer prepared by UsbTransferInitialize.
static enum USBTransferDirection g_transferDirection;
static size_t                    g_transferOffset;
static size_t                    g_transferLength;

// The number of bytes of sense data the device sends. A real device may send
// less than the 18 bytes asked for.
static size_t g_senseLength;

// The number of bytes of INQUIRY data the device sends (36 asked for).
static size_t g_inquiryLength;

// Transfers queued with the time limit of the start and with another one. g_hangAt
// selects the transfer of the start (counted from 1) that gets no answer: the queue call then returns
// g_hangResult (OS_ETIMEOUT or OS_EINPROGRESS) with USBTRANSFERCODE_TIMEOUT.
// 0 means every transfer is answered.
static int     g_timedTransfers;
static int     g_laterTransfers;
static uint32_t g_laterLimit; // The time limit of the last transfer after the start.
static int     g_hangAt;
static oserr_t g_hangResult;

// The transfer (counted from 1, timed or not) that ends with g_failCode and
// g_failResult. The device sees nothing of it. 0 means that none does.
static int                  g_transfers;
static int                  g_failAt;
static enum USBTransferCode g_failCode;
static oserr_t              g_failResult;

// The control requests and endpoint resets of a recovery. g_controlCode is the result
// of each control request, and g_removeAt the request during which the disk starts to
// leave (0 for none).
static int                  g_controls;
static enum USBTransferCode g_controlCode = USBTRANSFERCODE_SUCCESS;
static oserr_t              g_resetResult;
static int                  g_removeAt;

// The data residue of a command that ends with TestEndPassedResidue.
static uint32_t g_residue;

// The number of status transfers the device was asked for.
static int g_statusTransfers;

// Pool buffers that are allocated and not yet freed.
static void* g_buffers[MAX_BUFFERS];
static int   g_bufferCount;

// The command and status blocks of the device. The driver drops its pointer
// to a block that the controller did not give back, so the test keeps its own.
static MsdCommandBlock_t*  g_commandBlock;
static MsdCommandStatus_t* g_statusBlock;

// Log lines and waits.
static int  g_problems;
static int  g_debugLines;
static char g_lastProblem[256];
static char g_lastDebug[256];
static int  g_sleeps;
static long long g_sleptNs;
static long long g_clockNs;

// UFI commands are recorded too, and UFI sense data says "no sense".
static bool g_ufiSensePending;

int*
__errno(void)
{
    static int error;
    return &error;
}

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
    if (level == OSSYSLOGLEVEL_WARNING || level == OSSYSLOGLEVEL_ERROR) {
        va_list copy;

        va_copy(copy, arguments);
        vsnprintf(g_lastProblem, sizeof(g_lastProblem), format, copy);
        va_end(copy);
        g_problems++;
    }
    if (level == OSSYSLOGLEVEL_DEBUG) {
        va_list copy;

        va_copy(copy, arguments);
        vsnprintf(g_lastDebug, sizeof(g_lastDebug), format, copy);
        va_end(copy);
        g_debugLines++;
    }
    vprintf(format, arguments);
    va_end(arguments);
    putchar('\n');
}

int
timespec_get(
    _Out_ struct timespec* ts,
    _In_  int              base)
{
    CHECK(base == TIME_MONOTONIC);
    ts->tv_sec = (time_t)(g_clockNs / NSEC_PER_SEC);
    ts->tv_nsec = (long)(g_clockNs % NSEC_PER_SEC);
    return base;
}

void
timespec_add(
    _In_  const struct timespec* a,
    _In_  const struct timespec* b,
    _Out_ struct timespec*       result)
{
    result->tv_sec = a->tv_sec + b->tv_sec;
    result->tv_nsec = a->tv_nsec + b->tv_nsec;
    if (result->tv_nsec >= NSEC_PER_SEC) {
        result->tv_sec++;
        result->tv_nsec -= NSEC_PER_SEC;
    }
}

// Moves the fake clock to the wake-up time.
int
usched_job_sleep(
    _In_ const struct timespec* until)
{
    long long untilNs = (long long)until->tv_sec * NSEC_PER_SEC + until->tv_nsec;

    CHECK(untilNs >= g_clockNs);
    g_sleptNs += untilNs - g_clockNs;
    g_clockNs = untilNs;
    g_sleeps++;
    return 0;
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
    CHECK(g_bufferCount < MAX_BUFFERS);
    // Pool memory is not cleared, so the driver must not rely on zeros.
    *addressOut = malloc(length);
    if (*addressOut == NULL) {
        return OS_EOOM;
    }
    memset(*addressOut, 0xA5, length);
    g_buffers[g_bufferCount++] = *addressOut;
    return OS_EOK;
}

oserr_t
BufferPoolFree(
    _In_ BufferPool_t* pool,
    _In_ void*         address)
{
    int i;

    CHECK(pool == (BufferPool_t*)1);
    for (i = 0; i < g_bufferCount; i++) {
        if (g_buffers[i] == address) {
            g_buffers[i] = g_buffers[--g_bufferCount];
            free(address);
            return OS_EOK;
        }
    }
    CHECK(!"freed a buffer that is not allocated");
    return OS_EINVALPARAMS;
}

// Frees the buffers the driver kept out of the pool, so the leak check of
// the sanitizer only sees real leaks.
static void
__FreeKeptBuffers(void)
{
    while (g_bufferCount > 0) {
        free(g_buffers[--g_bufferCount]);
    }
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
    (void)flags;
    CHECK(device == &g_usbDevice.DeviceContext && type == USBTRANSFER_TYPE_BULK);
    memset(transfer, 0, sizeof(*transfer));
    transfer->Length = (uint32_t)dataLength;
    CHECK(endpoint == (direction == USBTRANSFER_DIRECTION_IN ? &g_in : &g_out));
    CHECK(dataBufferHandle == TEST_POOL_HANDLE);
    g_transferDirection = direction;
    g_transferOffset = dataBufferOffset;
    g_transferLength = dataLength;
}

static struct TestAnswer
__NextAnswer(
    _In_ uint8_t command)
{
    struct TestScript* script = &g_scripts[command];
    struct TestAnswer  answer = { TestEndPassed, 0, 0, 0 };

    if (script->Count != 0) {
        answer = script->Answers[script->Next];
        if (script->Next + 1 < script->Count) {
            script->Next++;
        }
    }
    return answer;
}

static void
__WriteBigEndian32(
    _In_ uint8_t* bytes,
    _In_ uint32_t value)
{
    bytes[0] = (uint8_t)(value >> 24);
    bytes[1] = (uint8_t)(value >> 16);
    bytes[2] = (uint8_t)(value >> 8);
    bytes[3] = (uint8_t)value;
}

// Fills the data stage of the last command. Only the bytes the device sends
// are written.
static void
__FillData(
    _In_ uint8_t command,
    _In_ uint8_t* data,
    _In_ size_t   length)
{
    if (command == SCSI_REQUEST_SENSE) {
        ScsiSense_t sense = { 0 };

        CHECK(length == sizeof(ScsiSense_t));
        sense.ResponseStatus = 0x70;
        sense.Flags = g_senseKey;
        sense.AdditionalLength = 10;
        sense.AdditionalSenseCode = g_senseCode;
        sense.AdditionalSenseQualifier = g_senseQualifier;

        // Only the bytes the device sends reach the buffer. The rest keeps
        // what the driver put there.
        memcpy(data, &sense, g_senseLength);

        // REQUEST SENSE clears the sense data.
        g_senseKey = 0;
        g_senseCode = 0;
        g_senseQualifier = 0;
    } else if (command == SCSI_READ_CAPACITY) {
        CHECK(length == 8);
        __WriteBigEndian32(&data[0], TEST_SECTOR_COUNT - 1);
        __WriteBigEndian32(&data[4], TEST_SECTOR_SIZE);
    } else if (command == SCSI_INQUIRY) {
        ScsiInquiry_t* inquiry = (ScsiInquiry_t*)data;
        ScsiInquiry_t  answer = { 0 };

        CHECK(length == sizeof(ScsiInquiry_t));
        memcpy(answer.VendorIdentification, "SanDisk ", 8);
        memcpy(answer.ProductIdentification, "Cruzer Blade    ", 16);
        memcpy(inquiry, &answer, g_inquiryLength);
    }
}

// A command block goes out, then the data comes in when the command has
// any, and a status block ends each command.
static oserr_t
__ModelTransfer(
    _Out_ enum USBTransferCode* transferResultOut,
    _Out_ size_t*               bytesTransferredOut)
{
    MsdCommandBlock_t*  block;
    MsdCommandStatus_t* status;
    uint8_t             command;

    *transferResultOut = USBTRANSFERCODE_SUCCESS;
    *bytesTransferredOut = g_transferLength;

    if (g_transferDirection == USBTRANSFER_DIRECTION_OUT && !g_dataPending) {
        block = (MsdCommandBlock_t*)(uintptr_t)g_transferOffset;
        CHECK(g_transferLength == sizeof(MsdCommandBlock_t) && block->Signature == MSD_CBW_SIGNATURE);
        CHECK(g_commandCount < MAX_COMMANDS);
        CHECK(!g_dataPending && !g_statusPending);
        command = block->CommandBytes[0];
        g_commands[g_commandCount++] = command;
        g_current = __NextAnswer(command);
        g_dataPending = block->DataLength != 0;
        g_statusPending = true;
        CHECK(!g_dataPending || block->Flags == (command == SCSI_WRITE ? MSD_CBW_OUT : MSD_CBW_IN));
        if (g_current.End == TestEndFailed || g_current.End == TestEndFailedDataStall) {
            g_senseKey = g_current.Key;
            g_senseCode = g_current.Code;
            g_senseQualifier = g_current.Qualifier;
        }
        return OS_EOK;
    }

    command = g_commands[g_commandCount - 1];
    if (g_dataPending) {
        g_dataPending = false;
        if (g_current.End == TestEndFailedDataStall || g_current.End == TestEndPassedDataStall) {
            *transferResultOut = USBTRANSFERCODE_STALL;
            *bytesTransferredOut = 0;
            return OS_EOK;
        }
        __FillData(command, (uint8_t*)(uintptr_t)g_transferOffset, g_transferLength);
        if (command == SCSI_REQUEST_SENSE) {
            *bytesTransferredOut = g_senseLength;
        } else if (command == SCSI_INQUIRY) {
            *bytesTransferredOut = g_inquiryLength;
        }
        return OS_EOK;
    }

    // The status block of the last command. A read after the status block
    // has nothing to receive.
    CHECK(g_statusPending);
    CHECK(g_commandCount > 0 && g_transferLength == sizeof(MsdCommandStatus_t));
    g_statusTransfers++;
    if (g_current.End == TestEndStatusStall) {
        *transferResultOut = USBTRANSFERCODE_STALL;
        *bytesTransferredOut = 0;
        return OS_EOK;
    }
    g_statusPending = false;
    if (g_current.End == TestEndEmptyStatus) {
        *bytesTransferredOut = 0;
        return OS_EOK;
    }
    status = (MsdCommandStatus_t*)(uintptr_t)g_transferOffset;
    status->Signature = MSD_CSW_OK_SIGNATURE;
    status->Tag = MSD_TAG_SIGNATURE | command;
    status->DataResidue = 0;
    switch (g_current.End) {
        case TestEndFailed:
        case TestEndFailedDataStall:
            status->Status = MSD_CSW_FAIL;
            break;
        case TestEndPhaseError:
            status->Status = MSD_CSW_PHASE_ERROR;
            break;
        case TestEndFailedBadSignature:
            status->Signature = MSD_CBW_SIGNATURE;
            status->Status = MSD_CSW_FAIL;
            break;
        case TestEndPassedOldTag:
            status->Tag = MSD_TAG_SIGNATURE | SCSI_TEST_UNIT_READY;
            status->Status = MSD_CSW_OK;
            break;
        case TestEndPassedResidue:
            status->DataResidue = g_residue;
            status->Status = MSD_CSW_OK;
            break;
        default:
            status->Status = MSD_CSW_OK;
            break;
    }
    return OS_EOK;
}

// Every transfer of the start has the time limit of the start. Reads and
// writes after the start have a longer one. The transfer of the start selected by
// g_hangAt gets no answer and is cancelled.
oserr_t
UsbTransferQueue(
    _In_  usb_device_context_t* deviceContext,
    _In_  USBTransfer_t*        transfer,
    _In_  uint32_t              timeoutMs,
    _Out_ enum USBTransferCode* transferResultOut,
    _Out_ size_t*               bytesTransferredOut)
{
    (void)deviceContext;
    (void)transfer;
    if (++g_transfers == g_failAt) {
        g_laterLimit = timeoutMs;
        *transferResultOut = g_failCode;
        *bytesTransferredOut = 0;
        return g_failResult;
    }
    CHECK(timeoutMs != 0);
    if (timeoutMs != MSD_START_TRANSFER_TIMEOUT_MS) {
        g_laterTransfers++;
        g_laterLimit = timeoutMs;
        return __ModelTransfer(transferResultOut, bytesTransferredOut);
    }

    CHECK(timeoutMs == MSD_START_TRANSFER_TIMEOUT_MS);
    g_timedTransfers++;
    if (g_timedTransfers == g_hangAt) {
        *transferResultOut = USBTRANSFERCODE_TIMEOUT;
        *bytesTransferredOut = 0;
        return g_hangResult;
    }
    return __ModelTransfer(transferResultOut, bytesTransferredOut);
}

static enum USBTransferCode
__Control(void)
{
    if (++g_controls == g_removeAt) {
        g_device.State = MSD_DEVICE_LEAVING;
        g_device.RemoveReason = DeviceRemoveGone;
    }
    return g_controlCode;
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
    return __Control();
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
    return __Control();
}

oserr_t
UsbEndpointReset(
    _In_ usb_device_context_t* deviceContext,
    _In_ uint8_t               endpointAddress)
{
    (void)deviceContext;
    (void)endpointAddress;
    if (++g_controls == g_removeAt) {
        g_device.State = MSD_DEVICE_LEAVING;
        g_device.RemoveReason = DeviceRemoveGone;
    }
    return g_resetResult;
}

// The UFI transport. Every command it is given is recorded and succeeds.
// REQUEST SENSE answers fixed format sense data with "no sense".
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
    g_ufiSensePending = command == SCSI_REQUEST_SENSE;
    *transferCodeOut = USBTRANSFERCODE_SUCCESS;
    return OS_EOK;
}

static oserr_t
__UfiReadData(
    _In_  MSDDevice_t*          device,
    _In_  uuid_t                bufferHandle,
    _In_  size_t                bufferOffset,
    _In_  size_t                dataLength,
    _Out_ enum USBTransferCode* transferCodeOut,
    _Out_ size_t*               bytesReadOut)
{
    (void)device;
    CHECK(bufferHandle == TEST_POOL_HANDLE);
    if (g_ufiSensePending) {
        g_senseKey = 0;
        g_senseCode = 0;
        g_senseQualifier = 0;
    }
    __FillData(g_commands[g_commandCount - 1], (uint8_t*)(uintptr_t)bufferOffset, dataLength);
    *transferCodeOut = USBTRANSFERCODE_SUCCESS;
    *bytesReadOut = dataLength;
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
    __UfiReadData,
    NULL,
    __UfiGetStatus,
    NULL
};

// Only the request handlers call these, and msd_removal_test.c runs them.
oserr_t
MsdDeviceBeginUse(
    _In_  uuid_t        deviceId,
    _Out_ MSDDevice_t** msdDeviceOut)
{
    CHECK(deviceId == TEST_DEVICE_ID);
    *msdDeviceOut = &g_device;
    return OS_EOK;
}

void
MsdDeviceGiveUp(
    _In_ MSDDevice_t* msdDevice)
{
    CHECK(msdDevice == &g_device && g_commandLocked);
    g_giveUps++;
    g_device.State = MSD_DEVICE_FAILED;
}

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

void
MsdDeviceEndUse(
    _In_ MSDDevice_t* msdDevice)
{
    CHECK(msdDevice == &g_device);
}

static void
__SetupDevice(
    _In_ MsdProtocolType_t protocol)
{
    free(g_commandBlock);
    free(g_statusBlock);
    __FreeKeptBuffers();
    memset(&g_device, 0, sizeof(g_device));
    memset(g_scripts, 0, sizeof(g_scripts));
    g_device.Device = &g_usbDevice;
    g_device.Protocol = protocol;
    g_device.Operations = protocol == ProtocolBulk ? &BulkOperations : &UfiOperations;
    g_device.Descriptor.DeviceID = TEST_DEVICE_ID;
    g_device.Descriptor.SectorSize = 512;
    g_commandBlock = calloc(1, sizeof(MsdCommandBlock_t));
    g_statusBlock = calloc(1, sizeof(MsdCommandStatus_t));
    g_device.CommandBlock = g_commandBlock;
    g_device.StatusBlock = g_statusBlock;
    g_device.In = &g_in;
    g_device.Out = &g_out;
    CHECK(g_device.CommandBlock != NULL && g_device.StatusBlock != NULL);
    g_senseLength = sizeof(ScsiSense_t);
    g_inquiryLength = sizeof(ScsiInquiry_t);
    g_statusPending = false;
    g_timedTransfers = 0;
    g_laterTransfers = 0;
    g_giveUps = 0;
    g_hangAt = 0;
    g_hangResult = OS_ETIMEOUT;
    g_transfers = 0;
    g_failAt = 0;
    g_failResult = OS_EOK;
    g_controls = 0;
    g_controlCode = USBTRANSFERCODE_SUCCESS;
    g_resetResult = OS_EOK;
    g_removeAt = 0;
    g_statusTransfers = 0;
    g_lastDebug[0] = '\0';

    g_commandCount = 0;
    g_dataPending = false;
    g_senseKey = 0;
    g_senseCode = 0;
    g_senseQualifier = 0;
    g_problems = 0;
    g_debugLines = 0;
    g_lastProblem[0] = '\0';
    g_sleeps = 0;
    g_sleptNs = 0;
}

static void
__AddAnswer(
    _In_ uint8_t             command,
    _In_ enum TestCommandEnd end,
    _In_ uint8_t             key,
    _In_ uint8_t             code,
    _In_ uint8_t             qualifier)
{
    struct TestScript* script = &g_scripts[command];

    CHECK(script->Count < MAX_ANSWERS);
    script->Answers[script->Count].End = end;
    script->Answers[script->Count].Key = key;
    script->Answers[script->Count].Code = code;
    script->Answers[script->Count].Qualifier = qualifier;
    script->Count++;
}

// Checks that the device received exactly these commands, in this order.
static void
__CheckCommands(
    _In_ const uint8_t* expected,
    _In_ int            count)
{
    int i;

    if (g_commandCount != count) {
        printf("expected %i commands, got %i:", count, g_commandCount);
        for (i = 0; i < g_commandCount; i++) {
            printf(" 0x%x", g_commands[i]);
        }
        putchar('\n');
    }
    CHECK(g_commandCount == count);
    for (i = 0; i < count; i++) {
        CHECK(g_commands[i] == expected[i]);
    }
}

// The device has its capacity and was marked ready.
static void
__CheckStarted(void)
{
    CHECK(g_device.IsReady == 1);
    CHECK(g_device.Descriptor.SectorCount == TEST_SECTOR_COUNT);
    CHECK(g_device.Descriptor.SectorSize == TEST_SECTOR_SIZE);
}

// Case 1: the unit is ready at once. Nothing but INQUIRY, TEST UNIT READY
// and READ CAPACITY is sent, and nothing is logged.
static void
__TestReadyAtOnce(void)
{
    const uint8_t expected[] = { SCSI_INQUIRY, SCSI_TEST_UNIT_READY, SCSI_READ_CAPACITY };

    __SetupDevice(ProtocolBulk);
    CHECK(MSDDeviceStart(&g_device) == OS_EOK);
    __CheckCommands(expected, sizeof(expected));
    __CheckStarted();
    CHECK(g_problems == 0 && g_debugLines == 1 && g_sleeps == 0);
    puts("MSD start: ready at once passed");
}

// Case 2: a unit attention after the reset (QEMU's usb-storage does this).
// REQUEST SENSE follows the failed TEST UNIT READY, which is sent again at
// once. Nothing is logged.
static void
__TestUnitAttention(void)
{
    const uint8_t expected[] = {
        SCSI_INQUIRY, SCSI_TEST_UNIT_READY, SCSI_REQUEST_SENSE, SCSI_TEST_UNIT_READY, SCSI_READ_CAPACITY
    };

    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_UNIT_ATTENTION, 0x29, 0x00);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndPassed, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EOK);
    __CheckCommands(expected, sizeof(expected));
    __CheckStarted();
    CHECK(g_problems == 0 && g_debugLines == 1 && g_sleeps == 0);

    // A unit attention that never ends uses up the tries, without waits,
    // and is logged once.
    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_UNIT_ATTENTION, 0x28, 0x00);
    CHECK(MSDDeviceStart(&g_device) == OS_ETIMEOUT);
    CHECK(g_commandCount == 1 + 2 * __START_TRIES && g_sleeps == 0);
    CHECK(g_problems == 1 && g_debugLines == 0 && g_device.IsReady == 0);

    // A unit attention on READ CAPACITY is tried again too.
    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_READ_CAPACITY, TestEndFailedDataStall, __SENSE_KEY_UNIT_ATTENTION, 0x29, 0x00);
    __AddAnswer(SCSI_READ_CAPACITY, TestEndPassed, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EOK);
    CHECK(g_commandCount == 5 && g_commands[2] == SCSI_READ_CAPACITY);
    CHECK(g_commands[3] == SCSI_REQUEST_SENSE && g_commands[4] == SCSI_READ_CAPACITY);
    __CheckStarted();
    CHECK(g_problems == 0);
    puts("MSD start: unit attention tried again at once passed");
}

// Case 3: the unit is becoming ready for three tries. Each failed TEST UNIT
// READY is followed by REQUEST SENSE and a wait of 100 ms, and nothing is
// logged. A unit that never becomes ready is given 30 tries and is logged
// once.
static void
__TestBecomingReady(void)
{
    const uint8_t expected[] = {
        SCSI_INQUIRY,
        SCSI_TEST_UNIT_READY, SCSI_REQUEST_SENSE,
        SCSI_TEST_UNIT_READY, SCSI_REQUEST_SENSE,
        SCSI_TEST_UNIT_READY, SCSI_REQUEST_SENSE,
        SCSI_TEST_UNIT_READY,
        SCSI_READ_CAPACITY
    };
    int i;

    __SetupDevice(ProtocolBulk);
    for (i = 0; i < 3; i++) {
        __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_NOT_READY, 0x04, 0x01);
    }
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndPassed, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EOK);
    __CheckCommands(expected, sizeof(expected));
    __CheckStarted();
    CHECK(g_sleeps == 3 && g_sleptNs == 3LL * 100 * NSEC_PER_MSEC);
    CHECK(g_problems == 0 && g_debugLines == 1);

    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_NOT_READY, 0x04, 0x01);
    CHECK(MSDDeviceStart(&g_device) == OS_ETIMEOUT);
    CHECK(g_commandCount == 1 + 2 * __START_TRIES);
    for (i = 0; i < __START_TRIES; i++) {
        CHECK(g_commands[1 + 2 * i] == SCSI_TEST_UNIT_READY);
        CHECK(g_commands[2 + 2 * i] == SCSI_REQUEST_SENSE);
    }
    CHECK(g_sleeps == __START_TRIES && g_sleptNs == (long long)__START_TRIES * 100 * NSEC_PER_MSEC);
    CHECK(g_problems == 1 && g_device.IsReady == 0);
    CHECK(strstr(g_lastProblem, "sense key 0x2, code 0x4/0x1") != NULL);
    puts("MSD start: unit becoming ready waited for quietly, 30 tries logged once passed");
}

// Case 4: medium not present. The start ends after the first REQUEST SENSE
// with OS_ENOENT and one debug line, and no warning or error. A medium that
// is found missing on READ CAPACITY (after a stalled data stage) ends the
// same way.
static void
__TestNoMedium(void)
{
    const uint8_t expected[] = { SCSI_INQUIRY, SCSI_TEST_UNIT_READY, SCSI_REQUEST_SENSE };
    const uint8_t capacity[] = {
        SCSI_INQUIRY, SCSI_TEST_UNIT_READY, SCSI_READ_CAPACITY, SCSI_REQUEST_SENSE
    };

    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_NOT_READY, 0x3A, 0x00);
    CHECK(MSDDeviceStart(&g_device) == OS_ENOENT);
    __CheckCommands(expected, sizeof(expected));
    CHECK(g_problems == 0 && g_debugLines == 1 && g_sleeps == 0 && g_device.IsReady == 0);

    // Any qualifier of 0x3A means no medium (0x02: tray open).
    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_NOT_READY, 0x3A, 0x02);
    CHECK(MSDDeviceStart(&g_device) == OS_ENOENT);
    CHECK(g_problems == 0 && g_debugLines == 1);

    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_READ_CAPACITY, TestEndFailedDataStall, __SENSE_KEY_NOT_READY, 0x3A, 0x00);
    CHECK(MSDDeviceStart(&g_device) == OS_ENOENT);
    __CheckCommands(capacity, sizeof(capacity));
    CHECK(g_problems == 0 && g_debugLines == 1);
    puts("MSD start: no medium found quietly with one debug line passed");
}

// Cases 5 and 6: a phase error and a CSW with a bad signature are faults.
// No sense data is read, the start stops at once, and exactly one error line
// is printed.
static void
__TestBrokenStatus(void)
{
    const uint8_t expected[] = { SCSI_INQUIRY, SCSI_TEST_UNIT_READY };

    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndPhaseError, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    __CheckCommands(expected, sizeof(expected));
    CHECK(g_problems == 1 && g_debugLines == 0 && g_sleeps == 0 && g_device.IsReady == 0);

    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailedBadSignature, __SENSE_KEY_NOT_READY, 0x3A, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    __CheckCommands(expected, sizeof(expected));
    CHECK(g_problems == 1 && g_debugLines == 0 && g_sleeps == 0);
    puts("MSD start: phase error and bad CSW signature logged once, no sense read passed");
}

// Any other sense data is a real failure, logged once with the key, the
// code and the qualifier. A stalled data stage whose CSW says passed is a
// failure too, logged once.
static void
__TestOtherFailures(void)
{
    const uint8_t expected[] = { SCSI_INQUIRY, SCSI_TEST_UNIT_READY, SCSI_REQUEST_SENSE };

    // NOT READY with another reason (0x04/0x02: initializing command
    // required) is not waited for.
    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_NOT_READY, 0x04, 0x02);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    __CheckCommands(expected, sizeof(expected));
    CHECK(g_problems == 1 && g_sleeps == 0);
    CHECK(strstr(g_lastProblem, "sense key 0x2, code 0x4/0x2") != NULL);

    // Qualifier 0x01 means "becoming ready" only with code 0x04. Here code
    // 0x3E/0x01 means the logical unit failed.
    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_NOT_READY, 0x3E, 0x01);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    __CheckCommands(expected, sizeof(expected));
    CHECK(g_problems == 1 && g_sleeps == 0);

    // A hardware error on INQUIRY.
    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_INQUIRY, TestEndFailedDataStall, 0x4, 0x44, 0x00);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    CHECK(g_commandCount == 2 && g_commands[1] == SCSI_REQUEST_SENSE);
    CHECK(g_problems == 1 && strstr(g_lastProblem, "sense key 0x4, code 0x44/0x0") != NULL);

    // The data of READ CAPACITY stalls, but its CSW says passed.
    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_READ_CAPACITY, TestEndPassedDataStall, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    CHECK(g_commandCount == 3 && g_commands[2] == SCSI_READ_CAPACITY);
    CHECK(g_problems == 1 && g_device.Descriptor.SectorCount == 0);
    puts("MSD start: other sense data and a stalled data stage logged once passed");
}

// The CB and CBI transports have no status stage. The drive is asked for
// sense data instead of TEST UNIT READY.
static void
__TestUfi(void)
{
    const uint8_t expected[] = { SCSI_INQUIRY, SCSI_REQUEST_SENSE, SCSI_READ_CAPACITY };

    __SetupDevice(ProtocolCB);
    CHECK(MSDDeviceStart(&g_device) == OS_EOK);
    __CheckCommands(expected, sizeof(expected));
    __CheckStarted();
    CHECK(g_problems == 0 && g_sleeps == 0);
    puts("MSD start: UFI drive asked for sense data passed");
}

// A read that the device fails in its status block is logged once, with the
// sense data that REQUEST SENSE returns.
static void
__TestFailedRead(void)
{
    const uint8_t expected[] = { SCSI_READ, SCSI_REQUEST_SENSE };
    size_t        sectors = 1;
    void*         buffer = calloc(1, TEST_SECTOR_SIZE);

    // The data stage stalls, so the model writes nothing to the buffer.
    CHECK(buffer != NULL);
    __SetupDevice(ProtocolBulk);
    g_device.TransferTimeoutMs = MSD_TRANSFER_TIMEOUT_MS;
    g_device.Descriptor.SectorCount = TEST_SECTOR_COUNT;
    __AddAnswer(SCSI_READ, TestEndFailedDataStall, 0x3, 0x11, 0x00);
    CHECK(__TransferSectors(
        &g_device, STORAGE_OPERATION_READ, 0, TEST_POOL_HANDLE, (uintptr_t)buffer, 1, &sectors) == OS_EDEVFAULT);
    __CheckCommands(expected, sizeof(expected));
    CHECK(sectors == 0 && g_problems == 1);
    CHECK(strstr(g_lastProblem, "sense key 0x3, code 0x11/0x0") != NULL);
    free(buffer);
    puts("MSD start: failed read logged once with its sense data passed");
}

// Reads or writes 4 sectors of a ready disk. Sets up nothing else, so that a test can
// choose how the transfers end first.
static oserr_t
__Move(
    _In_  int     operation,
    _Out_ size_t* sectors)
{
    static uint8_t buffer[4 * TEST_SECTOR_SIZE];

    *sectors = 99;
    return __TransferSectors(&g_device, operation, 0, TEST_POOL_HANDLE, (uintptr_t)&buffer[0], 4, sectors);
}

static void
__SetupReady(void)
{
    __SetupDevice(ProtocolBulk);
    g_device.State = MSD_DEVICE_READY;
    g_device.TransferTimeoutMs = MSD_TRANSFER_TIMEOUT_MS;
    g_device.Descriptor.SectorCount = TEST_SECTOR_COUNT;
}

// A read or a write that fails is an error with 0 sectors, whatever the way it fails. The
// caller may only look at the status.
static void
__TestFailureIsError(void)
{
    static const enum TestCommandEnd ends[] = {
        TestEndFailed, TestEndFailedDataStall, TestEndPassedDataStall, TestEndPhaseError,
        TestEndFailedBadSignature, TestEndPassedOldTag, TestEndEmptyStatus, TestEndStatusStall
    };
    static const enum USBTransferCode codes[] = {
        USBTRANSFERCODE_STALL, USBTRANSFERCODE_NORESPONSE, USBTRANSFERCODE_BABBLE, USBTRANSFERCODE_BUFFERERROR
    };
    static const int     operations[] = { STORAGE_OPERATION_READ, STORAGE_OPERATION_WRITE };
    static const uint8_t commands[] = { SCSI_READ, SCSI_WRITE };
    size_t               sectors;

    for (int o = 0; o < 2; o++) {
        __SetupReady();
        CHECK(__Move(operations[o], &sectors) == OS_EOK && sectors == 4 && g_problems == 0);

        for (size_t i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
            __SetupReady();
            __AddAnswer(commands[o], ends[i], 0x3, 0x11, 0x00);
            CHECK(__Move(operations[o], &sectors) == OS_EDEVFAULT && sectors == 0 && g_problems == 1);
        }

        // A transfer error in each of the three stages.
        for (int stage = 1; stage <= 3; stage++) {
            for (size_t i = stage == 1 ? 0 : 1; i < sizeof(codes) / sizeof(codes[0]); i++) {
                __SetupReady();
                g_failAt = stage;
                g_failCode = codes[i];
                CHECK(__Move(operations[o], &sectors) == OS_EDEVFAULT && sectors == 0 && g_problems == 1);
            }
        }
    }
    puts("MSD start: every read and write that fails is an error with 0 sectors passed");
}

// The status block of a command that passed tells how many bytes were not moved. A
// command that moved nothing, or less than a sector, is an error, and so is a residue
// larger than the data. The number of sectors never wraps around.
static void
__TestResidue(void)
{
    static const struct { uint32_t Residue; size_t Sectors; } cases[] = {
        { 0, 4 }, { 1, 3 }, { TEST_SECTOR_SIZE, 3 }, { 3 * TEST_SECTOR_SIZE, 1 }, { 3 * TEST_SECTOR_SIZE + 1, 0 },
        { 4 * TEST_SECTOR_SIZE, 0 }, { 4 * TEST_SECTOR_SIZE + 1, 0 }, { 0xFFFFFFFF, 0 }
    };
    size_t sectors;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __SetupReady();
        g_residue = cases[i].Residue;
        __AddAnswer(SCSI_READ, TestEndPassedResidue, 0, 0, 0);
        CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == (cases[i].Sectors != 0 ? OS_EOK : OS_EDEVFAULT));
        CHECK(sectors == cases[i].Sectors && g_problems == (cases[i].Sectors != 0 ? 0 : 1));
    }

    // The UFI transports have no status block. What is in its buffer means nothing.
    __SetupReady();
    g_device.Protocol = ProtocolCB;
    g_device.Operations = &UfiOperations;
    g_device.StatusBlock->DataResidue = 0xA5A5A5A5;
    CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == OS_EOK && sectors == 4);
    puts("MSD start: data residue of a passed command checked passed");
}

// The device is gone when the controller has cancelled a transfer for a detach, or does
// not know the device any more. No recovery is sent and nothing is logged, in any stage
// of a read, a write and a flush.
static void
__TestGoneTransfer(void)
{
    static const struct { oserr_t Result; enum USBTransferCode Code; } ways[] = {
        { OS_EOK, USBTRANSFERCODE_CANCELLED }, { OS_ENOENT, USBTRANSFERCODE_NAK }
    };
    size_t sectors;

    for (int way = 0; way < 2; way++) {
        for (int stage = 1; stage <= 3; stage++) {
            for (int operation = 0; operation < 3; operation++) {
                if (operation == 2 && stage == 3) {
                    continue; // A flush has two stages.
                }
                __SetupReady();
                g_failAt = stage;
                g_failResult = ways[way].Result;
                g_failCode = ways[way].Code;
                if (operation == 2) {
                    CHECK(__SynchronizeCache(&g_device) == OS_ENOENT);
                } else {
                    CHECK(__Move(operation == 0 ? STORAGE_OPERATION_READ : STORAGE_OPERATION_WRITE, &sectors)
                        == OS_ENOENT && sectors == 0);
                }
                CHECK(g_problems == 0 && g_controls == 0 && g_transfers == stage);
            }
        }

        // During the start, and while the sense data of a failed command is read.
        for (int i = 1; i <= 13; i++) {
            __SetupDevice(ProtocolBulk);
            __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_UNIT_ATTENTION, 0x29, 0x00);
            __AddAnswer(SCSI_TEST_UNIT_READY, TestEndPassed, 0, 0, 0);
            g_failAt = i;
            g_failResult = ways[way].Result;
            g_failCode = ways[way].Code;
            CHECK(MSDDeviceStart(&g_device) == OS_ECANCELLED);
            CHECK(g_problems == 0 && g_debugLines == 0 && g_controls == 0 && g_transfers == i && g_bufferCount == 0);
        }
        for (int i = 4; i <= 6; i++) {
            __SetupReady();
            __AddAnswer(SCSI_READ, TestEndFailed, 0x3, 0x11, 0x00);
            g_failAt = i;
            g_failResult = ways[way].Result;
            g_failCode = ways[way].Code;
            CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == OS_ENOENT && sectors == 0);
            CHECK(g_problems == 0 && g_controls == 0 && g_bufferCount == 0);
        }
    }
    puts("MSD start: a cancelled transfer or an unknown device ends every command quietly passed");
}

// The device goes during a recovery: the disk starts to leave in one of its requests, a
// control request is cancelled, or the controller does not know the device.
static void
__TestGoneRecovery(void)
{
    static const enum TestCommandEnd ends[] = { TestEndFailedDataStall, TestEndStatusStall };
    size_t sectors;

    for (int e = 0; e < 2; e++) {
        for (int i = 1; i <= 2; i++) {
            __SetupReady();
            __AddAnswer(SCSI_READ, ends[e], 0x3, 0x11, 0x00);
            g_removeAt = i;
            CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == OS_ENOENT && sectors == 0);
            CHECK(g_problems == 0 && g_controls == i);
        }
        __SetupReady();
        __AddAnswer(SCSI_READ, ends[e], 0x3, 0x11, 0x00);
        g_controlCode = USBTRANSFERCODE_CANCELLED;
        CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == OS_ENOENT && g_problems == 0 && g_controls == 1);

        __SetupReady();
        __AddAnswer(SCSI_READ, ends[e], 0x3, 0x11, 0x00);
        g_resetResult = OS_ENOENT;
        CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == OS_ENOENT && g_problems == 0 && g_controls == 2);
    }

    // The full recovery after a stalled command block and after a transfer error.
    for (int stage = 1; stage <= 2; stage++) {
        for (int i = 1; i <= 5; i++) {
            __SetupReady();
            g_failAt = stage;
            g_failCode = stage == 1 ? USBTRANSFERCODE_STALL : USBTRANSFERCODE_NORESPONSE;
            g_removeAt = i;
            CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == OS_ENOENT && sectors == 0);
            CHECK(g_problems == 0 && g_controls == i);
        }
        __SetupReady();
        g_failAt = stage;
        g_failCode = stage == 1 ? USBTRANSFERCODE_STALL : USBTRANSFERCODE_NORESPONSE;
        g_controlCode = USBTRANSFERCODE_CANCELLED;
        CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == OS_ENOENT && g_problems == 0 && g_controls == 1);
    }

    // A recovery that fails for another reason is logged with the stage, once.
    __SetupReady();
    g_failAt = 2;
    g_failCode = USBTRANSFERCODE_NORESPONSE;
    g_controlCode = USBTRANSFERCODE_NORESPONSE;
    CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == OS_EDEVFAULT && g_problems == 1);
    CHECK(strstr(g_lastProblem, "then the bulk-only reset request failed") != NULL);
    puts("MSD start: a device that goes during a recovery gets no further request passed");
}

// A disk that is gone gets no transfer at all. When only the driver stops, a command that
// runs is finished, and only a new command of the start is not sent.
static void
__TestLeaving(void)
{
    size_t sectors;

    __SetupReady();
    g_device.State = MSD_DEVICE_LEAVING;
    g_device.RemoveReason = DeviceRemoveGone;
    CHECK(__Move(STORAGE_OPERATION_READ, &sectors) == OS_ENOENT && g_transfers == 0);
    g_device.RemoveReason = DeviceRemoveGoneBusNotStopped;
    CHECK(__Move(STORAGE_OPERATION_WRITE, &sectors) == OS_ENOENT && g_transfers == 0);
    g_device.RemoveReason = DeviceRemoveLeaving;
    CHECK(__Move(STORAGE_OPERATION_WRITE, &sectors) == OS_EOK && sectors == 4 && g_transfers == 3);
    CHECK(MSDDeviceStart(&g_device) == OS_ECANCELLED && g_transfers == 3);
    CHECK(g_problems == 0 && g_debugLines == 0);
    puts("MSD start: no transfer for a disk that is gone passed");
}

// Runs one read, write or flush (operation 2) as the request handlers do.
static oserr_t
__Command(
    _In_ int operation)
{
    size_t  sectors;
    oserr_t oserr;

    oserr = __BeginCommand(&g_device);
    if (oserr != OS_EOK) {
        CHECK(!g_commandLocked);
        return oserr;
    }
    oserr = operation == 2 ? __SynchronizeCache(&g_device) :
        __Move(operation == 0 ? STORAGE_OPERATION_READ : STORAGE_OPERATION_WRITE, &sectors);
    oserr = __EndCommand(&g_device, oserr);
    CHECK(!g_commandLocked && g_device.Transport == MSD_TRANSPORT_WORKS);
    return oserr;
}

// The time limit of a transfer after the start: 30 seconds, and one more for each 512 KiB of
// its data.
static void
__TestLimits(void)
{
    static const struct { size_t Length; uint32_t Limit; } cases[] = {
        { 31, 30000 }, { 512 * 1024 - 1, 30000 }, { 512 * 1024, 31000 }, { 1024 * 1024 + 1, 32000 },
        { 65535 * 512, 93000 }, { 0xFFFFFFFF, 30000 + 8191 * 1000 }
    };
    enum USBTransferCode transferCode;
    USBTransfer_t        transfer = { 0 };
    size_t               transferred;

    CHECK(MSD_TRANSFER_TIMEOUT_MS == 30000 && MSD_FLUSH_TRANSFER_TIMEOUT_MS == 60000);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __SetupReady();
        transfer.Length = cases[i].Length;
        g_failAt = 1;
        g_failResult = OS_ETIMEOUT;
        CHECK(MSDTransferQueue(&g_device, &transfer, &transferCode, &transferred) == OS_ETIMEOUT);
        CHECK(g_laterLimit == cases[i].Limit && g_device.Transport == MSD_TRANSPORT_TIMED_OUT);
    }
    puts("MSD start: time limit of a transfer by its length passed");
}

// A transfer after the start runs into its limit, in each stage of a read, a write, a flush
// and of the REQUEST SENSE after a failed read. The bulk-only reset recovery follows: the
// reset and both endpoints, five requests. Then the disk takes commands again. The request
// fails, with one error line that names the stage.
static void
__TestTimeoutRecovered(void)
{
    char expected[128];

    for (int operation = 0; operation < 3; operation++) {
        for (int stage = 1; stage <= (operation == 2 ? 2 : 3); stage++) {
            __SetupReady();
            g_failAt = stage;
            g_failResult = OS_ETIMEOUT;
            g_failCode = USBTRANSFERCODE_TIMEOUT;
            CHECK(__Command(operation) == OS_EDEVFAULT);
            CHECK(g_controls == 5 && g_giveUps == 0 && g_device.State == MSD_DEVICE_READY);
            CHECK(g_transfers == stage);
            if (operation != 2) {
                snprintf(expected, sizeof(expected), "%s stage: no answer from the controller within 30 seconds",
                         stage == 1 ? "command" : stage == 2 ? "data" : "status");
                CHECK(g_problems == 1 && strstr(g_lastProblem, expected) != NULL);
            }

            // The recovery ended the command on the disk. The model does the same.
            g_dataPending = false;
            g_statusPending = false;
            CHECK(__Command(operation) == OS_EOK && g_controls == 5);
        }
    }

    for (int stage = 4; stage <= 6; stage++) {
        __SetupReady();
        __AddAnswer(SCSI_READ, TestEndFailed, 0x3, 0x11, 0x00);
        g_failAt = stage;
        g_failResult = OS_ETIMEOUT;
        g_failCode = USBTRANSFERCODE_TIMEOUT;
        CHECK(__Command(0) == OS_EDEVFAULT && g_controls == 5 && g_giveUps == 0 && g_problems == 1);
    }
    puts("MSD start: a transfer that ran into its limit is followed by the reset recovery passed");
}

// The disk is given up when the recovery fails, when the controller did not confirm the
// cancel, and when the transport has no recovery. One more error line says so. The next
// command is refused without a transfer.
static void
__TestGivenUp(void)
{
    static const struct { oserr_t Result; bool Ufi; int Controls; const char* Reason; } cases[] = {
        { OS_ETIMEOUT, false, 1, "given up (the bulk-only reset request)" },
        { OS_EINPROGRESS, false, 0, "given up (the controller did not confirm the cancel)" },
        { OS_ETIMEOUT, true, 0, "given up (its transport has no recovery)" }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (int stage = 1; stage <= 3; stage++) {
            __SetupReady();
            g_controlCode = USBTRANSFERCODE_TIMEOUT;
            if (cases[i].Ufi) {
                g_device.Operations = &UfiOperations;
            }
            g_failAt = stage;
            g_failResult = cases[i].Result;
            g_failCode = USBTRANSFERCODE_TIMEOUT;
            if (cases[i].Ufi) {
                // The double of the transport queues nothing itself.
                CHECK(__BeginCommand(&g_device) == OS_EOK);
                g_device.Transport = MSD_TRANSPORT_TIMED_OUT;
                CHECK(__EndCommand(&g_device, OS_ETIMEOUT) == OS_EDEVFAULT);
            } else {
                CHECK(__Command(0) == OS_EDEVFAULT && g_transfers == stage && g_problems == 2);
            }
            CHECK(g_giveUps == 1 && g_controls == cases[i].Controls);
            CHECK(strstr(g_lastProblem, cases[i].Reason) != NULL);

            g_transfers = 0;
            CHECK(__Command(1) == OS_EDEVFAULT && g_transfers == 0 && g_giveUps == 1);
        }
    }

    // The device goes during the recovery, or is gone when the limit is over. That is a pull.
    for (int i = 0; i <= 5; i++) {
        __SetupReady();
        g_failAt = 2;
        g_failResult = OS_ETIMEOUT;
        g_failCode = USBTRANSFERCODE_TIMEOUT;
        g_removeAt = i;
        if (i == 0) {
            g_controlCode = USBTRANSFERCODE_CANCELLED;
        }
        CHECK(__Command(0) == OS_ENOENT && g_giveUps == 0 && g_problems == 1);
        // The mark of a removal stays, and a new command is refused.
        CHECK(i == 0 || __Command(0) == OS_ENOENT);
    }
    puts("MSD start: a disk that cannot be recovered is given up passed");
}

// A started device prints one debug line with its vendor, product, sector
// count and sector size. Every transfer of the start has the time limit of
// the start, and a read after the start has 30 seconds.
static void
__TestStartedLine(void)
{
    enum USBTransferCode transferCode;

    __SetupDevice(ProtocolBulk);
    CHECK(MSDDeviceStart(&g_device) == OS_EOK);
    CHECK(g_debugLines == 1 && g_problems == 0);
    CHECK(strcmp(g_lastDebug, "MSD device 7: SanDisk Cruzer Blade, 4096 sectors of 512 bytes") == 0);
    CHECK(g_timedTransfers == 8 && g_laterTransfers == 0);
    CHECK(g_device.TransferTimeoutMs == MSD_TRANSFER_TIMEOUT_MS && g_bufferCount == 0);

    // A command after the start, as filed's reads and flushes send them.
    CHECK(__ExecuteCommand(&g_device, STORAGE_OPERATION_READ, SCSI_TEST_UNIT_READY, 0, 0, 0, 0, &transferCode)
        == OS_EOK);
    CHECK(transferCode == USBTRANSFERCODE_SUCCESS && g_timedTransfers == 8 && g_laterTransfers == 2);
    CHECK(g_laterLimit == MSD_TRANSFER_TIMEOUT_MS);
    puts("MSD start: one debug line for a started device, start transfers with their own limit passed");
}

// One transfer of the start gets no answer from the controller. The start
// ends at once with one error line that names the device, the command, the
// stage and the time limit, and every buffer goes back to the pool. The
// device answers the first TEST UNIT READY with a unit attention, so the
// start has 13 transfers.
static void
__TestNoAnswer(void)
{
    static const char* steps[] = {
        "INQUIRY command stage", "INQUIRY data stage", "INQUIRY status stage",
        "TEST UNIT READY command stage", "TEST UNIT READY status stage",
        "REQUEST SENSE command stage", "REQUEST SENSE data stage", "REQUEST SENSE status stage",
        "TEST UNIT READY command stage", "TEST UNIT READY status stage",
        "READ CAPACITY (10) command stage", "READ CAPACITY (10) data stage", "READ CAPACITY (10) status stage"
    };
    char expected[256];
    int  i;

    for (i = 0; i < (int)(sizeof(steps) / sizeof(steps[0])); i++) {
        __SetupDevice(ProtocolBulk);
        __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_UNIT_ATTENTION, 0x29, 0x00);
        __AddAnswer(SCSI_TEST_UNIT_READY, TestEndPassed, 0, 0, 0);
        g_hangAt = i + 1;
        CHECK(MSDDeviceStart(&g_device) == OS_ETIMEOUT);
        snprintf(expected, sizeof(expected),
                 "MSD device 7: %s: no answer from the controller within 5 seconds, the transfer was cancelled",
                 steps[i]);
        if (strcmp(g_lastProblem, expected) != 0) {
            printf("transfer %i: expected \"%s\", got \"%s\"\n", i + 1, expected, g_lastProblem);
        }
        CHECK(strcmp(g_lastProblem, expected) == 0);
        CHECK(g_problems == 1 && g_debugLines == 0 && g_timedTransfers == i + 1);
        CHECK(g_bufferCount == 0);
        CHECK(g_device.CommandBlock == g_commandBlock && g_device.StatusBlock == g_statusBlock);
    }

    // The controller does not confirm the cancel either. The buffer of that
    // transfer may still be written, so it never goes back to the pool.
    __SetupDevice(ProtocolBulk);
    g_hangAt = 1;
    g_hangResult = OS_EINPROGRESS;
    CHECK(MSDDeviceStart(&g_device) == OS_ETIMEOUT);
    CHECK(g_problems == 1 && strstr(g_lastProblem, "INQUIRY command stage: no answer") != NULL);
    CHECK(g_device.CommandBlock == NULL && g_device.StatusBlock == g_statusBlock && g_bufferCount == 0);

    __SetupDevice(ProtocolBulk);
    g_hangAt = 2;
    g_hangResult = OS_EINPROGRESS;
    CHECK(MSDDeviceStart(&g_device) == OS_EINPROGRESS);
    CHECK(g_problems == 1 && strstr(g_lastProblem, "INQUIRY data stage: no answer") != NULL);
    CHECK(g_device.CommandBlock == g_commandBlock && g_bufferCount == 1);

    __SetupDevice(ProtocolBulk);
    g_hangAt = 3;
    g_hangResult = OS_EINPROGRESS;
    CHECK(MSDDeviceStart(&g_device) == OS_ETIMEOUT);
    CHECK(g_problems == 1 && strstr(g_lastProblem, "INQUIRY status stage: no answer") != NULL);
    CHECK(g_device.StatusBlock == NULL && g_bufferCount == 0);

    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_UNIT_ATTENTION, 0x29, 0x00);
    g_hangAt = 7;
    g_hangResult = OS_EINPROGRESS;
    CHECK(MSDDeviceStart(&g_device) == OS_EINPROGRESS);
    CHECK(g_problems == 1 && strstr(g_lastProblem, "REQUEST SENSE data stage: no answer") != NULL);
    CHECK(g_bufferCount == 1);
    __FreeKeptBuffers();
    puts("MSD start: a transfer without an answer ends the start with one line naming the step passed");
}

// A device may send less sense data or INQUIRY data than asked for. The
// bytes it does not send read as zero, not as old pool contents.
static void
__TestShortAnswers(void)
{
    // 13 bytes reach the additional sense code but not its qualifier.
    __SetupDevice(ProtocolBulk);
    g_senseLength = 13;
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_UNIT_ATTENTION, 0x29, 0x00);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndPassed, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EOK);
    CHECK(g_problems == 0 && g_bufferCount == 0);

    // 7 bytes hold the sense key only.
    __SetupDevice(ProtocolBulk);
    g_senseLength = 7;
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_NOT_READY, 0x3A, 0x00);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    CHECK(g_problems == 1 && strstr(g_lastProblem, "sense key 0x2, code 0x0/0x0") != NULL);

    // 5 bytes leave room for a whole status block in the rest of the buffer.
    // The status block must still be read as the status block.
    __SetupDevice(ProtocolBulk);
    g_senseLength = 5;
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndFailed, __SENSE_KEY_UNIT_ATTENTION, 0x29, 0x00);
    __AddAnswer(SCSI_TEST_UNIT_READY, TestEndPassed, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EOK);
    CHECK(g_problems == 0);

    // INQUIRY data that ends before the product text gives empty texts.
    __SetupDevice(ProtocolBulk);
    g_inquiryLength = 8;
    CHECK(MSDDeviceStart(&g_device) == OS_EOK);
    CHECK(g_problems == 0 && strcmp(g_lastDebug, "MSD device 7:  , 4096 sectors of 512 bytes") == 0);
    puts("MSD start: short sense and INQUIRY data read with zeros, status block read after a short data stage "
         "passed");
}

// A status block that is not the one of the command is not taken: an old
// tag, an empty status transfer, or a status stage that stalls twice. The
// stalled status block is read twice, then the start ends with one line.
static void
__TestBadStatusBlocks(void)
{
    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_INQUIRY, TestEndPassedOldTag, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    CHECK(g_problems == 1 && strstr(g_lastProblem, "INQUIRY status stage: tag 0xb00b1e00, expected 0xb00b1e12"));

    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_INQUIRY, TestEndEmptyStatus, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    CHECK(g_problems == 1 && strstr(g_lastProblem, "INQUIRY status stage: status block of 0 bytes") != NULL);

    __SetupDevice(ProtocolBulk);
    __AddAnswer(SCSI_INQUIRY, TestEndStatusStall, 0, 0, 0);
    CHECK(MSDDeviceStart(&g_device) == OS_EDEVFAULT);
    CHECK(g_statusTransfers == 2 && g_problems == 1);
    CHECK(strstr(g_lastProblem, "INQUIRY status stage: stall") != NULL);
    puts("MSD start: old, empty and twice stalled status blocks rejected passed");
}

int
main(void)
{
    __TestReadyAtOnce();
    __TestUnitAttention();
    __TestBecomingReady();
    __TestNoMedium();
    __TestBrokenStatus();
    __TestOtherFailures();
    __TestUfi();
    __TestFailedRead();
    __TestFailureIsError();
    __TestResidue();
    __TestGoneTransfer();
    __TestGoneRecovery();
    __TestLeaving();
    __TestLimits();
    __TestTimeoutRecovered();
    __TestGivenUp();
    __TestStartedLine();
    __TestNoAnswer();
    __TestShortAnswers();
    __TestBadStatusBlocks();
    free(g_commandBlock);
    free(g_statusBlock);
    __FreeKeptBuffers();
    return 0;
}
