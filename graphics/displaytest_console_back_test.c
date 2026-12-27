/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The console-back mode of the display board test
 * (testing/target/displaytest/console_back.c), built unchanged with modes.c and apply.c
 * against stand-ins of its calls. A small model of the display module stands in for the
 * service. It shows the console while no client has control, and refuses what the real
 * module refuses: a second control session, a call without a session, a mode that does not
 * exist, a picture of another size than its mode, and a list while an earlier one is not
 * taken yet. The child runs its real steps on the same model when the program starts it.
 *
 * Cases:
 * - The good run: every line of both processes, the time that each picture and the log are
 *   on the screen, and what is on the screen at each numbered line, whose level must be one
 *   that syslogd draws.
 * - The choice of the mode: no mode of another size, a mode whose image cannot be made, no
 *   image at all.
 * - An apply_state that is refused as busy and tried again, and one that stays busy.
 * - Each call that can fail, in the program and in the child. The FAIL line names the step.
 * - A child that does not end in time, that ends cleanly, and that crashes too early.
 * - The command line of the child.
 *
 * What the host cannot show: that the log is on the screen of a board, that processd
 * reports the crash, and that the end of the process ends the session.
 */
#include <apply.h>
#include <assert.h>
#include <console_back.h>
#include <os/syslog.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_LINES      64U
#define TEST_LINE_BYTES 256U
#define TEST_MS         UINT64_C(1000000)
#define TEST_CHILD      500U

// The times the calls of the model take.
#define TEST_APPLY_MS   40U
#define TEST_TAKE_MS    17U
#define TEST_SPAWN_MS   30U
#define TEST_TIMEOUT_MS 5000U

// The largest image that can be made, unless a case sets another limit.
#define TEST_ALL_PIXELS (3840U * 2160U)

/** The two processes. A picture on the screen is named by its process. */
enum TestProcess {
    TestProgram = 0,
    TestChild,
    TestProcesses
};

/** What is on the screen. The first two have the numbers of the processes. */
enum TestScreen {
    TestScreenProgram = TestProgram,
    TestScreenChild = TestChild,
    TestScreenConsole
};

/** Who has the control session. */
enum TestControl {
    TestControlNone,
    TestControlTaken
};

/** The state of the image of a process. Pending: Its picture was sent, and not taken yet. */
enum TestImageState {
    TestImageNone,
    TestImageHeld,
    TestImagePending
};

/** The calls that can fail. */
enum TestCall {
    TestCallNone = 0,
    TestCallOpen,
    TestCallReadMode,
    TestCallMakeImage,
    TestCallApply,
    TestCallWaitShown,
    TestCallClose,
    TestCallSpawn,
    TestCallWaitChild
};

/**
 * What the child does.
 * Works: Its real steps.
 * EndsCleanly: Its real steps, and then exit(0) instead of the crash.
 * CrashesEarly: A crash without any step, after the time ChildDelayMs.
 */
enum TestChildScript {
    TestChildWorks,
    TestChildEndsCleanly,
    TestChildCrashesEarly
};

/** One line of the log. Since: How long the picture had been on the screen. */
struct TestLine {
    char               Text[TEST_LINE_BYTES];
    enum OSSysLogLevel Level;
    enum TestProcess   Process;
    enum TestScreen    Screen;
    uint64_t           Since;
};

/**
 * The script and the model of one run.
 * MaxPixels: A larger image cannot be made.
 * FailProcess, FailCall: The call that fails, each time that process sends it.
 * BusyMs: How long an earlier list is pending when a process applies first.
 * ChildDelayMs: The time the child needs to find the display, or until its early crash.
 * Running: The process that runs now. The child runs inside the spawn.
 * Applied, Tries: The mode that a process showed, and how often it sent apply_state.
 * ShownFor, LogBefore: How long the picture of a process was on the screen, and the log
 *                      before that process opened its session.
 * PendingUntil: The scaler takes the earlier list at this time.
 */
