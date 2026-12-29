/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend.h"
#include "../../librt/libddk/graphics/private.h"
#include <ddk/graphics/mapping.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

/** One authenticated client with its own session. */
struct __Client {
    struct GraphicsCaller Caller;
    struct GraphicsSessionRef Session;
};

static struct __Client
__OpenClient(
    _In_    struct GraphicsService* service,
    _In_    uint64_t                identity)
{
    struct __Client client = { .Caller = { identity, identity * 10 } };

    assert(GraphicsSessionOpen(service, &client.Caller, 1, GRAPHICS_COMMON_VERSION,
        GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_MAPPINGS, &client.Session, &(GrantToken_t) { 0 }) == OS_EOK);
    return client;
}

static struct GraphicsObjectRef
__CreateBuffer(
    _In_    struct GraphicsService* service,
    _In_    const struct __Client*  client,
    _In_    uint64_t                creationId,
    _In_    uint64_t                size)
{
    struct GraphicsObjectRef buffer;

    assert(GraphicsBufferCreate(service, &client->Caller, &client->Session,
        creationId, size, &buffer) == OS_EOK);
    return buffer;
}

static struct GraphicsObjectRef
__Map(
    _In_    struct GraphicsService*         service,
    _In_    const struct __Client*          client,
    _In_    uint64_t                        creationId,
    _In_    const struct GraphicsObjectRef* buffer,
    _Out_   struct GraphicsMappingInfo*     infoOut)
{
    struct GraphicsObjectRef mapping;

    assert(GraphicsMappingCreate(service, &client->Caller, &client->Session,
        creationId, buffer, &mapping, infoOut) == OS_EOK);
    assert(mapping.Type == GraphicsObjectMapping);
    return mapping;
}

static bool
__SameInfo(
    _In_    const struct GraphicsMappingInfo* left,
    _In_    const struct GraphicsMappingInfo* right)
{
    return left->Address == right->Address && left->Length == right->Length &&
        GraphicsObjectRefEqual(&left->Buffer, &right->Buffer);
}

/** A usable V3D address: nonzero, page aligned and inside 32 bits. */
static void
__CheckAddress(
    _In_    const struct GraphicsMappingInfo* info)
{
    assert(info->Address != 0);
    assert(info->Address % GRAPHICS_TEST_GPU_PAGE == 0);
    assert(info->Length != 0 && info->Address < GRAPHICS_TEST_GPU_LIMIT);
    assert(info->Length <= GRAPHICS_TEST_GPU_LIMIT - info->Address);
}

static bool
__Disjoint(
    _In_    const struct GraphicsMappingInfo* left,
    _In_    const struct GraphicsMappingInfo* right)
{
    return left->Address + left->Length <= right->Address ||
        right->Address + right->Length <= left->Address;
}

static void
__CheckQuery(
    _In_    struct GraphicsService*           service,
    _In_    const struct __Client*            client,
    _In_    const struct GraphicsObjectRef*   mapping,
    _In_    const struct GraphicsMappingInfo* expected)
{
    struct GraphicsMappingInfo info;

    assert(GraphicsMappingQuery(service, &client->Caller, &client->Session,
        mapping, &info) == OS_EOK);
    assert(__SameInfo(&info, expected));
}

static void
__Destroy(
    _In_    struct GraphicsService*           service,
    _In_    const struct GraphicsTestBackend* backend)
{
    assert(GraphicsServiceDestroy(service) == OS_EOK);
    assert(backend->LiveContexts == 0);
    assert(backend->Memory.LiveBuffers == 0);
    assert(backend->Execution.LiveJobs == 0);
    assert(backend->Gpu.LiveMappings == 0);
}

