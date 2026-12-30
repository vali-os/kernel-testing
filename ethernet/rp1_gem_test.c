// Host tests for the RP1 GEM driver (modules/eth/rp1-gem): register access,
// MDIO, AXI settings, MAC identification, stop and setup, link handling,
// controller creation and teardown, the poll pass, and the rings with frames
// moving through them. The GEM is a modelled register file whose DMA walks
// the descriptor rings in memory. The DDK device calls, the common adapter
// code and the PHY layer are stubs.

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../modules/eth/rp1-gem/rp1-gem.h"
#include <ddk/devices/clock.h>
#include <ddk/devices/platform.h>
#include <ddk/dma/dma.h>
#include <ddk/time.h>
#include <stdbool.h>

#include "reset_fake.h"

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// Model of the GEM register file.
static uint32_t g_registers[RP1_GEM_REGISTER_WINDOW_SIZE / 4];
// NSR reads that still report MDIO busy after a MAN write. With g_mdioStuck
// set, MDIO never becomes idle.
static unsigned g_mdioBusyReads;
static int      g_mdioStuck;
// Value a PHY register read returns, and the last MAN frame written.
static uint16_t g_phyValue;
static uint32_t g_lastFrame;
static unsigned g_frames;
// TSR reads that still report TGO after a halt request. With g_txStuck set,
// the transmitter never stops.
static unsigned g_txHaltReads;
static int      g_txStuck;
// A write to this offset fails, and writes to g_ignoredOffset never land.
static size_t   g_failOffset = SIZE_MAX;
static size_t   g_ignoredOffset = SIZE_MAX;
// Offsets of ISR registers written, and of interrupt disable registers.
static uint32_t g_isrWrites;
static uint32_t g_idrWrites;
// Microseconds of busy-waiting, which is also the model's clock.
static uint64_t g_time;
static int      g_delayFails;
// Model of the GEM DMA. Positions are the descriptor each engine is at. The
// TX position goes back to the ring start when the transmitter is switched
// off, and the RX position when RBQP is written. A start request is a posted
// write: it only reaches the GEM with the next register read, as on PCIe.
// g_dropStarts start requests are lost on the way. With g_txJam set the
// transmitter sends nothing, and g_txErrorBits are written back into each
// sent descriptor.
static uint32_t g_txPosition;
static uint32_t g_rxPosition;
static unsigned g_dropStarts;
static unsigned g_starts;
static bool     g_startPosted;
static int      g_txJam;
static uint32_t g_txErrorBits;

static void __ModelTransmit(void);

// Bit of g_isrWrites and g_idrWrites for a queue.
#define QUEUE_BIT(queue) (1U << (queue))

static void
__ResetModel(void)
{
    memset(g_registers, 0, sizeof(g_registers));
    g_registers[RP1_GEM_MID / 4] = 0x00070109;
    g_registers[RP1_GEM_DCFG1 / 4] = (2U << RP1_GEM_DCFG1_DBWDEF_SHIFT);
    g_registers[RP1_GEM_DCFG6 / 4] = RP1_GEM_DCFG6_DAW64 | 0x6U;
    g_registers[RP1_GEM_NSR / 4] = RP1_GEM_NSR_IDLE;
    g_mdioBusyReads = 0;
    g_mdioStuck = 0;
    g_phyValue = 0;
    g_lastFrame = 0;
    g_frames = 0;
    g_txHaltReads = 0;
    g_txStuck = 0;
    g_failOffset = SIZE_MAX;
    g_ignoredOffset = SIZE_MAX;
    g_isrWrites = 0;
    g_idrWrites = 0;
    g_delayFails = 0;
    g_txPosition = 0;
    g_rxPosition = 0;
    g_dropStarts = 0;
    g_starts = 0;
    g_startPosted = false;
    g_txJam = 0;
    g_txErrorBits = 0;
}

static int
__QueueOf(
    _In_ size_t offset,
    _In_ size_t base0,
    _In_ size_t base)
{
    if (offset == base0) {
        return 0;
    }
    if (offset >= base && offset < base + 4 * (RP1_GEM_MAX_QUEUES - 1)) {
        return (int)((offset - base) / 4) + 1;
    }
    return -1;
}

size_t
DeviceIoRead(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      width)
{
    (void)io;
    CHECK(width == 4 && !(offset & 3) && offset < sizeof(g_registers));

    // A read pushes a posted start request through to the GEM first.
    if (g_startPosted) {
        g_startPosted = false;
        if (g_dropStarts) {
            g_dropStarts--;
        } else if (g_registers[RP1_GEM_NCR / 4] & RP1_GEM_NCR_TE) {
            __ModelTransmit();
        }
    }
    if (offset == RP1_GEM_NSR) {
        if (g_mdioStuck) {
            return g_registers[offset / 4] & ~RP1_GEM_NSR_IDLE;
        }
        if (g_mdioBusyReads) {
            g_mdioBusyReads--;
            return g_registers[offset / 4] & ~RP1_GEM_NSR_IDLE;
        }
    }
    if (offset == RP1_GEM_TSR && (g_registers[RP1_GEM_NCR / 4] & RP1_GEM_NCR_THALT)) {
        if (g_txStuck) {
            return RP1_GEM_TSR_TGO;
        }
        if (g_txHaltReads) {
            g_txHaltReads--;
            return RP1_GEM_TSR_TGO;
        }
        return 0;
    }
    // A running transmitter reports the descriptor it is at.
    if (offset == RP1_GEM_TBQP && (g_registers[RP1_GEM_NCR / 4] & RP1_GEM_NCR_TE)) {
        return g_registers[offset / 4] + g_txPosition * RP1_GEM_DESCRIPTOR_SIZE;
    }
    return g_registers[offset / 4];
}

oserr_t
DeviceIoWrite(
    _In_ DeviceIo_t* io,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      width)
{
    int queue;
    (void)io;

    CHECK(width == 4 && !(offset & 3) && offset < sizeof(g_registers));
    if (offset == g_failOffset) {
        return OS_EDEVFAULT;
    }
    if (offset == g_ignoredOffset) {
        return OS_EOK;
    }

    queue = __QueueOf(offset, RP1_GEM_IDR, RP1_GEM_QUEUE_IDR(1));
    if (queue >= 0) {
        g_idrWrites |= QUEUE_BIT(queue);
        CHECK(value == RP1_GEM_ALL_BITS);
    }
    queue = __QueueOf(offset, RP1_GEM_ISR, RP1_GEM_QUEUE_ISR(1));
    if (queue >= 0) {
        g_isrWrites |= QUEUE_BIT(queue);
    }

    if (offset == RP1_GEM_MAN) {
        // MDIO must be on and idle before a frame is written.
        CHECK(g_registers[RP1_GEM_NCR / 4] & RP1_GEM_NCR_MPE);
        g_lastFrame = (uint32_t)value;
        g_frames++;
        g_mdioBusyReads = 2;
        if ((value & (3U << 28)) == RP1_GEM_MAN_READ) {
            value = (value & ~RP1_GEM_MAN_DATA_MASK) | g_phyValue;
        }
    }

    // CLRSTAT and TSTART are actions and do not stay set. Switching the
    // transmitter off sends its position back to the ring start.
    if (offset == RP1_GEM_NCR) {
        uint32_t previous = g_registers[offset / 4];
        bool     start = (value & RP1_GEM_NCR_TSTART) != 0;

        value &= ~(RP1_GEM_NCR_CLRSTAT | RP1_GEM_NCR_TSTART);
        g_registers[offset / 4] = (uint32_t)value;
        if ((previous & RP1_GEM_NCR_TE) && !(value & RP1_GEM_NCR_TE)) {
            g_txPosition = 0;
        }
        if (start) {
            g_starts++;
            g_startPosted = true;
        }
        return OS_EOK;
    }

    // Status bits are cleared by writing ones.
    if (offset == RP1_GEM_TSR || offset == RP1_GEM_RSR) {
        g_registers[offset / 4] &= ~(uint32_t)value;
        return OS_EOK;
    }

    // The ring base pointers may only change while their engine is off.
    if (offset == RP1_GEM_RBQP) {
        CHECK(!(g_registers[RP1_GEM_NCR / 4] & RP1_GEM_NCR_RE));
        g_rxPosition = 0;
    }
    if (offset == RP1_GEM_TBQP) {
        CHECK(!(g_registers[RP1_GEM_NCR / 4] & RP1_GEM_NCR_TE));
    }
    g_registers[offset / 4] = (uint32_t)value;
    return OS_EOK;
}

oserr_t
DDKStallUs(
    _In_ uint32_t microseconds)
{
    if (g_delayFails) {
        return OS_EDEVFAULT;
    }
    g_time += microseconds;
    return OS_EOK;
}

uint64_t
DDKGetTimeMs(
    _In_ enum OSTimeSource source)
{
    CHECK(source == OSTimeSource_MONOTONIC);
    return g_time / 1000;
}

// PHY layer stubs. The PHY itself is tested in phy_test.c.
static struct PhyLink g_link = { 1000, 1, 1 };
static unsigned       g_phyReadFails;
static unsigned       g_phyReads;
static oserr_t        g_phyInitializeStatus = OS_EOK;
static oserr_t        g_phyStopStatus = OS_EOK;
static unsigned       g_phyStops;

oserr_t
PhyReadLink(
    _In_  PhyDevice_t*    phy,
    _Out_ struct PhyLink* link)
{
    (void)phy;
    g_phyReads++;
    if (g_phyReadFails) {
        g_phyReadFails--;
        memset(link, 0, sizeof(*link));
        return OS_ETIMEOUT;
    }
    *link = g_link;
    return OS_EOK;
}

// PHY setups, each of which checks that the reset pulse came first.
static unsigned g_phyResets;

oserr_t
PhyInitialize(
    _InOut_ PhyDevice_t*                              phy,
    _In_    MdioBus_t*                                bus,
    _In_    const PhyConfiguration_t* configuration)
{
    uint16_t value;

    // The PHY is reached through the GEM's MDIO port, so it must work here.
    // Its reset pulse, 5 ms on the Pi 5 tree, must have ended before.
    CHECK(g_resetSleepFails || ResetFakeIsPulse(5000, 0));
    g_phyResets++;
    phy->Bus = bus;
    CHECK(MdioRead(bus, PHY_ID1, &value) == OS_EOK);
    // The GEM copies the three values the PHY layer needs from the firmware.
    CHECK(bus->Address == configuration->Address);
    CHECK(configuration->Mode == EthernetPhyModeRgmiiId && configuration->MaxSpeed == 100);
    phy->Id = 0x600d84a2;
    return g_phyInitializeStatus;
}

oserr_t
PhyStop(
    _InOut_ PhyDevice_t* phy)
{
    CHECK(phy->Bus != NULL);
    g_phyStops++;
    return g_phyStopStatus;
}

// Firmware node stubs. The node is a list of properties with their bytes.
struct __Property {
    const char*    Name;
    const uint8_t* Value;
    uint32_t       Length;
};
static struct __Property g_properties[4];
static unsigned          g_propertyCount;
// The position of "pclk" in clock-names, or UINT32_MAX when the node names
// no pclk.
static uint32_t          g_pclkPosition;
static const uint8_t     g_eight[] = { 8 };
static const uint8_t     g_word[] = { 0, 0, 0, 8 };

static void
__SetProperties(
    _In_ int readPipe,
    _In_ int writePipe,
    _In_ int writeFill)
{
    g_propertyCount = 0;
    if (readPipe) {
        g_properties[g_propertyCount++] = (struct __Property) { RP1_GEM_AXI_READ_PIPE_PROPERTY, g_eight, 1 };
    }
    if (writePipe) {
        g_properties[g_propertyCount++] = (struct __Property) { RP1_GEM_AXI_WRITE_PIPE_PROPERTY, g_eight, 1 };
    }
    if (writeFill) {
        g_properties[g_propertyCount++] = (struct __Property) { RP1_GEM_AXI_WRITE_FILL_PROPERTY, g_eight, 0 };
    }
}

oserr_t
DeviceFirmwareNodeStringIndex(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 name,
    _In_  const char*                 entry,
    _Out_ uint32_t*                   index,
    _Out_ uint32_t*                   count)
{
    (void)node;
    CHECK(!strcmp(name, "clock-names") && !strcmp(entry, "pclk"));
    if (g_pclkPosition == UINT32_MAX) {
        return OS_ENOENT;
    }
    *index = g_pclkPosition;
    *count = 4;
    return OS_EOK;
}

const uint8_t*
DeviceFirmwareNodeProperty(
    _In_      const DeviceFirmwareNode_t* node,
    _In_      const char*                 name,
    _Out_Opt_ uint32_t*                   length)
{
    (void)node;
    for (unsigned i = 0; i < g_propertyCount; i++) {
        if (!strcmp(g_properties[i].Name, name)) {
            if (length != NULL) {
                *length = g_properties[i].Length;
            }
            return g_properties[i].Value;
        }
    }
    return NULL;
}

oserr_t
DeviceFirmwareNodeFlag(
    _In_  const DeviceFirmwareNode_t* node,
    _In_  const char*                 name,
    _Out_ bool*                       present)
{
    uint32_t       length;
    const uint8_t* value = DeviceFirmwareNodeProperty(node, name, &length);

    if (value != NULL && length != 0) {
        return OS_EINVALPARAMS;
    }
    *present = value != NULL;
    return OS_EOK;
}

// Device manager stubs, with one failure point for the creation tests.
enum __Failure {
    FailNone,
    FailConfiguration,
    FailFirmwareNode,
    FailPrepare,
    FailClock,
    FailResources,
    FailMap,
    FailPhyReset,
    FailDmaOpen,
    FailStart,
    FailRegister,
    FailCount
};

