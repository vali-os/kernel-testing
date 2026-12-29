/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * Host test for the kernel log ring buffer in kernel/output/log.c and for
 * SpinlockTryAcquireIrq in kernel/sync/spinlock.c. Run it through
 * kernel_log_test.py, which builds it with ASan and UBSan.
 *
 * Interrupt state is modelled as a nesting depth per thread. ArchIrqStateDisable
 * returns the depth before the call, and ArchIrqStateRestore sets it back.
 * A depth of 0 means interrupts are enabled.
 *
 * Every thread of the test is a CPU of its own, with its own core ID. The cases of
 * the handover need a CPU to stop at one exact place, so that another CPU can act
 * there. A gate does that. It makes a CPU stop when it prints a character or
 * changes OutputState, and the test opens the gate when the other CPU is done. The
 * test sees where a CPU is from the changes it has made and never from the time.
 * The atomic operations of log.c are wrapped for this.
 */

#ifndef LOG_SOURCE
#define LOG_SOURCE "../kernel/output/log.c"
#endif
#ifndef SPINLOCK_SOURCE
#define SPINLOCK_SOURCE "../kernel/sync/spinlock.c"
#endif

#include <stdatomic.h>

static void __BeforeLoad(const volatile void* object);
static void __BeforeExchange(const volatile void* object, int desired);
static void __AfterChange(const volatile void* object, int desired);

#undef atomic_load
#undef atomic_store
#undef atomic_compare_exchange_strong
#define atomic_load(object) \
    (__BeforeLoad(object), __c11_atomic_load((object), __ATOMIC_SEQ_CST))
#define atomic_store(object, desired) \
    (__c11_atomic_store((object), (desired), __ATOMIC_SEQ_CST), \
     __AfterChange((object), (int)(desired)))
#define atomic_compare_exchange_strong(object, expected, desired) \
    (__BeforeExchange((object), (int)(desired)), \
     __c11_atomic_compare_exchange_strong((object), (expected), (desired), \
                                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) \
         ? (__AfterChange((object), (int)(desired)), 1) : 0)

#include LOG_SOURCE
#include SPINLOCK_SOURCE

#include <stdio.h>
#include <stdlib.h>

// The host pthread.h cannot be included next to the Vali libc headers, as both
// define struct timespec. Declare the calls the test needs. A pointer-sized
// handle matches pthread_t on 64 bit Linux and macOS hosts.
typedef void* HostThread_t;
extern int pthread_create(HostThread_t* thread, const void* attributes,
                          void* (*entry)(void*), void* argument);
extern int pthread_join(HostThread_t thread, void** result);
extern int sched_yield(void);

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

#define SERIAL_CAPTURE_SIZE (4 * 1024 * 1024)
#define READ_BUFFER_SIZE    (256 * 1024)

#define STRESS_THREADS  4
#define STRESS_MESSAGES 2000

#define SERIAL_LINES_MAX (SERIAL_CAPTURE_SIZE / 16)

// The threads of the test have the core IDs 1 to CORE_COUNT - 1. The main thread is
// CORE_MAIN. ID 0 is not used, as it is the value of OutputCore after a reset.
#define CORE_MAIN  1
#define CORE_A     2
#define CORE_B     3
#define CORE_C     4
#define CORE_COUNT 8

#define CHANGES_MAX 8

// The places where a gate can stop a CPU.
enum __GatePoint {
    GATE_NONE,
    GATE_PRINT,           // in the first character it prints
    GATE_BEFORE_EXCHANGE, // before it tries to change OutputState to Value
    GATE_AFTER_CHANGE     // after it has changed OutputState to Value
};

enum __GateState {
    GATE_CLOSED,  // the CPU has not got there yet, and stops when it does
    GATE_REACHED, // the CPU stands at the gate
    GATE_OPEN     // the CPU may go on
};

/**
 * What the test knows about one CPU. Its own thread writes all of it except the
 * gate. The test reads Changes and ChangeCount after the thread has ended.
 */
struct __TestCore {
    // The gate of this CPU. Point and Value are set before the thread starts.
    enum __GatePoint Point;
    int              Value;
    _Atomic(int)     Gate;

    // The values this CPU gave OutputState, in order.
    int              Changes[CHANGES_MAX];
    int              ChangeCount;

    // How often it read OutputState while another CPU printed, which only a
    // waiting CPU does, and how often it answered memory syncs.
    _Atomic(int)     WaitReads;
    _Atomic(int)     Syncs;

    // Reads of OutputState that began after the panic.
    int              ReadsAfterPanic;

    const char*      Message;
    _Atomic(int)     Done;
};

static BootTerminal_t       g_terminal;
static char                 g_serial[SERIAL_CAPTURE_SIZE];
static size_t               g_serialLength;
static _Atomic(int)         g_serialWriters;
static int                  g_failAllocation;
static tick_t               g_now;
static _Thread_local irqstate_t g_interruptDepth;
static _Thread_local uuid_t     g_threadId = 7;
static _Thread_local uuid_t     g_coreId = CORE_MAIN;
static uint8_t              g_readBuffer[READ_BUFFER_SIZE];

static struct __TestCore    g_cores[CORE_COUNT];
static _Atomic(int)         g_panicBegun;

