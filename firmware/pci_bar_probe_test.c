/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test of the BAR probe in deviced (PciProbeBars in bus/pci/bars.c)
 * against one modelled function. A BAR register keeps the address bits that its
 * size allows, so it answers a size probe as hardware does.
 *
 * Checked:
 *   A device has six BAR registers, a PCI bridge two and a CardBus bridge one.
 *   The registers after them are not written.
 *   Decoding is off while a function is sized, and comes back afterwards. A
 *   host bridge keeps decoding.
 *   The probe runs in the PCI critical section (pci_aml_model.inc).
 */

#ifndef PCI_BARS_SOURCE
#define PCI_BARS_SOURCE "../../services/deviced/bus/pci/bars.c"
#endif
#include PCI_BARS_SOURCE
#include "../../services/deviced/bus/pci/config.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint32_t g_config[64];
// The address bits that a register keeps. The other bits are fixed.
static uint32_t g_masks[64];
static uint32_t g_written[64];
// The decoding bits that must be set whenever a BAR is written.
static uint32_t g_expectedDecoding;

#define PCI_AML_CONFIG g_config
#include "pci_aml_model.inc"

static uint8_t*
__AmlCommand(
    _In_ unsigned int index)
{
    return index == 0 ? (uint8_t*)&g_config[PCI_COMMAND_OFFSET / 4] : NULL;
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)level;
    (void)format;
}

static size_t
__Read(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       width)
{
    __AmlAccess();
    return (g_config[reg / 4] >> ((reg & 3) * 8)) & (width == 2 ? 0xffff : UINT32_MAX);
}

static void
__Write(
    _In_ PciHost_t*   host,
    _In_ unsigned int bus,
    _In_ unsigned int slot,
    _In_ unsigned int function,
    _In_ size_t       reg,
    _In_ size_t       value,
    _In_ size_t       width)
{
    __AmlAccess();
    __AmlCheckWrite();
    g_written[reg / 4]++;

    if (reg == PCI_COMMAND_OFFSET) {
        CHECK(width == 2);
        g_config[reg / 4] = (g_config[reg / 4] & 0xffff0000) | (uint32_t)value;
        return;
    }

    CHECK(width == 4 && reg >= PCI_BAR0_OFFSET);
    CHECK((g_config[PCI_COMMAND_OFFSET / 4] & (PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO)) == g_expectedDecoding);
    g_config[reg / 4] = ((uint32_t)value & g_masks[reg / 4]) | (g_config[reg / 4] & ~g_masks[reg / 4]);
}

static const struct PciHostOperations g_operations = {
    .Read = __Read,
    .Write = __Write
};

static PciHost_t g_host;

// Probes the function and checks that its registers are as they were. Fills
// every register from the first BAR on, so a probe of a register that is no BAR
// shows as a write and as a BAR.
static void
__Probe(
    _In_  uint32_t      headerType,
    _In_  unsigned int  class,
    _In_  unsigned int  subclass,
    _In_  unsigned int  registers,
    _Out_ struct PciBar bars[PCI_BAR_COUNT])
{
    BusDevice_t device = { 0 };
    uint32_t    before[64];
    int         isHostBridge = class == PCI_CLASS_BRIDGE && subclass == PCI_BRIDGE_SUBCLASS_HOST;

    memset(&g_config[0], 0, sizeof(g_config));
    memset(&g_masks[0], 0, sizeof(g_masks));
    memset(&g_written[0], 0, sizeof(g_written));
    memset(&g_host, 0, sizeof(g_host));
    g_host.Operations = &g_operations;
    g_host.Identification.BusEnd = 255;
    g_config[PCI_COMMAND_OFFSET / 4] = PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO | PCI_COMMAND_BUSMASTER;
    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        g_config[PCI_BAR_OFFSET(i) / 4] = 0xc0000000 + i * 0x10000;
        g_masks[PCI_BAR_OFFSET(i) / 4] = 0xfffff000;
    }
    memcpy(&before[0], &g_config[0], sizeof(before));

    device.Base.Class = class;
    device.Base.Subclass = subclass;
    g_expectedDecoding = isHostBridge ? PCI_COMMAND_MMIO | PCI_COMMAND_PORTIO : 0;
    __AmlStart();
    PciProbeBars(&g_host, &device, headerType, bars);
    __AmlStop();

    CHECK(g_pciSections == 1);
    CHECK(memcmp(&before[0], &g_config[0], sizeof(before)) == 0);
    CHECK((g_written[PCI_COMMAND_OFFSET / 4] == 0) == isHostBridge);
    for (unsigned int i = 0; i < PCI_BAR_COUNT; i++) {
        CHECK((g_written[PCI_BAR_OFFSET(i) / 4] != 0) == (i < registers));
        CHECK(bars[i].State == (i < registers ? PciBarAssigned : PciBarAbsent));
        CHECK(bars[i].Size == (i < registers ? 0x1000 : 0));
    }
}

int
main(void)
{
    struct PciBar bars[PCI_BAR_COUNT];

    __Probe(PCI_HEADER_TYPE_NORMAL, PCI_CLASS_STORAGE, 6, PCI_BAR_COUNT, bars);
    __Probe(PCI_HEADER_TYPE_BRIDGE, PCI_CLASS_BRIDGE, PCI_BRIDGE_SUBCLASS_PCI, PCI_BRIDGE_BAR_COUNT, bars);

    // A CardBus bridge holds its bus numbers in what would be BAR2. Bit 7 of
    // the header type only says that the device has more functions.
    __Probe(PCI_HEADER_TYPE_CARDBUS, PCI_CLASS_BRIDGE, 7, PCI_CARDBUS_BAR_COUNT, bars);
    __Probe(PCI_HEADER_TYPE_CARDBUS | PCI_HEADER_TYPE_MULTIFUNCTION, PCI_CLASS_BRIDGE, 7,
        PCI_CARDBUS_BAR_COUNT, bars);
    __Probe(PCI_HEADER_TYPE_BRIDGE | PCI_HEADER_TYPE_MULTIFUNCTION, PCI_CLASS_BRIDGE, PCI_BRIDGE_SUBCLASS_PCI,
        PCI_BRIDGE_BAR_COUNT, bars);
    __Probe(PCI_HEADER_TYPE_MULTIFUNCTION, PCI_CLASS_STORAGE, 6, PCI_BAR_COUNT, bars);

    // Only a host bridge keeps decoding. A class of 0 is no host bridge.
    __Probe(PCI_HEADER_TYPE_NORMAL, PCI_CLASS_BRIDGE, PCI_BRIDGE_SUBCLASS_HOST, PCI_BAR_COUNT, bars);
    __Probe(PCI_HEADER_TYPE_NORMAL, PCI_CLASS_NONE, 0, PCI_BAR_COUNT, bars);
    puts("PCI BAR probe: BAR count by header type, decoding, host bridges and the critical section passed");
    return 0;
}

void
spinlock_init(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    (void)lock;
}
