/** Verify writable registers and per-CPU mode setup during APIC initialization. */
#ifndef APIC_INIT_SOURCE
#define APIC_INIT_SOURCE "../kernel/arch/x86/interrupts/apic/apicinit.c"
#endif
#include APIC_INIT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int          g_x2Selected;
static int          g_localX2Enabled;
static unsigned int g_enableCalls;
static unsigned int g_ldrWrites;
static unsigned int g_dfrWrites;
static unsigned int g_priorityWrites;
static unsigned int g_timerStarts;

// The MADT that AcpiTableFind returns, or NULL when firmware has none.
static const ACPI_TABLE_HEADER* g_madt;

static void
__Check(
    _In_ int condition,
    _In_ int line)
{
    if (!condition) {
        printf("APIC initialization check failed at line %d\n", line);
        exit(1);
    }
}

#define CHECK(condition) __Check((condition), __LINE__)

static void
__CheckLocalAccess(void)
{
    // Selecting MSR access globally does not enable it on a secondary CPU.
    CHECK(!g_x2Selected || g_localX2Enabled);
}

int
ApicIsX2Apic(void)
{
    return g_x2Selected;
}

int
ApicEnableX2Apic(void)
{
    CHECK(g_x2Selected);
    g_localX2Enabled = 1;
    g_enableCalls++;
    return 1;
}

uint32_t
ApicReadLocal(
    _In_ size_t reg)
{
    __CheckLocalAccess();
    return 0;
}

void
ApicWriteLocal(
    _In_ size_t   reg,
    _In_ uint32_t value)
{
    __CheckLocalAccess();
    if (reg == APIC_LOGICAL_DEST) {
        CHECK(!g_x2Selected);
        CHECK(value == APIC_DESTINATION(3));
        g_ldrWrites++;
    }
    if (reg == APIC_DEST_FORMAT) {
        CHECK(!g_x2Selected);
        CHECK(value == 0xffffffffU);
        g_dfrWrites++;
    }
}

int
ApicGetMaxLvt(void)
{
    __CheckLocalAccess();
    return 6;
}

int
ApicIsIntegrated(void)
{
    return 1;
}

uint32_t
ApicComputeLogicalDestination(
    _In_ uuid_t coreId)
{
    CHECK(!g_x2Selected);
    return 3;
}

void
ApicSetTaskPriority(
    _In_ uint32_t priority)
{
    CHECK(priority == 0);
    g_priorityWrites++;
}

void
ApicSendEoi(
    _In_ int      gsi,
    _In_ uint32_t vector)
{
}

void
ApicTimerStart(
    _In_ size_t quantumValue)
{
    CHECK(quantumValue == 0);
    g_timerStarts++;
}

uuid_t
ArchGetProcessorCoreId(void)
{
    __CheckLocalAccess();
    return 1;
}

uuid_t
CpuCoreId(
    _In_ SystemCpuCore_t* core)
{
    return 0;
}

SystemMachine_t*
GetMachine(void)
{
    static SystemMachine_t machine;
    return &machine;
}

oserr_t
AcpiTableFind(
    _In_  const char*               signature,
    _In_  uint32_t                  instance,
    _Out_ const ACPI_TABLE_HEADER** table)
{
    CHECK(!strcmp(signature, ACPI_SIG_MADT) && instance == 0);
    if (g_madt == NULL) {
        return OS_ENOENT;
    }
    *table = g_madt;
    return OS_EOK;
}

int
AcpiAvailable(void)
{
    return ACPI_AVAILABLE;
}

int
AcpiGetPolarityMode(
    _In_ uint16_t flags,
    _In_ int      defaultValue)
{
    return defaultValue;
}

int
AcpiGetTriggerMode(
    _In_ uint16_t flags,
    _In_ int      defaultValue)
{
    return defaultValue;
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
}

static void
__Reset(
    _In_ int x2Selected,
    _In_ int localEnabled)
{
    g_x2Selected = x2Selected;
    g_localX2Enabled = localEnabled;
    g_enableCalls = 0;
    g_ldrWrites = 0;
    g_dfrWrites = 0;
    g_priorityWrites = 0;
    g_timerStarts = 0;
}

// Returns the lvt value that a MADT with the given entries gives for lint 0 or 1 of
// this core. The bytes after length stay readable and must not count.
static unsigned int
__LvtByMadt(
    _In_ const uint8_t* entries,
    _In_ size_t         length,
    _In_ uint8_t        lvt)
{
    static union {
        ACPI_TABLE_MADT Table;
        uint8_t         Bytes[sizeof(ACPI_TABLE_MADT) + 64];
    } madt;
    unsigned int value;

    memset(&madt, 0, sizeof(madt));
    memcpy(&madt.Bytes[sizeof(ACPI_TABLE_MADT)], entries, 64);
    madt.Table.Header.Length = (uint32_t)(sizeof(ACPI_TABLE_MADT) + length);
    g_madt = &madt.Table.Header;
    value = __GetSystemLvtByAcpi(lvt);
    g_madt = NULL;
    return value;
}

// A Local APIC entry and an NMI entry of the MADT.
#define __LOCAL_APIC(processorId, apicId, enabled) 0, 8, (processorId), (apicId), (enabled), 0, 0, 0
#define __NMI(processorId, lint)                   4, 6, (processorId), 0, 0, (lint)

