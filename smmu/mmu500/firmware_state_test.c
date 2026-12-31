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
 * The read-only check of an MMU-500 that Vali does not start
 * (kernel/arch/aarch64/iommu/smmu/mmu500/fwstate.c, D20 of
 * docs/acpi-device-bus-design.md), against the register model. The base case
 * is the unit at 0x15000000 of the Asus Zenbook A16, as its boot loader
 * diagnostics read it on 2026-12-13. Each case changes what firmware left in
 * one place, and every case checks that nothing was written.
 */
#include "model.h"
#include <arm64/smmu500-fwstate.h>
#include <stdio.h>
#include <string.h>

// The window of the Zenbook's unit: 128 global pages of 4 KiB, then the
// context banks.
#define __WINDOW 0x100000U

// Stream IDs of the Zenbook's USB controllers (IORT named components).
#define __USB3 0xDA0U
#define __USB4 0xCE0U
#define __URS0 0x1420U
#define __URS1 0x1460U
#define __URS2 0x420U

static uint32_t* const g_registers = g_smmu500Model.Registers;

static void
__Slot(uint32_t slot, uint32_t match, uint32_t route)
{
    g_registers[(0x800U + 4U * slot) / 4U] = match;
    g_registers[(0xC00U + 4U * slot) / 4U] = route;
}

// CBAR in global register page 1 and SCTLR in the bank's page, for 4 KiB
// pages and 128 global pages.
static void
__Bank(uint32_t bank, uint32_t attributes, uint32_t control)
{
    g_registers[(0x1000U + 4U * bank) / 4U] = attributes;
    g_registers[(0x80000U + 0x1000U * bank) / 4U] = control;
}

// The unit as the Zenbook's firmware left it: 186 slots of which 24 are
// valid (22 translate, 2 bypass), 111 banks of which 9 are in use. Banks 0
// to 5 are nested with translation off. Banks 108 to 110 are stage 2 only
// with translation on.
static void
__Zenbook(void)
{
    SMMU500ModelReset();
    memset(g_registers, 0, __WINDOW);
    g_smmu500Model.RegisterLength = __WINDOW;
    g_registers[0x000 / 4] = 0x00240406U; // sCR0: CLIENTPD 0, USFCFG 1
    g_registers[0x020 / 4] = 0x7C017EBAU; // sIDR0: 186 slots, 15 stream ID bits
    g_registers[0x024 / 4] = 0x6000006FU; // sIDR1: 4 KiB pages, 128 global pages, 111 banks
    g_registers[0x028 / 4] = 0x00005222U; // sIDR2: 40-bit input and output
    g_registers[0x03C / 4] = 0x24U;       // sIDR7: r2p4

    // The USB streams translate through bank 2.
    __Slot(7, 0x80000000U | __URS0, 0x03000002U);
    __Slot(8, 0x80000000U | __URS1, 0x03000002U);
    __Slot(9, 0x80000000U | __URS2, 0x03000002U);
    __Slot(10, 0x80000000U | __USB3, 0x03000002U);
    __Slot(11, 0x80000000U | __USB4, 0x03000002U);
    // Twelve more translate slots into banks 0, 1 and 3 to 5, nested with
    // translation off.
    for (uint32_t slot = 0; slot < 7; slot++) {
        __Slot(slot, 0x80000000U | (0x100U + slot), 0x03000000U | (slot % 5U == 2U ? 0U : slot % 5U));
    }
    for (uint32_t slot = 12; slot < 17; slot++) {
        __Slot(slot, 0x80000000U | (0x200U + slot), 0x03000003U + (slot % 3U));
    }
    // Banks 108 to 110 translate, stage 2 only.
    __Slot(17, 0x80000000U | 0x2000U, 0x0300006CU);
    __Slot(18, 0x80000000U | 0x2001U, 0x0300006DU);
    __Slot(19, 0x80000000U | 0x2002U, 0x0300006EU);
    __Slot(20, 0x80000000U | 0x2003U, 0x0300006CU);
    __Slot(21, 0x80000000U | 0x2004U, 0x0300006DU);
    // The two bypass slots.
    __Slot(22, 0x80000000U | 0x3000U, 0x03010000U);
    __Slot(23, 0x80000000U | 0x3001U, 0x03010000U);
    // An invalid slot that would match USB3.
    __Slot(40, __USB3, 0x00020000U);

    for (uint32_t bank = 0; bank < 6; bank++) {
        __Bank(bank, 0x00030003U | (bank << 8), 0x000000E0U);
    }
    __Bank(2, 0x00036B03U, 0x000000E0U);
    // Bank 2 has a stale fault status. It is not judged.
    g_registers[(0x80000U + 0x2000U + 0x58U) / 4U] = 0x400U;
    for (uint32_t bank = 108; bank < 111; bank++) {
        __Bank(bank, 0x00000000U | bank, 0x000000E1U);
    }
}

