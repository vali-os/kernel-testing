// Checks the NVMe storage requests (modules/storage/nvme/request.c, with
// queue.c and prp.c): reads and writes split into pieces by MDTS and by the
// DMA chunk limits, the commands they become, the status mapping, a full
// queue, the completions and their answers, a write protected namespace,
// flushes with and without a volatile write cache, and the end of requests
// in flight at the teardown.
//
// The production sources are compiled into this file. Doubles replace the
// DMA calls, the client's buffer attachment (StorageAttachTransfer, through
// testing/sd_storage_include), the IPC answers and the register writes. The
// model controller takes each command from the submission queue at the
// doorbell. The test decides when a command completes and with which
// status. A successful read copies the sectors of a pattern disk through
// the command's PRP1, PRP2 and PRP list into the memory the mapping names,
// which is the client's buffer, so the PRPs are checked by the data the
// client gets. A successful write copies the memory the PRPs name into the
// model's write disk, which the test compares with the client's buffer.
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef NVME_QUEUE_SOURCE
#define NVME_QUEUE_SOURCE "../modules/storage/nvme/queue.c"
#endif
#ifndef NVME_PRP_SOURCE
#define NVME_PRP_SOURCE "../modules/storage/nvme/prp.c"
#endif
#ifndef NVME_REQUEST_SOURCE
#define NVME_REQUEST_SOURCE "../modules/storage/nvme/request.c"
#endif
#include NVME_QUEUE_SOURCE
#include NVME_PRP_SOURCE
#include NVME_REQUEST_SOURCE

#define TEST_DEVICE_ID     17U
#define TEST_DISK_ID       3U
#define TEST_NAMESPACE_ID  1U
#define TEST_QUEUE_DEPTH   8U
#define TEST_BUFFER_BYTES  (4U * 1024U * 1024U)
#define TEST_MAX_MESSAGES  32
#define TEST_MAX_PIECES    64

/////////////////////////////////////////////////////////////////////////////
// Log.

static char g_log[65536];
static int  g_errors;
static int  g_warnings;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    char    line[512];
    va_list arguments;
    size_t  used = strlen(g_log);

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (getenv("NVME_TEST_VERBOSE") != NULL) {
        fprintf(stderr, "log %u: %s\n", (unsigned int)level, line);
    }
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
    snprintf(g_log + used, sizeof(g_log) - used, "%s\n", line);
}

static bool
__Logged(
    _In_ const char* text)
{
    return strstr(g_log, text) != NULL;
}

static uint64_t g_nowUs = 5000000;

uint64_t
DDKGetTimeUs(
    _In_ enum OSTimeSource source)
{
    assert(source == OSTimeSource_MONOTONIC);
    return g_nowUs;
}

/////////////////////////////////////////////////////////////////////////////
// The client's buffer and the IPC answers. A message carries its test ID,
// and the attachment of a request takes the same ID.

static _Alignas(4096) uint8_t g_clientBuffer[TEST_BUFFER_BYTES];
static size_t g_attachOffset;
static oserr_t g_attachStatus;
static bool   g_attached[TEST_MAX_MESSAGES];
static int    g_answers[TEST_MAX_MESSAGES];
static oserr_t g_answerStatus[TEST_MAX_MESSAGES];
static size_t g_answerSectors[TEST_MAX_MESSAGES];
static int    g_liveMappings;
static struct gracht_message* g_messages[TEST_MAX_MESSAGES];
static int    g_lastMessageId;

static int     g_flushAnswers[TEST_MAX_MESSAGES];
static oserr_t g_flushStatus[TEST_MAX_MESSAGES];

static struct gracht_message*
__Message(
    _In_ int id)
{
    struct gracht_message* message;

    assert(id > 0 && id < TEST_MAX_MESSAGES);
    free(g_messages[id]);
    message = calloc(1, sizeof(struct gracht_message) + sizeof(int));
    assert(message != NULL);
    message->size = sizeof(int);
    memcpy(message->payload, &id, sizeof(id));
    g_messages[id] = message;
    g_lastMessageId = id;
    return message;
}

static int
__MessageId(
    _In_ struct gracht_message* message)
{
    int id;

    assert(message->size == sizeof(int));
    memcpy(&id, message->payload, sizeof(id));
    assert(id > 0 && id < TEST_MAX_MESSAGES);
    return id;
}

oserr_t
StorageAttachTransfer(
    _In_  const struct sys_shm_transfer* description,
    _In_  size_t                         sectorSize,
    _In_  size_t                         count,
    _In_  bool                           write,
    _Out_ OSHandle_t*                    buffer,
    _Out_ size_t*                        offsetOut)
{
    assert(description == (const struct sys_shm_transfer*)&g_attachOffset);
    assert(sectorSize != 0 && count != 0);
    assert(g_attachOffset + count * sectorSize <= TEST_BUFFER_BYTES);
    if (g_attachStatus != OS_EOK) {
        return g_attachStatus;
    }
    assert(!g_attached[g_lastMessageId]);
    g_attached[g_lastMessageId] = true;
    buffer->ID = (uuid_t)g_lastMessageId;
    buffer->Payload = g_clientBuffer;
    *offsetOut = g_attachOffset;
    return OS_EOK;
}

oserr_t
SHMRelease(
    _InOut_ OSHandle_t* handle)
{
    assert(handle->ID > 0 && handle->ID < TEST_MAX_MESSAGES && g_attached[handle->ID]);
    g_attached[handle->ID] = false;
    handle->ID = UUID_INVALID;
    return OS_EOK;
}

void
gracht_server_defer_message(
    struct gracht_message* in,
    struct gracht_message* out)
{
    memcpy(out, in, sizeof(struct gracht_message) + in->size);
}

int
ctt_storage_transfer_response(
    struct gracht_message* message,
    oserr_t                result,
    size_t                 sectorsTransferred)
{
    int id = __MessageId(message);

    // One answer per request, given once the buffer is back with the client,
    // unless the controller keeps it (NvmeRequestFailKept).
    assert(g_answers[id] == 0);
    if (result != OS_EDEVFAULT || !__Logged("its buffer is kept")) {
        assert(!g_attached[id]);
    }
    g_answers[id]++;
    g_answerStatus[id] = result;
    g_answerSectors[id] = sectorsTransferred;
    return 0;
}

