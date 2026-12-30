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
 * Extended register test for AMD64. A test program, never part of the normal
 * system: it is built by testing/xstate_boot.py and only goes into its test
 * images.
 *
 * A signal handler runs between two instructions of a program. The program must
 * not notice that. This test fills the vector registers, the x87 registers and the
 * CPU flags with known values, takes a signal, and compares them afterwards.
 *
 * The vector registers are XMM0 to XMM15, with 16 bytes each. When the kernel has turned
 * AVX on, they are the lower halves of YMM0 to YMM15, and the test fills and compares all
 * 32 bytes. The first line of the test says which of the two it checks.
 *
 * Each signal comes at one known instruction, which lies between a compare and
 * the branch that uses its result. The parts of the test differ in that
 * instruction:
 *
 *   signal   The instruction is a system call that sleeps. A second thread sends
 *            SIGUSR1 during the sleep. The kernel ends the sleep early and starts
 *            the handler when the call returns. The call must report that it was
 *            interrupted, and the handler must have run once more. Both together
 *            prove that the handler ran there. A signal that comes a little too
 *            early, before the call, does not interrupt it, and the round is
 *            repeated.
 *   control  The same signal, but the program has changed the rounding in MXCSR
 *            and in the x87 control word. The handler must see the normal values,
 *            and the program must get its own values back. With AVX the handler must
 *            also find zeros in the upper halves of the YMM registers. All parts with a
 *            handler of this file check that.
 *   busy     Like signal, but the sender makes system calls that copy its memory, one
 *            after the other, until the round is over. Such a copy holds the lock that
 *            the kernel needs to write the frame of a signal. The handler must have
 *            run all the same when the sleep returns.
 *   self     The instruction is the system call that sends SIGUSR1 to the calling
 *            thread. The handler must run once, when the call returns. On a kernel
 *            from before 2026-12-27 this part stops the kernel.
 *   file     The instruction reads a page of a mapped file for the first time.
 *            That raises a page fault, and a handler in libos reads the page
 *            from the file. The page is not present before, and the value that
 *            the instruction reads is only in the file. So a right value proves
 *            that the handler ran there. On a kernel from before 2026-12-27 this
 *            part ends the program.
 *   threads  Not a test of signals. More threads than cores fill all registers with
 *            patterns of their own, let other threads run on their core and compare. A
 *            thread gives its core away in three ways: it sleeps, it yields, and it spins
 *            until the kernel takes the core at the end of its time slice. Each thread
 *            notes itself for its core after it has loaded its pattern, so a spin only
 *            ends when another thread has loaded another pattern there. A kernel that
 *            does not save, does not load or mixes up the registers at a thread switch
 *            fails here. The scheduler chooses the core of each thread, and the part logs
 *            it. A thread that is alone on its core yields where the others spin, as
 *            nobody could end its spin.
 *   cost     Not a test of signals. Two threads on one core wake each other in turn, and
 *            the part logs the time of a round trip, which holds two thread switches.
 *            It does so with threads that use no vector register and with threads that
 *            use one between the switches. The numbers are only reported. The part
 *            fails when a thread loses the value in its register, or when the two
 *            threads are not on one core. Run it with one core for that reason.
 *
 * It is a service, as processd starts every service in the initial ramdisk. That
 * needs no second program and no capability. A service gets no command line, so
 * the arguments are built in as one text line, XSTATE_ARGUMENTS: the seconds to
 * wait for the end of the boot, then the parts to run in order. For example:
 *
 *   5 signal control
 *
 * The word late among the parts changes signal, control and busy from there on. A
 * kernel from before 2026-12-27 could return from an interrupted sleep before the
 * handler had run, when another thread copied memory in a system call at that moment.
 * The round then fails. With late the program waits for the handler, counts the round
 * as late and repeats it, so that the registers can be checked on such a kernel.
 *
 * Result lines:
 *   xstate: arguments "<the text>" registers <xmm or ymm>   (the first line)
 *   xstate: PASS <part> signals=<count>
 *   xstate: FAIL <part> <reason>
 *   xstate: thread <n> core <n> rounds=<n> switched=<n>
 *   xstate: cost <kind> registers: round trip ns min=<n> median=<n> max=<n>
 *   xstate: PASS all <count> parts, or
 *   xstate: FAIL <count> of <count> parts   (the last line)
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <internal/_syscalls.h>
#include <os/futex.h>
#include <os/handle.h>
#include <os/memory.h>
#include <os/services/file.h>
#include <os/threads.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#if !defined(__amd64__)
#error "xstate: the test is written for AMD64"
#endif

#ifndef XSTATE_ARGUMENTS
#define XSTATE_ARGUMENTS "5 signal control"
#endif

// The file that is mapped, and how often it is mapped. Every page gives one signal.
#define __FILE_PATH   "/data/xstate.bin"
#define __FILE_PAGES  32
#define __FILE_ROUNDS 8
#define __PAGE_SIZE   4096

// How long the data disk may take to appear.
#define __FILE_WAIT_MS 20000
#define __FILE_STEP_MS 200

// Rounds of the parts signal and control, and how many rounds may be repeated.
#define __SIGNAL_ROUNDS  256
#define __SIGNAL_REPEATS 16

// Rounds of the part busy. Without a second try about one round in four was late.
#define __BUSY_ROUNDS 2000

// The word that allows a late handler, how often the program looks for one, and how
// many rounds of a part may be late.
#define __LATE_WORD   "late"
#define __LATE_SPINS  2000000000U
#define __LATE_ROUNDS 4096

// How long a round sleeps when no signal comes, and how long the sender waits
// after a round has begun, so the sleep has begun too.
#define __SLEEP_LIMIT_MS 5000
#define __SEND_DELAY_MS  1

// The normal control values: round to nearest and hide every floating point error.
#define __MXCSR_NORMAL   0x1F80U
#define __CONTROL_NORMAL 0x037FU

// Changed control values. Both round down, the x87 one also with less precision.
// They still hide every error.
#define __MXCSR_CHANGED   0x3F80U
#define __CONTROL_CHANGED 0x067FU

// The bits of MXCSR that a program sets. The lower ones only record past errors.
#define __MXCSR_SETTINGS 0xFFC0U

// Carry, parity, adjust, zero, sign and overflow. A compare sets all of them.
#define __FLAGS_MASK 0x8D5U

#define __VECTOR_COUNT 16
#define __X87_COUNT 8

// The bytes of a vector register without and with AVX. A probe has room for the larger one.
#define __XMM_SIZE 16
#define __YMM_SIZE 32

// Loads or stores one vector register, with the instruction for each of the two sizes.
#define __TEXT_OF(value) #value
#define __TEXT(value)    __TEXT_OF(value)
#define __LOAD_VECTOR(move, name, number) \
    move " %c[Vectors]+" #number "*" __TEXT(__YMM_SIZE) "(%%rdi), %%" name #number "\n"
#define __STORE_VECTOR(move, name, number) \
    move " %%" name #number ", %c[VectorsAfter]+" #number "*" __TEXT(__YMM_SIZE) "(%%rdi)\n"
#define __ALL_VECTORS(step, move, name) \
    step(move, name, 0)  step(move, name, 1)  step(move, name, 2)  step(move, name, 3) \
    step(move, name, 4)  step(move, name, 5)  step(move, name, 6)  step(move, name, 7) \
    step(move, name, 8)  step(move, name, 9)  step(move, name, 10) step(move, name, 11) \
    step(move, name, 12) step(move, name, 13) step(move, name, 14) step(move, name, 15)

// The part threads: its threads, the rounds that each plays at least, and how long a sleep
// lasts. A thread that spins gives up after this many steps, which is several seconds.
#define __THREAD_COUNT      16
#define __THREAD_ROUNDS     48
#define __THREAD_SLEEP_MS   1
#define __THREAD_SPIN_STEPS (1U << 30)
#define __CORE_LIMIT        64

// The part cost. The first batch of each kind is not counted, as it fills the caches.
#define __COST_BATCHES 64
#define __COST_ROUNDS  256

