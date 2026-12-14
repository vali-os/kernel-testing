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
 * Host test of the read-only board check of the display hardware
 * (testing/target/hvsprobe): the register reads, the decoding, the walk
 * over a display list and the comparison with the boot framebuffer's mode.
 *
 * Every register window is a register image in memory. Its read function
 * records each offset read and stops the test (assert) when an offset lies
 * outside the window or is not a multiple of 4: the production code must
 * check offsets before it reads. The tests then compare the recorded
 * offsets with the offsets the probe may read.
 *
 * Run by testing/hvsprobe_test.py.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hvsprobe.h"

/////////////////////////////////////////////////////////////////////////////
// Register images and log capture.

#define IMAGE_MAX_BYTES 0x1A000U
#define READS_MAX       65536U
#define LINES_MAX       256U

/**
 * @brief One register window in memory. Reads holds the offsets read, in
 * order.
 */
struct Image {
    uint32_t Words[IMAGE_MAX_BYTES / 4U];
    uint64_t Length;
    uint32_t Reads[READS_MAX];
    uint32_t ReadCount;
};

static uint32_t
ImageRead(
    void*    context,
    uint32_t offset)
{
    struct Image* image = context;

    assert(offset % 4U == 0);
    assert((uint64_t)offset + 4U <= image->Length);
    assert(image->ReadCount < READS_MAX);
    image->Reads[image->ReadCount++] = offset;
    return image->Words[offset / 4U];
}

static struct Image*
ImageNew(
    uint64_t length)
{
    struct Image* image = calloc(1, sizeof(struct Image));

    assert(image != NULL);
    assert(length <= IMAGE_MAX_BYTES);
    image->Length = length;
    return image;
}

static void
ImageSet(
    struct Image* image,
    uint32_t      offset,
    uint32_t      value)
{
    assert(offset % 4U == 0 && offset < IMAGE_MAX_BYTES);
    image->Words[offset / 4U] = value;
}

static struct HvsProbeWindow
ImageWindow(
    struct Image* image,
    uint64_t      physicalBase)
{
    return (struct HvsProbeWindow) {
        .Read = ImageRead, .Context = image, .Length = image->Length, .PhysicalBase = physicalBase
    };
}

static int
ImageWasRead(
    const struct Image* image,
    uint32_t            offset)
{
    for (uint32_t i = 0; i < image->ReadCount; i++) {
        if (image->Reads[i] == offset) {
            return 1;
        }
    }
    return 0;
}

struct Lines {
    char     Text[LINES_MAX][HVSPROBE_LINE_BYTES + 1U];
    uint32_t Count;
};

static struct Lines g_lines;

static void
CaptureLine(
    void*       context,
    const char* line)
{
    struct Lines* lines = context;
    size_t        length = strlen(line);

    // A line that fills the whole buffer may have been cut, so every line
    // must stay below it. All lines carry the prefix.
    assert(length < HVSPROBE_LINE_BYTES);
    assert(strncmp(line, HVSPROBE_PREFIX, strlen(HVSPROBE_PREFIX)) == 0);
    assert(lines->Count < LINES_MAX);
    memcpy(lines->Text[lines->Count++], line, length + 1U);
}

static const struct HvsProbeLog g_log = { .Write = CaptureLine, .Context = &g_lines };

static void
LinesReset(void)
{
    g_lines.Count = 0;
}

// Asserts that some line holds text.
static void
ExpectLine(
    const char* text)
{
    for (uint32_t i = 0; i < g_lines.Count; i++) {
        if (strstr(g_lines.Text[i], text) != NULL) {
            return;
        }
    }
    fprintf(stderr, "no line holds \"%s\". Lines:\n", text);
    for (uint32_t i = 0; i < g_lines.Count; i++) {
        fprintf(stderr, "  %s\n", g_lines.Text[i]);
    }
    assert(!"expected line missing");
}

/////////////////////////////////////////////////////////////////////////////
// Common code.

static void
TestNodeKinds(void)
{
    static const char twoStrings[] = "vendor,other\0brcm,bcm2712-iommuc";
    static const char unterminated[] = { 'b', 'r', 'c', 'm' };

    assert(HvsProbeNodeKindFind("brcm,bcm2711-hvs", sizeof("brcm,bcm2711-hvs")) == HvsProbeNodeScaler5);
    assert(HvsProbeNodeKindFind("brcm,bcm2712-hvs", sizeof("brcm,bcm2712-hvs")) == HvsProbeNodeScaler6);
    assert(HvsProbeNodeKindFind("brcm,bcm2711-pixelvalve2", sizeof("brcm,bcm2711-pixelvalve2")) ==
        HvsProbeNodePixelValve);
    assert(HvsProbeNodeKindFind("brcm,bcm2711-pixelvalve4", sizeof("brcm,bcm2711-pixelvalve4")) ==
        HvsProbeNodePixelValve);
    assert(HvsProbeNodeKindFind("brcm,bcm2712-pixelvalve0", sizeof("brcm,bcm2712-pixelvalve0")) ==
        HvsProbeNodePixelValve);
    assert(HvsProbeNodeKindFind("brcm,bcm2712-pixelvalve1", sizeof("brcm,bcm2712-pixelvalve1")) ==
        HvsProbeNodePixelValve);
    assert(HvsProbeNodeKindFind("brcm,bcm2712-iommu", sizeof("brcm,bcm2712-iommu")) == HvsProbeNodeIommuUnit);
    // The pixel valves that feed no HDMI port are not read.
    assert(HvsProbeNodeKindFind("brcm,bcm2711-pixelvalve0", sizeof("brcm,bcm2711-pixelvalve0")) ==
        HvsProbeNodeUnknown);
    assert(HvsProbeNodeKindFind(twoStrings, sizeof(twoStrings)) == HvsProbeNodeIommuCache);
    assert(HvsProbeNodeKindFind(unterminated, sizeof(unterminated)) == HvsProbeNodeUnknown);
    assert(HvsProbeNodeKindFind("", 0) == HvsProbeNodeUnknown);
    printf("node kinds: ok\n");
}

