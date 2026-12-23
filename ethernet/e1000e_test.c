// Host tests for the e1000e driver (modules/eth/e1000e): the family table and
// the manifest, the reset, the MAC address, the chip fixes, PHY access through
// MDIC, the link, the PCIe power saving, creation, teardown and its retries, and
// the module entry points with two cards. The tests of the rings are in
// e1000e_rings_test.c and those of the interrupt in e1000e_interrupt_test.c. What
// only the I217, I218 and I219 have is in e1000e_pch_test.c. The whole driver and
// the common MDIO and PHY code are the real files, and e1000e_model.c models the
// cards.

#include "e1000e_model.h"

// Family table and manifest.
static void
TestFamilies(const char* manifestPath)
{
    FILE*                manifest = fopen(manifestPath, "r");
    bool                 inVendors = false;
    bool                 inIntel = false;
    bool                 listed[0x10000] = { false };
    char                 line[256];
    int                  known = 0;
    const E1000eFamily_t* family;
    const E1000eFamily_t* const families[] = {
        &g_e1000eFamily82574, &g_e1000eFamilyLpt, &g_e1000eFamilyLptLp, &g_e1000eFamilySpt,
        &g_e1000eFamilyCnp, &g_e1000eFamilyTgp, &g_e1000eFamilyAdp, &g_e1000eFamilyMtp
    };

    CHECK(manifest != NULL);
    while (fgets(line, sizeof(line), manifest)) {
        char*         item = line + strspn(line, " ");
        unsigned long id;
        char*         end;

        if (!strncmp(item, "vendors:", 8)) {
            inVendors = true;
        }
        if (!inVendors || strncmp(item, "- ", 2)) {
            continue;
        }
        id = strtoul(item + 2, &end, 16);
        if (*end == ':') {
            inIntel = id == 0x8086;
            CHECK(inIntel);
        } else {
            CHECK(inIntel && id < 0x10000 && !listed[id]);
            listed[id] = true;
        }
    }
    fclose(manifest);

    // The manifest, the table of the driver and the table of the model hold the
    // same IDs, and each ID has the family of its generation.
    for (uint32_t id = 0; id < 0x10000; id++) {
        family = E1000eFamilyFind(0x8086, id);
        CHECK((family != NULL) == listed[id]);
        CHECK(E1000eFamilyFind(0x1af4, id) == NULL);
        known += listed[id];
    }
    for (int i = 0; i < PRODUCT_COUNT; i++) {
        CHECK(E1000eFamilyFind(0x8086, g_productTable[i].Id) == families[g_productTable[i].Level]);
    }
    CHECK(known == PRODUCT_COUNT);
    CHECK(g_e1000eFamily82574.PhyAddress == 1 && g_e1000eFamily82574.PhyId == PHY_ID_82574);
}

static void
CheckFixes(struct Card* card)
{
    // Each fix is there, and the other bits of the register are unchanged.
    CHECK(*Reg(card, TXDCTL) == (BIT(24) | BIT(22) | BIT(16) | BIT(3)));
    CHECK(*Reg(card, TXDCTL1) == *Reg(card, TXDCTL));
    CHECK(*Reg(card, TARC0) == (BIT(26) | BIT(3)));
    // Bit 28 tells the firmware of the card that a driver is loaded.
    CHECK(*Reg(card, CTRL_EXT) == (BIT(28) | BIT(22) | BIT(3)));
    CHECK(*Reg(card, GCR) == (BIT(22) | BIT(27) | BIT(3)));
    CHECK(*Reg(card, GCR2) == (BIT(0) | BIT(3)));
    // Bit 29 is a fix. SLU is on, and forced modes and pause frames are off.
    CHECK(*Reg(card, CTRL) == (BIT(6) | BIT(0)));
    // At least 50 us between two interrupts: 195 * 256 ns.
    CHECK(*Reg(card, ITR) == 195);
}

