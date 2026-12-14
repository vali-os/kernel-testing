/**
 * Copyright, Philip Meulengracht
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
 * ARM SMMU Stage-2 Format Tests
 * Checks the stage 2 descriptor constants and the table format that SMMUv3
 * and MMU-500 give to the shared page table builder. Expected values are
 * written as numbers, decoded without the production masks.
 */

#include "../../kernel/arch/aarch64/smmu/stage2-format.h"
#include <assert.h>
#include <stdio.h>

// Checks the stage 2 descriptor constants against the Arm encoding.
static void
__TestDescriptors(void)
{
    uint64_t leaf = ARM_SMMU_S2_PAGE | ARM_SMMU_S2_WRITE | ARM_SMMU_S2_ACCESS_FLAG |
        ARM_SMMU_S2_INNER_SHAREABLE | ARM_SMMU_S2_NORMAL_WRITE_BACK | ARM_SMMU_S2_EXECUTE_NEVER;

    assert(ARM_SMMU_S2_LEVEL_COUNT == 4);
    assert(ARM_SMMU_S2_ADDRESS_LIMIT == 0x0000ffffffffffffULL);
    assert(ARM_SMMU_S2_ADDRESS_MASK == 0x0000fffffffff000ULL);
    assert(ARM_SMMU_S2_INVALID == 0 && ARM_SMMU_S2_TYPE_MASK == 3);
    assert(ARM_SMMU_S2_TABLE == 3 && ARM_SMMU_S2_PAGE == 3);
    assert(ARM_SMMU_S2_READ == 0x40 && ARM_SMMU_S2_WRITE == 0x80 && ARM_SMMU_S2_PERMISSION_MASK == 0xc0);
    assert(ARM_SMMU_S2_ACCESS_FLAG == 0x400 && ARM_SMMU_S2_EXECUTE_NEVER == 0x0040000000000000ULL);
    assert(ARM_SMMU_S2_SHAREABILITY_MASK == 0x300 && ARM_SMMU_S2_OUTER_SHAREABLE == 0x200);
    assert(ARM_SMMU_S2_INNER_SHAREABLE == 0x300 && ARM_SMMU_S2_MEMORY_MASK == 0x3c);
    assert(ARM_SMMU_S2_NORMAL_UNCACHED == 0x14 && ARM_SMMU_S2_NORMAL_WRITE_BACK == 0x3c);
    // MemAttr 0b0001: device memory (upper half 0), nGnRE (lower half 1).
    assert(ARM_SMMU_S2_DEVICE_NGNRE == 0x4);
    // WRITE alone grants no read permission. XN == 2 denies execution even
    // when the two-bit XN extension is present.
    assert(((leaf >> 6) & 3) == 2 && ((leaf >> 53) & 3) == 2);
    assert((leaf & 0x0000fffffffff000ULL) == 0);
    assert(leaf == 0x00400000000007bfULL);
    // The table memory pool of a unit holds 512 table pages of 4 KiB.
    assert(ARM_SMMU_MEMORY_POOL_SIZE == 512 * 4096);
}

// Checks one width pair: the level count, the start level (SL0 is 2 minus
// it), the root size as a page shift, and that the walk covers exactly
// inputBits when the root is joined.
static void
__CheckFormat(uint32_t inputBits, uint32_t outputBits, unsigned int levels, unsigned int rootLevel,
              unsigned int rootPageShift)
{
    const DMAIOMMUPageTableFormat_t* format = ArmSMMUStage2FormatGet(inputBits, outputBits);

    assert(format != NULL);
    assert(format->Levels == levels && format->RootPageShift == rootPageShift);
    assert(ArmSMMUStage2RootLevel(format) == rootLevel);
    if (rootPageShift != 0) {
        assert(12 + 9 * levels + rootPageShift == inputBits);
    }
}

// The rule of the architecture, with values written out by hand:
// - up to 39 input bits: 3 levels from level 1, a root of one page,
// - 40 and 42 bits with as many output bits: level 1 with a root of 2 and
//   8 joined pages (Arm does not allow a level 0 start there),
// - other sizes above 39 bits: 4 levels from level 0.
static void
__TestLevels(void)
{
    const DMAIOMMUPageTableFormat_t* three = ArmSMMUStage2FormatGet(39, 39);
    const DMAIOMMUPageTableFormat_t* four = ArmSMMUStage2FormatGet(48, 48);

    // The units SMMUv3 probes: input and output sizes are the same.
    __CheckFormat(32, 32, 3, 1, 0);
    __CheckFormat(36, 36, 3, 1, 0);
    __CheckFormat(39, 39, 3, 1, 0);
    __CheckFormat(40, 40, 3, 1, 1);
    __CheckFormat(42, 42, 3, 1, 3);
    __CheckFormat(44, 44, 4, 0, 0);
    __CheckFormat(48, 48, 4, 0, 0);

    // MMU-500 units can have other output sizes. A level 0 start depends on
    // the output size, not the input size.
    __CheckFormat(40, 44, 4, 0, 0);
    __CheckFormat(42, 48, 4, 0, 0);
    __CheckFormat(36, 40, 3, 1, 0);
    __CheckFormat(40, 42, 3, 1, 1);
    // 32 and 36 output bits keep the level 0 start for wider device
    // addresses, as Linux does.
    __CheckFormat(48, 32, 4, 0, 0);
    __CheckFormat(48, 36, 4, 0, 0);

    // Without a level 0 start, device addresses are no wider than the output
    // addresses. With one, the walk reaches 48 bits.
    assert(ArmSMMUStage2InputBitsLimit(40) == 40 && ArmSMMUStage2InputBitsLimit(42) == 42);
    assert(ArmSMMUStage2InputBitsLimit(32) == 48 && ArmSMMUStage2InputBitsLimit(36) == 48);
    assert(ArmSMMUStage2InputBitsLimit(44) == 48 && ArmSMMUStage2InputBitsLimit(48) == 48);
    assert(ArmSMMUStage2FormatGet(41, 40) == NULL && ArmSMMUStage2FormatGet(44, 42) == NULL);
    assert(ArmSMMUStage2FormatGet(48, 40) == NULL && ArmSMMUStage2FormatGet(49, 48) == NULL);

    // The SL0 field of a translation control register is 2 minus the start
    // level: 1 for level 1, 2 for level 0.
    assert(2U - ArmSMMUStage2RootLevel(three) == 1 && 2U - ArmSMMUStage2RootLevel(four) == 2);
    assert(2U - ArmSMMUStage2RootLevel(ArmSMMUStage2FormatGet(40, 40)) == 1);

    // Every format shares the entry callbacks, because Arm uses the same
    // descriptors at every level and in a joined root.
    assert(three->EncodeTable == four->EncodeTable && three->EncodeLeaf == four->EncodeLeaf);
    assert(three->IsTable == four->IsTable && three->GetAddress == four->GetAddress);
    assert(ArmSMMUStage2FormatGet(42, 42)->EncodeTable == four->EncodeTable);
    assert(ArmSMMUStage2FormatGet(42, 42)->GetAddress == four->GetAddress);
}

