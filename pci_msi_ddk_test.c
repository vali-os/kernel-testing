/**
 * Run libddk allocation and cleanup against the PCI programming engine.
 * Check state changes at each kernel call and inject RPC failures before and
 * after PCI operations, including a successful write whose response is lost.
 */
#include <ddk/interrupts/pci.h>
#include <os/types/interrupt_group.h>
#include "../librt/libddk/system/interrupts/interrupt.c"
#include "../librt/libddk/system/interrupts/pci.c"
#include "../services/deviced/bus/pci/msi.c"
#include <stdio.h>

// The engine logs through the kernel log, which is not available on the host.
void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static unsigned char config[256];
static struct PciMsiState pci;
static int allocated, bound, enabled, failCall = -1, failOp = -1, after, persistent;
static unsigned calls, failNth;
static int failStop;
static uint32_t allowed;
static unsigned pciQueries;
static DeviceInterruptMessage_t g_testMessage;

// The numbers of the system calls this fixture answers, taken from the
// generated wrappers in <internal/_syscalls.h>, so the dispatch follows
// syscalls.table. While the constants are defined, syscallN gives only its
// number.
#define syscall1(number, ...) (number)
#define syscall2(number, ...) (number)
#define syscall3(number, ...) (number)
enum __TestSyscall {
    __SC_INTERRUPT_ALLOCATE    = Syscall_InterruptAllocate(0, 0),
    __SC_INTERRUPT_BIND        = Syscall_InterruptBind(0, 0),
    __SC_INTERRUPT_ENABLE      = Syscall_InterruptEnable(0),
    __SC_INTERRUPT_DISABLE     = Syscall_InterruptDisable(0),
    __SC_INTERRUPT_RELEASE     = Syscall_InterruptRelease(0),
    __SC_INTERRUPT_GET_MESSAGE = Syscall_InterruptGetMessage(0, 0, 0)
};
#undef syscall1
#undef syscall2
#undef syscall3

SCTYPE
syscall3(SCTYPE number, SCTYPE handle, SCTYPE index, SCTYPE output)
{
    DeviceInterruptMessage_t* message = (void*)output;

    CHECK(number == __SC_INTERRUPT_GET_MESSAGE && allocated && handle == 1023);
    calls++;
    if (number == failCall || calls == failNth) {
        return OS_EUNKNOWN;
    }
    if (index != 0) {
        return OS_EINVALPARAMS;
    }
    *message = g_testMessage;
    return OS_EOK;
}

static uint32_t readConfig(void* context, size_t offset, size_t width)
{
    uint32_t value = 0;
    (void)context;
    for (size_t i = 0; i < width; i++) value |= (uint32_t)config[offset + i] << (8 * i);
    return value;
}
static void writeConfig(void* context, size_t offset, uint32_t value, size_t width)
{
    (void)context;
    for (size_t i = 0; i < width; i++) config[offset + i] = (unsigned char)(value >> (8 * i));
}
static struct PciConfigOperations access = {NULL, readConfig, writeConfig};

oserr_t OSDeviceIOCtl(uuid_t device, enum OSIOCtlRequest op, void* buffer, size_t length)
{
    CHECK(device == 42);
    if (op == OSIOCTLREQUEST_PCI_INTERRUPT_QUERY) {
        pciQueries++;
        CHECK(length == sizeof(struct PciInterruptSupport));
        *(struct PciInterruptSupport*)buffer = (struct PciInterruptSupport) {
            .Strategies = allowed,
            .MsiCapacity = 32, .ControllerID = 91,
            .MsixCapacity = 2048
        };
        return OS_EOK;
    }
    CHECK(op == OSIOCTLREQUEST_PCI_INTERRUPT && length == sizeof(struct PciInterruptRequest));
    struct PciInterruptRequest* request = buffer;
    CHECK(allocated);
    if (request->Operation == PciInterruptDisable && failStop) return OS_EUNKNOWN;
    if (request->Operation == PciInterruptEnable) CHECK(bound && enabled);
    int fail = request->Operation == (unsigned)failOp;
    if (fail && !persistent) failOp = -1;
    if (fail && !after) return OS_EUNKNOWN;
    oserr_t status = PciMsiControl(&access, &pci, request);
    return fail ? OS_EUNKNOWN : status;
}
uuid_t GetNativeHandle(int descriptor) { return (uuid_t)descriptor; }

