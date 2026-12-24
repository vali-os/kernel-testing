"""Boot Vali on QEMU and run the network throughput test once, to show that it works.

The disk is an image with the guest program (testing/target/netthroughput), built by
testing/sdtransfer_image.py --program netthroughput. The other side is
throughput_peer.py, as on a board. Unlike the other runners in this directory, this
one uses the user network of QEMU, which has a DHCP server and carries the UDP
datagrams of the guest to normal sockets of this machine. The guest sees this
machine as 10.0.2.2. It needs no root rights and no host network setup, but the UDP
ports 47800, 47801 and 47810 of the loopback interface must be free.

The script runs every direction once for each size and checks:
  1. The guest found the peer, answered every run and sent probes back.
  2. In every run, datagrams arrived in each direction that had a load.
  3. The guest logged one line for each direction, and its numbers are the ones of
     the peer.
  4. The guest logged no failure, and nothing crashed.
Lost datagrams are no failure.

QEMU keeps up to 10000 frames for a guest that is slower than its peer, and the guest
works through them after the load has ended. So the peer sends slowly here. With
--rate 0 the round trips are seconds long. With --nic virtio such a run does not
finish: that driver logs lines for every frame, and the guest needs longer for the
10000 frames than the peer waits.

The numbers say nothing about a board: QEMU emulates the processor, and its user
network copies each datagram through sockets.
"""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import types

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ping_boot  # noqa: E402  The QEMU command and the lines of a crash.
import throughput_peer  # noqa: E402  The peer.

RESULT_LINE = re.compile(r"netthroughput: THROUGHPUT side=guest ([^\r\n]*)")
FAIL_LINE = re.compile(r"netthroughput: FAIL [^\r\n]*")
# Problems of netd that do not fail the run. They are shown, as they can explain a number.
NETD_LINE = re.compile(r"\[(?:warn|error)-[^\]]*\] (?:NET-|netadapter )[^\r\n]*")
# The fields that both sides print from the same counters.
SHARED_FIELDS = ("size", "sent", "datagrams", "bytes", "lost", "rate", "gaps", "late", "bad")
# The loopback port that QEMU forwards to the control port of the guest. The guest has
# no address that this machine could send to.
FORWARD_PORT = 47810
# How long the last line of the guest may take to reach the log.
SERIAL_LIMIT = 10.0


def qemu_command(args, out):
    """The command of ping_boot.py with the user network of QEMU in place of its link."""
    command = ping_boot.qemu_command(args, out, types.SimpleNamespace(host_port=0, guest_port=0))
    command[command.index("-netdev") + 1] = \
        f"user,id=net0,hostfwd=udp:127.0.0.1:{FORWARD_PORT}-:{throughput_peer.CONTROL_PORT}"
    return command


def guest_lines(text):
    """Return the THROUGHPUT lines of the guest as {(run, direction): {field: text}}."""
    lines = {}
    for match in RESULT_LINE.finditer(text):
        fields = dict(word.split("=", 1) for word in match.group(1).split() if "=" in word)
        lines[int(fields.get("run", 0)), fields.get("direction")] = fields
    return lines


def judge(records, text):
    """Return what is wrong with a finished measurement. text is the serial log."""
    wrong = []
    lines = guest_lines(text)
    for record in records:
        run = record["run"]
        if record["latency"]["lost"] == record["latency"]["probes"]:
            wrong.append(f"run {run} ({record['direction']}): no probe came back")
        for numbers in record["throughput"]:
            name = f"run {run} ({numbers['direction']}, {numbers['size']} bytes)"
            if numbers["datagrams"] == 0:
                wrong.append(f"{name}: no datagram arrived")
            fields = lines.get((run, numbers["direction"]))
            if fields is None:
                wrong.append(f"{name}: the guest logged no line")
                continue
            for key in SHARED_FIELDS:
                # The peer has its own gaps, late and bad for what it received.
                if key in fields and fields[key] != str(numbers[key]):
                    wrong.append(f"{name}: {key} is {fields[key]} in the log and {numbers[key]} at the peer")
    wrong += [f"guest: {line}" for line in FAIL_LINE.findall(text)]
    wrong += [f"guest log contains '{marker}'" for marker in ping_boot.FAILURES if marker in text]
    return wrong


