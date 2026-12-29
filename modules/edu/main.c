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
 * QEMU EDU MSI test driver, built only with VALI_EDU_SELFTEST.
 * Binds QEMU's 1234:11e8 device and sends PCI messages through the normal
 * deviced/libddk path. With VALI_EDU_END_WITH_INTERRUPTS it ends its process
 * at the end with an enabled interrupt (see __EndWithInterrupts).
 * Register definitions: https://www.qemu.org/docs/master/specs/edu.html
 */
#include <ddk/interrupts/pci.h>
#include <ddk/devices/bus.h>
#include <ddk/convert.h>
#include <ddk/dma.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/utils.h>
#include <os/device.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <threads.h>
#include <time.h>
#include <ctt_driver_service_server.h>
// The two ITS claims turn off only the kernel side of an interrupt. They read
// the kernel handle of the allocation through libddk's own private structure,
// so a change to it breaks this build instead of the test.
#include <internal/_syscalls.h>
#include "../../../librt/libddk/system/interrupts/private.h"

// Offset of the MSI capability in EDU's configuration space, the first
// register after the 64-byte standard header.
#define EDU_MSI_CAPABILITY 0x40
// The message control register of the MSI capability, and its enable bit.
#define EDU_MSI_CONTROL        0x02
#define EDU_MSI_CONTROL_ENABLE 0x0001
// BAR0 register that raises the interrupt: the written bits are added to the
// interrupt status (0x24), and one message is sent while MSI is enabled.
#define EDU_REGISTER_RAISE 0x60
// BAR0 register that clears the written bits of the interrupt status.
#define EDU_REGISTER_ACK 0x64
// The claim steps wait up to this many 1 ms sleeps for a message to arrive,
// and sleep this many before they decide that none arrived.
#define EDU_CLAIM_DELIVERY_MS 2000
#define EDU_CLAIM_IDLE_MS     200
// The line testing/interrupt_qemu_test.py waits for once every check passed.
#define EDU_SELFTEST_PASS "EDU MSI self-test: PASS (192 messages, 3 reservations, 6 enable/disable cycles)"
// EDU's DMA engine in BAR0. A transfer copies EDU_DMA_LENGTH bytes between
// memory and the device's own buffer at EDU_DMA_BUFFER. With
// EDU_DMA_COMMAND_IRQ set, QEMU raises the interrupt 100 ms after the start
// command, when the transfer is done. The registers are 64 bits wide.
#define EDU_REGISTER_DMA_SOURCE      0x80
#define EDU_REGISTER_DMA_DESTINATION 0x88
#define EDU_REGISTER_DMA_COUNT       0x90
#define EDU_REGISTER_DMA_COMMAND     0x98
#define EDU_DMA_COMMAND_START        0x1
#define EDU_DMA_COMMAND_IRQ          0x4
#define EDU_DMA_BUFFER               0x40000
#define EDU_DMA_LENGTH               8

extern gracht_server_t *__crt_get_module_server(void);
struct ioset_event;

struct EduTest {
    BusDevice_t *Device;
    DeviceInterrupt_t Interrupt;
    _Atomic(unsigned int) Count;
    int Acquired;
    // DMA binding, which deviced requires before it turns on bus mastering.
    struct DMAContext *Dma;
};

// If cleanup fails, keep resources alive for any fast handler still mapped.
// The self-test reports the failure.
static struct EduTest *g_test;

DDK_IRQ_HANDLER
static irqstatus_t
__Interrupt(InterruptFunctionTable_t *functions, void *context)
{
    InterruptResourceTable_t *resources = context;
    _Atomic(unsigned int) *count = (_Atomic(unsigned int) *)INTERRUPT_RESOURCE(resources, 0);
    DeviceIo_t *io = INTERRUPT_IOSPACE(resources, 0);
    uint32_t pending = (uint32_t)functions->ReadIoSpace(io, 0x24, 4);
    if (!pending) {
        return IRQSTATUS_NOT_HANDLED;
    }
    functions->WriteIoSpace(io, 0x64, pending, 4);
    atomic_fetch_add(count, 1);
    return IRQSTATUS_HANDLED;
}

static void
__Sleep(void)
{
    struct timespec duration = {.tv_sec = 0, .tv_nsec = 1000000};
    thrd_sleep(&duration, NULL);
}

