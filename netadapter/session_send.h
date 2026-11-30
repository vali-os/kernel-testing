/**
 * Sends a finished Ethernet frame through one adapter session the way the
 * packet stack does: take a TX buffer with NetAdapterTxAcquire, copy the frame
 * into it and queue it with NetAdapterTxSubmit. Tests that only need to send a
 * frame use this instead of repeating those steps at every call.
 */

#ifndef __NET_TEST_SESSION_SEND_H__
#define __NET_TEST_SESSION_SEND_H__

#include <stdio.h>
#include <string.h>
#include "session.h"

/**
 * @brief Copy a frame into a TX buffer of the session and queue it.
 * A buffer that cannot be queued is cancelled again, so a failed send leaves
 * no TX buffer behind. The frame must fit the buffer, which is checked before
 * the copy. NetAdapterTxSubmit checks the length against the MTU and the
 * Ethernet header size.
 * @return OS_EOK when queued, the error of acquire or submit, OS_EINVALPARAMS
 *         when the frame is larger than the buffer, or the error of cancel if
 *         the buffer could not be given back.
 */
static inline oserr_t
NetTestSessionSend(
    NetAdapterSession_t* adapter,
    const void*          frame,
    uint32_t             length,
    uint64_t             cookie)
{
    NetAdapterTxPacket_t packet;
    oserr_t              status;
    oserr_t              cancelStatus;

    status = NetAdapterTxAcquire(adapter, &packet);
    if (status != OS_EOK) {
        return status;
    }

    if (length > packet.Capacity) {
        status = OS_EINVALPARAMS;
    } else {
        memcpy(packet.Data, frame, length);
        status = NetAdapterTxSubmit(adapter, &packet, length, cookie);
        if (status == OS_EOK) {
            return OS_EOK;
        }
    }

    // The caller still holds the buffer after a failed submit.
    cancelStatus = NetAdapterTxCancel(adapter, &packet);
    if (cancelStatus != OS_EOK) {
        fprintf(stderr, "NetTestSessionSend: cancel failed with %u after send error %u\n",
                cancelStatus, status);
        return cancelStatus;
    }
    return status;
}

#endif //!__NET_TEST_SESSION_SEND_H__
