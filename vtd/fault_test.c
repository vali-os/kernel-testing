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
 * VT-d backend tests: the fault records and VTDUnitPoll
 * (docs/iommu-patch-5b.md, D9). Each fault is a real access that the model's
 * translate call refused and recorded, the way QEMU 11.1.4 records it.
 * Register offsets and bits are written out as numbers, not taken from the
 * backend's registers.h.
 */

#include "model.h"
#include <string.h>

// Register offsets and bits.
#define __FSTS   0x34U
#define __FRCD   0x220U
#define __PFO    0x1U
#define __PPF    0x2U
#define __IQE    0x10U
#define __FRCD_F 0x80000000U
#define __TES    0x80000000U
#define __QIES   0x04000000U

// A time step that uses up the 100 ms budget in ten timer reads.
#define __SLOW_STEP 10000000ULL

// The requester the tests connect, one on the same bus that no space holds,
// and one on a bus without a context table.
#define __REQUESTER VTD_MODEL_REQUESTER(0, 3, 0)
#define __OTHER     VTD_MODEL_REQUESTER(0, 4, 0)
#define __FAR       VTD_MODEL_REQUESTER(5, 1, 0)

// Physical pages the mappings point to. The model never touches them.
#define __PHYSICAL 0x12340000ULL

// The fault records a test reads at most in one call.
#define __FAULTS 8U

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

static uint32_t
__Access(uint16_t requesterID, uint64_t address, enum VTDModelAccess access)
{
    uint64_t physical;

    return VTDModelTranslate(requesterID, address, access, &physical);
}

// Word 3 of fault record index: reason, T and F.
static uint32_t
__RecordFlags(uint32_t index)
{
    return g_vtdModel.Registers[(__FRCD + index * 16U + 12U) / 4U];
}

static uint32_t __FaultStatus(void) { return g_vtdModel.Registers[__FSTS / 4U]; }

// Polls once and expects count records.
static void
__Poll(VTDUnit_t* unit, uint32_t capacity, uint32_t count, DMAIOMMUFault_t* faults)
{
    uint32_t written = 77;

    assert(capacity <= __FAULTS);
    assert(VTDUnitPoll(unit, faults, capacity, &written) == OS_EOK && written == count);
}

// Checks one device fault record: its kind, requester, the page of the
// address, the direction and the reason as Code.
static void
__CheckFault(const DMAIOMMUFault_t* fault, enum DMAIOMMUFaultKind kind, uint16_t requesterID,
             uint64_t address, enum VTDModelAccess access, uint32_t reason)
{
    uint32_t direction = access == VTDModelRead ? DMA_IOMMU_FAULT_READ : DMA_IOMMU_FAULT_WRITE;

    assert(fault->Kind == kind && fault->HardwareID == requesterID && fault->Code == reason);
    assert(fault->DeviceAddress == (address & ~0xFFFULL));
    assert(fault->Flags == (DMA_IOMMU_FAULT_ADDRESS | direction));
}

// Records one fault through a refused access, polls it and checks it. The
// record is freed afterwards and nothing is pending.
static void
__ExpectFault(VTDUnit_t* unit, uint16_t requesterID, uint64_t address, enum VTDModelAccess access,
              uint32_t reason, enum DMAIOMMUFaultKind kind)
{
    DMAIOMMUFault_t faults[__FAULTS];
    uint32_t        freed = g_vtdModel.Faults.Freed;

    assert(__Access(requesterID, address, access) == reason);
    assert((__FaultStatus() & __PPF) != 0);
    __Poll(unit, __FAULTS, 1, faults);
    __CheckFault(&faults[0], kind, requesterID, address, access, reason);
    assert(g_vtdModel.Faults.Freed == freed + 1U && (__FaultStatus() & __PPF) == 0);
    assert(DMAIOMMUUnitCheck(VTDUnitGetBackend(unit)) == OS_EOK);
}

