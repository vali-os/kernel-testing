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
 * The generic AArch64 power hook for system_power_test.c, with a double of
 * the PSCI call. Built only for POWER_HOOK_PSCI.
 */

#ifndef HOOK_SOURCE
#define HOOK_SOURCE "../kernel/arch/aarch64/boards/generic/power.c"
#endif

#include HOOK_SOURCE
#include "system_power_test.h"

struct Arm64Platform g_arm64Platform;
struct TestPsci      g_testPsci;

void
TestPsciApply(void)
{
    g_arm64Platform.PsciConduit = g_testPsci.Conduit;
}

int64_t
Arm64PsciCall(
    _In_ uint64_t function,
    _In_ uint64_t argument1,
    _In_ uint64_t argument2,
    _In_ uint64_t argument3)
{
    TestStep(StepPsciCall);
    g_testPsci.Arguments[0] = function;
    g_testPsci.Arguments[1] = argument1;
    g_testPsci.Arguments[2] = argument2;
    g_testPsci.Arguments[3] = argument3;
    return g_testPsci.Result;
}
