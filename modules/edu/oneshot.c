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
 * QEMU EDU one-shot interrupt test driver, built instead of main.c with
 * VALI_EDU_ONESHOT. Binds QEMU's 1234:11e8 device and checks the one-shot
 * interrupt line (docs/interrupt-oneshot-design.md, stage 2) on its PCI INTx
 * pin. EDU keeps the pin raised until its interrupt status is cleared, so a
 * line that the kernel did not keep masked would interrupt without end.
 * With VALI_EDU_END_WITH_INTERRUPTS it ends its process while the line is held.
 * testing/interrupt_qemu_test.py --oneshot reads the lines that it logs.
 * Register definitions: https://www.qemu.org/docs/master/specs/edu.html
 */
#include <ctt_driver_service_server.h>
#include <ddk/convert/device.h>
#include <ddk/devices/bus.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/interrupts/pci.h>
#include <os/syslog.h>
#include <errno.h>
#include <event.h>
#include <io.h>
#include <ioctl.h>
#include <os/device.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <threads.h>
#include <time.h>

// EDU registers in BAR0, 32 bits wide. A write to RAISE sets the written bits
// of the interrupt status, and a write to ACK clears them. The INTx pin is
// raised while the status is not zero.
#define EDU_REGISTER_STATUS 0x24
#define EDU_REGISTER_RAISE  0x60
#define EDU_REGISTER_ACK    0x64
#define EDU_REGISTER_SIZE   4

// The one status bit that the test raises.
#define EDU_CAUSE 0x1

// How long to look for a delivery that must not come, how many 1 ms sleeps to
// wait for one that must come, and how many causes the repeated step raises.
#define EDU_IDLE_MS       100
#define EDU_DELIVERY_MS   2000
#define EDU_REPEAT_CAUSES 64

extern gracht_server_t* __crt_get_module_server(void);
struct ioset_event;

/**
 * @brief What the fast handler shares with the test.
 * Deliveries counts every call of the handler, also one that finds no cause.
 * Failures counts the event signals that failed.
 */
struct __EduShared {
    _Atomic(unsigned int) Deliveries;
    _Atomic(unsigned int) Failures;
};

/** @brief The EDU device, its interrupt and the event that the kernel signals. */
struct __EduTest {
    BusDevice_t*       Device;
    DeviceInterrupt_t  Interrupt;
    struct __EduShared Shared;
    int                EventDescriptor;
    bool               Acquired;
};

// If cleanup fails, keep resources alive for any fast handler still mapped.
// The self-test reports the failure.
static struct __EduTest* g_test;

// Counts the delivery and wakes the test. It leaves the cause set on the
// device on purpose, so only the kernel's mask keeps the line quiet.
DDK_IRQ_HANDLER
static irqstatus_t
__Interrupt(
    _In_ InterruptFunctionTable_t* functions,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;
    struct __EduShared*       shared = (struct __EduShared*)INTERRUPT_RESOURCE(resources, 0);
    DeviceIo_t*               registers = INTERRUPT_IOSPACE(resources, 0);
    oserr_t                   status;

    atomic_fetch_add(&shared->Deliveries, 1);
    if (functions->ReadIoSpace(registers, EDU_REGISTER_STATUS, EDU_REGISTER_SIZE) == 0) {
        return IRQSTATUS_NOT_HANDLED;
    }

    // OS_EINCOMPLETE and OS_EOK both mean that the event is signalled.
    status = functions->EventSignal(resources->HandleResource);
    if (status != OS_EOK && status != OS_EINCOMPLETE) {
        atomic_fetch_add(&shared->Failures, 1);
    }
    return IRQSTATUS_HANDLED;
}

