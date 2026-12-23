// Tests of the e1000e driver for the mainboard chips I217, I218 and I219: making
// the PHY reachable, the PHY access flag, PHY pages, the reset with its PHY, the
// chip fixes, the steps after a link change, emptying the rings before a reset,
// memory errors, and every register write and wait failing once. Runs as part of
// e1000e_test.c, against the model in e1000e_model.c. The tests of the rings, the
// interrupt and the checksums run for these chips as well.
//
// No such chip was at hand. The model and these tests come from the same reading
// of Linux 6.12 as the driver.

#include "e1000e_model.h"
#include "../../modules/eth/e1000e/family-pch-phy.h"

static const uint8_t g_broadcast[] = { 255, 255, 255, 255, 255, 255 };

static E1000eController_t g_controller;
static BusDevice_t        g_device;

// One device ID for each generation.
static const uint16_t g_ids[] = { 0, 0x153A, 0x155A, 0x156F, 0x15BD, 0x15FB, 0x1A1E, 0x550A };

// A card of one generation, not set up yet.
static struct Card*
NewCard(enum Level level)
{
    g_products[0] = g_ids[level];
    ResetModel();
    CHECK(g_cards[0].Pch.Level == level);
    return &g_cards[0];
}

static oserr_t
Create(struct Card* card)
{
    return CreateWith(&g_controller, &g_device, card);
}

static bool
FlagFree(struct Card* card)
{
    return !(*Reg(card, EXTCNF_CTRL) & BIT(5));
}

// A card that is set up, and has its queues running and its link read.
static struct Card*
NewRunningCard(enum Level level)
{
    struct Card* card = NewCard(level);

    CHECK(Create(card) == OS_EOK && Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Link.Carrier == 1);
    ClearLog();
    return card;
}

// The register values that Linux writes, for each generation.
static void
CheckFixes(struct Card* card)
{
    enum Level level = card->Pch.Level;

    CHECK(*Reg(card, CTRL_EXT) == (BIT(28) | BIT(22) | BIT(20) | BIT(17) | BIT(3)));
    CHECK(*Reg(card, TXDCTL) == (0x0141001FU | BIT(8)) && *Reg(card, TXDCTL1) == *Reg(card, TXDCTL));
    CHECK(*Reg(card, TARC0) == (0x0D800000U | BIT(3) | (level == LevelSpt ? BIT(29) : BIT(28))));
    CHECK(*Reg(card, TARC1) == (BIT(30) | BIT(26) | BIT(24) | BIT(3)));
    CHECK(*Reg(card, RFCTL) == (BIT(7) | BIT(6) | BIT(3)));
    CHECK(*Reg(card, PBECCSTS) == (BIT(20) | BIT(16)));
    CHECK(*Reg(card, GCR) == 0xFFFFFFC0U);
    CHECK(*Reg(card, KABGTXD) == (0x00050000U | BIT(2)));
    // Memory error handling and SLU on, forced modes and pause frames off.
    CHECK(*Reg(card, CTRL) == (BIT(29) | BIT(19) | BIT(17) | BIT(6) | BIT(0)));
    CHECK(*Reg(card, IOSFPC) == (level == LevelSpt ? BIT(16) | BIT(2) : BIT(2)));
    CHECK(*Reg(card, FFLT_DBG) == (level >= LevelTgp ? BIT(12) | BIT(2) : BIT(2)));
    CHECK(*Reg(card, ITR) == 195);
}

static void
TestCreate(void)
{
    static const char* names[] = {
        "", "I217 or I218 (Lynx Point)", "I218 (Lynx Point LP)", "I219 (Sunrise Point)", "I219 (Cannon Point)",
        "I219 (Tiger Point)", "I219 (Alder Point)", "I219 (Meteor Point)"
    };
    const uint8_t mac[] = { 0x52, 0x54, 0x00, 0x01, 0x07, 0x02 };
    struct Card*  card;
    struct Pch*   pch;
    char          text[128];

    for (enum Level level = LevelLpt; level <= LevelMtp; level++) {
        card = NewCard(level);
        pch = &card->Pch;
        CHECK(Create(card) == OS_EOK && g_controller.State == E1000E_STATE_READY);

        // One warning, that nobody has tried this chip yet.
        CHECK(g_errors == 0 && g_warnings == 1);
        snprintf(text, sizeof(text), "e1000e 7: the driver has not been tested on hardware with an %s yet",
            names[level]);
        CHECK(Logged(text));
        snprintf(text, sizeof(text), "e1000e 7: device 0x%04x is an %s, STATUS=0x", card->ProductId, names[level]);
        CHECK(Logged(text) && Logged("e1000e 7: PHY 0x015400a4 at address 2") && !Logged("NVM"));
        CHECK(!memcmp(g_controller.Mac, mac, sizeof(mac)) && !card->PhyIsolatedOrDown);

        // The PHY alone is reset once, and once more by the chips with an ultra low
        // power state, after a power cycle. Then follows one reset of the whole
        // chip, with the PHY reserved.
        CHECK(pch->PowerCycles == (level == LevelLpt ? 0U : 1U) && pch->PhyResets == (level == LevelLpt ? 2U : 3U));
        CHECK(pch->UlpEnds == (level == LevelLpt ? 0U : 1U));
        CHECK(card->Resets == 1 && pch->MacResets == 0 && card->FlagHeldAtReset && FlagFree(card));
        CHECK(card->ImcAfterReset == 1 && card->IcrAfterReset == 1);
        CHECK((pch->ExtcnfAtPhyReset & BIT(7)) && !(pch->Fextnvm7AtPhyReset & BIT(5)));
        CHECK(pch->PbaAtReset == 26);
        CHECK(pch->Fextnvm11AtReset == (level >= LevelSpt ? BIT(20) | BIT(13) : BIT(20)));
        // The firmware's ring registers are asked for, and no leftovers were there.
        CHECK(pch->ConfigReads == (level >= LevelSpt ? 1U : 0U) && pch->Flushes == 0);
        CheckFixes(card);

        // The copper setup, the advertisement without pause, and no wake by the
        // host. The settings from the NVM are not asked for.
        CHECK(card->Phy[22] == 0x8C01 && card->Phy[18] == 0x0401);
        CHECK(card->Phy[4] == 0x01E1 && card->Phy[9] == 0x0200 && card->Phy[0] == 0x1200);
        CHECK(pch->HIGH(769, 17) == 0x0001 && pch->HIGH(768, 25) == 0x0045 && pch->HIGH(768, 26) == 0x0155);
        CHECK(pch->HIGH(768, 30) == 0 && pch->HIGH(769, 16) == 0x0003);
        CHECK(g_controller.PhyState == E1000E_PHY_PREPARED);
        CHECK(g_controller.Link.State == E1000E_LINK_UNREAD);
        // Both marks of the PHY reset are cleared.
        CHECK(pch->InitDoneCleared && !pch->PhyResetSeen);

        // A start resets the chip and its PHY again, and sets up both.
        CHECK(Prepare(&g_controller) == OS_EOK && card->Resets == 2 && pch->PhyResets == (level == LevelLpt ? 3U : 4U));
        CheckFixes(card);
        CHECK(card->Phy[22] == 0x8C01 && card->Phy[4] == 0x01E1 && card->Phy[0] == 0x1200 && card->Negotiated);
        // The multicast filter has 32 registers. What follows it is untouched.
        for (int i = 0; i < 128; i++) {
            CHECK(*Reg(card, MTA + i * 4) == (i < 32 ? 0U : 0xC3C3C3C3U));
        }

        // The last reset includes the PHY. It is never isolated or powered down.
        DestroyAndCheck(&g_controller, card);
        CHECK(card->Resets == 3 && pch->MacResets == 0 && !card->PhyIsolatedOrDown);
        CHECK(!(*Reg(card, CTRL_EXT) & BIT(28)) && FlagFree(card));
        CheckNoEvents();
    }
}

