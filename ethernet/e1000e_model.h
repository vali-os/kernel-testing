// Model of the cards for the host tests of the e1000e driver, shared by
// e1000e_test.c, e1000e_pch_test.c, e1000e_rings_test.c, e1000e_checksum_test.c
// and e1000e_interrupt_test.c. Each card is a register file with a PHY
// behind it, a PCI configuration space, DMA that walks both descriptor rings in
// memory, and an interrupt that runs the fast handler of the driver. The DDK
// calls, the event descriptors, the I/O set, the scheduler, the adapter lock and
// the common adapter code are stubs.
//
// The model names every register and bit with its own number (from Linux 6.12
// regs.h and defines.h), so a wrong number in registers.h fails a test.
//
// There are two kinds of card, chosen by the device ID. The 82574L has QEMU as a
// second check. The I217, I218 and I219 (PCH) have none: this part of the model
// comes from the same reading of Linux as the driver, and says nothing about real
// hardware.

#ifndef __E1000E_MODEL_H__
#define __E1000E_MODEL_H__

#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctt_driver_service_server.h>
#include <sys_device_service_client.h>
#include <ddk/convert.h>
#include <ddk/devices/resources.h>
#include <ddk/dma.h>
#include <ddk/time.h>
#include <ddk/utils.h>
#include <ioset.h>
#include <os/usched/job.h>
#include "../../modules/eth/common/netadapter.h"
#include "../../modules/eth/e1000e/e1000e.h"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s (%s)\n", __LINE__, #x, __FILE__); exit(1); } } while (0)

// Module entry points from main.c. The module runtime declares them.
oserr_t OnLoad(void);
void    OnUnload(void);
oserr_t OnEvent(struct ioset_event* event);

#define BIT(n) (1U << (n))

// Register offsets of the model.
#define CTRL        0x0000
#define STATUS      0x0008
#define EECD        0x0010
#define CTRL_EXT    0x0018
#define MDIC        0x0020
#define ICR         0x00C0
#define ITR         0x00C4
#define IMS         0x00D0
#define IMC         0x00D8
#define RCTL        0x0100
#define TCTL        0x0400
#define EXTCNF_CTRL 0x0F00
#define RDBAL       0x2800
#define RDBAH       0x2804
#define RDLEN       0x2808
#define RDH         0x2810
#define RDT         0x2818
#define TDBAL       0x3800
#define TDBAH       0x3804
#define TDLEN       0x3808
#define TDH         0x3810
#define TDT         0x3818
#define TXDCTL      0x3828
#define TXDCTL1     0x3928
#define TARC0       0x3840
#define RXCSUM      0x5000
#define MTA         0x5200
#define RAL0        0x5400
#define RAH0        0x5404
#define GCR         0x5B00
#define GCR2        0x5B64

// Registers of the PCH cards only.
#define STRAP       0x000C
#define FEXTNVM6    0x0010
#define FEXTNVM4    0x0024
#define FEXTNVM     0x0028
#define KMRNCTRLSTA 0x0034
#define FEXTNVM3    0x003C
#define FEXTNVM7    0x00E4
#define TIPG        0x0410
#define LEDCTL      0x0E00
#define EXTCNF_SIZE 0x0F08
#define PHY_CTRL    0x0F10
#define PCIEANACFG  0x0F18
#define IOSFPC      0x0F28
#define PBA         0x1000
#define PBECCSTS    0x100C
#define RXDCTL      0x2828
#define KABGTXD     0x3004
#define TARC1       0x3940
#define RFCTL       0x5008
#define H2ME        0x5B50
#define FWSM        0x5B54
#define FEXTNVM9    0x5BB4
#define FEXTNVM11   0x5BBC
#define FFLT_DBG    0x5F04

// Interrupt causes in ICR and IMS, and the causes the driver enables on every card
// and on the first card.
#define TXDW        BIT(0)
#define LSC         BIT(2)
#define RXSEQ       BIT(3)
#define RXDMT0      BIT(4)
#define RXO         BIT(6)
#define RXT0        BIT(7)
#define ECCER       BIT(22)
#define ASSERTED    BIT(31)
#define COMMON_CAUSES 0xDDU
#define ALL_CAUSES  (g_products[0] == 0x10D3 ? COMMON_CAUSES : COMMON_CAUSES | ECCER)

