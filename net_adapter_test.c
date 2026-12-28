/** Deterministic controller model: batches and events are independently queued.
 * Tests can delay/reorder/drop delivery without changing driver execution. Real
 * session/pool code owns all leases; the fake maps actual mock SHM for RX/TX.
 */
#include "session.h"
#include "session-private.h"
#include "net_shm_mock.h"
#include "netadapter/session_send.h"
#include "netadapter/log_capture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
#define OK(x) CHECK((x) == OS_EOK)
#define OP(n) SERVICE_CTT_NETADAPTER_##n##_ID
#define TX CTT_NETADAPTER_DIRECTION_TX
#define RX CTT_NETADAPTER_DIRECTION_RX
#define MAX 128
static const struct ctt_netadapter_session Session = {10,42};
struct Cached { NetAdapterRequest_t Request; NetAdapterEvent_t Event; };
struct Fake {
    NetAdapterSession_t* Adapter;
    uint64_t Now, Consumed, Retired, Highest, AckCompletion;
    struct ctt_netadapter_pool Pools[2];
    struct ctt_netadapter_packet Rx[16];
    uint32_t RxCount, Published, TxCallbacks, RxCallbacks, Events, Drains;
    uint64_t Cookies[64]; oserr_t Status[64];
    uint32_t States; enum NetAdapterState StateOrder[32]; NetAdapterStatus_t LastStatus;
    bool Running, Closed, RejectOne, Busy, FailClose, DropAck, DropPush;
    // Checksum model: features the driver offers, what OPEN asked for, the
    // result put on RX completions, and the last result ReceivePacket saw.
    // AnyTx skips the TX byte check for frames whose checksum netd filled.
    uint64_t Features, OpenFeatures; uint32_t RxFlags, SeenFlags; uint16_t RxSum, SeenSum;
    bool AnyTx; struct ctt_netadapter_packet LastTx;
    // What the driver puts into each drain end: NewLink once its sequence is
    // set, else the link of OPEN, and its fault. A test that changes them sends
    // no event, so the event counts as lost. Links counts the Link callbacks.
    // HoldTx keeps accepted TX packets at the driver without a completion.
    struct ctt_netadapter_link NewLink; oserr_t Fault; uint32_t Links; bool HoldTx;
    // RX packets that RxPacket accepted. Deliver releases them after each event.
    NetAdapterRxPacket_t Held[16]; uint32_t HeldCount;
    struct Cached Cache[MAX];
    struct ctt_netadapter_completion Journal[MAX];
    NetAdapterEvent_t Queue[MAX];
};
static void Tx(void* context, uint64_t cookie, oserr_t status)
{
    struct Fake* f = context; CHECK(f->TxCallbacks < 64);
    f->Cookies[f->TxCallbacks] = cookie; f->Status[f->TxCallbacks++] = status;
}
static void State(void* context, const NetAdapterStatus_t* status)
{
    struct Fake* f = context; CHECK(f->States < 32);
    f->StateOrder[f->States++] = status->State; f->LastStatus = *status;
}
static void Link(void* context, const struct ctt_netadapter_link* link)
{ (void)link; ((struct Fake*)context)->Links++; }
static const struct ctt_netadapter_link OpenLink={1,CTT_NETADAPTER_LINK_STATUS_UP,CTT_NETADAPTER_DUPLEX_FULL,1000000000};
// Checks the bytes and the driver's checksum result of a received frame, and
// keeps the packet. It must not call into the session, so Deliver releases it.
static bool RxPacket(void* context, const NetAdapterRxPacket_t* packet)
{
    struct Fake* f = context; CHECK(packet->Length == 64 && f->HeldCount < 16);
    for (uint32_t i = 0; i < packet->Length; ++i) CHECK(((const unsigned char*)packet->Data)[i] == 0x5a);
    f->SeenFlags = packet->Checksum.Flags; f->SeenSum = packet->Checksum.Sum;
    f->Held[f->HeldCount++] = *packet; f->RxCallbacks++;
    return true;
}
static void ReleaseHeld(struct Fake* f)
{
    while (f->HeldCount) OK(NetAdapterRxRelease(f->Adapter, &f->Held[--f->HeldCount]));
}
static struct ctt_netadapter_info Info(void)
{
    return (struct ctt_netadapter_info){ .port_count=1, .medium=CTT_NETADAPTER_MEDIUM_VIRTUAL,
        .min_mtu=576, .max_mtu=1500, .current_mtu=1500, .max_frame_size=1514,
        .buffer_alignment=64, .required_headroom=17, .required_tailroom=7,
        .max_pool_bytes=131072, .max_slots_per_pool=16, .max_batch_size=2, .max_pending_batches=4,
        .max_unacked_completions=16, .min_rx_slots=2 };
}
static void Create(struct Fake* f)
{
    memset(f,0,sizeof(*f)); NetAdapterConfig_t c; NetAdapterConfigInitializeDefault(&c);
    c.TxSlots=c.RxSlots=8; c.RetryMilliseconds=20; c.PollMilliseconds=c.IdlePollMilliseconds=30;
    NetAdapterCallbacks_t cb={.ReceivePacket=RxPacket,.Transmitted=Tx,.State=State,.Link=Link,.Context=f};
    OK(NetAdapterCreate(1,2,0,&c,&cb,&f->Adapter));
}
static struct ctt_netadapter_progress Progress(struct Fake* f)
{ return (struct ctt_netadapter_progress){f->Retired,f->AckCompletion,f->Consumed,f->Highest}; }
static void Enqueue(struct Fake* f, NetAdapterEvent_t e)
{ CHECK(f->Events<MAX); e.Session=Session; e.Progress=Progress(f); f->Queue[f->Events++]=e; }
static NetAdapterEvent_t Pop(struct Fake* f, uint32_t index)
{
    CHECK(index<f->Events); NetAdapterEvent_t e=f->Queue[index];
    memmove(f->Queue+index,f->Queue+index+1,(--f->Events-index)*sizeof(e)); return e;
}
static void Deliver(struct Fake* f, uint32_t index)
{
    NetAdapterEvent_t e=Pop(f,index);
    oserr_t status=NetAdapterEvent(f->Adapter,2,&e,f->Now);
    CHECK(status==OS_EOK || status==OS_ENOENT);
    ReleaseHeld(f);
}
static void Ack(struct Fake* f, const struct ctt_netadapter_ack* ack)
{
    CHECK(ack->through_batch_id<=f->Consumed && ack->through_completion_sequence<=f->Highest);
    if (ack->through_batch_id>f->Retired) f->Retired=ack->through_batch_id;
    if (ack->through_completion_sequence>f->AckCompletion) f->AckCompletion=ack->through_completion_sequence;
}
static void Record(struct Fake* f, const struct ctt_netadapter_packet* packet, bool rx, bool cancel)
{
    CHECK(f->Highest+1<MAX);
    struct ctt_netadapter_pool* pool=&f->Pools[rx?1:0];
    unsigned char* data=(unsigned char*)NetTestTokenData(pool->buffer.token.export_id)+pool->buffer.relative_offset+
        (uint64_t)packet->id.slot_id*pool->slot_size+packet->data_offset;
    if (!cancel) {
        if (rx) memset(data,0x5a,64);
        else if (!f->AnyTx) for (uint32_t i=0;i<packet->length;++i) CHECK(data[i]==0xa5);
    }
    if (!rx) f->LastTx=*packet;
    struct ctt_netadapter_completion c={.completion_sequence=++f->Highest,
        .direction=rx?RX:TX,.id=packet->id,
        .status=cancel?CTT_NETADAPTER_COMPLETION_STATUS_CANCELLED:CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS,
        .detail=cancel?OS_ECANCELLED:OS_EOK,.length=cancel?0:(rx?64:packet->length),
        .flags=rx&&!cancel?f->RxFlags:0,.checksum=rx&&!cancel?f->RxSum:0};
    f->Journal[f->Highest]=c;
    if (!f->DropPush) { NetAdapterEvent_t e={.Operation=OP(EVENT_COMPLETIONS),.Count=1}; e.Completions[0]=c; Enqueue(f,e); }
}
static void Handle(struct Fake* f, const NetAdapterRequest_t* request)
{
    NetAdapterRequest_t r=*request; // callbacks may change the core's next envelope
    if (NetAdapterRequestIsControl(&r)) {
        NetAdapterReply_t reply={0};
        switch(r.Operation) {
            case OP(GET_INFO): reply.Info=Info(); reply.Info.supported_features=f->Features; break;
            case OP(OPEN):
                // Both pools exist by now, and no poll or batch came before the session.
                CHECK(g_netShm.Live>=2 && !f->Drains && !f->Consumed && r.Mtu==1500);
                CHECK(NetTestTokenData(r.TxPool.buffer.token.export_id) && NetTestTokenData(r.RxPool.buffer.token.export_id));
                CHECK(!(r.Value & ~f->Features)); f->OpenFeatures=r.Value; reply.Value=r.Value;
                f->Pools[0]=r.TxPool; f->Pools[1]=r.RxPool;
                reply.Session=Session; reply.Link=OpenLink; break;
            case OP(START): CHECK(!f->Running && f->RxCount>=2); f->Running=true; break;
            case OP(CLOSE):
                if(f->FailClose) reply.Status=OS_EDEVFAULT;
                else { f->Closed=true; f->RxCount=0; }
                break;
            case OP(GET_COUNTERS): break;
            default: CHECK(false);
        }
        oserr_t status=NetAdapterHandleRequest(f->Adapter,2,r.Serial,&reply,f->Now);
        if (status!=OS_EOK && !(f->FailClose && status==OS_EDEVFAULT) && !(g_netShm.FailCall && status==OS_EOOM)) fprintf(stderr,"control op=%u status=%u now=%llu\n",r.Operation,status,(unsigned long long)f->Now);
        CHECK(status==OS_EOK || (f->FailClose && status==OS_EDEVFAULT) || (g_netShm.FailCall && status==OS_EOOM));
        return;
    }
    Ack(f,&r.Ack);
    if(r.Operation==OP(ACKNOWLEDGE)) {
        if(!f->DropAck) Enqueue(f,(NetAdapterEvent_t){.Operation=OP(EVENT_ACK_PROGRESS),.Ack=r.Ack});
    } else if(r.Operation==OP(DRAIN)) {
        f->Drains++; CHECK(r.After>=f->AckCompletion && r.After<=f->Highest);
        uint32_t count=(uint32_t)(f->Highest-r.After); if(count>r.Count) count=r.Count;
        if(count) {
            NetAdapterEvent_t e={.Operation=OP(EVENT_COMPLETIONS),.Id=r.Value,.Count=count};
            for(uint32_t i=0;i<count;++i) e.Completions[i]=f->Journal[r.After+i+1];
            Enqueue(f,e);
        }
        Enqueue(f,(NetAdapterEvent_t){.Operation=OP(EVENT_DRAIN_END),.Id=r.Value,.After=r.After,
            .Through=r.After+count,.Count=count,.Highest=f->Highest,
            .Link=f->NewLink.sequence?f->NewLink:OpenLink,.Fault=f->Fault});
    } else {
        CHECK(r.Operation==OP(POST_RX_BATCH) || r.Operation==OP(SUBMIT_TX_BATCH));
        CHECK(r.Value<MAX);
        NetAdapterEvent_t e={.Operation=OP(EVENT_BATCH_ADMITTED),.Id=r.Value};
        if(r.Value<=f->Retired) e.Status=OS_ENOENT;
        else if(r.Value<=f->Consumed) {
            struct Cached* cache=&f->Cache[r.Value];
            CHECK(cache->Request.Operation==r.Operation && cache->Request.Count==r.Count);
            CHECK(!memcmp(cache->Request.Packets,r.Packets,r.Count*sizeof(r.Packets[0])));
            e=cache->Event;
        } else if(f->Busy || r.Value!=f->Consumed+1 || f->Consumed-f->Retired>=4) e.Status=OS_EBUSY;
        else {
            CHECK(!f->Closed); if(r.Operation==OP(SUBMIT_TX_BATCH)) CHECK(f->Running);
            f->Consumed++; e.Count=r.Count;
            for(uint32_t i=0;i<r.Count;++i) {
                e.Admissions[i].id=r.Packets[i].id;
                if(f->RejectOne) { e.Admissions[i].status=OS_EBUFFER; f->RejectOne=false; continue; }
                f->Published++;
                if(r.Operation==OP(POST_RX_BATCH)) { CHECK(f->RxCount<16); f->Rx[f->RxCount++]=r.Packets[i]; }
                else if(!f->HoldTx) Record(f,&r.Packets[i],false,false); // completion deliberately precedes admission
            }
            f->Cache[r.Value]=(struct Cached){r,e};
        }
        Enqueue(f,e);
    }
}
static bool Next(struct Fake* f, NetAdapterRequest_t* out)
{
    const NetAdapterRequest_t* r;
    oserr_t status=NetAdapterNextRequest(f->Adapter,f->Now,&r);
    CHECK(status==OS_EOK || status==OS_ENOENT || status==OS_ETIMEOUT);
    if(status==OS_EOK) { *out=*r; return true; } return false;
}
static void Step(struct Fake* f)
{
    if(f->Events) Deliver(f,0);
    NetAdapterRequest_t r; if(Next(f,&r)) Handle(f,&r);
    f->Now++;
}
static NetAdapterSnapshot_t Snapshot(struct Fake* f)
{ NetAdapterSnapshot_t s; NetAdapterSnapshot(f->Adapter,&s); return s; }
static void Until(struct Fake* f, enum NetAdapterState state)
{
    for(int i=0;i<1000 && Snapshot(f).State!=state;++i) Step(f);
    CHECK(Snapshot(f).State==state);
}
static void Settle(struct Fake* f)
{
    for(int i=0;i<500;++i) {
        NetAdapterSnapshot_t s=Snapshot(f);
        if(!f->Events && !s.PendingBatches && !s.Buffers.UnackedCompletions && f->RxCount==8) return;
        Step(f);
    }
    CHECK(false);
}
static void Send(struct Fake* f,uint64_t cookie)
{ unsigned char data[64]; memset(data,0xa5,sizeof(data)); OK(NetTestSessionSend(f->Adapter,data,sizeof(data),cookie)); }
static void Cleanup(struct Fake* f)
{ f->Busy=f->FailClose=f->DropAck=false; NetAdapterClose(f->Adapter); Until(f,NET_ADAPTER_CLOSED); OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); }

