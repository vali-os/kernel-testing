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
 * Host tests for the pure DHCPv4 client core (dhcp/client.h). Drives the core
 * directly with raw reply bytes, timestamps and mock callbacks, without a
 * packet stack, UDP socket or routing tables.
 */

#include "net_test.h"
#include "ifconfig/dhcp/client.h"

#define SECOND      1000000000ULL
#define MILLISECOND 1000000ULL

#define MAX_SENT    32
#define MAX_MESSAGE 512

// The fields of a BOOTP message, and the start of its options.
#define BOOTP_OP      0
#define BOOTP_HTYPE   1
#define BOOTP_HLEN    2
#define BOOTP_HOPS    3
#define BOOTP_XID     4
#define BOOTP_SECS    8
#define BOOTP_FLAGS   10
#define BOOTP_CIADDR  12
#define BOOTP_YIADDR  16
#define BOOTP_CHADDR  28
#define BOOTP_COOKIE  236
#define BOOTP_OPTIONS 240
#define BOOTP_SIZE    300

// Message types of option 53.
#define DISCOVER 1
#define OFFER    2
#define REQUEST  3
#define ACK      5
#define NAK      6

static const uint8_t g_mac[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 1 };
static const uint8_t g_broadcast[4] = { 255, 255, 255, 255 };
static const uint8_t g_unspecified[4] = { 0, 0, 0, 0 };
static const uint8_t g_server[4] = { 10, 0, 2, 2 };
static const uint8_t g_otherServer[4] = { 10, 0, 2, 3 };
static const uint8_t g_router[4] = { 10, 0, 2, 1 };
static const uint8_t g_offered[4] = { 10, 0, 2, 15 };
static const uint8_t g_mask[4] = { 255, 255, 255, 0 };
static const uint8_t g_cookie[4] = { 99, 130, 83, 99 };
static const uint8_t g_parameters[] = { 1, 3, 6, 51, 54, 58, 59 };

typedef struct SentMessage {
    NetAddress_t Destination;
    uint16_t     DestinationPort;
    uint8_t      Bytes[MAX_MESSAGE];
    uint32_t     Length;
    uint64_t     SentAt;
} SentMessage_t;

typedef struct Harness {
    NetDhcpClient_t         Client;
    NetDhcpStats_t          Stats;
    uint64_t                Now;
    uint32_t                Random;
    uint8_t                 Mac[NET_MAC_SIZE];

    bool                    TimerArmed;
    uint64_t                TimerDeadline;
    uint32_t                TimerStarts;
    uint32_t                TimerStops;

    SentMessage_t           Sent[MAX_SENT];
    uint32_t                SentCount;

    bool                    HasLease;
    NetDhcpLease_t          InstalledLease;
    uint32_t                InstallCount;
    uint32_t                ExtendCount;
    uint32_t                RemoveCount;

    // Optional fault injection.
    oserr_t                 SendStatus;
    oserr_t                 StartTimerStatus;
    oserr_t                 ApplyLeaseStatus;
    oserr_t                 LinkAddressStatus;
} Harness_t;

/**
 * Mock callbacks.
 */

static oserr_t
MockSend(
    _In_ void*               context,
    _In_ const NetAddress_t* destination,
    _In_ uint16_t            destinationPort,
    _In_ const uint8_t*      data,
    _In_ uint32_t            length,
    _In_ uint64_t            now)
{
    Harness_t*     h = context;
    SentMessage_t* msg;

    if (h->SendStatus != OS_EOK) {
        return h->SendStatus;
    }
    CHECK(h->SentCount < MAX_SENT && length <= MAX_MESSAGE);
    msg = &h->Sent[h->SentCount++];
    msg->Destination = *destination;
    msg->DestinationPort = destinationPort;
    memcpy(msg->Bytes, data, length);
    msg->Length = length;
    msg->SentAt = now;
    return OS_EOK;
}

static oserr_t
MockStartTimer(
    _In_ void*    context,
    _In_ uint64_t deadline)
{
    Harness_t* h = context;

    if (h->StartTimerStatus != OS_EOK) {
        h->TimerArmed = false;
        return h->StartTimerStatus;
    }
    h->TimerArmed = true;
    h->TimerDeadline = deadline;
    h->TimerStarts++;
    return OS_EOK;
}

static void
MockStopTimer(
    _In_ void* context)
{
    Harness_t* h = context;

    if (h->TimerArmed) {
        h->TimerArmed = false;
        h->TimerStops++;
    }
}

