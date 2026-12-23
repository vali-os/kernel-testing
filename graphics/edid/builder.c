/**
 * Copyright 2026, Philip Meulengracht
 *
 * Builds EDID blocks byte by byte for the tests, and holds the blocks of one
 * real screen.
 */

#include "builder.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

const struct TestDetailed g_test1080p60 = {
    14850U, 1920U, 280U, 88U, 44U, 1080U, 45U, 4U, 5U, 531U, 299U,
    TEST_SYNC_SEPARATE | TEST_SYNC_V_HIGH | TEST_SYNC_H_HIGH
};

const struct TestDetailed g_test1440p60 = {
    24150U, 2560U, 160U, 48U, 32U, 1440U, 41U, 3U, 5U, 597U, 336U,
    TEST_SYNC_SEPARATE | TEST_SYNC_H_HIGH
};

const uint8_t g_testHdmiToUsb[TEST_HDMI_TO_USB_BLOCKS * EDID_BLOCK_BYTES] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x21, 0x57, 0x30, 0x21, 0x0A, 0x66, 0x34, 0x01,
    0x31, 0x1F, 0x01, 0x03, 0x80, 0x3C, 0x22, 0x78, 0x02, 0x28, 0x95, 0xA7, 0x55, 0x4E, 0xA3, 0x26,
    0x0F, 0x50, 0x54, 0x21, 0x08, 0x00, 0x81, 0x00, 0x81, 0x40, 0x81, 0x80, 0x6E, 0xC0, 0x95, 0x00,
    0xA9, 0xC0, 0xD1, 0xC0, 0x01, 0x00, 0x02, 0x3A, 0x80, 0x18, 0x71, 0x38, 0x2D, 0x40, 0x58, 0x2C,
    0x45, 0x00, 0xC4, 0x8E, 0x21, 0x00, 0x00, 0x1E, 0x01, 0x1D, 0x00, 0x72, 0x51, 0xD0, 0x1E, 0x20,
    0x6E, 0x28, 0x55, 0x00, 0x55, 0x50, 0x21, 0x00, 0x00, 0x1E, 0x00, 0x00, 0x00, 0xFD, 0x00, 0x17,
    0x55, 0x1E, 0x64, 0x1E, 0x00, 0x0A, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xFC,
    0x00, 0x48, 0x44, 0x4D, 0x49, 0x20, 0x54, 0x4F, 0x20, 0x55, 0x53, 0x42, 0x0A, 0x20, 0x01, 0x54,

    0x02, 0x03, 0x2F, 0x71, 0x54, 0x01, 0x02, 0x03, 0x04, 0x10, 0x11, 0x12, 0x13, 0x1E, 0x22, 0x3E,
    0x4B, 0x45, 0x4C, 0x5F, 0x64, 0x21, 0x22, 0x3C, 0x3D, 0x23, 0x09, 0x07, 0x07, 0x83, 0x01, 0x00,
    0x00, 0x67, 0x03, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x3C, 0xE5, 0x0E, 0x61, 0x60, 0x66, 0x65, 0x8C,
    0x0A, 0xD0, 0x8A, 0x20, 0xE0, 0x2D, 0x10, 0x10, 0x3E, 0x96, 0x00, 0xC4, 0x8E, 0x21, 0x00, 0x00,
    0x18, 0x8C, 0x0A, 0xD0, 0x90, 0x20, 0x40, 0x31, 0x20, 0x0C, 0x40, 0x55, 0x00, 0xC4, 0x8E, 0x21,
    0x00, 0x00, 0x18, 0x4E, 0x1F, 0x00, 0x80, 0x51, 0x00, 0x1E, 0x30, 0x40, 0x80, 0x37, 0x00, 0xC4,
    0x8E, 0x21, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x72
};

void
TestBaseBlock(uint8_t* block, uint8_t revision)
{
    memset(block, 0, EDID_BLOCK_BYTES);
    memset(&block[1], 0xFF, 6);
    block[18] = 1;
    block[19] = revision;
    block[20] = 0x80; // Digital input.
    block[24] = 0x02; // The first detailed timing is the preferred mode.
    memset(&block[38], 0x01, 16); // No standard timings.
    for (uint32_t i = 0; i < 4; i++) {
        block[54 + i * 18 + 3] = 0x10; // An empty descriptor.
    }
}

