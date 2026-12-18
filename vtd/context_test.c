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
 * VT-d backend tests: requester ID reservations, root and context entries,
 * and the invalidations after connect and disconnect, checked through the
 * model's translate call. Expected entry values are written out as numbers,
 * not taken from the backend's registers.h.
 */

#include "model.h"
#include <string.h>

// A time step that uses up the 100 ms budget in ten timer reads.
#define __SLOW_STEP 10000000ULL

static void
__Lock(VTDUnit_t* unit)
{
    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));
}

static void
__Unlock(VTDUnit_t* unit)
{
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
}

// The 16-byte root entry of a bus, as the unit sees it.
static const uint64_t*
__RootEntry(uint32_t bus)
{
    return VTDTestTableView(VTDModelGet64(0x20) + bus * 16U, 16);
}

// The 16-byte context entry of a requester, as the unit sees it.
static const uint64_t*
__ContextEntry(VTDUnit_t* unit, uint16_t requesterID)
{
    return VTDTestTableView(unit->ContextTables[requesterID >> 8].Block.PhysicalAddress +
                            (requesterID & 0xFFU) * 16U, 16);
}

static uint32_t
__Translate(uint16_t requesterID)
{
    uint64_t physical;

    return VTDModelTranslate(requesterID, 0x3008, VTDModelRead, &physical);
}

// No requester of a bus is reserved.
static bool
__BusFree(VTDUnit_t* unit, uint32_t bus)
{
    const uint64_t* reserved = unit->ContextTables[bus].Reserved;

    return reserved[0] == 0 && reserved[1] == 0 && reserved[2] == 0 && reserved[3] == 0;
}

