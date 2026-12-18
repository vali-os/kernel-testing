"""Build and run the netd stack host tests with ASan and UBSan.

Each test is a C program that compiles the production sources of the netd
stack. Pass test names to run only those, and --tsan to build with ThreadSanitizer
instead (used by the threaded bridge tests). --mutation-check also builds each
test of MUTATIONS with one change to a production source and checks that the
test then fails.
"""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]

# The production sources below the stack worker, by layer/directory. The
# command queue lives in core/ but needs nothing else from it, so every test
# can link it.
BASE = {
    "base/types": ["netaddr"],
    "base/util": ["slot", "indexlist", "ring", "timer", "scheduler"],
    "base/packet": ["context", "storage", "packet", "builder", "metadata", "cursor", "checksum", "frame"],
    "routing/tables": ["interface", "route", "address"],
    "routing/output": ["neighbor", "output", "output-attempt", "output-select"],
    "api/operations": ["engine", "operation", "endpoint", "passes"],
    "core": ["command-queue"],
}
BASE_SOURCES = [f"services/netd/stack/{directory}/{name}.c" for directory, names in BASE.items() for name in names]
LINK_SOURCES = ["services/netd/stack/wire/link/ethernet.c"]

# The bridge and the stack worker. Each is split over several files that share
# a private header (wire/bridge/bridge-private.h, core/core-private.h), so the
# files of both are always linked together.
BRIDGE_FILES = ["bridge", "ports", "rx", "tx", "tx-results"]
WORKER_FILES = ["core", "pass", "ingress", "lifecycle", "command-handlers", "modules"]
BRIDGE_SOURCES = ([f"services/netd/stack/wire/bridge/{name}.c" for name in BRIDGE_FILES] +
                  [f"services/netd/stack/core/{name}.c" for name in WORKER_FILES])

# The neighbor cache and what it needs. Its test replaces the output engine
# with a function that counts notifications, so the output files are left out.
NEIGHBOR_SOURCES = [f"services/netd/stack/{name}.c" for name in
                    ("base/types/netaddr", "base/util/slot", "base/util/timer",
                     "base/util/scheduler", "routing/output/neighbor")]

# The port table of a transport protocol and the helpers it is built on.
PORT_SOURCES = [f"services/netd/stack/{name}.c" for name in
                ("base/types/netaddr", "base/util/slot", "base/util/indexlist", "protocols/transport/ports")]

# The Internet socket layer, the streambuffers of libds that its pipes are,
# and the host versions of the libds functions that the target C library
# supplies (libds_host.c).
INET_SOURCES = ([f"services/netd/stack/api/inet/{name}.c" for name in ("inet", "control", "send", "receive")] +
                ["librt/libds/streambuffer.c", "testing/net/libds_host.c"])

# The control module, through which interface configuration reaches the
# tables, the timers and the random source of the stack.
CONTROL_SOURCES = ["services/netd/stack/api/control/control.c"]

# The pure DHCP client core and its address type, with no stack.
DHCP_CLIENT_SOURCES = (["services/netd/stack/base/types/netaddr.c"] +
                       [f"services/netd/ifconfig/dhcp/{name}.c" for name in ("client", "lease", "message")])

# Interface configuration (policy + DHCP stack connector + pure client core).
IFCONFIG_SOURCES = (["services/netd/ifconfig/ifconfig.c", "services/netd/ifconfig/dhcp.c"] +
                    [f"services/netd/ifconfig/dhcp/{name}.c" for name in ("client", "lease", "message")])

# ARP, IPv4, ICMP and UDP with its port table, the Internet socket layer, the
# control module, the file that connects them to the stack, and the random
# source of the ports and ifconfig.
PROTOCOL_SOURCES = ([f"services/netd/stack/protocols/ipv4/{name}.c" for name in ("arp", "ipv4", "icmp")] +
                    ["services/netd/stack/protocols/transport/ports.c",
                     "services/netd/stack/protocols/udp/udp.c",
                     "services/netd/stack/protocols/udp/send.c",
                     "services/netd/stack/protocols/udp/receive.c",
                     "services/netd/runtime/protocols.c", "services/netd/runtime/random.c"] +
                    INET_SOURCES + CONTROL_SOURCES)

# Tests that include the adapter headers need the generated netadapter protocol.
NEEDS_PROTOCOL = {"bridge_test", "bridge_thread_test", "stack_shutdown_test", "stack_lifecycle_test",
                  "lifecycle_thread_test", "operation_output_test", "ipv4_test", "udp_test", "inet_test",
                  "dhcp_test", "control_test"}

