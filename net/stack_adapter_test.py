"""Build and run the joined test of the packet stack and the production adapter code.

The program compiles the adapter registry, the adapter core, the bridge, the stack
worker, the runtime and main.c from the production sources. Only the operating system
(job, event set, shared memory) and the driver (the controller model of
net_adapter_test.c) are replaced. Run from anywhere. Pass --tsan to use
ThreadSanitizer instead of ASan and UBSan.

--mutation-check also builds each mutation of MUTATIONS from a private copy of
the runtime sources and of OTHER_SOURCES, and fails if the test still passes or
does not end in time. It prints where each mutant failed. That line must belong to
the rule that the mutation breaks.

--tsan --mutation-check builds only the mutations of RACES, which call the registry
from a wrong thread. The test does not check the thread of a call then, so
ThreadSanitizer must report a data race in each of them.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]

# The runtime gives up waiting for the adapter after this long. The test needs the
# stop that has to keep waiting to report so quickly.
STOP_TIMEOUT_NANOSECONDS = "500000000ULL"

# How long the stack worker waits for the ports to close when it stops in this test.
CLOSE_TIMEOUT_MILLISECONDS = 2000

# How long an interface query waits for the stack worker in this test.
QUERY_TIMEOUT_MILLISECONDS = 1000

# How long a registry call of an acceptance suite waits for the stack worker in this test.
CALL_TIMEOUT_MILLISECONDS = 1000

# How long one run of the test may take. It needs a few seconds.
RUN_TIMEOUT_SECONDS = 120

# The line of a failed check, or the line of a sanitizer that says what it found.
FAILURE = re.compile(r"[\w-]+\.[ch]:\d+: .*|SUMMARY: .*")

RUNTIME = ROOT / "services/netd/runtime"
REGISTRY_HEADER = ROOT / "services/netd/adapters/registry/registry.h"

# A public function of the registry in its header.
REGISTRY_FUNCTION = re.compile(r"^__EXTERN [\w ]+\n(NetworkAdapterRegistry\w+)\(", re.MULTILINE)

# The sources outside RUNTIME that a mutation can change, with the name the test
# includes each one by.
OTHER_SOURCES = {
    "main.c": ROOT / "services/netd/main.c",
    "netadapter/registry_worker.h": ROOT / "testing/netadapter/registry_worker.h",
    "registry.c": ROOT / "services/netd/adapters/registry/registry.c",
}

# Each mutation breaks one rule of the interface query, of the worker loop, of the
# driver messages, of the start, of the stop with its close of the ports, of the hooks,
# of the device events or of the calls of the acceptance suites, or one limit of the bridge: its name, the source in RUNTIME or
# OTHER_SOURCES, the text to replace, which must appear exactly once, and the new
# text.
MUTATIONS = (
    ("a query without a running stack is accepted", "runtime.c",
     "        return OS_ENOTSUPPORTED;\n    }\n    return NetworkRuntimeQueryInterface(",
     "        return OS_ENOENT;\n    }\n    return NetworkRuntimeQueryInterface("),
    ("the worker frees no abandoned query", "interfaces.c",
     "    if (state == __QUERY_ABANDONED) {\n        free(query);\n    }\n", ""),
    ("the worker frees every query", "interfaces.c",
     "    if (state == __QUERY_ABANDONED) {\n        free(query);", "    {\n        free(query);"),
    ("the worker marks an abandoned query as done", "interfaces.c",
     "    if (state == __QUERY_PENDING) {\n        query->State = __QUERY_DONE;",
     "    {\n        state = __QUERY_DONE;\n        query->State = __QUERY_DONE;"),
    ("the caller is not woken", "interfaces.c",
     "        usched_cnd_notify_all(&g_queryDone);\n", ""),
    ("the caller frees an abandoned query", "interfaces.c",
     "        return OS_ETIMEOUT;", "        free(query);\n        return OS_ETIMEOUT;"),
    ("the caller frees no answered query", "interfaces.c",
     "        *infoOut = query->Info;\n    }\n    free(query);", "        *infoOut = query->Info;\n    }"),
    ("an answer at the deadline is thrown away", "interfaces.c",
     "&g_queryLock, deadline) != 0 &&\n            query->State == __QUERY_PENDING) {",
     "&g_queryLock, deadline) != 0) {"),
    ("a wake-up for another query ends the wait", "interfaces.c",
     "    while (query->State == __QUERY_PENDING) {", "    if (query->State == __QUERY_PENDING) {"),
    ("a refused query is not freed", "interfaces.c",
     "afterZone, oserr);\n        free(query);", "afterZone, oserr);"),
    ("a query that is given up is not logged", "interfaces.c",
     "        WARNING(\"NET-RUNTIME: gave up the query", "        TRACE(\"NET-RUNTIME: gave up the query"),
    ("a failed query changes the output", "interfaces.c",
     "    if (oserr == OS_EOK) {\n        *infoOut", "    {\n        *infoOut"),
    ("the query always starts at the first interface", "interfaces.c",
     "        query->AfterZone,\n", "        0,\n"),
    ("the time of the values is missing", "interfaces.c",
     "    query->Info.Time = NetworkRuntimeReadClock(query->Runtime);\n", ""),
    ("an interface has too few data places for a sender that sends alone", "config.c",
     "#define __BRIDGE_TX_PER_INTERFACE   8", "#define __BRIDGE_TX_PER_INTERFACE   6"),
    ("the deadline of the ports is ignored", "worker.c",
     "    return ports < stack ? ports : stack;", "    (void)ports;\n    return stack;"),
    ("the deadline of the stack is ignored", "worker.c",
     "    return ports < stack ? ports : stack;", "    (void)stack;\n    return ports;"),
    ("the loop waits for the stack alone", "worker.c",
     "__Wait(runtime, now, __EarlierDeadline(runtime));",
     "__Wait(runtime, now, NetCoreGetNextDeadline(runtime->Core));"),
    ("the loop waits for the ports alone", "worker.c",
     "__Wait(runtime, now, __EarlierDeadline(runtime));",
     "__Wait(runtime, now, NetworkAdapterRegistryNextDeadline());"),
    ("the deadline does not shorten the sleep", "worker.c", "        untilNanoseconds = deadline;\n", ""),
    ("work that is due sleeps", "worker.c", "        untilNanoseconds = 1;\n", ""),
    ("the sleep has no limit", "worker.c",
     "    } else if (deadline < untilNanoseconds) {", "    } else if (deadline != NET_TIME_NONE) {"),
    ("the recovery interval is too long", "worker.c",
     "#define __RECOVERY_WAIT_NANOSECONDS 100000000ULL", "#define __RECOVERY_WAIT_NANOSECONDS 1000000000ULL"),
    ("the worker spins without a clock", "worker.c", "        untilPointer = NULL;\n", ""),
    ("a wait has no room for the event of every port", "worker.c",
     "#define __WAIT_EVENTS (NET_ADAPTER_LIMIT + 1)", "#define __WAIT_EVENTS 2"),
    ("the wake event is not reset", "worker.c",
     "            (void)read(runtime->Wake, &value, sizeof(value));\n", "            value = 0;\n            (void)value;\n"),
    ("the requests are not sent", "worker.c", "        endPass = NetworkAdapterRegistryEndPass(now);\n",
     "        endPass = 0;\n"),
    ("the requests are not sent during a stop", "worker.c",
     "        endPass = NetworkAdapterRegistryEndPass(now);\n",
     "        endPass = 0;\n        if (atomic_load(&runtime->State) != NETWORK_RUNTIME_STOPPING) {\n"
     "            endPass = NetworkAdapterRegistryEndPass(now);\n        }\n"),
    ("the ports get the time from before the pass", "worker.c",
     "        now = NetworkRuntimeReadClock(runtime);\n\n        // The requests",
     "        now = runtime->LastClock - 1000000000ULL;\n\n        // The requests"),
    ("a submitted frame is sent at once", "adapters.c",
     "    return NetworkAdapterRegistryTxSubmit(device, port, instance, packet, length, cookie);",
     "    oserr_t oserr = NetworkAdapterRegistryTxSubmit(device, port, instance, packet, length, cookie);\n"
     "    NetworkAdapterRegistryEndPass(((NetworkRuntime_t*)context)->LastClock);\n    return oserr;"),
    ("messages are read without room for their frames", "adapters.c",
     "    if (!NetBridgeRxHasRoom(NetCoreGetBridge(runtime->Core), __MESSAGE_ROOM)) {", "    if (runtime == NULL) {"),
    ("the gate asks for one place fewer", "adapters.c",
     "#define __MESSAGE_ROOM (NET_ADAPTER_BATCH_MAX + 1)", "#define __MESSAGE_ROOM NET_ADAPTER_BATCH_MAX"),
    ("the gate asks for one place more", "adapters.c",
     "#define __MESSAGE_ROOM (NET_ADAPTER_BATCH_MAX + 1)", "#define __MESSAGE_ROOM (NET_ADAPTER_BATCH_MAX + 2)"),
    ("the messages have no quota of their own", "adapters.c",
     "        .Quota = NET_ADAPTER_MESSAGE_QUOTA\n", "        .Quota = 0\n"),
    ("the driver messages are not read", "config.c",
     "    NetworkRuntimeGetAdapterSource(runtime, &configOut->Adapters);\n", ""),
    ("the hooks are installed after the worker started", "runtime.c",
     "    atomic_store(&runtime->State, NETWORK_RUNTIME_RUNNING);\n",
     "    __ConnectAdapters(runtime);\n    atomic_store(&runtime->State, NETWORK_RUNTIME_RUNNING);\n"),
    ("the hooks of the stack are always installed", "runtime.c",
     "    if (connectAdapters) {", "    (void)connectAdapters;\n    {"),
    ("a failed start keeps the hooks", "runtime.c",
     "        // The hooks use the stack that is freed next.\n        NetworkAdapterRegistrySetHooks(NULL);\n", ""),
    ("the thread that stops the runtime removes the hooks", "runtime.c",
     "    if (usched_job_join(runtime->Job, &exitCode) != 0) {",
     "    NetworkAdapterRegistrySetHooks(NULL);\n    if (usched_job_join(runtime->Job, &exitCode) != 0) {"),
    ("a stack that has stopped takes a function", "runtime.c",
     "    if (atomic_load(&g_runtime.State) != NETWORK_RUNTIME_RUNNING) {\n        return OS_ENOTSUPPORTED;\n    }\n"
     "    return NetCoreSubmit(", "    return NetCoreSubmit("),
    ("a discovery calls the registry on the server loop", "main.c",
     "    __HandOverDeviceEvent(__DiscoverDevice, \"discovery\", deviceId, driverId);",
     "    NetworkAdapterRegistryDiscover(deviceId, driverId);"),
    ("a removal calls the registry on the server loop", "main.c",
     "    __HandOverDeviceEvent(__RemoveDevice, \"removal\", deviceId, UUID_INVALID);",
     "    NetworkAdapterRegistryRemove(deviceId);"),
    ("a removal is handed over as a discovery", "main.c",
     "    __HandOverDeviceEvent(__RemoveDevice,", "    __HandOverDeviceEvent(__DiscoverDevice,"),
    ("a discovery loses its driver", "main.c", "    event->Driver = driverId;", "    event->Driver = 1;"),
    ("a refused device event is not logged", "main.c",
     "        ERROR(\"[netd] the stack worker refused", "        WARNING(\"[netd] the stack worker refused"),
    ("a refused device event is not freed", "main.c",
     "              name, deviceId, driverId, oserr);\n        free(event);\n",
     "              name, deviceId, driverId, oserr);\n"),
    ("the worker does not free a discovery", "main.c",
     "    NetworkAdapterRegistryDiscover(event->Device, event->Driver);\n    free(event);\n",
     "    NetworkAdapterRegistryDiscover(event->Device, event->Driver);\n"),
    ("the worker does not free a removal", "main.c",
     "    NetworkAdapterRegistryRemove(event->Device);\n    free(event);\n",
     "    NetworkAdapterRegistryRemove(event->Device);\n"),
    ("a device of another protocol is discovered", "main.c",
     "    if (protocolId != SERVICE_CTT_NETADAPTER_ID) {", "    if (protocolId == 0) {"),
    ("a device that is connected is removed", "main.c", "    if (connected) {", "    if (false) {"),
    ("a suite makes its calls on its own thread", "netadapter/registry_worker.h",
     "    status = NetworkRuntimeCallWorker(__NetTestCallRun, call);", "    status = __NetTestCallRun(NULL, call);"),
    ("the worker does not free a call that was given up", "netadapter/registry_worker.h",
     "    if (state == NET_TEST_CALL_ABANDONED) {\n        free(call);\n    }\n", ""),
    ("a call that was given up is freed by the caller", "netadapter/registry_worker.h",
     "        return OS_ETIMEOUT;", "        free(call);\n        return OS_ETIMEOUT;"),
    ("the caller frees no finished call", "netadapter/registry_worker.h",
     "    *arguments = *call;\n    free(call);\n", "    *arguments = *call;\n"),
    ("a refused call is not freed", "netadapter/registry_worker.h",
     "refused a registry call: %u\", status);\n        free(call);\n", "refused a registry call: %u\", status);\n"),
    ("a call has no time limit", "netadapter/registry_worker.h",
     "            call->State = NET_TEST_CALL_ABANDONED;\n", "            until.tv_sec += 3600;\n"),
    ("a hook calls the registry", "runtime.c",
     "static void\n__ConnectAdapters(\n    _In_ NetworkRuntime_t* runtime)\n{\n"
     "    NetworkAdapterRegistryHooks_t hooks;\n\n"
     "    NetBridgeGetAdapterHooks(NetCoreGetBridge(runtime->Core), &hooks);\n",
     "static bool\n__ReturnAtOnce(void* context, uuid_t device, uint32_t port, uint64_t instance,\n"
     "    const NetAdapterRxPacket_t* packet)\n{\n    NetAdapterRxPacket_t copy = *packet;\n"
     "    return NetworkAdapterRegistryRxRelease(device, port, instance, &copy) == OS_EOK;\n}\n"
     "static void\n__ConnectAdapters(\n    _In_ NetworkRuntime_t* runtime)\n{\n"
     "    NetworkAdapterRegistryHooks_t hooks;\n\n"
     "    NetBridgeGetAdapterHooks(NetCoreGetBridge(runtime->Core), &hooks);\n"
     "    hooks.ReceivePacket = __ReturnAtOnce;\n"),
    ("the end of a pass is not measured", "worker.c",
     "        if (endPass > endPassMax) {", "        if (false) {"),
    ("the last end of a pass hides the longest", "worker.c",
     "        if (endPass > endPassMax) {", "        if (true) {"),
    ("a stop gives up at once", "runtime.c",
     "        if (waited >= __STOP_TIMEOUT_NANOSECONDS) {", "        if (waited == 0) {"),
    ("the worker leaves before the stack is idle", "worker.c",
     "            oserr = NetCoreShutdown(runtime->Core);", "            (void)NetCoreShutdown(runtime->Core);\n            oserr = OS_EOK;"),
    ("the worker leaves without closing the ports", "worker.c",
     "            __StartClosingPorts();\n",
     "            NetworkAdapterRegistrySetHooks(NULL);\n            break;\n"),
    ("only the first port is closed", "worker.c",
     "    while (NetworkAdapterRegistryNextOpenPort(&position, &device, &port)) {\n        oserr =",
     "    if (NetworkAdapterRegistryNextOpenPort(&position, &device, &port)) {\n        oserr ="),
    ("the worker leaves while a session is closing", "worker.c",
     "NETWORK_RUNTIME_CLOSING && __IsDoneWithPorts(now, closeDeadline)) {",
     "NETWORK_RUNTIME_CLOSING && closeDeadline != 0) {"),
    ("the worker waits for the ports without a limit", "worker.c",
     "    if (now != 0 && now < closeDeadline) {", "    if (closeDeadline != 0) {"),
    ("the worker waits for the ports without a clock", "worker.c",
     "    if (now != 0 && now < closeDeadline) {", "    if (now < closeDeadline) {"),
    ("the ports that are still open are not logged", "worker.c",
     "    __LogOpenPorts();\n    return true;", "    return true;"),
    ("the hooks stay after a stop", "worker.c",
     "    NetworkAdapterRegistrySetHooks(NULL);\n    while (", "    while ("),
    ("the worker closes the ports while a faulted bridge holds records", "worker.c",
     "        if (state == NETWORK_RUNTIME_STOPPING && oserr == OS_EOK) {",
     "        if (state == NETWORK_RUNTIME_STOPPING &&\n"
     "            (oserr == OS_EOK || NetBridgeIsFaulted(NetCoreGetBridge(runtime->Core)))) {"),
    ("a stop never finishes once the bridge was faulted", "worker.c",
     "        if (state == NETWORK_RUNTIME_STOPPING && oserr == OS_EOK) {",
     "        if (state == NETWORK_RUNTIME_STOPPING && oserr == OS_EOK &&\n"
     "            !NetBridgeIsFaulted(NetCoreGetBridge(runtime->Core))) {"),
    ("the thread that stops the runtime closes the ports", "runtime.c",
     "        thrd_sleep(&(struct timespec) { .tv_nsec = __STOP_POLL_NANOSECONDS }, NULL);\n",
     "        for (uint32_t position = 0, port = 0, device = 0;\n"
     "             NetworkAdapterRegistryNextOpenPort(&position, &device, &port);) {\n"
     "            NetworkAdapterRegistryClose(device, port);\n        }\n"
     "        thrd_sleep(&(struct timespec) { .tv_nsec = __STOP_POLL_NANOSECONDS }, NULL);\n"),
    ("a stop does not log the fault of the bridge", "runtime.c",
     "        ERROR(\"NET-RUNTIME: the bridge is faulted", "        TRACE(\"NET-RUNTIME: the bridge is faulted"),
    ("a quarantined port is not closed", "registry.c",
     "    if (entry->State == ADAPTER_ENTRY_ATTACHED || entry->PendingDriver",
     "    if ((entry->State == ADAPTER_ENTRY_ATTACHED && entry->Adapter->State != NET_ADAPTER_QUARANTINED) ||\n"
     "        entry->PendingDriver"),
    ("a port that waits for its driver is not closed", "registry.c",
     "    if (entry->State == ADAPTER_ENTRY_ATTACHED || entry->PendingDriver != UUID_INVALID) {",
     "    if (entry->State == ADAPTER_ENTRY_ATTACHED) {"),
    ("a quarantined port counts as open", "registry.c",
     "           entry->Adapter->State != NET_ADAPTER_FAILED &&\n"
     "           entry->Adapter->State != NET_ADAPTER_QUARANTINED;\n",
     "           entry->Adapter->State != NET_ADAPTER_FAILED;\n"),
    ("a closed session with a held packet counts as open", "registry.c",
     "    return entry->Adapter->State != NET_ADAPTER_CLOSED &&\n           entry->Adapter->State != NET_ADAPTER_FAILED &&\n",
     "    return entry->Adapter->State != NET_ADAPTER_FAILED &&\n"),
    ("a failed start closes the events of the registry", "runtime.c",
     "    // The worker never ran, so nothing outside this function has seen the stack.\n    __DestroyUnstartedCore(runtime);\n",
     "    __DestroyUnstartedCore(runtime);\n    __CloseEvents(runtime);\n"),
    ("a stop closes the events of the registry", "runtime.c",
     "    runtime->Inet = NULL;\n    atomic_store", "    runtime->Inet = NULL;\n    __CloseEvents(runtime);\n    atomic_store"),
    ("a later start makes new events", "runtime.c",
     "    if (runtime->EventSet >= 0) {\n        return OS_EOK;\n    }\n\n", ""),
    ("the wake event is not in the event set", "runtime.c",
     "{ .events = IOSETSYN, .data.iod = runtime->Wake }", "{ .events = IOSETSYN, .data.iod = runtime->EventSet }"),
)

# The mutations that call the registry from a wrong thread while the worker uses it.
RACES = (
    "the thread that stops the runtime closes the ports",
    "a discovery calls the registry on the server loop",
    "a removal calls the registry on the server loop",
)

# The production sources of the stack, by layer/directory.
STACK = {
    "base/types": ["netaddr"],
    "base/util": ["slot", "indexlist", "timer", "scheduler"],
    "base/packet": ["context", "storage", "packet", "builder", "metadata", "checksum", "frame"],
    "routing/tables": ["interface", "route", "address"],
    "routing/output": ["neighbor", "output", "output-select", "output-send"],
    "wire/link": ["ethernet"],
    "wire/bridge": ["bridge", "ports", "rx", "tx", "tx-results"],
    "core": ["command-queue", "core", "pass", "ingress", "lifecycle", "command-handlers", "modules"],
    "protocols/ipv4": ["arp", "ipv4", "icmp"],
    "protocols/transport": ["ports"],
    "protocols/udp": ["udp", "send", "receive"],
    "protocols/tcp": ["tcp", "input", "output", "timer", "congestion", "assembly", "options"],
    "api/inet": ["inet", "control", "send", "receive", "stream"],
    "api/control": ["control"],
}
RUNTIME_SOURCES = ["services/netd/runtime/latency.c", "services/netd/runtime/protocols.c",
                   "services/netd/runtime/random.c"]
IFCONFIG_SOURCES = ["services/netd/ifconfig/ifconfig.c", "services/netd/ifconfig/dhcp.c",
                    "services/netd/ifconfig/dhcp/client.c", "services/netd/ifconfig/dhcp/lease.c",
                    "services/netd/ifconfig/dhcp/message.c"]
# The Internet socket layer keeps its pipes in the streambuffers of libds, and
# TCP draws its first sequence numbers with SipHash of libds. libds_host.c has
# the host versions of the libds functions that the C library of the target
# supplies.
LIBDS_SOURCES = ["librt/libds/streambuffer.c", "librt/libds/hash_sip.c", "testing/net/libds_host.c"]
ADAPTER_CORE = ["session", "buffers", "leases", "batches", "rx", "tx", "request-scheduler", "events"]


def generate_headers(directory):
    """Generate the protocol headers and the replacements of the OS headers."""
    parser = ROOT / "librt/libgracht/generator/parser.py"
    for side in ("--client", "--server"):
        subprocess.run(["python3", str(parser), "--service",
                        str(ROOT / "protocols/contracts/netadapter.gr"),
                        "--out", str(directory), "--lang-c", side], check=True)
    subprocess.run(["python3", str(parser), "--service", str(ROOT / "protocols/process.gr"),
                    "--out", str(directory), "--lang-c"], check=True)
    # The protocols of main.c.
    for protocol, side in (("device", "--client"), ("net", "--server"), ("netconfig", "--server")):
        subprocess.run(["python3", str(parser), "--service", str(ROOT / f"protocols/{protocol}.gr"),
                        "--out", str(directory), "--lang-c", side], check=True)
    # A wrapper for every public function of the registry, see RegistryCallBegins.
    functions = REGISTRY_FUNCTION.findall(REGISTRY_HEADER.read_text())
    if len(functions) != REGISTRY_HEADER.read_text().count("__EXTERN"):
        sys.exit("not every function of registry.h was found")
    (directory / "registry_calls.h").write_text("".join(
        f'#define {name}(...) ({{ REGISTRY_CALL("{name}"); {name}(__VA_ARGS__); }})\n' for name in functions))
    (directory / "io.h").write_text(
        "int write(int, const void*, unsigned int);\n"
        "int read(int, void*, unsigned int);\nint close(int);\n")
    (directory / "event.h").write_text("#define EVT_RESET_EVENT 0\nint eventd(int, int);\n")
    (directory / "ioset.h").write_text(
        "#pragma once\n#include <time.h>\n#define IOSET_ADD 0\n#define IOSET_DEL 1\n"
        "#define IOSETSYN 1\n#define IOSETIN 2\n#define IOSETLVT 4\n"
        "struct ioset_event { unsigned events; union {int iod;} data; };\n"
        "int ioset(int);\nint ioset_ctrl(int, int, int, struct ioset_event*);\n"
        "int ioset_wait(int, struct ioset_event*, int, struct timespec*);\n")


def build(directory, sanitizers, mutated=None, options=()):
    """Build the test. The directory mutated comes first in the include path."""
    includes = ["testing/net/include", "testing/include", "testing", "services/netd", "services/netd/stack",
                "services/netd/adapters/session", "services/netd/adapters/registry", "librt/libos/include", "librt/libgracht/include",
                "librt/libddk/system/include", "librt/libds/include"]
    sources = ["testing/net/stack_adapter_test.c", "testing/net_shm_mock.c"]
    sources += [f"services/netd/stack/{directory}/{core}.c" for directory, names in STACK.items() for core in names]
    sources += RUNTIME_SOURCES
    sources += IFCONFIG_SOURCES
    sources += [f"services/netd/adapters/session/{core}.c" for core in ADAPTER_CORE]
    sources += LIBDS_SOURCES
    executable = directory / "stack_adapter_test"
    command = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-D_DEFAULT_SOURCE",
               "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unused-function",
               "-Wno-sign-compare", "-Wno-format", "-fsanitize=" + sanitizers, "-fno-sanitize-recover=all",
               "-fno-omit-frame-pointer", "-ffunction-sections", "-fdata-sections", "-DVALI", "-DTIME_MONOTONIC=2", "-fasm-blocks", "-DSERVICEAPI=static inline",
               "-DSERVICEABI=", "-DNET_CORE_TEST_HOOKS", "-D__STOP_TIMEOUT_NANOSECONDS=" + STOP_TIMEOUT_NANOSECONDS,
               f"-DCLOSE_TIMEOUT_MILLISECONDS={CLOSE_TIMEOUT_MILLISECONDS}",
               f"-D__CLOSE_TIMEOUT_NANOSECONDS={CLOSE_TIMEOUT_MILLISECONDS * 1000000}ULL",
               f"-DQUERY_TIMEOUT_MILLISECONDS={QUERY_TIMEOUT_MILLISECONDS}",
               f"-D__QUERY_TIMEOUT_MICROSECONDS={QUERY_TIMEOUT_MILLISECONDS * 1000}ULL",
               f"-DNET_TEST_CALL_TIMEOUT_MILLISECONDS={CALL_TIMEOUT_MILLISECONDS}", *options]
    if mutated is not None:
        command.append("-I" + str(mutated))
    command.append("-I" + str(directory))
    command += ["-I" + str(ROOT / include) for include in includes]
    # main.c needs a few headers of the target. Those that the host has too are the host's.
    command += ["-idirafter", str(ROOT / "librt/libc/include")]
    command += [str(ROOT / source) for source in sources]
    # Production functions that the test never calls need parts the host does not have.
    command += ["-pthread", "-Wl,--gc-sections"]
    # The test keeps the DHCP client of the stack from sending through this call.
    command += ["-Wl,--wrap=NetIfconfigDhcpOnLinkUp", "-o", str(executable)]
    subprocess.run(command, check=True)
    return executable


def run_test(executable):
    """Run the test. Return None if it passed, or the line that says why it failed.

    Raises subprocess.TimeoutExpired if it does not end in time.
    """
    environment = {**os.environ, "TSAN_OPTIONS": "halt_on_error=1"}
    result = subprocess.run([str(executable)], capture_output=True, text=True, errors="replace",
                            env=environment, timeout=RUN_TIMEOUT_SECONDS)
    if result.returncode == 0:
        return None
    failure = FAILURE.search(result.stderr)
    return failure.group(0) if failure is not None else f"exit code {result.returncode}"


def check_mutations(directory, sanitizers, races):
    """Fail if a mutation leaves the test passing or keeps it from ending.

    With races only the mutations of RACES are built, without the check of the thread,
    and each one must end with a data race.
    """
    if missing := set(RACES) - {mutation[0] for mutation in MUTATIONS}:
        sys.exit(f"RACES names unknown mutations: {missing}")
    options = ("-DUNCHECKED_CALLERS",) if races else ()
    mutated = directory / "mutated"
    copies = mutated / "runtime"
    copies.mkdir(parents=True)
    for name, source, before, after in MUTATIONS:
        if races and name not in RACES:
            continue
        # The sources include each other by name, so all of them are copied.
        for path in RUNTIME.iterdir():
            (copies / path.name).write_text(path.read_text().replace('"../', f'"{RUNTIME.parent}/'))
        for include, path in OTHER_SOURCES.items():
            (mutated / include).parent.mkdir(exist_ok=True)
            (mutated / include).write_text(path.read_text())
        target = mutated / source if source in OTHER_SOURCES else copies / source
        text = target.read_text()
        if text.count(before) != 1:
            sys.exit(f"mutation {name!r}: the text to replace appears {text.count(before)} times in {source}")
        target.write_text(text.replace(before, after))
        executable = build(directory, sanitizers, mutated, options)
        try:
            failure = run_test(executable)
        except subprocess.TimeoutExpired:
            sys.exit(f"mutation {name!r} did not end within {RUN_TIMEOUT_SECONDS} seconds")
        if failure is None:
            sys.exit(f"mutation {name!r} was not caught")
        if races and "data race" not in failure:
            sys.exit(f"mutation {name!r} gave no data race: {failure}")
        print(f"mutation rejected: {name} ({failure})", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tsan", action="store_true")
    parser.add_argument("--mutation-check", action="store_true",
                        help="Also check that every mutation of MUTATIONS makes the test fail, "
                             "or with --tsan that every one of RACES gives a data race.")
    arguments = parser.parse_args()
    sanitizers = "thread" if arguments.tsan else "address,undefined"

    with tempfile.TemporaryDirectory(prefix="net-stack-adapter-test-") as name:
        directory = Path(name)
        generate_headers(directory)
        subprocess.run([str(build(directory, sanitizers))], check=True, timeout=RUN_TIMEOUT_SECONDS)
        if arguments.mutation_check:
            check_mutations(directory, sanitizers, arguments.tsan)


if __name__ == "__main__":
    main()
