/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * Host stand-ins of the libos memory calls the V3D board test program uses
 * for its cache tests (testing/target/v3dtest): MemoryAllocate, MemoryFree
 * and MemoryQueryAttributes.
 * - MemoryAllocate and MemoryFree map and unmap anonymous Linux memory. The
 *   model counts the regions that are not freed (LiveMemory).
 * - MemoryQueryAttributes answers for each page from the host SHM model: a
 *   page of an attachment mapping has the CPU cache policy of its storage,
 *   any other page is ordinary cached memory. Its fault controls are in
 *   struct GraphicsShmHostState.
 * Like libos, MemoryQueryAttributes refuses a NULL address, a zero length
 * and a missing array.
 */
#define _GNU_SOURCE
#include "shm_host_private.h"
#include <os/memory.h>
#include <assert.h>
#include <sys/mman.h>

oserr_t
MemoryAllocate(
    _In_  void*        Hint,
    _In_  size_t       Length,
    _In_  unsigned int Flags,
    _Out_ void**       MemoryOut)
{
    void* memory;

    // The program asks for committed memory it can read and write, anywhere.
    assert(Hint == NULL && Length != 0 && MemoryOut != NULL);
    assert((Flags & (MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE)) == (MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE));
    if (g_graphicsShmHost.FailMemoryAllocate) {
        return OS_EOOM;
    }
    memory = mmap(NULL, Length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(memory != MAP_FAILED);
    g_graphicsShmHost.LiveMemory++;
    *MemoryOut = memory;
    return OS_EOK;
}

oserr_t
MemoryFree(
    _In_ void*  Memory,
    _In_ size_t Length)
{
    assert(Memory != NULL && g_graphicsShmHost.LiveMemory != 0);
    assert(munmap(Memory, Length) == 0);
    g_graphicsShmHost.LiveMemory--;
    return OS_EOK;
}

/** @brief The attributes of one page, as the kernel reports them. */
static unsigned int
__PageAttributes(
    _In_ const void* address)
{
    struct GraphicsShmHostStorage* storage = GraphicsShmHostStorageAt(address);
    unsigned int                   attributes = MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE;

    if (storage == NULL) {
        return g_graphicsShmHost.UncachedOrdinary ? attributes | MEMORY_UNCHACHEABLE : attributes;
    }
    if (storage->CpuCache == GraphicsShmHostCpuCacheUncached) {
        attributes |= MEMORY_UNCHACHEABLE;
    }
    return attributes;
}

oserr_t
MemoryQueryAttributes(
    _In_ void*         Memory,
    _In_ size_t        Length,
    _In_ unsigned int* AttributeArray)
{
    size_t   pageSize = MemoryPageSize();
    uint8_t* first;
    size_t   pages;
    size_t   i;

    g_graphicsShmHost.MemoryQueries++;
    if (Memory == NULL || Length == 0 || AttributeArray == NULL || g_graphicsShmHost.FailMemoryQuery) {
        return OS_EINVALPARAMS;
    }
    // The kernel reports one entry for each page the range touches, from the
    // page that holds its first byte.
    first = (uint8_t*)((uintptr_t)Memory & ~(uintptr_t)(pageSize - 1));
    pages = ((uint8_t*)Memory + Length - first + pageSize - 1) / pageSize;
    for (i = 0; i < pages; i++) {
        AttributeArray[i] = __PageAttributes(first + i * pageSize);
    }
    if (g_graphicsShmHost.FlipLastPage && pages > 1) {
        AttributeArray[pages - 1] ^= MEMORY_UNCHACHEABLE;
    }
    return OS_EOK;
}
