/**
 * Sends a finished Ethernet frame through the adapter registry the way the
 * packet stack does: take a TX buffer with NetworkAdapterRegistryTxAcquire,
 * copy the frame into it and queue it with NetworkAdapterRegistryTxSubmit.
 * The tests that run inside netd use this instead of repeating those steps.
 * The stack worker makes each of the calls (registry_worker.h), so never use it
 * in a registry hook. The copy is done by the caller. The buffer belongs to the
 * caller between the two calls.
 */

#ifndef __NET_TEST_REGISTRY_SEND_H__
#define __NET_TEST_REGISTRY_SEND_H__

#include <os/syslog.h>
#include <string.h>
#include "registry_worker.h"

/**
 * @brief Copy a frame into a TX buffer of a port and queue it.
 * A buffer that cannot be queued is cancelled again, so a failed send leaves
 * no TX buffer behind. The frame must fit the buffer, which is checked before
 * the copy. NetworkAdapterRegistryTxSubmit checks the length against the MTU
 * and the Ethernet header size.
 * @return OS_EOK when queued, the error of acquire or submit, OS_EINVALPARAMS
 *         when the frame is larger than the buffer, or the error of cancel if
 *         the buffer could not be given back.
 */
static inline oserr_t
NetTestRegistrySend(
    uuid_t      device,
    uint32_t    port,
    uint64_t    instance,
    const void* frame,
    uint32_t    length,
    uint64_t    cookie)
{
    NetAdapterTxPacket_t packet;
    oserr_t              status;
    oserr_t              cancelStatus;

    status = NetTestRegistryTxAcquire(device, port, instance, &packet);
    if (status != OS_EOK) {
        return status;
    }

    if (length > packet.Capacity) {
        status = OS_EINVALPARAMS;
    } else {
        memcpy(packet.Data, frame, length);
        status = NetTestRegistryTxSubmit(device, port, instance, &packet, length, cookie);
        if (status == OS_EOK) {
            return OS_EOK;
        }
    }

    // The caller still holds the buffer after a failed submit.
    cancelStatus = NetTestRegistryTxCancel(device, port, instance, &packet);
    if (cancelStatus != OS_EOK) {
        ERROR("NetTestRegistrySend: cancel failed with %u after send error %u", cancelStatus, status);
        return cancelStatus;
    }
    return status;
}

#endif //!__NET_TEST_REGISTRY_SEND_H__
