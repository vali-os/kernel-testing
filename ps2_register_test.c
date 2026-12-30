// Run the PS/2 driver's device registration on the host. The module server
// runs each message in its own job, and a job lets the others run while it
// sleeps or waits for a reply. deviced sends a port device to the driver
// before DeviceRegister returns that device's id to PS2Initialize. The port's
// registration must wait until PS2Initialize has stored the ids of both ports.
// Each job is a host thread here, and the driver's lock is a spin lock that
// yields the thread while it waits.
//
// The ACPI cases (D27 of docs/acpi-device-bus-design.md): the keyboard
// device of the namespace gives the ports and the interrupt of port 1, the
// mouse device the interrupt of port 2, in either order. A port's device is
// only registered once the line of its interrupt is known.
#ifndef PS2_MAIN_SOURCE
#define PS2_MAIN_SOURCE "../modules/input/ps2/main.c"
#endif
#include PS2_MAIN_SOURCE
#include <stdarg.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The host's pthread.h clashes with the Vali headers that main.c includes, so
// the host thread calls are declared here. glibc's pthread_t is an unsigned long.
typedef unsigned long HostThread_t;
extern int __HostThreadCreate(HostThread_t*, const void*, void* (*)(void*), void*) __asm__("pthread_create");
extern int __HostThreadJoin(HostThread_t, void**) __asm__("pthread_join");
extern int __HostThreadYield(void) __asm__("sched_yield");
extern int __HostSleepMicroseconds(unsigned int) __asm__("usleep");

// Ids given to the controller and to the devices on its two ports.
#define TEST_CONTROLLER_ID 8
#define TEST_PORT_ID_BASE  9

// Time the controller job keeps a port's id back after deviced has sent that
// port's device. Without the lock, the port's registration finishes in this time.
#define TEST_REGISTER_DELAY_US 100000

// Signatures returned by the identify command: an MF2 keyboard without
// translation on the first port, and a standard mouse on the second.
static const unsigned int g_signatures[PS2_MAXPORTS] = { 0xAB83, 0x0000 };

gracht_protocol_t ctt_driver_server_protocol;
gracht_protocol_t ctt_input_server_protocol;

static int             g_jobLock;
static HostThread_t    g_deviced[PS2_MAXPORTS];
static volatile int    g_devicedStarted[PS2_MAXPORTS];
static int             g_portsInitialized;
static uint8_t         g_lastCommand;
static int             g_keyboardCalls;
static int             g_mouseCalls;
static int             g_warnings;
static int             g_errors;

// The resources the ACPI keyboard device answers: the two ports, the command
// port first, so the driver must find them by address.
#define TEST_KEYBOARD_ID 20
#define TEST_AUX_ID      21
static int             g_resourceCalls;
static int             g_listCommandPort = 1;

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
    CHECK(mutex == &g_registrationLock);
    while (__atomic_exchange_n(&g_jobLock, 1, __ATOMIC_ACQUIRE)) {
        __HostThreadYield();
    }
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    CHECK(mutex == &g_registrationLock);
    CHECK(__atomic_exchange_n(&g_jobLock, 0, __ATOMIC_RELEASE) == 1);
}

// Vali's errno macro calls __errno, which the host C library does not have.
int*
__errno(void)
{
    static _Thread_local int value;
    return &value;
}

int
usched_job_sleep(
    _In_ const struct timespec* until)
{
    (void)until;
    return 0;
}

void
timespec_add(
    _In_ const struct timespec* a,
    _In_ const struct timespec* b,
    _In_ struct timespec*       result)
{
    (void)a;
    (void)b;
    (void)result;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_WARNING) {
        __atomic_add_fetch(&g_warnings, 1, __ATOMIC_SEQ_CST);
    }
    if (level == OSSYSLOGLEVEL_ERROR) {
        __atomic_add_fetch(&g_errors, 1, __ATOMIC_SEQ_CST);
    }
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    printf("\n");
}

gracht_server_t*
__crt_get_module_server(void)
{
    return NULL;
}

int
gracht_server_register_protocol(
    _In_ gracht_server_t*   server,
    _In_ gracht_protocol_t* protocol)
{
    (void)server;
    (void)protocol;
    return 0;
}

oserr_t
OSServiceWaitForDevice(
    _In_ size_t timeout)
{
    (void)timeout;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _In_ DeviceIo_t* ioSpace)
{
    (void)ioSpace;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _In_ DeviceIo_t* ioSpace)
{
    (void)ioSpace;
    return OS_EOK;
}