// Set while no thread may wait for the ring lock, as it is never released.
static int                  g_lockIsStuck;

// The CPU that printed each line.
static uint8_t              g_lineCores[SERIAL_LINES_MAX];
static size_t               g_lineCount;

// Whether this CPU is inside ArchConsoleSerialPutChar, and the message that is logged
// from there, once.
static _Thread_local int    g_isInSerial;
static const char*          g_nestedMessage;

void
_assert_panic(
    _In_ const char* message)
{
    printf("%s\n", message);
    fflush(NULL);
    abort();
}

// The plain operations for the test itself. They pass no gate and record nothing.
static int
__Load(
    _In_ _Atomic(int)* object)
{
    return __c11_atomic_load(object, __ATOMIC_SEQ_CST);
}

static void
__Store(
    _In_ _Atomic(int)* object,
    _In_ int           value)
{
    __c11_atomic_store(object, value, __ATOMIC_SEQ_CST);
}

static int
__OutputState(void)
{
    return (int)__c11_atomic_load(&g_kernelLog.OutputState, __ATOMIC_SEQ_CST);
}

static int
__IsNormalMode(void)
{
    return __c11_atomic_load(&g_kernelLog.Mode, __ATOMIC_SEQ_CST) == __LOG_MODE_NORMAL;
}

static void
__PassGate(
    _In_ enum __GatePoint point,
    _In_ int              value)
{
    struct __TestCore* core = &g_cores[g_coreId];

    if (core->Point != point || core->Value != value || __Load(&core->Gate) != GATE_CLOSED) {
        return;
    }
    __Store(&core->Gate, GATE_REACHED);
    while (__Load(&core->Gate) != GATE_OPEN) {
        sched_yield();
    }
}

static void
__BeforeLoad(
    _In_ const volatile void* object)
{
    struct __TestCore* core = &g_cores[g_coreId];

    if (object != &g_kernelLog.OutputState) {
        return;
    }

    // Only a CPU that waits reads the state in a loop, and it would wait for
    // itself when it does so from the code that prints.
    CHECK(!g_isInSerial);
    if (__Load(&g_panicBegun)) {
        // One read can happen before the CPU sees that the mode has changed.
        CHECK(++core->ReadsAfterPanic <= 1);
    }
    if (__IsNormalMode()) {
        CHECK(g_interruptDepth > 0);
    }

    // A CPU that prints reads the state as well, after each record.
    if (core->ChangeCount != 0 && core->Changes[core->ChangeCount - 1] == __LOG_OUTPUT_WAITED_FOR) {
        atomic_fetch_add(&core->WaitReads, 1);
    }
}

static void
__BeforeExchange(
    _In_ const volatile void* object,
    _In_ int                  desired)
{
    if (object == &g_kernelLog.OutputState) {
        __PassGate(GATE_BEFORE_EXCHANGE, desired);
    }
}

static void
__AfterChange(
    _In_ const volatile void* object,
    _In_ int                  desired)
{
    struct __TestCore* core = &g_cores[g_coreId];

    if (object != &g_kernelLog.OutputState) {
        return;
    }

    // From the first change to the last one no interrupt may come. LogInitialize
    // sets the state as well, when no other CPU runs.
    CHECK(g_interruptDepth > 0 || desired == __LOG_OUTPUT_IDLE);
    if (g_interruptDepth > 0) {
        // The last entry stays the newest change in the test with many messages.
        if (core->ChangeCount == CHANGES_MAX) {
            core->ChangeCount--;
        }
        core->Changes[core->ChangeCount++] = desired;
    }
    __PassGate(GATE_AFTER_CHANGE, desired);
}

BootTerminal_t*
ArchConsoleGetTerminal(void)
{
    return &g_terminal;
}

void
ArchConsoleSerialPutChar(
        _In_ int character)
{
    // Outside panic mode the printing CPU runs with interrupts disabled, so it
    // cannot be moved off the CPU while the other CPUs wait on its output.
    const char* message = g_nestedMessage;

    CHECK(g_interruptDepth > 0 || !__IsNormalMode());

    g_isInSerial = 1;
    __PassGate(GATE_PRINT, 0);
    if (message != NULL) {
        g_nestedMessage = NULL;
        LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "%s", message);
    }

    // Two CPUs printing at once would mix their lines together.
    CHECK(atomic_fetch_add(&g_serialWriters, 1) == 0);
    CHECK(g_serialLength + 1 < sizeof(g_serial));
    g_serial[g_serialLength++] = (char)character;
    g_serial[g_serialLength]   = '\0';
    if (character == '\n') {
        CHECK(g_lineCount < SERIAL_LINES_MAX);
        g_lineCores[g_lineCount++] = (uint8_t)g_coreId;
    }
    atomic_fetch_sub(&g_serialWriters, 1);
    g_isInSerial = 0;
}

oserr_t
ArchConsoleSerialInitialize(void)
{
    return OS_EOK;
}

void
SystemTimerGetTimestamp(
        _Out_ tick_t* timestampOut)
{
    *timestampOut = g_now;
}

uuid_t
ArchProcessorCoreId(void)
{
    return g_coreId;
}

uuid_t
ThreadCurrentHandle(void)
{
    return g_threadId;
}