static enum __Failure g_failure;
static EthernetFirmware_t g_configuration;
static uint64_t g_pclkHz = 200000000U;
static unsigned g_prepares;
static unsigned g_stops;
static unsigned g_maps;
static unsigned g_unmaps;
static unsigned g_nodeReads;
static unsigned g_nodeDestroys;
static int      g_stopFails;
static int      g_unmapFails;
static unsigned g_deviceStarts;

// The GEM reads one level below its node, where its PHY sits, and has no
// MDIO node between them.
oserr_t
EthernetFirmwareRead(
    _In_  uuid_t                         device,
    _In_  const EthernetFirmwareRules_t* rules,
    _Out_ EthernetFirmware_t*            configuration)
{
    CHECK(device == 7 && rules != NULL && rules->Depth == 1 && rules->MdioCompatible == NULL);
    if (g_failure == FailConfiguration) {
        return OS_EPROTOCOL;
    }
    *configuration = g_configuration;
    return OS_EOK;
}

oserr_t
DeviceFirmwareNodeRead(
    _In_  uuid_t                device,
    _Out_ DeviceFirmwareNode_t* node)
{
    CHECK(device == 7);
    if (g_failure == FailFirmwareNode) {
        return OS_ENOTSUPPORTED;
    }
    memset(node, 0, sizeof(*node));
    g_nodeReads++;
    return OS_EOK;
}

void
DeviceFirmwareNodeDestroy(
    _In_ DeviceFirmwareNode_t* node)
{
    (void)node;
    g_nodeDestroys++;
}

oserr_t
DeviceSetStage(
    _In_ uuid_t           device,
    _In_ enum DeviceStage stage)
{
    CHECK(device == 7);
    if (stage == DevicePrepare) {
        if (g_failure == FailPrepare) {
            return OS_EBUSY;
        }
        g_prepares++;
        return OS_EOK;
    }
    if (stage == DeviceStart) {
        CHECK(g_prepares > g_stops);
        if (g_failure == FailStart) {
            return OS_EBUSY;
        }
        g_deviceStarts++;
        return OS_EOK;
    }
    CHECK(stage == DeviceStop);
    if (g_stopFails) {
        g_stopFails--;
        return OS_EBUSY;
    }
    g_stops++;
    return OS_EOK;
}

oserr_t
DeviceClockGetRate(
    _In_  uuid_t    device,
    _In_  uint32_t  index,
    _Out_ uint64_t* hz)
{
    CHECK(device == 7 && index == g_pclkPosition && g_prepares > g_stops);
    if (g_failure == FailClock) {
        return OS_ENOTSUPPORTED;
    }
    *hz = g_pclkHz;
    return OS_EOK;
}

oserr_t
DeviceGetResources(
    _In_  uuid_t                  device,
    _Out_ struct DeviceResources* resources)
{
    CHECK(device == 7);
    if (g_failure == FailResources) {
        return OS_EPROTOCOL;
    }
    memset(resources, 0, sizeof(*resources));
    resources->Count = 1;
    resources->Registers[0].Id = 99;
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(
    _InOut_ DeviceIo_t* io)
{
    CHECK(io->Id == 99);
    if (g_failure == FailMap) {
        return OS_EOOM;
    }
    g_maps++;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(
    _InOut_ DeviceIo_t* io)
{
    CHECK(io->Id == 99);
    if (g_unmapFails) {
        g_unmapFails--;
        return OS_EBUSY;
    }
    g_unmaps++;
    return OS_EOK;
}

// The line requests need a prepared device.
static int
__LinePrepared(void)
{
    return g_prepares > g_stops;
}

// Device addresses in the model are CPU addresses moved up by this offset,
// as RP1 sees host memory from 0x10_0000_0000.
#define DEVICE_OFFSET 0x1000000000ULL

static void*
__Cpu(
    _In_ uint64_t address)
{
    return (void*)(uintptr_t)(address - DEVICE_OFFSET);
}

static uint64_t
__Device(
    _In_ const void* pointer)
{
    return (uint64_t)(uintptr_t)pointer + DEVICE_OFFSET;
}

// A descriptor at a position of the ring a pair of base registers names.
static Rp1GemDescriptor_t*
__ModelDescriptor(
    _In_ size_t   low,
    _In_ size_t   high,
    _In_ uint32_t position)
{
    uint64_t base = (uint64_t)g_registers[high / 4] << 32 | g_registers[low / 4];

    CHECK(!(base & (RP1_GEM_DESCRIPTOR_SIZE - 1)));
    return (Rp1GemDescriptor_t*)__Cpu(base) + position;
}

// Frames the model sent, in order.
static uint8_t  g_sent[RP1_GEM_TX_COUNT][2048];
static uint32_t g_sentLengths[RP1_GEM_TX_COUNT];
static unsigned g_sentCount;

// Send every frame from the TX position up to the first used descriptor.
static void
__ModelTransmit(void)
{
    Rp1GemDescriptor_t* descriptor;
    uint32_t            length;

    for (unsigned i = 0; i < RP1_GEM_TX_COUNT && !g_txJam; i++) {
        descriptor = __ModelDescriptor(RP1_GEM_TBQP, RP1_GEM_TBQPH, g_txPosition);
        if (descriptor->Control & RP1_GEM_TX_USED) {
            return;
        }
        length = descriptor->Control & RP1_GEM_TX_LENGTH_MASK;
        CHECK((descriptor->Control & RP1_GEM_TX_LAST) && length <= sizeof(g_sent[0]));
        memcpy(g_sent[g_sentCount % RP1_GEM_TX_COUNT],
            __Cpu((uint64_t)descriptor->AddressHigh << 32 | descriptor->Address), length);
        g_sentLengths[g_sentCount % RP1_GEM_TX_COUNT] = length;
        g_sentCount++;
        descriptor->Control |= RP1_GEM_TX_USED | g_txErrorBits;
        g_txPosition = (descriptor->Control & RP1_GEM_TX_WRAP) ? 0 : g_txPosition + 1;
    }
}

// Receive one frame into the descriptor at the RX position, as the GEM does:
// the frame goes RP1_GEM_RX_OFFSET bytes into the buffer, then the control
// word, then USED. A descriptor that is still used drops the frame and sets
// RSR.BNA. Returns whether the frame was written.
static bool
__ModelReceive(
    _In_ const uint8_t* frame,
    _In_ uint32_t       length,
    _In_ uint32_t       flags)
{
    Rp1GemDescriptor_t* descriptor;
    uint8_t*            buffer;

    if (!(g_registers[RP1_GEM_NCR / 4] & RP1_GEM_NCR_RE)) {
        return false;
    }
    descriptor = __ModelDescriptor(RP1_GEM_RBQP, RP1_GEM_RBQPH, g_rxPosition);
    if (descriptor->Address & RP1_GEM_RX_USED) {
        g_registers[RP1_GEM_RSR / 4] |= RP1_GEM_RSR_BNA;
        return false;
    }
    CHECK(!(descriptor->Address & 2U) || g_rxPosition == RP1_GEM_RX_COUNT - 1U);
    buffer = __Cpu((uint64_t)descriptor->AddressHigh << 32 | (descriptor->Address & RP1_GEM_RX_ADDRESS_MASK));
    CHECK(!((uintptr_t)buffer & (RP1_GEM_RX_BUFFER_ALIGNMENT - 1)));
    memcpy(buffer + RP1_GEM_RX_OFFSET, frame, length);
    descriptor->Control = length | flags;
    descriptor->Address |= RP1_GEM_RX_USED;
    g_rxPosition = (descriptor->Address & RP1_GEM_RX_WRAP) ? 0 : g_rxPosition + 1;
    return true;
}

// Client packet slots. Each frame starts RP1_GEM_RX_OFFSET bytes into a
// 64-byte aligned slot, as the netadapter pool contract lays them out.
struct EthernetSlot {
    uint8_t* Bytes;
    uint32_t Length;
    uint32_t Space;
    bool     Receive;
    bool     Mapped;
    bool     RangeOpen;
    uint32_t RangeHeadroom;
    uint32_t RangeLength;
    bool     Completed;
    oserr_t  Status;
    uint32_t CompletedLength;
};

#define TEST_SLOT_SIZE 2048U
#define TEST_SLOTS     (2U * ETHERNET_SLOTS)

static _Alignas(64) uint8_t g_slotMemory[TEST_SLOTS][TEST_SLOT_SIZE];
static EthernetSlot_t       g_slots[TEST_SLOTS];
static unsigned             g_receiveDrops[3];
static unsigned             g_faults;
static oserr_t              g_lastFault;
static unsigned             g_beginFails;
static unsigned             g_endFails;

static EthernetSlot_t*
__Slot(
    _In_ unsigned index,
    _In_ bool     receive,
    _In_ uint32_t length)
{
    EthernetSlot_t* slot = &g_slots[index];

    CHECK(index < TEST_SLOTS);
    memset(slot, 0, sizeof(*slot));
    slot->Bytes = g_slotMemory[index] + RP1_GEM_RX_OFFSET;
    slot->Space = TEST_SLOT_SIZE - RP1_GEM_RX_OFFSET;
    slot->Receive = receive;
    slot->Mapped = true;
    slot->Length = receive ? slot->Space : length;
    if (!receive) {
        for (uint32_t i = 0; i < length; i++) {
            slot->Bytes[i] = (uint8_t)(index + i);
        }
    }
    return slot;
}

void*
EthernetPacketBytes(
    _In_ EthernetSlot_t* slot)
{
    return slot->Bytes;
}

uint32_t
EthernetPacketLength(
    _In_ const EthernetSlot_t* slot)
{
    return slot->Length;
}

uint32_t
EthernetPacketSpace(
    _In_ const EthernetSlot_t* slot)
{
    return slot->Space;
}

bool
EthernetPacketIsReceive(
    _In_ const EthernetSlot_t* slot)
{
    return slot->Receive;
}

bool
EthernetPacketHasDma(
    _In_ const EthernetSlot_t* slot)
{
    return slot->Mapped;
}

oserr_t
EthernetPacketBeginDma(
    _In_  EthernetSlot_t* slot,
    _In_  uint32_t        headroom,
    _In_  uint32_t        length,
    _Out_ uint64_t*       addressOut)
{
    CHECK(slot->Mapped && !slot->RangeOpen && !slot->Completed);
    CHECK(headroom <= RP1_GEM_RX_OFFSET && length && length - headroom <= slot->Space);
    if (g_beginFails) {
        g_beginFails--;
        return OS_EOOM;
    }
    slot->RangeOpen = true;
    slot->RangeHeadroom = headroom;
    slot->RangeLength = length;
    *addressOut = __Device(slot->Bytes - headroom);
    return OS_EOK;
}

oserr_t
EthernetPacketEndDma(
    _In_ EthernetSlot_t* slot,
    _In_ uint32_t        completed)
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
    _InOut_ EthernetDevice_t* device,
    _InOut_ EthernetSlot_t*   slot,
    _In_    oserr_t           status,
    _In_    uint32_t          length)
{
    (void)device;
    CHECK(!slot->Completed);
    slot->Completed = true;
    slot->RangeOpen = false;
    slot->Status = status;
    slot->CompletedLength = length;
}

void
EthernetReportReceiveDrop(
    _InOut_ EthernetDevice_t*        device,
    _In_    enum EthernetReceiveDrop reason)
{
    (void)device;
    g_receiveDrops[reason]++;
}

void
EthernetFault(
    _InOut_ EthernetDevice_t* device,
    _In_    oserr_t           status)
{
    (void)device;
    g_faults++;
    g_lastFault = status;
}

// Common adapter stubs. The adapter code itself is tested in session_test.c.
static unsigned g_registrations;
static unsigned g_unregisters;
static unsigned g_cleanups;
static int      g_cleanupFails;
static unsigned g_dmaOpens;
static unsigned g_dmaCloses;
static unsigned g_dmaFrees;
static int      g_storageAcross4GiB;
static uint8_t  g_dmaToken;

oserr_t
EthernetRegister(
    _InOut_ EthernetDevice_t*                        device,
    _In_    uuid_t                                   deviceId,
    _In_    const uint8_t*                           mac,
    _In_    const struct EthernetRegistrationConfig* config)
{
    CHECK(deviceId == 7 && mac != NULL && device->Dma == (struct DMAContext*)&g_dmaToken);
    CHECK(device->Operations != NULL && device->Controller != NULL);
    CHECK(config->Headroom == RP1_GEM_RX_OFFSET && config->Tailroom == RP1_GEM_RX_TAILROOM);
    CHECK(config->BufferAlignment == 2 && config->MinRxSlots == 4 && config->Features == 0);
    CHECK(g_deviceStarts > 0);
    if (g_failure == FailRegister) {
        return OS_EOOM;
    }
    g_registrations++;
    return OS_EOK;
}

void
EthernetUnregister(
    _In_ EthernetDevice_t* device)
{
    (void)device;
    g_unregisters++;
}

oserr_t
EthernetCleanup(
    _InOut_ EthernetDevice_t* device)
{
    (void)device;
    if (g_cleanupFails) {
        g_cleanupFails--;
        return OS_EBUSY;
    }
    g_cleanups++;
    return OS_EOK;
}

oserr_t
EthernetQueuesReset(
    _InOut_ EthernetDevice_t* device)
{
    return device->Operations->Stop(device);
}

oserr_t
EthernetReadConfiguration(
    _InOut_ EthernetDevice_t* device)
{
    struct PhyLink link;
    oserr_t        status;

    status = device->Operations->ReadLink(device, &link);
    if (status != OS_EOK) {
        EthernetFault(device, status);
    }
    return status;
}

void
EthernetPoll(
    _In_ EthernetDevice_t* device)
{
    device->Operations->Poll(device);
}

oserr_t
EthernetDmaAllocate(
    _In_    struct DMAContext*  context,
    _In_    size_t              length,
    _InOut_ struct EthernetDma* storage)
{
    CHECK(context == (struct DMAContext*)&g_dmaToken && storage->Buffer == NULL);
    storage->Data = aligned_alloc(64, (length + 63) & ~(size_t)63);
    CHECK(storage->Data != NULL);
    storage->Buffer = (struct DMABuffer*)storage->Data;
    storage->Address = g_storageAcross4GiB ? 0x1FFFFFF00ULL : __Device(storage->Data);
    return OS_EOK;
}

oserr_t
DMAOpen(
    _In_    uuid_t              device,
    _In_    uint64_t            addressLimit,
    _InOut_ struct DMAContext** contextOut)
{
    CHECK(device == 7 && addressLimit == RP1_GEM_DMA_ADDRESS_LIMIT && *contextOut == NULL);
    CHECK(g_prepares > g_stops);
    if (g_failure == FailDmaOpen) {
        return OS_EPERMISSIONS;
    }
    g_dmaOpens++;
    *contextOut = (struct DMAContext*)&g_dmaToken;
    return OS_EOK;
}

oserr_t
DMAClose(
    _InOut_ struct DMAContext** context)
{
    if (*context != NULL) {
        g_dmaCloses++;
        *context = NULL;
    }
    return OS_EOK;
}

oserr_t
DMAFree(
    _InOut_ struct DMABuffer** buffer)
{
    if (*buffer != NULL) {
        free(*buffer);
        g_dmaFrees++;
        *buffer = NULL;
    }
    return OS_EOK;
}

// Interrupt stubs. The interrupt code itself is tested in rp1_gem_interrupt_test.c.
static oserr_t  g_interruptRegisterStatus;
static unsigned g_interruptRegisters;
static unsigned g_interruptUnregisters;
static int      g_interruptUnregisterFails;
static uint32_t g_interruptCauses;
static uint32_t g_unmaskedCauses;
static unsigned g_unmasks;
// Adapter state releases made before the interrupt was released.
static unsigned g_cleanupsAtUnregister;

oserr_t
Rp1GemInterruptRegister(
    _InOut_ Rp1GemController_t* controller)
{
    // The GEM's causes must be disabled before delivery can start.
    CHECK(controller->Hardware.State == RP1_GEM_HARDWARE_IDENTIFIED && g_idrWrites & QUEUE_BIT(0));
    g_interruptRegisters++;
    controller->Interrupt.State = RP1_GEM_INTERRUPT_EVENT_READY;
    if (g_interruptRegisterStatus != OS_EOK) {
        return g_interruptRegisterStatus;
    }
    controller->Interrupt.State = RP1_GEM_INTERRUPT_ENABLED;
    return OS_EOK;
}

oserr_t
Rp1GemInterruptUnregister(
    _InOut_ Rp1GemController_t* controller)
{
    g_interruptUnregisters++;
    g_cleanupsAtUnregister = g_cleanups;
    if (g_interruptUnregisterFails) {
        g_interruptUnregisterFails--;
        return OS_EBUSY;
    }
    controller->Interrupt.State = RP1_GEM_INTERRUPT_NONE;
    return OS_EOK;
}

uint32_t
Rp1GemInterruptTakeCauses(
    _InOut_ Rp1GemController_t* controller)
{
    uint32_t causes = g_interruptCauses;

    (void)controller;
    g_interruptCauses = 0;
    return causes;
}

void
Rp1GemInterruptResetEvent(
    _InOut_ Rp1GemController_t* controller)
{
    (void)controller;
}

oserr_t
Rp1GemInterruptUnmask(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            causes)
{
    // Causes are only enabled while the GEM runs.
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING || controller->State == RP1_GEM_STATE_READY);
    g_unmasks++;
    g_unmaskedCauses = causes;
    return OS_EOK;
}

