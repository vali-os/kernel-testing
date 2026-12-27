"""Check throughput_peer.py against a small stand-in for the guest on the loopback interface.

The stand-in answers the messages like the guest program does
(testing/target/netthroughput). It counts what it receives, and it sends a fixed list
of datagrams with known gaps, so every number of the peer can be checked. The
script also checks that the messages and the result line of the guest's sources are
the ones that the peer uses. Run from anywhere. It needs Linux.

--mutation-check also runs the test with each mutation of MUTATIONS in a private
copy of throughput_peer.py, and fails if the test still passes.
"""
import argparse
import importlib.util
from pathlib import Path
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
PEER = ROOT / "testing/net/throughput_peer.py"
GUEST = ROOT / "testing/target/netthroughput"
FAILURES = []

# Each mutation breaks one rule: its name, the text to replace, which must appear
# exactly once, and the new text.
MUTATIONS = (
    ("a gap is not counted", "            gaps += 1\n", "            pass\n"),
    ("the sequence after a gap is wrong", "expected = sequence + 1", "expected += 1"),
    ("a late datagram is a gap", "        else:\n            late += 1", "        else:\n            gaps += 1"),
    ("a datagram of another run counts", "        if number != run:\n            continue\n", ""),
    ("a datagram of a wrong size counts", "        if length != size:\n            bad += 1\n            continue\n", ""),
    ("a datagram of another program counts", "if magic != MAGIC or kind != DATA or length < HEADER.size:", "if False:"),
    ("lost ignores what was sent", '"lost": sent - received,', '"lost": 0,'),
    ("bytes include the headers", "size_bytes = received * size", "size_bytes = received * (size + 28)"),
    ("the rate is about what was sent", "int(received / seconds)", "int(sent / seconds)"),
    ("mbit counts bytes", "size_bytes * 8 / seconds", "size_bytes / seconds"),
    ("the sequence numbers stand still", "            pack_into(data, offset, sequence)\n", ""),
    ("only the first datagram of a send has its number", "    offsets = [index * size + SEQUENCE_OFFSET for index in range(SEGMENTS)]",
     "    offsets = [SEQUENCE_OFFSET] * SEGMENTS"),
    ("the rate is ignored", "        while interval and current < due:", "        while False:"),
    ("a request is sent once", "            self.control.sendto(data, self.guest)\n            retry =",
     "            if deadline - time.monotonic() > ANSWER_LIMIT - 0.1:\n                self.control.sendto(data, self.guest)\n            retry ="),
    ("the counting is not stopped", "stops_counting=True)", "stops_counting=False)"),
    ("the counting is stopped once", "                self.control.sendto(data, self.guest_data)\n",
     "                self.control.sendto(data, self.guest_data)\n                stops_counting = False\n"),
    ("an answer of another run is taken", "answer[0][0] == kind and answer[0][1] == run", "answer[0][0] == kind"),
    ("any guest is taken", "kind == HELLO and wanted in (None, address[0])", "kind == HELLO"),
    ("any message is a hello", "if kind == HELLO and", "if"),
    ("requests go to the port of the hello", "self.guest = (address[0], CONTROL_PORT)", "self.guest = address"),
    ("the load goes to the control port", "self.guest_data, directions, size", "self.guest, directions, size"),
    ("the end does not say what was sent", "values=(sent, sent_us, received)", "values=(0, sent_us, received)"),
    ("the end does not say what was received", "values=(sent, sent_us, received)", "values=(sent, sent_us, 0)"),
    ("dropped datagrams are not seen", "drops += int(fields[-1])", "pass"),
    ("the drops of every port count", "if int(fields[1].split(\":\")[1], 16) == port:", "if True:"),
    ("a lost probe is not counted", '"lost": sent - len(ordered)', '"lost": 0'),
    ("the round trips are not sorted", "ordered = sorted(int(value * 1e6) for value in times)",
     "ordered = [int(value * 1e6) for value in times]"),
    ("a run number is used again", "first + index", "first"),
    ("compare shows the last repeat", "statistics.median(numbers)", "numbers[-1]"),
    ("compare hides different run lengths", "if before[name] != after[name]:", "if False:"),
    ("compare drops a missing run", '            lines.append(f"{key[0]:<20}{key[1]:>5}  only in before")\n', ""),
)

SIZE = 200
# What the stand-in sends in a run, as (sequence, kind of datagram). 10 numbers in 2
# places are missing, 1 comes late, and 4 datagrams do not count.
SEND_LIST = ([(n, "data") for n in range(0, 100)] + [(n, "data") for n in range(104, 200)] + [(50, "data")]
             + [(0, "other run"), (0, "wrong size"), (0, "wrong magic"), (0, "wrong kind")]
             + [(n, "data") for n in range(206, 300)])