// The system call numbers of the generated wrappers. The last step of these is
// syscall0(number), syscall1(number, ...) or syscall2(number, ...), so these leave only the
// number.
#define syscall0(number) (number)
#define syscall1(number, argument0) (number)
#define syscall2(number, argument0, argument1) (number)
enum {
    __FUTEX_WAIT_NUMBER    = (int)Syscall_FutexWait(0, 0),
    __FUTEX_WAKE_NUMBER    = (int)Syscall_FutexWake(0),
    __SLEEP_NUMBER         = (int)Syscall_Sleep(0, 0),
    __YIELD_NUMBER         = (int)Syscall_ThreadYield(),
    __THREAD_SIGNAL_NUMBER = (int)Syscall_ThreadSignal(0, 0)
};
#undef syscall0
#undef syscall1
#undef syscall2

/**
 * @brief The registers around one signal. The assembly below uses the offsets.
 * The members up to Right are loaded before the signal, the rest is stored after it.
 */
struct __Probe {
    uint8_t  Vectors[__VECTOR_COUNT][__YMM_SIZE];
    uint8_t  X87[__X87_COUNT][16];
    uint64_t Mxcsr;
    uint64_t ControlWord;
    uint64_t Left;
    uint64_t Right;

    uint8_t  VectorsAfter[__VECTOR_COUNT][__YMM_SIZE];
    // The registers are stored from the top of the x87 stack, so in reverse order.
    uint8_t  X87After[__X87_COUNT][16];
    uint64_t MxcsrAfter;
    uint64_t ControlWordAfter;
    uint64_t FlagsBefore;
    uint64_t FlagsAfter;
    uint64_t EqualTaken;
    uint64_t MxcsrNormal;
    uint64_t VectorSize; // __XMM_SIZE or __YMM_SIZE
};

// Operands of the compare. Together they give each flag both values.
static const uint64_t g_operands[][2] = {
    { 5, 5 }, { 1, 2 }, { 2, 1 }, { 0x8000000000000000ULL, 1 },
    { 0x7FFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL }, { 0x10, 1 }, { 9, 5 }
};
#define __OPERAND_COUNT (sizeof(g_operands) / sizeof(g_operands[0]))

// The bytes of a vector register that the kernel saves: __XMM_SIZE, or __YMM_SIZE with AVX.
static size_t g_vectorSize = __XMM_SIZE;

// What the handler of SIGUSR1 saw, and how often it ran.
static volatile unsigned int g_handlerRuns;
static volatile uint32_t     g_handlerMxcsr;
static volatile uint16_t     g_handlerControl;
static volatile int          g_handlerUpperUsed; // an upper half of a YMM register was not zero

// What the sender thread is to do. A round sets SEND right before its compare.
enum __SenderState {
    __SENDER_IDLE,
    __SENDER_SEND,
    __SENDER_STOP
};
static _Atomic(int) g_senderState = __SENDER_IDLE;

// Whether the sender copies memory after each signal until the round is over, and how
// many rounds are over.
static volatile int          g_senderCopies;
static volatile unsigned int g_roundsDone;

// Whether a round in which the handler came late is repeated, or fails.
static int g_allowLate;

#define __OFFSET(member) [member] "i" (offsetof(struct __Probe, member))

// Loads the registers, runs the instruction prepare, compares, runs the
// instruction that takes the signal, branches on the compare and stores the
// registers. Nothing between the second compare and the store of the flags changes a flag,
// and nothing in between uses an extended register. rdi holds the probe during all of it.
//
// An AVX instruction faults when the kernel has not turned AVX on, so the size decides
// which instructions run. The code after the probe uses SSE, which can be slow while the
// upper halves are in use, so VZEROUPPER clears them at the end.
#define __RUN_PROBE(prepare, instruction) \
    "cmpq $" __TEXT(__YMM_SIZE) ", %c[VectorSize](%%rdi)\n" \
    "jne 5f\n" \
    __ALL_VECTORS(__LOAD_VECTOR, "vmovdqu", "ymm") \
    "jmp 6f\n" \
    "5:\n" \
    __ALL_VECTORS(__LOAD_VECTOR, "movdqu", "xmm") \
    "6:\n" \
    "fninit\n" \
    "fldt %c[X87]+0(%%rdi)\n"   "fldt %c[X87]+16(%%rdi)\n" \
    "fldt %c[X87]+32(%%rdi)\n"  "fldt %c[X87]+48(%%rdi)\n" \
    "fldt %c[X87]+64(%%rdi)\n"  "fldt %c[X87]+80(%%rdi)\n" \
    "fldt %c[X87]+96(%%rdi)\n"  "fldt %c[X87]+112(%%rdi)\n" \
    "fldcw %c[ControlWord](%%rdi)\n" \
    "ldmxcsr %c[Mxcsr](%%rdi)\n" \
    "movq %c[Left](%%rdi), %%r10\n" \
    "movq %c[Right](%%rdi), %%r11\n" \
    "movq $1, %c[EqualTaken](%%rdi)\n" \
    prepare "\n" \
    "cmpq %%r11, %%r10\n" \
    "pushfq\n" \
    "popq %c[FlagsBefore](%%rdi)\n" \
    "cmpq %%r11, %%r10\n" \
    instruction "\n" \
    "je 1f\n" \
    "movq $0, %c[EqualTaken](%%rdi)\n" \
    "1:\n" \
    "pushfq\n" \
    "popq %c[FlagsAfter](%%rdi)\n" \
    "stmxcsr %c[MxcsrAfter](%%rdi)\n" \
    "fnstcw %c[ControlWordAfter](%%rdi)\n" \
    "cmpq $" __TEXT(__YMM_SIZE) ", %c[VectorSize](%%rdi)\n" \
    "jne 7f\n" \
    __ALL_VECTORS(__STORE_VECTOR, "vmovdqu", "ymm") \
    "vzeroupper\n" \
    "jmp 8f\n" \
    "7:\n" \
    __ALL_VECTORS(__STORE_VECTOR, "movdqu", "xmm") \
    "8:\n" \
    "fstpt %c[X87After]+0(%%rdi)\n"   "fstpt %c[X87After]+16(%%rdi)\n" \
    "fstpt %c[X87After]+32(%%rdi)\n"  "fstpt %c[X87After]+48(%%rdi)\n" \
    "fstpt %c[X87After]+64(%%rdi)\n"  "fstpt %c[X87After]+80(%%rdi)\n" \
    "fstpt %c[X87After]+96(%%rdi)\n"  "fstpt %c[X87After]+112(%%rdi)\n" \
    "fninit\n" \
    "ldmxcsr %c[MxcsrNormal](%%rdi)\n"

#define __PROBE_OFFSETS \
    __OFFSET(Vectors), __OFFSET(X87), __OFFSET(Mxcsr), __OFFSET(ControlWord), __OFFSET(Left), __OFFSET(Right), \
    __OFFSET(VectorsAfter), __OFFSET(X87After), __OFFSET(MxcsrAfter), __OFFSET(ControlWordAfter), \
    __OFFSET(FlagsBefore), __OFFSET(FlagsAfter), __OFFSET(EqualTaken), __OFFSET(MxcsrNormal), \
    __OFFSET(VectorSize)

#define __PROBE_CLOBBERS \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", \
    "xmm12", "xmm13", "xmm14", "xmm15", "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", \
    "st(7)", "r10", "r11", "cc", "memory"

// Reads address between the compare and its branch. Returns the value that was read.
static uint64_t
__ProbeRead(
    _In_ struct __Probe* probe,
    _In_ const uint64_t* address)
{
    uint64_t value;

    __asm__ __volatile__ (
        __RUN_PROBE("", "movq (%%rsi), %%rax")
        : "=a" (value)
        : "D" (probe), "S" (address), __PROBE_OFFSETS
        : __PROBE_CLOBBERS
    );
    return value;
}

// Tells the sender to send, then sleeps between the compare and its branch. The
// kernel takes the number of a system call in rax and the arguments in rbx and rcx.
// Returns the result of the sleep.
static oserr_t
__ProbeSleep(
    _In_ struct __Probe* probe,
    _In_ OSTimestamp_t*  deadline)
{
    uint64_t result = __SLEEP_NUMBER;

    __asm__ __volatile__ (
        __RUN_PROBE("movl %[Send], (%%rsi)", "int $0x60")
        : "+a" (result)
        : "D" (probe), "S" (&g_senderState), "b" (deadline), "c" ((uint64_t)0),
          [Send] "i" (__SENDER_SEND), __PROBE_OFFSETS
        : __PROBE_CLOBBERS
    );
    return (oserr_t)result;
}

