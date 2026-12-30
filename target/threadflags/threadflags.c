/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Thread end test. A test program, never part of the normal system: it is
 * Thread flags test. A test program, never part of the normal system: it is
 * built by testing/thread_flags_boot.py and only goes into its test images.
 *
 * A program passes a configuration when it creates a thread. The kernel adds it to
 * the flags of the thread, and most of those flags are for the kernel only. With one
 * of them the kernel calls the entry function in kernel mode. This program passes
 * each of them and expects the call to be refused with OS_EINVALPARAMS.
 *
 * Warning: on a kernel without the check the first case runs code of this program in
 * kernel mode. The code reads the mode, stores it and returns. On AArch64 the kernel
 * panics before that, as it cannot run the pages of a program. So run this program
 * only on a machine that may stop.
 *
 * The cases run in the order of g_cases, and the first failure ends the test. The
 * kernel entry is the first one, so a kernel that lets it through never sees the
 * flags for idle and forked threads. Those would harm the running system: the first
 * sets up the core again, and the second makes the kernel read a null pointer.
 *
 * It runs as a system service: processd starts every service in the initial
 * ramdisk and hands it no command line. The number of seconds to wait first is built
 * into the program, THREADFLAGS_ARGUMENTS, which the image builder sets.
 *
 * Result lines:
 *   threadflags: trying <case> 0x<configuration>
 *   threadflags: PASS <case> <what happened>
 *   threadflags: FAIL <case> <reason>
 *   threadflags: PASS all <count> cases, or
 *   threadflags: FAIL after <count> of <count> cases   (the last line)
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <internal/_syscalls.h>
#include <internal/_utils.h>
#include <os/threads.h>
#include <os/time.h>
#include <stdatomic.h>
#include <stdlib.h>

#ifndef THREADFLAGS_ARGUMENTS
#define THREADFLAGS_ARGUMENTS ""
#endif

// The thread flags of the kernel (kernel/include/threading.h). No header for programs
// has them. testing/thread_flags_boot_test.py compares these with the kernel's.
#define __FLAG_USERMODE              0x00000001U
#define __FLAG_KERNELENTRY           0x00000004U
#define __FLAG_IDLE                  0x00000008U
#define __FLAG_INHERIT               0x00000010U
#define __FLAG_FORKED                0x00000020U
#define __FLAG_TRANSITION_USERMODE   0x10000000U
#define __FLAGS_KERNEL_ONLY          (__FLAG_KERNELENTRY | __FLAG_IDLE | __FLAG_INHERIT | \
                                      __FLAG_FORKED | __FLAG_TRANSITION_USERMODE)

// A bit that the kernel has no flag for.
#define __FLAG_UNKNOWN               0x00000040U

// How long a new thread gets to run its entry function, and how often we look.
#define __RUN_LIMIT_MS 5000
#define __POLL_MS      50

// The mode a thread runs in, as the processor reports it. On x86 it is the low two
// bits of the code segment: 0 is the kernel and 3 is a program. On AArch64 it is the
// exception level in bits 2 and 3 of CurrentEL: 1 is the kernel. A program cannot
// read that register.
#if defined(__aarch64__)
#define __KERNEL_LEVEL 1
#else
#define __KERNEL_LEVEL 0
#endif
#define __LEVEL_UNKNOWN (-1)

struct __FlagCase {
    const char*  Name;
    unsigned int Configuration;
};

static const struct __FlagCase g_cases[] = {
    { "kernel-entry", __FLAG_KERNELENTRY },
    { "idle",         __FLAG_IDLE },
    { "inherit",      __FLAG_INHERIT },
    { "forked",       __FLAG_FORKED },
    { "transition",   __FLAG_TRANSITION_USERMODE },
    { "kernel-flags", __FLAGS_KERNEL_ONLY },
    { "user-mode",    __FLAG_USERMODE },
    { "unknown-bit",  __FLAG_UNKNOWN },
    { "every-bit",    0xFFFFFFFFU }
};
#define __FLAG_CASE_COUNT ((int)(sizeof(g_cases) / sizeof(g_cases[0])))

// The case without any flag comes on top. It must create a thread.
#define __CASE_COUNT      (__FLAG_CASE_COUNT + 1)

// Written by the entry functions. Static, so a thread that runs late still finds them.
static _Atomic(int) g_level = __LEVEL_UNKNOWN;
static _Atomic(int) g_hasRun = 0;

static oserr_t
__SleepMs(
    _In_ unsigned int milliseconds)
{
    OSTimestamp_t deadline;
    oserr_t       oserr;

    oserr = OSGetTime(OSTimeSource_MONOTONIC, &deadline);
    if (oserr != OS_EOK) {
        return oserr;
    }
    OSTimestampAddNsec(&deadline, &deadline, (int64_t)milliseconds * 1000000);
    return OSSleep(&deadline, NULL);
}

// The entry function for a configuration with the kernel entry flag. On a kernel
// without the check it runs in kernel mode, on the kernel stack of the new thread. It
// must not make a system call, use thread-local storage or call a library there. The
// kernel ends the thread when the function returns. The test thread logs the level.
static void
__KernelEntry(
    _In_ void* argument)
{
    size_t level;
    _CRT_UNUSED(argument);

#if defined(__aarch64__)
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(level));
    level = (level >> 2) & 3;
#else
    __asm__ volatile("mov %%cs, %0" : "=r"(level));
    level &= 3;
#endif
    atomic_store(&g_level, (int)level);
    atomic_store(&g_hasRun, 1);
}

