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
 * Host test of the RP1 GPIO and pin-state block (modules/platform/rp1/gpio.c
 * integrated through device.c, service.c and main.c) against a 3-range
 * model of RP1 CTRL, RIO (with SET/CLR aliases) and pads registers.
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
#include <ctt_pins_service_server.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/firmware-node.h>
#include <ddk/devices/resources.h>
#include <ddk/utils.h>
#include <os/device.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>

#include "gpio.h"
#include "registers.h"

#define CHECK(x) do { if (!(x)) { printf("CHECK failed at line %d: %s\n", __LINE__, #x); fflush(stdout); exit(1); } } while (0)

#define DEVICE_ID    31U
#define RANGE_WORDS  (0xc000U / 4U)
#define MAX_EVENTS   64U
#define MAX_MUTEXES  1024U

enum EventKind {
    EvPrepare,
    EvStop,
    EvAcquire,
    EvRelease,
    EvProtocol,
    EvEnable,
    EvDisable
};

static enum EventKind g_events[MAX_EVENTS];
static uint32_t       g_eventCount;
static uint32_t       g_ctrlRegs[RANGE_WORDS];
static uint32_t       g_rioOut[3];
static uint32_t       g_rioOe[3];
static uint32_t       g_rioIn[3];
static uint32_t       g_padRegs[RANGE_WORDS];
static uint32_t       g_failWriteOffset;
static int            g_failWriteArmed;
static uint32_t       g_dropWriteOffset;
static int            g_dropWriteArmed;
static uint32_t       g_enableKinds;
static uint32_t       g_rangeCount;
static uint64_t       g_rangeLengths[3];
static int            g_rangeTypes[3];
static uint16_t       g_parentVendor;
static uint16_t       g_parentProduct;
static uint32_t       g_protocolIds[8];
static uint32_t       g_protocolCount;
static uint32_t       g_writeSeq[16];
static uint32_t       g_writeSeqCount;
static int            g_recordWrites;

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

static uint32_t*
__RegWord(
    _In_  DeviceIo_t* io,
    _In_  uint32_t    offset,
    _Out_ int*        isRio)
{
    *isRio = 0;
    CHECK(offset % 4U == 0U && offset / 4U < RANGE_WORDS);
    if (io->Id == RP1_GPIO_CONTROL_RANGE) {
        return &g_ctrlRegs[offset / 4U];
    }
    if (io->Id == RP1_GPIO_PADS_RANGE) {
        return &g_padRegs[offset / 4U];
    }
    if (io->Id == RP1_GPIO_RIO_RANGE) {
        *isRio = 1;
        return NULL;
    }
    CHECK(false);
    return NULL;
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    int isRio;

    CHECK(length == 4U);
    if (io->Id == RP1_GPIO_RIO_RANGE) {
        uint32_t bank = (uint32_t)offset / RP1_GPIO_BANK_STRIDE;
        uint32_t reg = (uint32_t)offset % RP1_GPIO_BANK_STRIDE;

        CHECK(bank < 3U);
        if (reg == RP1_RIO_OUT) {
            return g_rioOut[bank];
        }
        if (reg == RP1_RIO_OE) {
            return g_rioOe[bank];
        }
        if (reg == RP1_RIO_IN) {
            return g_rioIn[bank];
        }
        CHECK(false);
    }
    return *__RegWord(io, (uint32_t)offset, &isRio);
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    uint32_t* word;
    int       isRio;

    CHECK(length == 4U);
    if (g_recordWrites && g_writeSeqCount < 16U) {
        g_writeSeq[g_writeSeqCount++] = (uint32_t)offset | (io->Id << 24);
    }
    if (g_failWriteArmed && offset == g_failWriteOffset) {
        g_failWriteArmed = 0;
        return OS_EDEVFAULT;
    }
    if (g_dropWriteArmed && offset == g_dropWriteOffset) {
        g_dropWriteArmed = 0;
        return OS_EOK;
    }
    word = __RegWord(io, (uint32_t)offset, &isRio);
    if (isRio) {
        uint32_t bank = (uint32_t)offset / RP1_GPIO_BANK_STRIDE;
        uint32_t reg = (uint32_t)offset % RP1_GPIO_BANK_STRIDE;

        CHECK(bank < 3U);
        if (reg == RP1_RIO_SET_OFFSET + RP1_RIO_OUT) {
            g_rioOut[bank] |= (uint32_t)value;
        } else if (reg == RP1_RIO_CLR_OFFSET + RP1_RIO_OUT) {
            g_rioOut[bank] &= ~(uint32_t)value;
        } else if (reg == RP1_RIO_SET_OFFSET + RP1_RIO_OE) {
            g_rioOe[bank] |= (uint32_t)value;
        } else if (reg == RP1_RIO_CLR_OFFSET + RP1_RIO_OE) {
            g_rioOe[bank] &= ~(uint32_t)value;
        } else {
            CHECK(false);
        }
        return OS_EOK;
    }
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
    CHECK(device == DEVICE_ID);
    __Record(stage == DevicePrepare ? EvPrepare : EvStop);
    return OS_EOK;
}

oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              deviceID,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    static const char compatName[] = "compatible";
    static const char compatValue[] = "raspberrypi,rp1-gpio";
    struct DeviceFirmwareNodeRequest* chunk = buffer;
    struct DeviceFirmwareNodeHeader*  header;
    uint8_t*                          cursor;
    uint32_t                          namePadded = (sizeof(compatName) + 3U) & ~3U;
    uint32_t                          valuePadded = (sizeof(compatValue) + 3U) & ~3U;
    uint32_t                          total = (uint32_t)sizeof(*header) + 8U + namePadded + valuePadded;
    uint8_t                           node[256];
    uint32_t                          val;

    CHECK(deviceID == DEVICE_ID);
    CHECK(request == OSIOCTLREQUEST_FIRMWARE_NODE && length == sizeof(*chunk));
    CHECK(total <= sizeof(node));
    memset(node, 0, total);
    header = (struct DeviceFirmwareNodeHeader*)node;
    header->Version = DEVICE_FIRMWARE_NODE_VERSION;
    header->Length = total;
    header->PropertyCount = 1U;
    cursor = node + sizeof(*header);
    val = (uint32_t)sizeof(compatName);
    memcpy(cursor, &val, 4U);
    cursor += 4U;
    val = (uint32_t)sizeof(compatValue);
    memcpy(cursor, &val, 4U);
    cursor += 4U;
    memcpy(cursor, compatName, sizeof(compatName));
    cursor += namePadded;
    memcpy(cursor, compatValue, sizeof(compatValue));

    chunk->Length = total;
    chunk->Count = total;
    memcpy(chunk->Data, node, total);
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    CHECK(device == DEVICE_ID);
    memset(resources, 0, sizeof(*resources));
    resources->ParentPci.VendorId = g_parentVendor;
    resources->ParentPci.ProductId = g_parentProduct;
    resources->Count = g_rangeCount;
    for (uint32_t i = 0; i < 3U; i++) {
        resources->Registers[i].Id = i;
        resources->Registers[i].Type = g_rangeTypes[i];
        resources->Registers[i].Access.Memory.Length = g_rangeLengths[i];
    }
    return OS_EOK;
}

oserr_t
DeviceControllerEnable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    CHECK(device == DEVICE_ID);
    g_enableKinds = kinds;
    __Record(EvEnable);
    return OS_EOK;
}

oserr_t
DeviceControllerDisable(
    _In_ uuid_t   device,
    _In_ uint32_t kinds)
{
    CHECK(device == DEVICE_ID);
    CHECK(kinds == g_enableKinds);
    __Record(EvDisable);
    return OS_EOK;
}

static gracht_server_t* const g_server = (gracht_server_t*)0x2222;
gracht_protocol_t ctt_driver_server_protocol = { .id = 1 };
gracht_protocol_t ctt_clock_server_protocol = { .id = 63 };
gracht_protocol_t ctt_gpio_server_protocol = { .id = 64 };
gracht_protocol_t ctt_pins_server_protocol = { .id = 65 };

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
    uint32_t              Value;
    struct gracht_message Base;
};

