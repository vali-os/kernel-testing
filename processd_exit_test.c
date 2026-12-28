// Exercise how processd ends a process: PmTerminateProcess, the exit watcher
// (PmRemoveExitedProcesses), joins, signals, lookups and the crash report
// request with the real debugger. The fixtures of the startup server test are
// reused, so process.c and requests.c are the production sources.
//
// exit() reports the exit code to processd before it runs the exit handlers.
// processd used to remove the process at that report, so a handler that
// crashed afterwards got OS_ENOENT for its crash report and nothing was
// printed. The process now stays TERMINATING until its primary thread is gone,
// or until PROCESS_EXIT_TIMEOUT_MS has passed.
//
// A spawner can ask for one child_exited event (exit_event in
// process_configuration). processd sends it to the spawning client when the
// exit watcher removes the process from the table, with the crashed field set
// when the process sent a crash report.
#define main __StartupServerTestMain
#include "process_startup_server_test.c"
#undef main

#include <os/context.h>
#include <signal.h>

#define CRASH_MODULE      "crashing.dll"
#define CRASH_MODULE_BASE 0x400000
#define CRASH_ADDRESS     0x401234

static oserr_t      g_crashResponse;
static unsigned int g_crashResponses;
static unsigned int g_signals;
static unsigned int g_crashLines;
static unsigned int g_watcherWarnings;
static unsigned int g_lookupWarnings;
static unsigned int g_eventWarnings;
static unsigned int g_traceLines;
static unsigned int g_traceEnds;
static uintptr_t    g_stack[4];

// The part of the crashed stack that the kernel hands over, and its length in values.
static uintptr_t* g_crashStack = &g_stack[0];
static size_t     g_crashStackCount = 4;

static void
__CountLogLines(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        line)
{
    if (strstr(line, "Crashed in module " CRASH_MODULE ", at offset 0x1234") != NULL) {
        g_crashLines++;
    }
    if (strstr(line, ": At offset ") != NULL) {
        g_traceLines++;
    }
    if (strstr(line, "__DoStackTrace end of stack trace") != NULL) {
        g_traceEnds++;
    }
    if (level == OSSYSLOGLEVEL_WARNING && strstr(line, "still runs") != NULL) {
        g_watcherWarnings++;
    }
    if (level == OSSYSLOGLEVEL_WARNING && strstr(line, "failed to look up thread") != NULL) {
        g_lookupWarnings++;
    }
    if (level == OSSYSLOGLEVEL_WARNING && strstr(line, "failed to send the exit event") != NULL) {
        g_eventWarnings++;
    }
}

int
sys_process_report_crash_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result)
{
    g_crashResponse = result;
    g_crashResponses++;
    return 0;
}

oserr_t
Syscall_ThreadSignal(
    _In_ uuid_t thread,
    _In_ int    signal)
{
    assert(thread == 78 + 11);
    g_signals++;
    return OS_EOK;
}

// The debugger's view of the crashed process: one module, and a stack that
// holds one address inside it.
void
SymbolInitialize(void)
{
}

oserr_t
SymbolLookup(
    _In_  mstring_t*   moduleName,
    _In_  uintptr_t    binaryOffset,
    _Out_ const char** symbolName,
    _Out_ uintptr_t*   symbolOffset)
{
    return OS_ENOENT;
}

oserr_t
PEImageLoadContextImageDetailsByAddress(
    _In_  struct PEImageLoadContext* loadContext,
    _In_  uintptr_t                  mappedAddress,
    _Out_ uintptr_t*                 moduleBaseOut,
    _Out_ mstring_t**                moduleNameOut)
{
    assert(loadContext != NULL);
    if (mappedAddress < CRASH_MODULE_BASE || mappedAddress >= CRASH_MODULE_BASE + 0x10000) {
        return OS_ENOENT;
    }
    *moduleBaseOut = CRASH_MODULE_BASE;
    *moduleNameOut = (mstring_t*)CRASH_MODULE;
    return OS_EOK;
}

