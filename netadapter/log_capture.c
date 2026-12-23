/**
 * Log capture for the host tests of the adapter session core. See
 * log_capture.h.
 */

#include "log_capture.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The newest lines are kept in a ring. A test resets the capture before the
// step it checks, so the ring only has to hold the lines of one step.
#define LINE_COUNT  64
#define LINE_LENGTH 320

static char     g_lines[LINE_COUNT][LINE_LENGTH];
static unsigned g_lineCount;
static unsigned g_errors;
static unsigned g_warnings;
static unsigned g_debugs;
static unsigned g_traces;

void
NetAdapterTestLog(
    const char* level,
    const char* format,
    ...)
{
    char*   line = g_lines[g_lineCount % LINE_COUNT];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(line, LINE_LENGTH, format, arguments);
    va_end(arguments);
    g_lineCount++;

    if (strcmp(level, "ERROR") == 0) {
        g_errors++;
    } else if (strcmp(level, "WARN") == 0) {
        g_warnings++;
    } else if (strcmp(level, "DEBUG") == 0) {
        g_debugs++;
    } else {
        g_traces++;
    }

    if (getenv("NET_TEST_VERBOSE") != NULL) {
        fprintf(stderr, "[%s] %s\n", level, line);
    }
}

void
NetAdapterTestLogReset(void)
{
    memset(g_lines, 0, sizeof(g_lines));
    g_lineCount = 0;
    g_errors = 0;
    g_warnings = 0;
    g_debugs = 0;
    g_traces = 0;
}

unsigned
NetAdapterTestLogCount(
    const char* level)
{
    if (strcmp(level, "ERROR") == 0) {
        return g_errors;
    }
    if (strcmp(level, "WARN") == 0) {
        return g_warnings;
    }
    if (strcmp(level, "DEBUG") == 0) {
        return g_debugs;
    }
    return g_traces;
}

bool
NetAdapterTestLogContains(
    const char* text)
{
    unsigned kept = g_lineCount < LINE_COUNT ? g_lineCount : LINE_COUNT;
    unsigned i;

    for (i = 0; i < kept; i++) {
        if (strstr(g_lines[i], text) != NULL) {
            return true;
        }
    }
    return false;
}
