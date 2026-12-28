/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Read-only board check of the display hardware (hvsprobe): the types and
 * functions that read and decode registers.
 *
 * The check reads registers and logs what it finds. It writes no device
 * register. The blocks it reads:
 * - The scaler (HVS). The scaler reads the images in memory and builds the
 *   picture from them. What it shows is described by a display list: a list
 *   of words in the scaler's own memory, one entry per image (a "plane"),
 *   ended by an end word. Each of the scaler's three channels makes one
 *   picture from its own list.
 * - The pixel valves. A pixel valve takes the picture of one channel and
 *   sends it out to HDMI with the timing of the display.
 * - On the BCM2712 (Pi 5 and Compute Module 5), the IOMMU units and their
 *   shared cache unit. An IOMMU unit translates the addresses a device uses
 *   into memory addresses. iommu4 sits in front of the scaler.
 *
 * Every register access goes through a HvsProbeReadFn that the caller
 * gives. On Vali it reads the mapped register window (main_vali.c). The
 * host test gives a register image instead. The functions here read only
 * the offsets listed in this header, each a register that Linux names, and
 * check every offset against the window length before the read, because a
 * read of an unknown register may change the state of the hardware.
 *
 * Nothing here includes a Vali header other than os/osdefs.h, so the host
 * test (testing/hvsprobe_test.py) compiles these files unchanged.
 *
 * Register names and values come from Linux (vc4_regs.h, vc4_plane.c,
 * vc4_hvs.c, bcm2712-iommu.c). The README of this directory lists the
 * source of each fact.
 */

#ifndef __HVSPROBE_H__
#define __HVSPROBE_H__

#include <os/osdefs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Every line starts with this prefix. A line is cut at HVSPROBE_LINE_BYTES,
// well below the 255 bytes the Vali system log keeps of a line.
#define HVSPROBE_PREFIX     "hvsprobe: "
#define HVSPROBE_LINE_BYTES 200U

/**
 * @brief Receives one finished line, without a line end. Vali logs it,
 * the host test keeps it.
 */
typedef void (*HvsProbeWriteFn)(void* context, const char* line);

/** @brief Where the lines go. */
struct HvsProbeLog {
    HvsProbeWriteFn Write;
    void*           Context;
};

/**
 * @brief Reads the 32-bit register at offset bytes from the start of one
 * register window. The caller of HvsProbe functions guarantees nothing about
 * the offset: the functions check it against the window length first.
 */
typedef uint32_t (*HvsProbeReadFn)(void* context, uint32_t offset);

/**
 * @brief One register window: the read function, its context, the window's
 * length in bytes and its physical address (only used in log lines).
 */
struct HvsProbeWindow {
    HvsProbeReadFn Read;
    void*          Context;
    uint64_t       Length;
    uint64_t       PhysicalBase;
};

/**
 * @brief Reads the register at offset of a window, if the window holds all
 * 4 bytes of it and the offset is a multiple of 4.
 *
 * @return true when the register was read. Nothing is read otherwise.
 */
__EXTERN bool
HvsProbeWindowRead(
    _In_  const struct HvsProbeWindow* window,
    _In_  uint32_t                     offset,
    _Out_ uint32_t*                    valueOut);

/** @brief What kind of block a device tree node is, from its compatible. */
enum HvsProbeNodeKind {
    HvsProbeNodeUnknown,
    // Scaler of the BCM2711 (Pi 4). Linux calls this generation 5.
    HvsProbeNodeScaler5,
    // Scaler of the BCM2712 (Pi 5, CM5). Linux calls this generation 6.
    HvsProbeNodeScaler6,
    HvsProbeNodePixelValve,
    HvsProbeNodeIommuUnit,
    HvsProbeNodeIommuCache
};

/**
 * @brief Finds the kind of a node from its compatible list.
 *
 * @param compatibles The node's compatible strings, each ended by a NUL byte.
 * @param length Length of the list in bytes.
 * @return The kind of the first string that names a known block, or
 *         HvsProbeNodeUnknown. A list whose last string has no NUL byte is
 *         only read up to that string.
 */
__EXTERN enum HvsProbeNodeKind
HvsProbeNodeKindFind(
    _In_ const char* compatibles,
    _In_ size_t      length);

/**
 * @brief Writes one line: the prefix, then the formatted text. Text past
 * HVSPROBE_LINE_BYTES is cut off.
 */
__EXTERN void
HvsProbeWrite(
    _In_ const struct HvsProbeLog* log,
    _In_ const char*               format,
    ...) __attribute__((format(printf, 2, 3)));