// Every row of the table of D9, each from a real refused access with the
// default single record: an unconnected requester on a bus without and with a
// context table, a read of a write-only page, a write of a read-only page, a
// read and a write of a page without mapping, and an address above the
// width. The addresses are not page aligned, and each record carries the
// page.
static void
__EveryReason(unsigned int options)
{
    const uint32_t   requester = __REQUESTER;
    VTDConnection_t* connection;
    VTDMapping_t*    readOnly;
    VTDMapping_t*    writeOnly;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    uint64_t         tooHigh;

    unit = VTDModelStartWith(options);
    tooHigh = unit->AddressLimit + 1U + 0x10U;
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);
    readOnly = VTDModelMap(space, 0x3000, __PHYSICAL, 4096, DMAToDevice);
    writeOnly = VTDModelMap(space, 0x5000, __PHYSICAL + 0x2000U, 4096, DMAFromDevice);
    __Unlock(unit);

    __ExpectFault(unit, __FAR, 0x3123, VTDModelRead, VTD_MODEL_ROOT_NOT_PRESENT, DMAIOMMUFaultNoRoute);
    __ExpectFault(unit, __OTHER, 0x3123, VTDModelWrite, VTD_MODEL_CONTEXT_NOT_PRESENT, DMAIOMMUFaultNoRoute);
    __ExpectFault(unit, __REQUESTER, 0x5123, VTDModelRead, VTD_MODEL_READ_REFUSED, DMAIOMMUFaultPermission);
    __ExpectFault(unit, __REQUESTER, 0x3456, VTDModelWrite, VTD_MODEL_WRITE_REFUSED, DMAIOMMUFaultPermission);
    __ExpectFault(unit, __REQUESTER, 0x7ABC, VTDModelRead, VTD_MODEL_READ_REFUSED, DMAIOMMUFaultNoMapping);
    __ExpectFault(unit, __REQUESTER, 0x7ABC, VTDModelWrite, VTD_MODEL_WRITE_REFUSED, DMAIOMMUFaultNoMapping);
    __ExpectFault(unit, __REQUESTER, tooHigh, VTDModelRead, VTD_MODEL_ADDRESS_TOO_HIGH, DMAIOMMUFaultAddressRange);
    assert(g_vtdModel.Faults.Recorded == 7U && g_vtdModel.Faults.Lost == 0);

    // The allowed directions still translate, so the records changed nothing.
    assert(__Access(__REQUESTER, 0x3123, VTDModelRead) == VTD_MODEL_TRANSLATED);
    assert(__Access(__REQUESTER, 0x5123, VTDModelWrite) == VTD_MODEL_TRANSLATED);

    __Lock(unit);
    VTDModelUnmap(space, writeOnly);
    VTDModelUnmap(space, readOnly);
    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A reason the backend does not expect is Other, with the reason as Code and
// an error line. A reserved bit in a leaf the kernel wrote gives reason 0xC.
static void
__UnexpectedReason(void)
{
    const uint32_t   requester = __REQUESTER;
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    uint64_t*        leaf;
    uint64_t         entry;

    unit = VTDModelStartWith(VTD_MODEL_COHERENT);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);
    mapping = VTDModelMap(space, 0x3000, __PHYSICAL, 4096, DMAToDevice);
    __Unlock(unit);

    // The four levels to the leaf of 0x3000 all use index 0, apart from the
    // leaf table, where it is index 3.
    entry = ((uint64_t*)space->Table.Root.VirtualAddress)[0];
    for (uint32_t level = 1; level + 1U < unit->TableLevels; level++) {
        entry = ((uint64_t*)VTDTestPhysical(entry & 0x000FFFFFFFFFF000ULL, 4096))[0];
    }
    leaf = (uint64_t*)VTDTestPhysical(entry & 0x000FFFFFFFFFF000ULL, 4096) + 3;
    *leaf |= 0x800U;

    g_firstError[0] = '\0';
    __ExpectFault(unit, __REQUESTER, 0x3010, VTDModelRead, VTD_MODEL_ENTRY_RESERVED, DMAIOMMUFaultOther);
    assert(strstr(g_firstError, "fault reason c for requester 18") != NULL);
    *leaf &= ~0x800ULL;

    __Lock(unit);
    VTDModelUnmap(space, mapping);
    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The kind of a refused read or write follows the table at the time of the
