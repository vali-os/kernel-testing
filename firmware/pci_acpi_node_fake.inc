/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Counts the calls that deviced's PCI bus makes for the ACPI node of a function
 * (services/deviced/bus/pci/acpi-node.h), for the tests that build device.c or
 * publish.c. The calls themselves are tested in pci_acpi_node_test.c. A test sets
 * Check to look at the state of the function during a call.
 */

#include <bus/pci/acpi-node.h>

enum __NodeCall {
    __NodeCallFind,
    __NodeCallPrepare,
    __NodeCallStop,
    __NodeCallController,
    __NodeCallEvaluate,
    __NodeCallDriverLost,
    __NodeCallRemove,
    __NodeCallCount
};

static struct {
    unsigned int        Calls[__NodeCallCount];
    // The error that a call answers. OS_EOK when it is not set.
    oserr_t             Status[__NodeCallCount];
    void              (*Check)(enum __NodeCall call, PciDevice_t* device);
    // The arguments of the last controller or evaluate request.
    uuid_t              Principal;
    enum OSIOCtlRequest Request;
    void*               Buffer;
    size_t              Length;
} g_nodeFake;

static oserr_t
__NodeCalled(enum __NodeCall call, PciDevice_t* device)
{
    g_nodeFake.Calls[call]++;
    if (g_nodeFake.Check != NULL) {
        g_nodeFake.Check(call, device);
    }
    return g_nodeFake.Status[call];
}

void PciAcpiNodeFind(PciDevice_t* device) { (void)__NodeCalled(__NodeCallFind, device); }
void PciAcpiNodePrepare(PciDevice_t* device) { (void)__NodeCalled(__NodeCallPrepare, device); }
oserr_t PciAcpiNodeStop(PciDevice_t* device) { return __NodeCalled(__NodeCallStop, device); }
void PciAcpiNodeDriverLost(PciDevice_t* device) { (void)__NodeCalled(__NodeCallDriverLost, device); }
oserr_t PciAcpiNodeRemove(PciDevice_t* device) { return __NodeCalled(__NodeCallRemove, device); }

oserr_t
PciAcpiNodeController(PciDevice_t* device, uuid_t principal, enum OSIOCtlRequest request, void* buffer, size_t length)
{
    g_nodeFake.Principal = principal;
    g_nodeFake.Request = request;
    g_nodeFake.Buffer = buffer;
    g_nodeFake.Length = length;
    return __NodeCalled(__NodeCallController, device);
}

oserr_t
PciAcpiNodeEvaluate(PciDevice_t* device, void* buffer, size_t length)
{
    g_nodeFake.Buffer = buffer;
    g_nodeFake.Length = length;
    return __NodeCalled(__NodeCallEvaluate, device);
}
