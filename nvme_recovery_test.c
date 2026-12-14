// Checks the NVMe recovery and the asynchronous events (modules/storage/nvme:
// worker.c with request.c, controller.c, admin.c and namespace.c): command
// deadlines, Abort, the controller reset, the controller generation in the
// CIDs, a fatal status, requests during a reset, namespaces that change
// across a reset, two failed resets, a controller that never reports that
// it stopped, and the events the Asynchronous Event Request reports:
// namespace changes, error and health events, a failed request, a namespace
// that goes while a read to it is in flight, and two events in a row.
//
// It builds on nvme_controller_test.c, which it includes with its register
// and admin queue model, and adds what the requests need: a model of the
// I/O queue pair (the hooks of the controller test), doubles for the DMA
// mappings, the client's buffer and the IPC answers, and the real request.c
// and prp.c. The worker runs on the fake clock: each wait of one scan
// interval moves it one second, and the tests act from the hooks.
#define NVME_CONTROLLER_TEST_OWN_MAIN
#define NVME_CONTROLLER_TEST_WITH_REQUESTS
#include "nvme_controller_test.c"

#ifndef NVME_PRP_SOURCE
#define NVME_PRP_SOURCE "../modules/storage/nvme/prp.c"
#endif
#ifndef NVME_REQUEST_SOURCE
#define NVME_REQUEST_SOURCE "../modules/storage/nvme/request.c"
#endif
#include NVME_PRP_SOURCE
#include NVME_REQUEST_SOURCE

#define TEST_MAX_MESSAGES 16
#define TEST_BUFFER_BYTES (1024U * 1024U)
#define TEST_MAX_TICKS    400

/////////////////////////////////////////////////////////////////////////////
// The client's buffer, the DMA mappings and the IPC answers. A message
// carries its test ID, and the attachment of its request takes the same ID.

static _Alignas(4096) uint8_t g_clientBuffer[TEST_BUFFER_BYTES];
static int                    g_attachToken;
static int                    g_lastMessageId;
static struct gracht_message* g_messages[TEST_MAX_MESSAGES];
static bool                   g_attached[TEST_MAX_MESSAGES];
static int                    g_answers[TEST_MAX_MESSAGES];
static oserr_t                g_answerStatus[TEST_MAX_MESSAGES];
static int                    g_liveMappings;
static int                    g_endTransfers;
static int                    g_unmaps;
static int                    g_releases;

struct DMAMapping {
    bool              Active;
    struct DMASegment Segment;
};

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
    assert(description == (const struct sys_shm_transfer*)&g_attachToken && count * sectorSize <= TEST_BUFFER_BYTES);
    (void)write;
    assert(!g_attached[g_lastMessageId]);
    g_attached[g_lastMessageId] = true;
    buffer->ID = (uuid_t)g_lastMessageId;
    buffer->Payload = g_clientBuffer;
    *offsetOut = 0;
    return OS_EOK;
}

oserr_t
SHMRelease(
    _InOut_ OSHandle_t* handle)
{
    assert(handle->ID > 0 && handle->ID < TEST_MAX_MESSAGES && g_attached[handle->ID]);
    g_attached[handle->ID] = false;
    handle->ID = UUID_INVALID;
    g_releases++;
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

    (void)sectorsTransferred;
    assert(g_answers[id] == 0);
    g_answers[id]++;
    g_answerStatus[id] = result;
    return 0;
}

int
ctt_storage_flush_response(
    struct gracht_message* message,
    oserr_t                result)
{
    int id = __MessageId(message);

    assert(g_answers[id] == 0);
    g_answers[id]++;
    g_answerStatus[id] = result;
    return 0;
}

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
    size_t             mapped = length < limits->DirectLength ? length : limits->DirectLength;

    (void)context;
    (void)direction;
    (void)requirements;
    assert(buffer->Payload == g_clientBuffer && *mappingOut == NULL && offset + mapped <= TEST_BUFFER_BYTES);
    mapping = calloc(1, sizeof(*mapping));
    assert(mapping != NULL);
    mapping->Segment.Address = (uint64_t)(uintptr_t)(g_clientBuffer + offset);
    mapping->Segment.Length = mapped;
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
    *countOut = 1;
    return &mapping->Segment;
}

oserr_t
DMABeginTransfer(
    _In_ struct DMAMapping*   mapping,
    _In_ size_t               offset,
    _In_ size_t               length,
    _In_ enum SHMWaitMode     mode,
    _In_ const OSTimestamp_t* deadline)
{
    (void)offset;
    (void)length;
    (void)mode;
    (void)deadline;
    assert(!mapping->Active);
    mapping->Active = true;
    return OS_EOK;
}

oserr_t
DMAEndTransfer(
    _In_ struct DMAMapping* mapping,
    _In_ size_t             completedLength)
{
    (void)completedLength;
    assert(mapping->Active);
    mapping->Active = false;
    g_endTransfers++;
    return OS_EOK;
}

