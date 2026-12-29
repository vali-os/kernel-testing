/**
 * Copyright, Philip Meulengracht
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
 */

// Exercise the production table initialization and architecture dispatch. The
// kernel's table reader is mocked, so setup failures and the order of the
// steps are visible.
#include <firmware/acpi/acpi.h>
#include <firmware/acpi/tables.h>
#include <arch/types.h>
#include <arch/platform.h>
#include <arch/console.h>
#include <arch/firmware.h>
#if !defined(__aarch64__)
#include <x86/apic.h>
#endif
#include <machine.h>
#include <log.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

void*
kmalloc(
    size_t size)
{
    return malloc(size);
}

void
kfree(
    void* pointer)
{
    free(pointer);
}

static oserr_t g_readerStatus;
static unsigned int g_readerCalls;
static unsigned int g_tableQueries;
static unsigned int g_hookCalls;
static oserr_t g_hookStatus;
static int g_hasMadt;
static SystemMachine_t g_machine;
static ACPI_TABLE_HEADER g_ecdt;
static ACPI_TABLE_HEADER g_sbst;
static unsigned int g_registeredCores;
static unsigned int g_registeredControllers;
static unsigned int g_registeredOverrides;

// A boot CPU, two secondary CPUs with different APIC encodings, one IO-APIC
// and one source override cover the existing x86 discovery work moved here.
struct __attribute__((packed)) __MadtFixture {
    ACPI_TABLE_MADT Header;
    ACPI_MADT_LOCAL_APIC Boot;
    ACPI_MADT_LOCAL_APIC Secondary;
    ACPI_MADT_LOCAL_X2APIC Extended;
    ACPI_MADT_IO_APIC Controller;
    ACPI_MADT_INTERRUPT_OVERRIDE Override;
};
static struct __MadtFixture g_madt;

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    (void)level;
    (void)format;
}

oserr_t
AcpiTablesInitialize(void)
{
    // Availability must not survive a failed setup attempt. Each test resets
    // the mocked reader; production calls this once during machine startup.
    assert(AcpiAvailable() == ACPI_NOT_AVAILABLE);
    g_readerCalls++;
    return g_readerStatus;
}


oserr_t
AcpiTableFind(
    const char*               signature,
    uint32_t                  instance,
    const ACPI_TABLE_HEADER** output)
{
    // Every caller asks for the first table of a signature.
    assert(instance == 0);
    assert(g_readerStatus == OS_EOK);
    assert(AcpiAvailable() == ACPI_AVAILABLE);
    g_tableQueries++;
    if (!memcmp(signature, ACPI_SIG_MADT, 4) && g_hasMadt) {
        *output = &g_madt.Header.Header;
    } else if (!memcmp(signature, ACPI_SIG_ECDT, 4)) {
        *output = &g_ecdt;
    } else if (!memcmp(signature, ACPI_SIG_SBST, 4)) {
        *output = &g_sbst;
    } else {
        return OS_ENOENT;
    }
    return OS_EOK;
}

// The x86 hook file also holds the BIOS area search for the RSDP, which the
// reader calls. It never runs here.
oserr_t
AcpiTableMapPhysical(
    uint64_t     physical,
    size_t       length,
    const void** mappingOut)
{
    (void)physical;
    (void)length;
    (void)mappingOut;
    assert(!"the RSDP search must not run in this test");
    return OS_ENOTSUPPORTED;
}

void
AcpiTableUnmapPhysical(
    const void* mapping,
    size_t      length)
{
    (void)mapping;
    (void)length;
}

oserr_t
AcpiTableCheckRootPointer(
    const void* candidate,
    size_t      readable)
{
    (void)candidate;
    (void)readable;
    return OS_ENOENT;
}

#if defined(TEST_ARM64_HOOK)
#include <arm64/acpi.h>
struct Arm64Platform g_arm64Platform;
oserr_t Arm64AcpiReadConsole(struct Arm64Platform* platform) { (void)platform; return OS_ENOENT; }
oserr_t ArchConsoleSerialInitialize(void) { return OS_ENOENT; }
void LogFlush(void) {}
bool ArmIortIsInitialized(void) { return true; }
oserr_t ArmIortInitialize(const ACPI_TABLE_HEADER* table, oserr_t tableStatus) { (void)table; (void)tableStatus; return OS_ENOENT; }
ArchCpuCoreBlock_t* CpuCorePlatformBlock(SystemCpuCore_t* core) { (void)core; return NULL; }
SystemCpuCore_t* GetProcessorCore(uuid_t id) { (void)id; return NULL; }
void ArchPlatformSetUmaMode(void) {}
#endif

#if defined(TEST_SHARED_HOOK)
oserr_t
ArchAcpiInitialize(void)
{
    assert(g_readerCalls == 1);
    assert(AcpiAvailable() == ACPI_AVAILABLE);
    g_hookCalls++;
    return g_hookStatus;
}
#endif

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

uuid_t
CpuCoreId(
    _In_ SystemCpuCore_t* core)
{
    (void)core;
    return 0;
}

void
CpuCoreRegister(
    _In_ SystemCpu_t*     cpu,
    _In_ uuid_t           coreId,
    _In_ SystemCpuState_t state,
    _In_ int              external)
{
    assert(cpu == &g_machine.Processor && state == CpuStateShutdown);
    assert(coreId == 1 || coreId == 256);
    assert(!external);
    g_registeredCores++;
}

