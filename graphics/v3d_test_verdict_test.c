/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * The last line of the V3D board test program (V3dTestVerdictLine in
 * testing/target/v3dtest/test_run.c), from the results of its eleven tests
 * in the order the program runs them: clear, triangle, reset,
 * triangle-after-reset, view-cache, stale-handover, stale-gpu-write,
 * session-clear, session-triangle, session-write-while-busy and
 * session-many-buffers. For all 2048 combinations of passed and failed tests
 * the line is "v3d-test: PASS" when all passed, and otherwise
 * "v3d-test: FAIL (...)" with the names of the failed tests in that order,
 * separated by a comma and a space. A test without a verdict, one that never
 * ran, counts as failed. A buffer too short for the line gets a cut line
 * that is still terminated, and the verdict does not change. The line
 * with every test failed fits the program's buffer of 256 bytes
 * (__VERDICT_BYTES in v3dtest.c) and the 255 bytes the system log keeps.
 */
#include <test_run.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define TEST_COUNT 11U

// The size of the program's line buffer (__VERDICT_BYTES in v3dtest.c).
#define TEST_LINE_BYTES 256U

static const char* g_names[TEST_COUNT] = {
    "clear", "triangle", "reset", "triangle-after-reset", "view-cache", "stale-handover", "stale-gpu-write",
    "session-clear", "session-triangle", "session-write-while-busy", "session-many-buffers"
};

/** The line the test expects for a set of failed tests, one bit for each. */
static void
__Expected(
    _In_  uint32_t failed,
    _Out_ char*    line,
    _In_  size_t   size)
{
    uint32_t i;

    if (failed == 0) {
        snprintf(line, size, "v3d-test: PASS");
        return;
    }
    snprintf(line, size, "v3d-test: FAIL (");
    for (i = 0; i < TEST_COUNT; i++) {
        if ((failed & (1U << i)) == 0) {
            continue;
        }
        if (line[strlen(line) - 1U] != '(') {
            strncat(line, ", ", size - strlen(line) - 1U);
        }
        strncat(line, g_names[i], size - strlen(line) - 1U);
    }
    strncat(line, ")", size - strlen(line) - 1U);
}

static void
__AllCombinations(
    _In_ enum V3dTestVerdict failedVerdict)
{
    struct V3dTestResult        results[TEST_COUNT];
    const struct V3dTestResult* pointers[TEST_COUNT];
    char                        line[TEST_LINE_BYTES];
    char                        expected[TEST_LINE_BYTES + 64U];
    uint32_t                    failed;
    uint32_t                    i;

    for (failed = 0; failed < (1U << TEST_COUNT); failed++) {
        for (i = 0; i < TEST_COUNT; i++) {
            V3dTestResultInit(&results[i], "v3d-any");
            results[i].Verdict = (failed & (1U << i)) != 0 ? failedVerdict : V3dTestPassed;
            pointers[i] = &results[i];
        }
        __Expected(failed, expected, sizeof(expected));
        // The expected line is never cut, so every line fits and the system
        // log keeps all of it.
        assert(strlen(expected) < TEST_LINE_BYTES && strlen(expected) <= 255U);
        assert(V3dTestVerdictLine(pointers, g_names, TEST_COUNT, line, sizeof(line)) ==
               (failed == 0 ? V3dTestPassed : V3dTestFailed));
        if (strcmp(line, expected) != 0) {
            fprintf(stderr, "line \"%s\"\nexpected \"%s\"\n", line, expected);
            assert(0 && "the last line differs");
        }
    }
}

/** A short buffer: the line is cut and terminated, and the verdict stays. */
static void
__ShortBuffer(void)
{
    struct V3dTestResult        results[TEST_COUNT];
    const struct V3dTestResult* pointers[TEST_COUNT];
    char                        line[20];
    uint32_t                    i;

    for (i = 0; i < TEST_COUNT; i++) {
        V3dTestResultInit(&results[i], "v3d-any");
        results[i].Verdict = V3dTestFailed;
        pointers[i] = &results[i];
    }
    memset(line, 'x', sizeof(line));
    assert(V3dTestVerdictLine(pointers, g_names, TEST_COUNT, line, sizeof(line)) == V3dTestFailed);
    assert(strcmp(line, "v3d-test: FAIL (cle") == 0);
}

int
main(void)
{
    __AllCombinations(V3dTestFailed);
    __AllCombinations(V3dTestVerdictNone);
    __ShortBuffer();
    puts("graphics v3d test verdict: the program's last line names exactly the tests that did not pass, in "
         "order, for all 2048 combinations of eleven tests, also for tests without a verdict and a short buffer");
    return 0;
}