SEND_COUNT = 301
SEND_COUNTED = 100 + 96 + 1 + 94
SEND_MICROSECONDS = 500000


def check(condition, text):
    if not condition:
        FAILURES.append(text)


def load(path):
    specification = importlib.util.spec_from_file_location("throughput_peer", path)
    module = importlib.util.module_from_spec(specification)
    specification.loader.exec_module(module)
    # The test must not take longer than it has to.
    module.DRAIN = 0.3
    module.RETRY_INTERVAL = 0.2
    module.ANSWER_LIMIT = 3.0
    return module


class Guest(threading.Thread):
    """The stand-in. It ignores the first request of each kind in every run, so the peer must ask again."""

    def __init__(self, peer, address="127.0.0.1"):
        super().__init__(daemon=True)
        self.peer = peer
        self.control = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.control.bind((address, 0))
        self.data = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.data.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        self.data.bind((address, 0))
        self.stopping = threading.Event()
        self.seen = {}
        self.ends = []
        # How often the end of each run came to the data port. The stand-in loses the
        # first one, and counts until the second.
        self.stops = {}
        self.sequences = []
        self.sizes = set()
        # Set by a test: answer no probe with an odd number, and answer nothing at all.
        self.loses_probes = False
        self.silent = False

    def reply(self, kind, run, sequence=0, values=(), sock=None):
        data = struct.pack("!IBBHII8I", 0x564E5450, kind, 0, 0, run, sequence, *values, *[0] * (8 - len(values)))
        (sock or self.control).sendto(data, self.peer.control.getsockname())

    def hello(self):
        self.reply(1, 0)

    def send_load(self, run, size):
        for sequence, kind in SEND_LIST:
            header = struct.pack("!IBBHII", 0 if kind == "wrong magic" else 0x564E5450, 1 if kind == "wrong kind" else 4,
                                 2, size, run + 7 if kind == "other run" else run, sequence)
            length = size - 1 if kind == "wrong size" else size
            self.data.sendto(header.ljust(length, b"\0"), self.peer.data.getsockname())

    def handle(self, data):
        _, kind, directions, size, run, sequence = struct.unpack_from("!IBBHII", data)
        values = struct.unpack_from("!8I", data, 16)
        self.seen[kind, run] = self.seen.get((kind, run), 0) + 1
        if kind == 7:
            if not self.loses_probes or sequence % 2 == 0:
                self.reply(8, run, sequence)
        elif self.silent or self.seen[kind, run] == 1 or (kind == 5 and self.stops.get(run, 0) < 2):
            return
        elif kind == 2:
            self.sequences = []
            self.sizes = set()
            # An answer of another run, which the peer must not take.
            self.reply(3, run + 1)
            self.reply(3, run, sock=self.data)
            if directions & 2:
                self.send_load(run, size)
        elif kind == 5:
            self.ends.append(values[:3])
            sent = (SEND_COUNT, SEND_MICROSECONDS) if directions & 2 else (0, 0)
            self.reply(6, run, values=(len(self.sequences), 1, 2, 3, *sent, 4, 5))

    def run(self):
        while not self.stopping.is_set():
            for sock in select.select([self.control, self.data], [], [], 0.05)[0]:
                data = sock.recv(2048)
                if sock is self.control:
                    self.handle(data)
                elif data[4] == 5:
                    run = struct.unpack_from("!I", data, 8)[0]
                    self.stops[run] = self.stops.get(run, 0) + 1
                elif data[4] == 4:
                    self.sequences.append(struct.unpack_from("!I", data, 12)[0])
                    self.sizes.add(len(data))

    def stop(self):
        self.stopping.set()
        self.join()
        self.control.close()
        self.data.close()


def with_guest(module, test):
    peer = module.Peer("127.0.0.1", 0, 0)
    guest = Guest(peer)
    guest.start()
    try:
        guest.hello()
        peer.find_guest(2.0)
        # The stand-in uses any free port instead of the fixed one.
        peer.guest = guest.control.getsockname()
        test(module, peer, guest)
    finally:
        guest.stop()
        peer.close()


def receive_test(module, peer, guest):
    """The peer sends at a set rate. Everything arrives, numbered from 0."""
    record = peer.measure("receive", SIZE, 40, 1.0, 4.0)
    numbers = record["throughput"][0]
    count = len(guest.sequences)
    check(len(record["throughput"]) == 1 and numbers["direction"] == "receive", "receive: one line")
    check(guest.sequences == list(range(count)) and guest.sizes == {SIZE}, "receive: numbers and sizes on the link")
    check(numbers["sent"] == count and numbers["datagrams"] == count and numbers["lost"] == 0, "receive: the counts")
    # 4 Mbit/s of 200 bytes are 2500 datagrams per second. A busy host can be slower.
    check(1500 <= count <= 2600, f"receive: {count} datagrams at 4 Mbit/s")
    check((numbers["gaps"], numbers["late"], numbers["bad"]) == (1, 2, 3), "receive: the counters of the guest")
    check(len(guest.ends) == 1 and guest.ends[0][0] == count, "receive: the guest learns what was sent")
    # The stand-in reads its control port first, so the end can need a third try.
    check(guest.seen[2, 40] == 2 and guest.seen[5, 40] in (2, 3), "receive: each request is repeated until its answer")
    check(guest.stops[40] == guest.seen[5, 40], "receive: every end also goes to the data port")


