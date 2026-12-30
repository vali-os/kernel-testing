/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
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
 * Network throughput test, the guest. A test program, never part of the normal
 * system: testing/sdtransfer_image.py --program netthroughput builds it and puts it
 * into a test image. processd starts it from the initial ramdisk as a service
 * during boot. The other side is testing/net/throughput_peer.py on a Linux machine
 * in the same network.
 *
 * The program takes no arguments and waits for no key. Once a second it sends a
 * hello to 255.255.255.255. The peer answers with the first run, and after that the
 * peer decides what happens (see message.h):
 *
 *   1. The peer asks for a run: directions, datagram size and length.
 *   2. The guest resets its counters and answers that it is ready.
 *   3. The load runs. The guest counts what it receives, or sends as fast as its
 *      socket takes datagrams, or both. It also sends probes of the peer back.
 *   4. The peer ends the run and says what it sent and received. The same message on
 *      the data socket stops the counting. The guest logs one line per direction
 *      and answers with its counters.
 *
 * The peer can be stopped and started again at any time.
 *
 * Receiving and sending have a socket, a job and an execution unit each, so they do
 * not wait for each other. The control job runs on the unit of the service. Nothing
 * is logged while a run is on, and the receive path makes no call besides recvfrom,
 * so the test does not measure itself.
 *
 * Lines in the log:
 *   netthroughput: waiting for the peer
 *   netthroughput: THROUGHPUT side=guest run=<n> direction=<d> size=<bytes>
 *       seconds=<s> sent=<n> datagrams=<n> bytes=<n> lost=<n> rate=<datagrams/s>
 *       mbit=<Mbit/s> <counters of the guest>
 *   netthroughput: FAIL <reason>
 * A THROUGHPUT line is one line. datagrams, bytes, rate and mbit are what
 * arrived. bytes and mbit are UDP payload only. The peer prints the same line
 * with side=peer. direction is receive, send, both-receive or both-send, seen from
 * the guest.
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <errno.h>
// internet.h declares struct in_addr, which bits.h uses.
#include <inet/internet.h>
#include <inet/bits.h>
#include <io.h>
#include <os/services/lookup.h>
#include <os/time.h>
#include <os/usched/job.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "message.h"

// How long to wait for netd, and how often and how far apart to try to open the
// first socket. netd takes Internet sockets a moment after its service is up.
#define __NETD_LIMIT_MS     60000U
#define __SOCKET_ATTEMPTS   100
#define __SOCKET_RETRY_US   100000U

#define __HELLO_INTERVAL_US 1000000U

// The datagram sizes and the run length that the guest accepts. The largest
// datagram fills an Ethernet frame with an MTU of 1500.
#define __SIZE_MIN 64U
#define __SIZE_MAX 1472U
#define __RUN_MAX_MS 60000U

// The sender reads the clock once per this many datagrams, as a read is a system
// call.
#define __SENDS_PER_CLOCK_READ 32U

enum RunState {
    // No peer has asked for a run yet.
    RUN_NONE,
    // The guest counts and sends.
    RUN_ACTIVE,
    // The peer ended the run and the lines are in the log.
    RUN_REPORTED
};

enum ReceiverState {
    // Data datagrams are not counted, so the counters do not change.
    RECEIVER_STOPPED,
    // The datagrams of the run are counted.
    RECEIVER_COUNTING
};

enum SenderState {
    SENDER_IDLE,
    SENDER_RUNNING
};

/**
 * @brief The run the peer asked for. Only the control job uses it, except that the
 * sender reads it while its state is SENDER_RUNNING.
 */
typedef struct Run {
    enum RunState      State;
    MessageHeader_t    Header;
    uint32_t           Milliseconds;
    struct sockaddr_in PeerData;
} Run_t;

/**
 * @brief What the receive job has counted in the run Run. The control job sets
 * everything back while State is RECEIVER_STOPPED, and sets RECEIVER_COUNTING last. The
 * peer sends no data of the run before the MESSAGE_READY that follows. From then on
 * only the receive job writes. It stops at the MESSAGE_END in its own socket. That
 * message is behind every datagram that arrived before it, so all of them are
 * counted, and every later read of the counters gives the same numbers.
 */
