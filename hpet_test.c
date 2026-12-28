/* Run the production HPET driver (kernel/firmware/acpi/hpet/hpet.c and
 * comparators.c) on a register block in memory.
 *
 * No QEMU boot reaches the comparator code, as the RTC and the PIT are not used
 * when an HPET is present. This test is its only check.
 *
 * A read gives the last value that was written, with two exceptions that the driver
 * depends on. A 1 written to the status register clears that bit, and the bits that say
 * what a comparator supports can't be changed. The main counter does not count. */
#define LIBC_KERNEL
#ifndef HPET_SOURCE
#define HPET_SOURCE "../kernel/firmware/acpi/hpet/hpet.c"
#endif
#ifndef COMPARATORS_SOURCE
#define COMPARATORS_SOURCE "../kernel/firmware/acpi/hpet/comparators.c"
#endif
#include HPET_SOURCE
#include <hpet.h>
#include COMPARATORS_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The physical address of the HPET, and a period of 100 ns (10 MHz).
#define TEST_HPET_ADDRESS 0xFED00000U
#define TEST_PERIOD       100000000U
#define TEST_MINIMUM_TICK 128

// The main counter before a comparator starts, and the ticks of 1000 Hz.
#define TEST_COUNTER 500
#define TEST_DELTA   10000

// What firmware leaves in the configuration of a comparator: enabled, level
// triggered, and able to fire periodically.
#define TEST_CONFIG (HPET_TIMER_CONFIG_IRQENABLED | HPET_TIMER_CONFIG_POLARITY | HPET_TIMER_CONFIG_PERIODICSUPPORT)

// The interrupt map of a comparator: lines 20 and 21.
#define TEST_INTERRUPT_MAP ((1U << 20) | (1U << 21))

// The bits of a comparator's configuration that are read-only.
#define TEST_CAPABILITIES (HPET_TIMER_CONFIG_PERIODICSUPPORT | HPET_TIMER_CONFIG_64BITMODESUPPORT | \
                           HPET_TIMER_CONFIG_FSBSUPPORT)

// What every start turns on, and what a periodic start adds.
#define TEST_STARTED  (HPET_TIMER_CONFIG_IRQENABLED | HPET_TIMER_CONFIG_32BITMODE)
#define TEST_PERIODIC (HPET_TIMER_CONFIG_PERIODIC | HPET_TIMER_CONFIG_SET_CMP_VALUE)

// The MSI that a comparator gets, and what the route register holds before a start.
#define TEST_MSI_ADDRESS 0xFEE01000U
#define TEST_MSI_VALUE   0x51U
#define TEST_ROUTE       0xA5A5A5A5U

static _Alignas(8) uint8_t g_registers[HPET_IOSPACE_LENGTH];
static ACPI_TABLE_HPET     g_table;
static MemorySpace_t*      g_memorySpace = (MemorySpace_t*)&g_table;

// The comparator that the tests start, and what the driver wrote to its configuration
// and to the status register last. The rest is what the handler would have seen when the
// configuration was written and when the main counter was started again.
#define TEST_INDEX 2
static uint32_t          g_writtenConfig;
static uint32_t          g_writtenStatus;
static bool              g_enabledAtConfig;
static enum HPETDelivery g_deliveryAtConfig;
static enum HPETDelivery g_deliveryAtCounterStart;

static int  g_registerWrites;
static int  g_registeredTimers;
static int  g_registeredInterrupts;
static int  g_vectors[INTERRUPT_MAXVECTORS];
static int  g_registeredLine;
static bool g_registerFails;
static char g_errors[1024];
static char g_warnings[1024];

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    char*   log = level == OSSYSLOGLEVEL_ERROR ? &g_errors[0] : &g_warnings[0];
    size_t  length = strlen(log);
    va_list arguments;

    if (level != OSSYSLOGLEVEL_ERROR && level != OSSYSLOGLEVEL_WARNING) {
        return;
    }
    va_start(arguments, format);
    vsnprintf(log + length, sizeof(g_errors) - length, format, arguments);
    va_end(arguments);
}