static void
__CreateQueryRelease(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client client;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef mapping;
    struct GraphicsMappingInfo info;
    struct GraphicsMappingInfo unused = { 0 };
    uint8_t bytes[100];

    assert(GraphicsTestCreate(&backend, 61, &service) == OS_EOK);
    assert(GraphicsServiceFeatures(service) ==
        (GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_MAPPINGS));
    client = __OpenClient(service, 1);
    buffer = __CreateBuffer(service, &client, 1, 100);
    mapping = __Map(service, &client, 1, &buffer, &info);
    __CheckAddress(&info);
    assert(info.Length == 100 && GraphicsObjectRefEqual(&info.Buffer, &buffer));
    assert(backend.Gpu.BindCalls == 1 && backend.Gpu.LiveMappings == 1);
    __CheckQuery(service, &client, &mapping, &info);

    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mapping) == OS_EOK);
    assert(backend.Gpu.UnbindCalls == 1 && backend.Gpu.LiveMappings == 0);
    assert(GraphicsMappingQuery(service, &client.Caller, &client.Session,
        &mapping, &unused) == OS_ENOENT);
    assert(unused.Address == 0);
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mapping) == OS_ENOENT);

    // The buffer itself is unaffected by mapping and unmapping it.
    assert(GraphicsBufferRead(service, &client.Caller, &client.Session,
        &buffer, 0, bytes, sizeof(bytes)) == OS_EOK);
    __Destroy(service, &backend);
}

static void
__CreationReplay(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client client;
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef second;
    struct GraphicsObjectRef retry;
    struct GraphicsObjectRef unused = { 0 };
    struct GraphicsObjectRef buffers[2];
    struct GraphicsMappingInfo firstInfo;
    struct GraphicsMappingInfo secondInfo;
    struct GraphicsMappingInfo retryInfo;

    assert(GraphicsTestCreate(&backend, 62, &service) == OS_EOK);
    client = __OpenClient(service, 1);
    buffers[0] = __CreateBuffer(service, &client, 1, 64);
    buffers[1] = __CreateBuffer(service, &client, 2, 64);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        0, &buffers[0], &unused, &retryInfo) == OS_EINVALPARAMS);

    // A failed bind uses no creation ID. The same ID works once Bind succeeds.
    backend.Gpu.FailBind = true;
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        1, &buffers[0], &unused, &retryInfo) == OS_EOOM);
    assert(unused.Generation == 0);
    backend.Gpu.FailBind = false;
    first = __Map(service, &client, 1, &buffers[0], &firstInfo);

    // An identical retry returns the same result without binding again.
    retry = __Map(service, &client, 1, &buffers[0], &retryInfo);
    assert(GraphicsObjectRefEqual(&retry, &first) && __SameInfo(&retryInfo, &firstInfo));
    assert(backend.Gpu.BindCalls == 2 && backend.Gpu.LiveMappings == 1);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        1, &buffers[1], &unused, &retryInfo) == OS_EPROTOCOL);

    // A rejected create on an already mapped buffer also uses no ID.
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        2, &buffers[0], &unused, &retryInfo) == OS_EBUSY);
    second = __Map(service, &client, 2, &buffers[1], &secondInfo);

    // An older ID still returns its live mapping, also after the buffer's own
    // reference is gone. The retry compares against the stored buffer reference.
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffers[0]) == OS_EOK);
    retry = __Map(service, &client, 1, &buffers[0], &retryInfo);
    assert(GraphicsObjectRefEqual(&retry, &first) && __SameInfo(&retryInfo, &firstInfo));

    // Released IDs and IDs at or below the last one cannot create anything.
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &first) == OS_EOK);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        1, &buffers[0], &unused, &retryInfo) == OS_ENOENT);
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &second) == OS_EOK);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        2, &buffers[1], &unused, &retryInfo) == OS_ENOENT);
    retry = __Map(service, &client, 3, &buffers[1], &retryInfo);
    assert(retry.Generation != second.Generation);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        2, &buffers[1], &unused, &retryInfo) == OS_ENOENT);
    assert(unused.Generation == 0 && backend.Gpu.BindCalls == 4);
    __Destroy(service, &backend);
}

