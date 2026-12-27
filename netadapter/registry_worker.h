/**
 * Calls of the adapter registry for the tests that run inside netd on a thread of
 * their own. Only the stack worker may call the registry while it runs. Each
 * function below has the worker make one call and waits for the result.
 *
 * NetTestRegistryX stands for NetworkAdapterRegistryX, takes the same arguments and
 * gives the same result. Three results are added: OS_EOOM, the errors of
 * NetworkRuntimeCallWorker, and OS_ETIMEOUT for a worker that did not make the call
 * in time. A packet is unchanged after them.
 *
 * Never use these in a registry hook. A hook runs on the worker, which would wait
 * for itself until the time is up.
 *
 * A call is a record on the heap, which holds a copy of every argument. So a worker
 * that comes too late still finds the record, and never the stack of a caller that
 * went on. g_netTestCallLock protects State, which says who frees the record:
 *
 *   PENDING    the worker has not made the call yet
 *   DONE       the result is there, and the caller frees the record
 *   ABANDONED  the caller gave up, and the worker frees the record
 */

#ifndef __NET_TEST_REGISTRY_WORKER_H__
#define __NET_TEST_REGISTRY_WORKER_H__

#include <ddk/utils.h>
#include <stdlib.h>
#include <threads.h>
#include <time.h>
#include "adapters/registry/registry.h"
#include "runtime/runtime.h"

// How long a caller waits for the worker.
#ifndef NET_TEST_CALL_TIMEOUT_MILLISECONDS
#define NET_TEST_CALL_TIMEOUT_MILLISECONDS 10000
#endif

enum NetTestCallState {
    NET_TEST_CALL_PENDING = 0,
    NET_TEST_CALL_DONE,
    NET_TEST_CALL_ABANDONED
};

struct NetTestCall;

/**
 * @brief Makes one registry call with the arguments in the record. Runs on the
 * stack worker, and stores what the call returns in the record.
 */
typedef void (*NetTestCallFunction_t)(struct NetTestCall* call);

/**
 * @brief One registry call. Each call only uses the arguments that it needs.
 */
struct NetTestCall {
    enum NetTestCallState         State;
    NetTestCallFunction_t         Function;
    oserr_t                       Status;
    uuid_t                        Device;
    uuid_t                        Driver;
    uint32_t                      Port;
    uint64_t                      Instance;
    uint32_t                      Length;
    uint64_t                      Cookie;
    bool                          Start;
    bool                          HasHooks;
    NetworkAdapterRegistryHooks_t Hooks;
    NetAdapterTxPacket_t          TxPacket;
    NetAdapterRxPacket_t          RxPacket;
    NetAdapterSnapshot_t          Snapshot;
};

// The lock and the condition are shared by all calls and are never destroyed. A
// lock inside the record could be freed while the other side still releases it.
static once_flag g_netTestCallOnce = ONCE_FLAG_INIT;
static mtx_t     g_netTestCallLock;
static cnd_t     g_netTestCallDone;

static void
__NetTestCallSetup(void)
{
    if (mtx_init(&g_netTestCallLock, mtx_plain) != thrd_success || cnd_init(&g_netTestCallDone) != thrd_success) {
        ERROR("NetTestCall: failed to create the lock and the condition of the test calls");
        abort();
    }
}

// Makes the call and hands the result over. Runs on the stack worker.
static oserr_t
__NetTestCallRun(
    struct NetCore* core,
    void*           context)
{
    struct NetTestCall*   call = context;
    enum NetTestCallState state;

    (void)core;
    call->Function(call);

    // Once the state is DONE and the lock is released, the caller may free the
    // record. It is not used after that.
    mtx_lock(&g_netTestCallLock);
    state = call->State;
    if (state == NET_TEST_CALL_PENDING) {
        call->State = NET_TEST_CALL_DONE;
        cnd_broadcast(&g_netTestCallDone);
    }
    mtx_unlock(&g_netTestCallLock);

    if (state == NET_TEST_CALL_ABANDONED) {
        free(call);
    }
    return OS_EOK;
}

/**
 * @brief Has the worker make a call and waits for it, for a limited time.
 * @param arguments The filled in record of the caller. Receives the result if the
 *        worker made the call in time, and is unchanged otherwise.
 * @return The status of the registry call, or the error that kept it from being
 *         made or answered.
 */