// Sends SIGUSR1 to the calling thread between the compare and its branch. Returns
// the result of the system call.
static oserr_t
__ProbeSelf(
    _In_ struct __Probe* probe)
{
    uint64_t result = __THREAD_SIGNAL_NUMBER;
    uint64_t threadId = ThreadsCurrentId();

    __asm__ __volatile__ (
        __RUN_PROBE("", "int $0x60")
        : "+a" (result)
        : "D" (probe), "b" (threadId), "c" ((uint64_t)SIGUSR1), __PROBE_OFFSETS
        : __PROBE_CLOBBERS
    );
    return (oserr_t)result;
}

static oserr_t
__GetDeadline(
    _In_  unsigned int   milliseconds,
    _Out_ OSTimestamp_t* deadline)
{
    oserr_t oserr = OSGetTime(OSTimeSource_MONOTONIC, deadline);
    if (oserr != OS_EOK) {
        return oserr;
    }
    OSTimestampAddNsec(deadline, deadline, (int64_t)milliseconds * NSEC_PER_MSEC);
    return OS_EOK;
}

static oserr_t
__SleepMs(
    _In_ unsigned int milliseconds)
{
    OSTimestamp_t deadline;
    oserr_t       oserr = __GetDeadline(milliseconds, &deadline);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return OSSleep(&deadline, NULL);
}

// How a thread of the test ended. The thread stores it itself, as its last step.
enum __ThreadResult {
    __RESULT_NONE, // it has not reached its last step
    __RESULT_GOOD,
    __RESULT_BAD   // it has logged the reason
};

// Waits until a thread of the test has ended. Returns 0 when its result is good.
static int
__JoinThread(
    _In_ const char*         part,
    _In_ const char*         name,
    _In_ uuid_t              threadId,
    _In_ const _Atomic(int)* result)
{
    int     exitCode = 0;
    int     ended;
    oserr_t oserr = ThreadsJoin(threadId, &exitCode);

    // The kernel forgets a thread that has ended, and its exit code with it. It then
    // answers OS_ENOENT. An ID is never used twice, and this one came from a successful
    // ThreadsCreate, so that answer can only mean that the thread has ended. How it ended
    // is in the result, for both answers.
    if (oserr != OS_EOK && oserr != OS_ENOENT) {
        ERROR("xstate: FAIL %s cannot wait for the %s thread: %u", part, name, oserr);
        return -1;
    }

    ended = atomic_load(result);
    if (ended == __RESULT_NONE) {
        ERROR("xstate: FAIL %s the %s thread ended before its last step", part, name);
        return -1;
    }
    if (oserr == OS_EOK && exitCode != (ended == __RESULT_GOOD ? 0 : -1)) {
        ERROR("xstate: FAIL %s the %s thread has the exit code %i", part, name, exitCode);
        return -1;
    }
    return ended == __RESULT_GOOD ? 0 : -1;
}

// Stores the result of the calling thread and gives its exit code. The last step of a thread.
static int
__EndThread(
    _Out_ _Atomic(int)* result,
    _In_  int           failed)
{
    atomic_store(result, failed ? __RESULT_BAD : __RESULT_GOOD);
    return failed ? -1 : 0;
}

// Makes one system call after the other that copies memory of this program into the
// kernel, until the round is over. The deadline has passed, so no call sleeps.
static oserr_t
__CopyUntilRoundEnds(
    _In_ unsigned int roundsDone)
{
    OSTimestamp_t past = { .Seconds = 1, .Nanoseconds = 0 };
    oserr_t       oserr = OS_EOK;

    while (g_roundsDone == roundsDone && oserr == OS_EOK &&
           atomic_load(&g_senderState) != __SENDER_STOP) {
        oserr = OSSleep(&past, NULL);
    }
    return oserr;
}

// Sends one SIGUSR1 to the target each time a round asks for it, a moment later. Returns 0
// when it was told to stop.
static int
__SendSignals(
    _In_ uuid_t target)
{
    oserr_t oserr;

    for (;;) {
        unsigned int roundsDone = g_roundsDone;
        int          state = __SENDER_SEND;
        int          send = atomic_compare_exchange_strong(&g_senderState, &state, __SENDER_IDLE);

        if (!send && state == __SENDER_STOP) {
            return 0;
        }

        oserr = __SleepMs(__SEND_DELAY_MS);
        if (oserr == OS_EOK && send) {
            oserr = ThreadsSignal(target, SIGUSR1);
            if (oserr == OS_EOK && g_senderCopies) {
                oserr = __CopyUntilRoundEnds(roundsDone);
            }
        }
        if (oserr != OS_EOK) {
            ERROR("xstate: FAIL the sender thread stopped: %u", oserr);
            return -1;
        }
    }
}

// The sender thread. The argument is the thread that takes the signals.
static _Atomic(int) g_senderResult;

static int
__SenderMain(
    _In_ void* argument)
{
    return __EndThread(&g_senderResult, __SendSignals((uuid_t)(uintptr_t)argument));
}

// Tells whether an upper half of a YMM register is in use. Reads all of them.
static int
__IsUpperUsed(void)
{
    uint64_t halves[2];

    __asm__ __volatile__ (
        "vextractf128 $1, %%ymm0, %%xmm0\n"
#define __ADD_UPPER(number) \
        "vextractf128 $1, %%ymm" #number ", %%xmm1\n" "vorps %%xmm1, %%xmm0, %%xmm0\n"
        __ADD_UPPER(1) __ADD_UPPER(2) __ADD_UPPER(3) __ADD_UPPER(4) __ADD_UPPER(5)
        __ADD_UPPER(6) __ADD_UPPER(7) __ADD_UPPER(8) __ADD_UPPER(9) __ADD_UPPER(10)
        __ADD_UPPER(11) __ADD_UPPER(12) __ADD_UPPER(13) __ADD_UPPER(14) __ADD_UPPER(15)
#undef __ADD_UPPER
        "vmovups %%xmm0, %0\n"
        : "=m" (halves)
        :
        : "xmm0", "xmm1"
    );
    return (halves[0] | halves[1]) != 0;
}

// Fills the upper halves of all YMM registers. A function may change all of them, but it
// must keep the lower halves of YMM6 to YMM15.
static void
__FillUppers(void)
{
#define __FILL_UPPER(number) "vinsertf128 $1, %%xmm0, %%ymm" #number ", %%ymm" #number "\n"
    __asm__ __volatile__ (
        "pcmpeqd %%xmm0, %%xmm0\n"
        __FILL_UPPER(0) __FILL_UPPER(1) __FILL_UPPER(2) __FILL_UPPER(3) __FILL_UPPER(4) __FILL_UPPER(5)
        __FILL_UPPER(6) __FILL_UPPER(7) __FILL_UPPER(8) __FILL_UPPER(9) __FILL_UPPER(10) __FILL_UPPER(11)
        __FILL_UPPER(12) __FILL_UPPER(13) __FILL_UPPER(14) __FILL_UPPER(15)
        ::: "xmm0"
    );
#undef __FILL_UPPER
}

// The handler notes the control values it was started with. Then it changes the
// registers that the calling convention lets a function change, and the control
// values too, so that anything that is not put back shows up.
static void
__OnSignal(
    _In_ int signal)
{
    const uint32_t mxcsr = 0x5F80;
    const uint16_t control = 0x0B7F;
    uint32_t       mxcsrSeen;
    uint16_t       controlSeen;
    int            upperUsed = g_vectorSize == __YMM_SIZE && __IsUpperUsed();

    __asm__ __volatile__ (
        "stmxcsr %0\n"
        "fnstcw %1\n"
        "pcmpeqd %%xmm0, %%xmm0\n" "pcmpeqd %%xmm1, %%xmm1\n" "pcmpeqd %%xmm2, %%xmm2\n"
        "pcmpeqd %%xmm3, %%xmm3\n" "pcmpeqd %%xmm4, %%xmm4\n" "pcmpeqd %%xmm5, %%xmm5\n"
        "fninit\n"
        "fldz\n" "fldz\n" "fldz\n" "fldz\n" "fldz\n" "fldz\n" "fldz\n" "fldz\n"
        "fninit\n"
        "fldcw %3\n"
        "ldmxcsr %2\n"
        : "=m" (mxcsrSeen), "=m" (controlSeen)
        : "m" (mxcsr), "m" (control)
        : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "st", "st(1)", "st(2)", "st(3)", "st(4)",
          "st(5)", "st(6)", "st(7)", "cc", "memory"
    );
    if (g_vectorSize == __YMM_SIZE) {
        __FillUppers();
    }
    _CRT_UNUSED(signal);

    g_handlerMxcsr     = mxcsrSeen;
    g_handlerControl   = controlSeen;
    g_handlerUpperUsed = upperUsed;
    g_handlerRuns++;
}