void*
kmalloc(
    _In_ size_t size)
{
    if (g_failAllocation) {
        return NULL;
    }
    return malloc(size);
}

void
kfree(
    _In_ void* memory)
{
    free(memory);
}

void
MemorySpaceSyncProcessPending(void)
{
    // SpinlockAcquire calls this while it waits for a lock.
    CHECK(!g_lockIsStuck);
    atomic_fetch_add(&g_cores[g_coreId].Syncs, 1);
}

irqstate_t
ArchIrqStateDisable(void)
{
    return g_interruptDepth++;
}

irqstate_t
ArchIrqStateRestore(
    _In_ irqstate_t state)
{
    g_interruptDepth = state;
    return state;
}

static void
__ResetTest(
    _In_ unsigned int outputs)
{
    memset(&g_terminal, 0, sizeof(g_terminal));
    g_terminal.AvailableOutputs = outputs;
    memset(&g_kernelLog, 0, sizeof(g_kernelLog));
    g_serialLength   = 0;
    g_serial[0]      = '\0';
    g_failAllocation = 0;
    g_now            = 5 * NSEC_PER_MSEC;
    g_lineCount      = 0;
    g_nestedMessage  = NULL;
    memset(&g_cores[0], 0, sizeof(g_cores));
    __Store(&g_panicBegun, 0);
    LogInitialize();
}

static int
__Contains(
    _In_ const char* capture,
    _In_ size_t      length,
    _In_ const char* text)
{
    size_t textLength = strlen(text);

    for (size_t i = 0; i + textLength <= length; i++) {
        if (memcmp(&capture[i], text, textLength) == 0) {
            return 1;
        }
    }
    return 0;
}

static int
__SerialContains(
    _In_ const char* text)
{
    return __Contains(&g_serial[0], g_serialLength, text);
}

static size_t
__CountLines(
    _In_ const char* capture,
    _In_ size_t      length)
{
    size_t lines = 0;

    for (size_t i = 0; i < length; i++) {
        lines += capture[i] == '\n';
    }
    return lines;
}

/**
 * Reads every message from the given sequence on, in calls of chunkSize bytes,
 * and checks that the sequence numbers follow each other and that each text
 * reads "message <sequence>". Returns the number of messages read.
 */
static uint64_t
__ReadAndCheckAll(
    _In_  uint64_t  sequence,
    _In_  size_t    chunkSize,
    _Out_ uint64_t* droppedOut,
    _Out_ uint64_t* firstSequenceOut)
{
    OSKernelLogReadResult_t result;
    uint64_t                count    = 0;
    uint64_t                expected = 0;
    char                    text[OSKERNELLOG_MESSAGE_MAX + 1];
    char                    wanted[64];

    *droppedOut = 0;
    for (;;) {
        size_t offset = 0;

        CHECK(LogRead(sequence, &g_readBuffer[0], chunkSize, &result) == OS_EOK);
        if (count == 0) {
            *droppedOut       = result.Dropped;
            *firstSequenceOut = sequence + result.Dropped;
            expected          = *firstSequenceOut;
        } else {
            CHECK(result.Dropped == 0);
        }
        if (result.BytesRead == 0) {
            CHECK(result.NextSequence == sequence);
            break;
        }

        while (offset < result.BytesRead) {
            OSKernelLogRecord_t* record = (OSKernelLogRecord_t*)&g_readBuffer[offset];
            CHECK(record->Size % 8 == 0);
            CHECK(record->Size >= sizeof(OSKernelLogRecord_t) + record->Length);
            CHECK(record->Size < sizeof(OSKernelLogRecord_t) + record->Length + 8);
            CHECK(record->Sequence == expected);
            memcpy(&text[0], (char*)record + sizeof(OSKernelLogRecord_t), record->Length);
            text[record->Length] = '\0';
            snprintf(&wanted[0], sizeof(wanted), "message %llu", (unsigned long long)record->Sequence);
            CHECK(strcmp(&text[0], &wanted[0]) == 0);
            offset += record->Size;
            expected++;
            count++;
        }
        CHECK(offset == result.BytesRead);
        CHECK(result.NextSequence == expected);
        sequence = result.NextSequence;
    }
    return count;
}

static void
__LogNumberedMessages(
    _In_ uint64_t first,
    _In_ uint64_t count)
{
    for (uint64_t i = first; i < first + count; i++) {
        LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "message %llu", (unsigned long long)i);
    }
}

static void
__TestPrintFormat(void)
{
    __ResetTest(VIDEO_UART);
    LogAppendMessage(OSSYSLOGLEVEL_WARNING, "hello %d", 42);
    CHECK(strncmp(&g_serial[0], "000000005 [warn-1-7] hello 42\n", g_serialLength) == 0);
    CHECK(g_serialLength == strlen("000000005 [warn-1-7] hello 42\n"));

    // Levels outside the enum must not index past the name table.
    LogAppendMessage((enum OSSysLogLevel)9, "odd level");
    CHECK(__SerialContains("[unknown-1-7] odd level\n"));
    CHECK(g_interruptDepth == 0);
}

