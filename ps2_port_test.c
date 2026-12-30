// Run the setup of the PS/2 controller, its ports and the keyboard on the host. The
// real main.c, port.c and keyboard.c of the driver talk to a model of the
// controller: its command and data port, its configuration byte, and one device
// on each port with the answers that the case gives it.
//
// The controller raises the line of a port only while its configuration says so. A
// line that rises before the driver has its interrupt fails the test, as on a PC it
// may still belong to the firmware.
//
// The cases check which failures end the setup, which ones only log, and that every
// step that fails logs what it sent and what came back.
#ifndef PS2_MAIN_SOURCE
#define PS2_MAIN_SOURCE "../modules/input/ps2/main.c"
#endif
#ifndef PS2_PORT_SOURCE
#define PS2_PORT_SOURCE "../modules/input/ps2/port.c"
#endif
#ifndef PS2_KEYBOARD_SOURCE
#define PS2_KEYBOARD_SOURCE "../modules/input/ps2/devices/keyboard.c"
#endif
#include PS2_MAIN_SOURCE
#include PS2_PORT_SOURCE
#include PS2_KEYBOARD_SOURCE
#include <stdarg.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); __PrintLog(); exit(1); } } while (0)

#define TEST_CONTROLLER_ID 8
#define TEST_PORT_ID_BASE  9

// A step without an answer, and one with the answer that is normal for it.
#define SILENT -1
#define NORMAL -2

// What the case changes. Everything else answers as a keyboard on the first port
// does, and nothing is on the second port.
static struct {
    int     SelfTest;
    int     InterfaceTest[PS2_MAXPORTS];
    int     Reset[PS2_MAXPORTS];
    int     DisableScanning[PS2_MAXPORTS];
    int     Identify[PS2_MAXPORTS];
    int     SetLeds;
    int     EnableScanning;
    int     SilentConfigurations; // Reads of the configuration that get no answer.
    int     FullStatusReads;    // Status reads that show the last byte as not taken.
    int     ConfigurationStuck; // The new configuration is never taken.
    int     KeyboardStuck;      // No byte is taken once the interrupt is on.
    int     InterruptsStuck;    // The controller takes no configuration once the driver has the line.
    int     SelfTestResets;     // The configuration says after the self test that both interrupts are on.
    int     StaleBytes;         // Bytes in the buffer when the driver has the line.
    int     Mouse;              // The second port has a device.
    uint8_t StuckDisabled;      // Port disabled bits that the enable commands don't clear.
    int     FailInterruptStep;  // 1 is the allocation, 6 the enable.
    oserr_t InterruptStatus;
    oserr_t DestroyStatus;
} g_case;

static uint8_t            g_output[16];
static int                g_outputCount;
static uint8_t            g_configuration;
static int                g_configurationNext;
static int                g_dataPort;
static int                g_interruptOn;
static int                g_mouseInterruptOn;
static int                g_configurationReads; // While a handler has a line.
static int                g_selfTestDone;
static int                g_destroyed;
static int                g_registered;
static int                g_ledData;

static struct {
    enum OSSysLogLevel Level;
    char               Text[200];
} g_log[64];
static int g_logCount;

gracht_protocol_t ctt_driver_server_protocol;
gracht_protocol_t ctt_input_server_protocol;

static void
__PrintLog(void)
{
    for (int i = 0; i < g_logCount; i++) {
        printf("  log %d: %s\n", g_log[i].Level, g_log[i].Text);
    }
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    CHECK(g_logCount < 64);
    g_log[g_logCount].Level = level;
    va_start(arguments, format);
    vsnprintf(g_log[g_logCount].Text, sizeof(g_log[0].Text), format, arguments);
    va_end(arguments);
    g_logCount++;
}

static int
__Count(
    _In_ enum OSSysLogLevel level)
{
    int count = 0;

    for (int i = 0; i < g_logCount; i++) {
        count += g_log[i].Level == level ? 1 : 0;
    }
    return count;
}

