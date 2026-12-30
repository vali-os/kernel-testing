/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Test driver for QEMU's iommu-testdev, built only with
 * VALI_IOMMU_TESTDEV_SELFTEST. testing/virtio_boot.py --iommu-testdev runs it.
 *
 * It asks the IOMMU in front of the device to refuse what it must refuse: an
 * address without a mapping, a write to memory the device may only read, and a
 * transfer to memory that was freed (cases.c). The same driver serves VT-d on
 * AMD64 and the SMMUv3 on AArch64. Without an IOMMU only the transfers that
 * stay inside memory of the driver run.
 *
 * The whole test runs when deviced registers the device. The runner reads one
 * line for each case and the final line. This file holds the entry points of the
 * module, and device.c holds the test of one device.
 */

#include "device.h"
#include <ddk/convert/device.h>
#include <ddk/devices/bus.h>
#include <os/syslog.h>
#include <stdlib.h>
#include <ctt_driver_service_server.h>

extern gracht_server_t* __crt_get_module_server(void);
struct ioset_event;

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
        ERROR("IOMMU test device: decoding the device failed");
        return;
    }

    TestdevTestDevice(busDevice);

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
        ERROR("IOMMU test device: registering the driver protocol failed");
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
