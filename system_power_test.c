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
 * Host test for the power system call. Run it through system_power_test.py,
 * which builds it three times with ASan and UBSan:
 * - POWER_HOOK_PSCI: the shared code (kernel/api/power.c) with the generic
 *   AArch64 hook (kernel/arch/aarch64/common/power-psci.c), built in
 *   system_power_psci.c.
 * - POWER_HOOK_X86: the shared code with the x86 hook
 *   (kernel/arch/x86/power/power.c), built in system_power_x86.c.
 * - POWER_HOOK_RPI: the shared code with the Raspberry Pi hook
 *   (kernel/arch/aarch64/rpi/power.c), built in system_power_rpi.c with the
 *   real device tree code. The runner passes RPI_FIRMWARE_DIR, the bundled
 *   Raspberry Pi trees, and RPI_FIXTURE_DIR, small trees it builds.
 * Each hook is its own translation unit, as the AArch64 and x86 kernel
 * headers cannot be included together.
 *
 * Doubles replace the capability check, the core halting, the log, the stop of
 * the IOMMU units, the PSCI call, the kernel's ACPI register writers and port
 * I/O. Each double records a step (TestStep), so the test can check the order
 * of the steps. ArchProcessorHalt never returns in the kernel. Here it jumps
 * back to the test.
 */

#if defined(POWER_HOOK_PSCI) + defined(POWER_HOOK_X86) + defined(POWER_HOOK_RPI) != 1
#error "Define exactly one of POWER_HOOK_PSCI, POWER_HOOK_X86 and POWER_HOOK_RPI"
#endif

#ifndef POWER_SOURCE
#define POWER_SOURCE "../kernel/api/power.c"
#endif

#include POWER_SOURCE
#include "system_power_test.h"

#if defined(POWER_HOOK_PSCI) || defined(POWER_HOOK_RPI)
#include <vboot/vboot.h>
#else
#include <firmware/acpi/acpi.h>
#endif

#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

#define MAX_STEPS 64
#define MAX_LOGS  16
#define LOG_SIZE  256

static enum Step g_steps[MAX_STEPS];
static int       g_stepCount;
static char      g_logs[MAX_LOGS][LOG_SIZE];
static int       g_logCount;
static jmp_buf   g_halted;

// What the doubles answer.
static oserr_t        g_capabilityResult;
static Capabilities_t g_capabilityAsked;
static oserr_t        g_waitResult;

void
TestStep(
    _In_ enum Step step)
{
    CHECK(g_stepCount < MAX_STEPS);
    g_steps[g_stepCount++] = step;
}

// Position of the first step of a kind, or -1.
static int
__StepAt(
    _In_ enum Step step)
{
    for (int i = 0; i < g_stepCount; i++) {
        if (g_steps[i] == step) {
            return i;
        }
    }
    return -1;
}

static int
__StepCount(
    _In_ enum Step step)
{
    int count = 0;
    for (int i = 0; i < g_stepCount; i++) {
        count += g_steps[i] == step;
    }
    return count;
}

