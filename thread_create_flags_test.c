// Run the production ScThreadCreate with every flag a program can pass, and check
// what reaches ThreadCreate.
//
// ThreadCreate is a model here. It records its parameters. Like the real one it
// writes the ID only on success and refuses a memory space without a grant.
//
// EXPECTED_PROGRAM_FLAGS is the set this test expects in kernel/include/threading.h.
// The runner also builds the test with a wider set, so the way of an allowed flag to
// ThreadCreate is checked even while no flag is allowed.

#ifndef API_SOURCE
#define API_SOURCE "../kernel/api/threads.c"
#endif
#ifndef EXPECTED_PROGRAM_FLAGS
#define EXPECTED_PROGRAM_FLAGS 0U
#endif
#include API_SOURCE
#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s (configuration 0x%x)\n", __LINE__, #condition, g_configuration); exit(1); \
} } while (0)

#define KERNEL_ONLY (THREADING_KERNELENTRY | THREADING_IDLE | THREADING_INHERIT | \
                     THREADING_FORKED | THREADING_TRANSITION_USERMODE)

#define ENTRY         ((ThreadEntry_t)(uintptr_t)0x40001000)
#define ARGUMENT      ((void*)(uintptr_t)0x40002000)
#define GRANTED_SPACE 17
#define FOREIGN_SPACE 18
#define THREAD_ID     42
#define NO_ID         0x5A5A5A5A

struct CreateCall {
    const char*   Name;
    ThreadEntry_t Entry;
    void*         Arguments;
    unsigned int  Flags;
    uuid_t        MemorySpaceHandle;
    size_t        KernelStackSize;
    size_t        UserStackSize;
};

static struct CreateCall g_call;
static unsigned int      g_calls;
static unsigned int      g_errors;
static unsigned int      g_reads;
static unsigned int      g_configuration;
static unsigned int      g_currentMode;

// The configuration that another thread of the program writes right after the
// kernel has read the first one.
static unsigned int      g_laterConfiguration;
static int               g_changeLater;

unsigned int
ThreadCurrentMode(void)
{
    return g_currentMode;
}

oserr_t
ThreadCreate(
    _In_ const char*   name,
    _In_ ThreadEntry_t entry,
    _In_ void*         arguments,
    _In_ unsigned int  flags,
    _In_ uuid_t        memorySpaceHandle,
    _In_ size_t        kernelMaxStackSize,
    _In_ size_t        userMaxStackSize,
    _In_ uuid_t*       handle)
{
    g_calls++;
    g_call = (struct CreateCall) {
        name, entry, arguments, flags, memorySpaceHandle, kernelMaxStackSize, userMaxStackSize
    };
    if (!(flags & THREADING_INHERIT) && memorySpaceHandle != UUID_INVALID &&
        memorySpaceHandle != GRANTED_SPACE) {
        return OS_ENOENT;
    }
    *handle = THREAD_ID;
    return OS_EOK;
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

void
ReadVolatileMemory(
    _In_ const volatile void* pointer,
    _In_ volatile void*       out,
    _In_ size_t               length)
{
    CHECK(length == sizeof(unsigned int));
    *(volatile unsigned int*)out = *(const volatile unsigned int*)pointer;
    g_reads++;
    if (g_changeLater) {
        *(volatile unsigned int*)pointer = g_laterConfiguration;
    }
}

// What ThreadParametersInitialize of libos sets.
static OSThreadParameters_t
__DefaultParameters(void)
{
    return (OSThreadParameters_t) {
        .Name = NULL, .Configuration = 0, .MemorySpaceHandle = UUID_INVALID, .MaximumStackSize = __MASK
    };
}

static oserr_t
__Create(
    _In_ OSThreadParameters_t* parameters,
    _In_ uuid_t*               threadId)
{
    g_calls  = 0;
    g_errors = 0;
    g_reads  = 0;
    *threadId = NO_ID;
    g_configuration = parameters != NULL ? parameters->Configuration : 0;
    return ScThreadCreate(ENTRY, ARGUMENT, parameters, threadId);
}

static void
__ExpectRefused(
    _In_ unsigned int configuration,
    _In_ uuid_t       memorySpaceHandle)
{
    OSThreadParameters_t parameters = __DefaultParameters();
    uuid_t               threadId;

    parameters.Configuration     = configuration;
    parameters.MemorySpaceHandle = memorySpaceHandle;
    CHECK(__Create(&parameters, &threadId) == OS_EINVALPARAMS);
    CHECK(g_calls == 0);
    CHECK(threadId == NO_ID);
    CHECK(g_errors == 1);
}

static void
__ExpectPassed(
    _In_ unsigned int configuration)
{
    OSThreadParameters_t parameters = __DefaultParameters();
    uuid_t               threadId;

    parameters.Name          = "child";
    parameters.Configuration = configuration;
    CHECK(__Create(&parameters, &threadId) == OS_EOK);
    CHECK(g_calls == 1 && g_errors == 0 && g_reads == 1 && threadId == THREAD_ID);
    CHECK(g_call.Flags == (THREADING_USERMODE | THREADING_INHERIT | configuration));

    // With a memory space the thread does not inherit. Only the configuration is added.
    parameters.MemorySpaceHandle = GRANTED_SPACE;
    CHECK(__Create(&parameters, &threadId) == OS_EOK);
    CHECK(g_calls == 1 && g_errors == 0 && threadId == THREAD_ID);
    CHECK(g_call.Flags == (THREADING_USERMODE | configuration));
    CHECK(g_call.MemorySpaceHandle == GRANTED_SPACE && g_call.Name == parameters.Name);
}

static void
__TestKernelFlags(void)
{
    unsigned int flags[] = {
        THREADING_KERNELENTRY, THREADING_IDLE, THREADING_INHERIT, THREADING_FORKED,
        THREADING_TRANSITION_USERMODE, THREADING_USERMODE
    };

    for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if (flags[i] & EXPECTED_PROGRAM_FLAGS) {
            continue;
        }
        __ExpectRefused(flags[i], UUID_INVALID);
        __ExpectRefused(flags[i], GRANTED_SPACE);
    }
    __ExpectRefused(KERNEL_ONLY, UUID_INVALID);
    __ExpectRefused(KERNEL_ONLY | THREADING_USERMODE, UUID_INVALID);
    __ExpectRefused(0xFFFFFFFF, UUID_INVALID);
}