static void
__ReferenceChecks(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client first;
    struct __Client second;
    struct GraphicsObjectRef firstBuffer;
    struct GraphicsObjectRef secondBuffer;
    struct GraphicsObjectRef firstMapping;
    struct GraphicsObjectRef secondMapping;
    struct GraphicsObjectRef context;
    struct GraphicsObjectRef invalid;
    struct GraphicsObjectRef unused = { 0 };
    struct GraphicsMappingInfo info;

    assert(GraphicsTestCreate(&backend, 63, &service) == OS_EOK);
    first = __OpenClient(service, 1);
    second = __OpenClient(service, 2);
    firstBuffer = __CreateBuffer(service, &first, 1, 64);
    secondBuffer = __CreateBuffer(service, &second, 1, 64);
    firstMapping = __Map(service, &first, 1, &firstBuffer, &info);
    secondMapping = __Map(service, &second, 1, &secondBuffer, &info);
    assert(firstMapping.Slot == secondMapping.Slot);
    assert(firstMapping.Generation != secondMapping.Generation);

    // A reference from another session never resolves, and a session can only
    // be used by the caller that opened it.
    assert(GraphicsMappingQuery(service, &first.Caller, &first.Session,
        &secondMapping, &info) == OS_ENOENT);
    assert(GraphicsMappingQuery(service, &second.Caller, &first.Session,
        &firstMapping, &info) == OS_EPERMISSIONS);
    assert(GraphicsMappingRelease(service, &second.Caller, &first.Session,
        &firstMapping) == OS_EPERMISSIONS);
    assert(GraphicsMappingCreate(service, &first.Caller, &first.Session,
        2, &secondBuffer, &unused, &info) == OS_ENOENT);

    // The stored type must match. A buffer, context or mapping reference cannot
    // be used in place of one of the others.
    assert(GraphicsContextCreate(service, &first.Caller, &first.Session,
        1, 0, &context) == OS_EOK);
    assert(GraphicsMappingQuery(service, &first.Caller, &first.Session,
        &firstBuffer, &info) == OS_ENOENT);
    assert(GraphicsMappingRelease(service, &first.Caller, &first.Session,
        &context) == OS_ENOENT);
    assert(GraphicsBufferRelease(service, &first.Caller, &first.Session,
        &firstMapping) == OS_ENOENT);
    assert(GraphicsMappingCreate(service, &first.Caller, &first.Session,
        2, &firstMapping, &unused, &info) == OS_ENOENT);
    invalid = firstMapping;
    invalid.Type = GraphicsObjectBuffer;
    assert(GraphicsMappingQuery(service, &first.Caller, &first.Session,
        &invalid, &info) == OS_ENOENT);
    invalid = firstMapping;
    invalid.Slot = 0;
    assert(GraphicsMappingQuery(service, &first.Caller, &first.Session,
        &invalid, &info) == OS_ENOENT);
    invalid.Slot = UINT32_MAX;
    assert(GraphicsMappingRelease(service, &first.Caller, &first.Session,
        &invalid) == OS_ENOENT);

    // A reused table entry gets a new generation. The old reference stays dead.
    assert(GraphicsMappingRelease(service, &first.Caller, &first.Session, &firstMapping) == OS_EOK);
    invalid = __Map(service, &first, 2, &firstBuffer, &info);
    assert(invalid.Slot == firstMapping.Slot && invalid.Generation != firstMapping.Generation);
    assert(GraphicsMappingQuery(service, &first.Caller, &first.Session,
        &firstMapping, &info) == OS_ENOENT);
    assert(GraphicsMappingRelease(service, &first.Caller, &first.Session,
        &firstMapping) == OS_ENOENT);
    __CheckQuery(service, &first, &invalid, &info);
    __Destroy(service, &backend);
}

