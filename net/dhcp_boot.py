"""Boot Vali in QEMU and check the DHCP client of netd over a virtual Ethernet link.

The guest is a normal image, whose netd configures the interface with its
DHCP client. The link is the one of
ping_boot.py: QEMU carries the frames of the guest's network device (--nic)
over UDP on the loopback interface, and this script is the only other host
on it. It is the DHCP server and the router, 10.0.2.2 (see dhcp_server.py).
It needs no root rights and no host network setup.

The script checks, in this order:
  1. The first DISCOVER: broadcast from 0.0.0.0 with the BROADCAST flag, and
     every field of the message.
  2. The first retransmission comes 4 seconds later, give or take the jitter
     of one second, with the same transaction ID.
  3. OFFER and REQUEST: the REQUEST asks for the offered 10.0.2.15 from
     10.0.2.2, and the ACK gives it for 30 seconds, with T1 at 8 and T2 at 16
     seconds and the router 10.0.2.2.
  4. The guest answers ARP for 10.0.2.15 and a ping from 10.0.2.2, and a ping
     from 192.0.2.7, a host off the link, through the link address of the
     router. Release builds drop the TRACE logs of netd, so these answers are
     the proof that the lease was applied.
  5. At T1 the guest sends a REQUEST to 10.0.2.2 from 10.0.2.15. The script
     ignores it.
  6. At T2 the guest broadcasts the REQUEST. The script answers it with an ACK.
  7. The next renewal comes T1 after that ACK, which shows that the guest took
     it. The script answers it with a NAK, and the guest stops answering ARP
     for 10.0.2.15 and sends a DISCOVER at once.
  8. A lease of 10 seconds, whose renewals the script ignores, runs out. The
     guest stops answering ARP and starts over with a DISCOVER.
Each failed check is one line in the failures, which names its step.
"""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ping_boot  # noqa: E402  The QEMU setup, the frame helpers and the pings of the ping test.
import dhcp_server  # noqa: E402  The DHCP server and the link that queues DHCP messages.
from dhcp_server import ACK, DISCOVER, NAK, OFFER, REQUEST  # noqa: E402

# The lease of the main exchange, with T1 and T2, and the short lease that
# runs out at the end. All in seconds.
LEASE = 30
RENEW = 8
REBIND = 16
SHORT_LEASE = 10
# The first retransmission comes 4 seconds after the first DISCOVER, moved by
# up to one second either way at random. The window allows a quarter of a
# second more on both sides for the guest and the link.
RETRANSMIT_MIN = 2.75
RETRANSMIT_MAX = 5.25
# How much earlier and later than the guest's own timer a timed message may
# arrive here. A timer of the guest starts when it sent the REQUEST, which
# arrives here a little later, and a guest under TCG runs late rather than
# early.
EARLY = 1.0
LATE = 3.0
# How long an answer that must come may take, and how long the script waits
# for one that must not come.
ANSWER_TIMEOUT = 5.0
SILENCE_TIMEOUT = 2.0
# A host off the link, which reaches the guest through the router.
OFFLINK_IP = bytes([192, 0, 2, 7])


class Run:
    """The results of one run: the failures by step and the measured times."""

    def __init__(self, arch):
        self.result = {"arch": arch, "times": {}, "failures": []}

    def fail(self, step, problem):
        self.result["failures"].append(f"{step}: {problem}")

    def fail_all(self, step, problems):
        for problem in problems:
            self.fail(step, problem)

    def take(self, link, step, predicate, timeout, what):
        """Take the next DHCP message that predicate accepts, or report that none came."""
        message = link.take_dhcp(predicate, max(0.0, timeout))
        if message is None:
            got = ", ".join(dhcp_server.describe(skipped) for skipped in link.skipped) or "nothing"
            self.fail(step, f"no {what} within {max(0.0, timeout):.1f} s (got {got})")
        return message

    def check_time(self, step, message, reference, expected, low, high):
        """Check that a message came between low and high seconds after reference."""
        elapsed = message["time"] - reference
        self.result["times"][step] = round(elapsed, 2)
        if not low <= elapsed <= high:
            self.fail(step, f"came {elapsed:.2f} s after its start instead of {expected} s "
                            f"({low} to {high} s allowed)")


def check_requested(message):
    """Return what is wrong with the options of the REQUEST for the offer."""
    wrong = []
    if message["options"].get(dhcp_server.OPTION_REQUESTED) != dhcp_server.GUEST_IP:
        wrong.append("does not request 10.0.2.15 (option 50)")
    if message["options"].get(dhcp_server.OPTION_SERVER) != dhcp_server.SERVER_IP:
        wrong.append("does not name the server 10.0.2.2 (option 54)")
    return wrong


def check_no_offer_options(message):
    """Return what is wrong with a message that must not name an address or server."""
    if dhcp_server.OPTION_REQUESTED in message["options"] or dhcp_server.OPTION_SERVER in message["options"]:
        return ["carries a requested address or a server (option 50 or 54)"]
    return []


