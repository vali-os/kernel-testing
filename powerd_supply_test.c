// Exercises powerd's battery and AC adapter registry and RPC handlers
// (services/powerd/supply.c and services/powerd/main.c).

#include <os/types/capabilities.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

#ifndef SUPPLY_SOURCE
#define SUPPLY_SOURCE "../services/powerd/supply.c"
#endif
#include SUPPLY_SOURCE

static oserr_t                    g_lastBatteryResult = OS_EUNKNOWN;
static uint32_t                   g_lastBatteryId = 0;
static struct sys_battery_info    g_lastBatteryInfo;
static PowerBatteryStorage_t      g_lastBatteryStorage;
static unsigned int               g_batteryReplies;
static unsigned int               g_batteryBroadcasts;
static struct sys_battery_info    g_broadcastBatteryInfo;
static PowerBatteryStorage_t      g_broadcastBatteryStorage;

static oserr_t                    g_lastAcResult = OS_EUNKNOWN;
static uint32_t                   g_lastAcId = 0;
static struct sys_ac_adapter_info g_lastAcInfo;
static PowerAcAdapterStorage_t    g_lastAcStorage;
static unsigned int               g_acReplies;
static unsigned int               g_acBroadcasts;
static struct sys_ac_adapter_info g_broadcastAcInfo;
static PowerAcAdapterStorage_t    g_broadcastAcStorage;

static int __TestShutdownResponse(struct gracht_message* message, oserr_t result)
{ (void)message; (void)result; return 0; }

static int __TestGetBatteryResponse(struct gracht_message* message, oserr_t result, struct sys_battery_info* info)
{
    (void)message;
    g_lastBatteryResult = result;
    g_batteryReplies++;
    if (info != NULL) {
        g_lastBatteryInfo = *info;
        if (info->name != NULL) {
            strncpy(g_lastBatteryStorage.Name, info->name, sizeof(g_lastBatteryStorage.Name) - 1);
            g_lastBatteryStorage.Name[sizeof(g_lastBatteryStorage.Name) - 1] = '\0';
        } else {
            g_lastBatteryStorage.Name[0] = '\0';
        }
        if (info->model != NULL) {
            strncpy(g_lastBatteryStorage.Model, info->model, sizeof(g_lastBatteryStorage.Model) - 1);
            g_lastBatteryStorage.Model[sizeof(g_lastBatteryStorage.Model) - 1] = '\0';
        } else {
            g_lastBatteryStorage.Model[0] = '\0';
        }
        g_lastBatteryInfo.name = g_lastBatteryStorage.Name;
        g_lastBatteryInfo.model = g_lastBatteryStorage.Model;
    }
    return 0;
}

static int __TestGetAcResponse(struct gracht_message* message, oserr_t result, struct sys_ac_adapter_info* info)
{
    (void)message;
    g_lastAcResult = result;
    g_acReplies++;
    if (info != NULL) {
        g_lastAcInfo = *info;
        if (info->name != NULL) {
            strncpy(g_lastAcStorage.Name, info->name, sizeof(g_lastAcStorage.Name) - 1);
            g_lastAcStorage.Name[sizeof(g_lastAcStorage.Name) - 1] = '\0';
        } else {
            g_lastAcStorage.Name[0] = '\0';
        }
        g_lastAcInfo.name = g_lastAcStorage.Name;
    }
    return 0;
}

static int __TestReportBatteryResponse(struct gracht_message* message, oserr_t result, uint32_t id)
{
    (void)message;
    g_lastBatteryResult = result;
    g_lastBatteryId = id;
    g_batteryReplies++;
    return 0;
}

static int __TestReportAcResponse(struct gracht_message* message, oserr_t result, uint32_t id)
{
    (void)message;
    g_lastAcResult = result;
    g_lastAcId = id;
    g_acReplies++;
    return 0;
}

static int __TestBroadcastBattery(gracht_server_t* server, const struct sys_battery_info* info)
{
    CHECK(server == (gracht_server_t*)0x2000);
    g_batteryBroadcasts++;
    g_broadcastBatteryInfo = *info;
    strncpy(g_broadcastBatteryStorage.Name, info->name, sizeof(g_broadcastBatteryStorage.Name) - 1);
    g_broadcastBatteryStorage.Name[sizeof(g_broadcastBatteryStorage.Name) - 1] = '\0';
    g_broadcastBatteryInfo.name = g_broadcastBatteryStorage.Name;
    return 0;
}