void
TestCtaBlock(uint8_t* block)
{
    memset(block, 0, EDID_BLOCK_BYTES);
    block[0] = 0x02;
    block[1] = 3;
    block[2] = 4;
}

void
TestWriteDetailed(uint8_t* block, uint32_t offset, const struct TestDetailed* timing)
{
    uint8_t* bytes = &block[offset];

    assert(offset + 18 <= 127);
    memset(bytes, 0, 18);
    bytes[0] = (uint8_t)timing->Clock10Khz;
    bytes[1] = (uint8_t)(timing->Clock10Khz >> 8);
    bytes[2] = (uint8_t)timing->HActive;
    bytes[3] = (uint8_t)timing->HBlank;
    bytes[4] = (uint8_t)(((timing->HActive >> 8) << 4) | (timing->HBlank >> 8));
    bytes[5] = (uint8_t)timing->VActive;
    bytes[6] = (uint8_t)timing->VBlank;
    bytes[7] = (uint8_t)(((timing->VActive >> 8) << 4) | (timing->VBlank >> 8));
    bytes[8] = (uint8_t)timing->HFrontPorch;
    bytes[9] = (uint8_t)timing->HSyncWidth;
    bytes[10] = (uint8_t)((timing->VFrontPorch << 4) | (timing->VSyncWidth & 0xF));
    bytes[11] = (uint8_t)(((timing->HFrontPorch >> 8) << 6) | ((timing->HSyncWidth >> 8) << 4) |
                          ((timing->VFrontPorch >> 4) << 2) | (timing->VSyncWidth >> 4));
    bytes[12] = (uint8_t)timing->WidthMm;
    bytes[13] = (uint8_t)timing->HeightMm;
    bytes[14] = (uint8_t)(((timing->WidthMm >> 8) << 4) | (timing->HeightMm >> 8));
    bytes[17] = timing->Flags;
}

void
TestWriteDescriptor(uint8_t* block, uint32_t offset, uint8_t tag, const uint8_t* content, uint32_t length)
{
    assert(offset + 18 <= 127 && length <= 13);
    memset(&block[offset], 0, 18);
    block[offset + 3] = tag;
    memcpy(&block[offset + 5], content, length);
}

void
TestAddDataBlock(uint8_t* block, uint8_t kind, const uint8_t* content, uint32_t length)
{
    uint32_t offset = block[2];

    assert(length <= 31 && offset + 1 + length <= 127);
    block[offset] = (uint8_t)((kind << 5) | length);
    memcpy(&block[offset + 1], content, length);
    block[2] = (uint8_t)(offset + 1 + length);
}

void
TestWriteStandard(uint8_t* block, uint32_t offset, uint32_t width, uint32_t shape, uint32_t refreshHz)
{
    block[offset] = (uint8_t)(width / 8 - 31);
    block[offset + 1] = (uint8_t)((shape << 6) | (refreshHz - 60));
}

void
TestSeal(uint8_t* block)
{
    uint32_t sum = 0;

    for (uint32_t i = 0; i < EDID_BLOCK_BYTES - 1; i++) {
        sum += block[i];
    }
    block[EDID_BLOCK_BYTES - 1] = (uint8_t)(0U - sum);
}

const EdidMode_t*
TestFindMode(const EdidMonitor_t* monitor, uint32_t width, uint32_t height, uint32_t millihertz)
{
    for (uint32_t i = 0; i < monitor->ModeCount; i++) {
        const EdidTiming_t* timing = &monitor->Modes[i].Timing;

        if (timing->HActive == width && timing->VActive == height && timing->RefreshMillihertz == millihertz) {
            return &monitor->Modes[i];
        }
    }
    return NULL;
}

oserr_t
TestParse(const uint8_t* blocks, uint32_t count, EdidMonitor_t* monitorOut)
{
    uint8_t* copy = malloc((size_t)count * EDID_BLOCK_BYTES);
    oserr_t  status;

    assert(copy != NULL);
    memcpy(copy, blocks, (size_t)count * EDID_BLOCK_BYTES);
    memset(monitorOut, 0xA5, sizeof(EdidMonitor_t)); // Old content must be cleared.
    status = EdidParse(copy, count, monitorOut);
    free(copy);
    return status;
}
