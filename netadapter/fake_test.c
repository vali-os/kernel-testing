/** Deterministic host check of the SAME fake controller served in Vali. Calls
 * typed handlers directly; this checks controller/session interoperability but
 * deliberately does not claim to test IPC. ipc_test.c supplies the guest test.
 */
#define NETADAPTER_FAKE_HOST_TEST
#include "fake.c"
#include "session.h"
#include "net_shm_mock.h"
#include "session_send.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "fake_test:%d: %s\n", __LINE__, #x); abort(); } } while (0)
#define OP(name) SERVICE_CTT_NETADAPTER_##name##_ID
static NetAdapterReply_t reply;
static NetAdapterEvent_t events[128];
static unsigned eventCount, txCount, rxCount;
static uint64_t txSeen, now;
static NetAdapterSession_t* adapter;
// RX packets that ReceivePacket accepted. Pump releases them after each event.
static NetAdapterRxPacket_t held[32];
static unsigned heldCount;
static struct gracht_message message = { .client = 3 };

int gracht_server_register_client(const struct gracht_message* m) { (void)m; return 0; }
int ctt_netadapter_get_info_response(struct gracht_message* m, oserr_t s, struct ctt_netadapter_info* i)
{ (void)m; reply.Status=s; reply.Info=*i; return 0; }
int ctt_netadapter_open_response(struct gracht_message* m, oserr_t s, struct ctt_netadapter_session* session, uint64_t f, struct ctt_netadapter_link* link)
{ (void)m; reply.Status=s; reply.Session=*session; reply.Value=f; reply.Link=*link; return 0; }
#define STATUS_RESPONSE(name) int ctt_netadapter_##name##_response(struct gracht_message* m, oserr_t s) { (void)m; reply.Status=s; return 0; }
STATUS_RESPONSE(close)
STATUS_RESPONSE(start)
int ctt_netadapter_get_counters_response(struct gracht_message* m, oserr_t s, struct ctt_netadapter_counters* c)
{ (void)m; reply.Status=s; reply.Counters=*c; return 0; }
static NetAdapterEvent_t* Event(gracht_server_t* server, gracht_conn_t owner,
    const struct ctt_netadapter_session* s, const struct ctt_netadapter_progress* p, uint8_t op)
{
    (void)server; CHECK(owner==message.client && eventCount<128);
    NetAdapterEvent_t* e=&events[eventCount++];
    *e=(NetAdapterEvent_t){ .Session=*s, .Progress=*p, .Operation=op }; return e;
}
int ctt_netadapter_event_batch_admitted_single(gracht_server_t* server, gracht_conn_t owner,
    const struct ctt_netadapter_session* s, uint64_t id, oserr_t status,
    const struct ctt_netadapter_admission* records, uint32_t count, const struct ctt_netadapter_progress* p)
{
    NetAdapterEvent_t* e=Event(server,owner,s,p,OP(EVENT_BATCH_ADMITTED));
    e->Id=id; e->Status=status; e->Count=count;
    if(count) memcpy(e->Admissions,records,count*sizeof(*records)); return 0;
}
int ctt_netadapter_event_completions_single(gracht_server_t* server, gracht_conn_t owner,
    const struct ctt_netadapter_session* s, uint64_t id, const struct ctt_netadapter_completion* records,
    uint32_t count, const struct ctt_netadapter_progress* p)
{
    NetAdapterEvent_t* e=Event(server,owner,s,p,OP(EVENT_COMPLETIONS)); e->Id=id; e->Count=count;
    memcpy(e->Completions,records,count*sizeof(*records)); return 0;
}
int ctt_netadapter_event_drain_end_single(gracht_server_t* server, gracht_conn_t owner,
    const struct ctt_netadapter_session* s, uint64_t id, oserr_t status, uint64_t after,
    uint64_t through, uint32_t count, uint64_t highest, const struct ctt_netadapter_link* link, oserr_t fault,
    const struct ctt_netadapter_progress* p)
{
    NetAdapterEvent_t* e=Event(server,owner,s,p,OP(EVENT_DRAIN_END));
    e->Id=id; e->Status=status; e->After=after; e->Through=through; e->Count=count; e->Highest=highest;
    e->Link=*link; e->Fault=fault; return 0;
}
// The one link event that the fake does not lose. The fault event is lost, so there is none.
static struct ctt_netadapter_link linkEvent;
int ctt_netadapter_event_link_changed_single(gracht_server_t* server, gracht_conn_t owner,
    const struct ctt_netadapter_session* s, const struct ctt_netadapter_link* link)
{ (void)server; CHECK(owner==message.client && s->id==g_fake.Session.id); linkEvent=*link; return 0; }
int ctt_netadapter_event_ack_progress_single(gracht_server_t* server, gracht_conn_t owner,
    const struct ctt_netadapter_session* s, const struct ctt_netadapter_ack* ack, oserr_t status,
    const struct ctt_netadapter_progress* p)
{
    NetAdapterEvent_t* e=Event(server,owner,s,p,OP(EVENT_ACK_PROGRESS)); e->Ack=*ack; e->Status=status; return 0;
}

