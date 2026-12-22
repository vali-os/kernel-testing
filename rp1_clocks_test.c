/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Host test of the RP1 driver's clock block (modules/platform/rp1).
 * main.c and device.c are included below, so the test reaches their
 * file-local state. clocks.c, steps.c and service.c are linked in, and so is
 * the real firmware node decoder of libddk.
 *
 * Everything outside the module is faked here:
 * - The register range of the RP1 clock block, as a word array. Bit 28
 *   (ENABLED) of a clock CTRL register is read-only and follows bit 11
 *   (ENABLE) unless the input of that clock is marked stopped. A chosen
 *   write can fail, be dropped (it does not stick), or land late (the read
 *   right after it still shows the old value).
 * - The firmware node that deviced hands out, built from the properties of
 *   clocks@18000 of the bundled Raspberry Pi 5 tree, with knobs to change
 *   the compatible and the assigned rates.
 * - DeviceSetStage, DeviceGetResources, DeviceIoAcquire and DeviceIoRelease,
 *   DeviceControllerEnable and DeviceControllerDisable. Each records an event
 *   and checks that no clock request is being handled and that the service
 *   lock is free, since those calls reach deviced.
 * - The usched lock, and gracht: protocol registration and the answers.
 *
 * Every check is a CHECK line. A failed CHECK prints its line and exits
 * with status 1, which the mutation check of rp1_clocks_test.py looks for.
 */

#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ctt_clock_service_server.h>
#include <ctt_driver_service_server.h>
#include <ctt_gpio_service_server.h>
#include <ctt_pins_service_server.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/firmware-node.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <os/device.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>

#include "clocks.h"
#include "registers.h"

#define CHECK(x) do { if (!(x)) { printf("CHECK failed at line %d: %s\n", __LINE__, #x); fflush(stdout); exit(1); } } while (0)

#define DEVICE_ID    21U
#define OTHER_ID     22U
#define RANGE_ID     77U
#define RANGE_LENGTH 0x10038U
#define PHANDLE      0x02U
#define MAX_EVENTS   256U
#define MAX_WRITES   256U
#define MAX_DROPS    4U

// The values the firmware leaves in the clock block after the RP1 reset.
// The stopped clocks have distinct input, divider and other bits, so a
// restore that is not exact shows.
#define FOUND_UART_CTRL 0x00010020U
#define FOUND_UART_DIV  0x00000303U
#define FOUND_ETH_CTRL  0x000000a0U
#define FOUND_ETH_DIV   0x00000004U
#define FOUND_TSU_CTRL  0x00000040U
#define FOUND_TSU_DIV   0x00000002U

/////////////////////////////////////////////////////////////////////////////
// Events and logging

enum EventKind {
    EvNode,
    EvPrepare,
    EvStop,
    EvResources,
    EvAcquire,
    EvRelease,
    EvProtocol,
    EvEnable,
    EvDisable
};

struct Write {
    uint32_t Offset;
    uint32_t Value;
};

static enum EventKind g_events[MAX_EVENTS];
static uint32_t       g_eventCount;
static struct Write   g_writes[MAX_WRITES];
static uint32_t       g_writeCount;
static char           g_log[1 << 16];
static size_t         g_logLength;
static uint32_t       g_warnings;
static int            g_inHandler;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;
    int     written;

    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
    va_start(arguments, format);
    written = vsnprintf(g_log + g_logLength, sizeof(g_log) - g_logLength, format, arguments);
    va_end(arguments);
    if (written > 0 && g_logLength + (size_t)written + 1 < sizeof(g_log)) {
        g_logLength += (size_t)written;
        g_log[g_logLength++] = '\n';
        g_log[g_logLength] = '\0';
    }
}

static bool
__Logged(
    _In_ const char* text)
{
    return strstr(g_log, text) != NULL;
}

static void
__ClearLog(void)
{
    g_log[0] = '\0';
    g_logLength = 0;
    g_warnings = 0;
}

static bool __ServiceLockHeld(void);

// Every call that reaches deviced must come from registration or teardown,
// never from a clock request, and never with a lock of the requests held.
static void
__DevicedCall(
    _In_ enum EventKind kind)
{
    CHECK(!g_inHandler);
    CHECK(!__ServiceLockHeld());
    CHECK(g_eventCount < MAX_EVENTS);
    g_events[g_eventCount++] = kind;
}

static void
__ExpectEvents(
    _In_ const enum EventKind* expected,
    _In_ uint32_t              count)
{
    CHECK(g_eventCount == count);
    for (uint32_t i = 0; i < count; i++) {
        CHECK(g_events[i] == expected[i]);
    }
}