oserr_t
AcpiTableFind(
    _In_  const char*               signature,
    _In_  uint32_t                  instance,
    _Out_ const ACPI_TABLE_HEADER** tableOut)
{
    CHECK(!strcmp(signature, ACPI_SIG_HPET) && instance == 0);
    *tableOut = &g_table.Header;
    return OS_EOK;
}

MemorySpace_t* GetCurrentMemorySpace(void) { return g_memorySpace; }
size_t GetMemorySpacePageSize(void) { return 0x1000; }
irqstate_t ArchIrqStateDisable(void) { return 1; }
irqstate_t ArchIrqStateRestore(irqstate_t state) { return state; }
void SystemTimerRefreshTimers(void) { }

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    CHECK(memorySpace == g_memorySpace && options->Pages[0] == TEST_HPET_ADDRESS);
    *mappingOut = (vaddr_t)&g_registers[0];
    return OS_EOK;
}

oserr_t
SystemTimerRegister(
    _In_ const char*               name,
    _In_ SystemTimerOperations_t*  operations,
    _In_ enum SystemTimeAttributes attributes,
    _In_ void*                     context)
{
    CHECK(context == &g_hpet);
    g_registeredTimers++;
    return OS_EOK;
}

// Gives a line (20 by default) or an MSI. A failure leaves values in the descriptor too, which
// the driver must not use.
uuid_t
InterruptRegister(
    _In_ InterruptDescriptor_t* descriptor,
    _In_ unsigned int           flags)
{
    CHECK(flags == (INTERRUPT_MSI | INTERRUPT_KERNEL) || flags == (INTERRUPT_VECTOR | INTERRUPT_KERNEL));
    CHECK(descriptor->ResourceTable.Handler == HpInterrupt);
    memcpy(&g_vectors[0], &descriptor->Vectors[0], sizeof(g_vectors));
    if (flags & INTERRUPT_MSI) {
        descriptor->MsiAddress = TEST_MSI_ADDRESS;
        descriptor->MsiValue   = TEST_MSI_VALUE;
    } else {
        descriptor->Line = g_registeredLine;
    }
    if (g_registerFails) {
        return UUID_INVALID;
    }
    return (uuid_t)(++g_registeredInterrupts);
}

// The offset of a register access of the driver. It must stay inside the block.
static size_t
__RegisterOffset(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    uintptr_t base = (uintptr_t)&g_registers[0];

    CHECK(length == 4 || length == 8);
    CHECK(address >= base && address - base <= sizeof(g_registers) - length);
    return address - base;
}

void
ReadVolatileMemory(
    _In_ const volatile void* pointer,
    _In_ volatile void*       out,
    _In_ size_t               length)
{
    memcpy((void*)out, &g_registers[__RegisterOffset((uintptr_t)pointer, length)], length);
}

static uint32_t
__Read32(
    _In_ size_t offset)
{
    uint32_t value;

    memcpy(&value, &g_registers[offset], sizeof(value));
    return value;
}

static uint64_t
__Read64(
    _In_ size_t offset)
{
    uint64_t value;

    memcpy(&value, &g_registers[offset], sizeof(value));
    return value;
}

static void
__Write32(
    _In_ size_t   offset,
    _In_ uint32_t value)
{
    memcpy(&g_registers[offset], &value, sizeof(value));
}

void
WriteVolatileMemory(
    _In_ volatile void* pointer,
    _In_ void*          data,
    _In_ size_t         length)
{
    size_t   offset = __RegisterOffset((uintptr_t)pointer, length);
    uint32_t value;

    g_registerWrites++;
    memcpy(&value, data, sizeof(value));
    if (offset == HPET_REGISTER_INTSTATUS) {
        CHECK(length == sizeof(value));
        g_writtenStatus = value;
        __Write32(offset, __Read32(offset) & ~value);
        return;
    }
    if (offset >= HPET_TIMER_CONFIG(0) && (offset & 0x1F) == 0) {
        CHECK(length == sizeof(value));
        if (offset == HPET_TIMER_CONFIG(TEST_INDEX)) {
            g_writtenConfig    = value;
            g_enabledAtConfig  = g_hpet.Timers[TEST_INDEX].Enabled;
            g_deliveryAtConfig = g_hpet.Timers[TEST_INDEX].Delivery;
        }
        __Write32(offset, (value & ~TEST_CAPABILITIES) | (__Read32(offset) & TEST_CAPABILITIES));
        return;
    }
    if (offset == HPET_REGISTER_CONFIG && (value & HPET_CONFIG_ENABLED)) {
        g_deliveryAtCounterStart = g_hpet.Timers[TEST_INDEX].Delivery;
    }
    memcpy(&g_registers[offset], data, length);
}

