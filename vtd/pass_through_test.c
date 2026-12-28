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
 * VT-d backend tests: functions that are passed through from the start of the
 * unit until their first connect (docs/iommu-passthrough-until-connect.md). The
 * model lets such a function reach every address untranslated and refuses a
 * function without a present entry. Expected entry and queue values are written
 * out as numbers, not taken from the backend's registers.h.
 */

#include "model.h"
#include <string.h>

// A time step that uses up the 100 ms budget in ten timer reads.
#define __SLOW_STEP 10000000ULL

// Two functions on bus 0 and one on bus 5 that firmware still uses.
static const uint16_t g_functions[] = {
    VTD_MODEL_REQUESTER(0, 2, 0), VTD_MODEL_REQUESTER(0, 0x14, 0), VTD_MODEL_REQUESTER(5, 0x1F, 7)
};
#define __GRAPHICS g_functions[0]
#define __USB      g_functions[1]
#define __BEHIND   g_functions[2]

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

// The 16-byte context entry of a requester, as the unit sees it.
static const uint64_t*
__ContextEntry(VTDUnit_t* unit, uint16_t requesterID)
{
    return VTDTestTableView(unit->ContextTables[requesterID >> 8].Block.PhysicalAddress +
                            (requesterID & 0xFFU) * 16U, 16);
}

static bool
__IsEntryEmpty(VTDUnit_t* unit, uint16_t requesterID)
{
    const uint64_t* entry = __ContextEntry(unit, requesterID);

    return entry[0] == 0 && entry[1] == 0;
}

// Tells how one access ended: 'u' untranslated, 't' translated, 'r' refused.
static char
__Access(uint16_t requesterID, uint64_t address, enum VTDModelAccess access)
{
    uint64_t physical;

    if (VTDModelTranslate(requesterID, address, access, &physical) != VTD_MODEL_TRANSLATED) {
        return 'r';
    }
    return physical == address ? 'u' : 't';
}

static char
__Read(uint16_t requesterID)
{
    return __Access(requesterID, 0x3008, VTDModelRead);
}

// Lets a device read through the whole call that follows.
static void
__StartProbe(uint16_t requesterID)
{
    memset(&g_vtdModel.Probe, 0, sizeof(g_vtdModel.Probe));
    g_vtdModel.Probe.Running = true;
    g_vtdModel.Probe.RequesterID = requesterID;
    g_vtdModel.Probe.Address = 0x3008;
}

// Ends the probe and compares its answers.
static void
__ExpectAnswers(const char* answers)
{
    g_vtdModel.Probe.Running = false;
    assert(strcmp(g_vtdModel.Probe.Answers, answers) == 0);
}

static VTDUnit_t*
__Create(void)
{
    VTDDescription_t description = VTDModelDescription();
    VTDUnit_t*       unit = NULL;

    assert(VTDUnitCreate(&description, &unit) == OS_EOK);
    return unit;
}

