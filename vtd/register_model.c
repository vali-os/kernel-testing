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
 * Register model of an Intel VT-d unit.
 *
 * The model checks what the backend does in the order it does it. Register
 * offsets and bits are written out as numbers here, not taken from the
 * backend's registers.h, so a wrong constant there is caught. The rules it
 * checks:
 * - A global command write changes one thing. A one-shot bit is never set
 *   together with a change of another bit, so a one-shot bit read from the
 *   status register is never written back.
 * - A new global command is only written after the last one took effect.
 * - The queue address is only written while the queue is off, and the queue
 *   is turned on with tail 0.
 * - The root table address is only written while translation is off, and the
 *   root pointer command needs the queue on and a root table as the unit sees it
 *   that is empty, apart from the entries of the functions that the test expects
 *   to be passed through (VTDModelPassThrough_t).
 * - Translation goes on only with the fault interrupt masked, interrupt
 *   remapping off, the root pointer set, and global context cache and IOTLB
 *   invalidations done since then.
 * - The queue goes off only with translation off and every entry read.
 * - The tail moves only forward and never passes the head, and a barrier
 *   comes between the last register access and the tail write.
 * - Every queue entry has a known type and no reserved bit set. An IOTLB
 *   invalidation of one domain never names domain ID 0.
 *
 * Translation (VTDModelTranslate) walks the tables as QEMU 11.1.4 does in
 * legacy mode (vtd_do_iommu_translate, vtd_dev_to_context_entry,
 * vtd_iova_to_sspte), through the unit's view of table memory, and keeps a
 * context cache and an IOTLB (model.h). Two simplifications: large pages are
 * not modelled, so bit 7 of an entry above the leaf is a reserved bit here,
 * and output addresses in the interrupt range are not refused.
 *
 * Every refused access is recorded in the fault recording registers the way
 * QEMU 11.1.4 does it (vtd_report_frcd_fault). The model also fills a freed
 * record with other bytes, so a backend that reads a record after freeing it
 * gets wrong values.
 */

#include "model.h"
#include <string.h>

VTDModel_t g_vtdModel;

// Register offsets and bits, written out independently of registers.h.
#define __VER     0x00U
#define __CAP     0x08U
#define __ECAP    0x10U
#define __GCMD    0x18U
#define __GSTS    0x1CU
#define __RTADDR  0x20U
#define __FSTS    0x34U
#define __FECTL   0x38U
#define __PMEN    0x64U
#define __IQH     0x80U
#define __IQT     0x88U
#define __IQA     0x90U

#define __TE      0x80000000U
#define __SRTP    0x40000000U
#define __SFL     0x20000000U
#define __EAFL    0x10000000U
#define __WBF     0x08000000U
#define __QIE     0x04000000U
#define __IRE     0x02000000U
#define __SIRTP   0x01000000U
#define __CFI     0x00800000U
#define __ONESHOT (__SRTP | __SFL | __WBF | __SIRTP)

#define __PFO     0x01U
#define __PPF     0x02U
#define __FRI     0xFF00U
#define __IQE     0x10U
#define __ICE     0x20U
#define __ITE     0x40U

#define __QUEUE_DONE 1U

// Fault recording register, as four 32-bit words: the page address in words 0
// and 1 (bits 63:12), the requester ID in bits 15:0 of word 2, and in word 3
// the reason (bits 7:0), T (bit 30, set for a read) and F (bit 31).
#define __FRCD_T        0x40000000U
#define __FRCD_F        0x80000000U
#define __FRCD_REUSED   0x5A5A5A5AU

// Table entries (legacy mode). Root entry: present bit 0, context table
// address in bits 63:12, word 1 reserved. Context entry word 0: present bit
// 0, fault processing disable bit 1, translation type bits 3:2, reserved bits
// 11:4, table root in bits 63:12. Word 1: address width bits 2:0, domain ID
// bits 23:8, reserved bit 7 and bits 63:24. Second-level entry: read bit 0,
// write bit 1, large page bit 7, snoop bit 11, address bits 51:12, ignored
// bits 52 to 61 and 63.
#define __PRESENT          0x1ULL
#define __ROOT_RESERVED    0xFFEULL
#define __CONTEXT_FPD      0x2ULL
#define __CONTEXT_TYPE     0xCULL
#define __CONTEXT_PASS     0x8ULL
#define __CONTEXT_RESERVED 0xFF0ULL
#define __CONTEXT_HIGH_RSV 0xFFFFFFFFFF000080ULL
#define __PAGE_R           0x1ULL
#define __PAGE_W           0x2ULL
#define __PAGE_LARGE       0x80ULL
#define __PAGE_SNOOP       0x800ULL
#define __PAGE_IGNORED     0xBFF0000000000000ULL

static uint32_t __Get32(unsigned int offset) { return g_vtdModel.Registers[offset / 4U]; }
static void __Set32(unsigned int offset, uint32_t value) { g_vtdModel.Registers[offset / 4U] = value; }

uint64_t
VTDModelGet64(unsigned int offset)
{
    return (uint64_t)__Get32(offset) | ((uint64_t)__Get32(offset + 4U) << 32);
}