// Starts the driver on an HPET whose timer count field has the given value. The
// registers of a comparator exist for every index that fits in the block, so an
// access past the last one shows up in the memory behind it.
static void
__StartHPET(
    _In_ uint32_t countField,
    _In_ uint32_t capabilities,
    _In_ uint32_t comparatorSupport)
{
    memset(&g_hpet, 0, sizeof(g_hpet));
    memset(&g_registers[0], 0, sizeof(g_registers));
    memset(&g_errors[0], 0, sizeof(g_errors));
    g_registeredTimers     = 0;
    g_registeredInterrupts = 0;
    g_registerFails        = false;
    g_registeredLine       = 20;
    memset(&g_warnings[0], 0, sizeof(g_warnings));

    g_table.Address.Address = TEST_HPET_ADDRESS;
    g_table.MinimumTick     = TEST_MINIMUM_TICK;
    __Write32(HPET_REGISTER_CAPABILITIES, (countField << 8) | HPET_64BITSUPPORT | capabilities);
    __Write32(HPET_REGISTER_CAPABILITIES + 4, TEST_PERIOD);
    for (int i = 0; HPET_TIMER_CONFIG(i) < HPET_IOSPACE_LENGTH; i++) {
        __Write32(HPET_TIMER_CONFIG(i), TEST_CONFIG | comparatorSupport);
        __Write32(HPET_TIMER_CONFIG(i) + 4, TEST_INTERRUPT_MAP);
    }
    HPETInitialize();
}

// Exactly count comparators were set up: present, without a line, and with their
// interrupt turned off. The registers after the last one were not touched.
static void
__CheckComparators(
    _In_ int count)
{
    CHECK(g_hpet.TimerCount == count);
    CHECK(g_registeredTimers == 1 && g_errors[0] == '\0');
    for (int i = 0; HPET_TIMER_CONFIG(i) < HPET_IOSPACE_LENGTH; i++) {
        uint32_t config = __Read32(HPET_TIMER_CONFIG(i));
        if (i < count) {
            CHECK(config == HPET_TIMER_CONFIG_PERIODICSUPPORT);
        } else {
            CHECK(config == TEST_CONFIG);
        }
    }
    for (int i = 0; i < HPET_MAX_COMPARATORS; i++) {
        CHECK(g_hpet.Timers[i].Present == (i < count));
        CHECK(!g_hpet.Timers[i].Enabled);
        CHECK(g_hpet.Timers[i].Delivery == HPET_DELIVERY_NONE);
        CHECK(i >= count || g_hpet.Timers[i].Irq == INTERRUPT_NONE);
        CHECK(i >= count || g_hpet.Timers[i].Interrupt == UUID_INVALID);
    }
}

// The field holds the index of the last timer.
static void
__TestTimerCount(void)
{
    __StartHPET(0, 0, 0);
    __CheckComparators(1);
    __StartHPET(2, 0, 0);
    __CheckComparators(3);
    __StartHPET(31, 0, 0);
    __CheckComparators(HPET_MAX_COMPARATORS);
}

// Legacy routing needs comparator 0 for the PIT and comparator 1 for the RTC.
static void
__TestLegacyRouting(void)
{
    __StartHPET(0, HPET_LEGACYMODESUPPORT, 0);
    CHECK(g_registeredTimers == 0 && !HPETIsEmulatingLegacyController());
    CHECK(strstr(g_errors, "legacy is available but not enough timers") != NULL);
    __StartHPET(1, HPET_LEGACYMODESUPPORT, 0);
    __CheckComparators(2);
    CHECK(HPETIsEmulatingLegacyController());
    __StartHPET(2, 0, 0);
    CHECK(!HPETIsEmulatingLegacyController());
}