# The part of NetProtocolsAdd from the addition of UDP to the addition of the
# control module, for the mutation that changes their order.
PROTOCOLS_UDP_TO_CONTROL = (
    "    oserr = NetUdpAdd(&services, modules.Ipv4, modules.Icmp, &g_udpConfig, &modules.Udp);\n"
    "    if (oserr != OS_EOK) {\n        return oserr;\n    }\n\n"
    "    // Add the operation engine before inet so the engine quiesces first during\n"
    "    // shutdown and its Released hook frees inet socket records.\n"
    "    oserr = NetOpAdd(&services, &g_opConfig, &modules.Operations);\n"
    "    if (oserr != OS_EOK) {\n        return oserr;\n    }\n\n"
    "    oserr = NetInetAdd(&services, modules.Udp, modules.Operations, &g_inetConfig, &modules.Inet);\n"
    "    if (oserr != OS_EOK) {\n        return oserr;\n    }\n\n"
    "    // Add the control module last. Modules quiesce in the order they were\n"
    "    // added, so UDP refuses new sockets before the user of the control module\n"
    "    // closes its own sockets in its Quiesce hook.\n"
    "    oserr = NetControlAdd(&services, &modules.Control);\n"
    "    if (oserr != OS_EOK) {\n        return oserr;\n    }\n"
)