oserr_t
DMAUnmap(
    _InOut_ struct DMAMapping** mapping)
{
    assert(*mapping != NULL && !(*mapping)->Active);
    free(*mapping);
    *mapping = NULL;
    g_liveMappings--;
    g_unmaps++;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The model of the I/O queue pair. The controller takes commands at the
// doorbell, and the test decides when they complete.

static NvmeCommand_t g_ioFetched[64];
static int           g_ioFetchedCount;
static uint16_t      g_ioHead;
static uint16_t      g_ioTail;
static uint16_t      g_ioPhase;

static void
__IoSubmission(
    _In_ uint32_t tail)
{
    NvmeCommand_t* submissions = (NvmeCommand_t*)(uintptr_t)g_createSubmission.Prp1;
    uint32_t       depth = (g_createSubmission.Cdw10 >> 16) + 1U;

    assert(g_completionQueueCreated && tail < depth);
    while (g_ioHead != tail) {
        assert(g_ioFetchedCount < 64);
        g_ioFetched[g_ioFetchedCount++] = submissions[g_ioHead];
        g_ioHead = (uint16_t)((g_ioHead + 1U) % depth);
    }
}

// Posts one I/O completion entry, whether or not a command with that CID
// was taken.
static void
__IoPost(
    _In_ uint16_t commandId,
    _In_ uint16_t statusType,
    _In_ uint16_t statusCode)
{
    NvmeCompletion_t* completions = (NvmeCompletion_t*)(uintptr_t)g_createCompletion.Prp1;
    uint32_t          depth = (g_createCompletion.Cdw10 >> 16) + 1U;
    NvmeCompletion_t* entry = &completions[g_ioTail];

    entry->Result = 0;
    entry->SubmissionHead = g_ioHead;
    entry->SubmissionQueueId = NVME_IO_QUEUE_ID;
    entry->CommandId = commandId;
    entry->Status = (uint16_t)((statusType << 9) | (statusCode << 1) | g_ioPhase);
    g_ioTail = (uint16_t)((g_ioTail + 1U) % depth);
    if (g_ioTail == 0) {
        g_ioPhase ^= 1U;
    }
}

// Completes the taken command with this CID.
static void
__IoComplete(
    _In_ uint16_t commandId,
    _In_ uint16_t statusType,
    _In_ uint16_t statusCode)
{
    int index;

    for (index = 0; index < g_ioFetchedCount; index++) {
        if (g_ioFetched[index].CommandId == commandId) {
            break;
        }
    }
    assert(index < g_ioFetchedCount);
    memmove(&g_ioFetched[index], &g_ioFetched[index + 1],
            (size_t)(g_ioFetchedCount - index - 1) * sizeof(g_ioFetched[0]));
    g_ioFetchedCount--;
    __IoPost(commandId, statusType, statusCode);
}

// The I/O part of the interrupt event.
static void
__IoDrain(void)
{
    if (g_controller.Setup >= NvmeSetupIoQueues) {
        NvmeRequestHandleCompletions(&g_controller);
    }
}

/////////////////////////////////////////////////////////////////////////////
// What the tests change: the Abort, the ticks, the disables and the reset.

enum __AbortMode {
    // The Abort completes, and so does the command, with status 07h.
    __AbortCompletes,
    // The Abort reports "not aborted". The command completes normally five
    // ticks later.
    __AbortNotDoneCompletesLater,
    // The Abort reports "not aborted", and the command never completes.
    __AbortNotDoneNeverCompletes,
    // The Abort never completes.
    __AbortLost
};

// What the idle hooks of the event cases do, step by step.
static int g_idleStep;

static enum __AbortMode g_abortMode;
static int              g_aborts;
static uint16_t         g_abortedCommandId;
static int              g_ticks;
static int              g_completeAtTick;
static int              g_fatalAtTick;
static bool             g_stuckWithAbort;
static int              g_disables;
static void           (*g_onDisable)(void);
static bool             g_removeInReset;
static bool             g_requestInReset;
static oserr_t          g_readInReset;
static oserr_t          g_flushInReset;

static NvmeNamespace_t*
__FirstDisk(void)
{
    assert(g_controller.Namespaces.head != NULL);
    return g_controller.Namespaces.head->value;
}

// Starts a read of count sectors. The caller holds the module lock.
static oserr_t
__ReadLocked(
    _In_ int      id,
    _In_ uint64_t firstSector,
    _In_ size_t   count)
{
    return NvmeRequestTransfer(&g_controller, __FirstDisk(), __Message(id), false, firstSector, count,
                               (const struct sys_shm_transfer*)&g_attachToken);
}

static oserr_t
__Read(
    _In_ int      id,
    _In_ uint64_t firstSector,
    _In_ size_t   count)
{
    oserr_t oserr;

    usched_mtx_lock(&g_lock);
    oserr = __ReadLocked(id, firstSector, count);
    usched_mtx_unlock(&g_lock);
    return oserr;
}

static uint32_t
__AbortHook(
    _In_ uint16_t commandId)
{
    g_aborts++;
    g_abortedCommandId = commandId;
    switch (g_abortMode) {
        case __AbortCompletes:
            __IoComplete(commandId, 0, NVME_STATUS_ABORT_REQUESTED);
            return 0;
        case __AbortNotDoneCompletesLater:
            g_completeAtTick = g_ticks + 5;
            return NVME_ABORT_NOT_DONE;
        case __AbortNotDoneNeverCompletes:
            return NVME_ABORT_NOT_DONE;
        case __AbortLost:
            if (g_stuckWithAbort) {
                g_readyStuckOn = true;
            }
            return UINT32_MAX;
    }
    return UINT32_MAX;
}

static void
__TickHook(void)
{
    g_ticks++;
    if (g_completeAtTick != 0 && g_ticks == g_completeAtTick) {
        __IoComplete(g_abortedCommandId, 0, 0);
        __IoDrain();
    }
    if (g_fatalAtTick != 0 && g_ticks == g_fatalAtTick) {
        g_csts |= NVME_CSTS_CFS;
    }
    if (g_ticks > TEST_MAX_TICKS) {
        g_controller.State = NvmeControllerRemoving;
    }
}

// The interrupt event, and what the tests do while the worker waits for an
// admin command during a reset.
static void
__EventHook(void)
{
    if (g_controller.State == NvmeControllerResetting && g_requestInReset) {
        g_requestInReset = false;
        g_readInReset = __ReadLocked(9, 0, 1);
        g_flushInReset = NvmeRequestFlush(&g_controller, __FirstDisk(), __Message(10));
    }
    if (g_controller.State == NvmeControllerResetting && g_removeInReset) {
        g_removeInReset = false;
        g_controller.State = NvmeControllerRemoving;
    }
    __IoDrain();
}

// A disable deletes the I/O queues too.
static void
__DisableHook(void)
{
    g_disables++;
    g_ioFetchedCount = 0;
    g_ioHead = 0;
    g_ioTail = 0;
    g_ioPhase = 1;
    if (g_onDisable != NULL) {
        g_onDisable();
    }
}

static void
__ResetRecovery(void)
{
    __Reset();
    for (int i = 0; i < TEST_MAX_MESSAGES; i++) {
        free(g_messages[i]);
        g_messages[i] = NULL;
    }
    memset(g_attached, 0, sizeof(g_attached));
    memset(g_answers, 0, sizeof(g_answers));
    memset(g_answerStatus, 0, sizeof(g_answerStatus));
    g_liveMappings = 0;
    g_endTransfers = 0;
    g_unmaps = 0;
    g_releases = 0;
    g_ioFetchedCount = 0;
    g_ioHead = 0;
    g_ioTail = 0;
    g_ioPhase = 1;
    g_abortMode = __AbortCompletes;
    g_aborts = 0;
    g_abortedCommandId = UINT16_MAX;
    g_ticks = 0;
    g_completeAtTick = 0;
    g_fatalAtTick = 0;
    g_stuckWithAbort = false;
    g_disables = 0;
    g_onDisable = NULL;
    g_removeInReset = false;
    g_requestInReset = false;
    g_readInReset = OS_EOK;
    g_flushInReset = OS_EOK;
    g_ioSubmissionHook = __IoSubmission;
    g_abortHook = __AbortHook;
    g_eventHook = __EventHook;
    g_tickHook = __TickHook;
    g_idleHook = NULL;
    g_disableHook = __DisableHook;
    g_idleStep = 0;
}

static void
__RunWorker(void)
{
    usched_mtx_lock(&g_lock);
    NvmeWorkerRun(&g_controller);
    usched_mtx_unlock(&g_lock);
}

static void
__ExpectAnswer(
    _In_ int     id,
    _In_ oserr_t status)
{
    if (g_answers[id] != 1 || g_answerStatus[id] != status) {
        printf("request %d: %d answers, status %u, expected %u\n", id, g_answers[id], g_answerStatus[id], status);
        fflush(stdout);
        abort();
    }
}

// Everything is released, and no request is left.
static void
__ExpectAllReleased(void)
{
    assert(g_controller.Setup == NvmeSetupNone);
    assert(g_buffers == 0 && g_contexts == 0 && !g_registersMapped && !g_vectorsAllocated && g_events == 0);
    assert(g_stageCount > 0 && g_stages[g_stageCount - 1] == DeviceStop);
    assert(g_liveMappings == 0 && list_count(&g_controller.Namespaces) == 0);
    for (int i = 0; i < TEST_MAX_MESSAGES; i++) {
        assert(!g_attached[i]);
    }
}

// The driver keeps an unresponsive controller's memory for good. The test
// frees it by hand.
static void
__FreeKept(void)
{
    struct DMABuffer** buffers[] = {
        &g_controller.PrpListMemory, &g_controller.IoCompletionMemory, &g_controller.IoSubmissionMemory,
        &g_controller.IdentifyMemory, &g_controller.AdminCompletionMemory, &g_controller.AdminSubmissionMemory
    };

    for (int i = 0; i < NVME_IO_QUEUE_DEPTH_MAXIMUM; i++) {
        free(g_controller.Slots[i].Mapping);
        free(g_controller.Slots[i].Request);
    }
    for (size_t i = 0; i < sizeof(buffers) / sizeof(buffers[0]); i++) {
        assert(DMAFree(buffers[i]) == OS_EOK);
    }
    NvmeNamespaceFreeAll(&g_controller);
    assert(DMAClose(&g_controller.DmaContext) == OS_EOK);
    assert(DeviceIoRelease(&g_controller.Registers) == OS_EOK);
    assert(DeviceInterruptDestroy(&g_controller.Interrupt) == OS_EOK);
    assert(close(g_controller.EventDescriptor) == 0);
    memset(g_attached, 0, sizeof(g_attached));
    g_liveMappings = 0;
}

/////////////////////////////////////////////////////////////////////////////
// Cases.

// The first time the worker goes idle a new read starts, in the slot the
// aborted command used. The second time the worker ends.
static void
__ReadAgainWhenIdle(void)
{
    if (g_idleWaits == 1) {
        assert(__ReadLocked(2, 0, 8) == OS_EOK && g_ioFetched[0].CommandId == 0x0);
        return;
    }
    g_controller.State = NvmeControllerRemoving;
}

static void
__TestRecoveryAbort(void)
{
    const char* clockWarning;
    uuid_t      disk;
    int         notifies;

    // A lost completion: after 30 s the worker sends one Abort, the command
    // completes as aborted, and the request is answered once with
    // OS_ECANCELLED. No reset.
    __ResetRecovery();
    assert(__BringUp() == OS_EOK);
    disk = __FirstDisk()->Descriptor.DeviceID;
    notifies = g_notifies;
    assert(__Read(1, 0, 8) == OS_EOK && g_ioFetchedCount == 1 && g_notifies == notifies + 1);
    __RunWorker();
    __ExpectAnswer(1, OS_ECANCELLED);
    assert(g_aborts == 1 && g_abortedCommandId == 0 && g_ticks == 30 && g_disables == 0);
    assert(g_controller.Generation == 0 && g_idleWaits == 1);
    assert(__Logged("NVMe 17: CID 0x0 did not complete within 30 s, sending an Abort"));
    assert(__Logged("NVMe 17: the Abort of CID 0x0 is done, the command was aborted"));
    assert(g_liveMappings == 0 && !g_attached[1] && __FirstDisk()->Descriptor.DeviceID == disk);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // A new command in the slot of an aborted one starts in time: when it is
    // late too, it gets its own Abort, not a reset.
    __ResetRecovery();
    g_idleHook = __ReadAgainWhenIdle;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    __ExpectAnswer(1, OS_ECANCELLED);
    __ExpectAnswer(2, OS_ECANCELLED);
    assert(g_aborts == 2 && g_disables == 0 && g_controller.Generation == 0 && g_ticks == 60);
    assert(g_idleWaits == 2);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // The Abort reports "not aborted", and the command completes normally
    // five seconds later, before its new deadline.
    __ResetRecovery();
    g_abortMode = __AbortNotDoneCompletesLater;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    __ExpectAnswer(1, OS_EOK);
    assert(g_aborts == 1 && g_ticks == 35 && g_disables == 0);
    assert(__Logged("the command was not aborted"));
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // "Not aborted", and the command never completes: when its new deadline
    // passes, the controller is reset.
    __ResetRecovery();
    g_abortMode = __AbortNotDoneNeverCompletes;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    __ExpectAnswer(1, OS_EDEVFAULT);
    assert(g_aborts == 1 && g_disables == 1 && g_controller.Generation == 1);
    assert(__Logged("NVMe 17: CID 0x0 did not complete after its Abort"));
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();
    // The monotonic clock for the worker's first two waits cannot be read: the
    // worker scans again at once instead of waiting without a timer, warns
    // once, and the late command still gets its Abort after 30 s.
    __ResetRecovery();
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    g_deadlineFailures = 2;
    __RunWorker();
    __ExpectAnswer(1, OS_ECANCELLED);
    assert(g_deadlineFailures == 0);
    clockWarning = strstr(g_log, "NVMe 17: reading the monotonic clock for the worker wait failed");
    assert(clockWarning != NULL);
    assert(strstr(clockWarning + 1, "NVMe 17: reading the monotonic clock for the worker wait failed") == NULL);
    assert(g_aborts == 1 && g_ticks == 30 && g_disables == 0);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();
    puts("NVMe recovery: a lost completion and its Abort, aborted, not aborted and never completed, a new "
         "command in the slot of an aborted one, and a worker wait whose clock cannot be read passed");
}

static void
__TestRecoveryReset(void)
{
    uuid_t disk;
    int    registered;

    // The Abort itself never completes: after its 60 s the controller is
    // reset. The command in flight ends with no bytes and is answered once
    // with OS_EDEVFAULT. The controller is ready again with the same disk.
    __ResetRecovery();
    g_abortMode = __AbortLost;
    assert(__BringUp() == OS_EOK);
    disk = __FirstDisk()->Descriptor.DeviceID;
    registered = g_registerCount;
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    __ExpectAnswer(1, OS_EDEVFAULT);
    assert(g_aborts == 1 && g_disables == 1 && g_controller.Generation == 1);
    assert(g_endTransfers == 1 && g_unmaps == 1 && g_releases == 1 && g_liveMappings == 0);
    assert(__Logged("NVMe 17: the Abort of CID 0x0 failed"));
    assert(__Logged("NVMe 17: resetting the controller, attempt 1 of 2"));
    assert(__Logged("NVMe 17: the reset is done, controller ready"));
    assert(__FirstDisk()->Descriptor.DeviceID == disk && g_registerCount == registered && g_unregisterCount == 0);
    assert(!__Logged("which no command waits for"));

    // A new read works, with the new generation in its CID. A completion of
    // the old generation that turns up now is logged and left alone.
    g_controller.State = NvmeControllerReady;
    assert(__Read(2, 0, 8) == OS_EOK && g_ioFetchedCount == 1 && g_ioFetched[0].CommandId == 0x40);
    __IoPost(0x0, 0, 0);
    __IoDrain();
    assert(g_answers[2] == 0);
    assert(__Logged("NVMe 17: I/O completion for CID 0x0 of generation 0, from before the reset to generation 1"));
    __IoComplete(0x40, 0, 0);
    __IoDrain();
    __ExpectAnswer(2, OS_EOK);
    assert(!__Logged("which no command waits for"));
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // CSTS.CFS seen by the scan: the controller is reset at once, without an
    // Abort.
    __ResetRecovery();
    g_fatalAtTick = 2;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    __ExpectAnswer(1, OS_EDEVFAULT);
    assert(g_aborts == 0 && g_disables == 1 && g_ticks == 2);
    assert(__Logged("NVMe 17: the controller reports a fatal error (CSTS 0x3)"));
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();
    puts("NVMe recovery: a lost Abort and a fatal status reset the controller, old completions are left alone "
         "passed");
}

static void
__IdentifyLostOnFirstDisable(void)
{
    g_identifyLost = g_disables == 1;
}

static void
__IdentifyLostAndRemoveOnSecond(void)
{
    g_identifyLost = g_disables == 1;
    g_removeInReset = g_disables == 2;
}

static void
__ChangeNamespacesOnDisable(void)
{
    // Namespace 1 grows, and namespace 2 goes away.
    g_namespaceData[1].Size = 262144;
    g_activeList[1] = 0;
}

static void
__FailQueuesOnDisable(void)
{
    g_createSubmissionStatusCode = 0x02;
}

static void
__TestResetSteps(void)
{
    uuid_t first;
    uuid_t second;

    // An admin command times out during the reset: the attempt fails, and the
    // second attempt brings the controller back.
    __ResetRecovery();
    g_fatalAtTick = 1;
    g_onDisable = __IdentifyLostOnFirstDisable;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    assert(g_disables == 2 && g_controller.Generation == 2);
    assert(__Logged("NVMe 17: reset step \"Identify Controller\" failed"));
    assert(__Logged("NVMe 17: resetting the controller, attempt 2 of 2"));
    assert(__Logged("the reset is done, controller ready"));
    __ExpectAnswer(1, OS_EDEVFAULT);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // Requests during a reset are answered OS_EBUSY at once and attach
    // nothing.
    __ResetRecovery();
    g_fatalAtTick = 1;
    g_requestInReset = true;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    assert(g_readInReset == OS_EBUSY && g_flushInReset == OS_EBUSY);
    assert(!g_attached[9] && g_answers[9] == 0 && g_answers[10] == 0);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // Two namespaces. Across the reset namespace 1 changes its size and
    // namespace 2 goes away: both old disks are unregistered, and namespace
    // 1 gets a new disk.
    __ResetRecovery();
    g_fatalAtTick = 1;
    g_activeList[1] = 2;
    g_namespaceData[2].Size = 16384;
    g_namespaceData[2].Formats[0].DataShift = 12;
    g_onDisable = __ChangeNamespacesOnDisable;
    assert(__BringUp() == OS_EOK);
    first = ((NvmeNamespace_t*)g_controller.Namespaces.head->value)->Descriptor.DeviceID;
    second = ((NvmeNamespace_t*)g_controller.Namespaces.head->next->value)->Descriptor.DeviceID;
    assert(g_registerCount == 2);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    assert(list_count(&g_controller.Namespaces) == 1 && __FirstDisk()->Descriptor.SectorCount == 262144);
    assert(g_unregisterCount == 2 && g_unregistered[0] == first && g_unregistered[1] == second);
    assert(g_unregisterReasons[0] == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(g_unregisterReasons[1] == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(g_registerCount == 3 && g_registered[2] == __FirstDisk()->Descriptor.DeviceID && g_registered[2] > second);
    assert(__Logged("namespace 2 changed or is gone, disk"));
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // Both reset attempts fail: the disks are unregistered and the
    // controller is failed. The worker ends.
    __ResetRecovery();
    g_fatalAtTick = 1;
    g_onDisable = __FailQueuesOnDisable;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    assert(g_controller.State == NvmeControllerFailed && g_disables == 2);
    assert(g_unregisterCount == 1 && g_unregistered[0] == g_registered[0]);
    assert(g_unregisterReasons[0] == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(__Logged("NVMe 17: 2 resets in a row failed"));
    __ExpectAnswer(1, OS_EDEVFAULT);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // A removal during the reset: the reset stops, the worker ends, and the
    // removal releases everything.
    __ResetRecovery();
    g_fatalAtTick = 1;
    g_removeInReset = true;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    assert(g_controller.State == NvmeControllerRemoving && g_disables == 1);
    assert(!__Logged("the reset is done") && !__Logged("attempt 2 of 2"));
    __ExpectAnswer(1, OS_EDEVFAULT);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // A removal during the last attempt: the controller stays being removed,
    // and is not given up as failed.
    __ResetRecovery();
    g_fatalAtTick = 1;
    g_onDisable = __IdentifyLostAndRemoveOnSecond;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    assert(g_controller.State == NvmeControllerRemoving && g_disables == 2);
    assert(!__Logged("resets in a row failed") && g_unregisterCount == 0);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();
    puts("NVMe recovery: an admin timeout in the reset, requests during a reset, changed namespaces, two failed "
         "resets and removals passed");
}

static void
__TestRecoveryUnresponsive(void)
{
    // CSTS.RDY never clears in the reset: bus mastering goes off, the request
    // is answered once with OS_EDEVFAULT, and nothing is released or ended.
    __ResetRecovery();
    g_abortMode = __AbortLost;
    g_stuckWithAbort = true;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    assert(g_controller.State == NvmeControllerUnresponsive);
    __ExpectAnswer(1, OS_EDEVFAULT);
    assert(g_stages[g_stageCount - 1] == DeviceStop);
    assert(g_endTransfers == 0 && g_unmaps == 0 && g_releases == 0 && g_firstFreeAt == 0);
    assert(g_attached[1] && g_liveMappings == 1 && g_buffers == 6);
    assert(g_unregisterCount == 1 && g_unregisterReasons[0] == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(__Logged("bus mastering is turned off"));
    assert(__Destroy() == OS_ETIMEOUT && g_answers[1] == 1 && g_firstFreeAt == 0);
    __FreeKept();

    // The same at the teardown.
    __ResetRecovery();
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    g_readyStuckOn = true;
    assert(__Destroy() == OS_ETIMEOUT);
    assert(g_controller.State == NvmeControllerUnresponsive);
    __ExpectAnswer(1, OS_EDEVFAULT);
    assert(g_stages[g_stageCount - 1] == DeviceStop);
    assert(g_endTransfers == 0 && g_unmaps == 0 && g_releases == 0 && g_firstFreeAt == 0);
    assert(g_attached[1] && g_liveMappings == 1);
    __FreeKept();
    puts("NVMe recovery: a controller that never stops, in a reset and at the teardown passed");
}

/////////////////////////////////////////////////////////////////////////////
// Asynchronous events.

#define __EVENT(type, info, logId) ((uint32_t)(type) | ((uint32_t)(info) << 8) | ((uint32_t)(logId) << 16))


// Reports an event the way the interrupt event would: the model completes the
// request, and the admin queue is drained.
static void
__ReportEvent(
    _In_ uint32_t result,
    _In_ uint16_t statusCode)
{
    __ModelPostEvent(result, 0, statusCode);
    NvmeAdminHandleCompletions(&g_controller);
}

// Namespace 2 goes away and namespace 3 comes, and the notice names both.
static void
__ChangeNamespaces(void)
{
    uint32_t* list = (uint32_t*)g_logPages[NVME_LOG_CHANGED_NAMESPACES];

    g_activeList[1] = 3;
    g_namespaceData[3].Size = 2048;
    g_namespaceData[3].Formats[0].DataShift = 9;
    list[0] = 2;
    list[1] = 3;
}

static void
__NamespaceNoticeWhenIdle(void)
{
    if (g_idleStep++ == 0) {
        __ChangeNamespaces();
        __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_NOTICE, NVME_ASYNC_EVENT_NAMESPACE_CHANGED,
                              NVME_LOG_CHANGED_NAMESPACES), 0);
        return;
    }
    g_controller.State = NvmeControllerRemoving;
}

static void
__OverflowNoticeWhenIdle(void)
{
    if (g_idleStep++ == 0) {
        ((uint32_t*)g_logPages[NVME_LOG_CHANGED_NAMESPACES])[0] = NVME_CHANGED_NAMESPACE_OVERFLOW;
        __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_NOTICE, NVME_ASYNC_EVENT_NAMESPACE_CHANGED,
                              NVME_LOG_CHANGED_NAMESPACES), 0);
        return;
    }
    g_controller.State = NvmeControllerRemoving;
}

static void
__OtherEventsWhenIdle(void)
{
    NvmeErrorLogEntry_t* entry = (NvmeErrorLogEntry_t*)g_logPages[NVME_LOG_ERROR_INFORMATION];
    NvmeHealthLog_t*     health = (NvmeHealthLog_t*)g_logPages[NVME_LOG_HEALTH_INFORMATION];

    switch (g_idleStep++) {
        case 0:
            entry->ErrorCount = 7;
            entry->SubmissionQueueId = 1;
            entry->CommandId = 0x12;
            entry->Status = 0x4;
            entry->Lba = 99;
            entry->NamespaceId = 1;
            __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_ERROR, 0x1, NVME_LOG_ERROR_INFORMATION), 0);
            return;
        case 1:
            health->CriticalWarning = 0x2;
            health->Temperature = 350;
            health->AvailableSpare = 9;
            health->SpareThreshold = 10;
            health->PercentageUsed = 42;
            __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_HEALTH, 0x1, NVME_LOG_HEALTH_INFORMATION), 0);
            return;
        case 2:
            __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_NOTICE, 0x5, 0x0D), 0);
            return;
        case 3:
            // Information 00h, but not the Changed Namespace List.
            __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_NOTICE, NVME_ASYNC_EVENT_NAMESPACE_CHANGED, 0x05), 0);
            return;
        default:
            g_controller.State = NvmeControllerRemoving;
            return;
    }
}