// The State callback reports every change once, in order, with the effective MTU
// and address, before any packet can be offered in that state.
static void TestStateCallback(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    // A new session is in INFO, which nobody has to be told.
    const enum NetAdapterState order[]={NET_ADAPTER_OPEN,NET_ADAPTER_PRIME,NET_ADAPTER_START,NET_ADAPTER_RUNNING};
    CHECK(f->States==4 && !memcmp(f->StateOrder,order,sizeof(order)));
    NetAdapterSnapshot_t snapshot=Snapshot(f);
    CHECK(f->LastStatus.Mtu==snapshot.Mtu && snapshot.Mtu==1500);
    // The status names the slots of the TX pool: the eight that were asked
    // for, which the driver limit of sixteen allows.
    CHECK(f->LastStatus.TxSlots==8);
    CHECK(f->LastStatus.Mac[0]==snapshot.Info.current_mac.octet0);
    CHECK(f->LastStatus.Mac[5]==snapshot.Info.current_mac.octet5);
    CHECK(f->RxCallbacks==0 && f->TxCallbacks==0);
    // The steps of a close are reported too.
    NetAdapterClose(f->Adapter); Until(f,NET_ADAPTER_CLOSED);
    CHECK(f->States==6 && f->StateOrder[4]==NET_ADAPTER_CLOSING && f->StateOrder[5]==NET_ADAPTER_CLOSED);
    OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); free(f);
}

