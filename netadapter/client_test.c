/**
 * Host test of the driver events in adapters/registry/client.c. The Gracht
 * client is only a pointer here, and the session core is the production code.
 * Creating and destroying a client is not covered. The linker drops those
 * functions, as the test never calls them.
 */
#include "session-private.h"
#include "client.c"
#include <assert.h>
#include <stdio.h>

// The controller model of net_adapter_test.c answers the requests of a session.
#define main adapter_model_main
#include "net_adapter_test.c"
#undef main

// A link change that the driver sends right after its OPEN reply is read before
// that reply is applied. The entry does not know the session yet, so the event
// is dropped, which is normal and gives no warning. The session learns the link by
// asking for it. An event of another session is a warning once the port has one.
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
    puts("adapter registry client: PASS (driver fault, link change before OPEN)");
    return 0;
}