static bool
__HasEvent(
    _In_ enum EventKind kind)
{
    for (uint32_t i = 0; i < g_eventCount; i++) {
        if (g_events[i] == kind) {
            return true;
        }
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// Register model

static uint32_t g_registers[RANGE_LENGTH / 4];
static bool     g_acquired;
// Write numbers (1 = the first write after the knob is set) that fail, are
// dropped, or land late.
static uint32_t g_failWrite;
static uint32_t g_dropWrites[MAX_DROPS];
static uint32_t g_lateWrite;
static uint32_t g_knobBase;
// Pending late write: the next read of LateOffset returns LateValue.
static bool     g_lateActive;
static uint32_t g_lateOffset;
static uint32_t g_lateValue;
// CTRL registers whose input is stopped, so ENABLED never comes up.
static uint32_t g_stoppedControl;

static bool
__IsClockControl(
    _In_ uint32_t offset)
{
    return offset == RP1_CLK_SYS_CTRL || offset == RP1_CLK_UART_CTRL || offset == RP1_CLK_ETH_CTRL ||
           offset == RP1_CLK_ETH_TSU_CTRL;
}

static uint32_t
__Value(
    _In_ uint32_t offset)
{
    return g_registers[offset / 4];
}

static void
__SetRegister(
    _In_ uint32_t offset,
    _In_ uint32_t value)
{
    g_registers[offset / 4] = value;
}

// Stores a written value. ENABLED of a clock CTRL is not writable: it shows
// whether the output runs.
static void
__Store(
    _In_ uint32_t offset,
    _In_ uint32_t value)
{
    if (__IsClockControl(offset)) {
        value &= ~RP1_CLK_CTRL_ENABLED;
        if ((value & RP1_CLK_CTRL_ENABLE) && offset != g_stoppedControl) {
            value |= RP1_CLK_CTRL_ENABLED;
        }
    }
    __SetRegister(offset, value);
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    CHECK(g_acquired && ioSpace->Id == RANGE_ID);
    CHECK(length == 4 && (offset % 4) == 0 && offset < RANGE_LENGTH);
    if (g_lateActive && g_lateOffset == offset) {
        g_lateActive = false;
        return g_lateValue;
    }
    return __Value((uint32_t)offset);
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    uint32_t number;

    CHECK(g_acquired && ioSpace->Id == RANGE_ID);
    CHECK(length == 4 && (offset % 4) == 0 && offset < RANGE_LENGTH);
    CHECK(g_writeCount < MAX_WRITES);
    g_writes[g_writeCount++] = (struct Write) { (uint32_t)offset, (uint32_t)value };
    number = g_writeCount - g_knobBase;

    if (number == g_failWrite) {
        return OS_EDEVFAULT;
    }
    for (uint32_t i = 0; i < MAX_DROPS; i++) {
        if (g_dropWrites[i] == number) {
            return OS_EOK;
        }
    }
    if (number == g_lateWrite) {
        g_lateActive = true;
        g_lateOffset = (uint32_t)offset;
        g_lateValue = __Value((uint32_t)offset);
    }
    __Store((uint32_t)offset, (uint32_t)value);
    return OS_EOK;
}

// Arms the write knobs relative to the writes made so far.
static void
__ArmWrites(void)
{
    g_knobBase = g_writeCount;
}

static void
__ResetRegisters(void)
{
    memset(g_registers, 0, sizeof(g_registers));
    __SetRegister(RP1_PLL_SYS_CS, RP1_PLL_CS_LOCK | 1U);
    __SetRegister(RP1_PLL_SYS_PWR, 0);
    __SetRegister(RP1_PLL_SYS_FBDIV_INT, 20);
    __SetRegister(RP1_PLL_SYS_FBDIV_FRAC, 0);
    __SetRegister(RP1_PLL_SYS_PRIM, (5U << 16) | (1U << 12));
    __SetRegister(RP1_PLL_SYS_SEC, 8U << 8);
    __SetRegister(RP1_CLK_SYS_CTRL, 2U | RP1_CLK_CTRL_ENABLE | RP1_CLK_CTRL_ENABLED);
    __SetRegister(RP1_CLK_SYS_DIV_INT, 1);
    __SetRegister(RP1_CLK_UART_CTRL, FOUND_UART_CTRL);
    __SetRegister(RP1_CLK_UART_DIV_INT, FOUND_UART_DIV);
    __SetRegister(RP1_CLK_ETH_CTRL, FOUND_ETH_CTRL);
    __SetRegister(RP1_CLK_ETH_DIV_INT, FOUND_ETH_DIV);
    __SetRegister(RP1_CLK_ETH_TSU_CTRL, FOUND_TSU_CTRL);
    __SetRegister(RP1_CLK_ETH_TSU_DIV_INT, FOUND_TSU_DIV);
}

/////////////////////////////////////////////////////////////////////////////
// Firmware node model

// clocks@18000 of boot/rpi/firmware/bcm2712-rpi-5-b.dtb: pairs of phandle and
// clock number, and their rates.
static const uint32_t g_treeClocks[] = { 0, 1, 3, 9, 16, 4, 10, 12, 6, 13, 31, 32, 29 };
static const uint32_t g_treeRates[] = {
    1000000000, 1536000000, 200000000, 125000000, 125000000, 61440000, 153600000,
    200000000, 100000000, 50000000, 1000000, 200000000, 50000000
};
#define TREE_ENTRIES (sizeof(g_treeClocks) / sizeof(g_treeClocks[0]))

static const char* g_compatible;
static uint32_t    g_compatibleLength;
static uint32_t    g_assignedCells[64];
static uint32_t    g_assignedCellCount;
static uint32_t    g_rateCells[32];
static uint32_t    g_rateCellCount;
static bool        g_withAssigned;
static bool        g_withPhandle;
static oserr_t     g_nodeResult;
static uint8_t     g_node[4096];
static uint32_t    g_nodeLength;

static void
__PutU32(
    _In_ uint32_t value)
{
    memcpy(&g_node[g_nodeLength], &value, 4);
    g_nodeLength += 4;
}

static void
__PutProperty(
    _In_ const char*    name,
    _In_ const uint8_t* value,
    _In_ uint32_t       length)
{
    uint32_t nameLength = (uint32_t)strlen(name) + 1;

    __PutU32(nameLength);
    __PutU32(length);
    memset(&g_node[g_nodeLength], 0, ((nameLength + 3) & ~3U) + ((length + 3) & ~3U));
    memcpy(&g_node[g_nodeLength], name, nameLength);
    g_nodeLength += (nameLength + 3) & ~3U;
    if (length != 0) {
        memcpy(&g_node[g_nodeLength], value, length);
    }
    g_nodeLength += (length + 3) & ~3U;
}

static void
__PutCells(
    _In_ const char*     name,
    _In_ const uint32_t* cells,
    _In_ uint32_t        count)
{
    uint8_t bytes[256];

    CHECK(count * 4 <= sizeof(bytes));
    for (uint32_t i = 0; i < count; i++) {
        bytes[i * 4] = (uint8_t)(cells[i] >> 24);
        bytes[i * 4 + 1] = (uint8_t)(cells[i] >> 16);
        bytes[i * 4 + 2] = (uint8_t)(cells[i] >> 8);
        bytes[i * 4 + 3] = (uint8_t)cells[i];
    }
    __PutProperty(name, bytes, count * 4);
}

static void
__BuildNode(void)
{
    static const uint32_t clockCells = 1;
    static const uint32_t reg[] = { 0xc0, 0x40018000, 0x0, 0x10038 };
    static const uint32_t xosc = 0x29;
    uint32_t              phandle = PHANDLE;
    uint32_t              count = 3;

    count += g_withAssigned ? 2 : 0;
    count += g_withPhandle ? 1 : 0;

    g_nodeLength = 0;
    __PutU32(DEVICE_FIRMWARE_NODE_VERSION);
    __PutU32(0);
    __PutU32(2);
    __PutU32(2);
    __PutU32(count + 1);
    __PutU32(0);
    __PutProperty("compatible", (const uint8_t*)g_compatible, g_compatibleLength);
    __PutCells("#clock-cells", &clockCells, 1);
    __PutCells("reg", reg, 4);
    __PutCells("clocks", &xosc, 1);
    if (g_withAssigned) {
        __PutCells("assigned-clocks", g_assignedCells, g_assignedCellCount);
        __PutCells("assigned-clock-rates", g_rateCells, g_rateCellCount);
    }
    if (g_withPhandle) {
        __PutCells("phandle", &phandle, 1);
    }
    memcpy(&g_node[4], &g_nodeLength, 4);
}

// Sets the assigned rates of the bundled tree.
static void
__TreeRates(void)
{
    g_withAssigned = true;
    g_assignedCellCount = 0;
    for (uint32_t i = 0; i < TREE_ENTRIES; i++) {
        g_assignedCells[g_assignedCellCount++] = PHANDLE;
        g_assignedCells[g_assignedCellCount++] = g_treeClocks[i];
        g_rateCells[i] = g_treeRates[i];
    }
    g_rateCellCount = TREE_ENTRIES;
}

static void
__SetTreeRate(
    _In_ uint32_t clock,
    _In_ uint32_t rate)
{
    for (uint32_t i = 0; i < TREE_ENTRIES; i++) {
        if (g_treeClocks[i] == clock) {
            g_rateCells[i] = rate;
            return;
        }
    }
    CHECK(false);
}

oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              deviceID,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    struct DeviceFirmwareNodeRequest* chunk = buffer;
    uint32_t                          count;

    CHECK(deviceID == DEVICE_ID || deviceID == OTHER_ID);
    CHECK(request == OSIOCTLREQUEST_FIRMWARE_NODE && length == sizeof(*chunk));
    if (chunk->Offset == 0) {
        __DevicedCall(EvNode);
        __BuildNode();
    }
    if (g_nodeResult != OS_EOK) {
        return g_nodeResult;
    }

    CHECK(chunk->Offset < g_nodeLength);
    count = g_nodeLength - chunk->Offset;
    if (count > DEVICE_FIRMWARE_NODE_CHUNK_SIZE) {
        count = DEVICE_FIRMWARE_NODE_CHUNK_SIZE;
    }
    chunk->Length = g_nodeLength;
    chunk->Count = count;
    memcpy(&chunk->Data[0], &g_node[chunk->Offset], count);
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// deviced fakes

static bool     g_prepared;
static oserr_t  g_prepareResult;
static oserr_t  g_stopResult;
static oserr_t  g_resourcesResult;
static uint32_t g_parentVendor;
static uint32_t g_parentProduct;
static uint32_t g_rangeCount;
static int      g_rangeType;
static size_t   g_rangeLength;
static oserr_t  g_acquireResult;
static oserr_t  g_releaseResult;
static oserr_t  g_enableResult;
static oserr_t  g_disableResult;
static uint32_t g_enableKinds;
// A clock request that deviced sends while it handles the enable, as when
// it hands a waiting device to its driver.
static bool     g_requestDuringEnable;
static oserr_t  g_requestDuringEnableResult;

static oserr_t __GetEnabled(uint32_t clock, bool* enabled);

oserr_t
DeviceSetStage(
    _In_ uuid_t           device,
    _In_ enum DeviceStage stage)
{
    CHECK(device == DEVICE_ID || device == OTHER_ID);
    if (stage == DevicePrepare) {
        __DevicedCall(EvPrepare);
        if (g_prepareResult != OS_EOK) {
            return g_prepareResult;
        }
        CHECK(!g_prepared);
        g_prepared = true;
        return OS_EOK;
    }

    // The driver never asks for DeviceStart.
    CHECK(stage == DeviceStop);
    __DevicedCall(EvStop);
    CHECK(g_prepared && !g_acquired);
    if (g_stopResult != OS_EOK) {
        return g_stopResult;
    }
    g_prepared = false;
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    CHECK(device == DEVICE_ID || device == OTHER_ID);
    CHECK(g_prepared);
    __DevicedCall(EvResources);
    if (g_resourcesResult != OS_EOK) {
        return g_resourcesResult;
    }
    memset(resources, 0, sizeof(*resources));
    resources->Count = g_rangeCount;
    resources->Registers[0].Id = RANGE_ID;
    resources->Registers[0].Type = g_rangeType;
    resources->Registers[0].Access.Memory.PhysicalBase = 0x1F00018000ULL;
    resources->Registers[0].Access.Memory.Length = g_rangeLength;
    resources->ParentPci.VendorId = g_parentVendor;
    resources->ParentPci.ProductId = g_parentProduct;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _In_ DeviceIo_t* ioSpace)
{
    __DevicedCall(EvAcquire);
    CHECK(ioSpace->Id == RANGE_ID && ioSpace->Access.Memory.Length >= RP1_CLOCKS_MINIMUM_LENGTH);
    if (g_acquireResult != OS_EOK) {
        return g_acquireResult;
    }
    CHECK(!g_acquired);
    g_acquired = true;
    ioSpace->Access.Memory.VirtualBase = 0x1000;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _In_ DeviceIo_t* ioSpace)
{
    __DevicedCall(EvRelease);
    CHECK(ioSpace->Id == RANGE_ID && g_acquired);
    if (g_releaseResult != OS_EOK) {
        return g_releaseResult;
    }
    g_acquired = false;
    return OS_EOK;
}

oserr_t
DeviceControllerEnable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    bool enabled;

    CHECK(device == DEVICE_ID);
    __DevicedCall(EvEnable);
    CHECK(g_prepared && g_acquired);
    g_enableKinds = kinds;
    if (g_requestDuringEnable) {
        g_requestDuringEnableResult = __GetEnabled(RP1_CLOCK_SYS, &enabled);
    }
    return g_enableResult;
}

oserr_t
DeviceControllerDisable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    CHECK(device == DEVICE_ID);
    CHECK(kinds == DEVICE_CONTROLLER_CLOCK);
    __DevicedCall(EvDisable);
    return g_disableResult;
}