// Whether the log has this exact line at this level.
static int
__Has(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        text)
{
    for (int i = 0; i < g_logCount; i++) {
        if (g_log[i].Level == level && !strcmp(g_log[i].Text, text)) {
            return 1;
        }
    }
    return 0;
}

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }
int* __errno(void) { static int value; return &value; }
int usched_job_sleep(const struct timespec* until) { (void)until; return 0; }
void timespec_add(const struct timespec* a, const struct timespec* b, struct timespec* result) { *result = *a; }
gracht_server_t* __crt_get_module_server(void) { return NULL; }
int gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol) { return 0; }
int gracht_server_get_aio_handle(gracht_server_t* server) { return 3; }
oserr_t OSServiceWaitForDevice(size_t timeout) { return OS_EOK; }
oserr_t DeviceIoAcquire(DeviceIo_t* space) { return OS_EOK; }
oserr_t DeviceIoRelease(DeviceIo_t* space) { return OS_EOK; }
int eventd(unsigned int value, unsigned int flags) { return 5; }
int ioset_ctrl(int set, int operation, int descriptor, struct ioset_event* event) { return 0; }
int ioctl(int descriptor, unsigned long request, ...) { return 0; }
void PS2MouseInterrupt(PS2Port_t* port) { CHECK(!"the mouse does not move"); }

oserr_t ScancodeSet2ToVKey(struct key_state* state, uint8_t code) { CHECK(!"no key is pressed"); return OS_EOK; }

static irqstatus_t __MouseHandler(InterruptFunctionTable_t* functions, InterruptResourceTable_t* resources) { return IRQSTATUS_HANDLED; }

// Stands in for mouse.c, which testing/ps2_mouse_test.c covers. Only its interrupt is
// of interest here.
oserr_t
PS2MouseInitialize(PS2Controller_t* controller, int index)
{
    CHECK(g_case.Mouse && index == 1);
    return PS2PortRegisterInterrupt(&controller->Ports[index], controller->Data, (InterruptHandler_t)__MouseHandler);
}

// ---------------------------------------------------------------------------
// The model of the controller.
// ---------------------------------------------------------------------------
static size_t
__ReadIo(
    _In_ DeviceIo_t* space,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    uint8_t value;

    if (space == &Ps2Controller->CommandSpace) {
        value = g_outputCount > 0 ? PS2_STATUS_OUTPUT_FULL : 0;
        if (g_case.FullStatusReads > 0) {
            g_case.FullStatusReads--;
            value |= PS2_STATUS_INPUT_FULL;
        }
        if ((g_case.ConfigurationStuck && g_configurationNext) ||
            (g_case.InterruptsStuck && g_interruptOn && g_configurationNext) ||
            (g_case.KeyboardStuck && (g_configuration & PS2_CONFIG_PORT1_IRQ))) {
            value |= PS2_STATUS_INPUT_FULL;
        }
        return value;
    }
    CHECK(space == &Ps2Controller->DataSpace);
    if (g_outputCount == 0) {
        return 0;
    }
    value = g_output[0];
    memmove(&g_output[0], &g_output[1], (size_t)--g_outputCount);
    return value;
}

size_t DeviceIoRead(DeviceIo_t* space, size_t offset, size_t length) { return __ReadIo(space, offset, length); }

static oserr_t __Signal(uuid_t handle) { (void)handle; return OS_EOK; }

// The controller raises the line of the first port when it has a byte and the
// configuration turns that interrupt on. The fast handler then reads the byte.
static void
__UpdateLine(void)
{
    static InterruptFunctionTable_t functions;
    InterruptResourceTable_t        resources = { 0 };

    while (g_outputCount > 0 && (g_configuration & PS2_CONFIG_PORT1_IRQ)) {
        CHECK(g_interruptOn);
        functions.ReadIoSpace = __ReadIo;
        functions.EventSignal = __Signal;
        resources.IoResources[0] = &Ps2Controller->DataSpace;
        resources.MemoryResources[0].Address = (uintptr_t)&Ps2Controller->Ports[0];
        CHECK(PS2KeyboardFastInterrupt(&functions, &resources) == IRQSTATUS_HANDLED);
    }
}

// The controller has a byte.
static void
__Push(
    _In_ int answer,
    _In_ int normal)
{
    if (answer == SILENT) {
        return;
    }
    CHECK(g_outputCount < 16);
    g_output[g_outputCount++] = (uint8_t)(answer == NORMAL ? normal : answer);
    __UpdateLine();
}

