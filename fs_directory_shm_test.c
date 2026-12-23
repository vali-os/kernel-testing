/** Exercise real filesystem readers with an odd offset in the original SHM view. */
#ifndef VALIFS_SOURCE
#define VALIFS_SOURCE "../modules/filesystems/valifs/main.c"
#endif
#include VALIFS_SOURCE
#define __WriteDirectoryEntry __MfsWriteDirectoryEntry
#include "../modules/filesystems/mfs/directory_operations.c"
#undef __WriteDirectoryEntry

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint8_t g_buffer[512];
static int g_next;
static int g_errno;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)level;
    (void)format;
}

errno_t*
__errno(void)
{
    return &g_errno;
}

uint64_t
vafs_object_reader_read(
    _In_ struct VaFsObjectReader* reader,
    _In_ void*                   buffer,
    _In_ uint64_t                length)
{
    (void)reader;
    CHECK(buffer == g_buffer + 17 && length == 128);
    memset(buffer, 0xab, 7);
    return 7;
}

int
vafs_directory_reader_next(
    _In_  struct VaFsDirectoryReader* reader,
    _Out_ struct VaFsEntry*           entry)
{
    (void)reader;
    if (g_next++ != 0) {
        return -1;
    }
    *entry = (struct VaFsEntry){ .Name = "hello", .Type = VaFsEntryType_Directory };
    return 0;
}

void
MFSFromNativeFlags(
    _In_  FileRecord_t*  record,
    _Out_ unsigned int* flags,
    _Out_ unsigned int* permissions)
{
    (void)record;
    *flags = FILE_FLAG_DIRECTORY;
    *permissions = 0;
}

static void
__CheckGuards(
    _In_ size_t offset,
    _In_ size_t length)
{
    size_t i;

    for (i = 0; i < sizeof(g_buffer); i++) {
        if (i < offset || i >= offset + length) {
            CHECK(g_buffer[i] == 0x31);
        }
    }
}

// The request to filed for the size of an image file. Each step can fail.
enum SizeStep {
    SIZE_ANSWERED,
    SIZE_NOT_SENT,
    SIZE_WAIT_FAILS,
    SIZE_CALL_FAILS,
    SIZE_UNREADABLE,
    SIZE_REFUSED
};

static enum SizeStep g_sizeStep;
static int           g_waits;
static int           g_results;
static int           g_abandoned;

uuid_t           OSServiceGetFile(void) { return 3; }
uuid_t           OSProcessCurrentID(void) { return 4; }
gracht_client_t* GetGrachtClient(void) { return NULL; }

int
OsErrToErrNo(
    _In_ oserr_t code)
{
    g_errno = code == OS_EPERMISSIONS ? EACCES : EINVAL;
    return code == OS_EOK ? 0 : -1;
}

int
sys_file_fstat(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    const uuid_t                   processId,
    const uuid_t                   handle)
{
    CHECK(processId == 4 && handle == 9);
    return g_sizeStep == SIZE_NOT_SENT ? -1 : 0;
}

int
gracht_client_await(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    unsigned int                   flags)
{
    CHECK(flags == GRACHT_AWAIT_ASYNC);
    g_waits++;
    return g_sizeStep == SIZE_WAIT_FAILS ? -1 : 0;
}

