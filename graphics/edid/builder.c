/**
 * Copyright 2026, Philip Meulengracht
 *
 * Builds EDID blocks byte by byte for the tests.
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
