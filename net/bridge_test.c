/**
 * Host tests for the adapter bridge and the stack worker. The adapter registry
 * is replaced by a model that records every call. Every accepted buffer must be
 * released exactly once and every accepted transmit must report one result.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "packet/packet-private.h"
#include "core/core.h"
#include "core_access.h"
#include "operations/operation.h"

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
    uint8_t  LastFrame[2048];
    NetBridge_t* HookBridge;
    bool     ResultBeforeSubmitReturns;
    // Submit reports a result for the frame and then fails with SubmitStatus,
    // which breaks the contract of the registry.
    bool     ResultBeforeFailedSubmit;
    oserr_t  WakeStatus;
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
    if (fake->ResultBeforeFailedSubmit) {
        NetTestOnTransmitted(fake->HookBridge, device, port, instance, cookie, OS_EOK);
        return fake->SubmitStatus;
    }
    if (fake->ResultBeforeSubmitReturns && fake->SubmitStatus == OS_EOK) {
        // The adapter can report the result before the submitting thread resumes.
        NetTestOnTransmitted(fake->HookBridge, device, port, instance, cookie, OS_EOK);
    }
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
    return fake->WakeStatus;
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

// Builds the frame of an output request: an Ethernet header and the payload.
static oserr_t
FakeOutputBuild(void* context, uint64_t now, NetPacketContext_t* packets, const NetOutputFrameInput_t* input,
                NetPacketRef_t* frameOut, uint32_t* linkHeaderSizeOut)
{
    uint8_t  header[14] = { 0 };
    uint32_t length;

    header[12] = 0x08;
    CHECK_OK(NetPacketGetLength(packets, &input->Payload, &length));
    CHECK_OK(NetPacketCreateWithClass(packets, input->Class, 0, frameOut));
    CHECK_OK(NetPacketAppendCopy(packets, frameOut, header, sizeof(header)));
    CHECK_OK(NetPacketAppendRange(packets, frameOut, &input->Payload, 0, length));
    CHECK_OK(NetPacketSeal(packets, frameOut));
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
    config->MaxInterfaces = 4;
    config->MaxRoutes = 4;
    config->MaxAddresses = 4;
    config->Output = (NetOutputConfig_t) {
        .MaxRequests = 4, .MaxBytes = 4096, .MaxReselections = 2, .WaitNanoseconds = 1000000, .RetryNanoseconds = 1000,
        .ControlRequests = g_controlPackets != 0 ? 1 : 0,
        .ControlBytes = g_controlPackets != 0 ? 256 : 0
    };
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
    fake->HookBridge = NetCoreGetBridge(core);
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

// Queues a frame for the adapter that is attached to the interface now.
static oserr_t
Enqueue(
    NetCore_t*               core,
    NetPacketContext_t*      packets,
    NetPacketRef_t*          frame,
    const NetInterfaceRef_t* interfaceRef,
    enum NetPacketClass          packetClass,
    uint64_t                 cookie)
{
    NetBindingRef_t binding;
    CHECK_OK(NetInterfaceTableGetBinding(NetCoreGetInterfaces(core), interfaceRef, &binding));
    return NetCoreEnqueueLinkFrame(core, frame, &binding, packetClass, cookie);
}

static uint8_t g_frames[64][128];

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
    NetPacketRef_t header = NET_PACKET_REF_INVALID;
    NetPacketRef_t payload = NET_PACKET_REF_INVALID;
    NetPacketRef_t frame = NET_PACKET_REF_INVALID;
    uint8_t        bytes[2048];
    uint32_t       i;

    for (i = 0; i < length; i++) {
        bytes[i] = (uint8_t)(i * 5 + 1);
    }
    // The frame is a private header and a shared payload, so the copy to the
    // adapter slot crosses a slice boundary.
    CHECK_OK(NetPacketCreate(packets, 0, &payload));
    CHECK_OK(NetPacketAppendCopy(packets, &payload, bytes + 14, length - 14));
    CHECK_OK(NetPacketSeal(packets, &payload));
    CHECK_OK(NetPacketCreate(packets, 0, &header));
    CHECK_OK(NetPacketAppendCopy(packets, &header, bytes, 14));
    CHECK_OK(NetPacketAppendRange(packets, &header, &payload, 0, length - 14));
    CHECK_OK(NetPacketSeal(packets, &header));
    frame = header;
    CHECK_OK(NetPacketRelease(packets, &payload));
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
    Publish(core, 5, NET_ADAPTER_STOPPING, 1500, false);
    Publish(core, 5, NET_ADAPTER_STOPPED, 1500, false);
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
    Publish(core, 1, NET_ADAPTER_STOPPED, 1500, true);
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

static void
TestWakeFailure(void)
{
    Fake_t           fake;
    NetCore_t*       core = NewCore(&fake, 4, 4, 4);
    NetBridgeStats_t stats;

    BringUp(core, 1);
    fake.WakeStatus = OS_EUNKNOWN;
    CHECK(Offer(&fake, 0, 64));

    // The frame is published even though the wake-up failed. The worker finds
    // it on its next pass, and the failure is counted.
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.WakeFailures >= 1);
    Settle(core);
    CHECK(fake.Released == 1);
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

// An adapter that has no free slot only delays its own interface. The others
// keep sending, and each interface keeps the order of its frames.
static void
TestBusyInterfaceDoesNotBlockOthers(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 8, 4);
    NetPacketContext_t* packets;
    NetAdapterStatus_t  running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    struct ctt_netadapter_link up = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
    NetInterfaceRef_t   first;
    NetInterfaceRef_t   second;
    NetPacketRef_t      frame;
    uint32_t            i;

    BringUp(core, 1);
    NetTestOnState(NetCoreGetBridge(core), 2, 0, 2, &running);
    NetTestOnLink(NetCoreGetBridge(core), 2, 0, 2, &up);
    Settle(core);
    CHECK_OK(NetCoreSetAdminState(core, 2, 0, 2, true));
    packets = NetCoreGetPackets(core);
    first = FindInterface(core, 1);
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), 2, 0, &second));

    // Two frames wait for the busy adapter of the second device, and the frame
    // queued behind them is for the healthy first device.
    fake.BusyDevice = 2;
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &second, NET_PACKET_CLASS_DATA, 21));
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &second, NET_PACKET_CLASS_DATA, 22));
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_DATA, 11));
    Settle(core);
    CHECK(fake.Submitted == 1 && fake.SubmittedDevices[0] == DEVICE);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.SubmittedCookies[0], OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 11);

    // The busy adapter is asked once per retry time, however often the worker runs.
    CHECK(fake.AcquireCalls == 2);
    for (i = 0; i < 20; i++) {
        Settle(core);
    }
    CHECK(fake.AcquireCalls == 2);
    CHECK(NetCoreGetNextDeadline(core) == fake.Now + 1000);
    for (i = 0; i < 5; i++) {
        fake.Now += 1000;
        Settle(core);
    }
    CHECK(fake.AcquireCalls == 7 && fake.Submitted == 1);

    // When it frees up, its frames go out in the order they were queued.
    fake.BusyDevice = 0;
    fake.Now += 1000;
    Settle(core);
    CHECK(fake.Submitted == 3);
    NetTestOnTransmitted(NetCoreGetBridge(core), 2, 0, 2, fake.SubmittedCookies[1], OS_EOK);
    NetTestOnTransmitted(NetCoreGetBridge(core), 2, 0, 2, fake.SubmittedCookies[2], OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 3 && fake.CompletedCookies[1] == 21 && fake.CompletedCookies[2] == 22);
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

    g_txPerInterface = 2;
    g_txControlReserve = 2;
    core = NewCore(&fake, 4, 8, 4);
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

    // The first interface never gets a slot. It can hold two data frames and two
    // control frames, and nothing more.
    fake.BusyDevice = DEVICE;
    for (i = 0; i < 2; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_DATA, i));
    }
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_DATA, 9));
    CHECK_OK(NetPacketRelease(packets, &frame));
    for (i = 0; i < 2; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 10 + i));
    }
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 9));
    CHECK_OK(NetPacketRelease(packets, &frame));

    // The second interface still admits its frames, and they are sent.
    for (i = 0; i < 2; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(Enqueue(core, packets, &frame, &second, NET_PACKET_CLASS_DATA, 20 + i));
    }
    Settle(core);
    CHECK(fake.Submitted == 2 && fake.SubmittedDevices[0] == 2 && fake.SubmittedDevices[1] == 2);
    NetTestOnTransmitted(NetCoreGetBridge(core), 2, 0, 2, fake.SubmittedCookies[0], OS_EOK);
    NetTestOnTransmitted(NetCoreGetBridge(core), 2, 0, 2, fake.SubmittedCookies[1], OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 2);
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
    fake.BusyDevice = DEVICE;
    for (i = 0; i < 6; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_DATA, i));
    }
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_DATA, 9));
    CHECK_OK(Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 30));
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 31));
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, Enqueue(core, packets, &frame, &first, NET_PACKET_CLASS_CONTROL, 32));
    CHECK_OK(NetPacketRelease(packets, &frame));
    CHECK_STATUS(OS_EINVALPARAMS, Enqueue(core, packets, &frame, &first, (enum NetPacketClass)7, 33));
    // The queued frames are cancelled by the shutdown, and each reports once.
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
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_CONTROL, 77));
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

static uint32_t g_operationsStarted;
static uint32_t g_operationsCancelled;
static uint32_t g_operationsDelivered;
static uint32_t g_operationsReleased;

static oserr_t
OperationStart(void* context, const NetOperation_t* operation, uint32_t* transferredOut)
{
    g_operationsStarted++;
    return OS_EINPROGRESS;
}

static oserr_t
OperationCancel(void* context, const NetOperation_t* operation, uint32_t* transferredOut)
{
    g_operationsCancelled++;
    *transferredOut = 0;
    return OS_EOK;
}

static oserr_t
OperationDeliver(void* context, const NetOpCompletion_t* completion)
{
    g_operationsDelivered++;
    return OS_EOK;
}

static void
OperationReleased(void* context, uint64_t key)
{
    g_operationsReleased++;
}

// The operation engine, added as a module: operations from other threads are
// started by the worker, wake it, and take part in the shutdown. Pending
// operations are cancelled and their endpoints released before the stack is
// idle.
static void
TestOperationsRunOnWorker(void)
{
    Fake_t              fake;
    NetCore_t*          core;
    NetModuleServices_t services;
    NetOpEngine_t*      engine = NULL;
    NetOpEngine_t*      refused = NULL;
    NetOpEndpointRef_t  endpoint;
    NetOpEndpointRef_t  closed;
    NetOpRequest_t      request = { .Type = NET_OP_RECEIVE, .RequestId = 1 };
    NetOpRef_t          ref;
    NetOpRef_t          second;
    enum NetOpState     state;
    NetOpConfig_t       config = {
        .MaxOperations = 4, .MaxEndpoints = 2, .MaxClients = 2,
        .Hooks = { .Deliver = OperationDeliver, .Released = OperationReleased }
    };

    request.Data.Receive.Length = 100;
    core = NewCore(&fake, 4, 8, 4);
    NetCoreGetServices(core, &services);
    CHECK_STATUS(OS_EINVALPARAMS, NetOpAdd(&services, NULL, &engine));
    CHECK_OK(NetOpAdd(&services, &config, &engine));
    g_operationsStarted = g_operationsCancelled = g_operationsDelivered = g_operationsReleased = 0;
    BringUp(core, 1);

    CHECK(engine != NULL);
    CHECK_OK(NetOpSetHandlers(engine, NET_OP_RECEIVE, OperationStart, OperationCancel));
    CHECK_OK(NetOpEndpointOpen(engine, 1, 50, &endpoint));
    CHECK_OK(NetOpEndpointOpen(engine, 1, 51, &closed));

    // Submitting is dispatched by the worker, and wakes it.
    fake.Wakes = 0;
    CHECK_OK(NetOpSubmit(engine, &endpoint, &request, &ref));
    CHECK(fake.Wakes != 0);
    CHECK(g_operationsStarted == 0);
    Settle(core);
    CHECK(g_operationsStarted == 1);
    CHECK_OK(NetOpGetState(engine, &ref, &state));
    CHECK(state == NET_OP_PENDING);

    // Closing needs no queue, and releases the endpoint on the worker.
    CHECK_OK(NetOpEndpointClose(engine, &closed));
    Settle(core);
    CHECK(g_operationsReleased == 1);

    // Shutdown ends what is pending, and the stack is idle only after that. The
    // queued operation never starts, and the pending one runs its cancel.
    request.RequestId = 2;
    CHECK_OK(NetOpSubmit(engine, &endpoint, &request, &second));
    CHECK(NetCoreShutdown(core) == OS_EOK);
    CHECK(g_operationsStarted == 1 && g_operationsCancelled == 1);
    CHECK(g_operationsReleased == 2 && g_operationsDelivered == 0);
    CHECK_STATUS(OS_ENOTCONNECTED, NetOpEndpointOpen(engine, 1, 52, &closed));

    // A stack that is shutting down refuses a second engine. NetOpAdd frees
    // it again, which the leak check of the sanitizer confirms.
    CHECK_STATUS(OS_ENOTCONNECTED, NetOpAdd(&services, &config, &refused));
    CHECK(refused == NULL);

    // The stack frees the engine it holds.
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
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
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

    // The registry replaces the driver before a queued frame runs, and before the
    // worker has seen the change. The interface of instance 1 is still in the
    // table, but the registry refuses the acquire for it, so the frame cannot
    // reach the new driver.
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 2));
    fake.InstanceId = 2;
    Settle(core);
    CHECK(fake.Submitted == 1 && fake.Completions == 2 && fake.CompletedStatus[1] == OS_ENOENT);
    CHECK(packets->Stats.PacketsInUse == 0 && !fake.SlotHeld);
    CheckIdle(core);
}

// A frame is prepared for the adapter that is attached when it is queued. When
// the driver is replaced before it runs, it never reaches the new adapter. The
// interface keeps its state, so a frame for the new binding goes through.
static void
TestReplacedDriverDoesNotSendQueuedFrames(void)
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

    frame = MakeFrame(packets, 100);
    CHECK_OK(NetCoreEnqueueLinkFrame(core, &frame, &old, NET_PACKET_CLASS_DATA, 1));
    acquires = fake.AcquireCalls;
    Publish(core, 2, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    CHECK(fake.Submitted == 0 && fake.AcquireCalls == acquires);
    CHECK(fake.Completions == 1 && fake.CompletedStatus[0] == OS_ENOENT);
    CHECK(packets->Stats.PacketsInUse == 0 && !fake.SlotHeld);

    // The administrative state stayed, and the new binding is not the old one.
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(core), &interfaceRef, &entry));
    CHECK(entry.AdminUp && NetInterfaceIsUsable(&entry) && entry.Binding.InstanceId == 2);
    replacement = FindBinding(core, 2);
    CHECK(replacement.Interface.Generation == old.Interface.Generation);
    CHECK(replacement.Generation != old.Generation);

    // A frame that still names the old binding is refused when it runs, and a
    // frame for the new binding is sent.
    frame = MakeFrame(packets, 100);
    CHECK_OK(NetCoreEnqueueLinkFrame(core, &frame, &old, NET_PACKET_CLASS_DATA, 2));
    Settle(core);
    CHECK(fake.Submitted == 0 && fake.Completions == 2 && fake.CompletedStatus[1] == OS_ENOENT);
    frame = MakeFrame(packets, 100);
    CHECK_OK(NetCoreEnqueueLinkFrame(core, &frame, &replacement, NET_PACKET_CLASS_DATA, 3));
    Settle(core);
    CHECK(fake.Submitted == 1);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, 2, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(fake.Completions == 3 && fake.CompletedStatus[2] == OS_EOK);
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

static NetPacketRef_t
MakeDatagram(
    NetPacketContext_t* packets,
    uint32_t            length)
{
    NetPacketRef_t packet = NET_PACKET_REF_INVALID;
    uint8_t        bytes[256] = { 0 };

    CHECK_OK(NetPacketCreate(packets, 0, &packet));
    CHECK_OK(NetPacketAppendCopy(packets, &packet, bytes, length));
    CHECK_OK(NetPacketSeal(packets, &packet));
    return packet;
}

// An output request goes through the stack to the bridge. When the driver is
// replaced before the frame reaches it, the bridge refuses the old frame, and
// the output engine builds the datagram again for the new binding. The bridge
// never sees the request, and the addresses and routes of the interface are
// what they were.
static void
TestOutputThroughCore(void)
{
    Fake_t                fake;
    NetCore_t*            core = NewCore(&fake, 4, 4, 4);
    NetPacketContext_t*   packets;
    NetInterfaceRef_t     interfaceRef;
    NetInterfaceAddress_t address;
    NetAddressRef_t       addressRef;
    NetRoute_t            route = { .Destination = { .Family = NET_FAMILY_IPV4 } };
    NetOutputRequest_t    request = {
        .Target = { .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 77 } } },
        .Protocol = 17, .Completion = OutputDone
    };
    NetPacketRef_t        payload;
    NetOutputStats_t      stats;

    g_outputDone = 0;
    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);
    address = (NetInterfaceAddress_t) {
        .Address = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 2 } }, .PrefixLength = 24,
        .Interface = interfaceRef, .State = NET_ADDRESS_PREFERRED,
        .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(core), &address, &addressRef));
    route.Interface = interfaceRef;
    route.Metric = 1;
    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(core), &route));

    // The request is sent, and its result is the end of the request. It does not
    // reach the function for the results of other senders.
    request.Cookie = 1;
    payload = MakeDatagram(packets, 100);
    CHECK_OK(NetOutputSubmit(NetCoreGetOutput(core), &request, &payload, fake.Now, NULL));
    Settle(core);
    CHECK(fake.Submitted == 1 && fake.LastLength == 114 && g_outputDone == 0);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(g_outputDone == 1 && g_outputCookie[0] == 1 && g_outputStatus[0] == OS_EOK && fake.Completions == 0);

    // The driver is replaced before the next frame runs.
    request.Cookie = 2;
    payload = MakeDatagram(packets, 100);
    CHECK_OK(NetOutputSubmit(NetCoreGetOutput(core), &request, &payload, fake.Now, NULL));
    Publish(core, 2, NET_ADAPTER_RUNNING, 1500, true);
    Settle(core);
    CHECK(fake.Submitted == 2 && fake.Completions == 0 && g_outputDone == 1);
    NetOutputGetStats(NetCoreGetOutput(core), &stats);
    CHECK(stats.CommitsVoided == 1 && stats.Reselections == 1 && stats.Committed == 3);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, 2, fake.LastCookie, OS_EOK);
    Settle(core);
    CHECK(g_outputDone == 2 && g_outputCookie[1] == 2 && g_outputStatus[1] == OS_EOK);

    // The addresses go with the interface, and not before.
    CHECK_OK(NetAddressTableGet(NetCoreGetAddresses(core), &addressRef, &(NetAddressEntry_t) { 0 }));
    Publish(core, 2, NET_ADAPTER_CLOSING, 1500, false);
    Settle(core);
    CHECK_OK(NetAddressTableGet(NetCoreGetAddresses(core), &addressRef, &(NetAddressEntry_t) { 0 }));
    {
        // Without an adapter the route is no longer usable, and a request is refused.
        payload = MakeDatagram(packets, 10);
        CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSubmit(NetCoreGetOutput(core), &request, &payload, fake.Now, NULL));
        CHECK_OK(NetPacketRelease(packets, &payload));
    }
    CHECK_OK(SubmitRemove(core, DEVICE, PORT));
    CHECK_STATUS(OS_ENOENT, NetAddressTableGet(NetCoreGetAddresses(core), &addressRef, &(NetAddressEntry_t) { 0 }));
    CheckIdle(core);
}

// Addresses are changed through commands, like routes.
static void
TestOutputControlReserve(void)
{
    Fake_t                fake;
    NetCore_t*            core;
    NetPacketContext_t*   packets;
    NetInterfaceRef_t     interfaceRef;
    NetInterfaceAddress_t address;
    NetAddressRef_t       addressRef;
    NetRoute_t            route = { .Destination = { .Family = NET_FAMILY_IPV4 } };
    NetOutputRequest_t    request = {
        .Target = { .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 77 } } },
        .Protocol = 17, .Completion = OutputDone
    };
    NetPacketRef_t        payload;
    NetOutputStats_t      stats;
    uint8_t               bytes[100] = { 0 };
    uint32_t              i;
    const uint64_t        expected[4] = { 77, 1, 2, 3 };

    g_controlPackets = 8;
    g_controlBlocks = 8;
    g_txPerInterface = 3;
    g_txControlReserve = 2;
    core = NewCore(&fake, 4, 8, 4);
    g_controlPackets = 0;
    g_controlBlocks = 0;
    g_txPerInterface = 0;
    g_txControlReserve = 0;
    g_outputDone = 0;
    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);
    address = (NetInterfaceAddress_t) {
        .Address = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 2 } }, .PrefixLength = 24,
        .Interface = interfaceRef, .State = NET_ADDRESS_PREFERRED,
        .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(core), &address, &addressRef));
    route.Interface = interfaceRef;
    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(core), &route));

    // Data fills both the output request quota and the bridge's data quota
    // before any queued frame runs.
    for (i = 0; i < 3; i++) {
        request.Cookie = i + 1;
        payload = MakeDatagram(packets, sizeof(bytes));
        CHECK_OK(NetOutputSubmit(NetCoreGetOutput(core), &request, &payload, fake.Now, NULL));
    }
    payload = MakeDatagram(packets, sizeof(bytes));
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(NetCoreGetOutput(core), &request, &payload, fake.Now, NULL));
    CHECK_OK(NetPacketRelease(packets, &payload));

    request.Cookie = 77;
    payload = NET_PACKET_REF_INVALID;
    CHECK_OK(NetPacketCreateWithClass(packets, NET_PACKET_CLASS_CONTROL, 0, &payload));
    CHECK_OK(NetPacketAppendCopy(packets, &payload, bytes, sizeof(bytes)));
    CHECK_OK(NetPacketSeal(packets, &payload));
    CHECK_OK(NetOutputSubmit(NetCoreGetOutput(core), &request, &payload, fake.Now, NULL));
    NetOutputGetStats(NetCoreGetOutput(core), &stats);
    CHECK(stats.Committed == 4 && stats.ControlLiveRequests == 1);
    Settle(core);
    CHECK(fake.Submitted == 4 && g_outputDone == 0);

    // The real output-to-bridge hook preserves the control class. Fair service
    // sends that request before the three queued data requests.
    for (i = 0; i < 4; i++) {
        NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, 1, fake.SubmittedCookies[i], OS_EOK);
        Settle(core);
        CHECK(g_outputDone == i + 1 && g_outputCookie[i] == expected[i]);
        CHECK(g_outputStatus[i] == OS_EOK);
    }
    NetOutputGetStats(NetCoreGetOutput(core), &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0);
    CHECK(stats.ControlLiveRequests == 0 && stats.ControlLiveBytes == 0);
    CHECK(fake.Completions == 0);
    CheckIdle(core);
}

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
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 0x1111));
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
        CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 0x2222));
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
    NetCore_t*          core = NewCore(&fake, 4, 2, 4);
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetBindingRef_t     binding;
    NetPacketRef_t      frame;
    NetPacketRef_t      empty = NET_PACKET_REF_INVALID;

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // Every transmit names where its result goes. A frame without a
    // completion, or with one that has no function, stays with the caller.
    binding = FindBinding(core, 1);
    frame = MakeFrame(packets, 64);
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxEnqueue(NetCoreGetBridge(core), &frame, &binding,
                                                     NET_PACKET_CLASS_DATA, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeTxEnqueue(NetCoreGetBridge(core), &frame, &binding,
                                                     NET_PACKET_CLASS_DATA,
                                                     &(NetBridgeTxCompletion_t) { .Cookie = 1 }));
    CHECK(NetPacketRefIsValid(&frame));
    CHECK_OK(NetPacketRelease(packets, &frame));

    // Bad packets stay with the caller.
    CHECK_STATUS(OS_EINVALPARAMS, Enqueue(core, packets, &empty, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    // A builder is refused while it is still with the caller.
    CHECK_OK(NetPacketCreate(packets, 0, &empty));
    CHECK_OK(NetPacketAppendCopy(packets, &empty, "abcd", 4));
    CHECK_STATUS(OS_EINVALPARAMS, Enqueue(core, packets, &empty, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    CHECK(NetPacketRefIsValid(&empty));
    CHECK_OK(NetPacketRelease(packets, &empty));
    CHECK_OK(NetPacketCreate(packets, 0, &empty));
    CHECK_OK(NetPacketSeal(packets, &empty));
    CHECK_STATUS(OS_EINVALPARAMS, Enqueue(core, packets, &empty, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    CHECK(NetPacketRefIsValid(&empty));
    CHECK_OK(NetPacketRelease(packets, &empty));

    // Larger than the MTU plus the Ethernet header.
    frame = MakeFrame(packets, 1515);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 10));
    Settle(core);
    CHECK(fake.AcquireCalls == 0 && fake.Completions == 1 && fake.CompletedStatus[0] == OS_EBUFFER);
    frame = MakeFrame(packets, 1514);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 11));
    Settle(core);
    CHECK(fake.Submitted == 1);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, fake.LastCookie, OS_EOK);
    Settle(core);

    // A slot that is too small for the frame is given back.
    fake.SlotCapacity = 50;
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 12));
    Settle(core);
    CHECK(fake.Completions == 3 && fake.CompletedStatus[2] == OS_EBUFFER && !fake.SlotHeld);
    fake.SlotCapacity = sizeof(fake.Slot);

    // Link down, and an interface that is gone.
    Publish(core, 1, NET_ADAPTER_RUNNING, 1500, false);
    {
        struct ctt_netadapter_link down = { .status = CTT_NETADAPTER_LINK_STATUS_DOWN };
        NetTestOnLink(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, &down);
    }
    Settle(core);
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 13));
    Settle(core);
    CHECK(fake.CompletedStatus[3] == OS_ENOTCONNECTED);
    Publish(core, 1, NET_ADAPTER_CLOSED, 1500, false);
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 14));
    Settle(core);
    CHECK(fake.CompletedStatus[4] == OS_ENOENT && fake.Completions == 5);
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

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // No slot is free. The frame stays queued, other work still runs, and the
    // adapter is not asked again before the retry time.
    fake.AcquireBusyCount = 1;
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    Settle(core);
    CHECK(fake.AcquireCalls == 1 && fake.Submitted == 0 && fake.Completions == 0);
    CHECK(Offer(&fake, 0, 64));
    Settle(core);
    CHECK(fake.Released == 1 && fake.AcquireCalls == 1);
    CHECK(NetCoreGetNextDeadline(core) == fake.Now + 1000);
    fake.Now += 1000;
    Settle(core);
    CHECK(fake.AcquireCalls == 2 && fake.Submitted == 1);
    cookies[0] = fake.LastCookie;

    // The results of every accepted frame arrive even while receive is saturated.
    for (i = 1; i < 4; i++) {
        frame = MakeFrame(packets, 100);
        CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, i + 1));
        Settle(core);
        cookies[i] = fake.LastCookie;
    }
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_EBUSY, Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 99));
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
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;
    NetBridgeStats_t    stats;

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // The adapter refuses the submit, and the cancel works. One failed result.
    fake.SubmitStatus = OS_EBUSY;
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedStatus[0] == OS_EBUSY && !fake.SlotHeld);
    CHECK(packets->Stats.PacketsInUse == 0);

    // The cancel fails as well. The record keeps the slot, stays reserved, and the
    // cancel is retried until it works. Only then is the result delivered.
    fake.SubmitStatus = OS_EBUSY;
    fake.CancelStatus = OS_EBUSY;
    fake.CancelFailures = 2;
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 2));
    Settle(core);
    CHECK(fake.Completions == 1 && fake.SlotHeld);
    fake.Now += 1000;
    Settle(core);
    CHECK(fake.Completions == 1 && fake.SlotHeld);
    fake.Now += 1000;
    Settle(core);
    CHECK(fake.Completions == 2 && fake.CompletedStatus[1] == OS_EBUSY && !fake.SlotHeld);
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.TxCancelFailures == 2);

    // A result after a failed submit cannot be trusted. We cannot tell which
    // side still uses the slot, so the bridge faults and nothing is guessed.
    // This is the third use of the first record, so its cookie has generation 3.
    fake.CancelFailures = 100;
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 3));
    Settle(core);
    CHECK(!NetBridgeIsFaulted(NetCoreGetBridge(core)) && fake.Completions == 2);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, (3ULL << 32) | 0, OS_EOK);
    CHECK(NetBridgeIsFaulted(NetCoreGetBridge(core)));
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.TxHooksUnexpected == 1);

    // A faulted bridge admits nothing new, but the record is still cleaned up.
    CHECK(!Offer(&fake, 0, 64));
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_ENOTCONNECTED, Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 4));
    CHECK_OK(NetPacketRelease(packets, &frame));
    fake.CancelFailures = 0;
    fake.Now += 1000;
    Settle(core);
    CHECK(fake.Completions == 3);

    // The shutdown stops admission. That must not hide the fault.
    CHECK_OK(NetCoreShutdown(core));
    CHECK(NetBridgeIsFaulted(NetCoreGetBridge(core)));
    CHECK_OK(NetCoreDestroy(core));
}

static void
TestResultBeforeSubmitReturns(void)
{
    Fake_t              fake;
    NetCore_t*          core = NewCore(&fake, 4, 4, 4);
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;

    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // The adapter reports the result from inside Submit. It must not be lost,
    // overwritten by the state change after Submit, or delivered twice.
    fake.ResultBeforeSubmitReturns = true;
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 7));
    Settle(core);
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 7 && fake.CompletedStatus[0] == OS_EOK);
    CHECK(packets->Stats.PacketsInUse == 0);
    CheckIdle(core);
}

static void
TestResultBeforeFailedSubmitFaults(void)
{
    Fake_t              fake;
    NetCore_t*          core;
    NetPacketContext_t* packets;
    NetInterfaceRef_t   interfaceRef;
    NetPacketRef_t      frame;

    NET_TEST_KEEP_MEMORY_BEGIN();
    core = NewCore(&fake, 4, 4, 4);
    BringUp(core, 1);
    packets = NetCoreGetPackets(core);
    interfaceRef = FindInterface(core, 1);

    // The adapter reports a result for the frame, and then Submit says it
    // failed. Nobody can tell whether the adapter still uses the slot, so the
    // bridge faults and keeps the record. The frame must not be completed with
    // either status. Without the check, the record was finished with the error
    // of Submit while its index stayed in the adapter result queue, where a
    // later use of the same record could take it as its own result.
    fake.ResultBeforeFailedSubmit = true;
    fake.SubmitStatus = OS_EUNKNOWN;
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 7));
    Settle(core);
    CHECK(NetBridgeIsFaulted(NetCoreGetBridge(core)));
    CHECK(fake.Completions == 0);
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    NET_TEST_KEEP_MEMORY_END();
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

    // One frame is with the adapter, one is queued behind a busy adapter, one
    // receive buffer is held by a handler and one is waiting in the queue.
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
    Settle(core);
    cookie = fake.LastCookie;
    fake.AcquireBusyCount = 100;
    frame = MakeFrame(packets, 100);
    CHECK_OK(Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 2));
    Settle(core);
    fake.Keep = true;
    CHECK(Offer(&fake, 0, 64));
    Settle(core);
    fake.Keep = false;
    CHECK(Offer(&fake, 1, 64));

    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));

    // Admission is stopped, and the queued frame was cancelled right away.
    CHECK(!Offer(&fake, 2, 64));
    CHECK(fake.Completions == 1 && fake.CompletedCookies[0] == 2 && fake.CompletedStatus[0] == OS_ECANCELLED);
    frame = MakeFrame(packets, 100);
    CHECK_STATUS(OS_ENOTCONNECTED, Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 3));
    CHECK_OK(NetPacketRelease(packets, &frame));

    // The receive buffer of the queue was returned, the held one is not yet.
    CHECK(!fake.InFlight[1] && fake.InFlight[0]);
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK_OK(NetPacketRelease(packets, &fake.Kept[0]));
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    CHECK(!fake.InFlight[0]);

    // The frame the adapter has runs to its own result. Nothing is forced.
    CHECK(fake.Completions == 1);
    NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, fake.InstanceId, cookie, OS_EOK);
    CHECK_OK(NetCoreShutdown(core));
    CHECK(fake.Completions == 2 && fake.CompletedCookies[1] == 1);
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
    CHECK_STATUS(OS_ENOTCONNECTED, Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));

    // The bridge has four receive records, so a drop of record 4 names none.
    // That faults the bridge, which was stopped before.
    NetBridgeRxDrop(bridge, &unknown);
    CHECK(NetBridgeIsFaulted(bridge));

    // Another stop leaves the fault in place, and new work is still refused.
    NetBridgeStopAdmission(bridge);
    CHECK(NetBridgeIsFaulted(bridge));
    CHECK(!Offer(&fake, 0, 64));
    CHECK_STATUS(OS_ENOTCONNECTED, Enqueue(core, packets, &frame, &interfaceRef, NET_PACKET_CLASS_DATA, 1));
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
// record that still waits in the ready queue is refused, and the worker then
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

    // The record is still in the ready queue and is handled once from there.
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
    bad[8].Bridge.RxRecords = 3;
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
    NetBridgeConfig_t    bad[14];
    NetBridge_t*         bridge = NULL;
    uint32_t             i;

    // The stack fills in the wake function of its own bridge. A bridge that
    // is created directly gets it in its configuration.
    FillCoreConfig(&fake, 4, 4, 4, &coreConfig);
    good = (NetBridgeConfig_t) {
        .RxRecords = coreConfig.Bridge.RxRecords,
        .TxRecords = coreConfig.Bridge.TxRecords,
        .TxPerInterface = 3,
        .TxControlReserve = 1,
        .MaxPorts = coreConfig.Bridge.MaxPorts,
        .RetryNanoseconds = coreConfig.Bridge.RetryNanoseconds,
        .Backend = coreConfig.Bridge.Backend,
        .Wake = FakeWake,
        .WakeContext = &fake
    };

    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(NULL, packets, interfaces, &bridge));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(&good, NULL, interfaces, &bridge));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(&good, packets, NULL, &bridge));
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(&good, packets, interfaces, NULL));

    for (i = 0; i < 14; i++) {
        bad[i] = good;
    }
    // Record pools that are not a power of two.
    bad[0].RxRecords = 0;
    bad[1].RxRecords = 3;
    bad[2].TxRecords = 0;
    bad[3].TxRecords = 6;
    // No port, and more ports than the bridge has entries.
    bad[4].MaxPorts = 0;
    bad[5].MaxPorts = NET_BRIDGE_MAX_PORTS + 1;
    // A reserve that leaves no record for data frames.
    bad[6].TxControlReserve = 4;
    // No share for an interface, and one that does not fit beside the reserve.
    bad[7].TxPerInterface = 0;
    bad[8].TxPerInterface = 4;
    bad[9].Backend.RxRelease = NULL;
    bad[10].Backend.TxAcquire = NULL;
    bad[11].Backend.TxSubmit = NULL;
    bad[12].Backend.TxCancel = NULL;
    // The largest share that fits is accepted without the reserve, and refused
    // with it.
    bad[13].TxControlReserve = 2;
    for (i = 0; i < 14; i++) {
        CHECK_STATUS(OS_EINVALPARAMS, NetBridgeCreate(&bad[i], packets, interfaces, &bridge));
        CHECK(bridge == NULL);
    }

    // The configuration that the bad ones were made from is accepted, and so
    // is one without a wake function, which may be missing.
    CHECK_OK(NetBridgeCreate(&good, packets, interfaces, &bridge));
    CHECK_OK(NetBridgeDestroy(bridge));
    good.Wake = NULL;
    CHECK_OK(NetBridgeCreate(&good, packets, interfaces, &bridge));
    CHECK_OK(NetBridgeDestroy(bridge));
    CheckIdle(core);
}

// A release must refer to the terminal revision the worker processed.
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

    // A request that cannot name a terminal revision of a port entry is
    // refused before the entry is looked at.
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeReleasePort(bridge, NULL));
    bad = old;
    bad.PortIndex = 4;
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeReleasePort(bridge, &bad));
    bad = old;
    bad.Revision = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeReleasePort(bridge, &bad));
    bad = old;
    bad.State = NET_ADAPTER_RUNNING;
    CHECK_STATUS(OS_EINVALPARAMS, NetBridgeReleasePort(bridge, &bad));

    NetTestOnState(bridge, 1, 0, 1, &running);
    CHECK_STATUS(OS_ENOENT, NetBridgeReleasePort(bridge, &old));
    NetTestOnState(bridge, 2, 3, 2, &running);
    CHECK_OK(NetBridgeLifecycleNext(bridge, &next));
    CHECK(next.Device == 1 && next.Port == 0 && next.InstanceId == 1);
    CHECK(next.State == NET_ADAPTER_RUNNING && next.Revision != old.Revision);
    CHECK_OK(NetBridgeLifecycleNext(bridge, &next));
    CHECK(next.Device == 2 && next.Port == 3 && next.InstanceId == 2);
    CHECK(next.PortIndex != old.PortIndex);
    CheckIdle(core);
}

// The bridge keeps a release that cannot go ahead yet and finishes it itself.
// The release waits while the interface of the device and port exists, a
// stale event never takes its place, and it is dropped when the worker reads
// a newer revision. The bridge has one port entry, so a second device only
// fits after the entry of the first was given back.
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
    CHECK(terminal.Revision != old.Revision);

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

    // Instance 2 recovers while its release waits. Reading the newer revision
    // drops the release, so the entry stays in use after the interface is gone.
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

static void
TestControlAndDataBothProgress(void)
{
    Fake_t fake;
    NetCore_t* core;
    NetPacketContext_t* packets;
    NetBindingRef_t binding;
    NetPacketRef_t frame;
    NetSchedulerSource_t egress;
    NetSchedulerSource_t results;
    const uint64_t expected[] = { 100, 1, 101, 2, 3 };
    uint32_t i;

    g_txPerInterface = 3;
    g_txControlReserve = 2;
    core = NewCore(&fake, 4, 8, 4);
    g_txPerInterface = g_txControlReserve = 0;
    packets = NetCoreGetPackets(core);
    NetBridgeGetEgressSource(NetCoreGetBridge(core), &egress);
    NetBridgeGetTxResultSource(NetCoreGetBridge(core), &results);
    BringUp(core, 1);
    CHECK_OK(NetInterfaceTableFindBinding(NetCoreGetInterfaces(core), DEVICE, PORT, 1, &binding));
    for (i = 0; i < 5; i++) {
        frame = MakeFrame(packets, 64);
        CHECK_OK(NetCoreEnqueueLinkFrame(core, &frame, &binding,
                                         i < 3 ? NET_PACKET_CLASS_DATA : NET_PACKET_CLASS_CONTROL,
                                         i < 3 ? i + 1 : i + 97));
    }
    for (i = 0; i < 5; i++) {
        NetTestRunOne(&egress, fake.Now);
        NetTestOnTransmitted(NetCoreGetBridge(core), DEVICE, PORT, 1, fake.LastCookie, OS_EOK);
        NetTestRunOne(&results, fake.Now);
        CHECK(fake.CompletedCookies[i] == expected[i]);
    }
    CheckIdle(core);
}

int
main(void)
{
    TestRetirementAfterRecovery();
    TestBridgeFinishesPortReleases();
    TestPhysicalRemovalReclaimsInterfaces();
    TestRemovalBeforeRediscovery();
    TestControlAndDataBothProgress();
    TestLifecycle();
    TestReceiveAndRelease();
    TestAdmissionLimitsAndLifetime();
    TestStaleInterfaceDropsAreReturned();
    TestReleaseFailures();
    TestFreshReturnsPassFailedOnes();
    TestWakeFailure();
    TestCommands();
    TestInstanceIdentity();
    TestReplacedDriverDoesNotSendQueuedFrames();
    TestOutputThroughCore();
    TestOutputControlReserve();
    TestAddressCommands();
    TestBusyInterfaceDoesNotBlockOthers();
    TestTransmitAdmissionLimits();
    TestControlFrameWhileDataIsExhausted();
    TestOperationsRunOnWorker();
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
    TestResultBeforeSubmitReturns();
    TestResultBeforeFailedSubmitFaults();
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