struct TestDisplay {
    const struct DisplayModesMode* Modes;
    uint32_t                       ModeCount;
    uint32_t                       MaxPixels;
    enum TestProcess               FailProcess;
    enum TestCall                  FailCall;
    uint32_t                       BusyMs[TestProcesses];
    uint32_t                       ChildDelayMs;
    enum TestChildScript           ChildScript;
    uint64_t                       Clock;
    enum TestProcess               Running;
    enum TestControl               Control;
    enum TestProcess               Controller;
    enum TestScreen                Screen;
    uint64_t                       ScreenSince;
    uint64_t                       PendingUntil;
    enum TestImageState            ImageStates[TestProcesses];
    struct DisplayModesImage       Images[TestProcesses];
    uint32_t                       Blocks[TestProcesses];
    uint32_t                       Applied[TestProcesses];
    uint32_t                       Tries[TestProcesses];
    uint64_t                       ShownFor[TestProcesses];
    uint64_t                       LogBefore[TestProcesses];
    uint32_t                       Children;
    uint64_t                       ChildStartedAt;
    uint64_t                       ChildEndsAt;
    struct DisplaySessionEndReport ChildReport;
};

/** The state that the stand-in of Apply sends, as displaytest.c does it. */
struct TestApply {
    struct TestDisplay* Display;
    uint32_t            Mode;
};

static const struct DisplayModesMode g_modes[] = {
    { 1920U, 1080U, 60000U, true },
    { 3840U, 2160U, 30000U, false },
    { 1920U, 1080U, 50000U, false },
    { 1280U, 720U, 59940U, false }
};

static struct TestLine     g_lines[TEST_LINES];
static uint32_t            g_lineCount;
static struct TestDisplay* g_display;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    struct TestLine* line = &g_lines[g_lineCount];
    va_list          arguments;

    assert(g_lineCount < TEST_LINES);
    g_lineCount++;
    va_start(arguments, format);
    vsnprintf(line->Text, sizeof(line->Text), format, arguments);
    va_end(arguments);
    line->Level = level;
    line->Process = g_display->Running;
    line->Screen = g_display->Screen;
    line->Since = g_display->Clock - g_display->ScreenSince;
}

static uint32_t
__LinesWith(
    _In_ const char* text)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < g_lineCount; i++) {
        if (strstr(g_lines[i].Text, text) != NULL) {
            count++;
        }
    }
    return count;
}

/////////////////////////////////////////////////////////////////////////////
// The model of the display module

static bool
__Fails(const struct TestDisplay* display, enum TestCall call)
{
    return display->FailCall == call && display->FailProcess == display->Running;
}

static bool
__HasControl(const struct TestDisplay* display)
{
    return display->Control == TestControlTaken && display->Controller == display->Running;
}

static void
__SetScreen(struct TestDisplay* display, enum TestScreen screen)
{
    if (display->Screen != TestScreenConsole) {
        display->ShownFor[display->Screen] = display->Clock - display->ScreenSince;
    }
    display->Screen = screen;
    display->ScreenSince = display->Clock;
}

// The session of the running process ends, by close or by the end of the process. The
// console gets the screen, with a list that the scaler takes at the next frame.
static void
__EndSession(struct TestDisplay* display)
{
    display->Control = TestControlNone;
    if (display->Screen != TestScreenConsole) {
        __SetScreen(display, TestScreenConsole);
        display->PendingUntil = display->Clock + TEST_TAKE_MS * TEST_MS;
    }
}

static oserr_t
__Open(void* context, uint32_t* modeCountOut)
{
    struct TestDisplay* display = context;

    if (__Fails(display, TestCallOpen)) {
        return OS_EPERMISSIONS;
    }
    if (display->Control == TestControlTaken) {
        return OS_EBUSY;
    }
    assert(display->Screen == TestScreenConsole);
    display->LogBefore[display->Running] = display->Clock - display->ScreenSince;
    display->Control = TestControlTaken;
    display->Controller = display->Running;
    *modeCountOut = display->ModeCount;
    return OS_EOK;
}

static oserr_t
__Close(void* context)
{
    struct TestDisplay* display = context;

    if (__Fails(display, TestCallClose)) {
        return OS_EPROTOCOL;
    }
    if (!__HasControl(display)) {
        return OS_ENOENT;
    }
    __EndSession(display);
    return OS_EOK;
}

static oserr_t
__ReadMode(void* context, uint32_t index, struct DisplayModesMode* modeOut)
{
    struct TestDisplay* display = context;

    if (__Fails(display, TestCallReadMode)) {
        return OS_EPROTOCOL;
    }
    if (!__HasControl(display) || index >= display->ModeCount) {
        return OS_ENOENT;
    }
    *modeOut = display->Modes[index];
    return OS_EOK;
}

