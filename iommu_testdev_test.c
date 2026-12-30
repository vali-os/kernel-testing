/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Host test for the driver of QEMU's iommu-testdev (testing/modules/iommu-testdev),
 * linked with its device.c, cases.c and transfer.c. main.c holds only the entry
 * points of the module and is not linked.
 *
 * These parts are models here:
 * - The registers of the device. A read of the trigger register runs a transfer.
 * - The IOMMU: a list of mapped pages with a write permission. It has room for
 *   one fault, as the VT-d unit of QEMU, and the kernel reads that fault once
 *   the driver has slept for 100 ms. A second fault before that fails the test.
 *   A transfer ends at its first refused byte. The kind of a fault comes from the
 *   mapping at the time it is read.
 * - The DMA calls of libddk. Device addresses are given out from the lowest free
 *   one, as the kernel does. Without an IOMMU a device address is the address of
 *   the memory, and a write outside memory of the driver fails the test.
 * - The reserved memory of case 6, in the build with TESTDEV_RESERVED_ADDRESS:
 *   one page that the kernel has mapped at its own physical address. The device
 *   compares it with the pattern once it has been given that address.
 *
 * With "log translated" or "log direct" as arguments the program prints the
 * lines of the driver for a run that passes. iommu_testdev_test.py checks them
 * with the patterns of the boot runner.
 */

#include <assert.h>
#include <stdarg.h>
#include <stdalign.h>
#include <stdio.h>
#include <string.h>
#include <threads.h>

#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include <os/device.h>
#include <os/shm.h>

#include "device.h"
#include "transfer.h"

#define PAGE_SIZE          4096U
#define PAGE_COUNT         4U
#define FIRST_ADDRESS      0x101000ULL
#define FAULT_POLL_MS      100
#define MAX_TRANSFERS      8U
#define LOG_SIZE           8192U

// The case numbers of the build. Case 6 only fails or passes in the build that
// has it.
#if defined(TESTDEV_RESERVED_ADDRESS)
#define CASE_COUNT         6
#define WITH_CASE_6(cases) cases "6"
#else
#define CASE_COUNT         5
#define WITH_CASE_6(cases) cases
#endif

// What the kernel or the unit does wrong in a run.
enum Defect {
    DefectNone,
    DefectReadOnlyIsWritable, // The mapping of case 3 has write permission.
    DefectStaleAfterFree,     // The unit still knows the buffer after DMAFree.
    DefectNothingRefused,     // Every address without a mapping is accepted.
    DefectMappedRefused,      // The unit refuses every write.
    DefectWrongPage,          // Writes land in another page than the mapped one.
    DefectRefusedButWritten,  // The unit reports a fault and lets the write through.
    DefectReservedNotMapped,  // The kernel did not map the reserved memory.
    DefectReservedElsewhere,  // It is mapped to another physical page.
    DefectReservedTooLong     // The mapping also covers the page behind it.
};

enum FaultKind {
    FaultNoMapping,
    FaultPermission
};

struct Fault {
    uint64_t       Address;
    enum FaultKind Kind;
};

struct Transfer {
    uint64_t Address;
    uint32_t Length;
};

// One page of memory. DeviceAddress is 0 while the device has no mapping of it.
struct Page {
    bool     Allocated;
    bool     Writable;
    uint64_t DeviceAddress;
};

// The one buffer, storage and mapping of the driver. Page is an index.
struct DMABuffer {
    uint32_t          Page;
    struct DMASegment Segment;
};

struct DMAMapping {
    uint32_t          Page;
    bool              InTransfer;
    struct DMASegment Segment;
};

struct DMAContext {
    bool Open;
};

static alignas(PAGE_SIZE) uint8_t g_memory[PAGE_COUNT][PAGE_SIZE];
static alignas(PAGE_SIZE) uint8_t g_otherMemory[PAGE_SIZE];
#if defined(TESTDEV_RESERVED_ADDRESS)
static uint8_t                    g_reservedMemory[PAGE_SIZE];
#endif
static struct Page                g_pages[PAGE_COUNT];
static struct DMABuffer           g_buffer;
static struct DMAMapping          g_mapping;
static struct DMAContext          g_context;

static enum Defect g_defect;
static bool        g_translated;
static uint32_t    g_secondStep; // Result of the comparison the device makes.

static uint32_t g_registers[TESTDEV_BAR_LENGTH / sizeof(uint32_t)];
static bool     g_acquired;
static uint32_t g_registerAccesses;
static unsigned int g_busFlags;