/////////////////////////////////////////////////////////////////////////////
// usched and libds fakes. The test runs on one thread, so a lock only
// records whether it is held.

#define MAX_MUTEXES 1024

static struct {
    struct usched_mtx* Mutex;
    bool               Held;
} g_mutexes[MAX_MUTEXES];
static uint32_t g_mutexCount;

static bool*
__MutexHeld(
    _In_ struct usched_mtx* mutex)
{
    for (uint32_t i = 0; i < g_mutexCount; i++) {
        if (g_mutexes[i].Mutex == mutex) {
            return &g_mutexes[i].Held;
        }
    }
    return NULL;
}

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    CHECK(type == USCHED_MUTEX_PLAIN);
    if (__MutexHeld(mutex) != NULL) {
        return;
    }
    CHECK(g_mutexCount < MAX_MUTEXES);
    g_mutexes[g_mutexCount].Mutex = mutex;
    g_mutexes[g_mutexCount].Held = false;
    g_mutexCount++;
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    bool* held = __MutexHeld(mutex);

    // One thread: taking a held lock would deadlock.
    CHECK(held != NULL && !*held);
    *held = true;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    bool* held = __MutexHeld(mutex);

    CHECK(held != NULL && *held);
    *held = false;
}

void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

// The test runs on one thread, so no request holds a device while it is
// removed, and a wait for one would never end.
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }
void usched_cnd_notify_all(struct usched_cnd* condition) { (void)condition; }
void
usched_cnd_wait(
    struct usched_cnd* condition,
    struct usched_mtx* mutex)
{
    (void)condition;
    (void)mutex;
    CHECK(false);
}

/////////////////////////////////////////////////////////////////////////////
// gracht fakes

static gracht_server_t* const g_server = (gracht_server_t*)0x1234;
gracht_protocol_t ctt_driver_server_protocol = { .id = 1 };
gracht_protocol_t ctt_clock_server_protocol = { .id = 63 };
gracht_protocol_t ctt_gpio_server_protocol = { .id = 64 };
gracht_protocol_t ctt_pins_server_protocol = { .id = 65 };
static uint32_t g_protocolIds[4];
static uint32_t g_protocolCount;

gracht_server_t*
__crt_get_module_server(void)
{
    return g_server;
}

int
gracht_server_register_protocol(
    gracht_server_t*   server,
    gracht_protocol_t* protocol)
{
    CHECK(server == g_server);
    CHECK(g_protocolCount < 4);
    g_protocolIds[g_protocolCount++] = protocol->id;
    if (protocol->id != ctt_driver_server_protocol.id) {
        __DevicedCall(EvProtocol);
    }
    return 0;
}

// The gracht message ends in a flexible array, so it goes last, and the
// answer functions find the test message from it.
struct TestMessage {
    int                   Answers;
    oserr_t               Result;
    uint64_t              Value;
    struct gracht_message Base;
};

static int
__Answer(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result,
    _In_ uint64_t               value)
{
    struct TestMessage* test = (struct TestMessage*)((char*)message - offsetof(struct TestMessage, Base));

    // The service lock is released before the answer is sent.
    CHECK(!__ServiceLockHeld());
    test->Answers++;
    test->Result = result;
    test->Value = value;
    return 0;
}

int ctt_clock_get_enabled_response(struct gracht_message* m, oserr_t r, uint8_t v) { return __Answer(m, r, v); }
int ctt_clock_set_enabled_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_clock_get_rate_response(struct gracht_message* m, oserr_t r, uint64_t v) { return __Answer(m, r, v); }
int ctt_clock_set_min_rate_response(struct gracht_message* m, oserr_t r, uint64_t v) { return __Answer(m, r, v); }
int ctt_gpio_set_direction_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_set_value_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_get_value_response(struct gracht_message* m, oserr_t r, uint32_t v) { return __Answer(m, r, v); }
int ctt_gpio_interrupt_route_response(struct gracht_message* m, oserr_t r, enum ctt_gpio_route k, uint32_t idx)
{
    (void)k; (void)idx; return __Answer(m, r, 0);
}
int ctt_gpio_interrupt_connect_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_interrupt_disconnect_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_pins_apply_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_pins_restore_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_driver_ioctl_response(struct gracht_message* m, uint8_t* d, uint32_t c, oserr_t r)
{
    (void)d;
    (void)c;
    return __Answer(m, r, 0);
}

/////////////////////////////////////////////////////////////////////////////
// The module

#include RP1_DEVICE_SOURCE

// The host of the module, which the module part of the shared host keeps.
#define g_host (*PlatformControllerModuleHost())

// Whether a lock of the requests is held: the host's list lock or the
// ServeLock of a device. The host's Lock does not count.
static bool
__ServiceLockHeld(void)
{
    for (uint32_t i = 0; i < g_mutexCount; i++) {
        if (g_mutexes[i].Held && g_mutexes[i].Mutex != &g_host.Lock) {
            return true;
        }
    }
    return false;
}

/////////////////////////////////////////////////////////////////////////////
// Requests, as deviced sends them

static uuid_t g_requestDevice = DEVICE_ID;

static oserr_t
__GetEnabled(
    _In_  uint32_t clock,
    _Out_ bool*    enabled)
{
    struct TestMessage message = { 0 };

    g_inHandler = 1;
    ctt_clock_get_enabled_invocation(&message.Base, g_requestDevice, clock);
    g_inHandler = 0;
    CHECK(message.Answers == 1);
    *enabled = message.Value != 0;
    return message.Result;
}