static void
__TestHeldUntilOutputExists(void)
{
    // No serial port yet: messages wait in the buffer.
    __ResetTest(0);
    __LogNumberedMessages(0, 3);
    CHECK(g_serialLength == 0);

    // The SPCR path sets up the UART later and flushes the log.
    g_terminal.AvailableOutputs = VIDEO_UART;
    LogFlush();
    CHECK(__CountLines(&g_serial[0], g_serialLength) == 3);
    CHECK(strstr(&g_serial[0], "message 0\n") < strstr(&g_serial[0], "message 2\n"));

    // Printed once only.
    LogFlush();
    CHECK(__CountLines(&g_serial[0], g_serialLength) == 3);
}

static void
__TestTruncation(void)
{
    OSKernelLogReadResult_t result;
    OSKernelLogRecord_t*    record;
    char                    longText[400];

    __ResetTest(VIDEO_UART);
    memset(&longText[0], 'x', sizeof(longText) - 1);
    longText[sizeof(longText) - 1] = '\0';
    LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "%s", &longText[0]);

    CHECK(LogRead(0, &g_readBuffer[0], sizeof(g_readBuffer), &result) == OS_EOK);
    record = (OSKernelLogRecord_t*)&g_readBuffer[0];
    CHECK(record->Length == OSKERNELLOG_MESSAGE_MAX);
    CHECK(record->Size == OSKERNELLOG_RECORD_MAX);
    CHECK(__CountLines(&g_serial[0], g_serialLength) == 1);
}

static void
__TestReadArguments(void)
{
    OSKernelLogReadResult_t result;

    __ResetTest(VIDEO_UART);
    __LogNumberedMessages(0, 2);

    CHECK(LogRead(0, NULL, 64, &result) == OS_EINVALPARAMS);
    CHECK(LogRead(0, &g_readBuffer[0], 64, NULL) == OS_EINVALPARAMS);
    CHECK(LogRead(3, &g_readBuffer[0], sizeof(g_readBuffer), &result) == OS_EINVALPARAMS);

    // Nothing new to read is not an error.
    CHECK(LogRead(2, &g_readBuffer[0], sizeof(g_readBuffer), &result) == OS_EOK);
    CHECK(result.BytesRead == 0);
    CHECK(result.NextSequence == 2);

    // A buffer too small for the next record.
    CHECK(LogRead(0, &g_readBuffer[0], sizeof(OSKernelLogRecord_t), &result) == OS_EBUFFER);
    CHECK(result.BytesRead == 0);
    CHECK(result.NextSequence == 0);
    CHECK(g_interruptDepth == 0);
}

static void
__TestReadSerialFlag(void)
{
    OSKernelLogReadResult_t result;

    // A log that prints to the serial port says so on every read, so the
    // syslog service does not print the same lines on a port a second time.
    __ResetTest(VIDEO_UART);
    __LogNumberedMessages(0, 1);
    memset(&result, 0xFF, sizeof(result));
    CHECK(LogRead(0, &g_readBuffer[0], sizeof(g_readBuffer), &result) == OS_EOK);
    CHECK(result.Flags == OSKERNELLOG_READ_SERIAL_CONSOLE);

    // Without a serial port the flag is clear, also on a read that finds
    // nothing new and on a read whose buffer is too small.
    __ResetTest(0);
    __LogNumberedMessages(0, 1);
    memset(&result, 0xFF, sizeof(result));
    CHECK(LogRead(0, &g_readBuffer[0], sizeof(g_readBuffer), &result) == OS_EOK);
    CHECK(result.Flags == 0);
    memset(&result, 0xFF, sizeof(result));
    CHECK(LogRead(1, &g_readBuffer[0], sizeof(g_readBuffer), &result) == OS_EOK);
    CHECK(result.Flags == 0);
    memset(&result, 0xFF, sizeof(result));
    CHECK(LogRead(0, &g_readBuffer[0], sizeof(OSKernelLogRecord_t), &result) == OS_EBUFFER);
    CHECK(result.Flags == 0);
}

static void
__TestWrapAndDrop(void)
{
    uint64_t dropped;
    uint64_t first;
    uint64_t count;

    // Many more messages than the boot buffer holds. Records must never cross
    // the end of the buffer (ASan catches that), and the oldest are dropped.
    __ResetTest(VIDEO_UART);
    __LogNumberedMessages(0, 3000);
    CHECK(__CountLines(&g_serial[0], g_serialLength) == 3000);

    count = __ReadAndCheckAll(0, sizeof(g_readBuffer), &dropped, &first);
    CHECK(dropped > 0);
    CHECK(first == dropped);
    CHECK(first + count == 3000);
    CHECK(g_kernelLog.TailSequence == first);

    // Reading in small pieces gives the same result.
    count = __ReadAndCheckAll(0, OSKERNELLOG_RECORD_MAX, &dropped, &first);
    CHECK(first + count == 3000);

    // Continuing from a sequence number that is still in the log.
    count = __ReadAndCheckAll(2990, 100, &dropped, &first);
    CHECK(dropped == 0);
    CHECK(first == 2990);
    CHECK(count == 10);
}

