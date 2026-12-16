// Runs the production interrupt core and the Broadcom L2 backend
// (kernel/arch/aarch64/rpi/brcm-l2.c and brcm-l2-firmware.c) against a register
// model of the L2 controllers. test_brcm_l2.py builds it and passes a device
// tree and the controllers the tree must start.
//
// Usage: brcm-l2-test <dtb> <mode> <warnings> [controller ...]
//   mode      "tree" starts the controllers and runs every flow check on the
//             started ones. "failures" also makes each step of the start fail
//             once and checks that nothing is left behind.
//   warnings  number of warning lines the start must log (refused nodes).
//   controller phandle:address:parent:trigger:layout:flow:outcome, in tree
//             order. trigger is the parent trigger (edge or level), layout and
//             flow are edge or level. outcome is start (the controller starts),
//             stuck (its mask status does not read back, so it is refused) or
//             full (refused because every slot is in use, never mapped).
// A controller that is not listed must never be mapped.
#include <os/types/interrupt_group.h>
#include <os/types/interrupt_controller.h>
#include <arch/platform.h>
#undef MAX_SUPPORTED_INTERRUPTS
#undef INTERRUPT_MESSAGE_BASE
#undef INTERRUPT_CASCADE_BASE
#undef INTERRUPT_CASCADE_SLOT_COUNT
// The table of Raspberry Pi builds (kernel/include/arch/aarch64/arch.h).
#define INTERRUPT_MESSAGE_BASE       1024
#define INTERRUPT_CASCADE_BASE       1056
#define INTERRUPT_CASCADE_SLOT_COUNT 224
#define MAX_SUPPORTED_INTERRUPTS     1280
#define main InterruptRegressionMain
#define INTERRUPT_MIP_HOST_TEST
#include "../interrupt_registration_test.c"
#undef main
#define __VALI_AARCH64_PRIVATE_H__
#define __VALI_AARCH64_DEVICE_H__
#include <ddk/io.h>
#undef mb
#define mb() atomic_thread_fence(memory_order_seq_cst)
uintptr_t Arm64MapDevice(uint64_t physical, uint64_t length);
// test_brcm_l2.py swaps in mutated copies of brcm-l2.c.
#ifndef BRCM_L2_SOURCE
#define BRCM_L2_SOURCE "../../kernel/arch/aarch64/rpi/brcm-l2.c"
#endif
#include BRCM_L2_SOURCE

#define __MODEL_MAX_CONTROLLERS 16
#define __MODEL_MAX_EVENTS      512
// Lines the flow checks reserve on every started controller.
#define __TEST_LINES            3

enum __ModelEventKind {
    ModelRead,
    ModelWrite,
    // The handler of a child line ran. Offset holds the line.
    ModelRun
};

struct __ModelEvent {
    enum __ModelEventKind Kind;
    uint32_t              Offset;
    uint32_t              Value;
};

enum __ModelOutcome {
    ModelStart,
    ModelStuck,
    ModelFull
};

// One L2 controller of the model. Status and Mask are the hardware state.
// A level layout keeps a status bit set until the device is silenced, which
// the child handler models. An edge layout keeps it until the clear register
// is written.
struct __ModelController {
    uint32_t               Phandle;
    uint64_t               Address;
    uint32_t               Parent;
    unsigned int           ParentFlags;
    enum Arm64BrcmL2Layout Layout;
    enum Arm64BrcmL2Flow   Flow;
    enum __ModelOutcome    Outcome;
    uint32_t               FirstSlot;
    int                    Mapped;
    int                    FailMap;
    uint32_t               Registers[8];
    uint32_t               Status;
    uint32_t               Mask;
    uint32_t               FirmwareMask;
    struct __ModelEvent    Events[__MODEL_MAX_EVENTS];
    unsigned int           EventCount;
};

// A reserved child line and what its handler does.
struct __TestChild {
    struct __ModelController*  Model;
    struct __BrcmL2Controller* Backend;
    uint32_t                   Line;
    uuid_t                     Id;
    // Models a disable from another CPU that reaches the backend while this
    // handler runs.
    int                        DisableDuringRun;
};

