// Checks the Qualcomm TLMM driver (modules/platform/qcom-tlmm, stage N4 of
// docs/acpi-input-design.md) on a POSIX host: the route rule against the 17
// interrupt resources of the Asus Zenbook A16's \_SB.GIO0, the table from
// GIC lines to PDC pins, and the PDC writes against a register model.
//
// The model is the only device I/O the driver may do: the PDC window that
// deviced hands over among the device's resources (decision 2 of
// 2026-12-14, "register-windows"), the version register read once at start,
// and the IRQ_CFG of the PDC pin of a pin deviced connects or disconnects.
// The fake kernel refuses a window registration by the driver, as the real
// one does for a process without deviceio-management. Any other device I/O
// call, offset or width fails the test, and so does a read of the PDC
// before the start line that names it. qcom_tlmm_test.py builds it with
// main.c, device.c and route.c of the driver.
#include <assert.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ctt_driver_service_server.h>
#include <ctt_gpio_service_server.h>
#include <ddk/devices/connections.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/firmware-node.h>
#include <ddk/devices/resources.h>
#include <ddk/io.h>
#include <ddk/utils.h>
#include <os/usched/cond.h>
#include <os/usched/mutex.h>

#include "route.h"

#define DEVICE_ID      7U
#define OTHER_ID       8U
#define PDC_WINDOW_ID  0x77U
#define PDC_PINS       256U
#define RESOURCES      17U
#define CFG(pin)       (0x110U + 4U * (pin))
#define VERSION_REG    0x1000U

// Driver entry points of main.c.
oserr_t OnLoad(void);
void    OnUnload(void);

/////////////////////////////////////////////////////////////////////////////
// The log

static char g_log[16384];
static int  g_errors;

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    size_t  used = strlen(g_log);
    va_list arguments;

    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
    va_start(arguments, format);
    vsnprintf(g_log + used, sizeof(g_log) - used, format, arguments);
    va_end(arguments);
    used = strlen(g_log);
    snprintf(g_log + used, sizeof(g_log) - used, "\n");
}

static int
__Logged(const char* text)
{
    return strstr(g_log, text) != NULL;
}

/////////////////////////////////////////////////////////////////////////////
// The PDC register model

static int      g_inHandler;
static enum DeviceStage g_stage = DeviceStop;
static uint32_t g_pdcCfg[PDC_PINS];
static uint32_t g_pdcVersion = 0x00030800U;
static int      g_pdcRegistered;
static int      g_pdcMapped;
static unsigned g_versionReads;
static unsigned g_accesses;
// Every write, as PDC pin and value, in order.
static struct {
    uint32_t Pin;
    uint32_t Value;
} g_writes[64];
static unsigned g_writeCount;

static unsigned g_registrations;
static int      g_noWindow;
static int      g_failAcquire;

// The kernel refuses a window registration from a process without
// deviceio-management, which only deviced holds. The driver must take the
// PDC from its resources and never register device I/O itself.
oserr_t
DeviceIoCreateMemory(DeviceIo_t* io, uintptr_t physicalBase, size_t length)
{
    (void)io;
    (void)physicalBase;
    (void)length;
    g_registrations++;
    return OS_EPERMISSIONS;
}