static oserr_t
MockApplyLease(
    _In_ void*                   context,
    _In_ const NetDhcpLease_t*   lease,
    _In_ enum NetDhcpLeaseAction action)
{
    Harness_t* h = context;

    if (h->ApplyLeaseStatus != OS_EOK) {
        return h->ApplyLeaseStatus;
    }
    if (action == NET_DHCP_LEASE_EXTEND) {
        CHECK(h->HasLease);
        h->InstalledLease = *lease;
        h->ExtendCount++;
    } else {
        CHECK(!h->HasLease);
        h->InstalledLease = *lease;
        h->HasLease = true;
        h->InstallCount++;
    }
    return OS_EOK;
}

static void
MockRemoveLease(
    _In_ void* context)
{
    Harness_t* h = context;

    if (h->HasLease) {
        h->HasLease = false;
        memset(&h->InstalledLease, 0, sizeof(h->InstalledLease));
        h->RemoveCount++;
    }
}

static uint32_t
MockRandom(
    _In_ void* context)
{
    Harness_t* h = context;

    return h->Random;
}

static oserr_t
MockGetLinkAddress(
    _In_  void*   context,
    _Out_ uint8_t macOut[NET_MAC_SIZE])
{
    Harness_t* h = context;

    if (h->LinkAddressStatus != OS_EOK) {
        return h->LinkAddressStatus;
    }
    memcpy(macOut, h->Mac, NET_MAC_SIZE);
    return OS_EOK;
}

static NetDhcpClientCallbacks_t
MakeCallbacks(Harness_t* h)
{
    NetDhcpClientCallbacks_t cb = {
        .Context = h,
        .Send = MockSend,
        .StartTimer = MockStartTimer,
        .StopTimer = MockStopTimer,
        .ApplyLease = MockApplyLease,
        .RemoveLease = MockRemoveLease,
        .Random = MockRandom,
        .GetLinkAddress = MockGetLinkAddress
    };
    return cb;
}

static void
InitHarness(Harness_t* h)
{
    NetDhcpClientCallbacks_t cb = MakeCallbacks(h);

    memset(h, 0, sizeof(*h));
    h->Now = 1000 * SECOND;
    h->Random = 1000;
    memcpy(h->Mac, g_mac, NET_MAC_SIZE);
    CHECK_OK(NetDhcpClientInit(&h->Client, &cb, &h->Stats));
}

// Advances the clock by nanoseconds, firing timers whenever they become due.
static void
Advance(Harness_t* h, uint64_t nanoseconds)
{
    uint64_t target = h->Now + nanoseconds;
    uint32_t guard = 0;

    while (h->TimerArmed && h->TimerDeadline <= target) {
        CHECK(++guard < 100);
        if (h->TimerDeadline > h->Now) {
            h->Now = h->TimerDeadline;
        }
        h->TimerArmed = false;
        NetDhcpClientOnTimer(&h->Client, h->Now);
    }
    h->Now = target;
}

/**
 * Byte helpers.
 */

static uint16_t
ReadBe16(const uint8_t* bytes)
{
    return (uint16_t)((bytes[0] << 8) | bytes[1]);
}

static uint32_t
ReadBe32(const uint8_t* bytes)
{
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) | bytes[3];
}

static void
WriteBe16(uint8_t* bytes, uint16_t value)
{
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)value;
}

static void
WriteBe32(uint8_t* bytes, uint32_t value)
{
    WriteBe16(bytes, (uint16_t)(value >> 16));
    WriteBe16(&bytes[2], (uint16_t)value);
}

static void
PutOption(uint8_t* bytes, uint32_t* position, uint8_t code, const uint8_t* value, uint8_t size)
{
    bytes[(*position)++] = code;
    bytes[(*position)++] = size;
    memcpy(&bytes[*position], value, size);
    *position += size;
}

typedef struct ReplySpec {
    uint8_t        Op;
    uint8_t        Type;
    uint32_t       Xid;
    uint8_t        YourAddress[4];
    uint8_t        LinkAddress[6];
    bool           BadCookie;
    const uint8_t* Server;
    const uint8_t* Mask;
    const uint8_t* Router;
    uint32_t       DnsCount;
    uint8_t        Dns[4][4];
    uint32_t       Lease;
    uint32_t       Renew;
    uint32_t       Rebind;
    const uint8_t* Extra;
    uint32_t       ExtraLength;
    bool           NoEnd;
    uint16_t       SourcePort;
} ReplySpec_t;

static ReplySpec_t
MakeReply(uint8_t type, uint32_t xid)
{
    ReplySpec_t reply;

    memset(&reply, 0, sizeof(reply));
    reply.Op = 2;
    reply.Type = type;
    reply.Xid = xid;
    memcpy(reply.YourAddress, g_offered, 4);
    memcpy(reply.LinkAddress, g_mac, 6);
    reply.Server = g_server;
    reply.Mask = g_mask;
    reply.Router = g_router;
    reply.DnsCount = 4;
    memcpy(reply.Dns[0], (uint8_t[4]) { 10, 0, 2, 3 }, 4);
    memcpy(reply.Dns[1], (uint8_t[4]) { 10, 0, 2, 4 }, 4);
    memcpy(reply.Dns[2], (uint8_t[4]) { 10, 0, 2, 5 }, 4);
    memcpy(reply.Dns[3], (uint8_t[4]) { 10, 0, 2, 6 }, 4);
    reply.Lease = 100;
    reply.SourcePort = NET_DHCP_SERVER_PORT;
    return reply;
}

