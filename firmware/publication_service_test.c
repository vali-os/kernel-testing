// Exercise the production startup job with a deterministic scheduler.
#define __OSCONFIG_DEVICETREE_SUPPORT
#define timespec_get __TestTimeGet
#include "../../services/deviced/main.c"
#undef timespec_get
#include <bus/pci/function-handlers.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

gracht_protocol_t sys_device_server_protocol;
const struct ctt_driver_client_events g_dmDriverEvents;
// The table of the processd events lives in core/requests.c, which this
// test does not build. Startup only registers it.
const struct sys_process_client_events g_dmProcessEvents;

// The default job stack of the real scheduler (usched_job_parameters_init).
#define TEST_DEFAULT_STACK_BYTES (4096U * 4U)

// The smallest stack the startup job may ask for. The deepest startup path
// found in the disassembly of a Raspberry Pi 5 build (the DMA descriptions of
// the RP1 children) needs about 19 KiB, and a job stack has no guard page.
#define TEST_STARTUP_STACK_FLOOR (32U * 1024U)

static usched_task_fn g_job;
static unsigned int  g_reconciliations;
static unsigned int  g_sleeps;
static unsigned int  g_failures;
static int           g_cancelled;
static int           g_cancelOnSleep;
// Called by the next sleep of the startup job, then cleared. A test uses it
// to change a step's result between two attempts.
static void        (*g_duringSleep)(void);
static struct DmStartupResult g_pciResult;
static struct DmStartupResult g_firmwareResult;
static struct DmStartupResult g_platformResult;
static unsigned int g_firmwareAttempts;
static unsigned int g_platformAttempts;
// One letter per step that ran, in the order the steps ran.
static char         g_stepOrder[64];
static unsigned int g_stepCount;

static void
__TestStepRan(char step)
{
    if (g_stepCount < sizeof(g_stepOrder) - 1) {
        g_stepOrder[g_stepCount++] = step;
    }
}

#ifdef __OSCONFIG_ACPI_SUPPORT
// The ACPI steps. Each one completes.
void
AcpiTablesStart(
    _Out_ struct DmStartupResult* result)
{
    __TestStepRan('T');
    __DmStartupFromStatus(OS_EOK, result);
}

void
AcpiNamespaceStart(
    _Out_ struct DmStartupResult* result)
{
    __TestStepRan('N');
    __DmStartupFromStatus(OS_EOK, result);
}

void
AcpiBusEnumerate(
    _Out_ struct DmStartupResult* result)
{
    __TestStepRan('A');
    __DmStartupFromStatus(OS_EOK, result);
}
#endif

#ifdef __OSCONFIG_HAS_LEGACY_PCI
static struct DmStartupResult g_legacyResult;

void
LegacyEnumerate(
    _Out_ struct DmStartupResult* result)
{
    __TestStepRan('L');
    *result = g_legacyResult;
}
#endif
static const int     g_delays[] = { 1, 2, 4, 8, 16, 30, 30, 30 };

void
FirmwareInitialize(
    _Out_ struct DmStartupResult* result)
{
    g_firmwareAttempts++;
    __TestStepRan('F');
    *result = g_firmwareResult;
}

void
PlatformEnumerate(
    _Out_ struct DmStartupResult* result)
{
    g_platformAttempts++;
    __TestStepRan('D');
    *result = g_platformResult;
}

#ifdef __OSCONFIG_RPI
const struct PciFunctionHandler g_rp1PciHandler = { 0 };
#endif

// main.c hands PCI the RP1 handler only in a Raspberry Pi build
// (__OSCONFIG_RPI). Every other build has no function handlers.
void
PciInitialize(
    _In_ const struct PciFunctionHandler* const* handlers,
    _In_ size_t                                handlerCount)
{
#ifdef __OSCONFIG_RPI
    CHECK(handlerCount == 1 && handlers[0] == &g_rp1PciHandler);
#else
    CHECK(handlerCount == 0 && handlers == NULL);
#endif
}

void
PciRecoverAndRepublish(
    _Out_ struct DmStartupResult* result)
{
    g_reconciliations++;
    __TestStepRan('P');
    if (g_failures != 0) {
        g_failures--;
        __DmStartupRetryResult(OS_EBUSY, result);
        return;
    }
    *result = g_pciResult;
}

void
usched_job_parameters_init(
    _In_ struct usched_job_parameters* params)
{
    params->stack_size = TEST_DEFAULT_STACK_BYTES;
    params->detached = false;
    params->affinity_mask = NULL;
}