// The resources deviced hands over: GIO0's range of _CRS, then the PDC
// window of the manifest, registered by deviced. With g_noWindow the
// manifest declares none.
oserr_t
DeviceGetResources(uuid_t device, struct DeviceResources* resources)
{
    assert(!g_inHandler && (device == DEVICE_ID || device == OTHER_ID) && g_stage == DevicePrepare);
    memset(resources, 0, sizeof(*resources));
    resources->Count = g_noWindow ? 1 : 2;
    resources->Registers[0].Id = 0x76;
    resources->Registers[0].Type = DeviceIoMemoryBased;
    resources->Registers[0].Access.Memory.PhysicalBase = 0xF100000;
    resources->Registers[0].Access.Memory.Length = 0xF00000;
    resources->Registers[1].Id = PDC_WINDOW_ID;
    resources->Registers[1].Type = DeviceIoMemoryBased;
    resources->Registers[1].Access.Memory.PhysicalBase = TLMM_PDC_BASE;
    resources->Registers[1].Access.Memory.Length = TLMM_PDC_LENGTH;
    g_pdcRegistered = !g_noWindow;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(DeviceIo_t* io)
{
    assert(io->Id == PDC_WINDOW_ID && g_pdcRegistered && !g_pdcMapped);
    if (g_failAcquire) {
        return OS_EPERMISSIONS;
    }
    g_pdcMapped = 1;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(DeviceIo_t* io)
{
    assert(io->Id == PDC_WINDOW_ID && g_pdcMapped);
    g_pdcMapped = 0;
    return OS_EOK;
}

// deviced removes the window. The driver never does.
oserr_t
DeviceIoDestroy(DeviceIo_t* io)
{
    (void)io;
    assert(0);
    return OS_EUNKNOWN;
}

// The pin an access names, after checking that it is an IRQ_CFG register.
static uint32_t
__CfgPin(size_t offset)
{
    assert(offset >= CFG(0) && (offset - CFG(0)) % 4 == 0);
    assert((offset - CFG(0)) / 4 < PDC_PINS);
    return (uint32_t)((offset - CFG(0)) / 4);
}

size_t
DeviceIoRead(DeviceIo_t* io, size_t offset, size_t length)
{
    assert(io->Id == PDC_WINDOW_ID && g_pdcMapped && length == 4);
    // The block is named on the screen before the first read.
    assert(__Logged("PDC registers at 0xb220000, reading them now"));
    g_accesses++;
    if (offset == VERSION_REG) {
        g_versionReads++;
        return g_pdcVersion;
    }
    return g_pdcCfg[__CfgPin(offset)];
}

oserr_t
DeviceIoWrite(DeviceIo_t* io, size_t offset, size_t value, size_t length)
{
    uint32_t pin;

    assert(io->Id == PDC_WINDOW_ID && g_pdcMapped && length == 4);
    // The version register is never written.
    assert(offset != VERSION_REG);
    pin = __CfgPin(offset);
    g_accesses++;
    g_pdcCfg[pin] = (uint32_t)value;
    assert(g_writeCount < 64);
    g_writes[g_writeCount].Pin = pin;
    g_writes[g_writeCount].Value = (uint32_t)value;
    g_writeCount++;
    return OS_EOK;
}

// Any other kind of device I/O is not the driver's to do.
oserr_t DeviceIoCreatePort(DeviceIo_t* io, uint16_t port, size_t length) { (void)io; (void)port; (void)length; assert(0); return OS_EUNKNOWN; }
oserr_t DeviceIoCreatePin(DeviceIo_t* io, uint16_t port, uint8_t pin) { (void)io; (void)port; (void)pin; assert(0); return OS_EUNKNOWN; }
oserr_t DeviceIoMap(uuid_t id, size_t offset, size_t length, void** out) { (void)id; (void)offset; (void)length; (void)out; assert(0); return OS_EUNKNOWN; }

/////////////////////////////////////////////////////////////////////////////
// deviced

static uint32_t         g_controllerKinds;
static unsigned         g_disables;
// The GSIV the bus answers for resource 4 of OTHER_ID, when not 0.
static uint32_t         g_gsivOverride;

// The GSIVs of the 17 interrupt resources of the Zenbook's GIO0, from the
// design's table.
static const uint32_t g_gio0Gsivs[RESOURCES] = {
    240, 240, 240, 240, 836, 758, 760, 285, 828, 832, 842, 751, 4151, 750, 658, 4157, 4147
};

oserr_t
DeviceSetStage(uuid_t device, enum DeviceStage stage)
{
    assert(!g_inHandler && (device == DEVICE_ID || device == OTHER_ID));
    g_stage = stage;
    return OS_EOK;
}

oserr_t
DeviceConnectionsQuery(uuid_t device, uint32_t index, struct DeviceConnectionsRequest* answer)
{
    assert(!g_inHandler && index == DEVICE_CONNECTIONS_DEVICE && g_stage == DevicePrepare);
    memset(answer, 0, sizeof(*answer));
    answer->Version = DEVICE_CONNECTIONS_VERSION;
    answer->Index = index;
    answer->InterruptCount = RESOURCES;
    memcpy(answer->Gsivs, g_gio0Gsivs, sizeof(g_gio0Gsivs));
    if (device == OTHER_ID && g_gsivOverride != 0) {
        answer->Gsivs[4] = g_gsivOverride;
    }
    return OS_EOK;
}

oserr_t
DeviceControllerEnable(uuid_t device, uint32_t kinds)
{
    (void)device;
    assert(!g_inHandler && kinds == DEVICE_CONTROLLER_GPIO && g_stage == DevicePrepare);
    g_controllerKinds = kinds;
    return OS_EOK;
}

oserr_t
DeviceControllerDisable(uuid_t device, uint32_t kinds)
{
    (void)device;
    assert(!g_inHandler && kinds == DEVICE_CONTROLLER_GPIO);
    g_disables++;
    g_controllerKinds = 0;
    return OS_EOK;
}

/////////////////////////////////////////////////////////////////////////////
// The firmware node

// The driver's only block type has no compatible, so the shared host never
// reads the firmware node.
oserr_t
DeviceFirmwareNodeRead(
    _In_  uuid_t                device,
    _Out_ DeviceFirmwareNode_t* node)
{
    (void)device;
    (void)node;
    assert(0);
    return OS_ENOTSUPPORTED;
}

void
DeviceFirmwareNodeDestroy(
    _In_ DeviceFirmwareNode_t* node)
{
    (void)node;
    assert(0);
}

const uint8_t*
DeviceFirmwareNodeProperty(
    _In_      const DeviceFirmwareNode_t* node,
    _In_      const char*                 name,
    _Out_Opt_ uint32_t*                   length)
{
    (void)node;
    (void)name;
    (void)length;
    assert(0);
    return NULL;
}

/////////////////////////////////////////////////////////////////////////////
// gracht and usched

gracht_protocol_t ctt_driver_server_protocol = { .id = 61 };
gracht_protocol_t ctt_gpio_server_protocol = { .id = 62 };
static int        g_gpioProtocol;

gracht_server_t*
__crt_get_module_server(void)
{
    return (gracht_server_t*)&g_gpioProtocol;
}

int
gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
    (void)server;
    if (protocol == &ctt_gpio_server_protocol) {
        g_gpioProtocol++;
    }
    return 0;
}

void usched_mtx_init(struct usched_mtx* mutex, int type) { memset(mutex, 0, sizeof(*mutex)); mutex->type = type; }

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    assert(mutex->references == 0);
    mutex->references = 1;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    assert(mutex->references == 1);
    mutex->references = 0;
}