static uint32_t
BuildReplyBytes(uint8_t* bootp, const ReplySpec_t* reply)
{
    uint32_t position = BOOTP_OPTIONS;
    uint8_t  value[4];
    uint32_t i;

    memset(bootp, 0, MAX_MESSAGE);
    bootp[BOOTP_OP] = reply->Op;
    bootp[BOOTP_HTYPE] = 1;
    bootp[BOOTP_HLEN] = 6;
    WriteBe32(&bootp[BOOTP_XID], reply->Xid);
    memcpy(&bootp[BOOTP_YIADDR], reply->YourAddress, 4);
    memcpy(&bootp[BOOTP_CHADDR], reply->LinkAddress, 6);
    memcpy(&bootp[BOOTP_COOKIE], g_cookie, 4);
    if (reply->BadCookie) {
        bootp[BOOTP_COOKIE + 3]++;
    }
    if (reply->Type != 0) {
        PutOption(bootp, &position, 53, &reply->Type, 1);
    }
    if (reply->Server != NULL) {
        PutOption(bootp, &position, 54, reply->Server, 4);
    }
    // Pad option between two options.
    bootp[position++] = 0;
    if (reply->Mask != NULL) {
        PutOption(bootp, &position, 1, reply->Mask, 4);
    }
    if (reply->Router != NULL) {
        PutOption(bootp, &position, 3, reply->Router, 4);
    }
    if (reply->DnsCount != 0) {
        bootp[position++] = 6;
        bootp[position++] = (uint8_t)(4 * reply->DnsCount);
        for (i = 0; i < reply->DnsCount; i++) {
            memcpy(&bootp[position], reply->Dns[i], 4);
            position += 4;
        }
    }
    if (reply->Lease != 0) {
        WriteBe32(value, reply->Lease);
        PutOption(bootp, &position, 51, value, 4);
    }
    if (reply->Renew != 0) {
        WriteBe32(value, reply->Renew);
        PutOption(bootp, &position, 58, value, 4);
    }
    if (reply->Rebind != 0) {
        WriteBe32(value, reply->Rebind);
        PutOption(bootp, &position, 59, value, 4);
    }
    // Unknown option skipped by parser.
    PutOption(bootp, &position, 15, (const uint8_t*)"lan", 3);
    if (reply->Extra != NULL) {
        memcpy(&bootp[position], reply->Extra, reply->ExtraLength);
        position += reply->ExtraLength;
    }
    if (!reply->NoEnd) {
        bootp[position++] = 255;
    }
    return position;
}

static void
DeliverReply(Harness_t* h, const ReplySpec_t* reply)
{
    uint8_t  bytes[MAX_MESSAGE];
    uint32_t length = BuildReplyBytes(bytes, reply);

    NetDhcpClientOnReply(&h->Client, h->Now, reply->SourcePort, bytes, length);
}

static const uint8_t*
FindOption(const uint8_t* bootp, uint8_t code, uint8_t* sizeOut)
{
    uint32_t position = BOOTP_OPTIONS;

    while (position < BOOTP_SIZE && bootp[position] != 255) {
        if (bootp[position] == 0) {
            position++;
            continue;
        }
        if (bootp[position] == code) {
            *sizeOut = bootp[position + 1];
            return &bootp[position + 2];
        }
        position += 2 + bootp[position + 1];
    }
    return NULL;
}

