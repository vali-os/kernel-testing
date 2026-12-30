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
 * The guest side of the UDP socket test (testing/net/udp_boot.py). It is a
 * service of test images only, built when VALI_NET_TESTS is on. The runner
 * gives the guest 10.0.2.15/24 through the DHCP client of netd. The echo
 * socket is bound to the wildcard, so it may be bound before the lease, and
 * the runner only sends to it once the guest answers ARP for 10.0.2.15. The
 * connected socket connects after the echoes, so the address is there by
 * then.
 *
 * 1. An unconnected socket is bound to 0.0.0.0:7. Every datagram it gets must
 *    come from 10.0.2.2 port 50007 (UDP_HOST_PORT), and is sent back to its
 *    source with sendto, until the host sends UDP_DONE.
 * 2. A second socket is connected to 10.0.2.2:9000 and sends UDP_CONNECTED
 *    and its own port with send, without an address.
 * 3. getsockname and getpeername are checked on both sockets.
 * 4. A third socket sends UDP_REFUSED to 255.255.255.255:9001 and to the
 *    subnet broadcast 10.0.2.255:9001 without SO_BROADCAST. A send returns
 *    before netd takes the datagram, so the refusal shows up in SO_ERROR as
 *    EACCES, which the guest polls for. It then sets SO_BROADCAST, reads it
 *    back and sends UDP_BROADCAST to both addresses, which the runner checks.
 *
 * The runner reads the lines that start with "NETTEST UDP" on the serial
 * console. They are logged as warnings and errors, which reach the console
 * in every build.
 */

#include <ddk/service/service.h>
#include <errno.h>
// internet.h declares struct in_addr, which bits.h uses.
#include <inet/internet.h>
#include <inet/bits.h>
#include <io.h>
#include <os/services/lookup.h>
#include <os/syslog.h>
#include <stdio.h>
#include <string.h>
#include <threads.h>

#define UDP_ECHO_PORT      7
#define UDP_HOST_PORT      50007
#define UDP_CONNECTED_PORT 9000
#define UDP_BROADCAST_PORT 9001
#define UDP_DONE           "NETTEST-UDP-DONE"
#define UDP_CONNECTED      "NETTEST-UDP-CONNECTED"
#define UDP_REFUSED        "NETTEST-UDP-REFUSED"
#define UDP_BROADCAST      "NETTEST-UDP-BROADCAST"

// How often, and how far apart, the guest looks at SO_ERROR for the refusal
// of a broadcast: for up to a second.
#define ERROR_ATTEMPTS         20
#define ERROR_POLL_NANOSECONDS 50000000

// netd connects AF_INET sockets to the stack after its socket service is up,
// so the first sockets may be refused for a short while.
#define SOCKET_ATTEMPTS        100
#define SOCKET_RETRY_NANOSECONDS 100000000

static const uint8_t g_guestAddress[4] = { 10, 0, 2, 15 };
static const uint8_t g_hostAddress[4] = { 10, 0, 2, 2 };
static const uint8_t g_limitedBroadcast[4] = { 255, 255, 255, 255 };
static const uint8_t g_subnetBroadcast[4] = { 10, 0, 2, 255 };

#define CHECK(condition) do { \
    if (!(condition)) { \
        ERROR("NETTEST UDP FAIL line %d: %s (errno %d)", __LINE__, #condition, errno); \
        return -1; \
    } \
} while (0)

static struct sockaddr_in
__Address(
    _In_ const uint8_t* address,
    _In_ uint16_t       port)
{
    struct sockaddr_in result;

    memset(&result, 0, sizeof(result));
    result.sin_len = sizeof(result);
    result.sin_family = AF_INET;
    result.sin_port = htons(port);
    memcpy(&result.sin_addr, address, 4);
    return result;
}