static void
TestCreate(void)
{
    E1000eController_t controller = { 0 };
    struct Card*       card = &g_cards[0];
    BusDevice_t        device;
    const uint8_t      mac[] = { 0x52, 0x54, 0x00, 0x01, 0x07, 0x02 };

    ResetModel();
    device = Describe(card);
    CHECK(E1000eControllerCreate(&controller, &device) == OS_EOK);
    CHECK(controller.State == E1000E_STATE_READY && controller.Hardware == E1000E_HARDWARE_IDENTIFIED);
    CHECK(!memcmp(controller.Mac, mac, sizeof(mac)));
    CHECK(g_errors == 0 && g_warnings == 0);
    CHECK(Logged("e1000e 7: device 0x10d3 is an 82574L/82583V, STATUS=0x"));
    CHECK(Logged("e1000e 7: MAC address 52:54:00:01:07:02"));
    CHECK(Logged("e1000e 7: PHY 0x01410cb1 at address 1"));

    // One reset, made with the PHY access flag. Causes that the reset left
    // are cleared, and the flag is free again.
    CHECK(card->Resets == 1 && card->FlagHeldAtReset);
    CHECK(card->ImcAfterReset == 1 && card->IcrAfterReset == 1);
    CHECK(!(*Reg(card, EXTCNF_CTRL) & BIT(5)));
    CheckFixes(card);

    // The reset of the chip leaves the PHY alone, so the PHY gets its own.
    CHECK(card->PhySoftwareResets == 1);

    // The PHY advertises every mode without pause, and 1000 Mbit/s with full
    // duplex only. The card may do DMA, but both engines are still off.
    CHECK(card->Phy[4] == 0x01E1 && card->Phy[9] == 0x0200 && card->Phy[0] == 0x1200);
    CHECK(card->Prepares == 1 && card->Starts == 1 && card->Common != NULL && card->Rings == NULL);
    CHECK(!(*Reg(card, RCTL) & BIT(1)) && !(*Reg(card, TCTL) & BIT(1)));

    // The interrupt is ready, and every cause is off until the queues run.
    CHECK(controller.Interrupt.State == E1000E_INTERRUPT_ENABLED && card->Delivering && *Reg(card, IMS) == 0);
    CHECK(Logged("e1000e 7: using an MSI interrupt"));

    // A controller is only created once.
    CHECK(E1000eControllerCreate(&controller, &device) == OS_EBUSY);

    // The teardown resets the card once more and leaves the PHY alone.
    DestroyAndCheck(&controller, card);
    CHECK(card->Resets == 2 && card->Stops == 1 && !card->PhyIsolatedOrDown);
    CHECK(!(*Reg(card, CTRL_EXT) & BIT(28)) && !strcmp(card->Events, "interrupt cleanup close stop unmap"));
    CheckNoEvents();
}

static void
TestDevice(void)
{
    static const struct {
        enum Failure     Failure;
        oserr_t          Status;
        enum E1000eState State;
    } cases[] = {
        { FailPrepare,    OS_EDEVFAULT, E1000E_STATE_NEW },
        { FailResources,  OS_EDEVFAULT, E1000E_STATE_PREPARED },
        { FailMissingBar, OS_ENOENT,    E1000E_STATE_PREPARED },
        { FailMap,        OS_EDEVFAULT, E1000E_STATE_PREPARED }
    };
    // The steps that publish the adapter, and what the teardown then releases.
    static const struct {
        enum Failure Failure;
        oserr_t      Status;
        const char*  Events;
    } publishCases[] = {
        { FailDmaOpen,  OS_EPERMISSIONS, "stop unmap" },
        { FailStart,    OS_EDEVFAULT,    "interrupt close stop unmap" },
        { FailRegister, OS_EOOM,         "interrupt close stop unmap" }
    };
    E1000eController_t controller;
    struct Card*       card = &g_cards[0];
    BusDevice_t        device;

    // An unknown device is refused with one line, before it is touched.
    ResetModel();
    card->ProductId = 0x100E;
    CHECK(CreateWith(&controller, &device, card) == OS_ENOTSUPPORTED);
    CHECK(controller.State == E1000E_STATE_NEW && card->Prepares == 0);
    CHECK(g_errors == 1 && Logged("0x8086:0x100e is not supported"));
    DestroyAndCheck(&controller, card);
    CHECK(card->Stops == 0);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ResetModel();
        g_failure = cases[i].Failure;
        CHECK(CreateWith(&controller, &device, card) == cases[i].Status);
        CHECK(controller.State == cases[i].State && g_errors == 1);

        // Stopping the prepared device can fail, and is tried again.
        if (controller.State == E1000E_STATE_PREPARED) {
            g_failure = FailStop;
            CHECK(E1000eControllerDestroy(&controller) == OS_EBUSY);
            CHECK(controller.State == E1000E_STATE_PREPARED);
        }
        g_failure = FailNone;
        DestroyAndCheck(&controller, card);
        CHECK(g_writes == 0);
    }

    for (size_t i = 0; i < sizeof(publishCases) / sizeof(publishCases[0]); i++) {
        ResetModel();
        g_failure = publishCases[i].Failure;
        CHECK(CreateWith(&controller, &device, card) == publishCases[i].Status);
        CHECK(controller.State == E1000E_STATE_MAPPED && g_errors == 1);
        g_failure = FailNone;
        DestroyAndCheck(&controller, card);
        CHECK(!strcmp(card->Events, publishCases[i].Events) && card->Resets == 2);
    }

    // BAR0 must be a memory window of 128 KiB.
    ResetModel();
    g_window.Access.Memory.Length = WINDOW_SIZE - 1;
    CHECK(CreateWith(&controller, &device, card) == OS_ENOTSUPPORTED && card->Maps == 0);
    DestroyAndCheck(&controller, card);
    ResetModel();
    g_window.Type = DeviceIoPortBased;
    CHECK(CreateWith(&controller, &device, card) == OS_ENOTSUPPORTED && card->Maps == 0);
    DestroyAndCheck(&controller, card);

    // A card that reads as all ones is refused before any write, also by the
    // teardown.
    ResetModel();
    card->Gone = true;
    CHECK(CreateWith(&controller, &device, card) == OS_EDEVFAULT);
    CHECK(controller.State == E1000E_STATE_MAPPED && Logged("does not answer"));
    DestroyAndCheck(&controller, card);
    CHECK(g_writes == 0 && g_configs == 0);
}