static oserr_t
__MakeImage(void* context, uint32_t slot, uint32_t width, uint32_t height, struct DisplayModesImage* imageOut)
{
    struct TestDisplay*       display = context;
    struct DisplayModesImage* image = &display->Images[display->Running];

    assert(slot < DISPLAY_MODES_SLOTS && display->ImageStates[display->Running] == TestImageNone);
    if (!__HasControl(display)) {
        return OS_ENOENT;
    }

    // The memory of an image is only free again when the program has unmapped it.
    if (__Fails(display, TestCallMakeImage) || width * height > display->MaxPixels ||
        display->ImageStates[TestProgram] != TestImageNone) {
        return OS_EOOM;
    }
    image->Width = width;
    image->Height = height;
    image->Stride = width * 4U;
    image->Pixels = calloc(height, image->Stride);
    assert(image->Pixels != NULL);
    display->ImageStates[display->Running] = TestImageHeld;
    *imageOut = *image;
    return OS_EOK;
}

static oserr_t
__ApplyOnce(void* context)
{
    struct TestApply*               apply = context;
    struct TestDisplay*             display = apply->Display;
    enum TestProcess                process = display->Running;
    const struct DisplayModesImage* image = &display->Images[process];

    if (display->Tries[process] == 0U && display->BusyMs[process] != 0U) {
        display->PendingUntil = display->Clock + display->BusyMs[process] * TEST_MS;
    }
    display->Tries[process]++;
    if (__Fails(display, TestCallApply)) {
        return OS_EDEVFAULT;
    }
    if (!__HasControl(display) || apply->Mode >= display->ModeCount) {
        return OS_ENOENT;
    }
    if (image->Width != display->Modes[apply->Mode].Width || image->Height != display->Modes[apply->Mode].Height) {
        return OS_EINVALPARAMS;
    }
    if (display->Clock < display->PendingUntil) {
        return OS_EBUSY;
    }
    display->Clock += TEST_APPLY_MS * TEST_MS;
    display->Applied[process] = apply->Mode;
    display->ImageStates[process] = TestImagePending;
    return OS_EOK;
}

static uint64_t
__Now(void* context)
{
    return ((struct TestDisplay*)context)->Clock;
}

static void
__Sleep(void* context, uint64_t nanoseconds)
{
    ((struct TestDisplay*)context)->Clock += nanoseconds;
}

static uint64_t
__ApplyNow(void* context)
{
    return ((struct TestApply*)context)->Display->Clock;
}

static void
__ApplySleep(void* context, uint64_t nanoseconds)
{
    ((struct TestApply*)context)->Display->Clock += nanoseconds;
}

static oserr_t
__Apply(void* context, uint32_t slot, uint32_t mode, uint32_t refreshMillihertz)
{
    struct TestDisplay*      display = context;
    struct TestApply         apply = { .Display = display, .Mode = mode };
    struct DisplayApplyCalls calls = {
        .Context = &apply,
        .Apply = __ApplyOnce,
        .Now = __ApplyNow,
        .Sleep = __ApplySleep
    };

    // The pauses between two tries follow from the rate of the mode that is applied.
    assert(slot < DISPLAY_MODES_SLOTS && display->ImageStates[display->Running] == TestImageHeld);
    assert(mode >= display->ModeCount || refreshMillihertz == display->Modes[mode].RefreshMillihertz);
    return DisplayApplyRun(&calls, refreshMillihertz);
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
    enum TestProcess    process = display->Running;

    assert(slot < DISPLAY_MODES_SLOTS && display->ImageStates[process] == TestImagePending);
    if (__Fails(display, TestCallWaitShown)) {
        display->Clock += TEST_TIMEOUT_MS * TEST_MS;
        return OS_ETIMEOUT;
    }
    display->Clock += TEST_TAKE_MS * TEST_MS;
    display->ImageStates[process] = TestImageHeld;
    display->Blocks[process] = __CountBlocks(&display->Images[process]);
    __SetScreen(display, (enum TestScreen)process);
    return OS_EOK;
}

static void
__DropImage(void* context, uint32_t slot)
{
    struct TestDisplay* display = context;
    enum TestProcess    process = display->Running;

    // The release needs the session. The picture stays on the screen.
    assert(slot < DISPLAY_MODES_SLOTS && display->ImageStates[process] == TestImageHeld);
    assert(__HasControl(display));
    display->ImageStates[process] = TestImageNone;
    free(display->Images[process].Pixels);
}