# Each mutation breaks one rule of a production source, and at least one of
# its tests must then fail when it runs. A mutation is a text replacement in a
# copy of the source, which is compiled in place of the original, so the
# checkout is never changed. The text must appear exactly once.
MUTATIONS = (
    ("IPv6 address taken as the limited broadcast", "services/netd/stack/base/types/netaddr.c",
     "return address->Family == NET_FAMILY_IPV4 &&\n           memcmp(address->Bytes, broadcast, NET_IPV4_SIZE) == 0;",
     "return memcmp(address->Bytes, broadcast, NET_IPV4_SIZE) == 0;",
     ["interface_route_test"]),
    ("0.0.0.0 source without a pinned interface", "services/netd/stack/routing/output/output-select.c",
     "return target->HasInterface && !target->HasSource && NetAddressIsLimitedBroadcast(&target->Destination);",
     "return !target->HasSource && NetAddressIsLimitedBroadcast(&target->Destination);",
     ["output_test"]),
    ("0.0.0.0 source for a target that insists on a source", "services/netd/stack/routing/output/output-select.c",
     "return target->HasInterface && !target->HasSource && NetAddressIsLimitedBroadcast(&target->Destination);",
     "return target->HasInterface && NetAddressIsLimitedBroadcast(&target->Destination);",
     ["output_test"]),
    ("0.0.0.0 source for any pinned destination", "services/netd/stack/routing/output/output-select.c",
     "return target->HasInterface && !target->HasSource && NetAddressIsLimitedBroadcast(&target->Destination);",
     "return target->HasInterface && !target->HasSource;",
     ["output_test", "udp_test"]),
    ("route filter refuses an interface without an address", "services/netd/stack/routing/output/output-select.c",
     "return oserr == OS_ENOENT && __MayUseUnspecifiedSource(filter->Target);",
     "return false;",
     ["output_test", "udp_test"]),
    ("unspecified source without its family", "services/netd/stack/routing/output/output-select.c",
     "choiceOut->Source.Family = NET_FAMILY_IPV4;",
     "choiceOut->Source.Family = NET_FAMILY_NONE;",
     ["output_test", "udp_test"]),
    ("ARP refuses the limited broadcast", "services/netd/stack/protocols/ipv4/arp.c",
     "if (NetAddressIsLimitedBroadcast(nextHop)) {",
     "if (false) {",
     ["udp_test"]),
    ("IPv4 drops the limited broadcast", "services/netd/stack/protocols/ipv4/ipv4.c",
     "if (!NetAddressIsLimitedBroadcast(destination) &&",
     "if (true &&",
     ["udp_test", "ipv4_test"]),
    ("IPv4 takes every destination", "services/netd/stack/protocols/ipv4/ipv4.c",
     "!NetAddressTableIsDirectedBroadcast(ipv4->Services.Addresses, destination, &interface.Self, now)) {\n            return false;",
     "false) {\n            return false;",
     ["ipv4_test"]),
    ("ICMP answers a broadcast echo request", "services/netd/stack/protocols/ipv4/icmp.c",
     "if (header->Delivery == NET_IPV4_DELIVERY_UNICAST) {",
     "if (true) {",
     ["ipv4_test"]),
    ("selection takes any broadcast", "services/netd/stack/routing/output/output-select.c",
     "return delivery == NET_OUTPUT_DELIVERY_UNICAST || target->Broadcast == NET_OUTPUT_BROADCAST_ALLOWED;",
     "return true;",
     ["output_test", "udp_test", "inet_test"]),
    ("a directed broadcast taken as unicast", "services/netd/stack/routing/output/output-select.c",
     "return NET_OUTPUT_DELIVERY_DIRECTED_BROADCAST;",
     "return NET_OUTPUT_DELIVERY_UNICAST;",
     ["output_test", "udp_test"]),
    ("a directed broadcast through the gateway", "services/netd/stack/routing/output/output-select.c",
     "if (!path->HasNextHop &&\n        NetAddressIsDirectedBroadcast(",
     "if (NetAddressIsDirectedBroadcast(",
     ["output_test"]),
    ("ARP asked for the address of a broadcast", "services/netd/stack/routing/output/output-attempt.c",
     "if (choice->Delivery != NET_OUTPUT_DELIVERY_UNICAST) {",
     "if (false) {",
     ["udp_test"]),
    ("UDP lets every socket broadcast", "services/netd/stack/protocols/udp/send.c",
     "request.Target.Broadcast = NetUdpGetBroadcastPermission(socket);",
     "request.Target.Broadcast = NET_OUTPUT_BROADCAST_ALLOWED;",
     ["udp_test", "inet_test"]),
    ("UDP connect lets every socket broadcast", "services/netd/stack/protocols/udp/udp.c",
     "target.Broadcast = NetUdpGetBroadcastPermission(socket);",
     "target.Broadcast = NET_OUTPUT_BROADCAST_ALLOWED;",
     ["udp_test", "inet_test"]),
    ("UDP pinned send broadcasts without the option", "services/netd/stack/protocols/udp/send.c",
     "request.Target.Interface = *interface;",
     "request.Target.Interface = *interface;\n        request.Target.Broadcast = NET_OUTPUT_BROADCAST_ALLOWED;",
     ["udp_test"]),
    ("control hook runs after quiesce", "services/netd/stack/api/control/control.c",
     "if (control->State != NET_CONTROL_STATE_RUNNING || control->Hooks.OnTimer == NULL) {",
     "if (control->Hooks.OnTimer == NULL) {",
     ["control_test"]),
    ("control hooks set twice", "services/netd/stack/api/control/control.c",
     "if (control->State == NET_CONTROL_STATE_RUNNING) {\n        return OS_EEXISTS;",
     "if (false) {\n        return OS_EEXISTS;",
     ["control_test"]),
    ("control timer starts after quiesce", "services/netd/stack/api/control/control.c",
     "if (control->State == NET_CONTROL_STATE_QUIESCED) {\n        return OS_ENOTCONNECTED;\n    }\n\n    event.Module",
     "if (false) {\n        return OS_ENOTCONNECTED;\n    }\n\n    event.Module",
     ["control_test"]),
    ("control timer loses its generation", "services/netd/stack/api/control/control.c",
     "event.TargetGeneration = targetGeneration;",
     "event.TargetGeneration = targetId;",
     ["control_test"]),
    # Moves the control module from the end of NetProtocolsAdd to just before
    # UDP, so it quiesces first.
    ("control module quiesces before UDP", "services/netd/runtime/protocols.c",
     PROTOCOLS_UDP_TO_CONTROL,
     "    oserr = NetControlAdd(&services, &modules.Control);\n"
     "    if (oserr != OS_EOK) {\n        return oserr;\n    }\n\n" +
     PROTOCOLS_UDP_TO_CONTROL[:PROTOCOLS_UDP_TO_CONTROL.index("\n    // Add the control module last.")],
     ["control_test"]),
    ("DHCP socket without the broadcast option", "services/netd/ifconfig/dhcp.c",
     "oserr = NetUdpSocketSetBroadcast(dhcp->Udp, &socket, NET_UDP_BROADCAST_ALLOWED);",
     "oserr = OS_EOK;",
     ["dhcp_test"]),
    ("DHCP accepts an oversized reply", "services/netd/ifconfig/dhcp.c",
     "    if (length > sizeof(dhcp->ReplyBuffer)) {",
     "    if (false) {",
     ["dhcp_test"]),
    ("UDP drops the interface of a pinned send", "services/netd/stack/protocols/udp/send.c",
     "request.Target.HasInterface = true;",
     "request.Target.HasInterface = false;",
     ["udp_test"]),
    ("IPv4 takes no directed broadcast", "services/netd/stack/protocols/ipv4/ipv4.c",
     "!NetAddressTableIsDirectedBroadcast(ipv4->Services.Addresses, destination, &interface.Self, now)) {",
     "true) {",
     ["ipv4_test", "udp_test"]),
    ("IPv4 does not mark a broadcast", "services/netd/stack/protocols/ipv4/ipv4.c",
     "        *deliveryOut = NET_IPV4_DELIVERY_BROADCAST;\n",
     "",
     ["ipv4_test", "udp_test"]),
    ("ICMP sends errors for a directed broadcast", "services/netd/stack/protocols/ipv4/icmp.c",
     "header->Delivery != NET_IPV4_DELIVERY_UNICAST || ",
     "",
     ["udp_test"]),
    ("a /31 has a directed broadcast", "services/netd/stack/base/types/netaddr.c",
     "#define __IPV4_LAST_BROADCAST_PREFIX 30",
     "#define __IPV4_LAST_BROADCAST_PREFIX 31",
     ["interface_route_test"]),
    ("a directed broadcast of any network", "services/netd/stack/base/types/netaddr.c",
     " && (value & ~hostBits) == (__Ipv4Value(member) & ~hostBits);",
     ";",
     ["interface_route_test"]),
    ("the directed broadcast of another interface", "services/netd/stack/routing/tables/address.c",
     "NetInterfaceRefEquals(&value->Interface, interfaceRef) &&\n            ",
     "",
     ["interface_route_test"]),
    ("the directed broadcast of an address past its lifetime", "services/netd/stack/routing/tables/address.c",
     "NetAddressIsDirectedBroadcast(address, &value->Address, value->PrefixLength) &&\n            __IsUsableAt(value, now)) {",
     "NetAddressIsDirectedBroadcast(address, &value->Address, value->PrefixLength)) {",
     ["interface_route_test"]),
    ("the broadcast option never reaches UDP", "services/netd/stack/api/inet/control.c",
     "if (wanted == record->Udp.Broadcast) {",
     "if (true) {",
     ["inet_test"]),
    ("a connect without the broadcast option", "services/netd/stack/api/inet/control.c",
     "    // A connect to a broadcast address needs the option.\n    oserr = NetInetApplyBroadcast(inet, record);",
     "    oserr = OS_EOK;",
     ["inet_test"]),
    ("a datagram without the broadcast option", "services/netd/stack/api/inet/send.c",
     "    // NetInetApplyBroadcast logged a failure, which only a fault can cause.\n    oserr = NetInetApplyBroadcast(inet, record);",
     "    oserr = OS_EOK;",
     ["inet_test"]),
    ("link events swapped", "services/netd/stack/core/lifecycle.c",
     "__LinkIsUp(&updated) ? NET_INTERFACE_EVENT_LINK_UP : NET_INTERFACE_EVENT_LINK_DOWN",
     "__LinkIsUp(&updated) ? NET_INTERFACE_EVENT_LINK_DOWN : NET_INTERFACE_EVENT_LINK_UP",
     ["stack_lifecycle_test"]),
    ("link up without carrier", "services/netd/stack/core/lifecycle.c",
     "entry->Binding.CarrierUp &&\n",
     "",
     ["stack_lifecycle_test"]),
    ("link event without a change", "services/netd/stack/core/lifecycle.c",
     "if (__LinkIsUp(entry) == __LinkIsUp(&updated)) {\n        return;\n    }\n",
     "",
     ["stack_lifecycle_test"]),
    ("interface without the broadcast route", "services/netd/stack/core/lifecycle.c",
     "    return NetRouteTableAdd(core->Routes, &route);",
     "    return OS_EOK;",
     ["stack_lifecycle_test", "udp_test"]),
    ("interface kept without its broadcast route", "services/netd/stack/core/lifecycle.c",
     "        removeOserr = NetInterfaceTableRemove(core->Interfaces, &ref);",
     "        removeOserr = OS_EOK;",
     ["stack_lifecycle_test"]),
    ("DHCP without the BROADCAST flag", "services/netd/ifconfig/dhcp/message.c",
     "if (message->ReplyMode == NET_DHCP_REPLY_BROADCAST) {",
     "if (false) {",
     ["dhcp_client_test"]),
    ("DHCP secs always zero", "services/netd/ifconfig/dhcp/client.c",
     "message.Seconds = (uint16_t)(seconds > __MAX_SECONDS ? __MAX_SECONDS : seconds);",
     "message.Seconds = (uint16_t)(seconds & 0);",
     ["dhcp_client_test"]),
    ("DHCP retransmission without jitter", "services/netd/ifconfig/dhcp/client.c",
     "return seconds * NET_DHCP_NANOSECONDS_PER_SECOND - __JITTER_MILLISECONDS * __NANOSECONDS_PER_MILLISECOND +\n           __RandomMilliseconds(client, 2 * __JITTER_MILLISECONDS);",
     "return seconds * NET_DHCP_NANOSECONDS_PER_SECOND;",
     ["dhcp_client_test"]),
    ("DHCP without the start delay", "services/netd/ifconfig/dhcp/client.c",
     "__StartTimer(client, now + __RandomMilliseconds(client, __START_DELAY_MILLISECONDS));",
     "__StartTimer(client, now);",
     ["dhcp_client_test"]),
    ("DHCP leaves the interface down", "services/netd/ifconfig/ifconfig.c",
     "NetControlSetAdminState(ifconfig->Control, &entry->Self, true);",
     "NetControlSetAdminState(ifconfig->Control, &entry->Self, false);",
     ["dhcp_test"]),
    ("DHCP takes any transaction ID", "services/netd/ifconfig/dhcp/client.c",
     "if (sourcePort != NET_DHCP_SERVER_PORT || reply->TransactionId != client->TransactionId) {",
     "if (sourcePort != NET_DHCP_SERVER_PORT) {",
     ["dhcp_client_test"]),
    ("DHCP takes any link address", "services/netd/ifconfig/dhcp/client.c",
     "return memcmp(reply->LinkAddress, mac, NET_MAC_SIZE) == 0;",
     "return true;",
     ["dhcp_client_test"]),
    ("DHCP takes any source port", "services/netd/ifconfig/dhcp/client.c",
     "if (sourcePort != NET_DHCP_SERVER_PORT || reply->TransactionId != client->TransactionId) {",
     "if (reply->TransactionId != client->TransactionId) {",
     ["dhcp_client_test"]),
    ("DHCP takes a reply from another server in REQUESTING", "services/netd/ifconfig/dhcp/client.c",
     "if (reply->Server.Family != NET_FAMILY_NONE && !NetAddressEquals(&reply->Server, &client->OfferServer)) {",
     "if (false) {",
     ["dhcp_client_test"]),
    ("DHCP REQUESTING never gives up", "services/netd/ifconfig/dhcp/client.c",
     "if (client->Sends >= __REQUEST_ATTEMPTS) {",
     "if (false) {",
     ["dhcp_client_test"]),
    ("DHCP lease counted from the ACK", "services/netd/ifconfig/dhcp/client.c",
     "oserr = NetDhcpMakeLease(reply, client->RequestStart, &lease);",
     "oserr = NetDhcpMakeLease(reply, now, &lease);",
     ["dhcp_client_test"]),
    ("DHCP infinite lease taken as finite", "services/netd/ifconfig/dhcp/lease.c",
     "if (reply->LeaseSeconds == NET_DHCP_INFINITE_LEASE) {",
     "if (false) {",
     ["dhcp_client_test"]),
    ("DHCP subnet mask that is not a prefix", "services/netd/ifconfig/dhcp/lease.c",
     "if (prefix == 0 || value != 0) {\n        return OS_EPROTOCOL;",
     "if (prefix == 0) {\n        return OS_EPROTOCOL;",
     ["dhcp_client_test"]),
    ("DHCP all-zero subnet mask", "services/netd/ifconfig/dhcp/lease.c",
     "if (prefix == 0 || value != 0) {\n        return OS_EPROTOCOL;",
     "if (value != 0) {\n        return OS_EPROTOCOL;",
     ["dhcp_client_test"]),
    ("DHCP without the default route", "services/netd/ifconfig/dhcp.c",
     "if (lease->Router.Family != NET_FAMILY_NONE) {",
     "if (false) {",
     ["dhcp_test"]),
    ("DHCP renewal does not extend the lifetimes", "services/netd/ifconfig/dhcp.c",
     "        oserr = NetControlSetAddressLifetimes(\n            dhcp->Control,\n            &slot->AddressRef,\n            lease->ExpiresAt,\n            lease->ExpiresAt\n        );",
     "        (void)dhcp;\n        oserr = slot->AddressRef.Generation != 0 ? OS_EOK : OS_ENOENT;",
     ["dhcp_test"]),
    ("DHCP renews by broadcast", "services/netd/ifconfig/dhcp/client.c",
     "            *destinationOut = client->Lease.Server;\n",
     "",
     ["dhcp_client_test"]),
    ("DHCP renews before the minimum wait", "services/netd/ifconfig/dhcp/client.c",
     "if (wait < __MINIMUM_RENEW_WAIT) {",
     "if (false) {",
     ["dhcp_client_test"]),
    ("DHCP keeps a lease past its end", "services/netd/ifconfig/dhcp/client.c",
     "if (now >= client->Lease.ExpiresAt) {",
     "if (false) {",
     ["dhcp_client_test"]),
    ("DHCP ignores a NAK in RENEWING", "services/netd/ifconfig/dhcp/client.c",
     "client->Stats->NaksReceived++;\n                __LoseLease(client, now);",
     "client->Stats->NaksReceived++;",
     ["dhcp_client_test"]),
    ("DHCP keeps the address when the subnet route fails", "services/netd/ifconfig/dhcp.c",
     "__IPV4_ARGS(&lease->Address), oserr);\n        __RemoveAddress(dhcp, &addressRef);\n",
     "__IPV4_ARGS(&lease->Address), oserr);\n",
     ["dhcp_test"]),
    ("DHCP keeps the subnet route and address when the default route fails", "services/netd/ifconfig/dhcp.c",
     "            __RemoveRoute(dhcp, &subnet, \"subnet route\");\n            __RemoveAddress(dhcp, &addressRef);\n",
     "",
     ["dhcp_test"]),
    ("DHCP keeps the configuration when only the prefix changed", "services/netd/ifconfig/dhcp/client.c",
     "client->Lease.PrefixLength == lease->PrefixLength &&\n           ",
     "",
     ["dhcp_client_test"]),
    ("DHCP keeps the timer of a removed interface", "services/netd/ifconfig/dhcp.c",
     "    NetDhcpClientStop(&slot->Client);\n    __ClearSlot(slot);",
     "    __ClearSlot(slot);",
     ["dhcp_test"]),
    ("packet copy check ignores overlapping destination", "services/netd/stack/base/packet/packet.c",
     "if (__RangesOverlap(destination, destinationLength, storage->Data, storage->Capacity)) {",
     "if (false) {",
     ["packet_test", "inet_test"]),
    ("wrapped receive span repeats the start of the payload", "services/netd/stack/api/inet/receive.c",
     "offset += (uint32_t)spans[i].length;",
     "offset += 0;",
     ["inet_test"]),
    ("receive check ignores the receive pipe buffer", "services/netd/stack/api/inet/receive.c",
     "            record->Receive.Stream->buffer,\n            record->Receive.Capacity",
     "            record,\n            sizeof(*record)",
     ["inet_test"]),
)