// Reads the model with the unit lock held, as units.c holds its own lock.
static void
__Read(SMMU500FirmwareState_t* state)
{
    Mutex_t lock;

    MutexConstruct(&lock, MUTEX_FLAG_PLAIN);
    MutexLock(&lock);
    SMMU500FirmwareStateRead((uintptr_t)&g_smmu500Model, g_smmu500Model.RegisterLength, state);
    MutexUnlock(&lock);
    MutexDestruct(&lock);
    assert(g_smmu500Model.Writes == 0 && g_smmu500Model.PostedCount == 0 && g_smmu500Model.Barriers == 0);
}

static enum SMMU500StreamVerdict
__Check(const SMMU500FirmwareState_t* state, uint32_t stream, uint32_t slot, uint32_t bank)
{
    enum SMMU500StreamVerdict verdict;
    uint32_t                  slotOut;
    uint32_t                  bankOut;

    verdict = SMMU500FirmwareStreamCheck(state, stream, &slotOut, &bankOut);
    assert(slotOut == slot && bankOut == bank);
    return verdict;
}

static SMMU500FirmwareState_t g_state;

// The unit as the laptop showed it.
static void
__ZenbookState(void)
{
    __Zenbook();
    __Read(&g_state);
    assert(g_state.Kind == SMMU500FirmwareUnitRead && g_state.Failure == NULL);
    assert(g_state.SlotCount == 186 && g_state.SlotsRead == 128 && g_state.BankCount == 111);
    assert(g_state.StreamIdMask == 0x7FFF && g_state.Control == 0x00240406U && g_state.Id7 == 0x24U);
    // Only the banks a valid translate slot names were read.
    assert(g_state.Banks[2].Kind == SMMU500FirmwareBankRead && g_state.Banks[2].Attributes == 0x00036B03U);
    assert(g_state.Banks[2].Control == 0xE0U && g_state.Banks[108].Kind == SMMU500FirmwareBankRead);
    assert(g_state.Banks[50].Kind == SMMU500FirmwareBankNotNamed && g_state.Banks[6].Kind == SMMU500FirmwareBankNotNamed);

    // Every USB stream goes to bank 2, whose translation is off: direct DMA.
    assert(__Check(&g_state, __USB3, 10, 2) == SMMU500StreamUntranslatedBank);
    assert(__Check(&g_state, __USB4, 11, 2) == SMMU500StreamUntranslatedBank);
    assert(__Check(&g_state, __URS0, 7, 2) == SMMU500StreamUntranslatedBank);
    assert(__Check(&g_state, __URS1, 8, 2) == SMMU500StreamUntranslatedBank);
    assert(__Check(&g_state, __URS2, 9, 2) == SMMU500StreamUntranslatedBank);
    assert(SMMU500StreamVerdictIsDirect(SMMU500StreamUntranslatedBank));
    // Banks 108 to 110 translate. The bypass slots bypass.
    assert(__Check(&g_state, 0x2000U, 17, 108) == SMMU500StreamTranslates);
    assert(__Check(&g_state, 0x2004U, 21, 109) == SMMU500StreamTranslates);
    assert(!SMMU500StreamVerdictIsDirect(SMMU500StreamTranslates));
    assert(__Check(&g_state, 0x3001U, 23, UINT32_MAX) == SMMU500StreamBypass);
    // A stream no slot read matches: the unit has 186 slots, and a slot
    // above 127 could fault or translate it.
    assert(__Check(&g_state, 0x7000U, UINT32_MAX, UINT32_MAX) == SMMU500StreamNotInSlotsRead);
    // A stream ID wider than the 15 ID bits.
    assert(__Check(&g_state, 0x8DA0U, UINT32_MAX, UINT32_MAX) == SMMU500StreamIdTooWide);
}

