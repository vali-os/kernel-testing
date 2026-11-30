"""Build and run the netd stack host tests with ASan and UBSan.

Each test is a C program that compiles the production sources of the netd
stack. Pass test names to run only those, and --tsan to build with ThreadSanitizer
instead (used by the threaded bridge tests).
"""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]

# The production sources below the stack worker, by directory. The command queue
# lives in core/ but needs nothing else from it, so every test can link it.
BASE = {
    "types": ["netaddr"],
    "util": ["slot", "indexlist", "ring", "timer", "scheduler"],
    "packet": ["context", "storage", "packet", "builder", "metadata", "cursor", "checksum", "frame"],
    "tables": ["interface", "route", "address"],
    "output": ["neighbor", "output", "output-attempt", "output-select"],
    "operations": ["engine", "operation", "endpoint", "passes"],
    "core": ["command-queue"],
}
BASE_SOURCES = [f"services/netd/stack/{directory}/{name}.c" for directory, names in BASE.items() for name in names]
LINK_SOURCES = ["services/netd/stack/link/ethernet.c"]

# The bridge and the stack worker. Each is split over several files that share
# a private header (bridge/bridge-private.h, core/core-private.h), so the files of
# both are always linked together.
BRIDGE_FILES = ["bridge", "ports", "rx", "tx", "tx-results"]
WORKER_FILES = ["core", "pass", "ingress", "lifecycle", "command-handlers", "modules"]
BRIDGE_SOURCES = ([f"services/netd/stack/bridge/{name}.c" for name in BRIDGE_FILES] +
                  [f"services/netd/stack/core/{name}.c" for name in WORKER_FILES])

# The neighbor cache and what it needs. Its test replaces the output engine
# with a function that counts notifications, so the output files are left out.
NEIGHBOR_SOURCES = [f"services/netd/stack/{name}.c" for name in
                    ("types/netaddr", "util/slot", "util/timer", "util/scheduler", "output/neighbor")]

# ARP, IPv4 and ICMP, and the file that connects them to the stack.
PROTOCOL_SOURCES = ([f"services/netd/stack/ipv4/{name}.c" for name in ("arp", "ipv4", "icmp")] +
                    ["services/netd/stack/runtime/protocols.c"])

# Tests that include the adapter headers need the generated netadapter protocol.
NEEDS_PROTOCOL = {"bridge_test", "bridge_thread_test", "stack_shutdown_test", "stack_lifecycle_test",
                  "lifecycle_thread_test", "operation_output_test", "ipv4_test"}

# Every test and the production sources it needs.
TESTS = {
    "ring_test": BASE_SOURCES,
    "slot_gate_test": BASE_SOURCES,
    "index_list_test": BASE_SOURCES,
    "command_test": BASE_SOURCES,
    "bridge_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "bridge_thread_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "stack_shutdown_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "stack_lifecycle_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "packet_test": BASE_SOURCES,
    "cursor_checksum_test": BASE_SOURCES,
    "frame_test": BASE_SOURCES,
    "ethernet_test": BASE_SOURCES + LINK_SOURCES,
    "neighbor_test": NEIGHBOR_SOURCES,
    "interface_route_test": BASE_SOURCES,
    "output_test": BASE_SOURCES,
    "timer_scheduler_test": BASE_SOURCES,
    "operation_test": BASE_SOURCES,
    "lifecycle_thread_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "operation_output_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES,
    "ipv4_test": BASE_SOURCES + LINK_SOURCES + BRIDGE_SOURCES + PROTOCOL_SOURCES,
}

NETD = ROOT / "services/netd"

# The directories each directory of netd may include headers from, besides its
# own. The packet stack is in stack/, and a lower layer of it never includes a
# higher one. From the bottom: types and util, then packet, then link and
# tables (which do not include each other), then output (the output engine and
# the neighbor cache), then the protocol module interface, then ipv4,
# operations and bridge, then core (the stack object), and runtime on top.
#
# The protocol module interface is one header, core/module.h. It has a rule of
# its own, so ipv4 and operations can include it without the rest of core.
# core does not include operations. The operation engine is a module that
# whoever needs it adds through the module services.
#
# adapters/session is the session core and knows nothing about the registry.
# adapters/registry knows nothing about the stack. runtime is the only stack
# directory that names the protocol modules, and with bridge the only one that
# includes the registry. sockets is the socket manager, which shares no code
# with the stack. "." stands for the files in the netd directory itself
# (main.c).
MODULE_HEADER = "stack/core/module.h"


def stack(*names):
    """Return the rule entries of the named stack directories."""
    return [f"stack/{name}" for name in names]


INCLUDE_RULES = {
    "stack/types": [],
    "stack/util": [],
    "stack/packet": stack("types", "util"),
    "stack/link": stack("types", "util", "packet"),
    "stack/tables": stack("types", "util", "packet"),
    "stack/output": stack("types", "util", "packet", "tables"),
    MODULE_HEADER: stack("types", "util", "packet", "link", "tables", "output"),
    "stack/ipv4": stack("types", "util", "packet", "link", "tables", "output") + [MODULE_HEADER],
    "stack/operations": stack("types", "util", "packet", "tables") + [MODULE_HEADER],
    "stack/bridge": stack("types", "util", "packet", "tables") + ["adapters/registry"],
    "stack/core": stack("types", "util", "packet", "link", "tables", "output", "bridge") + [MODULE_HEADER],
    "stack/runtime": stack("types", "util", "packet", "link", "tables", "output", "ipv4", "bridge", "core") +
                     [MODULE_HEADER, "adapters/registry"],
    "sockets": [],
    "adapters/session": [],
    "adapters/registry": ["adapters/session"],
    ".": ["adapters/registry", "stack/runtime", "sockets"],
}