static void
TestWindowRead(void)
{
    struct Image*         image = ImageNew(0x10U);
    struct HvsProbeWindow window = ImageWindow(image, 0);
    uint32_t              value = 0;

    ImageSet(image, 0xCU, 0x12345678U);
    assert(HvsProbeWindowRead(&window, 0xCU, &value) && value == 0x12345678U);
    // Past the end, across the end and not a multiple of 4: nothing is read.
    assert(!HvsProbeWindowRead(&window, 0x10U, &value));
    assert(!HvsProbeWindowRead(&window, 0xEU, &value));
    assert(!HvsProbeWindowRead(&window, 0x2U, &value));
    assert(!HvsProbeWindowRead(&window, 0xFFFFFFFCU, &value));
    assert(image->ReadCount == 1);

    // A line starts with the prefix.
    LinesReset();
    HvsProbeWrite(&g_log, "%s", "short");
    assert(!strcmp(g_lines.Text[0], "hvsprobe: short"));
    free(image);
    printf("window read: ok\n");
}

/////////////////////////////////////////////////////////////////////////////
// IOMMU units.

static const uint32_t g_iommuOffsets[] = {
    0x00U, 0x04U, 0x08U, 0x0CU, 0x10U, 0x14U, 0x18U, 0x1CU, 0x20U, 0x24U, 0x30U, 0x34U, 0x38U
};

static void
TestIommu(void)
{
    struct HvsProbeIommuRegisters registers;
    struct HvsProbeIommuDebugInfo info;
    struct Image*                 image = ImageNew(HVSPROBE_IOMMU_WINDOW_BYTES);
    struct HvsProbeWindow         window = ImageWindow(image, 0x1000005200ULL);

    // The operating value of both Linux drivers, a 1 GiB window from 0, a
    // default page at 0x3f000000 and a debug info of version 4.
    ImageSet(image, HVSPROBE_IOMMU_CONTROL, 0x04090803U);
    ImageSet(image, HVSPROBE_IOMMU_TABLE_BASE, 0x00012345U);
    ImageSet(image, HVSPROBE_IOMMU_HITS, 11U);
    ImageSet(image, HVSPROBE_IOMMU_MISSES, 22U);
    ImageSet(image, HVSPROBE_IOMMU_STALLS, 33U);
    ImageSet(image, HVSPROBE_IOMMU_ADDRESS_CAP, 0x80000003U);
    ImageSet(image, HVSPROBE_IOMMU_SHOOT_DOWN, 0x80000000U);
    ImageSet(image, HVSPROBE_IOMMU_BYPASS_START, 0xC0000000U);
    ImageSet(image, HVSPROBE_IOMMU_BYPASS_END, 0x80000280U);
    ImageSet(image, HVSPROBE_IOMMU_MISC, 0x80000000U);
    ImageSet(image, HVSPROBE_IOMMU_DEFAULT_PAGE, 0x8003F000U);
    ImageSet(image, HVSPROBE_IOMMU_VIOLATION, 0xDEADBEEFU);
    ImageSet(image, HVSPROBE_IOMMU_DEBUG_INFO, 0x20804664U);
    // Offsets whose meaning is unknown hold a marker. Reading one fails the
    // offset check below.
    ImageSet(image, 0x28U, 0xBADBADU);

    assert(HvsProbeIommuRead(&window, &registers));
    assert(image->ReadCount == sizeof(g_iommuOffsets) / sizeof(g_iommuOffsets[0]));
    for (size_t i = 0; i < sizeof(g_iommuOffsets) / sizeof(g_iommuOffsets[0]); i++) {
        assert(ImageWasRead(image, g_iommuOffsets[i]));
    }
    assert(registers.Control == 0x04090803U && registers.TableBase == 0x12345U && registers.Hits == 11U);
    assert(registers.Misses == 22U && registers.Stalls == 33U && registers.AddressCap == 0x80000003U);
    assert(registers.ShootDown == 0x80000000U && registers.BypassStart == 0xC0000000U);
    assert(registers.BypassEnd == 0x80000280U && registers.Misc == 0x80000000U);
    assert(registers.DefaultPage == 0x8003F000U && registers.Violation == 0xDEADBEEFU);
    assert(registers.DebugInfo == 0x20804664U);

    HvsProbeIommuDecodeDebugInfo(registers.DebugInfo, &info);
    assert(info.Version == 4 && info.VirtualWidth == 6 && info.PhysicalWidth == 6);
    assert(info.BigPageWidth == 4 && info.SuperPageWidth == 8 && !info.Bypass4M && info.Bypass);

    LinesReset();
    HvsProbeIommuDescribe(&g_log, "iommu4", window.PhysicalBase, &registers);
    assert(g_lines.Count == 7);
    ExpectLine("hvsprobe: iommu4 at 0x1000005200: control 0x04090803, enable 1, stats 1, tlb clear 0, "
        "stats clear 0, tlb clearing 0, bypass bit 0, invalid entry check 1, other bits 0x0");
    ExpectLine("hvsprobe: iommu4 faults (flag/exception/interrupt/abort): write violation 0/0/0/1, "
        "invalid entry 0/0/0/1, cap exceeded 0/0/0/1");
    ExpectLine("table base 0x00012345 (page address 0x12345000), address cap 0x80000003 (on 1, end 0x40000000)");
    ExpectLine("bypass start 0xc0000000 (on 1, invert 1), bypass end 0x80000280 (on 1, value 0x280), "
        "misc 0x80000000 (single table 1)");
    ExpectLine("default page 0x8003f000 (on 1, page address 0x3f000000), violation address 0xdeadbeef, "
        "shoot down 0x80000000 (busy 1)");
    ExpectLine("debug info 0x20804664: version 4, va width 6, pa width 6, big page width 4, super page width 8, "
        "bypass 4M 0, bypass 1");
    ExpectLine("iommu4 counters: hits 11, misses 22, stalls 33");

    // Sticky flags and enables of each fault kind, and bits Linux does not
    // name.
    registers.Control = (1U << 12) | (1U << 9) | (1U << 20) | (1U << 18) | (1U << 27) | (1U << 25) |
        (1U << 8) | (1U << 7) | (1U << 30);
    LinesReset();
    HvsProbeIommuDescribe(&g_log, "iommu2", 0x1000005100ULL, &registers);
    ExpectLine("tlb clearing 1, bypass bit 1, invalid entry check 0, other bits 0x40000000");
    ExpectLine("write violation 1/1/0/0, invalid entry 1/0/1/0, cap exceeded 1/0/1/0");

    // The bypass range is on at its end register only, as the downstream
    // Linux driver leaves it. Each state must come from its own register.
    registers.BypassStart = 0;
    registers.BypassEnd = 0x80000100U;
    LinesReset();
    HvsProbeIommuDescribe(&g_log, "iommu2", 0x1000005100ULL, &registers);
    ExpectLine("bypass start 0x00000000 (on 0, invert 0), bypass end 0x80000100 (on 1, value 0x100)");
    registers.BypassStart = 0x80000000U;
    registers.BypassEnd = 0x00000100U;
    LinesReset();
    HvsProbeIommuDescribe(&g_log, "iommu2", 0x1000005100ULL, &registers);
    ExpectLine("bypass start 0x80000000 (on 1, invert 0), bypass end 0x00000100 (on 0, value 0x100)");

    // Every register at its largest value still fits in a line.
    memset(&registers, 0xFF, sizeof(registers));
    LinesReset();
    HvsProbeIommuDescribe(&g_log, HvsProbeIommuName(0x1000005280ULL), 0xFFFFFFFFFFULL, &registers);
    assert(g_lines.Count == 7);
    ExpectLine("hvsprobe: iommu5 at 0xffffffffff");

    // A window that ends before the last named register is not read at all.
    image->ReadCount = 0;
    image->Length = HVSPROBE_IOMMU_WINDOW_BYTES - 4U;
    window = ImageWindow(image, 0x1000005200ULL);
    assert(!HvsProbeIommuRead(&window, &registers));
    assert(image->ReadCount == 0);

    assert(!strcmp(HvsProbeIommuName(0x1000005100ULL), "iommu2"));
    assert(!strcmp(HvsProbeIommuName(0x1000005200ULL), "iommu4"));
    assert(!strcmp(HvsProbeIommuName(0x1000005280ULL), "iommu5"));
    assert(!strcmp(HvsProbeIommuName(0x1000005B00ULL), "iommuc"));
    assert(!strcmp(HvsProbeIommuName(0x1000005300ULL), "iommu"));
    free(image);
    printf("iommu units: ok\n");
}

