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
 *   root pointer command needs the queue on and an empty root table as the
 *   unit sees it.
 * - Translation goes on only with the fault interrupt masked, interrupt
 *   remapping off, the root pointer set, and global context cache and IOTLB
 *   invalidations done since then.
 * - The queue goes off only with translation off and every entry read.
 * - The tail moves only forward and never passes the head, and a barrier
 *   comes between the last register access and the tail write.
 * - Every queue entry has a known type and no reserved bit set.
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
#define __IQE     0x10U
#define __ICE     0x20U
#define __ITE     0x40U

#define __QUEUE_DONE 1U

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
    } else {
        assert(granularity == 3);
        g_vtdModel.Caches.ContextDevice++;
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
    } else {
        assert(granularity == 2);
        g_vtdModel.Caches.IOTLBDomain++;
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
    if (g_vtdModel.Queue.HoldWaits) {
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
    // mutex. Every other register needs it.
    if (offset > __GSTS) {
        VTDTestAssertUnitLocked(base);
    }
    g_vtdModel.BarrierAfterAccess = false;
    VTDModelAdvance();
    return __Get32(offset);
}

uint64_t
VTDTestRead64(uintptr_t base, unsigned int offset)
{
    assert(base == (uintptr_t)&g_vtdModel && (offset == __CAP || offset == __ECAP));
    g_vtdModel.BarrierAfterAccess = false;
    return VTDModelGet64(offset);
}

// Checks the command against the rules of the order in the file header and
// returns the status value it leads to.
static uint32_t
__GlobalCommand(uint32_t value)
{
    uint32_t status = __Get32(__GSTS);
    uint32_t oneShot = value & __ONESHOT;
    uint32_t changed = (value ^ status) & ~__ONESHOT;
    uint8_t  root[4096];

    // Bits 22:0 are reserved. A new command waits for the last one.
    assert((value & 0x007FFFFFU) == 0);
    assert(!g_vtdModel.CommandPending);
    if (oneShot != 0) {
        // Only the root pointer command is used, and it changes nothing else.
        assert(oneShot == __SRTP && changed == 0);
        assert(g_vtdModel.RootAddressWritten && (status & __QIE) != 0 && (status & __TE) == 0);
        memcpy(root, VTDTestTableView(VTDModelGet64(__RTADDR), sizeof(root)), sizeof(root));
        for (size_t i = 0; i < sizeof(root); i++) {
            assert(root[i] == 0);
        }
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

void
VTDTestWrite32(uintptr_t base, unsigned int offset, uint32_t value)
{
    uint32_t faultOffset = __FaultOffset();

    assert(base == (uintptr_t)&g_vtdModel && offset < VTD_MODEL_REGISTER_LENGTH && offset % 4 == 0);
    VTDTestAssertUnitLocked(base);
    g_vtdModel.Writes++;
    if (offset != __IQT) {
        g_vtdModel.BarrierAfterAccess = false;
    }

    // Fault recording registers: freeing a record is a write of 1 to bit 31
    // of its last 32-bit word.
    if (offset >= faultOffset && offset < faultOffset + __FaultCount() * 16U) {
        assert((offset - faultOffset) % 16U == 12U && value == 0x80000000U);
        __Set32(offset, __Get32(offset) & ~value);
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
    g_vtdModel.Writes++;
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

void
VTDTestBarrier(void)
{
    VTDTestAssertUnitLocked((uintptr_t)&g_vtdModel);
    g_vtdModel.Barriers++;
    g_vtdModel.BarrierAfterAccess = true;
}
