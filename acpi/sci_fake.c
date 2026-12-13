// A fake of what deviced's SCI (services/deviced/firmware/acpi/sci.c) needs
// from the system, for the host tests that build deviced's namespace code:
// the device interrupt calls of libddk, the SCI event (sci-event.c) and the
// job of the userspace scheduler. namespace_test.c and acpi_bus_test.c link
// it. The test's own DeviceIoRead and DeviceIoWrite are the hardware.
//
// The fake keeps the fast handler and its resources that sci.c gave, and
// TestSciFire runs that handler as the kernel would on an interrupt. The SCI
// job runs on a thread of its own. The event is a counter and a condition
// variable.
#include <ddk/interrupts/interrupt.h>
#include <firmware/acpi/sci.h>
#include <os/usched/job.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "sci_fake.h"

// What the fake kernel knows of the SCI reservation.
static InterruptResourceTable_t g_sciResources;
static int                      g_sciLine = -1;
static unsigned int             g_sciFlags;
static int                      g_sciEnabled;
static oserr_t                  g_sciAllocateResult = OS_EOK;

// The event: raised by the fast handler, taken by the job.
static pthread_mutex_t g_eventLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_eventSignal = PTHREAD_COND_INITIALIZER;
static int             g_eventRaised;
static int             g_jobWaiting;

// The SCI job. Its ID is what usched_job_current answers on its thread.
#define TEST_SCI_JOB 77
static pthread_t g_jobThread;
static int       g_jobStarted;

void
TestSciRefuse(oserr_t status)
{
    g_sciAllocateResult = status;
}

int
TestSciLine(unsigned int* flags)
{
    *flags = g_sciFlags;
    return g_sciEnabled ? g_sciLine : -1;
}

/******************************************************************************
 * The device interrupt calls of libddk
 *****************************************************************************/

void
DeviceInterruptInitialize(DeviceInterrupt_t* interrupt, Device_t* device)
{
    assert(device == NULL);
    memset(interrupt, 0, sizeof(*interrupt));
    interrupt->DeviceId = UUID_INVALID;
    interrupt->Line.Line = INTERRUPT_NONE;
    interrupt->Line.Pin = INTERRUPT_NONE;
}