// Length of the sleep that __SleepProbe measures. On AMD64 with -smp 1 the
// driver starts shortly before the kernel sets the wall clock from the RTC.
// That sync waits for the next RTC second, so it comes up to one second
// later, and this sleep must be longer than that to run across it.
#define EDU_SLEEP_PROBE_MS 1500

static uint64_t
__TimespecToMs(const struct timespec *time)
{
    return (uint64_t)time->tv_sec * 1000U + (uint64_t)time->tv_nsec / 1000000U;
}

// Sleep once with thrd_sleep and print how long the sleep took on the
// monotonic clock, the clock of the kernel log. testing/interrupt_qemu_test.py
// --sleep-probe checks that the sleep took its full length and that the
// kernel's wall clock sync happened during it.
static void
__SleepProbe(void)
{
    struct timespec duration = {.tv_sec = EDU_SLEEP_PROBE_MS / 1000,
                                .tv_nsec = (EDU_SLEEP_PROBE_MS % 1000) * 1000000L};
    struct timespec start;
    struct timespec end;
    int status;

    if (timespec_get(&start, TIME_MONOTONIC) != TIME_MONOTONIC) {
        ERROR("EDU sleep probe: reading the monotonic clock before the sleep failed");
        return;
    }
    status = thrd_sleep(&duration, NULL);
    if (timespec_get(&end, TIME_MONOTONIC) != TIME_MONOTONIC) {
        ERROR("EDU sleep probe: reading the monotonic clock after the sleep failed");
        return;
    }
    WARNING("EDU sleep probe: asked %u ms, start %llu ms, end %llu ms, status %i",
            EDU_SLEEP_PROBE_MS, (unsigned long long)__TimespecToMs(&start),
            (unsigned long long)__TimespecToMs(&end), status);
}

static oserr_t
__Raise(struct EduTest *test)
{
    unsigned before = atomic_load(&test->Count);
    DeviceIoWrite(&test->Device->IoSpaces[0], 0x60, 1, 4);
    for (unsigned i = 0; i < 2000; i++) {
        if (atomic_load(&test->Count) == before + 1) {
            return OS_EOK;
        }
        __Sleep();
    }
    ERROR("EDU MSI timeout: pending=%x identification=%x",
          (unsigned)DeviceIoRead(&test->Device->IoSpaces[0], 0x24, 4),
          (unsigned)DeviceIoRead(&test->Device->IoSpaces[0], 0, 4));
    return OS_ETIMEOUT;
}

// Give vector 0 the counting handler, BAR0 for its status reads and the
// count it increments.
static oserr_t
__SetTestHandler(struct EduTest *test)
{
    oserr_t status;

    status = DeviceInterruptSetHandler(&test->Interrupt, 0, __Interrupt);
    if (status != OS_EOK) {
        return status;
    }
    status = DeviceInterruptAddIoResource(&test->Interrupt, 0, &test->Device->IoSpaces[0]);
    if (status != OS_EOK) {
        return status;
    }
    return DeviceInterruptAddMemoryResource(&test->Interrupt, 0, (uintptr_t)&test->Count,
                                            sizeof(test->Count), 0);
}

#if defined(__aarch64__)
// Wait until the handler count reaches target, at most EDU_CLAIM_DELIVERY_MS.
// Returns the count.
static unsigned
__WaitCount(struct EduTest *test, unsigned target)
{
    for (unsigned i = 0; i < EDU_CLAIM_DELIVERY_MS && atomic_load(&test->Count) < target; i++) {
        __Sleep();
    }
    return atomic_load(&test->Count);
}

// Sleep for EDU_CLAIM_IDLE_MS and return the handler count. A step that
// expects no interrupt compares it with the count from before.
static unsigned
__IdleCount(struct EduTest *test)
{
    for (unsigned i = 0; i < EDU_CLAIM_IDLE_MS; i++) {
        __Sleep();
    }
    return atomic_load(&test->Count);
}

