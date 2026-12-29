/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Progress records and open_progress (feature bit 4, stage 2 of
 * docs/display-render-wait-design.md), and the rule of one live import per
 * token. The service uses the native SHM adapter over the host kernel model.
 * An exporter shares a page as its own security group, as the display module
 * does with share_image. A reader is another session of the service. It
 * attaches its record token as its own security group and reads the record
 * through that mapping, as the display module will.
 *
 * Cases:
 * - The feature bit: reported with Import and client views, not without
 *   client views and not without Import. Without it open_progress returns
 *   OS_ENOTSUPPORTED and an import makes no record.
 * - A session without an import has no record. A failed first import leaves
 *   the record it made. A record that cannot be made (Create or BeginCpu
 *   fails) fails the import before the attach and leaves nothing.
 * - The record follows wait_jobs exactly: after every submit and every
 *   progress tick, AcceptedThrough is the newest request ID, wait_jobs with
 *   deadline zero answers OS_EOK exactly for the IDs at or below
 *   EndedThrough, and Changes grows by one exactly when a value changed.
 *   Jobs on two contexts that end out of order, request IDs with gaps, a
 *   failed job, a session job before a list job, a job that hangs until a
 *   reset ends it with an error, and a job held in Finishing.
 * - open_progress: no import and a wrong secret give OS_ENOENT. The token is
 *   for reading only and only the caller's group can attach it. A repeat
 *   gives the same token, a second reader its own one. A closing reader or a
 *   stopping service gets OS_EBUSY. A stranger gets OS_EPERMISSIONS. The
 *   reply carries the importing session's generation, also when the reader's
 *   session has another one, and the record holds the same value.
 * - Lifetime: the reader's close and disconnect revoke its token, and its
 *   mapping keeps working. The importing session's close waits for its jobs,
 *   then shows Closed and revokes every reader token. A stopping service
 *   shows Stopped at once and keeps it. Failed revokes and a failed end of
 *   CPU access are tried again.
 * - One live import per token: a second import in the same session or in
 *   another one, also with another secret, returns OS_EBUSY and uses up no
 *   ID. A repeat of the first import still works. The token can be imported
 *   again once the first import's storage is gone, not before.
 * - Waking the readers (stage 5, R8): a change that moves EndedThrough, and
 *   the states Closed and Stopped, wake every waiter on the Changes word,
 *   with a shared futex, after the values and Changes were stored. A change
 *   of AcceptedThrough alone wakes nobody, and neither does a pass without a
 *   change. A failed wake is logged once for each record and the record
 *   still changes.
 * - Two processes: a reader process waits on its read-only mapping of the
 *   record with the futex calls of the display module (record_futex.c in
 *   modules/graphics/bcm-display/module), over Linux futexes, while this
 *   process runs the service. The reader returns once for each change that
 *   ended a job. A change made after the reader read Changes, and before it
 *   waits, ends the wait at once, as the wait compares the value it read.
 *   The deadline ends a wait that nothing wakes.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#undef FUTEX_OP
#include "wait_fixture.h"
#include "shm_host.h"
#include "../../librt/libddk/graphics/private.h"
#include <ddk/graphics/progress_record.h>
#include <ddk/graphics/shm_storage.h>
#include <os/futex.h>
#include <os/grants.h>
#include <os/memory.h>
#include <assert.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "record_futex.h"
#include "sync_host.h"

extern atomic_uint g_fenceLogCalls;

// Security group of the exporter. Far from the client principals.
#define TEST_EXPORTER_GROUP 0x4400U

// Principals of the test clients. The importer, two readers and a stranger.
#define TEST_IMPORTER 1U
#define TEST_READER   2U
#define TEST_SECOND   3U
#define TEST_STRANGER 99U

/** Whether the exporter's token still works. */
enum __TokenState {
    __TokenShared,
    __TokenRevoked
};

/** One page of the exporter and the token it shares, receiver Any. */
struct __Export {
    OSHandle_t        Handle;
    GrantToken_t      Token;
    enum __TokenState State;
};

/** A reader's attachment and read-only mapping of a record token. */
struct __Reader {
    uuid_t                          Group;
    OSHandle_t                      Handle;
    const GraphicsProgressRecord_t* Record;
};

/**
 * What a check last saw in a record, so the next check can tell whether
 * Changes moved by exactly one.
 */
struct __Seen {
    uint32_t Changes;
    uint64_t AcceptedThrough;
    uint64_t EndedThrough;
};

/** A core with three sessions, so an importer can have two readers. */
static struct GraphicsService*
__CreateService(
    _Out_   struct GraphicsTestBackend*      backend,
    _In_    const struct GraphicsStorageOps* storage,
    _In_    uint64_t                         generation)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = 4,
        .MaxJobs = 8,
        .MaxBufferBytes = 4096,
        .MaxSessionBytes = 8192,
        .MaxJobAccesses = 4,
        .MaxJobDependencies = 2
    };
    struct GraphicsService* service;

    GraphicsShmHostReset();
    memset(backend, 0, sizeof(*backend));
    backend->Storage = storage;
    assert(GraphicsTestCreateWithLimits(backend, generation, 3, &limits, &service) == OS_EOK);
    return service;
}

/** Destroy the core and check that it let go of every attachment and CPU access. */
static void
__Destroy(
    _In_    struct GraphicsService*           service,
    _In_    const struct GraphicsTestBackend* backend)
{
    GraphicsTestDestroy(service, backend);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);
    assert(g_graphicsShmHost.ActiveSessions == 0);
}