static void
CheckMessage(const SentMessage_t* msg, const uint8_t* expectedDestination, uint8_t type,
             uint32_t xid, bool broadcastFlag, const uint8_t* ciaddr)
{
    const uint8_t* bootp = msg->Bytes;
    const uint8_t* value;
    uint8_t        size;
    uint32_t       end;
    uint32_t       i;

    CHECK(msg->Destination.Family == NET_FAMILY_IPV4);
    CHECK(memcmp(msg->Destination.Bytes, expectedDestination, 4) == 0);
    CHECK(msg->DestinationPort == NET_DHCP_SERVER_PORT);
    CHECK(msg->Length == BOOTP_SIZE);

    CHECK(bootp[BOOTP_OP] == 1 && bootp[BOOTP_HTYPE] == 1 && bootp[BOOTP_HLEN] == 6 && bootp[BOOTP_HOPS] == 0);
    CHECK(ReadBe32(&bootp[BOOTP_XID]) == xid);
    CHECK(ReadBe16(&bootp[BOOTP_FLAGS]) == (broadcastFlag ? 0x8000 : 0));
    CHECK(memcmp(&bootp[BOOTP_CIADDR], ciaddr != NULL ? ciaddr : g_unspecified, 4) == 0);
    for (i = BOOTP_YIADDR; i < BOOTP_CHADDR; i++) {
        CHECK(bootp[i] == 0);
    }
    CHECK(memcmp(&bootp[BOOTP_CHADDR], g_mac, 6) == 0);
    for (i = BOOTP_CHADDR + 6; i < BOOTP_COOKIE; i++) {
        CHECK(bootp[i] == 0);
    }
    CHECK(memcmp(&bootp[BOOTP_COOKIE], g_cookie, 4) == 0);

    value = FindOption(bootp, 53, &size);
    CHECK(value != NULL && size == 1 && value[0] == type);
    value = FindOption(bootp, 55, &size);
    CHECK(value != NULL && size == sizeof(g_parameters) && memcmp(value, g_parameters, size) == 0);

    for (end = BOOTP_OPTIONS; end < BOOTP_SIZE && bootp[end] != 255; end += 2 + bootp[end + 1]) {
    }
    CHECK(end < BOOTP_SIZE);
    for (i = end + 1; i < BOOTP_SIZE; i++) {
        CHECK(bootp[i] == 0);
    }
}

static uint16_t
SecondsOf(const SentMessage_t* msg)
{
    return ReadBe16(&msg->Bytes[BOOTP_SECS]);
}

static void
RunToDiscover(Harness_t* h)
{
    NetDhcpClientOnLinkUp(&h->Client, h->Now);
    Advance(h, SECOND);
    CHECK(h->Client.State == NET_DHCP_STATE_SELECTING);
}

static void
RunToBound(Harness_t* h, ReplySpec_t* reply)
{
    reply->Type = OFFER;
    DeliverReply(h, reply);
    CHECK(h->Client.State == NET_DHCP_STATE_REQUESTING);
    reply->Type = ACK;
    DeliverReply(h, reply);
    CHECK(h->Client.State == NET_DHCP_STATE_BOUND);
    h->SentCount = 0;
}

/**
 * Tests.
 */

static void
TestInitAndStop(void)
{
    Harness_t                h;
    NetDhcpClientCallbacks_t cb;
    NetDhcpClientCallbacks_t bad;
    NetDhcpStats_t           stats;
    ReplySpec_t              reply;
    uint8_t                  bytes[MAX_MESSAGE];
    uint32_t                 length;

    InitHarness(&h);
    cb = MakeCallbacks(&h);

    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(NULL, &cb, &h.Stats));
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(&h.Client, NULL, &h.Stats));
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(&h.Client, &cb, NULL));
    bad = cb;
    bad.Send = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(&h.Client, &bad, &h.Stats));
    bad = cb;
    bad.StartTimer = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(&h.Client, &bad, &h.Stats));
    bad = cb;
    bad.StopTimer = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(&h.Client, &bad, &h.Stats));
    bad = cb;
    bad.ApplyLease = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(&h.Client, &bad, &h.Stats));
    bad = cb;
    bad.RemoveLease = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(&h.Client, &bad, &h.Stats));
    bad = cb;
    bad.Random = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(&h.Client, &bad, &h.Stats));
    bad = cb;
    bad.GetLinkAddress = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpClientInit(&h.Client, &bad, &h.Stats));

    // Stop cancels a pending timer and moves state to NONE.
    NetDhcpClientOnLinkUp(&h.Client, h.Now);
    CHECK(h.TimerArmed);
    NetDhcpClientStop(&h.Client);
    CHECK(!h.TimerArmed);
    CHECK(h.Client.State == NET_DHCP_STATE_NONE);

    // DropUnmatched classifies MALFORMED before NOT_OURS.
    memset(&stats, 0, sizeof(stats));
    reply = MakeReply(OFFER, 1000);
    length = BuildReplyBytes(bytes, &reply);
    NetDhcpClientDropUnmatched(&stats, bytes, length);
    CHECK(stats.Received == 1 && stats.Dropped[NET_DHCP_DROP_NOT_OURS] == 1);
    NetDhcpClientDropUnmatched(&stats, bytes, BOOTP_OPTIONS);
    CHECK(stats.Received == 2 && stats.Dropped[NET_DHCP_DROP_MALFORMED] == 1);
}