int
ctt_storage_flush_response(
    struct gracht_message* message,
    oserr_t                result)
{
    int id = __MessageId(message);

    // One answer per flush. A flush has no buffer.
    assert(g_flushAnswers[id] == 0 && g_answers[id] == 0 && !g_attached[id]);
    g_flushAnswers[id]++;
    g_flushStatus[id] = result;
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// DMA. A mapping maps the client's buffer directly: its device addresses are
// the host addresses of the bytes. g_segmentShape picks how the bytes are
// split into segments.

enum __SegmentShape {
    // One segment for the whole piece.
    __ShapeOne,
    // One segment per page, as scattered SHM pages give.
    __ShapePages,
    // An inner segment that starts inside a page, which PRPs cannot describe.
    __ShapeBroken
};

struct DMAContext {
    int Unused;
};
struct DMAMapping {
    int               Piece;
    uint8_t*          Bytes;
    size_t            Length;
    bool              Active;
    size_t            ActiveLength;
    uint32_t          SegmentCount;
    struct DMASegment Segments[160];
};
struct DMABuffer {
    void*             Data;
    struct DMASegment Segment;
};

static struct DMAContext   g_context;
static enum __SegmentShape g_segmentShape;
// When set, a mapping uses BounceLength as if the pages had to be copied.
static bool                g_bounce;
static oserr_t             g_mapStatus;
static oserr_t             g_beginStatus;
static oserr_t             g_unmapStatus;
static size_t              g_mapShortBytes;

// Every piece that was mapped, in order.
struct __Piece {
    enum DMADirection Direction;
    size_t Offset;
    size_t Length;
    size_t DirectLimit;
    size_t BounceLimit;
    size_t Block;
    size_t Ended;
    bool   EndCalled;
};
static struct __Piece g_pieces[TEST_MAX_PIECES];
static int            g_pieceCount;

oserr_t
DMAMapSHMChunk(
    _In_    struct DMAContext*               context,
    _In_    const OSHandle_t*                buffer,
    _In_    size_t                           offset,
    _In_    size_t                           length,
    _In_    enum DMADirection                direction,
    _In_    const struct DMAMapRequirements* requirements,
    _In_    const struct DMAChunkLimits*     limits,
    _InOut_ struct DMAMapping**              mappingOut,
    _Out_   size_t*                          mappedLengthOut)
{
    struct DMAMapping* mapping;
    size_t             mapped;
    size_t             position = 0;

    assert(context == &g_context && buffer->Payload == g_clientBuffer && *mappingOut == NULL);
    assert(requirements != NULL && requirements->AddressAlignment == 4);
    assert(length != 0 && length % limits->BlockLength == 0);
    if (g_mapStatus != OS_EOK) {
        return g_mapStatus;
    }

    mapped = length < (g_bounce ? limits->BounceLength : limits->DirectLength) ? length :
        (g_bounce ? limits->BounceLength : limits->DirectLength);
    if (g_mapShortBytes != 0 && mapped > g_mapShortBytes) {
        mapped = g_mapShortBytes;
    }

    mapping = calloc(1, sizeof(*mapping));
    assert(mapping != NULL);
    mapping->Piece = g_pieceCount;
    mapping->Bytes = g_clientBuffer + offset;
    mapping->Length = mapped;
    while (position < mapped) {
        uint64_t address = (uint64_t)(uintptr_t)(mapping->Bytes + position);
        size_t   part = mapped - position;

        if (g_segmentShape == __ShapePages) {
            size_t toPage = NVME_PAGE_SIZE - (size_t)(address % NVME_PAGE_SIZE);
            part = part < toPage ? part : toPage;
        }
        if (g_segmentShape == __ShapeBroken && position == 0 && mapped > 1024) {
            part = 1024;
        }
        assert(mapping->SegmentCount < 160);
        mapping->Segments[mapping->SegmentCount++] = (struct DMASegment) { address, part };
        position += part;
    }

    assert(g_pieceCount < TEST_MAX_PIECES);
    g_pieces[g_pieceCount++] = (struct __Piece) {
        direction, offset, mapped, limits->DirectLength, limits->BounceLength, limits->BlockLength, 0, false
    };
    g_liveMappings++;
    *mappingOut = mapping;
    *mappedLengthOut = mapped;
    return OS_EOK;
}

const struct DMASegment*
DMAMappingSegments(
    _In_  const struct DMAMapping* mapping,
    _Out_ uint32_t*                countOut)
{
    *countOut = mapping->SegmentCount;
    return mapping->Segments;
}

oserr_t
DMABeginTransfer(
    _In_ struct DMAMapping*   mapping,
    _In_ size_t               offset,
    _In_ size_t               length,
    _In_ enum SHMWaitMode     mode,
    _In_ const OSTimestamp_t* deadline)
{
    assert(!mapping->Active && offset == 0 && length == mapping->Length && mode == SHMWaitNonBlocking);
    if (g_beginStatus != OS_EOK) {
        return g_beginStatus;
    }
    mapping->Active = true;
    mapping->ActiveLength = length;
    return OS_EOK;
}

oserr_t
DMAEndTransfer(
    _In_ struct DMAMapping* mapping,
    _In_ size_t             completedLength)
{
    assert(mapping->Active && completedLength <= mapping->ActiveLength);
    mapping->Active = false;
    assert(!g_pieces[mapping->Piece].EndCalled);
    g_pieces[mapping->Piece].EndCalled = true;
    g_pieces[mapping->Piece].Ended = completedLength;
    return OS_EOK;
}

oserr_t
DMAUnmap(
    _InOut_ struct DMAMapping** mapping)
{
    assert(*mapping != NULL && !(*mapping)->Active);
    if (g_unmapStatus != OS_EOK) {
        return g_unmapStatus;
    }
    free(*mapping);
    *mapping = NULL;
    g_liveMappings--;
    return OS_EOK;
}

void*
DMABufferData(
    _In_ const struct DMABuffer* buffer)
{
    return buffer->Data;
}

const struct DMASegment*
DMABufferSegments(
    _In_  const struct DMABuffer* buffer,
    _Out_ uint32_t*               countOut)
{
    *countOut = 1;
    return &buffer->Segment;
}

/////////////////////////////////////////////////////////////////////////////
// The model controller and its pattern disk.

static NvmeController_t g_controller;

// The worker's wake-ups. A command that becomes the only one in flight wakes
// the worker, so it checks the deadline (worker.c, nvme_recovery_test.c).
static int g_workerWakes;

void
usched_cnd_notify_all(
    _In_ struct usched_cnd* condition)
{
    assert(condition == &g_controller.WorkerCondition);
    g_workerWakes++;
}
static BusDevice_t      g_device;
static NvmeNamespace_t  g_namespace;

// The namespace each finished request handed back. namespace.c frees a
// removed namespace there (nvme_namespace_test.c checks that).
static int g_namespaceReleases;

void
NvmeNamespaceRelease(
    _In_ NvmeController_t* controller,
    _In_ NvmeNamespace_t*  ns)
{
    assert(controller == &g_controller && ns == &g_namespace);
    g_namespaceReleases++;
}
static _Alignas(4096) NvmeCommand_t    g_submissions[TEST_QUEUE_DEPTH];
static _Alignas(4096) NvmeCompletion_t g_completions[TEST_QUEUE_DEPTH];
static _Alignas(4096) uint8_t          g_prpArea[NVME_IO_QUEUE_DEPTH_MAXIMUM * NVME_PRP_LIST_SIZE];
static struct DMABuffer g_prpBuffer;

// Commands the model has taken from the submission queue and not completed.
static NvmeCommand_t g_fetched[TEST_QUEUE_DEPTH * 4];
static int           g_fetchedCount;
static uint16_t      g_modelHead;
static uint16_t      g_modelTail;
static uint16_t      g_modelPhase;
static uint32_t      g_completionDoorbell;
static int           g_completionDoorbellWrites;
// When set, completions report the submission head the model had before it
// took any command, as a controller that is slow to report it.
static bool          g_staleHead;

// The byte at byte offset position of the disk.
static uint8_t
__DiskByte(
    _In_ uint64_t position)
{
    return (uint8_t)((position * 131U) ^ (position >> 9) ^ 0x5A);
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    assert(ioSpace == &g_controller.Registers && length == sizeof(uint32_t));
    if (offset == g_controller.IoQueue.CompletionDoorbell) {
        g_completionDoorbell = (uint32_t)value;
        g_completionDoorbellWrites++;
        return OS_EOK;
    }
    assert(offset == g_controller.IoQueue.SubmissionDoorbell && value < TEST_QUEUE_DEPTH);
    while (g_modelHead != value) {
        g_fetched[g_fetchedCount++] = g_submissions[g_modelHead];
        g_modelHead = (uint16_t)((g_modelHead + 1U) % TEST_QUEUE_DEPTH);
    }
    return OS_EOK;
}

// The model's write disk: what successful writes stored, from byte 0 on.
#define TEST_WRITE_DISK_BYTES (8U * 1024U * 1024U)
static uint8_t g_writeDisk[TEST_WRITE_DISK_BYTES];
static int     g_flushCommands;

// Moves length bytes between the disk at byte position and the memory the
// PRPs of command describe, page by page. A read fills the memory from the
// pattern disk, a write stores the memory in the write disk.
static void
__ModelMove(
    _In_ const NvmeCommand_t* command,
    _In_ uint64_t             position,
    _In_ size_t               length)
{
    uint64_t  address = command->Prp1;
    size_t    done = 0;
    size_t    page = 1;
    uint64_t* list = NULL;
    size_t    pages = ((command->Prp1 % NVME_PAGE_SIZE) + length + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;

    assert(address % 4 == 0);
    if (pages > 2) {
        assert(command->Prp2 % 8 == 0);
        list = (uint64_t*)(uintptr_t)command->Prp2;
    }
    while (done < length) {
        size_t part = NVME_PAGE_SIZE - (size_t)(address % NVME_PAGE_SIZE);
        if (part > length - done) {
            part = length - done;
        }
        if (command->Opcode == NVME_IO_WRITE) {
            assert(position + done + part <= TEST_WRITE_DISK_BYTES);
            memcpy(&g_writeDisk[position + done], (const void*)(uintptr_t)address, part);
        } else {
            for (size_t i = 0; i < part; i++) {
                ((uint8_t*)(uintptr_t)address)[i] = __DiskByte(position + done + i);
            }
        }
        done += part;
        if (done == length) {
            break;
        }
        if (list == NULL) {
            assert(page == 1);
            address = command->Prp2;
        } else {
            address = list[page - 1];
        }
        assert(address % NVME_PAGE_SIZE == 0);
        page++;
    }
}

// Completes the fetched command with this CID: a read or a write with
// status 0 moves its data first. A Flush must carry the namespace and no
// data. The entry goes to the completion queue with the phase.
static void
__Complete(
    _In_ uint16_t commandId,
    _In_ uint16_t statusType,
    _In_ uint16_t statusCode)
{
    NvmeCompletion_t* entry = &g_completions[g_modelTail];
    int               index;

    for (index = 0; index < g_fetchedCount; index++) {
        if (g_fetched[index].CommandId == commandId) {
            break;
        }
    }
    assert(index < g_fetchedCount);
    if (g_fetched[index].Opcode == NVME_IO_FLUSH) {
        const NvmeCommand_t* command = &g_fetched[index];

        assert(command->NamespaceId == TEST_NAMESPACE_ID && command->Prp1 == 0 && command->Prp2 == 0);
        assert(command->Cdw10 == 0 && command->Cdw11 == 0 && command->Cdw12 == 0);
        g_flushCommands++;
    } else if (statusType == 0 && statusCode == 0) {
        const NvmeCommand_t* command = &g_fetched[index];
        uint64_t firstSector = ((uint64_t)command->Cdw11 << 32) | command->Cdw10;
        size_t   bytes = ((size_t)(command->Cdw12 & 0xFFFFU) + 1U) * g_namespace.Descriptor.SectorSize;

        assert(command->Opcode == NVME_IO_READ || command->Opcode == NVME_IO_WRITE);
        __ModelMove(command, firstSector * g_namespace.Descriptor.SectorSize, bytes);
    }
    memmove(&g_fetched[index], &g_fetched[index + 1], (size_t)(g_fetchedCount - index - 1) * sizeof(g_fetched[0]));
    g_fetchedCount--;

    entry->Result = 0;
    entry->SubmissionHead = g_staleHead ? 0 : g_modelHead;
    entry->SubmissionQueueId = NVME_IO_QUEUE_ID;
    entry->CommandId = commandId;
    entry->Status = (uint16_t)((statusType << 9) | (statusCode << 1) | g_modelPhase);
    g_modelTail = (uint16_t)((g_modelTail + 1U) % TEST_QUEUE_DEPTH);
    if (g_modelTail == 0) {
        g_modelPhase ^= 1U;
    }
}

// The interrupt event.
static void
__Event(void)
{
    NvmeRequestHandleCompletions(&g_controller);
}

// Completes the oldest fetched command, as long as there is one.
static void
__CompleteAll(void)
{
    while (g_fetchedCount > 0) {
        __Complete(g_fetched[0].CommandId, 0, 0);
        __Event();
    }
}

/////////////////////////////////////////////////////////////////////////////
// Setup and helpers.

static void
__Reset(
    _In_ uint32_t sectorSize,
    _In_ uint8_t  mdts)
{
    for (int i = 0; i < TEST_MAX_MESSAGES; i++) {
        free(g_messages[i]);
        g_messages[i] = NULL;
    }
    memset(g_attached, 0, sizeof(g_attached));
    memset(g_answers, 0, sizeof(g_answers));
    memset(g_answerStatus, 0, sizeof(g_answerStatus));
    memset(g_answerSectors, 0, sizeof(g_answerSectors));
    memset(g_flushAnswers, 0, sizeof(g_flushAnswers));
    memset(g_flushStatus, 0, sizeof(g_flushStatus));
    memset(g_writeDisk, 0, sizeof(g_writeDisk));
    g_flushCommands = 0;
    g_workerWakes = 0;
    g_namespaceReleases = 0;
    memset(g_pieces, 0, sizeof(g_pieces));
    memset(g_submissions, 0, sizeof(g_submissions));
    memset(g_completions, 0, sizeof(g_completions));
    memset(g_clientBuffer, 0, sizeof(g_clientBuffer));
    g_pieceCount = 0;
    g_liveMappings = 0;
    g_attachOffset = 0;
    g_attachStatus = OS_EOK;
    g_segmentShape = __ShapeOne;
    g_bounce = false;
    g_mapStatus = OS_EOK;
    g_beginStatus = OS_EOK;
    g_unmapStatus = OS_EOK;
    g_mapShortBytes = 0;
    g_fetchedCount = 0;
    g_modelHead = 0;
    g_modelTail = 0;
    g_modelPhase = 1;
    g_completionDoorbell = UINT32_MAX;
    g_completionDoorbellWrites = 0;
    g_staleHead = false;
    g_log[0] = '\0';
    g_errors = 0;
    g_warnings = 0;

    memset(&g_device, 0, sizeof(g_device));
    g_device.Base.Id = TEST_DEVICE_ID;
    memset(&g_controller, 0, sizeof(g_controller));
    g_controller.Device = &g_device;
    g_controller.State = NvmeControllerReady;
    g_controller.DmaContext = &g_context;
    g_controller.Identity.MaximumTransferSize = mdts;
    g_controller.Identity.VolatileWriteCache = NVME_VWC_PRESENT;
    NvmeQueueInitialize(&g_controller.IoQueue, NVME_IO_QUEUE_ID, TEST_QUEUE_DEPTH, 4, g_submissions, g_completions);
    g_controller.SlotCount = TEST_QUEUE_DEPTH - 1U;
    g_prpBuffer.Data = g_prpArea;
    g_prpBuffer.Segment = (struct DMASegment) { (uint64_t)(uintptr_t)g_prpArea, sizeof(g_prpArea) };
    g_controller.PrpListMemory = &g_prpBuffer;
    NvmeRequestSetLimits(&g_controller);

    memset(&g_namespace, 0, sizeof(g_namespace));
    g_namespace.Id = TEST_NAMESPACE_ID;
    g_namespace.Descriptor.DeviceID = TEST_DISK_ID;
    g_namespace.Descriptor.SectorSize = sectorSize;
    g_namespace.Descriptor.SectorCount = 1ULL << 36;
    g_namespace.Descriptor.Flags = STORAGE_STATIC;
}

// Starts a read of count sectors at firstSector for message id.
static oserr_t
__Read(
    _In_ int      id,
    _In_ uint64_t firstSector,
    _In_ size_t   count)
{
    struct gracht_message* message = __Message(id);

    return NvmeRequestTransfer(&g_controller, &g_namespace, message, false, firstSector, count,
        (const struct sys_shm_transfer*)&g_attachOffset);
}

// Starts a write of count sectors at firstSector for message id. The client's
// buffer gets a pattern of its own first.
static oserr_t
__Write(
    _In_ int      id,
    _In_ uint64_t firstSector,
    _In_ size_t   count)
{
    struct gracht_message* message = __Message(id);
    size_t                 bytes = count * g_namespace.Descriptor.SectorSize;

    for (size_t i = 0; i < bytes && g_attachOffset + i < TEST_BUFFER_BYTES; i++) {
        g_clientBuffer[g_attachOffset + i] = (uint8_t)((i * 7U) ^ (i >> 10) ^ (uint8_t)id);
    }
    return NvmeRequestTransfer(&g_controller, &g_namespace, message, true, firstSector, count,
        (const struct sys_shm_transfer*)&g_attachOffset);
}

// The write disk holds the client's buffer from firstSector on.
static void
__ExpectWritten(
    _In_ uint64_t firstSector,
    _In_ size_t   count)
{
    size_t sectorSize = g_namespace.Descriptor.SectorSize;

    if (memcmp(&g_writeDisk[firstSector * sectorSize], &g_clientBuffer[g_attachOffset], count * sectorSize) != 0) {
        printf("the write at sector %llu did not reach the disk\n", (unsigned long long)firstSector);
        fflush(stdout);
        abort();
    }
}

static void
__ExpectFlushAnswer(
    _In_ int     id,
    _In_ oserr_t status)
{
    if (g_flushAnswers[id] != 1 || g_flushStatus[id] != status) {
        printf("flush %d: %d answers, status %u, expected %u\n", id, g_flushAnswers[id], g_flushStatus[id], status);
        fflush(stdout);
        abort();
    }
}

// The client's buffer holds the disk's sectors from firstSector on, from
// byte offset on.
static void
__ExpectDataAt(
    _In_ size_t   offset,
    _In_ uint64_t firstSector,
    _In_ size_t   count)
{
    size_t   sectorSize = g_namespace.Descriptor.SectorSize;
    uint64_t position = firstSector * sectorSize;

    for (size_t i = 0; i < count * sectorSize; i++) {
        if (g_clientBuffer[offset + i] != __DiskByte(position + i)) {
            printf("byte %zu of the read from sector %llu is wrong\n", i, (unsigned long long)firstSector);
            fflush(stdout);
            abort();
        }
    }
}

static void
__ExpectData(
    _In_ uint64_t firstSector,
    _In_ size_t   count)
{
    __ExpectDataAt(g_attachOffset, firstSector, count);
}

static void
__ExpectAnswer(
    _In_ int     id,
    _In_ oserr_t status,
    _In_ size_t  sectors)
{
    if (g_answers[id] != 1 || g_answerStatus[id] != status || g_answerSectors[id] != sectors) {
        printf("request %d: %d answers, status %u, %zu sectors; expected status %u, %zu sectors\n", id,
               g_answers[id], g_answerStatus[id], g_answerSectors[id], status, sectors);
        fflush(stdout);
        abort();
    }
}

static int
__BusySlots(void)
{
    int busy = 0;

    for (int i = 0; i < NVME_IO_QUEUE_DEPTH_MAXIMUM; i++) {
        if (g_controller.Slots[i].State != NvmeSlotFree) {
            busy++;
        }
    }
    return busy;
}

/////////////////////////////////////////////////////////////////////////////
// Cases.

static void
__TestLimits(void)
{
    // MDTS counts 4 KiB pages as a power of two, 0 is no limit.
    __Reset(512, 0);
    assert(g_controller.DirectLength == 512 * 1024 && g_controller.BounceLength == 128 * 1024);
    __Reset(512, 7);
    assert(g_controller.DirectLength == 512 * 1024 && g_controller.BounceLength == 128 * 1024);
    __Reset(512, 5);
    assert(g_controller.DirectLength == 128 * 1024 && g_controller.BounceLength == 128 * 1024);
    __Reset(512, 2);
    assert(g_controller.DirectLength == 16 * 1024 && g_controller.BounceLength == 16 * 1024);
    __Reset(512, 30);
    assert(g_controller.DirectLength == 512 * 1024 && g_controller.BounceLength == 128 * 1024);
    puts("NVMe request: piece limits from MDTS passed");
}

static void
__TestRead(void)
{
    const NvmeCommand_t* command;

    // One sector at an LBA above 4 GiB sectors: one command, CDW11 holds the
    // high word, CDW12 the count minus one, and the CID is the slot.
    __Reset(512, 7);
    assert(__Read(1, 0x123456789ULL, 1) == OS_EOK);
    assert(g_answers[1] == 0 && g_fetchedCount == 1 && g_pieceCount == 1 && g_liveMappings == 1);
    command = &g_fetched[0];
    assert(command->Opcode == NVME_IO_READ && command->NamespaceId == TEST_NAMESPACE_ID);
    assert(command->Cdw10 == 0x23456789U && command->Cdw11 == 0x1U && command->Cdw12 == 0);
    assert(command->CommandId == 0 && command->Prp2 == 0 && g_workerWakes == 1);
    assert(g_controller.Slots[0].DeadlineUs == g_nowUs + NVME_IO_TIMEOUT_US);
    assert(g_pieces[0].Block == 512 && g_pieces[0].Length == 512);
    __CompleteAll();
    __ExpectAnswer(1, OS_EOK, 1);
    __ExpectData(0x123456789ULL, 1);
    assert(g_pieces[0].EndCalled && g_pieces[0].Ended == 512);
    assert(g_liveMappings == 0 && !g_attached[1] && __BusySlots() == 0);
    assert(g_completionDoorbell == 1 && g_completionDoorbellWrites == 1 && g_namespaceReleases == 1);
    assert(g_errors == 0 && g_warnings == 0);

    // 1 MiB from a buffer offset of 0x200, scattered pages, MDTS 7: two
    // pieces of 512 KiB, each with PRP1 in its first page and a list.
    __Reset(512, 7);
    g_attachOffset = 0x200;
    g_segmentShape = __ShapePages;
    assert(__Read(2, 1000, 2048) == OS_EOK);
    assert(g_pieceCount == 1 && g_pieces[0].Offset == 0x200 && g_pieces[0].Length == 512 * 1024);
    assert(g_pieces[0].DirectLimit == 512 * 1024 && g_pieces[0].BounceLimit == 128 * 1024);
    command = &g_fetched[0];
    assert(command->Cdw12 == 1023 && command->Prp2 == (uint64_t)(uintptr_t)g_prpArea);
    __CompleteAll();
    assert(g_pieceCount == 2 && g_pieces[1].Offset == 0x200 + 512 * 1024);
    __ExpectAnswer(2, OS_EOK, 2048);
    __ExpectData(1000, 2048);
    assert(g_liveMappings == 0 && __BusySlots() == 0);

    // The same read where the pages may need a bounce buffer: pieces of
    // 128 KiB.
    __Reset(512, 7);
    g_bounce = true;
    assert(__Read(3, 0, 2048) == OS_EOK);
    __CompleteAll();
    assert(g_pieceCount == 8);
    for (int i = 0; i < 8; i++) {
        assert(g_pieces[i].Length == 128 * 1024 && g_pieces[i].Offset == (size_t)i * 128 * 1024);
    }
    __ExpectAnswer(3, OS_EOK, 2048);
    __ExpectData(0, 2048);

    // MDTS 2 limits a piece to 16 KiB, also for direct pages.
    __Reset(512, 2);
    assert(__Read(4, 7, 64) == OS_EOK);
    __CompleteAll();
    assert(g_pieceCount == 2 && g_pieces[0].Length == 16 * 1024);
    __ExpectAnswer(4, OS_EOK, 64);
    __ExpectData(7, 64);

    // A mapping shorter than allowed is followed by the next piece.
    __Reset(512, 7);
    g_mapShortBytes = 3 * 512;
    assert(__Read(5, 0, 8) == OS_EOK);
    __CompleteAll();
    assert(g_pieceCount == 3 && g_pieces[2].Length == 2 * 512);
    __ExpectAnswer(5, OS_EOK, 8);
    __ExpectData(0, 8);

    // 4096-byte sectors: the block length is the sector size.
    __Reset(4096, 7);
    g_attachOffset = 0x1000;
    assert(__Read(6, 33, 200) == OS_EOK);
    assert(g_pieces[0].Block == 4096 && g_fetched[0].Cdw12 == 127);
    __CompleteAll();
    assert(g_pieceCount == 2 && g_pieces[1].Length == 72 * 4096);
    __ExpectAnswer(6, OS_EOK, 200);
    __ExpectData(33, 200);
    assert(g_errors == 0 && g_warnings == 0);

    // Two reads with PRP lists at the same time: each command has its own
    // list, so the first one still reads into its own buffer.
    __Reset(512, 7);
    assert(__Read(7, 0, 128) == OS_EOK);
    g_attachOffset = 256 * 1024;
    assert(__Read(8, 4096, 128) == OS_EOK);
    assert(g_fetchedCount == 2 && g_fetched[0].Prp2 != g_fetched[1].Prp2);
    __CompleteAll();
    __ExpectAnswer(7, OS_EOK, 128);
    __ExpectAnswer(8, OS_EOK, 128);
    __ExpectDataAt(0, 0, 128);
    __ExpectDataAt(256 * 1024, 4096, 128);
    puts("NVMe request: one sector, 1 MiB in pieces of 512 and 128 KiB, MDTS, a short mapping and 4096-byte "
         "sectors passed");
}

static void
__TestStatus(void)
{
    // The table in "Errors, timeouts and recovery".
    assert(NvmeRequestStatusToError(0x0001) == OS_EOK);
    assert(NvmeRequestStatusToError(0x02 << 1) == OS_EINVALPARAMS);
    assert(NvmeRequestStatusToError(0x80 << 1) == OS_EINVALPARAMS);
    assert(NvmeRequestStatusToError(0x07 << 1) == OS_ECANCELLED);
    assert(NvmeRequestStatusToError(0x82 << 1) == OS_EBUSY);
    assert(NvmeRequestStatusToError(0x0B << 1) == OS_ENOENT);
    assert(NvmeRequestStatusToError((2 << 9) | (0x81 << 1)) == OS_EDEVFAULT);
    assert(NvmeRequestStatusToError((2 << 9) | (0x00 << 1)) == OS_EDEVFAULT);
    assert(NvmeRequestStatusToError((1 << 9) | (0x02 << 1)) == OS_EDEVFAULT);
    assert(NvmeRequestStatusToError(0x06 << 1) == OS_EDEVFAULT);

    // The second piece fails: the answer carries the sectors of the first,
    // and no byte of the failed piece is copied back.
    __Reset(512, 2);
    assert(__Read(1, 0, 64) == OS_EOK);
    __Complete(g_fetched[0].CommandId, 0, 0);
    __Event();
    __Complete(g_fetched[0].CommandId, 0, NVME_STATUS_LBA_OUT_OF_RANGE);
    __Event();
    __ExpectAnswer(1, OS_EINVALPARAMS, 32);
    assert(g_pieces[1].EndCalled && g_pieces[1].Ended == 0);
    assert(g_liveMappings == 0 && !g_attached[1] && __BusySlots() == 0);
    assert(__Logged("status type 0, code 0x80, do not retry 0"));

    // A media error with DNR.
    __Reset(512, 7);
    assert(__Read(2, 0, 8) == OS_EOK);
    __Complete(g_fetched[0].CommandId, 2, 0x81);
    g_completions[(g_modelTail + TEST_QUEUE_DEPTH - 1) % TEST_QUEUE_DEPTH].Status |= 0x8000;
    __Event();
    __ExpectAnswer(2, OS_EDEVFAULT, 0);
    assert(__Logged("status type 2, code 0x81, do not retry 1"));
    puts("NVMe request: status mapping, a failed second piece and a media error passed");
}

static void
__TestRefused(void)
{
    // A write to a write protected namespace is refused and logged, and
    // nothing is attached. A read still works.
    __Reset(512, 7);
    g_namespace.Descriptor.Flags |= STORAGE_READONLY;
    assert(__Write(1, 0, 1) == OS_EPERMISSIONS);
    assert(g_warnings == 1 && __Logged("a write to disk 3 is refused, as namespace 1 is write protected"));
    assert(g_pieceCount == 0 && !g_attached[1] && g_answers[1] == 0 && g_fetchedCount == 0);
    assert(__Read(9, 0, 1) == OS_EOK);
    __CompleteAll();
    __ExpectAnswer(9, OS_EOK, 1);

    // Range checks: no sectors, past the end, and a sector count whose byte
    // length does not fit in 32 bits.
    assert(__Read(2, 0, 0) == OS_EINVALPARAMS);
    assert(__Read(2, g_namespace.Descriptor.SectorCount - 1, 2) == OS_EINVALPARAMS);
    assert(__Read(2, g_namespace.Descriptor.SectorCount, 1) == OS_EINVALPARAMS);
    assert(__Read(2, 0, (UINT32_MAX / 512) + 1) == OS_EINVALPARAMS);
    assert(__Read(2, g_namespace.Descriptor.SectorCount - 1, 1) == OS_EOK);
    __CompleteAll();
    __ExpectAnswer(2, OS_EOK, 1);

    // A failed attachment, a short device pool, a busy buffer and a shape
    // PRPs cannot describe: the error goes to the caller, the message is not
    // deferred, and the slot and the buffer are free again.
    __Reset(512, 7);
    g_attachStatus = OS_EPERMISSIONS;
    assert(__Read(3, 0, 8) == OS_EPERMISSIONS);
    g_attachStatus = OS_EOK;
    g_mapStatus = OS_EOOM;
    assert(__Read(4, 0, 8) == OS_EBUSY && !g_attached[4]);
    g_mapStatus = OS_EBUFFER;
    assert(__Read(5, 0, 8) == OS_EBUSY && !g_attached[5]);
    g_mapStatus = OS_EOK;
    g_beginStatus = OS_EBUSY;
    assert(__Read(6, 0, 8) == OS_EBUSY && !g_attached[6] && g_liveMappings == 0);
    g_beginStatus = OS_EOK;
    g_segmentShape = __ShapeBroken;
    g_attachOffset = 0x200;
    assert(__Read(7, 0, 16) == OS_ENOTSUPPORTED && !g_attached[7] && g_liveMappings == 0);
    assert(__Logged("cannot be described with PRPs"));
    assert(g_fetchedCount == 0 && __BusySlots() == 0);
    for (int id = 3; id <= 7; id++) {
        assert(g_answers[id] == 0);
    }
    puts("NVMe request: a write protected namespace, range checks, attach, pool, busy buffer and PRP failures "
         "passed");
}

static void
__TestFullQueue(void)
{
    int id;

    // Every slot busy: the next request is refused with OS_EBUSY.
    __Reset(512, 7);
    for (id = 1; id <= (int)TEST_QUEUE_DEPTH - 1; id++) {
        assert(__Read(id, (uint64_t)id * 8, 8) == OS_EOK);
    }
    assert(__BusySlots() == (int)TEST_QUEUE_DEPTH - 1 && g_fetchedCount == (int)TEST_QUEUE_DEPTH - 1);
    assert(__Read(id, 0, 8) == OS_EBUSY && !g_attached[id] && g_answers[id] == 0);

    // The completions free the slots. Each request is answered once with its
    // own data, also out of order.
    __Complete(3, 0, 0);
    __Complete(0, 0, 0);
    __Event();
    __ExpectAnswer(4, OS_EOK, 8);
    __ExpectAnswer(1, OS_EOK, 8);
    __CompleteAll();
    for (id = 1; id <= (int)TEST_QUEUE_DEPTH - 1; id++) {
        __ExpectAnswer(id, OS_EOK, 8);
    }
    assert(__BusySlots() == 0 && g_liveMappings == 0);

    // A free slot, but the controller has not reported that it took the
    // commands: the submission queue still counts as full.
    __Reset(512, 7);
    g_staleHead = true;
    for (id = 1; id <= (int)TEST_QUEUE_DEPTH - 1; id++) {
        assert(__Read(id, 0, 1) == OS_EOK);
    }
    __Complete(0, 0, 0);
    __Event();
    __ExpectAnswer(1, OS_EOK, 1);
    assert(__Read(10, 0, 1) == OS_EBUSY && !g_attached[10] && g_liveMappings == (int)TEST_QUEUE_DEPTH - 2);
    assert(__Logged("the I/O submission queue is full"));
    assert(g_controller.Slots[0].State == NvmeSlotFree && g_controller.Slots[0].Request == NULL);
    assert(__BusySlots() == (int)TEST_QUEUE_DEPTH - 2);
    assert(NvmeRequestEndAll(&g_controller, OS_ECANCELLED) == OS_EOK && g_liveMappings == 0);

    // A completion for a CID that no command waits for is logged and left
    // alone.
    __Reset(512, 7);
    assert(__Read(1, 0, 1) == OS_EOK);
    g_completions[0] = (NvmeCompletion_t) { 0, 0, 1, NVME_IO_QUEUE_ID, 5, 0x1 };
    g_modelTail = 1;
    __Event();
    assert(__Logged("I/O completion for CID 0x5, which no command waits for") && g_answers[1] == 0);
    __Complete(0, 0, 0);
    __Event();
    __ExpectAnswer(1, OS_EOK, 1);
    puts("NVMe request: all slots busy, out of order completions, a full submission queue and a stray CID "
         "passed");
}

static void
__TestTeardown(void)
{
    // Two requests in flight, one of them with a piece done. The teardown
    // runs after the controller stopped: each mapping is ended with no
    // bytes and released, then each request is answered once.
    __Reset(512, 2);
    assert(__Read(1, 0, 64) == OS_EOK);
    assert(__Read(2, 100, 8) == OS_EOK);
    __Complete(0, 0, 0);
    __Event();
    assert(g_fetchedCount == 2 && g_liveMappings == 2);

    // Until the teardown the buffers stay with the controller.
    assert(g_attached[1] && g_attached[2] && g_answers[1] == 0 && g_answers[2] == 0);
    assert(NvmeRequestEndAll(&g_controller, OS_ECANCELLED) == OS_EOK);
    __ExpectAnswer(1, OS_ECANCELLED, 32);
    __ExpectAnswer(2, OS_ECANCELLED, 0);
    assert(g_pieces[1].EndCalled && g_pieces[1].Ended == 0 && g_pieces[2].EndCalled && g_pieces[2].Ended == 0);
    assert(g_liveMappings == 0 && !g_attached[1] && !g_attached[2] && __BusySlots() == 0);
    assert(NvmeRequestEndAll(&g_controller, OS_ECANCELLED) == OS_EOK);

    // A controller that never stopped: the clients are answered, but the
    // mappings and the buffers stay.
    __Reset(512, 7);
    assert(__Read(3, 0, 8) == OS_EOK);
    NvmeRequestFailKept(&g_controller);
    __ExpectAnswer(3, OS_EDEVFAULT, 0);
    assert(g_attached[3] && g_liveMappings == 1 && __BusySlots() == 1 && !g_pieces[0].EndCalled);
    NvmeRequestFailKept(&g_controller);
    assert(g_answers[3] == 1);
    // The driver keeps these for good. The test frees them.
    free(g_controller.Slots[0].Mapping);
    free(g_controller.Slots[0].Request);
    g_attached[3] = false;

    // A mapping that cannot be released holds its slot: the request is
    // answered, the slot is not used again, and the teardown releases it.
    __Reset(512, 7);
    assert(__Read(4, 0, 8) == OS_EOK);
    g_unmapStatus = OS_EUNKNOWN;
    __CompleteAll();
    __ExpectAnswer(4, OS_EUNKNOWN, 0);
    assert(g_controller.Slots[0].State == NvmeSlotHeld && g_liveMappings == 1 && !g_attached[4]);
    g_unmapStatus = OS_EOK;
    assert(__Read(5, 0, 8) == OS_EOK && g_fetched[0].CommandId == 1);
    __CompleteAll();
    __ExpectAnswer(5, OS_EOK, 8);
    g_unmapStatus = OS_EUNKNOWN;
    assert(NvmeRequestEndAll(&g_controller, OS_ECANCELLED) == OS_EUNKNOWN);
    assert(g_controller.Slots[0].State == NvmeSlotHeld);
    g_unmapStatus = OS_EOK;
    assert(NvmeRequestEndAll(&g_controller, OS_ECANCELLED) == OS_EOK);
    assert(g_controller.Slots[0].State == NvmeSlotFree && g_liveMappings == 0);
    puts("NVMe request: the end of requests in flight, a controller that never stopped and a held slot passed");
}

static void
__TestWrite(void)
{
    const NvmeCommand_t* command;

    // 64 sectors from a buffer offset of 0x200 with MDTS 2: two pieces of
    // 16 KiB, each mapped toward the device and sent as a Write. The disk
    // gets the client's bytes, and each piece ends with its whole length.
    __Reset(512, 2);
    g_attachOffset = 0x200;
    g_segmentShape = __ShapePages;
    assert(__Write(1, 40, 64) == OS_EOK);
    command = &g_fetched[0];
    assert(command->Opcode == NVME_IO_WRITE && command->NamespaceId == TEST_NAMESPACE_ID);
    assert(command->Cdw10 == 40 && command->Cdw11 == 0 && command->Cdw12 == 31);
    __CompleteAll();
    __ExpectAnswer(1, OS_EOK, 64);
    __ExpectWritten(40, 64);
    assert(g_pieceCount == 2);
    for (int i = 0; i < g_pieceCount; i++) {
        assert(g_pieces[i].Direction == DMAToDevice && g_pieces[i].EndCalled);
        assert(g_pieces[i].Ended == g_pieces[i].Length && g_pieces[i].Length == 16 * 1024);
    }
    assert(g_liveMappings == 0 && !g_attached[1] && __BusySlots() == 0);

    // A write that may bounce: pieces of 128 KiB. A read in between keeps
    // its own direction.
    __Reset(512, 7);
    g_bounce = true;
    assert(__Write(2, 0, 1024) == OS_EOK);
    __CompleteAll();
    __ExpectAnswer(2, OS_EOK, 1024);
    __ExpectWritten(0, 1024);
    assert(g_pieceCount == 4 && g_pieces[3].Length == 128 * 1024 && g_pieces[3].Direction == DMAToDevice);
    assert(__Read(3, 0, 8) == OS_EOK && g_pieces[4].Direction == DMAFromDevice && g_fetched[0].Opcode == NVME_IO_READ);
    __CompleteAll();
    __ExpectAnswer(3, OS_EOK, 8);

    // 4096-byte sectors.
    __Reset(4096, 7);
    g_attachOffset = 0x1000;
    assert(__Write(4, 3, 200) == OS_EOK);
    __CompleteAll();
    __ExpectAnswer(4, OS_EOK, 200);
    __ExpectWritten(3, 200);
    assert(g_pieceCount == 2 && g_pieces[0].Block == 4096 && g_pieces[1].Length == 72 * 4096);

    // The second piece fails: the answer carries the sectors of the first,
    // and the failed piece ends with no bytes.
    __Reset(512, 2);
    assert(__Write(5, 0, 64) == OS_EOK);
    __Complete(g_fetched[0].CommandId, 0, 0);
    __Event();
    __Complete(g_fetched[0].CommandId, 2, 0x80);
    __Event();
    __ExpectAnswer(5, OS_EDEVFAULT, 32);
    assert(g_pieces[1].EndCalled && g_pieces[1].Ended == 0);
    assert(__Logged("NVMe 17: write of 32 sectors at sector 32 of disk 3 failed: status type 2, code 0x80"));
    assert(g_liveMappings == 0 && __BusySlots() == 0);
    puts("NVMe request: writes in pieces of 16 and 128 KiB, the direction and opcode per piece, 4096-byte sectors "
         "and a failed piece passed");
}

static void
__TestFlush(void)
{
    // No volatile write cache: answered OS_EOK at once, with no command.
    __Reset(512, 7);
    g_controller.Identity.VolatileWriteCache = 0;
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(1)) == OS_EOK);
    __ExpectFlushAnswer(1, OS_EOK);
    assert(g_fetchedCount == 0 && __BusySlots() == 0);

    // A volatile write cache: one Flush command for the namespace, without
    // data, and no answer before it completes.
    __Reset(512, 7);
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(2)) == OS_EOK);
    assert(g_fetchedCount == 1 && g_fetched[0].Opcode == NVME_IO_FLUSH && g_fetched[0].CommandId == 0);
    assert(g_flushAnswers[2] == 0 && __BusySlots() == 1);
    __Event();
    assert(g_flushAnswers[2] == 0);
    __CompleteAll();
    __ExpectFlushAnswer(2, OS_EOK);
    assert(g_flushCommands == 1 && __BusySlots() == 0 && g_pieceCount == 0);

    // A write still in flight is not waited for: the flush goes out at once
    // and may complete first.
    __Reset(512, 7);
    assert(__Write(3, 0, 8) == OS_EOK);
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(4)) == OS_EOK);
    assert(g_fetchedCount == 2 && g_fetched[1].Opcode == NVME_IO_FLUSH);
    __Complete(g_fetched[1].CommandId, 0, 0);
    __Event();
    __ExpectFlushAnswer(4, OS_EOK);
    assert(g_answers[3] == 0);
    __CompleteAll();
    __ExpectAnswer(3, OS_EOK, 8);

    // A failed Flush is mapped and logged.
    __Reset(512, 7);
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(5)) == OS_EOK);
    __Complete(g_fetched[0].CommandId, 0, NVME_STATUS_INVALID_NAMESPACE);
    __Event();
    __ExpectFlushAnswer(5, OS_ENOENT);
    assert(__Logged("NVMe 17: flush of disk 3 failed: status type 0, code 0xb"));
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(6)) == OS_EOK);
    __Complete(g_fetched[0].CommandId, 2, 0x81);
    __Event();
    __ExpectFlushAnswer(6, OS_EDEVFAULT);

    // Every slot busy: the flush is refused with OS_EBUSY, and the caller
    // answers it.
    __Reset(512, 7);
    for (int id = 1; id <= (int)TEST_QUEUE_DEPTH - 1; id++) {
        assert(__Read(id, 0, 1) == OS_EOK);
    }
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(20)) == OS_EBUSY);
    assert(g_flushAnswers[20] == 0 && g_fetchedCount == (int)TEST_QUEUE_DEPTH - 1);
    __CompleteAll();

    // A free slot, but the submission queue is still full, as the controller
    // has not reported that it took the commands: the flush is refused with
    // OS_EBUSY, nothing is answered or deferred, and the slot is free again
    // for the next request.
    __Reset(512, 7);
    g_staleHead = true;
    for (int id = 1; id <= (int)TEST_QUEUE_DEPTH - 1; id++) {
        assert(__Read(id, 0, 1) == OS_EOK);
    }
    __Complete(0, 0, 0);
    __Event();
    __ExpectAnswer(1, OS_EOK, 1);
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(21)) == OS_EBUSY);
    assert(g_flushAnswers[21] == 0 && __Logged("the I/O submission queue is full"));
    assert(g_controller.Slots[0].State == NvmeSlotFree && g_controller.Slots[0].Request == NULL);
    assert(__BusySlots() == (int)TEST_QUEUE_DEPTH - 2);
    g_staleHead = false;
    __CompleteAll();
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(22)) == OS_EOK && g_fetched[0].CommandId == 0);
    __CompleteAll();
    __ExpectFlushAnswer(22, OS_EOK);
    assert(g_flushAnswers[21] == 0 && __BusySlots() == 0);
    puts("NVMe request: flush without and with a volatile write cache, a write in flight, failed flushes, a "
         "full slot table and a full submission queue passed");
}