/** Make a page as the exporter, filled with value, with a token for Any. */
static void
__MakePage(
    _In_    uint8_t          value,
    _Out_   struct __Export* exportOut)
{
    size_t              page = MemoryPageSize();
    GrantTokenOptions_t options = { 0 };
    SHM_t               parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        .Size = page
    };
    uuid_t previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);

    memset(exportOut, 0, sizeof(*exportOut));
    options.ResourceType = GrantTokenResourceTypeSHM;
    options.TargetType = GrantTokenTargetTypeAny;
    options.TargetGlobalHandleID = UUID_INVALID;
    options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    options.Data.SHM.Length = (uint32_t)page;
    assert(SHMCreate(&parameters, &exportOut->Handle) == OS_EOK);
    memset(SHMBuffer(&exportOut->Handle), value, page);
    assert(OSGrantTokenCreate(exportOut->Handle.ID, &options, &exportOut->Token) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

/** Revoke the token if needed and release the exporter's page. */
static void
__DropExport(
    _InOut_ struct __Export* export)
{
    uuid_t previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);

    if (export->State == __TokenShared) {
        assert(OSGrantTokenRevoke(export->Token.ControlHandleID) == OS_EOK);
        export->State = __TokenRevoked;
    }
    assert(SHMRelease(&export->Handle) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

static oserr_t
__Import(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         creationId,
    _In_    const GrantToken_t*              token,
    _Out_   struct GraphicsObjectRef*        bufferOut)
{
    uint64_t size = 0;

    return GraphicsBufferImport(service, &client->Caller, &client->Session, creationId, token, bufferOut, &size);
}

static oserr_t
__OpenProgress(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* reader,
    _In_    const GrantToken_t*              imageToken,
    _Out_   GrantToken_t*                    recordOut,
    _Out_   uint64_t*                        generationOut)
{
    return GraphicsOpenProgress(service, &reader->Caller, &reader->Session, imageToken, recordOut, generationOut);
}

/** The private progress slot of a client's session. */
static struct GraphicsSessionProgress*
__Progress(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client)
{
    struct GraphicsSessionSlot* session;

    assert(GraphicsFindSession(service, &client->Caller, &client->Session, &session) == OS_EOK);
    return &session->Resources.Progress;
}

/** Attach and map a record token as group, for reading. */
static void
__Attach(
    _In_    const GrantToken_t* token,
    _In_    uuid_t              group,
    _Out_   struct __Reader*    readerOut)
{
    uuid_t previous = GraphicsShmHostSwitchGroup(group);

    memset(readerOut, 0, sizeof(*readerOut));
    readerOut->Group = group;
    assert(SHMAttachToken(token, &readerOut->Handle) == OS_EOK);
    assert(SHMMap(&readerOut->Handle, 0, token->Options.Data.SHM.Length, SHM_ACCESS_READ) == OS_EOK);
    readerOut->Record = SHMBuffer(&readerOut->Handle);
    GraphicsShmHostSwitchGroup(previous);
}

static void
__Detach(
    _InOut_ struct __Reader* reader)
{
    uuid_t previous = GraphicsShmHostSwitchGroup(reader->Group);

    assert(SHMRelease(&reader->Handle) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

/** Try to attach a token as group, and give the attachment back at once. */
static oserr_t
__TryAttach(
    _In_    const GrantToken_t* token,
    _In_    uuid_t              group)
{
    uuid_t     previous = GraphicsShmHostSwitchGroup(group);
    OSHandle_t handle;
    oserr_t    status;

    status = SHMAttachToken(token, &handle);
    if (status == OS_EOK) {
        assert(SHMRelease(&handle) == OS_EOK);
    }
    GraphicsShmHostSwitchGroup(previous);
    return status;
}

static uint32_t
__State(
    _In_    const struct __Reader* reader)
{
    return atomic_load_explicit(&reader->Record->State, memory_order_acquire);
}

static uint32_t
__Changes(
    _In_    const struct __Reader* reader)
{
    return atomic_load_explicit(&reader->Record->Changes, memory_order_acquire);
}

/**
 * Check the record against what wait_jobs answers. Every request ID from 1 to
 * the newest one is asked with deadline zero, so nothing is registered.
 * Changes must have grown by one when a value changed since the last check,
 * and not at all otherwise. Each check follows one submit or one progress
 * tick, and each of those stores the record at most once.
 * @param expectedAccepted The newest request ID the session accepted.
 */
static void
__ExpectFollows(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct __Reader*           reader,
    _In_    uint64_t                         expectedAccepted,
    _InOut_ struct __Seen*                   seen)
{
    uint32_t changes = __Changes(reader);
    uint64_t accepted = atomic_load_explicit(&reader->Record->AcceptedThrough, memory_order_relaxed);
    uint64_t ended = atomic_load_explicit(&reader->Record->EndedThrough, memory_order_relaxed);
    uint32_t waitIndex;
    oserr_t  status;
    uint64_t id;

    assert(accepted == expectedAccepted);
    assert(ended <= accepted);
    assert(ended >= seen->EndedThrough);
    for (id = 1; id <= accepted; id++) {
        waitIndex = UINT32_MAX;
        status = GraphicsJobsWait(service, &client->Caller, &client->Session, id, 0, &waitIndex);
        assert(status == (id <= ended ? OS_EOK : OS_ETIMEOUT));
        assert(waitIndex == UINT32_MAX);
    }
    if (accepted != seen->AcceptedThrough || ended != seen->EndedThrough) {
        assert(changes == seen->Changes + 1U);
    } else {
        assert(changes == seen->Changes);
    }
    seen->Changes = changes;
    seen->AcceptedThrough = accepted;
    seen->EndedThrough = ended;
}

/** Submit an ordering-only list job that reads a buffer. */
static struct GraphicsObjectRef
__ListJob(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  buffer,
    _In_    uint64_t                         requestId,
    _In_    uint32_t                         context,
    _In_    uint32_t                         delay)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef completion;

    GraphicsTestJobInit(&job, requestId, &client->Contexts[context]);
    GraphicsTestJobAccess(&job, buffer, GraphicsAccessRead);
    assert(GraphicsTestSubmitOrderJob(service, client, &job, delay, &completion) == OS_EOK);
    return completion;
}

/** Submit an ordering-only session job that names a mapping. */
static struct GraphicsObjectRef
__SessionJob(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct GraphicsObjectRef*  mapping,
    _In_    uint64_t                         requestId,
    _In_    uint32_t                         delay)
{
    struct GraphicsTestJob   job;
    struct GraphicsObjectRef completion;

    GraphicsTestJobInit(&job, requestId, &client->Contexts[0]);
    job.Request.Form = GraphicsJobFormSession;
    GraphicsTestJobAccess(&job, mapping, GraphicsAccessWrite);
    assert(GraphicsTestSubmitOrderJob(service, client, &job, delay, &completion) == OS_EOK);
    return completion;
}

/** Advance one tick at a time and check the record after each one. */
static void
__TickAndExpect(
    _InOut_ struct GraphicsTestBackend*      backend,
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const struct __Reader*           reader,
    _In_    uint64_t                         accepted,
    _In_    uint32_t                         ticks,
    _InOut_ struct __Seen*                   seen)
{
    uint32_t i;

    for (i = 0; i < ticks; i++) {
        assert(GraphicsTestAdvance(backend, service, 1) == OS_EOK);
        __ExpectFollows(service, client, reader, accepted, seen);
    }
}

/**
 * One importer with a plain buffer, a mapped buffer and an imported page,
 * and one reader that has attached the importer's record.
 */
struct __Fixture {
    struct GraphicsTestBackend Backend;
    struct GraphicsService*    Service;
    struct GraphicsTestClient  Importer;
    struct GraphicsTestClient  ReaderClient;
    struct GraphicsObjectRef   Buffer;
    struct GraphicsObjectRef   Mapping;
    struct GraphicsObjectRef   Imported;
    struct __Export            Page;
    GrantToken_t               RecordToken;
    struct __Reader            Reader;
    struct __Seen              Seen;
};

static void
__CreateFixture(
    _Out_   struct __Fixture* fixture,
    _In_    uint64_t          generation)
{
    struct GraphicsObjectRef mapped;
    uint64_t                 sessionGeneration = 0;

    memset(fixture, 0, sizeof(*fixture));
    fixture->Service = __CreateService(&fixture->Backend, GraphicsShmStorageOperations(), generation);
    GraphicsTestOpenClient(fixture->Service, TEST_IMPORTER, &fixture->Importer);
    GraphicsTestOpenClient(fixture->Service, TEST_READER, &fixture->ReaderClient);
    fixture->Buffer = GraphicsTestCreateBuffer(fixture->Service, &fixture->Importer, 1, 64, 0x11);
    mapped = GraphicsTestCreateBuffer(fixture->Service, &fixture->Importer, 2, 64, 0x12);
    fixture->Mapping = GraphicsTestMapBuffer(fixture->Service, &fixture->Importer, 1, &mapped);
    __MakePage(0x21, &fixture->Page);
    assert(__Import(fixture->Service, &fixture->Importer, 3, &fixture->Page.Token, &fixture->Imported) == OS_EOK);
    assert(__OpenProgress(fixture->Service, &fixture->ReaderClient, &fixture->Page.Token, &fixture->RecordToken,
        &sessionGeneration) == OS_EOK);
    assert(sessionGeneration == fixture->Importer.Session.Generation);
    __Attach(&fixture->RecordToken, TEST_READER, &fixture->Reader);
    fixture->Seen.Changes = __Changes(&fixture->Reader);
}

static void
__DestroyFixture(
    _InOut_ struct __Fixture* fixture)
{
    __Detach(&fixture->Reader);
    __Destroy(fixture->Service, &fixture->Backend);
    __DropExport(&fixture->Page);
    assert(g_graphicsShmHost.LiveExports == 0 && g_graphicsShmHost.LiveStorage == 0);
}

static void
__FeatureBit(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service;
    struct GraphicsTestClient  importer;
    struct GraphicsTestClient  reader;
    struct GraphicsStorageOps  noViews = *GraphicsShmStorageOperations();
    struct GraphicsObjectRef   buffer;
    struct __Export            page;
    GrantToken_t               record = { 0 };
    uint64_t                   generation = 0;
    uint32_t                   creates;

    assert(GRAPHICS_FEATURE_PROGRESS == UINT64_C(16));
    service = __CreateService(&backend, GraphicsShmStorageOperations(), 901);
    assert((GraphicsServiceFeatures(service) & GRAPHICS_FEATURE_PROGRESS) != 0);
    __Destroy(service, &backend);

    // Without client views there is no token for a record, so no records.
    // The import itself still works and makes nothing besides the buffer.
    noViews.ClientViews = NULL;
    service = __CreateService(&backend, &noViews, 902);
    assert((GraphicsServiceFeatures(service) & GRAPHICS_FEATURE_PROGRESS) == 0);
    assert((GraphicsServiceFeatures(service) & GRAPHICS_FEATURE_IMPORT) != 0);
    GraphicsTestOpenClient(service, TEST_IMPORTER, &importer);
    GraphicsTestOpenClient(service, TEST_READER, &reader);
    __MakePage(0x31, &page);
    creates = g_graphicsShmHost.CreateCalls;
    assert(__Import(service, &importer, 1, &page.Token, &buffer) == OS_EOK);
    assert(g_graphicsShmHost.CreateCalls == creates);
    assert(__Progress(service, &importer)->State == GraphicsProgressSlotNone);
    assert(__OpenProgress(service, &reader, &page.Token, &record, &generation) == OS_ENOTSUPPORTED);
    assert(record.ExportGlobalHandleID == 0 && generation == 0);
    assert(GraphicsBufferRelease(service, &importer.Caller, &importer.Session, &buffer) == OS_EOK);
    __Destroy(service, &backend);
    __DropExport(&page);

    // The storage of the test backend has no Import callback.
    service = __CreateService(&backend, NULL, 903);
    assert((GraphicsServiceFeatures(service) & GRAPHICS_FEATURE_PROGRESS) == 0);
    GraphicsTestOpenClient(service, TEST_READER, &reader);
    __MakePage(0x32, &page);
    assert(__OpenProgress(service, &reader, &page.Token, &record, &generation) == OS_ENOTSUPPORTED);
    GraphicsTestDestroy(service, &backend);
    __DropExport(&page);
}

/**
 * Jobs, buffers and mappings make no record. Only an import does, and a
 * failed first import keeps the record it made.
 */
static void
__NoRecordWithoutImport(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend, GraphicsShmStorageOperations(), 904);
    struct GraphicsTestClient  client;
    struct GraphicsTestClient  reader;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   mapping;
    struct GraphicsObjectRef   completion;
    struct GraphicsObjectRef   imported = { 0 };
    struct __Export            page;
    GrantToken_t               record;
    uint64_t                   generation;
    uint32_t                   creates;

    GraphicsTestOpenClient(service, TEST_IMPORTER, &client);
    GraphicsTestOpenClient(service, TEST_READER, &reader);
    buffer = GraphicsTestCreateBuffer(service, &client, 1, 64, 0x41);
    mapping = GraphicsTestMapBuffer(service, &client, 1, &buffer);
    completion = __SessionJob(service, &client, &mapping, 1, 1);
    GraphicsTestRunUntilEnded(&backend, service, &client, &completion);
    assert(__Progress(service, &client)->State == GraphicsProgressSlotNone);
    assert(__Progress(service, &reader)->State == GraphicsProgressSlotNone);
    assert(g_graphicsShmHost.CreateCalls == 1);

    // A revoked token fails at the kernel attach, after the record was made.
    __MakePage(0x42, &page);
    __DropExport(&page);
    creates = g_graphicsShmHost.CreateCalls;
    assert(__Import(service, &client, 2, &page.Token, &imported) != OS_EOK);
    assert(imported.Slot == 0);
    assert(__Progress(service, &client)->State == GraphicsProgressSlotLive);
    assert(g_graphicsShmHost.CreateCalls == creates + 1U);
    assert(__OpenProgress(service, &reader, &page.Token, &record, &generation) == OS_ENOENT);
    __Destroy(service, &backend);
    assert(g_graphicsShmHost.LiveBuffers == 0);
}

/**
 * A record that cannot be made fails the import before the attach, and
 * leaves no storage, no record and no used ID behind. A failed BeginCpu
 * destroys the storage it was given.
 */
static void
__RecordFailures(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend, GraphicsShmStorageOperations(), 913);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer = { 0 };
    struct __Export            page;
    uint32_t                   attaches;
    uint32_t                   buffers;

    GraphicsTestOpenClient(service, TEST_IMPORTER, &client);
    __MakePage(0x45, &page);
    attaches = g_graphicsShmHost.AttachCalls;
    buffers = g_graphicsShmHost.LiveBuffers;

    g_graphicsShmHost.FailCreate = true;
    assert(__Import(service, &client, 1, &page.Token, &buffer) != OS_EOK);
    g_graphicsShmHost.FailCreate = false;
    assert(buffer.Slot == 0 && g_graphicsShmHost.AttachCalls == attaches);
    assert(__Progress(service, &client)->State == GraphicsProgressSlotNone);
    assert(g_graphicsShmHost.LiveBuffers == buffers);

    g_graphicsShmHost.FailBegin = true;
    assert(__Import(service, &client, 1, &page.Token, &buffer) != OS_EOK);
    g_graphicsShmHost.FailBegin = false;
    assert(buffer.Slot == 0 && g_graphicsShmHost.AttachCalls == attaches);
    assert(__Progress(service, &client)->State == GraphicsProgressSlotNone);
    assert(g_graphicsShmHost.LiveBuffers == buffers);

    assert(__Import(service, &client, 1, &page.Token, &buffer) == OS_EOK);
    assert(__Progress(service, &client)->State == GraphicsProgressSlotLive);
    assert(g_graphicsShmHost.LiveBuffers == buffers + 1U);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    __Destroy(service, &backend);
    __DropExport(&page);
}

/**
 * The record against wait_jobs, after every submit and every progress tick.
 * The order job only takes part in ordering, so each case decides which jobs
 * are pending by the delays alone.
 */
static void
__FollowsWaitJobs(void)
{
    struct __Fixture         fixture;
    struct GraphicsObjectRef completion;
    struct GraphicsJobSlot*  job;
    const GraphicsProgressRecord_t* record;
    unsigned int             generation;
    uint32_t                 i;

    __CreateFixture(&fixture, 905);
    record = fixture.Reader.Record;
    assert(record->Version == GRAPHICS_PROGRESS_RECORD_VERSION);
    assert(record->Reserved == 0);
    assert(record->SessionGeneration == fixture.Importer.Session.Generation);
    assert(__State(&fixture.Reader) == GraphicsProgressOpen);
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 0, &fixture.Seen);

    // Two contexts. Job 2 ends before job 1, so EndedThrough stays at zero
    // until job 1 ends. Job 5 leaves a gap: IDs 3 and 4 belong to no job, and
    // wait_jobs answers OS_EOK for them once every job below ended.
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 1, 0, 4);
    // AcceptedThrough is in the record when the submit returns, before the
    // module sends the reply.
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 1, &fixture.Seen);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 2, 1, 1);
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 2, &fixture.Seen);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 5, 1, 1);
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 5, &fixture.Seen);
    __TickAndExpect(&fixture.Backend, fixture.Service, &fixture.Importer, &fixture.Reader, 5, 3, &fixture.Seen);
    assert(fixture.Seen.EndedThrough == 0);
    __TickAndExpect(&fixture.Backend, fixture.Service, &fixture.Importer, &fixture.Reader, 5, 3, &fixture.Seen);
    assert(fixture.Seen.EndedThrough == 5);

    // A failed job has ended too.
    fixture.Backend.Execution.Result = OS_EDEVFAULT;
    completion = __ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 6, 0, 1);
    fixture.Backend.Execution.Result = OS_EOK;
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 6, &fixture.Seen);
    __TickAndExpect(&fixture.Backend, fixture.Service, &fixture.Importer, &fixture.Reader, 6, 3, &fixture.Seen);
    GraphicsTestExpectCompletion(fixture.Service, &fixture.Importer, &completion, OS_EOK, OS_EDEVFAULT);
    assert(fixture.Seen.EndedThrough == 6);

    // A session job runs after everything before it and before everything
    // after it, so the list job behind it waits even on another context.
    (void)__SessionJob(fixture.Service, &fixture.Importer, &fixture.Mapping, 7, 2);
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 7, &fixture.Seen);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 8, 1, 0);
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 8, &fixture.Seen);
    __TickAndExpect(&fixture.Backend, fixture.Service, &fixture.Importer, &fixture.Reader, 8, 6, &fixture.Seen);
    assert(fixture.Seen.EndedThrough == 8);

    // A job that hangs keeps the record still. A reset ends it with an
    // error, which the test backend models with a preset result that shows
    // once the device stops hanging.
    fixture.Backend.Execution.Hang = true;
    fixture.Backend.Execution.Result = OS_EDEVFAULT;
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 9, 0, 0);
    fixture.Backend.Execution.Result = OS_EOK;
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 9, &fixture.Seen);
    __TickAndExpect(&fixture.Backend, fixture.Service, &fixture.Importer, &fixture.Reader, 9, 5, &fixture.Seen);
    assert(fixture.Seen.EndedThrough == 8);
    fixture.Backend.Execution.Hang = false;
    __TickAndExpect(&fixture.Backend, fixture.Service, &fixture.Importer, &fixture.Reader, 9, 2, &fixture.Seen);
    assert(fixture.Seen.EndedThrough == 9);

    // A job held in Finishing has stopped on the hardware, but has not
    // ended. Make the libos finish step fail once, as jobs_wait_test does,
    // by changing the generation of the job's own completion.
    completion = __ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 10, 0, 1);
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 10, &fixture.Seen);
    job = GraphicsTestJobEntry(fixture.Service, &fixture.Importer, &completion);
    generation = job->Access.Completion.Generation;
    job->Access.Completion.Generation = generation + 1000;
    for (i = 0; i < 3; i++) {
        (void)GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1);
        __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 10, &fixture.Seen);
    }
    assert(job->State == GraphicsJobFinishing && fixture.Seen.EndedThrough == 9);
    job->Access.Completion.Generation = generation;
    __TickAndExpect(&fixture.Backend, fixture.Service, &fixture.Importer, &fixture.Reader, 10, 1, &fixture.Seen);
    assert(fixture.Seen.EndedThrough == 10);
    assert(__State(&fixture.Reader) == GraphicsProgressOpen);
    __DestroyFixture(&fixture);
}