static void
__SendToDevice(
    _In_ int     port,
    _In_ uint8_t value)
{
    if (g_ledData) {
        g_ledData = 0;
        __Push(PS2_ACK, 0);
        return;
    }

    switch (value) {
        case PS2_RESET_PORT:
            __Push(g_case.Reset[port], PS2_ACK);
            if (g_case.Reset[port] == NORMAL) {
                __Push(PS2_SELFTEST, 0);
            }
            break;
        case PS2_DISABLE_SCANNING:
            __Push(g_case.DisableScanning[port], PS2_ACK);
            break;
        case PS2_IDENTIFY_PORT:
            __Push(g_case.Identify[port], PS2_ACK);
            if (g_case.Identify[port] == NORMAL) {
                __Push(0xAB, 0);
                __Push(0x83, 0);
            }
            break;
        case PS2_KEYBOARD_SETLEDS:
            g_ledData = g_case.SetLeds == NORMAL;
            __Push(g_case.SetLeds, PS2_ACK);
            break;
        case PS2_ENABLE_SCANNING:
            __Push(g_case.EnableScanning, PS2_ACK);
            break;
        default:
            __Push(PS2_ACK, 0);
            break;
    }
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* space,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    int port;

    if (space == &Ps2Controller->DataSpace) {
        if (g_configurationNext) {
            g_configurationNext = 0;
            g_configuration = (uint8_t)value;
            CHECK(!(g_configuration & PS2_CONFIG_PORT1_IRQ) || g_interruptOn);
            CHECK(!(g_configuration & PS2_CONFIG_PORT2_IRQ) || g_mouseInterruptOn);
            __UpdateLine();
            return OS_EOK;
        }
        port = g_dataPort;
        g_dataPort = 0;
        __SendToDevice(port, (uint8_t)value);
        return OS_EOK;
    }

    switch (value) {
        case PS2_DISABLE_PORT1: g_configuration |= PS2_CONFIG_PORT1_DISABLED; break;
        case PS2_DISABLE_PORT2: g_configuration |= PS2_CONFIG_PORT2_DISABLED; break;
        case PS2_ENABLE_PORT1: g_configuration &= ~(PS2_CONFIG_PORT1_DISABLED & ~g_case.StuckDisabled); break;
        case PS2_ENABLE_PORT2: g_configuration &= ~(PS2_CONFIG_PORT2_DISABLED & ~g_case.StuckDisabled); break;
        case PS2_GET_CONFIGURATION:
            g_configurationReads += g_interruptOn || g_mouseInterruptOn;
            if (g_case.SilentConfigurations > 0) {
                g_case.SilentConfigurations--;
            } else {
                __Push(g_configuration | (g_case.SelfTestResets && g_selfTestDone ?
                    PS2_CONFIG_PORT1_IRQ | PS2_CONFIG_PORT2_IRQ : 0), 0);
            }
            break;
        case PS2_SET_CONFIGURATION: g_configurationNext = 1; break;
        case PS2_SELFTEST:
            __Push(g_case.SelfTest, PS2_SELFTEST_OK);
            g_selfTestDone = 1;
            break;
        case PS2_INTERFACETEST_PORT1: __Push(g_case.InterfaceTest[0], PS2_INTERFACETEST_OK); break;
        case PS2_INTERFACETEST_PORT2: __Push(g_case.InterfaceTest[1], PS2_INTERFACETEST_OK); break;
        case PS2_SELECT_PORT2: g_dataPort = 1; break;
        default: CHECK(!"unknown controller command"); break;
    }
    return OS_EOK;
}

// ---------------------------------------------------------------------------
// The interrupt calls of libddk and the registration in deviced.
// ---------------------------------------------------------------------------
static oserr_t
__InterruptStep(
    _In_ int step)
{
    return g_case.FailInterruptStep == step ? g_case.InterruptStatus : OS_EOK;
}

void DeviceInterruptInitialize(DeviceInterrupt_t* interrupt, Device_t* device) { memset(interrupt, 0, sizeof(*interrupt)); }
oserr_t DeviceInterruptSelectSource(DeviceInterrupt_t* interrupt, uint32_t index) { return OS_EOK; }