static void
__TestOutputDropped(void)
{
    char wanted[96];

    // Messages are dropped before the serial port exists. The first printed
    // line must say how many, and the rest must be the newest messages in order.
    __ResetTest(0);
    __LogNumberedMessages(0, 3000);
    g_terminal.AvailableOutputs = VIDEO_UART;
    LogFlush();

    snprintf(&wanted[0], sizeof(wanted),
             "[log] %llu messages were dropped before they were printed\n",
             (unsigned long long)g_kernelLog.TailSequence);
    CHECK(strncmp(&g_serial[0], &wanted[0], strlen(&wanted[0])) == 0);
    CHECK(__CountLines(&g_serial[0], g_serialLength) == 1 + (3000 - g_kernelLog.TailSequence));
    CHECK(__SerialContains("] message 2999\n"));
}

static void
__TestUpgrade(void)
{
    uint64_t dropped;
    uint64_t first;
    uint64_t count;
    uint64_t bootTail;

    // Wrapped boot buffer, nothing printed yet. After the move every message
    // keeps its sequence number and is printed exactly once.
    __ResetTest(0);
    __LogNumberedMessages(0, 500);
    bootTail = g_kernelLog.TailSequence;
    CHECK(bootTail > 0);

    LogInitializeFull();
    CHECK(g_kernelLog.Capacity == LOG_FULL_BUFFER_SIZE);
    CHECK(g_kernelLog.TailSequence == bootTail);
    CHECK(g_kernelLog.HeadSequence == 500);
    count = __ReadAndCheckAll(0, sizeof(g_readBuffer), &dropped, &first);
    CHECK(first == bootTail);
    CHECK(first + count == 500);

    __LogNumberedMessages(500, 100);
    g_terminal.AvailableOutputs = VIDEO_UART;
    LogFlush();
    CHECK(__CountLines(&g_serial[0], g_serialLength) == 1 + (600 - bootTail));
    CHECK(__SerialContains("] message 599\n"));
    free(g_kernelLog.Data);

    // Everything printed before the move: nothing is printed twice after it.
    __ResetTest(VIDEO_UART);
    __LogNumberedMessages(0, 10);
    LogInitializeFull();
    __LogNumberedMessages(10, 1);
    CHECK(__CountLines(&g_serial[0], g_serialLength) == 11);
    count = __ReadAndCheckAll(0, sizeof(g_readBuffer), &dropped, &first);
    CHECK(first == 0 && count == 11);
    free(g_kernelLog.Data);

    // Part printed before the move: printing continues where it stopped.
    __ResetTest(VIDEO_UART);
    __LogNumberedMessages(0, 4);
    g_terminal.AvailableOutputs = 0;
    __LogNumberedMessages(4, 4);
    LogInitializeFull();
    g_terminal.AvailableOutputs = VIDEO_UART;
    LogFlush();
    CHECK(__CountLines(&g_serial[0], g_serialLength) == 8);
    CHECK(__SerialContains("] message 7\n"));
    free(g_kernelLog.Data);

    // A failed allocation keeps the boot buffer and says so.
    __ResetTest(VIDEO_UART);
    g_failAllocation = 1;
    LogInitializeFull();
    CHECK(g_kernelLog.Capacity == LOG_BOOT_BUFFER_SIZE);
    CHECK(__SerialContains("LogInitializeFull failed to allocate"));
}

/**
 * Sets the gate at which the CPU stops. The thread must not run yet.
 */
static void
__SetGate(
    _In_ uuid_t           core,
    _In_ enum __GatePoint point,
    _In_ int              value)
{
    g_cores[core].Point = point;
    g_cores[core].Value = value;
}

static void*
__LogOnCore(
    _In_ void* context)
{
    g_coreId   = (uuid_t)(uintptr_t)context;
    g_threadId = g_coreId;
    LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "%s", g_cores[g_coreId].Message);
    CHECK(g_interruptDepth == 0);
    __Store(&g_cores[g_coreId].Done, 1);
    return NULL;
}

// Logs one message on a CPU of its own.
static HostThread_t
__StartCore(
    _In_ uuid_t      core,
    _In_ const char* message)
{
    HostThread_t thread;

    g_cores[core].Message = message;
    CHECK(pthread_create(&thread, NULL, __LogOnCore, (void*)(uintptr_t)core) == 0);
    return thread;
}

// Waits until the CPU stands at its gate. Its call must not return before that.
static void
__WaitForGate(
    _In_ uuid_t core)
{
    while (__Load(&g_cores[core].Gate) != GATE_REACHED) {
        CHECK(!__Load(&g_cores[core].Done));
        sched_yield();
    }
}

static void
__OpenGate(
    _In_ uuid_t core)
{
    __Store(&g_cores[core].Gate, GATE_OPEN);
}

// Waits until the CPU has gone through its wait loop at least twice. Its call must
// not return before that.
static void
__WaitUntilWaiting(
    _In_ uuid_t core)
{
    while (__Load(&g_cores[core].WaitReads) < 3) {
        CHECK(!__Load(&g_cores[core].Done));
        sched_yield();
    }
}

// Waits until the call of the CPU has returned. The CPU must not wait for another
// one on its way there.
static void
__WaitUntilDone(
    _In_ uuid_t core)
{
    while (!__Load(&g_cores[core].Done)) {
        CHECK(__Load(&g_cores[core].WaitReads) == 0);
        sched_yield();
    }
}

