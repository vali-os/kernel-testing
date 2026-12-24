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
 * The caller of inhibit and uninhibit (caller.c).
 */

#ifndef __SYSLOGD_TEST_CALLER_H__
#define __SYSLOGD_TEST_CALLER_H__

#include <os/osdefs.h>

/**
 * @brief The security context of a caller, as the kernel of Vali gives it.
 * @param caller An enum MachineCaller.
 */
const void*
MachineCallerContext(
    _In_ int caller);

#endif //!__SYSLOGD_TEST_CALLER_H__
