// Checks the NVMe controller bring-up and teardown (modules/storage/nvme:
// controller.c, admin.c, worker.c, interrupt.c, namespace.c and queue.c)
// against a model of the controller registers and the admin queue: the
// enable and disable, Identify, the number of queues, the I/O queue pair,
// the namespace scan and the registration of the disks.
//
// The production sources are compiled into this file. Doubles replace the
// DDK (register access, device stages, DMA, interrupts), the event and I/O
// set calls, the filed client, usched, and the storage requests (request.c,
// which nvme_request_test.c checks). Time is a fake clock: a sleep moves it,
// and the model changes CSTS when its delays have passed. An admin wait runs
// the interrupt event's drain when the model has posted a completion, and
// moves the clock to the deadline when it has not.
//
// nvme_recovery_test.c includes this file with NVME_CONTROLLER_TEST_OWN_MAIN
// and NVME_CONTROLLER_TEST_WITH_REQUESTS: it brings its own main, compiles
// the real request.c instead of the request doubles here, and fills the
// hooks (g_ioSubmissionHook and the others) with its I/O queue model.
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// The I/O set types interrupt.c uses. testing/include/ioset.h only declares
// the structure, as the libc header would replace host definitions.
union ioset_data {
    int      iod;
    void*    context;
};
struct ioset_event {
    unsigned int     events;
    union ioset_data data;
};
#define IOSET_ADD 1
#define IOSET_DEL 3
#define IOSETSYN  0x8
int ioset_ctrl(int set, int operation, int descriptor, struct ioset_event* event);
// The host's <event.h> is not the Vali one, so the event call is declared
// here.
#define EVT_RESET_EVENT 0
int eventd(unsigned int initial, unsigned int flags);

#ifndef NVME_QUEUE_SOURCE
#define NVME_QUEUE_SOURCE "../modules/storage/nvme/queue.c"
#endif
#ifndef NVME_CONTROLLER_SOURCE
#define NVME_CONTROLLER_SOURCE "../modules/storage/nvme/controller.c"
#endif
#ifndef NVME_ADMIN_SOURCE
#define NVME_ADMIN_SOURCE "../modules/storage/nvme/admin.c"
#endif
#ifndef NVME_WORKER_SOURCE
#define NVME_WORKER_SOURCE "../modules/storage/nvme/worker.c"
#endif
#ifndef NVME_INTERRUPT_SOURCE
#define NVME_INTERRUPT_SOURCE "../modules/storage/nvme/interrupt.c"
#endif
#ifndef NVME_NAMESPACE_SOURCE
#define NVME_NAMESPACE_SOURCE "../modules/storage/nvme/namespace.c"
#endif
#include NVME_QUEUE_SOURCE
#include NVME_CONTROLLER_SOURCE
#include NVME_ADMIN_SOURCE
#include NVME_WORKER_SOURCE
#include NVME_INTERRUPT_SOURCE
#include NVME_NAMESPACE_SOURCE

#define TEST_DEVICE_ID   17U
#define TEST_BAR0_ID     5U
#define TEST_BAR0_LENGTH 0x4000U
#define TEST_MAX_BUFFERS 8
#define TEST_NAMESPACES  4U
#define TEST_MAX_DISKS   8

/////////////////////////////////////////////////////////////////////////////
// Log.

static char g_log[16384];
static int  g_errors;
static int  g_warnings;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    char    line[512];
    va_list arguments;
    size_t  used = strlen(g_log);

    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (getenv("NVME_TEST_VERBOSE") != NULL) {
        fprintf(stderr, "log %u: %s\n", (unsigned int)level, line);
    }
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
    snprintf(g_log + used, sizeof(g_log) - used, "%s\n", line);
}

/////////////////////////////////////////////////////////////////////////////
// The fake clock and usched.

static uint64_t          g_nowUs;
// Extra time each sleep lasts, as a busy system can sleep longer than asked.
static uint64_t          g_sleepOvershootUs;
// How many of the next usched_deadline_after_us calls fail, as when the
// monotonic clock cannot be read.
static int               g_deadlineFailures;
static bool              g_locked;
static struct usched_mtx g_lock;

// The model's delays apply on the clock, so it runs before every register
// read. Declared here, defined with the model below.
static void __ModelAdvance(void);

// The fake clock is the monotonic clock, the clock of the usched waits.
uint64_t
DDKGetTimeUs(
    _In_ enum OSTimeSource source)
{
    assert(source == OSTimeSource_MONOTONIC);
    return g_nowUs;
}

int
usched_deadline_after_us(
    _In_  uint64_t         microseconds,
    _Out_ struct timespec* until)
{
    uint64_t deadline = g_nowUs + microseconds;

    assert(until != NULL);
    if (g_deadlineFailures > 0) {
        g_deadlineFailures--;
        errno = EIO;
        return -1;
    }
    until->tv_sec = (time_t)(deadline / 1000000U);
    until->tv_nsec = (long)((deadline % 1000000U) * 1000U);
    return 0;
}

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    (void)mutex;
    (void)type;
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    assert(mutex == &g_lock && !g_locked);
    g_locked = true;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    assert(mutex == &g_lock && g_locked);
    g_locked = false;
}

// Every sleep is a poll of CSTS, and must not hold the module lock.
int
usched_job_sleep_us(
    _In_ uint64_t microseconds)
{
    assert(!g_locked);
    g_nowUs += microseconds + g_sleepOvershootUs;
    __ModelAdvance();
    return 0;
}

void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }
// Counts the wake-ups of the worker condition.
static int g_notifies;
void usched_cnd_notify_all(struct usched_cnd* condition) { (void)condition; g_notifies++; }
uuid_t usched_job_queue(usched_task_fn entry, void* argument) { (void)entry; (void)argument; return 1; }
int usched_job_join(uuid_t job, int* exitCode) { (void)job; (void)exitCode; return 0; }

/////////////////////////////////////////////////////////////////////////////
// The controller model.

static NvmeController_t g_controller;
static BusDevice_t      g_device;

static uint64_t g_cap;
static uint32_t g_vs;
static uint32_t g_cc;
static uint32_t g_csts;
static uint32_t g_aqa;
static uint64_t g_asq;
static uint64_t g_acq;
static int      g_intmcWrites;

// How the model behaves. CSTS.RDY follows CC.EN g_readyDelayUs after the
// write, unless the controller is stuck in one state.
static uint64_t g_readyDelayUs;
static bool     g_readyStuckOn;
static bool     g_readyNeverSets;
static bool     g_fatalOnEnable;
static uint64_t g_readyChangeAt;
static uint32_t g_readyTarget;
static uint64_t g_shutdownDelayUs;
static bool     g_shutdownNever;
static uint64_t g_shutdownAt;
static bool     g_shutdownPending;

// The admin queue as the controller sees it.
static uint16_t g_modelSubmissionHead;
static uint16_t g_modelCompletionTail;
static uint16_t g_modelPhase;
static bool     g_identifyLost;
static uint16_t g_identifyStatusCode;
static uint16_t g_identifyStatusType;
// Post a completion with another command ID, and a failed status, before
// the real one.
static bool     g_strayCompletion;
static NvmeIdentifyController_t g_identifyData;
static int      g_commandsTaken;
static uint32_t g_completionDoorbell;

// Set Features (Number of Queues): what the driver asked for, what the
// model grants (as the result field, counted from zero) and the status.
static uint32_t g_queuesAsked;
static uint32_t g_queuesGranted;
static uint16_t g_setFeaturesStatusCode;
// Create I/O Completion and Submission Queue: the commands as received and
// their status. The submission queue needs its completion queue first.
static NvmeCommand_t g_createCompletion;
static NvmeCommand_t g_createSubmission;
static bool          g_completionQueueCreated;
static uint16_t      g_createCompletionStatusCode;
static uint16_t      g_createSubmissionStatusCode;
// The asynchronous events: the configuration the driver set, the
// Asynchronous Event Request the model holds (UINT32_MAX for none), and the
// log pages it reads. g_eventStatusCode makes the configuration fail.
static uint32_t g_asyncConfig;
static int      g_asyncConfigs;
static int      g_asyncConfigAt;
static uint16_t g_eventConfigStatusCode;
static uint32_t g_eventCommandId;
static int      g_eventsRequested;
static int      g_eventRequestedAt;
// An event the model reports as soon as the next request arrives, UINT32_MAX
// for none.
static uint32_t g_queuedEvent;
static _Alignas(4096) uint8_t g_logPages[256][4096];
static int      g_logReads[256];
static uint32_t g_logCdw10[256];
static uint32_t g_logNamespace[256];
static NvmeCommand_t g_lastLogRead;
// The next Get Log Page never completes.
static bool          g_logPageLost;

// The namespaces of the model by NSID, and the active namespace list.
static NvmeIdentifyNamespace_t g_namespaceData[TEST_NAMESPACES + 1];
static uint32_t                g_activeList[NVME_ACTIVE_NAMESPACE_LIST_LENGTH];

