/**
 * Host test of the requests that deviced sends to controller drivers
 * (services/deviced/dependency/controller/calls.c). Every request goes through
 * every outcome: an ended controller, a request that could not be sent, a
 * clock that could not be read, a failed or late answer, an answer that does
 * not decode, and each kind of answer of the driver. Each time the test
 * compares what was sent, the result, the outputs and the log lines.
 * See controller_calls_test.py.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// calls.c reads the clock through DmTimeFromNow.
static int __TestTimespecGet(struct timespec* time, int base);
#define timespec_get __TestTimespecGet
#ifndef CONTROLLER_CALLS_SOURCE
#define CONTROLLER_CALLS_SOURCE "../services/deviced/dependency/controller/calls.c"
#endif
#include CONTROLLER_CALLS_SOURCE
#undef timespec_get

#define CHECK(x) do { if (!(x)) { printf("line %d: %s (%s)\n", __LINE__, #x, g_case); exit(1); } } while (0)

#define DRIVER_HANDLE 700U
#define DEVICE_ID     41U

// What the outputs hold before a request, so a changed one is seen.
#define UNTOUCHED 0x5A5AU

// The answers of the fake driver.
#define ANSWER_LEVEL    3U
#define ANSWER_HERTZ    54000000ULL
#define ANSWER_RESOURCE 9U

static const char* g_case = "setup";

static int      g_working;
static int      g_ended;
static int      g_sentResult;
static int      g_clockFails;
static oserr_t  g_waitStatus;
static int      g_decodeResult;
static oserr_t  g_answer;
static char     g_sent[160];
static unsigned g_sends;
static unsigned g_waits;
static unsigned g_abandons;
static unsigned g_decodes;
static uint32_t g_waitMs;
static char     g_waitRequest[64];
static char     g_log[512];
static uint64_t g_outputs[2];

static struct gracht_message_context* g_context;

/******************************************************************************
 * The parts around calls.c.
 *****************************************************************************/

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    size_t  used = strlen(g_log);
    va_list arguments;

    used += (size_t)snprintf(g_log + used, sizeof(g_log) - used, "%s ",
                             level == OSSYSLOGLEVEL_ERROR ? "error" :
                             level == OSSYSLOGLEVEL_WARNING ? "warning" : "other");
    CHECK(used < sizeof(g_log));
    va_start(arguments, format);
    vsnprintf(g_log + used, sizeof(g_log) - used, format, arguments);
    va_end(arguments);
    strncat(g_log, "\n", sizeof(g_log) - strlen(g_log) - 1);
}

static int
__TestTimespecGet(
    _Out_ struct timespec* time,
    _In_  int              base)
{
    CHECK(base == TIME_MONOTONIC);
    if (g_clockFails) {
        return 0;
    }
    time->tv_sec = 100;
    time->tv_nsec = 0;
    return base;
}

gracht_client_t* GetGrachtClient(void) { return (gracht_client_t*)&g_case; }

int
DmControllerIsWorking(
    _In_ struct DmController* controller)
{
    (void)controller;
    return g_working;
}

// As in controller.c: a lost driver ends the controller, and the status goes
// back unchanged.
oserr_t
DmControllerEndIfDriverLost(
    _In_ struct DmController* controller,
    _In_ oserr_t              status)
{
    CHECK(controller->Target.DeviceId == DEVICE_ID);
    if (status == OS_ECONNABORTED) {
        g_ended++;
    }
    return status;
}

void
RequestAbandon(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request)
{
    CHECK(context == g_context && request != NULL);
    g_abandons++;
}

oserr_t
RequestWait(
    _In_ struct gracht_message_context* context,
    _In_ const char*                    request,
    _In_ const struct timespec*         deadline,
    _In_ uint32_t                       pollMs)
{
    CHECK(context == g_context && pollMs == DM_CONTROLLER_CALL_POLL_MS);
    g_waits++;
    g_waitMs = (uint32_t)((deadline->tv_sec - 100) * 1000 + deadline->tv_nsec / 1000000);
    snprintf(g_waitRequest, sizeof(g_waitRequest), "%s", request);
    return g_waitStatus;
}

/******************************************************************************
 * The client functions that gracht generates from the contracts.
 *****************************************************************************/