static void
TestDiscoverAndRetransmit(void)
{
    static const uint64_t delays[] = { 4, 8, 16, 32, 64, 64 };
    Harness_t             h;
    uint32_t              seconds = 0;
    uint32_t              i;
    uint8_t               size;

    InitHarness(&h);
    h.Random = 500;
    CHECK(h.Client.State == NET_DHCP_STATE_INIT);

    // Without link, nothing happens.
    Advance(&h, 10 * SECOND);
    CHECK(h.SentCount == 0 && !h.TimerArmed);

    // Link up schedules a start delay of Random % 1001 ms.
    NetDhcpClientOnLinkUp(&h.Client, h.Now);
    CHECK(h.TimerArmed && h.TimerDeadline == h.Now + 500 * MILLISECOND);
    Advance(&h, 499 * MILLISECOND);
    CHECK(h.SentCount == 0);
    Advance(&h, MILLISECOND);
    CHECK(h.SentCount == 1);
    CheckMessage(&h.Sent[0], g_broadcast, DISCOVER, 500, true, NULL);
    CHECK(FindOption(h.Sent[0].Bytes, 50, &size) == NULL && FindOption(h.Sent[0].Bytes, 54, &size) == NULL);
    CHECK(SecondsOf(&h.Sent[0]) == 0);
    CHECK(h.Client.State == NET_DHCP_STATE_SELECTING);
    CHECK(h.Stats.DiscoversSent == 1 && h.Stats.RequestsSent == 0);

    // Exponential backoff 4, 8, 16, 32, 64, 64 with Random=1000 (0 ms jitter).
    InitHarness(&h);
    RunToDiscover(&h);
    for (i = 0; i < sizeof(delays) / sizeof(delays[0]); i++) {
        Advance(&h, delays[i] * SECOND - 1);
        CHECK(h.SentCount == i + 1);
        Advance(&h, 1);
        CHECK(h.SentCount == i + 2);
        seconds += (uint32_t)delays[i];
        CheckMessage(&h.Sent[i + 1], g_broadcast, DISCOVER, 1000, true, NULL);
        CHECK(SecondsOf(&h.Sent[i + 1]) == seconds);
    }

    // Jitter: Random=0 subtracts 1s, Random=2000 adds 1s.
    InitHarness(&h);
    h.Random = 0;
    NetDhcpClientOnLinkUp(&h.Client, h.Now);
    Advance(&h, 0);
    CHECK(h.SentCount == 1);
    Advance(&h, 3 * SECOND - 1);
    CHECK(h.SentCount == 1);
    h.Random = 2000;
    Advance(&h, 1);
    CHECK(h.SentCount == 2);
    Advance(&h, 9 * SECOND - 1);
    CHECK(h.SentCount == 2);
    Advance(&h, 1);
    CHECK(h.SentCount == 3);
}

static void
TestOfferAndAck(void)
{
    Harness_t              h;
    ReplySpec_t            reply;
    NetDhcpInterfaceInfo_t info;
    const uint8_t*         value;
    uint8_t                size;
    uint64_t               requestTime;

    InitHarness(&h);
    RunToDiscover(&h);
    Advance(&h, 2 * SECOND);

    reply = MakeReply(OFFER, 1000);
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_REQUESTING);
    CHECK(h.SentCount == 2);
    CheckMessage(&h.Sent[1], g_broadcast, REQUEST, 1000, true, NULL);
    value = FindOption(h.Sent[1].Bytes, 50, &size);
    CHECK(value != NULL && size == 4 && memcmp(value, g_offered, 4) == 0);
    value = FindOption(h.Sent[1].Bytes, 54, &size);
    CHECK(value != NULL && size == 4 && memcmp(value, g_server, 4) == 0);
    CHECK(SecondsOf(&h.Sent[1]) == 2);
    requestTime = h.Now;
    CHECK(!h.HasLease);

    Advance(&h, SECOND);
    reply.Type = ACK;
    DeliverReply(&h, &reply);
    NetDhcpClientGetInfo(&h.Client, &info);
    CHECK(info.State == NET_DHCP_STATE_BOUND);
    CHECK(h.HasLease && h.InstallCount == 1 && h.ExtendCount == 0);
    CHECK(memcmp(info.Lease.Address.Bytes, g_offered, 4) == 0);
    CHECK(info.Lease.PrefixLength == 24);
    CHECK(memcmp(info.Lease.Server.Bytes, g_server, 4) == 0);
    CHECK(memcmp(info.Lease.Router.Bytes, g_router, 4) == 0);
    CHECK(info.Lease.DnsServerCount == 3 && info.Lease.DnsServers[2].Bytes[3] == 5);
    CHECK(info.Lease.RenewAt == requestTime + 50 * SECOND);
    CHECK(info.Lease.RebindAt == requestTime + 87 * SECOND);
    CHECK(info.Lease.ExpiresAt == requestTime + 100 * SECOND);
    CHECK(h.Stats.LeasesApplied == 1 && h.Stats.Accepted == 2);
}

