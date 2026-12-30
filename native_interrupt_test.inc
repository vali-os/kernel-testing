#include <ddk/types/interrupt_source.h>
#include <os/types/interrupt_group.h>
#include <os/types/interrupt_controller.h>
#include <ddk/interrupts/bus.h>
// Run the real DDK, syscall copy, group and provider-attachment paths together.
static int g_nativeTestActive;
static int g_nativeWrongLine;
static int g_nativeWrongFlags;

static oserr_t __NativeTestIoctl(uuid_t device, enum OSIOCtlRequest operation, void* buffer, size_t length)
{
    struct DeviceInterruptSourceQuery* support = buffer;
    const struct DeviceInterruptSourceRequest* request = buffer;
    struct InterruptBusVector vector = { 0 };
    struct InterruptBusAttachRequest attach = {
        .Principal = 2, .Device = device, .ControllerID = 77,
        .Count = 1, .Vectors = &vector
    };
    oserr_t status;
    CHECK(g_nativeTestActive && device == 42 && g_currentSpace == 2);
    if (operation == OSIOCTLREQUEST_INTERRUPT_QUERY) {
        CHECK(length == sizeof(*support));
        CHECK(support->Index < 2);
        support->Kind = InterruptSourceFixedLine;
        support->ControllerID = 77;
        support->Line = (DeviceInterruptLine_t) {
            64 + support->Index, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED
        };
        return OS_EOK;
    }
    CHECK(operation == OSIOCTLREQUEST_INTERRUPT_CONTROL && length == sizeof(*request));
    g_currentSpace = 3;
    if (request->Operation == DeviceInterruptSourceReserve) {
        attach.Allocation = request->Allocation;
        attach.Line = 64 + request->Index + g_nativeWrongLine;
        attach.LineFlags = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED;
        if (g_nativeWrongFlags) {
            attach.LineFlags |= INTERRUPT_ACPICONFORM_TRIGGERMODE;
        }
        status = DeviceInterruptBusAttach(&attach);
    } else if (request->Operation == DeviceInterruptSourceEnable) {
        status = DeviceInterruptBusStatus(request->Allocation, 2, device);
    } else if (request->Operation == DeviceInterruptSourceRelease) {
        status = DeviceInterruptBusClose(request->Allocation, 2, device);
    } else {
        CHECK(request->Operation == DeviceInterruptSourceDisable);
        status = OS_EOK;
    }
    g_currentSpace = 2;
    return status;
}

// Extended SPIs (4096..5119) are fixed device lines on AArch64 like classic
// ones. The architecture hook checks the number, and the shared code still
// checks that the named controller owns the line.
static void __TestExtendedFixedLines(void)
{
    const uint32_t accepted[] = {1019, 4096, 4101, 5119};
    const uint32_t refused[] = {1020, 4095, 5120};
    InterruptLineSourceIdentity_t identity = { .Version = 1, .FirmwareController = 81 };
    InterruptGroupRequest_t request = {
        .Line = { 4101, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_FIXED },
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceFixedLine,
        .ControllerID = 81
    };
    InterruptGroupResult_t result;
    uuid_t id;

    CHECK(__CreateLineController(81, 4096, 1024) == OS_EOK);
    CHECK(__CreateLineController(82, 1000, 20) == OS_EOK);
    g_registryAllocations += 2;
    for (size_t i = 0; i < SIZEOF_ARRAY(accepted); i++) {
        identity.FirmwareController = accepted[i] < 4096 ? 82 : 81;
        identity.Line = accepted[i];
        id = 0xdead;
        CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == identity.FirmwareController);
    }
    for (size_t i = 0; i < SIZEOF_ARRAY(refused); i++) {
        identity.FirmwareController = 81;
        identity.Line = refused[i];
        id = 0xdead;
        CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
    }

    // The line is valid, but controller 77 does not own it.
    identity.FirmwareController = 77;
    identity.Line = 4101;
    CHECK(__ResolveLineSource(&identity, &id) == OS_ENOTSUPPORTED);
    request.ControllerID = 77;
    CHECK(ScInterruptAllocate(&request, &result) == OS_ENOTSUPPORTED);

    // An extended line reaches allocation with its full number.
    request.ControllerID = 81;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EOK && result.Count == 1);
    CHECK(result.Kind == InterruptSourceFixedLine);
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    __CheckEmpty();
}

