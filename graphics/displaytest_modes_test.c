/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The modes mode of the display board test (testing/target/displaytest/modes.c),
 * built unchanged against stand-ins of its calls. A small model of the display module
 * stands in for the service: it knows which slot has an image, which one is on the
 * screen, and refuses what the real module refuses.
 *
 * Cases:
 * - Every mode is shown once, in order, held, and mode 0 comes back at the end. At
 *   most two images live at a time, and only the last one is left.
 * - A mode whose image cannot be made is skipped, and the mode before stays on.
 * - A mode that fails at get_mode, at apply_state or without a presented event is
 *   counted. Mode 0 is shown again before the next one.
 * - The test fails when a mode failed, and when mode 0 cannot be shown again, in the
 *   middle and at the end. A skipped mode does not fail it.
 * - The picture: the border touches every edge at every size, and the blocks count
 *   the mode, for the sizes and the longest list the module can have.
 */
#include <assert.h>
#include <modes.h>
#include <os/syslog.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_LINES      256U
#define TEST_LINE_BYTES 256U
#define TEST_MODES      5U
#define TEST_CALLS      64U
#define TEST_MS         UINT64_C(1000000)

// The time each call of the model takes.
#define TEST_APPLY_MS 40U
#define TEST_TAKE_MS  17U

// No mode of the script.
#define TEST_NONE UINT32_MAX

/**
 * Whether the scaler still takes lists, as the script sets it for the mode FailShown.
 * Late: It takes the list, but after the program gave up.
 * Stuck: It never takes the list, which stays pending.
 */
enum TestScaler {
    TestScalerRuns,
    TestScalerLate,
    TestScalerStuck
};

/** The state of one slot. Pending: Its list was given, and not taken yet. */
enum TestSlotState {
    TestSlotFree,
    TestSlotHeld,
    TestSlotPending,
    TestSlotOnScreen
};

/**
 * The script and the model of one run.
 * FailRead, FailMake, FailApply, FailShown: The mode whose call fails, each time or
 *                                           from the call FailFrom of that kind on.
 * Applied: The modes that were applied, in order, with the failed ones.
 * Held: The modes on the screen at each sleep.
 */
struct TestDisplay {
    uint32_t                 ModeCount;
    uint32_t                 FailRead;
    uint32_t                 FailMake;
    uint32_t                 FailApply;
    uint32_t                 FailShown;
    uint32_t                 FailFrom;
    uint32_t                 Applied[TEST_CALLS];
    uint32_t                 AppliedCount;
    uint32_t                 Held[TEST_CALLS];
    uint32_t                 HeldCount;
    uint32_t                 Made;
    uint32_t                 Live;
    uint32_t                 MostLive;
    uint32_t                 LastRead;
    uint32_t                 ScreenMode;
    uint64_t                 Clock;
    enum TestScaler          Scaler;
    enum TestSlotState       Slots[DISPLAY_MODES_SLOTS];
    struct DisplayModesImage Images[DISPLAY_MODES_SLOTS];
};

static const struct DisplayModesMode g_modes[TEST_MODES] = {
    { 1920U, 1080U, 60000U, true },
    { 3840U, 2160U, 30000U, false },
    { 1366U, 768U, 59790U, false },
    { 720U, 480U, 59940U, false },
    { 640U, 480U, 59940U, false }
};

static char     g_lines[TEST_LINES][TEST_LINE_BYTES];
static uint32_t g_lineCount;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    (void)level;
    assert(g_lineCount < TEST_LINES);
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount++], TEST_LINE_BYTES, format, arguments);
    va_end(arguments);
}

static uint32_t
__LinesWith(
    _In_ const char* text)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_lineCount; i++) {
        if (strstr(g_lines[i], text) != NULL) {
            count++;
        }
    }
    return count;
}

static uint32_t
__Stride(
    _In_ uint32_t width)
{
    return (width * 4U + 63U) / 64U * 64U;
}

/////////////////////////////////////////////////////////////////////////////
// The model of the display module