static int
__Logged(
    _In_ const char* text)
{
    for (int i = 0; i < g_logCount; i++) {
        if (strstr(g_logs[i], text) != NULL) {
            return 1;
        }
    }
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// Doubles of the kernel.

oserr_t
CapabilityVerify(
    _In_ Capabilities_t capabilities)
{
    TestStep(StepCapabilityVerify);
    g_capabilityAsked = capabilities;
    return g_capabilityResult;
}

uuid_t ArchProcessorCoreId(void) { return 2; }
Thread_t* ThreadCurrentForCore(uuid_t coreId) { CHECK(coreId == 2); return (Thread_t*)&g_steps; }
const char* ThreadName(Thread_t* thread) { CHECK(thread == (Thread_t*)&g_steps); return "powertest"; }
uuid_t ThreadHandle(Thread_t* thread) { CHECK(thread == (Thread_t*)&g_steps); return 7; }
uuid_t GetCurrentMemorySpaceHandle(void) { return 12; }

int
ProcessorHaltOthers(void)
{
    TestStep(StepHaltOthers);
    return 3;
}

oserr_t
ProcessorWaitForOthersHalted(
    _In_ unsigned int timeoutMs)
{
    CHECK(timeoutMs > 0);
    TestStep(StepWaitForHalted);
    return g_waitResult;
}

void
LogEnterPanicMode(void)
{
    TestStep(StepLogPanicMode);
}

void
DMAIOMMUBootUnitsStop(void)
{
    TestStep(StepIommuUnitsStop);
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;
    (void)level;

    CHECK(g_logCount < MAX_LOGS);
    va_start(arguments, format);
    vsnprintf(g_logs[g_logCount++], LOG_SIZE, format, arguments);
    va_end(arguments);
}

irqstate_t
ArchIrqStateDisable(void)
{
    TestStep(StepInterruptDisable);
    return 0;
}

void
ArchProcessorHalt(void)
{
    TestStep(StepProcessorHalt);
    longjmp(g_halted, 1);
}

/////////////////////////////////////////////////////////////////////////////
// Cases.

static void
__Reset(void)
{
    memset(g_steps, 0, sizeof(g_steps));
    memset(g_logs, 0, sizeof(g_logs));
    g_stepCount = 0;
    g_logCount = 0;
    g_capabilityResult = OS_EOK;
    g_capabilityAsked = 0;
    g_waitResult = OS_EOK;
#if defined(POWER_HOOK_PSCI) || defined(POWER_HOOK_RPI)
    memset(&g_testPsci, 0, sizeof(g_testPsci));
    memset(g_testPsci.Arguments, 0xff, sizeof(g_testPsci.Arguments));
    g_testPsci.Conduit = VBOOT_PSCI_HVC;
    g_testPsci.Result = -1;
    TestPsciApply();
#endif
#ifdef POWER_HOOK_RPI
    memset(&g_testPm, 0, sizeof(g_testPm));
#endif
#ifdef POWER_HOOK_X86
    memset(&g_testX86, 0, sizeof(g_testX86));
    g_testX86.AcpiAvailable = ACPI_AVAILABLE;
    g_testX86.SleepValuesResult = OS_EOK;
    g_testX86.ResetResult = OS_EOK;
    g_testX86.SleepRegistersResult = OS_EOK;
#endif
}

// Makes the call with a kind the kernel goes through with. The call never
// returns, so the test only gets back through the halt.
static void
__CallUntilHalt(
    _In_ enum OSSystemPowerKind kind)
{
    if (setjmp(g_halted) == 0) {
        (void)ScSystemPower(kind);
        printf("ScSystemPower returned instead of halting\n");
        exit(1);
    }
    CHECK(__StepCount(StepProcessorHalt) == 1);
}

// The checks every accepted call shares: the capability was checked, the
// other cores were asked to halt and waited for, the log went to panic mode,
// the IOMMU units were turned off once, and only then did the platform hook
// act. The call ends in a halt.
static void
__CheckSharedOrder(
    _In_ enum Step firstHookStep)
{
    CHECK(g_capabilityAsked == CAPABILITY_POWER_CONTROL);
    CHECK(__StepAt(StepCapabilityVerify) == 0);
    CHECK(__StepAt(StepHaltOthers) > __StepAt(StepCapabilityVerify));
    CHECK(__StepAt(StepWaitForHalted) > __StepAt(StepHaltOthers));
    CHECK(__StepAt(StepLogPanicMode) > __StepAt(StepWaitForHalted));
    CHECK(__StepAt(StepIommuUnitsStop) > __StepAt(StepLogPanicMode));
    CHECK(__StepAt(firstHookStep) > __StepAt(StepIommuUnitsStop));
    CHECK(__StepCount(StepIommuUnitsStop) == 1);
    CHECK(g_steps[g_stepCount - 1] == StepProcessorHalt);
    CHECK(__Logged("3 other core(s) asked to halt"));
}

static void
__TestRefusedCalls(void)
{
    // Kinds other than power-off and reboot are refused before anything else.
    __Reset();
    CHECK(ScSystemPower((enum OSSystemPowerKind)0) == OS_EINVALPARAMS);
    CHECK(ScSystemPower((enum OSSystemPowerKind)3) == OS_EINVALPARAMS);
    CHECK(g_stepCount == 0);

    // Without the capability nothing is halted and the caller gets the error.
    __Reset();
    g_capabilityResult = OS_EPERMISSIONS;
    CHECK(ScSystemPower(OSSYSTEMPOWER_OFF) == OS_EPERMISSIONS);
    CHECK(g_capabilityAsked == CAPABILITY_POWER_CONTROL);
    CHECK(g_stepCount == 1 && g_steps[0] == StepCapabilityVerify);
    CHECK(__Logged("ScSystemPower: the power-off asked by memory space 12 was refused"));
    puts("system power: invalid kinds and a missing capability are refused");
}

#ifdef POWER_HOOK_PSCI
static void
__TestPsci(void)
{
    // Power-off: SYSTEM_OFF with no arguments, interrupts disabled first.
    // Firmware that answers NOT_SUPPORTED leaves the core halted.
    __Reset();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    __CheckSharedOrder(StepInterruptDisable);
    CHECK(__StepAt(StepPsciCall) > __StepAt(StepInterruptDisable));
    CHECK(g_testPsci.Arguments[0] == 0x84000008ULL);
    CHECK(g_testPsci.Arguments[1] == 0 && g_testPsci.Arguments[2] == 0 && g_testPsci.Arguments[3] == 0);
    CHECK(__Logged("ScSystemPower: power-off asked by thread powertest (7) of memory space 12"));
    CHECK(__Logged("PSCI SYSTEM_OFF failed: -1"));
    CHECK(__Logged("could not do the power-off: 8, halting"));

    // Reboot: SYSTEM_RESET. Another firmware error gives OS_EUNKNOWN.
    __Reset();
    g_testPsci.Result = -3;
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    __CheckSharedOrder(StepInterruptDisable);
    CHECK(g_testPsci.Arguments[0] == 0x84000009ULL);
    CHECK(g_testPsci.Arguments[1] == 0 && g_testPsci.Arguments[2] == 0 && g_testPsci.Arguments[3] == 0);
    CHECK(__Logged("PSCI SYSTEM_RESET failed: -3"));
    CHECK(__Logged("could not do the reboot: 1, halting"));

    // SMC is a call method too.
    __Reset();
    g_testPsci.Conduit = VBOOT_PSCI_SMC;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(__StepCount(StepPsciCall) == 1);

    // Without a call method nothing is sent to the firmware, and the core
    // still halts.
    __Reset();
    g_testPsci.Conduit = 0;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    CHECK(__StepCount(StepPsciCall) == 0 && __StepCount(StepInterruptDisable) == 0);
    CHECK(__Logged("describes no PSCI call method, so SYSTEM_RESET cannot be sent"));
    CHECK(__Logged("could not do the reboot: 8, halting"));

    // Cores that do not halt in time are logged, and the call goes on.
    __Reset();
    g_waitResult = OS_ETIMEOUT;
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(__Logged("not every core halted within"));
    CHECK(__StepCount(StepPsciCall) == 1);
    CHECK(ArchPlatformPower((enum OSSystemPowerKind)0) == OS_EINVALPARAMS);
    puts("system power: PSCI SYSTEM_OFF and SYSTEM_RESET, no call method, a core that does not halt");
}
#endif

#ifdef POWER_HOOK_RPI
#define __PM_RSTC_INDEX (0x1c / 4)
#define __PM_RSTS_INDEX (0x20 / 4)

// The value of PM_RSTC before the reset. The two WRCFG bits (0x30) are set,
// so the test sees them cleared, and the other bits must stay.
#define __RSTC_BEFORE   0x00000132U

// The value of PM_RSTS before the power-off: the reset value of QEMU's model
// (0x1000) and one more bit. Both must stay.
#define __RSTS_BEFORE   0x00001040U

static const char*
__TreePath(
    _In_ const char* directory,
    _In_ const char* name)
{
    static char path[1024];

    snprintf(path, sizeof(path), "%s/%s", directory, name);
    return path;
}

// Finds and maps the power management block of the Raspberry Pi 4 tree.
static void
__LoadPi4(void)
{
    TestRpiForget();
    CHECK(TestRpiInitialize(__TreePath(RPI_FIRMWARE_DIR, "bcm2711-rpi-4-b.dtb")) == OS_EOK);
    g_testPm.Registers[__PM_RSTC_INDEX] = __RSTC_BEFORE;
    g_testPm.Registers[__PM_RSTS_INDEX] = __RSTS_BEFORE;
}

static void
__TestRpiTrees(void)
{
    // The Pi 4 tree: "brcm,bcm2711-pm", "brcm,bcm2835-pm-wdt" at bus address
    // 0x7e100000, which the ranges of /soc put at CPU address 0xfe100000.
    // Only the registers up to PM_WDOG are mapped.
    __Reset();
    __LoadPi4();
    CHECK(g_testPm.MapCount == 1 && g_testPm.Mapped == 0xfe100000ULL && g_testPm.MappedLength == 0x28);

    // The Pi 5 tree has "brcm,bcm2712-pm" only, and resets through PSCI.
    __Reset();
    TestRpiForget();
    CHECK(TestRpiInitialize(__TreePath(RPI_FIRMWARE_DIR, "bcm2712-rpi-5-b.dtb")) == OS_ENOENT);
    CHECK(g_testPm.MapCount == 0);
    CHECK(__Logged("has no power management block"));

    // The small trees of the runner. "brcm,bcm2835-pm" is found too, through
    // a bus whose ranges move it from 0x100000 to 0x20100000.
    __Reset();
    CHECK(TestRpiInitialize(__TreePath(RPI_FIXTURE_DIR, "pm.dtb")) == OS_EOK);
    CHECK(g_testPm.MapCount == 1 && g_testPm.Mapped == 0x20100000ULL && g_testPm.MappedLength == 0x28);

    // A disabled block, and a tree without one, are not used.
    __Reset();
    TestRpiForget();
    CHECK(TestRpiInitialize(__TreePath(RPI_FIXTURE_DIR, "disabled.dtb")) == OS_ENOENT);
    CHECK(TestRpiInitialize(__TreePath(RPI_FIXTURE_DIR, "missing.dtb")) == OS_ENOENT);
    CHECK(g_testPm.MapCount == 0);

    // A range too short for PM_WDOG, and a bus without ranges, are refused
    // before anything is mapped.
    __Reset();
    CHECK(TestRpiInitialize(__TreePath(RPI_FIXTURE_DIR, "short.dtb")) == OS_EINVALPARAMS);
    CHECK(__Logged("too short for PM_WDOG"));
    CHECK(TestRpiInitialize(__TreePath(RPI_FIXTURE_DIR, "no-ranges.dtb")) != OS_EOK);
    CHECK(g_testPm.MapCount == 0);

    // A mapping that fails leaves no block behind, so a reset is not
    // supported then.
    __Reset();
    g_testPm.FailMap = 1;
    CHECK(TestRpiInitialize(__TreePath(RPI_FIRMWARE_DIR, "bcm2711-rpi-4-b.dtb")) == OS_EOOM);
    g_testPsci.Conduit = 0;
    TestPsciApply();
    CHECK(ArchPlatformPower(OSSYSTEMPOWER_REBOOT) == OS_ENOTSUPPORTED);
    CHECK(g_testPm.WriteCount == 0);
    puts("system power: the Raspberry Pi power management block in the device tree");
}

// The reset of the Raspberry Pi 4 without PSCI: the watchdog of the power
// management block, as the Linux driver bcm2835_wdt does it.
static void
__TestRpiWatchdog(void)
{
    __Reset();
    __LoadPi4();
    g_testPsci.Conduit = 0;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    __CheckSharedOrder(StepInterruptDisable);
    CHECK(__StepCount(StepPsciCall) == 0);

    // Interrupts off, then PM_WDOG gets the password and 10 ticks, then
    // PM_RSTC is read and written back with the password and a full reset.
    CHECK(__StepAt(StepPmWrite) > __StepAt(StepInterruptDisable));
    CHECK(g_testPm.WriteCount == 2);
    CHECK(g_testPm.Writes[0][0] == 0x24 && g_testPm.Writes[0][1] == 0x5a00000aU);
    CHECK(__StepAt(StepPmRead) > __StepAt(StepPmWrite));
    CHECK(g_testPm.Writes[1][0] == 0x1c && g_testPm.Writes[1][1] == 0x5a000122U);

    // The fake block never resets, so the wait gives up after its reads.
    CHECK(g_testPm.Reads == 1 + g_testPmWaitReads);
    CHECK(__Logged("the watchdog did not reset the machine"));
    CHECK(__Logged("could not do the reboot: 6, halting"));
    puts("system power: the Raspberry Pi 4 watchdog reset");
}

static void
__TestRpiPowerOff(void)
{
    // The Pi 4 tree marks the block as "system-power-controller". Without
    // PSCI the power-off sets boot partition 63 in PM_RSTS, with the
    // password and the bits that were there, and then resets through the
    // watchdog as a reboot does. The firmware then halts.
    __Reset();
    __LoadPi4();
    g_testPsci.Conduit = 0;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    __CheckSharedOrder(StepInterruptDisable);
    CHECK(__StepCount(StepPsciCall) == 0);
    CHECK(__StepAt(StepPmRead) > __StepAt(StepInterruptDisable));
    CHECK(g_testPm.WriteCount == 3);
    CHECK(g_testPm.Writes[0][0] == 0x20 && g_testPm.Writes[0][1] == 0x5a001555U);
    CHECK(g_testPm.Writes[1][0] == 0x24 && g_testPm.Writes[1][1] == 0x5a00000aU);
    CHECK(g_testPm.Writes[2][0] == 0x1c && g_testPm.Writes[2][1] == 0x5a000122U);
    CHECK(__Logged("PM_RSTS is 0x5a001555, the firmware halts after the watchdog reset"));
    CHECK(__Logged("could not do the power-off: 6, halting"));

    // A block that is not marked as the power controller is only used for a
    // reset. A power-off then halts the cores and writes nothing.
    __Reset();
    TestRpiForget();
    CHECK(TestRpiInitialize(__TreePath(RPI_FIXTURE_DIR, "pm.dtb")) == OS_EOK);
    g_testPsci.Conduit = 0;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(g_testPm.WriteCount == 0);
    CHECK(__Logged("the cores halt and the power can be cut now"));
    CHECK(__Logged("could not do the power-off: 8, halting"));

    // The same for a malformed marker, which is logged.
    __Reset();
    TestRpiForget();
    CHECK(TestRpiInitialize(__TreePath(RPI_FIXTURE_DIR, "bad-controller.dtb")) == OS_EOK);
    CHECK(__Logged("system-power-controller property of the power management block is malformed"));
    g_testPsci.Conduit = 0;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(g_testPm.WriteCount == 0);

    // Without a block a power-off halts the cores, and a reset is not
    // supported either.
    __Reset();
    TestRpiForget();
    g_testPsci.Conduit = 0;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(g_testPm.WriteCount == 0);
    CHECK(__Logged("the cores halt and the power can be cut now"));

    __Reset();
    TestRpiForget();
    g_testPsci.Conduit = 0;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    CHECK(g_testPm.WriteCount == 0);
    CHECK(__Logged("no power management block and no PSCI"));
    CHECK(__Logged("could not do the reboot: 8, halting"));
    CHECK(ArchPlatformPower((enum OSSystemPowerKind)0) == OS_EINVALPARAMS);
    puts("system power: the Raspberry Pi 4 power-off through boot partition 63, the halt without it");
}

// The Raspberry Pi 5 tree describes PSCI with method "smc". PSCI then goes
// first, also on a Raspberry Pi 4 whose firmware describes it.
static void
__TestRpiPsci(void)
{
    // Pi 5: no power management block, PSCI SYSTEM_OFF and SYSTEM_RESET.
    __Reset();
    TestRpiForget();
    g_testPsci.Conduit = VBOOT_PSCI_SMC;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(__StepCount(StepPsciCall) == 1 && g_testPsci.Arguments[0] == 0x84000008ULL);
    CHECK(g_testPm.WriteCount == 0);

    __Reset();
    TestRpiForget();
    g_testPsci.Conduit = VBOOT_PSCI_SMC;
    TestPsciApply();
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    CHECK(__StepCount(StepPsciCall) == 1 && g_testPsci.Arguments[0] == 0x84000009ULL);
    CHECK(g_testPm.WriteCount == 0);
    CHECK(__Logged("could not do the reboot: 8, halting"));

    // Pi 4 with PSCI: PSCI first. When its reset returns, the watchdog
    // resets the machine.
    __Reset();
    __LoadPi4();
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    CHECK(__StepAt(StepPsciCall) >= 0 && __StepAt(StepPmWrite) > __StepAt(StepPsciCall));
    CHECK(g_testPm.WriteCount == 2 && g_testPm.Writes[1][1] == 0x5a000122U);
    CHECK(__Logged("the PSCI reset returned"));

    // A PSCI power-off that returns does not touch the watchdog, which would
    // reset the machine instead.
    __Reset();
    __LoadPi4();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(__StepCount(StepPsciCall) == 1 && g_testPm.WriteCount == 0);
    puts("system power: PSCI first on the Raspberry Pi, the watchdog after a failed PSCI reset");
}
#endif

#ifdef POWER_HOOK_X86
// The keyboard controller reset is the last port write.
static void
__CheckKeyboardReset(void)
{
    int last = g_testX86.PortWriteCount - 1;

    CHECK(last >= 0);
    CHECK(g_testX86.PortWrites[last][0] == 0x64 && g_testX86.PortWrites[last][1] == 0xFE);
}

// Power-off: deviced ran _PTS in its shutdown, so the kernel only asks for
// the S5 values and writes the sleep registers with interrupts disabled. The
// caches are not written back, as ACPICA does not do that for S5.
static void
__TestX86PowerOff(void)
{
    __Reset();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    __CheckSharedOrder(StepSleepValues);
    CHECK(__StepAt(StepInterruptDisable) > __StepAt(StepSleepValues));
    CHECK(__StepAt(StepSleepRegisters) > __StepAt(StepInterruptDisable));
    CHECK(__StepCount(StepCacheFlush) == 0);
    CHECK(g_testX86.SleepState == ACPI_STATE_S5);
    CHECK(g_testX86.PortWriteCount == 0);
    CHECK(__Logged("the S5 sleep registers were written, but the machine is still on"));
    CHECK(__Logged("could not do the power-off: 1, halting"));

    // Without S5 values (deviced found no \_S5, or did not run) there is no
    // power-off, and no register is written.
    __Reset();
    g_testX86.SleepValuesResult = OS_ENOENT;
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(__StepCount(StepSleepRegisters) == 0 && __StepCount(StepInterruptDisable) == 0);
    CHECK(__StepCount(StepCacheFlush) == 0);
    CHECK(__Logged("gave no S5 sleep values"));
    CHECK(__Logged("could not do the power-off: 8, halting"));

    // A failed register write is logged.
    __Reset();
    g_testX86.SleepRegistersResult = OS_ENOTSUPPORTED;
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(__Logged("writing the S5 sleep registers failed: 8"));
    CHECK(!__Logged("the machine is still on"));
    CHECK(__Logged("could not do the power-off: 1, halting"));

    // Without ACPI there is no power-off.
    __Reset();
    g_testX86.AcpiAvailable = ACPI_NOT_AVAILABLE;
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(__StepCount(StepSleepRegisters) == 0);
    CHECK(__Logged("could not do the power-off: 8, halting"));
    puts("system power: S5 through the kernel's sleep register writes");
}

static void
__TestX86(void)
{
    __TestX86PowerOff();

    // Reboot: the ACPI reset register, then port 0xCF9 (hard reset selected,
    // then started), then the keyboard controller once it takes commands.
    // The waits after the ACPI reset and after port 0xCF9 read port 0x64 too,
    // so the controller stays busy for longer than those waits.
    __Reset();
    g_testX86.BusyReads = 2 * g_testX86PortReadsPerWait + 50;
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    __CheckSharedOrder(StepAcpiReset);
    CHECK(__StepAt(StepInterruptDisable) > __StepAt(StepAcpiReset));
    CHECK(__StepAt(StepPortWrite) > __StepAt(StepInterruptDisable));
    CHECK(g_testX86.PortWriteCount == 3);
    CHECK(g_testX86.PortWrites[0][0] == 0xCF9 && g_testX86.PortWrites[0][1] == 0x02);
    CHECK(g_testX86.PortWrites[1][0] == 0xCF9 && g_testX86.PortWrites[1][1] == 0x06);
    __CheckKeyboardReset();
    CHECK(__Logged("the ACPI reset did not reset the machine"));
    CHECK(__Logged("the keyboard controller did not reset the machine"));
    CHECK(__Logged("could not do the reboot: 1, halting"));

    // A failed ACPI reset, an FADT without a reset register, or no ACPI goes
    // on to the ports.
    __Reset();
    g_testX86.ResetResult = OS_EUNKNOWN;
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    CHECK(__Logged("the ACPI reset failed"));
    CHECK(!__Logged("the ACPI reset did not reset the machine"));
    CHECK(g_testX86.PortWriteCount == 3);
    __CheckKeyboardReset();
    __Reset();
    g_testX86.ResetResult = OS_ENOENT;
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    CHECK(__Logged("the FADT has no reset register"));
    CHECK(!__Logged("the ACPI reset did not reset the machine"));
    CHECK(g_testX86.PortWriteCount == 3);
    __CheckKeyboardReset();
    __Reset();
    g_testX86.AcpiAvailable = ACPI_NOT_AVAILABLE;
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    CHECK(__StepCount(StepAcpiReset) == 0 && g_testX86.PortWriteCount == 3);
    CHECK(ArchPlatformPower((enum OSSystemPowerKind)0) == OS_EINVALPARAMS);
    puts("system power: ACPI S5, the ACPI reset, port 0xCF9 and the keyboard controller");
}
#endif

int
main(void)
{
    __TestRefusedCalls();
#if defined(POWER_HOOK_PSCI)
    __TestPsci();
#elif defined(POWER_HOOK_RPI)
    __TestRpiTrees();
    __TestRpiWatchdog();
    __TestRpiPowerOff();
    __TestRpiPsci();
#else
    __TestX86();
#endif
    return 0;
}
