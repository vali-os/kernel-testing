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
 *
 * Host tests of the network configuration service of netd
 * (services/netd/netconfig.c) and of the text of the ifconfig tool
 * (apps/ifconfig/format.c). The runtime is replaced by a function that returns
 * the interface of the test. The answer goes through the generated code of
 * protocols/netconfig.gr, as it does between netd and the tool.
 */

#include "net_test.h"
#include "runtime/runtime.h"
#include "../../apps/ifconfig/format.h"
#include <ddk/utils.h>
#include <sys_netconfig_service_server.h>

#define SECOND 1000000000ULL
#define NOW    (5000 * SECOND)

// The largest message of the IPC layer, and the part of it that is not the
// interface: the message header (12 bytes) and the result.
#define MAX_MESSAGE    GRACHT_DEFAULT_MESSAGE_SIZE
#define MESSAGE_HEADER 16

// The interface that the runtime returns, and its status.
static NetworkInterfaceInfo_t g_info;
static oserr_t                g_status;
static uint32_t               g_after;

// The last answer, as the client reads it.
static struct sys_netif_info g_answer;
static oserr_t               g_result;
static uint32_t              g_responses;
static int                   g_responseStatus;
static uint32_t              g_messageSize;

oserr_t
NetworkRuntimeNextInterface(uint32_t afterZone, NetworkInterfaceInfo_t* infoOut)
{
    g_after = afterZone;
    if (g_status == OS_EOK) {
        *infoOut = g_info;
    } else {
        // The service must not read what a failed call left behind.
        memset(infoOut, 0xA5, sizeof(*infoOut));
    }
    return g_status;
}

int
sys_netconfig_get_interface_response(struct gracht_message* message, oserr_t result, struct sys_netif_info* info)
{
    static uint8_t  bytes[MAX_MESSAGE];
    gracht_buffer_t out = { .data = (char*)bytes, .index = MESSAGE_HEADER, .limit = sizeof(bytes) };
    gracht_buffer_t in = { .data = (char*)bytes, .index = MESSAGE_HEADER };

    serialize_sys_netif_info(&out, info);
    CHECK(out.error == 0);
    g_messageSize = out.index;

    sys_netif_info_destroy(&g_answer);
    memset(&g_answer, 0, sizeof(g_answer));
    in.limit = out.index;
    deserialize_sys_netif_info(&in, &g_answer);
    CHECK(in.error == 0 && in.index == out.index);
    g_result = result;
    g_responses++;
    return g_responseStatus;
}

static void
Ask(uint32_t after)
{
    uint32_t before = g_responses;

    sys_netconfig_get_interface_invocation(NULL, after);
    CHECK(g_responses == before + 1 && g_after == after);
}

static NetAddress_t
V4(uint8_t last)
{
    return (NetAddress_t) { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 2, last } };
}

// An interface that runs with link and has no lease yet.
static void
SetInterface(void)
{
    memset(&g_info, 0, sizeof(g_info));
    g_status = OS_EOK;
    g_info.Time = NOW;
    g_info.Interface.ZoneId = 3;
    g_info.Interface.Config = (NetInterfaceConfig_t) {
        .Kind = NET_INTERFACE_KIND_ADAPTER, .Device = 12, .Port = 1, .Mtu = 1500,
        .Mac = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 }, .Framing = NET_LINK_FRAMING_ETHERNET
    };
    g_info.Interface.AdminUp = true;
    g_info.Interface.Binding = (NetInterfaceBinding_t) {
        .InstanceId = 7, .Generation = 2, .CarrierUp = true, .AdapterState = NET_INTERFACE_ADAPTER_RUNNING
    };
    g_info.Config.Mode = NET_IFCONFIG_MODE_DHCP;
    g_info.Config.Dhcp.State = NET_DHCP_STATE_SELECTING;
}

