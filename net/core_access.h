/**
 * Gives the host tests the parts of a stack: the packet context, the tables,
 * the output engine, the timers and the Ethernet dispatcher. Production code
 * never reads them this way. Protocol modules get them through
 * NetCoreGetServices (see core/core.h).
 *
 * This header includes core/core-private.h, so a test that includes it can also
 * call the internal functions of the stack, such as NetCoreSetAdminState.
 */

#ifndef __NET_CORE_ACCESS_H__
#define __NET_CORE_ACCESS_H__

#include "core/core-private.h"

static inline NetPacketContext_t*
NetCoreGetPackets(
    NetCore_t* core)
{
    return core->Packets;
}

static inline NetInterfaceTable_t*
NetCoreGetInterfaces(
    NetCore_t* core)
{
    return core->Interfaces;
}

static inline NetRouteTable_t*
NetCoreGetRoutes(
    NetCore_t* core)
{
    return core->Routes;
}

static inline NetAddressTable_t*
NetCoreGetAddresses(
    NetCore_t* core)
{
    return core->Addresses;
}

static inline NetOutput_t*
NetCoreGetOutput(
    NetCore_t* core)
{
    return core->Output;
}

static inline NetTimerQueue_t*
NetCoreGetTimers(
    NetCore_t* core)
{
    return core->Timers;
}

// The stack object holds the dispatcher itself, so this returns its address.
static inline NetEthernetDispatcher_t*
NetCoreGetEthernet(
    NetCore_t* core)
{
    return &core->Ethernet;
}

// Sends a sealed packet as one frame on a binding: begins a frame in the
// bridge, copies the packet into the adapter slot and commits. This is what a
// sender does that has its frame as a packet. The result goes to the
// LinkFrameResult function of the configuration, with the cookie of the test.
//
// On success the packet is released and the reference is cleared. On failure
// nothing was sent and the packet stays with the caller. Returns OS_EOK,
// OS_ENOENT for a stale packet reference, OS_EINVALPARAMS for a packet that
// is not sealed or is empty, OS_EBUFFER for a packet that is larger than the
// frame may be, or a status of NetBridgeTxBegin or NetBridgeTxCommit.
static inline oserr_t
NetTestSendPacketFrom(
    NetCore_t*             core,
    NetPacketRef_t*        packet,
    const NetBindingRef_t* binding,
    enum NetPacketClass    packetClass,
    enum NetFrameSender    sender,
    uint64_t               cookie)
{
    NetBridgeTxCompletion_t completion = {
        .Function = core->Config.LinkFrameResult,
        .Context = core->Config.LinkFrameResultContext,
        .Cookie = cookie
    };
    NetFrame_t              frame;
    uint32_t                length;
    bool                    sealed;
    oserr_t                 oserr;

    oserr = NetPacketIsSealed(core->Packets, packet, &sealed);
    if (oserr != OS_EOK) {
        return oserr == OS_ENOENT ? OS_ENOENT : OS_EINVALPARAMS;
    }
    oserr = NetPacketGetLength(core->Packets, packet, &length);
    if (oserr != OS_EOK) {
        return oserr == OS_ENOENT ? OS_ENOENT : OS_EINVALPARAMS;
    }
    if (!sealed || length == 0) {
        return OS_EINVALPARAMS;
    }

    oserr = NetBridgeTxBegin(core->Bridge, binding, packetClass, sender, &frame);
    if (oserr != OS_EOK) {
        return oserr;
    }

    oserr = NetFrameAppendPacket(core->Packets, &frame, packet, 0, length);
    if (oserr != OS_EOK) {
        // The frame is open, so the abort works. The caller gets the error of
        // the copy.
        (void)NetBridgeTxAbort(core->Bridge, &frame);
        return oserr;
    }

    // A commit that fails has ended the frame itself.
    oserr = NetBridgeTxCommit(core->Bridge, &frame, &completion);
    if (oserr != OS_EOK) {
        return oserr;
    }
    return NetPacketRelease(core->Packets, packet);
}

// Sends a sealed packet as NetTestSendPacketFrom does, counted as a frame of
// UDP. For the tests that need no more than one sender.
static inline oserr_t
NetTestSendPacket(
    NetCore_t*             core,
    NetPacketRef_t*        packet,
    const NetBindingRef_t* binding,
    enum NetPacketClass    packetClass,
    uint64_t               cookie)
{
    return NetTestSendPacketFrom(core, packet, binding, packetClass, NET_FRAME_SENDER_UDP, cookie);
}

#endif //!__NET_CORE_ACCESS_H__
