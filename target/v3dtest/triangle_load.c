/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * V3D board test, the triangle test: the check of a table and the loader.
 * See triangle_load.h.
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "tiling.h"
#include "triangle_image.h"
#include "triangle_load.h"

// Access modes of a job (graphics_v3d.gr, GraphicsV3dAccess).
#define V3D_TRIANGLE_ACCESS_READ  1U
#define V3D_TRIANGLE_ACCESS_WRITE 2U

// Roles of which a job has exactly one buffer: all but other data.
#define V3D_TRIANGLE_SINGLE_ROLES 5U

const struct V3dTriangleJob*
V3dTriangleJobFor(
    _In_ uint32_t version)
{
    if (version == 42) {
        return &g_v3dTriangle42;
    }
    if (version == 71) {
        return &g_v3dTriangle71;
    }
    return NULL;
}

const char*
V3dTriangleRoleName(
    _In_ enum V3dTriangleRole role)
{
    switch (role) {
        case V3dTriangleRoleBinningList:    return "binning list";
        case V3dTriangleRoleRenderList:     return "render list";
        case V3dTriangleRoleTileAllocation: return "tile allocation";
        case V3dTriangleRoleTileState:      return "tile state";
        case V3dTriangleRoleRenderTarget:   return "render target";
        case V3dTriangleRoleOtherData:      return "other data";
    }
    return "unknown";
}

uint32_t
V3dTriangleAccessMode(
    _In_ enum V3dTriangleRole role)
{
    switch (role) {
        case V3dTriangleRoleTileAllocation:
        case V3dTriangleRoleTileState:
        case V3dTriangleRoleRenderTarget:
            return V3D_TRIANGLE_ACCESS_WRITE;
        default:
            return V3D_TRIANGLE_ACCESS_READ;
    }
}

/** Writes a reason and returns the error, so each rule is one statement. */
static oserr_t
__Refuse(
    _Out_ char*       reason,
    _In_  size_t      size,
    _In_  oserr_t     status,
    _In_  const char* text,
    _In_  uint32_t    value)
{
    snprintf(reason, size, text, value);
    return status;
}

static oserr_t
__CheckBuffers(
    _In_  const struct V3dTriangleJob* job,
    _Out_ char*                        reason,
    _In_  size_t                       size)
{
    uint32_t counts[V3D_TRIANGLE_SINGLE_ROLES] = { 0 };
    uint32_t i;

    if (job->BufferCount == 0 || job->BufferCount > V3D_TRIANGLE_MAX_BUFFERS) {
        return __Refuse(reason, size, OS_EINVALPARAMS, "the job has %u buffers", job->BufferCount);
    }
    for (i = 0; i < job->BufferCount; i++) {
        const struct V3dTriangleBuffer* buffer = &job->Buffers[i];

        if (buffer->Size == 0 || buffer->Size > V3D_TRIANGLE_MAX_BUFFER_BYTES || buffer->ByteCount > buffer->Size) {
            return __Refuse(reason, size, OS_EINVALPARAMS, "buffer %u has a size the service cannot create", i);
        }
        if ((buffer->ByteCount == 0) != (buffer->Bytes == NULL)) {
            return __Refuse(reason, size, OS_EINVALPARAMS, "buffer %u has bytes and a count that disagree", i);
        }
        if (buffer->Role == V3dTriangleRoleOtherData) {
            continue;
        }
        if ((uint32_t)buffer->Role >= V3D_TRIANGLE_SINGLE_ROLES) {
            return __Refuse(reason, size, OS_EINVALPARAMS, "buffer %u has an unknown role", i);
        }
        counts[buffer->Role]++;
    }
    for (i = 0; i < V3D_TRIANGLE_SINGLE_ROLES; i++) {
        if (counts[i] != 1) {
            return __Refuse(reason, size, OS_EINVALPARAMS, "the job has %u buffers of one of its roles", counts[i]);
        }
    }
    return OS_EOK;
}

/** Whether a buffer number names a buffer of the job with the given role. */
static bool
__HasRole(
    _In_ const struct V3dTriangleJob* job,
    _In_ uint32_t                     buffer,
    _In_ enum V3dTriangleRole         role)
{
    return buffer < job->BufferCount && job->Buffers[buffer].Role == role;
}

