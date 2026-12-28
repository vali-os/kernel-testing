"""Check the TCP frame code and the options of ping_boot.py without QEMU.

ping_boot.py builds the TCP segments it sends to the guest, parses the frames
the guest sends back and checks each reset. This script feeds those functions
frames built by hand: a reset as netd writes it must pass, and a reset with one
field wrong must fail. It also checks the QEMU command that each network device
gives, the checks of --iommu against made-up logs, and the cable pull and the USB
replug (usb_replug.py) against stand-ins for the guest and for QEMU's monitor. Run
from anywhere.
"""
import argparse
from pathlib import Path
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dhcp_server  # noqa: E402  The parts that the USB replug asks the link with.
import ping_boot  # noqa: E402  The functions under test.
import usb_replug  # noqa: E402  The pulls of --usb-replug.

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


def test_nic_option():
    """VirtIO is the default, and only the device of the NIC differs between the two commands."""

    class NoLink:
        host_port = 1
        guest_port = 2

    parser = argparse.ArgumentParser()
    ping_boot.add_nic_argument(parser)
    commands = {}
    for name, options in (("default", []), ("virtio", ["--nic", "virtio"]), ("e1000e", ["--nic", "e1000e"])):
        args = parser.parse_args(options)
        args.arch, args.qemu, args.firmware, args.disk = "amd64", Path("qemu"), Path("code.fd"), Path("disk.img")
        commands[name] = ping_boot.qemu_command(args, Path("out"), NoLink())
    virtio = "virtio-net-pci,netdev=net0,disable-legacy=on,mac=52:54:00:12:34:56"
    check(commands["default"] == commands["virtio"] and virtio in commands["default"], "VirtIO is the default NIC")
    changed = [pair for pair in zip(commands["virtio"], commands["e1000e"]) if pair[0] != pair[1]]
    check(changed == [(virtio, "e1000e,netdev=net0,mac=52:54:00:12:34:56")], "--nic only changes the NIC")
    # usb-net sits on an xHCI controller, which comes in front of it. Nothing else changes.
    args = parser.parse_args(["--nic", "usb-net"])
    args.arch, args.qemu, args.firmware, args.disk = "amd64", Path("qemu"), Path("code.fd"), Path("disk.img")
    usb = ping_boot.qemu_command(args, Path("out"), NoLink())
    check(usb[:-2] == commands["virtio"][:-2] + ["-device", "qemu-xhci,id=usbxhci"] and
          usb[-2:] == ["-device", "usb-net,bus=usbxhci.0,netdev=net0,mac=52:54:00:12:34:56"],
          "--nic usb-net adds an xHCI controller and the USB adapter")
    for module in ("virtio-net", "e1000e", "usb-cdc", "xhci", "usbd"):
        check(f"{module}.dll: Crashed" in ping_boot.FAILURES, f"a crash of {module} fails the run")


def test_iommu_command():
    """--iommu adds the unit in front of every device and changes the two VirtIO devices and the machine."""

    class NoLink:
        host_port = 1
        guest_port = 2

    for iommu, (arch, machine, unit) in ping_boot.IOMMUS.items():
        args = argparse.Namespace(nic="virtio", arch=arch, qemu=Path("qemu"), firmware=Path("code.fd"),
                                  disk=Path("disk.img"))
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory)
            before = ping_boot.qemu_command(args, out, NoLink())
            command = ping_boot.put_behind_iommu(iommu, list(before), out)
            events = (out / "events.txt").read_text().split()
        first = before.index("-device")
        expected = before[:first] + ["-device", unit] + before[first:]
        expected[expected.index("-machine") + 1] = machine
        expected = [{"virtio-blk-pci,drive=storage,bootindex=1":
                         "virtio-blk-pci,drive=storage,bootindex=1,disable-legacy=on,iommu_platform=on",
                     "virtio-net-pci,netdev=net0,disable-legacy=on,mac=52:54:00:12:34:56":
                         "virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56,disable-legacy=on,iommu_platform=on"}
                    .get(argument, argument) for argument in expected]
        check(command[:-2] == expected, f"--iommu {iommu}: {command}")
        check(command[-2] == "-trace" and command[-1].startswith("events="), f"--iommu {iommu}: the trace")
        check("pci_cfg_write" in events, f"--iommu {iommu}: the trace names the network card")