# Every test and the production sources it needs.
TESTS = {
    "ring_test": BASE_SOURCES,
    "slot_gate_test": BASE_SOURCES,
    "index_list_test": BASE_SOURCES,
    "command_test": BASE_SOURCES,
    "bridge_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "bridge_thread_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "stack_shutdown_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "stack_lifecycle_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "packet_test": BASE_SOURCES,
    "cursor_checksum_test": BASE_SOURCES,
    "frame_test": BASE_SOURCES,
    "ethernet_test": BASE_SOURCES + LINK_SOURCES,
    "neighbor_test": NEIGHBOR_SOURCES,
    "transport_ports_test": PORT_SOURCES,
    "interface_route_test": BASE_SOURCES,
    "output_test": BASE_SOURCES,
    "timer_scheduler_test": BASE_SOURCES,
    "operation_test": BASE_SOURCES,
    "lifecycle_thread_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "operation_output_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "ipv4_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES + PROTOCOL_SOURCES,
    "udp_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES + PROTOCOL_SOURCES,
    "inet_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES + PROTOCOL_SOURCES,
    "dhcp_client_test": DHCP_CLIENT_SOURCES,
    "dhcp_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES + PROTOCOL_SOURCES + IFCONFIG_SOURCES,
    "control_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES + PROTOCOL_SOURCES,
}

