/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Host test of the power step of a PCI function (services/deviced/bus/pci/power.c) with
 * the real code that writes its BARs again (PciRestoreBars in bar-assignment.c). The
 * function is a model of its configuration space. It loses its BARs and its command
 * register when it goes from D3 to D0, as a chip without the No_Soft_Reset bit does, and
 * may not be accessed until the wait is over.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PCI_ASSIGNMENT_SOURCE
#define PCI_ASSIGNMENT_SOURCE "../../services/deviced/bus/pci/bar-assignment.c"
#endif
#include PCI_ASSIGNMENT_SOURCE
#ifndef PCI_POWER_SOURCE
#define PCI_POWER_SOURCE "../../services/deviced/bus/pci/power.c"
#endif
#include PCI_POWER_SOURCE
#include "../../services/deviced/bus/pci/config.c"

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

#define POWER_CAPABILITY 0x80
#define POWER_CONTROL    0x84
#define MSI_CAPABILITY   0x50
#define COMMAND_BITS     0x0547

// The registers of the BARs: 64-bit memory, 32-bit memory, I/O, and a 32-bit one in the last.
#define BAR0_LOW  0x4010000CU
#define BAR0_HIGH 0x00000001U
#define BAR2      0x81200000U
#define BAR3      0x00006001U
#define BAR5      0x81300000U

static struct {
    uint32_t     Space[64];
    int          Dead;
    int          StateStuck;
    int          KeepsBars;
    unsigned int StuckBar;
    int          CommandStuck;
    // Set from a write to the power register until the wait is over.
    int          MustWait;
    int          Locks;
    unsigned int Reads;
    unsigned int Writes;
    unsigned int PowerWrites;
    uint32_t     PowerValue;
    unsigned int Sleeps;
    int          SleepFails;
    // _PS0.
    unsigned int Methods;
    oserr_t      MethodStatus;
    int          MethodSetsD0;
    int          MethodClearsBars;
    int          MethodEndsFunction;
    unsigned int Debugs;
    unsigned int Warnings;
    unsigned int Errors;
    char         Line[256];
} g_model;

/******************************************************************************
 * The function
 *****************************************************************************/

static uint32_t
__WriteMask(size_t offset)
{
    switch (offset) {
        case 0x04: return COMMAND_BITS;
        case 0x10: return 0xFFF00000U;
        case 0x14: return 0xFFFFFFFFU;
        case 0x18: return 0xFFFFF000U;
        case 0x1C: return 0xFFFFFF00U;
        case 0x24: return 0xFFFFF000U;
        case POWER_CONTROL: return 0x0103U;
        default: return 0;
    }
}

static unsigned int __State(void) { return g_model.Space[POWER_CONTROL / 4] & 3; }

// A function without the No_Soft_Reset bit starts over when it leaves D3.
static void
__LoseSettings(void)
{
    g_model.Space[1] &= ~(uint32_t)COMMAND_BITS;
    g_model.Space[4] = BAR0_LOW & 0xF;
    g_model.Space[5] = 0;
    g_model.Space[6] = 0;
    g_model.Space[7] = 1;
    g_model.Space[9] = 0;
}

static void
__SetState(uint32_t value)
{
    unsigned int old = __State();

    if (g_model.StateStuck) {
        value = (value & ~3U) | old;
    }
    g_model.Space[POWER_CONTROL / 4] = value;
    if (old == 3 && (value & 3) == 0 && !g_model.KeepsBars) {
        __LoseSettings();
    }
}

static size_t
__ModelRead(PciHost_t* host, unsigned int bus, unsigned int slot, unsigned int function, size_t offset, size_t width)
{
    uint32_t value;

    CHECK(host->Identification.Segment == 0 && bus == 0 && slot == 0x15 && function == 1);
    CHECK(g_model.Locks == 1 && !g_model.MustWait);
    g_model.Reads++;
    value = g_model.Dead ? 0xFFFFFFFFU : g_model.Space[offset / 4];
    value >>= (offset % 4) * 8;
    return width == 4 ? value : value & ((1U << (width * 8)) - 1);
}

