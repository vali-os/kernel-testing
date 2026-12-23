"""Boot Vali in QEMU and test its UDP sockets over a virtual Ethernet link.

The guest needs netd built with VALI_NET_TESTS, which adds the udptest
service (testing/net/udp_guest.c). The link is the one of ping_boot.py: QEMU
carries the frames of the guest's network device (--nic) over UDP on the
loopback interface, and this script is the host 10.0.2.2 on it. The script
first answers the DHCP client of netd (dhcp_server.py), which gives the guest
10.0.2.15/24. It needs no root rights and no host network setup.

The script checks:
  1. The guest echoes datagrams to its port 7 back to the host. The guest
     checks the source address and port that recvfrom gives, and answers with
     sendto. The script checks each echo: the bytes, both ports, both
     addresses and the UDP checksum. Sizes run from 0 bytes to the most the
     MTU of 1500 allows.
  2. A burst of datagrams, sent in windows, all come back in order. Together
     they hold more bytes than the receive and send pipes of the socket, so
     both pipes wrap around.
  3. A datagram to a port that no socket has still gets ICMP port unreachable.
  4. A connected socket of the guest sends with send, without an address, to
     10.0.2.2 port 9000, from the port that its getsockname reports.
  5. The guest sends to 255.255.255.255 and to the subnet broadcast
     10.0.2.255, port 9001. Without SO_BROADCAST it gets EACCES in SO_ERROR
     and nothing reaches the link. With it both datagrams arrive here, sent to
     the Ethernet broadcast address.
  6. The guest checks getsockname and getpeername itself, and reports
     "NETTEST UDP ALL PASS" on the serial console.

With --hold-arp the script first sends datagrams while the guest does not know
the link address of 10.0.2.2, and holds back the answer to its ARP request. No
echo may leave before the answer, and all of them must leave in order after it.
"""
import argparse
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ping_boot  # noqa: E402  The frame helpers and the QEMU setup of the ping test.
import dhcp_server  # noqa: E402  The DHCP server, which gives the guest its address.

ECHO_PORT = 7
HOST_PORT = 50007
CONNECTED_PORT = 9000
DONE = b"NETTEST-UDP-DONE"
CONNECTED = b"NETTEST-UDP-CONNECTED "
BROADCAST_PORT = 9001
BROADCAST = b"NETTEST-UDP-BROADCAST"
REFUSED = b"NETTEST-UDP-REFUSED"
SUBNET_BROADCAST_IP = bytes([10, 0, 2, 255])
ECHO_SIZES = [0, 1, 64, 512, 1472]
# The pipes of a socket hold 64 KiB. 12 windows of 8 datagrams of 1200 bytes
# are 112 KiB. A window is sent at once, and the next one after its echoes.
BURST_WINDOWS = 12
BURST_WINDOW = 8
BURST_SIZE = 1200
# How long the guest may take to bind its echo socket after the first ARP
# reply, and how long one answer may take.
READY_TIMEOUT = 120.0
ANSWER_TIMEOUT = 5.0
SERIAL_TIMEOUT = 15.0
# The guest waits up to a second for the refusal of each of the two
# broadcasts it may not send, before it sends them with SO_BROADCAST.
BROADCAST_TIMEOUT = 10.0
# netd keeps this many datagrams for a host whose link address it asks for
# (NET_NEIGHBOR_MAX_WAITING). The answer is held back for less than the second
# after which netd asks again.
HOLD_DATAGRAMS = 4
HOLD_SECONDS = 0.5


def parse_udp(frame):
    """Describe a UDP datagram from the guest as a dictionary, or None."""
    if len(frame) < 42 or frame[6:12] != ping_boot.GUEST_MAC:
        return None
    if struct.unpack("!H", frame[12:14])[0] != ping_boot.ETHERTYPE_IPV4:
        return None
    header = frame[14:34]
    total = struct.unpack("!H", header[2:4])[0]
    if header[0] != 0x45 or header[9] != ping_boot.IP_PROTOCOL_UDP or total < 28 or 14 + total > len(frame):
        return None
    segment = frame[34:14 + total]
    source_port, destination_port, length, value = struct.unpack("!HHHH", segment[:8])
    pseudo_header = header[12:16] + header[16:20] + struct.pack("!BBH", 0, ping_boot.IP_PROTOCOL_UDP, len(segment))
    return {"kind": "udp", "destination": frame[0:6], "source_ip": header[12:16],
            "destination_ip": header[16:20], "header_ok": ping_boot.checksum(header) == 0,
            "source_port": source_port, "destination_port": destination_port,
            "length_ok": length == len(segment),
            # Zero means that the sender computed no checksum, which netd never does.
            "checksum_ok": value != 0 and ping_boot.checksum(pseudo_header + segment) == 0,
            "payload": segment[8:]}