NETD = ROOT / "services/netd"

# The directories each directory of netd may include headers from, besides its
# own. The packet stack is in stack/, and a lower layer of it never includes a
# higher one. From the bottom: types and util, then packet, then link and
# tables (which do not include each other), then output (the output engine and
# the neighbor cache), then the protocol module interface, then ipv4,
# operations and bridge, then core (the stack object), and runtime on top.
# transport holds the port tables of UDP and TCP, which need only types and
# util. udp is a protocol module like ipv4, and also uses the ICMP module of
# ipv4 and the port table of transport. inet, the Internet sockets, sits on
# top of udp and the operation engine. dhcp, the DHCP client, configures the
# interfaces and sends and receives through udp. control is the interface
# through which interface configuration reaches the stack. It needs only the
# protocol module interface.
#
# inet/inet.h is the interface of the Internet sockets for the socket manager.
# It has a rule of its own, so sockets can include it and nothing else of the
# stack, and it includes nothing of netd itself.
#
# The protocol module interface is one header, core/module.h. It has a rule of
# its own, so ipv4 and operations can include it without the rest of core.
# core does not include operations. The operation engine is a module that
# whoever needs it adds through the module services.
#
# adapters/session is the session core and knows nothing about the registry.
# adapters/registry knows nothing about the stack. runtime is the only stack
# directory that names the protocol modules, and with bridge the only one that
# includes the registry. sockets is the socket manager, which reaches the
# stack only through inet/inet.h. "." stands for the files in the netd
# directory itself (main.c).
# The packet stack is grouped into layers under stack/:
#   base      (types, util, packet)
#   routing   (tables, output)
#   wire      (link, bridge)
#   core      (the stack object)
#   protocols (ipv4, udp, transport)
#   api       (inet, operations, control)
# A lower stack layer never includes a higher one.
STACK_LAYERS = ("base", "routing", "wire", "core", "protocols", "api")