// Records one sent request with its arguments, and checks where it goes.
static int
__Send(
    _In_ struct gracht_message_context* context,
    _In_ uuid_t                         deviceId,
    _In_ const char*                    format,
    ...)
{
    struct vali_link_message* message = (struct vali_link_message*)context;
    va_list                   arguments;

    CHECK(deviceId == DEVICE_ID);
    CHECK(message->address.Type == IPC_ADDRESS_HANDLE && message->address.Data.GlobalHandleID == DRIVER_HANDLE);
    va_start(arguments, format);
    vsnprintf(g_sent, sizeof(g_sent), format, arguments);
    va_end(arguments);
    g_context = context;
    g_sends++;
    return g_sentResult;
}

// Reads the answer to the request that was sent last.
static int
__Decode(
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       result)
{
    CHECK(context == g_context && g_waits == 1);
    g_decodes++;
    if (g_decodeResult == 0) {
        *result = g_answer;
    }
    return g_decodeResult;
}

#define __CLIENT gracht_client_t* client, struct gracht_message_context* context
#define __RESULT(name) int name##_result(__CLIENT, oserr_t* result) { (void)client; return __Decode(context, result); }

int ctt_gpio_set_direction(__CLIENT, const uuid_t device, const uint32_t line, const enum ctt_gpio_direction direction,
    const uint32_t value)
{ (void)client; return __Send(context, device, "gpio_set_direction %u %u %u", line, (uint32_t)direction, value); }
__RESULT(ctt_gpio_set_direction)

int ctt_gpio_set_value(__CLIENT, const uuid_t device, const uint32_t line, const uint32_t value)
{ (void)client; return __Send(context, device, "gpio_set_value %u %u", line, value); }
__RESULT(ctt_gpio_set_value)

int ctt_gpio_get_value(__CLIENT, const uuid_t device, const uint32_t line)
{ (void)client; return __Send(context, device, "gpio_get_value %u", line); }
int ctt_gpio_get_value_result(__CLIENT, oserr_t* result, uint32_t* value)
{ (void)client; *value = ANSWER_LEVEL; return __Decode(context, result); }

int ctt_gpio_interrupt_route(__CLIENT, const uuid_t device, const uint32_t pin, const uint32_t flags)
{ (void)client; return __Send(context, device, "gpio_interrupt_route %u %u", pin, flags); }
int ctt_gpio_interrupt_route_result(__CLIENT, oserr_t* result, enum ctt_gpio_route* kind, uint32_t* resource)
{ (void)client; *kind = CTT_GPIO_ROUTE_DIRECT; *resource = ANSWER_RESOURCE; return __Decode(context, result); }

int ctt_gpio_interrupt_connect(__CLIENT, const uuid_t device, const uint32_t pin, const uint32_t flags,
    const uint32_t line)
{ (void)client; return __Send(context, device, "gpio_interrupt_connect %u %u %u", pin, flags, line); }
__RESULT(ctt_gpio_interrupt_connect)

int ctt_gpio_interrupt_disconnect(__CLIENT, const uuid_t device, const uint32_t pin)
{ (void)client; return __Send(context, device, "gpio_interrupt_disconnect %u", pin); }
__RESULT(ctt_gpio_interrupt_disconnect)

int ctt_clock_get_enabled(__CLIENT, const uuid_t device, const uint32_t clock)
{ (void)client; return __Send(context, device, "clock_get_enabled %u", clock); }
int ctt_clock_get_enabled_result(__CLIENT, oserr_t* result, uint8_t* enabled)
{ (void)client; *enabled = ANSWER_LEVEL; return __Decode(context, result); }

int ctt_clock_set_enabled(__CLIENT, const uuid_t device, const uint32_t clock, const uint8_t enabled)
{ (void)client; return __Send(context, device, "clock_set_enabled %u %u", clock, enabled); }
__RESULT(ctt_clock_set_enabled)

int ctt_clock_get_rate(__CLIENT, const uuid_t device, const uint32_t clock)
{ (void)client; return __Send(context, device, "clock_get_rate %u", clock); }
int ctt_clock_get_rate_result(__CLIENT, oserr_t* result, uint64_t* rate)
{ (void)client; *rate = ANSWER_HERTZ; return __Decode(context, result); }