def measure(args, process, serial, result):
    """Run the plan with the guest and judge it."""
    peer = throughput_peer.Peer("127.0.0.1")
    try:
        peer.find_guest(args.timeout)
        peer.guest = ("127.0.0.1", FORWARD_PORT)
        sizes = [int(size) for size in args.sizes.split(",")]
        plan = throughput_peer.make_plan(list(throughput_peer.DIRECTIONS), sizes, 1)
        result["runs"] = throughput_peer.run_plan(peer, plan, args.seconds, args.rate,
                                                  lambda text: print(text, flush=True))
    except throughput_peer.PeerError as error:
        result["failures"].append(str(error))
    finally:
        peer.close()
    if process.poll() is not None:
        result["failures"].append(f"QEMU exited with status {process.returncode}")

    wanted = sum(len(record["throughput"]) for record in result["runs"])
    deadline = time.monotonic() + SERIAL_LIMIT
    while len(guest_lines(serial.read_text(errors="replace"))) < wanted and time.monotonic() < deadline:
        time.sleep(0.5)
    result["failures"] += judge(result["runs"], serial.read_text(errors="replace"))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--disk", type=Path, required=True, help="Image with the netthroughput program")
    parser.add_argument("--output", type=Path, required=True, help="Directory for the logs of this run")
    parser.add_argument("--qemu", type=Path, required=True, help="QEMU executable")
    parser.add_argument("--firmware", type=Path, required=True, help="Read-only UEFI code image")
    parser.add_argument("--firmware-vars", type=Path, required=True, help="UEFI variables template")
    parser.add_argument("--arch", choices=["amd64", "arm64"], default="amd64")
    ping_boot.add_nic_argument(parser)
    parser.add_argument("--seconds", type=float, default=3.0, help="Length of each run. Default 3")
    parser.add_argument("--sizes", default="64,512,1472", help="Payload bytes. Default 64,512,1472")
    parser.add_argument("--rate", type=float, default=0.5,
                        help="Payload Mbit/s of the peer. Default 0.5. 0 is no limit")
    parser.add_argument("--capture", action="store_true",
                        help="Also write the frames of the guest's network card to frames.pcap in --output")
    parser.add_argument("--timeout", type=int, default=240, help="Seconds to wait for the hello of the guest")
    args = parser.parse_args()
    for path in (args.disk, args.qemu, args.firmware, args.firmware_vars):
        if not path.is_file():
            parser.error(f"file not found: {path}")

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(args.firmware_vars, out / "vars.fd")
    serial = out / "serial.log"
    serial.write_text("")
    command = qemu_command(args, out)
    if args.capture:
        command += ["-object", f"filter-dump,id=dump0,netdev=net0,file={out / 'frames.pcap'}"]
    (out / "command.json").write_text(json.dumps(command, indent=2))
    result = {"arch": args.arch, "nic": args.nic, "seconds": args.seconds, "rate": args.rate, "runs": [],
              "failures": []}
    with (out / "qemu.log").open("w") as log:
        process = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            measure(args, process, serial, result)
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

    text = serial.read_text(errors="replace")
    result["guest"] = [match.group(0) for match in RESULT_LINE.finditer(text)]
    result["netd"] = NETD_LINE.findall(text)
    (out / "results.json").write_text(json.dumps(result, indent=2))
    print("\n".join(result["guest"] + result["netd"]))
    if result["failures"]:
        print("\n".join(["throughput_boot: FAILED"] + result["failures"]), file=sys.stderr)
        return 1
    print("throughput_boot: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
