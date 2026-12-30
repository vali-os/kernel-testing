/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * x86 I/O map self-test driver, built only with VALI_X86_IO_MAP_SELFTEST.
 * testing/x86_io_map_boot.py runs it on QEMU.
 *
 * A process uses an I/O port when the port's bit in the I/O permission map of
 * the core's TSS is 0. The kernel keeps one map per process and copies it into
 * the TSS when it switches a thread in. Acquiring a port range changes the
 * process's map and the TSS of the calling core only. A thread of the same
 * process that keeps running on another core still has the old copy, and its
 * first port access raises a general protection fault. The kernel then copies
 * the map into that core's TSS and runs the instruction again
 * (TssUpdateOnFault in kernel/arch/x86/exceptions/tss.c).
 *
 * The test binds QEMU's rtl8139 (10ec:8139), whose BAR0 is a range of I/O
 * ports. The first six ports hold the MAC address, which reads the same every
 * time and changes nothing. The steps:
 * 1. Start one detached job per active core. Each job is its own kernel
 *    thread. It logs one line, then spins in user mode without a system call,
 *    so it stays switched in on its core.
 * 2. When every job spins, acquire the port range on this thread. Only this
 *    thread's core gets the new map in its TSS.
 * 3. Let the jobs go. Each reads the six MAC ports and logs what it read.
 *    A job on another core takes the fault path for its first read.
 *
 * The runner matches the core and thread number of each log line, so it can
 * tell which reads ran on a core other than the one that acquired the ports.
 */
#include <ddk/convert/device.h>
#include <ddk/devices/bus.h>
#include <ddk/io.h>
#include <os/syslog.h>
#include <os/device.h>
#include <os/mollenos.h>
#include <os/types/query.h>
#include <os/usched/job.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>
#include <ctt_driver_service_server.h>

extern gracht_server_t* __crt_get_module_server(void);
struct ioset_event;

// The MAC address of the rtl8139 is in its first six I/O ports (IDR0 to IDR5).
#define IO_MAP_MAC_LENGTH 6
// At most this many reading threads are started, one per active core.
#define IO_MAP_MAX_THREADS 16
// How long the steps wait for the threads, in 1 ms sleeps.
#define IO_MAP_START_WAIT_MS 2000
#define IO_MAP_READ_WAIT_MS  5000
// The pause between the last thread spinning and the acquire, so every
// thread has returned from its log call to user mode.
#define IO_MAP_SETTLE_MS 50

/** @brief The step of one reading thread. */
enum IoMapThreadState {
    IoMapThreadCreated,
    IoMapThreadSpinning,
    IoMapThreadDone
};

/**
 * @brief The step of the whole test, which the reading threads wait on.
 * IoMapPhaseCancel ends the threads without a read, for a run that failed
 * before the acquire. A read of ports the process does not hold would end it.
 */
enum IoMapPhase {
    IoMapPhaseWaiting,
    IoMapPhaseRead,
    IoMapPhaseCancel
};

struct IoMapThread {
    struct IoMapTest* Test;
    unsigned int      Index;
    _Atomic(int)      State; // enum IoMapThreadState
    uint8_t           Mac[IO_MAP_MAC_LENGTH];
};

struct IoMapTest {
    BusDevice_t*       Device;
    DeviceIo_t*        Ports;
    int                Acquired;
    size_t             ThreadCount;
    _Atomic(int)       Phase; // enum IoMapPhase
    struct IoMapThread Threads[IO_MAP_MAX_THREADS];
};

static struct IoMapTest* g_test;

static void
__Sleep(void)
{
    struct timespec duration = { .tv_nsec = 1000000 };
    thrd_sleep(&duration, NULL);
}