static void
TestCache(void)
{
    struct Image*         image = ImageNew(0x80U);
    struct HvsProbeWindow window = ImageWindow(image, 0x1000005B00ULL);

    ImageSet(image, HVSPROBE_CACHE_CONTROL, 0x5U | 0x100U);
    LinesReset();
    assert(HvsProbeCacheDescribe(&g_log, &window));
    assert(image->ReadCount == 1 && image->Reads[0] == 0);
    ExpectLine("hvsprobe: iommuc at 0x1000005b00: control 0x00000105, enable 1, flush 0, flushing 1, "
        "other bits 0x100");

    image->ReadCount = 0;
    image->Length = 2U;
    window = ImageWindow(image, 0x1000005B00ULL);
    assert(!HvsProbeCacheDescribe(&g_log, &window));
    assert(image->ReadCount == 0);
    free(image);
    printf("cache unit: ok\n");
}

/////////////////////////////////////////////////////////////////////////////
// Pixel valves.

static void
TestPixelValve(void)
{
    static const uint32_t offsets[] = { 0x00U, 0x04U, 0x0CU, 0x10U, 0x14U, 0x18U, 0x24U, 0x2CU, 0x30U };
    struct HvsProbePixelValveRegisters registers;
    struct Image*                      image = ImageNew(0x100U);
    struct HvsProbeWindow              window = ImageWindow(image, 0x7E20A000ULL);

    // 1920x1080 at 60 Hz: enabled, clock 1 (HDMI), video on and continuous.
    ImageSet(image, HVSPROBE_PV_CONTROL, 0x1U | (1U << 2) | (2U << 21));
    ImageSet(image, HVSPROBE_PV_VCONTROL, 0x3U);
    ImageSet(image, HVSPROBE_PV_HORZA, (148U << 16) | 44U);
    ImageSet(image, HVSPROBE_PV_HORZB, (88U << 16) | 1920U);
    ImageSet(image, HVSPROBE_PV_VERTA, (36U << 16) | 5U);
    ImageSet(image, HVSPROBE_PV_VERTB, (4U << 16) | 1080U);
    ImageSet(image, HVSPROBE_PV_INTEN, 0x80U);
    ImageSet(image, HVSPROBE_PV_STAT, 0x1234U);
    ImageSet(image, HVSPROBE_PV_HACT_ACT, 1920U);

    assert(HvsProbePixelValveRead(&window, &registers));
    assert(image->ReadCount == sizeof(offsets) / sizeof(offsets[0]));
    for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        assert(ImageWasRead(image, offsets[i]));
    }

    LinesReset();
    HvsProbePixelValveDescribe(&g_log, window.PhysicalBase, &registers);
    assert(g_lines.Count == 2);
    ExpectLine("hvsprobe: pixel valve at 0x7e20a000: control 0x00400005 (enabled 1, clock select 1, format 2), "
        "vcontrol 0x00000003 (video 1, continuous 1, interlace 0), interrupts 0x00000080, status 0x00001234");
    ExpectLine("hvsprobe: pixel valve at 0x7e20a000: horizontal active 1920 front 88 sync 44 back 148, "
        "vertical active 1080 front 4 sync 5 back 36, hact_act 1920");

    memset(&registers, 0xFF, sizeof(registers));
    LinesReset();
    HvsProbePixelValveDescribe(&g_log, 0xFFFFFFFFFFULL, &registers);
    assert(g_lines.Count == 2);

    image->ReadCount = 0;
    image->Length = HVSPROBE_PV_HACT_ACT;
    window = ImageWindow(image, 0x7E20A000ULL);
    assert(!HvsProbePixelValveRead(&window, &registers));
    assert(image->ReadCount == 0);
    free(image);
    printf("pixel valve: ok\n");
}

