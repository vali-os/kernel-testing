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

// Runs the kernel's ACPI table reader (kernel/firmware/acpi-tables.c) and its
// S5 values and register writer (kernel/firmware/acpi-sleep.c) against fake
// physical memory. table_reader_test.py builds the memory and a scenario, runs
// this program and checks what it prints.
//
// Usage: table-reader <scenario-file> <blob-file>
//
// Scenario lines (numbers are hexadecimal):
//   bank <physical> <size>             physical memory, zero filled
//   load <physical> <blob-offset> <n>  copy n bytes of the blob there
//   uefi acpi2|acpi1 <physical>        an entry of the UEFI configuration table
//   no-uefi                            the loader passed no configuration table
//   search <physical>|none             what the fake ArchAcpiSearchRootPointer
//                                      answers (builds without TEST_X86_SEARCH)
//   flags <physical> <size> <flags>    mapping flags the fake classifier gives
//   refuse <physical> <size>           ranges the fake classifier refuses
//   kmalloc-fail <n>                   the n-th kmalloc (from 1) fails
//   init                               runs AcpiTablesInitialize
//   find <signature> <instance>        runs AcpiTableFind
//   fadt                               prints the FADT copy
//   reset                              runs AcpiResetRegisterWrite
//   write <space> <address> <bit-width> <bit-offset> <access-size> <value>
//                                      runs AcpiRegisterWrite
//   sleep-set <state> <a> <b>          runs AcpiSleepValuesSet
//   sleep-get <state>                  runs AcpiSleepValuesGet
//   sleep-enter <state>                runs AcpiSleepStateEnter
//   port-value <port> <value>          what a read of the port answers
//                                      (0 for any other port)
//   port-write-fail <port> <value>     a write of value to the port fails
//                                      with OS_EUNKNOWN
//   peek <physical> <bytes>            prints memory (after a write)
//
// Every line the program prints starts with a keyword the runner parses. Log
// lines of the code under test are printed as "log <level> <text>".

#include <firmware/acpi/sleep.h>
#include <firmware/acpi/tables.h>
#include <arch/acpi.h>
#include <arch/io.h>
#include <arch/mmu.h>
#include <heap.h>
#include <log.h>
#include <machine.h>
#include <memoryspace.h>
#include <vboot/uefi.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_PAGE_SIZE   4096U
#define TEST_MAX_BANKS   8
#define TEST_MAX_RANGES  16
#define TEST_MAX_MAPS    4096

struct TestBank {
    uint64_t Physical;
    uint64_t Size;
    uint8_t* Data;
};

struct TestRange {
    uint64_t     Physical;
    uint64_t     Size;
    unsigned int Flags;
};

struct TestMapping {
    vaddr_t Address;
    size_t  Length;
};

static struct TestBank            g_banks[TEST_MAX_BANKS];
static unsigned int               g_bankCount;
static struct TestRange           g_flagRanges[TEST_MAX_RANGES];
static unsigned int               g_flagRangeCount;
static struct TestRange           g_refusedRanges[TEST_MAX_RANGES];
static unsigned int               g_refusedRangeCount;
static struct TestMapping         g_mappings[TEST_MAX_MAPS];
static unsigned int               g_mappingCount;
static unsigned int               g_maps;
static unsigned int               g_unmaps;
static unsigned int               g_kmallocCalls;
static unsigned int               g_kmallocFail;
static __EFI_CONFIGURATION_TABLE  g_configuration[4];
static unsigned int               g_configurationCount;
static SystemMachine_t            g_machine;
static int                        g_searchSet;
static uint64_t                   g_searchAnswer;
static unsigned int               g_searchCalls;

// The classifier answer the last MemorySpaceMap call must use.
static uint64_t     g_classifiedPhysical;
static size_t       g_classifiedLength;
static unsigned int g_classifiedFlags;

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    char    text[512];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    printf("log %s %s\n",
           level == OSSYSLOGLEVEL_ERROR ? "error" : level == OSSYSLOGLEVEL_WARNING ? "warning" : "debug", text);
}

void*
kmalloc(
    _In_ size_t size)
{
    g_kmallocCalls++;
    if (g_kmallocFail != 0 && g_kmallocCalls == g_kmallocFail) {
        return NULL;
    }
    return malloc(size);
}

