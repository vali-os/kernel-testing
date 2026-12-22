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
 * Host test of the brcm-soc module (modules/platform/brcm-soc): the HDMI dvp
 * block (dvp.c) through device.c, service.c and main.c, the block table that
 * picks a block by its compatible, and the GPIO block next to it. The
 * module's sources run against a model of the dvp and GIO registers and a
 * fake deviced.
 */

#include "brcm_soc_test.inc"

// Setup maps the range, asks for the parent rate, registers the reset and
// clock contracts and enables both kinds. No register is read or written.
static void
TestDvpSetup(void)
{
    static const enum EventKind setup[] = {
        EvPrepare, EvAcquire, EvParentRate, EvProtocol, EvProtocol, EvEnable
    };
    static const enum EventKind teardown[] = { EvDisable, EvRelease, EvStop };

    __Reset();
    __Register(DVP_ID);
    CHECK(g_host.Devices.head != NULL);
    CHECK(__EventsAre(setup, sizeof(setup) / sizeof(setup[0])));
    CHECK(g_reads == 0 && g_writes == 0);
    CHECK(g_enableKinds[0] == (DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK));
    CHECK(g_protocolIds[0] == ctt_driver_server_protocol.id);
    // The host registers the contracts in the order of the kind bits.
    CHECK(g_protocolIds[1] == ctt_clock_server_protocol.id);
    CHECK(g_protocolIds[2] == ctt_reset_server_protocol.id);

    // Teardown touches no register either.
    g_eventCount = 0;
    __Unload(DVP_ID);
    CHECK(__EventsAre(teardown, sizeof(teardown) / sizeof(teardown[0])));
    CHECK(g_reads == 0 && g_writes == 0);

    // A window shorter than 0x0c bytes is refused before it is mapped.
    __Reset();
    g_dvpLength = 0x0bU;
    __Register(DVP_ID);
    CHECK(g_host.Devices.head == NULL && g_enableKinds[0] == 0);
    for (uint32_t i = 0; i < g_eventCount; i++) {
        CHECK(g_events[i] != EvAcquire);
    }

    // Exactly 0x0c bytes are enough.
    __Reset();
    g_dvpLength = 0x0cU;
    __Register(DVP_ID);
    CHECK(g_host.Devices.head != NULL && g_enableKinds[0] != 0);
    __Unload(DVP_ID);

    // A window that is not memory is refused.
    __Reset();
    g_dvpType = DeviceIoPortBased;
    __Register(DVP_ID);
    CHECK(g_host.Devices.head == NULL && g_enableKinds[0] == 0);
    printf("dvp setup and teardown touch no register: passed\n");
}

// A parent clock without a rate leaves the block with its reset lines only.
static void
TestDvpParent(void)
{
    uint64_t value;

    __Reset();
    g_parentStatus = OS_ENOENT;
    __Register(DVP_ID);
    CHECK(g_enableKinds[0] == DEVICE_CONTROLLER_RESET);
    CHECK(__ClockSet(DVP_ID, 0, 1) == OS_EINVALPARAMS);
    CHECK(__ClockGet(DVP_ID, 0, &value) == OS_EINVALPARAMS);
    CHECK(__ClockRate(DVP_ID, 0, &value) == OS_EINVALPARAMS);
    CHECK(g_reads == 0 && g_writes == 0);
    CHECK(__Reset_(DVP_ID, 0, 0) == OS_EOK);
    __Unload(DVP_ID);

    __Reset();
    g_parentRate = 0;
    __Register(DVP_ID);
    CHECK(g_enableKinds[0] == DEVICE_CONTROLLER_RESET);
    CHECK(__ClockSet(DVP_ID, 1, 1) == OS_EINVALPARAMS);
    __Unload(DVP_ID);
    printf("dvp parent clock without a rate serves the reset lines only: passed\n");
}