#define __CHECK_LVT(expected, length, lvt, ...) \
    CHECK(__LvtByMadt((const uint8_t[64]) { __VA_ARGS__ }, (length), (lvt)) == (expected))

// An NMI entry names a processor by its ACPI ID. The core that asks has APIC ID 1
// (ArchGetProcessorCoreId).
static void
__TestNmiLookup(void)
{
    // This core has processor ID 7. Its entry counts for the named lint only.
    __CHECK_LVT(APIC_NMI_ROUTE, 14, 1, __LOCAL_APIC(7, 1, 1), __NMI(7, 1));
    __CHECK_LVT(APIC_NMI_ROUTE, 14, 0, __LOCAL_APIC(7, 1, 1), __NMI(7, 0));
    __CHECK_LVT(0, 14, 0, __LOCAL_APIC(7, 1, 1), __NMI(7, 1));
    __CHECK_LVT(0, 14, 1, __LOCAL_APIC(7, 1, 1), __NMI(6, 1));
    // The NMI entry may come before the Local APIC entry.
    __CHECK_LVT(APIC_NMI_ROUTE, 14, 1, __NMI(7, 1), __LOCAL_APIC(7, 1, 1));

    // Another core has the processor ID 1, which is this core's APIC ID.
    __CHECK_LVT(0, 22, 1, __LOCAL_APIC(1, 0, 1), __LOCAL_APIC(2, 1, 1), __NMI(1, 1));
    __CHECK_LVT(APIC_NMI_ROUTE, 22, 1, __LOCAL_APIC(1, 0, 1), __LOCAL_APIC(2, 1, 1), __NMI(2, 1));

    // 0xFF is every processor, with and without a Local APIC entry for this core.
    __CHECK_LVT(APIC_NMI_ROUTE, 14, 1, __LOCAL_APIC(7, 1, 1), __NMI(0xFF, 1));
    __CHECK_LVT(APIC_NMI_ROUTE, 14, 1, __LOCAL_APIC(7, 0, 1), __NMI(0xFF, 1));
    __CHECK_LVT(APIC_NMI_ROUTE, 6, 1, __NMI(0xFF, 1));

    // Without that entry nothing else matches, also not the APIC ID.
    __CHECK_LVT(0, 6, 1, __NMI(1, 1));
    __CHECK_LVT(0, 14, 1, __LOCAL_APIC(7, 0, 1), __NMI(1, 1));
    __CHECK_LVT(0, 14, 1, __LOCAL_APIC(7, 0, 1), __NMI(7, 1));
    __CHECK_LVT(0, 14, 1, __LOCAL_APIC(7, 0, 1), __NMI(0, 1));

    // An entry that is not enabled describes no processor.
    __CHECK_LVT(APIC_NMI_ROUTE, 22, 1, __LOCAL_APIC(6, 1, 0), __LOCAL_APIC(7, 1, 1), __NMI(7, 1));
    __CHECK_LVT(0, 22, 1, __LOCAL_APIC(6, 1, 0), __LOCAL_APIC(7, 1, 1), __NMI(6, 1));

    // A Local APIC entry of 4 bytes has no flags. The bytes behind it are the I/O
    // APIC entry that follows. An NMI entry of 5 bytes has no lint, and the walk
    // goes on after both.
    __CHECK_LVT(0, 22, 1, 0, 4, 7, 1, 1, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, __NMI(7, 1));
    __CHECK_LVT(0, 13, 1, 4, 5, 0xFF, 0, 0, 1, 8, 0, 0, 0, 0, 0, 0);
    __CHECK_LVT(APIC_NMI_ROUTE, 11, 1, 4, 5, 0xFF, 0, 0, __NMI(0xFF, 1));

    // An entry that ends after the table does not count. An entry that is shorter
    // than its header ends the walk.
    __CHECK_LVT(0, 5, 1, __NMI(0xFF, 1));
    __CHECK_LVT(0, 7, 1, 4, 6, 0xFF, 0, 0, 0, 4, 6, 0xFF, 0, 0, 1);
    __CHECK_LVT(0, 13, 1, __NMI(7, 1), __LOCAL_APIC(7, 1, 1));
    __CHECK_LVT(0, 9, 1, 4, 1, 2, __NMI(0xFF, 1));
    __CHECK_LVT(0, 8, 1, 4, 0, __NMI(0xFF, 1));
    __CHECK_LVT(0, 0, 1, __NMI(0xFF, 1));
}

int
main(void)
{
    int x2Selected;

    __TestNmiLookup();

    for (x2Selected = 0; x2Selected <= 1; x2Selected++) {
        __Reset(x2Selected, x2Selected);
        __PrepareApic(0);
        CHECK(g_ldrWrites == !x2Selected && g_dfrWrites == !x2Selected);
        CHECK(g_priorityWrites == 1 && g_enableCalls == 0);

        __Reset(x2Selected, 0);
        ApicInitializeForApplicationCore();
        CHECK(g_enableCalls == x2Selected);
        CHECK(g_ldrWrites == !x2Selected && g_dfrWrites == !x2Selected);
        CHECK(g_priorityWrites == 1 && g_timerStarts == 1);
    }
    puts("APIC initialization: xAPIC register setup and x2APIC per-CPU enable passed");
    puts("APIC initialization: NMI entries matched by the ACPI processor ID of the core passed");
    return 0;
}
