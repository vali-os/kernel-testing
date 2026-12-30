// Model of the cards for the host tests of the e1000e driver. See
// e1000e_model.h.

#include "e1000e_model.h"

#include <event.h>
#include <io.h>
#include <ioctl.h>

// Device addresses differ from CPU addresses by this much, so a register or a
// descriptor that holds a CPU address, or only half of a device address, is
// seen.
#define DEVICE_OFFSET 0x1200000000000000ULL

gracht_protocol_t ctt_driver_server_protocol;

struct Card    g_cards[2];
uint16_t       g_products[2] = { 0x10D3, 0x150C };
uint64_t       g_time;
bool           g_locked;
EthernetSlot_t g_slots[MODEL_SLOTS];

unsigned     g_writes, g_failWrite;
size_t       g_failedOffset;
uint32_t     g_failedValue;
unsigned     g_waits, g_failWait;
bool         g_sleepFails, g_stallFails;
unsigned     g_stalls;
enum Failure g_failure;
DeviceIo_t   g_window;
unsigned     g_beginFails, g_endFails;

uint32_t     g_offeredModes = INTERRUPT_STRATEGY_MSI | INTERRUPT_STRATEGY_INTx;
struct Event g_events[MODEL_EVENTS];
unsigned     g_releaseFails;
bool         g_handlerWriteFails, g_signalFails;
bool         g_eventQueryFails, g_eventReadFails, g_loopRemoveFails, g_eventCloseFails;
void       (*g_afterPoll)(void);

unsigned g_configs, g_failConfig;
bool     g_configWriteIgnored;
unsigned g_configWrites;

char     g_log[65536];
unsigned g_errors, g_warnings;

void
OSSysLogWrite(
    enum OSSysLogLevel level,
    const char*        format, ...)
{
    size_t  used = strlen(g_log);
    va_list arguments;

    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    } else if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
    CHECK(sizeof(g_log) - used > 1024);
    va_start(arguments, format);
    vsnprintf(g_log + used, 1000, format, arguments);
    va_end(arguments);
    strcat(g_log, "\n");
}

void
ClearLog(void)
{
    g_log[0] = 0;
    g_errors = 0;
    g_warnings = 0;
}

bool
Logged(const char* text)
{
    return strstr(g_log, text) != NULL;
}

static struct Card*
CardOf(uuid_t id)
{
    for (int i = 0; i < 2; i++) {
        if (g_cards[i].Id == id) {
            return &g_cards[i];
        }
    }
    CHECK(!"unknown card");
    return NULL;
}

uint32_t*
Reg(struct Card* card, size_t offset)
{
    return &card->Registers[offset / 4];
}

const struct Product g_productTable[PRODUCT_COUNT] = {
    { 0x10D3, Level82574 }, { 0x10F6, Level82574 }, { 0x150C, Level82574 },
    { 0x153A, LevelLpt },   { 0x153B, LevelLpt },   { 0x155A, LevelLptLp }, { 0x1559, LevelLptLp },
    { 0x15A0, LevelLpt },   { 0x15A1, LevelLpt },   { 0x15A2, LevelLptLp }, { 0x15A3, LevelLptLp },
    { 0x156F, LevelSpt },   { 0x1570, LevelSpt },   { 0x15B7, LevelSpt },   { 0x15B8, LevelSpt },
    { 0x15B9, LevelSpt },   { 0x15D7, LevelSpt },   { 0x15D8, LevelSpt },   { 0x15E3, LevelSpt },
    { 0x15D6, LevelSpt },   { 0x15BD, LevelCnp },   { 0x15BE, LevelCnp },   { 0x15BB, LevelCnp },
    { 0x15BC, LevelCnp },   { 0x15DF, LevelCnp },   { 0x15E0, LevelCnp },   { 0x15E1, LevelCnp },
    { 0x15E2, LevelCnp },   { 0x0D4E, LevelCnp },   { 0x0D4F, LevelCnp },   { 0x0D4C, LevelCnp },
    { 0x0D4D, LevelCnp },   { 0x0D53, LevelSpt },   { 0x0D55, LevelSpt },   { 0x15FB, LevelTgp },
    { 0x15FC, LevelTgp },   { 0x15F9, LevelTgp },   { 0x15FA, LevelTgp },   { 0x15F4, LevelTgp },
    { 0x15F5, LevelTgp },   { 0x0DC5, LevelAdp },   { 0x0DC6, LevelAdp },   { 0x1A1E, LevelAdp },
    { 0x1A1F, LevelAdp },   { 0x1A1C, LevelAdp },   { 0x1A1D, LevelAdp },   { 0x0DC7, LevelAdp },
    { 0x0DC8, LevelAdp },   { 0x550C, LevelAdp },   { 0x550D, LevelAdp },   { 0x550A, LevelMtp },
    { 0x550B, LevelMtp },   { 0x550E, LevelMtp },   { 0x550F, LevelMtp },   { 0x5510, LevelMtp },
    { 0x5511, LevelMtp },   { 0x57A0, LevelMtp },   { 0x57A1, LevelMtp },   { 0x57B3, LevelMtp },
    { 0x57B4, LevelMtp },   { 0x57B5, LevelMtp },   { 0x57B6, LevelMtp },   { 0x57B7, LevelMtp },
    { 0x57B8, LevelMtp },   { 0x57B9, LevelMtp },   { 0x57BA, LevelMtp }
};

static enum Level
LevelOf(uint16_t productId)
{
    for (int i = 0; i < PRODUCT_COUNT; i++) {
        if (g_productTable[i].Id == productId) {
            return g_productTable[i].Level;
        }
    }
    return Level82574;
}

bool
ModelIsPch(void)
{
    return LevelOf(g_products[0]) != Level82574;
}

// The 82574L never loads its settings after such a reset. The PCH cards have no
// such step that can fail, so their reset bit stays set.
oserr_t
ModelStuckStatus(void)
{
    return ModelIsPch() ? OS_EDEVFAULT : OS_ETIMEOUT;
}

// The registers that only a PCH card has. Unrelated bits are set, which must be
// kept.
static void
SetPchDefaults(struct Card* card)
{
    struct Pch* pch = &card->Pch;

    *Reg(card, GCR2) = 0;
    *Reg(card, GCR) = 0x3F;
    *Reg(card, CTRL) |= BIT(17);
    *Reg(card, CTRL_EXT) = BIT(3);
    *Reg(card, TXDCTL) = *Reg(card, TXDCTL1) = 0x003F0000 | 0x3F | BIT(8);
    *Reg(card, TARC0) = BIT(28) | BIT(3);
    *Reg(card, TARC1) = BIT(3);
    *Reg(card, STRAP) = pch->Strap;
    *Reg(card, FEXTNVM) = pch->Fextnvm;
    *Reg(card, LEDCTL) = pch->Ledctl;
    *Reg(card, EXTCNF_SIZE) = pch->ExtcnfSize;
    *Reg(card, PHY_CTRL) = pch->PhyCtrl;
    *Reg(card, PCIEANACFG) = pch->Pcieanacfg;
    *Reg(card, FEXTNVM3) = BIT(26) | BIT(2);
    *Reg(card, FEXTNVM4) = BIT(4) | BIT(0);
    *Reg(card, FEXTNVM6) = BIT(8) | BIT(4);
    *Reg(card, FEXTNVM7) = *Reg(card, FEXTNVM9) = *Reg(card, FEXTNVM11) = BIT(20);
    *Reg(card, FFLT_DBG) = *Reg(card, IOSFPC) = *Reg(card, KABGTXD) = BIT(2);
    *Reg(card, RFCTL) = BIT(15) | BIT(3);
    *Reg(card, PBECCSTS) = BIT(20);
    *Reg(card, PBA) = 0;
    *Reg(card, TIPG) = 0x00602205;
    *Reg(card, RXDCTL) = 0x0002AAAA;
    *Reg(card, TDLEN) = 0;
    // The multicast filter is shorter. What follows it is something else.
    memset(Reg(card, MTA + 32 * 4), 0xC3, 96 * 4);
    pch->K1 = 0x0102;
}

// The PHY after a reset or a power cycle.
static void
SetPhyDefaults(struct Card* card)
{
    struct Pch* pch = &card->Pch;

    memset(pch->High, 0, sizeof(pch->High));
    memset(card->Phy, 0, sizeof(card->Phy));
    card->Phy[0] = 0x1140;
    card->Phy[1] = 0x7949;
    card->Phy[2] = PHY_ID_PCH >> 16;
    card->Phy[3] = PHY_ID_PCH & 0xFFFF;
    card->Phy[4] = 0x0DE1;
    card->Phy[9] = 0x0300;
    card->Phy[15] = 0x3000;
    card->Phy[18] = 0x0201;
    card->Phy[22] = 0x0001;
    pch->HIGH(768, 25) = 0x0045;
    pch->HIGH(768, 26) = 0x0100 | 0x0055;
    pch->HIGH(769, 16) = 0x0003;
    pch->HIGH(769, 17) = 0x0011;
    pch->HIGH(769, 23) = 0x0004;
    pch->HIGH(770, 17) = 0x0001;
    pch->HIGH(770, 18) = 0x3F01;
    pch->HIGH(772, 28) = 0x0FFF;
    pch->HIGH(776, 20) = (9 << 2) | 0x4001;
    pch->HIGH(779, 16) = pch->UltraLowPower ? 0x1D74 | 0x0002 : 0x0002;
    pch->EmiReceive = 0xFFFF;
    pch->PageSelect = 0xFFFF;
    // In the ultra low power state the PHY comes back on the SMBus.
    pch->Smbus = pch->UltraLowPower;
    card->Negotiated = false;
}

// The register values after a reset. The fixes must turn the marked bits.
static void
SetDefaults(struct Card* card)
{
    memset(card->Registers, 0, sizeof(card->Registers));
    *Reg(card, CTRL) = BIT(29) | BIT(11) | BIT(12) | BIT(27) | BIT(28) | BIT(0);
    *Reg(card, CTRL_EXT) = BIT(23) | BIT(3);
    *Reg(card, TXDCTL) = BIT(20) | BIT(3);
    *Reg(card, TXDCTL1) = BIT(20) | BIT(3);
    *Reg(card, TARC0) = (0xFU << 27) | BIT(3);
    *Reg(card, GCR) = BIT(3);
    *Reg(card, GCR2) = BIT(3);
    *Reg(card, RCTL) = card->ReceiverStaysOn ? BIT(1) : 0;
    *Reg(card, TCTL) = card->TransmitterStaysOn ? BIT(1) : BIT(28) | BIT(11) | BIT(21);
    *Reg(card, ICR) = BIT(2);
    *Reg(card, RAL0) = card->NvmLow;
    *Reg(card, RAH0) = card->NvmHigh;
    // The ring registers and the multicast table hold rubbish.
    for (size_t offset = RDBAL; offset <= RDT; offset += 4) {
        *Reg(card, offset) = 0x5A5A5A50;
        *Reg(card, offset + TDBAL - RDBAL) = 0x5A5A5A50;
    }
    memset(Reg(card, MTA), 0xFF, 128 * 4);
    // No checksum is checked, and an unrelated bit is set.
    *Reg(card, RXCSUM) = BIT(13);
    card->ContextStart = card->ContextField = 0;
    card->ContextUsed = true;
    if (card->Pch.Level != Level82574) {
        SetPchDefaults(card);
    }
}

