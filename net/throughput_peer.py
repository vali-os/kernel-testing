#!/usr/bin/env python3
"""Measure the network throughput of a Vali machine. This is the Linux side.

The other side is the guest program testing/target/netthroughput, which runs on
the Vali machine of a test image. Its header message.h describes the messages.
Start this script on a Linux machine in the same network, at any time:

    python3 testing/net/throughput_peer.py --label before --output before.json

The guest sends a broadcast once a second. This script waits for one, and then
runs its plan with that guest. All directions are named from the guest's side:
  idle      no load, only the probes. This is the round trip to compare with.
  receive   this script sends as fast as it can, or at --rate, and the guest counts.
  send      the guest sends as fast as its socket takes datagrams, and this script
            counts.
  both      both at the same time.
Every direction but idle runs once for each size of --sizes. --repeat runs the
whole plan again.

During every run the script also sends a small probe each 10 ms, which the guest
sends back. The probes use another socket of the guest than the load, so they
show how long netd and the network take and not how long the load waits for the
program.

One THROUGHPUT line is printed for each direction of a run, and one LATENCY line for
each run. The guest logs the same THROUGHPUT line with side=guest:
  sent          datagrams that the sender gave to its socket
  datagrams     datagrams that the receiver counted. bytes, rate (datagrams per
                second) and mbit are about these, and only about their payload.
                What still arrives in the second after the load counts as well,
                until the peer ends the run.
  lost          sent minus datagrams
  gaps          how often datagrams were missing in front of one that arrived
  late          datagrams that arrived after a later one
  peer_dropped  send only: datagrams that Linux dropped because this script did not
                read them in time. They are in lost, but Vali did send them.
The times of a LATENCY line are microseconds.

--output also writes everything to a JSON file. Two of them can be compared:

    python3 testing/net/throughput_peer.py --compare before.json after.json

which prints the median over the repeats for both files.

The script needs Linux 4.18 or newer and no root rights. A firewall must let UDP
ports 47800 and 47801 in.
"""
import argparse
import json
import multiprocessing
import os
from pathlib import Path
import platform
import select
import socket
import statistics
import struct
import sys
import time

CONTROL_PORT = 47800
DATA_PORT = 47801

# The messages of testing/target/netthroughput/message.h.
MAGIC = 0x564E5450
HELLO, RUN, READY, DATA, END, RESULT, PROBE, ECHO = range(1, 9)
RECEIVE = 1
SEND = 2
HEADER = struct.Struct("!IBBHII")
VALUES = struct.Struct("!8I")
SEQUENCE = struct.Struct("!I")
SEQUENCE_OFFSET = 12
MESSAGE_SIZE = HEADER.size + VALUES.size

DIRECTIONS = {"idle": 0, "receive": RECEIVE, "send": SEND, "both": RECEIVE | SEND}
SIZE_MIN = 64
SIZE_MAX = 1472
SECONDS_MAX = 60

# Socket options of Linux that the socket module does not name. With UDP_SEGMENT the
# kernel cuts one send into datagrams of the given size (linux/udp.h).
SOL_UDP = 17
UDP_SEGMENT = 103
# Datagrams per send call. A send call per datagram reaches only about 140000 datagrams
# per second on the development machine, and 8 per call reach about 700000.
SEGMENTS = 8

# The receive buffer to ask for. Linux gives at most net.core.rmem_max.
RECEIVE_BUFFER = 8 * 1024 * 1024
# How long the counting process waits for a datagram before it looks if it must stop,
# in seconds, and how many datagrams it takes before it looks anyway.
IDLE_CHECK = 0.1
BUSY_CHECK = 4096

PROBE_INTERVAL = 0.01
# How long to wait after a run, so datagrams that are still under way arrive.
DRAIN = 1.0
# How often a request is repeated, and how long the guest may take to answer it.
RETRY_INTERVAL = 0.5
ANSWER_LIMIT = 15.0


class PeerError(Exception):
    """The measurement cannot go on. The text says why."""


def message(kind, directions=0, size=0, run=0, sequence=0, values=()):
    """Return the bytes of a control message."""
    return HEADER.pack(MAGIC, kind, directions, size, run, sequence) + \
        VALUES.pack(*values, *[0] * (8 - len(values)))


