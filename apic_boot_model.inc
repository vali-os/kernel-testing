// A model of the hardware that ApicInitialize sets up on the boot CPU: the
// local APIC registers, up to two I/O APICs and the IMCR ports. It is included
// after the production apicinit.c and apichelpers.c. Every access goes to
// stdout, in order, with the penalties, the mappings and the moment interrupts
// are turned on. apic_init_test.py compares the output with
// testing/apic_boot_access.txt.
//
// The file that includes the model gives __RecordIoApic, which records an I/O
// APIC as the MADT walk does, __ForgetIoApics, and the production interrupt table
// (__TableIncreasePenalty and __ResetTable). The log was recorded with the
// kernel sources of 2026-12-26, before the I/O APICs got records of their own.
// There the MADT walk created line controllers with 24 lines, and
// ApicInitialize went through the controller list. An array stood in for it.
// The log was replaced once, when the ID of the boot CPU, the EOIs before the I/O
// APICs are mapped and the penalties of the I/O APICs were corrected, and the
// machines from "an I/O APIC at GSI 24 with the 8259" on were added.

// The model of one I/O APIC. The registers appear at MAP_OFFSET above the
// physical address.
#define MAP_OFFSET 0x10000000ULL
#define MODEL_PINS 128

struct ModelIoApic {
    uintptr_t Physical;
    int       PinCount;
    int       Unmappable;
    uint64_t  Entries[MODEL_PINS];
};

static struct ModelIoApic g_models[2];
static int                g_modelCount;
static uint32_t           g_local[0x400 / 0x10];
// Set for a step that must stop the kernel. DebugPanic clears it.
static int                g_expectFatal;
// Set when ApicInitialize turns interrupts on. Every I/O APIC is set up then.
static int                g_interruptsOn;
// The CPU has an x2APIC. ApicInitialize then maps no registers.
static int                g_x2Apic;
// The answer to every penalty. With OS_EOK the penalty goes to the table.
static oserr_t            g_penaltyStatus;

static void __RecordIoApic(uuid_t id, int gsiBase, uintptr_t address);
static void __ForgetIoApics(void);
static void __ResetTable(void);

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

// Finds the I/O APIC that was mapped at the address the code uses.
static struct ModelIoApic*
__Model(
    _In_ uintptr_t base)
{
    for (int i = 0; i < g_modelCount; i++) {
        if (g_models[i].Physical + MAP_OFFSET == base && !g_models[i].Unmappable) {
            return &g_models[i];
        }
    }
    printf("access at 0x%llx, where no I/O APIC is mapped\n", (unsigned long long)base);
    exit(1);
}

uint32_t
ApicIoRead(
    _In_ uintptr_t base,
    _In_ uint32_t  reg)
{
    struct ModelIoApic* model = __Model(base);

    printf("ioapic%d read register %x\n", (int)(model - g_models), reg);
    CHECK(reg == 1);
    return ((uint32_t)(model->PinCount - 1) << 16) | 0x11;
}

uint64_t
ApicReadIoEntry(
    _In_ uintptr_t base,
    _In_ int       pin)
{
    struct ModelIoApic* model = __Model(base);

    CHECK(pin >= 0 && pin < model->PinCount);
    printf("ioapic%d read pin %d\n", (int)(model - g_models), pin);
    return model->Entries[pin];
}

void
ApicWriteIoEntry(
    _In_ uintptr_t base,
    _In_ int       pin,
    _In_ uint64_t  entry)
{
    struct ModelIoApic* model = __Model(base);

    CHECK(pin >= 0 && pin < model->PinCount);
    printf("ioapic%d write pin %d %llx\n", (int)(model - g_models), pin, (unsigned long long)entry);
    model->Entries[pin] = entry;
}

void
ApicClearIoEntryRemoteIrr(
    _In_ uintptr_t base,
    _In_ int       pin)
{
    struct ModelIoApic* model = __Model(base);

    CHECK(pin >= 0 && pin < model->PinCount);
    printf("ioapic%d clear remote IRR of pin %d\n", (int)(model - g_models), pin);
    model->Entries[pin] &= ~0x4000ULL;
}

uint32_t
ApicReadLocal(
    _In_ size_t reg)
{
    printf("local read %zx\n", reg);
    return g_local[reg / 0x10];
}

