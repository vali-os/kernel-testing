/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "wire/bridge/bridge-private.h"
#include <pthread.h>
#include <sched.h>

#define ITERATIONS 2000

static NetBridge_t* g_bridge;
static atomic_uint g_firstRead;
static atomic_uint g_secondPublished;
static atomic_uint g_finished;

typedef struct TestPort {
    uuid_t             Device;
    uint32_t           Port;
    uint64_t           InstanceId;
    NetAdapterStatus_t Status;
} TestPort_t;

static TestPort_t* g_publishDuringRead;

static oserr_t Release(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterRxPacket_t* packet)
{
    CHECK(false);
    return OS_EUNKNOWN;
}
static oserr_t Acquire(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    CHECK(false);
    return OS_EUNKNOWN;
}
static oserr_t Submit(void* context, uuid_t device, uint32_t port, uint64_t instance,
                      NetAdapterTxPacket_t* packet, uint32_t length, uint64_t cookie)
{
    CHECK(false);
    return OS_EUNKNOWN;
}

static void*
Publish(void* unused)
{
    uint32_t i;
    for (i = 1; i <= ITERATIONS; i++) {
        NetAdapterStatus_t status = {
            .State = NET_ADAPTER_CLOSING, .Mtu = 1500 + i,
            .Mac = { 2, 0, 0, 0, (uint8_t)(i >> 8), (uint8_t)i }
        };
        NetTestOnState(g_bridge, i, i % 4, i, &status);
        while (atomic_load(&g_firstRead) != i) {
            sched_yield();
        }
        status.State = NET_ADAPTER_CLOSED;
        NetTestOnState(g_bridge, i, i % 4, i, &status);
        atomic_store(&g_secondPublished, i);
        while (atomic_load(&g_finished) != i) {
            sched_yield();
        }
    }
    return NULL;
}

static void*
PublishPort(void* context)
{
    const TestPort_t* port = context;

    NetTestOnState(g_bridge, port->Device, port->Port, port->InstanceId, &port->Status);
    return NULL;
}

static void
PauseForPublication(void)
{
    pthread_t producer;

    CHECK(pthread_create(&producer, NULL, PublishPort, g_publishDuringRead) == 0);
    CHECK(pthread_join(producer, NULL) == 0);
}

static void
CheckPort(const NetBridgeLifecycleEvent_t* event, const TestPort_t* port)
{
    CHECK(event->Device == port->Device && event->Port == port->Port);
    CHECK(event->InstanceId == port->InstanceId && event->State == port->Status.State);
    CHECK(event->Mtu == port->Status.Mtu);
    CHECK(memcmp(event->Mac, port->Status.Mac, sizeof(event->Mac)) == 0);
}

static void
TestSnapshotDuringSlotReuse(void)
{
    TestPort_t original = {
        .Device = 201, .Port = 2, .InstanceId = ITERATIONS + 1,
        .Status = { .State = NET_ADAPTER_CLOSED, .Mtu = 1200, .Mac = { 2, 1, 2, 3, 4, 5 } }
    };
    TestPort_t replacement = {
        .Device = 301, .Port = 3, .InstanceId = ITERATIONS + 2,
        .Status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 9, 8, 7, 6, 5 } }
    };
    NetAdapterStatus_t        closing = original.Status;
    NetBridgeLifecycleEvent_t terminal;
    NetBridgeLifecycleEvent_t event;

    // Closing the original port after dequeue puts the slot back in the queue.
    // The reader sees CLOSED and releases that revision with a second read pending.
    closing.State = NET_ADAPTER_CLOSING;
    NetTestOnState(g_bridge, original.Device, original.Port, original.InstanceId, &closing);
    g_publishDuringRead = &original;
    NetBridgeTestAfterDequeue = PauseForPublication;
    CHECK_OK(NetBridgeLifecycleNext(g_bridge, &terminal));
    NetBridgeTestAfterDequeue = NULL;
    CheckPort(&terminal, &original);
    CHECK_OK(NetBridgeReleasePort(g_bridge, &terminal));

    // Reuse the only slot after the reader validates its revision. All fields
    // in this snapshot must still describe the original port.
    g_publishDuringRead = &replacement;
    NetBridgeTestAfterSnapshot = PauseForPublication;
    CHECK_OK(NetBridgeLifecycleNext(g_bridge, &event));
    NetBridgeTestAfterSnapshot = NULL;
    g_publishDuringRead = NULL;
    CHECK(event.PortIndex == terminal.PortIndex && event.Revision == terminal.Revision);
    CheckPort(&event, &original);
    CHECK_OK(NetBridgeLifecycleNext(g_bridge, &event));
    CHECK(event.PortIndex == terminal.PortIndex && event.Revision > terminal.Revision);
    CheckPort(&event, &replacement);
}

int
main(void)
{
    NetBridgeConfig_t config = {
        .RxRecords = 2, .TxRecords = 2, .TxPerInterface = 2, .MaxPorts = 1,
        .RetryNanoseconds = 1,
        .Backend = { .RxRelease = Release, .TxAcquire = Acquire, .TxSubmit = Submit, .TxCancel = Acquire }
    };
    NetPacketConfig_t packetConfig;
    NetPacketContext_t* packets;
    NetInterfaceTable_t* interfaces;
    NetBridgeLifecycleEvent_t event;
    pthread_t producer;
    uint32_t i;

    NetPacketConfigDefault(&packetConfig);
    CHECK_OK(NetPacketContextCreate(&packetConfig, &packets));
    CHECK_OK(NetInterfaceTableCreate(1, &interfaces));
    CHECK_OK(NetBridgeCreate(&config, packets, interfaces, &g_bridge));
    CHECK(pthread_create(&producer, NULL, Publish, NULL) == 0);
    for (i = 1; i <= ITERATIONS; i++) {
        while (!NetBridgeLifecycleHasWork(g_bridge)) {
            sched_yield();
        }
        CHECK_OK(NetBridgeLifecycleNext(g_bridge, &event));
        CHECK(event.Device == i && event.Port == i % 4 && event.InstanceId == i);
        CHECK(event.Mtu == 1500 + i && event.Mac[5] == (uint8_t)i);
        CHECK(event.State == NET_ADAPTER_CLOSING);
        atomic_store(&g_firstRead, i);
        while (atomic_load(&g_secondPublished) != i) {
            sched_yield();
        }
        CHECK_STATUS(OS_ENOENT, NetBridgeReleasePort(g_bridge, &event));
        CHECK_OK(NetBridgeLifecycleNext(g_bridge, &event));
        CHECK(event.Device == i && event.Port == i % 4 && event.InstanceId == i);
        CHECK(event.Mtu == 1500 + i && event.Mac[4] == (uint8_t)(i >> 8));
        CHECK(event.State == NET_ADAPTER_CLOSED);
        CHECK_OK(NetBridgeReleasePort(g_bridge, &event));
        atomic_store(&g_finished, i);
    }
    CHECK(pthread_join(producer, NULL) == 0);
    TestSnapshotDuringSlotReuse();
    NetBridgeStopAdmission(g_bridge);
    CHECK_OK(NetBridgeDestroy(g_bridge));
    NetInterfaceTableDestroy(interfaces);
    CHECK_OK(NetPacketContextDestroy(packets));
    puts("lifecycle_thread_test: ok");
    return 0;
}
