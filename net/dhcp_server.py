"""A DHCP server for the QEMU network runners (RFC 2131 and RFC 2132).

The runners in testing/net are the only other host on the link of the guest:
QEMU carries the guest's Ethernet frames over UDP on the loopback interface
(see ping_boot.py). This module lets a runner answer the DHCP client of netd.
It reads the DISCOVER and REQUEST messages of the guest and writes OFFER, ACK
and NAK messages from the server 10.0.2.2, which is the known host of
ping_boot.py.

Link is the link of ping_boot.py. It also reads DHCP messages, keeps them in
a queue with the time they arrived, and answers ARP requests for the server,
so a check that waits for one kind of frame never loses a DHCP message that
comes in between. serve_until_bound() runs one exchange from a DISCOVER to an
ACK, for a runner that only needs the guest to have its address.
"""
import struct
import time
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ping_boot  # noqa: E402  The frame helpers and the link of the ping test.

SERVER_MAC = ping_boot.KNOWN_MAC
SERVER_IP = ping_boot.KNOWN_IP
GUEST_MAC = ping_boot.GUEST_MAC
GUEST_IP = ping_boot.GUEST_IP
BROADCAST_IP = b"\xff" * 4
UNSPECIFIED_IP = b"\x00" * 4
SUBNET_MASK = bytes([255, 255, 255, 0])
DNS_SERVER = bytes([10, 0, 2, 3])

SERVER_PORT = 67
CLIENT_PORT = 68

# Message types of option 53.
DISCOVER = 1
OFFER = 2
REQUEST = 3
ACK = 5
NAK = 6
TYPE_NAMES = {1: "DISCOVER", 2: "OFFER", 3: "REQUEST", 4: "DECLINE", 5: "ACK", 6: "NAK", 7: "RELEASE", 8: "INFORM"}

# Options (RFC 2132).
OPTION_SUBNET_MASK = 1
OPTION_ROUTER = 3
OPTION_DNS_SERVER = 6
OPTION_REQUESTED = 50
OPTION_LEASE_TIME = 51
OPTION_MESSAGE_TYPE = 53
OPTION_SERVER = 54
OPTION_PARAMETERS = 55
OPTION_RENEWAL_TIME = 58
OPTION_REBINDING_TIME = 59

COOKIE = bytes([99, 130, 83, 99])
FLAG_BROADCAST = 0x8000
# The fixed fields end at 236, the cookie follows, and the options start at 240.
OPTIONS_OFFSET = 240
# The messages of netd are 300 bytes (RFC 1542 section 2.1).
CLIENT_MESSAGE_SIZE = 300
# The options the client of netd asks for.
CLIENT_PARAMETERS = bytes([OPTION_SUBNET_MASK, OPTION_ROUTER, OPTION_DNS_SERVER, OPTION_LEASE_TIME,
                           OPTION_SERVER, OPTION_RENEWAL_TIME, OPTION_REBINDING_TIME])


def address(raw):
    """Return four address bytes as text."""
    return ".".join(str(byte) for byte in raw)


def read_options(raw):
    """Return the options of a message as {code: value} and whether they end with the end option."""
    options = {}
    position = 0
    while position < len(raw):
        code = raw[position]
        if code == 0:
            position += 1
            continue
        if code == 255:
            return options, True
        if position + 2 > len(raw) or position + 2 + raw[position + 1] > len(raw):
            return options, False
        options[code] = raw[position + 2:position + 2 + raw[position + 1]]
        position += 2 + raw[position + 1]
    return options, False


def parse_dhcp(frame):
    """Describe a DHCP message from the guest (UDP 68 to 67) as a dictionary, or None."""
    if len(frame) < 42 or frame[6:12] != GUEST_MAC:
        return None
    if struct.unpack("!H", frame[12:14])[0] != ping_boot.ETHERTYPE_IPV4:
        return None
    header = frame[14:34]
    total = struct.unpack("!H", header[2:4])[0]
    if header[0] != 0x45 or header[9] != ping_boot.IP_PROTOCOL_UDP or total < 28 or 14 + total > len(frame):
        return None
    segment = frame[34:14 + total]
    source_port, destination_port, length, value = struct.unpack("!HHHH", segment[:8])
    if source_port != CLIENT_PORT or destination_port != SERVER_PORT:
        return None
    message = segment[8:]
    pseudo_header = header[12:16] + header[16:20] + struct.pack("!BBH", 0, ping_boot.IP_PROTOCOL_UDP, len(segment))
    parsed = {"kind": "dhcp", "destination": frame[0:6], "source_ip": header[12:16],
              "destination_ip": header[16:20], "ttl": header[8], "header_ok": ping_boot.checksum(header) == 0,
              "length_ok": length == len(segment),
              "checksum_ok": value != 0 and ping_boot.checksum(pseudo_header + segment) == 0,
              "size": len(message), "type": None, "options": {}, "end_ok": False}
    if len(message) < OPTIONS_OFFSET:
        return parsed
    parsed.update({"op": message[0], "htype": message[1], "hlen": message[2], "hops": message[3],
                   "xid": struct.unpack("!I", message[4:8])[0], "secs": struct.unpack("!H", message[8:10])[0],
                   "flags": struct.unpack("!H", message[10:12])[0], "ciaddr": message[12:16],
                   "yiaddr": message[16:20], "siaddr": message[20:24], "giaddr": message[24:28],
                   "chaddr": message[28:44], "rest": message[44:236], "cookie": message[236:240]})
    parsed["options"], parsed["end_ok"] = read_options(message[OPTIONS_OFFSET:])
    value = parsed["options"].get(OPTION_MESSAGE_TYPE)
    parsed["type"] = value[0] if value is not None and len(value) == 1 else None
    return parsed