static int __TestBroadcastAc(gracht_server_t* server, const struct sys_ac_adapter_info* info)
{
    CHECK(server == (gracht_server_t*)0x2000);
    g_acBroadcasts++;
    g_broadcastAcInfo = *info;
    strncpy(g_broadcastAcStorage.Name, info->name, sizeof(g_broadcastAcStorage.Name) - 1);
    g_broadcastAcStorage.Name[sizeof(g_broadcastAcStorage.Name) - 1] = '\0';
    g_broadcastAcInfo.name = g_broadcastAcStorage.Name;
    return 0;
}

#define sys_power_shutdown_response __TestShutdownResponse
#define sys_power_get_battery_response __TestGetBatteryResponse
#define sys_power_get_ac_adapter_response __TestGetAcResponse
#define sys_power_report_battery_response __TestReportBatteryResponse
#define sys_power_report_ac_adapter_response __TestReportAcResponse
#define sys_power_event_battery_changed_all __TestBroadcastBattery
#define sys_power_event_ac_adapter_changed_all __TestBroadcastAc
#ifndef MAIN_SOURCE
#define MAIN_SOURCE "../services/powerd/main.c"
#endif
#include MAIN_SOURCE

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    (void)level;
    (void)format;
}

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)type; memset(mutex, 0, sizeof(*mutex)); }
void usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }
void PowerShutdownInitialize(void) {}
oserr_t PowerShutdown(unsigned int kind, uint64_t principal) { (void)kind; (void)principal; return OS_EOK; }
int gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{ (void)server; (void)protocol; return 0; }
gracht_protocol_t sys_power_server_protocol;

static struct gracht_message
__Caller(uint32_t capabilities)
{
    struct gracht_message message;

    memset(&message, 0, sizeof(message));
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 0x42;
    message.security.capabilities = capabilities;
    return message;
}

static struct sys_battery_info
__MakeBattery(const char* name, uint32_t percentage, const char* model)
{
    struct sys_battery_info info;

    sys_battery_info_init(&info);
    info.name = (char*)name;
    info.presence = SYS_BATTERY_PRESENCE_PRESENT;
    info.unit = SYS_BATTERY_UNIT_MWH;
    info.technology = SYS_BATTERY_TECHNOLOGY_SECONDARY;
    info.state = 0x02U;
    info.percentage = percentage;
    info.design_capacity = 50000;
    info.last_full_capacity = 48000;
    info.design_voltage_mv = 11400;
    info.remaining_capacity = (48000U * percentage) / 100U;
    info.present_voltage_mv = 12000;
    info.model = (char*)model;
    info.serial = "SN1";
    info.battery_type = "LION";
    info.oem_info = "VALI";
    return info;
}

static void
__ResetCounters(void)
{
    g_lastBatteryResult = OS_EUNKNOWN;
    g_lastBatteryId = 0;
    g_batteryReplies = 0;
    g_batteryBroadcasts = 0;
    g_lastAcResult = OS_EUNKNOWN;
    g_lastAcId = 0;
    g_acReplies = 0;
    g_acBroadcasts = 0;
}

static void
__TestCapabilities(void)
{
    struct gracht_message      unprivileged = __Caller(0);
    struct sys_battery_info    bat = __MakeBattery("\\_SB_.BAT0", 75, "TEST");
    struct sys_ac_adapter_info ac = { .id = 0, .name = "\\_SB_.AC0_", .state = SYS_AC_ADAPTER_STATE_ONLINE };

    __ResetCounters();
    sys_power_report_battery_invocation(&unprivileged, &bat);
    CHECK(g_batteryReplies == 1 && g_lastBatteryResult == OS_EPERMISSIONS && g_lastBatteryId == 0);
    CHECK(g_batteryBroadcasts == 0);

    sys_power_report_ac_adapter_invocation(&unprivileged, &ac);
    CHECK(g_acReplies == 1 && g_lastAcResult == OS_EPERMISSIONS && g_lastAcId == 0);
    CHECK(g_acBroadcasts == 0);

    // Unprivileged callers can still query supplies.
    sys_power_get_battery_invocation(&unprivileged, 0);
    CHECK(g_lastBatteryResult == OS_ENOENT);
    sys_power_get_ac_adapter_invocation(&unprivileged, 0);
    CHECK(g_lastAcResult == OS_ENOENT);
}