// Puts the main counter at a known value. The counter runs, so a stop shows up in
// the configuration register.
static void
__PrepareStart(void)
{
    __HPETWriteMainCounter(&(UInteger64_t) { .QuadPart = TEST_COUNTER });
    CHECK(__Read32(HPET_REGISTER_CONFIG) & HPET_CONFIG_ENABLED);
}

// A comparator without an interrupt is not started, and the driver writes no
// register for it. A later attempt can still start it.
static void
__TestFailedStart(
    _In_ uint32_t    comparatorSupport,
    _In_ const char* message)
{
    uint8_t before[HPET_IOSPACE_LENGTH];

    __StartHPET(2, 0, comparatorSupport);
    __PrepareStart();
    memcpy(&before[0], &g_registers[0], sizeof(before));

    g_registerWrites = 0;
    g_registerFails  = true;
    CHECK(HPETComparatorStart(2, 1000, 1, INTERRUPT_NONE) == OS_EUNKNOWN);
    CHECK(!g_hpet.Timers[2].Enabled);
    CHECK(g_hpet.Timers[2].Irq == INTERRUPT_NONE);
    CHECK(g_hpet.Timers[2].Interrupt == UUID_INVALID && g_hpet.Timers[2].Delivery == HPET_DELIVERY_NONE);
    CHECK(g_hpet.Timers[2].MsiAddress == 0 && g_hpet.Timers[2].MsiValue == 0);
    CHECK(g_registerWrites == 0 && memcmp(&before[0], &g_registers[0], sizeof(before)) == 0);
    CHECK(strstr(g_errors, message) != NULL);

    g_registerFails = false;
    CHECK(HPETComparatorStart(2, 1000, 1, INTERRUPT_NONE) == OS_EOK);
    CHECK(g_hpet.Timers[2].Enabled && g_registeredInterrupts == 1);
}

static void
__TestStart(void)
{
    // A line from the interrupt map. A line above 15 is level triggered. In
    // periodic mode the comparator holds the period in the end.
    __StartHPET(2, 0, 0);
    __PrepareStart();
    CHECK(HPETComparatorStart(2, 1000, 1, INTERRUPT_NONE) == OS_EOK);
    CHECK(g_hpet.Timers[2].Enabled && g_hpet.Timers[2].Irq == 20 && g_registeredInterrupts == 1);
    CHECK(g_vectors[0] == 20 && g_vectors[1] == 21 && g_vectors[2] == INTERRUPT_NONE);
    CHECK(__Read32(HPET_TIMER_CONFIG(2)) ==
          (HPET_TIMER_CONFIG_PERIODICSUPPORT | HPET_TIMER_CONFIG_IRQENABLED | HPET_TIMER_CONFIG_32BITMODE |
           HPET_TIMER_CONFIG_PERIODIC | HPET_TIMER_CONFIG_SET_CMP_VALUE | HPET_TIMER_CONFIG_IRQ(20) |
           HPET_TIMER_CONFIG_POLARITY));
    CHECK(__Read64(HPET_TIMER_COMPARATOR(2)) == TEST_DELTA);
    CHECK(g_writtenStatus == (1U << 2));
    CHECK(__Read32(HPET_REGISTER_CONFIG) & HPET_CONFIG_ENABLED);

    // An MSI, fired once. The low half of the register is the value, and the
    // high half is the address.
    __StartHPET(2, 0, HPET_TIMER_CONFIG_FSBSUPPORT);
    __PrepareStart();
    CHECK(HPETComparatorStart(2, 1000, 0, INTERRUPT_NONE) == OS_EOK);
    CHECK(g_hpet.Timers[2].Enabled && g_registeredInterrupts == 1);
    CHECK(__Read32(HPET_TIMER_CONFIG(2)) ==
          (HPET_TIMER_CONFIG_PERIODICSUPPORT | HPET_TIMER_CONFIG_FSBSUPPORT | HPET_TIMER_CONFIG_IRQENABLED |
           HPET_TIMER_CONFIG_32BITMODE | HPET_TIMER_CONFIG_FSBMODE));
    CHECK(__Read32(HPET_TIMER_FSB(2)) == 0x51 && __Read32(HPET_TIMER_FSB(2) + 4) == 0xFEE01000);
    CHECK(__Read64(HPET_TIMER_COMPARATOR(2)) == TEST_COUNTER + TEST_DELTA);

    // A legacy line is taken as it is, and no interrupt is registered for it.
    __StartHPET(2, HPET_LEGACYMODESUPPORT, 0);
    __PrepareStart();
    CHECK(HPETComparatorStart(1, 1000, 1, 8) == OS_EOK);
    CHECK(g_hpet.Timers[1].Enabled && g_registeredInterrupts == 0);
    CHECK(__Read32(HPET_TIMER_CONFIG(1)) ==
          (HPET_TIMER_CONFIG_PERIODICSUPPORT | HPET_TIMER_CONFIG_IRQENABLED | HPET_TIMER_CONFIG_32BITMODE |
           HPET_TIMER_CONFIG_PERIODIC | HPET_TIMER_CONFIG_SET_CMP_VALUE | HPET_TIMER_CONFIG_IRQ(8)));

    CHECK(HPETComparatorStop(1) == OS_EOK);
    CHECK(__Read32(HPET_TIMER_CONFIG(1)) == HPET_TIMER_CONFIG_PERIODICSUPPORT);
    CHECK(__Read64(HPET_TIMER_COMPARATOR(1)) == 0);
}

