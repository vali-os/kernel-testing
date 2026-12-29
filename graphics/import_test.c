/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Imported buffers (import_buffer): storage that another process made and
 * shared through a grant token, attached as a buffer of a session. The
 * service uses the native SHM adapter over the host kernel model. The other
 * process is an exporter that runs as its own security group, as the display
 * module does with share_image.
 *
 * Cases:
 * - The feature bit: reported with an Import callback, not without one.
 *   Without the callback the import returns OS_ENOTSUPPORTED.
 * - An import with receiver Any and one bound to the service's group: the
 *   size is the token length, the service keeps the export ID and the secret,
 *   a fill job writes the bytes the exporter then reads, and a GPU mapping
 *   binds the imported storage. Release lets go of the attachment, clears the
 *   kept token, and leaves the exporter's storage alone.
 * - Retries: the same ID and token give the same buffer without a new attach,
 *   also after the exporter revoked the token. Another token, another secret
 *   with the same export ID, or the ID of a created buffer give OS_EPROTOCOL,
 *   and a create with the ID of an imported buffer too. A released import
 *   gives OS_ENOENT, a zero ID OS_EINVALPARAMS.
 * - Token checks: another resource type, a length of zero, a length above
 *   MaxBufferBytes, an offset or a length that is not whole pages, a token
 *   without write access, a token of another receiver, a revoked token and a
 *   failed map. Each leaves no attachment and uses up no ID and no slot. The
 *   checks of the core and of the SHM adapter run before the kernel attach.
 * - Limits: imported bytes count against MaxSessionBytes, and an import needs
 *   a free slot of the buffer table.
 * - A closing session and a stopping service take no import and no create.
 * - A token that starts one page into the exporter's storage: byte 0 of the
 *   buffer is the token's first byte, and its size is the token length.
 * - No client view of an imported buffer.
 * - Lifetime: a job keeps the attachment after release and after the
 *   exporter revoked the token. Session close, disconnect and service
 *   destroy let go of it.
 */
#include "job_fixture.h"
#include "shm_host.h"
#include "../../librt/libddk/graphics/private.h"
#include <ddk/graphics/client_view.h>
#include <ddk/graphics/shm_storage.h>
#include <os/grants.h>
#include <os/memory.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

// Security group of the exporter. Far from the client principals of the
// tests and from GRAPHICS_SHM_HOST_SERVICE_GROUP.
#define TEST_EXPORTER_GROUP 0x4400U

// Principal of the test client.
#define TEST_CLIENT 42U

/** Whether the exporter's token still works. */
enum __TokenState {
    __TokenShared,
    __TokenRevoked
};

/**
 * One piece of storage of the exporter and the token it shares.
 * Handle: The exporter's own attachment, mapped from the start.
 * Token: The token the exporter handed out. Valid while State is Shared.
 */
struct __Export {
    OSHandle_t        Handle;
    GrantToken_t      Token;
    enum __TokenState State;
};

static struct GraphicsService*
__CreateService(
    _Out_   struct GraphicsTestBackend* backend)
{
    struct GraphicsService* service;

    GraphicsShmHostReset();
    memset(backend, 0, sizeof(*backend));
    backend->Storage = GraphicsShmStorageOperations();
    assert(GraphicsTestCreate(backend, 81, &service) == OS_EOK);
    return service;
}

/** Destroy the core and check that the service let go of every attachment. */
static void
__Destroy(
    _In_    struct GraphicsService*           service,
    _In_    const struct GraphicsTestBackend* backend)
{
    GraphicsTestDestroy(service, backend);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);
}

/**
 * Make storage as the exporter and share it with a token. The storage is
 * filled with value, so an import shows that it is not zeroed.
 * @param size Size of the storage in bytes.
 * @param options Token options. Offset and Length must fit the storage.
 */
