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
 * Interrupt state is modelled as a nesting depth per thread. InterruptDisable
 * returns the depth before the call, and InterruptRestoreState sets it back.
 * A depth of 0 means interrupts are enabled.
 *
 * The serial port stub fails the test if the kernel writes it while a driver
 * has it (OSLOGCONSOLE_DRIVER). SerialPortRelease and SerialPortResume count
 * their calls and return a status set by the test. ArchThreadYield moves the
 * clock forward, so a wait with a time limit ends.
 */

#ifndef LOG_SOURCE
#define LOG_SOURCE "../kernel/output/log.c"
#endif
#ifndef SPINLOCK_SOURCE
#define SPINLOCK_SOURCE "../kernel/sync/spinlock.c"
#endif

#include LOG_SOURCE
#include SPINLOCK_SOURCE

#include <stdio.h>
#include <stdlib.h>

// The host pthread.h cannot be included next to the Vali libc headers, as both
// define struct timespec. Declare the two calls the test needs. A pointer-sized
// handle matches pthread_t on 64 bit Linux and macOS hosts.
typedef void* HostThread_t;
extern int pthread_create(HostThread_t* thread, const void* attributes,
                          void* (*entry)(void*), void* argument);
extern int pthread_join(HostThread_t thread, void** result);

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

#define SERIAL_CAPTURE_SIZE (4 * 1024 * 1024)
#define READ_BUFFER_SIZE    (256 * 1024)

#define STRESS_THREADS  4
#define STRESS_MESSAGES 2000

static BootTerminal_t       g_terminal;
static char                 g_serial[SERIAL_CAPTURE_SIZE];
static size_t               g_serialLength;
static _Atomic(int)         g_serialWriters;
static int                  g_failAllocation;
static tick_t               g_now;
static _Thread_local irqstate_t g_interruptDepth;
static _Thread_local uuid_t     g_threadId = 7;
static uint8_t              g_readBuffer[READ_BUFFER_SIZE];

// When set, the next InterruptRestoreState(0) that happens while a CPU holds
// OutputState adds this message, as if another CPU logged it at that moment.
static const char*          g_lateMessage;

// Serial port handover stubs. When g_releaseMessage is set, SerialPortRelease
// adds it, as if another CPU logged it after the release printed the waiting
// messages.
#define PORT_ADDRESS 0x9000000U
#define PORT_LENGTH  0x3CU
#define PORT_DEVICE  42U
#define OTHER_DEVICE 7U
#define YIELD_STEP   (100 * NSEC_PER_MSEC)

static oserr_t              g_releaseStatus;
static oserr_t              g_resumeStatus;
static unsigned int         g_releaseCalls;
static unsigned int         g_resumeCalls;
static unsigned int         g_yields;
static const char*          g_releaseMessage;

// When set, ArchThreadYield gives up OutputState, as if the CPU that held it
// stopped printing without printing the messages left to it.
static int                  g_idleOnYield;

void
_assert_panic(
    _In_ const char* message)
{
    printf("%s\n", message);
    abort();
}

BootTerminal_t*
VideoGetTerminal(void)
{
    return &g_terminal;
}

void
SerialPutCharacter(
        _In_ int character)
{
    // Outside panic mode the printing CPU runs with interrupts disabled, so it
    // cannot be moved off the CPU while the other CPUs wait on its output.
    CHECK(g_interruptDepth > 0 || atomic_load(&g_kernelLog.Mode) == __LOG_MODE_PANIC);

    // A driver has the port. The kernel must not write its registers.
    CHECK(atomic_load(&g_kernelLog.ConsoleState) != OSLOGCONSOLE_DRIVER);

    // Two CPUs printing at once would mix their lines together.
    CHECK(atomic_fetch_add(&g_serialWriters, 1) == 0);
    CHECK(g_serialLength + 1 < sizeof(g_serial));
    g_serial[g_serialLength++] = (char)character;
    g_serial[g_serialLength]   = '\0';
    atomic_fetch_sub(&g_serialWriters, 1);
}