static bool            g_faultPending;
static struct Fault    g_pendingFault;
static struct Fault    g_faults[MAX_TRANSFERS];
static uint32_t        g_faultCount;
static struct Transfer g_transfers[MAX_TRANSFERS];
static uint32_t        g_transferCount;

// The call with this number fails. 0 makes no call fail.
static uint32_t    g_failAt;
static uint32_t    g_calls;
static const char* g_failedCall;

static char   g_log[LOG_SIZE];
static size_t g_logLength;

void
OSSysLogWrite(
    enum OSSysLogLevel level,
    const char*        format,
    ...)
{
    va_list arguments;
    int     written;

    (void)level;
    va_start(arguments, format);
    written = vsnprintf(g_log + g_logLength, LOG_SIZE - g_logLength, format, arguments);
    va_end(arguments);
    assert(written >= 0 && g_logLength + (size_t)written + 1 < LOG_SIZE);
    g_logLength += (size_t)written;
    g_log[g_logLength++] = '\n';
    g_log[g_logLength] = '\0';
}

// Returns true if the call of this number has to fail.
static bool
__MustFail(
    const char* name)
{
    if (++g_calls != g_failAt) {
        return false;
    }
    g_failedCall = name;
    return true;
}

static struct Page*
__FindMapping(
    uint64_t address)
{
    for (uint32_t i = 0; i < PAGE_COUNT; i++) {
        if (g_pages[i].DeviceAddress != 0 && g_pages[i].DeviceAddress == (address & ~(uint64_t)(PAGE_SIZE - 1))) {
            return &g_pages[i];
        }
    }
    return NULL;
}

static uint64_t
__MapPage(
    uint32_t index,
    bool     writable)
{
    uint64_t address = (uint64_t)(uintptr_t)&g_memory[index][0];

    if (g_translated) {
        address = FIRST_ADDRESS;
        while (__FindMapping(address) != NULL) {
            address += PAGE_SIZE;
        }
    }
    g_pages[index].DeviceAddress = address;
    g_pages[index].Writable = writable;
    return address;
}

static uint32_t
__AllocatePage(void)
{
    for (uint32_t i = 0; i < PAGE_COUNT; i++) {
        if (!g_pages[i].Allocated && g_pages[i].DeviceAddress == 0) {
            memset(&g_memory[i][0], 0, PAGE_SIZE);
            g_pages[i].Allocated = true;
            return i;
        }
    }
    assert(!"the driver allocated more than the model has");
    return 0;
}

// Writes one byte if the address is in the mapping that the kernel has for the
// reserved memory. Returns false if it is not.
static bool
__WriteReservedByte(
    uint64_t address,
    uint8_t  value)
{
#if defined(TESTDEV_RESERVED_ADDRESS)
    uint64_t length = g_defect == DefectReservedTooLong ? 2 * PAGE_SIZE : PAGE_SIZE;

    if (!g_translated || g_defect == DefectReservedNotMapped || g_defect == DefectMappedRefused ||
        address < TESTDEV_RESERVED_ADDRESS || address >= TESTDEV_RESERVED_ADDRESS + length) {
        return false;
    }
    if (g_defect != DefectReservedElsewhere && g_defect != DefectWrongPage) {
        g_reservedMemory[(address - TESTDEV_RESERVED_ADDRESS) % PAGE_SIZE] = value;
    }
    return true;
#else
    (void)address;
    (void)value;
    return false;
#endif
}

// The second step of the device. Without a physical address of the driver it
// reads address 0, and a case chooses what it finds there.
static uint32_t
__CompareMemory(
    uint32_t length)
{
    uint64_t address = g_registers[TESTDEV_REGISTER_PHYSICAL_LOW / 4] |
                       ((uint64_t)g_registers[TESTDEV_REGISTER_PHYSICAL_HIGH / 4] << 32);

    if (address == 0) {
        return g_secondStep;
    }
#if defined(TESTDEV_RESERVED_ADDRESS)
    assert(address == TESTDEV_RESERVED_ADDRESS && length <= PAGE_SIZE);
    return TestdevHoldsPattern(&g_reservedMemory[0], length) ? TESTDEV_RESULT_SUCCESS : TESTDEV_RESULT_MISMATCH;
#else
    (void)length;
    assert(!"the driver set a physical address without reserved memory");
    return 0;
#endif
}