static void
TestIgnoredReplies(void)
{
    static const uint8_t overrun[] = { 51, 8, 0, 0 };
    static const uint8_t wrongSize[] = { 53, 2, OFFER, 0 };
    static const uint8_t noType[] = { 53, 1, 9 };
    Harness_t            h;
    ReplySpec_t          reply;
    uint8_t              bytes[MAX_MESSAGE];

    InitHarness(&h);
    RunToDiscover(&h);

    // Not ours: xid, chaddr, source port, link address failure.
    reply = MakeReply(OFFER, 1001);
    DeliverReply(&h, &reply);
    reply = MakeReply(OFFER, 1000);
    reply.LinkAddress[5] ^= 0xFF;
    DeliverReply(&h, &reply);
    reply = MakeReply(OFFER, 1000);
    reply.SourcePort = 1067;
    DeliverReply(&h, &reply);
    h.LinkAddressStatus = OS_ENOENT;
    reply = MakeReply(OFFER, 1000);
    DeliverReply(&h, &reply);
    h.LinkAddressStatus = OS_EOK;
    CHECK(h.Stats.Dropped[NET_DHCP_DROP_NOT_OURS] == 4);

    // Malformed: op, cookie, no type, unknown type, wrong size, overrun, no end, truncated.
    reply = MakeReply(OFFER, 1000);
    reply.Op = 1;
    DeliverReply(&h, &reply);
    reply = MakeReply(OFFER, 1000);
    reply.BadCookie = true;
    DeliverReply(&h, &reply);
    reply = MakeReply(0, 1000);
    DeliverReply(&h, &reply);
    reply = MakeReply(0, 1000);
    reply.Extra = noType;
    reply.ExtraLength = sizeof(noType);
    DeliverReply(&h, &reply);
    reply = MakeReply(0, 1000);
    reply.Extra = wrongSize;
    reply.ExtraLength = sizeof(wrongSize);
    DeliverReply(&h, &reply);
    reply = MakeReply(OFFER, 1000);
    reply.Extra = overrun;
    reply.ExtraLength = sizeof(overrun);
    reply.NoEnd = true;
    DeliverReply(&h, &reply);
    reply = MakeReply(OFFER, 1000);
    reply.NoEnd = true;
    DeliverReply(&h, &reply);
    reply = MakeReply(OFFER, 1000);
    BuildReplyBytes(bytes, &reply);
    NetDhcpClientOnReply(&h.Client, h.Now, NET_DHCP_SERVER_PORT, bytes, BOOTP_OPTIONS);
    CHECK(h.Stats.Dropped[NET_DHCP_DROP_MALFORMED] == 8);

    // Unexpected in SELECTING: ACK and NAK.
    reply = MakeReply(ACK, 1000);
    DeliverReply(&h, &reply);
    reply = MakeReply(NAK, 1000);
    DeliverReply(&h, &reply);
    // Unusable offers: missing server, unspecified address.
    reply = MakeReply(OFFER, 1000);
    reply.Server = NULL;
    DeliverReply(&h, &reply);
    reply = MakeReply(OFFER, 1000);
    memcpy(reply.YourAddress, g_unspecified, 4);
    DeliverReply(&h, &reply);
    CHECK(h.Stats.Dropped[NET_DHCP_DROP_UNEXPECTED] == 2);
    CHECK(h.Stats.Dropped[NET_DHCP_DROP_UNUSABLE] == 2);
    CHECK(h.Stats.Received == 16 && h.Stats.Accepted == 0);

    // In REQUESTING: another server, OFFER, and unusable ACKs.
    reply = MakeReply(OFFER, 1000);
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_REQUESTING);

    reply = MakeReply(ACK, 1000);
    reply.Server = g_otherServer;
    DeliverReply(&h, &reply);
    reply = MakeReply(OFFER, 1000);
    DeliverReply(&h, &reply);
    CHECK(h.Stats.Dropped[NET_DHCP_DROP_UNEXPECTED] == 4);

    reply = MakeReply(ACK, 1000);
    reply.Lease = 0;
    DeliverReply(&h, &reply);
    reply = MakeReply(ACK, 1000);
    reply.Renew = 60;
    reply.Rebind = 50;
    DeliverReply(&h, &reply);
    reply = MakeReply(ACK, 1000);
    reply.Rebind = 101;
    DeliverReply(&h, &reply);
    reply = MakeReply(ACK, 1000);
    reply.Mask = (const uint8_t[4]) { 255, 0, 255, 0 };
    DeliverReply(&h, &reply);
    reply = MakeReply(ACK, 1000);
    reply.Mask = g_unspecified;
    DeliverReply(&h, &reply);
    reply = MakeReply(ACK, 1000);
    reply.Router = g_unspecified;
    DeliverReply(&h, &reply);
    CHECK(h.Stats.Dropped[NET_DHCP_DROP_UNUSABLE] == 8);
    CHECK(h.Client.State == NET_DHCP_STATE_REQUESTING && !h.HasLease);
}