/////////////////////////////////////////////////////////////////////////////
// The scaler.

#define LIST(index) (HVSPROBE_SCALER_LIST_OFFSET + (uint32_t)(index) * 4U)

// Control word 0 of a valid entry.
static uint32_t
Control0(
    uint32_t words,
    uint32_t format,
    int      unity)
{
    return HVSPROBE_CTL0_VALID | (words << HVSPROBE_CTL0_SIZE_SHIFT) | (unity ? HVSPROBE_CTL0_UNITY : 0U) |
        format | (2U << 13);
}

// A generation 5 plane of 8 or 9 words, as Linux writes it, at index.
// Returns the index after it.
static uint32_t
PutPlane5(
    struct Image* image,
    uint32_t      index,
    int           unity,
    uint32_t      format,
    uint32_t      width,
    uint32_t      height,
    uint32_t      pitch,
    uint32_t      pointer)
{
    uint32_t words = unity ? 8U : 9U;
    uint32_t i = index;

    ImageSet(image, LIST(i++), Control0(words, format, unity));
    ImageSet(image, LIST(i++), (20U << 16) | 10U);
    ImageSet(image, LIST(i++), 0xFFF0U);
    if (!unity) {
        ImageSet(image, LIST(i++), (1080U << 16) | 1920U);
    }
    ImageSet(image, LIST(i++), (height << 16) | width);
    ImageSet(image, LIST(i++), 0xC0C0C0C0U);
    ImageSet(image, LIST(i++), pointer);
    ImageSet(image, LIST(i++), 0xC0C0C0C0U);
    ImageSet(image, LIST(i++), pitch);
    return i;
}

// A generation 6 plane, as Linux writes it, at index. Returns the index
// after it.
static uint32_t
PutPlane6(
    struct Image* image,
    uint32_t      index,
    int           unity,
    uint32_t      format,
    uint32_t      width,
    uint32_t      height,
    uint32_t      pitch,
    uint64_t      pointer)
{
    uint32_t words = unity ? 8U : 9U;
    uint32_t i = index;

    ImageSet(image, LIST(i++), Control0(words, format, unity));
    ImageSet(image, LIST(i++), (20U << 16) | 10U);
    ImageSet(image, LIST(i++), 0xFFF0U);
    if (!unity) {
        ImageSet(image, LIST(i++), (1079U << 16) | 1919U);
    }
    ImageSet(image, LIST(i++), ((height - 1U) << 16) | (width - 1U));
    ImageSet(image, LIST(i++), 0xC0C0C0C0U);
    ImageSet(image, LIST(i++), (uint32_t)(pointer >> 32) & 0xFFU);
    ImageSet(image, LIST(i++), (uint32_t)pointer);
    ImageSet(image, LIST(i++), pitch);
    return i;
}

// Asserts that every read of the list memory lies inside the first
// listWords words, and every other read is one of the scaler registers
// named in hvsprobe.h for the generation.
static void
ExpectScalerReads(
    const struct Image*           image,
    enum HvsProbeScalerGeneration generation,
    uint32_t                      listWords)
{
    uint32_t offset;

    for (uint32_t i = 0; i < image->ReadCount; i++) {
        offset = image->Reads[i];
        if (offset >= HVSPROBE_SCALER_LIST_OFFSET) {
            assert(offset < LIST(listWords));
            continue;
        }

        if (generation == HvsProbeScalerGeneration5) {
            assert(offset == HVSPROBE_HVS5_DISPCTRL || offset == HVSPROBE_HVS5_DISPID ||
                (offset >= HVSPROBE_HVS5_DISPLIST0 && offset < HVSPROBE_HVS5_DISPLIST0 + 12U) ||
                (offset >= HVSPROBE_HVS5_DISPLACT0 && offset < HVSPROBE_HVS5_DISPLACT0 + 12U) ||
                (offset >= HVSPROBE_HVS5_DISPCTRL0 && offset < HVSPROBE_HVS5_DISPCTRL0 + 0x30U &&
                 ((offset - HVSPROBE_HVS5_DISPCTRL0) % 0x10U == 0 ||
                  (offset - HVSPROBE_HVS5_DISPCTRL0) % 0x10U == 8U)));
        } else {
            uint32_t base = generation == HvsProbeScalerGeneration6C ? HVSPROBE_HVS6C_CTRL0 : HVSPROBE_HVS6D_CTRL0;
            uint32_t stride = generation == HvsProbeScalerGeneration6C ? HVSPROBE_HVS6C_STRIDE : HVSPROBE_HVS6D_STRIDE;
            uint32_t within;

            if (offset == HVSPROBE_HVS6_VERSION || offset == HVSPROBE_HVS6_CXM_SIZE ||
                offset == HVSPROBE_HVS6_CONTROL) {
                continue;
            }
            assert(offset >= base && offset < base + 3U * stride);
            within = (offset - base) % stride;
            // CTRL0, LPTRS, STATUS and DL, at the same distances from CTRL0
            // in both steppings.
            if (generation == HvsProbeScalerGeneration6C) {
                assert(within == 0x00U || within == 0x0CU || within == 0x14U || within == 0x18U);
            } else {
                assert(within == 0x00U || within == 0x10U || within == 0x18U || within == 0x1CU);
            }
        }
    }
}

