"""Boot Vali in QEMU and ping it over a virtual Ethernet link.

QEMU carries the frames of the guest's network device over UDP on the loopback
interface, one Ethernet frame per datagram. This script is the only other host
on that link. It needs no root rights and no host network setup. The network
device is VirtIO, an Intel 82574L with --nic e1000e, or QEMU's USB network
adapter on an xHCI controller with --nic usb-net.
The guest is a normal image. The script first answers the DHCP client of
netd (dhcp_server.py), which gives the guest 10.0.2.15/24 with the router
10.0.2.2.

The script checks five things:
  1. The guest answers an ARP request for its address.
  2. The guest answers ICMP echo requests ("ping") of several sizes from a
     host whose link address it learned from that ARP request.
  3. The guest asks for the link address of a host it has not heard from, and
     answers the echo request of that host once the script replies.
  4. A UDP datagram to a port of the guest that no socket has, with a right
     checksum and with a zero checksum (no checksum), is answered with ICMP
     destination unreachable, code 3 (port unreachable). The answer comes from
     10.0.2.15, has a right checksum and quotes the IPv4 header and the first
     8 bytes of the datagram. A datagram with a wrong checksum gets no answer.
  5. A TCP segment to a port of the guest that no connection has is answered
     with a reset (RFC 9293 section 3.10.7.1). A SYN, with and without text,
     gets <SEQ=0><ACK=SEG.SEQ+SEG.LEN><CTL=RST,ACK>, and an ACK or a FIN with
     ACK gets <SEQ=SEG.ACK><CTL=RST>. The reset comes from 10.0.2.15 with both
     ports swapped, a right checksum, no options and no text. So does the
     answer to a SYN for port 68, where the DHCP client has a UDP socket, since
     TCP and UDP ports are apart. A reset and a SYN with a wrong checksum get
     no answer.

With --cable-pull the script then pulls the virtual cable out in the middle of
a burst of echo requests, and plugs it in again. The driver must log both
changes, nothing may arrive while the cable is out, and the pings of check 2
and 3 must work again afterwards. The replies of the burst that arrive only
after the cable is back are counted in the result as late_replies. QEMU takes
frames out of the TX ring without a link too, reports them as sent and drops
them, so the count is normally zero. A real card keeps them in the ring.

With --usb-replug the script then pulls the USB adapter and plugs in a new one, 18
times. Nothing of an old adapter may be left in the guest, and each new one must
work (see usb_replug.py). AMD64 runs on a q35 machine then.

With --iommu the VirtIO network card and the disk sit behind an emulated IOMMU:
an Intel VT-d unit on a q35 machine (--iommu intel, AMD64) or an SMMUv3 (--iommu
smmuv3, generic AArch64). The checks above stay the same. In addition the kernel
must start the unit and connect one DMA domain with the card in it, the card must
do translated DMA, and the unit must report no fault. The log lines and QEMU's
trace are read with the functions of testing/virtio_boot.py.
"""
import argparse
import json
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import time

GUEST_MAC = bytes.fromhex("525400123456")
GUEST_IP = bytes([10, 0, 2, 15])
# The host that asks for the guest's address first, and a second host that
# sends an echo request without any ARP before it.
KNOWN_MAC = bytes.fromhex("52550a000202")
KNOWN_IP = bytes([10, 0, 2, 2])
QUIET_MAC = bytes.fromhex("52550a000203")
QUIET_IP = bytes([10, 0, 2, 3])
BROADCAST = b"\xff" * 6