oserr_t
DeviceInterruptAllocate(DeviceInterrupt_t* interrupt, uint32_t min, uint32_t optimal, uint32_t* countOut)
{
    assert(min == 1 && optimal == 1);
    *countOut = 0;
    if (g_sciAllocateResult != OS_EOK) {
        return g_sciAllocateResult;
    }
    assert(g_sciLine == -1);
    g_sciLine = interrupt->Line.Line;
    g_sciFlags = interrupt->Line.AcpiConform;
    memset(&g_sciResources, 0, sizeof(g_sciResources));
    g_sciResources.HandleResource = UUID_INVALID;
    *countOut = 1;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetDescriptor(DeviceInterrupt_t* interrupt, uint32_t index, int descriptor)
{
    (void)interrupt;
    assert(index == 0 && g_sciLine != -1 && descriptor >= 0);
    g_sciResources.HandleResource = (uuid_t)descriptor;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddIoResource(DeviceInterrupt_t* interrupt, uint32_t index, DeviceIo_t* ioSpace)
{
    (void)interrupt;
    assert(index == 0 && ioSpace != NULL);
    for (int i = 0; i < INTERRUPT_MAX_IO_RESOURCES; i++) {
        if (g_sciResources.IoResources[i] == NULL) {
            g_sciResources.IoResources[i] = ioSpace;
            return OS_EOK;
        }
    }
    return OS_EOOM;
}

oserr_t
DeviceInterruptAddMemoryResource(DeviceInterrupt_t* interrupt, uint32_t index, uintptr_t address, size_t length,
                                 unsigned int flags)
{
    (void)interrupt;
    assert(index == 0 && address != 0 && length != 0 && flags == 0);
    for (int i = 0; i < INTERRUPT_MAX_MEMORY_RESOURCES; i++) {
        if (g_sciResources.MemoryResources[i].Address == 0) {
            g_sciResources.MemoryResources[i].Address = address;
            g_sciResources.MemoryResources[i].Length = length;
            return OS_EOK;
        }
    }
    return OS_EOOM;
}

oserr_t
DeviceInterruptSetHandler(DeviceInterrupt_t* interrupt, uint32_t index, InterruptHandler_t handler)
{
    (void)interrupt;
    assert(index == 0 && handler != NULL);
    g_sciResources.Handler = handler;
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    assert(g_sciResources.Handler != NULL && g_sciResources.MemoryResources[0].Address != 0);
    g_sciEnabled = 1;
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    g_sciEnabled = 0;
    g_sciLine = -1;
    return OS_EOK;
}

/******************************************************************************
 * The SCI event (sci-event.c) and the job
 *****************************************************************************/

oserr_t
AcpiSciEventCreate(struct AcpiSciEvent* event)
{
    event->Descriptor = 100;
    event->Set = 101;
    return OS_EOK;
}

void
AcpiSciEventDestroy(struct AcpiSciEvent* event)
{
    event->Descriptor = -1;
    event->Set = -1;
}

oserr_t
AcpiSciEventWait(struct AcpiSciEvent* event)
{
    (void)event;
    pthread_mutex_lock(&g_eventLock);
    g_jobWaiting = 1;
    pthread_cond_broadcast(&g_eventSignal);
    while (!g_eventRaised) {
        pthread_cond_wait(&g_eventSignal, &g_eventLock);
    }
    g_jobWaiting = 0;
    pthread_mutex_unlock(&g_eventLock);
    return OS_EOK;
}

void
AcpiSciEventTake(struct AcpiSciEvent* event)
{
    (void)event;
    pthread_mutex_lock(&g_eventLock);
    g_eventRaised = 0;
    pthread_mutex_unlock(&g_eventLock);
}

struct __JobStart {
    usched_task_fn Entry;
    void*          Argument;
};

static struct __JobStart g_jobStart;

static void*
__JobThread(void* argument)
{
    (void)argument;
    g_jobStart.Entry(g_jobStart.Argument, NULL);
    return NULL;
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    // Only the SCI job is queued through here.
    assert(!g_jobStarted);
    g_jobStart.Entry = entry;
    g_jobStart.Argument = argument;
    if (pthread_create(&g_jobThread, NULL, __JobThread, NULL) != 0) {
        return UUID_INVALID;
    }
    pthread_detach(g_jobThread);
    g_jobStarted = 1;
    return TEST_SCI_JOB;
}

uuid_t
usched_job_current(void)
{
    return g_jobStarted && pthread_equal(pthread_self(), g_jobThread) ? TEST_SCI_JOB : 1;
}

/******************************************************************************
 * Running the fast handler as the kernel would
 *****************************************************************************/

static size_t
__ReadIoSpace(DeviceIo_t* io, size_t offset, size_t length)
{
    return DeviceIoRead(io, offset, length);
}

static oserr_t
__WriteIoSpace(DeviceIo_t* io, size_t offset, size_t value, size_t length)
{
    return DeviceIoWrite(io, offset, value, length);
}

static oserr_t
__EventSignal(uuid_t handle)
{
    int raised;

    assert(handle == 100);
    pthread_mutex_lock(&g_eventLock);
    raised = !g_eventRaised;
    g_eventRaised = 1;
    pthread_cond_broadcast(&g_eventSignal);
    pthread_mutex_unlock(&g_eventLock);
    return raised ? OS_EINCOMPLETE : OS_EOK;
}

static void
__Trace(const char* format, ...)
{
    (void)format;
}

static InterruptFunctionTable_t g_table = {
    .ReadIoSpace = __ReadIoSpace,
    .WriteIoSpace = __WriteIoSpace,
    .EventSignal = __EventSignal,
    .Trace = __Trace
};

int
TestSciFire(void)
{
    assert(g_sciEnabled);
    return g_sciResources.Handler(&g_table, &g_sciResources) == IRQSTATUS_HANDLED;
}

void
TestSciSettle(void)
{
    // The job is done with a signal when it waits again with nothing
    // raised. Its round queues GPE methods for the AML thread, which
    // AcpiOsWaitEventsComplete waits for.
    pthread_mutex_lock(&g_eventLock);
    while (g_eventRaised || !g_jobWaiting) {
        pthread_cond_wait(&g_eventSignal, &g_eventLock);
    }
    pthread_mutex_unlock(&g_eventLock);
}