static void
__TestValidation(void)
{
    struct gracht_message      privileged = __Caller(CAPABILITY_FIRMWARE_ACCESS);
    struct sys_battery_info    bat;
    struct sys_ac_adapter_info ac;
    char                       tooLong[POWERD_MAX_SUPPLY_NAME + 4];

    memset(tooLong, 'A', sizeof(tooLong) - 1);
    tooLong[sizeof(tooLong) - 1] = '\0';

    __ResetCounters();
    bat = __MakeBattery("", 50, "M");
    sys_power_report_battery_invocation(&privileged, &bat);
    CHECK(g_lastBatteryResult == OS_EINVALPARAMS && g_batteryBroadcasts == 0);

    bat = __MakeBattery(tooLong, 50, "M");
    sys_power_report_battery_invocation(&privileged, &bat);
    CHECK(g_lastBatteryResult == OS_EINVALPARAMS && g_batteryBroadcasts == 0);

    bat = __MakeBattery("\\_SB_.BATX", 50, "M");
    bat.presence = (enum sys_battery_presence)9;
    sys_power_report_battery_invocation(&privileged, &bat);
    CHECK(g_lastBatteryResult == OS_EINVALPARAMS && g_batteryBroadcasts == 0);

    bat = __MakeBattery("\\_SB_.BATX", 50, "M");
    bat.unit = (enum sys_battery_unit)9;
    sys_power_report_battery_invocation(&privileged, &bat);
    CHECK(g_lastBatteryResult == OS_EINVALPARAMS && g_batteryBroadcasts == 0);

    bat = __MakeBattery("\\_SB_.BATX", 50, "M");
    bat.technology = (enum sys_battery_technology)9;
    sys_power_report_battery_invocation(&privileged, &bat);
    CHECK(g_lastBatteryResult == OS_EINVALPARAMS && g_batteryBroadcasts == 0);

    ac = (struct sys_ac_adapter_info){ .name = "", .state = SYS_AC_ADAPTER_STATE_ONLINE };
    sys_power_report_ac_adapter_invocation(&privileged, &ac);
    CHECK(g_lastAcResult == OS_EINVALPARAMS && g_acBroadcasts == 0);

    ac = (struct sys_ac_adapter_info){ .name = "\\_SB_.AC0_", .state = (enum sys_ac_adapter_state)9 };
    sys_power_report_ac_adapter_invocation(&privileged, &ac);
    CHECK(g_lastAcResult == OS_EINVALPARAMS && g_acBroadcasts == 0);
}