def send_test(module, peer, guest):
    """The stand-in sends its list. The counts of the peer are known."""
    numbers = peer.measure("send", SIZE, 50, 1.0, 0.0)["throughput"][0]
    check(numbers["direction"] == "send" and numbers["sent"] == SEND_COUNT, "send: what the guest sent")
    check(numbers["datagrams"] == SEND_COUNTED, f"send: {numbers['datagrams']} datagrams instead of {SEND_COUNTED}")
    check(numbers["lost"] == SEND_COUNT - SEND_COUNTED, "send: the loss")
    check((numbers["gaps"], numbers["late"], numbers["bad"]) == (2, 1, 3),
          f"send: gaps, late and bad are {numbers['gaps']}, {numbers['late']}, {numbers['bad']}")
    check(numbers["bytes"] == SEND_COUNTED * SIZE and numbers["rate"] == SEND_COUNTED * 2, "send: bytes and rate")
    check(numbers["mbit"] == round(SEND_COUNTED * SIZE * 16 / 1e6, 2), "send: Mbit/s")
    check((numbers["guest_failed"], numbers["guest_so_error"], numbers["peer_dropped"]) == (4, 5, 0), "send: errors")
    check(guest.ends == [(0, 0, SEND_COUNTED)], "send: the guest learns what arrived")