void
ApicWriteLocal(
    _In_ size_t   reg,
    _In_ uint32_t value)
{
    printf("local write %zx %x\n", reg, value);
    g_local[reg / 0x10] = value;
}

int
ApicIsX2Apic(void)
{
    return g_x2Apic;
}

int
ApicEnableX2Apic(void)
{
    return g_x2Apic;
}

oserr_t
WriteDirectIo(
    _In_ DeviceIoType_t type,
    _In_ uintptr_t      address,
    _In_ size_t         width,
    _In_ size_t         value)
{
    printf("port write %llx %zx\n", (unsigned long long)address, value);
    return OS_EOK;
}

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    uintptr_t physical = options->Pages[0];

    printf("map %llx\n", (unsigned long long)physical);
    for (int i = 0; i < g_modelCount; i++) {
        if (g_models[i].Physical == physical && g_models[i].Unmappable) {
            return OS_EOOM;
        }
    }
    *mappingOut = (physical & ~0xFFFULL) + MAP_OFFSET;
    return OS_EOK;
}

oserr_t
InterruptIncreasePenalty(
    _In_ int tableIndex)
{
    // The log has the line. A bare line given as the index is below the first one.
    CHECK(tableIndex >= INTERRUPT_PHYSICAL_BASE && tableIndex < INTERRUPT_PHYSICAL_END);
    printf("penalty %d\n", tableIndex - INTERRUPT_PHYSICAL_BASE);
    if (g_penaltyStatus != OS_EOK) {
        return g_penaltyStatus;
    }
    return __TableIncreasePenalty(tableIndex);
}

irqstate_t
InterruptEnable(void)
{
    printf("interrupts on\n");
    g_interruptsOn = 1;
    return 0;
}

MemorySpace_t*
GetCurrentMemorySpace(void)
{
    return NULL;
}

size_t
GetMemorySpacePageSize(void)
{
    return 0x1000;
}

oserr_t
AcpiTableFind(
    _In_  const char*               signature,
    _In_  uint32_t                  instance,
    _Out_ const ACPI_TABLE_HEADER** table)
{
    return OS_ENOENT;
}

int
AcpiAvailable(void)
{
    return 0;
}

int
AcpiGetPolarityMode(
    _In_ uint16_t flags,
    _In_ int      source)
{
    exit(1);
}

int
AcpiGetTriggerMode(
    _In_ uint16_t flags,
    _In_ int      source)
{
    exit(1);
}

oserr_t
MpInitialize(void)
{
    return OS_ENOENT;
}

oserr_t
MpGetLocalApicAddress(
    _Out_ uintptr_t* address)
{
    exit(1);
}

void
CpuReadModelRegister(
    _In_  uint32_t  reg,
    _Out_ uint64_t* value)
{
    CHECK(reg == CPU_MSR_LAPIC_BASE);
    *value = 0xfee00900;
}

uuid_t
ArchGetProcessorCoreId(void)
{
    return 0;
}

uuid_t
CpuCoreId(
    _In_ SystemCpuCore_t* core)
{
    return 0;
}

SystemMachine_t*
GetMachine(void)
{
    static SystemMachine_t machine;
    return &machine;
}

void
DebugPanic(
    _In_ int         scope,
    _In_ Context_t*  context,
    _In_ const char* message, ...)
{
    printf("FATAL %s\n", message);
    CHECK(g_expectFatal);
    g_expectFatal = 0;
}

// Starts a machine whose local APIC has the given version register. Every
// other register is 0.
static void
__StartMachine(
    _In_ const char* name,
    _In_ uint32_t    localVersion)
{
    printf("== %s\n", name);
    memset(g_models, 0, sizeof(g_models));
    memset(g_local, 0, sizeof(g_local));
    g_local[APIC_VERSION / 0x10] = localVersion;
    g_modelCount = 0;
    g_interruptsOn = 0;
    g_x2Apic = 0;
    g_penaltyStatus = OS_EOK;
    g_interruptMode = InterruptMode_PIC;
    __ForgetIoApics();
    __ResetTable();
}