static void
TestFlag(void)
{
    struct Card* card;
    uint64_t     start;
    uint16_t     value = 0x1234;

    // Somebody still has the flag. It is waited for up to 100 ms, and only then
    // asked for. The I217 needs no other step before it.
    card = NewCard(LevelLpt);
    card->Pch.FlagFreeAt = g_time + 99000;
    CHECK(Create(card) == OS_EOK && g_warnings == 1);
    DestroyAndCheck(&g_controller, card);
    card = NewCard(LevelLpt);
    card->Pch.FlagFreeAt = g_time + 101000;
    start = g_time;
    CHECK(Create(card) == OS_ETIMEOUT && card->FlagRequests == 0 && g_time - start == 100000);
    CHECK(card->Transactions == 0 && g_errors == 1);
    CHECK(Logged("the management engine did not let the driver use the PHY"));
    DestroyAndCheck(&g_controller, card);

    // The ME lets the driver wait. After a second the driver takes the request
    // back and gives the card up with one error line. The teardown stops the MAC
    // and leaves the PHY alone, without asking for the flag again.
    card = NewCard(LevelLpt);
    card->Pch.FlagGrantedAt = g_time + 999000;
    CHECK(Create(card) == OS_EOK && g_warnings == 1);
    DestroyAndCheck(&g_controller, card);
    card = NewCard(LevelLpt);
    card->Pch.FlagGrantedAt = UINT64_MAX;
    start = g_time;
    CHECK(Create(card) == OS_ETIMEOUT && card->FlagRequests == 1 && g_time - start == 1000000);
    CHECK(FlagFree(card) && card->Transactions == 0 && card->Resets == 0 && g_controller.State == E1000E_STATE_MAPPED);
    CHECK(g_errors == 1 && g_warnings == 1 && g_controller.PhyState == E1000E_PHY_UNPREPARED);
    DestroyAndCheck(&g_controller, card);
    CHECK(card->Resets == 1 && card->Pch.MacResets == 1 && card->Pch.PhyResets == 0 && card->FlagRequests == 1);
    CHECK(g_errors == 1 && g_warnings == 1 && card->Pch.PowerCycles == 0);

    // A running card: the reset goes on without the flag, as the card has to stop.
    // The next start fails while the ME has the PHY, and works again afterwards.
    card = NewRunningCard(LevelLpt);
    card->Pch.FlagGrantedAt = UINT64_MAX;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && !card->FlagHeldAtReset);
    CHECK(Logged("resetting without the PHY access flag") && Logged("writing the PHY settings after the reset failed"));
    CHECK(Logged("the link may read as down") && FlagFree(card));
    CHECK(Prepare(&g_controller) == OS_ETIMEOUT && g_controller.Queues.State == E1000E_QUEUES_STOPPED);
    card->Pch.FlagGrantedAt = 0;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);

    // A flag that is lost during an access is named, and not written.
    ClearLog();
    CHECK(E1000ePchPhyLock(&g_controller) == OS_EOK);
    *Reg(card, EXTCNF_CTRL) &= ~BIT(5);
    card->Writes = 0;
    CHECK(E1000ePchPhyUnlock(&g_controller) == OS_EOK && card->Writes == 0 && g_warnings == 1);

    // The first error counts: the one of the access before the one of the unlock.
    CHECK(E1000ePchPhyLock(&g_controller) == OS_EOK);
    CHECK(E1000ePchPhyUnlockAfter(&g_controller, OS_ENOENT) == OS_ENOENT && FlagFree(card));
    CHECK(E1000ePchPhyLock(&g_controller) == OS_EOK);
    g_failWrite = g_writes + 1;
    CHECK(E1000ePchPhyUnlockAfter(&g_controller, OS_EOK) == OS_EDEVFAULT);
    g_failWrite = 0;
    CHECK(E1000ePchPhyUnlock(&g_controller) == OS_EOK);

    // The common PHY code reserves the PHY for each access, and gives it back after
    // a failed one too.
    card->MdicErrorAt = card->Transactions + 1;
    CHECK(MdioRead(&g_controller.Bus, 2, &value) == OS_EDEVFAULT && value == 0x1234 && FlagFree(card));
    card->MdicErrorAt = card->Transactions + 1;
    CHECK(MdioWrite(&g_controller.Bus, 9, 0x0200) == OS_EDEVFAULT && FlagFree(card));
    CHECK(MdioRead(&g_controller.Bus, 2, &value) == OS_EOK && value == 0x0154);
    DestroyAndCheck(&g_controller, card);
}