static void
TestAddress(void)
{
    static const struct {
        uint32_t Low;
        uint32_t High;
        bool     Valid;
    } cases[] = {
        { 0x00000000, 0x80000000, false },
        { 0xFFFFFFFF, 0x8000FFFF, false },
        { 0x00000001, 0x80000200, false },
        { 0x005E0001, 0x80000000, false },
        { 0x00000000, 0x80000100, true },
        { 0x00000002, 0x80000000, true },
        { 0x01000000, 0x80000000, true }
    };
    E1000eController_t controller;
    struct Card*       card = &g_cards[0];
    BusDevice_t        device;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ResetModel();
        card->NvmLow = cases[i].Low;
        card->NvmHigh = cases[i].High;
        CHECK(CreateWith(&controller, &device, card) == (cases[i].Valid ? OS_EOK : OS_ENOENT));
        CHECK(Logged("no usable MAC address") == !cases[i].Valid);
        if (!cases[i].Valid) {
            // Nothing is invented, and the PHY was not set up.
            CHECK(!(controller.Mac[0] | controller.Mac[1] | controller.Mac[2] | controller.Mac[5]));
            CHECK(card->Transactions == 0 && controller.State == E1000E_STATE_MAPPED);
        }
        DestroyAndCheck(&controller, card);
    }
}

static void
TestReset(void)
{
    E1000eController_t controller;
    struct Card*       card = &g_cards[0];
    BusDevice_t        device;
    uint64_t           start;

    // The settings are never loaded. The reset gives up after 20 ms.
    ResetModel();
    card->StuckResets = 1;
    CHECK(CreateWith(&controller, &device, card) == OS_ETIMEOUT);
    CHECK(Logged("did not load its settings within 20000 us") && controller.State == E1000E_STATE_MAPPED);
    // The PHY access flag is given back right after the reset.
    CHECK(card->ImcAfterReset == 0 && !(*Reg(card, EXTCNF_CTRL) & BIT(5)));
    DestroyAndCheck(&controller, card);
    CHECK(card->Resets == 2);

    // The reset bit stays set, or an engine is still on afterwards.
    for (int i = 0; i < 3; i++) {
        ResetModel();
        card->ResetNeverEnds = i == 0;
        card->ReceiverStaysOn = i == 1;
        card->TransmitterStaysOn = i == 2;
        CHECK(CreateWith(&controller, &device, card) == OS_EDEVFAULT);
        CHECK(Logged("is not stopped after the reset") && card->Transactions == 0);

        // The teardown cannot stop the card either, and releases nothing.
        CHECK(E1000eControllerDestroy(&controller) == OS_EDEVFAULT);
        CHECK(controller.State == E1000E_STATE_STOPPING && card->Mapped && card->Prepared);
        card->ResetNeverEnds = card->ReceiverStaysOn = card->TransmitterStaysOn = false;
        DestroyAndCheck(&controller, card);
    }

    // Open DMA requests are waited for 80 ms and then logged. The reset
    // happens anyway.
    ResetModel();
    card->DmaStuck = true;
    start = g_time;
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    CHECK(g_warnings == 1 && Logged("DMA requests are still open after 80000 us"));
    CHECK(g_time - start >= 90000 && card->Resets == 1);
    DestroyAndCheck(&controller, card);

    // The firmware holds the PHY for a while. The driver waits for the flag.
    ResetModel();
    card->FlagRefusals = 9;
    CHECK(CreateWith(&controller, &device, card) == OS_EOK && card->FlagHeldAtReset && g_warnings == 0);
    DestroyAndCheck(&controller, card);

    // The firmware never lets go. The reset happens without the flag, and the
    // PHY setup then succeeds or fails on its own.
    ResetModel();
    card->FlagRefusals = 10;
    CHECK(CreateWith(&controller, &device, card) == OS_EOK && !card->FlagHeldAtReset);
    CHECK(card->Resets == 1 && Logged("resetting without the PHY access flag"));
    DestroyAndCheck(&controller, card);
    ResetModel();
    card->FlagRefusals = 100;
    CHECK(CreateWith(&controller, &device, card) == OS_ETIMEOUT);
    CHECK(card->FlagRequests == 20 && card->Transactions == 0 && Logged("was not granted after 10 tries"));
    CHECK(!(*Reg(card, EXTCNF_CTRL) & BIT(5)));
    DestroyAndCheck(&controller, card);
}

