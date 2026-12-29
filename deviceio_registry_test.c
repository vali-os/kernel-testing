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
 * Host test of the device I/O registry (kernel/deviceio.c) with the real
 * list of libds. The handle layer is faked: a destroyed handle is only
 * cleaned up when the test runs the fake janitor, as the kernel's janitor
 * thread runs some time after the destroy.
 *
 * Checked:
 *   DestroySystemDeviceIo takes the range out of the registry at once, so
 *   the same range can be registered again before the janitor runs. The
 *   janitor then only frees the entry.
 *   A range that is still acquired stays registered, and the janitor logs it.
 *   A handle the caller does not hold is refused, and a failing handle
 *   destroy is returned.
 *   A handle that is cleaned up without DestroySystemDeviceIo, as when a
 *   process ends, still removes its entry.
 *   The overlap check of RegisterSystemDeviceIo, for memory and for ports:
 *   equal, contained, containing and partly overlapping ranges are refused,
 *   adjacent ranges are accepted.
 */

#include <arch/cpu.h>
#include <arch/firmware.h>
#include <os/osdefs.h>
#include <ds/list.h>
// The host-only libds initializer includes a trailing semicolon; use its value
// here so the real kernel file's static list initializer is valid C.
#undef SYNC_INIT
#define SYNC_INIT { 0 }
#ifndef DEVICEIO_SOURCE
#define DEVICEIO_SOURCE "../kernel/deviceio.c"
#endif
#include DEVICEIO_SOURCE
#include "../librt/libds/list.c"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

// The most handles one run creates.
#define TEST_HANDLE_COUNT 64

/**
 * Where a fake handle is. A destroyed handle waits for the fake janitor.
 */
enum TestHandleState {
    TestHandleUnused,
    TestHandleLive,
    TestHandleDestroyed,
    TestHandleCleaned
};

struct TestHandle {
    enum TestHandleState State;
    HandleDestructorFn   Destructor;
    void*                Resource;
    // Other references to the handle. DestroyHandle drops one of them first.
    unsigned int         ExtraReferences;
    // The handle exists, but the calling process holds no grant for it.
    int                  Foreign;
};

static struct TestHandle g_handles[TEST_HANDLE_COUNT];
static uuid_t            g_nextHandle = 1;
static oserr_t           g_destroyFailure;
static unsigned int      g_allocations;
static unsigned int      g_keptWarnings;
static unsigned int      g_overlapWarnings;

void*
kmalloc(size_t length)
{
    g_allocations++;
    return malloc(length);
}

void
kfree(void* allocation)
{
    CHECK(g_allocations != 0);
    g_allocations--;
    free(allocation);
}

uuid_t
CreateHandle(HandleType_t type, HandleDestructorFn grantCleanup, HandleDestructorFn globalCleanup, void* resource)
{
    struct TestHandle* handle;

    CHECK(type == HandleTypeGeneric && grantCleanup == NULL && globalCleanup != NULL);
    CHECK(g_nextHandle < TEST_HANDLE_COUNT);
    handle = &g_handles[g_nextHandle];
    handle->State = TestHandleLive;
    handle->Destructor = globalCleanup;
    handle->Resource = resource;
    handle->ExtraReferences = 0;
    handle->Foreign = 0;
    return g_nextHandle++;
}

void*
LookupHandle(uuid_t id, HandleType_t type)
{
    CHECK(type == HandleTypeGeneric);
    if (id == UUID_INVALID || id >= TEST_HANDLE_COUNT || g_handles[id].State != TestHandleLive ||
        g_handles[id].Foreign) {
        return NULL;
    }
    return g_handles[id].Resource;
}

oserr_t
DestroyHandle(uuid_t id)
{
    if (g_destroyFailure != OS_EOK) {
        return g_destroyFailure;
    }
    if (id == UUID_INVALID || id >= TEST_HANDLE_COUNT || g_handles[id].State != TestHandleLive ||
        g_handles[id].Foreign) {
        return OS_ENOENT;
    }
    if (g_handles[id].ExtraReferences != 0) {
        g_handles[id].ExtraReferences--;
        return OS_EINCOMPLETE;
    }
    g_handles[id].State = TestHandleDestroyed;
    return OS_EOK;
}

// Runs the destructors of the destroyed handles, as the kernel's janitor
// thread does some time after DestroyHandle.
static void
__RunJanitor(void)
{
    for (uuid_t id = 1; id < g_nextHandle; id++) {
        if (g_handles[id].State == TestHandleDestroyed) {
            g_handles[id].Destructor(g_handles[id].Resource);
            g_handles[id].State = TestHandleCleaned;
        }
    }
}

