/**
 * Calls the adapter hooks of a bridge the way the adapter registry does:
 * through the table that NetBridgeGetAdapterHooks fills in, with the context of
 * that table. A test that plays the adapter worker uses these instead of
 * repeating the table lookup at every call.
 */

#ifndef __NET_BRIDGE_HOOKS_H__
#define __NET_BRIDGE_HOOKS_H__

#include "wire/bridge/bridge.h"

static inline bool
NetTestOfferRx(
    NetBridge_t*                bridge,
    uuid_t                      device,
    uint32_t                    port,
    uint64_t                    instance,
    const NetAdapterRxPacket_t* packet)
{
    NetworkAdapterRegistryHooks_t hooks;

    NetBridgeGetAdapterHooks(bridge, &hooks);
    return hooks.ReceivePacket(hooks.Context, device, port, instance, packet);
}

static inline void
NetTestOnState(
    NetBridge_t*              bridge,
    uuid_t                    device,
    uint32_t                  port,
    uint64_t                  instance,
    const NetAdapterStatus_t* status)
{
    NetworkAdapterRegistryHooks_t hooks;

    NetBridgeGetAdapterHooks(bridge, &hooks);
    hooks.State(hooks.Context, device, port, instance, status);
}

static inline void
NetTestOnLink(
    NetBridge_t*                      bridge,
    uuid_t                            device,
    uint32_t                          port,
    uint64_t                          instance,
    const struct ctt_netadapter_link* link)
{
    NetworkAdapterRegistryHooks_t hooks;

    NetBridgeGetAdapterHooks(bridge, &hooks);
    hooks.Link(hooks.Context, device, port, instance, link);
}

static inline void
NetTestOnRemoved(
    NetBridge_t* bridge,
    uuid_t       device,
    uint32_t     port,
    uint64_t     instance)
{
    NetworkAdapterRegistryHooks_t hooks;

    NetBridgeGetAdapterHooks(bridge, &hooks);
    hooks.Removed(hooks.Context, device, port, instance);
}

static inline void
NetTestOnTransmitted(
    NetBridge_t* bridge,
    uuid_t       device,
    uint32_t     port,
    uint64_t     instance,
    uint64_t     cookie,
    oserr_t      status)
{
    NetworkAdapterRegistryHooks_t hooks;

    NetBridgeGetAdapterHooks(bridge, &hooks);
    hooks.Transmitted(hooks.Context, device, port, instance, cookie, status);
}

#endif //!__NET_BRIDGE_HOOKS_H__
