"""Check the --hold-arp option of udp_boot.py without QEMU.

hold_arp sends datagrams while the guest does not know the link address of the
host, and holds back the answer to its ARP request. This script runs it against
a stand-in for the guest: one that keeps its echoes until the answer must pass,
and one that does a single thing wrong must fail with a message that names it.
It also checks that the link sends no ARP answer while it holds them back. Run
from anywhere.
"""
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ping_boot  # noqa: E402  The frame helpers.
import udp_boot  # noqa: E402  The function under test.

FAILURES = []


def check(condition, message):
    if not condition:
        FAILURES.append(message)


class FakeGuest:
    """The link and the guest in one object. fault names the one thing the guest does wrong."""

    def __init__(self, fault=None):
        self.fault = fault
        self.frames = []
        self.waiting = []
        self.answers = 0
        self.holding = True

    def send(self, frame):
        if struct.unpack("!H", frame[12:14])[0] == ping_boot.ETHERTYPE_ARP:
            self.answered(frame)
            return
        self.waiting.append(self.echo(frame))
        if len(self.waiting) == 1 and self.fault != "silent":
            self.frames.append({"kind": "arp", "operation": 1, "target_ip": frame[26:30]})
        if self.fault == "early":
            self.frames.append(self.waiting[-1])

    def echo(self, frame):
        """Return the echo of a datagram, parsed as udp_boot.py parses it."""
        source, destination, length = struct.unpack("!HHH", frame[34:40])
        return {"kind": "udp", "destination": frame[6:12], "source_ip": ping_boot.GUEST_IP,
                "destination_ip": frame[26:30], "header_ok": True, "length_ok": True,
                "checksum_ok": self.fault != "bad sum", "source_port": destination, "destination_port": source,
                "payload": frame[42:34 + length]}

    def answered(self, frame):
        check(frame[0:6] == ping_boot.GUEST_MAC and udp_boot.is_arp_answer(frame), "an ARP answer to the guest")
        check(not self.holding, "the link answers ARP again when the held answer leaves")
        self.answers += 1
        if self.fault == "reversed":
            self.waiting.reverse()
        if self.fault == "oldest lost":
            self.waiting.pop(0)
        if self.fault == "last lost":
            self.waiting.pop()
        if self.fault == "zero link":
            self.waiting[0]["destination"] = b"\x00" * 6
        self.frames += self.waiting

    def wait_for(self, predicate, timeout):
        while self.frames:
            frame = self.frames.pop(0)
            if predicate(frame):
                return frame
        return None


def test_hold_arp():
    """hold_arp accepts a guest that waits, and names each thing that goes wrong."""
    expected = {None: "", "silent": "never asked", "early": "before the ARP answer", "reversed": "payload",
                "oldest lost": "payload", "last lost": "is missing", "zero link": "wrong link address",
                "bad sum": "UDP checksum"}
    for fault, message in expected.items():
        guest = FakeGuest(fault)
        outcome = udp_boot.hold_arp(guest)
        check(guest.answers == (0 if fault in ("silent", "early") else 1), f"{fault}: answers of the host")
        if message:
            check(any(message in wrong for wrong in outcome["wrong"]), f"{fault}: reported as {outcome['wrong']}")
        else:
            check(outcome["wrong"] == [] and outcome["echoes"] == udp_boot.HOLD_DATAGRAMS, f"a good guest: {outcome}")


def test_holding_link():
    """The link drops only ARP answers, and only while holding is set."""

    class Recorder:
        def __init__(self):
            self.sent = []

        def sendto(self, frame, address):
            self.sent.append(frame)

    link = udp_boot.Link()
    link.socket.close()
    link.socket = Recorder()
    known = ping_boot.KNOWN_MAC, ping_boot.KNOWN_IP
    guest = ping_boot.GUEST_MAC, ping_boot.GUEST_IP
    answer = ping_boot.arp_frame(ping_boot.GUEST_MAC, 2, *known, *guest)
    request = ping_boot.arp_frame(ping_boot.BROADCAST, 1, *known, b"\x00" * 6, ping_boot.GUEST_IP)
    echo = ping_boot.echo_frame(*known, 1, 2, b"data")
    link.send(answer)
    check(link.socket.sent == [answer], "a link that does not hold sends an ARP answer")
    link.holding = True
    link.socket.sent = []
    for frame in (answer, request, echo):
        link.send(frame)
    check(link.socket.sent == [request, echo], "a link that holds drops the ARP answer alone")


def main():
    test_hold_arp()
    test_holding_link()
    if FAILURES:
        for failure in FAILURES:
            print(f"udp_boot_test: {failure}", file=sys.stderr)
        print("udp_boot_test: FAILED", file=sys.stderr)
        return 1
    print("udp_boot_test: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