static PlatformDevice_t g_device;

static void
__ResetFixture(void)
{
    static const char compatibles[] = "raspberrypi,rp1-gem\0cdns,macb";

    __ResetModel();
    memset(&g_device, 0, sizeof(g_device));
    g_device.Base.Id = 7;
    g_device.Base.Kind = DeviceDescriptionPlatform;
    g_device.Base.Length = sizeof(PlatformDevice_t);
    g_device.Version = PLATFORM_DEVICE_VERSION;
    g_device.CompatibleLength = sizeof(compatibles);
    memcpy(g_device.Compatibles, compatibles, sizeof(compatibles));

    // The Pi 5 tree: phy-reset-gpios of the MAC with phy-reset-duration 5
    // (ms), and no post delay.
    g_configuration = (EthernetFirmware_t) {
        .PhyAddress = 1,
        .Mode = EthernetPhyModeRgmiiId,
        .MaxSpeed = 100,
        .MacPresent = 1,
        .Mac = { 0x2c, 0xcf, 0x67, 0x01, 0x02, 0x03 },
        .Reset = {
            .Source = EthernetResetMacNode,
            .Line = { .Device = 7, .Depth = 1, .NodeIndex = 0, .Property = "phy-reset-gpios" },
            .AssertUs = 5000,
            .DeassertUs = 0
        }
    };
    ResetFakeClear();
    g_resetLineAllowed = __LinePrepared;
    __SetProperties(1, 1, 1);
    g_pclkPosition = 0;
    g_failure = FailNone;
    g_pclkHz = 200000000U;
    g_prepares = g_stops = g_phyResets = g_maps = g_unmaps = 0;
    g_nodeReads = g_nodeDestroys = 0;
    g_stopFails = g_unmapFails = 0;
    g_link = (struct PhyLink) { 1000, 1, 1 };
    g_phyReadFails = 0;
    g_phyInitializeStatus = OS_EOK;
    g_phyStopStatus = OS_EOK;
    g_phyStops = 0;
    g_deviceStarts = 0;
    g_registrations = g_unregisters = g_cleanups = 0;
    g_cleanupFails = 0;
    g_dmaOpens = g_dmaCloses = g_dmaFrees = 0;
    g_storageAcross4GiB = 0;
    g_faults = 0;
    g_lastFault = OS_EOK;
    memset(g_receiveDrops, 0, sizeof(g_receiveDrops));
    g_beginFails = g_endFails = 0;
    g_sentCount = 0;
    g_interruptRegisterStatus = OS_EOK;
    g_interruptRegisters = g_interruptUnregisters = 0;
    g_interruptUnregisterFails = 0;
    g_interruptCauses = 0;
    g_unmaskedCauses = 0;
    g_unmasks = 0;
}

static Rp1GemController_t*
__NewController(void)
{
    Rp1GemController_t* controller = calloc(1, sizeof(Rp1GemController_t));

    CHECK(controller != NULL);
    controller->Device = &g_device.Base;
    controller->Adapter.Controller = controller;
    return controller;
}

static void
__TestMdcDivider(void)
{
    uint32_t divider = 99;

    CHECK(Rp1GemMdioClockDivider(200000000U, &divider) == OS_EOK && divider == RP1_GEM_MDC_DIV96);
    CHECK(Rp1GemMdioClockDivider(20000000U, &divider) == OS_EOK && divider == RP1_GEM_MDC_DIV8);
    CHECK(Rp1GemMdioClockDivider(20000001U, &divider) == OS_EOK && divider == RP1_GEM_MDC_DIV16);
    CHECK(Rp1GemMdioClockDivider(240000000U, &divider) == OS_EOK && divider == RP1_GEM_MDC_DIV96);
    CHECK(Rp1GemMdioClockDivider(240000001U, &divider) == OS_EOK && divider == RP1_GEM_MDC_DIV128);
    CHECK(Rp1GemMdioClockDivider(560000000U, &divider) == OS_EOK && divider == RP1_GEM_MDC_DIV224);
    divider = 99;
    CHECK(Rp1GemMdioClockDivider(560000001U, &divider) == OS_ENOTSUPPORTED && divider == 99);
    CHECK(Rp1GemMdioClockDivider(0, &divider) == OS_ENOTSUPPORTED && divider == 99);
}

static void
__TestMdio(void)
{
    DeviceIo_t   io = { 0 };
    Rp1GemMdio_t mdio = { .Registers = &io };
    MdioBus_t    bus;
    uint16_t     value = 0;
    uint64_t     start;

    __ResetModel();
    g_registers[RP1_GEM_NCR / 4] = RP1_GEM_NCR_MPE;
    CHECK(MdioInitialize(&bus, &g_rp1GemMdioOperations, &mdio, 1) == OS_EOK);

    // A read is a Clause 22 frame with the read operation, the turnaround
    // code, the PHY address and the register number.
    g_phyValue = 0x600d;
    CHECK(MdioRead(&bus, PHY_ID1, &value) == OS_EOK && value == 0x600d);
    CHECK(g_lastFrame == (RP1_GEM_MAN_CLAUSE22 | RP1_GEM_MAN_READ | RP1_GEM_MAN_CODE |
        (1U << RP1_GEM_MAN_PHY_SHIFT) | ((uint32_t)PHY_ID1 << RP1_GEM_MAN_REGISTER_SHIFT)));

    CHECK(MdioWrite(&bus, PHY_BMCR, 0x1200) == OS_EOK);
    CHECK(g_lastFrame == (RP1_GEM_MAN_CLAUSE22 | RP1_GEM_MAN_WRITE | RP1_GEM_MAN_CODE |
        (1U << RP1_GEM_MAN_PHY_SHIFT) | ((uint32_t)PHY_BMCR << RP1_GEM_MAN_REGISTER_SHIFT) | 0x1200));

    // A port that never becomes idle gives up after 100 ms, and no frame is written.
    g_mdioStuck = 1;
    g_frames = 0;
    start = g_time;
    value = 0x1234;
    CHECK(MdioRead(&bus, PHY_ID2, &value) == OS_ETIMEOUT && value == 0x1234);
    CHECK(g_time - start == 100000 && g_frames == 0);
    g_mdioStuck = 0;

    // A failed MAN write and a failed wait are passed on.
    g_failOffset = RP1_GEM_MAN;
    CHECK(MdioRead(&bus, PHY_ID2, &value) == OS_EDEVFAULT);
    g_failOffset = SIZE_MAX;
    g_mdioBusyReads = 1;
    g_delayFails = 1;
    CHECK(MdioRead(&bus, PHY_ID2, &value) == OS_EDEVFAULT);
    g_delayFails = 0;
}

static void
__TestAxi(void)
{
    DeviceFirmwareNode_t node = { 0 };
    DeviceIo_t           io = { 0 };
    Rp1GemAxi_t          axi = { .Fields = 0xff };

    __SetProperties(1, 1, 1);
    CHECK(Rp1GemAxiDecode(&node, &axi) == OS_EOK);
    CHECK(axi.Fields == (RP1_GEM_AXI_READ_PIPE | RP1_GEM_AXI_WRITE_PIPE | RP1_GEM_AXI_WRITE_FILL));
    CHECK(axi.ReadPipe == 8 && axi.WritePipe == 8);

    // Only the fields firmware gives change. The other bits stay.
    __ResetModel();
    g_registers[RP1_GEM_AMP / 4] = 0xF0FE0102;
    CHECK(Rp1GemAxiApply(&io, &axi) == OS_EOK);
    CHECK(g_registers[RP1_GEM_AMP / 4] == 0xF0FF0808);
    g_registers[RP1_GEM_AMP / 4] = 0x00000102;
    __SetProperties(0, 1, 0);
    CHECK(Rp1GemAxiDecode(&node, &axi) == OS_EOK && axi.Fields == RP1_GEM_AXI_WRITE_PIPE);
    CHECK(Rp1GemAxiApply(&io, &axi) == OS_EOK && g_registers[RP1_GEM_AMP / 4] == 0x00000802);

    // No properties leaves AMP untouched without writing it.
    __SetProperties(0, 0, 0);
    CHECK(Rp1GemAxiDecode(&node, &axi) == OS_EOK && axi.Fields == 0);
    g_failOffset = RP1_GEM_AMP;
    CHECK(Rp1GemAxiApply(&io, &axi) == OS_EOK);

    // A failed write and a value that does not stick are errors.
    __SetProperties(1, 0, 0);
    CHECK(Rp1GemAxiDecode(&node, &axi) == OS_EOK);
    CHECK(Rp1GemAxiApply(&io, &axi) == OS_EDEVFAULT);
    g_failOffset = SIZE_MAX;
    g_ignoredOffset = RP1_GEM_AMP;
    g_registers[RP1_GEM_AMP / 4] = 0;
    CHECK(Rp1GemAxiApply(&io, &axi) == OS_EDEVFAULT);
    g_ignoredOffset = SIZE_MAX;

    // A pipeline value in a 32-bit cell or a fill flag with a value is refused.
    axi = (Rp1GemAxi_t) { .Fields = 0xff };
    g_propertyCount = 1;
    g_properties[0] = (struct __Property) { RP1_GEM_AXI_READ_PIPE_PROPERTY, g_word, 4 };
    CHECK(Rp1GemAxiDecode(&node, &axi) == OS_EINVALPARAMS && axi.Fields == 0xff);
    g_properties[0] = (struct __Property) { RP1_GEM_AXI_WRITE_PIPE_PROPERTY, g_word, 4 };
    CHECK(Rp1GemAxiDecode(&node, &axi) == OS_EINVALPARAMS && axi.Fields == 0xff);
    g_properties[0] = (struct __Property) { RP1_GEM_AXI_WRITE_FILL_PROPERTY, g_eight, 1 };
    CHECK(Rp1GemAxiDecode(&node, &axi) == OS_EINVALPARAMS && axi.Fields == 0xff);
}

