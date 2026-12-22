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
 * The fake deviced and the register models that the host tests of the
 * brcm-soc module share (brcm_soc_dvp_test.c, brcm_soc_pm_test.c): a GIO
 * block, a dvp block, and the pm blocks of the BCM2711 and BCM2712, each a
 * device of its own. The test that includes this file adds its tests and a
 * main function.
 */

#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ctt_clock_service_server.h>
#include <ctt_driver_service_server.h>
#include <ctt_gpio_service_server.h>
#include <ctt_power_domain_service_server.h>
#include <ctt_reset_service_server.h>
#include <ddk/devices/clock.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/firmware-node.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <os/device.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>

#include "dvp.h"
#include "gio.h"
#include "pm.h"

#define CHECK(x) do { if (!(x)) { printf("CHECK failed at line %d: %s\n", __LINE__, #x); fflush(stdout); exit(1); } } while (0)

#define DVP_ID     40U
#define GPIO_ID    41U
#define UNKNOWN_ID 42U
// A dvp block whose node names another compatible first.
#define SECOND_ID  43U
#define PM2711_ID  44U
#define PM2712_ID  45U
#define DEVICE_COUNT 6U

// Register window ids the fake deviced hands out.
#define GPIO_RANGE   0U
#define DVP_RANGE    1U
#define PM_RANGE     2U
#define ASB_RANGE    3U
#define BRIDGE_RANGE 4U

#define DVP_WORDS  4U
#define GPIO_WORDS 16U
#define MAX_EVENTS 64U
#define MAX_MUTEXES 1024U

#define PARENT_RATE 108000000ULL

// The hardware as Linux's clk-bcm2711-dvp.c describes it. The test uses its
// own numbers, so a wrong number in dvp.h is caught.
#define MODEL_RESET_REGISTER 0x04U
#define MODEL_GATE_REGISTER  0x08U
#define MODEL_RESET_COUNT    6U
#define MODEL_CLOCK_COUNT    2U

// The pm block as owners/pm.c of deviced described it until 2026-12-20. The
// test uses its own numbers, so a wrong number in pm.h is caught.
#define MODEL_PM_WORDS          (0x400U / 4U)
#define MODEL_PASSWORD          0x5a000000U
#define MODEL_GRAFX_2711        0x10cU
#define MODEL_GRAFX_2712        0x304U
#define MODEL_V3D_RUN           (1U << 6)
#define MODEL_WATCHDOG_FIRST    0x1cU
#define MODEL_WATCHDOG_LAST     0x24U
#define MODEL_SLAVE_CONTROL     0x08U
#define MODEL_MASTER_CONTROL    0x0cU
#define MODEL_IDENTITY          0x20U
#define MODEL_IDENTITY_VALUE    0x62726467U
#define MODEL_STOP_REQUEST      (1U << 0)
#define MODEL_STOP_ACKNOWLEDGE  (1U << 1)
#define MODEL_ACKNOWLEDGE_READS 1000U
#define MODEL_PM_LOG            32U
// The top byte a read returns. Only the low 24 bits are register contents,
// so a value read back must lose its top byte before it is written.
#define MODEL_READ_TOP_BYTE     0x0f000000U

enum EventKind {
    EvPrepare,
    EvStop,
    EvAcquire,
    EvRelease,
    EvProtocol,
    EvEnable,
    EvDisable,
    EvParentRate
};

static enum EventKind g_events[MAX_EVENTS];
static uint32_t       g_eventCount;
static uint32_t       g_dvpRegs[DVP_WORDS];
static uint32_t       g_gioRegs[GPIO_WORDS];
static uint32_t       g_reads;
static uint32_t       g_writes;
static int            g_failWriteArmed;
static uint64_t       g_dvpLength;
static int            g_dvpType;
static oserr_t        g_parentStatus;
static uint64_t       g_parentRate;
static uint32_t       g_enableKinds[DEVICE_COUNT];
static int            g_prepared[DEVICE_COUNT];