def describe(message):
    """Name a DHCP message for a failure line."""
    name = TYPE_NAMES.get(message["type"], f"message of type {message['type']}")
    return f"{name} from {address(message['source_ip'])} to {address(message['destination_ip'])}"


def check_client_message(message, message_type, xid=None, broadcast_flag=True, client_ip=UNSPECIFIED_IP,
                         link_destination=ping_boot.BROADCAST, destination_ip=BROADCAST_IP):
    """Return the list of things that are wrong with a DHCP message of the guest.

    client_ip is the address the guest sends from and names in ciaddr.
    """
    wrong = []
    if message["destination"] != link_destination:
        wrong.append(f"sent to link address {message['destination'].hex(':')}")
    if message["source_ip"] != client_ip or message["destination_ip"] != destination_ip:
        wrong.append(f"sent from {address(message['source_ip'])} to {address(message['destination_ip'])}")
    if not message["header_ok"]:
        wrong.append("wrong IPv4 header checksum")
    if not message["length_ok"] or not message["checksum_ok"]:
        wrong.append("wrong UDP length or checksum")
    if message["size"] != CLIENT_MESSAGE_SIZE:
        wrong.append(f"{message['size']} bytes instead of {CLIENT_MESSAGE_SIZE}")
    if message["size"] < OPTIONS_OFFSET:
        return wrong + ["too short for the options"]
    if (message["op"], message["htype"], message["hlen"], message["hops"]) != (1, 1, 6, 0):
        wrong.append("op, htype, hlen or hops is wrong")
    if message["cookie"] != COOKIE:
        wrong.append("no magic cookie")
    if not message["end_ok"]:
        wrong.append("the options do not end with the end option")
    if message["type"] != message_type:
        wrong.append(f"type {message['type']} instead of {message_type}")
    if xid is not None and message["xid"] != xid:
        wrong.append(f"transaction ID {message['xid']:#x} instead of {xid:#x}")
    if (message["flags"] == FLAG_BROADCAST) != broadcast_flag or message["flags"] & ~FLAG_BROADCAST:
        wrong.append(f"flags {message['flags']:#06x}")
    if message["ciaddr"] != client_ip:
        wrong.append(f"ciaddr {address(message['ciaddr'])}")
    if message["yiaddr"] + message["siaddr"] + message["giaddr"] != b"\x00" * 12:
        wrong.append("yiaddr, siaddr or giaddr is not zero")
    if message["chaddr"] != GUEST_MAC + b"\x00" * 10 or message["rest"] != b"\x00" * 192:
        wrong.append("chaddr is not the link address of the guest, or sname and file are not empty")
    if message["options"].get(OPTION_PARAMETERS) != CLIENT_PARAMETERS:
        wrong.append("the parameter request list (option 55) is wrong")
    return wrong


