/**
 * Host test of the transport of one port in adapters/registry/transport.c. The
 * Gracht client and its descriptor are models. The generated client functions and
 * the session core are the production code. The requests come from a counter, so a
 * test can have more of them than a session ever makes at once.
 */
#include "session-private.h"

static oserr_t NextRequest(NetAdapterSession_t* adapter, uint64_t now, const NetAdapterRequest_t** requestOut);
#define NetAdapterNextRequest NextRequest
#include "transport.c"
#undef NetAdapterNextRequest
#include "log_capture.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define CLIENT_IOD 71

static int                 g_clientModel;
static struct AdapterEntry g_entry;

// The requests that are left, and the ones that were sent. g_failSend makes every
// send fail.
static NetAdapterRequest_t g_request;
static unsigned            g_requestsLeft, g_requestsSent;
static bool                g_failSend;
static oserr_t NextRequest(NetAdapterSession_t* adapter, uint64_t now, const NetAdapterRequest_t** requestOut)
{
    assert(adapter == g_entry.Adapter && now == g_entry.Now);
    if (!g_requestsLeft) return OS_ENOENT;
    --g_requestsLeft;
    *requestOut = &g_request;
    return OS_EOK;
}

// The inbox of the client. g_waitError ends the next read with an error. A read can
// be the one that completes the pending control request.
static unsigned g_inbox, g_reads;
static int      g_waitError;
static bool     g_replyArrives, g_replyIsThere;
int gracht_client_wait_message(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags)
{
    // The read must not wait, and it takes whatever message is next.
    assert(client == (gracht_client_t*)&g_clientModel && context == NULL && flags == 0);
    ++g_reads;
    if (g_waitError) {
        errno = g_waitError;
        return -1;
    }
    assert(g_inbox);
    --g_inbox;
    if (g_replyArrives) g_replyIsThere = true;
    return 0;
}
static int g_ioctlStatus;
int ioctl(int iod, int request, ...)
{
    va_list arguments;

    assert(iod == CLIENT_IOD && request == FIONREAD);
    va_start(arguments, request);
    *va_arg(arguments, int*) = (int)g_inbox * 40;
    va_end(arguments);
    return g_ioctlStatus;
}

// What the generated functions need from libgracht. The reply to GET_INFO cannot be
// read, which is enough to see that it was looked at.
static char g_messageMemory[8192];
int gracht_client_get_buffer(gracht_client_t* client, gracht_buffer_t* buffer)
{
    memset(buffer, 0, sizeof(*buffer));
    buffer->data = g_messageMemory;
    buffer->limit = sizeof(g_messageMemory);
    return 0;
}
int gracht_client_invoke(gracht_client_t* client, struct gracht_message_context* context, struct gracht_buffer* message)
{
    if (g_failSend) return -1;
    ++g_requestsSent;
    return 0;
}
int gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context)
{
    return g_replyIsThere ? GRACHT_MESSAGE_COMPLETED : GRACHT_MESSAGE_INPROGRESS;
}
int gracht_client_get_status_buffer(gracht_client_t* client, struct gracht_message_context* context,
                                    struct gracht_buffer* buffer)
{
    return GRACHT_MESSAGE_ERROR;
}
int gracht_client_status_finalize(gracht_client_t* client, struct gracht_buffer* buffer) { return 0; }
int gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context) { return 0; }

static void Reset(void)
{
    NetAdapterConfig_t config;

    NetAdapterConfigInitializeDefault(&config);
    memset(&g_entry, 0, sizeof(g_entry));
    g_entry = (struct AdapterEntry){ .State = ADAPTER_ENTRY_ATTACHED, .Device = 1, .Driver = 2,
                                     .Endpoint = CLIENT_IOD, .Client = (gracht_client_t*)&g_clientModel };
    assert(NetAdapterCreate(1, 2, 0, &config, NULL, &g_entry.Adapter) == OS_EOK);
    memset(&g_request, 0, sizeof(g_request));
    g_request.Operation = SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID;
    g_requestsLeft = g_requestsSent = g_inbox = g_reads = 0;
    g_waitError = g_ioctlStatus = 0;
    g_failSend = g_replyArrives = g_replyIsThere = false;
    NetAdapterTestLogReset();
}