void
VTDModelSet64(unsigned int offset, uint64_t value)
{
    __Set32(offset, (uint32_t)value);
    __Set32(offset + 4U, (uint32_t)(value >> 32));
}

void
VTDModelReset(void)
{
    memset(&g_vtdModel, 0, sizeof(g_vtdModel));
    g_vtdModel.Clock = true;
    g_vtdModel.TimeStep = 1000;
    __Set32(__VER, VTD_MODEL_VERSION);
    VTDModelSet64(__CAP, VTD_MODEL_CAPABILITY);
    VTDModelSet64(__ECAP, VTD_MODEL_EXTENDED_CAPABILITY);
}

// Offset of the fault recording registers and their number, from the
// capability register: FRO in bits 33:24 (units of 16 bytes), NFR in bits
// 47:40 (count minus one).
static uint32_t __FaultOffset(void) { return (uint32_t)((VTDModelGet64(__CAP) >> 24) & 0x3FFU) * 16U; }
static uint32_t __FaultCount(void) { return (uint32_t)((VTDModelGet64(__CAP) >> 40) & 0xFFU) + 1U; }

void
VTDModelSetFaultRecords(
    _In_ uint32_t count)
{
    const uint64_t field = 0xFFULL << 40;

    // Every record must lie inside the 4 KiB register window.
    assert(count >= 1U && __FaultOffset() + count * 16U <= VTD_MODEL_REGISTER_LENGTH);
    VTDModelSet64(__CAP, (VTDModelGet64(__CAP) & ~field) | ((uint64_t)(count - 1U) << 40));
}

// Sets PPF while any record holds a fault, as QEMU's vtd_update_fsts_ppf does
// after a record was set or freed.
static void
__UpdatePending(void)
{
    uint32_t pending = 0;

    for (uint32_t i = 0; i < __FaultCount(); i++) {
        if ((__Get32(__FaultOffset() + i * 16U + 12U) & __FRCD_F) != 0) {
            pending = __PPF;
        }
    }
    __Set32(__FSTS, (__Get32(__FSTS) & ~__PPF) | pending);
}

// Records one refused access as QEMU 11.1.4 does (vtd_report_frcd_fault):
// - While PFO is set, the fault is dropped.
// - A fault of a requester that already has a record is dropped.
// - When the next record is in use, the fault is dropped and PFO is set.
// - Otherwise the fault goes into the next record, in turn with wrap. FRI
//   names that record only when PPF was clear before.
// This happens whether the fault interrupt is masked or not.
static void
__RecordFault(
    _In_ uint16_t            requesterID,
    _In_ uint64_t            deviceAddress,
    _In_ uint32_t            reason,
    _In_ enum VTDModelAccess access)
{
    uint32_t status = __Get32(__FSTS);
    uint32_t offset;

    assert(g_vtdModel.Faults.Next < __FaultCount());
    if ((status & __PFO) != 0) {
        g_vtdModel.Faults.Lost++;
        return;
    }

    for (uint32_t i = 0; i < __FaultCount(); i++) {
        offset = __FaultOffset() + i * 16U;
        if ((__Get32(offset + 12U) & __FRCD_F) != 0 && (__Get32(offset + 8U) & 0xFFFFU) == requesterID) {
            g_vtdModel.Faults.Collapsed++;
            return;
        }
    }

    offset = __FaultOffset() + g_vtdModel.Faults.Next * 16U;
    if ((__Get32(offset + 12U) & __FRCD_F) != 0) {
        __Set32(__FSTS, status | __PFO);
        g_vtdModel.Faults.Lost++;
        return;
    }

    __Set32(offset, (uint32_t)(deviceAddress & ~0xFFFULL));
    __Set32(offset + 4U, (uint32_t)(deviceAddress >> 32));
    __Set32(offset + 8U, requesterID);
    __Set32(offset + 12U, reason | (access == VTDModelRead ? __FRCD_T : 0) | __FRCD_F);
    if ((status & __PPF) == 0) {
        __Set32(__FSTS, (status & ~__FRI) | (g_vtdModel.Faults.Next << 8));
    }
    __UpdatePending();
    g_vtdModel.Faults.Next = (g_vtdModel.Faults.Next + 1U) % __FaultCount();
    g_vtdModel.Faults.Recorded++;
}

// Frees one fault record on a write of 1 to F. A unit may write a new fault
// into a freed record at once, so the model fills the address and the
// requester ID of a freed record with other bytes. A backend that reads them
// after it freed the record gets those bytes. Word 3 becomes 0, as QEMU only
// clears F there.
static void
__FreeRecord(
    _In_ uint32_t offset)
{
    uint32_t record = offset - 12U;

    if ((__Get32(offset) & __FRCD_F) == 0) {
        return;
    }
    __Set32(record, __FRCD_REUSED);
    __Set32(record + 4U, __FRCD_REUSED);
    __Set32(record + 8U, __FRCD_REUSED);
    __Set32(offset, 0);
    __UpdatePending();
    g_vtdModel.Faults.Freed++;
}

// Domain IDs of the unit, 2^(4 + 2 * ND) with ND in capability bits 2:0.
static uint32_t __DomainCount(void) { return 1U << (4U + 2U * (uint32_t)(VTDModelGet64(__CAP) & 7U)); }