static void
__TestTeardownWithWrites(void)
{
    // A write with a piece done and a flush in flight: after the controller
    // stopped each is answered once with OS_ECANCELLED, and the write's
    // mapping ends with no bytes.
    __Reset(512, 2);
    assert(__Write(1, 0, 64) == OS_EOK);
    __Complete(g_fetched[0].CommandId, 0, 0);
    __Event();
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(2)) == OS_EOK);
    assert(g_attached[1] && g_answers[1] == 0 && g_flushAnswers[2] == 0);
    assert(NvmeRequestEndAll(&g_controller, OS_ECANCELLED) == OS_EOK);
    __ExpectAnswer(1, OS_ECANCELLED, 32);
    __ExpectFlushAnswer(2, OS_ECANCELLED);
    assert(g_pieces[1].EndCalled && g_pieces[1].Ended == 0);
    assert(g_liveMappings == 0 && !g_attached[1] && __BusySlots() == 0);

    // A controller that never stopped: the write and the flush are answered
    // once with OS_EDEVFAULT, and the write keeps its mapping and buffer.
    __Reset(512, 7);
    assert(__Write(3, 0, 8) == OS_EOK);
    assert(NvmeRequestFlush(&g_controller, &g_namespace, __Message(4)) == OS_EOK);
    NvmeRequestFailKept(&g_controller);
    NvmeRequestFailKept(&g_controller);
    __ExpectAnswer(3, OS_EDEVFAULT, 0);
    __ExpectFlushAnswer(4, OS_EDEVFAULT);
    assert(g_attached[3] && g_liveMappings == 1 && __BusySlots() == 2);
    // The driver keeps these for good. The test frees them.
    free(g_controller.Slots[0].Mapping);
    free(g_controller.Slots[0].Request);
    free(g_controller.Slots[1].Request);
    g_attached[3] = false;
    puts("NVMe request: writes and flushes in flight at the teardown, and at a controller that never stopped "
         "passed");
}

int
main(void)
{
    __TestLimits();
    __TestRead();
    __TestStatus();
    __TestRefused();
    __TestFullQueue();
    __TestTeardown();
    __TestWrite();
    __TestFlush();
    __TestTeardownWithWrites();
    for (int i = 0; i < TEST_MAX_MESSAGES; i++) {
        free(g_messages[i]);
    }
    return 0;
}