// The device list of the shared host takes its own spinlock. The test runs
// on one thread.
void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

// The test runs on one thread, so no request holds a device while it is
// removed, and a wait for one would never end.
void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }
void usched_cnd_notify_all(struct usched_cnd* condition) { (void)condition; }
void
usched_cnd_wait(
    struct usched_cnd* condition,
    struct usched_mtx* mutex)
{
    (void)condition;
    (void)mutex;
    assert(0);
}

// The answers of the handlers. The message ends in a flexible array, so it
// goes last.
struct TestMessage {
    int                   Answers;
    oserr_t               Result;
    uint32_t              Kind;
    uint32_t              Value;
    struct gracht_message Base;
};

static int
__Answer(struct gracht_message* message, oserr_t result, uint32_t kind, uint32_t value)
{
    struct TestMessage* test = (struct TestMessage*)((char*)message - offsetof(struct TestMessage, Base));

    test->Answers++;
    test->Result = result;
    test->Kind = kind;
    test->Value = value;
    return 0;
}

int ctt_gpio_set_direction_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0, 0); }
int ctt_gpio_set_value_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0, 0); }
int ctt_gpio_get_value_response(struct gracht_message* m, oserr_t r, uint32_t v) { return __Answer(m, r, 0, v); }
int ctt_gpio_interrupt_route_response(struct gracht_message* m, oserr_t r, enum ctt_gpio_route k, uint32_t i)
{
    return __Answer(m, r, (uint32_t)k, i);
}
int ctt_gpio_interrupt_connect_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0, 0); }
int ctt_gpio_interrupt_disconnect_response(struct gracht_message* m, oserr_t r) { return __Answer(m, r, 0, 0); }
int ctt_driver_ioctl_response(struct gracht_message* m, uint8_t* d, uint32_t c, oserr_t r)
{
    (void)d;
    (void)c;
    return __Answer(m, r, 0, 0);
}

/////////////////////////////////////////////////////////////////////////////
// Requests as deviced sends them. The handler flag makes every deviced fake
// fail if the driver calls deviced from a request.