def reply_frame(request, message_type, your_ip=GUEST_IP, lease=None, renew=None, rebind=None,
                router=SERVER_IP, destination_ip=BROADCAST_IP):
    """Return the frame of a reply of the server to a message of the guest.

    The reply carries the transaction ID and chaddr of the request. OFFER and
    ACK carry your_ip, the subnet mask, the router (None leaves it out), the
    DNS server and the times in seconds (None leaves T1 and T2 out). A NAK
    carries only the type and the server. destination_ip is 255.255.255.255,
    which the client asks for with its BROADCAST flag, or an address the
    guest has, which then also gets its link address.
    """
    options = struct.pack("!BBB", OPTION_MESSAGE_TYPE, 1, message_type)
    options += struct.pack("!BB", OPTION_SERVER, 4) + SERVER_IP
    if message_type != NAK:
        options += struct.pack("!BB", OPTION_SUBNET_MASK, 4) + SUBNET_MASK
        if router is not None:
            options += struct.pack("!BB", OPTION_ROUTER, 4) + router
        options += struct.pack("!BB", OPTION_DNS_SERVER, 4) + DNS_SERVER
        options += struct.pack("!BBI", OPTION_LEASE_TIME, 4, lease)
        if renew is not None:
            options += struct.pack("!BBI", OPTION_RENEWAL_TIME, 4, renew)
        if rebind is not None:
            options += struct.pack("!BBI", OPTION_REBINDING_TIME, 4, rebind)
    else:
        your_ip = UNSPECIFIED_IP
    options += b"\xff"

    message = struct.pack("!BBBBIHH", 2, 1, 6, 0, request["xid"], 0, request["flags"])
    message += UNSPECIFIED_IP + your_ip + UNSPECIFIED_IP + UNSPECIFIED_IP
    message += request["chaddr"] + b"\x00" * 192 + COOKIE + options

    length = 8 + len(message)
    segment = struct.pack("!HHHH", SERVER_PORT, CLIENT_PORT, length, 0) + message
    pseudo_header = SERVER_IP + destination_ip + struct.pack("!BBH", 0, ping_boot.IP_PROTOCOL_UDP, length)
    value = ping_boot.checksum(pseudo_header + segment) or 0xFFFF
    segment = segment[:6] + struct.pack("!H", value) + segment[8:]
    header = struct.pack("!BBHHHBBH", 0x45, 0, 20 + length, 0x4400, 0, 64, ping_boot.IP_PROTOCOL_UDP, 0)
    header += SERVER_IP + destination_ip
    header = header[:10] + struct.pack("!H", ping_boot.checksum(header)) + header[12:]
    link_destination = ping_boot.BROADCAST if destination_ip == BROADCAST_IP else GUEST_MAC
    return ping_boot.pad(link_destination + SERVER_MAC + struct.pack("!H", ping_boot.ETHERTYPE_IPV4) +
                         header + segment)


class Link(ping_boot.Link):
    """The link of ping_boot.py, which also queues DHCP messages and answers ARP for the server."""

    def __init__(self):
        super().__init__()
        # The DHCP messages that arrived and were not taken yet, and the ones
        # that the last take_dhcp passed over.
        self.dhcp = []
        self.skipped = []

    def receive(self, timeout):
        self.socket.settimeout(timeout)
        try:
            frame, _ = self.socket.recvfrom(4096)
        except (ping_boot.socket.timeout, ConnectionRefusedError):
            return None
        arrived = time.monotonic()
        parsed = self.parse(frame)
        self.log.append({"length": len(frame), "kind": parsed["kind"] if parsed else "other"})
        if parsed is None:
            return None
        if parsed["kind"] == "dhcp":
            parsed["time"] = arrived
            self.dhcp.append(parsed)
        elif parsed["kind"] == "arp" and parsed["operation"] == 1 and parsed["target_ip"] == SERVER_IP:
            self.send(ping_boot.arp_frame(GUEST_MAC, 2, SERVER_MAC, SERVER_IP, parsed["sender_mac"],
                                          parsed["sender_ip"]))
        return parsed

    def parse(self, frame):
        """Describe a frame from the guest. A runner that reads more kinds of frames extends this."""
        return parse_dhcp(frame) or ping_boot.parse(frame)

    def take_dhcp(self, predicate, timeout):
        """Return the first queued DHCP message that predicate accepts, or None after timeout seconds.

        The messages that came before it are dropped from the queue, and
        returned in skipped as well, so a check can say what it got instead.
        """
        deadline = time.monotonic() + timeout
        while True:
            for index, message in enumerate(self.dhcp):
                if predicate(message):
                    self.skipped = self.dhcp[:index]
                    self.dhcp = self.dhcp[index + 1:]
                    return message
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                self.skipped = list(self.dhcp)
                return None
            self.receive(max(0.05, min(0.5, remaining)))


def is_type(message_type):
    return lambda message: message["type"] == message_type


def ask_address(link, timeout):
    """Ask for the guest's address with ARP from the server. Return True if the guest answered."""
    link.send(ping_boot.arp_frame(ping_boot.BROADCAST, 1, SERVER_MAC, SERVER_IP, b"\x00" * 6, GUEST_IP))
    reply = link.wait_for(lambda f: f["kind"] == "arp" and f["operation"] == 2 and f["sender_ip"] == GUEST_IP,
                          timeout)
    return reply is not None


def serve_until_bound(link, deadline, lease=3600):
    """Answer DISCOVER with an OFFER and the REQUEST for it with an ACK.

    Gives the guest 10.0.2.15/24 with router 10.0.2.2 for lease seconds.
    Returns the list of things that went wrong, which is empty once the ACK
    was sent.
    """
    discover = link.take_dhcp(is_type(DISCOVER), max(0.0, deadline - time.monotonic()))
    if discover is None:
        return ["the guest sent no DHCP DISCOVER"]
    link.send(reply_frame(discover, OFFER, lease=lease))
    request = link.take_dhcp(lambda m: m["type"] == REQUEST and m["xid"] == discover["xid"], 10.0)
    if request is None:
        return ["the guest did not request the offered address"]
    link.send(reply_frame(request, ACK, lease=lease))
    return []