// Table descriptors: type 3 with the table address in bits [47:12], the same
// at every level above the leaf.
static void
__TestTables(void)
{
    const DMAIOMMUPageTableFormat_t* format = ArmSMMUStage2FormatGet(48, 48);
    unsigned int                     level;

    for (level = 0; level < 3; level++) {
        assert(format->EncodeTable(0x40001000ULL, level) == 0x40001003ULL);
        assert(format->EncodeTable(0x0000fffffffff000ULL, level) == 0x0000fffffffff003ULL);
        assert(format->IsTable(0x40001003ULL, level));
        assert(!format->IsTable(0, level));
        assert(!format->IsTable(0x40001001ULL, level));
        assert(!format->IsTable(0x40001002ULL, level));
    }

    // Only bits [47:12] hold the address. Attribute bits above and below it
    // are dropped.
    assert(format->GetAddress(0x40001003ULL) == 0x40001000ULL);
    assert(format->GetAddress(0xfff0123456789fffULL) == 0x0000123456789000ULL);
}

// Page descriptors: type 3, normal write-back memory (0x3c), outer shareable
// (0x200), the access flag (0x400) and execute never (bit 54). Reads (bit 6)
// for DMAToDevice, writes (bit 7) for DMAFromDevice, both for bidirectional.
// These RAM leaves are the values from before page kinds existed.
static void
__TestLeaves(void)
{
    const DMAIOMMUPageTableFormat_t* format = ArmSMMUStage2FormatGet(39, 39);

    assert(format->EncodeLeaf(0x80000000ULL, DMAToDevice, DMAIOMMUPageRam) == 0x004000008000067fULL);
    assert(format->EncodeLeaf(0x80000000ULL, DMAFromDevice, DMAIOMMUPageRam) == 0x00400000800006bfULL);
    assert(format->EncodeLeaf(0x80000000ULL, DMABidirectional, DMAIOMMUPageRam) == 0x00400000800006ffULL);
    assert(format->EncodeLeaf(0x0000fffffffff000ULL, DMABidirectional, DMAIOMMUPageRam) == 0x0040fffffffff6ffULL);
}

// Device register pages differ from RAM pages only in the memory type:
// Device-nGnRE (0x4) in place of write-back (0x3c). The doorbell of a GICv3
// ITS on QEMU virt (0x8090000) and on the Zenbook A16 (0x17050000), written
// by the device only.
static void
__TestDeviceRegisterLeaves(void)
{
    const DMAIOMMUPageTableFormat_t* format = ArmSMMUStage2FormatGet(48, 48);
    uint64_t                         leaf;

    assert(format->EncodeLeaf(0x8090000ULL, DMAFromDevice, DMAIOMMUPageDeviceRegister) == 0x0040000008090687ULL);
    assert(format->EncodeLeaf(0x17050000ULL, DMAFromDevice, DMAIOMMUPageDeviceRegister) == 0x0040000017050687ULL);
    assert(format->EncodeLeaf(0x80000000ULL, DMAToDevice, DMAIOMMUPageDeviceRegister) == 0x0040000080000647ULL);
    assert(format->EncodeLeaf(0x80000000ULL, DMABidirectional, DMAIOMMUPageDeviceRegister) == 0x00400000800006c7ULL);

    // Decoded by hand: MemAttr [5:2] is 1, S2AP [7:6] is write only, SH [9:8]
    // is outer shareable, the access flag is set and XN [54:53] is 2.
    leaf = format->EncodeLeaf(0x8090000ULL, DMAFromDevice, DMAIOMMUPageDeviceRegister);
    assert(((leaf >> 2) & 0xf) == 1 && ((leaf >> 6) & 3) == 2 && ((leaf >> 8) & 3) == 2);
    assert(((leaf >> 10) & 1) == 1 && ((leaf >> 53) & 3) == 2 && (leaf & 3) == 3);
    assert((leaf & 0x0000fffffffff000ULL) == 0x8090000ULL);
}

int main(void)
{
    __TestDescriptors();
    __TestLevels();
    __TestTables();
    __TestLeaves();
    __TestDeviceRegisterLeaves();
    puts("Arm SMMU stage-2 format: descriptors, levels, table entries, RAM and device register leaves passed");
    return 0;
}
