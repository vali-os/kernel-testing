/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Framebuffer display tests: memory
 * - See memory_host.h.
 */

#include <ddk/system/video.h>
#include <os/grants.h>
#include <os/memory.h>
#include <os/shm.h>
#include <os/syslog.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "memory_host.h"

#define __BUFFERS   64
#define __TOKENS    128
#define __LOG_LINES 512
#define __LOG_TEXT  256

// The first IDs of the two kinds of objects, so one is never taken for the other.
#define __BUFFER_ID 0x1000U
#define __TOKEN_ID  0x2000U

/** The memory of one SHMCreate. Attachments counts the module's own one as well. */
struct __Buffer {
    uint8_t* Pixels;
    size_t   Size;
    bool     CreatorHolds;
    uint32_t Attachments;
    uint32_t Tokens;
};

struct __Token {
    struct __Buffer* Buffer;
    GrantToken_t     Value;
};

struct MemoryHost      g_memoryHost;
static struct __Buffer g_buffers[__BUFFERS];
static struct __Token  g_tokens[__TOKENS];
static uint32_t        g_bufferCount;
static uint32_t        g_tokenCount;
static char            g_log[__LOG_LINES][__LOG_TEXT];
static uint32_t        g_logCount;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    CHECK(g_logCount < __LOG_LINES);
    va_start(arguments, format);
    vsnprintf(&g_log[g_logCount][0], __LOG_TEXT, format, arguments);
    va_end(arguments);
    if (getenv("FB_DISPLAY_TEST_VERBOSE") != NULL) {
        fprintf(stderr, "%d %s\n", (int)level, &g_log[g_logCount][0]);
    }
    g_logCount++;
    g_memoryHost.Errors += level == OSSYSLOGLEVEL_ERROR;
    g_memoryHost.Warnings += level == OSSYSLOGLEVEL_WARNING;
}

uint32_t
MemoryHostLogged(
    _In_ const char* text)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_logCount; i++) {
        count += strstr(&g_log[i][0], text) != NULL;
    }
    return count;
}

static oserr_t
__TakeFailure(
    _InOut_ oserr_t* failure)
{
    oserr_t status = *failure;

    *failure = OS_EOK;
    return status;
}

void
MemoryHostStart(
    _In_ const OSBootVideoDescriptor_t* video)
{
    size_t size = video->BytesPerScanline * video->Height;

    memset(&g_memoryHost, 0, sizeof(g_memoryHost));
    memset(&g_buffers[0], 0, sizeof(g_buffers));
    memset(&g_tokens[0], 0, sizeof(g_tokens));
    g_bufferCount = 0;
    g_tokenCount = 0;
    g_logCount = 0;
    g_memoryHost.Video = *video;
    g_memoryHost.Pixels = malloc(size);
    CHECK(g_memoryHost.Pixels != NULL);
    memset(g_memoryHost.Pixels, MEMORY_HOST_UNTOUCHED, size);
}

void
MemoryHostStop(void)
{
    CHECK(g_memoryHost.LiveBuffers == 0 && g_memoryHost.LiveTokens == 0);
    free(g_memoryHost.Pixels);
    g_memoryHost.Pixels = NULL;
}

OSBootVideoDescriptor_t
MemoryHostMode(
    _In_ uint32_t width,
    _In_ uint32_t height,
    _In_ uint32_t stride)
{
    return (OSBootVideoDescriptor_t) {
        .Type = OSBOOTVIDEO_FRAMEBUFFER, .Width = width, .Height = height,
        .BytesPerScanline = stride, .DepthBits = 32,
        .Red = { 16, 0xFF }, .Green = { 8, 0xFF }, .Blue = { 0, 0xFF }, .Alpha = { 24, 0xFF }
    };
}

oserr_t
BootVideoQuery(
    _In_ OSBootVideoDescriptor_t* descriptor)
{
    if (g_memoryHost.QueryStatus != OS_EOK) {
        return g_memoryHost.QueryStatus;
    }
    *descriptor = g_memoryHost.Video;
    return OS_EOK;
}