static oserr_t
__ReadMode(void* context, uint32_t index, struct DisplayModesMode* modeOut)
{
    struct TestDisplay* display = context;

    if (index >= display->ModeCount) {
        return OS_ENOENT;
    }
    if (index == display->FailRead) {
        return OS_EDEVFAULT;
    }
    display->LastRead = index;
    *modeOut = g_modes[index];
    return OS_EOK;
}

static oserr_t
__MakeImage(void* context, uint32_t slot, uint32_t width, uint32_t height, struct DisplayModesImage* imageOut)
{
    struct TestDisplay*       display = context;
    struct DisplayModesImage* image;

    // The program leaves no image behind when it takes a slot again.
    assert(slot < DISPLAY_MODES_SLOTS && display->Slots[slot] == TestSlotFree);
    display->Made++;
    if (display->LastRead == display->FailMake && display->Made > display->FailFrom) {
        return OS_EOOM;
    }
    image = &display->Images[slot];
    image->Width = width;
    image->Height = height;
    image->Stride = __Stride(width);

    // The address sanitizer sees a pixel outside the image.
    image->Pixels = malloc((size_t)image->Stride * height);
    assert(image->Pixels != NULL);
    display->Slots[slot] = TestSlotHeld;
    display->Live++;
    if (display->Live > display->MostLive) {
        display->MostLive = display->Live;
    }
    *imageOut = *image;
    return OS_EOK;
}

static bool
__HasPending(const struct TestDisplay* display)
{
    return display->Scaler == TestScalerStuck ||
           display->Slots[0] == TestSlotPending || display->Slots[1] == TestSlotPending;
}

static oserr_t
__Apply(void* context, uint32_t slot, uint32_t mode, uint32_t refreshMillihertz)
{
    struct TestDisplay* display = context;

    assert(display->Slots[slot] == TestSlotHeld && display->AppliedCount < TEST_CALLS);
    display->Clock += TEST_APPLY_MS * TEST_MS;
    display->Applied[display->AppliedCount++] = mode;
    if (mode >= display->ModeCount) {
        return OS_ENOENT;
    }
    if (display->Images[slot].Width != g_modes[mode].Width || display->Images[slot].Height != g_modes[mode].Height) {
        return OS_EINVALPARAMS;
    }

    // The pauses between two tries follow from the rate of the mode that is applied.
    assert(refreshMillihertz == g_modes[mode].RefreshMillihertz);
    if (__HasPending(display)) {
        return OS_EBUSY;
    }
    if (mode == display->FailApply && display->AppliedCount > display->FailFrom) {
        // The output is off, and the old image is released.
        if (display->Slots[1U - slot] == TestSlotOnScreen) {
            display->Slots[1U - slot] = TestSlotHeld;
        }
        display->ScreenMode = TEST_NONE;
        return OS_EDEVFAULT;
    }
    display->Slots[slot] = TestSlotPending;
    return OS_EOK;
}

static oserr_t
__WaitShown(void* context, uint32_t slot)
{
    struct TestDisplay* display = context;
    uint32_t            mode = display->Applied[display->AppliedCount - 1U];

    assert(display->Slots[slot] == TestSlotPending);
    if (mode == display->FailShown) {
        display->Clock += 5000U * TEST_MS;
        if (display->Scaler != TestScalerLate) {
            display->Scaler = TestScalerStuck;
        }
        return OS_ETIMEOUT;
    }
    display->Clock += TEST_TAKE_MS * TEST_MS;
    display->Slots[slot] = TestSlotOnScreen;
    if (display->Slots[1U - slot] == TestSlotOnScreen) {
        display->Slots[1U - slot] = TestSlotHeld;
    }
    display->ScreenMode = mode;
    return OS_EOK;
}

static void
__DropImage(void* context, uint32_t slot)
{
    struct TestDisplay* display = context;

    // The picture on the screen is only given up when another one took its place.
    assert(display->Slots[slot] == TestSlotHeld || display->Slots[slot] == TestSlotPending);
    display->Slots[slot] = TestSlotFree;
    free(display->Images[slot].Pixels);
    display->Live--;
}

