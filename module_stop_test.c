// The stop and remove_device requests of the driver contract in the module
// runtime (librt/libcrt/module.c and module-dev.c): OnUnload runs once, whichever of
// the stop request, exit() and quick_exit() comes first, the request is
// answered, and the event loop hands nothing to the driver once it stopped. A
// removal reaches the driver with its device and reason, and its result is sent.
// The IPC, the scheduler and the driver are doubles.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

// module.c registers its unload for exit() and quick_exit(). The doubles keep
// the functions, so the test can call them like the C library would.
static void (*g_atExit)(void);
static void (*g_atQuickExit)(void);
int __TestAtExit(void (*function)(void));
int __TestAtQuickExit(void (*function)(void));
#define atexit __TestAtExit
#define at_quick_exit __TestAtQuickExit

#ifndef MODULE_SOURCE
#define MODULE_SOURCE "../librt/libcrt/module.c"
#endif
#include MODULE_SOURCE
#include "../librt/libcrt/server-events.c"
#ifndef MODULE_STOP_SOURCE
#define MODULE_STOP_SOURCE "../librt/libcrt/module-dev.c"
#endif
#include MODULE_STOP_SOURCE

#undef atexit
#undef at_quick_exit

int __TestAtExit(void (*function)(void)) { g_atExit = function; return 0; }
int __TestAtQuickExit(void (*function)(void)) { g_atQuickExit = function; return 0; }

// The Vali headers take errno from this function.
int* __errno(void) { static int value; return &value; }

void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }

// The driver.
static unsigned int g_unloads;
static void       (*g_unloadHook)(void);

oserr_t OnLoad(void) { return OS_EOK; }

void
OnUnload(void)
{
    g_unloads++;
    if (g_unloadHook != NULL) {
        void (*hook)(void) = g_unloadHook;
        g_unloadHook = NULL;
        hook();
    }
}

static unsigned int g_driverEvents;
oserr_t OnEvent(struct ioset_event* event) { (void)event; g_driverEvents++; return OS_ENOENT; }

// The answers sent for the stop requests.
static oserr_t      g_answers[4];
static unsigned int g_answerCount;

// A removal that the driver was asked for, and its answers.
static unsigned int            g_removals;
static uuid_t                  g_removedDevice;
static enum DeviceRemoveReason g_removedReason;
static oserr_t                 g_removalResult;
static oserr_t                 g_removalAnswers[4];
static unsigned int            g_removalAnswerCount;

oserr_t
OnDeviceRemove(uuid_t deviceId, enum DeviceRemoveReason reason)
{
    // The answer comes after the driver is done.
    CHECK(g_removalAnswerCount == g_removals);
    g_removals++;
    g_removedDevice = deviceId;
    g_removedReason = reason;
    return g_removalResult;
}

int
ctt_driver_remove_device_response(struct gracht_message* message, oserr_t result)
{
    (void)message;
    CHECK(g_removalAnswerCount < 4);
    g_removalAnswers[g_removalAnswerCount++] = result;
    return 0;
}

int
ctt_driver_stop_response(struct gracht_message* message, oserr_t result)
{
    (void)message;
    CHECK(g_answerCount < 4);
    g_answers[g_answerCount++] = result;
    return 0;
}

// Startup of the module.
static char* g_arguments[] = { "module", "--id", "7", NULL };
static unsigned int g_notifies;

char** __crt_argv(int* argcOut) { *argcOut = 3; return g_arguments; }
void __crt_initialize(thread_storage_t* threadStorage, int isPhoenix) { (void)threadStorage; (void)isPhoenix; }
gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)0x1000; }
uuid_t GetNativeHandle(int iod) { return (uuid_t)iod; }
uuid_t OSServiceGetDevice(void) { return 3; }

int
sys_device_notify(gracht_client_t* client, struct gracht_message_context* context,
                  const uuid_t driverId, const uuid_t driverHandle)
{
    (void)client;
    (void)context;
    (void)driverHandle;
    CHECK(driverId == 7);
    g_notifies++;
    return 0;
}

// The IPC server and the event loop. ioset_wait hands out one event of the
// server link per call, and the loop is cancelled after g_turns turns.
#define SERVER_IOD 40
#define CLIENT_IOD 41
static unsigned int g_turns;
static unsigned int g_waits;
static unsigned int g_serverEvents;

int gracht_link_vali_create(struct gracht_link_vali** linkOut) { *linkOut = (struct gracht_link_vali*)0x2000; return 0; }
void gracht_link_vali_set_listen(struct gracht_link_vali* link, int listen) { (void)link; (void)listen; }
void gracht_link_vali_set_address(struct gracht_link_vali* link, IPCAddress_t* address) { (void)link; (void)address; }
gracht_conn_t gracht_link_get_handle(struct gracht_link* link) { (void)link; return SERVER_IOD; }
void gracht_server_configuration_init(gracht_server_configuration_t* config) { memset(config, 0, sizeof(*config)); }
void gracht_server_configuration_set_aio_descriptor(gracht_server_configuration_t* config, gracht_handle_t descriptor)
{ config->set_descriptor = descriptor; }
void gracht_server_configuration_set_num_workers(gracht_server_configuration_t* config, int workerCount)
{ (void)config; (void)workerCount; }
int gracht_server_create(gracht_server_configuration_t* config, gracht_server_t** serverOut)
{ (void)config; *serverOut = (gracht_server_t*)0x3000; return 0; }
int gracht_server_add_link(gracht_server_t* server, struct gracht_link* link) { (void)server; (void)link; return 0; }
gracht_conn_t gracht_client_iod(gracht_client_t* client) { (void)client; return CLIENT_IOD; }
void __crt_client_read_message(void) { CHECK(!"the test sends no event of the client"); }
int ioset(int flags) { (void)flags; return 39; }
int ioset_ctrl(int set, int op, int iod, struct ioset_event* event) { (void)set; (void)op; (void)iod; (void)event; return 0; }