static void TestPipeline(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    for(int i=0;i<8;++i) Send(f,100+i);
    NetAdapterRequest_t requests[4]; uint32_t count=0;
    // No event delivery between these sends: all four batches must enter flight.
    for(int i=0;i<20 && count<4;++i) {
        NetAdapterRequest_t r; CHECK(Next(f,&r));
        Handle(f,&r);
        if(r.Operation==OP(SUBMIT_TX_BATCH)) requests[count++]=r;
    }
    CHECK(count==4 && Snapshot(f).PendingBatches==4 && f->TxCallbacks==0);
    // Deliver admission events in reverse order; the cumulative batch ACK cannot
    // skip an earlier missing result. Completions remain queued independently.
    uint64_t before=Snapshot(f).AdmittedBatch;
    for(int n=3;n>=0;--n) {
        uint32_t i=0; while(i<f->Events && !(f->Queue[i].Operation==OP(EVENT_BATCH_ADMITTED) && f->Queue[i].Id==requests[n].Value)) ++i;
        Deliver(f,i); CHECK(Snapshot(f).AdmittedBatch==(n?before:requests[3].Value));
    }
    Settle(f); CHECK(f->TxCallbacks==8);
    for(int i=0;i<8;++i) CHECK(f->Cookies[i]==(uint64_t)(100+i) && f->Status[i]==OS_EOK);
    CHECK(f->Published==16); Cleanup(f); free(f);
}
static void TestReplayAndRecovery(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    f->DropPush=true; Send(f,7); NetAdapterRequest_t first={0};
    for(int i=0;i<50 && !first.Serial;++i) { NetAdapterRequest_t r; if(Next(f,&r)) { Handle(f,&r); if(r.Operation==OP(SUBMIT_TX_BATCH)) first=r; } f->Now++; }
    CHECK(first.Serial); f->Events=0; // drop admission after actual execution
    uint32_t published=f->Published;
    for(int i=0;i<300 && !f->TxCallbacks;++i) Step(f);
    CHECK(f->TxCallbacks==1 && f->Published==published && f->Drains);
    // Final RX push disappears too: no later completion exists to reveal a gap.
    Record(f,&f->Rx[--f->RxCount],true,false);
    for(int i=0;i<300 && !f->RxCallbacks;++i) Step(f);
    CHECK(f->RxCallbacks==1);
    // The admission that was dropped arrives after all, when the batch is retired.
    Settle(f); CHECK(Snapshot(f).RetiredBatch>=first.Value);
    NetAdapterEvent_t stale={.Operation=OP(EVENT_BATCH_ADMITTED),.Session=Session,.Id=first.Value,.Progress=Progress(f)};
    CHECK(NetAdapterEvent(f->Adapter,2,&stale,f->Now)==OS_ENOENT);
    Cleanup(f); free(f);
}
static void TestAckLossAndPartialAdmission(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    f->RejectOne=true; Send(f,1); Send(f,2);
    for(int i=0;i<200 && f->TxCallbacks<2;++i) Step(f);
    CHECK(f->TxCallbacks==2 && f->Status[0]==OS_EBUFFER && f->Status[1]==OS_EOK);
    f->DropAck=true;
    // Suppress every event confirmation briefly, then recover with no new TX.
    for(int i=0;i<10;++i) Step(f);
    f->DropAck=false; Settle(f);
    CHECK(Snapshot(f).RetiredBatch==Snapshot(f).AdmittedBatch);
    Cleanup(f); free(f);
}
static void TestMalformedAndForeign(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    Send(f,1); Send(f,2);
    NetAdapterRequest_t r; do { CHECK(Next(f,&r)); Handle(f,&r); } while(r.Operation!=OP(SUBMIT_TX_BATCH));
    // Recombine two valid terminal records and corrupt the second. Preflight
    // must prevent delivering the valid first member of this malformed event.
    NetAdapterEvent_t e={.Operation=OP(EVENT_COMPLETIONS),.Session=Session,.Count=2,.Progress=Progress(f)};
    e.Completions[0]=f->Journal[f->Highest-1]; e.Completions[1]=f->Journal[f->Highest];
    // A foreign or stale event changes nothing and is not logged. A malformed
    // one is logged with the step that refused it, and then the failure.
    NetAdapterTestLogReset();
    CHECK(NetAdapterEvent(f->Adapter,999,&e,f->Now)==OS_ENOENT);
    e.Session.generation++; CHECK(NetAdapterEvent(f->Adapter,2,&e,f->Now)==OS_ENOENT); e.Session=Session;
    CHECK(!NetAdapterTestLogCount("ERROR") && !NetAdapterTestLogCount("WARN"));
    e.Completions[1].id.slot_id=999;
    CHECK(NetAdapterEvent(f->Adapter,2,&e,f->Now)==OS_EPROTOCOL);
    CHECK(NetAdapterTestLogContains("checking a completion against its pool slot"));
    CHECK(NetAdapterTestLogContains("closing its session") && NetAdapterTestLogCount("ERROR")==2);
    CHECK(!f->TxCallbacks && g_netShm.Live==2);
    Cleanup(f); CHECK(f->TxCallbacks==2); free(f);
}
static void TestQuarantine(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f);
    NetAdapterRequest_t r; CHECK(Next(f,&r)); Handle(f,&r); CHECK(Next(f,&r)); CHECK(r.Operation==OP(OPEN));
    uint64_t serial=r.Serial;
    // Both ways into quarantine are logged with their reason: an OPEN that
    // was never answered, and a CLOSE that the driver refused.
    NetAdapterTestLogReset();
    for(int i=0;i<100;++i) { f->Now++; if(Next(f,&r)) CHECK(r.Operation==OP(OPEN) && r.Serial==serial); }
    CHECK(Snapshot(f).State==NET_ADAPTER_QUARANTINED); CHECK(NetAdapterDestroy(&f->Adapter)==OS_EBUSY);
    // The driver may have mapped the pools that came with OPEN.
    CHECK(g_netShm.Live==2);
    CHECK(NetAdapterTestLogContains("did not answer request") && NetAdapterTestLogContains("is quarantined"));
    CHECK(NetAdapterTestLogCount("ERROR")==2);
    // The driver has ended before it opened anything. The late reply to the
    // OPEN is ignored.
    OK(NetAdapterDriverEnded(f->Adapter)); CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED);
    NetAdapterReply_t late={.Session=Session};
    CHECK(NetAdapterHandleRequest(f->Adapter,2,serial,&late,f->Now)==OS_ENOENT);
    OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live);

    Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    NetAdapterTestLogReset();
    f->FailClose=true; NetAdapterClose(f->Adapter); Until(f,NET_ADAPTER_QUARANTINED);
    CHECK(NetAdapterTestLogContains("the driver refused request") && NetAdapterTestLogContains("is quarantined"));
    CHECK(g_netShm.Live==2 && NetAdapterDestroy(&f->Adapter)==OS_EBUSY);
    // A driver that is still there keeps its session in quarantine, and nothing
    // more is sent to it.
    for(int i=0;i<200;++i) { f->Now++; CHECK(!Next(f,&r)); }
    CHECK(Snapshot(f).State==NET_ADAPTER_QUARANTINED && g_netShm.Live==2);
    OK(NetAdapterDriverEnded(f->Adapter)); CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED);
    OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); free(f);
}
// The driver ends while frames are queued and with it, and while the stack
// holds an RX packet and builds a TX packet. Each frame gets one result, the
// session is closed without a message, and the memory stays until both packets
// are back.
static void TestDriverEnded(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f);
    CHECK(NetAdapterDriverEnded(NULL)==OS_EINVALPARAMS);
    Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    Record(f,&f->Rx[--f->RxCount],true,false);
    NetAdapterEvent_t received=Pop(f,0);
    OK(NetAdapterEvent(f->Adapter,2,&received,f->Now)); CHECK(f->HeldCount==1);
    NetAdapterTxPacket_t building; OK(NetAdapterTxAcquire(f->Adapter,&building));
    f->HoldTx=true; Send(f,1);
    NetAdapterRequest_t r; do { CHECK(Next(f,&r)); Handle(f,&r); } while(r.Operation!=OP(SUBMIT_TX_BATCH));
    Send(f,2);
    CHECK(f->TxCallbacks==0 && Snapshot(f).Buffers.TxOutstanding==1);
    uint32_t states=f->States;
    OK(NetAdapterDriverEnded(f->Adapter));
    CHECK(f->TxCallbacks==2 && f->Status[0]==OS_ECANCELLED && f->Status[1]==OS_ECANCELLED);
    CHECK(f->Cookies[0]+f->Cookies[1]==3);
    CHECK(f->States==states+1 && f->StateOrder[states]==NET_ADAPTER_CLOSED);
    CHECK(!Next(f,&r) && NetAdapterNextDeadline(f->Adapter,f->Now)==NET_ADAPTER_DEADLINE_NONE);
    // Events that the driver sent before it ended change nothing.
    while(f->Events) { NetAdapterEvent_t e=Pop(f,0); CHECK(NetAdapterEvent(f->Adapter,2,&e,f->Now)==OS_ENOENT); }
    CHECK(f->TxCallbacks==2 && f->HeldCount==1);
    // The transport can still report a reply that it could not read.
    NetAdapterSetProtocolError(f->Adapter); CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED && !Next(f,&r));
    // A second call changes nothing.
    OK(NetAdapterDriverEnded(f->Adapter)); CHECK(f->TxCallbacks==2 && f->States==states+1);
    // The held packets keep the memory, and stay readable and writable.
    CHECK(g_netShm.Live==2 && NetAdapterDestroy(&f->Adapter)==OS_EBUSY);
    CHECK(((const unsigned char*)f->Held[0].Data)[0]==0x5a);
    memset(building.Data,0xa5,64);
    CHECK(NetAdapterTxSubmit(f->Adapter,&building,64,3)!=OS_EOK);
    ReleaseHeld(f); CHECK(g_netShm.Live==2 && NetAdapterDestroy(&f->Adapter)==OS_EBUSY);
    OK(NetAdapterTxCancel(f->Adapter,&building)); CHECK(!g_netShm.Live);
    OK(NetAdapterDestroy(&f->Adapter)); free(f);
}
// The call works at every point on the way to RUNNING and frees everything.
static void TestDriverEndedInEveryState(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f);
    enum NetAdapterState reached=NET_ADAPTER_INFO;
    for(int steps=0;reached!=NET_ADAPTER_RUNNING;++steps) {
        CHECK(steps<1000); Create(f);
        for(int i=0;i<steps;++i) Step(f);
        reached=Snapshot(f).State;
        OK(NetAdapterDriverEnded(f->Adapter)); CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED);
        OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live);
    }
    // A session that failed before it was opened stays FAILED.
    Create(f); NetAdapterMarkFailed(f->Adapter,OS_ETIMEOUT);
    OK(NetAdapterDriverEnded(f->Adapter)); CHECK(Snapshot(f).State==NET_ADAPTER_FAILED);
    OK(NetAdapterDestroy(&f->Adapter)); free(f);
}
static void TestBusyAndSetupFailure(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    f->Busy=true; Send(f,3); Until(f,NET_ADAPTER_CLOSED);
    CHECK(f->TxCallbacks==1 && f->Status[0]==OS_ECANCELLED); OK(NetAdapterDestroy(&f->Adapter));
    // The pools are created before OPEN, so there is no session to close.
    Create(f); g_netShm.FailCall=g_netShm.Calls+2; Until(f,NET_ADAPTER_FAILED); CHECK(!Snapshot(f).Buffers.TxFree);
    g_netShm.FailCall=0; OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); free(f);
}
// The first packets of both directions have the same ID, and can complete in one event.
static void TestSameIdInBothDirections(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); f->DropPush=true; Until(f,NET_ADAPTER_RUNNING); Settle(f);
    Record(f,&f->Rx[0],true,false); f->Rx[0]=f->Rx[--f->RxCount]; Send(f,8);
    for(int i=0;i<100 && !f->TxCallbacks;++i) Step(f);
    const struct ctt_netadapter_completion* received=&f->Journal[1], *sent=&f->Journal[2];
    CHECK(received->direction==RX && sent->direction==TX && f->Highest==2);
    CHECK(received->id.slot_id==sent->id.slot_id && received->id.submission_sequence==sent->id.submission_sequence);
    CHECK(f->TxCallbacks==1 && f->Status[0]==OS_EOK && f->RxCallbacks==1); Cleanup(f); free(f);
}
static void TestIdleAckReplay(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    f->DropAck=true; Send(f,55);
    for(int i=0;i<100 && !f->TxCallbacks;++i) Step(f);
    CHECK(f->TxCallbacks==1);
    struct ctt_netadapter_ack first={0}; int acknowledgements=0;
    // Suppress alternate progress sources: only replaying the standalone ACK
    // can unblock retirement. No additional TX or incoming RX is generated.
    f->Events=0;
    for(int i=0;i<100 && acknowledgements<2;++i) {
        NetAdapterRequest_t r;
        if(Next(f,&r)) {
            if(r.Operation==OP(ACKNOWLEDGE)) {
                if(!acknowledgements) first=r.Ack;
                else {
                    CHECK(first.through_batch_id==r.Ack.through_batch_id &&
                        first.through_completion_sequence==r.Ack.through_completion_sequence);
                    f->DropAck=false;
                }
                acknowledgements++; Handle(f,&r);
            } else if(r.Operation!=OP(DRAIN)) Handle(f,&r);
        }
        f->Now++;
    }
    CHECK(acknowledgements==2 && Snapshot(f).RetiredBatch<Snapshot(f).AdmittedBatch);
    CHECK(f->Events==1); Deliver(f,0);
    CHECK(Snapshot(f).RetiredBatch==Snapshot(f).AdmittedBatch);
    Settle(f); CHECK(f->TxCallbacks==1); Cleanup(f); free(f);
}