// Each rule that refuses a stream, one change at a time.
static void
__Refusals(void)
{
    // Bank 2 with translation on.
    __Zenbook();
    __Bank(2, 0x00036B03U, 0x000000E1U);
    __Read(&g_state);
    assert(__Check(&g_state, __USB3, 10, 2) == SMMU500StreamTranslates);

    // Bank 2 of CBAR type 2: stage 1 with stage 2 fault.
    __Zenbook();
    __Bank(2, 0x00026B03U, 0x000000E0U);
    __Read(&g_state);
    assert(__Check(&g_state, __USB3, 10, 2) == SMMU500StreamBankFaults);
    // Types 0 and 1 with translation off pass.
    __Bank(2, 0x00006B03U, 0x000000E0U);
    __Read(&g_state);
    assert(__Check(&g_state, __USB3, 10, 2) == SMMU500StreamUntranslatedBank);
    __Bank(2, 0x00016B03U, 0x000000E0U);
    __Read(&g_state);
    assert(__Check(&g_state, __USB3, 10, 2) == SMMU500StreamUntranslatedBank);

    // A second slot that matches USB3, through its mask.
    __Zenbook();
    __Slot(60, 0x80000000U | (0x0FU << 16) | 0xDA5U, 0x00010000U);
    __Read(&g_state);
    assert(__Check(&g_state, __USB3, UINT32_MAX, UINT32_MAX) == SMMU500StreamConflict);
    // The mask makes 0xDAF match slot 60 alone.
    assert(__Check(&g_state, 0xDAFU, 60, UINT32_MAX) == SMMU500StreamBypass);

    // A slot of type fault, and a reserved type.
    __Zenbook();
    __Slot(10, 0x80000000U | __USB3, 0x00020002U);
    __Slot(11, 0x80000000U | __USB4, 0x00030002U);
    __Read(&g_state);
    assert(__Check(&g_state, __USB3, 10, UINT32_MAX) == SMMU500StreamFaults);
    assert(__Check(&g_state, __USB4, 11, UINT32_MAX) == SMMU500StreamReservedType);

    // A bank past the last bank (111).
    __Zenbook();
    __Slot(10, 0x80000000U | __USB3, 0x03000070U);
    __Read(&g_state);
    assert(__Check(&g_state, __USB3, 10, 0x70) == SMMU500StreamBankOutOfRange);

    // A window too short for the banks.
    __Zenbook();
    g_smmu500Model.RegisterLength = 0x80000U;
    __Read(&g_state);
    assert(g_state.Kind == SMMU500FirmwareUnitRead && g_state.Banks[2].Kind == SMMU500FirmwareBankOutsideWindow);
    assert(__Check(&g_state, __USB3, 10, 2) == SMMU500StreamBankOutsideWindow);

    // With 64 slots, all of them are read. An unmatched stream then faults
    // with USFCFG 1 and passes with USFCFG 0.
    __Zenbook();
    g_registers[0x020 / 4] = (0x7C017EBAU & ~0xFFU) | 64U;
    __Read(&g_state);
    assert(g_state.SlotsRead == 64 && g_state.SlotCount == 64);
    assert(__Check(&g_state, 0x7000U, UINT32_MAX, UINT32_MAX) == SMMU500StreamFaults);
    g_registers[0] &= ~SMMU500_CR0_UNMATCHED_FAULT;
    __Read(&g_state);
    assert(__Check(&g_state, 0x7000U, UINT32_MAX, UINT32_MAX) == SMMU500StreamBypass);
    // A translating bank still refuses with USFCFG 0.
    assert(__Check(&g_state, 0x2000U, 17, 108) == SMMU500StreamTranslates);

    // CLIENTPD: the unit takes part in no access, even for a translating bank.
    __Zenbook();
    g_registers[0] |= SMMU500_CR0_CLIENTPD;
    __Read(&g_state);
    assert(__Check(&g_state, 0x2000U, UINT32_MAX, UINT32_MAX) == SMMU500StreamBypass);
    assert(__Check(&g_state, 0x8000U, UINT32_MAX, UINT32_MAX) == SMMU500StreamIdTooWide);
}