def plan_test(module, peer, guest):
    """A plan with both directions and with lost probes. Each run has its own number."""
    guest.loses_probes = True
    lines = []
    records = module.run_plan(peer, module.make_plan(["idle", "both"], [SIZE], 1), 1.0, 2.0, lines.append)
    check([record["direction"] for record in records] == ["idle", "both"], "plan: the runs")
    check(records[0]["run"] != records[1]["run"], "plan: the run numbers differ")
    check([numbers["direction"] for numbers in records[1]["throughput"]] == ["both-receive", "both-send"],
          "plan: two lines for both")
    for record in records:
        probes = record["latency"]
        check(probes["probes"] > 50 and 0 <= probes["lost"] - probes["probes"] // 2 <= 5, "plan: every second probe is lost")
        check(0 < probes["min_us"] <= probes["p50_us"] <= probes["p99_us"] <= probes["max_us"], "plan: the round trips")
    check([text.split()[0] for text in lines] == ["LATENCY", "THROUGHPUT", "THROUGHPUT", "LATENCY"], "plan: the lines")


def silent_test(module, peer, guest):
    guest.silent = True
    try:
        peer.measure("idle", SIZE, 60, 1.0, 0.0)
        check(False, "a guest that does not answer ends the measurement")
    except module.PeerError:
        pass


def test_find_guest(module):
    peer = module.Peer("127.0.0.1", 0, 0)
    one, two = Guest(peer), Guest(peer, "127.0.0.2")
    try:
        one.control.sendto(b"not a message", peer.control.getsockname())
        one.reply(8, 1)
        two.hello()
        check(peer.find_guest(1.0) == ("127.0.0.2", module.CONTROL_PORT), "only a hello is taken")
        two.hello()
        one.hello()
        check(peer.find_guest(1.0, "127.0.0.1")[0] == "127.0.0.1", "the guest of --guest is taken")
        two.hello()
        try:
            peer.find_guest(0.3, "127.0.0.1")
            check(False, "another guest is not taken")
        except module.PeerError:
            pass
    finally:
        for guest in (one, two):
            guest.control.close()
            guest.data.close()
        peer.close()


def test_drops(module):
    """A socket that nobody reads drops, and Linux says how much."""
    full, other = [socket.socket(socket.AF_INET, socket.SOCK_DGRAM) for _ in range(2)]
    with full, other:
        full.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        full.bind(("127.0.0.1", 0))
        other.bind(("127.0.0.1", 0))
        for _ in range(100):
            other.sendto(bytes(1000), full.getsockname())
        full.setblocking(False)
        kept = 0
        while select.select([full], [], [], 0)[0]:
            full.recv(2048)
            kept += 1
        check(kept < 100 and module.socket_drops(full.getsockname()[1]) == 100 - kept, "the drops of the full socket")
        check(module.socket_drops(other.getsockname()[1]) == 0, "the other socket has no drops")


def test_latency(module):
    numbers = module.latency([value / 1000 for value in range(100, 0, -1)], 110)
    check(numbers == {"probes": 110, "lost": 10, "min_us": 1000, "p50_us": 51000, "p95_us": 96000, "p99_us": 100000,
                      "max_us": 100000}, f"the spread of known round trips: {numbers}")
    check(module.latency([], 5)["lost"] == 5, "no echo at all")


def record(rate, size=64):
    return {"direction": "receive", "latency": {"direction": "receive", "size": size, "probes": 10, "lost": 1,
                                                "p50_us": 100, "p99_us": 200},
            "throughput": [{"direction": "receive", "size": size, "sent": 1000, "lost": 100, "rate": rate, "mbit": 1.0}]}


def test_compare(module):
    before = {"label": "old", "seconds": 10, "rate": 0, "runs": [record(100), record(300), record(200), record(5, 512)]}
    after = {"label": "new", "seconds": 5, "rate": 0, "runs": [record(250), record(250), record(100)]}
    lines = module.compare(before, after)
    check(any(re.fullmatch(r"receive +64 +rate +200\.0 +250\.0 +\+25\.0%", text) for text in lines), "the medians")
    check(any(re.fullmatch(r"receive +64 +lost% +10\.0 +10\.0", text) for text in lines), "the loss in percent")
    check(any(text.startswith("WARNING: seconds differs") for text in lines), "different run lengths are named")
    check(any(re.fullmatch(r"receive +512 +only in before", text) for text in lines), "a run that is only in one file")


def test_guest_sources(module):
    """message.h and the result line of netthroughput.c agree with the peer."""
    header = (GUEST / "message.h").read_text()
    for name in ("HELLO", "RUN", "READY", "DATA", "END", "RESULT", "PROBE", "ECHO"):
        check(int(re.search(rf"MESSAGE_{name} = (\d+)", header)[1]) == getattr(module, name), f"message.h: {name}")
    for name in ("CONTROL_PORT", "DATA_PORT"):
        check(int(re.search(rf"THROUGHPUT_{name} +(\d+)U", header)[1]) == getattr(module, name), f"message.h: {name}")
    check(f"#define __MAGIC 0x{module.MAGIC:X}U" in (GUEST / "message.c").read_text(), "message.c: the magic number")

    source = (GUEST / "netthroughput.c").read_text()
    text = "".join(re.findall(r'"([^"]*)"', re.search(r"NOTICE\((\"netthroughput: THROUGHPUT.*?)g_run", source, re.S)[1]))
    guest = re.findall(r"(\w+)=", text)
    line = module.line("THROUGHPUT", 3, module.throughput("send", 512, 2000, 1000, 2000000))
    check(re.findall(r"(\w+)=", line) == guest, "both sides print the same fields")
    check(line == "THROUGHPUT side=peer run=3 direction=send size=512 seconds=2.000 sent=2000 datagrams=1000 "
          "bytes=512000 lost=1000 rate=500 mbit=2.05", f"the result line: {line}")


def run_tests(path):
    module = load(path)
    for test in (test_find_guest, test_drops, test_latency, test_compare, test_guest_sources):
        test(module)
    for test in (receive_test, send_test, plan_test, silent_test):
        try:
            with_guest(module, test)
        except (module.PeerError, OSError) as error:
            check(False, f"{test.__name__}: {error}")
    if FAILURES:
        print("\n".join(f"FAILED: {text}" for text in FAILURES), file=sys.stderr)
        return 1
    print("throughput_peer_test: ok")
    return 0


def check_mutations():
    """Return 1 if a mutation leaves the test passing."""
    text = PEER.read_text()
    missed = []
    with tempfile.TemporaryDirectory(prefix="throughput-peer-test-") as name:
        copy = Path(name) / PEER.name
        for title, before, after in MUTATIONS:
            if text.count(before) != 1:
                sys.exit(f"mutation {title!r}: the text to replace appears {text.count(before)} times")
            copy.write_text(text.replace(before, after))
            result = subprocess.run([sys.executable, __file__, "--peer", str(copy)], capture_output=True, text=True,
                                    timeout=120)
            # A failed check must be the reason. A script that does not load proves nothing.
            if result.returncode == 1 and "FAILED: " in result.stderr:
                print(f"mutation rejected: {title}", flush=True)
            else:
                print(f"mutation NOT caught: {title}\n{result.stderr}", file=sys.stderr, flush=True)
                missed.append(title)
    return 1 if missed else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mutation-check", action="store_true",
                        help="Also check that every mutation of MUTATIONS makes the test fail")
    parser.add_argument("--peer", type=Path, default=PEER, help=argparse.SUPPRESS)
    args = parser.parse_args()
    status = run_tests(args.peer)
    if status == 0 and args.mutation_check:
        status = check_mutations()
    return status


if __name__ == "__main__":
    sys.exit(main())