static HPETComparator_t*
__PrepareComparator(
    _In_ uint32_t comparatorSupport)
{
    __StartHPET(2, 0, comparatorSupport);
    __PrepareStart();
    __Write32(HPET_TIMER_FSB(TEST_INDEX), TEST_ROUTE);
    __Write32(HPET_TIMER_FSB(TEST_INDEX) + 4, TEST_ROUTE);
    return &g_hpet.Timers[TEST_INDEX];
}

static void
__CheckRoute(
    _In_ uint32_t value,
    _In_ uint32_t address)
{
    CHECK(__Read32(HPET_TIMER_FSB(TEST_INDEX)) == value);
    CHECK(__Read32(HPET_TIMER_FSB(TEST_INDEX) + 4) == address);
}

// A comparator sends a message exactly when it supports messages and is started without
// a legacy line.
static void
__TestDelivery(void)
{
    HPETComparator_t* comparator;

    // A legacy line, on a comparator that supports messages.
    comparator = __PrepareComparator(HPET_TIMER_CONFIG_FSBSUPPORT);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, 8) == OS_EOK);
    CHECK(!(g_writtenConfig & HPET_TIMER_CONFIG_FSBMODE));
    CHECK(g_writtenConfig == (HPET_TIMER_CONFIG_PERIODICSUPPORT | HPET_TIMER_CONFIG_FSBSUPPORT |
                              TEST_STARTED | HPET_TIMER_CONFIG_IRQ(8)));
    __CheckRoute(TEST_ROUTE, TEST_ROUTE);
    CHECK(g_registeredInterrupts == 0 && comparator->Interrupt == UUID_INVALID);
    CHECK(comparator->Delivery == HPET_DELIVERY_LEGACY_LINE);

    // No legacy line and no support for messages.
    comparator = __PrepareComparator(0);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, INTERRUPT_NONE) == OS_EOK);
    CHECK(g_writtenConfig == (HPET_TIMER_CONFIG_PERIODICSUPPORT | TEST_STARTED |
                              HPET_TIMER_CONFIG_IRQ(20) | HPET_TIMER_CONFIG_POLARITY));
    __CheckRoute(TEST_ROUTE, TEST_ROUTE);
    CHECK(g_registeredInterrupts == 1 && comparator->Delivery == HPET_DELIVERY_REGISTERED_LINE);

    // No legacy line and support for messages. The interrupt is edge triggered.
    comparator = __PrepareComparator(HPET_TIMER_CONFIG_FSBSUPPORT);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, INTERRUPT_NONE) == OS_EOK);
    CHECK(g_writtenConfig == (HPET_TIMER_CONFIG_PERIODICSUPPORT | HPET_TIMER_CONFIG_FSBSUPPORT |
                              TEST_STARTED | HPET_TIMER_CONFIG_FSBMODE));
    __CheckRoute(TEST_MSI_VALUE, TEST_MSI_ADDRESS);
    CHECK(g_registeredInterrupts == 1 && comparator->Delivery == HPET_DELIVERY_REGISTERED_MESSAGE);
}