static uint64_t
__Now(void* context)
{
    return ((struct TestDisplay*)context)->Clock;
}

static void
__Sleep(void* context, uint64_t nanoseconds)
{
    struct TestDisplay* display = context;

    assert(nanoseconds == DISPLAY_MODES_HOLD_NS && display->HeldCount < TEST_CALLS);
    display->Clock += nanoseconds;
    display->Held[display->HeldCount++] = display->ScreenMode;
}

static struct TestDisplay
__Display(
    _In_ uint32_t modeCount)
{
    struct TestDisplay display = {
        .ModeCount = modeCount,
        .FailRead = TEST_NONE,
        .FailMake = TEST_NONE,
        .FailApply = TEST_NONE,
        .FailShown = TEST_NONE,
        .LastRead = TEST_NONE,
        .ScreenMode = TEST_NONE,
        .Clock = 1000U * TEST_MS
    };

    g_lineCount = 0;
    return display;
}

static oserr_t
__Run(
    _In_ struct TestDisplay* display)
{
    struct DisplayModesCalls calls = {
        .Context = display,
        .ReadMode = __ReadMode,
        .MakeImage = __MakeImage,
        .Apply = __Apply,
        .WaitShown = __WaitShown,
        .DropImage = __DropImage,
        .Now = __Now,
        .Sleep = __Sleep
    };
    oserr_t status;

    status = DisplayModesRun(&calls, display->ModeCount);

    // One result line, and the last one of the log.
    assert(__LinesWith("displaytest: PASS modes: ") + __LinesWith("displaytest: FAIL modes: ") == 1U);
    assert(__LinesWith("FAIL") == (status == OS_EOK ? 0U : 1U));
    assert(strstr(g_lines[g_lineCount - 1U], " modes: ") != NULL);
    assert(display->MostLive <= DISPLAY_MODES_SLOTS);
    for (uint32_t i = 0; i < DISPLAY_MODES_SLOTS; i++) {
        if (display->Slots[i] != TestSlotFree) {
            free(display->Images[i].Pixels);
        }
    }
    return status;
}

static void
__CheckList(
    _In_ const uint32_t* list,
    _In_ uint32_t        count,
    _In_ const uint32_t* expected,
    _In_ uint32_t        expectedCount)
{
    assert(count == expectedCount);
    assert(memcmp(list, expected, count * sizeof(uint32_t)) == 0);
}

#define CHECK_LIST(list, count, ...) \
    __CheckList(list, count, (const uint32_t[]) { __VA_ARGS__ }, \
                sizeof((const uint32_t[]) { __VA_ARGS__ }) / sizeof(uint32_t))

/////////////////////////////////////////////////////////////////////////////

static void
__TestAllShown(void)
{
    struct TestDisplay display = __Display(TEST_MODES);

    assert(__Run(&display) == OS_EOK);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 1, 2, 3, 4, 0);
    CHECK_LIST(display.Held, display.HeldCount, 0, 1, 2, 3, 4);
    assert(display.ScreenMode == 0U && display.Live == 1U && display.MostLive == 2U);
    assert(__LinesWith("displaytest: modes: the output has 5 modes, each is held for 4 s") == 1U);
    assert(__LinesWith("displaytest: mode 0: 1920x1080 @ 60000 mHz (preferred): shown after 57 ms, "
                       "apply_state answered after 40 ms") == 2U);
    assert(__LinesWith("displaytest: mode 1: 3840x2160 @ 30000 mHz: shown after 57 ms") == 1U);
    assert(__LinesWith("displaytest: PASS modes: 5 shown, 0 skipped, 0 failed, mode 0 is shown again") == 1U);

    // A list with one mode is over after that mode.
    display = __Display(1U);
    assert(__Run(&display) == OS_EOK);
    CHECK_LIST(display.Applied, display.AppliedCount, 0);
    CHECK_LIST(display.Held, display.HeldCount, 0);
    assert(__LinesWith("displaytest: PASS modes: 1 shown, 0 skipped, 0 failed, mode 0 is shown again") == 1U);

    // An output without modes has no mode 0.
    display = __Display(0U);
    assert(__Run(&display) == OS_ENOENT);
    assert(__LinesWith("displaytest: FAIL modes: 0 shown, 0 skipped, 0 failed, mode 0 cannot be shown again") == 1U);
}