def check_renewal(message):
    """Return what is wrong with the unicast REQUEST of RENEWING."""
    return dhcp_server.check_client_message(message, REQUEST, broadcast_flag=False, client_ip=dhcp_server.GUEST_IP,
                                            link_destination=dhcp_server.SERVER_MAC,
                                            destination_ip=dhcp_server.SERVER_IP) + check_no_offer_options(message)


def check_rebinding(message):
    """Return what is wrong with the broadcast REQUEST of REBINDING."""
    return dhcp_server.check_client_message(message, REQUEST, broadcast_flag=False,
                                            client_ip=dhcp_server.GUEST_IP) + check_no_offer_options(message)


def check_pings(link, run, step):
    """Ping the guest from 10.0.2.2 and from a host off the link through the router."""
    outcome = ping_boot.ping(link, dhcp_server.SERVER_MAC, dhcp_server.SERVER_IP, 1, 56, answer_arp=False)
    run.fail_all(step, [f"ping from 10.0.2.2: {wrong}" for wrong in outcome["wrong"]])
    outcome = ping_boot.ping(link, dhcp_server.SERVER_MAC, OFFLINK_IP, 2, 56, answer_arp=False)
    run.fail_all(step, [f"ping from 192.0.2.7 through the router: {wrong}" for wrong in outcome["wrong"]])


def check_address_gone(link, run, step):
    """Check that the guest no longer answers ARP for 10.0.2.15."""
    if dhcp_server.ask_address(link, SILENCE_TIMEOUT):
        run.fail(step, "the guest still answers ARP for 10.0.2.15")


def first_exchange(link, run, deadline):
    """Steps 1 to 4. Return the time the REQUEST of the lease arrived, or None."""
    first = run.take(link, "first DISCOVER", dhcp_server.is_type(DISCOVER), deadline - time.monotonic(),
                     "DISCOVER")
    if first is None:
        return None
    run.fail_all("first DISCOVER", dhcp_server.check_client_message(first, DISCOVER) + check_no_offer_options(first))
    run.result["boot_to_discover"] = round(first["time"] - run.result["started"], 1)

    second = run.take(link, "retransmission", dhcp_server.is_type(DISCOVER), RETRANSMIT_MAX + 1.0, "second DISCOVER")
    if second is None:
        return None
    run.fail_all("retransmission", dhcp_server.check_client_message(second, DISCOVER, xid=first["xid"]))
    run.check_time("retransmission", second, first["time"], 4, RETRANSMIT_MIN, RETRANSMIT_MAX)
    if not 3 <= second["secs"] <= 5:
        run.fail("retransmission", f"secs is {second['secs']} instead of 3 to 5")

    link.send(dhcp_server.reply_frame(second, OFFER, lease=LEASE, renew=RENEW, rebind=REBIND))
    request = run.take(link, "REQUEST", dhcp_server.is_type(REQUEST), ANSWER_TIMEOUT, "REQUEST for the offer")
    if request is None:
        return None
    run.fail_all("REQUEST", dhcp_server.check_client_message(request, REQUEST, xid=first["xid"]) +
                 check_requested(request))
    link.send(dhcp_server.reply_frame(request, ACK, lease=LEASE, renew=RENEW, rebind=REBIND))

    if not dhcp_server.ask_address(link, ANSWER_TIMEOUT):
        run.fail("lease", "the guest does not answer ARP for 10.0.2.15 after the ACK")
        return None
    check_pings(link, run, "lease")
    return request["time"]


def renew_and_rebind(link, run, bound):
    """Steps 5 to 7. bound is the time the REQUEST of the lease arrived.

    Returns the DISCOVER that followed the NAK, or None.
    """
    renewal = run.take(link, "renewal at T1", dhcp_server.is_type(REQUEST), bound + RENEW + LATE - time.monotonic(),
                       "REQUEST")
    if renewal is None:
        return None
    run.fail_all("renewal at T1", check_renewal(renewal))
    run.check_time("renewal at T1", renewal, bound, RENEW, RENEW - EARLY, RENEW + LATE)

    # RENEWING waits at least a minute before it asks again, which is after
    # T2, so the next REQUEST is the broadcast of REBINDING.
    rebinding = run.take(link, "rebinding at T2", dhcp_server.is_type(REQUEST),
                         bound + REBIND + LATE - time.monotonic(), "REQUEST")
    if rebinding is None:
        return None
    if rebinding["destination_ip"] == dhcp_server.SERVER_IP:
        run.fail("rebinding at T2", "the guest renewed again before T2")
    run.fail_all("rebinding at T2", check_rebinding(rebinding))
    run.check_time("rebinding at T2", rebinding, bound, REBIND, REBIND - EARLY, REBIND + LATE)
    link.send(dhcp_server.reply_frame(rebinding, ACK, lease=LEASE, renew=RENEW, rebind=REBIND))
    rebound = rebinding["time"]

    # Without the ACK the guest would broadcast again at the end of the lease.
    # A unicast REQUEST T1 later shows that it took the ACK.
    renewal = run.take(link, "renewal after the rebinding", dhcp_server.is_type(REQUEST),
                       rebound + RENEW + LATE - time.monotonic(), "REQUEST")
    if renewal is None:
        return None
    if renewal["destination_ip"] != dhcp_server.SERVER_IP:
        run.fail("renewal after the rebinding", "the guest did not take the ACK of the rebinding")
    run.fail_all("renewal after the rebinding", check_renewal(renewal))
    run.check_time("renewal after the rebinding", renewal, rebound, RENEW, RENEW - EARLY, RENEW + LATE)

    link.send(dhcp_server.reply_frame(renewal, NAK))
    discover = run.take(link, "NAK", dhcp_server.is_type(DISCOVER), ANSWER_TIMEOUT, "DISCOVER after the NAK")
    if discover is not None:
        run.fail_all("NAK", dhcp_server.check_client_message(discover, DISCOVER))
    check_address_gone(link, run, "NAK")
    return discover