static void
__TestIdentify(void)
{
    Rp1GemController_t* controller;

    __ResetFixture();
    controller = __NewController();
    CHECK(Rp1GemMacIdentify(controller) == OS_EOK);
    CHECK(controller->Hardware.State == RP1_GEM_HARDWARE_IDENTIFIED);
    CHECK(controller->Hardware.Mid == 0x00070109);
    CHECK(controller->Hardware.QueueMask == 0x7);
    CHECK(controller->Hardware.BusWidth == RP1_GEM_DBW_64);
    CHECK(controller->Hardware.IsrClear == RP1_GEM_ISR_CLEARED_BY_WRITE);

    // DBWDEF 4 is a 128-bit bus, and every other value is 32 bits.
    // IRQCOR set means a read clears ISR.
    g_registers[RP1_GEM_DCFG1 / 4] = (4U << RP1_GEM_DCFG1_DBWDEF_SHIFT) | RP1_GEM_DCFG1_IRQCOR;
    CHECK(Rp1GemMacIdentify(controller) == OS_EOK);
    CHECK(controller->Hardware.BusWidth == RP1_GEM_DBW_128);
    CHECK(controller->Hardware.IsrClear == RP1_GEM_ISR_CLEARED_BY_READ);
    g_registers[RP1_GEM_DCFG1 / 4] = (1U << RP1_GEM_DCFG1_DBWDEF_SHIFT);
    CHECK(Rp1GemMacIdentify(controller) == OS_EOK && controller->Hardware.BusWidth == RP1_GEM_DBW_32);

    // A MACB and a GEM without 64-bit DMA are refused, and nothing is recorded.
    memset(&controller->Hardware, 0, sizeof(controller->Hardware));
    g_registers[RP1_GEM_MID / 4] = 0x0001010c;
    CHECK(Rp1GemMacIdentify(controller) == OS_ENOTSUPPORTED);
    CHECK(controller->Hardware.State == RP1_GEM_HARDWARE_UNKNOWN);
    g_registers[RP1_GEM_MID / 4] = 0x00070109;
    g_registers[RP1_GEM_DCFG6 / 4] = 0x6U;
    CHECK(Rp1GemMacIdentify(controller) == OS_ENOTSUPPORTED);
    CHECK(controller->Hardware.State == RP1_GEM_HARDWARE_UNKNOWN);
    free(controller);
}

static void
__TestStop(void)
{
    Rp1GemController_t* controller;
    uint64_t            start;

    __ResetFixture();
    controller = __NewController();
    CHECK(Rp1GemMacIdentify(controller) == OS_EOK);

    // A running GEM, as a network boot can leave it. The transmitter needs a
    // few checks to halt, the receiver gets its fixed wait, and MDIO stays on.
    g_registers[RP1_GEM_NCR / 4] = RP1_GEM_NCR_TE | RP1_GEM_NCR_RE | RP1_GEM_NCR_MPE;
    g_txHaltReads = 3;
    start = g_time;
    CHECK(Rp1GemMacStop(controller) == OS_EOK);
    CHECK(g_registers[RP1_GEM_NCR / 4] == RP1_GEM_NCR_MPE);
    CHECK(g_time - start == 3 * RP1_GEM_TX_HALT_STEP_US + RP1_GEM_RX_STOP_WAIT_US);
    // Every queue in the mask (0, 1 and 2) has its interrupts disabled and
    // cleared by writing, since IRQCOR is clear.
    CHECK(g_idrWrites == 0x7 && g_isrWrites == 0x7);

    // A stopped GEM costs no waiting.
    start = g_time;
    CHECK(Rp1GemMacStop(controller) == OS_EOK && g_time == start);

    // With IRQCOR set, reading clears ISR, so it is not written.
    g_isrWrites = 0;
    controller->Hardware.IsrClear = RP1_GEM_ISR_CLEARED_BY_READ;
    CHECK(Rp1GemMacStop(controller) == OS_EOK && g_isrWrites == 0);
    controller->Hardware.IsrClear = RP1_GEM_ISR_CLEARED_BY_WRITE;

    // A transmitter that never halts gives up after the Linux limit.
    g_registers[RP1_GEM_NCR / 4] = RP1_GEM_NCR_TE;
    g_txStuck = 1;
    start = g_time;
    CHECK(Rp1GemMacStop(controller) == OS_ETIMEOUT);
    CHECK(g_time - start == RP1_GEM_TX_HALT_TIMEOUT_US);
    CHECK(g_registers[RP1_GEM_NCR / 4] & RP1_GEM_NCR_TE);
    g_txStuck = 0;
    CHECK(Rp1GemMacStop(controller) == OS_EOK && g_registers[RP1_GEM_NCR / 4] == 0);

    // Failed writes, a failed wait and an NCR that keeps the receiver on.
    g_registers[RP1_GEM_NCR / 4] = RP1_GEM_NCR_RE;
    g_failOffset = RP1_GEM_QUEUE_IDR(2);
    CHECK(Rp1GemMacStop(controller) == OS_EDEVFAULT);
    g_failOffset = RP1_GEM_NCR;
    CHECK(Rp1GemMacStop(controller) == OS_EDEVFAULT);
    g_failOffset = SIZE_MAX;
    g_delayFails = 1;
    CHECK(Rp1GemMacStop(controller) == OS_EDEVFAULT);
    g_delayFails = 0;
    g_registers[RP1_GEM_NCR / 4] = RP1_GEM_NCR_RE;
    g_ignoredOffset = RP1_GEM_NCR;
    CHECK(Rp1GemMacStop(controller) == OS_EDEVFAULT);
    g_ignoredOffset = SIZE_MAX;
    CHECK(Rp1GemMacStop(controller) == OS_EOK);

    // A wait that fails after the receiver went off leaves the transmitter
    // on. The retry still gives the receiver its whole wait.
    g_registers[RP1_GEM_NCR / 4] = RP1_GEM_NCR_TE | RP1_GEM_NCR_RE;
    g_delayFails = 1;
    CHECK(Rp1GemMacStop(controller) == OS_EDEVFAULT);
    CHECK(g_registers[RP1_GEM_NCR / 4] == RP1_GEM_NCR_TE);
    g_delayFails = 0;
    start = g_time;
    CHECK(Rp1GemMacStop(controller) == OS_EOK && g_registers[RP1_GEM_NCR / 4] == 0);
    CHECK(g_time - start == RP1_GEM_RX_STOP_WAIT_US);
    free(controller);
}

static void
__TestInitialize(void)
{
    Rp1GemController_t* controller;

    __ResetFixture();
    controller = __NewController();
    CHECK(Rp1GemMacIdentify(controller) == OS_EOK);
    memcpy(controller->Mac, g_configuration.Mac, sizeof(controller->Mac));
    controller->MdcDivider = RP1_GEM_MDC_DIV96;
    controller->Axi = (Rp1GemAxi_t) { .Fields = RP1_GEM_AXI_READ_PIPE | RP1_GEM_AXI_WRITE_PIPE, .ReadPipe = 8, .WritePipe = 4 };
    controller->Link.Applied = (struct PhyLink) { 100, 1, 1 };
    g_registers[RP1_GEM_TSR / 4] = 0x20;

    CHECK(Rp1GemMacInitialize(controller) == OS_EOK);
    CHECK(g_registers[RP1_GEM_USRIO / 4] == RP1_GEM_USRIO_RGMII);
    CHECK(g_registers[RP1_GEM_AMP / 4] == 0x0408);
    CHECK(g_registers[RP1_GEM_NCFGR / 4] == ((RP1_GEM_MDC_DIV96 << RP1_GEM_NCFGR_CLK_SHIFT) |
        (RP1_GEM_DBW_64 << RP1_GEM_NCFGR_DBW_SHIFT) | (2U << RP1_GEM_NCFGR_RBOF_SHIFT) | RP1_GEM_NCFGR_DRFCS));
    CHECK(g_registers[RP1_GEM_SA1B / 4] == 0x0167cf2c);
    CHECK(g_registers[RP1_GEM_SA1T / 4] == 0x0302);
    CHECK(g_registers[RP1_GEM_INTMOD / 4] == (62U | 62U << RP1_GEM_INTMOD_TX_SHIFT));
    CHECK(g_registers[RP1_GEM_NCR / 4] == RP1_GEM_NCR_MPE);
    CHECK(g_registers[RP1_GEM_TSR / 4] == 0 && g_registers[RP1_GEM_RSR / 4] == 0);
    CHECK(g_idrWrites == 0x7);
    CHECK(controller->Link.Applied.Carrier == 0 && controller->Link.Applied.Speed == 0);

    // Each register write that fails, and each setting that does not stick,
    // ends the setup with an error.
    static const size_t failures[] = {
        RP1_GEM_NCR, RP1_GEM_TSR, RP1_GEM_RSR, RP1_GEM_IDR, RP1_GEM_USRIO, RP1_GEM_AMP,
        RP1_GEM_INTMOD, RP1_GEM_NCFGR, RP1_GEM_SA1B, RP1_GEM_SA1T
    };
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        g_failOffset = failures[i];
        CHECK(Rp1GemMacInitialize(controller) == OS_EDEVFAULT);
    }
    g_failOffset = SIZE_MAX;

    static const size_t ignored[] = { RP1_GEM_INTMOD, RP1_GEM_NCFGR, RP1_GEM_SA1B, RP1_GEM_SA1T };
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        g_registers[RP1_GEM_USRIO / 4] = 0;
        g_registers[RP1_GEM_INTMOD / 4] = 0;
        g_registers[RP1_GEM_NCFGR / 4] = 0;
        g_registers[RP1_GEM_SA1B / 4] = 0;
        g_registers[RP1_GEM_SA1T / 4] = 0;
        g_ignoredOffset = ignored[i];
        CHECK(Rp1GemMacInitialize(controller) == OS_EDEVFAULT);
    }
    g_ignoredOffset = SIZE_MAX;

    // USRIO is written, but on a Compute Module 5 it reads back 0 afterwards,
    // as Linux never reads it. That does not stop the setup.
    g_ignoredOffset = RP1_GEM_USRIO;
    g_registers[RP1_GEM_USRIO / 4] = 0;
    CHECK(Rp1GemMacInitialize(controller) == OS_EOK);
    CHECK(g_registers[RP1_GEM_USRIO / 4] == 0);
    g_ignoredOffset = SIZE_MAX;

    // The setup works again once the writes land.
    CHECK(Rp1GemMacInitialize(controller) == OS_EOK);
    free(controller);
}

static void
__TestLink(void)
{
    Rp1GemController_t* controller;
    struct PhyLink      link;
    uint32_t            base;

    __ResetFixture();
    controller = __NewController();
    base = (RP1_GEM_MDC_DIV96 << RP1_GEM_NCFGR_CLK_SHIFT) | RP1_GEM_NCFGR_DRFCS;
    g_registers[RP1_GEM_NCFGR / 4] = base;

    link = (struct PhyLink) { 1000, 1, 1 };
    CHECK(Rp1GemLinkApply(controller, &link) == OS_EOK);
    CHECK(g_registers[RP1_GEM_NCFGR / 4] == (base | RP1_GEM_NCFGR_GBE | RP1_GEM_NCFGR_FD));
    link = (struct PhyLink) { 100, 0, 1 };
    CHECK(Rp1GemLinkApply(controller, &link) == OS_EOK);
    CHECK(g_registers[RP1_GEM_NCFGR / 4] == (base | RP1_GEM_NCFGR_SPD));
    link = (struct PhyLink) { 10, 1, 1 };
    CHECK(Rp1GemLinkApply(controller, &link) == OS_EOK);
    CHECK(g_registers[RP1_GEM_NCFGR / 4] == (base | RP1_GEM_NCFGR_FD));
    CHECK(!memcmp(&controller->Link.Applied, &link, sizeof(link)));

    // A down link is recorded and leaves the GEM alone.
    link = (struct PhyLink) { 0 };
    g_failOffset = RP1_GEM_NCFGR;
    CHECK(Rp1GemLinkApply(controller, &link) == OS_EOK && controller->Link.Applied.Carrier == 0);
    CHECK(g_registers[RP1_GEM_NCFGR / 4] == (base | RP1_GEM_NCFGR_FD));

    // An unknown speed, a failed write and a mode that does not stick.
    link = (struct PhyLink) { 2500, 1, 1 };
    g_failOffset = SIZE_MAX;
    CHECK(Rp1GemLinkApply(controller, &link) == OS_ENOTSUPPORTED);
    link = (struct PhyLink) { 1000, 1, 1 };
    g_failOffset = RP1_GEM_NCFGR;
    CHECK(Rp1GemLinkApply(controller, &link) == OS_EDEVFAULT);
    g_failOffset = SIZE_MAX;
    g_ignoredOffset = RP1_GEM_NCFGR;
    CHECK(Rp1GemLinkApply(controller, &link) == OS_EDEVFAULT);
    g_ignoredOffset = SIZE_MAX;
    CHECK(controller->Link.Applied.Carrier == 0);

    // Rp1GemLinkRead applies a change once, and leaves the GEM alone while
    // reads fail. Two failures in a row report a down link, the third is passed on.
    controller->Link.Applied = (struct PhyLink) { 0 };
    g_link = (struct PhyLink) { 1000, 1, 1 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK);
    CHECK(controller->Link.Applied.Speed == 1000 && link.Carrier);
    g_registers[RP1_GEM_NCFGR / 4] = base;
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK && g_registers[RP1_GEM_NCFGR / 4] == base);

    g_phyReadFails = 3;
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK && !link.Carrier);
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK && !link.Carrier);
    CHECK(controller->Link.Applied.Carrier == 1);
    CHECK(Rp1GemLinkPollInterval(controller) == RP1_GEM_LINK_POLL_INTERVAL_MS);
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_ETIMEOUT && !link.Carrier);
    CHECK(Rp1GemLinkPollInterval(controller) == RP1_GEM_LINK_POLL_FAILED_INTERVAL_MS);
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK && link.Carrier);
    CHECK(controller->Link.ReadFailures == 0);
    CHECK(Rp1GemLinkPollInterval(controller) == RP1_GEM_LINK_POLL_INTERVAL_MS);

    // A link that cannot be applied is reported as down.
    g_link = (struct PhyLink) { 2500, 1, 1 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_ENOTSUPPORTED && !link.Carrier);
    free(controller);
}