static void Free(void)
{
    g_entry.Adapter->State = NET_ADAPTER_CLOSED;
    assert(NetAdapterDestroy(&g_entry.Adapter) == OS_EOK);
}

// The budget ends one visit after 16 requests. The rest goes out in the next one.
static void TestRequestBudget(void)
{
    Reset();
    g_requestsLeft = 17;
    assert(NetAdapterTransportSendRequests(&g_entry, 1000) && g_requestsSent == 16);
    assert(!NetAdapterTransportSendRequests(&g_entry, 1001) && g_requestsSent == 17);
    assert(!NetAdapterTransportSendRequests(&g_entry, 1002) && g_requestsSent == 17);
    // Requests are sent, and no message is read for them.
    assert(!g_reads);

    // A send that fails does not end the visit.
    g_failSend = true;
    g_requestsLeft = 2;
    assert(!NetAdapterTransportSendRequests(&g_entry, 1003) && !g_requestsLeft);
    Free();
}

// Sends a number of requests of one operation for a port.
static void SendRequests(struct AdapterEntry* entry, uint8_t operation, unsigned count, bool fail)
{
    g_request.Operation = operation;
    g_failSend = fail;
    g_requestsLeft = count;
    (void)NetAdapterTransportSendRequests(entry, 1000);
    assert(!g_requestsLeft);
}

// The first send that fails gives one warning, and the first one that works again
// gives one line. Nothing is logged in between, also in later visits.
static void TestFailedSendsAreLoggedOnce(void)
{
    Reset();
    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 3, false);
    assert(NetAdapterTestLogCount("WARN") == 0 && NetAdapterTestLogCount("DEBUG") == 0);

    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_DRAIN_ID, 1, true);
    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 4, true);
    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_GET_COUNTERS_ID, 2, true);
    assert(NetAdapterTestLogCount("WARN") == 1 && NetAdapterTestLogCount("DEBUG") == 0);
    // The line is about the send that failed first.
    assert(NetAdapterTestLogContains("NET-ADAPTER: device 1 port 0: sending request 14 failed: -1, "
                                     "failed requests are sent again"));

    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 3, false);
    assert(NetAdapterTestLogCount("WARN") == 1 && NetAdapterTestLogCount("DEBUG") == 1);
    assert(NetAdapterTestLogContains("NET-ADAPTER: device 1 port 0: sending works again after 7 failed sends"));

    // The next failure is news again, and its count starts at zero.
    NetAdapterTestLogReset();
    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 2, true);
    assert(NetAdapterTestLogCount("WARN") == 1 && NetAdapterTestLogContains("sending request 13 failed: -1"));
    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 1, false);
    assert(NetAdapterTestLogCount("WARN") == 1 && NetAdapterTestLogCount("DEBUG") == 1);
    assert(NetAdapterTestLogContains("sending works again after 2 failed sends"));
    Free();
}

// OPEN hands the values of the request to the driver, with each pool in its place.
static void TestOpenCarriesTheRequest(void)
{
    gracht_buffer_t            message = { .data = g_messageMemory, .index = GRACHT_MESSAGE_HEADER_SIZE };
    struct ctt_netadapter_pool pool;

    Reset();
    g_request.Device = 7;
    g_request.Port = 3;
    g_request.Value = CTT_NETADAPTER_FEATURE_RX_CHECKSUM;
    g_request.Mtu = 1400;
    g_request.TxPool.slot_count = 32;
    g_request.RxPool.slot_count = 128;
    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_OPEN_ID, 1, false);
    assert(g_requestsSent == 1 && g_entry.AwaitReply);
    message.limit = sizeof(g_messageMemory);
    assert(deserialize_uint32(&message) == 7 && deserialize_uint32(&message) == 3);
    assert(deserialize_uint64(&message) == CTT_NETADAPTER_FEATURE_RX_CHECKSUM);
    assert(deserialize_uint32(&message) == 1400);
    assert(deserialize_uint32(&message) == (CTT_NETADAPTER_RX_FILTER_UNICAST | CTT_NETADAPTER_RX_FILTER_BROADCAST));
    deserialize_ctt_netadapter_pool(&message, &pool);
    assert(pool.slot_count == 32);
    deserialize_ctt_netadapter_pool(&message, &pool);
    assert(pool.slot_count == 128);
    Free();
}