oserr_t
DebugMapThreadMemory(
    _In_  uuid_t    thread,
    _In_  uintptr_t address,
    _Out_ void**    topOfStack,
    _Out_ void**    pointer)
{
    assert(thread == 88 && address == (uintptr_t)g_crashStack);
    *pointer = g_crashStack;
    *topOfStack = g_crashStack + g_crashStackCount;
    return OS_EOK;
}

oserr_t
MemoryFree(
    _In_ void*  pointer,
    _In_ size_t length)
{
    assert(pointer == g_crashStack && length == g_crashStackCount * sizeof(uintptr_t));
    return OS_EOK;
}

// What __ProcessNew needs to name a new process. The test's mstrings are
// plain C strings.
oserr_t
PEImageLoadContextModulePath(
    _In_  struct PEImageLoadContext* loadContext,
    _In_  mstring_t*                 moduleName,
    _Out_ mstring_t**                modulePathOut)
{
    *modulePathOut = (mstring_t*)"/test/test";
    return OS_EOK;
}

mstring_t*
mstr_new_u8(
    _In_ const char* string)
{
    return (mstring_t*)strdup(string);
}

mstring_t*
mstr_path_basename(
    _In_ mstring_t* path)
{
    return (mstring_t*)strdup("test");
}

mstring_t*
mstr_path_dirname(
    _In_ mstring_t* path)
{
    return (mstring_t*)strdup("/test");
}

void
usched_cnd_init(
    _In_ struct usched_cnd* condition)
{
    memset(condition, 0, sizeof(*condition));
}

// Lists a process with handle id, primary thread id + 11 (88 for process 77)
// and the name "test", the way __CreateProcess does after the primary thread
// started. The test's mstrings are plain C strings.
static Process_t*
__AddProcess(
    _In_ uuid_t id)
{
    Process_t* process = calloc(1, sizeof(*process));

    assert(process != NULL);
    process->handle.ID = id;
    process->primary_thread_id = id + 11;
    process->references = 1;
    process->state = ProcessState_RUNNING;
    process->name = (mstring_t*)strdup("test");
    process->working_directory = (mstring_t*)strdup("/");
    process->assembly_directory = (mstring_t*)strdup("/");
    process->load_context = calloc(1, sizeof(*process->load_context));
    process->load_context->RootModule = (mstring_t*)"test";
    hashtable_set(&g_processes, &(struct process_entry) { id, process });
    hashtable_set(&g_threadmappings, &(struct thread_mapping) { id, id + 11 });
    return process;
}

// Lists a process whose spawner, client 7, asked for the child_exited event.
// The principal is the security group of its load context.
static Process_t*
__AddWatchedProcess(
    _In_ uuid_t id)
{
    Process_t* process = __AddProcess(id);

    process->exit_event = ProcessExitEvent_REQUESTED;
    process->exit_event_client = 7;
    process->load_context->SecurityGroupID = 0x40 + id;
    return process;
}

static void
__ReportCrash(
    _In_ uuid_t id)
{
    Context_t context = { 0 };

    CONTEXT_IP(&context) = CRASH_ADDRESS;
    CONTEXT_USERSP(&context) = (uintptr_t)g_crashStack;
    g_crashResponse = OS_EUNKNOWN;
    sys_process_report_crash_invocation(NULL, 88, id, (const uint8_t*)&context, sizeof(context), SIGSEGV);
}

// Removes every TERMINATING process, the way the watcher does once the
// threads are gone.
static void
__ThreadsGone(void)
{
    g_threadLookupStatus = OS_ENOENT;
    assert(PmRemoveExitedProcesses() == 0);
    g_threadLookupStatus = OS_EOK;
}