def is_arp_answer(frame):
    return frame[12:14] == struct.pack("!H", ping_boot.ETHERTYPE_ARP) and frame[20:22] == struct.pack("!H", 2)


class Link(dhcp_server.Link):
    """The link of dhcp_server.py, which answers ARP for 10.0.2.2 and also parses UDP.

    DHCP messages are UDP too, so they are read first and stay in the DHCP
    queue. While holding is set, no ARP answer leaves the link.
    """

    def __init__(self):
        super().__init__()
        self.holding = False

    def send(self, frame):
        if self.holding and is_arp_answer(frame):
            return
        super().send(frame)

    def parse(self, frame):
        return dhcp_server.parse_dhcp(frame) or parse_udp(frame) or ping_boot.parse(frame)


class Sender:
    """Sends datagrams from 10.0.2.2, each with its own IPv4 identification."""

    def __init__(self, link):
        self.link = link
        self.identification = 0x6000

    def send(self, destination_port, payload):
        self.identification = (self.identification + 1) & 0xFFFF
        packet = ping_boot.udp_packet(ping_boot.KNOWN_IP, HOST_PORT, destination_port, payload, "right",
                                      self.identification)
        self.link.send(ping_boot.pad(ping_boot.GUEST_MAC + ping_boot.KNOWN_MAC +
                                     struct.pack("!H", ping_boot.ETHERTYPE_IPV4) + packet))


def is_echo(frame):
    return frame["kind"] == "udp" and frame["source_port"] == ECHO_PORT


def check_datagram(frame, source_port, destination_port, payload=None):
    """Return the list of things that are wrong with a datagram from the guest."""
    wrong = []
    if frame["destination"] != ping_boot.KNOWN_MAC:
        wrong.append("sent to the wrong link address")
    if frame["source_ip"] != ping_boot.GUEST_IP or frame["destination_ip"] != ping_boot.KNOWN_IP:
        wrong.append("wrong IPv4 addresses")
    if not frame["header_ok"]:
        wrong.append("wrong IPv4 header checksum")
    if not frame["length_ok"]:
        wrong.append("the UDP length does not match the packet")
    if not frame["checksum_ok"]:
        wrong.append("wrong or missing UDP checksum")
    if source_port is not None and frame["source_port"] != source_port:
        wrong.append(f"source port {frame['source_port']} instead of {source_port}")
    if frame["destination_port"] != destination_port:
        wrong.append(f"destination port {frame['destination_port']} instead of {destination_port}")
    if payload is not None and frame["payload"] != payload:
        wrong.append(f"payload of {len(frame['payload'])} bytes differs from the {len(payload)} bytes sent")
    return wrong


def wait_until_ready(link, sender, deadline):
    """Send probes to the echo port until the guest echoes one. Return the attempts, or None."""
    attempts = 0
    while time.monotonic() < deadline:
        attempts += 1
        sender.send(ECHO_PORT, b"probe")
        if link.wait_for(lambda f: is_echo(f) and f["payload"] == b"probe", 1.0) is not None:
            return attempts
    return None


def echo(link, sender, payload):
    """Send one datagram to the echo port and check its echo. Return what is wrong."""
    sender.send(ECHO_PORT, payload)
    frame = link.wait_for(is_echo, ANSWER_TIMEOUT)
    if frame is None:
        return ["no echo"]
    return check_datagram(frame, ECHO_PORT, HOST_PORT, payload)


def burst(link, sender):
    """Send the windows of the burst and check that every echo comes back in order."""
    wrong = []
    for window in range(BURST_WINDOWS):
        payloads = []
        for index in range(BURST_WINDOW):
            sequence = window * BURST_WINDOW + index
            payloads.append(struct.pack("!I", sequence) + bytes((sequence + i) & 0xFF for i in range(BURST_SIZE - 4)))
            sender.send(ECHO_PORT, payloads[-1])
        for index, payload in enumerate(payloads):
            frame = link.wait_for(is_echo, ANSWER_TIMEOUT)
            if frame is None:
                return wrong + [f"window {window}: echo {index} is missing"]
            for problem in check_datagram(frame, ECHO_PORT, HOST_PORT, payload):
                wrong.append(f"window {window}, datagram {index}: {problem}")
    return wrong