oserr_t
SerialPortInitialize(void)
{
    return OS_EOK;
}

oserr_t
SerialPortGetRegisters(
    _Out_ paddr_t* addressOut,
    _Out_ size_t*  lengthOut)
{
    if (!(g_terminal.AvailableOutputs & VIDEO_UART)) {
        return OS_ENOENT;
    }
    *addressOut = PORT_ADDRESS;
    *lengthOut  = PORT_LENGTH;
    return OS_EOK;
}

oserr_t
SerialPortRelease(void)
{
    const char* message = g_releaseMessage;

    // The release holds OutputState, so no other CPU is in the middle of a
    // line, and runs with interrupts disabled, so it stays on this CPU.
    CHECK(atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_PRINTING);
    CHECK(g_interruptDepth > 0);
    CHECK(atomic_load(&g_kernelLog.ConsoleState) == OSLOGCONSOLE_KERNEL);
    g_releaseCalls++;

    g_releaseMessage = NULL;
    if (message != NULL) {
        LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "%s", message);
    }
    return g_releaseStatus;
}

oserr_t
SerialPortResume(void)
{
    // The port is set up again before the kernel prints on it. A resume holds
    // OutputState with interrupts disabled. A take-back runs in panic mode.
    CHECK(atomic_load(&g_kernelLog.ConsoleState) == OSLOGCONSOLE_DRIVER);
    CHECK(atomic_load(&g_kernelLog.Mode) == __LOG_MODE_PANIC ||
          (atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_PRINTING && g_interruptDepth > 0));
    g_resumeCalls++;
    return g_resumeStatus;
}

void
ArchThreadYield(void)
{
    // A release or resume only gives up the CPU while it waits for
    // OutputState, before it disables interrupts.
    CHECK(g_interruptDepth == 0);
    g_yields++;
    g_now += YIELD_STEP;
    if (g_idleOnYield) {
        g_idleOnYield = 0;
        atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_IDLE);
    }
}

void
SystemTimerGetTimestamp(
        _Out_ tick_t* timestampOut)
{
    *timestampOut = g_now;
}

uuid_t
ArchGetProcessorCoreId(void)
{
    return 1;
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
}

irqstate_t
InterruptDisable(void)
{
    return g_interruptDepth++;
}

irqstate_t
InterruptRestoreState(
    _In_ irqstate_t state)
{
    const char* message;

    g_interruptDepth = state;
    if (state == 0 && g_lateMessage != NULL &&
        atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_PRINTING) {
        message = g_lateMessage;
        g_lateMessage = NULL;
        LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "%s", message);
    }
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
    g_lateMessage    = NULL;
    g_releaseStatus  = OS_EOK;
    g_resumeStatus   = OS_EOK;
    g_releaseCalls   = 0;
    g_resumeCalls    = 0;
    g_yields         = 0;
    g_releaseMessage = NULL;
    g_idleOnYield    = 0;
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

/**
 * Reads the log once from sequence, and checks that the console fields of the
 * result match. Returns the result.
 */
static OSKernelLogReadResult_t
__ReadConsole(
    _In_ uint64_t               sequence,
    _In_ size_t                 bufferSize,
    _In_ oserr_t                expectedStatus,
    _In_ enum OSLogConsoleState state,
    _In_ uuid_t                 device,
    _In_ uint64_t               consoleSequence)
{
    OSKernelLogReadResult_t result;

    memset(&result, 0xFF, sizeof(result));
    CHECK(LogRead(sequence, &g_readBuffer[0], bufferSize, &result) == expectedStatus);
    CHECK(result.ConsoleState == (uint32_t)state);
    CHECK(result.ConsoleDevice == device);
    CHECK(result.ConsoleSequence == consoleSequence);
    CHECK(result.Reserved == 0);
    return result;
}

/**
 * Returns the sequence number of the first message whose text is text, or
 * UINT64_MAX if there is none.
 */
