// Exercise typed USB submission and token revocation after import acknowledgement.
// Also checks how UsbExecutePacket copies control transfer data back to the caller.
#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#ifndef USB_FUNCTIONS_SOURCE
#define USB_FUNCTIONS_SOURCE "../librt/libusb/functions.c"
#endif
#include USB_FUNCTIONS_SOURCE

static unsigned int g_tokens;
static unsigned int g_revokes;
static unsigned int g_sends;
static unsigned int g_acks;
static int g_sendError;
static int g_waitError;
static int g_decodeError;
static oserr_t g_remoteError;
static size_t g_completed = 13;
static USBTransfer_t g_metadata;
static SHMTransfer_t g_buffer;

// Control transfer state for UsbExecutePacket. The pool is filled with
// STALE_BYTE on allocation. For each data byte the device sent, the host
// double writes the next byte of g_deviceReply, or DEVICE_BYTE when
// g_deviceReply is NULL.
#define STALE_BYTE  0xA5
#define DEVICE_BYTE 0x3C
#define CALLER_BYTE 0xCC
static uint8_t        g_poolStorage[128];
static const uint8_t* g_deviceReply;
static size_t         g_deviceBytes;
static unsigned       g_allowedLogLines;
static unsigned       g_poolFrees;

// Timed waits of UsbExecutePacket. Each timed wait takes the next entry of
// g_timedWaitScript: 0 means the answer arrived, ETIMEDOUT means it did not.
// The cancel goes through ctt_usbhost_dequeue with the transfer's own id.
static int            g_timedWaitScript[4];
static unsigned       g_timedWaits;
static uint32_t       g_timedWaitLimits[4];
static unsigned       g_abandons;
static unsigned       g_dequeues;
static uuid_t         g_queuedId;
static uuid_t         g_dequeuedId;
static int            g_expectTimeout;

// mstr_new_u16 double. It records how many UTF-16 characters it found before
// the terminator, and returns g_string unless g_stringAllocationFails is set.
static mstring_t g_string;
static size_t    g_stringLength;
static int       g_stringAllocationFails;

size_t MemoryPageSize(void) { return 4096; }
// __GrachtAwaitCompleted logs when it cannot abandon a request. The doubles
// below always abandon, so no log line is expected there. UsbExecutePacket
// logs each failed transfer, so a test case sets g_allowedLogLines first.
void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    (void)level;
    if (g_allowedLogLines != 0) {
        g_allowedLogLines--;
        return;
    }
    fprintf(stderr, "unexpected log line: %s\n", format);
    assert(!"USB transfer test logged a line");
}
oserr_t BufferPoolAllocate(BufferPool_t* pool, size_t length, void** addressOut)
{
    assert(length <= sizeof(g_poolStorage));
    memset(g_poolStorage, STALE_BYTE, sizeof(g_poolStorage));
    *addressOut = g_poolStorage;
    return OS_EOK;
}
oserr_t BufferPoolFree(BufferPool_t* pool, void* address)
{
    assert(address == g_poolStorage);
    g_poolFrees++;
    return OS_EOK;
}
uuid_t BufferPoolHandle(BufferPool_t* pool) { return 42; }
size_t BufferPoolOffset(BufferPool_t* pool, void* address) { return 4121; }
mstring_t* mstr_new_u16(const short* str)
{
    g_stringLength = 0;
    while (str[g_stringLength] != 0) {
        g_stringLength++;
    }
    return g_stringAllocationFails ? NULL : &g_string;
}
gracht_client_t* GetGrachtClient(void) { return (void*)1; }
uuid_t OSProcessCurrentID(void) { return 2; }
oserr_t OSGrantTokenCreate(uuid_t id, const GrantTokenOptions_t* options, GrantToken_t* token)
{
    assert(id == 42 && g_tokens == g_revokes);
    g_tokens++;
    *token = (GrantToken_t) { .Version = GRANT_TOKEN_VERSION, .ControlHandleID = 7,
        .ExportGlobalHandleID = 7, .Options = *options };
    return OS_EOK;
}
oserr_t OSGrantTokenRevoke(uuid_t id)
{
    assert(id == 7 && g_tokens == g_revokes + 1);
    if (!g_sendError && !g_waitError && !g_expectTimeout) {
        assert(g_acks == g_sends);
    }
    g_revokes++;
    return OS_EOK;
}
int gracht_client_await(gracht_client_t* c, struct gracht_message_context* m, unsigned int flags)
{ return g_waitError; }
int gracht_client_await_timeout(gracht_client_t* c, struct gracht_message_context* m,
                                unsigned int flags, uint32_t timeoutMs)
{
    unsigned index = g_timedWaits++;
    int      result;

    assert(flags == GRACHT_AWAIT_ASYNC && timeoutMs != 0);
    if (index >= 4) {
        return 0;
    }
    g_timedWaitLimits[index] = timeoutMs;
    result = g_timedWaitScript[index];
    if (result != 0) {
        errno = result;
        return -1;
    }
    return 0;
}
int gracht_client_get_status(gracht_client_t* c, struct gracht_message_context* m)
{ return GRACHT_MESSAGE_COMPLETED; }
int gracht_client_abandon(gracht_client_t* c, struct gracht_message_context* m) { g_abandons++; return 0; }
int ctt_usbhost_reset_periodic(gracht_client_t* c, struct gracht_message_context* m,
    const uuid_t process, const uuid_t controller, const uuid_t id) { return 0; }