static void
__TestCreate(void)
{
    Rp1GemController_t* controller;

    __ResetFixture();
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(controller != NULL);
    g_registers[RP1_GEM_NCR / 4] = RP1_GEM_NCR_TE | RP1_GEM_NCR_RE;
    g_phyValue = 0x600d;

    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    CHECK(controller->State == RP1_GEM_STATE_READY);
    CHECK(controller->Adapter.Controller == controller);
    CHECK(controller->MdcDivider == RP1_GEM_MDC_DIV96);
    CHECK(controller->Axi.Fields == (RP1_GEM_AXI_READ_PIPE | RP1_GEM_AXI_WRITE_PIPE | RP1_GEM_AXI_WRITE_FILL));
    CHECK(g_nodeReads == 1 && g_nodeDestroys == 1);
    CHECK(g_prepares == 1 && g_maps == 1 && g_phyResets == 1);
    CHECK(g_resetLine.Device == 7 && g_resetLine.Depth == 1 && g_resetLine.NodeIndex == 0);
    CHECK(g_resetLine.Entry == 0 && !strcmp(g_resetLine.Property, "phy-reset-gpios"));
    CHECK(!memcmp(controller->Mac, g_configuration.Mac, sizeof(controller->Mac)));
    CHECK(g_registers[RP1_GEM_NCR / 4] == RP1_GEM_NCR_MPE);
    CHECK(g_registers[RP1_GEM_AMP / 4] == (0x0808 | RP1_GEM_AMP_AW2B_FILL));
    CHECK(controller->Phy.Bus == &controller->Bus && controller->Bus.Address == 1);
    CHECK(g_dmaOpens == 1 && g_deviceStarts == 1 && g_registrations == 1);
    CHECK(controller->Adapter.Dma == controller->Dma && controller->Dma != NULL);
    CHECK(g_interruptRegisters == 1 && controller->Interrupt.State == RP1_GEM_INTERRUPT_ENABLED);

    // A second create is refused without touching anything.
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EBUSY);
    CHECK(g_prepares == 1);

    // Teardown unpublishes the adapter, stops the queues, releases the
    // adapter state, then the DMA context, and stops the device last.
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    CHECK(controller->State == RP1_GEM_STATE_DESTROYED);
    CHECK(controller->Hardware.State == RP1_GEM_HARDWARE_UNKNOWN);
    CHECK(g_unregisters == 1 && g_cleanups == 1 && g_dmaCloses == 1 && controller->Dma == NULL);
    // The interrupt goes before the adapter state.
    CHECK(g_interruptUnregisters == 1 && g_cleanupsAtUnregister == 0);
    CHECK(controller->Interrupt.State == RP1_GEM_INTERRUPT_NONE);
    CHECK(g_phyStops == 1 && g_stops == 1 && g_unmaps == 1 && controller->Phy.Bus == NULL);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK && g_stops == 1 && g_dmaCloses == 1);
    free(controller);
}

static void
__TestCreateFailures(void)
{
    Rp1GemController_t* controller;
    uint64_t            start;

    for (enum __Failure failure = FailConfiguration; failure < FailCount; failure++) {
        __ResetFixture();
        g_failure = failure;
        // The pulse's first line request fails.
        g_resetOutputStatus = failure == FailPhyReset ? OS_EDEVFAULT : OS_EOK;
        controller = calloc(1, sizeof(Rp1GemController_t));
        CHECK(controller != NULL);
        CHECK(Rp1GemControllerCreate(controller, &g_device.Base) != OS_EOK);
        CHECK(controller->State != RP1_GEM_STATE_READY);
        CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
        CHECK(controller->State == RP1_GEM_STATE_DESTROYED);

        // A prepared device is always stopped, a mapped window always released
        // and an open DMA context always closed.
        CHECK(g_stops == g_prepares && g_unmaps == g_maps && g_dmaCloses == g_dmaOpens);
        CHECK(g_nodeReads == g_nodeDestroys && g_registrations == 0);
        free(controller);
    }

    // The bundled trees name pclk first. A tree that names it third has its
    // rate read from clock 2, the clock that is pclk.
    __ResetFixture();
    g_pclkPosition = 2;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(controller != NULL);
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    CHECK(controller->PclkIndex == 2 && controller->MdcDivider == RP1_GEM_MDC_DIV96);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    // A node without pclk in clock-names is refused before the device is
    // prepared.
    __ResetFixture();
    g_pclkPosition = UINT32_MAX;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(controller != NULL);
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ENOENT && g_prepares == 0);
    CHECK(g_nodeReads == g_nodeDestroys);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    // A failed release of the line fails the start the same way, after the
    // assert wait, and the PHY is not touched.
    __ResetFixture();
    g_resetSetStatus = OS_ETIMEOUT;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(controller != NULL);
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ETIMEOUT);
    CHECK(g_resetEventCount == 3 && g_resetEvents[2].Call == ResetFakeSet && g_phyResets == 0);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK && g_stops == g_prepares);
    free(controller);

    // Without a reset line nothing is sent, and the PHY is set up all the
    // same.
    __ResetFixture();
    g_configuration.Reset.Source = EthernetResetNone;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(controller != NULL);
    g_resetSleepFails = 1;
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    CHECK(g_resetEventCount == 0 && g_phyResets == 1);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    // When the job cannot sleep, the pulse busy-waits the whole 5 ms between
    // the two line levels instead.
    __ResetFixture();
    g_resetSleepFails = 1;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(controller != NULL);
    start = g_time;
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    CHECK(g_resetEventCount == 2 && g_resetEvents[0].Call == ResetFakeOutput && g_resetEvents[1].Call == ResetFakeSet);
    CHECK(g_time - start >= 5000 && g_phyResets == 1);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    // Wiring the driver cannot run is refused before the device is prepared.
    __ResetFixture();
    g_configuration.Mode = EthernetPhyModeRgmii;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ENOTSUPPORTED && g_prepares == 0);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    __ResetFixture();
    g_configuration.MdioOffset = 0xe14;
    g_configuration.MdioLength = 8;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ENOTSUPPORTED && g_prepares == 0);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    // A device that is not an RP1 GEM is refused before anything is asked.
    __ResetFixture();
    memcpy(g_device.Compatibles, "cdns,macb", sizeof("cdns,macb"));
    g_device.CompatibleLength = sizeof("cdns,macb");
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ENOTSUPPORTED && g_nodeReads == 0);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    // A firmware AXI property of the wrong size, a pclk too fast for MDIO,
    // a window that is not a GEM, and a PHY that fails setup.
    __ResetFixture();
    g_propertyCount = 1;
    g_properties[0] = (struct __Property) { RP1_GEM_AXI_READ_PIPE_PROPERTY, g_word, 4 };
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EINVALPARAMS && g_prepares == 0);
    CHECK(g_nodeReads == 1 && g_nodeDestroys == 1);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    __ResetFixture();
    g_pclkHz = 1000000000U;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ENOTSUPPORTED);
    CHECK(controller->State == RP1_GEM_STATE_PREPARED);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK && g_stops == 1 && g_maps == 0);
    free(controller);

    __ResetFixture();
    g_registers[RP1_GEM_MID / 4] = 0x0001010c;
    g_registers[RP1_GEM_NCR / 4] = RP1_GEM_NCR_TE;
    g_txStuck = 1;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ENOTSUPPORTED);
    // The window never proved to be a GEM, so teardown does not stop it.
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK && g_unmaps == 1);
    CHECK(g_registers[RP1_GEM_NCR / 4] == RP1_GEM_NCR_TE);
    free(controller);

    // Without the interrupt the controller polls. A partial interrupt setup
    // is undone first. If that fails too, creation fails, and teardown
    // retries the release before anything else.
    __ResetFixture();
    g_interruptRegisterStatus = OS_ENOTSUPPORTED;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    CHECK(controller->Interrupt.State == RP1_GEM_INTERRUPT_NONE && g_interruptUnregisters == 1);
    CHECK(Rp1GemControllerProcessInterval(controller) == RP1_GEM_POLL_INTERVAL_MS);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    __ResetFixture();
    g_interruptRegisterStatus = OS_ENOTSUPPORTED;
    g_interruptUnregisterFails = 2;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EBUSY);
    CHECK(g_deviceStarts == 0 && g_registrations == 0);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EBUSY && controller->State == RP1_GEM_STATE_STOPPED);
    CHECK(g_cleanups == 0 && g_dmaCloses == 0);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK && g_cleanups == 1 && g_dmaCloses == 1);
    free(controller);

    __ResetFixture();
    g_phyInitializeStatus = OS_ENOTSUPPORTED;
    g_phyStopStatus = OS_ETIMEOUT;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ENOTSUPPORTED);
    // A PHY that cannot be isolated does not block the release.
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK && g_phyStops == 1 && g_stops == 1);
    free(controller);
}

static void
__TestMacAddress(void)
{
    Rp1GemController_t* controller;

    // Without a firmware address the one the bootloader left in the GEM is used.
    __ResetFixture();
    g_configuration.MacPresent = 0;
    g_registers[RP1_GEM_SA1B / 4] = 0x44332202;
    g_registers[RP1_GEM_SA1T / 4] = 0x6655;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    CHECK(controller->Mac[0] == 0x02 && controller->Mac[1] == 0x22 && controller->Mac[2] == 0x33 &&
          controller->Mac[3] == 0x44 && controller->Mac[4] == 0x55 && controller->Mac[5] == 0x66);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    // An all-zero or group address is not used, and setup fails.
    __ResetFixture();
    g_configuration.MacPresent = 0;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ENOENT);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);

    __ResetFixture();
    g_configuration.Mac[0] = 0x01;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_ENOENT);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);
}

static void
__TestTeardownRetries(void)
{
    Rp1GemController_t* controller;

    // A failed MAC stop keeps the stopping state. Each later step is retried
    // from where it failed, and finished steps are not repeated.
    __ResetFixture();
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    g_registers[RP1_GEM_NCR / 4] |= RP1_GEM_NCR_TE;
    g_txStuck = 1;
    CHECK(Rp1GemControllerShutdown(controller) == OS_ETIMEOUT);
    CHECK(controller->State == RP1_GEM_STATE_STOPPING && controller->Teardown.Failures == 1);
    CHECK(controller->Teardown.NextAttempt == g_time / 1000 + RP1_GEM_TEARDOWN_RETRY_INTERVAL_MS);
    CHECK(g_phyStops == 0 && g_stops == 0);

    // The poll pass waits for the retry time, and doubles the wait after a
    // second failure.
    CHECK(Rp1GemControllerProcess(controller) == RP1_GEM_TEARDOWN_RETRY_INTERVAL_MS);
    CHECK(controller->Teardown.Failures == 1);
    g_time += RP1_GEM_TEARDOWN_RETRY_INTERVAL_MS * 1000ULL;
    (void)Rp1GemControllerProcess(controller);
    CHECK(controller->Teardown.Failures == 2);
    CHECK(controller->Teardown.NextAttempt == g_time / 1000 + 2 * RP1_GEM_TEARDOWN_RETRY_INTERVAL_MS);

    g_txStuck = 0;
    g_stopFails = 1;
    CHECK(Rp1GemControllerShutdown(controller) == OS_EBUSY);
    CHECK(controller->State == RP1_GEM_STATE_STOPPED && g_phyStops == 1 && g_dmaCloses == 1);
    g_unmapFails = 1;
    CHECK(Rp1GemControllerShutdown(controller) == OS_EBUSY);
    CHECK(controller->State == RP1_GEM_STATE_UNMAPPING && g_stops == 1);
    CHECK(Rp1GemControllerShutdown(controller) == OS_EOK);
    CHECK(controller->State == RP1_GEM_STATE_DESTROYED && controller->Teardown.Failures == 0);
    CHECK(g_phyStops == 1 && g_stops == 1 && g_unmaps == 1 && g_dmaCloses == 1);

    // A failed release of the adapter state is retried before anything after it.
    controller->State = RP1_GEM_STATE_STOPPED;
    g_cleanupFails = 1;
    CHECK(Rp1GemControllerDestroy(controller) == OS_EBUSY && controller->State == RP1_GEM_STATE_STOPPED);
    CHECK(g_stops == 1);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK && g_stops == 2);

    // The wait stops doubling at its limit.
    controller->State = RP1_GEM_STATE_STOPPING;
    controller->Hardware.State = RP1_GEM_HARDWARE_IDENTIFIED;
    g_registers[RP1_GEM_NCR / 4] = RP1_GEM_NCR_TE;
    g_txStuck = 1;
    for (unsigned i = 0; i < 10; i++) {
        CHECK(Rp1GemControllerShutdown(controller) == OS_ETIMEOUT);
    }
    CHECK(controller->Teardown.NextAttempt == g_time / 1000 + RP1_GEM_TEARDOWN_RETRY_MAX_INTERVAL_MS);
    free(controller);
}