#define WINDOW_SIZE 0x20000
// Descriptors in the RX and in the TX ring, and their bytes. The TX ring comes
// first in memory.
#define RING_COUNT    256
#define RING_BYTES    4096
#define TX_RING_COUNT 512
#define TX_RING_BYTES 8192
// Smallest frame on the wire, without the CRC.
#define WIRE_MIN      60
#define PHY_ID_82574 0x01410CB1U
// The PHY of the PCH cards, with revision 4.
#define PHY_ID_PCH   0x015400A4U

// Where the model has its PCI capabilities: power management, MSI, PCI
// Express, as on a real 82574L.
#define CAP_POWER   0xC8
#define CAP_MSI     0xD0
#define CAP_EXPRESS 0xE0
#define LINK_CONTROL (CAP_EXPRESS + 0x10)

// Generations of the PCH cards, in the order of the MAC types in Linux.
enum Level {
    Level82574, LevelLpt, LevelLptLp, LevelSpt, LevelCnp, LevelTgp, LevelAdp, LevelMtp
};

// Device IDs and their generation, from e1000_pci_tbl in netdev.c of Linux 6.12.
struct Product {
    uint16_t   Id;
    enum Level Level;
};
#define PRODUCT_COUNT 66
extern const struct Product g_productTable[PRODUCT_COUNT];

// Registers 16 to 31 of a PHY page of the PCH cards. HIGH(768, 25) is page 768,
// register 25.
#define PHY_PAGES       12
#define HIGH(page, reg) High[(page) - 768][reg]

/**
 * What only the PCH cards have. The first part is set by the tests.
 */
struct Pch {
    enum Level Level;

    // Settings that the card loads from its NVM at a reset.
    uint32_t Strap, Fextnvm, Ledctl, ExtcnfSize, PhyCtrl, Pcieanacfg;

    // ME: whether its firmware runs, until when it keeps the PHY access flag and
    // forbids a reset of the PHY. It forbids it again after BlockAfterReset more
    // resets of the PHY. UlpTime is how long it takes to wake the PHY.
    bool     Firmware;
    uint64_t FlagGrantedAt;
    uint64_t FlagFreeAt;
    uint64_t ResetAllowedAt;
    unsigned BlockAfterReset;
    uint64_t UlpTime;

    // The PHY is in its ultra low power state. The PHY uses the SMBus. It answers
    // only after a power cycle, or never. It gives a useful identifier only in slow
    // mode, until the whole chip is reset.
    bool     UltraLowPower;
    bool     Smbus;
    bool     NeedsPowerCycle;
    bool     Dead;
    bool     NeedsSlowMode;
    bool     NoIdentifier;
    // The card never says that the PHY has its settings, or that the power cycle
    // is over.
    bool     NoInitDone;
    bool     NoCycleDone;
    // The rings hold descriptors that would hang the card at a reset. The firmware
    // of the machine left them, which is allowed.
    bool     LeftTransmit, LeftReceive;
    bool     LeftByFirmware;
    // The next resets do not clear CTRL.RST.
    bool     ResetStuck;

    // PHY behind the first MDIO address, its page register, and the EMI register of
    // the receive setting.
    uint16_t High[PHY_PAGES][32];
    uint16_t PageSelect;
    uint16_t EmiNumber, EmiReceive;
    // K1 setting of the link between MAC and PHY, and the time it was turned off.
    uint16_t K1;
    uint64_t K1OffAt;
    uint64_t KmrnReadyAt;

    // Times of the PHY: power off, the end of the power cycle, start of PHY_RST.
    uint64_t PowerOffAt, CycleDoneAt, PhyResetAt;
    // Settings are loaded at this time, and shown by STATUS until cleared.
    uint64_t InitDoneAt;
    bool     InitDoneCleared, PhyResetSeen;
    // No register may be read before this time.
    uint64_t QuietUntil;
    uint64_t UlpEndsAt;
    uint64_t FlushedAt;
    bool     UlpCleared;