int ctt_usbhost_reset_periodic_result(gracht_client_t* c, struct gracht_message_context* m, oserr_t* status)
{ *status = OS_EOK; return 0; }
int ctt_usbhost_dequeue(gracht_client_t* c, struct gracht_message_context* m,
                        uuid_t process, uuid_t device, uuid_t id)
{
    assert(process == 2 && device == 4);
    g_dequeues++;
    g_dequeuedId = id;
    return 0;
}
int ctt_usbhost_dequeue_result(gracht_client_t* c, struct gracht_message_context* m, oserr_t* status)
{ *status = OS_EOK; return 0; }
int ctt_usbhost_queue(gracht_client_t* c, struct gracht_message_context* m,
                     uuid_t process, uuid_t device, uuid_t id, const struct ctt_usb_transfer* transfer)
{
    assert(g_tokens == g_revokes + 1 && process == 2 && device == 4);
    assert(__FromUSBTransfer(transfer, &g_metadata, &g_buffer) == OS_EOK);
    g_queuedId = id;
    if (g_metadata.Type == USBTRANSFER_TYPE_CONTROL && g_metadata.Direction == USBTRANSFER_DIRECTION_IN) {
        assert(sizeof(usb_packet_t) + g_deviceBytes <= sizeof(g_poolStorage));
        if (g_deviceReply != NULL) {
            memcpy(&g_poolStorage[sizeof(usb_packet_t)], g_deviceReply, g_deviceBytes);
        } else {
            memset(&g_poolStorage[sizeof(usb_packet_t)], DEVICE_BYTE, g_deviceBytes);
        }
    }
    g_sends++;
    return g_sendError;
}
// UsbEndpointReset. g_resetStatus is the controller's answer.
static unsigned g_resets;
static oserr_t  g_resetStatus;
int ctt_usbhost_reset_endpoint(gracht_client_t* c, struct gracht_message_context* m, uuid_t device,
                               uint8_t hub, uint8_t port, uint8_t address, uint8_t endpoint)
{
    assert(device == 4 && endpoint == 0x81);
    g_resets++;
    return 0;
}
int ctt_usbhost_reset_endpoint_result(gracht_client_t* c, struct gracht_message_context* m, oserr_t* status)
{ *status = g_resetStatus; return 0; }
int ctt_usbhost_queue_periodic(gracht_client_t* c, struct gracht_message_context* m,
                              uuid_t process, uuid_t device, uuid_t id, const struct ctt_usb_transfer* transfer)
{ return ctt_usbhost_queue(c, m, process, device, id, transfer); }
int ctt_usbhost_queue_result(gracht_client_t* c, struct gracht_message_context* m,
                            oserr_t* status, enum ctt_usb_transfer_status* result, size_t* completed)
{
    g_acks = g_sends;
    *status = g_remoteError;
    *result = CTT_USB_TRANSFER_STATUS_SUCCESS;
    *completed = g_completed;
    return g_decodeError;
}
int ctt_usbhost_queue_periodic_result(gracht_client_t* c, struct gracht_message_context* m, oserr_t* status)
{ g_acks = g_sends; *status = g_remoteError; return g_decodeError; }

/**
 * @brief Run one GET_DESCRIPTOR request of length bytes through UsbExecutePacket.
 * completed is the byte count the host reports, which includes the 8 setup
 * bytes. The caller buffer starts filled with CALLER_BYTE.
 */