// A process that crashes in an exit handler, after exit() reported its code.
static void
__TestCrashAfterTerminate(void)
{
    Process_t*   process = __AddProcess(77);
    unsigned int deleted = g_deleted;
    unsigned int notifies = g_conditionNotifies;
    unsigned int jobs = g_watcherJobs;
    int          exitCode = -1;

    assert(PmTerminateProcess(77, 5) == OS_EOK);
    assert(process->state == ProcessState_TERMINATING && process->exit_code == 5);
    assert(g_conditionNotifies == notifies + 1 && g_watcherJobs == jobs + 1);

    // Joiners get the exit code at once, as before.
    assert(PmJoinProcess(77, 1, &exitCode) == OS_EOK && exitCode == 5);

    // The crash report finds the process and the debugger prints the module.
    __ReportCrash(77);
    assert(g_crashResponses == 1 && g_crashResponse == OS_EOK && g_crashLines == 1);
    assert(process->references == 1 && g_deleted == deleted);

    // _Exit reports again after the crash. The first exit code stays, for a
    // join now and for one after the record is gone.
    assert(PmTerminateProcess(77, EXIT_FAILURE) == OS_EOK);
    assert(process->exit_code == 5 && g_conditionNotifies == notifies + 1);
    assert(PmJoinProcess(77, 1, &exitCode) == OS_EOK && exitCode == 5);

    // The thread is still there, so nothing is removed.
    assert(PmRemoveExitedProcesses() == 1 && g_deleted == deleted);
    __ThreadsGone();
    assert(g_deleted == deleted + 1 && PmGetProcessByHandle(77) == NULL);
    assert(PmJoinProcess(77, 1, &exitCode) == OS_EOK && exitCode == 5);

    // Once the record is gone, a late crash report and a late terminate are
    // refused, and neither changes the history.
    __ReportCrash(77);
    assert(g_crashResponse == OS_ENOENT && g_crashLines == 1);
    assert(PmTerminateProcess(77, 9) == OS_ENOENT);
    assert(PmJoinProcess(77, 1, &exitCode) == OS_EOK && exitCode == 5);
}

// The kernel hands over a short stack when the stack pointer is near the top of the stack or
// below a page that was never used. The trace must hold every return address in it. The
// stack has exactly this size, so a read past its end stops the test.
static void
__TestShortStacks(void)
{
    static const size_t counts[] = { 1, 11, 12, 13 };
    unsigned int        crashLines = g_crashLines;
    unsigned int        lines;
    unsigned int        ends;

    __AddProcess(79);
    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
        g_crashStackCount = counts[i];
        g_crashStack = calloc(counts[i], sizeof(uintptr_t));
        assert(g_crashStack != NULL);

        // Only the last value is a return address.
        lines = g_traceLines;
        ends = g_traceEnds;
        g_crashStack[counts[i] - 1] = CRASH_ADDRESS + 0x10;
        __ReportCrash(79);
        assert(g_crashResponse == OS_EOK && g_traceLines == lines + 1 && g_traceEnds == ends + 1);

        // Every value is one. The debugger prints 12 at most.
        lines = g_traceLines;
        for (size_t j = 0; j < counts[i]; j++) {
            g_crashStack[j] = CRASH_ADDRESS + j;
        }
        __ReportCrash(79);
        assert(g_crashResponse == OS_EOK && g_traceEnds == ends + 2);
        assert(g_traceLines == lines + (counts[i] < 12 ? counts[i] : 12));
        free(g_crashStack);
    }
    assert(g_crashLines == crashLines + 8);
    g_crashStack = &g_stack[0];
    g_crashStackCount = 4;
    assert(PmTerminateProcess(79, 0) == OS_EOK);
    __ThreadsGone();
}