int ctt_clock_set_min_rate(__CLIENT, const uuid_t device, const uint32_t clock, const uint64_t rate)
{ (void)client; return __Send(context, device, "clock_set_min_rate %u %llu", clock, (unsigned long long)rate); }
int ctt_clock_set_min_rate_result(__CLIENT, oserr_t* result, uint64_t* rate)
{ (void)client; *rate = ANSWER_HERTZ; return __Decode(context, result); }

int ctt_firmware_stop_display(__CLIENT, const uuid_t device)
{ (void)client; return __Send(context, device, "firmware_stop_display"); }
__RESULT(ctt_firmware_stop_display)

int ctt_pins_apply(__CLIENT, const uuid_t device, const char* pin, const char* function, const enum ctt_pin_bias bias)
{ (void)client; return __Send(context, device, "pins_apply %s %s %u", pin, function, (uint32_t)bias); }
__RESULT(ctt_pins_apply)

int ctt_pins_restore(__CLIENT, const uuid_t device, const char* pin)
{ (void)client; return __Send(context, device, "pins_restore %s", pin); }
__RESULT(ctt_pins_restore)

int ctt_reset_assert(__CLIENT, const uuid_t device, const uint32_t line)
{ (void)client; return __Send(context, device, "reset_assert %u", line); }
__RESULT(ctt_reset_assert)

int ctt_reset_deassert(__CLIENT, const uuid_t device, const uint32_t line)
{ (void)client; return __Send(context, device, "reset_deassert %u", line); }
__RESULT(ctt_reset_deassert)

int ctt_power_domain_set_enabled(__CLIENT, const uuid_t device, const uint32_t domain, const uint8_t enabled)
{ (void)client; return __Send(context, device, "power_domain_set_enabled %u %u", domain, enabled); }
__RESULT(ctt_power_domain_set_enabled)

/******************************************************************************
 * One entry for each request of calls.h.
 *****************************************************************************/

static oserr_t __GpioSetDirection(struct DmController* c)
{ return DmControllerGpioSetDirection(c, 11, DM_GPIO_OUTPUT, 1); }
static oserr_t __GpioSetValue(struct DmController* c) { return DmControllerGpioSetValue(c, 12, 1); }
static oserr_t __InterruptConnect(struct DmController* c) { return DmControllerGpioInterruptConnect(c, 15, 6, 750); }
static oserr_t __InterruptDisconnect(struct DmController* c) { return DmControllerGpioInterruptDisconnect(c, 16); }
static oserr_t __ClockStart(struct DmController* c) { return DmControllerClockSetEnabled(c, 21, 0x100); }
static oserr_t __ClockStop(struct DmController* c) { return DmControllerClockSetEnabled(c, 21, 0); }
static oserr_t __StopDisplay(struct DmController* c) { return DmControllerFirmwareStopDisplay(c); }
static oserr_t __PinsApply(struct DmController* c)
{ return DmControllerPinsApply(c, "gpio14", "uart0", DM_PIN_BIAS_PULL_UP); }
static oserr_t __PinsRestore(struct DmController* c) { return DmControllerPinsRestore(c, "gpio14"); }
static oserr_t __ResetAssert(struct DmController* c) { return DmControllerResetAssert(c, 31); }
static oserr_t __ResetDeassert(struct DmController* c) { return DmControllerResetDeassert(c, 32); }
static oserr_t __DomainOn(struct DmController* c) { return DmControllerPowerDomainSetEnabled(c, 33, 0x100); }
static oserr_t __DomainOff(struct DmController* c) { return DmControllerPowerDomainSetEnabled(c, 33, 0); }

static oserr_t
__GpioGetValue(
    _In_ struct DmController* controller)
{
    uint32_t value = UNTOUCHED;
    oserr_t  status = DmControllerGpioGetValue(controller, 13, &value);

    g_outputs[0] = value;
    return status;
}

static oserr_t
__InterruptRoute(
    _In_ struct DmController* controller)
{
    uint32_t kind = UNTOUCHED;
    uint32_t resource = UNTOUCHED;
    oserr_t  status = DmControllerGpioInterruptRoute(controller, 14, 5, &kind, &resource);

    g_outputs[0] = kind;
    g_outputs[1] = resource;
    return status;
}

static oserr_t
__ClockGetEnabled(
    _In_ struct DmController* controller)
{
    int     enabled = UNTOUCHED;
    oserr_t status = DmControllerClockGetEnabled(controller, 22, &enabled);

    g_outputs[0] = (uint64_t)enabled;
    return status;
}

