// Host tests for the RP1 GEM interrupt (modules/eth/rp1-gem/interrupt.c) and
// the service code that handles its wake-ups (process.c). The fast handler
// runs against a model of ISR, IER, IDR and IMR. The event descriptor, the
// I/O set, the DDK interrupt calls and the common adapter code are stubs.

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <event.h>
#include <ioctl.h>
#include <ioset.h>
#include "../../modules/eth/rp1-gem/rp1-gem.h"
#include <ddk/time.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// Calls the module makes into the system, in the order they are made.
enum Call {
    CallEventCreate,
    CallNonBlocking,
    CallLoopAdd,
    CallInitialize,
    CallSelectSource,
    CallAllocate,
    CallSetDescriptor,
    CallSetHandler,
    CallAddRegisters,
    CallAddShared,
    CallEnable,
    CallDisableCauses,
    CallDestroy,
    CallLoopRemove,
    CallClose,
    CallPoll,
    CallFault,
    CallEnableCauses
};

#define EVENT_DESCRIPTOR 7
#define LOOP_HANDLE      99
#define MAX_CALLS        32

static enum Call g_calls[MAX_CALLS];
static unsigned  g_callCount;
static int       g_failAt = -1;
static int       g_allocated;
static int       g_descriptorsOpen;
static int       g_loopEntries;
static int       g_readFails;
static int       g_eventRaised;
static int       g_queryFails;
static unsigned  g_reads;
static unsigned  g_polls;
static unsigned  g_faults;
static oserr_t   g_faultStatus;
static unsigned  g_linkReads;
static uint64_t  g_time;

static Device_t           g_device = { .Id = 21 };
static Rp1GemController_t g_controller;

// Model of the interrupt registers. Clear-on-read GEMs clear ISR when it is
// read. g_accesses records each access to these registers, as the offset with
// the top bit set for a write.
#define WRITE_ACCESS 0x80000000U
static uint32_t g_isr;
static uint32_t g_imr;
static uint32_t g_accesses[16];
static unsigned g_accessCount;
static int      g_writeFails;
static unsigned g_signals;
static uuid_t   g_signalHandle;
static int      g_signalFails;
static oserr_t  g_signalResult;
// Causes the handler raises while the rings drain, to model a frame that
// arrives during the service.
static uint32_t g_causesDuringPoll;

static void
__Reset(void)
{
    g_callCount = 0;
    g_failAt = -1;
    g_allocated = 0;
    g_descriptorsOpen = 0;
    g_loopEntries = 0;
    g_readFails = 0;
    g_eventRaised = 1;
    g_queryFails = 0;
    g_reads = 0;
    g_polls = 0;
    g_faults = 0;
    g_faultStatus = OS_EOK;
    g_linkReads = 0;
    g_isr = 0;
    g_imr = RP1_GEM_ALL_BITS;
    g_accessCount = 0;
    g_writeFails = 0;
    g_causesDuringPoll = 0;
    memset(&g_controller, 0, sizeof(g_controller));
    g_controller.Device = &g_device;
    g_controller.Registers.Id = 5;
    g_controller.Hardware.State = RP1_GEM_HARDWARE_IDENTIFIED;
    g_controller.Hardware.IsrClear = RP1_GEM_ISR_CLEARED_BY_WRITE;
}

static void
__Record(
    _In_ enum Call call)
{
    CHECK(g_callCount < MAX_CALLS);
    g_calls[g_callCount++] = call;
}

// Records the call and tells whether the test wants it to fail.
static int
__Fails(
    _In_ enum Call call)
{
    __Record(call);
    return g_failAt == (int)call;
}

static void
__ExpectCalls(
    _In_ const enum Call* expected,
    _In_ unsigned         count)
{
    CHECK(g_callCount == count);
    for (unsigned i = 0; i < count; i++) {
        CHECK(g_calls[i] == expected[i]);
    }
}

// The interrupt registers as the fast handler and the module reach them.
static size_t
__RegisterRead(
    _In_ size_t offset)
{
    uint32_t value;

    // Only the first accesses after a reset are kept, which is all a test looks at.
    if (g_accessCount < sizeof(g_accesses) / sizeof(g_accesses[0])) {
        g_accesses[g_accessCount] = (uint32_t)offset;
    }
    g_accessCount++;
    if (offset == RP1_GEM_ISR) {
        value = g_isr;
        if (g_controller.Interrupt.Shared.IsrClear == RP1_GEM_ISR_CLEARED_BY_READ) {
            g_isr = 0;
        }
        return value;
    }
    CHECK(offset == RP1_GEM_IMR || offset == RP1_GEM_TBQP || offset == RP1_GEM_NCR);
    return offset == RP1_GEM_IMR ? g_imr : 0;
}