// poll, not at the time of the fault. Each of two spaces is looked up for its
// own requester.
static void
__MappingChangedBeforePoll(void)
{
    const uint32_t   requester = __REQUESTER;
    const uint32_t   other = __OTHER;
    VTDConnection_t* connection;
    VTDConnection_t* otherConnection;
    VTDMapping_t*    mapping;
    VTDMapping_t*    late;
    VTDSpace_t*      space;
    VTDSpace_t*      otherSpace;
    VTDUnit_t*       unit;
    DMAIOMMUFault_t  faults[__FAULTS];

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    otherSpace = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);
    otherConnection = VTDModelConnect(otherSpace, &other, 1);
    mapping = VTDModelMap(space, 0x3000, __PHYSICAL, 4096, DMAToDevice);
    __Unlock(unit);

    // The other space has no mapping at 0x3000, the first space has one.
    __ExpectFault(unit, __OTHER, 0x3000, VTDModelWrite, VTD_MODEL_WRITE_REFUSED, DMAIOMMUFaultNoMapping);

    // A write refused while the page was mapped read-only, polled after the
    // mapping was removed.
    assert(__Access(__REQUESTER, 0x3010, VTDModelWrite) == VTD_MODEL_WRITE_REFUSED);
    __Lock(unit);
    VTDModelUnmap(space, mapping);
    __Unlock(unit);
    __Poll(unit, __FAULTS, 1, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultNoMapping, __REQUESTER, 0x3010, VTDModelWrite, VTD_MODEL_WRITE_REFUSED);

    // A read refused while the page had no mapping, polled after a mapping
    // was installed.
    assert(__Access(__REQUESTER, 0x8010, VTDModelRead) == VTD_MODEL_READ_REFUSED);
    __Lock(unit);
    late = VTDModelMap(space, 0x8000, __PHYSICAL, 4096, DMAFromDevice);
    __Unlock(unit);
    __Poll(unit, __FAULTS, 1, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultPermission, __REQUESTER, 0x8010, VTDModelRead, VTD_MODEL_READ_REFUSED);

    __Lock(unit);
    VTDModelUnmap(space, late);
    VTDModelDisconnect(otherSpace, otherConnection);
    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, otherSpace);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A requester that was disconnected between the fault and the poll. While its
// connection still exists, the space is found and the leaf decides. Once the
// connection is destroyed, no space holds the requester and the record says
// NoMapping.
static void
__DisconnectedBeforePoll(void)
{
    const uint32_t   requester = __REQUESTER;
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    DMAIOMMUFault_t  faults[__FAULTS];

    unit = VTDModelStartWith(0);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);
    mapping = VTDModelMap(space, 0x3000, __PHYSICAL, 4096, DMAToDevice);
    __Unlock(unit);

    assert(__Access(__REQUESTER, 0x3010, VTDModelWrite) == VTD_MODEL_WRITE_REFUSED);
    __Lock(unit);
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    __Unlock(unit);
    __Poll(unit, __FAULTS, 1, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultPermission, __REQUESTER, 0x3010, VTDModelWrite, VTD_MODEL_WRITE_REFUSED);

    // Disconnected: the access is refused before the page table is walked.
    __ExpectFault(unit, __REQUESTER, 0x3010, VTDModelWrite, VTD_MODEL_CONTEXT_NOT_PRESENT, DMAIOMMUFaultNoRoute);

    // A refused write recorded while connected, polled after the connection
    // and the space are gone.
    __Lock(unit);
    VTDHardwareIDsDestroy(space, connection);
    connection = VTDModelConnect(space, &requester, 1);
    __Unlock(unit);
    assert(__Access(__REQUESTER, 0x3010, VTDModelWrite) == VTD_MODEL_WRITE_REFUSED);
    __Lock(unit);
    VTDModelUnmap(space, mapping);
    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    __Poll(unit, __FAULTS, 1, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultNoMapping, __REQUESTER, 0x3010, VTDModelWrite, VTD_MODEL_WRITE_REFUSED);

    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A leaf lookup that finds a damaged table gives Other with an error line,