// The pm model. PmRegs holds the 24 bits a write with the password stores.
// The bridge has a slave and a master control register, the bits a write
// stores, and an acknowledge that follows the stop request. A side set to
// stay silent for its next waits keeps reporting the other state instead.
// PmLog records each write to GRAFX and to a control register, such as "G+"
// (V3D reset bit set), "M-" (master side asked to stop) or "S+" (slave side
// asked to run). A write without the password is counted and changes
// nothing.
static struct {
    uint32_t PmRegs[MODEL_PM_WORDS];
    uint32_t Control[2];
    uint32_t Acknowledge[2];
    uint32_t SilentWaits[2];
    uint32_t ControlReads[2];
    uint32_t Identity;
    uint64_t BridgeLength;
    uint64_t PmLength;
    int      RegNamesVariant;
    uint32_t WithoutPassword;
    char     Log[MODEL_PM_LOG][4];
    uint32_t LogCount;
} g_pm;
static uint32_t       g_protocolIds[8];
static uint32_t       g_protocolCount;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    (void)level;
    (void)format;
}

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

static void
__Record(
    _In_ enum EventKind kind)
{
    CHECK(g_eventCount < MAX_EVENTS);
    g_events[g_eventCount++] = kind;
}

static int
__EventsAre(
    _In_ const enum EventKind* expected,
    _In_ uint32_t              count)
{
    if (g_eventCount != count) {
        return 0;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (g_events[i] != expected[i]) {
            return 0;
        }
    }
    return 1;
}

static void
__PmLog(
    _In_ char name,
    _In_ char direction)
{
    CHECK(g_pm.LogCount < MODEL_PM_LOG);
    g_pm.Log[g_pm.LogCount][0] = name;
    g_pm.Log[g_pm.LogCount][1] = direction;
    g_pm.Log[g_pm.LogCount][2] = '\0';
    g_pm.LogCount++;
}

// Compares the pm log since the last call with a space separated list such
// as "G+ M+ S+", then clears it.
static int
__PmLogIs(
    _In_ const char* expected)
{
    char     actual[MODEL_PM_LOG * 3 + 1] = { 0 };
    uint32_t offset = 0;
    int      same;

    for (uint32_t i = 0; i < g_pm.LogCount; i++) {
        offset += (uint32_t)snprintf(actual + offset, sizeof(actual) - offset, "%s%s",
                                     i ? " " : "", g_pm.Log[i]);
    }
    same = strcmp(actual, expected) == 0;
    if (!same) {
        printf("pm writes \"%s\", expected \"%s\"\n", actual, expected);
    }
    g_pm.LogCount = 0;
    return same;
}

static int
__ControlSide(
    _In_ size_t offset)
{
    CHECK(offset == MODEL_SLAVE_CONTROL || offset == MODEL_MASTER_CONTROL);
    return offset == MODEL_MASTER_CONTROL;
}

static size_t
__PmModelRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset)
{
    int side;

    if (io->Id == PM_RANGE) {
        // The driver must leave the watchdog registers of the kernel alone.
        CHECK(offset < MODEL_WATCHDOG_FIRST || offset > MODEL_WATCHDOG_LAST);
        CHECK(offset / 4U < MODEL_PM_WORDS);
        return g_pm.PmRegs[offset / 4U] | MODEL_READ_TOP_BYTE;
    }
    CHECK(io->Id == BRIDGE_RANGE);
    if (offset == MODEL_IDENTITY) {
        return g_pm.Identity;
    }
    side = __ControlSide(offset);
    g_pm.ControlReads[side]++;
    return g_pm.Control[side] | g_pm.Acknowledge[side] | MODEL_READ_TOP_BYTE;
}

static void
__PmModelWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ uint32_t    value)
{
    uint32_t stored = value & 0x00ffffffU;
    int      side;

    if ((value & 0xff000000U) != MODEL_PASSWORD) {
        g_pm.WithoutPassword++;
        return;
    }

    if (io->Id == PM_RANGE) {
        CHECK(offset < MODEL_WATCHDOG_FIRST || offset > MODEL_WATCHDOG_LAST);
        CHECK(offset / 4U < MODEL_PM_WORDS);
        g_pm.PmRegs[offset / 4U] = stored;
        if (offset == MODEL_GRAFX_2711 || offset == MODEL_GRAFX_2712) {
            __PmLog('G', (stored & MODEL_V3D_RUN) ? '+' : '-');
        }
        return;
    }

    CHECK(io->Id == BRIDGE_RANGE && offset != MODEL_IDENTITY);
    side = __ControlSide(offset);
    // The acknowledge bit reads back from the hardware, never from a write.
    g_pm.Control[side] = stored & ~MODEL_STOP_ACKNOWLEDGE;
    __PmLog(side ? 'M' : 'S', (stored & MODEL_STOP_REQUEST) ? '-' : '+');
    // A side that does not answer keeps reporting the other state.
    if (g_pm.SilentWaits[side] != 0) {
        g_pm.SilentWaits[side]--;
        g_pm.Acknowledge[side] = (stored & MODEL_STOP_REQUEST) ? 0 : MODEL_STOP_ACKNOWLEDGE;
        return;
    }
    g_pm.Acknowledge[side] = (stored & MODEL_STOP_REQUEST) ? MODEL_STOP_ACKNOWLEDGE : 0;
}