# What a guest logs with its disk (requester 0x10) and its network card (0x18) behind an IOMMU, and QEMU's trace.
IOMMU_LOG = """\
__LogUnit: VT-d unit at fed90000, segment 0, is waiting to be started as IOMMU unit 0
__StartWaitingUnits: IOMMU unit 0 started
__RunWorker: the IOMMU fault worker polls the started units
__LogCreatedDomain: domain 1 of manager 9 on IOMMU unit 0A: device addresses 0x100000-0xffffffffffff, limit \
0xffffffffffff, requesters 1, devices 1, windows 4
__LogCreatedDomain: domain 1 requester 0:0010 has hardware ID 0x10
__LogCreatedDomain: domain 1 serves device 4
__LogCreatedDomain: domain 2 of manager 9 on IOMMU unit 0A: device addresses 0x100000-0xffffffffffff, limit \
0xffffffffffff, requesters 1, devices 1, windows 4
__LogCreatedDomain: domain 2 requester 0:0018 has hardware ID 0x18
__LogCreatedDomain: domain 2 serves device 5
"""
IOMMU_TRACES = {"intel": """\
pci_cfg_write virtio-blk-pci 00:02.0 @0x4 <- 0x6
pci_cfg_write virtio-net-pci 00:03.0 @0x4 <- 0x6
vtd_inv_desc_cc_devices context invalidate devices sid 0x10 fmask 0x0
vtd_inv_desc_cc_devices context invalidate devices sid 0x18 fmask 0x0
vtd_dmar_translate dev 00:02.00 iova 0x101000 -> gpa 0x7c001000 mask 0xfff
vtd_dmar_translate dev 00:03.00 iova 0x102000 -> gpa 0x7c002000 mask 0xfff
""", "smmuv3": """\
pci_cfg_write virtio-blk-pci 00:02.0 @0x4 <- 0x6
pci_cfg_write virtio-net-pci 00:03.0 @0x4 <- 0x6
smmuv3_cmdq_cfgi_ste streamid= 0x10
smmuv3_cmdq_cfgi_ste streamid= 0x18
smmuv3_translate_success region sid=0x10 iova=0x101000 translated=0x7c001000 perm=0x3 stage=2
smmuv3_translate_success region sid=0x18 iova=0x102000 translated=0x7c002000 perm=0x3 stage=2
"""}


def test_iommu_check():
    """check_iommu accepts a card that uses its domain, and names each thing that goes wrong."""
    card_domain = IOMMU_LOG[IOMMU_LOG.index("__LogCreatedDomain: domain 2 of"):]
    with tempfile.TemporaryDirectory() as directory:
        qemu_log = Path(directory) / "qemu.log"
        for iommu, trace in IOMMU_TRACES.items():
            lines = trace.splitlines(keepends=True)
            cases = [("a good run", IOMMU_LOG, trace, "", None),
                     ("no unit", IOMMU_LOG.replace("unit 0 started", "unit 0 failed"), trace, "", "unit"),
                     ("no domain", IOMMU_LOG.replace(card_domain, ""), "".join(lines[:3] + lines[4:5]), "",
                      "is in 0 DMA domains"),
                     ("no DMA", IOMMU_LOG, "".join(lines[:-1]), "", "no translated DMA of the network card"),
                     ("untranslated DMA", IOMMU_LOG, trace.replace("0x7c002000", "0x102000"), "",
                      "equal to the translated address"),
                     ("no card", IOMMU_LOG, trace.replace("virtio-net-pci", "e1000e"), "",
                      "no configuration write to the network card"),
                     ("a fault", IOMMU_LOG + "DMAManagerReportFault: refused\n", trace, "", "fault line")]
            if iommu == "intel":
                cases.append(("a QEMU error", IOMMU_LOG, trace, "qemu: vtd_iova_to_sspte: detected\n", "QEMU: "))
            for name, text, events, errors, message in cases:
                qemu_log.write_text(errors)
                result = ping_boot.check_iommu(iommu, text, events, qemu_log)
                if message is None:
                    check(result == {"card": "0x18", "domains": [2], "translations": 1, "wrong": []},
                          f"--iommu {iommu}, {name}: {result}")
                else:
                    check(any(message in wrong for wrong in result["wrong"]), f"--iommu {iommu}, {name}: {result}")