// Hooks for nvme_recovery_test.c, NULL here.
// - g_ioSubmissionHook: the I/O submission doorbell was written.
// - g_abortHook: the model got an Abort for this CID. It returns the result
//   field of the Abort's completion, or UINT32_MAX for an Abort that never
//   completes.
// - g_eventHook: the interrupt event runs (after the admin drain).
// - g_tickHook: the worker waited one scan interval. NULL ends the worker.
// - g_idleHook: the worker waits without a timer. NULL ends the worker.
// - g_disableHook: CC.EN was cleared.
static void     (*g_ioSubmissionHook)(uint32_t tail);
static uint32_t (*g_abortHook)(uint16_t commandId);
static void     (*g_eventHook)(void);
static void     (*g_tickHook)(void);
static void     (*g_idleHook)(void);
static void     (*g_disableHook)(void);
static uint32_t g_ioCompletionDoorbell;
static int      g_scanWaits;
static int      g_idleWaits;

// Order of the steps that matter for the bring-up: a counter value each.
static int g_sequence;
static int g_startedAt;
// The last time CSTS.RDY went from 0 to 1, and from 1 to 0. Requests in
// flight may only end once the controller has stopped.
static int g_readySetAt;
static int g_readyClearedAt;
// The first DeviceStop and the first DMAFree of a buffer. Bus mastering must
// be off before any queue memory is freed.
static int g_stoppedAt;
static int g_firstFreeAt;
static int g_interruptsEnabledAt;
static int g_enableWrittenAt;
static int g_writesOfCc;

static void
__ModelAdvance(void)
{
    if (g_readyChangeAt != UINT64_MAX && g_nowUs >= g_readyChangeAt) {
        if ((g_csts & NVME_CSTS_RDY) && !g_readyTarget) {
            g_readyClearedAt = ++g_sequence;
        }
        if (!(g_csts & NVME_CSTS_RDY) && g_readyTarget) {
            g_readySetAt = ++g_sequence;
        }
        g_csts = (g_csts & ~NVME_CSTS_RDY) | g_readyTarget;
        g_readyChangeAt = UINT64_MAX;
    }
    if (g_shutdownPending && g_nowUs >= g_shutdownAt) {
        g_csts = (g_csts & ~NVME_CSTS_SHST_MASK) | NVME_CSTS_SHST_COMPLETE;
        g_shutdownPending = false;
    }
}

static void
__ModelWriteConfiguration(
    _In_ uint32_t value)
{
    uint32_t previous = g_cc;

    g_cc = value;
    g_writesOfCc++;
    if ((value & NVME_CC_EN) && !(previous & NVME_CC_EN)) {
        g_enableWrittenAt = ++g_sequence;
        if (g_fatalOnEnable) {
            g_csts |= NVME_CSTS_CFS;
        } else if (!g_readyNeverSets) {
            g_readyTarget = NVME_CSTS_RDY;
            g_readyChangeAt = g_nowUs + g_readyDelayUs;
        }
    }
    if (!(value & NVME_CC_EN) && (previous & NVME_CC_EN)) {
        // A disable also ends a shutdown and the fatal state, and deletes
        // the queues: the admin queue starts over at the next enable.
        g_shutdownPending = false;
        g_modelSubmissionHead = 0;
        g_modelCompletionTail = 0;
        g_modelPhase = 1;
        g_completionQueueCreated = false;
        g_eventCommandId = UINT32_MAX;
        if (g_disableHook != NULL) {
            g_disableHook();
        }
        if (!g_readyStuckOn) {
            g_readyTarget = 0;
            g_readyChangeAt = g_nowUs + g_readyDelayUs;
            g_csts &= ~(NVME_CSTS_CFS | NVME_CSTS_SHST_MASK);
        }
    }
    if ((value & NVME_CC_SHN_MASK) == NVME_CC_SHN_NORMAL && !(previous & NVME_CC_SHN_MASK) && !g_shutdownNever) {
        g_shutdownPending = true;
        g_shutdownAt = g_nowUs + g_shutdownDelayUs;
    }
}

// Posts one admin completion entry.
static void
__ModelPostCompletion(
    _In_ uint16_t commandId,
    _In_ uint32_t result,
    _In_ uint16_t statusType,
    _In_ uint16_t statusCode)
{
    NvmeCompletion_t* completions = (NvmeCompletion_t*)(uintptr_t)g_acq;
    NvmeCompletion_t* entry = &completions[g_modelCompletionTail];

    entry->Result = result;
    entry->SubmissionHead = g_modelSubmissionHead;
    entry->SubmissionQueueId = 0;
    entry->CommandId = commandId;
    entry->Status = (uint16_t)((statusType << 9) | (statusCode << 1) | g_modelPhase);
    g_modelCompletionTail = (uint16_t)((g_modelCompletionTail + 1U) % ((g_aqa >> 16) + 1U));
    if (g_modelCompletionTail == 0) {
        g_modelPhase ^= 1U;
    }
}

// Runs one admin command other than Identify Controller.
static void
__ModelOtherCommand(
    _In_ NvmeCommand_t* command)
{
    uint16_t statusCode = 0;
    uint32_t result = 0;

    assert((command->Prp1 % NVME_PAGE_SIZE) == 0);
    switch (command->Opcode) {
        case NVME_ADMIN_SET_FEATURES:
            assert(command->NamespaceId == 0);
            if (command->Cdw10 == NVME_FEATURE_ASYNC_EVENT_CONFIGURATION) {
                g_asyncConfig = command->Cdw11;
                g_asyncConfigs++;
                g_asyncConfigAt = ++g_sequence;
                statusCode = g_eventConfigStatusCode;
                break;
            }
            assert(command->Cdw10 == NVME_FEATURE_NUMBER_OF_QUEUES);
            g_queuesAsked = command->Cdw11;
            result = g_queuesGranted;
            statusCode = g_setFeaturesStatusCode;
            break;
        case NVME_ADMIN_ASYNC_EVENT_REQUEST:
            // Held until the test posts an event (__ModelPostEvent). Only one
            // is ever at the model.
            assert(g_eventCommandId == UINT32_MAX && command->CommandId == NVME_ASYNC_EVENT_COMMAND_ID);
            g_eventCommandId = command->CommandId;
            g_eventsRequested++;
            g_eventRequestedAt = ++g_sequence;
            if (g_queuedEvent != UINT32_MAX) {
                result = g_queuedEvent;
                g_queuedEvent = UINT32_MAX;
                g_eventCommandId = UINT32_MAX;
                break;
            }
            return;
        case NVME_ADMIN_GET_LOG_PAGE: {
            uint32_t logId = command->Cdw10 & 0xFFU;
            uint32_t bytes = ((((command->Cdw10 >> 16) & 0xFFFFU) | ((command->Cdw11 & 0xFFFFU) << 16)) + 1U) * 4U;

            assert(bytes <= 4096 && (command->Cdw10 & NVME_LOG_PAGE_RAE) == 0);
            if (g_logPageLost) {
                g_logPageLost = false;
                return;
            }
            memcpy((void*)(uintptr_t)command->Prp1, g_logPages[logId], bytes);
            g_logReads[logId]++;
            g_logCdw10[logId] = command->Cdw10;
            g_logNamespace[logId] = command->NamespaceId;
            g_lastLogRead = *command;
            break;
        }
        case NVME_ADMIN_CREATE_IO_COMPLETION_QUEUE:
            g_createCompletion = *command;
            statusCode = g_createCompletionStatusCode;
            g_completionQueueCreated = statusCode == 0;
            break;
        case NVME_ADMIN_CREATE_IO_SUBMISSION_QUEUE:
            assert(g_completionQueueCreated);
            g_createSubmission = *command;
            statusCode = g_createSubmissionStatusCode;
            break;
        case NVME_ADMIN_ABORT:
            assert(g_abortHook != NULL && (command->Cdw10 & 0xFFFFU) == NVME_IO_QUEUE_ID);
            result = g_abortHook((uint16_t)(command->Cdw10 >> 16));
            if (result == UINT32_MAX) {
                return;
            }
            break;
        case NVME_ADMIN_IDENTIFY:
            if (command->Cdw10 == NVME_IDENTIFY_CNS_ACTIVE_NAMESPACES) {
                assert(command->NamespaceId == 0);
                memcpy((void*)(uintptr_t)command->Prp1, g_activeList, sizeof(g_activeList));
            } else {
                assert(command->Cdw10 == NVME_IDENTIFY_CNS_NAMESPACE);
                assert(command->NamespaceId != 0 && command->NamespaceId <= TEST_NAMESPACES);
                memcpy((void*)(uintptr_t)command->Prp1, &g_namespaceData[command->NamespaceId],
                       sizeof(NvmeIdentifyNamespace_t));
            }
            break;
        default:
            fprintf(stderr, "admin command 0x%x\n", command->Opcode);
            abort();
    }
    __ModelPostCompletion(command->CommandId, result, 0, statusCode);
}