static void
__TestSkipped(void)
{
    struct TestDisplay display = __Display(TEST_MODES);

    display.FailMake = 1U;
    assert(__Run(&display) == OS_EOK);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 2, 3, 4, 0);
    CHECK_LIST(display.Held, display.HeldCount, 0, 2, 3, 4);
    assert(__LinesWith("displaytest: mode 1: 3840x2160 @ 30000 mHz: skipped, its image could not be made: ") == 1U);
    assert(__LinesWith("displaytest: PASS modes: 4 shown, 1 skipped, 0 failed") == 1U);

    // Mode 0 itself has no image. The others are still shown, and the test fails at the
    // end.
    display = __Display(TEST_MODES);
    display.FailMake = 0U;
    assert(__Run(&display) == OS_EOOM);
    CHECK_LIST(display.Applied, display.AppliedCount, 1, 2, 3, 4);
    assert(__LinesWith("displaytest: FAIL modes: 4 shown, 1 skipped, 0 failed, mode 0 cannot be shown again: ") == 1U);
}

static void
__TestFailed(void)
{
    struct TestDisplay display = __Display(TEST_MODES);

    // The other modes are still shown, and the test fails at the end.
    display.FailApply = 1U;
    assert(__Run(&display) == OS_EDEVFAULT);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 1, 0, 2, 3, 4, 0);
    CHECK_LIST(display.Held, display.HeldCount, 0, 0, 2, 3, 4);
    assert(__LinesWith("displaytest: mode 1: 3840x2160 @ 30000 mHz: failed, apply_state answered ") == 1U);
    assert(__LinesWith("displaytest: FAIL modes: 4 shown, 0 skipped, 1 failed, mode 0 is shown again") == 1U);
    assert(display.Live == 1U);

    // The last mode fails. Mode 0 is back already and is not applied twice.
    display = __Display(TEST_MODES);
    display.FailApply = 4U;
    assert(__Run(&display) == OS_EDEVFAULT);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 1, 2, 3, 4, 0);

    // A mode that cannot be read fails as well.
    display = __Display(TEST_MODES);
    display.FailRead = 2U;
    assert(__Run(&display) == OS_EDEVFAULT);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 1, 0, 3, 4, 0);
    assert(__LinesWith("displaytest: mode 2: failed, get_mode answered ") == 1U);
    assert(__LinesWith("1 failed, mode 0 is shown again") == 1U);

    // A mode that is shown too late fails, and the others are still shown.
    display = __Display(TEST_MODES);
    display.FailShown = 1U;
    display.Scaler = TestScalerLate;
    assert(__Run(&display) == OS_ETIMEOUT);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 1, 0, 2, 3, 4, 0);
    assert(__LinesWith("displaytest: FAIL modes: 4 shown, 0 skipped, 1 failed, mode 0 is shown again") == 1U);

    // A failed mode counts next to a skipped one.
    display = __Display(TEST_MODES);
    display.FailMake = 1U;
    display.FailApply = 3U;
    assert(__Run(&display) == OS_EDEVFAULT);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 2, 3, 0, 4, 0);
    assert(__LinesWith("displaytest: FAIL modes: 3 shown, 1 skipped, 1 failed, mode 0 is shown again") == 1U);
}