// Lists and IDs that prepare refuses, each without a reservation, a page or
// a record left behind.
static void
__RequesterChecks(void)
{
    static uint32_t  many[VTD_MAX_HARDWARE_IDS + 1U];
    const uint32_t   tooHigh = 0x10000;
    const uint32_t   highest = 0xFFFF;
    const uint32_t   twice[] = { 5, 6, 5 };
    VTDConnection_t* connection = NULL;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    size_t           pages;
    size_t           heap;

    for (uint32_t i = 0; i < VTD_MAX_HARDWARE_IDS + 1U; i++) {
        many[i] = i;
    }

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    pages = VTDModelPoolPagesInUse(unit);
    heap = g_heapCount;

    assert(VTDHardwareIDsPrepare(space, NULL, 1, (void**)&connection) == OS_EINVALPARAMS);
    assert(VTDHardwareIDsPrepare(space, many, 0, (void**)&connection) == OS_EINVALPARAMS);
    assert(VTDHardwareIDsPrepare(space, many, VTD_MAX_HARDWARE_IDS + 1U, (void**)&connection) == OS_EINVALPARAMS);
    assert(VTDHardwareIDsPrepare(space, &tooHigh, 1, (void**)&connection) == OS_ENOTSUPPORTED);
    assert(VTDHardwareIDsPrepare(space, twice, 3, (void**)&connection) == OS_EINVALPARAMS);
    g_failHeapAfter = 0;
    assert(VTDHardwareIDsPrepare(space, &highest, 1, (void**)&connection) == OS_EOOM);
    g_failHeapAfter = -1;
    assert(connection == NULL && space->Connection == NULL && g_heapCount == heap);
    assert(VTDModelPoolPagesInUse(unit) == pages && __BusFree(unit, 0) && __BusFree(unit, 255));
    assert(unit->ContextTables[0].State == VTDContextTableMissing);
    assert(unit->ContextTables[255].State == VTDContextTableMissing);

    // Every device and function of bus 0 in one connection, and the highest
    // requester ID (ff:1f.7).
    assert(VTDHardwareIDsPrepare(space, many, VTD_MAX_HARDWARE_IDS, (void**)&connection) == OS_EOK);
    assert(unit->ContextTables[0].Reserved[3] == UINT64_MAX && space->Connection == connection);
    VTDHardwareIDsDestroy(space, connection);
    connection = NULL;
    assert(VTDHardwareIDsPrepare(space, &highest, 1, (void**)&connection) == OS_EOK);
    assert(unit->ContextTables[255].Reserved[3] == (1ULL << 63));
    VTDHardwareIDsDestroy(space, connection);
    assert(__BusFree(unit, 0) && __BusFree(unit, 255) && space->Connection == NULL);

    // The pages of bus 0 and bus 255 stay with the unit.
    assert(VTDModelPoolPagesInUse(unit) == pages + 2U);
    assert(unit->ContextTables[255].State == VTDContextTableAllocated);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The pool has one free page and the connection needs two context tables.
// Prepare frees the page it took and reserves nothing.
static void
__PrepareRollback(void)
{
    static DMAIOMMUMemoryBlock_t blocks[VTD_MEMORY_POOL_SIZE / DMA_IOMMU_MEMORY_PAGE_SIZE];
    const uint32_t               requesters[] = { VTD_MODEL_REQUESTER(1, 1, 0), VTD_MODEL_REQUESTER(2, 1, 0) };
    VTDConnection_t*             connection = NULL;
    VTDSpace_t*                  space;
    VTDUnit_t*                   unit;
    size_t                       count = 0;
    size_t                       pages;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    while (DMAIOMMUMemoryAllocate(&unit->Base.Memory, 4096, 4096, &blocks[count]) == OS_EOK) {
        count++;
    }
    count--;
    assert(DMAIOMMUMemoryFree(&unit->Base.Memory, &blocks[count]) == OS_EOK);
    pages = VTDModelPoolPagesInUse(unit);

    assert(VTDHardwareIDsPrepare(space, requesters, 2, (void**)&connection) == OS_EOOM);
    assert(connection == NULL && space->Connection == NULL && VTDModelPoolPagesInUse(unit) == pages);
    assert(unit->ContextTables[1].State == VTDContextTableMissing && unit->ContextTables[1].Block.Length == 0);
    assert(unit->ContextTables[2].State == VTDContextTableMissing);
    assert(__BusFree(unit, 1) && __BusFree(unit, 2));

    for (size_t i = 0; i < count; i++) {
        assert(DMAIOMMUMemoryFree(&unit->Base.Memory, &blocks[i]) == OS_EOK);
    }
    assert(VTDHardwareIDsPrepare(space, requesters, 2, (void**)&connection) == OS_EOK);
    VTDHardwareIDsDestroy(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Two spaces cannot hold the same requester, and one space holds one
// connection. Prepare writes nothing the unit sees, and a connection that
// never connected disconnects without a queue entry and releases its
// requesters.
static void
__Reservations(void)
{
    const uint32_t   first[] = { VTD_MODEL_REQUESTER(0, 1, 0), VTD_MODEL_REQUESTER(1, 0, 0) };
    const uint32_t   taken[] = { VTD_MODEL_REQUESTER(1, 0, 0) };
    const uint32_t   partlyTaken[] = { VTD_MODEL_REQUESTER(0, 2, 0), VTD_MODEL_REQUESTER(0, 1, 0) };
    const uint32_t   other[] = { VTD_MODEL_REQUESTER(0, 2, 0) };
    const uint32_t   newBus[] = { VTD_MODEL_REQUESTER(2, 0, 0) };
    VTDConnection_t* connectionA = NULL;
    VTDConnection_t* connectionB = NULL;
    VTDConnection_t* connectionC = NULL;
    VTDSpace_t*      spaceA;
    VTDSpace_t*      spaceB;
    VTDUnit_t*       unit;
    uint32_t         writes;
    uint32_t         entries;
    size_t           pages;
    size_t           heap;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    spaceA = VTDModelSpace(unit);
    spaceB = VTDModelSpace(unit);
    writes = g_vtdModel.Writes;
    entries = g_vtdModel.Queue.Entries;

    assert(VTDHardwareIDsPrepare(spaceA, first, 2, (void**)&connectionA) == OS_EOK);
    assert(g_vtdModel.Writes == writes && g_vtdModel.Queue.Entries == entries);
    assert(__RootEntry(0)[0] == 0 && __RootEntry(1)[0] == 0);
    assert(unit->ContextTables[0].State == VTDContextTableAllocated);
    assert(unit->ContextTables[1].State == VTDContextTableAllocated);
    assert(__Translate(VTD_MODEL_REQUESTER(0, 1, 0)) == VTD_MODEL_ROOT_NOT_PRESENT);

    assert(VTDHardwareIDsPrepare(spaceB, taken, 1, (void**)&connectionB) == OS_EEXISTS);
    assert(VTDHardwareIDsPrepare(spaceB, partlyTaken, 2, (void**)&connectionB) == OS_EEXISTS);
    assert(connectionB == NULL && spaceB->Connection == NULL);
    assert(VTDHardwareIDsPrepare(spaceB, other, 1, (void**)&connectionB) == OS_EOK);
    assert(spaceB->Connection == connectionB);

    assert(VTDHardwareIDsDisconnect(spaceA, connectionA, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(connectionA->Phase == VTDConnectionDisconnected && g_vtdModel.Queue.Entries == entries);
    VTDHardwareIDsDestroy(spaceA, connectionA);
    assert(spaceA->Connection == NULL && __BusFree(unit, 1));
    assert(VTDHardwareIDsPrepare(spaceA, taken, 1, (void**)&connectionC) == OS_EOK);
    assert(spaceA->Connection == connectionC);

    // A space holds one connection. A second prepare is refused before the
    // list is looked at, and reserves and allocates nothing: bus 2 gets no
    // context table.
    connectionA = NULL;
    pages = VTDModelPoolPagesInUse(unit);
    heap = g_heapCount;
    assert(VTDHardwareIDsPrepare(spaceA, newBus, 1, (void**)&connectionA) == OS_EBUSY);
    assert(VTDHardwareIDsPrepare(spaceA, NULL, 0, (void**)&connectionA) == OS_EBUSY);
    assert(connectionA == NULL && spaceA->Connection == connectionC);
    assert(VTDModelPoolPagesInUse(unit) == pages && g_heapCount == heap);
    assert(unit->ContextTables[2].State == VTDContextTableMissing && __BusFree(unit, 2));

    VTDHardwareIDsDestroy(spaceA, connectionC);
    VTDHardwareIDsDestroy(spaceB, connectionB);
    assert(__BusFree(unit, 0) && __BusFree(unit, 1));
    VTDSpaceDestroy(unit, spaceA);
    VTDSpaceDestroy(unit, spaceB);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Three requesters on bus 0. Connect links the context table and writes
// three entries, each followed by a context cache invalidation that names
// domain 0 and an IOTLB invalidation of the domain. The model watches one
// entry at every barrier and flush, so it is never seen half written. After
// the accesses through the mapping are cached, disconnect must drop the
// cached context entries and translations, or the model still translates.
static void
__ConnectOneBus(unsigned int options)
{
    const uint32_t   requesters[] = {
        VTD_MODEL_REQUESTER(0, 1, 0), VTD_MODEL_REQUESTER(0, 2, 0), VTD_MODEL_REQUESTER(0, 0x1F, 3)
    };
    uint64_t         width = (options & VTD_MODEL_39BIT) != 0 ? 1U : 2U;
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    const uint64_t*  entry;
    uint32_t         devices;
    uint32_t         domains;
    uint64_t         physical;

    unit = VTDModelStartWith(options);
    __Lock(unit);
    space = VTDModelSpace(unit);
    g_vtdModel.Watch = true;
    g_vtdModel.WatchRequester = (uint16_t)requesters[1];
    devices = g_vtdModel.Caches.ContextDevice;
    domains = g_vtdModel.Caches.IOTLBDomain;

    connection = VTDModelConnect(space, requesters, 3);
    assert(g_vtdModel.Caches.ContextDevice == devices + 3U && g_vtdModel.Caches.IOTLBDomain == domains + 3U);
    assert(g_vtdModel.Caches.LastContext == (0x31ULL | ((uint64_t)requesters[2] << 32)));
    assert(g_vtdModel.Caches.LastIOTLB == (0xE2ULL | ((uint64_t)space->DomainID << 16)));
    assert(unit->ContextTables[0].State == VTDContextTableLinked);
    assert(__RootEntry(0)[0] == (unit->ContextTables[0].Block.PhysicalAddress | 1U) && __RootEntry(0)[1] == 0);
    for (size_t i = 0; i < 3; i++) {
        entry = __ContextEntry(unit, (uint16_t)requesters[i]);
        assert(entry[0] == (space->Table.Root.PhysicalAddress | 1U));
        assert(entry[1] == (width | ((uint64_t)space->DomainID << 8)));
    }

    mapping = VTDModelMap(space, 0x3000, 0x12345000, 4096, DMABidirectional);
    for (size_t i = 0; i < 3; i++) {
        assert(VTDModelTranslate((uint16_t)requesters[i], 0x3008, VTDModelWrite, &physical) == VTD_MODEL_TRANSLATED);
        assert(physical == 0x12345008ULL);
    }
    assert(__Translate(VTD_MODEL_REQUESTER(0, 3, 0)) == VTD_MODEL_CONTEXT_NOT_PRESENT);
    assert(__Translate(VTD_MODEL_REQUESTER(1, 1, 0)) == VTD_MODEL_ROOT_NOT_PRESENT);

    devices = g_vtdModel.Caches.ContextDevice;
    domains = g_vtdModel.Caches.IOTLBDomain;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(g_vtdModel.Caches.ContextDevice == devices + 3U && g_vtdModel.Caches.IOTLBDomain == domains + 3U);
    assert(g_vtdModel.Caches.LastContext ==
           (0x31ULL | ((uint64_t)requesters[2] << 32) | ((uint64_t)space->DomainID << 16)));
    for (size_t i = 0; i < 3; i++) {
        assert(__Translate((uint16_t)requesters[i]) == VTD_MODEL_CONTEXT_NOT_PRESENT);
        entry = __ContextEntry(unit, (uint16_t)requesters[i]);
        assert(entry[0] == 0 && entry[1] == 0);
    }
    assert(__RootEntry(0)[0] == (unit->ContextTables[0].Block.PhysicalAddress | 1U));
    VTDHardwareIDsDestroy(space, connection);
    g_vtdModel.Watch = false;

    VTDModelUnmap(space, mapping);
    VTDSpaceDestroy(unit, space);
    assert(VTDModelPoolPagesInUse(unit) == 4U);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Requesters on bus 0 and bus 5 get two context tables. Both stay linked
// after the space is gone, and the unit's destroy returns them with every
// other page of the pool (VTDModelEnd checks that).
static void
__ConnectTwoBuses(void)
{
    const uint32_t   requesters[] = {
        VTD_MODEL_REQUESTER(0, 1, 0), VTD_MODEL_REQUESTER(5, 2, 0), VTD_MODEL_REQUESTER(5, 2, 1)
    };
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, requesters, 3);
    assert(VTDModelPoolPagesInUse(unit) == 6U);
    assert(unit->ContextTables[0].State == VTDContextTableLinked);
    assert(unit->ContextTables[5].State == VTDContextTableLinked);
    assert(__RootEntry(5)[0] == (unit->ContextTables[5].Block.PhysicalAddress | 1U));

    mapping = VTDModelMap(space, 0x3000, 0x12345000, 4096, DMAToDevice);
    for (size_t i = 0; i < 3; i++) {
        assert(__Translate((uint16_t)requesters[i]) == VTD_MODEL_TRANSLATED);
    }
    assert(__Translate(VTD_MODEL_REQUESTER(5, 3, 0)) == VTD_MODEL_CONTEXT_NOT_PRESENT);

    VTDModelDisconnect(space, connection);
    for (size_t i = 0; i < 3; i++) {
        assert(__Translate((uint16_t)requesters[i]) == VTD_MODEL_CONTEXT_NOT_PRESENT);
    }
    VTDModelUnmap(space, mapping);
    VTDSpaceDestroy(unit, space);
    assert(VTDModelPoolPagesInUse(unit) == 5U && __RootEntry(5)[0] != 0);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Timeouts of connect and disconnect, with three requesters:
// 1. The first wait of connect is held. Connect stops at requester 0, and a
//    second connect is refused.
// 2. Disconnect while that wait is still held clears the present bits and
//    stops at its own first batch.
// 3. Disconnect again with the waits from the third on held. It finishes
//    requester 0 and stops at requester 1.
// 4. The last disconnect goes on at requester 1 and submits only the batch of
//    requester 2.
static void
__ConnectTimeouts(void)
{
    const uint32_t   requesters[] = {
        VTD_MODEL_REQUESTER(0, 1, 0), VTD_MODEL_REQUESTER(0, 2, 0), VTD_MODEL_REQUESTER(0, 3, 0)
    };
    VTDConnection_t* connection = NULL;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    uint32_t         tailWrites;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(VTDHardwareIDsPrepare(space, requesters, 3, (void**)&connection) == OS_EOK);

    g_vtdModel.Queue.HoldWaits = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    assert(VTDHardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(connection->Phase == VTDConnectionInvalidateNew && connection->Index == 0);
    assert(connection->Batch.State == VTDBatchSubmitted);
    assert(VTDHardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EBUSY);

    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(connection->Phase == VTDConnectionInvalidateOld && connection->Index == 0);
    for (size_t i = 0; i < 3; i++) {
        assert((__ContextEntry(unit, (uint16_t)requesters[i])[0] & 1U) == 0);
    }

    // The waits of connect's batch and of requester 0 finish, the one of
    // requester 1 is held.
    g_vtdModel.Queue.HoldWaits = false;
    g_vtdModel.Queue.HoldWaitFrom = g_vtdModel.Queue.Waits + 3U;
    g_vtdModel.TimeStep = 1000;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(connection->Phase == VTDConnectionInvalidateOld && connection->Index == 1);

    tailWrites = g_vtdModel.TailWrites;
    g_vtdModel.Queue.HoldWaitFrom = 0;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(connection->Phase == VTDConnectionDisconnected && g_vtdModel.TailWrites == tailWrites + 1U);
    for (size_t i = 0; i < 3; i++) {
        assert(__Translate((uint16_t)requesters[i]) == VTD_MODEL_CONTEXT_NOT_PRESENT);
        assert(__ContextEntry(unit, (uint16_t)requesters[i])[1] == 0);
    }
    VTDHardwareIDsDestroy(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Answers the unit cached before a connect. A unit in caching mode keeps the
// "not present" answers of a requester, tagged with domain ID 0: first
// "root entry not present", and once another requester linked the bus,
// "context entry not present". Connect must drop them by naming domain 0.
// Without caching mode the model keeps no such answer. The second requester
// is connected to a second space with its own mapping, as a space holds one
// connection.
static void
__AnswersBeforeConnect(unsigned int options)
{
    const uint32_t   first = VTD_MODEL_REQUESTER(0, 1, 0);
    const uint32_t   second = VTD_MODEL_REQUESTER(0, 2, 0);
    VTDConnection_t* firstConnection;
    VTDConnection_t* secondConnection;
    VTDMapping_t*    mapping;
    VTDMapping_t*    secondMapping;
    VTDSpace_t*      space;
    VTDSpace_t*      secondSpace;
    VTDUnit_t*       unit;
    uint64_t         physical;
    uint32_t         hits;
    uint32_t         cached = (options & VTD_MODEL_CACHING_MODE) != 0 ? 1U : 0U;

    unit = VTDModelStartWith(options);
    __Lock(unit);
    space = VTDModelSpace(unit);
    secondSpace = VTDModelSpace(unit);
    mapping = VTDModelMap(space, 0x3000, 0x12345000, 4096, DMAToDevice);
    secondMapping = VTDModelMap(secondSpace, 0x3000, 0x22345000, 4096, DMAToDevice);

    assert(__Translate((uint16_t)first) == VTD_MODEL_ROOT_NOT_PRESENT);
    hits = g_vtdModel.Caches.ContextHits;
    assert(__Translate((uint16_t)first) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(g_vtdModel.Caches.ContextHits == hits + cached);
    firstConnection = VTDModelConnect(space, &first, 1);
    assert(__Translate((uint16_t)first) == VTD_MODEL_TRANSLATED);

    assert(__Translate((uint16_t)second) == VTD_MODEL_CONTEXT_NOT_PRESENT);
    hits = g_vtdModel.Caches.ContextHits;
    assert(__Translate((uint16_t)second) == VTD_MODEL_CONTEXT_NOT_PRESENT);
    assert(g_vtdModel.Caches.ContextHits == hits + cached);
    secondConnection = VTDModelConnect(secondSpace, &second, 1);
    assert(VTDModelTranslate((uint16_t)second, 0x3008, VTDModelRead, &physical) == VTD_MODEL_TRANSLATED);
    assert(physical == 0x22345008ULL);

    VTDModelDisconnect(secondSpace, secondConnection);
    VTDModelDisconnect(space, firstConnection);
    VTDModelUnmap(secondSpace, secondMapping);
    VTDModelUnmap(space, mapping);
    VTDSpaceDestroy(unit, secondSpace);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// While the unit reads none of the disconnect's invalidations, it still
// answers from its caches. The answers change only once the invalidations
// run.
static void
__CachedAnswersUntilInvalidated(void)
{
    const uint32_t   requester = VTD_MODEL_REQUESTER(0, 1, 0);
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);
    mapping = VTDModelMap(space, 0x3000, 0x12345000, 4096, DMAToDevice);
    assert(__Translate((uint16_t)requester) == VTD_MODEL_TRANSLATED);

    g_vtdModel.Queue.HoldEntries = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert((__ContextEntry(unit, (uint16_t)requester)[0] & 1U) == 0);
    assert(__Translate((uint16_t)requester) == VTD_MODEL_TRANSLATED);

    g_vtdModel.Queue.HoldEntries = false;
    g_vtdModel.TimeStep = 1000;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(__Translate((uint16_t)requester) == VTD_MODEL_CONTEXT_NOT_PRESENT);
    VTDHardwareIDsDestroy(space, connection);
    VTDModelUnmap(space, mapping);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A connection that is still connected is not released, and the unit fails.
static void
__PinnedDestroyConnected(void)
{
    const uint32_t   requester = VTD_MODEL_REQUESTER(0, 1, 0);
    VTDConnection_t* connection;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);
    VTDHardwareIDsDestroy(space, connection);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && strstr(g_firstError, "is active") != NULL);
    assert(space->Connection == connection && !__BusFree(unit, 0));
    __Unlock(unit);
}

// A connection destroyed through another space is not released, and the unit
// fails.
static void
__PinnedDestroyThroughOtherSpace(void)
{
    const uint32_t   requester = VTD_MODEL_REQUESTER(0, 1, 0);
    const uint32_t   otherRequester = VTD_MODEL_REQUESTER(0, 2, 0);
    VTDConnection_t* connection = NULL;
    VTDConnection_t* otherConnection = NULL;
    VTDSpace_t*      space;
    VTDSpace_t*      other;
    VTDUnit_t*       unit;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    other = VTDModelSpace(unit);
    assert(VTDHardwareIDsPrepare(space, &requester, 1, (void**)&connection) == OS_EOK);
    assert(VTDHardwareIDsPrepare(other, &otherRequester, 1, (void**)&otherConnection) == OS_EOK);
    VTDHardwareIDsDestroy(other, connection);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && strstr(g_firstError, "belongs to another space") != NULL);
    assert(space->Connection == connection && other->Connection == otherConnection);
    __Unlock(unit);
}

// The record of a bus says it has no context table when connect wants to
// link it. That means the driver state is broken: connect fails the unit and
// writes no entry.
static void
__PinnedTableMissingAtConnect(void)
{
    const uint32_t   requester = VTD_MODEL_REQUESTER(0, 1, 0);
    VTDConnection_t* connection = NULL;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(VTDHardwareIDsPrepare(space, &requester, 1, (void**)&connection) == OS_EOK);
    unit->ContextTables[0].State = VTDContextTableMissing;
    assert(VTDHardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EUNKNOWN);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && strstr(g_firstError, "no context table to link") != NULL);
    assert(connection->Phase == VTDConnectionPrepared && __RootEntry(0)[0] == 0);
    __Unlock(unit);
}

// A space that still has a connection is not freed, and the unit fails.
static void
__PinnedSpaceWithConnection(void)
{
    const uint32_t   requester = VTD_MODEL_REQUESTER(0, 1, 0);
    VTDConnection_t* connection = NULL;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(VTDHardwareIDsPrepare(space, &requester, 1, (void**)&connection) == OS_EOK);
    VTDSpaceDestroy(unit, space);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && strstr(g_firstError, "still in use") != NULL);
    __Unlock(unit);
}

void
VTDContextTests(void)
{
    const unsigned int options[] = {
        0, VTD_MODEL_COHERENT, VTD_MODEL_CACHING_MODE, VTD_MODEL_39BIT,
        VTD_MODEL_COHERENT | VTD_MODEL_CACHING_MODE | VTD_MODEL_39BIT
    };

    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        __ConnectOneBus(options[i]);
        __AnswersBeforeConnect(options[i]);
    }
    __RequesterChecks();
    __PrepareRollback();
    __Reservations();
    __ConnectTwoBuses();
    __ConnectTimeouts();
    __CachedAnswersUntilInvalidated();
    VTDModelPinned(__PinnedDestroyConnected);
    VTDModelPinned(__PinnedDestroyThroughOtherSpace);
    VTDModelPinned(__PinnedTableMissingAtConnect);
    VTDModelPinned(__PinnedSpaceWithConnection);
}