typedef struct ReceiveCounters {
    _Atomic(int)      State;
    _Atomic(uint32_t) Run;
    _Atomic(uint32_t) Size;
    _Atomic(uint32_t) Datagrams;
    // The sequence number that should come next.
    _Atomic(uint32_t) NextSequence;
    // How often a sequence number was higher than the next one.
    _Atomic(uint32_t) Gaps;
    // Datagrams with a sequence number lower than the next one.
    _Atomic(uint32_t) Late;
    // Datagrams that are not of this test or have the wrong size.
    _Atomic(uint32_t) Bad;
} ReceiveCounters_t;

/**
 * @brief What the send job did in the last run. The control job may read and reset
 * it while State is SENDER_IDLE.
 */
typedef struct SendCounters {
    _Atomic(int) State;
    uint32_t     Datagrams;
    uint32_t     Microseconds;
    uint32_t     Failed;
} SendCounters_t;

static int               g_controlSocket = -1;
static int               g_receiveSocket = -1;
static int               g_sendSocket = -1;
static int               g_helloSocket = -1;
static Run_t             g_run;
static ReceiveCounters_t g_received;
static SendCounters_t    g_sent;

// The jobs have small stacks, so each has its buffer here. One byte more than the
// largest datagram shows a datagram that is too long.
static uint8_t g_controlBuffer[__SIZE_MAX + 1];
static uint8_t g_receiveBuffer[__SIZE_MAX + 1];
static uint8_t g_sendBuffer[__SIZE_MAX];

static struct sockaddr_in
__Address(
    _In_ uint32_t address,
    _In_ uint16_t port)
{
    struct sockaddr_in result;

    memset(&result, 0, sizeof(result));
    result.sin_len = sizeof(result);
    result.sin_family = AF_INET;
    result.sin_port = htons(port);
    result.sin_addr.s_addr = htonl(address);
    return result;
}

static oserr_t
__NowMicroseconds(
    _Out_ uint64_t* microsecondsOut)
{
    OSTimestamp_t time;
    oserr_t       oserr;

    oserr = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (oserr != OS_EOK) {
        ERROR("netthroughput: FAIL reading the clock: %u", oserr);
        return oserr;
    }
    *microsecondsOut = ((uint64_t)time.Seconds * 1000000U) + ((uint64_t)time.Nanoseconds / 1000U);
    return OS_EOK;
}

// Sends the datagrams of a run until its time is over. Every call that fails is
// counted, and the first one ends the run, as the next would fail the same way.
static void
__SendLoad(void)
{
    uint64_t start;
    uint64_t now;
    uint64_t limit = (uint64_t)g_run.Milliseconds * 1000U;
    uint32_t size = g_run.Header.Size;
    uint32_t sequence = 0;
    intmax_t count;

    if (__NowMicroseconds(&start) != OS_EOK) {
        g_sent.Failed++;
        return;
    }

    do {
        for (unsigned int i = 0; i < __SENDS_PER_CLOCK_READ; i++) {
            MessageWriteSequence(&g_sendBuffer[0], sequence);
            count = sendto(
                g_sendSocket,
                &g_sendBuffer[0],
                size,
                0,
                (const struct sockaddr*)&g_run.PeerData,
                sizeof(g_run.PeerData)
            );
            if (count != (intmax_t)size) {
                ERROR("netthroughput: FAIL sending datagram %u: %lli, errno %i", sequence, (long long)count, errno);
                g_sent.Failed++;
                break;
            }
            sequence++;
        }
        if (__NowMicroseconds(&now) != OS_EOK) {
            g_sent.Failed++;
            break;
        }
    } while (g_sent.Failed == 0 && now - start < limit);

    g_sent.Datagrams = sequence;
    if (now > start) {
        g_sent.Microseconds = (uint32_t)(now - start);
    }
}

static void
__SendJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    __SendLoad();
    atomic_store(&g_sent.State, SENDER_IDLE);
}

