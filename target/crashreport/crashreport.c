/**
 * Crash Report Test
 *
 * Ends in one of two ways, so that processd writes a crash report with a stack trace:
 *
 *   fault   A write through a null pointer. The kernel makes the context of the report.
 *   abort   A call of abort(). GetContext of the C library makes the context.
 *
 * The program calls three functions of its own before it ends. The trace must hold the
 * return addresses of these calls. The calls are made near the top of a job stack, where
 * nothing is mapped above the page of the stack pointer.
 *
 * It is a service, as processd starts every service in the initial ramdisk. A service gets
 * no command line, so the arguments are built in as one text line, CRASHREPORT_ARGUMENTS:
 * the seconds to wait for the end of the boot, then the way to end. testing/crashreport_boot.py
 * builds the image and checks the report.
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <os/threads.h>
#include <os/usched/job.h>
#include <stdlib.h>
#include <string.h>

#ifndef CRASHREPORT_ARGUMENTS
#define CRASHREPORT_ARGUMENTS "5 fault"
#endif

// Written after each call. The compiler must return to the caller for it, and can not turn
// the call into a jump.
static volatile int g_returned;

static __attribute__((noinline)) void
__EndProgram(
    _In_ const char* ending)
{
    int* volatile nowhere = NULL;

    if (strcmp(ending, "abort") == 0) {
        abort();
    }
    *nowhere = 1;
    g_returned = 1;
}

static __attribute__((noinline)) void
__CallSecond(
    _In_ const char* ending)
{
    __EndProgram(ending);
    g_returned = 2;
}

static __attribute__((noinline)) void
__CallFirst(
    _In_ const char* ending)
{
    __CallSecond(ending);
    g_returned = 3;
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    const char* ending = strchr(CRASHREPORT_ARGUMENTS, ' ');

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);
    if (ending == NULL) {
        ERROR("crashreport: FAIL the arguments \"%s\" name no way to end", CRASHREPORT_ARGUMENTS);
        return;
    }
    ending++;
    if (usched_job_sleep_us((uint64_t)atoi(CRASHREPORT_ARGUMENTS) * 1000000U) != 0) {
        ERROR("crashreport: FAIL cannot sleep");
        return;
    }
    NOTICE("crashreport: ending with %s", ending);
    __CallFirst(ending);
    ERROR("crashreport: FAIL the program still runs");
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own job.
    if (usched_job_queue(__TestMain, NULL) == UUID_INVALID) {
        ERROR("crashreport: FAIL queueing the test job");
    }
}
