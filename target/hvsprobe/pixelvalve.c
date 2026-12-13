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
 * Read-only board check of the display hardware (hvsprobe): the pixel
 * valves. A pixel valve sends the picture of one scaler channel out with
 * the display's timing. Its mode registers hold that timing: the active
 * pixels and lines, and the front porch, sync and back porch around them.
 */

#include "hvsprobe.h"

// Each mode register holds two 16-bit fields: bits 31:16 and bits 15:0.
#define __HIGH_HALF(value) ((value) >> 16)
#define __LOW_HALF(value)  ((value) & 0xFFFFU)

bool
HvsProbePixelValveRead(
    _In_  const struct HvsProbeWindow*        window,
    _Out_ struct HvsProbePixelValveRegisters* registers)
{
    const struct {
        uint32_t  Offset;
        uint32_t* Value;
    } reads[] = {
        { HVSPROBE_PV_CONTROL,  &registers->Control },
        { HVSPROBE_PV_VCONTROL, &registers->VControl },
        { HVSPROBE_PV_HORZA,    &registers->HorzA },
        { HVSPROBE_PV_HORZB,    &registers->HorzB },
        { HVSPROBE_PV_VERTA,    &registers->VertA },
        { HVSPROBE_PV_VERTB,    &registers->VertB },
        { HVSPROBE_PV_INTEN,    &registers->InterruptEnable },
        { HVSPROBE_PV_STAT,     &registers->Status },
        { HVSPROBE_PV_HACT_ACT, &registers->ActivePixels }
    };

    // The window is checked once for all offsets, so a pixel valve is read
    // in full or not at all.
    if (window->Length < HVSPROBE_PV_LAST_REGISTER + sizeof(uint32_t)) {
        return false;
    }

    for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++) {
        if (!HvsProbeWindowRead(window, reads[i].Offset, reads[i].Value)) {
            return false;
        }
    }
    return true;
}

static const char*
__ClockName(
    _In_ uint32_t clock)
{
    switch (clock) {
        case 0: return "dsi";
        case 1: return "dpi/smi/hdmi";
        case 2: return "vec";
        default: return "unknown";
    }
}

void
HvsProbePixelValveDescribe(
    _In_ const struct HvsProbeLog*                 log,
    _In_ uint64_t                                  physicalBase,
    _In_ const struct HvsProbePixelValveRegisters* registers)
{
    uint32_t clock = (registers->Control >> HVSPROBE_PV_CONTROL_CLOCK_SHIFT) & HVSPROBE_PV_CONTROL_CLOCK_MASK;
    uint32_t format = (registers->Control >> HVSPROBE_PV_CONTROL_FORMAT_SHIFT) & HVSPROBE_PV_CONTROL_FORMAT_MASK;

    HvsProbeWrite(log, "pixel valve at 0x%llx: control 0x%08x (enabled %u, clock %u %s, format %u), "
        "vcontrol 0x%08x (video %u, continuous %u, interlace %u), interrupts 0x%08x, status 0x%08x",
        (unsigned long long)physicalBase, registers->Control,
        (registers->Control & HVSPROBE_PV_CONTROL_EN) != 0 ? 1U : 0U, clock, __ClockName(clock), format,
        registers->VControl, (registers->VControl & HVSPROBE_PV_VCONTROL_VIDEN) != 0 ? 1U : 0U,
        (registers->VControl & HVSPROBE_PV_VCONTROL_CONTINUOUS) != 0 ? 1U : 0U,
        (registers->VControl & HVSPROBE_PV_VCONTROL_INTERLACE) != 0 ? 1U : 0U,
        registers->InterruptEnable, registers->Status);

    HvsProbeWrite(log, "pixel valve at 0x%llx: horizontal active %u front %u sync %u back %u, "
        "vertical active %u front %u sync %u back %u, hact_act %u",
        (unsigned long long)physicalBase,
        __LOW_HALF(registers->HorzB), __HIGH_HALF(registers->HorzB),
        __LOW_HALF(registers->HorzA), __HIGH_HALF(registers->HorzA),
        __LOW_HALF(registers->VertB), __HIGH_HALF(registers->VertB),
        __LOW_HALF(registers->VertA), __HIGH_HALF(registers->VertA),
        registers->ActivePixels);
}
