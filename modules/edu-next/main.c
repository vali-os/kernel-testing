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
 *
 * The next user of the EDU interrupt line, built with VALI_EDU_ONESHOT and
 * VALI_EDU_END_WITH_INTERRUPTS. The EDU driver ends its process while it holds
 * its one-shot line (testing/modules/edu/oneshot.c). This driver then reserves
 * the same line for another device and checks that its interrupts arrive. It
 * does so first as a one-shot line, as a hold that the kernel forgot to end
 * would keep every handler from running. Then it does the same as an ordinary
 * line, which the kernel must no longer treat as one-shot.
 * The device is QEMU's e1000 network card (8086:100e), which
 * testing/interrupt_qemu_test.py puts in a slot with the same INTx line. The
 * card is only used to raise interrupts by software.
 * Register definitions: Intel 8254x software developer's manual, chapter 13.
 */
#include <ctt_driver_service_server.h>
#include <ddk/convert/device.h>
#include <ddk/devices/bus.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/interrupts/pci.h>
#include <os/syslog.h>
#include <os/device.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <threads.h>
#include <time.h>

// Interrupt registers in BAR0, 32 bits wide. ICR holds the causes, and a read
// clears them. A write to ICS sets causes, one to IMS allows them to raise the
// INTx pin, and one to IMC stops that.
#define E1000_REGISTER_ICR  0xC0
#define E1000_REGISTER_ICS  0xC8
#define E1000_REGISTER_IMS  0xD0
#define E1000_REGISTER_IMC  0xD8
#define E1000_REGISTER_SIZE 4

// The cause that the test raises: MDIO access complete. The card never raises
// it by itself here, as nothing uses its MDIO bus.
#define E1000_CAUSE_MDAC 0x200

// The EDU driver needs about 20 seconds, and between two of its steps the line
// is free for a moment. So wait this long before the first try, and then try
// once a second while the line is still taken.
#define NEXT_START_SECONDS   60
#define NEXT_RESERVE_SECONDS 60

// How many interrupts to raise, and how many 1 ms sleeps to wait for each.
#define NEXT_CAUSES      8
#define NEXT_DELIVERY_MS 2000

extern gracht_server_t* __crt_get_module_server(void);
struct ioset_event;

/** @brief The network card, its interrupt and the count of the fast handler. */
struct __NextTest {
    BusDevice_t*          Device;
    DeviceInterrupt_t     Interrupt;
    _Atomic(unsigned int) Count;
    bool                  Acquired;
};

// If cleanup fails, keep resources alive for any fast handler still mapped.
// The self-test reports the failure.
static struct __NextTest* g_test;

DDK_IRQ_HANDLER
static irqstatus_t
__Interrupt(
    _In_ InterruptFunctionTable_t* functions,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;
    _Atomic(unsigned int)*    count = (_Atomic(unsigned int)*)INTERRUPT_RESOURCE(resources, 0);
    DeviceIo_t*               registers = INTERRUPT_IOSPACE(resources, 0);

    // The read clears the cause, which also drops the pin.
    if (functions->ReadIoSpace(registers, E1000_REGISTER_ICR, E1000_REGISTER_SIZE) == 0) {
        return IRQSTATUS_NOT_HANDLED;
    }
    atomic_fetch_add(count, 1);
    return IRQSTATUS_HANDLED;
}