// Step 0: the request fails with status code 05h. Step 1: a completion with
// the request's CID arrives although no request is at the controller. Neither
// wakes the worker, so both happen during the same wait.
static void
__FailedRequestWhenIdle(void)
{
    switch (g_idleStep++) {
        case 0:
            __ReportEvent(0, 0x05);
            return;
        case 1:
            __ModelPostCompletion(NVME_ASYNC_EVENT_COMMAND_ID, __EVENT(NVME_ASYNC_EVENT_TYPE_ERROR, 0x1,
                                  NVME_LOG_ERROR_INFORMATION), 0, 0);
            NvmeAdminHandleCompletions(&g_controller);
            return;
        default:
            g_controller.State = NvmeControllerRemoving;
            return;
    }
}

// The request fails with status type 1 (command specific) and code 00h.
static void
__FailedTypeWhenIdle(void)
{
    if (g_idleStep++ == 0) {
        __ModelPostEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_NOTICE, NVME_ASYNC_EVENT_NAMESPACE_CHANGED,
                                 NVME_LOG_CHANGED_NAMESPACES), 1, 0);
        NvmeAdminHandleCompletions(&g_controller);
        return;
    }
    g_controller.State = NvmeControllerRemoving;
}

// An error event whose log page never comes back.
static void
__LostLogPageWhenIdle(void)
{
    if (g_idleStep++ == 0) {
        g_logPageLost = true;
        __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_ERROR, 0x1, NVME_LOG_ERROR_INFORMATION), 0);
        return;
    }
    g_controller.State = NvmeControllerRemoving;
}

