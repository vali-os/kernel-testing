#ifndef __SYSLOGD_TEST_MAPPING_HOST_H__
#define __SYSLOGD_TEST_MAPPING_HOST_H__

// MemoryAllocate and MemoryFree for the programs that test syslogd. The log reader keeps
// its buffer in a mapping of its own, and the tests check that it passes this buffer to
// the kernel: the stand-in for OSKernelLogRead takes only memory that came from
// MemoryAllocate and was not freed. The kernel itself also takes other user memory.
// Include this header in one source file of a program.

#include <os/memory.h>
#include <stdlib.h>

#define __MAX_MAPPINGS 8

static struct {
    void*  Memory;
    size_t Length;
} g_mappings[__MAX_MAPPINGS];

// The answer to the next calls of MemoryAllocate.
static oserr_t g_mappingStatus = OS_EOK;

// Calls of MemoryFree for something that is no mapping.
static int g_refusedFrees;

oserr_t
MemoryAllocate(
    _In_  void*        hint,
    _In_  size_t       length,
    _In_  unsigned int flags,
    _Out_ void**       memoryOut)
{
    if (hint != NULL || length == 0 || (flags & (MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE)) !=
        (MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE)) {
        return OS_EINVALPARAMS;
    }
    if (g_mappingStatus != OS_EOK) {
        return g_mappingStatus;
    }
    for (int i = 0; i < __MAX_MAPPINGS; i++) {
        if (g_mappings[i].Memory == NULL) {
            g_mappings[i].Memory = malloc(length);
            g_mappings[i].Length = length;
            *memoryOut           = g_mappings[i].Memory;
            return OS_EOK;
        }
    }
    return OS_EOOM;
}

oserr_t
MemoryFree(
    _In_ void*  memory,
    _In_ size_t length)
{
    for (int i = 0; i < __MAX_MAPPINGS; i++) {
        if (memory != NULL && g_mappings[i].Memory == memory && g_mappings[i].Length == length) {
            free(memory);
            g_mappings[i].Memory = NULL;
            return OS_EOK;
        }
    }
    g_refusedFrees++;
    return OS_EINVALPARAMS;
}

// Whether all of this buffer lies in one mapping from MemoryAllocate that is not freed.
static int
__IsOneMapping(
    _In_ const void* buffer,
    _In_ size_t      length)
{
    for (int i = 0; i < __MAX_MAPPINGS; i++) {
        const char* start = g_mappings[i].Memory;

        if (start != NULL && (const char*)buffer >= start &&
            (const char*)buffer + length <= start + g_mappings[i].Length) {
            return 1;
        }
    }
    return 0;
}

// How many mappings are not freed. The table keeps them reachable, so the leak check
// does not find them.
static inline int
__CountMappings(void)
{
    int count = 0;

    for (int i = 0; i < __MAX_MAPPINGS; i++) {
        count += g_mappings[i].Memory != NULL;
    }
    return count;
}

#endif // __SYSLOGD_TEST_MAPPING_HOST_H__