// Every other lookup of a TERMINATING process.
static void
__TestLookups(void)
{
    Process_t*   process = __AddProcess(78);
    Process_t*   referenced;
    mstring_t*   name;
    mstring_t*   directory;
    UInteger64_t tick;
    unsigned int signals = g_signals;

    // A RUNNING process gets the signal.
    assert(PmSignalProcess(1, 78, SIGTERM) == OS_EOK && g_signals == signals + 1);
    assert(PmTerminateProcess(78, 0) == OS_EOK);

    // A kill of a TERMINATING process is refused with OS_EINPROGRESS, and the
    // thread gets no signal: it already reported its exit code.
    assert(PmSignalProcess(1, 78, SIGKILL) == OS_EINPROGRESS && g_signals == signals + 1);

    // Name, directory and tick queries, and the startup lookup by thread, keep
    // working while the exit handlers run.
    assert(PmGetName(78, &name) == OS_EOK && strcmp((char*)name, "test") == 0);
    assert(PmGetWorkingDirectory(78, &directory) == OS_EOK);
    assert(PmGetAssemblyDirectory(78, &directory) == OS_EOK);
    assert(PmGetTickBase(78, &tick) == OS_EOK);
    assert(PmReferenceProcessByThread(78 + 11, &referenced) == OS_EOK && referenced == process);
    PmReleaseProcess(referenced);
    assert(PmReferenceProcessByHandle(78, &referenced) == OS_EOK && referenced == process);

    // A reference held over the removal keeps the record, which is EXITED and
    // no longer listed. The last release frees it.
    __ThreadsGone();
    assert(process->state == ProcessState_EXITED && process->references == 1);
    assert(PmGetProcessByHandle(78) == NULL && PmGetName(78, &name) == OS_ENOENT);
    assert(PmSignalProcess(1, 78, SIGKILL) == OS_ENOENT);
    PmReleaseProcess(referenced);
}

// The watcher job: one per batch of TERMINATING processes, the deadline, a
// failing lookup, a failed queue and more processes than one pass removes.
static void
__TestWatcher(void)
{
    struct timespec now;
    Process_t*      process;
    unsigned int    jobs;
    unsigned int    deleted;
    int             i;

    // Two TERMINATING processes share one watcher job. The job runs until the
    // last one is gone, and the next terminate queues a new one.
    __AddProcess(80);
    __AddProcess(81);
    jobs = g_watcherJobs;
    assert(PmTerminateProcess(80, 0) == OS_EOK && g_watcherJobs == jobs + 1);
    assert(PmTerminateProcess(81, 0) == OS_EOK && g_watcherJobs == jobs + 1);

    // A pass that leaves processes keeps the watcher queued, so a third
    // terminate does not queue another job.
    assert(PmRemoveExitedProcesses() == 2);
    __AddProcess(86);
    assert(PmTerminateProcess(86, 0) == OS_EOK && g_watcherJobs == jobs + 1);
    g_threadLookupStatus = OS_ENOENT;
    g_watcherEntry(NULL, NULL);
    g_threadLookupStatus = OS_EOK;
    assert(PmGetProcessByHandle(80) == NULL && PmGetProcessByHandle(81) == NULL);
    assert(PmGetProcessByHandle(86) == NULL);
    process = __AddProcess(82);
    assert(PmTerminateProcess(82, 0) == OS_EOK && g_watcherJobs == jobs + 2);

    // The thread never ends. The deadline is PROCESS_EXIT_TIMEOUT_MS after the
    // terminate, and the record is removed with a warning once it has passed.
    timespec_get(&now, TIME_UTC);
    assert(process->exit_deadline.tv_sec >= now.tv_sec + PROCESS_EXIT_TIMEOUT_MS / 1000 - 1);
    assert(process->exit_deadline.tv_sec <= now.tv_sec + PROCESS_EXIT_TIMEOUT_MS / 1000 + 1);
    deleted = g_deleted;
    assert(PmRemoveExitedProcesses() == 1 && g_deleted == deleted && g_watcherWarnings == 0);
    process->exit_deadline = (struct timespec) { 0 };
    assert(PmRemoveExitedProcesses() == 0 && g_deleted == deleted + 1 && g_watcherWarnings == 1);

    // A lookup that fails for another reason than OS_ENOENT means processd
    // cannot tell. The process counts as gone, with a warning.
    __AddProcess(83);
    assert(PmTerminateProcess(83, 0) == OS_EOK);
    g_threadLookupStatus = OS_EPERMISSIONS;
    assert(PmRemoveExitedProcesses() == 0 && g_deleted == deleted + 2 && g_lookupWarnings == 1);
    g_threadLookupStatus = OS_EOK;

    // A watcher that cannot be queued is tried again by the next terminate.
    jobs = g_watcherJobs;
    __AddProcess(84);
    __AddProcess(85);
    g_watcherQueueFails = true;
    assert(PmTerminateProcess(84, 0) == OS_EOK && g_watcherJobs == jobs);
    g_watcherQueueFails = false;
    assert(PmTerminateProcess(85, 0) == OS_EOK && g_watcherJobs == jobs + 1);
    __ThreadsGone();

    // More processes than one pass removes: the rest stay counted, so the
    // watcher keeps running for them.
    for (i = 0; i < __EXIT_BATCH_SIZE + 4; i++) {
        __AddProcess(100 + i);
        assert(PmTerminateProcess(100 + i, 0) == OS_EOK);
    }
    deleted = g_deleted;
    g_threadLookupStatus = OS_ENOENT;
    assert(PmRemoveExitedProcesses() == 4 && g_deleted == deleted + __EXIT_BATCH_SIZE);
    assert(PmRemoveExitedProcesses() == 0 && g_deleted == deleted + __EXIT_BATCH_SIZE + 4);
    g_threadLookupStatus = OS_EOK;
}