static uint64_t
__FindMessage(
    _In_ const char* text)
{
    OSKernelLogReadResult_t result;
    size_t                  offset = 0;

    CHECK(LogRead(0, &g_readBuffer[0], sizeof(g_readBuffer), &result) == OS_EOK);
    while (offset < result.BytesRead) {
        OSKernelLogRecord_t* record = (OSKernelLogRecord_t*)&g_readBuffer[offset];
        if (record->Length == strlen(text) &&
            memcmp((char*)record + sizeof(OSKernelLogRecord_t), text, record->Length) == 0) {
            return record->Sequence;
        }
        offset += record->Size;
    }
    return UINT64_MAX;
}

static void
__TestReadConsoleState(void)
{
    // A log that prints to the serial port says so on every read, so the
    // syslog service does not print the same lines on a port a second time.
    __ResetTest(VIDEO_UART);
    __LogNumberedMessages(0, 1);
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_KERNEL, UUID_INVALID, 0);

    // Without a serial port the state is NONE, also on a read that finds
    // nothing new and on a read whose buffer is too small.
    __ResetTest(0);
    __LogNumberedMessages(0, 1);
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_NONE, UUID_INVALID, 0);
    __ReadConsole(1, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_NONE, UUID_INVALID, 0);
    __ReadConsole(0, sizeof(OSKernelLogRecord_t), OS_EBUFFER, OSLOGCONSOLE_NONE, UUID_INVALID, 0);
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

static void
__TestLateMessageIsPrinted(void)
{
    // Another CPU adds a message right after the printing CPU found nothing
    // more to print, but before it gave up OutputState. That CPU saw PRINTING
    // and returned, so the printing CPU must print the message.
    __ResetTest(VIDEO_UART);
    g_lateMessage = "late message";
    LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "first message");
    CHECK(g_lateMessage == NULL);
    CHECK(__SerialContains("first message\n"));
    CHECK(__SerialContains("late message\n"));
    CHECK(atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_IDLE);
}

static void
__TestOtherCpuPrinting(void)
{
    // While another CPU holds OutputState, adding a message does not print it.
    __ResetTest(VIDEO_UART);
    atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_PRINTING);
    LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "waiting message");
    CHECK(g_serialLength == 0);

    // When that CPU is done, the next message prints both in order.
    atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_IDLE);
    LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "next message");
    CHECK(strstr(&g_serial[0], "waiting message\n") != NULL);
    CHECK(strstr(&g_serial[0], "waiting message\n") < strstr(&g_serial[0], "next message\n"));
}

static void
__TestPanicMode(void)
{
    // The printing CPU stopped while holding OutputState. Panic mode prints
    // the waiting messages anyway.
    __ResetTest(VIDEO_UART);
    atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_PRINTING);
    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "before panic");
    CHECK(g_serialLength == 0);
    LogEnterPanicMode();
    CHECK(__SerialContains("before panic\n"));
    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "during panic");
    CHECK(__SerialContains("during panic\n"));

    // The ring lock is held by a CPU that will never release it. Messages are
    // still printed, without waiting forever.
    __ResetTest(VIDEO_UART);
    SpinlockAcquireIrq(&g_kernelLog.SyncObject);
    LogEnterPanicMode();
    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "lock is stuck");
    CHECK(__SerialContains("[error-1-7] lock is stuck\n"));
    SpinlockReleaseIrq(&g_kernelLog.SyncObject);
    CHECK(g_interruptDepth == 0);

    // A driver has the port. Panic mode only stores the messages, also when
    // the ring lock is stuck. The serial stub fails on any write.
    __ResetTest(VIDEO_UART);
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "before panic");
    LogEnterPanicMode();
    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "during panic");
    CHECK(__FindMessage("during panic") != UINT64_MAX);
    SpinlockAcquireIrq(&g_kernelLog.SyncObject);
    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "lock is stuck");
    SpinlockReleaseIrq(&g_kernelLog.SyncObject);
    CHECK(!__SerialContains("panic"));
    CHECK(g_interruptDepth == 0);
}

