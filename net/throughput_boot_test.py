"""Check the log parsing and the QEMU command of throughput_boot.py without QEMU.

throughput_boot.py compares the lines of the guest in the serial log with the numbers
of the peer. This script gives it a log built by hand: the log of a good run must
pass, and a log with one thing wrong must fail. Run from anywhere.
"""
import copy
from pathlib import Path
import sys
import types

sys.path.insert(0, str(Path(__file__).resolve().parent))
import throughput_boot as runner  # noqa: E402  The functions under test.

FAILURES = []

RECORDS = [
    {"run": 7000, "direction": "idle", "throughput": [], "latency": {"probes": 300, "lost": 299}},
    {"run": 7001, "direction": "both", "latency": {"probes": 300, "lost": 0}, "throughput": [
        {"direction": "both-receive", "size": 64, "sent": 20, "datagrams": 15, "bytes": 960, "lost": 5, "rate": 5,
         "gaps": 2, "late": 0, "bad": 0},
        {"direction": "both-send", "size": 64, "sent": 30, "datagrams": 30, "bytes": 1920, "lost": 0, "rate": 10,
         "gaps": 0, "late": 0, "bad": 0}]}]
RECEIVED = ("000009000 [trace-1-80] netthroughput: THROUGHPUT side=guest run=7001 direction=both-receive size=64 "
            "seconds=3.000 sent=20 datagrams=15 bytes=960 lost=5 rate=5 mbit=0.00 gaps=2 late=0 bad=0")
SENT = ("000009001 [trace-1-80] netthroughput: THROUGHPUT side=guest run=7001 direction=both-send size=64 "
        "seconds=3.000 sent=30 datagrams=30 bytes=1920 lost=0 rate=10 mbit=0.00 failed=0 so_error=0")


def expect(condition, message):
    if not condition:
        FAILURES.append(message)


def judge(*lines, records=None):
    return runner.judge(records or RECORDS, "\r\n".join(lines) + "\r\n")


def test_judge():
    expect(judge(RECEIVED, SENT) == [], "a good log passes")
    expect(len(judge(RECEIVED)) == 1, "a missing line fails")
    expect(len(judge(RECEIVED.replace("datagrams=15", "datagrams=16"), SENT)) == 1, "another count fails")
    expect(len(judge(RECEIVED.replace("gaps=2", "gaps=3"), SENT)) == 1, "another number of gaps fails")
    expect(len(judge(RECEIVED.replace("run=7001", "run=6001"), SENT)) == 1, "a line of another run does not count")
    expect(len(judge(RECEIVED, SENT, "netthroughput: FAIL starting the send job: errno 12")) == 1, "a FAIL line fails")
    expect(len(judge(RECEIVED, SENT, "netd.dll: Crashed in module netd.dll")) == 1, "a crash fails")


def test_judge_records():
    records = copy.deepcopy(RECORDS)
    records[0]["latency"]["lost"] = 300
    expect(len(judge(RECEIVED, SENT, records=records)) == 1, "a run without an echo fails")
    records = copy.deepcopy(RECORDS)
    records[1]["throughput"][0].update({"datagrams": 0, "bytes": 0, "lost": 20, "rate": 0, "gaps": 0})
    empty = RECEIVED.replace("datagrams=15 bytes=960 lost=5 rate=5", "datagrams=0 bytes=0 lost=20 rate=0")
    expect(judge(empty.replace("gaps=2", "gaps=0"), SENT, records=records) ==
           ["run 7001 (both-receive, 64 bytes): no datagram arrived"], "a direction without a datagram fails")


def test_command():
    here = Path(__file__)
    args = types.SimpleNamespace(arch="arm64", nic="e1000e", qemu=here, firmware=here, disk=here)
    command = runner.qemu_command(args, here.parent)
    expect(command.count("-netdev") == 1 and "user,id=net0,hostfwd=udp:127.0.0.1:47810-:47800" in command,
           "the user network is the only one, with the control port")
    expect(any(word.startswith("e1000e,netdev=net0") for word in command), "the card sits on it")


def main():
    for test in (test_judge, test_judge_records, test_command):
        test()
    if FAILURES:
        print("\n".join(f"FAILED: {message}" for message in FAILURES), file=sys.stderr)
        return 1
    print("throughput_boot_test: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