oserr_t
ArchFirmwareClassifyMemory(uint64_t physical, size_t length, FirmwareMemoryClassification_t* classificationOut)
{
    // Every range of this test is device registers. The RAM check has its
    // own test (deviceio_mapping_test.c).
    (void)physical;
    (void)length;
    memset(classificationOut, 0, sizeof(*classificationOut));
    classificationOut->Class = FirmwareMemoryClassDevice;
    return OS_EOK;
}

size_t
GetMemorySpacePageSize(void)
{
    return 4096;
}

MemorySpace_t*
GetCurrentMemorySpace(void)
{
    return NULL;
}

uuid_t
GetCurrentMemorySpaceHandle(void)
{
    return 5;
}

uuid_t
ArchProcessorCoreId(void)
{
    return 0;
}

oserr_t
MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* mapping)
{
    (void)space;
    *mapping = 0x10000000 + options->PhysicalStart % 0x1000000;
    return OS_EOK;
}

oserr_t
MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    (void)space;
    (void)address;
    (void)length;
    return OS_EOK;
}

oserr_t
ArchIoSetAccess(uuid_t coreId, MemorySpace_t* memorySpace, uint16_t port, int enable)
{
    (void)coreId;
    (void)memorySpace;
    (void)port;
    (void)enable;
    return OS_EOK;
}

Thread_t*
ThreadCurrentForCore(uuid_t coreId)
{
    (void)coreId;
    return NULL;
}

const char*
ThreadName(Thread_t* thread)
{
    (void)thread;
    return "deviced";
}

uuid_t
ThreadHandle(Thread_t* thread)
{
    (void)thread;
    return 9;
}

// Counts the warnings the tests look for: a destroyed range that stays
// registered, and a refused overlap.
void
LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    if (level != OSSYSLOGLEVEL_WARNING) {
        return;
    }
    if (strstr(format, "keeping its registration") != NULL) {
        g_keptWarnings++;
    }
    if (strstr(format, "__DetectIoOverlaps found overlap in device io space") != NULL) {
        g_overlapWarnings++;
    }
}

static DeviceIo_t
__Memory(uintptr_t physical, size_t length)
{
    DeviceIo_t io = { 0 };

    io.Type = DeviceIoMemoryBased;
    io.Access.Memory.PhysicalBase = physical;
    io.Access.Memory.Length = length;
    return io;
}

static DeviceIo_t
__Ports(uint16_t port, size_t length)
{
    DeviceIo_t io = { 0 };

    io.Type = DeviceIoPortBased;
    io.Access.Port.Base = port;
    io.Access.Port.Length = length;
    return io;
}

// Registers a range and checks the answer. A refusal must log one overlap
// warning and leave the registry as it was.
static void
__CheckRegister(DeviceIo_t io, oserr_t expected)
{
    unsigned int warnings = g_overlapWarnings;
    int          count = list_count(&g_ioSpaces);

    CHECK(RegisterSystemDeviceIo(&io) == expected);
    if (expected == OS_EOK) {
        CHECK(list_count(&g_ioSpaces) == count + 1 && g_overlapWarnings == warnings);
        CHECK(DestroySystemDeviceIo(io.Id) == OS_EOK);
        CHECK(list_count(&g_ioSpaces) == count);
    } else {
        CHECK(list_count(&g_ioSpaces) == count && g_overlapWarnings == warnings + 1);
    }
}

