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
 * translation units of the hooks (system_power_psci.c, system_power_x86.c,
 * system_power_rpi.c).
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
    StepSleepValues,
    StepAcpiReset,
    StepPortWrite,
    StepProcessorHalt,
    StepPmWrite,
    StepPmRead,
    StepSleepRegisters,
    StepCacheFlush,
    StepIommuUnitsStop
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

// The doubles of the x86 hook. SleepValuesResult (AcpiSleepValuesGet),
// ResetResult (AcpiResetRegisterWrite) and SleepRegistersResult
// (AcpiSleepStateEnter) are oserr_t values. BusyReads is how many
// reads of port 0x64 still report the keyboard controller as busy.
struct TestX86 {
    int       AcpiAvailable;
    uint32_t  SleepValuesResult;
    uint32_t  ResetResult;
    uint32_t  SleepRegistersResult;
    uint8_t   SleepState;
    uintptr_t PortWrites[8][2];
    int       PortWriteCount;
    size_t    BusyReads;
};
extern struct TestX86 g_testX86;
// How many port reads one wait of the hook makes.
extern const size_t g_testX86PortReadsPerWait;

// The power management block of the Raspberry Pi hook. Registers is the
// block as the hook sees it after Arm64MapDevice. Writes holds the offset and
// value of each register write, in order. Mapped and MappedLength are the
// physical range the hook mapped, MapCount how often it mapped. FailMap makes
// the mapping fail.
#define TEST_PM_REGISTERS 10
struct TestPm {
    uint32_t Registers[TEST_PM_REGISTERS];
    uint32_t Writes[8][2];
    int      WriteCount;
    uint64_t Reads;
    uint64_t Mapped;
    uint64_t MappedLength;
    int      MapCount;
    int      FailMap;
};
extern struct TestPm g_testPm;

// Parses the tree in a DTB file and passes it to RpiPowerInitialize. Returns
// its result. The status is OS_EUNKNOWN when the file cannot be parsed.
uint32_t TestRpiInitialize(const char* path);

// Forgets the power management block, as a tree without one would.
void TestRpiForget(void);

// The steps of the watchdog reset, how many reads of PM_RSTC it makes before
// it gives up, and the register offsets.
extern const uint64_t g_testPmWaitReads;

#endif //!__SYSTEM_POWER_TEST_H__
