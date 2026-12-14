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
 * Read-only board check of the display hardware (hvsprobe): the scaler, its
 * channels and the walk over a channel's display list.
 *
 * Layout of one plane entry, as Linux writes it (vc4_plane.c). The scaler
 * reads the same layout from the firmware's lists:
 *   word 0   control word 0: end, valid, length, format, order, layout, unity
 *   word 1   position 0: where the plane starts on the screen
 *   word 2   control word 2: alpha settings
 *   word 3   position 1: the size on the screen, only when the plane is
 *            scaled (the unity bit is clear)
 *   next     position 2: the size of the source image
 *   next     position 3: a context word the scaler uses itself
 *   next     the pointer words, then the pitch. Generation 5: pointer,
 *            pointer context, pitch. Generation 6: bits 39:32 of the
 *            pointer, bits 31:0 of the pointer, pitch.
 * Generation 6 stores the source width and height minus one.
 */

#include <stdio.h>

#include "hvsprobe.h"

// Position and size fields of generation 5 (SCALER5_POS0, SCALER5_POS2),
// and its format of control word 0 (SCALER5_CTL0_PIXEL_FORMAT, bits 4:0).
// Generation 4 has a 4-bit format and the unity bit at bit 4, which is why
// Linux's SCALER_CTL0_PIXEL_FORMAT is only bits 3:0.
#define __HVS5_POS0_X(word)      ((word) & 0x3FFFU)
#define __HVS5_POS0_Y(word)      (((word) >> 16) & 0xFFFU)
#define __HVS5_POS2_WIDTH(word)  ((word) & 0x1FFFU)
#define __HVS5_POS2_HEIGHT(word) (((word) >> 16) & 0x1FFFU)
#define __HVS5_PITCH(word)       ((word) & 0xFFFFU)
#define __HVS5_FORMAT(word)      ((word) & 0x1FU)
#define __HVS5_LAYOUT(word)      (((word) >> 20) & 0x3U)

// Position and size fields of generation 6 (SCALER6_POS0, SCALER6_POS2,
// SCALER6_PTR0, SCALER6_PTR2).
#define __HVS6_POS0_X(word)      ((word) & 0x1FFFU)
#define __HVS6_POS0_Y(word)      (((word) >> 16) & 0x1FFFU)
#define __HVS6_POS2_WIDTH(word)  ((word) & 0x1FFFU)
#define __HVS6_POS2_HEIGHT(word) (((word) >> 16) & 0x1FFFU)
#define __HVS6_UPPER_ADDRESS(word) ((word) & 0xFFU)
#define __HVS6_PITCH(word)       ((word) & 0x1FFFFU)
#define __HVS6_FORMAT(word)      ((word) & 0x1FU)
#define __HVS6_LAYOUT(word)      (((word) >> 20) & 0x7U)

// The pixel order of control word 0, the same bits in both generations.
#define __CTL0_ORDER(word)       (((word) >> 13) & 0x3U)

// Channel fields of generation 5 (SCALER_DISPCTRLX, SCALER_DISPSTATX).
#define __HVS5_CHANNEL_ENABLE    0x80000000U
#define __HVS5_CHANNEL_WIDTH(word)  (((word) >> 16) & 0x1FFFU)
#define __HVS5_CHANNEL_HEIGHT(word) ((word) & 0x1FFFU)
#define __HVS5_CHANNEL_MODE(word)   ((word) >> 30)
#define __HVS5_SCALER_ENABLE     0x80000000U

// Channel fields of generation 6 (SCALER6_DISPX_CTRL0, _STATUS, _DL,
// _LPTRS).
#define __HVS6_CHANNEL_ENABLE    0x80000000U
#define __HVS6_CHANNEL_WIDTH(word)  (((word) >> 16) & 0x1FFFU)
#define __HVS6_CHANNEL_LINES(word)  ((word) & 0x1FFFU)
#define __HVS6_CHANNEL_MODE(word)   (((word) >> 13) & 0x3U)
#define __HVS6_LIST_INDEX(word)     ((word) & 0xFFFU)
#define __HVS6_VERSION(word)        ((word) & 0xFFU)
#define __HVS6_SCALER_ENABLE     0x80000000U