// The configuration that a one-shot start without a legacy line writes.
static void
__CheckRegisteredStart(
    _In_ uint32_t comparatorSupport)
{
    __Write32(HPET_TIMER_FSB(TEST_INDEX), TEST_ROUTE);
    __Write32(HPET_TIMER_FSB(TEST_INDEX) + 4, TEST_ROUTE);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, INTERRUPT_NONE) == OS_EOK);
    CHECK(g_registeredInterrupts == 1);
    CHECK(g_hpet.Timers[TEST_INDEX].Interrupt == 1);
    CHECK(g_hpet.Timers[TEST_INDEX].Enabled);
    if (comparatorSupport & HPET_TIMER_CONFIG_FSBSUPPORT) {
        CHECK(g_hpet.Timers[TEST_INDEX].Delivery == HPET_DELIVERY_REGISTERED_MESSAGE);
        CHECK(g_writtenConfig == (HPET_TIMER_CONFIG_PERIODICSUPPORT | HPET_TIMER_CONFIG_FSBSUPPORT |
                                  TEST_STARTED | HPET_TIMER_CONFIG_FSBMODE));
        __CheckRoute(TEST_MSI_VALUE, TEST_MSI_ADDRESS);
    } else {
        CHECK(g_hpet.Timers[TEST_INDEX].Delivery == HPET_DELIVERY_REGISTERED_LINE);
        CHECK(g_writtenConfig == (HPET_TIMER_CONFIG_PERIODICSUPPORT | TEST_STARTED |
                                  HPET_TIMER_CONFIG_IRQ(20) | HPET_TIMER_CONFIG_POLARITY));
        __CheckRoute(TEST_ROUTE, TEST_ROUTE);
    }
}

// A comparator registers one interrupt and uses it for every start without a legacy
// line. A legacy line in between is used for its own start only.
static void
__TestRepeatedStart(
    _In_ uint32_t comparatorSupport)
{
    HPETComparator_t* comparator;

    comparator = __PrepareComparator(comparatorSupport);
    __CheckRegisteredStart(comparatorSupport);
    __CheckRegisteredStart(comparatorSupport);
    CHECK(HPETComparatorStop(TEST_INDEX) == OS_EOK);
    CHECK(comparator->Interrupt == 1);
    __CheckRegisteredStart(comparatorSupport);

    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, 8) == OS_EOK);
    CHECK(comparator->Delivery == HPET_DELIVERY_LEGACY_LINE);
    CHECK(g_writtenConfig == (HPET_TIMER_CONFIG_PERIODICSUPPORT | comparatorSupport |
                              TEST_STARTED | HPET_TIMER_CONFIG_IRQ(8)));
    CHECK(g_registeredInterrupts == 1 && comparator->Interrupt == 1);
    __CheckRegisteredStart(comparatorSupport);

    // The legacy line comes first.
    comparator = __PrepareComparator(comparatorSupport);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, 8) == OS_EOK);
    CHECK(g_registeredInterrupts == 0 && comparator->Interrupt == UUID_INVALID);
    __CheckRegisteredStart(comparatorSupport);

    // A start that can't register an interrupt leaves the running one alone.
    comparator = __PrepareComparator(comparatorSupport);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, 8) == OS_EOK);
    g_registerWrites = 0;
    g_registerFails  = true;
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, INTERRUPT_NONE) == OS_EUNKNOWN);
    CHECK(g_registerWrites == 0 && comparator->Enabled && comparator->Delivery == HPET_DELIVERY_LEGACY_LINE);
}