// The device writes one byte. Returns false if the unit refuses it.
static bool
__WriteByte(
    uint64_t address,
    uint8_t  value)
{
    struct Page* page = __FindMapping(address);
    bool         allowed;

    if (!g_translated) {
        assert(page != NULL && page->Allocated && "the device wrote outside memory of the driver");
        g_memory[page - g_pages][address % PAGE_SIZE] = value;
        return true;
    }
    if (__WriteReservedByte(address, value)) {
        return true;
    }

    allowed = page != NULL && page->Writable && g_defect != DefectMappedRefused;
    if (page == NULL && g_defect == DefectNothingRefused) {
        return true;
    }
    if (page != NULL && !page->Writable && g_defect == DefectRefusedButWritten) {
        g_memory[page - g_pages][address % PAGE_SIZE] = value;
    }
    if (!allowed) {
        assert(!g_faultPending && "a fault was lost, the unit holds only one");
        g_faultPending = true;
        g_pendingFault.Address = address;
        return false;
    }

    if (g_defect == DefectWrongPage) {
        g_otherMemory[address % PAGE_SIZE] = value;
    } else {
        g_memory[page - g_pages][address % PAGE_SIZE] = value;
    }
    return true;
}

static uint32_t
__RunTransfer(void)
{
    uint64_t address = g_registers[TESTDEV_REGISTER_ADDRESS_LOW / 4] |
                       ((uint64_t)g_registers[TESTDEV_REGISTER_ADDRESS_HIGH / 4] << 32);
    uint32_t length = g_registers[TESTDEV_REGISTER_LENGTH / 4];

    if ((g_registers[TESTDEV_REGISTER_DOORBELL / 4] & TESTDEV_DOORBELL_ARM) == 0) {
        return TESTDEV_RESULT_NOT_ARMED;
    }
    g_registers[TESTDEV_REGISTER_DOORBELL / 4] = 0;
    if (length == 0) {
        return TESTDEV_RESULT_BAD_LENGTH;
    }

    assert(g_context.Open && "a transfer without a DMA context");
    assert((g_busFlags & DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE) != 0 && "a transfer without bus mastering");
    assert(g_transferCount < MAX_TRANSFERS);
    g_transfers[g_transferCount++] = (struct Transfer) { .Address = address, .Length = length };

    for (uint32_t i = 0; i < length; i++) {
        if (!__WriteByte(address + i, (uint8_t)(TESTDEV_PATTERN >> ((i % 4) * 8)))) {
            return TESTDEV_RESULT_WRITE_REFUSED;
        }
    }
    return __CompareMemory(length);
}

size_t
DeviceIoRead(
    DeviceIo_t* ioSpace,
    size_t      offset,
    size_t      length)
{
    (void)ioSpace;
    assert(g_acquired && length == TESTDEV_REGISTER_SIZE && offset < TESTDEV_BAR_LENGTH);
    g_registerAccesses++;
    if (offset == TESTDEV_REGISTER_TRIGGER) {
        g_registers[TESTDEV_REGISTER_RESULT / 4] = __RunTransfer();
        return 0;
    }
    return g_registers[offset / 4];
}

oserr_t
DeviceIoWrite(
    DeviceIo_t* ioSpace,
    size_t      offset,
    size_t      value,
    size_t      length)
{
    (void)ioSpace;
    assert(g_acquired && length == TESTDEV_REGISTER_SIZE && offset < TESTDEV_BAR_LENGTH);
    assert(offset != TESTDEV_REGISTER_TRIGGER && offset != TESTDEV_REGISTER_RESULT);
    g_registerAccesses++;
    if (__MustFail("DeviceIoWrite")) {
        return OS_EINVALPARAMS;
    }
    g_registers[offset / 4] = (uint32_t)value;
    if (offset == TESTDEV_REGISTER_DOORBELL) {
        g_registers[TESTDEV_REGISTER_RESULT / 4] = TESTDEV_RESULT_BUSY;
    }
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    DeviceIo_t* ioSpace)
{
    (void)ioSpace;
    assert(!g_acquired && (g_busFlags & DEVICEMANAGER_IOCTL_MMIO_ENABLE) != 0);
    if (__MustFail("DeviceIoAcquire")) {
        return OS_EBUSY;
    }
    g_acquired = true;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    DeviceIo_t* ioSpace)
{
    (void)ioSpace;
    assert(g_acquired);
    if (__MustFail("DeviceIoRelease")) {
        return OS_EBUSY;
    }
    g_acquired = false;
    return OS_EOK;
}

