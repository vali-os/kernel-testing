/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The hotplug mode of the display board test (testing/target/displaytest/hotplug.c),
 * built unchanged with modes.c against stand-ins of its calls. A small model of the
 * display module and of the cable stands in for the service. It refuses what the real
 * module refuses: a list that is gone, a picture of another size, a present while the
 * output is off or while a list is pending.
 *
 * Cases:
 * - The good run: the order of the calls, the three pictures, each line of the log, and
 *   one image left.
 * - The monitor that returns is another one, with a new list. The last picture has the
 *   size of that list.
 * - A cable that bounces, an event that repeats a state, and events that came before the
 *   program waits. All are counted, and the newest one decides.
 * - Each step that can fail ends the run with one FAIL line that names it: every call,
 *   both waits that run out, and a present that does not complete while the monitor is
 *   gone.
 */
#include <assert.h>
#include <hotplug.h>
#include <os/syslog.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_LINES      64U
#define TEST_LINE_BYTES 256U
#define TEST_EVENTS     8U
#define TEST_MS         UINT64_C(1000000)

// The times the calls of the model take.
#define TEST_APPLY_MS   40U
#define TEST_TAKE_MS    17U
#define TEST_TIMEOUT_MS 5000U

/** The state of one slot. Pending: Its picture was sent, and not taken yet. */
enum TestSlotState {
    TestSlotFree,
    TestSlotHeld,
    TestSlotPending,
    TestSlotOnScreen
};

/** The calls that can fail. */
enum TestCall {
    TestCallNone = 0,
    TestCallReadOutput,
    TestCallReadMode,
    TestCallMakeImage,
    TestCallApply,
    TestCallPresent,
    TestCallWaitShown,
    TestCallWaitEvent,
    TestCallCount
};

/** One list of modes, by its mode 0. */
struct TestList {
    uint32_t                Number;
    uint32_t                ModeCount;
    struct DisplayModesMode Mode;
};

/**
 * One event of the cable.
 * AfterPicture: The picture that must be on the screen before it comes (from 1).
 * DelayMs: The time from there, or from the event before it.
 * List: The list the output has from then on.
 */
struct TestEvent {
    uint32_t                 AfterPicture;
    uint32_t                 DelayMs;
    enum DisplayHotplugState State;
    const struct TestList*   List;
};

/**
 * The script and the model of one run.
 * FailCall, FailNumber: The call that fails, and which one of its kind (from 1).
 * Calls: How many calls of each kind came.
 * List, ReadNumber: The list of the output, and the number the program read last.
 * Blocks: The count of blocks of each picture that was shown.
 * StateAtPresent: The state of the monitor at the present.
 */
struct TestDisplay {
    const struct TestEvent*  Script;
    uint32_t                 ScriptCount;
    uint32_t                 NextEvent;
    uint64_t                 LastEventAt;
    enum TestCall            FailCall;
    uint32_t                 FailNumber;
    uint32_t                 Calls[TestCallCount];
    const struct TestList*   List;
    enum DisplayHotplugState State;
    uint32_t                 ReadNumber;
    struct DisplayModesMode  OutputMode;
    enum TestSlotState       Slots[DISPLAY_MODES_SLOTS];
    struct DisplayModesImage Images[DISPLAY_MODES_SLOTS];
    uint32_t                 Pictures;
    uint32_t                 Blocks[3];
    enum DisplayHotplugState StateAtPresent;
    uint64_t                 Clock;
};

static const struct TestList g_firstList = { 2U, 22U, { 1920U, 1080U, 60000U, true } };
static const struct TestList g_otherList = { 3U, 3U, { 1024U, 768U, 60004U, false } };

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

/////////////////////////////////////////////////////////////////////////////
// The model of the display module

// Counts a call and says whether the script lets it fail.
static bool
__Fails(struct TestDisplay* display, enum TestCall call)
{
    display->Calls[call]++;
    return display->FailCall == call && display->Calls[call] == display->FailNumber;
}

static oserr_t
__ReadOutput(void* context, struct DisplayHotplugOutput* outputOut)
{
    struct TestDisplay* display = context;

    if (__Fails(display, TestCallReadOutput)) {
        return OS_EPROTOCOL;
    }
    outputOut->State = display->State;
    outputOut->ListNumber = display->List->Number;
    outputOut->ModeCount = display->List->ModeCount;
    display->ReadNumber = display->List->Number;
    return OS_EOK;
}

