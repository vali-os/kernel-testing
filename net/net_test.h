/**
 * Minimal assertion helpers for the netd stack host tests. A failed check
 * prints its location and aborts, so the test runner sees a nonzero exit.
 */

#ifndef __NET_TEST_H__
#define __NET_TEST_H__

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "base/util/scheduler.h"

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,    \
                    #condition);                                                \
            abort();                                                            \
        }                                                                       \
    } while (0)

// Checks that an operation returned the expected status.
#define CHECK_STATUS(expected, expression)                                      \
    do {                                                                        \
        oserr_t status_ = (expression);                                         \
        if (status_ != (expected)) {                                            \
            fprintf(stderr, "%s:%d: %s returned %d, expected %d\n", __FILE__,   \
                    __LINE__, #expression, (int)status_, (int)(expected));      \
            abort();                                                            \
        }                                                                       \
    } while (0)

#define CHECK_OK(expression) CHECK_STATUS(OS_EOK, expression)

// A bridge in the faulted state keeps its records by design, so the host memory
// of such a test is not given back. These macros let that test opt out of leak
// checking while the rest of the process stays checked.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/lsan_interface.h>
#define NET_TEST_KEEP_MEMORY_BEGIN() __lsan_disable()
#define NET_TEST_KEEP_MEMORY_END()   __lsan_enable()
#endif
#endif
#ifndef NET_TEST_KEEP_MEMORY_BEGIN
#define NET_TEST_KEEP_MEMORY_BEGIN() ((void)0)
#define NET_TEST_KEEP_MEMORY_END()   ((void)0)
#endif

// Run single steps of a work source by hand, the way the scheduler calls it
// (see util/scheduler.h). A part of the stack fills in its source, for example
// NetOutputGetWorkSource, and a test steps that source with these.
static inline bool
NetTestHasWork(
    const NetSchedulerSource_t* source,
    uint64_t                    now)
{
    return source->HasWork(source->Context, now);
}

static inline void
NetTestRunOne(
    const NetSchedulerSource_t* source,
    uint64_t                    now)
{
    source->RunOne(source->Context, now);
}

static inline uint64_t
NetTestNextDeadline(
    const NetSchedulerSource_t* source)
{
    return source->NextDeadline(source->Context);
}

// Small deterministic generator, so a failing sequence can be replayed from its seed.
static inline uint32_t
NetTestRandom(
    uint64_t* state)
{
    *state = *state * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)(*state >> 33);
}

#endif //!__NET_TEST_H__
