/**
 * Host-test replacement for ddk/utils.h, for the tests of the adapter session
 * core. The production header pulls in target logging that does not exist on
 * the host. These macros hand every line to the log capture (see
 * ../../log_capture.h), so the compiler still checks the format strings and a
 * test can check what was logged.
 */

#ifndef __NETADAPTER_TEST_DDK_UTILS_H__
#define __NETADAPTER_TEST_DDK_UTILS_H__

#include "../../log_capture.h"

#define TRACE(...)   NetAdapterTestLog("TRACE", __VA_ARGS__)
#define DEBUG(...)   NetAdapterTestLog("DEBUG", __VA_ARGS__)
#define WARNING(...) NetAdapterTestLog("WARN", __VA_ARGS__)
// The tests check log lines, not how often a once-only warning repeats.
#define WARNING_ONCE(id, ...) NetAdapterTestLog("WARN", __VA_ARGS__)
#define ERROR(...)   NetAdapterTestLog("ERROR", __VA_ARGS__)

#endif //!__NETADAPTER_TEST_DDK_UTILS_H__