static uint32_t*
__Word(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    CHECK(length == 4U && offset % 4U == 0U);
    // The "asb" range of the pm node is never touched.
    CHECK(io->Id != ASB_RANGE);
    if (io->Id == DVP_RANGE) {
        // The block needs 0x0c bytes: the reset register and the gate
        // register, never anything at or past 0x0c.
        CHECK(offset == MODEL_RESET_REGISTER || offset == MODEL_GATE_REGISTER);
        return &g_dvpRegs[offset / 4U];
    }
    CHECK(io->Id == GPIO_RANGE && offset / 4U < GPIO_WORDS);
    return &g_gioRegs[offset / 4U];
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    CHECK(io != NULL);
    g_reads++;
    if (io->Id == PM_RANGE || io->Id == BRIDGE_RANGE) {
        CHECK(length == 4U && offset % 4U == 0U);
        return __PmModelRead(io, offset);
    }
    return *__Word(io, offset, length);
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    uint32_t* word;

    CHECK(io != NULL);
    g_writes++;
    if (g_failWriteArmed) {
        g_failWriteArmed = 0;
        return OS_EDEVFAULT;
    }
    if (io->Id == PM_RANGE || io->Id == BRIDGE_RANGE) {
        CHECK(length == 4U && offset % 4U == 0U);
        __PmModelWrite(io, offset, (uint32_t)value);
        return OS_EOK;
    }
    word = __Word(io, offset, length);
    *word = (uint32_t)value;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _In_ DeviceIo_t* io)
{
    (void)io;
    __Record(EvAcquire);
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _In_ DeviceIo_t* io)
{
    (void)io;
    __Record(EvRelease);
    return OS_EOK;
}

oserr_t
DeviceSetStage(
    _In_ uuid_t           device,
    _In_ enum DeviceStage stage)
{
    CHECK(device >= DVP_ID && device < DVP_ID + DEVICE_COUNT);
    g_prepared[device - DVP_ID] = stage == DevicePrepare;
    __Record(stage == DevicePrepare ? EvPrepare : EvStop);
    return OS_EOK;
}

// The parent clock is clock 0 of the dvp node's own "clocks" property. The
// device must be prepared before deviced answers.
oserr_t
DeviceClockGetRate(
    _In_  uuid_t    device,
    _In_  uint32_t  index,
    _Out_ uint64_t* hz)
{
    CHECK((device == DVP_ID || device == SECOND_ID) && index == 0);
    CHECK(g_prepared[device - DVP_ID]);
    __Record(EvParentRate);
    if (g_parentStatus != OS_EOK) {
        return g_parentStatus;
    }
    *hz = g_parentRate;
    return OS_EOK;
}

// Appends one property record to a firmware node description.
static uint8_t*
__Property(
    _In_ uint8_t*    cursor,
    _In_ const char* name,
    _In_ const void* value,
    _In_ uint32_t    valueLength)
{
    uint32_t nameLength = (uint32_t)strlen(name) + 1U;

    memcpy(cursor, &nameLength, 4U);
    memcpy(cursor + 4U, &valueLength, 4U);
    cursor += 8U;
    memcpy(cursor, name, nameLength);
    cursor += (nameLength + 3U) & ~3U;
    memcpy(cursor, value, valueLength);
    cursor += (valueLength + 3U) & ~3U;
    return cursor;
}