static void
__OpenProgressRules(void)
{
    struct __Fixture          fixture;
    struct GraphicsTestClient second;
    struct GraphicsCaller     stranger = { .Principal = TEST_STRANGER, .Endpoint = TEST_STRANGER * 10 };
    struct __Export           other;
    struct __Reader           secondReader;
    GrantToken_t              changed;
    GrantToken_t              again;
    GrantToken_t              secondToken;
    uint64_t                  generation = 0;
    uint32_t                  exports;
    uuid_t                    previous;
    oserr_t                   status;

    __CreateFixture(&fixture, 906);
    GraphicsTestOpenClient(fixture.Service, TEST_SECOND, &second);

    // An export that no session imported, and the imported export with
    // another secret. No token is made for either.
    __MakePage(0x51, &other);
    exports = g_graphicsShmHost.ExportCalls;
    memset(&again, 0, sizeof(again));
    assert(__OpenProgress(fixture.Service, &second, &other.Token, &again, &generation) == OS_ENOENT);
    changed = fixture.Page.Token;
    changed.Secret[3] ^= 0x40U;
    assert(__OpenProgress(fixture.Service, &second, &changed, &again, &generation) == OS_ENOENT);
    assert(again.ExportGlobalHandleID == 0 && generation == 0);
    assert(g_graphicsShmHost.ExportCalls == exports);

    // The token of the first reader: for reading only, for its group only,
    // and for the whole page of the record.
    assert(fixture.RecordToken.Options.ResourceType == GrantTokenResourceTypeSHM);
    assert(fixture.RecordToken.Options.Scope == GrantTokenScopeRead);
    assert(fixture.RecordToken.Options.TargetType == GrantTokenTargetTypeSpecific);
    assert(fixture.RecordToken.Options.TargetGlobalHandleID == TEST_READER);
    assert(fixture.RecordToken.Options.Data.SHM.Length >= sizeof(GraphicsProgressRecord_t));
    assert(__TryAttach(&fixture.RecordToken, TEST_SECOND) == OS_EPERMISSIONS);
    assert(__TryAttach(&fixture.RecordToken, TEST_IMPORTER) == OS_EPERMISSIONS);

    // The reader cannot map the record for writing.
    previous = GraphicsShmHostSwitchGroup(TEST_READER);
    status = SHMMap(&fixture.Reader.Handle, 0, fixture.RecordToken.Options.Data.SHM.Length,
        SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    GraphicsShmHostSwitchGroup(previous);
    assert(status == OS_EPERMISSIONS);

    // A repeat gives the same token without a new export.
    exports = g_graphicsShmHost.ExportCalls;
    assert(__OpenProgress(fixture.Service, &fixture.ReaderClient, &fixture.Page.Token, &again, &generation) == OS_EOK);
    assert(memcmp(&again, &fixture.RecordToken, sizeof(again)) == 0);
    assert(generation == fixture.Importer.Session.Generation);
    assert(g_graphicsShmHost.ExportCalls == exports);

    // A second reader gets a token of its own, bound to its own group, and
    // reads the same record.
    assert(__OpenProgress(fixture.Service, &second, &fixture.Page.Token, &secondToken, &generation) == OS_EOK);
    assert(secondToken.ExportGlobalHandleID != fixture.RecordToken.ExportGlobalHandleID);
    assert(secondToken.Options.TargetGlobalHandleID == TEST_SECOND);
    assert(secondToken.Options.Scope == GrantTokenScopeRead);
    assert(__TryAttach(&secondToken, TEST_READER) == OS_EPERMISSIONS);
    __Attach(&secondToken, TEST_SECOND, &secondReader);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 1, 0, 1);
    assert(atomic_load(&secondReader.Record->AcceptedThrough) == 1);
    assert(atomic_load(&fixture.Reader.Record->AcceptedThrough) == 1);
    __Detach(&secondReader);

    // Another caller on the reader's session is refused first.
    assert(GraphicsOpenProgress(fixture.Service, &stranger, &fixture.ReaderClient.Session, &fixture.Page.Token,
        &again, &generation) == OS_EPERMISSIONS);

    // A stopping service gives no token. The private flag reaches the check
    // with an active session, as the import tests do.
    fixture.Service->Stopping = true;
    assert(__OpenProgress(fixture.Service, &fixture.ReaderClient, &fixture.Page.Token, &again,
        &generation) == OS_EBUSY);
    fixture.Service->Stopping = false;

    // A closing reader gives none either. A busy context destroy keeps the
    // second reader's session closing after its tokens were revoked.
    fixture.Backend.BusyDestroy = true;
    exports = g_graphicsShmHost.LiveExports;
    assert(GraphicsSessionClose(fixture.Service, &second.Caller, &second.Session) == OS_EBUSY);
    assert(g_graphicsShmHost.LiveExports == exports - 1U);
    assert(__OpenProgress(fixture.Service, &second, &fixture.Page.Token, &again, &generation) == OS_EBUSY);
    fixture.Backend.BusyDestroy = false;
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 2) == OS_EOK);

    __DropExport(&other);
    __DestroyFixture(&fixture);
}