static struct __ModelController g_models[__MODEL_MAX_CONTROLLERS];
static unsigned int             g_modelCount;
static struct __TestChild       g_children[__TEST_LINES];
static const uint32_t           g_testLines[__TEST_LINES] = { 0, 5, 31 };

void
SpinlockConstruct(
    _In_ Spinlock_t* lock)
{
    memset(lock, 0, sizeof(*lock));
}

static void
__ModelRecord(
    _In_ struct __ModelController* model,
    _In_ enum __ModelEventKind     kind,
    _In_ uint32_t                  offset,
    _In_ uint32_t                  value)
{
    CHECK(model->EventCount < __MODEL_MAX_EVENTS);
    model->Events[model->EventCount++] = (struct __ModelEvent) { kind, offset, value };
}

static struct __ModelController*
__ModelFromPointer(
    _In_ const volatile void* pointer,
    _Out_ uint32_t*           offsetOut)
{
    unsigned int i;

    for (i = 0; i < g_modelCount; i++) {
        uintptr_t base = (uintptr_t)g_models[i].Registers;
        if ((uintptr_t)pointer >= base && (uintptr_t)pointer < base + sizeof(g_models[i].Registers)) {
            *offsetOut = (uint32_t)((uintptr_t)pointer - base);
            return &g_models[i];
        }
    }
    CHECK(0);
    return NULL;
}

static uint32_t
__ModelMaskStatusOffset(
    _In_ const struct __ModelController* model)
{
    return model->Layout == Arm64BrcmL2LayoutEdge ? 0x0c : 0x04;
}

uintptr_t
Arm64MapDevice(uint64_t physical, uint64_t length)
{
    unsigned int i;

    for (i = 0; i < g_modelCount; i++) {
        struct __ModelController* model = &g_models[i];
        if (model->Address != physical) {
            continue;
        }

        // A controller refused for want of slots is never touched.
        CHECK(model->Outcome != ModelFull);
        CHECK(length == (model->Layout == Arm64BrcmL2LayoutEdge ? 0x18 : 0x10));
        model->Mapped++;
        if (model->FailMap) {
            return 0;
        }

        // The core resolves the parent through the architecture, which the
        // registration test models with g_testResolveIndex.
        g_testResolveIndex = model->Parent;
        return (uintptr_t)model->Registers;
    }
    printf("unexpected mapping of 0x%llx\n", (unsigned long long)physical);
    CHECK(0);
    return 0;
}

void
ReadVolatileMemory(const volatile void* pointer, volatile void* data, size_t length)
{
    struct __ModelController* model;
    uint32_t                  offset;
    uint32_t                  value;

    CHECK(length == 4);
    model = __ModelFromPointer(pointer, &offset);
    if (offset == 0x00) {
        value = model->Status;
    } else if (offset == __ModelMaskStatusOffset(model)) {
        value = model->Mask;
    } else {
        printf("read of offset 0x%x\n", offset);
        CHECK(0);
        value = 0;
    }
    __ModelRecord(model, ModelRead, offset, value);
    *(volatile uint32_t*)data = value;
}

void
WriteVolatileMemory(volatile void* pointer, void* data, size_t length)
{
    struct __ModelController* model;
    uint32_t                  offset;
    uint32_t                  value = *(uint32_t*)data;

    CHECK(length == 4);
    model = __ModelFromPointer(pointer, &offset);
    __ModelRecord(model, ModelWrite, offset, value);
    if (model->Layout == Arm64BrcmL2LayoutEdge && offset == 0x08) {
        model->Status &= ~value;
    } else if ((model->Layout == Arm64BrcmL2LayoutEdge && offset == 0x10) ||
               (model->Layout == Arm64BrcmL2LayoutLevel && offset == 0x08)) {
        // A stuck controller never masks line 0.
        model->Mask |= model->Outcome == ModelStuck ? value & ~1U : value;
    } else if ((model->Layout == Arm64BrcmL2LayoutEdge && offset == 0x14) ||
               (model->Layout == Arm64BrcmL2LayoutLevel && offset == 0x0c)) {
        model->Mask &= ~value;
    } else {
        // The backend never writes status, mask status or the set register.
        printf("write of 0x%x to offset 0x%x\n", value, offset);
        CHECK(0);
    }
}

