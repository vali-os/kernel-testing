/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Read-only board check of the display hardware (hvsprobe): the IOMMU units
 * of the BCM2712 and their shared cache unit. Section 3 of
 * docs/bcm2712-iommu-design.md describes the registers.
 */

#include "hvsprobe.h"

// The physical addresses of the units' windows in the shipped BCM2712
// board trees (/axi/iommu@5100, @5200, @5280 and /axi/iommuc@5b00).
static const struct {
    uint64_t    PhysicalBase;
    const char* Name;
} g_unitNames[] = {
    { 0x1000005100ULL, "iommu2" },
    { 0x1000005200ULL, "iommu4" },
    { 0x1000005280ULL, "iommu5" },
    { 0x1000005B00ULL, "iommuc" }
};

const char*
HvsProbeIommuName(
    _In_ uint64_t physicalBase)
{
    for (size_t i = 0; i < sizeof(g_unitNames) / sizeof(g_unitNames[0]); i++) {
        if (g_unitNames[i].PhysicalBase == physicalBase) {
            return g_unitNames[i].Name;
        }
    }
    return "iommu";
}

bool
HvsProbeIommuRead(
    _In_  const struct HvsProbeWindow*   window,
    _Out_ struct HvsProbeIommuRegisters* registers)
{
    const struct {
        uint32_t  Offset;
        uint32_t* Value;
    } reads[] = {
        { HVSPROBE_IOMMU_CONTROL,      &registers->Control },
        { HVSPROBE_IOMMU_TABLE_BASE,   &registers->TableBase },
        { HVSPROBE_IOMMU_HITS,         &registers->Hits },
        { HVSPROBE_IOMMU_MISSES,       &registers->Misses },
        { HVSPROBE_IOMMU_STALLS,       &registers->Stalls },
        { HVSPROBE_IOMMU_ADDRESS_CAP,  &registers->AddressCap },
        { HVSPROBE_IOMMU_SHOOT_DOWN,   &registers->ShootDown },
        { HVSPROBE_IOMMU_BYPASS_START, &registers->BypassStart },
        { HVSPROBE_IOMMU_BYPASS_END,   &registers->BypassEnd },
        { HVSPROBE_IOMMU_MISC,         &registers->Misc },
        { HVSPROBE_IOMMU_DEFAULT_PAGE, &registers->DefaultPage },
        { HVSPROBE_IOMMU_VIOLATION,    &registers->Violation },
        { HVSPROBE_IOMMU_DEBUG_INFO,   &registers->DebugInfo }
    };

    // The window is checked once for all offsets, so a unit is read in
    // full or not at all.
    if (window->Length < HVSPROBE_IOMMU_WINDOW_BYTES) {
        return false;
    }

    for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++) {
        if (!HvsProbeWindowRead(window, reads[i].Offset, reads[i].Value)) {
            return false;
        }
    }
    return true;
}

void
HvsProbeIommuDecodeDebugInfo(
    _In_  uint32_t                       value,
    _Out_ struct HvsProbeIommuDebugInfo* info)
{
    info->Version = HVSPROBE_IOMMU_INFO_VERSION(value);
    info->VirtualWidth = HVSPROBE_IOMMU_INFO_VA_WIDTH(value);
    info->PhysicalWidth = HVSPROBE_IOMMU_INFO_PA_WIDTH(value);
    info->BigPageWidth = HVSPROBE_IOMMU_INFO_BIG_WIDTH(value);
    info->SuperPageWidth = HVSPROBE_IOMMU_INFO_SUPER_WIDTH(value);
    info->Bypass4M = (value & HVSPROBE_IOMMU_INFO_BYPASS_4M) != 0;
    info->Bypass = (value & HVSPROBE_IOMMU_INFO_BYPASS) != 0;
}

static unsigned int
__Bit(
    _In_ uint32_t value,
    _In_ uint32_t bit)
{
    return (value >> bit) & 1U;
}

static unsigned int
__IsSet(
    _In_ uint32_t value,
    _In_ uint32_t mask)
{
    return (value & mask) != 0 ? 1U : 0U;
}

// Logs the four bits of one kind of fault: the sticky flag first, then the
// exception, interrupt and abort enables, as "flag/exception/interrupt/abort".
static void
__DescribeFaults(
    _In_ const struct HvsProbeLog* log,
    _In_ const char*               name,
    _In_ uint32_t                  control)
{
    HvsProbeWrite(log, "%s faults (flag/exception/interrupt/abort): write violation %u/%u/%u/%u, "
        "invalid entry %u/%u/%u/%u, cap exceeded %u/%u/%u/%u",
        name,
        __Bit(control, HVSPROBE_IOMMU_CTRL_WRITE_VIOLATION + 3U), __Bit(control, HVSPROBE_IOMMU_CTRL_WRITE_VIOLATION),
        __Bit(control, HVSPROBE_IOMMU_CTRL_WRITE_VIOLATION + 1U),
        __Bit(control, HVSPROBE_IOMMU_CTRL_WRITE_VIOLATION + 2U),
        __Bit(control, HVSPROBE_IOMMU_CTRL_PT_INVALID + 3U), __Bit(control, HVSPROBE_IOMMU_CTRL_PT_INVALID),
        __Bit(control, HVSPROBE_IOMMU_CTRL_PT_INVALID + 1U), __Bit(control, HVSPROBE_IOMMU_CTRL_PT_INVALID + 2U),
        __Bit(control, HVSPROBE_IOMMU_CTRL_CAP_EXCEEDED + 3U), __Bit(control, HVSPROBE_IOMMU_CTRL_CAP_EXCEEDED),
        __Bit(control, HVSPROBE_IOMMU_CTRL_CAP_EXCEEDED + 1U),
        __Bit(control, HVSPROBE_IOMMU_CTRL_CAP_EXCEEDED + 2U));
}