void*
BootVideoMapFramebuffer(void)
{
    return g_memoryHost.NoMapping ? NULL : g_memoryHost.Pixels;
}

size_t
MemoryPageSize(void)
{
    return MEMORY_HOST_PAGE_SIZE;
}

/////////////////////////////////////////////////////////////////////////////
// SHM and its tokens.

// The pages go with the last attachment and the last token.
static void
__FreeUnused(
    _In_ struct __Buffer* buffer)
{
    if (buffer->Attachments != 0 || buffer->Tokens != 0) {
        return;
    }
    free(buffer->Pixels);
    buffer->Pixels = NULL;
    g_memoryHost.LiveBuffers--;
}

static struct __Buffer*
__FindBuffer(
    _In_ uuid_t id)
{
    CHECK(id >= __BUFFER_ID && id < __BUFFER_ID + g_bufferCount);
    return &g_buffers[id - __BUFFER_ID];
}

oserr_t
SHMCreate(
    _In_  SHM_t*      shm,
    _Out_ OSHandle_t* handleOut)
{
    struct __Buffer* buffer;
    oserr_t          status = __TakeFailure(&g_memoryHost.FailCreate);

    if (status != OS_EOK) {
        return status;
    }

    // A client could not attach private memory, and the first write to memory that is not
    // committed would fault in the client.
    CHECK(shm->Key == NULL && shm->Size != 0 && shm->Size % MEMORY_HOST_PAGE_SIZE == 0);
    CHECK((shm->Flags & SHM_COMMIT) != 0 && (shm->Flags & SHM_PRIVATE) == 0);
    CHECK(shm->Access == (SHM_ACCESS_READ | SHM_ACCESS_WRITE));
    CHECK(g_bufferCount < __BUFFERS);
    buffer = &g_buffers[g_bufferCount];
    *buffer = (struct __Buffer) {
        .Pixels = malloc(shm->Size), .Size = shm->Size, .CreatorHolds = true, .Attachments = 1
    };
    CHECK(buffer->Pixels != NULL);
    memset(buffer->Pixels, (shm->Flags & SHM_CLEAN) != 0 ? 0 : 0xDD, shm->Size);
    *handleOut = (OSHandle_t) { .ID = __BUFFER_ID + g_bufferCount++, .Type = OSHANDLE_SHM, .Payload = buffer };
    g_memoryHost.LiveBuffers++;
    return OS_EOK;
}

oserr_t
SHMRelease(
    _InOut_ OSHandle_t* handle)
{
    struct __Buffer* buffer = __FindBuffer(handle->ID);
    oserr_t          status = __TakeFailure(&g_memoryHost.FailRelease);

    if (status != OS_EOK) {
        return status;
    }
    CHECK(buffer->CreatorHolds);
    buffer->CreatorHolds = false;
    buffer->Attachments--;
    memset(handle, 0, sizeof(*handle));
    __FreeUnused(buffer);
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    struct __Buffer* buffer = __FindBuffer(handle->ID);

    CHECK(buffer->CreatorHolds);
    return buffer->Pixels;
}

static bool
__TargetIsValid(
    _In_ const GrantTokenOptions_t* options)
{
    if (options->TargetType == GrantTokenTargetTypeAny) {
        return options->TargetGlobalHandleID == UUID_INVALID;
    }
    return options->TargetType == GrantTokenTargetTypeSpecific && options->TargetGlobalHandleID != UUID_INVALID;
}

