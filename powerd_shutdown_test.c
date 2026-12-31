// powerd's system shutdown (services/powerd/shutdown.c and main.c): the
// refused kinds, a second request while one runs, the order of the steps
// (filed, deviced, the power call), the time limit of each step, and that a
// step that fails or runs out of time does not stop the shutdown. The IPC
// clients, the wait, the clock and the power call are doubles.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

// The clock of the test. It never moves on its own, so the deadline of a
// step is exactly now plus its limit.
static int
__TestTimespecGet(struct timespec* time, int base)
{
    CHECK(base == TIME_MONOTONIC);
    time->tv_sec = 5000;
    time->tv_nsec = 0;
    return TIME_MONOTONIC;
}

#define timespec_get __TestTimespecGet
#ifndef SHUTDOWN_SOURCE
#define SHUTDOWN_SOURCE "../services/powerd/shutdown.c"
#endif
#include SHUTDOWN_SOURCE
#undef timespec_get

static oserr_t      g_reply = OS_EUNKNOWN;
static unsigned int g_replies;
static int __TestReply(struct gracht_message* message, const oserr_t result);
#define sys_power_shutdown_response __TestReply
#ifndef SUPPLY_SOURCE
#define SUPPLY_SOURCE "../services/powerd/supply.c"
#endif
#include SUPPLY_SOURCE
int sys_power_get_battery_response(struct gracht_message* message, oserr_t result, struct sys_battery_info* info)
{ (void)message; (void)result; (void)info; return 0; }
int sys_power_get_ac_adapter_response(struct gracht_message* message, oserr_t result, struct sys_ac_adapter_info* info)
{ (void)message; (void)result; (void)info; return 0; }
int sys_power_report_battery_response(struct gracht_message* message, oserr_t result, uint32_t id)
{ (void)message; (void)result; (void)id; return 0; }
int sys_power_report_ac_adapter_response(struct gracht_message* message, oserr_t result, uint32_t id)
{ (void)message; (void)result; (void)id; return 0; }
int sys_power_event_battery_changed_all(gracht_server_t* server, const struct sys_battery_info* info)
{ (void)server; (void)info; return 0; }
int sys_power_event_ac_adapter_changed_all(gracht_server_t* server, const struct sys_ac_adapter_info* info)
{ (void)server; (void)info; return 0; }
#ifndef MAIN_SOURCE
#define MAIN_SOURCE "../services/powerd/main.c"
#endif
#include MAIN_SOURCE
#undef sys_power_shutdown_response

static int
__TestReply(struct gracht_message* message, const oserr_t result)
{
    (void)message;
    g_reply = result;
    g_replies++;
    return 0;
}

// The log, kept so the checks can look for lines.
static char         g_log[64][256];
static unsigned int g_logCount;

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    (void)level;
    CHECK(g_logCount < 64);
    va_start(arguments, format);
    vsnprintf(g_log[g_logCount], sizeof(g_log[0]), format, arguments);
    va_end(arguments);
    g_logCount++;
}

static int
__Logged(const char* text)
{
    for (unsigned int i = 0; i < g_logCount; i++) {
        if (strstr(g_log[i], text) != NULL) {
            return 1;
        }
    }
    return 0;
}

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)type; memset(mutex, 0, sizeof(*mutex)); }
void usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }
gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)0x1000; }
uuid_t OSServiceGetFile(void) { return 11; }
uuid_t OSServiceGetDevice(void) { return 12; }
int gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{ (void)server; (void)protocol; return 0; }

// How a step answers.
enum __TestStep {
    __TestStepAnswers = 0,   // answers Result
    __TestStepNeverAnswers,  // the wait runs out of time
    __TestStepSendFails,
    __TestStepUndecodable
};

struct __TestService {
    uuid_t          Handle;
    enum __TestStep Behaviour;
    oserr_t         Result;
    unsigned int    Sent;
};

static struct __TestService g_filed = { 11, __TestStepAnswers, OS_EOK, 0 };
static struct __TestService g_deviced = { 12, __TestStepAnswers, OS_EOK, 0 };

// The order of the steps: 'f' for filed, 'd' for deviced, 'p' for the power call.
static char                  g_order[16];
static unsigned int          g_orderCount;
static struct __TestService* g_waiting;
static uint32_t              g_limits[4];
static unsigned int          g_limitCount;
static unsigned int          g_abandoned;
static enum OSSystemPowerKind g_powerKind;
static oserr_t               g_powerResult = OS_EPERMISSIONS;
static void                (*g_filedHook)(void);

static void
__Step(char step)
{
    CHECK(g_orderCount < sizeof(g_order) - 1);
    g_order[g_orderCount++] = step;
    g_order[g_orderCount] = '\0';
}

static int
__Send(struct __TestService* service, struct gracht_message_context* context, char step)
{
    struct vali_link_message* message = (struct vali_link_message*)context;

    CHECK(message->address.Data.GlobalHandleID == service->Handle);
    __Step(step);
    if (service->Behaviour == __TestStepSendFails) {
        return -1;
    }
    service->Sent++;
    g_waiting = service;
    return 0;
}