void
SetConfig16(struct Card* card, unsigned offset, uint16_t value)
{
    memcpy(&card->Config[offset], &value, sizeof(value));
}

uint16_t
GetConfig16(struct Card* card, unsigned offset)
{
    uint16_t value;

    memcpy(&value, &card->Config[offset], sizeof(value));
    return value;
}

// A card that the firmware left running: engines on, interrupts enabled.
static void
InitializeCard(struct Card* card, uuid_t id, uint16_t productId)
{
    memset(card, 0, sizeof(*card));
    card->Id = id;
    card->ProductId = productId;
    card->MdicErrorCount = 1;
    card->Pch.Level = LevelOf(productId);
    card->NvmLow = 0x01005452;
    card->NvmHigh = 0x80000000 | 0x0200 | (uint32_t)id;
    SetDefaults(card);
    *Reg(card, RCTL) = BIT(1) | BIT(15);
    *Reg(card, TCTL) = BIT(1) | BIT(3);
    *Reg(card, IMS) = BIT(2);

    // A PCH card keeps its PHY apart from the MAC, and its configuration space
    // only has the word about the rings. It has lost the PHY settings.
    if (card->Pch.Level != Level82574) {
        SetPhyDefaults(card);
        card->LinkBits = BIT(0) | BIT(1) | BIT(7);
        *Reg(card, TDLEN) = 4096;
        return;
    }

    SetConfig16(card, 0x06, 0x0010);
    card->Config[0x34] = CAP_POWER;
    SetConfig16(card, CAP_POWER, CAP_MSI << 8 | 0x01);
    SetConfig16(card, CAP_MSI, CAP_EXPRESS << 8 | 0x05);
    SetConfig16(card, CAP_EXPRESS, 0x0010);
    SetConfig16(card, LINK_CONTROL, 0x0043);

    card->Phy[1] = 0x7949;
    card->Phy[2] = PHY_ID_82574 >> 16;
    card->Phy[3] = PHY_ID_82574 & 0xFFFF;
    card->Phy[15] = 0x3000;
    card->LinkBits = BIT(0) | BIT(1) | BIT(7);
}

void
ResetModel(void)
{
    InitializeCard(&g_cards[0], 7, g_products[0]);
    InitializeCard(&g_cards[1], 8, g_products[1]);
    g_writes = g_failWrite = g_waits = g_failWait = 0;
    g_failedOffset = SIZE_MAX;
    g_failedValue = 0;
    g_sleepFails = g_stallFails = false;
    g_stalls = 0;
    g_failure = FailNone;
    g_beginFails = g_endFails = 0;
    g_releaseFails = 0;
    g_handlerWriteFails = g_signalFails = false;
    g_eventQueryFails = g_eventReadFails = g_loopRemoveFails = g_eventCloseFails = false;
    g_afterPoll = NULL;
    memset(g_events, 0, sizeof(g_events));
    memset(g_slots, 0, sizeof(g_slots));
    memset(&g_window, 0, sizeof(g_window));
    g_window.Type = DeviceIoMemoryBased;
    g_window.Access.Memory.Length = WINDOW_SIZE;
    g_configs = g_failConfig = g_configWrites = 0;
    g_configWriteIgnored = false;
    ClearLog();
}

// INT_ASSERTED follows the enabled causes. When it goes from clear to set the
// card raises its interrupt, which runs the fast handler at once. An INTx line
// must be quiet when the handler returns, or it would run again for ever.
static void
UpdateInterrupt(struct Card* card)
{
    bool before = (*Reg(card, ICR) & ASSERTED) != 0;
    bool now = (*Reg(card, ICR) & *Reg(card, IMS) & ~ASSERTED) != 0;

    *Reg(card, ICR) = now ? *Reg(card, ICR) | ASSERTED : *Reg(card, ICR) & ~ASSERTED;
    if (now && !before && card->Delivering) {
        CHECK(ModelRunHandler(card) == IRQSTATUS_HANDLED);
        CHECK(g_handlerWriteFails || !(*Reg(card, ICR) & ASSERTED));
    }
}

void
ModelCause(struct Card* card, uint32_t causes)
{
    *Reg(card, ICR) |= causes;
    UpdateInterrupt(card);
}

void
ModelSetLink(struct Card* card, uint32_t linkBits)
{
    card->LinkBits = linkBits;
    ModelCause(card, LSC);
}

static uint32_t
TakeCauses(struct Card* card)
{
    uint32_t value = *Reg(card, ICR);

    *Reg(card, ICR) = 0;
    return value;
}

// The function table of the fast handler. The handler may use nothing else.
static size_t
HandlerRead(DeviceIo_t* io, size_t offset, size_t length)
{
    struct Card* card = CardOf(io->Id);
    size_t       used = strlen(card->HandlerLog);

    CHECK(io == card->HandlerRegisters && length == 4 && card->Mapped);
    snprintf(card->HandlerLog + used, sizeof(card->HandlerLog) - used, "r%zX ", offset);
    if (card->Gone) {
        return UINT32_MAX;
    }
    CHECK(offset == ICR || offset == STATUS);
    return offset == ICR ? TakeCauses(card) : *Reg(card, offset);
}

static oserr_t
HandlerWrite(DeviceIo_t* io, size_t offset, size_t value, size_t length)
{
    struct Card* card = CardOf(io->Id);
    size_t       used = strlen(card->HandlerLog);

    CHECK(io == card->HandlerRegisters && length == 4 && card->Mapped);
    snprintf(card->HandlerLog + used, sizeof(card->HandlerLog) - used, "w%zX ", offset);
    CHECK(offset == IMC && value == UINT32_MAX);
    if (g_handlerWriteFails) {
        return OS_EDEVFAULT;
    }
    *Reg(card, IMS) = 0;
    UpdateInterrupt(card);
    return OS_EOK;
}

static struct Event*
EventOf(int descriptor)
{
    CHECK(descriptor >= EVENT_DESCRIPTOR && descriptor < EVENT_DESCRIPTOR + MODEL_EVENTS);
    CHECK(g_events[descriptor - EVENT_DESCRIPTOR].Open);
    return &g_events[descriptor - EVENT_DESCRIPTOR];
}

// The kernel answers OS_EINCOMPLETE when the signal raised the event, and OS_EOK
// when it was raised already.
static oserr_t
HandlerSignal(uuid_t handle)
{
    struct Event* event = EventOf((int)handle);

    // The service can run as soon as the event is raised. The causes must be
    // off and recorded by then.
    for (int i = 0; i < 2; i++) {
        if (g_cards[i].Descriptor == (int)handle) {
            CHECK(*Reg(&g_cards[i], IMS) == 0 || g_handlerWriteFails);
            CHECK(atomic_load(&((E1000eInterruptShared_t*)g_cards[i].HandlerMemory)->Causes) & ASSERTED);
        }
    }
    if (g_signalFails) {
        return OS_EDEVFAULT;
    }
    if (event->Raised) {
        return OS_EOK;
    }
    event->Raised = true;
    return OS_EINCOMPLETE;
}

// Message text lives outside the memory the handler can reach.
static void
HandlerTrace(const char* format, ...)
{
    CHECK(!"the fast handler must not log");
}

irqstatus_t
ModelRunHandler(struct Card* card)
{
    InterruptFunctionTable_t table = {
        .ReadIoSpace = HandlerRead,
        .WriteIoSpace = HandlerWrite,
        .EventSignal = HandlerSignal,
        .Trace = HandlerTrace
    };
    InterruptResourceTable_t resources = { .HandleResource = (uuid_t)card->Descriptor };

    resources.IoResources[0] = card->HandlerRegisters;
    resources.MemoryResources[0].Address = card->HandlerMemory;
    card->HandlerRuns++;
    card->HandlerLog[0] = 0;
    return card->Handler(&table, &resources);
}

bool
ModelWakeUp(struct Card* card)
{
    struct ioset_event event = { .events = IOSETSYN, .data.iod = card->Descriptor };

    if (card->Descriptor == 0 || !EventOf(card->Descriptor)->Raised) {
        return false;
    }
    CHECK(OnEvent(&event) == OS_EOK && !g_locked);
    return true;
}

void
CheckNoEvents(void)
{
    for (int i = 0; i < MODEL_EVENTS; i++) {
        CHECK(!g_events[i].Open && !g_events[i].InLoop);
    }
}

// The PHY access flag reads as set while somebody has it: the ME, or the driver
// once the ME has granted it.
static bool
FlagHeld(struct Card* card)
{
    return (*Reg(card, EXTCNF_CTRL) & BIT(5)) && g_time >= card->Pch.FlagGrantedAt;
}

static bool
ResetAllowed(const struct Card* card)
{
    return g_time >= card->Pch.ResetAllowedAt;
}

// The PHY left the ultra low power state if the ME has had its time.
static void
UpdateUltraLowPower(struct Card* card)
{
    struct Pch* pch = &card->Pch;

    if (pch->UltraLowPower && pch->UlpEndsAt && g_time >= pch->UlpEndsAt) {
        pch->UltraLowPower = false;
        pch->Smbus = false;
        pch->UlpEnds++;
    }
}

static uint32_t
ReadPch(struct Card* card, size_t offset, uint32_t value)
{
    struct Pch* pch = &card->Pch;

    // A read right after the reset hangs the chip.
    CHECK(g_time >= pch->QuietUntil);
    switch (offset) {
        case CTRL:
            return pch->ResetStuck ? value | BIT(26) : value;
        case STATUS:
            if (g_time >= pch->InitDoneAt && !pch->InitDoneCleared && !pch->NoInitDone) {
                value |= BIT(9);
            }
            return pch->PhyResetSeen ? value | BIT(10) : value;
        case CTRL_EXT:
            return pch->CycleDoneAt && g_time >= pch->CycleDoneAt && !pch->NoCycleDone ? value | BIT(2) : value;
        case EXTCNF_CTRL:
            value = FlagHeld(card) ? value : value & ~BIT(5);
            return g_time < pch->FlagFreeAt ? value | BIT(5) : value;
        case FWSM:
            UpdateUltraLowPower(card);
            value = pch->Firmware ? BIT(15) : 0;
            value |= pch->Firmware && pch->UltraLowPower ? BIT(10) : 0;
            return ResetAllowed(card) ? value | BIT(6) : value;
        case KMRNCTRLSTA:
            CHECK(FlagHeld(card) && g_time >= pch->KmrnReadyAt);
            return value;
        default:
            return value;
    }
}