def hold_arp(link):
    """Hold back the ARP answer of 10.0.2.2, which the guest does not know yet. Return a result dictionary.

    link.holding must be set since the guest booted, and the echo socket of the
    guest must be bound. The link answers ARP again afterwards.
    """
    sender = Sender(link)
    payloads = [b"held %d" % index for index in range(HOLD_DATAGRAMS)]
    outcome = {"echoes": 0, "first_echo_ms": None, "wrong": []}
    for payload in payloads:
        sender.send(ECHO_PORT, payload)
    first = link.wait_for(lambda f: is_echo(f) or (f["kind"] == "arp" and f["operation"] == 1 and
                                                   f["target_ip"] == ping_boot.KNOWN_IP), ANSWER_TIMEOUT)
    early = first is not None and (is_echo(first) or link.wait_for(is_echo, HOLD_SECONDS) is not None)
    link.holding = False
    if first is None:
        outcome["wrong"].append("the guest never asked for the link address of 10.0.2.2")
        return outcome
    if early:
        outcome["wrong"].append("an echo left before the ARP answer")
        return outcome

    link.send(ping_boot.arp_frame(ping_boot.GUEST_MAC, 2, ping_boot.KNOWN_MAC, ping_boot.KNOWN_IP,
                                  ping_boot.GUEST_MAC, ping_boot.GUEST_IP))
    answered = time.monotonic()
    for index, payload in enumerate(payloads):
        frame = link.wait_for(is_echo, ANSWER_TIMEOUT)
        if frame is None:
            outcome["wrong"].append(f"echo {index} is missing after the ARP answer")
            return outcome
        if index == 0:
            outcome["first_echo_ms"] = round((time.monotonic() - answered) * 1000, 1)
        outcome["echoes"] += 1
        for problem in check_datagram(frame, ECHO_PORT, HOST_PORT, payload):
            outcome["wrong"].append(f"echo {index}: {problem}")
    return outcome


def connected_send(link):
    """Wait for the datagram of the connected socket. Return what is wrong."""
    frame = link.wait_for(lambda f: f["kind"] == "udp" and f["destination_port"] == CONNECTED_PORT, ANSWER_TIMEOUT)
    if frame is None:
        return ["no datagram from the connected socket"]
    if not frame["payload"].startswith(CONNECTED):
        return ["the datagram of the connected socket has the wrong payload"]
    try:
        port = int(frame["payload"][len(CONNECTED):])
    except ValueError:
        return ["the datagram of the connected socket names no port"]
    return check_datagram(frame, port, CONNECTED_PORT)


def broadcasts(link):
    """Wait for the two broadcasts of the guest. Return what is wrong."""
    names = {dhcp_server.BROADCAST_IP: "255.255.255.255", SUBNET_BROADCAST_IP: "10.0.2.255"}
    seen = set()
    wrong = []
    deadline = time.monotonic() + BROADCAST_TIMEOUT
    while len(seen) < len(names) and time.monotonic() < deadline:
        frame = link.wait_for(lambda f: f["kind"] == "udp" and f["destination_port"] == BROADCAST_PORT,
                              deadline - time.monotonic())
        if frame is None:
            break
        name = names.get(frame["destination_ip"], ".".join(str(byte) for byte in frame["destination_ip"]))
        if frame["payload"] == REFUSED:
            wrong.append(f"the datagram to {name} left without SO_BROADCAST")
            continue
        if frame["destination"] != ping_boot.BROADCAST:
            wrong.append(f"the broadcast to {name} went to link address {frame['destination'].hex(':')}")
        if frame["source_ip"] != ping_boot.GUEST_IP or not frame["header_ok"]:
            wrong.append(f"the broadcast to {name} has a wrong source address or IPv4 header")
        if not frame["length_ok"] or not frame["checksum_ok"]:
            wrong.append(f"the broadcast to {name} has a wrong UDP length or checksum")
        if frame["payload"] != BROADCAST:
            wrong.append(f"the broadcast to {name} has the wrong payload")
        seen.add(frame["destination_ip"])
    for address, name in names.items():
        if address not in seen:
            wrong.append(f"no broadcast to {name}")
    return wrong


def wait_for_serial(serial, deadline):
    """Wait until the guest reports its result on the serial console. Return the text."""
    while True:
        text = serial.read_text(errors="replace")
        if "NETTEST UDP ALL PASS" in text or "NETTEST UDP FAIL" in text or time.monotonic() >= deadline:
            return text
        time.sleep(0.5)


