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
 */

// Feeds ACPI tables from a directory to the production ARM64 ACPI readers and
// prints what the kernel would take from them. Each file in the directory must
// hold one whole table, header included. File names do not matter: a table is
// found by the signature in its header, so both "apic.dat" dumps and QEMU
// captures such as "APIC-1.bin" work. Nothing but sizes, checksums and the
// decoded values is printed, never raw table bytes or OEM strings.
//
// Usage: firmware-tables <directory> [boot-mpidr]
// The boot MPIDR is the CPU the kernel runs on. It defaults to the first
// enabled GICC entry, which is the boot CPU on the machines tested so far.
// Exit status 1 means a table the boot path cannot do without was refused.
#include <arch/acpi.h>
#include <component/cpu.h>
#include <component/ic.h>
#include <machine.h>
#include "../../kernel/components/cpu_private.h"
#include "../../kernel/arch/aarch64/acpi/tables.h"
#include "../../kernel/arch/aarch64/acpi/iort.h"
#include "../../kernel/arch/aarch64/acpi/spcr.h"
#include "../../kernel/arch/aarch64/smmu/discovery.h"
#include <ddk/pci/mcfg.h>
#include <log.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TABLES 64

struct LoadedTable {
    char     Signature[5];
    uint32_t Instance;
    size_t   Length;
    uint8_t* Bytes;
};

struct Arm64Platform    g_arm64Platform;
static SystemMachine_t  g_machine;
static SystemCpuCore_t  g_cores[ARM64_CPU_COUNT];
static struct LoadedTable g_tables[MAX_TABLES];
static unsigned int     g_tableCount;
static unsigned int     g_registered;
static uint64_t         g_controllerAddress;
static unsigned int     g_serialCalls;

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

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

SystemCpuCore_t*
GetProcessorCore(
    _In_ uuid_t id)
{
    return id < ARM64_CPU_COUNT ? &g_cores[id] : NULL;
}

PlatformCpuCoreBlock_t*
CpuCorePlatformBlock(
    _In_ SystemCpuCore_t* core)
{
    return &core->PlatformData;
}

// Kernel warnings and errors are printed, as they explain a refusal.
void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    if (level < OSSYSLOGLEVEL_WARNING) {
        return;
    }
    va_start(arguments, format);
    printf("    kernel %s: ", level == OSSYSLOGLEVEL_ERROR ? "error" : "warning");
    vprintf(format, arguments);
    printf("\n");
    va_end(arguments);
}

void
LogFlush(void)
{
}

oserr_t
SerialPortInitialize(void)
{
    g_serialCalls++;
    return OS_EOK;
}

void
SetMachineUmaMode(void)
{
}

void
CpuCoreRegister(
    _In_ SystemCpu_t*     cpu,
    _In_ uuid_t           id,
    _In_ SystemCpuState_t state,
    _In_ int              external)
{
    (void)cpu;
    (void)id;
    (void)state;
    (void)external;
    g_registered++;
}

oserr_t
CreateInterruptController(
    _In_ uuid_t    id,
    _In_ int       base,
    _In_ int       count,
    _In_ uintptr_t address)
{
    (void)id;
    (void)base;
    (void)count;
    g_controllerAddress = address;
    return OS_EOK;
}

static struct LoadedTable*
__FindTable(
    _In_ const char* signature,
    _In_ uint32_t    instance)
{
    for (unsigned int i = 0; i < g_tableCount; i++) {
        if (!memcmp(g_tables[i].Signature, signature, 4) && g_tables[i].Instance == instance) {
            return &g_tables[i];
        }
    }
    return NULL;
}

// Hands out an exactly sized copy, so ASan catches reads past the table. The
// kernel's table reader keeps tables for good, so the copies are never freed.
oserr_t
AcpiTableFind(
    _In_  const char*               signature,
    _In_  uint32_t                  instance,
    _Out_ const ACPI_TABLE_HEADER** result)
{
    struct LoadedTable* table = __FindTable(signature, instance);
    ACPI_TABLE_HEADER*  copy;

    if (!table) {
        return OS_ENOENT;
    }
    copy = malloc(table->Length);
    if (!copy) {
        return OS_EOOM;
    }
    memcpy(copy, table->Bytes, table->Length);
    *result = copy;
    return OS_EOK;
}