static void
__ModelWrite(PciHost_t* host, unsigned int bus, unsigned int slot, unsigned int function, size_t offset, size_t value,
             size_t width)
{
    uint32_t mask = width == 4 ? 0xFFFFFFFFU : ((1U << (width * 8)) - 1) << ((offset % 4) * 8);
    uint32_t old = g_model.Space[offset / 4];
    uint32_t next;

    (void)host; (void)bus; (void)slot; (void)function;
    CHECK(g_model.Locks == 1 && !g_model.MustWait);
    g_model.Writes++;
    mask &= __WriteMask(offset & ~(size_t)3);
    next = (old & ~mask) | (((uint32_t)value << ((offset % 4) * 8)) & mask);

    if ((offset & ~(size_t)3) == POWER_CONTROL) {
        CHECK(width == 2);
        g_model.PowerWrites++;
        g_model.PowerValue = (uint32_t)value;
        g_model.MustWait = 1;
        __SetState(next);
        return;
    }
    // BARs only change while nothing decodes them.
    if (offset >= 0x10 && offset < 0x28) {
        CHECK(!(g_model.Space[1] & 7));
        if (g_model.StuckBar == offset) {
            return;
        }
    }
    if (offset == 4 && g_model.CommandStuck) {
        return;
    }
    g_model.Space[offset / 4] = next;
}

static const struct PciHostOperations g_operations = { .Read = __ModelRead, .Write = __ModelWrite };

/******************************************************************************
 * Fakes
 *****************************************************************************/

void PciCriticalSectionEnter(void) { CHECK(g_model.Locks == 0); g_model.Locks = 1; }
void PciCriticalSectionLeave(void) { CHECK(g_model.Locks == 1); g_model.Locks = 0; }

int
usched_job_sleep_us(uint64_t duration)
{
    CHECK(g_model.Locks == 0 && g_model.MustWait && duration == 10000);
    g_model.Sleeps++;
    if (g_model.SleepFails) {
        return -1;
    }
    g_model.MustWait = 0;
    return 0;
}

// _PS0 of the function. It comes before any write to the power register.
oserr_t
PciAcpiNodePowerOn(const PciDevice_t* device)
{
    CHECK(device->Slot == 0x15 && g_model.Locks == 0 && g_model.PowerWrites == 0);
    g_model.Methods++;
    if (g_model.MethodStatus != OS_EOK) {
        return g_model.MethodStatus;
    }
    if (g_model.MethodSetsD0) {
        __SetState(g_model.Space[POWER_CONTROL / 4] & ~3U);
    }
    if (g_model.MethodClearsBars) {
        g_model.Space[4] = BAR0_LOW & 0xF;
        g_model.Space[5] = 0;
    }
    if (g_model.MethodEndsFunction) {
        g_model.Dead = 1;
    }
    return OS_EOK;
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_TRACE) {
        return;
    }
    va_start(arguments, format);
    vsnprintf(g_model.Line, sizeof(g_model.Line), format, arguments);
    va_end(arguments);
    g_model.Debugs += level == OSSYSLOGLEVEL_DEBUG;
    g_model.Warnings += level == OSSYSLOGLEVEL_WARNING;
    g_model.Errors += level == OSSYSLOGLEVEL_ERROR;
}

/******************************************************************************
 * Tests
 *****************************************************************************/

static PciHost_t   g_host;
static PciDevice_t g_device;

static void
__SetBar(unsigned int index, uint32_t space, uint32_t attributes, uint64_t address, uint64_t size,
         enum PciBarState state)
{
    g_device.Resources.Bars[index] = (struct PciBar) {
        .BusAddress = address, .CpuAddress = address, .Size = size, .Space = space, .Attributes = attributes,
        .State = state
    };
}

// A function in the given state, as firmware left it: every BAR set and decoding on.
static void
__SetUp(unsigned int state)
{
    memset(&g_model, 0, sizeof(g_model));
    memset(&g_host, 0, sizeof(g_host));
    memset(&g_device, 0, sizeof(g_device));
    g_host.Operations = &g_operations;
    g_device.Host = &g_host;
    g_device.Slot = 0x15;
    g_device.Function = 1;

    g_model.Space[0] = 0xA3698086U;
    // The capability list bit of the status register, and decoding with bus mastering.
    g_model.Space[1] = 0x00100007U;
    g_model.Space[4] = BAR0_LOW;
    g_model.Space[5] = BAR0_HIGH;
    g_model.Space[6] = BAR2;
    g_model.Space[7] = BAR3;
    g_model.Space[9] = BAR5;
    g_model.Space[0x34 / 4] = MSI_CAPABILITY;
    g_model.Space[MSI_CAPABILITY / 4] = PCI_CAPABILITY_ID_MSI | (POWER_CAPABILITY << 8);
    g_model.Space[POWER_CAPABILITY / 4] = PCI_CAPABILITY_ID_POWER;
    // Wake events on, and a pending wake status that a write of 1 would clear.
    g_model.Space[POWER_CONTROL / 4] = 0x8100U | state;
    g_model.MethodStatus = OS_ENOENT;

    __SetBar(0, PciAddressMemory64, 0xC, 0x140100000ULL, 0x100000, PciBarAssigned);
    __SetBar(2, PciAddressMemory32, 0, BAR2, 0x1000, PciBarAssigned);
    __SetBar(3, PciAddressIo, 1, 0x6000, 0x100, PciBarAssigned);
    __SetBar(5, PciAddressMemory32, 0, BAR5, 0x1000, PciBarConflict);
}