/**
 * Returns the sequence number of the first message the kernel prints again
 * after a take-back: the oldest message that starts at most
 * LOG_PANIC_REPLAY_SIZE bytes before the output cursor. The log must not have
 * wrapped, so every record from the oldest one on lies next to the one before.
 */
static uint64_t
__ExpectedReplayStart(void)
{
    OSKernelLogReadResult_t result;
    uint64_t                position = g_kernelLog.Tail;
    size_t                  offset = 0;

    CHECK(g_kernelLog.Head <= g_kernelLog.Capacity);
    CHECK(LogRead(0, &g_readBuffer[0], sizeof(g_readBuffer), &result) == OS_EOK);
    while (offset < result.BytesRead) {
        OSKernelLogRecord_t* record = (OSKernelLogRecord_t*)&g_readBuffer[offset];
        if (position + LOG_PANIC_REPLAY_SIZE >= g_kernelLog.OutputPosition) {
            return record->Sequence;
        }
        position += record->Size;
        offset   += record->Size;
    }
    return g_kernelLog.HeadSequence;
}

static void
__TestConsoleTakeBack(void)
{
    uint64_t replayStart;
    char     wanted[64];
    char*    takeBackLine;

    // The kernel has the port: nothing to take back.
    __ResetTest(VIDEO_UART);
    __LogNumberedMessages(0, 2);
    LogEnterPanicMode();
    LogConsoleTakeBack();
    CHECK(g_resumeCalls == 0);
    CHECK(!__SerialContains("took the serial port back"));

    // Fewer than LOG_PANIC_REPLAY_SIZE bytes in the log. The replay starts at
    // the oldest message, and the error message after the release comes last.
    __ResetTest(VIDEO_UART);
    __LogNumberedMessages(0, 20);
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    CHECK(LogConsoleAcknowledge(g_kernelLog.HeadSequence) == OS_EOK);
    LogEnterPanicMode();
    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "fatal error");
    LogConsoleTakeBack();
    CHECK(g_resumeCalls == 1);
    takeBackLine = strstr(&g_serial[0], "[log] the kernel took the serial port back from device 42");
    CHECK(takeBackLine != NULL);
    CHECK(strstr(takeBackLine, "] message 0\n") != NULL);
    CHECK(strstr(takeBackLine, "] message 0\n") < strstr(takeBackLine, "fatal error\n"));
    CHECK(atomic_load(&g_kernelLog.ConsoleState) == OSLOGCONSOLE_KERNEL);
    LogAppendMessage(OSSYSLOGLEVEL_ERROR, "after take-back");
    CHECK(__SerialContains("after take-back\n"));

    // Many more bytes than LOG_PANIC_REPLAY_SIZE. Only the newest are printed
    // again, from the first message within that many bytes of the cursor. The
    // release line has sequence 0, so "message N" has sequence N + 1.
    __ResetTest(VIDEO_UART);
    LogInitializeFull();
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    __LogNumberedMessages(0, 1000);
    CHECK(LogConsoleAcknowledge(g_kernelLog.HeadSequence) == OS_EOK);
    replayStart = __ExpectedReplayStart();
    CHECK(replayStart > 1 && replayStart < 1000);
    LogEnterPanicMode();
    LogConsoleTakeBack();
    takeBackLine = strstr(&g_serial[0], "[log] the kernel took the serial port back from device 42");
    CHECK(takeBackLine != NULL);
    snprintf(&wanted[0], sizeof(wanted), "] message %llu\n", (unsigned long long)(replayStart - 1));
    CHECK(strstr(takeBackLine, &wanted[0]) != NULL);
    CHECK(strstr(takeBackLine, "] message ") == strstr(takeBackLine, &wanted[0]));
    snprintf(&wanted[0], sizeof(wanted), "] message %llu\n", (unsigned long long)(replayStart - 2));
    CHECK(strstr(takeBackLine, &wanted[0]) == NULL);
    CHECK(__SerialContains("] message 999\n"));
    free(g_kernelLog.Data);

    // The port could not be set up. The kernel leaves it alone.
    __ResetTest(VIDEO_UART);
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    g_resumeStatus = OS_ENOTSUPPORTED;
    LogEnterPanicMode();
    LogConsoleTakeBack();
    CHECK(atomic_load(&g_kernelLog.ConsoleState) == OSLOGCONSOLE_DRIVER);
    CHECK(!__SerialContains("took the serial port back"));
}