static oserr_t
__RegisterWrite(
    _In_ size_t   offset,
    _In_ uint32_t value)
{
    if (g_accessCount < sizeof(g_accesses) / sizeof(g_accesses[0])) {
        g_accesses[g_accessCount] = (uint32_t)offset | WRITE_ACCESS;
    }
    g_accessCount++;
    if (g_writeFails) {
        return OS_EDEVFAULT;
    }
    if (offset == RP1_GEM_IDR) {
        g_imr |= value;
    } else if (offset == RP1_GEM_IER) {
        g_imr &= ~value;
    } else {
        CHECK(offset == RP1_GEM_ISR);
        g_isr &= ~value;
    }
    return OS_EOK;
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      width)
{
    CHECK(io == &g_controller.Registers && width == RP1_GEM_REGISTER_SIZE);
    return __RegisterRead(offset);
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      width)
{
    CHECK(io == &g_controller.Registers && width == RP1_GEM_REGISTER_SIZE);
    if (offset == RP1_GEM_IDR) {
        if (__Fails(CallDisableCauses)) {
            return OS_EDEVFAULT;
        }
    } else if (offset == RP1_GEM_IER) {
        if (__Fails(CallEnableCauses)) {
            return OS_EDEVFAULT;
        }
    }
    return __RegisterWrite(offset, (uint32_t)value);
}

static size_t
__FakeRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    CHECK(io == &g_controller.Registers && length == RP1_GEM_REGISTER_SIZE);
    return __RegisterRead(offset);
}

static oserr_t
__FakeWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    CHECK(io == &g_controller.Registers && length == RP1_GEM_REGISTER_SIZE);
    return __RegisterWrite(offset, (uint32_t)value);
}

static oserr_t
__FakeSignal(
    _In_ uuid_t handle)
{
    g_signals++;
    g_signalHandle = handle;
    return g_signalFails ? OS_EDEVFAULT : g_signalResult;
}

// The handler may not call Trace: its message text is outside the mapped memory.
static void
__FakeTrace(
    _In_ const char* format,
    ...)
{
    (void)format;
    CHECK(0);
}

static irqstatus_t
__RunHandler(void)
{
    InterruptFunctionTable_t table = {
        .ReadIoSpace = __FakeRead,
        .WriteIoSpace = __FakeWrite,
        .EventSignal = __FakeSignal,
        .Trace = __FakeTrace
    };
    InterruptResourceTable_t resources = { .HandleResource = 55 };

    resources.IoResources[0] = &g_controller.Registers;
    resources.MemoryResources[0].Address = (uintptr_t)&g_controller.Interrupt.Shared;
    return Rp1GemFastInterrupt(&table, &resources);
}

static void
__ResetHandlerState(
    _In_ uint32_t            isr,
    _In_ enum Rp1GemIsrClear isrClear)
{
    g_isr = isr;
    g_imr = 0;
    g_accessCount = 0;
    g_writeFails = 0;
    g_signals = 0;
    g_signalFails = 0;
    g_controller.Interrupt.Shared.IsrClear = isrClear;

    // The kernel returns OS_EINCOMPLETE when a signal raises the event
    // counter. This is the normal result of a successful signal.
    g_signalResult = OS_EINCOMPLETE;
}

// The host system ships an unrelated event.h that is found before the
// production header. The interrupt test needs the real event descriptor API.
// See testing/ethernet/include.
int
eventd(
    unsigned int initialValue,
    unsigned int flags)
{
    if (__Fails(CallEventCreate)) {
        return -1;
    }
    CHECK(initialValue == 0 && flags == EVT_RESET_EVENT);
    g_descriptorsOpen++;
    return EVENT_DESCRIPTOR;
}