// The spawn request: exit_event registers the sending client with gracht and
// gives its handle to PmCreateProcess. Without it no client is registered.
static void
__TestSpawnRequest(void)
{
    struct sys_process_configuration configuration = { 0 };
    SHMTransfer_t                    transfer = __Transfer();
    struct gracht_message            message = { .client = 7 };
    unsigned int                     registered = g_registeredClients;
    unsigned int                     creates = g_creates;

    configuration.environ_block_length = sizeof(g_environment);
    transfer.Token.Options.Scope = GrantTokenScopeRead;
    assert(__ToSysSHMTransfer(&transfer, &configuration.data_buffer) == OS_EOK);
    memcpy(g_storage, g_environment, sizeof(g_environment));

    sys_process_spawn_invocation(&message, "/test", "", &configuration);
    assert(g_response == OS_EOK && g_creates == creates + 1);
    assert(g_registeredClients == registered);
    assert(g_spawnOptions.ExitEvent == ProcessExitEvent_NONE);
    assert(g_spawnOptions.ExitEventClient == GRACHT_CONN_INVALID);

    configuration.exit_event = 1;
    sys_process_spawn_invocation(&message, "/test", "", &configuration);
    assert(g_response == OS_EOK && g_creates == creates + 2);
    assert(g_registeredClients == registered + 1 && g_registeredClient == 7);
    assert(g_spawnOptions.ExitEvent == ProcessExitEvent_REQUESTED);
    assert(g_spawnOptions.ExitEventClient == 7);

    // A client that cannot be registered could never get its event, so the
    // spawn fails before a child exists.
    g_registerFails = true;
    sys_process_spawn_invocation(&message, "/test", "", &configuration);
    assert(g_response == OS_EOOM && g_creates == creates + 2);
    g_registerFails = false;
}

// __ProcessNew copies the request for the event from the spawn options into
// the record, and every record starts with no crash.
static void
__TestProcessRecord(void)
{
    struct ProcessOptions      options = { .ExitEvent = ProcessExitEvent_REQUESTED, .ExitEventClient = 9 };
    struct PEImageLoadContext* loadContext = calloc(1, sizeof(*loadContext));
    OSHandle_t                 handle = { .ID = 96 };
    Process_t*                 process;

    assert(loadContext != NULL);
    assert(__ProcessNew(&options, &handle, loadContext, &process) == OS_EOK);
    assert(process->exit_event == ProcessExitEvent_REQUESTED && process->exit_event_client == 9);
    assert(process->ending == ProcessEnding_EXIT);
    DestroyProcess(process);

    options = (struct ProcessOptions) { .ExitEvent = ProcessExitEvent_NONE, .ExitEventClient = GRACHT_CONN_INVALID };
    loadContext = calloc(1, sizeof(*loadContext));
    assert(loadContext != NULL);
    assert(__ProcessNew(&options, &handle, loadContext, &process) == OS_EOK);
    assert(process->exit_event == ProcessExitEvent_NONE);
    DestroyProcess(process);
}