// A unit that can't be judged is never read further, and every stream gets
// no route.
static void
__Unreadable(void)
{
    const struct {
        uint32_t Cr0;
        uint32_t Id0;
        uint32_t Id1;
        uint64_t Window;
    } cases[] = {
        { 0x00240406U | (1U << 3), 0x7C017EBAU, 0x6000006FU, __WINDOW }, // EXIDENABLE without IDR0.EXIDS
        { 0x00240406U, 0x7C017EBAU & ~(1U << 27), 0x6000006FU, __WINDOW }, // no stream matching
        { 0x00240406U, 0x7C017E00U, 0x6000006FU, __WINDOW },               // no slots
        { 0x00240406U, 0U, 0x6000006FU, __WINDOW },                        // sIDR0 reads 0
        { 0x00240406U, UINT32_MAX, 0x6000006FU, __WINDOW },                // sIDR0 reads all ones
        { 0x00240406U, 0x7C017EBAU, UINT32_MAX, __WINDOW },                // sIDR1 reads all ones
        { 0x00240406U, 0x7C017EBAU, 0x6000006FU, 0x800U },                 // shorter than one page
    };

    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __Zenbook();
        g_registers[0x000 / 4] = cases[i].Cr0;
        g_registers[0x020 / 4] = cases[i].Id0;
        g_registers[0x024 / 4] = cases[i].Id1;
        g_smmu500Model.RegisterLength = cases[i].Window;
        __Read(&g_state);
        assert(g_state.Kind == SMMU500FirmwareUnitUnreadable && g_state.Failure != NULL);
        assert(__Check(&g_state, __USB3, UINT32_MAX, UINT32_MAX) == SMMU500StreamUnitUnreadable);
        assert(g_state.Banks[2].Kind == SMMU500FirmwareBankNotNamed);
    }
}

// 16-bit extended stream IDs (sIDR0.EXIDS + sCR0.EXIDENABLE).
static void
__ExtendedIds(void)
{
    __Zenbook();
    g_registers[0x000 / 4] |= 1U << 3;   // EXIDENABLE
    g_registers[0x020 / 4] |= 1U << 8;   // IDR0.EXIDS
    // Slot 10: 16-bit SID 0x9DA0, mask 0, S2CR.EXIDVALID (bit 10) -> bank 2.
    __Slot(10, 0x9DA0U, 0x03000402U);
    __Read(&g_state);
    assert(g_state.Kind == SMMU500FirmwareUnitRead);
    assert(g_state.StreamIdFormat == SMMU500StreamIdExtended);
    assert(__Check(&g_state, 0x9DA0U, 10, 2) == SMMU500StreamUntranslatedBank);
    assert(__Check(&g_state, 0x1DA0U, UINT32_MAX, UINT32_MAX) == SMMU500StreamNotInSlotsRead);
    assert(__Check(&g_state, 0x10000U, UINT32_MAX, UINT32_MAX) == SMMU500StreamIdTooWide);
}

// 64 KiB register pages: global register page 1 at 0x10000, and with 4
// global pages the banks start at 0x40000.
static void
__LargePages(void)
{
    __Zenbook();
    memset(g_registers, 0, 0x80000U);
    g_registers[0x000 / 4] = 0x00240406U;
    g_registers[0x020 / 4] = 0x7C017E10U; // 16 slots
    g_registers[0x024 / 4] = 0x80000000U | (1U << 28) | 4U; // 64 KiB pages, 4 global pages, 4 banks
    g_smmu500Model.RegisterLength = 0x80000U;
    __Slot(3, 0x80000000U | __USB3, 0x03000002U);
    g_registers[(0x10000U + 8U) / 4U] = 0x00036B03U;
    g_registers[(0x40000U + 0x20000U) / 4U] = 0xE0U;
    __Read(&g_state);
    assert(g_state.Banks[2].Kind == SMMU500FirmwareBankRead && g_state.Banks[2].Attributes == 0x00036B03U);
    assert(__Check(&g_state, __USB3, 3, 2) == SMMU500StreamUntranslatedBank);
    g_registers[(0x40000U + 0x20000U) / 4U] = 0xE1U;
    __Read(&g_state);
    assert(__Check(&g_state, __USB3, 3, 2) == SMMU500StreamTranslates);
}

void
SMMU500FirmwareStateTests(void)
{
    __ZenbookState();
    __Refusals();
    __Unreadable();
    __ExtendedIds();
    __LargePages();
    assert(!strcmp(SMMU500StreamVerdictText(SMMU500StreamTranslates), "goes to a bank with translation on"));
    assert(!strcmp(SMMU500StreamVerdictText((enum SMMU500StreamVerdict)99), "unknown"));
    puts("MMU-500: read-only firmware state check passed");
}
