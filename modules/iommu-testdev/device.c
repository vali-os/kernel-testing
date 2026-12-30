/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Checks that a device is QEMU's iommu-testdev, gives the driver its registers
 * and its DMA context, runs the cases and logs the final line.
 */

#include "cases.h"
#include "device.h"
#include "transfer.h"
#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include <os/device.h>

// Sets what the device may do on the bus (DEVICEMANAGER_IOCTL_* flags). deviced
// only turns bus mastering on for a driver that has an open DMA context.
static oserr_t
__ControlBus(
    _In_ BusDevice_t* device,
    _In_ unsigned int flags)
{
    struct OSIOCtlBusControl control = { .Flags = flags };
    oserr_t                  status;

    status = OSDeviceIOCtl(
        device->Base.Id,
        OSIOCTLREQUEST_BUS_CONTROL,
        &control,
        sizeof(control)
    );
    if (status != OS_EOK) {
        ERROR("IOMMU test device: bus control with flags 0x%x failed: %u", flags, status);
    }
    return status;
}

// Opens the DMA context, turns bus mastering on and runs the cases. The context
// is closed on every path.
static oserr_t
__RunWithDma(
    _In_  BusDevice_t*         device,
    _Out_ TestdevCaseCounts_t* countsOut)
{
    struct DMAContext* dma = NULL;
    oserr_t            status;
    oserr_t            closeStatus;

    // The device takes 64-bit addresses, so it has no limit of its own.
    status = DMAOpen(device->Base.Id, UINT64_MAX, &dma);
    if (status != OS_EOK) {
        ERROR("IOMMU test device: opening the DMA context failed: %u", status);
    } else {
        status = __ControlBus(device, DEVICEMANAGER_IOCTL_MMIO_ENABLE | DEVICEMANAGER_IOCTL_BUSMASTER_ENABLE);
        if (status == OS_EOK) {
            status = TestdevRunCases(&device->IoSpaces[0], dma, countsOut);
        }
    }

    // DMAOpen can fail and still return a context that only DMAClose accepts.
    closeStatus = DMAClose(&dma);
    if (closeStatus != OS_EOK) {
        ERROR("IOMMU test device: closing the DMA context failed: %u", closeStatus);
        return status != OS_EOK ? status : closeStatus;
    }
    return status;
}

// Runs the test on a device whose registers are acquired and logs the final
// line that the runner waits for.
static void
__RunTest(
    _In_ BusDevice_t* device)
{
    TestdevCaseCounts_t counts = { 0 };
    uint32_t            result;
    oserr_t             status;

    result = (uint32_t)DeviceIoRead(&device->IoSpaces[0], TESTDEV_REGISTER_RESULT, TESTDEV_REGISTER_SIZE);
    if (result != TESTDEV_RESULT_IDLE) {
        WARNING("IOMMU test device: device %u is left alone: its result register reads 0x%x, expected 0x%x",
                device->Base.Id, result, TESTDEV_RESULT_IDLE);
        return;
    }

    status = __RunWithDma(device, &counts);
    if (status != OS_EOK || counts.Failed != 0) {
        ERROR("IOMMU test device: FAILED, %u of %u cases had the wrong outcome, status %u",
              counts.Failed, counts.Run, status);
        return;
    }
    WARNING("IOMMU test device: PASS, %u cases", counts.Run);
}

void
TestdevTestDevice(
    _In_ BusDevice_t* device)
{
    oserr_t status;

    // The BARs are checked before any register is read, as a read can have an
    // effect on another device.
    if (!TestdevHasExpectedBars(device)) {
        WARNING("IOMMU test device: device %u is left alone: it does not have one memory BAR of %u bytes",
                device->Base.Id, TESTDEV_BAR_LENGTH);
        return;
    }

    status = __ControlBus(device, DEVICEMANAGER_IOCTL_MMIO_ENABLE);
    if (status != OS_EOK) {
        return;
    }

    status = DeviceIoAcquire(&device->IoSpaces[0]);
    if (status != OS_EOK) {
        ERROR("IOMMU test device: acquiring the registers of device %u failed: %u", device->Base.Id, status);
        return;
    }

    __RunTest(device);

    status = DeviceIoRelease(&device->IoSpaces[0]);
    if (status != OS_EOK) {
        ERROR("IOMMU test device: releasing the registers of device %u failed: %u", device->Base.Id, status);
    }
}