static void
TestScaler5(void)
{
    static struct HvsProbeWalk walk;
    struct HvsProbeScaler      scaler;
    struct HvsProbeFramebufferMode mode = { .Width = 1920, .Height = 1080, .Pitch = 7680, .BitsPerPixel = 32 };
    struct Image*              image = ImageNew(0x8000U);
    struct HvsProbeWindow      window = ImageWindow(image, 0x7E400000ULL);
    uint32_t                   next;

    // Channel 1 runs 1920x1080 from the list at word 40: one unity RGBA8888
    // plane of the framebuffer at bus address 0xC0000000 + 0x3e000000, one
    // scaled RGB565 plane, and the end word.
    ImageSet(image, HVSPROBE_HVS5_DISPCTRL, 0x80000000U);
    ImageSet(image, HVSPROBE_HVS5_DISPID, 0x00000005U);
    ImageSet(image, HVSPROBE_HVS5_DISPCTRL0 + 0x10U, 0x80000000U | (1920U << 16) | 1080U);
    ImageSet(image, HVSPROBE_HVS5_DISPSTAT0 + 0x10U, (2U << 30) | 500U);
    ImageSet(image, HVSPROBE_HVS5_DISPLIST0 + 4U, 40U);
    ImageSet(image, HVSPROBE_HVS5_DISPLACT0 + 4U, 48U);
    next = PutPlane5(image, 40U, 1, 7U, 1920U, 1080U, 7680U, 0xFE000000U);
    next = PutPlane5(image, next, 0, 4U, 640U, 480U, 1280U, 0xC1000000U);
    ImageSet(image, LIST(next), HVSPROBE_CTL0_END);

    assert(HvsProbeScalerRead(&window, HvsProbeNodeScaler5, &scaler) == HvsProbeScalerAnswers);
    assert(scaler.Generation == HvsProbeScalerGeneration5 && scaler.Enabled);
    assert(scaler.ListWords == HVSPROBE_HVS5_LIST_WORDS);
    assert(scaler.Channels[1].Enabled && scaler.Channels[1].Mode == HvsProbeChannelRun);
    assert(scaler.Channels[1].Width == 1920 && scaler.Channels[1].Height == 1080);
    assert(scaler.Channels[1].ListStart == 40U && scaler.Channels[1].ListOther == 48U);
    assert(scaler.Channels[0].Mode == HvsProbeChannelDisabled && !scaler.Channels[0].Enabled);

    LinesReset();
    HvsProbeScalerDescribe(&g_log, window.PhysicalBase, &scaler);
    assert(g_lines.Count == 4);
    ExpectLine("hvsprobe: scaler hvs5 at 0x7e400000: control 0x80000000 (enabled 1), id 0x00000005, "
        "list memory 4096 words");
    ExpectLine("hvsprobe: scaler channel 1: control 0x87800438 (enabled 1, 1920x1080), status 0x800001f4 "
        "(mode run), list start 40, active entry 48");

    HvsProbeScalerWalk(&window, &scaler, 1, &walk);
    assert(walk.End == HvsProbeWalkEndWord && walk.EndIndex == next && walk.EntryCount == 2);
    assert(walk.Entries[0].Decode == HvsProbePlaneDecoded && walk.Entries[0].Index == 40U);
    assert(walk.Entries[0].Format == 7U && walk.Entries[0].Unity && walk.Entries[0].Order == 2U);
    assert(walk.Entries[0].X == 10U && walk.Entries[0].Y == 20U);
    assert(walk.Entries[0].Width == 1920U && walk.Entries[0].Height == 1080U);
    assert(walk.Entries[0].Pitch == 7680U && walk.Entries[0].Pointer == 0xFE000000U);
    assert(walk.Entries[0].BitsPerPixel == 32U);
    assert(walk.Entries[1].Decode == HvsProbePlaneDecoded && !walk.Entries[1].Unity);
    assert(walk.Entries[1].Width == 640U && walk.Entries[1].Height == 480U);
    assert(walk.Entries[1].Pitch == 1280U && walk.Entries[1].Pointer == 0xC1000000U);
    ExpectScalerReads(image, HvsProbeScalerGeneration5, scaler.ListWords);

    LinesReset();
    HvsProbeWalkDescribe(&g_log, scaler.Generation, 1, &walk);
    ExpectLine("hvsprobe: channel 1 entry 0 at word 40: 8 words, control 0x4800c007, format 7 (rgba8888), "
        "order 2, layout 0, unity 1");
    ExpectLine("hvsprobe: channel 1 entry 0: position 10,20, source 1920x1080, pitch 7680, pointer 0xfe000000 "
        "(bits 31:30 3, bits 29:0 0x3e000000)");
    ExpectLine("hvsprobe: channel 1 entry 0 words: 4800c007 0014000a 0000fff0 04380780 c0c0c0c0 fe000000 "
        "c0c0c0c0 00001e00");
    ExpectLine("hvsprobe: channel 1 entry 1: position 10,20, source 640x480, pitch 1280, pointer 0xc1000000");
    ExpectLine("hvsprobe: channel 1 list: 2 entries, ended by an end word at word 57");

    // Only the first plane has the boot framebuffer's mode.
    assert(HvsProbeModeCompare(&walk.Entries[0], &mode) == HvsProbeModeMatches);
    assert(HvsProbeModeCompare(&walk.Entries[1], &mode) == HvsProbeModeSizeDiffers);
    LinesReset();
    HvsProbeModeDescribe(&g_log, 1, 0, &walk.Entries[0], &mode, HvsProbeModeMatches);
    HvsProbeModeDescribe(&g_log, 1, 1, &walk.Entries[1], &mode, HvsProbeModeSizeDiffers);
    ExpectLine("hvsprobe: channel 1 entry 0 matches the boot framebuffer mode (1920x1080, pitch 7680, 32 bits)");
    ExpectLine("hvsprobe: channel 1 entry 1 differs from the boot framebuffer mode in size: plane 640x480 "
        "pitch 1280 16 bits, framebuffer 1920x1080 pitch 7680 32 bits");

    // The format of generation 5 is 5 bits wide. A 10-bit RGB plane has
    // format 16, which a 4-bit field would read as format 0 (rgb332).
    next = PutPlane5(image, 40U, 1, 16U, 1920U, 1080U, 7680U, 0xFE000000U);
    ImageSet(image, LIST(next), HVSPROBE_CTL0_END);
    HvsProbeScalerWalk(&window, &scaler, 1, &walk);
    assert(walk.End == HvsProbeWalkEndWord && walk.EntryCount == 1);
    assert(walk.Entries[0].Decode == HvsProbePlaneDecoded && walk.Entries[0].Format == 16U);
    assert(walk.Entries[0].BitsPerPixel == 32U);
    assert(HvsProbeModeCompare(&walk.Entries[0], &mode) == HvsProbeModeMatches);
    LinesReset();
    HvsProbeWalkDescribe(&g_log, scaler.Generation, 1, &walk);
    ExpectLine("format 16 (rgba1010102), order 2, layout 0, unity 1");

    // Nothing answers: both identifying registers read 0.
    memset(image->Words, 0, sizeof(image->Words));
    image->ReadCount = 0;
    assert(HvsProbeScalerRead(&window, HvsProbeNodeScaler5, &scaler) == HvsProbeScalerSilent);
    assert(image->ReadCount == 2);

    // A window that ends at the list memory holds no list. Nothing is read.
    image->ReadCount = 0;
    image->Length = HVSPROBE_SCALER_LIST_OFFSET;
    window = ImageWindow(image, 0x7E400000ULL);
    assert(HvsProbeScalerRead(&window, HvsProbeNodeScaler5, &scaler) == HvsProbeScalerWindowTooSmall);
    assert(image->ReadCount == 0);

    // A window shorter than the list memory cuts the list to what it holds.
    ImageSet(image, HVSPROBE_HVS5_DISPCTRL, 0x80000000U);
    image->Length = HVSPROBE_SCALER_LIST_OFFSET + 0x100U;
    window = ImageWindow(image, 0x7E400000ULL);
    assert(HvsProbeScalerRead(&window, HvsProbeNodeScaler5, &scaler) == HvsProbeScalerAnswers);
    assert(scaler.ListWords == 0x40U);
    free(image);
    printf("scaler generation 5: ok\n");
}