static oserr_t
__Sleep(
    _In_ unsigned int seconds,
    _In_ unsigned int milliseconds)
{
    struct timespec duration = { .tv_sec = seconds, .tv_nsec = milliseconds * 1000000L };
    int             status;

    status = thrd_sleep(&duration, NULL);
    if (status != 0) {
        ERROR("EDU next user: sleeping failed: %i", status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Reserves the INTx line. OS_EBUSY means that the EDU driver still has it.
static oserr_t
__ReserveLine(
    _In_ struct __NextTest* test)
{
    uint32_t count;
    oserr_t  status = OS_EBUSY;
    oserr_t  sleepStatus;

    for (unsigned int i = 0; i < NEXT_RESERVE_SECONDS; i++) {
        status = DeviceInterruptAllocatePci(&test->Interrupt, 1, 1, INTERRUPT_STRATEGY_INTx, &count);
        if (status != OS_EBUSY) {
            break;
        }
        sleepStatus = __Sleep(1, 0);
        if (sleepStatus != OS_EOK) {
            return sleepStatus;
        }
    }
    if (status != OS_EOK) {
        ERROR("EDU next user: reserving line %i failed: %u", test->Interrupt.Line.Line, status);
    }
    return status;
}

static oserr_t
__SetupInterrupt(
    _In_ struct __NextTest* test)
{
    oserr_t status;

    status = DeviceInterruptSetHandler(&test->Interrupt, 0, __Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU next user: setting the handler failed: %u", status);
        return status;
    }
    status = DeviceInterruptAddIoResource(&test->Interrupt, 0, &test->Device->IoSpaces[0]);
    if (status != OS_EOK) {
        ERROR("EDU next user: adding the registers failed: %u", status);
        return status;
    }
    status = DeviceInterruptAddMemoryResource(&test->Interrupt, 0, (uintptr_t)&test->Count,
                                              sizeof(test->Count), 0);
    if (status != OS_EOK) {
        ERROR("EDU next user: adding the counter failed: %u", status);
        return status;
    }
    status = DeviceInterruptEnable(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU next user: enabling the interrupt failed: %u", status);
    }
    return status;
}

// Raises NEXT_CAUSES interrupts one by one and waits for each. On a one-shot
// line it ends the hold after each, as the next one would not arrive otherwise.
static oserr_t
__RaiseInterrupts(
    _In_ struct __NextTest* test)
{
    DeviceIo_t* registers = &test->Device->IoSpaces[0];
    oserr_t     status;

    atomic_store(&test->Count, 0);
    DeviceIoWrite(registers, E1000_REGISTER_IMS, E1000_CAUSE_MDAC, E1000_REGISTER_SIZE);
    for (unsigned int i = 1; i <= NEXT_CAUSES; i++) {
        DeviceIoWrite(registers, E1000_REGISTER_ICS, E1000_CAUSE_MDAC, E1000_REGISTER_SIZE);
        for (unsigned int wait = 0; wait < NEXT_DELIVERY_MS && atomic_load(&test->Count) < i; wait++) {
            status = __Sleep(0, 1);
            if (status != OS_EOK) {
                return status;
            }
        }
        if (atomic_load(&test->Count) != i) {
            ERROR("EDU next user: count=%u expected=%u", atomic_load(&test->Count), i);
            return OS_ETIMEOUT;
        }
        if (test->Interrupt.Flags & INTERRUPT_ONESHOT) {
            status = DeviceInterruptAcknowledge(&test->Interrupt);
            if (status != OS_EOK) {
                ERROR("EDU next user: acknowledge %u failed: %u", i, status);
                return status;
            }
        }
    }
    return OS_EOK;
}

// Reserves the line with the given flags, checks its interrupts and gives it
// back. The caller has turned the interrupts of the card off. After a failure
// the reservation stays for __Cleanup.
static oserr_t
__CheckLine(
    _In_ struct __NextTest* test,
    _In_ unsigned int       flags)
{
    DeviceIo_t* registers = &test->Device->IoSpaces[0];
    oserr_t     status;

    DeviceInterruptInitialize(&test->Interrupt, &test->Device->Base);
    test->Interrupt.Flags = flags;
    status = __ReserveLine(test);
    if (status != OS_EOK) {
        return status;
    }
    WARNING("EDU next user: reserved line=%i flags=0x%x", test->Interrupt.Line.Line, flags);

    status = __SetupInterrupt(test);
    if (status != OS_EOK) {
        return status;
    }
    status = __RaiseInterrupts(test);
    if (status != OS_EOK) {
        return status;
    }
    WARNING("EDU next user: line=%i flags=0x%x deliveries=%u", test->Interrupt.Line.Line, flags,
            atomic_load(&test->Count));

    DeviceIoWrite(registers, E1000_REGISTER_IMC, UINT32_MAX, E1000_REGISTER_SIZE);
    status = DeviceInterruptDestroy(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU next user: releasing the interrupt failed: %u", status);
    }
    return status;
}

static oserr_t
__Run(
    _In_ struct __NextTest* test)
{
    struct OSIOCtlBusControl control = {
        .Flags = DEVICEMANAGER_IOCTL_MMIO_ENABLE | DEVICEMANAGER_IOCTL_ENABLE
    };
    DeviceIo_t*              registers = &test->Device->IoSpaces[0];
    oserr_t                  status;

    status = __Sleep(NEXT_START_SECONDS, 0);
    if (status != OS_EOK) {
        return status;
    }

    // No cause is left over from the firmware, and none may raise the pin
    // until a handler is bound.
    status = OSDeviceIOCtl(test->Device->Base.Id, OSIOCTLREQUEST_BUS_CONTROL, &control, sizeof(control));
    if (status != OS_EOK) {
        ERROR("EDU next user: enabling the device failed: %u", status);
        return status;
    }
    status = DeviceIoAcquire(registers);
    if (status != OS_EOK) {
        ERROR("EDU next user: mapping the registers failed: %u", status);
        return status;
    }
    test->Acquired = true;
    DeviceIoWrite(registers, E1000_REGISTER_IMC, UINT32_MAX, E1000_REGISTER_SIZE);
    (void)DeviceIoRead(registers, E1000_REGISTER_ICR, E1000_REGISTER_SIZE);

    status = __CheckLine(test, INTERRUPT_ONESHOT);
    if (status != OS_EOK) {
        return status;
    }
    return __CheckLine(test, 0);
}

// Gives back what the test holds, the interrupt first, as its handler uses the
// rest. Stops at the first failure and keeps what is left.
static oserr_t
__Cleanup(
    _In_ struct __NextTest* test)
{
    DeviceIo_t* registers = &test->Device->IoSpaces[0];
    oserr_t     status;

    if (test->Acquired) {
        DeviceIoWrite(registers, E1000_REGISTER_IMC, UINT32_MAX, E1000_REGISTER_SIZE);
    }
    status = DeviceInterruptDestroy(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU next user: releasing the interrupt failed: %u", status);
        return status;
    }
    if (test->Acquired) {
        status = DeviceIoRelease(registers);
        if (status != OS_EOK) {
            ERROR("EDU next user: releasing the registers failed: %u", status);
            return status;
        }
        test->Acquired = false;
    }
    return OS_EOK;
}

static void
__FreeTest(void)
{
    DeviceIdentification_t* id = &g_test->Device->Base.Identification;

    free(id->Description);
    free(id->Manufacturer);
    free(id->Product);
    free(id->Revision);
    free(id->Serial);
    free(g_test->Device);
    free(g_test);
    g_test = NULL;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* device)
{
    oserr_t status;
    oserr_t cleanup;

    (void)message;
    if (g_test != NULL) {
        return;
    }
    g_test = calloc(1, sizeof(*g_test));
    if (g_test == NULL) {
        ERROR("EDU next user self-test: FAILED allocating test state");
        return;
    }
    g_test->Device = (BusDevice_t*)from_sys_device(device);
    if (g_test->Device == NULL) {
        ERROR("EDU next user self-test: FAILED decoding device");
        free(g_test);
        g_test = NULL;
        return;
    }
    atomic_init(&g_test->Count, 0);
    DeviceInterruptInitialize(&g_test->Interrupt, &g_test->Device->Base);
    WARNING("EDU next user self-test: starting");
    status = __Run(g_test);
    cleanup = __Cleanup(g_test);
    if (status == OS_EOK && cleanup == OS_EOK) {
        WARNING("EDU next user self-test: PASS");
    } else {
        ERROR("EDU next user self-test: FAILED status=%u cleanup=%u", status, cleanup);
    }
    if (cleanup == OS_EOK) {
        __FreeTest();
    }
}

oserr_t
OnLoad(void)
{
    if (gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol)) {
        ERROR("OnLoad: registering the driver protocol failed");
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

void
OnUnload(void)
{
}

void
ctt_driver_get_device_protocols_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           device)
{
    (void)message;
    (void)device;
}

oserr_t
OnDeviceRemove(
    _In_ uuid_t                  deviceId,
    _In_ enum DeviceRemoveReason reason)
{
    // The devices of this driver are not removed while the system runs.
    (void)deviceId;
    (void)reason;
    return OS_ENOTSUPPORTED;
}

oserr_t
OnEvent(
    _In_ struct ioset_event* event)
{
    (void)event;
    return OS_ENOTSUPPORTED;
}

void
ctt_driver_ioctl_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           device,
    _In_ const unsigned int     request,
    _In_ const uint8_t*         data,
    _In_ const uint32_t         length)
{
    (void)device;
    (void)request;
    (void)data;
    (void)length;
    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}