// Caching mode, capability bit 7.
static bool __CachingMode(void) { return (VTDModelGet64(__CAP) & 0x80U) != 0; }

// Address bits the unit handles: MGAW + 1, from capability bits 21:16. QEMU
// takes its masks of table addresses and the range check from this width
// (aw-bits).
static uint32_t __AddressBits(void) { return (uint32_t)((VTDModelGet64(__CAP) >> 16) & 0x3FU) + 1U; }
static uint64_t __AddressMask(void) { return __AddressBits() >= 64U ? UINT64_MAX : (1ULL << __AddressBits()) - 1U; }

// Drops every cached context entry of requesterID that carries domainID.
static void
__DropContext(uint16_t requesterID, uint16_t domainID)
{
    for (uint32_t i = 0; i < VTD_MODEL_CACHE_ENTRIES; i++) {
        VTDModelContext_t* context = &g_vtdModel.Caches.Contexts[i];
        if (context->Valid && context->RequesterID == requesterID && context->DomainID == domainID) {
            context->Valid = false;
        }
    }
}

// Drops every cached translation of domainID.
static void
__DropTranslations(uint16_t domainID)
{
    for (uint32_t i = 0; i < VTD_MODEL_CACHE_ENTRIES; i++) {
        VTDModelTranslation_t* translation = &g_vtdModel.Caches.Translations[i];
        if (translation->Valid && translation->DomainID == domainID) {
            translation->Valid = false;
        }
    }
}

// Checks one context cache invalidation entry. Granularity 1 (global) has no
// domain or requester. Granularity 3 (device) names both, with function mask
// 0. Bits 3:0 type, 5:4 granularity, 31:16 domain, 47:32 requester, 49:48
// function mask. Everything else is reserved. Word 1 is reserved.
static void
__ContextEntry(const uint64_t words[2])
{
    uint64_t granularity = (words[0] >> 4) & 3U;

    assert((words[0] & ~0x0003FFFFFFFF003FULL) == 0 && words[1] == 0);
    assert(((words[0] >> 48) & 3U) == 0);
    if (granularity == 1) {
        assert((words[0] >> 16) == 0);
        g_vtdModel.Caches.ContextGlobal++;
        g_vtdModel.Caches.ContextSinceRoot = true;
        memset(g_vtdModel.Caches.Contexts, 0, sizeof(g_vtdModel.Caches.Contexts));
    } else {
        assert(granularity == 3);
        assert(((words[0] >> 16) & 0xFFFFU) < __DomainCount());
        g_vtdModel.Caches.ContextDevice++;
        __DropContext((uint16_t)(words[0] >> 32), (uint16_t)(words[0] >> 16));
    }
    g_vtdModel.Caches.LastContext = words[0];
}

// Checks one IOTLB invalidation entry. Granularity 1 (global) has no domain,
// granularity 2 (domain) names one. Page invalidations are never sent. Bit 6
// (drain writes) and bit 7 (drain reads) may only be set when the capability
// register has DWD (bit 54) and DRD (bit 55). Bits 31:16 hold the domain.
// Everything else is reserved, and word 1 is zero without a page address.
static void
__IOTLBEntry(const uint64_t words[2])
{
    uint64_t granularity = (words[0] >> 4) & 3U;
    uint64_t capability = VTDModelGet64(__CAP);

    assert((words[0] & ~0x00000000FFFF00FFULL) == 0 && words[1] == 0);
    assert((words[0] & 0x40U) == 0 || (capability & (1ULL << 54)) != 0);
    assert((words[0] & 0x80U) == 0 || (capability & (1ULL << 55)) != 0);
    if (granularity == 1) {
        assert((words[0] >> 16) == 0);
        g_vtdModel.Caches.IOTLBGlobal++;
        g_vtdModel.Caches.IOTLBSinceRoot = true;
        memset(g_vtdModel.Caches.Translations, 0, sizeof(g_vtdModel.Caches.Translations));
    } else {
        // Domain ID 0 is never given to a space.
        assert(granularity == 2);
        assert((words[0] >> 16) != 0 && (words[0] >> 16) < __DomainCount());
        g_vtdModel.Caches.IOTLBDomain++;
        __DropTranslations((uint16_t)(words[0] >> 16));
    }
    g_vtdModel.Caches.LastIOTLB = words[0];
}

// Checks one wait entry and writes its status word, unless waits are held.
// The backend always asks for a status write (bit 5) of the value 1, and
// never for an interrupt (bit 4) or a fence (bit 6). Word 1 is a 4-byte
// aligned address. Returns false while the entry is held.
static bool
__WaitEntry(const uint64_t words[2])
{
    uint32_t* status;

    assert(words[0] == (0x5ULL | 0x20ULL | ((uint64_t)__QUEUE_DONE << 32)));
    assert((words[1] & 3U) == 0);
    if (g_vtdModel.Queue.HoldWaits ||
        (g_vtdModel.Queue.HoldWaitFrom != 0 && g_vtdModel.Queue.Waits + 1U >= g_vtdModel.Queue.HoldWaitFrom)) {
        return false;
    }

    status = VTDTestPhysical(words[1], sizeof(uint32_t));
    *status = __QUEUE_DONE;
    g_vtdModel.Queue.Waits++;
    if (g_vtdModel.Caches.ContextSinceRoot && g_vtdModel.Caches.IOTLBSinceRoot) {
        g_vtdModel.Caches.ClearedSinceRoot = true;
    }
    return true;
}