oserr_t
OSDeviceIOCtl(
    uuid_t                  deviceID,
    enum OSIOCtlRequest     request,
    void*                   buffer,
    size_t                  length)
{
    struct OSIOCtlBusControl* control = buffer;

    (void)deviceID;
    assert(request == OSIOCTLREQUEST_BUS_CONTROL && length == sizeof(*control));
    if (__MustFail("OSDeviceIOCtl")) {
        return OS_EPERMISSIONS;
    }
    // deviced refuses bus mastering to a driver without a DMA context.
    assert((control->Flags & DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE) == 0 || g_context.Open);
    g_busFlags = control->Flags;
    return OS_EOK;
}

// The kernel reads the pending fault while the driver sleeps.
int
TestThrdSleep(
    const struct timespec* duration,
    struct timespec*       remaining)
{
    struct Page* page;

    (void)remaining;
    if (__MustFail("thrd_sleep")) {
        return -1;
    }
    if (!g_faultPending || duration->tv_sec * 1000 + duration->tv_nsec / 1000000 < FAULT_POLL_MS) {
        return 0;
    }
    page = __FindMapping(g_pendingFault.Address);
    g_pendingFault.Kind = page != NULL ? FaultPermission : FaultNoMapping;
    assert(g_faultCount < MAX_TRANSFERS);
    g_faults[g_faultCount++] = g_pendingFault;
    g_faultPending = false;
    return 0;
}

oserr_t
DMAOpen(
    uuid_t              device,
    uint64_t            addressLimit,
    struct DMAContext** contextOut)
{
    (void)device;
    assert(addressLimit == UINT64_MAX && *contextOut == NULL);
    // A failed open can leave a context that only DMAClose accepts.
    g_context.Open = !__MustFail("DMAOpen");
    *contextOut = &g_context;
    return g_context.Open ? OS_EOK : OS_EPROTOCOL;
}

oserr_t
DMAClose(
    struct DMAContext** context)
{
    if (*context == NULL) {
        return OS_EOK;
    }
    if (__MustFail("DMAClose")) {
        return OS_EUNKNOWN;
    }
    for (uint32_t i = 0; i < PAGE_COUNT; i++) {
        if (g_pages[i].Allocated && g_pages[i].DeviceAddress != 0) {
            return OS_EBUSY;
        }
    }
    g_context.Open = false;
    *context = NULL;
    return OS_EOK;
}

oserr_t
DMAContextGetFlags(
    struct DMAContext* context,
    uint32_t*          flagsOut)
{
    assert(context->Open);
    if (__MustFail("DMAContextGetFlags")) {
        return OS_EINVALPARAMS;
    }
    *flagsOut = g_translated ? DMA_CONTEXT_TRANSLATED : 0;
    return OS_EOK;
}

oserr_t
DMAAllocate(
    struct DMAContext*            context,
    const struct DMARequirements* requirements,
    struct DMABuffer**            bufferOut)
{
    assert(context->Open && *bufferOut == NULL && requirements->Length == PAGE_SIZE);
    if (__MustFail("DMAAllocate")) {
        return OS_EOOM;
    }
    g_buffer.Page = __AllocatePage();
    g_buffer.Segment.Address = __MapPage(g_buffer.Page, true);
    g_buffer.Segment.Length = PAGE_SIZE;
    *bufferOut = &g_buffer;
    return OS_EOK;
}

void*
DMABufferData(
    const struct DMABuffer* buffer)
{
    if (__MustFail("DMABufferData")) {
        return NULL;
    }
    return &g_memory[buffer->Page][0];
}

size_t
DMABufferSize(
    const struct DMABuffer* buffer)
{
    (void)buffer;
    return PAGE_SIZE;
}

const struct DMASegment*
DMABufferSegments(
    const struct DMABuffer* buffer,
    uint32_t*               countOut)
{
    *countOut = 1;
    return &buffer->Segment;
}

oserr_t
DMAFree(
    struct DMABuffer** buffer)
{
    if (*buffer == NULL) {
        return OS_EOK;
    }
    if (__MustFail("DMAFree")) {
        return OS_ETIMEOUT;
    }
    g_pages[(*buffer)->Page].Allocated = false;
    if (g_defect != DefectStaleAfterFree) {
        g_pages[(*buffer)->Page].DeviceAddress = 0;
    }
    *buffer = NULL;
    return OS_EOK;
}

