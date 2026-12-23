"""Pull the USB network adapter of a running guest and plug in a new one.

This is the --usb-replug option of ping_boot.py. The adapter is QEMU's usb-net on
an xHCI controller. exercise() works on the running guest, and check() then reads
the serial log.

exercise() makes 18 pulls:
  - "pull and plug": the new adapter is plugged in after netd has removed the
    interface of the old one. The guest must be silent in between.
  - "swap": the new adapter follows the pull at once.
  - 16 short pulls, which only wait until the new adapter runs. The adapter table
    of netd has 16 entries. An entry that stayed behind after each pull would fill
    it.
After the first two the new adapter must get a lease from the DHCP server of the
script, and the guest must answer a ping.

check() looks for these things in the log, for each pull:
  1. In this order: the driver let the device go, deviced removed it with the
     answer 0 and the bus stopped, and usbd logged status 0 from the USB
     controller driver and from deviced.
  2. netd removed the port of the old device once, with the instance that ran, and
     the old instance never ran again. After the first two pulls it also dropped the
     address, because the interface was removed.
  3. The new adapter is a new device with a new instance.
  4. deviced has the same number of devices left as after the first pull.
Nothing is logged as a warning or an error but the lines of ALLOWED_LINES, and netd
hears of no fault and tries no reattach.
"""
import re
import time

import dhcp_server
import ping_boot

SHORT_PULLS = 16
# Seconds for the guest to log a step, and to have the new adapter running.
STEP_TIMEOUT = 30.0
RUN_TIMEOUT = 90.0
ANSWER_TIMEOUT = 5.0
SILENCE_TIMEOUT = 2.0

QDEV = "usbnet"

REGISTERED = r"\[usb\] \[(\d+:\d+)\] \S+ device 0525:a4a2 class 02 at address (\d+), registered as device (\d+)\b"
RUNNING = r"netadapter device=%s port=0 is running(?: again)?: instance=(\d+) "
DRIVER_GONE = r"USB CDC %s: the device is gone, the driver let it go"
DEVICED_REMOVED = (r"DmDeviceUnregister: device %s is removed: driver \d+ answered (\d+), bus (stopped|not stopped), "
                   r"(\d+) devices left")
USBD_REMOVED = r"\[usb\] \[\d+:\d+\] device %s at address \d+ removed, detach status (\d+), deviced status (\d+)"
NETD_REMOVED = r"netadapter device=%s port=0 was removed: instance=(\d+)"
ADDRESS_LOST = r"NET-DHCP: device %s port 0 lost the address 10\.0\.2\.15/24: the interface was removed"

ALLOWED_LINES = [
    # netd reports a slow pass of its worker, which depends on the load of the host.
    r"NET-RUNTIME: worker latency: ",
]

ISSUE = re.compile(r"^\d+ \[(?:warn|error)-[^\]]*\] (.*)$", re.MULTILINE)


def prepare_command(command):
    """Give the adapter an ID, so that it can be pulled, and use a q35 machine on AMD64."""
    index = next(i for i, word in enumerate(command) if word.startswith("usb-net,"))
    command[index] = command[index].replace("usb-net,", f"usb-net,id={QDEV},", 1)
    machine = command.index("-machine") + 1
    if command[machine] == "pc":
        command[machine] = "q35"
    return command


def wait_for(serial, pattern, start, timeout):
    """Return the first match in the log behind the offset start, or None after timeout seconds."""
    deadline = time.monotonic() + timeout
    while True:
        match = re.compile(pattern, re.MULTILINE).search(serial.read_text(errors="replace"), start)
        if match or time.monotonic() >= deadline:
            return match
        time.sleep(0.2)


def plug(monitor, number):
    """Plug in adapter number, with the same link and MAC address as the one before."""
    monitor.command("device_add", driver="usb-net", id=f"{QDEV}{number}", bus="usbxhci.0", netdev="net0",
                    mac=ping_boot.GUEST_MAC.hex(":"))