static oserr_t
__SetEnabled(
    _In_ uint32_t clock,
    _In_ bool     enabled)
{
    struct TestMessage message = { 0 };

    g_inHandler = 1;
    ctt_clock_set_enabled_invocation(&message.Base, g_requestDevice, clock, enabled ? 1 : 0);
    g_inHandler = 0;
    CHECK(message.Answers == 1);
    return message.Result;
}

static oserr_t
__GetRate(
    _In_  uint32_t  clock,
    _Out_ uint64_t* rate)
{
    struct TestMessage message = { 0 };

    g_inHandler = 1;
    ctt_clock_get_rate_invocation(&message.Base, g_requestDevice, clock);
    g_inHandler = 0;
    CHECK(message.Answers == 1);
    *rate = message.Value;
    return message.Result;
}

static oserr_t
__SetMinRate(
    _In_  uint32_t  clock,
    _In_  uint64_t  minimum,
    _Out_ uint64_t* rate)
{
    struct TestMessage message = { 0 };

    g_inHandler = 1;
    ctt_clock_set_min_rate_invocation(&message.Base, g_requestDevice, clock, minimum);
    g_inHandler = 0;
    CHECK(message.Answers == 1);
    *rate = message.Value;
    return message.Result;
}

static bool
__Enabled(
    _In_ uint32_t clock)
{
    bool enabled = false;

    CHECK(__GetEnabled(clock, &enabled) == OS_EOK);
    return enabled;
}

static uint64_t
__Rate(
    _In_ uint32_t clock)
{
    uint64_t rate = 1;

    CHECK(__GetRate(clock, &rate) == OS_EOK);
    return rate;
}

/////////////////////////////////////////////////////////////////////////////
// Setup helpers

static void
__ResetModel(void)
{
    // The module must have released every device before the next test.
    CHECK(g_host.Devices.head == NULL);
    g_eventCount = 0;
    g_writeCount = 0;
    g_knobBase = 0;
    g_failWrite = 0;
    memset(g_dropWrites, 0, sizeof(g_dropWrites));
    g_lateWrite = 0;
    g_lateActive = false;
    g_stoppedControl = 0;
    g_acquired = false;
    g_prepared = false;
    g_prepareResult = OS_EOK;
    g_stopResult = OS_EOK;
    g_resourcesResult = OS_EOK;
    g_parentVendor = RP1_PCI_VENDOR_ID;
    g_parentProduct = RP1_PCI_DEVICE_ID;
    g_rangeCount = 1;
    g_rangeType = DeviceIoMemoryBased;
    g_rangeLength = RANGE_LENGTH;
    g_acquireResult = OS_EOK;
    g_releaseResult = OS_EOK;
    g_enableResult = OS_EOK;
    g_disableResult = OS_EOK;
    g_enableKinds = 0;
    g_requestDuringEnable = false;
    g_requestDuringEnableResult = OS_EUNKNOWN;
    g_compatible = "raspberrypi,rp1-clocks";
    g_compatibleLength = sizeof("raspberrypi,rp1-clocks");
    g_nodeResult = OS_EOK;
    g_withPhandle = true;
    g_requestDevice = DEVICE_ID;
    __TreeRates();
    __ResetRegisters();
    __ClearLog();
}

static void
__RegisterDevice(void)
{
    struct sys_device description = { 0 };
    struct TestMessage message = { 0 };

    description.content_type = SYS_DEVICE_CONTENT_PLATFORM;
    description.content.platform.id = DEVICE_ID;
    // deviced sends the compatible list of the node with the device.
    description.content.platform.compatibles = (uint8_t*)g_compatible;
    description.content.platform.compatibles_count = g_compatibleLength;
    ctt_driver_register_device_invocation(&message.Base, &description);
}

// Stops the module. Its stop tears every block down. A module stops only
// once, so a second call only frees what a test left behind.
static void
__Unload(void)
{
    OnUnload();
}

static bool
__Listed(void)
{
    return list_find_value(&g_host.Devices, (void*)(uintptr_t)DEVICE_ID) != NULL;
}

// Registers the device with the bundled tree and a working model, and
// checks that it serves.
static void
__Ready(void)
{
    __ResetModel();
    __RegisterDevice();
    CHECK(__Listed());
    CHECK(__HasEvent(EvEnable));
    g_eventCount = 0;
    g_writeCount = 0;
    __ClearLog();
}

// Stops the module with a working device and checks that it is gone.
static void
__Release(void)
{
    __Unload();
    CHECK(!__Listed());
    CHECK(!g_acquired && !g_prepared);
}

static void
__ExpectFound(void)
{
    CHECK(__Value(RP1_CLK_UART_CTRL) == FOUND_UART_CTRL);
    CHECK(__Value(RP1_CLK_UART_DIV_INT) == FOUND_UART_DIV);
    CHECK(__Value(RP1_CLK_ETH_CTRL) == FOUND_ETH_CTRL);
    CHECK(__Value(RP1_CLK_ETH_DIV_INT) == FOUND_ETH_DIV);
    CHECK(__Value(RP1_CLK_ETH_TSU_CTRL) == FOUND_TSU_CTRL);
    CHECK(__Value(RP1_CLK_ETH_TSU_DIV_INT) == FOUND_TSU_DIV);
}

static void
__ExpectWrite(
    _In_ uint32_t index,
    _In_ uint32_t offset,
    _In_ uint32_t value)
{
    CHECK(index < g_writeCount);
    if (g_writes[index].Offset != offset || g_writes[index].Value != value) {
        printf("write %u: offset 0x%x value 0x%x, expected offset 0x%x value 0x%x\n", index,
               g_writes[index].Offset, g_writes[index].Value, offset, value);
    }
    CHECK(g_writes[index].Offset == offset && g_writes[index].Value == value);
}

/////////////////////////////////////////////////////////////////////////////
// Tests

static void
TestSetup(void)
{
    static const enum EventKind setup[] = { EvNode, EvPrepare, EvResources, EvAcquire, EvProtocol, EvEnable };
    static const enum EventKind teardown[] = { EvDisable, EvRelease, EvStop };

    __ResetModel();
    g_requestDuringEnable = true;
    __RegisterDevice();
    __ExpectEvents(setup, sizeof(setup) / sizeof(setup[0]));
    CHECK(g_enableKinds == DEVICE_CONTROLLER_CLOCK);
    CHECK(g_protocolIds[g_protocolCount - 1] == ctt_clock_server_protocol.id);
    // A request that arrives while the enable runs is served.
    CHECK(g_requestDuringEnableResult == OS_EOK);
    // Setup reads registers only.
    CHECK(g_writeCount == 0);
    CHECK(g_warnings == 0);
    CHECK(__Logged("serving the clock block, 5 of 5 clocks can be used"));

    // Unknown devices and other devices answer OS_ENOENT.
    {
        bool enabled;

        g_requestDevice = OTHER_ID;
        CHECK(__GetEnabled(RP1_CLOCK_UART, &enabled) == OS_ENOENT);
        CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_ENOENT);
        g_requestDevice = DEVICE_ID;
    }

    g_eventCount = 0;
    __Release();
    __ExpectEvents(teardown, sizeof(teardown) / sizeof(teardown[0]));
    CHECK(g_writeCount == 0);

    // The contract is registered once per module.
    __ResetModel();
    __RegisterDevice();
    CHECK(!__HasEvent(EvProtocol));
    __Release();
    printf("setup and teardown order: passed\n");
}

// Runs a setup that must fail, and checks that it leaves nothing behind.
static void
__ExpectSetupFails(
    _In_ const char* why,
    _In_ bool        expectPrepare)
{
    __RegisterDevice();
    CHECK(!__Listed());
    CHECK(!g_acquired && !g_prepared);
    CHECK(__HasEvent(EvPrepare) == expectPrepare);
    CHECK(!__HasEvent(EvEnable) || g_enableResult != OS_EOK);
    CHECK(!__HasEvent(EvDisable));
    CHECK(g_writeCount == 0);
    CHECK(__Logged("setup failed"));
    CHECK(__Logged(why));
}