// The x86 rule (kernel/arch/x86/interrupts/api.c): a fixed line is the GSIV
// before the MADT override, and every line with a physical vector (0 to 95)
// may be one. The check runs once on the pin after the override (resolve)
// and once on the GSIV (reservation). An override that moves an ISA IRQ to
// a pin of another I/O APIC is the known limit: the reservation finds the
// controller of the GSIV, which is not the controller of the pin, and is
// refused. Controller 83 owns lines 0 and 1, controller 84 lines 2 and 3,
// and the model moves IRQ 0 to GSI 2.
static void __TestX86GsivLines(void)
{
    const unsigned int            fixed = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED;
    InterruptLineSourceIdentity_t identity = {
        .Version = 2, .Kind = InterruptLineSourceGsiv, .AcpiConform = fixed, .Line = 20
    };
    InterruptGroupRequest_t request = {
        .Line = { 1020, INTERRUPT_NONE, fixed },
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceFixedLine,
        .ControllerID = 80
    };
    InterruptGroupResult_t result;
    InterruptGroupResult_t second;
    unsigned int           calls;
    uuid_t                 id = 0xdead;

    g_fixedLineRule = TestFixedLineX86;
    // GSI 20 of controller 79, active low as PCI devices are.
    identity.AcpiConform = fixed | INTERRUPT_ACPICONFORM_POLARITY | INTERRUPT_ACPICONFORM_TRIGGERMODE;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == 79);
    CHECK(g_resolvedConform == identity.AcpiConform);
    // A number past the physical vectors: controller 80 owns 1020, but no
    // x86 line can be that number, neither resolved nor reserved.
    id = 0xdead;
    identity.Line = 1020;
    identity.AcpiConform = fixed;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);

    // IRQ 0 resolves to the controller of GSI 2, but its reservation names
    // the GSIV, which another controller owns.
    CHECK(__CreateLineController(83, 0, 2) == OS_EOK);
    CHECK(__CreateLineController(84, 2, 2) == OS_EOK);
    g_registryAllocations += 2;
    identity.Line = 0;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == 84);
    // The caller gets the flags of the hook, not the ones of its descriptor.
    identity.AcpiConform = fixed | INTERRUPT_ACPICONFORM_SHAREABLE | INTERRUPT_ACPICONFORM_TRIGGERMODE;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == 84);
    CHECK(g_resolvedConform == (fixed | INTERRUPT_ACPICONFORM_SHAREABLE));
    identity.AcpiConform = fixed;
    request.Line.Line = 0;
    request.ControllerID = 84;
    CHECK(ScInterruptAllocate(&request, &result) == OS_ENOTSUPPORTED);
    // An ISA IRQ without an override keeps its number on both sides.
    identity.Line = 1;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == 83);

    // The flag of a legacy descriptor reaches the hook, which decides about it.
    id = 0xdead;
    calls = g_gsivHookCalls;
    identity.AcpiConform = fixed | INTERRUPT_ACPICONFORM_ISA_IRQ;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == 83);
    CHECK(g_gsivHookCalls == calls + 1);
    CHECK(g_resolvedConform == identity.AcpiConform);
    identity.AcpiConform |= INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == 83);
    CHECK(g_resolvedConform == (fixed | INTERRUPT_ACPICONFORM_ISA_IRQ));

    // One device can name a line with a legacy descriptor and another with an
    // Interrupt() descriptor. Both reservations share the line.
    request.Line.Line = 1;
    request.Line.AcpiConform = fixed | INTERRUPT_ACPICONFORM_SHAREABLE | INTERRUPT_ACPICONFORM_ISA_IRQ;
    request.ControllerID = 83;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EOK);
    request.Line.AcpiConform = fixed | INTERRUPT_ACPICONFORM_SHAREABLE;
    CHECK(ScInterruptAllocate(&request, &second) == OS_EOK);
    CHECK(ScInterruptRelease(second.Handle) == OS_EOK);
    CHECK(ScInterruptRelease(result.Handle) == OS_EOK);
    g_fixedLineRule = TestFixedLineRefused;
}