#if !defined(TEST_ARM64_HOOK)
oserr_t
ApicRegisterIoApic(
    _In_ uuid_t    id,
    _In_ uint32_t  gsiBase,
    _In_ uintptr_t address)
{
    assert(id == 2 && gsiBase == 0 && address == 0xfec00000);
    g_registeredControllers++;
    return OS_EOK;
}
#endif

oserr_t
CreateInterruptOverrides(
    _In_ int count)
{
    assert(count == 1);
    return OS_EOK;
}

oserr_t
RegisterInterruptOverride(
    _In_ int          source,
    _In_ int          destination,
    _In_ unsigned int flags)
{
    assert(source == 0 && destination == 2 && flags == 0);
    g_registeredOverrides++;
    return OS_EOK;
}

oserr_t
CreateNumaDomain(
    _In_  uuid_t           id,
    _In_  int              cores,
    _In_  uintptr_t        start,
    _In_  uintptr_t        length,
    _Out_ SystemDomain_t** domain)
{
    (void)id;
    (void)cores;
    (void)start;
    (void)length;
    (void)domain;
    assert(!"UMA fixture must not create a NUMA domain");
    return OS_EUNKNOWN;
}

static void
__Reset(void)
{
    g_readerStatus = OS_EOK;
    g_readerCalls = 0;
    g_tableQueries = 0;
    g_hookCalls = 0;
    g_hookStatus = OS_EOK;
    g_hasMadt = 0;
    g_registeredCores = 0;
    g_registeredControllers = 0;
    g_registeredOverrides = 0;
    memset(&g_machine, 0, sizeof(g_machine));
    g_machine.Processor.NumberOfCores = 1;
}

int
main(void)
{
    // A reader that finds no tables leaves ACPI unavailable and runs nothing
    // else.
    __Reset();
    g_readerStatus = OS_ENOENT;
    assert(AcpiInitializeEarly() == OS_ENOENT);
    assert(AcpiAvailable() == ACPI_NOT_AVAILABLE);
    assert(g_readerCalls == 1 && !g_hookCalls && !g_tableQueries);


    __Reset();
#if defined(TEST_SHARED_HOOK)
    assert(AcpiInitializeEarly() == OS_EOK);
    assert(g_hookCalls == 1 && g_tableQueries == 2);
    __Reset();
    g_hookStatus = OS_ENOTSUPPORTED;
    assert(AcpiInitializeEarly() == OS_ENOTSUPPORTED);
    assert(g_hookCalls == 1 && g_tableQueries == 2);
#elif defined(TEST_X86_HOOK)
    assert(AcpiInitializeEarly() == OS_EUNKNOWN);
    assert(g_tableQueries == 3 && !g_registeredCores);
    __Reset();
    g_hasMadt = 1;
    g_madt.Header.Header.Length = sizeof(g_madt);
    g_madt.Boot.Header.Type = ACPI_MADT_TYPE_LOCAL_APIC;
    g_madt.Boot.Header.Length = sizeof(g_madt.Boot);
    g_madt.Boot.LapicFlags = 1;
    g_madt.Secondary.Header = g_madt.Boot.Header;
    g_madt.Secondary.Id = 1;
    g_madt.Secondary.LapicFlags = 1;
    g_madt.Extended.Header.Type = ACPI_MADT_TYPE_LOCAL_X2APIC;
    g_madt.Extended.Header.Length = sizeof(g_madt.Extended);
    g_madt.Extended.LocalApicId = 256;
    g_madt.Extended.LapicFlags = 1;
    g_madt.Controller.Header.Type = ACPI_MADT_TYPE_IO_APIC;
    g_madt.Controller.Header.Length = sizeof(g_madt.Controller);
    g_madt.Controller.Id = 2;
    g_madt.Controller.Address = 0xfec00000;
    g_madt.Override.Header.Type = ACPI_MADT_TYPE_INTERRUPT_OVERRIDE;
    g_madt.Override.Header.Length = sizeof(g_madt.Override);
    g_madt.Override.GlobalIrq = 2;
    assert(AcpiInitializeEarly() == OS_EOK);
    assert(g_machine.Processor.NumberOfCores == 3 && g_machine.NumberOfCores == 3);
    assert(g_registeredCores == 2 && g_registeredControllers == 1 && g_registeredOverrides == 1);
    // MADT, SRAT, then ECDT and SBST.
    assert(g_tableQueries == 4);
#else
    // Missing mandatory ARM tables must leave the platform unpublished.
    assert(AcpiInitializeEarly() == OS_ENOENT);
    assert(!g_registeredCores && !g_registeredControllers && !g_registeredOverrides);
    assert(g_tableQueries >= 2);
#endif
    // Platform failure must leave successfully read tables usable.
    assert(AcpiAvailable() == ACPI_AVAILABLE);
    __Reset();
    g_readerStatus = OS_EINVALPARAMS;
    assert(AcpiInitializeEarly() == OS_EINVALPARAMS);
    assert(AcpiAvailable() == ACPI_NOT_AVAILABLE);
    puts("ACPI table setup and architecture hook PASS");
    return 0;
}
