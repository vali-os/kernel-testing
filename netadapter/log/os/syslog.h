/**
 * Host-test replacement for os/syslog.h, for the tests of the adapter session
 * core. The production header pulls in target logging that does not exist on
 * the host. These macros hand every line to the log capture (see
 * ../../log_capture.h), so the compiler still checks the format strings and a
 * test can check what was logged.
 */

#ifndef __OS_SYSLOG_H__
#define __OS_SYSLOG_H__

#include "../../log_capture.h"

#define NOTICE(...)  NetAdapterTestLog("TRACE", __VA_ARGS__)
#define TRACE(...)   NetAdapterTestLog("TRACE", __VA_ARGS__)
#define DEBUG(...)   NetAdapterTestLog("DEBUG", __VA_ARGS__)
#define WARNING(...) NetAdapterTestLog("WARN", __VA_ARGS__)
#define WARNING_IF(cond, ...) do { if ((cond)) { NetAdapterTestLog("WARN", __VA_ARGS__); } } while (0)
// The tests check log lines, not how often a once-only warning repeats.
#define WARNING_ONCE(id, ...) NetAdapterTestLog("WARN", __VA_ARGS__)
#define ERROR(...)   NetAdapterTestLog("ERROR", __VA_ARGS__)

#endif //!__OS_SYSLOG_H__