// Adds an I/O APIC as firmware can leave it: a masked pin and an unmasked one,
// an SMI pin among the ISA lines and one above them, and two pins with the
// remote IRR set, one in edge mode and one in level mode. The first I/O APIC has
// the 8259 on pin 0.
static struct ModelIoApic*
__AddIoApic(
    _In_ uuid_t    id,
    _In_ int       gsiBase,
    _In_ uintptr_t address,
    _In_ int       pinCount)
{
    struct ModelIoApic* model = &g_models[g_modelCount++];

    model->Physical = address;
    model->PinCount = pinCount;
    for (int pin = 0; pin < pinCount; pin++) {
        model->Entries[pin] = APIC_MASKED;
    }
    if (g_modelCount == 1) {
        model->Entries[0] = APIC_EXTINT_ROUTE;
    }
    model->Entries[3] = 0x33;
    model->Entries[5] = APIC_SMI_ROUTE;
    model->Entries[9] = 0x4000 | 0x39;
    model->Entries[10] = APIC_LEVEL_TRIGGER | 0x4000 | 0x3a;
    model->Entries[20] = APIC_SMI_ROUTE;
    __RecordIoApic(id, gsiBase, address);
    return model;
}

// The machines of the log. checkMachine runs after each one, with the number of
// recorded I/O APICs and the pin count of each one that could be mapped.
static void
__RunMachines(
    _In_ void (*checkMachine)(int recorded, int firstPins, int secondPins))
{
    // No I/O APIC: the PIC takes the lines. The firmware left vector 0x31 in
    // service, so one EOI is sent while the local APIC is prepared.
    __StartMachine("no I/O APIC", 0x50014);
    g_local[0x110 / 0x10] = 1U << 17;
    CHECK(ApicInitialize() == OS_EOK);
    checkMachine(0, 0, 0);

    __StartMachine("one I/O APIC with 24 pins", 0x50014);
    __AddIoApic(2, 0, 0xfec00000, 24);
    CHECK(ApicInitialize() == OS_EOK);
    checkMachine(1, 24, 0);

    // The second one has more pins than the 24 of a PC, and its registers do
    // not start at a page. The boot CPU has APIC ID 5, so its logical destination
    // is bit 6 and bit 0. A reserved bit below the ID is set and must not count.
    // Without one, 5 << 24 and 5 leave the same remainder in the division by 7 that
    // ApicComputeLogicalDestination makes, and a missing shift would not show.
    __StartMachine("two I/O APICs, 24 and 120 pins", 0x50014);
    g_local[APIC_PROCESSOR_ID / 0x10] = (5U << 24) | 1U;
    __AddIoApic(2, 0, 0xfec00000, 24);
    __AddIoApic(7, 24, 0xfec01100, 120);
    CHECK(ApicInitialize() == OS_EOK);
    checkMachine(2, 24, 120);

    __StartMachine("two I/O APICs, the first can't be mapped", 0x50014);
    __AddIoApic(2, 0, 0xfec00000, 24)->Unmappable = 1;
    __AddIoApic(7, 24, 0xfec01100, 24);
    CHECK(ApicInitialize() == OS_EOK);
    checkMachine(2, 0, 24);

    // A local APIC before version 0x10. The EOI must reach the pin at the I/O
    // APIC that has the GSI. The firmware left vectors 0x31 and 0x45 in service.
    // Their EOIs come before an I/O APIC is mapped and must not look for one.
    __StartMachine("two I/O APICs and an old local APIC", 0x50001);
    g_local[0x110 / 0x10] = 1U << 17;
    g_local[0x120 / 0x10] = 1U << 5;
    __AddIoApic(2, 0, 0xfec00000, 24);
    __AddIoApic(7, 24, 0xfec01100, 24);
    CHECK(ApicInitialize() == OS_EOK);
    checkMachine(2, 24, 24);

    // The 8259 is on pin 0, which is line 24. Line 29 has an SMI, but it is no
    // ISA line, so only line 24 gets a penalty.
    __StartMachine("an I/O APIC at GSI 24 with the 8259", 0x50014);
    __AddIoApic(7, 24, 0xfec01100, 24);
    CHECK(ApicInitialize() == OS_EOK);
    checkMachine(1, 0, 24);

    // In x2APIC mode the register holds the whole ID, and the logical destination
    // is not written.
    __StartMachine("x2APIC and one I/O APIC", 0x50014);
    g_x2Apic = 1;
    g_local[APIC_PROCESSOR_ID / 0x10] = 0x12345;
    __AddIoApic(2, 0, 0xfec00000, 24);
    CHECK(ApicInitialize() == OS_EOK);
    checkMachine(1, 24, 0);
}