SCTYPE syscall2(SCTYPE number, SCTYPE first, SCTYPE second)
{
    calls++;
    if (number == failCall || calls == failNth) return OS_EUNKNOWN;
    if (number == __SC_INTERRUPT_ALLOCATE) {
        InterruptGroupRequest_t* request = (void*)first;
        InterruptGroupResult_t* result = (void*)second;
        CHECK(!allocated);
        if (request->Kind == InterruptSourceMessage) CHECK(request->ControllerID == 91);
        *result = (InterruptGroupResult_t) {
            .Handle = 1023, .Count = 1,
            .Kind = request->Kind
        };
        allocated = 1;
    } else {
        CHECK(number == __SC_INTERRUPT_BIND && allocated && !enabled);
        bound = 1;
    }
    return OS_EOK;
}
SCTYPE syscall1(SCTYPE number, SCTYPE handle)
{
    CHECK(allocated && handle == 1023);
    calls++;
    if (number == failCall || calls == failNth) return OS_EUNKNOWN;
    if (number == __SC_INTERRUPT_ENABLE) {
        CHECK(bound);
        enabled = 1;
    } else if (number == __SC_INTERRUPT_DISABLE) {
        CHECK(!(readConfig(NULL, 0x42, 2) & MSI_ENABLE));
        enabled = 0;
        bound = 0;
    } else {
        CHECK(number == __SC_INTERRUPT_RELEASE && pci.Stage == PciMsiUnused && !bound && !enabled);
        allocated = 0;
    }
    return OS_EOK;
}
static irqstatus_t handler(InterruptFunctionTable_t* functions, void* context)
{ (void)functions; (void)context; return IRQSTATUS_HANDLED; }

static DeviceInterrupt_t setup(void)
{
    DeviceInterrupt_t irq;
    BusDevice_t device = {.Base.Id = 42, .Type = BusTypePci};
    memset(config, 0, sizeof(config));
    memset(&pci, 0, sizeof(pci));
    writeConfig(NULL, 6, 0x10, 2); writeConfig(NULL, 0x34, 0x40, 1);
    writeConfig(NULL, 0x40, 5, 1); writeConfig(NULL, 0x42, MSI_64, 2);
    allocated = bound = enabled = after = persistent = 0;
    failStop = 0;
    failCall = failOp = -1; calls = failNth = 0;
    allowed = INTERRUPT_STRATEGY_MSI;
    pciQueries = 0;
    g_testMessage = (DeviceInterruptMessage_t) {
        .AddressLow = 0xfee00000,
        .Data = 0x90
    };
    device.Base.Kind = DeviceDescriptionBus;
    device.Base.Length = sizeof(device);
    DeviceInterruptInitialize(&irq, &device.Base);
    return irq;
}
static void reserve(DeviceInterrupt_t* irq)
{
    uint32_t count;
    CHECK(DeviceInterruptAllocatePci(irq, 1, 1, INTERRUPT_STRATEGY_MSI, &count) == OS_EOK);
    CHECK(count == 1 && DeviceInterruptGetPciMode(irq) == INTERRUPT_STRATEGY_MSI);
    CHECK(DeviceInterruptSetHandler(irq, 0, handler) == OS_EOK);
}
static void gone(DeviceInterrupt_t* irq)
{
    CHECK(DeviceInterruptDestroy(irq) == OS_EOK);
    CHECK(DeviceInterruptDestroy(irq) == OS_EOK);
    CHECK(!irq->State && !irq->Vectors && !irq->Count);
    CHECK(!allocated && !bound && !enabled && pci.Stage == PciMsiUnused);
}