static void TestDrainLoss(void)
{
    for (int loseEnd=0; loseEnd<2; ++loseEnd) {
        struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
        f->DropPush=true; Record(f,&f->Rx[--f->RxCount],true,false);
        NetAdapterRequest_t r={0};
        for(int i=0;i<100 && r.Operation!=OP(DRAIN);++i) {
            if(Next(f,&r)) { if(r.Operation!=OP(DRAIN)) Handle(f,&r); }
            f->Now++;
        }
        CHECK(r.Operation==OP(DRAIN)); Handle(f,&r); uint64_t first=r.Value;
        CHECK(f->Events==2);
        if(loseEnd) { Deliver(f,0); CHECK(f->RxCallbacks==1); (void)Pop(f,0); }
        else { Deliver(f,1); CHECK(!f->RxCallbacks); (void)Pop(f,0); }
        r.Operation=0;
        for(int i=0;i<100 && r.Operation!=OP(DRAIN);++i) {
            if(f->Events) Deliver(f,0);
            if(Next(f,&r)) { if(r.Operation!=OP(DRAIN)) Handle(f,&r); }
            f->Now++;
        }
        CHECK(r.Operation==OP(DRAIN) && r.Value>first); Handle(f,&r);
        Settle(f); CHECK(f->RxCallbacks==1);
        Cleanup(f); free(f);
    }
}

// A drain stays open until its end marker arrives. Scheduler turns between
// the request and its completion chunk must not end it, or the chunk would be
// dropped as stale.
static void TestDrainStaysOpenUntilItsEnd(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    f->DropPush=true; Record(f,&f->Rx[--f->RxCount],true,false);
    NetAdapterRequest_t r={0};
    for(int i=0;i<100 && r.Operation!=OP(DRAIN);++i) {
        if(Next(f,&r)) { if(r.Operation!=OP(DRAIN)) Handle(f,&r); }
        f->Now++;
    }
    CHECK(r.Operation==OP(DRAIN)); Handle(f,&r); CHECK(f->Events==2);
    // The time stands still, so the drain is not sent again either.
    for(int i=0;i<4;++i) {
        NetAdapterRequest_t other;
        if(Next(f,&other)) { CHECK(other.Operation!=OP(DRAIN)); Handle(f,&other); }
    }
    Deliver(f,0); CHECK(f->RxCallbacks==1); Deliver(f,0);
    Settle(f); CHECK(f->RxCallbacks==1);
    Cleanup(f); free(f);
}

// The deadline tests use other intervals than Create, so each deadline has a
// time of its own.
#define RETRY_MS 20
#define POLL_MS  70
#define IDLE_MS  500

// Does everything that is due at the current time, like the worker does before
// it sleeps, and returns the next deadline. A session that keeps reporting work
// without doing any would make the worker spin, and is caught by the limit.
static uint64_t Rest(struct Fake* f)
{
    for(int i=0;i<200;++i) {
        NetAdapterRequest_t r;
        if(f->Events) { Deliver(f,0); continue; }
        if(Next(f,&r)) { Handle(f,&r); continue; }
        uint64_t deadline=NetAdapterNextDeadline(f->Adapter,f->Now);
        if(deadline>f->Now) return deadline;
    }
    CHECK(false); return 0;
}
static void CreateForDeadlines(struct Fake* f)
{
    Create(f); f->Adapter->Config.RetryMilliseconds=RETRY_MS;
    f->Adapter->Config.PollMilliseconds=POLL_MS; f->Adapter->Config.IdlePollMilliseconds=IDLE_MS;
    f->Now=1000;
}
static void RunForDeadlines(struct Fake* f)
{ CreateForDeadlines(f); Until(f,NET_ADAPTER_RUNNING); Settle(f); (void)Rest(f); CHECK(Snapshot(f).State==NET_ADAPTER_RUNNING); }
// Checks that nothing is sent before the deadline, and that the request it
// belongs to is sent when the time comes. The request is not handled.
// line is the line of the caller, which names the case that failed.
static NetAdapterRequest_t CheckDueAt(struct Fake* f, uint64_t expected, uint8_t operation, int line)
{
    NetAdapterRequest_t r; uint64_t deadline=NetAdapterNextDeadline(f->Adapter,f->Now);
    bool due=deadline==expected && deadline>f->Now;
    if(due) {
        f->Now=deadline-1; due=!Next(f,&r) && NetAdapterNextDeadline(f->Adapter,f->Now)==expected;
        f->Now=deadline; due=due && Next(f,&r) && r.Operation==operation;
    }
    if(!due) { fprintf(stderr,"%s:%d: request %u is not due at its time\n",__FILE__,line,operation); abort(); }
    return r;
}
#define CheckDue(f,expected,operation) CheckDueAt(f,expected,operation,__LINE__)
// Sends what is due until the given request comes. That one is not handled.
static NetAdapterRequest_t Find(struct Fake* f, uint8_t operation)
{
    NetAdapterRequest_t r;
    for(int i=0;i<100;++i) { CHECK(Next(f,&r)); if(r.Operation==operation) return r; Handle(f,&r); }
    CHECK(false); return r;
}

static void TestCloseWindowAndLink(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    struct ctt_netadapter_link link={2,CTT_NETADAPTER_LINK_STATUS_DOWN,CTT_NETADAPTER_DUPLEX_FULL,0};
    OK(NetAdapterLinkChanged(f->Adapter,2,&Session,&link));
    unsigned char bytes[64]={0}; CHECK(NetTestSessionSend(f->Adapter,bytes,64,0)==OS_ENOTCONNECTED);
    link.sequence=1; link.status=CTT_NETADAPTER_LINK_STATUS_UP;
    OK(NetAdapterLinkChanged(f->Adapter,2,&Session,&link));
    CHECK(NetTestSessionSend(f->Adapter,bytes,64,0)==OS_ENOTCONNECTED);
    link.sequence=3; OK(NetAdapterLinkChanged(f->Adapter,2,&Session,&link));
    for(int i=0;i<4;++i) Send(f,10+i);
    uint32_t batches=0;
    while(batches<2) { NetAdapterRequest_t r; CHECK(Next(f,&r)); Handle(f,&r); batches+=r.Operation==OP(SUBMIT_TX_BATCH); }
    Send(f,99); // locally queued work must be cancelled rather than published
    NetAdapterTxPacket_t building; OK(NetAdapterTxAcquire(f->Adapter,&building));
    NetAdapterClose(f->Adapter);
    // Nothing new is taken from here on, and CLOSE is the next request. It is sent
    // once, however often the caller asks.
    CHECK(NetTestSessionSend(f->Adapter,bytes,64,0)==OS_ENOTCONNECTED);
    CHECK(NetAdapterTxSubmit(f->Adapter,&building,64,7)==OS_ENOTCONNECTED);
    NetAdapterRequest_t r; CHECK(Next(f,&r) && r.Operation==OP(CLOSE)); NetAdapterClose(f->Adapter);
    CHECK(!Next(f,&r) && !f->TxCallbacks); // no frame ends before the driver has let go
    r=f->Adapter->Control.Request; Handle(f,&r);
    CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED && f->Closed && !Next(f,&r));
    CHECK(f->TxCallbacks==5); for(int i=0;i<5;++i) CHECK(f->Status[i]==OS_ECANCELLED);
    // The builder keeps the memory until it gives the packet back.
    CHECK(g_netShm.Live==2 && NetAdapterDestroy(&f->Adapter)==OS_EBUSY);
    OK(NetAdapterTxCancel(f->Adapter,&building)); OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live);
    // The port runs again in a session of its own.
    Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f); Send(f,5);
    for(int i=0;i<100 && !f->TxCallbacks;++i) Step(f);
    CHECK(f->TxCallbacks==1 && f->Cookies[0]==5 && f->Status[0]==OS_EOK); Cleanup(f); free(f);
}

