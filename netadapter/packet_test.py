"""Test TX construction and retained RX against the real pool, queue and close implementation.

--mutation-check also builds each mutation of MUTATIONS from a private copy of
the session core, and fails if net_adapter_test still passes.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SESSION = ROOT / "services/netd/adapters/session"

# Each mutation breaks one rule: its name, the source, the text to replace,
# which must appear exactly once, and the new text.
MUTATIONS = (
    ("control deadline is missing", "request-scheduler.c",
     "        deadline = adapter->Control.Deadline;\n", ""),
    ("batch deadline is missing", "request-scheduler.c",
     "            deadline = __EarlierOf(deadline, adapter->Window.Batches[i].Deadline);\n", ""),
    ("ACK deadline is missing", "request-scheduler.c",
     "        deadline = __EarlierOf(deadline, adapter->Ack.Deadline);\n", ""),
    ("drain deadline is missing", "request-scheduler.c",
     "        return adapter->Drain.Deadline;\n", "        return NET_ADAPTER_DEADLINE_NONE;\n"),
    ("poll time is missing", "request-scheduler.c",
     "    return __DrainPollTime(adapter, stats);\n", "    return NET_ADAPTER_DEADLINE_NONE;\n"),
    ("needed drain is not due", "request-scheduler.c",
     "    if (adapter->Drain.Needed) {\n        return now;\n    }\n", ""),
    ("RX refill time is missing", "request-scheduler.c",
     "        deadline = __EarlierOf(deadline, adapter->Rx.RetryAt);\n", ""),
    ("RX refill time that has passed is due", "request-scheduler.c",
     "        adapter->Rx.RetryAt > now) {", "        true) {"),
    ("close retry is missing", "request-scheduler.c",
     "        adapter->Control.Request.Operation == SERVICE_CTT_NETADAPTER_CLOSE_ID)) {\n"
     "        return adapter->Control.Deadline;",
     "        adapter->Control.Request.Operation == SERVICE_CTT_NETADAPTER_CLOSE_ID)) {\n"
     "        return NET_ADAPTER_DEADLINE_NONE;"),
    ("close is not due at once", "request-scheduler.c",
     "        return adapter->Control.Deadline;\n    }\n    return now;\n",
     "        return adapter->Control.Deadline;\n    }\n    return NET_ADAPTER_DEADLINE_NONE;\n"),
    ("close waits for a request that it drops", "request-scheduler.c",
     "    if (adapter->Control.Pending && (!adapter->Session.id ||\n"
     "        adapter->Control.Request.Operation == SERVICE_CTT_NETADAPTER_CLOSE_ID)) {",
     "    if (adapter->Control.Pending) {"),
    ("setup step is not due", "request-scheduler.c",
     "        case NET_ADAPTER_PREPARE:\n            return true;", "        case NET_ADAPTER_PREPARE:\n            return false;"),
    ("query is not due", "request-scheduler.c",
     "            return adapter->Intent.CountersNeeded || adapter->Intent.LinkNeeded;", "            return false;"),
    ("stop is not due", "request-scheduler.c",
     "    if (adapter->Intent.Stop != ADAPTER_STOP_NONE && __IsAdapterStoppable(adapter)) {\n        return true;",
     "    if (adapter->Intent.Stop != ADAPTER_STOP_NONE && __IsAdapterStoppable(adapter)) {\n        return false;"),
    ("dead session has a deadline", "request-scheduler.c",
     "    if (adapter == NULL || __IsAdapterDead(adapter)) {", "    if (adapter == NULL) {"),
    ("idle port is polled like one with TX", "request-scheduler.c",
     "    return adapter->Drain.NextIdlePoll;\n", "    return adapter->Drain.NextPoll;\n"),
    ("TX is polled like an idle port", "request-scheduler.c",
     "    if (stats->TxOutstanding || adapter->Window", "    if (adapter->Window"),
    ("known gap is polled like an idle port", "request-scheduler.c",
     "    if (stats->TxOutstanding || adapter->Window.Highest > stats->ProcessedCompletion) {",
     "    if (stats->TxOutstanding) {"),
    ("TX after an idle time is polled at once", "request-scheduler.c",
     "            if (!stats.TxOutstanding &&\n", "            if (false &&\n"),
    ("more TX moves the poll", "request-scheduler.c", "            if (!stats.TxOutstanding &&\n", "            if (true &&\n"),
    ("repeated drain counts as a poll", "request-scheduler.c",
     "        if (adapter->Drain.Needed || adapter->Drain.State != ADAPTER_DRAIN_IDLE) {",
     "        if (adapter->Drain.Needed) {"),
    ("needed drain counts as a poll", "request-scheduler.c",
     "        if (adapter->Drain.Needed || adapter->Drain.State != ADAPTER_DRAIN_IDLE) {",
     "        if (adapter->Drain.State != ADAPTER_DRAIN_IDLE) {"),
    ("poll asks for the link", "events.c",
     "    if (adapter->Drain.Reason == ADAPTER_DRAIN_RECOVERY) {", "    if (true) {"),
    ("recovery does not ask for the link", "events.c",
     "    if (adapter->Drain.Reason == ADAPTER_DRAIN_RECOVERY) {", "    if (false) {"),
    ("link is not asked for after open", "session.c",
     "            adapter->Intent.LinkNeeded = true;\n", ""),
    ("quarantine outlives the driver", "session.c",
     "    if (adapter->State == NET_ADAPTER_CLOSED || adapter->State == NET_ADAPTER_FAILED) {\n        return OS_EOK;",
     "    if (adapter->State == NET_ADAPTER_CLOSED || adapter->State == NET_ADAPTER_FAILED ||\n"
     "        adapter->State == NET_ADAPTER_QUARANTINED) {\n        return OS_EOK;"),
    ("ended driver closes a failed session", "session.c",
     "    if (adapter->State == NET_ADAPTER_CLOSED || adapter->State == NET_ADAPTER_FAILED) {\n        return OS_EOK;",
     "    if (adapter->State == NET_ADAPTER_CLOSED) {\n        return OS_EOK;"),
    ("late reply is taken after the driver ended", "session.c",
     "    adapter->Control.Pending = false;\n    adapter->Intent.CloseRequested = true;\n\n    // The steps",
     "    adapter->Intent.CloseRequested = true;\n\n    // The steps"),
    ("unreadable reply opens a closed session again", "session.c",
     "    if (adapter->State == NET_ADAPTER_CLOSED) {\n        return;\n    }\n\n    if (!adapter->Control.Pending) {",
     "    if (!adapter->Control.Pending) {"),
    ("frames of an ended driver get no result", "session.c",
     "        oserr = __CancelWorkerLeases(adapter);\n", "        oserr = OS_EOK;\n"),
    ("held packet does not keep the memory", "buffers.c",
     "        if ((pool->State != POOL_LOCAL && pool->State != POOL_RETIRED) ||\n"
     "            pool->FreeCount != pool->Description.slot_count)\n",
     "        if (pool->State != POOL_LOCAL && pool->State != POOL_RETIRED)\n"),
    ("idle poll interval of zero is accepted", "session.c",
     " || config->IdlePollMilliseconds == 0", ""),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--mutation-check", action="store_true",
                    help="Also check that every mutation of MUTATIONS makes net_adapter_test fail.")
arguments = parser.parse_args()


def check_mutations(directory, flags):
    """Fail if a mutation leaves net_adapter_test passing."""
    mutated = Path(directory) / "mutated"
    mutated.mkdir()
    executable = str(Path(directory) / "net_adapter_mutated")
    for name, source, before, after in MUTATIONS:
        # The sources include each other by name, so all of them are copied.
        for path in SESSION.iterdir():
            (mutated / path.name).write_text(path.read_text())
        text = (mutated / source).read_text()
        if text.count(before) != 1:
            sys.exit(f"mutation {name!r}: the text to replace appears {text.count(before)} times in {source}")
        (mutated / source).write_text(text.replace(before, after))
        # The copies come first, so the test includes their headers too.
        command = flags[:1] + ["-I" + str(mutated)] + flags[1:]
        command += [str(ROOT / "testing/net_adapter_test.c"), str(ROOT / "testing/net_shm_mock.c"),
                    str(ROOT / "testing/netadapter/log_capture.c")]
        command += [str(path) for path in sorted(mutated.glob("*.c"))] + ["-o", executable]
        subprocess.run(command, check=True)
        if subprocess.run([executable], capture_output=True, timeout=60).returncode == 0:
            sys.exit(f"mutation {name!r} was not caught by net_adapter_test")
        print(f"mutation rejected: {name}", flush=True)


with tempfile.TemporaryDirectory(prefix="net-packet-test-") as directory:
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/contracts/netadapter.gr"),
                    "--out", directory, "--lang-c", "--server"], check=True)
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/process.gr"),
                    "--out", directory, "--lang-c"], check=True)
    # testing/netadapter/log comes first, so its ddk/utils.h replaces the one
    # of the DDK and the log lines of the session core go to the log capture.
    includes = ["testing/netadapter/log", "testing/include", "testing", "services/netd/adapters/session",
                "librt/libos/include", "librt/libgracht/include", "librt/libddk/include"]
    sources = ["testing/netadapter/packet_test.c", "testing/net_shm_mock.c", "testing/netadapter/log_capture.c"]
    sources += [f"services/netd/adapters/session/{name}.c" for name in ("session", "buffers", "leases", "batches", "rx", "tx")]
    command = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L",
               "-DSERVICEAPI=", "-DSERVICEABI=", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
               "-isystem", directory]
    command += ["-I" + str(ROOT / path) for path in includes]
    command += [str(ROOT / path) for path in sources]
    command += shlex.split(os.environ.get("NET_PACKET_TEST_CFLAGS", ""))
    command += ["-o", str(Path(directory) / "test")]
    subprocess.run(command, check=True)
    subprocess.run([str(Path(directory) / "test")], check=True)

    core = [str(ROOT / f"services/netd/adapters/session/{name}.c") for name in
            ("session", "buffers", "leases", "batches", "rx", "tx", "request-scheduler", "events")]
    extra_flags = command[:command.index(str(ROOT / sources[0]))]
    extra_flags += ['-Wno-unused-function', '-Wno-sign-compare', '-I' + str(ROOT / 'testing')]
    for test in ('net_buffers_test.c', 'net_adapter_test.c', 'netadapter/fake_test.c'):
        executable = str(Path(directory) / Path(test).stem)
        subprocess.run(extra_flags + [str(ROOT / 'testing' / test),
                                      str(ROOT / 'testing/net_shm_mock.c'),
                                      str(ROOT / 'testing/netadapter/log_capture.c')] + core +
                       ['-o', executable], check=True)
        subprocess.run([executable], check=True)
    if arguments.mutation_check:
        check_mutations(directory, extra_flags)