static void
__TestNonPciBus(
    _In_ BusType_t type)
{
    BusDevice_t       device = {
        .Base.Id = 42,
        .Type = type,
        .InterruptLine = 64,
        .InterruptPin = 2,
        .InterruptAcpiConform = INTERRUPT_ACPICONFORM_PRESENT
    };
    DeviceInterrupt_t irq;
    uint32_t          count;

    irq = setup();
    device.Base.Kind = DeviceDescriptionBus;
    device.Base.Length = sizeof(device);
    DeviceInterruptInitialize(&irq, &device.Base);
    CHECK(irq.BusKind != DeviceInterruptBusPci);
    CHECK(irq.DeviceId == device.Base.Id);
    CHECK(irq.Line.Line == device.InterruptLine && irq.Line.Pin == device.InterruptPin);
    CHECK(irq.Line.AcpiConform == device.InterruptAcpiConform);
    CHECK(DeviceInterruptAllocatePci(&irq, 1, 1, INTERRUPT_STRATEGY_MSI, &count) == OS_EINVALPARAMS);
    CHECK(count == 0 && !allocated && pciQueries == 0);
    CHECK(DeviceInterruptAllocate(&irq, 1, 1, &count) == OS_EOK);
    CHECK(count == 1 && irq.Kind == InterruptSourceLine && DeviceInterruptGetPciMode(&irq) == 0);
    CHECK(pci.Stage == PciMsiUnused && pciQueries == 0);
    gone(&irq);
}