void
kfree(
    _In_ void* pointer)
{
    free(pointer);
}

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

size_t
GetMemorySpacePageSize(void)
{
    return TEST_PAGE_SIZE;
}

MemorySpace_t*
GetDomainMemorySpace(void)
{
    return (MemorySpace_t*)&g_machine;
}

static struct TestBank*
__FindBank(
    _In_ uint64_t physical,
    _In_ uint64_t length)
{
    for (unsigned int i = 0; i < g_bankCount; i++) {
        struct TestBank* bank = &g_banks[i];
        if (physical >= bank->Physical && length <= bank->Size && physical - bank->Physical <= bank->Size - length) {
            return bank;
        }
    }
    return NULL;
}

static int
__Overlaps(
    _In_ const struct TestRange* range,
    _In_ uint64_t                physical,
    _In_ uint64_t                length)
{
    return physical < range->Physical + range->Size && range->Physical < physical + length;
}

oserr_t
ArchFirmwareClassifyMemory(
    _In_  uint64_t                             physical,
    _In_  size_t                               length,
    _Out_ struct FirmwareMemoryClassification* classificationOut)
{
    // The reader must ask for whole pages, as the real classifiers expect.
    assert(length != 0 && physical % TEST_PAGE_SIZE == 0 && length % TEST_PAGE_SIZE == 0);
    memset(classificationOut, 0, sizeof(*classificationOut));
    for (unsigned int i = 0; i < g_refusedRangeCount; i++) {
        if (__Overlaps(&g_refusedRanges[i], physical, length)) {
            return OS_EINVALPARAMS;
        }
    }

    classificationOut->Class = FirmwareMemoryClassFirmwareRam;
    for (unsigned int i = 0; i < g_flagRangeCount; i++) {
        if (__Overlaps(&g_flagRanges[i], physical, length)) {
            classificationOut->MappingFlags = g_flagRanges[i].Flags;
        }
    }
    g_classifiedPhysical = physical;
    g_classifiedLength = length;
    g_classifiedFlags = classificationOut->MappingFlags;
    return OS_EOK;
}

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    struct TestBank* bank;

    // Every mapping uses the answer the classifier just gave for the same
    // pages, and is kept in kernel space without freeing firmware pages.
    assert(memorySpace == GetDomainMemorySpace());
    assert(options->PhysicalStart == g_classifiedPhysical && options->Length == g_classifiedLength);
    assert(options->Flags == (MAPPING_COMMIT | MAPPING_PERSISTENT | g_classifiedFlags));
    assert(options->PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL));

    bank = __FindBank(options->PhysicalStart, options->Length);
    if (bank == NULL) {
        return OS_EUNKNOWN;
    }
    assert(g_mappingCount < TEST_MAX_MAPS);
    *mappingOut = (vaddr_t)(uintptr_t)(bank->Data + (options->PhysicalStart - bank->Physical));
    g_mappings[g_mappingCount].Address = *mappingOut;
    g_mappings[g_mappingCount].Length = options->Length;
    g_mappingCount++;
    g_maps++;
    return OS_EOK;
}

oserr_t
MemorySpaceUnmap(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         size)
{
    // Only a mapping that was made may be removed, with its exact pages.
    assert(memorySpace == GetDomainMemorySpace());
    for (unsigned int i = 0; i < g_mappingCount; i++) {
        if (g_mappings[i].Address == address && g_mappings[i].Length == size) {
            g_mappings[i] = g_mappings[--g_mappingCount];
            g_unmaps++;
            return OS_EOK;
        }
    }
    assert(!"unmap of a range that was never mapped");
    return OS_EUNKNOWN;
}

#if !defined(TEST_X86_SEARCH)
oserr_t
ArchAcpiSearchRootPointer(
    _Out_ uint64_t* physicalOut)
{
    g_searchCalls++;
    if (!g_searchSet) {
        return OS_ENOENT;
    }
    *physicalOut = g_searchAnswer;
    return OS_EOK;
}
#endif

// The one port write that fails (port-write-fail line), if any.
static int       g_portWriteFailSet;
static uintptr_t g_portWriteFailPort;
static size_t    g_portWriteFailValue;

