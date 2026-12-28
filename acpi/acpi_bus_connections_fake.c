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
 * The dependency layer of deviced as the connections of the ACPI device bus
 * use it (stage N3 of docs/acpi-input-design.md), for acpi_bus_test.c:
 * controller records keyed by path, the dependency lock, the GPIO interrupt
 * route requests, the job queue and driver binding. The real records are
 * checked by testing/firmware/shared-tree-test.sh.
 *
 * The GPIO controller's driver answers routes with the rule of the real
 * TLMM driver (modules/platform/qcom-tlmm/route.c, linked in), against the
 * interrupt resources of the controller's device. With the option
 * route-past-end it answers one resource past the last one instead.
 *
 * Lines it prints:
 *   controller <enable|disable> <path> kinds=<k> <status>
 *   route <controller> pin=<pin> flags=<flags> <status> resource=<r>
 *   connect <controller> pin=<pin> flags=<flags> line=<gsiv>
 *   disconnect <controller> pin=<pin> <status>
 *   bind id=<id>
 *   pci-enable <path>
 *   io destroy id=<id>
 *
 * A PCI function can enable a controller for the path of its ACPI node
 * (TestPciEnable). The PCI bus writes the record itself and only asks this bus to
 * release the waiting devices (bus/pci/acpi-node.c).
 *
 * It also answers the bound driver's manifest: the option
 * windows=<path>:<address>:<length> gives the driver of that device one
 * register window (stage N4, decision 2).
 */

#include <ddk/devices/controller.h>
#include <bus/acpi/bus.h>
#include <bus/acpi/device.h>
#include <dependency/controller/controller.h>
#include <dependency/controller/gpio.h>
#include <dependency/owners.h>
#include <core/io.h>
#include <devices.h>
#include <driver-windows.h>
#include <stdlib.h>
#include <os/usched/job.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "../../modules/platform/qcom-tlmm/route.h"

#define TEST_MAX_CONTROLLERS 8
#define TEST_MAX_JOBS        8
#define TEST_DRIVER_HANDLE   0x500

struct TestController {
    char     Path[ACPI_DEVICE_MAX_PATH];
    uint32_t Kinds;
    uuid_t   DeviceId;
    uint32_t Users;
};

static struct TestController g_controllers[TEST_MAX_CONTROLLERS];
static int                   g_dependencyLocked;
static unsigned int          g_dependencyLockTakes;
static usched_task_fn        g_jobs[TEST_MAX_JOBS];
static unsigned int          g_jobCount;
int                          g_routePastEnd;
// route-timeout=<pin>: the first route request for the pin times out, as a
// controller driver that does not answer in 100 ms.
uint32_t                     g_routeTimeoutPin = UINT32_MAX;
// disconnect-fails-once: the first disconnect fails, as a driver that does
// not answer.
int                          g_disconnectFailsOnce;
// jobs-twice: every queued job is queued twice, as two enables that land
// at once queue two jobs that walk the same devices.
int                          g_jobsTwice;

static void
__Print(const char* format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    fflush(stdout);
}

void
DmDependencyLock(void)
{
    assert(!g_dependencyLocked);
    g_dependencyLocked = 1;
    g_dependencyLockTakes++;
}

void
DmDependencyUnlock(void)
{
    assert(g_dependencyLocked);
    g_dependencyLocked = 0;
}

static struct TestController*
__Find(const char* path, uint32_t kind)
{
    for (int i = 0; i < TEST_MAX_CONTROLLERS; i++) {
        if ((g_controllers[i].Kinds & kind) && !strcmp(g_controllers[i].Path, path)) {
            return &g_controllers[i];
        }
    }
    return NULL;
}

int
DmWaitingForController(const char* path, uint32_t kind)
{
    assert(g_dependencyLocked);
    return __Find(path, kind) == NULL;
}

oserr_t
DmControllerControlAcpi(struct DmDependencyConsumer* consumer, const char* path, uuid_t deviceId, uuid_t principal,
                        enum OSIOCtlRequest request, void* buffer, size_t length)
{
    const struct DeviceControllerRequest* body = buffer;
    struct TestController*                record = NULL;
    oserr_t                               status = OS_EOK;

    assert(g_dependencyLocked && length == sizeof(*body) && principal != UUID_INVALID);
    assert(!strcmp(consumer->Name, path));
    for (int i = 0; i < TEST_MAX_CONTROLLERS; i++) {
        if (!strcmp(g_controllers[i].Path, path) || (record == NULL && g_controllers[i].Path[0] == '\0')) {
            record = &g_controllers[i];
        }
    }
    assert(record != NULL);