static void
SetLease(void)
{
    NetDhcpLease_t* lease = &g_info.Config.Dhcp.Lease;

    g_info.Config.Dhcp.State = NET_DHCP_STATE_BOUND;
    lease->Address = V4(15);
    lease->PrefixLength = 24;
    lease->Router = V4(2);
    lease->DnsServers[0] = V4(3);
    lease->DnsServers[1] = V4(4);
    lease->DnsServerCount = 2;
    lease->ExpiresAt = NOW + 100 * SECOND + SECOND / 2;
}

static void
CheckText(const char* expected)
{
    char text[IFCONFIG_TEXT_SIZE];

    CHECK(IfconfigFormatInterface(&g_answer, text, sizeof(text)) == 0);
    if (strcmp(text, expected) != 0) {
        fprintf(stderr, "expected:\n%sgot:\n%s", expected, text);
        abort();
    }
}

/**
 * Tests.
 */

static bool
IsV4(const struct sys_netif_address* address, uint8_t last)
{
    return address->family == SYS_NETIF_FAMILY_IPV4 && address->data_count == 4 &&
           memcmp(address->data, (uint8_t[4]) { 10, 0, 2, last }, 4) == 0;
}

// A status of the runtime reaches the client as it is, with an empty interface.
static void
TestErrorsAreAnswered(void)
{
    static const oserr_t               errors[] = { OS_ENOENT, OS_ENOTSUPPORTED, OS_EBUSY, OS_ETIMEOUT, OS_ENOTCONNECTED };
    static const struct sys_netif_info empty;
    uint32_t                           i;
    uint32_t                           lines;

    SetInterface();
    for (i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        g_status = errors[i];
        Ask(i);
        CHECK(g_result == errors[i] && memcmp(&g_answer, &empty, sizeof(empty)) == 0);
    }

    // An answer that cannot be sent is logged.
    lines = atomic_load(&NetTestErrorLines);
    g_responseStatus = -1;
    Ask(0);
    g_responseStatus = 0;
    CHECK(atomic_load(&NetTestErrorLines) == lines + 1);
}

static void
TestInterfaceWithoutLease(void)
{
    SetInterface();
    Ask(2);
    CHECK(g_result == OS_EOK && g_answer.id == 3 && g_answer.device == 12 && g_answer.port == 1);
    CHECK(g_answer.kind == SYS_NETIF_KIND_ETHERNET && g_answer.mtu == 1500 && g_answer.admin_up == 1);
    CHECK(g_answer.mac_count == 6 && memcmp(g_answer.mac, g_info.Interface.Config.Mac, 6) == 0);
    CHECK(g_answer.adapter == SYS_NETIF_ADAPTER_RUNNING && g_answer.link == SYS_NETIF_LINK_UP);
    CHECK(g_answer.mode == SYS_NETIF_MODE_DHCP && g_answer.dhcp == SYS_NETIF_DHCP_SEARCHING);
    CHECK(g_answer.address.family == SYS_NETIF_FAMILY_UNSET && g_answer.address.data_count == 0);
    CHECK(g_answer.router.family == SYS_NETIF_FAMILY_UNSET && g_answer.prefix_length == 0);
    CHECK(g_answer.dns_servers_count == 0 && g_answer.lease_seconds == 0);
    CheckText("device 12 port 1: Ethernet\n"
              "  hardware: 52:54:00:12:34:56\n"
              "  mtu:      1500\n"
              "  state:    up, adapter running, link up\n"
              "  config:   DHCP, searching\n"
              "  address:  none\n"
              "  router:   none\n"
              "  dns:      none\n"
              "  lease:    none\n");
}