// Completes the model's Asynchronous Event Request with an event (DW0) or a
// failed status, as the controller does.
static void
__ModelPostEvent(
    _In_ uint32_t result,
    _In_ uint16_t statusType,
    _In_ uint16_t statusCode)
{
    assert(g_eventCommandId != UINT32_MAX);
    __ModelPostCompletion((uint16_t)g_eventCommandId, result, statusType, statusCode);
    g_eventCommandId = UINT32_MAX;
}

// Runs the admin commands up to the new tail. Identify Controller copies the
// model's Identify data into the command's PRP1 page.
static void
__ModelSubmissionDoorbell(
    _In_ uint32_t tail)
{
    NvmeCommand_t*    submissions = (NvmeCommand_t*)(uintptr_t)g_asq;
    NvmeCompletion_t* completions = (NvmeCompletion_t*)(uintptr_t)g_acq;
    uint32_t          depth = (g_aqa & 0xFFFU) + 1U;

    assert((g_cc & NVME_CC_EN) && (g_csts & NVME_CSTS_RDY));
    assert(tail < depth);
    while (g_modelSubmissionHead != tail) {
        NvmeCommand_t*    command = &submissions[g_modelSubmissionHead];
        NvmeCompletion_t* entry;

        g_modelSubmissionHead = (uint16_t)((g_modelSubmissionHead + 1U) % depth);
        g_commandsTaken++;
        assert(command->Opcode == NVME_ADMIN_ASYNC_EVENT_REQUEST || command->CommandId != NVME_ASYNC_EVENT_COMMAND_ID);
        if (command->Opcode != NVME_ADMIN_IDENTIFY || command->Cdw10 != NVME_IDENTIFY_CNS_CONTROLLER) {
            __ModelOtherCommand(command);
            continue;
        }
        assert(command->NamespaceId == 0 && (command->Prp1 % NVME_PAGE_SIZE) == 0);
        if (g_identifyLost) {
            continue;
        }
        memcpy((void*)(uintptr_t)command->Prp1, &g_identifyData, sizeof(g_identifyData));

        if (g_strayCompletion) {
            entry = &completions[g_modelCompletionTail];
            entry->Result = 0;
            entry->SubmissionHead = g_modelSubmissionHead;
            entry->SubmissionQueueId = 0;
            entry->CommandId = (uint16_t)(command->CommandId + 1000U);
            entry->Status = (uint16_t)((0x02U << 1) | g_modelPhase);
            g_modelCompletionTail = (uint16_t)((g_modelCompletionTail + 1U) % ((g_aqa >> 16) + 1U));
            if (g_modelCompletionTail == 0) {
                g_modelPhase ^= 1U;
            }
        }

        entry = &completions[g_modelCompletionTail];
        entry->Result = 0;
        entry->SubmissionHead = g_modelSubmissionHead;
        entry->SubmissionQueueId = 0;
        entry->CommandId = command->CommandId;
        entry->Status = (uint16_t)((g_identifyStatusType << 9) | (g_identifyStatusCode << 1) | g_modelPhase);
        g_modelCompletionTail = (uint16_t)((g_modelCompletionTail + 1U) % ((g_aqa >> 16) + 1U));
        if (g_modelCompletionTail == 0) {
            g_modelPhase ^= 1U;
        }
    }
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    assert(ioSpace == &g_controller.Registers && length == sizeof(uint32_t));
    __ModelAdvance();
    switch (offset) {
        case NVME_REG_CAP:      return (uint32_t)g_cap;
        case NVME_REG_CAP + 4U: return (uint32_t)(g_cap >> 32);
        case NVME_REG_VS:       return g_vs;
        case NVME_REG_CC:       return g_cc;
        case NVME_REG_CSTS:     return g_csts;
        default:
            fprintf(stderr, "read of register 0x%zx\n", offset);
            abort();
    }
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    assert(ioSpace == &g_controller.Registers && length == sizeof(uint32_t));
    switch (offset) {
        case NVME_REG_CC:       __ModelWriteConfiguration((uint32_t)value); break;
        case NVME_REG_AQA:      g_aqa = (uint32_t)value; break;
        case NVME_REG_ASQ:      g_asq = (g_asq & ~0xFFFFFFFFULL) | (uint32_t)value; break;
        case NVME_REG_ASQ + 4U: g_asq = (g_asq & 0xFFFFFFFFULL) | ((uint64_t)value << 32); break;
        case NVME_REG_ACQ:      g_acq = (g_acq & ~0xFFFFFFFFULL) | (uint32_t)value; break;
        case NVME_REG_ACQ + 4U: g_acq = (g_acq & 0xFFFFFFFFULL) | ((uint64_t)value << 32); break;
        case NVME_REG_INTMC:    g_intmcWrites++; break;
        case NVME_REG_DOORBELLS:      __ModelSubmissionDoorbell((uint32_t)value); break;
        case NVME_REG_DOORBELLS + 4U: g_completionDoorbell = (uint32_t)value; break;
        case NVME_REG_DOORBELLS + 8U:
            assert(g_ioSubmissionHook != NULL);
            g_ioSubmissionHook((uint32_t)value);
            break;
        case NVME_REG_DOORBELLS + 12U: g_ioCompletionDoorbell = (uint32_t)value; break;
        default:
            fprintf(stderr, "write of register 0x%zx\n", offset);
            abort();
    }
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Device stages, resources and DMA.

static bool                g_registersMapped;
static enum DeviceStage    g_stages[16];
static int                 g_stageCount;
static int                 g_contexts;
static int                 g_buffers;
static int                 g_allocations;
static bool                g_failFree;

struct DMAContext {
    int Unused;
};
struct DMABuffer {
    void*             Data;
    struct DMASegment Segment;
};
static struct DMAContext g_context;

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    assert(device == TEST_DEVICE_ID);
    memset(resources, 0, sizeof(*resources));
    resources->Count = 1;
    resources->Registers[0].Id = TEST_BAR0_ID;
    resources->Registers[0].Type = DeviceIoMemoryBased;
    resources->Registers[0].Access.Memory.Length = TEST_BAR0_LENGTH;
    return OS_EOK;
}

oserr_t
DeviceSetStage(
    _In_ uuid_t           device,
    _In_ enum DeviceStage stage)
{
    assert(device == TEST_DEVICE_ID && g_stageCount < 16);
    g_stages[g_stageCount++] = stage;
    if (stage == DeviceStart) {
        g_startedAt = ++g_sequence;
    }
    if (stage == DeviceStop && g_stoppedAt == 0) {
        g_stoppedAt = ++g_sequence;
    }
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _InOut_ DeviceIo_t* ioSpace)
{
    assert(ioSpace->Id == TEST_BAR0_ID && !g_registersMapped);
    g_registersMapped = true;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _InOut_ DeviceIo_t* ioSpace)
{
    assert(ioSpace->Id == TEST_BAR0_ID && g_registersMapped);
    g_registersMapped = false;
    return OS_EOK;
}

oserr_t
DMAOpen(
    _In_    uuid_t              device,
    _In_    uint64_t            addressLimit,
    _InOut_ struct DMAContext** contextOut)
{
    assert(device == TEST_DEVICE_ID && *contextOut == NULL);
    g_contexts++;
    *contextOut = &g_context;
    return OS_EOK;
}

oserr_t
DMAClose(
    _InOut_ struct DMAContext** context)
{
    assert(*context == &g_context && g_buffers == 0);
    g_contexts--;
    *context = NULL;
    return OS_EOK;
}

oserr_t
DMAAllocate(
    _In_    struct DMAContext*            context,
    _In_    const struct DMARequirements* requirements,
    _InOut_ struct DMABuffer**            bufferOut)
{
    struct DMABuffer* buffer;
    size_t            length;

    assert(context == &g_context && *bufferOut == NULL);
    assert(requirements->Contiguous && requirements->Alignment == NVME_PAGE_SIZE);
    assert(requirements->Length > 0 && requirements->Length <= 64U * 1024U);
    length = (requirements->Length + NVME_PAGE_SIZE - 1U) & ~((size_t)NVME_PAGE_SIZE - 1U);
    buffer = calloc(1, sizeof(*buffer));
    assert(buffer != NULL);
    buffer->Data = aligned_alloc(NVME_PAGE_SIZE, length);
    assert(buffer->Data != NULL);
    memset(buffer->Data, 0, length);
    buffer->Segment.Address = (uint64_t)(uintptr_t)buffer->Data;
    buffer->Segment.Length = length;
    g_buffers++;
    g_allocations++;
    *bufferOut = buffer;
    return OS_EOK;
}

void*
DMABufferData(
    _In_ const struct DMABuffer* buffer)
{
    return buffer->Data;
}

size_t
DMABufferSize(
    _In_ const struct DMABuffer* buffer)
{
    return (size_t)buffer->Segment.Length;
}

const struct DMASegment*
DMABufferSegments(
    _In_  const struct DMABuffer* buffer,
    _Out_ uint32_t*               countOut)
{
    *countOut = 1;
    return &buffer->Segment;
}