// The device side of the interrupt is the MSI enable bit that deviced sets
// on the bus enable request. The claims need it set while the kernel side is
// off, so each step that relies on it checks it.
static oserr_t
__CheckDeviceSideOn(struct EduTest *test, const char *claim, const char *step)
{
    size_t control = 0;
    oserr_t status;

    status = DeviceIoctlEx(test->Device->Base.Id, DEVICEMANAGER_IOCTL_EXT_READ,
                           EDU_MSI_CAPABILITY + EDU_MSI_CONTROL, &control, 2);
    if (status != OS_EOK || !(control & EDU_MSI_CONTROL_ENABLE)) {
        ERROR("EDU MSI %s: %s: MSI is not enabled on the device: status=%u control=%x", claim, step,
              status, (unsigned)control);
        return status != OS_EOK ? status : OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Turn off only the kernel side of an enabled interrupt. Syscall_InterruptDisable
// is the call libddk's stop makes: the kernel disables the group and unbinds
// its handler. The bus disable request that DeviceInterruptDisable sends first
// is skipped, so the MSI enable bit stays set and the device still writes to
// the doorbell. Delivery is recorded as Stopped, which is what the kernel now
// holds, so the next DeviceInterruptEnable binds the handler again through
// libddk before it enables the kernel side. Its bus enable request finds MSI
// already enabled.
static oserr_t
__DisableKernelSide(struct EduTest *test, const char *claim)
{
    struct DeviceInterruptState *state = test->Interrupt.State;
    oserr_t status;

    if (state == NULL || state->Delivery != InterruptDeliveryEnabled) {
        ERROR("EDU MSI %s: kernel-side disable: the interrupt is not enabled: delivery=%u", claim,
              state == NULL ? 0U : (unsigned)state->Delivery);
        return OS_EUNKNOWN;
    }
    status = Syscall_InterruptDisable(state->Handle);
    if (status != OS_EOK) {
        ERROR("EDU MSI %s: kernel-side disable of allocation %u failed: %u", claim, state->Handle, status);
        return status;
    }
    state->Delivery = InterruptDeliveryStopped;
    return __CheckDeviceSideOn(test, claim, "kernel-side disable");
}

// Claim 1 of docs/gic-its-lpi-design.md (Stage I4 notes): an LPI raised while
// it is disabled stays pending, and the GIC delivers it after the next enable.
// The interrupt core does not promise that the handler is called for it: the
// group flag is set only after the vectors are enabled, so a pending LPI that
// is taken before that is completed without a call. The stale message may
// therefore reach the handler once or not at all, and a new raise after the
// enable must reach it exactly once. Requires an enabled interrupt with no
// cause pending, and leaves it enabled with no cause pending.
static oserr_t
__ClaimPendingWhileDisabled(struct EduTest *test)
{
    unsigned before;
    unsigned stale;
    unsigned count;
    oserr_t status;

    status = __DisableKernelSide(test, "claim 1");
    if (status != OS_EOK) {
        return status;
    }

    // The write reaches the ITS, which sets the LPI pending. Its property
    // byte is disabled, so the CPU must not see it.
    before = atomic_load(&test->Count);
    DeviceIoWrite(&test->Device->IoSpaces[0], EDU_REGISTER_RAISE, 1, 4);
    count = __IdleCount(test);
    if (count != before) {
        ERROR("EDU MSI claim 1: raise while disabled: an interrupt arrived: count=%u expected=%u", count,
              before);
        return OS_EUNKNOWN;
    }

    // Enabling makes the redistributor read the property byte again (INV),
    // and the pending LPI is delivered. Its handler call is not guaranteed.
    status = DeviceInterruptEnable(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU MSI claim 1: enable after the raise failed: %u count=%u", status,
              atomic_load(&test->Count));
        return status;
    }
    __WaitCount(test, before + 1);
    stale = __IdleCount(test);
    if (stale != before && stale != before + 1) {
        ERROR("EDU MSI claim 1: enable after the raise: count=%u expected=%u or %u", stale, before,
              before + 1);
        return OS_EUNKNOWN;
    }

    // When the stale message did not reach the handler, the cause is still
    // set. A new raise sends one message either way.
    DeviceIoWrite(&test->Device->IoSpaces[0], EDU_REGISTER_RAISE, 1, 4);
    __WaitCount(test, stale + 1);
    count = __IdleCount(test);
    if (count != stale + 1) {
        ERROR("EDU MSI claim 1: raise after the enable: count=%u expected=%u", count, stale + 1);
        return OS_EUNKNOWN;
    }
    WARNING("EDU MSI claim 1: PASS (raised while disabled, not delivered while disabled, the stale message "
            "was %s after enable, one new message delivered)",
            stale == before ? "dropped" : "delivered");
    return OS_EOK;
}

// Reserve the single MSI vector again and give it the counting handler.
static oserr_t
__ReserveForClaims(struct EduTest *test, const char *claim)
{
    uint32_t count = 0;
    oserr_t status;

    DeviceInterruptInitialize(&test->Interrupt, &test->Device->Base);
    status = DeviceInterruptAllocatePci(&test->Interrupt, 1, 1, INTERRUPT_STRATEGY_MSI, &count);
    if (status != OS_EOK || count != 1 ||
        DeviceInterruptGetPciMode(&test->Interrupt) != INTERRUPT_STRATEGY_MSI) {
        ERROR("EDU MSI %s: reserve failed: status=%u count=%u", claim, status, count);
        return status != OS_EOK ? status : OS_EUNKNOWN;
    }
    status = __SetTestHandler(test);
    if (status != OS_EOK) {
        ERROR("EDU MSI %s: setting the handler failed: %u", claim, status);
    }
    return status;
}

// Claim 2 of docs/gic-its-lpi-design.md (Stage I4 notes): after a release,
// nothing of the old event arrives on the LPI when it is given out again.
// The LPI is left pending, the reservation is released (DISCARD) and made
// again. The cause stays set on the device, so a stale delivery that reaches
// the handler is counted. The interrupt core does not promise that a pending
// LPI reaches its handler at enable (see claim 1), so a stale delivery can
// also be completed without a call. The count can show a stale delivery but
// cannot prove that there was none. QEMU's ITS trace does. Requires an
// enabled interrupt with no cause pending, and leaves it enabled.
static oserr_t
__ClaimNothingAfterRelease(struct EduTest *test)
{
    unsigned before;
    unsigned count;
    oserr_t status;

    status = __DisableKernelSide(test, "claim 2");
    if (status != OS_EOK) {
        return status;
    }
    before = atomic_load(&test->Count);
    DeviceIoWrite(&test->Device->IoSpaces[0], EDU_REGISTER_RAISE, 1, 4);
    count = __IdleCount(test);
    if (count != before) {
        ERROR("EDU MSI claim 2: raise while disabled: an interrupt arrived: count=%u expected=%u", count,
              before);
        return OS_EUNKNOWN;
    }

    // Release sends DISCARD, which removes the event and the pending state of
    // its LPI. The next reservation gets the same EventID and LPI, which the
    // runner checks through the kernel's "event mapped" lines.
    status = DeviceInterruptDestroy(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU MSI claim 2: release failed: %u count=%u", status, atomic_load(&test->Count));
        return status;
    }
    status = __ReserveForClaims(test, "claim 2");
    if (status != OS_EOK) {
        return status;
    }
    status = DeviceInterruptEnable(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU MSI claim 2: enable after the new reservation failed: %u count=%u", status,
              atomic_load(&test->Count));
        return status;
    }
    status = __CheckDeviceSideOn(test, "claim 2", "enable after the new reservation");
    if (status != OS_EOK) {
        return status;
    }
    count = __IdleCount(test);
    if (count != before) {
        ERROR("EDU MSI claim 2: enable after the new reservation: the old event arrived: count=%u expected=%u",
              count, before);
        return OS_EUNKNOWN;
    }

    // The cause is still set from before the release. A new raise sends one
    // message, which the handler acknowledges.
    DeviceIoWrite(&test->Device->IoSpaces[0], EDU_REGISTER_RAISE, 1, 4);
    __WaitCount(test, before + 1);
    count = __IdleCount(test);
    if (count != before + 1) {
        ERROR("EDU MSI claim 2: raise after the new reservation: count=%u expected=%u", count, before + 1);
        return OS_EUNKNOWN;
    }
    WARNING("EDU MSI claim 2: PASS (nothing of the released event arrived, one new message delivered)");
    return OS_EOK;
}
#endif