def parse(data):
    """Return (kind, run, sequence, values) of a control message, or None for anything else."""
    if len(data) != MESSAGE_SIZE:
        return None
    magic, kind, _, _, run, sequence = HEADER.unpack_from(data)
    if magic != MAGIC:
        return None
    return kind, run, sequence, VALUES.unpack_from(data, HEADER.size)


def flood(address, directions, size, run, seconds, rate, pipe):
    """Process: send datagrams to address for some seconds. Sends (datagrams, microseconds) into pipe.

    rate is Mbit/s of payload, or 0 to send as fast as the socket takes them.
    """
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(SOL_UDP, UDP_SEGMENT, size)
    sock.connect(address)
    data = bytearray(size * SEGMENTS)
    for index in range(SEGMENTS):
        HEADER.pack_into(data, index * size, MAGIC, DATA, directions, size, run, 0)
    offsets = [index * size + SEQUENCE_OFFSET for index in range(SEGMENTS)]
    interval = len(data) * 8 / (rate * 1e6) if rate else 0.0
    # Local names are faster than global ones, and this loop is the ceiling of the script.
    pack_into, send, now = SEQUENCE.pack_into, sock.send, time.monotonic
    sequence = 0
    start = current = due = now()
    end = start + seconds
    while current < end:
        for offset in offsets:
            pack_into(data, offset, sequence)
            sequence += 1
        try:
            send(data)
        except ConnectionRefusedError:
            # An ICMP answer to an earlier send. This send did not happen.
            sequence -= SEGMENTS
        due += interval
        current = now()
        while interval and current < due:
            current = now()
    pipe.send((sequence, int((current - start) * 1e6)))


def count(sock, size, run, stop, pipe):
    """Process: count the datagrams of a run until stop is set. Sends (datagrams, gaps, late, bad) into pipe."""
    # The timeout of the kernel costs nothing per call. The one of Python would add a poll.
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, struct.pack("ll", 0, int(IDLE_CHECK * 1e6)))
    data = bytearray(2048)
    unpack_from, receive = HEADER.unpack_from, sock.recv_into
    received = gaps = late = bad = expected = budget = 0
    while True:
        budget += 1
        if budget == BUSY_CHECK:
            budget = 0
            if stop.is_set():
                break
        try:
            length = receive(data)
        except BlockingIOError:
            if stop.is_set():
                break
            continue
        magic, kind, _, _, number, sequence = unpack_from(data)
        if magic != MAGIC or kind != DATA or length < HEADER.size:
            bad += 1
            continue
        if number != run:
            continue
        if length != size:
            bad += 1
            continue
        received += 1
        if sequence == expected:
            expected += 1
        elif sequence > expected:
            gaps += 1
            expected = sequence + 1
        else:
            late += 1
    pipe.send((received, gaps, late, bad))


def socket_drops(port):
    """Return how many datagrams Linux dropped at the sockets on a local UDP port since they were opened."""
    drops = 0
    for line in Path("/proc/net/udp").read_text().splitlines()[1:]:
        fields = line.split()
        if int(fields[1].split(":")[1], 16) == port:
            drops += int(fields[-1])
    return drops


def throughput(direction, size, sent, received, microseconds):
    """Return the numbers of one direction of a run."""
    seconds = microseconds / 1e6
    size_bytes = received * size
    return {"direction": direction, "size": size, "seconds": round(seconds, 3), "sent": sent,
            "datagrams": received, "bytes": size_bytes, "lost": sent - received,
            "rate": int(received / seconds) if seconds else 0,
            "mbit": round(size_bytes * 8 / seconds / 1e6, 2) if seconds else 0.0}


def latency(times, sent):
    """Return the spread of the round trips in microseconds. times are seconds."""
    ordered = sorted(int(value * 1e6) for value in times)

    def at(part):
        return ordered[min(len(ordered) - 1, int(len(ordered) * part))] if ordered else 0

    return {"probes": sent, "lost": sent - len(ordered), "min_us": at(0), "p50_us": at(0.5), "p95_us": at(0.95),
            "p99_us": at(0.99), "max_us": ordered[-1] if ordered else 0}