// Mask set, clear and mask clear offsets of a model's layout. Clear is 0
// for the level layout, which has none.
static uint32_t __MaskSet(const struct __ModelController* m) { return m->Layout == Arm64BrcmL2LayoutEdge ? 0x10 : 0x08; }
static uint32_t __MaskClear(const struct __ModelController* m) { return m->Layout == Arm64BrcmL2LayoutEdge ? 0x14 : 0x0c; }
static uint32_t __Clear(const struct __ModelController* m) { return m->Layout == Arm64BrcmL2LayoutEdge ? 0x08 : 0; }

// Expected event lists are built here and compared with the model's.
struct __Expected {
    struct __ModelEvent Events[__MODEL_MAX_EVENTS];
    unsigned int        Count;
};

static void
__Expect(struct __Expected* expected, enum __ModelEventKind kind, uint32_t offset, uint32_t value)
{
    CHECK(expected->Count < __MODEL_MAX_EVENTS);
    expected->Events[expected->Count++] = (struct __ModelEvent) { kind, offset, value };
}

static void
__CheckEvents(struct __ModelController* model, const struct __Expected* expected)
{
    unsigned int i;

    if (model->EventCount != expected->Count) {
        printf("controller 0x%llx: %u events, expected %u\n",
               (unsigned long long)model->Address, model->EventCount, expected->Count);
    }
    for (i = 0; i < model->EventCount && i < expected->Count; i++) {
        if (memcmp(&model->Events[i], &expected->Events[i], sizeof(struct __ModelEvent))) {
            printf("controller 0x%llx event %u: kind %u offset 0x%x value 0x%x, expected %u 0x%x 0x%x\n",
                   (unsigned long long)model->Address, i, model->Events[i].Kind, model->Events[i].Offset,
                   model->Events[i].Value, expected->Events[i].Kind, expected->Events[i].Offset,
                   expected->Events[i].Value);
        }
        CHECK(!memcmp(&model->Events[i], &expected->Events[i], sizeof(struct __ModelEvent)));
    }
    CHECK(model->EventCount == expected->Count);
    model->EventCount = 0;
}

// The writes around the handlers of one line, for the model's flow.
static void
__ExpectLine(struct __Expected* expected, const struct __ModelController* model, uint32_t line, int unmask)
{
    uint32_t bit = 1U << line;

    if (model->Flow == Arm64BrcmL2FlowEdge) {
        __Expect(expected, ModelWrite, __Clear(model), bit);
        __Expect(expected, ModelRun, line, 0);
        return;
    }
    __Expect(expected, ModelWrite, __MaskSet(model), bit);
    if (model->Layout == Arm64BrcmL2LayoutEdge) {
        __Expect(expected, ModelWrite, __Clear(model), bit);
    }
    __Expect(expected, ModelRun, line, 0);
    if (unmask) {
        __Expect(expected, ModelWrite, __MaskClear(model), bit);
    }
}

static irqstatus_t
__Child(InterruptFunctionTable_t* functions, void* context)
{
    struct __TestChild* child = context;

    (void)functions;
    CHECK(g_active && atomic_load(&g_interruptReaders) == 2);
    CHECK(g_spinlocksHeld == 0);
    __ModelRecord(child->Model, ModelRun, child->Line, 0);
    g_handlerCalls++;

    // A level layout keeps the line pending until the device is silenced.
    if (child->Model->Layout == Arm64BrcmL2LayoutLevel) {
        child->Model->Status &= ~(1U << child->Line);
    }

    if (child->DisableDuringRun) {
        child->DisableDuringRun = 0;
        CHECK(g_brcmL2Operations.SetEnabled(child->Backend, (int)child->Line, 0) == OS_EOK);
    }
    return IRQSTATUS_HANDLED;
}

static void
__Dispatch(struct __ModelController* model, uint32_t incoming)
{
    unsigned int acks = g_ackCalls;

    model->Status |= incoming;
    InterruptHandle(NULL, (int)model->Parent);
    CHECK(g_ackCalls == acks + 1);
    CHECK(!g_active && atomic_load(&g_interruptReaders) == 0 && g_spinlocksHeld == 0);
}