/**
 * The reader's close and disconnect revoke its token. A mapping it made
 * before keeps working and keeps showing the record. A new reader in the
 * same slot gets a new token.
 */
static void
__ReaderEnds(void)
{
    struct __Fixture          fixture;
    struct GraphicsTestClient reader;
    GrantToken_t              token;
    uint64_t                  generation;
    uint32_t                  exports;

    __CreateFixture(&fixture, 907);
    exports = g_graphicsShmHost.LiveExports;
    assert(GraphicsSessionClose(fixture.Service, &fixture.ReaderClient.Caller,
        &fixture.ReaderClient.Session) == OS_EOK);
    assert(g_graphicsShmHost.LiveExports == exports - 1U);
    assert(__TryAttach(&fixture.RecordToken, TEST_READER) != OS_EOK);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 1, 0, 1);
    assert(atomic_load(&fixture.Reader.Record->AcceptedThrough) == 1);

    // A new session of the same principal is a new reader with a new token.
    GraphicsTestOpenClient(fixture.Service, TEST_READER, &reader);
    assert(__OpenProgress(fixture.Service, &reader, &fixture.Page.Token, &token, &generation) == OS_EOK);
    assert(token.ExportGlobalHandleID != fixture.RecordToken.ExportGlobalHandleID);
    assert(__TryAttach(&token, TEST_READER) == OS_EOK);

    // A disconnect revokes it the same way.
    assert(GraphicsServiceDisconnect(fixture.Service, reader.Caller.Endpoint) == OS_EOK);
    assert(g_graphicsShmHost.LiveExports == exports - 1U);
    assert(__TryAttach(&token, TEST_READER) != OS_EOK);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 2) == OS_EOK);
    __DestroyFixture(&fixture);
}