// Takes a new session to its OPEN, which is not handled.
static NetAdapterRequest_t CreateToOpen(struct Fake* f)
{ CreateForDeadlines(f); return Find(f,OP(OPEN)); }

// The driver refuses OPEN, so it has no session and uses neither pool. The memory goes
// without a CLOSE. A close that was asked for in the meantime ends the same way.
static void TestOpenRefused(void)
{
    for(int closing=0;closing<2;++closing) {
        struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); NetAdapterRequest_t r=CreateToOpen(f), again;
        CHECK(g_netShm.Live==2 && Snapshot(f).State==NET_ADAPTER_OPEN && !Snapshot(f).Buffers.TxOutstanding);
        // The driver may have the pools now, so they cannot go before it answers.
        CHECK(NetAdapterDestroy(&f->Adapter)==OS_EBUSY);
        if(closing) { NetAdapterClose(f->Adapter); CHECK(!Next(f,&again) && Snapshot(f).State==NET_ADAPTER_OPEN); }
        // A repeat asks for the same pools.
        again=CheckDue(f,f->Now+RETRY_MS,OP(OPEN)); CHECK(again.Serial==r.Serial && again.Value==r.Value && again.Mtu==r.Mtu);
        CHECK(again.TxPool.buffer.token.export_id==r.TxPool.buffer.token.export_id);
        CHECK(again.RxPool.buffer.token.export_id==r.RxPool.buffer.token.export_id);
        CHECK(again.TxPool.slot_count==8 && again.RxPool.slot_count==8 && again.TxPool.slot_size==r.TxPool.slot_size);
        NetAdapterReply_t refused={.Status=OS_EDEVFAULT}; NetAdapterTestLogReset();
        CHECK(NetAdapterHandleRequest(f->Adapter,2,r.Serial,&refused,f->Now)==OS_EDEVFAULT);
        CHECK(Snapshot(f).State==NET_ADAPTER_FAILED && Snapshot(f).LastError==OS_EDEVFAULT && !Next(f,&r));
        CHECK(NetAdapterTestLogContains("the driver refused request") && NetAdapterTestLogContains("it has no session to close"));
        OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); free(f);
    }
}

// Nobody knows if the driver has a session with the pools. They stay until the driver
// has ended, also when the device is removed before OPEN has run out of attempts. An
// answer that comes later changes nothing.
static void TestOpenWithoutAnswer(void)
{
    for(int step=0;step<3;++step) {
        struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); NetAdapterRequest_t r=CreateToOpen(f);
        NetAdapterReply_t late={.Session=Session,.Link=OpenLink};
        if(step==1) { while(Snapshot(f).State!=NET_ADAPTER_QUARANTINED) { f->Now+=RETRY_MS; (void)Next(f,&r); } }
        if(step==2) {
            late.Session.generation=0; CHECK(NetAdapterHandleRequest(f->Adapter,2,r.Serial,&late,f->Now)==OS_EPROTOCOL);
            CHECK(Snapshot(f).State==NET_ADAPTER_QUARANTINED); late.Session=Session;
        }
        CHECK(g_netShm.Live==2 && NetAdapterDestroy(&f->Adapter)==OS_EBUSY);
        OK(NetAdapterDriverEnded(f->Adapter)); CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED);
        CHECK(NetAdapterHandleRequest(f->Adapter,2,r.Serial,&late,f->Now)==OS_ENOENT);
        CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED && !Next(f,&r));
        OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); free(f);
    }
    // The answer comes while a close waits for it. The session is closed then.
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); NetAdapterRequest_t r=CreateToOpen(f), next;
    NetAdapterClose(f->Adapter); CHECK(!Next(f,&next)); Handle(f,&r);
    CHECK(Next(f,&next) && next.Operation==OP(CLOSE) && g_netShm.Live==2); Handle(f,&next);
    CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED); OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); free(f);
}

// A session with other features than netd asked for is closed, and the pools stay until
// the driver has answered that.
static void TestOpenWithOtherFeatures(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); NetAdapterRequest_t r=CreateToOpen(f);
    NetAdapterReply_t opened={.Session=Session,.Link=OpenLink,.Value=CTT_NETADAPTER_FEATURE_TX_CHECKSUM};
    CHECK(NetAdapterHandleRequest(f->Adapter,2,r.Serial,&opened,f->Now)==OS_EPROTOCOL);
    CHECK(Next(f,&r) && r.Operation==OP(CLOSE) && g_netShm.Live==2); Handle(f,&r);
    CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED); OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); free(f);
}

static void TestMalformedAdmissionAndProgress(void)
{
    for(int progress=0;progress<2;++progress) {
        struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
        Send(f,1); Send(f,2);
        NetAdapterRequest_t r; do { CHECK(Next(f,&r)); Handle(f,&r); } while(r.Operation!=OP(SUBMIT_TX_BATCH));
        NetAdapterEvent_t e=f->Cache[r.Value].Event; e.Session=Session; e.Progress=Progress(f);
        if(progress) e.Progress.retired_batch_id=f->Consumed; // netd has not ACKed this result
        else e.Admissions[1].id.slot_id=999;
        NetAdapterTestLogReset();
        CHECK(NetAdapterEvent(f->Adapter,2,&e,f->Now)==OS_EPROTOCOL);
        // The log names the rule that the event broke.
        CHECK(NetAdapterTestLogContains(progress ? "the progress report of the event contradicts"
                                                 : "an admission names another packet"));
        CHECK(!f->TxCallbacks && g_netShm.Live==2);
        Cleanup(f); free(f);
    }
}

static void SendWithChecksum(struct Fake* f, const NetAdapterTxChecksum_t* checksum, unsigned char* frame, uint32_t length)
{
    NetAdapterTxPacket_t packet; OK(NetAdapterTxAcquire(f->Adapter,&packet));
    memcpy(packet.Data,frame,length); packet.Checksum=*checksum;
    unsigned char* data=packet.Data;
    OK(NetAdapterTxSubmit(f->Adapter,&packet,length,77));
    memcpy(frame,data,length); // what will be published, after any software fill
}
// Reference RFC 1071 sum over frame[start..length), for checking netd's fill.
static uint16_t ExpectedChecksum(const unsigned char* frame, uint32_t start, uint32_t length, bool udp)
{
    uint32_t sum=0;
    for(uint32_t i=start;i<length;++i) sum+=(i-start)%2 ? frame[i] : (uint32_t)frame[i]<<8;
    while(sum>>16) sum=(sum&0xffff)+(sum>>16);
    uint16_t result=(uint16_t)~sum; return result==0 && udp ? 0xffff : result;
}

