"""Boot Vali in QEMU and ping it over a virtual Ethernet link.

The guest needs netd built with VALI_NET_STATIC_IPV4_TEST, which gives its
first network interface the address 10.0.2.15/24. QEMU carries the frames of
the guest's VirtIO network device over UDP on the loopback interface, one
Ethernet frame per datagram. This script is the only other host on that link.
It needs no root rights and no host network setup.

The script checks three things:
  1. The guest answers an ARP request for its address.
  2. The guest answers ICMP echo requests ("ping") of several sizes from a
     host whose link address it learned from that ARP request.
  3. The guest asks for the link address of a host it has not heard from, and
     answers the echo request of that host once the script replies.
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
ECHO_SIZES = [0, 1, 56, 600, 1472]
FAILURES = ["FATAL EXCEPTION OCCURRED", "DebugPanic(", "netd.dll: Crashed", "virtio-net.dll: Crashed"]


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
        if header[0] != 0x45 or header[9] != 1 or 14 + total > len(frame) or total < 28:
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
    link.send(echo_frame(sender_mac, sender_ip, 0x5641, sequence, data))
    arp_requests = 0
    deadline = time.monotonic() + 5.0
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
            return {"size": size, "replied": True, "wrong": wrong, "arp_requests": arp_requests}
    return {"size": size, "replied": False, "wrong": ["no reply"], "arp_requests": arp_requests}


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
                          f"localaddr=127.0.0.1:{link.guest_port}",
               "-device", f"virtio-net-pci,netdev=net0,disable-legacy=on,mac={GUEST_MAC.hex(':')}"]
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
    parser.add_argument("--timeout", type=int, default=240, help="Seconds to wait for the first ARP reply")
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
    command = qemu_command(args, out, link)
    (out / "command.json").write_text(json.dumps(command, indent=2))
    result = {"arch": args.arch, "arp_reply": False, "pings": [], "failures": []}
    with (out / "qemu.log").open("w") as log:
        process = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            reply, attempts = wait_for_arp_reply(link, time.monotonic() + args.timeout)
            result["arp_attempts"] = attempts
            if process.poll() is not None:
                result["failures"].append(f"QEMU exited with status {process.returncode}")
            elif reply is None:
                result["failures"].append("the guest never answered an ARP request for 10.0.2.15")
            else:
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
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

    text = serial.read_text(errors="replace")
    result["configured"] = "NETTEST STATIC IPV4: device" in text and "has 10.0.2.15/24" in text
    if not result["configured"]:
        result["failures"].append("the guest did not report the fixed address "
                                  "(is netd built with VALI_NET_STATIC_IPV4_TEST?)")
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
