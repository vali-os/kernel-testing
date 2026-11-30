// Exercise libc file copies through the per-descriptor staging buffer, the
// temporary buffer used when the staging buffer is busy, and bounded RPC results.
#define open __TestOpen
#ifndef FILE_IO_SOURCE
#define FILE_IO_SOURCE "../librt/libc/io/open.c"
#endif
#include FILE_IO_SOURCE
#undef open
#include <stdlib.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); abort(); } } while (0)

#define TEST_PAGE_SIZE    4096
#define TEST_BUFFER_COUNT 2
#define TEST_BUFFER_BASE  42

// Two SHM buffers can exist at once: the staging buffer and a temporary one.
struct test_buffer {
    bool          used;
    size_t        size;
    unsigned char data[FILE_TRANSFER_BUFFER_SIZE];
};

static struct test_buffer g_buffers[TEST_BUFFER_COUNT];
static unsigned char      g_data[2 * FILE_TRANSFER_BUFFER_SIZE + 137];
static size_t             g_position;
static size_t             g_limit = SIZE_MAX;
static unsigned int       g_calls;
static unsigned int       g_creates;
static unsigned int       g_releases;
static unsigned int       g_logs;
static bool               g_failCreate;
static bool               g_failRelease;
static bool               g_failRevoke;
static bool               g_overreport;
static oserr_t            g_result;
static unsigned int       g_tokens;
static unsigned int       g_revokes;
static uuid_t             g_tokenBuffer = UUID_INVALID;
static GrantTokenScope_t  g_scope;

static struct test_buffer*
test_buffer(
    _In_ uuid_t id)
{
    CHECK(id >= TEST_BUFFER_BASE && id < TEST_BUFFER_BASE + TEST_BUFFER_COUNT);
    CHECK(g_buffers[id - TEST_BUFFER_BASE].used);
    return &g_buffers[id - TEST_BUFFER_BASE];
}

static unsigned int
test_live_buffers(void)
{
    unsigned int count = 0;

    for (int i = 0; i < TEST_BUFFER_COUNT; i++) {
        count += g_buffers[i].used ? 1 : 0;
    }
    return count;
}

size_t
MemoryPageSize(void)
{
    return TEST_PAGE_SIZE;
}

oserr_t
SHMCreate(
    _In_  SHM_t*      options,
    _Out_ OSHandle_t* handle)
{
    CHECK(options->Size != 0 && options->Size <= FILE_TRANSFER_BUFFER_SIZE);
    CHECK(options->Size % TEST_PAGE_SIZE == 0);
    CHECK(options->Flags == (SHM_COMMIT | SHM_CLEAN));
    CHECK(options->Access == (SHM_ACCESS_READ | SHM_ACCESS_WRITE));
    if (g_failCreate) {
        return OS_EOOM;
    }

    for (int i = 0; i < TEST_BUFFER_COUNT; i++) {
        if (!g_buffers[i].used) {
            g_buffers[i].used = true;
            g_buffers[i].size = options->Size;
            memset(g_buffers[i].data, 0, sizeof(g_buffers[i].data));
            g_creates++;
            *handle = (OSHandle_t){ .ID = TEST_BUFFER_BASE + i };
            return OS_EOK;
        }
    }
    CHECK(false);
    return OS_EOOM;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    return test_buffer(handle->ID)->data;
}

oserr_t
OSHandleRelease(
    _In_ OSHandle_t* handle)
{
    struct test_buffer* buffer = test_buffer(handle->ID);

    if (g_failRelease) {
        return OS_EBUSY;
    }
    buffer->used = false;
    g_releases++;
    handle->ID = UUID_INVALID;
    return OS_EOK;
}

void
OSHandleDestroy(
    _In_ OSHandle_t* handle)
{
    // Only open() calls this, and the tests do not run open().
    CHECK(false);
}

oserr_t
OSTransferFileBuffer(
    _In_  uuid_t              file,
    _In_  const SHMTransfer_t* transfer,
    _In_  bool                write,
    _Out_ size_t*             transferred)
{
    struct test_buffer* buffer = test_buffer(g_tokenBuffer);
    size_t              length = transfer->RequestedLength;
    size_t              count = MIN(length, g_limit);

    CHECK(file == 7 && transfer->Token.ExportGlobalHandleID == 77);
    CHECK(transfer->RelativeOffset == 0 && transfer->RangeMode == SHMTransferRangeSubrange);
    CHECK(g_scope == (write ? GrantTokenScopeRead : GrantTokenScopeRead | GrantTokenScopeWrite));
    CHECK(length != 0 && length <= buffer->size);
    g_calls++;
    if (write) {
        CHECK(memcmp(buffer->data, g_data + g_position, length) == 0);
    } else {
        memcpy(buffer->data, g_data + g_position, count);
    }
    *transferred = g_overreport ? length + 1 : count;
    g_position += count;
    return g_result;
}