static void
TestPhyAccess(void)
{
    E1000eController_t controller;
    struct Card*       card = &g_cards[0];
    BusDevice_t        device;
    uint16_t           value = 0x1234;
    uint64_t           start;
    unsigned           transactions;

    ResetModel();
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    transactions = card->Transactions;

    // Values pass through unchanged in both directions, and only the wanted
    // register changes.
    card->Phy[17] = 0xA5C3;
    CHECK(MdioRead(&controller.Bus, 17, &value) == OS_EOK && value == 0xA5C3);
    CHECK(MdioWrite(&controller.Bus, 31, 0xFFFF) == OS_EOK && card->Phy[31] == 0xFFFF);
    CHECK(card->Phy[17] == 0xA5C3 && card->Phy[30] == 0);
    CHECK(card->Transactions == transactions + 2);

    // A PHY that never answers. The wait is bounded, the flag is given back
    // and the caller's value is unchanged.
    value = 0x1234;
    card->MdicStuck = true;
    start = g_time;
    CHECK(MdioRead(&controller.Bus, 2, &value) == OS_ETIMEOUT && value == 0x1234);
    CHECK(g_time - start >= 100000 && g_time - start < 110000);
    CHECK(!(*Reg(card, EXTCNF_CTRL) & BIT(5)));
    CHECK(MdioWrite(&controller.Bus, 2, 0) == OS_ETIMEOUT);
    card->MdicStuck = false;

    // The error bit, and an answer for another register.
    card->MdicErrorAt = card->Transactions + 1;
    CHECK(MdioRead(&controller.Bus, 2, &value) == OS_EDEVFAULT && value == 0x1234);
    CHECK(!(*Reg(card, EXTCNF_CTRL) & BIT(5)));
    card->MdicErrorAt = card->Transactions + 1;
    CHECK(MdioWrite(&controller.Bus, 9, 0) == OS_EDEVFAULT);
    card->MdicErrorAt = 0;
    card->MdicWrongRegisterAt = card->Transactions + 1;
    CHECK(MdioRead(&controller.Bus, 2, &value) == OS_EDEVFAULT && value == 0x1234);
    card->MdicWrongRegisterAt = 0;

    // A transaction that worked is still an error when the flag cannot be
    // given back: flag, MDIC, flag.
    g_failWrite = g_writes + 3;
    CHECK(MdioRead(&controller.Bus, 2, &value) == OS_EDEVFAULT && g_failedOffset == EXTCNF_CTRL);
    g_failWrite = 0;
    DestroyAndCheck(&controller, card);

    // Another PHY is logged and used through the standard registers.
    ResetModel();
    card->Phy[3] = 0x0CB0;
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    CHECK(g_warnings == 1 && Logged("PHY 0x01410cb0 at address 1") && Logged("not the expected 0x01410cb1"));
    DestroyAndCheck(&controller, card);

    // No PHY answers.
    ResetModel();
    card->Phy[2] = card->Phy[3] = 0xFFFF;
    CHECK(CreateWith(&controller, &device, card) == OS_ENOENT && controller.State == E1000E_STATE_MAPPED);
    DestroyAndCheck(&controller, card);
}

static oserr_t
UpdateLink(E1000eController_t* controller)
{
    struct PhyLink link;
    oserr_t        status;

    memset(&link, 0xFF, sizeof(link));
    status = E1000eLinkUpdate(&controller->Adapter, &link);
    if (status == OS_EOK) {
        CHECK(!memcmp(&link, &controller->Link.Current, sizeof(link)));
        CHECK(E1000eLinkIsUp(controller) == (link.Carrier != 0));
    } else {
        CHECK(!E1000eLinkIsUp(controller));
    }
    return status;
}