static void
TestRequestingGivesUpAndNak(void)
{
    Harness_t   h;
    ReplySpec_t reply;

    InitHarness(&h);
    RunToDiscover(&h);
    reply = MakeReply(OFFER, 1000);
    DeliverReply(&h, &reply);
    Advance(&h, 4 * SECOND);
    Advance(&h, 8 * SECOND);
    Advance(&h, 16 * SECOND);
    CHECK(h.SentCount == 5);
    h.Random = 1234;
    Advance(&h, 32 * SECOND - 1);
    CHECK(h.SentCount == 5);
    Advance(&h, 1);
    CHECK(h.SentCount == 6 && h.Client.State == NET_DHCP_STATE_SELECTING);
    CheckMessage(&h.Sent[5], g_broadcast, DISCOVER, 1234, true, NULL);

    // NAK in REQUESTING restarts discovery immediately.
    reply = MakeReply(OFFER, 1234);
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_REQUESTING);
    h.Random = 77;
    reply.Type = NAK;
    reply.Lease = 0;
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_SELECTING && h.SentCount == 8);
    CheckMessage(&h.Sent[7], g_broadcast, DISCOVER, 77, true, NULL);
    CHECK(h.Stats.NaksReceived == 1);
}

static void
TestRenewRebindAndExpiry(void)
{
    static const uint8_t wideMask[4] = { 255, 255, 0, 0 };
    static const uint8_t moved[4] = { 10, 0, 2, 99 };
    Harness_t            h;
    ReplySpec_t          reply;
    uint64_t             rebindTime;

    InitHarness(&h);
    RunToDiscover(&h);
    reply = MakeReply(OFFER, 1000);
    RunToBound(&h, &reply);

    // T1 -> RENEWING unicast to Lease.Server. Half the remaining time (37s/2 = 18s)
    // is below the 60s minimum wait, so next timer is T2 directly.
    h.Random = 2222;
    Advance(&h, h.Client.Lease.RenewAt - h.Now);
    CHECK(h.Client.State == NET_DHCP_STATE_RENEWING && h.SentCount == 1);
    CheckMessage(&h.Sent[0], g_server, REQUEST, 2222, false, g_offered);
    CHECK(h.TimerArmed && h.TimerDeadline == h.Client.Lease.RebindAt);

    // T2 -> REBINDING broadcast.
    h.Random = 3333;
    Advance(&h, h.Client.Lease.RebindAt - h.Now - 1);
    CHECK(h.SentCount == 1);
    Advance(&h, 1);
    CHECK(h.Client.State == NET_DHCP_STATE_REBINDING && h.SentCount == 2);
    CheckMessage(&h.Sent[1], g_broadcast, REQUEST, 3333, false, g_offered);
    rebindTime = h.Now;

    // Renewal keeping address, prefix and router extends lifetimes without RemoveLease.
    Advance(&h, SECOND);
    reply = MakeReply(ACK, 3333);
    reply.Lease = 400;
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_BOUND);
    CHECK(h.Client.Lease.ExpiresAt == rebindTime + 400 * SECOND);
    CHECK(h.InstallCount == 1 && h.ExtendCount == 1 && h.RemoveCount == 0);

    // With a 400s lease, T1=200s and T2=350s (150s apart), so half is 75s (>= 60s).
    h.SentCount = 0;
    h.Random = 4444;
    Advance(&h, h.Client.Lease.RenewAt - h.Now);
    CHECK(h.Client.State == NET_DHCP_STATE_RENEWING && h.SentCount == 1);
    CHECK(h.TimerDeadline == h.Now + 75 * SECOND);

    // Renewal changing only prefix length replaces the lease (Remove + Install).
    reply = MakeReply(ACK, 4444);
    reply.Mask = wideMask;
    reply.Lease = 100;
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_BOUND && h.Client.Lease.PrefixLength == 16);
    CHECK(h.RemoveCount == 1 && h.InstallCount == 2 && h.ExtendCount == 1);

    // Renewal changing address replaces the lease.
    h.Random = 5555;
    Advance(&h, h.Client.Lease.RenewAt - h.Now);
    reply = MakeReply(ACK, 5555);
    memcpy(reply.YourAddress, moved, 4);
    reply.Lease = 100;
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_BOUND && memcmp(h.Client.Lease.Address.Bytes, moved, 4) == 0);
    CHECK(h.RemoveCount == 2 && h.InstallCount == 3);

    // Lease expiry removes the lease and restarts discovery immediately.
    h.Random = 6666;
    Advance(&h, h.Client.Lease.ExpiresAt - h.Now - 1);
    CHECK(h.Client.State == NET_DHCP_STATE_REBINDING && h.HasLease);
    h.SentCount = 0;
    Advance(&h, 1);
    CHECK(h.Client.State == NET_DHCP_STATE_SELECTING && !h.HasLease);
    CHECK(h.RemoveCount == 3 && h.Stats.LeasesLost == 1);
    CheckMessage(&h.Sent[0], g_broadcast, DISCOVER, 6666, true, NULL);

    // NAK in RENEWING removes the lease and restarts immediately.
    reply = MakeReply(OFFER, 6666);
    RunToBound(&h, &reply);
    Advance(&h, h.Client.Lease.RenewAt - h.Now);
    CHECK(h.Client.State == NET_DHCP_STATE_RENEWING);
    reply = MakeReply(NAK, 6666);
    reply.Lease = 0;
    h.SentCount = 0;
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_SELECTING && !h.HasLease);
    CHECK(h.Stats.LeasesLost == 2 && h.Stats.NaksReceived == 1);
    CHECK(h.SentCount == 1);
}