// Fills a probe with a pattern that is different in every round and register. The bytes count
// upwards in the lower half of a vector register and downwards in the upper half. So no half
// is equal to another one, and a half that ends up in the wrong place is seen.
static void
__PrepareProbe(
    _Out_ struct __Probe* probe,
    _In_  unsigned int    round,
    _In_  uint32_t        mxcsr,
    _In_  uint16_t        control)
{
    memset(probe, 0, sizeof(struct __Probe));
    for (int i = 0; i < __VECTOR_COUNT; i++) {
        for (size_t j = 0; j < g_vectorSize; j++) {
            uint8_t value = (uint8_t)(round * 7 + i * 16 + j % __XMM_SIZE + 1);

            probe->Vectors[i][j] = j < __XMM_SIZE ? value : (uint8_t)~value;
        }
    }

    for (int i = 0; i < __X87_COUNT; i++) {
        // An 80 bit number: 8 bytes of digits with the top bit set, then the exponent.
        for (int j = 0; j < 8; j++) {
            probe->X87[i][j] = (uint8_t)(round * 5 + i * 8 + j);
        }
        probe->X87[i][7] |= 0x80;
        probe->X87[i][8]  = (uint8_t)i;
        probe->X87[i][9]  = 0x40;
    }

    probe->Mxcsr       = mxcsr;
    probe->ControlWord = control;
    probe->MxcsrNormal = __MXCSR_NORMAL;
    probe->VectorSize  = g_vectorSize;
    probe->Left        = g_operands[round % __OPERAND_COUNT][0];
    probe->Right       = g_operands[round % __OPERAND_COUNT][1];
}

// Compares the registers after a signal with the ones before it. Logs what is
// different and returns the number of differences.
static int
__CheckProbe(
    _In_ const char*           part,
    _In_ unsigned int          round,
    _In_ const struct __Probe* probe)
{
    unsigned int xmmLost     = 0;
    unsigned int upperLost   = 0;
    unsigned int x87Lost     = 0;
    uint64_t     flags       = probe->FlagsBefore & __FLAGS_MASK;
    uint64_t     flagsAfter  = probe->FlagsAfter & __FLAGS_MASK;
    uint64_t     equal       = probe->Left == probe->Right;
    int          differences = 0;

    for (int i = 0; i < __VECTOR_COUNT; i++) {
        if (memcmp(probe->Vectors[i], probe->VectorsAfter[i], __XMM_SIZE) != 0) {
            xmmLost |= 1U << i;
        }
        if (memcmp(&probe->Vectors[i][__XMM_SIZE], &probe->VectorsAfter[i][__XMM_SIZE],
                   g_vectorSize - __XMM_SIZE) != 0) {
            upperLost |= 1U << i;
        }
    }
    for (int i = 0; i < __X87_COUNT; i++) {
        if (memcmp(probe->X87[i], probe->X87After[__X87_COUNT - 1 - i], 10) != 0) {
            x87Lost |= 1U << i;
        }
    }

    if (xmmLost != 0) {
        ERROR("xstate: FAIL %s round %u: XMM registers changed, mask 0x%x", part, round, xmmLost);
        differences++;
    }
    if (upperLost != 0) {
        ERROR("xstate: FAIL %s round %u: upper halves of YMM registers changed, mask 0x%x", part, round, upperLost);
        differences++;
    }
    if (x87Lost != 0) {
        ERROR("xstate: FAIL %s round %u: x87 registers changed, mask 0x%x", part, round, x87Lost);
        differences++;
    }
    if (flags != flagsAfter) {
        ERROR("xstate: FAIL %s round %u: flags 0x%x came back as 0x%x", part, round,
              (unsigned int)flags, (unsigned int)flagsAfter);
        differences++;
    }
    if (equal != probe->EqualTaken) {
        ERROR("xstate: FAIL %s round %u: the branch after the compare went the wrong way", part, round);
        differences++;
    }
    if ((probe->MxcsrAfter & __MXCSR_SETTINGS) != probe->Mxcsr) {
        ERROR("xstate: FAIL %s round %u: MXCSR 0x%x came back as 0x%x", part, round,
              (unsigned int)probe->Mxcsr, (unsigned int)probe->MxcsrAfter);
        differences++;
    }
    if ((uint16_t)probe->ControlWordAfter != (uint16_t)probe->ControlWord) {
        ERROR("xstate: FAIL %s round %u: x87 control word 0x%x came back as 0x%x", part, round,
              (unsigned int)probe->ControlWord, (unsigned int)probe->ControlWordAfter);
        differences++;
    }
    return differences;
}

// The first eight bytes of a page of the test file. Never zero.
static uint64_t
__PageMarker(
    _In_ unsigned int page)
{
    return 0x5853544154450000ULL + page + 1;
}

// Writes the test file. The data disk can appear late in the boot, so opening it
// is tried again for a while.
static int
__WriteTestFile(void)
{
    static uint8_t page[__PAGE_SIZE];
    FILE*          file = NULL;
    int            failed = 0;

    for (int waited = 0; waited < __FILE_WAIT_MS; waited += __FILE_STEP_MS) {
        file = fopen(__FILE_PATH, "wb");
        if (file != NULL) {
            break;
        }
        if (usched_job_sleep_us(__FILE_STEP_MS * 1000U) != 0) {
            ERROR("xstate: FAIL file waiting for the data disk");
            return -1;
        }
    }
    if (file == NULL) {
        ERROR("xstate: FAIL file cannot create %s", __FILE_PATH);
        return -1;
    }

    for (unsigned int i = 0; i < __FILE_PAGES; i++) {
        uint64_t marker = __PageMarker(i);
        memset(&page[0], (int)(i + 1), sizeof(page));
        memcpy(&page[0], &marker, sizeof(marker));
        if (fwrite(&page[0], 1, sizeof(page), file) != sizeof(page)) {
            ERROR("xstate: FAIL file cannot write page %u of %s", i, __FILE_PATH);
            failed = 1;
            break;
        }
    }
    if (fclose(file) != 0) {
        ERROR("xstate: FAIL file cannot close %s", __FILE_PATH);
        failed = 1;
    }
    return failed ? -1 : 0;
}

// Maps the file once and touches each page once. The two kinds of file view fill a
// page in different ways. libos copies into the page of a private view, and the file
// service writes into the page of a shared one. handle is the open file for a private
// view, and file the one for a shared view. The other one is NULL. (mmap makes a shared
// view for MAP_PRIVATE too, so the private one is made with the call of libos.)
// Returns the number of signals that were checked, or -1 when something was wrong.
static int
__TouchFile(
    _In_ FILE*        file,
    _In_ OSHandle_t*  handle,
    _In_ unsigned int round)
{
    const char*    kind = handle != NULL ? "private" : "shared";
    struct __Probe probe;
    unsigned int   attributes[__FILE_PAGES];
    uint8_t*       view = NULL;
    oserr_t        oserr = OS_EOK;
    int            failed = 0;

    if (handle != NULL) {
        oserr = OSFileViewCreate(handle, FILEVIEW_READ, 0, __FILE_PAGES * __PAGE_SIZE, (void**)&view);
    } else {
        view = mmap(NULL, __FILE_PAGES * __PAGE_SIZE, PROT_READ, MAP_SHARED, fileno(file), 0);
    }
    if (oserr != OS_EOK || view == NULL) {
        ERROR("xstate: FAIL file cannot make a %s mapping of %s: %u", kind, __FILE_PATH, oserr);
        return -1;
    }

    // A page that is present already would give no signal.
    oserr = MemoryQueryAttributes(view, __FILE_PAGES * __PAGE_SIZE, &attributes[0]);
    if (oserr != OS_EOK) {
        ERROR("xstate: FAIL file cannot read the attributes of the mapping: %u", oserr);
        failed = 1;
    }

    for (unsigned int i = 0; i < __FILE_PAGES && !failed; i++) {
        unsigned int number = round * __FILE_PAGES + i;
        uint64_t     value;

        if (attributes[i] & MEMORY_COMMIT) {
            ERROR("xstate: FAIL file %s page %u was present before it was touched", kind, i);
            failed = 1;
            break;
        }

        __PrepareProbe(&probe, number, __MXCSR_NORMAL, __CONTROL_NORMAL);
        value = __ProbeRead(&probe, (const uint64_t*)(view + (size_t)i * __PAGE_SIZE));
        if (value != __PageMarker(i)) {
            ERROR("xstate: FAIL file %s page %u holds 0x%llx", kind, i, (unsigned long long)value);
            failed = 1;
        }
        if (__CheckProbe("file", number, &probe) != 0) {
            failed = 1;
        }
    }

    if (handle != NULL) {
        oserr = OSFileViewUnmap(view, __FILE_PAGES * __PAGE_SIZE);
    } else {
        oserr = munmap(view, __FILE_PAGES * __PAGE_SIZE) == 0 ? OS_EOK : OS_EUNKNOWN;
    }
    if (oserr != OS_EOK) {
        ERROR("xstate: FAIL file cannot remove the %s mapping: %u", kind, oserr);
        failed = 1;
    }
    return failed ? -1 : __FILE_PAGES;
}

