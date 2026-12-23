// exit, quick_exit and _Exit of the C library (librt/libc/stdlib/exit.c) when
// processd cannot be told the exit code. The process must end all the same, and
// one line in the log must name the code and the error.
//
// The runner builds this with Vali's headers and renames the five functions that
// the host's C library has as well. The end of a thread jumps back to the test.
#include EXIT_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); abort(); } } while (0)

// The steps of an exit in the order they ran: R reports the exit code, L writes a
// log line, T, S and C clean up, and E ends the thread.
static char    g_steps[16];
static int     g_stepCount;
static int     g_reportedCode;
static int     g_endCode;
static char    g_line[256];
static oserr_t g_terminateResult;
static void*   g_return[5];

errno_t*
__errno(void)
{
    static errno_t value;
    return &value;
}

static void
__Step(
    _In_ char step)
{
    CHECK(g_stepCount < (int)sizeof(g_steps) - 1);
    g_steps[g_stepCount++] = step;
    g_steps[g_stepCount] = '\0';
}

oserr_t
OSProcessTerminate(
    _In_ int exitCode)
{
    __Step('R');
    g_reportedCode = exitCode;
    return g_terminateResult;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    CHECK(level == OSSYSLOGLEVEL_ERROR);
    __Step('L');
    va_start(arguments, format);
    vsnprintf(&g_line[0], sizeof(g_line), format, arguments);
    va_end(arguments);
}

void
ThreadsFastExit(
    _In_ int exitCode)
{
    __Step('E');
    g_endCode = exitCode;
    __builtin_longjmp(g_return, 1);
}

uuid_t  ThreadsCurrentId(void) { return 1; }
uuid_t  __crt_primary_thread(void) { return 1; }
void    ThreadsExit(int exitCode) { CHECK(0); }
oserr_t ThreadsSignal(uuid_t threadId, int signal) { CHECK(0); return OS_EOK; }
void    spinlock_acquire(spinlock_t* lock) { (void)lock; }
void    spinlock_release(spinlock_t* lock) { (void)lock; }
void    __tls_run_destructors(void* owner) { __Step('T'); }
void    tss_cleanup(void) { __Step('S'); }
void    __cxa_exithandlers(void) { __Step('C'); }
void    __cxa_threadfinalize_quick(void) { __Step('S'); }

static void
__TestExit(
    _In_ void        (*function)(int),
    _In_ oserr_t     terminateResult,
    _In_ const char* steps)
{
    // The first exit of a process sets these for good.
    g_exit_in_progress = 0;
    g_exit_code        = 0;
    g_terminateResult  = terminateResult;
    g_stepCount        = 0;
    g_line[0]          = '\0';
    if (!__builtin_setjmp(g_return)) {
        function(7);
        CHECK(0);
    }
    CHECK(!strcmp(g_steps, steps));
    CHECK(g_reportedCode == 7 && g_endCode == 7);
    if (terminateResult != OS_EOK) {
        CHECK(strstr(g_line, "exit code 7: 5") != NULL);
    }
}

int
main(void)
{
    CHECK(OS_EPERMISSIONS == 5);
    __TestExit(exit, OS_EOK, "RTSTCE");
    __TestExit(quick_exit, OS_EOK, "RSE");
    __TestExit(_Exit, OS_EOK, "RE");

    // The line is written before anything of the C library is cleaned up.
    __TestExit(exit, OS_EPERMISSIONS, "RLTSTCE");
    __TestExit(quick_exit, OS_EPERMISSIONS, "RLSE");
    __TestExit(_Exit, OS_EPERMISSIONS, "RLE");
    printf("libc exit: a failed report of the exit code is logged once, and the process ends passed\n");
    return 0;
}