// Two ports of one device fail and recover on their own.
static void TestPortsFailApart(void)
{
    struct AdapterEntry second;

    Reset();
    second = g_entry;
    second.Port = 1;
    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 3, true);
    SendRequests(&second, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 1, false);
    assert(NetAdapterTestLogCount("WARN") == 1 && NetAdapterTestLogCount("DEBUG") == 0);
    SendRequests(&second, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 2, true);
    assert(NetAdapterTestLogCount("WARN") == 2 && NetAdapterTestLogContains("device 1 port 1: sending request 13"));

    SendRequests(&g_entry, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 1, false);
    assert(NetAdapterTestLogCount("DEBUG") == 1);
    assert(NetAdapterTestLogContains("port 0: sending works again after 3 failed sends"));
    SendRequests(&second, SERVICE_CTT_NETADAPTER_ACKNOWLEDGE_ID, 1, false);
    assert(NetAdapterTestLogCount("DEBUG") == 2);
    assert(NetAdapterTestLogContains("port 1: sending works again after 2 failed sends"));
    Free();
}

// One call reads one message and sends nothing, also when more is there.
static void TestOneMessageAtATime(void)
{
    Reset();
    assert(!NetAdapterTransportHasMessage(&g_entry));
    g_inbox = 3;
    g_requestsLeft = 5;
    for (unsigned left = 3; left > 0; --left) {
        assert(NetAdapterTransportHasMessage(&g_entry));
        NetAdapterTransportReadMessage(&g_entry, 2000 + left);
        assert(g_inbox == left - 1 && g_entry.Now == 2000 + left);
    }
    assert(!NetAdapterTransportHasMessage(&g_entry) && g_reads == 3 && !g_requestsSent);

    // A client that cannot be asked has no message, and that is logged. The log
    // stand-in repeats a line that production writes only once.
    g_inbox = 1;
    g_ioctlStatus = -1;
    assert(!NetAdapterTransportHasMessage(&g_entry) && NetAdapterTestLogCount("WARN") == 1);
    Free();
}

// The reply to the control request goes to the session with the message that brought
// it. The reply of this model cannot be read, which fails the session.
static void TestReplyFollowsItsMessage(void)
{
    Reset();
    g_entry.AwaitReply = true;
    g_entry.Operation = SERVICE_CTT_NETADAPTER_GET_INFO_ID;
    g_inbox = 3;
    NetAdapterTransportReadMessage(&g_entry, 1000);
    assert(g_entry.AwaitReply && g_entry.Adapter->State == NET_ADAPTER_INFO);
    g_replyArrives = true;
    NetAdapterTransportReadMessage(&g_entry, 1000);
    assert(!g_entry.AwaitReply && g_entry.Adapter->State == NET_ADAPTER_FAILED && g_inbox == 1);
    assert(NetAdapterTestLogContains("the reply to request"));
    Free();
}

// Only a broken connection closes the session. Every other failed read changes
// nothing.
static void TestFailedReads(void)
{
    static const int harmless[] = { ENODATA, EPROTO, ENOENT, EALREADY, EBUSY };

    Reset();
    for (unsigned i = 0; i < sizeof(harmless) / sizeof(harmless[0]); ++i) {
        g_waitError = harmless[i];
        NetAdapterTransportReadMessage(&g_entry, 1000);
        assert(!g_entry.Adapter->Intent.CloseRequested && NetAdapterTestLogCount("WARN") == 0);
    }
    g_waitError = EPIPE;
    NetAdapterTransportReadMessage(&g_entry, 1000);
    assert(g_entry.Adapter->Intent.CloseRequested && NetAdapterTestLogCount("WARN") == 1);
    // An error of an earlier call does not count for a message that was read.
    Free();
    Reset();
    errno = EPIPE;
    g_inbox = 1;
    NetAdapterTransportReadMessage(&g_entry, 1000);
    assert(!g_entry.Adapter->Intent.CloseRequested);
    Free();
}

int main(void)
{
    TestRequestBudget();
    TestFailedSendsAreLoggedOnce();
    TestOpenCarriesTheRequest();
    TestPortsFailApart();
    TestOneMessageAtATime();
    TestReplyFollowsItsMessage();
    TestFailedReads();
    puts("adapter registry transport: PASS (request budget, failed sends, open, one message at a time, replies, failed reads)");
    return 0;
}