static int
__IsSignature(
    _In_ const uint8_t* bytes)
{
    for (int i = 0; i < 4; i++) {
        if (!((bytes[i] >= 'A' && bytes[i] <= 'Z') || (bytes[i] >= '0' && bytes[i] <= '9'))) {
            return 0;
        }
    }
    return 1;
}

// Loads every file whose header names a table and whose length matches.
// The kernel's table reader numbers tables of the same signature from 0.
static int
__LoadDirectory(
    _In_ const char* path)
{
    DIR*           directory = opendir(path);
    struct dirent* entry;
    char           name[4096];

    if (!directory) {
        printf("cannot open %s\n", path);
        return -1;
    }
    while ((entry = readdir(directory)) != NULL && g_tableCount < MAX_TABLES) {
        struct LoadedTable* table = &g_tables[g_tableCount];
        FILE*               file;
        long                size;

        snprintf(name, sizeof(name), "%s/%s", path, entry->d_name);
        file = fopen(name, "rb");
        if (!file) {
            continue;
        }
        fseek(file, 0, SEEK_END);
        size = ftell(file);
        fseek(file, 0, SEEK_SET);
        if (size < (long)sizeof(ACPI_TABLE_HEADER)) {
            fclose(file);
            continue;
        }
        table->Bytes = malloc((size_t)size);
        if (!table->Bytes || fread(table->Bytes, 1, (size_t)size, file) != (size_t)size) {
            fclose(file);
            free(table->Bytes);
            continue;
        }
        fclose(file);
        if (!__IsSignature(table->Bytes) || ((ACPI_TABLE_HEADER*)table->Bytes)->Length != (uint32_t)size) {
            free(table->Bytes);
            continue;
        }
        memcpy(table->Signature, table->Bytes, 4);
        table->Signature[4] = 0;
        table->Length = (size_t)size;
        table->Instance = 0;
        while (__FindTable(table->Signature, table->Instance)) {
            table->Instance++;
        }
        g_tableCount++;
    }
    closedir(directory);
    return 0;
}

static int
__ChecksumOk(
    _In_ const struct LoadedTable* table)
{
    uint8_t sum = 0;

    for (size_t i = 0; i < table->Length; i++) {
        sum = (uint8_t)(sum + table->Bytes[i]);
    }
    return sum == 0;
}

static void
__PrintInventory(void)
{
    const char* used[] = {"FACP", "APIC", "GTDT", "SPCR", "IORT", "MCFG", "DSDT", "DBG2"};

    printf("Tables:\n");
    for (unsigned int i = 0; i < sizeof(used) / sizeof(used[0]); i++) {
        struct LoadedTable* table = __FindTable(used[i], 0);

        if (!table) {
            printf("  %s  missing\n", used[i]);
            continue;
        }
        printf("  %s  %zu bytes, revision %u, checksum %s\n", used[i], table->Length,
            ((ACPI_TABLE_HEADER*)table->Bytes)->Revision, __ChecksumOk(table) ? "ok" : "BAD");
    }
}

// Returns the MPIDR of the first enabled GICC entry, and prints the MADT GIC
// version byte, which the kernel keeps only as the interface it drives.
static uint64_t
__InspectMadt(void)
{
    struct LoadedTable* table = __FindTable("APIC", 0);
    uint64_t            first = UINT64_MAX;
    size_t              offset = sizeof(ACPI_TABLE_MADT);

    if (!table) {
        return 0;
    }
    while (offset + 2 <= table->Length) {
        const ACPI_SUBTABLE_HEADER* entry = (const void*)(table->Bytes + offset);

        if (entry->Length < 2 || offset + entry->Length > table->Length) {
            break;
        }
        if (entry->Type == ACPI_MADT_TYPE_GENERIC_DISTRIBUTOR && entry->Length >= 21) {
            printf("  MADT GICD entry: version byte %u, entry length %u\n",
                ((const ACPI_MADT_GENERIC_DISTRIBUTOR*)entry)->Version, entry->Length);
        }
        if (entry->Type == ACPI_MADT_TYPE_GENERIC_INTERRUPT && first == UINT64_MAX &&
            entry->Length >= offsetof(ACPI_MADT_GENERIC_INTERRUPT, ArmMpidr) + 8 &&
            (((const ACPI_MADT_GENERIC_INTERRUPT*)entry)->Flags & ACPI_MADT_ENABLED)) {
            first = ((const ACPI_MADT_GENERIC_INTERRUPT*)entry)->ArmMpidr;
        }
        offset += entry->Length;
    }
    return first == UINT64_MAX ? 0 : first;
}