uuid_t
usched_job_queue3(
    _In_ usched_task_fn                entry,
    _In_ void*                         argument,
    _In_ struct usched_job_parameters* params)
{
    CHECK(g_job == NULL && argument == NULL);

    // Startup must not run on the default job stack, which it overflows.
    CHECK(params->stack_size >= TEST_STARTUP_STACK_FLOOR);
    CHECK(!params->detached && params->affinity_mask == NULL);
    g_job = entry;
    return 1;
}

int
__TestTimeGet(
    _Out_ struct timespec* value,
    _In_  int              base)
{
    CHECK(base == TIME_MONOTONIC);
    value->tv_sec = 100;
    value->tv_nsec = 0;
    return TIME_MONOTONIC;
}

int
usched_job_sleep(
    _In_ const struct timespec* deadline)
{
    CHECK(g_sleeps < sizeof(g_delays) / sizeof(g_delays[0]));
    CHECK(deadline->tv_sec == 100 + g_delays[g_sleeps]);
    g_sleeps++;
    if (g_cancelOnSleep) {
        g_cancelled = 1;
    }
    if (g_duringSleep != NULL) {
        g_duringSleep();
        g_duringSleep = NULL;
    }
    return 0;
}

bool
usched_is_cancelled(
    _In_ const void* token)
{
    CHECK(token == &g_cancelled);
    return g_cancelled != 0;
}

void
DmDevicesInitialize(void)
{
}

void
DmDriversInitialize(void)
{
}

void
DmDependencyInitialize(void)
{
}

oserr_t
DmDmaInitialize(void)
{
    return OS_EOK;
}

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

int
ctt_driver_client_register(
    _In_ gracht_client_t*                       client,
    _In_ const struct ctt_driver_client_events* events)
{
    CHECK(events == &g_dmDriverEvents);
    return 0;
}

int
sys_process_client_register(
    _In_ gracht_client_t*                        client,
    _In_ const struct sys_process_client_events* events)
{
    CHECK(events == &g_dmProcessEvents);
    return 0;
}

int
gracht_server_register_protocol(
    _In_ gracht_server_t*   server,
    _In_ gracht_protocol_t* protocol)
{
    CHECK(protocol == &sys_device_server_protocol);
    return 0;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
}

static void
__TestStartupResultStorage(void)
{
    const oserr_t failures[] = {
        OS_EINVALPARAMS,
        OS_ENOTSUPPORTED,
        OS_EEXISTS,
        OS_EOVERFLOW,
        OS_ENOENT
    };
    struct DmStartupResult result = {
        .Status = OS_EUNKNOWN,
        .Outcome = DmStartupRetry
    };
    struct DmStartupResult next;
    size_t index;

    __DmStartupFromStatus(OS_EOK, &result);
    CHECK(result.Status == OS_EOK && result.Outcome == DmStartupComplete);
    for (index = 0; index < sizeof(failures) / sizeof(failures[0]); index++) {
        __DmStartupFromStatus(failures[index], &result);
        CHECK(result.Status == failures[index] && result.Outcome == DmStartupFailed);
        __DmStartupRetryResult(failures[index], &result);
        CHECK(result.Status == failures[index] && result.Outcome == DmStartupRetry);
    }
    __DmStartupFromStatus(OS_EOOM, &result);
    CHECK(result.Status == OS_EOOM && result.Outcome == DmStartupRetry);
    __DmStartupRetryResult(OS_EOK, &result);
    CHECK(result.Status == OS_EOK && result.Outcome == DmStartupComplete);

    __DmStartupFromStatus(OS_EINVALPARAMS, &next);
    __DmStartupMerge(&result, &next);
    CHECK(result.Status == OS_EINVALPARAMS && result.Outcome == DmStartupFailed);
    CHECK(next.Status == OS_EINVALPARAMS && next.Outcome == DmStartupFailed);
    __DmStartupRetryResult(OS_EBUSY, &next);
    __DmStartupMerge(&result, &next);
    CHECK(result.Status == OS_EINVALPARAMS && result.Outcome == DmStartupRetry);
    CHECK(next.Status == OS_EBUSY && next.Outcome == DmStartupRetry);
    __DmStartupFromStatus(OS_EOK, &next);
    __DmStartupMerge(&result, &next);
    CHECK(result.Status == OS_EINVALPARAMS && result.Outcome == DmStartupRetry);
}