// Reads the entry at the head of the queue, if the queue is on, holds an
// entry and has no error.
static void
__QueueAdvance(void)
{
    const uint64_t* entry;
    uint64_t        words[2];

    if ((__Get32(__GSTS) & __QIE) == 0 || g_vtdModel.Queue.HoldEntries ||
        (__Get32(__FSTS) & __IQE) != 0 || g_vtdModel.Queue.Head == g_vtdModel.Queue.Tail) {
        return;
    }

    if (g_vtdModel.Queue.RefuseEntry != 0 && g_vtdModel.Queue.Entries + 1U == g_vtdModel.Queue.RefuseEntry) {
        __Set32(__FSTS, __Get32(__FSTS) | __IQE);
        return;
    }

    entry = VTDTestPhysical(g_vtdModel.Queue.Address + (uint64_t)g_vtdModel.Queue.Head * 16U, 16);
    words[0] = entry[0];
    words[1] = entry[1];
    switch (words[0] & 0xFU) {
    case 1:
        __ContextEntry(words);
        break;
    case 2:
        __IOTLBEntry(words);
        break;
    case 5:
        if (!__WaitEntry(words)) {
            return;
        }
        break;
    default:
        assert(!"unknown queue entry type");
    }

    g_vtdModel.Queue.Entries++;
    g_vtdModel.Queue.Head = (g_vtdModel.Queue.Head + 1U) % 256U;
    __Set32(__IQH, g_vtdModel.Queue.Head << 4);
}

void
VTDModelAdvance(void)
{
    if (g_vtdModel.CommandPending) {
        if (g_vtdModel.RemainingReads != 0) {
            g_vtdModel.RemainingReads--;
        } else if (((g_vtdModel.PendingStatus ^ __Get32(__GSTS)) & g_vtdModel.HeldStatus) == 0) {
            // A command that would change a held status bit stays pending
            // until the test releases the bit, so the backend's wait for it
            // times out.
            __Set32(__GSTS, g_vtdModel.PendingStatus);
            g_vtdModel.CommandPending = false;
        }
    }
    __QueueAdvance();
}

uint32_t
VTDTestRead32(uintptr_t base, unsigned int offset)
{
    assert(base == (uintptr_t)&g_vtdModel && offset < VTD_MODEL_REGISTER_LENGTH && offset % 4 == 0);
    // The probe reads version, capabilities and status without the unit
    // mutex, and VTDReadFirmwareState reads the status and the protected
    // memory enable register before a unit exists. Every other register needs
    // the mutex.
    if (offset > __GSTS && offset != __PMEN) {
        VTDTestAssertUnitLocked(base);
    }
    if (offset >= __FaultOffset() && offset < __FaultOffset() + __FaultCount() * 16U) {
        g_vtdModel.Faults.Reads++;
    }
    g_vtdModel.BarrierAfterAccess = false;
    VTDModelAdvance();
    return __Get32(offset);
}

uint64_t
VTDTestRead64(uintptr_t base, unsigned int offset)
{
    uint32_t faultOffset = __FaultOffset();

    // The capabilities, read by the probe, and the address half of a fault
    // record, read with the unit mutex held.
    assert(base == (uintptr_t)&g_vtdModel);
    if (offset != __CAP && offset != __ECAP) {
        assert(offset >= faultOffset && offset < faultOffset + __FaultCount() * 16U);
        assert((offset - faultOffset) % 16U == 0);
        VTDTestAssertUnitLocked(base);
        g_vtdModel.Faults.Reads++;
    }
    g_vtdModel.BarrierAfterAccess = false;
    return VTDModelGet64(offset);
}

// The largest address width value the unit lists: bits 1 to 3 of SAGAW stand for
// 3, 4 and 5 levels, and the width value is the number of the bit.
static uint64_t
__LargestWidth(void)
{
    uint64_t tables = (VTDModelGet64(__CAP) >> 8) & 0x1FU;

    return (tables & 8U) != 0 ? 3U : ((tables & 4U) != 0 ? 2U : 1U);
}

static bool
__IsPassedThrough(uint16_t requesterID)
{
    for (uint32_t i = 0; i < g_vtdModel.PassThrough.Count; i++) {
        if (g_vtdModel.PassThrough.RequesterIDs[i] == requesterID) {
            return true;
        }
    }
    return false;
}