static void
TestScaler6(
    enum HvsProbeScalerGeneration generation)
{
    static struct HvsProbeWalk walk;
    struct HvsProbeScaler      scaler;
    struct HvsProbeFramebufferMode mode = { .Width = 1920, .Height = 1080, .Pitch = 3840, .BitsPerPixel = 16 };
    struct Image*              image = ImageNew(0x1A000U);
    struct HvsProbeWindow      window = ImageWindow(image, 0x107C580000ULL);
    int                        c0 = generation == HvsProbeScalerGeneration6C;
    uint32_t                   control0 = c0 ? HVSPROBE_HVS6C_CTRL0 : HVSPROBE_HVS6D_CTRL0;
    uint32_t                   stride = c0 ? HVSPROBE_HVS6C_STRIDE : HVSPROBE_HVS6D_STRIDE;
    uint32_t                   status = c0 ? HVSPROBE_HVS6C_STATUS : HVSPROBE_HVS6D_STATUS;
    uint32_t                   dl = c0 ? HVSPROBE_HVS6C_DL : HVSPROBE_HVS6D_DL;
    uint32_t                   lptrs = c0 ? HVSPROBE_HVS6C_LPTRS : HVSPROBE_HVS6D_LPTRS;
    uint32_t                   next;

    // Channel 0 runs from the active list at word 16. Its one plane is a
    // unity RGB565 image at the 40-bit address 0x1_2345_6000.
    ImageSet(image, HVSPROBE_HVS6_VERSION, c0 ? 0x53U : 0x54U);
    ImageSet(image, HVSPROBE_HVS6_CXM_SIZE, 0x1000U);
    ImageSet(image, HVSPROBE_HVS6_CONTROL, 0x80000000U);
    ImageSet(image, control0, 0x80000000U | (1919U << 16) | 1079U);
    ImageSet(image, status, (2U << 13) | 100U);
    ImageSet(image, dl, 0xFFFFF000U | 16U);
    ImageSet(image, lptrs, 0xFFFFF000U | 32U);
    // Channel 2 is off. The same registers of the other stepping hold
    // markers, which must not be read.
    ImageSet(image, control0 + 2U * stride, 0x1U);
    ImageSet(image, c0 ? HVSPROBE_HVS6D_CTRL0 : HVSPROBE_HVS6C_CTRL0, 0xBADBADU);
    next = PutPlane6(image, 16U, 1, 4U, 1920U, 1080U, 3840U, 0x123456000ULL);
    ImageSet(image, LIST(next), HVSPROBE_CTL0_END);

    assert(HvsProbeScalerRead(&window, HvsProbeNodeScaler6, &scaler) == HvsProbeScalerAnswers);
    assert(scaler.Generation == generation && scaler.Enabled && scaler.ListWords == 0x1000U);
    assert(scaler.Channels[0].Enabled && scaler.Channels[0].Mode == HvsProbeChannelRun);
    assert(scaler.Channels[0].ListStart == 16U && scaler.Channels[0].ListOther == 32U);
    assert(scaler.Channels[0].Width == 1919U && scaler.Channels[0].Height == 1079U);
    assert(!scaler.Channels[2].Enabled && scaler.Channels[2].Mode == HvsProbeChannelDisabled);

    LinesReset();
    HvsProbeScalerDescribe(&g_log, window.PhysicalBase, &scaler);
    assert(g_lines.Count == 4);
    ExpectLine(c0 ? "hvsprobe: scaler hvs6 c0 at 0x107c580000: version 0x00000053, control 0x80000000 (enabled 1), "
                    "list memory 4096 words"
                  : "hvsprobe: scaler hvs6 d0 at 0x107c580000: version 0x00000054, control 0x80000000 (enabled 1), "
                    "list memory 4096 words");
    ExpectLine("hvsprobe: scaler channel 0: control 0x877f0437 (enabled 1, width field 1919, lines field 1079), "
        "status 0x00004064 (mode run), active list 16, list head 32");