static void
TestPages(void)
{
    static const struct {
        unsigned Page;
        unsigned Number;
        uint16_t Select;
    } cases[] = {
        // Page 768 is selected as page 0.
        { 768, 25, 0x0000 }, { 769, 23, 0x6020 }, { 770, 17, 0x6040 }, { 772, 28, 0x6080 },
        { 776, 20, 0x6100 }, { 779, 31 - 15, 0x6160 }
    };
    struct Card* card = NewRunningCard(LevelTgp);
    struct Pch*  pch = &card->Pch;
    uint16_t     value;
    uint32_t     reg;
    unsigned     transactions;
    uint64_t     start;

    // Each access selects its page first. The model checks the PHY address.
    CHECK(E1000ePchPhyLock(&g_controller) == OS_EOK);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reg = E1000E_PCH_PHY_REGISTER(cases[i].Page, cases[i].Number);
        pch->High[cases[i].Page - 768][cases[i].Number] = (uint16_t)(0x4A00 + i);
        pch->PageSelect = 0xFFFF;
        transactions = card->Transactions;
        CHECK(E1000ePchPhyRead(&g_controller, reg, &value) == OS_EOK && value == 0x4A00 + i);
        CHECK(pch->PageSelect == cases[i].Select && card->Transactions == transactions + 2);
    }
    CHECK(E1000ePchPhyModify(&g_controller, E1000E_PCH_PHY_REGISTER(772U, 28U), 0x0001, 0x0100) == OS_EOK);
    CHECK(pch->HIGH(772, 28) == 0x4B02);
    CHECK(E1000ePchPhyWrite(&g_controller, E1000E_PCH_PHY_REGISTER(0U, 22U), 0x8C05) == OS_EOK);
    CHECK(card->Phy[22] == 0x8C05 && pch->PageSelect == 0);

    // A page that cannot be selected ends the access.
    transactions = card->Transactions;
    card->MdicErrorAt = transactions + 1;
    CHECK(E1000ePchPhyWrite(&g_controller, E1000E_PCH_PHY_REGISTER(776U, 20U), 0) == OS_EDEVFAULT);
    CHECK(card->Transactions == transactions + 1 && pch->HIGH(776, 20) == 0x4A04);
    CHECK(E1000ePchPhyUnlock(&g_controller) == OS_EOK);

    // The standard registers need no page, and every write reaches the PHY.
    transactions = card->Transactions;
    CHECK(MdioRead(&g_controller.Bus, 3, &value) == OS_EOK && value == 0x00A4);
    CHECK(card->Transactions == transactions + 1);
    CHECK(MdioWrite(&g_controller.Bus, 0, 0x1000) == OS_EOK && card->Phy[0] == 0x1000);
    CHECK(card->Transactions == transactions + 2);
    CHECK(MdioWrite(&g_controller.Bus, 4, 0x8001) == OS_EOK && card->Phy[4] == 0x8001);
    DestroyAndCheck(&g_controller, card);

    // Meteor Point tries a transaction three times, 10 ms apart, and logs only the
    // last failure. Earlier chips try once.
    card = NewRunningCard(LevelMtp);
    card->MdicErrorAt = card->Transactions + 1;
    card->MdicErrorCount = 2;
    start = g_time;
    CHECK(MdioRead(&g_controller.Bus, 2, &value) == OS_EOK && value == 0x0154 && g_errors == 0);
    CHECK(g_time - start >= 20000 && g_time - start < 25000);
    card->MdicErrorAt = card->Transactions + 1;
    card->MdicErrorCount = 3;
    transactions = card->Transactions;
    CHECK(MdioRead(&g_controller.Bus, 2, &value) == OS_EDEVFAULT && g_errors == 1);
    CHECK(card->Transactions == transactions + 3);
    DestroyAndCheck(&g_controller, card);
    card = NewRunningCard(LevelAdp);
    card->MdicErrorAt = card->Transactions + 1;
    CHECK(MdioRead(&g_controller.Bus, 2, &value) == OS_EDEVFAULT && g_errors == 1);
    DestroyAndCheck(&g_controller, card);
}

static void
TestReach(void)
{
    struct Card* card;

    // The PHY uses the SMBus. The MAC switches to it, and then both go back to PCIe.
    card = NewCard(LevelLpt);
    card->Pch.Smbus = true;
    CHECK(Create(card) == OS_EOK && card->Pch.PowerCycles == 0 && !card->Pch.Smbus);
    CHECK(g_errors == 0 && g_warnings == 1 && !(*Reg(card, CTRL_EXT) & BIT(11)));
    CHECK(!card->Pch.SmbusAtPhyReset);
    DestroyAndCheck(&g_controller, card);

    // With an active ME the driver does not change the choice of the PHY. The model
    // checks that. The reset puts both on PCIe.
    card = NewCard(LevelLpt);
    card->Pch.Smbus = card->Pch.Firmware = true;
    CHECK(Create(card) == OS_EOK && card->Pch.PowerCycles == 0 && !(*Reg(card, CTRL_EXT) & BIT(11)));
    DestroyAndCheck(&g_controller, card);

    // Only a power cycle helps, with the end of the cycle reported or not.
    for (int i = 0; i < 2; i++) {
        card = NewCard(LevelLpt);
        card->Pch.NeedsPowerCycle = true;
        card->Pch.NoCycleDone = i;
        CHECK(Create(card) == OS_EOK && card->Pch.PowerCycles == 1);
        CHECK(g_errors == 0 && Logged("switching its power off and on"));
        DestroyAndCheck(&g_controller, card);
    }

    // The ME forbids it.
    card = NewCard(LevelLpt);
    card->Pch.NeedsPowerCycle = true;
    card->Pch.ResetAllowedAt = UINT64_MAX;
    CHECK(Create(card) == OS_EBUSY && card->Pch.PowerCycles == 0 && g_errors == 1 && FlagFree(card));
    CHECK(Logged("the management engine forbids a reset of the PHY"));
    DestroyAndCheck(&g_controller, card);
    CHECK(card->Pch.MacResets == 1 && card->Pch.PhyResets == 0);

    // Nothing helps. No setting is written to the PHY.
    card = NewCard(LevelLpt);
    card->Pch.Dead = true;
    CHECK(Create(card) == OS_EDEVFAULT && card->Pch.PowerCycles == 1 && card->Resets == 0);
    CHECK(g_errors == 1 && Logged("the PHY does not answer") && FlagFree(card));
    CHECK(!(*Reg(card, CTRL_EXT) & BIT(11)));
    DestroyAndCheck(&g_controller, card);
    CHECK(card->Pch.MacResets == 1);

    // The identifier makes sense only in the slow mode, or never. The slow mode ends
    // with the reset, and is not turned on for a PHY that does not need it, which
    // TestCreate checks.
    card = NewCard(LevelLpt);
    card->Pch.NeedsSlowMode = true;
    CHECK(Create(card) == OS_EOK && card->Pch.PowerCycles == 0 && g_warnings == 1);
    DestroyAndCheck(&g_controller, card);
    card = NewCard(LevelLpt);
    card->Pch.NoIdentifier = true;
    CHECK(Create(card) == OS_ENOTSUPPORTED && g_errors == 1 && card->Resets == 0);
    CHECK((card->Pch.HIGH(769, 16) & 0x0400) && FlagFree(card));
    DestroyAndCheck(&g_controller, card);

    // Another PHY is refused before the chip is reset.
    card = NewCard(LevelLpt);
    card->Phy[3] = 0x0090;
    CHECK(Create(card) == OS_ENOTSUPPORTED && g_errors == 1 && card->Resets == 0);
    CHECK(Logged("the PHY 0x01540090 is not supported, expected 0x015400a0"));
    DestroyAndCheck(&g_controller, card);
}

