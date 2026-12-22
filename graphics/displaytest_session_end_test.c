/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The session-end mode of the display board test
 * (testing/target/displaytest/session_end.c), built unchanged against
 * stand-ins of its calls. A script of the calls stands in for processd, the
 * child and the display module: when the child ends, what processd reports,
 * and how many opens find the child's session.
 *
 * Cases:
 * - The pass: both cases in order, the program opens only after the
 *   child_exited event, tries again while open answers OS_EBUSY with a pause
 *   between two tries, shows its picture, closes its session between the
 *   cases and keeps it after the last one, and logs the PASS line.
 * - Every failure ends the run with one FAIL line that names the case: the
 *   child cannot be started, no child_exited within the limit, a child that
 *   ended another way than its case asks (it failed before its end), a
 *   session that still lives after DISPLAY_SESSION_END_OPEN_WAIT_NS, another
 *   answer of open, a failed picture, a failed close.
 * - The child: it opens, shows the picture of its case and ends by exit(0)
 *   or abort() without close. A child that cannot open or show ends with
 *   exit(1).
 * - The command line of the child: written and read back, an unknown case,
 *   no option, a buffer too small.
 *
 * What the host cannot show: that processd sends child_exited after a
 * crash, that the kernel closes the child's handle when processd lets go of
 * its process, and that the display module's cleanup job then ends the
 * session. The board run shows them.
 */
#include <assert.h>
#include <os/syslog.h>
#include <session_end.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define TEST_LINES      32U
#define TEST_LINE_BYTES 256U
#define TEST_CALLS      512U

// The process handle the stand-in spawn gives the first child.
#define TEST_FIRST_CHILD 500U

/** The calls the script logs. */
enum TestCall {
    TestSpawn,
    TestWait,
    TestOpen,
    TestShow,
    TestClose,
    TestEnd,
    TestSleep
};

/**
 * The script and the log of one run.
 * BusyOpens: How many opens of each case answer OS_EBUSY before the first
 *            that answers OpenAnswer.
 * Reports: What processd reports for the child of each case.
 * WaitAnswer: The answer of WaitChildExit.
 */
