/**
 * Host test of the driver events in adapters/registry/client.c. The Gracht
 * client is only a pointer here, and the session core is the production code.
 * Creating and destroying a client runs against a model of the Gracht functions
 * and of an event set.
 */
#include "session-private.h"
#include "client.c"
#include <assert.h>
#include <stdio.h>

// The controller model of net_adapter_test.c answers the requests of a session.
#define main adapter_model_main
#include "net_adapter_test.c"
#undef main

// The steps of creating a client, in their order. g_failStep names the one that
// fails.
enum CreateStep { STEP_NONE, STEP_LINK, STEP_CLIENT, STEP_CONNECT, STEP_REGISTER, STEP_ADD };

#define EVENT_SET  70
#define CLIENT_IOD 71
static enum CreateStep g_failStep;
static int             g_link, g_client;
static bool            g_clientIsOpen;
static bool            g_isInSet;
static unsigned        g_setEvents;

int gracht_link_vali_create(struct gracht_link_vali** linkOut)
{
    if (g_failStep == STEP_LINK) return -1;
    *linkOut = (struct gracht_link_vali*)&g_link;
    return 0;
}
void gracht_link_vali_set_send_mode(struct gracht_link_vali* link, enum gracht_link_vali_send_mode mode)
{
    assert(mode == GRACHT_LINK_VALI_SEND_NO_WAIT);
}
void gracht_client_configuration_init(gracht_client_configuration_t* config) { memset(config, 0, sizeof(*config)); }
void gracht_client_configuration_set_link(gracht_client_configuration_t* config, struct gracht_link* link) { }
void gracht_client_configuration_set_context(gracht_client_configuration_t* config, void* context) { }
void gracht_client_configuration_set_max_msg_size(gracht_client_configuration_t* config, int size) { }
int gracht_client_create(gracht_client_configuration_t* config, gracht_client_t** clientOut)
{
    if (g_failStep == STEP_CLIENT) return -1;
    assert(!g_clientIsOpen);
    g_clientIsOpen = true;
    *clientOut = (gracht_client_t*)&g_client;
    return 0;
}
int gracht_client_connect(gracht_client_t* client) { return g_failStep == STEP_CONNECT ? -1 : 0; }
int ctt_netadapter_client_register(gracht_client_t* client, const struct ctt_netadapter_client_events* events)
{
    assert(events == &g_netadapterEvents);
    return g_failStep == STEP_REGISTER ? -1 : 0;
}
// A client is taken out of the event set before its descriptor is closed.
void gracht_client_shutdown(gracht_client_t* client)
{
    assert(client == (gracht_client_t*)&g_client && g_clientIsOpen && !g_isInSet);
    g_clientIsOpen = false;
}
gracht_conn_t gracht_client_iod(gracht_client_t* client) { return CLIENT_IOD; }

int ioset_ctrl(int set, int operation, int iod, struct ioset_event* event)
{
    assert(set == EVENT_SET);
    if (iod != CLIENT_IOD) return -1;
    if (operation == IOSET_DEL) {
        assert(g_isInSet);
        g_isInSet = false;
        return 0;
    }
    assert(operation == IOSET_ADD && !g_isInSet && event->data.iod == iod);
    if (g_failStep == STEP_ADD) return -1;
    g_isInSet = true;
    g_setEvents = event->events;
    return 0;
}

// The client of a port is in the event set of the worker from its creation until
// it is destroyed. A step that fails leaves neither a client nor an entry in the
// set.
static void TestClientAndEventSet(void)
{
    struct AdapterEntry entry = { .State = ADAPTER_ENTRY_WAITING_FOR_DRIVER, .Device = 1 };
    gracht_client_t*    client = NULL;

    for (g_failStep = STEP_LINK; g_failStep <= STEP_ADD; ++g_failStep) {
        assert(NetAdapterClientCreate(EVENT_SET, &entry, &client) != 0);
        assert(!g_clientIsOpen && !g_isInSet && client == NULL);
    }
    g_failStep = STEP_NONE;

    assert(NetAdapterClientCreate(EVENT_SET, &entry, &client) == 0);
    assert(g_clientIsOpen && g_isInSet && g_setEvents == (IOSETIN | IOSETLVT));
    NetAdapterClientDestroy(EVENT_SET, NULL);
    assert(g_clientIsOpen && g_isInSet);
    NetAdapterClientDestroy(EVENT_SET, client);
    assert(!g_clientIsOpen && !g_isInSet);
}

