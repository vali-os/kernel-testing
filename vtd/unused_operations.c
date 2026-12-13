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
 * Test stand-ins for the ten backend callbacks that VTDUnitCreate registers.
 * Their real definitions come with slice 5B.5 (docs/iommu-patch-5b.md), which
 * removes this file. The tests of this slice never create an address space,
 * so each stand-in stops the test if it is called.
 */

#include "model.h"

oserr_t VTDSpaceCreate(void* unitContext, void** spaceOut)
{
    (void)unitContext; (void)spaceOut;
    assert(!"unused");
    return OS_EUNKNOWN;
}

void VTDSpaceDestroy(void* unitContext, void* space)
{
    (void)unitContext; (void)space;
    assert(!"unused");
}

oserr_t VTDMappingPrepare(void* space, const DMAIOMMUMappingConfig_t* config, void** mappingOut)
{
    (void)space; (void)config; (void)mappingOut;
    assert(!"unused");
    return OS_EUNKNOWN;
}

oserr_t VTDMappingInstall(void* space, void* mapping, uint64_t timeoutNs)
{
    (void)space; (void)mapping; (void)timeoutNs;
    assert(!"unused");
    return OS_EUNKNOWN;
}

oserr_t VTDMappingRemove(void* space, void* mapping, uint64_t timeoutNs)
{
    (void)space; (void)mapping; (void)timeoutNs;
    assert(!"unused");
    return OS_EUNKNOWN;
}

void VTDMappingDestroy(void* space, void* mapping)
{
    (void)space; (void)mapping;
    assert(!"unused");
}

oserr_t VTDHardwareIDsPrepare(void* space, const uint32_t* hardwareIDs, uint32_t hardwareIDCount,
                              void** connectionOut)
{
    (void)space; (void)hardwareIDs; (void)hardwareIDCount; (void)connectionOut;
    assert(!"unused");
    return OS_EUNKNOWN;
}

oserr_t VTDHardwareIDsConnect(void* space, void* connection, uint64_t timeoutNs)
{
    (void)space; (void)connection; (void)timeoutNs;
    assert(!"unused");
    return OS_EUNKNOWN;
}

oserr_t VTDHardwareIDsDisconnect(void* space, void* connection, uint64_t timeoutNs)
{
    (void)space; (void)connection; (void)timeoutNs;
    assert(!"unused");
    return OS_EUNKNOWN;
}

void VTDHardwareIDsDestroy(void* space, void* connection)
{
    (void)space; (void)connection;
    assert(!"unused");
}