oserr_t
DMAFree(
    _InOut_ struct DMABuffer** buffer)
{
    if (*buffer == NULL) {
        return OS_EOK;
    }
    if (g_firstFreeAt == 0) {
        g_firstFreeAt = ++g_sequence;
    }
    if (g_failFree) {
        return OS_EUNKNOWN;
    }
    free((*buffer)->Data);
    free(*buffer);
    *buffer = NULL;
    g_buffers--;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// Interrupts, the event and the I/O set.

static uint32_t g_vectorsGranted;
static uint32_t g_interruptMode;
static bool     g_vectorsAllocated;
static bool     g_vectorsEnabled;
static uint32_t g_handlersSet;

void
DeviceInterruptInitialize(
    _Out_ DeviceInterrupt_t* interrupt,
    _In_  Device_t*          device)
{
    assert(device == &g_device.Base);
    memset(interrupt, 0, sizeof(*interrupt));
}

oserr_t
DeviceInterruptAllocatePci(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           min,
    _In_    uint32_t           optimal,
    _In_    uint32_t           modes,
    _Out_   uint32_t*          countOut)
{
    // MSI-X with MSI as the fallback, never INTx.
    assert(min == 1 && optimal == 2);
    assert(modes == (INTERRUPT_STRATEGY_MSIX | INTERRUPT_STRATEGY_MSI));
    assert(!g_vectorsAllocated);
    g_vectorsAllocated = true;
    g_handlersSet = 0;
    interrupt->Count = g_vectorsGranted;
    *countOut = g_vectorsGranted;
    return OS_EOK;
}

uint32_t
DeviceInterruptGetPciMode(
    _In_ const DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    return g_interruptMode;
}

oserr_t
DeviceInterruptSetDescriptor(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    int                descriptor)
{
    assert(index < interrupt->Count && descriptor == 42);
    return OS_EOK;
}

oserr_t
DeviceInterruptSetHandler(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    InterruptHandler_t handler)
{
    assert(index < interrupt->Count && handler != NULL);
    g_handlersSet |= 1U << index;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddIoResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    DeviceIo_t*        ioSpace)
{
    assert(index < interrupt->Count && ioSpace == &g_controller.Registers);
    return OS_EOK;
}

oserr_t
DeviceInterruptAddMemoryResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    uintptr_t          address,
    _In_    size_t             length,
    _In_    unsigned int       flags)
{
    assert(index < interrupt->Count && address == (uintptr_t)&g_controller.InterruptResource);
    assert(length == sizeof(NvmeInterruptResource_t) && flags == 0);
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    // Every vector needs its handler before delivery starts.
    assert(g_handlersSet == (1U << interrupt->Count) - 1U);
    g_vectorsEnabled = true;
    g_interruptsEnabledAt = ++g_sequence;
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    g_vectorsAllocated = false;
    g_vectorsEnabled = false;
    return OS_EOK;
}

static int g_events;

int eventd(unsigned int initial, unsigned int flags) { (void)initial; (void)flags; g_events++; return 42; }
int close(int descriptor) { assert(descriptor == 42); g_events--; return 0; }
int ioctl(int descriptor, unsigned long request, ...) { (void)descriptor; (void)request; return 0; }
int ioset_ctrl(int set, int operation, int descriptor, struct ioset_event* event)
{
    assert(descriptor == 42 && event->data.context == (void*)(uintptr_t)TEST_DEVICE_ID);
    (void)set;
    (void)operation;
    return 0;
}
gracht_server_t* __crt_get_module_server(void) { return NULL; }
int gracht_server_get_aio_handle(gracht_server_t* server) { (void)server; return 3; }

// The interrupt event: drains the admin queue when the model has posted a
// completion. A removal arriving during the wait is simulated by
// g_removeDuringWait.
static bool g_removeDuringWait;
// The removal arrives together with the completion of this admin command,
// counted from 1. 0 for none.
static int g_removeWithCommand;

int
usched_cnd_timedwait(
    _In_ struct usched_cnd*              condition,
    _In_ struct usched_mtx*              mutex,
    _In_ const struct timespec *restrict until)
{
    (void)condition;
    assert(mutex == &g_lock && g_locked && until != NULL);
    if (g_removeDuringWait) {
        g_controller.State = NvmeControllerRemoving;
        return 0;
    }
    NvmeAdminHandleCompletions(&g_controller);
    if (g_eventHook != NULL) {
        g_eventHook();
    }
    NvmeInterruptUnmask(&g_controller);
    if (g_controller.AdminCommand.State == NvmeAdminCommandCompleted) {
        if (g_removeWithCommand != 0 && g_commandsTaken == g_removeWithCommand) {
            g_controller.State = NvmeControllerRemoving;
        }
        return 0;
    }
    g_nowUs = (uint64_t)until->tv_sec * 1000000U + (uint64_t)until->tv_nsec / 1000U;

    // Without an admin command the worker waits one scan interval.
    if (g_controller.AdminCommand.State != NvmeAdminCommandWaiting) {
        g_scanWaits++;
        if (g_tickHook != NULL) {
            g_tickHook();
        } else {
            g_controller.State = NvmeControllerRemoving;
        }
    }
    errno = ETIME;
    return -1;
}

// The worker waits without a timer only while nothing is in flight. Only a
// notification ends this wait: an event reported, the first command in
// flight or the removal. Until one comes the idle hook runs again, as more
// happens during the same wait. A hook that sets the removal stands in for
// NvmeWorkerStop, which notifies.
void
usched_cnd_wait(
    _In_ struct usched_cnd* condition,
    _In_ struct usched_mtx* mutex)
{
    int notifies = g_notifies;

    (void)condition;
    assert(mutex == &g_lock && g_locked);
    g_idleWaits++;

    // A completion that is already in the admin queue raises the interrupt
    // event, and an event it reports must wake the worker.
    NvmeAdminHandleCompletions(&g_controller);
    while (g_controller.State == NvmeControllerReady && g_notifies == notifies) {
        if (g_idleHook == NULL) {
            g_controller.State = NvmeControllerRemoving;
            break;
        }
        g_idleHook();
    }
}

/////////////////////////////////////////////////////////////////////////////
// The namespace list locks, the filed client and the storage requests.

// The test is single threaded, so the list locks only need to exist.
void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

static int    g_clientStorage;
static uuid_t g_registered[TEST_MAX_DISKS];
static int    g_registerCount;
static uuid_t                             g_unregistered[TEST_MAX_DISKS];
static enum sys_storage_unregister_reason g_unregisterReasons[TEST_MAX_DISKS];
static int                                g_unregisterCount;

gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)&g_clientStorage; }
uuid_t OSServiceGetFile(void) { return 0x77; }
int __crt_get_server_iod(void) { return 9; }
uuid_t GetNativeHandle(int iod) { assert(iod == 9); return 0x4242; }
int gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)context;
    assert(client == GetGrachtClient());
    return 0;
}

int
sys_storage_register(
    gracht_client_t*               client,
    struct gracht_message_context* context,
    const uuid_t                   driverId,
    const uuid_t                   deviceId,
    const enum sys_storage_flags   flags)
{
    (void)context;
    (void)flags;
    assert(client == GetGrachtClient() && driverId == 0x4242 && g_registerCount < TEST_MAX_DISKS);
    // filed may ask for the disk at once, so the controller must be ready
    // when the worker releases the lock. Here it is checked that the lock
    // is still held and nothing waits after the registration.
    assert(g_locked);
    g_registered[g_registerCount++] = deviceId;
    return 0;
}

int
sys_storage_unregister(
    gracht_client_t*                         client,
    struct gracht_message_context*           context,
    const uuid_t                             driverId,
    const uuid_t                             deviceId,
    const enum sys_storage_unregister_reason reason)
{
    (void)context;
    assert(client == GetGrachtClient() && driverId == 0x4242);
    assert(g_unregisterCount < TEST_MAX_DISKS);
    g_unregisterReasons[g_unregisterCount] = reason;
    g_unregistered[g_unregisterCount++] = deviceId;
    return 0;
}

// request.c is checked by nvme_request_test.c. Here only the calls are
// counted, with the order of the end of the requests in flight.
static int g_limitsSet;
static int g_requestEnds;
static int g_requestsEndedAt;
static int g_requestsKept;

#ifndef NVME_CONTROLLER_TEST_WITH_REQUESTS
bool
NvmeRequestUsesNamespace(
    _In_ NvmeController_t* controller,
    _In_ NvmeNamespace_t*  ns)
{
    (void)controller;
    (void)ns;
    return false;
}

uint16_t
NvmeRequestCommandsInFlight(
    _In_ NvmeController_t* controller)
{
    uint16_t count = 0;

    for (uint16_t i = 0; i < NVME_IO_QUEUE_DEPTH_MAXIMUM; i++) {
        count += controller->Slots[i].State == NvmeSlotBusy ? 1U : 0U;
    }
    return count;
}