class FakeGuest:
    """A guest for pull_cable: the link, the monitor and the serial log in one object.

    It answers two echo requests of a burst and every later request, and logs
    the changes of its link. fault names the one thing it does wrong.
    """

    def __init__(self, fault=None):
        self.fault = fault
        self.up = True
        self.frames = []
        self.waiting = []
        self.log = "link up"
        self.commands = []

    def send(self, frame):
        identifier, sequence = struct.unpack("!HH", frame[38:42])
        reply = {"kind": "icmp", "type": 0, "code": 0, "destination": frame[6:12], "source_ip": ping_boot.GUEST_IP,
                 "destination_ip": frame[26:30], "header_ok": True, "message_ok": True, "identifier": identifier,
                 "sequence": sequence, "data": frame[42:14 + struct.unpack("!H", frame[16:18])[0]],
                 "frame_length": 98}
        in_burst = ping_boot.is_burst_reply(reply)
        if in_burst and len(self.frames) == 2:
            self.waiting.append(reply)
        elif in_burst or self.fault != "dead":
            self.frames.append(reply)

    def receive(self, timeout):
        return self.frames.pop(0) if self.frames else None

    def wait_for(self, predicate, timeout):
        while self.frames:
            frame = self.frames.pop(0)
            if predicate(frame):
                return frame
        return None

    def command(self, execute, name, up):
        self.commands.append((execute, name, up))
        self.up = up
        if up:
            self.log += "" if self.fault == "up not logged" else "\nlink up"
            self.log += "\nno TX progress" if self.fault == "stalled" else ""
            self.frames += self.waiting if self.fault == "kept frames" else []
        else:
            self.log += "" if self.fault == "down not logged" else "\nlink down"

    def read_text(self, errors):
        # A frame that comes after the change was logged came without a cable.
        if self.fault == "leak" and not self.up:
            self.frames = [{"kind": "arp"}]
        return self.log


def test_cable_pull():
    """pull_cable accepts a guest that follows the link, and names each thing that goes wrong."""
    timeouts = ping_boot.LINK_LOG_TIMEOUT, ping_boot.time.monotonic
    ping_boot.LINK_LOG_TIMEOUT = 0
    expected = {None: "", "kept frames": "", "down not logged": "went down", "up not logged": "came back",
                "leak": "while the cable was out", "stalled": "stalled transmit", "dead": "no reply"}
    # A dead guest is waited for by the clock, which runs fast here.
    clock = iter(range(1, 10 ** 9))
    ping_boot.time.monotonic = lambda: next(clock)
    try:
        for fault, message in expected.items():
            guest = FakeGuest(fault)
            outcome = ping_boot.pull_cable(guest, guest, guest)
            check(guest.commands == [("set_link", "net0", False), ("set_link", "net0", True)],
                  f"cable pull ({fault}): the cable goes out and in")
            check(outcome["replies_before"] == 2, f"cable pull ({fault}): two replies before the pull")
            kept = ping_boot.CABLE_BURST - 2 if fault == "kept frames" else 0
            check(outcome["late_replies"] == kept, f"cable pull ({fault}): late replies")
            check(len(outcome["pings"]) == 2, f"cable pull ({fault}): two pings afterwards")
            if message:
                check(outcome["wrong"] and all(message in wrong for wrong in outcome["wrong"]),
                      f"cable pull ({fault}): reported as {outcome['wrong']}")
            else:
                check(outcome["wrong"] == [], f"cable pull ({fault}): {outcome['wrong']}")
    finally:
        ping_boot.LINK_LOG_TIMEOUT, ping_boot.time.monotonic = timeouts


