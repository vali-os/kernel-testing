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

// Exercise the AArch64 table half of the PCI DMA answer
// (ArchAcpiGetPciSegmentDma, which FirmwareDmaQuery calls for a segment)
// through its production code. The VIOT lookup, the IORT catalogue and the
// SMMU units are faked and count their queries. The namespace half (_CCA and
// _DMA) is deviced's, see pci_dma_walk_test.c.
#ifndef ARM64_PCI_DMA_SOURCE
#define ARM64_PCI_DMA_SOURCE "../../kernel/arch/aarch64/iommu/smmu/pci-dma.c"
#endif
#include ARM64_PCI_DMA_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

struct ArmIortCatalogue { unsigned Magic; };
static oserr_t g_viotStatus;
static oserr_t g_catalogueStatus, g_directStatus, g_translatedStatus;
static unsigned g_queries, g_translatedQueries;
static ACPI_TABLE_HEADER g_viot;
static const uint32_t g_segment = 3;

void
LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    (void)level;
    (void)format;
}

static void
__Reset(void)
{
    g_queries = g_translatedQueries = 0;
    g_viotStatus = OS_ENOENT;
    g_catalogueStatus = g_directStatus = OS_EOK;
    g_translatedStatus = OS_ENOTSUPPORTED;
}

// The kernel's table reader keeps tables mapped for good, nothing is released.
oserr_t
AcpiTableFind(const char* name, uint32_t instance, const ACPI_TABLE_HEADER** out)
{
    assert(!strcmp(name, ACPI_SIG_VIOT) && instance == 0);
    if (g_viotStatus != OS_EOK) return g_viotStatus;
    *out = &g_viot;
    return OS_EOK;
}

oserr_t
ArmIortGetCatalogue(const ArmIortCatalogue_t** out)
{
    static const ArmIortCatalogue_t catalogue = {0xcafef00d};

    if (g_catalogueStatus != OS_EOK) return g_catalogueStatus;
    *out = &catalogue;
    return OS_EOK;
}

oserr_t
ArmIortGetPciDirectLimit(const ArmIortCatalogue_t* discovery, uint32_t segment, uint64_t* out)
{
    assert(discovery->Magic == 0xcafef00d && segment == g_segment);
    g_queries++;
    if (g_directStatus != OS_EOK) return g_directStatus;
    *out = 0xffffffffffULL;
    return OS_EOK;
}

oserr_t
ArmSMMUUnitsGetTranslatedPciLimit(uint32_t segment, uint64_t* out)
{
    assert(segment == g_segment && out != NULL);
    g_translatedQueries++;
    if (g_translatedStatus != OS_EOK) return g_translatedStatus;
    *out = 0x3fffffffffULL;
    return OS_EOK;
}

// Asks for the route of the test segment. On OS_EOK the route must be
// coherent, of the kind flags, with the limit of that kind. Otherwise only
// Status is set.
static void
__CheckAnswer(oserr_t expected, uint32_t flags)
{
    OSFirmwareDmaRoute_t route;

    memset(&route, 0xa5, sizeof(route));
    assert(ArchAcpiGetPciSegmentDma(g_segment, &route) == OS_EOK);
    assert(route.Status == (uint32_t)expected);
    if (expected == OS_EOK) {
        assert(route.Flags == flags && route.TableCoherent == 1);
        assert(route.AddressLimit == (flags == ACPI_PCI_DMA_DIRECT ? 0xffffffffffULL : 0x3fffffffffULL));
    } else {
        assert(route.Flags == 0 && route.TableCoherent == 0 && route.AddressLimit == 0);
    }
}

static void
__Check(oserr_t expected)
{
    __CheckAnswer(expected, ACPI_PCI_DMA_DIRECT);
}

static void
__Failures(void)
{
    const oserr_t catalogueErrors[] = {OS_ENOENT, OS_ENOTSUPPORTED, OS_EINVALPARAMS, OS_EOOM, OS_EUNKNOWN};
    OSFirmwareDmaRoute_t route;

    __Reset();
    __Check(OS_EOK);
    assert(g_queries == 1);

    // A VIOT refuses DMA before the IORT is read. A failed VIOT lookup is
    // returned as it is.
    __Reset();
    g_viotStatus = OS_EOK;
    __Check(OS_ENOTSUPPORTED);
    assert(g_queries == 0);
    g_viotStatus = OS_EUNKNOWN;
    __Check(OS_EUNKNOWN);
    g_viotStatus = OS_EOOM;
    __Check(OS_EOOM);
    for (size_t i = 0; i < SIZEOF_ARRAY(catalogueErrors); i++) {
        __Reset();
        g_catalogueStatus = catalogueErrors[i];
        __Check(g_catalogueStatus == OS_ENOENT ? OS_ENOTSUPPORTED : g_catalogueStatus);
    }
    __Reset();
    g_directStatus = OS_ENOTSUPPORTED;
    __Check(OS_ENOTSUPPORTED);
    assert(g_queries == 1);

    // A segment above 16 bits names no root, and asks nothing.
    __Reset();
    memset(&route, 0xa5, sizeof(route));
    assert(ArchAcpiGetPciSegmentDma(0x10000, &route) == OS_EOK);
    assert(route.Status == OS_ENOENT && g_queries == 0);
    assert(ArchAcpiGetPciSegmentDma(g_segment, NULL) == OS_EINVALPARAMS);
    assert(__GetPciDmaPolicy(3, NULL) == OS_EINVALPARAMS);
}

// A root that the IORT refuses for direct DMA is translated when the SMMU
// units accept it. Nothing else may lead to the units query.
static void
__Translated(void)
{
    const oserr_t refusals[] = {OS_ENOENT, OS_ENOTSUPPORTED};

    __Reset();
    g_translatedStatus = OS_EOK;
    __Check(OS_EOK);
    assert(g_translatedQueries == 0);

    g_directStatus = OS_ENOTSUPPORTED;
    __CheckAnswer(OS_EOK, ACPI_PCI_DMA_TRANSLATED);
    assert(g_queries == 2 && g_translatedQueries == 1);
    for (size_t i = 0; i < SIZEOF_ARRAY(refusals); i++) {
        g_translatedStatus = refusals[i];
        __Check(OS_ENOTSUPPORTED);
    }
    assert(g_translatedQueries == 3);

    // Only a refused direct route falls back. Errors are returned as they are.
    g_translatedStatus = OS_EOK;
    g_translatedQueries = 0;
    g_directStatus = OS_EOOM;
    __Check(OS_EOOM);
    g_directStatus = OS_ENOTSUPPORTED;
    g_viotStatus = OS_EOK;
    __Check(OS_ENOTSUPPORTED);
    g_viotStatus = OS_ENOENT;
    g_catalogueStatus = OS_ENOENT;
    __Check(OS_ENOTSUPPORTED);
    assert(g_translatedQueries == 0);
}

// The PCI roots of the Snapdragon X2 Elite laptop: the IORT root states 40
// bits and sends every requester ID to the SMMUv3, so the IORT refuses direct
// DMA and the answer depends on a started SMMU unit: translated in the SMMU
// build, refused without it.
static void
__LaptopRoots(void)
{
    __Reset();
    g_directStatus = OS_ENOTSUPPORTED;
    g_translatedStatus = OS_EOK;
    __CheckAnswer(OS_EOK, ACPI_PCI_DMA_TRANSLATED);
    assert(g_queries == 1 && g_translatedQueries == 1);
}

int
main(void)
{
    __Failures();
    __Translated();
    __LaptopRoots();
    puts("ACPI PCI DMA policy: PASS");
    return 0;
}
