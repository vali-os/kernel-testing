/**
 * Host-test replacement for os/syslog.h. The production header pulls in target
 * logging and thread-local storage that do not exist on the host. These macros
 * keep every argument in use, so the compiler still checks the format strings,
 * and print only when NET_TEST_VERBOSE is set in the environment. ERROR lines
 * are counted, so a test can check that a path logs none.
 */

#ifndef __OS_SYSLOG_H__
#define __OS_SYSLOG_H__

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

// The number of ERROR lines so far. Every source of a test includes this header,
// so the definition is weak and all of them share one counter.
__attribute__((weak)) atomic_uint NetTestErrorLines;

static inline void
NetTestLog(
    const char* level,
    const char* format,
    ...) __attribute__((format(printf, 2, 3)));

static inline void
NetTestLog(
    const char* level,
    const char* format,
    ...)
{
    va_list arguments;

    if (getenv("NET_TEST_VERBOSE") == NULL) {
        return;
    }
    fprintf(stderr, "[%s] ", level);
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    fputc('\n', stderr);
}

#define NOTICE(...)  NetTestLog("NOTICE", __VA_ARGS__)
#define TRACE(...)   NetTestLog("TRACE", __VA_ARGS__)
#define DEBUG(...)   NetTestLog("DEBUG", __VA_ARGS__)
#define WARNING(...) NetTestLog("WARN", __VA_ARGS__)
#define WARNING_IF(cond, ...) do { if ((cond)) { NetTestLog("WARN", __VA_ARGS__); } } while (0)
// The tests check log lines, not how often a once-only warning repeats.
#define WARNING_ONCE(id, ...) NetTestLog("WARN", __VA_ARGS__)
#define ERROR(...)   (atomic_fetch_add(&NetTestErrorLines, 1), NetTestLog("ERROR", __VA_ARGS__))

#endif //!__OS_SYSLOG_H__