static void
__MakeExport(
    _In_    size_t                     size,
    _In_    const GrantTokenOptions_t* options,
    _In_    uint8_t                    value,
    _Out_   struct __Export*           exportOut)
{
    SHM_t  parameters = {
        .Key = NULL,
        .Flags = SHM_COMMIT | SHM_CLEAN,
        .Access = SHM_ACCESS_READ | SHM_ACCESS_WRITE,
        .Size = size
    };
    uuid_t previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);

    memset(exportOut, 0, sizeof(*exportOut));
    assert(SHMCreate(&parameters, &exportOut->Handle) == OS_EOK);
    memset(SHMBuffer(&exportOut->Handle), value, size);
    assert(OSGrantTokenCreate(exportOut->Handle.ID, options, &exportOut->Token) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

/** Options of a read and write token for the first length bytes. */
static GrantTokenOptions_t
__Options(
    _In_    enum GrantTokenTargetType target,
    _In_    uuid_t                    receiver,
    _In_    uint32_t                  length)
{
    GrantTokenOptions_t options = { 0 };

    options.ResourceType = GrantTokenResourceTypeSHM;
    options.TargetType = target;
    options.TargetGlobalHandleID = receiver;
    options.Scope = GrantTokenScopeRead | GrantTokenScopeWrite;
    options.Data.SHM.Offset = 0;
    options.Data.SHM.Length = length;
    return options;
}

/** A page of exporter storage with a read and write token for any receiver. */
static void
__MakePage(
    _In_    uint8_t          value,
    _Out_   struct __Export* exportOut)
{
    size_t              page = MemoryPageSize();
    GrantTokenOptions_t options = __Options(GrantTokenTargetTypeAny, UUID_INVALID, (uint32_t)page);

    __MakeExport(page, &options, value, exportOut);
}

/** Revoke the exporter's token, as release_image does. */
static void
__Revoke(
    _InOut_ struct __Export* export)
{
    uuid_t previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);

    assert(OSGrantTokenRevoke(export->Token.ControlHandleID) == OS_EOK);
    export->State = __TokenRevoked;
    GraphicsShmHostSwitchGroup(previous);
}

/** Revoke the token if needed and release the exporter's storage. */
static void
__DropExport(
    _InOut_ struct __Export* export)
{
    uuid_t previous;

    if (export->State == __TokenShared) {
        __Revoke(export);
    }
    previous = GraphicsShmHostSwitchGroup(TEST_EXPORTER_GROUP);
    assert(SHMRelease(&export->Handle) == OS_EOK);
    GraphicsShmHostSwitchGroup(previous);
}

static oserr_t
__Import(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint64_t                         creationId,
    _In_    const GrantToken_t*              token,
    _Out_   struct GraphicsObjectRef*        bufferOut,
    _Out_   uint64_t*                        sizeOut)
{
    return GraphicsBufferImport(service, &client->Caller, &client->Session, creationId, token, bufferOut, sizeOut);
}

/** The private slot of a buffer. The kept token is private, so the test reads it here. */
static struct GraphicsBufferSlot*
__Slot(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    uint32_t                         slot)
{
    struct GraphicsSessionSlot* session;

    assert(GraphicsFindSession(service, &client->Caller, &client->Session, &session) == OS_EOK);
    return &session->Resources.Buffers[slot - 1];
}

/** Check that every byte of the exporter's storage holds value. */
static void
__ExpectExported(
    _In_    struct __Export* export,
    _In_    size_t           length,
    _In_    uint8_t          value)
{
    const uint8_t* bytes = SHMBuffer(&export->Handle);
    size_t         i;

    for (i = 0; i < length; i++) {
        assert(bytes[i] == value);
    }
}

static void
__FeatureBit(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer = { 0 };
    struct __Export            page;
    uint64_t                   size = 0;

    assert(GRAPHICS_FEATURE_IMPORT == UINT64_C(32));
    service = __CreateService(&backend);
    assert((GraphicsServiceFeatures(service) & GRAPHICS_FEATURE_IMPORT) != 0);
    // The SHM storage has client views too, so bit 4 comes with bit 5.
    // graphics-progress-record checks the rules of bit 4.
    assert((GraphicsServiceFeatures(service) & GRAPHICS_FEATURE_PROGRESS) != 0);
    __Destroy(service, &backend);

    // The storage of the test backend has no Import callback.
    GraphicsShmHostReset();
    memset(&backend, 0, sizeof(backend));
    assert(GraphicsTestCreate(&backend, 82, &service) == OS_EOK);
    assert((GraphicsServiceFeatures(service) & GRAPHICS_FEATURE_IMPORT) == 0);
    GraphicsTestOpenClient(service, TEST_CLIENT, &client);
    __MakePage(0x11, &page);
    assert(__Import(service, &client, 1, &page.Token, &buffer, &size) == OS_ENOTSUPPORTED);
    assert(buffer.Slot == 0 && size == 0 && g_graphicsShmHost.AttachCalls == 0);
    __DropExport(&page);
    GraphicsTestDestroy(service, &backend);
}

