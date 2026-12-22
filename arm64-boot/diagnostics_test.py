#!/usr/bin/env python3
"""Check the data decoding of the UEFI loader's diagnostics screen.

Builds diagnostics_test.c, which includes boot/uefi/diagnostics-data.c as it
is, as a freestanding AArch64 program and runs it under qemu-aarch64, the way
test_transition.py does. With --mutation-check it then breaks the decoders,
the Zenbook check and the input pages' address table and read rules one at a
time, in a copy of the source, and expects the test to fail each time. The
PMIC pages' rules (stage 0 of docs/x2-pmic-design.md) are broken the same way.

The diagnostics pages write one register only: Part B of the PMIC pages writes
a read command into the CMD register of an observer channel of the SPMI
arbiter, in __PmicWriteCommand, right after DiagnosticsPmicCommandAllowed.
Before the build it checks that this is the only register write in the
source files of the pages and that its check is in place, and
--mutation-check adds one write at a time, or drops the check, to make sure
that check finds it.
"""
import argparse
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = 'boot/uefi/diagnostics-data.c'
TEST = 'testing/arm64-boot/diagnostics_test.c'

# Each mutation must make an assertion in diagnostics_test.c fail. The text
# before the change must occur exactly once in diagnostics-data.c.
MUTATIONS = (
    ('gate accepts any MMU-500 address',
     '__Read64(Node->Bytes + IORT_SMMU_BASE) == DIAGNOSTICS_ZENBOOK_MMU500 &&',
     '__Read64(Node->Bytes + IORT_SMMU_BASE) != 0 &&'),
    ('gate accepts any SMMU model',
     '__Read32(Node->Bytes + IORT_SMMU_MODEL) == IORT_MODEL_MMU500;',
     '__Read32(Node->Bytes + IORT_SMMU_MODEL) != 99;'),
    ('gate ignores the stream ID',
     'if (__Read32(mapping + 8) == DIAGNOSTICS_ZENBOOK_USB3_STREAM && __Read32(mapping + 12) == mmu500) {',
     'if (__Read32(mapping + 12) == mmu500) {'),
    ('gate ignores the target unit',
     'if (__Read32(mapping + 8) == DIAGNOSTICS_ZENBOOK_USB3_STREAM && __Read32(mapping + 12) == mmu500) {',
     'if (__Read32(mapping + 8) == DIAGNOSTICS_ZENBOOK_USB3_STREAM) {'),
    ('gate reads only the first mapping',
     '    for (index = 0; index < usb3.MappingCount; index++) {',
     '    for (index = 0; index < 1; index++) {'),
    ('gate accepts a path prefix',
     '        if (!Path[index]) {\n            return TRUE;',
     '        if (!Path[index + 1]) {\n            return TRUE;'),
    ('gate drops the padded path',
     ' || __NamedComponentIs(Node, "\\\\_SB_.USB3");',
     ';'),
    ('gate reads past a cut node',
     '    if (Node->Length < IORT_NODE_HEADER_SIZE || Node->Length > Length - Offset) {',
     '    if (Node->Length < IORT_NODE_HEADER_SIZE) {'),
    ('descriptor lookup off by one at the end',
     'Address - descriptor->PhysicalStart < __Bytes(descriptor)) {\n            Range->Type',
     'Address - descriptor->PhysicalStart <= __Bytes(descriptor)) {\n            Range->Type'),
    ('RUNTIME bit not named',
     '    if (Attributes & EFI_MEMORY_RUNTIME) {',
     '    if (Attributes & (EFI_MEMORY_RUNTIME >> 32)) {'),
    ('MCFG counts a cut-short entry',
     'count = (Length - MCFG_HEADER_SIZE) / MCFG_ENTRY_SIZE;',
     'count = (Length - MCFG_HEADER_SIZE + MCFG_ENTRY_SIZE - 1) / MCFG_ENTRY_SIZE;'),
    ('MCFG segment from the wrong byte',
     'Windows[index].Segment = (UINT16)__ReadBytes(entry + MCFG_ENTRY_SEGMENT, 2);',
     'Windows[index].Segment = (UINT16)__ReadBytes(entry + MCFG_ENTRY_SEGMENT + 1, 2);'),
    ('GCTL direction from the wrong bits',
     '__Append(Text, &used, directions[(Value >> 12) & 3U]);',
     '__Append(Text, &used, directions[(Value >> 11) & 3U]);'),
    ('GSNPSID DWC_usb31 not named',
     '        case DWC3_ID_USB31:\n',
     '        case 0x3330U:\n'),
    ('PORTSC speed from the wrong bits',
     'UINT32 speed = (Value >> 10) & 0xfU;',
     'UINT32 speed = (Value >> 9) & 0xfU;'),
    ('PORTSC power bit ignored',
     "(Value & (1U << 9)) ? L\", powered\" : L\", no power\"",
     "L\", powered\""),
    ('USBSTS halted bit read from bit 1',
     '__Append(Text, &used, (Value & 1U) ? L"halted" : L"running");',
     '__Append(Text, &used, (Value & 2U) ? L"halted" : L"running");'),
    ('xHCI layout accepts an unaligned CAPLENGTH',
     'if (capLength < XHCI_CAPABILITY_MINIMUM || (capLength & 3U) || !(HcsParams1 >> 24)) {',
     'if (capLength < XHCI_CAPABILITY_MINIMUM || !(HcsParams1 >> 24)) {'),
    ('xHCI layout accepts all bits set',
     '    if (Capability == MAX_UINT32 || HcsParams1 == MAX_UINT32) {',
     '    if (Capability == MAX_UINT32) {'),
    ('SMR mask ignored',
     '    UINT32 mask = (Smr >> 16) & idMask;',
     '    UINT32 mask = 0 & (Smr >> 16) & idMask;'),
    ('stream ID bits above the ID field ignored',
     '    return ((StreamId ^ (Smr & idMask)) & ~mask) == 0;',
     '    return ((StreamId ^ (Smr & idMask)) & ~mask & idMask) == 0;'),
    ('SMR valid bit ignored',
     'return ExtendedIds ? (S2cr & MMU500_S2CR_EXIDVALID) != 0 : (Smr & MMU500_SMR_VALID) != 0;',
     'return ExtendedIds ? (S2cr & MMU500_S2CR_EXIDVALID) != 0 : 1;'),
    ('extended IDs ignored',
     'BOOLEAN extendedIds = (Scr0 & MMU500_SCR0_EXIDENABLE) && (Sidr0 & MMU500_SIDR0_EXIDS);',
     'BOOLEAN extendedIds = FALSE;'),
    ('CLIENTPD ignored',
     '    if (Scr0 & MMU500_SCR0_CLIENTPD) {\n        Stream->Route = DiagnosticsMmu500ClientsOff;',
     '    if (0) {\n        Stream->Route = DiagnosticsMmu500ClientsOff;'),
    ('slots past NUMSMRG read',
     '    for (slot = 0; slot < Count; slot++) {\n        if (!__SlotMatches(',
     '    for (slot = 0; slot <= Count; slot++) {\n        if (!__SlotMatches('),
    ('conflicts reported as one match',
     '    } else if (Stream->Matches == 1) {',
     '    } else if (Stream->Matches >= 1) {'),
    ('USFCFG read from the wrong bit',
     '#define MMU500_SCR0_USFCFG      (1U << 10)',
     '#define MMU500_SCR0_USFCFG      (1U << 9)'),
    ('S2CR type from the wrong bits',
     '#define MMU500_S2CR_TYPE(value) (((value) >> 16) & 3U)',
     '#define MMU500_S2CR_TYPE(value) (((value) >> 15) & 3U)'),
    ('slot count kept for a unit without matching',
     "    if (Sidr0 == MAX_UINT32 || !(Sidr0 & MMU500_SIDR0_SMS)) {\n        return 0;",
     "    if (Sidr0 == MAX_UINT32) {\n        return 0;"),
    # GSNPSID of DWC_usb31 cores.
    ('GSNPSID low half of DWC_usb31 cut short',
     'L"DWC_usb31 core, low 16 bits ");\n            __AppendHex(Text, &used, Value & 0xffffU);',
     'L"DWC_usb31 core, low 16 bits ");\n            __AppendHex(Text, &used, Value & 0xffU);'),
    # The xHCI extended capability walk.
    ('capability walk stops one early',
     'if (List->Count == DIAGNOSTICS_XHCI_CAPABILITY_LIMIT) {',
     'if (List->Count == DIAGNOSTICS_XHCI_CAPABILITY_LIMIT - 1U) {'),
    ('capability walk reads at the window end',
     '        if (offset + 4U > Length) {',
     '        if (offset > Length) {'),
    ('protocol capability may run past the window',
     'if (offset + 4U * XHCI_PROTOCOL_WORDS > Length) {',
     'if (offset + 4U > Length) {'),
    ('capability walk takes all bits set as a header',
     '        if (header == MAX_UINT32) {',
     '        if (header == 0x12345678U) {'),
    ('capability walk ignores the end of the list',
     '        if (!XHCI_EXTENDED_NEXT(header)) {',
     '        if (0) {'),
    ('capability distance counted in bytes',
     'offset += 4U * XHCI_EXTENDED_NEXT(header);',
     'offset += XHCI_EXTENDED_NEXT(header);'),
    ('protocol port range one too long',
     '__AppendNumber(Text, &used, first + count - 1);',
     '__AppendNumber(Text, &used, first + count);'),
    ('protocol minor revision from the wrong bits',
     '__AppendDigits(Text, &used, (Capability->Header >> 16) & 0xffU, 2);',
     '__AppendDigits(Text, &used, (Capability->Header >> 20) & 0xffU, 2);'),
    # The MMU-500 bank layout and registers.
    ('bank pages taken as 4 KiB',
     'bankOffset = Layout->ContextBase + (UINT64)Bank * Layout->PageSize;',
     'bankOffset = Layout->ContextBase + (UINT64)Bank * MMU500_PAGE_4K;'),
    ('global pages one power too few',
     'Layout->GlobalPages = 1U << (((Sidr1 >> 28) & 7U) + 1U);',
     'Layout->GlobalPages = 1U << ((Sidr1 >> 28) & 7U);'),
    ('PAGESIZE read the wrong way round',
     'Layout->PageSize = (Sidr1 & MMU500_SIDR1_PAGESIZE) ? MMU500_PAGE_64K : MMU500_PAGE_4K;',
     'Layout->PageSize = (Sidr1 & MMU500_SIDR1_PAGESIZE) ? MMU500_PAGE_4K : MMU500_PAGE_64K;'),
    ('bank page may end past the IORT length',
     'if (bankOffset + Layout->PageSize > Span) {',
     'if (bankOffset > Span) {'),
    ('bank NUMCB accepted',
     'if (Bank >= Layout->ContextCount) {',
     'if (Bank > Layout->ContextCount) {'),
    ('more banks than pages accepted',
     'if (!Layout->ContextCount || Layout->ContextCount > Layout->GlobalPages) {',
     'if (!Layout->ContextCount) {'),
    ('CBAR type from the wrong bits',
     '#define MMU500_CBAR_TYPE(value) (((value) >> 16) & 3U)',
     '#define MMU500_CBAR_TYPE(value) (((value) >> 15) & 3U)'),
    ('SCTLR.M from the wrong bit',
     '(Value & MMU500_SCTLR_M) ? L"M 1, translation on" : L"M 0, translation off"',
     '(Value & 2U) ? L"M 1, translation on" : L"M 0, translation off"'),
    ('FSR TF from the wrong bit',
     '__AppendFlag(Text, &used, Value, 1U << 1, L"TF");',
     '__AppendFlag(Text, &used, Value, 1U << 2, L"TF");'),
    ('TCR named as stage 1 for stage 2',
     'if (DiagnosticsMmu500BankTypeOf(Cbar) == DiagnosticsMmu500BankStage2) {\n        __Append(Text, &used, L", SL0 ");',
     'if (DiagnosticsMmu500BankTypeOf(Cbar) != DiagnosticsMmu500BankStage2) {\n        __Append(Text, &used, L", SL0 ");'),
    ('revision list ignored',
     'if (gMmu500Revisions[index] == revision) {',
     'if (gMmu500Revisions[index] != revision) {'),
    ('revision major from the wrong bits',
     '__AppendNumber(Text, &used, revision >> 4);',
     '__AppendNumber(Text, &used, revision >> 3);'),
    # The walk setup.
    ('walk ignores SCTLR.M',
     'if (!(Bank->Sctlr & MMU500_SCTLR_M)) {',
     'if (0) {'),
    ('walk takes AArch32 tables',
     'if (!(Bank->Cba2r & MMU500_CBA2R_VA64)) {',
     'if (0) {'),
    ('walk takes any granule',
     'if (MMU500_TCR_TG0(Bank->Tcr) != MMU500_TCR_TG0_4K) {',
     'if (0) {'),
    ('TG0 from the wrong bits',
     '#define MMU500_TCR_TG0(value)   (((value) >> 14) & 3U)',
     '#define MMU500_TCR_TG0(value)   (((value) >> 12) & 3U)'),
    ('stage 2 start level off by one',
     'Walk->StartLevel = 2U - sl0;',
     'Walk->StartLevel = 3U - sl0;'),
    ('stage 1 level count rounded down',
     '+ WALK_LEVEL_BITS - 1U) / WALK_LEVEL_BITS;',
     ') / WALK_LEVEL_BITS;'),
    ('stage 2 concatenated tables refused',
     'WALK_LEVEL_BITS + (Walk->Stage == DiagnosticsWalkStage2 ? WALK_CONCATENATED_BITS : 0U)) {',
     'WALK_LEVEL_BITS) {'),
    ('walk ignores EPD0',
     'if (Bank->Tcr & MMU500_TCR_EPD0) {',
     'if (0) {'),
    ('root keeps the ASID bits',
     'Walk->Root = Bank->Ttbr0 & WALK_TTBR_MASK & ~(rootBytes - 1U);',
     'Walk->Root = Bank->Ttbr0 & ~(rootBytes - 1U);'),
    # The table walk.
    ('walk ignores the input range',
     '    if (Input >> Walk->InputBits) {',
     '    if (0) {'),
    ('walk index cut to 9 bits at the start level',
     'index = (Input >> shift) & ((1ULL << bits) - 1U);',
     'index = (Input >> shift) & ((1ULL << bits) - 1U) & 511U;'),
    ('next table keeps the upper bits',
     '            table = entry & WALK_ADDRESS_MASK;',
     '            table = entry & ~3ULL;'),
    ('block entry taken at level 3',
     '((entry & WALK_TYPE_MASK) == WALK_TYPE_BLOCK && (level == 1U || level == 2U))',
     '((entry & WALK_TYPE_MASK) == WALK_TYPE_BLOCK)'),
    ('block output loses the offset',
     'Result->Output = (entry & WALK_ADDRESS_MASK & ~(Result->Bytes - 1U)) | (Input & (Result->Bytes - 1U));',
     'Result->Output = entry & WALK_ADDRESS_MASK;'),
    ('stage 2 read alone taken as read/write',
     'if ((Entry & WALK_S2_READ) && (Entry & WALK_S2_WRITE)) {',
     'if (Entry & WALK_S2_READ) {'),
    ('stage 1 APTable ignored',
     'if (WriteRefused || (Entry & WALK_S1_READ_ONLY)) {',
     'if (Entry & WALK_S1_READ_ONLY) {'),
    ('access flag ignored',
     'Result->AccessFlag = (entry & WALK_ACCESS_FLAG) ? 1U : 0U;',
     'Result->AccessFlag = 1U;'),
    ('one-to-one decided wrongly',
     'Result->Output == Input ? L" (one-to-one), "',
     'Result->Output >= Input ? L" (one-to-one), "'),
    ('readable RAM may run past its range',
     'return Address + Length - 1U - range.Base < range.Bytes;',
     'return TRUE;'),
    ('readable RAM takes reserved memory',
     'if (!DiagnosticsMemoryDescriptorAt(Map, Address, &range) || !__IsRam(range.Type)) {',
     'if (!DiagnosticsMemoryDescriptorAt(Map, Address, &range)) {'),
    # The walk addresses.
    ('lowest conventional takes any RAM',
     'if (descriptor->Type == EfiConventionalMemory &&',
     'if (TRUE &&'),
    ('first above 4 GiB not clamped',
     'above4G = descriptor->PhysicalStart < 0x100000000ULL ? 0x100000000ULL : descriptor->PhysicalStart;',
     'above4G = descriptor->PhysicalStart;'),
    ('middle of the largest range not page aligned',
     '((summary.LargestConventionalBytes / 2U) & ~(UINT64)(EFI_PAGE_SIZE - 1U));',
     '(summary.LargestConventionalBytes / 2U);'),
    # The survey and its lists.
    ('survey counts invalid slots',
     'if (!__SlotIsValid(Smrs[slot], S2crs[slot], extendedIds)) {',
     'if (0 && extendedIds) {'),
    ('survey counts banks wrongly',
     'if (!Survey->BankStreams[S2crs[slot] & 0xffU]++) {',
     'if (Survey->BankStreams[S2crs[slot] & 0xffU]++) {'),
    ('survey ignores extended IDs',
     'return (Scr0 & MMU500_SCR0_EXIDENABLE) && (Sidr0 & MMU500_SIDR0_EXIDS);',
     'return FALSE;'),
    ('survey line holds one entry too many',
     'while (*Cursor < Count && entries < DIAGNOSTICS_SURVEY_PER_LINE) {',
     'while (*Cursor < Count && entries <= DIAGNOSTICS_SURVEY_PER_LINE) {'),
    ('survey line lists invalid slots',
     'if (!__SlotIsValid(smr, s2cr, extendedIds)) {',
     'if (0) {'),
    ('survey line columns shifted',
     'while (used < 1U + SURVEY_ENTRY_WIDTH * entries) {',
     'while (used < SURVEY_ENTRY_WIDTH * entries) {'),
    ('bank line holds four banks',
     'entries < 3U) {',
     'entries < 4U) {'),
    ('bank line lists unused banks',
     '        if (!Survey->BankStreams[bank]) {\n            continue;',
     '        if (0) {\n            continue;'),
    ('GITS_TYPER ITT size without the plus one',
     '__AppendNumber(Text, &used, (UINT32)((Value >> 4) & 0xfU) + 1);',
     '__AppendNumber(Text, &used, (UINT32)((Value >> 4) & 0xfU));'),
    ('GITS_TYPER device bits from the event ID field',
     '__AppendNumber(Text, &used, (UINT32)((Value >> 13) & 0x1fU) + 1);',
     '__AppendNumber(Text, &used, (UINT32)((Value >> 8) & 0x1fU) + 1);'),
    ('GITS_TYPER PTA from the wrong bit',
     '    if (Value & (1ULL << 19)) {\n        __Append(Text, &used, L", PTA");',
     '    if (Value & (1ULL << 18)) {\n        __Append(Text, &used, L", PTA");'),
    ('GITS_TYPER CIDbits without CIL',
     '    if (Value & (1ULL << 36)) {\n        __Append(Text, &used, L", CIDbits ");',
     '    if ((Value >> 32) & 0xfU) {\n        __Append(Text, &used, L", CIDbits ");'),
    ('GITS_BASER type 0 described as a table',
     '    if (((Value >> 56) & 7U) == 0) {\n        __Append(Text, &used, L"unused");',
     '    if (0) {\n        __Append(Text, &used, L"unused");'),
    ('GITS_BASER indirect from the valid bit',
     '    if (Value & (1ULL << 62)) {\n        __AppendWord(Text, &used, L"indirect");',
     '    if (Value & (1ULL << 63)) {\n        __AppendWord(Text, &used, L"indirect");'),
    ('GITS_BASER page size 3 read as reserved',
     'static CONST CHAR16* pages[] = { L"4K", L"16K", L"64K", L"64K" };',
     'static CONST CHAR16* pages[] = { L"4K", L"16K", L"64K", L"?" };'),
    ('GITS_BASER page count without the plus one',
     '__AppendNumber(Text, &used, (UINT32)(Value & 0xffU) + 1);\n}',
     '__AppendNumber(Text, &used, (UINT32)(Value & 0xffU));\n}'),
    # The input pages (stage N0): the address table.
    ('input: core_2x of wrap 2 at the wrong offset',
     'INPUT_GCC_BASE + 0xC52F0U },',
     'INPUT_GCC_BASE + 0xC52F4U },'),
    ('input: TLMM pages 256 bytes apart',
     '(DIAGNOSTICS_INPUT_TLMM_BASE + DIAGNOSTICS_INPUT_TLMM_PAGE * (gpio) + (offset))',
     '(DIAGNOSTICS_INPUT_TLMM_BASE + 0x100U * (gpio) + (offset))'),
    ('input: keyboard interrupt configuration at the status register',
     'INPUT_TLMM(67, 0x8) },',
     'INPUT_TLMM(67, 0xC) },'),
    ('input: PDC IRQ_CFG from the enable bank',
     '#define INPUT_PDC_CFG(pin)       (INPUT_PDC_BASE + 0x110U + 4U * (pin))',
     '#define INPUT_PDC_CFG(pin)       (INPUT_PDC_BASE + 0x10U + 4U * (pin))'),
    ('input: touchpad PDC pin off by one',
     'L"TCPD GPIO 3",  INPUT_PDC_CFG(115) },',
     'L"TCPD GPIO 3",  INPUT_PDC_CFG(116) },'),
    ('input: I2C1 engine at the next engine',
     '#define INPUT_I2C1_BASE          0x00B80000ULL',
     '#define INPUT_I2C1_BASE          0x00B84000ULL'),
    ('input: PDC configuration counted as an engine register',
     '        case DiagnosticsInputPdcConfig:\n            return DiagnosticsInputPdc;',
     '            return DiagnosticsInputPdc;'),
    # The read plan.
    ('input: GPIO 90 not reserved',
     ' || Gpio == 65U || Gpio == 90U;',
     ' || Gpio == 65U;'),
    ('input: reserved pin page of the address not checked',
     'return !DiagnosticsInputPinReserved((UINT32)(offset / DIAGNOSTICS_INPUT_TLMM_PAGE));',
     'return offset < DIAGNOSTICS_INPUT_TLMM_SIZE;'),
    ('input: address outside the TLMM accepted',
     '        Register->Address - DIAGNOSTICS_INPUT_TLMM_BASE >= DIAGNOSTICS_INPUT_TLMM_SIZE) {',
     '        0) {'),
    ('input: reserved pin rule skipped',
     'if (Block == DiagnosticsInputPins && !__InputPinAllowed(row)) {',
     'if (Block == DiagnosticsInputPins && !__InputPinAllowed(row) && 0) {'),
    ('input: engines read without the clock rule',
     'DiagnosticsInputEngineClocking(Table, Count, Clocks, row->Subject) != DiagnosticsInputClocked)) {',
     '0)) {'),
    ('input: a clock that is off counts as on',
     '        if (Clocks->Value[index] & GCC_CBCR_CLK_OFF) {\n            return DiagnosticsInputClockIsOff;',
     '        if (0) {\n            return DiagnosticsInputClockIsOff;'),
    ('input: a clock that was not read counts as on',
     '        if (Clocks->State[index] != DiagnosticsInputRead) {\n            return DiagnosticsInputClockNotRead;',
     '        if (0) {\n            return DiagnosticsInputClockNotRead;'),
    ('input: an engine without clocks counts as clocked',
     'return clocks ? DiagnosticsInputClocked : DiagnosticsInputNoClocks;',
     'return clocks + 1U ? DiagnosticsInputClocked : DiagnosticsInputNoClocks;'),
    ('input: CLK_OFF from bit 30',
     '#define GCC_CBCR_CLK_OFF           (1U << 31)',
     '#define GCC_CBCR_CLK_OFF           (1U << 30)'),
    ('input: PDC version rule skipped',
     'if (row->Kind == DiagnosticsInputPdcConfig && !__InputPdcLayoutKnown(Table, Count, Reads)) {',
     'if (row->Kind == DiagnosticsInputPdcConfig && !__InputPdcLayoutKnown(Table, Count, Reads) && 0) {'),
    ('input: PDC version with all bits set accepted',
     'Reads->State[index] == DiagnosticsInputRead && Reads->Value[index] != MAX_UINT32 &&',
     'Reads->State[index] == DiagnosticsInputRead &&'),
    ('input: PDC 3.1 taken as the 3.2 layout',
     '#define PDC_VERSION_3_2            0x00030200U',
     '#define PDC_VERSION_3_2            0x00030100U'),
    ('input: announce after the read',
     '        Announce(Context, row);\n        Reads->Value[index] = Read(Context, row);',
     '        Reads->Value[index] = Read(Context, row);\n        Announce(Context, row);'),
    ('input: no announce',
     '        Announce(Context, row);\n',
     ''),
    ('input: rows of other blocks read',
     '        if (DiagnosticsInputBlockOf(row->Kind) != Block) {\n            continue;\n        }\n        Reads->State',
     '        if (0) {\n            continue;\n        }\n        Reads->State'),
    # The decoders and the answer lines.
    ('input: pin function three bits wide',
     '#define TLMM_CTL_FUNCTION(value)   (((value) >> 2) & 0xfU)',
     '#define TLMM_CTL_FUNCTION(value)   (((value) >> 2) & 0x7U)'),
    ('input: drive strength without the plus one',
     '(TLMM_CTL_DRIVE(Value) + 1U) * 2U',
     'TLMM_CTL_DRIVE(Value) * 2U'),
    ('input: output enable from bit 8',
     '#define TLMM_CTL_OUTPUT            (1U << 9)',
     '#define TLMM_CTL_OUTPUT            (1U << 8)'),
    ('input: pull names swapped',
     '{ L"no pull", L"pull down", L"keeper", L"pull up" }',
     '{ L"no pull", L"keeper", L"pull down", L"pull up" }'),
    ('input: eGPIO owner from the present bit',
     '#define TLMM_CTL_EGPIO_ENABLE      (1U << 12)',
     '#define TLMM_CTL_EGPIO_ENABLE      (1U << 11)'),
    ('input: pin level from the output bit',
     '#define TLMM_IO_IN                 (1U << 0)',
     '#define TLMM_IO_IN                 (1U << 1)'),
    ('input: interrupt detection from the polarity bit',
     '#define TLMM_INTR_DETECTION(value) (((value) >> 2) & 3U)',
     '#define TLMM_INTR_DETECTION(value) (((value) >> 1) & 3U)'),
    ('input: level polarity swapped',
     '(Value & TLMM_INTR_POLARITY_HIGH) ? L"level high" : L"level low"',
     '(Value & TLMM_INTR_POLARITY_HIGH) ? L"level low" : L"level high"'),
    ('input: interrupt target of the apps processor wrong',
     '#define TLMM_INTR_TARGET_APPS      3U',
     '#define TLMM_INTR_TARGET_APPS      4U'),
    ('input: HW_CTL from bit 2',
     '#define GCC_CBCR_HW_CTL            (1U << 1)',
     '#define GCC_CBCR_HW_CTL            (1U << 2)'),
    ('input: PDC enable from the GPIO mask bit',
     '#define PDC_CFG_ENABLE             (1U << 3)',
     '#define PDC_CFG_ENABLE             (1U << 4)'),
    ('input: PDC falling edge type wrong',
     '#define PDC_TYPE_EDGE_FALLING      2U',
     '#define PDC_TYPE_EDGE_FALLING      3U'),
    ('input: PDC rising edge taken as usable',
     'return type == PDC_TYPE_LEVEL_LOW || type == PDC_TYPE_EDGE_FALLING || type == PDC_TYPE_EDGE_BOTH;',
     'return type == PDC_TYPE_LEVEL_LOW || type == PDC_TYPE_EDGE_FALLING || type == PDC_TYPE_EDGE_BOTH ||\n        type == PDC_TYPE_EDGE_RISING;'),
    ('input: disabled PDC pin taken as usable',
     'if (Value == MAX_UINT32 || !(Value & PDC_CFG_ENABLE)) {',
     'if (Value == MAX_UINT32) {'),
    ('input: PDC value with all bits set taken as usable',
     'if (Value == MAX_UINT32 || !(Value & PDC_CFG_ENABLE)) {',
     'if (!(Value & PDC_CFG_ENABLE)) {'),
    ('input: unread PDC pin ignored by the I9 answer',
     '        if (Reads->State[index] != DiagnosticsInputRead) {\n            return DiagnosticsInputPdcNotKnown;',
     '        if (0) {\n            return DiagnosticsInputPdcNotKnown;'),
    ('input: level high taken to an edge at the GIC',
     'if (type == PDC_TYPE_LEVEL_LOW || type == PDC_TYPE_LEVEL_HIGH) {',
     'if (type == PDC_TYPE_LEVEL_LOW) {'),
    ('input: any function taken as the I2C function',
     'if (TLMM_CTL_FUNCTION(control) == 1) {',
     'if (TLMM_CTL_FUNCTION(control) != 0) {'),
    ('input: GENI protocol from the wrong bits',
     '#define GENI_PROTOCOL(value)       (((value) >> 8) & 0xffU)',
     '#define GENI_PROTOCOL(value)       (((value) >> 4) & 0xffU)'),
    ('input: FIFO interface bit wrong',
     '#define GENI_FIFO_IF_DISABLE       (1U << 0)',
     '#define GENI_FIFO_IF_DISABLE       (1U << 1)'),
    ('input: FIFO depth always eight bits wide',
     '#define GENI_FIFO_DEPTH(value)     (((value) >> 16) & 0x3fU)',
     '#define GENI_FIFO_DEPTH(value)     (((value) >> 16) & 0xffU)'),
    ('input: FIFO width from the wrong bits',
     '#define GENI_FIFO_WIDTH(value)     (((value) >> 24) & 0x3fU)',
     '#define GENI_FIFO_WIDTH(value)     (((value) >> 23) & 0x3fU)'),
    ('input: second command bit wrong',
     '#define GENI_S_CMD_ACTIVE          (1U << 12)',
     '#define GENI_S_CMD_ACTIVE          (1U << 11)'),
    # The PMIC pages (stage 0 of docs/x2-pmic-design.md): the addresses.
    ('pmic: bus 0 line at GSIV 779',
     '    { 0, 1,  778 },',
     '    { 0, 1,  779 },'),
    ('pmic: PDC pin 73 for bus 2',
     '    { 2, 72, 580 }',
     '    { 2, 73, 580 }'),
    ('pmic: RT_STS at the latched status register',
     '0x1310U, L"PON RT_STS" }',
     '0x1318U, L"PON RT_STS" }'),
    ('pmic: debounce read from the PON block',
     '0x0871U, L"PBS DBC_CTL" }',
     '0x1371U, L"PBS DBC_CTL" }'),
    ('pmic: APID count mask 12 bits',
     '#define PMIC_ARB_COUNT_MASK        0x1FFFU',
     '#define PMIC_ARB_COUNT_MASK        0xFFFU'),
    ('pmic: PPID mask 12 bits',
     '#define PMIC_ENTRY_PPID(value)     ((value) & 0x1FFFU)',
     '#define PMIC_ENTRY_PPID(value)     ((value) & 0xFFFU)'),
    ('pmic: owner EE from four bits',
     '#define PMIC_OWNER_EE(value)       ((value) & 7U)',
     '#define PMIC_OWNER_EE(value)       ((value) & 0xFU)'),
    ('pmic: owner register by the kept index',
     'DIAGNOSTICS_PMIC_OWNERS + 4U * Block->Apid[index]));',
     'DIAGNOSTICS_PMIC_OWNERS + 4U * index));'),
    ('pmic: ACC_ENABLE at IRQ_STATUS',
     '#define PMIC_ACC_ENABLE            0x100U',
     '#define PMIC_ACC_ENABLE            0x104U'),
    ('pmic: summary word per APID',
     '4U * (Interrupt->Apid / 32U));',
     '4U * Interrupt->Apid);'),
    ('pmic: observer channel of EE 1',
     '*Address = DIAGNOSTICS_PMIC_OBSERVER + (UINT64)PMIC_OBSERVER_EE_SIZE * PMIC_EE +',
     '*Address = DIAGNOSTICS_PMIC_OBSERVER + (UINT64)PMIC_OBSERVER_EE_SIZE * 1U +'),
    ('pmic: ICFGR words of 32 IDs',
     'GICD_ICFGR_FIRST, 16U, Lines->Trigger);',
     'GICD_ICFGR_FIRST, 32U, Lines->Trigger);'),
    ('pmic: edge bit of the wrong ID',
     '#define GICD_ICFGR_EDGE(id)        (1U << (2U * ((id) % 16U) + 1U))',
     '#define GICD_ICFGR_EDGE(id)        (1U << (2U * ((id) % 16U)))'),
    ('pmic: a shared GIC word read twice',
     '        if (earlier < line) {\n            Values[line] = Values[earlier];',
     '        if (0) {\n            Values[line] = Values[earlier];'),
    # The rules.
    ('pmic: write channel read for an APID of another EE',
     '        pon->Owner[index] != PMIC_EE) {\n        return FALSE;',
     '        0) {\n        return FALSE;'),
    ('pmic: write channel read before the owner was read',
     'if (index == DIAGNOSTICS_PMIC_KEPT || pon->OwnerState[index] != DiagnosticsPmicStepDone ||',
     'if (index == DIAGNOSTICS_PMIC_KEPT ||'),
    ('pmic: the first APID used for reads',
     '            chosen = index;\n',
     '            chosen = 0;\n'),
    ('pmic: no poll limit',
     'for (poll = 0; poll < DIAGNOSTICS_PMIC_POLL_LIMIT; poll++) {',
     'for (poll = 0; poll < MAX_UINT32; poll++) {'),
    ('pmic: one poll too many',
     'for (poll = 0; poll < DIAGNOSTICS_PMIC_POLL_LIMIT; poll++) {',
     'for (poll = 0; poll <= DIAGNOSTICS_PMIC_POLL_LIMIT; poll++) {'),
    ('pmic: Part B without the version check',
     '        DiagnosticsPmicArbiterOf(Core->Version) == DiagnosticsPmicArbiterOther) {\n'
     '        return DiagnosticsPmicPartBNoVersion;',
     '        0) {\n        return DiagnosticsPmicPartBNoVersion;'),
    ('pmic: Part B without a PON APID',
     'if (Map->State != DiagnosticsPmicStepDone || !Map->Pon.Found) {',
     'if (Map->State != DiagnosticsPmicStepDone) {'),
    ('pmic: transfer without the Part B check',
     'if (DiagnosticsPmicPartBCheck(Core, Map) != DiagnosticsPmicPartBAllowed) {\n        return DiagnosticsPmicNotAllowed;',
     'if (0) {\n        return DiagnosticsPmicNotAllowed;'),
    ('pmic: version 9 taken as 8',
     'if ((Version >> 28) != (PMIC_ARB_V8 >> 28)) {',
     'if (Version < PMIC_ARB_V8) {'),
    ('pmic: APID table read for an unknown version',
     '        DiagnosticsPmicArbiterOf(Core->Version) == DiagnosticsPmicArbiterOther) {\n        return;\n    }\n    count',
     '        0) {\n        return;\n    }\n    count'),
    ('pmic: APID table read past the limit',
     '    if (count > DIAGNOSTICS_PMIC_APID_LIMIT) {\n        count = DIAGNOSTICS_PMIC_APID_LIMIT;',
     '    if (0) {\n        count = DIAGNOSTICS_PMIC_APID_LIMIT;'),
    ('pmic: write opcode in the command',
     '#define PMIC_COMMAND_EXT_READL     1U',
     '#define PMIC_COMMAND_EXT_READL     0U'),
    ('pmic: two bytes in the command',
     'return PMIC_COMMAND_OPCODE(PMIC_COMMAND_EXT_READL) | PMIC_COMMAND_ADDRESS(Register);',
     'return PMIC_COMMAND_OPCODE(PMIC_COMMAND_EXT_READL) | PMIC_COMMAND_ADDRESS(Register) | 1U;'),
    ('pmic: register byte at bit 3',
     '#define PMIC_COMMAND_ADDRESS(reg)  (((reg) & 0xFFU) << 4)',
     '#define PMIC_COMMAND_ADDRESS(reg)  (((reg) & 0xFFU) << 3)'),
    ('pmic: any command allowed',
     'return (Command & ~PMIC_COMMAND_ADDRESS_MASK) == PMIC_COMMAND_OPCODE(PMIC_COMMAND_EXT_READL);',
     'return TRUE;'),
    ('pmic: command allowed at any channel offset',
     'if (offset % PMIC_OBSERVER_CHANNEL != PMIC_CMD) {',
     'if (offset % PMIC_OBSERVER_CHANNEL != PMIC_CMD && 0) {'),
    ('pmic: command allowed for another EE',
     'Address - DIAGNOSTICS_PMIC_OBSERVER >= PMIC_OBSERVER_EE_SIZE) {',
     '0) {'),
    ('pmic: command written to STATUS',
     'if (!Access->WriteCommand(Access->Context, channel + PMIC_CMD, command)) {',
     'if (!Access->WriteCommand(Access->Context, channel + PMIC_STATUS, command)) {'),
    ('pmic: command below TPL_HIGH_LEVEL',
     'previous = Access->Raise(Access->Context, TPL_HIGH_LEVEL);',
     'previous = Access->Raise(Access->Context, TPL_NOTIFY);'),
    ('pmic: data read after an error',
     '    if (result == DiagnosticsPmicDone) {\n        *Value = ',
     '    if (1) {\n        *Value = '),
    ('pmic: version 8.5 status bits for version 8',
     'if (Arbiter == DiagnosticsPmicArbiterV8p5) {',
     'if (Arbiter != DiagnosticsPmicArbiterOther) {'),
    ('pmic: version 8.5 denied from bit 2',
     '#define PMIC_V8P5_STATUS_DENIED    (1U << 5)',
     '#define PMIC_V8P5_STATUS_DENIED    (1U << 2)'),
    ('pmic: PDC pins read below 3.2',
     'if (Lines->PdcVersion == MAX_UINT32 || Lines->PdcVersion < PDC_VERSION_3_2) {',
     'if (Lines->PdcVersion == MAX_UINT32) {'),
    # The decoders and the answers.
    ('pmic: power key from bit 0',
     '#define PON_KEY_BIT                (1U << 7)',
     '#define PON_KEY_BIT                (1U << 0)'),
    ('pmic: three bit debounce for PON generation 3',
     'if (Subtype != MAX_UINT32 && Subtype < PON_SUBTYPE_GEN2_PRIMARY) {',
     'if (Subtype != MAX_UINT32) {'),
    ('pmic: a key still down taken as confirmed',
     '    if (Watch->Last & PON_KEY_BIT) {\n        return DiagnosticsPmicKeyStillDown;',
     '    if (0) {\n        return DiagnosticsPmicKeyStillDown;'),
    ('pmic: a key down before the watch taken as confirmed',
     '    if (Watch->KeyUp & PON_KEY_BIT) {',
     '    if (0) {'),
    ('pmic: PDC level low taken as Linux',
     'if ((value & PDC_CFG_ENABLE) && PDC_CFG_TYPE(value) == PDC_TYPE_LEVEL_HIGH) {',
     'if (value & PDC_CFG_ENABLE) {'),
    ('pmic: table changes not counted',
     'changes += MapBefore->Entries[index] != MapAfter->Entries[index];',
     'changes += 0;'),
)