static void
__CheckBars(void)
{
    CHECK(g_model.Space[4] == BAR0_LOW && g_model.Space[5] == BAR0_HIGH && g_model.Space[6] == BAR2);
    CHECK(g_model.Space[7] == BAR3 && g_model.Space[9] == BAR5);
    CHECK(g_device.Resources.Bars[0].State == PciBarAssigned && g_device.Resources.Bars[0].BusAddress == 0x140100000ULL);
    CHECK(g_device.Resources.Bars[5].State == PciBarConflict);
}

static void
__CheckLine(const char* text)
{
    if (strcmp(g_model.Line, text) != 0) {
        printf("the line is: %s\n", g_model.Line);
    }
    CHECK(!strcmp(g_model.Line, text));
}

// D0 and a function without the capability: nothing is written, run or logged.
static void
__TestNothingToDo(void)
{
    __SetUp(0);
    g_model.MethodStatus = OS_EOK;
    CHECK(PciPowerOn(&g_device) == OS_EOK);
    CHECK(g_model.Writes == 0 && g_model.Methods == 0 && g_model.Sleeps == 0);
    CHECK(g_model.Debugs == 0 && g_model.Warnings == 0 && g_model.Errors == 0);

    __SetUp(3);
    g_model.Space[POWER_CAPABILITY / 4] = PCI_CAPABILITY_ID_EXPRESS;
    g_model.MethodStatus = OS_EOK;
    CHECK(PciPowerOn(&g_device) == OS_EOK);
    CHECK(g_model.Writes == 0 && g_model.Methods == 0 && g_model.Sleeps == 0 && g_model.Debugs == 0);
}

// Without _PS0 the register is written: the whole word, once, with one wait.
static void
__TestRegister(void)
{
    for (unsigned int state = 1; state <= 3; state++) {
        char line[160];

        __SetUp(state);
        CHECK(PciPowerOn(&g_device) == OS_EOK);
        CHECK(g_model.Methods == 1 && g_model.PowerWrites == 1 && g_model.PowerValue == 0 && g_model.Sleeps == 1);
        // Wake events are off, and the wake status is still there.
        CHECK(g_model.Space[POWER_CONTROL / 4] == 0x8000U);
        __CheckBars();
        CHECK(g_model.Debugs == 1 && g_model.Warnings == 0 && g_model.Errors == 0);
        snprintf(line, sizeof(line), "PCI 0:0:21.1 is switched on from D%u: no _PS0, the power register was written, "
            "BARs written: 0 2 3 5", state);
        __CheckLine(line);
    }
    // The command register is put back as it was after the change of state. The model lost it
    // on the way from D3, and keeps it from D2.
    CHECK((g_model.Space[1] & 7) == 0);
    __SetUp(2);
    CHECK(PciPowerOn(&g_device) == OS_EOK && (g_model.Space[1] & 7) == 7);
    __SetUp(3);
    g_model.KeepsBars = 1;
    CHECK(PciPowerOn(&g_device) == OS_EOK && (g_model.Space[1] & 7) == 7);
}

// _PS0 comes first. When it does the work, the register is not written and nothing waits.
static void
__TestMethod(void)
{
    __SetUp(3);
    g_model.MethodStatus = OS_EOK;
    g_model.MethodSetsD0 = 1;
    CHECK(PciPowerOn(&g_device) == OS_EOK);
    CHECK(g_model.Methods == 1 && g_model.PowerWrites == 0 && g_model.Sleeps == 0);
    __CheckBars();
    __CheckLine("PCI 0:0:21.1 is switched on from D3: _PS0 ran, the power register was not needed, "
        "BARs written: 0 2 3 5");

    // A chip that keeps its BARs, and a method that clears one.
    __SetUp(3);
    g_model.KeepsBars = 1;
    g_model.MethodStatus = OS_EOK;
    g_model.MethodSetsD0 = 1;
    g_model.MethodClearsBars = 1;
    CHECK(PciPowerOn(&g_device) == OS_EOK);
    __CheckBars();

    // A method that does not change the state, and one that fails.
    __SetUp(3);
    g_model.MethodStatus = OS_EOK;
    CHECK(PciPowerOn(&g_device) == OS_EOK && g_model.PowerWrites == 1 && g_model.Sleeps == 1);
    __CheckLine("PCI 0:0:21.1 is switched on from D3: _PS0 ran, the power register was written, "
        "BARs written: 0 2 3 5");
    __SetUp(3);
    g_model.MethodStatus = OS_ETIMEOUT;
    CHECK(PciPowerOn(&g_device) == OS_EOK && g_model.PowerWrites == 1 && g_model.Warnings == 1);
    __CheckBars();
    __CheckLine("PCI 0:0:21.1 is switched on from D3: _PS0 failed, the power register was written, "
        "BARs written: 0 2 3 5");
}