void
NvmeRequestSetLimits(
    _In_ NvmeController_t* controller)
{
    assert(controller == &g_controller);
    g_limitsSet++;
}

oserr_t
NvmeRequestEndAll(
    _In_ NvmeController_t* controller,
    _In_ oserr_t           result)
{
    assert(controller == &g_controller && result == OS_ECANCELLED);
    g_requestEnds++;
    if (g_requestsEndedAt == 0) {
        g_requestsEndedAt = ++g_sequence;
    }
    return OS_EOK;
}

void
NvmeRequestFailKept(
    _In_ NvmeController_t* controller)
{
    assert(controller == &g_controller && controller->State == NvmeControllerUnresponsive);
    g_requestsKept++;
}
#endif //!NVME_CONTROLLER_TEST_WITH_REQUESTS

/////////////////////////////////////////////////////////////////////////////
// Cases.

static void
__SetIdentifyString(
    _Out_ uint8_t*    field,
    _In_  size_t      length,
    _In_  const char* text)
{
    memset(field, ' ', length);
    memcpy(field, text, strlen(text));
}

static void
__Reset(void)
{
    // CAP: MQES 63, TO 2 (1 s), DSTRD 0, the NVM command set, MPSMIN 0.
    g_cap = 63ULL | (2ULL << 24) | (1ULL << 37);
    g_vs = 0x00010400;
    g_cc = 0;
    g_csts = 0;
    g_aqa = 0;
    g_asq = 0;
    g_acq = 0;
    g_intmcWrites = 0;
    g_readyDelayUs = 3000;
    g_readyStuckOn = false;
    g_readyNeverSets = false;
    g_fatalOnEnable = false;
    g_readyChangeAt = UINT64_MAX;
    g_shutdownDelayUs = 2000;
    g_shutdownNever = false;
    g_shutdownPending = false;
    g_modelSubmissionHead = 0;
    g_modelCompletionTail = 0;
    g_modelPhase = 1;
    g_identifyLost = false;
    g_identifyStatusCode = 0;
    g_identifyStatusType = 0;
    g_strayCompletion = false;
    g_removeWithCommand = 0;
    g_ioSubmissionHook = NULL;
    g_abortHook = NULL;
    g_eventHook = NULL;
    g_tickHook = NULL;
    g_idleHook = NULL;
    g_disableHook = NULL;
    g_ioCompletionDoorbell = UINT32_MAX;
    g_scanWaits = 0;
    g_idleWaits = 0;
    g_notifies = 0;
    g_queuesAsked = UINT32_MAX;
    g_queuesGranted = 0;
    g_asyncConfig = UINT32_MAX;
    g_asyncConfigs = 0;
    g_asyncConfigAt = 0;
    g_eventConfigStatusCode = 0;
    g_eventCommandId = UINT32_MAX;
    g_queuedEvent = UINT32_MAX;
    g_eventsRequested = 0;
    g_eventRequestedAt = 0;
    memset(g_logPages, 0, sizeof(g_logPages));
    memset(g_logReads, 0, sizeof(g_logReads));
    memset(g_logCdw10, 0, sizeof(g_logCdw10));
    g_logPageLost = false;
    memset(g_logNamespace, 0, sizeof(g_logNamespace));
    memset(&g_lastLogRead, 0, sizeof(g_lastLogRead));
    g_setFeaturesStatusCode = 0;
    memset(&g_createCompletion, 0, sizeof(g_createCompletion));
    memset(&g_createSubmission, 0, sizeof(g_createSubmission));
    g_completionQueueCreated = false;
    g_createCompletionStatusCode = 0;
    g_createSubmissionStatusCode = 0;
    g_registerCount = 0;
    g_unregisterCount = 0;
    g_limitsSet = 0;
    g_requestEnds = 0;
    g_requestsEndedAt = 0;
    g_requestsKept = 0;
    g_readySetAt = 0;
    g_readyClearedAt = 0;
    g_sleepOvershootUs = 0;
    g_stoppedAt = 0;
    g_firstFreeAt = 0;
    g_commandsTaken = 0;
    g_completionDoorbell = UINT32_MAX;
    g_sequence = 0;
    g_startedAt = 0;
    g_interruptsEnabledAt = 0;
    g_enableWrittenAt = 0;
    g_writesOfCc = 0;
    g_stageCount = 0;
    g_allocations = 0;
    g_failFree = false;
    g_vectorsGranted = 2;
    g_interruptMode = INTERRUPT_STRATEGY_MSIX;
    g_removeDuringWait = false;
    g_nowUs = 1000000;
    g_deadlineFailures = 0;
    g_log[0] = '\0';
    g_errors = 0;
    g_warnings = 0;

    memset(&g_identifyData, 0, sizeof(g_identifyData));
    g_identifyData.VendorId = 0x1b36;
    __SetIdentifyString(g_identifyData.SerialNumber, sizeof(g_identifyData.SerialNumber), "vali-nvme-01");
    __SetIdentifyString(g_identifyData.ModelNumber, sizeof(g_identifyData.ModelNumber), "QEMU NVMe Ctrl");
    __SetIdentifyString(g_identifyData.FirmwareRevision, sizeof(g_identifyData.FirmwareRevision), "9.1.0");
    g_identifyData.MaximumTransferSize = 7;
    g_identifyData.SubmissionEntrySizes = 0x66;
    g_identifyData.CompletionEntrySizes = 0x44;
    g_identifyData.NamespaceCount = 256;
    g_identifyData.OptionalCommands = 0x15d;
    g_identifyData.VolatileWriteCache = 0x7;
    g_identifyData.EntryLatency = 0;
    g_identifyData.AsyncEventsSupported = NVME_ASYNC_EVENT_NAMESPACE_NOTICES;

    // One namespace of 512-byte sectors.
    memset(g_namespaceData, 0, sizeof(g_namespaceData));
    memset(g_activeList, 0, sizeof(g_activeList));
    g_activeList[0] = 1;
    g_namespaceData[1].Size = 131072;
    g_namespaceData[1].Formats[0].DataShift = 9;

    memset(&g_device, 0, sizeof(g_device));
    g_device.Base.Id = TEST_DEVICE_ID;
    g_device.Base.Kind = DeviceDescriptionBus;
    g_device.Base.Length = sizeof(BusDevice_t);
    g_device.Type = BusTypePci;
    g_device.IoSpaces[0].Id = TEST_BAR0_ID;

    memset(&g_controller, 0, sizeof(g_controller));
    g_controller.Device = &g_device;
    g_controller.Lock = &g_lock;
    g_controller.State = NvmeControllerStarting;
    g_controller.WorkerJob = UUID_INVALID;
    g_controller.EventDescriptor = -1;
    list_construct(&g_controller.Namespaces);
}

static oserr_t
__BringUp(void)
{
    oserr_t status;

    usched_mtx_lock(&g_lock);
    status = NvmeWorkerBringUp(&g_controller);
    usched_mtx_unlock(&g_lock);
    return status;
}

static oserr_t
__Destroy(void)
{
    oserr_t status;

    usched_mtx_lock(&g_lock);
    status = NvmeControllerDestroy(&g_controller);
    usched_mtx_unlock(&g_lock);
    return status;
}

// Nothing is left: memory, the DMA context, BAR0, the vectors and the
// event are all released, and the last stage asked for is DeviceStop.
static void
__ExpectReleased(void)
{
    assert(g_controller.Setup == NvmeSetupNone);
    assert(g_buffers == 0 && g_contexts == 0 && !g_registersMapped);
    assert(!g_vectorsAllocated && g_events == 0);
    assert(g_stageCount > 0 && g_stages[g_stageCount - 1] == DeviceStop);
    assert(g_firstFreeAt == 0 || (g_stoppedAt != 0 && g_stoppedAt < g_firstFreeAt));

    // The requests in flight end after the controller stopped and before bus
    // mastering is off and any queue memory goes. No disk stays.
    assert(g_requestEnds >= 1 && g_requestsKept == 0);
    assert(g_readySetAt == 0 || (g_readyClearedAt > g_readySetAt && g_requestsEndedAt > g_readyClearedAt));
    assert(g_stoppedAt == 0 || g_requestsEndedAt < g_stoppedAt);
    assert(g_firstFreeAt == 0 || g_requestsEndedAt < g_firstFreeAt);
    assert(list_count(&g_controller.Namespaces) == 0 && g_unregisterCount == g_registerCount);
}

static bool
__Logged(
    _In_ const char* text)
{
    return strstr(g_log, text) != NULL;
}

