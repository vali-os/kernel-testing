/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The power step (services/deviced/bus/pci/power.h) and the search for a driver, for the
 * tests that build publish.c. The step itself is tested in pci_power_test.c. A test sets
 * Check to look at the state of the function when the step is asked for.
 */

#include <bus/pci/power.h>
#include <drivers.h>

static struct {
    unsigned int                Calls;
    oserr_t                     Status;
    void                      (*Check)(PciDevice_t* device);
    // No driver takes a function while this is set.
    int                         NoDriver;
    unsigned int                Searches;
    struct DriverIdentification Identification;
} g_powerFake;

oserr_t
PciPowerOn(PciDevice_t* device)
{
    g_powerFake.Calls++;
    if (g_powerFake.Check != NULL) {
        g_powerFake.Check(device);
    }
    return g_powerFake.Status;
}

int
DmDriverAnyMatches(const struct DriverIdentification* identification)
{
    g_powerFake.Searches++;
    g_powerFake.Identification = *identification;
    return !g_powerFake.NoDriver;
}
