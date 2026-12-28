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
 */

// The x86 answer of FirmwareDmaQuery for a PCI segment: no IOMMU unit is
// started, so every root gets direct, coherent DMA without a limit.
#include "../../kernel/arch/x86/firmware/acpi/acpi-pci.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    OSFirmwareDmaRoute_t route;

    assert(ArchAcpiGetPciSegmentDma(7, NULL) == OS_EINVALPARAMS);
    memset(&route, 0xa5, sizeof(route));
    assert(ArchAcpiGetPciSegmentDma(7, &route) == OS_EOK);
    assert(route.Status == OS_EOK && route.Flags == ACPI_PCI_DMA_DIRECT);
    assert(route.TableCoherent == 1 && route.AddressLimit == UINT64_MAX);
    assert(route.Reserved == 0);
    puts("ACPI PCI x86 DMA policy: PASS");
    return 0;
}