    // What happened.
    unsigned PowerCycles, PhyResets, MacResets, UlpEnds, Flushes, ReceiveFlushes, ConfigReads;
    unsigned MdicErrors, AccessesAtReset;
    // Registers at the last reset of the MAC, before they were cleared. Then
    // registers at the first reset of the PHY, and whether it used the SMBus.
    uint32_t PbaAtReset, Fextnvm11AtReset;
    uint32_t Fextnvm7AtPhyReset, ExtcnfAtPhyReset, H2meAtPhyReset;
    bool     SmbusAtPhyReset;
};

struct Card {
    uuid_t   Id;
    uint16_t ProductId;
    uint32_t Registers[WINDOW_SIZE / 4];
    uint8_t  Config[256];
    uint16_t Phy[32];
    struct Pch Pch;

    // Device manager state.
    bool Prepared;
    bool Started;
    bool Mapped;
    unsigned Prepares, Starts, Stops, Maps, Unmaps;
    uint64_t StoppedAt;

    // The card reads as all ones and takes no writes.
    bool     Gone;
    // Station address in the NVM, and whether no read came after a write of its
    // low half.
    uint32_t NvmLow, NvmHigh;
    bool     AddressLowPosted;

    // Reset. The number of resets that never load the settings, the time
    // the settings are loaded and the time the PHY can be used again.
    unsigned Resets;
    unsigned StuckResets;
    bool     ResetNeverEnds;
    bool     ReceiverStaysOn;
    bool     TransmitterStaysOn;
    // The engine takes its enable bit but reads as off.
    bool     ReceiverStaysOff;
    bool     TransmitterStaysOff;
    bool     DriverBitAtReset;
    uint64_t LoadedAt;
    uint64_t PhyUsableAt;
    uint64_t EnginesOffAt;
    unsigned ImcAfterReset;
    unsigned IcrAfterReset;

    // DMA: how long requests stay open after CTRL.GIO_MASTER_DISABLE.
    bool     DmaStuck;
    uint64_t DmaQuietAt;

    // PHY access flag: requests that the firmware still refuses.
    unsigned FlagRefusals;
    unsigned FlagRequests;
    bool     FlagHeldAtReset;

    // MDIC.
    uint64_t MdicReadyAt;
    bool     MdicStuck;
    unsigned MdicErrorAt;
    unsigned MdicErrorCount;
    unsigned MdicWrongRegisterAt;
    unsigned Transactions;

    // DMA through the rings. TxJam keeps the transmitter from sending. Sent holds
    // the last frames that left the card, and SentCount counts all of them.
    // SentLength is the length that the descriptor named. The card pads a shorter
    // frame to WIRE_MIN in Sent.
    bool     TxJam;
    // The next writes of the TX tail get lost.
    unsigned LostTails;
    uint8_t  Sent[TX_RING_COUNT][2048];
    uint32_t SentLength[TX_RING_COUNT];
    unsigned SentCount;

    // The checksum context of the transmitter, and how many context descriptors
    // it has read. ContextUsed is false until a frame has used the context.
    uint8_t  ContextStart, ContextField;
    bool     ContextTcp;
    bool     ContextUsed;
    unsigned Contexts;

    // Register accesses of the module, tail writes included. The ones of the
    // fast handler are not in here.
    unsigned Reads, Writes, TransmitTails, ReceiveTails;

    // Interrupt. Source is what the driver allocated and set up. Delivering says
    // that the card's interrupt reaches the handler. HandlerLog names the
    // accesses of the fast handler, "r" or "w" with the offset.
    DeviceInterrupt_t* Source;
    uint32_t           Mode;
    int                Descriptor;
    InterruptHandler_t Handler;
    DeviceIo_t*        HandlerRegisters;
    uintptr_t          HandlerMemory;
    bool               Delivering;
    unsigned           HandlerRuns;
    char               HandlerLog[256];

    // Common adapter code and DMA context of the card. Token stands for the
    // context. Events names the teardown steps in the order they ran.
    EthernetDevice_t*            Adapter;
    struct EthernetAdapterState* Common;
    uint8_t                      Token;
    bool                         DmaOpen;
    uint8_t*                     Rings;
    unsigned                     Allocations;
    char                         Events[128];