// Checks the tables that the unit gets at its start, as the unit sees them. The
// functions that the test expects have the one entry a pass through may have:
// present, type 2 and no address in word 0, the largest table depth and domain
// ID 1 in word 1. Everything else is zero.
static void
__CheckFirstTables(void)
{
    static const uint8_t empty[4096];
    uint8_t              root[4096];
    uint64_t             rootEntry[2];
    uint64_t             entry[2];

    memcpy(root, VTDTestTableView(VTDModelGet64(__RTADDR), sizeof(root)), sizeof(root));
    if (g_vtdModel.PassThrough.Count == 0) {
        assert(memcmp(root, empty, sizeof(root)) == 0);
        return;
    }

    for (uint32_t bus = 0; bus < 256U; bus++) {
        bool listed = false;

        for (uint32_t function = 0; function < 256U; function++) {
            listed = listed || __IsPassedThrough((uint16_t)(bus << 8 | function));
        }
        memcpy(rootEntry, &root[bus * 16U], sizeof(rootEntry));
        assert(rootEntry[1] == 0 && (rootEntry[0] & 0xFFFU) == (listed ? 1U : 0U));
        if (!listed) {
            assert(rootEntry[0] == 0);
            continue;
        }

        for (uint32_t function = 0; function < 256U; function++) {
            bool passed = __IsPassedThrough((uint16_t)(bus << 8 | function));

            memcpy(entry, VTDTestTableView((rootEntry[0] & ~0xFFFULL) + function * 16U, 16), sizeof(entry));
            assert(entry[0] == (passed ? 0x9U : 0U));
            assert(entry[1] == (passed ? (__LargestWidth() | 0x100U) : 0U));
        }
    }
}

// Checks the command against the rules of the order in the file header and
// returns the status value it leads to.
static uint32_t
__GlobalCommand(uint32_t value)
{
    uint32_t status = __Get32(__GSTS);
    uint32_t oneShot = value & __ONESHOT;
    uint32_t changed = (value ^ status) & ~__ONESHOT;

    // Bits 22:0 are reserved. A new command waits for the last one.
    assert((value & 0x007FFFFFU) == 0);
    assert(!g_vtdModel.CommandPending);
    if (oneShot != 0) {
        // Only the root pointer command is used, and it changes nothing else.
        assert(oneShot == __SRTP && changed == 0);
        assert(g_vtdModel.RootAddressWritten && (status & __QIE) != 0 && (status & __TE) == 0);
        __CheckFirstTables();
        g_vtdModel.RootAddressWritten = false;
        g_vtdModel.Caches.ContextSinceRoot = false;
        g_vtdModel.Caches.IOTLBSinceRoot = false;
        g_vtdModel.Caches.ClearedSinceRoot = false;
        return status | __SRTP;
    }

    // Exactly one bit that stays on changes: translation or the queue.
    assert(changed == __TE || changed == __QIE);
    if (changed == __TE && (value & __TE) != 0) {
        assert((status & __SRTP) != 0 && (status & __QIE) != 0 && (status & __IRE) == 0);
        assert((__Get32(__FECTL) & 0x80000000U) != 0);
        assert(g_vtdModel.Caches.ClearedSinceRoot);
    }
    if (changed == __QIE && (value & __QIE) != 0) {
        assert(g_vtdModel.Queue.Address != 0 && g_vtdModel.Queue.Tail == 0);
        g_vtdModel.Queue.Head = 0;
        __Set32(__IQH, 0);
    }
    if (changed == __QIE && (value & __QIE) == 0) {
        assert((status & __TE) == 0 && g_vtdModel.Queue.Head == g_vtdModel.Queue.Tail);
    }
    return (status & __ONESHOT) | (value & ~__ONESHOT);
}

// Checks a new queue tail. While the queue is off, only the reset to 0 is
// allowed. While it is on, the tail moves forward from the last tail and
// stays behind the head: the entries between head and tail are those the
// unit has not read, and their number can only grow. A barrier must come
// after the last register access before it, so the barrier is the one that
// follows the CPU's writes of the new entries.
static void
__QueueTail(uint32_t value)
{
    uint32_t tail = value >> 4;
    uint32_t before = (g_vtdModel.Queue.Tail - g_vtdModel.Queue.Head) % 256U;
    uint32_t after = (tail - g_vtdModel.Queue.Head) % 256U;

    assert((value & ~0x7FFF0U) == 0 && tail < 256U);
    if ((__Get32(__GSTS) & __QIE) == 0) {
        assert(tail == 0);
    } else {
        assert(after > before && g_vtdModel.BarrierAfterAccess);
    }
    g_vtdModel.TailWrites++;
    g_vtdModel.Queue.Tail = tail;
}

// Counts a register write and keeps the first ones.
static void
__LogWrite(unsigned int offset, uint64_t value)
{
    if (g_vtdModel.Writes < VTD_MODEL_WRITE_ENTRIES) {
        g_vtdModel.WriteLog[g_vtdModel.Writes] = (VTDModelWriteEntry_t) { .Offset = offset, .Value = value };
    }
    g_vtdModel.Writes++;
}