// Runs ServiceInitialize and then the startup job it queued. No startup step
// may run before the job does, because the stack of the caller is too small
// for the steps.
static void
__TestRunStartup(void)
{
    struct ServiceStartupOptions options = { 0 };
    unsigned int                 attempts = g_reconciliations;

    g_job = NULL;
    g_sleeps = 0;
    ServiceInitialize(&options);
    CHECK(g_job != NULL && g_reconciliations == attempts);
    g_job(NULL, &g_cancelled);
}

static void
__TestPlatformRecovers(void)
{
    __DmStartupFromStatus(OS_EOK, &g_platformResult);
}

static void
__TestPciRecovers(void)
{
    __DmStartupFromStatus(OS_EOK, &g_pciResult);
}

int
main(void)
{
    struct DmStartupResult result;
    unsigned int attempts;

    __TestStartupResultStorage();

    // A startup that completes runs every step once and never sleeps.
    __TestRunStartup();
    CHECK(g_reconciliations == 1 && g_sleeps == 0);

    // Eight failed attempts are followed by eight sleeps with the capped
    // delays of g_delays, and the ninth attempt completes.
    g_failures = 8;
    __TestRunStartup();
    CHECK(g_sleeps == 8 && g_reconciliations == 10);

    // Terminal firmware errors do not hide a temporary failure in another owner.
    __DmStartupFromStatus(OS_EINVALPARAMS, &g_firmwareResult);
    __DmStartupRetryResult(OS_EOOM, &g_platformResult);
    g_duringSleep = __TestPlatformRecovers;
    __TestRunStartup();
    CHECK(g_sleeps == 1 && g_duringSleep == NULL);
    __RecoverDevices(&result);
    CHECK(result.Outcome == DmStartupFailed);

    // A terminal result never sleeps for another attempt just because its
    // status is nonzero.
    __TestRunStartup();
    CHECK(g_sleeps == 0);
    g_firmwareResult = (struct DmStartupResult){ .Status = OS_ENOENT };
    __DmStartupFromStatus(OS_ENOTSUPPORTED, &g_pciResult);
    __TestRunStartup();
    CHECK(g_sleeps == 0);

    // The owner can request a retry even for an error normally treated as terminal.
    __DmStartupRetryResult(OS_ENOTSUPPORTED, &g_pciResult);
    g_duringSleep = __TestPciRecovers;
    __TestRunStartup();
    CHECK(g_sleeps == 1 && g_duringSleep == NULL);
    __RecoverDevices(&result);
    CHECK(result.Outcome == DmStartupComplete);

    // Every attempt runs each step once, in the order of the table: the
    // firmware tree, the ACPI tables and the namespace where the build has
    // ACPI, PCI, the ACPI device bus, the fixed legacy devices where the
    // build has them (after the bus, D27), then the platform bus. Every
    // build with legacy PCI has ACPI.
    g_stepCount = 0;
    memset(g_stepOrder, 0, sizeof(g_stepOrder));
    __RecoverDevices(&result);
#if defined(__OSCONFIG_HAS_LEGACY_PCI)
    CHECK(!strcmp(g_stepOrder, "FTNPALD"));

    // A legacy step that needs another attempt makes the whole startup retry,
    // and the steps after it still run.
    __DmStartupRetryResult(OS_EBUSY, &g_legacyResult);
    g_stepCount = 0;
    memset(g_stepOrder, 0, sizeof(g_stepOrder));
    __RecoverDevices(&result);
    CHECK(!strcmp(g_stepOrder, "FTNPALD"));
    CHECK(result.Outcome == DmStartupRetry && result.Status == OS_EBUSY);
    __DmStartupFromStatus(OS_EOK, &g_legacyResult);
    __RecoverDevices(&result);
    CHECK(result.Outcome == DmStartupComplete);
#elif defined(__OSCONFIG_ACPI_SUPPORT)
    CHECK(!strcmp(g_stepOrder, "FTNPAD"));
#else
    CHECK(!strcmp(g_stepOrder, "FPD"));
#endif

    // Cancellation during sleep must not publish anything after waking. The
    // one attempt before the sleep is the only one that runs.
    attempts = g_reconciliations;
    g_failures = 2;
    g_cancelOnSleep = 1;
    __TestRunStartup();
    CHECK(g_sleeps == 1 && g_reconciliations == attempts + 1);
    puts("Device startup: startup job stack, explicit outcomes, mixed failures, handler selection, capped retry and cancellation passed");
    return 0;
}