static void
TestSetupFailures(void)
{
    bool enabled;

    __ResetModel();
    g_nodeResult = OS_ENOENT;
    __ExpectSetupFails("reading the firmware node failed", false);

    // A compatible the driver does not know is refused before anything is
    // prepared.
    __ResetModel();
    g_compatible = "raspberrypi,rp1-adc";
    g_compatibleLength = sizeof("raspberrypi,rp1-adc");
    __ExpectSetupFails("no RP1 block this driver knows", false);

    __ResetModel();
    g_compatible = "vendor,clocks\0raspberrypi,rp1-clocks";
    g_compatibleLength = sizeof("vendor,clocks\0raspberrypi,rp1-clocks");
    __RegisterDevice();
    CHECK(__Listed());
    __Release();

    __ResetModel();
    g_prepareResult = OS_EBUSY;
    __RegisterDevice();
    CHECK(!__Listed() && !__HasEvent(EvStop) && !__HasEvent(EvResources));

    __ResetModel();
    g_resourcesResult = OS_ENOENT;
    __ExpectSetupFails("reading the device resources failed", true);
    CHECK(__HasEvent(EvStop));

    // The chip check: the parent must be the RP1 PCI device.
    __ResetModel();
    g_parentVendor = 0x14e4;
    __ExpectSetupFails("the driver needs RP1", true);
    CHECK(!__HasEvent(EvAcquire));

    __ResetModel();
    g_parentProduct = 0x0002;
    __ExpectSetupFails("the driver needs RP1", true);
    CHECK(!__HasEvent(EvAcquire));

    __ResetModel();
    g_rangeCount = 0;
    __ExpectSetupFails("has no register range", true);

    __ResetModel();
    g_rangeType = DeviceIoPortBased;
    __ExpectSetupFails("needs a memory register range", true);
    CHECK(!__HasEvent(EvAcquire));

    __ResetModel();
    g_rangeLength = RP1_CLOCKS_MINIMUM_LENGTH - 4;
    __ExpectSetupFails("needs a memory register range", true);
    CHECK(!__HasEvent(EvAcquire));

    __ResetModel();
    g_acquireResult = OS_EPERMISSIONS;
    __ExpectSetupFails("acquiring register range 0 failed", true);
    CHECK(!__HasEvent(EvRelease) && __HasEvent(EvStop));

    // The RP1 bus of deviced answers OS_ENOTSUPPORTED to a controller enable
    // today. The block is torn down again: no disable, the range released,
    // the device stopped and removed.
    __ResetModel();
    g_enableResult = OS_ENOTSUPPORTED;
    __ExpectSetupFails("enabling controller kinds 0x", true);
    CHECK(__HasEvent(EvRelease) && __HasEvent(EvStop));
    CHECK(__GetEnabled(RP1_CLOCK_UART, &enabled) == OS_ENOENT);
    printf("setup failures: passed\n");
}

static void
TestTreeRateFailures(void)
{
    // An entry that names another clock controller cannot be read.
    __ResetModel();
    g_assignedCells[8] = 0x55;
    __ExpectSetupFails("only the node itself", false);

    __ResetModel();
    g_withPhandle = false;
    __ExpectSetupFails("its phandle cannot be read", false);

    __ResetModel();
    g_assignedCellCount--;
    __ExpectSetupFails("expected multiples of 8 and 4", false);

    __ResetModel();
    g_assignedCellCount = 4;
    __ExpectSetupFails("rates for 2 clocks", false);

    // Rates without clocks are more rates than clocks.
    __ResetModel();
    g_assignedCellCount = 0;
    __ExpectSetupFails("has 13 rates for 0 clocks", false);
    printf("tree rate decoding failures: passed\n");
}

// Starts one switched clock and checks the four writes, then stops it and
// checks the four restores.
static void
__CheckSwitchedRow(
    _In_ uint32_t clock,
    _In_ uint32_t control,
    _In_ uint32_t divider,
    _In_ uint32_t dividerMask,
    _In_ uint32_t auxSource,
    _In_ uint64_t rate)
{
    uint32_t foundControl = __Value(control);
    uint32_t foundDivider = __Value(divider);
    uint32_t stopped = foundControl & ~RP1_CLK_CTRL_ENABLE;
    // What the register holds once stopped: ENABLED has followed ENABLE.
    uint32_t stored = stopped & ~RP1_CLK_CTRL_ENABLED;
    uint32_t switched = (stored & ~RP1_CLK_CTRL_AUXSRC_MASK) | auxSource;
    uint32_t started = switched | RP1_CLK_CTRL_ENABLE;
    uint64_t current = 0;

    CHECK(!__Enabled(clock));
    CHECK(__Rate(clock) == 0);

    CHECK(__SetEnabled(clock, true) == OS_EOK);
    CHECK(g_writeCount == 4);
    __ExpectWrite(0, control, stopped);
    __ExpectWrite(1, control, switched);
    __ExpectWrite(2, divider, (foundDivider & ~dividerMask) | 1U);
    __ExpectWrite(3, control, started);
    CHECK(__Value(control) == (started | RP1_CLK_CTRL_ENABLED));
    CHECK(__Enabled(clock));
    CHECK(__Rate(clock) == rate);
    CHECK(__SetMinRate(clock, rate, &current) == OS_EOK && current == rate);
    CHECK(g_warnings == 0);
    CHECK(__Logged("runs at"));

    // Stop writes the found values back in reverse order.
    CHECK(__SetEnabled(clock, false) == OS_EOK);
    CHECK(g_writeCount == 8);
    __ExpectWrite(4, control, switched);
    __ExpectWrite(5, divider, foundDivider);
    __ExpectWrite(6, control, stored);
    __ExpectWrite(7, control, foundControl);
    CHECK(__Value(control) == foundControl);
    CHECK(__Value(divider) == foundDivider);
    CHECK(!__Enabled(clock));
    g_writeCount = 0;
    __ClearLog();
}

static void
TestSwitchedRows(void)
{
    __Ready();
    __CheckSwitchedRow(RP1_CLOCK_UART, RP1_CLK_UART_CTRL, RP1_CLK_UART_DIV_INT, 0xffU, 2U << 5, 50000000ULL);
    __CheckSwitchedRow(RP1_CLOCK_ETH, RP1_CLK_ETH_CTRL, RP1_CLK_ETH_DIV_INT, 0xffffffffU, 0, 125000000ULL);
    __CheckSwitchedRow(RP1_CLOCK_ETH_TSU, RP1_CLK_ETH_TSU_CTRL, RP1_CLK_ETH_TSU_DIV_INT, 0xffffffffU, 0,
                       50000000ULL);
    __ExpectFound();

    // A clock that runs, but from another input, is reported as stopped, and
    // starting it puts it on the input of its row. Stopping writes back the
    // running state it had, ENABLED follows.
    __SetRegister(RP1_CLK_ETH_CTRL, FOUND_ETH_CTRL | RP1_CLK_CTRL_ENABLE | RP1_CLK_CTRL_ENABLED);
    __SetRegister(RP1_CLK_ETH_DIV_INT, 1);
    CHECK(!__Enabled(RP1_CLOCK_ETH));
    __CheckSwitchedRow(RP1_CLOCK_ETH, RP1_CLK_ETH_CTRL, RP1_CLK_ETH_DIV_INT, 0xffffffffU, 0, 125000000ULL);

    // A clock on its input with another divider is stopped as well.
    __SetRegister(RP1_CLK_UART_CTRL, (2U << 5) | RP1_CLK_CTRL_ENABLE | RP1_CLK_CTRL_ENABLED);
    __SetRegister(RP1_CLK_UART_DIV_INT, 2);
    CHECK(!__Enabled(RP1_CLOCK_UART));
    __Release();
    printf("switched rows: passed\n");
}