oserr_t
OSGrantTokenCreate(
    _In_  uuid_t                     handleID,
    _In_  const GrantTokenOptions_t* options,
    _Out_ GrantToken_t*              tokenOut)
{
    struct __Buffer* buffer;
    oserr_t          status;

    if (options->ResourceType != GrantTokenResourceTypeSHM) {
        CHECK(g_memoryHost.CreateOtherToken != NULL);
        return g_memoryHost.CreateOtherToken(handleID, options, tokenOut);
    }

    // The real call can write a part of the token before it fails.
    memset(tokenOut, 0x5A, sizeof(*tokenOut));
    status = __TakeFailure(&g_memoryHost.FailToken);
    if (status != OS_EOK) {
        return status;
    }
    buffer = __FindBuffer(handleID);
    if (!buffer->CreatorHolds) {
        return OS_ENOENT;
    }
    if (!__TargetIsValid(options) || options->Flags != 0 || options->Data.SHM.Length == 0 ||
        options->Data.SHM.Offset + (uint64_t)options->Data.SHM.Length > buffer->Size) {
        return OS_EINVALPARAMS;
    }

    CHECK(g_tokenCount < __TOKENS);
    memset(tokenOut, 0, sizeof(*tokenOut));
    tokenOut->Version = GRANT_TOKEN_VERSION;
    tokenOut->Options = *options;
    tokenOut->ExportGlobalHandleID = __TOKEN_ID + g_tokenCount;
    tokenOut->ControlHandleID = tokenOut->ExportGlobalHandleID;
    g_tokens[g_tokenCount++] = (struct __Token) { .Buffer = buffer, .Value = *tokenOut };
    buffer->Tokens++;
    g_memoryHost.LiveTokens++;
    return OS_EOK;
}

static struct __Token*
__FindToken(
    _In_ uuid_t id)
{
    if (id < __TOKEN_ID || id >= __TOKEN_ID + g_tokenCount || g_tokens[id - __TOKEN_ID].Buffer == NULL) {
        return NULL;
    }
    return &g_tokens[id - __TOKEN_ID];
}

oserr_t
OSGrantTokenRevoke(
    _In_ uuid_t tokenID)
{
    struct __Token*  token = __FindToken(tokenID);
    struct __Buffer* buffer;
    oserr_t          status;

    if (token == NULL) {
        return g_memoryHost.RevokeOtherToken != NULL ? g_memoryHost.RevokeOtherToken(tokenID) : OS_ENOENT;
    }
    status = __TakeFailure(&g_memoryHost.FailRevoke);
    if (status != OS_EOK) {
        return status;
    }
    buffer = token->Buffer;
    token->Buffer = NULL;
    buffer->Tokens--;
    g_memoryHost.LiveTokens--;
    __FreeUnused(buffer);
    return OS_EOK;
}

oserr_t
MemoryHostAttach(
    _In_  const GrantToken_t* token,
    _In_  uuid_t              group,
    _Out_ uint8_t**           pixelsOut)
{
    struct __Token* record = __FindToken(token->ExportGlobalHandleID);

    if (record == NULL || memcmp(&record->Value, token, sizeof(*token)) != 0) {
        return OS_EINVALPARAMS;
    }
    if (token->Options.TargetType == GrantTokenTargetTypeSpecific && token->Options.TargetGlobalHandleID != group) {
        return OS_EPERMISSIONS;
    }

    // The clients of a display write to their images.
    CHECK(token->Options.Scope == (GrantTokenScopeRead | GrantTokenScopeWrite));
    CHECK(token->Options.Data.SHM.Offset == 0 && token->Options.Data.SHM.Length == record->Buffer->Size);
    record->Buffer->Attachments++;
    *pixelsOut = record->Buffer->Pixels;
    return OS_EOK;
}

void
MemoryHostDetach(
    _In_ const uint8_t* pixels)
{
    for (uint32_t i = 0; i < g_bufferCount; i++) {
        if (g_buffers[i].Pixels == pixels) {
            CHECK(g_buffers[i].Attachments > (g_buffers[i].CreatorHolds ? 1U : 0U));
            g_buffers[i].Attachments--;
            __FreeUnused(&g_buffers[i]);
            return;
        }
    }
    CHECK(false);
}