size_t
DeviceIoRead(
    DeviceIo_t* io,
    size_t      offset,
    size_t      width)
{
    struct Card* card = CardOf(io->Id);
    uint32_t     value;

    CHECK(width == 4 && !(offset & 3) && offset < WINDOW_SIZE);
    CHECK(card->Prepared && card->Mapped);
    card->Reads++;
    card->AddressLowPosted = false;
    if (card->Gone) {
        return UINT32_MAX;
    }

    value = *Reg(card, offset);
    if (card->Pch.Level != Level82574) {
        value = ReadPch(card, offset, value);
    }
    switch (offset) {
        case CTRL:
            return card->ResetNeverEnds && card->Resets ? value | BIT(26) : value;
        case STATUS:
            if (!(*Reg(card, CTRL) & BIT(2)) || card->DmaStuck || g_time < card->DmaQuietAt) {
                value |= BIT(19);
            }
            // The MAC takes the link of the PHY with SLU, and with forced
            // speed and duplex off.
            if (card->Negotiated && (*Reg(card, CTRL) & (BIT(6) | BIT(11) | BIT(12))) == BIT(6)) {
                value |= card->LinkBits;
            }
            return value;
        case RCTL:
            return card->ReceiverStaysOff ? value & ~BIT(1) : value;
        case TCTL:
            return card->TransmitterStaysOff ? value & ~BIT(1) : value;
        case EECD:
            return card->Pch.Level == Level82574 && g_time >= card->LoadedAt ? value | BIT(9) : value;
        case ICR:
            // With an interrupt the causes of a running card belong to the
            // handler. Only the reset may read them away.
            CHECK(!card->Delivering || (!(*Reg(card, RCTL) & BIT(1)) && !(*Reg(card, TCTL) & BIT(1))));
            card->IcrAfterReset++;
            return TakeCauses(card);
        case MDIC:
            return !card->MdicStuck && g_time >= card->MdicReadyAt ? value | BIT(28) : value;
        case RAL0:
        case RAH0:
            // The address is only there once the settings are loaded.
            CHECK(g_time >= card->LoadedAt);
            return value;
        default:
            return value;
    }
}

static void*
FromDevice(uint64_t address)
{
    CHECK(address > DEVICE_OFFSET);
    return (void*)(uintptr_t)(address - DEVICE_OFFSET);
}

static uint64_t
RingAddress(struct Card* card, size_t base)
{
    return (uint64_t)*Reg(card, base + 4) << 32 | *Reg(card, base);
}

// The slot whose open range holds these device bytes. The card may touch
// nothing else than its rings.
static EthernetSlot_t*
SlotAt(uint64_t address, uint32_t length)
{
    uint8_t* bytes = FromDevice(address);

    for (int i = 0; i < MODEL_SLOTS; i++) {
        if (g_slots[i].RangeOpen && bytes == g_slots[i].Bytes) {
            CHECK(length <= g_slots[i].RangeLength);
            return &g_slots[i];
        }
    }
    CHECK(!"the card was given memory outside an open slot");
    return NULL;
}

static bool
DmaAllowed(struct Card* card)
{
    return card->Started && !card->Gone && !(*Reg(card, CTRL) & BIT(2));
}