static void
__TestUpsertAndPagination(void)
{
    struct gracht_message      privileged = __Caller(CAPABILITY_FIRMWARE_ACCESS);
    struct gracht_message      reader = __Caller(0);
    struct sys_battery_info    bat0 = __MakeBattery("\\_SB_.BAT0", 75, "MODEL-0");
    struct sys_battery_info    bat1 = __MakeBattery("\\_SB_.BAT1", 50, "MODEL-1");
    struct sys_ac_adapter_info ac0 = { .name = "\\_SB_.AC0_", .state = SYS_AC_ADAPTER_STATE_ONLINE };
    uint32_t                   id0;
    uint32_t                   id1;
    uint32_t                   acId;

    __ResetCounters();
    sys_power_report_battery_invocation(&privileged, &bat0);
    CHECK(g_lastBatteryResult == OS_EOK && g_lastBatteryId == 1 && g_batteryBroadcasts == 1);
    CHECK(!strcmp(g_broadcastBatteryInfo.name, "\\_SB_.BAT0") && g_broadcastBatteryInfo.id == 1);
    id0 = g_lastBatteryId;

    sys_power_report_battery_invocation(&privileged, &bat1);
    CHECK(g_lastBatteryResult == OS_EOK && g_lastBatteryId == 2 && g_batteryBroadcasts == 2);
    id1 = g_lastBatteryId;

    // Updating an existing battery keeps its stable ID and broadcasts again.
    bat0.percentage = 82;
    bat0.state = 0x0A;
    sys_power_report_battery_invocation(&privileged, &bat0);
    CHECK(g_lastBatteryResult == OS_EOK && g_lastBatteryId == id0 && g_batteryBroadcasts == 3);
    CHECK(g_broadcastBatteryInfo.percentage == 82 && g_broadcastBatteryInfo.state == 0x0A);

    // Paginate through batteries in ID order.
    sys_power_get_battery_invocation(&reader, 0);
    CHECK(g_lastBatteryResult == OS_EOK && g_lastBatteryInfo.id == id0);
    CHECK(!strcmp(g_lastBatteryInfo.name, "\\_SB_.BAT0") && g_lastBatteryInfo.percentage == 82);

    sys_power_get_battery_invocation(&reader, id0);
    CHECK(g_lastBatteryResult == OS_EOK && g_lastBatteryInfo.id == id1);
    CHECK(!strcmp(g_lastBatteryInfo.name, "\\_SB_.BAT1") && g_lastBatteryInfo.percentage == 50);

    sys_power_get_battery_invocation(&reader, id1);
    CHECK(g_lastBatteryResult == OS_ENOENT);

    // AC adapter upsert and pagination.
    sys_power_report_ac_adapter_invocation(&privileged, &ac0);
    CHECK(g_lastAcResult == OS_EOK && g_lastAcId == 1 && g_acBroadcasts == 1);
    acId = g_lastAcId;

    ac0.state = SYS_AC_ADAPTER_STATE_OFFLINE;
    sys_power_report_ac_adapter_invocation(&privileged, &ac0);
    CHECK(g_lastAcResult == OS_EOK && g_lastAcId == acId && g_acBroadcasts == 2);
    CHECK(g_broadcastAcInfo.state == SYS_AC_ADAPTER_STATE_OFFLINE);

    sys_power_get_ac_adapter_invocation(&reader, 0);
    CHECK(g_lastAcResult == OS_EOK && g_lastAcInfo.id == acId);
    CHECK(g_lastAcInfo.state == SYS_AC_ADAPTER_STATE_OFFLINE);

    sys_power_get_ac_adapter_invocation(&reader, acId);
    CHECK(g_lastAcResult == OS_ENOENT);
}

static void
__TestCapacityLimits(void)
{
    struct gracht_message      privileged = __Caller(CAPABILITY_FIRMWARE_ACCESS);
    struct sys_battery_info    bat;
    struct sys_ac_adapter_info ac;
    char                       name[32];

    PowerSupplyInitialize();
    __ResetCounters();
    for (uint32_t i = 0; i < POWERD_MAX_BATTERIES; i++) {
        snprintf(name, sizeof(name), "\\_SB_.BAT%u", i);
        bat = __MakeBattery(name, 10 + i, "LIM");
        sys_power_report_battery_invocation(&privileged, &bat);
        CHECK(g_lastBatteryResult == OS_EOK && g_lastBatteryId == i + 1);
    }
    bat = __MakeBattery("\\_SB_.BATX", 10, "LIM");
    sys_power_report_battery_invocation(&privileged, &bat);
    CHECK(g_lastBatteryResult == OS_EBUFFER && g_lastBatteryId == 0 && g_batteryBroadcasts == POWERD_MAX_BATTERIES);

    for (uint32_t i = 0; i < POWERD_MAX_AC_ADAPTERS; i++) {
        snprintf(name, sizeof(name), "\\_SB_.AC%u_", i);
        ac = (struct sys_ac_adapter_info){ .name = name, .state = SYS_AC_ADAPTER_STATE_ONLINE };
        sys_power_report_ac_adapter_invocation(&privileged, &ac);
        CHECK(g_lastAcResult == OS_EOK && g_lastAcId == i + 1);
    }
    ac = (struct sys_ac_adapter_info){ .name = "\\_SB_.ACX_", .state = SYS_AC_ADAPTER_STATE_ONLINE };
    sys_power_report_ac_adapter_invocation(&privileged, &ac);
    CHECK(g_lastAcResult == OS_EBUFFER && g_lastAcId == 0 && g_acBroadcasts == POWERD_MAX_AC_ADAPTERS);
}

int
main(void)
{
    struct ServiceStartupOptions options = { .Server = (gracht_server_t*)0x2000 };

    ServiceInitialize(&options);
    __TestCapabilities();
    __TestValidation();
    __TestUpsertAndPagination();
    __TestCapacityLimits();
    puts("powerd: supply registry and RPC tests passed");
    return 0;
}
