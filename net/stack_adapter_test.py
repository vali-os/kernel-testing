"""Build and run the joined test of the packet stack and the production adapter code.

The program compiles the adapter registry, the adapter core, the bridge, the stack
worker and the runtime from the production sources. Only the operating system
(mutex, job, event set, shared memory) and the driver (the controller model of
net_adapter_test.c) are replaced. Run from anywhere. Pass --tsan to use
ThreadSanitizer instead of ASan and UBSan.

--mutation-check also builds each mutation of MUTATIONS from a private copy of
the runtime sources, and fails if the test still passes.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]

# The runtime gives up waiting for the adapter after this long. The test needs the
# stop that has to keep waiting to report so quickly.
STOP_TIMEOUT_NANOSECONDS = "500000000ULL"

# How long an interface query waits for the stack worker in this test.
QUERY_TIMEOUT_MILLISECONDS = 1000

RUNTIME = ROOT / "services/netd/runtime"

# Each mutation breaks one rule of the interface query or one limit of the
# bridge: its name, the source in RUNTIME, the text to replace, which must
# appear exactly once, and the new text.
MUTATIONS = (
    ("a query without a running stack is accepted", "runtime.c",
     "        return OS_ENOTSUPPORTED;", "        return OS_ENOENT;"),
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
)

# The production sources of the stack, by layer/directory.
STACK = {
    "base/types": ["netaddr"],
    "base/util": ["slot", "indexlist", "ring", "timer", "scheduler"],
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
    (directory / "io.h").write_text(
        "int write(int, const void*, unsigned int);\n"
        "int read(int, void*, unsigned int);\nint close(int);\n")
    (directory / "event.h").write_text("#define EVT_RESET_EVENT 0\nint eventd(int, int);\n")
    (directory / "ioset.h").write_text(
        "#pragma once\n#include <time.h>\n#define IOSET_ADD 0\n#define IOSETSYN 1\n"
        "struct ioset_event { unsigned events; union {int iod;} data; };\n"
        "int ioset(int);\nint ioset_ctrl(int, int, int, struct ioset_event*);\n"
        "int ioset_wait(int, struct ioset_event*, int, struct timespec*);\n")


def build(directory, sanitizers, mutated=None):
    """Build the test. The directory mutated comes first in the include path."""
    includes = ["testing/net/include", "testing/include", "testing", "services/netd", "services/netd/stack",
                "services/netd/adapters/session", "services/netd/adapters/registry", "librt/libos/include", "librt/libgracht/include",
                "librt/libddk/include", "librt/libds/include"]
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
               "-fno-omit-frame-pointer", "-ffunction-sections", "-fdata-sections", "-DVALI", "-DTIME_MONOTONIC=2", "-DSERVICEAPI=static inline",
               "-DSERVICEABI=", "-DNET_CORE_TEST_HOOKS", "-D__STOP_TIMEOUT_NANOSECONDS=" + STOP_TIMEOUT_NANOSECONDS,
               f"-DQUERY_TIMEOUT_MILLISECONDS={QUERY_TIMEOUT_MILLISECONDS}",
               f"-D__QUERY_TIMEOUT_MICROSECONDS={QUERY_TIMEOUT_MILLISECONDS * 1000}ULL"]
    if mutated is not None:
        command.append("-I" + str(mutated))
    command.append("-I" + str(directory))
    command += ["-I" + str(ROOT / include) for include in includes]
    command += [str(ROOT / source) for source in sources]
    # The registry worker is not part of this test and needs the real scheduler.
    command += ["-pthread", "-Wl,--gc-sections"]
    # The test keeps the DHCP client of the stack from sending through this call.
    command += ["-Wl,--wrap=NetIfconfigDhcpOnLinkUp", "-o", str(executable)]
    subprocess.run(command, check=True)
    return executable


def check_mutations(directory, sanitizers):
    """Fail if a mutation leaves the test passing."""
    mutated = directory / "mutated"
    copies = mutated / "runtime"
    copies.mkdir(parents=True)
    for name, source, before, after in MUTATIONS:
        # The sources include each other by name, so all of them are copied.
        for path in RUNTIME.iterdir():
            (copies / path.name).write_text(path.read_text().replace('"../', f'"{RUNTIME.parent}/'))
        text = (copies / source).read_text()
        if text.count(before) != 1:
            sys.exit(f"mutation {name!r}: the text to replace appears {text.count(before)} times in {source}")
        (copies / source).write_text(text.replace(before, after))
        executable = build(directory, sanitizers, mutated)
        if subprocess.run([str(executable)], capture_output=True).returncode == 0:
            sys.exit(f"mutation {name!r} was not caught")
        print(f"mutation rejected: {name}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tsan", action="store_true")
    parser.add_argument("--mutation-check", action="store_true",
                        help="Also check that every mutation of MUTATIONS makes the test fail.")
    arguments = parser.parse_args()
    sanitizers = "thread" if arguments.tsan else "address,undefined"

    with tempfile.TemporaryDirectory(prefix="net-stack-adapter-test-") as name:
        directory = Path(name)
        generate_headers(directory)
        subprocess.run([str(build(directory, sanitizers))], check=True)
        if arguments.mutation_check:
            check_mutations(directory, sanitizers)


if __name__ == "__main__":
    main()