static enum USBTransferCode
__ExecuteIn(
    _In_  usb_device_context_t* device,
    _In_  uint16_t              length,
    _In_  size_t                deviceBytes,
    _In_  size_t                completed,
    _In_  oserr_t               remoteError,
    _Out_ uint8_t*              data)
{
    enum USBTransferCode result;

    memset(data, CALLER_BYTE, length);
    g_deviceBytes = deviceBytes;
    g_completed = completed;
    g_remoteError = remoteError;
    result = UsbExecutePacket(device, USBPACKET_DIRECTION_IN, USBPACKET_TYPE_GET_DESC,
        0, USB_DESCRIPTOR_DEVICE, 0, length, data);
    assert(g_tokens == g_revokes);
    assert(g_metadata.Type == USBTRANSFER_TYPE_CONTROL && g_metadata.Length == sizeof(usb_packet_t) + length);
    return result;
}

static void
__ExpectBytes(
    _In_ const uint8_t* data,
    _In_ size_t         start,
    _In_ size_t         end,
    _In_ uint8_t        value)
{
    for (size_t i = start; i < end; i++) {
        assert(data[i] == value);
    }
}

static void
TestExecutePacket(
    _In_ usb_device_context_t* device)
{
    uint8_t data[18];

    // A full reply is copied as it is.
    assert(__ExecuteIn(device, 18, 18, sizeof(usb_packet_t) + 18, OS_EOK, data) == USBTRANSFERCODE_SUCCESS);
    __ExpectBytes(data, 0, 18, DEVICE_BYTE);

    // A short reply copies only what the device sent. The rest is zeroed, so
    // no stale pool bytes reach the caller.
    assert(__ExecuteIn(device, 18, 8, sizeof(usb_packet_t) + 8, OS_EOK, data) == USBTRANSFERCODE_SUCCESS);
    __ExpectBytes(data, 0, 8, DEVICE_BYTE);
    __ExpectBytes(data, 8, 18, 0);

    // A reply that does not even cover the setup bytes carries no data.
    assert(__ExecuteIn(device, 18, 0, 3, OS_EOK, data) == USBTRANSFERCODE_SUCCESS);
    __ExpectBytes(data, 0, 18, 0);

    // With an OS error from the host, the SUCCESS code cannot be trusted. The
    // call fails and leaves the caller buffer alone. It logs nothing: the
    // caller logs the failure with the request it was making.
    assert(__ExecuteIn(device, 18, 18, sizeof(usb_packet_t) + 18, OS_EDEVFAULT, data) != USBTRANSFERCODE_SUCCESS);
    __ExpectBytes(data, 0, 18, CALLER_BYTE);

    g_remoteError = OS_EOK;
    g_completed = 13;
}

/**
 * @brief Run one GET_DESCRIPTOR request whose answer does not come in time.
 * cancelAnswered tells if the controller answers the cancelled transfer.
 */
static void
__ExecuteTimeout(
    _In_ usb_device_context_t* device,
    _In_ int                   cancelAnswered)
{
    uint8_t  data[18];
    unsigned frees = g_poolFrees;

    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
    g_timedWaitScript[0] = ETIMEDOUT;
    g_timedWaitScript[2] = cancelAnswered ? 0 : ETIMEDOUT;
    g_timedWaits = g_abandons = g_dequeues = 0;
    g_expectTimeout = 1;
    memset(data, CALLER_BYTE, sizeof(data));
    g_deviceBytes = 18;
    assert(UsbExecutePacket(device, USBPACKET_DIRECTION_IN, USBPACKET_TYPE_GET_DESC,
        0, USB_DESCRIPTOR_DEVICE, 0, sizeof(data), data) == USBTRANSFERCODE_TIMEOUT);
    g_expectTimeout = 0;

    // The request waits USB_CONTROL_TIMEOUT_MS, then the cancel and the late
    // answer each get their own limit. Nothing reaches the caller buffer.
    assert(g_timedWaits == 3 && g_timedWaitLimits[0] == USB_CONTROL_TIMEOUT_MS);
    assert(g_dequeues == 1 && g_dequeuedId == g_queuedId);
    assert(g_tokens == g_revokes);
    __ExpectBytes(data, 0, sizeof(data), CALLER_BYTE);

    // The queue request is forgotten either way. The buffer goes back to the
    // pool only when the controller answered the cancelled transfer.
    assert(g_abandons >= 1);
    assert(g_poolFrees == frees + (cancelAnswered ? 1 : 0));
    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
}