static void
__TestModeZeroFails(void)
{
    struct TestDisplay display = __Display(TEST_MODES);

    // From the first try on.
    display.FailApply = 0U;
    assert(__Run(&display) == OS_EDEVFAULT);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 0);
    assert(display.HeldCount == 0U && display.Live == 0U);
    assert(__LinesWith("displaytest: FAIL modes: 0 shown, 0 skipped, 1 failed, mode 0 cannot be shown again: ") == 1U);

    // At the end only.
    display = __Display(TEST_MODES);
    display.FailApply = 0U;
    display.FailFrom = TEST_MODES;
    assert(__Run(&display) == OS_EDEVFAULT);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 1, 2, 3, 4, 0);
    assert(__LinesWith("displaytest: FAIL modes: 5 shown, 0 skipped, 0 failed, mode 0 cannot be shown again: ") == 1U);

    // No presented event: the list stays pending, so mode 0 is refused too.
    display = __Display(TEST_MODES);
    display.FailShown = 1U;
    assert(__Run(&display) == OS_EBUSY);
    CHECK_LIST(display.Applied, display.AppliedCount, 0, 1, 0);
    assert(__LinesWith("failed, no presented event 5040 ms after apply_state") == 1U);
}

/////////////////////////////////////////////////////////////////////////////
// The picture

static uint32_t
__Pixel(
    _In_ const struct DisplayModesImage* image,
    _In_ uint32_t                        x,
    _In_ uint32_t                        y)
{
    return image->Pixels[(size_t)y * (image->Stride / 4U) + x];
}

// Counts the blocks: pixels of the block colour whose left and upper neighbours have
// another one.
static uint32_t
__CountBlocks(
    _In_ const struct DisplayModesImage* image)
{
    uint32_t count = 0;

    for (uint32_t y = 1; y < image->Height; y++) {
        for (uint32_t x = 1; x < image->Width; x++) {
            if (__Pixel(image, x, y) == DISPLAY_MODES_BLOCK && __Pixel(image, x - 1U, y) != DISPLAY_MODES_BLOCK &&
                __Pixel(image, x, y - 1U) != DISPLAY_MODES_BLOCK) {
                count++;
            }
        }
    }
    return count;
}

static void
__TestPicture(void)
{
    static const uint32_t numbers[] = { 0U, 1U, 9U, 10U, 11U, 21U, 127U };

    for (uint32_t i = 0; i < TEST_MODES; i++) {
        for (size_t n = 0; n < sizeof(numbers) / sizeof(numbers[0]); n++) {
            struct DisplayModesImage image = {
                .Width = g_modes[i].Width, .Height = g_modes[i].Height, .Stride = __Stride(g_modes[i].Width)
            };
            uint32_t right = image.Width - 1U;
            uint32_t bottom = image.Height - 1U;

            image.Pixels = malloc((size_t)image.Stride * image.Height);
            assert(image.Pixels != NULL);
            DisplayModesPaint(&image, numbers[n]);
            for (uint32_t x = 0; x < image.Width; x++) {
                assert(__Pixel(&image, x, 0) == DISPLAY_MODES_BORDER && __Pixel(&image, x, bottom) == DISPLAY_MODES_BORDER);
            }
            for (uint32_t y = 0; y < image.Height; y++) {
                assert(__Pixel(&image, 0, y) == DISPLAY_MODES_BORDER && __Pixel(&image, right, y) == DISPLAY_MODES_BORDER);
            }

            // The border ends before the picture does, and has the same width on every
            // side.
            assert(__Pixel(&image, image.Height / 90U - 1U, bottom / 2U) == DISPLAY_MODES_BORDER);
            assert(__Pixel(&image, image.Height / 90U, bottom / 2U) != DISPLAY_MODES_BORDER);
            assert(__Pixel(&image, right - image.Height / 90U + 1U, bottom / 2U) == DISPLAY_MODES_BORDER);
            assert(__Pixel(&image, right - image.Height / 90U, bottom / 2U) == DISPLAY_MODES_BACKGROUND);
            assert(__CountBlocks(&image) == numbers[n]);
            free(image.Pixels);
        }
    }
}

int
main(void)
{
    __TestAllShown();
    __TestSkipped();
    __TestFailed();
    __TestModeZeroFails();
    __TestPicture();
    puts("displaytest modes: every mode, skipped and failed modes, mode 0 and the picture passed");
    return 0;
}
