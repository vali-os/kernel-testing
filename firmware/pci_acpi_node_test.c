/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Host test of the ACPI node of a PCI function (services/deviced/bus/pci/acpi-node.c):
 * the lookup, the controller requests, the evaluation, the end of a driver and the
 * removal. The namespace, the controller records and the ACPI device bus are fakes. The
 * lookup in the namespace is tested in testing/acpi/pci_roots_test.c, and the calls of
 * the PCI bus in pci_host_test.c and device_provider_test.c.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The allocations of the source are counted, and one can be made to fail.
static void* __NodeCalloc(size_t count, size_t size);
static void  __NodeFree(void* pointer);

#ifndef PCI_ACPI_NODE_SOURCE
#define PCI_ACPI_NODE_SOURCE "../../services/deviced/bus/pci/acpi-node.c"
#endif
#include <bus/pci/device.h>
#include <bus/pci/host-private.h>
#define calloc __NodeCalloc
#define free __NodeFree
#include PCI_ACPI_NODE_SOURCE
#undef calloc
#undef free

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

#define TEST_PRINCIPAL 0x700
#define TEST_DEVICE    12
#define TEST_PATH      "\\_SB_.PCI0.I2C1"

static struct {
    int                       CriticalLocks;
    int                       DependencyLocks;
    int                       Allocations;
    int                       FailAllocation;
    int                       IsEndpoint;
    unsigned int              Queries;
    struct AcpiPciQuery       Query;
    oserr_t                   PathStatus;
    oserr_t                   QueryStatus;
    unsigned int              ControllerRequests;
    oserr_t                   ControllerStatus;
    int                       ControllerInUse;
    unsigned int              Collects;
    unsigned int              Releases;
    unsigned int              Evaluations;
    oserr_t                   EvaluateStatus;
    unsigned int              PowerOns;
    oserr_t                   PowerOnStatus;
    // Set while an evaluation runs, to send requests from inside it.
    PciDevice_t*              Nested;
    unsigned int              Warnings;
    unsigned int              Errors;
    unsigned int              Notices;
    unsigned int              Debugs;
} g_test;

static int g_handle;

/******************************************************************************
 * Fakes
 *****************************************************************************/

static void*
__NodeCalloc(size_t count, size_t size)
{
    if (g_test.FailAllocation) {
        return NULL;
    }
    g_test.Allocations++;
    return calloc(count, size);
}

static void
__NodeFree(void* pointer)
{
    CHECK(pointer != NULL && g_test.Allocations != 0);
    g_test.Allocations--;
    free(pointer);
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    char    line[512];
    va_list arguments;

    // The lines are formatted, so a wrong argument is found by the sanitizer.
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    g_test.Warnings += level == OSSYSLOGLEVEL_WARNING;
    g_test.Debugs += level == OSSYSLOGLEVEL_DEBUG;
    g_test.Errors += level == OSSYSLOGLEVEL_ERROR;
    // The line for the screen names the function and its node.
    if (level == OSSYSLOGLEVEL_DEBUG) {
        CHECK(!strcmp(line, "PCI 2:0:21.1 works as the controller " TEST_PATH));
    } else if (level != OSSYSLOGLEVEL_WARNING && level != OSSYSLOGLEVEL_ERROR) {
        g_test.Notices++;
        CHECK(!strcmp(line, "PCI: 2:0:21.1 has the ACPI node " TEST_PATH));
    }
}

void
PciCriticalSectionEnter(void)
{
    CHECK(g_test.CriticalLocks == 0 && g_test.DependencyLocks == 0);
    g_test.CriticalLocks++;
}

void
PciCriticalSectionLeave(void)
{
    CHECK(g_test.CriticalLocks == 1);
    g_test.CriticalLocks--;
}

void
DmDependencyLock(void)
{
    CHECK(g_test.DependencyLocks == 0);
    g_test.DependencyLocks++;
}

void
DmDependencyUnlock(void)
{
    CHECK(g_test.DependencyLocks == 1);
    g_test.DependencyLocks--;
}

// Nothing may be locked while deviced waits for the AML thread or queues a job.
static void
__CheckNoLock(void)
{
    CHECK(g_test.CriticalLocks == 0 && g_test.DependencyLocks == 0);
}

int
PciDeviceAllowsDriverBinding(const PciDevice_t* device)
{
    (void)device;
    return g_test.IsEndpoint;
}

oserr_t
PciAcpiQuerySetFunction(const PciDevice_t* device, struct AcpiPciQuery* query)
{
    CHECK(query->Type == AcpiPciQueryNode && query->Pin == 0);
    query->RootId = device->Host->AcpiRootId;
    query->Address.Device = (uint8_t)device->Slot;
    query->Address.Function = (uint8_t)device->Function;
    return g_test.PathStatus;
}