oserr_t
DeviceInterruptAllocate(DeviceInterrupt_t* interrupt, uint32_t minimum, uint32_t optimal, uint32_t* count)
{
    CHECK(minimum == 1 && optimal == 1);
    *count = 1;
    return __InterruptStep(1);
}

oserr_t DeviceInterruptSetDescriptor(DeviceInterrupt_t* i, uint32_t index, int descriptor) { return __InterruptStep(2); }
oserr_t
DeviceInterruptAddMemoryResource(DeviceInterrupt_t* i, uint32_t index, uintptr_t address, size_t length, unsigned int flags)
{
    return __InterruptStep(3);
}
oserr_t DeviceInterruptAddIoResource(DeviceInterrupt_t* i, uint32_t index, DeviceIo_t* space) { return __InterruptStep(4); }

oserr_t
DeviceInterruptSetHandler(DeviceInterrupt_t* interrupt, uint32_t index, InterruptHandler_t handler)
{
    CHECK(handler == (interrupt == &Ps2Controller->Ports[0].Interrupt ? (InterruptHandler_t)PS2KeyboardFastInterrupt :
        (InterruptHandler_t)__MouseHandler));
    return __InterruptStep(5);
}

oserr_t
DeviceInterruptEnable(DeviceInterrupt_t* interrupt)
{
    if (interrupt != &Ps2Controller->Ports[0].Interrupt) {
        g_mouseInterruptOn = 1;
        return OS_EOK;
    }
    CHECK(!(g_configuration & PS2_CONFIG_PORT1_IRQ));
    for (int i = 0; i < g_case.StaleBytes; i++) {
        __Push(PS2_ACK, 0);
    }
    g_interruptOn = __InterruptStep(6) == OS_EOK;
    return __InterruptStep(6);
}

oserr_t
DeviceInterruptDestroy(DeviceInterrupt_t* interrupt)
{
    g_destroyed++;
    g_interruptOn = 0;
    return g_case.DestroyStatus;
}

oserr_t
DeviceGetResources(uuid_t device, struct DeviceResources* resources)
{
    CHECK(!"the controller is not an ACPI device");
    return OS_ENOTSUPPORTED;
}

oserr_t
DeviceRegister(
    _InOut_   Device_t*    device,
    _In_      unsigned int flags,
    _Out_Opt_ uuid_t*      deviceIdOut)
{
    uuid_t id = TEST_PORT_ID_BASE + g_registered++;
    (void)flags;
    device->Id = id;
    if (deviceIdOut != NULL) {
        *deviceIdOut = id;
    }
    return OS_EOK;
}

// ---------------------------------------------------------------------------
// The cases.
// ---------------------------------------------------------------------------
static void
__Reset(void)
{
    memset(&g_case, 0, sizeof(g_case));
    g_case.SelfTest = g_case.SetLeds = g_case.EnableScanning = NORMAL;
    for (int i = 0; i < PS2_MAXPORTS; i++) {
        g_case.InterfaceTest[i] = NORMAL;
        g_case.Reset[i] = g_case.DisableScanning[i] = g_case.Identify[i] = i == 0 ? NORMAL : SILENT;
    }
    g_case.InterruptStatus = OS_EBUSY;
    g_case.DestroyStatus = OS_EOK;
    g_outputCount = g_configurationNext = g_dataPort = g_ledData = 0;
    g_configuration = PS2_CONFIG_TRANSLATION;
    g_interruptOn = g_destroyed = g_registered = g_logCount = 0;
    g_mouseInterruptOn = g_configurationReads = g_selfTestDone = 0;
}

// Registers the controller of fixed.c, then the device of each port that was
// registered in deviced.
static void
__Run(void)
{
    BusDevice_t* controller = calloc(1, sizeof(BusDevice_t));
    Device_t*    port;

    CHECK(controller != NULL && OnLoad() == OS_EOK);
    controller->Base.Id = TEST_CONTROLLER_ID;
    controller->Base.Kind = DeviceDescriptionBus;
    controller->Base.Length = sizeof(BusDevice_t);
    __RegisterDevice(&controller->Base);
    CHECK(g_registered <= 1 + g_case.Mouse);
    for (int i = 0; i < g_registered; i++) {
        port = calloc(1, sizeof(Device_t));
        CHECK(port != NULL);
        port->Id = TEST_PORT_ID_BASE + i;
        port->Length = sizeof(Device_t);
        __RegisterDevice(port);
    }
}