MODULE_HEADER = "stack/core/module.h"
INET_HEADER = "stack/api/inet/inet.h"
CONTROL_HEADER = "stack/api/control/control.h"
UDP_HEADER = "stack/protocols/udp/udp.h"
PACKET_HEADER = "stack/base/packet/packet.h"


def stack(*names):
    """Return the rule entries of the named stack directories."""
    return [f"stack/{name}" for name in names]


INCLUDE_RULES = {
    "stack/base/types": [],
    "stack/base/util": [],
    PACKET_HEADER: stack("base/types", "base/util"),
    "stack/base/packet": stack("base/types", "base/util") + [PACKET_HEADER],
    "stack/routing/tables": stack("base/types", "base/util", "base/packet") + [PACKET_HEADER],
    "stack/routing/output": stack("base/types", "base/util", "base/packet", "routing/tables") + [PACKET_HEADER],
    "stack/wire/link": stack("base/types", "base/util", "base/packet") + [PACKET_HEADER],
    "stack/wire/bridge": stack("base/types", "base/util", "base/packet", "routing/tables") +
                         [PACKET_HEADER, "adapters/registry"],
    MODULE_HEADER: stack("base/types", "base/util", "base/packet", "wire/link",
                         "routing/tables", "routing/output") + [PACKET_HEADER],
    "stack/core": stack("base/types", "base/util", "base/packet", "wire/link",
                        "routing/tables", "routing/output", "wire/bridge") + [PACKET_HEADER, MODULE_HEADER],
    "stack/protocols/ipv4": stack("base/types", "base/util", "base/packet", "wire/link",
                                  "routing/tables", "routing/output") + [PACKET_HEADER, MODULE_HEADER],
    "stack/protocols/transport": stack("base/types", "base/util"),
    UDP_HEADER: stack("base/types", "base/util", "base/packet", "routing/tables", "routing/output",
                      "protocols/ipv4", "protocols/transport") + [PACKET_HEADER, MODULE_HEADER],
    "stack/protocols/udp": stack("base/types", "base/util", "base/packet", "routing/tables", "routing/output",
                                 "protocols/ipv4", "protocols/transport") + [PACKET_HEADER, MODULE_HEADER, UDP_HEADER],
    INET_HEADER: [],
    "stack/api/inet": stack("base/types", "base/util", "base/packet", "routing/tables", "routing/output",
                            "protocols/ipv4", "protocols/transport", "protocols/udp", "api/operations") +
                      [PACKET_HEADER, MODULE_HEADER, UDP_HEADER, INET_HEADER],
    "stack/api/operations": stack("base/types", "base/util", "base/packet", "routing/tables") +
                            [PACKET_HEADER, MODULE_HEADER],
    CONTROL_HEADER: [MODULE_HEADER],
    "stack/api/control": [MODULE_HEADER, CONTROL_HEADER],
    "runtime": stack("base/types", "base/util", "base/packet", "wire/link", "routing/tables", "routing/output",
                     "protocols/ipv4", "protocols/udp", "api/operations", "api/inet",
                     "api/control", "wire/bridge", "core") +
               [PACKET_HEADER, MODULE_HEADER, UDP_HEADER, INET_HEADER, CONTROL_HEADER,
                "ifconfig", "adapters/registry"],
    "ifconfig/dhcp": stack("base/types"),
    "ifconfig": stack("base/types") + ["ifconfig/dhcp", CONTROL_HEADER, UDP_HEADER, PACKET_HEADER],
    "sockets": [INET_HEADER],
    "adapters/session": [],
    "adapters/registry": ["adapters/session"],
    ".": ["adapters/registry", "runtime", "sockets"],
}

