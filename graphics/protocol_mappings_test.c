/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_mappings_test.h"
#include <assert.h>
#include <string.h>
#include <sys/socket.h>

/** One route whose events are driven directly, with no timing assumptions. */
struct __Route {
    gracht_server_t* Server;
    gracht_client_t* Client;
    gracht_conn_t Endpoint;
    struct gracht_message_context Call;
};

static void
__Exchange(
    _InOut_ struct __Route* route)
{
    assert(gracht_server_handle_event(route->Server, route->Endpoint, 0) == 0);
    assert(gracht_client_await(route->Client, &route->Call, GRACHT_AWAIT_ALL) == 0);
}

static oserr_t
__CreateMapping(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    uint64_t                             creationId,
    _In_    const struct ctt_graphicsobjectref*  buffer,
    _Out_   struct ctt_graphicsobjectref*        mappingOut,
    _Out_   struct ctt_graphicsmappinginfo*      infoOut)
{
    oserr_t status;

    assert(ctt_graphics_create_mapping(route->Client, &route->Call, session, creationId, buffer) == 0);
    __Exchange(route);
    assert(ctt_graphics_create_mapping_result(route->Client, &route->Call,
        &status, mappingOut, infoOut) == 0);
    return status;
}

static oserr_t
__QueryMapping(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  mapping,
    _Out_   struct ctt_graphicsmappinginfo*      infoOut)
{
    oserr_t status;

    assert(ctt_graphics_query_mapping(route->Client, &route->Call, session, mapping) == 0);
    __Exchange(route);
    assert(ctt_graphics_query_mapping_result(route->Client, &route->Call, &status, infoOut) == 0);
    return status;
}

static oserr_t
__ReleaseMapping(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicsobjectref*  mapping)
{
    oserr_t status;

    assert(ctt_graphics_release_mapping(route->Client, &route->Call, session, mapping) == 0);
    __Exchange(route);
    assert(ctt_graphics_release_mapping_result(route->Client, &route->Call, &status) == 0);
    return status;
}

static struct ctt_graphicsobjectref
__CreateBuffer(
    _InOut_ struct __Route*                      route,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    uint64_t                             creationId,
    _In_    uint64_t                             size)
{
    struct ctt_graphicsobjectref buffer;
    oserr_t status;

    assert(ctt_graphics_create_buffer(route->Client, &route->Call, session, creationId, size) == 0);
    __Exchange(route);
    assert(ctt_graphics_create_buffer_result(route->Client, &route->Call, &status, &buffer) == 0);
    assert(status == OS_EOK);
    return buffer;
}

static bool
__SameReference(
    _In_    const struct ctt_graphicsobjectref* left,
    _In_    const struct ctt_graphicsobjectref* right)
{
    return left->Slot == right->Slot && left->Generation == right->Generation &&
        left->Type == right->Type;
}

static bool
__SameInfo(
    _In_    const struct ctt_graphicsmappinginfo* left,
    _In_    const struct ctt_graphicsmappinginfo* right)
{
    return left->Address == right->Address && left->Length == right->Length &&
        __SameReference(&left->Buffer, &right->Buffer);
}

/** Error replies must carry all-zero information. */
static bool
__EmptyInfo(
    _In_    const struct ctt_graphicsmappinginfo* info)
{
    return info->Address == 0 && info->Length == 0 && info->Buffer.Slot == 0 &&
        info->Buffer.Generation == 0 && info->Buffer.Type == 0;
}

/** Error replies to create_mapping must also carry an all-zero reference. */
static bool
__EmptyReply(
    _In_    const struct ctt_graphicsobjectref*   mapping,
    _In_    const struct ctt_graphicsmappinginfo* info)
{
    return mapping->Slot == 0 && mapping->Generation == 0 && mapping->Type == 0 &&
        __EmptyInfo(info);
}

/** A frame header for create_mapping with every argument missing. */
static void
__TruncatedCreate(
    _InOut_ struct __Route*                   route,
    _In_    const struct GraphicsTestBackend* backend)
{
    unsigned char bytes[GRACHT_MESSAGE_HEADER_SIZE] = {
        0xff, 0xff, 0xff, 0xff,
        GRACHT_MESSAGE_HEADER_SIZE, 0, 0, 0,
        SERVICE_CTT_GRAPHICS_ID & 0xff, SERVICE_CTT_GRAPHICS_ID >> 8,
        SERVICE_CTT_GRAPHICS_CREATE_MAPPING_ID,
        MESSAGE_FLAG_SYNC
    };
    uint32_t calls = backend->Gpu.BindCalls;

    // The generated decoder must stop the request. It must never reach Bind
    // with zero session, buffer or creation ID values.
    assert(send(gracht_client_iod(route->Client), bytes, sizeof(bytes), 0) == sizeof(bytes));
    assert(gracht_server_handle_event(route->Server, route->Endpoint, 0) == 0);
    assert(backend->Gpu.BindCalls == calls);
}