static void TestChecksumOffload(void)
{
    const uint64_t both=CTT_NETADAPTER_FEATURE_TX_CHECKSUM|CTT_NETADAPTER_FEATURE_RX_CHECKSUM;
    unsigned char frame[64];
    NetAdapterTxChecksum_t checksum={.Start=34,.Offset=16};

    // The driver offers both offloads: OPEN asks for them, the request goes to
    // the driver unchanged, and RX results reach ReceivePacket.
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); memset(f,0,sizeof(*f)); f->Features=both;
    NetAdapterConfig_t c; NetAdapterConfigInitializeDefault(&c);
    c.TxSlots=c.RxSlots=8; c.RetryMilliseconds=20; c.PollMilliseconds=c.IdlePollMilliseconds=30;
    NetAdapterCallbacks_t cb={.ReceivePacket=RxPacket,.Transmitted=Tx,.State=State,.Context=f};
    OK(NetAdapterCreate(1,2,0,&c,&cb,&f->Adapter)); f->Features=both;
    Until(f,NET_ADAPTER_RUNNING); Settle(f); CHECK(f->OpenFeatures==both);
    memset(frame,0xa5,sizeof(frame)); SendWithChecksum(f,&checksum,frame,sizeof(frame));
    for(int i=0;i<100 && !f->TxCallbacks;++i) Step(f);
    CHECK(f->TxCallbacks==1 && f->Status[0]==OS_EOK);
    CHECK(f->LastTx.flags==CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM);
    CHECK(f->LastTx.checksum_start==34 && f->LastTx.checksum_offset==16);
    checksum.Udp=true; SendWithChecksum(f,&checksum,frame,sizeof(frame));
    for(int i=0;i<100 && f->TxCallbacks<2;++i) Step(f);
    CHECK(f->LastTx.flags==(CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM|CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM_UDP));
    f->RxFlags=CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED|CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE;
    f->RxSum=0x4321; Record(f,&f->Rx[--f->RxCount],true,false);
    for(int i=0;i<100 && !f->RxCallbacks;++i) Step(f);
    CHECK(f->RxCallbacks==1 && f->SeenFlags==f->RxFlags && f->SeenSum==0x4321);
    // A result the session did not ask for is a protocol error from this driver.
    Cleanup(f);

    // Without the offload, OPEN asks for nothing and netd fills the checksum
    // before the frame is queued, so the driver gets a plain descriptor.
    memset(f,0,sizeof(*f)); Create(f); f->AnyTx=true; Until(f,NET_ADAPTER_RUNNING); Settle(f);
    CHECK(!f->OpenFeatures);
    for(uint32_t i=0;i<sizeof(frame);++i) frame[i]=(unsigned char)(i*7+3);
    frame[50]=0x12; frame[51]=0x34; // pseudo-header sum written by the caller
    unsigned char before[64]; memcpy(before,frame,sizeof(frame));
    checksum=(NetAdapterTxChecksum_t){.Start=34,.Offset=16};
    SendWithChecksum(f,&checksum,frame,sizeof(frame));
    uint16_t expected=ExpectedChecksum(before,34,sizeof(before),false);
    CHECK(frame[50]==(expected>>8) && frame[51]==(expected&0xff));
    CHECK(!memcmp(frame,before,50) && !memcmp(frame+52,before+52,12));
    for(int i=0;i<100 && !f->TxCallbacks;++i) Step(f);
    CHECK(f->TxCallbacks==1 && !f->LastTx.flags && !f->LastTx.checksum_start && !f->LastTx.checksum_offset);
    // A computed zero stays zero, or becomes 0xFFFF for UDP.
    for(int udp=0;udp<2;++udp) {
        memset(frame,0,sizeof(frame)); frame[62]=0xff; frame[63]=0xff;
        checksum=(NetAdapterTxChecksum_t){.Start=62,.Offset=0,.Udp=udp};
        SendWithChecksum(f,&checksum,frame,sizeof(frame));
        CHECK(frame[62]==(udp?0xff:0) && frame[63]==(udp?0xff:0));
    }
    // Requests outside the frame or with stray fields are refused, and the
    // caller keeps the packet.
    NetAdapterTxPacket_t packet; OK(NetAdapterTxAcquire(f->Adapter,&packet));
    const NetAdapterTxChecksum_t bad[]={{.Start=13},{.Start=60,.Offset=3},{.Offset=2},{.Udp=true}};
    for(size_t i=0;i<sizeof(bad)/sizeof(bad[0]);++i) {
        packet.Checksum=bad[i]; CHECK(NetAdapterTxSubmit(f->Adapter,&packet,64,1)==OS_EINVALPARAMS);
    }
    OK(NetAdapterTxCancel(f->Adapter,&packet));
    Settle(f); Cleanup(f); free(f);
    puts("Checksum offload: negotiation, driver requests, software fill and RX results passed");
}

// A TX slot is not cleared between uses. The software checksum must sum the
// submitted length only, and nothing may be written past it. Every TX slot is
// first filled with 0xFF, then a short frame of odd length is sent from one.
static void TestDirtySlotChecksum(void)
{
    enum { SLOTS = 8, LENGTH = 61, START = 34, OFFSET = 16 };
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); f->AnyTx=true; Until(f,NET_ADAPTER_RUNNING); Settle(f);
    CHECK(!f->OpenFeatures);
    NetAdapterTxPacket_t dirty[SLOTS];
    for(int i=0;i<SLOTS;++i) { OK(NetAdapterTxAcquire(f->Adapter,&dirty[i])); memset(dirty[i].Data,0xff,dirty[i].Capacity); }
    for(int i=0;i<SLOTS;++i) OK(NetAdapterTxCancel(f->Adapter,&dirty[i]));

    unsigned char frame[LENGTH], before[LENGTH];
    for(uint32_t i=0;i<LENGTH;++i) frame[i]=(unsigned char)(i*5+1);
    memcpy(before,frame,LENGTH);
    NetAdapterTxPacket_t packet; OK(NetAdapterTxAcquire(f->Adapter,&packet));
    unsigned char* data=packet.Data; uint32_t capacity=packet.Capacity;
    for(uint32_t i=0;i<capacity;++i) CHECK(data[i]==0xff); // the slot was handed out as it was left
    memcpy(data,frame,LENGTH); packet.Checksum=(NetAdapterTxChecksum_t){.Start=START,.Offset=OFFSET};
    OK(NetAdapterTxSubmit(f->Adapter,&packet,LENGTH,9));

    // The odd last byte is the high byte of a word whose low byte is zero. The
    // 0xFF that follows it in the slot is not part of the sum.
    uint16_t expected=ExpectedChecksum(before,START,LENGTH,false);
    CHECK(data[START+OFFSET]==(expected>>8) && data[START+OFFSET+1]==(expected&0xff));
    CHECK(!memcmp(data,before,START+OFFSET) && !memcmp(data+START+OFFSET+2,before+START+OFFSET+2,LENGTH-START-OFFSET-2));
    for(uint32_t i=LENGTH;i<capacity;++i) CHECK(data[i]==0xff);
    for(int i=0;i<100 && !f->TxCallbacks;++i) Step(f);
    CHECK(f->TxCallbacks==1 && f->Status[0]==OS_EOK && f->LastTx.length==LENGTH);
    Settle(f); Cleanup(f); free(f);
    puts("Dirty TX slot: checksum over the submitted length only passed");
}

// RX lending keeps a quarter of the pool, and at least the driver minimum,
// posted to the driver, whatever the configuration asks for.
static void TestRetentionLimit(void)
{
    const struct { uint32_t RxSlots, Retained, Expected; } cases[]={
        {8,96,6}, {8,2,2}, {16,96,12}, {16,0,0}
    };
    for(size_t i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
        struct Fake* f=calloc(1,sizeof(*f)); CHECK(f);
        NetAdapterConfig_t c; NetAdapterConfigInitializeDefault(&c);
        CHECK(c.RxSlots==128 && c.RxRetainedSlots==96);
        c.TxSlots=8; c.RxSlots=cases[i].RxSlots; c.RxRetainedSlots=cases[i].Retained;
        c.RetryMilliseconds=20; c.PollMilliseconds=c.IdlePollMilliseconds=30;
        NetAdapterCallbacks_t cb={.ReceivePacket=RxPacket,.Transmitted=Tx,.State=State,.Context=f};
        OK(NetAdapterCreate(1,2,0,&c,&cb,&f->Adapter));
        Until(f,NET_ADAPTER_RUNNING);
        CHECK(Snapshot(f).RxRetentionLimit==cases[i].Expected);
        Cleanup(f); free(f);
    }
    puts("Retention limit: a quarter of the RX pool stays with the driver passed");
}