static void
TestUltraLowPower(void)
{
    static const struct {
        uint64_t Time;
        bool     Slow;
        bool     Timeout;
    } cases[] = {
        { 0, false, false }, { 990000, false, false }, { 1500000, true, false }, { 2490000, true, false },
        { 2600000, false, true }
    };
    struct Card* card;

    // Without ME firmware the driver wakes the PHY by itself.
    for (enum Level level = LevelLptLp; level <= LevelMtp; level++) {
        card = NewCard(level);
        card->Pch.UltraLowPower = card->Pch.Smbus = true;
        *Reg(card, FEXTNVM7) |= BIT(5);
        CHECK(Create(card) == OS_EOK && card->Pch.UlpEnds == 1 && !card->Pch.UltraLowPower);
        CHECK(card->Pch.PowerCycles == 1 && g_errors == 0 && g_warnings == 1);
        CHECK(!(card->Pch.Fextnvm7AtPhyReset & BIT(5)));
        DestroyAndCheck(&g_controller, card);
    }

    // With ME firmware the ME does it. It gets 2.5 seconds, and is called slow after
    // one. The driver goes on in any case.
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        card = NewCard(LevelSpt);
        card->Pch.UltraLowPower = card->Pch.Smbus = card->Pch.Firmware = true;
        card->Pch.UlpTime = cases[i].Time + 1;
        *Reg(card, H2ME) = BIT(11);
        CHECK(Create(card) == OS_EOK && card->Pch.PowerCycles == 0);
        CHECK(Logged("which is a firmware fault") == cases[i].Slow);
        CHECK(Logged("turning the ultra low power state of the PHY off failed") == cases[i].Timeout);
        // The driver ends its request once the ME has done it.
        CHECK(card->Pch.UlpEndsAt != 0 && card->Pch.UlpEnds == 1);
        CHECK(card->Pch.H2meAtPhyReset == (cases[i].Timeout ? BIT(12) : 0));
        DestroyAndCheck(&g_controller, card);
    }

    // The I217 does not have this state, and its ME is not asked.
    card = NewCard(LevelLpt);
    card->Pch.Firmware = true;
    CHECK(Create(card) == OS_EOK && card->Pch.UlpEndsAt == 0);
    DestroyAndCheck(&g_controller, card);
}

static void
TestBlockedReset(void)
{
    struct Card* card;
    uint64_t     start;

    // The ME allows the reset late, or too late. The card is then given up with one
    // error line, and only its MAC is reset.
    card = NewCard(LevelLpt);
    card->Pch.ResetAllowedAt = g_time + 299000;
    CHECK(Create(card) == OS_EOK && g_errors == 0);
    DestroyAndCheck(&g_controller, card);
    for (enum Level level = LevelLpt; level <= LevelLptLp; level++) {
        card = NewCard(level);
        card->Pch.ResetAllowedAt = UINT64_MAX;
        CHECK(Create(card) == OS_EBUSY && g_errors == 1 && card->Resets == 0);
        CHECK(Logged("the management engine forbids a reset of the PHY, so the card cannot be used"));
        CHECK(card->Pch.PowerCycles == 0 && card->Pch.PhyResets == 0 && FlagFree(card));
        DestroyAndCheck(&g_controller, card);
        CHECK(card->Pch.MacResets == 1 && card->Pch.PhyResets == 0 && g_errors == 1);
    }

    // The ME takes the PHY right after its first reset, or after the reset of the
    // whole chip.
    for (unsigned resets = 1; resets <= 2; resets++) {
        card = NewCard(LevelLpt);
        card->Pch.BlockAfterReset = resets;
        CHECK(Create(card) == OS_EBUSY && card->Resets == resets - 1 && g_errors == 1);
        CHECK(card->Phy[22] == 0x0001 && card->Phy[4] == 0x0DE1 && card->Pch.HIGH(769, 17) == 0x0011);
        DestroyAndCheck(&g_controller, card);
        CHECK(card->Pch.MacResets == 1 && card->Pch.PhyResets == resets);
    }

    // The ME takes the PHY of a running card. The stop resets the MAC alone, after
    // 300 ms, and is confirmed. A start is refused until the ME lets go.
    card = NewRunningCard(LevelSpt);
    card->Pch.ResetAllowedAt = UINT64_MAX;
    start = g_time;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && card->Pch.MacResets == 1);
    CHECK(g_time - start >= 300000 && Logged("resetting the MAC alone"));
    CHECK(g_controller.Queues.State == E1000E_QUEUES_STOPPED);
    CHECK(Prepare(&g_controller) == OS_EBUSY && g_controller.Queues.State == E1000E_QUEUES_STOPPED);
    card->Pch.ResetAllowedAt = 0;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK && card->Pch.MacResets == 2);
    DestroyAndCheck(&g_controller, card);
}

static void
TestIdentifier(void)
{
    struct Card* card = NewCard(LevelLpt);
    E1000eFamily_t family = g_e1000eFamilyLpt;

    // The revision of the PHY does not matter, every other bit does.
    CHECK(Create(card) == OS_EOK && !Logged("not the expected"));
    CHECK((g_controller.Phy.Id & 15) == 4);
    DestroyAndCheck(&g_controller, card);
    CHECK(family.PhyAddress == 2 && family.PhyId == 0x015400A0 && family.PhyIdMask == 0xFFFFFFF0);
}