// Makes half of the rounds with private views and half with shared ones. The file is
// opened again for the second half, as the file service refuses two open handles.
static int
__TestFile(void)
{
    FILE*      file;
    OSHandle_t handle;
    oserr_t    oserr;
    int        signals = 0;
    int        touched = 0;

    if (__WriteTestFile() != 0) {
        return -1;
    }

    oserr = OSOpenPath(__FILE_PATH, __FILE_BINARY | __FILE_READ_ACCESS, FILE_PERMISSION_READ, &handle);
    if (oserr != OS_EOK) {
        ERROR("xstate: FAIL file cannot open %s: %u", __FILE_PATH, oserr);
        return -1;
    }

    // The first round with a difference ends the part. More would only repeat it.
    for (unsigned int i = 0; i < __FILE_ROUNDS / 2 && touched >= 0; i++) {
        touched = __TouchFile(NULL, &handle, i);
        signals += touched;
    }
    OSHandleDestroy(&handle);
    if (touched < 0) {
        return -1;
    }

    file = fopen(__FILE_PATH, "rb");
    if (file == NULL) {
        ERROR("xstate: FAIL file cannot open %s with fopen", __FILE_PATH);
        return -1;
    }
    for (unsigned int i = __FILE_ROUNDS / 2; i < __FILE_ROUNDS && touched >= 0; i++) {
        touched = __TouchFile(file, NULL, i);
        signals += touched;
    }
    if (fclose(file) != 0) {
        ERROR("xstate: FAIL file cannot close %s", __FILE_PATH);
        return -1;
    }
    if (touched < 0) {
        return -1;
    }
    NOTICE("xstate: PASS file signals=%i", signals);
    return 0;
}

// Checks the registers after a signal, and the control values that the handler saw.
// Returns the number of differences.
static int
__CheckSignal(
    _In_ const char*           part,
    _In_ unsigned int          round,
    _In_ const struct __Probe* probe)
{
    int failed = __CheckProbe(part, round, probe);

    if ((g_handlerMxcsr & __MXCSR_SETTINGS) != __MXCSR_NORMAL || g_handlerControl != __CONTROL_NORMAL) {
        ERROR("xstate: FAIL %s round %u: the handler started with MXCSR 0x%x and x87 control word 0x%x",
              part, round, g_handlerMxcsr, g_handlerControl);
        failed++;
    }
    if (g_handlerUpperUsed) {
        ERROR("xstate: FAIL %s round %u: the handler started with upper halves of the program", part, round);
        failed++;
    }
    return failed;
}

// Sends signals from this thread to itself. Changed control values are used, so the
// handler must also have started with the normal ones.
static int
__TestSelf(
    _In_ const char* part)
{
    struct __Probe probe;

    for (unsigned int round = 0; round < __SIGNAL_ROUNDS; round++) {
        unsigned int runs = g_handlerRuns;
        oserr_t      oserr;

        __PrepareProbe(&probe, round, __MXCSR_CHANGED, __CONTROL_CHANGED);
        oserr = __ProbeSelf(&probe);
        if (oserr != OS_EOK || g_handlerRuns != runs + 1) {
            ERROR("xstate: FAIL %s round %u: the call returned %u and the handler ran %u times",
                  part, round, oserr, g_handlerRuns - runs);
            return -1;
        }
        if (__CheckSignal(part, round, &probe) != 0) {
            return -1;
        }
    }
    NOTICE("xstate: PASS %s signals=%i", part, __SIGNAL_ROUNDS);
    return 0;
}

// Waits for a handler that had not run when the sleep returned. It makes no system
// call, as the end of one would start the handler. Returns 0 when it has run.
static int
__WaitForLateHandler(
    _In_ unsigned int runs)
{
    for (unsigned int i = 0; i < __LATE_SPINS; i++) {
        if (g_handlerRuns != runs) {
            return 0;
        }
    }
    return -1;
}

// Makes the rounds of one part while the sender thread runs.
static int
__RunSignalRounds(
    _In_ const char*  part,
    _In_ unsigned int rounds,
    _In_ uint32_t     mxcsr,
    _In_ uint16_t     control)
{
    struct __Probe probe;
    OSTimestamp_t  deadline;
    unsigned int   round   = 0;
    unsigned int   repeats = 0;
    unsigned int   late    = 0;

    while (round < rounds) {
        unsigned int runs = g_handlerRuns;
        oserr_t      oserr;

        oserr = __GetDeadline(__SLEEP_LIMIT_MS, &deadline);
        if (oserr != OS_EOK) {
            ERROR("xstate: FAIL %s round %u: cannot read the time: %u", part, round, oserr);
            return -1;
        }

        __PrepareProbe(&probe, round, mxcsr, control);
        oserr = __ProbeSleep(&probe, &deadline);
        g_roundsDone++;
        if (g_allowLate && oserr == OS_EINTERRUPTED && g_handlerRuns == runs &&
            __WaitForLateHandler(runs) == 0) {
            if (++late > __LATE_ROUNDS) {
                ERROR("xstate: FAIL %s round %u: the handler came late too often", part, round);
                return -1;
            }
            continue;
        }
        if (g_handlerRuns != runs + 1) {
            ERROR("xstate: FAIL %s round %u: the handler ran %u times, sleep returned %u",
                  part, round, g_handlerRuns - runs, oserr);
            return -1;
        }

        // The registers must be right wherever the signal came.
        if (__CheckSignal(part, round, &probe) != 0) {
            return -1;
        }

        if (oserr == OS_EINTERRUPTED) {
            round++;
        } else if (oserr != OS_EOK || ++repeats > __SIGNAL_REPEATS) {
            ERROR("xstate: FAIL %s round %u: sleep returned %u after %u repeats", part, round, oserr, repeats);
            return -1;
        }
    }
    NOTICE("xstate: PASS %s signals=%u repeats=%u late=%u", part, rounds, repeats, late);
    return 0;
}

static int
__TestSignal(
    _In_ const char*  part,
    _In_ unsigned int rounds,
    _In_ uint32_t     mxcsr,
    _In_ uint16_t     control)
{
    OSThreadParameters_t parameters;
    uuid_t               sender;
    oserr_t              oserr;
    int                  failed;

    atomic_store(&g_senderState, __SENDER_IDLE);
    atomic_store(&g_senderResult, __RESULT_NONE);
    ThreadParametersInitialize(&parameters);
    parameters.Name = "xstate-sender";
    oserr = ThreadsCreate(&sender, &parameters, __SenderMain, (void*)(uintptr_t)ThreadsCurrentId());
    if (oserr != OS_EOK) {
        ERROR("xstate: FAIL %s cannot create the sender thread: %u", part, oserr);
        return -1;
    }

    failed = __RunSignalRounds(part, rounds, mxcsr, control);

    atomic_store(&g_senderState, __SENDER_STOP);
    if (__JoinThread(part, "sender", sender, &g_senderResult) != 0) {
        return -1;
    }
    return failed;
}