// Version 2 of the line identity: the GSIV kind names an ACPI interrupt.
// The architecture hook turns the GSIV into a line, and the controller that
// owns the line is the answer. Run after __TestExtendedFixedLines, so the
// controllers 77 (64..71), 79 (16..31), 80 (1020..1023), 81 (4096..5119) and
// 82 (1000..1019) exist.
static void __TestGsivLines(void)
{
    const unsigned int fixed = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED;
    const struct {
        uint32_t     Gsiv;
        unsigned int Flags;
        oserr_t      Status;
        uuid_t       Controller;
    } cases[] = {
        // A level high SPI, an edge shared extended SPI (as on the Zenbook)
        // and the last classic SPI.
        { 65, fixed | INTERRUPT_ACPICONFORM_TRIGGERMODE, OS_EOK, 77 },
        { 4147, fixed | INTERRUPT_ACPICONFORM_SHAREABLE, OS_EOK, 81 },
        { 1019, fixed, OS_EOK, 82 },
        // Active low, level and edge: the GIC can't take them.
        { 66, fixed | INTERRUPT_ACPICONFORM_TRIGGERMODE | INTERRUPT_ACPICONFORM_POLARITY, OS_ENOTSUPPORTED, 0 },
        { 66, fixed | INTERRUPT_ACPICONFORM_POLARITY, OS_ENOTSUPPORTED, 0 },
        // A PPI and a special ID have controllers here, but are no SPIs.
        { 31, fixed, OS_EINVALPARAMS, 0 },
        { 1020, fixed, OS_EINVALPARAMS, 0 },
        // An extended SPI without a table slot.
        { 4200, fixed, OS_EINVALPARAMS, 0 },
        // An SPI no controller owns.
        { 72, fixed, OS_ENOTSUPPORTED, 0 },
        // The flags: FIXED and PRESENT are needed, unknown bits refused.
        { 65, INTERRUPT_ACPICONFORM_PRESENT, OS_EINVALPARAMS, 0 },
        { 65, INTERRUPT_ACPICONFORM_FIXED, OS_EINVALPARAMS, 0 },
        { 65, fixed | 0x40, OS_EINVALPARAMS, 0 },
    };
    InterruptLineSourceIdentity_t identity;
    unsigned int                  calls;
    unsigned int                  conform = __TEST_NO_CONFORM;
    uuid_t                        id;

    CHECK(sizeof(InterruptLineSourceIdentity_t) == 16);
    g_fixedLineRule = TestFixedLineGic;
    g_extendedSlots = 64;
    for (size_t i = 0; i < SIZEOF_ARRAY(cases); i++) {
        identity = (InterruptLineSourceIdentity_t) {
            .Version = 2, .Kind = InterruptLineSourceGsiv, .AcpiConform = cases[i].Flags, .Line = cases[i].Gsiv
        };
        id = 0xdead;
        if (__ResolveLineSource(&identity, &id) != cases[i].Status) {
            printf("GSIV case %zu (GSIV %u, flags 0x%x) answered another status\n", i, cases[i].Gsiv, cases[i].Flags);
            CHECK(0);
        }
        CHECK(id == (cases[i].Status == OS_EOK ? cases[i].Controller : 0xdead));
        // The GIC rule gives the flags back as they are.
        CHECK(cases[i].Status != OS_EOK || g_resolvedConform == cases[i].Flags);
    }

    // The flags are checked before the hook is asked.
    calls = g_gsivHookCalls;
    identity = (InterruptLineSourceIdentity_t) {
        .Version = 2, .Kind = InterruptLineSourceGsiv, .AcpiConform = fixed | 0x100, .Line = 65
    };
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS && g_gsivHookCalls == calls);

    // The Device Tree kind keeps its meaning in version 2. Version 1 must keep
    // Kind zero, and unknown versions and kinds are refused.
    identity = (InterruptLineSourceIdentity_t) {
        .Version = 2, .Kind = InterruptLineSourceDeviceTree, .FirmwareController = 77, .Line = 65
    };
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == 77);
    // The kernel function must write the flags for both kinds. The system call gives it
    // a variable without a value, which can hold the right one by chance.
    CHECK(InterruptLineSourceResolve(&identity, &id, &conform) == OS_EOK && conform == 0);
    conform = __TEST_NO_CONFORM;
    identity.Kind = InterruptLineSourceGsiv;
    identity.AcpiConform = fixed;
    CHECK(InterruptLineSourceResolve(&identity, &id, &conform) == OS_EOK && conform == fixed);
    conform = __TEST_NO_CONFORM;
    calls = g_gsivHookCalls;
    identity.Version = 1;
    identity.Kind = InterruptLineSourceGsiv;
    identity.AcpiConform = fixed;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS);
    identity.Version = 3;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS);
    identity.Version = 2;
    identity.Kind = 2;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS);
    CHECK(g_gsivHookCalls == calls);

    // An architecture without fixed device lines refuses them, also when
    // the hook moved an ISA IRQ with its override (IRQ 0 to GSI 2 here).
    g_fixedLineRule = TestFixedLineRefused;
    identity = (InterruptLineSourceIdentity_t) {
        .Version = 2, .Kind = InterruptLineSourceGsiv, .AcpiConform = fixed | INTERRUPT_ACPICONFORM_POLARITY,
        .Line = 0
    };
    id = 0xdead;
    calls = g_gsivHookCalls;
    CHECK(__ResolveLineSource(&identity, &id) == OS_ENOTSUPPORTED && id == 0xdead);
    CHECK(g_gsivHookCalls == calls + 1);
    // The hook accepted the line here, and the refusal came after it. The system call
    // would hide a change, so the kernel function is asked directly.
    CHECK(InterruptLineSourceResolve(&identity, &id, &conform) == OS_ENOTSUPPORTED);
    CHECK(id == 0xdead && conform == __TEST_NO_CONFORM);
    identity.Line = 20;
    CHECK(__ResolveLineSource(&identity, &id) == OS_ENOTSUPPORTED && id == 0xdead);

    __TestX86GsivLines();
    g_extendedSlots = 1024;
}