// The two reads every parent interrupt starts with.
static void
__ExpectSnapshot(struct __Expected* expected, const struct __ModelController* model, uint32_t mask)
{
    __Expect(expected, ModelRead, 0x00, model->Status);
    __Expect(expected, ModelRead, __ModelMaskStatusOffset(model), mask);
}

// Removes every cascade controller with its parent interrupt, so a test can
// start the controllers again.
static void
__ResetControllers(void)
{
    SystemInterruptController_t* controller = GetMachine()->InterruptController;
    SystemInterruptController_t* next;
    struct __BrcmL2Controller*   backend;

    while (controller != NULL) {
        next = controller->Link;
        CHECK(controller->Type == SystemInterruptControllerCascade);
        backend = controller->Cascade.Context;
        if (backend != NULL) {
            CHECK(InterruptSetEnabled(backend->ParentId, 0) == OS_EOK);
            CHECK(InterruptUnregister(backend->ParentId) == OS_EOK);
            kfree(backend);
        }
        kfree(controller);
        controller = next;
    }
    GetMachine()->InterruptController = NULL;
}

static void
__ResetModels(void)
{
    unsigned int i;

    for (i = 0; i < g_modelCount; i++) {
        struct __ModelController* model = &g_models[i];
        model->Mapped = 0;
        model->EventCount = 0;
        model->Mask = (uint32_t)model->Address;
        model->FirmwareMask = model->Mask;
        model->Status = 0x80000001U;
    }
}

static unsigned int
__StartedCount(void)
{
    unsigned int count = 0;
    unsigned int i;

    for (i = 0; i < g_modelCount; i++) {
        count += g_models[i].Outcome == ModelStart;
    }
    return count;
}

// Starts the controllers and checks the probe of each one, its parent, its
// cascade controller and the log lines.
static void
__TestStart(
    _In_ const DeviceTree_t* tree,
    _In_ uint32_t            gicId,
    _In_ unsigned int        warnings)
{
    struct __Expected            expected;
    SystemInterruptController_t* cascade;
    SystemInterrupt_t*           parent;
    char                         line[256] = "BRCM L2";
    uint32_t                     slot = INTERRUPT_CASCADE_BASE;
    unsigned int                 i;

    __ResetModels();
    for (i = 0; i < g_modelCount; i++) {
        struct __ModelController* model = &g_models[i];
        if (model->Outcome != ModelStart) {
            continue;
        }
        model->FirstSlot = slot;
        slot += 32;
        snprintf(line, sizeof(line),
                 "started, phandle %u, address 0x%llx, parent interrupt %u (%s), layout %s, flow %s, "
                 "first slot %u, mask status at start 0x%08x",
                 model->Phandle, (unsigned long long)model->Address, model->Parent,
                 (model->ParentFlags & INTERRUPT_ACPICONFORM_TRIGGERMODE) ? "level high" : "rising edge",
                 model->Layout == Arm64BrcmL2LayoutEdge ? "edge" : "level",
                 model->Flow == Arm64BrcmL2FlowEdge ? "edge" : "level",
                 model->FirstSlot, model->FirmwareMask);
    }

    // One line per controller: the start line of the last started one must
    // appear once, and only refused nodes may warn.
    __CaptureDiagnostics(line, OSSYSLOGLEVEL_DEBUG);
    Arm64BrcmL2Initialize(tree, gicId, 1020);
    g_captureDiagnostics = 0;
    CHECK(g_matchingDiagnostics == (__StartedCount() ? 1U : 0U));
    CHECK(g_problemDiagnostics == warnings);
    CHECK(g_allDiagnostics == warnings + __StartedCount());

    for (i = 0; i < g_modelCount; i++) {
        struct __ModelController* model = &g_models[i];
        if (model->Outcome == ModelFull) {
            CHECK(model->Mapped == 0 && model->EventCount == 0);
            continue;
        }

        // Read the mask the firmware left, mask every line, clear every
        // pending bit when the layout has a clear register, read back.
        CHECK(model->Mapped == 1);
        expected.Count = 0;
        __Expect(&expected, ModelRead, __ModelMaskStatusOffset(model), model->FirmwareMask);
        __Expect(&expected, ModelWrite, __MaskSet(model), UINT32_MAX);
        if (model->Layout == Arm64BrcmL2LayoutEdge) {
            __Expect(&expected, ModelWrite, __Clear(model), UINT32_MAX);
        }
        __Expect(&expected, ModelRead, __ModelMaskStatusOffset(model),
                 model->Outcome == ModelStuck ? 0xfffffffeU : UINT32_MAX);
        __CheckEvents(model, &expected);
        CHECK(model->Status == (model->Layout == Arm64BrcmL2LayoutEdge ? 0U : 0x80000001U));

        parent = atomic_load(&__TableEntry(model->Parent)->Descriptor);
        if (model->Outcome == ModelStuck) {
            CHECK(parent == NULL);
            continue;
        }

        CHECK(parent != NULL && parent->Link == NULL && atomic_load(&parent->Enabled));
        CHECK(parent->Flags == (INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE));
        CHECK(parent->Routing.AcpiConform == model->ParentFlags);
        cascade = GetInterruptControllerByLine((int)model->FirstSlot);
        CHECK(cascade != NULL && cascade->Type == SystemInterruptControllerCascade);
        CHECK(cascade->Id == model->Phandle);
        CHECK(cascade->Cascade.InterruptLineBase == (int)model->FirstSlot);
        CHECK(cascade->Cascade.NumberOfInterruptLines == 32);
        CHECK(GetInterruptControllerByLine((int)model->FirstSlot + 31) == cascade);
        CHECK(((struct __BrcmL2Controller*)cascade->Cascade.Context)->ParentId == parent->Id);
    }

    // The slots of refused controllers go to the next one, so the started
    // ones fill the slots from INTERRUPT_CASCADE_BASE without a gap.
    CHECK(GetInterruptControllerByLine((int)slot) == NULL);
}