ETHERTYPE_ARP = 0x0806
ETHERTYPE_IPV4 = 0x0800
IP_PROTOCOL_ICMP = 1
IP_PROTOCOL_TCP = 6
IP_PROTOCOL_UDP = 17
ECHO_SIZES = [0, 1, 56, 600, 1472]
# The UDP check sends from the known host to a port of the guest that no socket
# has (9 is the discard port). Each datagram has its own source port, so an
# answer can be matched to the datagram it quotes.
CLOSED_PORT = 9
UDP_SOURCE_PORT = 40000
UDP_PAYLOAD = b"vali udp check"
# The TCP check sends from the known host to the same closed port, each case
# from its own source port. Port 68 has the UDP socket of the DHCP client of
# netd for as long as the guest runs.
TCP_SOURCE_PORT = 41000
UDP_OPEN_PORT = 68
TCP_FIN = 0x01
TCP_SYN = 0x02
TCP_RST = 0x04
TCP_ACK = 0x10
# The window of the segments that the script sends. The guest does not read it
# for a port without a connection.
TCP_WINDOW = 8192
# The cases of the TCP check: a name, the flags, the sequence and
# acknowledgment numbers, the text, the destination port, the checksum and
# whether the guest must answer. The second SYN starts 2 below the wrap of the
# sequence numbers, so the acknowledgment of the reset wraps. netd sends at
# most 10 resets at once and then 100 per second (RepliesPerSecond and
# ReplyBurst of TCP in services/netd/runtime/protocols.c). The 5 resets asked
# for here stay within that burst, so a missing reset is a fault and not the
# limit.
TCP_CASES = [
    ("SYN", TCP_SYN, 0x12345678, 0, b"", CLOSED_PORT, "right", True),
    ("SYN with text", TCP_SYN, 0xFFFFFFFE, 0, b"vali", CLOSED_PORT, "right", True),
    ("ACK", TCP_ACK, 0x01020304, 0xA0B0C0D0, b"", CLOSED_PORT, "right", True),
    ("FIN with ACK", TCP_FIN | TCP_ACK, 0x11223344, 0x55667788, b"", CLOSED_PORT, "right", True),
    ("RST", TCP_RST, 0x22334455, 0, b"", CLOSED_PORT, "right", False),
    ("SYN with a wrong checksum", TCP_SYN, 0x33445566, 0, b"", CLOSED_PORT, "wrong", False),
    ("SYN to the port of a UDP socket", TCP_SYN, 0x44556677, 0, b"", UDP_OPEN_PORT, "right", True),
]
# How long the script waits for an answer that must come, and for one that must
# not come.
ANSWER_TIMEOUT = 5.0
SILENCE_TIMEOUT = 2.0
# The cable pull: the echo requests sent at once before it, and how long the
# guest may take to log a change of the link. The driver reads the link once a
# second at the latest, and the log itself takes a moment.
CABLE_BURST = 32
CABLE_SEQUENCE = 1000
LINK_LOG_TIMEOUT = 10.0
FAILURES = ["FATAL EXCEPTION OCCURRED", "DebugPanic(", "netd.dll: Crashed", "virtio-net.dll: Crashed",
            "e1000e.dll: Crashed", "usb-cdc.dll: Crashed", "xhci.dll: Crashed", "usbd.dll: Crashed"]
# The network devices of --nic, as the QEMU device with its options.
NIC_DEVICES = {"virtio": "virtio-net-pci,netdev=net0,disable-legacy=on",
               "e1000e": "e1000e,netdev=net0",
               "usb-net": "usb-net,bus=usbxhci.0,netdev=net0"}
# QEMU arguments a network device needs in front of its own. usb-net is a USB
# device, so it gets an xHCI controller to sit on. It is a full-speed CDC
# adapter that the guest runs in its ECM configuration.
NIC_PARENTS = {"usb-net": ["-device", "qemu-xhci,id=usbxhci"]}
# The IOMMU of --iommu: the architecture it needs, the machine and the QEMU device.
# The SMMUv3 only gets stage 2, as in testing/virtio_boot.py.
IOMMUS = {"intel": ("amd64", "q35", "intel-iommu"),
          "smmuv3": ("arm64", "virt,gic-version=3", "arm-smmuv3,id=smmu0,primary-bus=pcie.0,stage=2")}