oserr_t
WriteDirectIo(
    _In_ DeviceIoType_t type,
    _In_ uintptr_t      address,
    _In_ size_t         width,
    _In_ size_t         value)
{
    assert(type == DeviceIoPortBased);
    if (g_portWriteFailSet && address == g_portWriteFailPort && value == g_portWriteFailValue) {
        printf("portfail 0x%llx %zu 0x%llx\n", (unsigned long long)address, width * 8, (unsigned long long)value);
        return OS_EUNKNOWN;
    }
    printf("port 0x%llx %zu 0x%llx\n", (unsigned long long)address, width * 8, (unsigned long long)value);
    return OS_EOK;
}

// The values port reads answer (port-value lines).
#define TEST_MAX_PORT_VALUES 8
static struct {
    uintptr_t Port;
    size_t    Value;
}                   g_portValues[TEST_MAX_PORT_VALUES];
static unsigned int g_portValueCount;

oserr_t
ReadDirectIo(
    _In_  DeviceIoType_t type,
    _In_  uintptr_t      address,
    _In_  size_t         width,
    _Out_ size_t*        value)
{
    assert(type == DeviceIoPortBased);
    *value = 0;
    for (unsigned int i = 0; i < g_portValueCount; i++) {
        if (g_portValues[i].Port == address) {
            *value = g_portValues[i].Value;
        }
    }
    printf("portread 0x%llx %zu 0x%llx\n", (unsigned long long)address, width * 8, (unsigned long long)*value);
    return OS_EOK;
}

static uint64_t
__Physical(
    _In_ const void* pointer)
{
    for (unsigned int i = 0; i < g_bankCount; i++) {
        const uint8_t* bytes = pointer;
        if (bytes >= g_banks[i].Data && bytes < g_banks[i].Data + g_banks[i].Size) {
            return g_banks[i].Physical + (uint64_t)(bytes - g_banks[i].Data);
        }
    }
    assert(!"pointer outside the fake physical memory");
    return 0;
}

static void
__PrintGas(
    _In_ const char*                 name,
    _In_ const ACPI_GENERIC_ADDRESS* gas)
{
    uint64_t address;

    memcpy(&address, &gas->Address, sizeof(address));
    printf("gas %s %u 0x%llx %u %u %u\n", name, gas->SpaceId, (unsigned long long)address, gas->BitWidth,
           gas->BitOffset, gas->AccessWidth);
}

static void
__PrintFadt(void)
{
    const ACPI_TABLE_FADT* fadt;
    oserr_t                status;

    status = AcpiTableGetFadt(&fadt);
    printf("fadt-status %u\n", status);
    if (status != OS_EOK) {
        return;
    }
    printf("fadt length %u revision %u minor %u flags 0x%x boot 0x%x arm 0x%x century 0x%x profile %u "
           "pstate %u cst %u sci %u xdsdt 0x%llx facs 0x%x xfacs 0x%llx reset-value 0x%x\n",
           fadt->Header.Length, fadt->Header.Revision, fadt->MinorRevision, fadt->Flags, fadt->BootFlags,
           fadt->ArmBootFlags, fadt->Century, fadt->PreferredProfile, fadt->PstateControl, fadt->CstControl,
           fadt->SciInterrupt, (unsigned long long)fadt->XDsdt, fadt->Facs, (unsigned long long)fadt->XFacs,
           fadt->ResetValue);
    __PrintGas("pm1a-event", &fadt->XPm1aEventBlock);
    __PrintGas("pm1b-event", &fadt->XPm1bEventBlock);
    __PrintGas("pm1a-control", &fadt->XPm1aControlBlock);
    __PrintGas("pm1b-control", &fadt->XPm1bControlBlock);
    __PrintGas("pm2-control", &fadt->XPm2ControlBlock);
    __PrintGas("pm-timer", &fadt->XPmTimerBlock);
    __PrintGas("gpe0", &fadt->XGpe0Block);
    __PrintGas("gpe1", &fadt->XGpe1Block);
    __PrintGas("reset", &fadt->ResetRegister);
}