static void
__End(void)
{
    OnUnload();
    Ps2Controller = NULL;
}

// A keyboard and an empty second port. Nothing is a warning.
static void
__TestEmptySecondPort(void)
{
    __Reset();
    __Run();
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 0 && __Count(OSSYSLOGLEVEL_ERROR) == 0);
    CHECK(__Has(OSSYSLOGLEVEL_DEBUG, "PS2: port 0 has a device with signature 0xab83"));
    CHECK(__Has(OSSYSLOGLEVEL_DEBUG, "PS2: port 1: reset (0xff) got 0xff"));
    CHECK(__Has(OSSYSLOGLEVEL_DEBUG, "PS2: port 1 has no device"));
    CHECK(__Count(OSSYSLOGLEVEL_DEBUG) == 3);
    CHECK(Ps2Controller->Ports[0].State == PortStateActive && Ps2Controller->Ports[1].State == PortStateDisabled);
    CHECK(g_interruptOn && g_registered == 1);
    __End();

    // The second port acknowledges the reset and is silent then, as on a Dell XPS 15.
    __Reset();
    g_case.Reset[1] = PS2_ACK;
    __Run();
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 0 && __Count(OSSYSLOGLEVEL_ERROR) == 0);
    CHECK(__Has(OSSYSLOGLEVEL_DEBUG, "PS2: port 1: disable scanning (0xf5) got 0xff"));
    CHECK(__Has(OSSYSLOGLEVEL_DEBUG, "PS2: port 1: identify (0xf2) got 0xff"));
    CHECK(__Has(OSSYSLOGLEVEL_DEBUG, "PS2: port 1 has no device"));
    CHECK(Ps2Controller->Ports[0].State == PortStateActive);
    __End();

    // The controller has one port only.
    __Reset();
    g_case.StuckDisabled = PS2_CONFIG_PORT2_DISABLED;
    __Run();
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 0 && __Count(OSSYSLOGLEVEL_ERROR) == 0);
    CHECK(__Has(OSSYSLOGLEVEL_DEBUG, "PS2: the controller has no second port (configuration 0x20)"));
    __End();
    puts("ps2 port: a second port without a device logs no warning passed");
}

// Every step of the interrupt names itself. The keyboard line names the port.
static void
__TestInterruptSteps(void)
{
    static const char* const lines[] = {
        "PS2: port 0: setting the event failed for the interrupt: %u",
        "PS2: port 0: adding the port memory failed for the interrupt: %u",
        "PS2: port 0: adding the data port failed for the interrupt: %u",
        "PS2: port 0: setting the handler failed for the interrupt: %u",
        "PS2: port 0: enabling failed for the interrupt: %u"
    };
    char expected[200];

    // The line is taken, so nothing was reserved and nothing is destroyed.
    __Reset();
    g_case.FailInterruptStep = 1;
    __Run();
    snprintf(expected, sizeof(expected), "PS2: port 0: reserving the interrupt failed: %u (the line is taken)", OS_EBUSY);
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, expected) && g_destroyed == 0);
    snprintf(expected, sizeof(expected), " > failed to initialize ps2-keyboard on port 0: %u", OS_EBUSY);
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, expected) && __Count(OSSYSLOGLEVEL_ERROR) == 2);
    CHECK(Ps2Controller->Ports[0].State == PortStateConnected);
    __End();

    __Reset();
    g_case.FailInterruptStep = 1;
    g_case.InterruptStatus = OS_ENOENT;
    __Run();
    snprintf(expected, sizeof(expected), "PS2: port 0: reserving the interrupt failed: %u", OS_ENOENT);
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, expected));
    __End();

    for (int step = 2; step <= 6; step++) {
        __Reset();
        g_case.FailInterruptStep = step;
        g_case.DestroyStatus = step == 6 ? OS_ETIMEOUT : OS_EOK;
        __Run();
        snprintf(expected, sizeof(expected), lines[step - 2], OS_EBUSY);
        CHECK(__Has(OSSYSLOGLEVEL_ERROR, expected) && g_destroyed == 1);
        CHECK(__Count(OSSYSLOGLEVEL_ERROR) == (step == 6 ? 3 : 2));
        __End();
    }
    snprintf(expected, sizeof(expected), "PS2: port 0: releasing the interrupt failed: %u", OS_ETIMEOUT);
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, expected));
    puts("ps2 port: every failing interrupt step names itself passed");
}