// The status register always reports a byte to read and room to write. The
// data register answers the controller self test and reads 0 otherwise.
size_t
DeviceIoRead(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    (void)offset;
    (void)length;
    if (ioSpace == Ps2Controller->Command) {
        return PS2_STATUS_OUTPUT_FULL;
    }
    return g_lastCommand == PS2_SELFTEST ? PS2_SELFTEST_OK : 0;
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    (void)offset;
    (void)length;
    if (ioSpace == Ps2Controller->Command) {
        g_lastCommand = (uint8_t)value;
    }
    return OS_EOK;
}

// Plays deviced: sends the port's device to the driver as a separate job.
static void*
__DevicedSendPort(
    _In_ void* context)
{
    int                    index = (int)(uintptr_t)context;
    struct sys_device_base base = { 0 };
    struct sys_device      device = { 0 };

    base.id = TEST_PORT_ID_BASE + index;
    device.content_type = SYS_DEVICE_CONTENT_BASE;
    device.content.base = base;
    g_devicedStarted[index] = 1;
    ctt_driver_register_device_invocation(NULL, &device);
    return NULL;
}

// The two calls of libddk that set up which interrupt a port uses, as
// librt/libddk/system/interrupts/interrupt.c does them for a device that is no
// BusDevice_t. Nothing is allocated before DeviceInterruptAllocate.
void
DeviceInterruptInitialize(
    _Out_ DeviceInterrupt_t* interrupt,
    _In_  Device_t*          device)
{
    memset(interrupt, 0, sizeof(*interrupt));
    interrupt->DeviceId = device != NULL ? device->Id : UUID_INVALID;
    interrupt->Line.Line = INTERRUPT_NONE;
    interrupt->Line.Pin = INTERRUPT_NONE;
}

oserr_t
DeviceInterruptSelectSource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index)
{
    CHECK(interrupt->State == NULL && interrupt->BusKind != DeviceInterruptBusPci);
    interrupt->SourceIndex = index;
    return OS_EOK;
}

// Stands in for port.c: the port answers with the signature of its device,
// and its interrupt is set up for the legacy line.
oserr_t
PS2PortInitialize(
    _In_ PS2Port_t* port)
{
    DeviceInterruptInitialize(&port->Interrupt, NULL);
    port->Interrupt.Line.Line = port->Index == 0 ? PS2_PORT1_IRQ : PS2_PORT2_IRQ;
    port->Signature = g_signatures[port->Index];
    port->State = PortStateConnected;
    __atomic_add_fetch(&g_portsInitialized, 1, __ATOMIC_SEQ_CST);
    return OS_EOK;
}

// Stands in for port.c. The id is stored only after deviced has already sent
// the device to the driver.
oserr_t
PS2RegisterDevice(
    _In_ PS2Port_t* port)
{
    CHECK(port->State == PortStateConnected && port->DeviceState != PS2PortDeviceRegistered);
    g_devicedStarted[port->Index] = 0;
    CHECK(__HostThreadCreate(&g_deviced[port->Index], NULL, __DevicedSendPort,
                         (void*)(uintptr_t)port->Index) == 0);
    while (!g_devicedStarted[port->Index]) {
        __HostThreadYield();
    }
    __HostSleepMicroseconds(TEST_REGISTER_DELAY_US);
    port->DeviceId = TEST_PORT_ID_BASE + port->Index;
    port->DeviceState = PS2PortDeviceRegistered;
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    CHECK(device == TEST_KEYBOARD_ID);
    g_resourceCalls++;
    memset(resources, 0, sizeof(*resources));
    resources->Registers[0].Type = DeviceIoPortBased;
    resources->Registers[0].Access.Port.Base = g_listCommandPort ? PS2_COMMAND_PORT : 0x70;
    resources->Registers[0].Access.Port.Length = 1;
    resources->Registers[1].Type = DeviceIoPortBased;
    resources->Registers[1].Access.Port.Base = PS2_DATA_PORT;
    resources->Registers[1].Access.Port.Length = 1;
    resources->Count = 2;
    return OS_EOK;
}

oserr_t
PS2KeyboardInitialize(
    _In_ PS2Controller_t* controller,
    _In_ int              portIndex,
    _In_ int              translation)
{
    CHECK(controller == Ps2Controller);
    CHECK(__atomic_load_n(&g_portsInitialized, __ATOMIC_SEQ_CST) == PS2_MAXPORTS);
    CHECK(portIndex == 0 && translation == 0);
    CHECK(controller->Ports[0].DeviceId == TEST_PORT_ID_BASE);
    g_keyboardCalls++;
    return OS_EOK;
}