// The body of one reading thread. Between the log line and the reads it makes
// no system call, so the kernel never has a reason to switch it out.
static void
__ReadingThread(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct IoMapThread* thread = argument;
    struct IoMapTest*   test   = thread->Test;
    int                 phase;

    (void)cancellationToken;
    WARNING("IO map self-test: thread %u spinning", thread->Index);
    atomic_store(&thread->State, IoMapThreadSpinning);
    do {
        phase = atomic_load(&test->Phase);
    } while (phase == IoMapPhaseWaiting);

    if (phase == IoMapPhaseCancel) {
        atomic_store(&thread->State, IoMapThreadDone);
        return;
    }

    for (unsigned int i = 0; i < IO_MAP_MAC_LENGTH; i++) {
        thread->Mac[i] = (uint8_t)DeviceIoRead(test->Ports, i, 1);
    }
    WARNING("IO map self-test: thread %u read %02x:%02x:%02x:%02x:%02x:%02x", thread->Index,
            thread->Mac[0], thread->Mac[1], thread->Mac[2],
            thread->Mac[3], thread->Mac[4], thread->Mac[5]);
    atomic_store(&thread->State, IoMapThreadDone);
}

// Waits until every reading thread has reached the given state, for at most
// limitMs milliseconds.
static oserr_t
__WaitForThreads(
    _In_ struct IoMapTest*     test,
    _In_ enum IoMapThreadState state,
    _In_ unsigned int          limitMs)
{
    for (unsigned int waited = 0; waited < limitMs; waited++) {
        size_t ready = 0;
        for (size_t i = 0; i < test->ThreadCount; i++) {
            if (atomic_load(&test->Threads[i].State) == (int)state) {
                ready++;
            }
        }
        if (ready == test->ThreadCount) {
            return OS_EOK;
        }
        __Sleep();
    }
    return OS_ETIMEOUT;
}

// Finds the first port range of the device that holds the six MAC ports.
static DeviceIo_t*
__FindPorts(
    _In_ BusDevice_t* device)
{
    for (int i = 0; i < DEVICEMANAGER_MAX_IOSPACES; i++) {
        DeviceIo_t* io = &device->IoSpaces[i];
        if (io->Type == DeviceIoPortBased && io->Access.Port.Length >= IO_MAP_MAC_LENGTH) {
            return io;
        }
    }
    return NULL;
}

static oserr_t
__StartThreads(
    _In_ struct IoMapTest* test)
{
    struct usched_job_parameters parameters;
    OSSystemCPUInfo_t            cpuInfo;
    size_t                       bytesQueried;
    oserr_t                      status;

    status = OSSystemQuery(OSSYSTEMQUERY_CPUINFO, &cpuInfo, sizeof(cpuInfo), &bytesQueried);
    if (status != OS_EOK) {
        ERROR("IO map self-test: querying the cores failed (%u)", status);
        return status;
    }

    test->ThreadCount = cpuInfo.NumberOfActiveCores;
    if (test->ThreadCount > IO_MAP_MAX_THREADS) {
        test->ThreadCount = IO_MAP_MAX_THREADS;
    }
    if (test->ThreadCount < 2) {
        ERROR("IO map self-test: needs at least 2 cores, the system has %zu", test->ThreadCount);
        return OS_ENOTSUPPORTED;
    }

    usched_job_parameters_init(&parameters);
    usched_job_parameters_set_detached(&parameters, true);
    for (size_t i = 0; i < test->ThreadCount; i++) {
        struct IoMapThread* thread = &test->Threads[i];
        thread->Test  = test;
        thread->Index = (unsigned int)i;
        atomic_init(&thread->State, IoMapThreadCreated);
        if (usched_job_queue3(__ReadingThread, thread, &parameters) == UUID_INVALID) {
            ERROR("IO map self-test: starting thread %zu failed", i);
            // The threads already started must not wait forever.
            atomic_store(&test->Phase, IoMapPhaseCancel);
            return OS_EOOM;
        }
    }
    return OS_EOK;
}