/////////////////////////////////////////////////////////////////////////////
// The model of processd and of the child

static struct DisplayConsoleBackCalls
__Calls(struct TestDisplay* display);

static void
__EndProcess(void* context, enum DisplaySessionEndEnding how, int exitCode)
{
    struct TestDisplay* display = context;

    // Only the child ends, and only once.
    assert(display->Running == TestChild && display->ChildEndsAt == 0U);
    display->ChildReport.Ending = how;
    display->ChildReport.ExitCode = how == DisplaySessionEndCrashed ? -1 : exitCode;
    display->ChildEndsAt = display->Clock;

    // The crash comes with its picture on the screen.
    assert(how != DisplaySessionEndCrashed || (__HasControl(display) && display->Screen == TestScreenChild));

    // The kernel closes the handles and the mappings of the process.
    if (__HasControl(display)) {
        __EndSession(display);
    }
    if (display->ImageStates[TestChild] != TestImageNone) {
        display->ImageStates[TestChild] = TestImageNone;
        free(display->Images[TestChild].Pixels);
    }
}

static oserr_t
__SpawnChild(void* context, uuid_t* childOut)
{
    struct TestDisplay*            display = context;
    struct DisplayConsoleBackCalls calls = __Calls(display);

    if (__Fails(display, TestCallSpawn)) {
        return OS_EPERMISSIONS;
    }
    assert(display->Children == 0U);
    display->Children++;
    *childOut = TEST_CHILD;
    display->ChildStartedAt = display->Clock;
    display->Clock += TEST_SPAWN_MS * TEST_MS;

    // The whole life of the child runs here. The clock of the program is at its end only
    // after the wait.
    display->Running = TestChild;
    display->Clock += display->ChildDelayMs * TEST_MS;
    if (display->ChildScript == TestChildCrashesEarly) {
        display->ChildReport = (struct DisplaySessionEndReport) { -1, DisplaySessionEndCrashed };
        display->ChildEndsAt = display->Clock;
    } else {
        DisplayConsoleBackChildRun(&calls);
    }
    assert(display->ChildEndsAt != 0U);
    if (display->ChildScript == TestChildEndsCleanly) {
        display->ChildReport = (struct DisplaySessionEndReport) { 0, DisplaySessionEndExited };
    }
    display->Running = TestProgram;
    display->Clock = display->ChildStartedAt + TEST_SPAWN_MS * TEST_MS;
    return OS_EOK;
}

static oserr_t
__WaitChildExit(void* context, uuid_t child, uint64_t deadline, struct DisplaySessionEndReport* reportOut)
{
    struct TestDisplay* display = context;

    assert(child == TEST_CHILD && display->Children == 1U && deadline > display->Clock);
    if (__Fails(display, TestCallWaitChild)) {
        return OS_EUNKNOWN;
    }
    if (display->ChildEndsAt > deadline) {
        display->Clock = deadline;
        return OS_ETIMEOUT;
    }
    display->Clock = display->ChildEndsAt;
    *reportOut = display->ChildReport;
    return OS_EOK;
}

static struct DisplayConsoleBackCalls
__Calls(struct TestDisplay* display)
{
    struct DisplayConsoleBackCalls calls = {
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
        .Open = __Open,
        .Close = __Close,
        .SpawnChild = __SpawnChild,
        .WaitChildExit = __WaitChildExit,
        .EndProcess = __EndProcess
    };
    return calls;
}

/////////////////////////////////////////////////////////////////////////////

#define COUNT(array) ((uint32_t)(sizeof(array) / sizeof((array)[0])))

static struct TestDisplay
__Display(const struct DisplayModesMode* modes, uint32_t modeCount)
{
    struct TestDisplay display = {
        .Modes = modes,
        .ModeCount = modeCount,
        .MaxPixels = TEST_ALL_PIXELS,
        .Screen = TestScreenConsole,
        .ScreenSince = 1000U * TEST_MS,
        .Clock = 1000U * TEST_MS
    };
    return display;
}