static int
__Answer(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result,
    _In_ uint32_t               value)
{
    struct TestMessage* test = (struct TestMessage*)((char*)message - offsetof(struct TestMessage, Base));

    test->Answers++;
    test->Result = result;
    test->Value = value;
    return 0;
}

int ctt_clock_get_enabled_response(struct gracht_message* m, oserr_t r, uint8_t v) { return __Answer(m, r, v); }
int ctt_clock_set_enabled_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0); }
int ctt_clock_get_rate_response(struct gracht_message* m, oserr_t r, uint64_t v) { (void)v; return __Answer(m, r, 0); }
int ctt_clock_set_min_rate_response(struct gracht_message* m, oserr_t r, uint64_t v) { (void)v; return __Answer(m, r, 0); }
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
    (void)d; (void)c; return __Answer(m, r, 0);
}

#include RP1_DEVICE_SOURCE

// The host of the module, which the module part of the shared host keeps.
#define g_host (*PlatformControllerModuleHost())

static void
__Reset(void)
{
    CHECK(g_host.Devices.head == NULL);
    g_eventCount = 0;
    memset(g_ctrlRegs, 0, sizeof(g_ctrlRegs));
    memset(g_rioOut, 0, sizeof(g_rioOut));
    memset(g_rioOe, 0, sizeof(g_rioOe));
    memset(g_rioIn, 0, sizeof(g_rioIn));
    memset(g_padRegs, 0, sizeof(g_padRegs));
    g_failWriteOffset = 0;
    g_failWriteArmed = 0;
    g_dropWriteOffset = 0;
    g_dropWriteArmed = 0;
    g_enableKinds = 0;
    g_rangeCount = 3U;
    g_rangeLengths[0] = 0xc000U;
    g_rangeLengths[1] = 0xc000U;
    g_rangeLengths[2] = 0xc000U;
    g_rangeTypes[0] = DeviceIoMemoryBased;
    g_rangeTypes[1] = DeviceIoMemoryBased;
    g_rangeTypes[2] = DeviceIoMemoryBased;
    g_parentVendor = RP1_PCI_VENDOR_ID;
    g_parentProduct = RP1_PCI_DEVICE_ID;
    g_protocolCount = 0;
    g_writeSeqCount = 0;
    g_recordWrites = 0;
    CHECK(OnLoad() == OS_EOK);
}

// Stops the module. Its stop tears every block down, and the block must be
// gone afterwards.
static void
__Unload(void)
{
    OnUnload();
    CHECK(g_host.Devices.head == NULL);
}

static void
__Register(void)
{
    struct sys_device description = { 0 };
    struct TestMessage message = { 0 };

    description.content_type = SYS_DEVICE_CONTENT_PLATFORM;
    description.content.platform.id = DEVICE_ID;
    // deviced sends the compatible list of the node with the device.
    description.content.platform.compatibles = (uint8_t*)"raspberrypi,rp1-gpio";
    description.content.platform.compatibles_count = sizeof("raspberrypi,rp1-gpio");
    ctt_driver_register_device_invocation(&message.Base, &description);
}

static oserr_t
__SetDirection(uint32_t line, enum ctt_gpio_direction dir, uint32_t value)
{
    struct TestMessage m = { 0 };

    ctt_gpio_set_direction_invocation(&m.Base, DEVICE_ID, line, dir, value);
    CHECK(m.Answers == 1);
    return m.Result;
}

static oserr_t
__SetValue(uint32_t line, uint32_t value)
{
    struct TestMessage m = { 0 };

    ctt_gpio_set_value_invocation(&m.Base, DEVICE_ID, line, value);
    CHECK(m.Answers == 1);
    return m.Result;
}

static oserr_t
__GetValue(uint32_t line, uint32_t* value)
{
    struct TestMessage m = { 0 };

    ctt_gpio_get_value_invocation(&m.Base, DEVICE_ID, line);
    CHECK(m.Answers == 1);
    *value = m.Value;
    return m.Result;
}