static void
TestLink(void)
{
    static const struct {
        uint32_t    Bits;
        uint32_t    Speed;
        int         FullDuplex;
        const char* Text;
    } cases[] = {
        { BIT(1),                            10,   0, "link up at 10 Mbit/s, half duplex" },
        { BIT(1) | BIT(0),                   10,   1, "link up at 10 Mbit/s, full duplex" },
        { BIT(1) | BIT(6),                   100,  0, "link up at 100 Mbit/s, half duplex" },
        { BIT(1) | BIT(6) | BIT(0),          100,  1, "link up at 100 Mbit/s, full duplex" },
        { BIT(1) | BIT(7),                   1000, 0, "link up at 1000 Mbit/s, half duplex" },
        { BIT(1) | BIT(7) | BIT(0),          1000, 1, "link up at 1000 Mbit/s, full duplex" },
        { BIT(1) | BIT(7) | BIT(6) | BIT(0), 1000, 1, "link up at 1000 Mbit/s, full duplex" }
    };
    E1000eController_t controller;
    struct Card*       card = &g_cards[0];
    struct PhyLink     link;
    BusDevice_t        device;

    ResetModel();
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        card->LinkBits = cases[i].Bits;
        memset(&link, 0xFF, sizeof(link));
        CHECK(E1000eLinkRead(&controller, &link) == OS_EOK);
        CHECK(link.Carrier == 1 && link.Speed == cases[i].Speed && link.FullDuplex == cases[i].FullDuplex);

        // A change is logged once.
        controller.Link.State = E1000E_LINK_UNREAD;
        ClearLog();
        CHECK(UpdateLink(&controller) == OS_EOK);
        CHECK(Logged(cases[i].Text) && controller.Link.State == E1000E_LINK_KNOWN);
        ClearLog();
        CHECK(UpdateLink(&controller) == OS_EOK);
        CHECK(g_log[0] == 0);
    }

    // Speed and duplex are ignored while the link is down.
    card->LinkBits = BIT(0) | BIT(7);
    memset(&link, 0xFF, sizeof(link));
    CHECK(E1000eLinkRead(&controller, &link) == OS_EOK);
    CHECK(link.Carrier == 0 && link.Speed == 0 && link.FullDuplex == 0);
    CHECK(UpdateLink(&controller) == OS_EOK);
    CHECK(!strcmp(g_log, "e1000e 7: link down\n") && controller.Link.Current.Carrier == 0);

    // A card that is gone gives no link. That is logged once, and the card
    // is read every 10 seconds instead of every second.
    CHECK(E1000eLinkPollInterval(&controller) == 1000);
    card->Gone = true;
    memset(&link, 0xFF, sizeof(link));
    CHECK(E1000eLinkRead(&controller, &link) == OS_EDEVFAULT && link.Carrier == 0 && link.Speed == 0);
    ClearLog();
    CHECK(UpdateLink(&controller) == OS_EDEVFAULT);
    CHECK(g_errors == 1 && controller.Link.State == E1000E_LINK_LOST);
    CHECK(E1000eLinkPollInterval(&controller) == 10000);
    CHECK(UpdateLink(&controller) == OS_EDEVFAULT);
    CHECK(g_errors == 1);

    // It comes back.
    card->Gone = false;
    ClearLog();
    CHECK(UpdateLink(&controller) == OS_EOK);
    CHECK(g_warnings == 1 && Logged("answers register reads again") && Logged("link down"));
    CHECK(E1000eLinkPollInterval(&controller) == 1000);
    DestroyAndCheck(&controller, card);
}

// A family whose step after a link change fails until told otherwise.
static oserr_t  g_stepStatus;
static unsigned g_steps;

static oserr_t
LinkStep(
    E1000eController_t*   controller,
    const struct PhyLink* link)
{
    CHECK(link->Carrier && link->Speed == 1000);
    g_steps++;
    return g_stepStatus;
}

static void
TestLinkStep(void)
{
    E1000eFamily_t     family = g_e1000eFamily82574;
    E1000eController_t controller;
    struct Card*       card = &g_cards[0];
    BusDevice_t        device;

    ResetModel();
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    family.LinkChanged = LinkStep;
    controller.Family = &family;
    g_stepStatus = OS_EDEVFAULT;
    ClearLog();

    // The link is not reported while the step fails, and the step runs again.
    CHECK(UpdateLink(&controller) == OS_EDEVFAULT);
    CHECK(UpdateLink(&controller) == OS_EDEVFAULT);
    CHECK(g_steps == 2 && g_errors == 2 && !Logged("link up"));
    g_stepStatus = OS_EOK;
    CHECK(UpdateLink(&controller) == OS_EOK);
    CHECK(g_steps == 3 && Logged("link up at 1000 Mbit/s, full duplex"));

    // Without a change the step does not run.
    CHECK(UpdateLink(&controller) == OS_EOK);
    CHECK(g_steps == 3);

    // UpdateLink checks that a link that cannot be read does not count as up.
    card->Gone = true;
    CHECK(UpdateLink(&controller) == OS_EDEVFAULT);
    card->Gone = false;
    DestroyAndCheck(&controller, card);
}