static void
__SessionLimit(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client first;
    struct __Client second;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef mappings[4];
    struct GraphicsObjectRef otherBuffer;
    struct GraphicsObjectRef unused = { 0 };
    struct GraphicsMappingInfo info;
    uint32_t i;

    // MaxBuffers is 4. A buffer has at most one mapping, so the mapping table
    // of a session can hold one mapping for every buffer it can own.
    assert(GraphicsTestCreate(&backend, 64, &service) == OS_EOK);
    first = __OpenClient(service, 1);
    second = __OpenClient(service, 2);
    for (i = 0; i < 4; i++) {
        buffers[i] = __CreateBuffer(service, &first, i + 1, 64);
        mappings[i] = __Map(service, &first, i + 1, &buffers[i], &info);
    }
    assert(backend.Gpu.LiveMappings == 4);
    assert(GraphicsMappingCreate(service, &first.Caller, &first.Session,
        5, &buffers[0], &unused, &info) == OS_EBUSY);
    assert(unused.Generation == 0 && backend.Gpu.BindCalls == 4);

    // The limit is per session. Another session maps its own buffers freely.
    otherBuffer = __CreateBuffer(service, &second, 1, 64);
    (void)__Map(service, &second, 1, &otherBuffer, &info);
    assert(backend.Gpu.LiveMappings == 5);

    // Releasing one mapping makes room for a new mapping of that buffer.
    assert(GraphicsMappingRelease(service, &first.Caller, &first.Session, &mappings[2]) == OS_EOK);
    mappings[2] = __Map(service, &first, 5, &buffers[2], &info);
    __Destroy(service, &backend);
}

static void
__BindFailureLeavesNothing(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client client;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef mapping = { 0 };
    struct GraphicsMappingInfo info = { 0 };

    assert(GraphicsTestCreate(&backend, 65, &service) == OS_EOK);
    client = __OpenClient(service, 1);
    buffer = __CreateBuffer(service, &client, 1, 4096);
    backend.Gpu.FailBind = true;
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        1, &buffer, &mapping, &info) == OS_EOOM);
    assert(mapping.Generation == 0 && info.Address == 0);
    assert(backend.Gpu.BindCalls == 1 && backend.Gpu.LiveMappings == 0);
    assert(backend.Gpu.UnbindCalls == 0);

    // Nothing holds the buffer, so releasing it destroys the storage at once
    // and returns its bytes to the session quota.
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    assert(backend.Memory.LiveBuffers == 0);
    buffer = __CreateBuffer(service, &client, 2, 4096);
    (void)__CreateBuffer(service, &client, 3, 4096);

    // The failed create did not use the ID or a table entry.
    backend.Gpu.FailBind = false;
    mapping = __Map(service, &client, 1, &buffer, &info);
    assert(mapping.Slot == 1);
    __Destroy(service, &backend);
}

static void
__UnbindFailureRetried(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client client;
    struct GraphicsObjectRef buffers[2];
    struct GraphicsObjectRef first;
    struct GraphicsObjectRef unused = { 0 };
    struct GraphicsMappingInfo firstInfo;
    struct GraphicsMappingInfo secondInfo;
    struct GraphicsMappingInfo info;

    assert(GraphicsTestCreate(&backend, 66, &service) == OS_EOK);
    client = __OpenClient(service, 1);
    buffers[0] = __CreateBuffer(service, &client, 1, 64);
    buffers[1] = __CreateBuffer(service, &client, 2, 64);
    first = __Map(service, &client, 1, &buffers[0], &firstInfo);

    // Release succeeds even though Unbind fails. The reference is gone, but
    // the address stays bound and reserved in the backend.
    backend.Gpu.FailUnbind = true;
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &first) == OS_EOK);
    assert(GraphicsMappingQuery(service, &client.Caller, &client.Session,
        &first, &info) == OS_ENOENT);
    assert(backend.Gpu.UnbindCalls == 1 && backend.Gpu.LiveMappings == 1);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        2, &buffers[0], &unused, &info) == OS_EBUSY);

    // A new mapping never gets the address that is still bound.
    (void)__Map(service, &client, 2, &buffers[1], &secondInfo);
    assert(__Disjoint(&firstInfo, &secondInfo));

    // Collection retries only Unbind, and keeps failing until it succeeds.
    assert(GraphicsServiceCollect(service) == OS_EDEVFAULT);
    assert(backend.Gpu.UnbindCalls == 2 && backend.Gpu.LiveMappings == 2);
    backend.Gpu.FailUnbind = false;
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(backend.Gpu.UnbindCalls == 3 && backend.Gpu.LiveMappings == 1);
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(backend.Gpu.UnbindCalls == 3);
    (void)__Map(service, &client, 3, &buffers[0], &info);
    assert(__Disjoint(&info, &secondInfo));
    __Destroy(service, &backend);
}