oserr_t
DMACreateStorage(
    struct DMAContext* context,
    size_t             size,
    OSHandle_t*        handleOut)
{
    assert(context->Open && size == PAGE_SIZE);
    if (__MustFail("DMACreateStorage")) {
        return OS_EOOM;
    }
    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = __AllocatePage();
    return OS_EOK;
}

void*
SHMBuffer(
    OSHandle_t* handle)
{
    if (__MustFail("SHMBuffer")) {
        return NULL;
    }
    return &g_memory[handle->ID][0];
}

oserr_t
SHMRelease(
    OSHandle_t* handle)
{
    if (__MustFail("SHMRelease")) {
        return OS_EUNKNOWN;
    }
    g_pages[handle->ID].Allocated = false;
    return OS_EOK;
}

oserr_t
DMAMapSHMDirect(
    struct DMAContext*               context,
    const OSHandle_t*                buffer,
    size_t                           offset,
    size_t                           length,
    enum DMADirection                direction,
    const struct DMAMapRequirements* requirements,
    struct DMAMapping**              mappingOut)
{
    assert(context->Open && offset == 0 && length == PAGE_SIZE && requirements == NULL && *mappingOut == NULL);
    if (__MustFail("DMAMapSHMDirect")) {
        return OS_ENOENT;
    }
    g_mapping.Page = buffer->ID;
    g_mapping.InTransfer = false;
    g_mapping.Segment.Address = __MapPage(
        buffer->ID,
        direction != DMAToDevice || g_defect == DefectReadOnlyIsWritable
    );
    g_mapping.Segment.Length = PAGE_SIZE;
    *mappingOut = &g_mapping;
    return OS_EOK;
}

const struct DMASegment*
DMAMappingSegments(
    const struct DMAMapping* mapping,
    uint32_t*                countOut)
{
    *countOut = 1;
    return &mapping->Segment;
}

oserr_t
DMABeginTransfer(
    struct DMAMapping*   mapping,
    size_t               offset,
    size_t               length,
    enum SHMWaitMode     mode,
    const OSTimestamp_t* deadline)
{
    (void)mode;
    (void)deadline;
    assert(!mapping->InTransfer && offset == 0 && length == PAGE_SIZE);
    if (__MustFail("DMABeginTransfer")) {
        return OS_EBUSY;
    }
    mapping->InTransfer = true;
    return OS_EOK;
}

oserr_t
DMAEndTransfer(
    struct DMAMapping* mapping,
    size_t             completedLength)
{
    assert(mapping->InTransfer && completedLength <= PAGE_SIZE);
    if (__MustFail("DMAEndTransfer")) {
        return OS_EUNKNOWN;
    }
    mapping->InTransfer = false;
    return OS_EOK;
}

oserr_t
DMAUnmap(
    struct DMAMapping** mapping)
{
    if (__MustFail("DMAUnmap")) {
        return OS_ETIMEOUT;
    }
    if ((*mapping)->InTransfer) {
        return OS_EBUSY;
    }
    g_pages[(*mapping)->Page].DeviceAddress = 0;
    *mapping = NULL;
    return OS_EOK;
}

static void
__Reset(
    bool        translated,
    enum Defect defect)
{
    memset(g_pages, 0, sizeof(g_pages));
    memset(g_registers, 0, sizeof(g_registers));
#if defined(TESTDEV_RESERVED_ADDRESS)
    memset(g_reservedMemory, 0, sizeof(g_reservedMemory));
#endif
    g_registers[TESTDEV_REGISTER_RESULT / 4] = TESTDEV_RESULT_IDLE;
    g_translated = translated;
    g_defect = defect;
    g_secondStep = TESTDEV_RESULT_MISMATCH;
    g_acquired = false;
    g_registerAccesses = 0;
    g_busFlags = 0;
    g_context.Open = false;
    g_faultPending = false;
    g_faultCount = 0;
    g_transferCount = 0;
    g_failAt = 0;
    g_calls = 0;
    g_failedCall = NULL;
    g_logLength = 0;
    g_log[0] = '\0';
}

static BusDevice_t
__TestDevice(void)
{
    BusDevice_t device = { 0 };

    device.IoSpaces[0].Type = DeviceIoMemoryBased;
    device.IoSpaces[0].Access.Memory.Length = TESTDEV_BAR_LENGTH;
    return device;
}