// The compatible list of each test device, as its node has it.
static const char*
__CompatibleOf(
    _In_  uuid_t    deviceID,
    _Out_ uint32_t* lengthOut)
{
    // "brcm,bcm2711-hdmi0", then "brcm,brcm2711-dvp": the block is named
    // by the second entry of the list.
    static const char second[] = "brcm,bcm2711-hdmi0\0brcm,brcm2711-dvp";
    const char*       compatible;

    if (deviceID == SECOND_ID) {
        *lengthOut = sizeof(second);
        return second;
    }
    if (deviceID == DVP_ID) {
        compatible = "brcm,brcm2711-dvp";
    } else if (deviceID == GPIO_ID) {
        compatible = "brcm,brcmstb-gpio";
    } else if (deviceID == PM2711_ID) {
        compatible = "brcm,bcm2711-pm";
    } else if (deviceID == PM2712_ID) {
        compatible = "brcm,bcm2712-pm";
    } else {
        CHECK(deviceID == UNKNOWN_ID);
        compatible = "brcm,bcm2711-hvs";
    }
    *lengthOut = (uint32_t)strlen(compatible) + 1U;
    return compatible;
}

oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              deviceID,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    // "brcm,gpio-bank-widths" = <17 6>, big-endian cells.
    static const uint8_t              widths[8] = { 0, 0, 0, 17, 0, 0, 0, 6 };
    struct DeviceFirmwareNodeRequest* chunk = buffer;
    struct DeviceFirmwareNodeHeader*  header;
    uint8_t                           node[256];
    uint8_t*                          cursor;
    const char*                       compatible;
    uint32_t                          compatibleLength;

    CHECK(request == OSIOCTLREQUEST_FIRMWARE_NODE && length == sizeof(*chunk));
    memset(node, 0, sizeof(node));
    header = (struct DeviceFirmwareNodeHeader*)node;
    header->Version = DEVICE_FIRMWARE_NODE_VERSION;
    cursor = node + sizeof(*header);
    compatible = __CompatibleOf(deviceID, &compatibleLength);
    cursor = __Property(cursor, "compatible", compatible, compatibleLength);
    header->PropertyCount = 1U;
    if (deviceID == GPIO_ID) {
        cursor = __Property(cursor, "brcm,gpio-bank-widths", widths, sizeof(widths));
        header->PropertyCount = 2U;
    }
    if (deviceID == PM2711_ID) {
        // Variant 0 is the Pi 4 tree. Variant 1 names its third range "asb2"
        // instead of "rpivid_asb". Variant 2 lists "rpivid_asb" first.
        static const char names[] = "pm\0asb\0rpivid_asb";
        static const char renamed[] = "pm\0asb\0asb2";
        static const char reordered[] = "rpivid_asb\0asb\0pm";

        if (g_pm.RegNamesVariant == 1) {
            cursor = __Property(cursor, "reg-names", renamed, sizeof(renamed));
        } else if (g_pm.RegNamesVariant == 2) {
            cursor = __Property(cursor, "reg-names", reordered, sizeof(reordered));
        } else {
            cursor = __Property(cursor, "reg-names", names, sizeof(names));
        }
        header->PropertyCount = 2U;
    }
    if (deviceID == PM2712_ID) {
        static const char names[] = "pm";

        cursor = __Property(cursor, "reg-names", names, sizeof(names));
        header->PropertyCount = 2U;
    }
    header->Length = (uint32_t)(cursor - node);

    chunk->Length = header->Length;
    chunk->Count = header->Length;
    memcpy(chunk->Data, node, header->Length);
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    memset(resources, 0, sizeof(*resources));
    resources->Count = 1;
    if (device == DVP_ID || device == SECOND_ID) {
        resources->Registers[0].Id = DVP_RANGE;
        resources->Registers[0].Type = g_dvpType;
        resources->Registers[0].Access.Memory.Length = g_dvpLength;
        return OS_EOK;
    }
    if (device == PM2711_ID) {
        // The ranges in "reg" order. Variant 2 of "reg-names" lists the
        // bridge first, so its ranges come in that order too.
        uint32_t pm = g_pm.RegNamesVariant == 2 ? 2 : 0;
        uint32_t bridge = g_pm.RegNamesVariant == 2 ? 0 : 2;

        resources->Count = 3;
        resources->Registers[pm].Id = PM_RANGE;
        resources->Registers[pm].Type = DeviceIoMemoryBased;
        resources->Registers[pm].Access.Memory.Length = g_pm.PmLength;
        resources->Registers[1].Id = ASB_RANGE;
        resources->Registers[1].Type = DeviceIoMemoryBased;
        resources->Registers[1].Access.Memory.Length = 0x24U;
        resources->Registers[bridge].Id = BRIDGE_RANGE;
        resources->Registers[bridge].Type = DeviceIoMemoryBased;
        resources->Registers[bridge].Access.Memory.Length = g_pm.BridgeLength;
        return OS_EOK;
    }
    if (device == PM2712_ID) {
        resources->Registers[0].Id = PM_RANGE;
        resources->Registers[0].Type = DeviceIoMemoryBased;
        resources->Registers[0].Access.Memory.Length = g_pm.PmLength;
        return OS_EOK;
    }
    CHECK(device == GPIO_ID);
    resources->Registers[0].Id = GPIO_RANGE;
    resources->Registers[0].Type = DeviceIoMemoryBased;
    resources->Registers[0].Access.Memory.Length = GPIO_WORDS * 4U;
    return OS_EOK;
}