    HvsProbeScalerWalk(&window, &scaler, 0, &walk);
    assert(walk.End == HvsProbeWalkEndWord && walk.EntryCount == 1 && walk.EndIndex == next);
    assert(walk.Entries[0].Decode == HvsProbePlaneDecoded && walk.Entries[0].Format == 4U);
    assert(walk.Entries[0].Width == 1920U && walk.Entries[0].Height == 1080U);
    assert(walk.Entries[0].Pitch == 3840U && walk.Entries[0].Pointer == 0x123456000ULL);
    assert(walk.Entries[0].BitsPerPixel == 16U);
    ExpectScalerReads(image, generation, scaler.ListWords);

    LinesReset();
    HvsProbeWalkDescribe(&g_log, scaler.Generation, 0, &walk);
    ExpectLine("hvsprobe: channel 0 entry 0: position 10,20, source 1920x1080, pitch 3840, pointer 0x0123456000");
    assert(HvsProbeModeCompare(&walk.Entries[0], &mode) == HvsProbeModeMatches);

    // A scaled plane keeps position 1, so the words after it move by one.
    // The pitch is bits 16:0 of its word: 76800 needs bit 16, and the line
    // skip field above it (bits 26:24, here 5) is not part of the pitch.
    next = PutPlane6(image, 16U, 0, 7U, 800U, 600U, (5U << 24) | 76800U, 0xFF00001000ULL);
    ImageSet(image, LIST(next), HVSPROBE_CTL0_END);
    HvsProbeScalerWalk(&window, &scaler, 0, &walk);
    assert(walk.EntryCount == 1 && !walk.Entries[0].Unity);
    assert(walk.Entries[0].Width == 800U && walk.Entries[0].Height == 600U);
    assert(walk.Entries[0].Pitch == 76800U && walk.Entries[0].Pointer == 0xFF00001000ULL);

    // The list memory the scaler reports is cut to what the window holds.
    ImageSet(image, HVSPROBE_HVS6_CXM_SIZE, 0x100000U);
    assert(HvsProbeScalerRead(&window, HvsProbeNodeScaler6, &scaler) == HvsProbeScalerAnswers);
    assert(scaler.ListWords == (0x1A000U - HVSPROBE_SCALER_LIST_OFFSET) / 4U);

    // An unknown version is no scaler. Only the version is read.
    image->ReadCount = 0;
    ImageSet(image, HVSPROBE_HVS6_VERSION, 0x52U);
    assert(HvsProbeScalerRead(&window, HvsProbeNodeScaler6, &scaler) == HvsProbeScalerSilent);
    assert(image->ReadCount == 1 && image->Reads[0] == HVSPROBE_HVS6_VERSION);
    free(image);
    printf("scaler generation 6 %s: ok\n", c0 ? "c0" : "d0");
}

// A generation 5 scaler with list memory of listWords words, channel 0
// running from start. The image is left with every word 0.
static struct Image*
WalkImage(
    uint32_t               listWords,
    uint32_t               start,
    struct HvsProbeScaler* scaler)
{
    struct Image* image = ImageNew(HVSPROBE_SCALER_LIST_OFFSET + (uint64_t)listWords * 4U);

    *scaler = (struct HvsProbeScaler) { .Generation = HvsProbeScalerGeneration5, .ListWords = listWords };
    scaler->Channels[0].ListStart = start;
    scaler->Channels[0].Mode = HvsProbeChannelRun;
    return image;
}