// Tells whether the kernel has turned AVX on. CPUID leaf 1 shows in bit 28 of ecx that the CPU
// has AVX, and in bit 27 that the kernel uses XSAVE. Only then XGETBV may be used. It reads
// XCR0, where bit 1 stands for the XMM registers and bit 2 for the upper halves of the YMM
// registers.
static int
__IsAvxOn(void)
{
    uint32_t needed = (1U << 27) | (1U << 28);
    uint32_t eax = 1;
    uint32_t ebx;
    uint32_t ecx = 0;
    uint32_t edx;

    __asm__ __volatile__ ("cpuid" : "+a" (eax), "=b" (ebx), "+c" (ecx), "=d" (edx));
    if ((ecx & needed) != needed) {
        return 0;
    }
    __asm__ __volatile__ ("xgetbv" : "=a" (eax), "=d" (edx) : "c" (0));
    return (eax & 0x6) == 0x6;
}

// The number of the core that runs the caller, from CPUID. A thread never changes its core.
static uint32_t
__GetCore(void)
{
    uint32_t eax = 1;
    uint32_t ebx;
    uint32_t ecx = 0;
    uint32_t edx;

    __asm__ __volatile__ ("cpuid" : "+a" (eax), "=b" (ebx), "+c" (ecx), "=d" (edx));
    return ebx >> 24;
}

// How a thread of the part threads gives its core away in a round.
enum __SwitchKind {
    __SWITCH_SLEEP,
    __SWITCH_YIELD,
    __SWITCH_SPIN,
    __SWITCH_KINDS
};

// What a thread of the part threads did.
struct __PatternThread {
    unsigned int Index;    // from 1, so 0 in a register belongs to nobody
    uint32_t     Core;
    unsigned int Rounds;
    unsigned int Switched; // rounds in which another thread is known to have run
    _Atomic(int) Result;   // enum __ThreadResult
};
static struct __PatternThread g_patternThreads[__THREAD_COUNT];

// The thread that loaded its registers last on each core, and how many threads each core
// has. The second does not change any more once all threads are ready.
static volatile uint32_t g_lastOnCore[__CORE_LIMIT];
static _Atomic(int)      g_threadsOnCore[__CORE_LIMIT];

// The threads that are ready to begin, those that have played all their rounds, and those
// that have stopped playing. A failed thread stops the others.
static _Atomic(int)      g_threadsReady;
static _Atomic(int)      g_threadsDone;
static _Atomic(int)      g_threadsStopped;
static _Atomic(int)      g_threadsFailed;

// Loads the registers, notes the thread for its core and then gives the core away with a
// system call between the compare and its branch.
static oserr_t
__ProbeSwitch(
    _In_ struct __Probe*    probe,
    _In_ uint64_t           number,
    _In_ uint64_t           argument,
    _In_ volatile uint32_t* last,
    _In_ uint32_t           index)
{
    __asm__ __volatile__ (
        __RUN_PROBE("movl %%edx, (%%rsi)", "int $0x60")
        : "+a" (number)
        : "D" (probe), "S" (last), "d" (index), "b" (argument), "c" ((uint64_t)0), __PROBE_OFFSETS
        : __PROBE_CLOBBERS
    );
    return (oserr_t)number;
}

// The same without a system call. Spins until another thread has noted itself for the
// core, or until the steps have run out. The loop changes no CPU flag.
static void
__ProbeSpin(
    _In_ struct __Probe*    probe,
    _In_ volatile uint32_t* last,
    _In_ uint32_t           index)
{
    uint64_t steps = __THREAD_SPIN_STEPS;
    uint64_t self  = index;
    uint64_t seen;

    __asm__ __volatile__ (
        __RUN_PROBE("movl %%eax, (%%rsi)\nnegq %%rax",
            "2:\n"
            "pause\n"
            "movl (%%rsi), %%ecx\n"
            "leaq (%%rcx,%%rax), %%rcx\n"
            "jrcxz 3f\n"
            "jmp 4f\n"
            "3:\n"
            "leaq -1(%%rdx), %%rdx\n"
            "movq %%rdx, %%rcx\n"
            "jrcxz 4f\n"
            "jmp 2b\n"
            "4:")
        : "+d" (steps), "+a" (self), "=&c" (seen)
        : "D" (probe), "S" (last), __PROBE_OFFSETS
        : __PROBE_CLOBBERS
    );
}

// Fills a probe with the pattern of one thread and round. The first four bytes of each half
// of a register name the thread, the half and the round, so no two patterns are equal. The
// control values also differ between the threads.
static void
__PreparePattern(
    _Out_ struct __Probe* probe,
    _In_  unsigned int    index,
    _In_  unsigned int    round)
{
    static const uint16_t precisions[] = { 0x0000, 0x0200, 0x0300 };
    uint32_t              mxcsr;
    uint16_t              control;

    // MXCSR: the rounding in bits 13 and 14, and in bits 15 and 6 whether very small
    // numbers count as zero. x87: the precision in bits 8 and 9, the rounding in 10 and 11.
    // All errors stay hidden.
    mxcsr   = __MXCSR_NORMAL | ((index & 7) << 13) | (((index >> 3) & 1) << 6);
    control = (uint16_t)(0x007F | precisions[index % 3] | ((index & 3) << 10));
    __PrepareProbe(probe, index * __THREAD_ROUNDS + round, mxcsr, control);

    for (int i = 0; i < __VECTOR_COUNT; i++) {
        for (size_t j = 0; j < g_vectorSize; j += __XMM_SIZE) {
            probe->Vectors[i][j]     = (uint8_t)index;
            probe->Vectors[i][j + 1] = (uint8_t)(i + j);
            probe->Vectors[i][j + 2] = (uint8_t)round;
            probe->Vectors[i][j + 3] = (uint8_t)(round >> 8);
        }
    }
    for (int i = 0; i < __X87_COUNT; i++) {
        probe->X87[i][0] = (uint8_t)index;
        probe->X87[i][1] = (uint8_t)i;
        probe->X87[i][2] = (uint8_t)round;
        probe->X87[i][3] = (uint8_t)(round >> 8);
    }
}

// Plays one round. Returns 0 when the registers came back right.
static int
__PlayRound(
    _InOut_ struct __PatternThread* thread)
{
    static const char* const kinds[__SWITCH_KINDS] = { "sleep", "yield", "spin" };
    unsigned int             kind = thread->Rounds % __SWITCH_KINDS;
    volatile uint32_t*       last = &g_lastOnCore[thread->Core];
    struct __Probe           probe;
    OSTimestamp_t            deadline;
    oserr_t                  oserr = OS_EOK;
    int                      switched;

    // The spin needs another thread on the core. Where the threads run is the choice of the
    // scheduler, so a thread without one is no fault.
    if (kind == __SWITCH_SPIN && atomic_load(&g_threadsOnCore[thread->Core]) == 1) {
        kind = __SWITCH_YIELD;
    }

    if (kind == __SWITCH_SLEEP) {
        oserr = __GetDeadline(__THREAD_SLEEP_MS, &deadline);
        if (oserr != OS_EOK) {
            ERROR("xstate: FAIL threads thread %u cannot read the time: %u", thread->Index, oserr);
            return -1;
        }
    }

    __PreparePattern(&probe, thread->Index, thread->Rounds);
    if (kind == __SWITCH_SLEEP) {
        oserr = __ProbeSwitch(&probe, __SLEEP_NUMBER, (uint64_t)&deadline, last, thread->Index);
    } else if (kind == __SWITCH_YIELD) {
        oserr = __ProbeSwitch(&probe, __YIELD_NUMBER, 0, last, thread->Index);
    } else {
        __ProbeSpin(&probe, last, thread->Index);
    }
    switched = *last != thread->Index;

    if (__CheckProbe("threads", thread->Rounds, &probe) != 0) {
        ERROR("xstate: FAIL threads thread %u on core %u after a %s, XMM0 holds the pattern of thread %u",
              thread->Index, thread->Core, kinds[kind], probe.VectorsAfter[0][0]);
        return -1;
    }
    if (oserr != OS_EOK) {
        ERROR("xstate: FAIL threads thread %u: the %s returned %u", thread->Index, kinds[kind], oserr);
        return -1;
    }
    if (kind == __SWITCH_SPIN && !switched) {
        // The others have ended already when one of them failed.
        if (!atomic_load(&g_threadsFailed)) {
            ERROR("xstate: FAIL threads no other thread ran on core %u while thread %u spun",
                  thread->Core, thread->Index);
        }
        return -1;
    }
    thread->Switched += switched;
    thread->Rounds++;
    return 0;
}

