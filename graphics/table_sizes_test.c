/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * What the service sets aside when it starts, for a range of buffer and job
 * limits. Every table is allocated at service creation, for every session at
 * once, so this is also what the service holds while it runs.
 *
 * The program counts the bytes that calloc, malloc and realloc are asked for
 * while GraphicsServiceCreate runs (the linker sends those calls to the
 * __wrap_ functions below). It also adds up the tables from the structure
 * sizes of this build, and checks that both numbers agree for one and for two
 * sessions. The table it prints then uses that sum for 64 sessions, the most a
 * service may have, without allocating that much here.
 *
 * Not counted: the allocator's own overhead for each allocation, the storage
 * for kept wait requests (allocated when the protocol is attached, one place
 * for each wait index), and buffer storage, which is made on create_buffer.
 */
#include "backend.h"
#include "../../modules/graphics/common/private.h"
#include <os/fence_pool.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#define TEST_ACCESSES     64U
#define TEST_DEPENDENCIES 16U
#define TEST_CONTEXTS     2U
#define TEST_MAX_SESSIONS 64U
#define TEST_KIB          1024.0
#define TEST_MIB          (1024.0 * 1024.0)

void* __real_calloc(size_t count, size_t size);
void* __real_malloc(size_t size);
void* __real_realloc(void* pointer, size_t size);

/**
 * Allocations counted while Counting is set.
 * Bytes: Bytes asked for. Calls: Number of calls.
 */
static struct {
    bool   Counting;
    size_t Bytes;
    size_t Calls;
} g_count;

void*
__wrap_calloc(
    _In_    size_t count,
    _In_    size_t size)
{
    if (g_count.Counting) {
        g_count.Bytes += count * size;
        g_count.Calls++;
    }
    return __real_calloc(count, size);
}

void*
__wrap_malloc(
    _In_    size_t size)
{
    if (g_count.Counting) {
        g_count.Bytes += size;
        g_count.Calls++;
    }
    return __real_malloc(size);
}

void*
__wrap_realloc(
    _In_    void*  pointer,
    _In_    size_t size)
{
    if (g_count.Counting) {
        g_count.Bytes += size;
        g_count.Calls++;
    }
    return __real_realloc(pointer, size);
}

/**
 * The tables of one session, in bytes.
 * Buffers: Buffer slots and the libos reservation of each buffer.
 * Mappings: Mapping slots.
 * Jobs: Job slots, their access, dependency and libos scratch arrays, and
 *       the wait table.
 * Session: The session slot, its context slots and the libos reservation that
 *          session jobs publish on.
 * ReservationCalls: One allocation for each buffer's reservation and one for
 *                   the session reservation.
 */
struct __SessionTables {
    size_t Buffers;
    size_t Mappings;
    size_t Jobs;
    size_t Session;
    size_t ReservationCalls;
};

static struct GraphicsResourceLimits
__Limits(
    _In_    uint32_t buffers,
    _In_    uint32_t jobs)
{
    struct GraphicsResourceLimits limits = {
        .MaxBuffers = buffers,
        .MaxJobs = jobs,
        .MaxBufferBytes = 4096,
        .MaxSessionBytes = 4096,
        .MaxJobAccesses = TEST_ACCESSES,
        .MaxJobDependencies = TEST_DEPENDENCIES
    };

    return limits;
}

/** Add up the tables of one session, as resources.c and service.c allocate them. */
static struct __SessionTables
__SessionSize(
    _In_    const struct GraphicsResourceLimits* limits)
{
    struct __SessionTables tables;
    size_t                 buffers = limits->MaxBuffers;
    size_t                 jobs = limits->MaxJobs;
    size_t                 accesses = limits->MaxJobAccesses;
    size_t                 dependencies = limits->MaxJobDependencies;
    size_t                 scratch = accesses * (jobs - 1);

    tables.Buffers = buffers * (sizeof(struct GraphicsBufferSlot) + OSBufferReservationSize(limits->MaxJobs));
    tables.Mappings = buffers * sizeof(struct GraphicsMappingSlot);
    tables.Jobs = jobs * (sizeof(struct GraphicsJobSlot) +
        accesses * sizeof(struct GraphicsJobAccessRecord) +
        dependencies * sizeof(struct GraphicsObjectRef) +
        dependencies * sizeof(OSFenceReference_t) +
        accesses * sizeof(OSBufferAccessRequest_t) +
        scratch * sizeof(OSBufferDependency_t) +
        sizeof(struct GraphicsWaitSlot));
    tables.Session = sizeof(struct GraphicsSessionSlot) + TEST_CONTEXTS * sizeof(struct GraphicsContextSlot) +
        OSBufferReservationSize(1);
    tables.ReservationCalls = buffers + 1;
    return tables;
}