/////////////////////////////////////////////////////////////////////////////
// IOMMU units of the BCM2712 (iommu.c).
//
// Offsets in the unit's window of 0x80 bytes. Linux names every one of them
// in both drivers (bcm2712-iommu.c of the Raspberry Pi tree and of mainline).
// The unit holds more offsets (0x28, 0x2C, 0x3C to 0x7C), whose meaning is
// not known. They are never read.

#define HVSPROBE_IOMMU_WINDOW_BYTES   0x80U
#define HVSPROBE_IOMMU_CONTROL        0x00U // MMMU_CTRL
#define HVSPROBE_IOMMU_TABLE_BASE     0x04U // MMMU_PT_PA_BASE
#define HVSPROBE_IOMMU_HITS           0x08U // MMMU_HIT
#define HVSPROBE_IOMMU_MISSES         0x0CU // MMMU_MISS
#define HVSPROBE_IOMMU_STALLS         0x10U // MMMU_STALL
#define HVSPROBE_IOMMU_ADDRESS_CAP    0x14U // MMMU_ADDR_CAP
#define HVSPROBE_IOMMU_SHOOT_DOWN     0x18U // MMMU_SHOOT_DOWN
#define HVSPROBE_IOMMU_BYPASS_START   0x1CU // MMMU_BYPASS_START
#define HVSPROBE_IOMMU_BYPASS_END     0x20U // MMMU_BYPASS_END
#define HVSPROBE_IOMMU_MISC           0x24U // MMMU_MISC
#define HVSPROBE_IOMMU_DEFAULT_PAGE   0x30U // MMMU_ILLEGAL_ADR
#define HVSPROBE_IOMMU_VIOLATION      0x34U // MMMU_VIO_ADDR
#define HVSPROBE_IOMMU_DEBUG_INFO     0x38U // MMMU_DEBUG_INFO

// Bit 31 turns the address cap, the bypass range, the default page on. Bit
// 31 of the shoot down register reads 1 while a shoot down runs.
#define HVSPROBE_IOMMU_ENABLE_BIT     0x80000000U
// BYPASS_START bit 30 (downstream only): the bypass range is inverted.
#define HVSPROBE_IOMMU_INVERT_BIT     0x40000000U
// MISC bit 31: the unit uses one table level only.
#define HVSPROBE_IOMMU_SINGLE_TABLE   0x80000000U
// The value below the enable bit of ADDR_CAP, BYPASS_END and ILLEGAL_ADR.
// Linux never says how wide it is. The check takes bits 30:0.
#define HVSPROBE_IOMMU_VALUE_MASK     0x7FFFFFFFU

// MMMU_CTRL bits.
#define HVSPROBE_IOMMU_CTRL_ENABLE            (1U << 0)
#define HVSPROBE_IOMMU_CTRL_STATS_ENABLE      (1U << 1)
#define HVSPROBE_IOMMU_CTRL_TLB_CLEAR         (1U << 2)
#define HVSPROBE_IOMMU_CTRL_STATS_CLEAR       (1U << 3)
#define HVSPROBE_IOMMU_CTRL_TLB_CLEARING      (1U << 7)
#define HVSPROBE_IOMMU_CTRL_BYPASS            (1U << 8)
#define HVSPROBE_IOMMU_CTRL_PT_INVALID_EN     (1U << 16)
// Each kind of fault has four bits in a row: exception enable, interrupt
// enable, abort enable and the sticky flag the unit sets on such a fault.
#define HVSPROBE_IOMMU_CTRL_WRITE_VIOLATION   9U
#define HVSPROBE_IOMMU_CTRL_PT_INVALID        17U
#define HVSPROBE_IOMMU_CTRL_CAP_EXCEEDED      24U
#define HVSPROBE_IOMMU_CTRL_KNOWN             0x0F1F1F8FU

// MMMU_DEBUG_INFO fields.
#define HVSPROBE_IOMMU_INFO_VERSION(value)    ((value) & 0xFU)
#define HVSPROBE_IOMMU_INFO_VA_WIDTH(value)   (((value) >> 4) & 0xFU)
#define HVSPROBE_IOMMU_INFO_PA_WIDTH(value)   (((value) >> 8) & 0xFU)
#define HVSPROBE_IOMMU_INFO_BIG_WIDTH(value)  (((value) >> 12) & 0xFFU)
#define HVSPROBE_IOMMU_INFO_SUPER_WIDTH(value) (((value) >> 20) & 0xFFU)
#define HVSPROBE_IOMMU_INFO_BYPASS_4M         (1U << 28)
#define HVSPROBE_IOMMU_INFO_BYPASS            (1U << 29)
// The address cap counts in units of 256 MiB (1 << 28).
#define HVSPROBE_IOMMU_CAP_SHIFT      28U
// Table base and default page are page numbers of 4 KiB pages.
#define HVSPROBE_IOMMU_PAGE_SHIFT     12U

