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
 * What the power system call test (system_power_test.c) shares with the
 * translation units of the hooks (system_power_psci.c, system_power_x86.c).
 * Only fixed-size C types are used, so neither side needs the other's
 * kernel headers.
 */

#ifndef __SYSTEM_POWER_TEST_H__
#define __SYSTEM_POWER_TEST_H__

#include <stddef.h>
#include <stdint.h>

// The steps the doubles record, in the order they happen.
enum Step {
    StepCapabilityVerify = 1,
    StepHaltOthers,
    StepWaitForHalted,
    StepLogPanicMode,
    StepInterruptDisable,
    StepPsciCall,
    StepAcpiPrepare,
    StepAcpiEnter,
    StepAcpiReset,
    StepPortWrite,
    StepProcessorHalt
};

// Records a step. Defined in system_power_test.c.
void TestStep(enum Step step);

// The PSCI call double. Conduit is copied into g_arm64Platform.PsciConduit
// by TestPsciApply. Result is what the call returns. Arguments are the
// function ID and the three arguments of the last call.
struct TestPsci {
    unsigned int Conduit;
    int64_t      Result;
    uint64_t     Arguments[4];
};
extern struct TestPsci g_testPsci;
void TestPsciApply(void);

// The ACPICA and port I/O doubles of the x86 hook. Results are ACPI_STATUS
// values. BusyReads is how many reads of port 0x64 still report the
// keyboard controller as busy.
struct TestX86 {
    int       AcpiAvailable;
    uint32_t  PrepareResult;
    uint32_t  ResetResult;
    uint8_t   SleepState;
    uintptr_t PortWrites[8][2];
    int       PortWriteCount;
    size_t    BusyReads;
};
extern struct TestX86 g_testX86;
// How many port reads one wait of the hook makes.
extern const size_t g_testX86PortReadsPerWait;

#endif //!__SYSTEM_POWER_TEST_H__