struct TestScript {
    oserr_t                        SpawnAnswer;
    oserr_t                        WaitAnswer;
    struct DisplaySessionEndReport Reports[DisplaySessionEndCases];
    uint32_t                       BusyOpens[DisplaySessionEndCases];
    oserr_t                        OpenAnswer;
    oserr_t                        ShowAnswer;
    oserr_t                        CloseAnswer;
    enum TestCall                  Calls[TEST_CALLS];
    uint64_t                       Values[TEST_CALLS];
    uint32_t                       CallCount;
    uint32_t                       Children;
    uint32_t                       Opens;
    uint64_t                       Clock;
    uint64_t                       LastDeadline;
    enum DisplaySessionEndEnding   EndHow;
    int                            EndCode;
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
    va_start(arguments, format);
    if (g_lineCount < TEST_LINES) {
        vsnprintf(g_lines[g_lineCount++], TEST_LINE_BYTES, format, arguments);
    }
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

static void
__Log(
    _In_ struct TestScript* script,
    _In_ enum TestCall      call,
    _In_ uint64_t           value)
{
    assert(script->CallCount < TEST_CALLS);
    script->Calls[script->CallCount] = call;
    script->Values[script->CallCount] = value;
    script->CallCount++;
}

static uint32_t
__Count(
    _In_ const struct TestScript* script,
    _In_ enum TestCall            call)
{
    uint32_t count = 0;

    for (uint32_t i = 0; i < script->CallCount; i++) {
        if (script->Calls[i] == call) {
            count++;
        }
    }
    return count;
}

static oserr_t
__Spawn(void* context, enum DisplaySessionEndCase which, uuid_t* childOut)
{
    struct TestScript* script = context;

    __Log(script, TestSpawn, which);
    if (script->SpawnAnswer != OS_EOK) {
        return script->SpawnAnswer;
    }
    *childOut = TEST_FIRST_CHILD + script->Children++;
    return OS_EOK;
}

static oserr_t
__Wait(void* context, uuid_t child, uint64_t deadline, struct DisplaySessionEndReport* reportOut)
{
    struct TestScript* script = context;

    // The program waits only for the child it started last.
    assert(child == TEST_FIRST_CHILD + script->Children - 1U);
    __Log(script, TestWait, child);
    script->LastDeadline = deadline;
    if (script->WaitAnswer != OS_EOK) {
        return script->WaitAnswer;
    }
    *reportOut = script->Reports[script->Children - 1U];
    script->Opens = 0;
    return OS_EOK;
}

static oserr_t
__Open(void* context)
{
    struct TestScript* script = context;

    __Log(script, TestOpen, 0);
    if (script->Opens++ < script->BusyOpens[script->Children - 1U]) {
        return OS_EBUSY;
    }
    return script->OpenAnswer;
}

static oserr_t
__Show(void* context, uint32_t color)
{
    struct TestScript* script = context;

    __Log(script, TestShow, color);
    return script->ShowAnswer;
}

static oserr_t
__Close(void* context)
{
    struct TestScript* script = context;

    __Log(script, TestClose, 0);
    return script->CloseAnswer;
}

static void
__End(void* context, enum DisplaySessionEndEnding how, int exitCode)
{
    struct TestScript* script = context;

    __Log(script, TestEnd, (uint64_t)how);
    script->EndHow = how;
    script->EndCode = exitCode;
}

static uint64_t
__Now(void* context)
{
    struct TestScript* script = context;

    return script->Clock;
}

static void
__Sleep(void* context, uint64_t nanoseconds)
{
    struct TestScript* script = context;

    __Log(script, TestSleep, nanoseconds);
    script->Clock += nanoseconds;
}

static struct DisplaySessionEndCalls
__Calls(
    _In_ struct TestScript* script)
{
    struct DisplaySessionEndCalls calls = {
        .Context = script,
        .SpawnChild = __Spawn,
        .WaitChildExit = __Wait,
        .OpenControl = __Open,
        .ShowColor = __Show,
        .CloseControl = __Close,
        .EndProcess = __End,
        .Now = __Now,
        .Sleep = __Sleep
    };
    return calls;
}

/** A script in which both cases pass. */
static void
__Reset(
    _Out_ struct TestScript* script)
{
    memset(script, 0, sizeof(*script));
    script->Clock = UINT64_C(1000000000);
    script->Reports[DisplaySessionEndExit] = (struct DisplaySessionEndReport) {
        .ExitCode = 0, .Ending = DisplaySessionEndExited
    };
    script->Reports[DisplaySessionEndCrash] = (struct DisplaySessionEndReport) {
        .ExitCode = 1, .Ending = DisplaySessionEndCrashed
    };
    g_lineCount = 0;
}

static void
__TestPass(void)
{
    struct TestScript             script;
    struct DisplaySessionEndCalls calls = __Calls(&script);
    static const enum TestCall    expected[] = {
        TestSpawn, TestWait, TestOpen, TestSleep, TestOpen, TestSleep, TestOpen, TestShow, TestClose,
        TestSpawn, TestWait, TestOpen, TestShow
    };

    __Reset(&script);
    script.BusyOpens[DisplaySessionEndExit] = 2;
    assert(DisplaySessionEndRun(&calls) == OS_EOK);
    assert(script.CallCount == sizeof(expected) / sizeof(expected[0]));
    for (uint32_t i = 0; i < script.CallCount; i++) {
        assert(script.Calls[i] == expected[i]);
    }
    assert(script.Values[0] == DisplaySessionEndExit && script.Values[9] == DisplaySessionEndCrash);
    assert(script.Values[3] == DISPLAY_SESSION_END_OPEN_PAUSE_NS);
    assert(script.Values[7] == DISPLAY_SESSION_END_PARENT_COLOR && script.Values[12] == DISPLAY_SESSION_END_PARENT_COLOR);
    assert(script.LastDeadline == script.Clock + DISPLAY_SESSION_END_CHILD_WAIT_NS);
    assert(__LinesWith("displaytest: session-end case exit: starting the child") == 1);
    assert(__LinesWith("displaytest: session-end case crash: starting the child") == 1);
    assert(__LinesWith("displaytest: session-end case exit: control session open 40 ms after the child ended (3 tries)") ==
           1);
    assert(__LinesWith("exit code 1, crashed") == 1);
    assert(__LinesWith("displaytest: PASS session-end") == 1 && __LinesWith("FAIL") == 0);
}

static void
__TestFailures(void)
{
    struct TestScript             script;
    struct DisplaySessionEndCalls calls = __Calls(&script);

    // The child cannot be started.
    __Reset(&script);
    script.SpawnAnswer = OS_EPERMISSIONS;
    assert(DisplaySessionEndRun(&calls) == OS_EPERMISSIONS);
    assert(__LinesWith("displaytest: FAIL session-end case exit: starting the child returned") == 1);
    assert(__Count(&script, TestOpen) == 0 && __Count(&script, TestWait) == 0);

    // No child_exited: the program never opens.
    __Reset(&script);
    script.WaitAnswer = OS_ETIMEOUT;
    assert(DisplaySessionEndRun(&calls) == OS_ETIMEOUT);
    assert(__LinesWith("displaytest: FAIL session-end case exit: no child_exited") == 1);
    assert(__Count(&script, TestOpen) == 0);

    // The child of the exit case failed before its end, or crashed.
    __Reset(&script);
    script.Reports[DisplaySessionEndExit].ExitCode = 1;
    assert(DisplaySessionEndRun(&calls) != OS_EOK);
    assert(__LinesWith("displaytest: FAIL session-end case exit: the child ended with exit code 1") == 1);
    assert(__Count(&script, TestOpen) == 0);
    __Reset(&script);
    script.Reports[DisplaySessionEndExit].Ending = DisplaySessionEndCrashed;
    assert(DisplaySessionEndRun(&calls) != OS_EOK);
    assert(__LinesWith("and a crash report") == 1 && __Count(&script, TestOpen) == 0);

    // The child of the crash case exited without a crash report.
    __Reset(&script);
    script.Reports[DisplaySessionEndCrash] = (struct DisplaySessionEndReport) {
        .ExitCode = 1, .Ending = DisplaySessionEndExited
    };
    assert(DisplaySessionEndRun(&calls) != OS_EOK);
    assert(__LinesWith("displaytest: FAIL session-end case crash: the child ended with exit code 1 and no crash") ==
           1);
    assert(__Count(&script, TestOpen) == 1);

    // The child's session outlives the limit: open is tried with a pause
    // until DISPLAY_SESSION_END_OPEN_WAIT_NS have passed.
    __Reset(&script);
    script.BusyOpens[DisplaySessionEndExit] = UINT32_MAX;
    assert(DisplaySessionEndRun(&calls) == OS_ETIMEOUT);
    assert(__LinesWith("displaytest: FAIL session-end case exit: the control session of the child still lived") == 1);
    assert(__Count(&script, TestOpen) == DISPLAY_SESSION_END_OPEN_WAIT_NS / DISPLAY_SESSION_END_OPEN_PAUSE_NS + 1U);
    assert(__Count(&script, TestShow) == 0);

    // Another answer of open ends the case at once.
    __Reset(&script);
    script.OpenAnswer = OS_EPERMISSIONS;
    assert(DisplaySessionEndRun(&calls) == OS_EPERMISSIONS);
    assert(__LinesWith("displaytest: FAIL session-end case exit: open returned") == 1);
    assert(__Count(&script, TestOpen) == 1 && __Count(&script, TestSleep) == 0);

    // The picture or the close fails.
    __Reset(&script);
    script.ShowAnswer = OS_ETIMEOUT;
    assert(DisplaySessionEndRun(&calls) == OS_ETIMEOUT);
    assert(__LinesWith("displaytest: FAIL session-end case exit: showing the program's picture") == 1);
    __Reset(&script);
    script.CloseAnswer = OS_EUNKNOWN;
    assert(DisplaySessionEndRun(&calls) == OS_EUNKNOWN);
    assert(__LinesWith("displaytest: FAIL session-end: closing the program's session") == 1);
    assert(__Count(&script, TestSpawn) == 1);
}

static void
__TestChild(void)
{
    struct TestScript             script;
    struct DisplaySessionEndCalls calls = __Calls(&script);

    // The children: open, the picture of the case, the end without close.
    __Reset(&script);
    script.Children = 1;
    DisplaySessionEndChildRun(&calls, DisplaySessionEndExit);
    assert(script.CallCount == 3 && script.Calls[0] == TestOpen && script.Calls[1] == TestShow);
    assert(script.Values[1] == DISPLAY_SESSION_END_EXIT_CHILD_COLOR);
    assert(script.EndHow == DisplaySessionEndExited && script.EndCode == 0 && __Count(&script, TestClose) == 0);
    assert(__LinesWith("displaytest-child: case exit: picture shown, ending with exit(0) and without close") == 1);

    __Reset(&script);
    script.Children = 2;
    DisplaySessionEndChildRun(&calls, DisplaySessionEndCrash);
    assert(script.Values[1] == DISPLAY_SESSION_END_CRASH_CHILD_COLOR);
    assert(script.EndHow == DisplaySessionEndCrashed && __Count(&script, TestClose) == 0);
    assert(__LinesWith("displaytest-child: case crash: picture shown, ending with abort() and without close") == 1);

    // A child that fails exits with 1, also in the crash case.
    __Reset(&script);
    script.Children = 2;
    script.OpenAnswer = OS_EBUSY;
    DisplaySessionEndChildRun(&calls, DisplaySessionEndCrash);
    assert(script.EndHow == DisplaySessionEndExited && script.EndCode == 1 && __Count(&script, TestShow) == 0);
    assert(__LinesWith("displaytest-child: FAIL case crash: open returned") == 1);
    __Reset(&script);
    script.Children = 1;
    script.ShowAnswer = OS_ETIMEOUT;
    DisplaySessionEndChildRun(&calls, DisplaySessionEndExit);
    assert(script.EndHow == DisplaySessionEndExited && script.EndCode == 1);
}

static void
__TestCommandLine(void)
{
    enum DisplaySessionEndCase which = DisplaySessionEndCases;
    char                       line[128];
    char                       small[16];

    assert(DisplaySessionEndChildArguments(DisplaySessionEndCrash, line, sizeof(line)) == OS_EOK);
    assert(strcmp(line, "--api-path " DISPLAY_SESSION_END_CHILD_API_PATH "crash --session-end-child crash") == 0);
    assert(DisplaySessionEndChildCase(line, &which) == OS_EOK && which == DisplaySessionEndCrash);
    assert(DisplaySessionEndChildArguments(DisplaySessionEndExit, line, sizeof(line)) == OS_EOK);
    assert(DisplaySessionEndChildCase(line, &which) == OS_EOK && which == DisplaySessionEndExit);

    // processd puts the path before the arguments.
    assert(DisplaySessionEndChildCase("/initfs/services/displaytest.dll --session-end-child crash --x", &which) ==
           OS_EOK && which == DisplaySessionEndCrash);
    assert(DisplaySessionEndChildCase("--api-path /service/displaytest", &which) == OS_ENOENT);
    assert(DisplaySessionEndChildCase("--session-end-child crashed", &which) == OS_EINVALPARAMS);
    assert(DisplaySessionEndChildCase("--session-end-child ", &which) == OS_EINVALPARAMS);
    assert(DisplaySessionEndChildArguments(DisplaySessionEndExit, small, sizeof(small)) == OS_EBUFFER);
}

int
main(void)
{
    __TestPass();
    __TestFailures();
    __TestChild();
    __TestCommandLine();
    printf("displaytest_session_end_test: PASSED\n");
    return 0;
}