/**
 * Import one token, check the kept token and the bytes, let a fill job write
 * the storage, bind it for the GPU, and release it again.
 */
static void
__ImportFillAndRelease(
    _In_    enum GrantTokenTargetType target,
    _In_    uuid_t                    receiver)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsTestJob     job;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   mapping;
    struct GraphicsObjectRef   completion;
    struct GraphicsBufferSlot* slot;
    struct __Export            page;
    GrantTokenOptions_t        options;
    size_t                     pageSize = MemoryPageSize();
    uint64_t                   size = 0;

    GraphicsTestOpenClient(service, TEST_CLIENT, &client);
    options = __Options(target, receiver, (uint32_t)pageSize);
    __MakeExport(pageSize, &options, 0x6E, &page);

    assert(__Import(service, &client, 1, &page.Token, &buffer, &size) == OS_EOK);
    assert(buffer.Type == GraphicsObjectBuffer && buffer.Slot != 0 && size == pageSize);
    assert(g_graphicsShmHost.LiveTokenAttachments == 1);
    slot = __Slot(service, &client, buffer.Slot);
    assert(slot->Origin == GraphicsBufferImported);
    assert(slot->Import.ExportGlobalHandleID == page.Token.ExportGlobalHandleID);
    assert(memcmp(slot->Import.Secret, page.Token.Secret, sizeof(page.Token.Secret)) == 0);

    // The storage is not zeroed: the service reads what the exporter wrote.
    GraphicsTestExpectBytes(service, &client, &buffer, pageSize, 0x6E);

    // A GPU mapping binds the imported storage, and a job writes it through
    // the storage callbacks. The exporter sees the bytes in its own mapping.
    mapping = GraphicsTestMapBuffer(service, &client, 1, &buffer);
    assert(backend.Gpu.LiveMappings == 1);
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &mapping, GraphicsAccessWrite);
    assert(GraphicsTestSubmitFillJob(service, &client, &job, pageSize, 0x5A, 0, &completion) == OS_EOK);
    assert(GraphicsTestAdvance(&backend, service, 1) == OS_EOK);
    GraphicsTestExpectCompletion(service, &client, &completion, OS_EOK, OS_EOK);
    __ExpectExported(&page, pageSize, 0x5A);

    // Releasing the buffer and its mapping lets go of the attachment and
    // clears the kept token. The exporter keeps its storage and its token.
    assert(GraphicsCompletionRelease(service, &client.Caller, &client.Session, &completion) == OS_EOK);
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mapping) == OS_EOK);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0 && backend.Gpu.LiveMappings == 0);
    assert(slot->Storage == NULL && slot->Origin == GraphicsBufferCreated);
    assert(slot->Import.ExportGlobalHandleID == 0);
    assert(memcmp(slot->Import.Secret, (uint8_t[16]) { 0 }, sizeof(slot->Import.Secret)) == 0);
    __ExpectExported(&page, pageSize, 0x5A);
    // The exporter's storage, and the session's progress record, which stays
    // until the session closes (graphics-progress-record checks it).
    assert(g_graphicsShmHost.LiveExports == 1 && g_graphicsShmHost.LiveBuffers == 2);

    __DropExport(&page);
    __Destroy(service, &backend);
}

static void
__ImportBothReceivers(void)
{
    __ImportFillAndRelease(GrantTokenTargetTypeAny, UUID_INVALID);
    __ImportFillAndRelease(GrantTokenTargetTypeSpecific, GRAPHICS_SHM_HOST_SERVICE_GROUP);
}