def short_lease(link, run, discover):
    """Step 8: a lease of SHORT_LEASE seconds runs out."""
    link.send(dhcp_server.reply_frame(discover, OFFER, lease=SHORT_LEASE))
    request = run.take(link, "short lease", dhcp_server.is_type(REQUEST), ANSWER_TIMEOUT, "REQUEST for the offer")
    if request is None:
        return
    run.fail_all("short lease", dhcp_server.check_client_message(request, REQUEST, xid=discover["xid"]) +
                 check_requested(request))
    link.send(dhcp_server.reply_frame(request, ACK, lease=SHORT_LEASE))
    if not dhcp_server.ask_address(link, ANSWER_TIMEOUT):
        run.fail("short lease", "the guest does not answer ARP for 10.0.2.15 after the ACK")
        return

    # The renewal at T1 and the rebinding at T2 are ignored, and pass by here.
    end = run.take(link, "lease end", dhcp_server.is_type(DISCOVER),
                   request["time"] + SHORT_LEASE + LATE - time.monotonic(), "DISCOVER after the end of the lease")
    requests = [message for message in link.skipped if message["type"] == REQUEST]
    run.result["short_lease_requests"] = len(requests)
    if len(requests) < 2:
        run.fail("lease end", f"{len(requests)} REQUEST messages before the end instead of at least two")
    if end is None:
        return
    run.check_time("lease end", end, request["time"], SHORT_LEASE, SHORT_LEASE - EARLY, SHORT_LEASE + LATE)
    check_address_gone(link, run, "lease end")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--disk", type=Path, required=True, help="System disk with its EFI partition")
    parser.add_argument("--output", type=Path, required=True, help="Directory for the logs of this run")
    parser.add_argument("--qemu", type=Path, required=True, help="QEMU executable")
    parser.add_argument("--firmware", type=Path, required=True, help="Read-only UEFI code image")
    parser.add_argument("--firmware-vars", type=Path, required=True, help="UEFI variables template")
    parser.add_argument("--arch", choices=["amd64", "arm64"], default="amd64")
    ping_boot.add_nic_argument(parser)
    parser.add_argument("--timeout", type=int, default=240, help="Seconds to wait for the first DISCOVER")
    args = parser.parse_args()
    for path in (args.disk, args.qemu, args.firmware, args.firmware_vars):
        if not path.is_file():
            parser.error(f"file not found: {path}")

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(args.firmware_vars, out / "vars.fd")
    serial = out / "serial.log"
    serial.write_text("")

    link = dhcp_server.Link()
    command = ping_boot.qemu_command(args, out, link)
    (out / "command.json").write_text(json.dumps(command, indent=2))
    run = Run(args.arch)
    with (out / "qemu.log").open("w") as log:
        run.result["started"] = time.monotonic()
        process = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            bound = first_exchange(link, run, time.monotonic() + args.timeout)
            if process.poll() is not None:
                run.fail("QEMU", f"exited with status {process.returncode}")
            elif bound is not None:
                discover = renew_and_rebind(link, run, bound)
                if discover is not None:
                    short_lease(link, run, discover)
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

    result = run.result
    del result["started"]
    text = serial.read_text(errors="replace")
    result["failures"] += [f"guest log contains '{marker}'" for marker in ping_boot.FAILURES if marker in text]
    result["frames_from_guest"] = len(link.log)
    (out / "results.json").write_text(json.dumps(result, indent=2))
    print(json.dumps(result))
    if result["failures"]:
        for failure in result["failures"]:
            print(f"dhcp_boot: {failure}", file=sys.stderr)
        print("dhcp_boot: FAILED", file=sys.stderr)
        return 1
    print("dhcp_boot: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