static inline oserr_t
NetTestCallWorker(
    struct NetTestCall* arguments)
{
    struct NetTestCall*   call;
    enum NetTestCallState state;
    struct timespec       until;
    oserr_t               status;

    call_once(&g_netTestCallOnce, __NetTestCallSetup);
    call = malloc(sizeof(struct NetTestCall));
    if (call == NULL) {
        ERROR("NetTestCall: out of memory for a registry call");
        return OS_EOOM;
    }
    *call = *arguments;
    call->State = NET_TEST_CALL_PENDING;

    // cnd_timedwait takes a wall clock time.
    if (timespec_get(&until, TIME_UTC) != TIME_UTC) {
        ERROR("NetTestCall: the clock cannot be read");
        free(call);
        return OS_EUNKNOWN;
    }
    until.tv_sec += NET_TEST_CALL_TIMEOUT_MILLISECONDS / 1000;
    until.tv_nsec += (NET_TEST_CALL_TIMEOUT_MILLISECONDS % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }

    status = NetworkRuntimeCallWorker(__NetTestCallRun, call);
    if (status != OS_EOK) {
        ERROR("NetTestCall: the stack worker refused a registry call: %u", status);
        free(call);
        return status;
    }

    // The state is checked after a timeout too, as the result may have come just
    // then.
    mtx_lock(&g_netTestCallLock);
    while (call->State == NET_TEST_CALL_PENDING) {
        if (cnd_timedwait(&g_netTestCallDone, &g_netTestCallLock, &until) != thrd_success &&
            call->State == NET_TEST_CALL_PENDING) {
            call->State = NET_TEST_CALL_ABANDONED;
        }
    }
    state = call->State;
    mtx_unlock(&g_netTestCallLock);

    if (state == NET_TEST_CALL_ABANDONED) {
        ERROR("NetTestCall: the stack worker did not make a registry call within %u ms",
              (unsigned)NET_TEST_CALL_TIMEOUT_MILLISECONDS);
        return OS_ETIMEOUT;
    }
    *arguments = *call;
    free(call);
    return arguments->Status;
}

/**
 * The hooks. A null table clears them, as in the registry.
 */

static void
__NetTestSetHooks(
    struct NetTestCall* call)
{
    NetworkAdapterRegistrySetHooks(call->HasHooks ? &call->Hooks : NULL);
    call->Status = OS_EOK;
}

static inline oserr_t
NetTestRegistrySetHooks(
    const NetworkAdapterRegistryHooks_t* hooks)
{
    struct NetTestCall call = { .Function = __NetTestSetHooks, .HasHooks = hooks != NULL };

    if (hooks != NULL) {
        call.Hooks = *hooks;
    }
    return NetTestCallWorker(&call);
}

/**
 * The packet calls.
 */

static void
__NetTestTxAcquire(
    struct NetTestCall* call)
{
    call->Status = NetworkAdapterRegistryTxAcquire(call->Device, call->Port, call->Instance, &call->TxPacket);
}

static inline oserr_t
NetTestRegistryTxAcquire(
    uuid_t                device,
    uint32_t              port,
    uint64_t              instance,
    NetAdapterTxPacket_t* packetOut)
{
    struct NetTestCall call = {
        .Function = __NetTestTxAcquire, .Device = device, .Port = port, .Instance = instance
    };
    oserr_t            status = NetTestCallWorker(&call);

    *packetOut = call.TxPacket;
    return status;
}

static void
__NetTestTxSubmit(
    struct NetTestCall* call)
{
    call->Status = NetworkAdapterRegistryTxSubmit(call->Device, call->Port, call->Instance, &call->TxPacket,
                                                  call->Length, call->Cookie);
}

static inline oserr_t
NetTestRegistryTxSubmit(
    uuid_t                device,
    uint32_t              port,
    uint64_t              instance,
    NetAdapterTxPacket_t* packet,
    uint32_t              length,
    uint64_t              cookie)
{
    struct NetTestCall call = {
        .Function = __NetTestTxSubmit, .Device = device, .Port = port, .Instance = instance,
        .TxPacket = *packet, .Length = length, .Cookie = cookie
    };
    oserr_t            status = NetTestCallWorker(&call);

    *packet = call.TxPacket;
    return status;
}