int
sys_file_shutdown(gracht_client_t* client, struct gracht_message_context* context)
{
    (void)client;
    if (g_filedHook != NULL) {
        void (*hook)(void) = g_filedHook;
        g_filedHook = NULL;
        hook();
    }
    return __Send(&g_filed, context, 'f');
}

// The kind deviced was asked for. deviced prepares a power-off with it.
static unsigned int g_devicedKind;

int
sys_device_shutdown(gracht_client_t* client, struct gracht_message_context* context, const unsigned int kind)
{
    (void)client;
    g_devicedKind = kind;
    return __Send(&g_deviced, context, 'd');
}

static int
__Result(struct __TestService* service, oserr_t* result)
{
    CHECK(g_waiting == service);
    g_waiting = NULL;
    // An answer that does not decode still writes a value, so a caller that
    // ignores the decode error would take it as success.
    if (service->Behaviour == __TestStepUndecodable) {
        *result = OS_EOK;
        return -1;
    }
    *result = service->Result;
    return 0;
}

int
sys_file_shutdown_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    return __Result(&g_filed, result);
}

int
sys_device_shutdown_result(gracht_client_t* client, struct gracht_message_context* context, oserr_t* result)
{
    (void)client;
    (void)context;
    return __Result(&g_deviced, result);
}

oserr_t
RequestWait(struct gracht_message_context* context, const char* request,
            const struct timespec* deadline, uint32_t pollMs)
{
    (void)context;
    (void)request;
    // Only a request that went out is waited for.
    CHECK(g_waiting != NULL);
    CHECK(pollMs == POWERD_POLL_MS);
    CHECK(deadline->tv_nsec == 0 && deadline->tv_sec >= 5000);
    CHECK(g_limitCount < 4);
    g_limits[g_limitCount++] = (uint32_t)(deadline->tv_sec - 5000) * 1000U;
    if (g_waiting->Behaviour == __TestStepNeverAnswers) {
        g_waiting = NULL;
        g_abandoned++;
        return OS_ETIMEOUT;
    }
    return OS_EOK;
}

void
RequestAbandon(struct gracht_message_context* context, const char* request)
{
    (void)context;
    (void)request;
    g_abandoned++;
}

oserr_t
SystemPower(enum OSSystemPowerKind kind)
{
    __Step('p');
    g_powerKind = kind;
    return g_powerResult;
}

static void
__Reset(void)
{
    g_filed.Behaviour = __TestStepAnswers;
    g_filed.Result = OS_EOK;
    g_deviced.Behaviour = __TestStepAnswers;
    g_deviced.Result = OS_EOK;
    g_orderCount = 0;
    g_order[0] = '\0';
    g_waiting = NULL;
    g_limitCount = 0;
    g_abandoned = 0;
    g_powerKind = (enum OSSystemPowerKind)0;
    g_devicedKind = 0;
    g_logCount = 0;
    g_filedHook = NULL;
}

// Kinds that are no shutdown kind are refused, and nothing is asked.
static void
__TestUnknownKind(void)
{
    __Reset();
    CHECK(PowerShutdown(0, 1) == OS_EINVALPARAMS);
    CHECK(PowerShutdown(3, 1) == OS_EINVALPARAMS);
    CHECK(g_orderCount == 0);
    CHECK(__Logged("powerd: refused a shutdown of unknown kind 3"));
    puts("powerd: unknown kinds are refused passed");
}

// filed, then deviced, then the power call, each step with its limit.
static void
__TestOrder(void)
{
    __Reset();
    CHECK(PowerShutdown(SYS_SHUTDOWN_KIND_POWER_OFF, 0x77) == g_powerResult);
    CHECK(strcmp(g_order, "fdp") == 0);
    CHECK(g_powerKind == OSSYSTEMPOWER_OFF && g_devicedKind == OSSYSTEMPOWER_OFF);
    CHECK(g_limitCount == 2 && g_limits[0] == 60000 && g_limits[1] == 120000);
    CHECK(__Logged("powerd: power-off asked by principal 0x77"));
    CHECK(__Logged("powerd: filed unmounted every filesystem"));
    CHECK(__Logged("powerd: deviced stopped every driver"));
    CHECK(__Logged("powerd: the kernel refused the power-off"));

    // A refused power call leaves powerd ready for another request, which
    // runs every step again.
    __Reset();
    CHECK(PowerShutdown(SYS_SHUTDOWN_KIND_REBOOT, 0x77) == g_powerResult);
    CHECK(strcmp(g_order, "fdp") == 0);
    CHECK(g_powerKind == OSSYSTEMPOWER_REBOOT && g_devicedKind == OSSYSTEMPOWER_REBOOT);
    CHECK(__Logged("powerd: reboot asked by principal 0x77"));
    puts("powerd: filed, deviced, then the power call with the right kind passed");
}

static void
__RequestWhileRunning(void)
{
    CHECK(PowerShutdown(SYS_SHUTDOWN_KIND_REBOOT, 0x78) == OS_EBUSY);
}