static void
__TestStop(void)
{
    HPETComparator_t* comparator;

    // Never started.
    comparator = __PrepareComparator(0);
    CHECK(HPETComparatorStop(TEST_INDEX) == OS_EOK);
    CHECK(!comparator->Enabled && comparator->Delivery == HPET_DELIVERY_NONE);
    CHECK(comparator->Interrupt == UUID_INVALID && g_registeredInterrupts == 0);
    CHECK(g_writtenConfig == 0 && g_errors[0] == '\0');

    // The handler must know the comparator until the hardware is off. A level
    // triggered line that nobody handles would never go quiet.
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 1, INTERRUPT_NONE) == OS_EOK);
    CHECK(HPETComparatorStop(TEST_INDEX) == OS_EOK);
    CHECK(!comparator->Enabled);
    CHECK(g_enabledAtConfig);
    CHECK(g_writtenConfig == 0 && __Read64(HPET_TIMER_COMPARATOR(TEST_INDEX)) == 0);
}

// A start sets every field it controls, whatever the start before it left.
static void
__TestRestart(void)
{
    const uint32_t support = HPET_TIMER_CONFIG_64BITMODESUPPORT | HPET_TIMER_CONFIG_FSBSUPPORT;

    // From a periodic start on a line to one shot on another. 20 and 5 share a bit, so a
    // line that is not cleared first reads as 21.
    __PrepareComparator(support);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 1, 20) == OS_EOK);
    CHECK(g_writtenConfig == (HPET_TIMER_CONFIG_PERIODICSUPPORT | support | TEST_STARTED | TEST_PERIODIC |
                              HPET_TIMER_CONFIG_IRQ(20) | HPET_TIMER_CONFIG_POLARITY));
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, 5) == OS_EOK);
    CHECK((g_writtenConfig & HPET_TIMER_CONFIG_IRQFIELD) == HPET_TIMER_CONFIG_IRQ(5));
    CHECK(!(g_writtenConfig & HPET_TIMER_CONFIG_POLARITY));
    CHECK(!(g_writtenConfig & HPET_TIMER_CONFIG_PERIODIC));
    CHECK(!(g_writtenConfig & HPET_TIMER_CONFIG_SET_CMP_VALUE));
    CHECK((g_writtenConfig & TEST_CAPABILITIES) == (HPET_TIMER_CONFIG_PERIODICSUPPORT | support));
    CHECK(g_writtenConfig == (HPET_TIMER_CONFIG_PERIODICSUPPORT | support | TEST_STARTED |
                              HPET_TIMER_CONFIG_IRQ(5)));
    CHECK(__Read64(HPET_TIMER_COMPARATOR(TEST_INDEX)) == TEST_COUNTER + TEST_DELTA);

    // From a message to a line. The handler keeps the old delivery until the new
    // configuration is written, and has the new one before the counter runs.
    __PrepareComparator(support);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 1, INTERRUPT_NONE) == OS_EOK);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 0, 5) == OS_EOK);
    CHECK((g_writtenConfig & HPET_TIMER_CONFIG_FSBMODE) == 0);
    CHECK(g_deliveryAtConfig == HPET_DELIVERY_REGISTERED_MESSAGE);
    CHECK(g_deliveryAtCounterStart == HPET_DELIVERY_LEGACY_LINE);
}

// Calls the handler for the test comparator with the given status register.
static irqstatus_t
__RunHandler(
    _In_ uint32_t status)
{
    __Write32(HPET_REGISTER_INTSTATUS, status);
    g_registerWrites = 0;
    return HpInterrupt(NULL, &g_hpet.Timers[TEST_INDEX]);
}

