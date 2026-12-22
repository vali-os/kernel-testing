/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Host test of the pm block of the brcm-soc module
 * (modules/platform/brcm-soc/pm.c) through device.c, service.c and main.c:
 * the V3D power domain and reset of the BCM2711 and BCM2712, against a model
 * of the pm registers and of the BCM2711 bus bridge, and a fake deviced.
 */

#include "brcm_soc_test.inc"

static const uint32_t g_runningGrafx = 0x00a5a5a5U & ~MODEL_V3D_RUN;

// Registers a BCM2711 pm block whose GRAFX register holds other bits that
// must stay as they are.
static void
__Pm2711(void)
{
    __Reset();
    g_pm.PmLength = 0x114U;
    g_pm.PmRegs[MODEL_GRAFX_2711 / 4U] = g_runningGrafx;
    // Both bridge sides are stopped while the GPU is off.
    for (int side = 0; side < 2; side++) {
        g_pm.Control[side] = MODEL_STOP_REQUEST;
        g_pm.Acknowledge[side] = MODEL_STOP_ACKNOWLEDGE;
    }
    __Register(PM2711_ID);
    CHECK(g_host.Devices.head != NULL);
    g_reads = 0;
    g_writes = 0;
}

// Setup maps the "pm" and "rpivid_asb" ranges, never "asb", registers the
// power domain and reset contracts and enables both kinds. No register is
// read or written, and neither is one at teardown.
static void
TestPmSetup(void)
{
    static const enum EventKind setup2711[] = {
        EvPrepare, EvAcquire, EvAcquire, EvProtocol, EvProtocol, EvEnable
    };
    static const enum EventKind setup2712[] = {
        EvPrepare, EvAcquire, EvProtocol, EvProtocol, EvEnable
    };
    static const enum EventKind teardown2711[] = { EvDisable, EvRelease, EvRelease, EvStop };

    __Reset();
    g_pm.PmLength = 0x114U;
    __Register(PM2711_ID);
    CHECK(__EventsAre(setup2711, sizeof(setup2711) / sizeof(setup2711[0])));
    CHECK(g_reads == 0 && g_writes == 0);
    CHECK(g_enableKinds[PM2711_ID - DVP_ID] == (DEVICE_CONTROLLER_POWER_DOMAIN | DEVICE_CONTROLLER_RESET));
    // The host registers the contracts in the order of the kind bits.
    CHECK(g_protocolIds[1] == ctt_reset_server_protocol.id);
    CHECK(g_protocolIds[2] == ctt_power_domain_server_protocol.id);
    g_eventCount = 0;
    __Unload(PM2711_ID);
    CHECK(__EventsAre(teardown2711, sizeof(teardown2711) / sizeof(teardown2711[0])));
    CHECK(g_reads == 0 && g_writes == 0);

    __Reset();
    __Register(PM2712_ID);
    CHECK(__EventsAre(setup2712, sizeof(setup2712) / sizeof(setup2712[0])));
    CHECK(g_reads == 0 && g_writes == 0);
    __Unload(PM2712_ID);

    // The ranges are found by name, not by position.
    __Reset();
    g_pm.PmLength = 0x114U;
    g_pm.RegNamesVariant = 2;
    __Register(PM2711_ID);
    CHECK(g_host.Devices.head != NULL);
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EOK && __PmLogIs("G+ M+ S+"));
    __Unload(PM2711_ID);

    // Without "rpivid_asb", a bridge range shorter than 0x24 bytes (the
    // tree's 0x20 without deviced's fix-up), or a "pm" range that does not
    // reach the GRAFX register, the block is refused before it is mapped.
    __Reset();
    g_pm.RegNamesVariant = 1;
    __Register(PM2711_ID);
    CHECK(g_host.Devices.head == NULL && g_enableKinds[PM2711_ID - DVP_ID] == 0);
    __Reset();
    g_pm.BridgeLength = 0x20U;
    __Register(PM2711_ID);
    CHECK(g_host.Devices.head == NULL);
    __Reset();
    g_pm.PmLength = MODEL_GRAFX_2711;
    __Register(PM2711_ID);
    CHECK(g_host.Devices.head == NULL);
    __Reset();
    g_pm.PmLength = MODEL_GRAFX_2712;
    __Register(PM2712_ID);
    CHECK(g_host.Devices.head == NULL);
    for (uint32_t i = 0; i < g_eventCount; i++) {
        CHECK(g_events[i] != EvAcquire);
    }
    printf("pm setup and teardown touch no register: passed\n");
}