static oserr_t
__Route(uuid_t device, uint32_t pin, uint32_t* resource)
{
    struct TestMessage message = { 0 };

    g_inHandler = 1;
    ctt_gpio_interrupt_route_invocation(&message.Base, device, pin, 0);
    g_inHandler = 0;
    assert(message.Answers == 1);
    if (message.Result == OS_EOK) {
        assert(message.Kind == CTT_GPIO_ROUTE_DIRECT);
        *resource = message.Value;
    }
    return message.Result;
}

static oserr_t
__Connect(uuid_t device, uint32_t pin, uint32_t flags, uint32_t line)
{
    struct TestMessage message = { 0 };

    g_inHandler = 1;
    ctt_gpio_interrupt_connect_invocation(&message.Base, device, pin, flags, line);
    g_inHandler = 0;
    assert(message.Answers == 1);
    return message.Result;
}

static oserr_t
__Disconnect(uuid_t device, uint32_t pin)
{
    struct TestMessage message = { 0 };

    g_inHandler = 1;
    ctt_gpio_interrupt_disconnect_invocation(&message.Base, device, pin);
    g_inHandler = 0;
    assert(message.Answers == 1);
    return message.Result;
}

static void
__Register(uuid_t device)
{
    struct sys_device description;

    memset(&description, 0, sizeof(description));
    description.content_type = SYS_DEVICE_CONTENT_ACPI;
    description.content.acpi.id = device;
    description.content.acpi.path = "\\_SB_.GIO0";
    // The _HID deviced matched the manifest with.
    description.content.acpi.ids = (uint8_t*)"QCOM0F0C";
    description.content.acpi.ids_count = sizeof("QCOM0F0C");
    ctt_driver_register_device_invocation(NULL, &description);
}

// Stops the module, whose stop tears every TLMM down. A module stops only
// once, so a test that left a TLMM behind on purpose calls this a second
// time to free it.
static void
__Unload(void)
{
    OnUnload();
}

/////////////////////////////////////////////////////////////////////////////
// The tests

// Pin 64 * k is interrupt resource k. Resources 0 to 3 are the summary
// interrupt, plain GPIO numbers have no line, and a pin past the resources
// has none either.
static void
TestRouteRule(void)
{
    uint32_t resource;

    for (uint32_t k = 0; k < 4; k++) {
        resource = 99;
        assert(TLMMRouteResource(64 * k, RESOURCES, &resource) == OS_ENOTSUPPORTED && resource == 99);
    }
    for (uint32_t k = 4; k < RESOURCES; k++) {
        assert(TLMMRouteResource(64 * k, RESOURCES, &resource) == OS_EOK && resource == k);
    }
    assert(TLMMRouteResource(64 * RESOURCES, RESOURCES, &resource) == OS_ENOTSUPPORTED);
    assert(TLMMRouteResource(64 * 5, 5, &resource) == OS_ENOTSUPPORTED);
    // The touchscreen's 0x33, the keyboard's GPIO 67, a pin next to a
    // direct one.
    assert(TLMMRouteResource(0x33, RESOURCES, &resource) == OS_ENOTSUPPORTED);
    assert(TLMMRouteResource(67, RESOURCES, &resource) == OS_ENOTSUPPORTED);
    assert(TLMMRouteResource(0x2C1, RESOURCES, &resource) == OS_ENOTSUPPORTED);
    assert(TLMMRouteResource(0x2C0, RESOURCES, &resource) == OS_EOK && resource == 11);
    printf("route rule against the 17 resources of GIO0: passed\n");
}

// The GIC lines of GIO0's direct resources and the PDC pins the design's
// table gives for them (Linux's qcom,pdc-ranges of glymur.dtsi).
static void
TestPdcTable(void)
{
    static const uint32_t lines[][2] = {
        { 836, 155 }, { 758, 139 }, { 760, 141 }, { 285, 144 }, { 828, 147 }, { 832, 151 }, { 842, 161 },
        { 751, 132 }, { 4151, 186 }, { 750, 131 }, { 658, 115 }, { 4157, 192 }, { 4147, 182 }
    };
    uint32_t pin;

    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        assert(TLMMPdcPinOfLine(lines[i][0], &pin) == OS_EOK && pin == lines[i][1]);
    }
    // The summary line (SPI 208), a line below the SPIs and one past the
    // last range have no PDC pin.
    pin = 999;
    assert(TLMMPdcPinOfLine(240, &pin) == OS_ENOTSUPPORTED && pin == 999);
    assert(TLMMPdcPinOfLine(31, &pin) == OS_ENOTSUPPORTED);
    assert(TLMMPdcPinOfLine(4104 + 36 + 32, &pin) == OS_ENOTSUPPORTED);
    assert(TLMMPdcPinOfLine(4104 + 35 + 32, &pin) == OS_EOK && pin == 206);
    printf("GIC lines to PDC pins: passed\n");
}