static void
TestReadOnlyRows(void)
{
    uint64_t rate = 0;

    __Ready();
    CHECK(__Enabled(RP1_CLOCK_SYS_PHASE));
    CHECK(__Enabled(RP1_CLOCK_SYS));
    CHECK(__Rate(RP1_CLOCK_SYS_PHASE) == 100000000ULL);
    CHECK(__Rate(RP1_CLOCK_SYS) == 200000000ULL);
    CHECK(__SetEnabled(RP1_CLOCK_SYS, true) == OS_EOK);
    CHECK(__SetEnabled(RP1_CLOCK_SYS_PHASE, true) == OS_EOK);
    CHECK(__SetEnabled(RP1_CLOCK_SYS, false) == OS_EOK);
    CHECK(__SetEnabled(RP1_CLOCK_SYS_PHASE, false) == OS_EOK);
    CHECK(__SetMinRate(RP1_CLOCK_SYS, 200000000ULL, &rate) == OS_EOK && rate == 200000000ULL);
    CHECK(g_writeCount == 0);
    CHECK(__Enabled(RP1_CLOCK_SYS));
    __Release();
    printf("read-only rows: passed\n");
}

static void
TestUnknownClock(void)
{
    bool     enabled = true;
    uint64_t rate = 7;

    __Ready();
    CHECK(__GetEnabled(7, &enabled) == OS_EINVALPARAMS);
    CHECK(__SetEnabled(7, true) == OS_EINVALPARAMS);
    CHECK(__SetEnabled(7, false) == OS_EINVALPARAMS);
    CHECK(__GetRate(7, &rate) == OS_EINVALPARAMS);
    CHECK(__SetMinRate(7, 1, &rate) == OS_EINVALPARAMS);
    CHECK(__Logged("for clock 7 refused, the driver does not serve that clock"));
    CHECK(g_writeCount == 0);
    __Release();
    printf("unknown clock: passed\n");
}

// Starts clk_eth with one write that fails its readback, and checks that the
// failed step and the ones before it are written back. clk_eth is found
// running from another input with another divider, so every one of the four
// steps changes its register.
static void
__FailedStep(
    _In_ uint32_t step,
    _In_ bool     late)
{
    uint32_t foundControl = FOUND_ETH_CTRL | RP1_CLK_CTRL_ENABLE | RP1_CLK_CTRL_ENABLED;

    __Ready();
    __SetRegister(RP1_CLK_ETH_CTRL, foundControl);
    __ArmWrites();
    if (late) {
        g_lateWrite = step;
    } else {
        g_dropWrites[0] = step;
    }
    CHECK(__SetEnabled(RP1_CLOCK_ETH, true) == OS_EUNKNOWN);
    CHECK(__Logged("starting clock 16 (clk_eth) failed at step"));
    CHECK(g_writeCount == step * 2);
    CHECK(__Value(RP1_CLK_ETH_CTRL) == foundControl);
    CHECK(__Value(RP1_CLK_ETH_DIV_INT) == FOUND_ETH_DIV);
    CHECK(!__Enabled(RP1_CLOCK_ETH));

    // The row is idle again, and a new start works.
    g_dropWrites[0] = 0;
    g_lateWrite = 0;
    CHECK(__SetEnabled(RP1_CLOCK_ETH, true) == OS_EOK);
    CHECK(__Enabled(RP1_CLOCK_ETH));
    CHECK(__SetEnabled(RP1_CLOCK_ETH, false) == OS_EOK);
    CHECK(__Value(RP1_CLK_ETH_CTRL) == foundControl);
    CHECK(__Value(RP1_CLK_ETH_DIV_INT) == FOUND_ETH_DIV);
    __Release();
}

static void
TestFailedWrites(void)
{
    for (uint32_t step = 1; step <= RP1_CLOCK_START_STEPS; step++) {
        __FailedStep(step, false);
        __FailedStep(step, true);
    }

    // A write that DeviceIoWrite refuses.
    __Ready();
    __ArmWrites();
    g_failWrite = 2;
    CHECK(__SetEnabled(RP1_CLOCK_ETH, true) == OS_EDEVFAULT);
    __ExpectFound();
    __Release();

    // The start fails at step 3 and the restore fails as well. The clock
    // keeps its pending restore. The next stop finishes it.
    __Ready();
    __ArmWrites();
    g_dropWrites[0] = 3;
    g_dropWrites[1] = 5;
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EUNKNOWN);
    CHECK(__Logged("could not be put back as it was found"));
    CHECK(__Value(RP1_CLK_UART_CTRL) != FOUND_UART_CTRL);
    g_dropWrites[0] = 0;
    g_dropWrites[1] = 0;
    CHECK(__SetEnabled(RP1_CLOCK_UART, false) == OS_EOK);
    __ExpectFound();
    __Release();

    // The same, and then a start: the pending restore runs first.
    __Ready();
    __ArmWrites();
    g_dropWrites[0] = 3;
    g_dropWrites[1] = 5;
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EUNKNOWN);
    g_dropWrites[0] = 0;
    g_dropWrites[1] = 0;
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    CHECK(__Enabled(RP1_CLOCK_UART));
    CHECK(__SetEnabled(RP1_CLOCK_UART, false) == OS_EOK);
    __ExpectFound();
    __Release();

    // A stop whose restore fails is retried by the next stop.
    __Ready();
    CHECK(__SetEnabled(RP1_CLOCK_ETH_TSU, true) == OS_EOK);
    __ArmWrites();
    g_dropWrites[0] = 2;
    CHECK(__SetEnabled(RP1_CLOCK_ETH_TSU, false) == OS_EUNKNOWN);
    g_dropWrites[0] = 0;
    CHECK(__SetEnabled(RP1_CLOCK_ETH_TSU, false) == OS_EOK);
    __ExpectFound();
    __Release();
    printf("failed writes: passed\n");
}

static void
TestStoppedInput(void)
{
    uint64_t rate = 1;

    __Ready();
    g_stoppedControl = RP1_CLK_UART_CTRL;
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    CHECK(g_warnings == 1);
    CHECK(__Logged("clock 15 (clk_uart) was started but is not reported as running"));
    CHECK(!__Enabled(RP1_CLOCK_UART));
    CHECK(__Rate(RP1_CLOCK_UART) == 0);
    CHECK(__SetMinRate(RP1_CLOCK_UART, 1, &rate) == OS_ENOTSUPPORTED);
    CHECK(__SetEnabled(RP1_CLOCK_UART, false) == OS_EOK);
    __ExpectFound();
    __Release();
    printf("stopped input: passed\n");
}

// Registers the device with the model as set up, and checks which clocks
// are served.
static void
__ExpectRows(
    _In_ bool phase,
    _In_ bool system,
    _In_ bool uart,
    _In_ bool ethernet,
    _In_ bool timestamp)
{
    const uint32_t clocks[] = {
        RP1_CLOCK_SYS_PHASE, RP1_CLOCK_SYS, RP1_CLOCK_UART, RP1_CLOCK_ETH, RP1_CLOCK_ETH_TSU
    };
    const bool     served[] = { phase, system, uart, ethernet, timestamp };

    __RegisterDevice();
    CHECK(__Listed());
    CHECK(__HasEvent(EvEnable));
    CHECK(g_writeCount == 0);
    for (uint32_t i = 0; i < 5; i++) {
        oserr_t result = __SetEnabled(clocks[i], true);

        if (served[i]) {
            CHECK(result == OS_EOK);
            CHECK(__Enabled(clocks[i]));
            CHECK(__Rate(clocks[i]) != 0);
            CHECK(__SetEnabled(clocks[i], false) == OS_EOK);
        } else {
            CHECK(result == OS_ENOTSUPPORTED);
            CHECK(!__Enabled(clocks[i]));
            CHECK(__Rate(clocks[i]) == 0);
        }
    }
    __ExpectFound();
    __Release();
}