static oserr_t
__Run(struct TestDisplay* display)
{
    struct DisplayConsoleBackCalls calls = __Calls(display);
    oserr_t                        status;

    g_display = display;
    g_lineCount = 0;
    status = DisplayConsoleBackRun(&calls);

    // One result line of the program, and the last one of the log.
    assert(__LinesWith("displaytest: PASS console-back: ") == (status == OS_EOK ? 1U : 0U));
    assert(__LinesWith("displaytest: FAIL ") == (status == OS_EOK ? 0U : 1U));
    assert(strstr(g_lines[g_lineCount - 1U].Text,
                  status == OS_EOK ? "PASS console-back: " : "FAIL console-back: ") != NULL);
    if (display->ImageStates[TestProgram] != TestImageNone) {
        free(display->Images[TestProgram].Pixels);
    }
    assert(status != OS_EOK || (display->ImageStates[TestProgram] == TestImageNone &&
                                display->Control == TestControlNone));
    return status;
}

static void
__TestGoodRun(void)
{
    static const char* const lines[] = {
        "displaytest: console-back: the log should be on the screen now, for 6 s, no client has opened the display",
        "displaytest: console-back: picture 1 shown in mode 1, 3840x2160 @ 30000 mHz, after 57 ms",
        "displaytest: console-back: line 1, written while picture 1 is on the screen",
        "displaytest: console-back: line 2, written while picture 1 is on the screen",
        "displaytest: console-back: line 3, written while picture 1 is on the screen",
        "displaytest: console-back: the log should be BACK on the screen now with the lines 1 to 3, for 6 s",
        "displaytest-child: console-back: starting",
        "displaytest: console-back: picture 2 shown in mode 1, 3840x2160 @ 30000 mHz, after 57 ms",
        "displaytest: console-back: line 4, written while picture 2 is on the screen",
        "displaytest: console-back: line 5, written while picture 2 is on the screen",
        "displaytest: console-back: line 6, written while picture 2 is on the screen",
        "displaytest-child: console-back: ending with abort() and without close, picture 2 is on the screen",
        "displaytest: console-back: processd reported the crash of the child, exit code -1",
        "displaytest: console-back: the log should be BACK on the screen now with the lines 4 to 6, for 6 s",
        "displaytest: PASS console-back: the steps of the test went as expected, the screen and the lines of syslogd "
        "are the check for the console itself"
    };
    struct TestDisplay display = __Display(g_modes, COUNT(g_modes));

    assert(__Run(&display) == OS_EOK);
    assert(g_lineCount == COUNT(lines));
    for (uint32_t i = 0; i < COUNT(lines); i++) {
        const struct TestLine* line = &g_lines[i];

        assert(strcmp(line->Text, lines[i]) == 0);
        if (strstr(line->Text, ": line ") != NULL) {
            // syslogd draws no trace line. The picture has been there for 2 seconds.
            assert(line->Level == OSSYSLOGLEVEL_DEBUG);
            assert(line->Screen == (enum TestScreen)line->Process && line->Since == 2000U * TEST_MS);
        }
        if (strstr(line->Text, "the log should be") != NULL || strstr(line->Text, "PASS") != NULL) {
            assert(line->Level == OSSYSLOGLEVEL_DEBUG && line->Screen == TestScreenConsole);
        }
    }
    assert(display.Blocks[TestProgram] == 1U && display.Blocks[TestChild] == 2U);
    assert(display.ShownFor[TestProgram] == 4000U * TEST_MS && display.ShownFor[TestChild] == 4000U * TEST_MS);

    // The log is there for 6 seconds each time. The start of the child comes on top.
    assert(display.LogBefore[TestProgram] == 6000U * TEST_MS);
    assert(display.LogBefore[TestChild] == (6000U + TEST_SPAWN_MS) * TEST_MS);
    assert(display.Clock - display.ScreenSince == 6000U * TEST_MS);
}