// Plays the rounds of one thread. It goes on until all threads have played theirs, so that
// nobody is left without another thread on its core.
static int
__PlayRounds(
    _InOut_ struct __PatternThread* thread)
{
    thread->Core = __GetCore();
    if (thread->Core >= __CORE_LIMIT) {
        ERROR("xstate: FAIL threads core %u is above the limit", thread->Core);
        atomic_store(&g_threadsFailed, 1);
        return -1;
    }

    atomic_fetch_add(&g_threadsOnCore[thread->Core], 1);
    atomic_fetch_add(&g_threadsReady, 1);
    while (atomic_load(&g_threadsReady) != __THREAD_COUNT && !atomic_load(&g_threadsFailed)) {
        if (__SleepMs(__THREAD_SLEEP_MS) != OS_EOK) {
            ERROR("xstate: FAIL threads thread %u cannot sleep", thread->Index);
            atomic_store(&g_threadsFailed, 1);
        }
    }

    while (atomic_load(&g_threadsDone) != __THREAD_COUNT && !atomic_load(&g_threadsFailed)) {
        if (__PlayRound(thread) != 0) {
            atomic_store(&g_threadsFailed, 1);
            break;
        }
        if (thread->Rounds == __THREAD_ROUNDS) {
            atomic_fetch_add(&g_threadsDone, 1);
        }
    }

    // A thread that still spins on this core would wait for the next pattern in vain. It
    // may only begin to spin now, so the note is removed until every thread has stopped.
    atomic_fetch_add(&g_threadsStopped, 1);
    while (atomic_load(&g_threadsStopped) != atomic_load(&g_threadsReady)) {
        g_lastOnCore[thread->Core] = 0;
        if (__SleepMs(__THREAD_SLEEP_MS) != OS_EOK) {
            ERROR("xstate: FAIL threads thread %u cannot sleep at its end", thread->Index);
            atomic_store(&g_threadsFailed, 1);
            break;
        }
    }
    return atomic_load(&g_threadsFailed) ? -1 : 0;
}

static int
__PatternMain(
    _In_ void* argument)
{
    struct __PatternThread* thread = argument;
    return __EndThread(&thread->Result, __PlayRounds(thread));
}

static int
__TestThreads(
    _In_ const char* part)
{
    OSThreadParameters_t parameters;
    uuid_t               threads[__THREAD_COUNT];
    oserr_t              oserr;
    int                  created;

    atomic_store(&g_threadsReady, 0);
    atomic_store(&g_threadsDone, 0);
    atomic_store(&g_threadsStopped, 0);
    atomic_store(&g_threadsFailed, 0);
    for (int i = 0; i < __CORE_LIMIT; i++) {
        atomic_store(&g_threadsOnCore[i], 0);
    }
    memset(&g_patternThreads[0], 0, sizeof(g_patternThreads));

    for (created = 0; created < __THREAD_COUNT; created++) {
        g_patternThreads[created].Index = created + 1;
        ThreadParametersInitialize(&parameters);
        parameters.Name = "xstate-pattern";
        oserr = ThreadsCreate(&threads[created], &parameters, __PatternMain, &g_patternThreads[created]);
        if (oserr != OS_EOK) {
            ERROR("xstate: FAIL %s cannot create thread %i: %u", part, created + 1, oserr);
            atomic_store(&g_threadsFailed, 1);
            break;
        }
    }

    for (int i = 0; i < created; i++) {
        if (__JoinThread(part, "pattern", threads[i], &g_patternThreads[i].Result) != 0) {
            atomic_store(&g_threadsFailed, 1);
        }
        NOTICE("xstate: thread %u core %u rounds=%u switched=%u", g_patternThreads[i].Index,
               g_patternThreads[i].Core, g_patternThreads[i].Rounds, g_patternThreads[i].Switched);
    }
    if (atomic_load(&g_threadsFailed)) {
        return -1;
    }
    NOTICE("xstate: PASS %s signals=0", part);
    return 0;
}

// Whose turn it is in the part cost: the main thread, the partner, or nobody any more.
enum __Turn {
    __TURN_MAIN,
    __TURN_PARTNER,
    __TURN_STOP
};
static _Atomic(int) g_costTurn;

// The core that ran the partner.
static uint32_t g_partnerCore;

// The functions with this mark run between the switches that are measured. The compiler
// may not use a vector register in them, so only the assembly below does. They call the
// kernel themselves, as the functions of libos are built without the mark.
#define __NO_REGISTERS __attribute__((noinline, target("general-regs-only")))

__NO_REGISTERS static oserr_t
__CallKernel(
    _In_ uint64_t    number,
    _In_ const void* argument0,
    _In_ const void* argument1)
{
    uint64_t result = number;

    __asm__ __volatile__ (
        "int $0x60"
        : "+a" (result)
        : "b" (argument0), "c" (argument1)
        : "cc", "memory"
    );
    return (oserr_t)result;
}

// Sleeps until it is the turn of the caller. Returns OS_EINTERRUPTED when the part is over.
__NO_REGISTERS static oserr_t
__WaitForTurn(
    _In_ int self)
{
    OSFutexParameters_t parameters;
    oserr_t             oserr;
    int                 turn;

    parameters.Futex0   = &g_costTurn;
    parameters.Futex1   = NULL;
    parameters.Count    = 0;
    parameters.Op       = 0;
    parameters.Flags    = FUTEX_FLAG_WAIT | FUTEX_FLAG_PRIVATE;
    parameters.Deadline = NULL;
    for (;;) {
        turn = atomic_load(&g_costTurn);
        if (turn == self) {
            return OS_EOK;
        }
        if (turn == __TURN_STOP) {
            return OS_EINTERRUPTED;
        }

        // The kernel answers OS_EINTERRUPTED when the value has changed already.
        parameters.Expected0 = turn;
        oserr = __CallKernel(__FUTEX_WAIT_NUMBER, NULL, &parameters);
        if (oserr != OS_EOK && oserr != OS_EINTERRUPTED) {
            return oserr;
        }
    }
}

__NO_REGISTERS static oserr_t
__GiveTurn(
    _In_ int next)
{
    OSFutexParameters_t parameters;
    oserr_t             oserr;

    parameters.Futex0    = &g_costTurn;
    parameters.Futex1    = NULL;
    parameters.Expected0 = 1; // The number of threads to wake.
    parameters.Count     = 0;
    parameters.Op        = 0;
    parameters.Flags     = FUTEX_FLAG_WAKE | FUTEX_FLAG_PRIVATE;
    parameters.Deadline  = NULL;
    atomic_store(&g_costTurn, next);
    oserr = __CallKernel(__FUTEX_WAKE_NUMBER, &parameters, NULL);

    // The kernel answers OS_ENOENT when nobody waits at that moment. That is no error, as
    // the turn is stored before the call. A thread that comes later sees it and does not
    // sleep.
    if (oserr == OS_ENOENT) {
        return OS_EOK;
    }
    return oserr;
}

// Takes the turn of one thread a number of times. With a step it adds the step to XMM0 in
// each turn. The step differs between the threads, so a mixed up register shows. With AVX
// the upper half of YMM0 holds the step, and nothing changes it.
// sumOut receives XMM0, and upperOut the upper half of YMM0. Both are 0 without a step, and
// upperOut also without AVX.
__NO_REGISTERS static oserr_t
__TakeTurns(
    _In_  int          self,
    _In_  unsigned int rounds,
    _In_  uint64_t     step,
    _Out_ uint64_t*    sumOut,
    _Out_ uint64_t*    upperOut)
{
    int      other = self == __TURN_MAIN ? __TURN_PARTNER : __TURN_MAIN;
    int      wide  = step != 0 && g_vectorSize == __YMM_SIZE;
    uint64_t sum   = 0;
    uint64_t upper = 0;
    oserr_t  oserr;

    if (step != 0) {
        __asm__ __volatile__ ("movq %0, %%xmm1\npxor %%xmm0, %%xmm0\n" :: "r" (step));
    }
    if (wide) {
        __asm__ __volatile__ ("vinsertf128 $1, %xmm1, %ymm0, %ymm0\n");
    }
    for (unsigned int i = 0; i < rounds; i++) {
        oserr = __WaitForTurn(self);
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (step != 0) {
            __asm__ __volatile__ ("paddq %xmm1, %xmm0\n");
        }
        oserr = __GiveTurn(other);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }

    // The main thread waits for the last answer, so its rounds are complete.
    if (self == __TURN_MAIN) {
        oserr = __WaitForTurn(self);
        if (oserr != OS_EOK) {
            return oserr;
        }
    }
    if (step != 0) {
        __asm__ __volatile__ ("movq %%xmm0, %0\n" : "=r" (sum));
    }
    if (wide) {
        __asm__ __volatile__ ("vextractf128 $1, %%ymm0, %%xmm0\nvmovq %%xmm0, %0\nvzeroupper\n" : "=r" (upper));
    }
    *sumOut   = sum;
    *upperOut = upper;
    return OS_EOK;
}