    // Link that STATUS shows once the PHY has negotiated and CTRL.SLU is set.
    uint32_t LinkBits;
    bool     Negotiated;
    bool     PhyIsolatedOrDown;
    // Software resets of the PHY of an 82574L. The PHY of a PCH card must get none.
    unsigned PhySoftwareResets;
};

/**
 * Packet slot of the client. Bytes is larger than Space, and the bytes around
 * the frame hold a pattern, so a write outside the slot is seen.
 */
struct EthernetSlot {
    EthernetDevice_t* Device;
    bool              Receive;
    bool              Mapped;
    uint32_t          Length;
    uint32_t          Space;
    uint8_t           Bytes[2048];

    // Checksum that the client asks for. Start is zero without a request.
    struct EthernetTxChecksum Request;

    // Device access to the slot.
    bool              RangeOpen;
    uint32_t          RangeLength;

    // Accepted slots end with one completion.
    bool              Accepted;
    unsigned          Completions;
    oserr_t           Status;
    uint32_t          CompletedLength;
    uint32_t          CompletedFlags;
};

/**
 * What the stubs of the common adapter code keep for one adapter.
 */
struct EthernetAdapterState {
    uuid_t         DeviceId;
    bool           Registered;
    bool           QueuesPrepared;
    // Optional features the client enabled. Both, unless a test changes it.
    uint64_t       Features;
    bool           Faulted;
    unsigned       Faults;
    oserr_t        LastFault;
    unsigned       Drops[3];
    struct PhyLink Link;
};

enum Failure {
    FailNone, FailPrepare, FailResources, FailMissingBar, FailMap, FailDmaOpen, FailStart, FailRegister,
    FailAllocate, FailCleanup, FailFree, FailClose, FailStop, FailUnmap,
    // The steps of the interrupt setup, in order.
    FailEventCreate, FailEventNonBlocking, FailLoopAdd, FailInterruptAllocate, FailSetEvent, FailSetHandler,
    FailAddRegisters, FailAddShared, FailInterruptEnable
};

// An event descriptor of the driver.
struct Event {
    bool     Open;
    bool     NonBlocking;
    bool     InLoop;
    bool     Raised;
    unsigned Reads;
};

#define MODEL_EVENTS     8
#define EVENT_DESCRIPTOR 100

#define MODEL_SLOTS 512

extern struct Card    g_cards[2];
// Device IDs that ResetModel gives to the two cards. ResetModel leaves them alone,
// so whole tests can run with another kind of card.
extern uint16_t       g_products[2];
extern uint64_t       g_time;
extern bool           g_locked;
extern EthernetSlot_t g_slots[MODEL_SLOTS];

// Failure injection. Every register write counts, and so does every wait.
// The one with the given number fails. Zero turns it off.
extern unsigned     g_writes, g_failWrite;
extern size_t       g_failedOffset;
extern uint32_t     g_failedValue;
extern unsigned     g_waits, g_failWait;
extern bool         g_sleepFails, g_stallFails;
extern unsigned     g_stalls;
extern enum Failure g_failure;
extern DeviceIo_t   g_window;
// The kinds of interrupt that the PCI device offers, INTERRUPT_STRATEGY_* bits.
// ResetModel leaves it alone, so whole tests can run without an interrupt.
extern uint32_t     g_offeredModes;
extern struct Event g_events[MODEL_EVENTS];
// The next releases of an interrupt fail.
extern unsigned     g_releaseFails;
// Failures of the calls the fast handler makes, and of the event calls of the
// service.
extern bool         g_handlerWriteFails, g_signalFails;
extern bool         g_eventQueryFails, g_eventReadFails, g_loopRemoveFails, g_eventCloseFails;
// Called once when the rings have been emptied, before the causes go on again.
extern void       (*g_afterPoll)(void);
// The next calls that give a slot to the card, or take it back, fail.
extern unsigned     g_beginFails, g_endFails;

// Configuration space accesses: the one with this number fails.
extern unsigned g_configs, g_failConfig;
extern bool     g_configWriteIgnored;
extern unsigned g_configWrites;

// Everything the driver logged since the last ClearLog.
extern char     g_log[65536];
extern unsigned g_errors, g_warnings;

// Waits without the adapter lock are the periods of the poll worker and of the
// unload loop.
extern uint64_t g_periods[256];
extern unsigned g_periodCount;