int
__wrap_ioctl(
    int           descriptor,
    unsigned long request,
    ...)
{
    va_list arguments;
    int*    value;

    va_start(arguments, request);
    value = va_arg(arguments, int*);
    va_end(arguments);

    // The service asks for the counter before it reads it. This query is not
    // recorded, so the expected call lists stay the same.
    if (request == FIONREAD) {
        CHECK(descriptor == EVENT_DESCRIPTOR && value != NULL);
        if (g_queryFails) {
            return -1;
        }
        *value = g_eventRaised;
        return 0;
    }

    if (__Fails(CallNonBlocking)) {
        return -1;
    }
    CHECK(descriptor == EVENT_DESCRIPTOR && request == FIONBIO && *value == 1);
    return 0;
}

int
ioset_ctrl(
    int                 setDescriptor,
    int                 operation,
    int                 descriptor,
    struct ioset_event* event)
{
    CHECK(setDescriptor == LOOP_HANDLE && descriptor == EVENT_DESCRIPTOR);
    if (operation == IOSET_ADD) {
        if (__Fails(CallLoopAdd)) {
            return -1;
        }
        CHECK(event->events == IOSETSYN && event->data.iod == EVENT_DESCRIPTOR);
        g_loopEntries++;
        return 0;
    }
    CHECK(operation == IOSET_DEL && event != NULL);
    if (__Fails(CallLoopRemove)) {
        return -1;
    }
    CHECK(event->events == IOSETSYN && event->data.iod == EVENT_DESCRIPTOR);
    g_loopEntries--;
    return 0;
}

int
__wrap_close(
    int descriptor)
{
    CHECK(descriptor == EVENT_DESCRIPTOR);
    __Record(CallClose);
    g_descriptorsOpen--;
    return 0;
}

int
__wrap_read(
    int          descriptor,
    void*        buffer,
    unsigned int length)
{
    CHECK(descriptor == EVENT_DESCRIPTOR && length == sizeof(unsigned int));
    g_reads++;
    if (g_readFails) {
        return -1;
    }
    memset(buffer, 0, length);
    return (int)length;
}

gracht_server_t*
EthernetServer(void)
{
    return (gracht_server_t*)1;
}

gracht_handle_t
gracht_server_get_aio_handle(
    gracht_server_t* server)
{
    CHECK(server == (gracht_server_t*)1);
    return LOOP_HANDLE;
}

void
DeviceInterruptInitialize(
    _Out_ DeviceInterrupt_t* interrupt,
    _In_  Device_t*          device)
{
    __Record(CallInitialize);
    CHECK(device == &g_device);
    memset(interrupt, 0, sizeof(*interrupt));
}

oserr_t
DeviceInterruptSelectSource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index)
{
    (void)interrupt;
    if (__Fails(CallSelectSource)) {
        return OS_EINVALPARAMS;
    }
    CHECK(index == RP1_GEM_INTERRUPT_INDEX);
    return OS_EOK;
}

oserr_t
DeviceInterruptAllocate(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           min,
    _In_    uint32_t           optimal,
    _Out_   uint32_t*          countOut)
{
    (void)interrupt;
    if (__Fails(CallAllocate)) {
        *countOut = 0;
        return OS_ENOTSUPPORTED;
    }
    CHECK(min == 1 && optimal == 1);
    g_allocated = 1;
    *countOut = 1;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetDescriptor(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    int                descriptor)
{
    (void)interrupt;
    if (__Fails(CallSetDescriptor)) {
        return OS_EBUSY;
    }
    CHECK(index == 0 && descriptor == EVENT_DESCRIPTOR);
    return OS_EOK;
}

oserr_t
DeviceInterruptSetHandler(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    InterruptHandler_t handler)
{
    (void)interrupt;
    if (__Fails(CallSetHandler)) {
        return OS_EBUSY;
    }
    CHECK(index == 0 && handler == Rp1GemFastInterrupt);
    return OS_EOK;
}

oserr_t
DeviceInterruptAddIoResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    DeviceIo_t*        ioSpace)
{
    (void)interrupt;
    if (__Fails(CallAddRegisters)) {
        return OS_EOOM;
    }
    CHECK(index == 0 && ioSpace == &g_controller.Registers);
    return OS_EOK;
}

oserr_t
DeviceInterruptAddMemoryResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    uintptr_t          address,
    _In_    size_t             length,
    _In_    unsigned int       flags)
{
    (void)interrupt;
    if (__Fails(CallAddShared)) {
        return OS_EOOM;
    }
    CHECK(index == 0 && flags == 0);
    CHECK(address == (uintptr_t)&g_controller.Interrupt.Shared);
    CHECK(length == sizeof(g_controller.Interrupt.Shared));
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    if (__Fails(CallEnable)) {
        return OS_EBUSY;
    }
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    if (__Fails(CallDestroy)) {
        return OS_EBUSY;
    }
    g_allocated = 0;
    return OS_EOK;
}