static void __TestNativeInterrupts(void)
{
    InterruptLineSourceIdentity_t identity = {
        .Version = 1,
        .FirmwareController = 77, .Line = 65
    };
    InterruptGroupRequest_t request = {
        .Line = { 65, INTERRUPT_NONE, INTERRUPT_ACPICONFORM_FIXED },
        .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceFixedLine,
        .ControllerID = 78
    };
    InterruptGroupResult_t result;
    Device_t device = { .Id = 42, .Kind = DeviceDescriptionBase, .Length = sizeof(Device_t) };
    DeviceInterrupt_t interrupt;
    uuid_t id = 0xdead;
    uint32_t count;
    unsigned int calls;

    CHECK(__CreateLineController(77, 64, 8) == OS_EOK);
    g_registryAllocations++;
    // The controller registry can include CPU-local and reserved GIC IDs.
    // Owning such a number must not make it a valid fixed device source.
    CHECK(__CreateLineController(79, 16, 16) == OS_EOK);
    CHECK(__CreateLineController(80, 1020, 4) == OS_EOK);
    g_registryAllocations += 2;
    // The GIC rule refuses them by number. An architecture without fixed
    // device lines refuses every one.
    g_fixedLineRule = TestFixedLineGic;
    request.ControllerID = 79;
    request.Line.Line = 31;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    request.ControllerID = 80;
    request.Line.Line = 1020;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    g_fixedLineRule = TestFixedLineRefused;
    CHECK(ScInterruptAllocate(&request, &result) == OS_ENOTSUPPORTED);
    request.ControllerID = 79;
    request.Line.Line = 31;
    CHECK(ScInterruptAllocate(&request, &result) == OS_ENOTSUPPORTED);
    request.ControllerID = 78;
    request.Line.Line = 65;
    // The new resolver keeps the same copied-input, privilege and read-only
    // output guarantees as message resolution. Version 1 keeps Kind zero.
    g_callerCapabilities = __TEST_DRIVER_CAPABILITIES;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EPERMISSIONS);
    g_callerCapabilities = CAPABILITY_ALL;
    g_failCopy = 1;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS);
    g_failCopy = 0;
    identity.Kind = 65;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS);
    identity.Kind = 0;
    CHECK(__ResolveLineSource(NULL, &id) == OS_EINVALPARAMS);
    CHECK(__ResolveLineSource(&identity, NULL) == OS_EINVALPARAMS);
    CHECK(DeviceInterruptLineSourceResolve(&identity, &id, NULL) == OS_EINVALPARAMS);
    CHECK(id == 0xdead);
    // An architecture without fixed device lines refuses them.
    g_fixedLineRule = TestFixedLineRefused;
    CHECK(__ResolveLineSource(&identity, &id) == OS_ENOTSUPPORTED && id == 0xdead);
    // Bypassing firmware resolution must not turn a fixed source into a line
    // there either.
    request.ControllerID = 77;
    CHECK(ScInterruptAllocate(&request, &result) == OS_ENOTSUPPORTED);

    // AArch64 accepts GIC SPIs, classic and extended, owned by the named GIC.
    g_fixedLineRule = TestFixedLineGic;
    request.ControllerID = 78;
    g_failCopyOut = 1;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS);
    g_failCopyOut = 0;
    CHECK(id == 0xdead);
    // One of the two output pointers is bad. Neither answer may be written then, and
    // __ResolveLineSource checks that for the flags.
    g_failCopyAddress = &g_resolvedConform;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
    g_failCopyAddress = &id;
    CHECK(__ResolveLineSource(&identity, &id) == OS_EINVALPARAMS && id == 0xdead);
    g_failCopyAddress = NULL;
    // The same for the kernel function, which gets no missing pointer from the system call.
    CHECK(InterruptLineSourceResolve(&identity, &id, NULL) == OS_EINVALPARAMS && id == 0xdead);
    CHECK(__ResolveLineSource(&identity, &id) == OS_EOK && id == 77);
    identity.Line = 72;
    CHECK(__ResolveLineSource(&identity, &id) == OS_ENOTSUPPORTED);
    CHECK(ScInterruptAllocate(&request, &result) == OS_ENOTSUPPORTED);
    request.ControllerID = 77;
    request.Line.AcpiConform = 0;
    CHECK(ScInterruptAllocate(&request, &result) == OS_EINVALPARAMS);
    g_nativeTestActive = 1;
    g_identityClone = 1;
    g_testResolveIndex = 65;
    DeviceInterruptInitialize(&interrupt, &device);
    CHECK(DeviceInterruptSelectSource(&interrupt, 1) == OS_EOK);
    g_nativeWrongLine = 1;
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EINVALPARAMS);
    CHECK(interrupt.State == NULL);
    g_nativeWrongLine = 0;
    g_nativeWrongFlags = 1;
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EINVALPARAMS);
    CHECK(interrupt.State == NULL);
    g_nativeWrongFlags = 0;
    CHECK(DeviceInterruptAllocate(&interrupt, 1, 1, &count) == OS_EOK && count == 1);
    CHECK(DeviceInterruptSelectSource(&interrupt, 0) == OS_EBUSY);
    CHECK(DeviceInterruptSetHandler(&interrupt, 0, __CountHandler) == OS_EOK);
    CHECK(DeviceInterruptEnable(&interrupt) == OS_EOK);
    calls = g_handlerCalls;
    InterruptHandle(NULL, 65);
    CHECK(g_handlerCalls == calls + 1);
    CHECK(DeviceInterruptDestroy(&interrupt) == OS_EOK && interrupt.State == NULL);
    g_nativeTestActive = g_identityClone = 0;
    g_testResolveIndex = g_testIndex;
    __TestExtendedFixedLines();
    __TestGsivLines();
    g_fixedLineRule = TestFixedLineRefused;
    __CheckEmpty();
    puts("Native IRQs: refusal without fixed lines, x86 GSIV lines, explicit GIC identity, extended SPIs, GSIV identity, source selection, provider attachment and DDK lifecycle passed");
}