static void
__TestHandler(void)
{
    const uint32_t    own   = 1U << TEST_INDEX;
    const uint32_t    other = 1U << 1;
    HPETComparator_t* comparator;

    // The status register says nothing about a message, so it is neither needed nor
    // changed.
    comparator = __PrepareComparator(HPET_TIMER_CONFIG_FSBSUPPORT);
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 1, INTERRUPT_NONE) == OS_EOK);
    CHECK(__RunHandler(0) == IRQSTATUS_HANDLED);
    CHECK(__RunHandler(own | other) == IRQSTATUS_HANDLED && g_registerWrites == 0);
    CHECK(g_warnings[0] == '\0');

    // Started with a legacy line, the comparator does not raise its message.
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 1, 8) == OS_EOK);
    CHECK(__RunHandler(own) == IRQSTATUS_NOT_HANDLED && g_registerWrites == 0);

    // The same holds for a registered ISA line, which is edge triggered.
    comparator = __PrepareComparator(0);
    g_registeredLine = 15;
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 1, INTERRUPT_NONE) == OS_EOK);
    CHECK(!(g_writtenConfig & HPET_TIMER_CONFIG_POLARITY));
    CHECK(__RunHandler(0) == IRQSTATUS_HANDLED && g_registerWrites == 0);

    // A level triggered line. Only the bit of this comparator counts, and only that
    // one is cleared.
    comparator = __PrepareComparator(0);
    g_registeredLine = 16;
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 1, INTERRUPT_NONE) == OS_EOK);
    CHECK(g_writtenConfig & HPET_TIMER_CONFIG_POLARITY);
    CHECK(__RunHandler(own | other) == IRQSTATUS_HANDLED);
    CHECK(__Read32(HPET_REGISTER_INTSTATUS) == other);
    CHECK(__RunHandler(other) == IRQSTATUS_NOT_HANDLED);
    CHECK(__Read32(HPET_REGISTER_INTSTATUS) == other && g_registerWrites == 0);
    CHECK(__RunHandler(0) == IRQSTATUS_NOT_HANDLED);
    CHECK(g_warnings[0] == '\0');

    // A stopped comparator raises nothing.
    CHECK(HPETComparatorStop(TEST_INDEX) == OS_EOK);
    CHECK(__RunHandler(own | other) == IRQSTATUS_NOT_HANDLED && g_registerWrites == 0);

    // A comparator without periodic support logs a warning when it fires.
    comparator = __PrepareComparator(0);
    comparator->PeriodicSupport = false;
    CHECK(HPETComparatorStart(TEST_INDEX, 1000, 1, INTERRUPT_NONE) == OS_EOK);
    CHECK(__RunHandler(other) == IRQSTATUS_NOT_HANDLED && g_warnings[0] == '\0');
    CHECK(__RunHandler(own) == IRQSTATUS_HANDLED);
    CHECK(strstr(g_warnings, "NON-PERIODIC TIMER FIRED") != NULL);

    // The last comparator, whose status bit is the highest one.
    __StartHPET(31, 0, 0);
    __PrepareStart();
    CHECK(HPETComparatorStart(31, 1000, 1, INTERRUPT_NONE) == OS_EOK);
    CHECK(g_writtenStatus == (1U << 31));
    __Write32(HPET_REGISTER_INTSTATUS, (1U << 31) | own);
    CHECK(HpInterrupt(NULL, &g_hpet.Timers[31]) == IRQSTATUS_HANDLED);
    CHECK(__Read32(HPET_REGISTER_INTSTATUS) == own);
}

int
main(void)
{
    __TestTimerCount();
    __TestLegacyRouting();
    __TestFailedStart(0, "failed to register a line for comparator 2");
    __TestFailedStart(HPET_TIMER_CONFIG_FSBSUPPORT, "failed to register an MSI for comparator 2");
    __TestStart();
    __TestDelivery();
    __TestRestart();
    __TestRepeatedStart(0);
    __TestRepeatedStart(HPET_TIMER_CONFIG_FSBSUPPORT);
    __TestStop();
    __TestHandler();
    puts("HPET: 1, 3 and 32 comparators, legacy routing, refused interrupts, line, MSI and legacy starts, "
         "repeated starts, stop and the interrupt handler passed");
    return 0;
}