static oserr_t
__PinApply(const char* pin, const char* func, enum ctt_pin_bias bias)
{
    struct TestMessage m = { 0 };

    ctt_pins_apply_invocation(&m.Base, DEVICE_ID, pin, func, bias);
    CHECK(m.Answers == 1);
    return m.Result;
}

static oserr_t
__PinRestore(const char* pin)
{
    struct TestMessage m = { 0 };

    ctt_pins_restore_invocation(&m.Base, DEVICE_ID, pin);
    CHECK(m.Answers == 1);
    return m.Result;
}

static void
TestSetupAndRangeValidation(void)
{

    __Reset();
    g_rangeCount = 2U;
    __Register();
    CHECK(g_host.Devices.head == NULL);

    __Reset();
    g_rangeLengths[1] = RP1_GPIO_RIO_MINIMUM_LENGTH - 4U;
    __Register();
    CHECK(g_host.Devices.head == NULL);

    __Reset();
    g_rangeTypes[2] = DeviceIoPortBased;
    __Register();
    CHECK(g_host.Devices.head == NULL);

    __Reset();
    __Register();
    CHECK(g_host.Devices.head != NULL);
    CHECK(g_enableKinds == (DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_PINS));
    CHECK(g_protocolIds[0] == ctt_driver_server_protocol.id);
    CHECK(g_protocolIds[1] == ctt_gpio_server_protocol.id);
    CHECK(g_protocolIds[2] == ctt_pins_server_protocol.id);
    __Unload();
    printf("setup and range validation: passed\n");
}

static void
TestGpioOperations(void)
{
    struct TestMessage m = { 0 };
    uint32_t           val = 0;

    __Reset();
    __Register();

    // Bank 1 line 32 (pin 4): set output high.
    g_ctrlRegs[RP1_GPIO_CTRL(1U, 4U) / 4U] = RP1_GPIO_CTRL_OUTOVER_MASK | RP1_GPIO_CTRL_OEOVER_MASK | 0x1fU;
    g_padRegs[RP1_PADS_GPIO(1U, 4U) / 4U] = RP1_PADS_OUTPUT_DISABLE;
    g_recordWrites = 1;
    CHECK(__SetDirection(32U, CTT_GPIO_DIRECTION_OUTPUT, 1U) == OS_EOK);
    g_recordWrites = 0;
    // Level must be driven through RIO OUT SET before OE SET.
    CHECK(g_writeSeq[0] == ((RP1_GPIO_RIO_RANGE << 24) | RP1_RIO_REG(1U, RP1_RIO_SET_OFFSET + RP1_RIO_OUT)));
    CHECK((g_rioOut[1] & (1U << 4)) != 0U);
    CHECK((g_rioOe[1] & (1U << 4)) != 0U);
    CHECK((g_ctrlRegs[RP1_GPIO_CTRL(1U, 4U) / 4U] & 0x1fU) == RP1_GPIO_CTRL_FUNCSEL_GPIO);
    CHECK((g_ctrlRegs[RP1_GPIO_CTRL(1U, 4U) / 4U] & (RP1_GPIO_CTRL_OUTOVER_MASK | RP1_GPIO_CTRL_OEOVER_MASK)) == 0U);
    CHECK((g_padRegs[RP1_PADS_GPIO(1U, 4U) / 4U] & RP1_PADS_OUTPUT_DISABLE) == 0U);
    CHECK((g_padRegs[RP1_PADS_GPIO(1U, 4U) / 4U] & RP1_PADS_INPUT_ENABLE) != 0U);

    // Toggle output low and back.
    CHECK(__SetValue(32U, 0U) == OS_EOK);
    CHECK((g_rioOut[1] & (1U << 4)) == 0U);
    CHECK(__SetValue(32U, 1U) == OS_EOK);
    CHECK((g_rioOut[1] & (1U << 4)) != 0U);

    // Set input on bank 2 line 53 (pin 19), verify SetValue is refused.
    CHECK(__SetDirection(53U, CTT_GPIO_DIRECTION_INPUT, 0U) == OS_EOK);
    CHECK((g_rioOe[2] & (1U << 19)) == 0U);
    CHECK(__SetValue(53U, 1U) == OS_EPERMISSIONS);
    g_rioIn[2] = 1U << 19;
    CHECK(__GetValue(53U, &val) == OS_EOK && val == 1U);
    g_rioIn[2] = 0U;
    CHECK(__GetValue(53U, &val) == OS_EOK && val == 0U);

    // Boundary and invalid arguments.
    CHECK(__SetDirection(54U, CTT_GPIO_DIRECTION_INPUT, 0U) == OS_EINVALPARAMS);
    CHECK(__SetValue(32U, 2U) == OS_EINVALPARAMS);
    CHECK(__GetValue(54U, &val) == OS_EINVALPARAMS);
    CHECK(__SetDirection(0U, (enum ctt_gpio_direction)99, 0U) == OS_EINVALPARAMS);

    // Interrupt calls answer OS_ENOTSUPPORTED.
    ctt_gpio_interrupt_route_invocation(&m.Base, DEVICE_ID, 0U, 0U);
    CHECK(m.Result == OS_ENOTSUPPORTED);
    memset(&m, 0, sizeof(m));
    ctt_gpio_interrupt_connect_invocation(&m.Base, DEVICE_ID, 0U, 0U, 10U);
    CHECK(m.Result == OS_ENOTSUPPORTED);
    memset(&m, 0, sizeof(m));
    ctt_gpio_interrupt_disconnect_invocation(&m.Base, DEVICE_ID, 0U);
    CHECK(m.Result == OS_ENOTSUPPORTED);

    __Unload();
    printf("gpio operations: passed\n");
}