static void
TestPowerSaving(void)
{
    E1000eController_t controller;
    struct Card*       card = &g_cards[0];
    BusDevice_t        device;

    // Only the two ASPM bits change. The three walks end at the third
    // capability: status, pointer, three capabilities, read, write, read.
    ResetModel();
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    CHECK(GetConfig16(card, LINK_CONTROL) == 0x0040 && g_configWrites == 1 && g_configs == 8);
    CHECK(Logged("turned ASPM off (L0s was on, L1 was on)"));
    DestroyAndCheck(&controller, card);

    // Each bit alone.
    ResetModel();
    SetConfig16(card, LINK_CONTROL, 0x0142);
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    CHECK(GetConfig16(card, LINK_CONTROL) == 0x0140 && Logged("(L0s was off, L1 was on)"));
    DestroyAndCheck(&controller, card);
    ResetModel();
    SetConfig16(card, LINK_CONTROL, 0x0141);
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    CHECK(GetConfig16(card, LINK_CONTROL) == 0x0140 && Logged("(L0s was on, L1 was off)"));
    DestroyAndCheck(&controller, card);

    // Already off: no write and no line.
    ResetModel();
    SetConfig16(card, LINK_CONTROL, 0x0040);
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    CHECK(g_configWrites == 0 && !Logged("ASPM") && g_warnings == 0);
    DestroyAndCheck(&controller, card);

    // Every configuration access can fail. Each failure is logged and the
    // card still comes up.
    for (unsigned i = 1; i <= 8; i++) {
        ResetModel();
        g_failConfig = i;
        CHECK(CreateWith(&controller, &device, card) == OS_EOK);
        CHECK(g_warnings >= 1 && g_configs == i && !Logged("turned ASPM off"));
        CHECK(g_configWrites == (i == 8 ? 1U : 0U));
        DestroyAndCheck(&controller, card);
    }

    // The write is accepted but changes nothing.
    ResetModel();
    g_configWriteIgnored = true;
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    CHECK(g_warnings == 1 && Logged("ASPM is still on, Link Control reads 0x0043"));
    DestroyAndCheck(&controller, card);

    // No capability list, no PCI Express capability, and a list that loops.
    ResetModel();
    SetConfig16(card, 0x06, 0);
    CHECK(CreateWith(&controller, &device, card) == OS_EOK && g_configs == 1 && Logged("no PCI capabilities"));
    DestroyAndCheck(&controller, card);
    ResetModel();
    SetConfig16(card, CAP_MSI, 0x0005);
    CHECK(CreateWith(&controller, &device, card) == OS_EOK && g_configs == 4);
    CHECK(Logged("no PCI Express capability") && g_configWrites == 0);
    DestroyAndCheck(&controller, card);
    ResetModel();
    SetConfig16(card, CAP_MSI, CAP_POWER << 8 | 0x05);
    CHECK(CreateWith(&controller, &device, card) == OS_EOK && g_configs == 2 + 48);
    CHECK(Logged("no PCI Express capability") && g_configWrites == 0);
    DestroyAndCheck(&controller, card);
}

// Fail every register write and every wait of the creation in turn, then
// every one of the teardown.
static void
TestEveryFailure(void)
{
    E1000eController_t controller;
    struct Card*       card = &g_cards[0];
    BusDevice_t        device;
    unsigned           createWrites, createWaits, destroyWrites, destroyWaits;
    unsigned           tolerated = 0;
    oserr_t            status;

    ResetModel();
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    createWrites = g_writes;
    createWaits = g_waits;
    g_writes = g_waits = 0;
    DestroyAndCheck(&controller, card);
    destroyWrites = g_writes;
    destroyWaits = g_waits;
    CHECK(createWrites > 20 && createWaits > 10 && destroyWrites > 5 && destroyWaits > 5);

    for (unsigned i = 1; i <= createWrites; i++) {
        ResetModel();
        g_failWrite = i;
        status = CreateWith(&controller, &device, card);
        if (g_failedOffset == EXTCNF_CTRL && card->Resets == 1 && !card->FlagHeldAtReset) {
            // The reset goes on without the flag.
            CHECK(status == OS_EOK && Logged("resetting without the PHY access flag"));
            tolerated++;
        } else {
            CHECK(status == OS_EDEVFAULT && controller.State == E1000E_STATE_MAPPED);
        }
        CHECK(g_errors >= 1);
        DestroyAndCheck(&controller, card);
    }
    CHECK(tolerated == 1);

    for (unsigned i = 1; i <= createWaits; i++) {
        ResetModel();
        g_failWait = i;
        CHECK(CreateWith(&controller, &device, card) == OS_EDEVFAULT);
        CHECK(controller.State == E1000E_STATE_MAPPED && g_errors >= 1);
        g_failWait = 0;
        DestroyAndCheck(&controller, card);
    }

    for (unsigned i = 1; i <= destroyWrites; i++) {
        ResetModel();
        CHECK(CreateWith(&controller, &device, card) == OS_EOK);
        g_failWrite = g_writes + i;
        status = E1000eControllerDestroy(&controller);
        if (status != OS_EOK) {
            CHECK(controller.State == E1000E_STATE_STOPPING && card->Prepared && card->Mapped);
        } else {
            CHECK(g_failedOffset == EXTCNF_CTRL && (g_failedValue & BIT(5)));
        }
        DestroyAndCheck(&controller, card);
    }

    for (unsigned i = 1; i <= destroyWaits; i++) {
        ResetModel();
        CHECK(CreateWith(&controller, &device, card) == OS_EOK);
        g_failWait = g_waits + i;
        CHECK(E1000eControllerDestroy(&controller) == OS_EDEVFAULT);
        CHECK(controller.State == E1000E_STATE_STOPPING && card->Prepared && card->Mapped);
        g_failWait = 0;
        DestroyAndCheck(&controller, card);
    }

    // Without a working job sleep the hardware still gets its time.
    ResetModel();
    g_sleepFails = true;
    CHECK(CreateWith(&controller, &device, card) == OS_EOK && g_stalls > 0);
    DestroyAndCheck(&controller, card);
}