static void TestRequestDeadlines(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); NetAdapterRequest_t r;
    // A new session has its first request at once. An unanswered one is due at
    // its retry time, also when a close waits for it.
    CreateForDeadlines(f); CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)<=f->Now);
    CHECK(Next(f,&r) && r.Operation==OP(GET_INFO));
    CheckDue(f,1000+RETRY_MS,OP(GET_INFO));
    NetAdapterClose(f->Adapter); CheckDue(f,1000+2*RETRY_MS,OP(GET_INFO));
    f->Now+=RETRY_MS; NetAdapterTestLogReset(); CHECK(!Next(f,&r) && Snapshot(f).State==NET_ADAPTER_CLOSED);
    CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)==NET_ADAPTER_DEADLINE_NONE);
    CHECK(NetAdapterNextDeadline(NULL,f->Now)==NET_ADAPTER_DEADLINE_NONE); OK(NetAdapterDestroy(&f->Adapter));

    // A batch without an answer. The third send is the last one, and the CLOSE
    // that follows is due at once.
    RunForDeadlines(f); Send(f,1); r=Find(f,OP(SUBMIT_TX_BATCH));
    CheckDue(f,f->Now+RETRY_MS,OP(SUBMIT_TX_BATCH)); CheckDue(f,f->Now+RETRY_MS,OP(SUBMIT_TX_BATCH));
    CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)==f->Now+RETRY_MS); f->Now+=RETRY_MS; CHECK(!Next(f,&r));
    CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)<=f->Now); CHECK(Next(f,&r) && r.Operation==OP(CLOSE));
    // CLOSE has a deadline of its own. When its attempts are used up, only the
    // end of the driver can close the session.
    CheckDue(f,f->Now+RETRY_MS,OP(CLOSE)); CheckDue(f,f->Now+RETRY_MS,OP(CLOSE));
    f->Now+=RETRY_MS; CHECK(!Next(f,&r) && Snapshot(f).State==NET_ADAPTER_QUARANTINED);
    CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)==NET_ADAPTER_DEADLINE_NONE);
    OK(NetAdapterDriverEnded(f->Adapter)); CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)==NET_ADAPTER_DEADLINE_NONE);
    Cleanup(f);

    // An ACK that the driver does not confirm.
    RunForDeadlines(f); f->DropAck=true; Send(f,2); CHECK(Rest(f)==f->Now+RETRY_MS);
    r=CheckDue(f,f->Now+RETRY_MS,OP(ACKNOWLEDGE)); f->DropAck=false; Handle(f,&r);
    CHECK(Rest(f)>f->Now+RETRY_MS); Cleanup(f);

    // RX buffers that the driver refused are posted again after the delay.
    RunForDeadlines(f); Record(f,&f->Rx[--f->RxCount],true,false); f->RejectOne=true;
    (void)Rest(f); CHECK(!f->RejectOne);
    CheckDue(f,f->Now+RETRY_MS,OP(POST_RX_BATCH)); Cleanup(f);

    // A query is due at once. It is sent again like every control request.
    RunForDeadlines(f); NetAdapterRefreshCounters(f->Adapter); CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)<=f->Now);
    (void)Find(f,OP(GET_COUNTERS)); r=CheckDue(f,f->Now+RETRY_MS,OP(GET_COUNTERS)); Handle(f,&r);
    CHECK(Rest(f)==f->Adapter->Drain.NextIdlePoll);

    // A close drops any other pending request and is due at once.
    NetAdapterRefreshCounters(f->Adapter); (void)Find(f,OP(GET_COUNTERS)); NetAdapterClose(f->Adapter);
    CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)<=f->Now); CHECK(Next(f,&r) && r.Operation==OP(CLOSE));
    Handle(f,&r); Cleanup(f); free(f);
    puts("Deadlines: control, batch, ACK, RX refill, query and close passed");
}

static void TestPollDeadlines(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); NetAdapterRequest_t r; uint64_t start;
    NetAdapterConfig_t c; NetAdapterConfigInitializeDefault(&c);
    CHECK(c.PollMilliseconds==100 && c.IdlePollMilliseconds==2000);
    c.IdlePollMilliseconds=0; CHECK(NetAdapterCreate(1,2,0,&c,NULL,&f->Adapter)==OS_EINVALPARAMS);

    // With only RX buffers at the driver the idle poll is all that is left. The
    // link it brings is the one that netd has, so nothing is reported.
    RunForDeadlines(f); uint32_t links=f->Links, drains=f->Drains;
    r=CheckDue(f,f->Adapter->Drain.NextIdlePoll,OP(DRAIN)); Handle(f,&r);
    CHECK(Rest(f)==f->Now+IDLE_MS && f->Links==links && f->Drains==drains+1);
    f->Adapter->Drain.NextIdlePoll=NET_ADAPTER_DEADLINE_NONE;
    CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)==NET_ADAPTER_DEADLINE_NONE);
    f->Adapter->Drain.NextIdlePoll=f->Now+IDLE_MS;

    // A TX packet that stays at the driver is polled for after the short
    // interval, counted from its submission. TX that follows does not move it.
    f->Now+=200; start=f->Now; f->HoldTx=true; Send(f,1); CHECK(Rest(f)==start+POLL_MS);
    f->Now+=10; Send(f,2); CHECK(Rest(f)==start+POLL_MS && f->Drains==drains+1);
    r=CheckDue(f,start+POLL_MS,OP(DRAIN)); Handle(f,&r);
    CHECK(Rest(f)==f->Now+POLL_MS && f->Links==links); Cleanup(f);

    // A frame that completes leaves the idle poll alone.
    RunForDeadlines(f); start=f->Adapter->Drain.NextIdlePoll; Send(f,3); CHECK(Rest(f)==start); Cleanup(f);

    // A drain without an answer is sent again, and the next poll comes after the
    // usual interval.
    RunForDeadlines(f); CheckDue(f,f->Adapter->Drain.NextIdlePoll,OP(DRAIN));
    r=CheckDue(f,f->Now+RETRY_MS,OP(DRAIN)); Handle(f,&r); (void)Rest(f);
    r=CheckDue(f,f->Now+IDLE_MS,OP(DRAIN)); Handle(f,&r); (void)Rest(f);

    // Completions that are missing start a drain at once.
    f->DropPush=true; for(int i=0;i<4;++i) Record(f,&f->Rx[--f->RxCount],true,false);
    f->DropPush=false; Record(f,&f->Rx[--f->RxCount],true,false); f->RxCallbacks=0; drains=f->Drains;
    Deliver(f,0); CHECK(NetAdapterNextDeadline(f->Adapter,f->Now)<=f->Now);
    CHECK(Rest(f)==f->Now+IDLE_MS && f->Drains>drains && f->RxCallbacks==5);
    // One drain only fetches the records of one batch. While the driver is known
    // to have more, the next poll comes after the short interval, although only
    // RX buffers are out.
    f->Adapter->Window.Highest++; CheckDue(f,f->Now+POLL_MS,OP(DRAIN));
    Cleanup(f);

    // The poll also runs while the driver holds no packets at all.
    RunForDeadlines(f); f->Adapter->Rx.Target=0;
    while(f->RxCount) Record(f,&f->Rx[--f->RxCount],true,false);
    (void)Rest(f); CHECK(!Snapshot(f).Buffers.RxOutstanding && !Snapshot(f).Buffers.TxOutstanding);
    r=CheckDue(f,f->Adapter->Drain.NextIdlePoll,OP(DRAIN)); Handle(f,&r);
    CHECK(Rest(f)==f->Now+IDLE_MS); Cleanup(f); free(f);
    puts("Deadlines: polls and drains passed");
}

// Takes a session to its next poll and lets the driver answer it. A TX packet at
// the driver makes the short interval count.
static void Poll(struct Fake* f, bool traffic)
{
    NetAdapterRequest_t r=CheckDue(f,traffic?f->Adapter->Drain.NextPoll:f->Adapter->Drain.NextIdlePoll,OP(DRAIN));
    Handle(f,&r); (void)Rest(f);
}

// The event about a link change is lost. The next poll brings the change, on a port
// without traffic and on one with a TX packet at the driver. A link that netd knows
// is not reported again.
static void TestLostLinkIsRepaired(void)
{
    unsigned char bytes[64]={0};
    for(int traffic=0;traffic<2;++traffic) {
        struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); RunForDeadlines(f);
        if(traffic) { f->HoldTx=true; Send(f,1); (void)Rest(f); }
        CHECK(f->Links==1 && Snapshot(f).Link.status==CTT_NETADAPTER_LINK_STATUS_UP);
        f->NewLink=(struct ctt_netadapter_link){2,CTT_NETADAPTER_LINK_STATUS_DOWN,CTT_NETADAPTER_DUPLEX_UNKNOWN,0};
        Poll(f,traffic);
        CHECK(Snapshot(f).Link.sequence==2 && Snapshot(f).Link.status==CTT_NETADAPTER_LINK_STATUS_DOWN);
        CHECK(NetTestSessionSend(f->Adapter,bytes,64,0)==OS_ENOTCONNECTED);
        f->NewLink=(struct ctt_netadapter_link){3,CTT_NETADAPTER_LINK_STATUS_UP,CTT_NETADAPTER_DUPLEX_HALF,100000000};
        Poll(f,traffic);
        CHECK(Snapshot(f).Link.sequence==3 && Snapshot(f).Link.status==CTT_NETADAPTER_LINK_STATUS_UP);
        CHECK(Snapshot(f).Link.duplex==CTT_NETADAPTER_DUPLEX_HALF && Snapshot(f).Link.speed_bps==100000000);
        CHECK(f->Links==3);
        NetAdapterTestLogReset(); Poll(f,traffic); CHECK(f->Links==3);
        for(int i=0;i<5;++i) CHECK(!NetAdapterTestLogCount((const char*[]){"ERROR","WARN","NOTICE","DEBUG","TRACE"}[i]));
        f->HoldTx=false; f->AnyTx=true; OK(NetTestSessionSend(f->Adapter,bytes,64,2));
        Cleanup(f); free(f);
    }
}