static void
TestPinOperationsAndTeardown(void)
{
    uint32_t origPad14 = RP1_PADS_OUTPUT_DISABLE | RP1_PADS_PULL_DOWN;
    uint32_t origCtrl14 = RP1_GPIO_CTRL_OUTOVER_MASK | 0x1fU;
    uint32_t origPad42 = RP1_PADS_PULL_UP;
    uint32_t origCtrl42 = 0x1fU;

    __Reset();
    __Register();

    g_padRegs[RP1_PADS_GPIO(0U, 14U) / 4U] = origPad14;
    g_ctrlRegs[RP1_GPIO_CTRL(0U, 14U) / 4U] = origCtrl14;
    g_padRegs[RP1_PADS_GPIO(2U, 8U) / 4U] = origPad42;
    g_ctrlRegs[RP1_GPIO_CTRL(2U, 8U) / 4U] = origCtrl42;

    // Invalid pin names, functions, and biases.
    CHECK(__PinApply("pin14", "uart0", CTT_PIN_BIAS_NONE) == OS_ENOTSUPPORTED);
    CHECK(__PinApply("gpio54", "gpio", CTT_PIN_BIAS_NONE) == OS_ENOTSUPPORTED);
    CHECK(__PinApply("gpio13", "uart0", CTT_PIN_BIAS_NONE) == OS_ENOTSUPPORTED);
    CHECK(__PinApply("gpio41", "vbus1", CTT_PIN_BIAS_NONE) == OS_ENOTSUPPORTED);
    CHECK(__PinApply("gpio14", "spi0", CTT_PIN_BIAS_NONE) == OS_ENOTSUPPORTED);
    CHECK(__PinApply("gpio14", "uart0", (enum ctt_pin_bias)99) == OS_EINVALPARAMS);
    CHECK(__PinRestore("gpio14") == OS_ENOENT);

    // Apply uart0 on gpio14 and check pad + ctrl, then duplicate -> OS_EBUSY.
    CHECK(__PinApply("gpio14", "uart0", CTT_PIN_BIAS_NONE) == OS_EOK);
    CHECK((g_padRegs[RP1_PADS_GPIO(0U, 14U) / 4U] & RP1_PADS_PULL_MASK) == RP1_PADS_PULL_NONE);
    CHECK((g_padRegs[RP1_PADS_GPIO(0U, 14U) / 4U] & RP1_PADS_INPUT_ENABLE) != 0U);
    CHECK((g_padRegs[RP1_PADS_GPIO(0U, 14U) / 4U] & RP1_PADS_OUTPUT_DISABLE) == 0U);
    CHECK((g_ctrlRegs[RP1_GPIO_CTRL(0U, 14U) / 4U] & 0x1fU) == RP1_GPIO_CTRL_FUNCSEL_UART0);
    CHECK(__PinApply("gpio14", "uart0", CTT_PIN_BIAS_NONE) == OS_EBUSY);

    // Restore gpio14 puts exact original values back.
    CHECK(__PinRestore("gpio14") == OS_EOK);
    CHECK(g_padRegs[RP1_PADS_GPIO(0U, 14U) / 4U] == origPad14);
    CHECK(g_ctrlRegs[RP1_GPIO_CTRL(0U, 14U) / 4U] == origCtrl14);

    // Empty function leaves FUNCSEL untouched and only changes pad bias.
    CHECK(__PinApply("gpio14", "", CTT_PIN_BIAS_PULL_UP) == OS_EOK);
    CHECK((g_padRegs[RP1_PADS_GPIO(0U, 14U) / 4U] & RP1_PADS_PULL_MASK) == RP1_PADS_PULL_UP);
    CHECK(g_ctrlRegs[RP1_GPIO_CTRL(0U, 14U) / 4U] == origCtrl14);
    CHECK(__PinRestore("gpio14") == OS_EOK);
    CHECK(g_padRegs[RP1_PADS_GPIO(0U, 14U) / 4U] == origPad14);

    // Failed CTRL write rolls back PAD write.
    g_failWriteOffset = RP1_GPIO_CTRL(0U, 14U);
    g_failWriteArmed = 1;
    CHECK(__PinApply("gpio14", "uart0", CTT_PIN_BIAS_PULL_UP) == OS_EDEVFAULT);
    CHECK(g_padRegs[RP1_PADS_GPIO(0U, 14U) / 4U] == origPad14);
    CHECK(g_ctrlRegs[RP1_GPIO_CTRL(0U, 14U) / 4U] == origCtrl14);

    // Teardown restores vbus1 (gpio42) and uart0 (gpio14) in reverse order.
    CHECK(__PinApply("gpio14", "uart0", CTT_PIN_BIAS_NONE) == OS_EOK);
    CHECK(__PinApply("gpio42", "vbus1", CTT_PIN_BIAS_PULL_DOWN) == OS_EOK);
    CHECK((g_ctrlRegs[RP1_GPIO_CTRL(2U, 8U) / 4U] & 0x1fU) == RP1_GPIO_CTRL_FUNCSEL_VBUS1);
    g_recordWrites = 1;
    __Unload();
    g_recordWrites = 0;
    CHECK(g_writeSeq[0] == ((RP1_GPIO_CONTROL_RANGE << 24) | RP1_GPIO_CTRL(2U, 8U)));
    CHECK(g_padRegs[RP1_PADS_GPIO(0U, 14U) / 4U] == origPad14);
    CHECK(g_ctrlRegs[RP1_GPIO_CTRL(0U, 14U) / 4U] == origCtrl14);
    CHECK(g_padRegs[RP1_PADS_GPIO(2U, 8U) / 4U] == origPad42);
    CHECK(g_ctrlRegs[RP1_GPIO_CTRL(2U, 8U) / 4U] == origCtrl42);

    // The GPIO block has no clock table, so a clock request to it is refused.
    __Reset();
    __Register();
    {
        struct TestMessage message = { 0 };

        ctt_clock_get_rate_invocation(&message.Base, DEVICE_ID, 15);
        CHECK(message.Answers == 1 && message.Result == OS_ENOTSUPPORTED);
    }
    __Unload();
    printf("pin operations and teardown: passed\n");
}

int
main(void)
{
    TestSetupAndRangeValidation();
    TestGpioOperations();
    TestPinOperationsAndTeardown();
    printf("rp1 gpio and pins tests: passed\n");
    return 0;
}