// Common adapter and controller stubs for process.c.
void
EthernetPoll(
    _In_ EthernetDevice_t* device)
{
    CHECK(device == &g_controller.Adapter);
    __Record(CallPoll);
    g_polls++;

    // Model the handler firing while the rings drain.
    if (g_causesDuringPoll) {
        atomic_fetch_or(&g_controller.Interrupt.Shared.Causes, g_causesDuringPoll);
    }
}

void
EthernetFault(
    _InOut_ EthernetDevice_t* device,
    _In_    oserr_t           status)
{
    CHECK(device == &g_controller.Adapter);
    __Record(CallFault);
    g_faults++;
    g_faultStatus = status;
}

oserr_t
EthernetReadConfiguration(
    _InOut_ EthernetDevice_t* device)
{
    CHECK(device == &g_controller.Adapter);
    g_linkReads++;
    return OS_EOK;
}

uint32_t
Rp1GemLinkPollInterval(
    _In_ const Rp1GemController_t* controller)
{
    (void)controller;
    return RP1_GEM_LINK_POLL_INTERVAL_MS;
}

oserr_t
Rp1GemControllerDestroy(
    _InOut_ Rp1GemController_t* controller)
{
    (void)controller;
    CHECK(0);
    return OS_EOK;
}

uint64_t
DDKGetTimeMs(
    _In_ enum OSTimeSource source)
{
    CHECK(source == OSTimeSource_MONOTONIC);
    return g_time / 1000;
}

static void
__TestFastHandler(void)
{
    __Reset();
    atomic_init(&g_controller.Interrupt.Shared.Causes, 0);
    atomic_init(&g_controller.Interrupt.Shared.Failures, 0);

    // Nothing pending: the interrupt is not ours and nothing is written.
    __ResetHandlerState(0, RP1_GEM_ISR_CLEARED_BY_WRITE);
    CHECK(__RunHandler() == IRQSTATUS_NOT_HANDLED);
    CHECK(g_accessCount == 1 && g_signals == 0 && atomic_load(&g_controller.Interrupt.Shared.Causes) == 0);

    // Pending causes are disabled, then cleared by writing, then a read makes
    // sure both writes reached the GEM before RP1 acknowledges the line.
    __ResetHandlerState(RP1_GEM_INT_RCOMP | RP1_GEM_INT_TCOMP, RP1_GEM_ISR_CLEARED_BY_WRITE);
    CHECK(__RunHandler() == IRQSTATUS_HANDLED);
    CHECK(g_accessCount == 4);
    CHECK(g_accesses[0] == RP1_GEM_ISR);
    CHECK(g_accesses[1] == (RP1_GEM_IDR | WRITE_ACCESS));
    CHECK(g_accesses[2] == (RP1_GEM_ISR | WRITE_ACCESS));
    CHECK(!(g_accesses[3] & WRITE_ACCESS));
    CHECK(g_isr == 0 && (g_imr & (RP1_GEM_INT_RCOMP | RP1_GEM_INT_TCOMP)) == (RP1_GEM_INT_RCOMP | RP1_GEM_INT_TCOMP));
    CHECK(atomic_load(&g_controller.Interrupt.Shared.Causes) == (RP1_GEM_INT_RCOMP | RP1_GEM_INT_TCOMP));
    CHECK(g_signals == 1 && g_signalHandle == 55);

    // Causes that arrive before the module runs accumulate.
    __ResetHandlerState(RP1_GEM_INT_HRESP, RP1_GEM_ISR_CLEARED_BY_WRITE);
    CHECK(__RunHandler() == IRQSTATUS_HANDLED);
    CHECK(atomic_load(&g_controller.Interrupt.Shared.Causes) ==
        (RP1_GEM_INT_RCOMP | RP1_GEM_INT_TCOMP | RP1_GEM_INT_HRESP));
    atomic_store(&g_controller.Interrupt.Shared.Causes, 0);

    // A GEM that clears ISR on read gets no ISR write.
    __ResetHandlerState(RP1_GEM_INT_RCOMP, RP1_GEM_ISR_CLEARED_BY_READ);
    CHECK(__RunHandler() == IRQSTATUS_HANDLED);
    CHECK(g_accessCount == 3 && g_accesses[1] == (RP1_GEM_IDR | WRITE_ACCESS) && !(g_accesses[2] & WRITE_ACCESS));
    CHECK(g_isr == 0 && atomic_load(&g_controller.Interrupt.Shared.Causes) == RP1_GEM_INT_RCOMP);
    atomic_store(&g_controller.Interrupt.Shared.Causes, 0);

    // A bit outside the driver's causes is disabled and cleared, but not
    // passed on, and nothing is signaled.
    __ResetHandlerState(RP1_GEM_INT_RXUBR, RP1_GEM_ISR_CLEARED_BY_WRITE);
    CHECK(__RunHandler() == IRQSTATUS_HANDLED);
    CHECK(g_isr == 0 && (g_imr & RP1_GEM_INT_RXUBR) && g_signals == 0);
    CHECK(atomic_load(&g_controller.Interrupt.Shared.Causes) == 0);

    // A signal that finds the counter already raised is not a failure.
    __ResetHandlerState(RP1_GEM_INT_TCOMP, RP1_GEM_ISR_CLEARED_BY_WRITE);
    g_signalResult = OS_EOK;
    CHECK(__RunHandler() == IRQSTATUS_HANDLED);
    CHECK(atomic_load(&g_controller.Interrupt.Shared.Failures) == 0);

    // Failed writes and a failed signal are counted for the module to report.
    __ResetHandlerState(RP1_GEM_INT_TCOMP, RP1_GEM_ISR_CLEARED_BY_WRITE);
    g_writeFails = 1;
    g_signalFails = 1;
    CHECK(__RunHandler() == IRQSTATUS_HANDLED);
    CHECK(atomic_load(&g_controller.Interrupt.Shared.Failures) == 3);
    CHECK(Rp1GemInterruptTakeCauses(&g_controller) == RP1_GEM_INT_TCOMP);
    CHECK(atomic_load(&g_controller.Interrupt.Shared.Failures) == 0);
    CHECK(Rp1GemInterruptTakeCauses(&g_controller) == 0);
}