// The cache unit (iommuc) has one register Linux names, at offset 0: bit 0
// ENABLE, bit 1 FLUSH, bit 2 FLUSHING (reads 1 while a flush runs).
#define HVSPROBE_CACHE_CONTROL        0x00U
#define HVSPROBE_CACHE_ENABLE         0x1U
#define HVSPROBE_CACHE_FLUSH          0x2U
#define HVSPROBE_CACHE_FLUSHING       0x4U

/** @brief The registers of one IOMMU unit, as read. */
struct HvsProbeIommuRegisters {
    uint32_t Control;
    uint32_t TableBase;
    uint32_t Hits;
    uint32_t Misses;
    uint32_t Stalls;
    uint32_t AddressCap;
    uint32_t ShootDown;
    uint32_t BypassStart;
    uint32_t BypassEnd;
    uint32_t Misc;
    uint32_t DefaultPage;
    uint32_t Violation;
    uint32_t DebugInfo;
};

/**
 * @brief The fields of MMMU_DEBUG_INFO, a read-only description of the unit.
 * The big and super page sizes are 4 KiB shifted left by their width.
 */
struct HvsProbeIommuDebugInfo {
    uint32_t Version;
    uint32_t VirtualWidth;
    uint32_t PhysicalWidth;
    uint32_t BigPageWidth;
    uint32_t SuperPageWidth;
    bool     Bypass4M;
    bool     Bypass;
};

/**
 * @brief Gives the name the board trees use for a unit, from the physical
 * address of its window: iommu2, iommu4, iommu5 or iommuc. Any other
 * address gives "iommu".
 */
__EXTERN const char*
HvsProbeIommuName(
    _In_ uint64_t physicalBase);

/**
 * @brief Reads the registers of one IOMMU unit, the offsets listed above and
 * no other.
 *
 * @param window The unit's register window.
 * @param registers Receives the values.
 * @return true when the window holds every offset. Nothing is read
 *         otherwise.
 */
__EXTERN bool
HvsProbeIommuRead(
    _In_  const struct HvsProbeWindow*   window,
    _Out_ struct HvsProbeIommuRegisters* registers);

/** @brief Splits MMMU_DEBUG_INFO into its fields. */
__EXTERN void
HvsProbeIommuDecodeDebugInfo(
    _In_  uint32_t                       value,
    _Out_ struct HvsProbeIommuDebugInfo* info);

/** @brief Logs the registers of one unit, decoded, in seven lines. */
__EXTERN void
HvsProbeIommuDescribe(
    _In_ const struct HvsProbeLog*           log,
    _In_ const char*                         name,
    _In_ uint64_t                            physicalBase,
    _In_ const struct HvsProbeIommuRegisters* registers);

/**
 * @brief Reads register 0 of the cache unit and logs it in one line.
 * @return true when the window holds the register.
 */
__EXTERN bool
HvsProbeCacheDescribe(
    _In_ const struct HvsProbeLog*    log,
    _In_ const struct HvsProbeWindow* window);

/////////////////////////////////////////////////////////////////////////////
// Pixel valves (pixelvalve.c).
//
// Offsets in the pixel valve's window. Linux reads all of them in its
// register dump of a pixel valve (vc4_crtc.c). The window in the trees is
// 0x100 bytes.

#define HVSPROBE_PV_CONTROL           0x00U // PV_CONTROL
#define HVSPROBE_PV_VCONTROL          0x04U // PV_V_CONTROL
#define HVSPROBE_PV_HORZA             0x0CU // PV_HORZA: back porch, sync
#define HVSPROBE_PV_HORZB             0x10U // PV_HORZB: front porch, active
#define HVSPROBE_PV_VERTA             0x14U // PV_VERTA: back porch, sync
#define HVSPROBE_PV_VERTB             0x18U // PV_VERTB: front porch, active
#define HVSPROBE_PV_INTEN             0x24U // PV_INTEN
#define HVSPROBE_PV_STAT              0x2CU // PV_STAT
#define HVSPROBE_PV_HACT_ACT          0x30U // PV_HACT_ACT
#define HVSPROBE_PV_LAST_REGISTER     HVSPROBE_PV_HACT_ACT