static void
__BufferReleaseWhileMapped(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client client;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef mapping;
    struct GraphicsObjectRef unused;
    struct GraphicsMappingInfo info;
    struct GraphicsBufferInfo bufferInfo;
    uint8_t bytes[64];

    assert(GraphicsTestCreate(&backend, 67, &service) == OS_EOK);
    client = __OpenClient(service, 1);
    buffer = __CreateBuffer(service, &client, 1, 4096);
    memset(bytes, 0x5a, sizeof(bytes));
    assert(GraphicsBufferWrite(service, &client.Caller, &client.Session,
        &buffer, 0, bytes, sizeof(bytes)) == OS_EOK);
    mapping = __Map(service, &client, 1, &buffer, &info);

    // The buffer reference goes away, but the mapping keeps the storage and
    // its quota charge. The mapping still reports the original buffer.
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    assert(GraphicsBufferQuery(service, &client.Caller, &client.Session,
        &buffer, &bufferInfo) == OS_ENOENT);
    assert(backend.Memory.LiveBuffers == 1);
    __CheckQuery(service, &client, &mapping, &info);

    // The storage is alive, but the buffer was released. A retry of its
    // creation ID is refused like any released ID and creates nothing. A retry
    // with another size is a changed retry, which is checked first.
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session,
        1, 4096, &unused) == OS_ENOENT);
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session,
        1, 64, &unused) == OS_EPROTOCOL);
    assert(backend.Memory.CreateCalls == 1);
    (void)__CreateBuffer(service, &client, 2, 4096);
    assert(GraphicsBufferCreate(service, &client.Caller, &client.Session,
        3, 1, &unused) == OS_EBUSY);

    // Storage is destroyed only after Unbind succeeds.
    backend.Gpu.FailUnbind = true;
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mapping) == OS_EOK);
    assert(backend.Memory.LiveBuffers == 2 && backend.Gpu.LiveMappings == 1);
    assert(GraphicsServiceCollect(service) == OS_EDEVFAULT);
    assert(backend.Memory.LiveBuffers == 2);
    backend.Gpu.FailUnbind = false;
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(backend.Memory.LiveBuffers == 1 && backend.Gpu.LiveMappings == 0);
    (void)__CreateBuffer(service, &client, 3, 1);
    __Destroy(service, &backend);
}