static void
TestBoardSettings(void)
{
    static const struct {
        uint32_t Strap;
        uint16_t Address;
    } straps[] = {
        // The SMBus address is in bits 23:17 and the speed in bits 13:12. Without a
        // speed the one in the PHY stays.
        { 0x64U << 17,                0x0100 | 0x0280 | 0x64 },
        { 0x64U << 17 | 1U << 12,     0x0280 | 0x64 },
        { 0x01U << 17 | 2U << 12,     0x0100 | 0x0280 | 0x01 },
        { 0x7FU << 17 | 3U << 12 | 1, 0x1000 | 0x0280 | 0x7F }
    };
    static const struct {
        uint32_t PhyCtrl;
        uint16_t Power;
    } powers[] = {
        { 0, 0x0401 }, { BIT(6), 0x0441 }, { BIT(1), 0x0405 }, { BIT(6) | BIT(1) | BIT(2) | BIT(3), 0x0445 }
    };
    struct Card* card;

    // The NVM asks for settings. The driver writes those it finds in registers, says
    // once that it leaves out the list in the NVM, and goes on.
    for (int i = 0; i < 4; i++) {
        card = NewCard(LevelSpt);
        card->Pch.Fextnvm = BIT(27) | BIT(0);
        card->Pch.ExtcnfSize = 5U << 16;
        card->Pch.Strap = straps[i].Strap;
        card->Pch.PhyCtrl = powers[i].PhyCtrl;
        card->Pch.Ledctl = 0xABCD5678;
        *Reg(card, FEXTNVM) = card->Pch.Fextnvm;
        *Reg(card, EXTCNF_SIZE) = card->Pch.ExtcnfSize;
        CHECK(Create(card) == OS_EOK && g_errors == 0 && g_warnings == 2);
        CHECK(Logged("the board asks for PHY settings from its NVM, which this driver does not copy"));
        CHECK(card->Pch.HIGH(768, 26) == straps[i].Address && card->Pch.HIGH(768, 30) == 0x5678);
        CHECK(card->Pch.HIGH(768, 25) == powers[i].Power && card->Pch.HIGH(769, 17) == 0x0001);

        // Every reset clears them, so they are written again, without another line.
        ClearLog();
        CHECK(Prepare(&g_controller) == OS_EOK && g_warnings == 0);
        CHECK(card->Pch.HIGH(768, 26) == straps[i].Address && card->Pch.HIGH(768, 25) == powers[i].Power);
        DestroyAndCheck(&g_controller, card);
    }

    // Without a list only the power settings are written.
    card = NewCard(LevelSpt);
    card->Pch.Fextnvm = BIT(27);
    card->Pch.ExtcnfSize = 0xFF00FFFF;
    *Reg(card, FEXTNVM) = card->Pch.Fextnvm;
    *Reg(card, EXTCNF_SIZE) = card->Pch.ExtcnfSize;
    CHECK(Create(card) == OS_EOK && g_warnings == 1);
    CHECK(card->Pch.HIGH(768, 26) == 0x0155 && card->Pch.HIGH(768, 30) == 0 && card->Pch.HIGH(768, 25) == 0x0401);
    DestroyAndCheck(&g_controller, card);
}

static void
TestReset(void)
{
    struct Card* card;

    // The card never reports the PHY settings. That is logged, and the card works.
    card = NewCard(LevelSpt);
    card->Pch.NoInitDone = true;
    CHECK(Create(card) == OS_EOK && g_errors == 0);
    CHECK(Logged("the card did not report the PHY settings within 150000 us"));
    DestroyAndCheck(&g_controller, card);

    // The reset does not end, or an engine stays on. Nothing is released then.
    for (int i = 0; i < 3; i++) {
        card = NewCard(LevelSpt);
        card->ResetNeverEnds = i == 0;
        card->ReceiverStaysOn = i == 1;
        card->TransmitterStaysOn = i == 2;
        CHECK(Create(card) == OS_EDEVFAULT && Logged("is not stopped after the reset"));
        CHECK(E1000eControllerDestroy(&g_controller) == OS_EDEVFAULT);
        CHECK(g_controller.State == E1000E_STATE_STOPPING && card->Mapped && card->Prepared);
        card->ResetNeverEnds = card->ReceiverStaysOn = card->TransmitterStaysOn = false;
        DestroyAndCheck(&g_controller, card);
    }

    // The PHY does not take its settings after the reset of a running card. The
    // card has stopped, so the stop is confirmed.
    card = NewRunningCard(LevelSpt);
    card->MdicErrorAt = card->Transactions + 1;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK);
    CHECK(Logged("writing the PHY settings after the reset failed") && !Logged("the link may read as down"));
    DestroyAndCheck(&g_controller, card);

    // A card that is gone gets no write of the family, and no wait for its PHY.
    card = NewRunningCard(LevelSpt);
    card->Gone = true;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EDEVFAULT && g_errors == 1);
    CHECK(g_controller.Hardware == E1000E_HARDWARE_LOST && Logged("no longer answers register reads"));
    CHECK(card->FlagRequests > 0 && !Logged("management engine"));
    card->Gone = false;
    DestroyAndCheck(&g_controller, card);
}

static oserr_t
PassLink(struct Card* card, uint32_t bits)
{
    struct PhyLink link;

    card->LinkBits = bits;
    return E1000eLinkUpdate(&g_controller.Adapter, &link);
}