// PV_CONTROL fields.
#define HVSPROBE_PV_CONTROL_EN           0x1U
#define HVSPROBE_PV_CONTROL_CLOCK_SHIFT  2U
#define HVSPROBE_PV_CONTROL_CLOCK_MASK   0x3U
#define HVSPROBE_PV_CONTROL_FORMAT_SHIFT 21U
#define HVSPROBE_PV_CONTROL_FORMAT_MASK  0x7U
// PV_V_CONTROL fields.
#define HVSPROBE_PV_VCONTROL_VIDEN       0x1U
#define HVSPROBE_PV_VCONTROL_CONTINUOUS  0x2U
#define HVSPROBE_PV_VCONTROL_INTERLACE   0x10U

/** @brief The registers of one pixel valve, as read. */
struct HvsProbePixelValveRegisters {
    uint32_t Control;
    uint32_t VControl;
    uint32_t HorzA;
    uint32_t HorzB;
    uint32_t VertA;
    uint32_t VertB;
    uint32_t ArchIrqStateEnable;
    uint32_t Status;
    uint32_t ActivePixels;
};

/**
 * @brief Reads the registers of one pixel valve, the offsets listed above
 * and no other.
 * @return true when the window holds every offset. Nothing is read
 *         otherwise.
 */
__EXTERN bool
HvsProbePixelValveRead(
    _In_  const struct HvsProbeWindow*        window,
    _Out_ struct HvsProbePixelValveRegisters* registers);

/** @brief Logs the registers of one pixel valve, decoded, in two lines. */
__EXTERN void
HvsProbePixelValveDescribe(
    _In_ const struct HvsProbeLog*                 log,
    _In_ uint64_t                                  physicalBase,
    _In_ const struct HvsProbePixelValveRegisters* registers);

/////////////////////////////////////////////////////////////////////////////
// The scaler (scaler.c).

// Both generations keep the display list memory at this offset of the
// scaler's window (SCALER5_DLIST_START).
#define HVSPROBE_SCALER_LIST_OFFSET   0x4000U
#define HVSPROBE_SCALER_CHANNELS      3U

// Generation 5 (BCM2711) registers.
#define HVSPROBE_HVS5_DISPCTRL        0x00U // bit 31: scaler enabled
#define HVSPROBE_HVS5_DISPID          0x08U
#define HVSPROBE_HVS5_DISPLIST0       0x20U // list start of channel 0, +4 per channel
#define HVSPROBE_HVS5_DISPLACT0       0x30U // active entry of channel 0, +4 per channel
#define HVSPROBE_HVS5_DISPCTRL0       0x40U // channel 0 control, +0x10 per channel
#define HVSPROBE_HVS5_DISPSTAT0       0x48U // channel 0 status, +0x10 per channel
#define HVSPROBE_HVS5_CHANNEL_STRIDE  0x10U
// List memory of generation 5: SCALER_DLIST_SIZE bytes (0x4000).
#define HVSPROBE_HVS5_LIST_WORDS      0x1000U

// Generation 6 (BCM2712) registers. The two chip steppings, C0 and D0,
// place the channel registers at different offsets. SCALER6_VERSION and
// SCALER6_CXM_SIZE are at the same offset on both.
#define HVSPROBE_HVS6_VERSION         0x00U // bits 7:0
#define HVSPROBE_HVS6_CXM_SIZE        0x04U // list memory size in words
#define HVSPROBE_HVS6_CONTROL         0x20U // bit 31: scaler enabled
#define HVSPROBE_HVS6_VERSION_C0      0x53U
#define HVSPROBE_HVS6_VERSION_D0      0x54U
#define HVSPROBE_HVS6C_CTRL0          0x30U
#define HVSPROBE_HVS6C_LPTRS          0x3CU
#define HVSPROBE_HVS6C_STATUS         0x44U
#define HVSPROBE_HVS6C_DL             0x48U
#define HVSPROBE_HVS6C_STRIDE         0x20U
#define HVSPROBE_HVS6D_CTRL0          0x100U
#define HVSPROBE_HVS6D_LPTRS          0x110U
#define HVSPROBE_HVS6D_STATUS         0x118U
#define HVSPROBE_HVS6D_DL             0x11CU
#define HVSPROBE_HVS6D_STRIDE         0x40U