/**
 * The importer's close waits for its jobs. Only then does the record show
 * Closed with every job ended, every reader token go and the storage go. The
 * reader's mapping keeps the final record.
 */
static void
__ImporterCloses(
    _In_    bool disconnect)
{
    struct __Fixture fixture;
    uint32_t         buffers;
    uint32_t         changes;

    __CreateFixture(&fixture, disconnect ? 909 : 908);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 1, 0, 4);
    __ExpectFollows(fixture.Service, &fixture.Importer, &fixture.Reader, 1, &fixture.Seen);
    if (disconnect) {
        assert(GraphicsServiceDisconnect(fixture.Service, fixture.Importer.Caller.Endpoint) == OS_EBUSY);
    } else {
        assert(GraphicsSessionClose(fixture.Service, &fixture.Importer.Caller,
            &fixture.Importer.Session) == OS_EBUSY);
    }

    // The job runs on. The record is still open and the token still works.
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 3) == OS_EBUSY);
    assert(__State(&fixture.Reader) == GraphicsProgressOpen);
    assert(atomic_load(&fixture.Reader.Record->EndedThrough) == 0);
    assert(__TryAttach(&fixture.RecordToken, TEST_READER) == OS_EOK);

    // The job ends on the fourth tick and the close completes in the same
    // pass. The final values and the state Closed are one change.
    changes = __Changes(&fixture.Reader);
    buffers = g_graphicsShmHost.LiveBuffers;
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    assert(__State(&fixture.Reader) == GraphicsProgressClosed);
    assert(atomic_load(&fixture.Reader.Record->EndedThrough) == 1);
    assert(atomic_load(&fixture.Reader.Record->AcceptedThrough) == 1);
    assert(__Changes(&fixture.Reader) == changes + 1U);
    assert(g_graphicsShmHost.LiveExports == 1);
    assert(__TryAttach(&fixture.RecordToken, TEST_READER) != OS_EOK);
    // The record and the buffer the job read are gone. The mapped buffer
    // went with the first close attempt, as no job used it.
    assert(g_graphicsShmHost.LiveBuffers == buffers - 2U);
    __DestroyFixture(&fixture);
}

/**
 * A stopping service marks the record Stopped at once, also while a job is
 * pending, and a retried destroy counts no new change. Stopped stays once
 * the session has closed.
 */
static void
__ServiceStops(void)
{
    struct __Fixture fixture;
    uint32_t         changes;

    __CreateFixture(&fixture, 910);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 1, 0, 4);
    changes = __Changes(&fixture.Reader);
    assert(GraphicsServiceDestroy(fixture.Service) == OS_EBUSY);
    assert(__State(&fixture.Reader) == GraphicsProgressStopped);
    assert(__Changes(&fixture.Reader) == changes + 1U);
    assert(atomic_load(&fixture.Reader.Record->EndedThrough) == 0);
    assert(GraphicsServiceDestroy(fixture.Service) == OS_EBUSY);
    assert(__Changes(&fixture.Reader) == changes + 1U);

    // The job still ends, and the record shows it. Destroy then succeeds,
    // and the record keeps Stopped.
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 3) == OS_EBUSY);
    assert(atomic_load(&fixture.Reader.Record->EndedThrough) == 0);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    assert(atomic_load(&fixture.Reader.Record->EndedThrough) == 1);
    // The reader's attachment is the only one left, and it still reads the
    // record after the service is gone.
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
    assert(g_graphicsShmHost.LiveTokenAttachments == 1 && g_graphicsShmHost.ActiveSessions == 0);
    assert(__State(&fixture.Reader) == GraphicsProgressStopped);
    __Detach(&fixture.Reader);
    __DropExport(&fixture.Page);
    assert(g_graphicsShmHost.LiveExports == 0 && g_graphicsShmHost.LiveStorage == 0);
}

/**
 * A failed revoke keeps the session closing and the token working. A failed
 * end of CPU access keeps the record. Both are tried again.
 */