static struct __file_staging*
test_staging(
    _In_ stdio_handle_t* handle)
{
    return (struct __file_staging*)handle->OpsContext;
}

int
main(void)
{
    stdio_handle_t         handle = { .IOD = 3, .OSHandle.ID = 7 };
    stdio_handle_t         second = { .IOD = 4, .OSHandle.ID = 7 };
    static unsigned char   output[sizeof(g_data) + 2];
    struct __file_staging* staging;
    uuid_t                 stagingID;
    size_t                 count;
    size_t                 i;
    unsigned int           creates;
    unsigned int           releases;
    unsigned int           calls;
    unsigned int           logs;

    for (i = 0; i < sizeof(g_data); i++) {
        g_data[i] = (unsigned char)(i * 37 + i / 256);
    }

    // An empty request does nothing, not even create the staging record.
    CHECK(__file_read(&handle, output, 0, &count) == OS_EOK && count == 0);
    CHECK(g_creates == 0 && g_calls == 0 && handle.OpsContext == NULL);

    // A failed buffer creation is logged and returned. The record stays
    // without a buffer, and the next call creates one.
    g_failCreate = true;
    CHECK(__file_read(&handle, output, 1, &count) == OS_EOOM && count == 0);
    CHECK(g_calls == 0 && g_logs == 1 && test_live_buffers() == 0);
    staging = test_staging(&handle);
    CHECK(staging != NULL && staging->shm.ID == UUID_INVALID && staging->capacity == 0);
    CHECK(atomic_load(&staging->state) == __FILE_STAGING_IDLE);
    g_failCreate = false;

    // A large read is split into chunks of the largest staging buffer, and
    // the buffer stays after the call.
    memset(output, 0xa5, sizeof(output));
    CHECK(__file_read(&handle, output + 1, sizeof(g_data), &count) == OS_EOK);
    CHECK(count == sizeof(g_data) && g_calls == 3);
    CHECK(memcmp(output + 1, g_data, count) == 0);
    CHECK(output[0] == 0xa5 && output[sizeof(output) - 1] == 0xa5);
    CHECK(g_creates == 1 && g_releases == 0 && staging->capacity == FILE_TRANSFER_BUFFER_SIZE);
    stagingID = staging->shm.ID;

    // Writes reuse the same buffer. Each call gets its own grant token.
    g_position = 0;
    CHECK(__file_write(&handle, g_data, sizeof(g_data), &count) == OS_EOK);
    CHECK(count == sizeof(g_data) && g_calls == 6);
    CHECK(g_creates == 1 && staging->shm.ID == stagingID);
    CHECK(g_tokens == 2 && g_revokes == 2);

    // A small request after a large one keeps the large buffer.
    g_position = 0;
    CHECK(__file_read(&handle, output, 1, &count) == OS_EOK && count == 1);
    CHECK(g_creates == 1 && staging->capacity == FILE_TRANSFER_BUFFER_SIZE);

    // A short result ends the operation without requesting the rest again.
    calls = g_calls;
    g_position = 0;
    g_limit = 13;
    memset(output, 0xa5, sizeof(output));
    CHECK(__file_read(&handle, output, sizeof(g_data), &count) == OS_EOK);
    CHECK(count == 13 && g_calls == calls + 1);
    CHECK(memcmp(output, g_data, count) == 0 && output[count] == 0xa5);
    g_position = 0;
    CHECK(__file_write(&handle, g_data, sizeof(g_data), &count) == OS_EOK);
    CHECK(count == 13 && g_calls == calls + 2);

    g_limit = 0;
    CHECK(__file_read(&handle, output, 1, &count) == OS_EOK && count == 0);
    CHECK(g_calls == calls + 3);
    g_position = 0;
    g_limit = 7;
    g_result = OS_EDEVFAULT;
    CHECK(__file_read(&handle, output, 32, &count) == OS_EDEVFAULT && count == 7);
    CHECK(memcmp(output, g_data, count) == 0);

    // A result larger than the request is a protocol error, and nothing is
    // copied to the caller.
    g_position = 0;
    g_result = OS_EOK;
    g_overreport = true;
    memset(output, 0xa5, sizeof(output));
    CHECK(__file_read(&handle, output, 32, &count) == OS_EPROTOCOL && count == 0);
    CHECK(output[0] == 0xa5);
    g_overreport = false;
    g_limit = SIZE_MAX;
    CHECK(g_creates == 1 && g_releases == 0 && atomic_load(&staging->state) == __FILE_STAGING_IDLE);

    // A failed token revoke is logged and returned after the data moved.
    g_position = 0;
    logs = g_logs;
    g_failRevoke = true;
    CHECK(__file_read(&handle, output, 64, &count) == OS_EBUSY && count == 64);
    CHECK(memcmp(output, g_data, count) == 0 && g_logs == logs + 1);
    g_failRevoke = false;

    // While the staging buffer is busy, a call uses a temporary buffer that
    // is released at the end of the call. The staging buffer is untouched.
    atomic_store(&staging->state, __FILE_STAGING_BUSY);
    creates = g_creates;
    releases = g_releases;
    g_position = 0;
    CHECK(__file_read(&handle, output, 5000, &count) == OS_EOK && count == 5000);
    CHECK(memcmp(output, g_data, count) == 0);
    CHECK(g_creates == creates + 1 && g_releases == releases + 1);
    CHECK(staging->shm.ID == stagingID && test_live_buffers() == 1);
    CHECK(atomic_load(&staging->state) == __FILE_STAGING_BUSY);
    atomic_store(&staging->state, __FILE_STAGING_IDLE);

    // Each descriptor has its own staging buffer, sized to its first request
    // and grown when a larger request arrives.
    g_position = 0;
    CHECK(__file_read(&second, output, 1, &count) == OS_EOK && count == 1);
    CHECK(test_staging(&second) != staging && test_staging(&second)->capacity == TEST_PAGE_SIZE);
    CHECK(test_live_buffers() == 2);
    g_position = 0;
    CHECK(__file_write(&second, g_data, 10000, &count) == OS_EOK && count == 10000);
    CHECK(test_staging(&second)->capacity == 3 * TEST_PAGE_SIZE && test_live_buffers() == 2);

    // A failed release while growing is logged and returned. The old buffer
    // stays with the record, and a later call grows it.
    g_failRelease = true;
    logs = g_logs;
    calls = g_calls;
    CHECK(__file_read(&second, output, 20000, &count) == OS_EBUSY && count == 0);
    CHECK(g_logs == logs + 1 && g_calls == calls);
    CHECK(test_staging(&second)->capacity == 3 * TEST_PAGE_SIZE);
    CHECK(atomic_load(&test_staging(&second)->state) == __FILE_STAGING_IDLE);
    g_failRelease = false;
    g_position = 0;
    CHECK(__file_read(&second, output, 20000, &count) == OS_EOK && count == 20000);
    CHECK(test_staging(&second)->capacity == 5 * TEST_PAGE_SIZE);

    // Closing a descriptor copy releases its staging buffer and record.
    __file_close(&second, 0);
    CHECK(second.OpsContext == NULL && test_live_buffers() == 1);
    __file_close(&second, 0);
    __file_close(&handle, 0);
    CHECK(handle.OpsContext == NULL && test_live_buffers() == 0);
    CHECK(g_creates == g_releases);
    CHECK(g_tokens == g_revokes);
    puts("libc file transfers: staging reuse, growth, busy fallback, chunks, short/error results and cleanup passed");
    return 0;
}