static void
__NetTestTxCancel(
    struct NetTestCall* call)
{
    call->Status = NetworkAdapterRegistryTxCancel(call->Device, call->Port, call->Instance, &call->TxPacket);
}

static inline oserr_t
NetTestRegistryTxCancel(
    uuid_t                device,
    uint32_t              port,
    uint64_t              instance,
    NetAdapterTxPacket_t* packet)
{
    struct NetTestCall call = {
        .Function = __NetTestTxCancel, .Device = device, .Port = port, .Instance = instance, .TxPacket = *packet
    };
    oserr_t            status = NetTestCallWorker(&call);

    *packet = call.TxPacket;
    return status;
}

static void
__NetTestRxRelease(
    struct NetTestCall* call)
{
    call->Status = NetworkAdapterRegistryRxRelease(call->Device, call->Port, call->Instance, &call->RxPacket);
}

static inline oserr_t
NetTestRegistryRxRelease(
    uuid_t                device,
    uint32_t              port,
    uint64_t              instance,
    NetAdapterRxPacket_t* packet)
{
    struct NetTestCall call = {
        .Function = __NetTestRxRelease, .Device = device, .Port = port, .Instance = instance, .RxPacket = *packet
    };
    oserr_t            status = NetTestCallWorker(&call);

    *packet = call.RxPacket;
    return status;
}

/**
 * The state of a port.
 */

static void
__NetTestSnapshot(
    struct NetTestCall* call)
{
    call->Status = NetworkAdapterRegistrySnapshot(call->Device, call->Port, &call->Snapshot);
}

static inline oserr_t
NetTestRegistrySnapshot(
    uuid_t                device,
    uint32_t              port,
    NetAdapterSnapshot_t* snapshotOut)
{
    struct NetTestCall call = { .Function = __NetTestSnapshot, .Device = device, .Port = port };
    oserr_t            status = NetTestCallWorker(&call);

    if (status == OS_EOK) {
        *snapshotOut = call.Snapshot;
    }
    return status;
}

static void
__NetTestSetRunning(
    struct NetTestCall* call)
{
    call->Status = NetworkAdapterRegistrySetRunning(call->Device, call->Port, call->Start);
}

static inline oserr_t
NetTestRegistrySetRunning(
    uuid_t   device,
    uint32_t port,
    bool     start)
{
    struct NetTestCall call = { .Function = __NetTestSetRunning, .Device = device, .Port = port, .Start = start };

    return NetTestCallWorker(&call);
}

static void
__NetTestClose(
    struct NetTestCall* call)
{
    call->Status = NetworkAdapterRegistryClose(call->Device, call->Port);
}

static inline oserr_t
NetTestRegistryClose(
    uuid_t   device,
    uint32_t port)
{
    struct NetTestCall call = { .Function = __NetTestClose, .Device = device, .Port = port };

    return NetTestCallWorker(&call);
}

/**
 * The registry calls that only exist in test builds.
 */

#ifdef VALI_NET_ADAPTER_TESTS
static void
__NetTestAttach(
    struct NetTestCall* call)
{
    call->Status = NetworkAdapterRegistryTestAttach(call->Device, call->Driver);
}

static inline oserr_t
NetTestRegistryTestAttach(
    uuid_t device,
    uuid_t driver)
{
    struct NetTestCall call = { .Function = __NetTestAttach, .Device = device, .Driver = driver };

    return NetTestCallWorker(&call);
}
#endif

#ifdef VALI_VIRTIO_NET_TESTS
static void
__NetTestFindVirtual(
    struct NetTestCall* call)
{
    call->Status = NetworkAdapterRegistryTestFindVirtual(&call->Device);
}

static inline oserr_t
NetTestRegistryTestFindVirtual(
    uuid_t* deviceOut)
{
    struct NetTestCall call = { .Function = __NetTestFindVirtual };
    oserr_t            status = NetTestCallWorker(&call);

    if (status == OS_EOK) {
        *deviceOut = call.Device;
    }
    return status;
}
#endif

#endif //!__NET_TEST_REGISTRY_WORKER_H__
