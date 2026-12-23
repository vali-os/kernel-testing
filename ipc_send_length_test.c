// Exercise production IPC sending with a deterministic reservation/wait fixture.
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <ds/streambuffer.h>
#include <ipc_context.h>
#include <memoryspace.h>

static MSContextSecurity_t g_security = {.GlobalHandleID = 11, .Capabilities = 7};
static streambuffer_t      g_stream;
static IPCMessage_t*       g_waitingMessage;
static size_t              g_changedLength;
static size_t              g_reservedLength;
// The queue is full until a send has waited for room once.
static bool                g_hasRoom;
static size_t              g_writtenLength;
static unsigned int        g_reservations;
static unsigned int        g_notifications;
static unsigned int        g_destinationReferences;
static unsigned int        g_senderReferences;
static unsigned char       g_packet[128];
// The number of waits, the deadline the last one got, and its value then.
static unsigned int        g_waits;
static OSTimestamp_t*      g_waitDeadline;
static OSTimestamp_t       g_waitDeadlineValue;
// When set, copies from user memory fail as for a pointer that is not mapped.
static int                 g_copyFails;

oserr_t
MemorySpaceCopyFromUser(
    _Out_ void*       kernelBuffer,
    _In_  const void* userBuffer,
    _In_  size_t      length)
{
    if (g_copyFails) {
        return OS_EINVALPARAMS;
    }
    memcpy(kernelBuffer, userBuffer, length);
    return OS_EOK;
}

// The time since boot that a send compares its deadline with.
void
SystemTimerGetMonotonicTime(
    _Out_ OSTimestamp_t* time)
{
    time->Seconds = 1;
    time->Nanoseconds = 0;
}

MSContextSecurity_t*
MemorySpaceGetSecurityContext(void)
{
    return &g_security;
}

oserr_t
LookupHandleByPath(
    _In_  const char* path,
    _Out_ uuid_t*     handle)
{
    (void)path;
    (void)handle;
    assert(!"These tests use handle addresses");
    return OS_ENOENT;
}

oserr_t
SHMAcquireGlobalIPCBuffer(
    _In_  uuid_t handle,
    _Out_ void** mapping)
{
    assert(handle == 42);
    g_destinationReferences++;
    *mapping = &g_stream;
    return OS_EOK;
}

oserr_t
SHMAcquireIPCBufferReference(
    _In_  uuid_t handleID,
    _Out_ void** mapping)
{
    assert(handleID == 23);
    g_senderReferences++;
    *mapping = &g_stream;
    return OS_EOK;
}

oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t globalHandleID)
{
    if (globalHandleID == 42) {
        assert(g_destinationReferences == 1);
        g_destinationReferences--;
    } else {
        assert(globalHandleID == 23 && g_senderReferences == 1);
        g_senderReferences--;
    }
    return OS_EOK;
}

size_t
streambuffer_write_packet_start(
    _In_  streambuffer_t*            stream,
    _In_  size_t                     length,
    _In_  streambuffer_rw_options_t* options,
    _Out_ streambuffer_packet_ctx_t* packetCtx)
{
    assert(stream == &g_stream);
    assert(options->flags == STREAMBUFFER_NO_BLOCK && options->async_context == NULL);
    g_reservations++;
    g_reservedLength = length;
    if (!g_hasRoom || length > sizeof(g_packet)) {
        return 0;
    }
    g_hasRoom = false;
    memset(packetCtx, 0, sizeof(*packetCtx));
    packetCtx->_stream = stream;
    packetCtx->_length = length;
    return length;
}

// Model a full queue: the sender changes its descriptor before space is
// released. The reservation must still use the original length.
oserr_t
streambuffer_wait_packet_room(
    _In_ streambuffer_t*            stream,
    _In_ size_t                     length,
    _In_ streambuffer_rw_options_t* options)
{
    assert(stream == &g_stream && length == g_reservedLength);
    if (length > sizeof(g_packet)) {
        return OS_EINVALPARAMS;
    }

    g_waits++;
    g_waitDeadline = options->deadline;
    if (options->deadline != NULL) {
        g_waitDeadlineValue = *options->deadline;
    }
    if (options->async_context != NULL) {
        return OS_EFORKED;
    }
    if (g_waitingMessage != NULL) {
        g_waitingMessage->Length = g_changedLength;
        g_waitingMessage->SenderHandleID = 99;
    }
    g_hasRoom = true;
    return OS_EOK;
}

void
streambuffer_write_packet_data(
    _In_    void*                      data,
    _In_    size_t                     length,
    _InOut_ streambuffer_packet_ctx_t* packetCtx)
{
    // Assert the caller's reservation contract before copying. The real ring
    // writer accepts longer writes, which would overwrite other packet data.
    assert(length <= packetCtx->_length - g_writtenLength);
    memcpy(g_packet + g_writtenLength, data, length);
    g_writtenLength += length;
}

void
streambuffer_write_packet_end(
    _In_ streambuffer_packet_ctx_t* packetCtx)
{
    assert(g_writtenLength == packetCtx->_length);
}

oserr_t
MarkHandle(
    _In_ uuid_t       handle,
    _In_ unsigned int events)
{
    assert(handle == 42 && events == 1);
    g_notifications++;
    return OS_EOK;
}