// The two claims of the ITS need a reservation of their own, enabled, with
// no cause pending on the device. On AMD64 they are skipped.
static oserr_t
__RunClaims(struct EduTest *test)
{
#if defined(__aarch64__)
    oserr_t status;
    oserr_t claim;

    status = __ReserveForClaims(test, "claims");
    if (status != OS_EOK) {
        return status;
    }
    status = DeviceInterruptEnable(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU MSI claims: enable failed: %u", status);
        return status;
    }
    // Claim 2 runs even when claim 1 failed, so one run reports both. A failed
    // claim 1 can leave its cause set, so it is cleared first.
    status = __ClaimPendingWhileDisabled(test);
    DeviceIoWrite(&test->Device->IoSpaces[0], EDU_REGISTER_ACK, 1, 4);
    claim = __ClaimNothingAfterRelease(test);
    return status != OS_EOK ? status : claim;
#else
    (void)test;
    WARNING("EDU MSI claims: skipped (the platform controller retires the vector of a released "
            "message and has its own rules for a disabled vector)");
    return OS_EOK;
#endif
}

#if defined(EDU_END_WITH_INTERRUPTS)
// The last step for testing/interrupt_qemu_test.py --end-with-interrupts. It
// reserves the MSI vector again, enables the counting handler and checks that
// one message arrives. Then it starts a DMA transfer whose completion message
// is due 100 ms later, and ends the process with _Exit, which runs no cleanup.
// Nothing is released, so the kernel must release the group itself
// (InterruptReleaseProcess) before it frees the pages of the handler and its
// count. Returns only on failure.
static oserr_t
__EndWithInterrupts(struct EduTest *test)
{
    struct DMARequirements requirements = {
        .Length = EDU_DMA_LENGTH, .Alignment = EDU_DMA_LENGTH, .Contiguous = true};
    struct DMABuffer *buffer = NULL;
    const struct DMASegment *segments;
    DeviceIo_t *registers = &test->Device->IoSpaces[0];
    uint32_t segmentCount = 0;
    uint32_t count = 0;
    oserr_t status;

    // On AArch64 the claims leave their reservation enabled. Release it, so
    // the process ends with exactly one group.
    status = DeviceInterruptDestroy(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU MSI end with interrupts: releasing the earlier reservation failed: %u", status);
        return status;
    }
    DeviceInterruptInitialize(&test->Interrupt, &test->Device->Base);
    status = DeviceInterruptAllocatePci(&test->Interrupt, 1, 1, INTERRUPT_STRATEGY_MSI, &count);
    if (status != OS_EOK || count != 1) {
        ERROR("EDU MSI end with interrupts: reserve failed: status=%u count=%u", status, count);
        return status != OS_EOK ? status : OS_EUNKNOWN;
    }
    status = __SetTestHandler(test);
    if (status != OS_EOK) {
        ERROR("EDU MSI end with interrupts: setting the handler failed: %u", status);
        return status;
    }
    status = DeviceInterruptEnable(&test->Interrupt);
    if (status != OS_EOK) {
        ERROR("EDU MSI end with interrupts: enable failed: %u", status);
        return status;
    }
    status = __Raise(test);
    if (status != OS_EOK) {
        return status;
    }

    status = DMAAllocate(test->Dma, &requirements, &buffer);
    if (status != OS_EOK) {
        ERROR("EDU MSI end with interrupts: DMA allocation failed: %u", status);
        return status;
    }
    segments = DMABufferSegments(buffer, &segmentCount);
    if (segments == NULL || segmentCount == 0) {
        ERROR("EDU MSI end with interrupts: the DMA buffer has no device address");
        return OS_EUNKNOWN;
    }
    DeviceIoWrite(registers, EDU_REGISTER_DMA_SOURCE, (size_t)segments[0].Address, 8);
    DeviceIoWrite(registers, EDU_REGISTER_DMA_DESTINATION, EDU_DMA_BUFFER, 8);
    DeviceIoWrite(registers, EDU_REGISTER_DMA_COUNT, EDU_DMA_LENGTH, 8);
    WARNING("EDU MSI end with interrupts: ending the driver with allocation %u bound and enabled, "
            "%u messages handled, one DMA message due in 100 ms",
            test->Interrupt.State->Handle, atomic_load(&test->Count));
    DeviceIoWrite(registers, EDU_REGISTER_DMA_COMMAND, EDU_DMA_COMMAND_START | EDU_DMA_COMMAND_IRQ, 8);
    _Exit(0);
}
#endif