// The fake refuses what it cannot run, and keeps neither pool then. A repeat of its owner
// gets the same session, but not with other pools.
static void CheckOpen(const NetAdapterRequest_t* r)
{
    struct ctt_netadapter_pool small=r->RxPool; small.slot_size=1000;
    unsigned live=g_netShm.Live;
    ctt_netadapter_open_invocation(&message,r->Device,0,0,9000,3,&r->TxPool,&r->RxPool); CHECK(reply.Status==OS_ENOTSUPPORTED);
    ctt_netadapter_open_invocation(&message,r->Device,0,0,1500,7,&r->TxPool,&r->RxPool); CHECK(reply.Status==OS_ENOTSUPPORTED);
    ctt_netadapter_open_invocation(&message,r->Device,0,0,1500,3,&r->TxPool,&r->TxPool); CHECK(reply.Status==OS_EINVALPARAMS);
    ctt_netadapter_open_invocation(&message,r->Device,0,0,1500,3,&r->TxPool,&small); CHECK(reply.Status==OS_EINVALPARAMS);
    CHECK(g_fake.State==CLOSED && !g_fake.Pools[0].Mapped && !g_fake.Pools[1].Mapped && g_netShm.Live==live);
    ctt_netadapter_open_invocation(&message,r->Device,0,0,1500,3,&r->TxPool,&r->RxPool); CHECK(reply.Status==OS_EOK);
    uint64_t id=reply.Session.id;
    ctt_netadapter_open_invocation(&message,r->Device,0,0,1500,3,&r->TxPool,&small); CHECK(reply.Status==OS_EINVALPARAMS);
    message.client+=10;
    ctt_netadapter_open_invocation(&message,r->Device,0,0,1500,3,&r->TxPool,&r->RxPool); CHECK(reply.Status==OS_EBUSY);
    message.client-=10; CHECK(g_fake.Session.id==id && g_fake.State==PREPARED);
}