static void
__TestLengthChange(
    _In_ size_t changedLength)
{
    IPCAddress_t        address = IPC_ADDRESS_HANDLE_INIT(42);
    const char          payload[] = "hello";
    IPCMessage_t        message = {23, &address, payload, sizeof(payload)};
    IPCMessage_t*       messages[] = {&message};
    IPCMessageContext_t credentials;
    OSTimestamp_t       deadline = { .Seconds = 33 };
    size_t              i;

    memset(g_packet, 0xa5, sizeof(g_packet));
    g_writtenLength = 0;
    g_reservations = 0;
    g_notifications = 0;
    g_waitingMessage = &message;
    g_changedLength = changedLength;

    assert(IpcContextSendMultiple(messages, 1, &deadline, NULL) == OS_EOK);
    assert(message.Length == changedLength);
    assert(g_reservations == 2 && g_notifications == 1);
    assert(g_destinationReferences == 0 && g_senderReferences == 0);
    assert(g_reservedLength == sizeof(credentials) + sizeof(payload));
    memcpy(&credentials, g_packet, sizeof(credentials));
    assert(credentials.SenderGroupGlobalHandleID == 11 && credentials.Capabilities == 7);
    assert(credentials.SenderGlobalHandleID == 23);
    assert(memcmp(g_packet + sizeof(credentials), payload, sizeof(payload)) == 0);
    for (i = g_reservedLength; i < sizeof(g_packet); i++) {
        assert(g_packet[i] == 0xa5);
    }
    g_waitingMessage = NULL;
}

static void
__TestOverflow(
    _In_ size_t length,
    _In_ unsigned int expectedReservations)
{
    IPCAddress_t  address = IPC_ADDRESS_HANDLE_INIT(42);
    IPCMessage_t  message = {23, &address, "", length};
    IPCMessage_t* messages[] = {&message};
    OSTimestamp_t deadline = { .Seconds = 33 };

    g_writtenLength = 0;
    g_reservations = 0;
    g_notifications = 0;
    assert(IpcContextSendMultiple(messages, 1, &deadline, NULL) == OS_EINCOMPLETE);
    assert(g_reservations == expectedReservations);
    assert(g_writtenLength == 0 && g_notifications == 0);
    assert(g_destinationReferences == 0 && g_senderReferences == 0);
}

// The user deadline is read once, and every wait gets the kernel copy of it. A
// deadline that cannot be read fails the send before anything is reserved.
static void
__TestDeadlineCopy(void)
{
    IPCAddress_t     address = IPC_ADDRESS_HANDLE_INIT(42);
    const char       payload[] = "hi";
    IPCMessage_t     message = {23, &address, payload, sizeof(payload)};
    IPCMessage_t*    messages[] = {&message};
    OSTimestamp_t    deadline = { .Seconds = 33, .Nanoseconds = 7 };
    OSAsyncContext_t async = { 0 };

    g_writtenLength = 0;
    g_reservations = 0;
    g_waits = 0;
    assert(IpcContextSendMultiple(messages, 1, &deadline, NULL) == OS_EOK);
    assert(g_reservations == 2 && g_waits == 1);
    assert(g_waitDeadline != NULL && g_waitDeadline != &deadline);
    assert(g_waitDeadlineValue.Seconds == 33 && g_waitDeadlineValue.Nanoseconds == 7);

    // The wait of a send with an async context is over when the call returns, so
    // it can use the kernel copy as well.
    g_writtenLength = 0;
    memset(&g_waitDeadlineValue, 0, sizeof(g_waitDeadlineValue));
    assert(IpcContextSendMultiple(messages, 1, &deadline, &async) == OS_EFORKED);
    assert(g_reservations == 3 && g_waits == 2 && g_writtenLength == 0);
    assert(g_waitDeadline != NULL && g_waitDeadline != &deadline);
    assert(g_waitDeadlineValue.Seconds == 33 && g_waitDeadlineValue.Nanoseconds == 7);
    assert(g_destinationReferences == 0 && g_senderReferences == 0);

    g_writtenLength = 0;
    g_copyFails = 1;
    assert(IpcContextSendMultiple(messages, 1, &deadline, NULL) == OS_EINVALPARAMS);
    g_copyFails = 0;
    assert(g_reservations == 3 && g_waits == 2);

    // Without a deadline the send does not wait.
    g_writtenLength = 0;
    assert(IpcContextSendMultiple(messages, 1, NULL, NULL) == OS_EBUSY);
    assert(g_reservations == 4 && g_waits == 2 && g_writtenLength == 0);
    assert(g_destinationReferences == 0 && g_senderReferences == 0);
}

int
main(void)
{
    __TestLengthChange(128);
    __TestLengthChange(0);
    __TestLengthChange(6);
    __TestOverflow(SIZE_MAX, 0);
    __TestOverflow(SIZE_MAX - sizeof(IPCMessageContext_t) + 1, 0);
    __TestOverflow(SIZE_MAX - sizeof(IPCMessageContext_t), 1);
    __TestDeadlineCopy();
    puts("IPC send length: reservation bounds, descriptor mutation, overflow and deadline copies passed");
    return 0;
}