// Words of a display list entry. These bits mean the same in both
// generations: bit 31 marks the end word, bit 30 a valid entry, bits 29:24
// hold the entry's length in words, bit 15 marks a plane shown at its own
// size (no scaling).
#define HVSPROBE_CTL0_END             0x80000000U
#define HVSPROBE_CTL0_VALID           0x40000000U
#define HVSPROBE_CTL0_SIZE_SHIFT      24U
#define HVSPROBE_CTL0_SIZE_MASK       0x3FU
#define HVSPROBE_CTL0_UNITY           0x00008000U

// At most this many entries of one list are walked and logged.
#define HVSPROBE_MAX_ENTRIES          16U
// At most this many words of an entry are logged as raw words.
#define HVSPROBE_RAW_WORDS            12U

/** @brief The generation of a scaler, which decides its registers. */
enum HvsProbeScalerGeneration {
    HvsProbeScalerGeneration5,
    HvsProbeScalerGeneration6C,
    HvsProbeScalerGeneration6D
};

/** @brief Whether something answered at the scaler's registers. */
enum HvsProbeScalerAnswer {
    // The registers read like a scaler of the expected generation.
    HvsProbeScalerAnswers,
    // Generation 6: the version is neither C0 nor D0. Generation 5: the
    // control and ID registers both read 0.
    HvsProbeScalerSilent,
    // The window is too small for the registers or for the list memory.
    HvsProbeScalerWindowTooSmall
};

/** @brief The mode of a scaler channel (Linux SCALER_DISPSTATX_MODE). */
enum HvsProbeChannelMode {
    HvsProbeChannelDisabled   = 0,
    HvsProbeChannelInit       = 1,
    HvsProbeChannelRun        = 2,
    HvsProbeChannelEndOfFrame = 3
};

/**
 * @brief One channel as read. ListStart is the word where the list the
 * walk follows starts: DISPLISTx on generation 5 and the active list of
 * DISPx_DL on generation 6, as Linux's own list dump does. ListOther is
 * DISPLACTx (generation 5) or the head of DISPx_LPTRS (generation 6), only
 * logged.
 */
struct HvsProbeChannel {
    uint32_t                 Control;
    uint32_t                 Status;
    uint32_t                 ListStart;
    uint32_t                 ListOther;
    bool                     Enabled;
    enum HvsProbeChannelMode Mode;
    uint32_t                 Width;
    uint32_t                 Height;
};

/** @brief The scaler's registers as read, and what they mean. */
struct HvsProbeScaler {
    enum HvsProbeScalerGeneration Generation;
    uint32_t                      Identity;
    uint32_t                      Control;
    bool                          Enabled;
    uint32_t                      ListWords;
    struct HvsProbeChannel        Channels[HVSPROBE_SCALER_CHANNELS];
};

/**
 * @brief Reads the scaler's registers.
 *
 * Generation 6 reads SCALER6_VERSION first and picks the C0 or D0 offsets
 * from it, as Linux does. The list memory holds SCALER6_CXM_SIZE words there,
 * cut to what the window holds.
 *
 * @param window The scaler's register window.
 * @param kind HvsProbeNodeScaler5 or HvsProbeNodeScaler6.
 * @param scaler Receives the registers. Only valid with HvsProbeScalerAnswers.
 * @return Whether a scaler answered.
 */
__EXTERN enum HvsProbeScalerAnswer
HvsProbeScalerRead(
    _In_  const struct HvsProbeWindow* window,
    _In_  enum HvsProbeNodeKind        kind,
    _Out_ struct HvsProbeScaler*       scaler);

/** @brief Logs the scaler and each channel, one line each. */
__EXTERN void
HvsProbeScalerDescribe(
    _In_ const struct HvsProbeLog*   log,
    _In_ uint64_t                    physicalBase,
    _In_ const struct HvsProbeScaler* scaler);

/** @brief How far a plane entry could be decoded. */
enum HvsProbePlaneDecode {
    // Single color plane RGB format: every field below is filled in.
    HvsProbePlaneDecoded,
    // A format with more than one color plane (YUV) or one not known: only
    // the control word and the raw words are known.
    HvsProbePlaneFormatNotDecoded,
    // The entry is shorter than the words the decode needs.
    HvsProbePlaneTooShort,
    // The entry's valid bit is clear.
    HvsProbePlaneNotValid
};