static void
__ResetMachine(
    _In_ uint64_t bootMpidr)
{
    memset(&g_machine, 0, sizeof(g_machine));
    memset(g_cores, 0, sizeof(g_cores));
    memset(&g_arm64Platform, 0, sizeof(g_arm64Platform));
    g_machine.Processor.Cores = &g_cores[0];
    g_machine.Processor.NumberOfCores = 1;
    g_cores[0].PlatformData.Affinity = bootMpidr;
    g_registered = 0;
    g_serialCalls = 0;
}

// Runs each mandatory reader on its own, so one refusal does not hide the
// others. Returns the number of refused readers.
static int
__ReadPlatformTables(
    _In_ uint64_t bootMpidr)
{
    struct __AcpiPlatformDescription description;
    oserr_t                          status;
    int                              refused = 0;

    printf("Readers:\n");
    __ResetMachine(bootMpidr);
    memset(&description, 0, sizeof(description));
    status = Arm64AcpiReadFadt(&description.Platform);
    printf("  FADT  %s (%u)", status == OS_EOK ? "accepted" : "REFUSED", status);
    if (status == OS_EOK) {
        printf(", PSCI conduit %s", description.Platform.PsciConduit == VBOOT_PSCI_HVC ? "HVC" : "SMC");
    }
    printf("\n");
    refused += status != OS_EOK;

    memset(&description, 0, sizeof(description));
    status = Arm64AcpiReadMadt(&description);
    printf("  MADT  %s (%u)\n", status == OS_EOK ? "accepted" : "REFUSED", status);
    if (status == OS_EOK) {
        const struct Arm64GicDescription* gic = &description.Platform.Gic;

        printf("    GIC interface v%u, distributor 0x%llx, GICR regions %u, ITS %u\n",
            gic->Version, (unsigned long long)gic->Distributor, gic->RegionCount, gic->ItsCount);
        for (unsigned int i = 0; i < gic->ItsCount; i++) {
            printf("    ITS id %u at 0x%llx\n", gic->ItsControllers[i].Identifier,
                (unsigned long long)gic->ItsControllers[i].Base);
        }
        printf("    %u CPUs, boot CPU is entry %u\n", description.Count, description.BootIndex);
        for (unsigned int i = 0; i < description.Count; i++) {
            printf("    CPU %2u: MPIDR 0x%llx, redistributor 0x%llx\n", i,
                (unsigned long long)description.Cpus[i].Affinity,
                (unsigned long long)description.Cpus[i].Redistributor);
        }
        Arm64AcpiReleaseDescription(&description, 0);
    }
    refused += status != OS_EOK;

    memset(&description, 0, sizeof(description));
    status = Arm64AcpiReadGtdt(&description.Platform);
    printf("  GTDT  %s (%u)", status == OS_EOK ? "accepted" : "REFUSED", status);
    if (status == OS_EOK) {
        printf(", timer PPI %u, %s, %s", description.Platform.TimerInterrupt,
            (description.Platform.TimerFlags & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? "level" : "edge",
            (description.Platform.TimerFlags & INTERRUPT_ACPICONFORM_POLARITY) ? "active low" : "active high");
    }
    printf("\n");
    return refused + (status != OS_EOK);
}

static void
__ReadConsole(
    _In_ uint64_t bootMpidr)
{
    __ResetMachine(bootMpidr);
    Arm64AcpiInitializeConsole();
    if (!g_serialCalls) {
        printf("  SPCR  no console (see the kernel lines above, if any)\n");
        return;
    }
    printf("  SPCR  console %s at 0x%llx\n", g_arm64Platform.UartKind == Arm64UartGeni ? "Qualcomm GENI" : "PL011",
        (unsigned long long)g_arm64Platform.Uart);
}

static void
__ReadIort(void)
{
    const char*          names[] = {"ITS groups", "named components", "PCI roots", "SMMUv1/v2",
                                    "SMMUv3", "PMCGs", "RMRs"};
    unsigned int         counts[7] = {0};
    unsigned int         blocked = 0;
    ArmIortCatalogue_t*  catalogue = NULL;
    ArmSMMUDiscovery_t*  discovery = NULL;
    oserr_t              status;

    status = ArmIortCreate(&catalogue);
    printf("  IORT  %s (%u)\n", status == OS_EOK ? "accepted" : (status == OS_ENOENT ? "missing" : "REFUSED"), status);
    if (status != OS_EOK) {
        return;
    }
    for (uint32_t i = 0; i < ArmIortGetNodeCount(catalogue); i++) {
        const ArmIortNode_t* node = ArmIortGetNode(catalogue, i);

        if (node->Type <= ArmIortRmr) {
            counts[node->Type]++;
        }
        if ((node->Type == ArmIortPciRoot || node->Type == ArmIortNamedComponent) && node->DmaStatus != OS_EOK) {
            blocked++;
            printf("    %s %u: DMA route not supported (%u)\n",
                node->Type == ArmIortPciRoot ? "PCI root of segment" : "named component", 
                node->Type == ArmIortPciRoot ? node->Segment : i, node->DmaStatus);
        } else if (node->Type == ArmIortPciRoot) {
            printf("    PCI root of segment %u: DMA limit 0x%llx (%s)\n", node->Segment,
                (unsigned long long)node->AddressLimit,
                node->AddressSize == ArmIortAddressSizeStated ? "address size stated" : "no address size stated");
        }
    }
    printf("   ");
    for (unsigned int i = 0; i < 7; i++) {
        printf(" %s %u%s", names[i], counts[i], i < 6 ? "," : "\n");
    }
    printf("    devices whose DMA route the kernel does not support: %u (listed above)\n", blocked);

    status = ArmSMMUDiscoverIort(catalogue, &discovery);
    printf("    SMMU discovery %s (%u)", status == OS_EOK ? "accepted" : "REFUSED", status);
    if (status == OS_EOK) {
        printf(", %u usable SMMU units", ArmSMMUGetUnitCount(discovery));
        ArmSMMUDiscoveryDestroy(&discovery);
    }
    printf("\n");
    ArmIortDestroy(&catalogue);
}

static void
__ReadMcfg(void)
{
    struct LoadedTable*         table = __FindTable("MCFG", 0);
    const ACPI_MCFG_ALLOCATION* entries;
    size_t                      count;
    oserr_t                     status;

    if (!table) {
        printf("  MCFG  missing\n");
        return;
    }
    status = __PciValidateMcfg((const void*)table->Bytes, table->Length);
    printf("  MCFG  %s (%u)\n", status == OS_EOK ? "accepted" : "REFUSED", status);
    if (table->Length < sizeof(ACPI_TABLE_MCFG)) {
        return;
    }
    entries = (const void*)(table->Bytes + sizeof(ACPI_TABLE_MCFG));
    count = (table->Length - sizeof(ACPI_TABLE_MCFG)) / sizeof(ACPI_MCFG_ALLOCATION);
    for (size_t i = 0; i < count; i++) {
        printf("    segment %u, buses %u-%u, ECAM 0x%llx\n", entries[i].PciSegment, entries[i].StartBusNumber,
            entries[i].EndBusNumber, (unsigned long long)entries[i].Address);
    }
}

int
main(
    int    argc,
    char** argv)
{
    uint64_t bootMpidr;
    int      refused;
    oserr_t  status;

    if (argc < 2 || __LoadDirectory(argv[1])) {
        printf("usage: %s <table directory> [boot-mpidr]\n", argv[0]);
        return 2;
    }

    __PrintInventory();
    bootMpidr = argc > 2 ? strtoull(argv[2], NULL, 0) : __InspectMadt();
    if (argc > 2) {
        (void)__InspectMadt();
    }
    printf("  boot CPU MPIDR 0x%llx\n", (unsigned long long)bootMpidr);

    refused = __ReadPlatformTables(bootMpidr);
    __ReadConsole(bootMpidr);
    __ReadIort();
    __ReadMcfg();

    // The whole architecture step, as AcpiInitializeEarly runs it at boot.
    __ResetMachine(bootMpidr);
    status = ArchAcpiInitialize();
    printf("ArchAcpiInitialize: %s (%u)", status == OS_EOK ? "accepted" : "REFUSED", status);
    if (status == OS_EOK) {
        printf(", %u CPUs registered besides the boot CPU, controller at 0x%llx", g_registered,
            (unsigned long long)g_controllerAddress);
    }
    printf("\n");
    return refused || status != OS_EOK ? 1 : 0;
}