static void
TestLink(void)
{
    // STATUS bits for each kind of link, and the values that go with it. Gap2 is for
    // the I219. ClockRequest is bit 9 of 770.17. Inband is the field of 770.18, and
    // Entry the state of bit 9 of FEXTNVM6, both for the I218.
    static const struct {
        uint32_t Bits;
        uint32_t Gap, Gap2;
        uint16_t Receive;
        uint16_t Gate;
        uint16_t Transmit;
        bool     ClockRequest;
        uint16_t Inband;
        bool     Entry;
    } cases[] = {
        { BIT(1),                   0xFF, 0xFF, 0, 0x3E8, 0xC023, false, 50,   true },
        { BIT(1) | BIT(0),          0x08, 0x0C, 1, 0x3E8, 0xC023, false, 50,   true },
        { BIT(1) | BIT(6),          0x08, 0x08, 1, 0x3E8, 0xC023, false, 5,    false },
        { BIT(1) | BIT(6) | BIT(0), 0x08, 0x0C, 1, 0x3E8, 0xC023, false, 0x3F, false },
        { BIT(1) | BIT(7) | BIT(0), 0x08, 0x08, 1, 0x0FA, 0x4061, true,  0x3F, false }
    };
    struct Card* card;
    struct Pch*  pch;
    uint32_t     clock;

    for (enum Level level = LevelLpt; level <= LevelMtp; level++) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            card = NewCard(level);
            pch = &card->Pch;
            CHECK(Create(card) == OS_EOK);
            if (level == LevelLptLp && (cases[i].Bits & BIT(7))) {
                *Reg(card, FEXTNVM6) &= ~BIT(8);
            }
            CHECK(PassLink(card, cases[i].Bits) == OS_EOK && FlagFree(card));
            CHECK(*Reg(card, TIPG) == (0x00602000 | (level >= LevelSpt ? cases[i].Gap2 : cases[i].Gap)));
            CHECK(pch->EmiReceive == cases[i].Receive && pch->HIGH(772, 28) == (0x0800 | cases[i].Gate));
            CHECK(pch->HIGH(770, 17) == (cases[i].ClockRequest ? 0x0201 : 0x0001));
            CHECK(pch->HIGH(776, 20) == (level >= LevelSpt ? cases[i].Transmit : 0x4025));
            CHECK(*Reg(card, FEXTNVM4) == (BIT(4) | 7));

            // The K1 fix of the I218. The clock setting is on only at 1000 Mbit/s,
            // and K1 is back as it was.
            clock = level == LevelLptLp && !(cases[i].Bits & BIT(7)) ? 0 : BIT(8);
            CHECK((*Reg(card, FEXTNVM6) & BIT(8)) == clock && pch->K1 == 0x0102);
            CHECK(pch->HIGH(770, 18) == (level == LevelLptLp ? cases[i].Inband << 8 | 1 : 0x3F01));
            CHECK(!!(*Reg(card, FEXTNVM6) & BIT(9)) == (level == LevelLptLp && cases[i].Entry));
            CHECK((pch->K1OffAt != 0) == (level == LevelLptLp && (cases[i].Bits & BIT(7))));
            DestroyAndCheck(&g_controller, card);
        }

        // Without a link only the settings of the MAC change.
        card = NewCard(level);
        pch = &card->Pch;
        CHECK(Create(card) == OS_EOK);
        *Reg(card, FEXTNVM6) |= BIT(9);
        CHECK(PassLink(card, 0) == OS_EOK && *Reg(card, FEXTNVM4) == (BIT(4) | 7));
        CHECK(*Reg(card, FEXTNVM6) == (BIT(9) | BIT(4) | (level == LevelLptLp ? 0 : BIT(8))));
        CHECK(*Reg(card, TIPG) == 0x00602205 && pch->EmiReceive == 0xFFFF && pch->HIGH(772, 28) == 0x0FFF);
        DestroyAndCheck(&g_controller, card);
    }

    // The first I219 copies the K1 off setting, whether it is on or off.
    for (int i = 0; i < 2; i++) {
        card = NewCard(LevelSpt);
        card->Pch.Pcieanacfg = i ? BIT(31) | BIT(8) : BIT(8);
        CHECK(Create(card) == OS_EOK);
        *Reg(card, FEXTNVM6) = i ? BIT(4) : BIT(31) | BIT(4);
        CHECK(PassLink(card, i ? cases[4].Bits : 0) == OS_EOK);
        CHECK(*Reg(card, FEXTNVM6) == (i ? BIT(31) | BIT(4) : BIT(4)));
        DestroyAndCheck(&g_controller, card);
    }

    // A gap that is large enough stays.
    card = NewCard(LevelSpt);
    CHECK(Create(card) == OS_EOK);
    card->Pch.HIGH(776, 20) = 0x18 << 2 | 1;
    CHECK(PassLink(card, cases[4].Bits) == OS_EOK && card->Pch.HIGH(776, 20) == (0x18 << 2 | 1));
    DestroyAndCheck(&g_controller, card);
    card = NewCard(LevelSpt);
    CHECK(Create(card) == OS_EOK);
    card->Pch.HIGH(776, 20) = 0x3FF << 2;
    CHECK(PassLink(card, cases[4].Bits) == OS_EOK && card->Pch.HIGH(776, 20) == 0x3FF << 2);
    DestroyAndCheck(&g_controller, card);

    // PHY revisions above 5 keep their timeout.
    for (uint32_t revision = 5; revision <= 6; revision++) {
        card = NewCard(LevelLptLp);
        CHECK(Create(card) == OS_EOK);
        g_controller.Phy.Id = 0x015400A0 | revision;
        CHECK(PassLink(card, cases[0].Bits) == OS_EOK);
        CHECK(card->Pch.HIGH(770, 18) == (revision == 5 ? 50 << 8 | 1 : 0x3F01));
        CHECK(!!(*Reg(card, FEXTNVM6) & BIT(9)) == (revision == 5));
        DestroyAndCheck(&g_controller, card);
    }

    // The ME keeps the card from DMA. Only an active ME can do that.
    for (int i = 0; i < 2; i++) {
        card = NewCard(LevelTgp);
        card->Pch.Firmware = i;
        CHECK(Create(card) == OS_EOK);
        *Reg(card, STATUS) |= BIT(30);
        CHECK(PassLink(card, cases[4].Bits) == OS_EOK && Logged("keeps the card from DMA") == (i != 0));
        DestroyAndCheck(&g_controller, card);
    }
}

// Every step after a link change can fail. The link is then not reported, the PHY
// is given back, and the next pass tries again.
static void
TestLinkFailures(void)
{
    static const enum Level levels[] = { LevelLptLp, LevelSpt };
    static const uint32_t   links[] = { BIT(1), BIT(1) | BIT(7) | BIT(0) };
    struct Card*            card;
    unsigned                transactions, writes, waits;

    for (int l = 0; l < 4; l++) {
        card = NewCard(levels[l & 1]);
        CHECK(Create(card) == OS_EOK);
        transactions = card->Transactions;
        writes = g_writes;
        waits = g_waits;
        CHECK(PassLink(card, links[l >> 1]) == OS_EOK);
        transactions = card->Transactions - transactions;
        writes = g_writes - writes;
        waits = g_waits - waits;
        CHECK(transactions > 5 && writes > 10 && waits > 5);
        DestroyAndCheck(&g_controller, card);

        for (unsigned i = 1; i <= transactions + writes + waits; i++) {
            card = NewCard(levels[l & 1]);
            CHECK(Create(card) == OS_EOK);
            ClearLog();
            if (i <= transactions) {
                card->MdicErrorAt = card->Transactions + i;
            } else if (i <= transactions + writes) {
                g_failWrite = g_writes + i - transactions;
            } else {
                g_failWait = g_waits + i - transactions - writes;
            }
            CHECK(PassLink(card, links[l >> 1]) == OS_EDEVFAULT);
            CHECK(g_controller.Link.State == E1000E_LINK_UNREAD && !Logged("link up") && Logged("trying again"));
            // Only a failed unlock leaves the flag. The next access waits for it.
            CHECK(FlagFree(card) || g_failedOffset == EXTCNF_CTRL);
            *Reg(card, EXTCNF_CTRL) &= ~BIT(5);
            g_failWrite = g_failWait = 0;
            g_time += 1000;
            CHECK(PassLink(card, links[l >> 1]) == OS_EOK && Logged("link up"));
            DestroyAndCheck(&g_controller, card);
        }
    }
}

