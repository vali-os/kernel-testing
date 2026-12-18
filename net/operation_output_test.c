/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Exercises cancellation from the socket operation engine through IP output
 * and the adapter bridge. The driver result is delivered by the test.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core/core.h"
#include "core_access.h"
#include "api/operations/operation.h"

#define DEVICE          1
#define PORT            0
#define INSTANCE        1
#define PAYLOAD_LENGTH  32
#define HEADER_LENGTH   34

typedef struct Fixture Fixture_t;

typedef struct TestEndpoint {
    Fixture_t*     Fixture;
    NetOpRef_t     Operation;
    NetOutputRef_t Output;
} TestEndpoint_t;

struct Fixture {
    NetCore_t*         Core;
    NetOpEngine_t*     Operations;
    TestEndpoint_t*    EndpointObject;
    NetOpEndpointRef_t Endpoint;
    bool               NeighborReady;
    uint32_t           ResolveCalls;
    uint32_t           Sent;
    uint64_t           TxCookie;
    uint8_t            TxBuffer[HEADER_LENGTH + PAYLOAD_LENGTH];
    uint32_t           CancelCalls;
    uint32_t           OutputCompletions;
    oserr_t            OutputStatus;
    uint32_t           Delivered;
    NetOpCompletion_t  Completion;
    uint32_t           Released;
};

static uint64_t
Clock(void* context)
{
    return 1000;
}

static oserr_t
UnexpectedReceive(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterRxPacket_t* packet)
{
    CHECK(false);
    return OS_EUNKNOWN;
}

static oserr_t
TxAcquire(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    Fixture_t* fixture = context;

    CHECK(device == DEVICE && port == PORT && instance == INSTANCE);
    packet->Data = fixture->TxBuffer;
    packet->Capacity = sizeof(fixture->TxBuffer);
    return OS_EOK;
}

static oserr_t
TxSubmit(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet,
         uint32_t length, uint64_t cookie)
{
    Fixture_t* fixture = context;

    CHECK(device == DEVICE && port == PORT && instance == INSTANCE);
    CHECK(packet->Data == fixture->TxBuffer && length == sizeof(fixture->TxBuffer));
    CHECK(fixture->Sent == 0);
    fixture->Sent++;
    fixture->TxCookie = cookie;
    memset(packet, 0, sizeof(*packet));
    return OS_EOK;
}

static oserr_t
UnexpectedCancel(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    CHECK(false);
    return OS_EUNKNOWN;
}

static void
UnexpectedLinkFrameResult(void* context, uint64_t cookie, oserr_t status)
{
    CHECK(false);
}

static oserr_t
Resolve(void* context, uint64_t now, const NetInterfaceRef_t* interfaceRef, const NetAddress_t* nextHop,
        NetNeighbor_t* neighbor)
{
    Fixture_t* fixture = context;

    fixture->ResolveCalls++;
    if (!fixture->NeighborReady) {
        return OS_EINPROGRESS;
    }
    *neighbor = (NetNeighbor_t) { .LinkAddress = { 2, 0, 0, 0, 0, 2 }, .Generation = 1 };
    return OS_EOK;
}

static oserr_t
Build(void* context, uint64_t now, const NetOutputFrameInput_t* input, NetFrame_t* frame,
      uint32_t* linkHeaderSizeOut)
{
    uint8_t header[HEADER_LENGTH] = { [12] = 0x08, [14] = 0x45 };

    // The engine appends the payload after these headers.
    CHECK(input->SegmentLength == PAYLOAD_LENGTH);
    CHECK_OK(NetFrameAppend(frame, header, sizeof(header)));
    *linkHeaderSizeOut = NET_ETHERNET_HEADER_SIZE;
    return OS_EOK;
}

static void
OutputComplete(void* context, uint64_t cookie, oserr_t status)
{
    TestEndpoint_t* endpoint = context;
    Fixture_t*      fixture = endpoint->Fixture;

    CHECK(cookie == 1 && fixture->EndpointObject == endpoint);
    CHECK(fixture->OutputCompletions == 0);
    fixture->OutputCompletions++;
    fixture->OutputStatus = status;
    CHECK_OK(NetOpComplete(fixture->Operations, &endpoint->Operation, status,
                           status == OS_EOK ? PAYLOAD_LENGTH : 0));
}