// Plays one batch and checks the sum. Returns 0 when it was right.
static int
__PlayBatch(
    _In_ int self,
    _In_ int withRegisters)
{
    uint64_t step = withRegisters ? (self == __TURN_MAIN ? 3 : 5) : 0;
    uint64_t sum;
    uint64_t upper;
    oserr_t  oserr;

    oserr = __TakeTurns(self, __COST_ROUNDS, step, &sum, &upper);
    if (oserr == OS_EINTERRUPTED) {
        return -1;
    }
    if (oserr != OS_EOK) {
        ERROR("xstate: FAIL cost thread %i: the kernel answered %u", self, oserr);
        return -1;
    }
    if (sum != step * __COST_ROUNDS) {
        ERROR("xstate: FAIL cost thread %i: XMM0 holds %llu, not %llu", self,
              (unsigned long long)sum, (unsigned long long)(step * __COST_ROUNDS));
        return -1;
    }
    if (g_vectorSize == __YMM_SIZE && upper != step) {
        ERROR("xstate: FAIL cost thread %i: the upper half of YMM0 holds %llu, not %llu", self,
              (unsigned long long)upper, (unsigned long long)step);
        return -1;
    }
    return 0;
}

static void
__StopCost(void)
{
    oserr_t oserr = __GiveTurn(__TURN_STOP);
    if (oserr != OS_EOK) {
        ERROR("xstate: FAIL cost cannot stop the other thread: %u", oserr);
    }
}

// Plays the batches of the second thread of the part cost.
static int
__PlayPartner(void)
{
    g_partnerCore = __GetCore();
    for (int withRegisters = 0; withRegisters < 2; withRegisters++) {
        for (int i = 0; i <= __COST_BATCHES; i++) {
            if (__PlayBatch(__TURN_PARTNER, withRegisters) != 0) {
                __StopCost();
                return -1;
            }
        }
    }
    return 0;
}

static _Atomic(int) g_partnerResult;

static int
__PartnerMain(
    _In_ void* argument)
{
    _CRT_UNUSED(argument);
    return __EndThread(&g_partnerResult, __PlayPartner());
}

static int
__CompareTimes(
    _In_ const void* first,
    _In_ const void* second)
{
    uint64_t a = *(const uint64_t*)first;
    uint64_t b = *(const uint64_t*)second;
    return (a > b) - (a < b);
}

// Measures the batches of one kind and logs the time of a round trip.
static int
__MeasureRoundTrips(
    _In_ int withRegisters)
{
    static uint64_t times[__COST_BATCHES];
    OSTimestamp_t   start;
    OSTimestamp_t   end;
    oserr_t         oserr;

    for (int i = 0; i <= __COST_BATCHES; i++) {
        oserr = OSGetTime(OSTimeSource_MONOTONIC, &start);
        if (oserr == OS_EOK) {
            if (__PlayBatch(__TURN_MAIN, withRegisters) != 0) {
                return -1;
            }
            oserr = OSGetTime(OSTimeSource_MONOTONIC, &end);
        }
        if (oserr != OS_EOK) {
            ERROR("xstate: FAIL cost cannot read the time: %u", oserr);
            return -1;
        }
        if (i > 0) {
            times[i - 1] = (uint64_t)((end.Seconds - start.Seconds) * NSEC_PER_SEC +
                                      (end.Nanoseconds - start.Nanoseconds)) / __COST_ROUNDS;
        }
    }

    qsort(&times[0], __COST_BATCHES, sizeof(times[0]), __CompareTimes);
    NOTICE("xstate: cost %s registers: round trip ns min=%llu median=%llu max=%llu",
           withRegisters ? "with" : "without", (unsigned long long)times[0],
           (unsigned long long)times[__COST_BATCHES / 2], (unsigned long long)times[__COST_BATCHES - 1]);
    return 0;
}

static int
__TestCost(
    _In_ const char* part)
{
    OSThreadParameters_t parameters;
    uuid_t               partner;
    oserr_t              oserr;
    int                  failed;

    atomic_store(&g_costTurn, __TURN_MAIN);
    atomic_store(&g_partnerResult, __RESULT_NONE);
    ThreadParametersInitialize(&parameters);
    parameters.Name = "xstate-partner";
    oserr = ThreadsCreate(&partner, &parameters, __PartnerMain, NULL);
    if (oserr != OS_EOK) {
        ERROR("xstate: FAIL %s cannot create the partner thread: %u", part, oserr);
        return -1;
    }

    failed = __MeasureRoundTrips(0);
    if (failed == 0) {
        failed = __MeasureRoundTrips(1);
    }
    if (failed != 0) {
        __StopCost();
    }

    if (__JoinThread(part, "partner", partner, &g_partnerResult) != 0) {
        return -1;
    }
    if (failed == 0 && g_partnerCore != __GetCore()) {
        ERROR("xstate: FAIL %s the threads ran on the cores %u and %u, use one core", part,
              __GetCore(), g_partnerCore);
        return -1;
    }
    if (failed == 0) {
        NOTICE("xstate: PASS %s signals=0", part);
    }
    return failed;
}

// Runs the part with this name. Returns 0 when everything in it was right.
static int
__RunPart(
    _In_ const char* part)
{
    if (strcmp(part, "signal") == 0) {
        return __TestSignal(part, __SIGNAL_ROUNDS, __MXCSR_NORMAL, __CONTROL_NORMAL);
    }
    if (strcmp(part, "control") == 0) {
        return __TestSignal(part, __SIGNAL_ROUNDS, __MXCSR_CHANGED, __CONTROL_CHANGED);
    }
    if (strcmp(part, "busy") == 0) {
        int failed;

        g_senderCopies = 1;
        failed = __TestSignal(part, __BUSY_ROUNDS, __MXCSR_NORMAL, __CONTROL_NORMAL);
        g_senderCopies = 0;
        return failed;
    }
    if (strcmp(part, "self") == 0) {
        return __TestSelf(part);
    }
    if (strcmp(part, "file") == 0) {
        return __TestFile();
    }
    if (strcmp(part, "threads") == 0) {
        return __TestThreads(part);
    }
    if (strcmp(part, "cost") == 0) {
        return __TestCost(part);
    }
    ERROR("xstate: FAIL %s is not a part of the test", part);
    return -1;
}

static void
__TestMain(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    char          arguments[] = XSTATE_ARGUMENTS;
    char*         context = NULL;
    char*         word;
    unsigned long seconds;
    int           parts = 0;
    int           failed = 0;

    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    g_vectorSize = __IsAvxOn() ? __YMM_SIZE : __XMM_SIZE;
    NOTICE("xstate: arguments \"%s\" registers %s", XSTATE_ARGUMENTS, g_vectorSize == __YMM_SIZE ? "ymm" : "xmm");
    word = strtok_r(&arguments[0], " ", &context);
    seconds = word != NULL ? strtoul(word, NULL, 10) : 0;
    if (usched_job_sleep_us((uint64_t)seconds * 1000000U) != 0) {
        ERROR("xstate: FAIL waiting %lu seconds", seconds);
        return;
    }

    if (signal(SIGUSR1, __OnSignal) == SIG_ERR) {
        ERROR("xstate: FAIL installing the signal handler");
        return;
    }

    for (word = strtok_r(NULL, " ", &context); word != NULL; word = strtok_r(NULL, " ", &context)) {
        if (strcmp(word, __LATE_WORD) == 0) {
            g_allowLate = 1;
            continue;
        }
        parts++;
        if (__RunPart(word) != 0) {
            failed++;
        }
    }

    if (failed != 0 || parts == 0) {
        ERROR("xstate: FAIL %i of %i parts", failed, parts);
    } else {
        NOTICE("xstate: PASS all %i parts", parts);
    }
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own job.
    if (usched_job_queue(__TestMain, NULL) == UUID_INVALID) {
        ERROR("xstate: FAIL queueing the test job");
    }
}