// and leaves the unit healthy: the lookup only reads.
static void
__DamagedTableAtPoll(void)
{
    const uint32_t   requester = __REQUESTER;
    VTDConnection_t* connection;
    VTDMapping_t*    mapping;
    VTDSpace_t*      space;
    VTDUnit_t*       unit;
    uint64_t*        root;
    uint64_t         saved;

    unit = VTDModelStartWith(VTD_MODEL_COHERENT);
    __Lock(unit);
    space = VTDModelSpace(unit);
    connection = VTDModelConnect(space, &requester, 1);
    mapping = VTDModelMap(space, 0x3000, __PHYSICAL, 4096, DMAToDevice);
    __Unlock(unit);

    // The root entry of the walk loses its write bit after the fault, so it
    // no longer links a table in the backend's format.
    assert(__Access(__REQUESTER, 0x7010, VTDModelRead) == VTD_MODEL_READ_REFUSED);
    root = space->Table.Root.VirtualAddress;
    saved = root[0];
    root[0] = saved & ~0x2ULL;
    g_firstError[0] = '\0';
    {
        DMAIOMMUFault_t faults[__FAULTS];

        __Poll(unit, __FAULTS, 1, faults);
        __CheckFault(&faults[0], DMAIOMMUFaultOther, __REQUESTER, 0x7010, VTDModelRead, VTD_MODEL_READ_REFUSED);
    }
    assert(strstr(g_lastError, "looking up page 7000") != NULL);
    assert(DMAIOMMUUnitCheck(VTDUnitGetBackend(unit)) == OS_EOK && !DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    root[0] = saved;

    __Lock(unit);
    VTDModelUnmap(space, mapping);
    VTDModelDisconnect(space, connection);
    VTDSpaceDestroy(unit, space);
    __Unlock(unit);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Starts a unit with count fault records.
static VTDUnit_t*
__StartWithRecords(uint32_t count)
{
    VTDModelBegin(false);
    VTDModelSetFaultRecords(count);
    return VTDModelStart();
}

// Four records and three faults. A poll with room for two copies and frees
// the first two and leaves the third with its fault. The next poll gets it.
// Every record is freed only after it was copied: the model fills a freed
// record with other bytes.
static void
__CapacityBelowRecords(void)
{
    DMAIOMMUFault_t faults[__FAULTS];
    VTDUnit_t*      unit;

    unit = __StartWithRecords(4);
    assert(unit->FaultRecordCount == 4);
    assert(__Access(VTD_MODEL_REQUESTER(5, 1, 0), 0x1000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 2, 0), 0x2000, VTDModelWrite) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 3, 0), 0x3000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(g_vtdModel.Faults.Recorded == 3);

    __Poll(unit, 2, 2, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 1, 0), 0x1000, VTDModelRead, 1);
    __CheckFault(&faults[1], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 2, 0), 0x2000, VTDModelWrite, 1);
    assert(g_vtdModel.Faults.Freed == 2);
    assert((__RecordFlags(0) & __FRCD_F) == 0 && (__RecordFlags(1) & __FRCD_F) == 0);
    assert((__RecordFlags(2) & __FRCD_F) != 0 && (__FaultStatus() & __PPF) != 0);

    __Poll(unit, __FAULTS, 1, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 3, 0), 0x3000, VTDModelRead, 1);
    __Poll(unit, __FAULTS, 0, faults);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The walk starts at the record that FRI names and wraps. Two faults fill
// records 0 and 1 and are polled. The next three go to records 2, 3 and 0,
// and FRI names record 2, so the poll reads them in that order.
static void
__WalkFromIndexWithWrap(void)
{
    DMAIOMMUFault_t faults[__FAULTS];
    VTDUnit_t*      unit;

    unit = __StartWithRecords(4);
    assert(__Access(VTD_MODEL_REQUESTER(5, 1, 0), 0x1000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 2, 0), 0x2000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    __Poll(unit, __FAULTS, 2, faults);
    assert((__FaultStatus() & __PPF) == 0);

    assert(__Access(VTD_MODEL_REQUESTER(5, 3, 0), 0x3000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 4, 0), 0x4000, VTDModelWrite) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 5, 0), 0x5000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(((__FaultStatus() >> 8) & 0xFFU) == 2 && (__RecordFlags(0) & __FRCD_F) != 0);

    __Poll(unit, __FAULTS, 3, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 3, 0), 0x3000, VTDModelRead, 1);
    __CheckFault(&faults[1], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 4, 0), 0x4000, VTDModelWrite, 1);
    __CheckFault(&faults[2], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 5, 0), 0x5000, VTDModelRead, 1);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// FRI does not move when records are freed. After a poll with room for one
// record, FRI names a free record and two records behind it still hold
// faults. The walk goes past the free record and finds both. A new fault then
// goes into record 3 and the next into record 0, which FRI still names.
static void
__StaleIndex(void)
{
    DMAIOMMUFault_t faults[__FAULTS];
    VTDUnit_t*      unit;

    unit = __StartWithRecords(4);
    assert(__Access(VTD_MODEL_REQUESTER(5, 1, 0), 0x1000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 2, 0), 0x2000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 3, 0), 0x3000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    __Poll(unit, 1, 1, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 1, 0), 0x1000, VTDModelRead, 1);
    assert(((__FaultStatus() >> 8) & 0xFFU) == 0 && (__RecordFlags(0) & __FRCD_F) == 0);

    assert(__Access(VTD_MODEL_REQUESTER(5, 4, 0), 0x4000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 5, 0), 0x5000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    __Poll(unit, __FAULTS, 4, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 5, 0), 0x5000, VTDModelRead, 1);
    __CheckFault(&faults[1], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 2, 0), 0x2000, VTDModelRead, 1);
    __CheckFault(&faults[2], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 3, 0), 0x3000, VTDModelRead, 1);
    __CheckFault(&faults[3], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 4, 0), 0x4000, VTDModelRead, 1);
    __Poll(unit, __FAULTS, 0, faults);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// With the default single record, as QEMU has it: a second fault of the same