static uint32_t*
__EnableSlot(
    _In_ uuid_t device)
{
    CHECK(device >= DVP_ID && device < DVP_ID + DEVICE_COUNT);
    return &g_enableKinds[device - DVP_ID];
}

oserr_t
DeviceControllerEnable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    *__EnableSlot(device) = kinds;
    __Record(EvEnable);
    return OS_EOK;
}

oserr_t
DeviceControllerDisable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    CHECK(kinds == *__EnableSlot(device));
    *__EnableSlot(device) = 0;
    __Record(EvDisable);
    return OS_EOK;
}

static gracht_server_t* const g_server = (gracht_server_t*)0x2222;
gracht_protocol_t ctt_driver_server_protocol = { .id = 1 };
gracht_protocol_t ctt_clock_server_protocol = { .id = 63 };
gracht_protocol_t ctt_gpio_server_protocol = { .id = 64 };
gracht_protocol_t ctt_reset_server_protocol = { .id = 66 };
gracht_protocol_t ctt_power_domain_server_protocol = { .id = 67 };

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
    CHECK(g_protocolCount < 8U);
    g_protocolIds[g_protocolCount++] = protocol->id;
    if (protocol != &ctt_driver_server_protocol) {
        __Record(EvProtocol);
    }
    return 0;
}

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

    test->Answers++;
    test->Result = result;
    test->Value = value;
    return 0;
}

int ctt_clock_get_enabled_response(struct gracht_message* m, oserr_t r, uint8_t v) { return __Answer(m, r, v); }
int ctt_clock_set_enabled_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_clock_get_rate_response(struct gracht_message* m, oserr_t r, uint64_t v) { return __Answer(m, r, v); }
int ctt_clock_set_min_rate_response(struct gracht_message* m, oserr_t r, uint64_t v) { return __Answer(m, r, v); }
int ctt_reset_assert_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_reset_deassert_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_power_domain_set_enabled_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_set_direction_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_set_value_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_get_value_response(struct gracht_message* m, oserr_t r, uint32_t v) { return __Answer(m, r, v); }
int ctt_gpio_interrupt_route_response(struct gracht_message* m, oserr_t r, enum ctt_gpio_route k, uint32_t idx)
{
    (void)k; (void)idx; return __Answer(m, r, 0);
}
int ctt_gpio_interrupt_connect_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_gpio_interrupt_disconnect_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_driver_ioctl_response(struct gracht_message* m, uint8_t* d, uint32_t c, oserr_t r)
{
    (void)d; (void)c; return __Answer(m, r, 0);
}

#include BRCM_SOC_DEVICE_SOURCE

// The host of the module, which the module part of the shared host keeps.
#define g_host (*PlatformControllerModuleHost())