// An answer that is older than the last event must not bring the old link back. A
// failed drain carries the link too.
static void TestLinkOfADrainEnd(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); NetAdapterRequest_t r; RunForDeadlines(f);
    f->NewLink=(struct ctt_netadapter_link){2,CTT_NETADAPTER_LINK_STATUS_DOWN,CTT_NETADAPTER_DUPLEX_UNKNOWN,0};
    r=CheckDue(f,f->Adapter->Drain.NextIdlePoll,OP(DRAIN)); Handle(f,&r); CHECK(f->Events==1);
    struct ctt_netadapter_link newer={3,CTT_NETADAPTER_LINK_STATUS_UP,CTT_NETADAPTER_DUPLEX_FULL,0};
    OK(NetAdapterLinkChanged(f->Adapter,2,&Session,&newer)); Deliver(f,0);
    CHECK(Snapshot(f).Link.sequence==3 && Snapshot(f).Link.status==CTT_NETADAPTER_LINK_STATUS_UP);

    (void)Rest(f); f->NewLink.sequence=4; r=CheckDue(f,f->Adapter->Drain.NextIdlePoll,OP(DRAIN)); Handle(f,&r);
    f->Queue[0].Status=OS_EINVALPARAMS; Deliver(f,0);
    CHECK(Snapshot(f).Link.sequence==4 && Snapshot(f).Link.status==CTT_NETADAPTER_LINK_STATUS_DOWN);
    (void)Rest(f); Cleanup(f);

    // A link or a fault that the contract does not know fails the session.
    for(int fault=0;fault<2;++fault) {
        RunForDeadlines(f); r=CheckDue(f,f->Adapter->Drain.NextIdlePoll,OP(DRAIN)); Handle(f,&r);
        NetAdapterEvent_t e=Pop(f,0); NetAdapterTestLogReset();
        if(fault) e.Fault=(oserr_t)__OS_ECOUNT; else e.Link.status=(enum ctt_netadapter_link_status)99;
        CHECK(NetAdapterEvent(f->Adapter,2,&e,f->Now)==OS_EPROTOCOL);
        CHECK(NetAdapterTestLogContains(fault?"has a fault that is not a status code":"which netd does not know"));
        CHECK(Snapshot(f).LastError==OS_EPROTOCOL); Cleanup(f);
    }
    free(f);
}

// The fault event is lost. The next poll fails the session with the fault, on an idle
// port, with a TX packet at the driver and with no packet there at all. The fault is
// taken once, whichever report comes first.
static void TestLostFaultFailsTheSession(void)
{
    const struct ctt_netadapter_fault fault={.status=OS_EDEVFAULT}, later={.status=OS_EBUSY};
    for(int port=0;port<3;++port) {
        struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); NetAdapterRequest_t r; RunForDeadlines(f);
        if(port==1) { f->HoldTx=true; Send(f,1); (void)Rest(f); }
        if(port==2) {
            f->Adapter->Rx.Target=0; while(f->RxCount) Record(f,&f->Rx[--f->RxCount],true,false);
            (void)Rest(f);
        }
        f->Fault=OS_EDEVFAULT; NetAdapterTestLogReset();
        r=CheckDue(f,port==1?f->Adapter->Drain.NextPoll:f->Adapter->Drain.NextIdlePoll,OP(DRAIN)); Handle(f,&r);
        CHECK(Snapshot(f).State==NET_ADAPTER_RUNNING);
        Deliver(f,0); CHECK(Snapshot(f).LastError==OS_EDEVFAULT);
        CHECK(NetAdapterTestLogContains("the driver reported fault") && NetAdapterTestLogContains("(from a drain end)"));
        CHECK(NetAdapterTestLogCount("ERROR")==1);
        // The event arrives after all, and another fault behind it.
        NetAdapterReportFault(f->Adapter,&fault,""); NetAdapterReportFault(f->Adapter,&later,"");
        CHECK(NetAdapterTestLogCount("ERROR")==1 && Snapshot(f).LastError==OS_EDEVFAULT);
        CHECK(Next(f,&r) && r.Operation==OP(CLOSE)); Handle(f,&r);
        CHECK(Snapshot(f).State==NET_ADAPTER_CLOSED && Snapshot(f).LastError==OS_EDEVFAULT);
        OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live);

        // The event comes first here, and the drain end behind it changes nothing.
        RunForDeadlines(f); f->Fault=OS_EDEVFAULT;
        r=CheckDue(f,f->Adapter->Drain.NextIdlePoll,OP(DRAIN)); Handle(f,&r); NetAdapterTestLogReset();
        NetAdapterReportFault(f->Adapter,&fault,""); CHECK(!NetAdapterTestLogContains("drain end"));
        NetAdapterEvent_t e=Pop(f,0); CHECK(NetAdapterEvent(f->Adapter,2,&e,f->Now)==OS_ENOENT);
        CHECK(NetAdapterTestLogCount("ERROR")==1); Cleanup(f); free(f);
    }
    puts("Lost events: a lost link change and a lost fault are found by the next poll");
}

// Loses requests and events at random. The session must do nothing before its
// deadline, or the worker would sleep through that work.
static void TestNothingBeforeTheDeadline(void)
{
    uint32_t seed=1, jumps=0;
    #define RANDOM(n) ((seed=seed*1103515245u+12345u)>>16)%(n)
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f);
    for(int session=0;session<200;++session) {
        CreateForDeadlines(f);
        for(int i=0;i<60 && Snapshot(f).State!=NET_ADAPTER_CLOSED && f->Highest<100 && f->Consumed<100;++i) {
            NetAdapterRequest_t r; uint32_t action=RANDOM(12);
            enum NetAdapterState state=Snapshot(f).State;
            if(state==NET_ADAPTER_QUARANTINED) { OK(NetAdapterDriverEnded(f->Adapter)); break; }
            if(state==NET_ADAPTER_RUNNING && action<3 && Snapshot(f).Buffers.TxFree) Send(f,0);
            if(state==NET_ADAPTER_RUNNING && action==4 && f->RxCount) Record(f,&f->Rx[--f->RxCount],true,false);
            if(state==NET_ADAPTER_RUNNING && action==5) NetAdapterRefreshCounters(f->Adapter);
            if(action==6 && i>40) NetAdapterClose(f->Adapter);
            f->DropAck=RANDOM(4)==0; f->DropPush=RANDOM(4)==0; f->HoldTx=false; f->TxCallbacks=0;
            for(int turn=0;turn<200;++turn) {
                if(f->Events) { if(RANDOM(8)==0) (void)Pop(f,0); else Deliver(f,0); continue; }
                if(Next(f,&r)) { if(RANDOM(8)) Handle(f,&r); continue; }
                if(NetAdapterNextDeadline(f->Adapter,f->Now)>f->Now) break;
                CHECK(turn<199);
            }
            uint64_t deadline=NetAdapterNextDeadline(f->Adapter,f->Now);
            if(deadline==NET_ADAPTER_DEADLINE_NONE) deadline=f->Now+2*IDLE_MS;
            enum NetAdapterState resting=Snapshot(f).State;
            for(f->Now++;f->Now<deadline;f->Now++) CHECK(!Next(f,&r) && Snapshot(f).State==resting);
            jumps++;
        }
        f->Events=0; f->DropPush=f->DropAck=false;
        if(Snapshot(f).State==NET_ADAPTER_QUARANTINED) OK(NetAdapterDriverEnded(f->Adapter));
        Cleanup(f);
    }
    #undef RANDOM
    CHECK(jumps>1000); free(f);
    puts("Deadlines: a session with random losses does nothing before its deadline");
}

// The link can change and the driver can fault between OPEN and the time the registry
// can match events. Those events are lost, so the first poll follows OPEN at once.
static void TestFirstPollFollowsOpen(void)
{
    for(int fault=0;fault<2;++fault) {
        struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); NetAdapterRequest_t r; CreateForDeadlines(f);
        f->NewLink=(struct ctt_netadapter_link){2,CTT_NETADAPTER_LINK_STATUS_DOWN,CTT_NETADAPTER_DUPLEX_FULL,0};
        if(fault) f->Fault=OS_EDEVFAULT;
        r=Find(f,OP(OPEN)); Handle(f,&r); CHECK(Snapshot(f).Link.sequence==1);
        CHECK(Next(f,&r) && r.Operation==OP(DRAIN)); Handle(f,&r); Deliver(f,0);
        CHECK(Snapshot(f).Link.sequence==2 && Snapshot(f).Link.status==CTT_NETADAPTER_LINK_STATUS_DOWN);
        if(fault) CHECK(Snapshot(f).LastError==OS_EDEVFAULT && Next(f,&r) && r.Operation==OP(CLOSE));
        else { Until(f,NET_ADAPTER_RUNNING); CHECK(f->Drains<=2); }
        Cleanup(f); free(f);
    }
}

int main(void)
{
    TestStateCallback(); TestPipeline(); TestReplayAndRecovery(); TestAckLossAndPartialAdmission();
    TestMalformedAndForeign(); TestQuarantine(); TestBusyAndSetupFailure();
    TestDriverEnded(); TestDriverEndedInEveryState();
    TestSameIdInBothDirections(); TestIdleAckReplay(); TestDrainLoss(); TestDrainStaysOpenUntilItsEnd();
    TestLostLinkIsRepaired(); TestLinkOfADrainEnd(); TestLostFaultFailsTheSession(); TestFirstPollFollowsOpen();
    TestCloseWindowAndLink();
    TestOpenRefused(); TestOpenWithoutAnswer(); TestOpenWithOtherFeatures();
    TestMalformedAdmissionAndProgress();
    TestChecksumOffload(); TestDirtySlotChecksum(); TestRetentionLimit();
    TestRequestDeadlines(); TestPollDeadlines(); TestNothingBeforeTheDeadline();
    puts("net_adapter_test: sessions passed"); return 0;
}