static oserr_t
__ReadMode(void* context, uint32_t index, struct DisplayModesMode* modeOut)
{
    struct TestDisplay* display = context;

    assert(index == 0U);
    if (__Fails(display, TestCallReadMode)) {
        return OS_ENOENT;
    }
    *modeOut = display->List->Mode;
    return OS_EOK;
}

static oserr_t
__MakeImage(void* context, uint32_t slot, uint32_t width, uint32_t height, struct DisplayModesImage* imageOut)
{
    struct TestDisplay*       display = context;
    struct DisplayModesImage* image = &display->Images[slot];

    assert(slot < DISPLAY_MODES_SLOTS && display->Slots[slot] == TestSlotFree);
    if (__Fails(display, TestCallMakeImage)) {
        return OS_EOOM;
    }
    image->Width = width;
    image->Height = height;
    image->Stride = width * 4U;
    image->Pixels = calloc(height, image->Stride);
    assert(image->Pixels != NULL);
    display->Slots[slot] = TestSlotHeld;
    *imageOut = *image;
    return OS_EOK;
}

static bool
__HasPending(const struct TestDisplay* display)
{
    return display->Slots[0] == TestSlotPending || display->Slots[1] == TestSlotPending;
}

static bool
__HasSize(const struct DisplayModesImage* image, const struct DisplayModesMode* mode)
{
    return image->Width == mode->Width && image->Height == mode->Height;
}

static oserr_t
__Apply(void* context, uint32_t slot, uint32_t mode, uint32_t refreshMillihertz)
{
    struct TestDisplay* display = context;

    assert(display->Slots[slot] == TestSlotHeld);
    display->Clock += TEST_APPLY_MS * TEST_MS;
    if (__Fails(display, TestCallApply)) {
        return OS_EDEVFAULT;
    }
    if (mode != 0U || display->ReadNumber != display->List->Number) {
        return OS_ENOENT;
    }
    if (!__HasSize(&display->Images[slot], &display->List->Mode)) {
        return OS_EINVALPARAMS;
    }

    // The pauses between two tries follow from the rate of the mode that is applied.
    assert(refreshMillihertz == display->List->Mode.RefreshMillihertz);
    if (__HasPending(display)) {
        return OS_EBUSY;
    }
    display->OutputMode = display->List->Mode;
    display->Slots[slot] = TestSlotPending;
    return OS_EOK;
}

static oserr_t
__Present(void* context, uint32_t slot)
{
    struct TestDisplay* display = context;

    assert(display->Slots[slot] == TestSlotHeld);
    display->StateAtPresent = display->State;
    if (__Fails(display, TestCallPresent)) {
        return OS_EBUSY;
    }
    if (display->OutputMode.Width == 0U || !__HasSize(&display->Images[slot], &display->OutputMode)) {
        return OS_EINVALPARAMS;
    }
    if (__HasPending(display)) {
        return OS_EBUSY;
    }
    display->Slots[slot] = TestSlotPending;
    return OS_EOK;
}

// Counts the blocks of a picture: pixels of the block colour whose left and upper
// neighbours have another one.
static uint32_t
__CountBlocks(const struct DisplayModesImage* image)
{
    uint32_t count = 0;

    for (uint32_t y = 1; y < image->Height; y++) {
        const uint32_t* row = &image->Pixels[(size_t)y * (image->Stride / 4U)];

        for (uint32_t x = 1; x < image->Width; x++) {
            if (row[x] == DISPLAY_MODES_BLOCK && row[x - 1U] != DISPLAY_MODES_BLOCK &&
                *(&row[x] - image->Stride / 4U) != DISPLAY_MODES_BLOCK) {
                count++;
            }
        }
    }
    return count;
}

static oserr_t
__WaitShown(void* context, uint32_t slot)
{
    struct TestDisplay* display = context;

    assert(display->Slots[slot] == TestSlotPending);
    if (__Fails(display, TestCallWaitShown)) {
        display->Clock += TEST_TIMEOUT_MS * TEST_MS;
        return OS_ETIMEOUT;
    }
    display->Clock += TEST_TAKE_MS * TEST_MS;
    display->Slots[slot] = TestSlotOnScreen;
    if (display->Slots[1U - slot] == TestSlotOnScreen) {
        display->Slots[1U - slot] = TestSlotHeld;
    }
    assert(display->Pictures < 3U);
    display->Blocks[display->Pictures++] = __CountBlocks(&display->Images[slot]);
    display->LastEventAt = display->Clock;
    return OS_EOK;
}