/**
 * @brief The color formats of control word 0 (Linux enum hvs_pixel_format).
 * BitsPerPixel is 0 for formats with more than one color plane, and for
 * formats this check does not decode.
 */
static const struct {
    uint32_t    Format;
    const char* Name;
    uint32_t    BitsPerPixel;
} g_formats[] = {
    { 0,  "rgb332",       8 },
    { 1,  "rgba4444",     16 },
    { 2,  "rgb555",       16 },
    { 3,  "rgba5551",     16 },
    { 4,  "rgb565",       16 },
    { 5,  "rgb888",       24 },
    { 6,  "rgba6666",     24 },
    { 7,  "rgba8888",     32 },
    { 8,  "yuv420-3plane", 0 },
    { 9,  "yuv420-2plane", 0 },
    { 10, "yuv422-3plane", 0 },
    { 11, "yuv422-2plane", 0 },
    { 12, "h264",         0 },
    { 13, "palette",      0 },
    { 14, "yuv444-rgb",   0 },
    { 15, "ayuv444-rgb",  0 },
    { 16, "rgba1010102",  32 },
    { 17, "ycbcr-10bit",  0 },
    // 10-bit YUV 4:2:0 in two or three planes, with four alignments of the
    // samples in their 16-bit words (Linux names them 15_6, 13_4, 11_2, 9_0).
    { 24, "yuv420-10bit-15-6-2plane", 0 },
    { 25, "yuv420-10bit-15-6-3plane", 0 },
    { 26, "yuv420-10bit-13-4-2plane", 0 },
    { 27, "yuv420-10bit-13-4-3plane", 0 },
    { 28, "yuv420-10bit-11-2-2plane", 0 },
    { 29, "yuv420-10bit-11-2-3plane", 0 },
    { 30, "yuv420-10bit-9-0-2plane",  0 },
    { 31, "yuv420-10bit-9-0-3plane",  0 }
};

static const char*
__FormatName(
    _In_ uint32_t format)
{
    for (size_t i = 0; i < sizeof(g_formats) / sizeof(g_formats[0]); i++) {
        if (g_formats[i].Format == format) {
            return g_formats[i].Name;
        }
    }
    return "unknown";
}

static uint32_t
__FormatBitsPerPixel(
    _In_ uint32_t format)
{
    for (size_t i = 0; i < sizeof(g_formats) / sizeof(g_formats[0]); i++) {
        if (g_formats[i].Format == format) {
            return g_formats[i].BitsPerPixel;
        }
    }
    return 0;
}

static const char*
__ModeName(
    _In_ enum HvsProbeChannelMode mode)
{
    switch (mode) {
        case HvsProbeChannelDisabled:   return "disabled";
        case HvsProbeChannelInit:       return "init";
        case HvsProbeChannelRun:        return "run";
        case HvsProbeChannelEndOfFrame: return "end of frame";
    }
    return "unknown";
}

static const char*
__GenerationName(
    _In_ enum HvsProbeScalerGeneration generation)
{
    switch (generation) {
        case HvsProbeScalerGeneration5:  return "hvs5";
        case HvsProbeScalerGeneration6C: return "hvs6 c0";
        case HvsProbeScalerGeneration6D: return "hvs6 d0";
    }
    return "unknown";
}

// The number of list words the window holds after the list offset.
static uint32_t
__WindowListWords(
    _In_ const struct HvsProbeWindow* window)
{
    uint64_t words = (window->Length - HVSPROBE_SCALER_LIST_OFFSET) / sizeof(uint32_t);

    return words > UINT32_MAX ? UINT32_MAX : (uint32_t)words;
}