    if (body->Kinds & ~(DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_I2C)) {
        status = OS_ENOTSUPPORTED;
    } else if (request == OSIOCTLREQUEST_CONTROLLER_ENABLE) {
        snprintf(record->Path, sizeof(record->Path), "%s", path);
        record->Kinds |= body->Kinds;
        record->DeviceId = deviceId;
        consumer->Controller = (struct DmController*)record;
    } else if (record->Users != 0) {
        status = OS_EBUSY;
    } else {
        record->Kinds &= ~body->Kinds;
        if (record->Kinds == 0) {
            memset(record, 0, sizeof(*record));
            consumer->Controller = NULL;
        }
    }
    __Print("controller %s %s kinds=%u %u\n", request == OSIOCTLREQUEST_CONTROLLER_ENABLE ? "enable" : "disable",
            path, body->Kinds, status);
    return status;
}

void
DmControllerCollect(void)
{
    assert(g_dependencyLocked);
}

// The end of a controller whose driver ended (__AcpiDriverLost in
// bus/acpi/device.c). The record is kept, as the real one is while users
// are left, and only the call is printed.
void
DmControllerEnd(struct DmDependencyConsumer* consumer)
{
    assert(g_dependencyLocked);
    if (consumer->Controller == NULL) {
        return;
    }
    __Print("controller end %s\n", ((struct TestController*)consumer->Controller)->Path);
}

// Tells the cases of a lost driver (__Lost in acpi_bus_test.c) whether the
// dependency lock is held.
int
TestDependencyLocked(void)
{
    return g_dependencyLocked;
}

// Tells the stop cases (acpi_bus_test.c) how often the dependency lock was
// taken so far. A stop reads the controller field of its device under it.
unsigned int
TestDependencyLockTakes(void)
{
    return g_dependencyLockTakes;
}

oserr_t
DmControllerAcpiTarget(const char* path, uint32_t kind, uuid_t* deviceId, uuid_t* driverHandle)
{
    struct TestController* record;

    assert(g_dependencyLocked);
    record = __Find(path, kind);
    if (record == NULL) {
        return OS_ENOENT;
    }
    *deviceId = record->DeviceId;
    *driverHandle = TEST_DRIVER_HANDLE;
    return OS_EOK;
}

oserr_t
DmGpioInterruptRouteAcpi(const char* controller, uint32_t pin, uint32_t flags, uint32_t* resourceIndex)
{
    const struct AcpiNode* node;
    uint32_t               resource = 0;
    oserr_t                status;

    // The GPIO requests take the dependency lock themselves, only to find
    // the controller, and send the request to the driver without it.
    assert(!g_dependencyLocked);
    if (__Find(controller, DEVICE_CONTROLLER_GPIO) == NULL) {
        return OS_ENOENT;
    }
    node = AcpiBusFindNode(controller);
    assert(node != NULL);
    status = TLMMRouteResource(pin, node->Resources.InterruptCount, &resource);
    if (status == OS_EOK && g_routePastEnd) {
        resource = node->Resources.InterruptCount;
    }
    if (pin == g_routeTimeoutPin) {
        g_routeTimeoutPin = UINT32_MAX;
        status = OS_ETIMEOUT;
    }
    __Print("route %s pin=%#x flags=%#x %u resource=%u\n", controller, pin, flags, status, resource);
    if (status == OS_EOK) {
        *resourceIndex = resource;
    }
    return status;
}

oserr_t
DmGpioInterruptConnectAcpi(const char* controller, uint32_t pin, uint32_t flags, uint32_t line)
{
    struct TestController* record;

    assert(!g_dependencyLocked);
    record = __Find(controller, DEVICE_CONTROLLER_GPIO);
    assert(record != NULL);
    record->Users++;
    __Print("connect %s pin=%#x flags=%#x line=%u\n", controller, pin, flags, line);
    return OS_EOK;
}

oserr_t
DmGpioInterruptDisconnectAcpi(const char* controller, uint32_t pin)
{
    struct TestController* record;

    assert(!g_dependencyLocked);
    record = __Find(controller, DEVICE_CONTROLLER_GPIO);
    assert(record != NULL && record->Users != 0);
    if (g_disconnectFailsOnce) {
        g_disconnectFailsOnce = 0;
        __Print("disconnect %s pin=%#x %u\n", controller, pin, OS_ETIMEOUT);
        return OS_ETIMEOUT;
    }
    record->Users--;
    __Print("disconnect %s pin=%#x %u\n", controller, pin, OS_EOK);
    return OS_EOK;
}