INCLUDE_PATTERN = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.MULTILINE)


def rule_directory(path):
    """Return the entry of INCLUDE_RULES that a netd file belongs to.

    path is relative to netd. A file that has an entry of its own belongs to
    that entry. Otherwise the longest entry that is a parent of the file wins,
    so sockets/domains/local.c belongs to sockets and stack/core/core.c to
    stack/core. A file in the netd directory itself belongs to ".".
    """
    if path in INCLUDE_RULES:
        return path
    parent = Path(path).parent
    while parent.as_posix() != ".":
        if parent.as_posix() in INCLUDE_RULES:
            return parent.as_posix()
        parent = parent.parent
    return "."


def netd_includes(source):
    """Return the netd files that source includes, and the ones it cannot find.

    The first list holds paths relative to netd. The second holds quoted
    includes that name a directory but resolve to no file, which is what a
    moved header leaves behind. A quoted include without a directory is a
    generated protocol header and is not checked.
    """
    found = []
    missing = []
    for name in INCLUDE_PATTERN.findall(source.read_text()):
        for base in (source.parent, NETD):
            target = (base / name).resolve()
            if target.is_file() and target.is_relative_to(NETD):
                found.append(target.relative_to(NETD).as_posix())
                break
        else:
            if "/" in name:
                missing.append(name)
    return found, missing


def check_include_rules():
    """Fail if a netd source includes a header it may not, or one that is gone."""
    errors = []
    sources = sorted(path for path in NETD.rglob("*.[ch]"))
    for source in sources:
        name = source.relative_to(NETD).as_posix()
        directory = rule_directory(name)
        if directory == "." and "/" in name:
            errors.append(f"{name} is in a directory without an include rule")
            continue
        found, missing = netd_includes(source)
        for target in missing:
            errors.append(f"{name} includes {target}, which does not exist")
        for target in found:
            target_directory = rule_directory(target)
            if target_directory != directory and target_directory not in INCLUDE_RULES[directory]:
                errors.append(f"{name} must not include {target}")
            if name.startswith("stack/") and target.startswith("stack/"):
                src_layer = name.split("/")[1]
                dst_layer = target.split("/")[1]
                if src_layer not in STACK_LAYERS or dst_layer not in STACK_LAYERS:
                    errors.append(f"{name} -> {target}: unknown stack layer")
                elif STACK_LAYERS.index(dst_layer) > STACK_LAYERS.index(src_layer):
                    errors.append(f"{name} includes higher stack layer {target}")
    if errors:
        sys.exit("include rules broken:\n  " + "\n  ".join(errors))
    print("include_rules: ok")


# The functions that change the interface, address and route tables. Only the
# tables themselves, the stack worker (core) and the control module call them.
# Everything else that configures an interface goes through control/control.h,
# so one place decides what reaches the tables.
TABLE_WRITERS = ("NetAddressTableAdd", "NetAddressTableRemove", "NetAddressTableSetLifetimes",
                 "NetRouteTableAdd", "NetRouteTableRemove", "NetInterfaceTableSetAdminState")
TABLE_WRITER_PATTERN = re.compile(r"\b(" + "|".join(TABLE_WRITERS) + r")\s*\(")
TABLE_WRITER_DIRECTORIES = ("stack/routing/tables", "stack/core", "stack/api/control")


def check_table_writers():
    """Fail if a netd source outside TABLE_WRITER_DIRECTORIES writes a table."""
    errors = []
    for source in sorted(NETD.rglob("*.[ch]")):
        name = source.relative_to(NETD).as_posix()
        if any(name.startswith(directory + "/") for directory in TABLE_WRITER_DIRECTORIES):
            continue
        for number, line in enumerate(source.read_text().splitlines(), start=1):
            match = TABLE_WRITER_PATTERN.search(line)
            if match:
                errors.append(f"{name}:{number} calls {match.group(1)}")
    if errors:
        sys.exit("tables written outside the stack:\n  " + "\n  ".join(errors))
    print("table_writers: ok")