def line(name, run, numbers):
    """Return a result line. The guest prints the THROUGHPUT line in the same form."""
    fields = []
    for key, value in numbers.items():
        text = f"{value:.3f}" if key == "seconds" else f"{value:.2f}" if key == "mbit" else str(value)
        fields.append(f"{key}={text}")
    return f"{name} side=peer run={run} " + " ".join(fields)


class Peer:
    """The two sockets of this side and the guest it talks to."""

    def __init__(self, bind="0.0.0.0", control_port=CONTROL_PORT, data_port=DATA_PORT):
        self.processes = multiprocessing.get_context("fork")
        self.control = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.control.bind((bind, control_port))
        self.data = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.data.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, RECEIVE_BUFFER)
        self.data.bind((bind, data_port))
        self.data_port = self.data.getsockname()[1]
        self.receive_buffer = self.data.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
        self.guest = None
        self.guest_data = None

    def close(self):
        self.control.close()
        self.data.close()

    def receive(self, timeout):
        """Return (message, address) of the next control message, or None after timeout seconds."""
        deadline = time.monotonic() + timeout
        while True:
            readable, _, _ = select.select([self.control], [], [], max(0.0, deadline - time.monotonic()))
            if not readable:
                return None
            data, address = self.control.recvfrom(2048)
            parsed = parse(data)
            if parsed is not None:
                return parsed, address

    def find_guest(self, timeout, wanted=None):
        """Wait for the hello of a guest, or of the guest with the address wanted. Returns its address."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            answer = self.receive(deadline - time.monotonic())
            if answer is None:
                break
            (kind, _, _, _), address = answer
            if kind == HELLO and wanted in (None, address[0]):
                # The hello comes from another port than the one that takes requests.
                self.guest = (address[0], CONTROL_PORT)
                return self.guest
        raise PeerError(f"no hello from {wanted or 'a guest'} in {timeout:.0f} seconds")

    def request(self, data, kind, run, stops_counting=False):
        """Send a message to the guest until the answer of the given kind arrives. Returns (values, address).

        With stops_counting the message goes to the data port first. There it stands behind the load
        and stops the counting of the guest, so its log and its answer hold the same numbers.
        """
        deadline = time.monotonic() + ANSWER_LIMIT
        while time.monotonic() < deadline:
            if stops_counting:
                self.control.sendto(data, self.guest_data)
            self.control.sendto(data, self.guest)
            retry = time.monotonic() + RETRY_INTERVAL
            while time.monotonic() < retry:
                answer = self.receive(retry - time.monotonic())
                if answer is not None and answer[0][0] == kind and answer[0][1] == run:
                    return answer[0][3], answer[1]
        raise PeerError(f"run {run}: the guest did not answer in {ANSWER_LIMIT:.0f} seconds")

    def probe(self, run, seconds):
        """Send probes for some seconds. Returns the round trips in seconds and the number of probes."""
        pending = {}
        times = []
        sequence = 0
        start = time.monotonic()
        while True:
            now = time.monotonic()
            # The echoes of the last probes get the drain time to arrive.
            if now >= start + seconds + DRAIN:
                return times, sequence
            due = start + sequence * PROBE_INTERVAL
            if now < start + seconds and now >= due:
                pending[sequence] = time.monotonic()
                self.control.sendto(message(PROBE, run=run, sequence=sequence), self.guest)
                sequence += 1
                continue
            wait = min(due, start + seconds + DRAIN) - now if now < start + seconds else \
                start + seconds + DRAIN - now
            answer = self.receive(wait)
            if answer is not None and answer[0][0] == ECHO and answer[0][1] == run:
                sent_at = pending.pop(answer[0][2], None)
                if sent_at is not None:
                    times.append(time.monotonic() - sent_at)

    def measure(self, direction, size, run, seconds, rate):
        """Do one run. Returns its record."""
        directions = DIRECTIONS[direction]
        stop = self.processes.Event()
        counter = sender = None
        drops = socket_drops(self.data_port)
        # The guest starts to send with its answer, so the counting starts first.
        if directions & SEND:
            counted, pipe = self.processes.Pipe(duplex=False)
            counter = self.processes.Process(target=count, args=(self.data, size, run, stop, pipe), daemon=True)
            counter.start()
        try:
            request = message(RUN, directions, size, run, values=(int(seconds * 1000), self.data_port))
            _, self.guest_data = self.request(request, READY, run)
            if directions & RECEIVE:
                flooded, pipe = self.processes.Pipe(duplex=False)
                sender = self.processes.Process(target=flood, daemon=True, args=(
                    self.guest_data, directions, size, run, seconds, rate, pipe))
                sender.start()
            times, probes = self.probe(run, seconds)
            sent, sent_us = self.result_of(sender, flooded) if sender else (0, 0)
            stop.set()
            received, gaps, late, bad = self.result_of(counter, counted) if counter else (0, 0, 0, 0)
        finally:
            for process in (counter, sender):
                if process is not None and process.is_alive():
                    process.kill()
        drops = socket_drops(self.data_port) - drops
        guest, _ = self.request(message(END, directions, size, run, values=(sent, sent_us, received)), RESULT, run,
                                stops_counting=True)
        record = {"run": run, "direction": direction, "throughput": [], "latency": {
            "direction": direction, "size": size, **latency(times, probes)}}
        prefix = "both-" if direction == "both" else ""
        if directions & RECEIVE:
            numbers = throughput(prefix + "receive", size, sent, guest[0], sent_us)
            record["throughput"].append({**numbers, "gaps": guest[1], "late": guest[2], "bad": guest[3]})
        if directions & SEND:
            numbers = throughput(prefix + "send", size, guest[4], received, guest[5])
            record["throughput"].append({**numbers, "gaps": gaps, "late": late, "bad": bad, "peer_dropped": drops,
                                         "guest_failed": guest[6], "guest_so_error": guest[7]})
        return record

    @staticmethod
    def result_of(process, pipe):
        """Return what a process sent into its pipe, and wait for its end."""
        if not pipe.poll(ANSWER_LIMIT):
            raise PeerError(f"process {process.pid} of this script gave no result")
        try:
            result = pipe.recv()
        except EOFError as error:
            raise PeerError(f"process {process.pid} of this script failed, see its error above") from error
        process.join()
        return result


def make_plan(directions, sizes, repeat):
    """Return the runs as (direction, size). idle runs once per repeat, with the smallest size."""
    plan = []
    for direction in directions:
        plan += [(direction, size) for size in (sizes[:1] if direction == "idle" else sizes)]
    return plan * repeat


def run_plan(peer, plan, seconds, rate, report=print):
    """Do every run of the plan and print its lines. Returns the records."""
    records = []
    # A new start of this script must not use the run numbers of the last one, as the
    # guest takes a known number for a repeated request.
    first = int(time.time()) % 1000000 * 1000
    for index, (direction, size) in enumerate(plan):
        record = peer.measure(direction, size, first + index, seconds, rate)
        for numbers in record["throughput"]:
            report(line("THROUGHPUT", record["run"], numbers))
        report(line("LATENCY", record["run"], record["latency"]))
        records.append(record)
    return records


def summarize(records):
    """Return {(direction, size): {name: median}} over the repeats."""
    groups = {}
    for record in records:
        for numbers in record["throughput"]:
            values = groups.setdefault((numbers["direction"], numbers["size"]), {"rate": [], "mbit": [], "lost%": []})
            values["rate"].append(numbers["rate"])
            values["mbit"].append(numbers["mbit"])
            values["lost%"].append(100.0 * numbers["lost"] / numbers["sent"] if numbers["sent"] else 0.0)
        numbers = record["latency"]
        values = groups.setdefault(("probe-" + numbers["direction"], numbers["size"]),
                                   {"p50_us": [], "p99_us": [], "lost%": []})
        values["p50_us"].append(numbers["p50_us"])
        values["p99_us"].append(numbers["p99_us"])
        values["lost%"].append(100.0 * numbers["lost"] / numbers["probes"] if numbers["probes"] else 0.0)
    return {key: {name: statistics.median(numbers) for name, numbers in values.items()}
            for key, values in groups.items()}


def compare(before, after):
    """Return the lines that compare two output files."""
    lines = [f"before: {before['label'] or 'no label'}, after: {after['label'] or 'no label'}, medians",
             f"{'direction':<20}{'size':>5}  {'value':<7}{'before':>12}{'after':>12}{'change':>9}"]
    for name in ("seconds", "rate"):
        if before[name] != after[name]:
            lines.insert(1, f"WARNING: {name} differs: {before[name]} and {after[name]}")
    old, new = summarize(before["runs"]), summarize(after["runs"])
    for key in old:
        if key not in new:
            lines.append(f"{key[0]:<20}{key[1]:>5}  only in before")
            continue
        for name, value in old[key].items():
            other = new[key][name]
            change = f"{100.0 * (other - value) / value:+.1f}%" if value and name != "lost%" else ""
            lines.append(f"{key[0]:<20}{key[1]:>5}  {name:<7}{value:>12.1f}{other:>12.1f}{change:>9}".rstrip())
    lines += [f"{key[0]:<20}{key[1]:>5}  only in after" for key in new if key not in old]
    return lines


def parse_arguments(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--compare", nargs=2, type=Path, metavar=("BEFORE", "AFTER"),
                        help="Compare two files of --output and measure nothing")
    parser.add_argument("--output", type=Path, help="JSON file for the results. Must not exist yet")
    parser.add_argument("--label", default="", help="Text that names this measurement, for example the tree and board")
    parser.add_argument("--guest", help="IP address of the guest, when more than one is on the network")
    parser.add_argument("--seconds", type=float, default=10.0, help="Length of each run. Default 10")
    parser.add_argument("--sizes", default="64,512,1472", help="Payload bytes. Default 64,512,1472")
    parser.add_argument("--directions", default="idle,receive,send,both", help="Default idle,receive,send,both")
    parser.add_argument("--rate", type=float, default=0.0,
                        help="Payload Mbit/s that this script sends. Default 0, as fast as it can")
    parser.add_argument("--repeat", type=int, default=1, help="How often to run the plan. Default 1")
    parser.add_argument("--wait", type=float, default=300.0, help="Seconds to wait for the guest. Default 300")
    args = parser.parse_args(arguments)
    try:
        args.sizes = sorted({int(size) for size in args.sizes.split(",")})
    except ValueError:
        parser.error("--sizes takes numbers with commas between them")
    args.directions = args.directions.split(",")
    if not all(SIZE_MIN <= size <= SIZE_MAX for size in args.sizes):
        parser.error(f"--sizes must be between {SIZE_MIN} and {SIZE_MAX}")
    if not all(direction in DIRECTIONS for direction in args.directions):
        parser.error("--directions takes " + ", ".join(DIRECTIONS))
    if not 1 <= args.seconds <= SECONDS_MAX or args.repeat < 1 or args.rate < 0:
        parser.error(f"--seconds must be 1 to {SECONDS_MAX}, --repeat at least 1, --rate not negative")
    if args.output is not None and args.output.exists():
        parser.error(f"{args.output} exists already")
    return args


def main():
    args = parse_arguments()
    if args.compare:
        print("\n".join(compare(*[json.loads(path.read_text()) for path in args.compare])))
        return 0

    peer = Peer()
    print(f"throughput_peer: receive buffer {peer.receive_buffer} bytes, waiting for the guest", flush=True)
    try:
        address = peer.find_guest(args.wait, args.guest)
        plan = make_plan(args.directions, args.sizes, args.repeat)
        print(f"throughput_peer: guest {address[0]}, {len(plan)} runs of {args.seconds:g} seconds", flush=True)
        records = run_plan(peer, plan, args.seconds, args.rate, lambda text: print(text, flush=True))
    except PeerError as error:
        print(f"throughput_peer: FAILED {error}", file=sys.stderr)
        return 1
    finally:
        peer.close()
    if args.output is not None:
        args.output.write_text(json.dumps({
            "label": args.label, "guest": address[0], "seconds": args.seconds, "rate": args.rate,
            "receive_buffer": peer.receive_buffer, "host": platform.platform(), "cpus": os.cpu_count(),
            "runs": records}, indent=2) + "\n")
    print("throughput_peer: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