uint16_t
ModelSum(const uint8_t* bytes, uint32_t length, uint32_t start)
{
    uint32_t sum = start;

    for (uint32_t i = 0; i < length; i++) {
        sum += i & 1 ? bytes[i] : (uint32_t)bytes[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)sum;
}

uint16_t
ModelPseudoSum(const uint8_t* frame)
{
    uint32_t headerLength = (frame[14] & 15) * 4U;
    uint32_t totalLength = (uint32_t)frame[16] << 8 | frame[17];

    // Both addresses, the protocol, and the length of the TCP or UDP part.
    return ModelSum(frame + 26, 8, frame[23] + totalLength - headerLength);
}

// Keep a context descriptor. The card moves no data for it and reports nothing.
static void
ReadContext(struct Card* card, uint64_t address, uint32_t command, uint32_t status)
{
    // The extension bit and the TCP bit, nothing else. The IPv4 half is unused,
    // and the sum has no end.
    CHECK(!(command & ~(BIT(29) | BIT(24))) && status == 0);
    CHECK((uint32_t)address == 0 && address >> 48 == 0);
    card->ContextStart = (uint8_t)(address >> 32);
    card->ContextField = (uint8_t)(address >> 40);
    card->ContextTcp = (command & BIT(24)) != 0;
    card->ContextUsed = false;
    card->Contexts++;
}

// Fill in the checksum of a frame as the context says: everything from the start
// to the end of the frame is summed, the field included. The rule for a zero in
// a UDP frame is the one of the contract. QEMU applies it to TCP as well.
static void
InsertChecksum(struct Card* card, uint8_t* frame, uint32_t length)
{
    uint16_t sum;

    CHECK(card->ContextStart < length && card->ContextField + 2U <= length);
    sum = (uint16_t)~ModelSum(frame + card->ContextStart, length - card->ContextStart, 0);
    if (sum == 0 && !card->ContextTcp) {
        sum = 0xFFFF;
    }
    frame[card->ContextField] = (uint8_t)(sum >> 8);
    frame[card->ContextField + 1] = (uint8_t)sum;
}

// The descriptor that empties the TX ring of an I219: 512 bytes of the ring
// itself, with only the CRC bit, at the place where the tail was. Returns true if
// the ring ends with it.
static bool
TakeFlushDescriptor(struct Card* card, uint8_t* ring)
{
    struct Pch* pch = &card->Pch;
    uint32_t    last = (*Reg(card, TDT) + TX_RING_COUNT - 1) % TX_RING_COUNT;
    uint64_t    address;
    uint32_t    command, status;

    if (*Reg(card, TDH) == *Reg(card, TDT) || pch->Level < LevelSpt) {
        return false;
    }
    memcpy(&address, ring + last * 16, 8);
    memcpy(&command, ring + last * 16 + 8, 4);
    memcpy(&status, ring + last * 16 + 12, 4);
    if (command != (BIT(25) | 512)) {
        return false;
    }

    // The driver only does this when the card asks for it.
    CHECK((pch->LeftTransmit || pch->LeftReceive) && *Reg(card, IMS) == 0);
    CHECK(FromDevice(address) == card->Rings && status == 0 && (*Reg(card, FEXTNVM11) & BIT(13)));
    *Reg(card, TDH) = *Reg(card, TDT);
    pch->FlushedAt = g_time;
    pch->LeftTransmit = false;
    pch->Flushes++;
    return true;
}

void
ModelTransmit(struct Card* card)
{
    uint32_t        head;
    uint8_t*        ring;
    uint8_t*        sent;
    uint64_t        address;
    uint32_t        command, status, length;
    bool            insert;
    EthernetSlot_t* slot;

    // The transmitter needs a link. Emptying the ring for a reset does not.
    if (!DmaAllowed(card) || !(*Reg(card, TCTL) & BIT(1))) {
        return;
    }
    if (card->Pch.Level >= LevelSpt && card->Rings != NULL && *Reg(card, TDT) < TX_RING_COUNT &&
        TakeFlushDescriptor(card, card->Rings)) {
        return;
    }
    if (card->TxJam || !card->Negotiated || !(card->LinkBits & BIT(1))) {
        return;
    }

    ring = FromDevice(RingAddress(card, TDBAL));
    CHECK(ring == card->Rings && *Reg(card, TDH) < TX_RING_COUNT);
    while (*Reg(card, TDH) != *Reg(card, TDT)) {
        head = *Reg(card, TDH);
        memcpy(&address, ring + head * 16, 8);
        memcpy(&command, ring + head * 16 + 8, 4);
        memcpy(&status, ring + head * 16 + 12, 4);

        // A context descriptor is handed over together with its frame.
        if ((command & (BIT(29) | BIT(20))) == BIT(29)) {
            ReadContext(card, address, command, status);
            *Reg(card, TDH) = (head + 1) % TX_RING_COUNT;
            CHECK(*Reg(card, TDH) != *Reg(card, TDT));
            continue;
        }

        // End of packet, append the CRC and report status. With a checksum also
        // the extension bit, the data type and the insert option, and the frame
        // must have a context of its own. Nothing else.
        insert = (command & BIT(29)) != 0;
        CHECK(command >> 16 == (insert ? 0x2B10 : 0x0B00) && status == (insert ? BIT(9) : 0));
        CHECK(insert == !card->ContextUsed);
        card->ContextUsed = true;

        // The card pads only frames of 17 bytes and more, and not with zeros. The
        // driver pads every other frame.
        length = command & 0xFFFF;
        CHECK(length >= (insert ? 17 : WIRE_MIN) && (*Reg(card, TCTL) & BIT(3)));
        slot = SlotAt(address, length);
        CHECK(!slot->Receive && length == slot->RangeLength);
        sent = card->Sent[card->SentCount % TX_RING_COUNT];
        memset(sent, 0xA5, WIRE_MIN);
        memcpy(sent, slot->Bytes, length);
        if (insert) {
            InsertChecksum(card, sent, length);
        }
        card->SentLength[card->SentCount % TX_RING_COUNT] = length;
        card->SentCount++;
        status |= 1;
        memcpy(ring + head * 16 + 12, &status, 4);
        *Reg(card, TDH) = (head + 1) % TX_RING_COUNT;
        ModelCause(card, TXDW);
    }
}

bool
ModelReceive(struct Card* card, const uint8_t* frame, uint32_t length, uint8_t status, uint8_t errors)
{
    uint32_t        head = *Reg(card, RDH);
    uint16_t        length16 = (uint16_t)length;
    uint8_t*        descriptor;
    uint64_t        address;
    EthernetSlot_t* slot;

    CHECK(DmaAllowed(card) && (*Reg(card, RCTL) & BIT(1)) && head < RING_COUNT);
    if (head == *Reg(card, RDT)) {
        ModelCause(card, RXO);
        return false;
    }

    CHECK(FromDevice(RingAddress(card, RDBAL)) == card->Rings + TX_RING_BYTES);
    descriptor = card->Rings + TX_RING_BYTES + head * 16;
    memcpy(&address, descriptor, 8);
    CHECK(descriptor[12] == 0);
    slot = SlotAt(address, 0);
    CHECK(slot->Receive);
    if (length <= slot->RangeLength) {
        memcpy(slot->Bytes, frame, length);
    }
    memcpy(descriptor + 8, &length16, 2);
    descriptor[12] = status;
    descriptor[13] = errors;
    *Reg(card, RDH) = (head + 1) % RING_COUNT;
    ModelCause(card, RXT0);
    return true;
}

bool
ModelReceiveChecked(struct Card* card, const uint8_t* frame, uint32_t length)
{
    uint32_t       headerLength = (frame[14] & 15) * 4U;
    uint32_t       totalLength = (uint32_t)frame[16] << 8 | frame[17];
    const uint8_t* transport = frame + 14 + headerLength;
    uint32_t       enabled = *Reg(card, RXCSUM);
    bool           fragment = (frame[20] & 0x3F) || frame[21];
    uint8_t        status = 0x03;
    uint8_t        errors = 0;

    // Frames other than IPv4 carry the ignore bit.
    if (frame[12] != 0x08 || frame[13] != 0x00) {
        return ModelReceive(card, frame, length, status | 0x04, 0);
    }

    // The IPv4 header.
    if (enabled & BIT(8)) {
        status |= 0x40;
        errors |= ModelSum(frame + 14, headerLength, 0) == 0xFFFF ? 0 : 0x40;
    }

    // TCP or UDP, but not a fragment, and not UDP without a checksum. UDP sets
    // both bits, as in QEMU.
    if ((enabled & BIT(9)) && !fragment &&
        (frame[23] == 6 || (frame[23] == 17 && (transport[6] || transport[7])))) {
        status |= frame[23] == 6 ? 0x20 : 0x30;
        errors |= ModelSum(transport, totalLength - headerLength, ModelPseudoSum(frame)) == 0xFFFF ? 0 : 0x20;
    }
    return ModelReceive(card, frame, length, status, errors);
}

// The PHY goes through a reset: its registers are back at their defaults, and it
// needs time before it can be used.
static void
ResetPhyModel(struct Card* card, uint64_t settingsTime)
{
    struct Pch* pch = &card->Pch;

    CHECK(ResetAllowed(card));
    if (pch->PhyResets == 0) {
        pch->Fextnvm7AtPhyReset = *Reg(card, FEXTNVM7);
        pch->ExtcnfAtPhyReset = *Reg(card, EXTCNF_CTRL);
        pch->H2meAtPhyReset = *Reg(card, H2ME);
        pch->SmbusAtPhyReset = pch->Smbus;
    }
    SetPhyDefaults(card);
    pch->PhyResets++;
    pch->PhyResetSeen = true;
    pch->InitDoneCleared = false;
    pch->InitDoneAt = g_time + settingsTime;
    card->PhyUsableAt = pch->InitDoneAt;
    if (pch->BlockAfterReset && --pch->BlockAfterReset == 0) {
        pch->ResetAllowedAt = UINT64_MAX;
    }
}

// The part of a MAC reset that only a PCH card has. The registers are still the
// ones from before it.
static void
ResetPchModel(struct Card* card, uint32_t value)
{
    struct Pch* pch = &card->Pch;

    // A reset with descriptors in a ring hangs an I219.
    CHECK(pch->Level < LevelSpt || pch->LeftByFirmware || (!pch->LeftTransmit && !pch->LeftReceive));
    pch->PbaAtReset = *Reg(card, PBA);
    pch->Fextnvm11AtReset = *Reg(card, FEXTNVM11);
    pch->LeftTransmit = pch->LeftReceive = pch->LeftByFirmware = false;
    pch->QuietUntil = g_time + 20000;
    pch->ResetStuck = false;
    if (card->StuckResets) {
        card->StuckResets--;
        pch->ResetStuck = true;
    }

    // The PHY settings are loaded 32 ms after the reset. The driver then leaves the
    // PHY alone for 10 ms.
    if (value & BIT(31)) {
        pch->NeedsSlowMode = false;
        ResetPhyModel(card, 32000);
    } else {
        pch->MacResets++;
    }
}

static void
WriteControl(struct Card* card, uint32_t value)
{
    uint32_t previous = *Reg(card, CTRL);

    // RST is an action. DeviceIoRead shows it while a reset does not end.
    // PHY_RST ends together with RST.
    *Reg(card, CTRL) = value & ~(BIT(26) | (value & BIT(26) ? BIT(31) : 0));
    if (!(previous & BIT(2)) && (value & BIT(2))) {
        card->DmaQuietAt = g_time + 300;
    }
    // A reset that never ends keeps its bit set, so writing it back starts
    // nothing.
    if (!(value & BIT(26)) || (card->ResetNeverEnds && card->Resets)) {
        return;
    }

    // Before the reset: interrupts off, both engines off for 10 ms, and no
    // DMA request left.
    CHECK(*Reg(card, IMS) == 0);
    CHECK(!(*Reg(card, RCTL) & BIT(1)) && !(*Reg(card, TCTL) & BIT(1)));
    CHECK(g_time - card->EnginesOffAt >= 10000);
    CHECK(value & BIT(2));
    CHECK(card->DmaStuck ? g_time - card->DmaQuietAt >= 79000 : g_time >= card->DmaQuietAt);
    card->DriverBitAtReset = (*Reg(card, CTRL_EXT) & BIT(28)) != 0;
    card->FlagHeldAtReset = (*Reg(card, EXTCNF_CTRL) & BIT(5)) != 0 && g_time >= card->Pch.FlagGrantedAt;

    // The reset clears the flag of a PCH card. The address is there at once.
    if (card->Pch.Level != Level82574) {
        ResetPchModel(card, value);
        SetDefaults(card);
        card->Resets++;
        card->LoadedAt = g_time;
        card->ImcAfterReset = 0;
        card->IcrAfterReset = 0;
        return;
    }

    SetDefaults(card);
    *Reg(card, EXTCNF_CTRL) = card->FlagHeldAtReset ? BIT(5) : 0;
    card->Resets++;
    card->LoadedAt = g_time + 3500;
    if (card->StuckResets) {
        card->StuckResets--;
        card->LoadedAt = UINT64_MAX;
    }
    card->PhyUsableAt = card->LoadedAt == UINT64_MAX ? UINT64_MAX : card->LoadedAt + 25000;
    card->ImcAfterReset = 0;
    card->IcrAfterReset = 0;
}

// The reset bits and the power pin of a PCH card.
static void
WritePchControl(struct Card* card, uint32_t value)
{
    struct Pch* pch = &card->Pch;
    uint32_t    previous = *Reg(card, CTRL);

    CHECK(g_time >= pch->QuietUntil);

    // With a stuck reset bit every write repeats it. Only a write after the one
    // that stops DMA is a new reset.
    if (pch->ResetStuck && !(previous & BIT(2))) {
        value &= ~BIT(26);
    }

    // The power pin: taken over at "off", and given back after at least 10 us.
    if ((value & BIT(16)) && !(previous & BIT(16))) {
        CHECK(!(value & BIT(17)) && FlagHeld(card) && ResetAllowed(card));
        CHECK((*Reg(card, FEXTNVM3) & (3U << 26)) == (2U << 26));
        pch->PowerOffAt = g_time;
    } else if (!(value & BIT(16)) && (previous & BIT(16))) {
        CHECK(g_time - pch->PowerOffAt >= 10);
        SetPhyDefaults(card);
        pch->NeedsPowerCycle = false;
        pch->PowerCycles++;
        pch->CycleDoneAt = g_time + 12000;
        card->PhyUsableAt = pch->CycleDoneAt + 30000;
    }

    // PHY_RST alone resets the PHY for as long as it is set. The PHY settings are
    // loaded 11 ms after that.
    if (!(value & BIT(26))) {
        if ((value & BIT(31)) && !(previous & BIT(31))) {
            CHECK(FlagHeld(card));
            pch->PhyResetAt = g_time;
        } else if (!(value & BIT(31)) && (previous & BIT(31))) {
            CHECK(g_failWait || g_failWrite || g_time - pch->PhyResetAt >= 100);
            ResetPhyModel(card, 11000);
        }
    }
    WriteControl(card, value);
}

// Whether the PHY of a PCH card hears the MAC: it has power and is not in a reset,
// and both use the same wires.
static bool
PhyAnswers(struct Card* card)
{
    struct Pch* pch = &card->Pch;

    if (*Reg(card, CTRL) & (BIT(16) | BIT(31))) {
        return false;
    }
    return !pch->Dead && !pch->NeedsPowerCycle && pch->Smbus == ((*Reg(card, CTRL_EXT) & BIT(11)) != 0);
}

// Find a PHY register. The registers from 16 on need their page selected since
// the PHY was reserved, as the ME can select another one.
static uint16_t*
PchPhyRegister(struct Card* card, unsigned address, unsigned reg)
{
    struct Pch* pch = &card->Pch;
    unsigned    page = pch->PageSelect >> 5;

    CHECK(address == 1 || address == 2);
    if (reg == 31) {
        CHECK(address == 1);
        return &pch->PageSelect;
    }
    if (address == 2) {
        CHECK(reg < 16 || page == 0);
        return &card->Phy[reg];
    }
    CHECK(reg >= 16 && !(pch->PageSelect & 31));
    CHECK(page == 0 || page == 769 || page == 770 || page == 772 || page == 776 || page == 779);
    return &pch->High[page == 0 ? 0 : page - 768][reg];
}

// A write to the PHY of a PCH card. Returns false if the wires changed during it.
static bool
WritePchPhy(struct Card* card, unsigned address, unsigned reg, uint16_t value)
{
    struct Pch* pch = &card->Pch;
    uint16_t*   target = PchPhyRegister(card, address, reg);
    bool        wasSmbus = pch->Smbus;

    *target = value;
    if (address == 2 && reg == 0) {
        // Linux never resets the PHY through this register here.
        CHECK(!(value & 0x8000));
        card->PhyIsolatedOrDown |= (value & 0x0C00) != 0;
        card->Negotiated |= (value & 0x1200) == 0x1200;
    } else if (address == 2 && reg == 16) {
        pch->EmiNumber = value;
    } else if (address == 2 && reg == 17) {
        CHECK(pch->EmiNumber == 0xB20C);
        pch->EmiReceive = value;
    } else if (target == &pch->HIGH(769, 23)) {
        // With an active ME the choice of the wires is up to the ME.
        CHECK(!pch->Firmware && (value & ~1U) == 0x0004);
        pch->Smbus = value & 1;
    } else if (target == &pch->HIGH(769, 17)) {
        // The first setting after a reset of the chip. The PHY had its 10 ms.
        CHECK(card->Resets && (pch->NoInitDone || g_time >= pch->InitDoneAt + 10000));
    } else if (target == &pch->HIGH(779, 16)) {
        // Out of the ultra low power state: K1 on, all mode bits off, then start.
        CHECK(pch->Level >= LevelLptLp && !pch->Firmware && !(value & 0x1D74) && (value & 0x0002));
        CHECK(pch->HIGH(770, 17) == 0x4001);
        if (value & 1) {
            CHECK(pch->UlpCleared);
            pch->UlpEnds++;
            pch->UltraLowPower = false;
        }
        pch->UlpCleared = true;
    }
    return pch->Smbus == wasSmbus;
}

static uint16_t
ReadPchPhy(struct Card* card, unsigned address, unsigned reg)
{
    struct Pch* pch = &card->Pch;
    uint16_t    value = *PchPhyRegister(card, address, reg);
    bool        hidden;

    // The forced SMBus mode shows in its register.
    if (address == 1 && reg == 23 && pch->Smbus) {
        CHECK(!pch->Firmware);
        value |= 1;
    }
    hidden = pch->NoIdentifier || (pch->NeedsSlowMode && !(pch->HIGH(769, 16) & 0x0400));
    return hidden && address == 2 && (reg == 2 || reg == 3) ? 0xFFFF : value;
}

static void
WritePchMdic(struct Card* card, uint32_t value)
{
    struct Pch* pch = &card->Pch;
    unsigned    address = (value >> 21) & 31;
    unsigned    reg = (value >> 16) & 31;
    bool        failed;
    uint32_t    result = value & 0x03FFFFFF;

    // The card must not write PHY settings by itself before the first reset.
    // Without a working wait the driver cannot know when the PHY and the port are
    // ready.
    CHECK(FlagHeld(card));
    CHECK((g_time >= card->PhyUsableAt && g_time >= card->MdicReadyAt) || (g_failWait && g_waits >= g_failWait));
    CHECK(card->Resets || (*Reg(card, EXTCNF_CTRL) & BIT(7)));
    CHECK(!(value & (BIT(28) | BIT(30))));
    card->Transactions++;
    card->MdicReadyAt = g_time + 120;

    failed = !PhyAnswers(card);
    if (card->MdicErrorAt && card->Transactions >= card->MdicErrorAt &&
        card->Transactions - card->MdicErrorAt < card->MdicErrorCount) {
        failed = true;
    }
    if (!failed && (value & (BIT(26) | BIT(27))) == BIT(27)) {
        CHECK(!(value & 0xFFFF));
        result |= ReadPchPhy(card, address, reg);
    } else if (!failed) {
        CHECK((value & (BIT(26) | BIT(27))) == BIT(26));
        failed = !WritePchPhy(card, address, reg, (uint16_t)value);
    }
    if (failed) {
        pch->MdicErrors++;
        result |= BIT(30);
    }
    if (card->Transactions == card->MdicWrongRegisterAt) {
        result ^= BIT(16);
    }
    *Reg(card, MDIC) = result;
}

// Access to the registers of the link between MAC and PHY. Only the K1 setting is
// used, with the PHY reserved.
static void
WriteKmrn(struct Card* card, uint32_t value)
{
    struct Pch* pch = &card->Pch;

    CHECK(FlagHeld(card) && pch->Level == LevelLptLp && g_time >= pch->KmrnReadyAt);
    CHECK(((value >> 16) & 31) == 7 && !(value & 0xFFC00000));
    pch->KmrnReadyAt = g_time + 2;
    if (value & BIT(21)) {
        CHECK(!(value & 0xFFFF));
        *Reg(card, KMRNCTRLSTA) = value | pch->K1;
        return;
    }
    if ((pch->K1 & 2) && !(value & 2)) {
        pch->K1OffAt = g_time;
    }
    pch->K1 = (uint16_t)value;
}

// Writes to the registers that a PCH card treats differently. Returns false for
// all others.
static bool
WritePch(struct Card* card, size_t offset, uint32_t value)
{
    struct Pch* pch = &card->Pch;
    uint32_t    changed = *Reg(card, offset) ^ value;

    CHECK(g_time >= pch->QuietUntil);
    switch (offset) {
        case CTRL:
            WritePchControl(card, value);
            return true;
        case STATUS:
            // The driver only clears the two bits of a PHY reset.
            CHECK(!(value & (BIT(9) | BIT(10))) || (value & (BIT(9) | BIT(10))) == BIT(10));
            pch->InitDoneCleared = true;
            pch->PhyResetSeen = pch->PhyResetSeen && (value & BIT(10));
            return true;
        case CTRL_EXT:
            // The end of the power cycle can only be read.
            value &= ~BIT(2);
            break;
        case EXTCNF_CTRL:
            // While somebody else has the flag it reads as set, and writing it back
            // is no request.
            if (g_time < pch->FlagFreeAt) {
                value &= ~BIT(5);
            } else if ((value & BIT(5)) && !(*Reg(card, offset) & BIT(5))) {
                card->FlagRequests++;
            }
            if (!(value & BIT(5))) {
                pch->PageSelect = 0xFFFF;
            }
            break;
        case MDIC:
            WritePchMdic(card, value);
            return true;
        case KMRNCTRLSTA:
            WriteKmrn(card, value);
            return true;
        case H2ME:
            CHECK(pch->Firmware && !(value & ~(BIT(11) | BIT(12))));
            if ((value & BIT(12)) && !(value & BIT(11))) {
                pch->UlpEndsAt = g_time + pch->UlpTime;
            }
            break;
        case FEXTNVM6:
            CHECK(pch->Level == LevelLptLp || pch->Level == LevelSpt);
            CHECK(!(changed & ~(pch->Level == LevelSpt ? BIT(31) : BIT(8) | BIT(9))));
            // K1 is off for at least 10 us before the clock setting is turned on.
            if (pch->Level == LevelLptLp && (value & BIT(8)) && FlagHeld(card)) {
                CHECK(!(pch->K1 & 2) && g_time - pch->K1OffAt >= 10);
            }
            break;
        case FEXTNVM3:
        case FEXTNVM4:
        case FEXTNVM7:
        case TIPG:
        case PBECCSTS:
        case KABGTXD:
        case TARC1:
        case RFCTL:
            break;
        case PBA:
            CHECK(!(*Reg(card, RCTL) & BIT(1)));
            break;
        case IOSFPC:
            CHECK(pch->Level == LevelSpt);
            break;
        case FEXTNVM9:
        case FEXTNVM11:
            CHECK(pch->Level >= LevelSpt);
            break;
        case FFLT_DBG:
            CHECK(pch->Level >= LevelTgp);
            break;
        case RXDCTL:
            // Only for emptying the RX ring, with the receiver off.
            CHECK(pch->LeftReceive && !(*Reg(card, RCTL) & BIT(1)) && value == 0x0102811F);
            break;
        case RCTL:
            if (pch->LeftReceive && (value & BIT(1)) && *Reg(card, RXDCTL) == 0x0102811F) {
                pch->LeftReceive = false;
                pch->ReceiveFlushes++;
            }
            return false;
        case GCR2:
            CHECK(!"the PCH cards have no GCR2");
            break;
        default:
            return false;
    }
    *Reg(card, offset) = value;
    return true;
}

static void
WriteMdic(struct Card* card, uint32_t value)
{
    unsigned reg = (value >> 16) & 31;
    uint32_t result = value & 0x03FFFFFF;

    // Every transaction needs the flag, a finished reset and an idle port.
    CHECK(*Reg(card, EXTCNF_CTRL) & BIT(5));
    CHECK(g_time >= card->PhyUsableAt && g_time >= card->MdicReadyAt);
    CHECK(((value >> 21) & 31) == 1);
    CHECK(!(value & (BIT(28) | BIT(30))));
    card->Transactions++;
    card->MdicReadyAt = g_time + 120;

    if ((value & (BIT(26) | BIT(27))) == BIT(27)) {
        CHECK(!(value & 0xFFFF));
        result |= card->Phy[reg];
        if (reg == 0) {
            card->Phy[0] &= ~0x8000U;
        }
    } else {
        CHECK((value & (BIT(26) | BIT(27))) == BIT(26));
        card->Phy[reg] = (uint16_t)value;
        if (reg == 0 && (value & 0x8000)) {
            card->PhySoftwareResets++;
        }
        if (reg == 0 && (value & 0x0C00)) {
            card->PhyIsolatedOrDown = true;
        }
        if (reg == 0 && (value & 0x1200) == 0x1200) {
            card->Negotiated = true;
        }
    }
    if (card->Transactions == card->MdicErrorAt) {
        result |= BIT(30);
    }
    if (card->Transactions == card->MdicWrongRegisterAt) {
        result ^= BIT(16);
    }
    *Reg(card, MDIC) = result;
}

oserr_t
DeviceIoWrite(
    DeviceIo_t* io,
    size_t      offset,
    size_t      value,
    size_t      width)
{
    struct Card* card = CardOf(io->Id);
    bool         enginesOn;
    bool         engineOn;

    CHECK(width == 4 && !(offset & 3) && offset < WINDOW_SIZE);
    CHECK(card->Prepared && card->Mapped);
    if (++g_writes == g_failWrite) {
        g_failedOffset = offset;
        g_failedValue = (uint32_t)value;
        return OS_EDEVFAULT;
    }
    card->Writes++;
    if (card->Gone) {
        return OS_EOK;
    }

    if (offset >= MTA && offset < MTA + 128 * 4) {
        CHECK(card->Pch.Level == Level82574 || offset < MTA + 32 * 4);
        CHECK(value == 0 && !(*Reg(card, RCTL) & BIT(1)));
        *Reg(card, offset) = 0;
        return OS_EOK;
    }

    if (card->Pch.Level != Level82574 && WritePch(card, offset, (uint32_t)value)) {
        return OS_EOK;
    }

    switch (offset) {
        case CTRL:
            WriteControl(card, (uint32_t)value);
            break;
        case IMC:
            CHECK(value == UINT32_MAX);
            *Reg(card, IMS) = 0;
            UpdateInterrupt(card);
            card->ImcAfterReset++;
            break;
        case IMS:
            // Causes are only enabled for a handler, and while both engines run.
            CHECK(value == ALL_CAUSES && card->Delivering);
            CHECK((*Reg(card, RCTL) & BIT(1)) && (*Reg(card, TCTL) & BIT(1)));
            *Reg(card, IMS) |= (uint32_t)value;
            UpdateInterrupt(card);
            break;
        case RCTL:
        case TCTL:
            enginesOn = (*Reg(card, RCTL) & BIT(1)) || (*Reg(card, TCTL) & BIT(1));
            // Only a reset may follow once the receiver goes off, so turning an
            // engine on needs its ring and a card that may do DMA.
            engineOn = !(*Reg(card, offset) & BIT(1)) && (value & BIT(1));
            CHECK(!engineOn || (card->Started &&
                *Reg(card, offset == RCTL ? RDLEN : TDLEN) == (offset == RCTL ? RING_BYTES : TX_RING_BYTES)));
            *Reg(card, offset) = (uint32_t)value;
            if (enginesOn && !(*Reg(card, RCTL) & BIT(1)) && !(*Reg(card, TCTL) & BIT(1))) {
                card->EnginesOffAt = g_time;
            }
            break;
        case EXTCNF_CTRL:
            if (value & BIT(5)) {
                card->FlagRequests++;
                if (card->FlagRefusals) {
                    card->FlagRefusals--;
                    value &= ~(size_t)BIT(5);
                }
            }
            *Reg(card, offset) = (uint32_t)value;
            break;
        case MDIC:
            WriteMdic(card, (uint32_t)value);
            break;
        case RDBAL:
        case RDBAH:
        case RDLEN:
        case RDH:
            CHECK(!(*Reg(card, RCTL) & BIT(1)));
            *Reg(card, offset) = (uint32_t)value;
            break;
        case TDBAL:
        case TDBAH:
        case TDLEN:
        case TDH:
            CHECK(!(*Reg(card, TCTL) & BIT(1)));
            *Reg(card, offset) = (uint32_t)value;
            break;
        case RXCSUM:
            CHECK(!(*Reg(card, RCTL) & BIT(1)));
            *Reg(card, offset) = (uint32_t)value;
            break;
        case RDT:
            CHECK(value < RING_COUNT);
            card->ReceiveTails++;
            *Reg(card, offset) = (uint32_t)value;
            break;
        case TDT:
            CHECK(value < TX_RING_COUNT);
            card->TransmitTails++;
            if (card->LostTails) {
                card->LostTails--;
                break;
            }
            *Reg(card, offset) = (uint32_t)value;
            ModelTransmit(card);
            break;
        case RAL0:
            card->AddressLowPosted = true;
            *Reg(card, offset) = (uint32_t)value;
            break;
        case RAH0:
            // A read must separate the two address writes.
            CHECK(!card->AddressLowPosted);
            *Reg(card, offset) = (uint32_t)value;
            break;
        case ITR:
        case CTRL_EXT:
        case TXDCTL:
        case TXDCTL1:
        case TARC0:
        case GCR:
        case GCR2:
            *Reg(card, offset) = (uint32_t)value;
            break;
        default:
            // The driver writes no other register.
            CHECK(!"unexpected register write");
    }
    return OS_EOK;
}

// The rules of deviced (__PciIoctlDevice).
static oserr_t
__ModelConfigAccess(
    uuid_t       deviceId,
    int          direction,
    unsigned int offset,
    size_t*      value,
    size_t       width)
{
    struct Card* card = CardOf(deviceId);

    CHECK((width == 1 || width == 2 || width == 4) && offset + width <= 256 && !(offset & (width - 1)));
    if (++g_configs == g_failConfig) {
        return OS_EBUSY;
    }
    // A PCH card is only asked whether its rings are empty. After the descriptor
    // that empties them it gets 200 us.
    if (card->Pch.Level != Level82574) {
        CHECK(direction == (int)DEVICEMANAGER_IOCTL_EXT_READ && offset == 0xE4 && width == 2);
        CHECK(card->Pch.Level >= LevelSpt && (!card->Pch.Flushes || g_time - card->Pch.FlushedAt >= 200));
        card->Pch.ConfigReads++;
        SetConfig16(card, 0xE4, card->Pch.LeftTransmit || card->Pch.LeftReceive ? 0x0101 : 0x0001);
    }
    if (direction == (int)DEVICEMANAGER_IOCTL_EXT_READ) {
        if (card->Gone) {
            *value = UINT32_MAX >> (32 - width * 8);
            return OS_EOK;
        }
        memcpy(value, &card->Config[offset], width);
        return OS_EOK;
    }
    // deviced refuses writes while an MSI is reserved.
    CHECK(card->Source == NULL);
    CHECK(direction == DEVICEMANAGER_IOCTL_EXT_WRITE && offset == LINK_CONTROL && width == 2);
    g_configWrites++;
    if (!g_configWriteIgnored) {
        SetConfig16(card, offset, (uint16_t)*value);
    }
    return OS_EOK;
}

oserr_t
DeviceBusReadConfig(
    uuid_t       deviceId,
    unsigned int offset,
    size_t       width,
    size_t*      valueOut)
{
    return __ModelConfigAccess(deviceId, DEVICEMANAGER_IOCTL_EXT_READ, offset, valueOut, width);
}

oserr_t
DeviceBusWriteConfig(
    uuid_t       deviceId,
    unsigned int offset,
    size_t       width,
    size_t       value)
{
    return __ModelConfigAccess(deviceId, DEVICEMANAGER_IOCTL_EXT_WRITE, offset, &value, width);
}

oserr_t
DDKStallUs(uint32_t microseconds)
{
    // A failed wait still takes its time here. Otherwise the test would report
    // the access after it instead of the way the driver handles the failure.
    g_stalls++;
    g_time += microseconds;
    if (g_stallFails || ++g_waits == g_failWait) {
        return OS_EDEVFAULT;
    }
    return OS_EOK;
}

// Waits with the adapter lock held are waits for the hardware. The others
// are the periods of the poll worker and of the unload loop.
uint64_t g_periods[256];
unsigned g_periodCount;

int
usched_job_sleep_us(uint64_t microseconds)
{
    CHECK(microseconds >= 1000);
    if (g_sleepFails) {
        errno = EIO;
        return -1;
    }
    if (!g_locked && g_periodCount < 256) {
        g_periods[g_periodCount++] = microseconds;
    } else if (++g_waits == g_failWait) {
        // The busy-wait that takes over fails as well.
        g_failWait = g_waits + 1;
        errno = EIO;
        return -1;
    }
    g_time += microseconds;
    return 0;
}

uint64_t
DDKGetTimeMs(enum OSTimeSource source)
{
    CHECK(source == OSTimeSource_MONOTONIC);
    return g_time / 1000;
}

oserr_t
DeviceSetStage(
    uuid_t           device,
    enum DeviceStage stage)
{
    struct Card* card = CardOf(device);

    if (stage == DevicePrepare) {
        card->Prepares++;
        if (g_failure == FailPrepare) {
            return OS_EDEVFAULT;
        }
        card->Prepared = true;
    } else if (stage == DeviceStart) {
        // The card must be reset, or it could go on with old DMA.
        CHECK(card->Prepared && card->Resets && !(*Reg(card, RCTL) & BIT(1)) && !(*Reg(card, TCTL) & BIT(1)));
        card->Starts++;
        if (g_failure == FailStart) {
            return OS_EDEVFAULT;
        }
        card->Started = true;
    } else {
        // A card that was set up must be reset before the device stops, and its
        // memory released. Only a card that is gone keeps its memory.
        CHECK(card->Gone || !card->Resets || (*Reg(card, IMS) == 0 && !(*Reg(card, RCTL) & BIT(1))));
        CHECK(card->Gone || (!card->DmaOpen && card->Rings == NULL && card->Common == NULL));
        CHECK(card->Gone || card->Source == NULL);
        strcat(card->Events, "stop ");
        card->Stops++;
        if (g_failure == FailStop) {
            return OS_EBUSY;
        }
        card->Prepared = false;
        card->Started = false;
        card->StoppedAt = g_time;
    }
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    uuid_t                  device,
    struct DeviceResources* resources)
{
    if (g_failure == FailResources) {
        return OS_EDEVFAULT;
    }

    // BAR0 is not the first window in the list.
    memset(resources, 0, sizeof(*resources));
    resources->Count = 2;
    resources->Registers[0].Id = 1000;
    resources->Registers[1] = g_window;
    resources->Registers[1].Id = g_failure == FailMissingBar ? 1001 : device;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(DeviceIo_t* io)
{
    struct Card* card = CardOf(io->Id);

    CHECK(card->Prepared && !card->Mapped);
    if (g_failure == FailMap) {
        return OS_EDEVFAULT;
    }
    card->Mapped = true;
    card->Maps++;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(DeviceIo_t* io)
{
    struct Card* card = CardOf(io->Id);

    CHECK(card->Mapped && !card->Prepared);
    if (g_failure == FailUnmap) {
        return OS_EBUSY;
    }
    card->Mapped = false;
    card->Unmaps++;
    strcat(card->Events, "unmap");
    return OS_EOK;
}

// The list of controllers takes its own spinlock, which has no contender here.
void
spinlock_acquire(spinlock_t* lock)
{
}

void
spinlock_release(spinlock_t* lock)
{
}

// Module runtime stubs.
usched_task_fn g_worker;
unsigned       g_passes;
unsigned       g_failCalloc;

void* __real_calloc(size_t count, size_t size);

void*
__wrap_calloc(
    size_t count,
    size_t size)
{
    if (g_failCalloc && size == sizeof(E1000eController_t)) {
        g_failCalloc--;
        return NULL;
    }
    return __real_calloc(count, size);
}

oserr_t
EthernetServiceInitialize(void)
{
    return OS_EOK;
}

gracht_server_t*
EthernetServer(void)
{
    return (gracht_server_t*)1;
}

// Event descriptors and the I/O set of the module loop.
#define LOOP_HANDLE 99

int
eventd(
    unsigned int initialValue,
    unsigned int flags)
{
    CHECK(initialValue == 0 && flags == EVT_RESET_EVENT);
    if (g_failure == FailEventCreate) {
        return -1;
    }
    for (int i = 0; i < MODEL_EVENTS; i++) {
        if (!g_events[i].Open) {
            memset(&g_events[i], 0, sizeof(g_events[i]));
            g_events[i].Open = true;
            return EVENT_DESCRIPTOR + i;
        }
    }
    CHECK(!"no free event descriptor");
    return -1;
}

int
__wrap_ioctl(
    int           descriptor,
    unsigned long request,
    ...)
{
    struct Event* event = EventOf(descriptor);
    va_list       arguments;
    int*          value;

    va_start(arguments, request);
    value = va_arg(arguments, int*);
    va_end(arguments);
    if (request == FIONREAD) {
        *value = event->Raised;
        return g_eventQueryFails ? -1 : 0;
    }
    CHECK(request == FIONBIO && *value == 1);
    if (g_failure == FailEventNonBlocking) {
        return -1;
    }
    event->NonBlocking = true;
    return 0;
}

int
__wrap_read(
    int          descriptor,
    void*        buffer,
    unsigned int length)
{
    struct Event* event = EventOf(descriptor);

    // The driver reads only a raised event, with the lock held.
    CHECK(event->NonBlocking && event->Raised && length == sizeof(unsigned int));
    event->Reads++;
    if (g_eventReadFails) {
        return -1;
    }
    memset(buffer, 0, length);
    event->Raised = false;
    return (int)length;
}

int
__wrap_close(int descriptor)
{
    struct Event* event = EventOf(descriptor);

    // Nothing may signal the event any more.
    for (int i = 0; i < 2; i++) {
        CHECK(g_cards[i].Source == NULL || g_cards[i].Descriptor != descriptor);
    }
    event->Open = false;
    return g_eventCloseFails ? -1 : 0;
}

gracht_handle_t
gracht_server_get_aio_handle(gracht_server_t* server)
{
    CHECK(server == EthernetServer());
    return LOOP_HANDLE;
}

int
ioset_ctrl(
    int                 set,
    int                 operation,
    int                 descriptor,
    struct ioset_event* event)
{
    struct Event* state = EventOf(descriptor);

    CHECK(set == LOOP_HANDLE && event->events == IOSETSYN && event->data.iod == descriptor);
    if (operation == IOSET_ADD) {
        if (g_failure == FailLoopAdd) {
            return -1;
        }
        CHECK(!state->InLoop);
        state->InLoop = true;
        return 0;
    }
    CHECK(operation == IOSET_DEL && state->InLoop);
    state->InLoop = false;
    return g_loopRemoveFails ? -1 : 0;
}

// Interrupt calls of the DDK.
static struct Card*
CardOfInterrupt(DeviceInterrupt_t* interrupt)
{
    struct Card* card = CardOf(interrupt->DeviceId);

    CHECK(card->Source == interrupt);
    return card;
}

void
DeviceInterruptInitialize(
    DeviceInterrupt_t* interrupt,
    Device_t*          device)
{
    memset(interrupt, 0, sizeof(*interrupt));
    interrupt->DeviceId = device->Id;
    CHECK(device->Length == sizeof(BusDevice_t));
}

oserr_t
DeviceInterruptAllocatePci(
    DeviceInterrupt_t* interrupt,
    uint32_t           min,
    uint32_t           optimal,
    uint32_t           modes,
    uint32_t*          countOut)
{
    struct Card* card = CardOf(interrupt->DeviceId);

    // The setup comes after the DMA context and before the card may do DMA. The
    // card was reset, so it cannot raise anything yet.
    CHECK(min == 1 && optimal == 1 && modes == E1000E_INTERRUPT_MODES && card->Source == NULL);
    CHECK(!(modes & INTERRUPT_STRATEGY_MSIX));
    CHECK(card->DmaOpen && !card->Started && *Reg(card, IMS) == 0);
    *countOut = 0;
    if (g_failure == FailInterruptAllocate || !(modes & g_offeredModes)) {
        return OS_ENOTSUPPORTED;
    }
    card->Source = interrupt;
    card->Mode = (modes & g_offeredModes & INTERRUPT_STRATEGY_MSI) ? INTERRUPT_STRATEGY_MSI : INTERRUPT_STRATEGY_INTx;
    *countOut = 1;
    return OS_EOK;
}

uint32_t
DeviceInterruptGetPciMode(const DeviceInterrupt_t* interrupt)
{
    return CardOf(interrupt->DeviceId)->Mode;
}

oserr_t
DeviceInterruptSetDescriptor(
    DeviceInterrupt_t* interrupt,
    uint32_t           index,
    int                descriptor)
{
    struct Card* card = CardOfInterrupt(interrupt);

    CHECK(index == 0 && EventOf(descriptor)->InLoop);
    if (g_failure == FailSetEvent) {
        return OS_EBUSY;
    }
    card->Descriptor = descriptor;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetHandler(
    DeviceInterrupt_t* interrupt,
    uint32_t           index,
    InterruptHandler_t handler)
{
    CHECK(index == 0 && handler == E1000eFastInterrupt);
    if (g_failure == FailSetHandler) {
        return OS_EBUSY;
    }
    CardOfInterrupt(interrupt)->Handler = handler;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddIoResource(
    DeviceInterrupt_t* interrupt,
    uint32_t           index,
    DeviceIo_t*        ioSpace)
{
    CHECK(index == 0 && CardOf(ioSpace->Id)->Mapped);
    if (g_failure == FailAddRegisters) {
        return OS_EOOM;
    }
    CardOfInterrupt(interrupt)->HandlerRegisters = ioSpace;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddMemoryResource(
    DeviceInterrupt_t* interrupt,
    uint32_t           index,
    uintptr_t          address,
    size_t             length,
    unsigned int       flags)
{
    CHECK(index == 0 && flags == 0 && length == sizeof(E1000eInterruptShared_t));
    if (g_failure == FailAddShared) {
        return OS_EOOM;
    }
    CardOfInterrupt(interrupt)->HandlerMemory = address;
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(DeviceInterrupt_t* interrupt)
{
    struct Card* card = CardOfInterrupt(interrupt);

    CHECK(card->Descriptor && card->Handler && card->HandlerRegisters && card->HandlerMemory);
    // The handler can run from here on, so it must know its mode.
    CHECK(((E1000eInterruptShared_t*)card->HandlerMemory)->Mode == card->Mode);
    if (g_failure == FailInterruptEnable) {
        return OS_EBUSY;
    }
    card->Delivering = true;
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(DeviceInterrupt_t* interrupt)
{
    struct Card* card = CardOf(interrupt->DeviceId);

    if (card->Source == NULL) {
        return OS_EOK;
    }
    CHECK(card->Source == interrupt && *Reg(card, IMS) == 0 && card->Mapped);
    if (g_releaseFails) {
        g_releaseFails--;
        return OS_EBUSY;
    }
    if (card->Delivering) {
        strcat(card->Events, "interrupt ");
    }
    card->Source = NULL;
    card->Delivering = false;
    card->Descriptor = 0;
    card->Handler = NULL;
    card->HandlerRegisters = NULL;
    card->HandlerMemory = 0;
    return OS_EOK;
}

void
EthernetLock(void)
{
    CHECK(!g_locked);
    g_locked = true;
}

void
EthernetUnlock(void)
{
    CHECK(g_locked);
    g_locked = false;
}

int
gracht_server_register_protocol(
    gracht_server_t*   server,
    gracht_protocol_t* protocol)
{
    CHECK(protocol == &ctt_driver_server_protocol);
    return 0;
}

uuid_t
usched_job_queue(
    usched_task_fn entry,
    void*          argument)
{
    g_worker = entry;
    return 7;
}

int
usched_job_cancel(uuid_t jobID)
{
    CHECK(jobID == 7);
    return 0;
}

int
usched_job_join(
    uuid_t jobID,
    int*   exitCode)
{
    CHECK(jobID == 7);
    *exitCode = 0;
    return 0;
}

bool
usched_is_cancelled(const void* cancellationToken)
{
    if (g_passes == 0) {
        return true;
    }
    g_passes--;
    return false;
}

unsigned g_protocolEvents;
uuid_t   g_protocolDevice;

int
ctt_driver_event_device_protocol_single(
    gracht_server_t*    server,
    const gracht_conn_t client,
    const uuid_t        deviceId,
    const char*         protocolName,
    const uint16_t      protocolId)
{
    CHECK(!strcmp(protocolName, "netadapter") && protocolId == SERVICE_CTT_NETADAPTER_ID);
    g_protocolEvents++;
    g_protocolDevice = deviceId;
    return 0;
}

int
ctt_driver_ioctl_response(
    struct gracht_message* message,
    uint8_t*               in,
    uint32_t               inCount,
    oserr_t                result)
{
    CHECK(result == OS_ENOTSUPPORTED);
    return 0;
}

BusDevice_t
Describe(const struct Card* card)
{
    BusDevice_t device;

    memset(&device, 0, sizeof(device));
    device.Base.Id = card->Id;
    device.Base.Kind = DeviceDescriptionBus;
    device.Base.Length = sizeof(device);
    device.Base.VendorId = 0x8086;
    device.Base.ProductId = card->ProductId;
    device.Type = BusTypePci;
    device.IoSpaces[0] = g_window;
    device.IoSpaces[0].Id = card->Id;
    return device;
}

// Common adapter code. The real one is tested in session_test.c.
EthernetDevice_t*
EthernetFindDevice(uuid_t deviceId)
{
    for (int i = 0; i < 2; i++) {
        if (g_cards[i].Id == deviceId && g_cards[i].Adapter != NULL && g_cards[i].Common->Registered) {
            return g_cards[i].Adapter;
        }
    }
    return NULL;
}

oserr_t
EthernetRegister(
    EthernetDevice_t*                        device,
    uuid_t                                   deviceId,
    const uint8_t*                           mac,
    const struct EthernetRegistrationConfig* config)
{
    struct Card* card = CardOf(deviceId);

    CHECK(card->Started && device->Dma == (struct DMAContext*)&card->Token && device->Common == NULL);
    CHECK(device->Operations != NULL && device->Controller != NULL);
    CHECK(mac[0] == (uint8_t)card->NvmLow && mac[4] == (uint8_t)card->NvmHigh);
    CHECK(config->Headroom == 0 && config->Tailroom == 8 && config->BufferAlignment <= 1);
    CHECK(config->MinRxSlots == 0);
    CHECK(config->Features == (CTT_NETADAPTER_FEATURE_TX_CHECKSUM | CTT_NETADAPTER_FEATURE_RX_CHECKSUM));
    if (g_failure == FailRegister) {
        return OS_EOOM;
    }
    card->Common = __real_calloc(1, sizeof(*card->Common));
    CHECK(card->Common != NULL);
    card->Common->DeviceId = deviceId;
    card->Common->Registered = true;
    card->Common->Features = config->Features;
    card->Adapter = device;
    device->Common = card->Common;
    return OS_EOK;
}

void
EthernetUnregister(EthernetDevice_t* device)
{
    if (device->Common != NULL) {
        device->Common->Registered = false;
    }
}

oserr_t
EthernetCleanup(EthernetDevice_t* device)
{
    struct Card* card;

    if (device->Common == NULL) {
        return OS_EOK;
    }

    // The card must have let go of every slot before the pools are unmapped.
    card = CardOf(device->Common->DeviceId);
    CHECK(!device->Common->Registered && !device->Common->QueuesPrepared && !card->Gone && card->DmaOpen);
    if (g_failure == FailCleanup) {
        return OS_EBUSY;
    }
    strcat(card->Events, "cleanup ");
    free(card->Common);
    card->Common = NULL;
    card->Adapter = NULL;
    device->Common = NULL;
    return OS_EOK;
}

oserr_t
EthernetQueuesReset(EthernetDevice_t* device)
{
    oserr_t status = device->Operations->Stop(device);

    if (status != OS_EOK || device->Common == NULL) {
        return status;
    }
    device->Common->QueuesPrepared = false;
    for (int i = 0; i < MODEL_SLOTS; i++) {
        if (g_slots[i].Accepted && g_slots[i].Device == device) {
            EthernetComplete(device, &g_slots[i], OS_ECANCELLED, 0);
        }
    }
    return OS_EOK;
}

void
EthernetPoll(EthernetDevice_t* device)
{
    void (*afterPoll)(void) = g_afterPoll;

    if (device->Common->QueuesPrepared && !device->Common->Faulted) {
        device->Operations->Poll(device);
    }
    g_afterPoll = NULL;
    if (afterPoll != NULL) {
        afterPoll();
    }
}

oserr_t
EthernetReadConfiguration(EthernetDevice_t* device)
{
    struct PhyLink link;
    oserr_t        status;

    status = device->Operations->ReadLink(device, &link);
    if (status != OS_EOK) {
        EthernetFault(device, status);
        return status;
    }
    device->Common->Link = link;
    return OS_EOK;
}

void
EthernetFault(EthernetDevice_t* device, oserr_t status)
{
    if (!device->Common->Faulted) {
        device->Common->Faulted = true;
        device->Common->LastFault = status;
    }
    device->Common->Faults++;
}

void
EthernetReportReceiveDrop(EthernetDevice_t* device, enum EthernetReceiveDrop reason)
{
    device->Common->Drops[reason]++;
}

// Packet slots.
void*
EthernetPacketBytes(EthernetSlot_t* slot)
{
    return slot->Bytes;
}

uint32_t
EthernetPacketSpace(const EthernetSlot_t* slot)
{
    return slot->Space;
}

uint32_t
EthernetPacketLength(const EthernetSlot_t* slot)
{
    return slot->Length;
}

bool
EthernetPacketIsReceive(const EthernetSlot_t* slot)
{
    return slot->Receive;
}

bool
EthernetFeatureEnabled(const EthernetDevice_t* device, uint64_t feature)
{
    return (device->Common->Features & feature) == feature;
}

bool
EthernetPacketTxChecksum(const EthernetSlot_t* slot, struct EthernetTxChecksum* checksum)
{
    *checksum = slot->Request;
    return slot->Request.Start != 0;
}

bool
EthernetPacketHasDma(const EthernetSlot_t* slot)
{
    return slot->Mapped;
}

oserr_t
EthernetPacketBeginDma(
    EthernetSlot_t* slot,
    uint32_t        headroom,
    uint32_t        length,
    uint64_t*       addressOut)
{
    CHECK(slot->Mapped && !slot->RangeOpen && !headroom && length && length <= slot->Space);
    if (g_beginFails) {
        g_beginFails--;
        return OS_EOOM;
    }
    slot->RangeOpen = true;
    slot->RangeLength = length;
    *addressOut = (uint64_t)(uintptr_t)slot->Bytes + DEVICE_OFFSET;
    return OS_EOK;
}

oserr_t
EthernetPacketEndDma(EthernetSlot_t* slot, uint32_t completed)
{
    CHECK(slot->RangeOpen && completed <= slot->RangeLength);
    if (g_endFails) {
        g_endFails--;
        return OS_EDEVFAULT;
    }
    slot->RangeOpen = false;
    return OS_EOK;
}

void
EthernetComplete(
    EthernetDevice_t* device,
    EthernetSlot_t*   slot,
    oserr_t           status,
    uint32_t          length)
{
    CHECK(slot->Accepted && slot->Device == device);
    // The CPU may only use a received frame after the card gave it back.
    CHECK(!slot->Receive || status != OS_EOK || !slot->RangeOpen);
    slot->Accepted = false;
    slot->RangeOpen = false;
    slot->Completions++;
    slot->Status = status;
    slot->CompletedLength = length;
    slot->CompletedFlags = 0;
}

void
EthernetCompleteReceive(
    EthernetDevice_t*                device,
    EthernetSlot_t*                  slot,
    uint32_t                         length,
    const struct EthernetRxChecksum* checksum)
{
    // The driver only ever says "verified". The common code drops the result when
    // the client did not enable the feature.
    CHECK(slot->Receive && !(checksum->Flags & ~1U) && checksum->Sum == 0);
    EthernetComplete(device, slot, OS_EOK, length);
    if (device->Common->Features & CTT_NETADAPTER_FEATURE_RX_CHECKSUM) {
        slot->CompletedFlags = checksum->Flags;
    }
}

// DMA context and ring memory.
oserr_t
DMAOpen(
    uuid_t              device,
    uint64_t            addressLimit,
    struct DMAContext** contextOut)
{
    struct Card* card = CardOf(device);

    CHECK(card->Prepared && !card->DmaOpen && addressLimit == UINT64_MAX && *contextOut == NULL);
    if (g_failure == FailDmaOpen) {
        return OS_EPERMISSIONS;
    }
    card->DmaOpen = true;
    *contextOut = (struct DMAContext*)&card->Token;
    return OS_EOK;
}

static struct Card*
CardOfToken(struct DMAContext* context)
{
    for (int i = 0; i < 2; i++) {
        if (context == (struct DMAContext*)&g_cards[i].Token) {
            return &g_cards[i];
        }
    }
    CHECK(!"unknown DMA context");
    return NULL;
}

oserr_t
DMAClose(struct DMAContext** context)
{
    struct Card* card;

    if (*context == NULL) {
        return OS_EOK;
    }
    card = CardOfToken(*context);
    CHECK(card->Rings == NULL && card->Common == NULL && !card->Gone);
    if (g_failure == FailClose) {
        return OS_EBUSY;
    }
    strcat(card->Events, "close ");
    card->DmaOpen = false;
    *context = NULL;
    return OS_EOK;
}

oserr_t
EthernetDmaAllocate(
    struct DMAContext*  context,
    size_t              length,
    struct EthernetDma* storage)
{
    struct Card* card = CardOfToken(context);

    CHECK(card->DmaOpen && card->Rings == NULL && storage->Buffer == NULL);
    CHECK(length == TX_RING_BYTES + RING_BYTES);
    if (g_failure == FailAllocate) {
        return OS_EOOM;
    }
    card->Rings = aligned_alloc(4096, length);
    CHECK(card->Rings != NULL);
    memset(card->Rings, 0xFF, length);
    card->Allocations++;
    storage->Buffer = (struct DMABuffer*)card->Rings;
    storage->Data = card->Rings;
    storage->Address = (uint64_t)(uintptr_t)card->Rings + DEVICE_OFFSET;
    return OS_EOK;
}

oserr_t
DMAFree(struct DMABuffer** buffer)
{
    struct Card* card;

    if (*buffer == NULL) {
        return OS_EOK;
    }
    card = *buffer == (struct DMABuffer*)g_cards[0].Rings ? &g_cards[0] : &g_cards[1];
    CHECK(*buffer == (struct DMABuffer*)card->Rings && card->Common == NULL && !card->Gone);
    CHECK(!(*Reg(card, RCTL) & BIT(1)) && !(*Reg(card, TCTL) & BIT(1)));
    if (g_failure == FailFree) {
        return OS_EBUSY;
    }
    strcat(card->Events, "free ");
    free(card->Rings);
    card->Rings = NULL;
    *buffer = NULL;
    return OS_EOK;
}

void
DestroyAndCheck(E1000eController_t* controller, struct Card* card)
{
    CHECK(E1000eControllerDestroy(controller) == OS_EOK);
    CHECK(controller->State == E1000E_STATE_DESTROYED);
    CHECK(!card->Prepared && !card->Mapped && card->Maps == card->Unmaps);
    CHECK(!card->DmaOpen && card->Rings == NULL && card->Common == NULL && card->Source == NULL);
    CHECK(controller->Interrupt.State == E1000E_INTERRUPT_NONE);
}

oserr_t
CreateWith(E1000eController_t* controller, BusDevice_t* device, struct Card* card)
{
    memset(controller, 0, sizeof(*controller));
    *device = Describe(card);
    return E1000eControllerCreate(controller, device);
}

void
ModelSettle(E1000eController_t* controller)
{
    if (!ModelIsPch()) {
        return;
    }
    if (controller->Queues.State != E1000E_QUEUES_RUNNING) {
        CHECK(g_warnings >= 1 && Logged("has not been tested on hardware"));
        g_warnings--;
        return;
    }
    E1000eControllerProcess(controller);
    CHECK(E1000eLinkIsUp(controller));
}

void
Register(struct Card* card)
{
    BusDevice_t       device = Describe(card);
    struct sys_device description;

    CHECK(to_sys_device(&device.Base, &description) == OS_EOK);
    ctt_driver_register_device_invocation(NULL, &description);
    sys_device_destroy(&description);
    CHECK(!g_locked);
}

void
Run(unsigned passes)
{
    g_periodCount = 0;
    g_passes = passes;
    g_worker(NULL, (void*)1);
    CHECK(!g_locked);
}

// A client slot. The bytes hold a pattern, so stray writes are seen.
EthernetSlot_t*
NewSlot(bool receive, uint32_t length)
{
    for (int i = 0; i < MODEL_SLOTS; i++) {
        EthernetSlot_t* slot = &g_slots[i];

        if (slot->Space == 0) {
            slot->Receive = receive;
            slot->Mapped = true;
            slot->Length = length;
            slot->Space = 2048;
            memset(slot->Bytes, 0xEE, sizeof(slot->Bytes));
            return slot;
        }
    }
    CHECK(!"no free slot");
    return NULL;
}

// Pass a slot to the driver like the admission of the common code does.
oserr_t
Queue(E1000eController_t* controller, EthernetSlot_t* slot)
{
    oserr_t status;

    // The common code refuses a request when the client did not enable the
    // feature, or when the field is outside the frame.
    CHECK(!slot->Accepted);
    if (slot->Request.Start) {
        CHECK(controller->Adapter.Common->Features & CTT_NETADAPTER_FEATURE_TX_CHECKSUM);
        CHECK(slot->Request.Start >= 14 && slot->Request.Start + slot->Request.Offset + 2U <= slot->Length);
    }
    // It takes no slot once the session has a fault.
    if (controller->Adapter.Common->Faulted) {
        return OS_EDEVFAULT;
    }
    slot->Device = &controller->Adapter;
    slot->Accepted = true;
    status = controller->Adapter.Operations->Submit(&controller->Adapter, slot);
    if (status != OS_EOK && status != OS_EINPROGRESS) {
        // A refused slot must be left as it was.
        CHECK(slot->Accepted && !slot->RangeOpen);
        slot->Accepted = false;
    }
    return status;
}

// The common code does this after the last slot of every batch, also when slots
// were refused.
void
EndBatch(E1000eController_t* controller)
{
    if (controller->Adapter.Operations->BatchEnd != NULL) {
        controller->Adapter.Operations->BatchEnd(&controller->Adapter);
    }
}

oserr_t
Submit(E1000eController_t* controller, EthernetSlot_t* slot)
{
    oserr_t status = Queue(controller, slot);

    EndBatch(controller);
    return status;
}

oserr_t
Prepare(E1000eController_t* controller)
{
    controller->Adapter.Common->QueuesPrepared = true;
    return controller->Adapter.Operations->Prepare(&controller->Adapter);
}

oserr_t
Start(E1000eController_t* controller)
{
    return controller->Adapter.Operations->Start(&controller->Adapter);
}

void
MakeFrame(uint8_t* frame, const uint8_t* destination, uint32_t length, unsigned seed)
{
    for (uint32_t i = 0; i < length; i++) {
        frame[i] = (uint8_t)(seed + i * 7);
    }
    memcpy(frame, destination, 6);
}

void
DropKeptMemory(struct Card* card)
{
    free(card->Rings);
    free(card->Common);
    card->Rings = NULL;
    card->Common = NULL;
    card->Adapter = NULL;
    card->Source = NULL;
    card->Delivering = false;
}
