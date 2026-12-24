/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * How the display board test applies a state (testing/target/displaytest/apply.c), built
 * unchanged against stand-ins of its calls. A small model of the display module answers
 * OS_EBUSY only while an earlier list is pending, as display-common does, and the clock
 * moves only with a call or a sleep.
 *
 * Cases:
 * - A free output takes the state at the first try, without a sleep and without a line.
 * - An earlier list that the scaler takes at the next frame, and one that waits for a mode
 *   switch of 1.6 seconds. The sleeps are half a frame at 60, 50, 30 and 24 Hz.
 * - A list that is never taken: OS_ETIMEOUT at the limit, and no try after it.
 * - An answer that comes after the limit: the state counts when it was taken, and a
 *   refused one is not tried again.
 * - Every other answer is the result at once, at the first try and after OS_EBUSY.
 * - A mode without a refresh rate is refused before any call.
 */
#include <apply.h>
#include <assert.h>
#include <os/syslog.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define TEST_LINE_BYTES 256U
#define TEST_MS         UINT64_C(1000000)
#define TEST_START      (5000U * TEST_MS)

/**
 * The script and the model of one run.
 * PendingUntil: The scaler takes the earlier list at this time.
 * CallTime: How long each call of apply_state takes.
 * Failure: What the module answers once no list is pending, OS_EOK for a state it takes.
 * Tries: The calls of apply_state.
 * Sleeps, LongestSleep, SleptTime: The sleeps between them.
 * LastTry: When the last call was sent.
 */
struct TestDisplay {
    uint64_t Clock;
    uint64_t PendingUntil;
    uint64_t CallTime;
    oserr_t  Failure;
    uint32_t Tries;
    uint32_t Sleeps;
    uint64_t LongestSleep;
    uint64_t SleptTime;
    uint64_t LastTry;
};

static char     g_line[TEST_LINE_BYTES];
static uint32_t g_lineCount;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    (void)level;
    va_start(arguments, format);
    vsnprintf(g_line, sizeof(g_line), format, arguments);
    va_end(arguments);
    g_lineCount++;
}

static oserr_t
__Apply(void* context)
{
    struct TestDisplay* display = context;

    display->Tries++;
    display->LastTry = display->Clock;
    display->Clock += display->CallTime;
    if (display->LastTry < display->PendingUntil) {
        return OS_EBUSY;
    }
    return display->Failure;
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

    assert(nanoseconds != 0);
    display->Sleeps++;
    display->SleptTime += nanoseconds;
    display->Clock += nanoseconds;
    if (nanoseconds > display->LongestSleep) {
        display->LongestSleep = nanoseconds;
    }
}

static struct TestDisplay
__Display(
    _In_ uint64_t pendingTime)
{
    struct TestDisplay display = {
        .Clock = TEST_START,
        .PendingUntil = TEST_START + pendingTime,
        .CallTime = TEST_MS,
        .Failure = OS_EOK
    };

    g_lineCount = 0;
    return display;
}

static oserr_t
__Run(
    _In_ struct TestDisplay* display,
    _In_ uint32_t            refreshMillihertz)
{
    struct DisplayApplyCalls calls = {
        .Context = display,
        .Apply = __Apply,
        .Now = __Now,
        .Sleep = __Sleep
    };

    return DisplayApplyRun(&calls, refreshMillihertz);
}

/////////////////////////////////////////////////////////////////////////////

static void
__TestFree(void)
{
    struct TestDisplay display = __Display(0);

    assert(__Run(&display, 60000U) == OS_EOK);
    assert(display.Tries == 1U && display.Sleeps == 0 && g_lineCount == 0);
}