static void
TestTeardown(void)
{
    E1000eController_t controller;
    struct Card*       card = &g_cards[0];
    BusDevice_t        device;
    unsigned           resets;

    // Each stage that fails is tried again from there, and stages that are
    // done do not run twice.
    ResetModel();
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    card->StuckResets = 1;
    CHECK(E1000eControllerDestroy(&controller) == OS_ETIMEOUT);
    CHECK(controller.State == E1000E_STATE_STOPPING && card->Stops == 0);
    g_failure = FailStop;
    CHECK(E1000eControllerDestroy(&controller) == OS_EBUSY);
    CHECK(controller.State == E1000E_STATE_STOPPED && card->Mapped);
    resets = card->Resets;
    g_failure = FailUnmap;
    CHECK(E1000eControllerDestroy(&controller) == OS_EBUSY);
    CHECK(controller.State == E1000E_STATE_UNMAPPING && card->Resets == resets && card->Stops == 2);
    g_failure = FailNone;
    DestroyAndCheck(&controller, card);
    CHECK(card->Resets == resets && card->Stops == 2 && card->Unmaps == 1);

    // Destroying it again changes nothing.
    CHECK(E1000eControllerDestroy(&controller) == OS_EOK && card->Stops == 2);
}

static void
TestRetries(void)
{
    static const uint32_t waits[] = { 1000, 2000, 4000, 8000, 16000, 30000, 30000 };
    E1000eController_t    controller;
    struct Card*          card = &g_cards[0];
    BusDevice_t           device;
    uint64_t              next;
    unsigned              resets;

    ResetModel();
    CHECK(CreateWith(&controller, &device, card) == OS_EOK);
    card->StuckResets = 7;
    CHECK(E1000eControllerShutdown(&controller) == OS_ETIMEOUT);
    for (size_t i = 0; i < 7; i++) {
        CHECK(controller.Teardown.Failures == i + 1);
        next = controller.Teardown.NextAttempt;
        CHECK(next == g_time / 1000 + waits[i]);

        // Nothing happens before the time, and one attempt after it.
        resets = card->Resets;
        g_time = next * 1000 - 1;
        E1000eControllerProcess(&controller);
        CHECK(card->Resets == resets);
        g_time = next * 1000;
        E1000eControllerProcess(&controller);
        CHECK(card->Resets == resets + 1);
    }
    CHECK(controller.State == E1000E_STATE_DESTROYED && Logged("teardown finished after 7 failed attempts"));
    CHECK(controller.Teardown.Failures == 0);
}

// Module entry points, with both cards.
static void
TestModule(void)
{
    struct gracht_message message = { 0 };
    struct ioset_event    event = { .events = IOSETSYN };
    struct sys_device     description;
    BusDevice_t           device;

    ResetModel();
    CHECK(OnLoad() == OS_EOK && g_worker != NULL);
    CHECK(OnEvent(&event) == OS_ENOENT);

    // Only a PCI device is taken.
    device = Describe(&g_cards[0]);
    device.Type = BusTypeGeneric;
    CHECK(to_sys_device(&device.Base, &description) == OS_EOK);
    ctt_driver_register_device_invocation(NULL, &description);
    description.content_type = SYS_DEVICE_CONTENT_PLATFORM;
    ctt_driver_register_device_invocation(NULL, &description);
    description.content_type = SYS_DEVICE_CONTENT_BUS;
    sys_device_destroy(&description);
    CHECK(g_cards[0].Prepares == 0 && g_errors == 1 && Logged("is not a PCI device"));

    // An allocation that fails leaves nothing behind.
    g_failCalloc = 1;
    Register(&g_cards[0]);
    CHECK(g_cards[0].Prepares == 0 && Logged("allocating the controller failed"));

    // Without a card the worker makes longer pauses.
    Run(1);
    CHECK(g_periodCount == 1 && g_periods[0] == 100000);

    // Two cards, each with its own address and link.
    ClearLog();
    Register(&g_cards[0]);
    Register(&g_cards[1]);
    CHECK(Logged("e1000e 7: MAC address 52:54:00:01:07:02") && Logged("e1000e 8: MAC address 52:54:00:01:08:02"));
    CHECK(g_errors == 0 && g_warnings == 0);
    Register(&g_cards[0]);
    CHECK(g_cards[0].Prepares == 1 && Logged("e1000e 7: the device is already registered"));

    // The link is read on the first pass and then once a second, every pass
    // is 100 ms long, and a change on one card does not touch the other.
    ClearLog();
    g_cards[1].LinkBits = BIT(1) | BIT(6);
    Run(1);
    CHECK(Logged("e1000e 7: link up at 1000 Mbit/s, full duplex"));
    CHECK(Logged("e1000e 8: link up at 100 Mbit/s, half duplex"));
    CHECK(g_periodCount == 1 && g_periods[0] == 100000);
    ClearLog();
    g_cards[1].LinkBits = 0;
    Run(9);
    CHECK(g_log[0] == 0);
    Run(1);
    CHECK(!strcmp(g_log, "e1000e 8: link down\n"));
    CHECK(g_cards[0].Common->Link.Carrier == 1 && g_cards[1].Common->Link.Carrier == 0);

    // Each published adapter offers the netadapter protocol, and no other
    // device does.
    ctt_driver_get_device_protocols_invocation(&message, 9);
    CHECK(g_protocolEvents == 0);
    ctt_driver_get_device_protocols_invocation(&message, 8);
    CHECK(g_protocolEvents == 1 && g_protocolDevice == 8 && !g_locked);
    ctt_driver_ioctl_invocation(NULL, 7, 0, NULL, 0);

    // Unloading keeps trying until both cards are stopped, once a second. A
    // card that fails does not keep the other from being stopped.
    ClearLog();
    g_periodCount = 0;
    g_cards[0].StuckResets = 25;
    OnUnload();
    CHECK(g_cards[0].Resets == 27 && g_cards[1].Resets == 2);
    CHECK(g_cards[1].StoppedAt + 20000000 < g_cards[0].StoppedAt);
    CHECK(!g_cards[0].Prepared && !g_cards[0].Mapped && !g_cards[1].Prepared && !g_cards[1].Mapped);
    CheckNoEvents();
    CHECK(g_periodCount == 25 && g_periods[0] == 1000000 && g_periods[24] == 1000000);
    CHECK(Logged("waiting for the cards to stop") && Logged("after 11 attempts") && Logged("after 21 attempts"));
    CHECK(!Logged("after 12 attempts") && Logged("teardown finished after 25 failed attempts"));
}