void
HvsProbeIommuDescribe(
    _In_ const struct HvsProbeLog*            log,
    _In_ const char*                          name,
    _In_ uint64_t                             physicalBase,
    _In_ const struct HvsProbeIommuRegisters* registers)
{
    struct HvsProbeIommuDebugInfo info;
    uint32_t                      control = registers->Control;
    uint64_t                      capEnd;

    HvsProbeWrite(log, "%s at 0x%llx: control 0x%08x, enable %u, stats %u, tlb clear %u, stats clear %u, "
        "tlb clearing %u, bypass bit %u, invalid entry check %u, other bits 0x%x",
        name, (unsigned long long)physicalBase, control,
        __IsSet(control, HVSPROBE_IOMMU_CTRL_ENABLE), __IsSet(control, HVSPROBE_IOMMU_CTRL_STATS_ENABLE),
        __IsSet(control, HVSPROBE_IOMMU_CTRL_TLB_CLEAR), __IsSet(control, HVSPROBE_IOMMU_CTRL_STATS_CLEAR),
        __IsSet(control, HVSPROBE_IOMMU_CTRL_TLB_CLEARING), __IsSet(control, HVSPROBE_IOMMU_CTRL_BYPASS),
        __IsSet(control, HVSPROBE_IOMMU_CTRL_PT_INVALID_EN), control & ~HVSPROBE_IOMMU_CTRL_KNOWN);
    __DescribeFaults(log, name, control);

    // The cap holds the last 256 MiB unit below the end of the window, so
    // the end is one unit above it.
    capEnd = ((uint64_t)(registers->AddressCap & HVSPROBE_IOMMU_VALUE_MASK) + 1U) << HVSPROBE_IOMMU_CAP_SHIFT;
    HvsProbeWrite(log, "%s table base 0x%08x (page address 0x%llx), address cap 0x%08x (on %u, end 0x%llx)",
        name, registers->TableBase, (unsigned long long)registers->TableBase << HVSPROBE_IOMMU_PAGE_SHIFT,
        registers->AddressCap, __IsSet(registers->AddressCap, HVSPROBE_IOMMU_ENABLE_BIT),
        (unsigned long long)capEnd);

    HvsProbeWrite(log, "%s bypass start 0x%08x (on %u, invert %u), bypass end 0x%08x (on %u, value 0x%x), "
        "misc 0x%08x (single table %u)",
        name, registers->BypassStart, __IsSet(registers->BypassStart, HVSPROBE_IOMMU_ENABLE_BIT),
        __IsSet(registers->BypassStart, HVSPROBE_IOMMU_INVERT_BIT), registers->BypassEnd,
        __IsSet(registers->BypassEnd, HVSPROBE_IOMMU_ENABLE_BIT), registers->BypassEnd & HVSPROBE_IOMMU_VALUE_MASK,
        registers->Misc, __IsSet(registers->Misc, HVSPROBE_IOMMU_SINGLE_TABLE));

    HvsProbeWrite(log, "%s default page 0x%08x (on %u, page address 0x%llx), violation address 0x%08x, "
        "shoot down 0x%08x (busy %u)",
        name, registers->DefaultPage, __IsSet(registers->DefaultPage, HVSPROBE_IOMMU_ENABLE_BIT),
        (unsigned long long)(registers->DefaultPage & HVSPROBE_IOMMU_VALUE_MASK) << HVSPROBE_IOMMU_PAGE_SHIFT,
        registers->Violation, registers->ShootDown, __IsSet(registers->ShootDown, HVSPROBE_IOMMU_ENABLE_BIT));

    HvsProbeIommuDecodeDebugInfo(registers->DebugInfo, &info);
    HvsProbeWrite(log, "%s debug info 0x%08x: version %u, va width %u, pa width %u, big page width %u, "
        "super page width %u, bypass 4M %u, bypass %u",
        name, registers->DebugInfo, info.Version, info.VirtualWidth, info.PhysicalWidth, info.BigPageWidth,
        info.SuperPageWidth, info.Bypass4M ? 1U : 0U, info.Bypass ? 1U : 0U);

    HvsProbeWrite(log, "%s counters: hits %u, misses %u, stalls %u",
        name, registers->Hits, registers->Misses, registers->Stalls);
}

bool
HvsProbeCacheDescribe(
    _In_ const struct HvsProbeLog*    log,
    _In_ const struct HvsProbeWindow* window)
{
    uint32_t control;

    if (!HvsProbeWindowRead(window, HVSPROBE_CACHE_CONTROL, &control)) {
        return false;
    }

    HvsProbeWrite(log, "%s at 0x%llx: control 0x%08x, enable %u, flush %u, flushing %u, other bits 0x%x",
        HvsProbeIommuName(window->PhysicalBase), (unsigned long long)window->PhysicalBase, control,
        __IsSet(control, HVSPROBE_CACHE_ENABLE), __IsSet(control, HVSPROBE_CACHE_FLUSH),
        __IsSet(control, HVSPROBE_CACHE_FLUSHING),
        control & ~(HVSPROBE_CACHE_ENABLE | HVSPROBE_CACHE_FLUSH | HVSPROBE_CACHE_FLUSHING));
    return true;
}