static void
__TestBusyOnce(void)
{
    static const struct {
        uint32_t RefreshMillihertz;
        uint64_t HalfFrame;
    } rates[] = {
        { 60000U, 8333333U },
        { 59940U, 8341675U },
        { 50000U, 10000000U },
        { 30000U, 16666666U },
        { 24000U, 20833333U }
    };

    for (uint32_t i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
        // The first sleep is long enough for the scaler.
        struct TestDisplay display = __Display(rates[i].HalfFrame);

        assert(__Run(&display, rates[i].RefreshMillihertz) == OS_EOK);
        assert(display.Tries == 2U && display.Sleeps == 1U);
        assert(display.SleptTime == rates[i].HalfFrame);
        assert(g_lineCount == 1U && strstr(g_line, "2 tries, an earlier list was not taken yet") != NULL);
    }
}

static void
__TestBusyForASwitch(void)
{
    struct TestDisplay display = __Display(1600U * TEST_MS);

    assert(__Run(&display, 60000U) == OS_EOK);
    assert(display.LongestSleep == 8333333U);

    // The state is taken at most one sleep and one call after the output is free.
    assert(display.LastTry >= display.PendingUntil);
    assert(display.LastTry <= display.PendingUntil + 8333333U + TEST_MS);
    assert(g_lineCount == 1U);
}

static void
__TestBusyUntilTheLimit(void)
{
    struct TestDisplay display = __Display(UINT64_MAX / 2U);

    assert(__Run(&display, 60000U) == OS_ETIMEOUT);
    assert(display.Clock == TEST_START + DISPLAY_APPLY_WAIT_NS);
    assert(display.LastTry < TEST_START + DISPLAY_APPLY_WAIT_NS);
    assert(display.LongestSleep == 8333333U);
    assert(g_lineCount == 1U && strstr(g_line, "still answered OS_EBUSY after 3000 ms") != NULL);

    // The output gets free right at the limit. That is too late.
    display = __Display(DISPLAY_APPLY_WAIT_NS);
    assert(__Run(&display, 60000U) == OS_ETIMEOUT);
    assert(display.LastTry < display.PendingUntil);

    // Even a frame that is longer than the limit does not make the sleep longer.
    display = __Display(UINT64_MAX / 2U);
    assert(__Run(&display, 1U) == OS_ETIMEOUT);
    assert(display.Tries == 1U && display.Clock == TEST_START + DISPLAY_APPLY_WAIT_NS);
}

static void
__TestLateAnswer(void)
{
    struct TestDisplay display = __Display(UINT64_MAX / 2U);

    // The answer comes after the limit.
    display.CallTime = DISPLAY_APPLY_WAIT_NS + TEST_MS;
    assert(__Run(&display, 60000U) == OS_ETIMEOUT);
    assert(display.Tries == 1U && display.Sleeps == 0);

    display = __Display(0);
    display.CallTime = DISPLAY_APPLY_WAIT_NS + TEST_MS;
    assert(__Run(&display, 60000U) == OS_EOK);
}

static void
__TestOtherAnswers(void)
{
    static const oserr_t answers[] = { OS_ENOENT, OS_EINVALPARAMS, OS_EDEVFAULT, OS_EPROTOCOL, OS_ETIMEOUT };

    for (uint32_t i = 0; i < sizeof(answers) / sizeof(answers[0]); i++) {
        struct TestDisplay display = __Display(0);

        display.Failure = answers[i];
        assert(__Run(&display, 60000U) == answers[i]);
        assert(display.Tries == 1U && display.Sleeps == 0 && g_lineCount == 0);

        display = __Display(TEST_MS);
        display.Failure = answers[i];
        assert(__Run(&display, 60000U) == answers[i]);
        assert(display.Tries == 2U && display.Sleeps == 1U);
    }
}

static void
__TestNoRefreshRate(void)
{
    struct TestDisplay display = __Display(0);

    assert(__Run(&display, 0U) == OS_EINVALPARAMS);
    assert(display.Tries == 0 && display.Sleeps == 0 && g_lineCount == 1U);
}

int
main(void)
{
    __TestFree();
    __TestBusyOnce();
    __TestBusyForASwitch();
    __TestBusyUntilTheLimit();
    __TestLateAnswer();
    __TestOtherAnswers();
    __TestNoRefreshRate();
    printf("displaytest apply: ok\n");
    return 0;
}
