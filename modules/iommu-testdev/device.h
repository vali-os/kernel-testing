/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The test of one device.
 */

#ifndef __IOMMU_TESTDEV_DEVICE_H__
#define __IOMMU_TESTDEV_DEVICE_H__

#include <ddk/devices/bus.h>
#include <os/osdefs.h>

/**
 * @brief Runs the whole test on one device and logs the final line.
 *
 * A device that is not iommu-testdev is left alone, with one log line. The
 * registers and the DMA context are released before the call returns. A failed
 * release is logged.
 *
 * @param device Device from deviced. The caller frees it after the call.
 */
__EXTERN void
TestdevTestDevice(
    _In_ BusDevice_t* device);

#endif //!__IOMMU_TESTDEV_DEVICE_H__
