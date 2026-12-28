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
 *
 * Makes the kernel use the memory of a program, built only with VALI_X86_SMEP_SELFTEST.
 *
 * A fast interrupt handler runs in kernel mode. The kernel runs its own copy of the handler,
 * on a page that is no page of a program. The rest of the driver is only mapped in the driver
 * process, as pages of a program. So the handler gets the address of a function there, and
 * calls it. On a CPU with SMEP the first instruction must fault, and the kernel stops with a
 * line that names the address. On a CPU without SMEP the function runs, sets a flag and
 * returns. testing/x86_smep_boot.py boots both.
 *
 * The address means the same only while the driver process is the current one. The machine
 * must have one core for that. The driver raises the interrupt itself, and the CPU takes it at
 * the next instruction. With more cores the interrupt can arrive on a core that runs another
 * process, so the test refuses to run there.
 */

#ifndef __EDU_PROGRAM_ACCESS_H__
#define __EDU_PROGRAM_ACCESS_H__

#include <ddk/io.h>
#include <os/osdefs.h>
#include <stdatomic.h>

// What the kernel does with the memory of the driver. EDU_PROGRAM_ACCESS is set to one of
// these for the build. A read, which SMAP stops, can become the next one.
#define EDU_PROGRAM_ACCESS_CALL 1

#if defined(EDU_PROGRAM_ACCESS) && EDU_PROGRAM_ACCESS != EDU_PROGRAM_ACCESS_CALL
#error "program-access.h: this kind of access is not written yet"
#endif

typedef void (*ProgramFunction_t)(void);

/**
 * @brief Shared between the driver and its fast handler.
 * Address - What the handler uses at the next interrupt, or 0 for nothing. The handler sets
 *           it back to 0 after the access.
 */
struct ProgramAccess {
    _Atomic(uintptr_t) Address;
};

/**
 * @brief Raises one interrupt whose handler calls a function of the driver, and logs what
 * came of it. Does not return on a CPU with SMEP.
 *
 * @param access    The memory that the handler of the enabled interrupt was given.
 * @param registers The acquired registers of the EDU device.
 * @return OS_EOK when the function has run, OS_ENOTSUPPORTED with more than one core, or
 *         OS_ETIMEOUT when the handler did not finish. Errors are logged.
 */
oserr_t
ProgramAccessRun(
    _In_ struct ProgramAccess* access,
    _In_ DeviceIo_t*           registers);

#endif //!__EDU_PROGRAM_ACCESS_H__