static void
__JoinCore(
    _In_ HostThread_t thread)
{
    CHECK(pthread_join(thread, NULL) == 0);
}

// Checks the values the CPU gave OutputState, in order. The CPU must have ended.
static void
__CheckChanges(
    _In_ uuid_t     core,
    _In_ const int* expected,
    _In_ int        count)
{
    CHECK(g_cores[core].ChangeCount == count);
    for (int i = 0; i < count; i++) {
        CHECK(g_cores[core].Changes[i] == expected[i]);
    }
}
#define CHECK_CHANGES(core, ...) \
    __CheckChanges((core), (const int[]){ __VA_ARGS__ }, \
                   (int)(sizeof((const int[]){ __VA_ARGS__ }) / sizeof(int)))

// Checks one printed line: its text, its CPU, and that it was printed once.
static void
__CheckLine(
    _In_ size_t      index,
    _In_ uuid_t      core,
    _In_ const char* text)
{
    const char* line = &g_serial[0];
    char        wanted[64];

    snprintf(&wanted[0], sizeof(wanted), "] %s\n", text);
    CHECK(index < g_lineCount);
    for (size_t i = 0; i < index; i++) {
        CHECK(strstr(line, &wanted[0]) != line);
        line = strchr(line, '\n') + 1;
    }
    CHECK(strstr(line, &wanted[0]) != NULL);
    CHECK(strchr(line, '\n') == strstr(line, &wanted[0]) + strlen(&wanted[0]) - 1);
    CHECK(strstr(&g_serial[0], &wanted[0]) == strstr(line, &wanted[0]));
    CHECK(strstr(strchr(line, '\n') + 1, &wanted[0]) == NULL);
    CHECK(g_lineCores[index] == core);
}

static void
__CheckEverythingIsPrinted(
    _In_ size_t lines)
{
    CHECK(g_lineCount == lines);
    CHECK(g_kernelLog.OutputSequence == g_kernelLog.HeadSequence);
    CHECK(__OutputState() == __LOG_OUTPUT_IDLE);
}

static void
__TestHandover(void)
{
    HostThread_t a;
    HostThread_t b;
    HostThread_t c;

    // Three messages wait for the port, and A stops in the first one.
    __ResetTest(0);
    __LogNumberedMessages(0, 3);
    g_terminal.AvailableOutputs = VIDEO_UART;
    __SetGate(CORE_A, GATE_PRINT, 0);
    a = __StartCore(CORE_A, "from a");
    __WaitForGate(CORE_A);

    // B waits, and has printed nothing. It looks for a memory sync in every turn of
    // its wait loop. At its third read of the state it has finished two turns.
    b = __StartCore(CORE_B, "from b");
    __WaitUntilWaiting(CORE_B);
    CHECK(__OutputState() == __LOG_OUTPUT_WAITED_FOR);
    CHECK(g_serialLength == 0);
    CHECK(__Load(&g_cores[CORE_B].Syncs) >= 2);

    // C does not wait, and leaves its message to B.
    c = __StartCore(CORE_C, "from c");
    __WaitUntilDone(CORE_C);
    CHECK(__OutputState() == __LOG_OUTPUT_WAITED_FOR);
    CHECK(g_serialLength == 0);

    // A prints nothing after its first record. B prints the rest.
    __OpenGate(CORE_A);
    __JoinCore(a);
    __JoinCore(b);
    __JoinCore(c);
    __CheckEverythingIsPrinted(6);
    __CheckLine(0, CORE_A, "message 0");
    __CheckLine(1, CORE_B, "message 1");
    __CheckLine(2, CORE_B, "message 2");
    __CheckLine(3, CORE_B, "from a");
    __CheckLine(4, CORE_B, "from b");
    __CheckLine(5, CORE_B, "from c");
    CHECK_CHANGES(CORE_A, __LOG_OUTPUT_PRINTING, __LOG_OUTPUT_HANDED_OVER);
    CHECK_CHANGES(CORE_B, __LOG_OUTPUT_WAITED_FOR, __LOG_OUTPUT_PRINTING, __LOG_OUTPUT_IDLE);
    CHECK(g_cores[CORE_C].ChangeCount == 0);

    // The next message finds nobody printing.
    LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "from main");
    __CheckEverythingIsPrinted(7);
    __CheckLine(6, CORE_MAIN, "from main");
}

static void
__TestMessageBeforePrintingEnds(void)
{
    HostThread_t a;
    HostThread_t b;

    // A found nothing more to print, but the state is still PRINTING. B adds a
    // message now, waits, and prints it.
    __ResetTest(VIDEO_UART);
    __SetGate(CORE_A, GATE_BEFORE_EXCHANGE, __LOG_OUTPUT_IDLE);
    a = __StartCore(CORE_A, "from a");
    __WaitForGate(CORE_A);
    b = __StartCore(CORE_B, "from b");
    __WaitUntilWaiting(CORE_B);
    __OpenGate(CORE_A);
    __JoinCore(a);
    __JoinCore(b);
    __CheckEverythingIsPrinted(2);
    __CheckLine(0, CORE_A, "from a");
    __CheckLine(1, CORE_B, "from b");
    CHECK_CHANGES(CORE_A, __LOG_OUTPUT_PRINTING, __LOG_OUTPUT_HANDED_OVER);
    CHECK_CHANGES(CORE_B, __LOG_OUTPUT_WAITED_FOR, __LOG_OUTPUT_PRINTING, __LOG_OUTPUT_IDLE);
}

