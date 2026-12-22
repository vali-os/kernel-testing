"""Check the TCP frame code of ping_boot.py without QEMU.

ping_boot.py builds the TCP segments it sends to the guest, parses the frames
the guest sends back and checks each reset. This script feeds those functions
frames built by hand: a reset as netd writes it must pass, and a reset with one
field wrong must fail. Run from anywhere.
"""
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ping_boot  # noqa: E402  The functions under test.

SOURCE_PORT = 41000
FAILURES = []


def check(condition, message):
    if not condition:
        FAILURES.append(message)


def guest_frame(segment, protocol=ping_boot.IP_PROTOCOL_TCP, source_ip=ping_boot.GUEST_IP,
                destination_ip=ping_boot.KNOWN_IP, fix_checksum=True):
    """Return an Ethernet frame from the guest to the known host that holds segment.

    With fix_checksum the TCP checksum field is filled in, otherwise it is left
    as segment has it.
    """
    if fix_checksum:
        segment = segment[:16] + b"\x00\x00" + segment[18:]
        pseudo_header = source_ip + destination_ip + struct.pack("!BBH", 0, protocol, len(segment))
        segment = segment[:16] + struct.pack("!H", ping_boot.checksum(pseudo_header + segment)) + segment[18:]
    header = struct.pack("!BBHHHBBH", 0x45, 0, 20 + len(segment), 1, 0, 64, protocol, 0)
    header += source_ip + destination_ip
    header = header[:10] + struct.pack("!H", ping_boot.checksum(header)) + header[12:]
    return ping_boot.pad(ping_boot.KNOWN_MAC + ping_boot.GUEST_MAC + struct.pack("!H", ping_boot.ETHERTYPE_IPV4) +
                         header + segment)


def reset_segment(source_port, destination_port, sequence, acknowledgment, flags, data_offset=5, window=0,
                  text=b""):
    """Return a TCP segment with a zero checksum field, as the guest would send it before the sum."""
    return struct.pack("!HHIIBBHHH", source_port, destination_port, sequence, acknowledgment,
                       data_offset << 4, flags, window, 0, 0) + b"\x00" * (4 * (data_offset - 5)) + text


def wrong_of(frame, sequence, acknowledgment, flags, port=ping_boot.CLOSED_PORT):
    """Parse frame and return what check_reset finds wrong with it."""
    reply = ping_boot.parse(frame)
    if reply is None or reply["kind"] != "tcp":
        return ["not parsed as TCP"]
    return ping_boot.check_reset(reply, SOURCE_PORT, port, sequence, acknowledgment, flags)


def test_expected_reset():
    syn = ping_boot.TCP_SYN
    ack = ping_boot.TCP_ACK
    rst = ping_boot.TCP_RST
    check(ping_boot.expected_reset(syn, 100, 0, 0) == (0, 101, rst | ack), "SYN: ACK = S+1")
    check(ping_boot.expected_reset(syn, 100, 0, 4) == (0, 105, rst | ack), "SYN with text: ACK = S+5")
    check(ping_boot.expected_reset(syn, 0xFFFFFFFE, 0, 4) == (0, 3, rst | ack), "SYN: ACK wraps")
    check(ping_boot.expected_reset(ack, 100, 777, 0) == (777, 0, rst), "ACK: SEQ = SEG.ACK")
    check(ping_boot.expected_reset(ping_boot.TCP_FIN | ack, 100, 777, 0) == (777, 0, rst), "FIN|ACK: SEQ = SEG.ACK")
    check(ping_boot.expected_reset(ping_boot.TCP_FIN, 100, 0, 0) == (0, 101, rst | ack), "FIN: ACK = S+1")
    check(ping_boot.expected_reset(rst, 100, 0, 0) is None, "RST: no answer")


def test_sent_segment():
    """The segments the script sends have a right checksum, or a wrong one that is not 0xFFFF for 0."""
    for mode in ("right", "wrong"):
        packet = ping_boot.tcp_packet(ping_boot.KNOWN_IP, SOURCE_PORT, ping_boot.CLOSED_PORT, 0x12345678, 0,
                                      ping_boot.TCP_SYN, b"vali", mode, 7)
        header, segment = packet[:20], packet[20:]
        check(ping_boot.checksum(header) == 0, f"{mode}: IPv4 header checksum")
        check(header[9] == ping_boot.IP_PROTOCOL_TCP, f"{mode}: protocol 6")
        pseudo_header = ping_boot.KNOWN_IP + ping_boot.GUEST_IP + struct.pack("!BBH", 0, 6, len(segment))
        value = ping_boot.checksum(pseudo_header + segment)
        check((value == 0) == (mode == "right"), f"{mode}: TCP checksum")
        check(segment[12] == 0x50 and segment[13] == ping_boot.TCP_SYN and segment[20:] == b"vali",
              f"{mode}: header and text")