// The PHY steps run in a pass of the module and never in the fast handler, which
// can only read ICR and STATUS and write IMC in the model.
static void
TestLinkInPass(void)
{
    struct Card* card = NewRunningCard(LevelSpt);
    unsigned     transactions = card->Transactions;

    ModelSetLink(card, BIT(1) | BIT(6) | BIT(0));
    CHECK(card->HandlerRuns >= 1 && card->Transactions == transactions && *Reg(card, TIPG) == 0x00602008);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Transactions > transactions && *Reg(card, TIPG) == 0x0060200C);
    CHECK(card->Common->Link.Speed == 100);

    // A new start undoes the steps, so they run again for the same link, at once.
    transactions = card->Transactions;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && !E1000eLinkIsUp(&g_controller));
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK && *Reg(card, TIPG) == 0x00602205);
    E1000eControllerProcess(&g_controller);
    CHECK(*Reg(card, TIPG) == 0x0060200C && card->Common->Link.Speed == 100);
    DestroyAndCheck(&g_controller, card);
}

static void
TestFlush(void)
{
    struct Card*    card;
    EthernetSlot_t* slots[3];
    unsigned        resets;

    // Descriptors are left in the TX ring, in the RX ring, or in both. A card older
    // than the I219 is not asked.
    for (enum Level level = LevelLpt; level <= LevelMtp; level++) {
        for (int left = 0; left < 4; left++) {
            card = NewRunningCard(level);
            card->TxJam = true;
            for (int i = 0; i < 3; i++) {
                slots[i] = NewSlot(i == 2, i == 2 ? 2048 : 60);
                CHECK(Submit(&g_controller, slots[i]) == OS_EOK);
            }
            card->Pch.LeftTransmit = left & 1;
            card->Pch.LeftReceive = left & 2;
            card->Pch.ConfigReads = 0;
            CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK);
            CHECK(slots[0]->Status == OS_ECANCELLED && slots[2]->Status == OS_ECANCELLED && card->SentCount == 0);
            if (level < LevelSpt) {
                CHECK(card->Pch.ConfigReads == 0 && card->Pch.Flushes == 0);
            } else {
                CHECK(card->Pch.ConfigReads == (left ? 2U : 1U) && card->Pch.Flushes == (left ? 1U : 0U));
                CHECK(card->Pch.ReceiveFlushes == (left & 2 ? 1U : 0U));
                CHECK(Logged("emptying the rings before the reset") == (left != 0) && g_warnings == 0);
            }

            // The empty rings of a stopped card need nothing.
            card->Pch.ConfigReads = 0;
            CHECK(Prepare(&g_controller) == OS_EOK && card->Pch.ConfigReads == 0);
            DestroyAndCheck(&g_controller, card);
        }
    }

    // The tail is at the last descriptor, and a batch was never handed over.
    card = NewRunningCard(LevelSpt);
    slots[0] = NewSlot(false, 60);
    for (int i = 0; i < 511; i++) {
        CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
        EthernetPoll(&g_controller.Adapter);
    }
    CHECK(*Reg(card, TDT) == 511 && Queue(&g_controller, slots[0]) == OS_EOK);
    card->Pch.LeftTransmit = true;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && card->Pch.Flushes == 1 && card->SentCount == 511);
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);

    // The configuration space cannot be read. The reset goes on.
    ClearLog();
    g_failConfig = g_configs + 1;
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && g_warnings == 1 && card->Pch.Flushes == 1);
    CHECK(Logged("reading PCI configuration offset 0xe4 failed"));

    // The tail register makes no sense. The reset goes on as well.
    g_failConfig = 0;
    CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    card->Pch.LeftTransmit = card->Pch.LeftByFirmware = true;
    *Reg(card, TDT) = 512;
    ClearLog();
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && Logged("cannot be emptied") && g_warnings == 1);
    DestroyAndCheck(&g_controller, card);

    // The firmware of the machine left descriptors. They are not in memory of the
    // driver, so the first reset happens with them, as in Linux.
    card = NewCard(LevelSpt);
    card->Pch.LeftTransmit = card->Pch.LeftByFirmware = true;
    CHECK(Create(card) == OS_EOK && Logged("the firmware left descriptors in the rings"));
    CHECK(card->Pch.Flushes == 0 && card->Resets == 1);
    DestroyAndCheck(&g_controller, card);

    // Every write and every wait of a stop that empties both rings fails once. The
    // stop is confirmed, or can be repeated.
    for (int waits = 0; waits < 2; waits++) {
        for (unsigned i = 1; i <= 60; i++) {
            card = NewRunningCard(LevelSpt);
            slots[0] = NewSlot(true, 2048);
            CHECK(Submit(&g_controller, slots[0]) == OS_EOK);
            card->Pch.LeftTransmit = card->Pch.LeftReceive = true;
            resets = card->Resets;
            // A step that failed leaves the descriptors, and the reset goes on.
            card->Pch.LeftByFirmware = true;
            if (waits) {
                g_failWait = g_waits + i;
            } else {
                g_failWrite = g_writes + i;
            }
            if (EthernetQueuesReset(&g_controller.Adapter) == OS_EOK) {
                CHECK(card->Resets == resets + 1 && slots[0]->Completions == 1);
            } else {
                CHECK(g_controller.Queues.State == E1000E_QUEUES_RUNNING && slots[0]->Completions == 0);
                CHECK(slots[0]->RangeOpen && g_errors >= 1);
            }
            g_failWrite = g_failWait = 0;
            g_time += 20000;
            card->Pch.LeftByFirmware = true;
            *Reg(card, EXTCNF_CTRL) &= ~BIT(5);
            DestroyAndCheck(&g_controller, card);
        }
    }
}

static void
TestLostTail(void)
{
    struct Card*    card = NewRunningCard(LevelSpt);
    EthernetSlot_t* slot = NewSlot(false, 60);

    // Linux checks the tail of the 82579 only, so there is no extra access here. A
    // tail write that gets lost is found by the stall check.
    card->LostTails = 1;
    card->Reads = card->Writes = 0;
    MakeFrame(slot->Bytes, g_broadcast, 60, 1);
    CHECK(Submit(&g_controller, slot) == OS_EOK && card->Reads == 0 && card->Writes == 1);
    CHECK(*Reg(card, TDT) == 0 && card->SentCount == 0);
    g_time += 5000 * 1000;
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 0);
    g_time += 1000;
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 1 && card->Common->LastFault == OS_ETIMEOUT && slot->Accepted);
    CHECK(Logged("no TX progress") && Logged("TDH=0 TDT=0"));
    CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && slot->Completions == 1);
    DestroyAndCheck(&g_controller, card);
}