static void
__TestRegister(void)
{
    static const enum Call setup[] = {
        CallEventCreate, CallNonBlocking, CallLoopAdd, CallInitialize, CallSelectSource,
        CallAllocate, CallSetDescriptor, CallSetHandler, CallAddRegisters, CallAddShared, CallEnable
    };
    static const enum Call teardown[] = { CallDisableCauses, CallDestroy, CallLoopRemove, CallClose };

    // The full setup, in order. The handler learns how ISR is cleared. The
    // mode checked is not the one zeroed memory holds.
    __Reset();
    CHECK(RP1_GEM_ISR_CLEARED_BY_WRITE != 0);
    g_controller.Hardware.IsrClear = RP1_GEM_ISR_CLEARED_BY_WRITE;
    CHECK(Rp1GemInterruptRegister(&g_controller) == OS_EOK);
    __ExpectCalls(setup, sizeof(setup) / sizeof(setup[0]));
    CHECK(g_controller.Interrupt.State == RP1_GEM_INTERRUPT_ENABLED);
    CHECK(g_controller.Interrupt.Shared.IsrClear == RP1_GEM_ISR_CLEARED_BY_WRITE);
    CHECK(g_descriptorsOpen == 1 && g_loopEntries == 1 && g_allocated == 1);
    CHECK(Rp1GemInterruptIsEvent(&g_controller, EVENT_DESCRIPTOR));
    CHECK(!Rp1GemInterruptIsEvent(&g_controller, EVENT_DESCRIPTOR + 1));

    // Teardown disables the causes before the interrupt goes, and closes the
    // descriptor last.
    g_callCount = 0;
    CHECK(Rp1GemInterruptUnregister(&g_controller) == OS_EOK);
    __ExpectCalls(teardown, sizeof(teardown) / sizeof(teardown[0]));
    CHECK(g_imr == RP1_GEM_ALL_BITS);
    CHECK(g_descriptorsOpen == 0 && g_loopEntries == 0 && g_allocated == 0);
    CHECK(g_controller.Interrupt.State == RP1_GEM_INTERRUPT_NONE);
    CHECK(!Rp1GemInterruptIsEvent(&g_controller, EVENT_DESCRIPTOR));

    // Each setup step that fails is logged and returned. Unregister then
    // cleans up whatever was set up.
    for (enum Call failure = CallEventCreate; failure <= CallEnable; failure++) {
        // DeviceInterruptInitialize cannot fail.
        if (failure == CallInitialize) {
            continue;
        }
        __Reset();
        g_failAt = (int)failure;
        CHECK(Rp1GemInterruptRegister(&g_controller) != OS_EOK);
        CHECK(g_controller.Interrupt.State != RP1_GEM_INTERRUPT_ENABLED);
        g_failAt = -1;
        CHECK(Rp1GemInterruptUnregister(&g_controller) == OS_EOK);
        CHECK(g_descriptorsOpen == 0 && g_loopEntries == 0 && g_allocated == 0);
        CHECK(g_controller.Interrupt.State == RP1_GEM_INTERRUPT_NONE);
    }

    // A destroy that fails keeps the descriptor for the next attempt. A
    // failed write of the causes does not stop the release.
    __Reset();
    CHECK(Rp1GemInterruptRegister(&g_controller) == OS_EOK);
    g_failAt = CallDestroy;
    CHECK(Rp1GemInterruptUnregister(&g_controller) == OS_EBUSY);
    CHECK(g_descriptorsOpen == 1 && g_controller.Interrupt.State == RP1_GEM_INTERRUPT_ENABLED);
    g_failAt = CallDisableCauses;
    CHECK(Rp1GemInterruptUnregister(&g_controller) == OS_EOK);
    CHECK(g_descriptorsOpen == 0 && g_controller.Interrupt.State == RP1_GEM_INTERRUPT_NONE);

    // A window that never proved to hold a GEM is not written.
    __Reset();
    CHECK(Rp1GemInterruptRegister(&g_controller) == OS_EOK);
    g_controller.Hardware.State = RP1_GEM_HARDWARE_UNKNOWN;
    g_accessCount = 0;
    CHECK(Rp1GemInterruptUnregister(&g_controller) == OS_EOK && g_accessCount == 0);
}

