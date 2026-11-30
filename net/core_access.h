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

// Queues a frame the way a protocol module sends a link frame. Its result
// goes to the LinkFrameResult function of the configuration, with the cookie
// of the test.
static inline oserr_t
NetCoreEnqueueLinkFrame(
    NetCore_t*             core,
    NetPacketRef_t*        frame,
    const NetBindingRef_t* binding,
    enum NetPacketClass    packetClass,
    uint64_t               cookie)
{
    NetBridgeTxCompletion_t completion = {
        .Function = core->Config.LinkFrameResult,
        .Context = core->Config.LinkFrameResultContext,
        .Cookie = cookie
    };
    return NetBridgeTxEnqueue(core->Bridge, frame, binding, packetClass, &completion);
}

#endif //!__NET_CORE_ACCESS_H__