static oserr_t
__Run(struct EduTest *test)
{
    struct OSIOCtlBusControl control = {
        // MSI writes need bus mastering. Keep INTx disabled during setup.
        .Flags = DEVICEMANAGER_IOCTL_MMIO_ENABLE | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE};
    uint32_t count;
    size_t command;
    oserr_t status;
    // A message is a write by the device, so it needs bus mastering, and
    // deviced only turns that on for a driver that holds a DMA binding
    // (DmDmaCheckControlLocked). The test does no DMA of its own.
    status = DMAOpen(test->Device->Base.Id, UINT64_MAX, &test->Dma);
    if (status != OS_EOK) {
        ERROR("EDU MSI DMA binding failed: %u", status);
        return status;
    }
    status =
        OSDeviceIOCtl(test->Device->Base.Id, OSIOCTLREQUEST_BUS_CONTROL, &control, sizeof(control));
    if (status != OS_EOK) {
        return status;
    }
    status = DeviceIoAcquire(&test->Device->IoSpaces[0]);
    if (status != OS_EOK) {
        return status;
    }
    test->Acquired = 1;
    for (unsigned cycle = 0; cycle < 3; cycle++) {
        // Start with INTx enabled so the saved state differs from the later
        // bus-disable request. No interrupt cause is pending at this point.
        control.Flags |= DEVICEMANAGER_IOCTL_ENABLE;
        status = OSDeviceIOCtl(
            test->Device->Base.Id,
            OSIOCTLREQUEST_BUS_CONTROL,
            &control,
            sizeof(control)
        );
        if (status != OS_EOK) {
            return status;
        }
        DeviceInterruptInitialize(&test->Interrupt, &test->Device->Base);
        status = DeviceInterruptAllocatePci(&test->Interrupt, 1, 1, INTERRUPT_STRATEGY_MSI, &count);
        if (status != OS_EOK) {
            return status;
        }
        if (count != 1 || DeviceInterruptGetPciMode(&test->Interrupt) != INTERRUPT_STRATEGY_MSI) {
            return OS_EUNKNOWN;
        }
        // Ordinary bus activation must not undo the reservation's INTx mask.
        control.Flags |= DEVICEMANAGER_IOCTL_ENABLE;
        status = OSDeviceIOCtl(test->Device->Base.Id, OSIOCTLREQUEST_BUS_CONTROL, &control,
                               sizeof(control));
        if (status != OS_EOK) {
            return status;
        }
        command = 0;
        status =
            DeviceIoctlEx(test->Device->Base.Id, DEVICEMANAGER_IOCTL_EXT_READ, 4, &command, 2);
        if (status != OS_EOK || !(command & 0x400)) {
            return OS_EUNKNOWN;
        }
        // A raw write during reservation must be rejected without touching MSI.
        // The write goes past the standard header (EDU_MSI_CAPABILITY), as
        // deviced refuses any raw write into the header with OS_EPERMISSIONS.
        if (DeviceIoctlEx(test->Device->Base.Id, DEVICEMANAGER_IOCTL_EXT_WRITE, EDU_MSI_CAPABILITY,
                          &command, 2) != OS_EBUSY) {
            return OS_EUNKNOWN;
        }
        status = __SetTestHandler(test);
        if (status != OS_EOK) {
            return status;
        }
        // Raise a cause with MSI disabled and check that the handler stays idle.
        unsigned before = atomic_load(&test->Count);
        DeviceIoWrite(&test->Device->IoSpaces[0], 0x60, 1, 4);
        for (unsigned wait = 0; wait < 10; wait++) {
            __Sleep();
        }
        if (atomic_load(&test->Count) != before) {
            return OS_EUNKNOWN;
        }
        DeviceIoWrite(&test->Device->IoSpaces[0], 0x64, 1, 4);
        for (unsigned phase = 0; phase < 2; phase++) {
            status = DeviceInterruptEnable(&test->Interrupt);
            if (status != OS_EOK) {
                return status;
            }
            for (unsigned irq = 0; irq < 32; irq++) {
                status = __Raise(test);
                if (status != OS_EOK) {
                    return status;
                }
            }
            status = DeviceInterruptDisable(&test->Interrupt);
            if (status != OS_EOK) {
                return status;
            }
            before = atomic_load(&test->Count);
            DeviceIoWrite(&test->Device->IoSpaces[0], 0x60, 1, 4);
            for (unsigned wait = 0; wait < 10; wait++) {
                __Sleep();
            }
            if (atomic_load(&test->Count) != before) {
                return OS_EUNKNOWN;
            }
            DeviceIoWrite(&test->Device->IoSpaces[0], 0x64, 1, 4);
        }
        // A newer bus-disable request must survive Release, even though INTx
        // was enabled when this reservation captured the command register.
        control.Flags &= ~DEVICEMANAGER_IOCTL_ENABLE;
        status = OSDeviceIOCtl(
            test->Device->Base.Id,
            OSIOCTLREQUEST_BUS_CONTROL,
            &control,
            sizeof(control)
        );
        if (status != OS_EOK) {
            return status;
        }
        status = DeviceInterruptDestroy(&test->Interrupt);
        if (status != OS_EOK) {
            return status;
        }
        status = DeviceIoctlEx(
            test->Device->Base.Id,
            DEVICEMANAGER_IOCTL_EXT_READ,
            4,
            &command,
            2
        );
        if (status != OS_EOK || !(command & 0x400)) {
            ERROR("EDU MSI bus-disable state lost during Release");
            return OS_EUNKNOWN;
        }
        status = DeviceInterruptDestroy(&test->Interrupt);
        if (status != OS_EOK) {
            return status;
        }
    }
    if (atomic_load(&test->Count) != 192) {
        return OS_EUNKNOWN;
    }
    return __RunClaims(test);
}