static void
__TestEvent(void)
{
    __Reset();
    CHECK(Rp1GemInterruptRegister(&g_controller) == OS_EOK);

    // A raised counter is read back to zero. An empty counter is left alone,
    // and a failed query or read only costs a warning.
    Rp1GemInterruptResetEvent(&g_controller);
    CHECK(g_reads == 1);
    g_eventRaised = 0;
    Rp1GemInterruptResetEvent(&g_controller);
    CHECK(g_reads == 1);
    g_queryFails = 1;
    g_eventRaised = 1;
    Rp1GemInterruptResetEvent(&g_controller);
    CHECK(g_reads == 1);
    g_queryFails = 0;
    g_readFails = 1;
    Rp1GemInterruptResetEvent(&g_controller);
    CHECK(g_reads == 2);
    CHECK(Rp1GemInterruptUnregister(&g_controller) == OS_EOK);
}

static void
__TestService(void)
{
    static const enum Call drain[] = { CallPoll, CallEnableCauses };
    static const enum Call drainWithFault[] = { CallFault, CallPoll, CallEnableCauses };

    __Reset();
    CHECK(Rp1GemInterruptRegister(&g_controller) == OS_EOK);
    g_controller.State = RP1_GEM_STATE_READY;
    g_controller.Queues.State = RP1_GEM_QUEUES_RUNNING;
    CHECK(Rp1GemControllerProcessInterval(&g_controller) == RP1_GEM_MAINTENANCE_INTERVAL_MS);

    // A wake-up empties the rings, then switches the handled causes on again.
    atomic_store(&g_controller.Interrupt.Shared.Causes, RP1_GEM_INT_RCOMP | RP1_GEM_INT_TCOMP);
    g_imr = RP1_GEM_ALL_BITS;
    g_callCount = 0;
    g_reads = 0;
    Rp1GemControllerProcessInterrupt(&g_controller);
    __ExpectCalls(drain, sizeof(drain) / sizeof(drain[0]));
    CHECK(g_reads == 1 && g_imr == (RP1_GEM_ALL_BITS & ~(RP1_GEM_INT_RCOMP | RP1_GEM_INT_TCOMP)));

    // A DMA bus error faults the session, and it stays switched off.
    atomic_store(&g_controller.Interrupt.Shared.Causes, RP1_GEM_INT_RCOMP | RP1_GEM_INT_HRESP);
    g_imr = RP1_GEM_ALL_BITS;
    g_callCount = 0;
    Rp1GemControllerProcessQueues(&g_controller);
    __ExpectCalls(drainWithFault, sizeof(drainWithFault) / sizeof(drainWithFault[0]));
    CHECK(g_faultStatus == OS_EDEVFAULT);
    CHECK(g_imr == (RP1_GEM_ALL_BITS & ~RP1_GEM_INT_RCOMP));

    // A cause the handler records while the rings drain is kept for the next
    // pass, which switches it on after its own drain.
    atomic_store(&g_controller.Interrupt.Shared.Causes, RP1_GEM_INT_TCOMP);
    g_causesDuringPoll = RP1_GEM_INT_RCOMP;
    g_imr = RP1_GEM_ALL_BITS;
    Rp1GemControllerProcessQueues(&g_controller);
    CHECK(g_imr == (RP1_GEM_ALL_BITS & ~RP1_GEM_INT_TCOMP));
    g_causesDuringPoll = 0;
    Rp1GemControllerProcessQueues(&g_controller);
    CHECK(g_imr == (RP1_GEM_ALL_BITS & ~(RP1_GEM_INT_TCOMP | RP1_GEM_INT_RCOMP)));

    // Without causes nothing is switched on. Queues that wait for the link
    // keep their causes off, and resume switches them on.
    g_callCount = 0;
    Rp1GemControllerProcessQueues(&g_controller);
    CHECK(g_callCount == 1 && g_calls[0] == CallPoll);
    g_controller.Queues.State = RP1_GEM_QUEUES_WAITING_FOR_LINK;
    atomic_store(&g_controller.Interrupt.Shared.Causes, RP1_GEM_INT_RCOMP);
    g_imr = RP1_GEM_ALL_BITS;
    g_callCount = 0;
    Rp1GemControllerProcessQueues(&g_controller);
    CHECK(g_callCount == 1 && g_imr == RP1_GEM_ALL_BITS);
    g_controller.Queues.State = RP1_GEM_QUEUES_RUNNING;

    // Causes that cannot be switched on again fault the session.
    atomic_store(&g_controller.Interrupt.Shared.Causes, RP1_GEM_INT_RCOMP);
    g_failAt = CallEnableCauses;
    g_faults = 0;
    Rp1GemControllerProcessQueues(&g_controller);
    CHECK(g_faults == 1 && g_faultStatus == OS_EDEVFAULT);
    g_failAt = -1;

    // A late event during teardown takes the causes but leaves the rings and
    // the causes alone.
    g_controller.State = RP1_GEM_STATE_STOPPING;
    atomic_store(&g_controller.Interrupt.Shared.Causes, RP1_GEM_INT_RCOMP);
    g_callCount = 0;
    Rp1GemControllerProcessQueues(&g_controller);
    CHECK(g_callCount == 0 && atomic_load(&g_controller.Interrupt.Shared.Causes) == 0);
    g_controller.State = RP1_GEM_STATE_READY;

    // A regular pass reads the link when due and empties the rings. Without
    // the interrupt the worker polls every 10 ms.
    g_time = 3000000;
    g_polls = 0;
    CHECK(Rp1GemControllerProcess(&g_controller) == RP1_GEM_MAINTENANCE_INTERVAL_MS);
    CHECK(g_linkReads == 1 && g_polls == 1 && g_controller.Link.NextPoll == 3000 + RP1_GEM_LINK_POLL_INTERVAL_MS);
    CHECK(Rp1GemControllerProcess(&g_controller) == RP1_GEM_MAINTENANCE_INTERVAL_MS);
    CHECK(g_linkReads == 1 && g_polls == 2);
    CHECK(Rp1GemInterruptUnregister(&g_controller) == OS_EOK);
    CHECK(Rp1GemControllerProcessInterval(&g_controller) == RP1_GEM_POLL_INTERVAL_MS);

    // Without the interrupt nothing is switched on.
    atomic_store(&g_controller.Interrupt.Shared.Causes, 0);
    g_accessCount = 0;
    CHECK(Rp1GemInterruptUnmask(&g_controller, RP1_GEM_INTERRUPT_CAUSES) == OS_EOK && g_accessCount == 0);
}

int
main(void)
{
    __TestFastHandler();
    __TestRegister();
    __TestEvent();
    __TestService();
    printf("RP1 GEM interrupt tests passed\n");
    return 0;
}