static uint32_t
__CountLines(
    const char* text)
{
    uint32_t count = 0;

    for (const char* at = strstr(g_log, text); at != NULL; at = strstr(at + 1, text)) {
        count++;
    }
    return count;
}

static void
__RunDevice(void)
{
    BusDevice_t device = __TestDevice();

    TestdevTestDevice(&device);
}

static void
__AssertAllReleased(void)
{
    for (uint32_t i = 0; i < PAGE_COUNT; i++) {
        assert(!g_pages[i].Allocated && g_pages[i].DeviceAddress == 0);
    }
    assert(!g_acquired && !g_context.Open);
}

static void
__AssertTransfer(
    uint32_t index,
    uint64_t address,
    uint32_t length)
{
    assert(g_transfers[index].Address == address);
    assert(g_transfers[index].Length == length);
}

static void
__AssertFault(
    uint32_t       index,
    uint64_t       address,
    enum FaultKind kind)
{
    assert(g_faults[index].Address == address);
    assert(g_faults[index].Kind == kind);
}

// Checks case 6 after the other five: the transfer to the reserved page went
// through and its bytes are there, and the page behind it gave the fifth fault.
static void
__AssertReservedCase(void)
{
#if defined(TESTDEV_RESERVED_ADDRESS)
    __AssertTransfer(5, TESTDEV_RESERVED_ADDRESS, 4);
    __AssertTransfer(6, TESTDEV_RESERVED_ADDRESS + PAGE_SIZE, 4);
    __AssertFault(4, TESTDEV_RESERVED_ADDRESS + PAGE_SIZE, FaultNoMapping);
    assert(TestdevHoldsPattern(&g_reservedMemory[0], 4) && g_reservedMemory[4] == 0);
    assert(__CountLines("case 6 (the reserved memory of the device): 4 bytes at 0x800000 went through, "
                        "result 0x0: PASS\n") == 1);
    assert(__CountLines("case 6 (the page behind the reserved memory): 4 bytes at 0x801000 refused, "
                        "result 0xdead0002: PASS\n") == 1);
#endif
}

// A right kernel and unit. The second step of the device can end in three ways,
// and none of them may matter in the cases 1 to 5.
static void
__TestTranslatedRun(void)
{
    static const uint32_t steps[] = {
        TESTDEV_RESULT_SUCCESS, TESTDEV_RESULT_READ_FAILED, TESTDEV_RESULT_MISMATCH
    };
    // Case 6 has two transfers, and the second one is refused.
    const uint32_t transfers = CASE_COUNT == 6 ? 7 : 5;
    const uint32_t faults = CASE_COUNT == 6 ? 5 : 4;
    char           text[64];

    snprintf(&text[0], sizeof(text), "IOMMU test device: PASS, %u cases\n", (unsigned int)CASE_COUNT);
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        __Reset(true, DefectNone);
        g_secondStep = steps[i];
        __RunDevice();
        assert(__CountLines(text) == 1);
        assert(__CountLines(": PASS\n") == transfers && __CountLines("FAILED") == 0);

        // The SMMUv3 of QEMU reports a fault for every 4 bytes that are refused.
        // Each case must cause one fault, so no refused part may be longer.
        assert(g_transferCount == transfers);
        __AssertTransfer(0, FIRST_ADDRESS, 4);
        __AssertTransfer(1, 0x8000, 4);
        __AssertTransfer(2, FIRST_ADDRESS + PAGE_SIZE, 4);
        __AssertTransfer(3, FIRST_ADDRESS + PAGE_SIZE - 4, 8);
        __AssertTransfer(4, FIRST_ADDRESS, 4);

        // Case 4 faults on the page behind the buffer, which held the mapping
        // of case 3 before.
        assert(g_faultCount == faults && !g_faultPending);
        __AssertFault(0, 0x8000, FaultNoMapping);
        __AssertFault(1, FIRST_ADDRESS + PAGE_SIZE, FaultPermission);
        __AssertFault(2, FIRST_ADDRESS + PAGE_SIZE, FaultNoMapping);
        __AssertFault(3, FIRST_ADDRESS, FaultNoMapping);
        __AssertReservedCase();
        __AssertAllReleased();
    }
}