// The entry function for every other configuration. It runs as a program without a
// set up runtime, so it must end the thread itself and with the system call.
static void
__UserEntry(
    _In_ void* argument)
{
    _CRT_UNUSED(argument);

    atomic_store(&g_hasRun, 1);
    (void)Syscall_ThreadExit(0);
    for (;;) { }
}

// A thread as every program starts it.
static int
__PlainThread(
    _In_ void* argument)
{
    _CRT_UNUSED(argument);

    atomic_store(&g_hasRun, 1);
    return 0;
}

// Returns OS_EOK when the entry function has run, or OS_ETIMEOUT.
static oserr_t
__WaitForRun(void)
{
    oserr_t oserr;

    for (int waited = 0; waited < __RUN_LIMIT_MS; waited += __POLL_MS) {
        if (atomic_load(&g_hasRun)) {
            return OS_EOK;
        }
        oserr = __SleepMs(__POLL_MS);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    return atomic_load(&g_hasRun) ? OS_EOK : OS_ETIMEOUT;
}

// Tries to create a thread with a configuration that must be refused. The raw system
// call is used, because ThreadsCreate starts every thread in code of the library,
// which must not run in kernel mode. Returns 0 when the call was refused.
static int
__RunRefusedCase(
    _In_ const struct __FlagCase* flagCase)
{
    OSThreadParameters_t parameters;
    void               (*entry)(void*) = __UserEntry;
    uuid_t               threadId = UUID_INVALID;
    oserr_t              oserr;
    int                  level;

    if (flagCase->Configuration & __FLAG_KERNELENTRY) {
        entry = __KernelEntry;
    }
    ThreadParametersInitialize(&parameters);
    parameters.Name          = "tf-refused";
    parameters.Configuration = flagCase->Configuration;
    atomic_store(&g_hasRun, 0);

    NOTICE("threadflags: trying %s 0x%x", flagCase->Name, flagCase->Configuration);
    oserr = Syscall_ThreadCreate(entry, NULL, &parameters, &threadId);
    if (oserr == OS_EINVALPARAMS) {
        NOTICE("threadflags: PASS %s was refused", flagCase->Name);
        return 0;
    }
    if (oserr != OS_EOK) {
        ERROR("threadflags: FAIL %s the call returned %u and not OS_EINVALPARAMS", flagCase->Name, oserr);
        return -1;
    }

    oserr = __WaitForRun();
    level = atomic_load(&g_level);
    if (oserr != OS_EOK) {
        ERROR("threadflags: FAIL %s thread %u was created, its entry function did not run: %u",
              flagCase->Name, threadId, oserr);
    } else if (level == __LEVEL_UNKNOWN) {
        ERROR("threadflags: FAIL %s thread %u was created and ran", flagCase->Name, threadId);
    } else {
        ERROR("threadflags: FAIL %s thread %u was created, its entry function ran in %s mode (level %i)",
              flagCase->Name, threadId, level == __KERNEL_LEVEL ? "kernel" : "user", level);
    }
    return -1;
}

// A configuration without a flag must still create a thread. Returns 0 on success.
static int
__RunPlainCase(void)
{
    OSThreadParameters_t parameters;
    uuid_t               threadId;
    oserr_t              oserr;

    ThreadParametersInitialize(&parameters);
    parameters.Name = "tf-plain";
    atomic_store(&g_hasRun, 0);

    NOTICE("threadflags: trying no-flags 0x0");
    oserr = ThreadsCreate(&threadId, &parameters, __PlainThread, NULL);
    if (oserr != OS_EOK) {
        ERROR("threadflags: FAIL no-flags creating the thread: %u", oserr);
        return -1;
    }
    oserr = __WaitForRun();
    if (oserr != OS_EOK) {
        ERROR("threadflags: FAIL no-flags thread %u did not run: %u", threadId, oserr);
        return -1;
    }
    NOTICE("threadflags: PASS no-flags the thread was created and ran");
    return 0;
}

static int
__ThreadFlagsMain(
    _In_ void* argument)
{
    static char   arguments[] = THREADFLAGS_ARGUMENTS;
    unsigned long seconds;
    char*         end;
    oserr_t       oserr;
    _CRT_UNUSED(argument);

    NOTICE("threadflags: arguments \"%s\"", arguments);
    seconds = strtoul(arguments, &end, 10);
    if (end == arguments || *end != '\0') {
        ERROR("threadflags: FAIL the argument is not a number of seconds");
        return -1;
    }
    oserr = __SleepMs((unsigned int)seconds * 1000);
    if (oserr != OS_EOK) {
        ERROR("threadflags: FAIL waiting %lu seconds: %u", seconds, oserr);
        return -1;
    }

    // Stop at the first failure. The flags that follow are not safe to try on a
    // kernel that lets one of them through.
    for (int i = 0; i < __FLAG_CASE_COUNT; i++) {
        if (__RunRefusedCase(&g_cases[i]) != 0) {
            ERROR("threadflags: FAIL after %i of %i cases", i + 1, __CASE_COUNT);
            return -1;
        }
    }
    if (__RunPlainCase() != 0) {
        ERROR("threadflags: FAIL after %i of %i cases", __CASE_COUNT, __CASE_COUNT);
        return -1;
    }
    NOTICE("threadflags: PASS all %i cases", __CASE_COUNT);
    return 0;
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    OSThreadParameters_t parameters;
    uuid_t               threadId;
    oserr_t              oserr;
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own thread.
    // Its parent is the service's main thread, which does not exit.
    ThreadParametersInitialize(&parameters);
    parameters.Name = "tf-main";
    oserr = ThreadsCreate(&threadId, &parameters, __ThreadFlagsMain, NULL);
    if (oserr != OS_EOK) {
        ERROR("threadflags: FAIL creating the test thread: %u", oserr);
    }
}