static oserr_t
__StartSending(void)
{
    struct usched_job_parameters parameters;
    MessageHeader_t              header = g_run.Header;

    header.Type = MESSAGE_DATA;
    header.Sequence = 0;
    memset(&g_sendBuffer[0], 0, sizeof(g_sendBuffer));
    MessageWriteHeader(&g_sendBuffer[0], &header);

    // A detached job has an execution unit of its own.
    atomic_store(&g_sent.State, SENDER_RUNNING);
    usched_job_parameters_init(&parameters);
    usched_job_parameters_set_detached(&parameters, true);
    if (usched_job_queue3(__SendJob, NULL, &parameters) == UUID_INVALID) {
        ERROR("netthroughput: FAIL starting the send job: errno %i", errno);
        atomic_store(&g_sent.State, SENDER_IDLE);
        g_sent.Failed++;
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Adds one to a counter that only this job writes, without a locked instruction.
static void
__Count(
    _InOut_ _Atomic(uint32_t)* counter)
{
    atomic_store_explicit(counter, atomic_load_explicit(counter, memory_order_relaxed) + 1, memory_order_relaxed);
}

static void
__CountDatagram(
    _In_ size_t length)
{
    MessageHeader_t header;
    uint32_t        next;

    // Nothing is counted between two runs. This is read first, as the control job
    // sets it last.
    if (atomic_load_explicit(&g_received.State, memory_order_acquire) != RECEIVER_COUNTING) {
        return;
    }
    if (!MessageReadHeader(&g_receiveBuffer[0], length, &header) ||
        (header.Type != MESSAGE_DATA && header.Type != MESSAGE_END)) {
        __Count(&g_received.Bad);
        return;
    }
    // A datagram of an earlier run can still arrive.
    if (header.Run != atomic_load_explicit(&g_received.Run, memory_order_relaxed)) {
        return;
    }
    if (header.Type == MESSAGE_END) {
        // The release makes the counters visible to the control job.
        atomic_store_explicit(&g_received.State, RECEIVER_STOPPED, memory_order_release);
        return;
    }
    if (length != atomic_load_explicit(&g_received.Size, memory_order_relaxed)) {
        __Count(&g_received.Bad);
        return;
    }

    __Count(&g_received.Datagrams);
    next = atomic_load_explicit(&g_received.NextSequence, memory_order_relaxed);
    if (header.Sequence < next) {
        __Count(&g_received.Late);
        return;
    }
    if (header.Sequence > next) {
        __Count(&g_received.Gaps);
    }
    atomic_store_explicit(&g_received.NextSequence, header.Sequence + 1, memory_order_relaxed);
}

static void
__ReceiveJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    intmax_t count;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    for (;;) {
        count = recvfrom(g_receiveSocket, &g_receiveBuffer[0], sizeof(g_receiveBuffer), 0, NULL, NULL);
        if (count < 0) {
            ERROR("netthroughput: FAIL receiving data: errno %i", errno);
            return;
        }
        __CountDatagram((size_t)count);
    }
}

// Sends a control message. A failure is logged. The peer asks again for an answer
// that does not come.
static void
__SendMessage(
    _In_ int                       socket,
    _In_ const uint8_t*            message,
    _In_ const struct sockaddr_in* address)
{
    intmax_t count;

    count = sendto(socket, message, MESSAGE_SIZE, 0, (const struct sockaddr*)address, sizeof(*address));
    if (count != (intmax_t)MESSAGE_SIZE) {
        ERROR("netthroughput: FAIL sending message %u: %lli, errno %i", message[4], (long long)count, errno);
    }
}

static void
__HandleRun(
    _In_ const MessageHeader_t*    header,
    _In_ const struct sockaddr_in* source)
{
    MessageHeader_t ready = *header;
    uint32_t        milliseconds = MessageReadValue(&g_controlBuffer[0], 0);
    uint32_t        dataPort = MessageReadValue(&g_controlBuffer[0], 1);
    uint8_t         message[MESSAGE_SIZE] = { 0 };

    if (header->Size < __SIZE_MIN || header->Size > __SIZE_MAX || milliseconds == 0 ||
        milliseconds > __RUN_MAX_MS || dataPort == 0 || dataPort > UINT16_MAX) {
        ERROR("netthroughput: FAIL the peer asked for %u ms with %u bytes to port %u",
              milliseconds, header->Size, dataPort);
        return;
    }

    // The peer repeats the request until it gets the answer. Only the first one
    // starts the run. While the load of an earlier run is still sent, there is no
    // answer, so the peer asks again.
    if (g_run.State == RUN_NONE || header->Run != g_run.Header.Run) {
        if (atomic_load(&g_sent.State) != SENDER_IDLE) {
            return;
        }
        g_run.State = RUN_ACTIVE;
        g_run.Header = *header;
        g_run.Milliseconds = milliseconds;
        g_run.PeerData = *source;
        g_run.PeerData.sin_port = htons((uint16_t)dataPort);

        g_sent.Datagrams = 0;
        g_sent.Microseconds = 0;
        g_sent.Failed = 0;
        atomic_store(&g_received.State, RECEIVER_STOPPED);
        atomic_store(&g_received.Datagrams, 0);
        atomic_store(&g_received.NextSequence, 0);
        atomic_store(&g_received.Gaps, 0);
        atomic_store(&g_received.Late, 0);
        atomic_store(&g_received.Bad, 0);
        atomic_store(&g_received.Size, header->Size);
        atomic_store(&g_received.Run, header->Run);
        // The state comes last, as the receive job starts to count with it.
        atomic_store(&g_received.State, RECEIVER_COUNTING);

        if ((header->Directions & THROUGHPUT_SEND) != 0 && __StartSending() != OS_EOK) {
            // The failure is in the counters, which the peer gets at the end.
            WARNING("netthroughput: run %u goes on without sending", header->Run);
        }
    }

    // The answer leaves from the data socket. Its source tells the peer where to
    // send the load, also through the address translation of QEMU.
    ready.Type = MESSAGE_READY;
    MessageWriteHeader(&message[0], &ready);
    __SendMessage(g_receiveSocket, &message[0], source);
}

// Logs the result of one direction. microseconds is the time the sender needed.
static void
__LogResult(
    _In_ const char* direction,
    _In_ uint32_t    sent,
    _In_ uint32_t    received,
    _In_ uint32_t    microseconds,
    _In_ const char* counters)
{
    uint64_t bytes = (uint64_t)received * g_run.Header.Size;
    uint64_t rate = 0;
    uint64_t centiMbit = 0;

    if (microseconds != 0) {
        rate = ((uint64_t)received * 1000000U) / microseconds;
        // One bit per microsecond is one Mbit/s. This is in hundredths of it.
        centiMbit = (bytes * 800U) / microseconds;
    }
    NOTICE("netthroughput: THROUGHPUT side=guest run=%u direction=%s size=%u seconds=%u.%03u sent=%u "
           "datagrams=%u bytes=%llu lost=%lli rate=%llu mbit=%llu.%02llu %s",
           g_run.Header.Run, direction, g_run.Header.Size, microseconds / 1000000U,
           (microseconds / 1000U) % 1000U, sent, received, (unsigned long long)bytes,
           (long long)sent - (long long)received, (unsigned long long)rate,
           (unsigned long long)(centiMbit / 100U), (unsigned long long)(centiMbit % 100U), counters);
}

// Logs the lines of the run that just ended. The message of the peer holds the
// numbers of its side.
static void
__LogRun(
    _In_ int socketError)
{
    bool     both = g_run.Header.Directions == (THROUGHPUT_RECEIVE | THROUGHPUT_SEND);
    uint32_t peerSent = MessageReadValue(&g_controlBuffer[0], 0);
    uint32_t peerMicroseconds = MessageReadValue(&g_controlBuffer[0], 1);
    uint32_t peerReceived = MessageReadValue(&g_controlBuffer[0], 2);
    char     counters[64];

    if ((g_run.Header.Directions & THROUGHPUT_RECEIVE) != 0) {
        snprintf(&counters[0], sizeof(counters), "gaps=%u late=%u bad=%u",
                 atomic_load(&g_received.Gaps), atomic_load(&g_received.Late), atomic_load(&g_received.Bad));
        __LogResult(both ? "both-receive" : "receive", peerSent, atomic_load(&g_received.Datagrams),
                    peerMicroseconds, &counters[0]);
    }
    if ((g_run.Header.Directions & THROUGHPUT_SEND) != 0) {
        snprintf(&counters[0], sizeof(counters), "failed=%u so_error=%i", g_sent.Failed, socketError);
        __LogResult(both ? "both-send" : "send", g_sent.Datagrams, peerReceived, g_sent.Microseconds,
                    &counters[0]);
    }
}

// Reads and clears the last error that netd kept for the send socket. This is all
// that a program can learn about the datagrams netd did not send.
static int
__TakeSendError(void)
{
    int       error = 0;
    socklen_t length = sizeof(error);

    if (getsockopt(g_sendSocket, SOL_SOCKET, SO_ERROR, &error, &length) != 0) {
        ERROR("netthroughput: FAIL reading SO_ERROR: errno %i", errno);
        return -1;
    }
    return error;
}

static void
__HandleEnd(
    _In_ const MessageHeader_t*    header,
    _In_ const struct sockaddr_in* source)
{
    static int      socketError;
    MessageHeader_t result = *header;
    uint8_t         message[MESSAGE_SIZE] = { 0 };

    // Without an answer the peer asks again. So a sender that is not done yet, or a
    // receive job that has not reached the end of its socket, only delays the result.
    if (g_run.State == RUN_NONE || header->Run != g_run.Header.Run ||
        atomic_load(&g_sent.State) != SENDER_IDLE ||
        atomic_load(&g_received.State) != RECEIVER_STOPPED) {
        return;
    }
    if (g_run.State == RUN_ACTIVE) {
        g_run.State = RUN_REPORTED;
        socketError = __TakeSendError();
        __LogRun(socketError);
    }

    result.Type = MESSAGE_RESULT;
    MessageWriteHeader(&message[0], &result);
    MessageWriteValue(&message[0], 0, atomic_load(&g_received.Datagrams));
    MessageWriteValue(&message[0], 1, atomic_load(&g_received.Gaps));
    MessageWriteValue(&message[0], 2, atomic_load(&g_received.Late));
    MessageWriteValue(&message[0], 3, atomic_load(&g_received.Bad));
    MessageWriteValue(&message[0], 4, g_sent.Datagrams);
    MessageWriteValue(&message[0], 5, g_sent.Microseconds);
    MessageWriteValue(&message[0], 6, g_sent.Failed);
    MessageWriteValue(&message[0], 7, (uint32_t)socketError);
    __SendMessage(g_controlSocket, &message[0], source);
}

static void
__HandleMessage(
    _In_ size_t                    length,
    _In_ const struct sockaddr_in* source)
{
    MessageHeader_t header;

    // Anyone in the network can send to this port, so other datagrams are ignored.
    if (length != MESSAGE_SIZE || !MessageReadHeader(&g_controlBuffer[0], length, &header)) {
        return;
    }

    switch (header.Type) {
        case MESSAGE_RUN:
            __HandleRun(&header, source);
            break;
        case MESSAGE_END:
            __HandleEnd(&header, source);
            break;
        case MESSAGE_PROBE:
            header.Type = MESSAGE_ECHO;
            MessageWriteHeader(&g_controlBuffer[0], &header);
            __SendMessage(g_controlSocket, &g_controlBuffer[0], source);
            break;
        default:
            break;
    }
}

static void
__ControlJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct sockaddr_in source;
    socklen_t          sourceLength;
    intmax_t           count;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    for (;;) {
        sourceLength = sizeof(source);
        count = recvfrom(g_controlSocket, &g_controlBuffer[0], sizeof(g_controlBuffer), 0,
                         (struct sockaddr*)&source, &sourceLength);
        if (count < 0) {
            ERROR("netthroughput: FAIL receiving a message: errno %i", errno);
            return;
        }
        if (sourceLength == sizeof(source)) {
            __HandleMessage((size_t)count, &source);
        }
    }
}