static void
TestExecuteTimeout(
    _In_ usb_device_context_t* device)
{
    __ExecuteTimeout(device, 1);
    __ExecuteTimeout(device, 0);
}

/**
 * @brief Read string 5 through UsbGetStringDescriptor. The device replies
 * with replyBytes bytes of reply, and the reply starts with bLength.
 */
static enum USBTransferCode
__GetString(
    _In_  usb_device_context_t* device,
    _In_  const uint8_t*        reply,
    _In_  size_t                replyBytes,
    _Out_ mstring_t**           stringOut)
{
    enum USBTransferCode result;

    *stringOut = NULL;
    g_deviceReply = reply;
    g_deviceBytes = replyBytes;
    g_completed = sizeof(usb_packet_t) + replyBytes;
    g_remoteError = OS_EOK;
    g_stringLength = (size_t)-1;
    result = UsbGetStringDescriptor(device, USB_LANGUAGE_ENGLISH, 5, stringOut);
    g_deviceReply = NULL;
    assert(g_tokens == g_revokes);
    return result;
}

static void
TestStringDescriptor(
    _In_ usb_device_context_t* device)
{
    // The request reads 64 bytes: the 2 header bytes, 60 string bytes and 2
    // spare bytes for the terminator.
    uint8_t    reply[64];
    mstring_t* string;

    // "ABCD" in UTF-16, followed by bytes that must not be read as text.
    memset(reply, 'x', sizeof(reply));
    memcpy(reply, (uint8_t[]) { 10, USB_DESCRIPTOR_STRING, 'A', 0, 'B', 0, 'C', 0, 'D', 0 }, 10);
    assert(__GetString(device, reply, sizeof(reply), &string) == USBTRANSFERCODE_SUCCESS);
    assert(string == &g_string && g_stringLength == 4);

    // A bLength below 2 has no room for the header. It gives an empty string
    // and a warning, and nothing is written before desc->string.
    for (uint8_t length = 0; length < 2; length++) {
        reply[0] = length;
        g_allowedLogLines = 1;
        assert(__GetString(device, reply, sizeof(reply), &string) == USBTRANSFERCODE_SUCCESS);
        assert(string == &g_string && g_stringLength == 0 && g_allowedLogLines == 0);
    }

    // bLength 255 claims more data than was read. The string stops at the
    // 30 characters that fit, and the terminator stays inside the allocation.
    for (size_t i = 2; i < sizeof(reply); i += 2) {
        reply[i] = 'A';
        reply[i + 1] = 0;
    }
    reply[0] = 255;
    assert(__GetString(device, reply, sizeof(reply), &string) == USBTRANSFERCODE_SUCCESS);
    assert(string == &g_string && g_stringLength == 30);

    // An odd bLength ends in half a character. The half is dropped, so the
    // terminator starts on a character boundary.
    reply[0] = 7;
    assert(__GetString(device, reply, sizeof(reply), &string) == USBTRANSFERCODE_SUCCESS);
    assert(string == &g_string && g_stringLength == 2);

    // A string that cannot be allocated fails the request.
    reply[0] = 10;
    g_stringAllocationFails = 1;
    g_allowedLogLines = 1;
    assert(__GetString(device, reply, sizeof(reply), &string) == USBTRANSFERCODE_BUFFERERROR);
    assert(string == NULL && g_allowedLogLines == 0);
    g_stringAllocationFails = 0;

    g_completed = 13;
}

// A device may send fewer configuration bytes than wTotalLength. The rest of
// the buffer is zero, and a zero descriptor length must end the parse instead
// of looping forever. The alarm ends the test if the parse hangs.
static void
TestShortConfiguration(void)
{
    _Alignas(8) uint8_t bytes[40] = {
        9, USB_DESCRIPTOR_CONFIG, 40, 0, 1, 1, 0, 0x80, 0x32,
        9, USB_DESCRIPTOR_INTERFACE, 0, 0, 1, 0x08, 0x06, 0x50, 0,
        7, USB_DESCRIPTOR_ENDPOINT, 0x81, 0x02, 0x00, 0x04, 0
    };
    usb_device_configuration_t configuration = { 0 };

    alarm(5);
    assert(ParseConfigurationDescriptor(bytes, sizeof(bytes), &configuration) == OS_EOK);
    alarm(0);
    assert(configuration.interfaces[0].settings[0].endpoints[0].Address == 0x81);
    UsbFreeConfigDescriptor(&configuration);
}