static void
TestSetupChecks(void)
{
    __ResetModel();
    __SetRegister(RP1_PLL_SYS_CS, 1U);
    __ExpectRows(false, false, true, false, true);
    CHECK(__Logged("a locked PLL with REFDIV 1 is required"));

    __ResetModel();
    __SetRegister(RP1_PLL_SYS_CS, RP1_PLL_CS_LOCK | 2U);
    __ExpectRows(false, false, true, false, true);

    __ResetModel();
    __SetRegister(RP1_PLL_SYS_PWR, RP1_PLL_PWR_PD);
    __ExpectRows(false, false, true, false, true);

    __ResetModel();
    __SetRegister(RP1_PLL_SYS_PWR, RP1_PLL_PWR_POSTDIVPD);
    __ExpectRows(false, false, true, false, true);

    __ResetModel();
    __SetRegister(RP1_PLL_SYS_PWR, RP1_PLL_PWR_VCOPD);
    __ExpectRows(false, false, true, false, true);
    CHECK(__Logged("powered down"));

    __ResetModel();
    __SetRegister(RP1_PLL_SYS_FBDIV_INT, 21);
    __ExpectRows(false, false, true, false, true);
    CHECK(__Logged("FBDIV_INT is 21"));

    __ResetModel();
    __SetRegister(RP1_PLL_SYS_FBDIV_FRAC, 1);
    __ExpectRows(false, false, true, false, true);

    // The primary output feeds the phase output and clk_sys.
    __ResetModel();
    __SetRegister(RP1_PLL_SYS_PRIM, (3U << 16) | (2U << 12));
    __ExpectRows(false, false, true, true, true);
    CHECK(__Logged("must divide by 5"));

    // The secondary output feeds clk_eth only.
    __ResetModel();
    __SetRegister(RP1_PLL_SYS_SEC, (8U << 8) | RP1_PLL_SEC_RST);
    __ExpectRows(true, true, true, false, true);
    CHECK(__Logged("clock 16 (clk_eth) is refused, the SYS PLL secondary output is not set up"));

    __ResetModel();
    __SetRegister(RP1_PLL_SYS_SEC, 10U << 8);
    __ExpectRows(true, true, true, false, true);

    // clk_sys must run from the PLL, undivided.
    __ResetModel();
    __SetRegister(RP1_CLK_SYS_CTRL, 1U | RP1_CLK_CTRL_ENABLE);
    __ExpectRows(true, false, true, true, true);
    CHECK(__Logged("clk_sys must run from the SYS PLL"));

    __ResetModel();
    __SetRegister(RP1_CLK_SYS_DIV_INT, 2);
    __ExpectRows(true, false, true, true, true);
    printf("setup checks: passed\n");
}

static void
TestTreeRates(void)
{
    // The bundled tree agrees with every row.
    __ResetModel();
    __ExpectRows(true, true, true, true, true);

    // A rate that differs refuses the row.
    __ResetModel();
    __SetTreeRate(RP1_CLOCK_ETH_TSU, 25000000);
    __ExpectRows(true, true, true, true, false);
    CHECK(__Logged("clock 29 (clk_eth_tsu) is refused, the tree assigns 25000000 Hz"));

    __ResetModel();
    __SetTreeRate(RP1_CLOCK_SYS_PHASE, 200000000);
    __ExpectRows(false, true, true, true, true);

    // A rate of 0 means "leave as it is".
    __ResetModel();
    __SetTreeRate(RP1_CLOCK_ETH, 0);
    __ExpectRows(true, true, true, true, true);

    // An entry without a rate: the list of rates ends before clk_eth_tsu.
    __ResetModel();
    __SetTreeRate(RP1_CLOCK_ETH_TSU, 25000000);
    g_rateCellCount = TREE_ENTRIES - 1;
    __ExpectRows(true, true, true, true, true);

    // Without the properties every row is served.
    __ResetModel();
    g_withAssigned = false;
    __ExpectRows(true, true, true, true, true);
    CHECK(__Logged("the node assigns no clock rates"));

    // The same clock twice: the last rate counts. Entry 4 is clk_eth at
    // 125 MHz in the bundled tree, and entry 0 is changed into a clk_eth
    // entry before it, then entry 9 into one after it.
    __ResetModel();
    g_assignedCells[1] = RP1_CLOCK_ETH;
    g_rateCells[0] = 1000;
    __ExpectRows(true, true, true, true, true);

    __ResetModel();
    g_assignedCells[19] = RP1_CLOCK_ETH;
    g_rateCells[9] = 1000;
    __ExpectRows(true, true, true, false, true);
    printf("tree rates: passed\n");
}

static void
TestMinRate(void)
{
    uint64_t rate = 0;

    __Ready();
    CHECK(__SetEnabled(RP1_CLOCK_ETH, true) == OS_EOK);
    g_writeCount = 0;
    CHECK(__SetMinRate(RP1_CLOCK_ETH, 0, &rate) == OS_EINVALPARAMS);
    CHECK(__SetMinRate(RP1_CLOCK_ETH, 1, &rate) == OS_EOK && rate == 125000000ULL);
    rate = 0;
    CHECK(__SetMinRate(RP1_CLOCK_ETH, 125000000ULL, &rate) == OS_EOK && rate == 125000000ULL);
    CHECK(__SetMinRate(RP1_CLOCK_ETH, 125000001ULL, &rate) == OS_ENOTSUPPORTED);
    CHECK(__Logged("runs at 125000000 Hz, 125000001 Hz is asked"));
    // A stopped clock runs at 0 Hz, so every rate is too high.
    CHECK(__SetMinRate(RP1_CLOCK_UART, 1, &rate) == OS_ENOTSUPPORTED);
    CHECK(__SetMinRate(RP1_CLOCK_SYS_PHASE, 100000000ULL, &rate) == OS_EOK && rate == 100000000ULL);
    CHECK(g_writeCount == 0);
    CHECK(__SetEnabled(RP1_CLOCK_ETH, false) == OS_EOK);
    __Release();
    printf("minimum rate: passed\n");
}

static void
TestRepeatedRequests(void)
{
    __Ready();
    // A stop of a clock the driver did not start writes nothing.
    CHECK(__SetEnabled(RP1_CLOCK_UART, false) == OS_EOK);
    CHECK(g_writeCount == 0);

    // A second start writes nothing and keeps the found values.
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    CHECK(g_writeCount == 4);
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    CHECK(g_writeCount == 4);
    CHECK(__Logged("already started by the driver"));
    CHECK(__SetEnabled(RP1_CLOCK_UART, false) == OS_EOK);
    __ExpectFound();
    CHECK(__SetEnabled(RP1_CLOCK_UART, false) == OS_EOK);
    CHECK(g_writeCount == 8);
    __Release();
    printf("repeated requests: passed\n");
}

