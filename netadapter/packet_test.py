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
     "        case NET_ADAPTER_OPEN:\n            return true;", "        case NET_ADAPTER_OPEN:\n            return false;"),
    ("query is not due", "request-scheduler.c",
     "            return adapter->Intent.CountersNeeded;", "            return false;"),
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
    ("no poll while the driver holds nothing", "request-scheduler.c",
     "    if (stats->TxOutstanding || adapter->Window",
     "    if (!stats->TxOutstanding && !stats->RxOutstanding) {\n        return NET_ADAPTER_DEADLINE_NONE;\n    }\n"
     "    if (stats->TxOutstanding || adapter->Window"),
    ("link of a drain end is not taken", "events.c",
     "    oserr = NetAdapterUpdateLink(adapter, &event->Link);\n", "    oserr = OS_EOK;\n"),
    ("link of a failed drain is not taken", "events.c",
     "    oserr = NetAdapterUpdateLink(adapter, &event->Link);\n",
     "    oserr = event->Status == OS_EOK ? NetAdapterUpdateLink(adapter, &event->Link) : OS_EOK;\n"),
    ("older link undoes a newer one", "session.c",
     "    if (link->sequence < adapter->Link.sequence) {\n        return OS_EOK;\n    }\n", ""),
    ("known link is reported again", "session.c",
     "            return OS_EPROTOCOL;\n        }\n        return OS_EOK;\n    }\n    adapter->Link = *link;",
     "            return OS_EPROTOCOL;\n        }\n    }\n    adapter->Link = *link;"),
    ("fault of a drain end is not taken", "events.c",
     "    if (event->Fault != OS_EOK) {\n", "    if (false) {\n"),
    ("fault is taken twice", "session.c",
     "    if (adapter == NULL || adapter->Fault != OS_EOK) {", "    if (adapter == NULL) {"),
    ("fault is not kept as the last error", "session.c", "    adapter->LastError = fault->status;\n", ""),
    ("fault does not close the session", "session.c",
     "    adapter->LastError = fault->status;\n    NetAdapterClose(adapter);\n", "    adapter->LastError = fault->status;\n"),
    ("fault of a drain end is not checked", "events.c",
     "    if (!OSERR_VALID(event->Fault)) {", "    if (false) {"),
    ("first poll does not follow the open", "session.c",
     "            adapter->Drain.NextIdlePoll = now;\n",
     "            adapter->Drain.NextIdlePoll = __NetAdapterDeadline(now, adapter->Config.IdlePollMilliseconds);\n"),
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
     "        if (pool->FreeCount != pool->Description.slot_count) {\n",
     "        if (pool->FreeCount > pool->Description.slot_count) {\n"),
    ("pools go while the driver may have them", "buffers.c",
     "    if ((*manager)->State != BUFFERS_LOCAL && (*manager)->State != BUFFERS_CLOSED) {\n", "    if (false) {\n"),
    ("offered pools count as unknown to the driver", "buffers.c",
     "    manager->State = BUFFERS_OFFERED;\n", ""),
    ("refused open keeps the pools", "session.c",
     "            status = NetBuffersClosed(adapter->Buffers);\n", "            status = OS_EOK;\n"),
    ("session with other features is kept", "session.c",
     "            if (reply->Value != adapter->Features) {", "            if (false) {"),
    ("slots are posted before the session is open", "session.c",
     "    NetAdapterSetState(adapter, NET_ADAPTER_OPEN);\n", "    NetAdapterSetState(adapter, NET_ADAPTER_PRIME);\n"),
    ("driver is polled without a session", "request-scheduler.c",
     "    // Without a session there is nobody to poll.\n    if (!adapter->Session.id) {\n        return OS_ENOENT;\n    }\n", ""),
    ("poll without a session has a time", "request-scheduler.c",
     "    // Without a session there is nobody to poll.\n    if (!adapter->Session.id) {\n        return NET_ADAPTER_DEADLINE_NONE;\n    }\n", ""),
    ("completion of the other direction ends a packet", "buffers.c",
     "    pool = &manager->Pools[index];\n    if (id->slot_id", "    pool = &manager->Pools[__POOL_COUNT - 1 - index];\n    if (id->slot_id"),
    ("packets of both directions with one ID count as a repeat", "events.c",
     "        if (completion->direction == event->Completions[j].direction &&\n            __PacketIdsEqual(", "        if (__PacketIdsEqual("),
    ("frame is taken after the close was asked for", "tx.c",
     "!adapter->Intent.CloseRequested &&", "true &&"),
    ("idle poll interval of zero is accepted", "session.c",
     " || config->IdlePollMilliseconds == 0", ""),
)

# Mutations that only net_buffers_test finds, as the session core checks the same first.
IN_BUFFERS_TEST = ("pools go while the driver may have them",)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--mutation-check", action="store_true",
                    help="Also check that every mutation of MUTATIONS makes its test fail.")
arguments = parser.parse_args()


def check_mutations(directory, flags):
    """Fail if a mutation leaves its test passing."""
    if missing := set(IN_BUFFERS_TEST) - {mutation[0] for mutation in MUTATIONS}:
        sys.exit(f"no such mutation: {missing}")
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
        test = "net_buffers_test.c" if name in IN_BUFFERS_TEST else "net_adapter_test.c"
        # The copies come first, so the test includes their headers too.
        command = flags[:1] + ["-I" + str(mutated)] + flags[1:]
        command += [str(ROOT / "testing" / test), str(ROOT / "testing/net_shm_mock.c"),
                    str(ROOT / "testing/netadapter/log_capture.c")]
        command += [str(path) for path in sorted(mutated.glob("*.c"))] + ["-o", executable]
        subprocess.run(command, check=True)
        result = subprocess.run([executable], capture_output=True, text=True, timeout=60)
        if result.returncode == 0:
            sys.exit(f"mutation {name!r} was not caught by {test}")
        # The line of the check that failed. It must belong to the rule that the
        # mutation breaks.
        failed = result.stderr.strip().splitlines()
        print(f"mutation rejected: {name} ({Path(failed[-1]).name if failed else 'no check failed'})", flush=True)


with tempfile.TemporaryDirectory(prefix="net-packet-test-") as directory:
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/contracts/netadapter.gr"),
                    "--out", directory, "--lang-c", "--server"], check=True)
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/process.gr"),
                    "--out", directory, "--lang-c"], check=True)
    # testing/netadapter/log comes first, so its os/syslog.h replaces the one
    # of the DDK and the log lines of the session core go to the log capture.
    includes = ["testing/netadapter/log", "testing/include", "testing", "services/netd/adapters/session",
                "librt/libos/include", "librt/libgracht/include", "librt/libddk/system/include"]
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