static enum HvsProbeScalerAnswer
__ReadGeneration5(
    _In_  const struct HvsProbeWindow* window,
    _Out_ struct HvsProbeScaler*       scaler)
{
    uint32_t windowWords = __WindowListWords(window);

    if (!HvsProbeWindowRead(window, HVSPROBE_HVS5_DISPCTRL, &scaler->Control) ||
        !HvsProbeWindowRead(window, HVSPROBE_HVS5_DISPID, &scaler->Identity)) {
        return HvsProbeScalerWindowTooSmall;
    }

    // Which value tells a present scaler from an empty address is not
    // known. A scaler that the firmware runs has at least its enable bit
    // set, so two zero words mean nothing answered.
    if (scaler->Control == 0 && scaler->Identity == 0) {
        return HvsProbeScalerSilent;
    }

    scaler->Generation = HvsProbeScalerGeneration5;
    scaler->Enabled = (scaler->Control & __HVS5_SCALER_ENABLE) != 0;
    scaler->ListWords = windowWords < HVSPROBE_HVS5_LIST_WORDS ? windowWords : HVSPROBE_HVS5_LIST_WORDS;

    for (uint32_t i = 0; i < HVSPROBE_SCALER_CHANNELS; i++) {
        struct HvsProbeChannel* channel = &scaler->Channels[i];
        uint32_t                stride = i * HVSPROBE_HVS5_CHANNEL_STRIDE;

        if (!HvsProbeWindowRead(window, HVSPROBE_HVS5_DISPCTRL0 + stride, &channel->Control) ||
            !HvsProbeWindowRead(window, HVSPROBE_HVS5_DISPSTAT0 + stride, &channel->Status) ||
            !HvsProbeWindowRead(window, HVSPROBE_HVS5_DISPLIST0 + i * sizeof(uint32_t), &channel->ListStart) ||
            !HvsProbeWindowRead(window, HVSPROBE_HVS5_DISPLACT0 + i * sizeof(uint32_t), &channel->ListOther)) {
            return HvsProbeScalerWindowTooSmall;
        }
        channel->Enabled = (channel->Control & __HVS5_CHANNEL_ENABLE) != 0;
        channel->Mode = (enum HvsProbeChannelMode)__HVS5_CHANNEL_MODE(channel->Status);
        channel->Width = __HVS5_CHANNEL_WIDTH(channel->Control);
        channel->Height = __HVS5_CHANNEL_HEIGHT(channel->Control);
    }
    return HvsProbeScalerAnswers;
}

static enum HvsProbeScalerAnswer
__ReadGeneration6(
    _In_  const struct HvsProbeWindow* window,
    _Out_ struct HvsProbeScaler*       scaler)
{
    uint32_t windowWords = __WindowListWords(window);
    uint32_t listSize;
    uint32_t control0;
    uint32_t lptrs;
    uint32_t status;
    uint32_t dl;
    uint32_t stride;
    uint32_t value;

    // SCALER6_VERSION is at the same offset on C0 and D0. Linux reads it
    // to pick the offsets of the other registers.
    if (!HvsProbeWindowRead(window, HVSPROBE_HVS6_VERSION, &scaler->Identity)) {
        return HvsProbeScalerWindowTooSmall;
    }
    switch (__HVS6_VERSION(scaler->Identity)) {
        case HVSPROBE_HVS6_VERSION_C0:
            scaler->Generation = HvsProbeScalerGeneration6C;
            control0 = HVSPROBE_HVS6C_CTRL0;
            lptrs = HVSPROBE_HVS6C_LPTRS;
            status = HVSPROBE_HVS6C_STATUS;
            dl = HVSPROBE_HVS6C_DL;
            stride = HVSPROBE_HVS6C_STRIDE;
            break;
        case HVSPROBE_HVS6_VERSION_D0:
            scaler->Generation = HvsProbeScalerGeneration6D;
            control0 = HVSPROBE_HVS6D_CTRL0;
            lptrs = HVSPROBE_HVS6D_LPTRS;
            status = HVSPROBE_HVS6D_STATUS;
            dl = HVSPROBE_HVS6D_DL;
            stride = HVSPROBE_HVS6D_STRIDE;
            break;
        default:
            return HvsProbeScalerSilent;
    }

    if (!HvsProbeWindowRead(window, HVSPROBE_HVS6_CXM_SIZE, &listSize) ||
        !HvsProbeWindowRead(window, HVSPROBE_HVS6_CONTROL, &scaler->Control)) {
        return HvsProbeScalerWindowTooSmall;
    }
    scaler->Enabled = (scaler->Control & __HVS6_SCALER_ENABLE) != 0;
    scaler->ListWords = windowWords < listSize ? windowWords : listSize;

    for (uint32_t i = 0; i < HVSPROBE_SCALER_CHANNELS; i++) {
        struct HvsProbeChannel* channel = &scaler->Channels[i];

        if (!HvsProbeWindowRead(window, control0 + i * stride, &channel->Control) ||
            !HvsProbeWindowRead(window, status + i * stride, &channel->Status) ||
            !HvsProbeWindowRead(window, dl + i * stride, &value)) {
            return HvsProbeScalerWindowTooSmall;
        }
        channel->ListStart = __HVS6_LIST_INDEX(value);

        if (!HvsProbeWindowRead(window, lptrs + i * stride, &value)) {
            return HvsProbeScalerWindowTooSmall;
        }
        channel->ListOther = __HVS6_LIST_INDEX(value);
        channel->Enabled = (channel->Control & __HVS6_CHANNEL_ENABLE) != 0;
        channel->Mode = (enum HvsProbeChannelMode)__HVS6_CHANNEL_MODE(channel->Status);
        channel->Width = __HVS6_CHANNEL_WIDTH(channel->Control);
        channel->Height = __HVS6_CHANNEL_LINES(channel->Control);
    }
    return HvsProbeScalerAnswers;
}

