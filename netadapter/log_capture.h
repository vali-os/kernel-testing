/**
 * Log capture for the host tests of the adapter session core.
 *
 * The session core logs why it fails or quarantines a session. On the host the
 * log macros of ddk/utils.h are replaced (see log/ddk/utils.h) and end up in
 * NetAdapterTestLog, which keeps the newest lines. A test can then check that
 * a failure was logged and what the line says. The lines are printed too when
 * NET_TEST_VERBOSE is set in the environment.
 */

#ifndef __NETADAPTER_TEST_LOG_CAPTURE_H__
#define __NETADAPTER_TEST_LOG_CAPTURE_H__

#include <stdbool.h>

// Keeps one log line. level is "ERROR", "WARN", "DEBUG" or "TRACE".
void
NetAdapterTestLog(
    const char* level,
    const char* format,
    ...) __attribute__((format(printf, 2, 3)));

// Forgets every line that was kept and sets the counts back to zero.
void
NetAdapterTestLogReset(void);

// Returns the number of lines of one level since the last reset.
unsigned
NetAdapterTestLogCount(
    const char* level);

// Tells if one of the kept lines contains the text.
bool
NetAdapterTestLogContains(
    const char* text);

#endif //!__NETADAPTER_TEST_LOG_CAPTURE_H__