int*
__errno(void)
{
    static int error;
    return &error;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    CHECK(level == OSSYSLOGLEVEL_ERROR || level == OSSYSLOGLEVEL_WARNING);
    g_logs++;
}

oserr_t
OSGetFilePosition(
    _In_  uuid_t        handle,
    _Out_ UInteger64_t* position)
{
    CHECK(false);
    return OS_ENOTSUPPORTED;
}

oserr_t
OSGetFileSize(
    _In_  uuid_t        handle,
    _Out_ UInteger64_t* size)
{
    CHECK(false);
    return OS_ENOTSUPPORTED;
}

oserr_t
OSSetFileSize(
    _In_ uuid_t        handle,
    _In_ UInteger64_t* size)
{
    CHECK(false);
    return OS_ENOTSUPPORTED;
}

oserr_t
OSSeekFile(
    _In_ uuid_t        handle,
    _In_ UInteger64_t* position)
{
    CHECK(false);
    return OS_ENOTSUPPORTED;
}

oserr_t
OSGrantTokenCreate(
    _In_  uuid_t                     id,
    _In_  const GrantTokenOptions_t* options,
    _Out_ GrantToken_t*              token)
{
    struct test_buffer* buffer = test_buffer(id);

    CHECK(g_tokenBuffer == UUID_INVALID);
    CHECK(options->Data.SHM.Offset == 0 && options->Data.SHM.Length == buffer->size);
    CHECK(options->ResourceType == GrantTokenResourceTypeSHM);
    CHECK(options->TargetType == GrantTokenTargetTypeAny && options->TargetGlobalHandleID == UUID_INVALID);
    g_tokens++;
    g_tokenBuffer = id;
    g_scope = options->Scope;
    *token = (GrantToken_t){ .ControlHandleID = 77, .ExportGlobalHandleID = 77, .Options = *options };
    return OS_EOK;
}

oserr_t
OSGrantTokenRevoke(
    _In_ uuid_t id)
{
    CHECK(id == 77 && g_tokens == g_revokes + 1);
    g_revokes++;
    g_tokenBuffer = UUID_INVALID;
    return g_failRevoke ? OS_EBUSY : OS_EOK;
}