static void
__TestProcess(void)
{
    Rp1GemController_t* controller;

    __ResetFixture();
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    g_time = 5000000;

    // The first pass reads the link and applies it. Every pass empties the
    // rings, and the link is read once a second. With the interrupt the
    // worker sleeps the maintenance interval.
    g_phyReads = 0;
    CHECK(Rp1GemControllerProcess(controller) == RP1_GEM_MAINTENANCE_INTERVAL_MS);
    CHECK(controller->Link.Applied.Speed == 1000 && g_phyReads == 1);
    CHECK(controller->Link.NextPoll == 5000 + RP1_GEM_LINK_POLL_INTERVAL_MS);
    g_time += 950000;
    CHECK(Rp1GemControllerProcess(controller) == RP1_GEM_MAINTENANCE_INTERVAL_MS);
    CHECK(g_phyReads == 1);
    g_time += 50000;
    CHECK(Rp1GemControllerProcess(controller) == RP1_GEM_MAINTENANCE_INTERVAL_MS);
    CHECK(g_phyReads == 2);
    CHECK(controller->Link.NextPoll == 6000 + RP1_GEM_LINK_POLL_INTERVAL_MS);

    // After three failed reads the session is faulted and the link is read
    // every ten seconds.
    g_phyReadFails = 3;
    for (unsigned i = 0; i < 3; i++) {
        g_time = (uint64_t)controller->Link.NextPoll * 1000;
        (void)Rp1GemControllerProcess(controller);
    }
    CHECK(g_faults == 1 && g_lastFault == OS_ETIMEOUT);
    CHECK(controller->Link.NextPoll == g_time / 1000 + RP1_GEM_LINK_POLL_FAILED_INTERVAL_MS);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    free(controller);
}


// Slots 0 to ETHERNET_SLOTS - 1 are receive slots in these tests, and the
// ones after them transmit slots.
#define TX_SLOT(n) (ETHERNET_SLOTS + (n))

// A created controller with prepared queues, the given link, receiveSlots
// posted receive slots, and the queues started.
static Rp1GemController_t*
__Started(
    _In_ bool     linkUp,
    _In_ unsigned receiveSlots)
{
    Rp1GemController_t* controller;

    __ResetFixture();
    g_link = linkUp ? (struct PhyLink) { 1000, 1, 1 } : (struct PhyLink) { 0 };
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(controller != NULL);
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_EOK);
    for (unsigned i = 0; i < receiveSlots; i++) {
        CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(i, true, 0)) == OS_EOK);
    }
    CHECK(Rp1GemQueuesStart(&controller->Adapter) == OS_EOK);
    return controller;
}

static void
__Finish(
    _In_ Rp1GemController_t* controller)
{
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    CHECK(g_dmaFrees == 1 && g_dmaCloses == 1 && controller->Queues.Storage.Buffer == NULL);
    free(controller);
}

// Fill a frame with a destination address and a pattern after it.
static void
__Frame(
    _Out_ uint8_t*       frame,
    _In_  const uint8_t* destination,
    _In_  uint32_t       length,
    _In_  uint8_t        seed)
{
    memcpy(frame, destination, RP1_GEM_MAC_ADDRESS_SIZE);
    for (uint32_t i = RP1_GEM_MAC_ADDRESS_SIZE; i < length; i++) {
        frame[i] = (uint8_t)(seed + i);
    }
}

static Rp1GemDescriptor_t*
__Tx(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            index)
{
    return Rp1GemQueuesDescriptor(controller, RP1_GEM_TX_RING_OFFSET, index);
}

static Rp1GemDescriptor_t*
__Rx(
    _In_ Rp1GemController_t* controller,
    _In_ uint32_t            index)
{
    return Rp1GemQueuesDescriptor(controller, RP1_GEM_RX_RING_OFFSET, index);
}

static void
__TestQueuesPrepare(void)
{
    Rp1GemController_t* controller;
    Rp1GemDescriptor_t* dummy;
    struct DMABuffer*   storage;
    uint64_t            base;
    uint64_t            buffer;

    __ResetFixture();
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);

    // Old byte swap, checksum, timestamp and buffer size bits are cleared.
    g_registers[RP1_GEM_DMACFG / 4] = RP1_GEM_DMACFG_ENDIA_DESC | RP1_GEM_DMACFG_ENDIA_PKT |
        RP1_GEM_DMACFG_TXCOEN | RP1_GEM_DMACFG_RXEXT | RP1_GEM_DMACFG_TXEXT | (5U << 16) | 4U;
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_EOK);
    CHECK(g_registers[RP1_GEM_DMACFG / 4] == ((24U << RP1_GEM_DMACFG_RXBS_SHIFT) | 16U |
        RP1_GEM_DMACFG_RXBMS_FULL | RP1_GEM_DMACFG_TXPBMS | RP1_GEM_DMACFG_ADDR64));
    CHECK(RP1_GEM_RX_BUFFER_SIZE == 1536 && RP1_GEM_RX_TAILROOM == 20);

    // Queue 0 gets the rings, queues 1 and 2 the dummy descriptor, and queue
    // 3, which the GEM does not have, nothing.
    base = controller->Queues.Storage.Address;
    CHECK(g_registers[RP1_GEM_TBQPH / 4] == (uint32_t)(base >> 32));
    CHECK(g_registers[RP1_GEM_RBQPH / 4] == (uint32_t)(base >> 32));
    CHECK(g_registers[RP1_GEM_TBQP / 4] == (uint32_t)(base + RP1_GEM_TX_RING_OFFSET));
    CHECK(g_registers[RP1_GEM_RBQP / 4] == (uint32_t)(base + RP1_GEM_RX_RING_OFFSET));
    for (uint32_t queue = 1; queue <= 2; queue++) {
        CHECK(g_registers[RP1_GEM_QUEUE_TBQP(queue) / 4] == (uint32_t)(base + RP1_GEM_DUMMY_OFFSET));
        CHECK(g_registers[RP1_GEM_QUEUE_RBQP(queue) / 4] == (uint32_t)(base + RP1_GEM_DUMMY_OFFSET));
    }
    CHECK(g_registers[RP1_GEM_QUEUE_TBQP(3) / 4] == 0 && g_registers[RP1_GEM_QUEUE_RBQP(3) / 4] == 0);

    for (uint32_t i = 0; i < RP1_GEM_TX_COUNT; i++) {
        CHECK(__Tx(controller, i)->Control ==
            (RP1_GEM_TX_USED | (i == RP1_GEM_TX_COUNT - 1 ? RP1_GEM_TX_WRAP : 0)));
    }
    for (uint32_t i = 0; i < RP1_GEM_RX_COUNT; i++) {
        buffer = base + RP1_GEM_BUFFERS_OFFSET + i * RP1_GEM_RX_BUFFER_SIZE;
        CHECK(__Rx(controller, i)->Address ==
            ((uint32_t)buffer | (i == RP1_GEM_RX_COUNT - 1 ? RP1_GEM_RX_WRAP : 0)));
        CHECK(__Rx(controller, i)->AddressHigh == (uint32_t)(buffer >> 32));
        CHECK(__Rx(controller, i)->Control == 0);
    }
    dummy = (Rp1GemDescriptor_t*)(controller->Queues.Storage.Data + RP1_GEM_DUMMY_OFFSET);
    CHECK(dummy->Address == (RP1_GEM_RX_USED | RP1_GEM_RX_WRAP));
    CHECK(dummy->Control == (RP1_GEM_TX_USED | RP1_GEM_TX_WRAP));
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_STOPPED);

    // A second prepare keeps the storage. A DMACFG or ring base that does not
    // stick and a failed write are errors.
    storage = controller->Queues.Storage.Buffer;
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_EOK && controller->Queues.Storage.Buffer == storage);
    g_ignoredOffset = RP1_GEM_DMACFG;
    g_registers[RP1_GEM_DMACFG / 4] = 0;
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_EDEVFAULT);
    g_ignoredOffset = RP1_GEM_RBQPH;
    g_registers[RP1_GEM_RBQPH / 4] = 0x55;
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_EDEVFAULT);
    g_ignoredOffset = SIZE_MAX;
    g_failOffset = RP1_GEM_QUEUE_RBQP(2);
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_EDEVFAULT);
    g_failOffset = SIZE_MAX;
    __Finish(controller);

    // Rings that would cross a 4 GiB boundary cannot share TBQPH and RBQPH.
    __ResetFixture();
    g_storageAcross4GiB = 1;
    controller = calloc(1, sizeof(Rp1GemController_t));
    CHECK(Rp1GemControllerCreate(controller, &g_device.Base) == OS_EOK);
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_ENOTSUPPORTED);
    __Finish(controller);
}

static void
__TestTransmit(void)
{
    Rp1GemController_t* controller;
    EthernetSlot_t*     slot;
    uint32_t            starts;

    // Start with the link up switches the GEM on. The posted receive slots
    // are behind the first descriptors, each given as a whole RX buffer.
    controller = __Started(true, 4);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING);
    CHECK(g_registers[RP1_GEM_NCR / 4] == (RP1_GEM_NCR_MPE | RP1_GEM_NCR_RE | RP1_GEM_NCR_TE));
    for (uint32_t i = 0; i < 4; i++) {
        CHECK(controller->Queues.Receive.Loaded[i] == &g_slots[i] && g_slots[i].RangeOpen);
        CHECK(g_slots[i].RangeHeadroom == RP1_GEM_RX_OFFSET && g_slots[i].RangeLength == RP1_GEM_RX_BUFFER_SIZE);
        CHECK(__Rx(controller, i)->Address == (uint32_t)__Device(g_slotMemory[i]));
    }
    CHECK(controller->Queues.Receive.Loaded[4] == NULL);

    // A frame goes out straight from its slot, with a start request and the
    // NCR read that pushes it through PCIe. The poll completes it.
    slot = __Slot(TX_SLOT(0), false, 100);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EOK);
    CHECK(g_starts == 1 && g_sentCount == 1 && g_sentLengths[0] == 100);
    CHECK(!memcmp(g_sent[0], slot->Bytes, 100) && slot->RangeOpen && slot->RangeHeadroom == 0);
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(slot->Completed && slot->Status == OS_EOK && slot->CompletedLength == 100);

    // A short frame is padded with zeros to the minimum size within its slot.
    slot = __Slot(TX_SLOT(1), false, 20);
    memset(slot->Bytes + 20, 0xAA, 64);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EOK);
    CHECK(g_sentLengths[1] == ETHERNET_MIN_FRAME_SIZE);
    for (uint32_t i = 20; i < ETHERNET_MIN_FRAME_SIZE; i++) {
        CHECK(g_sent[1][i] == 0);
    }
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(slot->Completed && slot->CompletedLength == 20);

    // A lost start request leaves the frame waiting. The poll sees that the
    // transmitter stopped in front of it and starts it again.
    g_dropStarts = 1;
    slot = __Slot(TX_SLOT(2), false, 80);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EOK && g_sentCount == 2);
    starts = g_starts;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_starts == starts + 1 && g_sentCount == 3 && !slot->Completed);
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(slot->Completed && slot->Status == OS_EOK);
    // Nothing waits, so the poll asks for no start.
    starts = g_starts;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_starts == starts);

    // The ring holds one frame less than it has descriptors. Once the
    // transmitter runs again, every frame goes out, and the frames after the
    // wrap use the descriptor marked as the last one.
    g_txJam = 1;
    for (uint32_t i = 0; i < RP1_GEM_TX_CAPACITY; i++) {
        CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(3 + i), false, 64)) == OS_EOK);
    }
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(66), false, 64)) == OS_EBUSY);
    CHECK(!g_slots[TX_SLOT(66)].RangeOpen);
    g_txJam = 0;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_sentCount == 3 + RP1_GEM_TX_CAPACITY);
    Rp1GemTransferPoll(&controller->Adapter);
    for (uint32_t i = 0; i < RP1_GEM_TX_CAPACITY; i++) {
        CHECK(g_slots[TX_SLOT(3 + i)].Completed && g_slots[TX_SLOT(3 + i)].Status == OS_EOK);
    }
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(67), false, 64)) == OS_EOK);
    CHECK(__Tx(controller, RP1_GEM_TX_COUNT - 1)->Control & RP1_GEM_TX_WRAP);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(68), false, 64)) == OS_EOK);
    CHECK(g_sentCount == 5 + RP1_GEM_TX_CAPACITY);
    CHECK(!memcmp(g_sent[(g_sentCount - 1) % RP1_GEM_TX_COUNT], g_slots[TX_SLOT(68)].Bytes, 64));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[TX_SLOT(67)].Completed && g_slots[TX_SLOT(68)].Completed && g_faults == 0);

    // Slots the GEM cannot use are refused and stay unused.
    slot = __Slot(TX_SLOT(69), false, 64);
    slot->Mapped = false;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EINVALPARAMS);
    slot = __Slot(TX_SLOT(69), false, 20);
    slot->Space = 40;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EINVALPARAMS);
    slot = __Slot(TX_SLOT(69), false, 64);
    g_beginFails = 1;
    starts = g_starts;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EOOM && g_starts == starts);

    // A failed start request leaves the frame in the ring, and the caller
    // learns that the GEM may send it.
    g_failOffset = RP1_GEM_NCR;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EINPROGRESS);
    g_failOffset = SIZE_MAX;
    Rp1GemTransferPoll(&controller->Adapter);
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(slot->Completed && slot->Status == OS_EOK);

    // A frame the GEM finished with an error faults the session.
    g_txErrorBits = RP1_GEM_TX_UNDERRUN;
    slot = __Slot(TX_SLOT(70), false, 64);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EOK);
    g_txErrorBits = 0;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(slot->Completed && slot->Status == OS_EDEVFAULT && g_faults == 1 && g_lastFault == OS_EDEVFAULT);

    // A bus error in TSR faults the session and is cleared.
    g_registers[RP1_GEM_TSR / 4] = RP1_GEM_TSR_BEX;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_faults == 2 && g_registers[RP1_GEM_TSR / 4] == 0);

    // A frame that is not sent for five seconds with the link up faults the
    // session.
    g_txJam = 1;
    slot = __Slot(TX_SLOT(71), false, 64);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EOK);
    g_time += RP1_GEM_TX_STALL_TIMEOUT_MS * 1000ULL;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_faults == 2);
    g_time += 1000;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_faults == 3 && g_lastFault == OS_ETIMEOUT);
    __Finish(controller);
}