// Reset line n is bit n of 0x04. assert sets it, deassert clears it, and no
// other bit changes. Each switch is one read and one write.
static void
TestDvpResets(void)
{
    __Reset();
    __Register(DVP_ID);
    for (uint32_t line = 0; line < MODEL_RESET_COUNT; line++) {
        g_dvpRegs[1] = 0xffffffffU;
        g_dvpRegs[2] = 0x5aU;
        g_reads = 0;
        g_writes = 0;
        CHECK(__Reset_(DVP_ID, line, 0) == OS_EOK);
        CHECK(g_dvpRegs[1] == (0xffffffffU & ~(1U << line)) && g_dvpRegs[2] == 0x5aU);
        CHECK(g_reads == 1 && g_writes == 1);

        g_dvpRegs[1] = 0;
        CHECK(__Reset_(DVP_ID, line, 1) == OS_EOK);
        CHECK(g_dvpRegs[1] == (1U << line) && g_dvpRegs[2] == 0x5aU);
    }

    // A line the block does not have touches nothing.
    g_reads = 0;
    g_writes = 0;
    CHECK(__Reset_(DVP_ID, MODEL_RESET_COUNT, 0) == OS_EINVALPARAMS);
    CHECK(__Reset_(DVP_ID, MODEL_RESET_COUNT, 1) == OS_EINVALPARAMS);
    CHECK(g_reads == 0 && g_writes == 0);

    // A failed write is the answer.
    g_failWriteArmed = 1;
    CHECK(__Reset_(DVP_ID, 2, 1) == OS_EDEVFAULT);
    __Unload(DVP_ID);
    printf("dvp reset lines: passed\n");
}

// Clock 0 is bit 3 and clock 1 is bit 4 of 0x08. A set bit stops the clock.
// The rate is the parent rate, and the rate cannot be raised.
static void
TestDvpClocks(void)
{
    static const uint32_t bits[MODEL_CLOCK_COUNT] = { 3U, 4U };
    uint64_t              value;

    __Reset();
    __Register(DVP_ID);
    for (uint32_t clock = 0; clock < MODEL_CLOCK_COUNT; clock++) {
        g_dvpRegs[1] = 0x3fU;
        g_dvpRegs[2] = 0xffffffffU;
        g_reads = 0;
        g_writes = 0;
        CHECK(__ClockGet(DVP_ID, clock, &value) == OS_EOK && value == 0);
        CHECK(__ClockSet(DVP_ID, clock, 1) == OS_EOK);
        CHECK(g_dvpRegs[2] == (0xffffffffU & ~(1U << bits[clock])) && g_dvpRegs[1] == 0x3fU);
        CHECK(g_reads == 2 && g_writes == 1);
        CHECK(__ClockGet(DVP_ID, clock, &value) == OS_EOK && value == 1);

        g_dvpRegs[2] = 0;
        CHECK(__ClockSet(DVP_ID, clock, 0) == OS_EOK);
        CHECK(g_dvpRegs[2] == (1U << bits[clock]));
    }

    // The rate is read without a register access.
    g_reads = 0;
    g_writes = 0;
    CHECK(__ClockRate(DVP_ID, 0, &value) == OS_EOK && value == PARENT_RATE);
    CHECK(__ClockRate(DVP_ID, 1, &value) == OS_EOK && value == PARENT_RATE);
    // A minimum the parent rate meets is answered with the parent rate. A
    // higher one cannot be met, and 0 asks for nothing.
    value = 0;
    CHECK(__ClockMinRate(DVP_ID, 0, 1, &value) == OS_EOK && value == PARENT_RATE);
    value = 0;
    CHECK(__ClockMinRate(DVP_ID, 1, PARENT_RATE, &value) == OS_EOK && value == PARENT_RATE);
    value = 0;
    CHECK(__ClockMinRate(DVP_ID, 1, PARENT_RATE + 1U, &value) == OS_ENOTSUPPORTED && value == 0);
    CHECK(__ClockMinRate(DVP_ID, 0, 0, &value) == OS_EINVALPARAMS && value == 0);

    // A clock the block does not have touches nothing.
    CHECK(__ClockSet(DVP_ID, MODEL_CLOCK_COUNT, 1) == OS_EINVALPARAMS);
    CHECK(__ClockGet(DVP_ID, MODEL_CLOCK_COUNT, &value) == OS_EINVALPARAMS);
    CHECK(__ClockRate(DVP_ID, MODEL_CLOCK_COUNT, &value) == OS_EINVALPARAMS);
    CHECK(__ClockMinRate(DVP_ID, MODEL_CLOCK_COUNT, 1, &value) == OS_EINVALPARAMS);
    CHECK(g_reads == 0 && g_writes == 0);

    g_failWriteArmed = 1;
    CHECK(__ClockSet(DVP_ID, 1, 1) == OS_EDEVFAULT);
    __Unload(DVP_ID);
    printf("dvp clock gates: passed\n");
}