// Start, routes, connects and disconnects on a version 3.8 PDC, then the
// teardown.
static void
TestDriver(void)
{
    // The flags deviced sends (I10 as changed on 2026-12-14): a level-low
    // pin is connected through its falling edge, so ACTIVE_LOW without
    // LEVEL, and WAKE from the descriptor.
    const uint32_t     fallingWake = CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_LOW | CTT_GPIO_INTERRUPT_FLAGS_WAKE;
    struct TestMessage message = { 0 };
    uint32_t           resource = 0;
    unsigned           accesses;
    unsigned           disables;

    // Firmware leaves the input pins type level high and disabled (0x4),
    // the photo of 2026-12-14. Pin 182 has the two GPIO bits of version 3.2
    // set, which a write must keep.
    for (uint32_t i = 0; i < PDC_PINS; i++) {
        g_pdcCfg[i] = 0x4;
    }
    g_pdcCfg[182] = 0x34;

    assert(OnLoad() == OS_EOK);
    __Register(DEVICE_ID);
    assert(g_stage == DevicePrepare && g_controllerKinds == DEVICE_CONTROLLER_GPIO && g_gpioProtocol == 1);
    assert(__Logged("qcom-tlmm: \\_SB_.GIO0: 17 interrupt resources, 13 routable, PDC registers at 0xb220000, "
                    "reading them now"));
    assert(g_versionReads == 1 && g_accesses == 1 && g_writeCount == 0 && g_errors == 0);

    // Routes change nothing in the hardware.
    assert(__Route(DEVICE_ID, 0x2C0, &resource) == OS_EOK && resource == 11);
    assert(__Route(DEVICE_ID, 0x380, &resource) == OS_EOK && resource == 14);
    assert(__Route(DEVICE_ID, 0x3C0, &resource) == OS_EOK && resource == 15);
    assert(__Route(DEVICE_ID, 0xC0, &resource) == OS_ENOTSUPPORTED);
    assert(__Route(DEVICE_ID, 0x440, &resource) == OS_ENOTSUPPORTED);
    assert(__Route(DEVICE_ID, 0x33, &resource) == OS_ENOTSUPPORTED);
    assert(__Route(OTHER_ID, 0x2C0, &resource) == OS_ENOENT);
    assert(g_accesses == 1);

    // The keyboard: falling edge. Type 2 first, then the enable, on PDC pin
    // 132 only.
    assert(__Connect(DEVICE_ID, 0x2C0, fallingWake, 751) == OS_EOK);
    assert(g_writeCount == 2 && g_writes[0].Pin == 132 && g_writes[0].Value == 0x2 &&
           g_writes[1].Pin == 132 && g_writes[1].Value == 0xA);
    // The touchpad and ECAP: falling edge on PDC pins 115 and 192.
    assert(__Connect(DEVICE_ID, 0x380, fallingWake, 658) == OS_EOK);
    assert(g_writeCount == 4 && g_writes[3].Pin == 115 && g_pdcCfg[115] == 0xA);
    assert(__Connect(DEVICE_ID, 0x3C0, fallingWake, 4157) == OS_EOK);
    assert(g_writeCount == 6 && g_writes[4].Pin == 192 && g_writes[4].Value == 0x2 && g_pdcCfg[192] == 0xA);
    // The lid: both edges, the GPIO bits kept.
    assert(__Connect(DEVICE_ID, 0x400, CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_BOTH, 4147) == OS_EOK);
    assert(g_pdcCfg[182] == 0x3F && g_writeCount == 8);
    // A rising edge (also what deviced sends for a level-high pin), and the
    // level types the driver still maps when it is given LEVEL.
    assert(__Connect(DEVICE_ID, 0x100, 0, 836) == OS_EOK && g_pdcCfg[155] == 0xE);
    assert(__Connect(DEVICE_ID, 0x280, CTT_GPIO_INTERRUPT_FLAGS_LEVEL, 842) == OS_EOK && g_pdcCfg[161] == 0xC);
    assert(__Connect(DEVICE_ID, 0x340, CTT_GPIO_INTERRUPT_FLAGS_LEVEL | CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_LOW, 750) ==
           OS_EOK && g_pdcCfg[131] == 0x8);
    // Every other pin is untouched.
    for (uint32_t i = 0; i < PDC_PINS; i++) {
        if (i != 132 && i != 115 && i != 192 && i != 182 && i != 155 && i != 161 && i != 131) {
            assert(g_pdcCfg[i] == 0x4);
        }
    }

    // Refusals write nothing: a pin connected twice, a summary pin, a plain
    // pin, and a line that is not the one of the pin's resource. The PDC pin
    // comes from the pin alone, and the wrong line is logged once.
    accesses = g_accesses;
    assert(__Connect(DEVICE_ID, 0x2C0, fallingWake, 751) == OS_EEXISTS);
    assert(__Connect(DEVICE_ID, 0x40, fallingWake, 240) == OS_ENOTSUPPORTED);
    assert(__Connect(DEVICE_ID, 0x33, fallingWake, 751) == OS_ENOTSUPPORTED);
    assert(__Connect(DEVICE_ID, 0x200, fallingWake, 658) == OS_EINVALPARAMS);
    assert(__Connect(DEVICE_ID, 0x200, fallingWake, 4147) == OS_EINVALPARAMS);
    assert(g_accesses == accesses && g_errors == 1);
    assert(__Logged("qcom-tlmm: \\_SB_.GIO0: pin 0x200 is GSIV 828, a connect for GSIV 658 is refused"));

    // A connected pin keeps the TLMM serving at the module stop. The
    // driver's own bookkeeping says so, before it asks deviced for anything.
    disables = g_disables;
    __Unload();
    assert(g_pdcMapped && g_stage == DevicePrepare && __Logged("qcom-tlmm 7: the device refuses to stop"));
    assert(g_disables == disables && g_controllerKinds == DEVICE_CONTROLLER_GPIO);

    // Disconnect clears the enable and keeps the type.
    assert(__Disconnect(DEVICE_ID, 0x2C0) == OS_EOK && g_pdcCfg[132] == 0x2);
    assert(__Disconnect(DEVICE_ID, 0x3C0) == OS_EOK && g_pdcCfg[192] == 0x2);
    assert(__Disconnect(DEVICE_ID, 0x400) == OS_EOK && g_pdcCfg[182] == 0x37);
    accesses = g_accesses;
    assert(__Disconnect(DEVICE_ID, 0x2C0) == OS_ENOENT);
    assert(__Disconnect(DEVICE_ID, 0x33) == OS_ENOENT);
    assert(g_accesses == accesses);
    for (uint32_t pin = 0x100; pin <= 0x380; pin += 0x40) {
        (void)__Disconnect(DEVICE_ID, pin);
    }

    // The GPIO line calls are not served and touch nothing.
    accesses = g_accesses;
    g_inHandler = 1;
    ctt_gpio_set_direction_invocation(&message.Base, DEVICE_ID, 3, CTT_GPIO_DIRECTION_OUTPUT, 1);
    assert(message.Answers == 1 && message.Result == OS_ENOTSUPPORTED);
    ctt_gpio_set_value_invocation(&message.Base, DEVICE_ID, 3, 1);
    assert(message.Answers == 2 && message.Result == OS_ENOTSUPPORTED);
    ctt_gpio_get_value_invocation(&message.Base, DEVICE_ID, 3);
    assert(message.Answers == 3 && message.Result == OS_ENOTSUPPORTED);
    g_inHandler = 0;
    assert(g_accesses == accesses);

    __Unload();
    assert(!g_pdcMapped && g_stage == DeviceStop && g_controllerKinds == 0 && g_registrations == 0);
    assert(g_versionReads == 1 && g_errors == 1);
    printf("routes and PDC writes on a version 3.8 PDC: passed\n");
}