static void
__ReserveChildren(struct __ModelController* model, struct __BrcmL2Controller* backend)
{
    InterruptResourceTable_t resources = { .Handler = __Child };
    struct __Expected        expected;
    InterruptDescriptor_t    descriptor;
    SystemInterrupt_t*       entry;
    uuid_t                   tableIndex;
    int                      systemLine;
    unsigned int             i;

    // A line past the controller and an unknown controller are refused.
    CHECK(InterruptLineSourceValidate(model->Phandle, 32, &systemLine) == OS_EINVALPARAMS);
    CHECK(g_brcmL2Operations.Resolve(backend, 32, &tableIndex) == OS_EINVALPARAMS);
    CHECK(g_brcmL2Operations.SetEnabled(backend, -1, 1) == OS_EINVALPARAMS);
    CHECK(g_brcmL2Operations.Release(backend, 32) == OS_EINVALPARAMS);
    CHECK(model->EventCount == 0);

    for (i = 0; i < __TEST_LINES; i++) {
        struct __TestChild* child = &g_children[i];

        *child = (struct __TestChild) { .Model = model, .Backend = backend, .Line = g_testLines[i] };
        CHECK(InterruptLineSourceValidate(model->Phandle, (int)child->Line, &systemLine) == OS_EOK);
        CHECK(systemLine == (int)(model->FirstSlot + child->Line));

        memset(&descriptor, 0, sizeof(descriptor));
        descriptor.Line = systemLine;
        descriptor.Pin = INTERRUPT_NONE;
        descriptor.Vectors[0] = INTERRUPT_NONE;
        CHECK(InterruptReserve(&descriptor, INTERRUPT_KERNEL, &child->Id) == OS_EOK);
        CHECK(LOWORD(child->Id) == model->FirstSlot + child->Line);
        entry = InterruptGet(child->Id);
        CHECK(entry != NULL);
        entry->Context = child;
        InterruptPut(entry);
        CHECK(InterruptBind(child->Id, &resources) == OS_EOK);
        CHECK(model->EventCount == 0);

        // Enabling unmasks the one line, nothing else.
        CHECK(InterruptSetEnabled(child->Id, 1) == OS_EOK);
        expected.Count = 0;
        __Expect(&expected, ModelWrite, __MaskClear(model), 1U << child->Line);
        __CheckEvents(model, &expected);
    }
    CHECK(model->Mask == ~((1U << 0) | (1U << 5) | (1U << 31)));
}