/**
 * @brief Checks a list: its start lies inside the buffer of its role, its
 * end at 1 to Size bytes of a buffer, and an end in the same buffer lies
 * after the start.
 */
static oserr_t
__CheckList(
    _In_  const struct V3dTriangleJob*      job,
    _In_  const struct V3dTrianglePosition* start,
    _In_  const struct V3dTrianglePosition* end,
    _In_  enum V3dTriangleRole              role,
    _Out_ char*                             reason,
    _In_  size_t                            size)
{
    if (!__HasRole(job, start->Buffer, role) || start->Offset >= job->Buffers[start->Buffer].Size) {
        return __Refuse(reason, size, OS_EINVALPARAMS, "the start of a list (buffer %u) is not in its buffer",
                        start->Buffer);
    }
    if (end->Buffer >= job->BufferCount || end->Offset == 0 || end->Offset > job->Buffers[end->Buffer].Size) {
        return __Refuse(reason, size, OS_EINVALPARAMS, "the end of a list (buffer %u) is not in a buffer",
                        end->Buffer);
    }
    if (end->Buffer == start->Buffer && end->Offset <= start->Offset) {
        return __Refuse(reason, size, OS_EINVALPARAMS, "a list in buffer %u ends before it starts", end->Buffer);
    }
    return OS_EOK;
}

static oserr_t
__CheckRange(
    _In_  const struct V3dTriangleJob*   job,
    _In_  const struct V3dTriangleRange* range,
    _In_  enum V3dTriangleRole           role,
    _Out_ char*                          reason,
    _In_  size_t                         size)
{
    if (!__HasRole(job, range->Buffer, role) || range->Length == 0 ||
        range->Offset > job->Buffers[range->Buffer].Size ||
        range->Length > job->Buffers[range->Buffer].Size - range->Offset) {
        return __Refuse(reason, size, OS_EINVALPARAMS, "a tile range (buffer %u) is not in its buffer",
                        range->Buffer);
    }
    return OS_EOK;
}

/**
 * @brief Checks the address fields: each lies inside its buffer and after
 * the one before it, so no two overlap, and points into a buffer of the job,
 * at most just past its last byte.
 */
static oserr_t
__CheckAddresses(
    _In_  const struct V3dTriangleJob* job,
    _Out_ char*                        reason,
    _In_  size_t                       size)
{
    uint32_t i;

    for (i = 0; i < job->AddressCount; i++) {
        const struct V3dTriangleAddress* field = &job->Addresses[i];
        const struct V3dTriangleAddress* before = i > 0 ? &job->Addresses[i - 1U] : NULL;

        if (field->Buffer >= job->BufferCount || field->Offset > job->Buffers[field->Buffer].Size ||
            job->Buffers[field->Buffer].Size - field->Offset < 4U) {
            return __Refuse(reason, size, OS_EINVALPARAMS, "address field %u is not inside its buffer", i);
        }
        if (before != NULL && (field->Buffer < before->Buffer ||
                               (field->Buffer == before->Buffer && field->Offset < before->Offset + 4U))) {
            return __Refuse(reason, size, OS_EINVALPARAMS, "address field %u overlaps or precedes the one before",
                            i);
        }
        if (field->Target >= job->BufferCount || field->TargetOffset > job->Buffers[field->Target].Size) {
            return __Refuse(reason, size, OS_EINVALPARAMS, "address field %u points outside the job", i);
        }
    }
    return OS_EOK;
}