void
VTDTestWrite32(uintptr_t base, unsigned int offset, uint32_t value)
{
    uint32_t faultOffset = __FaultOffset();

    assert(base == (uintptr_t)&g_vtdModel && offset < VTD_MODEL_REGISTER_LENGTH && offset % 4 == 0);
    VTDTestAssertUnitLocked(base);
    __LogWrite(offset, value);
    if (offset != __IQT) {
        g_vtdModel.BarrierAfterAccess = false;
    }

    // Fault recording registers: freeing a record is a write of 1 to bit 31
    // of its last 32-bit word.
    if (offset >= faultOffset && offset < faultOffset + __FaultCount() * 16U) {
        assert((offset - faultOffset) % 16U == 12U && value == __FRCD_F);
        __FreeRecord(offset);
        return;
    }

    switch (offset) {
    case __GCMD:
        g_vtdModel.CommandWrites++;
        g_vtdModel.PendingStatus = __GlobalCommand(value);
        g_vtdModel.CommandPending = true;
        g_vtdModel.RemainingReads = g_vtdModel.StatusDelay;
        __Set32(__GCMD, value);
        break;
    case __FSTS:
        // PFO, IQE, ICE and ITE are cleared by writing 1.
        assert((value & ~(__PFO | __IQE | __ICE | __ITE)) == 0);
        __Set32(__FSTS, __Get32(__FSTS) & ~value);
        break;
    case __FECTL:
        assert(value == 0x80000000U);
        __Set32(__FECTL, value);
        break;
    case __IQT:
        __QueueTail(value);
        __Set32(__IQT, value);
        break;
    default:
        assert(!"unexpected register write");
    }
}

void
VTDTestWrite64(uintptr_t base, unsigned int offset, uint64_t value)
{
    assert(base == (uintptr_t)&g_vtdModel);
    VTDTestAssertUnitLocked(base);
    assert(!g_vtdModel.CommandPending);
    __LogWrite(offset, value);
    g_vtdModel.BarrierAfterAccess = false;
    switch (offset) {
    case __RTADDR:
        // Legacy mode (bits 11:10 zero), page aligned, inside fixture memory,
        // and never while translation is on.
        assert((value & 0xFFFU) == 0 && (__Get32(__GSTS) & __TE) == 0);
        (void)VTDTestPhysical(value, 4096);
        g_vtdModel.RootAddressWritten = true;
        break;
    case __IQA:
        // QS 0 (256 entries), DW 0 (16-byte entries), page aligned, and only
        // while the queue is off.
        assert((value & 0xFFFU) == 0 && (__Get32(__GSTS) & __QIE) == 0);
        (void)VTDTestPhysical(value, 4096);
        g_vtdModel.Queue.Address = value;
        break;
    default:
        assert(!"unexpected wide register write");
    }
    VTDModelSet64(offset, value);
}

// Reads the context entry of requesterID through the root table, as the unit
// sees table memory, without the caches. Returns 0 with the entry in words,
// or the fault reason QEMU gives (vtd_dev_to_context_entry): root entry not
// present, reserved bits in the root entry, context entry not present,
// reserved bits in the context entry, or a table depth the unit does not
// walk. The backend never turns fault processing off and only uses the
// translation types 0 and 2 (pass through), so anything else stops the test. A
// pass through entry must be one that the unit supports, with the largest table
// depth and no table address. While the test expects such entries, domain ID 1
// belongs to them alone.
static uint32_t
__ReadContext(uint16_t requesterID, uint64_t words[2])
{
    const uint64_t* root;
    const uint64_t* context;
    uint64_t        rootTable = VTDModelGet64(__RTADDR) & ~0xFFFULL;
    uint64_t        addressMask = __AddressMask();
    uint64_t        width;

    root = VTDTestTableView(rootTable + (uint64_t)(requesterID >> 8) * 16U, 16);
    if ((root[0] & __PRESENT) == 0) {
        return VTD_MODEL_ROOT_NOT_PRESENT;
    }
    if (root[1] != 0 || (root[0] & (__ROOT_RESERVED | ~addressMask)) != 0) {
        return VTD_MODEL_ROOT_RESERVED;
    }

    context = VTDTestTableView((root[0] & ~0xFFFULL) + (uint64_t)(requesterID & 0xFFU) * 16U, 16);
    words[0] = context[0];
    words[1] = context[1];
    if ((words[0] & __PRESENT) == 0) {
        return VTD_MODEL_CONTEXT_NOT_PRESENT;
    }
    if ((words[1] & __CONTEXT_HIGH_RSV) != 0 || (words[0] & (__CONTEXT_RESERVED | ~addressMask)) != 0) {
        return VTD_MODEL_CONTEXT_RESERVED;
    }

    // Address width w means 2 + w levels. SAGAW bit w (capability bit 8 + w)
    // says whether the unit walks that depth. SAGAW has 5 bits.
    width = words[1] & 7U;
    if (width > 4U || (VTDModelGet64(__CAP) & (1ULL << (8U + width))) == 0) {
        return VTD_MODEL_CONTEXT_INVALID;
    }

    assert((words[0] & __CONTEXT_FPD) == 0);
    if ((words[0] & __CONTEXT_TYPE) == __CONTEXT_PASS) {
        assert((VTDModelGet64(__ECAP) & 0x40U) != 0 && (words[0] & ~0xFFFULL) == 0 && width == __LargestWidth());
        assert(((words[1] >> 8) & 0xFFFFU) == 1U);
    } else {
        assert((words[0] & __CONTEXT_TYPE) == 0);
        assert(g_vtdModel.PassThrough.Count == 0 || ((words[1] >> 8) & 0xFFFFU) != 1U);
    }
    assert(((words[1] >> 8) & 0xFFFFU) != 0 && ((words[1] >> 8) & 0xFFFFU) < __DomainCount());
    return VTD_MODEL_TRANSLATED;
}