static void
__AddressStability(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client client;
    struct GraphicsObjectRef buffers[4];
    struct GraphicsObjectRef mappings[4];
    struct GraphicsMappingInfo infos[4];
    struct GraphicsObjectRef context;
    struct GraphicsObjectRef completion;
    struct GraphicsJobAccess access = { .Mode = GraphicsAccessOverwrite };
    struct GraphicsJobRequest request = { .Accesses = &access, .AccessCount = 1 };
    struct GraphicsTestFill fill = { 0x21, 2, 0, 4096 };
    const uint64_t sizes[4] = { 1, 4096, 100, 2048 };
    uint8_t bytes[16] = { 0 };
    oserr_t result;
    uint32_t i;
    uint32_t j;

    assert(GraphicsTestCreate(&backend, 68, &service) == OS_EOK);
    client = __OpenClient(service, 1);
    for (i = 0; i < 4; i++) {
        buffers[i] = __CreateBuffer(service, &client, i + 1, sizes[i]);
        mappings[i] = __Map(service, &client, i + 1, &buffers[i], &infos[i]);
        __CheckAddress(&infos[i]);
        assert(infos[i].Length == sizes[i]);
    }
    for (i = 0; i < 4; i++) {
        for (j = i + 1; j < 4; j++) {
            assert(__Disjoint(&infos[i], &infos[j]));
        }
    }

    // CPU access, a job, and releasing and recreating another mapping do not
    // move any address that is still mapped.
    assert(GraphicsBufferWrite(service, &client.Caller, &client.Session,
        &buffers[0], 0, bytes, 1) == OS_EOK);
    assert(GraphicsContextCreate(service, &client.Caller, &client.Session,
        1, 0, &context) == OS_EOK);
    request.RequestId = 1;
    request.Context = context;
    access.Object = buffers[1];
    assert(GraphicsTestSubmit(service, &client.Caller, &client.Session,
        &request, &fill, &completion) == OS_EOK);
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mappings[2]) == OS_EOK);
    mappings[2] = __Map(service, &client, 5, &buffers[2], &infos[2]);
    __CheckAddress(&infos[2]);
    assert(GraphicsTestAdvance(&backend, service, 3) == OS_EOK);
    assert(GraphicsCompletionPoll(service, &client.Caller, &client.Session,
        &completion, &result) == OS_EOK && result == OS_EOK);
    for (i = 0; i < 4; i++) {
        __CheckQuery(service, &client, &mappings[i], &infos[i]);
        for (j = i + 1; j < 4; j++) {
            assert(__Disjoint(&infos[i], &infos[j]));
        }
    }
    __Destroy(service, &backend);
}

static void
__CloseAndDisconnect(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client first;
    struct __Client second;
    struct GraphicsSessionRef unused;
    struct GraphicsSessionInfo sessionInfo;
    struct GraphicsObjectRef buffer;
    struct GraphicsMappingInfo info;
    uint64_t i;

    assert(GraphicsTestCreate(&backend, 69, &service) == OS_EOK);
    first = __OpenClient(service, 1);
    second = __OpenClient(service, 2);
    for (i = 1; i <= 2; i++) {
        buffer = __CreateBuffer(service, &first, i, 64);
        (void)__Map(service, &first, i, &buffer, &info);
        buffer = __CreateBuffer(service, &second, i, 64);
        (void)__Map(service, &second, i, &buffer, &info);
    }

    // Close unbinds the session's mappings before it destroys their storage.
    assert(GraphicsSessionClose(service, &first.Caller, &first.Session) == OS_EOK);
    assert(backend.Gpu.LiveMappings == 2 && backend.Memory.LiveBuffers == 2);

    // A disconnect with a failing Unbind leaves the session closing. Cleanup
    // then finishes without the client, through the normal collection path.
    backend.Gpu.FailUnbind = true;
    assert(GraphicsServiceDisconnect(service, second.Caller.Endpoint) == OS_EDEVFAULT);
    assert(GraphicsSessionQuery(service, &second.Caller, &second.Session,
        &sessionInfo) == OS_EOK && sessionInfo.Closing);
    assert(GraphicsSessionOpen(service, &second.Caller, 1, GRAPHICS_COMMON_VERSION, 0, &unused,
        &(GrantToken_t) { 0 }) == OS_EBUSY);
    assert(backend.Gpu.LiveMappings == 2 && backend.Memory.LiveBuffers == 2);
    backend.Gpu.FailUnbind = false;
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(GraphicsSessionQuery(service, &second.Caller, &second.Session,
        &sessionInfo) == OS_ENOENT);
    assert(backend.Gpu.LiveMappings == 0 && backend.Memory.LiveBuffers == 0);

    // Service destroy also goes through Unbind, and can be retried.
    first = __OpenClient(service, 1);
    buffer = __CreateBuffer(service, &first, 1, 64);
    (void)__Map(service, &first, 1, &buffer, &info);
    backend.Gpu.FailUnbind = true;
    assert(GraphicsServiceDestroy(service) == OS_EDEVFAULT);
    assert(backend.Gpu.LiveMappings == 1 && backend.Memory.LiveBuffers == 1);
    backend.Gpu.FailUnbind = false;
    __Destroy(service, &backend);
}