static void
__TestModeChoice(void)
{
    static const struct DisplayModesMode sameSize[] = {
        { 1920U, 1080U, 60000U, true },
        { 1920U, 1080U, 50000U, false }
    };
    static const struct DisplayModesMode sameWidth[] = {
        { 1920U, 1080U, 60000U, true },
        { 1920U, 1200U, 59950U, false }
    };
    static const struct DisplayModesMode sameHeight[] = {
        { 1920U, 1080U, 60000U, true },
        { 1440U, 1080U, 60000U, false }
    };
    struct TestDisplay display = __Display(sameSize, COUNT(sameSize));

    // Nothing of another size: both clients take mode 0 and say so.
    assert(__Run(&display) == OS_EOK);
    assert(display.Applied[TestProgram] == 0U && display.Applied[TestChild] == 0U);
    assert(__LinesWith("no usable mode of another size than 1920x1080, mode 0 is shown") == 2U);

    display = __Display(sameWidth, COUNT(sameWidth));
    assert(__Run(&display) == OS_EOK);
    assert(display.Applied[TestProgram] == 1U && __LinesWith("mode 0 is shown") == 0U);
    display = __Display(sameHeight, COUNT(sameHeight));
    assert(__Run(&display) == OS_EOK);
    assert(display.Applied[TestProgram] == 1U && __LinesWith("mode 0 is shown") == 0U);

    // The image of the first one cannot be made, so the next one of another size is taken.
    display = __Display(g_modes, COUNT(g_modes));
    display.MaxPixels = 1920U * 1080U;
    assert(__Run(&display) == OS_EOK);
    assert(display.Applied[TestProgram] == 3U && display.Applied[TestChild] == 3U);
    assert(__LinesWith("mode 1: 3840x2160 is passed over, its image could not be made: ") == 2U);
    assert(__LinesWith("mode 0 is shown") == 0U);

    // Only mode 0 is left.
    display = __Display(g_modes, 3U);
    display.MaxPixels = 1920U * 1080U;
    assert(__Run(&display) == OS_EOK);
    assert(display.Applied[TestProgram] == 0U && __LinesWith("mode 0 is shown") == 2U);

    // No image at all, and no mode at all.
    display = __Display(g_modes, COUNT(g_modes));
    display.MaxPixels = 0U;
    assert(__Run(&display) == OS_EOOM);
    assert(__LinesWith("the image of mode 0 could not be made: ") == 1U);
    assert(__LinesWith("FAIL console-back: step 2 (picture in another mode) failed: ") == 1U);
    assert(display.Tries[TestProgram] == 0U && display.Children == 0U);
    display = __Display(g_modes, 0U);
    assert(__Run(&display) == OS_ENOENT);
}

static void
__TestBusy(void)
{
    struct TestDisplay display = __Display(g_modes, COUNT(g_modes));

    // An earlier list is taken after the start of its mode.
    display.BusyMs[TestProgram] = 1600U;
    display.BusyMs[TestChild] = 100U;
    assert(__Run(&display) == OS_EOK);
    assert(display.Tries[TestProgram] > 1U && display.Tries[TestChild] > 1U);
    assert(__LinesWith("tries, an earlier list was not taken yet") == 2U);

    // It is never taken.
    display = __Display(g_modes, COUNT(g_modes));
    display.BusyMs[TestProgram] = 60000U;
    assert(__Run(&display) == OS_ETIMEOUT);
    assert(__LinesWith("FAIL console-back: step 2 (picture in another mode) failed: ") == 1U);
}

/** One failing call, the status of the run and the step its FAIL line names. */
struct TestFailure {
    enum TestProcess Process;
    enum TestCall    Call;
    oserr_t          Status;
    const char*      Step;
};

static const struct TestFailure g_failures[] = {
    { TestProgram, TestCallOpen, OS_EPERMISSIONS, "step 2 (picture in another mode)" },
    { TestProgram, TestCallReadMode, OS_EPROTOCOL, "step 2 (picture in another mode)" },
    { TestProgram, TestCallMakeImage, OS_EOOM, "step 2 (picture in another mode)" },
    { TestProgram, TestCallApply, OS_EDEVFAULT, "step 2 (picture in another mode)" },
    { TestProgram, TestCallWaitShown, OS_ETIMEOUT, "step 2 (picture in another mode)" },
    { TestProgram, TestCallClose, OS_EPROTOCOL, "step 4 (close the session)" },
    { TestProgram, TestCallSpawn, OS_EPERMISSIONS, "step 5 (client that dies)" },
    { TestProgram, TestCallWaitChild, OS_EUNKNOWN, "step 5 (client that dies)" },
    { TestChild, TestCallOpen, OS_EUNKNOWN, "step 5 (client that dies)" },
    { TestChild, TestCallReadMode, OS_EUNKNOWN, "step 5 (client that dies)" },
    { TestChild, TestCallMakeImage, OS_EUNKNOWN, "step 5 (client that dies)" },
    { TestChild, TestCallApply, OS_EUNKNOWN, "step 5 (client that dies)" },
    { TestChild, TestCallWaitShown, OS_EUNKNOWN, "step 5 (client that dies)" }
};