static void
__Retries(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   again;
    struct GraphicsObjectRef   created;
    struct __Export            first;
    struct __Export            second;
    GrantToken_t               changed;
    uint64_t                   size = 0;
    uint64_t                   sizeAgain = 0;
    uint32_t                   attaches;

    GraphicsTestOpenClient(service, TEST_CLIENT, &client);
    __MakePage(0x01, &first);
    __MakePage(0x02, &second);
    assert(__Import(service, &client, 0, &first.Token, &buffer, &size) == OS_EINVALPARAMS);
    assert(__Import(service, &client, 1, &first.Token, &buffer, &size) == OS_EOK);

    // The same ID and token: the same buffer and size, and no second attach.
    attaches = g_graphicsShmHost.AttachCalls;
    assert(__Import(service, &client, 1, &first.Token, &again, &sizeAgain) == OS_EOK);
    assert(GraphicsObjectRefEqual(&buffer, &again) && sizeAgain == size);
    assert(g_graphicsShmHost.AttachCalls == attaches && g_graphicsShmHost.LiveTokenAttachments == 1);

    // Another token with the same ID, or the same export with another secret.
    assert(__Import(service, &client, 1, &second.Token, &again, &sizeAgain) == OS_EPROTOCOL);
    changed = first.Token;
    changed.Secret[7] ^= 0x80U;
    assert(__Import(service, &client, 1, &changed, &again, &sizeAgain) == OS_EPROTOCOL);
    assert(g_graphicsShmHost.AttachCalls == attaches);

    // Created and imported buffers share one sequence of IDs, and neither
    // kind repeats as the other.
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 2, 64, &created) == OS_EOK);
    assert(__Import(service, &client, 2, &first.Token, &again, &sizeAgain) == OS_EPROTOCOL);
    // A created buffer keeps a zero token record. A zero token, which only a
    // caller inside the service could pass, must not match it either.
    memset(&changed, 0, sizeof(changed));
    assert(__Import(service, &client, 2, &changed, &again, &sizeAgain) == OS_EPROTOCOL);
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 1, size, &again) == OS_EPROTOCOL);

    // A retry attaches nothing, so it also works after the exporter revoked
    // the token. The attachment itself stays.
    __Revoke(&first);
    assert(__Import(service, &client, 1, &first.Token, &again, &sizeAgain) == OS_EOK);
    assert(GraphicsObjectRefEqual(&buffer, &again));
    assert(g_graphicsShmHost.LiveTokenAttachments == 1);

    // A released import is gone, and so is an ID that made nothing.
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    assert(__Import(service, &client, 1, &first.Token, &again, &sizeAgain) == OS_ENOENT);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);
    assert(__Import(service, &client, 3, &second.Token, &again, &sizeAgain) == OS_EOK);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &again) == OS_EOK);

    __DropExport(&first);
    __DropExport(&second);
    __Destroy(service, &backend);
}

// The creation ID of the next import of __ImportFails. Each call uses one.
static uint64_t g_nextFailingId = 1;

/**
 * Import a token that must fail with expected. Check that nothing is left
 * and that the ID and the slot were not used up: an import of a good token
 * with the same ID works afterwards.
 * @param attaches Whether the kernel attach may run before the failure.
 */
static void
__ImportFails(
    _In_    struct GraphicsService*          service,
    _In_    const struct GraphicsTestClient* client,
    _In_    const GrantToken_t*              token,
    _In_    oserr_t                          expected,
    _In_    bool                             attaches)
{
    struct GraphicsObjectRef buffer = { 0 };
    struct GraphicsObjectRef good;
    struct __Export          page;
    uint64_t                 size = 0;
    uint32_t                 attachCalls = g_graphicsShmHost.AttachCalls;

    assert(__Import(service, client, g_nextFailingId, token, &buffer, &size) == expected);
    assert(buffer.Slot == 0 && buffer.Generation == 0 && size == 0);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);
    assert(g_graphicsShmHost.AttachCalls == attachCalls + (attaches ? 1U : 0U));

    __MakePage(0x44, &page);
    assert(__Import(service, client, g_nextFailingId, &page.Token, &good, &size) == OS_EOK);
    assert(good.Slot == 1);
    g_nextFailingId++;
    assert(GraphicsBufferRelease(service, &client->Caller, &client->Session, &good) == OS_EOK);
    assert(GraphicsServiceCollect(service) == OS_EOK);
    __DropExport(&page);
}