static void
__DropImage(void* context, uint32_t slot)
{
    struct TestDisplay* display = context;

    // The picture on the screen is only given up when another one took its place.
    assert(display->Slots[slot] == TestSlotHeld);
    display->Slots[slot] = TestSlotFree;
    free(display->Images[slot].Pixels);
}

static uint64_t
__Now(void* context)
{
    return ((struct TestDisplay*)context)->Clock;
}

static void
__Sleep(void* context, uint64_t nanoseconds)
{
    (void)context;
    (void)nanoseconds;
    assert(false);
}

static oserr_t
__WaitEvent(void* context, uint64_t deadline, struct DisplayHotplugEvent* eventOut)
{
    struct TestDisplay*     display = context;
    const struct TestEvent* next = NULL;
    uint64_t                at = 0;

    if (__Fails(display, TestCallWaitEvent)) {
        return OS_EUNKNOWN;
    }
    assert(deadline == 0U || deadline <= display->Clock + 60000U * TEST_MS);

    // An event that has not happened yet comes when somebody waits long enough for it.
    if (display->NextEvent < display->ScriptCount) {
        next = &display->Script[display->NextEvent];
        at = display->LastEventAt + next->DelayMs * TEST_MS;
    }
    if (next == NULL || next->AfterPicture > display->Pictures ||
        at > (deadline != 0U ? deadline : display->Clock)) {
        if (deadline != 0U) {
            display->Clock = deadline;
        }
        return OS_ETIMEOUT;
    }
    if (at > display->Clock) {
        display->Clock = at;
    }
    display->NextEvent++;
    display->LastEventAt = at;
    display->State = next->State;
    display->List = next->List;
    eventOut->State = next->State;
    eventOut->Time = at;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////

static struct TestDisplay
__Display(const struct TestEvent* script, uint32_t count)
{
    struct TestDisplay display = {
        .Script = script,
        .ScriptCount = count,
        .List = &g_firstList,
        .State = DisplayHotplugConnected,
        .Clock = 1000U * TEST_MS
    };

    g_lineCount = 0;
    return display;
}

static oserr_t
__Run(struct TestDisplay* display)
{
    struct DisplayHotplugCalls calls = {
        .Context = display,
        .Modes = {
            .Context = display,
            .ReadMode = __ReadMode,
            .MakeImage = __MakeImage,
            .Apply = __Apply,
            .WaitShown = __WaitShown,
            .DropImage = __DropImage,
            .Now = __Now,
            .Sleep = __Sleep
        },
        .ReadOutput = __ReadOutput,
        .Present = __Present,
        .WaitEvent = __WaitEvent
    };
    uint32_t live = 0;
    oserr_t  status;

    status = DisplayHotplugRun(&calls);

    // One result line, and the last one of the log.
    assert(__LinesWith("displaytest: PASS hotplug: ") == (status == OS_EOK ? 1U : 0U));
    assert(__LinesWith("FAIL") == (status == OS_EOK ? 0U : 1U));
    assert(strstr(g_lines[g_lineCount - 1U], status == OS_EOK ? "PASS hotplug: " : "FAIL hotplug: ") != NULL);
    for (uint32_t i = 0; i < DISPLAY_MODES_SLOTS; i++) {
        if (display->Slots[i] != TestSlotFree) {
            live++;
            free(display->Images[i].Pixels);
        }
    }
    assert(status != OS_EOK || live == 1U);
    return status;
}

#define COUNT(array) ((uint32_t)(sizeof(array) / sizeof((array)[0])))

// The cable goes 3 seconds after the first picture and comes back 4 seconds after the
// second one.
static const struct TestEvent g_goodScript[] = {
    { 1U, 3000U, DisplayHotplugDisconnected, &g_firstList },
    { 2U, 4000U, DisplayHotplugConnected, &g_firstList }
};

static void
__TestGoodRun(void)
{
    static const char* const lines[] = {
        "displaytest: hotplug: monitor connected, mode list 2 with 22 modes, mode 0 is 1920x1080 @ 60000 mHz",
        "displaytest: hotplug: picture 0 shown after 57 ms",
        "displaytest: hotplug: PULL the HDMI cable now, within 60 s",
        "displaytest: hotplug: event 1: monitor not connected, 3000 ms after the first picture",
        "displaytest: hotplug: picture 1 shown after 17 ms",
        "displaytest: hotplug: PUT the HDMI cable BACK now, within 60 s",
        "displaytest: hotplug: event 2: monitor connected, 4017 ms after the event before",
        "displaytest: hotplug: monitor connected, mode list 2 with 22 modes, mode 0 is 1920x1080 @ 60000 mHz",
        "displaytest: hotplug: picture 2 shown after 57 ms",
        "displaytest: PASS hotplug: 2 events, mode 0 of list 2 is shown"
    };
    struct TestDisplay display = __Display(g_goodScript, COUNT(g_goodScript));

    assert(__Run(&display) == OS_EOK);
    assert(g_lineCount == COUNT(lines));
    for (uint32_t i = 0; i < COUNT(lines); i++) {
        assert(strcmp(g_lines[i], lines[i]) == 0);
    }
    assert(display.StateAtPresent == DisplayHotplugDisconnected);
    assert(display.Pictures == 3U && display.Blocks[0] == 0U && display.Blocks[1] == 1U && display.Blocks[2] == 2U);
    assert(display.Calls[TestCallApply] == 2U && display.Calls[TestCallPresent] == 1U);
}

// Another monitor comes back. The program must read the list again, or the module
// refuses the old number and the old size.
static void
__TestOtherMonitor(void)
{
    static const struct TestEvent script[] = {
        { 1U, 3000U, DisplayHotplugDisconnected, &g_firstList },
        { 2U, 4000U, DisplayHotplugConnected, &g_otherList }
    };
    struct TestDisplay display = __Display(script, COUNT(script));

    assert(__Run(&display) == OS_EOK);
    assert(display.OutputMode.Width == 1024U);
    assert(__LinesWith("monitor connected, mode list 3 with 3 modes, mode 0 is 1024x768 @ 60004 mHz") == 1U);
    assert(__LinesWith("displaytest: PASS hotplug: 2 events, mode 0 of list 3 is shown") == 1U);
}

static void
__TestManyEvents(void)
{
    // The new list of a monitor that is still there, then a pull that bounces within one
    // look of the program. The cable returns with an unknown state and a repeated one.
    static const struct TestEvent script[] = {
        { 1U, 1000U, DisplayHotplugConnected, &g_firstList },
        { 1U, 500U, DisplayHotplugDisconnected, &g_firstList },
        { 1U, 0U, DisplayHotplugConnected, &g_firstList },
        { 1U, 0U, DisplayHotplugDisconnected, &g_firstList },
        { 2U, 100U, DisplayHotplugDisconnected, &g_firstList },
        { 2U, 100U, DisplayHotplugUnknown, &g_firstList },
        { 2U, 100U, DisplayHotplugConnected, &g_otherList },
        { 2U, 0U, DisplayHotplugConnected, &g_otherList }
    };
    struct TestDisplay display = __Display(script, COUNT(script));

    assert(__Run(&display) == OS_EOK);
    assert(display.StateAtPresent == DisplayHotplugDisconnected && display.NextEvent == COUNT(script));
    assert(__LinesWith("displaytest: hotplug: event 1: monitor connected, 1000 ms after the first picture") == 1U);
    assert(__LinesWith("displaytest: hotplug: event 2: monitor not connected, 500 ms after the event before") == 1U);
    assert(__LinesWith("displaytest: hotplug: event 4: monitor not connected, 0 ms after the event before") == 1U);
    assert(__LinesWith("displaytest: hotplug: event 6: monitor not known, 100 ms after the event before") == 1U);
    assert(__LinesWith("displaytest: PASS hotplug: 8 events, mode 0 of list 3 is shown") == 1U);
}

/** One failing call, the status of the run and the step its FAIL line names. */
struct TestFailure {
    enum TestCall Call;
    uint32_t      Number;
    oserr_t       Status;
    const char*   Line;
};

static const struct TestFailure g_failures[] = {
    { TestCallReadOutput, 1U, OS_EPROTOCOL, "FAIL hotplug: step 1 (first picture) failed: " },
    { TestCallReadMode, 1U, OS_ENOENT, "FAIL hotplug: step 1 (first picture) failed: " },
    { TestCallMakeImage, 1U, OS_EOOM, "FAIL hotplug: step 1 (first picture) failed: " },
    { TestCallApply, 1U, OS_EDEVFAULT, "FAIL hotplug: step 1 (first picture) failed: " },
    { TestCallWaitShown, 1U, OS_ETIMEOUT, "FAIL hotplug: step 1 (first picture) failed: " },
    { TestCallWaitEvent, 1U, OS_EUNKNOWN, "FAIL hotplug: step 2 (pull the cable) failed: " },
    { TestCallMakeImage, 2U, OS_EOOM, "FAIL hotplug: step 3 (present without a monitor) failed: " },
    { TestCallPresent, 1U, OS_EBUSY, "FAIL hotplug: step 3 (present without a monitor) failed: " },
    { TestCallWaitShown, 2U, OS_ETIMEOUT, "FAIL hotplug: step 3 (present without a monitor) failed: " },
    { TestCallWaitEvent, 3U, OS_EUNKNOWN, "FAIL hotplug: step 4 (put the cable back) failed: " },
    { TestCallReadOutput, 2U, OS_EPROTOCOL, "FAIL hotplug: step 5 (picture in the new list) failed: " },
    { TestCallReadMode, 2U, OS_ENOENT, "FAIL hotplug: step 5 (picture in the new list) failed: " },
    { TestCallMakeImage, 3U, OS_EOOM, "FAIL hotplug: step 5 (picture in the new list) failed: " },
    { TestCallApply, 2U, OS_EDEVFAULT, "FAIL hotplug: step 5 (picture in the new list) failed: " },
    { TestCallWaitShown, 3U, OS_ETIMEOUT, "FAIL hotplug: step 5 (picture in the new list) failed: " }
};

static void
__TestFailures(void)
{
    for (uint32_t i = 0; i < COUNT(g_failures); i++) {
        struct TestDisplay display = __Display(g_goodScript, COUNT(g_goodScript));

        display.FailCall = g_failures[i].Call;
        display.FailNumber = g_failures[i].Number;
        assert(__Run(&display) == g_failures[i].Status);
        assert(__LinesWith(g_failures[i].Line) == 1U);

        // The call that failed was the last of its kind, so no step follows.
        assert(display.Calls[g_failures[i].Call] == g_failures[i].Number);
    }
}

// The cable is not moved, or an event of another state is all that comes.
static void
__TestWaitsRunOut(void)
{
    static const struct TestEvent wrongState[] = { { 1U, 3000U, DisplayHotplugConnected, &g_firstList } };
    static const struct TestEvent tooLate[] = { { 1U, 60001U, DisplayHotplugDisconnected, &g_firstList } };
    static const struct TestEvent inTime[] = {
        { 1U, 59999U, DisplayHotplugDisconnected, &g_firstList },
        { 2U, 59999U, DisplayHotplugConnected, &g_firstList }
    };
    struct TestDisplay            display = __Display(NULL, 0U);
    uint64_t                      start = display.Clock + (TEST_APPLY_MS + TEST_TAKE_MS) * TEST_MS;

    assert(__Run(&display) == OS_ETIMEOUT);
    assert(display.Clock == start + 60000U * TEST_MS && display.Calls[TestCallPresent] == 0U);
    assert(__LinesWith("displaytest: hotplug: no event with the state \"not connected\" within 60 s") == 1U);
    assert(__LinesWith("0 events") == 1U);

    // An event of another state does not make the wait longer.
    display = __Display(wrongState, 1U);
    assert(__Run(&display) == OS_ETIMEOUT);
    assert(display.Clock == start + 60000U * TEST_MS);
    assert(__LinesWith("FAIL hotplug: step 2 (pull the cable) failed: ") == 1U && __LinesWith(", 1 events") == 1U);

    display = __Display(tooLate, 1U);
    assert(__Run(&display) == OS_ETIMEOUT);

    // The cable does not come back.
    display = __Display(g_goodScript, 1U);
    assert(__Run(&display) == OS_ETIMEOUT);
    assert(__LinesWith("displaytest: hotplug: no event with the state \"connected\" within 60 s") == 1U);
    assert(__LinesWith("FAIL hotplug: step 4 (put the cable back) failed: ") == 1U);
    assert(display.Calls[TestCallPresent] == 1U && display.Calls[TestCallApply] == 1U);

    display = __Display(inTime, COUNT(inTime));
    assert(__Run(&display) == OS_EOK);
}

int
main(void)
{
    __TestGoodRun();
    __TestOtherMonitor();
    __TestManyEvents();
    __TestFailures();
    __TestWaitsRunOut();
    puts("displaytest hotplug: the good run, another monitor, many events, each failure and both waits passed");
    return 0;
}