static void
__TestConsoleQuery(void)
{
    OSKernelLogConsoleInfo_t info;

    __ResetTest(VIDEO_UART);
    CHECK(LogConsoleQuery(NULL) == OS_EINVALPARAMS);
    memset(&info, 0xFF, sizeof(info));
    CHECK(LogConsoleQuery(&info) == OS_EOK);
    CHECK(info.State == OSLOGCONSOLE_KERNEL && info.Device == UUID_INVALID);
    CHECK(info.Address == PORT_ADDRESS && info.Length == PORT_LENGTH);

    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    CHECK(LogConsoleQuery(&info) == OS_EOK);
    CHECK(info.State == OSLOGCONSOLE_DRIVER && info.Device == PORT_DEVICE);
    CHECK(info.Address == PORT_ADDRESS && info.Length == PORT_LENGTH);

    // No port: no address either.
    __ResetTest(0);
    memset(&info, 0xFF, sizeof(info));
    CHECK(LogConsoleQuery(&info) == OS_EOK);
    CHECK(info.State == OSLOGCONSOLE_NONE && info.Device == UUID_INVALID);
    CHECK(info.Address == 0 && info.Length == 0);
}

static void
__TestConsoleRelease(void)
{
    OSKernelLogReadResult_t result;
    size_t                  printed;
    uint64_t                sequence;

    // Everything logged before the release is printed by the kernel, including
    // the line that names the device. After it nothing is printed.
    __ResetTest(VIDEO_UART);
    __LogNumberedMessages(0, 3);
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    CHECK(g_releaseCalls == 1);
    CHECK(__SerialContains("] message 2\n"));
    CHECK(__SerialContains("releasing the serial port to device 42\n"));
    CHECK(atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_IDLE);
    CHECK(g_interruptDepth == 0);
    sequence = g_kernelLog.HeadSequence;
    result = __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_DRIVER, PORT_DEVICE, sequence);
    CHECK(result.NextSequence == sequence);

    printed = g_serialLength;
    __LogNumberedMessages(sequence, 2);
    LogFlush();
    CHECK(g_serialLength == printed);

    // A second release fails and changes nothing. It logs no line about a
    // release that does not happen.
    CHECK(LogConsoleRelease(OTHER_DEVICE) == OS_EBUSY);
    CHECK(g_releaseCalls == 1);
    CHECK(__FindMessage("LogConsoleRelease releasing the serial port to device 7") == UINT64_MAX);
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_DRIVER, PORT_DEVICE, sequence);

    // Without a serial port there is nothing to release. Only the failure is
    // logged.
    __ResetTest(0);
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_ENOENT);
    CHECK(__FindMessage("LogConsoleRelease releasing the serial port to device 42") == UINT64_MAX);
    CHECK(g_kernelLog.HeadSequence == 1);
    CHECK(g_releaseCalls == 0);
    CHECK(g_interruptDepth == 0);

    // A message that another CPU adds after the waiting messages were printed
    // is left to the driver side. It is at the console sequence.
    __ResetTest(VIDEO_UART);
    g_releaseMessage = "added during release";
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    CHECK(!__SerialContains("added during release"));
    sequence = __FindMessage("added during release");
    CHECK(sequence != UINT64_MAX);
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_DRIVER, PORT_DEVICE, sequence);

    // Another CPU held OutputState while messages were added, and gave it up
    // without printing them. The release waits for it and prints them before
    // the port is released.
    __ResetTest(VIDEO_UART);
    atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_PRINTING);
    LogAppendMessage(OSSYSLOGLEVEL_DEBUG, "left to the release");
    g_idleOnYield = 1;
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    CHECK(g_yields == 1);
    CHECK(__SerialContains("left to the release\n"));
    CHECK(__SerialContains("releasing the serial port to device 42\n"));
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_DRIVER, PORT_DEVICE, g_kernelLog.HeadSequence);

    // The FIFO did not drain. The kernel keeps the port and says so.
    __ResetTest(VIDEO_UART);
    g_releaseStatus = OS_ETIMEOUT;
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_ETIMEOUT);
    CHECK(__SerialContains("failed to release the serial port to device 42: "));
    CHECK(atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_IDLE);
    CHECK(g_interruptDepth == 0);
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_KERNEL, UUID_INVALID, 0);
    __LogNumberedMessages(0, 1);
    CHECK(__SerialContains("] message 0\n"));

    // Another CPU prints for too long. The wait ends, and nothing changes.
    __ResetTest(VIDEO_UART);
    atomic_store(&g_kernelLog.OutputState, __LOG_OUTPUT_PRINTING);
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EBUSY);
    CHECK(g_yields > 0 && g_releaseCalls == 0);
    CHECK(atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_PRINTING);
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_KERNEL, UUID_INVALID, 0);
}