enum HvsProbeScalerAnswer
HvsProbeScalerRead(
    _In_  const struct HvsProbeWindow* window,
    _In_  enum HvsProbeNodeKind        kind,
    _Out_ struct HvsProbeScaler*       scaler)
{
    // The list memory starts at the same offset in both generations. A
    // window that ends before it holds no list.
    if (window->Length <= HVSPROBE_SCALER_LIST_OFFSET) {
        return HvsProbeScalerWindowTooSmall;
    }

    if (kind == HvsProbeNodeScaler5) {
        return __ReadGeneration5(window, scaler);
    }
    return __ReadGeneration6(window, scaler);
}

void
HvsProbeScalerDescribe(
    _In_ const struct HvsProbeLog*    log,
    _In_ uint64_t                     physicalBase,
    _In_ const struct HvsProbeScaler* scaler)
{
    const struct HvsProbeChannel* channel;

    if (scaler->Generation == HvsProbeScalerGeneration5) {
        HvsProbeWrite(log, "scaler %s at 0x%llx: control 0x%08x (enabled %u), id 0x%08x, list memory %u words",
            __GenerationName(scaler->Generation), (unsigned long long)physicalBase, scaler->Control,
            scaler->Enabled ? 1U : 0U, scaler->Identity, scaler->ListWords);
    } else {
        HvsProbeWrite(log, "scaler %s at 0x%llx: version 0x%08x, control 0x%08x (enabled %u), list memory %u words",
            __GenerationName(scaler->Generation), (unsigned long long)physicalBase, scaler->Identity,
            scaler->Control, scaler->Enabled ? 1U : 0U, scaler->ListWords);
    }

    for (uint32_t i = 0; i < HVSPROBE_SCALER_CHANNELS; i++) {
        channel = &scaler->Channels[i];
        if (scaler->Generation == HvsProbeScalerGeneration5) {
            HvsProbeWrite(log, "scaler channel %u: control 0x%08x (enabled %u, %ux%u), status 0x%08x (mode %s), "
                "list start %u, active entry %u",
                i, channel->Control, channel->Enabled ? 1U : 0U, channel->Width, channel->Height,
                channel->Status, __ModeName(channel->Mode), channel->ListStart, channel->ListOther);
        } else {
            HvsProbeWrite(log, "scaler channel %u: control 0x%08x (enabled %u, width field %u, lines field %u), "
                "status 0x%08x (mode %s), active list %u, list head %u",
                i, channel->Control, channel->Enabled ? 1U : 0U, channel->Width, channel->Height,
                channel->Status, __ModeName(channel->Mode), channel->ListStart, channel->ListOther);
        }
    }
}

// Reads word index of the list memory. The walk only asks for words below
// ListWords, which the window holds.
static bool
__ReadListWord(
    _In_  const struct HvsProbeWindow* window,
    _In_  uint32_t                     index,
    _Out_ uint32_t*                    valueOut)
{
    uint64_t offset = HVSPROBE_SCALER_LIST_OFFSET + (uint64_t)index * sizeof(uint32_t);

    if (offset > UINT32_MAX) {
        return false;
    }
    return HvsProbeWindowRead(window, (uint32_t)offset, valueOut);
}

