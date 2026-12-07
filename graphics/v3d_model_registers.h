/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __GRAPHICS_V3D_MODEL_REGISTERS_H__
#define __GRAPHICS_V3D_MODEL_REGISTERS_H__

/**
 * The V3D registers as the register model and the tests know them. They are
 * written down here on their own, from the hardware facts, and not taken
 * from the library's header (graphics/v3d_registers.h). A wrong offset or
 * bit in the library's header therefore makes the tests fail instead of
 * hiding on both sides. Offsets are bytes from the start of their block.
 */

// hub: identity.
#define MODEL_HUB_UIF_CONFIG 0x0004U
#define MODEL_HUB_IDENTITY1  0x000CU
#define MODEL_HUB_IDENTITY2  0x0010U
#define MODEL_HUB_IDENTITY3  0x0014U
// core0: identity.
#define MODEL_CORE_IDENTITY0 0x0000U
#define MODEL_CORE_IDENTITY1 0x0004U
#define MODEL_CORE_IDENTITY2 0x0008U

// Interrupt registers, at the same offsets in the hub and in core0.
#define MODEL_INT_STATUS      0x0050U
#define MODEL_INT_SET         0x0054U
#define MODEL_INT_CLEAR       0x0058U
#define MODEL_INT_MASK_STATUS 0x005CU
#define MODEL_INT_MASK_SET    0x0060U
#define MODEL_INT_MASK_CLEAR  0x0064U

// Core interrupt bits, and the three the library unmasks.
#define MODEL_CORE_INT_RENDER_DONE   0x1U
#define MODEL_CORE_INT_BINNING_DONE  0x2U
#define MODEL_CORE_INT_OUT_OF_MEMORY 0x4U
#define MODEL_CORE_INTERRUPTS        0x7U
// Hub interrupt bits: MMU address cap, invalid page, write violation.
#define MODEL_HUB_INT_MMU_CAP_EXCEEDED    0x08U
#define MODEL_HUB_INT_MMU_PAGE_INVALID    0x10U
#define MODEL_HUB_INT_MMU_WRITE_VIOLATION 0x20U
#define MODEL_HUB_INTERRUPTS              0x38U

// hub: MMU cache control. Bit 0 enable, bit 1 flush, bit 2 flushing.
#define MODEL_MMU_CACHE_CONTROL  0x1000U
#define MODEL_MMU_CACHE_ENABLE   0x1U
#define MODEL_MMU_CACHE_FLUSH    0x2U
#define MODEL_MMU_CACHE_FLUSHING 0x4U

// hub: MMU control.
#define MODEL_MMU_CONTROL                 0x1200U
#define MODEL_MMU_CONTROL_ENABLE          0x00000001U
#define MODEL_MMU_CONTROL_TLB_CLEAR       0x00000004U
#define MODEL_MMU_CONTROL_TLB_CLEARING    0x00000080U
#define MODEL_MMU_CONTROL_WRITE_VIOLATION 0x00001000U
#define MODEL_MMU_CONTROL_PAGE_INVALID    0x00100000U
#define MODEL_MMU_CONTROL_CAP_EXCEEDED    0x08000000U
#define MODEL_MMU_CONTROL_FAULTS          0x08101000U
// The value the library programs: enable (b0), write violation interrupt and
// abort (b10, b11), invalid entry check, interrupt and abort (b16, b18, b19),
// address cap interrupt and abort (b25, b26).
#define MODEL_MMU_CONTROL_SETUP           0x060D0C01U

#define MODEL_MMU_TABLE_BASE            0x1204U
#define MODEL_MMU_FAULT_CLIENT          0x122CU
#define MODEL_MMU_FAULT_CLIENT_SHIFT    5U
#define MODEL_MMU_ILLEGAL_ADDRESS       0x1230U
#define MODEL_MMU_ILLEGAL_ADDRESS_ENABLE 0x80000000U
#define MODEL_MMU_FAULT_ADDRESS         0x1234U
#define MODEL_MMU_DEBUG_INFO            0x1238U

// Page table entries: page number in bits 23:0, valid b28, writable b29.
#define MODEL_PAGE_SIZE      0x1000U
#define MODEL_PAGE_SHIFT     12U
#define MODEL_PTE_FRAME_MASK 0x00FFFFFFU
#define MODEL_PTE_VALID      0x10000000U
#define MODEL_PTE_WRITEABLE  0x20000000U

// core0: caches.
#define MODEL_CORE_SLICE_CACHE_CONTROL 0x0024U
#define MODEL_SLICE_CACHE_FLUSH_ALL    0x0F0F0F0FU
#define MODEL_CORE_L2T_CONTROL         0x0030U
#define MODEL_L2T_FLUSH                0x1U
#define MODEL_CORE_L2T_FLUSH_START     0x0034U
#define MODEL_CORE_L2T_FLUSH_END       0x0038U

// core0: command list executors.
#define MODEL_CLE_BINNING_CURRENT        0x0110U
#define MODEL_CLE_RENDER_CURRENT         0x0114U
#define MODEL_CLE_BINNING_RETURN         0x0118U
#define MODEL_CLE_RENDER_RETURN          0x011CU
#define MODEL_CLE_BINNING_TILE_STATE     0x015CU
#define MODEL_CLE_TILE_STATE_ENABLE      0x2U
#define MODEL_CLE_BINNING_START          0x0160U
#define MODEL_CLE_RENDER_START           0x0164U
#define MODEL_CLE_BINNING_END            0x0168U
#define MODEL_CLE_RENDER_END             0x016CU
#define MODEL_CLE_BINNING_TILE_MEMORY      0x0170U
#define MODEL_CLE_BINNING_TILE_MEMORY_SIZE 0x0174U

// core0: overflow memory of the binner.
#define MODEL_PTB_OVERFLOW_ADDRESS 0x0308U
#define MODEL_PTB_OVERFLOW_SIZE    0x030CU

// sms (7.1): reset path and power path, state in bits 3:0.
#define MODEL_SMS_RESET_CONTROL             0x0000U
#define MODEL_SMS_POWER_CONTROL             0x0400U
#define MODEL_SMS_STATE(v)                  ((v) & 0xFU)
#define MODEL_SMS_POWER_OFF                 0x40000000U
#define MODEL_SMS_CLEAR_POWER_OFF           0x20000000U
#define MODEL_SMS_RESET_REQUEST             0x4U
#define MODEL_SMS_STATE_IDLE                0x0U
#define MODEL_SMS_STATE_ISOLATING_FOR_RESET 0xAU
#define MODEL_SMS_STATE_RESETTING           0xBU
#define MODEL_SMS_STATE_POWER_OFF           0xDU

#endif