// Opens a datagram socket and binds it to a port on every address. Port 0 leaves
// the choice to netd. Returns -1 after a logged failure.
static int
__OpenSocket(
    _In_ uint16_t port)
{
    struct sockaddr_in local = __Address(INADDR_ANY, port);
    int                iod = -1;

    for (int attempt = 0; attempt < __SOCKET_ATTEMPTS; attempt++) {
        iod = socket(AF_INET, SOCK_DGRAM, 0);
        if (iod >= 0) {
            break;
        }
        if (usched_job_sleep_us(__SOCKET_RETRY_US) != 0) {
            WARNING("netthroughput: could not sleep before the next socket: errno %i", errno);
        }
    }
    if (iod < 0) {
        ERROR("netthroughput: FAIL opening a socket: errno %i", errno);
        return -1;
    }

    if (bind(iod, (const struct sockaddr*)&local, sizeof(local)) != 0) {
        ERROR("netthroughput: FAIL binding to port %u: errno %i", port, errno);
        if (close(iod) != 0) {
            ERROR("netthroughput: closing the socket failed: errno %i", errno);
        }
        return -1;
    }
    return iod;
}

static oserr_t
__OpenSockets(void)
{
    int enabled = 1;

    // The program never ends, so a failure leaves the other sockets open.
    g_controlSocket = __OpenSocket(THROUGHPUT_CONTROL_PORT);
    if (g_controlSocket < 0) {
        return OS_EUNKNOWN;
    }
    g_receiveSocket = __OpenSocket(THROUGHPUT_DATA_PORT);
    if (g_receiveSocket < 0) {
        return OS_EUNKNOWN;
    }
    g_sendSocket = __OpenSocket(0);
    if (g_sendSocket < 0) {
        return OS_EUNKNOWN;
    }
    // The hello has a socket of its own. QEMU remembers the last destination of a
    // port, and would give answers to a port that sent a broadcast a wrong source.
    g_helloSocket = __OpenSocket(0);
    if (g_helloSocket < 0) {
        return OS_EUNKNOWN;
    }
    if (setsockopt(g_helloSocket, SOL_SOCKET, SO_BROADCAST, &enabled, sizeof(enabled)) != 0) {
        ERROR("netthroughput: FAIL allowing broadcasts: errno %i", errno);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Sends the hello forever. It goes on during a run and after the last one, so a
// peer finds the guest whenever it starts. Without a lease netd drops the hello.
static void
__SayHello(void)
{
    struct sockaddr_in everyone = __Address(INADDR_BROADCAST, THROUGHPUT_CONTROL_PORT);
    MessageHeader_t    header = { .Type = MESSAGE_HELLO };
    uint8_t            message[MESSAGE_SIZE] = { 0 };

    for (;;) {
        MessageWriteHeader(&message[0], &header);
        __SendMessage(g_helloSocket, &message[0], &everyone);
        header.Sequence++;
        if (usched_job_sleep_us(__HELLO_INTERVAL_US) != 0) {
            ERROR("netthroughput: FAIL sleeping between hellos: errno %i", errno);
            return;
        }
    }
}

static void
__MainJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct usched_job_parameters parameters;
    oserr_t                      oserr;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    oserr = OSServiceWaitForNet(__NETD_LIMIT_MS);
    if (oserr != OS_EOK) {
        ERROR("netthroughput: FAIL netd is not there: %u", oserr);
        return;
    }
    oserr = __OpenSockets();
    if (oserr != OS_EOK) {
        return;
    }

    usched_job_parameters_init(&parameters);
    usched_job_parameters_set_detached(&parameters, true);
    if (usched_job_queue3(__ReceiveJob, NULL, &parameters) == UUID_INVALID) {
        ERROR("netthroughput: FAIL starting the receive job: errno %i", errno);
        return;
    }
    if (usched_job_queue(__ControlJob, NULL) == UUID_INVALID) {
        ERROR("netthroughput: FAIL starting the control job: errno %i", errno);
        return;
    }
    NOTICE("netthroughput: waiting for the peer");
    __SayHello();
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the test runs in its own jobs.
    if (usched_job_queue(__MainJob, NULL) == UUID_INVALID) {
        ERROR("netthroughput: FAIL starting the main job: errno %i", errno);
    }
}