static void
TestTeardown(void)
{
    uint32_t first;
    bool     enabled;

    // deviced ended the controller (OS_ENOENT) with three clocks started.
    // Teardown writes them back, latest start first, before the range goes.
    __Ready();
    CHECK(__SetEnabled(RP1_CLOCK_ETH_TSU, true) == OS_EOK);
    CHECK(__SetEnabled(RP1_CLOCK_ETH, true) == OS_EOK);
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    first = g_writeCount;
    g_disableResult = OS_ENOENT;
    __Release();
    CHECK(g_writeCount == first + 12);
    for (uint32_t i = 0; i < 4; i++) {
        CHECK(g_writes[first + i].Offset == RP1_CLK_UART_CTRL || g_writes[first + i].Offset == RP1_CLK_UART_DIV_INT);
        CHECK(g_writes[first + 4 + i].Offset == RP1_CLK_ETH_CTRL ||
              g_writes[first + 4 + i].Offset == RP1_CLK_ETH_DIV_INT);
        CHECK(g_writes[first + 8 + i].Offset == RP1_CLK_ETH_TSU_CTRL ||
              g_writes[first + 8 + i].Offset == RP1_CLK_ETH_TSU_DIV_INT);
    }
    __ExpectFound();

    // A stop between starts takes the clock out of the order.
    __Ready();
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    CHECK(__SetEnabled(RP1_CLOCK_ETH, true) == OS_EOK);
    CHECK(__SetEnabled(RP1_CLOCK_UART, false) == OS_EOK);
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    first = g_writeCount;
    g_disableResult = OS_ENOENT;
    __Release();
    CHECK(g_writeCount == first + 8);
    CHECK(g_writes[first].Offset == RP1_CLK_UART_CTRL);
    CHECK(g_writes[first + 4].Offset == RP1_CLK_ETH_CTRL);
    __ExpectFound();

    // A device still uses a clock: the block keeps serving and stays.
    __Ready();
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    first = g_writeCount;
    g_disableResult = OS_EBUSY;
    __Unload();
    CHECK(__Listed() && g_acquired && g_writeCount == first);
    CHECK(__Logged("keeping device serving"));
    CHECK(__Enabled(RP1_CLOCK_UART));
    g_disableResult = OS_EOK;
    CHECK(__SetEnabled(RP1_CLOCK_UART, false) == OS_EOK);
    __Release();
    __ExpectFound();

    // A restore that fails keeps the block and its range, and the block no
    // longer serves. A second stop finishes the restore and frees it.
    __Ready();
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    g_disableResult = OS_ENOENT;
    __ArmWrites();
    g_dropWrites[0] = 1;
    __Unload();
    CHECK(__Listed() && g_acquired && !__HasEvent(EvRelease));
    CHECK(__Logged("restoring device state failed"));
    CHECK(__GetEnabled(RP1_CLOCK_UART, &enabled) == OS_ENOENT);
    g_dropWrites[0] = 0;
    __Release();
    __ExpectFound();

    // A failed release keeps the block and its range. The clocks are back,
    // so a second stop writes none of them again.
    __Ready();
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    g_releaseResult = OS_EBUSY;
    __Unload();
    CHECK(__Listed() && g_acquired);
    __ExpectFound();
    first = g_writeCount;
    g_releaseResult = OS_EOK;
    __Release();
    CHECK(g_writeCount == first);

    // A failed stop keeps the block, with its range released.
    __Ready();
    g_stopResult = OS_EBUSY;
    __Unload();
    CHECK(__Listed() && !g_acquired && g_prepared);
    g_stopResult = OS_EOK;
    __Release();

    // The module stop tears every block down.
    __Ready();
    CHECK(__SetEnabled(RP1_CLOCK_ETH, true) == OS_EOK);
    __Unload();
    CHECK(!__Listed());
    __ExpectFound();
    printf("teardown: passed\n");
}

// Returns the row of a clock in the registered test device.
static Rp1ClockRow_t*
__Row(
    _In_ uint32_t clock)
{
    PlatformControllerDevice_t* device = list_find_value(&g_host.Devices, (void*)(uintptr_t)DEVICE_ID);
    Rp1ClockBlock_t*            block;

    CHECK(device != NULL);
    block = device->State;
    for (uint32_t i = 0; i < RP1_CLOCK_ROWS; i++) {
        if (block->Rows[i].Description->Clock == clock) {
            return &block->Rows[i];
        }
    }
    CHECK(false);
    return NULL;
}

// A step fails with one error and the restore after it with another. The
// request answers the restore's error, because the registers are left half
// written, and the next request finishes the restore first.
static void
TestStartAndRestoreFail(void)
{
    uint32_t foundControl = FOUND_ETH_CTRL | RP1_CLK_CTRL_ENABLE | RP1_CLK_CTRL_ENABLED;
    uint32_t first;

    __Ready();
    __SetRegister(RP1_CLK_ETH_CTRL, foundControl);
    __ArmWrites();
    // Write 2 (switch the input) is refused with OS_EDEVFAULT. The restore
    // then writes step 2 back (write 3) and step 1 (write 4). Write 4 does
    // not stick, so its readback fails with OS_EUNKNOWN.
    g_failWrite = 2;
    g_dropWrites[0] = 4;
    CHECK(__SetEnabled(RP1_CLOCK_ETH, true) == OS_EUNKNOWN);
    CHECK(__Logged("starting clock 16 (clk_eth) failed at step 2 of 4"));
    CHECK(__Row(RP1_CLOCK_ETH)->State == Rp1ClockRestorePending);
    CHECK(__Row(RP1_CLOCK_ETH)->Changed == 1);
    CHECK(__Value(RP1_CLK_ETH_CTRL) != foundControl);

    // The next start writes the found CTRL back first, then starts.
    g_failWrite = 0;
    g_dropWrites[0] = 0;
    first = g_writeCount;
    CHECK(__SetEnabled(RP1_CLOCK_ETH, true) == OS_EOK);
    CHECK(g_writeCount == first + 5);
    __ExpectWrite(first, RP1_CLK_ETH_CTRL, foundControl);
    CHECK(__Row(RP1_CLOCK_ETH)->State == Rp1ClockStarted);
    CHECK(__Enabled(RP1_CLOCK_ETH));
    CHECK(__SetEnabled(RP1_CLOCK_ETH, false) == OS_EOK);
    CHECK(__Value(RP1_CLK_ETH_CTRL) == foundControl);
    CHECK(__Value(RP1_CLK_ETH_DIV_INT) == FOUND_ETH_DIV);
    __Release();
    printf("start and restore both failing: passed\n");
}

// A second registration of a device ID that is set up already changes
// nothing, and the first registration keeps serving.
static void
TestRegisterTwice(void)
{
    uint32_t count = 0;
    uint32_t first;

    __Ready();
    __RegisterDevice();
    CHECK(g_eventCount == 0);
    CHECK(g_writeCount == 0);
    CHECK(__Logged("device is already registered"));
    for (element_t* element = g_host.Devices.head; element != NULL; element = element->next) {
        count++;
    }
    CHECK(count == 1);
    CHECK(__Enabled(RP1_CLOCK_SYS));
    CHECK(__SetEnabled(RP1_CLOCK_UART, true) == OS_EOK);
    CHECK(__SetEnabled(RP1_CLOCK_UART, false) == OS_EOK);
    // The clock block has no GPIO table, so a GPIO request to it is refused
    // without a register access.
    {
        struct TestMessage message = { 0 };

        first = g_writeCount;
        g_inHandler = 1;
        ctt_gpio_get_value_invocation(&message.Base, DEVICE_ID, 4);
        g_inHandler = 0;
        CHECK(message.Answers == 1 && message.Result == OS_ENOTSUPPORTED && g_writeCount == first);
    }

    __Release();
    __ExpectFound();
    printf("second registration: passed\n");
}

// A description that is not a platform device is refused before deviced is
// called.
static void
TestNotPlatform(void)
{
    struct sys_device  description = { 0 };
    struct TestMessage message = { 0 };

    __ResetModel();
    description.content_type = SYS_DEVICE_CONTENT_ACPI;
    description.content.platform.id = DEVICE_ID;
    ctt_driver_register_device_invocation(&message.Base, &description);
    CHECK(g_eventCount == 0);
    CHECK(!__Listed());
    CHECK(__Logged("is not a platform device"));
    printf("description that is not a platform device: passed\n");
}

// The driver has no ioctls of its own.
static void
TestDriverIoctl(void)
{
    struct TestMessage message = { 0 };

    __ResetModel();
    ctt_driver_ioctl_invocation(&message.Base, DEVICE_ID, 1, NULL, 0);
    CHECK(message.Answers == 1);
    CHECK(message.Result == OS_ENOTSUPPORTED);
    CHECK(g_eventCount == 0);
    printf("driver ioctl: passed\n");
}

int
main(void)
{
    CHECK(OnLoad() == OS_EOK);
    CHECK(g_protocolCount == 1 && g_protocolIds[0] == ctt_driver_server_protocol.id);
    TestSetup();
    TestSetupFailures();
    TestTreeRateFailures();
    TestSwitchedRows();
    TestReadOnlyRows();
    TestUnknownClock();
    TestFailedWrites();
    TestStoppedInput();
    TestSetupChecks();
    TestTreeRates();
    TestMinRate();
    TestRepeatedRequests();
    TestTeardown();
    TestStartAndRestoreFail();
    TestRegisterTwice();
    TestNotPlatform();
    TestDriverIoctl();
    printf("rp1 clocks: all tests passed\n");
    return 0;
}