static void
TestInterfaceWithLease(void)
{
    SetInterface();
    SetLease();
    Ask(0);
    CHECK(g_answer.dhcp == SYS_NETIF_DHCP_BOUND && IsV4(&g_answer.address, 15) && g_answer.prefix_length == 24);
    CHECK(IsV4(&g_answer.router, 2) && g_answer.dns_servers_count == 2);
    CHECK(IsV4(&g_answer.dns_servers[0], 3) && IsV4(&g_answer.dns_servers[1], 4));
    CHECK(g_answer.lease_seconds == 100);
    CheckText("device 12 port 1: Ethernet\n"
              "  hardware: 52:54:00:12:34:56\n"
              "  mtu:      1500\n"
              "  state:    up, adapter running, link up\n"
              "  config:   DHCP, bound\n"
              "  address:  10.0.2.15/24\n"
              "  router:   10.0.2.2\n"
              "  dns:      10.0.2.3 10.0.2.4\n"
              "  lease:    100 seconds left\n");

    // A lease without a router and without an end, on an interface that lost its
    // adapter.
    memset(&g_info.Config.Dhcp.Lease.Router, 0, sizeof(NetAddress_t));
    g_info.Config.Dhcp.Lease.DnsServerCount = 0;
    g_info.Config.Dhcp.Lease.ExpiresAt = NET_DHCP_TIME_NONE;
    memset(&g_info.Interface.Binding, 0, sizeof(g_info.Interface.Binding));
    Ask(0);
    CHECK(g_answer.lease_seconds == 0xFFFFFFFF && g_answer.adapter == SYS_NETIF_ADAPTER_ABSENT);
    CheckText("device 12 port 1: Ethernet\n"
              "  hardware: 52:54:00:12:34:56\n"
              "  mtu:      1500\n"
              "  state:    up, no adapter, link down\n"
              "  config:   DHCP, bound\n"
              "  address:  10.0.2.15/24\n"
              "  router:   none\n"
              "  dns:      none\n"
              "  lease:    without end\n");
}

// An interface whose setup failed.
static void
TestInterfaceWithoutConfiguration(void)
{
    SetInterface();
    g_info.Interface.AdminUp = false;
    memset(&g_info.Config, 0, sizeof(g_info.Config));
    Ask(0);
    CHECK(g_answer.mode == SYS_NETIF_MODE_NONE && g_answer.dhcp == SYS_NETIF_DHCP_IDLE);
    CheckText("device 12 port 1: Ethernet\n"
              "  hardware: 52:54:00:12:34:56\n"
              "  mtu:      1500\n"
              "  state:    down, adapter running, link up\n"
              "  config:   none\n"
              "  address:  none\n"
              "  router:   none\n"
              "  dns:      none\n"
              "  lease:    none\n");
}

static void
TestLeaseSeconds(void)
{
    SetInterface();
    SetLease();

    // The timer of the client has not run yet, so the lease is still there.
    g_info.Config.Dhcp.Lease.ExpiresAt = NOW - 1;
    Ask(0);
    CHECK(g_answer.lease_seconds == 0);

    g_info.Config.Dhcp.Lease.ExpiresAt = NOW + SECOND - 1;
    Ask(0);
    CHECK(g_answer.lease_seconds == 0);

    // A lease with an end never gets the value of one without.
    g_info.Config.Dhcp.Lease.ExpiresAt = NOW + 0xFFFFFFFFULL * SECOND;
    Ask(0);
    CHECK(g_answer.lease_seconds == 0xFFFFFFFE);
}

static void
TestStates(void)
{
    static const struct {
        enum NetDhcpState   State;
        enum sys_netif_dhcp Expected;
    } dhcp[] = {
        { NET_DHCP_STATE_NONE, SYS_NETIF_DHCP_IDLE },
        { NET_DHCP_STATE_INIT, SYS_NETIF_DHCP_IDLE },
        { NET_DHCP_STATE_SELECTING, SYS_NETIF_DHCP_SEARCHING },
        { NET_DHCP_STATE_REQUESTING, SYS_NETIF_DHCP_SEARCHING },
        { NET_DHCP_STATE_BOUND, SYS_NETIF_DHCP_BOUND },
        { NET_DHCP_STATE_RENEWING, SYS_NETIF_DHCP_RENEWING },
        { NET_DHCP_STATE_REBINDING, SYS_NETIF_DHCP_RENEWING },
        { NET_DHCP_STATE_REBOOTING, SYS_NETIF_DHCP_CHECKING }
    };
    static const struct {
        enum NetInterfaceAdapterState State;
        enum sys_netif_adapter        Expected;
    } adapter[] = {
        { NET_INTERFACE_ADAPTER_UNAVAILABLE, SYS_NETIF_ADAPTER_UNAVAILABLE },
        { NET_INTERFACE_ADAPTER_RUNNING, SYS_NETIF_ADAPTER_RUNNING },
        { NET_INTERFACE_ADAPTER_STOPPED, SYS_NETIF_ADAPTER_STOPPED },
        { NET_INTERFACE_ADAPTER_FAILED, SYS_NETIF_ADAPTER_FAILED }
    };
    uint32_t i;

    SetInterface();
    for (i = 0; i < sizeof(dhcp) / sizeof(dhcp[0]); i++) {
        g_info.Config.Dhcp.State = dhcp[i].State;
        Ask(0);
        CHECK(g_answer.dhcp == dhcp[i].Expected);
    }
    for (i = 0; i < sizeof(adapter) / sizeof(adapter[0]); i++) {
        g_info.Interface.Binding.AdapterState = adapter[i].State;
        Ask(0);
        CHECK(g_answer.adapter == adapter[i].Expected);
    }
}