static void
__CreateWhileClosing(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client client;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef context;
    struct GraphicsObjectRef unused = { 0 };
    struct GraphicsMappingInfo info = { 0 };
    struct GraphicsSessionInfo sessionInfo;

    assert(GraphicsTestCreate(&backend, 72, &service) == OS_EOK);
    client = __OpenClient(service, 1);
    buffer = __CreateBuffer(service, &client, 1, 64);

    // A busy context destroy keeps the session closing, so it can still be
    // found. A closing session accepts no new mapping.
    assert(GraphicsContextCreate(service, &client.Caller, &client.Session,
        1, 0, &context) == OS_EOK);
    backend.BusyDestroy = true;
    assert(GraphicsSessionClose(service, &client.Caller, &client.Session) == OS_EBUSY);
    assert(GraphicsSessionQuery(service, &client.Caller, &client.Session,
        &sessionInfo) == OS_EOK && sessionInfo.Closing);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        1, &buffer, &unused, &info) == OS_EBUSY);
    assert(unused.Generation == 0 && info.Address == 0);
    backend.BusyDestroy = false;
    assert(GraphicsServiceCollect(service) == OS_EOK);

    // A stopping service accepts no new mapping either. Service destroy also
    // marks every session closing, so this case sets only the private flag to
    // reach the stopping check with an active session.
    client = __OpenClient(service, 1);
    buffer = __CreateBuffer(service, &client, 1, 64);
    service->Stopping = true;
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        1, &buffer, &unused, &info) == OS_EBUSY);
    assert(unused.Generation == 0 && info.Address == 0);
    assert(backend.Gpu.BindCalls == 0);
    __Destroy(service, &backend);
}

static void
__ReplayWhileUnbinding(void)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService* service;
    struct __Client client;
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef mapping;
    struct GraphicsObjectRef unused = { 0 };
    struct GraphicsMappingInfo info;

    assert(GraphicsTestCreate(&backend, 73, &service) == OS_EOK);
    client = __OpenClient(service, 1);
    buffer = __CreateBuffer(service, &client, 1, 64);
    mapping = __Map(service, &client, 1, &buffer, &info);

    // The released mapping still holds its creation ID while Unbind fails.
    // Repeating the create must not revive it or bind the buffer again.
    backend.Gpu.FailUnbind = true;
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session, &mapping) == OS_EOK);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        1, &buffer, &unused, &info) == OS_ENOENT);
    assert(unused.Generation == 0 && backend.Gpu.BindCalls == 1);

    // After Unbind succeeds the ID is old, and the answer stays the same.
    backend.Gpu.FailUnbind = false;
    assert(GraphicsServiceCollect(service) == OS_EOK);
    assert(backend.Gpu.LiveMappings == 0);
    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        1, &buffer, &unused, &info) == OS_ENOENT);
    assert(unused.Generation == 0 && backend.Gpu.BindCalls == 1);
    __Destroy(service, &backend);
}

static oserr_t
__CreateContext(
    _In_    void*    device,
    _In_    uint32_t flags,
    _Out_   void**   contextOut)
{
    (void)flags;
    *contextOut = device;
    return OS_EOK;
}

static oserr_t
__DestroyContext(
    _In_    void* device,
    _InOut_ void* context)
{
    (void)device;
    (void)context;
    return OS_EOK;
}