static VTDModelContext_t*
__FindContext(uint16_t requesterID)
{
    for (uint32_t i = 0; i < VTD_MODEL_CACHE_ENTRIES; i++) {
        VTDModelContext_t* context = &g_vtdModel.Caches.Contexts[i];
        if (context->Valid && context->RequesterID == requesterID) {
            return context;
        }
    }
    return NULL;
}

static void
__StoreContext(uint16_t requesterID, uint16_t domainID, uint32_t reason, const uint64_t words[2])
{
    VTDModelContext_t* context = &g_vtdModel.Caches.Contexts[g_vtdModel.Caches.NextContext];

    g_vtdModel.Caches.NextContext = (g_vtdModel.Caches.NextContext + 1U) % VTD_MODEL_CACHE_ENTRIES;
    context->Valid = true;
    context->RequesterID = requesterID;
    context->DomainID = domainID;
    context->Reason = reason;
    context->Words[0] = words[0];
    context->Words[1] = words[1];
}

static VTDModelTranslation_t*
__FindTranslation(uint16_t requesterID, uint64_t page)
{
    for (uint32_t i = 0; i < VTD_MODEL_CACHE_ENTRIES; i++) {
        VTDModelTranslation_t* translation = &g_vtdModel.Caches.Translations[i];
        if (translation->Valid && translation->RequesterID == requesterID && translation->Page == page) {
            return translation;
        }
    }
    return NULL;
}

static void
__StoreTranslation(const VTDModelTranslation_t* value)
{
    g_vtdModel.Caches.Translations[g_vtdModel.Caches.NextTranslation] = *value;
    g_vtdModel.Caches.Translations[g_vtdModel.Caches.NextTranslation].Valid = true;
    g_vtdModel.Caches.NextTranslation = (g_vtdModel.Caches.NextTranslation + 1U) % VTD_MODEL_CACHE_ENTRIES;
}

// The answer of a cached translation for one access.
static uint32_t
__CachedAnswer(const VTDModelTranslation_t* translation, uint64_t deviceAddress, enum VTDModelAccess access,
               uint64_t* physicalOut)
{
    bool allowed = access == VTDModelWrite ? translation->Write : translation->Read;

    if (!translation->Present || !allowed) {
        return access == VTDModelWrite ? VTD_MODEL_WRITE_REFUSED : VTD_MODEL_READ_REFUSED;
    }
    *physicalOut = translation->Physical | (deviceAddress & 0xFFFU);
    return VTD_MODEL_TRANSLATED;
}

// Walks the page table that the context entry in words names, as QEMU's
// vtd_iova_to_sspte does: the address must lie below the smaller of the
// entry's width and the unit's width, and every level must allow the access.
// Reserved bits: the snoop bit, address bits at or above the unit's width,
// and bit 7 above the leaf (no large pages in this model). A walk that ends
// at an entry with neither permission is a "not present" answer, which a unit
// in caching mode caches.
static uint32_t
__WalkPageTable(uint16_t requesterID, const uint64_t words[2], uint64_t deviceAddress,
                enum VTDModelAccess access, uint64_t* physicalOut)
{
    VTDModelTranslation_t translation = { 0 };
    uint64_t              width = words[1] & 7U;
    uint32_t              levels = 2U + (uint32_t)width;
    uint32_t              bits = 30U + 9U * (uint32_t)width;
    uint64_t              needed = access == VTDModelWrite ? __PAGE_W : __PAGE_R;
    uint64_t              addressMask = __AddressMask();
    uint64_t              table = words[0] & ~0xFFFULL;
    uint64_t              entry = 0;
    uint64_t              reserved;

    if (__AddressBits() < bits) {
        bits = __AddressBits();
    }
    if (bits < 64U && (deviceAddress >> bits) != 0) {
        return VTD_MODEL_ADDRESS_TOO_HIGH;
    }

    translation.RequesterID = requesterID;
    translation.DomainID = (uint16_t)(words[1] >> 8);
    translation.Page = deviceAddress & ~0xFFFULL;
    translation.Read = true;
    translation.Write = true;
    for (uint32_t level = levels; level >= 1U; level--) {
        uint32_t index = (uint32_t)(deviceAddress >> (12U + 9U * (level - 1U))) & 511U;

        entry = *(const uint64_t*)VTDTestTableView(table + index * 8U, 8);
        translation.Read = translation.Read && (entry & __PAGE_R) != 0;
        translation.Write = translation.Write && (entry & __PAGE_W) != 0;
        if ((entry & needed) == 0) {
            if (__CachingMode() && (entry & (__PAGE_R | __PAGE_W)) == 0) {
                translation.Present = false;
                __StoreTranslation(&translation);
            }
            return access == VTDModelWrite ? VTD_MODEL_WRITE_REFUSED : VTD_MODEL_READ_REFUSED;
        }

        reserved = __PAGE_SNOOP | ~(addressMask | __PAGE_IGNORED);
        if (level > 1U) {
            reserved |= __PAGE_LARGE;
        }
        if ((entry & reserved) != 0) {
            return VTD_MODEL_ENTRY_RESERVED;
        }
        table = entry & 0x000FFFFFFFFFF000ULL;
    }