static oserr_t
OperationStart(void* context, uint64_t now, const NetOperation_t* operation, uint32_t* transferredOut)
{
    Fixture_t*         fixture = context;
    TestEndpoint_t*    endpoint = (TestEndpoint_t*)(uintptr_t)operation->EndpointKey;
    NetPacketContext_t* packets = NetCoreGetPackets(fixture->Core);
    NetPacketRef_t     payload = NET_PACKET_REF_INVALID;
    NetOutputRequest_t request = {
        .Target = { .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 2 } } },
        .Protocol = 17, .Completion = OutputComplete, .CompletionContext = endpoint, .Cookie = 1
    };
    uint8_t data[PAYLOAD_LENGTH] = { 0 };

    // The worker hands the handler the time of its pass, which is the clock
    // of the stack.
    CHECK(now == Clock(NULL));
    CHECK(endpoint == fixture->EndpointObject && operation->Request.Data.Send.Length == sizeof(data));
    endpoint->Operation = operation->Ref;
    CHECK_OK(NetPacketCreate(packets, 0, &payload));
    CHECK_OK(NetPacketAppendCopy(packets, &payload, data, sizeof(data)));
    CHECK_OK(NetPacketSeal(packets, &payload));
    CHECK_OK(NetOutputSubmit(NetCoreGetOutput(fixture->Core), &request, &payload, now, &endpoint->Output));
    CHECK(NetOutputRefIsValid(&endpoint->Output));
    CHECK(!NetPacketRefIsValid(&payload));
    return OS_EINPROGRESS;
}

static oserr_t
OperationCancel(void* context, uint64_t now, const NetOperation_t* operation, uint32_t* transferredOut)
{
    Fixture_t*      fixture = context;
    TestEndpoint_t* endpoint = (TestEndpoint_t*)(uintptr_t)operation->EndpointKey;

    CHECK(now == Clock(NULL));
    CHECK(endpoint == fixture->EndpointObject);
    fixture->CancelCalls++;
    return NetOutputCancel(NetCoreGetOutput(fixture->Core), &endpoint->Output);
}

static oserr_t
OperationDeliver(void* context, const NetOpCompletion_t* completion)
{
    Fixture_t* fixture = context;

    CHECK(fixture->Delivered == 0);
    fixture->Delivered++;
    fixture->Completion = *completion;
    return OS_EOK;
}

static void
EndpointReleased(void* context, uint64_t key)
{
    Fixture_t* fixture = context;

    CHECK(key == (uint64_t)(uintptr_t)fixture->EndpointObject);
    CHECK(fixture->OutputCompletions == 1);
    fixture->Released++;
    free(fixture->EndpointObject);
    fixture->EndpointObject = NULL;
}

static void
Drain(Fixture_t* fixture)
{
    uint32_t passes = 0;

    while (NetCoreRunPass(fixture->Core)) {
        CHECK(++passes < 100);
    }
}

static void
StartSend(Fixture_t* fixture, bool neighborReady, NetOpRef_t* operationOut)
{
    NetCoreConfig_t config = {
        .Bridge = {
            .RxRecords = 4, .TxRecords = 4, .TxPerInterface = 4, .MaxPorts = 1, .RetryNanoseconds = 100,
            .Backend = { .Context = fixture, .RxRelease = UnexpectedReceive, .TxAcquire = TxAcquire,
                         .TxSubmit = TxSubmit, .TxCancel = UnexpectedCancel }
        },
        .Output = {
            .MaxRequests = 1, .MaxBytes = PAYLOAD_LENGTH, .MaxReselections = 2,
            .WaitNanoseconds = 10000, .RetryNanoseconds = 100
        },
        // Two routes: the limited broadcast route that the stack adds with
        // the interface, and the route of the test.
        .MaxInterfaces = 1, .MaxRoutes = 2, .MaxAddresses = 1, .MaxTimers = 2, .MaxCommands = 2,
        .SourceQuota = 4, .MaxItemsPerPass = 16, .MaxPassNanoseconds = 1000,
        .Now = Clock, .LinkFrameResult = UnexpectedLinkFrameResult
    };
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };
    struct ctt_netadapter_link link = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
    NetInterfaceAddress_t address = {
        .Address = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 1 } }, .PrefixLength = 24,
        .State = NET_ADDRESS_PREFERRED, .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    NetRoute_t route = {
        .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 0 } }, .PrefixLength = 24
    };
    NetOpConfig_t operationConfig = {
        .MaxOperations = 1, .MaxEndpoints = 1, .MaxClients = 1,
        .Hooks = { .Context = fixture, .Deliver = OperationDeliver, .Released = EndpointReleased }
    };
    NetOpRequest_t operation = { .Type = NET_OP_SEND, .RequestId = 1, .Descriptors = 2,
                                 .Data.Send.Length = PAYLOAD_LENGTH };
    NetModuleServices_t services;
    NetAddressRef_t addressRef;

    fixture->NeighborReady = neighborReady;
    NetPacketConfigDefault(&config.Packets);
    CHECK_OK(NetCoreCreate(&config, &fixture->Core));
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetOpAdd(&services, &operationConfig, &fixture->Operations));
    CHECK_OK(NetOutputSetResolver(NetCoreGetOutput(fixture->Core), NET_FAMILY_IPV4, Resolve, fixture));
    CHECK_OK(NetOutputSetBuilder(NetCoreGetOutput(fixture->Core), NET_FAMILY_IPV4, Build, fixture));
    NetTestOnState(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &status);
    NetTestOnLink(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &link);
    Drain(fixture);
    CHECK_OK(NetCoreSetAdminState(fixture->Core, DEVICE, PORT, INSTANCE, true));
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, &route.Interface));
    address.Interface = route.Interface;
    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(fixture->Core), &route));
    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(fixture->Core), &address, &addressRef));

    CHECK_OK(NetOpSetHandlers(fixture->Operations, NET_OP_SEND, OperationStart, OperationCancel));
    fixture->EndpointObject = calloc(1, sizeof(TestEndpoint_t));
    CHECK(fixture->EndpointObject != NULL);
    fixture->EndpointObject->Fixture = fixture;
    CHECK_OK(NetOpEndpointOpen(fixture->Operations, 1, (uint64_t)(uintptr_t)fixture->EndpointObject, &fixture->Endpoint));
    CHECK_OK(NetOpSubmit(fixture->Operations, &fixture->Endpoint, &operation, operationOut));
    Drain(fixture);
}