# These calls write a register. Apart from ALLOWED_WRITE they must not appear
# in the files that hold the pages.
WRITE_CALLS = re.compile(r'\b(Mmio(Write|Or|And|AndThenOr)(8|16|32|64)|MmioBitField(Write|Or|And|AndThenOr)'
                         r'(8|16|32|64)|IoWrite(8|16|32|64)|MmioWriteBuffer(8|16|32|64))\s*\(')
READ_ONLY_SOURCES = ('boot/uefi/arm64/diagnostics.c', 'boot/uefi/diagnostics-data.c', 'boot/uefi/diagnostics.c')

# The one register write of the pages: the read command of the PMIC pages'
# Part B (__PmicWriteCommand), right after the check of its address and
# value. It must occur exactly once, in this form.
ALLOWED_WRITE = ('boot/uefi/arm64/diagnostics.c',
                 '    if (!DiagnosticsPmicCommandAllowed(Address, Command)) {\n'
                 '        return FALSE;\n'
                 '    }\n'
                 '    MmioWrite32((UINTN)Address, Command);\n')

# Each mutation adds a write to one of READ_ONLY_SOURCES, or drops the check
# of the allowed write. The check of write_check must find it.
WRITE_MUTATIONS = (
    ('a write in the input read',
     'boot/uefi/arm64/diagnostics.c',
     '    value = MmioRead32((UINTN)Register->Address);\n',
     '    value = MmioRead32((UINTN)Register->Address);\n    MmioWrite32((UINTN)Register->Address, value);\n'),
    ('a read-modify-write in the data code',
     'boot/uefi/diagnostics-data.c',
     '        Reads->Value[index] = Read(Context, row);\n',
     '        Reads->Value[index] = Read(Context, row);\n        MmioOr32((UINTN)row->Address, 1U);\n'),
    ('a second write in the PMIC command',
     'boot/uefi/arm64/diagnostics.c',
     '    MmioWrite32((UINTN)Address, Command);\n',
     '    MmioWrite32((UINTN)Address, Command);\n    MmioWrite32((UINTN)Address + 8U, 0U);\n'),
    ('the PMIC command written without its check',
     'boot/uefi/arm64/diagnostics.c',
     '    if (!DiagnosticsPmicCommandAllowed(Address, Command)) {\n        return FALSE;\n    }\n'
     '    MmioWrite32((UINTN)Address, Command);\n',
     '    MmioWrite32((UINTN)Address, Command);\n'),
    ('a write to ACC_ENABLE in the data code',
     'boot/uefi/diagnostics-data.c',
     '    Interrupt->State = DiagnosticsPmicStepDone;\n',
     '    Interrupt->State = DiagnosticsPmicStepDone;\n    MmioWrite32((UINTN)channel + PMIC_ACC_ENABLE, 0U);\n'),
)