static void
TestModuleFailures(void)
{
    struct gracht_message message = { 0 };
    struct Card*          card = &g_cards[0];

    // A failed creation is cleaned up at once, and the device can come back.
    ResetModel();
    CHECK(OnLoad() == OS_EOK);
    card->NvmLow = card->NvmHigh = 0;
    Register(card);
    CHECK(!card->Prepared && !card->Mapped && Logged("setting up the device failed"));
    card->NvmLow = 2;
    ClearLog();
    Register(card);
    CHECK(card->Mapped && g_errors == 0);
    OnUnload();

    // If the cleanup fails too, the worker finishes it later. The other card
    // keeps working meanwhile, and the list survives the removal.
    ResetModel();
    CHECK(OnLoad() == OS_EOK);
    card->StuckResets = 3;
    Register(card);
    Register(&g_cards[1]);
    CHECK(card->Mapped && card->Resets == 2);
    Run(5);
    CHECK(card->Resets == 2 && Logged("e1000e 8: link up at 1000 Mbit/s, full duplex"));
    Run(400);
    CHECK(card->Resets == 4 && !card->Mapped && !card->Prepared && g_cards[1].Mapped);
    CHECK(Logged("e1000e 7: teardown finished after 2 failed attempts"));
    Register(card);
    CHECK(card->Mapped);
    OnUnload();
    CHECK(!card->Mapped && !g_cards[1].Mapped);

    // An adapter that is not published any more offers no protocol, also while
    // its card cannot be stopped.
    ResetModel();
    CHECK(OnLoad() == OS_EOK);
    card->ProductId = 0x100E;
    g_protocolEvents = 0;
    Register(card);
    ctt_driver_get_device_protocols_invocation(&message, 7);
    CHECK(g_protocolEvents == 0);
    OnUnload();

    // Without any way to wait, the worker ends instead of spinning.
    ResetModel();
    CHECK(OnLoad() == OS_EOK);
    g_sleepFails = g_stallFails = true;
    g_passes = 10;
    g_worker(NULL, (void*)1);
    CHECK(g_passes == 9 && Logged("the poll worker cannot wait"));
    g_sleepFails = g_stallFails = false;
    OnUnload();
}

int
main(int argc, char** argv)
{
    // A build that limits the interrupt modes only checks which one is used.
    if (argc == 2 && !strcmp(argv[1], "modes")) {
        TestInterruptModes();
        puts("e1000e interrupt mode test passed");
        return 0;
    }

    // The mainboard chips. An I219 and an I217 are used, as the first I219 has most
    // of the special steps. This is a run of its own, because the tests of the rings
    // leave a lost card in the module.
    if (argc == 2 && !strcmp(argv[1], "pch")) {
        TestPch();
        g_products[0] = 0x15B7;
        g_products[1] = 0x153A;
        TestInterrupts();
        TestRings();
        TestChecksums();
        puts("e1000e tests for the I217, I218 and I219 passed");
        return 0;
    }

    CHECK(argc == 2);
    TestFamilies(argv[1]);
    TestCreate();
    TestDevice();
    TestAddress();
    TestReset();
    TestPhyAccess();
    TestLink();
    TestLinkStep();
    TestPowerSaving();
    TestEveryFailure();
    TestTeardown();
    TestRetries();
    TestModule();
    TestModuleFailures();
    TestInterrupts();
    TestRings();
    TestChecksums();
    puts("e1000e tests passed");
    return 0;
}