void
ctt_driver_register_device_invocation(struct gracht_message *message,
                                      const struct sys_device *device)
{
    oserr_t status;
    (void)message;
    if (g_test != NULL) {
        return;
    }
    g_test = calloc(1, sizeof(*g_test));
    if (g_test == NULL) {
        ERROR("EDU MSI self-test: FAILED allocating test state");
        return;
    }
    g_test->Device = (BusDevice_t *)from_sys_device(device);
    if (g_test->Device == NULL) {
        ERROR("EDU MSI self-test: FAILED decoding device");
        free(g_test);
        g_test = NULL;
        return;
    }
    atomic_init(&g_test->Count, 0);
    WARNING("EDU MSI self-test: starting");
    __SleepProbe();
    status = __Run(g_test);
#if defined(EDU_END_WITH_INTERRUPTS)
    // The runner waits for the PASS line before it looks for the kernel's
    // cleanup of this process.
    if (status == OS_EOK) {
        WARNING(EDU_SELFTEST_PASS);
        status = __EndWithInterrupts(g_test);
    }
#endif
    // Only this test raises EDU interrupts. Clear any pending cause before teardown.
    if (g_test->Acquired) {
        DeviceIoWrite(&g_test->Device->IoSpaces[0], 0x64, UINT32_MAX, 4);
    }
    oserr_t cleanup = DeviceInterruptDestroy(&g_test->Interrupt);
    if (cleanup == OS_EOK && g_test->Acquired) {
        cleanup = DeviceIoRelease(&g_test->Device->IoSpaces[0]);
        if (cleanup == OS_EOK) {
            g_test->Acquired = 0;
        }
    }
    if (cleanup == OS_EOK) {
        cleanup = DMAClose(&g_test->Dma);
    }
    if (status == OS_EOK && cleanup == OS_EOK) {
        WARNING(EDU_SELFTEST_PASS);
    } else {
        ERROR("EDU MSI self-test: FAILED status=%u cleanup=%u count=%u", status, cleanup,
              atomic_load(&g_test->Count));
    }
    if (cleanup == OS_EOK) {
        DeviceIdentification_t *id = &g_test->Device->Base.Identification;
        free(id->Description);
        free(id->Manufacturer);
        free(id->Product);
        free(id->Revision);
        free(id->Serial);
        free(g_test->Device);
        free(g_test);
        g_test = NULL;
    }
}

oserr_t
OnLoad(void)
{
    return gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol)
               ? OS_EUNKNOWN
               : OS_EOK;
}
void
OnUnload(void)
{
}
void
ctt_driver_get_device_protocols_invocation(struct gracht_message *message, const uuid_t device)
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
OnEvent(struct ioset_event *event)
{
    (void)event;
    return OS_ENOTSUPPORTED;
}
void
ctt_driver_ioctl_invocation(struct gracht_message *message, const uuid_t device,
                            const unsigned int request, const uint8_t *data, const uint32_t length)
{
    (void)device;
    (void)request;
    (void)data;
    (void)length;
    ctt_driver_ioctl_response(message, NULL, 0, OS_ENOTSUPPORTED);
}