static void
__InvalidMemoryConfiguration(void)
{
    static const struct GraphicsContextOps contexts = {
        .Create = __CreateContext,
        .Destroy = __DestroyContext
    };
    struct GraphicsMemoryOps partial = { .Bind = g_graphicsTestMemory.Bind };
    struct GraphicsDeviceInfo info = {
        .DeviceId = 1,
        .DeviceGeneration = 70,
        .Backend = GraphicsBackendTest,
        .MaxSessions = 1,
        .MaxContextsPerSession = 1
    };
    struct GraphicsBackend operations = {
        .Contexts = &contexts,
        .Memory = &g_graphicsTestMemory
    };
    struct GraphicsService* service = NULL;

    // A mapping always binds buffer storage, so memory needs storage callbacks.
    assert(GraphicsServiceCreate(&info, &operations, GraphicsHandleHostOps(), &service) == OS_EINVALPARAMS);

    // Both memory callbacks are required.
    info.Resources.MaxBuffers = 1;
    info.Resources.MaxJobs = 1;
    info.Resources.MaxBufferBytes = 64;
    info.Resources.MaxSessionBytes = 64;
    operations.Storage = &g_graphicsTestStorage;
    operations.Jobs = &g_graphicsTestJobs;
    operations.Memory = &partial;
    assert(GraphicsServiceCreate(&info, &operations, GraphicsHandleHostOps(), &service) == OS_EINVALPARAMS);
    assert(service == NULL);
}

static void
__WithoutMemoryCallbacks(void)
{
    struct GraphicsTestBackend backend = { .Gpu = { .Disabled = true } };
    struct GraphicsService* service;
    struct __Client client = { .Caller = { 1, 10 } };
    struct GraphicsObjectRef buffer;
    struct GraphicsObjectRef mapping = { .Slot = 1, .Generation = 1, .Type = GraphicsObjectMapping };
    struct GraphicsObjectRef unused = { 0 };
    struct GraphicsMappingInfo info = { 0 };
    uint8_t bytes[64];

    assert(GraphicsTestCreate(&backend, 71, &service) == OS_EOK);
    assert(GraphicsServiceFeatures(service) == GRAPHICS_FEATURE_BUFFERS);
    assert(GraphicsSessionOpen(service, &client.Caller, 1, GRAPHICS_COMMON_VERSION,
        GRAPHICS_FEATURE_BUFFERS | GRAPHICS_FEATURE_MAPPINGS, &client.Session,
        &(GrantToken_t) { 0 }) == OS_ENOTSUPPORTED);
    assert(GraphicsSessionOpen(service, &client.Caller, 1, GRAPHICS_COMMON_VERSION,
        GRAPHICS_FEATURE_BUFFERS, &client.Session, &(GrantToken_t) { 0 }) == OS_EOK);
    buffer = __CreateBuffer(service, &client, 1, 64);

    assert(GraphicsMappingCreate(service, &client.Caller, &client.Session,
        1, &buffer, &unused, &info) == OS_ENOTSUPPORTED);
    assert(GraphicsMappingQuery(service, &client.Caller, &client.Session,
        &mapping, &info) == OS_ENOTSUPPORTED);
    assert(GraphicsMappingRelease(service, &client.Caller, &client.Session,
        &mapping) == OS_ENOTSUPPORTED);
    assert(unused.Generation == 0 && info.Address == 0);
    assert(backend.Gpu.BindCalls == 0);

    // Buffers keep working exactly as before.
    memset(bytes, 0x17, sizeof(bytes));
    assert(GraphicsBufferWrite(service, &client.Caller, &client.Session,
        &buffer, 0, bytes, sizeof(bytes)) == OS_EOK);
    assert(GraphicsBufferRead(service, &client.Caller, &client.Session,
        &buffer, 0, bytes, sizeof(bytes)) == OS_EOK && bytes[63] == 0x17);
    assert(GraphicsBufferRelease(service, &client.Caller, &client.Session, &buffer) == OS_EOK);
    __Destroy(service, &backend);
}

int
main(void)
{
    __CreateQueryRelease();
    __CreationReplay();
    __ReferenceChecks();
    __SessionLimit();
    __BindFailureLeavesNothing();
    __UnbindFailureRetried();
    __BufferReleaseWhileMapped();
    __AddressStability();
    __CloseAndDisconnect();
    __CreateWhileClosing();
    __ReplayWhileUnbinding();
    __InvalidMemoryConfiguration();
    __WithoutMemoryCallbacks();
    puts("graphics mappings: replay, references, limits, unbind retry, stability and cleanup passed");
    return 0;
}