// A page of the PCI configuration space of one function is registered,
// used and destroyed, and then registered again at once, as the AML handler
// of deviced does for two accesses in a row.
static void
__TestDestroyThenRegister(void)
{
    DeviceIo_t first = __Memory(0xB00F8000, 0x1000);
    DeviceIo_t second = __Memory(0xB00F8000, 0x1000);
    DeviceIo_t ports = __Ports(0xCF8, 8);

    CHECK(RegisterSystemDeviceIo(&first) == OS_EOK);
    CHECK(AcquireSystemDeviceIo(&first) == OS_EOK);
    CHECK(ReleaseSystemDeviceIo(&first) == OS_EOK);
    CHECK(DestroySystemDeviceIo(first.Id) == OS_EOK);
    CHECK(list_count(&g_ioSpaces) == 0);

    // The janitor has not run yet. The range is free all the same.
    CHECK(g_handles[first.Id].State == TestHandleDestroyed);
    CHECK(RegisterSystemDeviceIo(&second) == OS_EOK && second.Id != first.Id);
    CHECK(AcquireSystemDeviceIo(&second) == OS_EOK);

    // The janitor only frees the removed entry. The new registration stays.
    __RunJanitor();
    CHECK(list_count(&g_ioSpaces) == 1 && g_allocations == 1);
    CHECK(ReleaseSystemDeviceIo(&second) == OS_EOK);
    CHECK(DestroySystemDeviceIo(second.Id) == OS_EOK);
    __RunJanitor();
    CHECK(list_count(&g_ioSpaces) == 0 && g_allocations == 0);

    // A range removed from the middle of the registry. The janitor must not
    // take it out a second time, which would change the list around it.
    {
        DeviceIo_t below = __Memory(0xB0000000, 0x1000);
        DeviceIo_t middle = __Memory(0xB0001000, 0x1000);
        DeviceIo_t above = __Memory(0xB0002000, 0x1000);

        CHECK(RegisterSystemDeviceIo(&below) == OS_EOK);
        CHECK(RegisterSystemDeviceIo(&middle) == OS_EOK);
        CHECK(RegisterSystemDeviceIo(&above) == OS_EOK);
        CHECK(DestroySystemDeviceIo(middle.Id) == OS_EOK);
        __RunJanitor();
        CHECK(list_count(&g_ioSpaces) == 2);
        CHECK(list_find_value(&g_ioSpaces, VOID_KEY(below.Id)) != NULL);
        CHECK(list_find_value(&g_ioSpaces, VOID_KEY(above.Id)) != NULL);
        CHECK(DestroySystemDeviceIo(below.Id) == OS_EOK);
        CHECK(DestroySystemDeviceIo(above.Id) == OS_EOK);
        __RunJanitor();
        CHECK(list_count(&g_ioSpaces) == 0 && g_allocations == 0);
    }

    // The same for the legacy configuration ports.
    CHECK(RegisterSystemDeviceIo(&ports) == OS_EOK);
    CHECK(DestroySystemDeviceIo(ports.Id) == OS_EOK);
    ports.Id = UUID_INVALID;
    CHECK(RegisterSystemDeviceIo(&ports) == OS_EOK);
    CHECK(DestroySystemDeviceIo(ports.Id) == OS_EOK);
    __RunJanitor();
    CHECK(list_count(&g_ioSpaces) == 0 && g_allocations == 0 && g_keptWarnings == 0);
    puts("Device IO registry: a destroyed range can be registered again at once, before the janitor runs passed");
}

// A range that is still acquired keeps its registration when it is
// destroyed, as its mapping still exists.
static void
__TestDestroyAcquired(void)
{
    DeviceIo_t io = __Memory(0xFE000000, 0x2000);
    DeviceIo_t again = __Memory(0xFE000000, 0x2000);
    DeviceIOEntry_t* entry;

    CHECK(RegisterSystemDeviceIo(&io) == OS_EOK);
    CHECK(AcquireSystemDeviceIo(&io) == OS_EOK);
    entry = list_find_value(&g_ioSpaces, VOID_KEY(io.Id));
    CHECK(entry != NULL);
    CHECK(DestroySystemDeviceIo(io.Id) == OS_EOK);
    CHECK(list_count(&g_ioSpaces) == 1);
    CHECK(RegisterSystemDeviceIo(&again) == OS_EBUSY);

    // The janitor logs it and keeps the entry.
    __RunJanitor();
    CHECK(g_keptWarnings == 1 && list_count(&g_ioSpaces) == 1);
    CHECK(RegisterSystemDeviceIo(&again) == OS_EBUSY);

    // Leave the registry empty for the next test. The handle is gone, so the
    // entry is removed by hand.
    CHECK(list_remove(&g_ioSpaces, &entry->Header) == 0);
    kfree(entry);
    g_overlapWarnings = 0;
    CHECK(g_allocations == 0);
    puts("Device IO registry: an acquired range stays registered when destroyed passed");
}