int
gracht_server_handle_event(gracht_server_t* server, gracht_conn_t handle, unsigned int events)
{
    (void)server;
    (void)events;
    CHECK(handle == SERVER_IOD);
    g_serverEvents++;
    return 0;
}

int
ioset_wait(int set, struct ioset_event* events, int maxEvents, const struct timespec* until)
{
    (void)set;
    (void)until;
    // A loop that should have ended would wait here for good.
    CHECK(g_waits < g_turns + 1);
    CHECK(maxEvents >= 1);
    g_waits++;
    events[0].events = IOSETIN;
    events[0].data.iod = SERVER_IOD;
    return 1;
}

int usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{ (void)microseconds; (void)until; CHECK(!"the server never lacks a buffer here"); return -1; }
bool usched_is_cancelled(const void* cancellationToken) { (void)cancellationToken; return g_waits >= g_turns; }
uuid_t usched_job_queue(usched_task_fn entry, void* argument) { (void)entry; (void)argument; return 1; }

// Runs the event loop for a number of turns.
static void
__RunLoop(unsigned int turns)
{
    g_turns = turns;
    g_waits = 0;
    __StartGrachtServer(NULL, NULL);
}

static void
__Reset(void)
{
    atomic_store(&g_moduleState, __MODULE_RUNNING);
    g_unloads = 0;
    g_unloadHook = NULL;
    g_answerCount = 0;
    g_driverEvents = 0;
    g_serverEvents = 0;
}

static void
__Stop(void)
{
    struct gracht_message message;

    memset(&message, 0, sizeof(message));
    ctt_driver_stop_invocation(&message);
}

// A stop request runs OnUnload and is answered. A second request, exit() and
// quick_exit() do not run it again. Startup registered the guarded unload.
static void
__TestStopOnce(void)
{
    __Reset();
    __ModuleMain(NULL, NULL);
    CHECK(g_notifies == 1 && g_atExit != NULL && g_atQuickExit != NULL);

    __Stop();
    CHECK(g_unloads == 1 && g_answerCount == 1 && g_answers[0] == OS_EOK);
    __Stop();
    CHECK(g_unloads == 1 && g_answerCount == 2 && g_answers[1] == OS_EOK);
    g_atExit();
    g_atQuickExit();
    CHECK(g_unloads == 1);
    puts("Module stop: OnUnload runs once, every request is answered passed");
}

// exit() first: the stop request then only answers.
static void
__TestExitFirst(void)
{
    __Reset();
    g_atExit();
    CHECK(g_unloads == 1);
    __Stop();
    CHECK(g_unloads == 1 && g_answerCount == 1 && g_answers[0] == OS_EOK);
    g_atQuickExit();
    CHECK(g_unloads == 1);
    puts("Module stop: after exit() the request only answers passed");
}

// A request that comes while OnUnload runs is answered with OS_EBUSY, and
// the loop still hands requests and events to the driver until OnUnload ends.
static void
__RequestAndLoopWhileStopping(void)
{
    __Stop();
    __RunLoop(1);
    CHECK(g_serverEvents == 1 && g_driverEvents == 1);
}

static void
__TestWhileStopping(void)
{
    __Reset();
    g_unloadHook = __RequestAndLoopWhileStopping;
    __Stop();
    CHECK(g_unloads == 1 && g_answerCount == 2);
    CHECK(g_answers[0] == OS_EBUSY && g_answers[1] == OS_EOK);
    puts("Module stop: a request while stopping gets OS_EBUSY, the loop runs until OnUnload ends passed");
}

// A running module hands each event to the driver. A stopped one does not,
// and its loop ends at the next event.
static void
__TestLoop(void)
{
    __Reset();
    __RunLoop(2);
    CHECK(g_waits == 2 && g_driverEvents == 2 && g_serverEvents == 2);

    __Stop();
    g_driverEvents = 0;
    g_serverEvents = 0;
    __RunLoop(3);
    CHECK(g_waits == 1 && g_driverEvents == 0 && g_serverEvents == 0);
    puts("Module stop: the event loop ends and hands nothing on once stopped passed");
}

static void
__TestRemoval(void)
{
    static const enum DeviceRemoveReason reasons[] = {
        DeviceRemoveGone, DeviceRemoveGoneBusNotStopped, DeviceRemoveLeaving
    };
    static const oserr_t  results[] = { OS_EOK, OS_ENOENT, OS_ENOTSUPPORTED };
    struct gracht_message message;

    __Reset();
    memset(&message, 0, sizeof(message));
    for (unsigned int i = 0; i < 3; i++) {
        g_removalResult = results[i];
        ctt_driver_remove_device_invocation(&message, 20 + i, (unsigned int)reasons[i]);
        CHECK(g_removals == i + 1 && g_removedDevice == 20 + i && g_removedReason == reasons[i]);
        CHECK(g_removalAnswerCount == i + 1 && g_removalAnswers[i] == results[i]);
    }

    // A reason the driver does not know never reaches it.
    ctt_driver_remove_device_invocation(&message, 30, DeviceRemoveLeaving + 1);
    CHECK(g_removals == 3 && g_removalAnswerCount == 4 && g_removalAnswers[3] == OS_EINVALPARAMS);
    CHECK(g_unloads == 0);
    puts("Module removal: device and reason reach the driver, its result is sent, unknown reason refused passed");
}

int
main(void)
{
    __TestStopOnce();
    __TestExitFirst();
    __TestWhileStopping();
    __TestLoop();
    __TestRemoval();
    return 0;
}