// A second request while the shutdown runs is refused with OS_EBUSY.
static void
__TestBusy(void)
{
    __Reset();
    g_filedHook = __RequestWhileRunning;
    CHECK(PowerShutdown(SYS_SHUTDOWN_KIND_POWER_OFF, 0x77) == g_powerResult);
    CHECK(strcmp(g_order, "fdp") == 0 && g_powerKind == OSSYSTEMPOWER_OFF);
    CHECK(__Logged("powerd: refused a reboot, a shutdown is running"));
    puts("powerd: a request while a shutdown runs gets OS_EBUSY passed");
}

// A step that fails, cannot be sent, does not decode or runs out of time is
// logged, and the next steps still run with the asked kind.
static void
__CheckGoesOn(struct __TestService* service, enum __TestStep behaviour, oserr_t result,
              unsigned int kind, enum OSSystemPowerKind expected, const char* line)
{
    __Reset();
    service->Behaviour = behaviour;
    service->Result = result;
    CHECK(PowerShutdown(kind, 1) == g_powerResult);
    CHECK(strcmp(g_order, "fdp") == 0);
    CHECK(g_powerKind == expected);
    if (!__Logged(line)) {
        printf("missing log line: %s\n", line);
        CHECK(0);
    }
}

static void
__TestStepsGoOn(void)
{
    char line[128];

    snprintf(line, sizeof(line), "filed did not unmount every filesystem: %u, going on", OS_EDEVFAULT);
    __CheckGoesOn(&g_filed, __TestStepAnswers, OS_EDEVFAULT, SYS_SHUTDOWN_KIND_POWER_OFF, OSSYSTEMPOWER_OFF, line);
    snprintf(line, sizeof(line), "filed did not unmount every filesystem: %u, going on", OS_ETIMEOUT);
    __CheckGoesOn(&g_filed, __TestStepNeverAnswers, OS_EOK, SYS_SHUTDOWN_KIND_REBOOT, OSSYSTEMPOWER_REBOOT, line);
    CHECK(g_abandoned == 1);
    snprintf(line, sizeof(line), "filed did not unmount every filesystem: %u, going on", OS_ECONNABORTED);
    __CheckGoesOn(&g_filed, __TestStepSendFails, OS_EOK, SYS_SHUTDOWN_KIND_POWER_OFF, OSSYSTEMPOWER_OFF, line);
    snprintf(line, sizeof(line), "filed did not unmount every filesystem: %u, going on", OS_EPROTOCOL);
    __CheckGoesOn(&g_filed, __TestStepUndecodable, OS_EOK, SYS_SHUTDOWN_KIND_POWER_OFF, OSSYSTEMPOWER_OFF, line);

    snprintf(line, sizeof(line), "deviced did not stop every driver: %u, going on", OS_ETIMEOUT);
    __CheckGoesOn(&g_deviced, __TestStepAnswers, OS_ETIMEOUT, SYS_SHUTDOWN_KIND_REBOOT, OSSYSTEMPOWER_REBOOT, line);
    snprintf(line, sizeof(line), "deviced did not stop every driver: %u, going on", OS_ETIMEOUT);
    __CheckGoesOn(&g_deviced, __TestStepNeverAnswers, OS_EOK, SYS_SHUTDOWN_KIND_POWER_OFF, OSSYSTEMPOWER_OFF, line);
    snprintf(line, sizeof(line), "deviced did not stop every driver: %u, going on", OS_ECONNABORTED);
    __CheckGoesOn(&g_deviced, __TestStepSendFails, OS_EOK, SYS_SHUTDOWN_KIND_REBOOT, OSSYSTEMPOWER_REBOOT, line);
    snprintf(line, sizeof(line), "deviced did not stop every driver: %u, going on", OS_EPROTOCOL);
    __CheckGoesOn(&g_deviced, __TestStepUndecodable, OS_EOK, SYS_SHUTDOWN_KIND_POWER_OFF, OSSYSTEMPOWER_OFF, line);
    puts("powerd: a failed or late step is logged and the shutdown goes on passed");
}

// The request handler answers with what the shutdown returned, which is only
// reached when it was refused.
static void
__TestHandler(void)
{
    struct gracht_message message;

    __Reset();
    memset(&message, 0, sizeof(message));
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 0x99;
    sys_power_shutdown_invocation(&message, (enum sys_shutdown_kind)7);
    CHECK(g_replies == 1 && g_reply == OS_EINVALPARAMS && g_orderCount == 0);

    sys_power_shutdown_invocation(&message, SYS_SHUTDOWN_KIND_POWER_OFF);
    CHECK(g_replies == 2 && g_reply == g_powerResult && strcmp(g_order, "fdp") == 0);
    CHECK(__Logged("powerd: power-off asked by principal 0x99"));
    puts("powerd: the request handler answers a refusal passed");
}

int
main(void)
{
    PowerShutdownInitialize();
    __TestUnknownKind();
    __TestOrder();
    __TestBusy();
    __TestStepsGoOn();
    __TestHandler();
    return 0;
}