static void
TestSpecialLeasesAndFaults(void)
{
    Harness_t   h;
    ReplySpec_t reply;

    // Missing subnet mask falls back to classful prefix; missing router allowed;
    // infinite lease has NET_DHCP_TIME_NONE and disarms the timer.
    InitHarness(&h);
    RunToDiscover(&h);
    reply = MakeReply(OFFER, 1000);
    reply.Mask = NULL;
    reply.Router = NULL;
    reply.Lease = 0xFFFFFFFFU;
    RunToBound(&h, &reply);
    CHECK(h.Client.Lease.PrefixLength == 8);
    CHECK(h.Client.Lease.Router.Family == NET_FAMILY_NONE);
    CHECK(h.Client.Lease.RenewAt == NET_DHCP_TIME_NONE);
    CHECK(h.Client.Lease.RebindAt == NET_DHCP_TIME_NONE);
    CHECK(h.Client.Lease.ExpiresAt == NET_DHCP_TIME_NONE);
    CHECK(!h.TimerArmed);

    // Link down preserves a lease, and stops discovery without one.
    NetDhcpClientOnLinkDown(&h.Client);
    CHECK(h.Client.State == NET_DHCP_STATE_BOUND && h.HasLease);

    InitHarness(&h);
    RunToDiscover(&h);
    CHECK(h.TimerArmed);
    NetDhcpClientOnLinkDown(&h.Client);
    CHECK(h.Client.State == NET_DHCP_STATE_INIT && !h.TimerArmed);

    // Send failure counts SendsRefused; timer failure counts TimerFailures.
    InitHarness(&h);
    h.SendStatus = OS_EBUSY;
    RunToDiscover(&h);
    CHECK(h.Stats.SendsRefused == 1 && h.Stats.DiscoversSent == 0);
    h.SendStatus = OS_EOK;
    h.StartTimerStatus = OS_EBUSY;
    Advance(&h, 4 * SECOND);
    CHECK(h.Stats.DiscoversSent == 1 && h.Stats.TimerFailures == 1);

    // ApplyLease failure counts ConfigurationFailures and retries after 10s.
    InitHarness(&h);
    RunToDiscover(&h);
    h.ApplyLeaseStatus = OS_EBUSY;
    reply = MakeReply(OFFER, 1000);
    DeliverReply(&h, &reply);
    reply.Type = ACK;
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_INIT && h.Stats.ConfigurationFailures == 1);
    CHECK(h.TimerArmed && h.TimerDeadline == h.Now + 10 * SECOND);
    h.ApplyLeaseStatus = OS_EOK;
    h.SentCount = 0;
    Advance(&h, 10 * SECOND);
    CHECK(h.Client.State == NET_DHCP_STATE_SELECTING && h.SentCount == 1);

    // Extend failure removes the old lease and retries after 10s.
    reply = MakeReply(OFFER, 1000);
    RunToBound(&h, &reply);
    Advance(&h, h.Client.Lease.RenewAt - h.Now);
    h.ApplyLeaseStatus = OS_ENOENT;
    reply = MakeReply(ACK, 1000);
    DeliverReply(&h, &reply);
    CHECK(h.Client.State == NET_DHCP_STATE_INIT && !h.HasLease);
    CHECK(h.Stats.ConfigurationFailures == 2 && h.RemoveCount == 1);
    CHECK(h.TimerArmed && h.TimerDeadline == h.Now + 10 * SECOND);
}

int
main(void)
{
    TestInitAndStop();
    TestDiscoverAndRetransmit();
    TestOfferAndAck();
    TestIgnoredReplies();
    TestRequestingGivesUpAndNak();
    TestRenewRebindAndExpiry();
    TestSpecialLeasesAndFaults();
    printf("dhcp_client_test: ok\n");
    return 0;
}