/** Bytes of a whole service, from the structure sizes. */
static size_t
__ServiceSize(
    _In_    const struct GraphicsResourceLimits* limits,
    _In_    uint32_t                             sessions)
{
    struct __SessionTables tables = __SessionSize(limits);
    size_t                 perSession = tables.Buffers + tables.Mappings + tables.Jobs + tables.Session;
    size_t                 shared;

    // One fence pool for all sessions, and admission scratch for one job.
    shared = sizeof(struct GraphicsService) +
        OSFencePoolSize(sessions * (limits->MaxJobs + limits->MaxBuffers)) +
        limits->MaxJobAccesses * sizeof(struct GraphicsResolvedAccess) +
        limits->MaxJobAccesses * sizeof(OSBufferAccessRequest_t);
    return shared + sessions * perSession;
}

/** Create a service and count what its creation allocates. */
static size_t
__CountedSize(
    _In_    const struct GraphicsResourceLimits* limits,
    _In_    uint32_t                             sessions,
    _Out_   size_t*                              callsOut)
{
    struct GraphicsTestBackend backend = { 0 };
    struct GraphicsService*    service;
    oserr_t                    status;

    g_count.Bytes = 0;
    g_count.Calls = 0;
    g_count.Counting = true;
    status = GraphicsTestCreateWithLimits(&backend, 1, sessions, limits, &service);
    g_count.Counting = false;
    assert(status == OS_EOK);
    assert(GraphicsServiceDestroy(service) == OS_EOK);
    *callsOut = g_count.Calls;
    return g_count.Bytes;
}

static void
__Row(
    _In_    uint32_t buffers,
    _In_    uint32_t jobs)
{
    struct GraphicsResourceLimits limits = __Limits(buffers, jobs);
    struct __SessionTables        tables = __SessionSize(&limits);
    size_t                        pool = OSFencePoolSize(limits.MaxJobs + limits.MaxBuffers);
    size_t                        oneSession;
    size_t                        calls;
    size_t                        i;

    // The sum of the structure sizes must be exactly what creation allocates,
    // with one session and with two. Then the sum also holds for 64.
    for (i = 1; i <= 2; i++) {
        assert(__CountedSize(&limits, (uint32_t)i, &calls) == __ServiceSize(&limits, (uint32_t)i));
    }
    oneSession = tables.Buffers + tables.Mappings + tables.Jobs + tables.Session + pool;
    printf("| %4u | %2u | %9.1f KiB | %9.1f KiB | %9.1f KiB | %9.1f KiB | %9.1f KiB | %8.1f MiB | %7zu |\n",
        buffers, jobs,
        tables.Buffers / TEST_KIB, tables.Mappings / TEST_KIB, tables.Jobs / TEST_KIB, pool / TEST_KIB,
        oneSession / TEST_KIB,
        __ServiceSize(&limits, TEST_MAX_SESSIONS) / TEST_MIB,
        TEST_MAX_SESSIONS * tables.ReservationCalls);
}

int
main(void)
{
    uint32_t buffers[] = { 64, 1024, 4096 };
    uint32_t jobs[] = { 8, 64 };
    size_t   i;
    size_t   j;

    printf("Bytes set aside at service start, %u accesses and %u dependencies for each job, "
           "%u contexts for each session.\n", TEST_ACCESSES, TEST_DEPENDENCIES, TEST_CONTEXTS);
    printf("Buffer slot %zu bytes, reservation %zu bytes with 8 readers and %zu with 64, "
           "mapping slot %zu bytes, fence pool slot about %zu bytes.\n",
        sizeof(struct GraphicsBufferSlot), OSBufferReservationSize(8), OSBufferReservationSize(64),
        sizeof(struct GraphicsMappingSlot), (OSFencePoolSize(64) - OSFencePoolSize(32)) / 32);
    printf("| Buffers | Jobs | Buffer table | Mapping table | Job tables | Fences | One session | "
           "64 sessions | Reservation allocations, 64 sessions |\n");
    for (i = 0; i < sizeof(buffers) / sizeof(buffers[0]); i++) {
        for (j = 0; j < sizeof(jobs) / sizeof(jobs[0]); j++) {
            __Row(buffers[i], jobs[j]);
        }
    }
    puts("table sizes: the counted allocations match the structure sizes");
    return 0;
}