static void
__TokenChecks(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service;
    struct GraphicsTestClient  client;
    struct __Export            page;
    struct __Export            large;
    struct __Export            other;
    GrantTokenOptions_t        options;
    GrantToken_t               token;
    size_t                     pageSize = MemoryPageSize();

    service = __CreateService(&backend);
    GraphicsTestOpenClient(service, TEST_CLIENT, &client);
    __MakePage(0x21, &page);

    // Fields the core checks before anything else. The token is changed
    // after the export, so the kernel would refuse it too, but it must not
    // be asked.
    token = page.Token;
    token.Options.ResourceType = GrantTokenResourceTypeProvider;
    __ImportFails(service, &client, &token, OS_EINVALPARAMS, false);
    token = page.Token;
    token.Options.Data.SHM.Length = 0;
    __ImportFails(service, &client, &token, OS_EINVALPARAMS, false);

    // A length above MaxBufferBytes (4096 in the test limits), from a real
    // export, so only the check of the core can refuse it.
    options = __Options(GrantTokenTargetTypeAny, UUID_INVALID, (uint32_t)(2U * pageSize));
    __MakeExport(2U * pageSize, &options, 0x22, &large);
    __ImportFails(service, &client, &large.Token, OS_EINVALPARAMS, false);
    __DropExport(&large);

    // Checks of the SHM adapter: whole pages and read and write access. Each
    // token is a real export, so only the adapter can refuse it before the
    // kernel attach.
    options = __Options(GrantTokenTargetTypeAny, UUID_INVALID, 100U);
    __MakeExport(pageSize, &options, 0x23, &other);
    __ImportFails(service, &client, &other.Token, OS_EINVALPARAMS, false);
    __DropExport(&other);
    options = __Options(GrantTokenTargetTypeAny, UUID_INVALID, (uint32_t)pageSize);
    options.Data.SHM.Offset = 512U;
    __MakeExport(2U * pageSize, &options, 0x24, &other);
    __ImportFails(service, &client, &other.Token, OS_EINVALPARAMS, false);
    __DropExport(&other);
    options = __Options(GrantTokenTargetTypeAny, UUID_INVALID, (uint32_t)pageSize);
    options.Scope = GrantTokenScopeRead;
    __MakeExport(pageSize, &options, 0x25, &other);
    __ImportFails(service, &client, &other.Token, OS_EPERMISSIONS, false);
    __DropExport(&other);

    // The kernel refuses a token of another receiver and a revoked one.
    options = __Options(GrantTokenTargetTypeSpecific, TEST_CLIENT, (uint32_t)pageSize);
    __MakeExport(pageSize, &options, 0x26, &other);
    __ImportFails(service, &client, &other.Token, OS_EPERMISSIONS, true);
    __DropExport(&other);
    __MakePage(0x27, &other);
    __Revoke(&other);
    __ImportFails(service, &client, &other.Token, OS_EINVALPARAMS, true);
    __DropExport(&other);

    // A failed map releases the attachment again.
    g_graphicsShmHost.FailMap = true;
    __ImportFails(service, &client, &page.Token, OS_EOOM, true);
    assert(!g_graphicsShmHost.FailMap);

    __DropExport(&page);
    __Destroy(service, &backend);
}