// The block is picked by its compatible. An unknown compatible is refused,
// and a request of the wrong kind for a device is refused without a
// register access. The GPIO block still sets up and serves a line.
static void
TestBlockTable(void)
{
    uint64_t value;

    __Reset();
    __Register(UNKNOWN_ID);
    CHECK(g_host.Devices.head == NULL && g_enableKinds[2] == 0 && g_eventCount == 0);

    __Register(GPIO_ID);
    __Register(DVP_ID);
    CHECK(g_enableKinds[1] == DEVICE_CONTROLLER_GPIO);
    CHECK(g_enableKinds[0] == (DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK));

    // Line 4 of bank 0: DATA (0x04) and IODIR (0x08) of the GIO block. All
    // lines start as inputs.
    g_gioRegs[2] = 0xffffffffU;
    CHECK(__GpioSet(GPIO_ID, 4, 1) == OS_EOK);
    CHECK((g_gioRegs[1] & (1U << 4)) != 0 && (g_gioRegs[2] & (1U << 4)) == 0);

    // The requests that a block of the other kind would answer without a
    // register access come first: line 100 is no line of any GIO block, and
    // a rate read touches no register.
    g_reads = 0;
    g_writes = 0;
    // A block without the table of a contract answers OS_ENOTSUPPORTED.
    CHECK(__GpioSet(DVP_ID, 100, 1) == OS_ENOTSUPPORTED);
    CHECK(__ClockRate(GPIO_ID, 0, &value) == OS_ENOTSUPPORTED);
    CHECK(__GpioSet(DVP_ID, 4, 1) == OS_ENOTSUPPORTED);
    CHECK(__Reset_(GPIO_ID, 0, 1) == OS_ENOTSUPPORTED);
    CHECK(__Reset_(GPIO_ID, 0, 0) == OS_ENOTSUPPORTED);
    CHECK(__ClockSet(GPIO_ID, 0, 1) == OS_ENOTSUPPORTED);
    CHECK(__ClockGet(GPIO_ID, 0, &value) == OS_ENOTSUPPORTED);
    CHECK(__ClockRate(GPIO_ID, 0, &value) == OS_ENOTSUPPORTED);
    CHECK(__ClockMinRate(GPIO_ID, 0, 1, &value) == OS_ENOTSUPPORTED);
    CHECK(__Reset_(UNKNOWN_ID, 0, 1) == OS_ENOENT);
    CHECK(g_reads == 0 && g_writes == 0);

    __Unload(DVP_ID);
    __Unload(GPIO_ID);

    // Every entry of the compatible list counts, not only the first.
    __Register(SECOND_ID);
    CHECK(g_enableKinds[3] == (DEVICE_CONTROLLER_RESET | DEVICE_CONTROLLER_CLOCK));
    __Unload(SECOND_ID);
    printf("block table and request kinds: passed\n");
}

int
main(void)
{
    TestDvpSetup();
    TestDvpParent();
    TestDvpResets();
    TestDvpClocks();
    TestBlockTable();
    OnUnload();
    printf("brcm-soc dvp tests: passed\n");
    return 0;
}