// connections.c is built with usched_job_queue renamed to this, as
// sci_fake.c has the queue of the SCI job.
uuid_t __TestBusJobQueue(usched_task_fn entry, void* argument);

uuid_t
__TestBusJobQueue(usched_task_fn entry, void* argument)
{
    assert(argument == NULL && g_jobCount + 1 < TEST_MAX_JOBS);
    // A job runs without the dependency lock, once the request returned.
    g_jobs[g_jobCount++] = entry;
    if (g_jobsTwice) {
        g_jobs[g_jobCount++] = entry;
    }
    return g_jobCount;
}

// Runs the queued jobs, as the scheduler would after the request returned.
void
TestRunJobs(void)
{
    for (unsigned int i = 0; i < g_jobCount; i++) {
        assert(!g_dependencyLocked);
        g_jobs[i](NULL, NULL);
    }
    g_jobCount = 0;
}

// The driver of a PCI function enables the I2C controller of its ACPI node, as
// PciAcpiNodeController does. The function has no device on this bus, and the ID that a
// connection answers is that of the function.
#define TEST_PCI_FUNCTION 0x900

// pci-early=<path>: the enable comes while the bus is being published.
const char* g_pciEarlyPath;

void
TestPciEnable(const char* path)
{
    for (int i = 0; i < TEST_MAX_CONTROLLERS; i++) {
        if (g_controllers[i].Path[0] == '\0') {
            snprintf(g_controllers[i].Path, sizeof(g_controllers[i].Path), "%s", path);
            g_controllers[i].Kinds = DEVICE_CONTROLLER_I2C;
            g_controllers[i].DeviceId = TEST_PCI_FUNCTION;
            break;
        }
    }
    __Print("pci-enable %s\n", path);
    AcpiConnectionsReleaseWaiting(path);
    TestRunJobs();
}

void
TestPciEnableAtPublication(void)
{
    if (g_pciEarlyPath != NULL) {
        TestPciEnable(g_pciEarlyPath);
    }
}

oserr_t
DmDeviceEnableDriverBinding(uuid_t deviceId)
{
    assert(!g_dependencyLocked);
    __Print("bind id=%u\n", deviceId);
    return OS_EOK;
}

/******************************************************************************
 * The bound driver and its manifest
 *****************************************************************************/

#define TEST_BOUND_DRIVER 0x600

static char     g_windowPath[ACPI_DEVICE_MAX_PATH];
static uint64_t g_windowAddress;
static uint64_t g_windowLength;

// windows=<path>:<address>:<length>
void
TestSetWindow(const char* argument)
{
    const char* first = strchr(argument, ':');
    char*       end;

    assert(first != NULL && (size_t)(first - argument) < sizeof(g_windowPath));
    memcpy(g_windowPath, argument, (size_t)(first - argument));
    g_windowPath[first - argument] = '\0';
    g_windowAddress = strtoull(first + 1, &end, 0);
    assert(*end == ':');
    g_windowLength = strtoull(end + 1, NULL, 0);
}

// The device of every request is bound to the test's driver. Its endpoint
// tells the device apart, so the manifest lookup knows whose it is.
oserr_t
DmDeviceGetDriver(uuid_t deviceId, uint64_t principal, uuid_t* driverHandle)
{
    assert(principal != UUID_INVALID);
    *driverHandle = TEST_BOUND_DRIVER + deviceId;
    return OS_EOK;
}

oserr_t
DmDriverRegisterWindows(uuid_t driverHandle, struct DriverRegisterWindows* windows)
{
    struct AcpiBusDevice* device;

    memset(windows, 0, sizeof(*windows));
    for (uint32_t i = 0; i < AcpiBusDeviceCount(); i++) {
        device = AcpiBusDeviceAt(i);
        if (device != NULL && TEST_BOUND_DRIVER + *device->DeviceId == driverHandle &&
            !strcmp(device->Node->Description.Path, g_windowPath)) {
            windows->Count = 1;
            windows->Windows[0].Address = g_windowAddress;
            windows->Windows[0].Length = g_windowLength;
        }
    }
    return OS_EOK;
}

oserr_t
DmIoDestroy(DeviceIo_t* spaces, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (spaces[i].Id != UUID_INVALID && spaces[i].Id != 0) {
            __Print("io destroy id=%u\n", spaces[i].Id);
        }
        memset(&spaces[i], 0, sizeof(spaces[i]));
    }
    return OS_EOK;
}