// Tells if address is the AF_INET address of the given bytes and port.
static int
__IsAddress(
    _In_ const struct sockaddr_in* address,
    _In_ socklen_t                 length,
    _In_ const uint8_t*            bytes,
    _In_ uint16_t                  port)
{
    return length == sizeof(*address) && address->sin_family == AF_INET &&
           ntohs(address->sin_port) == port && memcmp(&address->sin_addr, bytes, 4) == 0;
}

static int
__OpenSocket(void)
{
    int attempt;
    int iod;

    for (attempt = 0; attempt < SOCKET_ATTEMPTS; attempt++) {
        iod = socket(AF_INET, SOCK_DGRAM, 0);
        if (iod >= 0) {
            return iod;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = SOCKET_RETRY_NANOSECONDS }, NULL);
    }
    return -1;
}

// Step 1. Echoes datagrams until the host says it is done.
static int
__Echo(
    _In_ int iod)
{
    static const uint8_t any[4] = { 0, 0, 0, 0 };
    struct sockaddr_in   local = __Address(any, UDP_ECHO_PORT);
    struct sockaddr_in   source;
    struct sockaddr_in   name;
    socklen_t            length;
    uint8_t              buffer[2048];
    intmax_t             count;
    int                  echoed = 0;

    CHECK(bind(iod, (struct sockaddr*)&local, sizeof(local)) == 0);
    length = sizeof(name);
    CHECK(getsockname(iod, (struct sockaddr*)&name, &length) == 0);
    CHECK(__IsAddress(&name, length, any, UDP_ECHO_PORT));
    length = sizeof(name);
    CHECK(getpeername(iod, (struct sockaddr*)&name, &length) == -1 && errno == ENOTCONN);
    WARNING("NETTEST UDP READY on port %d", UDP_ECHO_PORT);

    for (;;) {
        length = sizeof(source);
        count = recvfrom(iod, buffer, sizeof(buffer), 0, (struct sockaddr*)&source, &length);
        CHECK(count >= 0);
        CHECK(__IsAddress(&source, length, g_hostAddress, UDP_HOST_PORT));
        if (count == sizeof(UDP_DONE) - 1 && memcmp(buffer, UDP_DONE, (size_t)count) == 0) {
            break;
        }
        CHECK(sendto(iod, buffer, (size_t)count, 0, (struct sockaddr*)&source, length) == count);
        echoed++;
    }
    WARNING("NETTEST UDP PASS echo of %d datagrams", echoed);
    return 0;
}

// Step 2. Sends from a connected socket without an address.
static int
__SendConnected(
    _In_ int iod)
{
    struct sockaddr_in peer = __Address(g_hostAddress, UDP_CONNECTED_PORT);
    struct sockaddr_in name;
    socklen_t          length;
    char               message[64];
    int                size;

    CHECK(connect(iod, (struct sockaddr*)&peer, sizeof(peer)) == 0);
    length = sizeof(name);
    CHECK(getpeername(iod, (struct sockaddr*)&name, &length) == 0);
    CHECK(__IsAddress(&name, length, g_hostAddress, UDP_CONNECTED_PORT));

    // The connect bound the socket to the source address of the route and an
    // ephemeral port.
    length = sizeof(name);
    CHECK(getsockname(iod, (struct sockaddr*)&name, &length) == 0);
    CHECK(length == sizeof(name) && name.sin_family == AF_INET && name.sin_port != 0);
    CHECK(memcmp(&name.sin_addr, g_guestAddress, 4) == 0);

    size = snprintf(message, sizeof(message), "%s %u", UDP_CONNECTED, ntohs(name.sin_port));
    CHECK(size > 0 && (size_t)size < sizeof(message));
    CHECK(send(iod, message, (size_t)size, 0) == size);
    WARNING("NETTEST UDP PASS connected send from port %u", ntohs(name.sin_port));
    return 0;
}