static void
__TestFlows(struct __ModelController* model)
{
    SystemInterruptController_t* cascade = GetInterruptControllerByLine((int)model->FirstSlot);
    struct __BrcmL2Controller*   backend = cascade->Cascade.Context;
    struct __Expected            expected;
    uint32_t                     enabledMask;
    unsigned int                 calls;
    unsigned int                 i;

    model->Status = 0;
    model->EventCount = 0;
    __ReserveChildren(model, backend);
    enabledMask = model->Mask;

    // One pending line.
    expected.Count = 0;
    model->Status = 1U << 5;
    __ExpectSnapshot(&expected, model, enabledMask);
    __ExpectLine(&expected, model, 5, 1);
    __Dispatch(model, 0);
    __CheckEvents(model, &expected);
    CHECK(model->Status == 0 && model->Mask == enabledMask);

    // Several pending lines, lowest first and each once. Line 7 is masked
    // (no owner): it stays pending and is never written.
    expected.Count = 0;
    model->Status = (1U << 0) | (1U << 5) | (1U << 7) | (1U << 31);
    __ExpectSnapshot(&expected, model, enabledMask);
    __ExpectLine(&expected, model, 0, 1);
    __ExpectLine(&expected, model, 5, 1);
    __ExpectLine(&expected, model, 31, 1);
    calls = g_handlerCalls;
    __Dispatch(model, 0);
    __CheckEvents(model, &expected);
    CHECK(g_handlerCalls == calls + 3);
    CHECK(model->Status == (1U << 7) && model->Mask == enabledMask);
    model->Status = 0;

    // A disable from another CPU while the handler of line 5 runs. The level
    // flow must not unmask the line afterwards.
    expected.Count = 0;
    model->Status = 1U << 5;
    g_children[1].DisableDuringRun = 1;
    __ExpectSnapshot(&expected, model, enabledMask);
    __ExpectLine(&expected, model, 5, 0);
    __Expect(&expected, ModelWrite, __MaskSet(model), 1U << 5);
    __Dispatch(model, 0);
    __CheckEvents(model, &expected);
    CHECK(model->Mask == (enabledMask | (1U << 5)));

    // The other CPU enables it again.
    CHECK(g_brcmL2Operations.SetEnabled(backend, 5, 1) == OS_EOK);
    expected.Count = 0;
    __Expect(&expected, ModelWrite, __MaskClear(model), 1U << 5);
    __CheckEvents(model, &expected);

    // Disable and enable through the interrupt core. A request that arrives
    // while the line is disabled stays pending and runs after the enable.
    CHECK(InterruptSetEnabled(g_children[1].Id, 0) == OS_EOK);
    expected.Count = 0;
    __Expect(&expected, ModelWrite, __MaskSet(model), 1U << 5);
    __CheckEvents(model, &expected);
    __CaptureDiagnostics("found no pending line", OSSYSLOGLEVEL_WARNING);
    expected.Count = 0;
    model->Status = 1U << 5;
    __ExpectSnapshot(&expected, model, enabledMask | (1U << 5));
    __Dispatch(model, 0);
    __CheckEvents(model, &expected);
    CHECK(g_matchingDiagnostics == 1 && g_allDiagnostics == 1);
    CHECK(model->Status == (1U << 5));
    CHECK(InterruptSetEnabled(g_children[1].Id, 1) == OS_EOK);
    expected.Count = 0;
    __Expect(&expected, ModelWrite, __MaskClear(model), 1U << 5);
    __ExpectSnapshot(&expected, model, enabledMask);
    __ExpectLine(&expected, model, 5, 1);
    __Dispatch(model, 0);
    __CheckEvents(model, &expected);
    CHECK(model->Status == 0 && model->Mask == enabledMask);

    // A parent interrupt with nothing pending is logged up to the limit. One
    // was logged above. The line at the limit says that later ones are not
    // logged, and after it nothing more is logged.
    __CaptureDiagnostics("found no pending line", OSSYSLOGLEVEL_WARNING);
    for (i = 0; i < __BRCM_L2_EMPTY_LOG_LIMIT - 2; i++) {
        __Dispatch(model, 0);
    }
    CHECK(g_matchingDiagnostics == __BRCM_L2_EMPTY_LOG_LIMIT - 2 && g_allDiagnostics == g_matchingDiagnostics);
    __CaptureDiagnostics("later ones are not logged", OSSYSLOGLEVEL_WARNING);
    for (i = 0; i < 15; i++) {
        __Dispatch(model, 0);
    }
    CHECK(g_matchingDiagnostics == 1 && g_allDiagnostics == 1);
    g_captureDiagnostics = 0;
    CHECK(atomic_load(&backend->EmptyInterrupts) == __BRCM_L2_EMPTY_LOG_LIMIT - 1 + 15);
    model->EventCount = 0;

    // Removing a handler masks its line. Release writes nothing.
    expected.Count = 0;
    for (i = 0; i < __TEST_LINES; i++) {
        CHECK(InterruptUnregister(g_children[i].Id) == OS_EOK);
        __Expect(&expected, ModelWrite, __MaskSet(model), 1U << g_testLines[i]);
    }
    __CheckEvents(model, &expected);
    CHECK(model->Mask == UINT32_MAX && backend->EnabledLines == 0);
}