static void
TestWalkMalformed(void)
{
    static struct HvsProbeWalk walk;
    struct HvsProbeScaler      scaler;
    struct HvsProbeWindow      window;
    struct Image*              image;
    uint32_t                   index;

    // No end word: entries of 4 words up to the end of the memory.
    image = WalkImage(64U, 0, &scaler);
    window = ImageWindow(image, 0);
    for (index = 0; index < 64U; index += 4U) {
        ImageSet(image, LIST(index), Control0(4U, 7U, 1) & ~HVSPROBE_CTL0_VALID);
    }
    HvsProbeScalerWalk(&window, &scaler, 0, &walk);
    assert(walk.End == HvsProbeWalkNoEndWord && walk.EndIndex == 64U && walk.EntryCount == 16U);
    assert(walk.Entries[3].Decode == HvsProbePlaneNotValid);
    ExpectScalerReads(image, HvsProbeScalerGeneration5, 64U);
    LinesReset();
    HvsProbeWalkDescribe(&g_log, scaler.Generation, 0, &walk);
    ExpectLine("hvsprobe: channel 0 entry 3 at word 12: 4 words, control 0x0400c007, valid bit clear");
    ExpectLine("hvsprobe: channel 0 list: 16 entries, malformed, the list memory ended without an end word at word 64");
    free(image);

    // A plane that runs past the list memory: its 8 words start 3 words
    // before the end. None of them is read.
    image = WalkImage(64U, 56U, &scaler);
    window = ImageWindow(image, 0);
    ImageSet(image, LIST(56U), Control0(5U, 7U, 1));
    ImageSet(image, LIST(61U), Control0(8U, 7U, 1));
    HvsProbeScalerWalk(&window, &scaler, 0, &walk);
    assert(walk.End == HvsProbeWalkPastMemory && walk.EndIndex == 61U && walk.EntryCount == 1U);
    assert(walk.Entries[0].Decode == HvsProbePlaneTooShort);
    ExpectScalerReads(image, HvsProbeScalerGeneration5, 64U);
    assert(!ImageWasRead(image, LIST(62U)) && !ImageWasRead(image, LIST(63U)));
    LinesReset();
    HvsProbeWalkDescribe(&g_log, scaler.Generation, 0, &walk);
    ExpectLine("hvsprobe: channel 0 entry 0 at word 56: 5 words, control 0x4500c007, too short to decode");
    ExpectLine("malformed, an entry runs past the list memory at word 61");
    free(image);

    // An entry of length 0 would never let the walk move on.
    image = WalkImage(64U, 8U, &scaler);
    window = ImageWindow(image, 0);
    HvsProbeScalerWalk(&window, &scaler, 0, &walk);
    assert(walk.End == HvsProbeWalkZeroLength && walk.EndIndex == 8U && walk.EntryCount == 0U);
    assert(image->ReadCount == 1);
    free(image);

    // More entries than the walk keeps.
    image = WalkImage(256U, 0, &scaler);
    window = ImageWindow(image, 0);
    for (index = 0; index < 20U * 4U; index += 4U) {
        ImageSet(image, LIST(index), Control0(4U, 7U, 1));
    }
    ImageSet(image, LIST(index), HVSPROBE_CTL0_END);
    HvsProbeScalerWalk(&window, &scaler, 0, &walk);
    assert(walk.End == HvsProbeWalkTooManyEntries && walk.EntryCount == HVSPROBE_MAX_ENTRIES);
    assert(walk.EndIndex == HVSPROBE_MAX_ENTRIES * 4U);
    free(image);

    // A list that starts outside the memory is not read at all.
    image = WalkImage(64U, 64U, &scaler);
    window = ImageWindow(image, 0);
    HvsProbeScalerWalk(&window, &scaler, 0, &walk);
    assert(walk.End == HvsProbeWalkStartOutside && walk.EntryCount == 0 && image->ReadCount == 0);
    LinesReset();
    HvsProbeWalkDescribe(&g_log, scaler.Generation, 0, &walk);
    ExpectLine("hvsprobe: channel 0 list: 0 entries, malformed, the list starts outside the list memory at word 64");
    free(image);

    // A YUV plane is kept with its raw words only. A long entry logs its
    // first HVSPROBE_RAW_WORDS words.
    image = WalkImage(64U, 0, &scaler);
    window = ImageWindow(image, 0);
    ImageSet(image, LIST(0), Control0(20U, 9U, 1));
    for (index = 1; index < 20U; index++) {
        ImageSet(image, LIST(index), index);
    }
    ImageSet(image, LIST(20U), HVSPROBE_CTL0_END);
    HvsProbeScalerWalk(&window, &scaler, 0, &walk);
    assert(walk.End == HvsProbeWalkEndWord && walk.EntryCount == 1);
    assert(walk.Entries[0].Decode == HvsProbePlaneFormatNotDecoded && walk.Entries[0].RawCount == HVSPROBE_RAW_WORDS);
    assert(!ImageWasRead(image, LIST(HVSPROBE_RAW_WORDS)));
    LinesReset();
    HvsProbeWalkDescribe(&g_log, scaler.Generation, 0, &walk);
    ExpectLine("format 9 (yuv420-2plane), not decoded");
    ExpectLine("hvsprobe: channel 0 entry 0 words: 5400c009 00000001 00000002 00000003 00000004 00000005 00000006 "
        "00000007 00000008 00000009 0000000a 0000000b ...");

    // The 10-bit YUV 4:2:0 formats (24 to 31) are named.
    ImageSet(image, LIST(0), Control0(20U, 27U, 1));
    HvsProbeScalerWalk(&window, &scaler, 0, &walk);
    assert(walk.EntryCount == 1 && walk.Entries[0].Format == 27U);
    assert(walk.Entries[0].Decode == HvsProbePlaneFormatNotDecoded);
    LinesReset();
    HvsProbeWalkDescribe(&g_log, scaler.Generation, 0, &walk);
    ExpectLine("format 27 (yuv420-10bit-13-4-3plane), not decoded");
    free(image);
    printf("malformed lists: ok\n");
}

static void
TestModeCompare(void)
{
    struct HvsProbeFramebufferMode mode = { .Width = 1280, .Height = 720, .Pitch = 5120, .BitsPerPixel = 32 };
    struct HvsProbePlane           plane = {
        .Decode = HvsProbePlaneDecoded, .Width = 1280, .Height = 720, .Pitch = 5120, .BitsPerPixel = 32
    };

    assert(HvsProbeModeCompare(&plane, &mode) == HvsProbeModeMatches);
    plane.Height = 721;
    assert(HvsProbeModeCompare(&plane, &mode) == HvsProbeModeSizeDiffers);
    plane.Height = 720;
    plane.Width = 1279;
    assert(HvsProbeModeCompare(&plane, &mode) == HvsProbeModeSizeDiffers);
    plane.Width = 1280;
    plane.Pitch = 5124;
    assert(HvsProbeModeCompare(&plane, &mode) == HvsProbeModePitchDiffers);
    plane.Pitch = 5120;
    plane.BitsPerPixel = 24;
    assert(HvsProbeModeCompare(&plane, &mode) == HvsProbeModeDepthDiffers);
    plane.BitsPerPixel = 32;
    plane.Decode = HvsProbePlaneFormatNotDecoded;
    assert(HvsProbeModeCompare(&plane, &mode) == HvsProbeModeNotDecoded);

    LinesReset();
    HvsProbeModeDescribe(&g_log, 2, 3, &plane, &mode, HvsProbeModeNotDecoded);
    HvsProbeModeDescribe(&g_log, 2, 3, &plane, &mode, HvsProbeModePitchDiffers);
    ExpectLine("hvsprobe: channel 2 entry 3 is not compared with the boot framebuffer, it was not decoded");
    ExpectLine("hvsprobe: channel 2 entry 3 differs from the boot framebuffer mode in pitch");
    printf("mode compare: ok\n");
}

int
main(void)
{
    TestNodeKinds();
    TestWindowRead();
    TestIommu();
    TestCache();
    TestPixelValve();
    TestScaler5();
    TestScaler6(HvsProbeScalerGeneration6C);
    TestScaler6(HvsProbeScalerGeneration6D);
    TestWalkMalformed();
    TestModeCompare();
    printf("hvsprobe_test: PASS\n");
    return 0;
}