// The child_exited event: sent once to the spawner when the watcher removes
// the process, never for a process that did not ask, with the crash mark, on
// the removal after the deadline, and harmless when the spawner has ended.
static void
__TestExitEvent(void)
{
    Process_t*   process;
    unsigned int events = g_exitEvents;
    unsigned int deleted;

    // A normal exit. Nothing is sent while the thread runs, one event once it
    // is gone, and nothing more from later passes.
    __AddWatchedProcess(90);
    assert(PmTerminateProcess(90, 3) == OS_EOK);
    assert(PmRemoveExitedProcesses() == 1 && g_exitEvents == events);
    __ThreadsGone();
    assert(g_exitEvents == events + 1);
    assert(g_exitEvent.Server == __crt_get_service_server() && g_exitEvent.Client == 7);
    assert(g_exitEvent.Handle == 90 && g_exitEvent.Principal == 0x40 + 90);
    assert(g_exitEvent.ExitCode == 3 && g_exitEvent.Crashed == 0);
    assert(PmRemoveExitedProcesses() == 0 && g_exitEvents == events + 1);

    // A process that did not ask gets no event.
    __AddProcess(91);
    assert(PmTerminateProcess(91, 0) == OS_EOK);
    __ThreadsGone();
    assert(g_exitEvents == events + 1);

    // A crash: the C library sends the report, then reports EXIT_FAILURE.
    __AddWatchedProcess(92);
    __ReportCrash(92);
    assert(g_crashResponse == OS_EOK);
    assert(PmTerminateProcess(92, EXIT_FAILURE) == OS_EOK);
    __ThreadsGone();
    assert(g_exitEvents == events + 2 && g_exitEvent.Handle == 92);
    assert(g_exitEvent.ExitCode == EXIT_FAILURE && g_exitEvent.Crashed == 1);

    // A crash in an exit handler, after the exit code was reported. The first
    // exit code stays, and the event still says crashed.
    __AddWatchedProcess(93);
    assert(PmTerminateProcess(93, 4) == OS_EOK);
    __ReportCrash(93);
    assert(g_crashResponse == OS_EOK);
    __ThreadsGone();
    assert(g_exitEvents == events + 3 && g_exitEvent.Handle == 93);
    assert(g_exitEvent.ExitCode == 4 && g_exitEvent.Crashed == 1);

    // The thread never ends. The removal after the deadline sends the event.
    process = __AddWatchedProcess(94);
    assert(PmTerminateProcess(94, 6) == OS_EOK);
    process->exit_deadline = (struct timespec) { 0 };
    assert(PmRemoveExitedProcesses() == 0 && g_exitEvents == events + 4);
    assert(g_exitEvent.Handle == 94 && g_exitEvent.ExitCode == 6 && g_exitEvent.Crashed == 0);

    // The spawner has ended, so the send fails. It is tried once and logged
    // once, and the process is still removed and freed.
    deleted = g_deleted;
    __AddWatchedProcess(95);
    assert(PmTerminateProcess(95, 0) == OS_EOK);
    g_exitEventFails = true;
    __ThreadsGone();
    g_exitEventFails = false;
    assert(g_exitEvents == events + 5 && g_exitEvent.Handle == 95 && g_eventWarnings == 1);
    assert(g_deleted == deleted + 1 && PmGetProcessByHandle(95) == NULL);
    assert(PmRemoveExitedProcesses() == 0 && g_exitEvents == events + 5 && g_eventWarnings == 1);
}

int
main(void)
{
    PmInitialize();
    g_stack[1] = CRASH_ADDRESS + 0x10;
    g_logHook = __CountLogLines;
    __TestCrashAfterTerminate();
    __TestShortStacks();
    __TestLookups();
    __TestWatcher();
    // None of the processes above asked for the child_exited event.
    assert(g_exitEvents == 0 && g_eventWarnings == 0);
    __TestSpawnRequest();
    __TestProcessRecord();
    __TestExitEvent();
    assert(g_processes.element_count == 0);
    hashtable_destroy(&g_threadmappings);
    hashtable_destroy(&g_processes);
    hashtable_destroy(&g_processHistory);
    puts("processd exit: crash report after terminate, short stacks, joins, signals, lookups, the exit watcher "
         "and the exit event passed");
    return 0;
}