void
GraphicsTestProtocolMappings(
    _In_    gracht_server_t*                     server,
    _In_    gracht_client_t*                     client,
    _In_    gracht_conn_t                        endpoint,
    _In_    const struct ctt_graphicssessionref* session,
    _In_    const struct ctt_graphicssessionref* otherSession,
    _InOut_ struct GraphicsTestBackend*          backend)
{
    struct __Route route = { .Server = server, .Client = client, .Endpoint = endpoint };
    struct ctt_graphicsobjectref buffers[2];
    struct ctt_graphicsobjectref mapping;
    struct ctt_graphicsobjectref other;
    struct ctt_graphicsobjectref retry;
    struct ctt_graphicsmappinginfo info;
    struct ctt_graphicsmappinginfo otherInfo;
    struct ctt_graphicsmappinginfo retryInfo;
    uint32_t binds;
    oserr_t status;

    buffers[0] = __CreateBuffer(&route, session, 2, 64);
    buffers[1] = __CreateBuffer(&route, session, 3, 128);
    assert(__CreateMapping(&route, session, 1, &buffers[0], &mapping, &info) == OS_EOK);
    assert(mapping.Type == CTT_GRAPHICSOBJECTTYPE_MAPPING);
    assert(info.Address != 0 && info.Address % GRAPHICS_TEST_GPU_PAGE == 0);
    assert(info.Length == 64 && info.Address + info.Length <= GRAPHICS_TEST_GPU_LIMIT);
    assert(__SameReference(&info.Buffer, &buffers[0]));

    // A lost reply is recovered with the same ID, without a second Bind.
    binds = backend->Gpu.BindCalls;
    assert(__CreateMapping(&route, session, 1, &buffers[0], &retry, &retryInfo) == OS_EOK);
    assert(__SameReference(&retry, &mapping) && __SameInfo(&retryInfo, &info));
    assert(backend->Gpu.BindCalls == binds);

    // Rejected creates reply with empty outputs and bind nothing.
    assert(__CreateMapping(&route, session, 1, &buffers[1], &retry, &retryInfo) == OS_EPROTOCOL);
    assert(__EmptyReply(&retry, &retryInfo));
    assert(__CreateMapping(&route, otherSession, 2, &buffers[1], &retry, &retryInfo) == OS_EPERMISSIONS);
    assert(__EmptyReply(&retry, &retryInfo));
    assert(__CreateMapping(&route, session, 2, &mapping, &retry, &retryInfo) == OS_ENOENT);
    assert(__EmptyReply(&retry, &retryInfo));
    assert(__CreateMapping(&route, session, 2, &buffers[0], &retry, &retryInfo) == OS_EBUSY);
    assert(__EmptyReply(&retry, &retryInfo));
    assert(backend->Gpu.BindCalls == binds);
    __TruncatedCreate(&route, backend);

    assert(__QueryMapping(&route, session, &mapping, &retryInfo) == OS_EOK);
    assert(__SameInfo(&retryInfo, &info));
    assert(__QueryMapping(&route, session, &buffers[0], &retryInfo) == OS_ENOENT);
    assert(__EmptyInfo(&retryInfo));
    assert(__QueryMapping(&route, otherSession, &mapping, &retryInfo) == OS_EPERMISSIONS);
    assert(__EmptyInfo(&retryInfo));

    // The mapping outlives the buffer reference and keeps reporting it.
    assert(ctt_graphics_release_buffer(client, &route.Call, session, &buffers[0]) == 0);
    __Exchange(&route);
    assert(ctt_graphics_release_buffer_result(client, &route.Call, &status) == 0);
    assert(status == OS_EOK);
    assert(__QueryMapping(&route, session, &mapping, &retryInfo) == OS_EOK);
    assert(__SameInfo(&retryInfo, &info));

    assert(__CreateMapping(&route, session, 2, &buffers[1], &other, &otherInfo) == OS_EOK);
    assert(otherInfo.Address + otherInfo.Length <= info.Address ||
        info.Address + info.Length <= otherInfo.Address);
    assert(__ReleaseMapping(&route, session, &mapping) == OS_EOK);
    assert(__QueryMapping(&route, session, &mapping, &retryInfo) == OS_ENOENT);
    assert(__ReleaseMapping(&route, session, &mapping) == OS_ENOENT);
    assert(__ReleaseMapping(&route, otherSession, &other) == OS_EPERMISSIONS);
    assert(backend->Gpu.LiveMappings == 1);
}