static void
__FailedSteps(void)
{
    struct __Fixture fixture;
    oserr_t          status;

    __CreateFixture(&fixture, 911);

    // The reader's close.
    g_graphicsShmHost.FailRevoke = true;
    status = GraphicsSessionClose(fixture.Service, &fixture.ReaderClient.Caller, &fixture.ReaderClient.Session);
    assert(status != OS_EOK && status != OS_EBUSY);
    assert(__TryAttach(&fixture.RecordToken, TEST_READER) == OS_EOK);
    g_graphicsShmHost.FailRevoke = false;
    assert(GraphicsServiceCollect(fixture.Service) == OS_EOK);
    assert(__TryAttach(&fixture.RecordToken, TEST_READER) != OS_EOK);

    // The importer's close: the final state is written once, then the
    // failed steps are tried again.
    GraphicsTestOpenClient(fixture.Service, TEST_READER, &fixture.ReaderClient);
    assert(__OpenProgress(fixture.Service, &fixture.ReaderClient, &fixture.Page.Token, &fixture.RecordToken,
        &(uint64_t) { 0 }) == OS_EOK);
    assert(GraphicsBufferRelease(fixture.Service, &fixture.Importer.Caller, &fixture.Importer.Session,
        &fixture.Imported) == OS_EOK);
    g_graphicsShmHost.FailRevoke = true;
    status = GraphicsSessionClose(fixture.Service, &fixture.Importer.Caller, &fixture.Importer.Session);
    assert(status != OS_EOK && status != OS_EBUSY);
    assert(__State(&fixture.Reader) == GraphicsProgressClosed);
    assert(__TryAttach(&fixture.RecordToken, TEST_READER) == OS_EOK);
    g_graphicsShmHost.FailRevoke = false;
    g_graphicsShmHost.FailEnd = true;
    assert(GraphicsServiceCollect(fixture.Service) != OS_EOK);
    assert(__TryAttach(&fixture.RecordToken, TEST_READER) != OS_EOK);
    g_graphicsShmHost.FailEnd = false;
    assert(GraphicsServiceCollect(fixture.Service) == OS_EOK);
    assert(__State(&fixture.Reader) == GraphicsProgressClosed);
    __DestroyFixture(&fixture);
}

/**
 * The reply carries the generation of the importing session, also when the
 * reader's session has another one, and it equals SessionGeneration in the
 * record. The importer's slot is opened a second time, so its generation is
 * 2 while the reader's is 1.
 */
static void
__GenerationOfImporter(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend, GraphicsShmStorageOperations(), 914);
    struct GraphicsTestClient  importer;
    struct GraphicsTestClient  reader;
    struct GraphicsObjectRef   buffer;
    struct __Export            page;
    struct __Reader            view;
    GrantToken_t               record;
    uint64_t                   generation = 0;

    GraphicsTestOpenClient(service, TEST_IMPORTER, &importer);
    assert(GraphicsSessionClose(service, &importer.Caller, &importer.Session) == OS_EOK);
    GraphicsTestOpenClient(service, TEST_IMPORTER, &importer);
    GraphicsTestOpenClient(service, TEST_READER, &reader);
    assert(importer.Session.Generation != reader.Session.Generation);

    __MakePage(0x71, &page);
    assert(__Import(service, &importer, 1, &page.Token, &buffer) == OS_EOK);
    assert(__OpenProgress(service, &reader, &page.Token, &record, &generation) == OS_EOK);
    assert(generation == importer.Session.Generation);
    __Attach(&record, TEST_READER, &view);
    assert(view.Record->SessionGeneration == generation);
    __Detach(&view);

    assert(GraphicsBufferRelease(service, &importer.Caller, &importer.Session, &buffer) == OS_EOK);
    __Destroy(service, &backend);
    __DropExport(&page);
}

/** One live import of a token in the whole service. */
static void
__OneImportPerToken(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend, GraphicsShmStorageOperations(), 912);
    struct GraphicsTestClient  first;
    struct GraphicsTestClient  second;
    struct GraphicsTestClient  reader;
    struct GraphicsTestJob     job;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   again = { 0 };
    struct GraphicsObjectRef   completion;
    struct __Export            page;
    struct __Export            other;
    GrantToken_t               changed;
    GrantToken_t               record;
    uint64_t                   generation = 0;
    uint32_t                   attaches;

    GraphicsTestOpenClient(service, TEST_IMPORTER, &first);
    GraphicsTestOpenClient(service, TEST_SECOND, &second);
    GraphicsTestOpenClient(service, TEST_READER, &reader);
    __MakePage(0x61, &page);
    __MakePage(0x62, &other);
    assert(__Import(service, &first, 1, &page.Token, &buffer) == OS_EOK);

    // A second import in the same session and in another one, also with
    // another secret: refused before the kernel attach, and no ID is used.
    attaches = g_graphicsShmHost.AttachCalls;
    assert(__Import(service, &first, 2, &page.Token, &again) == OS_EBUSY);
    assert(__Import(service, &second, 1, &page.Token, &again) == OS_EBUSY);
    changed = page.Token;
    changed.Secret[0] ^= 0x01U;
    assert(__Import(service, &second, 1, &changed, &again) == OS_EBUSY);
    assert(again.Slot == 0 && g_graphicsShmHost.AttachCalls == attaches);
    assert(__Import(service, &first, 2, &other.Token, &again) == OS_EOK);
    assert(GraphicsBufferRelease(service, &first.Caller, &first.Session, &again) == OS_EOK);

    // A repeat of the first import still gives the first buffer.
    assert(__Import(service, &first, 1, &page.Token, &again) == OS_EOK);
    assert(GraphicsObjectRefEqual(&buffer, &again));

    // A released import that a job still uses is still live.
    GraphicsTestJobInit(&job, 1, &first.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffer, GraphicsAccessWrite);
    assert(GraphicsTestSubmitFillJob(service, &first, &job, MemoryPageSize(), 0x63, 3, &completion) == OS_EOK);
    assert(GraphicsCompletionRelease(service, &first.Caller, &first.Session, &completion) == OS_EOK);
    assert(GraphicsBufferRelease(service, &first.Caller, &first.Session, &buffer) == OS_EOK);
    assert(__Import(service, &second, 1, &page.Token, &again) == OS_EBUSY);
    assert(__OpenProgress(service, &reader, &page.Token, &record, &generation) == OS_EOK);
    assert(generation == first.Session.Generation);

    // Once the job ended, the storage is gone and the token can be imported
    // again, in another session. open_progress then finds that session.
    assert(GraphicsTestAdvance(&backend, service, 4) == OS_EOK);
    assert(__OpenProgress(service, &reader, &page.Token, &record, &generation) == OS_ENOENT);
    assert(__Import(service, &second, 1, &page.Token, &again) == OS_EOK);
    assert(__OpenProgress(service, &reader, &page.Token, &record, &generation) == OS_EOK);
    assert(generation == second.Session.Generation);
    assert(GraphicsBufferRelease(service, &second.Caller, &second.Session, &again) == OS_EOK);

    __Destroy(service, &backend);
    __DropExport(&page);
    __DropExport(&other);
}

/////////////////////////////////////////////////////////////////////////////
// Waking the readers.

/**
 * What the stand-in of OSFutex saw at the last wake.
 * Count: The wakes since the last reset.
 * Word, Expected, Flags: The parameters of the last wake.
 * Changes, EndedThrough, State: The record when the last wake came.
 * Answer: What the wakes answer, OS_ENOENT when no reader waits.
 */
struct __Wakes {
    uint32_t           Count;
    const void*        Word;
    int                Expected;
    int                Flags;
    uint32_t           Changes;
    uint64_t           EndedThrough;
    uint32_t           State;
    oserr_t            Answer;
};

static struct __Wakes g_wakes;

static oserr_t
__SeeWake(
    _In_ OSFutexParameters_t* parameters,
    _In_ OSAsyncContext_t*    async)
{
    const GraphicsProgressRecord_t* record;

    // The service never waits on a record, and wakes without an async context.
    assert(async == NULL);
    assert(FUTEX_FLAG_ACTION(parameters->Flags) == FUTEX_FLAG_WAKE);
    record = (const GraphicsProgressRecord_t*)((const char*)parameters->Futex0 -
        offsetof(GraphicsProgressRecord_t, Changes));
    g_wakes.Count++;
    g_wakes.Word = parameters->Futex0;
    g_wakes.Expected = parameters->Expected0;
    g_wakes.Flags = parameters->Flags;
    g_wakes.Changes = atomic_load(&record->Changes);
    g_wakes.EndedThrough = atomic_load(&record->EndedThrough);
    g_wakes.State = atomic_load(&record->State);
    return g_wakes.Answer;
}