def generate_protocols(directory):
    """Generate the gracht headers that the adapter headers include."""
    protocols = Path(directory) / "protocols"
    if protocols.exists():
        return protocols
    protocols.mkdir()
    parser = ROOT / "librt/libgracht/generator/parser.py"
    subprocess.run(["python3", str(parser), "--service", str(ROOT / "protocols/contracts/netadapter.gr"),
                    "--out", str(protocols), "--lang-c", "--server"], check=True)
    subprocess.run(["python3", str(parser), "--service", str(ROOT / "protocols/process.gr"),
                    "--out", str(protocols), "--lang-c"], check=True)
    return protocols


def build(name, sources, directory, sanitizers, replacements=None):
    """Compile a test and return its executable.

    replacements maps a production source to the file that is compiled in its
    place. The directory of the original is searched for quoted includes, so
    the copy finds the headers next to the original.
    """
    replacements = replacements or {}
    executable = Path(directory) / name
    command = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L",
               "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
               "-fsanitize=" + sanitizers, "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
               "-DSERVICEAPI=", "-DSERVICEABI=", "-DNET_CORE_TEST_HOOKS"]
    # testing/net/include comes first, so its ddk/utils.h replaces the one of
    # the DDK. The other DDK headers the sources use (ddk/byteorder.h) build
    # on the host as they are.
    includes = ["testing/net/include", "testing/include", "testing/net",
                "services/netd", "services/netd/stack", "librt/libos/include", "librt/libddk/include", "librt/libds/include"]
    if sanitizers == "thread":
        # The C library mutexes are invisible to ThreadSanitizer, so tests that
        # run under it use wrappers around pthread.
        includes.insert(0, "testing/net/tsan")
    if name in NEEDS_PROTOCOL:
        includes += ["testing", "librt/libgracht/include"]
        command += ["-isystem", str(generate_protocols(directory))]
    command += ["-pthread"]
    for source in replacements:
        command += ["-iquote", str((ROOT / source).parent)]
    for include in includes:
        command.append("-I" + str(ROOT / include))
    # Sources of the C library are compiled on their own, without the check
    # for unused functions that the code of netd gets, since they keep a few
    # for debugging (streambuffer_dump).
    for source in [source for source in sources if source.startswith("librt/")]:
        target = Path(directory) / (Path(source).stem + ".o")
        subprocess.run(command + ["-Wno-unused-function", "-c", str(ROOT / source), "-o", str(target)], check=True)
        command.append(str(target))
    command.append(str(ROOT / f"testing/net/{name}.c"))
    command += [str(replacements.get(source, ROOT / source)) for source in sources if not source.startswith("librt/")]
    command += shlex.split(os.environ.get("NET_CORE_TEST_CFLAGS", ""))
    command += ["-o", str(executable)]
    subprocess.run(command, check=True)
    return executable


def build_and_run(name, sources, directory, sanitizers):
    executable = build(name, sources, directory, sanitizers)
    subprocess.run([str(executable)], check=True)


def check_mutations(directory, sanitizers):
    """Fail if a mutation of MUTATIONS leaves every one of its tests passing."""
    mutated = Path(directory) / "mutated"
    mutated.mkdir(exist_ok=True)
    for name, source, before, after, tests in MUTATIONS:
        text = (ROOT / source).read_text()
        if text.count(before) != 1:
            sys.exit(f"mutation {name!r}: the text to replace appears {text.count(before)} times in {source}")
        copy = mutated / Path(source).name
        copy.write_text(text.replace(before, after))
        failed = False
        for test in tests:
            if source not in TESTS[test]:
                sys.exit(f"mutation {name!r}: {test} does not compile {source}")
            executable = build(test, TESTS[test], directory, sanitizers, {source: copy})
            completed = subprocess.run([str(executable)], capture_output=True)
            if completed.returncode != 0:
                failed = True
                break
        if not failed:
            sys.exit(f"mutation {name!r} was not caught by {', '.join(tests)}")
        print(f"mutation rejected: {name}", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*")
    parser.add_argument("--tsan", action="store_true")
    parser.add_argument("--ubsan", action="store_true",
                        help="UBSan only. The allocator of ASan hides alignment faults of objects.")
    parser.add_argument("--mutation-check", action="store_true",
                        help="Also check that every mutation of MUTATIONS makes one of its tests fail.")
    arguments = parser.parse_args()

    selected = arguments.tests or list(TESTS)
    unknown = [name for name in selected if name not in TESTS]
    if unknown:
        sys.exit("unknown test: " + ", ".join(unknown))

    check_include_rules()
    check_table_writers()

    sanitizers = "thread" if arguments.tsan else "undefined" if arguments.ubsan else "address,undefined"
    with tempfile.TemporaryDirectory(prefix="net-core-test-") as directory:
        for name in selected:
            if not (ROOT / f"testing/net/{name}.c").exists():
                continue
            build_and_run(name, TESTS[name], directory, sanitizers)
        if arguments.mutation_check:
            check_mutations(directory, sanitizers)


if __name__ == "__main__":
    main()