    translation.Present = true;
    translation.Physical = entry & 0x000FFFFFFFFFF000ULL & addressMask;
    __StoreTranslation(&translation);
    *physicalOut = translation.Physical | (deviceAddress & 0xFFFU);
    return VTD_MODEL_TRANSLATED;
}

// The answer of a pass through entry. The page is kept in the IOTLB under the
// domain ID of the entry.
static uint32_t
__PassThrough(uint16_t requesterID, const uint64_t words[2], uint64_t deviceAddress, uint64_t* physicalOut)
{
    VTDModelTranslation_t translation = {
        .Present = true, .Read = true, .Write = true,
        .RequesterID = requesterID, .DomainID = (uint16_t)(words[1] >> 8),
        .Page = deviceAddress & ~0xFFFULL, .Physical = deviceAddress & ~0xFFFULL
    };

    __StoreTranslation(&translation);
    *physicalOut = deviceAddress;
    return VTD_MODEL_TRANSLATED;
}

// The answer of VTDModelTranslate with translation on, before the fault is
// recorded.
static uint32_t
__Translate(
    _In_  uint16_t            requesterID,
    _In_  uint64_t            deviceAddress,
    _In_  enum VTDModelAccess access,
    _Out_ uint64_t*           physicalOut)
{
    VTDModelTranslation_t* translation;
    VTDModelContext_t*     context;
    uint64_t               words[2] = { 0, 0 };
    uint32_t               reason;


    // QEMU looks in the IOTLB before the context cache.
    translation = __FindTranslation(requesterID, deviceAddress & ~0xFFFULL);
    if (translation != NULL) {
        g_vtdModel.Caches.TranslationHits++;
        return __CachedAnswer(translation, deviceAddress, access, physicalOut);
    }

    context = __FindContext(requesterID);
    if (context != NULL) {
        g_vtdModel.Caches.ContextHits++;
        if (context->Reason != VTD_MODEL_TRANSLATED) {
            return context->Reason;
        }
        words[0] = context->Words[0];
        words[1] = context->Words[1];
    } else {
        reason = __ReadContext(requesterID, words);
        if (reason == VTD_MODEL_ROOT_NOT_PRESENT || reason == VTD_MODEL_CONTEXT_NOT_PRESENT) {
            // Caching mode: "not present" answers are cached with domain 0.
            if (__CachingMode()) {
                __StoreContext(requesterID, 0, reason, words);
            }
            return reason;
        }
        if (reason != VTD_MODEL_TRANSLATED) {
            return reason;
        }
        __StoreContext(requesterID, (uint16_t)(words[1] >> 8), VTD_MODEL_TRANSLATED, words);
    }
    if ((words[0] & __CONTEXT_TYPE) == __CONTEXT_PASS) {
        return __PassThrough(requesterID, words, deviceAddress, physicalOut);
    }
    return __WalkPageTable(requesterID, words, deviceAddress, access, physicalOut);
}

uint32_t
VTDModelTranslate(
    _In_  uint16_t            requesterID,
    _In_  uint64_t            deviceAddress,
    _In_  enum VTDModelAccess access,
    _Out_ uint64_t*           physicalOut)
{
    uint32_t reason;

    *physicalOut = 0;
    if ((__Get32(__GSTS) & __TE) == 0) {
        *physicalOut = deviceAddress;
        return VTD_MODEL_TRANSLATED;
    }

    reason = __Translate(requesterID, deviceAddress, access, physicalOut);
    if (reason != VTD_MODEL_TRANSLATED) {
        __RecordFault(requesterID, deviceAddress, reason, access);
    }
    return reason;
}

// Sends one read of the probe and notes the answer when it differs from the last.
static void
__RunProbe(void)
{
    VTDModelProbe_t* probe = &g_vtdModel.Probe;
    size_t           length = strlen(probe->Answers);
    uint64_t         physical;
    char             answer = 'r';

    if (!probe->Running || (__Get32(__GSTS) & __TE) == 0) {
        return;
    }

    if (VTDModelTranslate(probe->RequesterID, probe->Address, VTDModelRead, &physical) == VTD_MODEL_TRANSLATED) {
        answer = physical == probe->Address ? 'u' : 't';
    }
    if (length == 0 || probe->Answers[length - 1U] != answer) {
        assert(length + 1U < sizeof(probe->Answers));
        probe->Answers[length] = answer;
    }
}

void
VTDModelWatch(void)
{
    uint64_t words[2];
    uint32_t reason;

    __RunProbe();
    if (!g_vtdModel.Watch || (__Get32(__GSTS) & __TE) == 0) {
        return;
    }

    reason = __ReadContext(g_vtdModel.WatchRequester, words);
    assert(reason == VTD_MODEL_TRANSLATED || reason == VTD_MODEL_ROOT_NOT_PRESENT ||
           reason == VTD_MODEL_CONTEXT_NOT_PRESENT);
}

void
VTDTestBarrier(void)
{
    VTDTestAssertUnitLocked((uintptr_t)&g_vtdModel);
    g_vtdModel.Barriers++;
    g_vtdModel.BarrierAfterAccess = true;
    VTDModelWatch();
}