/**
 * @brief Queue one bulk transfer with a time limit. waitScript holds the
 * results of the request wait, the cancel wait and the wait for the
 * cancelled transfer, as in g_timedWaitScript.
 */
static oserr_t
__QueueTimed(
    _In_  usb_device_context_t* device,
    _In_  int                   requestWait,
    _In_  int                   lateAnswerWait,
    _Out_ enum USBTransferCode* resultOut)
{
    USBTransfer_t transfer = { .Type = USBTRANSFER_TYPE_BULK, .Direction = USBTRANSFER_DIRECTION_IN,
        .Speed = USBSPEED_HIGH, .Address = { 1, 2, 3, 0x81 }, .MaxPacketSize = 512,
        .BufferHandle = 42, .BufferOffset = 4121, .Length = 13 };
    size_t  completed = 99;
    oserr_t status;

    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
    g_timedWaitScript[0] = requestWait;
    g_timedWaitScript[2] = lateAnswerWait;
    g_timedWaits = g_abandons = g_dequeues = 0;
    g_expectTimeout = requestWait != 0;
    g_remoteError = OS_EOK;
    g_completed = 13;
    status = UsbTransferQueue(device, &transfer, 5000, resultOut, &completed);
    g_expectTimeout = 0;
    assert(g_tokens == g_revokes && g_timedWaitLimits[0] == 5000);
    if (requestWait != 0) {
        // The cancel goes to the controller with the transfer's own id.
        assert(completed == 0 && g_dequeues == 1 && g_dequeuedId == g_queuedId && g_timedWaits == 3);
    } else {
        assert(completed == 13 && g_dequeues == 0 && g_timedWaits == 1);
    }
    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
    return status;
}

// A bulk transfer with a time limit: answered in time, cancelled with the
// controller's confirmation, and cancelled without it. Only in the last case
// may the controller still write into the buffer.
static void
TestQueueTimeout(
    _In_ usb_device_context_t* device)
{
    enum USBTransferCode result;

    assert(__QueueTimed(device, 0, 0, &result) == OS_EOK && result == USBTRANSFERCODE_SUCCESS);
    assert(__QueueTimed(device, ETIMEDOUT, 0, &result) == OS_ETIMEOUT && result == USBTRANSFERCODE_TIMEOUT);
    assert(__QueueTimed(device, ETIMEDOUT, ETIMEDOUT, &result) == OS_EINPROGRESS &&
           result == USBTRANSFERCODE_TIMEOUT);
}

// The endpoint reset waits with the control time limit, and an answer that
// does not come in time is forgotten.
static void
TestEndpointReset(
    _In_ usb_device_context_t* device)
{
    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
    g_timedWaits = g_abandons = 0;
    g_resetStatus = OS_EOK;
    assert(UsbEndpointReset(device, 0x81) == OS_EOK);
    assert(g_resets == 1 && g_timedWaits == 1 && g_timedWaitLimits[0] == USB_CONTROL_TIMEOUT_MS);

    g_timedWaitScript[0] = ETIMEDOUT;
    g_timedWaits = g_abandons = 0;
    assert(UsbEndpointReset(device, 0x81) == OS_ETIMEOUT);
    assert(g_resets == 2 && g_abandons == 1);
    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
}

// The dequeue of a periodic transfer waits 2 seconds at most, and an answer that does
// not come in time is forgotten. The controller may still write the buffer then, so the
// error must reach the caller.
static void
TestDequeuePeriodic(
    _In_ usb_device_context_t* device)
{
    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
    g_timedWaits = g_abandons = g_dequeues = 0;
    assert(UsbTransferDequeuePeriodic(device, 77) == OS_EOK);
    assert(g_dequeues == 1 && g_dequeuedId == 77 && g_timedWaits == 1 && g_abandons == 0);
    assert(g_timedWaitLimits[0] == 2000);

    g_timedWaitScript[0] = ETIMEDOUT;
    g_timedWaits = g_abandons = g_dequeues = 0;
    assert(UsbTransferDequeuePeriodic(device, 78) == OS_ETIMEOUT);
    assert(g_dequeues == 1 && g_timedWaits == 1 && g_abandons == 1);
    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
}