def test_good_resets():
    rst = ping_boot.TCP_RST
    ack = ping_boot.TCP_ACK
    frame = guest_frame(reset_segment(ping_boot.CLOSED_PORT, SOURCE_PORT, 0, 0x12345679, rst | ack))
    check(wrong_of(frame, 0, 0x12345679, rst | ack) == [], "a good RST,ACK passes")
    frame = guest_frame(reset_segment(ping_boot.CLOSED_PORT, SOURCE_PORT, 0xA0B0C0D0, 0, rst))
    check(wrong_of(frame, 0xA0B0C0D0, 0, rst) == [], "a good RST passes")
    frame = guest_frame(reset_segment(ping_boot.UDP_OPEN_PORT, SOURCE_PORT, 0, 1, rst | ack))
    check(wrong_of(frame, 0, 1, rst | ack, port=ping_boot.UDP_OPEN_PORT) == [], "a good RST,ACK from 68 passes")
    # The padding of a short frame is not part of the segment.
    check(len(frame) == 60 and ping_boot.parse(frame)["segment"] == frame[34:54], "the padding is cut off")


def test_bad_resets():
    rst = ping_boot.TCP_RST
    ack = ping_boot.TCP_ACK
    port = ping_boot.CLOSED_PORT
    good = reset_segment(port, SOURCE_PORT, 0, 101, rst | ack)
    cases = {
        "wrong sequence number": guest_frame(reset_segment(port, SOURCE_PORT, 1, 101, rst | ack)),
        "wrong acknowledgment number": guest_frame(reset_segment(port, SOURCE_PORT, 0, 100, rst | ack)),
        "ACK flag missing": guest_frame(reset_segment(port, SOURCE_PORT, 0, 101, rst)),
        "RST flag missing": guest_frame(reset_segment(port, SOURCE_PORT, 0, 101, ack)),
        "SYN flag added": guest_frame(reset_segment(port, SOURCE_PORT, 0, 101, rst | ack | ping_boot.TCP_SYN)),
        "wrong TCP checksum": guest_frame(good[:16] + b"\x12\x34" + good[18:], fix_checksum=False),
        "ports not swapped": guest_frame(reset_segment(SOURCE_PORT, port, 0, 101, rst | ack)),
        "wrong source port": guest_frame(reset_segment(port + 1, SOURCE_PORT, 0, 101, rst | ack)),
        "wrong destination port": guest_frame(reset_segment(port, SOURCE_PORT + 1, 0, 101, rst | ack)),
        "data offset 6": guest_frame(reset_segment(port, SOURCE_PORT, 0, 101, rst | ack, data_offset=6)),
        "text in the reset": guest_frame(reset_segment(port, SOURCE_PORT, 0, 101, rst | ack, text=b"x")),
        "nonzero window": guest_frame(reset_segment(port, SOURCE_PORT, 0, 101, rst | ack, window=1)),
        "wrong IPv4 source": guest_frame(good, source_ip=bytes([10, 0, 2, 16])),
        "wrong IPv4 destination": guest_frame(good, destination_ip=bytes([10, 0, 2, 3])),
    }
    for name, frame in cases.items():
        check(wrong_of(frame, 0, 101, rst | ack) != [], f"a reset with {name} fails")

    # A frame to another link address, and one with a broken IPv4 header.
    frame = guest_frame(good)
    check(wrong_of(ping_boot.QUIET_MAC + frame[6:], 0, 101, rst | ack) != [], "a reset to another host fails")
    broken = bytearray(frame)
    broken[14 + 8] = 63
    check(wrong_of(bytes(broken), 0, 101, rst | ack) != [], "a reset with a wrong IPv4 header checksum fails")


def test_other_frames():
    """parse still reads ICMP, and leaves a short TCP segment and other protocols out."""
    frame = guest_frame(reset_segment(ping_boot.CLOSED_PORT, SOURCE_PORT, 0, 1, ping_boot.TCP_RST))
    short = bytearray(frame[:14 + 20 + 12])
    short[14 + 2:14 + 4] = struct.pack("!H", 32)
    check(ping_boot.parse(bytes(short)) is None, "a TCP segment shorter than its header is not parsed")
    udp = guest_frame(b"\x00" * 8, protocol=ping_boot.IP_PROTOCOL_UDP, fix_checksum=False)
    check(ping_boot.parse(udp) is None, "UDP is not parsed by ping_boot")
    message = struct.pack("!BBHHH", 0, 0, 0, 0x5641, 1) + b"data"
    message = message[:2] + struct.pack("!H", ping_boot.checksum(message)) + message[4:]
    icmp = ping_boot.parse(guest_frame(message, protocol=ping_boot.IP_PROTOCOL_ICMP, fix_checksum=False))
    check(icmp is not None and icmp["kind"] == "icmp" and icmp["message_ok"] and icmp["sequence"] == 1,
          "an echo reply is still parsed")
    from_host = ping_boot.pad(ping_boot.GUEST_MAC + ping_boot.KNOWN_MAC +
                              struct.pack("!H", ping_boot.ETHERTYPE_IPV4) +
                              ping_boot.tcp_packet(ping_boot.KNOWN_IP, SOURCE_PORT, 9, 1, 0, ping_boot.TCP_SYN,
                                                   b"", "right", 1))
    check(ping_boot.parse(from_host) is None, "a frame that the guest did not send is not parsed")


def main():
    test_expected_reset()
    test_sent_segment()
    test_good_resets()
    test_bad_resets()
    test_other_frames()
    if FAILURES:
        for failure in FAILURES:
            print(f"ping_boot_test: {failure}", file=sys.stderr)
        print("ping_boot_test: FAILED", file=sys.stderr)
        return 1
    print("ping_boot_test: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