// Steps that may fail while the keyboard works anyway.
static void
__TestOptionalSteps(void)
{
    __Reset();
    g_case.SelfTest = 0xFC;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: the controller self test (0xaa) got 0xfc instead of 0x55, going on"));
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 1 && __Count(OSSYSLOGLEVEL_ERROR) == 0);
    CHECK(Ps2Controller->Ports[0].State == PortStateActive);
    __End();

    __Reset();
    g_case.InterfaceTest[0] = g_case.InterfaceTest[1] = 1;
    g_case.Reset[0] = SILENT;
    g_case.DisableScanning[0] = PS2_RESEND_COMMAND;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: port 0: interface test (0xab) got 0x1"));
    CHECK(__Has(OSSYSLOGLEVEL_DEBUG, "PS2: port 1: interface test (0xa9) got 0x1"));
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: port 0: reset (0xff) got 0xff"));
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: port 0: disable scanning (0xf5) got 0xfe"));
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 3 && __Count(OSSYSLOGLEVEL_ERROR) == 0);
    CHECK(Ps2Controller->Ports[0].State == PortStateActive);
    __End();

    // The controller is busy for the 20 status reads (100 ms) before the first command,
    // which is sent anyway.
    __Reset();
    g_case.FullStatusReads = 20;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, "PS2: controller command 0xad is sent although the last byte was not taken"));
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 0 && __Count(OSSYSLOGLEVEL_ERROR) == 1);
    CHECK(Ps2Controller->Ports[0].State == PortStateActive);
    __End();

    // The first read of the configuration gets no answer.
    __Reset();
    g_case.SilentConfigurations = 1;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: reading the configuration (0x20) got 0xff"));
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 1 && __Count(OSSYSLOGLEVEL_ERROR) == 0);
    CHECK(Ps2Controller->Ports[0].State == PortStateActive);
    __End();

    // The keyboard refuses its LEDs, with one line for the command and one for the
    // step that goes on.
    __Reset();
    g_case.SetLeds = PS2_RESEND_COMMAND;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: port 0: command 0xed got 0xfe after 3 retries"));
    CHECK(__Count(OSSYSLOGLEVEL_ERROR) == 0 && Ps2Controller->Ports[0].State == PortStateActive);
    __End();

    // The controller takes no byte for the keyboard any more. Each command says so.
    __Reset();
    g_case.KeyboardStuck = 1;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: port 0: command 0xed was not sent, the controller takes no byte (1)"));
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: port 0: command 0xf4 was not sent, the controller takes no byte (1)"));
    CHECK(g_interruptOn && g_destroyed == 0);
    __End();

    // It does not answer the last command. The handler stays.
    __Reset();
    g_case.EnableScanning = SILENT;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: port 0: command 0xf4 timed out in state 1, 0 answer bytes came"));
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2KeyboardInitialize: failed to enable scanning"));
    CHECK(__Count(OSSYSLOGLEVEL_ERROR) == 0 && g_interruptOn && g_destroyed == 0);
    __End();
    puts("ps2 port: a step that Linux does not need is logged and the setup goes on passed");
}