class FakeReplugGuest:
    """A log, a QMP monitor and a link for the pulls of usb_replug.py. A fault changes what the guest does."""

    FIRST_DEVICE = 19

    def __init__(self, fault=None):
        self.fault = fault
        self.text = ""
        self.device = self.FIRST_DEVICE
        self.instance = 1
        self.pulls = 0
        self.present = True
        self.commands = []
        self.dhcp = []
        self.say("debug", f"[usb] [0:4] full-speed device 0525:a4a2 class 02 at address 1, registered as device "
                          f"{self.device}")
        self.say("debug", f"netadapter device={self.device} port=0 is running: instance=1 mac=52 mtu=1500")
        self.say("warn", "an old warning from before the first pull")

    def say(self, level, line):
        self.text += f"000001234 [{level}-0-12] {line}\n"

    def read_text(self, errors):
        return self.text

    def command(self, execute, **arguments):
        self.commands.append((execute, arguments["id"]))
        if execute == "device_add":
            check(arguments["netdev"] == "net0" and arguments["mac"] == "52:54:00:12:34:56",
                  "replug: the new adapter has the link and the address of the old one")
            self.plug()
        else:
            self.pull()

    def pull(self):
        self.pulls += 1
        device, fault = self.device, self.fault if self.pulls == 2 else None
        self.present = False
        self.say("warn", "NET-RUNTIME: worker latency: 3 of 4 passes over 50000 ns")
        if fault == "fault":
            self.say("error", f"NET-ADAPTER: device {device} port 0: the driver reported fault 3 in operation 0, "
                              "batch 0, closing the session")
        status = 8 if fault == "driver keeps it" else 0
        left = 21 if fault == "device left" else 20
        lines = [f"USB CDC {device}: the device is gone, the driver let it go",
                 f"DmDeviceUnregister: device {device} is removed: driver 7 answered {status}, bus stopped, "
                 f"{left} devices left"]
        if fault == "wrong order":
            lines.reverse()
        for line in lines:
            self.say("debug", line)
        if fault != "netd keeps it":
            self.say("debug", f"netadapter device={device} port=0 was removed: instance={self.instance}")
        self.say("debug", f"NET-DHCP: device {device} port 0 lost the address 10.0.2.15/24: the interface was removed")
        self.say("debug", f"[usb] [0:4] device {device} at address 1 removed, detach status 0, deviced status {status}")
        if fault == "old one again":
            self.say("debug", f"netadapter device={device} port=0 is running again: instance={self.instance} mac=52")
        if fault == "warning":
            self.say("warn", "netadapter device=19 port=0 state=11 error=3")

    def plug(self):
        fault = self.fault if self.pulls == 2 else None
        self.present = True
        self.device += 1
        self.instance += 1
        self.say("debug", f"[usb] [0:4] full-speed device 0525:a4a2 class 02 at address 1, registered as device "
                          f"{self.device}")
        if fault == "full table":
            self.say("error", f"__DiscoverPort: no free slots device={self.device} port=0")
            return
        self.say("debug", f"netadapter device={self.device} port=0 is running: instance={self.instance} mac=52")