// The restart of a periodic transfer after a stall waits 5 seconds at most.
static void
TestResetPeriodic(
    _In_ usb_device_context_t* device)
{
    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
    g_timedWaits = g_abandons = 0;
    assert(UsbTransferResetPeriodic(device, 77) == OS_EOK);
    assert(g_timedWaits == 1 && g_abandons == 0 && g_timedWaitLimits[0] == 5000);

    g_timedWaitScript[0] = ETIMEDOUT;
    g_timedWaits = g_abandons = 0;
    assert(UsbTransferResetPeriodic(device, 78) == OS_ETIMEOUT);
    assert(g_timedWaits == 1 && g_abandons == 1);
    memset(g_timedWaitScript, 0, sizeof(g_timedWaitScript));
}

int main(void)
{
    usb_device_context_t device = { .controller_device_id = 4, .controller_driver_id = 5, .device_mps = 64 };
    USBTransfer_t transfer = { .Type = USBTRANSFER_TYPE_BULK, .Direction = USBTRANSFER_DIRECTION_OUT,
        .Speed = USBSPEED_HIGH, .Address = { 1, 2, 3, 4 }, .MaxPacketSize = 64,
        .BufferHandle = 42, .BufferOffset = 4121, .Length = 129 };
    struct ctt_usb_transfer description;
    enum USBTransferCode result;
    size_t completed;
    uuid_t id;
    unsigned int sends;
    int failure;

    assert(UsbTransferQueue(&device, &transfer, 0, &result, &completed) == OS_EOK);
    assert(completed == 13 && result == USBTRANSFERCODE_SUCCESS && g_tokens == g_revokes);
    assert(g_buffer.Token.Options.Data.SHM.Offset == 4096 && g_metadata.BufferOffset == 25);
    assert(g_metadata.Length == 129 && g_metadata.Address.EndpointAddress == 4);
    assert(g_buffer.Token.Options.Scope == GrantTokenScopeRead);
    transfer.Type = USBTRANSFER_TYPE_CONTROL;
    assert(UsbTransferQueue(&device, &transfer, 0, &result, &completed) == OS_EOK);
    assert(g_buffer.Token.Options.Scope == (GrantTokenScopeRead | GrantTokenScopeWrite));
    transfer.Type = USBTRANSFER_TYPE_INTERRUPT;
    transfer.Direction = USBTRANSFER_DIRECTION_IN;
    assert(UsbTransferQueuePeriodic(&device, &transfer, &id) == OS_EOK && id != UUID_INVALID);
    assert(g_tokens == g_revokes && g_acks == g_sends);
    assert(__ToUSBTransfer(&transfer, &g_buffer, &description) == OS_EOK);
    description.buffer.token.scope = GrantTokenScopeRead;
    assert(__FromUSBTransfer(&description, &g_metadata, &g_buffer) == OS_EPERMISSIONS);
    description.type = (enum ctt_usb_transfer_type)99;
    assert(__FromUSBTransfer(&description, &g_metadata, &g_buffer) == OS_EINVALPARAMS);
    sends = g_sends;
    transfer.Length = 0;
    assert(UsbTransferQueuePeriodic(&device, &transfer, &id) == OS_EINVALPARAMS);
    assert(id == UUID_INVALID && g_sends == sends);
    transfer.Length = 129;
    for (failure = 0; failure < 5; failure++) {
        g_sendError = failure == 0 ? -1 : 0;
        g_waitError = failure == 1 ? -1 : 0;
        g_decodeError = failure == 2 ? -1 : 0;
        g_completed = failure == 3 ? 130 : 13;
        g_remoteError = failure == 4 ? OS_EDEVFAULT : OS_EOK;
        assert(UsbTransferQueue(&device, &transfer, 0, &result, &completed) != OS_EOK);
        assert(completed == (failure == 4 ? 13 : 0) && g_tokens == g_revokes);
    }

    TestExecutePacket(&device);
    TestExecuteTimeout(&device);
    TestQueueTimeout(&device);
    TestEndpointReset(&device);
    TestDequeuePeriodic(&device);
    TestResetPeriodic(&device);
    TestShortConfiguration();
    TestStringDescriptor(&device);
    puts("USB clients: typed metadata, token-relative ranges, scopes, acknowledgement lifetime and RPC failures passed");
    return 0;
}
