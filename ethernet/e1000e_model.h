// Model of the cards for the host tests of the e1000e driver, shared by
// e1000e_test.c and e1000e_rings_test.c. Each card is a register file with a PHY
// behind it, a PCI configuration space, DMA that walks both descriptor rings in
// memory, and an interrupt that runs the fast handler of the driver. The DDK
// calls, the event descriptors, the I/O set, the scheduler, the adapter lock and
// the common adapter code are stubs.
//
// The model names every register and bit with its own number (from Linux 6.12
// regs.h and defines.h), so a wrong number in registers.h fails a test.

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
#define MTA         0x5200
#define RAL0        0x5400
#define RAH0        0x5404
#define GCR         0x5B00
#define GCR2        0x5B64

// Interrupt causes in ICR and IMS, and the causes the driver enables.
#define TXDW        BIT(0)
#define LSC         BIT(2)
#define RXSEQ       BIT(3)
#define RXDMT0      BIT(4)
#define RXO         BIT(6)
#define RXT0        BIT(7)
#define ASSERTED    BIT(31)
#define ALL_CAUSES  0xDDU

#define WINDOW_SIZE 0x20000
#define RING_COUNT  256
#define RING_BYTES  4096
#define PHY_ID_82574 0x01410CB1U

// Where the model has its PCI capabilities: power management, MSI, PCI
// Express, as on a real 82574L.
#define CAP_POWER   0xC8
#define CAP_MSI     0xD0
#define CAP_EXPRESS 0xE0
#define LINK_CONTROL (CAP_EXPRESS + 0x10)

struct Card {
    uuid_t   Id;
    uint16_t ProductId;
    uint32_t Registers[WINDOW_SIZE / 4];
    uint8_t  Config[256];
    uint16_t Phy[32];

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
    unsigned MdicWrongRegisterAt;
    unsigned Transactions;

    // DMA through the rings. TxJam keeps the transmitter from sending. Sent holds
    // the last frames that left the card, and SentCount counts all of them.
    bool     TxJam;
    uint8_t  Sent[RING_COUNT][2048];
    uint32_t SentLength[RING_COUNT];
    unsigned SentCount;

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

    // Device access to the slot.
    bool              RangeOpen;
    uint32_t          RangeLength;

    // Accepted slots end with one completion.
    bool              Accepted;
    unsigned          Completions;
    oserr_t           Status;
    uint32_t          CompletedLength;
};

/**
 * What the stubs of the common adapter code keep for one adapter.
 */
struct EthernetAdapterState {
    uuid_t         DeviceId;
    bool           Registered;
    bool           QueuesPrepared;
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
oserr_t         Submit(E1000eController_t* controller, EthernetSlot_t* slot);
oserr_t         Prepare(E1000eController_t* controller);
oserr_t         Start(E1000eController_t* controller);
void            MakeFrame(uint8_t* frame, const uint8_t* destination, uint32_t length, unsigned seed);

// The tests of e1000e_rings_test.c, run once for each kind of interrupt.
void TestRings(void);
// The tests of e1000e_interrupt_test.c. The second one checks the choice that a
// build with E1000E_INTERRUPT_MODES makes.
void TestInterrupts(void);
void TestInterruptModes(void);

#endif //!__E1000E_MODEL_H__