int
gracht_client_get_status(
    gracht_client_t*               client,
    struct gracht_message_context* context)
{
    return g_sizeStep == SIZE_CALL_FAILS ? GRACHT_MESSAGE_ERROR : GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_abandon(
    gracht_client_t*               client,
    struct gracht_message_context* context)
{
    g_abandoned++;
    return 0;
}

int
sys_file_fstat_result(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    oserr_t*                       result_out,
    struct sys_file_descriptor*    descriptor_out)
{
    g_results++;
    // What gracht leaves behind when it cannot read the answer, or has none.
    *result_out = OS_EOK;
    descriptor_out->size = 4096;
    if (g_sizeStep == SIZE_REFUSED) {
        *result_out = OS_EPERMISSIONS;
    }
    return g_sizeStep == SIZE_UNREADABLE ? -1 : 0;
}

// The size of an image file. No failed request may give a size.
static void
__TestImageSize(void)
{
    struct __ValiFSContext context;
    uint64_t               size;

    memset(&context, 0, sizeof(context));
    context.Storage.StorageType = VFSSTORAGE_TYPE_FILE;
    context.Storage.Storage.File.HandleID = 9;
    context.Storage.SectorStart.QuadPart = 1;

    for (int step = SIZE_ANSWERED; step <= SIZE_REFUSED; step++) {
        g_sizeStep = (enum SizeStep)step;
        g_waits = g_results = g_abandoned = 0;
        g_errno = 0;
        size = 77;
        if (g_sizeStep == SIZE_ANSWERED) {
            CHECK(__ValiFS_GetSize(&context, &size) == 0 && size == 4096 - 512);
            continue;
        }
        CHECK(__ValiFS_GetSize(&context, &size) == -1 && size == 77);
        CHECK(g_errno == (g_sizeStep == SIZE_REFUSED ? EACCES : EINVAL));
        CHECK(g_waits == (g_sizeStep == SIZE_NOT_SENT ? 0 : 1));
        CHECK(g_results == (g_sizeStep >= SIZE_UNREADABLE ? 1 : 0));
        CHECK(g_abandoned == (g_sizeStep == SIZE_WAIT_FAILS || g_sizeStep == SIZE_CALL_FAILS ? 1 : 0));
    }
    puts("ValiFS: a failed request for the size of an image file is an error passed");
}

int
main(void)
{
    struct __ValiFSHandle handle = { .Type = VALIFS_HANDLE_TYPE_FILE };
    struct VFSDirectoryEntry entry;
    struct VaFsEntry source = { .Name = "hello", .Type = VaFsEntryType_Directory };
    FileRecord_t record = { 0 };
    size_t bytes;
    size_t expected = sizeof(entry) + 6;

    memset(g_buffer, 0x31, sizeof(g_buffer));
    CHECK(FsRead(NULL, &handle, 42, g_buffer, 17, 128, &bytes) == OS_EOK);
    CHECK(bytes == 7 && g_buffer[17] == 0xab && g_buffer[23] == 0xab);
    __CheckGuards(17, bytes);

    memset(g_buffer, 0x31, sizeof(g_buffer));
    handle.Type = VALIFS_HANDLE_TYPE_DIR;
    CHECK(FsRead(NULL, &handle, 42, g_buffer, 17, sizeof(g_buffer) - 17, &bytes) == OS_EOK);
    CHECK(bytes == expected);
    memcpy(&entry, g_buffer + 17, sizeof(entry));
    CHECK(entry.NameLength == 6 && entry.Flags == FILE_FLAG_DIRECTORY);
    CHECK(memcmp(g_buffer + 17 + sizeof(entry), "hello", 6) == 0);
    __CheckGuards(17, bytes);

    // An entry that does not fit must leave all bytes untouched, including its
    // header. A zero-byte directory result excludes the caller's initial offset.
    memset(g_buffer, 0x31, sizeof(g_buffer));
    g_next = 0;
    CHECK(FsRead(NULL, &handle, 42, g_buffer, 17, sizeof(entry) + 1, &bytes) == OS_EOK);
    CHECK(bytes == 0);
    __CheckGuards(0, 0);
    CHECK(__WriteDirectoryEntry(g_buffer + 17, 1, &source) == 0);
    __CheckGuards(0, 0);

    memcpy(record.Name, "hello", 6);
    CHECK(__MfsWriteDirectoryEntry(&record, g_buffer + 17, 1) == 0);
    __CheckGuards(0, 0);
    CHECK(__MfsWriteDirectoryEntry(&record, g_buffer + 17, expected) == expected);
    memcpy(&entry, g_buffer + 17, sizeof(entry));
    CHECK(entry.NameLength == 6 && entry.Flags == FILE_FLAG_DIRECTORY);
    CHECK(memcmp(g_buffer + 17 + sizeof(entry), "hello", 6) == 0);
    __CheckGuards(17, expected);
    __TestImageSize();
    puts("Filesystem readers: odd SHM offsets, exact directory counts, unaligned headers and short buffers passed");
    return 0;
}