// Waits until the last datagram of a socket left an error in SO_ERROR, for up
// to a second, and returns it, or 0 if none came.
static int
__WaitForError(
    _In_ int iod)
{
    socklen_t length;
    int       error;
    int       attempt;

    for (attempt = 0; attempt < ERROR_ATTEMPTS; attempt++) {
        length = sizeof(error);
        error = 0;
        if (getsockopt(iod, SOL_SOCKET, SO_ERROR, &error, &length) != 0) {
            return -1;
        }
        if (error != 0) {
            return error;
        }
        thrd_sleep(&(struct timespec) { .tv_nsec = ERROR_POLL_NANOSECONDS }, NULL);
    }
    return 0;
}

// Step 4. Broadcasts are refused without SO_BROADCAST and sent with it.
static int
__SendBroadcasts(
    _In_ int iod)
{
    const uint8_t*     targets[2] = { g_limitedBroadcast, g_subnetBroadcast };
    struct sockaddr_in target;
    socklen_t          length;
    int                value;
    int                i;

    length = sizeof(value);
    value = -1;
    CHECK(getsockopt(iod, SOL_SOCKET, SO_BROADCAST, &value, &length) == 0);
    CHECK(length == sizeof(value) && value == 0);
    for (i = 0; i < 2; i++) {
        target = __Address(targets[i], UDP_BROADCAST_PORT);
        CHECK(sendto(iod, UDP_REFUSED, sizeof(UDP_REFUSED) - 1, 0, (struct sockaddr*)&target, sizeof(target)) ==
              (intmax_t)(sizeof(UDP_REFUSED) - 1));
        CHECK(__WaitForError(iod) == EACCES);
    }

    value = 1;
    CHECK(setsockopt(iod, SOL_SOCKET, SO_BROADCAST, &value, sizeof(value)) == 0);
    length = sizeof(value);
    value = -1;
    CHECK(getsockopt(iod, SOL_SOCKET, SO_BROADCAST, &value, &length) == 0);
    CHECK(length == sizeof(value) && value == 1);
    for (i = 0; i < 2; i++) {
        target = __Address(targets[i], UDP_BROADCAST_PORT);
        CHECK(sendto(iod, UDP_BROADCAST, sizeof(UDP_BROADCAST) - 1, 0, (struct sockaddr*)&target, sizeof(target)) ==
              (intmax_t)(sizeof(UDP_BROADCAST) - 1));
    }
    CHECK(__WaitForError(iod) == 0);
    WARNING("NETTEST UDP PASS broadcasts refused without SO_BROADCAST and sent with it");
    return 0;
}

static int
__RunTests(
    _In_ void* context)
{
    int echo;
    int connected;
    int broadcast;
    int status;

    (void)context;
    WARNING("NETTEST UDP START");
    if (OSServiceWaitForNet(10000) != OS_EOK) {
        ERROR("NETTEST UDP FAIL the network service is not available");
        return -1;
    }

    echo = __OpenSocket();
    connected = __OpenSocket();
    broadcast = __OpenSocket();
    if (echo < 0 || connected < 0 || broadcast < 0) {
        ERROR("NETTEST UDP FAIL no AF_INET socket (errno %d)", errno);
        return -1;
    }

    status = __Echo(echo);
    if (status == 0) {
        status = __SendConnected(connected);
    }
    if (status == 0) {
        status = __SendBroadcasts(broadcast);
    }
    if (close(echo) != 0 || close(connected) != 0 || close(broadcast) != 0) {
        ERROR("NETTEST UDP FAIL closing the sockets (errno %d)", errno);
        status = -1;
    }
    if (status == 0) {
        WARNING("NETTEST UDP ALL PASS");
    }
    return status;
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* options)
{
    thrd_t thread;

    (void)options;
    if (thrd_create(&thread, __RunTests, NULL) != thrd_success) {
        ERROR("NETTEST UDP FAIL could not start the test thread");
        return;
    }
    // usched_job_detach is not implemented yet and always fails with ENOTSUP.
    // The thread runs to its end either way, so the failure is only noted.
    if (thrd_detach(thread) != thrd_success) {
        WARNING("NETTEST UDP the test thread could not be detached (errno %d)", errno);
    }
}
