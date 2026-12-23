"""Exercise the real registry and session core with a deterministic IPC boundary.

--mutation-check also builds each mutation of MUTATIONS from a private copy of
its source, and fails if the tests still pass.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
REGISTRY = ROOT / "services/netd/adapters/registry"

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
    ("fault is not kept as the last error", "client.c", "    entry->Adapter->LastError = fault->status;\n", ""),
    ("fault does not close the session", "client.c",
     "    entry->Adapter->LastError = fault->status;\n    NetAdapterClose(entry->Adapter);\n",
     "    entry->Adapter->LastError = fault->status;\n"),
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
     "        NetworkAdapterRegistryClosePortLocked(entry);\n"),
    ("log line does not say why the port was given up", "registry.c",
     "        __RemovePort(entry, \", its driver has no such device\");\n", "        __RemovePort(entry, \"\");\n"),
    ("port that port 0 lists is given up", "registry.c",
     "    if (entry->Port == 0) {\n        return true;", "    if (true) {\n        return true;"),
    ("free slots are serviced", "registry.c",
     "    return __EntryHasSession(entry);\n}\n\n/**\n * @brief Finds the registry slots",
     "    return true;\n}\n\n/**\n * @brief Finds the registry slots"),
    ("waiting port is serviced before its time", "registry.c",
     "        return now >= entry->AttachAfter;", "        return true;"),
    ("port is never attached", "registry.c", "        return now >= entry->AttachAfter;", "        return false;"),
    ("each section reads the clock at its start", "registry-lock.c",
     "    if (lastReading != 0 && usched_mtx_trylock(&g_lock) == 0) {", "    if (false) {"),
    ("wait for the table counts as a port section", "registry.c", "        *lastReading = 0;\n", ""),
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
    ("deadline does not shorten the sleep", "registry.c",
     "        untilNanoseconds = deadline * NSEC_PER_MSEC;\n", ""),
    ("work that is due sleeps", "registry.c", "        untilNanoseconds = 1;\n", ""),
    ("sleep has no limit", "registry.c",
     "    } else if (deadline < untilNanoseconds / NSEC_PER_MSEC) {",
     "    } else if (deadline != NET_ADAPTER_DEADLINE_NONE) {"),
    ("safety net is too long", "registry-private.h",
     "NET_ADAPTER_WORKER_IDLE_MILLISECONDS 1000", "NET_ADAPTER_WORKER_IDLE_MILLISECONDS 10000"),
)


def build(directory, name, mutated=None):
    """Build one test. The directory mutated comes first in the include path."""
    out = Path(directory)
    includes = ["testing/netadapter", "testing/netadapter/log", "testing/include", "testing",
                "services/netd/adapters/session", "services/netd/adapters/registry",
                "librt/libos/include", "librt/libgracht/include", "librt/libddk/include"]
    sources = [f"testing/netadapter/{name}.c", "testing/netadapter/log_capture.c", "testing/net_shm_mock.c"]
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
    """Fail if a mutation leaves both tests passing."""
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
        test = "client_test" if source == "client.c" else "registry_test"
        executable = build(directory, test, mutated)
        if subprocess.run([str(executable)], capture_output=True).returncode == 0:
            sys.exit(f"mutation {name!r} was not caught by {test}")
        print(f"mutation rejected: {name}", flush=True)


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
    # log_capture.c, which the tests read. Registry locking uses host C11
    # mutexes; lifecycle allocation/destruction uses the production session core.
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
    for test in ("registry_test", "client_test"):
        subprocess.run([str(build(directory, test))], check=True)
    if arguments.mutation_check:
        check_mutations(directory)
