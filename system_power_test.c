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
 * which builds it twice with ASan and UBSan:
 * - POWER_HOOK_PSCI: the shared code (kernel/api/power.c) with the generic
 *   AArch64 hook (kernel/arch/aarch64/common/power-psci.c), built in
 *   system_power_psci.c.
 * - POWER_HOOK_X86: the shared code with the x86 hook
 *   (kernel/arch/x86/components/power.c), built in system_power_x86.c.
 * Each hook is its own translation unit, as the AArch64 and x86 kernel
 * headers cannot be included together.
 *
 * Doubles replace the capability check, the core halting, the log, the PSCI
 * call, ACPICA and port I/O. Each double records a step (TestStep), so the
 * test can check the order of the steps. ArchProcessorHalt never returns in
 * the kernel. Here it jumps back to the test.
 */

#if defined(POWER_HOOK_PSCI) == defined(POWER_HOOK_X86)
#error "Define exactly one of POWER_HOOK_PSCI and POWER_HOOK_X86"
#endif

#ifndef POWER_SOURCE
#define POWER_SOURCE "../kernel/api/power.c"
#endif

#include POWER_SOURCE
#include "system_power_test.h"

#ifdef POWER_HOOK_PSCI
#include <vboot/vboot.h>
#else
#include <acpiinterface.h>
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

uuid_t ArchGetProcessorCoreId(void) { return 2; }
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
InterruptDisable(void)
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
#ifdef POWER_HOOK_PSCI
    memset(&g_testPsci, 0, sizeof(g_testPsci));
    memset(g_testPsci.Arguments, 0xff, sizeof(g_testPsci.Arguments));
    g_testPsci.Conduit = VBOOT_PSCI_HVC;
    g_testPsci.Result = -1;
    TestPsciApply();
#else
    memset(&g_testX86, 0, sizeof(g_testX86));
    g_testX86.AcpiAvailable = ACPI_AVAILABLE;
    g_testX86.PrepareResult = AE_OK;
    g_testX86.ResetResult = AE_OK;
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
// and only then did the platform hook act. The call ends in a halt.
static void
__CheckSharedOrder(
    _In_ enum Step firstHookStep)
{
    CHECK(g_capabilityAsked == CAPABILITY_POWER_CONTROL);
    CHECK(__StepAt(StepCapabilityVerify) == 0);
    CHECK(__StepAt(StepHaltOthers) > __StepAt(StepCapabilityVerify));
    CHECK(__StepAt(StepWaitForHalted) > __StepAt(StepHaltOthers));
    CHECK(__StepAt(StepLogPanicMode) > __StepAt(StepWaitForHalted));
    CHECK(__StepAt(firstHookStep) > __StepAt(StepLogPanicMode));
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
    CHECK(ArchSystemPower((enum OSSystemPowerKind)0) == OS_EINVALPARAMS);
    puts("system power: PSCI SYSTEM_OFF and SYSTEM_RESET, no call method, a core that does not halt");
}
#else
// The keyboard controller reset is the last port write.
static void
__CheckKeyboardReset(void)
{
    int last = g_testX86.PortWriteCount - 1;

    CHECK(last >= 0);
    CHECK(g_testX86.PortWrites[last][0] == 0x64 && g_testX86.PortWrites[last][1] == 0xFE);
}

static void
__TestX86(void)
{
    // Power-off: S5 is prepared with interrupts enabled, then entered with
    // interrupts disabled. Entering only returns on failure.
    __Reset();
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    __CheckSharedOrder(StepAcpiPrepare);
    CHECK(g_testX86.SleepState == ACPI_STATE_S5);
    CHECK(__StepAt(StepInterruptDisable) > __StepAt(StepAcpiPrepare));
    CHECK(__StepAt(StepAcpiEnter) > __StepAt(StepInterruptDisable));
    CHECK(g_testX86.PortWriteCount == 0);
    CHECK(__Logged("entering ACPI S5 failed"));
    CHECK(__Logged("could not do the power-off: 1, halting"));

    // A failed preparation does not enter S5.
    __Reset();
    g_testX86.PrepareResult = AE_ERROR;
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(__StepCount(StepAcpiEnter) == 0 && __StepCount(StepInterruptDisable) == 0);
    CHECK(__Logged("preparing ACPI S5 failed"));

    // Without ACPI there is no power-off.
    __Reset();
    g_testX86.AcpiAvailable = ACPI_NOT_AVAILABLE;
    __CallUntilHalt(OSSYSTEMPOWER_OFF);
    CHECK(__StepCount(StepAcpiPrepare) == 0);
    CHECK(__Logged("could not do the power-off: 8, halting"));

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

    // A failed ACPI reset, or no ACPI, goes on to the ports.
    __Reset();
    g_testX86.ResetResult = AE_NOT_EXIST;
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    CHECK(__Logged("the ACPI reset failed"));
    CHECK(g_testX86.PortWriteCount == 3);
    __CheckKeyboardReset();
    __Reset();
    g_testX86.AcpiAvailable = ACPI_NOT_AVAILABLE;
    __CallUntilHalt(OSSYSTEMPOWER_REBOOT);
    CHECK(__StepCount(StepAcpiReset) == 0 && g_testX86.PortWriteCount == 3);
    CHECK(ArchSystemPower((enum OSSystemPowerKind)0) == OS_EINVALPARAMS);
    puts("system power: ACPI S5, the ACPI reset, port 0xCF9 and the keyboard controller");
}
#endif

int
main(void)
{
    __TestRefusedCalls();
#ifdef POWER_HOOK_PSCI
    __TestPsci();
#else
    __TestX86();
#endif
    return 0;
}