static void
__WatchWakes(void)
{
    memset(&g_wakes, 0, sizeof(g_wakes));
    g_wakes.Answer = OS_ENOENT;
    GraphicsHostSetFutex(__SeeWake);
}

/** Check that the last wake was of the record's word, after its stores. */
static void
__ExpectWakeAfterStores(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* importer,
    _In_    const struct __Reader*           reader)
{
    assert(g_wakes.Word == &__Progress(service, importer)->Record->Changes);
    assert(g_wakes.Flags == FUTEX_FLAG_WAKE && g_wakes.Expected == INT_MAX);
    assert(g_wakes.Changes == __Changes(reader));
    assert(g_wakes.EndedThrough == atomic_load(&reader->Record->EndedThrough));
    assert(g_wakes.State == __State(reader));
}

/** Advance until the job with requestId has ended and the record shows it. */
static void
__EndJob(
    _InOut_ struct __Fixture* fixture,
    _In_    uint64_t          requestId)
{
    uint32_t ticks;

    for (ticks = 0; ticks < 8; ticks++) {
        if (atomic_load(&fixture->Reader.Record->EndedThrough) >= requestId) {
            return;
        }
        assert(GraphicsTestAdvance(&fixture->Backend, fixture->Service, 1) == OS_EOK);
    }
    assert(atomic_load(&fixture->Reader.Record->EndedThrough) >= requestId);
}

static void
__WakesReaders(void)
{
    struct __Fixture fixture;
    uint32_t         changes;
    uint32_t         logs;
    uint32_t         tick;

    __CreateFixture(&fixture, 915);
    __WatchWakes();

    // An accepted job counts a change and wakes nobody, and a pass without a
    // change wakes nobody either.
    changes = __Changes(&fixture.Reader);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 1, 0, 2);
    assert(__Changes(&fixture.Reader) == changes + 1U && g_wakes.Count == 0);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1) == OS_EOK);
    assert(__Changes(&fixture.Reader) == changes + 1U && g_wakes.Count == 0);

    // The job ends: one wake, after EndedThrough and Changes were stored.
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 2) == OS_EOK);
    assert(atomic_load(&fixture.Reader.Record->EndedThrough) == 1);
    assert(g_wakes.Count == 1 && g_wakes.Changes == changes + 2U);
    __ExpectWakeAfterStores(fixture.Service, &fixture.Importer, &fixture.Reader);

    // A failed wake is logged once for the record, and the record still
    // changes. A wake that finds a waiter is not logged.
    g_wakes.Answer = OS_EOOM;
    logs = atomic_load(&g_fenceLogCalls);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 2, 0, 1);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 2) == OS_EOK);
    assert(atomic_load(&fixture.Reader.Record->EndedThrough) == 2 && g_wakes.Count == 2);
    assert(atomic_load(&g_fenceLogCalls) == logs + 1U);
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 3, 0, 1);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 2) == OS_EOK);
    assert(atomic_load(&fixture.Reader.Record->EndedThrough) == 3 && g_wakes.Count == 3);
    assert(atomic_load(&g_fenceLogCalls) == logs + 1U);
    g_wakes.Answer = OS_EOK;
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 4, 0, 1);
    assert(GraphicsTestAdvance(&fixture.Backend, fixture.Service, 2) == OS_EOK);
    assert(g_wakes.Count == 4 && atomic_load(&g_fenceLogCalls) == logs + 1U);
    g_wakes.Answer = OS_ENOENT;

    // The importer closes: the final values and Closed are one change and
    // one wake.
    assert(GraphicsBufferRelease(fixture.Service, &fixture.Importer.Caller, &fixture.Importer.Session,
        &fixture.Imported) == OS_EOK);
    assert(GraphicsSessionClose(fixture.Service, &fixture.Importer.Caller, &fixture.Importer.Session) == OS_EOK);
    assert(__State(&fixture.Reader) == GraphicsProgressClosed && g_wakes.Count == 5);
    assert(g_wakes.State == GraphicsProgressClosed && g_wakes.Changes == __Changes(&fixture.Reader));
    GraphicsHostSetFutex(NULL);
    __DestroyFixture(&fixture);

    // A stopping service wakes with Stopped, once. The job that ends later
    // wakes again, and the end of the record that shows nothing new does not.
    __CreateFixture(&fixture, 916);
    __WatchWakes();
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 1, 0, 2);
    assert(GraphicsServiceDestroy(fixture.Service) == OS_EBUSY);
    assert(g_wakes.Count == 1 && g_wakes.State == GraphicsProgressStopped);
    __ExpectWakeAfterStores(fixture.Service, &fixture.Importer, &fixture.Reader);
    assert(GraphicsServiceDestroy(fixture.Service) == OS_EBUSY);
    assert(g_wakes.Count == 1);
    // A stopping service answers OS_EBUSY until its last job has ended.
    for (tick = 0; tick < 8 && atomic_load(&fixture.Reader.Record->EndedThrough) == 0; tick++) {
        (void)GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1);
    }
    assert(g_wakes.Count == 2 && g_wakes.EndedThrough == 1 && g_wakes.State == GraphicsProgressStopped);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
    assert(g_wakes.Count == 2);
    GraphicsHostSetFutex(NULL);
    __Detach(&fixture.Reader);
    __DropExport(&fixture.Page);

    // The record is Stopped, and the importer closes while its job runs. The
    // job ends in the pass that ends the record, so the final values are
    // the only change of that pass, and they wake the readers although the
    // state stays Stopped.
    __CreateFixture(&fixture, 919);
    __WatchWakes();
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 1, 0, 2);
    assert(GraphicsServiceDestroy(fixture.Service) == OS_EBUSY);
    assert(g_wakes.Count == 1 && g_wakes.State == GraphicsProgressStopped);
    assert(GraphicsSessionClose(fixture.Service, &fixture.Importer.Caller, &fixture.Importer.Session) == OS_EBUSY);
    for (tick = 0; tick < 8 && atomic_load(&fixture.Reader.Record->EndedThrough) == 0; tick++) {
        (void)GraphicsTestAdvance(&fixture.Backend, fixture.Service, 1);
    }
    assert(g_wakes.Count == 2 && g_wakes.EndedThrough == 1 && g_wakes.State == GraphicsProgressStopped);
    assert(g_wakes.Changes == __Changes(&fixture.Reader));
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
    assert(g_wakes.Count == 2);
    GraphicsHostSetFutex(NULL);
    __Detach(&fixture.Reader);
    __DropExport(&fixture.Page);

    // The job ends before the service stops. The stop wakes with Stopped,
    // and the end of the record right after it shows nothing new, so it
    // wakes nobody.
    __CreateFixture(&fixture, 918);
    __WatchWakes();
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 1, 0, 1);
    __EndJob(&fixture, 1);
    assert(g_wakes.Count == 1);
    GraphicsTestDestroy(fixture.Service, &fixture.Backend);
    assert(g_wakes.Count == 2 && g_wakes.State == GraphicsProgressStopped);
    assert(__State(&fixture.Reader) == GraphicsProgressStopped);
    GraphicsHostSetFutex(NULL);
    __Detach(&fixture.Reader);
    __DropExport(&fixture.Page);
}