oserr_t
PS2MouseInitialize(
    _In_ PS2Controller_t* controller,
    _In_ int              index)
{
    CHECK(controller == Ps2Controller);
    CHECK(__atomic_load_n(&g_portsInitialized, __ATOMIC_SEQ_CST) == PS2_MAXPORTS);
    CHECK(index == 1);
    CHECK(controller->Ports[1].DeviceId == TEST_PORT_ID_BASE + 1);
    g_mouseCalls++;
    return OS_EOK;
}

oserr_t PS2KeyboardCleanup(PS2Controller_t* controller, int portIndex) { (void)controller; (void)portIndex; return OS_EOK; }
oserr_t PS2MouseCleanup(PS2Controller_t* controller, int index) { (void)controller; (void)index; return OS_EOK; }
void PS2KeyboardInterrupt(PS2Port_t* port) { (void)port; }
void PS2MouseInterrupt(PS2Port_t* port) { (void)port; }

// An ACPI device of the namespace, as the bus sends it.
static AcpiDevice_t*
__AcpiDevice(
    _In_ uuid_t      id,
    _In_ const char* ids,
    _In_ size_t      idLength,
    _In_ const char* path)
{
    AcpiDevice_t* device = calloc(1, sizeof(*device));

    CHECK(device != NULL);
    device->Base.Id = id;
    device->Base.Kind = DeviceDescriptionAcpi;
    device->Base.Length = sizeof(*device);
    device->Version = ACPI_DEVICE_VERSION;
    device->Status = 0x0F;
    memcpy(device->Ids, ids, idLength);
    device->IdLength = (uint32_t)idLength;
    strcpy(device->Path, path);
    CHECK(AcpiDeviceValidate(device));
    return device;
}

// Sends one ACPI device to the driver, as the module server does.
static void
__SendAcpi(
    _In_ AcpiDevice_t* device)
{
    usched_mtx_lock(&g_registrationLock);
    __RegisterDevice(&device->Base);
    usched_mtx_unlock(&g_registrationLock);
}

static void
__JoinPort(
    _In_ int index)
{
    CHECK(__HostThreadJoin(g_deviced[index], NULL) == 0);
}

static void
__Reset(void)
{
    g_portsInitialized = 0;
    g_keyboardCalls = g_mouseCalls = 0;
    g_warnings = g_errors = 0;
    g_resourceCalls = 0;
    g_listCommandPort = 1;
    memset((void*)g_devicedStarted, 0, sizeof(g_devicedStarted));
    CHECK(OnLoad() == OS_EOK);
}

// The controller of fixed.c, as before ACPI: both ports get their device
// at once, with the ISA lines.
static void
__TestLegacy(void)
{
    struct sys_device_bus bus = { 0 };
    struct sys_device     controller = { 0 };
    int                   i;

    __Reset();
    // The controller registration runs on this thread and registers both
    // ports. Their registrations run on deviced threads.
    bus.id = TEST_CONTROLLER_ID;
    controller.content_type = SYS_DEVICE_CONTENT_BUS;
    controller.content.bus = bus;
    ctt_driver_register_device_invocation(NULL, &controller);
    for (i = 0; i < PS2_MAXPORTS; i++) {
        __JoinPort(i);
    }

    CHECK(Ps2Controller->Source == PS2ControllerLegacy);
    CHECK(Ps2Controller->Ports[0].DeviceId == TEST_PORT_ID_BASE);
    CHECK(Ps2Controller->Ports[1].DeviceId == TEST_PORT_ID_BASE + 1);
    CHECK(Ps2Controller->Ports[0].Interrupt.Line.Line == PS2_PORT1_IRQ);
    CHECK(Ps2Controller->Ports[1].Interrupt.Line.Line == PS2_PORT2_IRQ);
    CHECK(Ps2Controller->Ports[0].Interrupt.DeviceId == UUID_INVALID);
    CHECK(g_keyboardCalls == 1);
    CHECK(g_mouseCalls == 1);
    CHECK(g_warnings == 0 && g_errors == 0 && g_resourceCalls == 0);
    printf("register: both port devices registered after the controller\n");
    OnUnload();
}

// Checks that a port takes the interrupt of an ACPI device: source 0 of it,
// not a legacy line.
static void
__CheckAcpiSource(
    _In_ int    index,
    _In_ uuid_t device)
{
    const DeviceInterrupt_t* interrupt = &Ps2Controller->Ports[index].Interrupt;

    CHECK(interrupt->DeviceId == device && interrupt->SourceIndex == 0);
    CHECK(interrupt->Line.Line == INTERRUPT_NONE && interrupt->Flags == INTERRUPT_EXCLUSIVE);
}

