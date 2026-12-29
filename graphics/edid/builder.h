/**
 * Copyright 2026, Philip Meulengracht
 *
 * Builds EDID blocks byte by byte for the tests. The blocks of real monitors hold
 * serial numbers, so only one real EDID is here. Its serial field holds a date.
 */

#ifndef __EDID_TEST_BUILDER_H__
#define __EDID_TEST_BUILDER_H__

#include <ddk/edid/edid.h>

// Descriptor tags of block 0.
#define TEST_TAG_NAME              0xFCU
#define TEST_TAG_LIMITS            0xFDU
#define TEST_TAG_STANDARD          0xFAU
#define TEST_TAG_ESTABLISHED_THREE 0xF7U

// Flags of a detailed timing: separate digital sync, and the polarity bits.
#define TEST_SYNC_SEPARATE 0x18U
#define TEST_SYNC_V_HIGH   0x04U
#define TEST_SYNC_H_HIGH   0x02U
#define TEST_INTERLACED    0x80U
#define TEST_STEREO        0x20U

/** @brief The values of a detailed timing, in the units of the EDID. */
struct TestDetailed {
    uint32_t Clock10Khz;
    uint32_t HActive;
    uint32_t HBlank;
    uint32_t HFrontPorch;
    uint32_t HSyncWidth;
    uint32_t VActive;
    uint32_t VBlank;
    uint32_t VFrontPorch;
    uint32_t VSyncWidth;
    uint32_t WidthMm;
    uint32_t HeightMm;
    uint8_t  Flags;
};

// 1920x1080 at 60 Hz, which is also video code 16.
extern const struct TestDetailed g_test1080p60;
// 2560x1440 at 60 Hz with short pauses, 241.5 MHz.
extern const struct TestDetailed g_test1440p60;

// The EDID of an HDMI capture device that names itself "HDMI TO USB", as a board
// read it on 2026-12-23. EDID 1.3 with one CTA block. Two of its standard timings
// are no real modes (6E C0 and 01 00), and one data block lists video codes for
// YCbCr 4:2:0 colour only (E5 0E), which the library must not take as modes.
#define TEST_HDMI_TO_USB_BLOCKS 2U
extern const uint8_t g_testHdmiToUsb[TEST_HDMI_TO_USB_BLOCKS * EDID_BLOCK_BYTES];

/** @brief A block 0 with valid header and version, no modes and no extensions. */
void TestBaseBlock(uint8_t* block, uint8_t revision);

/** @brief A CTA block of revision 3 without data blocks and timings. */
void TestCtaBlock(uint8_t* block);

/** @brief Writes a detailed timing at an offset of a block. */
void TestWriteDetailed(uint8_t* block, uint32_t offset, const struct TestDetailed* timing);

/** @brief Writes a descriptor with a tag at an offset. The content starts at byte 5. */
void TestWriteDescriptor(uint8_t* block, uint32_t offset, uint8_t tag, const uint8_t* content, uint32_t length);

/** @brief Appends a data block to a CTA block and moves the timing offset. */
void TestAddDataBlock(uint8_t* block, uint8_t kind, const uint8_t* content, uint32_t length);

/** @brief Writes a standard timing at an offset. shape is 0 to 3. */
void TestWriteStandard(uint8_t* block, uint32_t offset, uint32_t width, uint32_t shape, uint32_t refreshHz);

/** @brief Sets the last byte so that the block sums to 0. */
void TestSeal(uint8_t* block);

/** @brief Finds a mode by size and rate in mHz, or returns NULL. */
const EdidMode_t* TestFindMode(const EdidMonitor_t* monitor, uint32_t width, uint32_t height, uint32_t millihertz);

/**
 * @brief Parses a copy of the blocks that ends exactly where they end, so ASan
 * sees every read past them.
 */
oserr_t TestParse(const uint8_t* blocks, uint32_t count, EdidMonitor_t* monitorOut);

#endif //!__EDID_TEST_BUILDER_H__