// Lists that the backend refuses. The unit stays as it was, and no register is
// written.
static void
__ListChecks(void)
{
    const uint16_t twice[] = { 0x10, 0xA0, 0x10 };
    uint16_t       many[VTD_MAX_PASS_THROUGH + 1U];
    VTDUnit_t*     unit;

    for (uint32_t i = 0; i < VTD_MAX_PASS_THROUGH + 1U; i++) {
        many[i] = (uint16_t)(0xFFF8U + i);
    }

    VTDModelBegin(false);
    unit = __Create();
    assert(VTDUnitSetPassThrough(NULL, g_functions, 1) == OS_EINVALPARAMS);
    assert(VTDUnitSetPassThrough(unit, NULL, 1) == OS_EINVALPARAMS);
    assert(VTDUnitSetPassThrough(unit, g_functions, 0) == OS_EINVALPARAMS);
    assert(VTDUnitSetPassThrough(unit, many, VTD_MAX_PASS_THROUGH + 1U) == OS_EINVALPARAMS);
    assert(VTDUnitSetPassThrough(unit, twice, 3) == OS_EINVALPARAMS);
    assert(strstr(g_lastError, "requester 10 is listed twice") != NULL);
    assert(unit->PassThrough.Count == 0 && unit->DomainIDs[0] == 1U && g_warnings == 0);

    // The most functions, and then a second list.
    assert(VTDUnitSetPassThrough(unit, many, VTD_MAX_PASS_THROUGH) == OS_EOK);
    assert(unit->PassThrough.Count == 16 && unit->PassThrough.RequesterIDs[15] == 0x0007);
    assert(unit->DomainIDs[0] == 3U && g_warnings == 0);
    assert(VTDUnitSetPassThrough(unit, g_functions, 1) == OS_EBUSY);
    assert(unit->PassThrough.Count == 16 && unit->PassThrough.RequesterIDs[0] == 0xFFF8);
    assert(g_vtdModel.Writes == 0);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();

    // A unit that was started takes no list any more.
    unit = VTDModelStartWith(0);
    assert(VTDUnitSetPassThrough(unit, g_functions, 1) == OS_EBUSY);
    assert(unit->PassThrough.Count == 0 && unit->DomainIDs[0] == 1U);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The start writes one entry for each function before translation goes on. The
// model checks all the tables when it gets the root table. The functions reach
// every address, and every other function is refused.
static void
__StartWithList(unsigned int options)
{
    uint64_t    width = (options & VTD_MODEL_57BIT) != 0 ? 3U : ((options & VTD_MODEL_39BIT) != 0 ? 1U : 2U);
    VTDSpace_t* space;
    VTDUnit_t*  unit;

    unit = VTDModelStartPassThrough(options, g_functions, 3);
    assert(g_warnings == 1);
    assert(strcmp(g_lastWarning, "__WarnFunctions: VT-d unit at fed90000, segment 0, passes these functions through "
                                 "until they are connected: 00:02.0 00:14.0 05:1f.7") == 0);
    assert(VTDModelPoolPagesInUse(unit) == 5U);
    assert(unit->ContextTables[0].State == VTDContextTableLinked);
    assert(unit->ContextTables[5].State == VTDContextTableLinked);
    for (size_t i = 0; i < 3; i++) {
        assert(unit->PassThrough.States[i] == VTDPassThroughPresent);
        assert(__ContextEntry(unit, g_functions[i])[0] == 0x9U);
        assert(__ContextEntry(unit, g_functions[i])[1] == (width | 0x100U));
        assert(__Access(g_functions[i], 0x0, VTDModelRead) == 'u');
        assert(__Access(g_functions[i], 0x7C001234ULL, VTDModelWrite) == 'u');
        assert(__Access(g_functions[i], 0x12345678000ULL, VTDModelRead) == 'u');
    }
    assert(__Read(VTD_MODEL_REQUESTER(0, 2, 1)) == 'r' && __Read(VTD_MODEL_REQUESTER(0, 0x15, 0)) == 'r');
    assert(__Read(VTD_MODEL_REQUESTER(5, 0x1F, 6)) == 'r' && __Read(VTD_MODEL_REQUESTER(1, 2, 0)) == 'r');

    // The first space gets the ID behind the one of the pass through entries.
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(space->DomainID == 2U);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);

    // Destroy frees the context tables with the functions still passed through.
    // VTDModelEnd checks that every page is back.
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The line for the most functions fits in one log message and names the last one.
static void
__StartWithMostFunctions(void)
{
    uint16_t   requesterIDs[VTD_MAX_PASS_THROUGH];
    VTDUnit_t* unit;

    for (uint32_t i = 0; i < VTD_MAX_PASS_THROUGH; i++) {
        requesterIDs[i] = VTD_MODEL_REQUESTER(0xF0U + i, i, i % 8U);
    }
    unit = VTDModelStartPassThrough(0, requesterIDs, VTD_MAX_PASS_THROUGH);
    assert(g_warnings == 1 && strlen(g_lastWarning) <= 255U);
    assert(strstr(g_lastWarning, " f0:00.0 ") != NULL && strstr(g_lastWarning, " ff:0f.7") != NULL);
    for (uint32_t i = 0; i < VTD_MAX_PASS_THROUGH; i++) {
        assert(__Read(requesterIDs[i]) == 'u');
    }
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The register writes and the queue entries of a start. A list adds none, and a
// start without one takes no domain ID, no page and logs no warning.
static void
__StartSequence(void)
{
    for (uint32_t withList = 0; withList < 2; withList++) {
        VTDUnit_t*  unit = withList ? VTDModelStartPassThrough(0, g_functions, 3) : VTDModelStartWith(0);
        VTDSpace_t* space;
        const VTDModelWriteEntry_t expected[] = {
            { 0x38, 0x80000000U },                        // Fault interrupt masked.
            { 0x22C, 0x80000000U },                       // The one fault record freed.
            { 0x34, 0x71 },                               // Fault status cleared.
            { 0x88, 0 },                                  // Queue tail.
            { 0x90, unit->Queue.PhysicalAddress },
            { 0x18, 0x04000000U },                        // Queue on.
            { 0x20, unit->RootTable.PhysicalAddress },
            { 0x18, 0x44000000U },                        // Set the root table.
            { 0x88, 0x30 },                               // Two global invalidations and a wait entry.
            { 0x18, 0x84000000U },                        // Translation on.
        };

        assert(g_vtdModel.Writes == sizeof(expected) / sizeof(expected[0]));
        for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
            assert(g_vtdModel.WriteLog[i].Offset == expected[i].Offset);
            assert(g_vtdModel.WriteLog[i].Value == expected[i].Value);
        }
        assert(g_vtdModel.Queue.Entries == 3 && g_vtdModel.Caches.ContextGlobal == 1);
        assert(g_vtdModel.Caches.IOTLBGlobal == 1);
        assert(g_warnings == withList && VTDModelPoolPagesInUse(unit) == (withList ? 5U : 3U));

        __Lock(unit);
        space = VTDModelSpace(unit);
        assert(space->DomainID == (withList ? 2U : 1U));
        VTDSpaceDestroy(unit, space);
        __Unlock(unit);
        assert(VTDUnitDestroy(&unit) == OS_EOK);
        VTDModelEnd();
    }
}

// A unit that can't pass a device through names the functions, starts as before
// and refuses them.
static void
__UnitWithoutAbility(void)
{
    VTDUnit_t*  unit;
    VTDSpace_t* space;

    VTDModelBeginWith(VTD_MODEL_NO_PASS);
    unit = __Create();
    assert(VTDUnitSetPassThrough(unit, g_functions, 2) == OS_ENOTSUPPORTED);
    assert(strcmp(g_lastWarning, "__WarnFunctions: VT-d unit at fed90000, segment 0, can't pass through and refuses "
                                 "these functions until they are connected: 00:02.0 00:14.0") == 0);
    assert(g_warnings == 1 && unit->PassThrough.Count == 0 && unit->DomainIDs[0] == 1U);

    assert(VTDUnitStart(unit) == OS_EOK && g_warnings == 1);
    assert(__Read(__GRAPHICS) == 'r' && __Read(__USB) == 'r');
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(space->DomainID == 1U);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A unit with 16 domain IDs gives out 2 to 15 when it passes a function through,
// also after its functions were connected.
static void
__DomainIDs(void)
{
    const uint32_t   requester = __GRAPHICS;
    VTDSpace_t*      spaces[14];
    VTDSpace_t*      other = NULL;
    VTDConnection_t* connection;
    VTDUnit_t*       unit;

    VTDModelBegin(false);
    VTDModelSet64(0x08, VTDModelGet64(0x08) & ~7ULL);
    VTDModelExpectPassThrough(g_functions, 1);
    unit = __Create();
    assert(VTDUnitSetPassThrough(unit, g_functions, 1) == OS_EOK && VTDUnitStart(unit) == OS_EOK);

    __Lock(unit);
    for (uint32_t round = 0; round < 2; round++) {
        for (uint32_t i = 0; i < 14; i++) {
            spaces[i] = VTDModelSpace(unit);
            assert(spaces[i]->DomainID == i + 2U);
        }
        assert(VTDSpaceCreate(unit, (void**)&other) == OS_ENOTSUPPORTED && other == NULL);
        connection = VTDModelConnect(spaces[3], &requester, 1);
        VTDModelDisconnect(spaces[3], connection);
        for (uint32_t i = 0; i < 14; i++) {
            VTDSpaceDestroy(unit, spaces[i]);
        }
    }
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Compares one queue entry with its first word. The second is zero.
static void
__ExpectQueueEntry(VTDUnit_t* unit, uint64_t position, uint64_t word)
{
    const VTDDescriptor_t* ring = unit->Queue.VirtualAddress;

    assert(ring[position % VTD_QUEUE_LENGTH].Words[0] == word && ring[position % VTD_QUEUE_LENGTH].Words[1] == 0);
}

// The connect of a function that is passed through, while the function reads all
// the time. It reaches memory untranslated, is refused once the unit has dropped
// the old entry, and is translated from the new entry on. The queue first gets
// the two invalidations for domain ID 1 and then those of every connect. After a
// disconnect the function is refused, and a second connect is a normal one.
static void
__Replace(unsigned int options)
{
    const uint32_t   requester = __USB;
    uint64_t         width = (options & VTD_MODEL_39BIT) != 0 ? 1U : 2U;
    uint64_t         source = (uint64_t)__USB << 32;
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    uint64_t         position;
    uint64_t         domain;
    size_t           lines;

    unit = VTDModelStartPassThrough(options, g_functions, 3);
    __Lock(unit);
    space = VTDModelSpace(unit);
    domain = (uint64_t)space->DomainID << 16;
    mapping = VTDModelMap(space, 0x3000, 0x12345000, 4096, DMABidirectional);
    assert(__Read(__GRAPHICS) == 'u' && __Read(__USB) == 'u');

    position = unit->QueueSubmitted;
    lines = g_debugLines;
    g_vtdModel.Watch = true;
    g_vtdModel.WatchRequester = __USB;
    __StartProbe(__USB);
    connection = VTDModelConnect(space, &requester, 1);
    assert(__Read(__USB) == 't');
    __ExpectAnswers("urt");
    assert(unit->QueueSubmitted == position + 6U);
    __ExpectQueueEntry(unit, position, 0x31ULL | 0x10000ULL | source);
    __ExpectQueueEntry(unit, position + 1U, 0xE2ULL | 0x10000ULL);
    __ExpectQueueEntry(unit, position + 3U, 0x31ULL | source);
    __ExpectQueueEntry(unit, position + 4U, 0xE2ULL | domain);
    assert(__ContextEntry(unit, __USB)[0] == (space->Table.Root.PhysicalAddress | 1U));
    assert(__ContextEntry(unit, __USB)[1] == (width | (uint64_t)space->DomainID << 8));
    assert(g_debugLines == lines + 1U);
    assert(strcmp(g_lastDebug, "__RemovePassThrough: VT-d unit at fed90000 no longer passes 00:14.0 through") == 0);
    assert(unit->PassThrough.States[0] == VTDPassThroughPresent);
    assert(unit->PassThrough.States[1] == VTDPassThroughEnded);

    __StartProbe(__USB);
    VTDModelDisconnect(space, connection);
    __ExpectAnswers("tr");
    assert(__IsEntryEmpty(unit, __USB) && unit->PassThrough.States[1] == VTDPassThroughEnded);

    position = unit->QueueSubmitted;
    __StartProbe(__USB);
    connection = VTDModelConnect(space, &requester, 1);
    __ExpectAnswers("rt");
    assert(unit->QueueSubmitted == position + 3U && g_debugLines == lines + 1U);
    VTDModelDisconnect(space, connection);
    assert(__Read(__USB) == 'r');
    g_vtdModel.Watch = false;

    // The other functions of the list were never touched.
    assert(__Read(__GRAPHICS) == 'u' && __Read(__BEHIND) == 'u');
    VTDModelUnmap(space, mapping);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// One connection with a function that is not passed through between two that are,
// as a function group can have it. All of them are translated afterwards.
static void
__MixedConnection(void)
{
    const uint32_t   requesters[] = { __GRAPHICS, VTD_MODEL_REQUESTER(0, 2, 1), __BEHIND };
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    uint32_t         devices;

    unit = VTDModelStartPassThrough(VTD_MODEL_CACHING_MODE, g_functions, 3);
    __Lock(unit);
    space = VTDModelSpace(unit);
    mapping = VTDModelMap(space, 0x3000, 0x12345000, 4096, DMABidirectional);
    assert(__Read(__GRAPHICS) == 'u' && __Read((uint16_t)requesters[1]) == 'r' && __Read(__BEHIND) == 'u');

    devices = g_vtdModel.Caches.ContextDevice;
    connection = VTDModelConnect(space, requesters, 3);
    assert(g_vtdModel.Caches.ContextDevice == devices + 5U);
    for (size_t i = 0; i < 3; i++) {
        assert(__Read((uint16_t)requesters[i]) == 't');
    }
    assert(__Read(__USB) == 'u');

    VTDModelDisconnect(space, connection);
    for (size_t i = 0; i < 3; i++) {
        assert(__Read((uint16_t)requesters[i]) == 'r' && __IsEntryEmpty(unit, (uint16_t)requesters[i]));
    }
    VTDModelUnmap(space, mapping);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A connect that runs out of time while it removes the old entries, with two
// functions that are passed through and one between them that is not:
// 1. The first wait is held. Connect stops at the first function. Both present
//    bits are clear, and the rest of the entries is still there. A second connect
//    is refused.
// 2. Disconnect while the wait is held only waits, without a new queue entry.
// 3. Disconnect with the second wait held finishes the first function and stops
//    at the third.
// 4. The last disconnect finishes. The space's domain was never used, so nothing
//    was invalidated for it. Every function is refused, and a new connection
//    works.
static void
__RemoveTimeouts(void)
{
    const uint32_t   requesters[] = { __GRAPHICS, VTD_MODEL_REQUESTER(0, 2, 1), __USB };
    VTDConnection_t* connection = NULL;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    uint32_t         domains;
    uint32_t         tailWrites;

    unit = VTDModelStartPassThrough(0, g_functions, 3);
    __Lock(unit);
    space = VTDModelSpace(unit);
    mapping = VTDModelMap(space, 0x3000, 0x12345000, 4096, DMABidirectional);
    assert(VTDHardwareIDsPrepare(space, requesters, 3, (void**)&connection) == OS_EOK);
    assert(__Read(__GRAPHICS) == 'u' && __Read(__USB) == 'u');

    domains = g_vtdModel.Caches.IOTLBDomain;
    g_vtdModel.Queue.HoldWaits = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    __StartProbe(__GRAPHICS);
    assert(VTDHardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(connection->Phase == VTDConnectionInvalidatePassThrough && connection->Index == 0);
    assert(connection->Batch.State == VTDBatchSubmitted);
    assert(unit->PassThrough.States[0] == VTDPassThroughClearing);
    assert(unit->PassThrough.States[1] == VTDPassThroughClearing);
    assert(__ContextEntry(unit, __GRAPHICS)[0] == 0x8U && __ContextEntry(unit, __GRAPHICS)[1] == 0x102U);
    assert(__ContextEntry(unit, __USB)[0] == 0x8U && __ContextEntry(unit, __USB)[1] == 0x102U);
    assert(__IsEntryEmpty(unit, (uint16_t)requesters[1]));
    assert(VTDHardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EBUSY);

    tailWrites = g_vtdModel.TailWrites;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(connection->Phase == VTDConnectionInvalidatePassThrough && connection->Index == 0);
    assert(g_vtdModel.TailWrites == tailWrites);

    g_vtdModel.Queue.HoldWaits = false;
    g_vtdModel.Queue.HoldWaitFrom = g_vtdModel.Queue.Waits + 2U;
    g_vtdModel.TimeStep = 1000;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(connection->Phase == VTDConnectionInvalidatePassThrough && connection->Index == 2);
    assert(unit->PassThrough.States[0] == VTDPassThroughEnded && __IsEntryEmpty(unit, __GRAPHICS));
    assert(unit->PassThrough.States[1] == VTDPassThroughClearing && !__IsEntryEmpty(unit, __USB));

    g_vtdModel.Queue.HoldWaitFrom = 0;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    __ExpectAnswers("ur");
    assert(connection->Phase == VTDConnectionDisconnected);
    assert(g_vtdModel.TailWrites == tailWrites + 1U && g_vtdModel.Caches.IOTLBDomain == domains + 2U);
    assert(unit->PassThrough.States[1] == VTDPassThroughEnded);
    for (size_t i = 0; i < 3; i++) {
        assert(__Read((uint16_t)requesters[i]) == 'r' && __IsEntryEmpty(unit, (uint16_t)requesters[i]));
    }
    VTDHardwareIDsDestroy(space, connection);

    connection = VTDModelConnect(space, requesters, 3);
    for (size_t i = 0; i < 3; i++) {
        assert(__Read((uint16_t)requesters[i]) == 't');
    }
    VTDModelDisconnect(space, connection);
    VTDModelUnmap(space, mapping);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The unit reads no queue entry. The function still reaches memory through the
// entry that the unit has cached, so connect must not go on. With a unit that
// answers again, disconnect ends that.
static void
__RemoveWithoutAnswer(void)
{
    const uint32_t   requester = __USB;
    VTDConnection_t* connection = NULL;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartPassThrough(0, g_functions, 3);
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(VTDHardwareIDsPrepare(space, &requester, 1, (void**)&connection) == OS_EOK);
    assert(__Read(__USB) == 'u');

    g_vtdModel.Queue.HoldEntries = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    assert(VTDHardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(__Read(__USB) == 'u' && __ContextEntry(unit, __USB)[0] == 0x8U);

    g_vtdModel.Queue.HoldEntries = false;
    g_vtdModel.TimeStep = 1000;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(__Read(__USB) == 'r' && __IsEntryEmpty(unit, __USB));
    VTDHardwareIDsDestroy(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The old entries are gone, and the wait after the new ones runs out of time. The
// disconnect is the one of every connection.
static void
__ConnectTimeoutAfterRemove(void)
{
    const uint32_t   requesters[] = { __GRAPHICS, __USB };
    VTDConnection_t* connection = NULL;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartPassThrough(0, g_functions, 3);
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(VTDHardwareIDsPrepare(space, requesters, 2, (void**)&connection) == OS_EOK);
    g_vtdModel.Queue.HoldWaitFrom = g_vtdModel.Queue.Waits + 3U;
    assert(VTDHardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(connection->Phase == VTDConnectionInvalidateNew && connection->Index == 0);
    for (size_t i = 0; i < 2; i++) {
        assert(unit->PassThrough.States[i] == VTDPassThroughEnded);
        assert(__ContextEntry(unit, (uint16_t)requesters[i])[0] == (space->Table.Root.PhysicalAddress | 1U));
    }

    g_vtdModel.Queue.HoldWaitFrom = 0;
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    for (size_t i = 0; i < 2; i++) {
        assert(__Read((uint16_t)requesters[i]) == 'r' && __IsEntryEmpty(unit, (uint16_t)requesters[i]));
    }
    VTDHardwareIDsDestroy(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A function whose connection is prepared and given up again stays passed
// through. So does one that nobody connects, also after the unit was stopped for
// a reset.
static void
__NeverConnected(void)
{
    const uint32_t   requester = __GRAPHICS;
    VTDConnection_t* connection = NULL;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartPassThrough(0, g_functions, 3);
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(VTDHardwareIDsPrepare(space, &requester, 1, (void**)&connection) == OS_EOK);
    assert(VTDModelPoolPagesInUse(unit) == 6U);
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    VTDHardwareIDsDestroy(space, connection);
    assert(__Read(__GRAPHICS) == 'u' && unit->PassThrough.States[0] == VTDPassThroughPresent);
    VTDSpaceDestroy(unit, space);

    // Stop takes no lock. The model wants it held for a register write.
    assert(VTDUnitStop(unit) == OS_EOK);
    __Unlock(unit);
    assert((g_vtdModel.Registers[0x1C / 4U] & 0x80000000U) == 0 && __Read(__GRAPHICS) == 'u');
    // A unit is never destroyed after its stop. Set the status bit back, so the
    // teardown finds the state it expects.
    g_vtdModel.Registers[0x1C / 4U] |= 0x80000000U;
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Starts that fail after the entries were written. Destroy frees the tables, and
// no line says that the functions are passed through.
static void
__FailedStarts(void)
{
    VTDUnit_t* unit;

    // Without a clock the time budget can't begin. The tables are complete by
    // then, as their memory does not count for the budget. No register is written.
    VTDModelBegin(false);
    unit = __Create();
    assert(VTDUnitSetPassThrough(unit, g_functions, 3) == OS_EOK);
    g_vtdModel.Clock = false;
    assert(VTDUnitStart(unit) != OS_EOK && g_vtdModel.Writes == 0);
    assert(unit->ContextTables[0].State == VTDContextTableLinked);
    assert(unit->PassThrough.States[2] == VTDPassThroughPresent && g_warnings == 0);
    assert(VTDUnitSetPassThrough(unit, g_functions, 3) == OS_EBUSY);
    assert(VTDUnitDestroy(&unit) == OS_EOK && g_vtdModel.Writes == 0);
    VTDModelEnd();

    // The unit does not turn translation on in time.
    VTDModelBegin(false);
    unit = __Create();
    VTDModelExpectPassThrough(g_functions, 3);
    assert(VTDUnitSetPassThrough(unit, g_functions, 3) == OS_EOK);
    g_vtdModel.HeldStatus = 0x80000000U;
    assert(VTDUnitStart(unit) == OS_ETIMEOUT);
    assert(strstr(g_lastWarning, "through") == NULL);
    g_vtdModel.HeldStatus = 0;
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The record of a bus is damaged, so connect fails the unit after it removed the
// old entry. The connection says that no entry of the space was written.
static void
__PinnedLinkFailure(void)
{
    const uint32_t   requesters[] = { __USB, VTD_MODEL_REQUESTER(1, 0, 0) };
    VTDConnection_t* connection = NULL;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;

    unit = VTDModelStartPassThrough(0, g_functions, 3);
    __Lock(unit);
    space = VTDModelSpace(unit);
    assert(VTDHardwareIDsPrepare(space, requesters, 2, (void**)&connection) == OS_EOK);
    unit->ContextTables[1].State = VTDContextTableMissing;
    assert(VTDHardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EUNKNOWN);
    assert(connection->Phase == VTDConnectionPrepared && __IsEntryEmpty(unit, __USB));
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    __Unlock(unit);
}

void
VTDPassThroughTests(void)
{
    const unsigned int options[] = {
        0, VTD_MODEL_COHERENT, VTD_MODEL_CACHING_MODE, VTD_MODEL_39BIT,
        VTD_MODEL_COHERENT | VTD_MODEL_CACHING_MODE | VTD_MODEL_39BIT
    };

    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        __StartWithList(options[i]);
        __Replace(options[i]);
    }
    __StartWithList(VTD_MODEL_57BIT);
    __Replace(VTD_MODEL_57BIT);
    __ListChecks();
    __StartWithMostFunctions();
    __StartSequence();
    __UnitWithoutAbility();
    __DomainIDs();
    __MixedConnection();
    __RemoveTimeouts();
    __RemoveWithoutAnswer();
    __ConnectTimeoutAfterRemove();
    __NeverConnected();
    __FailedStarts();
    VTDModelPinned(__PinnedLinkFailure);
}