static void
__TestMessageAfterPrintingEnded(void)
{
    HostThread_t a;
    HostThread_t b;

    // A has set the state to IDLE and has not returned yet. B does not wait for it.
    __ResetTest(VIDEO_UART);
    __SetGate(CORE_A, GATE_AFTER_CHANGE, __LOG_OUTPUT_IDLE);
    a = __StartCore(CORE_A, "from a");
    __WaitForGate(CORE_A);
    CHECK(__OutputState() == __LOG_OUTPUT_IDLE);
    b = __StartCore(CORE_B, "from b");
    __WaitUntilDone(CORE_B);
    __CheckEverythingIsPrinted(2);
    __OpenGate(CORE_A);
    __JoinCore(a);
    __JoinCore(b);
    __CheckEverythingIsPrinted(2);
    __CheckLine(0, CORE_A, "from a");
    __CheckLine(1, CORE_B, "from b");
    CHECK_CHANGES(CORE_A, __LOG_OUTPUT_PRINTING, __LOG_OUTPUT_IDLE);
    CHECK_CHANGES(CORE_B, __LOG_OUTPUT_PRINTING, __LOG_OUTPUT_IDLE);
}

static void
__TestPrintingEndsBeforeWait(void)
{
    HostThread_t a;
    HostThread_t b;

    // B has seen that A prints, and A stops printing before B says that it waits.
    // Nobody would hand the printing over to B, so B must print by itself.
    __ResetTest(VIDEO_UART);
    __SetGate(CORE_A, GATE_BEFORE_EXCHANGE, __LOG_OUTPUT_IDLE);
    __SetGate(CORE_B, GATE_BEFORE_EXCHANGE, __LOG_OUTPUT_WAITED_FOR);
    a = __StartCore(CORE_A, "from a");
    __WaitForGate(CORE_A);
    b = __StartCore(CORE_B, "from b");
    __WaitForGate(CORE_B);
    __OpenGate(CORE_A);
    __JoinCore(a);
    CHECK(__OutputState() == __LOG_OUTPUT_IDLE);
    CHECK(g_lineCount == 1);
    __OpenGate(CORE_B);
    __JoinCore(b);
    __CheckEverythingIsPrinted(2);
    __CheckLine(1, CORE_B, "from b");
    CHECK_CHANGES(CORE_B, __LOG_OUTPUT_PRINTING, __LOG_OUTPUT_IDLE);
}

static void
__TestTwoCpusWantToWait(void)
{
    HostThread_t a;
    HostThread_t b;
    HostThread_t c;

    // B and C have both seen that A prints. C says first that it waits, so B leaves
    // its message to C.
    __ResetTest(VIDEO_UART);
    __SetGate(CORE_A, GATE_PRINT, 0);
    __SetGate(CORE_B, GATE_BEFORE_EXCHANGE, __LOG_OUTPUT_WAITED_FOR);
    a = __StartCore(CORE_A, "from a");
    __WaitForGate(CORE_A);
    b = __StartCore(CORE_B, "from b");
    __WaitForGate(CORE_B);
    c = __StartCore(CORE_C, "from c");
    __WaitUntilWaiting(CORE_C);
    __OpenGate(CORE_B);
    __WaitUntilDone(CORE_B);
    CHECK(g_cores[CORE_B].ChangeCount == 0);
    CHECK(__OutputState() == __LOG_OUTPUT_WAITED_FOR);
    CHECK(g_serialLength == 0);
    __OpenGate(CORE_A);
    __JoinCore(a);
    __JoinCore(b);
    __JoinCore(c);
    __CheckEverythingIsPrinted(3);
    __CheckLine(0, CORE_A, "from a");
    __CheckLine(1, CORE_C, "from b");
    __CheckLine(2, CORE_C, "from c");
}

static void
__TestPrintingCodeLogs(void)
{
    HostThread_t a;
    HostThread_t b;

    // The code that prints logs a message. It does not wait for its own CPU, and
    // the message comes out after the record that is being printed.
    __ResetTest(VIDEO_UART);
    g_nestedMessage = "nested";
    LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "outer");
    __CheckEverythingIsPrinted(2);
    __CheckLine(0, CORE_MAIN, "outer");
    __CheckLine(1, CORE_MAIN, "nested");

    // The same on a CPU that took the printing over.
    __ResetTest(VIDEO_UART);
    __SetGate(CORE_A, GATE_BEFORE_EXCHANGE, __LOG_OUTPUT_IDLE);
    a = __StartCore(CORE_A, "from a");
    __WaitForGate(CORE_A);
    b = __StartCore(CORE_B, "from b");
    __WaitUntilWaiting(CORE_B);
    g_nestedMessage = "nested";
    __OpenGate(CORE_A);
    __JoinCore(a);
    __JoinCore(b);
    __CheckEverythingIsPrinted(3);
    __CheckLine(1, CORE_B, "from b");
    __CheckLine(2, CORE_B, "nested");
}