static oserr_t
__ClockGetRate(
    _In_ struct DmController* controller)
{
    uint64_t rate = UNTOUCHED;
    oserr_t  status = DmControllerClockGetRate(controller, 23, &rate);

    g_outputs[0] = rate;
    return status;
}

static oserr_t
__ClockSetMinRate(
    _In_ struct DmController* controller)
{
    uint64_t rate = UNTOUCHED;
    oserr_t  status = DmControllerClockSetMinRate(controller, 24, 0x100000001ULL, &rate);

    g_outputs[0] = rate;
    return status;
}

// Name and Number are what the log lines say. Outputs are what the request
// writes when the driver answers OS_EOK. UNTOUCHED stands for no output.
struct __TestRequest {
    oserr_t   (*Call)(struct DmController* controller);
    const char* Sent;
    const char* Name;
    uint32_t    Number;
    uint32_t    DeadlineMs;
    uint64_t    Outputs[2];
};

static const struct __TestRequest g_requests[] = {
    { __GpioSetDirection, "gpio_set_direction 11 2 1", "gpio set_direction", 11, 1000, { UNTOUCHED, UNTOUCHED } },
    { __GpioSetValue, "gpio_set_value 12 1", "gpio set_value", 12, 1000, { UNTOUCHED, UNTOUCHED } },
    { __GpioGetValue, "gpio_get_value 13", "gpio get_value", 13, 1000, { ANSWER_LEVEL, UNTOUCHED } },
    { __InterruptRoute, "gpio_interrupt_route 14 5", "gpio interrupt_route", 14, 1000,
      { CTT_GPIO_ROUTE_DIRECT, ANSWER_RESOURCE } },
    { __InterruptConnect, "gpio_interrupt_connect 15 6 750", "gpio interrupt_connect", 15, 1000,
      { UNTOUCHED, UNTOUCHED } },
    { __InterruptDisconnect, "gpio_interrupt_disconnect 16", "gpio interrupt_disconnect", 16, 1000,
      { UNTOUCHED, UNTOUCHED } },
    { __ClockStart, "clock_set_enabled 21 1", "clock set_enabled", 21, 1000, { UNTOUCHED, UNTOUCHED } },
    { __ClockStop, "clock_set_enabled 21 0", "clock set_enabled", 21, 1000, { UNTOUCHED, UNTOUCHED } },
    { __ClockGetEnabled, "clock_get_enabled 22", "clock get_enabled", 22, 1000, { 1, UNTOUCHED } },
    { __ClockGetRate, "clock_get_rate 23", "clock get_rate", 23, 1000, { ANSWER_HERTZ, UNTOUCHED } },
    { __ClockSetMinRate, "clock_set_min_rate 24 4294967297", "clock set_min_rate", 24, 1000,
      { ANSWER_HERTZ, UNTOUCHED } },
    { __StopDisplay, "firmware_stop_display", "firmware stop_display", 0, 3500, { UNTOUCHED, UNTOUCHED } },
    { __PinsApply, "pins_apply gpio14 uart0 2", "pins apply", 0, 1000, { UNTOUCHED, UNTOUCHED } },
    { __PinsRestore, "pins_restore gpio14", "pins restore", 0, 1000, { UNTOUCHED, UNTOUCHED } },
    { __ResetAssert, "reset_assert 31", "reset assert", 31, 1000, { UNTOUCHED, UNTOUCHED } },
    { __ResetDeassert, "reset_deassert 32", "reset deassert", 32, 1000, { UNTOUCHED, UNTOUCHED } },
    { __DomainOn, "power_domain_set_enabled 33 1", "power domain set_enabled", 33, 1000, { UNTOUCHED, UNTOUCHED } },
    { __DomainOff, "power_domain_set_enabled 33 0", "power domain set_enabled", 33, 1000, { UNTOUCHED, UNTOUCHED } }
};