def write_check(texts):
    """Returns the files of texts (path to text) that call a register write
    other than ALLOWED_WRITE, or where ALLOWED_WRITE is missing, changed or
    there twice."""
    writers = []
    for path, text in texts.items():
        if path == ALLOWED_WRITE[0]:
            if text.count(ALLOWED_WRITE[1]) != 1:
                writers.append(path)
                continue
            text = text.replace(ALLOWED_WRITE[1], '')
        if WRITE_CALLS.search(text):
            writers.append(path)
    return writers


def build_and_run(args, root, binary):
    """Builds the test program from the tree at root and runs it. Returns the
    exit code of the program, or None when it did not build."""
    build = subprocess.run(
        [args.clang, '--target=aarch64-linux-gnu', '-fuse-ld=lld', '-nostdlib', '-static',
         '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fshort-wchar',
         '-mgeneral-regs-only', '-ffunction-sections', '-fdata-sections',
         '-Wl,--gc-sections', '-Wl,-e,_start', '-O2', '-Wall', '-Werror',
         '-I' + str(ROOT / 'boot/include'), '-I' + str(ROOT / 'boot/uefi/include'),
         '-I' + str(args.edk2_source / 'MdePkg/Include'),
         '-I' + str(args.edk2_source / 'MdePkg/Include/AArch64'),
         str(root / TEST), '-o', str(binary)])
    if build.returncode != 0:
        return None
    run = subprocess.run([args.qemu_user, str(binary)], timeout=30)
    return run.returncode