static void
__TestConsoleAcknowledge(void)
{
    uint64_t first;
    uint64_t oldest;
    char     wanted[96];

    // Only valid while a driver has the port.
    __ResetTest(VIDEO_UART);
    CHECK(LogConsoleAcknowledge(0) == OS_ENOTSUPPORTED);
    __ResetTest(0);
    CHECK(LogConsoleAcknowledge(0) == OS_ENOTSUPPORTED);

    __ResetTest(VIDEO_UART);
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    first = g_kernelLog.HeadSequence;
    __LogNumberedMessages(first, 5);

    CHECK(LogConsoleAcknowledge(first + 6) == OS_EINVALPARAMS);
    CHECK(LogConsoleAcknowledge(first + 2) == OS_EOK);
    CHECK(g_kernelLog.OutputSequence == first + 2);
    CHECK(__RecordAt(&g_kernelLog, g_kernelLog.OutputPosition)->Sequence == first + 2);

    // Behind the cursor, also by one.
    CHECK(LogConsoleAcknowledge(first + 1) == OS_EINVALPARAMS);
    CHECK(LogConsoleAcknowledge(first + 2) == OS_EOK);
    CHECK(LogConsoleAcknowledge(first + 5) == OS_EOK);
    CHECK(g_kernelLog.OutputPosition == g_kernelLog.Head);

    // The console sequence stays where the release left it.
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_DRIVER, PORT_DEVICE, first);

    // Messages dropped before the syslog service handed them over are counted
    // as dropped, and the kernel says so when it prints again.
    __ResetTest(VIDEO_UART);
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    first = g_kernelLog.HeadSequence;
    __LogNumberedMessages(first, 3000);
    CHECK(g_kernelLog.TailSequence > first + 10);
    CHECK(LogConsoleAcknowledge(first + 10) == OS_EOK);
    CHECK(g_kernelLog.OutputSequence == g_kernelLog.TailSequence);
    CHECK(g_kernelLog.OutputPosition == __SkipPadding(&g_kernelLog, g_kernelLog.Tail));
    CHECK(g_kernelLog.OutputDropped == g_kernelLog.TailSequence - (first + 10));
    snprintf(&wanted[0], sizeof(wanted),
             "[log] %llu messages were dropped before they were printed\n",
             (unsigned long long)(g_kernelLog.TailSequence - (first + 10)));
    oldest = g_kernelLog.TailSequence;
    CHECK(LogConsoleResume(PORT_DEVICE) == OS_EOK);
    CHECK(__SerialContains(&wanted[0]));
    snprintf(&wanted[0], sizeof(wanted), "] message %llu\n", (unsigned long long)oldest);
    CHECK(__SerialContains(&wanted[0]));
}