static void Handle(const NetAdapterRequest_t* input)
{
    NetAdapterRequest_t r=*input; reply=(NetAdapterReply_t){0};
    switch(r.Operation) {
        case OP(GET_INFO): ctt_netadapter_get_info_invocation(&message,r.Device,r.Port); break;
        case OP(OPEN):
            CheckOpen(&r);
            ctt_netadapter_open_invocation(&message,r.Device,r.Port,r.Value,r.Mtu,3,&r.TxPool,&r.RxPool); break;
        case OP(START): ctt_netadapter_start_invocation(&message,&r.Session); break;
        case OP(CLOSE): ctt_netadapter_close_invocation(&message,&r.Session); break;
        case OP(GET_COUNTERS): ctt_netadapter_get_counters_invocation(&message,&r.Session); break;
        case OP(POST_RX_BATCH): ctt_netadapter_post_rx_batch_invocation(&message,&r.Session,r.Value,&r.Ack,r.Packets,r.Count); break;
        case OP(SUBMIT_TX_BATCH): ctt_netadapter_submit_tx_batch_invocation(&message,&r.Session,r.Value,&r.Ack,r.Packets,r.Count); break;
        case OP(ACKNOWLEDGE): ctt_netadapter_acknowledge_invocation(&message,&r.Session,&r.Ack); break;
        case OP(DRAIN): ctt_netadapter_drain_invocation(&message,&r.Session,r.Value,r.After,r.Count,&r.Ack); break;
        default: CHECK(false);
    }
    if (r.Operation == OP(SUBMIT_TX_BATCH) && r.Session.id != LOSSY_SESSION) {
        uint64_t packets = g_fake.Counters.tx_packets;
        unsigned queued = eventCount;
        // Identical replay keeps cached admission and never repeats payload
        // access. A changed descriptor is a non-consuming protocol error.
        ctt_netadapter_submit_tx_batch_invocation(&message,&r.Session,r.Value,&r.Ack,r.Packets,r.Count);
        CHECK(g_fake.Counters.tx_packets == packets && eventCount == queued + 1 && events[queued].Status == OS_EOK);
        eventCount = queued;
        r.Packets[0].flags = 1;
        ctt_netadapter_submit_tx_batch_invocation(&message,&r.Session,r.Value,&r.Ack,r.Packets,r.Count);
        CHECK(g_fake.Counters.tx_packets == packets && eventCount == queued + 1 && events[queued].Status == OS_EPROTOCOL);
        eventCount = queued;
    }
    if(NetAdapterRequestIsControl(&r)) {
        if(reply.Status) fprintf(stderr,"operation %u status %u\n",r.Operation,reply.Status);
        CHECK(NetAdapterHandleRequest(adapter,2,r.Serial,&reply,now)==OS_EOK);
    }
}
static void Pump(void)
{
    const NetAdapterRequest_t* r;
    for(unsigned i=0;i<16 && NetAdapterNextRequest(adapter,now,&r)==OS_EOK;++i) Handle(r);
    if(linkEvent.sequence) {
        CHECK(NetAdapterLinkChanged(adapter,2,&g_fake.Session,&linkEvent)==OS_EOK);
        linkEvent=(struct ctt_netadapter_link){0};
    }
    for(unsigned i=0;i<eventCount;++i) {
        CHECK(NetAdapterEvent(adapter,2,&events[i],now)==OS_EOK);
        while(heldCount) CHECK(NetAdapterRxRelease(adapter,&held[--heldCount])==OS_EOK);
    }
    eventCount=0; now+=10;
}
static void State(enum NetAdapterState state)
{
    NetAdapterSnapshot_t s;
    for(unsigned i=0;i<3000;++i) {
        NetAdapterSnapshot(adapter,&s);
        if(s.State==state) return;
        CHECK(s.State!=NET_ADAPTER_FAILED && s.State!=NET_ADAPTER_QUARANTINED);
        Pump();
    }
    fprintf(stderr,"state %u wanted %u error %u\n",s.State,state,s.LastError); CHECK(false);
}
// Checks the bytes and keeps the packet. It must not call into the session,
// so Pump releases it.
static bool ReceivePacket(void* unused,const NetAdapterRxPacket_t* packet)
{
    (void)unused; CHECK(packet->Length==NETADAPTER_TEST_FRAME_BYTES && heldCount<32);
    for(unsigned i=0;i<packet->Length;++i) CHECK(((const unsigned char*)packet->Data)[i]==(unsigned char)(rxCount+i));
    held[heldCount++]=*packet; rxCount++;
    return true;
}
static void Transmitted(void* unused,uint64_t cookie,oserr_t status)
{
    (void)unused; CHECK(status==OS_EOK && cookie<48 && !(txSeen&(1ull<<cookie)));
    txSeen|=1ull<<cookie; txCount++;
}
// Waits until netd knows the given link.
static void WaitForLink(uint64_t sequence, enum ctt_netadapter_link_status status)
{
    NetAdapterSnapshot_t s;
    for(unsigned i=0;i<3000;++i) {
        NetAdapterSnapshot(adapter,&s);
        if(s.Link.sequence==sequence) { CHECK(s.Link.status==status && s.State==NET_ADAPTER_RUNNING); return; }
        Pump();
    }
    CHECK(false);
}
static void Open(gracht_conn_t client)
{
    message.client=client;
    NetAdapterConfig_t config; NetAdapterConfigInitializeDefault(&config);
    NetAdapterCallbacks_t callbacks={.ReceivePacket=ReceivePacket,.Transmitted=Transmitted};
    CHECK(NetAdapterCreate(NETADAPTER_FAKE_DEVICE,2,0,&config,&callbacks,&adapter)==OS_EOK);
}
// Sends 16 frames, starting with frame number first, and waits until they are back.
static void Traffic(unsigned first)
{
    State(NET_ADAPTER_RUNNING);
    for(unsigned id=first;id<first+16;++id) {
        unsigned char frame[NETADAPTER_TEST_FRAME_BYTES];
        for(unsigned i=0;i<sizeof(frame);++i) frame[i]=(unsigned char)(id+i);
        CHECK(NetTestSessionSend(adapter,frame,sizeof(frame),id)==OS_EOK);
    }
    for(unsigned i=0;i<3000 && (txCount<first+16 || rxCount<first+16);++i) Pump();
    CHECK(txCount==first+16 && rxCount==first+16);
}
// Closes the session of the adapter that netd has, and checks that the fake kept nothing.
static void Close(void)
{
    struct ctt_netadapter_session session=g_fake.Session;
    NetAdapterClose(adapter); State(NET_ADAPTER_CLOSED);
    CHECK(g_fake.State==CLOSED && !g_fake.Pools[0].Mapped && !g_fake.Pools[1].Mapped && !g_fake.Outstanding);
    // A repeated close succeeds, and the endpoint cannot open again.
    ctt_netadapter_close_invocation(&message,&session); CHECK(reply.Status==OS_EOK);
    struct ctt_netadapter_pool pools[2]={0}; pools[1].buffer.token.export_id=1;
    ctt_netadapter_open_invocation(&message,NETADAPTER_FAKE_DEVICE,0,0,1500,3,&pools[0],&pools[1]); CHECK(reply.Status==OS_ENOENT);
    CHECK(NetAdapterDestroy(&adapter)==OS_EOK && !g_netShm.Live);
}
int main(void)
{
    NetAdapterSnapshot_t snapshot;
    struct ctt_netadapter_progress before;

    // Session 1 loses nothing.
    g_endpoint.Generation=1; Open(3); Traffic(0);
    CHECK(g_fake.Counters.tx_packets==16 && g_fake.Counters.rx_packets==16);
    for (unsigned i=0;i<100;++i) {
        NetAdapterRefreshCounters(adapter); Pump(); NetAdapterSnapshot(adapter,&snapshot);
        if (snapshot.Counters.tx_packets==16 && !snapshot.PendingBatches && snapshot.Buffers.RxOutstanding==32) break;
    }
    CHECK(snapshot.State==NET_ADAPTER_RUNNING && snapshot.Counters.tx_packets==16 && snapshot.Counters.rx_packets==16);
    CHECK(!snapshot.Buffers.TxOutstanding && snapshot.Buffers.RxOutstanding==32 && !snapshot.PendingBatches);
    CHECK(g_fake.Progress.retired_batch_id==g_fake.Progress.consumed_batch_id &&
        g_fake.Progress.retired_completion_sequence==g_fake.Progress.highest_completion_sequence);
    CHECK(!g_fake.LostAdmission && !g_fake.LostDrain && g_endpoint.Loss==LOSS_WAITING); Close();

    // Session 2 loses events. The link goes down without an event, and comes back with one.
    Open(4); Traffic(16); CHECK(g_fake.Session.id==LOSSY_SESSION);
    WaitForLink(2,CTT_NETADAPTER_LINK_STATUS_DOWN); CHECK(g_endpoint.Loss==LOSS_LINK_DOWN);
    WaitForLink(3,CTT_NETADAPTER_LINK_STATUS_UP); CHECK(g_endpoint.Loss==LOSS_LINK_UP);
    CHECK(g_fake.LostAdmission && g_fake.LostDrain==2);
    CHECK(g_fake.Counters.tx_packets==16 && g_fake.Counters.rx_packets==16);
    // Invalid ACKs must not partially retire one cursor; strangers cannot close.
    before=g_fake.Progress;
    CHECK(Acknowledge(&(struct ctt_netadapter_ack){UINT64_MAX,0})==OS_EINVALPARAMS);
    CHECK(!memcmp(&before,&g_fake.Progress,sizeof(before)));
    message.client=9; ctt_netadapter_close_invocation(&message,&g_fake.Session);
    CHECK(reply.Status==OS_ENOENT && g_fake.State==RUNNING); message.client=4;

    // The controller faults without an event. netd closes the session by itself.
    State(NET_ADAPTER_CLOSED); CHECK(g_endpoint.Loss==LOSS_FAULT);
    NetAdapterSnapshot(adapter,&snapshot); CHECK(snapshot.LastError==OS_EDEVFAULT); Close();

    // The session after it loses nothing again.
    Open(5); Traffic(32); CHECK(g_fake.Session.id==3 && g_fake.Counters.tx_packets==16); Close();
    puts("netadapter fake: loopback, loss recovery, lost link and fault events, three sessions and detach passed");
    return 0;
}