INCLUDE_PATTERN = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.MULTILINE)


def rule_directory(path):
    """Return the entry of INCLUDE_RULES that a netd file belongs to.

    path is relative to netd. A file that has an entry of its own belongs to
    that entry. Otherwise the longest entry that is a parent of the file wins,
    so sockets/domains/local.c belongs to sockets and stack/core/core.c to
    stack/core. A file in the netd directory itself belongs to ".".
    """
    if path in INCLUDE_RULES:
        return path
    parent = Path(path).parent
    while parent.as_posix() != ".":
        if parent.as_posix() in INCLUDE_RULES:
            return parent.as_posix()
        parent = parent.parent
    return "."


def netd_includes(source):
    """Return the netd files that source includes, and the ones it cannot find.

    The first list holds paths relative to netd. The second holds quoted
    includes that name a directory but resolve to no file, which is what a
    moved header leaves behind. A quoted include without a directory is a
    generated protocol header and is not checked.
    """
    found = []
    missing = []
    for name in INCLUDE_PATTERN.findall(source.read_text()):
        for base in (source.parent, NETD):
            target = (base / name).resolve()
            if target.is_file() and target.is_relative_to(NETD):
                found.append(target.relative_to(NETD).as_posix())
                break
        else:
            if "/" in name:
                missing.append(name)
    return found, missing


def check_include_rules():
    """Fail if a netd source includes a header it may not, or one that is gone."""
    errors = []
    sources = sorted(path for path in NETD.rglob("*.[ch]"))
    for source in sources:
        name = source.relative_to(NETD).as_posix()
        directory = rule_directory(name)
        if directory == "." and "/" in name:
            errors.append(f"{name} is in a directory without an include rule")
            continue
        found, missing = netd_includes(source)
        for target in missing:
            errors.append(f"{name} includes {target}, which does not exist")
        for target in found:
            target_directory = rule_directory(target)
            if target_directory != directory and target_directory not in INCLUDE_RULES[directory]:
                errors.append(f"{name} must not include {target}")
    if errors:
        sys.exit("include rules broken:\n  " + "\n  ".join(errors))
    print("include_rules: ok")



def generate_protocols(directory):
    """Generate the gracht headers that the adapter headers include."""
    protocols = Path(directory) / "protocols"
    if protocols.exists():
        return protocols
    protocols.mkdir()
    parser = ROOT / "librt/libgracht/generator/parser.py"
    subprocess.run(["python3", str(parser), "--service", str(ROOT / "protocols/contracts/netadapter.gr"),
                    "--out", str(protocols), "--lang-c", "--server"], check=True)
    subprocess.run(["python3", str(parser), "--service", str(ROOT / "protocols/process.gr"),
                    "--out", str(protocols), "--lang-c"], check=True)
    return protocols


def build_and_run(name, sources, directory, sanitizers):
    executable = Path(directory) / name
    command = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L",
               "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
               "-fsanitize=" + sanitizers, "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
               "-DSERVICEAPI=", "-DSERVICEABI=", "-DNET_CORE_TEST_HOOKS"]
    # testing/net/include comes first, so its ddk/utils.h replaces the one of
    # the DDK. The other DDK headers the sources use (ddk/byteorder.h) build
    # on the host as they are.
    includes = ["testing/net/include", "testing/include", "testing/net",
                "services/netd/stack", "librt/libos/include", "librt/libddk/include"]
    if sanitizers == "thread":
        # The C library mutexes are invisible to ThreadSanitizer, so tests that
        # run under it use wrappers around pthread.
        includes.insert(0, "testing/net/tsan")
    if name in NEEDS_PROTOCOL:
        includes += ["testing", "librt/libgracht/include"]
        command += ["-isystem", str(generate_protocols(directory))]
    command += ["-pthread"]
    for include in includes:
        command.append("-I" + str(ROOT / include))
    command.append(str(ROOT / f"testing/net/{name}.c"))
    command += [str(ROOT / source) for source in sources]
    command += shlex.split(os.environ.get("NET_CORE_TEST_CFLAGS", ""))
    command += ["-o", str(executable)]
    subprocess.run(command, check=True)
    subprocess.run([str(executable)], check=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*")
    parser.add_argument("--tsan", action="store_true")
    parser.add_argument("--ubsan", action="store_true",
                        help="UBSan only. The allocator of ASan hides alignment faults of objects.")
    arguments = parser.parse_args()

    selected = arguments.tests or list(TESTS)
    unknown = [name for name in selected if name not in TESTS]
    if unknown:
        sys.exit("unknown test: " + ", ".join(unknown))

    check_include_rules()

    sanitizers = "thread" if arguments.tsan else "undefined" if arguments.ubsan else "address,undefined"
    with tempfile.TemporaryDirectory(prefix="net-core-test-") as directory:
        for name in selected:
            if not (ROOT / f"testing/net/{name}.c").exists():
                continue
            build_and_run(name, TESTS[name], directory, sanitizers)


if __name__ == "__main__":
    main()