static void
__TestFailures(void)
{
    for (uint32_t i = 0; i < COUNT(g_failures); i++) {
        const struct TestFailure* failure = &g_failures[i];
        struct TestDisplay        display = __Display(g_modes, COUNT(g_modes));
        uint32_t                  children = strncmp(failure->Step, "step 5", 6U) == 0 ? 1U : 0U;

        display.FailProcess = failure->Process;
        display.FailCall = failure->Call;
        assert(__Run(&display) == failure->Status);
        assert(strstr(g_lines[g_lineCount - 1U].Text, failure->Step) != NULL);

        // No step follows. A child that failed exits with 1 and no crash.
        assert(display.Children == (failure->Call == TestCallSpawn ? 0U : children));
        assert(__LinesWith("with the lines 4 to 6") == 0U);
        if (failure->Process == TestChild) {
            assert(__LinesWith("displaytest-child: FAIL console-back: showing the picture failed: ") == 1U);
            assert(__LinesWith("the child ended with exit code 1 and no crash report") == 1U);
            assert(__LinesWith(": line 4") == 0U);
        }
    }
}

static void
__TestChildEnds(void)
{
    struct TestDisplay display = __Display(g_modes, COUNT(g_modes));

    // The child ends just inside the limit, which counts from its start.
    display.ChildDelayMs = 40000U - TEST_SPAWN_MS - TEST_APPLY_MS - TEST_TAKE_MS - 4000U;
    assert(__Run(&display) == OS_EOK);

    // A millisecond more is too late.
    display = __Display(g_modes, COUNT(g_modes));
    display.ChildDelayMs = 40001U - TEST_SPAWN_MS - TEST_APPLY_MS - TEST_TAKE_MS - 4000U;
    assert(__Run(&display) == OS_ETIMEOUT);
    assert(display.Clock == display.ChildStartedAt + 40000U * TEST_MS);
    assert(__LinesWith("no child_exited for process 500 within 40 s: ") == 1U);
    assert(__LinesWith("FAIL console-back: step 5 (client that dies) failed: ") == 1U);

    display = __Display(g_modes, COUNT(g_modes));
    display.ChildScript = TestChildEndsCleanly;
    assert(__Run(&display) == OS_EUNKNOWN);
    assert(__LinesWith("the child ended with exit code 0 and no crash report") == 1U);
    assert(__LinesWith("FAIL console-back: step 5 (client that dies) failed: ") == 1U);

    display = __Display(g_modes, COUNT(g_modes));
    display.ChildScript = TestChildCrashesEarly;
    assert(__Run(&display) == OS_EUNKNOWN);
    assert(__LinesWith("the child crashed after 30 ms, before it can have held its picture") == 1U);

    // A millisecond less than the time of the picture is still too early.
    display = __Display(g_modes, COUNT(g_modes));
    display.ChildScript = TestChildCrashesEarly;
    display.ChildDelayMs = 3999U - TEST_SPAWN_MS;
    assert(__Run(&display) == OS_EUNKNOWN);
    assert(__LinesWith("the child crashed after 3999 ms, before it can have held its picture") == 1U);
    assert(__LinesWith("FAIL console-back: step 5 (client that dies) failed: ") == 1U);

    // From exactly that time on the report is taken.
    display = __Display(g_modes, COUNT(g_modes));
    display.ChildScript = TestChildCrashesEarly;
    display.ChildDelayMs = 4000U - TEST_SPAWN_MS;
    assert(__Run(&display) == OS_EOK);
}

static void
__TestCommandLine(void)
{
    assert(strcmp(DISPLAY_CONSOLE_BACK_CHILD_ARGUMENTS,
                  "--api-path /service/displaytest-console-back-child --console-back-child") == 0);
    assert(DisplayConsoleBackIsChild(DISPLAY_CONSOLE_BACK_CHILD_ARGUMENTS));

    // The program itself, and the children of the other modes. The path alone makes no
    // child.
    assert(!DisplayConsoleBackIsChild("--api-path /service/displaytest"));
    assert(!DisplayConsoleBackIsChild("--api-path /service/displaytest-console-back-child"));
    assert(!DisplayConsoleBackIsChild("--api-path /service/displaytest-child-crash --session-end-child crash"));
}

int
main(void)
{
    __TestGoodRun();
    __TestModeChoice();
    __TestBusy();
    __TestFailures();
    __TestChildEnds();
    __TestCommandLine();
    puts("displaytest console-back: the good run, the mode, busy states, each failure and the end of the child passed");
    return 0;
}