int main(void)
{
    DeviceInterrupt_t irq;
    DeviceInterruptMessage_t message;
    uint32_t count;

    DeviceInterruptInitialize(&irq, NULL);
    CHECK(irq.BusKind != DeviceInterruptBusPci && irq.DeviceId == UUID_INVALID);
    CHECK(irq.Line.Line == INTERRUPT_NONE && irq.Line.Pin == INTERRUPT_NONE);
    CHECK(!irq.Count && !DeviceInterruptGetPciMode(&irq) && !irq.Vectors && !irq.State);

    __TestNonPciBus(BusTypeGeneric);
    // A future nonzero bus type must not be mistaken for PCI.
    __TestNonPciBus((BusType_t)2);

    irq = setup(); reserve(&irq);
    CHECK(irq.BusKind == DeviceInterruptBusPci && pciQueries == 1);
    CHECK(DeviceInterruptGetMessage(&irq, 0, &message) == OS_EOK);
    CHECK(message.AddressLow == 0xfee00000 && message.AddressHigh == 0 && message.Data == 0x90);
    CHECK(readConfig(NULL, 0x44, 4) == message.AddressLow);
    gone(&irq);
    // A failed message query must release the reservation without programming a payload.
    irq = setup(); failCall = __SC_INTERRUPT_GET_MESSAGE;
    CHECK(DeviceInterruptAllocatePci(&irq, 1, 1, INTERRUPT_STRATEGY_MSI, &count) == OS_EUNKNOWN);
    CHECK(count == 0 && !irq.State && !allocated && pci.Stage == PciMsiUnused);
    // Failure of the cleanup call retains the handle for a later Destroy.
    irq = setup(); failCall = __SC_INTERRUPT_GET_MESSAGE; failNth = 3;
    CHECK(DeviceInterruptAllocatePci(&irq, 1, 1, INTERRUPT_STRATEGY_MSI, &count) == OS_EUNKNOWN);
    CHECK(count == 0 && irq.State && allocated && pci.Stage == PciMsiUnused);
    CHECK(DeviceInterruptEnable(&irq) == OS_EBUSY);
    failCall = -1; failNth = 0; gone(&irq);
    // Program can succeed remotely while rollback cannot stop the provider.
    // Preserve the reservation and reject use until Destroy can finish.
    irq = setup(); failOp = PciInterruptProgram; after = 1; failStop = 1;
    CHECK(DeviceInterruptAllocatePci(&irq, 1, 1, INTERRUPT_STRATEGY_MSI, &count) == OS_EUNKNOWN);
    CHECK(count == 0 && irq.State && allocated && pci.Stage == PciMsiProgrammed);
    CHECK(DeviceInterruptEnable(&irq) == OS_EBUSY);
    failStop = 0; gone(&irq);
    // Retry Reserve, Program, Enable, Disable and Release after losing their responses.
    for (int op = 0; op <= PciInterruptRelease; op++) for (int applied = 0; applied < 2; applied++) {
        irq = setup();
        if (op <= PciInterruptProgram) {
            failOp = op; after = applied;
            CHECK(DeviceInterruptAllocatePci(&irq, 1, 1, INTERRUPT_STRATEGY_MSI, &count) != OS_EOK);
            CHECK(count == 0);
        } else {
            reserve(&irq);
            if (op != PciInterruptEnable) CHECK(DeviceInterruptEnable(&irq) == OS_EOK);
            failOp = op; after = applied;
            if (op == PciInterruptEnable) CHECK(DeviceInterruptEnable(&irq) != OS_EOK);
            if (op == PciInterruptDisable) {
                CHECK(DeviceInterruptDisable(&irq) != OS_EOK);
                CHECK(bound && enabled && allocated); // No premature unmapping.
            }
            if (op == PciInterruptRelease) CHECK(DeviceInterruptDestroy(&irq) != OS_EOK);
        }
        gone(&irq);
    }
    // Keep all handler resources while hardware still cannot be stopped.
    irq = setup(); reserve(&irq); CHECK(DeviceInterruptEnable(&irq) == OS_EOK);
    failOp = PciInterruptDisable; persistent = 1;
    CHECK(DeviceInterruptDestroy(&irq) != OS_EOK);
    CHECK(bound && enabled && allocated && pci.Stage != PciMsiUnused && irq.State);
    failOp = -1; gone(&irq);
    // Enable succeeds remotely, but its response is lost and stopping fails.
    // The next Enable must finish cleanup before it can succeed.
    irq = setup(); reserve(&irq);
    failOp = PciInterruptEnable; after = 1; failStop = 1;
    CHECK(DeviceInterruptEnable(&irq) != OS_EOK);
    CHECK(bound && enabled && irq.State->Delivery == InterruptDeliveryKernelEnabled);
    CHECK(DeviceInterruptEnable(&irq) != OS_EOK);
    failStop = 0;
    CHECK(DeviceInterruptEnable(&irq) == OS_EOK);
    gone(&irq);
    // Disable succeeds remotely, but its response is lost. Enable must restore
    // PCI delivery even though the local Enabled bit is still set.
    irq = setup(); reserve(&irq); CHECK(DeviceInterruptEnable(&irq) == OS_EOK);
    failOp = PciInterruptDisable; after = 1;
    CHECK(DeviceInterruptDisable(&irq) != OS_EOK);
    CHECK(!(readConfig(NULL, 0x42, 2) & MSI_ENABLE));
    CHECK(DeviceInterruptEnable(&irq) == OS_EOK);
    CHECK(readConfig(NULL, 0x42, 2) & MSI_ENABLE);
    gone(&irq);
    // A provider stop can fail before any handler has been bound. Resource
    // edits must still wait for cleanup, rather than treating no mappings as
    // proof that the whole allocation is quiescent.
    irq = setup(); reserve(&irq);
    failStop = 1;
    CHECK(DeviceInterruptDisable(&irq) == OS_EUNKNOWN);
    CHECK(!bound && !enabled && irq.State->Delivery == InterruptDeliveryStopPending);
    CHECK(irq.State->Phase == InterruptPhaseReady);
    CHECK(DeviceInterruptSetHandler(&irq, 0, handler) == OS_EBUSY);
    CHECK(DeviceInterruptSetDescriptor(&irq, 0, 7) == OS_EBUSY);
    CHECK(DeviceInterruptAddMemoryResource(&irq, 0, 0x1000, 64, 0) == OS_EBUSY);
    CHECK(DeviceInterruptEnable(&irq) == OS_EUNKNOWN);
    CHECK(!bound && !enabled);
    failStop = 0;
    CHECK(DeviceInterruptEnable(&irq) == OS_EOK);
    CHECK(bound && enabled && irq.State->Delivery == InterruptDeliveryEnabled);
    CHECK(readConfig(NULL, 0x42, 2) & MSI_ENABLE);
    failCall = __SC_INTERRUPT_RELEASE;
    CHECK(DeviceInterruptDestroy(&irq) == OS_EUNKNOWN);
    CHECK(irq.State->Phase == InterruptPhaseDestroying);
    CHECK(DeviceInterruptDisable(&irq) == OS_EOK);
    CHECK(DeviceInterruptSetHandler(&irq, 0, handler) == OS_EBUSY);
    CHECK(DeviceInterruptGetMessage(&irq, 0, &message) == OS_EBUSY);
    CHECK(DeviceInterruptEnable(&irq) == OS_EBUSY);
    failCall = -1;
    gone(&irq);
    // Keep the state after failed allocation rollback, and reject Enable.
    irq = setup(); failOp = PciInterruptReserve; after = 1;
    failCall = __SC_INTERRUPT_RELEASE;
    CHECK(DeviceInterruptAllocatePci(&irq, 1, 1, INTERRUPT_STRATEGY_MSI, &count) != OS_EOK);
    CHECK(irq.State && allocated && pci.Stage == PciMsiUnused);
    CHECK(DeviceInterruptEnable(&irq) == OS_EBUSY);
    failCall = -1; gone(&irq);
    // Fail each kernel call during setup and teardown, then retry.
    // Bind and Enable fail an enable, Disable and Release fail a destroy.
    // Handler unmapping is part of Disable.
    const int lifecycleCalls[] = {
        __SC_INTERRUPT_BIND, __SC_INTERRUPT_ENABLE, __SC_INTERRUPT_DISABLE, __SC_INTERRUPT_RELEASE
    };
    for (size_t i = 0; i < sizeof(lifecycleCalls) / sizeof(lifecycleCalls[0]); i++) {
        int  call = lifecycleCalls[i];
        bool teardown = call == __SC_INTERRUPT_DISABLE || call == __SC_INTERRUPT_RELEASE;

        irq = setup(); reserve(&irq);
        if (teardown) CHECK(DeviceInterruptEnable(&irq) == OS_EOK);
        failCall = call;
        if (!teardown) CHECK(DeviceInterruptEnable(&irq) != OS_EOK);
        else CHECK(DeviceInterruptDestroy(&irq) != OS_EOK);
        CHECK(allocated);
        failCall = -1; gone(&irq);
    }
    irq = setup(); reserve(&irq);
    for (unsigned i = 0; i < 20; i++) {
        CHECK(DeviceInterruptEnable(&irq) == OS_EOK);
        CHECK(DeviceInterruptEnable(&irq) == OS_EOK);
        CHECK(DeviceInterruptDisable(&irq) == OS_EOK);
        CHECK(DeviceInterruptDisable(&irq) == OS_EOK);
    }
    gone(&irq);
    // Fall back from unsupported MSI only if the caller allows INTx.
    irq = setup(); allowed = 0;
    CHECK(DeviceInterruptAllocatePci(&irq, 1, 4, INTERRUPT_STRATEGY_ANY, &count) == OS_EOK);
    CHECK(DeviceInterruptGetPciMode(&irq) == INTERRUPT_STRATEGY_INTx && pci.Stage == PciMsiUnused); gone(&irq);
    irq = setup(); allowed = 0;
    CHECK(DeviceInterruptAllocatePci(&irq, 1, 1, INTERRUPT_STRATEGY_MSI, &count) == OS_ENOTSUPPORTED);
    CHECK(!allocated);
    irq = setup();
    CHECK(DeviceInterruptAllocatePci(&irq, 2, 2, INTERRUPT_STRATEGY_ANY, &count) == OS_ENOTSUPPORTED);
    CHECK(DeviceInterruptAllocatePci(&irq, 1, 1, INTERRUPT_STRATEGY_MSIX, &count) == OS_ENOTSUPPORTED);
    CHECK(count == 0 && !allocated && pci.Stage == PciMsiUnused);
    allowed = 0;
    CHECK(DeviceInterruptAllocatePci(&irq, 1, UINT32_MAX, INTERRUPT_STRATEGY_ANY, &count) == OS_EOK);
    CHECK(count == 1 && DeviceInterruptGetPciMode(&irq) == INTERRUPT_STRATEGY_INTx);
    gone(&irq);
    printf("PCI MSI libddk: RPC uncertainty, rollback, retained cleanup, fallback and re-enable PASS\n");
    return 0;
}