// The keyboard device first: port 1 starts at once, and port 2 waits for the
// mouse device.
static void
__TestAcpiKeyboardFirst(void)
{
    static const char keyboard[] = "PNP0303";
    static const char mouse[] = "PNP0F13";

    __Reset();
    __SendAcpi(__AcpiDevice(TEST_KEYBOARD_ID, keyboard, sizeof(keyboard), "\\_SB_.PCI0.SF8_.KBD_"));
    __JoinPort(0);
    CHECK(Ps2Controller->Source == PS2ControllerAcpi && g_resourceCalls == 1);
    CHECK(Ps2Controller->DataSpace.Access.Port.Base == PS2_DATA_PORT);
    CHECK(Ps2Controller->CommandSpace.Access.Port.Base == PS2_COMMAND_PORT);
    CHECK(Ps2Controller->Ports[0].DeviceState == PS2PortDeviceRegistered);
    CHECK(Ps2Controller->Ports[1].DeviceState == PS2PortDeviceWaiting);
    __CheckAcpiSource(0, TEST_KEYBOARD_ID);
    CHECK(g_keyboardCalls == 1 && g_mouseCalls == 0);

    __SendAcpi(__AcpiDevice(TEST_AUX_ID, mouse, sizeof(mouse), "\\_SB_.PCI0.SF8_.MOU_"));
    __JoinPort(1);
    CHECK(Ps2Controller->AuxDevice == TEST_AUX_ID);
    CHECK(Ps2Controller->Ports[1].DeviceState == PS2PortDeviceRegistered);
    __CheckAcpiSource(1, TEST_AUX_ID);
    CHECK(g_mouseCalls == 1);
    CHECK(g_warnings == 0 && g_errors == 0);
    printf("register: ACPI keyboard device first, the second port waits for the mouse device\n");
    OnUnload();
}

// The mouse device first, with PNP0F13 as a _CID: both ports start with the
// keyboard device.
static void
__TestAcpiMouseFirst(void)
{
    static const char keyboard[] = "PNP0303";
    static const char mouse[] = "SYN0801\0PNP0F13";
    static const char other[] = "PNP0501";

    __Reset();
    __SendAcpi(__AcpiDevice(TEST_AUX_ID, mouse, sizeof(mouse), "\\_SB_.PCI0.SF8_.MOU_"));
    CHECK(Ps2Controller->Source == PS2ControllerNotFound && Ps2Controller->AuxDevice == TEST_AUX_ID);
    CHECK(g_portsInitialized == 0);
    __SendAcpi(__AcpiDevice(TEST_KEYBOARD_ID, keyboard, sizeof(keyboard), "\\_SB_.PCI0.SF8_.KBD_"));
    __JoinPort(0);
    __JoinPort(1);
    __CheckAcpiSource(0, TEST_KEYBOARD_ID);
    __CheckAcpiSource(1, TEST_AUX_ID);
    CHECK(g_keyboardCalls == 1 && g_mouseCalls == 1);

    // A second keyboard or mouse device, and a device that is neither, are
    // left alone with a warning.
    __SendAcpi(__AcpiDevice(30, keyboard, sizeof(keyboard), "\\_SB_.KBD2"));
    __SendAcpi(__AcpiDevice(31, mouse, sizeof(mouse), "\\_SB_.MOU2"));
    __SendAcpi(__AcpiDevice(32, other, sizeof(other), "\\_SB_.COM1"));
    CHECK(g_warnings == 3 && g_errors == 0);
    CHECK(Ps2Controller->Device->Id == TEST_KEYBOARD_ID && Ps2Controller->AuxDevice == TEST_AUX_ID);
    printf("register: ACPI mouse device first, both ports start with the keyboard device\n");
    OnUnload();
}

// A keyboard device without the command port: the controller is not started.
static void
__TestAcpiMissingPort(void)
{
    static const char keyboard[] = "PNP0303";

    __Reset();
    g_listCommandPort = 0;
    __SendAcpi(__AcpiDevice(TEST_KEYBOARD_ID, keyboard, sizeof(keyboard), "\\_SB_.PCI0.SF8_.KBD_"));
    CHECK(g_portsInitialized == 0 && g_keyboardCalls == 0 && g_errors == 2);
    printf("register: an ACPI keyboard device without the command port is refused\n");
    OnUnload();
}

int
main(void)
{
    __TestLegacy();
    __TestAcpiKeyboardFirst();
    __TestAcpiMouseFirst();
    __TestAcpiMissingPort();
    return 0;
}