// Every bit, also the ones without a name, alone and next to all allowed ones.
static void
__TestEveryBit(void)
{
    CHECK(THREADING_PROGRAM_FLAGS == EXPECTED_PROGRAM_FLAGS);
    for (int bit = 0; bit < 32; bit++) {
        if (EXPECTED_PROGRAM_FLAGS & (1U << bit)) {
            __ExpectPassed(1U << bit);
        } else {
            __ExpectRefused(1U << bit, UUID_INVALID);
            __ExpectRefused((1U << bit) | EXPECTED_PROGRAM_FLAGS, UUID_INVALID);
        }
    }
    __ExpectPassed(0);
    __ExpectPassed(EXPECTED_PROGRAM_FLAGS);
}

static void
__TestNoParameters(void)
{
    uuid_t threadId;

    CHECK(__Create(NULL, &threadId) == OS_EOK);
    CHECK(g_calls == 1 && g_errors == 0 && g_reads == 0 && threadId == THREAD_ID);
    CHECK(g_call.Flags == (THREADING_USERMODE | THREADING_INHERIT));
    CHECK(g_call.Name == NULL && g_call.MemorySpaceHandle == UUID_INVALID);
    CHECK(g_call.Entry == ENTRY && g_call.Arguments == ARGUMENT);
    CHECK(g_call.KernelStackSize == 0 && g_call.UserStackSize == 0);
}

// The three kinds of caller: usched passes the defaults, ThreadsCreate of a program adds a
// name, and processd adds a name and the memory space of the new process.
static void
__TestUserSpaceCallers(void)
{
    OSThreadParameters_t parameters = __DefaultParameters();
    uuid_t               threadId;

    CHECK(__Create(&parameters, &threadId) == OS_EOK);
    CHECK(g_calls == 1 && g_call.Name == NULL && g_call.MemorySpaceHandle == UUID_INVALID);
    CHECK(g_call.Flags == (THREADING_USERMODE | THREADING_INHERIT));
    CHECK(g_call.Entry == ENTRY && g_call.Arguments == ARGUMENT);

    parameters.Name = "worker";
    CHECK(__Create(&parameters, &threadId) == OS_EOK);
    CHECK(g_calls == 1 && g_call.Name == parameters.Name);
    CHECK(g_call.Flags == (THREADING_USERMODE | THREADING_INHERIT));

    parameters.MemorySpaceHandle = GRANTED_SPACE;
    CHECK(__Create(&parameters, &threadId) == OS_EOK);
    CHECK(g_calls == 1 && g_call.MemorySpaceHandle == GRANTED_SPACE);
    CHECK(g_call.Flags == THREADING_USERMODE);
}

static void
__TestOtherResults(void)
{
    OSThreadParameters_t parameters = __DefaultParameters();
    uuid_t               threadId = NO_ID;

    // An error of ThreadCreate reaches the program.
    parameters.MemorySpaceHandle = FOREIGN_SPACE;
    CHECK(__Create(&parameters, &threadId) == OS_ENOENT);
    CHECK(g_calls == 1 && threadId == NO_ID);

    g_calls = 0;
    parameters.MemorySpaceHandle = UUID_INVALID;
    CHECK(ScThreadCreate(NULL, ARGUMENT, &parameters, &threadId) == OS_EINVALPARAMS);
    CHECK(g_calls == 0 && threadId == NO_ID);
}

// Another thread adds a kernel flag after the check. It must not reach the new thread.
static void
__TestChangedAfterRead(void)
{
    OSThreadParameters_t parameters = __DefaultParameters();
    uuid_t               threadId;

    g_changeLater        = 1;
    g_laterConfiguration = THREADING_KERNELENTRY;
    CHECK(__Create(&parameters, &threadId) == OS_EOK);
    CHECK(g_reads == 1 && g_calls == 1);
    CHECK(parameters.Configuration == THREADING_KERNELENTRY);
    CHECK(g_call.Flags == (THREADING_USERMODE | THREADING_INHERIT));

    // The other way round, the refused value is the one that was read.
    parameters.Configuration = THREADING_KERNELENTRY;
    g_laterConfiguration     = 0;
    CHECK(__Create(&parameters, &threadId) == OS_EINVALPARAMS);
    CHECK(g_reads == 1 && g_calls == 0);
    g_changeLater = 0;
}

int
main(void)
{
    g_currentMode = THREADING_USERMODE;
    __TestKernelFlags();
    __TestEveryBit();
    __TestNoParameters();
    __TestUserSpaceCallers();
    __TestOtherResults();
    __TestChangedAfterRead();
    return 0;
}