// Steps that end the setup of the controller or of a port.
static void
__TestFatalSteps(void)
{
    __Reset();
    g_case.SelfTest = SILENT;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, "PS2: the controller does not answer its self test (0xaa)"));
    CHECK(g_registered == 0 && Ps2Controller->Ports[0].State == PortStateEnabled);
    __End();

    // The controller does not take its new configuration. No later step runs.
    __Reset();
    g_case.ConfigurationStuck = 1;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, "PS2: the controller does not take its configuration 0x30, giving up"));
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, " > failed to initialize ps2 driver: 1") && g_logCount == 2);
    CHECK(g_registered == 0 && !g_interruptOn && g_configurationNext);
    CHECK(Ps2Controller->Ports[0].State == PortStateEnabled && Ps2Controller->Ports[1].State == PortStateEnabled);
    __End();

    __Reset();
    g_case.StuckDisabled = PS2_CONFIG_PORT1_DISABLED;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, "PS2: port 0 stays disabled (configuration 0x30)"));
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, " > port 0 is in disabled state") && g_registered == 0);
    __End();

    // No keyboard: the step that found that is a warning.
    __Reset();
    g_case.Reset[0] = g_case.DisableScanning[0] = g_case.Identify[0] = SILENT;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_WARNING, "PS2: port 0: identify (0xf2) got 0xff"));
    CHECK(__Has(OSSYSLOGLEVEL_DEBUG, "PS2: port 0 has no device") && g_registered == 0);
    CHECK(__Count(OSSYSLOGLEVEL_ERROR) == 0 && Ps2Controller->Ports[0].State == PortStateDisabled);
    __End();
    puts("ps2 port: a step without which the port does not work ends its setup passed");
}

// When the controller may raise the line of a port. The model fails a line that rises
// before the driver has its interrupt, in every case of this file.
static void
__TestInterruptOrder(void)
{
    // The first port only. The empty second port gets no interrupt.
    __Reset();
    __Run();
    CHECK((g_configuration & (PS2_CONFIG_PORT1_IRQ | PS2_CONFIG_PORT2_IRQ)) == PS2_CONFIG_PORT1_IRQ);
    CHECK(Ps2Controller->Configuration == g_configuration && g_configurationReads == 0);
    __End();

    // The self test turned both on again. The setup of the ports turns them off.
    __Reset();
    g_case.SelfTestResets = 1;
    __Run();
    CHECK((g_configuration & (PS2_CONFIG_PORT1_IRQ | PS2_CONFIG_PORT2_IRQ)) == PS2_CONFIG_PORT1_IRQ);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 0 && __Count(OSSYSLOGLEVEL_ERROR) == 0);
    __End();

    // Both ports. The second one is turned on while the keyboard already has its
    // handler, which must keep its interrupt. Nothing may ask the controller for a byte
    // then, as the handler would take it.
    __Reset();
    g_case.Mouse = 1;
    g_case.Reset[1] = g_case.DisableScanning[1] = PS2_ACK;
    g_case.Identify[1] = PS2_ACK;
    __Run();
    CHECK(g_registered == 2 && g_mouseInterruptOn);
    CHECK((g_configuration & (PS2_CONFIG_PORT1_IRQ | PS2_CONFIG_PORT2_IRQ)) == (PS2_CONFIG_PORT1_IRQ | PS2_CONFIG_PORT2_IRQ));
    CHECK(g_configurationReads == 0);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 0 && __Count(OSSYSLOGLEVEL_ERROR) == 0);
    __End();

    // Two bytes are in the buffer when the driver takes the line. The handler gets them
    // when the interrupt is turned on, and the first command works.
    __Reset();
    g_case.StaleBytes = 2;
    __Run();
    CHECK(Ps2Controller->Ports[0].ResponseWriteIndex == 2 && g_outputCount == 0);
    CHECK(__Count(OSSYSLOGLEVEL_WARNING) == 0 && __Count(OSSYSLOGLEVEL_ERROR) == 0);
    CHECK(Ps2Controller->Ports[0].State == PortStateActive);
    __End();

    // The controller does not take the configuration that turns the interrupt on.
    __Reset();
    g_case.InterruptsStuck = 1;
    __Run();
    CHECK(__Has(OSSYSLOGLEVEL_ERROR, "PS2: port 0: turning it on at the controller failed for the interrupt: 1"));
    CHECK(g_destroyed == 1 && !g_interruptOn && Ps2Controller->Ports[0].State == PortStateConnected);
    CHECK(!(Ps2Controller->Configuration & PS2_CONFIG_PORT1_IRQ));
    __End();
    puts("ps2 port: the controller raises a line only after the driver has it passed");
}

int
main(void)
{
    __TestInterruptOrder();
    __TestEmptySecondPort();
    __TestInterruptSteps();
    __TestOptionalSteps();
    __TestFatalSteps();
    puts("ps2 port tests passed");
    return 0;
}