def test_usb_replug():
    """The pulls of --usb-replug against a fake guest, good and with one fault in the second pull."""
    expected = {None: "", "driver keeps it": "answer 8", "device left": "21 devices left",
                "wrong order": "wrong order", "netd keeps it": "netd removed the instances []",
                "fault": "the driver reported fault 3", "old one again": "ran the old adapter again",
                "warning": "unexpected line: netadapter device=19",
                "full table": "netd did not run the new adapter"}
    saved = (usb_replug.wait_for, usb_replug.time.sleep, dhcp_server.ask_address, dhcp_server.serve_until_bound,
             ping_boot.ping)
    # The fake guest has logged everything when a command returns, so one look is enough.
    usb_replug.wait_for = lambda serial, pattern, start, timeout: saved[0](serial, pattern, start, 0)
    usb_replug.time.sleep = lambda seconds: None
    dhcp_server.ask_address = lambda link, timeout: link.present
    dhcp_server.serve_until_bound = lambda link, deadline: []
    ping_boot.ping = lambda *arguments, **options: {"wrong": []}
    try:
        for fault, message in expected.items():
            guest = FakeReplugGuest(fault)
            steps = usb_replug.exercise(guest, guest, guest)
            failures = usb_replug.check(guest.text, steps)
            if message:
                check(any(message in failure for failure in failures), f"replug ({fault}): reported as {failures}")
                continue
            check(failures == [], f"replug: {failures}")
            check(len(steps) == 18 and guest.commands[:4] == [("device_del", "usbnet"), ("device_add", "usbnet1"),
                                                              ("device_del", "usbnet1"), ("device_add", "usbnet2")],
                  "replug: 18 pulls, each of the adapter that was plugged in last")
        # netd only traces a link report that comes before the port has a session. Any drop that it warns about fails
        # the run.
        dropped = "NET-ADAPTER: device 21 port 0: event {} for session 3 generation 7 was dropped, the port has {}"
        for event, port, allowed in ((9, "session 0 generation 0", False), (8, "session 0 generation 0", False),
                                     (19, "session 0 generation 0", False), (9, "session 2 generation 7", False),
                                     (9, "session 0 generation 7", False), (9, "session 2 generation 0", False)):
            guest = FakeReplugGuest()
            steps = usb_replug.exercise(guest, guest, guest)
            line = dropped.format(event, port)
            guest.say("warn", line)
            check(usb_replug.check(guest.text, steps) == ([] if allowed else [f"unexpected line: {line}"]),
                  f"replug: a dropped event {event} while the port has {port}")
        # A guest that still answers after the first pull.
        guest = FakeReplugGuest()
        dhcp_server.ask_address = lambda link, timeout: True
        failures = usb_replug.check(guest.text, usb_replug.exercise(guest, guest, guest))
        check(any("without an adapter" in failure for failure in failures), "replug: a guest that is not silent")
    finally:
        (usb_replug.wait_for, usb_replug.time.sleep, dhcp_server.ask_address, dhcp_server.serve_until_bound,
         ping_boot.ping) = saved

    command = usb_replug.prepare_command(["qemu", "-machine", "pc", "-device", "usb-net,bus=usbxhci.0,netdev=net0"])
    check(command == ["qemu", "-machine", "q35", "-device", "usb-net,id=usbnet,bus=usbxhci.0,netdev=net0"],
          "replug: the adapter gets an ID and AMD64 a q35 machine")
    command = usb_replug.prepare_command(["qemu", "-machine", "virt,gic-version=3", "-device", "usb-net,netdev=net0"])
    check(command[2] == "virt,gic-version=3", "replug: the AArch64 machine stays")


def main():
    test_expected_reset()
    test_sent_segment()
    test_good_resets()
    test_bad_resets()
    test_other_frames()
    test_nic_option()
    test_iommu_command()
    test_iommu_check()
    test_cable_pull()
    test_usb_replug()
    if FAILURES:
        for failure in FAILURES:
            print(f"ping_boot_test: {failure}", file=sys.stderr)
        print("ping_boot_test: FAILED", file=sys.stderr)
        return 1
    print("ping_boot_test: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