// Fills in the fields of a single color plane entry from its raw words.
static void
__DecodePlane(
    _In_    enum HvsProbeScalerGeneration generation,
    _InOut_ struct HvsProbePlane*         plane)
{
    uint32_t control = plane->Raw[0];
    uint32_t position2;
    uint32_t pointer0;

    plane->Unity = (control & HVSPROBE_CTL0_UNITY) != 0;
    plane->Order = __CTL0_ORDER(control);
    if (generation == HvsProbeScalerGeneration5) {
        plane->Format = __HVS5_FORMAT(control);
        plane->Layout = __HVS5_LAYOUT(control);
    } else {
        plane->Format = __HVS6_FORMAT(control);
        plane->Layout = __HVS6_LAYOUT(control);
    }

    plane->BitsPerPixel = __FormatBitsPerPixel(plane->Format);
    if (plane->BitsPerPixel == 0) {
        plane->Decode = HvsProbePlaneFormatNotDecoded;
        return;
    }

    // Position 1 is only there for a scaled plane. Three words follow the
    // pointer start: pointer, then context or low pointer, then pitch.
    position2 = plane->Unity ? 3U : 4U;
    pointer0 = position2 + 2U;
    if (plane->RawCount < pointer0 + 3U) {
        plane->Decode = HvsProbePlaneTooShort;
        return;
    }

    if (generation == HvsProbeScalerGeneration5) {
        plane->X = __HVS5_POS0_X(plane->Raw[1]);
        plane->Y = __HVS5_POS0_Y(plane->Raw[1]);
        plane->Width = __HVS5_POS2_WIDTH(plane->Raw[position2]);
        plane->Height = __HVS5_POS2_HEIGHT(plane->Raw[position2]);
        plane->Pointer = plane->Raw[pointer0];
        plane->Pitch = __HVS5_PITCH(plane->Raw[pointer0 + 2U]);
    } else {
        plane->X = __HVS6_POS0_X(plane->Raw[1]);
        plane->Y = __HVS6_POS0_Y(plane->Raw[1]);
        plane->Width = __HVS6_POS2_WIDTH(plane->Raw[position2]) + 1U;
        plane->Height = __HVS6_POS2_HEIGHT(plane->Raw[position2]) + 1U;
        plane->Pointer = ((uint64_t)__HVS6_UPPER_ADDRESS(plane->Raw[pointer0]) << 32) | plane->Raw[pointer0 + 1U];
        plane->Pitch = __HVS6_PITCH(plane->Raw[pointer0 + 2U]);
    }
    plane->Decode = HvsProbePlaneDecoded;
}

// Reads the raw words of one entry, at most HVSPROBE_RAW_WORDS and never
// past its length, and decodes them.
static bool
__ReadEntry(
    _In_  const struct HvsProbeWindow*  window,
    _In_  enum HvsProbeScalerGeneration generation,
    _In_  uint32_t                      index,
    _In_  uint32_t                      words,
    _Out_ struct HvsProbePlane*         plane)
{
    *plane = (struct HvsProbePlane) { .Index = index, .Words = words };
    plane->RawCount = words < HVSPROBE_RAW_WORDS ? words : HVSPROBE_RAW_WORDS;
    for (uint32_t i = 0; i < plane->RawCount; i++) {
        if (!__ReadListWord(window, index + i, &plane->Raw[i])) {
            return false;
        }
    }

    if (!(plane->Raw[0] & HVSPROBE_CTL0_VALID)) {
        plane->Decode = HvsProbePlaneNotValid;
        return true;
    }
    __DecodePlane(generation, plane);
    return true;
}