static void
__TestReceive(void)
{
    Rp1GemController_t* controller;
    EthernetSlot_t*     slot;
    uint8_t             frame[ETHERNET_FRAME_SIZE];
    static const uint8_t other[RP1_GEM_MAC_ADDRESS_SIZE] = { 0x02, 1, 2, 3, 4, 5 };
    static const uint8_t broadcast[RP1_GEM_MAC_ADDRESS_SIZE] = { 255, 255, 255, 255, 255, 255 };
    static const uint32_t whole = RP1_GEM_RX_START_OF_FRAME | RP1_GEM_RX_END_OF_FRAME;

    controller = __Started(true, 4);

    // A frame for us lands in the first slot and completes it, and a
    // broadcast frame lands in the second. Their descriptors get the private
    // buffers, since no slot waits.
    __Frame(frame, controller->Mac, 60, 1);
    CHECK(__ModelReceive(frame, 60, whole));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[0].Completed && g_slots[0].Status == OS_EOK && g_slots[0].CompletedLength == 60);
    CHECK(!memcmp(g_slots[0].Bytes, frame, 60));
    CHECK(controller->Queues.Receive.Loaded[0] == NULL);
    CHECK(__Rx(controller, 0)->Address == (uint32_t)(controller->Queues.Storage.Address + RP1_GEM_BUFFERS_OFFSET));
    CHECK(__Rx(controller, 0)->Control == 0);
    __Frame(frame, broadcast, 342, 4);
    CHECK(__ModelReceive(frame, 342, whole));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[1].Completed && g_slots[1].CompletedLength == 342);
    CHECK(!memcmp(g_slots[1].Bytes, frame, 342));

    // A frame for another address and one with a broken length are dropped,
    // and their slots go back behind the same descriptors. A frame spread
    // over more than one buffer is dropped from a private buffer.
    __Frame(frame, other, 60, 2);
    CHECK(__ModelReceive(frame, 60, whole));
    __Frame(frame, controller->Mac, 60, 3);
    CHECK(__ModelReceive(frame, 10, whole));
    CHECK(__ModelReceive(frame, 60, RP1_GEM_RX_START_OF_FRAME));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_receiveDrops[EthernetReceiveFiltered] == 1 && g_receiveDrops[EthernetReceiveError] == 2);
    for (uint32_t i = 2; i < 4; i++) {
        CHECK(!g_slots[i].Completed && g_slots[i].RangeOpen && controller->Queues.Receive.Loaded[i] == &g_slots[i]);
        CHECK(!(__Rx(controller, i)->Address & RP1_GEM_RX_USED));
    }

    // A full-size frame in a private buffer is copied into a slot posted
    // later. A second waiting slot then moves behind that descriptor.
    slot = __Slot(10, true, 0);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EOK && !slot->RangeOpen);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(11, true, 0)) == OS_EOK);
    __Frame(frame, controller->Mac, ETHERNET_FRAME_SIZE, 5);
    CHECK(__ModelReceive(frame, ETHERNET_FRAME_SIZE, whole));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(slot->Completed && slot->CompletedLength == ETHERNET_FRAME_SIZE);
    CHECK(!memcmp(slot->Bytes, frame, ETHERNET_FRAME_SIZE));
    CHECK(controller->Queues.Receive.Loaded[5] == &g_slots[11] && g_slots[11].RangeOpen);
    CHECK(__Rx(controller, 5)->Address == (uint32_t)__Device(g_slotMemory[11]));

    // A frame for a private buffer with no slot waiting is dropped.
    CHECK(__ModelReceive(frame, 60, whole));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_receiveDrops[EthernetReceiveNoBuffer] == 1);

    // A frame for another address in a private buffer is dropped, and the
    // waiting slot keeps waiting.
    slot = __Slot(12, true, 0);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EOK);
    __Frame(frame, other, 60, 9);
    CHECK(__ModelReceive(frame, 60, whole));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_receiveDrops[EthernetReceiveFiltered] == 2 && !slot->Completed);
    CHECK(controller->Queues.Receive.Loaded[7] == slot);
    __Frame(frame, controller->Mac, 60, 10);

    // A full ring drops the next frame. The poll reports it from RSR.BNA.
    // Frames in private buffers are dropped too, since no slot waits, and
    // the four slots still in the ring complete.
    memset(g_receiveDrops, 0, sizeof(g_receiveDrops));
    for (uint32_t i = 0; i < RP1_GEM_RX_COUNT; i++) {
        CHECK(__ModelReceive(frame, 60, whole));
    }
    CHECK(!__ModelReceive(frame, 60, whole));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_receiveDrops[EthernetReceiveNoBuffer] == 1 + RP1_GEM_RX_COUNT - 4);
    CHECK(g_slots[2].Completed && g_slots[3].Completed && g_slots[11].Completed && g_slots[12].Completed);
    CHECK(g_registers[RP1_GEM_RSR / 4] == 0);

    // Slots the GEM cannot use are refused: not mapped, or a buffer off its
    // alignment. The waiting list holds a full pool.
    slot = __Slot(12, true, 0);
    slot->Mapped = false;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EINVALPARAMS);
    slot = __Slot(12, true, 0);
    slot->Bytes += 4;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, slot) == OS_EINVALPARAMS);
    for (uint32_t i = 0; i < ETHERNET_SLOTS; i++) {
        CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(i), true, 0)) == OS_EOK);
    }
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(12, true, 0)) == OS_EBUSY);
    __Finish(controller);

    // A slot the GEM cannot give back is completed with the error, and so is
    // one that cannot be given to the GEM again.
    controller = __Started(true, 2);
    g_endFails = 1;
    __Frame(frame, controller->Mac, 60, 6);
    CHECK(__ModelReceive(frame, 60, whole));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[0].Completed && g_slots[0].Status == OS_EDEVFAULT);
    CHECK(g_receiveDrops[EthernetReceiveError] == 1);
    __Frame(frame, other, 60, 7);
    CHECK(__ModelReceive(frame, 60, whole));
    g_beginFails = 1;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[1].Completed && g_slots[1].Status == OS_EOOM);
    CHECK(controller->Queues.Receive.Loaded[1] == NULL);

    // The next frame lands in a private buffer and is copied into the first
    // waiting slot. The second waiting slot cannot be given to the GEM, so it
    // is completed with the error and the descriptor takes the third.
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(20, true, 0)) == OS_EOK);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(21, true, 0)) == OS_EOK);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(22, true, 0)) == OS_EOK);
    __Frame(frame, controller->Mac, 60, 8);
    CHECK(__ModelReceive(frame, 60, whole));
    g_beginFails = 1;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[20].Completed && g_slots[20].Status == OS_EOK && !memcmp(g_slots[20].Bytes, frame, 60));
    CHECK(g_slots[21].Completed && g_slots[21].Status == OS_EOOM);
    CHECK(controller->Queues.Receive.Loaded[2] == &g_slots[22] && g_slots[22].RangeOpen);
    __Finish(controller);
}

static void
__TestLinkChanges(void)
{
    Rp1GemController_t* controller;
    struct PhyLink      link;
    uint32_t            starts;

    // Start with the link down leaves the GEM off. A frame waits in the ring
    // without a start request.
    controller = __Started(false, 2);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_WAITING_FOR_LINK);
    CHECK(!(g_registers[RP1_GEM_NCR / 4] & (RP1_GEM_NCR_RE | RP1_GEM_NCR_TE)));
    CHECK(controller->Queues.Receive.Loaded[0] == &g_slots[0]);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(0), false, 100)) == OS_EOK);
    CHECK(g_starts == 0 && g_sentCount == 0);

    // The link comes up: the mode is written, the GEM goes on and the frame
    // goes out.
    g_link = (struct PhyLink) { 1000, 1, 1 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING);
    CHECK((g_registers[RP1_GEM_NCFGR / 4] & RP1_GEM_NCFGR_LINK_MODE) == (RP1_GEM_NCFGR_GBE | RP1_GEM_NCFGR_FD));
    CHECK((g_registers[RP1_GEM_NCR / 4] & (RP1_GEM_NCR_RE | RP1_GEM_NCR_TE)) == (RP1_GEM_NCR_RE | RP1_GEM_NCR_TE));
    CHECK(g_sentCount == 1);
    // Resume switches every cause on, HRESP included.
    CHECK(g_unmasks == 1 && g_unmaskedCauses == RP1_GEM_INTERRUPT_CAUSES);
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[TX_SLOT(0)].Completed);

    // Three frames wait while the transmitter is stuck. Switching the
    // transmitter off for the down link sends its position back to the ring
    // start.
    g_txJam = 1;
    for (uint32_t i = 1; i <= 3; i++) {
        CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(i), false, 60 + i)) == OS_EOK);
    }
    g_link = (struct PhyLink) { 0 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_WAITING_FOR_LINK);
    CHECK(!(g_registers[RP1_GEM_NCR / 4] & (RP1_GEM_NCR_RE | RP1_GEM_NCR_TE)) && g_txPosition == 0);

    // While the link is down, frames are refused by the receiver, new frames
    // wait without a start request, and time does not count as a stall.
    CHECK(!__ModelReceive(g_sent[0], 60, RP1_GEM_RX_START_OF_FRAME | RP1_GEM_RX_END_OF_FRAME));
    starts = g_starts;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(4), false, 64)) == OS_EOK);
    CHECK(g_starts == starts);
    for (uint32_t i = 0; i < 10; i++) {
        g_time += 1000000;
        Rp1GemTransferPoll(&controller->Adapter);
    }
    CHECK(g_faults == 0 && !g_slots[TX_SLOT(1)].Completed);

    // The GEM finished the first waiting frame before the pause, which the
    // poll has not seen yet. The link comes back with another mode. The
    // finished frame completes, the three still waiting move to the ring
    // start, and they go out in order.
    __Tx(controller, 1)->Control |= RP1_GEM_TX_USED;
    g_txJam = 0;
    g_link = (struct PhyLink) { 100, 0, 1 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING);
    CHECK((g_registers[RP1_GEM_NCFGR / 4] & RP1_GEM_NCFGR_LINK_MODE) == RP1_GEM_NCFGR_SPD);
    CHECK(g_slots[TX_SLOT(1)].Completed && g_slots[TX_SLOT(1)].Status == OS_EOK);
    CHECK(controller->Queues.Transmit.Consumer == 0 && controller->Queues.Transmit.Producer == 3);
    CHECK(g_sentCount == 4);
    CHECK(g_sentLengths[1] == 62 && !memcmp(g_sent[1], g_slots[TX_SLOT(2)].Bytes, 62));
    CHECK(g_sentLengths[2] == 63 && !memcmp(g_sent[2], g_slots[TX_SLOT(3)].Bytes, 63));
    CHECK(g_sentLengths[3] == 64 && !memcmp(g_sent[3], g_slots[TX_SLOT(4)].Bytes, 64));
    for (uint32_t i = 3; i < RP1_GEM_TX_COUNT; i++) {
        CHECK(__Tx(controller, i)->Control ==
            (RP1_GEM_TX_USED | (i == RP1_GEM_TX_COUNT - 1 ? RP1_GEM_TX_WRAP : 0)));
    }
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[TX_SLOT(2)].Completed && g_slots[TX_SLOT(3)].Completed && g_slots[TX_SLOT(4)].Completed);

    // A new mode without a down link in between pauses and resumes the GEM.
    g_link = (struct PhyLink) { 1000, 1, 1 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK);
    CHECK((g_registers[RP1_GEM_NCFGR / 4] & RP1_GEM_NCFGR_LINK_MODE) == (RP1_GEM_NCFGR_GBE | RP1_GEM_NCFGR_FD));
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING);

    // A pause that cannot stop the transmitter keeps the queues running and
    // the old link.
    g_registers[RP1_GEM_NCR / 4] |= RP1_GEM_NCR_TE;
    g_txStuck = 1;
    g_link = (struct PhyLink) { 0 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_ETIMEOUT && !link.Carrier);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING && controller->Link.Applied.Carrier == 1);
    g_txStuck = 0;
    __Finish(controller);
}