static oserr_t
__CheckTarget(
    _In_  const struct V3dTriangleJob* job,
    _Out_ char*                        reason,
    _In_  size_t                       size)
{
    const struct V3dTriangleTarget* target = &job->Target;
    uint32_t                        i;

    if (!__HasRole(job, target->Buffer, V3dTriangleRoleRenderTarget) ||
        target->Offset >= job->Buffers[target->Buffer].Size) {
        return __Refuse(reason, size, OS_EINVALPARAMS, "the target (buffer %u) is not in its buffer",
                        target->Buffer);
    }
    if (target->Tiling != V3dTriangleTilingUifNoXor) {
        return __Refuse(reason, size, OS_ENOTSUPPORTED,
                        "the target is stored in layout %u, the program reads only UIF without XOR",
                        (uint32_t)target->Tiling);
    }
    if (target->Width == 0 || target->Width > V3D_TRIANGLE_MAX_SIDE || target->Width % V3D_TRIANGLE_PICTURE_STEP != 0 ||
        target->Height == 0 || target->Height > V3D_TRIANGLE_MAX_SIDE ||
        target->Height % V3D_TRIANGLE_PICTURE_STEP != 0) {
        return __Refuse(reason, size, OS_EINVALPARAMS,
                        "the target sides must be multiples of 4 up to %u pixels", V3D_TRIANGLE_MAX_SIDE);
    }
    if (V3dTilingCheckUif(target->BytesPerPixel, target->Width, target->Height, target->PaddedHeight,
                          job->Buffers[target->Buffer].Size - target->Offset) != OS_EOK) {
        return __Refuse(reason, size, OS_EINVALPARAMS, "the target layout with padded height %u does not fit",
                        target->PaddedHeight);
    }
    for (i = 0; i < 3; i++) {
        if (job->Corners[i][0] >= target->Width || job->Corners[i][1] >= target->Height) {
            return __Refuse(reason, size, OS_EINVALPARAMS, "corner %u lies outside the target", i);
        }
    }
    if (job->ClearColor == job->TriangleColor) {
        return __Refuse(reason, size, OS_EINVALPARAMS, "the two colours are the same, 0x%08x", job->ClearColor);
    }
    return OS_EOK;
}

oserr_t
V3dTriangleCheck(
    _In_  const struct V3dTriangleJob* job,
    _Out_ char*                        reason,
    _In_  size_t                       size)
{
    oserr_t status;

    if (job->Version != 42 && job->Version != 71) {
        return __Refuse(reason, size, OS_EINVALPARAMS, "the table is for version %u", job->Version);
    }
    status = __CheckBuffers(job, reason, size);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckList(job, &job->BinningStart, &job->BinningEnd, V3dTriangleRoleBinningList, reason, size);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckList(job, &job->RenderingStart, &job->RenderingEnd, V3dTriangleRoleRenderList, reason, size);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckRange(job, &job->TileAllocation, V3dTriangleRoleTileAllocation, reason, size);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckRange(job, &job->TileState, V3dTriangleRoleTileState, reason, size);
    if (status != OS_EOK) {
        return status;
    }
    status = __CheckAddresses(job, reason, size);
    if (status != OS_EOK) {
        return status;
    }
    return __CheckTarget(job, reason, size);
}

bool
V3dTriangleBufferHasContent(
    _In_ const struct V3dTriangleJob* job,
    _In_ uint32_t                     index)
{
    uint32_t i;

    if (job->Buffers[index].ByteCount != 0) {
        return true;
    }
    for (i = 0; i < job->AddressCount; i++) {
        if (job->Addresses[i].Buffer == index) {
            return true;
        }
    }
    return false;
}

oserr_t
V3dTriangleLoadBuffer(
    _In_  const struct V3dTriangleJob* job,
    _In_  uint32_t                     index,
    _In_  const uint32_t*              addresses,
    _Out_ uint8_t*                     bytes,
    _In_  size_t                       length,
    _Out_ uint32_t*                    fieldsOut)
{
    const struct V3dTriangleBuffer* buffer;
    uint32_t                        fields = 0;
    uint32_t                        i;

    if (index >= job->BufferCount || length < job->Buffers[index].Size) {
        return OS_EINVALPARAMS;
    }
    buffer = &job->Buffers[index];
    if (buffer->ByteCount != 0) {
        memcpy(bytes, buffer->Bytes, buffer->ByteCount);
    }
    memset(bytes + buffer->ByteCount, 0, buffer->Size - buffer->ByteCount);

    for (i = 0; i < job->AddressCount; i++) {
        const struct V3dTriangleAddress* field = &job->Addresses[i];
        uint32_t                         value;

        if (field->Buffer != index) {
            continue;
        }
        // The word replaces what the recording held there. It is written
        // byte by byte in little-endian order, the order the GPU reads.
        value = addresses[field->Target] + field->TargetOffset;
        bytes[field->Offset] = (uint8_t)value;
        bytes[field->Offset + 1U] = (uint8_t)(value >> 8);
        bytes[field->Offset + 2U] = (uint8_t)(value >> 16);
        bytes[field->Offset + 3U] = (uint8_t)(value >> 24);
        fields++;
    }
    *fieldsOut = fields;
    return OS_EOK;
}
