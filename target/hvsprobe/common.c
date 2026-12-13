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
 * Read-only board check of the display hardware (hvsprobe): log lines, the
 * kind of a node, and the checked read of one register.
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hvsprobe.h"

/**
 * @brief The compatibles the probe knows. The manifest (hvsprobe.yaml) lists
 * the same strings. The pixel valves are the ones that feed HDMI: 2 and 4 on
 * the BCM2711, 0 and 1 on the BCM2712.
 */
static const struct {
    const char*           Compatible;
    enum HvsProbeNodeKind Kind;
} g_nodeKinds[] = {
    { "brcm,bcm2711-hvs",         HvsProbeNodeScaler5 },
    { "brcm,bcm2712-hvs",         HvsProbeNodeScaler6 },
    { "brcm,bcm2711-pixelvalve2", HvsProbeNodePixelValve },
    { "brcm,bcm2711-pixelvalve4", HvsProbeNodePixelValve },
    { "brcm,bcm2712-pixelvalve0", HvsProbeNodePixelValve },
    { "brcm,bcm2712-pixelvalve1", HvsProbeNodePixelValve },
    { "brcm,bcm2712-iommu",       HvsProbeNodeIommuUnit },
    { "brcm,bcm2712-iommuc",      HvsProbeNodeIommuCache }
};

static enum HvsProbeNodeKind
__KindOfString(
    _In_ const char* compatible)
{
    for (size_t i = 0; i < sizeof(g_nodeKinds) / sizeof(g_nodeKinds[0]); i++) {
        if (!strcmp(compatible, g_nodeKinds[i].Compatible)) {
            return g_nodeKinds[i].Kind;
        }
    }
    return HvsProbeNodeUnknown;
}

enum HvsProbeNodeKind
HvsProbeNodeKindFind(
    _In_ const char* compatibles,
    _In_ size_t      length)
{
    enum HvsProbeNodeKind kind;
    const char*           end;
    size_t                offset = 0;

    // Each string must end inside the list, so strcmp stays inside it.
    while (offset < length) {
        end = memchr(compatibles + offset, 0, length - offset);
        if (end == NULL) {
            break;
        }

        kind = __KindOfString(compatibles + offset);
        if (kind != HvsProbeNodeUnknown) {
            return kind;
        }
        offset = (size_t)(end - compatibles) + 1;
    }
    return HvsProbeNodeUnknown;
}

void
HvsProbeWrite(
    _In_ const struct HvsProbeLog* log,
    _In_ const char*               format,
    ...)
{
    char    line[HVSPROBE_LINE_BYTES + 1];
    size_t  prefix = sizeof(HVSPROBE_PREFIX) - 1;
    va_list arguments;

    // vsnprintf cuts a longer text and always ends it with a NUL byte.
    memcpy(line, HVSPROBE_PREFIX, prefix);
    va_start(arguments, format);
    (void)vsnprintf(line + prefix, sizeof(line) - prefix, format, arguments);
    va_end(arguments);
    log->Write(log->Context, line);
}

bool
HvsProbeWindowRead(
    _In_  const struct HvsProbeWindow* window,
    _In_  uint32_t                     offset,
    _Out_ uint32_t*                    valueOut)
{
    // A register is 4 bytes at an offset that is a multiple of 4, and all
    // of it must lie inside the window.
    if ((offset % sizeof(uint32_t)) != 0 || (uint64_t)offset + sizeof(uint32_t) > window->Length) {
        return false;
    }
    *valueOut = window->Read(window->Context, offset);
    return true;
}