// Module runtime.
extern usched_task_fn g_worker;
extern unsigned       g_passes;
extern unsigned       g_failCalloc;
extern unsigned       g_protocolEvents;
extern uuid_t         g_protocolDevice;

void      ClearLog(void);
bool      Logged(const char* text);
uint32_t* Reg(struct Card* card, size_t offset);
void      SetConfig16(struct Card* card, unsigned offset, uint16_t value);
uint16_t  GetConfig16(struct Card* card, unsigned offset);
void      ResetModel(void);

// Whether the first card is a PCH card.
bool ModelIsPch(void);
// The error of a reset that StuckResets made fail.
oserr_t ModelStuckStatus(void);
// Bring a controller that was just created, or whose queues were just started, into
// the state the shared tests begin with. A PCH card says that nobody has tried it,
// which is dropped from the log. Its start resets the PHY, so the link is read once
// more.
void ModelSettle(E1000eController_t* controller);

// Describe the PCI device of a card, and create a controller for it.
BusDevice_t Describe(const struct Card* card);
oserr_t     CreateWith(E1000eController_t* controller, BusDevice_t* device, struct Card* card);
// Destroy a controller and check that everything was released, in order.
void        DestroyAndCheck(E1000eController_t* controller, struct Card* card);
// Hand a card to the module, and run passes of the poll worker.
void        Register(struct Card* card);
void        Run(unsigned passes);

// Let the transmitter send what is in its ring, for example after the link
// came back.
void ModelTransmit(struct Card* card);
// A frame arrives. It is written behind the RX head with the given status and
// error bits. Returns false if the card had no descriptor for it.
bool ModelReceive(struct Card* card, const uint8_t* frame, uint32_t length, uint8_t status, uint8_t errors);
// An undamaged frame arrives, and the card checks its checksums as RXCSUM says.
bool ModelReceiveChecked(struct Card* card, const uint8_t* frame, uint32_t length);
// Sum the 16-bit words of some bytes, added to a start value, and fold the sum
// to 16 bits. The result is not inverted.
uint16_t ModelSum(const uint8_t* bytes, uint32_t length, uint32_t start);
// Sum the pseudo-header of the IPv4 packet in a frame, for its TCP or UDP
// checksum.
uint16_t ModelPseudoSum(const uint8_t* frame);

// Causes happen on the card. An enabled one raises the interrupt.
void ModelCause(struct Card* card, uint32_t causes);
// The cable is pulled out or plugged in: the link changes and LSC happens.
void ModelSetLink(struct Card* card, uint32_t linkBits);
// Run the fast handler of the card, as for an interrupt on its line.
irqstatus_t ModelRunHandler(struct Card* card);
// Hand a raised event to the module loop. Returns false if none was raised.
bool ModelWakeUp(struct Card* card);
// Check that no event descriptor is open or in the I/O set.
void CheckNoEvents(void);

// Release by hand what the driver keeps for a card that is gone.
void DropKeptMemory(struct Card* card);

// Slots and queue calls of the client, used by the ring and interrupt tests.
EthernetSlot_t* NewSlot(bool receive, uint32_t length);
// Queue passes one slot of a batch to the driver, and EndBatch ends the batch.
// Submit does both, for a batch of one slot.
oserr_t         Queue(E1000eController_t* controller, EthernetSlot_t* slot);
void            EndBatch(E1000eController_t* controller);
oserr_t         Submit(E1000eController_t* controller, EthernetSlot_t* slot);
oserr_t         Prepare(E1000eController_t* controller);
oserr_t         Start(E1000eController_t* controller);
void            MakeFrame(uint8_t* frame, const uint8_t* destination, uint32_t length, unsigned seed);

// The tests of e1000e_pch_test.c, for the PCH cards only.
void TestPch(void);
// The tests of e1000e_rings_test.c, run once for each kind of interrupt.
void TestRings(void);
// The tests of e1000e_checksum_test.c, run once with and once without an
// interrupt.
void TestChecksums(void);
// The tests of e1000e_interrupt_test.c. The second one checks the choice that a
// build with E1000E_INTERRUPT_MODES makes.
void TestInterrupts(void);
void TestInterruptModes(void);

#endif //!__E1000E_MODEL_H__
