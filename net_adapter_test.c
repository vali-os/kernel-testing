/** Deterministic v3 controller model: batches and events are independently queued.
 * Tests can delay/reorder/drop delivery without changing driver execution. Real
 * session/pool code owns all leases; the fake maps actual mock SHM for RX/TX.
 */
#include "session.h"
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
    uint64_t Now, Run, Consumed, Retired, Highest, AckCompletion;
    struct ctt_netadapter_pool Pools[2];
    struct ctt_netadapter_packet Rx[16];
    uint32_t RxCount, Published, TxCallbacks, RxCallbacks, Events, Drains;
    uint64_t Cookies[64]; oserr_t Status[64];
    uint32_t States; enum NetAdapterState StateOrder[32]; NetAdapterStatus_t LastStatus;
    bool Running, StopGate, RejectOne, Busy, FailClose, DropAck, DropPush;
    // Checksum model: features the driver offers, what OPEN asked for, the
    // result put on RX completions, and the last result ReceivePacket saw.
    // AnyTx skips the TX byte check for frames whose checksum netd filled.
    uint64_t Features, OpenFeatures; uint32_t RxFlags, SeenFlags; uint16_t RxSum, SeenSum;
    bool AnyTx; struct ctt_netadapter_packet LastTx;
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
    return (struct ctt_netadapter_info){ .port_count=1, .min_version=3, .max_version=3,
        .framing=CTT_NETADAPTER_FRAMING_ETHERNET, .medium=CTT_NETADAPTER_MEDIUM_VIRTUAL,
        .min_mtu=576, .max_mtu=1500, .current_mtu=1500, .max_frame_size=1514,
        .buffer_alignment=64, .required_headroom=17, .required_tailroom=7,
        .max_pools=2, .max_pool_bytes=131072, .max_registered_bytes=262144,
        .max_slots_per_pool=16, .max_queue_pairs=1, .max_segments=1,
        .max_batch_size=2, .max_pending_batches=4, .max_outstanding_tx=8,
        .max_outstanding_rx=8, .max_unacked_completions=16, .min_rx_slots=2 };
}
static void Create(struct Fake* f)
{
    memset(f,0,sizeof(*f)); NetAdapterConfig_t c; NetAdapterConfigInitializeDefault(&c);
    c.TxSlots=c.RxSlots=8; c.RetryMilliseconds=20; c.PollMilliseconds=30;
    NetAdapterCallbacks_t cb={.ReceivePacket=RxPacket,.Transmitted=Tx,.State=State,.Context=f};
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
                CHECK(!(r.Value & ~f->Features)); f->OpenFeatures=r.Value; reply.Value=r.Value;
                reply.Session=Session; reply.Link=(struct ctt_netadapter_link){1,CTT_NETADAPTER_LINK_STATUS_UP,CTT_NETADAPTER_DUPLEX_FULL,1000000000}; break;
            case OP(REGISTER_POOL): f->Pools[r.Pool.direction==TX?0:1]=r.Pool; reply.PoolId=r.Pool.direction==TX?100:101; break;
            case OP(CONFIGURE): break;
            case OP(PREPARE_RUN): CHECK(r.Run==f->Run+1); f->Run=r.Run; f->StopGate=false; break;
            case OP(START_RUN): CHECK(r.Run==f->Run && r.Value==f->Consumed && f->RxCount>=2); f->Running=true; break;
            case OP(STOP_RUN):
                CHECK(r.Run==f->Run && r.Value==f->Consumed);
                f->StopGate=true; f->Running=false;
                while(f->RxCount) Record(f,&f->Rx[--f->RxCount],true,true);
                reply.Value=f->Highest; break;
            case OP(CLOSE):
                if(f->FailClose) reply.Status=OS_EDEVFAULT;
                else { f->StopGate=true; f->RxCount=0; }
                break;
            case OP(GET_LINK): reply.Link=(struct ctt_netadapter_link){1,CTT_NETADAPTER_LINK_STATUS_UP,CTT_NETADAPTER_DUPLEX_FULL,1000000000}; break;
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
            .Through=r.After+count,.Count=count,.Highest=f->Highest});
    } else {
        CHECK(r.Operation==OP(POST_RX_BATCH) || r.Operation==OP(SUBMIT_TX_BATCH));
        CHECK(r.Value<MAX);
        NetAdapterEvent_t e={.Operation=OP(EVENT_BATCH_ADMITTED),.Id=r.Value,.Run=r.Run};
        if(r.Value<=f->Retired || r.Run!=f->Run) e.Status=OS_ENOENT;
        else if(r.Value<=f->Consumed) {
            struct Cached* cache=&f->Cache[r.Value];
            CHECK(cache->Request.Operation==r.Operation && cache->Request.Count==r.Count);
            CHECK(!memcmp(cache->Request.Packets,r.Packets,r.Count*sizeof(r.Packets[0])));
            e=cache->Event;
        } else if(f->Busy || r.Value!=f->Consumed+1 || f->Consumed-f->Retired>=4) e.Status=OS_EBUSY;
        else {
            CHECK(!f->StopGate); if(r.Operation==OP(SUBMIT_TX_BATCH)) CHECK(f->Running);
            f->Consumed++; e.Count=r.Count;
            for(uint32_t i=0;i<r.Count;++i) {
                e.Admissions[i].id=r.Packets[i].id;
                if(f->RejectOne) { e.Admissions[i].status=OS_EBUFFER; f->RejectOne=false; continue; }
                f->Published++;
                if(r.Operation==OP(POST_RX_BATCH)) { CHECK(f->RxCount<16); f->Rx[f->RxCount++]=r.Packets[i]; }
                else Record(f,&r.Packets[i],false,false); // completion deliberately precedes admission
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
    CHECK(f->States >= 3 && f->StateOrder[f->States-1]==NET_ADAPTER_RUNNING);
    for(uint32_t i=1;i<f->States;++i) CHECK(f->StateOrder[i]!=f->StateOrder[i-1]);
    CHECK(f->StateOrder[0]==NET_ADAPTER_OPEN);
    NetAdapterSnapshot_t snapshot=Snapshot(f);
    CHECK(f->LastStatus.Mtu==snapshot.Mtu && snapshot.Mtu==1500);
    // The status names the slots of the TX pool: the eight that were asked
    // for, which the driver limit of sixteen allows.
    CHECK(f->LastStatus.TxSlots==8);
    CHECK(f->LastStatus.Mac[0]==snapshot.Info.current_mac.octet0);
    CHECK(f->LastStatus.Mac[5]==snapshot.Info.current_mac.octet5);
    CHECK(f->RxCallbacks==0 && f->TxCallbacks==0);
    // Stops and starts are reported too. They are changed by the scheduler.
    uint32_t before=f->States; NetAdapterStop(f->Adapter); Until(f,NET_ADAPTER_STOPPED);
    CHECK(f->States>before && f->StateOrder[f->States-1]==NET_ADAPTER_STOPPED);
    OK(NetAdapterStart(f->Adapter)); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    CHECK(f->StateOrder[f->States-1]==NET_ADAPTER_RUNNING);
    uint32_t seen=f->States; NetAdapterClose(f->Adapter); Until(f,NET_ADAPTER_CLOSED);
    CHECK(f->States>seen && f->StateOrder[f->States-1]==NET_ADAPTER_CLOSED);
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
    Settle(f); NetAdapterStop(f->Adapter); Until(f,NET_ADAPTER_STOPPED);
    uint64_t run=Snapshot(f).Run; OK(NetAdapterStart(f->Adapter)); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    CHECK(Snapshot(f).Run==run+1);
    NetAdapterEvent_t stale={.Operation=OP(EVENT_BATCH_ADMITTED),.Session=Session,.Run=run,.Id=first.Value,.Progress=Progress(f)};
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
    CHECK(NetAdapterTestLogContains("did not answer request") && NetAdapterTestLogContains("is quarantined"));
    CHECK(NetAdapterTestLogCount("ERROR")==2);
    OK(NetAdapterRetry(f->Adapter)); CHECK(Next(f,&r)); Handle(f,&r); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    NetAdapterTestLogReset();
    f->FailClose=true; NetAdapterClose(f->Adapter); Until(f,NET_ADAPTER_QUARANTINED);
    CHECK(NetAdapterTestLogContains("the driver refused request") && NetAdapterTestLogContains("is quarantined"));
    CHECK(g_netShm.Live==2 && NetAdapterDestroy(&f->Adapter)==OS_EBUSY);
    f->FailClose=false; OK(NetAdapterRetry(f->Adapter)); Until(f,NET_ADAPTER_CLOSED);
    OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); free(f);
}
static void TestBusyAndSetupFailure(void)
{
    struct Fake* f=calloc(1,sizeof(*f)); CHECK(f); Create(f); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    f->Busy=true; Send(f,3); Until(f,NET_ADAPTER_CLOSED);
    CHECK(f->TxCallbacks==1 && f->Status[0]==OS_ECANCELLED); OK(NetAdapterDestroy(&f->Adapter));
    Create(f); g_netShm.FailCall=g_netShm.Calls+2; Until(f,NET_ADAPTER_CLOSED);
    g_netShm.FailCall=0; OK(NetAdapterDestroy(&f->Adapter)); CHECK(!g_netShm.Live); free(f);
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

static void TestStopWindowAndLink(void)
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
    NetAdapterStop(f->Adapter);
    NetAdapterRequest_t r;
    if(Next(f,&r)) { CHECK(r.Operation!=OP(STOP_RUN)); Handle(f,&r); }
    CHECK(f->TxCallbacks==1 && f->Cookies[0]==99 && f->Status[0]==OS_ECANCELLED);
    // Asking to stop again after the driver answered STOP_RUN changes nothing,
    // so the driver gets STOP_RUN exactly once.
    uint32_t stops=0;
    for(int i=0;i<1000 && Snapshot(f).State!=NET_ADAPTER_STOPPED;++i) {
        if(f->Events) Deliver(f,0);
        if(Next(f,&r)) { stops+=r.Operation==OP(STOP_RUN); Handle(f,&r); }
        if(f->StopGate) NetAdapterStop(f->Adapter);
        f->Now++;
    }
    CHECK(Snapshot(f).State==NET_ADAPTER_STOPPED && stops==1);
    CHECK(f->TxCallbacks==5 && f->StopGate && !f->RxCount);
    OK(NetAdapterStart(f->Adapter)); Until(f,NET_ADAPTER_RUNNING); Settle(f);
    CHECK(Snapshot(f).Run==2); Cleanup(f); free(f);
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
    c.TxSlots=c.RxSlots=8; c.RetryMilliseconds=20; c.PollMilliseconds=30;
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
        c.RetryMilliseconds=20; c.PollMilliseconds=30;
        NetAdapterCallbacks_t cb={.ReceivePacket=RxPacket,.Transmitted=Tx,.State=State,.Context=f};
        OK(NetAdapterCreate(1,2,0,&c,&cb,&f->Adapter));
        Until(f,NET_ADAPTER_RUNNING);
        CHECK(Snapshot(f).RxRetentionLimit==cases[i].Expected);
        Cleanup(f); free(f);
    }
    puts("Retention limit: a quarter of the RX pool stays with the driver passed");
}

int main(void)
{
    TestStateCallback(); TestPipeline(); TestReplayAndRecovery(); TestAckLossAndPartialAdmission();
    TestMalformedAndForeign(); TestQuarantine(); TestBusyAndSetupFailure();
    TestIdleAckReplay(); TestDrainLoss(); TestDrainStaysOpenUntilItsEnd(); TestStopWindowAndLink();
    TestMalformedAdmissionAndProgress();
    TestChecksumOffload(); TestDirtySlotChecksum(); TestRetentionLimit();
    puts("net_adapter_test: v3 sessions passed"); return 0;
}