// A driver that starts again finds the PDC enables of its earlier run
// still set, as nothing clears them at start. It begins with every pin
// idle and connects a pin again when deviced asks.
static void
TestRestart(void)
{
    uint32_t resource = 0;
    unsigned writes;

    g_pdcVersion = 0x00030800U;
    g_pdcCfg[132] = 0xA;
    __Register(DEVICE_ID);
    writes = g_writeCount;
    assert(g_pdcCfg[132] == 0xA && g_writeCount == writes);
    assert(__Disconnect(DEVICE_ID, 0x2C0) == OS_ENOENT && g_pdcCfg[132] == 0xA);
    assert(__Route(DEVICE_ID, 0x2C0, &resource) == OS_EOK && resource == 11);
    assert(__Connect(DEVICE_ID, 0x2C0, CTT_GPIO_INTERRUPT_FLAGS_ACTIVE_LOW, 751) == OS_EOK);
    assert(g_pdcCfg[132] == 0xA && g_writeCount == writes + 2);
    assert(__Disconnect(DEVICE_ID, 0x2C0) == OS_EOK && g_pdcCfg[132] == 0x2);
    __Unload();
    printf("a restart with PDC enables left set: passed\n");
}

// A resource whose line no PDC pin drives has no route already when deviced
// asks, not only at the connect.
static void
TestLineWithoutPdcPin(void)
{
    uint32_t resource = 0;

    g_gsivOverride = 240;
    __Register(OTHER_ID);
    assert(__Route(OTHER_ID, 0x100, &resource) == OS_ENOTSUPPORTED);
    assert(__Route(OTHER_ID, 0x140, &resource) == OS_EOK && resource == 5);
    __Unload();
    g_gsivOverride = 0;
    printf("a resource without a PDC pin has no route: passed\n");
}