// Without an IOMMU only the cases inside memory of the driver may run. The
// model fails the test if a write lands anywhere else.
static void
__TestDirectRun(void)
{
    __Reset(false, DefectNone);
    __RunDevice();
    assert(__CountLines("IOMMU test device: PASS, 2 cases\n") == 1);
    assert(__CountLines(CASE_COUNT == 6 ? "cases 2, 4, 5 and 6 are skipped: no unit translates, "
                                        : "cases 2, 4 and 5 are skipped: no unit translates, ") == 1);
    assert(__CountLines("went through, no unit translates") == 2);
    assert(__CountLines("FAILED") == 0);
    assert(g_transferCount == 2 && g_faultCount == 0);
    __AssertAllReleased();
}

// Runs a kernel or unit with a defect. Exactly the named cases must fail, and
// the final line must say so. A case fails when one of its lines says so.
static void
__ExpectFailedCases(
    enum Defect defect,
    const char* failedCases)
{
    char text[64];

    __Reset(true, defect);
    __RunDevice();
    for (char number = '1'; number <= '0' + CASE_COUNT; number++) {
        const char* line;
        uint32_t    lines = 0;
        bool        failed = false;

        snprintf(&text[0], sizeof(text), "IOMMU test device: case %c (", number);
        for (line = strstr(g_log, text); line != NULL; line = strstr(line + 1, text)) {
            failed |= memmem(line, (size_t)(strchr(line, '\n') - line), "FAILED", 6) != NULL;
            lines++;
        }
        assert(lines == (number == '6' ? 2U : 1U));
        assert(failed == (strchr(failedCases, number) != NULL));
    }
    snprintf(&text[0], sizeof(text), "FAILED, %zu of %u cases had the wrong outcome", strlen(failedCases),
             (unsigned int)CASE_COUNT);
    assert(__CountLines(text) == 1);
    assert(__CountLines("IOMMU test device: PASS") == 0);
}

static void
__TestDefects(void)
{
    __ExpectFailedCases(DefectReadOnlyIsWritable, "3");
    __ExpectFailedCases(DefectStaleAfterFree, "5");
    __ExpectFailedCases(DefectNothingRefused, WITH_CASE_6("245"));
    __ExpectFailedCases(DefectMappedRefused, WITH_CASE_6("1"));
    __ExpectFailedCases(DefectWrongPage, WITH_CASE_6("1"));
    __ExpectFailedCases(DefectRefusedButWritten, "3");
#if defined(TESTDEV_RESERVED_ADDRESS)
    __ExpectFailedCases(DefectReservedNotMapped, "6");
    assert(__CountLines("(the reserved memory of the device): 4 bytes at 0x800000 refused") == 1);
    __ExpectFailedCases(DefectReservedElsewhere, "6");
    assert(__CountLines("did not find the pattern at the physical address") == 1);
    __ExpectFailedCases(DefectReservedTooLong, "6");
    assert(__CountLines("(the page behind the reserved memory): 4 bytes at 0x801000 went through") == 1);
#endif
}

// A device that is not iommu-testdev is left alone with one line.
static void
__AssertLeftAlone(
    BusDevice_t* device)
{
    TestdevTestDevice(device);
    assert(__CountLines("is left alone") == 1 && __CountLines("\n") == 1);
    assert(g_transferCount == 0 && !g_acquired && !g_context.Open);
}

static void
__TestOtherDevices(void)
{
    BusDevice_t device;

    // pci-testdev has I/O ports in its second BAR. None of its registers may be
    // read, and its bus control must stay as it was.
    __Reset(true, DefectNone);
    device = __TestDevice();
    device.IoSpaces[1].Type = DeviceIoPortBased;
    device.IoSpaces[1].Access.Port.Length = 256;
    __AssertLeftAlone(&device);
    assert(g_registerAccesses == 0 && g_busFlags == 0);

    // A second BAR in the last place counts as well.
    __Reset(true, DefectNone);
    device = __TestDevice();
    device.IoSpaces[DEVICEMANAGER_MAX_IOSPACES - 1].Type = DeviceIoMemoryBased;
    __AssertLeftAlone(&device);
    assert(g_registerAccesses == 0);

    __Reset(true, DefectNone);
    device = __TestDevice();
    device.IoSpaces[0].Access.Memory.Length = 2 * TESTDEV_BAR_LENGTH;
    __AssertLeftAlone(&device);
    assert(g_registerAccesses == 0);

    __Reset(true, DefectNone);
    device = __TestDevice();
    device.IoSpaces[0].Type = DeviceIoPortBased;
    __AssertLeftAlone(&device);
    assert(g_registerAccesses == 0);

    // The right BARs with a result register that does not read "idle". Only
    // that register is read.
    __Reset(true, DefectNone);
    g_registers[TESTDEV_REGISTER_RESULT / 4] = 0;
    device = __TestDevice();
    __AssertLeftAlone(&device);
    assert(g_registerAccesses == 1);
}