// Power domain 1 changes nothing. Every other domain and reset is refused
// without a register access.
static void
TestPmNumbers(void)
{
    __Pm2711();
    CHECK(__PowerDomain(PM2711_ID, 1, 1) == OS_EOK);
    CHECK(__PowerDomain(PM2711_ID, 1, 0) == OS_EOK);
    CHECK(__PowerDomain(PM2711_ID, 0, 1) == OS_EINVALPARAMS);
    CHECK(__PowerDomain(PM2711_ID, 2, 1) == OS_EINVALPARAMS);
    CHECK(__Reset_(PM2711_ID, 1, 0) == OS_EINVALPARAMS);
    CHECK(__Reset_(PM2711_ID, 1, 1) == OS_EINVALPARAMS);
    CHECK(g_reads == 0 && g_writes == 0 && __PmLogIs(""));
    __Unload(PM2711_ID);
    printf("pm serves power domain 1 and reset 0 only: passed\n");
}

// Deassert of reset 0 powers the GPU on: the bridge identity, then the reset
// bit, the master side, the slave side. Assert powers it off in reverse.
// Every write carries the password, and the other bits of GRAFX stay.
static void
TestPmPower(void)
{
    __Pm2711();
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EOK);
    CHECK(__PmLogIs("G+ M+ S+") && g_pm.WithoutPassword == 0);
    CHECK(g_pm.PmRegs[MODEL_GRAFX_2711 / 4U] == (g_runningGrafx | MODEL_V3D_RUN));
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_EOK);
    CHECK(__PmLogIs("S- M- G-") && g_pm.WithoutPassword == 0);
    CHECK(g_pm.PmRegs[MODEL_GRAFX_2711 / 4U] == g_runningGrafx);
    CHECK(g_pm.Control[0] == MODEL_STOP_REQUEST && g_pm.Control[1] == MODEL_STOP_REQUEST);

    // Again, without a new mapping.
    g_eventCount = 0;
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EOK && __PmLogIs("G+ M+ S+"));
    CHECK(g_eventCount == 0);
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_EOK && __PmLogIs("S- M- G-"));
    __Unload(PM2711_ID);

    // The BCM2712 has no bridge, and its GRAFX register is at 0x304.
    __Reset();
    g_pm.PmRegs[MODEL_GRAFX_2712 / 4U] = g_runningGrafx;
    __Register(PM2712_ID);
    CHECK(__Reset_(PM2712_ID, 0, 0) == OS_EOK && __PmLogIs("G+"));
    CHECK(g_pm.PmRegs[MODEL_GRAFX_2712 / 4U] == (g_runningGrafx | MODEL_V3D_RUN));
    CHECK(g_pm.ControlReads[0] == 0 && g_pm.ControlReads[1] == 0);
    CHECK(__Reset_(PM2712_ID, 0, 1) == OS_EOK && __PmLogIs("G-"));
    CHECK(g_pm.PmRegs[MODEL_GRAFX_2712 / 4U] == g_runningGrafx);
    __Unload(PM2712_ID);
    printf("pm power on and power off: passed\n");
}

// A bridge that does not identify itself (QEMU's raspi4b reads zero) fails
// the power on before anything is written.
static void
TestPmIdentity(void)
{
    __Pm2711();
    g_pm.Identity = 0;
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EDEVFAULT);
    CHECK(g_writes == 0 && __PmLogIs(""));
    g_pm.Identity = MODEL_IDENTITY_VALUE;
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EOK && __PmLogIs("G+ M+ S+"));
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_EOK && __PmLogIs("S- M- G-"));
    __Unload(PM2711_ID);
    printf("pm bridge identity checked before any write: passed\n");
}

