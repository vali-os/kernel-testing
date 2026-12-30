"""Exercise the real registry and session core with a deterministic IPC boundary.

--mutation-check also builds each mutation of MUTATIONS from a private copy of
its source, and fails if the tests still pass. It prints where each mutant failed.
That line must belong to the rule that the mutation breaks.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
REGISTRY = ROOT / "services/netd/adapters/registry"

# The line of a failed assertion.
FAILURE = re.compile(r"[\w-]+\.[ch]:\d+: .*")

# Each mutation breaks one rule: its name, the source, the text to replace,
# which must appear exactly once, and the new text.
MUTATIONS = (
    ("failed session is not reattached", "registry.c",
     "    __ReattachFailedSession(entry, &snapshot);\n", ""),
    ("session that ended in FAILED is not reattached", "registry.c",
     "    if (entry->State != ADAPTER_ENTRY_ATTACHED ||\n        (snapshot->State != NET_ADAPTER_CLOSED && "
     "snapshot->State != NET_ADAPTER_FAILED)) {",
     "    if (entry->State != ADAPTER_ENTRY_ATTACHED || snapshot->State != NET_ADAPTER_CLOSED) {"),
    ("quarantined session is reattached", "registry.c",
     "    if (entry->State != ADAPTER_ENTRY_ATTACHED ||\n        (snapshot->State != NET_ADAPTER_CLOSED && ",
     "    if (entry->State != ADAPTER_ENTRY_ATTACHED ||\n        (snapshot->State != NET_ADAPTER_CLOSED && "
     "snapshot->State != NET_ADAPTER_QUARANTINED && "),
    ("removal leaves the session to its driver", "registry.c",
     "            oserr = NetAdapterDriverEnded(entry->Adapter);", "            oserr = OS_EOK;"),
    ("removal is logged again", "registry.c",
     "    if (entry->State != ADAPTER_ENTRY_REMOVING && entry->InstanceId != 0) {\n        DEBUG(",
     "    if (entry->InstanceId != 0) {\n        DEBUG("),
    ("session is closed before the port is reported", "registry.c",
     "        __RemovePort(entry, \"\");\n\n        // The caller knows",
     "        if (__EntryHasSession(entry)) {\n            (void)NetAdapterDriverEnded(entry->Adapter);\n        }\n"
     "        __RemovePort(entry, \"\");\n\n        // The caller knows"),
    ("port of a driver that still runs is closed like a removed one", "registry.c",
     "entry->Port >= portCount) {\n            __RemovePort(entry, \"\");\n",
     "entry->Port >= portCount) {\n            __RemovePort(entry, \"\");\n"
     "            (void)NetAdapterDriverEnded(entry->Adapter);\n"),
    ("removed port is reattached", "registry.c",
     "    if (entry->State != ADAPTER_ENTRY_ATTACHED ||\n        (snapshot->State",
     "    if ((entry->State != ADAPTER_ENTRY_ATTACHED && entry->State != ADAPTER_ENTRY_REMOVING) ||\n"
     "        (snapshot->State"),
    ("time of the last failure wakes a removed port", "registry.c",
     "    if (entry->ReattachDelay && entry->LastState == NET_ADAPTER_RUNNING) {",
     "    if (entry->ReattachDelay) {"),
    ("session that was asked to end is reattached", "registry.c",
     "    if (entry->State != ADAPTER_ENTRY_ATTACHED ||\n        (snapshot->State",
     "    if ((snapshot->State"),
    ("delay does not grow", "registry.c", "delay = entry->ReattachDelay * 2;", "delay = entry->ReattachDelay;"),
    ("delay has no limit", "registry.c", "delay = NET_ADAPTER_REATTACH_MAX_MILLISECONDS;", ""),
    ("first delay is zero", "registry.c", "delay = NET_ADAPTER_REATTACH_MIN_MILLISECONDS;", ""),
    ("delay is lost when the session is released", "registry.c",
     "        .AttachAfter = entry->AttachAfter,\n", ""),
    ("delay is forgotten by the new session", "registry.c",
     "        .Client = client,\n        .ReattachDelay = entry->ReattachDelay\n", "        .Client = client\n"),
    ("delay is never reset", "registry.c", "    __UpdateReattachDelay(entry, &snapshot);\n", ""),
    ("delay is reset at once", "registry-private.h",
     "NET_ADAPTER_REATTACH_RESET_MILLISECONDS 60000", "NET_ADAPTER_REATTACH_RESET_MILLISECONDS 1"),
    ("stopped session counts as running", "registry.c",
     "    if (entry->LastState != NET_ADAPTER_RUNNING) {\n        entry->RunningSince",
     "    if (entry->RunningSince == 0) {\n        entry->RunningSince"),
    ("other driver waits for the delay", "registry.c",
     "        entry->AttachAfter = 0;\n        entry->ReattachDelay = 0;\n", "        entry->ReattachDelay = 0;\n"),
    ("other driver keeps the grown delay", "registry.c",
     "        entry->AttachAfter = 0;\n        entry->ReattachDelay = 0;\n", "        entry->AttachAfter = 0;\n"),
    ("repeated announcement skips the delay", "registry.c",
     "    if (entry->PendingDriver != driver) {", "    if (true) {"),
    ("repeated link is logged", "registry.c",
     "    if (link->status == entry->LoggedLinkStatus && link->speed_bps == entry->LoggedLinkSpeed) {\n",
     "    if (false) {\n"),
    ("fault event does not reach the session", "client.c",
     "    NetAdapterReportFault(entry->Adapter, fault, \"\");\n", ""),
    ("link of a drain end does not reach the session", "client.c", "        .Link = *link,\n",
     "        .Link = { 1, CTT_NETADAPTER_LINK_STATUS_UP, CTT_NETADAPTER_DUPLEX_FULL, 1000000000 },\n"),
    ("fault of a drain end does not reach the session", "client.c", "        .Fault = fault,\n", ""),
    ("dropped event is not logged", "client.c",
     "        } else if (entry->DroppedEvents++ == 0) {", "        } else if (false) {"),
    ("every dropped event is logged", "client.c",
     "        } else if (entry->DroppedEvents++ == 0) {", "        } else if (true) {"),
    ("event before the session is a warning", "client.c",
     "                TRACE(\"NET-ADAPTER:", "                WARNING(\"NET-ADAPTER:"),
    ("every event before the session is logged", "client.c",
     "            if (entry->EarlyEvents++ == 0) {", "            if (true) {"),
    ("event before the session hides the warning", "client.c",
     "            if (entry->EarlyEvents++ == 0) {", "            if (entry->DroppedEvents++ == 0) {"),
    ("event before the session is delivered", "client.c",
     "        }\n        return NULL;\n    }\n    return entry;",
     "        }\n        return entry->Session.id == 0 ? entry : NULL;\n    }\n    return entry;"),
    ("driver without the device is asked for good", "registry.c",
     "    if (__DriverHasNoDevice(entry, &snapshot)) {", "    if (false) {"),
    ("any error of GET_INFO removes the port", "registry.c",
     "        snapshot->LastError != OS_ENOENT || snapshot->Info.port_count != 0) {",
     "        (snapshot->LastError == OS_ETIMEOUT || snapshot->Info.port_count != 0)) {"),
    ("GET_INFO without an answer removes the port", "registry.c",
     "        snapshot->LastError != OS_ENOENT || snapshot->Info.port_count != 0) {",
     "        (snapshot->LastError != OS_ENOENT && snapshot->LastError != OS_ETIMEOUT) ||\n"
     "        snapshot->Info.port_count != 0) {"),
    ("OS_ENOENT to OPEN removes the port", "registry.c",
     "        snapshot->LastError != OS_ENOENT || snapshot->Info.port_count != 0) {",
     "        snapshot->LastError != OS_ENOENT) {"),
    ("OS_ENOENT to a request of an open session removes the port", "registry.c",
     "    if (entry->State != ADAPTER_ENTRY_ATTACHED || snapshot->State != NET_ADAPTER_FAILED ||\n"
     "        snapshot->LastError != OS_ENOENT || snapshot->Info.port_count != 0) {",
     "    if (entry->State != ADAPTER_ENTRY_ATTACHED ||\n"
     "        (snapshot->State != NET_ADAPTER_CLOSED &&\n"
     "         (snapshot->State != NET_ADAPTER_FAILED || snapshot->Info.port_count != 0)) ||\n"
     "        snapshot->LastError != OS_ENOENT) {"),
    ("port is reattached after it was given up", "registry.c",
     "        __RemovePort(entry, \", its driver has no such device\");\n",
     "        __RemovePort(entry, \", its driver has no such device\");\n"
     "        __SetPendingDriver(entry, entry->Driver);\n"),
    ("consumer does not hear of a port that was given up", "registry.c",
     "        __RemovePort(entry, \", its driver has no such device\");\n",
     "        DEBUG(\"netadapter device=%u port=%u was removed: instance=%llu, its driver has no such device\",\n"
     "              entry->Device, entry->Port, (unsigned long long)entry->InstanceId);\n"
     "        entry->State = ADAPTER_ENTRY_REMOVING;\n"
     "        NetworkAdapterRegistryClosePort(entry);\n"),
    ("log line does not say why the port was given up", "registry.c",
     "        __RemovePort(entry, \", its driver has no such device\");\n", "        __RemovePort(entry, \"\");\n"),
    ("port that port 0 lists is given up", "registry.c",
     "    if (entry->Port == 0) {\n        return true;", "    if (true) {\n        return true;"),
    ("every port is visited after every pass", "registry.c",
     "(1U << i)) || milliseconds >= g_dueAt[i]) {", "(1U << i)) || true) {"),
    ("a port that is due is not visited", "registry.c",
     "(1U << i)) || milliseconds >= g_dueAt[i]) {", "(1U << i))) {"),
    ("a port that changed is not visited", "registry.c",
     "        if ((g_changedPorts & (1U << i)) || milliseconds >= g_dueAt[i]) {",
     "        if (milliseconds >= g_dueAt[i]) {"),
    ("a port that nobody marks is not visited", "registry.c",
     "    if (deadline > now + NET_ADAPTER_VISIT_MILLISECONDS) {\n        deadline = now + NET_ADAPTER_VISIT_MILLISECONDS;\n    }\n",
     ""),
    ("the visits are too far apart", "registry-private.h",
     "NET_ADAPTER_VISIT_MILLISECONDS 1000", "NET_ADAPTER_VISIT_MILLISECONDS 1001"),
    ("the mark of a port stays after its visit", "registry.c",
     "    g_changedPorts &= ~(1U << slot);\n", ""),
    ("the rest of the requests waits", "registry.c",
     "g_dueAt[slot] = hasMore ? 0 : __EntryDeadline(entry, now);", "(void)hasMore;\n    g_dueAt[slot] = __EntryDeadline(entry, now);"),
    ("the worker sleeps although a port changed", "registry.c",
     "    if (g_changedPorts != 0) {\n        return 0;\n    }\n\n", ""),
    ("the first port keeps its turn", "registry.c",
     "    g_nextMessagePort = g_messagePort + 1;\n", "    g_nextMessagePort = 0;\n"),
    ("the turn goes past a port", "registry.c",
     "    g_nextMessagePort = g_messagePort + 1;\n", "    g_nextMessagePort = g_messagePort + 2;\n"),
    ("a message leaves its port without a mark", "registry.c",
     "now / NSEC_PER_MSEC);\n    NetworkAdapterRegistryMarkPort(entry);\n", "now / NSEC_PER_MSEC);\n"),
    ("reading a message is timed", "registry.c",
     "    NetAdapterTransportReadMessage(entry, now / NSEC_PER_MSEC);\n",
     "    (void)__MonotonicNanoseconds();\n    NetAdapterTransportReadMessage(entry, now / NSEC_PER_MSEC);\n"),
    ("the session gets the time in nanoseconds", "registry.c",
     "    NetAdapterTransportReadMessage(entry, now / NSEC_PER_MSEC);", "    NetAdapterTransportReadMessage(entry, now);"),
    ("a run without a message reads one", "registry.c",
     "    if (g_messagePort == NET_ADAPTER_LIMIT) {\n        return;\n    }\n", "    g_messagePort %= NET_ADAPTER_LIMIT;\n"),
    ("a port without a client is asked for messages", "registry.c",
     "        if ((g_sessionPorts & (1U << slot)) && ", "        if ("),
    ("a new port is not asked for messages", "registry.c",
     "    g_sessionPorts |= 1U << (uint32_t)(entry - g_adapters);\n", ""),
    ("a closed port is still asked for messages", "registry.c",
     "    g_sessionPorts &= ~(1U << (uint32_t)(entry - g_adapters));\n", ""),
    ("a new port is not marked", "registry.c",
     "            };\n            NetworkAdapterRegistryMarkPort(entry);\n", "            };\n"),
    ("a new driver of a port is not marked", "registry.c",
     "        entry->State = ADAPTER_ENTRY_WAITING_FOR_DRIVER;\n    }\n    NetworkAdapterRegistryMarkPort(entry);\n",
     "        entry->State = ADAPTER_ENTRY_WAITING_FOR_DRIVER;\n    }\n"),
    ("a close is not marked", "registry.c",
     "    NetAdapterClose(entry->Adapter);\n    NetworkAdapterRegistryMarkPort(entry);\n",
     "    NetAdapterClose(entry->Adapter);\n"),
    ("a submitted frame is not marked", "registry-calls.c",
     "packet, length, cookie);\n        NetworkAdapterRegistryMarkPort(entry);\n", "packet, length, cookie);\n"),
    ("a cancelled frame is not marked", "registry-calls.c",
     "NetAdapterTxCancel(entry->Adapter, packet);\n        NetworkAdapterRegistryMarkPort(entry);\n",
     "NetAdapterTxCancel(entry->Adapter, packet);\n"),
    ("a returned buffer is not marked", "registry-calls.c",
     "            packet\n        );\n        NetworkAdapterRegistryMarkPort(entry);\n", "            packet\n        );\n"),
    ("a counter request is not marked", "registry-calls.c",
     "            NetworkAdapterRegistryMarkPort(entry);\n", ""),
    ("each visit reads the clock", "registry.c",
     "            visited = true;\n", "            visited = true;\n            (void)__MonotonicNanoseconds();\n"),
    ("a pass without a visit reads the clock", "registry.c", "    if (!visited) {",
     "    if (!visited && now == 0) {"),
    ("the end of a pass is not measured", "registry.c",
     "    return end > now ? end - now : 0;", "    return end > now ? 1 : 0;"),
    ("a clock that cannot be read gives a time", "registry.c",
     "    return end > now ? end - now : 0;", "    return end - now;"),
    ("a visit sends more requests than its budget", "transport.c",
     "i < NET_ADAPTER_REQUEST_BUDGET; ++i", "i < 2 * NET_ADAPTER_REQUEST_BUDGET; ++i"),
    ("the used budget is not reported", "transport.c",
     "        __HandleMessageRequest(entry, request);\n    }\n    return true;", "        __HandleMessageRequest(entry, request);\n    }\n    return false;"),
    ("every failed send is a warning", "transport.c",
     "        if (entry->SendState == ADAPTER_SEND_WORKING) {", "        if (true) {"),
    ("a failed send is not logged", "transport.c",
     "        if (entry->SendState == ADAPTER_SEND_WORKING) {", "        if (false) {"),
    ("every send that works is logged", "transport.c",
     "    if (entry->SendState == ADAPTER_SEND_FAILING) {", "    if (true) {"),
    ("sends that work again are not logged", "transport.c",
     "    if (entry->SendState == ADAPTER_SEND_FAILING) {", "    if (false) {"),
    ("a second run of failed sends is not logged", "transport.c",
     "        entry->SendState = ADAPTER_SEND_WORKING;\n", ""),
    ("failed sends of an earlier run are counted", "transport.c",
     "        entry->FailedSends = 0;\n", ""),
    ("failed sends are not counted", "transport.c",
     "        entry->FailedSends++;\n", ""),
    ("two ports share the state of their sends", "transport.c",
     "    __UpdateSendState(entry, request, result);\n",
     "    static struct AdapterEntry shared;\n    shared.Device = entry->Device;\n    shared.Port = entry->Port;\n"
     "    __UpdateSendState(&shared, request, result);\n"),
    ("a new session keeps the failed sends of the last one", "registry.c",
     "        .AttachAfter = entry->AttachAfter,\n",
     "        .AttachAfter = entry->AttachAfter,\n        .SendState = entry->SendState,\n"
     "        .FailedSends = entry->FailedSends,\n"),
    ("the pools of an open change places", "transport.c",
     "                                         &request->TxPool,\n                                         &request->RxPool);",
     "                                         &request->RxPool,\n                                         &request->TxPool);"),
    ("an open asks for the default MTU", "transport.c",
     "                                         request->Mtu,\n", "                                         1500,\n"),
    ("the reply waits for the next message", "transport.c",
     "    entry->Now = now;\n\n    // Bad or late", "    entry->Now = now;\n    __GetMessageResult(entry);\n    bool wait = true;\n    if (wait) {\n        (void)gracht_client_wait_message(entry->Client, NULL, 0);\n        return;\n    }\n\n    // Bad or late"),
    ("a broken connection keeps the session", "transport.c",
     "                entry->Device, entry->Port);\n        NetAdapterClose(entry->Adapter);\n    }\n\n",
     "                entry->Device, entry->Port);\n    }\n\n"),
    ("any failed read closes the session", "transport.c",
     "    if (status != 0 && errno == EPIPE) {", "    if (status != 0) {"),
    ("an old error closes the session", "transport.c",
     "    if (status != 0 && errno == EPIPE) {", "    if (status != 1 && errno == EPIPE) {"),
    ("a client that cannot be asked has a message", "transport.c",
     "entry->Device, entry->Port, errno);\n        return false;", "entry->Device, entry->Port, errno);\n        return true;"),
    ("deadline of a waiting port is missing", "registry.c",
     "        return entry->AttachAfter;\n", "        return NET_ADAPTER_DEADLINE_NONE;\n"),
    ("deadline of the session is missing", "registry.c",
     "    deadline = NetAdapterNextDeadline(entry->Adapter, now);", "    deadline = NET_ADAPTER_DEADLINE_NONE;"),
    ("time that clears the reattach delay is missing", "registry.c",
     "            deadline = resetAt;\n", ""),
    ("attach without instances left has no delay", "registry.c",
     "    entry->AttachAfter = now + NET_ADAPTER_ATTACH_RETRY_MILLISECONDS;\n",
     "    if (g_nextInstanceId != UINT64_MAX) {\n"
     "        entry->AttachAfter = now + NET_ADAPTER_ATTACH_RETRY_MILLISECONDS;\n    }\n"),
    ("runtime gets the deadline in milliseconds", "registry.c",
     "NET_ADAPTER_DEADLINE_NONE : earliest * NSEC_PER_MSEC;", "NET_ADAPTER_DEADLINE_NONE : earliest;"),
    ("missing deadline becomes a time", "registry.c",
     "    return earliest == NET_ADAPTER_DEADLINE_NONE ? NET_ADAPTER_DEADLINE_NONE : earliest *",
     "    return earliest *"),
    ("a slot without a port is due at the start", "registry.c",
     "        g_dueAt[i] = NET_ADAPTER_DEADLINE_NONE;\n", "        g_dueAt[i] = 0;\n"),
    ("failed attach leaves its client in the event set", "registry.c",
     "              entry->Device, entry->Port);\n        NetAdapterClientDestroy(g_eventSet, client);\n",
     "              entry->Device, entry->Port);\n"),
    ("closed port leaves its client in the event set", "registry.c",
     "    NetAdapterClientDestroy(g_eventSet, entry->Client);\n", ""),
    ("registry takes a second event set", "registry.c",
     "        return OS_EEXISTS;\n", ""),
    ("registry takes a descriptor that is not valid", "registry.c",
     "    if (eventSet < 0) {", "    if (false) {"),
    ("client is not in the event set", "client.c",
     "        IOSET_ADD,\n        iod,\n", "        IOSET_ADD,\n        -1,\n"),
    ("driver message does not end the wait", "client.c",
     "            .events = IOSETIN | IOSETLVT, \n", "            .events = IOSETSYN,\n"),
    ("destroyed client stays in the event set", "client.c",
     "        IOSET_DEL,\n        iod,\n", "        IOSET_DEL,\n        -1,\n"),
    ("client that cannot be added stays open", "client.c",
     "        gracht_client_shutdown(client);\n        return status;\n    }\n    *clientOut = client;",
     "        return status;\n    }\n    *clientOut = client;"),
    ("client whose events cannot be registered stays open", "client.c",
     "failed: %i\", errno);\n        gracht_client_shutdown(client);\n", "failed: %i\", errno);\n"),
)


def build(directory, name, mutated=None):
    """Build one test. The directory mutated comes first in the include path."""
    out = Path(directory)
    includes = ["testing/netadapter", "testing/netadapter/log", "testing/include", "testing",
                "services/netd/adapters/session", "services/netd/adapters/registry",
                "librt/libos/include", "librt/libgracht/include", "librt/libddk/system/include"]
    sources = [out / "ctt_netadapter_service_client.c"] if name == "transport_test" else []
    sources += [f"testing/netadapter/{name}.c", "testing/netadapter/log_capture.c", "testing/net_shm_mock.c"]
    sources += [f"services/netd/adapters/session/{core}.c" for core in
                ("session", "buffers", "leases", "batches", "rx", "tx", "request-scheduler", "events")]
    # The log lines print 64-bit values as long long, which uint64_t is not on
    # the host. The size is the same, so only the format warning is turned off.
    command = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L",
               "-DVALI", "-DTIME_MONOTONIC=2", "-DSERVICEAPI=static inline", "-DSERVICEABI=",
               "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
               "-Wno-format", "-ffunction-sections", "-fdata-sections"]
    if mutated is not None:
        command.append("-I" + str(mutated))
    command.append("-I" + directory)
    command += ["-I" + str(ROOT / path) for path in includes]
    command += [str(ROOT / path) for path in sources]
    executable = out / name
    command += ["-pthread", "-Wl,--gc-sections", "-o", str(executable)]
    subprocess.run(command, check=True)
    return executable


def check_mutations(directory):
    """Fail if a mutation leaves its test passing."""
    mutated = Path(directory) / "mutated"
    mutated.mkdir()
    for name, source, before, after in MUTATIONS:
        # The sources include each other by name, so all of them are copied.
        for path in REGISTRY.iterdir():
            (mutated / path.name).write_text(
                path.read_text().replace('"../session/', f'"{REGISTRY.parent}/session/'))
        text = (mutated / source).read_text()
        if text.count(before) != 1:
            sys.exit(f"mutation {name!r}: the text to replace appears {text.count(before)} times in {source}")
        (mutated / source).write_text(text.replace(before, after))
        test = {"client.c": "client_test", "transport.c": "transport_test"}.get(source, "registry_test")
        executable = build(directory, test, mutated)
        result = subprocess.run([str(executable)], capture_output=True, text=True, errors="replace")
        if result.returncode == 0:
            sys.exit(f"mutation {name!r} was not caught by {test}")
        failure = FAILURE.search(result.stderr)
        print(f"mutation rejected: {name} ({failure.group(0) if failure else f'exit code {result.returncode}'})",
              flush=True)


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--mutation-check", action="store_true",
                    help="Also check that every mutation of MUTATIONS makes a test fail.")
arguments = parser.parse_args()

with tempfile.TemporaryDirectory(prefix="net-registry-test-") as directory:
    out = Path(directory)
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/contracts/netadapter.gr"),
                    "--out", directory, "--lang-c", "--client"], check=True)
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/process.gr"),
                    "--out", directory, "--lang-c"], check=True)
    # Only readiness and logging are replaced. The log lines go to the capture of
    # log_capture.c, which the tests read. Sessions are created and destroyed by the
    # production session core.
    (out / "io.h").write_text('int write(int, const void*, unsigned int);\nint read(int, void*, unsigned int);\nint close(int);\n')
    (out / "event.h").write_text('#define EVT_RESET_EVENT 0\nint eventd(int, int);\n')
    (out / "ioset.h").write_text('''#include <time.h>
#define IOSET_ADD 0
#define IOSET_DEL 1
#define IOSETSYN 1
#define IOSETIN 2
#define IOSETLVT 4
struct ioset_event { unsigned events; union {int iod;} data; };
int ioset(int);
int ioset_ctrl(int, int, int, struct ioset_event*);
int ioset_wait(int, struct ioset_event*, int, struct timespec*);
''')
    (out / 'ioctl.h').write_text("#define FIONREAD 1\nint ioctl(int, int, ...);\n")
    for test in ("registry_test", "client_test", "transport_test"):
        subprocess.run([str(build(directory, test))], check=True)
    if arguments.mutation_check:
        check_mutations(directory)