// requester is dropped, and a fault of another requester while the record is
// in use sets PFO. The overflow is reported once, as the first record of a
// poll, and PFO is cleared. With a capacity of 1 the waiting record stays for
// the next poll.
static void
__Overflow(void)
{
    DMAIOMMUFault_t faults[__FAULTS];
    VTDUnit_t*      unit;

    VTDModelBegin(false);
    unit = VTDModelStart();
    assert(__Access(VTD_MODEL_REQUESTER(5, 1, 0), 0x1000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 1, 0), 0x9000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 2, 0), 0x2000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 3, 0), 0x3000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(g_vtdModel.Faults.Collapsed == 1 && g_vtdModel.Faults.Lost == 2);
    assert((__FaultStatus() & (__PFO | __PPF)) == (__PFO | __PPF));

    __Poll(unit, 1, 1, faults);
    assert(faults[0].Kind == DMAIOMMUFaultReportsLost && faults[0].HardwareID == 0);
    assert(faults[0].Flags == 0 && faults[0].DeviceAddress == 0 && faults[0].Code == (__PFO | __PPF));
    assert((__FaultStatus() & __PFO) == 0 && (__RecordFlags(0) & __FRCD_F) != 0);

    __Poll(unit, __FAULTS, 1, faults);
    __CheckFault(&faults[0], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 1, 0), 0x1000, VTDModelRead, 1);
    __Poll(unit, __FAULTS, 0, faults);

    // An overflow and a record in one call: the overflow comes first.
    assert(__Access(VTD_MODEL_REQUESTER(5, 2, 0), 0x2000, VTDModelWrite) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(VTD_MODEL_REQUESTER(5, 3, 0), 0x3000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    __Poll(unit, __FAULTS, 2, faults);
    assert(faults[0].Kind == DMAIOMMUFaultReportsLost);
    __CheckFault(&faults[1], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(5, 2, 0), 0x2000, VTDModelWrite, 1);
    __Poll(unit, __FAULTS, 0, faults);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A poll with nothing pending reads no fault record and writes no register.
static void
__NothingPending(void)
{
    DMAIOMMUFault_t faults[__FAULTS];
    VTDUnit_t*      unit;
    uint32_t        writes;

    unit = __StartWithRecords(4);
    writes = g_vtdModel.Writes;
    __Poll(unit, __FAULTS, 0, faults);
    assert(g_vtdModel.Writes == writes && g_vtdModel.Faults.Reads == 0);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Puts a fault in record index by hand, for units that do not translate.
static void
__SetRecord(uint32_t index, uint16_t requesterID, uint64_t page, uint32_t reason)
{
    uint32_t offset = (__FRCD + index * 16U) / 4U;

    g_vtdModel.Registers[offset] = (uint32_t)page;
    g_vtdModel.Registers[offset + 1U] = (uint32_t)(page >> 32);
    g_vtdModel.Registers[offset + 2U] = requesterID;
    g_vtdModel.Registers[offset + 3U] = reason | __FRCD_F;
    g_vtdModel.Registers[__FSTS / 4U] |= __PPF | (index << 8);
}

// Arguments and unit states. A NULL argument or capacity 0 is refused. A unit
// that was only created, and one whose start wrote nothing, reads no register:
// the records are firmware's. A start that failed after it cleared the records
// still reads new ones and answers OS_EBUSY. A unit that is being destroyed is
// not polled.
static void
__PollStates(void)
{
    DMAIOMMUFault_t faults[__FAULTS];
    VTDDescription_t description;
    VTDUnit_t*      unit = NULL;
    uint32_t        count = 77;

    VTDModelBegin(false);
    description = VTDModelDescription();
    assert(VTDUnitCreate(&description, &unit) == OS_EOK);
    assert(VTDUnitPoll(NULL, faults, 1, &count) == OS_EINVALPARAMS && count == 0);
    assert(VTDUnitPoll(unit, NULL, 1, &count) == OS_EINVALPARAMS);
    assert(VTDUnitPoll(unit, faults, 0, &count) == OS_EINVALPARAMS);
    assert(VTDUnitPoll(unit, faults, 1, NULL) == OS_EINVALPARAMS);
    assert(VTDUnitPoll(unit, faults, 1, &count) == OS_EBUSY && count == 0);
    assert(g_vtdModel.Faults.Reads == 0);
    g_vtdModel.Clock = false;
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();

    // Firmware left translation on and a record. The start writes nothing.
    VTDModelBegin(false);
    g_vtdModel.Registers[0x1CU / 4U] = __TES;
    __SetRecord(0, VTD_MODEL_REQUESTER(0, 2, 0), 0x5000, 1);
    description = VTDModelDescription();
    assert(VTDUnitCreate(&description, &unit) == OS_EOK);
    assert(VTDUnitStart(unit) == OS_ENOTSUPPORTED);
    assert(VTDUnitPoll(unit, faults, __FAULTS, &count) == OS_EBUSY && count == 0);
    assert(g_vtdModel.Writes == 0 && g_vtdModel.Faults.Reads == 0 && (__RecordFlags(0) & __FRCD_F) != 0);
    g_vtdModel.Clock = false;
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();

    // The queue never turns on. The start cleared the records first.
    VTDModelBegin(false);
    g_vtdModel.TimeStep = __SLOW_STEP;
    g_vtdModel.HeldStatus = __QIES;
    description = VTDModelDescription();
    assert(VTDUnitCreate(&description, &unit) == OS_EOK);
    assert(VTDUnitStart(unit) == OS_ETIMEOUT && unit->StartProgress == VTDQueueEnableIssued);
    __SetRecord(0, VTD_MODEL_REQUESTER(0, 2, 0), 0x5000, 2);
    assert(VTDUnitPoll(unit, faults, __FAULTS, &count) == OS_EBUSY && count == 1);
    __CheckFault(&faults[0], DMAIOMMUFaultNoRoute, VTD_MODEL_REQUESTER(0, 2, 0), 0x5000, VTDModelWrite, 2);
    g_vtdModel.HeldStatus = 0;
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();

    // A teardown that timed out leaves the unit closing.
    VTDModelBegin(false);
    unit = VTDModelStart();
    g_vtdModel.TimeStep = __SLOW_STEP;
    g_vtdModel.HeldStatus = __TES;
    assert(VTDUnitDestroy(&unit) == OS_ETIMEOUT && unit != NULL);
    __SetRecord(0, VTD_MODEL_REQUESTER(0, 2, 0), 0x5000, 2);
    assert(VTDUnitPoll(unit, faults, __FAULTS, &count) == OS_EBUSY && count == 0);
    assert((__RecordFlags(0) & __FRCD_F) != 0);
    g_vtdModel.HeldStatus = 0;
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A queue error found by a poll fails the unit. The records and the overflow
// are still read and returned with OS_ECANCELLED, and clearing the overflow
// leaves the queue error bit set. The unit's memory stays pinned, so this
// runs in a child.
static void
__PinnedQueueErrorAtPoll(void)
{
    DMAIOMMUFault_t faults[__FAULTS];
    VTDUnit_t*      unit;
    uint32_t        count = 77;

    VTDModelBegin(false);
    unit = VTDModelStart();
    assert(__Access(__FAR, 0x1000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    assert(__Access(__OTHER, 0x2000, VTDModelRead) == VTD_MODEL_ROOT_NOT_PRESENT);
    g_vtdModel.Registers[__FSTS / 4U] |= __IQE;
    assert(VTDUnitPoll(unit, faults, __FAULTS, &count) == OS_ECANCELLED && count == 2);
    assert(faults[0].Kind == DMAIOMMUFaultReportsLost);
    __CheckFault(&faults[1], DMAIOMMUFaultNoRoute, __FAR, 0x1000, VTDModelRead, 1);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && strstr(g_firstError, "queue error") != NULL);
    assert((__FaultStatus() & (__IQE | __PFO)) == __IQE);
    assert(VTDUnitDestroy(&unit) == OS_ECANCELLED);
}

void
VTDFaultTests(void)
{
    const unsigned int options[] = { 0, VTD_MODEL_COHERENT, VTD_MODEL_CACHING_MODE, VTD_MODEL_39BIT };

    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        __EveryReason(options[i]);
    }
    __UnexpectedReason();
    __MappingChangedBeforePoll();
    __DisconnectedBeforePoll();
    __DamagedTableAtPoll();
    __CapacityBelowRecords();
    __WalkFromIndexWithWrap();
    __StaleIndex();
    __Overflow();
    __NothingPending();
    __PollStates();
    VTDModelPinned(__PinnedQueueErrorAtPoll);
}