// Makes each step of the start fail once. A failed start leaves no parent
// reservation, no cascade controller and no allocation behind.
static void
__TestFailures(
    _In_ const DeviceTree_t* tree,
    _In_ uint32_t            gicId,
    _In_ unsigned int        warnings)
{
    struct __ModelController* model = &g_models[0];
    InterruptDescriptor_t     occupied = { .Pin = INTERRUPT_NONE };
    unsigned int              baseline = g_liveDescriptors;
    unsigned int              failure;
    uuid_t                    occupiedId;

    // Fail each allocation of the start in turn, until the start makes no
    // more allocations and succeeds. It makes at least three: the
    // controller, the parent reservation and the cascade controller.
    CHECK(g_modelCount == 1 && model->Outcome == ModelStart && warnings == 0);
    for (failure = 1;; failure++) {
        __ResetModels();
        g_allocationCalls = 0;
        g_failAllocationCall = failure;
        Arm64BrcmL2Initialize(tree, gicId, 1020);
        g_failAllocationCall = 0;
        if (GetMachine()->InterruptController != NULL) {
            CHECK(failure > 3);
            __ResetControllers();
            CHECK(g_liveDescriptors == baseline);
            break;
        }
        CHECK(atomic_load(&__TableEntry(model->Parent)->Descriptor) == NULL);
        CHECK(g_liveDescriptors == baseline);
    }

    __ResetModels();
    model->FailMap = 1;
    Arm64BrcmL2Initialize(tree, gicId, 1020);
    model->FailMap = 0;
    CHECK(model->Mapped == 1 && model->EventCount == 0);
    CHECK(GetMachine()->InterruptController == NULL && g_liveDescriptors == baseline);

    // The parent must be exclusive. A failed reservation leaves the owner.
    occupied.Line = (int)model->Parent;
    g_testResolveIndex = model->Parent;
    CHECK(InterruptReserve(&occupied, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE, &occupiedId) == OS_EOK);
    __ResetModels();
    Arm64BrcmL2Initialize(tree, gicId, 1020);
    CHECK(atomic_load(&__TableEntry(model->Parent)->Descriptor)->Id == occupiedId);
    CHECK(GetMachine()->InterruptController == NULL);
    CHECK(InterruptUnregister(occupiedId) == OS_EOK);
    CHECK(g_liveDescriptors == baseline);

    __ResetModels();
    g_failEnableCall = g_enableCalls + 1;
    Arm64BrcmL2Initialize(tree, gicId, 1020);
    g_failEnableCall = 0;
    CHECK(GetMachine()->InterruptController == NULL);
    CHECK(atomic_load(&__TableEntry(model->Parent)->Descriptor) == NULL);
    CHECK(g_liveDescriptors == baseline);

    // Another cascade controller has the phandle already. The parent is
    // disabled and removed again.
    CHECK(CreateInterruptCascadeController(model->Phandle, 1200, 4, &g_brcmL2Operations, NULL) == OS_EOK);
    __ResetModels();
    Arm64BrcmL2Initialize(tree, gicId, 1020);
    CHECK(atomic_load(&__TableEntry(model->Parent)->Descriptor) == NULL);
    CHECK(GetMachine()->InterruptController->Link == NULL);
    __ResetControllers();
    CHECK(g_liveDescriptors == baseline);
}

