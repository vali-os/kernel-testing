/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The transfers that the IOMMU test driver runs (docs/iommu-patch-5c5.md, K4).
 */

#ifndef __IOMMU_TESTDEV_CASES_H__
#define __IOMMU_TESTDEV_CASES_H__

#include <ddk/dma/dma.h>
#include <ddk/io.h>
#include <os/osdefs.h>

/** @brief Number of cases that ran and how many had the wrong outcome. */
typedef struct TestdevCaseCounts {
    unsigned int Run;
    unsigned int Failed;
} TestdevCaseCounts_t;

/**
 * @brief Runs the cases in their fixed order and logs one line for each transfer.
 *
 * There are five cases of one transfer each. A build with
 * TESTDEV_RESERVED_ADDRESS adds case 6, which has two transfers and counts once.
 * Behind an IOMMU all of them run. Without one the device writes to physical
 * memory, so only the two that stay inside memory of the driver run, and one
 * line names the others. Every buffer and mapping made here is released
 * before the call returns, unless the release itself fails.
 *
 * A case with the wrong outcome is counted, and the next one still runs.
 *
 * @param registers Acquired BAR0 of the device.
 * @param dma       Open DMA context of the device, with bus mastering on.
 * @param countsOut Receives the counts, also on failure.
 * @return OS_EOK if every case could run, or the error of the call that
 *         stopped the run. The failure is logged.
 */
__EXTERN oserr_t
TestdevRunCases(
    _In_  DeviceIo_t*          registers,
    _In_  struct DMAContext*   dma,
    _Out_ TestdevCaseCounts_t* countsOut);

#endif //!__IOMMU_TESTDEV_CASES_H__