static void
__TestConsoleResume(void)
{
    uint64_t consoleSequence;
    uint64_t first;
    size_t   printed;

    // Nothing to resume. The failure is logged.
    __ResetTest(VIDEO_UART);
    CHECK(LogConsoleResume(PORT_DEVICE) == OS_ENOENT);
    CHECK(g_resumeCalls == 0);
    CHECK(__SerialContains("failed to resume the serial port from device 42: "));

    // Released to another device.
    CHECK(LogConsoleRelease(PORT_DEVICE) == OS_EOK);
    consoleSequence = g_kernelLog.HeadSequence;
    CHECK(LogConsoleResume(OTHER_DEVICE) == OS_EINVALPARAMS);
    CHECK(g_resumeCalls == 0);
    CHECK(atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_IDLE);
    CHECK(g_interruptDepth == 0);

    // The port could not be set up again. It stays with the driver. The
    // texts "message 1" to "message 3" have the sequence numbers first to
    // first + 2.
    first = g_kernelLog.HeadSequence;
    __LogNumberedMessages(1, 3);
    printed = g_serialLength;
    g_resumeStatus = OS_ENOTSUPPORTED;
    CHECK(LogConsoleResume(PORT_DEVICE) == OS_ENOTSUPPORTED);
    CHECK(g_resumeCalls == 1);
    CHECK(g_serialLength == printed);
    CHECK(atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_IDLE);
    CHECK(g_interruptDepth == 0);
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_DRIVER, PORT_DEVICE, consoleSequence);

    // The kernel prints from the acknowledged message on, and only once.
    g_resumeStatus = OS_EOK;
    CHECK(LogConsoleAcknowledge(first + 1) == OS_EOK);
    CHECK(LogConsoleResume(PORT_DEVICE) == OS_EOK);
    CHECK(g_resumeCalls == 2);
    CHECK(!__Contains(&g_serial[printed], g_serialLength - printed, "] message 1\n"));
    CHECK(__Contains(&g_serial[printed], g_serialLength - printed, "] message 2\n"));
    CHECK(strstr(&g_serial[printed], "] message 2\n") < strstr(&g_serial[printed], "] message 3\n"));
    CHECK(__SerialContains("prints on the serial port again, after device 42\n"));
    CHECK(g_kernelLog.OutputSequence == g_kernelLog.HeadSequence);
    CHECK(atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_IDLE);
    CHECK(g_interruptDepth == 0);
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_KERNEL, UUID_INVALID, 0);

    // The kernel prints new messages again, and can release the port again.
    __LogNumberedMessages(4, 1);
    CHECK(__SerialContains("] message 4\n"));
    CHECK(LogConsoleRelease(OTHER_DEVICE) == OS_EOK);
    __ReadConsole(0, sizeof(g_readBuffer), OS_EOK, OSLOGCONSOLE_DRIVER, OTHER_DEVICE, g_kernelLog.HeadSequence);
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
    CHECK(g_kernelLog.OutputSequence == g_kernelLog.HeadSequence);
    CHECK(atomic_load(&g_kernelLog.OutputState) == __LOG_OUTPUT_IDLE);
}

int
main(void)
{
    __TestPrintFormat();
    __TestHeldUntilOutputExists();
    __TestTruncation();
    __TestReadArguments();
    __TestReadConsoleState();
    __TestWrapAndDrop();
    __TestOutputDropped();
    __TestUpgrade();
    __TestLateMessageIsPrinted();
    __TestOtherCpuPrinting();
    __TestConsoleQuery();
    __TestConsoleRelease();
    __TestConsoleAcknowledge();
    __TestConsoleResume();
    __TestTryAcquire();
    __TestManyCpus();
    // Panic mode cannot be left, so these run last.
    __TestPanicMode();
    __TestConsoleTakeBack();
    printf("kernel log tests passed\n");
    return 0;
}