static void
__TestQueuesStop(void)
{
    Rp1GemController_t* controller;

    // Stop switches the GEM off and forgets every slot. Teardown then
    // releases the storage.
    controller = __Started(true, 3);
    g_txJam = 1;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(0), false, 64)) == OS_EOK);
    CHECK(Rp1GemQueuesStop(&controller->Adapter) == OS_EOK);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_STOPPED);
    CHECK(g_registers[RP1_GEM_NCR / 4] == RP1_GEM_NCR_MPE);
    CHECK(controller->Queues.Transmit.Producer == 0 && controller->Queues.Transmit.Slots[0] == NULL);
    CHECK(controller->Queues.Receive.Loaded[0] == NULL && controller->Queues.Receive.PostedSlots.Count == 0);

    // A stopped controller does nothing on a poll.
    g_registers[RP1_GEM_TSR / 4] = RP1_GEM_TSR_BEX;
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_faults == 0);

    // A stop that fails keeps the queue state, since the GEM may still use
    // the slots.
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_EOK);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(1, true, 0)) == OS_EOK);
    CHECK(Rp1GemQueuesStart(&controller->Adapter) == OS_EOK);
    g_txStuck = 1;
    CHECK(Rp1GemQueuesStop(&controller->Adapter) == OS_ETIMEOUT);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING && controller->Queues.Receive.Loaded[0] == &g_slots[1]);
    g_txStuck = 0;
    __Finish(controller);
}

// Pull the cable, queue one frame while it is out, and plug it back in with
// the given mode. The frame must go out once the link is back.
static void
__CablePull(
    _In_ Rp1GemController_t* controller,
    _In_ struct PhyLink      up,
    _In_ uint32_t            expectedMode,
    _In_ unsigned            slot)
{
    struct PhyLink link;
    unsigned       sent;
    unsigned       unmasks;

    g_idrWrites = 0;
    g_link = (struct PhyLink) { 0 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK && !link.Carrier);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_WAITING_FOR_LINK);
    CHECK(!(g_registers[RP1_GEM_NCR / 4] & (RP1_GEM_NCR_RE | RP1_GEM_NCR_TE)));
    CHECK(g_idrWrites & QUEUE_BIT(0));

    sent = g_sentCount;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(slot), false, 60 + slot)) == OS_EOK);
    CHECK(g_sentCount == sent);

    unmasks = g_unmasks;
    g_link = up;
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK && link.Carrier);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING);
    CHECK((g_registers[RP1_GEM_NCFGR / 4] & RP1_GEM_NCFGR_LINK_MODE) == expectedMode);
    CHECK(g_unmasks == unmasks + 1 && g_unmaskedCauses == RP1_GEM_INTERRUPT_CAUSES);
    CHECK(g_sentCount == sent + 1 && g_sentLengths[sent % RP1_GEM_TX_COUNT] == 60 + slot);
    CHECK(!memcmp(g_sent[sent % RP1_GEM_TX_COUNT], g_slots[TX_SLOT(slot)].Bytes, 60 + slot));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[TX_SLOT(slot)].Completed && g_slots[TX_SLOT(slot)].Status == OS_EOK);
}

static void
__TestLinkModes(void)
{
    Rp1GemController_t* controller;
    static const struct {
        struct PhyLink Link;
        uint32_t       Mode;
    } modes[] = {
        { { 100, 1, 1 },  RP1_GEM_NCFGR_SPD | RP1_GEM_NCFGR_FD },
        { { 100, 0, 1 },  RP1_GEM_NCFGR_SPD },
        { { 10, 1, 1 },   RP1_GEM_NCFGR_FD },
        { { 10, 0, 1 },   0 },
        { { 1000, 1, 1 }, RP1_GEM_NCFGR_GBE | RP1_GEM_NCFGR_FD },
    };

    // A cable pull and a new mode at every speed the GEM supports. Each time
    // the GEM goes off with the link, the frame queued meanwhile waits, and
    // it goes out once the GEM runs in the new mode.
    controller = __Started(true, 2);
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        __CablePull(controller, modes[i].Link, modes[i].Mode, i);
    }
    CHECK(g_faults == 0);
    __Finish(controller);
}

static void
__TestLinkWrap(void)
{
    Rp1GemController_t* controller;
    struct PhyLink      link;
    const uint32_t      first = RP1_GEM_TX_COUNT - 3U;

    // Send and complete frames until the next free descriptor is three from
    // the ring end.
    controller = __Started(true, 2);
    for (uint32_t i = 0; i < first; i++) {
        CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(0), false, 60)) == OS_EOK);
        Rp1GemTransferPoll(&controller->Adapter);
        CHECK(g_slots[TX_SLOT(0)].Completed);
    }
    CHECK(controller->Queues.Transmit.Consumer == first && g_txPosition == first);

    // Five frames wait behind a stuck transmitter, so they wrap past the ring
    // end. The cable comes out, and the GEM finished the first of them
    // before the pause.
    g_txJam = 1;
    for (uint32_t i = 1; i <= 5; i++) {
        CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(i), false, 60 + i)) == OS_EOK);
    }
    g_link = (struct PhyLink) { 0 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK);
    __Tx(controller, first)->Control |= RP1_GEM_TX_USED;

    // With the link back, the finished frame completes and the other four
    // move to the ring start in order. Only the last descriptor wraps.
    g_txJam = 0;
    g_link = (struct PhyLink) { 1000, 1, 1 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &link) == OS_EOK);
    CHECK(g_slots[TX_SLOT(1)].Completed && g_slots[TX_SLOT(1)].Status == OS_EOK);
    CHECK(controller->Queues.Transmit.Consumer == 0 && controller->Queues.Transmit.Producer == 4);
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t sent = (first + i) % RP1_GEM_TX_COUNT;

        CHECK(controller->Queues.Transmit.Slots[i] == &g_slots[TX_SLOT(i + 2)]);
        CHECK(g_sentLengths[sent] == 62 + i && !memcmp(g_sent[sent], g_slots[TX_SLOT(i + 2)].Bytes, 62 + i));
    }
    for (uint32_t i = 0; i < RP1_GEM_TX_COUNT; i++) {
        CHECK(!!(__Tx(controller, i)->Control & RP1_GEM_TX_WRAP) == (i == RP1_GEM_TX_COUNT - 1U));
    }
    Rp1GemTransferPoll(&controller->Adapter);
    for (uint32_t i = 2; i <= 5; i++) {
        CHECK(g_slots[TX_SLOT(i)].Completed && g_slots[TX_SLOT(i)].Status == OS_EOK);
    }
    CHECK(g_faults == 0);
    __Finish(controller);
}

static void
__TestRestart(void)
{
    Rp1GemController_t* controller;
    uint8_t             frame[ETHERNET_FRAME_SIZE];
    uint32_t            sent;
    static const uint32_t whole = RP1_GEM_RX_START_OF_FRAME | RP1_GEM_RX_END_OF_FRAME;

    // Traffic in both directions: one frame sent, one waiting behind a stuck
    // transmitter, and one received frame the poll has not seen.
    controller = __Started(true, 4);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(0), false, 60)) == OS_EOK);
    g_txJam = 1;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(1), false, 61)) == OS_EOK);
    __Frame(frame, controller->Mac, 60, 1);
    CHECK(__ModelReceive(frame, 60, whole));

    // The stop switches the GEM and its interrupts off and forgets every
    // slot. The common code cancels them.
    g_idrWrites = 0;
    CHECK(Rp1GemQueuesStop(&controller->Adapter) == OS_EOK);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_STOPPED);
    CHECK(g_registers[RP1_GEM_NCR / 4] == RP1_GEM_NCR_MPE && (g_idrWrites & QUEUE_BIT(0)));
    for (uint32_t i = 0; i < RP1_GEM_TX_COUNT; i++) {
        CHECK(controller->Queues.Transmit.Slots[i] == NULL && controller->Queues.Receive.Loaded[i] == NULL);
    }

    // Prepare sets the GEM up again, which clears the link mode, and builds
    // clean rings at the same storage.
    g_txJam = 0;
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_EOK);
    CHECK((g_registers[RP1_GEM_NCFGR / 4] & RP1_GEM_NCFGR_LINK_MODE) == 0);
    CHECK(g_registers[RP1_GEM_TBQP / 4] == (uint32_t)(controller->Queues.Storage.Address + RP1_GEM_TX_RING_OFFSET));
    CHECK(g_registers[RP1_GEM_RBQP / 4] == (uint32_t)(controller->Queues.Storage.Address + RP1_GEM_RX_RING_OFFSET));
    for (uint32_t i = 0; i < RP1_GEM_TX_COUNT; i++) {
        CHECK(__Tx(controller, i)->Control == (RP1_GEM_TX_USED | (i == RP1_GEM_TX_COUNT - 1U ? RP1_GEM_TX_WRAP : 0)));
        CHECK(!(__Rx(controller, i)->Address & RP1_GEM_RX_USED));
    }

    // Start with new slots and the link still up. The mode is written again
    // and traffic flows in both directions. The frame that waited before the
    // stop is never sent.
    sent = g_sentCount;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(4, true, 0)) == OS_EOK);
    CHECK(Rp1GemQueuesStart(&controller->Adapter) == OS_EOK);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING);
    CHECK((g_registers[RP1_GEM_NCFGR / 4] & RP1_GEM_NCFGR_LINK_MODE) == (RP1_GEM_NCFGR_GBE | RP1_GEM_NCFGR_FD));
    CHECK(g_sentCount == sent);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(2), false, 62)) == OS_EOK);
    CHECK(g_sentCount == sent + 1 && g_sentLengths[sent % RP1_GEM_TX_COUNT] == 62);
    __Frame(frame, controller->Mac, 70, 2);
    CHECK(__ModelReceive(frame, 70, whole));
    Rp1GemTransferPoll(&controller->Adapter);
    CHECK(g_slots[TX_SLOT(2)].Completed && g_slots[TX_SLOT(2)].Status == OS_EOK);
    CHECK(g_slots[4].Completed && g_slots[4].CompletedLength == 70 && !memcmp(g_slots[4].Bytes, frame, 70));

    // A stop with the cable out and a frame waiting, then a start with the
    // link back at another speed.
    g_link = (struct PhyLink) { 0 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &(struct PhyLink) { 0 }) == OS_EOK);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(3), false, 63)) == OS_EOK);
    CHECK(Rp1GemQueuesStop(&controller->Adapter) == OS_EOK);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_STOPPED && controller->Queues.Transmit.Slots[0] == NULL);
    CHECK(Rp1GemQueuesPrepare(&controller->Adapter) == OS_EOK);
    g_link = (struct PhyLink) { 100, 1, 1 };
    sent = g_sentCount;
    CHECK(Rp1GemQueuesStart(&controller->Adapter) == OS_EOK);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING);
    CHECK((g_registers[RP1_GEM_NCFGR / 4] & RP1_GEM_NCFGR_LINK_MODE) == (RP1_GEM_NCFGR_SPD | RP1_GEM_NCFGR_FD));
    CHECK(g_sentCount == sent);
    CHECK(g_faults == 0);
    __Finish(controller);
}

static void
__TestTeardownTraffic(void)
{
    Rp1GemController_t* controller;

    // Teardown with frames waiting and slots behind RX descriptors stops the
    // GEM before anything is released.
    controller = __Started(true, 4);
    g_txJam = 1;
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(0), false, 60)) == OS_EOK);
    CHECK(Rp1GemControllerDestroy(controller) == OS_EOK);
    CHECK(controller->State == RP1_GEM_STATE_DESTROYED && controller->Queues.State == RP1_GEM_QUEUES_STOPPED);
    CHECK(g_registers[RP1_GEM_NCR / 4] == RP1_GEM_NCR_MPE);
    CHECK(g_dmaFrees == 1 && g_dmaCloses == 1 && g_unregisters == 1);
    free(controller);

    // The same with the cable out. The queues wait for the link, the GEM is
    // already off, and teardown finishes in one attempt.
    controller = __Started(false, 4);
    CHECK(Rp1GemTransferSubmit(&controller->Adapter, __Slot(TX_SLOT(0), false, 60)) == OS_EOK);
    CHECK(Rp1GemControllerShutdown(controller) == OS_EOK);
    CHECK(controller->State == RP1_GEM_STATE_DESTROYED && controller->Teardown.Failures == 0);
    CHECK(g_dmaFrees == 1 && g_dmaCloses == 1);
    free(controller);

    // A cable pull whose pause cannot halt the transmitter faults the
    // session. Teardown then retries the stop until the transmitter halts.
    controller = __Started(true, 4);
    g_txStuck = 1;
    g_link = (struct PhyLink) { 0 };
    CHECK(Rp1GemLinkRead(&controller->Adapter, &(struct PhyLink) { 0 }) == OS_ETIMEOUT);
    CHECK(controller->Queues.State == RP1_GEM_QUEUES_RUNNING);
    CHECK(Rp1GemControllerShutdown(controller) == OS_ETIMEOUT);
    CHECK(controller->State == RP1_GEM_STATE_STOPPING && g_dmaFrees == 0);
    g_txStuck = 0;
    CHECK(Rp1GemControllerShutdown(controller) == OS_EOK);
    CHECK(controller->State == RP1_GEM_STATE_DESTROYED && g_dmaFrees == 1);
    free(controller);
}

int
main(void)
{
    __TestMdcDivider();
    __TestMdio();
    __TestAxi();
    __TestIdentify();
    __TestStop();
    __TestInitialize();
    __TestLink();
    __TestCreate();
    __TestCreateFailures();
    __TestMacAddress();
    __TestTeardownRetries();
    __TestProcess();
    __TestQueuesPrepare();
    __TestTransmit();
    __TestReceive();
    __TestLinkChanges();
    __TestQueuesStop();
    __TestLinkModes();
    __TestLinkWrap();
    __TestRestart();
    __TestTeardownTraffic();
    printf("RP1 GEM tests passed\n");
    return 0;
}