static void
__TestBringUpAndShutdown(void)
{
    const NvmeIdentity_t* identity = &g_controller.Identity;
    uint32_t              expected;
    uint64_t              started;

    __Reset();
    assert(__BringUp() == OS_EOK);
    assert(g_controller.State == NvmeControllerReady && g_controller.Setup == NvmeSetupIoQueues);
    assert(g_errors == 0 && g_warnings == 0);

    // The registers: AQA counts from zero, the queues are page aligned, CC
    // selects NVM, 4 KiB pages and 64 and 16-byte entries.
    assert(g_aqa == 0x001F001F);
    assert(g_asq == DMABufferSegments(g_controller.AdminSubmissionMemory, &(uint32_t){ 0 })[0].Address);
    assert(g_acq == DMABufferSegments(g_controller.AdminCompletionMemory, &(uint32_t){ 0 })[0].Address);
    expected = NVME_CC_EN | (6U << 16) | (4U << 20);
    assert(g_cc == expected && g_writesOfCc == 2);
    assert(g_controller.ReadyTimeoutUs == 1000000 && g_controller.DoorbellStride == 4);

    // Order: DevicePrepare first, DeviceStart and the vectors before CC.EN.
    assert(g_stages[0] == DevicePrepare && g_stages[1] == DeviceStart && g_stageCount == 2);
    assert(g_startedAt < g_interruptsEnabledAt && g_interruptsEnabledAt < g_enableWrittenAt);
    assert(g_controller.VectorCount == 2 && g_handlersSet == 3 && g_vectorsEnabled);

    // Identify Controller, Set Features, the two queues, the namespace list,
    // one Identify Namespace, the event configuration and the Asynchronous
    // Event Request, which stays at the controller.
    assert(g_commandsTaken == 8 && g_controller.AdminQueue.CompletionHead == 7 && g_completionDoorbell == 7);
    assert(g_asyncConfigs == 1 && g_asyncConfig == NVME_ASYNC_EVENT_NAMESPACE_NOTICES);
    assert(g_eventsRequested == 1 && g_asyncConfigAt < g_eventRequestedAt);
    assert(g_controller.AsyncEvent.State == NvmeAsyncEventQueued);
    assert(g_limitsSet == 1);
    assert(strcmp(identity->Serial, "vali-nvme-01") == 0);
    assert(strcmp(identity->Model, "QEMU NVMe Ctrl") == 0);
    assert(strcmp(identity->Firmware, "9.1.0") == 0);
    assert(identity->VendorId == 0x1b36 && identity->MaximumTransferSize == 7);
    assert(identity->VolatileWriteCache == 0x7 && identity->NamespaceCount == 256);
    assert(identity->SubmissionEntrySizes == 0x66 && identity->CompletionEntrySizes == 0x44);
    assert(__Logged("NVMe 17: CAP 0x200200003f (MQES 64, TO 1000 ms, DSTRD 0, CSS 0x1, MPSMIN 0), version 1.4.0"));
    assert(__Logged("NVMe 17: \"QEMU NVMe Ctrl\", serial \"vali-nvme-01\", firmware \"9.1.0\", vendor 0x1b36, "
                    "MDTS 7 (512 KiB), VWC 1, namespaces 256, SQES 0x66, CQES 0x44, RTD3E 0 us"));
    assert(__Logged("NVMe 17: 2 MSI-X vector(s), I/O queue on vector 1"));

    // One disk, registered with filed once the controller is ready.
    assert(list_count(&g_controller.Namespaces) == 1 && g_registerCount == 1);
    assert(g_registered[0] == ((NvmeNamespace_t*)g_controller.Namespaces.head->value)->Descriptor.DeviceID);
    assert(__Logged("NVMe 17: namespace 1 is disk"));
    assert(__Logged("\"vali-nvme-01-n1\", 131072 sectors of 512 bytes"));

    // Normal shutdown, then disable, then everything is released.
    started = g_nowUs;
    assert(__Destroy() == OS_EOK);
    assert(g_csts == NVME_CSTS_SHST_COMPLETE || g_csts == 0);
    assert((g_cc & NVME_CC_SHN_MASK) == NVME_CC_SHN_NORMAL && !(g_cc & NVME_CC_EN));
    assert(g_nowUs - started >= g_shutdownDelayUs + g_readyDelayUs);
    __ExpectReleased();
    assert(g_errors == 0 && g_warnings == 0);
    puts("NVMe controller: bring-up, Identify decoding, normal shutdown and release passed");
}

static void
__TestLeftEnabledByFirmware(void)
{
    // Enabled and ready: the disable clears CC.EN and waits for RDY = 0.
    __Reset();
    g_cc = NVME_CC_EN;
    g_csts = NVME_CSTS_RDY;
    assert(__BringUp() == OS_EOK);
    assert(g_controller.State == NvmeControllerReady && g_writesOfCc == 3);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // Enabled, still becoming ready: the disable first waits for RDY = 1.
    __Reset();
    g_cc = NVME_CC_EN;
    g_readyTarget = NVME_CSTS_RDY;
    g_readyChangeAt = g_nowUs + 5000;
    assert(__BringUp() == OS_EOK);
    assert(g_controller.State == NvmeControllerReady && g_warnings == 0);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();
    puts("NVMe controller: a controller left enabled by firmware is stopped first passed");
}

static void
__TestTimeouts(void)
{
    uint64_t started;

    // RDY never clears on the disable: the bring-up stops after CAP.TO,
    // before any memory exists.
    __Reset();
    g_cc = NVME_CC_EN;
    g_csts = NVME_CSTS_RDY;
    g_readyStuckOn = true;
    started = g_nowUs;
    assert(__BringUp() == OS_ETIMEOUT);
    assert(g_nowUs - started == 1000000);
    assert(g_controller.State == NvmeControllerFailed && g_allocations == 0);
    assert(__Logged("bring-up step \"disable\" failed"));
    __ExpectReleased();

    // Sleeps that last ten times longer than asked: the wait still ends one
    // sleep after CAP.TO, as it measures time on the clock.
    __Reset();
    g_cc = NVME_CC_EN;
    g_csts = NVME_CSTS_RDY;
    g_readyStuckOn = true;
    g_sleepOvershootUs = 9000;
    started = g_nowUs;
    assert(__BringUp() == OS_ETIMEOUT);
    assert(g_nowUs - started >= 1000000 && g_nowUs - started < 1000000 + 10000);
    __ExpectReleased();

    // RDY never sets on the enable: the teardown disables the controller,
    // sees RDY = 0 and releases the memory.
    __Reset();
    g_readyNeverSets = true;
    started = g_nowUs;
    assert(__BringUp() == OS_ETIMEOUT);
    assert(__Logged("bring-up step \"enable\" failed"));
    assert(__Logged("did not become ready within 1000 ms"));
    assert(g_controller.State == NvmeControllerFailed && !(g_cc & NVME_CC_EN));
    __ExpectReleased();

    // A fatal status during the enable ends the wait at once.
    __Reset();
    g_fatalOnEnable = true;
    started = g_nowUs;
    assert(__BringUp() == OS_EDEVFAULT);
    assert(g_nowUs - started < 1000000);
    assert(__Logged("reported a fatal error while it was enabled"));
    assert(g_controller.State == NvmeControllerFailed);
    __ExpectReleased();

    // An Identify that never completes fails after 60 s. The memory goes
    // only after the disable.
    __Reset();
    g_identifyLost = true;
    started = g_nowUs;
    assert(__BringUp() == OS_ETIMEOUT);
    assert(g_nowUs - started >= NVME_ADMIN_TIMEOUT_US);
    assert(__Logged("did not complete within 60 s"));
    assert(g_controller.State == NvmeControllerFailed && !(g_cc & NVME_CC_EN));
    __ExpectReleased();
    puts("NVMe controller: CAP.TO on disable and enable, CFS, and a lost Identify passed");
}

static void
__TestAdminWaitClockFailure(void)
{
    // The monotonic clock for the Identify wait cannot be read: the admin wait
    // fails without waiting, and the bring-up tears the controller down.
    __Reset();
    g_deadlineFailures = 1;
    assert(__BringUp() == OS_EUNKNOWN);
    assert(g_deadlineFailures == 0);
    assert(__Logged("NVMe 17: reading the monotonic clock for the admin wait failed"));
    assert(__Logged("bring-up step \"Identify Controller\" failed"));
    assert(g_controller.State == NvmeControllerFailed && !(g_cc & NVME_CC_EN));
    __ExpectReleased();
    puts("NVMe controller: an admin wait whose clock cannot be read passed");
}