static void
__Find(
    _In_ const char* signature,
    _In_ uint32_t    instance)
{
    const ACPI_TABLE_HEADER* table = NULL;
    oserr_t                  status;

    status = AcpiTableFind(signature, instance, &table);
    if (status != OS_EOK) {
        printf("find %.4s %u %u\n", signature, instance, status);
        return;
    }
    // The table must be mapped whole, in place.
    assert(memcmp(table->Signature, signature, 4) == 0);
    assert(__FindBank(__Physical(table), table->Length) != NULL);
    printf("find %.4s %u %u 0x%llx %u\n", signature, instance, status, (unsigned long long)__Physical(table),
           table->Length);
}

static uint8_t*
__ReadBlob(
    _In_  const char* path,
    _Out_ size_t*     lengthOut)
{
    FILE*    file = fopen(path, "rb");
    uint8_t* data;
    long     length;

    assert(file != NULL);
    fseek(file, 0, SEEK_END);
    length = ftell(file);
    fseek(file, 0, SEEK_SET);
    data = malloc(length > 0 ? (size_t)length : 1);
    assert(data != NULL);
    assert(fread(data, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    *lengthOut = (size_t)length;
    return data;
}

int
main(
    int    argc,
    char** argv)
{
    FILE*              scenario;
    uint8_t*           blob;
    size_t             blobLength;
    char               line[512];
    __EFI_GUID         acpi2 = EFI_ACPI_20_TABLE_GUID;
    __EFI_GUID         acpi1 = ACPI_TABLE_GUID;

    assert(argc == 3);
    scenario = fopen(argv[1], "r");
    assert(scenario != NULL);
    blob = __ReadBlob(argv[2], &blobLength);
    g_machine.BootInformation.ConfigurationTable = (unsigned long long)(uintptr_t)&g_configuration[0];

    while (fgets(line, sizeof(line), scenario) != NULL) {
        char               word[32] = { 0 };
        char               text[32] = { 0 };
        unsigned long long a = 0, b = 0, c = 0, d = 0, e = 0, f = 0;

        if (sscanf(line, "%31s", word) != 1) {
            continue;
        }
        if (!strcmp(word, "bank")) {
            // A page-aligned bank keeps the page offset of a virtual address
            // equal to that of its physical address, as in the kernel.
            assert(sscanf(line, "%*s %llx %llx", &a, &b) == 2 && g_bankCount < TEST_MAX_BANKS);
            assert(a % TEST_PAGE_SIZE == 0 && b % TEST_PAGE_SIZE == 0);
            g_banks[g_bankCount].Physical = a;
            g_banks[g_bankCount].Size = b;
            g_banks[g_bankCount].Data = aligned_alloc(TEST_PAGE_SIZE, (size_t)b);
            assert(g_banks[g_bankCount].Data != NULL);
            memset(g_banks[g_bankCount].Data, 0, (size_t)b);
            g_bankCount++;
        } else if (!strcmp(word, "load")) {
            struct TestBank* bank;
            assert(sscanf(line, "%*s %llx %llx %llx", &a, &b, &c) == 3 && b + c <= blobLength);
            bank = __FindBank(a, c);
            assert(bank != NULL);
            memcpy(bank->Data + (a - bank->Physical), blob + b, (size_t)c);
        } else if (!strcmp(word, "uefi")) {
            assert(sscanf(line, "%*s %31s %llx", text, &a) == 2 && g_configurationCount < 4);
            g_configuration[g_configurationCount].VendorGuid = !strcmp(text, "acpi2") ? acpi2 : acpi1;
            g_configuration[g_configurationCount].VendorTable = (void*)(uintptr_t)a;
            g_machine.BootInformation.ConfigurationTableCount = ++g_configurationCount;
        } else if (!strcmp(word, "no-uefi")) {
            g_machine.BootInformation.ConfigurationTable = 0;
        } else if (!strcmp(word, "search")) {
            if (sscanf(line, "%*s %llx", &a) == 1) {
                g_searchSet = 1;
                g_searchAnswer = a;
            }
        } else if (!strcmp(word, "flags")) {
            assert(sscanf(line, "%*s %llx %llx %llx", &a, &b, &c) == 3 && g_flagRangeCount < TEST_MAX_RANGES);
            g_flagRanges[g_flagRangeCount++] = (struct TestRange) { a, b, (unsigned int)c };
        } else if (!strcmp(word, "refuse")) {
            assert(sscanf(line, "%*s %llx %llx", &a, &b) == 2 && g_refusedRangeCount < TEST_MAX_RANGES);
            g_refusedRanges[g_refusedRangeCount++] = (struct TestRange) { a, b, 0 };
        } else if (!strcmp(word, "kmalloc-fail")) {
            assert(sscanf(line, "%*s %llx", &a) == 1);
            g_kmallocFail = (unsigned int)a;
        } else if (!strcmp(word, "init")) {
            oserr_t  status = AcpiTablesInitialize();
            uint64_t rsdp = 0;

            printf("init %u\n", status);
            printf("rsdp %u 0x%llx\n", AcpiTableGetRootPointer(&rsdp), (unsigned long long)rsdp);
            printf("maps %u unmaps %u kept %u search %u\n", g_maps, g_unmaps, g_mappingCount, g_searchCalls);
        } else if (!strcmp(word, "find")) {
            assert(sscanf(line, "%*s %31s %llx", text, &a) == 2);
            __Find(text, (uint32_t)a);
        } else if (!strcmp(word, "fadt")) {
            __PrintFadt();
        } else if (!strcmp(word, "reset")) {
            printf("reset %u\n", AcpiResetRegisterWrite());
        } else if (!strcmp(word, "write")) {
            ACPI_GENERIC_ADDRESS gas;

            assert(sscanf(line, "%*s %llx %llx %llx %llx %llx %llx", &a, &b, &c, &d, &e, &f) == 6);
            memset(&gas, 0, sizeof(gas));
            gas.SpaceId = (uint8_t)a;
            memcpy(&gas.Address, &b, sizeof(b));
            gas.BitWidth = (uint8_t)c;
            gas.BitOffset = (uint8_t)d;
            gas.AccessWidth = (uint8_t)e;
            printf("write %u\n", AcpiRegisterWrite(&gas, f));
        } else if (!strcmp(word, "sleep-set")) {
            assert(sscanf(line, "%*s %llx %llx %llx", &a, &b, &c) == 3);
            printf("sleep-set %u\n", AcpiSleepValuesSet((uint32_t)a, (uint8_t)b, (uint8_t)c));
        } else if (!strcmp(word, "sleep-get")) {
            uint8_t sleepTypeA = 0xEE, sleepTypeB = 0xEE;
            oserr_t status;

            assert(sscanf(line, "%*s %llx", &a) == 1);
            status = AcpiSleepValuesGet((uint32_t)a, &sleepTypeA, &sleepTypeB);
            printf("sleep-get %u 0x%x 0x%x\n", status, sleepTypeA, sleepTypeB);
        } else if (!strcmp(word, "sleep-enter")) {
            assert(sscanf(line, "%*s %llx", &a) == 1);
            printf("sleep-enter %u\n", AcpiSleepStateEnter((uint32_t)a));
        } else if (!strcmp(word, "port-value")) {
            assert(sscanf(line, "%*s %llx %llx", &a, &b) == 2 && g_portValueCount < TEST_MAX_PORT_VALUES);
            g_portValues[g_portValueCount].Port = (uintptr_t)a;
            g_portValues[g_portValueCount].Value = (size_t)b;
            g_portValueCount++;
        } else if (!strcmp(word, "port-write-fail")) {
            assert(sscanf(line, "%*s %llx %llx", &a, &b) == 2);
            g_portWriteFailSet = 1;
            g_portWriteFailPort = (uintptr_t)a;
            g_portWriteFailValue = (size_t)b;
        } else if (!strcmp(word, "peek")) {
            struct TestBank* bank;

            assert(sscanf(line, "%*s %llx %llx", &a, &b) == 2);
            bank = __FindBank(a, b);
            assert(bank != NULL);
            printf("peek 0x%llx", a);
            for (unsigned long long i = 0; i < b; i++) {
                printf(" %02x", bank->Data[a - bank->Physical + i]);
            }
            printf("\n");
        } else {
            assert(!"unknown scenario line");
        }
    }
    fclose(scenario);
    printf("done\n");
    return 0;
}