// A link change that the driver sends before its OPEN reply arrives while the entry
// does not know the session yet, so the event
// is dropped, which is normal and gives no warning. The session learns the link from
// its first poll. An event of another session is a warning once the port has one.
static void TestLinkChangeBeforeOpenIsApplied(void)
{
    struct Fake*          f = calloc(1, sizeof(*f));
    struct AdapterEntry   entry = { .State = ADAPTER_ENTRY_ATTACHED, .Device = 1, .Driver = 2 };
    gracht_client_t*      client = (gracht_client_t*)f;
    NetAdapterRequest_t   request;
    struct ctt_netadapter_session stale = { Session.id, Session.generation + 1 };
    struct ctt_netadapter_fault   fault = { .status = OS_EDEVFAULT };

    assert(f != NULL);
    Create(f);
    entry.Adapter = f->Adapter;
    entry.Client = client;
    assert(Next(f, &request) && request.Operation == OP(GET_INFO));
    Handle(f, &request);
    assert(Next(f, &request) && request.Operation == OP(OPEN));

    f->NewLink = (struct ctt_netadapter_link){ 2, CTT_NETADAPTER_LINK_STATUS_DOWN, CTT_NETADAPTER_DUPLEX_FULL, 0 };
    NetAdapterTestLogReset();
    for (int i = 0; i < 3; ++i) {
        g_netadapterEvents.link_changed(client, &entry, &Session, &f->NewLink);
    }
    assert(f->Adapter->Link.sequence == 0);
    assert(NetAdapterTestLogCount("WARN") == 0 && NetAdapterTestLogCount("DEBUG") == 0);
    assert(NetAdapterTestLogCount("TRACE") == 1);
    assert(NetAdapterTestLogContains("device 1 port 0: event 9 for session 10 generation 42 was dropped"));
    g_netadapterEvents.fault(client, &entry, &Session, &fault);
    assert(!f->Adapter->Intent.CloseRequested && NetAdapterTestLogCount("ERROR") == 0);

    // The transport applies the reply and then stores the identity.
    Handle(f, &request);
    entry.Session = f->Adapter->Session;
    assert(f->Adapter->Link.sequence == 1);
    Until(f, NET_ADAPTER_RUNNING);
    (void)Rest(f);
    assert(f->Adapter->Link.sequence == 2 && f->Adapter->Link.status == CTT_NETADAPTER_LINK_STATUS_DOWN);

    // From now on the events of the driver arrive.
    f->NewLink.sequence = 3;
    f->NewLink.status = CTT_NETADAPTER_LINK_STATUS_UP;
    g_netadapterEvents.link_changed(client, &entry, &Session, &f->NewLink);
    assert(f->Adapter->Link.sequence == 3 && NetAdapterTestLogCount("WARN") == 0);

    // The events dropped before must not hide the first one of another session.
    f->NewLink.sequence = 4;
    NetAdapterTestLogReset();
    for (int i = 0; i < 3; ++i) {
        g_netadapterEvents.link_changed(client, &entry, &stale, &f->NewLink);
    }
    assert(f->Adapter->Link.sequence == 3 && NetAdapterTestLogCount("WARN") == 1);
    assert(NetAdapterTestLogContains("event 9 for session 10 generation 43 was dropped, "
                                     "the port has session 10 generation 42"));
    Cleanup(f);
    free(f);
}

// The end of a drain hands its link and its fault to the session. The driver sent no
// other event about them.
static void TestDrainEndRepairsLostEvents(void)
{
    struct Fake*         f = calloc(1, sizeof(*f));
    struct AdapterEntry  entry = { .State = ADAPTER_ENTRY_ATTACHED, .Device = 1, .Driver = 2 };
    gracht_client_t*     client = (gracht_client_t*)f;
    NetAdapterRequest_t  request;
    NetAdapterEvent_t    end;

    assert(f != NULL);
    RunForDeadlines(f);
    entry.Adapter = f->Adapter;
    entry.Client = client;
    entry.Session = Session;
    for (unsigned i = 0; i < 2; ++i) {
        if (i == 0) f->NewLink = (struct ctt_netadapter_link){ .sequence = 2, .status = CTT_NETADAPTER_LINK_STATUS_DOWN };
        else f->Fault = OS_EDEVFAULT;
        request = CheckDue(f, f->Adapter->Drain.NextIdlePoll, OP(DRAIN));
        Handle(f, &request);
        end = Pop(f, 0);
        entry.Now = f->Now;
        g_netadapterEvents.drain_end(client, &entry, &Session, end.Id, end.Status, end.After, end.Through, end.Count,
                                     end.Highest, &end.Link, end.Fault, &end.Progress);
        assert(f->Adapter->Link.sequence == 2 && f->Adapter->Link.status == CTT_NETADAPTER_LINK_STATUS_DOWN);
        if (i == 0) (void)Rest(f);
    }
    assert(f->Adapter->Intent.CloseRequested && f->Adapter->LastError == OS_EDEVFAULT);
    Cleanup(f);
    free(f);
}

int main(void)
{
    struct AdapterEntry         entry = { .State = ADAPTER_ENTRY_ATTACHED, .Device = 1, .Driver = 2 };
    NetAdapterConfig_t          config;
    struct ctt_netadapter_fault fault = { .status = OS_EDEVFAULT };
    gracht_client_t*            client = (gracht_client_t*)&config;
    struct ctt_netadapter_session stale = { 1, 2 };

    NetAdapterConfigInitializeDefault(&config);
    assert(NetAdapterCreate(1, 2, 0, &config, NULL, &entry.Adapter) == OS_EOK);
    entry.Client = client;
    entry.Session = (struct ctt_netadapter_session){ 1, 1 };

    // A fault of an older session changes nothing.
    g_netadapterEvents.fault(client, &entry, &stale, &fault);
    assert(!entry.Adapter->Intent.CloseRequested && entry.Adapter->LastError == OS_EOK);

    // A fault of this session closes it and is its last error.
    g_netadapterEvents.fault(client, &entry, &entry.Session, &fault);
    assert(entry.Adapter->Intent.CloseRequested && entry.Adapter->LastError == OS_EDEVFAULT);

    entry.Adapter->State = NET_ADAPTER_CLOSED;
    assert(NetAdapterDestroy(&entry.Adapter) == OS_EOK);
    TestLinkChangeBeforeOpenIsApplied();
    TestDrainEndRepairsLostEvents();
    TestClientAndEventSet();
    puts("adapter registry client: PASS (driver fault, link change before OPEN, drain end, event set)");
    return 0;
}