static void
TestMemoryErrors(void)
{
    struct Card*    card;
    EthernetSlot_t* slot;
    uint8_t         frame[60];

    // With an interrupt and by polling: the session faults, the rings are left as
    // they are, and the causes stay off until the reset.
    for (int polling = 0; polling < 2; polling++) {
        g_offeredModes = polling ? 0 : INTERRUPT_STRATEGY_MSI;
        card = NewRunningCard(LevelLpt);
        slot = NewSlot(true, 2048);
        CHECK(Submit(&g_controller, slot) == OS_EOK);
        MakeFrame(frame, g_broadcast, 60, 1);
        CHECK(ModelReceive(card, frame, 60, 0x03, 0));
        E1000eControllerProcess(&g_controller);
        CHECK(slot->Completions == 1 && card->Common->Faults == 0);
        CHECK(Submit(&g_controller, slot) == OS_EOK);
        *Reg(card, PBECCSTS) |= 0x0203;
        ClearLog();
        // The frame and the error come together, so one interrupt reports both.
        *Reg(card, ICR) |= ECCER;
        CHECK(ModelReceive(card, frame, 60, 0x03, 0));
        E1000eControllerProcess(&g_controller);
        CHECK(card->Common->Faults == 1 && card->Common->LastFault == OS_EDEVFAULT && slot->Completions == 1);
        CHECK(g_errors == 1 && Logged("errors in its memory, 3 corrected and 2 not") && *Reg(card, IMS) == 0);
        CHECK(EthernetQueuesReset(&g_controller.Adapter) == OS_EOK && slot->Completions == 2);
        card->Common->Faulted = false;
        CHECK(Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
        CHECK(*Reg(card, IMS) == (polling ? 0 : ALL_CAUSES));

        // A card that is gone reads as if it had this cause. It is only gone.
        ClearLog();
        card->Gone = true;
        g_time += 1000 * 1000;
        E1000eControllerProcess(&g_controller);
        CHECK(g_errors == 1 && Logged("stopped answering") && !Logged("errors in its memory"));
        card->Gone = false;
        DestroyAndCheck(&g_controller, card);
    }
    g_offeredModes = INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx;

    // The bit means something else on the 82574L, and is not enabled there.
    g_products[0] = 0x10D3;
    ResetModel();
    card = &g_cards[0];
    CHECK(Create(card) == OS_EOK && Prepare(&g_controller) == OS_EOK && Start(&g_controller) == OS_EOK);
    CHECK(*Reg(card, IMS) == 0xDD);
    ModelCause(card, ECCER | RXT0);
    E1000eControllerProcess(&g_controller);
    CHECK(card->Common->Faults == 0 && *Reg(card, IMS) == 0xDD);
    DestroyAndCheck(&g_controller, card);
}

static void
TestInterruptLine(void)
{
    struct Card* card;
    bool         clocks;

    // An I219 with an INTx interrupt keeps two clocks on, from the first start on.
    for (enum Level level = LevelLpt; level <= LevelMtp; level++) {
        for (int line = 0; line < 2; line++) {
            g_offeredModes = line ? INTERRUPT_STRATEGY_INTx : INTERRUPT_STRATEGY_MSI;
            clocks = line && level >= LevelSpt;
            card = NewRunningCard(level);
            CHECK(*Reg(card, FEXTNVM7) == (clocks ? BIT(20) | BIT(2) : BIT(20)));
            CHECK(*Reg(card, FEXTNVM9) == (clocks ? BIT(20) | BIT(12) | BIT(11) : BIT(20)));
            DestroyAndCheck(&g_controller, card);
        }
    }

    // Polling needs none of it.
    g_offeredModes = 0;
    card = NewRunningCard(LevelSpt);
    CHECK(*Reg(card, FEXTNVM7) == BIT(20) && *Reg(card, FEXTNVM9) == BIT(20));
    DestroyAndCheck(&g_controller, card);
    g_offeredModes = INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx;
}

// Fail every register write, every wait and every MDIO transaction of the creation
// in turn. The creation fails or goes on, always with a line in the log, and
// everything is released afterwards. The PHY starts out in the ultra low power
// state, on the SMBus.
static void
TestEveryFailure(void)
{
    static const enum Level levels[] = { LevelLpt, LevelLptLp, LevelMtp };
    struct Card*            card;
    unsigned                counts[3];
    unsigned                succeeded = 0;
    oserr_t                 status;

    for (size_t l = 0; l < sizeof(levels) / sizeof(levels[0]); l++) {
        card = NewCard(levels[l]);
        card->Pch.Smbus = true;
        card->Pch.UltraLowPower = levels[l] != LevelLpt;
        CHECK(Create(card) == OS_EOK);
        counts[0] = g_writes;
        counts[1] = g_waits;
        counts[2] = card->Transactions;
        DestroyAndCheck(&g_controller, card);
        CHECK(counts[0] > 60 && counts[1] > 60 && counts[2] > 20);

        for (int kind = 0; kind < 3; kind++) {
            for (unsigned i = 1; i <= counts[kind]; i++) {
                card = NewCard(levels[l]);
                card->Pch.Smbus = true;
                card->Pch.UltraLowPower = levels[l] != LevelLpt;
                if (kind == 0) {
                    g_failWrite = i;
                } else if (kind == 1) {
                    g_failWait = i;
                } else {
                    // Enough failures for the retries of Meteor Point.
                    card->MdicErrorAt = i;
                    card->MdicErrorCount = 3;
                }
                status = Create(card);
                if (status == OS_EOK) {
                    // The PHY was reached in another way, or a setting is missing.
                    succeeded++;
                    CHECK(kind == 2 || g_errors + g_warnings >= 2);
                    CHECK(card->Phy[4] == 0x01E1 && card->Phy[0] == 0x1200 && card->Phy[22] == 0x8C01);
                    CheckFixes(card);
                } else {
                    CHECK(g_controller.State == E1000E_STATE_MAPPED && g_errors >= 1);
                }
                // A failed unlock leaves the flag, and so does nothing else.
                CHECK(FlagFree(card) || (kind == 0 && g_failedOffset == EXTCNF_CTRL));
                CHECK(!(*Reg(card, CTRL) & BIT(31)) || (kind == 0 && g_failedOffset == CTRL));
                // The next attempt of the module comes later.
                g_failWrite = g_failWait = 0;
                g_time += 20000;
                card->MdicErrorAt = 0;
                DestroyAndCheck(&g_controller, card);
            }
        }
    }
    CHECK(succeeded > 10);
}

void
TestPch(void)
{
    uint16_t before = g_products[0];

    TestCreate();
    TestFlag();
    TestPages();
    TestReach();
    TestUltraLowPower();
    TestBlockedReset();
    TestIdentifier();
    TestBoardSettings();
    TestReset();
    TestLink();
    TestLinkFailures();
    TestLinkInPass();
    TestFlush();
    TestLostTail();
    TestMemoryErrors();
    TestInterruptLine();
    TestEveryFailure();
    g_products[0] = before;
}