static oserr_t
__SleepMs(
    _In_ unsigned int milliseconds)
{
    struct timespec duration = { .tv_sec = 0, .tv_nsec = milliseconds * 1000000L };
    int             status;

    status = thrd_sleep(&duration, NULL);
    if (status != 0) {
        ERROR("EDU one-shot: sleeping %u ms failed: %i", milliseconds, status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static uint32_t
__ReadStatus(
    _In_ struct __EduTest* test)
{
    return (uint32_t)DeviceIoRead(&test->Device->IoSpaces[0], EDU_REGISTER_STATUS, EDU_REGISTER_SIZE);
}

static void
__RaiseCause(
    _In_ struct __EduTest* test)
{
    DeviceIoWrite(&test->Device->IoSpaces[0], EDU_REGISTER_RAISE, EDU_CAUSE, EDU_REGISTER_SIZE);
}

static void
__ClearCause(
    _In_ struct __EduTest* test)
{
    DeviceIoWrite(&test->Device->IoSpaces[0], EDU_REGISTER_ACK, EDU_CAUSE, EDU_REGISTER_SIZE);
}

static oserr_t
__OpenEvent(
    _InOut_ struct __EduTest* test)
{
    int nonBlocking = 1;

    test->EventDescriptor = eventd(0, EVT_RESET_EVENT);
    if (test->EventDescriptor < 0) {
        ERROR("EDU one-shot: creating the event failed: %i", errno);
        return OS_EUNKNOWN;
    }

    // The test looks for signals that must not come, so a read may not block.
    if (ioctl(test->EventDescriptor, FIONBIO, &nonBlocking)) {
        ERROR("EDU one-shot: making the event non-blocking failed: %i", errno);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Reads the event if it is signalled, which also resets it.
static oserr_t
__TakeEvent(
    _In_  struct __EduTest* test,
    _Out_ bool*             signalledOut)
{
    unsigned int value;
    int          raised = 0;

    *signalledOut = false;
    if (ioctl(test->EventDescriptor, FIONREAD, &raised)) {
        ERROR("EDU one-shot: querying the event failed: %i", errno);
        return OS_EUNKNOWN;
    }
    if (raised <= 0) {
        return OS_EOK;
    }

    if (read(test->EventDescriptor, &value, sizeof(value)) != sizeof(value)) {
        ERROR("EDU one-shot: reading the event failed: %i", errno);
        return OS_EUNKNOWN;
    }
    *signalledOut = true;
    return OS_EOK;
}

static oserr_t
__WaitEvent(
    _In_ struct __EduTest* test,
    _In_ const char*       step)
{
    bool    signalled;
    oserr_t status;

    for (unsigned int i = 0; i < EDU_DELIVERY_MS; i++) {
        status = __TakeEvent(test, &signalled);
        if (status != OS_EOK) {
            return status;
        }
        if (signalled) {
            return OS_EOK;
        }

        status = __SleepMs(1);
        if (status != OS_EOK) {
            return status;
        }
    }
    ERROR("EDU one-shot %s: no event: deliveries=%u status=0x%x", step,
          atomic_load(&test->Shared.Deliveries), __ReadStatus(test));
    return OS_ETIMEOUT;
}

// Waits EDU_IDLE_MS and checks that nothing was signalled meanwhile, that the
// fast handler has run exactly deliveries times and that the device status is
// what the step expects.
static oserr_t
__ExpectIdle(
    _In_ struct __EduTest* test,
    _In_ const char*       step,
    _In_ unsigned int      deliveries,
    _In_ uint32_t          deviceStatus)
{
    unsigned int count;
    unsigned int failures;
    uint32_t     current;
    bool         signalled;
    oserr_t      status;

    status = __SleepMs(EDU_IDLE_MS);
    if (status != OS_EOK) {
        return status;
    }
    status = __TakeEvent(test, &signalled);
    if (status != OS_EOK) {
        return status;
    }

    count = atomic_load(&test->Shared.Deliveries);
    failures = atomic_load(&test->Shared.Failures);
    current = __ReadStatus(test);
    if (signalled || count != deliveries || failures != 0 || current != deviceStatus) {
        ERROR("EDU one-shot %s: event=%i deliveries=%u expected=%u, status=0x%x expected=0x%x, "
              "failed signals=%u", step, signalled, count, deliveries, current, deviceStatus, failures);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static oserr_t
__Acknowledge(
    _In_ struct __EduTest* test,
    _In_ const char*       step)
{
    oserr_t status;

    status = DeviceInterruptAcknowledge(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU one-shot %s: the acknowledge failed: %u", step, status);
    }
    return status;
}

// Raises one cause and checks that it is delivered once and then held: the
// device still asks for service, and nothing more arrives.
static oserr_t
__RaiseAndHold(
    _In_ struct __EduTest* test,
    _In_ const char*       step,
    _In_ unsigned int      deliveries)
{
    oserr_t status;

    __RaiseCause(test);
    status = __WaitEvent(test, step);
    if (status != OS_EOK) {
        return status;
    }
    return __ExpectIdle(test, step, deliveries, EDU_CAUSE);
}

// Silences the device, ends the hold and checks that nothing more arrives.
static oserr_t
__ServeAndRelease(
    _In_ struct __EduTest* test,
    _In_ const char*       step,
    _In_ unsigned int      deliveries)
{
    oserr_t status;

    __ClearCause(test);
    status = __Acknowledge(test, step);
    if (status != OS_EOK) {
        return status;
    }
    return __ExpectIdle(test, step, deliveries, 0);
}

// Reserves the INTx line as a one-shot line and enables it. The kernel refuses
// the flag for messages, so INTx is the only mode that is asked for. Without a
// fast handler of its own the driver leaves the vector's handler empty, and
// the kernel runs its default handler, which needs an exclusive line.
static oserr_t
__SetupInterrupt(
    _In_ struct __EduTest* test,
    _In_ bool              defaultHandler)
{
    DeviceInterrupt_t* interrupt = &test->Interrupt;
    uint32_t           count = 0;
    oserr_t            status;

    DeviceInterruptInitialize(interrupt, &test->Device->Base);
    interrupt->Flags = INTERRUPT_ONESHOT | (defaultHandler ? INTERRUPT_EXCLUSIVE : 0);
    status = DeviceInterruptAllocatePci(interrupt, 1, 1, INTERRUPT_STRATEGY_INTx, &count);
    if (status != OS_EOK) {
        ERROR("EDU one-shot: reserving line %i, trigger flags 0x%x, as one-shot failed: %u",
              interrupt->Line.Line, interrupt->Line.AcpiConform, status);
        return status;
    }

    status = DeviceInterruptSetDescriptor(interrupt, 0, test->EventDescriptor);
    if (status != OS_EOK) {
        ERROR("EDU one-shot: setting the event failed: %u", status);
        return status;
    }

    if (!defaultHandler) {
        status = DeviceInterruptSetHandler(interrupt, 0, __Interrupt);
        if (status != OS_EOK) {
            ERROR("EDU one-shot: setting the handler failed: %u", status);
            return status;
        }
        status = DeviceInterruptAddIoResource(interrupt, 0, &test->Device->IoSpaces[0]);
        if (status != OS_EOK) {
            ERROR("EDU one-shot: adding the registers failed: %u", status);
            return status;
        }
        status = DeviceInterruptAddMemoryResource(interrupt, 0, (uintptr_t)&test->Shared,
                                                  sizeof(test->Shared), 0);
        if (status != OS_EOK) {
            ERROR("EDU one-shot: adding the counters failed: %u", status);
            return status;
        }
    }

    status = DeviceInterruptEnable(interrupt);
    if (status != OS_EOK) {
        ERROR("EDU one-shot: enabling the interrupt failed: %u", status);
        return status;
    }
    WARNING("EDU one-shot reserved: line=%i pin=%i flags=0x%x handler=%s", interrupt->Line.Line,
            interrupt->Line.Pin, interrupt->Line.AcpiConform, defaultHandler ? "default" : "driver");
    return OS_EOK;
}

// Steps 1 to 5 of the design, with the fast handler of this driver.
static oserr_t
__RunDriverHandler(
    _In_ struct __EduTest* test)
{
    unsigned int before;
    unsigned int i;
    oserr_t      status;

    // Step 1: one cause that nobody clears is delivered once.
    status = __RaiseAndHold(test, "step 1", 1);
    if (status != OS_EOK) {
        return status;
    }
    WARNING("EDU one-shot step 1: deliveries=%u status=0x%x while held",
            atomic_load(&test->Shared.Deliveries), __ReadStatus(test));

    // Step 2: clearing the cause and then ending the hold delivers nothing.
    status = __ServeAndRelease(test, "step 2", 1);
    if (status != OS_EOK) {
        return status;
    }
    WARNING("EDU one-shot step 2: deliveries=%u status=0x%x after the acknowledge",
            atomic_load(&test->Shared.Deliveries), __ReadStatus(test));

    // Step 3: the same again and again, one delivery for each cause.
    before = atomic_load(&test->Shared.Deliveries);
    for (i = 0; i < EDU_REPEAT_CAUSES; i++) {
        status = __RaiseAndHold(test, "step 3", before + i + 1);
        if (status != OS_EOK) {
            return status;
        }
        status = __ServeAndRelease(test, "step 3", before + i + 1);
        if (status != OS_EOK) {
            return status;
        }
    }
    WARNING("EDU one-shot step 3: causes=%u deliveries=%u", i,
            atomic_load(&test->Shared.Deliveries) - before);

    // Step 4: ending the hold while the cause is still set gives one more
    // delivery, which is held as well.
    before = atomic_load(&test->Shared.Deliveries);
    status = __RaiseAndHold(test, "step 4", before + 1);
    if (status != OS_EOK) {
        return status;
    }
    status = __Acknowledge(test, "step 4");
    if (status != OS_EOK) {
        return status;
    }
    status = __WaitEvent(test, "step 4");
    if (status != OS_EOK) {
        return status;
    }
    status = __ExpectIdle(test, "step 4", before + 2, EDU_CAUSE);
    if (status != OS_EOK) {
        return status;
    }
    status = __ServeAndRelease(test, "step 4", before + 2);
    if (status != OS_EOK) {
        return status;
    }
    WARNING("EDU one-shot step 4: causes=1 deliveries=%u with an early acknowledge",
            atomic_load(&test->Shared.Deliveries) - before);

    // Step 5: an acknowledge with nothing held succeeds and changes nothing.
    before = atomic_load(&test->Shared.Deliveries);
    status = __Acknowledge(test, "step 5");
    if (status != OS_EOK) {
        return status;
    }
    status = __ExpectIdle(test, "step 5", before, 0);
    if (status != OS_EOK) {
        return status;
    }
    WARNING("EDU one-shot step 5: answer=%u deliveries=%u with nothing held", status,
            atomic_load(&test->Shared.Deliveries) - before);
    return OS_EOK;
}

// Step 6 of the design, with the default handler of the kernel. The fast
// handler of this driver is not bound, so its count must stay as it is, and
// the event is the only sign of a delivery. __RaiseAndHold fails when the
// event is signalled again while the line is held.
static oserr_t
__RunDefaultHandler(
    _In_ struct __EduTest* test)
{
    unsigned int before = atomic_load(&test->Shared.Deliveries);
    unsigned int events;
    oserr_t      status;

    for (events = 0; events < 2; events++) {
        status = __RaiseAndHold(test, "step 6", before);
        if (status != OS_EOK) {
            return status;
        }
        status = __ServeAndRelease(test, "step 6", before);
        if (status != OS_EOK) {
            return status;
        }
    }
    WARNING("EDU one-shot step 6: causes=2 events=%u with the default handler", events);
    return OS_EOK;
}

#if defined(EDU_END_WITH_INTERRUPTS)
// The last step for testing/interrupt_qemu_test.py --end-with-interrupts. It
// raises one more cause and ends the process with _Exit, which runs no cleanup,
// while the line is held and the device still raises it. The kernel must end
// the hold and release the group itself (InterruptReleaseProcess). Returns
// only on failure.
static oserr_t
__EndWhileHeld(
    _In_ struct __EduTest* test)
{
    oserr_t status;

    status = __RaiseAndHold(test, "end with interrupts", atomic_load(&test->Shared.Deliveries));
    if (status != OS_EOK) {
        return status;
    }
    WARNING("EDU one-shot end with interrupts: ending the driver with line=%i held, status=0x%x",
            test->Interrupt.Line.Line, __ReadStatus(test));
    _Exit(0);
}
#endif

static oserr_t
__Run(
    _In_ struct __EduTest* test)
{
    struct OSIOCtlBusControl control = {
        .Flags = DEVICEMANAGER_IOCTL_MMIO_ENABLE | DEVICEMANAGER_IOCTL_ENABLE
    };
    oserr_t                  status;

    // Memory decoding and the INTx pin on. No DMA and no message is used.
    status = OSDeviceIOCtl(test->Device->Base.Id, OSIOCTLREQUEST_BUS_CONTROL, &control, sizeof(control));
    if (status != OS_EOK) {
        ERROR("EDU one-shot: enabling the device failed: %u", status);
        return status;
    }
    status = DeviceIoAcquire(&test->Device->IoSpaces[0]);
    if (status != OS_EOK) {
        ERROR("EDU one-shot: mapping the registers failed: %u", status);
        return status;
    }
    test->Acquired = true;

    status = __OpenEvent(test);
    if (status != OS_EOK) {
        return status;
    }
    status = __SetupInterrupt(test, false);
    if (status != OS_EOK) {
        return status;
    }
    status = __RunDriverHandler(test);
    if (status != OS_EOK) {
        return status;
    }

    status = DeviceInterruptDestroy(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU one-shot: releasing the first reservation failed: %u", status);
        return status;
    }
    status = __SetupInterrupt(test, true);
    if (status != OS_EOK) {
        return status;
    }
    return __RunDefaultHandler(test);
}

// Gives back what the test holds, the interrupt first, as its handler uses the
// rest. Stops at the first failure and keeps what is left.
static oserr_t
__Cleanup(
    _In_ struct __EduTest* test)
{
    oserr_t status;

    // Only this test raises EDU interrupts. Clear any cause before teardown.
    if (test->Acquired) {
        __ClearCause(test);
    }
    status = DeviceInterruptDestroy(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU one-shot: releasing the interrupt failed: %u", status);
        return status;
    }
    if (test->EventDescriptor >= 0) {
        if (close(test->EventDescriptor)) {
            ERROR("EDU one-shot: closing the event failed: %i", errno);
            return OS_EUNKNOWN;
        }
        test->EventDescriptor = -1;
    }
    if (test->Acquired) {
        status = DeviceIoRelease(&test->Device->IoSpaces[0]);
        if (status != OS_EOK) {
            ERROR("EDU one-shot: releasing the registers failed: %u", status);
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
        ERROR("EDU one-shot self-test: FAILED allocating test state");
        return;
    }
    g_test->Device = (BusDevice_t*)from_sys_device(device);
    if (g_test->Device == NULL) {
        ERROR("EDU one-shot self-test: FAILED decoding device");
        free(g_test);
        g_test = NULL;
        return;
    }
    g_test->EventDescriptor = -1;
    atomic_init(&g_test->Shared.Deliveries, 0);
    atomic_init(&g_test->Shared.Failures, 0);
    WARNING("EDU one-shot self-test: starting");
    status = __Run(g_test);
#if defined(EDU_END_WITH_INTERRUPTS)
    // The runner waits for the PASS line before it looks for the kernel's
    // cleanup of this process.
    if (status == OS_EOK) {
        WARNING("EDU one-shot self-test: PASS");
        status = __EndWhileHeld(g_test);
    }
#endif
    cleanup = __Cleanup(g_test);
    if (status == OS_EOK && cleanup == OS_EOK) {
        WARNING("EDU one-shot self-test: PASS");
    } else {
        ERROR("EDU one-shot self-test: FAILED status=%u cleanup=%u", status, cleanup);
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