def checksum(data):
    """Return the Internet checksum of data as it is stored in a header."""
    if len(data) % 2:
        data += b"\x00"
    total = sum(struct.unpack(f"!{len(data) // 2}H", data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return ~total & 0xFFFF


def pad(frame):
    return frame + b"\x00" * max(0, 60 - len(frame))


def arp_frame(destination, operation, sender_mac, sender_ip, target_mac, target_ip):
    body = struct.pack("!HHBBH", 1, ETHERTYPE_IPV4, 6, 4, operation)
    body += sender_mac + sender_ip + target_mac + target_ip
    return pad(destination + sender_mac + struct.pack("!H", ETHERTYPE_ARP) + body)


def echo_frame(source_mac, source_ip, identifier, sequence, data):
    message = struct.pack("!BBHHH", 8, 0, 0, identifier, sequence) + data
    message = message[:2] + struct.pack("!H", checksum(message)) + message[4:]
    header = struct.pack("!BBHHHBBH", 0x45, 0, 20 + len(message), sequence, 0, 64, 1, 0)
    header += source_ip + GUEST_IP
    header = header[:10] + struct.pack("!H", checksum(header)) + header[12:]
    return pad(GUEST_MAC + source_mac + struct.pack("!H", ETHERTYPE_IPV4) + header + message)


def udp_packet(source_ip, source_port, destination_port, payload, checksum_mode, identification):
    """Return the IPv4 packet of a UDP datagram to the guest.

    checksum_mode is "right", "zero" (the sender computed no checksum) or
    "wrong" (a nonzero value that is not the right one).
    """
    length = 8 + len(payload)
    segment = struct.pack("!HHHH", source_port, destination_port, length, 0) + payload
    pseudo_header = source_ip + GUEST_IP + struct.pack("!BBH", 0, IP_PROTOCOL_UDP, length)
    # A computed zero is sent as 0xFFFF, since zero means "no checksum" (RFC 768).
    value = checksum(pseudo_header + segment) or 0xFFFF
    if checksum_mode == "zero":
        value = 0
    elif checksum_mode == "wrong":
        value = value - 1 if value > 1 else 0x1234
    segment = segment[:6] + struct.pack("!H", value) + segment[8:]
    header = struct.pack("!BBHHHBBH", 0x45, 0, 20 + length, identification, 0, 64, IP_PROTOCOL_UDP, 0)
    header += source_ip + GUEST_IP
    header = header[:10] + struct.pack("!H", checksum(header)) + header[12:]
    return header + segment


def tcp_packet(source_ip, source_port, destination_port, sequence, acknowledgment, flags, text,
               checksum_mode, identification):
    """Return the IPv4 packet of a TCP segment to the guest, without options.

    checksum_mode is "right" or "wrong". A wrong checksum differs from the
    right one in its low byte, so it is never the other form of zero (0 and
    0xFFFF are the same number in the sum).
    """
    segment = struct.pack("!HHIIBBHHH", source_port, destination_port, sequence, acknowledgment,
                          5 << 4, flags, TCP_WINDOW, 0, 0) + text
    pseudo_header = source_ip + GUEST_IP + struct.pack("!BBH", 0, IP_PROTOCOL_TCP, len(segment))
    value = checksum(pseudo_header + segment)
    if checksum_mode == "wrong":
        value ^= 0x00FF
    segment = segment[:16] + struct.pack("!H", value) + segment[18:]
    header = struct.pack("!BBHHHBBH", 0x45, 0, 20 + len(segment), identification, 0, 64, IP_PROTOCOL_TCP, 0)
    header += source_ip + GUEST_IP
    header = header[:10] + struct.pack("!H", checksum(header)) + header[12:]
    return header + segment


def parse_tcp(frame, header, total):
    """Describe the TCP segment of an IPv4 frame from the guest, or return None.

    header is the IPv4 header without options and total its total length. The
    segment ends where the IPv4 packet ends, so the padding of a short frame is
    not part of it.
    """
    segment = frame[34:14 + total]
    if len(segment) < 20:
        return None
    source_port, destination_port, sequence, acknowledgment = struct.unpack("!HHII", segment[:12])
    window, value, urgent = struct.unpack("!HHH", segment[14:20])
    pseudo_header = header[12:16] + header[16:20] + struct.pack("!BBH", 0, IP_PROTOCOL_TCP, len(segment))
    return {"kind": "tcp", "destination": frame[0:6], "source_ip": header[12:16],
            "destination_ip": header[16:20], "ttl": header[8], "header_ok": checksum(header) == 0,
            "source_port": source_port, "destination_port": destination_port,
            "sequence": sequence, "acknowledgment": acknowledgment,
            "data_offset": segment[12] >> 4, "reserved": segment[12] & 0x0F, "flags": segment[13],
            "window": window, "checksum": value, "urgent": urgent,
            "checksum_ok": checksum(pseudo_header + segment) == 0, "segment": segment}


def parse(frame):
    """Describe a frame from the guest as a dictionary, or None if it is unknown."""
    if len(frame) < 14 or frame[6:12] != GUEST_MAC:
        return None
    ethertype = struct.unpack("!H", frame[12:14])[0]
    if ethertype == ETHERTYPE_ARP and len(frame) >= 42:
        hardware, protocol, hsize, psize, operation = struct.unpack("!HHBBH", frame[14:22])
        if (hardware, protocol, hsize, psize) != (1, ETHERTYPE_IPV4, 6, 4):
            return None
        return {"kind": "arp", "destination": frame[0:6], "operation": operation,
                "sender_mac": frame[22:28], "sender_ip": frame[28:32],
                "target_mac": frame[32:38], "target_ip": frame[38:42]}
    if ethertype == ETHERTYPE_IPV4 and len(frame) >= 34:
        header = frame[14:34]
        total = struct.unpack("!H", header[2:4])[0]
        if header[0] != 0x45 or 14 + total > len(frame):
            return None
        if header[9] == IP_PROTOCOL_TCP:
            return parse_tcp(frame, header, total)
        if header[9] != IP_PROTOCOL_ICMP or total < 28:
            return None
        message = frame[34:14 + total]
        kind, code, _, identifier, sequence = struct.unpack("!BBHHH", message[:8])
        return {"kind": "icmp", "destination": frame[0:6], "source_ip": header[12:16],
                "destination_ip": header[16:20], "ttl": header[8],
                "header_ok": checksum(header) == 0, "message_ok": checksum(message) == 0,
                "type": kind, "code": code, "identifier": identifier, "sequence": sequence,
                "data": message[8:], "frame_length": len(frame)}
    return None


class Link:
    """The Ethernet link to the guest: a UDP socket on the loopback interface."""

    def __init__(self):
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.socket.bind(("127.0.0.1", 0))
        self.host_port = self.socket.getsockname()[1]
        # QEMU needs a free port to listen on. Bind one, read its number and
        # release it for QEMU.
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.bind(("127.0.0.1", 0))
        self.guest_port = probe.getsockname()[1]
        probe.close()
        self.log = []

    def send(self, frame):
        self.socket.sendto(frame, ("127.0.0.1", self.guest_port))

    def receive(self, timeout):
        """Return the next frame the guest sent, parsed, or None after timeout seconds."""
        self.socket.settimeout(timeout)
        try:
            frame, _ = self.socket.recvfrom(4096)
        except (socket.timeout, ConnectionRefusedError):
            return None
        parsed = parse(frame)
        self.log.append({"length": len(frame), "kind": parsed["kind"] if parsed else "other"})
        return parsed

    def wait_for(self, predicate, timeout):
        """Return the first frame from the guest that predicate accepts, or None."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            parsed = self.receive(max(0.05, min(0.5, deadline - time.monotonic())))
            if parsed is not None and predicate(parsed):
                return parsed
        return None


def wait_for_arp_reply(link, deadline):
    """Ask for the guest's address until it answers. The guest may still be booting."""
    request = arp_frame(BROADCAST, 1, KNOWN_MAC, KNOWN_IP, b"\x00" * 6, GUEST_IP)
    attempts = 0
    while time.monotonic() < deadline:
        attempts += 1
        link.send(request)
        reply = link.wait_for(lambda f: f["kind"] == "arp" and f["operation"] == 2, 1.0)
        if reply is not None:
            return reply, attempts
    return None, attempts


def check_echo_reply(reply, sender_mac, sender_ip, identifier, sequence, data):
    """Return the list of things that are wrong with an echo reply."""
    wrong = []
    if reply["destination"] != sender_mac:
        wrong.append("sent to the wrong link address")
    if reply["source_ip"] != GUEST_IP or reply["destination_ip"] != sender_ip:
        wrong.append("wrong IPv4 addresses")
    if not reply["header_ok"]:
        wrong.append("wrong IPv4 header checksum")
    if not reply["message_ok"]:
        wrong.append("wrong ICMP checksum")
    if reply["code"] != 0 or reply["identifier"] != identifier or reply["sequence"] != sequence:
        wrong.append("wrong code, identifier or sequence number")
    if reply["data"] != data:
        wrong.append("data differs from the request")
    if reply["frame_length"] < 60:
        wrong.append("frame shorter than 60 bytes")
    return wrong


def ping(link, sender_mac, sender_ip, sequence, size, answer_arp):
    """Send one echo request and wait for its reply. Return a result dictionary."""
    data = bytes((sequence + i * 7) & 0xFF for i in range(size))
    start = time.monotonic()
    link.send(echo_frame(sender_mac, sender_ip, 0x5641, sequence, data))
    arp_requests = 0
    deadline = start + 5.0
    while time.monotonic() < deadline:
        frame = link.receive(0.5)
        if frame is None:
            continue
        if frame["kind"] == "arp" and frame["operation"] == 1 and frame["target_ip"] == sender_ip:
            # The guest asks who the sender is. Only a host that is expected
            # to be unknown is asked, and it answers like any host would.
            arp_requests += 1
            if answer_arp:
                link.send(arp_frame(GUEST_MAC, 2, sender_mac, sender_ip, GUEST_MAC, GUEST_IP))
            continue
        if frame["kind"] == "icmp" and frame["type"] == 0 and frame["sequence"] == sequence:
            wrong = check_echo_reply(frame, sender_mac, sender_ip, 0x5641, sequence, data)
            return {"size": size, "replied": True, "wrong": wrong, "arp_requests": arp_requests,
                    "milliseconds": round((time.monotonic() - start) * 1000, 1)}
    return {"size": size, "replied": False, "wrong": ["no reply"], "arp_requests": arp_requests}


def check_port_unreachable(reply, packet):
    """Return the list of things that are wrong with a port unreachable answer to packet."""
    wrong = []
    if reply["destination"] != KNOWN_MAC:
        wrong.append("sent to the wrong link address")
    if reply["source_ip"] != GUEST_IP or reply["destination_ip"] != KNOWN_IP:
        wrong.append("wrong IPv4 addresses")
    if not reply["header_ok"]:
        wrong.append("wrong IPv4 header checksum")
    if not reply["message_ok"]:
        wrong.append("wrong ICMP checksum")
    if reply["code"] != 3:
        wrong.append(f"code {reply['code']} instead of 3 (port unreachable)")
    # The four bytes after the checksum are unused in destination unreachable.
    if reply["identifier"] != 0 or reply["sequence"] != 0:
        wrong.append("the unused field is not zero")
    if reply["data"] != packet[:20 + 8]:
        wrong.append("the quote is not the IPv4 header and the first 8 bytes of the datagram")
    return wrong


def send_to_closed_port(link, checksum_mode, index):
    """Send one UDP datagram to a closed port and wait for port unreachable.

    A datagram with a wrong checksum must get no answer within SILENCE_TIMEOUT.
    Return a result dictionary.
    """
    source_port = UDP_SOURCE_PORT + index
    packet = udp_packet(KNOWN_IP, source_port, CLOSED_PORT, UDP_PAYLOAD, checksum_mode, 0x5500 + index)
    link.send(pad(GUEST_MAC + KNOWN_MAC + struct.pack("!H", ETHERTYPE_IPV4) + packet))

    # The quote holds the UDP header right after the 20 bytes of IPv4 header,
    # and its first two bytes are the source port of the datagram.
    def answers(frame):
        return (frame["kind"] == "icmp" and frame["type"] == 3 and
                frame["data"][20:22] == struct.pack("!H", source_port))

    expected = checksum_mode != "wrong"
    reply = link.wait_for(answers, ANSWER_TIMEOUT if expected else SILENCE_TIMEOUT)
    outcome = {"checksum": checksum_mode, "answered": reply is not None, "wrong": []}
    if not expected:
        if reply is not None:
            outcome["wrong"].append("a datagram with a wrong checksum was answered")
        return outcome
    if reply is None:
        outcome["wrong"].append("no port unreachable")
        return outcome
    outcome["wrong"] = check_port_unreachable(reply, packet)
    return outcome


def expected_reset(flags, sequence, acknowledgment, text_length):
    """Return the sequence number, acknowledgment number and flags of the reset
    that answers a segment for no connection (RFC 9293 section 3.10.7.1), or
    None for a reset, which is never answered.

    A segment with ACK gets <SEQ=SEG.ACK><CTL=RST>. One without gets
    <SEQ=0><ACK=SEG.SEQ+SEG.LEN><CTL=RST,ACK>, where SEG.LEN counts the text
    and one each for SYN and FIN. netd writes zero into the acknowledgment
    field of a reset without ACK.
    """
    if flags & TCP_RST:
        return None
    if flags & TCP_ACK:
        return acknowledgment, 0, TCP_RST
    length = text_length + (1 if flags & TCP_SYN else 0) + (1 if flags & TCP_FIN else 0)
    return 0, (sequence + length) & 0xFFFFFFFF, TCP_RST | TCP_ACK


def check_reset(reply, source_port, destination_port, sequence, acknowledgment, flags):
    """Return the list of things that are wrong with a reset from the guest.

    source_port and destination_port are the ports of the segment the script
    sent, so the reset must have them the other way round. parse only takes
    frames whose source link address is the guest's.
    """
    wrong = []
    if reply["destination"] != KNOWN_MAC:
        wrong.append("sent to the wrong link address")
    if reply["source_ip"] != GUEST_IP or reply["destination_ip"] != KNOWN_IP:
        wrong.append("wrong IPv4 addresses")
    if not reply["header_ok"]:
        wrong.append("wrong IPv4 header checksum")
    if reply["ttl"] != 64:
        wrong.append(f"time to live {reply['ttl']} instead of 64")
    if not reply["checksum_ok"]:
        wrong.append("wrong TCP checksum")
    if reply["source_port"] != destination_port or reply["destination_port"] != source_port:
        wrong.append(f"ports {reply['source_port']} to {reply['destination_port']} instead of "
                     f"{destination_port} to {source_port}")
    if reply["data_offset"] != 5 or reply["reserved"] != 0:
        wrong.append(f"data offset {reply['data_offset']} or reserved bits {reply['reserved']}, "
                     "instead of 5 and 0")
    if len(reply["segment"]) != 20:
        wrong.append(f"segment of {len(reply['segment'])} bytes instead of a bare header")
    if reply["sequence"] != sequence:
        wrong.append(f"sequence number {reply['sequence']:#x} instead of {sequence:#x}")
    if reply["acknowledgment"] != acknowledgment:
        wrong.append(f"acknowledgment number {reply['acknowledgment']:#x} instead of {acknowledgment:#x}")
    if reply["flags"] != flags:
        wrong.append(f"flags {reply['flags']:#04x} instead of {flags:#04x}")
    # netd sends a reset with a zero window and no urgent data.
    if reply["window"] != 0 or reply["urgent"] != 0:
        wrong.append(f"window {reply['window']} or urgent pointer {reply['urgent']}, instead of 0 and 0")
    return wrong


def send_tcp_segment(link, case, index):
    """Send the TCP segment of one entry of TCP_CASES and check the answer.

    A case without an answer must get none within SILENCE_TIMEOUT. Return a
    result dictionary.
    """
    name, flags, sequence, acknowledgment, text, port, checksum_mode, expected = case
    source_port = TCP_SOURCE_PORT + index
    packet = tcp_packet(KNOWN_IP, source_port, port, sequence, acknowledgment, flags, text,
                        checksum_mode, 0x5600 + index)
    link.send(pad(GUEST_MAC + KNOWN_MAC + struct.pack("!H", ETHERTYPE_IPV4) + packet))

    def answers(frame):
        return frame["kind"] == "tcp" and frame["destination_port"] == source_port

    reply = link.wait_for(answers, ANSWER_TIMEOUT if expected else SILENCE_TIMEOUT)
    outcome = {"case": name, "port": port, "answered": reply is not None, "wrong": []}
    if not expected:
        if reply is not None:
            outcome["wrong"].append("the segment was answered")
        return outcome
    if reply is None:
        outcome["wrong"].append("no reset")
        return outcome
    reset = expected_reset(flags, sequence, acknowledgment, len(text))
    outcome["wrong"] = check_reset(reply, source_port, port, *reset)
    return outcome


class Monitor:
    """The QMP connection to QEMU, on the pipes of its process."""

    def __init__(self, process):
        self.process = process
        # QEMU sends its greeting first, and takes no command before this one.
        self.process.stdout.readline()
        self.command("qmp_capabilities")

    def command(self, execute, **arguments):
        request = {"execute": execute, "arguments": arguments}
        self.process.stdin.write((json.dumps(request) + "\n").encode())
        self.process.stdin.flush()
        while True:
            line = self.process.stdout.readline()
            if not line:
                raise RuntimeError(f"QEMU closed its monitor during {execute}")
            reply = json.loads(line)
            if "error" in reply:
                raise RuntimeError(f"{execute}: {reply['error']}")
            if "return" in reply:
                return reply["return"]


def wait_for_log(serial, text, count, timeout):
    """Wait until the guest log holds text more than count times. Return False after timeout seconds."""
    deadline = time.monotonic() + timeout
    while serial.read_text(errors="replace").count(text) <= count:
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.05)
    return True


def is_burst_reply(frame):
    return (frame["kind"] == "icmp" and frame["type"] == 0 and
            CABLE_SEQUENCE <= frame["sequence"] < CABLE_SEQUENCE + CABLE_BURST)


def count_burst_replies(link, timeout):
    """Count the replies of the burst until none has come for timeout seconds."""
    replies = 0
    while link.wait_for(is_burst_reply, timeout) is not None:
        replies += 1
    return replies


def pull_cable(link, monitor, serial):
    """Pull the cable out during a burst of echo requests and plug it in again.

    Return a result dictionary. set_link changes the netdev and with it the
    link of the network card, and QEMU drops every frame in between.
    """
    before = serial.read_text(errors="replace")
    outcome = {"wrong": [], "replies_before": 0, "late_replies": 0, "pings": []}
    for index in range(CABLE_BURST):
        link.send(echo_frame(KNOWN_MAC, KNOWN_IP, 0x5641, CABLE_SEQUENCE + index, b"cable"))
    if link.wait_for(is_burst_reply, ANSWER_TIMEOUT) is None:
        outcome["wrong"].append("no reply to the burst before the cable pull")
    monitor.command("set_link", name="net0", up=False)

    # Replies that left before the pull can still be on their way to the script.
    outcome["replies_before"] = 1 + count_burst_replies(link, 0.5)
    if not wait_for_log(serial, "link down", before.count("link down"), LINK_LOG_TIMEOUT):
        outcome["wrong"].append("the guest did not log that the link went down")
    if link.wait_for(lambda frame: True, SILENCE_TIMEOUT) is not None:
        outcome["wrong"].append("a frame arrived while the cable was out")

    monitor.command("set_link", name="net0", up=True)
    if not wait_for_log(serial, "link up", before.count("link up"), LINK_LOG_TIMEOUT):
        outcome["wrong"].append("the guest did not log that the link came back")
    outcome["late_replies"] = count_burst_replies(link, SILENCE_TIMEOUT)

    for sequence, (mac, ip) in enumerate([(KNOWN_MAC, KNOWN_IP), (QUIET_MAC, QUIET_IP)], start=200):
        reply = ping(link, mac, ip, sequence, 56, answer_arp=True)
        outcome["pings"].append(reply)
        outcome["wrong"] += [f"ping {sequence} after the cable came back: {wrong}" for wrong in reply["wrong"]]
    if "no TX progress" in serial.read_text(errors="replace"):
        outcome["wrong"].append("the driver found a stalled transmit")
    return outcome


def add_nic_argument(parser):
    """Add the --nic option, which qemu_command reads, to the parser of a runner."""
    parser.add_argument("--nic", choices=list(NIC_DEVICES), default="virtio",
                        help="Network device of the guest: virtio (default), e1000e, an Intel 82574L, or "
                             "usb-net, a USB CDC adapter on an xHCI controller")


def import_virtio_boot():
    """Return the module testing/virtio_boot.py, which reads the lines about an IOMMU."""
    testing = str(Path(__file__).resolve().parents[1])
    if testing not in sys.path:
        sys.path.append(testing)
    import virtio_boot
    return virtio_boot


def put_behind_iommu(iommu, command, out):
    """Return the QEMU command with an IOMMU and with the trace that check_iommu reads.

    A VirtIO device only uses the addresses of the IOMMU with iommu_platform=on,
    and QEMU takes that option only without the legacy interface.
    """
    boot = import_virtio_boot()
    _, machine, unit = IOMMUS[iommu]
    events = boot.VTD_TRACE_EVENTS if iommu == "intel" else boot.SMMU_TRACE_EVENTS
    (out / "events.txt").write_text("\n".join(events) + "\n")
    command = [f"{argument.replace(',disable-legacy=on', '')},disable-legacy=on,iommu_platform=on"
               if argument.startswith("virtio-") else argument for argument in command]
    command[command.index("-machine") + 1] = machine
    # QEMU only puts a unit in front of the devices that come after it.
    first_device = command.index("-device")
    return (command[:first_device] + ["-device", unit] + command[first_device:] +
            ["-trace", f"events={out / 'events.txt'},file={out / 'trace.log'}"])


def check_iommu(iommu, text, trace, qemu_log):
    """Check that the network card did its DMA through the IOMMU.

    text is the guest log, trace the text of QEMU's trace and qemu_log the path of
    QEMU's error output. Return a result dictionary.
    """
    boot = import_virtio_boot()
    events = boot.read_trace_events(trace.splitlines())
    domains, wrong = boot.parse_domain_lines(text)
    if iommu == "intel":
        wrong += boot.check_vtd_unit_started(text)["problems"]
        translations = boot.check_vtd_translations(events, domains)
        counts = translations["translations_by_function"]
        fault_paths = boot.VTD_FAULT_PATHS
        wrong += [f"QEMU: {line}" for line in boot.find_unit_errors(qemu_log)]
    else:
        if boot.IOMMU_UNIT_STARTED.search(text) is None:
            wrong.append("the kernel started no IOMMU unit")
        translations = boot.check_smmu_translations(events, domains)
        counts = translations["translations_by_stream"]
        fault_paths = boot.SMMU_FAULT_PATHS
    wrong += translations["problems"]
    wrong += [f"fault line: {line}" for line in text.splitlines() if any(path in line for path in fault_paths)]

    card = boot.find_requester(events, "virtio-net-pci")
    connected = [(domain["domain"], entry["hardware_id"]) for domain in domains for entry in domain["requesters"]
                 if entry["segment"] == 0 and entry["requester"] == card]
    if card is None:
        wrong.append("the trace has no configuration write to the network card")
    elif len(connected) != 1:
        wrong.append(f"the network card is in {len(connected)} DMA domains, not one")
    translated = counts.get(f"{connected[0][1]:#x}", 0) if connected else 0
    if not translated:
        wrong.append("no translated DMA of the network card")
    return {"card": None if card is None else f"{card:#x}", "domains": [domain for domain, _ in connected],
            "translations": translated, "wrong": wrong}


def qemu_command(args, out, link):
    machine = "virt,gic-version=3" if args.arch == "arm64" else "pc"
    command = [str(args.qemu), "-machine", machine, "-accel", "tcg", "-smp", "4", "-m", "4096",
               "-display", "none", "-monitor", "none", "-net", "none", "-no-reboot",
               "-serial", f"file:{out / 'serial.log'}",
               "-drive", f"if=pflash,format=raw,readonly=on,file={args.firmware.resolve()}",
               "-drive", f"if=pflash,format=raw,file={out / 'vars.fd'}",
               "-drive", f"if=none,id=storage,format=raw,snapshot=on,file={args.disk.resolve()}",
               "-device", "virtio-blk-pci,drive=storage,bootindex=1",
               "-netdev", f"socket,id=net0,udp=127.0.0.1:{link.host_port},"
                          f"localaddr=127.0.0.1:{link.guest_port}"]
    command += NIC_PARENTS.get(args.nic, [])
    command += ["-device", f"{NIC_DEVICES[args.nic]},mac={GUEST_MAC.hex(':')}"]
    if args.arch == "arm64":
        command += ["-cpu", "cortex-a57"]
    return command


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--disk", type=Path, required=True, help="System disk with its EFI partition")
    parser.add_argument("--output", type=Path, required=True, help="Directory for the logs of this run")
    parser.add_argument("--qemu", type=Path, required=True, help="QEMU executable")
    parser.add_argument("--firmware", type=Path, required=True, help="Read-only UEFI code image")
    parser.add_argument("--firmware-vars", type=Path, required=True, help="UEFI variables template")
    parser.add_argument("--arch", choices=["amd64", "arm64"], default="amd64")
    add_nic_argument(parser)
    parser.add_argument("--cable-pull", action="store_true",
                        help="Pull the cable out and plug it in again after the other checks. Needs --nic e1000e, "
                             "whose driver logs the link")
    parser.add_argument("--usb-replug", action="store_true",
                        help="Pull the USB adapter and plug in a new one after the other checks, several times. "
                             "Needs --nic usb-net")
    parser.add_argument("--iommu", choices=list(IOMMUS),
                        help="Put the network card and the disk behind an IOMMU: intel (VT-d on a q35 machine, needs "
                             "--arch amd64) or smmuv3 (needs --arch arm64). Needs --nic virtio")
    parser.add_argument("--timeout", type=int, default=240,
                        help="Seconds to wait for the DHCP exchange and the first ARP reply")
    args = parser.parse_args()
    if args.cable_pull and args.nic != "e1000e":
        parser.error("--cable-pull needs --nic e1000e")
    if args.usb_replug and args.nic != "usb-net":
        parser.error("--usb-replug needs --nic usb-net")
    if args.iommu is not None and (args.nic != "virtio" or args.arch != IOMMUS[args.iommu][0]):
        parser.error(f"--iommu {args.iommu} needs --nic virtio and --arch {IOMMUS[args.iommu][0]}")
    for path in (args.disk, args.qemu, args.firmware, args.firmware_vars):
        if not path.is_file():
            parser.error(f"file not found: {path}")

    # dhcp_server and usb_replug build on the frame helpers and the link of this
    # file, so they are imported here, where they are needed, and not at the top,
    # which would make the modules import each other.
    import dhcp_server
    import usb_replug

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(args.firmware_vars, out / "vars.fd")
    serial = out / "serial.log"
    serial.write_text("")

    link = dhcp_server.Link()
    command = qemu_command(args, out, link)
    streams = {}
    if args.usb_replug:
        command = usb_replug.prepare_command(command)
    if args.iommu is not None:
        command = put_behind_iommu(args.iommu, command, out)
    if args.cable_pull or args.usb_replug:
        command += ["-qmp", "stdio"]
        streams = {"stdin": subprocess.PIPE, "stdout": subprocess.PIPE}
    (out / "command.json").write_text(json.dumps(command, indent=2))
    result = {"arch": args.arch, "configured": False, "arp_reply": False, "pings": [], "udp": [], "tcp": [],
              "failures": []}
    with (out / "qemu.log").open("w") as log:
        process = subprocess.Popen(command, **{"stdout": log, "stderr": log, **streams})
        try:
            monitor = Monitor(process) if streams else None
            deadline = time.monotonic() + args.timeout
            lease = dhcp_server.serve_until_bound(link, deadline)
            result["configured"] = not lease
            result["failures"] += [f"DHCP: {problem}" for problem in lease]
            reply, attempts = None, 0
            if not lease:
                reply, attempts = wait_for_arp_reply(link, deadline)
            result["arp_attempts"] = attempts
            if process.poll() is not None:
                result["failures"].append(f"QEMU exited with status {process.returncode}")
            elif reply is None and not lease:
                result["failures"].append("the guest never answered an ARP request for 10.0.2.15")
            elif reply is not None:
                result["arp_reply"] = True
                if (reply["sender_mac"], reply["sender_ip"]) != (GUEST_MAC, GUEST_IP):
                    result["failures"].append("the ARP reply names the wrong address")
                if (reply["destination"], reply["target_mac"], reply["target_ip"]) != (KNOWN_MAC, KNOWN_MAC, KNOWN_IP):
                    result["failures"].append("the ARP reply is not addressed to the asker")

                for sequence, size in enumerate(ECHO_SIZES, start=1):
                    outcome = ping(link, KNOWN_MAC, KNOWN_IP, sequence, size, answer_arp=False)
                    outcome["from"] = "known host"
                    if outcome["arp_requests"] != 0:
                        outcome["wrong"].append("the guest asked for an address it already knew")
                    result["pings"].append(outcome)

                outcome = ping(link, QUIET_MAC, QUIET_IP, 100, 56, answer_arp=True)
                outcome["from"] = "host without ARP"
                if outcome["arp_requests"] == 0:
                    outcome["wrong"].append("the guest sent no ARP request for the unknown host")
                result["pings"].append(outcome)
                for outcome in result["pings"]:
                    for wrong in outcome["wrong"]:
                        result["failures"].append(f"ping of {outcome['size']} bytes from {outcome['from']}: {wrong}")

                for index, mode in enumerate(["right", "zero", "wrong"]):
                    result["udp"].append(send_to_closed_port(link, mode, index))
                for outcome in result["udp"]:
                    for wrong in outcome["wrong"]:
                        result["failures"].append(f"UDP datagram with a {outcome['checksum']} checksum: {wrong}")

                for index, case in enumerate(TCP_CASES):
                    result["tcp"].append(send_tcp_segment(link, case, index))
                for outcome in result["tcp"]:
                    for wrong in outcome["wrong"]:
                        result["failures"].append(f"TCP {outcome['case']}: {wrong}")

                if args.usb_replug:
                    result["replug"] = usb_replug.exercise(link, monitor, serial)
                if args.cable_pull:
                    result["cable"] = pull_cable(link, monitor, serial)
                    result["failures"] += [f"cable pull: {wrong}" for wrong in result["cable"]["wrong"]]
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

    text = serial.read_text(errors="replace")
    if args.usb_replug and "replug" in result:
        result["failures"] += usb_replug.check(text, result["replug"])
    if args.iommu is not None:
        result["iommu"] = check_iommu(args.iommu, text, (out / "trace.log").read_text(errors="replace"),
                                      out / "qemu.log")
        result["failures"] += [f"IOMMU: {wrong}" for wrong in result["iommu"]["wrong"]]
    result["failures"] += [f"guest log contains '{marker}'" for marker in FAILURES if marker in text]
    result["frames_from_guest"] = len(link.log)
    (out / "results.json").write_text(json.dumps(result, indent=2))
    print(json.dumps(result))
    if result["failures"]:
        print("ping_boot: FAILED", file=sys.stderr)
        return 1
    print("ping_boot: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
