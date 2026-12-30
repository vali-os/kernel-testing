/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Test driver for the ACPI node of a PCI function, built only with
 * VALI_PCI_ACPI_NODE_SELFTEST. testing/virtio_boot.py --pci-acpi-node runs it.
 *
 * It binds QEMU's pci-testdev, which the runner puts at 0:6.0. The table of
 * testing/acpi/pci_node_ssdt.py adds two things to the ACPI node of that function: a
 * method TMNG that returns three integers, as the timing methods of an Intel I2C
 * controller do, and a child device TCHD that waits for an I2C controller with the path
 * of the node.
 *
 * The driver evaluates the method, sends requests that deviced must refuse, and then
 * works as the I2C controller of the node. It has no bus and serves no transfer, and it
 * touches no register of the device. The child has no driver either. The runner reads the
 * lines of this driver, and deviced's line that the child no longer waits.
 */

#include <ddk/convert/device.h>
#include <ddk/devices/acpi_evaluate.h>
#include <ddk/devices/bus.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <os/syslog.h>
#include <os/usched/job.h>
#include <stdlib.h>
#include <ctt_driver_service_server.h>

// How many integers TMNG returns, and what they are (pci_node_ssdt.py).
#define TIMING_VALUE_COUNT 3U

// deviced publishes the ACPI devices after the PCI functions. The driver waits this long
// before it enables the controller, so the child is seen waiting first.
#define ENABLE_DELAY_US (5U * 1000U * 1000U)

static const uint64_t g_timing[TIMING_VALUE_COUNT] = { 0x1B8, 0x24F, 0x1E };

/**
 * @brief How many checks ran, and how many of them had the wrong result.
 */
struct __CheckCounts {
    uint32_t Run;
    uint32_t Failed;
};

extern gracht_server_t* __crt_get_module_server(void);
struct ioset_event;

// Counts one check and logs a wrong result.
static void
__Expect(
    _InOut_ struct __CheckCounts* counts,
    _In_    const char*           name,
    _In_    oserr_t               status,
    _In_    oserr_t               expected)
{
    counts->Run++;
    if (status != expected) {
        counts->Failed++;
        ERROR("PCI ACPI node test: %s answered %u, expected %u", name, status, expected);
    }
}

// Evaluates an object of the node that takes no arguments.
static oserr_t
__Evaluate(
    _In_  uuid_t             deviceId,
    _In_  const char*        name,
    _Out_ DeviceAcpiCall_t*  call,
    _Out_ DeviceAcpiValue_t* result)
{
    oserr_t status;

    status = DeviceAcpiCallInitialize(call, name);
    if (status != OS_EOK) {
        ERROR("PCI ACPI node test: the request for %s could not be made: %u", name, status);
        return status;
    }
    return DeviceAcpiEvaluate(deviceId, call, result);
}

// Reads one integer of the package that TMNG returned.
static oserr_t
__ReadTiming(
    _In_  const DeviceAcpiValue_t* package,
    _In_  uint32_t                 index,
    _Out_ uint64_t*                value)
{
    DeviceAcpiValue_t element;
    oserr_t           status;

    status = DeviceAcpiValueElement(package, index, &element);
    if (status != OS_EOK) {
        ERROR("PCI ACPI node test: element %u of TMNG can't be read: %u", index, status);
        return status;
    }

    status = DeviceAcpiValueInteger(&element, value);
    if (status != OS_EOK) {
        ERROR("PCI ACPI node test: element %u of TMNG is no integer: %u", index, status);
    }
    return status;
}

// Evaluates TMNG and compares its three integers.
static void
__CheckTiming(
    _In_    uuid_t                deviceId,
    _InOut_ struct __CheckCounts* counts)
{
    DeviceAcpiCall_t  call;
    DeviceAcpiValue_t result;
    uint64_t          values[TIMING_VALUE_COUNT] = { 0 };
    oserr_t           status;

    status = __Evaluate(deviceId, "TMNG", &call, &result);
    __Expect(counts, "TMNG", status, OS_EOK);
    if (status != OS_EOK) {
        return;
    }

    for (uint32_t i = 0; i < TIMING_VALUE_COUNT; i++) {
        status = __ReadTiming(&result, i, &values[i]);
        __Expect(counts, "a value of TMNG", status == OS_EOK && values[i] != g_timing[i] ? OS_EPROTOCOL : status,
                 OS_EOK);
    }
    WARNING("PCI ACPI node test: TMNG returned %llu, %llu, %llu", (unsigned long long)values[0],
            (unsigned long long)values[1], (unsigned long long)values[2]);
}

// The checks, in the order a driver would meet them.
static void
__RunTest(
    _In_ uuid_t deviceId)
{
    struct __CheckCounts counts = { 0 };
    DeviceAcpiCall_t     call;
    DeviceAcpiValue_t    result;

    __CheckTiming(deviceId, &counts);
    __Expect(&counts, "_PS0", __Evaluate(deviceId, "_PS0", &call, &result), OS_EPERMISSIONS);
    __Expect(&counts, "a missing method", __Evaluate(deviceId, "TNON", &call, &result), OS_ENOENT);

    __Expect(&counts, "an enable before DevicePrepare",
             DeviceControllerEnable(deviceId, DEVICE_CONTROLLER_I2C), OS_EBUSY);
    __Expect(&counts, "DevicePrepare", DeviceSetStage(deviceId, DevicePrepare), OS_EOK);
    __Expect(&counts, "an enable as a GPIO controller",
             DeviceControllerEnable(deviceId, DEVICE_CONTROLLER_GPIO), OS_ENOTSUPPORTED);

    if (usched_job_sleep_us(ENABLE_DELAY_US) != 0) {
        ERROR("PCI ACPI node test: the wait before the enable failed");
    }
    __Expect(&counts, "the enable", DeviceControllerEnable(deviceId, DEVICE_CONTROLLER_I2C), OS_EOK);
    __Expect(&counts, "a second enable", DeviceControllerEnable(deviceId, DEVICE_CONTROLLER_I2C), OS_EEXISTS);
    __Expect(&counts, "DeviceStop of a controller", DeviceSetStage(deviceId, DeviceStop), OS_EBUSY);

    if (counts.Failed != 0) {
        ERROR("PCI ACPI node test: FAILED, %u of %u checks had the wrong result", counts.Failed, counts.Run);
        return;
    }
    WARNING("PCI ACPI node test: PASS, %u checks", counts.Run);
}

void
ctt_driver_register_device_invocation(
    _In_ struct gracht_message*   message,
    _In_ const struct sys_device* device)
{
    BusDevice_t*            busDevice;
    DeviceIdentification_t* identification;

    (void)message;
    busDevice = (BusDevice_t*)from_sys_device(device);
    if (busDevice == NULL) {
        ERROR("PCI ACPI node test: decoding the device failed");
        return;
    }

    __RunTest(busDevice->Base.Id);

    // The test is over, and nothing keeps a pointer to the device.
    identification = &busDevice->Base.Identification;
    free(identification->Description);
    free(identification->Manufacturer);
    free(identification->Product);
    free(identification->Revision);
    free(identification->Serial);
    free(busDevice);
}

oserr_t
OnLoad(void)
{
    if (gracht_server_register_protocol(__crt_get_module_server(), &ctt_driver_server_protocol) != 0) {
        ERROR("PCI ACPI node test: registering the driver protocol failed");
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