// A PDC version the driver does not know: one error line, no pin gets a
// line, and nothing is written.
static void
TestUnknownVersion(uint32_t version)
{
    uint32_t resource = 0;
    unsigned writes = g_writeCount;

    g_errors = 0;
    g_versionReads = 0;
    g_pdcVersion = version;
    __Register(OTHER_ID);
    assert(g_versionReads == 1 && g_errors == 1 && __Logged("which this driver does not know"));
    assert(g_controllerKinds == DEVICE_CONTROLLER_GPIO);
    assert(__Route(OTHER_ID, 0x100, &resource) == OS_ENOTSUPPORTED);
    assert(__Connect(OTHER_ID, 0x100, 0, 836) == OS_ENOTSUPPORTED);
    assert(g_writeCount == writes);
    __Unload();
    printf("PDC version 0x%x refused: passed\n", version);
}

// A manifest without the PDC window: one error line, every route refused,
// and still no registration of its own.
static void
TestNoWindow(void)
{
    uint32_t resource = 0;

    g_errors = 0;
    g_versionReads = 0;
    g_noWindow = 1;
    __Register(OTHER_ID);
    assert(g_errors == 1 && __Logged("the device has no PDC window at 0xb220000"));
    assert(g_versionReads == 0 && !g_pdcMapped && g_registrations == 0);
    assert(__Route(OTHER_ID, 0x100, &resource) == OS_ENOTSUPPORTED);
    __Unload();
    g_noWindow = 0;
    printf("a manifest without the PDC window: passed\n");
}

// A PDC window that can't be mapped: one error line, the TLMM still serves,
// every route is refused, and nothing is read or released.
static void
TestPdcNotMapped(void)
{
    uint32_t resource = 0;

    g_errors = 0;
    g_versionReads = 0;
    g_failAcquire = 1;
    __Register(OTHER_ID);
    assert(g_errors == 1 && __Logged("qcom-tlmm 8: acquiring register range 0 failed") &&
           __Logged("the device serves without it"));
    assert(g_versionReads == 0 && !g_pdcMapped && g_controllerKinds == DEVICE_CONTROLLER_GPIO);
    assert(__Route(OTHER_ID, 0x100, &resource) == OS_ENOTSUPPORTED);
    __Unload();
    assert(g_stage == DeviceStop && g_controllerKinds == 0);
    g_failAcquire = 0;
    printf("a PDC window that can't be mapped: passed\n");
}

int
main(void)
{
    TestRouteRule();
    TestPdcTable();
    TestDriver();
    TestUnknownVersion(0x00020700U);
    TestUnknownVersion(0x00030100U);
    TestUnknownVersion(0x00040200U);
    TestNoWindow();
    TestPdcNotMapped();
    TestRestart();
    TestLineWithoutPdcPin();
    printf("qcom-tlmm: all tests passed\n");
    return 0;
}