def write_mutation_check():
    """Adds a register write to each read-only source in turn and expects
    write_check to find it. Returns the mutations it did not find."""
    texts = {path: (ROOT / path).read_text() for path in READ_ONLY_SOURCES}
    failures = []
    for name, path, before, after in WRITE_MUTATIONS:
        if texts[path].count(before) != 1:
            failures.append(f'{name}: the text to change occurs {texts[path].count(before)} times')
            continue
        mutant = dict(texts)
        mutant[path] = texts[path].replace(before, after)
        if path in write_check(mutant):
            print(f'mutation caught: {name}', flush=True)
        else:
            failures.append(f'{name}: the write check still passes')
    return failures


def mutation_check(args):
    source = (ROOT / SOURCE).read_text()
    failures = write_mutation_check()
    with tempfile.TemporaryDirectory() as directory:
        tree = Path(directory)
        (tree / 'boot/uefi').mkdir(parents=True)
        (tree / 'testing/arm64-boot').mkdir(parents=True)
        shutil.copy2(ROOT / TEST, tree / TEST)
        for name, before, after in MUTATIONS:
            if source.count(before) != 1:
                failures.append(f'{name}: the text to change occurs {source.count(before)} times')
                continue
            (tree / SOURCE).write_text(source.replace(before, after))
            code = build_and_run(args, tree, tree / 'mutant')
            if code is None:
                failures.append(f'{name}: the mutant does not build')
            elif code == 0:
                failures.append(f'{name}: the test still passes')
            else:
                print(f'mutation caught: {name} (exit {code})', flush=True)
    if failures:
        print('\n'.join(failures), file=sys.stderr)
        raise SystemExit(f'{len(failures)} of {len(MUTATIONS) + len(WRITE_MUTATIONS)} mutations not caught')
    print(f'all {len(MUTATIONS) + len(WRITE_MUTATIONS)} mutations caught', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--edk2-source', type=Path, required=True,
                        help='EDK2 source tree for the MdePkg headers')
    parser.add_argument('--clang', default='clang')
    parser.add_argument('--qemu-user', default='qemu-aarch64')
    parser.add_argument('--build', type=Path, help='Directory for the test program; a temporary one otherwise')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    args.edk2_source = args.edk2_source.resolve()

    writers = write_check({path: (ROOT / path).read_text() for path in READ_ONLY_SOURCES})
    if writers:
        raise SystemExit(f'register writes other than the PMIC read command in: {", ".join(writers)}')

    with tempfile.TemporaryDirectory() as directory:
        build = args.build.resolve() if args.build else Path(directory)
        build.mkdir(parents=True, exist_ok=True)
        code = build_and_run(args, ROOT, build / 'diagnostics_test')
        if code != 0:
            raise SystemExit(f'diagnostics_test failed (exit {code}); the exit code is 1 + the failed line % 250')
    if args.mutation_check:
        mutation_check(args)


if __name__ == '__main__':
    main()
