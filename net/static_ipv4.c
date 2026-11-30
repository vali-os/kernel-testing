/**
 * Fixed IPv4 configuration for trusted test images.
 *
 * netd has no DHCP client yet, so an interface gets no address by itself. This
 * module gives the first network interface the address a QEMU guest usually
 * has (10.0.2.15 in 10.0.2.0/24), a route to that network, and brings it up.
 * The ping test (ping_boot.py) then reaches the guest at that address.
 *
 * It is a protocol module of the stack (see stack/core/module.h) that only acts on
 * the event of a new interface.
 *
 * The file is only built into netd with VALI_NET_STATIC_IPV4_TEST. It must not
 * be part of a normal image, since a fixed address can collide with a host on
 * a real network.
 */

#include "stack/core/module.h"
#include <ddk/utils.h>
#include <stdlib.h>
#include <string.h>

typedef struct __StaticIpv4 {
    NetModuleServices_t Services;
} __StaticIpv4_t;

// Configures a new interface. The address can only be assigned once, so a
// second interface is left without configuration. See
// NetModule_t.OnInterfaceEvent.
static void
__OnInterfaceEvent(
    _In_ void*                      context,
    _In_ uint64_t                   now,
    _In_ const NetInterfaceEvent_t* event)
{
    __StaticIpv4_t*       module = context;
    const NetInterface_t* entry = &event->Interface;
    NetInterfaceAddress_t address;
    NetAddressRef_t       addressRef;
    NetRoute_t            route;
    oserr_t               oserr;

    if (event->Kind != NET_INTERFACE_EVENT_ADDED) {
        return;
    }

    memset(&address, 0, sizeof(address));
    address.Address.Family = NET_FAMILY_IPV4;
    address.Address.Bytes[0] = 10;
    address.Address.Bytes[1] = 0;
    address.Address.Bytes[2] = 2;
    address.Address.Bytes[3] = 15;
    address.PrefixLength = 24;
    address.Interface = entry->Self;
    address.State = NET_ADDRESS_PREFERRED;
    address.PreferredUntil = NET_TIME_NONE;
    address.ValidUntil = NET_TIME_NONE;
    oserr = NetAddressTableAdd(module->Services.Addresses, &address, &addressRef);
    if (oserr != OS_EOK) {
        WARNING("NETTEST STATIC IPV4: device %u port %u gets no address: %u",
                entry->Config.Device, entry->Config.Port, oserr);
        return;
    }

    memset(&route, 0, sizeof(route));
    route.Destination.Family = NET_FAMILY_IPV4;
    route.Destination.Bytes[0] = 10;
    route.Destination.Bytes[1] = 0;
    route.Destination.Bytes[2] = 2;
    route.PrefixLength = 24;
    route.Interface = entry->Self;
    oserr = NetRouteTableAdd(module->Services.Routes, &route);
    if (oserr != OS_EOK) {
        WARNING("NETTEST STATIC IPV4: adding the route of device %u port %u failed: %u",
                entry->Config.Device, entry->Config.Port, oserr);
        return;
    }

    oserr = NetInterfaceTableSetAdminState(module->Services.Interfaces, &entry->Self, true);
    if (oserr != OS_EOK) {
        WARNING("NETTEST STATIC IPV4: bringing up device %u port %u failed: %u",
                entry->Config.Device, entry->Config.Port, oserr);
        return;
    }
    WARNING("NETTEST STATIC IPV4: device %u port %u has 10.0.2.15/24",
            entry->Config.Device, entry->Config.Port);
}

static void
__Destroy(
    _In_ void* context)
{
    free(context);
}

/**
 * @brief Adds the module to a stack.
 *
 * @param services What the stack offers (see NetCoreGetServices).
 * @return OS_EOK, OS_EOOM, or the error of AddModule.
 */
oserr_t
NetTestStaticIpv4Add(
    _In_ const NetModuleServices_t* services)
{
    __StaticIpv4_t* module;
    NetModule_t     entry;
    oserr_t         oserr;

    module = calloc(1, sizeof(__StaticIpv4_t));
    if (module == NULL) {
        return OS_EOOM;
    }
    module->Services = *services;

    memset(&entry, 0, sizeof(entry));
    entry.Name = "static ipv4 test configuration";
    entry.Context = module;
    entry.OnInterfaceEvent = __OnInterfaceEvent;
    entry.Destroy = __Destroy;
    oserr = services->AddModule(services->CoreContext, &entry, NULL);
    if (oserr != OS_EOK) {
        __Destroy(module);
        return oserr;
    }
    return OS_EOK;
}