static void
__TestPanicWhileWaiting(void)
{
    HostThread_t a;
    HostThread_t b;

    // A stops inside a record for good, as a CPU does that is halted. B waits for it.
    __ResetTest(VIDEO_UART);
    __SetGate(CORE_A, GATE_PRINT, 0);
    a = __StartCore(CORE_A, "from a");
    __WaitForGate(CORE_A);
    b = __StartCore(CORE_B, "from b");
    __WaitUntilWaiting(CORE_B);

    // The panic code prints what is left, and B gives up. __BeforeLoad ends the
    // test when B waits on.
    LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "from main");
    CHECK(g_serialLength == 0);
    LogEnterPanicMode();
    __Store(&g_panicBegun, 1);
    CHECK(g_lineCount == 2);
    __CheckLine(0, CORE_MAIN, "from b");
    __CheckLine(1, CORE_MAIN, "from main");
    __JoinCore(b);
    CHECK_CHANGES(CORE_B, __LOG_OUTPUT_WAITED_FOR);

    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "during panic");
    CHECK(g_lineCount == 3);
    __CheckLine(2, CORE_MAIN, "during panic");

    // End the thread of A, which prints its record after all.
    __Store(&g_panicBegun, 0);
    __OpenGate(CORE_A);
    __JoinCore(a);
    CHECK(g_lineCount == 4);
}

static void
__TestPanicMode(void)
{
    // The ring lock is held by a CPU that will never release it. Messages are
    // still printed, without waiting forever.
    __ResetTest(VIDEO_UART);
    SpinlockAcquireIrq(&g_kernelLog.SyncObject);
    g_lockIsStuck = 1;
    LogEnterPanicMode();
    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "lock is stuck");
    CHECK(__SerialContains("[error-1-7] lock is stuck\n"));
    g_lockIsStuck = 0;
    SpinlockReleaseIrq(&g_kernelLog.SyncObject);
    CHECK(g_interruptDepth == 0);

}

static void
__TestTryAcquire(void)
{
    Spinlock_t lock;

    SpinlockConstruct(&lock);
    CHECK(SpinlockTryAcquireIrq(&lock) == OS_EOK);
    CHECK(g_interruptDepth == 1);
    CHECK(SpinlockTryAcquireIrq(&lock) == OS_EBUSY);
    CHECK(g_interruptDepth == 1);
    SpinlockReleaseIrq(&lock);
    CHECK(g_interruptDepth == 0);

    // A waiter in line also makes the lock busy.
    atomic_store(&lock.Next, 2);
    atomic_store(&lock.Current, 1);
    CHECK(SpinlockTryAcquireIrq(&lock) == OS_EBUSY);
    CHECK(g_interruptDepth == 0);
}

static void*
__StressThread(
    _In_ void* context)
{
    g_threadId = (uuid_t)(uintptr_t)context;
    g_coreId   = g_threadId + CORE_A;
    for (int i = 0; i < STRESS_MESSAGES; i++) {
        LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "stress %u %d", g_threadId, i);
    }
    return NULL;
}

static void
__TestManyCpus(void)
{
    HostThread_t threads[STRESS_THREADS];
    int       lastSeen[STRESS_THREADS];
    uint64_t  dropped = 0;
    size_t    lines   = 0;
    char*     line;

    // Several CPUs log at once. Only one may print at a time (the serial stub
    // checks that), each CPU's messages must come out in order, and every
    // message is either printed or counted as dropped.
    __ResetTest(VIDEO_UART);
    for (int i = 0; i < STRESS_THREADS; i++) {
        lastSeen[i] = -1;
        CHECK(pthread_create(&threads[i], NULL, __StressThread, (void*)(uintptr_t)i) == 0);
    }
    for (int i = 0; i < STRESS_THREADS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    line = &g_serial[0];
    while (*line) {
        char*              end = strchr(line, '\n');
        unsigned int       thread;
        int                number;
        unsigned long long count;

        CHECK(end != NULL);
        if (sscanf(line, "[log] %llu messages were dropped", &count) == 1) {
            dropped += count;
        } else {
            CHECK(sscanf(strstr(line, "] ") + 2, "stress %u %d", &thread, &number) == 2);
            CHECK(thread < STRESS_THREADS);
            CHECK(number > lastSeen[thread]);
            lastSeen[thread] = number;
            lines++;
        }
        line = end + 1;
    }
    CHECK(lines + dropped == STRESS_THREADS * STRESS_MESSAGES);
    __CheckEverythingIsPrinted(g_lineCount);
}

int
main(void)
{
    __TestPrintFormat();
    __TestHeldUntilOutputExists();
    __TestTruncation();
    __TestReadArguments();
    __TestReadSerialFlag();
    __TestWrapAndDrop();
    __TestOutputDropped();
    __TestUpgrade();
    __TestHandover();
    __TestMessageBeforePrintingEnds();
    __TestMessageAfterPrintingEnded();
    __TestPrintingEndsBeforeWait();
    __TestTwoCpusWantToWait();
    __TestPrintingCodeLogs();
    __TestPanicWhileWaiting();
    __TestPanicMode();
    __TestTryAcquire();
    __TestManyCpus();
    printf("kernel log tests passed\n");
    return 0;
}
