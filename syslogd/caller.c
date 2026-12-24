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
 * The caller of inhibit and uninhibit. This file is built for Vali's identities, as
 * main.c of syslogd is. The display service of the machine reads the ones of the host.
 */

#include <gracht/server.h>
#include <os/types/capabilities.h>
#include "caller.h"

static struct gracht_security_context g_callers[] = {
    { .source = GRACHT_SECURITY_KERNEL, .principal = 9, .capabilities = CAPABILITY_CONSOLE_INHIBIT },
    { .source = GRACHT_SECURITY_KERNEL, .principal = 10,
      .capabilities = CAPABILITY_ALL & ~(uint32_t)CAPABILITY_CONSOLE_INHIBIT }
};

const void*
MachineCallerContext(
    _In_ int caller)
{
    return &g_callers[caller];
}