// The futex of two processes: Linux futexes on the shared page. Like the
// Vali kernel, a futex without FUTEX_FLAG_PRIVATE is found by its page, the
// deadline is an absolute time on the monotonic clock, a wait whose word
// does not hold the value returns at once (OS_EINTERRUPTED), and a wake that
// finds no waiter answers OS_ENOENT.
static oserr_t
__LinuxFutex(
    _In_ OSFutexParameters_t* parameters,
    _In_ OSAsyncContext_t*    async)
{
    struct timespec until;
    int             private = (parameters->Flags & FUTEX_FLAG_PRIVATE) ? FUTEX_PRIVATE_FLAG : 0;
    long            result;

    assert(async == NULL);
    if (FUTEX_FLAG_ACTION(parameters->Flags) == FUTEX_FLAG_WAKE) {
        result = syscall(SYS_futex, parameters->Futex0, FUTEX_WAKE | private, parameters->Expected0, NULL, NULL, 0);
        assert(result >= 0);
        return result == 0 ? OS_ENOENT : OS_EOK;
    }
    assert(parameters->Deadline != NULL);
    until.tv_sec = (time_t)parameters->Deadline->Seconds;
    until.tv_nsec = (long)parameters->Deadline->Nanoseconds;
    result = syscall(SYS_futex, parameters->Futex0, FUTEX_WAIT_BITSET | private, parameters->Expected0, &until,
        NULL, FUTEX_BITSET_MATCH_ANY);
    if (result == 0) {
        return OS_EOK;
    }
    if (errno == ETIMEDOUT) {
        return OS_ETIMEOUT;
    }
    assert(errno == EAGAIN || errno == EINTR);
    return OS_EINTERRUPTED;
}

static uint64_t
__MonotonicNs(void)
{
    struct timespec now;

    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

/** The rounds the reader process runs, named by the byte the writer sends. */
enum __Round {
    // Read Changes, report it, and wait until the record is woken.
    __RoundWoken = 'w',
    // Read Changes, report it, wait for the writer's next byte, then wait.
    __RoundChangedBefore = 'b',
    // Read Changes and wait with a short deadline that nothing wakes.
    __RoundDeadline = 'd',
    __RoundEnd = 'e'
};

/** What the reader process reports after a wait. */
struct __WaitReport {
    uint32_t Seen;
    oserr_t  Status;
    uint32_t Changes;
    uint64_t EndedThrough;
    uint64_t WaitedNs;
};

// How long the reader waits at most in each round. A wake that is lost
// shows as a wait that lasts until this deadline.
#define __WAIT_LIMIT_NS    UINT64_C(2000000000)
#define __SHORT_DEADLINE_NS UINT64_C(100000000)

static void
__ReaderProcess(
    _In_ const GraphicsProgressRecord_t* record,
    _In_ int                             input,
    _In_ int                             output)
{
    struct __WaitReport report;
    char                round;
    char                go;
    uint64_t            start;
    uint64_t            limit;

    for (;;) {
        assert(read(input, &round, 1) == 1);
        if (round == __RoundEnd) {
            return;
        }
        memset(&report, 0, sizeof(report));
        report.Seen = atomic_load_explicit(&record->Changes, memory_order_acquire);
        limit = round == __RoundDeadline ? __SHORT_DEADLINE_NS : __WAIT_LIMIT_NS;
        if (round != __RoundDeadline) {
            assert(write(output, &report.Seen, sizeof(report.Seen)) == sizeof(report.Seen));
        }
        if (round == __RoundChangedBefore) {
            assert(read(input, &go, 1) == 1);
        }
        start = __MonotonicNs();
        report.Status = BcmDisplayRecordWait(record, report.Seen, start + limit, NULL);
        report.WaitedNs = __MonotonicNs() - start;
        report.Changes = atomic_load_explicit(&record->Changes, memory_order_acquire);
        report.EndedThrough = atomic_load_explicit(&record->EndedThrough, memory_order_acquire);
        assert(write(output, &report, sizeof(report)) == sizeof(report));
    }
}

static void
__WakesOtherProcess(void)
{
    struct __Fixture    fixture;
    struct __WaitReport report;
    uint32_t            seen;
    int                 toReader[2];
    int                 toWriter[2];
    int                 status;
    pid_t               child;
    char                round;
    uint64_t            id;

    __CreateFixture(&fixture, 917);
    GraphicsHostSetFutex(__LinuxFutex);
    assert(pipe(toReader) == 0 && pipe(toWriter) == 0);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        // The reader process keeps only its read-only mapping of the record.
        close(toReader[1]);
        close(toWriter[0]);
        __ReaderProcess(fixture.Reader.Record, toReader[0], toWriter[1]);
        _exit(0);
    }
    close(toReader[0]);
    close(toWriter[1]);

    // Once for each change that ends a job: the job is accepted before the
    // reader reads Changes, and ends while the reader waits or just before.
    for (id = 1; id <= 3; id++) {
        (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, id, 0, 1);
        round = __RoundWoken;
        assert(write(toReader[1], &round, 1) == 1);
        assert(read(toWriter[0], &seen, sizeof(seen)) == sizeof(seen));
        assert(usleep(20000) == 0);
        __EndJob(&fixture, id);
        assert(read(toWriter[0], &report, sizeof(report)) == sizeof(report));
        assert(report.Status == OS_EOK || report.Status == OS_EINTERRUPTED);
        assert(report.Changes == seen + 1U && report.EndedThrough == id);
        assert(report.WaitedNs < __WAIT_LIMIT_NS / 2U);
    }

    // The job ends after the reader read Changes and before it waits. Its
    // wake finds no waiter, and the wait still returns at once.
    (void)__ListJob(fixture.Service, &fixture.Importer, &fixture.Buffer, 4, 0, 1);
    round = __RoundChangedBefore;
    assert(write(toReader[1], &round, 1) == 1);
    assert(read(toWriter[0], &seen, sizeof(seen)) == sizeof(seen));
    __EndJob(&fixture, 4);
    assert(write(toReader[1], &round, 1) == 1);
    assert(read(toWriter[0], &report, sizeof(report)) == sizeof(report));
    assert(report.Status == OS_EINTERRUPTED && report.Changes == seen + 1U && report.EndedThrough == 4);
    assert(report.WaitedNs < __WAIT_LIMIT_NS / 2U);

    // Nothing wakes the record: the deadline ends the wait.
    round = __RoundDeadline;
    assert(write(toReader[1], &round, 1) == 1);
    assert(read(toWriter[0], &report, sizeof(report)) == sizeof(report));
    assert(report.Status == OS_ETIMEOUT && report.Changes == report.Seen);
    assert(report.WaitedNs >= __SHORT_DEADLINE_NS && report.WaitedNs < __WAIT_LIMIT_NS);

    round = __RoundEnd;
    assert(write(toReader[1], &round, 1) == 1);
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(toReader[1]);
    close(toWriter[0]);
    GraphicsHostSetFutex(NULL);
    __DestroyFixture(&fixture);
}

int
main(void)
{
    __FeatureBit();
    __NoRecordWithoutImport();
    __RecordFailures();
    __FollowsWaitJobs();
    __OpenProgressRules();
    __ReaderEnds();
    __ImporterCloses(false);
    __ImporterCloses(true);
    __ServiceStops();
    __FailedSteps();
    __GenerationOfImporter();
    __OneImportPerToken();
    __WakesReaders();
    __WakesOtherProcess();
    printf("graphics progress record tests passed\n");
    return 0;
}