static void
__Limits(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffers[4];
    struct GraphicsObjectRef   extra;
    struct __Export            pages[3];
    uint64_t                   size;
    uint32_t                   i;

    GraphicsTestOpenClient(service, TEST_CLIENT, &client);
    for (i = 0; i < 3; i++) {
        __MakePage((uint8_t)(0x30 + i), &pages[i]);
    }

    // Two pages fill MaxSessionBytes (8192 in the test limits). The service
    // makes no storage for them, but they count like created buffers.
    assert(__Import(service, &client, 1, &pages[0].Token, &buffers[0], &size) == OS_EOK);
    assert(__Import(service, &client, 2, &pages[1].Token, &buffers[1], &size) == OS_EOK);
    assert(__Import(service, &client, 3, &pages[2].Token, &extra, &size) == OS_EBUSY);
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 3, 1, &extra) == OS_EBUSY);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffers[1]) == OS_EOK);
    assert(__Import(service, &client, 3, &pages[2].Token, &buffers[1], &size) == OS_EOK);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffers[0]) == OS_EOK);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffers[1]) == OS_EOK);

    // A full buffer table (4 slots in the test limits) leaves no slot.
    for (i = 0; i < 4; i++) {
        assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 10 + i, 1, &buffers[i]) == OS_EOK);
    }
    assert(__Import(service, &client, 20, &pages[0].Token, &extra, &size) == OS_EBUSY);
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);
    for (i = 0; i < 4; i++) {
        assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffers[i]) == OS_EOK);
    }

    for (i = 0; i < 3; i++) {
        __DropExport(&pages[i]);
    }
    __Destroy(service, &backend);
}

/**
 * A session that is closing and a service that is stopping take no new
 * buffer, neither an import nor a create, and the import attaches nothing.
 * A busy context destroy keeps the session closing, so it can still be
 * found. Service destroy also marks every session closing, so the stopping
 * case sets only the private flag to reach that check with an active
 * session, as the mapping and client view tests do.
 */
static void
__ClosingAndStopping(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer = { 0 };
    struct GraphicsSessionInfo info;
    struct __Export            page;
    uint64_t                   size = 0;

    GraphicsTestOpenClient(service, TEST_CLIENT, &client);
    __MakePage(0x71, &page);
    backend.BusyDestroy = true;
    assert(GraphicsSessionClose(service, &client.Caller, &client.Session) == OS_EBUSY);
    assert(GraphicsSessionQuery(service, &client.Caller, &client.Session, &info) == OS_EOK && info.Closing);
    assert(__Import(service, &client, 1, &page.Token, &buffer, &size) == OS_EBUSY);
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 1, 64, &buffer) == OS_EBUSY);
    assert(buffer.Slot == 0 && size == 0 && g_graphicsShmHost.AttachCalls == 0);
    backend.BusyDestroy = false;
    assert(GraphicsServiceCollect(service) == OS_EOK);

    GraphicsTestOpenClient(service, TEST_CLIENT + 1U, &client);
    service->Stopping = true;
    assert(__Import(service, &client, 1, &page.Token, &buffer, &size) == OS_EBUSY);
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session, 1, 64, &buffer) == OS_EBUSY);
    assert(buffer.Slot == 0 && size == 0 && g_graphicsShmHost.AttachCalls == 0);
    __DropExport(&page);
    __Destroy(service, &backend);
}

/**
 * A token that starts one page into the exporter's storage: the buffer's
 * byte 0 is the token's first byte and its size is the token length. The
 * kernel counts the offsets of a token attachment from the start of the
 * token (SHMViewCreate and SHMViewMap in kernel/memory/shm/view.c), and the
 * host model does the same.
 */
static void
__TokenWithOffset(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct __Export            range;
    GrantTokenOptions_t        options;
    size_t                     pageSize = MemoryPageSize();
    uint8_t*                   exported;
    uint8_t                    bytes[4096];
    uint64_t                   size = 0;
    size_t                     i;

    assert(pageSize == sizeof(bytes));
    GraphicsTestOpenClient(service, TEST_CLIENT, &client);
    options = __Options(GrantTokenTargetTypeAny, UUID_INVALID, (uint32_t)pageSize);
    options.Data.SHM.Offset = (uint32_t)pageSize;
    __MakeExport(3U * pageSize, &options, 0x11, &range);
    exported = SHMBuffer(&range.Handle);
    for (i = 0; i < pageSize; i++) {
        exported[pageSize + i] = (uint8_t)(i * 7U + 3U);
    }

    assert(__Import(service, &client, 1, &range.Token, &buffer, &size) == OS_EOK);
    assert(size == pageSize);
    assert(GraphicsBufferRead(service, &client.Caller, &client.Session, &buffer, 0, bytes, sizeof(bytes)) == OS_EOK);
    for (i = 0; i < pageSize; i++) {
        assert(bytes[i] == (uint8_t)(i * 7U + 3U));
    }
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    __DropExport(&range);
    __Destroy(service, &backend);
}