oserr_t
PciAcpiQuery(const struct AcpiPciQuery* query, union AcpiPciResult* result)
{
    __CheckNoLock();
    g_test.Queries++;
    g_test.Query = *query;
    if (g_test.QueryStatus == OS_EOK) {
        result->Node = (struct AcpiPciNode) { .Handle = &g_handle, .Path = TEST_PATH };
    }
    return g_test.QueryStatus;
}

oserr_t
DmControllerControlAcpi(struct DmDependencyConsumer* consumer, const char* path, uuid_t deviceId, uuid_t principal,
                        enum OSIOCtlRequest request, void* buffer, size_t length)
{
    CHECK(g_test.DependencyLocks == 1 && g_test.CriticalLocks == 0);
    CHECK(!strcmp(path, TEST_PATH) && !strcmp(consumer->Name, TEST_PATH));
    CHECK(deviceId == TEST_DEVICE && principal == TEST_PRINCIPAL);
    g_test.ControllerRequests++;
    if (buffer == NULL || length != sizeof(struct DeviceControllerRequest)) {
        return OS_EINVALPARAMS;
    }
    if (g_test.ControllerStatus == OS_EOK) {
        consumer->Controller = request == OSIOCTLREQUEST_CONTROLLER_ENABLE ? (struct DmController*)&g_handle : NULL;
    }
    return g_test.ControllerStatus;
}

void
DmControllerCollect(void)
{
    CHECK(g_test.DependencyLocks == 1);
    g_test.Collects++;
}

void
DmControllerEnd(struct DmDependencyConsumer* consumer)
{
    CHECK(g_test.DependencyLocks == 1 && g_test.CriticalLocks == 0);
    if (!g_test.ControllerInUse) {
        consumer->Controller = NULL;
    }
}

void
AcpiConnectionsReleaseWaiting(const char* path)
{
    __CheckNoLock();
    CHECK(!strcmp(path, TEST_PATH));
    g_test.Releases++;
}

oserr_t
PciAcpiEvaluate(void* handle, const char* path, struct DeviceAcpiEvaluateRequest* request)
{
    PciDevice_t* nested = g_test.Nested;

    __CheckNoLock();
    CHECK(handle == &g_handle && !strcmp(path, TEST_PATH));
    g_test.Evaluations++;

    // A second evaluation of the function, and a request that needs the locks, both
    // while the first evaluation waits.
    if (nested != NULL) {
        g_test.Nested = NULL;
        CHECK(PciAcpiNodeEvaluate(nested, request, sizeof(*request)) == OS_EBUSY);
        CHECK(PciAcpiNodeStop(nested) == OS_EOK);
        g_test.Nested = nested;
    }
    if (g_test.EvaluateStatus == OS_EOK) {
        request->Count = 1;
    }
    return g_test.EvaluateStatus;
}

oserr_t
PciAcpiPowerOn(void* handle, const char* path)
{
    __CheckNoLock();
    CHECK(handle == &g_handle && !strcmp(path, TEST_PATH));
    g_test.PowerOns++;
    return g_test.PowerOnStatus;
}

/******************************************************************************
 * Tests
 *****************************************************************************/

static void
__SetUp(PciDevice_t* device, PciHost_t* host)
{
    CHECK(g_test.Allocations == 0);
    memset(&g_test, 0, sizeof(g_test));
    g_test.IsEndpoint = 1;
    memset(host, 0, sizeof(*host));
    host->AcpiRootId = 4;
    host->Identification.Segment = 2;
    memset(device, 0, sizeof(*device));
    device->Host = host;
    device->DeviceId = TEST_DEVICE;
    device->Slot = 0x15;
    device->Function = 1;
}

static oserr_t
__Controller(PciDevice_t* device, enum OSIOCtlRequest request, uint32_t kinds)
{
    struct DeviceControllerRequest body = { .Kinds = kinds };

    return PciAcpiNodeController(device, TEST_PRINCIPAL, request, &body, sizeof(body));
}

static oserr_t
__EvaluateNode(PciDevice_t* device)
{
    struct DeviceAcpiEvaluateRequest request = { 0 };
    oserr_t                          status;

    status = PciAcpiNodeEvaluate(device, &request, sizeof(request));
    CHECK(request.Count == (status == OS_EOK ? 1U : 0U));
    return status;
}