/**
 * @brief One entry of a display list. Pointer is the address the scaler
 * reads the image from. Generation 5 has 32 bits of it. Generation 6 has
 * 40: bits 7:0 of pointer word 0 and all of pointer word 1.
 */
struct HvsProbePlane {
    uint32_t                 Index;
    uint32_t                 Words;
    uint32_t                 Raw[HVSPROBE_RAW_WORDS];
    uint32_t                 RawCount;
    enum HvsProbePlaneDecode Decode;
    uint32_t                 Format;
    uint32_t                 Order;
    uint32_t                 Layout;
    bool                     Unity;
    uint32_t                 X;
    uint32_t                 Y;
    uint32_t                 Width;
    uint32_t                 Height;
    uint32_t                 Pitch;
    uint64_t                 Pointer;
    uint32_t                 BitsPerPixel;
};

/** @brief Why the walk of a list stopped. */
enum HvsProbeWalkEnd {
    // An entry started with the end word. This is the normal end.
    HvsProbeWalkEndWord,
    // The list memory ended before any end word.
    HvsProbeWalkNoEndWord,
    // An entry runs past the end of the list memory.
    HvsProbeWalkPastMemory,
    // An entry has length 0, so the next entry can't be found.
    HvsProbeWalkZeroLength,
    // More than HVSPROBE_MAX_ENTRIES entries.
    HvsProbeWalkTooManyEntries,
    // The list start lies outside the list memory.
    HvsProbeWalkStartOutside
};

/** @brief The result of walking one list. */
struct HvsProbeWalk {
    enum HvsProbeWalkEnd End;
    uint32_t             EndIndex;
    uint32_t             EntryCount;
    struct HvsProbePlane Entries[HVSPROBE_MAX_ENTRIES];
};

/**
 * @brief Walks the display list of one channel, from ListStart, and decodes
 * every entry.
 *
 * The walk is bounded: it reads only inside the list memory (ListWords
 * words from HVSPROBE_SCALER_LIST_OFFSET), at most HVSPROBE_MAX_ENTRIES
 * entries, and of each entry only words inside its own length.
 *
 * @param window The scaler's register window.
 * @param scaler The scaler as HvsProbeScalerRead found it.
 * @param channel The channel's index.
 * @param walk Receives the entries and why the walk stopped.
 */
__EXTERN void
HvsProbeScalerWalk(
    _In_  const struct HvsProbeWindow* window,
    _In_  const struct HvsProbeScaler* scaler,
    _In_  uint32_t                     channel,
    _Out_ struct HvsProbeWalk*         walk);

/** @brief Logs the entries of a walk and why it stopped. */
__EXTERN void
HvsProbeWalkDescribe(
    _In_ const struct HvsProbeLog*   log,
    _In_ enum HvsProbeScalerGeneration generation,
    _In_ uint32_t                    channel,
    _In_ const struct HvsProbeWalk*  walk);

/**
 * @brief The boot framebuffer's mode, as the kernel tells it to programs
 * (OSBootVideoDescriptor_t). The kernel does not tell its address.
 */
struct HvsProbeFramebufferMode {
    uint32_t Width;
    uint32_t Height;
    uint32_t Pitch;
    uint32_t BitsPerPixel;
};

/** @brief How a plane compares with the boot framebuffer's mode. */
enum HvsProbeModeMatch {
    HvsProbeModeMatches,
    HvsProbeModeSizeDiffers,
    HvsProbeModePitchDiffers,
    HvsProbeModeDepthDiffers,
    // The plane could not be decoded, so there is nothing to compare.
    HvsProbeModeNotDecoded
};

/**
 * @brief Compares a decoded plane's source size, pitch and bits per pixel
 * with the boot framebuffer's mode. A plane that was not decoded (its
 * Decode is not HvsProbePlaneDecoded, for example a format with more than
 * one color plane) is not compared and gives HvsProbeModeNotDecoded.
 */
__EXTERN enum HvsProbeModeMatch
HvsProbeModeCompare(
    _In_ const struct HvsProbePlane*           plane,
    _In_ const struct HvsProbeFramebufferMode* mode);

/** @brief Logs one line with the result of HvsProbeModeCompare. */
__EXTERN void
HvsProbeModeDescribe(
    _In_ const struct HvsProbeLog*            log,
    _In_ uint32_t                             channel,
    _In_ uint32_t                             entry,
    _In_ const struct HvsProbePlane*          plane,
    _In_ const struct HvsProbeFramebufferMode* mode,
    _In_ enum HvsProbeModeMatch               match);

#endif //!__HVSPROBE_H__
