/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend.h"

// The first address handed out. Starting above zero means that address zero
// never names a mapping.
#define GRAPHICS_TEST_GPU_BASE UINT64_C(0x10000)

static bool
__Overlaps(
    _In_    const struct GraphicsTestMapping* mapping,
    _In_    uint64_t                          address,
    _In_    uint64_t                          length)
{
    return mapping->State == GraphicsTestMappingBound &&
        address < mapping->Address + mapping->Length &&
        mapping->Address < address + length;
}

/**
 * @brief Find the lowest page-aligned address where length bytes do not touch
 *        any bound mapping.
 * @return The address, or zero when the 32-bit address space has no room.
 */
static uint64_t
__FindAddress(
    _In_    const struct GraphicsTestGpuMemory* gpu,
    _In_    uint64_t                            length)
{
    uint64_t address = GRAPHICS_TEST_GPU_BASE;
    bool     moved = true;
    uint32_t i;

    // Move the candidate past every bound range it overlaps. No start below
    // the end of an overlapping range can fit, so the result is still the
    // lowest free address. Repeat the pass until one pass moves nothing. The
    // candidate only moves upward, and past each range at most once, so this
    // ends. Records are usually in address order, so two passes are typical.
    // Bound ranges are page aligned.
    while (moved) {
        moved = false;
        for (i = 0; i < GRAPHICS_TEST_MAX_MAPPINGS; i++) {
            if (__Overlaps(&gpu->Mappings[i], address, length)) {
                address = gpu->Mappings[i].Address + gpu->Mappings[i].Length;
                moved = true;
            }
        }
    }
    if (length > GRAPHICS_TEST_GPU_LIMIT - address) {
        return 0;
    }
    return address;
}

static struct GraphicsTestMapping*
__FindFreeRecord(
    _In_    struct GraphicsTestGpuMemory* gpu)
{
    uint32_t i;

    for (i = 0; i < GRAPHICS_TEST_MAX_MAPPINGS; i++) {
        if (gpu->Mappings[i].State == GraphicsTestMappingFree) {
            return &gpu->Mappings[i];
        }
    }
    return NULL;
}

static oserr_t
__Bind(
    _In_    void*     device,
    _InOut_ void*     storage,
    _In_    uint64_t  length,
    _Out_   uint64_t* addressOut,
    _Out_   void**    mappingOut)
{
    struct GraphicsTestBackend* backend = device;
    struct GraphicsTestGpuMemory* gpu = &backend->Gpu;
    struct GraphicsTestMapping* mapping;
    uint64_t reserved;
    uint64_t address;

    gpu->BindCalls++;
    if (gpu->FailBind) {
        return OS_EOOM;
    }
    if (length == 0 || length > GRAPHICS_TEST_GPU_LIMIT - GRAPHICS_TEST_GPU_BASE) {
        return OS_EINVALPARAMS;
    }
    mapping = __FindFreeRecord(gpu);
    if (mapping == NULL) {
        return OS_EOOM;
    }
    reserved = (length + GRAPHICS_TEST_GPU_PAGE - 1) & ~(GRAPHICS_TEST_GPU_PAGE - 1);
    address = __FindAddress(gpu, reserved);
    if (address == 0) {
        return OS_EOOM;
    }
    mapping->State = GraphicsTestMappingBound;
    mapping->Address = address;
    mapping->Length = reserved;
    mapping->Storage = storage;
    gpu->LiveMappings++;
    *addressOut = address;
    *mappingOut = mapping;
    return OS_EOK;
}

static oserr_t
__Unbind(
    _In_    void* device,
    _InOut_ void* storage,
    _InOut_ void* mappingState)
{
    struct GraphicsTestBackend* backend = device;
    struct GraphicsTestMapping* mapping = mappingState;

    backend->Gpu.UnbindCalls++;
    if (backend->Gpu.FailUnbind) {
        // The range stays reserved. Bind cannot hand it out until a later
        // Unbind of this same mapping succeeds.
        return OS_EDEVFAULT;
    }
    // The core must pass back exactly what Bind received and returned.
    if (mapping->State != GraphicsTestMappingBound || mapping->Storage != storage) {
        return OS_EINVALPARAMS;
    }
    mapping->State = GraphicsTestMappingFree;
    mapping->Address = 0;
    mapping->Length = 0;
    mapping->Storage = NULL;
    backend->Gpu.LiveMappings--;
    return OS_EOK;
}

const struct GraphicsMemoryOps g_graphicsTestMemory = {
    .Bind = __Bind,
    .Unbind = __Unbind
};
