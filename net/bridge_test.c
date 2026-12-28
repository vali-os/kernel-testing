/**
 * Host tests for the adapter bridge and the stack worker. The adapter registry
 * is replaced by a model that records every call. Every accepted buffer must be
 * released exactly once and every accepted transmit must report one result.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "base/packet/packet-private.h"
#include "core/core.h"
#include "core_access.h"
#include "wire/bridge/bridge-private.h"

#define DEVICE 1
#define PORT   0

typedef struct Fake {
    uint64_t Now;
    // The instance the registry model currently has behind the device and port.
    uint64_t InstanceId;

    // Receive: which tokens are in flight, and how releases behave.
    bool     InFlight[64];
    uint64_t TokenInstance[64];
    uint32_t Released;
    uint32_t ReleaseCalls;
    oserr_t  ReleaseStatus;
    uint32_t ReleaseFailures;

    // Transmit.
    oserr_t  AcquireStatus;
    // Acquire is always busy for this device. The second device is instance 2.
    uuid_t   BusyDevice;
    uuid_t   SubmittedDevices[8];
    uint64_t SubmittedCookies[8];
    uint32_t AcquireBusyCount;
    uint32_t AcquireCalls;
    uint8_t  Slot[2048];
    uint32_t SlotCapacity;
    bool     SlotHeld;
    oserr_t  SubmitStatus;
    oserr_t  CancelStatus;
    uint32_t CancelFailures;
    uint32_t Submitted;
    uint64_t LastCookie;
    uint32_t LastLength;
    NetAdapterTxChecksum_t LastChecksum;
    uint8_t  LastFrame[2048];
    uint32_t Wakes;

    // Completions delivered by the stack.
    uint32_t Completions;
    uint64_t CompletedCookies[16];
    oserr_t  CompletedStatus[16];

    // Frames the handler keeps.
    NetPacketRef_t Kept[4];
    uint32_t       KeptCount;
    bool           Keep;
    NetCore_t*     Core;
} Fake_t;

static uint64_t
FakeClock(
    void* context)
{
    return ((Fake_t*)context)->Now;
}

static oserr_t
FakeRxRelease(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterRxPacket_t* packet)
{
    Fake_t*  fake = context;
    uint32_t id = packet->Private.Storage.Copy.Slot;

    // Like the registry, a call that names another instance than the one the
    // token came from is reported as not found. A held token keeps its adapter
    // from being replaced, so the model checks the token and not the current instance.
    if (id >= 64 || instance != fake->TokenInstance[id]) {
        return OS_ENOENT;
    }

    fake->ReleaseCalls++;
    if (fake->ReleaseFailures != 0) {
        fake->ReleaseFailures--;
        return fake->ReleaseStatus;
    }
    // A token that is not in flight was released before, or never offered.
    CHECK(id < 64 && fake->InFlight[id]);
    fake->InFlight[id] = false;
    fake->Released++;
    memset(packet, 0, sizeof(*packet));
    return OS_EOK;
}

static oserr_t
FakeTxAcquire(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    Fake_t* fake = context;

    if (instance != (device == 2 ? 2 : fake->InstanceId)) {
        return OS_ENOENT;
    }
    if (device == fake->BusyDevice) {
        fake->AcquireCalls++;
        return OS_EBUSY;
    }

    fake->AcquireCalls++;
    if (fake->AcquireBusyCount != 0) {
        fake->AcquireBusyCount--;
        return OS_EBUSY;
    }
    if (fake->AcquireStatus != OS_EOK) {
        return fake->AcquireStatus;
    }
    CHECK(!fake->SlotHeld);
    fake->SlotHeld = true;
    memset(fake->Slot, 0xCC, sizeof(fake->Slot));
    packet->Data = fake->Slot;
    packet->Capacity = fake->SlotCapacity;
    return OS_EOK;
}

static oserr_t
FakeTxSubmit(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet,
             uint32_t length, uint64_t cookie)
{
    Fake_t* fake = context;

    CHECK(instance == (device == 2 ? 2 : fake->InstanceId));

    CHECK(fake->SlotHeld && packet->Data == fake->Slot);
    if (fake->SubmitStatus != OS_EOK) {
        return fake->SubmitStatus;
    }
    if (fake->Submitted < 8) {
        fake->SubmittedDevices[fake->Submitted] = device;
        fake->SubmittedCookies[fake->Submitted] = cookie;
    }
    fake->Submitted++;
    fake->LastCookie = cookie;
    fake->LastLength = length;
    fake->LastChecksum = packet->Checksum;
    memcpy(fake->LastFrame, fake->Slot, length);
    fake->SlotHeld = false;
    memset(packet, 0, sizeof(*packet));
    return OS_EOK;
}

static oserr_t
FakeTxCancel(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    Fake_t* fake = context;

    CHECK(instance == (device == 2 ? 2 : fake->InstanceId));

    if (fake->CancelFailures != 0) {
        fake->CancelFailures--;
        return fake->CancelStatus;
    }
    CHECK(fake->SlotHeld);
    fake->SlotHeld = false;
    memset(packet, 0, sizeof(*packet));
    return OS_EOK;
}

static oserr_t
FakeWake(void* context)
{
    Fake_t* fake = context;
    fake->Wakes++;
    return OS_EOK;
}

static void
FakeCompletion(void* context, uint64_t cookie, oserr_t status)
{
    Fake_t* fake = context;

    CHECK(fake->Completions < 16);
    fake->CompletedCookies[fake->Completions] = cookie;
    fake->CompletedStatus[fake->Completions] = status;
    fake->Completions++;
}

// Handler of a test protocol. It either drops the frame or keeps it.
static void
KeepHandler(
    void*                      context,
    uint64_t                   now,
    NetPacketContext_t*        packets,
    NetPacketRef_t*            packet,
    const NetEthernetHeader_t* header)
{
    Fake_t* fake = context;

    if (fake->Keep && fake->KeptCount < 4) {
        fake->Kept[fake->KeptCount++] = *packet;
        *packet = NET_PACKET_REF_INVALID;
        return;
    }
    CHECK_OK(NetPacketRelease(packets, packet));
}

// Starts the frame of an IP packet with an Ethernet header. The segment follows
// it.
static oserr_t
FakeOutputBuild(void* context, uint64_t now, const NetOutputFrameInput_t* input, NetFrame_t* frame,
                uint32_t* linkHeaderSizeOut)
{
    uint8_t header[14] = { 0 };

    header[12] = 0x08;
    CHECK_OK(NetFrameAppend(frame, header, sizeof(header)));
    *linkHeaderSizeOut = sizeof(header);
    return OS_EOK;
}

#define TEST_ETHERTYPE 0x88B5

// Admission limits for the next stack. Zero means no limit below the pool size.
static uint32_t g_txPerInterface;
static uint32_t g_txControlReserve;
// Descriptors and 256 byte blocks set aside for control packets in the next stack.
static uint32_t g_controlPackets;
static uint32_t g_controlBlocks;

// The source for the driver messages of the next stack. Empty for a stack without
// drivers.
static NetSchedulerSource_t g_adapterSource;

// The model the running test uses. Publish keeps its instance up to date.
static Fake_t* g_current;

// Fills in the configuration of a stack that uses the model as its registry,
// its clock and its completion function.
static void
FillCoreConfig(
    Fake_t*          fake,
    uint32_t         rxRecords,
    uint32_t         txRecords,
    uint32_t         maxExternal,
    NetCoreConfig_t* config)
{
    memset(config, 0, sizeof(*config));
    config->Packets = (NetPacketConfig_t) {
        .MaxPackets = 32, .MaxExternal = maxExternal, .MaxPacketBytes = 4096,
        .BlockPoolCount = 2, .BlockPools = { { 256, 16 }, { 2048, 16 } },
        .ControlPackets = g_controlPackets, .ControlBlocks = { g_controlBlocks }
    };
    config->Bridge.RxRecords = rxRecords;
    config->Bridge.TxRecords = txRecords;
    config->Bridge.TxPerInterface = g_txPerInterface != 0 ? g_txPerInterface : txRecords;
    config->Bridge.TxControlReserve = g_txControlReserve;
    config->Bridge.MaxPorts = 4;
    config->Bridge.RetryNanoseconds = 1000;
    config->Bridge.Backend = (NetBridgeBackend_t) {
        .Context = fake, .RxRelease = FakeRxRelease, .TxAcquire = FakeTxAcquire,
        .TxSubmit = FakeTxSubmit, .TxCancel = FakeTxCancel
    };
    config->Adapters = g_adapterSource;
    config->MaxInterfaces = 4;
    config->MaxRoutes = 4;
    config->MaxAddresses = 4;
    config->MaxTimers = 8;
    config->MaxCommands = 4;
    config->SourceQuota = 8;
    config->MaxItemsPerPass = 16;
    config->MaxPassNanoseconds = 1000000;
    config->Now = FakeClock;
    config->ClockContext = fake;
    config->Wake = FakeWake;
    config->WakeContext = fake;
    config->LinkFrameResult = FakeCompletion;
    config->LinkFrameResultContext = fake;
}

static NetCore_t*
NewCore(
    Fake_t*  fake,
    uint32_t rxRecords,
    uint32_t txRecords,
    uint32_t maxExternal)
{
    NetCoreConfig_t config;
    NetCore_t*      core;

    FillCoreConfig(fake, rxRecords, txRecords, maxExternal, &config);

    memset(fake, 0, sizeof(*fake));
    fake->SlotCapacity = sizeof(fake->Slot);
    fake->Now = 100;
    CHECK_OK(NetCoreCreate(&config, &core));
    CHECK_OK(NetOutputSetBuilder(NetCoreGetOutput(core), NET_FAMILY_IPV4, FakeOutputBuild, fake));
    fake->Core = core;
    g_current = fake;
    CHECK_OK(NetEthernetRegister(NetCoreGetEthernet(core), TEST_ETHERTYPE, KeepHandler, fake));
    return core;
}

static void
Settle(
    NetCore_t* core)
{
    uint32_t pass;
    for (pass = 0; pass < 100 && NetCoreRunPass(core); pass++) {
    }
}

static void
Publish(
    NetCore_t* core,
    uint64_t    instance,
    enum NetAdapterState state,
    uint32_t    mtu,
    bool        carrier)
{
    NetAdapterStatus_t status = { .State = state, .Mtu = mtu, .Mac = { 2, 0, 0, 0, 0, 1 } };
    struct ctt_netadapter_link link = { 0 };

    g_current->InstanceId = instance;

    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, instance, &status);
    if (carrier) {
        link.status = CTT_NETADAPTER_LINK_STATUS_UP;
        NetTestOnLink(NetCoreGetBridge(core), DEVICE, PORT, instance, &link);
    }
}

static void
BringUp(
    NetCore_t* core,
    uint64_t    instance)
{
    Publish(core, instance, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    CHECK_OK(NetCoreSetAdminState(core, DEVICE, PORT, instance, true));
}

static NetBindingRef_t
FindBinding(
    NetCore_t* core,
    uint64_t    instance)
{
    NetBindingRef_t binding;
    CHECK_OK(NetInterfaceTableFindBinding(NetCoreGetInterfaces(core), DEVICE, PORT, instance, &binding));
    return binding;
}

static NetInterfaceRef_t
FindInterface(
    NetCore_t* core,
    uint64_t    instance)
{
    return FindBinding(core, instance).Interface;
}

// Sends a sealed packet as a frame of a sender on the adapter that is attached
// to the interface now. See NetTestSendPacketFrom.
static oserr_t
SendPacketFrom(
    NetCore_t*               core,
    NetPacketRef_t*          frame,
    const NetInterfaceRef_t* interfaceRef,
    enum NetPacketClass      packetClass,
    enum NetFrameSender      sender,
    uint64_t                 cookie)
{
    NetBindingRef_t binding;
    CHECK_OK(NetInterfaceTableGetBinding(NetCoreGetInterfaces(core), interfaceRef, &binding));
    return NetTestSendPacketFrom(core, frame, &binding, packetClass, sender, cookie);
}

// Sends a sealed packet like SendPacketFrom, counted as a frame of UDP.
static oserr_t
SendPacket(
    NetCore_t*               core,
    NetPacketContext_t*      packets,
    NetPacketRef_t*          frame,
    const NetInterfaceRef_t* interfaceRef,
    enum NetPacketClass          packetClass,
    uint64_t                 cookie)
{
    return SendPacketFrom(core, frame, interfaceRef, packetClass, NET_FRAME_SENDER_UDP, cookie);
}

static uint8_t g_frames[64][128];

static NetCore_t* NewCoreWithTakenBuffer(Fake_t* fake, NetBridgeRx_t* rxOut);

// Offers a frame with the test EtherType. The token id says which buffer it is.
static bool
Offer(
    Fake_t*  fake,
    uint32_t id,
    uint32_t length)
{
    NetAdapterRxPacket_t packet;
    bool                 accepted;
    uint32_t             i;

    for (i = 0; i < length; i++) {
        g_frames[id][i] = (uint8_t)(id + i);
    }
    g_frames[id][12] = TEST_ETHERTYPE >> 8;
    g_frames[id][13] = TEST_ETHERTYPE & 0xFF;

    memset(&packet, 0, sizeof(packet));
    packet.Data = g_frames[id];
    packet.Length = length;
    // Every frame carries a checksum result derived from its id, so a test
    // can check that the bridge hands it on unchanged.
    packet.Checksum.Flags = CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE;
    packet.Checksum.Sum = (uint16_t)(0xC000 + id);
    packet.Private.Backing = (id % 2) ? NET_ADAPTER_PACKET_COPY : NET_ADAPTER_PACKET_POOL;
    packet.Private.Storage.Copy.Slot = id;

    CHECK(!fake->InFlight[id]);
    accepted = NetTestOfferRx(NetCoreGetBridge(fake->Core), DEVICE, PORT, fake->InstanceId, &packet);
    if (accepted) {
        fake->InFlight[id] = true;
        fake->TokenInstance[id] = fake->InstanceId;
    }
    return accepted;
}

static NetPacketRef_t
MakeFrame(
    NetPacketContext_t* packets,
    uint32_t            length)
{
    NetPacketRef_t frame = NET_PACKET_REF_INVALID;
    uint8_t        bytes[2048];
    uint32_t       i;

    for (i = 0; i < length; i++) {
        bytes[i] = (uint8_t)(i * 5 + 1);
    }
    // The frame has one slice for the header and one for the payload, so the
    // copy to the adapter slot crosses a slice boundary. Without headroom the
    // prepended header always gets a slice of its own.
    CHECK_OK(NetPacketCreate(packets, 0, &frame));
    CHECK_OK(NetPacketAppendCopy(packets, &frame, bytes + 14, length - 14));
    CHECK_OK(NetPacketPrependCopy(packets, &frame, bytes, 14));
    CHECK_OK(NetPacketSeal(packets, &frame));
    return frame;
}

static void
CheckIdle(
    NetCore_t* core)
{
    CHECK_OK(NetCoreShutdown(core));
    CHECK_OK(NetCoreDestroy(core));
}

typedef struct CommandResult {
    uint32_t Completions;
    oserr_t  Status[8];
    uint64_t Cookie[8];
    uint32_t Calls;
    NetCore_t* CallCore;
} CommandResult_t;

static void
CommandDone(void* context, const NetCommand_t* command, oserr_t status)
{
    CommandResult_t* result = context;

    CHECK(result->Completions < 8);
    result->Status[result->Completions] = status;
    result->Cookie[result->Completions++] = command->Cookie;
}

// Removes the interface of a device and port through the command queue, and
// returns the result that the completion reported.
static oserr_t
SubmitRemove(
    NetCore_t* core,
    uuid_t      device,
    uint32_t    port)
{
    CommandResult_t result = { 0 };
    NetCommand_t    command = {
        .Type = NET_COMMAND_REMOVE_INTERFACE, .Device = device, .Port = port,
        .Completion = CommandDone, .CompletionContext = &result
    };

    CHECK_OK(NetCoreSubmit(core, &command));
    Settle(core);
    CHECK(result.Completions == 1);
    return result.Status[0];
}

static void
TestLifecycle(void)
{
    Fake_t            fake;
    NetCore_t*        core = NewCore(&fake, 4, 4, 4);
    NetInterfaceRef_t first;
    NetBindingRef_t   old;
    NetBindingRef_t   second;
    NetInterface_t    entry;
    NetCoreStats_t    stats;

    // No MTU, no interface.
    Publish(core, 5, NET_ADAPTER_INFO, 0, false);
    Settle(core);
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableFind(NetCoreGetInterfaces(core), DEVICE, PORT, &first));

    // The interface appears with the MTU, and is usable when all three allow it.
    Publish(core, 5, NET_ADAPTER_OPEN, 1400, false);
    Settle(core);
    first = FindInterface(core, 5);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &first, &entry));
    CHECK(entry.Config.Mtu == 1400 && !NetInterfaceIsUsable(&entry));
    CHECK(entry.Binding.InstanceId == 5);
    Publish(core, 5, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    CHECK_OK(NetCoreSetAdminState(core, DEVICE, PORT, 5, true));
    CHECK_STATUS(OS_ENOENT, NetCoreSetAdminState(core, DEVICE, PORT, 6, true));
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &first, &entry));
    CHECK(entry.Config.Mtu == 1500 && NetInterfaceIsUsable(&entry));

    // A burst of changes is coalesced, and the newest state wins.
    Publish(core, 5, NET_ADAPTER_PRIME, 1500, false);
    Publish(core, 5, NET_ADAPTER_START, 1500, false);
    Publish(core, 5, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &first, &entry));
    CHECK(NetInterfaceIsUsable(&entry));

    // A replacement on the same device and port: the old adapter goes first.
    // Two instances published before the worker ran leave only the last one.
    // The interface stays, with its administrative state, and gets a new binding.
    old = FindBinding(core, 5);
    Publish(core, 6, NET_ADAPTER_OPEN, 1500, false);
    Publish(core, 7, NET_ADAPTER_RUNNING, 9000, true);
    Settle(core);
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableFindBinding(NetCoreGetInterfaces(core), DEVICE, PORT, 5, &second));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableFindBinding(NetCoreGetInterfaces(core), DEVICE, PORT, 6, &second));
    second = FindBinding(core, 7);
    CHECK(second.Interface.Slot == first.Slot && second.Interface.Generation == first.Generation);
    CHECK(second.Generation != old.Generation);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &first, &entry));
    CHECK(entry.Config.Mtu == 9000 && entry.Binding.CarrierUp && entry.AdminUp);
    CHECK(entry.Binding.InstanceId == 7 && !NetInterfaceHasBinding(&entry, &old));
    CHECK_STATUS(OS_ENOENT, NetCoreSetAdminState(core, DEVICE, PORT, 5, true));

    // A terminal state detaches the adapter at once. The interface keeps its
    // administrative state and its routes, so a later driver finds them again.
    {
        NetRoute_t route = { .Destination = { .Family = NET_FAMILY_IPV4 }, .PrefixLength = 0, .Interface = first };
        CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(core), &route));
    }
    Publish(core, 7, NET_ADAPTER_CLOSING, 9000, false);
    Settle(core);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &first, &entry));
    CHECK(entry.Binding.InstanceId == 0 && entry.AdminUp && !NetInterfaceIsUsable(&entry));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableFindBinding(NetCoreGetInterfaces(core), DEVICE, PORT, 7, &second));
    {
        NetRouteResult_t result;
        NetPath_t        path;
        NetAddress_t     destination = { .Family = NET_FAMILY_IPV4 };
        CHECK_OK(NetRouteTableLookup(NetCoreGetRoutes(core), &destination, &result));
        CHECK_STATUS(OS_EHOSTUNREACHABLE, NetPathSelect(NetCoreGetRoutes(core), &destination, &path));
    }
    NetCoreGetStats(core, &stats);
    CHECK(stats.InterfacesAdded == 1 && stats.InterfacesRemoved == 0);
    CHECK(stats.BindingsAttached == 2 && stats.BindingsDetached == 2);

    // The next driver on the device and port gets the same interface back, with
    // its routes, and it is usable again without any new configuration.
    Publish(core, 8, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &first, &entry));
    CHECK(entry.Binding.InstanceId == 8 && NetInterfaceIsUsable(&entry));
    {
        NetPath_t    path;
        NetAddress_t destination = { .Family = NET_FAMILY_IPV4 };
        CHECK_OK(NetPathSelect(NetCoreGetRoutes(core), &destination, &path));
        CHECK(path.Interface.Slot == first.Slot && path.Binding.Generation == entry.Binding.Generation);
    }
    // An interface cannot be removed while an adapter is attached.
    CHECK_STATUS(OS_EBUSY, SubmitRemove(core, DEVICE, PORT));
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &first, &entry));
    Publish(core, 8, NET_ADAPTER_CLOSING, 1500, false);
    Settle(core);

    // Removing the interface is explicit. It drops the routes and makes every
    // reference to the interface stale.
    {
        CommandResult_t result = { 0 };
        NetCommand_t    command = {
            .Type = NET_COMMAND_REMOVE_INTERFACE, .Device = DEVICE, .Port = PORT,
            .Completion = CommandDone, .CompletionContext = &result, .Cookie = 1
        };
        CHECK_OK(NetCoreSubmit(core, &command));
        Settle(core);
        CHECK(result.Completions == 1 && result.Status[0] == OS_EOK);
        CHECK_OK(NetCoreSubmit(core, &command));
        Settle(core);
        CHECK(result.Completions == 2 && result.Status[1] == OS_ENOENT);
    }
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableGet(NetCoreGetInterfaces(core), &first, &entry));
    {
        NetRouteResult_t result;
        NetAddress_t     destination = { .Family = NET_FAMILY_IPV4 };
        CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(NetCoreGetRoutes(core), &destination, &result));
    }
    NetCoreGetStats(core, &stats);
    CHECK(stats.InterfacesRemoved == 1 && stats.BindingsAttached == 3 && stats.BindingsDetached == 3);

    // A late carrier report of a removed instance changes nothing.
    {
        struct ctt_netadapter_link link = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
        NetTestOnLink(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, &link);
        Settle(core);
    }
    CHECK_STATUS(OS_ENOENT, NetCoreSetAdminState(core, DEVICE, PORT, 7, true));
    CheckIdle(core);
}

static void
TestReceiveAndRelease(void)
{
    Fake_t           fake;
    NetCore_t*       core = NewCore(&fake, 4, 4, 4);
    NetBridgeStats_t bridgeStats;
    NetAdapterRxPacket_t refused;
    uint32_t         i;

    // Frames of an unknown or not running instance are refused untouched.
    CHECK(!Offer(&fake, 0, 64));
    BringUp(core, 1);
    Publish(core, 1, NET_ADAPTER_PRIME, 1500, true);
    CHECK(!Offer(&fake, 0, 64));
    Publish(core, 1, NET_ADAPTER_RUNNING, 1500, true);

    // Both pool and copy tokens are accepted, read and released once.
    for (i = 0; i < 4; i++) {
        CHECK(Offer(&fake, i, 64 + i));
    }
    // The queue is full. A refused token is not modified, so the adapter keeps it.
    memset(&refused, 0x5A, sizeof(refused));
    CHECK(!NetTestOfferRx(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, &refused));
    CHECK(refused.Length == 0x5A5A5A5A);
    Settle(core);
    CHECK(fake.Released == 4);
    for (i = 0; i < 4; i++) {
        CHECK(!fake.InFlight[i]);
    }

    // Unsupported EtherType would be dropped, the test type is released by the handler.
    CHECK(NetCoreGetEthernet(core)->Received == 4);
    CHECK(NetCoreGetEthernet(core)->Delivered == 4);
    NetBridgeGetStats(NetCoreGetBridge(core), &bridgeStats);
    CHECK(bridgeStats.RxAccepted == 4 && bridgeStats.RxRefusedFull == 1);
    // An unknown instance and one that is not running are refused for the same reason.
    CHECK(bridgeStats.RxRefusedNoPort == 2 && bridgeStats.RxRefusedStopped == 0);

    // Records are reused.
    for (i = 0; i < 8; i++) {
        CHECK(Offer(&fake, 10 + i, 80));
        Settle(core);
    }
    CHECK(fake.Released == 12);
    CheckIdle(core);
}

// The room in the list of waiting frames shrinks with each frame that waits and
// grows when the worker takes one. A frame that a protocol keeps is not in the
// list, and a question changes nothing.
static void
TestRoomForReceivedFrames(void)
{
    Fake_t        fake;
    NetCore_t*    core = NewCore(&fake, 64, 4, 32);
    NetBridge_t*  bridge = NetCoreGetBridge(core);
    NetBridgeRx_t rx;
    uint32_t      i;

    BringUp(core, 1);
    CHECK(NetBridgeRxHasRoom(bridge, 64) && !NetBridgeRxHasRoom(bridge, 65));

    // 64 places have room for a message of 39 frames until 26 frames wait.
    for (i = 0; i < 25; i++) {
        CHECK(Offer(&fake, i, 64));
        CHECK(NetBridgeRxHasRoom(bridge, 39));
    }
    CHECK(Offer(&fake, 25, 64));
    CHECK(!NetBridgeRxHasRoom(bridge, 39) && !NetBridgeRxHasRoom(bridge, 39));
    CHECK(NetBridgeRxHasRoom(bridge, 38) && NetBridgeRxHasWork(bridge));
    CHECK_OK(NetBridgeRxNext(bridge, &rx));
    CHECK(NetBridgeRxHasRoom(bridge, 39) && !NetBridgeRxHasRoom(bridge, 40));
    NetBridgeRxDrop(bridge, &rx);

    // A full list has no room, and room for nothing is always there.
    for (i = 26; i < 64; i++) {
        CHECK(Offer(&fake, i, 64));
    }
    CHECK(NetBridgeRxHasRoom(bridge, 1) && !NetBridgeRxHasRoom(bridge, 2) && NetBridgeRxHasRoom(bridge, 0));

    fake.Keep = true;
    Settle(core);
    CHECK(fake.KeptCount == 4 && NetBridgeRxHasRoom(bridge, 64));
    for (i = 0; i < 4; i++) {
        CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &fake.Kept[i]));
    }
    Settle(core);
    CHECK(fake.Released == 64);
    CheckIdle(core);
}

// The number of frames in the list, counted by a walk.
static uint32_t
CountWaiting(
    NetBridge_t* bridge)
{
    uint32_t count = 0;
    uint32_t index;

    for (index = bridge->RxReady.Head; index != NET_SLOT_NONE; index = bridge->RxLinks[index].Next) {
        count++;
    }
    return count;
}

// The room follows the list over many offers and takes. The list is filled and emptied
// completely and in part, and a refused offer and a take from an empty list change
// nothing.
static void
TestRoomFollowsTheList(void)
{
    static const uint32_t takes[] = { 64, 1, 40, 64, 25, 64 };
    NetAdapterRxPacket_t  refused = { .Data = g_frames[0], .Length = 64 };
    Fake_t                fake;
    NetCore_t*            core = NewCore(&fake, 64, 4, 32);
    NetBridge_t*          bridge = NetCoreGetBridge(core);
    NetSchedulerSource_t  returns;
    NetBridgeRx_t         rx;
    uint32_t              waiting;
    uint32_t              id;
    uint32_t              i;
    uint32_t              k;

    BringUp(core, 1);
    NetBridgeGetReturnSource(bridge, &returns);
    for (i = 0; i < sizeof(takes) / sizeof(takes[0]); i++) {
        for (id = 0; id < 64; id++) {
            if (!fake.InFlight[id]) {
                CHECK(Offer(&fake, id, 64));
            }
            waiting = CountWaiting(bridge);
            CHECK(NetBridgeRxHasRoom(bridge, 64 - waiting) && !NetBridgeRxHasRoom(bridge, 65 - waiting));
        }
        CHECK(CountWaiting(bridge) == 64 && !NetTestOfferRx(bridge, DEVICE, PORT, 1, &refused));
        CHECK(NetBridgeRxHasRoom(bridge, 0) && !NetBridgeRxHasRoom(bridge, 1));

        for (k = 0; k < takes[i]; k++) {
            CHECK_OK(NetBridgeRxNext(bridge, &rx));
            NetBridgeRxDrop(bridge, &rx);
            waiting = CountWaiting(bridge);
            CHECK(NetBridgeRxHasRoom(bridge, 64 - waiting) && !NetBridgeRxHasRoom(bridge, 65 - waiting));
        }
        while (returns.HasWork(returns.Context, fake.Now)) {
            returns.RunOne(returns.Context, fake.Now);
        }
    }
    CHECK_STATUS(OS_ENOENT, NetBridgeRxNext(bridge, &rx));
    CHECK(NetBridgeRxHasRoom(bridge, 64) && !NetBridgeRxHasRoom(bridge, 65));
    CheckIdle(core);
}

// A driver side that always has a message. Each one brings a frame.
static uint32_t g_messages;
static bool     g_messagesEnd;
static uint32_t g_commandsRun;

static bool
FakeHasMessage(void* context, uint64_t now)
{
    return !g_messagesEnd;
}

static void
FakeRunMessage(void* context, uint64_t now)
{
    // The frame of this message is taken in the same round, so none waits here.
    CHECK(!NetBridgeRxHasWork(NetCoreGetBridge(g_current->Core)));
    CHECK(now == g_current->Now);
    // The first message comes before the command of the same round.
    CHECK(g_messages != 0 || g_commandsRun == 0);
    CHECK(Offer(g_current, g_messages % 64, 64));
    g_messages++;
}

static oserr_t
CountCommand(NetCore_t* core, void* context)
{
    g_commandsRun++;
    return OS_EOK;
}

// The source for the driver messages comes first in a round, and what a message
// brings is handled in the same round. It keeps the quota it came with, and without
// one it gets the quota of the others. Endless messages hold back nothing else.
static void
TestAdapterSource(void)
{
    // Three messages with their own quota. Without it the 16 items of a pass are the
    // limit: one command, and rounds of a message, its frame and, from the second
    // one on, the return of the frame before.
    const struct { uint32_t Quota, Messages, Received; } cases[] = { { 3, 3, 3 }, { 0, 6, 5 } };
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = CountCommand };
    uint32_t     i;

    for (i = 0; i < 2; i++) {
        Fake_t     fake;
        NetCore_t* core;

        g_adapterSource = (NetSchedulerSource_t) {
            .HasWork = FakeHasMessage, .RunOne = FakeRunMessage, .Quota = cases[i].Quota
        };
        g_messagesEnd = true;
        core = NewCore(&fake, 64, 4, 32);
        g_adapterSource = (NetSchedulerSource_t) { 0 };
        BringUp(core, 1);

        g_messagesEnd = false;
        g_messages = 0;
        g_commandsRun = 0;
        CHECK_OK(NetCoreSubmit(core, &command));
        CHECK(NetCoreRunPass(core));
        CHECK(g_messages == cases[i].Messages);
        CHECK(g_commandsRun == 1 && NetCoreGetEthernet(core)->Received == cases[i].Received);

        g_messagesEnd = true;
        Settle(core);
        CHECK(fake.Released == g_messages);
        CheckIdle(core);
    }
}

static void
TestAdmissionLimitsAndLifetime(void)
{
    Fake_t         fake;
    NetCore_t*     core = NewCore(&fake, 8, 4, 2);
    NetPacketRef_t clone = NET_PACKET_REF_INVALID;
    NetCoreStats_t stats;

    BringUp(core, 1);

    // The handler keeps the first two frames, which use both external records.
    fake.Keep = true;
    CHECK(Offer(&fake, 0, 64));
    CHECK(Offer(&fake, 1, 64));
    CHECK(Offer(&fake, 2, 64));
    Settle(core);

    // The third frame got no packet, so its buffer went straight back.
    NetCoreGetStats(core, &stats);
    CHECK(stats.RxAdmissionRefused == 1);
    CHECK(fake.Released == 1 && !fake.InFlight[2]);
    CHECK(fake.InFlight[0] && fake.InFlight[1]);

    // A view keeps the buffer alive after the original is gone.
    CHECK(fake.KeptCount == 2);
    CHECK_OK(NetPacketCloneRange(NetCoreGetPackets(core), &fake.Kept[0], 14, 20, &clone));
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &fake.Kept[0]));
    Settle(core);
    CHECK(fake.InFlight[0]);
    {
        uint8_t bytes[20];
        CHECK_OK(NetPacketCopyTo(NetCoreGetPackets(core), &clone, 0, sizeof(bytes), bytes, sizeof(bytes)));
        CHECK(memcmp(bytes, g_frames[0] + 14, 20) == 0);
    }
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &clone));
    Settle(core);
    CHECK(!fake.InFlight[0] && fake.Released == 2);

    // The adapter instance goes away while a frame is still being read. The
    // buffer stays valid until it is released, and is then returned.
    Publish(core, 1, NET_ADAPTER_CLOSED, 1500, false);
    Settle(core);
    CHECK(fake.InFlight[1]);
    {
        uint8_t bytes[64];
        CHECK_OK(NetPacketCopyTo(NetCoreGetPackets(core), &fake.Kept[1], 0, sizeof(bytes), bytes, sizeof(bytes)));
        CHECK(memcmp(bytes, g_frames[1], 64) == 0);
    }
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &fake.Kept[1]));
    Settle(core);
    CHECK(fake.Released == 3 && !fake.InFlight[1]);
    CheckIdle(core);
}

static void
TestStaleInterfaceDropsAreReturned(void)
{
    Fake_t      fake;
    NetCore_t* core = NewCore(&fake, 4, 4, 4);
    NetCoreStats_t stats;

    BringUp(core, 1);
    CHECK(Offer(&fake, 0, 64));
    CHECK(Offer(&fake, 1, 64));

    // The driver is replaced before the worker saw the frames. The frames
    // belong to the old instance, and the new one must not receive them.
    Publish(core, 2, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    NetCoreGetStats(core, &stats);
    CHECK(stats.RxStaleInterface == 2);
    CHECK(NetCoreGetEthernet(core)->Received == 0);
    CHECK(fake.Released == 2);
    CheckIdle(core);
}

static void
TestReleaseFailures(void)
{
    Fake_t           fake;
    NetCore_t*       core;
    NetBridgeStats_t stats;

    // The last part of this test leaves a faulted bridge behind on purpose.
    NET_TEST_KEEP_MEMORY_BEGIN();
    core = NewCore(&fake, 4, 4, 4);
    BringUp(core, 1);

    // Temporary failures keep the token and the record, and retry after the delay.
    fake.ReleaseStatus = OS_EBUSY;
    fake.ReleaseFailures = 2;
    CHECK(Offer(&fake, 0, 64));
    Settle(core);
    CHECK(fake.ReleaseCalls == 1 && fake.InFlight[0]);
    CHECK(NetCoreGetNextDeadline(core) == 100 + 1000);
    fake.Now += 999;
    Settle(core);
    CHECK(fake.ReleaseCalls == 1);
    fake.Now += 1;
    Settle(core);
    CHECK(fake.ReleaseCalls == 2 && fake.InFlight[0]);
    fake.Now += 1000;
    Settle(core);
    CHECK(fake.ReleaseCalls == 3 && !fake.InFlight[0] && fake.Released == 1);
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.RxReturnRetries == 2 && stats.RxReturnFailures == 0);

    // An unknown token is not a success. The record is kept, admission for the
    // interface stops, and the packet layer keeps the charge.
    fake.ReleaseStatus = OS_ENOENT;
    fake.ReleaseFailures = 1;
    CHECK(Offer(&fake, 1, 64));
    Settle(core);
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.RxReturnFailures == 1);
    CHECK(fake.InFlight[1]);
    CHECK(NetCoreGetPackets(core)->Stats.ExternalReturnFailed == 1);
    CHECK(!Offer(&fake, 2, 64));

    // The fault belongs to that instance. A replacement driver on the same
    // device and port gets its frames accepted.
    Publish(core, 2, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    CHECK(Offer(&fake, 3, 64));
    Settle(core);
    CHECK(!fake.InFlight[3]);

    // The faulted buffer keeps the stack from shutting down.
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    NET_TEST_KEEP_MEMORY_END();
}

// A return that failed waits for its retry time. A return that never failed
// must not wait behind it.
static void
TestFreshReturnsPassFailedOnes(void)
{
    Fake_t         fake;
    NetCore_t*     core = NewCore(&fake, 4, 4, 4);

    BringUp(core, 1);
    fake.ReleaseStatus = OS_EBUSY;
    fake.ReleaseFailures = 1;
    CHECK(Offer(&fake, 0, 64));
    Settle(core);
    CHECK(fake.InFlight[0] && fake.ReleaseCalls == 1);

    // Frame 0 now waits until the clock reaches its retry time.
    CHECK(Offer(&fake, 1, 64));
    Settle(core);
    CHECK(!fake.InFlight[1] && fake.InFlight[0]);
    fake.Now += 1000;
    Settle(core);
    CHECK(!fake.InFlight[0]);

    // The same for returns of imported buffers, which use the packet layer.
    fake.Keep = true;
    CHECK(Offer(&fake, 2, 64));
    CHECK(Offer(&fake, 3, 64));
    Settle(core);
    fake.Keep = false;
    fake.ReleaseFailures = 1;
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &fake.Kept[0]));
    Settle(core);
    CHECK(fake.InFlight[2]);
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &fake.Kept[1]));
    Settle(core);
    CHECK(!fake.InFlight[3] && fake.InFlight[2]);
    fake.Now += 1000;
    Settle(core);
    CHECK(!fake.InFlight[2]);
    CheckIdle(core);
}

// The hooks wake nobody. They run on the worker, which must see their work before it
// sleeps. A pass reports that it has more work. A report or a transmit result can also
// come after the pass, when the worker visits the ports, so both make the stack due at
// once.
static void
TestReportsAreSeenWithoutAWake(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetPacketContext_t* packets = NetCoreGetPackets(core);
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;
    uint32_t            wakes;

    BringUp(core, 1);
    CHECK(NetCoreGetNextDeadline(core) == NET_TIME_NONE);
    wakes = fake.Wakes;

    Publish(core, 1, NET_ADAPTER_PRIME, 1500, true);
    CHECK(fake.Wakes == wakes && NetCoreGetNextDeadline(core) == 0);
    NetTestOnRemoved(NetCoreGetBridge(core), DEVICE, PORT, 1);
    CHECK(fake.Wakes == wakes && NetCoreGetNextDeadline(core) == 0);
    Settle(core);
    CHECK(NetCoreGetNextDeadline(core) == NET_TIME_NONE);

    BringUp(core, 2);
    wakes = fake.Wakes;
    CHECK(Offer(&fake, 0, 64));
    CHECK(fake.Wakes == wakes);
    Settle(core);

    interfaceRef = FindInterface(core, 2);
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 7));
    CHECK(NetCoreGetNextDeadline(core) == NET_TIME_NONE);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, 2, fake.LastCookie, OS_EOK);
    CHECK(fake.Wakes == wakes && NetCoreGetNextDeadline(core) == 0);
    Settle(core);
    CHECK(fake.Completions == 1 && NetCoreGetNextDeadline(core) == NET_TIME_NONE);
    CheckIdle(core);
}

// Checks that each receive record is in the one list that its state names, or in none
// if its state names none.
static void
CheckReceiveLists(
    NetBridge_t* bridge)
{
    const struct { const NetIndexList_t* List; enum NetBridgeRxState State; } lists[] = {
        { &bridge->RxFree, NET_BRIDGE_RX_FREE }, { &bridge->RxReady, NET_BRIDGE_RX_READY },
        { &bridge->RxDropped, NET_BRIDGE_RX_DROPPED }, { &bridge->RxDroppedRetry, NET_BRIDGE_RX_DROPPED }
    };
    uint32_t listed = 0;
    uint32_t expected = 0;
    uint32_t index;
    uint32_t i;

    for (i = 0; i < 4; i++) {
        for (index = lists[i].List->Head; index != NET_SLOT_NONE; index = bridge->RxLinks[index].Next) {
            CHECK(bridge->Rx[index].State == lists[i].State);
            CHECK(++listed <= bridge->Config.RxRecords);
        }
    }
    for (i = 0; i < bridge->Config.RxRecords; i++) {
        enum NetBridgeRxState state = bridge->Rx[i].State;

        expected += state == NET_BRIDGE_RX_FREE || state == NET_BRIDGE_RX_READY || state == NET_BRIDGE_RX_DROPPED;
    }
    CHECK(listed == expected);
}

// The four receive lists share their links, so a record is never in two of them. The
// test takes records through every list and looks after each step.
static void
TestReceiveRecordIsInOneList(void)
{
    Fake_t        fake;
    NetCore_t*    core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*  bridge = NetCoreGetBridge(core);
    NetBridgeRx_t first;
    NetBridgeRx_t second;
    uint32_t      i;

    BringUp(core, 1);
    CheckReceiveLists(bridge);
    for (i = 0; i < 4; i++) {
        CHECK(Offer(&fake, i, 64));
        CheckReceiveLists(bridge);
    }
    CHECK_OK(NetBridgeRxNext(bridge, &first));
    CHECK_OK(NetBridgeRxNext(bridge, &second));
    CheckReceiveLists(bridge);
    NetBridgeRxDrop(bridge, &second);
    NetBridgeRxDrop(bridge, &first);
    CheckReceiveLists(bridge);

    // The return of both dropped buffers fails for now. One of the other two frames is
    // kept, and the last one gets a packet too.
    fake.ReleaseStatus = OS_EBUSY;
    fake.ReleaseFailures = 2;
    fake.Keep = true;
    Settle(core);
    CHECK(fake.ReleaseCalls == 2 && fake.KeptCount == 2 && bridge->RxDroppedRetry.Head == second.Index);
    CheckReceiveLists(bridge);
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &fake.Kept[0]));
    Settle(core);
    CheckReceiveLists(bridge);

    fake.Now += 1000;
    Settle(core);
    CHECK(fake.Released == 3);
    CheckReceiveLists(bridge);
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &fake.Kept[1]));
    Settle(core);
    CHECK(fake.Released == 4);
    CheckReceiveLists(bridge);
    CheckIdle(core);
}

// A dropped buffer whose return failed for now has no packet, so only its record shows
// that the adapter waits for it. The stack is not idle and is not freed until it is back.
static void
TestDroppedBufferKeepsTheStack(void)
{
    Fake_t        fake;
    NetBridgeRx_t rx;
    NetCore_t*    core = NewCoreWithTakenBuffer(&fake, &rx);

    NetBridgeRxDrop(NetCoreGetBridge(core), &rx);
    CHECK(!NetBridgeIsIdle(NetCoreGetBridge(core)));
    fake.ReleaseStatus = OS_EBUSY;
    fake.ReleaseFailures = 1;
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    CHECK(fake.InFlight[0]);
    fake.Now += 1000;
    CheckIdle(core);
    CHECK(fake.Released == 1);
}

// A driver was replaced. A frame of the old instance that comes late is refused, also
// before the worker has read the report, and the frames of the new one are taken.
static void
TestLateFrameOfOldInstanceIsRefused(void)
{
    Fake_t           fake;
    NetCore_t*       core = NewCore(&fake, 4, 4, 4);
    NetBridgeStats_t stats;

    BringUp(core, 1);
    Publish(core, 2, NET_ADAPTER_RUNNING, 1500, true);
    fake.InstanceId = 1;
    CHECK(!Offer(&fake, 0, 64));
    Settle(core);
    CHECK(!Offer(&fake, 0, 64));
    fake.InstanceId = 2;
    CHECK(Offer(&fake, 0, 64));
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.RxRefusedNoPort == 2 && stats.RxAccepted == 1);
    Settle(core);
    CHECK(fake.Released == 1);
    CheckIdle(core);
}

// A stopped bridge takes no frame, also from an adapter that runs.
static void
TestStoppedBridgeRefusesFrames(void)
{
    Fake_t           fake;
    NetCore_t*       core = NewCore(&fake, 4, 4, 4);
    NetBridgeStats_t stats;

    BringUp(core, 1);
    NetBridgeStopAdmission(NetCoreGetBridge(core));
    CHECK(!Offer(&fake, 0, 64));
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.RxRefusedStopped == 1 && stats.RxRefusedNoPort == 0);
    CheckIdle(core);
}

// The port entry of a removed device is freed after its last received buffer went back.
// Until then the entry is not given to another device. The bridge has four entries.
static void
TestPortEntryOutlivesItsBuffers(void)
{
    Fake_t             fake;
    NetCore_t*         core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*       bridge = NetCoreGetBridge(core);
    NetAdapterStatus_t running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    NetBridgeStats_t   stats;
    uuid_t             device;

    BringUp(core, 1);
    fake.Keep = true;
    CHECK(Offer(&fake, 0, 64));
    Settle(core);
    CHECK(fake.KeptCount == 1);

    // The interface goes with the removal, so only the buffer keeps the entry.
    NetTestOnRemoved(bridge, DEVICE, PORT, 1);
    Publish(core, 1, NET_ADAPTER_CLOSED, 1500, false);
    Settle(core);
    for (device = 20; device < 24; device++) {
        NetTestOnState(bridge, device, 0, device, &running);
    }
    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.LifecycleDropped == 1);
    CHECK(bridge->Ports[bridge->Rx[0].PortIndex].Device == DEVICE);

    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &fake.Kept[0]));
    Settle(core);
    CHECK(fake.Released == 1);
    NetTestOnState(bridge, 23, 0, 23, &running);
    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.LifecycleDropped == 1);
    CheckIdle(core);
}

static oserr_t
CommandCall(NetCore_t* core, void* context)
{
    CommandResult_t* result = context;

    // The call runs on the worker, with the stack in its hands.
    result->Calls++;
    result->CallCore = core;
    return OS_EOK;
}

// Other threads change state through commands only. The worker runs them in
// order with the rest of its work and reports each result once.
static void
TestCommands(void)
{
    Fake_t          fake;
    NetCore_t*      core = NewCore(&fake, 4, 4, 4);
    CommandResult_t result = { 0 };
    NetCommand_t    command;
    NetInterface_t  entry;
    NetRouteResult_t route;
    NetAddress_t    destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 1, 2, 3 } };
    NetInterfaceRef_t interfaceRef;

    Publish(core, 1, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    interfaceRef = FindInterface(core, 1);

    memset(&command, 0, sizeof(command));
    CHECK_STATUS(OS_EINVALPARAMS, NetCoreSubmit(core, &command));
    command.Type = NET_COMMAND_CALL;
    CHECK_STATUS(OS_EINVALPARAMS, NetCoreSubmit(core, &command));

    // Nothing changes before the worker runs the command.
    command = (NetCommand_t) {
        .Type = NET_COMMAND_SET_ADMIN_STATE, .Device = DEVICE, .Port = PORT, .InstanceId = 1,
        .AdminUp = true, .Completion = CommandDone, .CompletionContext = &result, .Cookie = 11
    };
    CHECK_OK(NetCoreSubmit(core, &command));
    CHECK(fake.Wakes > 0);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &interfaceRef, &entry));
    CHECK(!entry.AdminUp && result.Completions == 0);

    // A route is described with the instance, and the worker finds the interface.
    command = (NetCommand_t) {
        .Type = NET_COMMAND_ROUTE_ADD, .Device = DEVICE, .Port = PORT, .InstanceId = 1,
        .Route = { .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 0 } }, .PrefixLength = 8, .Metric = 5 },
        .Completion = CommandDone, .CompletionContext = &result, .Cookie = 12
    };
    CHECK_OK(NetCoreSubmit(core, &command));
    command.Cookie = 13;
    command.InstanceId = 9;
    CHECK_OK(NetCoreSubmit(core, &command));
    // The queue holds four commands. A fifth is refused and has no completion.
    command = (NetCommand_t) { .Type = NET_COMMAND_CALL, .Function = CommandCall, .FunctionContext = &result,
                               .Completion = CommandDone, .CompletionContext = &result, .Cookie = 14 };
    CHECK_OK(NetCoreSubmit(core, &command));
    command.Cookie = 15;
    CHECK_STATUS(OS_EBUSY, NetCoreSubmit(core, &command));

    Settle(core);
    CHECK(result.Completions == 4);
    CHECK(result.Cookie[0] == 11 && result.Status[0] == OS_EOK);
    CHECK(result.Cookie[1] == 12 && result.Status[1] == OS_EOK);
    // A command for another instance than the current one fails.
    CHECK(result.Cookie[2] == 13 && result.Status[2] == OS_ENOENT);
    CHECK(result.Cookie[3] == 14 && result.Status[3] == OS_EOK && result.Calls == 1 && result.CallCore == core);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &interfaceRef, &entry));
    CHECK(entry.AdminUp);
    CHECK_OK(NetRouteTableLookup(NetCoreGetRoutes(core), &destination, &route));
    CHECK(route.Metric == 5 && route.Interface.Slot == interfaceRef.Slot);

    // Removing the route, and a repeat that finds nothing to remove.
    command = (NetCommand_t) {
        .Type = NET_COMMAND_ROUTE_REMOVE, .Device = DEVICE, .Port = PORT, .InstanceId = 1,
        .Route = { .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 0 } }, .PrefixLength = 8, .Metric = 5 },
        .Completion = CommandDone, .CompletionContext = &result, .Cookie = 16
    };
    CHECK_OK(NetCoreSubmit(core, &command));
    command.Cookie = 17;
    CHECK_OK(NetCoreSubmit(core, &command));
    Settle(core);
    CHECK(result.Completions == 6 && result.Status[4] == OS_EOK && result.Status[5] == OS_ENOENT);
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(NetCoreGetRoutes(core), &destination, &route));

    // After the shutdown has started, nothing new is accepted.
    CHECK_OK(NetCoreShutdown(core));
    CHECK_STATUS(OS_ENOTCONNECTED, NetCoreSubmit(core, &command));
    CHECK_OK(NetCoreDestroy(core));
}

// An adapter that has no free slot only refuses the frames of its own
// interface. The refusal comes at once and the bridge keeps nothing, so it
// does not ask that adapter again by itself. The sender does, when it tries
// again.
static void
TestBusyAdapterOnlyRefusesItsOwnFrames(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 8, 4);
    NetPacketContext_t* packets;
    NetAdapterStatus_t  running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    struct ctt_netadapter_link up = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
    NetInterfaceRef_t   first;
    NetInterfaceRef_t   second;
    NetPacketRef_t      refused;
    NetPacketRef_t      frame;
    NetBridgeStats_t    stats;
    uint32_t            i;

    BringUp(core, 1);
    NetTestOnState(NetCoreGetBridge(core), 2, 0, 2, &running);
    NetTestOnLink(NetCoreGetBridge(core), 2, 0, 2, &up);
    Settle(core);
    CHECK_OK(NetCoreSetAdminState(core, 2, 0, 2, true));
    packets = NetCoreGetPackets(core);
    first = FindInterface(core, 1);
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), 2, 0, &second));

    // The adapter of the second device is busy. Its frame is refused and stays
    // with the sender, and the frame for the healthy first device goes out.
    fake.BusyDevice = 2;
    refused = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &refused, &second, NET_PACKET_CLASS_DATA, 21));
    CHECK(NetPacketRefIsValid(&refused));
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &first, NET_PACKET_CLASS_DATA, 11));
    CHECK(fake.Submitted == 1 && fake.SubmittedDevices[0] == DEVICE);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.SubmittedCookies[0], OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 11);

    // The refusal took no record and left no work behind. However often the
    // worker runs and however much time passes, the adapter is not asked.
    CHECK(fake.AcquireCalls == 2);
    for (i = 0; i < 5; i++) {
        fake.Now += 1000;
        Settle(core);
    }
    CHECK(fake.AcquireCalls == 2);
    CHECK(NetCoreGetNextDeadline(core) == NET_TIME_NONE);
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.TxBusy == 1 && stats.TxAccepted == 1 && stats.TxAborted == 0);

    // When the adapter has a slot again, the sender tries the same frame
    // again and it goes out.
    fake.BusyDevice = 0;
    CHECK_OK(SendPacket(core, packets, &refused, &second, NET_PACKET_CLASS_DATA, 21));
    CHECK(!NetPacketRefIsValid(&refused));
    CHECK(fake.Submitted == 2 && fake.SubmittedDevices[1] == 2);
    NetTestOnTransmitted(NetCoreGetBridge(core), 2, 0, 2, fake.SubmittedCookies[1], OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 2 && fake.CompletedCookies[1] == 21);
    CHECK_OK(NetCoreShutdown(core));
    CHECK_OK(NetCoreDestroy(core));
}

// One interface that cannot send holds at most its own share of the records, so
// the other interfaces can still admit frames. The control reserve stays free
// for control frames while data frames have used everything else.
static void
TestTransmitAdmissionLimits(void)
{
    Fake_t              fake;
    NetCore_t*          core;
    NetPacketContext_t* packets;
    NetAdapterStatus_t  running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    struct ctt_netadapter_link up = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
    NetInterfaceRef_t   first;
    NetInterfaceRef_t   second;
    NetPacketRef_t      frame;
    uint32_t            i;
    // Fills six data places: four of them hold frames of UDP, and one is kept
    // for each of the other two senders.
    const enum NetFrameSender senders[6] = {
        NET_FRAME_SENDER_UDP, NET_FRAME_SENDER_UDP, NET_FRAME_SENDER_UDP, NET_FRAME_SENDER_UDP,
        NET_FRAME_SENDER_ICMP, NET_FRAME_SENDER_TCP
    };

    g_txPerInterface = 3;
    g_txControlReserve = 2;
    core = NewCore(&fake, 4, 16, 4);
    g_txPerInterface = 0;
    g_txControlReserve = 0;

    BringUp(core, 1);
    NetTestOnState(NetCoreGetBridge(core), 2, 0, 2, &running);
    NetTestOnLink(NetCoreGetBridge(core), 2, 0, 2, &up);
    Settle(core);
    CHECK_OK(NetCoreSetAdminState(core, 2, 0, 2, true));
    packets = NetCoreGetPackets(core);
    first = FindInterface(core, 1);
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), 2, 0, &second));

    // The adapter of the first interface takes frames but reports no result,
    // so each frame keeps its record. The interface can hold three data frames,
    // one of each sender, and two control frames that way, and nothing more. A
    // frame that is refused for that reason never asks the adapter for a slot.
    for (i = 0; i < 3; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(SendPacketFrom(core, &frame, &first, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_ICMP + i, i));
    }
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &first, NET_PACKET_CLASS_DATA, 9));
    CHECK_OK(NetPacketRelease(packets, &frame));
    for (i = 0; i < 2; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(SendPacket(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 10 + i));
    }
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 9));
    CHECK_OK(NetPacketRelease(packets, &frame));
    CHECK(fake.Submitted == 5 && fake.AcquireCalls == 5);

    // The second interface still admits its frames, and they are sent.
    for (i = 0; i < 2; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(SendPacketFrom(core, &frame, &second, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_ICMP + i, 20 + i));
    }
    CHECK(fake.Submitted == 7 && fake.SubmittedDevices[5] == 2 && fake.SubmittedDevices[6] == 2);

    // Every frame reports once, and a delivered result frees the record of
    // its frame, so the first interface admits a data frame again.
    for (i = 0; i < 5; i++) {
        NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.SubmittedCookies[i], OS_EOK);
    }
    NetTestOnTransmitted(NetCoreGetBridge(core), 2, 0, 2, fake.SubmittedCookies[5], OS_EOK);
    NetTestOnTransmitted(NetCoreGetBridge(core), 2, 0, 2, fake.SubmittedCookies[6], OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 7);
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &first, NET_PACKET_CLASS_DATA, 30));
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.SubmittedCookies[7], OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 8 && fake.CompletedCookies[7] == 30);
    CHECK_OK(NetCoreShutdown(core));
    CHECK_OK(NetCoreDestroy(core));

    // Data frames never take the reserve, whatever the per interface limit is.
    g_txPerInterface = 6;
    g_txControlReserve = 2;
    core = NewCore(&fake, 4, 8, 4);
    g_txPerInterface = 0;
    g_txControlReserve = 0;
    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    first = FindInterface(core, 1);
    for (i = 0; i < 6; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(SendPacketFrom(core, &frame, &first, NET_PACKET_CLASS_DATA, senders[i], i));
    }
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &first, NET_PACKET_CLASS_DATA, 9));
    CHECK_OK(SendPacket(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 30));
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 31));
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 32));
    CHECK_STATUS(OS_EINVALPARAMS, SendPacket(core, packets, &frame, &first, (enum NetPacketClass)7, 33));
    CHECK_OK(NetPacketRelease(packets, &frame));

    // All eight records are with the adapter. The shutdown waits for their
    // results and forces nothing, and each frame reports once.
    CHECK(fake.Submitted == 8 && fake.Completions == 0);
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    for (i = 0; i < 8; i++) {
        NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.SubmittedCookies[i], OS_EOK);
    }
    CHECK_OK(NetCoreShutdown(core));
    CHECK(fake.Completions == 8);
    CHECK_OK(NetCoreDestroy(core));
}

// Data packets use up every descriptor and block they may take, and a control
// frame is still built and sent, while one more data frame cannot even be made.
static void
TestControlFrameWhileDataIsExhausted(void)
{
    Fake_t              fake;
    NetCore_t*          core;
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      held[32];
    NetPacketRef_t      frame = NET_PACKET_REF_INVALID;
    NetPacketRef_t      extra = NET_PACKET_REF_INVALID;
    uint8_t             bytes[64] = { 0 };
    uint32_t            count = 0;
    uint32_t            i;

    g_controlPackets = 4;
    g_controlBlocks = 4;
    g_txPerInterface = 6;
    g_txControlReserve = 2;
    core = NewCore(&fake, 4, 8, 4);
    g_txPerInterface = 0;
    g_controlPackets = 0;
    g_controlBlocks = 0;
    g_txControlReserve = 0;
    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // Each data packet takes one block until the blocks are gone, then the
    // descriptors are used up.
    for (;;) {
        held[count] = NET_PACKET_REF_INVALID;
        if (NetPacketCreate(packets, 0, &held[count]) != OS_EOK) {
            break;
        }
        count++;
        CHECK(count < 32);
    }
    CHECK(count == 28);
    for (i = 0; i < count; i++) {
        oserr_t oserr = NetPacketAppendCopy(packets, &held[i], bytes, sizeof(bytes));
        CHECK(oserr == OS_EOK || oserr == OS_EBUSY);
    }
    CHECK_STATUS(OS_EBUSY, NetPacketCreate(packets, 0, &extra));

    CHECK_OK(NetPacketCreateWithClass(packets, NET_PACKET_CLASS_CONTROL, 0, &frame));
    CHECK_OK(NetPacketAppendCopy(packets, &frame, bytes, 42));
    CHECK_OK(NetPacketSeal(packets, &frame));
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_CONTROL, 77));
    Settle(core);
    CHECK(fake.Submitted == 1);
    NetTestOnTransmitted(NetCoreGetBridge(core), 1, 0, DEVICE, fake.SubmittedCookies[0], OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1);

    for (i = 0; i < count; i++) {
        CHECK_OK(NetPacketRelease(packets, &held[i]));
    }
    CHECK_OK(NetCoreShutdown(core));
    CHECK_OK(NetCoreDestroy(core));
}

// A timer handler that takes long, as a work item does that waits for a lock.
static Fake_t* g_slowFake;

static void
SlowTimerHandler(void* context, uint64_t now, const NetTimerEvent_t* event)
{
    g_slowFake->Now += 5000000;
}

// The worker measures how late timers run and how long passes take. A pass
// that holds a slow item exceeds the pass budget, and that is counted.
static void
TestLatencyIsMeasured(void)
{
    Fake_t          fake;
    NetCore_t*      core = NewCore(&fake, 4, 8, 4);
    NetModule_t     module = { .Name = "slow timers", .OnTimer = SlowTimerHandler };
    NetTimerEvent_t event = { .Kind = 1, .TargetId = 1, .TargetGeneration = 1 };
    NetTimerRef_t   ref;
    NetCoreStats_t  stats;

    // The stack hands a timer to the module whose number is in the event.
    g_slowFake = &fake;
    CHECK_OK(NetCoreAddModule(core, &module, &event.Module));

    // The first timer is due 50 ns ago. The pass is 5 ms, over its 1 ms budget.
    CHECK_OK(NetTimerSchedule(NetCoreGetTimers(core), fake.Now - 50, &event, &ref));
    Settle(core);
    NetCoreGetStats(core, &stats);
    CHECK(stats.TimersDispatched == 1);
    CHECK(stats.TimerLateMaxNanoseconds == 50 && stats.TimerLateTotalNanoseconds == 50);
    CHECK(stats.Passes >= 1 && stats.PassOverruns == 1 && stats.PassMaxNanoseconds >= 5000000);

    // A timer that is on time adds no lateness, and a pass without items is not counted.
    CHECK_OK(NetTimerSchedule(NetCoreGetTimers(core), fake.Now, &event, &ref));
    CHECK_OK(NetCoreShutdown(core));
    NetCoreGetStats(core, &stats);
    CHECK(stats.TimerLateMaxNanoseconds == 50 && stats.TimerLateTotalNanoseconds == 50);
    CHECK(stats.PassOverruns == 2);
    CHECK_OK(NetCoreDestroy(core));
}

typedef struct Module {
    NetCore_t*     Core;
    NetPacketRef_t Held;
    uint32_t       QuiesceCalls;
    // A module that keeps its packet until told, to model a wait that ends later.
    bool           Stubborn;
} Module_t;

static void
ModuleQuiesce(void* context)
{
    Module_t* module = context;

    module->QuiesceCalls++;
    if (!module->Stubborn && NetPacketRefIsValid(&module->Held)) {
        CHECK_OK(NetPacketRelease(NetCoreGetPackets(module->Core), &module->Held));
    }
}

static bool
ModuleIdle(void* context)
{
    return !NetPacketRefIsValid(&((Module_t*)context)->Held);
}

// What the modules of TestModuleInterface record. Destroyed lists the Tag of
// each module in the order the stack destroyed them.
typedef struct ModuleLog {
    uint32_t Timers[4];
    uint64_t TimerNow;
    uint32_t Destroyed[4];
    uint32_t DestroyedCount;
} ModuleLog_t;

typedef struct LoggedModule {
    ModuleLog_t* Log;
    uint32_t     Tag;
} LoggedModule_t;

static void
LoggedTimer(void* context, uint64_t now, const NetTimerEvent_t* event)
{
    LoggedModule_t* module = context;

    module->Log->Timers[module->Tag]++;
    module->Log->TimerNow = now;
}

static void
LoggedDestroy(void* context)
{
    LoggedModule_t* module = context;

    module->Log->Destroyed[module->Log->DestroyedCount++] = module->Tag;
}

// A module is added as a whole or not at all, a timer goes to the module whose
// number is in its event, and the stack destroys its modules in reverse order.
static void
TestModuleInterface(void)
{
    Fake_t          fake;
    NetCore_t*      core = NewCore(&fake, 4, 4, 4);
    ModuleLog_t     log = { 0 };
    LoggedModule_t  first = { .Log = &log, .Tag = 1 };
    LoggedModule_t  second = { .Log = &log, .Tag = 2 };
    NetModule_t     entry = { .Name = "first", .Context = &first, .OnTimer = LoggedTimer, .Destroy = LoggedDestroy };
    NetTimerEvent_t event = { .TargetId = 1, .TargetGeneration = 1 };
    NetCoreStats_t  stats;
    NetTimerRef_t   ref;
    uint32_t        firstNumber;
    uint32_t        secondNumber;
    uint32_t        filler;
    uint32_t        added = 0;

    // EtherTypes need a Receive function and a list.
    entry.EtherTypeCount = 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetCoreAddModule(core, &entry, NULL));
    entry.EtherTypes = (uint16_t[]) { 0x1234 };
    CHECK_STATUS(OS_EINVALPARAMS, NetCoreAddModule(core, &entry, NULL));

    // TEST_ETHERTYPE has a handler, so the module is refused and 0x1234 is
    // not registered either. The same module is accepted with 0x1234 alone.
    entry.Receive = KeepHandler;
    entry.EtherTypes = (uint16_t[]) { 0x1234, TEST_ETHERTYPE };
    entry.EtherTypeCount = 2;
    CHECK_STATUS(OS_EEXISTS, NetCoreAddModule(core, &entry, &firstNumber));
    entry.EtherTypeCount = 1;
    CHECK_OK(NetCoreAddModule(core, &entry, &firstNumber));

    entry = (NetModule_t) { .Name = "second", .Context = &second, .OnTimer = LoggedTimer, .Destroy = LoggedDestroy };
    CHECK_OK(NetCoreAddModule(core, &entry, &secondNumber));
    CHECK(secondNumber == firstNumber + 1);

    // Each timer reaches the module it names, with the time of the pass. A
    // timer that names no module is counted and dropped.
    event.Module = secondNumber;
    CHECK_OK(NetTimerSchedule(NetCoreGetTimers(core), fake.Now, &event, &ref));
    Settle(core);
    CHECK(log.Timers[1] == 0 && log.Timers[2] == 1 && log.TimerNow == fake.Now);
    event.Module = firstNumber;
    CHECK_OK(NetTimerSchedule(NetCoreGetTimers(core), fake.Now, &event, &ref));
    event.Module = 99;
    CHECK_OK(NetTimerSchedule(NetCoreGetTimers(core), fake.Now, &event, &ref));
    Settle(core);
    NetCoreGetStats(core, &stats);
    CHECK(log.Timers[1] == 1 && log.Timers[2] == 1);
    CHECK(stats.TimersDispatched == 2 && stats.TimersUnhandled == 1);

    // The module table is bounded. A module that only has a name is valid.
    entry = (NetModule_t) { .Name = "filler" };
    while (NetCoreAddModule(core, &entry, &filler) == OS_EOK) {
        CHECK(++added < NET_CORE_MAX_MODULES);
    }
    CHECK_STATUS(OS_EBUSY, NetCoreAddModule(core, &entry, &filler));
    CHECK(added > 0);

    // With a full table, the first number past it still names no module.
    event.Module = NET_CORE_MAX_MODULES;
    CHECK_OK(NetTimerSchedule(NetCoreGetTimers(core), fake.Now, &event, &ref));
    Settle(core);
    NetCoreGetStats(core, &stats);
    CHECK(stats.TimersDispatched == 2 && stats.TimersUnhandled == 2);

    // The modules that were added last are destroyed first.
    CHECK_OK(NetCoreShutdown(core));
    CHECK(log.DestroyedCount == 0);
    CHECK_OK(NetCoreDestroy(core));
    CHECK(log.DestroyedCount == 2 && log.Destroyed[0] == 2 && log.Destroyed[1] == 1);
}

// A protocol module that holds packets takes part in the shutdown. The stack is
// not idle until the module is, and the module is told once to let go.
static void
TestModulesTakePartInShutdown(void)
{
    Fake_t           fake;
    NetCore_t*       core = NewCore(&fake, 4, 4, 4);
    Module_t         module = { .Core = core };
    NetModule_t      entry = { .Name = "holder", .Context = &module, .Quiesce = ModuleQuiesce, .IsIdle = ModuleIdle };

    // A module needs a name.
    CHECK_STATUS(OS_EINVALPARAMS, NetCoreAddModule(core, &(NetModule_t) { 0 }, NULL));
    CHECK_OK(NetCoreAddModule(core, &entry, NULL));
    module.Held = MakeFrame(NetCoreGetPackets(core), 100);

    // Quiesce lets go of the packet, so the stack is idle at once.
    CHECK_OK(NetCoreShutdown(core));
    CHECK(module.QuiesceCalls == 1);
    CHECK_OK(NetCoreShutdown(core));
    CHECK(module.QuiesceCalls == 1);
    CHECK_STATUS(OS_ENOTCONNECTED, NetCoreAddModule(core, &entry, NULL));
    CHECK_OK(NetCoreDestroy(core));

    // A module that is still waiting keeps the stack from being idle or destroyed.
    core = NewCore(&fake, 4, 4, 4);
    module = (Module_t) { .Core = core, .Stubborn = true };
    CHECK_OK(NetCoreAddModule(core, &entry, NULL));
    module.Held = MakeFrame(NetCoreGetPackets(core), 100);
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &module.Held));
    CHECK_OK(NetCoreShutdown(core));
    CHECK_OK(NetCoreDestroy(core));
}

// A module with work of its own. Pending is the number of items it has. Each
// item it runs adds its Tag to g_workLog.
typedef struct WorkModule {
    uint32_t Tag;
    uint32_t Pending;
} WorkModule_t;

static uint32_t g_workLog[16];
static uint32_t g_workLogCount;

static bool
WorkModuleHasWork(void* context, uint64_t now)
{
    return ((WorkModule_t*)context)->Pending != 0;
}

static void
WorkModuleRunOne(void* context, uint64_t now)
{
    WorkModule_t* module = context;

    CHECK(module->Pending != 0 && g_workLogCount < 16);
    module->Pending--;
    g_workLog[g_workLogCount++] = module->Tag;
}

static void
CheckWorkLog(const uint32_t* expected, uint32_t count)
{
    uint32_t i;

    CHECK(g_workLogCount == count);
    for (i = 0; i < count; i++) {
        CHECK(g_workLog[i] == expected[i]);
    }
    g_workLogCount = 0;
}

// The modules that have work share one slot of the pass and take turns, one
// item at a time. A module without a work source is skipped, and a module
// that is added after the stack was created gets its work run too.
static void
TestModulesTakeTurnsWithTheirWork(void)
{
    Fake_t         fake;
    NetCore_t*     core = NewCore(&fake, 4, 4, 4);
    WorkModule_t   first = { .Tag = 1, .Pending = 3 };
    WorkModule_t   second = { .Tag = 2, .Pending = 3 };
    WorkModule_t   third = { .Tag = 3, .Pending = 2 };
    NetModule_t    entry;
    const uint32_t alternating[] = { 1, 2, 1, 2, 1, 2 };
    const uint32_t laterModule[] = { 3, 1, 3, 1 };

    g_workLogCount = 0;

    // A work source needs both of its functions.
    entry = (NetModule_t) { .Name = "half", .Work = { .Context = &first, .HasWork = WorkModuleHasWork } };
    CHECK_STATUS(OS_EINVALPARAMS, NetCoreAddModule(core, &entry, NULL));
    entry = (NetModule_t) { .Name = "half", .Work = { .Context = &first, .RunOne = WorkModuleRunOne } };
    CHECK_STATUS(OS_EINVALPARAMS, NetCoreAddModule(core, &entry, NULL));

    // The module without a source sits between the two that have one.
    entry = (NetModule_t) {
        .Name = "first", .Work = { .Context = &first, .HasWork = WorkModuleHasWork, .RunOne = WorkModuleRunOne }
    };
    CHECK_OK(NetCoreAddModule(core, &entry, NULL));
    entry = (NetModule_t) { .Name = "plain" };
    CHECK_OK(NetCoreAddModule(core, &entry, NULL));
    entry = (NetModule_t) {
        .Name = "second", .Work = { .Context = &second, .HasWork = WorkModuleHasWork, .RunOne = WorkModuleRunOne }
    };
    CHECK_OK(NetCoreAddModule(core, &entry, NULL));

    // One pass runs every item, and the two modules alternate.
    CHECK(!NetCoreRunPass(core));
    CheckWorkLog(alternating, 6);
    CHECK(!NetCoreRunPass(core));
    CheckWorkLog(NULL, 0);

    // A module added after the first passes takes part. The second module ran
    // last, so the module after it is asked first.
    entry = (NetModule_t) {
        .Name = "third", .Work = { .Context = &third, .HasWork = WorkModuleHasWork, .RunOne = WorkModuleRunOne }
    };
    CHECK_OK(NetCoreAddModule(core, &entry, NULL));
    first.Pending = 2;
    CHECK(!NetCoreRunPass(core));
    CheckWorkLog(laterModule, 4);

    CHECK_OK(NetCoreShutdown(core));
    CHECK_OK(NetCoreDestroy(core));
}

// The binding limit counts adapters that exist at the same time, not every
// device that ever existed. A binding that still has a buffer in it is kept.
static void
TestBindingsAreReused(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetAdapterStatus_t  running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    NetAdapterStatus_t  closed = { .State = NET_ADAPTER_CLOSED, .Mtu = 1500 };
    NetBridgeStats_t    stats;
    NetBindingRef_t     binding;
    NetInterfaceRef_t   ref;
    uint32_t            device;

    // Device 1 keeps a received buffer after it closes.
    BringUp(core, 1);
    fake.Keep = true;
    CHECK(Offer(&fake, 0, 64));
    Settle(core);
    fake.Keep = false;
    Publish(core, 1, NET_ADAPTER_CLOSED, 1500, false);
    Settle(core);
    CHECK_OK(SubmitRemove(core, DEVICE, PORT));

    // The pool has four bindings. Many more devices come and go.
    for (device = 10; device < 40; device++) {
        NetTestOnState(NetCoreGetBridge(core), device, 0, device, &running);
        Settle(core);
        CHECK_OK(NetInterfaceTableFindBinding(NetCoreGetInterfaces(core), device, 0, device, &binding));
        NetTestOnState(NetCoreGetBridge(core), device, 0, device, &closed);
        Settle(core);
        CHECK_STATUS(OS_ENOENT, NetInterfaceTableFindBinding(NetCoreGetInterfaces(core), device, 0, device, &binding));

        // The interface stays until it is removed explicitly.
        CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), device, 0, &ref));
        CHECK_OK(SubmitRemove(core, device, 0));
        CHECK_STATUS(OS_ENOENT, NetInterfaceTableFind(NetCoreGetInterfaces(core), device, 0, &ref));
    }
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.LifecycleDropped == 0);

    // The buffer is still readable and returns normally. Then its binding is free too.
    CHECK(fake.InFlight[0]);
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &fake.Kept[0]));
    Settle(core);
    CHECK(!fake.InFlight[0]);
    for (device = 40; device < 44; device++) {
        NetTestOnState(NetCoreGetBridge(core), device, 0, device, &running);
    }
    Settle(core);
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.LifecycleDropped == 0);
    CheckIdle(core);
}

// A refused destroy leaves the whole stack in place and usable, also when only
// an internal packet is still held.
static void
TestDestroyRefusesLiveInternalPackets(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetPacketRef_t      held;

    BringUp(core, 1);
    held = MakeFrame(NetCoreGetPackets(core), 100);
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));

    // Everything still works afterwards, including receive.
    CHECK(!Offer(&fake, 0, 64));
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &held));
    CHECK_OK(NetCoreShutdown(core));
    CHECK_OK(NetCoreDestroy(core));
}

// Identity is checked at every boundary: hooks, the offer of a buffer, the
// acquire of a transmit slot and the release of a receive buffer.
static void
TestInstanceIdentity(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;
    NetAdapterRxPacket_t stale;
    NetInterface_t      entry;
    NetBridgeStats_t    stats;
    uint64_t            cookie;

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // A buffer offered by another instance than the current one is refused, and
    // so is a carrier report of another instance.
    memset(&stale, 0, sizeof(stale));
    stale.Data = g_frames[0];
    stale.Length = 64;
    CHECK(!NetTestOfferRx(NetCoreGetBridge(core), DEVICE, PORT, 9, &stale));
    {
        struct ctt_netadapter_link down = { .status = CTT_NETADAPTER_LINK_STATUS_DOWN };
        NetTestOnLink(NetCoreGetBridge(core), DEVICE, PORT, 9, &down);
        Settle(core);
        CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &interfaceRef, &entry));
        CHECK(entry.Binding.CarrierUp);
    }

    // A frame is on its way with the adapter, as instance 1.
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    Settle(core);
    cookie = fake.LastCookie;

    // A result that names another instance is not the result of that transmit.
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, 9, cookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 0);
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.TxHooksStale == 1);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, 1, cookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1);

    // The registry replaces the driver before the worker has seen the change.
    // The interface of instance 1 is still in the table, but the registry
    // refuses the acquire for it, so the frame cannot reach the new driver.
    // The sender is told at once and keeps its packet.
    fake.InstanceId = 2;
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_ENOENT, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 2));
    CHECK(NetPacketRefIsValid(&frame));
    CHECK_OK(NetPacketRelease(packets, &frame));
    Settle(core);
    CHECK(fake.Submitted == 1 && fake.Completions == 1);
    CHECK(packets->Stats.PacketsInUse == 0 && !fake.SlotHeld);
    CheckIdle(core);
}

// A frame is sent on the binding its sender chose. When the driver was
// replaced since, the frame is refused at once and never reaches the new
// adapter. The interface keeps its state, so the same frame goes through on
// the new binding.
static void
TestReplacedDriverRefusesTheOldBinding(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetBindingRef_t     old;
    NetBindingRef_t     replacement;
    NetPacketRef_t      frame;
    NetInterface_t      entry;
    uint32_t            acquires;

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    old = FindBinding(core, 1);
    interfaceRef = old.Interface;

    // The registry has replaced the driver, but the stack worker has not
    // handled the change yet, so its tables still show the old binding. The
    // adapter reports that the instance is gone, and the frame is refused.
    fake.InstanceId = 2;
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_ENOENT, NetTestSendPacket(core, &frame, &old, NET_PACKET_CLASS_DATA, 1));
    CHECK(NetPacketRefIsValid(&frame) && fake.Submitted == 0 && !fake.SlotHeld);

    Publish(core, 2, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);

    // The administrative state stayed, and the new binding is not the old one.
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &interfaceRef, &entry));
    CHECK(entry.AdminUp && NetInterfaceIsUsable(&entry) && entry.Binding.InstanceId == 2);
    replacement = FindBinding(core, 2);
    CHECK(replacement.Interface.Generation == old.Interface.Generation);
    CHECK(replacement.Generation != old.Generation);

    // Now the tables know. A frame that still names the old binding is
    // refused before the adapter is asked, and the same frame is sent on the
    // new binding.
    acquires = fake.AcquireCalls;
    CHECK_STATUS(OS_ENOENT, NetTestSendPacket(core, &frame, &old, NET_PACKET_CLASS_DATA, 2));
    CHECK(NetPacketRefIsValid(&frame) && fake.AcquireCalls == acquires);
    CHECK(fake.Submitted == 0 && fake.Completions == 0);
    CHECK_OK(NetTestSendPacket(core, &frame, &replacement, NET_PACKET_CLASS_DATA, 3));
    CHECK(fake.Submitted == 1);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, 2, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 3 && fake.CompletedStatus[0] == OS_EOK);
    CHECK(packets->Stats.PacketsInUse == 0);
    CheckIdle(core);
}

static uint32_t g_outputDone;
static oserr_t  g_outputStatus[8];
static uint64_t g_outputCookie[8];

static void
OutputDone(void* context, uint64_t cookie, oserr_t status)
{
    CHECK(g_outputDone < 8);
    g_outputCookie[g_outputDone] = cookie;
    g_outputStatus[g_outputDone++] = status;
}

static oserr_t
WriteZeroes(void* context, uint64_t now, NetPacketContext_t* packets, const NetOutputFrameInput_t* input,
            NetFrame_t* frame)
{
    static const uint8_t bytes[256] = { 0 };

    CHECK(input->SegmentLength <= sizeof(bytes));
    return NetFrameAppend(frame, bytes, input->SegmentLength);
}

// Sends a segment of 100 bytes to 10.0.0.77 with the output engine of a stack.
static oserr_t
SendOutput(
    NetCore_t*             core,
    uint64_t               now,
    NetOutputCompletion_t  function,
    void*                  context,
    uint64_t               cookie)
{
    NetOutputPacket_t packet = {
        .Target = { .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 77 } } },
        .Protocol = 17, .WriteSegment = WriteZeroes, .SegmentLength = 100, .Sender = NET_FRAME_SENDER_UDP,
        .Completion = { .Function = function, .Context = context, .Cookie = cookie }
    };

    return NetOutputSend(NetCoreGetOutput(core), &packet, now);
}

// Gives the interface of instance 1 the address 10.0.0.2/24 and the default
// route.
static NetAddressRef_t
AddAddressAndRoute(
    NetCore_t* core)
{
    NetInterfaceRef_t     interfaceRef = FindInterface(core, 1);
    NetInterfaceAddress_t address = {
        .Address = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 2 } }, .PrefixLength = 24,
        .Interface = interfaceRef, .State = NET_ADDRESS_PREFERRED,
        .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    NetRoute_t            route = {
        .Destination = { .Family = NET_FAMILY_IPV4 }, .Interface = interfaceRef, .Metric = 1
    };
    NetAddressRef_t       addressRef;

    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(core), &address, &addressRef));
    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(core), &route));
    return addressRef;
}

// A packet of the output engine goes through the stack to the bridge. When the
// driver was replaced and the stack has not seen it yet, the bridge refuses the
// frame at once and the sender gets the status. A later send takes the new
// binding, and the addresses and routes of the interface are what they were.
static void
TestOutputThroughCore(void)
{
    Fake_t          fake;
    NetCore_t*      core = NewCore(&fake, 4, 4, 4);
    NetAddressRef_t addressRef;

    g_outputDone = 0;
    BringUp(core, 1);
    addressRef = AddAddressAndRoute(core);

    // The result of the frame goes to the completion of the packet. It does not
    // reach the function for the results of other senders.
    CHECK_OK(SendOutput(core, fake.Now, OutputDone, NULL, 1));
    Settle(core);
    CHECK(fake.Submitted == 1 && fake.LastLength == 114 && g_outputDone == 0);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(g_outputDone == 1 && g_outputCookie[0] == 1 && g_outputStatus[0] == OS_EOK && fake.Completions == 0);

    // The registry has replaced the driver, and the worker has not handled the
    // change yet. The adapter refuses the frame of the old instance, and no
    // completion follows. Nothing is left that could send it later.
    fake.InstanceId = 2;
    CHECK_STATUS(OS_ENOENT, SendOutput(core, fake.Now, OutputDone, NULL, 2));
    CHECK(fake.Submitted == 1);
    Publish(core, 2, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    CHECK(fake.Submitted == 1 && g_outputDone == 1);

    // The tables show the new binding now, so the sender can send again.
    CHECK_OK(SendOutput(core, fake.Now, OutputDone, NULL, 3));
    CHECK(fake.Submitted == 2 && fake.Completions == 0 && g_outputDone == 1);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, 2, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(g_outputDone == 2 && g_outputCookie[1] == 3 && g_outputStatus[1] == OS_EOK);

    // The addresses go with the interface, and not before. Without an adapter
    // the route is no longer usable, and a packet is refused.
    CHECK_OK(NetAddressTableGet(NetCoreGetAddresses(core), &addressRef, &(NetAddressEntry_t) { 0 }));
    Publish(core, 2, NET_ADAPTER_CLOSING, 1500, false);
    Settle(core);
    CHECK_OK(NetAddressTableGet(NetCoreGetAddresses(core), &addressRef, &(NetAddressEntry_t) { 0 }));
    CHECK_STATUS(OS_EHOSTUNREACHABLE, SendOutput(core, fake.Now, OutputDone, NULL, 4));
    CHECK_OK(SubmitRemove(core, DEVICE, PORT));
    CHECK_STATUS(OS_ENOENT, NetAddressTableGet(NetCoreGetAddresses(core), &addressRef, &(NetAddressEntry_t) { 0 }));
    CHECK(g_outputDone == 2);
    CheckIdle(core);
}

// The packet of the module in TestOutputInShutdown.
enum OutputModuleState {
    // The frame is with the adapter.
    OUTPUT_MODULE_SENT = 0,
    // The shutdown has started, and the result has not come yet.
    OUTPUT_MODULE_CLOSING,
    // The result came. The module holds nothing any more.
    OUTPUT_MODULE_ENDED
};

typedef struct OutputModule {
    enum OutputModuleState State;
    oserr_t                Status;
} OutputModule_t;

static void
OutputModuleCompleted(void* context, uint64_t cookie, oserr_t status)
{
    OutputModule_t* module = context;

    // A second result finds the module in ENDED.
    CHECK(cookie == 1 && module->State == OUTPUT_MODULE_CLOSING);
    module->Status = status;
    module->State = OUTPUT_MODULE_ENDED;
}

static void
OutputModuleQuiesce(void* context)
{
    OutputModule_t* module = context;

    CHECK(module->State == OUTPUT_MODULE_SENT);
    module->State = OUTPUT_MODULE_CLOSING;
}

static bool
OutputModuleIdle(void* context)
{
    return ((OutputModule_t*)context)->State == OUTPUT_MODULE_ENDED;
}

// The shutdown starts while the adapter has a frame of a module. The stack waits
// for the driver and refuses new packets, and the module gets the real result
// once. A driver that repeats the result reaches nobody.
static void
TestOutputInShutdown(void)
{
    Fake_t           fake;
    NetCore_t*       core = NewCore(&fake, 4, 4, 4);
    OutputModule_t   module = { .State = OUTPUT_MODULE_SENT };
    NetModule_t      entry = {
        .Name = "output", .Context = &module, .Quiesce = OutputModuleQuiesce, .IsIdle = OutputModuleIdle
    };
    NetBridgeStats_t stats;

    CHECK_OK(NetCoreAddModule(core, &entry, NULL));
    BringUp(core, 1);
    (void)AddAddressAndRoute(core);
    CHECK_OK(SendOutput(core, fake.Now, OutputModuleCompleted, &module, 1));
    CHECK(fake.Submitted == 1);

    // The stack is not idle before the driver answered.
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK(module.State == OUTPUT_MODULE_CLOSING);
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    CHECK_STATUS(OS_ENOTCONNECTED, SendOutput(core, fake.Now, OutputModuleCompleted, &module, 2));

    // The frame was sent, so the result is not OS_ECANCELLED.
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    CHECK_OK(NetCoreShutdown(core));
    CHECK(module.State == OUTPUT_MODULE_ENDED && module.Status == OS_EOK);

    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.TxHooksStale == 1 && stats.TxResults == 1);
    CHECK_OK(NetCoreDestroy(core));
}

// Addresses are changed through commands, like routes.
static void
TestAddressCommands(void)
{
    Fake_t          fake;
    NetCore_t*      core = NewCore(&fake, 4, 4, 4);
    CommandResult_t result = { 0 };
    NetCommand_t    command = {
        .Type = NET_COMMAND_ADDRESS_ADD, .Device = DEVICE, .Port = PORT,
        .Address = {
            .Address = { .Family = NET_FAMILY_IPV6, .Bytes = { 0xFE, 0x80, [15] = 1 } }, .PrefixLength = 64,
            .State = NET_ADDRESS_PREFERRED, .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
        },
        .Completion = CommandDone, .CompletionContext = &result, .Cookie = 1
    };
    NetInterfaceRef_t interfaceRef;
    NetInterface_t    entry;
    NetAddressEntry_t found;
    NetAddress_t      query = { .Family = NET_FAMILY_IPV6, .Bytes = { 0xFE, 0x80, [15] = 1 } };

    // No such interface yet.
    CHECK_OK(NetCoreSubmit(core, &command));
    Settle(core);
    CHECK(result.Completions == 1 && result.Status[0] == OS_ENOENT);

    BringUp(core, 1);
    interfaceRef = FindInterface(core, 1);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &interfaceRef, &entry));
    CHECK_OK(NetCoreSubmit(core, &command));
    Settle(core);
    CHECK(result.Status[1] == OS_EOK);
    query.ZoneId = entry.ZoneId;
    CHECK_OK(NetAddressTableFindLocal(NetCoreGetAddresses(core), &query, &found));
    CHECK(found.Value.Interface.Slot == interfaceRef.Slot);

    // The same address again, then a removal that names the zone-less address.
    CHECK_OK(NetCoreSubmit(core, &command));
    command.Type = NET_COMMAND_ADDRESS_REMOVE;
    command.Cookie = 2;
    CHECK_OK(NetCoreSubmit(core, &command));
    command.Cookie = 3;
    CHECK_OK(NetCoreSubmit(core, &command));
    Settle(core);
    CHECK(result.Completions == 5 && result.Status[2] == OS_EEXISTS);
    CHECK(result.Status[3] == OS_EOK && result.Status[4] == OS_ENOENT);
    CHECK_STATUS(OS_ENOENT, NetAddressTableFindLocal(NetCoreGetAddresses(core), &query, &found));
    CheckIdle(core);
}

static void
TestTransmit(void)
{
    Fake_t            fake;
    NetCore_t*        core = NewCore(&fake, 4, 4, 4);
    NetPacketContext_t* packets;
    NetInterfaceRef_t interfaceRef;
    NetPacketRef_t    frame;
    NetBridgeStats_t  stats;
    uint32_t          i;

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // A frame that spans two slices reaches the adapter as one contiguous copy.
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 0x1111));
    CHECK(!NetPacketRefIsValid(&frame));
    Settle(core);
    CHECK(fake.Submitted == 1 && fake.LastLength == 100);
    for (i = 0; i < 100; i++) {
        CHECK(fake.LastFrame[i] == (uint8_t)(i * 5 + 1));
    }
    // The source packet is gone after the submit, and no result is reported yet.
    CHECK(packets->Stats.PacketsInUse == 0 && fake.Completions == 0);
    CHECK((uint32_t)fake.LastCookie != fake.LastCookie || fake.LastCookie != 0x1111);

    // The result reaches the worker through the hook and is delivered once.
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 0x1111 && fake.CompletedStatus[0] == OS_EOK);

    // A repeated result and a result of an unknown record change nothing.
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, 0xFFFFFFFFFFFFULL, OS_EOK);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT + 1, fake.InstanceId, fake.LastCookie, OS_EOK);
    // The bridge never issues a cookie with generation zero, so the index of
    // a real record alone is not a result either.
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, (uint32_t)fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1);
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.TxHooksStale == 4 && stats.TxResults == 1);

    // The next frame gets a different cookie, even on the same record.
    {
        uint64_t previous = fake.LastCookie;
        frame = MakeFrame(packets, 60);
        CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 0x2222));
        Settle(core);
        CHECK(fake.LastCookie != previous);
        // The old cookie no longer matches the record.
        NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, previous, OS_EOK);
        Settle(core);
        CHECK(fake.Completions == 1);
        NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_ECANCELLED);
        Settle(core);
        CHECK(fake.Completions == 2 && fake.CompletedStatus[1] == OS_ECANCELLED);
    }
    CheckIdle(core);
}

static void
TestTransmitRejections(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetBindingRef_t     binding;
    NetPacketRef_t      frame;
    NetPacketRef_t      empty = NET_PACKET_REF_INVALID;
    NetBridgeStats_t    stats;

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    binding = FindBinding(core, 1);

    // Bad packets stay with the caller.
    CHECK_STATUS(OS_EINVALPARAMS, SendPacket(core, packets, &empty, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    // A builder is refused while it is still with the caller.
    CHECK_OK(NetPacketCreate(packets, 0, &empty));
    CHECK_OK(NetPacketAppendCopy(packets, &empty, "abcd", 4));
    CHECK_STATUS(OS_EINVALPARAMS, SendPacket(core, packets, &empty, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    CHECK(NetPacketRefIsValid(&empty));
    CHECK_OK(NetPacketRelease(packets, &empty));
    CHECK_OK(NetPacketCreate(packets, 0, &empty));
    CHECK_OK(NetPacketSeal(packets, &empty));
    CHECK_STATUS(OS_EINVALPARAMS, SendPacket(core, packets, &empty, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    CHECK(NetPacketRefIsValid(&empty));
    CHECK_OK(NetPacketRelease(packets, &empty));
    // None of these asked the adapter for a slot.
    CHECK(fake.AcquireCalls == 0);

    // Larger than the MTU plus the Ethernet header. The frame is refused, its
    // adapter slot is given back, and the packet stays with the caller.
    frame = MakeFrame(packets, 1515);
    CHECK_STATUS(OS_EBUFFER, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 10));
    CHECK(NetPacketRefIsValid(&frame) && !fake.SlotHeld && fake.Submitted == 0);
    CHECK_OK(NetPacketRelease(packets, &frame));
    frame = MakeFrame(packets, 1514);
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 11));
    CHECK(fake.Submitted == 1 && fake.LastLength == 1514);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 11);

    // A slot that is too small for the frame is given back.
    fake.SlotCapacity = 50;
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUFFER, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 12));
    CHECK(NetPacketRefIsValid(&frame) && !fake.SlotHeld);
    fake.SlotCapacity = sizeof(fake.Slot);
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.TxAborted == 2 && stats.TxAccepted == 1);

    // Link down, and an interface whose adapter is gone. Both are refused
    // before the adapter is asked, and the same packet is still usable.
    Publish(core, 1, NET_ADAPTER_RUNNING, 1500, false);
    {
        struct ctt_netadapter_link down = { .status = CTT_NETADAPTER_LINK_STATUS_DOWN };
        NetTestOnLink(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, &down);
    }
    Settle(core);
    fake.AcquireCalls = 0;
    CHECK_STATUS(OS_ENOTCONNECTED, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 13));
    Publish(core, 1, NET_ADAPTER_CLOSED, 1500, false);
    Settle(core);
    CHECK_STATUS(OS_ENOENT, NetTestSendPacket(core, &frame, &binding, NET_PACKET_CLASS_DATA, 14));
    CHECK(NetPacketRefIsValid(&frame) && fake.AcquireCalls == 0);
    CHECK_OK(NetPacketRelease(packets, &frame));

    // Only the frame that was sent reported a result.
    CHECK(fake.Completions == 1);
    CHECK(packets->Stats.PacketsInUse == 0);
    CheckIdle(core);
}

static void
TestTransmitBusyAndSaturation(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 2, 4, 4);
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;
    uint64_t            cookies[4];
    uint32_t            i;
    // The four places of the interface: two for UDP and one for each of the
    // other senders.
    const enum NetFrameSender senders[4] = {
        NET_FRAME_SENDER_UDP, NET_FRAME_SENDER_UDP, NET_FRAME_SENDER_ICMP, NET_FRAME_SENDER_TCP
    };

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // No slot is free. The frame is refused at once and stays with the sender.
    // Other work still runs, and the bridge does not ask the adapter again.
    fake.AcquireBusyCount = 1;
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    CHECK(NetPacketRefIsValid(&frame));
    Settle(core);
    CHECK(fake.AcquireCalls == 1 && fake.Submitted == 0 && fake.Completions == 0);
    CHECK(Offer(&fake, 0, 64));
    Settle(core);
    CHECK(fake.Released == 1 && fake.AcquireCalls == 1);
    CHECK(NetCoreGetNextDeadline(core) == NET_TIME_NONE);

    // The sender tries again, and the same frame is sent.
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    CHECK(fake.AcquireCalls == 2 && fake.Submitted == 1);
    cookies[0] = fake.LastCookie;

    // The busy adapter cost no record: the first frame that is sent uses the
    // first record for the first time.
    CHECK(cookies[0] == ((1ULL << 32) | 0));

    // The results of every accepted frame arrive even while receive is saturated.
    for (i = 1; i < 4; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(SendPacketFrom(core, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, senders[i], i + 1));
        cookies[i] = fake.LastCookie;
    }
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 99));
    CHECK(NetPacketRefIsValid(&frame));
    CHECK_OK(NetPacketRelease(packets, &frame));

    CHECK(Offer(&fake, 1, 64));
    CHECK(Offer(&fake, 2, 64));
    CHECK(!Offer(&fake, 3, 64));
    for (i = 0; i < 4; i++) {
        NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, cookies[3 - i], OS_EOK);
    }
    Settle(core);
    CHECK(fake.Completions == 4);
    CheckIdle(core);
}

static void
TestTransmitFailurePaths(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetBridgeRx_t       unknown = { .Index = 4 };
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;
    NetBridgeStats_t    stats;

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // The adapter refuses the submit, and the cancel works. The sender gets
    // the error at once, keeps its packet, and no result follows.
    fake.SubmitStatus = OS_EBUSY;
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    CHECK(NetPacketRefIsValid(&frame) && !fake.SlotHeld);
    Settle(core);
    CHECK(fake.Completions == 0);

    // The cancel fails as well. The sender is told the same way, while the
    // record keeps the slot and stays reserved. The cancel is tried again on
    // the next run of the worker and then after the retry time, until it works.
    fake.SubmitStatus = OS_EBUSY;
    fake.CancelStatus = OS_EBUSY;
    fake.CancelFailures = 2;
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 2));
    CHECK(NetPacketRefIsValid(&frame) && fake.SlotHeld && fake.CancelFailures == 1);
    CHECK(!NetBridgeIsIdle(NetCoreGetBridge(core)));
    Settle(core);
    CHECK(fake.SlotHeld && fake.CancelFailures == 0);
    CHECK(NetCoreGetNextDeadline(core) == fake.Now + 1000);
    Settle(core);
    CHECK(fake.SlotHeld);
    fake.Now += 1000;
    Settle(core);
    CHECK(!fake.SlotHeld && fake.Completions == 0);
    CHECK(NetBridgeIsIdle(NetCoreGetBridge(core)));
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.TxCancelFailures == 2 && stats.TxAborted == 2 && stats.TxAccepted == 0);

    // The record of a failed submit waits for its cancel, and another frame is with
    // the adapter, when the bridge is faulted. A receive record that does not exist
    // is dropped for that.
    fake.CancelFailures = 100;
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 3));
    Settle(core);
    CHECK(!NetBridgeIsFaulted(NetCoreGetBridge(core)) && fake.Completions == 0);
    NetBridgeRxDrop(NetCoreGetBridge(core), &unknown);
    CHECK(NetBridgeIsFaulted(NetCoreGetBridge(core)));

    // A faulted bridge admits nothing new, but the record is still cleaned up.
    CHECK(!Offer(&fake, 0, 64));
    CHECK_STATUS(OS_ENOTCONNECTED, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 4));
    CHECK_OK(NetPacketRelease(packets, &frame));
    fake.CancelFailures = 0;
    fake.Now += 1000;
    Settle(core);
    CHECK(!fake.SlotHeld && fake.Completions == 0);

    // The shutdown stops admission. That must not hide the fault.
    CHECK_OK(NetCoreShutdown(core));
    CHECK(NetBridgeIsFaulted(NetCoreGetBridge(core)));
    CHECK_OK(NetCoreDestroy(core));
}

// Reports a result that the bridge must refuse. Returns true if it was counted as
// stale, no result waits and the record of the cookie kept its state.
static bool
RefusesStaleResult(
    NetBridge_t* bridge,
    uuid_t       device,
    uint32_t     port,
    uint64_t     instance,
    uint64_t     cookie)
{
    enum NetBridgeTxState state = bridge->Tx[(uint32_t)cookie].State;
    NetBridgeStats_t      before;
    NetBridgeStats_t      after;

    NetBridgeGetStats(bridge, &before);
    NetTestOnTransmitted(bridge, device, port, instance, cookie, OS_EOK);
    NetBridgeGetStats(bridge, &after);
    return after.TxHooksStale == before.TxHooksStale + 1 && after.TxHooksDuplicate == before.TxHooksDuplicate &&
           bridge->TxAdapterResults.Head == NET_SLOT_NONE && bridge->Tx[(uint32_t)cookie].State == state;
}

// A result is only taken for the use of the record that sent the frame, from the
// adapter that got it. Each part of that is wrong once here.
static void
TestResultOfAnotherFrameIsRefused(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*        bridge = NetCoreGetBridge(core);
    NetPacketContext_t* packets = NetCoreGetPackets(core);
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;
    uint64_t            first;

    BringUp(core, 1);
    interfaceRef = FindInterface(core, 1);
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    first = fake.LastCookie;
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, first, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1);

    // The second frame uses the same record.
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 2));
    CHECK((uint32_t)fake.LastCookie == (uint32_t)first && fake.LastCookie != first);
    CHECK(RefusesStaleResult(bridge, DEVICE, PORT, 1, first));
    CHECK(RefusesStaleResult(bridge, DEVICE + 1, PORT, 1, fake.LastCookie));
    CHECK(RefusesStaleResult(bridge, DEVICE, PORT + 1, 1, fake.LastCookie));
    CHECK(RefusesStaleResult(bridge, DEVICE, PORT, 2, fake.LastCookie));
    Settle(core);
    CHECK(fake.Completions == 1);

    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 2 && fake.CompletedCookies[1] == 2);
    CheckIdle(core);
}

// A result that names the current use of a record is still refused while the adapter
// does not have the frame: after its delivery, while the frame is written, and while
// the frame waits for the cancel of its adapter slot. The registry reports none of
// these.
static void
TestResultWithoutASubmittedFrameIsRefused(void)
{
    Fake_t                  fake;
    NetCore_t*              core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*            bridge = NetCoreGetBridge(core);
    NetPacketContext_t*     packets = NetCoreGetPackets(core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = &fake, .Cookie = 2 };
    NetBindingRef_t         binding;
    NetPacketRef_t          packet;
    NetFrame_t              frame;
    uint8_t                 bytes[60] = { 0 };
    uint64_t                cookie;

    BringUp(core, 1);
    binding = FindBinding(core, 1);
    packet = MakeFrame(packets, 100);
    CHECK_OK(NetTestSendPacket(core, &packet, &binding, NET_PACKET_CLASS_DATA, 1));
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(bridge->Tx[0].State == NET_BRIDGE_TX_FREE);
    CHECK(RefusesStaleResult(bridge, DEVICE, PORT, 1, fake.LastCookie));

    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    cookie = frame.Record;
    CHECK(bridge->Tx[0].State == NET_BRIDGE_TX_BUILDING);
    CHECK(RefusesStaleResult(bridge, DEVICE, PORT, 1, cookie));

    CHECK_OK(NetFrameAppend(&frame, bytes, sizeof(bytes)));
    fake.SubmitStatus = OS_ENOTCONNECTED;
    fake.CancelStatus = OS_EBUSY;
    fake.CancelFailures = 1;
    CHECK_STATUS(OS_ENOTCONNECTED, NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK(bridge->Tx[0].State == NET_BRIDGE_TX_CANCEL_PENDING);
    CHECK(RefusesStaleResult(bridge, DEVICE, PORT, 1, cookie));

    // The cancel works now. The sender was told by the commit, so no result follows.
    Settle(core);
    CHECK(!fake.SlotHeld && fake.Completions == 1 && !NetBridgeIsFaulted(bridge));
    CheckIdle(core);
}

// Checks that the list of results holds each record in RESULT_READY once and no other
// record, and that the free list only holds free ones.
static void
CheckTransmitLists(
    NetBridge_t* bridge)
{
    uint32_t listed = 0;
    uint32_t expected = 0;
    uint32_t index;
    uint32_t i;

    for (index = bridge->TxAdapterResults.Head; index != NET_SLOT_NONE; index = bridge->TxLinks[index].Next) {
        CHECK(bridge->Tx[index].State == NET_BRIDGE_TX_RESULT_READY);
        CHECK(++listed <= bridge->Config.TxRecords);
    }
    for (i = 0; i < bridge->Config.TxRecords; i++) {
        expected += bridge->Tx[i].State == NET_BRIDGE_TX_RESULT_READY;
    }
    CHECK(listed == expected);
    for (i = 0; i < bridge->TxFreeCount; i++) {
        CHECK(bridge->Tx[bridge->TxFree[i]].State == NET_BRIDGE_TX_FREE);
    }
}

// The adapter reports a frame again before the first result was delivered. The second
// result is refused and counted, and the first one keeps its status. The results are
// delivered in the order of the reports, one per item of work.
static void
TestRepeatedResultIsRefused(void)
{
    Fake_t               fake;
    NetCore_t*           core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*         bridge = NetCoreGetBridge(core);
    NetPacketContext_t*  packets = NetCoreGetPackets(core);
    NetSchedulerSource_t source;
    NetInterfaceRef_t    interfaceRef;
    NetPacketRef_t       frame;
    NetBridgeStats_t     stats;
    uint32_t             i;

    BringUp(core, 1);
    interfaceRef = FindInterface(core, 1);
    for (i = 0; i < 2; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, i + 1));
    }
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.SubmittedCookies[1], OS_EOK);
    CHECK(bridge->Tx[(uint32_t)fake.SubmittedCookies[1]].State == NET_BRIDGE_TX_RESULT_READY);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.SubmittedCookies[1], OS_ECANCELLED);
    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.TxHooksDuplicate == 1 && stats.TxHooksStale == 0);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.SubmittedCookies[0], OS_EOK);
    CheckTransmitLists(bridge);

    NetBridgeGetTxResultSource(bridge, &source);
    CHECK(source.HasWork(source.Context, fake.Now));
    source.RunOne(source.Context, fake.Now);
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 2 && fake.CompletedStatus[0] == OS_EOK);
    CheckTransmitLists(bridge);
    source.RunOne(source.Context, fake.Now);
    CHECK(fake.Completions == 2 && fake.CompletedCookies[1] == 1);
    CHECK(!source.HasWork(source.Context, fake.Now));
    CheckTransmitLists(bridge);
    CheckIdle(core);
}

// The binding that the completion below sends on, and the record of the frame that it
// is called for.
static NetBindingRef_t g_nextBinding;
static uint32_t        g_endedRecord;

// Sends the next frame from inside a completion, as TCP does.
static void
SendFromCompletion(void* context, uint64_t cookie, oserr_t status)
{
    static const uint8_t    bytes[60] = { 0 };
    Fake_t*                 fake = context;
    NetBridge_t*            bridge = NetCoreGetBridge(fake->Core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = fake, .Cookie = cookie + 1 };
    NetFrame_t              frame;

    CHECK(bridge->Tx[g_endedRecord].State == NET_BRIDGE_TX_RESULT_READY);
    FakeCompletion(context, cookie, status);
    CHECK_OK(NetBridgeTxBegin(bridge, &g_nextBinding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK((uint32_t)frame.Record != g_endedRecord);
    CHECK_OK(NetFrameAppend(&frame, bytes, sizeof(bytes)));
    CHECK_OK(NetBridgeTxCommit(bridge, &frame, &completion));
}

// The record of a frame is not free before its completion has returned. A frame that
// the completion begins gets another record.
static void
TestCompletionSendsTheNextFrame(void)
{
    Fake_t                  fake;
    NetCore_t*              core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*            bridge = NetCoreGetBridge(core);
    NetBridgeTxCompletion_t completion = { .Function = SendFromCompletion, .Context = &fake, .Cookie = 1 };
    NetFrame_t              frame;
    uint8_t                 bytes[60] = { 0 };

    BringUp(core, 1);
    g_nextBinding = FindBinding(core, 1);
    CHECK_OK(NetBridgeTxBegin(bridge, &g_nextBinding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetFrameAppend(&frame, bytes, sizeof(bytes)));
    CHECK_OK(NetBridgeTxCommit(bridge, &frame, &completion));
    g_endedRecord = (uint32_t)fake.LastCookie;

    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1 && fake.Submitted == 2);
    CHECK(bridge->Tx[g_endedRecord].State == NET_BRIDGE_TX_FREE);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 2 && fake.CompletedCookies[1] == 2);
    CheckIdle(core);
}

// The adapter gives its frames back after the bridge was stopped or faulted. Their
// results are still delivered, or the stack would wait for them without an end.
static void
TestResultsArriveAfterStopAndFault(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*        bridge = NetCoreGetBridge(core);
    NetPacketContext_t* packets = NetCoreGetPackets(core);
    NetBridgeRx_t       unknown = { .Index = 4 };
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;
    uint32_t            i;

    BringUp(core, 1);
    interfaceRef = FindInterface(core, 1);
    for (i = 0; i < 2; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, i + 1));
    }

    NetBridgeStopAdmission(bridge);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.SubmittedCookies[0], OS_ECANCELLED);
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedStatus[0] == OS_ECANCELLED);
    NetBridgeRxDrop(bridge, &unknown);
    CHECK(NetBridgeIsFaulted(bridge));
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.SubmittedCookies[1], OS_ECANCELLED);
    Settle(core);
    CHECK(fake.Completions == 2);
    CheckIdle(core);
}

// A record that has used its last generation is not used again, since an old cookie
// could match it then. The other records go on.
static void
TestRecordWithoutGenerationsIsRetired(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*        bridge = NetCoreGetBridge(core);
    NetPacketContext_t* packets = NetCoreGetPackets(core);
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;

    BringUp(core, 1);
    interfaceRef = FindInterface(core, 1);
    bridge->Tx[0].Generation = UINT32_MAX - 1;
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    CHECK(fake.LastCookie == (uint64_t)UINT32_MAX << 32);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1 && bridge->Tx[0].State == NET_BRIDGE_TX_RETIRED && bridge->TxFreeCount == 3);
    CHECK(RefusesStaleResult(bridge, DEVICE, PORT, 1, fake.LastCookie));

    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 2));
    CHECK((uint32_t)fake.LastCookie == 1);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 2);
    CheckIdle(core);
}

static void
TestShutdown(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;
    uint64_t            cookie;

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // One frame is with the adapter, one receive buffer is held by a handler
    // and one is waiting in the queue. A frame that a busy adapter refused
    // left nothing in the bridge.
    frame = MakeFrame(packets, 100);
    CHECK_OK(SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    cookie = fake.LastCookie;
    fake.AcquireBusyCount = 1;
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 2));
    CHECK_OK(NetPacketRelease(packets, &frame));
    fake.Keep = true;
    CHECK(Offer(&fake, 0, 64));
    Settle(core);
    fake.Keep = false;
    CHECK(Offer(&fake, 1, 64));

    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));

    // Admission is stopped, and nothing was reported for the refused frame.
    CHECK(!Offer(&fake, 2, 64));
    CHECK(fake.Completions == 0);
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_ENOTCONNECTED, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 3));
    CHECK_OK(NetPacketRelease(packets, &frame));

    // The receive buffer of the queue was returned, the held one is not yet.
    CHECK(!fake.InFlight[1] && fake.InFlight[0]);
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK_OK(NetPacketRelease(packets, &fake.Kept[0]));
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK(!fake.InFlight[0]);

    // The frame the adapter has runs to its own result. Nothing is forced.
    CHECK(fake.Completions == 0);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, cookie, OS_EOK);
    CHECK_OK(NetCoreShutdown(core));
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 1);
    CHECK_OK(NetCoreDestroy(core));
}

// The bridge is admitting, stopped or faulted. A stop is not a fault. A fault
// of a stopped bridge is reported, and a later stop does not hide it.
static void
TestStopDoesNotHideFault(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*        bridge = NetCoreGetBridge(core);
    NetPacketContext_t* packets = NetCoreGetPackets(core);
    NetBridgeRx_t       unknown = { .Index = 4 };
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;

    BringUp(core, 1);
    interfaceRef = FindInterface(core, 1);

    // A stopped bridge refuses new work, and stopping it twice changes nothing.
    NetBridgeStopAdmission(bridge);
    NetBridgeStopAdmission(bridge);
    CHECK(!NetBridgeIsFaulted(bridge));
    CHECK(!Offer(&fake, 0, 64));
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_ENOTCONNECTED, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));

    // The bridge has four receive records, so a drop of record 4 names none.
    // That faults the bridge, which was stopped before.
    NetBridgeRxDrop(bridge, &unknown);
    CHECK(NetBridgeIsFaulted(bridge));

    // Another stop leaves the fault in place, and new work is still refused.
    NetBridgeStopAdmission(bridge);
    CHECK(NetBridgeIsFaulted(bridge));
    CHECK(!Offer(&fake, 0, 64));
    CHECK_STATUS(OS_ENOTCONNECTED, SendPacket(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    CHECK_OK(NetPacketRelease(packets, &frame));

    // Nothing was taken, so the stack can still be freed.
    CHECK(fake.ReleaseCalls == 0);
    CheckIdle(core);
}

// Brings up a stack and takes one received buffer from the bridge, the way the
// receive work source of the stack does. The caller then owes the bridge one
// import or one drop of that buffer.
static NetCore_t*
NewCoreWithTakenBuffer(
    Fake_t*        fake,
    NetBridgeRx_t* rxOut)
{
    NetCore_t* core = NewCore(fake, 4, 4, 4);

    BringUp(core, 1);
    CHECK(Offer(fake, 0, 64));
    CHECK_OK(NetBridgeRxNext(NetCoreGetBridge(core), rxOut));
    CHECK(rxOut->Checksum.Flags == CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE);
    CHECK(rxOut->Checksum.Sum == 0xC000);
    return core;
}

// A buffer that was imported cannot be imported again. The second import makes
// no packet and faults the bridge, and the buffer goes back to the adapter once.
static void
TestDoubleImportIsRefused(void)
{
    Fake_t         fake;
    NetBridgeRx_t  rx;
    NetCore_t*     core = NewCoreWithTakenBuffer(&fake, &rx);
    NetBridge_t*   bridge = NetCoreGetBridge(core);
    NetPacketRef_t first = NET_PACKET_REF_INVALID;
    NetPacketRef_t second = NET_PACKET_REF_INVALID;

    CHECK_OK(NetBridgeRxImport(bridge, &rx, &first));
    CHECK(!NetBridgeIsFaulted(bridge));

    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeRxImport(bridge, &rx, &second));
    CHECK(NetBridgeIsFaulted(bridge));
    CHECK(!NetPacketRefIsValid(&second));
    CHECK(NetCoreGetPackets(core)->Stats.ExternalInUse == 1);

    // The one packet still reads the buffer, and its release returns it.
    Settle(core);
    CHECK(fake.InFlight[0] && fake.ReleaseCalls == 0);
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &first));
    Settle(core);
    CHECK(!fake.InFlight[0] && fake.ReleaseCalls == 1 && fake.Released == 1);
    CheckIdle(core);
}

// A buffer that was dropped cannot be dropped again. The second drop faults the
// bridge and queues nothing, so the adapter gets the buffer back once.
static void
TestDoubleDropIsRefused(void)
{
    Fake_t        fake;
    NetBridgeRx_t rx;
    NetCore_t*    core = NewCoreWithTakenBuffer(&fake, &rx);
    NetBridge_t*  bridge = NetCoreGetBridge(core);

    NetBridgeRxDrop(bridge, &rx);
    CHECK(!NetBridgeIsFaulted(bridge));

    NetBridgeRxDrop(bridge, &rx);
    CHECK(NetBridgeIsFaulted(bridge));

    // FakeRxRelease also fails the test if a token is released twice.
    Settle(core);
    CHECK(!fake.InFlight[0] && fake.ReleaseCalls == 1 && fake.Released == 1);
    CheckIdle(core);
}

// A buffer that became a packet cannot be dropped as well. The drop faults the
// bridge, and the buffer stays with the packet until that is released.
static void
TestDropAfterImportIsRefused(void)
{
    Fake_t         fake;
    NetBridgeRx_t  rx;
    NetCore_t*     core = NewCoreWithTakenBuffer(&fake, &rx);
    NetBridge_t*   bridge = NetCoreGetBridge(core);
    NetPacketRef_t packet = NET_PACKET_REF_INVALID;
    uint8_t        bytes[64];

    CHECK_OK(NetBridgeRxImport(bridge, &rx, &packet));
    NetBridgeRxDrop(bridge, &rx);
    CHECK(NetBridgeIsFaulted(bridge));

    // The drop returned nothing, so the packet can still be read.
    Settle(core);
    CHECK(fake.InFlight[0] && fake.ReleaseCalls == 0);
    CHECK_OK(NetPacketCopyTo(NetCoreGetPackets(core), &packet, 0, sizeof(bytes), bytes, sizeof(bytes)));
    CHECK(memcmp(bytes, g_frames[0], sizeof(bytes)) == 0);

    CHECK_OK(NetPacketRelease(NetCoreGetPackets(core), &packet));
    Settle(core);
    CHECK(!fake.InFlight[0] && fake.ReleaseCalls == 1 && fake.Released == 1);
    CheckIdle(core);
}

// A buffer that was dropped cannot become a packet afterwards, since it is
// already on its way back to the adapter.
static void
TestImportAfterDropIsRefused(void)
{
    Fake_t         fake;
    NetBridgeRx_t  rx;
    NetCore_t*     core = NewCoreWithTakenBuffer(&fake, &rx);
    NetBridge_t*   bridge = NetCoreGetBridge(core);
    NetPacketRef_t packet = NET_PACKET_REF_INVALID;

    NetBridgeRxDrop(bridge, &rx);
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeRxImport(bridge, &rx, &packet));
    CHECK(NetBridgeIsFaulted(bridge));
    CHECK(!NetPacketRefIsValid(&packet));
    CHECK(NetCoreGetPackets(core)->Stats.ExternalInUse == 0);

    Settle(core);
    CHECK(!fake.InFlight[0] && fake.ReleaseCalls == 1 && fake.Released == 1);
    CheckIdle(core);
}

// Only a buffer that NetBridgeRxNext handed out can be imported or dropped. A
// record that still waits in the ready list is refused, and the worker then
// takes it the normal way.
static void
TestRecordThatWasNotTakenIsRefused(void)
{
    Fake_t         fake;
    NetCore_t*     core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*   bridge = NetCoreGetBridge(core);
    NetBridgeRx_t  waiting = { .Index = 0, .Data = g_frames[0], .Length = 64 };
    NetPacketRef_t packet = NET_PACKET_REF_INVALID;

    BringUp(core, 1);
    CHECK(Offer(&fake, 0, 64));

    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeRxImport(bridge, &waiting, &packet));
    CHECK(NetBridgeIsFaulted(bridge));
    CHECK(!NetPacketRefIsValid(&packet));
    NetBridgeRxDrop(bridge, &waiting);

    // The record is still in the ready list and is handled once from there.
    Settle(core);
    CHECK(NetCoreGetEthernet(core)->Received == 1);
    CHECK(!fake.InFlight[0] && fake.ReleaseCalls == 1 && fake.Released == 1);
    CheckIdle(core);
}

// NetCoreCreate checks the functions and limits that the stack reads itself.
// Every configuration below breaks one of those rules and creates nothing.
static void
TestCoreCreateRefusesBadConfigurations(void)
{
    Fake_t          fake;
    NetCoreConfig_t good;
    NetCoreConfig_t bad[9];
    NetCore_t*      core = NULL;
    uint32_t        i;

    FillCoreConfig(&fake, 4, 4, 4, &good);
    CHECK_STATUS(OS_EINVALPARAMS, NetCoreCreate(NULL, &core));
    CHECK_STATUS(OS_EINVALPARAMS, NetCoreCreate(&good, NULL));

    for (i = 0; i < 9; i++) {
        bad[i] = good;
    }
    bad[0].Now = NULL;
    bad[1].LinkFrameResult = NULL;
    bad[2].MaxInterfaces = 0;
    bad[3].MaxInterfaces = good.Bridge.MaxPorts + 1;
    bad[4].MaxAddresses = 0;
    bad[5].SourceQuota = 0;
    bad[6].MaxItemsPerPass = 0;
    bad[7].MaxPassNanoseconds = 0;
    // A rule of a part is found when the part is created. The parts that were
    // created before it are freed again.
    bad[8].Bridge.RxRecords = 0;
    for (i = 0; i < 9; i++) {
        CHECK_STATUS(OS_EINVALPARAMS, NetCoreCreate(&bad[i], &core));
        CHECK(core == NULL);
    }

    // The configuration that the bad ones were made from is accepted.
    memset(&fake, 0, sizeof(fake));
    CHECK_OK(NetCoreCreate(&good, &core));
    CHECK_OK(NetCoreDestroy(core));
}

// NetBridgeCreate checks its arguments, its limits and the backend. Every
// call below breaks one rule and creates nothing.
static void
TestBridgeCreateRefusesBadConfigurations(void)
{
    Fake_t               fake;
    NetCore_t*           core = NewCore(&fake, 4, 4, 4);
    NetPacketContext_t*  packets = NetCoreGetPackets(core);
    NetInterfaceTable_t* interfaces = NetCoreGetInterfaces(core);
    NetCoreConfig_t      coreConfig;
    NetBridgeConfig_t    good;
    NetBridgeConfig_t    bad[13];
    NetBridge_t*         bridge = NULL;
    uint32_t             i;

    FillCoreConfig(&fake, 4, 4, 4, &coreConfig);
    good = (NetBridgeConfig_t) {
        .RxRecords = coreConfig.Bridge.RxRecords,
        .TxRecords = coreConfig.Bridge.TxRecords,
        .TxPerInterface = 3,
        .TxControlReserve = 1,
        .MaxPorts = coreConfig.Bridge.MaxPorts,
        .RetryNanoseconds = coreConfig.Bridge.RetryNanoseconds,
        .Backend = coreConfig.Bridge.Backend
    };

    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(NULL, packets, interfaces, &bridge));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(&good, NULL, interfaces, &bridge));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(&good, packets, NULL, &bridge));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(&good, packets, interfaces, NULL));

    for (i = 0; i < 13; i++) {
        bad[i] = good;
    }
    // No records.
    bad[0].RxRecords = 0;
    bad[1].TxRecords = 0;
    // No port, and more ports than the bridge has entries.
    bad[2].MaxPorts = 0;
    bad[3].MaxPorts = NET_BRIDGE_MAX_PORTS + 1;
    // A reserve that leaves no record for data frames.
    bad[4].TxControlReserve = 4;
    // No share for an interface, and one that does not fit beside the reserve.
    bad[5].TxPerInterface = 0;
    bad[6].TxPerInterface = 4;
    bad[7].Backend.RxRelease = NULL;
    bad[8].Backend.TxAcquire = NULL;
    bad[9].Backend.TxSubmit = NULL;
    bad[10].Backend.TxCancel = NULL;
    // The largest share that fits is accepted without the reserve, and refused
    // with it.
    bad[11].TxControlReserve = 2;
    // A share that is smaller than the number of senders, which each have a
    // place kept for them.
    bad[12].TxPerInterface = NET_FRAME_SENDER_COUNT - 1;
    for (i = 0; i < 13; i++) {
        CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(&bad[i], packets, interfaces, &bridge));
        CHECK(bridge == NULL);
    }

    // The configuration that the bad ones were made from is accepted.
    CHECK_OK(NetBridgeCreate(&good, packets, interfaces, &bridge));
    CHECK_OK(NetBridgeDestroy(bridge));
    CheckIdle(core);
}

// The numbers of records can be any numbers. This bridge has 6 for received frames and
// 12 for transmits, and every one of them is used in both rounds.
static void
TestRecordCountsAreFree(void)
{
    static const enum NetFrameSender senders[4] = {
        NET_FRAME_SENDER_UDP, NET_FRAME_SENDER_UDP, NET_FRAME_SENDER_ICMP, NET_FRAME_SENDER_TCP
    };
    Fake_t            fake;
    NetCore_t*        core = NewCore(&fake, 6, 12, 6);
    NetBridge_t*      bridge = NetCoreGetBridge(core);
    NetInterfaceRef_t interfaceRef;
    NetBridgeStats_t  stats;
    NetPacketRef_t    frame;
    uint64_t          cookies[12];
    uint32_t          used;
    uint32_t          round;
    uint32_t          i;

    BringUp(core, 1);
    interfaceRef = FindInterface(core, 1);
    for (round = 1; round <= 2; round++) {
        for (i = 0; i < 6; i++) {
            CHECK(Offer(&fake, i, 64));
        }
        CHECK(!Offer(&fake, 6, 64));
        Settle(core);
        CHECK(fake.Released == round * 6);
        CheckReceiveLists(bridge);

        // Each record is in use once, and its result finds it.
        for (used = 0, i = 0; i < 12; i++) {
            frame = MakeFrame(NetCoreGetPackets(core), 100);
            CHECK_OK(SendPacketFrom(core, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, senders[i % 4], i));
            cookies[i] = fake.LastCookie;
            used |= 1U << (uint32_t)cookies[i];
        }
        CHECK(used == 0xFFF);
        fake.Completions = 0;
        for (i = 0; i < 12; i++) {
            NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[(i * 5) % 12], OS_EOK);
        }
        Settle(core);
        CHECK(fake.Completions == 12);
    }
    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.RxAccepted == 12 && stats.RxRefusedFull == 2 && stats.TxAccepted == 24 && stats.TxResults == 24);
    CHECK(NetBridgeIsIdle(bridge));
    CheckIdle(core);
}

// A release must name the terminal state that the port entry still shows. An entry with
// a report that nobody read is not freed, and it stays in the list once.
static void
TestRetirementAfterRecovery(void)
{
    Fake_t fake;
    NetCore_t* core = NewCore(&fake, 4, 4, 4);
    NetBridge_t* bridge = NetCoreGetBridge(core);
    NetAdapterStatus_t failed = { .State = NET_ADAPTER_FAILED, .Mtu = 1500 };
    NetAdapterStatus_t running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    NetBridgeLifecycleEvent_t old;
    NetBridgeLifecycleEvent_t next;
    NetBridgeLifecycleEvent_t bad;

    NetTestOnState(bridge, 1, 0, 1, &failed);
    CHECK_OK(NetBridgeLifecycleNext(bridge, &old));

    // A request that names no port entry or no terminal state is refused before the
    // entry is looked at.
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeReleasePort(bridge, NULL));
    bad = old;
    bad.PortIndex = 4;
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeReleasePort(bridge, &bad));
    bad = old;
    bad.State = NET_ADAPTER_RUNNING;
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeReleasePort(bridge, &bad));

    // The same state is reported again. It has not been read, so the entry stays.
    NetTestOnState(bridge, 1, 0, 1, &failed);
    CHECK_STATUS(OS_ENOENT, NetBridgeReleasePort(bridge, &old));
    CHECK_OK(NetBridgeLifecycleNext(bridge, &old));

    // Two reports are read as one.
    NetTestOnState(bridge, 1, 0, 1, &failed);
    NetTestOnState(bridge, 1, 0, 1, &running);
    CHECK_STATUS(OS_ENOENT, NetBridgeReleasePort(bridge, &old));
    NetTestOnState(bridge, 2, 3, 2, &running);
    CHECK_OK(NetBridgeLifecycleNext(bridge, &next));
    CHECK(next.Device == 1 && next.Port == 0 && next.InstanceId == 1);
    CHECK(next.State == NET_ADAPTER_RUNNING && next.PortIndex == old.PortIndex);
    CHECK_STATUS(OS_ENOENT, NetBridgeReleasePort(bridge, &old));
    CHECK_OK(NetBridgeLifecycleNext(bridge, &next));
    CHECK(next.Device == 2 && next.Port == 3 && next.InstanceId == 2);
    CHECK(next.PortIndex != old.PortIndex);
    CHECK(!NetBridgeLifecycleHasWork(bridge));
    CheckIdle(core);
}

// The bridge keeps a release that cannot go ahead yet and finishes it itself.
// The release waits while the interface of the device and port exists, a
// stale event never takes its place, and a new report drops it. The bridge has one
// port entry, so a second device only fits after the entry of the first was freed.
static void
TestBridgeFinishesPortReleases(void)
{
    Fake_t                    fake;
    NetCore_t*                core = NewCore(&fake, 4, 4, 4);
    NetCoreConfig_t           coreConfig;
    NetBridgeConfig_t         config;
    NetInterfaceTable_t*      interfaces;
    NetBridge_t*              bridge = NULL;
    NetInterfaceConfig_t      interfaceConfig = {
        .Kind = NET_INTERFACE_KIND_ADAPTER, .Device = 7, .Port = 0, .Mtu = 1500,
        .Framing = NET_LINK_FRAMING_ETHERNET
    };
    NetInterfaceRef_t         interfaceRef;
    NetAdapterStatus_t        failed = { .State = NET_ADAPTER_FAILED, .Mtu = 1500 };
    NetAdapterStatus_t        closed = { .State = NET_ADAPTER_CLOSED, .Mtu = 1500 };
    NetAdapterStatus_t        running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    NetBridgeLifecycleEvent_t old;
    NetBridgeLifecycleEvent_t terminal;
    NetBridgeLifecycleEvent_t event;
    NetBridgeStats_t          stats;

    FillCoreConfig(&fake, 4, 4, 4, &coreConfig);
    config = coreConfig.Bridge;
    config.MaxPorts = 1;
    CHECK_OK(NetInterfaceTableCreate(2, &interfaces));
    CHECK_OK(NetBridgeCreate(&config, NetCoreGetPackets(core), interfaces, &bridge));

    // Instance 1 reports two terminal states, and the worker reads both.
    NetTestOnState(bridge, 7, 0, 1, &failed);
    CHECK_OK(NetBridgeLifecycleNext(bridge, &old));
    NetTestOnState(bridge, 7, 0, 1, &closed);
    CHECK_OK(NetBridgeLifecycleNext(bridge, &terminal));
    CHECK(terminal.State == NET_ADAPTER_CLOSED && old.State == NET_ADAPTER_FAILED);

    // The interface of the device and port exists, so the release waits. A
    // stale event is refused and does not take the place of that release.
    CHECK_OK(NetInterfaceTableAdd(interfaces, &interfaceConfig, &interfaceRef));
    CHECK_STATUS(OS_EBUSY, NetBridgeReleasePort(bridge, &terminal));
    CHECK_STATUS(OS_ENOENT, NetBridgeReleasePort(bridge, &old));
    NetBridgeReleaseDrainedPorts(bridge);
    NetTestOnState(bridge, 8, 0, 2, &running);
    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.LifecycleDropped == 1 && !NetBridgeLifecycleHasWork(bridge));

    // Once the interface is removed, the bridge gives the entry back without
    // being asked again, and the next device takes it.
    CHECK_OK(NetInterfaceTableRemove(interfaces, &interfaceRef));
    NetBridgeReleaseDrainedPorts(bridge);
    NetTestOnState(bridge, 8, 0, 2, &failed);
    CHECK_OK(NetBridgeLifecycleNext(bridge, &event));
    CHECK(event.Device == 8 && event.InstanceId == 2 && event.PortIndex == terminal.PortIndex);

    // Instance 2 recovers while its release waits. The report drops the release, so the
    // entry stays in use after the interface is gone.
    interfaceConfig.Device = 8;
    CHECK_OK(NetInterfaceTableAdd(interfaces, &interfaceConfig, &interfaceRef));
    CHECK_STATUS(OS_EBUSY, NetBridgeReleasePort(bridge, &event));
    NetTestOnState(bridge, 8, 0, 2, &running);
    CHECK_OK(NetBridgeLifecycleNext(bridge, &event));
    CHECK(event.State == NET_ADAPTER_RUNNING);
    CHECK_OK(NetInterfaceTableRemove(interfaces, &interfaceRef));
    NetBridgeReleaseDrainedPorts(bridge);
    NetTestOnState(bridge, 9, 0, 3, &running);
    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.LifecycleDropped == 2);

    NetBridgeStopAdmission(bridge);
    CHECK_OK(NetBridgeDestroy(bridge));
    NetInterfaceTableDestroy(interfaces);
    CheckIdle(core);
}

// Physical removal uses the production lifecycle path without a separate
// configuration command. Closed interfaces stay reachable until removal arrives.
static void
TestPhysicalRemovalReclaimsInterfaces(void)
{
    Fake_t fake;
    NetCore_t* core = NewCore(&fake, 4, 4, 4);
    NetAdapterStatus_t running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    NetAdapterStatus_t closed = { .State = NET_ADAPTER_CLOSED, .Mtu = 1500 };
    NetInterfaceRef_t ref;
    NetBridgeStats_t stats;
    uint32_t device;

    for (device = 10; device < 50; device++) {
        NetTestOnState(NetCoreGetBridge(core), device, 0, device, &running);
        Settle(core);
        CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), device, 0, &ref));
        NetTestOnState(NetCoreGetBridge(core), device, 0, device, &closed);
        Settle(core);
        CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), device, 0, &ref));
        NetTestOnRemoved(NetCoreGetBridge(core), device, 0, device);
        Settle(core);
        CHECK_STATUS(OS_ENOENT, NetInterfaceTableFind(NetCoreGetInterfaces(core), device, 0, &ref));
    }
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.LifecycleDropped == 0);
    CheckIdle(core);
}

// Removal is sticky across a coalesced snapshot of the replacement session.
// The new device receives a fresh interface, zone and administrative state.
static void
TestRemovalBeforeRediscovery(void)
{
    Fake_t fake;
    NetCore_t* core = NewCore(&fake, 4, 4, 4);
    NetInterfaceRef_t before;
    NetInterfaceRef_t after;
    NetInterface_t oldInterface;
    NetInterface_t newInterface;
    NetAddressRef_t addressRef;
    NetInterfaceAddress_t address = {
        .Address = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 2 } },
        .PrefixLength = 24, .State = NET_ADDRESS_PREFERRED,
        .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    NetRoute_t route = { .Destination = { .Family = NET_FAMILY_IPV4 } };
    NetRouteResult_t result;

    BringUp(core, 1);
    before = FindInterface(core, 1);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &before, &oldInterface));
    CHECK(oldInterface.AdminUp);
    address.Interface = before;
    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(core), &address, &addressRef));
    route.Interface = before;
    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(core), &route));
    NetTestOnRemoved(NetCoreGetBridge(core), DEVICE, PORT, 1);
    Publish(core, 2, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    after = FindInterface(core, 2);
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableGet(NetCoreGetInterfaces(core), &before, &newInterface));
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &after, &newInterface));
    CHECK(newInterface.ZoneId != oldInterface.ZoneId && !newInterface.AdminUp);
    CHECK_STATUS(OS_ENOENT, NetAddressTableGet(NetCoreGetAddresses(core), &addressRef, &(NetAddressEntry_t) { 0 }));
    CHECK_OK(NetInterfaceTableSetAdminState(NetCoreGetInterfaces(core), &after, true));
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(NetCoreGetRoutes(core), &address.Address, &result));
    CheckIdle(core);
}

// Fills bytes with a sequence that never contains 0xCC, the byte the adapter
// model leaves in a slot it hands out.
static void
FillFrameBytes(
    uint8_t* bytes,
    uint32_t length)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        bytes[i] = (uint8_t)(i % 0xCC);
    }
}

// A frame is written straight into the adapter slot: begin, append, commit.
// The adapter gets exactly the bytes that were written, with their length and
// the checksum request, and the result is delivered once.
static void
TestFrameIsWrittenIntoTheSlot(void)
{
    Fake_t                  fake;
    NetCore_t*              core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*            bridge = NetCoreGetBridge(core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = &fake, .Cookie = 0x77 };
    NetBindingRef_t         binding;
    NetBridgeStats_t        stats;
    NetFrame_t              frame;
    uint8_t                 bytes[200];
    uint32_t                i;

    BringUp(core, 1);
    binding = FindBinding(core, 1);
    FillFrameBytes(bytes, sizeof(bytes));

    // The frame starts empty in the slot of the adapter. It may hold the MTU
    // plus the Ethernet header, although the slot is larger. The slot still
    // has its old contents, and beginning the frame does not change them.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK(NetFrameIsOpen(&frame) && fake.SlotHeld && fake.AcquireCalls == 1);
    CHECK(NetFrameGetLength(&frame) == 0 && NetFrameGetRemaining(&frame) == 1514);
    CHECK(fake.Slot[0] == 0xCC && fake.Slot[1513] == 0xCC);
    CHECK(!NetBridgeIsIdle(bridge));

    // The headers and the payload are appended.
    bytes[24] = 0x12;
    bytes[25] = 0x34;
    CHECK_OK(NetFrameAppend(&frame, &bytes[0], 42));
    CHECK_OK(NetFrameSetChecksum(&frame, 34, 6, true));
    CHECK_OK(NetFrameAppend(&frame, &bytes[42], 100));
    CHECK(fake.Submitted == 0);

    CHECK_OK(NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK(!NetFrameIsOpen(&frame));
    CHECK(fake.Submitted == 1 && fake.LastLength == 142 && !fake.SlotHeld);
    CHECK(memcmp(fake.LastFrame, bytes, 142) == 0);
    CHECK(fake.LastChecksum.Start == 34 && fake.LastChecksum.Offset == 6 && fake.LastChecksum.Udp);
    // Nothing was written past the frame.
    for (i = 142; i < sizeof(fake.Slot); i++) {
        CHECK(fake.Slot[i] == 0xCC);
    }

    // The frame is closed, so it can be neither committed nor aborted again.
    CHECK_STATUS(OS_ENOENT, NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK_STATUS(OS_ENOENT, NetBridgeTxAbort(bridge, &frame));

    NetTestOnTransmitted(bridge, DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 0x77 && fake.CompletedStatus[0] == OS_EOK);

    // A frame without a checksum request sends none, also on a record that
    // had one before.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetFrameAppend(&frame, bytes, 60));
    CHECK_OK(NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK(fake.LastLength == 60 && fake.LastChecksum.Start == 0 && !fake.LastChecksum.Udp);
    NetTestOnTransmitted(bridge, DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);

    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.TxAccepted == 2 && stats.TxResults == 2 && stats.TxAborted == 0 && stats.TxBuildLeaks == 0);
    CheckIdle(core);
}

// The limit of a frame is the lower of the adapter slot and what the
// interface allows. Bytes that pass it are refused, and the frame can still
// be committed or aborted afterwards.
static void
TestFrameLimit(void)
{
    Fake_t                  fake;
    NetCore_t*              core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*            bridge = NetCoreGetBridge(core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = &fake, .Cookie = 1 };
    NetBindingRef_t         binding;
    NetFrame_t              frame;
    uint8_t                 bytes[2048];

    BringUp(core, 1);
    binding = FindBinding(core, 1);
    FillFrameBytes(bytes, sizeof(bytes));

    // The interface allows 1514 bytes. One byte more does not fit.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_STATUS(OS_EBUFFER, NetFrameAppend(&frame, bytes, 1515));
    CHECK(NetFrameGetLength(&frame) == 0);
    CHECK_OK(NetFrameAppend(&frame, bytes, 1514));
    CHECK_STATUS(OS_EBUFFER, NetFrameAppend(&frame, bytes, 1));
    CHECK_OK(NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK(fake.LastLength == 1514 && memcmp(fake.LastFrame, bytes, 1514) == 0);
    NetTestOnTransmitted(bridge, DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);

    // A slot that is smaller than that sets the limit.
    fake.SlotCapacity = 50;
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK(NetFrameGetRemaining(&frame) == 50);
    CHECK_STATUS(OS_EBUFFER, NetFrameAppend(&frame, bytes, 51));
    CHECK_OK(NetBridgeTxAbort(bridge, &frame));
    CHECK(!fake.SlotHeld);

    // A slot without room cannot hold a frame. It is given back.
    fake.SlotCapacity = 0;
    CHECK_STATUS(OS_EINVALPARAMS,
                 NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK(!NetFrameIsOpen(&frame) && !fake.SlotHeld);
    fake.SlotCapacity = sizeof(fake.Slot);
    CHECK(fake.Completions == 1);
    CheckIdle(core);
}

// A frame that is given up leaves nothing behind: the adapter slot goes back,
// the record is free, and nothing is reported. A commit that cannot work ends
// the frame the same way.
static void
TestFrameAbortAndFailedCommit(void)
{
    Fake_t                  fake;
    NetCore_t*              core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*            bridge = NetCoreGetBridge(core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = &fake, .Cookie = 1 };
    NetBridgeTxCompletion_t noFunction = { .Context = &fake, .Cookie = 2 };
    NetBindingRef_t         binding;
    NetBridgeStats_t        stats;
    NetFrame_t              frame;
    NetFrame_t              copy;
    uint8_t                 bytes[64];

    BringUp(core, 1);
    binding = FindBinding(core, 1);
    FillFrameBytes(bytes, sizeof(bytes));

    // Abort, with and without bytes written.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetBridgeTxAbort(bridge, &frame));
    CHECK(!NetFrameIsOpen(&frame) && !fake.SlotHeld && NetBridgeIsIdle(bridge));
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetFrameAppend(&frame, bytes, 60));
    copy = frame;
    CHECK_OK(NetBridgeTxAbort(bridge, &frame));
    CHECK(!fake.SlotHeld && NetBridgeIsIdle(bridge) && fake.Submitted == 0);

    // A copy of the frame object that was kept does not bring the frame back.
    CHECK_STATUS(OS_ENOENT, NetBridgeTxCommit(bridge, &copy, &completion));
    CHECK_STATUS(OS_ENOENT, NetBridgeTxAbort(bridge, &copy));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxCommit(bridge, NULL, &completion));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxAbort(bridge, NULL));

    // A frame that is shorter than an Ethernet header is not sent.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetFrameAppend(&frame, bytes, 13));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK(!NetFrameIsOpen(&frame) && !fake.SlotHeld && NetBridgeIsIdle(bridge));

    // A commit must name where the result goes.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetFrameAppend(&frame, bytes, 60));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxCommit(bridge, &frame, NULL));
    CHECK(!NetFrameIsOpen(&frame) && !fake.SlotHeld && NetBridgeIsIdle(bridge));
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetFrameAppend(&frame, bytes, 60));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxCommit(bridge, &frame, &noFunction));
    CHECK(!fake.SlotHeld && NetBridgeIsIdle(bridge));

    // The adapter refuses the submit: the driver was replaced after the frame
    // began. The sender gets that status and nothing else follows.
    fake.SubmitStatus = OS_ENOENT;
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetFrameAppend(&frame, bytes, 60));
    CHECK_STATUS(OS_ENOENT, NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK(!NetFrameIsOpen(&frame) && !fake.SlotHeld && NetBridgeIsIdle(bridge));
    fake.SubmitStatus = OS_EOK;

    Settle(core);
    CHECK(fake.Submitted == 0 && fake.Completions == 0);
    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.TxAborted == 6 && stats.TxAccepted == 0 && stats.TxBuildLeaks == 0);

    // Every one of these frames used the first record, and each use got its
    // own generation. The next frame is the seventh use.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetFrameAppend(&frame, bytes, 60));
    CHECK_OK(NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK(fake.LastCookie == ((7ULL << 32) | 0));
    NetTestOnTransmitted(bridge, DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1);
    CheckIdle(core);
}

// The statuses of a frame that cannot begin. None of them holds a record or
// an adapter slot afterwards.
static void
TestFrameBeginRefusals(void)
{
    Fake_t                  fake;
    NetCore_t*              core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*            bridge = NetCoreGetBridge(core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = &fake, .Cookie = 1 };
    NetBindingRef_t         binding;
    NetBindingRef_t         bad;
    NetBridgeStats_t        stats;
    NetFrame_t              frame;
    uint8_t                 bytes[64];
    uint32_t                i;

    BringUp(core, 1);
    binding = FindBinding(core, 1);
    FillFrameBytes(bytes, sizeof(bytes));

    CHECK_STATUS(OS_EINVALPARAMS,
                 NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxBegin(bridge, NULL, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_STATUS(OS_EINVALPARAMS,
                 NetBridgeTxBegin(bridge, &binding, (enum NetPacketClass)7, NET_FRAME_SENDER_UDP, &frame));
    // A data frame must name its sender.
    CHECK_STATUS(OS_EINVALPARAMS,
                 NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_NONE, &frame));
    CHECK_STATUS(OS_EINVALPARAMS,
                 NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_END, &frame));
    bad = binding;
    bad.Interface.Slot = NET_BRIDGE_MAX_INTERFACES;
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxBegin(bridge, &bad, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));

    // A binding of an earlier attachment, and an interface that is not there.
    bad = binding;
    bad.Generation++;
    CHECK_STATUS(OS_ENOENT, NetBridgeTxBegin(bridge, &bad, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    bad = binding;
    bad.Interface.Generation++;
    CHECK_STATUS(OS_ENOENT, NetBridgeTxBegin(bridge, &bad, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK(!NetFrameIsOpen(&frame) && fake.AcquireCalls == 0);

    // The adapter has no free slot, several times in a row. That costs no
    // record and no generation: the frame that is sent afterwards is the
    // first use of the first record.
    fake.AcquireBusyCount = 3;
    for (i = 0; i < 3; i++) {
        CHECK_STATUS(OS_EBUSY, NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
        CHECK(!NetFrameIsOpen(&frame) && NetBridgeIsIdle(bridge));
    }
    // Another error of the adapter is handed on as it is.
    fake.AcquireStatus = OS_EUNKNOWN;
    CHECK_STATUS(OS_EUNKNOWN, NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    fake.AcquireStatus = OS_EOK;
    CHECK(NetBridgeIsIdle(bridge) && !fake.SlotHeld);
    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.TxBusy == 3 && stats.TxAborted == 0);

    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_OK(NetFrameAppend(&frame, bytes, 60));
    CHECK_OK(NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK(fake.LastCookie == ((1ULL << 32) | 0));
    NetTestOnTransmitted(bridge, DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1);

    // A stopped bridge begins nothing.
    NetBridgeStopAdmission(bridge);
    CHECK_STATUS(OS_ENOTCONNECTED,
                 NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK(!NetFrameIsOpen(&frame));
    CheckIdle(core);
}

// One frame can be open at a time. A sender that begins a frame and then
// returns without a commit or an abort has a bug. The next begin finds the
// frame, gives its adapter slot back and counts it, so the slot is not lost.
static void
TestFrameLeftOpenIsAborted(void)
{
    Fake_t                  fake;
    NetCore_t*              core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*            bridge = NetCoreGetBridge(core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = &fake, .Cookie = 5 };
    NetBindingRef_t         binding;
    NetBridgeStats_t        stats;
    NetFrame_t              left;
    NetFrame_t              frame;
    uint8_t                 bytes[64];

    BringUp(core, 1);
    binding = FindBinding(core, 1);
    FillFrameBytes(bytes, sizeof(bytes));

    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &left));
    CHECK_OK(NetFrameAppend(&left, bytes, 30));

    // The adapter model has one slot and checks that it is free, so this
    // begin only works because the slot of the first frame was given back.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    NetBridgeGetStats(bridge, &stats);
    CHECK(stats.TxBuildLeaks == 1 && stats.TxAborted == 1);

    // The frame that was left open is gone, and cannot end the new one.
    CHECK_STATUS(OS_ENOENT, NetBridgeTxCommit(bridge, &left, &completion));
    CHECK_STATUS(OS_ENOENT, NetBridgeTxAbort(bridge, &left));
    CHECK(NetFrameIsOpen(&frame) && fake.SlotHeld);

    // The new frame holds only its own bytes, although the old one wrote
    // into the same slot.
    CHECK(NetFrameGetLength(&frame) == 0);
    CHECK_OK(NetFrameAppend(&frame, &bytes[20], 40));
    CHECK_OK(NetBridgeTxCommit(bridge, &frame, &completion));
    CHECK(fake.LastLength == 40 && memcmp(fake.LastFrame, &bytes[20], 40) == 0);
    NetTestOnTransmitted(bridge, DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 5);

    // A frame that is still open when the worker stops is found by the idle
    // check. Aborting it lets the bridge finish.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK(!NetBridgeIsIdle(bridge));
    CHECK_OK(NetBridgeTxAbort(bridge, &frame));
    CheckIdle(core);
}

// An adapter needs a transmit slot for every frame the bridge may admit for
// its interface at once. One that reports fewer is logged and counted each
// time it starts running. It keeps working.
static void
TestAdapterShortOfTransmitSlots(void)
{
    Fake_t             fake;
    NetCore_t*         core;
    NetAdapterStatus_t status = { .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };
    NetCoreStats_t     stats;

    // An interface may have six data frames and two control frames with its
    // adapter, so the adapter needs eight slots.
    g_txPerInterface = 6;
    g_txControlReserve = 2;
    core = NewCore(&fake, 4, 8, 4);
    g_txPerInterface = 0;
    g_txControlReserve = 0;
    fake.InstanceId = 1;

    // The adapter is attached when it reports its MTU. Its pools are not
    // sized yet, so it reports no slot count and nothing is checked.
    status.State = NET_ADAPTER_OPEN;
    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, 1, &status);
    Settle(core);
    NetCoreGetStats(core, &stats);
    CHECK(stats.BindingsAttached == 1 && stats.BindingsShortOfTxSlots == 0);

    // It starts running with seven slots, one too few.
    status.State = NET_ADAPTER_RUNNING;
    status.TxSlots = 7;
    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, 1, &status);
    Settle(core);
    NetCoreGetStats(core, &stats);
    CHECK(stats.BindingsShortOfTxSlots == 1);

    // A report that changes nothing about that is not counted again, and
    // neither is a state in which the adapter does not run.
    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, 1, &status);
    status.State = NET_ADAPTER_PRIME;
    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, 1, &status);
    Settle(core);
    NetCoreGetStats(core, &stats);
    CHECK(stats.BindingsShortOfTxSlots == 1);

    // Each new start is checked: too few slots again, then enough of them,
    // then an adapter that reports no count.
    status.State = NET_ADAPTER_RUNNING;
    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, 1, &status);
    Settle(core);
    NetCoreGetStats(core, &stats);
    CHECK(stats.BindingsShortOfTxSlots == 2);

    status.State = NET_ADAPTER_PRIME;
    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, 1, &status);
    Settle(core);
    status.State = NET_ADAPTER_RUNNING;
    status.TxSlots = 8;
    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, 1, &status);
    Settle(core);
    status.State = NET_ADAPTER_PRIME;
    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, 1, &status);
    Settle(core);
    status.State = NET_ADAPTER_RUNNING;
    status.TxSlots = 0;
    NetTestOnState(NetCoreGetBridge(core), DEVICE, PORT, 1, &status);
    Settle(core);
    NetCoreGetStats(core, &stats);
    CHECK(stats.BindingsShortOfTxSlots == 2 && stats.BindingsAttached == 1);
    CheckIdle(core);
}

// The number of data frames of a sender that the bridge counts on an interface.
static uint32_t
PlacesInUse(
    NetBridge_t*           bridge,
    const NetBindingRef_t* binding,
    enum NetFrameSender    sender)
{
    return bridge->TxDataInUse[binding->Interface.Slot][sender];
}

// Checks that no frame is counted on any interface, for any sender.
static void
CheckNoPlaceInUse(
    NetBridge_t* bridge)
{
    uint32_t slot;
    uint32_t sender;

    for (slot = 0; slot < NET_BRIDGE_MAX_INTERFACES; slot++) {
        for (sender = 0; sender < NET_FRAME_SENDER_END; sender++) {
            CHECK(bridge->TxDataInUse[slot][sender] == 0);
        }
        CHECK(bridge->TxControlInUse[slot] == 0);
    }
    CHECK(bridge->TxInUse == 0 && bridge->TxCancelPending == 0);
}

// Begins a frame of a sender, writes 60 bytes and commits it. Returns the first
// status that is not OS_EOK. cookieOut receives the cookie the adapter got.
static oserr_t
SendFrameOf(
    Fake_t*                fake,
    const NetBindingRef_t* binding,
    enum NetPacketClass    packetClass,
    enum NetFrameSender    sender,
    uint64_t*              cookieOut)
{
    NetBridge_t*            bridge = NetCoreGetBridge(fake->Core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = fake };
    NetFrame_t              frame;
    uint8_t                 bytes[60] = { 0 };
    oserr_t                 oserr;

    oserr = NetBridgeTxBegin(bridge, binding, packetClass, sender, &frame);
    if (oserr != OS_EOK) {
        return oserr;
    }
    CHECK_OK(NetFrameAppend(&frame, bytes, sizeof(bytes)));
    oserr = NetBridgeTxCommit(bridge, &frame, &completion);
    if (oserr == OS_EOK) {
        *cookieOut = fake->LastCookie;
    }
    return oserr;
}

// Creates a stack with the given share per interface and control reserve, and
// a running adapter.
static NetCore_t*
NewCoreWithLimits(
    Fake_t*  fake,
    uint32_t txRecords,
    uint32_t txPerInterface,
    uint32_t txControlReserve)
{
    NetCore_t* core;

    g_txPerInterface = txPerInterface;
    g_txControlReserve = txControlReserve;
    core = NewCore(fake, 4, txRecords, 4);
    g_txPerInterface = 0;
    g_txControlReserve = 0;
    BringUp(core, 1);
    return core;
}

// The interface has eight data places, as in the runtime. A sender that sends
// alone gets six of them. The other two are kept for the other senders, and a
// sender gets its place only while it has no frame. Control frames use none of
// the places.
static void
TestDataPlacePerSender(void)
{
    const enum NetFrameSender senders[3] = { NET_FRAME_SENDER_ICMP, NET_FRAME_SENDER_UDP, NET_FRAME_SENDER_TCP };
    Fake_t                    fake;
    NetCore_t*                core;
    NetBridge_t*              bridge;
    NetBindingRef_t           binding;
    uint64_t                  cookies[8];
    uint64_t                  controlCookies[8];
    uint64_t                  unused;
    uint32_t                  acquires;
    uint32_t                  first;
    uint32_t                  i;

    // Each sender takes the turn of the one that fills the interface.
    for (first = 0; first < 3; first++) {
        enum NetFrameSender busy = senders[first];
        enum NetFrameSender second = senders[(first + 1) % 3];
        enum NetFrameSender third = senders[(first + 2) % 3];

        core = NewCoreWithLimits(&fake, 32, 8, 8);
        bridge = NetCoreGetBridge(core);
        binding = FindBinding(core, 1);

        for (i = 0; i < 6; i++) {
            CHECK_OK(SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, busy, &cookies[i]));
        }
        acquires = fake.AcquireCalls;
        CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, busy, &unused));

        // The second sender finds its place. It has a frame then, so it does not
        // get the place that is kept for the third one, and neither does the
        // first.
        CHECK_OK(SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, second, &cookies[6]));
        CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, second, &unused));
        CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, busy, &unused));
        CHECK_OK(SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, third, &cookies[7]));

        // All eight places are in use. A refusal never asks the adapter.
        for (i = 0; i < 3; i++) {
            CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, senders[i], &unused));
        }
        CHECK(fake.AcquireCalls == acquires + 2);
        CHECK(PlacesInUse(bridge, &binding, busy) == 6 && PlacesInUse(bridge, &binding, second) == 1);
        CHECK(PlacesInUse(bridge, &binding, third) == 1);

        // The control places are all free. The sender of a control frame is not
        // counted, whichever it is.
        for (i = 0; i < 8; i++) {
            CHECK_OK(SendFrameOf(&fake, &binding, NET_PACKET_CLASS_CONTROL, i < 4 ? NET_FRAME_SENDER_NONE : busy,
                                 &controlCookies[i]));
        }
        CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_CONTROL, NET_FRAME_SENDER_NONE, &unused));
        CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_NONE) == 0 && PlacesInUse(bridge, &binding, busy) == 6);
        for (i = 0; i < 8; i++) {
            NetTestOnTransmitted(bridge, DEVICE, PORT, 1, controlCookies[i], OS_EOK);
        }
        Settle(core);
        CHECK(fake.Completions == 8 && PlacesInUse(bridge, &binding, busy) == 6);
        fake.Completions = 0;

        // The only frame of the third sender ends. Its place is kept for it again.
        NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[7], OS_EOK);
        Settle(core);
        CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, busy, &unused));
        CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, second, &unused));
        CHECK_OK(SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, third, &cookies[7]));

        // One of six frames ends while every sender has one. Nobody has a place
        // kept for it now, so any sender gets the free one.
        NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[0], OS_EOK);
        Settle(core);
        CHECK_OK(SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, second, &cookies[0]));
        CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, busy, &unused));

        for (i = 0; i < 8; i++) {
            NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[i], OS_EOK);
        }
        Settle(core);
        CHECK(fake.Completions == 10);
        CheckNoPlaceInUse(bridge);
        CheckIdle(core);
    }
}

// A place is free again after every way a frame can end before the adapter
// has it: an abort, a commit that fails, and a frame that was left open. An
// adapter without room takes no place. While a cancel is tried again the frame
// keeps its place, since the bridge still holds its adapter slot.
static void
TestDataPlaceAfterUnsentFrame(void)
{
    Fake_t                  fake;
    NetCore_t*              core = NewCoreWithLimits(&fake, 8, 3, 2);
    NetBridge_t*            bridge = NetCoreGetBridge(core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = &fake };
    NetBindingRef_t         binding = FindBinding(core, 1);
    NetFrame_t              left;
    NetFrame_t              frame;
    uint64_t                cookie;

    // The adapter is full.
    fake.AcquireBusyCount = 1;
    CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_TCP, &cookie));
    CheckNoPlaceInUse(bridge);

    // An open frame has its place, and an abort gives it back.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_TCP, &frame));
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_TCP) == 1);
    CHECK_OK(NetBridgeTxAbort(bridge, &frame));
    CheckNoPlaceInUse(bridge);

    // A frame that is too short, and one that the adapter does not take.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_TCP, &frame));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxCommit(bridge, &frame, &completion));
    CheckNoPlaceInUse(bridge);
    fake.SubmitStatus = OS_ENOTCONNECTED;
    CHECK_STATUS(OS_ENOTCONNECTED,
                 SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_TCP, &cookie));
    CheckNoPlaceInUse(bridge);

    // The cancel of a failed submit fails twice. TCP gets no second place until
    // it works, and the places of the others are not touched.
    fake.CancelStatus = OS_EBUSY;
    fake.CancelFailures = 2;
    CHECK_STATUS(OS_ENOTCONNECTED,
                 SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_TCP, &cookie));
    fake.SubmitStatus = OS_EOK;
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_TCP) == 1);
    CHECK_STATUS(OS_EBUSY, SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_TCP, &cookie));
    Settle(core);
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_TCP) == 1);
    fake.Now += 1000;
    Settle(core);
    CheckNoPlaceInUse(bridge);

    // The begin of another sender finds a frame that was left open.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_TCP, &left));
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_ICMP, &frame));
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_TCP) == 0);
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_ICMP) == 1);
    CHECK_OK(NetBridgeTxAbort(bridge, &frame));
    CheckNoPlaceInUse(bridge);
    CHECK(fake.Completions == 0);
    CheckIdle(core);
}

// A frame that the adapter has keeps its place until its result was delivered,
// also when the link goes down, the adapter closes or the stack shuts down
// meanwhile. A result that the driver repeats gives back nothing.
static void
TestDataPlaceAfterResult(void)
{
    Fake_t                     fake;
    NetCore_t*                 core = NewCoreWithLimits(&fake, 16, 6, 2);
    NetBridge_t*               bridge = NetCoreGetBridge(core);
    NetBindingRef_t            binding = FindBinding(core, 1);
    struct ctt_netadapter_link down = { .status = CTT_NETADAPTER_LINK_STATUS_DOWN };
    uint64_t                   cookies[4];
    uint32_t                   i;

    for (i = 0; i < 4; i++) {
        CHECK_OK(SendFrameOf(&fake, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &cookies[i]));
    }

    // The driver reports the first frame twice before the worker runs, and once
    // more afterwards. The place is free once the result was delivered.
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[0], OS_EOK);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[0], OS_EOK);
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_UDP) == 4);
    Settle(core);
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_UDP) == 3);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[0], OS_EOK);
    Settle(core);
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_UDP) == 3 && fake.Completions == 1);

    // The link goes down. The frames stay with the adapter.
    NetTestOnLink(bridge, DEVICE, PORT, 1, &down);
    Settle(core);
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_UDP) == 3);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[1], OS_ENOTCONNECTED);
    Settle(core);
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_UDP) == 2);

    // The session ends, and the adapter reports the frame it gave up.
    Publish(core, 1, NET_ADAPTER_CLOSED, 1500, false);
    Settle(core);
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_UDP) == 2);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[2], OS_ECANCELLED);
    Settle(core);
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_UDP) == 1);

    // The shutdown waits for the last one.
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK(PlacesInUse(bridge, &binding, NET_FRAME_SENDER_UDP) == 1);
    NetTestOnTransmitted(bridge, DEVICE, PORT, 1, cookies[3], OS_ECANCELLED);
    CHECK_OK(NetCoreShutdown(core));
    CHECK(fake.Completions == 4);
    CheckNoPlaceInUse(bridge);
    CHECK_OK(NetCoreDestroy(core));
}

// A frame that was written into a packet block is no frame of the bridge, so
// the bridge neither sends nor aborts it.
static void
TestBridgeRefusesBlockFrame(void)
{
    Fake_t                  fake;
    NetCore_t*              core = NewCore(&fake, 4, 4, 4);
    NetBridge_t*            bridge = NetCoreGetBridge(core);
    NetPacketContext_t*     packets = NetCoreGetPackets(core);
    NetBridgeTxCompletion_t completion = { .Function = FakeCompletion, .Context = &fake };
    NetPacketRef_t          packet = NET_PACKET_REF_INVALID;
    NetBindingRef_t         binding;
    NetFrame_t              frame;
    NetFrame_t              blockFrame;
    uint8_t                 bytes[60] = { 0 };

    BringUp(core, 1);
    binding = FindBinding(core, 1);
    CHECK_OK(NetFrameOpenPacket(packets, 1514, &blockFrame, &packet));
    CHECK_OK(NetFrameAppend(&blockFrame, bytes, sizeof(bytes)));
    CHECK_STATUS(OS_ENOENT, NetBridgeTxCommit(bridge, &blockFrame, &completion));

    // The same holds while the bridge has a frame open.
    CHECK_OK(NetBridgeTxBegin(bridge, &binding, NET_PACKET_CLASS_DATA, NET_FRAME_SENDER_UDP, &frame));
    CHECK_STATUS(OS_ENOENT, NetBridgeTxCommit(bridge, &blockFrame, &completion));
    CHECK_STATUS(OS_ENOENT, NetBridgeTxAbort(bridge, &blockFrame));
    CHECK(NetFrameIsOpen(&blockFrame) && fake.Submitted == 0);
    CHECK_OK(NetBridgeTxAbort(bridge, &frame));
    CHECK_OK(NetPacketRelease(packets, &packet));
    CheckIdle(core);
}

int
main(void)
{
    TestReceiveRecordIsInOneList();
    TestRecordCountsAreFree();
    TestRepeatedResultIsRefused();
    TestResultOfAnotherFrameIsRefused();
    TestResultWithoutASubmittedFrameIsRefused();
    TestCompletionSendsTheNextFrame();
    TestResultsArriveAfterStopAndFault();
    TestRecordWithoutGenerationsIsRetired();
    TestDroppedBufferKeepsTheStack();
    TestLateFrameOfOldInstanceIsRefused();
    TestStoppedBridgeRefusesFrames();
    TestPortEntryOutlivesItsBuffers();
    TestReportsAreSeenWithoutAWake();
    TestRetirementAfterRecovery();
    TestBridgeFinishesPortReleases();
    TestPhysicalRemovalReclaimsInterfaces();
    TestRemovalBeforeRediscovery();
    TestRoomForReceivedFrames();
    TestRoomFollowsTheList();
    TestAdapterSource();
    TestFrameIsWrittenIntoTheSlot();
    TestFrameLimit();
    TestFrameAbortAndFailedCommit();
    TestFrameBeginRefusals();
    TestFrameLeftOpenIsAborted();
    TestAdapterShortOfTransmitSlots();
    TestDataPlacePerSender();
    TestDataPlaceAfterUnsentFrame();
    TestDataPlaceAfterResult();
    TestBridgeRefusesBlockFrame();
    TestLifecycle();
    TestReceiveAndRelease();
    TestAdmissionLimitsAndLifetime();
    TestStaleInterfaceDropsAreReturned();
    TestReleaseFailures();
    TestFreshReturnsPassFailedOnes();
    TestCommands();
    TestInstanceIdentity();
    TestReplacedDriverRefusesTheOldBinding();
    TestOutputThroughCore();
    TestOutputInShutdown();
    TestAddressCommands();
    TestBusyAdapterOnlyRefusesItsOwnFrames();
    TestTransmitAdmissionLimits();
    TestControlFrameWhileDataIsExhausted();
    TestLatencyIsMeasured();
    TestModuleInterface();
    TestModulesTakePartInShutdown();
    TestModulesTakeTurnsWithTheirWork();
    TestBindingsAreReused();
    TestDestroyRefusesLiveInternalPackets();
    TestTransmit();
    TestTransmitRejections();
    TestTransmitBusyAndSaturation();
    TestTransmitFailurePaths();
    TestShutdown();
    TestStopDoesNotHideFault();
    TestDoubleImportIsRefused();
    TestDoubleDropIsRefused();
    TestDropAfterImportIsRefused();
    TestImportAfterDropIsRefused();
    TestRecordThatWasNotTakenIsRefused();
    TestCoreCreateRefusesBadConfigurations();
    TestBridgeCreateRefusesBadConfigurations();
    printf("bridge_test: ok\n");
    return 0;
}