// Runs a request and checks what every outcome has in common: how often each
// step ran, whether the controller was ended, and the log lines.
static void
__Run(
    _In_ const struct __TestRequest* request,
    _In_ oserr_t                     expected,
    _In_ unsigned int                sends,
    _In_ unsigned int                waits,
    _In_ unsigned int                decodes,
    _In_ const char*                 log)
{
    static struct DmController controller;

    memset(&controller, 0, sizeof(controller));
    controller.Target.DriverHandle = DRIVER_HANDLE;
    controller.Target.DeviceId = DEVICE_ID;
    g_ended = 0;
    g_sends = g_waits = g_abandons = g_decodes = 0;
    g_sent[0] = g_log[0] = '\0';
    g_outputs[0] = g_outputs[1] = UNTOUCHED;

    CHECK(request->Call(&controller) == expected);
    CHECK(g_sends == sends && g_waits == waits && g_decodes == decodes);
    CHECK(g_ended == (expected == OS_ECONNABORTED));
    if (sends != 0) {
        CHECK(!strcmp(g_sent, request->Sent));
    }
    if (waits != 0) {
        CHECK(g_waitMs == request->DeadlineMs && !strcmp(g_waitRequest, request->Name));
    }
    if (strcmp(g_log, log) != 0) {
        printf("logged:\n%sexpected:\n%s", g_log, log);
    }
    CHECK(!strcmp(g_log, log));
    if (expected != OS_EOK) {
        CHECK(g_outputs[0] == UNTOUCHED && g_outputs[1] == UNTOUCHED);
    }
}

// The outcomes before an answer has arrived.
static void
__TestWithoutAnswer(
    _In_ const struct __TestRequest* request)
{
    static const oserr_t waits[] = { OS_ETIMEOUT, OS_ECONNABORTED, OS_EUNKNOWN };
    char                 log[256];

    // An ended controller gets no request.
    g_working = 0;
    __Run(request, OS_ENOTCONNECTED, 0, 0, 0, "");
    g_working = 1;

    // A request that could not be sent means that the driver is gone.
    g_sentResult = -3;
    snprintf(log, sizeof(log), "warning __ControllerAwaitWithin: %s %u for device %u could not be sent (-3)\n",
             request->Name, request->Number, DEVICE_ID);
    __Run(request, OS_ECONNABORTED, 1, 0, 0, log);
    CHECK(g_abandons == 0);
    g_sentResult = 0;

    // Without the time there is no deadline, so the request is abandoned.
    g_clockFails = 1;
    snprintf(log, sizeof(log), "error __ControllerWait: %s could not read the clock\n", request->Name);
    __Run(request, OS_EUNKNOWN, 1, 0, 0, log);
    CHECK(g_abandons == 1);
    g_clockFails = 0;

    // RequestWait logs its own failures and abandons the request.
    for (size_t i = 0; i < SIZEOF_ARRAY(waits); i++) {
        g_waitStatus = waits[i];
        __Run(request, waits[i], 1, 1, 0, "");
        CHECK(g_abandons == 0);
    }
    g_waitStatus = OS_EOK;
}

static void
__TestAnswers(
    _In_ const struct __TestRequest* request)
{
    // The driver's own result is passed on unchanged. OS_ECONNABORTED from
    // the driver ends the controller like a lost driver.
    static const oserr_t answers[] = { OS_ENOTSUPPORTED, OS_EDEVFAULT, OS_EBUSY, OS_ECONNABORTED };
    char                 log[256];

    // An answer that does not decode leaves the controller working.
    g_decodeResult = -1;
    snprintf(log, sizeof(log), "error __ControllerUndecoded: answer to %s %u for device %u could not be decoded (%u)\n",
             request->Name, request->Number, DEVICE_ID, OS_EPROTOCOL);
    __Run(request, OS_EPROTOCOL, 1, 1, 1, log);
    g_decodeResult = 0;

    for (size_t i = 0; i < SIZEOF_ARRAY(answers); i++) {
        g_answer = answers[i];
        __Run(request, answers[i], 1, 1, 1, "");
    }
    g_answer = OS_EOK;
    __Run(request, OS_EOK, 1, 1, 1, "");
    CHECK(g_outputs[0] == request->Outputs[0] && g_outputs[1] == request->Outputs[1]);
}

int
main(void)
{
    g_working = 1;
    g_answer = OS_EOK;
    g_waitStatus = OS_EOK;
    for (size_t i = 0; i < SIZEOF_ARRAY(g_requests); i++) {
        g_case = g_requests[i].Sent;
        __TestWithoutAnswer(&g_requests[i]);
        __TestAnswers(&g_requests[i]);
    }
    printf("Controller requests: %u requests through every outcome passed\n", (unsigned int)SIZEOF_ARRAY(g_requests));
    return 0;
}