// The lookup: which functions are asked for, what is kept and what is logged.
static void
__TestFind(void)
{
    PciHost_t           host;
    PciDevice_t         device;
    struct PciAcpiNode* node;

    __SetUp(&device, &host);
    PciAcpiNodeFind(&device);
    node = device.AcpiNode;
    CHECK(node != NULL && node->Handle == &g_handle && !strcmp(node->Path, TEST_PATH));
    CHECK(node->Stage == __PciAcpiNodeStopped && node->Evaluation == __PciAcpiNodeEvaluationIdle);
    CHECK(g_test.Query.RootId == 4 && g_test.Query.Address.Device == 0x15 && g_test.Query.Address.Function == 1);
    CHECK(g_test.Notices == 1 && g_test.Warnings == 0 && g_test.Errors == 0);

    // A node is looked up once.
    PciAcpiNodeFind(&device);
    CHECK(device.AcpiNode == node && g_test.Queries == 1);
    CHECK(PciAcpiNodeRemove(&device) == OS_EOK && device.AcpiNode == NULL);

    // A function without a node logs nothing.
    __SetUp(&device, &host);
    g_test.QueryStatus = OS_ENOENT;
    PciAcpiNodeFind(&device);
    CHECK(device.AcpiNode == NULL && g_test.Queries == 1);
    CHECK(g_test.Notices == 0 && g_test.Warnings == 0 && g_test.Errors == 0);

    // A host without an ACPI root, and a function that gets no driver, are not asked for.
    __SetUp(&device, &host);
    host.AcpiRootId = 0;
    PciAcpiNodeFind(&device);
    __SetUp(&device, &host);
    g_test.IsEndpoint = 0;
    PciAcpiNodeFind(&device);
    CHECK(device.AcpiNode == NULL && g_test.Queries == 0);

    // A failed lookup logs one warning.
    __SetUp(&device, &host);
    g_test.QueryStatus = OS_ETIMEOUT;
    PciAcpiNodeFind(&device);
    CHECK(device.AcpiNode == NULL && g_test.Warnings == 1);

    // A path that can't be described is logged by the function that builds it.
    __SetUp(&device, &host);
    g_test.PathStatus = OS_EINVALPARAMS;
    PciAcpiNodeFind(&device);
    CHECK(device.AcpiNode == NULL && g_test.Queries == 0 && g_test.Warnings == 0);

    __SetUp(&device, &host);
    g_test.FailAllocation = 1;
    PciAcpiNodeFind(&device);
    CHECK(device.AcpiNode == NULL && g_test.Errors == 1);
}

// A function without a node refuses the requests, and the hooks do nothing.
static void
__TestWithoutNode(void)
{
    PciHost_t   host;
    PciDevice_t device;

    __SetUp(&device, &host);
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) == OS_ENOTSUPPORTED);
    CHECK(__EvaluateNode(&device) == OS_ENOTSUPPORTED);
    CHECK(g_test.Warnings == 2 && g_test.ControllerRequests == 0 && g_test.Evaluations == 0);
    PciAcpiNodePrepare(&device);
    CHECK(PciAcpiNodeStop(&device) == OS_EOK);
    PciAcpiNodeDriverLost(&device);
    CHECK(PciAcpiNodeRemove(&device) == OS_EOK);
    CHECK(g_test.Warnings == 2 && g_test.Errors == 0);
}

static void
__TestController(void)
{
    struct DeviceControllerRequest body = { .Kinds = DEVICE_CONTROLLER_GPIO };
    PciHost_t                      host;
    PciDevice_t                    device;

    __SetUp(&device, &host);
    PciAcpiNodeFind(&device);

    // An enable needs a prepared function.
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) == OS_EBUSY);
    CHECK(g_test.ControllerRequests == 0 && g_test.Releases == 0);

    // A disable does not need one. The records answer that nothing is enabled.
    g_test.ControllerStatus = OS_ENOENT;
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_I2C) == OS_ENOENT);
    CHECK(g_test.ControllerRequests == 1);
    PciAcpiNodePrepare(&device);

    // GPIO is refused, alone and with another kind. The size of a bad buffer is
    // checked before its content is read.
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_GPIO) == OS_ENOTSUPPORTED);
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE,
                       DEVICE_CONTROLLER_GPIO | DEVICE_CONTROLLER_I2C) == OS_ENOTSUPPORTED);
    CHECK(g_test.ControllerRequests == 1);
    CHECK(PciAcpiNodeController(&device, TEST_PRINCIPAL, OSIOCTLREQUEST_CONTROLLER_ENABLE, &body, 1) ==
          OS_EINVALPARAMS);
    CHECK(PciAcpiNodeController(&device, TEST_PRINCIPAL, OSIOCTLREQUEST_CONTROLLER_ENABLE, NULL,
                                sizeof(body)) == OS_EINVALPARAMS);
    CHECK(g_test.Releases == 0);

    // A refused enable releases nothing.
    g_test.ControllerStatus = OS_EEXISTS;
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) == OS_EEXISTS);
    CHECK(g_test.Releases == 0 && g_test.Debugs == 0);

    g_test.ControllerStatus = OS_EOK;
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) == OS_EOK);
    CHECK(g_test.Releases == 1 && g_test.Collects == g_test.ControllerRequests);
    CHECK(g_test.Debugs == 1);

    // No stop while it is a controller. The function stays prepared.
    CHECK(PciAcpiNodeStop(&device) == OS_EBUSY);
    CHECK(device.AcpiNode->Stage == __PciAcpiNodePrepared);

    // A disable releases no device, and the function can be stopped then.
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_DISABLE, DEVICE_CONTROLLER_I2C) == OS_EOK);
    CHECK(g_test.Releases == 1 && g_test.Debugs == 1);
    CHECK(PciAcpiNodeStop(&device) == OS_EOK);
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) == OS_EBUSY);
    CHECK(PciAcpiNodeRemove(&device) == OS_EOK);
}