// The largest answer: every address is an IPv6 address. It fits one message,
// and its text fits the buffer of the tool.
static void
TestLargestAnswer(void)
{
    NetDhcpLease_t* lease = &g_info.Config.Dhcp.Lease;
    NetAddress_t    address = { .Family = NET_FAMILY_IPV6 };
    uint32_t        i;

    for (i = 0; i < 16; i++) {
        address.Bytes[i] = (uint8_t)(0xF0 + i);
    }
    SetInterface();
    SetLease();
    lease->Address = address;
    lease->Router = address;
    for (i = 0; i < NET_DHCP_MAX_DNS_SERVERS; i++) {
        lease->DnsServers[i] = address;
    }
    lease->DnsServerCount = NET_DHCP_MAX_DNS_SERVERS;
    Ask(0);
    CHECK(g_answer.dns_servers_count == 3 && g_answer.dns_servers[2].data_count == 16);
    CHECK(g_messageSize < MAX_MESSAGE / 4);
#define V6 "f0f1:f2f3:f4f5:f6f7:f8f9:fafb:fcfd:feff"
    CheckText("device 12 port 1: Ethernet\n"
              "  hardware: 52:54:00:12:34:56\n"
              "  mtu:      1500\n"
              "  state:    up, adapter running, link up\n"
              "  config:   DHCP, bound\n"
              "  address:  " V6 "/24\n"
              "  router:   " V6 "\n"
              "  dns:      " V6 " " V6 " " V6 "\n"
              "  lease:    100 seconds left\n");
}

// The tool reads bytes that another process sent. It checks their count, and
// it never writes past its buffer.
static void
TestFormatChecksItsInput(void)
{
    char   text[IFCONFIG_TEXT_SIZE];
    size_t needed;
    size_t size;
    char*  small;

    SetInterface();
    SetLease();
    Ask(0);
    CHECK(IfconfigFormatInterface(&g_answer, text, sizeof(text)) == 0);
    needed = strlen(text) + 1;
    for (size = 1; size <= needed; size++) {
        small = malloc(size);
        CHECK(small != NULL);
        CHECK(IfconfigFormatInterface(&g_answer, small, size) == (size == needed ? 0 : -1));
        CHECK(strlen(small) == size - 1 && strncmp(small, text, size - 1) == 0);
        free(small);
    }

    g_answer.address.data = realloc(g_answer.address.data, 3);
    g_answer.address.data_count = 3;
    g_answer.router.family = SYS_NETIF_FAMILY_IPV6;
    CHECK(IfconfigFormatInterface(&g_answer, text, sizeof(text)) == 0);
    CHECK(strstr(text, "  address:  unknown/24\n  router:   unknown\n") != NULL);
}

int
main(void)
{
    TestErrorsAreAnswered();
    TestInterfaceWithoutLease();
    TestInterfaceWithLease();
    TestInterfaceWithoutConfiguration();
    TestLeaseSeconds();
    TestStates();
    TestLargestAnswer();
    TestFormatChecksItsInput();
    sys_netif_info_destroy(&g_answer);
    printf("netconfig_test: ok\n");
    return 0;
}
