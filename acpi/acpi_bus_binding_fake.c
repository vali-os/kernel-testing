/**
 * Copyright 2026, Philip Meulengracht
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
 * The publication calls of stage B3 (driver binding) for acpi_bus_test.c,
 * whose fake device registry has the calls of B1 and B2. Each call checks
 * the order of the publication group and prints one line the runner reads:
 *   allow id=N      the bus marked device N for binding
 *   prepare-dma     the bus asked for the DMA routes of the group
 *   enable-binding  the bus enabled binding for the group
 * Linked by acpi_bus_test.py (testing/acpi/acpi_bus_b3.py).
 */

#include <bus/acpi/bus.h>
#include <core/publication.h>
#include <assert.h>
#include <stdio.h>

void TestPciEnableAtPublication(void);

oserr_t
DmPublicationAllowBinding(
    struct DmPublicationGroup* group,
    uuid_t                     deviceId)
{
    // Only a collecting group can mark a device, as in core/publication.c.
    assert(group != NULL && deviceId != UUID_INVALID);
    assert(group->State == DmPublicationCollecting);
    printf("allow id=%u\n", deviceId);
    fflush(stdout);
    return OS_EOK;
}

oserr_t
DmPublicationPrepareDma(
    struct DmPublicationGroup* group)
{
    // The routes are registered after the group is finished.
    assert(group != NULL && DmPublicationIsFinished(group));
    // The waits are decided. The driver of a PCI function may enable a controller now.
    TestPciEnableAtPublication();
    assert(!AcpiBusBindingIsEnabled());
    group->State = DmPublicationDmaReady;
    printf("prepare-dma\n");
    fflush(stdout);
    return OS_EOK;
}

oserr_t
DmPublicationEnableBinding(
    struct DmPublicationGroup* group)
{
    // Drivers bind only once every route is registered.
    assert(group != NULL && group->State == DmPublicationDmaReady);
    printf("enable-binding\n");
    fflush(stdout);
    return OS_EOK;
}