def pull(link, monitor, serial, number, device, name):
    """Make one pull and plug. Return its record, with the problems seen on the link."""
    step = {"name": name, "device": device, "problems": [], "start": len(serial.read_text(errors="replace"))}
    link.dhcp.clear()
    monitor.command("device_del", id=QDEV if number == 1 else f"{QDEV}{number - 1}")
    if name != "swap":
        last_line = USBD_REMOVED if name == "short" else NETD_REMOVED
        if wait_for(serial, last_line % device, step["start"], STEP_TIMEOUT) is None:
            step["problems"].append("the old adapter was not removed in time")
    if name == "pull and plug" and dhcp_server.ask_address(link, SILENCE_TIMEOUT):
        step["problems"].append("the guest answered ARP without an adapter")
    plug(monitor, number)

    new = wait_for(serial, REGISTERED, step["start"], RUN_TIMEOUT)
    if new is None:
        step["problems"].append("usbd registered no new adapter")
        return step
    step["new_device"] = new[3]
    if wait_for(serial, RUNNING % new[3], step["start"], RUN_TIMEOUT) is None:
        step["problems"].append("netd did not run the new adapter")
        return step
    if name == "short":
        return step

    lease = dhcp_server.serve_until_bound(link, time.monotonic() + RUN_TIMEOUT)
    step["problems"] += [f"DHCP: {problem}" for problem in lease]
    if not lease:
        if not dhcp_server.ask_address(link, ANSWER_TIMEOUT):
            step["problems"].append("the guest did not answer ARP through the new adapter")
        reply = ping_boot.ping(link, ping_boot.KNOWN_MAC, ping_boot.KNOWN_IP, 300 + number, 56, answer_arp=True)
        step["problems"] += [f"ping: {wrong}" for wrong in reply["wrong"]]
    return step


def exercise(link, monitor, serial):
    """Make all pulls. Return their records. It stops at the first one without a new adapter."""
    first = re.search(REGISTERED, serial.read_text(errors="replace"))
    if first is None:
        return [{"name": "pull and plug", "device": None, "start": 0,
                 "problems": ["usbd registered no adapter to pull"]}]
    device = first[3]
    steps = []
    for number, name in enumerate(["pull and plug", "swap"] + ["short"] * SHORT_PULLS, 1):
        step = pull(link, monitor, serial, number, device, name)
        steps.append(step)
        device = step.get("new_device")
        if step["problems"]:
            break
    # The last lines of the last pull may still be on their way.
    wait_for(serial, NETD_REMOVED % steps[-1]["device"], steps[-1]["start"], STEP_TIMEOUT)
    time.sleep(3)
    return steps


def check_step(text, step, devices_left):
    """Return what the log says wrong about one pull, and the devices deviced has left."""
    device = step["device"]
    wrong = []
    ran = re.findall(RUNNING % device, text[:step["start"]])
    after = text[step["start"]:]

    lines = [re.search(pattern % device, after) for pattern in (DRIVER_GONE, DEVICED_REMOVED, USBD_REMOVED)]
    for match, name in zip(lines, ("the driver", "deviced", "usbd")):
        if match is None:
            wrong.append(f"{name} did not log the removal")
    if None not in lines:
        if not lines[0].start() < lines[1].start() < lines[2].start():
            wrong.append("the removal lines are in the wrong order")
        if (lines[1][1], lines[1][2]) != ("0", "stopped"):
            wrong.append(f"deviced logged the answer {lines[1][1]} and the bus {lines[1][2]}")
        if lines[2].groups() != ("0", "0"):
            wrong.append(f"usbd logged detach status {lines[2][1]} and deviced status {lines[2][2]}")
        step["devices_left"] = int(lines[1][3])
        if devices_left is not None and step["devices_left"] != devices_left:
            wrong.append(f"{step['devices_left']} devices left, {devices_left} after the first pull")

    removed = re.findall(NETD_REMOVED % device, after)
    if len(ran) != 1:
        wrong.append(f"the old adapter ran {len(ran)} times")
    elif removed != ran:
        wrong.append(f"netd removed the instances {removed}, {ran[0]} ran")
    if re.search(RUNNING % device, after):
        wrong.append("netd ran the old adapter again")
    if step["name"] != "short" and len(re.findall(ADDRESS_LOST % device, after)) != 1:
        wrong.append("netd did not drop the address once")

    new = step.get("new_device")
    if new is not None:
        if int(new) <= int(device):
            wrong.append(f"the new adapter is device {new}")
        instance = re.search(RUNNING % new, after)
        if instance and ran and int(instance[1]) <= int(ran[0]):
            wrong.append(f"the new adapter has the instance {instance[1]}")
    return wrong


def check(text, steps):
    """Return what is wrong with the pulls, from their records and the log."""
    failures = []
    devices_left = None
    for number, step in enumerate(steps, 1):
        wrong = list(step["problems"])
        if step["device"] is not None:
            wrong += check_step(text, step, devices_left)
        devices_left = step.get("devices_left") if devices_left is None else devices_left
        failures += [f"pull {number} ({step['name']}): {problem}" for problem in wrong]
    if len(steps) != 2 + SHORT_PULLS:
        failures.append(f"{len(steps)} pulls were made instead of {2 + SHORT_PULLS}")

    allowed = [re.compile(pattern) for pattern in ALLOWED_LINES]
    issues = [line for line in ISSUE.findall(text[steps[0]["start"]:])
              if not any(pattern.match(line) for pattern in allowed)]
    failures += [f"unexpected line: {line}" for line in issues[:10]]
    return failures