static void
__Reset(void)
{
    CHECK(g_host.Devices.head == NULL);
    g_eventCount = 0;
    memset(g_dvpRegs, 0, sizeof(g_dvpRegs));
    memset(g_gioRegs, 0, sizeof(g_gioRegs));
    g_reads = 0;
    g_writes = 0;
    g_failWriteArmed = 0;
    g_dvpLength = 0x10U;
    g_dvpType = DeviceIoMemoryBased;
    g_parentStatus = OS_EOK;
    g_parentRate = PARENT_RATE;
    memset(g_enableKinds, 0, sizeof(g_enableKinds));
    memset(g_prepared, 0, sizeof(g_prepared));
    memset(&g_pm, 0, sizeof(g_pm));
    g_pm.Identity = MODEL_IDENTITY_VALUE;
    g_pm.BridgeLength = 0x24U;
    g_pm.PmLength = 0x308U;
    g_protocolCount = 0;
    CHECK(OnLoad() == OS_EOK);
}

static void
__Register(
    _In_ uuid_t deviceId)
{
    struct sys_device  description = { 0 };
    struct TestMessage message = { 0 };

    description.content_type = SYS_DEVICE_CONTENT_PLATFORM;
    description.content.platform.id = deviceId;
    // deviced sends the compatible list of the node with the device.
    description.content.platform.compatibles = (uint8_t*)__CompatibleOf(deviceId, &description.content.platform.compatibles_count);
    ctt_driver_register_device_invocation(&message.Base, &description);
}

// Stops the module, whose stop tears every block down, and checks that the
// block is gone. A module stops only once, so a second call finds nothing
// left to do.
static void
__Unload(
    _In_ uuid_t deviceId)
{
    OnUnload();
    CHECK(list_find_value(&g_host.Devices, (void*)(uintptr_t)deviceId) == NULL);
}

static oserr_t
__Reset_(
    _In_ uuid_t   deviceId,
    _In_ uint32_t line,
    _In_ int      asserted)
{
    struct TestMessage m = { 0 };

    if (asserted) {
        ctt_reset_assert_invocation(&m.Base, deviceId, line);
    } else {
        ctt_reset_deassert_invocation(&m.Base, deviceId, line);
    }
    CHECK(m.Answers == 1);
    return m.Result;
}

static oserr_t
__ClockSet(
    _In_ uuid_t   deviceId,
    _In_ uint32_t clock,
    _In_ int      enabled)
{
    struct TestMessage m = { 0 };

    ctt_clock_set_enabled_invocation(&m.Base, deviceId, clock, enabled ? 1 : 0);
    CHECK(m.Answers == 1);
    return m.Result;
}

static oserr_t
__ClockGet(
    _In_  uuid_t    deviceId,
    _In_  uint32_t  clock,
    _Out_ uint64_t* enabled)
{
    struct TestMessage m = { 0 };

    ctt_clock_get_enabled_invocation(&m.Base, deviceId, clock);
    CHECK(m.Answers == 1);
    *enabled = m.Value;
    return m.Result;
}

static oserr_t
__ClockRate(
    _In_  uuid_t    deviceId,
    _In_  uint32_t  clock,
    _Out_ uint64_t* rate)
{
    struct TestMessage m = { 0 };

    ctt_clock_get_rate_invocation(&m.Base, deviceId, clock);
    CHECK(m.Answers == 1);
    *rate = m.Value;
    return m.Result;
}

static oserr_t
__ClockMinRate(
    _In_  uuid_t    deviceId,
    _In_  uint32_t  clock,
    _In_  uint64_t  minimum,
    _Out_ uint64_t* rate)
{
    struct TestMessage m = { 0 };

    ctt_clock_set_min_rate_invocation(&m.Base, deviceId, clock, minimum);
    CHECK(m.Answers == 1);
    *rate = m.Value;
    return m.Result;
}

static oserr_t
__GpioSet(
    _In_ uuid_t   deviceId,
    _In_ uint32_t line,
    _In_ uint32_t value)
{
    struct TestMessage m = { 0 };

    ctt_gpio_set_direction_invocation(&m.Base, deviceId, line, CTT_GPIO_DIRECTION_OUTPUT, value);
    CHECK(m.Answers == 1);
    return m.Result;
}


static oserr_t
__PowerDomain(
    _In_ uuid_t   deviceId,
    _In_ uint32_t domain,
    _In_ int      enabled)
{
    struct TestMessage m = { 0 };

    ctt_power_domain_set_enabled_invocation(&m.Base, deviceId, domain, enabled ? 1 : 0);
    CHECK(m.Answers == 1);
    return m.Result;
}