static void
TestCancelBeforeNeighbor(void)
{
    Fixture_t        fixture = { 0 };
    NetOpRef_t       operation;
    NetOutputStats_t stats;

    StartSend(&fixture, false, &operation);
    NetOutputGetStats(NetCoreGetOutput(fixture.Core), &stats);
    CHECK(stats.NeighborWaits == 1 && stats.LiveRequests == 1 && fixture.Sent == 0);

    CHECK_OK(NetOpCancel(fixture.Operations, &fixture.Endpoint, 1));
    Drain(&fixture);
    CHECK(fixture.CancelCalls == 1 && fixture.OutputCompletions == 1 && fixture.OutputStatus == OS_ECANCELLED);
    CHECK(fixture.Delivered == 1 && fixture.Completion.Status == OS_ECANCELLED && fixture.Completion.Transferred == 0);
    CHECK(NetOutputIsIdle(NetCoreGetOutput(fixture.Core)));

    fixture.NeighborReady = true;
    NetOutputNeighborChanged(NetCoreGetOutput(fixture.Core), NULL);
    Drain(&fixture);
    CHECK(fixture.ResolveCalls == 1 && fixture.Sent == 0);

    CHECK_OK(NetCoreShutdown(fixture.Core));
    CHECK(fixture.Released == 1);
    CHECK_OK(NetCoreDestroy(fixture.Core));
}

static void
TestCloseWaitsForCommittedSend(void)
{
    Fixture_t        fixture = { 0 };
    NetOpRef_t       operation;
    NetOpStats_t     stats;
    enum NetOpState  state;

    StartSend(&fixture, true, &operation);
    CHECK(fixture.Sent == 1 && fixture.OutputCompletions == 0);
    CHECK_OK(NetOpEndpointClose(fixture.Operations, &fixture.Endpoint));
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(fixture.Core));
    CHECK(fixture.CancelCalls == 1 && fixture.Released == 0 && fixture.OutputCompletions == 0);
    CHECK_OK(NetOpGetState(fixture.Operations, &operation, &state));
    CHECK(state == NET_OP_PENDING);
    NetOpGetStats(fixture.Operations, &stats);
    CHECK(stats.LiveEndpoints == 1 && stats.LiveOperations == 1);
    CHECK(stats.LiveBytes == PAYLOAD_LENGTH && stats.LiveDescriptors == 2);

    NetTestOnTransmitted(NetCoreGetBridge(fixture.Core), DEVICE, PORT, INSTANCE, fixture.TxCookie, OS_EOK);
    CHECK_OK(NetCoreShutdown(fixture.Core));
    CHECK(fixture.OutputCompletions == 1 && fixture.OutputStatus == OS_EOK);
    CHECK(fixture.Released == 1 && fixture.Delivered == 0 && fixture.EndpointObject == NULL);
    NetOpGetStats(fixture.Operations, &stats);
    CHECK(stats.Cancelled == 1 && stats.DeliveryDropped == 1);
    CHECK(stats.LiveEndpoints == 0 && stats.LiveOperations == 0 && stats.LiveBytes == 0 && stats.LiveDescriptors == 0);

    // A repeated driver result must not call the released endpoint again.
    NetTestOnTransmitted(NetCoreGetBridge(fixture.Core), DEVICE, PORT, INSTANCE, fixture.TxCookie, OS_EOK);
    Drain(&fixture);
    CHECK(fixture.Sent == 1 && fixture.OutputCompletions == 1 && fixture.Released == 1);
    CHECK_OK(NetCoreDestroy(fixture.Core));
}

int
main(void)
{
    TestCancelBeforeNeighbor();
    TestCloseWaitsForCommittedSend();
    puts("operation_output_test: ok");
    return 0;
}