// An error event. The removal comes with the completion of its log page,
// the next admin command.
static void
__RemoveDuringLogReadWhenIdle(void)
{
    g_idleStep++;
    g_removeWithCommand = g_commandsTaken + 1;
    __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_ERROR, 0x1, NVME_LOG_ERROR_INFORMATION), 0);
}

// While the worker reads the log page of an event, and no request is at the
// controller, a completion with the request's CID arrives.
static void
__StrayWhileReadingLog(void)
{
    if (g_controller.AsyncEvent.State == NvmeAsyncEventIdle && g_idleStep == 1) {
        g_idleStep++;
        __ModelPostCompletion(NVME_ASYNC_EVENT_COMMAND_ID, __EVENT(NVME_ASYNC_EVENT_TYPE_HEALTH, 0x1,
                              NVME_LOG_HEALTH_INFORMATION), 0, 0);
        NvmeAdminHandleCompletions(&g_controller);
    }
    __EventHook();
}

static void
__ErrorEventWhenIdle(void)
{
    if (g_idleStep++ == 0) {
        __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_ERROR, 0x1, NVME_LOG_ERROR_INFORMATION), 0);
        return;
    }
    g_controller.State = NvmeControllerRemoving;
}

static void
__TestRecoveryEvents(void)
{
    NvmeNamespace_t* first;
    uuid_t           firstId;
    uuid_t           secondId;
    int              identifies;

    // A Namespace Attribute Changed notice naming namespaces 2 and 3, while
    // the worker waits without a timer and nothing is in flight: the event
    // must wake it. The Changed Namespace List is read in full with RAE
    // clear, namespace 3 gets a disk, namespace 2 loses its disk, namespace 1
    // keeps its disk, and the request is sent again.
    __ResetRecovery();
    g_activeList[1] = 2;
    g_namespaceData[2].Size = 16384;
    g_namespaceData[2].Formats[0].DataShift = 12;
    g_idleHook = __NamespaceNoticeWhenIdle;
    assert(__BringUp() == OS_EOK);
    assert(g_eventsRequested == 1 && g_asyncConfig == NVME_ASYNC_EVENT_NAMESPACE_NOTICES);
    first = __FirstDisk();
    firstId = first->Descriptor.DeviceID;
    secondId = ((NvmeNamespace_t*)g_controller.Namespaces.head->next->value)->Descriptor.DeviceID;
    __RunWorker();
    assert(g_logReads[NVME_LOG_CHANGED_NAMESPACES] == 1);
    assert(g_lastLogRead.Cdw10 == (NVME_LOG_CHANGED_NAMESPACES | (1023U << 16)) && g_lastLogRead.Cdw11 == 0);
    assert(g_unregisterCount == 1 && g_unregistered[0] == secondId);
    assert(g_unregisterReasons[0] == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(g_registerCount == 3 && list_count(&g_controller.Namespaces) == 2);
    assert(__FirstDisk() == first && first->Descriptor.DeviceID == firstId);
    assert(((NvmeNamespace_t*)g_controller.Namespaces.head->next->value)->Id == 3);
    assert(g_eventsRequested == 2 && g_controller.AsyncEvent.State == NvmeAsyncEventQueued);
    assert(__Logged("NVMe 17: 2 namespace(s) changed, the first is 2, scanning them all"));
    assert(g_aborts == 0 && g_scanWaits == 0 && g_idleWaits == 2);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // More than 1024 namespaces changed: every namespace is scanned again.
    __ResetRecovery();
    g_idleHook = __OverflowNoticeWhenIdle;
    assert(__BringUp() == OS_EOK);
    identifies = g_commandsTaken;
    __RunWorker();
    assert(__Logged("NVMe 17: more than 1024 namespaces changed, scanning them all"));
    // The log page, the namespace list, one Identify Namespace and the new
    // request.
    assert(g_commandsTaken == identifies + 4 && g_eventsRequested == 2);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // Error, health and unknown events, and a notice with information 00h
    // that names another log page: the page each names is read with its own
    // length and logged, nothing is scanned, and the request is sent again
    // each time. Each event takes the log page and the new request.
    __ResetRecovery();
    g_idleHook = __OtherEventsWhenIdle;
    assert(__BringUp() == OS_EOK);
    identifies = g_commandsTaken;
    __RunWorker();
    assert(g_logReads[NVME_LOG_ERROR_INFORMATION] == 1 && g_logReads[NVME_LOG_HEALTH_INFORMATION] == 1);
    assert(g_logCdw10[NVME_LOG_ERROR_INFORMATION] == (NVME_LOG_ERROR_INFORMATION | (15U << 16)));
    assert(g_logCdw10[NVME_LOG_HEALTH_INFORMATION] == (NVME_LOG_HEALTH_INFORMATION | (127U << 16)));
    assert(g_logReads[0x0D] == 1 && g_logCdw10[0x0D] == (0x0DU | (127U << 16)));
    assert(g_logReads[0x05] == 1 && g_logCdw10[0x05] == (0x05U | (127U << 16)));
    assert(g_logReads[NVME_LOG_CHANGED_NAMESPACES] == 0);
    assert(g_logNamespace[NVME_LOG_HEALTH_INFORMATION] == 0xFFFFFFFFU);
    assert(g_logNamespace[NVME_LOG_ERROR_INFORMATION] == 0);
    assert(__Logged("NVMe 17: error event 0x1: error count 7, queue 1, CID 0x12, status 0x4, LBA 99, namespace 1"));
    assert(__Logged("NVMe 17: health event 0x1: critical warning 0x2, temperature 350 K, spare 9% (threshold 10%), "
                    "42% used"));
    assert(__Logged("NVMe 17: asynchronous event type 2, information 0x5, log page 0xd"));
    assert(__Logged("NVMe 17: asynchronous event type 2, information 0x0, log page 0x5"));
    assert(g_commandsTaken == identifies + 8);
    assert(g_eventsRequested == 5 && g_registerCount == 1 && g_unregisterCount == 0);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // An error event whose log page never comes back: the controller is
    // reset, and the reset sends the request again after the configuration.
    __ResetRecovery();
    g_idleHook = __LostLogPageWhenIdle;
    assert(__BringUp() == OS_EOK);
    __RunWorker();
    assert(__Logged("NVMe 17: reading log page 0x1 timed out"));
    assert(g_disables == 1 && g_asyncConfigs == 2 && g_eventsRequested == 2);
    assert(g_asyncConfigAt < g_eventRequestedAt && g_controller.AsyncEvent.State == NvmeAsyncEventQueued);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // The removal comes while the log page of an error event is read: the
    // event is still logged, no request is sent afterwards, and the worker
    // ends.
    __ResetRecovery();
    g_idleHook = __RemoveDuringLogReadWhenIdle;
    assert(__BringUp() == OS_EOK);
    __RunWorker();
    assert(g_idleStep == 1 && g_logReads[NVME_LOG_ERROR_INFORMATION] == 1);
    assert(__Logged("NVMe 17: error event 0x1:"));
    assert(g_eventsRequested == 1 && g_controller.AsyncEvent.State == NvmeAsyncEventIdle);
    assert(g_controller.State == NvmeControllerRemoving);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // A completion with the request's CID while no request is at the
    // controller, as the worker reads the log page of an event: a warning,
    // and nothing else. Only the first event's log page is read.
    __ResetRecovery();
    g_idleHook = __ErrorEventWhenIdle;
    g_eventHook = __StrayWhileReadingLog;
    assert(__BringUp() == OS_EOK);
    __RunWorker();
    assert(g_idleStep == 3);
    assert(__Logged("NVMe 17: an Asynchronous Event Request completed, but none was sent"));
    assert(g_logReads[NVME_LOG_ERROR_INFORMATION] == 1 && g_logReads[NVME_LOG_HEALTH_INFORMATION] == 0);
    assert(g_eventsRequested == 2 && g_controller.AsyncEvent.State == NvmeAsyncEventQueued);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // A request that ends with status type 1 and code 00h is stopped, the same
    // as one with a nonzero code.
    __ResetRecovery();
    g_idleHook = __FailedTypeWhenIdle;
    assert(__BringUp() == OS_EOK);
    identifies = g_commandsTaken;
    __RunWorker();
    assert(g_eventsRequested == 1 && g_controller.AsyncEvent.State == NvmeAsyncEventStopped);
    assert(__Logged("the Asynchronous Event Request ended with status type 1, code 0x0"));
    assert(g_logReads[NVME_LOG_CHANGED_NAMESPACES] == 0 && g_commandsTaken == identifies);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // A request that ends with an error status is not sent again, until a
    // reset sends a new one after the configuration. A completion with its
    // CID while it is stopped is warned about and ignored.
    __ResetRecovery();
    g_idleHook = __FailedRequestWhenIdle;
    assert(__BringUp() == OS_EOK);
    identifies = g_commandsTaken;
    __RunWorker();
    assert(g_eventsRequested == 1 && g_controller.AsyncEvent.State == NvmeAsyncEventStopped);
    assert(__Logged("the Asynchronous Event Request ended with status type 0, code 0x5"));
    assert(__Logged("NVMe 17: an Asynchronous Event Request completed, but none was sent"));
    assert(g_logReads[NVME_LOG_ERROR_INFORMATION] == 0 && g_commandsTaken == identifies && g_idleWaits == 1);
    g_controller.State = NvmeControllerReady;
    g_idleHook = NULL;
    g_fatalAtTick = 1;
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    assert(g_disables == 1 && g_asyncConfigs == 2 && g_eventsRequested == 2);
    assert(g_asyncConfigAt < g_eventRequestedAt && g_controller.AsyncEvent.State == NvmeAsyncEventQueued);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();
    puts("NVMe recovery: namespace notices, a list overflow, error, health and unknown events, a lost log page, a "
         "removal during a log page, stray completions and failed requests passed");
}

// Starts a read on the second disk. The caller holds the module lock.
static oserr_t
__ReadSecondLocked(
    _In_ int id)
{
    NvmeNamespace_t* ns = g_controller.Namespaces.head->next->value;

    return NvmeRequestTransfer(&g_controller, ns, __Message(id), false, 0, 8,
                               (const struct sys_shm_transfer*)&g_attachToken);
}

static uuid_t g_secondId;

// Tick 1: namespace 2 goes while a read to it is in flight. Tick 2: the read
// completes with Invalid Namespace.
static void
__RemoveWhileReading(void)
{
    g_ticks++;
    if (g_ticks == 1) {
        ((uint32_t*)g_logPages[NVME_LOG_CHANGED_NAMESPACES])[0] = 2;
        g_activeList[1] = 0;
        __ReportEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_NOTICE, NVME_ASYNC_EVENT_NAMESPACE_CHANGED,
                              NVME_LOG_CHANGED_NAMESPACES), 0);
        return;
    }
    if (g_ticks == 2) {
        // The disk is gone for filed, but its namespace waits for the read.
        assert(NvmeNamespaceFind(&g_controller, g_secondId) == NULL);
        assert(list_count(&g_controller.Namespaces) == 2 && g_unregisterCount == 1);
        __IoComplete(g_ioFetched[0].CommandId, 0, NVME_STATUS_INVALID_NAMESPACE);
        __IoDrain();
        return;
    }
    g_controller.State = NvmeControllerRemoving;
}