static void
__TestEvaluate(void)
{
    struct DeviceAcpiEvaluateRequest request = { 0 };
    PciHost_t                        host;
    PciDevice_t                      device;

    __SetUp(&device, &host);
    PciAcpiNodeFind(&device);
    CHECK(PciAcpiNodeEvaluate(&device, NULL, sizeof(request)) == OS_EINVALPARAMS);
    CHECK(PciAcpiNodeEvaluate(&device, &request, sizeof(request) - 1) == OS_EINVALPARAMS);
    CHECK(g_test.Evaluations == 0);

    // It needs no stage. One runs at a time, and a failed one leaves nothing marked.
    CHECK(__EvaluateNode(&device) == OS_EOK);
    g_test.Nested = &device;
    CHECK(__EvaluateNode(&device) == OS_EOK && g_test.Evaluations == 2);
    g_test.Nested = NULL;
    g_test.EvaluateStatus = OS_ETIMEOUT;
    CHECK(__EvaluateNode(&device) == OS_ETIMEOUT);
    g_test.EvaluateStatus = OS_EOK;
    CHECK(__EvaluateNode(&device) == OS_EOK && g_test.Evaluations == 4);
    CHECK(PciAcpiNodeRemove(&device) == OS_EOK);
}

// _PS0 of the node, for the power step of the PCI bus. It needs no stage and no driver.
static void
__TestPowerOn(void)
{
    PciHost_t   host;
    PciDevice_t device;

    __SetUp(&device, &host);
    CHECK(PciAcpiNodePowerOn(&device) == OS_ENOENT && g_test.PowerOns == 0);
    PciAcpiNodeFind(&device);
    CHECK(PciAcpiNodePowerOn(&device) == OS_EOK && g_test.PowerOns == 1);
    g_test.PowerOnStatus = OS_EDEVFAULT;
    CHECK(PciAcpiNodePowerOn(&device) == OS_EDEVFAULT && g_test.PowerOns == 2);
    CHECK(g_test.Evaluations == 0 && g_test.Warnings == 0);
    CHECK(PciAcpiNodeRemove(&device) == OS_EOK);
}

// The end of a driver and the removal of the function.
static void
__TestEnd(void)
{
    PciHost_t   host;
    PciDevice_t device;

    // The next driver finds the node, stopped and without a controller.
    __SetUp(&device, &host);
    PciAcpiNodeFind(&device);
    PciAcpiNodePrepare(&device);
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) == OS_EOK);
    PciAcpiNodeDriverLost(&device);
    CHECK(device.AcpiNode != NULL && device.AcpiNode->Consumer.Controller == NULL);
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) == OS_EBUSY);
    PciAcpiNodePrepare(&device);
    CHECK(__Controller(&device, OSIOCTLREQUEST_CONTROLLER_ENABLE, DEVICE_CONTROLLER_I2C) == OS_EOK);

    // The node stays while the controller record is in use, as the record points to it.
    g_test.ControllerInUse = 1;
    CHECK(PciAcpiNodeRemove(&device) == OS_EBUSY && device.AcpiNode != NULL && g_test.Allocations == 1);
    g_test.ControllerInUse = 0;
    CHECK(PciAcpiNodeRemove(&device) == OS_EOK && device.AcpiNode == NULL && g_test.Allocations == 0);
}

int
main(void)
{
    __TestFind();
    __TestWithoutNode();
    __TestController();
    __TestEvaluate();
    __TestPowerOn();
    __TestEnd();
    CHECK(g_test.CriticalLocks == 0 && g_test.DependencyLocks == 0);
    puts("PCI ACPI node: lookup, controller, evaluation and removal passed");
    return 0;
}
