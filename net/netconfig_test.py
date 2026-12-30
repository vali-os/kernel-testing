"""Build and run the host test of the network configuration service and its tool.

It compiles services/netd/netconfig.c and apps/ifconfig/format.c with the code
that the generator makes from protocols/netconfig.gr. A second program tests
how the watcher of testing/target/netdriverend waits for netd. Run from anywhere.

--mutation-check also builds each mutation of MUTATIONS from a private
copy of its source, and fails if the test still passes.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SERVICE = "services/netd/netconfig.c"
FORMAT = "apps/ifconfig/format.c"
QUERY = "testing/target/netdriverend/interface_query.c"
WATCHER = "testing/target/netdriverend/netdriverend.c"

# Each mutation breaks one rule: its name, the source, the text to replace,
# which must appear exactly once, and the new text.
MUTATIONS = (
    ("a failed query is converted", SERVICE, "    if (oserr == OS_EOK) {\n        __ToContractInfo", "    {\n        __ToContractInfo"),
    ("an answer that cannot be sent is not logged", SERVICE, "    if (status != 0) {", "    if (false) {"),
    ("an interface without an adapter is unavailable", SERVICE, "    if (binding->InstanceId == 0) {", "    if (false) {"),
    ("a lease without an end has seconds", SERVICE, "    if (lease->ExpiresAt == NET_DHCP_TIME_NONE) {", "    if (false) {"),
    ("a lease that has ended has seconds", SERVICE, "    if (lease->ExpiresAt <= now) {", "    if (false) {"),
    ("a long lease has no end", SERVICE, "(uint32_t)seconds : __LEASE_WITHOUT_END - 1;", "(uint32_t)seconds : __LEASE_WITHOUT_END;"),
    ("a rebinding client is not renewing", SERVICE, "        case NET_DHCP_STATE_REBINDING:\n", ""),
    ("an IPv6 address is cut off", SERVICE, "result.data_count = NET_IPV6_SIZE;", "result.data_count = NET_IPV4_SIZE;"),
    ("the DNS servers are left out", SERVICE, "    out->dns_servers_count = i;", "    out->dns_servers_count = 0;"),
    ("an IPv4 address of a wrong size is read", FORMAT, " && address->data_count == __IPV4_BYTES", ""),
    ("an IPv6 address of a wrong size is read", FORMAT, " && address->data_count == __IPV6_BYTES", ""),
    ("a text that does not fit is not reported", FORMAT, "    return out.Length < out.Capacity ? 0 : -1;", "    return 0;"),
    ("a full buffer is written past", FORMAT, "    if (text->Length >= text->Capacity) {", "    if (false) {"),
    ("a lease without an end shows seconds", FORMAT, "info->lease_seconds == __LEASE_WITHOUT_END", "false"),
    ("netd is looked up twice", QUERY, "VALI_MSG_INIT_HANDLE(netd)", "VALI_MSG_INIT_HANDLE(OSServiceGetNet())"),
    ("a failed send means that netd is not started", QUERY, "return OS_ECONNABORTED;", "return OS_ENOENT;"),
    ("a missing netd ends the wait", WATCHER, "queryStatus != OS_EOK && queryStatus != OS_ENOENT", "queryStatus != OS_EOK"),
    ("a netd that never starts is not logged", WATCHER, "            if (queryStatus == OS_ENOENT) {", "            if (false) {"),
)


def build(directory, replacements=None):
    """Compile the test. replacements maps a source to the file that is used instead."""
    replacements = replacements or {}
    executable = directory / "netconfig_test"
    command = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-g", "-O1",
               "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unused-function",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DSERVICEAPI=", "-DSERVICEABI=",
               "-isystem", str(directory / "protocols")]
    for source in replacements:
        command += ["-iquote", str((ROOT / source).parent)]
    command += ["-I" + str(ROOT / include) for include in
                ("testing/net/include", "testing/include", "testing/net", "services/netd", "services/netd/stack",
                 "librt/libos/include", "librt/libddk/system/include", "librt/libds/include", "librt/libgracht/include")]
    command.append(str(ROOT / "testing/net/netconfig_test.c"))
    command += [str(replacements.get(source, ROOT / source)) for source in (SERVICE, FORMAT)]
    command += ["-o", str(executable)]
    subprocess.run(command, check=True)
    return executable


def build_watcher(directory, replacements=None):
    """Compile the test of the watcher, which includes QUERY and WATCHER."""
    executable = directory / "interface_query_test"
    command = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-g", "-O1",
               "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unused-function",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
               "-fms-extensions",
               "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-isystem", str(directory / "client")]
    for source in replacements or {}:
        command += ["-iquote", str(replacements[source].parent)]
    command += ["-iquote", str((ROOT / QUERY).parent)]
    command += ["-I" + str(ROOT / include) for include in
                ("testing/net/include", "testing/include", "testing/net", "services/netd/stack", "librt/libos/include",
                 "librt/libddk/system/include", "librt/libds/include", "librt/libgracht/include")]
    # Only internal/_utils.h comes from here. Every other header of libc is the host's.
    command += ["-idirafter", str(ROOT / "librt/libc/include")]
    command += [str(ROOT / "testing/net/interface_query_test.c"), "-o", str(executable)]
    subprocess.run(command, check=True)
    return executable


def check_mutations(directory):
    """Fail if a mutation leaves the test passing."""
    for name, source, before, after in MUTATIONS:
        text = (ROOT / source).read_text()
        if text.count(before) != 1:
            sys.exit(f"mutation {name!r}: the text to replace appears {text.count(before)} times in {source}")
        copies = directory / "mutation"
        shutil.rmtree(copies, ignore_errors=True)
        copies.mkdir()
        copy = copies / Path(source).name
        copy.write_text(text.replace(before, after))
        builder = build_watcher if source in (QUERY, WATCHER) else build
        executable = builder(directory, {source: copy})
        if subprocess.run([str(executable)], capture_output=True).returncode == 0:
            sys.exit(f"mutation {name!r} was not caught")
        print(f"mutation rejected: {name}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true",
                        help="Also check that every mutation of MUTATIONS makes the test fail.")
    arguments = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="net-netconfig-test-") as name:
        directory = Path(name)
        (directory / "protocols").mkdir()
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/netconfig.gr"),
                        "--out", str(directory / "protocols"), "--lang-c", "--server"], check=True)
        # The two sides share a header name, so the client code has its own directory.
        (directory / "client").mkdir()
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/netconfig.gr"),
                        "--out", str(directory / "client"), "--lang-c", "--client"], check=True)
        subprocess.run([str(build(directory))], check=True)
        subprocess.run([str(build_watcher(directory))], check=True)
        if arguments.mutation_check:
            check_mutations(directory)


if __name__ == "__main__":
    main()