// The worker is busy with an Abort when the first event comes. The second
// one waits at the model and is reported as soon as the request is sent
// again.
static uint32_t
__EventsDuringAbort(
    _In_ uint16_t commandId)
{
    uint32_t result = __AbortHook(commandId);

    __ChangeNamespaces();
    __ModelPostEvent(__EVENT(NVME_ASYNC_EVENT_TYPE_NOTICE, NVME_ASYNC_EVENT_NAMESPACE_CHANGED,
                             NVME_LOG_CHANGED_NAMESPACES), 0, 0);
    g_queuedEvent = __EVENT(NVME_ASYNC_EVENT_TYPE_ERROR, 0x2, NVME_LOG_ERROR_INFORMATION);
    return result;
}

static void
__TestEventsWithRequests(void)
{
    // Namespace 2 goes while a read to it is in flight: its disk is
    // unregistered at once, the read is answered once with OS_ENOENT, and
    // only then is the namespace freed.
    __ResetRecovery();
    g_activeList[1] = 2;
    g_namespaceData[2].Size = 16384;
    g_namespaceData[2].Formats[0].DataShift = 12;
    g_tickHook = __RemoveWhileReading;
    assert(__BringUp() == OS_EOK);
    g_secondId = ((NvmeNamespace_t*)g_controller.Namespaces.head->next->value)->Descriptor.DeviceID;
    usched_mtx_lock(&g_lock);
    assert(__ReadSecondLocked(1) == OS_EOK);
    usched_mtx_unlock(&g_lock);
    __RunWorker();
    __ExpectAnswer(1, OS_ENOENT);
    assert(list_count(&g_controller.Namespaces) == 1 && g_unregisterCount == 1 && g_unregistered[0] == g_secondId);
    assert(g_liveMappings == 0 && !g_attached[1]);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();

    // Two events back to back while the worker waits for an Abort: both are
    // handled, one after the other, and the request is at the controller
    // again at the end.
    __ResetRecovery();
    g_activeList[1] = 2;
    g_namespaceData[2].Size = 16384;
    g_namespaceData[2].Formats[0].DataShift = 12;
    g_abortHook = __EventsDuringAbort;
    assert(__BringUp() == OS_EOK);
    assert(__Read(1, 0, 8) == OS_EOK);
    __RunWorker();
    __ExpectAnswer(1, OS_ECANCELLED);
    assert(g_logReads[NVME_LOG_CHANGED_NAMESPACES] == 1 && g_logReads[NVME_LOG_ERROR_INFORMATION] == 1);
    assert(g_eventsRequested == 3 && g_controller.AsyncEvent.State == NvmeAsyncEventQueued);
    assert(g_unregisterCount == 1 && g_registerCount == 3);
    assert(__Destroy() == OS_EOK);
    __ExpectAllReleased();
    puts("NVMe recovery: a namespace that goes during a read, and two events in a row during an Abort passed");
}

int
main(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    __TestRecoveryAbort();
    __TestRecoveryReset();
    __TestResetSteps();
    __TestRecoveryUnresponsive();
    __TestRecoveryEvents();
    __TestEventsWithRequests();
    for (int i = 0; i < TEST_MAX_MESSAGES; i++) {
        free(g_messages[i]);
    }
    return 0;
}