void
HvsProbeScalerWalk(
    _In_  const struct HvsProbeWindow* window,
    _In_  const struct HvsProbeScaler* scaler,
    _In_  uint32_t                     channel,
    _Out_ struct HvsProbeWalk*         walk)
{
    uint32_t index = scaler->Channels[channel].ListStart;
    uint32_t control;
    uint32_t words;

    walk->EntryCount = 0;
    walk->EndIndex = index;
    if (index >= scaler->ListWords) {
        walk->End = HvsProbeWalkStartOutside;
        return;
    }

    // Each pass reads the control word of one entry. index only grows, and
    // every entry is checked to end inside the list memory, so the walk
    // reads no word outside it and ends after at most ListWords words.
    for (;;) {
        walk->EndIndex = index;
        if (index >= scaler->ListWords) {
            walk->End = HvsProbeWalkNoEndWord;
            return;
        }
        if (!__ReadListWord(window, index, &control)) {
            walk->End = HvsProbeWalkPastMemory;
            return;
        }
        if (control & HVSPROBE_CTL0_END) {
            walk->End = HvsProbeWalkEndWord;
            return;
        }
        if (walk->EntryCount == HVSPROBE_MAX_ENTRIES) {
            walk->End = HvsProbeWalkTooManyEntries;
            return;
        }

        words = (control >> HVSPROBE_CTL0_SIZE_SHIFT) & HVSPROBE_CTL0_SIZE_MASK;
        if (words == 0) {
            walk->End = HvsProbeWalkZeroLength;
            return;
        }
        if (words > scaler->ListWords - index) {
            walk->End = HvsProbeWalkPastMemory;
            return;
        }

        if (!__ReadEntry(window, scaler->Generation, index, words, &walk->Entries[walk->EntryCount])) {
            walk->End = HvsProbeWalkPastMemory;
            return;
        }
        walk->EntryCount++;
        index += words;
    }
}

static const char*
__WalkEndText(
    _In_ enum HvsProbeWalkEnd end)
{
    switch (end) {
        case HvsProbeWalkEndWord:        return "ended by an end word";
        case HvsProbeWalkNoEndWord:      return "malformed, the list memory ended without an end word";
        case HvsProbeWalkPastMemory:     return "malformed, an entry runs past the list memory";
        case HvsProbeWalkZeroLength:     return "malformed, an entry has length 0";
        case HvsProbeWalkTooManyEntries: return "walk stopped, more entries than the check logs";
        case HvsProbeWalkStartOutside:   return "malformed, the list starts outside the list memory";
    }
    return "unknown end";
}

// Logs the raw words of an entry in one line.
static void
__DescribeRawWords(
    _In_ const struct HvsProbeLog*  log,
    _In_ uint32_t                   channel,
    _In_ uint32_t                   entry,
    _In_ const struct HvsProbePlane* plane)
{
    char   text[HVSPROBE_RAW_WORDS * 9U + 1U];
    size_t used = 0;

    text[0] = '\0';
    for (uint32_t i = 0; i < plane->RawCount; i++) {
        int written = snprintf(text + used, sizeof(text) - used, i == 0 ? "%08x" : " %08x", plane->Raw[i]);
        if (written < 0 || (size_t)written >= sizeof(text) - used) {
            break;
        }
        used += (size_t)written;
    }
    HvsProbeWrite(log, "channel %u entry %u words: %s%s", channel, entry, text,
        plane->Words > plane->RawCount ? " ..." : "");
}