static void
__TestRefusals(void)
{
    // MPSMIN above 4 KiB: refused before the controller is touched.
    __Reset();
    g_cap |= 1ULL << 48;
    assert(__BringUp() == OS_ENOTSUPPORTED);
    assert(g_writesOfCc == 0 && g_allocations == 0);
    assert(__Logged("the smallest memory page is 8 KiB"));
    __ExpectReleased();

    // No NVM command set.
    __Reset();
    g_cap &= ~(0xFFULL << 37);
    g_cap |= 1ULL << 44;
    assert(__BringUp() == OS_ENOTSUPPORTED);
    assert(g_writesOfCc == 0 && __Logged("does not support the NVM command set (CSS 0x80)"));
    __ExpectReleased();

    // A doorbell stride that puts the admin doorbells outside BAR0.
    __Reset();
    g_cap |= 0xFULL << 32;
    assert(__BringUp() == OS_ENOTSUPPORTED);
    assert(__Logged("the admin doorbells at stride 131072 lie outside BAR0"));
    __ExpectReleased();

    // Entry sizes that do not include 64 and 16 bytes.
    __Reset();
    g_identifyData.SubmissionEntrySizes = 0x77;
    assert(__BringUp() == OS_ENOTSUPPORTED);
    assert(__Logged("does not take 64-byte submission and 16-byte completion entries"));
    __ExpectReleased();
    __Reset();
    g_identifyData.CompletionEntrySizes = 0x33;
    assert(__BringUp() == OS_ENOTSUPPORTED);
    __ExpectReleased();

    // A failed Identify command, by its status code and by its status type
    // alone.
    __Reset();
    g_identifyStatusCode = 0x02;
    assert(__BringUp() == OS_EDEVFAULT);
    assert(__Logged("admin command 0x6 failed: status type 0, code 0x2"));
    __ExpectReleased();
    __Reset();
    g_identifyStatusType = 0x2;
    assert(__BringUp() == OS_EDEVFAULT);
    assert(__Logged("admin command 0x6 failed: status type 2, code 0x0"));
    __ExpectReleased();

    // A completion with another command ID comes first. It is logged and
    // left alone, and the real one completes the Identify.
    __Reset();
    g_strayCompletion = true;
    assert(__BringUp() == OS_EOK);
    assert(g_controller.State == NvmeControllerReady && g_warnings == 1 && g_errors == 0);
    assert(__Logged("which no command waits for"));
    assert(g_completionDoorbell == 8);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();
    puts("NVMe controller: refused MPSMIN, CSS, doorbell stride, entry sizes and a failed Identify passed");
}

static void
__TestVectors(void)
{
    // One MSI-X vector instead of two: the admin queue uses it alone.
    __Reset();
    g_vectorsGranted = 1;
    assert(__BringUp() == OS_EOK);
    assert(g_controller.VectorCount == 1 && g_handlersSet == 1);
    assert(__Logged("NVMe 17: 1 MSI-X vector(s)") && g_intmcWrites == 0);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // Single-message MSI: the drain unmasks the message through INTMC.
    __Reset();
    g_vectorsGranted = 1;
    g_interruptMode = INTERRUPT_STRATEGY_MSI;
    assert(__BringUp() == OS_EOK);
    assert(__Logged("NVMe 17: 1 MSI vector(s)") && g_intmcWrites > 0);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();
    puts("NVMe controller: fewer vectors than asked for, and single-message MSI passed");
}

static void
__TestShutdownLimits(void)
{
    uint64_t started;

    // RTD3E bounds a shutdown that never completes. The disable still runs.
    __Reset();
    g_identifyData.EntryLatency = 2000;
    assert(__BringUp() == OS_EOK);
    g_shutdownNever = true;
    started = g_nowUs;
    assert(__Destroy() == OS_EOK);
    assert(g_nowUs - started >= 2000 && g_nowUs - started < 2000 + 2 * g_readyDelayUs);
    assert(__Logged("the shutdown did not complete within 2 ms"));
    __ExpectReleased();

    // Without RTD3E the wait is 10 seconds.
    __Reset();
    assert(__BringUp() == OS_EOK);
    g_shutdownNever = true;
    started = g_nowUs;
    assert(__Destroy() == OS_EOK);
    assert(g_nowUs - started >= NVME_SHUTDOWN_DEFAULT_US);
    assert(g_nowUs - started < NVME_SHUTDOWN_DEFAULT_US + 2 * g_readyDelayUs);
    assert(__Logged("the shutdown did not complete within 10000 ms"));
    __ExpectReleased();
    // A controller with a fatal error gets no shutdown, only the disable.
    __Reset();
    assert(__BringUp() == OS_EOK);
    g_csts |= NVME_CSTS_CFS;
    assert(__Destroy() == OS_EOK);
    assert((g_cc & NVME_CC_SHN_MASK) == 0 && !(g_cc & NVME_CC_EN));
    __ExpectReleased();
    puts("NVMe controller: shutdown bounded by RTD3E and by 10 seconds, none after a fatal error passed");
}

