/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Register access and one transfer of QEMU's iommu-testdev (see transfer.h).
 */

#include "transfer.h"
#include <ddk/utils.h>
#include <os/barrier.h>

static oserr_t
__WriteRegister(
    _In_ DeviceIo_t* registers,
    _In_ size_t      offset,
    _In_ uint32_t    value)
{
    oserr_t status;

    status = DeviceIoWrite(registers, offset, value, TESTDEV_REGISTER_SIZE);
    if (status != OS_EOK) {
        ERROR("__WriteRegister: writing 0x%x to register 0x%x failed: %u",
              value, (unsigned int)offset, status);
    }
    return status;
}

bool
TestdevHasExpectedBars(
    _In_ const BusDevice_t* device)
{
    const DeviceIo_t* registers = &device->IoSpaces[0];

    if (registers->Type != DeviceIoMemoryBased || registers->Access.Memory.Length != TESTDEV_BAR_LENGTH) {
        return false;
    }

    for (int i = 1; i < DEVICEMANAGER_MAX_IOSPACES; i++) {
        if (device->IoSpaces[i].Type != DeviceIoInvalid) {
            return false;
        }
    }
    return true;
}

oserr_t
TestdevSetPhysicalAddress(
    _In_ DeviceIo_t* registers,
    _In_ uint64_t    physicalAddress)
{
    oserr_t status;

    status = __WriteRegister(registers, TESTDEV_REGISTER_PHYSICAL_LOW, (uint32_t)physicalAddress);
    if (status != OS_EOK) {
        return status;
    }
    return __WriteRegister(registers, TESTDEV_REGISTER_PHYSICAL_HIGH, (uint32_t)(physicalAddress >> 32));
}

oserr_t
TestdevTransfer(
    _In_  DeviceIo_t* registers,
    _In_  uint64_t    deviceAddress,
    _In_  uint32_t    length,
    _Out_ uint32_t*   resultOut)
{
    oserr_t status;

    status = __WriteRegister(registers, TESTDEV_REGISTER_ADDRESS_LOW, (uint32_t)deviceAddress);
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteRegister(registers, TESTDEV_REGISTER_ADDRESS_HIGH, (uint32_t)(deviceAddress >> 32));
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteRegister(registers, TESTDEV_REGISTER_LENGTH, length);
    if (status != OS_EOK) {
        return status;
    }

    status = __WriteRegister(registers, TESTDEV_REGISTER_DOORBELL, TESTDEV_DOORBELL_ARM);
    if (status != OS_EOK) {
        return status;
    }

    // The read of the trigger register runs the whole transfer. The first
    // barrier makes earlier CPU writes to the buffer visible before it, and
    // the second keeps later CPU reads of the buffer behind it.
    dma_mb();
    (void)DeviceIoRead(registers, TESTDEV_REGISTER_TRIGGER, TESTDEV_REGISTER_SIZE);
    *resultOut = (uint32_t)DeviceIoRead(registers, TESTDEV_REGISTER_RESULT, TESTDEV_REGISTER_SIZE);
    dma_mb();
    return OS_EOK;
}

enum TestdevOutcome
TestdevGetOutcome(
    _In_ uint32_t result)
{
    switch (result) {
        case TESTDEV_RESULT_WRITE_REFUSED:
            return TestdevOutcomeRefused;

        // The device got to its second step, so its write went through. What the
        // second step found only matters after TestdevSetPhysicalAddress. Without
        // that call it looks at physical address 0.
        case TESTDEV_RESULT_SUCCESS:
        case TESTDEV_RESULT_READ_FAILED:
        case TESTDEV_RESULT_MISMATCH:
            return TestdevOutcomeWritten;

        default:
            return TestdevOutcomeNotRun;
    }
}

bool
TestdevHoldsPattern(
    _In_ const uint8_t* data,
    _In_ size_t         length)
{
    for (size_t i = 0; i < length; i++) {
        if (data[i] != (uint8_t)(TESTDEV_PATTERN >> ((i % sizeof(uint32_t)) * 8))) {
            return false;
        }
    }
    return true;
}