void
HvsProbeWalkDescribe(
    _In_ const struct HvsProbeLog*     log,
    _In_ enum HvsProbeScalerGeneration generation,
    _In_ uint32_t                      channel,
    _In_ const struct HvsProbeWalk*    walk)
{
    const struct HvsProbePlane* plane;

    for (uint32_t i = 0; i < walk->EntryCount; i++) {
        plane = &walk->Entries[i];
        switch (plane->Decode) {
            case HvsProbePlaneDecoded:
                HvsProbeWrite(log, "channel %u entry %u at word %u: %u words, control 0x%08x, format %u (%s), "
                    "order %u, layout %u, unity %u",
                    channel, i, plane->Index, plane->Words, plane->Raw[0], plane->Format,
                    __FormatName(plane->Format), plane->Order, plane->Layout, plane->Unity ? 1U : 0U);
                if (generation == HvsProbeScalerGeneration5) {
                    // A 32-bit bus address. Bits 31:30 select an alias of
                    // the VideoCore bus, bits 29:0 the address in it.
                    HvsProbeWrite(log, "channel %u entry %u: position %u,%u, source %ux%u, pitch %u, "
                        "pointer 0x%08llx (bits 31:30 %u, bits 29:0 0x%08llx)",
                        channel, i, plane->X, plane->Y, plane->Width, plane->Height, plane->Pitch,
                        (unsigned long long)plane->Pointer, (unsigned int)(plane->Pointer >> 30),
                        (unsigned long long)(plane->Pointer & 0x3FFFFFFFULL));
                } else {
                    HvsProbeWrite(log, "channel %u entry %u: position %u,%u, source %ux%u, pitch %u, "
                        "pointer 0x%010llx",
                        channel, i, plane->X, plane->Y, plane->Width, plane->Height, plane->Pitch,
                        (unsigned long long)plane->Pointer);
                }
                break;
            case HvsProbePlaneFormatNotDecoded:
                HvsProbeWrite(log, "channel %u entry %u at word %u: %u words, control 0x%08x, format %u (%s), "
                    "not decoded",
                    channel, i, plane->Index, plane->Words, plane->Raw[0], plane->Format,
                    __FormatName(plane->Format));
                break;
            case HvsProbePlaneTooShort:
                HvsProbeWrite(log, "channel %u entry %u at word %u: %u words, control 0x%08x, too short to decode",
                    channel, i, plane->Index, plane->Words, plane->Raw[0]);
                break;
            case HvsProbePlaneNotValid:
                HvsProbeWrite(log, "channel %u entry %u at word %u: %u words, control 0x%08x, valid bit clear",
                    channel, i, plane->Index, plane->Words, plane->Raw[0]);
                break;
        }
        __DescribeRawWords(log, channel, i, plane);
    }

    HvsProbeWrite(log, "channel %u list: %u entries, %s at word %u",
        channel, walk->EntryCount, __WalkEndText(walk->End), walk->EndIndex);
}

enum HvsProbeModeMatch
HvsProbeModeCompare(
    _In_ const struct HvsProbePlane*           plane,
    _In_ const struct HvsProbeFramebufferMode* mode)
{
    if (plane->Decode != HvsProbePlaneDecoded) {
        return HvsProbeModeNotDecoded;
    }
    if (plane->Width != mode->Width || plane->Height != mode->Height) {
        return HvsProbeModeSizeDiffers;
    }
    if (plane->Pitch != mode->Pitch) {
        return HvsProbeModePitchDiffers;
    }
    if (plane->BitsPerPixel != mode->BitsPerPixel) {
        return HvsProbeModeDepthDiffers;
    }
    return HvsProbeModeMatches;
}

void
HvsProbeModeDescribe(
    _In_ const struct HvsProbeLog*             log,
    _In_ uint32_t                              channel,
    _In_ uint32_t                              entry,
    _In_ const struct HvsProbePlane*           plane,
    _In_ const struct HvsProbeFramebufferMode* mode,
    _In_ enum HvsProbeModeMatch                match)
{
    const char* difference;

    switch (match) {
        case HvsProbeModeMatches:
            HvsProbeWrite(log, "channel %u entry %u matches the boot framebuffer mode (%ux%u, pitch %u, %u bits)",
                channel, entry, mode->Width, mode->Height, mode->Pitch, mode->BitsPerPixel);
            return;
        case HvsProbeModeNotDecoded:
            HvsProbeWrite(log, "channel %u entry %u is not compared with the boot framebuffer, it was not decoded",
                channel, entry);
            return;
        case HvsProbeModeSizeDiffers:
            difference = "size";
            break;
        case HvsProbeModePitchDiffers:
            difference = "pitch";
            break;
        case HvsProbeModeDepthDiffers:
            difference = "depth";
            break;
        default:
            difference = "unknown";
            break;
    }
    HvsProbeWrite(log, "channel %u entry %u differs from the boot framebuffer mode in %s: plane %ux%u pitch %u "
        "%u bits, framebuffer %ux%u pitch %u %u bits",
        channel, entry, difference, plane->Width, plane->Height, plane->Pitch, plane->BitsPerPixel,
        mode->Width, mode->Height, mode->Pitch, mode->BitsPerPixel);
}