static oserr_t
__Run(
    _In_ struct IoMapTest* test)
{
    struct OSIOCtlBusControl control = { .Flags = DEVICEMANAGER_IOCTL_IO_ENABLE };
    struct timespec          settle  = { .tv_nsec = IO_MAP_SETTLE_MS * 1000000L };
    uint8_t                  reference[IO_MAP_MAC_LENGTH];
    oserr_t                  status;

    test->Ports = __FindPorts(test->Device);
    if (test->Ports == NULL) {
        ERROR("IO map self-test: the device has no range of %u I/O ports", IO_MAP_MAC_LENGTH);
        return OS_ENOENT;
    }

    status = OSDeviceIOCtl(test->Device->Base.Id, OSIOCTLREQUEST_BUS_CONTROL, &control, sizeof(control));
    if (status != OS_EOK) {
        ERROR("IO map self-test: enabling I/O decoding failed (%u)", status);
        return status;
    }

    status = __StartThreads(test);
    if (status != OS_EOK) {
        return status;
    }

    status = __WaitForThreads(test, IoMapThreadSpinning, IO_MAP_START_WAIT_MS);
    if (status != OS_EOK) {
        ERROR("IO map self-test: the threads did not start spinning (%u)", status);
        atomic_store(&test->Phase, IoMapPhaseCancel);
        return status;
    }
    thrd_sleep(&settle, NULL);

    status = DeviceIoAcquire(test->Ports);
    if (status != OS_EOK) {
        ERROR("IO map self-test: acquiring ports 0x%x failed (%u)", test->Ports->Access.Port.Base, status);
        atomic_store(&test->Phase, IoMapPhaseCancel);
        return status;
    }
    test->Acquired = 1;
    WARNING("IO map self-test: acquired ports 0x%x+%zu on this core, %zu threads read them now",
            test->Ports->Access.Port.Base, test->Ports->Access.Port.Length, test->ThreadCount);
    atomic_store(&test->Phase, IoMapPhaseRead);

    status = __WaitForThreads(test, IoMapThreadDone, IO_MAP_READ_WAIT_MS);
    if (status != OS_EOK) {
        ERROR("IO map self-test: the threads did not finish their reads (%u)", status);
        return status;
    }

    // This thread's core got the new map when it acquired the ports, so its
    // own read takes no fault. Every thread must have read the same bytes.
    for (unsigned int i = 0; i < IO_MAP_MAC_LENGTH; i++) {
        reference[i] = (uint8_t)DeviceIoRead(test->Ports, i, 1);
    }
    for (size_t i = 0; i < test->ThreadCount; i++) {
        if (memcmp(test->Threads[i].Mac, reference, IO_MAP_MAC_LENGTH) != 0) {
            ERROR("IO map self-test: thread %zu read other bytes than this thread", i);
            return OS_EUNKNOWN;
        }
    }
    return OS_EOK;
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* device)
{
    DeviceIdentification_t* identification;
    oserr_t                 status;
    oserr_t                 cleanup = OS_EOK;

    (void)message;
    if (g_test != NULL) {
        return;
    }
    g_test = calloc(1, sizeof(*g_test));
    if (g_test == NULL) {
        ERROR("IO map self-test: FAILED allocating test state");
        return;
    }
    g_test->Device = (BusDevice_t*)from_sys_device(device);
    if (g_test->Device == NULL) {
        ERROR("IO map self-test: FAILED decoding device");
        free(g_test);
        g_test = NULL;
        return;
    }
    atomic_init(&g_test->Phase, IoMapPhaseWaiting);

    WARNING("IO map self-test: starting");
    status = __Run(g_test);
    if (g_test->Acquired) {
        cleanup = DeviceIoRelease(g_test->Ports);
        if (cleanup != OS_EOK) {
            ERROR("IO map self-test: releasing ports 0x%x failed (%u)", g_test->Ports->Access.Port.Base, cleanup);
        }
    }
    if (status == OS_EOK && cleanup == OS_EOK) {
        WARNING("IO map self-test: PASS (%zu threads read the ports)", g_test->ThreadCount);
    } else {
        ERROR("IO map self-test: FAILED status=%u cleanup=%u", status, cleanup);
    }

    // A thread that did not finish may still read the test state, so it is
    // freed only after a clean run.
    if (status == OS_EOK && cleanup == OS_EOK) {
        identification = &g_test->Device->Base.Identification;
        free(identification->Description);
        free(identification->Manufacturer);
        free(identification->Product);
        free(identification->Revision);
        free(identification->Serial);
        free(g_test->Device);
        free(g_test);
        g_test = NULL;
    }
}

oserr_t
OnLoad(void)
{
    return gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol)
        ? OS_EUNKNOWN : OS_EOK;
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