// What gives the function no driver.
static void
__TestFailures(void)
{
    // The state does not change. No BAR is written then.
    __SetUp(3);
    g_model.StateStuck = 1;
    CHECK(PciPowerOn(&g_device) == OS_EDEVFAULT && g_model.PowerWrites == 1 && g_model.Writes == 1);
    CHECK(g_model.Errors == 1 && g_model.Debugs == 0);
    __CheckLine("PCI 0:0:21.1 can't be switched on from D3, it gets no driver: no _PS0, the power register was "
        "written and reads 0x8003");

    // The function answers no more after _PS0. Nothing is written to it.
    __SetUp(3);
    g_model.MethodStatus = OS_EOK;
    g_model.MethodEndsFunction = 1;
    CHECK(PciPowerOn(&g_device) == OS_EDEVFAULT && g_model.Writes == 0 && g_model.Errors == 1);

    // Without the wait nothing may touch the function.
    __SetUp(3);
    g_model.SleepFails = 1;
    CHECK(PciPowerOn(&g_device) == OS_EUNKNOWN && g_model.Writes == 1 && g_model.Errors == 1);

    // A BAR that does not take its address. The old value of 0 is put back, the BARs after
    // it are not written, and the host goes on.
    __SetUp(3);
    g_model.StuckBar = 0x18;
    CHECK(PciPowerOn(&g_device) != OS_EOK && g_model.Errors == 2 && g_model.Debugs == 0);
    CHECK(g_model.Space[4] == BAR0_LOW && g_model.Space[6] == 0 && g_model.Space[7] == 1);
    CHECK(g_host.Status.State == PciHostReady);

    // Decoding that can't be turned off costs this function on an ACPI host, and the whole
    // host when it assigns every BAR itself.
    __SetUp(3);
    g_model.KeepsBars = 1;
    g_model.CommandStuck = 1;
    CHECK(PciPowerOn(&g_device) == OS_EDEVFAULT && g_host.Status.State == PciHostReady);
    __SetUp(3);
    g_model.KeepsBars = 1;
    g_model.CommandStuck = 1;
    g_host.Resources.Policy = PciHostWindowsAssignable;
    CHECK(PciPowerOn(&g_device) != OS_EOK && g_host.Status.State == PciHostConfigurationUnknown);
}

// Only BARs with an address are written. A refused one must not get its old one back.
static void
__TestSkippedBars(void)
{
    __SetUp(3);
    g_device.Resources.Bars[0].State = PciBarUnassigned;
    g_device.Resources.Bars[2].State = PciBarUnplaced;
    g_device.Resources.Bars[3].State = PciBarInvalid;
    g_device.Resources.Bars[5].State = PciBarOutsideWindow;
    CHECK(PciPowerOn(&g_device) == OS_EOK);
    CHECK(g_model.Space[4] == (BAR0_LOW & 0xF) && g_model.Space[6] == 0 && g_model.Space[7] == 1);
    CHECK(g_model.Space[9] == BAR5 && g_device.Resources.Bars[5].State == PciBarOutsideWindow);
    __CheckLine("PCI 0:0:21.1 is switched on from D3: no _PS0, the power register was written, BARs written: 5");

    __SetUp(3);
    memset(g_device.Resources.Bars, 0, sizeof(g_device.Resources.Bars));
    CHECK(PciPowerOn(&g_device) == OS_EOK);
    __CheckLine("PCI 0:0:21.1 is switched on from D3: no _PS0, the power register was written, BARs written: none");
}

int
main(void)
{
    __TestNothingToDo();
    __TestRegister();
    __TestMethod();
    __TestFailures();
    __TestSkippedBars();
    CHECK(g_model.Locks == 0);
    puts("PCI power step: state, _PS0, register, BARs and failures passed");
    return 0;
}