static void
__TestUnresponsive(void)
{
    // After bring-up the controller stops answering: RDY never clears. The
    // memory and everything behind it stay, also on a second try.
    __Reset();
    assert(__BringUp() == OS_EOK);
    g_readyStuckOn = true;
    assert(__Destroy() == OS_ETIMEOUT);
    assert(g_controller.State == NvmeControllerUnresponsive);
    assert(g_buffers == 6 && g_contexts == 1 && g_registersMapped && g_vectorsAllocated);
    assert(g_requestsKept == 1 && g_requestEnds == 0);

    // Decision 5: bus mastering goes off anyway, the disks are unregistered,
    // and the problem is logged once.
    assert(g_stages[g_stageCount - 1] == DeviceStop && g_stages[g_stageCount - 2] == DeviceStart);
    assert(__Logged("bus mastering is turned off and its queue memory, PRP lists and client buffers are kept"));
    assert(g_unregisterCount == 1 && g_unregistered[0] == g_registered[0]);
    assert(g_unregisterReasons[0] == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    // Even if CSTS.RDY clears later, the driver does not trust the memory
    // again.
    g_readyStuckOn = false;
    g_csts &= ~NVME_CSTS_RDY;
    assert(__Destroy() == OS_ETIMEOUT);
    assert(g_buffers == 6 && g_contexts == 1 && g_registersMapped && g_firstFreeAt == 0);
    assert(g_requestEnds == 0 && list_count(&g_controller.Namespaces) == 1 && g_requestsKept == 1);

    // The driver keeps all of it for good. The test releases it by hand.
    NvmeNamespaceFreeAll(&g_controller);
    assert(DMAFree(&g_controller.PrpListMemory) == OS_EOK);
    assert(DMAFree(&g_controller.IoCompletionMemory) == OS_EOK);
    assert(DMAFree(&g_controller.IoSubmissionMemory) == OS_EOK);
    assert(DMAFree(&g_controller.IdentifyMemory) == OS_EOK);
    assert(DMAFree(&g_controller.AdminCompletionMemory) == OS_EOK);
    assert(DMAFree(&g_controller.AdminSubmissionMemory) == OS_EOK);
    assert(DMAClose(&g_controller.DmaContext) == OS_EOK);
    assert(DeviceIoRelease(&g_controller.Registers) == OS_EOK);
    assert(DeviceInterruptDestroy(&g_controller.Interrupt) == OS_EOK);
    assert(close(g_controller.EventDescriptor) == 0);

    // A failed free keeps the rest for another try, which finishes.
    __Reset();
    assert(__BringUp() == OS_EOK);
    g_failFree = true;
    assert(__Destroy() == OS_EUNKNOWN);
    assert(g_controller.Setup == NvmeSetupMemory && g_contexts == 1 && g_registersMapped);
    g_failFree = false;
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();
    puts("NVMe controller: RDY that never clears keeps the memory, and a failed free is tried again passed");
}

static void
__TestRemoval(void)
{
    // A removal during the Identify wait stops the worker. The removal does
    // the teardown afterwards.
    __Reset();
    g_removeDuringWait = true;
    assert(__BringUp() == OS_ECANCELLED);
    assert(g_controller.State == NvmeControllerRemoving && g_controller.Setup == NvmeSetupEnabled);
    assert(g_buffers == 6 && g_errors == 0);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // A removal that arrives with the completion of the last admin command the
    // worker waits for, the event configuration: the controller does not
    // become ready, and no disk is registered.
    __Reset();
    g_removeWithCommand = 7;
    assert(__BringUp() == OS_ECANCELLED);
    assert(g_controller.State == NvmeControllerRemoving && !__Logged("controller ready"));
    assert(g_registerCount == 0 && list_count(&g_controller.Namespaces) == 1);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // A removal with the Identify Controller completion stops before the
    // I/O queues.
    __Reset();
    g_removeWithCommand = 1;
    assert(__BringUp() == OS_ECANCELLED);
    assert(g_commandsTaken == 1 && g_registerCount == 0);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // A removal before the worker starts: nothing is done.
    __Reset();
    g_controller.State = NvmeControllerRemoving;
    assert(__BringUp() == OS_ECANCELLED && g_stageCount == 0);
    puts("NVMe controller: removal during and before the bring-up passed");
}

static void
__TestIoQueues(void)
{
    uint64_t completionAddress;
    uint64_t submissionAddress;

    // One queue of each kind is asked for. CAP.MQES 63 gives a depth of 64,
    // and one slot less than entries.
    __Reset();
    assert(__BringUp() == OS_EOK);
    assert(g_queuesAsked == 0 && __Logged("1 submission and 1 completion queues granted, one pair of 64 entries"));
    assert(g_controller.IoQueue.Id == NVME_IO_QUEUE_ID && g_controller.IoQueue.Depth == 64);
    assert(g_controller.SlotCount == 63);
    assert(g_controller.IoQueue.SubmissionDoorbell == 0x1008 && g_controller.IoQueue.CompletionDoorbell == 0x100C);

    // The completion queue first: contiguous, interrupts on vector 1. Then
    // the submission queue that posts to it. Both on their own memory.
    completionAddress = DMABufferSegments(g_controller.IoCompletionMemory, &(uint32_t){ 0 })[0].Address;
    submissionAddress = DMABufferSegments(g_controller.IoSubmissionMemory, &(uint32_t){ 0 })[0].Address;
    assert(g_createCompletion.Opcode == NVME_ADMIN_CREATE_IO_COMPLETION_QUEUE);
    assert(g_createCompletion.Prp1 == completionAddress);
    assert(g_createCompletion.Cdw10 == ((63U << 16) | 1U));
    assert(g_createCompletion.Cdw11 == ((1U << 16) | 0x3U));
    assert(g_createSubmission.Prp1 == submissionAddress);
    assert(g_createSubmission.Cdw10 == ((63U << 16) | 1U));
    assert(g_createSubmission.Cdw11 == ((1U << 16) | 0x1U));
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // More queues granted than asked for: one pair is still used.
    __Reset();
    g_queuesGranted = 0x00070007;
    assert(__BringUp() == OS_EOK);
    assert(__Logged("8 submission and 8 completion queues granted, one pair of 64 entries used"));
    assert(g_createSubmission.Cdw10 == ((63U << 16) | 1U));
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // A small CAP.MQES sets the depth. A large one is capped at 64.
    __Reset();
    g_cap = (g_cap & ~0xFFFFULL) | 15U;
    assert(__BringUp() == OS_EOK);
    assert(g_controller.IoQueue.Depth == 16 && g_controller.SlotCount == 15);
    assert(g_createCompletion.Cdw10 == ((15U << 16) | 1U));
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();
    __Reset();
    g_cap = (g_cap & ~0xFFFFULL) | 2047U;
    assert(__BringUp() == OS_EOK);
    assert(g_controller.IoQueue.Depth == 64 && g_controller.SlotCount == 63);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // One MSI-X vector, or MSI: the I/O queue shares vector 0.
    __Reset();
    g_vectorsGranted = 1;
    assert(__BringUp() == OS_EOK);
    assert(g_controller.IoVector == 0 && g_createCompletion.Cdw11 == 0x3U);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();
    __Reset();
    g_interruptMode = INTERRUPT_STRATEGY_MSI;
    assert(__BringUp() == OS_EOK);
    assert(g_controller.VectorCount == 2 && g_controller.IoVector == 0 && g_createCompletion.Cdw11 == 0x3U);
    assert(__Logged("2 MSI vector(s), I/O queue on vector 0"));
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // Each admin step that fails stops the bring-up, which tears down.
    __Reset();
    g_setFeaturesStatusCode = 0x02;
    assert(__BringUp() == OS_EDEVFAULT);
    assert(__Logged("bring-up step \"number of queues\" failed") && g_registerCount == 0);
    assert(g_controller.State == NvmeControllerFailed);
    __ExpectReleased();
    __Reset();
    g_createCompletionStatusCode = 0x02;
    assert(__BringUp() == OS_EDEVFAULT);
    assert(__Logged("creating the I/O completion queue failed") && __Logged("bring-up step \"I/O queues\" failed"));
    __ExpectReleased();
    __Reset();
    g_createSubmissionStatusCode = 0x02;
    assert(__BringUp() == OS_EDEVFAULT);
    assert(__Logged("creating the I/O submission queue failed") && g_controller.State == NvmeControllerFailed);
    assert(!(g_cc & NVME_CC_EN));
    __ExpectReleased();
    puts("NVMe controller: number of queues, the I/O queue pair, depth, vectors and failed admin steps passed");
}

static void
__TestNamespaces(void)
{
    NvmeNamespace_t* first;
    NvmeNamespace_t* second;

    // Namespaces 1 (512), 2 (4096) and 3 (metadata): two disks, registered
    // after the scan, with the serial names of their namespaces.
    __Reset();
    g_activeList[1] = 2;
    g_activeList[2] = 3;
    g_namespaceData[2].Size = 16384;
    g_namespaceData[2].Formats[0].DataShift = 12;
    g_namespaceData[3].Size = 1000;
    g_namespaceData[3].Formats[0].DataShift = 9;
    g_namespaceData[3].Formats[0].MetadataSize = 8;
    assert(__BringUp() == OS_EOK);
    assert(g_commandsTaken == 10 && g_registerCount == 2 && g_warnings == 1);
    assert(__Logged("namespace 3 is skipped, as its LBA format has metadata"));
    first = g_controller.Namespaces.head->value;
    second = g_controller.Namespaces.head->next->value;
    assert(strcmp(first->Descriptor.Serial, "vali-nvme-01-n1") == 0 && first->Descriptor.SectorSize == 512);
    assert(strcmp(second->Descriptor.Serial, "vali-nvme-01-n2") == 0 && second->Descriptor.SectorSize == 4096);
    assert(g_registered[0] == first->Descriptor.DeviceID && g_registered[1] == second->Descriptor.DeviceID);

    // The teardown unregisters the disks and frees them. The controller is
    // stopped by then, so the disks are gone for filed.
    assert(__Destroy() == OS_EOK);
    assert(g_unregisterCount == 2 && g_unregistered[0] == g_registered[0]);
    assert(g_unregisterReasons[0] == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    assert(g_unregisterReasons[1] == SYS_STORAGE_UNREGISTER_REASON_DISK_GONE);
    __ExpectReleased();

    // No active namespace: the controller is ready with no disks.
    __Reset();
    g_activeList[0] = 0;
    assert(__BringUp() == OS_EOK);
    assert(g_registerCount == 0 && __Logged("the controller has no active namespaces"));
    assert(g_controller.State == NvmeControllerReady);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();
    puts("NVMe controller: two disks of 512 and 4096 bytes, a skipped namespace, unregistration, no namespaces "
         "passed");
}

static void
__TestEvents(void)
{
    // The worker's admin command IDs run past 0xFFFF without using it: that
    // one belongs to the Asynchronous Event Request.
    __Reset();
    g_controller.NextCommandId = 0xFFFD;
    assert(__BringUp() == OS_EOK);
    assert(g_eventsRequested == 1 && g_controller.NextCommandId < 16);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // A controller without Namespace Attribute Notices in OAES gets an empty
    // configuration, and the request all the same.
    __Reset();
    g_identifyData.AsyncEventsSupported = 0;
    assert(__BringUp() == OS_EOK);
    assert(g_asyncConfig == 0 && g_eventsRequested == 1);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // A controller that refuses the configuration: a warning, and the
    // request is still sent for the error and health events.
    __Reset();
    g_eventConfigStatusCode = 0x02;
    assert(__BringUp() == OS_EOK);
    assert(g_eventsRequested == 1 && g_controller.State == NvmeControllerReady);
    assert(__Logged("the controller refused the asynchronous event configuration"));
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();
    puts("NVMe controller: the Asynchronous Event Request ID, OAES and a refused configuration passed");
}

static void
__TestIdleWorker(void)
{
    // With nothing in flight the worker waits without a timer, and the
    // removal ends it.
    __Reset();
    assert(__BringUp() == OS_EOK);
    usched_mtx_lock(&g_lock);
    NvmeWorkerRun(&g_controller);
    usched_mtx_unlock(&g_lock);
    assert(g_idleWaits == 1 && g_scanWaits == 0 && g_controller.State == NvmeControllerRemoving);
    assert(g_ioCompletionDoorbell == UINT32_MAX);

    // Each admin completion woke the worker's condition during the bring-up.
    assert(g_notifies == g_commandsTaken - 1);
    assert(__Destroy() == OS_EOK);
    __ExpectReleased();

    // A controller that is not ready has no worker loop.
    __Reset();
    g_identifyStatusCode = 0x02;
    assert(__BringUp() == OS_EDEVFAULT);
    usched_mtx_lock(&g_lock);
    NvmeWorkerRun(&g_controller);
    usched_mtx_unlock(&g_lock);
    assert(g_idleWaits == 0 && g_scanWaits == 0);
    __ExpectReleased();
    puts("NVMe controller: the idle worker waits without a timer passed");
}

#ifndef NVME_CONTROLLER_TEST_OWN_MAIN
int
main(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    __TestBringUpAndShutdown();
    __TestLeftEnabledByFirmware();
    __TestTimeouts();
    __TestAdminWaitClockFailure();
    __TestRefusals();
    __TestVectors();
    __TestShutdownLimits();
    __TestUnresponsive();
    __TestRemoval();
    __TestIoQueues();
    __TestNamespaces();
    __TestIdleWorker();
    __TestEvents();
    return 0;
}
#endif //!NVME_CONTROLLER_TEST_OWN_MAIN
