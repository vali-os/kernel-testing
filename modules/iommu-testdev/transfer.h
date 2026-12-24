/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Registers of QEMU's iommu-testdev and one transfer of the device.
 *
 * The device exists only to test an IOMMU. For one transfer the driver writes
 * a device address and a length, arms the device and reads the trigger
 * register. During that read the device writes a pattern to the device address,
 * through the IOMMU. It then reads the same number of bytes from a physical
 * address, without the IOMMU, and compares them with the pattern.
 *
 * A driver of Vali never gets a physical address, so the driver leaves that
 * address at 0 and does not use the comparison. The one exception is case 6 of
 * cases.c, whose physical address is set when the driver is built. The device
 * writes first and reads afterwards. The result "write refused" can therefore
 * only come from the IOMMU, and every result of the second step means that the
 * write went through.
 *
 * Specification: https://www.qemu.org/docs/master/specs/iommu-testdev.html
 */

#ifndef __IOMMU_TESTDEV_TRANSFER_H__
#define __IOMMU_TESTDEV_TRANSFER_H__

#include <ddk/devices/bus.h>
#include <ddk/io.h>
#include <os/osdefs.h>

// Registers in BAR0. All are 32 bits wide.
#define TESTDEV_REGISTER_TRIGGER      0x00 // A read runs the armed transfer.
#define TESTDEV_REGISTER_ADDRESS_LOW  0x04 // Bits 31:0 of the device address.
#define TESTDEV_REGISTER_ADDRESS_HIGH 0x08 // Bits 63:32 of the device address.
#define TESTDEV_REGISTER_LENGTH       0x0C // Length of the transfer in bytes.
#define TESTDEV_REGISTER_RESULT       0x10 // One of the TESTDEV_RESULT_* values.
#define TESTDEV_REGISTER_DOORBELL     0x14 // Bit 0 arms the next transfer.
// The physical address of the comparison, 0 after a reset.
#define TESTDEV_REGISTER_PHYSICAL_LOW  0x1C // Bits 31:0.
#define TESTDEV_REGISTER_PHYSICAL_HIGH 0x20 // Bits 63:32.
#define TESTDEV_REGISTER_SIZE         4

// Not used: the attributes of the write (0x18, the reset value is right).

#define TESTDEV_DOORBELL_ARM 0x1

// Length of BAR0.
#define TESTDEV_BAR_LENGTH 0x1000

// Values of the result register.
#define TESTDEV_RESULT_SUCCESS       0x00000000U
#define TESTDEV_RESULT_IDLE          0xFFFFFFFFU // Nothing was armed since the reset.
#define TESTDEV_RESULT_BUSY          0xFFFFFFFEU // Armed, and the trigger was not read yet.
#define TESTDEV_RESULT_BAD_LENGTH    0xDEAD0001U
#define TESTDEV_RESULT_WRITE_REFUSED 0xDEAD0002U
#define TESTDEV_RESULT_READ_FAILED   0xDEAD0003U // The read from the physical address failed.
#define TESTDEV_RESULT_MISMATCH      0xDEAD0004U // The bytes at the physical address differ.
#define TESTDEV_RESULT_NOT_ARMED     0xDEAD0005U
#define TESTDEV_RESULT_BAD_ATTRIBUTE 0xDEAD0006U

// The device fills the memory with this value, lowest byte first.
#define TESTDEV_PATTERN 0x12345678U

/** @brief What a result says about the write of the device. */
enum TestdevOutcome {
    // The IOMMU refused the write.
    TestdevOutcomeRefused,
    // The write went through. Whether it reached the right memory is for the
    // caller to check.
    TestdevOutcomeWritten,
    // The device did not run the transfer, so the IOMMU was not asked.
    TestdevOutcomeNotRun
};

/**
 * @brief Tells whether the device has the BARs of iommu-testdev: one memory BAR
 * of 4 KiB and nothing else. QEMU's pci-testdev has the same vendor and device
 * ID and a second BAR with I/O ports. Reads no register.
 *
 * @param device Device from deviced.
 * @return true if the BARs match.
 */
__EXTERN bool
TestdevHasExpectedBars(
    _In_ const BusDevice_t* device);

/**
 * @brief Sets the physical address that the device compares with the pattern
 * after each write. It stays set until the next call.
 *
 * With the right address, only TESTDEV_RESULT_SUCCESS means that the write
 * reached that memory.
 *
 * @param registers       Acquired BAR0 of the device.
 * @param physicalAddress Physical address of the first byte of the transfer.
 * @return OS_EOK, or the error of the register write that failed.
 */
__EXTERN oserr_t
TestdevSetPhysicalAddress(
    _In_ DeviceIo_t* registers,
    _In_ uint64_t    physicalAddress);

/**
 * @brief Runs one transfer. The device writes the pattern before this call
 * returns, or the IOMMU refuses the write.
 *
 * @param registers     Acquired BAR0 of the device.
 * @param deviceAddress Address the device writes to. May be one that the IOMMU
 *                      must refuse. Without an IOMMU it is a physical address.
 * @param length        Number of bytes.
 * @param resultOut     Receives the result register. Unchanged on failure.
 * @return OS_EOK if the registers were written, whatever the result says, or
 *         the error of the register write that failed.
 */
__EXTERN oserr_t
TestdevTransfer(
    _In_  DeviceIo_t* registers,
    _In_  uint64_t    deviceAddress,
    _In_  uint32_t    length,
    _Out_ uint32_t*   resultOut);

/**
 * @brief Tells what a result says about the write of the device.
 *
 * @param result Value of the result register after a transfer.
 * @return The outcome. A value that is not known gives TestdevOutcomeNotRun.
 */
__EXTERN enum TestdevOutcome
TestdevGetOutcome(
    _In_ uint32_t result);

/**
 * @brief Tells whether memory holds the pattern of the device.
 *
 * @param data   CPU view of the memory, from the first byte of a transfer.
 * @param length Number of bytes to compare.
 * @return true if every byte matches.
 */
__EXTERN bool
TestdevHoldsPattern(
    _In_ const uint8_t* data,
    _In_ size_t         length);

#endif //!__IOMMU_TESTDEV_TRANSFER_H__