static void
__ParseController(char* text)
{
    struct __ModelController* model;
    char*                     fields[7];
    unsigned int              count;

    CHECK(g_modelCount < __MODEL_MAX_CONTROLLERS);
    model = &g_models[g_modelCount++];
    memset(model, 0, sizeof(*model));
    fields[0] = strtok(text, ":");
    for (count = 1; count < 7; count++) {
        fields[count] = strtok(NULL, ":");
    }
    for (count = 0; count < 7; count++) {
        CHECK(fields[count] != NULL);
    }
    model->Phandle = (uint32_t)strtoul(fields[0], NULL, 0);
    model->Address = strtoull(fields[1], NULL, 0);
    model->Parent = (uint32_t)strtoul(fields[2], NULL, 0);
    model->ParentFlags = INTERRUPT_ACPICONFORM_PRESENT |
        (!strcmp(fields[3], "level") ? INTERRUPT_ACPICONFORM_TRIGGERMODE : 0);
    model->Layout = !strcmp(fields[4], "edge") ? Arm64BrcmL2LayoutEdge : Arm64BrcmL2LayoutLevel;
    model->Flow = !strcmp(fields[5], "edge") ? Arm64BrcmL2FlowEdge : Arm64BrcmL2FlowLevel;
    if (!strcmp(fields[6], "start")) {
        model->Outcome = ModelStart;
    } else if (!strcmp(fields[6], "stuck")) {
        model->Outcome = ModelStuck;
    } else {
        CHECK(!strcmp(fields[6], "full"));
        model->Outcome = ModelFull;
    }
}

int
main(int argc, char** argv)
{
    static unsigned char    blob[262144];
    const DeviceTreeNode_t* node;
    const DeviceTreeNode_t* gic = NULL;
    DeviceTree_t*           tree;
    FILE*                   file;
    size_t                  size;
    unsigned int            baseline;
    unsigned int            warnings;
    int                     i;

    CHECK(argc >= 4);
    file = fopen(argv[1], "rb");
    CHECK(file);
    size = fread(blob, 1, sizeof(blob), file);
    CHECK(size < sizeof(blob));
    fclose(file);
    CHECK(DeviceTreeCreate(blob, (uint32_t)size, &tree) == OS_EOK);
    for (node = tree->Nodes; node; node = node->NextNode) {
        if (DeviceTreeIsCompatible(node, "arm,gic-400")) {
            gic = node;
        }
    }
    CHECK(gic);
    warnings = (unsigned int)atoi(argv[3]);
    for (i = 4; i < argc; i++) {
        __ParseController(argv[i]);
    }

    baseline = g_liveDescriptors;
    if (!strcmp(argv[2], "failures")) {
        __TestFailures(tree, gic->Phandle, warnings);
    } else {
        CHECK(!strcmp(argv[2], "tree"));
    }

    __TestStart(tree, gic->Phandle, warnings);
    for (i = 0; i < (int)g_modelCount; i++) {
        if (g_models[i].Outcome == ModelStart) {
            __TestFlows(&g_models[i]);
        }
    }
    __ResetControllers();
    CHECK(g_liveDescriptors == baseline);
    DeviceTreeDestroy(tree);
    CHECK(g_liveDescriptors == 0);
    printf("BRCM L2 checks passed: %s, %u controllers started\n", argv[1], __StartedCount());
    return 0;
}