static void
__NoClientView(void)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsObjectRef   buffer;
    struct GraphicsClientView  view = { 0 };
    struct __Export            page;
    uint64_t                   size;
    uint32_t                   exports;

    GraphicsTestOpenClient(service, TEST_CLIENT, &client);
    __MakePage(0x51, &page);
    assert(__Import(service, &client, 1, &page.Token, &buffer, &size) == OS_EOK);
    exports = g_graphicsShmHost.ExportCalls;
    assert(GraphicsBufferExportClientView(service, &client.Caller, &client.Session, &buffer,
        GraphicsClientViewRead, &view) == OS_ENOTSUPPORTED);
    assert(g_graphicsShmHost.ExportCalls == exports && view.Size == 0);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    __DropExport(&page);
    __Destroy(service, &backend);
}

/** How a lifetime case lets go of the session's buffers. */
enum __DropKind {
    __DropSessionClose,
    __DropDisconnect,
    __DropServiceDestroy
};

/**
 * A pending job keeps the attachment after release and after a revoke. Then
 * one of the session ends lets go of it once the job has ended.
 */
static void
__Lifetime(
    _In_    enum __DropKind kind)
{
    struct GraphicsTestBackend backend;
    struct GraphicsService*    service = __CreateService(&backend);
    struct GraphicsTestClient  client;
    struct GraphicsTestJob     job;
    struct GraphicsObjectRef   buffer;
    struct GraphicsObjectRef   kept;
    struct GraphicsObjectRef   completion;
    struct __Export            pages[2];
    size_t                     pageSize = MemoryPageSize();
    uint64_t                   size;

    GraphicsTestOpenClient(service, TEST_CLIENT, &client);
    __MakePage(0x61, &pages[0]);
    __MakePage(0x62, &pages[1]);
    assert(__Import(service, &client, 1, &pages[0].Token, &buffer, &size) == OS_EOK);
    assert(__Import(service, &client, 2, &pages[1].Token, &kept, &size) == OS_EOK);

    // The job runs for three ticks and writes the first import.
    GraphicsTestJobInit(&job, 1, &client.Contexts[0]);
    GraphicsTestJobAccess(&job, &buffer, GraphicsAccessWrite);
    assert(GraphicsTestSubmitFillJob(service, &client, &job, pageSize, 0x63, 3, &completion) == OS_EOK);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    __Revoke(&pages[0]);
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(g_graphicsShmHost.LiveTokenAttachments == 2);
    assert(GraphicsTestAdvance(&backend, service, 4) == OS_EOK);
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(g_graphicsShmHost.LiveTokenAttachments == 1);
    __ExpectExported(&pages[0], pageSize, 0x63);

    // The second import goes with the session.
    switch (kind) {
        case __DropSessionClose:
            assert(GraphicsSessionClose(service, &client.Caller, &client.Session) == OS_EOK);
            break;
        case __DropDisconnect:
            assert(GraphicsServiceDisconnect(service, client.Caller.Endpoint) == OS_EOK);
            break;
        case __DropServiceDestroy:
            __Destroy(service, &backend);
            service = NULL;
            break;
    }
    assert(g_graphicsShmHost.LiveTokenAttachments == 0);
    __ExpectExported(&pages[1], pageSize, 0x62);
    __DropExport(&pages[0]);
    __DropExport(&pages[1]);
    if (service != NULL) {
        __Destroy(service, &backend);
    }
}

int
main(void)
{
    __FeatureBit();
    __ImportBothReceivers();
    __Retries();
    __TokenChecks();
    __Limits();
    __ClosingAndStopping();
    __TokenWithOffset();
    __NoClientView();
    __Lifetime(__DropSessionClose);
    __Lifetime(__DropDisconnect);
    __Lifetime(__DropServiceDestroy);
    printf("graphics import tests passed\n");
    return 0;
}