def run_hold_arp(link, serial, deadline, result):
    """Run hold_arp once the guest says that its echo socket is bound. Each failure goes to result."""
    # A datagram without a socket would get an ICMP error, which asks for the
    # link address as well. So the guest is not asked over the link.
    if not ping_boot.wait_for_log(serial, "NETTEST UDP READY", 0, deadline - time.monotonic()):
        result["failures"].append("held ARP answer: no report of the echo socket (is udptest in the image?)")
        link.holding = False
        return
    result["hold_arp"] = hold_arp(link)
    for problem in result["hold_arp"]["wrong"]:
        result["failures"].append(f"held ARP answer: {problem}")


def run_checks(link, result):
    """The checks after the guest answered ARP. Each failure goes to result."""
    sender = Sender(link)
    attempts = wait_until_ready(link, sender, time.monotonic() + READY_TIMEOUT)
    result["ready_attempts"] = attempts
    if attempts is None:
        result["failures"].append("the guest never echoed a probe on port 7 (is udptest in the image?)")
        return
    # An earlier probe can still be on its way back. Its echo must not be
    # taken for the echo of the first check.
    link.wait_for(lambda f: False, 1.0)

    for size in ECHO_SIZES:
        payload = bytes((size + i * 13) & 0xFF for i in range(size))
        for problem in echo(link, sender, payload):
            result["failures"].append(f"echo of {size} bytes: {problem}")

    for problem in burst(link, sender):
        result["failures"].append(f"burst: {problem}")

    outcome = ping_boot.send_to_closed_port(link, "right", 0)
    for problem in outcome["wrong"]:
        result["failures"].append(f"datagram to a closed port: {problem}")

    sender.send(ECHO_PORT, DONE)
    for problem in connected_send(link):
        result["failures"].append(f"connected send: {problem}")
    for problem in broadcasts(link):
        result["failures"].append(f"broadcast: {problem}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--disk", type=Path, required=True, help="System disk with its EFI partition")
    parser.add_argument("--output", type=Path, required=True, help="Directory for the logs of this run")
    parser.add_argument("--qemu", type=Path, required=True, help="QEMU executable")
    parser.add_argument("--firmware", type=Path, required=True, help="Read-only UEFI code image")
    parser.add_argument("--firmware-vars", type=Path, required=True, help="UEFI variables template")
    parser.add_argument("--arch", choices=["amd64", "arm64"], default="amd64")
    ping_boot.add_nic_argument(parser)
    parser.add_argument("--timeout", type=int, default=240, help="Seconds to wait for the DHCP exchange and the first ARP reply")
    parser.add_argument("--hold-arp", action="store_true",
                        help="First check that echoes wait while the ARP answer of 10.0.2.2 is held back")
    args = parser.parse_args()
    for path in (args.disk, args.qemu, args.firmware, args.firmware_vars):
        if not path.is_file():
            parser.error(f"file not found: {path}")

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(args.firmware_vars, out / "vars.fd")
    serial = out / "serial.log"
    serial.write_text("")

    link = Link()
    link.holding = args.hold_arp
    command = ping_boot.qemu_command(args, out, link)
    (out / "command.json").write_text(json.dumps(command, indent=2))
    result = {"arch": args.arch, "failures": []}
    with (out / "qemu.log").open("w") as log:
        process = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + args.timeout
            lease = dhcp_server.serve_until_bound(link, deadline)
            result["failures"] += [f"DHCP: {problem}" for problem in lease]
            reply, attempts = None, 0
            # The ARP request below tells the guest the link address, so the
            # held answer comes first.
            if args.hold_arp and not lease:
                run_hold_arp(link, serial, deadline, result)
            if not lease:
                reply, attempts = ping_boot.wait_for_arp_reply(link, deadline)
            result["arp_attempts"] = attempts
            if process.poll() is not None:
                result["failures"].append(f"QEMU exited with status {process.returncode}")
            elif reply is None and not lease:
                result["failures"].append("the guest never answered an ARP request for 10.0.2.15")
            elif reply is not None:
                run_checks(link, result)
                text = wait_for_serial(serial, time.monotonic() + SERIAL_TIMEOUT)
                if "NETTEST UDP ALL PASS" not in text:
                    result["failures"].append("the guest did not report NETTEST UDP ALL PASS")
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

    text = serial.read_text(errors="replace")
    result["guest"] = [line.strip() for line in text.splitlines() if "NETTEST UDP" in line]
    result["failures"] += [f"guest: {line}" for line in result["guest"] if "NETTEST UDP FAIL" in line]
    result["failures"] += [f"guest log contains '{marker}'" for marker in ping_boot.FAILURES if marker in text]
    result["frames_from_guest"] = len(link.log)
    (out / "results.json").write_text(json.dumps(result, indent=2))
    print(json.dumps(result))
    if result["failures"]:
        print("udp_boot: FAILED", file=sys.stderr)
        return 1
    print("udp_boot: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