// A side that does not answer fails its step after exactly 1000 reads, and
// everything done is undone in reverse, the failed step included.
static void
TestPmTimeouts(void)
{
    // Power on, master side silent once.
    __Pm2711();
    g_pm.SilentWaits[1] = 1;
    g_pm.ControlReads[1] = 0;
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_ETIMEOUT);
    CHECK(__PmLogIs("G+ M+ M- G-"));
    CHECK(g_pm.ControlReads[1] == 1 + MODEL_ACKNOWLEDGE_READS + 1 + 1);
    CHECK(g_pm.PmRegs[MODEL_GRAFX_2711 / 4U] == g_runningGrafx);
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EOK && __PmLogIs("G+ M+ S+"));

    // Power off, slave side silent once: the GPU stays on, and the next
    // power off completes.
    g_pm.SilentWaits[0] = 1;
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_ETIMEOUT);
    CHECK(__PmLogIs("S- S+"));
    CHECK(g_pm.PmRegs[MODEL_GRAFX_2711 / 4U] == (g_runningGrafx | MODEL_V3D_RUN));
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_EOK && __PmLogIs("S- M- G-"));

    // Power on, slave side silent once: the whole power on is undone.
    g_pm.SilentWaits[0] = 1;
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_ETIMEOUT);
    CHECK(__PmLogIs("G+ M+ S+ S- M- G-"));

    // Power off, master side silent once.
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EOK && __PmLogIs("G+ M+ S+"));
    g_pm.SilentWaits[1] = 1;
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_ETIMEOUT);
    CHECK(__PmLogIs("S- M- M+ S+"));
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_EOK && __PmLogIs("S- M- G-"));

    // A failed write is undone too: the reset bit is cleared again.
    g_failWriteArmed = 1;
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EDEVFAULT);
    CHECK(__PmLogIs("G-"));
    CHECK(g_pm.PmRegs[MODEL_GRAFX_2711 / 4U] == g_runningGrafx);
    __Unload(PM2711_ID);
    printf("pm bridge timeouts are undone in full: passed\n");
}

// An undo step that fails as well marks the GPU faulted. Every undo step
// still runs. A faulted GPU is not powered on again until a power off
// completes in full.
static void
TestPmFault(void)
{
    // Power on: the master side does not answer, and does not answer its
    // undo either. The reset bit is still cleared.
    __Pm2711();
    g_pm.SilentWaits[1] = 2;
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_ETIMEOUT);
    CHECK(__PmLogIs("G+ M+ M- G-"));
    CHECK(g_pm.PmRegs[MODEL_GRAFX_2711 / 4U] == g_runningGrafx);
    g_writes = 0;
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EDEVFAULT);
    CHECK(g_writes == 0 && __PmLogIs(""));
    // A power off that completes clears the fault.
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_EOK && __PmLogIs("S- M- G-"));
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EOK && __PmLogIs("G+ M+ S+"));

    // Power off: the slave side does not answer, and does not answer its
    // undo either. The master side and the reset bit stay as they were.
    g_pm.SilentWaits[0] = 2;
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_ETIMEOUT);
    CHECK(__PmLogIs("S- S+"));
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EDEVFAULT && __PmLogIs(""));
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_EOK && __PmLogIs("S- M- G-"));

    // Power off: the master side does not answer twice. The undo of the
    // master side fails, and the slave side is still started again.
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EOK && __PmLogIs("G+ M+ S+"));
    g_pm.SilentWaits[1] = 2;
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_ETIMEOUT);
    CHECK(__PmLogIs("S- M- M+ S+"));
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EDEVFAULT);
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_EOK && __PmLogIs("S- M- G-"));
    __Unload(PM2711_ID);
    printf("pm undo failures fault the GPU until a full power off: passed\n");
}

// A pm request of the wrong kind is refused, and the reset contract reaches
// the pm block and the dvp block apart.
static void
TestPmKinds(void)
{
    __Pm2711();
    __Register(DVP_ID);
    // A block without a power domain table answers OS_ENOTSUPPORTED, a
    // device the driver does not have OS_ENOENT.
    CHECK(__PowerDomain(DVP_ID, 1, 1) == OS_ENOTSUPPORTED);
    CHECK(__PowerDomain(GPIO_ID, 1, 1) == OS_ENOENT);
    g_dvpRegs[1] = 0;
    CHECK(__Reset_(DVP_ID, 0, 1) == OS_EOK && g_dvpRegs[1] == 1U);
    CHECK(__PmLogIs(""));
    CHECK(__Reset_(PM2711_ID, 0, 0) == OS_EOK && __PmLogIs("G+ M+ S+"));
    CHECK(g_dvpRegs[1] == 1U);
    CHECK(__Reset_(PM2711_ID, 0, 1) == OS_EOK && __PmLogIs("S- M- G-"));
    __Unload(DVP_ID);
    __Unload(PM2711_ID);
    printf("pm request kinds: passed\n");
}

int
main(void)
{
    TestPmSetup();
    TestPmNumbers();
    TestPmPower();
    TestPmIdentity();
    TestPmTimeouts();
    TestPmFault();
    TestPmKinds();
    OnUnload();
    printf("brcm-soc pm tests: passed\n");
    return 0;
}