static void
__TestOutcomes(void)
{
    assert(TestdevGetOutcome(TESTDEV_RESULT_WRITE_REFUSED) == TestdevOutcomeRefused);
    assert(TestdevGetOutcome(TESTDEV_RESULT_SUCCESS) == TestdevOutcomeWritten);
    assert(TestdevGetOutcome(TESTDEV_RESULT_READ_FAILED) == TestdevOutcomeWritten);
    assert(TestdevGetOutcome(TESTDEV_RESULT_MISMATCH) == TestdevOutcomeWritten);
    assert(TestdevGetOutcome(TESTDEV_RESULT_IDLE) == TestdevOutcomeNotRun);
    assert(TestdevGetOutcome(TESTDEV_RESULT_BUSY) == TestdevOutcomeNotRun);
    assert(TestdevGetOutcome(TESTDEV_RESULT_BAD_LENGTH) == TestdevOutcomeNotRun);
    assert(TestdevGetOutcome(TESTDEV_RESULT_NOT_ARMED) == TestdevOutcomeNotRun);
    assert(TestdevGetOutcome(TESTDEV_RESULT_BAD_ATTRIBUTE) == TestdevOutcomeNotRun);
    assert(TestdevGetOutcome(0x1234) == TestdevOutcomeNotRun);
}

// The address registers hold both halves of a 64-bit address.
static void
__TestHighAddress(void)
{
    BusDevice_t device = __TestDevice();
    uint32_t    result = 0;

    __Reset(true, DefectNone);
    g_acquired = true;
    g_context.Open = true;
    g_busFlags = DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE;
    assert(TestdevTransfer(&device.IoSpaces[0], 0x123456789000ULL, 32, &result) == OS_EOK);
    assert(result == TESTDEV_RESULT_WRITE_REFUSED && g_transferCount == 1);
    __AssertTransfer(0, 0x123456789000ULL, 32);

    assert(TestdevSetPhysicalAddress(&device.IoSpaces[0], 0x9ABCDEF01000ULL) == OS_EOK);
    assert(g_registers[0x1C / 4] == 0xDEF01000U && g_registers[0x20 / 4] == 0x9ABCU);
}

// Returns true for a call that gives something back. If it fails, the driver
// cannot release everything.
static bool
__IsReleaseCall(
    const char* name)
{
    static const char* const names[] = { "DMAFree", "DMAUnmap", "DMAEndTransfer", "SHMRelease", "DMAClose" };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(names[i], name) == 0) {
            return true;
        }
    }
    return false;
}

// Makes every call fail once, one per run. Each run must name the failure, must
// not pass and must release what it can.
static void
__TestFailedCalls(
    bool translated)
{
    for (uint32_t call = 1;; call++) {
        __Reset(translated, DefectNone);
        g_failAt = call;
        __RunDevice();
        if (g_failedCall == NULL) {
            assert(call > 1 && __CountLines("IOMMU test device: PASS") == 1);
            return;
        }

        assert(__CountLines("failed") + __CountLines("has no CPU view") >= 1);
        if (strcmp(g_failedCall, "DeviceIoRelease") == 0) {
            // The test itself is over by then and has passed.
            continue;
        }
        assert(__CountLines("IOMMU test device: PASS") == 0);
        if (!__IsReleaseCall(g_failedCall)) {
            __AssertAllReleased();
        }
        assert(!g_acquired);
    }
}

int
main(
    int    argc,
    char** argv)
{
    if (argc == 3 && strcmp(argv[1], "log") == 0) {
        __Reset(strcmp(argv[2], "translated") == 0, DefectNone);
        __RunDevice();
        fputs(g_log, stdout);
        return 0;
    }

    __TestOutcomes();
    __TestHighAddress();
    __TestTranslatedRun();
    __TestDirectRun();
    __TestDefects();
    __TestOtherDevices();
    __TestFailedCalls(true);
    __TestFailedCalls(false);
    puts("iommu-testdev driver: passed");
    return 0;
}