// A handle the caller does not hold is refused. A handle with another
// reference frees the range, and the entry is freed by the last reference.
// A failing handle destroy is returned. A handle cleaned up without
// DestroySystemDeviceIo, as when its process ends, removes its entry.
static void
__TestDestroyHandles(void)
{
    DeviceIo_t io = __Memory(0xC0000000, 0x1000);
    uuid_t     id;

    CHECK(DestroySystemDeviceIo(UUID_INVALID) == OS_ENOENT);
    CHECK(DestroySystemDeviceIo(TEST_HANDLE_COUNT - 1) == OS_ENOENT);

    // The registration of another process stays.
    CHECK(RegisterSystemDeviceIo(&io) == OS_EOK);
    g_handles[io.Id].Foreign = 1;
    CHECK(DestroySystemDeviceIo(io.Id) == OS_ENOENT);
    CHECK(list_count(&g_ioSpaces) == 1);
    g_handles[io.Id].Foreign = 0;
    CHECK(DestroySystemDeviceIo(io.Id) == OS_EOK);
    __RunJanitor();
    CHECK(list_count(&g_ioSpaces) == 0 && g_allocations == 0);
    io.Id = UUID_INVALID;

    CHECK(RegisterSystemDeviceIo(&io) == OS_EOK);
    g_handles[io.Id].ExtraReferences = 1;
    CHECK(DestroySystemDeviceIo(io.Id) == OS_EOK);
    CHECK(list_count(&g_ioSpaces) == 0 && g_handles[io.Id].State == TestHandleLive);
    CHECK(g_allocations == 1);
    CHECK(DestroyHandle(io.Id) == OS_EOK);
    __RunJanitor();
    CHECK(g_allocations == 0);

    io.Id = UUID_INVALID;
    CHECK(RegisterSystemDeviceIo(&io) == OS_EOK);
    g_destroyFailure = OS_EUNKNOWN;
    CHECK(DestroySystemDeviceIo(io.Id) == OS_EUNKNOWN);
    g_destroyFailure = OS_EOK;
    CHECK(DestroyHandle(io.Id) == OS_EOK);
    __RunJanitor();
    CHECK(g_allocations == 0);

    io.Id = UUID_INVALID;
    CHECK(RegisterSystemDeviceIo(&io) == OS_EOK);
    id = io.Id;
    CHECK(DestroyHandle(id) == OS_EOK);
    CHECK(list_count(&g_ioSpaces) == 1);
    __RunJanitor();
    CHECK(list_count(&g_ioSpaces) == 0 && g_allocations == 0);
    puts("Device IO registry: foreign, shared, failing and process-exit handles passed");
}

// The overlap check, for memory and for ports. The registered range is in
// the middle, and each case registers a second range against it.
static void
__TestOverlaps(void)
{
    DeviceIo_t memory = __Memory(0x40010000, 0x10000);
    DeviceIo_t ports = __Ports(0x100, 0x10);

    CHECK(RegisterSystemDeviceIo(&memory) == OS_EOK);
    __CheckRegister(__Memory(0x40010000, 0x10000), OS_EBUSY);  // equal
    __CheckRegister(__Memory(0x40014000, 0x1000), OS_EBUSY);   // contained
    __CheckRegister(__Memory(0x40000000, 0x30000), OS_EBUSY);  // containing
    __CheckRegister(__Memory(0x4000F000, 0x2000), OS_EBUSY);   // over the start
    __CheckRegister(__Memory(0x4001F000, 0x2000), OS_EBUSY);   // over the end
    __CheckRegister(__Memory(0x4000F000, 0x1001), OS_EBUSY);   // the first byte only
    __CheckRegister(__Memory(0x4001FFFF, 0x1000), OS_EBUSY);   // the last byte only
    __CheckRegister(__Memory(0x40000000, 0x10000), OS_EOK);    // adjacent below
    __CheckRegister(__Memory(0x40020000, 0x10000), OS_EOK);    // adjacent above

    // Ports and memory with the same numbers do not overlap.
    __CheckRegister(__Ports(0x40, 0x10), OS_EOK);
    CHECK(RegisterSystemDeviceIo(&ports) == OS_EOK);
    __CheckRegister(__Ports(0x100, 0x10), OS_EBUSY);           // equal
    __CheckRegister(__Ports(0x104, 0x4), OS_EBUSY);            // contained
    __CheckRegister(__Ports(0xF0, 0x40), OS_EBUSY);            // containing
    __CheckRegister(__Ports(0xF8, 0x10), OS_EBUSY);            // over the start
    __CheckRegister(__Ports(0x10C, 0x10), OS_EBUSY);           // over the end
    __CheckRegister(__Ports(0xFF, 0x2), OS_EBUSY);             // the first port only
    __CheckRegister(__Ports(0x10F, 0x1), OS_EBUSY);            // the last port only
    __CheckRegister(__Ports(0xF0, 0x10), OS_EOK);              // adjacent below
    __CheckRegister(__Ports(0x110, 0x10), OS_EOK);             // adjacent above
    __CheckRegister(__Memory(0x100, 0x10), OS_EOK);

    CHECK(DestroySystemDeviceIo(memory.Id) == OS_EOK);
    CHECK(DestroySystemDeviceIo(ports.Id) == OS_EOK);
    __RunJanitor();
    CHECK(list_count(&g_ioSpaces) == 0 && g_allocations == 0);
    puts("Device IO registry: equal, contained, containing and partial overlaps refused, adjacent accepted passed");
}

int
main(void)
{
    __TestDestroyThenRegister();
    __TestDestroyAcquired();
    __TestDestroyHandles();
    __TestOverlaps();
    return 0;
}
