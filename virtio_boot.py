"""Boot the system disk through VirtIO and check filesystem mounts and block I/O.

Requires a freshly packaged EFI tree and system disk with no /data/served
directories, so service startup exercises writes. QEMU snapshots all writable
drives; the source disk and EFI files are never modified.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import queue
import re
import shutil
import struct
import subprocess
import threading
import time

import qemu_pci_registers

def capture_acpi(qmp, serial, output):
    """Copy the actual ARM64 firmware tables from the loader's reported RSDP."""
    match = re.search(r"ARM64 ACPI ([0-9A-Fa-f]+),", serial)
    if match is None:
        raise RuntimeError("Loader did not report an ACPI root address")
    directory = output / "acpi"
    directory.mkdir()

    def read_physical(address, length, path):
        qmp('pmemsave', {'val': address, 'size': length, 'filename': str(path)})
        data = path.read_bytes()
        if len(data) != length:
            raise RuntimeError(f"Short physical memory capture: {path}")
        return data

    def read_table(address, name):
        header = read_physical(address, 36, directory / 'header.tmp')
        length = struct.unpack_from('<I', header, 4)[0]
        if length < 36 or length > 1024 * 1024:
            raise RuntimeError(f"Invalid captured ACPI table length: {length}")
        data = read_physical(address, length, directory / name)
        if sum(data) & 0xff:
            raise RuntimeError(f"Captured ACPI table checksum failed: {name}")
        return data

    address = int(match[1], 16)
    rsdp = read_physical(address, 36, directory / 'RSDP.bin')
    if (rsdp[:8] != b'RSD PTR ' or rsdp[15] < 2 or struct.unpack_from('<I', rsdp, 20)[0] != 36
            or sum(rsdp[:20]) & 0xff or sum(rsdp) & 0xff):
        raise RuntimeError("Captured RSDP failed validation")
    xsdt = read_table(struct.unpack_from('<Q', rsdp, 24)[0], 'XSDT.bin')
    if xsdt[:4] != b'XSDT' or (len(xsdt) - 36) % 8 or (len(xsdt) - 36) // 8 > 256:
        raise RuntimeError("Captured XSDT has an invalid layout")
    tables = {}
    for index, offset in enumerate(range(36, len(xsdt), 8)):
        entry = struct.unpack_from('<Q', xsdt, offset)[0]
        data = read_table(entry, f'table-{index}.bin')
        signature = data[:4].decode('ascii')
        if re.fullmatch(r'[A-Z0-9_]{4}', signature) is None:
            raise RuntimeError(f"Invalid captured ACPI signature: {signature!r}")
        target = directory / f'{signature}-{index}.bin'
        (directory / f'table-{index}.bin').rename(target)
        tables[target.name] = {'address': entry, 'length': len(data)}
        if signature == 'FACP':
            if len(data) < 44:
                raise RuntimeError("Captured FADT has no DSDT pointer")
            dsdt = struct.unpack_from('<Q', data, 140)[0] if len(data) >= 148 else 0
            if dsdt == 0:
                dsdt = struct.unpack_from('<I', data, 40)[0]
            namespace = read_table(dsdt, 'DSDT.bin')
            if namespace[:4] != b'DSDT':
                raise RuntimeError("FADT did not point to a DSDT")
            tables['DSDT.bin'] = {'address': dsdt, 'length': len(namespace)}
    (directory / 'header.tmp').unlink()
    if 'DSDT.bin' not in tables or not any(name.startswith('IORT-') for name in tables):
        raise RuntimeError("Boot firmware capture is missing DSDT or IORT")
    (directory / 'tables.json').write_text(json.dumps(tables, indent=2))
    return tables


# QEMU monitor commands for --ps2-input, each with the guest trace lines it must
# produce and how many. The event has the signs of mouse_move: y is negative for a
# move up, and the third value is positive for a step of the wheel up. QEMU turns
# both around for the PS/2 packet, and the driver turns them back. sendkey presses
# and then releases the key.
PS2_INPUT_STEPS = [
    ('mouse_move 10 5', r'PS2MouseInterrupt: cursor x=10, y=5, z=0', 1),
    ('mouse_move -7 3', r'PS2MouseInterrupt: cursor x=-7, y=3, z=0', 1),
    ('mouse_button 1', r'PS2MouseInterrupt: button 0, modifiers 0x0', 1),
    ('mouse_button 0', r'PS2MouseInterrupt: button 0, modifiers 0x1000', 1),
    ('mouse_move 4 -6', r'PS2MouseInterrupt: cursor x=4, y=-6, z=0', 1),
    ('mouse_move 0 0 1', r'PS2MouseInterrupt: cursor x=0, y=0, z=1\b', 1),
    ('mouse_move 0 0 -1', r'PS2MouseInterrupt: cursor x=0, y=0, z=-1\b', 1),
    ('mouse_move 6 -2 1', r'PS2MouseInterrupt: cursor x=6, y=-2, z=1\b', 1),
    ('sendkey a', r'PS2KeyboardInterrupt: key 0x11, modifiers', 2),
    ('sendkey b', r'PS2KeyboardInterrupt: key 0x12, modifiers', 2),
    ('sendkey c', r'PS2KeyboardInterrupt: key 0x13, modifiers', 2),
]


def exercise_ps2_input(qmp, serial):
    """Inject PS/2 mouse and key input and wait for each to show in the guest log.

    The guest must be built with __TRACE defined in the PS/2 driver's mouse.c
    and keyboard.c. A step must be reported within 5 seconds, before the next
    step is injected. A mouse packet that the driver only reports once the next
    packet arrives fails the step.
    """
    results = []
    for command, pattern, count in PS2_INPUT_STEPS:
        before = len(re.findall(pattern, serial.read_text(errors='replace')))
        injected = time.monotonic()
        qmp('human-monitor-command', {'command-line': command})
        reported = None
        while time.monotonic() - injected < 5:
            if len(re.findall(pattern, serial.read_text(errors='replace'))) >= before + count:
                reported = time.monotonic() - injected
                break
            time.sleep(0.1)
        results.append({'command': command, 'expected': pattern, 'count': count,
                        'reported_seconds': reported})
        # Keep the steps apart, so each report is seen before the next injection.
        time.sleep(0.5)
    return results


# The keys that --usb-input presses on the USB keyboard of --xhci-devices,
# as QEMU key codes. The first one is usage 0x4 on the HID keyboard page.
USB_INPUT_KEYS = ['a', 'b', 'c']
USB_INPUT_LOG_LINE = re.compile(r'^\d+ \[(trace|debug|warn|error)-\d+-(\d+)\] (.*)$', re.MULTILINE)
USB_INPUT_START = r'HID (\d+): usb [0-9a-f]{4}:[0-9a-f]{4} interface \d+, %s, \d+ reports?, up to \d+ bytes'


def wait_for_line(serial, pattern, seconds):
    """Waits up to the given seconds for a line that matches the pattern in
    the serial log, and returns the match or None."""
    started = time.monotonic()
    while True:
        match = re.search(pattern, serial.read_text(errors='replace'), re.MULTILINE)
        if match or time.monotonic() - started >= seconds:
            return match
        time.sleep(0.2)


def exercise_usb_input(qmp, serial):
    """Press keys on the USB keyboard, move the USB mouse of --xhci-devices and
    turn its wheel, and check the lines of the HID driver in a normal build.

    Each device must log its start line, and its first-report line when its
    first input arrives: for the keyboard with usage 0x4 (the key a). The mouse
    must also log its first wheel event, a step up with z 1. After that a device
    logs nothing above trace level. No line of the HID driver's threads may be a
    warning or an error. The threads are the ones that log HID lines and the main
    thread of each hid.dll. In a build with __TRACE in report_handler.c the key
    lines are counted too, and both steps of the wheel must have their line. A
    normal build has no line for the step down.
    """
    problems = []
    keyboard = wait_for_line(serial, USB_INPUT_START % 'keyboard', 30)
    pointer = wait_for_line(serial, USB_INPUT_START % 'pointer', 30)
    if keyboard is None:
        problems.append('the USB keyboard logged no start line')
    if pointer is None:
        problems.append('the USB mouse logged no start line')
    if problems:
        return {'problems': problems}
    keyboard_id, pointer_id = keyboard[1], pointer[1]

    # QEMU gives keys and motion to the input handler that was activated
    # last. The USB devices are activated when the guest starts them.
    qmp('send-key', {'keys': [{'type': 'qcode', 'data': USB_INPUT_KEYS[0]}]})
    first_key = wait_for_line(serial, rf'HID {keyboard_id}: first input report, \d+ bytes, key usage 0x4\b', 5)
    if first_key is None:
        problems.append('the USB keyboard logged no first-report line with usage 0x4')
    for key in USB_INPUT_KEYS[1:]:
        qmp('send-key', {'keys': [{'type': 'qcode', 'data': key}]})
        time.sleep(0.5)
    for _ in range(3):
        qmp('input-send-event', {'events': [{'type': 'rel', 'data': {'axis': 'x', 'value': 10}},
                                            {'type': 'rel', 'data': {'axis': 'y', 'value': 5}}]})
        time.sleep(0.5)
    first_motion = wait_for_line(serial, rf'HID {pointer_id}: first input report, \d+ bytes$', 5)
    if first_motion is None:
        problems.append('the USB mouse logged no first-report line')
    # A step of the wheel is a button in QEMU. Its mouse reports 1 for a step up.
    for button in ('wheel-up', 'wheel-down'):
        for down in (True, False):
            qmp('input-send-event', {'events': [{'type': 'btn', 'data': {'down': down, 'button': button}}]})
        time.sleep(0.5)
    first_wheel = wait_for_line(serial, rf'HID {pointer_id}: first wheel event, z (-?\d+)$', 5)
    if first_wheel is None:
        problems.append('the USB mouse logged no wheel line')
    elif first_wheel[1] != '1':
        problems.append(f'the first wheel event of the USB mouse has z {first_wheel[1]}, expected 1')
    time.sleep(2)

    text = serial.read_text(errors='replace')
    lines = [(match[1], match[2], match[3]) for match in USB_INPUT_LOG_LINE.finditer(text)]
    threads = {thread for level, thread, message in lines if re.match(r'HID \d+: ', message)}
    threads |= set(re.findall(r'PmCreateProcess\(path=\S*/modules/hid\.dll[^\n]*\n'
                              r'(?:[^\n]*\n){0,3}?[^\n]*registering process \d+/(\d+)', text))
    shown = {}
    for device, expected in ((keyboard_id, 2), (pointer_id, 3)):
        shown[device] = [message for level, thread, message in lines
                         if level != 'trace' and message.startswith(f'HID {device}: ')]
        if len(shown[device]) != expected:
            problems.append(f'HID {device} logged {len(shown[device])} lines above trace level, expected {expected}')
    warnings = [message for level, thread, message in lines
                if level in ('warn', 'error') and (thread in threads or re.match(r'HID \d+: ', message))]
    if warnings:
        problems.append('the HID driver logged warnings or errors: ' + '; '.join(warnings[:5]))
    key_traces = [message for level, thread, message in lines
                  if level == 'trace' and re.match(rf'HID {keyboard_id}: key 0x[0-9a-f]+ (?:down|up)', message)]
    wheel_traces = [int(match[1]) for level, thread, message in lines if level == 'trace'
                    for match in [re.match(rf'HID {pointer_id}: pointer x=0, y=0, z=(-?\d+)$', message)] if match]
    if key_traces and wheel_traces != [1, -1]:
        problems.append(f'the trace lines of the wheel have the values {wheel_traces}, expected 1 and -1')
    return {'problems': problems, 'lines': shown, 'hid_threads': sorted(threads),
            'key_trace_lines': len(key_traces), 'wheel_trace_values': wheel_traces}


# What usbd logs when it has registered a USB device, and when it has removed
# one. The removal line comes after the controller driver answered the detach
# and deviced answered as well. Status 0 is OS_EOK.
USB_DEVICE_LINE = r'\[usb\] \[(\d+:\d+)\] \S+ device 0627:0001 class 03 at address (\d+), registered as device %s\b'
USB_REMOVED_LINE = (r'\[usb\] \[%s\] device %s at address %s removed, detach status (\d+), '
                    r'deviced status (\d+)')
USB_REPLACED_LINE = r'\[usb\] \[%s\] the device was replaced'

# What the HID driver and deviced log for a pulled keyboard. The driver lets the
# device go first, then deviced drops its record and logs how many it still has.
HID_GONE_LINE = r'HID %s: the device is gone, the driver let it go'
DEVICED_REMOVED_LINE = (r'DmDeviceUnregister: device %s is removed: driver \d+ answered (\d+), bus stopped, '
                        r'(\d+) devices left')

# Lines that a pull and a plug of a USB device must not cause.
USB_REPLUG_FAILURES = re.compile(r'enumeration stopped at|XHCI-Failure|stays reserved|DebugPanic\(|'
                                 r'Crashed in module|FATAL EXCEPTION OCCURRED|Received signal|'
                                 r'\] (?:HID \d+:|DeviceUnregister|DmDevice|DmDriver|RequestWait|\[usb\]|USB pipe|'
                                 r'USB hub \d+:|USB: |UsbCore|UsbHub|Hub[A-Z]|__(?:Enumerate|Handle|Register)\w*)')


def exercise_usb_replug(qmp, serial, port):
    """Pull the USB keyboard of --usb-input and plug a new one into the same
    port, twice.

    The first time the new keyboard is plugged in after usbd logged that the
    old one is removed. The second time it follows at once, so usbd can find
    the port connected before and after. Each time the controller driver must
    have answered the detach with OS_EOK, the HID driver must have let the old
    keyboard go, and deviced must have removed it with OS_EOK. deviced must have
    the same number of devices left after each pull, as nothing may stay behind.
    The new keyboard must be a new device: another device ID, a start line of the
    HID driver and a report for the key a. It may get the old USB address again.
    A pull logs no warning of the HID driver, of deviced or of usbd.
    """
    problems = []
    steps = []
    text = serial.read_text(errors='replace')
    keyboard = re.search(USB_INPUT_START % 'keyboard', text)
    if keyboard is None:
        return {'problems': ['there is no USB keyboard to pull']}
    old_id = keyboard[1]
    qdev = 'usbkbd'

    for number, wait_for_removal in enumerate((True, False), 1):
        name = 'pull and plug' if wait_for_removal else 'swap'
        text = serial.read_text(errors='replace')
        start = len(text)
        device = re.search(USB_DEVICE_LINE % old_id, text)
        if device is None:
            problems.append(f'{name}: usbd logged no line for keyboard {old_id}')
            break
        where, address = device[1], device[2]
        removed_line = USB_REMOVED_LINE % (where, old_id, address)
        step = {'step': name, 'port': where, 'old_device': old_id, 'old_address': address}
        steps.append(step)

        pulled = time.monotonic()
        qmp('device_del', {'id': qdev})
        if wait_for_removal:
            removed = wait_for_line(serial, removed_line, 30)
        qdev = f'usbkbd{number + 1}'
        if wait_for_removal and removed is None:
            problems.append(f'{name}: usbd logged no removal of keyboard {old_id}')
            break
        qmp('device_add', {'driver': 'usb-kbd', 'id': qdev, 'bus': 'usbxhci.0', 'port': port})
        if not wait_for_removal:
            removed = wait_for_line(serial, removed_line, 60)
            if removed is None:
                problems.append(f'{name}: usbd logged no removal of keyboard {old_id}')
                break
        step['removed_after_seconds'] = round(time.monotonic() - pulled, 1)
        step['detach_status'], step['deviced_status'] = int(removed[1]), int(removed[2])
        if step['detach_status'] != 0:
            problems.append(f"{name}: the detach was answered with {step['detach_status']}, not OS_EOK")
        if step['deviced_status'] != 0:
            problems.append(f"{name}: deviced answered the removal with {step['deviced_status']}, not OS_EOK")

        # usbd logs its line after the driver and deviced are done.
        text = serial.read_text(errors='replace')
        gone = re.search(HID_GONE_LINE % old_id, text)
        dropped = re.search(DEVICED_REMOVED_LINE % old_id, text)
        if gone is None:
            problems.append(f'{name}: the HID driver did not log that it let keyboard {old_id} go')
        if dropped is None:
            problems.append(f'{name}: deviced did not log that keyboard {old_id} is removed')
        else:
            step['driver_answer'], step['devices_left'] = int(dropped[1]), int(dropped[2])
            if step['devices_left'] != steps[0].get('devices_left', step['devices_left']):
                problems.append(f"{name}: deviced has {step['devices_left']} devices left, "
                                f"after the first pull it had {steps[0]['devices_left']}")
        if gone is not None and dropped is not None and gone.start() > dropped.start():
            problems.append(f'{name}: deviced removed keyboard {old_id} before the HID driver let it go')

        # The next keyboard on this port has a higher device ID.
        new = None
        deadline = time.monotonic() + 60
        while new is None and time.monotonic() < deadline:
            time.sleep(0.5)
            text = serial.read_text(errors='replace')
            new = next((match for match in re.finditer(USB_DEVICE_LINE % r'(\d+)', text)
                        if match[1] == where and int(match[3]) > int(old_id)), None)
        if new is None:
            problems.append(f'{name}: usbd registered no new keyboard on port {where}')
            break
        step['new_device'], step['new_address'] = new[3], new[2]
        step['seen_as_replaced'] = re.search(USB_REPLACED_LINE % where, text[start:]) is not None

        if wait_for_line(serial, (USB_INPUT_START % 'keyboard').replace(r'(\d+)', new[3], 1), 30) is None:
            problems.append(f'{name}: the HID driver logged no start line for keyboard {new[3]}')
            break
        time.sleep(2)
        qmp('send-key', {'keys': [{'type': 'qcode', 'data': USB_INPUT_KEYS[0]}]})
        if wait_for_line(serial, rf'HID {new[3]}: first input report, \d+ bytes, key usage 0x4\b', 10) is None:
            problems.append(f'{name}: keyboard {new[3]} reported no key')
        time.sleep(2)

        lines = [line for line in serial.read_text(errors='replace')[start:].splitlines()
                 if re.search(r'\[(?:warn|error)-', line)]
        step['warnings'] = lines
        bad = [line for line in lines if USB_REPLUG_FAILURES.search(line)]
        if bad:
            problems.append(f'{name}: ' + '; '.join(bad[:5]))
        old_id = new[3]
    return {'problems': problems, 'steps': steps}


# The hub driver's line for a pulled hub, and usbd's line for QEMU's hub.
USB_HUB_GONE_LINE = r'USB hub %s: the device is gone, the driver let it go'
USB_HUB_DEVICE_LINE = (r'\[usb\] \[(\d+:\d+)\] full-speed device 0409:55aa class 09 at address (\d+), '
                       r'registered as device (\d+)')


def find_hub_tree(text, above=0):
    """The last hub in the log with a device ID above the given one, and the
    keyboard and the mouse on it, as a dictionary of name to (port, address, device
    ID). Leaves out what is not there yet."""
    tree = {}
    hubs = [match for match in re.finditer(USB_HUB_DEVICE_LINE, text) if int(match[3]) > above]
    if not hubs:
        return tree
    hub = hubs[-1]
    tree['hub'] = (hub[1], hub[2], hub[3])
    for match in re.finditer(USB_DEVICE_LINE % r'(\d+)', text):
        if int(match[3]) <= int(hub[3]) or not match[1].startswith(hub[2] + ':'):
            continue
        kind = re.search(rf'HID {match[3]}: usb [0-9a-f:]+ interface \d+, (keyboard|pointer)', text)
        if kind:
            tree[kind[1]] = (match[1], match[2], match[3])
    return tree


def exercise_usb_hub_replug(qmp, serial):
    """Pull the USB hub of --usb-hub with the keyboard and the mouse on it, and plug
    in a new hub with a new keyboard and a new mouse, twice.

    The first time the new hub is plugged in after usbd logged that the old one is
    removed. The second time it follows at once, so usbd finds the port connected
    before and after and must see that the hub was replaced.

    Each time all three devices must go: the driver lets the device go, then deviced
    removes it, then usbd logs both answers as OS_EOK. The keyboard and the mouse go
    before the hub. deviced must have the same number of devices left after each pull.
    The three new devices must have new device IDs, and together the same USB
    addresses as the old three, as none may stay reserved. The new keyboard must
    report the key a. No driver on the way logs a warning.
    """
    problems = []
    steps = []
    names = ('keyboard', 'pointer', 'hub')
    tree = find_hub_tree(serial.read_text(errors='replace'))
    if sorted(tree) != sorted(names):
        return {'problems': [f'the hub to pull has only {sorted(tree)}']}
    qdev = 'usbhub'

    for number, wait_for_removal in enumerate((True, False), 1):
        name = 'pull and plug of the hub' if wait_for_removal else 'swap of the hub'
        start = len(serial.read_text(errors='replace'))
        step = {'step': name, 'old': tree}
        steps.append(step)
        lines = {what: USB_REMOVED_LINE % (tree[what][0], tree[what][2], tree[what][1]) for what in names}

        # QEMU takes the devices behind the hub away with it.
        pulled = time.monotonic()
        qmp('device_del', {'id': qdev})
        if wait_for_removal and wait_for_line(serial, lines['hub'], 60) is None:
            problems.append(f"{name}: usbd logged no removal of hub {tree['hub'][2]}")
            break
        qdev = f'usbhub{number + 1}'
        qmp('device_add', {'driver': 'usb-hub', 'id': qdev, 'bus': 'usbxhci.0', 'port': '1'})
        qmp('device_add', {'driver': 'usb-kbd', 'id': f'hubkbd{number}', 'bus': 'usbxhci.0', 'port': '1.1'})
        qmp('device_add', {'driver': 'usb-mouse', 'id': f'hubmouse{number}', 'bus': 'usbxhci.0', 'port': '1.2'})
        if wait_for_line(serial, lines['hub'], 60) is None:
            problems.append(f"{name}: usbd logged no removal of hub {tree['hub'][2]}")
            break
        step['removed_after_seconds'] = round(time.monotonic() - pulled, 1)

        text = serial.read_text(errors='replace')
        ends = {}
        for what in names:
            device = tree[what][2]
            gone = re.search((USB_HUB_GONE_LINE if what == 'hub' else HID_GONE_LINE) % device, text)
            dropped = re.search(DEVICED_REMOVED_LINE % device, text)
            removed = re.search(lines[what], text)
            if gone is None or dropped is None or removed is None:
                problems.append(f'{name}: {what} {device} was not let go by its driver, deviced and usbd: '
                                f'{gone is not None}, {dropped is not None}, {removed is not None}')
                continue
            if not gone.start() < dropped.start() < removed.start():
                problems.append(f'{name}: {what} {device} was not removed by its driver, deviced and usbd in turn')
            if (int(dropped[1]), int(removed[1]), int(removed[2])) != (0, 0, 0):
                problems.append(f'{name}: {what} {device}: the driver answered {dropped[1]}, the detach {removed[1]} '
                                f'and deviced {removed[2]}, not OS_EOK')
            ends[what] = removed.start()
            if what == 'hub':
                step['devices_left'] = int(dropped[2])
        if len(ends) != len(names):
            break
        if ends['hub'] < max(ends['keyboard'], ends['pointer']):
            problems.append(f'{name}: the hub was removed before the devices behind it')
        if step['devices_left'] != steps[0].get('devices_left', step['devices_left']):
            problems.append(f"{name}: deviced has {step['devices_left']} devices left, "
                            f"after the first pull it had {steps[0]['devices_left']}")

        # The new hub has a higher device ID than every device before the pull.
        old_ids = max(int(tree[what][2]) for what in names)
        new = {}
        deadline = time.monotonic() + 60
        while sorted(new) != sorted(names) and time.monotonic() < deadline:
            time.sleep(0.5)
            new = find_hub_tree(serial.read_text(errors='replace'), old_ids)
        step['new'] = new
        if sorted(new) != sorted(names):
            problems.append(f'{name}: of the new hub, keyboard and mouse only {sorted(new)} came up')
            break
        if sorted(new[what][1] for what in names) != sorted(tree[what][1] for what in names):
            problems.append(f'{name}: the new devices did not get the USB addresses of the old ones')
        step['seen_as_replaced'] = re.search(USB_REPLACED_LINE % re.escape(tree['hub'][0]),
                                             serial.read_text(errors='replace')[start:]) is not None
        if step['seen_as_replaced'] == wait_for_removal:
            problems.append(f"{name}: usbd {'saw' if wait_for_removal else 'did not see'} a replaced hub")
        if wait_for_line(serial, rf"USB hub {new['hub'][2]}: usb 0409:55aa USB 2 hub with 8 ports", 5) is None:
            problems.append(f"{name}: the hub driver logged no start line for hub {new['hub'][2]}")
        time.sleep(2)
        qmp('send-key', {'keys': [{'type': 'qcode', 'data': USB_INPUT_KEYS[0]}]})
        if wait_for_line(serial, rf"HID {new['keyboard'][2]}: first input report, \d+ bytes, key usage 0x4\b",
                         10) is None:
            problems.append(f"{name}: keyboard {new['keyboard'][2]} reported no key")
        time.sleep(2)

        warnings = [line for line in serial.read_text(errors='replace')[start:].splitlines()
                    if re.search(r'\[(?:warn|error)-', line)]
        step['warnings'] = warnings
        bad = [line for line in warnings if USB_REPLUG_FAILURES.search(line)]
        if bad:
            problems.append(f'{name}: ' + '; '.join(bad[:5]))
        tree = new
    return {'problems': problems, 'steps': steps}


# The two disks of --usb-disk-replug: name, serial number and size in MiB. Each has one MFS
# partition, which filed mounts at /storage/<serial>/usb-test. Nothing writes there.
USB_DISKS = (('a', 'vali-usb-a', 16), ('b', 'vali-usb-b', 32))
USB_DISK_LABEL = 'usb-test'

# What usbd logs for QEMU's usb-storage, what msd logs for a pulled disk, and what filed and
# MFS log for it. The reason of a disk that is gone is DISK_GONE (1).
USB_DISK_DEVICE_LINE = (r'\[usb\] \[(\d+:\d+)\] \S+ device 46f4:0001 class 08 at address (\d+), '
                        r'registered as device (\d+)')
USB_DISK_GONE_LINE = r'MSD device %s: the device is gone, the driver let it go'
USB_DISK_UNREGISTER_LINE = r'sys_storage_unregister_invocation\(driver=\d+, device=%s, reason=1\)'
USB_DISK_MOUNTED_LINE = r'sys_storage_register_invocation storage %s: 1 partitions, 1 mounted, 0 not mounted'
USB_DISK_NOT_FLUSHED_LINE = r'FsDestroy the storage is gone, it is not flushed'

# netd reports a slow pass whenever the host is busy. It has nothing to do with a disk.
USB_DISK_ALLOWED = re.compile(r'worker latency')


def build_usb_disks(out, mkcdk=None):
    """Build the disks of --usb-disk-replug below out. Returns {name: image path}. The
    builder keeps a copy of each image beside it."""
    # Only this option needs the module, and a test runs this file from another directory.
    import sdhci_card

    images = {}
    for name, _, size in USB_DISKS:
        directory = out / f'usb-disk-{name}'
        directory.mkdir()
        manifest = sdhci_card.build_card(directory, size, USB_DISK_LABEL, sdhci_card.MFS_USER_TYPE, False,
                                         sdhci_card.find_mkcdk(mkcdk))
        (directory / 'manifest.json').write_text(json.dumps(manifest, indent=2))
        images[name] = directory / 'sdcard.raw'
    return images


def find_usb_disk(text, above=0):
    """The (port, address, device ID) of the last USB disk in the log with a device ID above
    the given one, or None."""
    disks = [match.groups() for match in re.finditer(USB_DISK_DEVICE_LINE, text) if int(match[3]) > above]
    return disks[-1] if disks else None


def check_usb_disk_removal(serial, start, disk, step):
    """The lines of a pulled USB disk from the given place of the log on, after usbd logged
    its removal. msd lets the disk go, then deviced removes it, then usbd logs both answers.
    filed is told that the disk is gone and unmounts it without a flush. Returns the
    problems, and puts what it read into step."""
    problems = []
    where, address, device = disk
    # filed unmounts the disk after it has answered msd, so that can come last.
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        text = serial.read_text(errors='replace')[start:]
        if re.search(USB_DISK_NOT_FLUSHED_LINE, text) and re.search(r'VFSFileSystemUnmount\(', text):
            break
        time.sleep(0.2)

    gone = re.search(USB_DISK_GONE_LINE % device, text)
    dropped = re.search(DEVICED_REMOVED_LINE % device, text)
    removed = re.search(USB_REMOVED_LINE % (where, device, address), text)
    told = re.search(USB_DISK_UNREGISTER_LINE % device, text)
    if gone is None or dropped is None or removed is None:
        problems.append(f'disk {device} was not let go by msd, deviced and usbd: '
                        f'{gone is not None}, {dropped is not None}, {removed is not None}')
    elif not gone.start() < dropped.start() < removed.start():
        problems.append(f'disk {device} was not removed by msd, deviced and usbd in turn')
    if dropped is not None:
        step['driver_answer'], step['devices_left'] = int(dropped[1]), int(dropped[2])
    if removed is not None:
        step['detach_status'], step['deviced_status'] = int(removed[1]), int(removed[2])
    for name in ('driver_answer', 'detach_status', 'deviced_status'):
        if step.get(name) != 0:
            problems.append(f'disk {device}: {name} is {step.get(name)}, not OS_EOK')
    if told is None:
        problems.append(f'filed was not told that disk {device} is gone')
    if re.search(r'VFSFileSystemUnmount\(', text) is None:
        problems.append(f'filed did not unmount disk {device}')
    if re.search(USB_DISK_NOT_FLUSHED_LINE, text) is None:
        problems.append(f'MFS did not free the mount of disk {device} without a flush')
    return problems


def exercise_usb_disk_replug(qmp, serial, port, images):
    """Pull the mounted USB disk of --usb-disk-replug and plug the other disk into the same
    port, then pull that one and plug the first one in at once.

    Each pull must take the disk away from msd, deviced and usbd in turn, and filed must
    unmount it as a disk that is gone. deviced must have the same number of devices left
    after both pulls. Each new disk is a new device with the old USB address, and filed must
    mount it. The first disk gets its old path back. No warning or error may be logged. The
    images must not change, as nothing writes to them.
    """
    problems = []
    steps = []
    disk = find_usb_disk(serial.read_text(errors='replace'))
    if disk is None or wait_for_line(serial, USB_DISK_MOUNTED_LINE % USB_DISKS[0][1], 30) is None:
        return {'problems': ['there is no mounted USB disk to pull']}
    qdev = 'usbstick'

    for number, wait_for_removal in enumerate((True, False), 1):
        name = 'pull and plug of the disk' if wait_for_removal else 'swap of the disk'
        node, number_text, _ = USB_DISKS[number % 2]
        start = len(serial.read_text(errors='replace'))
        step = {'step': name, 'old': disk}
        steps.append(step)
        removed_line = USB_REMOVED_LINE % (disk[0], disk[2], disk[1])

        pulled = time.monotonic()
        qmp('device_del', {'id': qdev})
        if wait_for_removal and wait_for_line(serial, removed_line, 60) is None:
            problems.append(f'{name}: usbd logged no removal of disk {disk[2]}')
            break
        qdev = f'usbstick{number}'
        qmp('device_add', {'driver': 'usb-storage', 'id': qdev, 'bus': 'usbxhci.0', 'port': port,
                           'drive': f'usbdisk-{node}', 'serial': number_text})
        if wait_for_line(serial, removed_line, 60) is None:
            problems.append(f'{name}: usbd logged no removal of disk {disk[2]}')
            break
        step['removed_after_seconds'] = round(time.monotonic() - pulled, 1)
        problems += [f'{name}: {problem}' for problem in check_usb_disk_removal(serial, start, disk, step)]
        if step.get('devices_left') != steps[0].get('devices_left'):
            problems.append(f"{name}: deviced has {step.get('devices_left')} devices left, "
                            f"after the first pull it had {steps[0].get('devices_left')}")

        new = None
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            text = serial.read_text(errors='replace')
            new = find_usb_disk(text, int(disk[2]))
            if new and re.search(USB_DISK_MOUNTED_LINE % re.escape(number_text), text[start:]):
                break
            time.sleep(0.5)
        else:
            problems.append(f'{name}: disk {number_text} was not registered and mounted (device {new})')
            break
        step['new'] = new
        if new[:2] != disk[:2]:
            problems.append(f'{name}: the new disk has port and address {new[:2]}, the old one had {disk[:2]}')
        time.sleep(2)

        text = serial.read_text(errors='replace')[start:]
        step['seen_as_replaced'] = re.search(USB_REPLACED_LINE % re.escape(disk[0]), text) is not None
        step['warnings'] = [line for line in text.splitlines() if re.search(r'\[(?:warn|error)-', line)]
        bad = [line for line in step['warnings'] if not USB_DISK_ALLOWED.search(line)]
        if bad:
            problems.append(f'{name}: ' + '; '.join(bad[:5]))
        disk = new

    for name, image in images.items():
        if image.read_bytes() != image.with_name('sdcard.orig').read_bytes():
            problems.append(f'the image of disk {name} has changed')
    return {'problems': problems, 'steps': steps}


# The cases of --iommu smmuv3. Each one runs an SMMUv3 VM with the same image:
# translated: the disk has ACCESS_PLATFORM and mounts /data through
#     translated DMA.
# unsupported-unit: the same VM, but the SMMUv3 only has stage 1. The kernel
#     needs stage 2, so it leaves the unit as firmware set it up and refuses
#     DMA for the PCI root. Real units that the kernel leaves alone (MMU-500,
#     units with firmware reserved memory) take the same path.
# no-access-platform: the disk does not offer ACCESS_PLATFORM, and the virtio
#     driver refuses it.
# root-port: the disk sits behind a PCIe root port, and deviced enables ACS
#     on the port.
# function-group: the system disk and a blank data disk are two functions of
#     one PCI device without ACS. deviced gives them one shared domain.
SMMU_CASES = ('translated', 'unsupported-unit', 'no-access-platform', 'root-port', 'function-group')

# The requester IDs of the two disks of --smmu-case function-group, 00:05.0 and
# 00:05.1.
SMMU_FUNCTION_GROUP = (0x28, 0x29)

# QEMU trace events that SMMU runs add. Other QEMU targets do not have the
# smmuv3 events.
SMMU_TRACE_EVENTS = ['smmuv3_translate_success', 'smmuv3_translate_abort', 'smmuv3_translate_bypass',
                     'smmuv3_translate_disable', 'smmuv3_cmdq_cfgi_ste', 'smmuv3_cmdq_cfgi_ste_range',
                     'smmuv3_cmdq_consume_error', 'smmuv3_write_gerror', 'smmuv3_propagate_event',
                     'smmuv3_unhandled_cmd', 'pci_cfg_write', 'virtio_set_status']

# SMMU trace events that must never appear in a run with a started unit.
# propagate_event is an event record and write_gerror a global error.
SMMU_ERROR_EVENTS = ('smmuv3_translate_abort', 'smmuv3_translate_bypass', 'smmuv3_cmdq_consume_error',
                     'smmuv3_write_gerror', 'smmuv3_propagate_event', 'smmuv3_unhandled_cmd')

# The cases of --iommu intel. Each one runs QEMU q35 with an Intel VT-d unit and
# the same image:
# translated: the disk has ACCESS_PLATFORM and mounts /data through
#     translated DMA.
# root-port: the disk sits behind a PCIe root port. The DMAR table names only
#     the port, so the kernel finds the unit of the disk by its path of two
#     steps. deviced enables ACS on the port.
# caching-mode: the unit may cache table entries that are not present.
# narrow: the unit translates 39 address bits, with 3 table levels.
# no-access-platform: the disk does not offer ACCESS_PLATFORM, and the virtio
#     driver refuses it.
# unsupported-unit: the unit cannot translate DMA. The kernel leaves it as
#     firmware set it up, and the PCI segment keeps direct DMA.
# not-named: the root bus bypasses the unit, so the DMAR table names none of
#     its devices. The unit starts, but the disk gets no DMA.
# function-group: the system disk is on the AHCI controller of the machine,
#     which shares its domain with the other functions at 00:1f.
# reserved-memory: a UEFI program (testing/uefi/dmar-swap) runs before the loader
#     and swaps the DMAR table for one with a reserved memory entry, which names the
#     iommu-testdev. The kernel maps that memory for the device, and the unit passes
#     the device through untranslated until its domain is connected.
# reserved-memory-caching: the same with the unit of caching-mode.
VTD_CASES = ('translated', 'root-port', 'caching-mode', 'narrow', 'no-access-platform', 'unsupported-unit',
             'not-named', 'function-group', 'reserved-memory', 'reserved-memory-caching')

# The cases that swap the DMAR table.
VTD_RESERVED_CASES = ('reserved-memory', 'reserved-memory-caching')

# The requester IDs of the ICH9 functions of q35: the LPC bridge 00:1f.0, the
# AHCI controller 00:1f.2 and the SMBus controller 00:1f.3. They are one device
# without an ACS capability, so deviced gives them one shared domain.
Q35_FUNCTION_GROUP = (0xf8, 0xfa, 0xfb)

# The properties of -device intel-iommu that a case adds.
VTD_UNIT_PROPERTIES = {'caching-mode': ',caching-mode=on', 'narrow': ',aw-bits=39',
                       'unsupported-unit': ',dma-translation=off', 'reserved-memory-caching': ',caching-mode=on'}

# The highest device address of a unit with 4 and with 3 table levels.
VTD_ADDRESS_LIMIT = (1 << 48) - 1
VTD_NARROW_ADDRESS_LIMIT = (1 << 39) - 1

# The cases in which the disk gets no DMA, for each --iommu value.
NEGATIVE_CASES = {'none': (), 'smmuv3': ('unsupported-unit', 'no-access-platform'),
                  'intel': ('no-access-platform', 'not-named')}

# QEMU trace events that VT-d runs add. Only events that a check reads or that
# report an error are listed, because the trace of every invalidation and every
# register access is very large.
VTD_TRACE_EVENTS = ['vtd_dmar_enable', 'vtd_dmar_translate', 'vtd_dmar_fault', 'vtd_frr_new', 'vtd_fault_disabled',
                    'vtd_inv_desc_cc_devices', 'vtd_inv_desc_wait_write_fail', 'vtd_reg_write_gcmd',
                    'vtd_switch_address_space', 'vtd_warn_invalid_qi_tail', 'pci_cfg_write', 'virtio_set_status']

# VT-d trace events that must never appear. The first three are refused
# accesses, the last two errors of the invalidation queue.
VTD_ERROR_EVENTS = ('vtd_dmar_fault', 'vtd_frr_new', 'vtd_fault_disabled', 'vtd_inv_desc_wait_write_fail',
                    'vtd_warn_invalid_qi_tail')

# Serial log lines of a started IOMMU unit and of the IOMMU fault worker
# (kernel/memory/dma/iommu/boot-units.c). The list names a unit by its index.
# The line "__ProbeUnit: SMMU at <address> is waiting to be started as IOMMU
# unit <index>" (kernel/arch/aarch64/iommu/smmu/units.c) says which SMMU that is.
# For a VT-d unit it is VTD_UNIT_WAITING.
IOMMU_UNIT_STARTED = re.compile(r'__StartWaitingUnits: IOMMU unit (\d+) started')
IOMMU_FAULT_WORKER = 'the IOMMU fault worker polls the started units'
IOMMU_FAULT_WORKER_IRQ = 'the IOMMU fault worker waits for fault interrupts from the started units'

# The decision of the x86 unit list about one VT-d unit (__LogUnit in
# kernel/arch/x86/iommu/units.c), and its line about a PCI segment that keeps
# direct DMA because of one unit.
VTD_UNIT_WAITING = re.compile(r'__LogUnit: VT-d unit at ([0-9a-f]+), segment (\d+), is waiting to be started as '
                              r'IOMMU unit (\d+)')
VTD_UNIT_LEFT_ALONE = re.compile(r'__LogUnit: VT-d unit at ([0-9a-f]+), segment (\d+), is left as firmware set it '
                                 r'up: the VT-d backend refused it')
VTD_SEGMENT_DIRECT = re.compile(r'__KeepSegmentBack: PCI segment 0 gets direct DMA, because of the unit at '
                                r'[0-9a-f]+: the VT-d backend refused it')

# The reason why the backend refuses the unit of unsupported-unit
# (__CheckHardwareSupport in kernel/arch/x86/iommu/vtd/unit.c).
VTD_UNIT_NO_TABLES = re.compile(r'__CheckHardwareSupport: the unit at [0-9a-f]+ walks neither 3 nor 4 level tables')

# deviced's line about a PCI function that gets no DMA because no unit names it
# (__DropTranslatedRoute in services/deviced/core/dma.c). 3 is OS_ENOENT.
VTD_NO_UNIT = re.compile(r'__DropTranslatedRoute: device \d+ gets no DMA, no domain for segment 0 requester '
                         r'0x([0-9a-f]+): 3')

# The same for a function group. One line covers all of its members and names
# the first one.
VTD_GROUP_NO_UNIT = re.compile(r'__DropTranslatedRoute: device \d+ and the (\d+) other members of its function '
                               r'group get no DMA, no domain for segment 0 requester 0x([0-9a-f]+): 3')

# The line of the AHCI driver when it cannot set up its DMA.
AHCI_SETUP_FAILED = re.compile(r'AHCI controller \d+: setup failed \(\d+\)')

# processd's line for a new process of the virtio disk driver.
VIRTIO_BLK_PROCESS = re.compile(r'PmCreateProcess\(path=/initfs/modules/virtio-blk\.dll, args=')

# deviced's refusal of a PCI function that gets no DMA behind an IOMMU, because
# something could pass its DMA on or replace its requester ID
# (services/deviced/bus/pci/isolation.c).
PCI_ISOLATION_REFUSED = re.compile(r'PciDeviceGetFunctionGroup: (\d+:\d+:\d+\.\d+) refused')

# Serial log lines of a unit that the kernel does not start, because it has
# no stage 2 (__CheckHardwareSupport in kernel/arch/aarch64/iommu/smmu/v3/unit.c and
# __ProbeUnit in kernel/arch/aarch64/iommu/smmu/units.c). The second line names the
# reason, and a failed probe gives the status of SMMUv3UnitCreate.
SMMU_UNIT_NO_STAGE2 = re.compile(r'__CheckHardwareSupport: stage-2, AArch64 tables and coherent table walks '
                                 r'are required at [0-9a-f]+')
SMMU_UNIT_LEFT_ALONE = re.compile(r'__ProbeUnit: SMMU at [0-9a-f]+ is left as firmware set it up: '
                                  r'probing failed \(\d+\)')

# Prefixes of the log lines from the fault paths of the fault worker
# (kernel/memory/dma/iommu/faults.c), from DMAManagerReportFault
# (kernel/memory/dma/domain.c), from the poll of the boot unit list
# (kernel/memory/dma/iommu/boot-units.c) and from the SMMUv3 poll code. A
# healthy boot has none of them. __RunWorker also logs that it started to
# poll, so only its line about a failed sleep is listed.
IOMMU_FAULT_PATHS = ('__CountNoRoute:', '__DropRecord:', '__ReportRecord:', '__HandleUnitFailure:',
                     '__PollUnit:', '__RunWorker: sleeping', 'DMAManagerReportFault:', 'DMAIOMMUBootUnitsPoll:')
SMMU_FAULT_PATHS = IOMMU_FAULT_PATHS + ('SMMUv3UnitPoll:', 'SMMUv3FaultDrain:', 'SMMUv3FaultCheck:')

# The same for the VT-d backend (kernel/arch/x86/iommu/vtd/fault.c and queue.c).
VTD_FAULT_PATHS = IOMMU_FAULT_PATHS + ('VTDUnitPoll:', '__ReadFaults:', '__FillFault:', '__RefusedAccessKind:',
                                       'VTDQueueCheck:', 'VTDQueueBatchRun:', '__UpdateCompleted:')

# The lines the kernel logs for each created DMA domain (__LogCreatedDomain
# in kernel/api/dma_domain.c): one for the domain, then one for each
# requester and one for each device. Each line names the domain ID.
DOMAIN_LINE = re.compile(r'__LogCreatedDomain: domain (\d+) of manager (\d+) on IOMMU unit (\w+): '
                         r'device addresses 0x([0-9a-f]+)-0x([0-9a-f]+), limit 0x([0-9a-f]+), '
                         r'requesters (\d+), devices (\d+), windows (\d+)')
DOMAIN_REQUESTER_LINE = re.compile(r'__LogCreatedDomain: domain (\d+) requester (\d+):([0-9a-f]{4}) '
                                   r'has hardware ID 0x([0-9a-f]+)')
DOMAIN_DEVICE_LINE = re.compile(r'__LogCreatedDomain: domain (\d+) serves device (\d+)')

# The virtio driver's refusal of a disk without ACCESS_PLATFORM behind a
# translating IOMMU (librt/libddk/virtio/pci.c).
VIRTIO_ACCESS_PLATFORM_REFUSAL = ('refusing the device. Its DMA is translated, but it does not offer '
                                  'ACCESS_PLATFORM')

# QEMU does not stall its ITS on a command it cannot run, as hardware does.
# It writes a line to the guest error log (-d guest_errors) and goes on. So a
# line from its ITS or GICv3 model is the only sign that QEMU refused one of
# the kernel's commands or register writes. This is the match of
# testing/acpi/boot_arm64.py, which lists the forms of these lines. Lines of
# other devices are kept in the results, not failed.
GIC_ERROR = re.compile(r'^(ITS[ :]|(its_\w+|gicv3_\w+|gic[dr]_\w+|process_\w+|do_process_its_cmd'
                       r'|extract_table_params|vmovp_callback): )')

# The kernel's line for each PCI function that gets a message controller
# through the GICv3 ITS (kernel/arch/aarch64/acpi/its-pci.c), its line for
# each device the ITS maps on its first message (its-device.c), and libddk's
# line for the interrupt mode a driver selected (librt/libddk/system/interrupts/pci.c).
ITS_FUNCTION_LINE = re.compile(r'GICv3 ITS PCI function: segment=(\d+) requester=([0-9a-f]{4}) its=(\d+) '
                               r'device-id=(\d+) controller=(\d+) doorbell=(\w+)')
ITS_DEVICE_MAPPED_LINE = re.compile(r'GICv3 ITS device mapped: id=(\d+) device-id=(\d+) ')
PCI_IRQ_LINE = re.compile(r'PCI IRQ selected: device=(\d+) mode=(\S+) allocation=\d+ count=(\d+) '
                          r'controller=(\d+)')

# The kernel's line for each ITS doorbell page that a DMA domain maps
# (__MapDoorbell in kernel/memory/dma/domain.c). Behind a started SMMU a
# function writes its messages to the device address of that page. The ITS of
# QEMU virt is at 0x8080000, and its doorbell register GITS_TRANSLATER is in
# the 4 KiB page at 0x8090000.
DOMAIN_DOORBELL_LINE = re.compile(r'__MapDoorbell: domain (\d+) maps doorbell page 0x([0-9a-f]+) '
                                  r'at device address 0x([0-9a-f]+)')
QEMU_ITS_DOORBELL_PAGE = 0x8090000

# The log lines of the driver for QEMU's iommu-testdev
# (testing/modules/iommu-testdev). It logs one line for each case that had the
# expected outcome and a final line. Every other line it can log means that
# something went wrong, except the one about the skipped cases.
TESTDEV_PREFIX = 'IOMMU test device: '
TESTDEV_CASE_LINE = re.compile(r'IOMMU test device: case (\d+) \([^)]*\): (\d+) bytes at 0x([0-9a-f]+) '
                               r'(refused|went through|went through, no unit translates), '
                               r'result 0x([0-9a-f]+): PASS$')
TESTDEV_SKIPPED_LINE = re.compile(r'IOMMU test device: cases 2, 4 and 5 are skipped: no unit translates, ')
TESTDEV_PASS_LINE = re.compile(r'IOMMU test device: PASS, (\d+) cases$')
TESTDEV_FINAL_LINE = re.compile(r'IOMMU test device: (?:PASS|FAILED), ')

# The cases that must run, in order: number, bytes and outcome. Without an IOMMU
# the device writes to physical memory, so the driver only runs the two cases
# that stay inside its own memory (cases.c).
TESTDEV_TRANSLATED_CASES = ((1, 4, 'went through'), (2, 4, 'refused'), (3, 4, 'refused'),
                            (4, 8, 'refused'), (5, 4, 'refused'))
TESTDEV_DIRECT_CASES = ((1, 4, 'went through, no unit translates'), (3, 4, 'went through, no unit translates'))

# Case 6 follows them in the VTD_RESERVED_CASES. It has two transfers: to the
# reserved memory, and to the page behind it.
TESTDEV_RESERVED_CASES = TESTDEV_TRANSLATED_CASES + ((6, 4, 'went through'), (6, 4, 'refused'))

# The first and the last byte of that reserved memory. It is one page that OVMF lists
# as ACPI NVS memory. The page held the page tables of the first firmware phase, and
# nothing uses it after the firmware has built its own (docs/iommu-patch-5e.md). The
# image must be built with -DVALI_IOMMU_TESTDEV_RESERVED_ADDRESS=0x800000.
TESTDEV_RESERVED_MEMORY = (0x800000, 0x800fff)

# The lines of the UEFI program that swaps the DMAR table, in order. If a step fails
# it logs the line of DMAR_SWAP_FAILED and does not start the loader.
DMAR_SWAP_LINE = re.compile(r'DMAR swap: (removed the table of the firmware|installed the test table|'
                            r'starting the loader)(?:, (\d+) bytes)?')
DMAR_SWAP_STEPS = ['removed the table of the firmware', 'installed the test table', 'starting the loader']
DMAR_SWAP_FAILED = re.compile(r'(DMAR swap: FAILED, [^\r\n]+)[\r\n]')

# The kernel's lines about reserved memory entries: how many the table has
# (kernel/arch/x86/iommu/dmar.c), what a unit that waits for its start will map
# (units.c in that directory), and what a DMA domain maps
# (kernel/memory/dma/domain.c).
DMAR_LINE = re.compile(r'DMAR: host address width \d+ bits, flags 0x[0-9a-f]+, (\d+) units, (\d+) reserved memory '
                       r'entries, ')
VTD_RESERVED_LINE = re.compile(r'__LogReservedMemory: VT-d unit at [0-9a-f]+, segment \d+, will map reserved memory '
                               r'0x([0-9a-f]+) to 0x([0-9a-f]+) one to one')
DOMAIN_FIRMWARE_LINE = re.compile(r'__MapFirmwareRange: domain (\d+) maps firmware memory 0x([0-9a-f]+) to '
                                  r'0x([0-9a-f]+) one to one')

# The kernel's lines about functions that the unit passes through untranslated: the
# start of the unit names them (kernel/arch/x86/iommu/vtd/unit.c), and the connect of
# a function ends it (context.c in that directory).
VTD_PASSED_LINE = re.compile(r'__WarnFunctions: VT-d unit at [0-9a-f]+, segment \d+, passes these functions through '
                             r'until they are connected:((?: [0-9a-f]+:[0-9a-f]+\.[0-7])+)')
VTD_REMOVED_LINE = re.compile(r'__RemovePassThrough: VT-d unit at [0-9a-f]+ no longer passes '
                              r'([0-9a-f]+:[0-9a-f]+\.[0-7]) through')

# QEMU's line when it looks up again whether the unit translates a function. 0 means
# that the accesses of the function go to memory untranslated.
VTD_SWITCH_EVENT = re.compile(r'Device ([0-9a-f]+):([0-9a-f]+)\.([0-7]) switching address space '
                              r'\(iommu enabled=([01])\)')

# The device address of case 2, and the size of the buffer of cases 1, 4 and 5.
# Case 4 starts TESTDEV_OVERRUN_INSIDE bytes before the end of that buffer.
TESTDEV_UNMAPPED_ADDRESS = 0x8000
TESTDEV_BUFFER_SIZE = 0x1000
TESTDEV_OVERRUN_INSIDE = 4

# QEMU splits a transfer that the IOMMU refuses into accesses of this many bytes
# and asks the IOMMU for each one. The trace has every access. The refused part of
# each case is one access, as the SMMUv3 reports a fault for each and VT-d joins
# those of one transfer.
TESTDEV_ACCESS_SIZE = 4

# The --smmu-case and --vtd-case values that --iommu-testdev can run with.
TESTDEV_IOMMU_CASES = {'none': (None,), 'smmuv3': ('translated',),
                       'intel': ('translated', 'caching-mode') + VTD_RESERVED_CASES}

# The kernel's line for a refused access (__LogDeviceFault in
# kernel/memory/dma/domain.c). It logs the faults 1, 2, 4, 8 and so on of a
# domain and only counts the others.
DEVICE_FAULT_LINE = re.compile(r'DMAManagerReportFault: unit \S+ hardware ID (\d+) (.+) fault at device address '
                               r'0x([0-9a-f]+) \(code 0x([0-9a-f]+), fault (\d+) of this domain\)')

# deviced's line for the same event (services/deviced/core/dma-recovery.c). The
# kernel joins events that deviced has not read yet, so one line can stand for
# several faults.
DEVICED_FAULT_LINE = re.compile(r'DMA recovery: device (\d+) \(attachment \d+, generation \d+\) had a DMA access '
                                r'refused by the IOMMU')

# The code in the kernel's fault line for each kind of fault. VT-d has one reason
# for every refused write (5). The SMMUv3 has the events F_TRANSLATION (0x10) and
# F_PERMISSION (0x13).
FAULT_CODES = {'intel': {'no mapping': 0x5, 'permission': 0x5}, 'smmuv3': {'no mapping': 0x10, 'permission': 0x13}}

# The names of those two events in QEMU's trace.
SMMU_EVENT_NAMES = {'no mapping': 'SMMU_EVT_F_TRANSLATION', 'permission': 'SMMU_EVT_F_PERMISSION'}

# QEMU's line about the first refused access that it found in the page tables. It
# prints the line once and names no device. A domain never gives out the address
# of case 2, so only the test device can cause a line with it.
VTD_TESTDEV_ERROR = re.compile(rf'vtd_iova_to_sspte: detected sspte permission error '
                               rf'\(iova={TESTDEV_UNMAPPED_ADDRESS:#x}, ')

# PCI configuration registers and bits that the SMMU cases check.
PCI_COMMAND_REGISTER = 0x4
PCI_COMMAND_BUS_MASTER = 0x4
PCI_EXTENDED_CAPABILITIES = 0x100
PCI_EXTENDED_CAPABILITY_ACS = 0xD
PCI_ACS_CONTROL = 6
# The ACS controls deviced enables: source validation, request redirect,
# completion redirect and upstream forwarding.
PCI_ACS_ENABLED_BY_DEVICED = 0x1D

# Virtio device status bits (virtio 1.x, section 2.1).
VIRTIO_STATUS_DRIVER_OK = 0x4
VIRTIO_STATUS_FAILED = 0x80


def parse_domain_lines(text):
    """Collect the kernel's lines for each created domain.

    Returns the domains in log order and a list of problems: a domain logged
    twice, a requester or device line without its domain line, a count that
    does not match the lines, or a hardware ID that two domains use.
    """
    domains = {}
    problems = []
    for match in DOMAIN_LINE.finditer(text):
        domain = int(match[1])
        if domain in domains:
            problems.append(f'domain {domain} is logged twice')
            continue
        domains[domain] = {'domain': domain, 'manager': int(match[2]), 'unit': match[3],
                           'first_address': int(match[4], 16), 'last_address': int(match[5], 16),
                           'limit': int(match[6], 16), 'requester_count': int(match[7]),
                           'device_count': int(match[8]), 'window_count': int(match[9]),
                           'requesters': [], 'devices': []}
    for match in DOMAIN_REQUESTER_LINE.finditer(text):
        domain = domains.get(int(match[1]))
        if domain is None:
            problems.append(f'requester line without a domain line: {match[0]}')
            continue
        domain['requesters'].append({'segment': int(match[2]), 'requester': int(match[3], 16),
                                     'hardware_id': int(match[4], 16)})
    for match in DOMAIN_DEVICE_LINE.finditer(text):
        domain = domains.get(int(match[1]))
        if domain is None:
            problems.append(f'device line without a domain line: {match[0]}')
            continue
        domain['devices'].append(int(match[2]))
    users = {}
    for domain in domains.values():
        # deviced passes the memory windows of the PCI root in DmaDomainCreate.
        # The root of QEMU virt has memory windows, so a domain without them
        # could hand out device addresses that belong to PCI devices.
        if domain['window_count'] == 0:
            problems.append(f"domain {domain['domain']} got no PCI root memory windows")
        if len(domain['requesters']) != domain['requester_count']:
            problems.append(f"domain {domain['domain']} names {domain['requester_count']} requesters "
                            f"but has {len(domain['requesters'])} requester lines")
        if len(domain['devices']) != domain['device_count']:
            problems.append(f"domain {domain['domain']} names {domain['device_count']} devices "
                            f"but has {len(domain['devices'])} device lines")
        for requester in domain['requesters']:
            hardware_id = requester['hardware_id']
            if hardware_id in users and users[hardware_id] != domain['domain']:
                problems.append(f'hardware ID {hardware_id:#x} is in domain {users[hardware_id]} '
                                f"and in domain {domain['domain']}")
            users[hardware_id] = domain['domain']
    return list(domains.values()), problems


def check_function_group(text, domains, group):
    """Check that the functions of one PCI device without ACS share a domain.

    group holds their requester IDs in order. Exactly one domain must name
    them, with these requesters in this order and no others, and one device
    for each. deviced must not refuse any of them, and no line may say that a
    device lost its translated route.
    """
    names = [f'0:{requester >> 8}:{requester >> 3 & 0x1f}.{requester & 7}' for requester in group]
    owners = [domain for domain in domains
              if any(entry['segment'] == 0 and entry['requester'] in group for entry in domain['requesters'])]
    problems = []
    if len(owners) != 1:
        problems.append(f'the functions {names} are in {len(owners)} domains, not one')
    else:
        requesters = [entry['requester'] for entry in owners[0]['requesters']]
        if requesters != list(group) or len(owners[0]['devices']) != len(group):
            problems.append(f"domain {owners[0]['domain']} has the requesters {requesters} and the devices "
                            f"{owners[0]['devices']}, not one device for each of {names}")
    refused = [name for name in PCI_ISOLATION_REFUSED.findall(text) if name in names]
    if refused:
        problems.append(f'deviced refused functions of the group: {refused}')
    dropped = [line for line in text.splitlines() if '__DropTranslatedRoute:' in line]
    if dropped:
        problems.append(f'{len(dropped)} devices or groups lost their translated route, first: {dropped[0]}')
    return {'functions': names, 'domains': [domain['domain'] for domain in owners], 'problems': problems}


def read_trace_events(lines):
    """Split the lines of a QEMU trace into (event, arguments) pairs in trace order."""
    events = []
    for line in lines:
        match = re.search(r'\b((?:smmuv3|vtd|pci_cfg|virtio_set|virtio_blk|iommu_testdev)_[a-z_]+) (.*)$', line)
        if match is not None:
            events.append((match[1], match[2]))
    return events


def check_smmu_translations(events, domains):
    """Check the SMMU's translations against the kernel's domain lines.

    Every successful translation must be at stage 2, give a translated
    address that differs from the device address, come from a hardware ID
    that a domain names, and use a device address inside that domain's
    range. Every hardware ID of a domain needs a stream table entry update of
    its own. An update for a range of streams does not count: the kernel sends
    one for all streams (0 to 0xffffffff) when it starts the unit, before any
    domain exists. Aborts, bypasses, event records and errors are failures at
    any time. Translations with the unit disabled come from firmware before
    the kernel starts the unit, and only fail after the first successful
    translation.
    """
    problems = []
    # Each kind of bad translation is counted, with the first one as example.
    bad_translations = {}
    counts = {}
    translated = {}
    configured = set()
    configured_ranges = []
    disabled_before = disabled_after = 0
    ranges = {requester['hardware_id']: (domain['first_address'], domain['last_address'])
              for domain in domains for requester in domain['requesters']}
    for event, arguments in events:
        if not event.startswith('smmuv3_'):
            continue
        counts[event] = counts.get(event, 0) + 1
        if event == 'smmuv3_translate_success':
            match = re.search(r'sid=0x([0-9a-f]+) iova=0x([0-9a-f]+) translated=0x([0-9a-f]+) '
                              r'perm=0x[0-9a-f]+ stage=(\d+)', arguments)
            if match is None:
                problems.append(f'unreadable translation: {arguments}')
                continue
            stream, address, target, stage = (int(match[1], 16), int(match[2], 16),
                                              int(match[3], 16), int(match[4]))
            translated[stream] = translated.get(stream, 0) + 1
            kinds = []
            if stage != 2:
                kinds.append('translations not at stage 2')
            if address == target:
                kinds.append('translations with the device address equal to the translated address')
            if stream not in ranges:
                kinds.append('translations for a stream that no domain names')
            elif not ranges[stream][0] <= address <= ranges[stream][1]:
                kinds.append('translations outside the device address range of their domain')
            for kind in kinds:
                bad_translations.setdefault(kind, [0, arguments])[0] += 1
        elif event == 'smmuv3_translate_disable':
            if translated:
                disabled_after += 1
            else:
                disabled_before += 1
        elif event == 'smmuv3_cmdq_cfgi_ste':
            match = re.search(r'0x([0-9a-f]+)', arguments)
            if match is None:
                problems.append(f'unreadable stream table entry update: {arguments}')
                continue
            configured.add(int(match[1], 16))
        elif event == 'smmuv3_cmdq_cfgi_ste_range':
            # A range is kept as its two ends. Listing every stream of the
            # range 0 to 0xffffffff would need more memory than the host has.
            match = re.search(r'start=0x([0-9a-f]+) - end=0x([0-9a-f]+)', arguments)
            if match is None:
                problems.append(f'unreadable stream table range update: {arguments}')
                continue
            configured_ranges.append((int(match[1], 16), int(match[2], 16)))
    if not translated:
        problems.append('no successful SMMU translation')
    for kind, (count, example) in bad_translations.items():
        problems.append(f'{count} {kind}, first: {example}')
    if disabled_after:
        problems.append(f'{disabled_after} translations with the unit disabled after the first translation')
    for event in SMMU_ERROR_EVENTS:
        if counts.get(event):
            problems.append(f'{counts[event]} {event} entries')
    for hardware_id in ranges:
        if hardware_id not in configured:
            problems.append(f'hardware ID {hardware_id:#x} has no stream table entry update of its own')
    return {'event_counts': counts,
            'translations_by_stream': {f'{stream:#x}': count for stream, count in sorted(translated.items())},
            'stream_table_updates': [f'{stream:#x}' for stream in sorted(configured)],
            'stream_table_range_updates': [f'{first:#x}-{last:#x}' for first, last in configured_ranges],
            'disabled_before_first_translation': disabled_before,
            'problems': problems}


def check_vtd_translations(events, domains, reserved=None):
    """Check the VT-d unit's translations against the kernel's domain lines.

    Every translation must give an address that differs from the device
    address, come from a hardware ID that a domain names, and use a device
    address inside that domain's range. reserved is the exception, as (hardware
    ID, first address, last address): the reserved memory of one device, whose
    device address must equal the address. QEMU only traces a translation while
    the unit translates, so the DMA of firmware does not show. Every hardware
    ID of a domain needs a context cache invalidation of its own, which the
    kernel sends after it wrote the context entry. A refused access or a queue
    error is a failure at any time.
    """
    problems = []
    # Each kind of bad translation is counted, with the first one as example.
    bad_translations = {}
    counts = {}
    translated = {}
    reserved_count = 0
    configured = set()
    ranges = {requester['hardware_id']: (domain['first_address'], domain['last_address'])
              for domain in domains for requester in domain['requesters']}
    for event, arguments in events:
        if not event.startswith('vtd_'):
            continue
        counts[event] = counts.get(event, 0) + 1
        if event == 'vtd_dmar_translate':
            match = re.match(r'dev ([0-9a-f]+):([0-9a-f]+)\.([0-9a-f]+) iova 0x([0-9a-f]+) -> gpa 0x([0-9a-f]+) ',
                             arguments)
            if match is None:
                problems.append(f'unreadable translation: {arguments}')
                continue
            bus, slot, function, address, target = (int(value, 16) for value in match.groups())
            hardware_id = pci_requester_id(bus, slot, function)
            translated[hardware_id] = translated.get(hardware_id, 0) + 1
            kinds = []
            if reserved is not None and hardware_id == reserved[0] and reserved[1] <= address <= reserved[2]:
                reserved_count += 1
                if address != target:
                    kinds.append('translations of the reserved memory to another address')
            elif address == target:
                kinds.append('translations with the device address equal to the translated address')
            if hardware_id not in ranges:
                kinds.append('translations for a function that no domain names')
            elif not ranges[hardware_id][0] <= address <= ranges[hardware_id][1]:
                kinds.append('translations outside the device address range of their domain')
            for kind in kinds:
                bad_translations.setdefault(kind, [0, arguments])[0] += 1
        elif event == 'vtd_inv_desc_cc_devices':
            match = re.search(r'sid 0x([0-9a-f]+) fmask 0x0', arguments)
            if match is None:
                problems.append(f'unreadable context cache invalidation: {arguments}')
                continue
            configured.add(int(match[1], 16))
    for kind, (count, example) in bad_translations.items():
        problems.append(f'{count} {kind}, first: {example}')
    for event in VTD_ERROR_EVENTS:
        if counts.get(event):
            problems.append(f'{counts[event]} {event} entries')
    for hardware_id in ranges:
        if hardware_id not in configured:
            problems.append(f'hardware ID {hardware_id:#x} has no context cache invalidation of its own')
    return {'event_counts': counts,
            'translations_by_function': {f'{hardware_id:#x}': count
                                         for hardware_id, count in sorted(translated.items())},
            'reserved_translations': reserved_count,
            'context_invalidations': [f'{hardware_id:#x}' for hardware_id in sorted(configured)],
            'problems': problems}


def pci_requester_id(bus, slot, function):
    """The 16-bit requester ID of a PCI function."""
    return bus << 8 | slot << 3 | function


def find_requester(events, device):
    """The requester ID of the only PCI function of a QEMU device type, from its
    last configuration write in the trace, or None. The bus number of a function
    behind a root port is only right once firmware has numbered the port."""
    requester = None
    for event, arguments in events:
        match = re.match(re.escape(device) + r' ([0-9a-f]+):([0-9a-f]+)\.([0-9a-f]+) ', arguments)
        if event == 'pci_cfg_write' and match is not None:
            requester = pci_requester_id(*(int(value, 16) for value in match.groups()))
    return requester


def find_unit_errors(log):
    """The lines in which QEMU reports a refused access or an invalid queue entry
    of its VT-d model on its error output. They hold the name of a function of
    the model."""
    return [line for line in log.read_text(errors='replace').splitlines() if 'vtd_' in line]


def check_bus_mastering_refusal(events, connect_event):
    """Check that a refused disk never used DMA after deviced cleared its bus mastering.

    connect_event is the trace event of the invalidation that the kernel sends
    when it connects one device to a domain (smmuv3_cmdq_cfgi_ste or
    vtd_inv_desc_cc_devices). The invalidation for all devices at unit start is
    another event. deviced clears bus mastering before the kernel connects any
    device, so its write is the last one on the disk's command register that
    turns bus mastering off before the first connect_event. The firmware's own
    block I/O comes before that write. After it, bus mastering must stay off
    and no block request may complete. The virtio status must reach FAILED and
    never DRIVER_OK.
    """
    problems = []
    cleared_at = None
    previous = None
    for index, (event, arguments) in enumerate(events):
        if event == connect_event:
            break
        match = re.match(r'virtio-blk-pci [0-9a-f:.]+ @0x([0-9a-f]+) <- 0x([0-9a-f]+)$', arguments)
        if event != 'pci_cfg_write' or match is None or int(match[1], 16) != PCI_COMMAND_REGISTER:
            continue
        value = int(match[2], 16)
        if previous is not None and previous & PCI_COMMAND_BUS_MASTER and not value & PCI_COMMAND_BUS_MASTER:
            cleared_at = index
        previous = value
    if cleared_at is None:
        return {'bus_master_cleared': False, 'problems': ['no write that cleared bus mastering of the disk '
                                                          f'before the first {connect_event}']}
    enabled = completions = 0
    statuses = []
    for event, arguments in events[cleared_at + 1:]:
        match = re.match(r'virtio-blk-pci [0-9a-f:.]+ @0x([0-9a-f]+) <- 0x([0-9a-f]+)$', arguments)
        if (event == 'pci_cfg_write' and match is not None and int(match[1], 16) == PCI_COMMAND_REGISTER
                and int(match[2], 16) & PCI_COMMAND_BUS_MASTER):
            enabled += 1
        elif event == 'virtio_blk_req_complete':
            completions += 1
        elif event == 'virtio_set_status':
            statuses.append(int(re.search(r'val (\d+)', arguments)[1]))
    nonzero = [status for status in statuses if status != 0]
    if enabled:
        problems.append(f'bus mastering of the disk was turned on {enabled} times after deviced cleared it')
    if completions:
        problems.append(f'{completions} block requests completed after deviced cleared bus mastering')
    if any(status & VIRTIO_STATUS_DRIVER_OK for status in statuses):
        problems.append('the virtio status reached DRIVER_OK')
    if not nonzero or not nonzero[-1] & VIRTIO_STATUS_FAILED:
        problems.append(f'the virtio status does not end in FAILED: {statuses}')
    return {'bus_master_cleared': True, 'bus_master_enabled_after': enabled,
            'completions_after_clear': completions, 'virtio_statuses_after_clear': statuses,
            'problems': problems}


def check_unit_left_alone(events):
    """Check the trace of a run in which the kernel left the SMMU unit as firmware set it up.

    The kernel never starts the unit, so it sends no command to it and the
    unit never translates. QEMU lets DMA through a disabled unit and traces
    each access as a translation with the unit disabled. Only the firmware
    may use the disk: it sets the virtio status to DRIVER_OK, reads the OS
    from the disk and resets the disk (status 0) before the kernel runs.
    There must be such firmware DMA, which shows that the unit sits in front
    of the disk. After that reset no translation with the unit disabled and
    no block request completion may appear, and the disk must not reach
    DRIVER_OK again.
    """
    problems = []
    counts = {}
    firmware_ready = False
    reset_at = None
    disabled_before = disabled_after = completions_after = driver_ok_after = 0
    for index, (event, arguments) in enumerate(events):
        if event.startswith('smmuv3_'):
            counts[event] = counts.get(event, 0) + 1
        if event == 'virtio_set_status':
            status = int(re.search(r'val (\d+)', arguments)[1])
            if reset_at is None and status & VIRTIO_STATUS_DRIVER_OK:
                firmware_ready = True
            elif reset_at is None and firmware_ready and status == 0:
                reset_at = index
            elif reset_at is not None and status & VIRTIO_STATUS_DRIVER_OK:
                driver_ok_after += 1
        elif event == 'smmuv3_translate_disable':
            if reset_at is None:
                disabled_before += 1
            else:
                disabled_after += 1
        elif event == 'virtio_blk_req_complete' and reset_at is not None:
            completions_after += 1
    if counts.get('smmuv3_translate_success'):
        problems.append(f"{counts['smmuv3_translate_success']} successful SMMU translations")
    for event in ('smmuv3_cmdq_cfgi_ste', 'smmuv3_cmdq_cfgi_ste_range') + SMMU_ERROR_EVENTS:
        if counts.get(event):
            problems.append(f'{counts[event]} {event} entries')
    if reset_at is None:
        problems.append('the firmware never reset the disk after it reached DRIVER_OK')
    if not disabled_before:
        problems.append('no firmware DMA through the disabled unit')
    if disabled_after:
        problems.append(f'{disabled_after} translations with the unit disabled after the firmware reset the disk')
    if completions_after:
        problems.append(f'{completions_after} block requests completed after the firmware reset the disk')
    if driver_ok_after:
        problems.append('the virtio status reached DRIVER_OK after the firmware reset the disk')
    return {'event_counts': counts, 'disabled_before_firmware_reset': disabled_before,
            'disabled_after_firmware_reset': disabled_after,
            'completions_after_firmware_reset': completions_after, 'problems': problems}


def capture_acpi_x86(qmp, serial, output, signatures):
    """Copy the ACPI tables with the given signatures from guest memory into
    acpi/. The kernel logs the address and length of every table. The VM must
    be stopped."""
    directory = output / 'acpi'
    directory.mkdir()
    for signature in signatures:
        match = re.search(rf'ACPI: {signature} 0x([0-9a-f]+) (\d+) bytes', serial)
        if match is None:
            raise RuntimeError(f'The kernel did not list an ACPI table {signature}')
        path = directory / f'{signature}-0.bin'
        qmp('pmemsave', {'val': int(match[1], 16), 'size': int(match[2]), 'filename': str(path)})
        data = path.read_bytes()
        if len(data) != int(match[2]) or data[:4] != signature.encode() or sum(data) & 0xff:
            raise RuntimeError(f'Captured ACPI table failed validation: {signature}')


def capture_pci_config(qmp, output, bus, device, function):
    """Copy 4 KiB of one function's configuration space through the ECAM window of the MCFG.

    Needs the tables of capture_acpi or capture_acpi_x86. The VM must be stopped.
    """
    mcfg = next((output / 'acpi').glob('MCFG-*.bin')).read_bytes()
    for offset in range(44, len(mcfg), 16):
        base, segment, first_bus, last_bus = struct.unpack_from('<QHBB', mcfg, offset)
        if segment == 0 and first_bus <= bus <= last_bus:
            address = base + (((bus - first_bus) << 20) | (device << 15) | (function << 12))
            path = output / f'pci-config-{bus:02x}-{device:02x}-{function:x}.bin'
            qmp('pmemsave', {'val': address, 'size': 4096, 'filename': str(path)})
            return path.read_bytes()
    raise RuntimeError(f'MCFG has no ECAM window for bus {bus:#x}')


def check_root_port_acs(qmp, output, events):
    """Check that deviced enabled ACS on the root port in front of the disk.

    The ACS capability is found by walking the root port's extended
    capability list in its configuration space. The trace must have a write
    of PCI_ACS_ENABLED_BY_DEVICED to its control register, and the register
    must hold that value at the end of the run.
    """
    match = next((re.match(r'pcie-root-port (([0-9a-f]+):([0-9a-f]+)\.([0-9a-f]))', arguments)
                  for event, arguments in events if event == 'pci_cfg_write'
                  and arguments.startswith('pcie-root-port ')), None)
    if match is None:
        return {'problems': ['the trace has no configuration write to the root port']}
    port = match[1]
    config = capture_pci_config(qmp, output, int(match[2], 16), int(match[3], 16), int(match[4], 16))
    # Each extended capability header holds the capability ID in bits 0-15
    # and the offset of the next one in bits 20-31. The seen set stops a list
    # that loops.
    capability = PCI_EXTENDED_CAPABILITIES
    acs = None
    seen = set()
    while capability and capability not in seen and capability + 8 <= len(config):
        seen.add(capability)
        header = struct.unpack_from('<I', config, capability)[0]
        if header & 0xFFFF == PCI_EXTENDED_CAPABILITY_ACS:
            acs = capability
            break
        capability = (header >> 20) & 0xFFC
    if acs is None:
        return {'root_port': port, 'problems': ['the root port has no ACS capability']}
    control = acs + PCI_ACS_CONTROL
    value = struct.unpack_from('<H', config, control)[0]
    expected = f'pcie-root-port {port} @0x{control:x} <- 0x{PCI_ACS_ENABLED_BY_DEVICED:x}'
    writes = [arguments for event, arguments in events if event == 'pci_cfg_write' and arguments == expected]
    problems = []
    if not writes:
        problems.append(f'no write of {PCI_ACS_ENABLED_BY_DEVICED:#x} to the ACS control register at {control:#x}')
    if value != PCI_ACS_ENABLED_BY_DEVICED:
        problems.append(f'the ACS control register holds {value:#x} at the end of the run')
    return {'root_port': port, 'acs_capability': f'{acs:#x}', 'acs_control_register': f'{control:#x}',
            'acs_control_value': f'{value:#x}', 'acs_control_writes': len(writes), 'problems': problems}


def check_iort_identifiers(output):
    """List the IORT nodes and check that their identifiers are unique.

    Revision 5 of the table requires unique identifiers, and the kernel
    refuses a table without them.
    """
    table = next((output / 'acpi').glob('IORT-*.bin')).read_bytes()
    count, offset = struct.unpack_from('<II', table, 36)
    nodes = []
    # The loop stops at the end of the table, so a wrong node count or
    # length in the table cannot make it run longer than the table.
    for _ in range(count):
        if offset + 8 > len(table):
            break
        kind, length, revision, identifier = struct.unpack_from('<BHBI', table, offset)
        nodes.append({'type': kind, 'revision': revision, 'identifier': identifier})
        if length < 8:
            break
        offset += length
    problems = []
    if len(nodes) != count:
        problems.append(f'the IORT names {count} nodes, but only {len(nodes)} fit in the table')
    identifiers = [node['identifier'] for node in nodes]
    if table[8] == 5 and len(set(identifiers)) != len(identifiers):
        problems.append(f'IORT revision 5 node identifiers are not unique: {identifiers}')
    return {'revision': table[8], 'nodes': nodes, 'problems': problems}


# The devices of QEMU virt's DSDT that have a _HID, with the role the ACPI
# device bus of deviced gives them (docs/acpi-device-bus-design.md, stage
# B1): P published, K kernel managed, S skipped. Recorded from QEMU 11.1 with
# the 4 CPUs of this runner. QEMU lists no PL031 and no PL061. The PCI root's
# slots (S00_, ...) have only _ADR and are companions, so they are not here.
QEMU_VIRT_ACPI_DEVICES = dict(
    [('\\_SB_.C%03X' % cpu, 'S') for cpu in range(4)] +
    [('\\_SB_.COM0', 'K'), ('\\_SB_.FWCF', 'P')] +
    [('\\_SB_.VR%02d' % slot, 'P') for slot in range(32)] +
    [('\\_SB_.L%03d' % link, 'S') for link in range(4)] +
    [('\\_SB_.PCI0', 'S'), ('\\_SB_.PCI0.RES0', 'P'), ('\\_SB_.GED_', 'S'), ('\\_SB_.PWRB', 'P'),
     ('\\_SB_.GEDD', 'P')])

# With a second serial port (--second-serial), QEMU virt also lists COM1, a
# second PL011 (ARMH0011, _UID 1, 0x9040000, SPI 8), which the bus publishes.
# It adds one published device, one memory range and one interrupt.
QEMU_VIRT_SECOND_SERIAL = {'\\_SB_.COM1': 'P'}

# The counts of the bus summary (published, kernel, skipped) and of the
# resource summary (devices, memory, ports, interrupts, extended SPI,
# connections, unsupported, _CRS failed, without _CRS), without and with the
# second serial port.
QEMU_VIRT_BUS_COUNTS = {False: ('36', '1', '10'), True: ('37', '1', '10')}
QEMU_VIRT_RESOURCE_COUNTS = {False: ('37', '34', '0', '33', '0', '0', '1', '0', '2'),
                             True: ('38', '35', '0', '34', '0', '0', '1', '0', '2')}


def check_acpi_bus(text, second_serial=False):
    """Checks the ACPI device bus of deviced against QEMU virt's device list:
    the role of each device with a _HID in the trace lines, the PL011 (the
    SPCR console) kernel managed, and a summary without failures. Then the
    resources of the PL011 and the summary of the resources (stage B2).
    second_serial says that QEMU was given a second serial port, so COM1 is
    listed too."""
    problems = []
    expected = dict(QEMU_VIRT_ACPI_DEVICES, **(QEMU_VIRT_SECOND_SERIAL if second_serial else {}))
    roles = dict((match[2], match[1]) for match in
                 re.finditer(r'acpi: dev (\S) (\S+) ids=(?!-)\S+ ', text))
    if roles != expected:
        missing = sorted(set(expected) - set(roles))
        extra = sorted(set(roles) - set(expected))
        changed = sorted(path for path in set(roles) & set(expected)
                         if roles[path] != expected[path])
        problems.append(f'ACPI devices differ: missing {missing}, extra {extra}, other role {changed}')
    if not re.search(r'acpi: kernel managed: COM0:ARMH0011 console\r?$', text, re.MULTILINE):
        problems.append('the PL011 console is not kernel managed')
    summary = re.search(r'acpi: bus: (\d+) devices, published (\d+), kernel (\d+), companions (\d+), '
                        r'skipped (\d+), no ID (\d+), _STA hidden (\d+) below (\d+) failed (\d+), '
                        r'refused (\d+), with _DEP (\d+)', text)
    if summary is None:
        problems.append('no ACPI device bus summary line')
    elif summary.group(2, 3, 5) != QEMU_VIRT_BUS_COUNTS[second_serial] or summary.group(9, 10) != ('0', '0'):
        problems.append('unexpected ACPI device bus summary: ' + summary[0])
    # Stage B2: the resources of _CRS. The PL011 is kernel managed, and its
    # resources are read all the same (serial log only). RES0 holds the ECAM
    # window as a producer range, which is not kept. PWRB and GEDD have no
    # _CRS.
    if not re.search(r'acpi: res \\_SB_\.COM0 mem=0x9000000\+0x1000 io=- irq=33L conn=0 unsupported=0\r?$', text,
                     re.MULTILINE):
        problems.append('the resources of the PL011 are not in the serial log')
    resources = re.search(r'acpi: resources: (\d+) devices, memory (\d+), ports (\d+), interrupts (\d+) '
                          r'\(extended SPI (\d+)\), connections (\d+), unsupported (\d+), _CRS failed (\d+), '
                          r'without _CRS (\d+)', text)
    if resources is None:
        problems.append('no ACPI resources summary line')
    elif resources.groups() != QEMU_VIRT_RESOURCE_COUNTS[second_serial]:
        problems.append('unexpected ACPI resources summary: ' + resources[0])
    return problems


def check_acpi_arm64(text, smmu_case, second_serial=False):
    """Checks deviced's ACPI lines on QEMU virt: the table line, the namespace
    summary, the PCI root and the devices of the ACPI device bus
    (check_acpi_bus), which the kernel's checkpoint runner
    (testing/acpi/boot_arm64.py) can't see.

    smmu_case is the --smmu-case of the run, or None without an SMMU. It
    decides the DMA answer the root line must show. Without an SMMU the root
    has direct DMA. Behind a started unit it is translated. Behind the unit
    of unsupported-unit, which the kernel leaves alone, the root gets no DMA
    and the line shows "none" with OS_ENOTSUPPORTED (8). second_serial is
    passed to check_acpi_bus."""
    if smmu_case is None:
        expected_dma = r'direct \(0\)'
    elif smmu_case == 'unsupported-unit':
        expected_dma = r'none \(8\)'
    else:
        expected_dma = r'translated \(0\)'
    if not re.search(r'acpi: \d+ tables from RSDP 0x[0-9a-f]+, 0 unreadable', text):
        return ['deviced did not list the ACPI tables']
    problems = []
    summary = re.search(r'acpi: AML runs in deviced: (\d+) AML tables, (\d+) devices, '
                        r'failed _INI (\d+) _STA (\d+) other (\d+)', text)
    if summary is None:
        problems.append('no namespace summary line from deviced')
    elif int(summary[2]) == 0 or summary.group(3, 4, 5) != ('0', '0', '0'):
        problems.append('unexpected namespace summary: ' + summary[0])
    if not re.search(r'acpi: PCI root \\_SB_\.PCI0 segment 0 buses 00-ff, \d+ windows, DMA ' + expected_dma,
                     text):
        problems.append('deviced did not log the PCI root of QEMU virt with DMA ' +
                        expected_dma.replace('\\', ''))
    problems += check_acpi_bus(text, second_serial)
    return problems


def check_namespace_failures(text, expected_ini):
    """Checks deviced's namespace summary on AMD64 when a table that adds
    failing methods was given (--acpitable): the number of failed _INI
    methods must be expected_ini, the other counts 0."""
    summary = re.search(r'acpi: AML runs in deviced: (\d+) AML tables, (\d+) devices, '
                        r'failed _INI (\d+) _STA (\d+) other (\d+)', text)
    if summary is None:
        return ['no namespace summary line from deviced']
    if summary.group(3, 4, 5) != (str(expected_ini), '0', '0'):
        return [f'expected failed _INI {expected_ini} _STA 0 other 0: ' + summary[0]]
    return []


# The line of the ACPI device bus for the device of
# testing/acpi/input_waiting_ssdt.py, which waits for its I2C and GPIO
# controllers (stage N3 of docs/acpi-input-design.md).
WAITING_LINE = 'acpi: 1 device waits for controllers: TIHD'
WAITING_SERIAL_LINE = 'acpi: wait \\_SB_.TIHD for TI2C,TGPI'


def check_waiting_device(text):
    """With --expect-waiting: the HID over I2C device of the test SSDT and its
    two controllers are published, the bus names the device once as waiting
    for both controllers, it read the device's _DSM, and nothing of the bus
    or of the three devices is a warning or an error."""
    problems = []
    lines = [(match[1], match[3]) for match in USB_INPUT_LOG_LINE.finditer(text)]
    for path in ('\\_SB_.TIHD', '\\_SB_.TI2C', '\\_SB_.TGPI'):
        if not re.search(r'acpi: dev P %s ' % re.escape(path), text):
            problems.append(f'{path} was not published')
    waiting = [message for level, message in lines if re.match(r'acpi: \d+ devices? waits? for controllers', message)]
    if waiting != [WAITING_LINE]:
        problems.append(f'expected the one line "{WAITING_LINE}": {waiting}')
    if any(level == 'trace' for level, message in lines if message == WAITING_LINE):
        problems.append('the waiting line is not shown on the screen')
    if [message for level, message in lines if message.startswith('acpi: wait \\')] != [WAITING_SERIAL_LINE]:
        problems.append(f'expected the one serial line "{WAITING_SERIAL_LINE}"')
    bad = [message for level, message in lines
           if level in ('warn', 'error') and (message.startswith('acpi:') or re.search(r'TIHD|TI2C|TGPI', message))]
    if bad:
        problems.append('warnings or errors: ' + '; '.join(bad[:5]))
    if re.search(r'binding its driver', text):
        problems.append('a device was released, although no controller has a driver')
    return problems


# What the run with --pci-acpi-node logs: the lines of the test driver
# testing/modules/pci-acpi-node, and those of deviced about the function 0:6.0,
# its ACPI node and the child devices of testing/acpi/pci_node_ssdt.py.
PCI_NODE_FOUND_LINE = 'PCI: 0:0:6.0 has the ACPI node \\_SB_.PCI0.S30_'
PCI_NODE_WAITING_LINE = 'acpi: 2 devices wait for controllers: PCI0.S30_.TCHD PCI0.S30_.TPIN'
PCI_NODE_TIMING_LINE = 'PCI ACPI node test: TMNG returned 440, 591, 30'
PCI_NODE_CONTROLLER_LINE = 'acpi: \\_SB_.PCI0.S30_ works as a controller (gpio no, i2c yes)'
PCI_NODE_RELEASED_LINE = 'acpi: \\_SB_.PCI0.S30_.TCHD has its controllers, binding its driver'
# TPIN also names a GPIO controller, which never comes.
PCI_NODE_STILL_LINE = 'acpi: \\_SB_.PCI0.S30_.TPIN still waits for gpio PCI0.S30_.TGPC'
PCI_NODE_PASS_LINE = 'PCI ACPI node test: PASS, 12 checks'


def check_pci_acpi_node(text):
    """With --pci-acpi-node: deviced found the node of 0:6.0, the method of the node
    returned its three integers to the driver, and the child device waited until the
    driver enabled the controller of the node and was released once. The second child still
    waits then, for its GPIO controller, and a debug line says so once. Every line must be
    there once, those of deviced in this order, and the driver must report no wrong
    result."""
    problems = []
    messages = [match[3] for match in USB_INPUT_LOG_LINE.finditer(text)]
    last = -1
    for line in (PCI_NODE_FOUND_LINE, PCI_NODE_WAITING_LINE, PCI_NODE_CONTROLLER_LINE, PCI_NODE_RELEASED_LINE,
                 PCI_NODE_STILL_LINE):
        if messages.count(line) != 1:
            problems.append(f'expected "{line}" once, found it {messages.count(line)} times')
            continue
        if messages.index(line) < last:
            problems.append(f'"{line}" came too early')
        last = messages.index(line)
    still = [match[3] for match in USB_INPUT_LOG_LINE.finditer(text)
             if ' still waits for ' in match[3] and match[1] == 'debug']
    if still != [PCI_NODE_STILL_LINE]:
        problems.append(f'expected one debug line that a device still waits: {still}')
    # The driver starts before the ACPI device bus is published, so its own lines have
    # no fixed place among those of deviced.
    for line in (PCI_NODE_TIMING_LINE, PCI_NODE_PASS_LINE):
        if messages.count(line) != 1:
            problems.append(f'expected "{line}" once, found it {messages.count(line)} times')
    wrong = [message for message in messages if re.match(r'PCI ACPI node test: .*(answered|FAILED|failed|can\'t)', message)]
    if wrong:
        problems.append('the test driver reports: ' + '; '.join(wrong[:5]))
    return problems


# What deviced logs about ACPI on the two AMD64 machines (stage A4 of
# docs/acpi-device-bus-design.md). Recorded from QEMU 11.1 with OVMF and the 4
# CPUs of this runner: the event registers of the SCI (PM1a and GPE0), the
# PCI link devices that were set up, the counts of the bus summary
# (published, kernel, skipped) and the devices the bus publishes (P) or
# leaves to the kernel (K). With --acpitable the table adds devices, so the
# device list and the counts are not compared then.
QEMU_X86_ACPI = {
    'q35': {'event_registers': 9, 'links': 8, 'bus': ('6', '2', '21'),
            'devices': {'\\_SB_.DRAC': 'P', '\\_SB_.PCI0.FWCF': 'P', '\\_SB_.PCI0.SF8_.COM1': 'P',
                        '\\_SB_.PCI0.SF8_.KBD_': 'P', '\\_SB_.PCI0.SF8_.LPT1': 'P',
                        '\\_SB_.PCI0.SF8_.MOU_': 'P', '\\_SB_.HPET': 'K', '\\_SB_.PCI0.SF8_.RTC_': 'K'}},
    'pc': {'event_registers': 3, 'links': 5, 'bus': ('6', '2', '10'),
           'devices': {'\\_SB_.PCI0.FWCF': 'P', '\\_SB_.PCI0.S08_.COM1': 'P', '\\_SB_.PCI0.S08_.FDC0': 'P',
                       '\\_SB_.PCI0.S08_.KBD_': 'P', '\\_SB_.PCI0.S08_.LPT1': 'P',
                       '\\_SB_.PCI0.S08_.MOU_': 'P', '\\_SB_.HPET': 'K', '\\_SB_.PCI0.S08_.RTC_': 'K'}},
}


def check_acpi_x86(text, machine, extra_table, expected_ini, expected_dma):
    """Checks what deviced logs about ACPI on QEMU q35 and pc: the tables,
    the SCI, the PCI link devices, the namespace summary, the PCI root, and
    the summary and devices of the ACPI device bus (QEMU_X86_ACPI).
    extra_table says that --acpitable added a table, expected_ini is the
    --expect-failed-ini value or None. check_namespace_failures checks the
    namespace summary when expected_ini is given. expected_dma is the DMA
    answer the line of the PCI root must show: "direct" or "translated"."""
    expected = QEMU_X86_ACPI[machine]
    problems = []
    if not re.search(r'acpi: \d+ tables from RSDP 0x[0-9a-f]+, 0 unreadable', text):
        return ['deviced did not list the ACPI tables']
    if not re.search(r'acpi: SCI on IRQ 9, 2 event blocks, %d event registers' % expected['event_registers'], text):
        problems.append(f"no SCI line with {expected['event_registers']} event registers")
    if not re.search(r'acpi: %d PCI links set up' % expected['links'], text):
        problems.append(f"deviced did not set up {expected['links']} PCI links")
    if expected_ini is None:
        problems += check_namespace_failures(text, 0)
    if not re.search(r'acpi: PCI root \\_SB_\.PCI0 segment 0 buses 00-ff, \d+ windows, DMA %s \(0\)' % expected_dma,
                     text):
        problems.append(f'deviced did not log the PCI root with {expected_dma} DMA')
    summary = re.search(r'acpi: bus: (\d+) devices, published (\d+), kernel (\d+), companions (\d+), '
                        r'skipped (\d+), no ID (\d+), _STA hidden (\d+) below (\d+) failed (\d+), '
                        r'refused (\d+), with _DEP (\d+)', text)
    if summary is None:
        problems.append('no ACPI device bus summary line')
    elif summary.group(9, 10) != ('0', '0') or (not extra_table and summary.group(2, 3, 5) != expected['bus']):
        problems.append('unexpected ACPI device bus summary: ' + summary[0])
    if not extra_table:
        roles = dict((match[2], match[1]) for match in re.finditer(r'acpi: dev ([PK]) (\S+) ', text))
        if roles != expected['devices']:
            problems.append(f"published and kernel managed ACPI devices differ: {sorted(roles.items())}")
    return problems


def check_acpi_power(text, expect_ecdt=False):
    """Checks deviced and powerd log lines for the EC, battery, and AC adapter
    tables generated by testing/acpi/battery_ec_ssdt.py."""
    problems = []
    if expect_ecdt and 'acpi: EC \\_SB_.EC0_ from ECDT (cmd=0x66 data=0x62 gpe=0x5 uid=0)' not in text:
        problems.append('deviced did not initialize EC0 from ECDT')
    ec_line = 'acpi: EC \\_SB_.EC0_ bound (ECDT matched, cmd=0x66 data=0x62 gpe=0x5 glk=0)' if expect_ecdt else \
              'acpi: EC \\_SB_.EC0_ bound (cmd=0x66 data=0x62 gpe=0x5 glk=0)'
    if ec_line not in text:
        problems.append(f'deviced did not bind EC0 ({ec_line})')
    for marker in (
        'acpi: battery \\_SB_.BAT0: present state=0x2 75% model=VALI-BAT0',
        'acpi: battery \\_SB_.BAT1: present state=0x1 50% model=VALI-BAT1',
        'acpi: AC adapter \\_SB_.AC0_: online',
        'powerd: battery \\_SB_.BAT0 (id 1): present state=0x2 75%',
        'powerd: battery \\_SB_.BAT1 (id 2): present state=0x1 50%',
        'powerd: AC adapter \\_SB_.AC0_ (id 1): online',
    ):
        if marker not in text:
            problems.append(f'missing ACPI power line: {marker}')
    return problems


def press_power_button(qmp, serial, process):
    """Presses the ACPI power button (QMP system_powerdown) once and waits up
    to 30 seconds for deviced's line. deviced only logs a press, so the
    machine must still run 5 seconds later."""
    pattern = r'acpi: power button pressed'
    before = len(re.findall(pattern, serial.read_text(errors='replace')))
    pressed = time.monotonic()
    qmp('system_powerdown')
    logged = None
    while time.monotonic() - pressed < 30:
        if len(re.findall(pattern, serial.read_text(errors='replace'))) > before:
            logged = round(time.monotonic() - pressed, 1)
            break
        time.sleep(0.5)
    time.sleep(5)
    running = process.poll() is None and qmp('query-status').get('status') == 'running'
    return {'logged_after_seconds': logged, 'still_running': running}


# deviced's line for a PCI root, with the DMA answer of the kernel for it.
ROOT_DMA_LINE = re.compile(r'acpi: PCI root \S+ segment \d+ buses \S+, \d+ windows, DMA (direct|translated) \(0\)')


XHCI_IDENTITY_LINE = re.compile(r'XHCI \d+: xHCI \d+\.\d+, \d+ slots, \d+ ports, \d+ interrupters, '
                                r'(?:32|64)-byte contexts')


USB_REGISTERED_LINE = re.compile(r'\[usb\] \[\d+:\d+\] \S+ device [0-9a-f]{4}:[0-9a-f]{4} class [0-9a-f]{2} '
                                 r'at address \d+, registered as device \d+')


MSD_STARTED_LINE = re.compile(r'MSD device \d+: .*, \d+ sectors of \d+ bytes')


def check_xhci_devices(text, high_speed=False):
    """With --xhci-devices: the xHCI driver started, usbd registered a USB
    device on the controller, and the USB stack enumerated both devices, so
    deviced started the HID driver for the keyboard and the mass storage
    driver for the disk. A device is only registered after the commands of
    its enumeration completed, and their completions come through the
    controller's interrupt, so the registered line also shows that the
    interrupts of the controller arrive."""
    problems = []
    if not XHCI_IDENTITY_LINE.search(text):
        problems.append('the xHCI driver logged no identity line')
    if not USB_REGISTERED_LINE.search(text):
        problems.append('usbd registered no USB device on the xHCI controller')
    for module in ('hid.dll', 'msd.dll'):
        if not re.search(r'PmCreateProcess\(path=\S*/modules/' + re.escape(module), text):
            problems.append(f'{module} was not started, the USB device was not enumerated')
    # The mass storage start ends with one debug line that names the disk.
    if not MSD_STARTED_LINE.search(text):
        problems.append('the mass storage driver logged no started line for the USB disk')
    if high_speed and not re.search(r'\[usb\] \[\d+:\d+\] high-speed device [0-9a-f]{4}:[0-9a-f]{4} class 08', text):
        problems.append('the USB disk was not enumerated at high speed')
    return problems


XHCI_PORTS_LINE = re.compile(r'XHCI \d+: xHCI \S+ \d+ slots, (\d+) ports, ')


def parse_usb_ports(value):
    """The two numbers of --usb-ports. QEMU's controller has at most 15 ports of a kind."""
    match = re.fullmatch(r'(\d+),(\d+)', value)
    if match is None or not all(1 <= int(count) <= 15 for count in match.groups()):
        raise argparse.ArgumentTypeError('two port counts from 1 to 15 are needed, for example 15,15')
    return int(match.group(1)), int(match.group(2))


def check_usb_ports(text, ports):
    """With --usb-ports: a controller reports every root port, and the driver uses all of
    them. The keyboard and the mouse prove the ports above 16, as QEMU's USB 2 ports
    come after its USB 3 ports (check_xhci_devices, exercise_usb_input)."""
    problems = []
    counts = [int(count) for count in XHCI_PORTS_LINE.findall(text)]
    if sum(ports) not in counts:
        problems.append(f'no xHCI controller reports {sum(ports)} ports, but {counts}')
    limited = re.search(r'XHCI: limiting exposed root ports from \d+ to \d+', text)
    if limited is not None:
        problems.append(f'the driver does not use every root port: {limited.group(0)}')
    return problems


# QEMU's usb-net device (hw/usb/dev-network.c): vendor 0525, product a4a2,
# full speed, communications device class. Its first configuration is RNDIS
# and its second one CDC-ECM. usbd counts configurations from 0.
USB_NET_CHOICE_LINE = re.compile(r'\[usb\] \[\d+:\d+\] device 0525:a4a2 has 2 configurations, '
                                 r'number 1 is selected')
USB_NET_REGISTERED_LINE = re.compile(r'\[usb\] \[\d+:\d+\] full-speed device 0525:a4a2 class 02 '
                                     r'at address \d+, registered as device \d+')


# QEMU's usb-hub (hw/usb/dev-hub.c): vendor 0409, product 55aa, a USB 1.1 hub
# with 8 ports. The hub driver logs one line when it has set a hub up.
USB_HUB_REGISTERED_LINE = re.compile(r'\[usb\] \[\d+:\d+\] full-speed device 0409:55aa class 09 '
                                     r'at address (\d+), registered as device \d+')
USB_HUB_START_LINE = re.compile(r'USB hub \d+: usb 0409:55aa USB 2 hub with 8 ports')


def check_usb_hub(text, with_mouse):
    """With --usb-hub: usbd enumerated QEMU's hub, the hub driver set it up as
    a USB 2 hub with 8 ports, and the keyboard (and the mouse of --usb-input)
    was enumerated on a port of that hub, not on a root port."""
    problems = []
    hub = USB_HUB_REGISTERED_LINE.search(text)
    if not hub:
        return ['usbd did not register the USB hub as a full-speed device of class 09']
    if not USB_HUB_START_LINE.search(text):
        problems.append('the hub driver logged no start line for the USB hub')
    behind = re.findall(rf'\[usb\] \[{hub[1]}:\d+\] \S+ device 0627:0001 class 03 at address \d+, registered', text)
    wanted = 2 if with_mouse else 1
    if len(behind) < wanted:
        problems.append(f'{len(behind)} of {wanted} input devices were enumerated behind the hub')
    return problems


def check_usb_net(text):
    """With --usb-net: usbd read both configurations of the USB network
    device, passed over the RNDIS one and selected CDC-ECM, and the device is
    registered with the communications class. No line may say that one of its
    configurations could not be read."""
    problems = []
    if not USB_NET_CHOICE_LINE.search(text):
        problems.append('usbd did not select the second configuration (CDC-ECM) of the USB network device')
    if not USB_NET_REGISTERED_LINE.search(text):
        problems.append('the USB network device was not registered as a full-speed device of class 02')
    if re.search(r'\[usb\] \[\d+:\d+\] configuration \d+ of \d+ could not be read', text):
        problems.append('usbd could not read a configuration of a USB device')
    return problems


def check_guest_errors(path):
    """Split QEMU's guest error log into lines of its ITS or GICv3 model and others."""
    lines = path.read_text(errors='replace').splitlines() if path.exists() else []
    gic = [line for line in lines if GIC_ERROR.match(line)]
    other = [line for line in lines if not GIC_ERROR.match(line)]
    problems = ['QEMU\'s ITS or GICv3 model refused the kernel: ' + '; '.join(gic[:5])] if gic else []
    return {'gic_lines': gic, 'other_lines': other, 'problems': problems}


def check_message_interrupts(iommu, text):
    """Check the interrupt mode that the PCI drivers of an ARM64 run selected.

    Every driver must select MSI-X, on a controller that the kernel created
    for its function through the ITS, and the ITS must have mapped the
    function's device, which happens on its first message. An interrupt that
    never arrives leaves the disk without completions, which the shared
    checks see. Without an IOMMU the function writes to the physical doorbell,
    and no domain maps one. Behind a started SMMU the function writes through
    its DMA domain, so the domain of its requester must map the ITS doorbell
    page (stage I5 of docs/gic-its-lpi-design.md).
    """
    functions = {int(match[5]): {'segment': int(match[1]), 'requester': match[2], 'its': int(match[3]),
                                 'device_id': int(match[4]), 'doorbell': match[6]}
                 for match in ITS_FUNCTION_LINE.finditer(text)}
    mapped = {(int(match[1]), int(match[2])) for match in ITS_DEVICE_MAPPED_LINE.finditer(text)}
    selections = [{'device': int(match[1]), 'mode': match[2], 'count': int(match[3]),
                   'controller': int(match[4])} for match in PCI_IRQ_LINE.finditer(text)]
    doorbells = [{'domain': int(match[1]), 'page': int(match[2], 16), 'device_address': int(match[3], 16)}
                 for match in DOMAIN_DOORBELL_LINE.finditer(text)]
    domains, _ = parse_domain_lines(text)
    expected = 'translated' if iommu == 'smmuv3' else 'physical'
    problems = []
    if not selections:
        problems.append('no driver selected a PCI interrupt mode')
    if iommu != 'smmuv3' and doorbells:
        problems.append('a domain mapped a doorbell without an IOMMU')
    for selection in selections:
        function = functions.get(selection['controller'])
        if selection['mode'] != 'MSI-X':
            problems.append(f"device {selection['device']} selected {selection['mode']}, not MSI-X")
            continue
        if function is None:
            problems.append(f"device {selection['device']} uses controller {selection['controller']}, "
                            'which the ITS did not create')
            continue
        if (function['its'], function['device_id']) not in mapped:
            problems.append(f"the ITS never mapped DeviceID {function['device_id']} of device "
                            f"{selection['device']}")
        if function['doorbell'] != expected:
            problems.append(f"device {selection['device']} writes to the {function['doorbell']} doorbell, "
                            f'not the {expected} one')
        if iommu == 'smmuv3':
            problems += check_function_doorbell(selection['device'], function, domains, doorbells)
    return {'its_functions': {str(key): value for key, value in functions.items()},
            'its_mapped': sorted(mapped), 'selections': selections, 'doorbells': doorbells,
            'problems': problems}


def check_function_doorbell(device, function, domains, doorbells):
    """Check that the domain of a function behind the SMMU maps the ITS doorbell.

    The domain is the one whose requester line names the function's segment
    and requester ID. It must have exactly one doorbell line, for the page of
    QEMU's ITS, at a device address inside the domain's range.
    """
    requester = int(function['requester'], 16)
    owners = [domain for domain in domains
              if any(entry['segment'] == function['segment'] and entry['requester'] == requester
                     for entry in domain['requesters'])]
    if len(owners) != 1:
        return [f"device {device} ({function['segment']}:{function['requester']}) is in "
                f'{len(owners)} domains, not one']
    domain = owners[0]
    lines = [line for line in doorbells if line['domain'] == domain['domain']]
    if len(lines) != 1:
        return [f"domain {domain['domain']} of device {device} has {len(lines)} doorbell lines, not one"]
    problems = []
    if lines[0]['page'] != QEMU_ITS_DOORBELL_PAGE:
        problems.append(f"domain {domain['domain']} maps doorbell page {lines[0]['page']:#x}, "
                        f'not {QEMU_ITS_DOORBELL_PAGE:#x}')
    if not domain['first_address'] <= lines[0]['device_address'] <= domain['last_address']:
        problems.append(f"domain {domain['domain']} maps its doorbell at {lines[0]['device_address']:#x}, "
                        'outside its device addresses')
    return problems


def find_dma_refusal(iommu, case, text):
    """Tell whether the serial log shows that the disk was refused DMA.

    case is the --smmu-case or --vtd-case of the run, or None without an
    IOMMU. The kernel refuses DMA for a PCI root behind an SMMU unit it did
    not start (unsupported-unit), and the virtio driver then cannot create its
    DMA context. Behind a started unit deviced describes the root as translated,
    and the virtio driver refuses a disk without ACCESS_PLATFORM
    (no-access-platform). A disk that no VT-d unit names (not-named) sits
    behind a root that is described as translated too, but it has no route, so
    the virtio driver cannot create its DMA context.
    """
    if case == 'no-access-platform':
        return VIRTIO_ACCESS_PLATFORM_REFUSAL in text
    if iommu == 'intel':
        return case == 'not-named' and 'Virtio DMA context creation failed: 8' in text
    kernel_refused = ('DMA policy unavailable (8)' in text and
                      'has no supported direct or translated policy (8)' in text)
    return 'Virtio DMA context creation failed: 8' in text and kernel_refused


def parse_testdev_cases(text, translated, reserved=None):
    """Read the lines of the iommu-testdev driver.

    translated tells whether an IOMMU translates the DMA of the device. reserved
    is the reserved memory of the device, as (first byte, last byte), when the
    driver must also run case 6. Returns the transfers in order and a list of
    problems: a missing, repeated or wrong line, cases out of order, or addresses
    that do not fit the case.
    """
    expected = TESTDEV_TRANSLATED_CASES if translated else TESTDEV_DIRECT_CASES
    if reserved is not None:
        expected = TESTDEV_RESERVED_CASES
    # Case 6 counts as one case and has two transfers.
    count = len({number for number, _, _ in expected})
    lines = [line for line in text.splitlines() if TESTDEV_PREFIX in line]
    cases = [{'case': int(match[1]), 'length': int(match[2]), 'address': int(match[3], 16), 'outcome': match[4],
              'result': int(match[5], 16)}
             for match in map(TESTDEV_CASE_LINE.search, lines) if match is not None]
    passed = [int(match[1]) for match in map(TESTDEV_PASS_LINE.search, lines) if match is not None]
    skipped = [line for line in lines if TESTDEV_SKIPPED_LINE.search(line)]
    other = [line for line in lines if not (TESTDEV_CASE_LINE.search(line) or TESTDEV_PASS_LINE.search(line)
                                            or TESTDEV_SKIPPED_LINE.search(line))]
    problems = []
    if other:
        problems.append(f'the test driver logged {len(other)} lines of a failure, first: {other[0]}')
    seen = tuple((entry['case'], entry['length'], entry['outcome']) for entry in cases)
    if seen != expected:
        problems.append(f'the test driver ran the cases {seen}, not {expected}')
    if passed != [count] or not TESTDEV_PASS_LINE.search(lines[-1]):
        problems.append(f'the test driver does not end with one PASS line for {count} cases: {passed}')
    if len(skipped) != (0 if translated else 1):
        problems.append(f'{len(skipped)} lines about skipped cases')

    if translated and seen == expected:
        # The transfers are the expected ones, so their positions are known.
        buffer = cases[0]['address']
        addresses = [(cases[1], TESTDEV_UNMAPPED_ADDRESS),
                     (cases[3], buffer + TESTDEV_BUFFER_SIZE - TESTDEV_OVERRUN_INSIDE),
                     (cases[4], buffer)]
        if reserved is not None:
            addresses += [(cases[5], reserved[0]), (cases[6], reserved[1] + 1)]
        for entry, address in addresses:
            if entry['address'] != address:
                problems.append(f"case {entry['case']} used the address {entry['address']:#x}, not {address:#x}")
        # Only in case 6 does the device know the physical address. Result 0 means
        # that it found its bytes there.
        if reserved is not None and cases[5]['result'] != 0:
            problems.append(f"the device did not find its bytes in the reserved memory: {cases[5]['result']:#x}")
    return cases, problems


def refused_testdev_accesses(cases):
    """The accesses that the unit must refuse in cases 2 to 6, as (kind, device
    address). cases are the transfers in order. Case 4 is refused from the first
    byte behind the buffer of case 1, and of case 6 only the second transfer is."""
    behind = cases[0]['address'] + TESTDEV_BUFFER_SIZE
    ranges = [('no mapping', cases[1]['address'], cases[1]['length']),
              ('permission', cases[2]['address'], cases[2]['length']),
              ('no mapping', behind, cases[3]['length'] - TESTDEV_OVERRUN_INSIDE),
              ('no mapping', cases[4]['address'], cases[4]['length'])]
    ranges += [('no mapping', entry['address'], entry['length']) for entry in cases[6:]]
    return [(kind, address) for kind, start, length in ranges
            for address in range(start, start + length, TESTDEV_ACCESS_SIZE)]


def expected_testdev_faults(iommu, refused):
    """The kernel's fault lines, as (count, kind, address, code).

    Each refused access is one fault. The kernel logs the faults 1, 2, 4, 8 and so
    on. The line of fault 4, for case 5, also shows that the kernel read the fault
    of case 4.
    """
    return [(count, kind, address, FAULT_CODES[iommu][kind])
            for count, (kind, address) in enumerate(refused, start=1) if count & (count - 1) == 0]


def check_testdev_fault_lines(text, fault_lines, expected, requester, devices):
    """Check the lines of the kernel and deviced about the refused accesses.

    fault_lines are the lines from the fault paths. Those that are not a fault of
    the test device are returned in 'other'. devices are the device IDs of the
    domain.
    """
    seen = []
    own = []
    other = []
    for line in fault_lines:
        match = DEVICE_FAULT_LINE.search(line)
        if match is None or int(match[1]) != requester:
            other.append(line)
            continue
        own.append(line)
        seen.append((int(match[5]), match[2], int(match[3], 16), int(match[4], 16)))
    problems = []
    if seen != expected:
        problems.append(f'the kernel logged the faults (count, kind, address, code) {seen} of the test device, '
                        f'not {expected}')
    reported = [int(match[1]) for match in DEVICED_FAULT_LINE.finditer(text)]
    if not reported or len(reported) > len(expected) or any(device not in devices for device in reported):
        problems.append(f'deviced logged refused accesses of the devices {reported}, expected 1 to {len(expected)} '
                        f'lines about {devices}')
    return {'lines': own, 'other': other, 'deviced_devices': reported, 'problems': problems}


def split_testdev_events(iommu, events, requester):
    """Split the trace events into the refused accesses of the test device and
    all other events. A refused access has the event vtd_dmar_fault, and vtd_frr_new
    if the unit wrote a new record. On the SMMU it has one event record.
    """
    own = []
    other = []
    for event, arguments in events:
        match = None
        if iommu == 'intel' and event == 'vtd_dmar_fault':
            match = re.match(r'sid 0x([0-9a-f]+) ', arguments)
        elif iommu == 'intel' and event == 'vtd_frr_new':
            match = re.search(r' high 0x([0-9a-f]+) low ', arguments)
        elif iommu == 'smmuv3' and event == 'smmuv3_propagate_event':
            match = re.search(r' sid=0x([0-9a-f]+)$', arguments)
        # The low 16 bits of each of these numbers are the requester ID. The high
        # half of a VT-d record has the reason of the fault above them.
        if match is not None and int(match[1], 16) & 0xffff == requester:
            own.append((event, arguments))
        else:
            other.append((event, arguments))
    return own, other


def check_testdev_events(iommu, own, refused):
    """Check the refused accesses in the trace against the expected ones.

    The trace shows every access, also those that the kernel counts without a
    line. The SMMU's trace names the kind of a fault and no address. VT-d's names
    the address and no kind. On VT-d each access must also have got a fault
    record, or the kernel never saw the fault.
    """
    if iommu == 'smmuv3':
        seen = [arguments.split()[0] for _, arguments in own]
        expected = [SMMU_EVENT_NAMES[kind] for kind, _ in refused]
    else:
        records = [arguments.rsplit(' low ', 1)[-1] for event, arguments in own if event == 'vtd_frr_new']
        if records != [f'{address:#x}' for _, address in refused]:
            return [f'the unit recorded faults of the test device at {records}, not one for each refused access']
        seen = [re.sub(r'^sid \S+ fault 5 addr ', '', arguments) for event, arguments in own
                if event == 'vtd_dmar_fault']
        expected = [f'{address:#x} write 1' for _, address in refused]
    if seen != expected:
        return [f'the trace shows {len(seen)} refused accesses of the test device, {seen}, '
                f'not the expected {len(expected)}']
    return []


def check_testdev_transfers(events, cases):
    """Check that the device ran exactly the transfers that the driver logged."""
    transfers = []
    for event, arguments in events:
        if event != 'iommu_testdev_dma_write':
            continue
        match = re.match(r'gva=0x([0-9a-f]+) len=(\d+)', arguments)
        if match is None:
            return [f'unreadable transfer: {arguments}']
        transfers.append((int(match[1], 16), int(match[2])))
    logged = [(entry['address'], entry['length']) for entry in cases]
    if transfers != logged:
        return [f'the device ran the transfers {transfers}, and the driver logged {logged}']
    return []


def check_testdev(iommu, text, events, domains, fault_lines, unit_errors, reserved=None):
    """Check a run with QEMU's iommu-testdev (--iommu-testdev).

    With an IOMMU the unit must refuse exactly the accesses of cases 2 to 5, and
    the kernel must report them. reserved is the reserved memory of the device, as
    (first byte, last byte), when the driver must also run case 6. fault_lines are
    the lines from the fault paths of the serial log and unit_errors the lines of
    QEMU's error output about the unit. Returns what was checked, and these two
    lists and the trace events without the entries of the test device. The checks
    of the case run on them, so they still fail on any other fault.
    """
    requester = find_requester(events, 'iommu-testdev')
    cases, problems = parse_testdev_cases(text, iommu != 'none', reserved)
    checked = {'requester': None if requester is None else f'{requester:#x}', 'cases': cases, 'problems': problems}
    if requester is None:
        problems.append('the trace has no configuration write to the test device')
    problems += check_testdev_transfers(events, cases)
    if iommu == 'none' or problems:
        # Without the right cases there are no addresses to look for. Every fault
        # then counts as one that was not expected.
        return checked, fault_lines, events, unit_errors

    refused = refused_testdev_accesses(cases)
    own_domains = [domain for domain in domains
                   if any(entry['hardware_id'] == requester for entry in domain['requesters'])]
    if len(own_domains) != 1:
        problems.append(f'the test device is in {len(own_domains)} domains, not one')
    devices = [device for domain in own_domains for device in domain['devices']]
    lines = check_testdev_fault_lines(text, fault_lines, expected_testdev_faults(iommu, refused), requester, devices)
    own_events, other_events = split_testdev_events(iommu, events, requester)
    name = f'(dev={requester >> 8:02x}:{requester >> 3 & 0x1f:02x}:{requester & 7:02x}, '
    own_errors = [line for line in unit_errors if name in line or VTD_TESTDEV_ERROR.search(line)]
    problems += lines['problems'] + check_testdev_events(iommu, own_events, refused)
    checked.update({'fault_lines': lines['lines'], 'deviced_devices': lines['deviced_devices'],
                    'refused_accesses': own_events, 'unit_errors': own_errors})
    return checked, lines['other'], other_events, [line for line in unit_errors if line not in own_errors]


def check_direct_testdev(text, trace):
    """Check a run with QEMU's iommu-testdev and without an IOMMU. No unit exists
    that could refuse an access, so the log may have no line from a fault path."""
    fault_lines = [line for line in text.splitlines() if any(prefix in line for prefix in IOMMU_FAULT_PATHS)]
    checked, *_ = check_testdev('none', text, read_trace_events(trace.splitlines()), [], fault_lines, [])
    checked['fault_lines'] = fault_lines
    if fault_lines:
        checked['problems'].append('the serial log has lines from the fault paths')
    return checked


def evaluate_smmu_case(case, text, trace, qmp, output, result, testdev=False):
    """Run the SMMU checks of one --smmu-case on the serial log and the QEMU trace.

    The checks shared with the run without an SMMU (CPUs, services, mounts,
    block I/O) are already in result. The VM must be stopped and its ACPI
    tables captured. testdev tells whether the run has QEMU's iommu-testdev,
    whose faults are expected. Returns what was checked and a list of problems.
    """
    events = read_trace_events(trace.splitlines())
    domains, problems = parse_domain_lines(text)
    unit_started = IOMMU_UNIT_STARTED.search(text) is not None
    fault_worker = IOMMU_FAULT_WORKER in text or IOMMU_FAULT_WORKER_IRQ in text
    fault_lines = [line for line in text.splitlines() if any(prefix in line for prefix in SMMU_FAULT_PATHS)]
    iort_lines = [line for line in text.splitlines() if re.search(r'\[(?:warn|error)-[^\]]*\] IORT', line)]
    iort = check_iort_identifiers(output)
    checked = {'case': case, 'unit_started': unit_started, 'fault_worker': fault_worker,
               'fault_lines': fault_lines, 'iort_warnings': iort_lines, 'iort': iort, 'domains': domains}
    problems += iort['problems']
    if testdev:
        # The checks below only see what is not from the test device.
        checked['testdev'], fault_lines, events, _ = check_testdev('smmuv3', text, events, domains, fault_lines, [])
        problems += checked['testdev']['problems']
        checked['fault_lines'] = fault_lines
    if iort_lines:
        problems.append('the kernel logged IORT warnings or errors')
    if fault_lines:
        problems.append('the serial log has lines from the fault paths')

    if case == 'unsupported-unit':
        # The unit has no stage 2, so the kernel leaves it as firmware set it
        # up and refuses DMA for the PCI root behind it. The disk gets no DMA.
        checked['no_stage2_lines'] = SMMU_UNIT_NO_STAGE2.findall(text)
        checked['left_alone_lines'] = SMMU_UNIT_LEFT_ALONE.findall(text)
        if not checked['no_stage2_lines']:
            problems.append('no line that the unit lacks stage 2')
        if not checked['left_alone_lines']:
            problems.append('no line that the unit is left as firmware set it up')
        if unit_started:
            problems.append('the kernel started a unit')
        if fault_worker:
            problems.append('the kernel started the fault worker')
        if domains:
            problems.append('the kernel created a domain')
        if result['translated_policy'] or result['direct_policy']:
            problems.append('deviced gave the root a direct or translated DMA policy')
        if not result['dma_rejected']:
            problems.append('no DMA refusal for the root from the kernel and the virtio driver')
        if result['boot_mounted'] or result['data_mounted']:
            problems.append('a file system was mounted from the disk')
        if result['storage_writes'] != 0:
            problems.append(f"the disk was written {result['storage_writes']} times")
        unit_trace = check_unit_left_alone(events)
        checked['unit_trace'] = unit_trace
        problems += unit_trace['problems']
        return {**checked, 'problems': problems}

    if not unit_started:
        problems.append('no unit start line')
    if not fault_worker:
        problems.append('no fault worker line')
    if not domains:
        problems.append('no domain lines')
    if not result['translated_policy'] or result['direct_policy']:
        problems.append('deviced did not describe the root as translated')
    translations = check_smmu_translations(events, domains)
    checked['translations'] = translations
    if case == 'no-access-platform':
        # The refused disk never gets bus mastering back, so no device sends
        # DMA through the unit.
        problems += [problem for problem in translations['problems']
                     if problem != 'no successful SMMU translation']
        if translations['translations_by_stream']:
            problems.append('successful SMMU translations for a refused disk')
        refusal = check_bus_mastering_refusal(events, 'smmuv3_cmdq_cfgi_ste')
        checked['bus_mastering'] = refusal
        problems += refusal['problems']
        if result['storage_writes'] != 0:
            problems.append(f"the refused disk was written {result['storage_writes']} times")
    else:
        problems += translations['problems']
    if case == 'root-port':
        acs = check_root_port_acs(qmp, output, events)
        checked['acs'] = acs
        problems += acs['problems']
    if case == 'function-group':
        group = check_function_group(text, domains, SMMU_FUNCTION_GROUP)
        checked['function_group'] = group
        problems += group['problems']
        for requester in SMMU_FUNCTION_GROUP:
            if not translations['translations_by_stream'].get(f'{requester:#x}'):
                problems.append(f'no translation for the disk {requester:#x}')
        # The kernel lets only one process use a domain, so one driver process
        # has to serve both disks.
        checked['driver_processes'] = len(VIRTIO_BLK_PROCESS.findall(text))
        if checked['driver_processes'] != 1:
            problems.append(f"{checked['driver_processes']} processes of the disk driver were started, not one")
    return {**checked, 'problems': problems}


def check_vtd_unit_left_alone(text, domains, events, result):
    """Check that the kernel left the VT-d unit of unsupported-unit as firmware
    set it up: the log names the rule, the PCI segment keeps direct DMA, and the
    trace has no command and no translation of the unit.

    QEMU itself logs a vtd_switch_address_space event for each PCI function when it
    sets up the machine. Such an event is not counted when it says that the unit is
    off (enabled=0). One that says that the unit translates, or that can't be read,
    is counted like every other event of the unit.
    """
    problems = []
    for pattern, missing in ((VTD_UNIT_NO_TABLES, 'no line that the unit cannot walk page tables'),
                             (VTD_UNIT_LEFT_ALONE, 'no line that the unit is left as firmware set it up'),
                             (VTD_SEGMENT_DIRECT, 'no line that the segment gets direct DMA')):
        if not pattern.search(text):
            problems.append(missing)
    if IOMMU_UNIT_STARTED.search(text):
        problems.append('the kernel started a unit')
    if IOMMU_FAULT_WORKER in text:
        problems.append('the kernel started the fault worker')
    if domains:
        problems.append('the kernel created a domain')
    if result['translated_policy'] or not result['direct_policy']:
        problems.append('deviced did not describe the root as direct')
    counts = {}
    for event, arguments in events:
        if event == 'vtd_switch_address_space':
            match = VTD_SWITCH_EVENT.match(arguments)
            if match is not None and match[4] == '0':
                continue
        if event.startswith('vtd_'):
            counts[event] = counts.get(event, 0) + 1
    if counts:
        problems.append(f'the trace has events of the unit: {counts}')
    return {'event_counts': counts, 'problems': problems}


def check_vtd_unit_started(text):
    """Check the kernel's lines about the one VT-d unit of QEMU: discovery adds
    it to the boot unit list, and the list starts it under that index."""
    waiting = [match.groups() for match in VTD_UNIT_WAITING.finditer(text)]
    started = IOMMU_UNIT_STARTED.findall(text)
    problems = []
    if len(waiting) != 1:
        problems.append(f'expected one unit that waits to be started: {waiting}')
    elif started != [waiting[0][2]]:
        problems.append(f'expected the start of IOMMU unit {waiting[0][2]}: {started}')
    if IOMMU_FAULT_WORKER not in text:
        problems.append('no fault worker line')
    return {'waiting': waiting, 'started': started, 'problems': problems}


def check_reserved_memory(text, domains, translations, requester, reserved):
    """Check the lines about the reserved memory of the test device.

    The UEFI program must have swapped the DMAR table, and the kernel must have
    read one reserved memory entry from it. The unit must report that it maps
    exactly that memory, and only the domain of the test device may do so. requester
    is the hardware ID of the device, reserved the first and the last byte of the
    memory, and translations the counts from check_vtd_translations.
    """
    steps = [match.groups() for match in DMAR_SWAP_LINE.finditer(text)]
    entries = [tuple(map(int, match.groups())) for match in DMAR_LINE.finditer(text)]
    announced = [tuple(int(value, 16) for value in match.groups()) for match in VTD_RESERVED_LINE.finditer(text)]
    mapped = [(int(match[1]), int(match[2], 16), int(match[3], 16)) for match in DOMAIN_FIRMWARE_LINE.finditer(text)]
    expected = [(domain['domain'], *reserved) for domain in domains
                if any(entry['hardware_id'] == requester for entry in domain['requesters'])]
    problems = []
    if [step for step, _ in steps] != DMAR_SWAP_STEPS:
        problems.append(f'the UEFI program did not swap the DMAR table: {steps}')
    if entries != [(1, 1)]:
        problems.append(f'the kernel decoded tables with (units, reserved memory entries) {entries}, not one with '
                        f'(1, 1)')
    memory = f'{reserved[0]:#x} to {reserved[1]:#x}'
    if announced != [reserved]:
        ranges = [f'{first:#x} to {last:#x}' for first, last in announced]
        problems.append(f'the kernel said that it will map the reserved memory {ranges}, not only {memory}')
    if len(expected) != 1 or mapped != expected:
        ranges = [f'domain {domain}: {first:#x} to {last:#x}' for domain, first, last in mapped]
        problems.append(f'the domains map the firmware memory {ranges}, not only {memory} in the domain of the '
                        f'test device')
    if not translations['reserved_translations']:
        problems.append('no translation of the reserved memory')
    return {'swap_steps': steps, 'announced': announced, 'mapped': mapped, 'problems': problems}


def parse_function_name(name):
    """The requester ID of a function that the kernel names as bus:device.function."""
    return pci_requester_id(*(int(part, 16) for part in re.split('[:.]', name)))


def check_vtd_pass_through(text, events, passed):
    """Check which functions the unit passed through untranslated, and for how long.

    passed holds the hardware IDs of the functions that must be passed through. The
    kernel must name them in one line at the start of the unit, and nothing without
    any. It must say once for each that this ended, after its domain had mapped the
    reserved memory.

    QEMU looks up a function again when the unit goes on and at each context cache
    invalidation for the function. A function that is passed through must be
    untranslated from the first look on, and translated from the first of its two
    invalidations on: the kernel sends one for the old entry and one for the new
    entry. Every other function must be translated at every look.
    """
    lines = text.splitlines()
    named = [[parse_function_name(name) for name in match[1].split()] for match in VTD_PASSED_LINE.finditer(text)]
    removed = [(index, parse_function_name(match[1])) for index, line in enumerate(lines)
               if (match := VTD_REMOVED_LINE.search(line))]
    mapped = [index for index, line in enumerate(lines) if DOMAIN_FIRMWARE_LINE.search(line)]
    looks = {}
    problems = []
    if named != ([passed] if passed else []):
        problems.append(f'the unit passes the functions {named} through, not {passed}')
    if [function for _, function in removed] != passed:
        problems.append(f'the pass through ended for {removed}, not once for each of {passed}')
    if removed and (not mapped or removed[0][0] < mapped[0]):
        problems.append('the pass through ended before the domain mapped the reserved memory')

    started_at = next((index for index, (event, _) in enumerate(events) if event == 'vtd_dmar_enable'), None)
    if started_at is None:
        return {'problems': problems + ['the trace does not show the start of the unit']}
    for event, arguments in events[started_at:]:
        if event == 'vtd_inv_desc_cc_devices':
            match = re.search(r'sid 0x([0-9a-f]+) ', arguments)
            looks.setdefault(int(match[1], 16), []).append('invalidated')
        elif event == 'vtd_switch_address_space':
            match = VTD_SWITCH_EVENT.match(arguments)
            if match is None:
                problems.append(f'unreadable switch of a function: {arguments}')
                continue
            function = pci_requester_id(*(int(value, 16) for value in match.groups()[:3]))
            looks.setdefault(function, []).append('translated' if match[4] == '1' else 'untranslated')
    for function in passed:
        expected = ['untranslated', 'invalidated', 'translated', 'invalidated', 'translated']
        if looks.get(function) != expected:
            problems.append(f'the trace shows {looks.get(function)} for {function:#x}, not {expected}')
    for function, seen in looks.items():
        if function not in passed and 'untranslated' in seen:
            problems.append(f'the unit did not translate the function {function:#x}')
    return {'passed': [f'{function:#x}' for function in passed],
            'looks': {f'{function:#x}': seen for function, seen in sorted(looks.items())}, 'problems': problems}


def check_refused_disk_idle(events):
    """Check that a refused disk was not used once the unit translates. The
    kernel starts the unit after firmware has read the OS, and before deviced
    looks for PCI devices. So from the first vtd_dmar_enable on, no block request
    may complete and the virtio status may not reach DRIVER_OK."""
    started_at = next((index for index, (event, _) in enumerate(events) if event == 'vtd_dmar_enable'), None)
    if started_at is None:
        return {'problems': ['the trace does not show the start of the unit']}
    completions = driver_ok = 0
    for event, arguments in events[started_at:]:
        if event == 'virtio_blk_req_complete':
            completions += 1
        elif event == 'virtio_set_status' and int(re.search(r'val (\d+)', arguments)[1]) & VIRTIO_STATUS_DRIVER_OK:
            driver_ok += 1
    problems = []
    if completions:
        problems.append(f'{completions} block requests completed after the unit was started')
    if driver_ok:
        problems.append('the virtio status reached DRIVER_OK after the unit was started')
    return {'completions_after_start': completions, 'driver_ok_after_start': driver_ok, 'problems': problems}


def evaluate_vtd_case(case, text, trace, qmp, output, result, testdev=False):
    """Run the VT-d checks of one --vtd-case on the serial log and the QEMU trace.

    The checks shared with the run without an IOMMU (CPUs, services, mounts,
    block I/O) are already in result. The VM must be stopped. testdev tells
    whether the run has QEMU's iommu-testdev, whose faults are expected. Returns
    what was checked and a list of problems.
    """
    capture_acpi_x86(qmp, text, output, ('MCFG', 'DMAR'))
    events = read_trace_events(trace.splitlines())
    domains, problems = parse_domain_lines(text)
    fault_lines = [line for line in text.splitlines() if any(prefix in line for prefix in VTD_FAULT_PATHS)]
    unit_errors = find_unit_errors(output / 'qemu.log')
    disk = find_requester(events, 'ich9-ahci' if case == 'function-group' else 'virtio-blk-pci')
    disk_domains = [domain for domain in domains
                    if any(requester['hardware_id'] == disk for requester in domain['requesters'])]
    checked = {'case': case, 'fault_lines': fault_lines, 'unit_errors': unit_errors,
               'disk_requester': None if disk is None else f'{disk:#x}', 'domains': domains,
               'functions_refused_by_isolation': PCI_ISOLATION_REFUSED.findall(text)}
    reserved = TESTDEV_RESERVED_MEMORY if case in VTD_RESERVED_CASES else None
    if testdev:
        # The checks below only see what is not from the test device.
        checked['testdev'], fault_lines, events, unit_errors = check_testdev(
            'intel', text, events, domains, fault_lines, unit_errors, reserved)
        problems += checked['testdev']['problems']
        checked['fault_lines'] = fault_lines
        checked['unit_errors'] = unit_errors
    if fault_lines:
        problems.append('the serial log has lines from the fault paths')
    if unit_errors:
        problems.append('QEMU reported errors of the unit')
    if disk is None:
        problems.append('the trace has no configuration write to the disk')

    if case == 'unsupported-unit':
        left_alone = check_vtd_unit_left_alone(text, domains, events, result)
        checked['left_alone'] = left_alone
        return {**checked, 'problems': problems + left_alone['problems']}

    unit = check_vtd_unit_started(text)
    checked['unit'] = unit
    problems += unit['problems']
    if not result['translated_policy'] or result['direct_policy']:
        problems.append('deviced did not describe the root as translated')
    limit = VTD_NARROW_ADDRESS_LIMIT if case == 'narrow' else VTD_ADDRESS_LIMIT
    for domain in domains:
        if domain['limit'] != limit or domain['last_address'] != limit:
            problems.append(f"domain {domain['domain']} does not end at the limit {limit:#x}")
    testdev_id = find_requester(events, 'iommu-testdev')
    translations = check_vtd_translations(events, domains, None if reserved is None else (testdev_id, *reserved))
    checked['translations'] = translations
    problems += translations['problems']
    pass_through = check_vtd_pass_through(text, events, [] if reserved is None else [testdev_id])
    checked['pass_through'] = pass_through
    problems += pass_through['problems']

    if reserved is not None:
        memory = check_reserved_memory(text, domains, translations, testdev_id, reserved)
        checked['reserved_memory'] = memory
        problems += memory['problems']
        if (output / 'acpi/DMAR-0.bin').read_bytes() != (output / 'dmar.bin').read_bytes():
            problems.append('the kernel did not read the test table')
    if case in NEGATIVE_CASES['intel']:
        # The refused disk never gets bus mastering back, so it sends no DMA
        # through the unit. The AHCI controller of the machine may.
        if translations['translations_by_function'].get(f'{disk or 0:#x}'):
            problems.append('translations for a refused disk')
        if result['storage_writes'] != 0:
            problems.append(f"the refused disk was written {result['storage_writes']} times")
        idle = check_refused_disk_idle(events)
        checked['refused_disk'] = idle
        problems += idle['problems']
    if case == 'not-named':
        if domains:
            problems.append('the kernel created a domain, although no unit names a device')
        if disk not in [int(requester, 16) for requester in VTD_NO_UNIT.findall(text)]:
            problems.append('no line from deviced that no unit serves the disk')
        group_lines = VTD_GROUP_NO_UNIT.findall(text)
        checked['groups_without_unit'] = group_lines
        if group_lines != [(str(len(Q35_FUNCTION_GROUP) - 1), f'{Q35_FUNCTION_GROUP[0]:04x}')]:
            problems.append(f'expected one line that no unit serves the group of 00:1f.0: {group_lines}')
    else:
        if len(disk_domains) != 1:
            problems.append(f'the disk is in {len(disk_domains)} domains, not one')
        group = check_function_group(text, domains, Q35_FUNCTION_GROUP)
        checked['function_group'] = group
        problems += group['problems']
        if AHCI_SETUP_FAILED.search(text):
            problems.append('the AHCI driver could not set up its controller')
    if case == 'no-access-platform':
        refusal = check_bus_mastering_refusal(events, 'vtd_inv_desc_cc_devices')
        checked['bus_mastering'] = refusal
        problems += refusal['problems']
    if case not in NEGATIVE_CASES['intel'] and not translations['translations_by_function'].get(f'{disk or 0:#x}'):
        problems.append('no translation for the disk')
    if case == 'root-port':
        if disk is not None and disk >> 8 == 0:
            problems.append('the disk is on the root bus, not behind the port')
        acs = check_root_port_acs(qmp, output, events)
        checked['acs'] = acs
        problems += acs['problems']
    return {**checked, 'problems': problems}


def build_pci_switch(port, chassis):
    """The arguments for a PCIe switch behind a root port, and the name of the bus
    behind its only downstream port. A chassis number is used once in a guest."""
    return (['-device', f'x3130-upstream,id={port}up,bus={port}',
             '-device', f'xio3130-downstream,id={port}down,bus={port}up,chassis={chassis},slot=1'], f'{port}down')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--esp', type=Path, help='Separate EFI tree. Omit when --disk contains its EFI partition.')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--disk', type=Path, required=True, help='Fresh system disk without service-created directories')
    parser.add_argument('--qemu-dir', type=Path, default=Path('C:/Program Files/qemu'))
    parser.add_argument('--qemu', type=Path, help='Explicit QEMU executable')
    parser.add_argument('--firmware', type=Path, help='Read-only UEFI code image')
    parser.add_argument('--firmware-vars', type=Path, help='UEFI variables template copied for this run')
    parser.add_argument('--arch', choices=['amd64', 'arm64'], default='amd64')
    parser.add_argument('--machine', choices=['pc', 'q35'], default='pc',
                        help='AMD64: the QEMU machine. q35 has the ICH9 chipset and a PCI Express root '
                             'complex with ECAM')
    parser.add_argument('--cpu', metavar='MODEL',
                        help='AMD64: the CPU model of QEMU, such as qemu64, Denverton or Haswell. The models differ '
                             'in the vector registers they have. Without it QEMU uses its default model')
    parser.add_argument('--iommu', choices=['none', 'smmuv3', 'intel'], default='none',
                        help='ARM64: smmuv3 adds an SMMUv3 in front of the PCI root. '
                             '--smmu-case selects what the run expects. AMD64 with --machine q35: intel adds an '
                             'Intel VT-d unit, and --vtd-case selects what the run expects')
    parser.add_argument('--smmu-case', choices=SMMU_CASES,
                        help='With --iommu smmuv3 (default translated): translated mounts /data through '
                             'translated DMA, unsupported-unit gives the SMMU only stage 1 and expects the '
                             'kernel to leave the unit alone and refuse DMA for the PCI root, '
                             'no-access-platform expects the virtio driver to refuse a disk without '
                             'ACCESS_PLATFORM, root-port puts the disk behind a PCIe root port and expects '
                             'translated DMA and ACS on the port, and function-group adds a blank disk as the '
                             'second function of the system disk\'s PCI device and expects one domain for both')
    parser.add_argument('--vtd-case', choices=VTD_CASES,
                        help='With --iommu intel (default translated): translated mounts /data through '
                             'translated DMA. root-port does so with the disk behind a PCIe root port, '
                             'caching-mode with a unit that caches entries that are not present, and narrow with '
                             'a unit of 39 address bits. no-access-platform expects the virtio driver to refuse '
                             'a disk without ACCESS_PLATFORM. unsupported-unit gives the unit no DMA translation '
                             'and expects direct DMA. not-named lets the root bus bypass the unit and expects '
                             'that the disk gets no DMA. function-group puts the system disk on the AHCI '
                             'controller of q35 and expects that it shares a domain with the functions next to it. '
                             'reserved-memory needs --iommu-testdev and mkcdk. It builds a disk from the build '
                             'directory that holds --disk, whose UEFI test program gives the kernel a DMAR table '
                             'with a reserved memory entry, and expects the kernel to map that memory and to pass '
                             'the device through until its domain is connected. The build '
                             'needs VALI_X86_IOMMU_RESERVED_MEMORY=ON and '
                             f'VALI_IOMMU_TESTDEV_RESERVED_ADDRESS={TESTDEV_RESERVED_MEMORY[0]:#x}. '
                             'reserved-memory-caching is the same with the unit of caching-mode')
    parser.add_argument('--iommu-testdev', action='store_true',
                        help='Add QEMU\'s iommu-testdev and expect its test driver to run every case. The image '
                             'needs VALI_IOMMU_TESTDEV_SELFTEST=ON. Behind an IOMMU (--iommu smmuv3 with '
                             'translated, --iommu intel with translated, caching-mode or the two '
                             'reserved-memory cases) the kernel must report the refused accesses of the device and '
                             'no others. Without --iommu the driver only runs the cases that stay inside its own memory')
    parser.add_argument('--memory', type=int, default=4096,
                        help='Guest memory in MiB, 4096 by default')
    parser.add_argument('--timeout', type=int, default=180)
    parser.add_argument('--observe-seconds', type=int, default=45)
    parser.add_argument('--blank-ahci-disk', action='store_true',
                        help='Also verify filed handles an unformatted AHCI disk without crashing')
    parser.add_argument('--ps2-input', action='store_true',
                        help='AMD64: inject PS/2 mouse and key input and check that the guest reports each. '
                             'Needs __TRACE in the PS/2 driver\'s mouse.c and keyboard.c')
    parser.add_argument('--screendump', action='store_true',
                        help='Check that the log is on the screen, on a console image of fb-display. Saves a '
                             'picture from soon after the image came on the screen (screen-first.ppm) and one '
                             'from the end (screen.ppm). ARM64 gets a ramfb device for it, AMD64 has a VGA card')
    parser.add_argument('--second-serial', type=Path,
                        help='ARM64: give QEMU a second serial port that writes to this file. QEMU virt then '
                             'lists a second PL011 (COM1), and the ACPI device checks expect it')
    parser.add_argument('--power-button', action='store_true',
                        help='AMD64: press the ACPI power button once the boot is done and '
                             'expect deviced to log it while the machine keeps running')
    parser.add_argument('--acpitable', type=Path, action='append', default=[],
                        help='AMD64: add this ACPI table (QEMU -acpitable, repeatable), for example the SSDT of '
                             'testing/acpi/failing_method_ssdt.py or battery_ec_ssdt.py')
    parser.add_argument('--expect-acpi-power', action='store_true',
                        help='AMD64: verify EC, battery, and AC adapter telemetry from '
                             'testing/acpi/battery_ec_ssdt.py in deviced and powerd logs')
    parser.add_argument('--xhci-devices', action='store_true',
                        help='Add a qemu-xhci controller with a USB keyboard and a USB storage device that '
                             'holds a blank disk, and expect the xHCI driver to start, get its interrupt and '
                             'enumerate both devices')
    parser.add_argument('--usb-high-speed', action='store_true',
                        help='With --xhci-devices: give the qemu-xhci controller no USB 3 ports, so the USB '
                             'storage device runs at high speed, as a USB 2 stick does')
    parser.add_argument('--usb-ports', type=parse_usb_ports, metavar='P2,P3',
                        help='With --xhci-devices: give the qemu-xhci controller P2 USB 2 ports and P3 USB 3 ports, '
                             'at most 15 of each, and check that the driver uses all of them. 15,15 puts the USB '
                             'keyboard on root port 16 and the mouse of --usb-input on root port 18')
    parser.add_argument('--usb-no-serial', action='store_true',
                        help='With --xhci-devices: give the USB storage device an empty serial string, as '
                             'cheap USB sticks have, so filed must name its storage without one')
    parser.add_argument('--usb-net', action='store_true',
                        help='With --xhci-devices: also add QEMU\'s USB network device, which lists an RNDIS '
                             'configuration first and a CDC-ECM configuration second, and expect usbd to select '
                             'the second one and to register the device with class 02')
    parser.add_argument('--usb-hub', action='store_true',
                        help='With --xhci-devices: put the USB keyboard, and the USB mouse of --usb-input, '
                             'behind QEMU\'s USB hub (a USB 1.1 hub with 8 ports), and expect the hub driver '
                             'to start and usbd to enumerate the devices through it')
    parser.add_argument('--usb-input', action='store_true',
                        help='With --xhci-devices: also add a USB mouse, press keys on the USB keyboard and '
                             'move the mouse through QMP, and expect the HID driver\'s start and first-report '
                             'lines of both devices, no more lines after that and no warning or error')
    parser.add_argument('--usb-replug', action='store_true',
                        help='With --usb-input: afterwards pull the USB keyboard and plug a new one into the same '
                             'port, once after usbd has removed the old one and once at the same moment. Expect '
                             'usbd to log each removal with a detach that was answered with OS_EOK, and the new '
                             'keyboard to be a new device that reports keys')
    parser.add_argument('--usb-hub-replug', action='store_true',
                        help='With --usb-input and --usb-hub: afterwards pull the USB hub with the keyboard and '
                             'the mouse on it and plug in new ones, once after usbd has removed the old hub and '
                             'once at the same moment. Expect all three devices to go, the hub last, and the new '
                             'keyboard to report keys')
    parser.add_argument('--usb-disk-replug', action='store_true',
                        help='With --xhci-devices: the USB storage device holds a disk with an MFS partition that '
                             'filed mounts. Afterwards pull it and plug another disk into the same port, then swap '
                             'back at once. Expect msd, deviced and usbd to let each disk go, filed to unmount it, '
                             'and the new disk to be mounted. With --usb-hub the disk is on the hub. Needs mkcdk')
    parser.add_argument('--mkcdk', type=Path,
                        help='mkcdk executable for --usb-disk-replug and --vtd-case reserved-memory (default: from '
                             'PATH)')
    parser.add_argument('--spare-pci-device', nargs='?', choices=['root', 'bridge', 'bridge-small', 'bridge-large', 'switch'],
                        const='root',
                        help='AMD64: add a pci-testdev at 0:6.0. No driver binds to it, so --pci-clear can take '
                             'its addresses away without stopping the boot. With "bridge" a bridge sits at 0:6.0 '
                             'and the pci-testdev behind it, so --pci-clear can close a window of the bridge. '
                             '"bridge-large" is the same with a BAR2 of 4 MiB in place of 1 MiB, which does not '
                             'fit into the normal memory window of the bridge. "bridge-small" has no BAR2, so the '
                             'device needs the normal window only. "switch" is for q35 only and has a PCIe '
                             'switch between the port at 0:6.0 and the pci-testdev')
    parser.add_argument('--pci-clear', metavar='SPEC', action='append', default=[],
                        help='AMD64: take an address away that the firmware set, before deviced scans PCI. SPEC is '
                             'BUS:SLOT.FUNCTION:NAME in hex. NAME is bar0 to bar5, memory-window, '
                             'prefetch-window, forwarding or unset. May be given more than once '
                             '(testing/qemu_pci_registers.py)')
    parser.add_argument('--pci-expect', choices=['placed', 'refused'],
                        help='With --pci-clear: what must have become of every BAR that lost its address or its window. '
                             'Without it any outcome passes')
    parser.add_argument('--disk-behind', choices=['port', 'switch'],
                        help='AMD64 q35 without an IOMMU: put the boot disk behind the PCIe root port 0:2.0, or behind a '
                             'PCIe switch on that port. The switch has 1:0.0 and 2:0.0, and the disk is 3:0.0')
    parser.add_argument('--expect-waiting', action='store_true',
                        help='AMD64, with --acpitable testing/acpi/input_waiting_ssdt.py: the HID over I2C device '
                             'of that table is published and waits for its controllers, with one line and no warning')
    parser.add_argument('--pci-acpi-node', action='store_true',
                        help='AMD64 q35, with --spare-pci-device and --acpitable testing/acpi/pci_node_ssdt.py: check '
                             'that the test driver of the spare device used the ACPI node of its function. The image '
                             'needs VALI_PCI_ACPI_NODE_SELFTEST=ON')
    parser.add_argument('--expect-power-method', action='store_true',
                        help='AMD64, with --pci-clear BUS:SLOT.FUNCTION:d3 and --acpitable testing/acpi/pci_power_ssdt.py: '
                             'deviced must switch the function on with the _PS0 of its ACPI node')
    parser.add_argument('--expect-failed-ini', type=int,
                        help='AMD64: the number of failed _INI methods deviced must count '
                             '(1 with the SSDT of failing_method_ssdt.py). Checked when given')
    args = parser.parse_args()
    if args.observe_seconds < 45 or args.timeout <= args.observe_seconds:
        parser.error('Observe at least 45 seconds, with a longer total timeout')
    if args.arch != 'arm64' and args.iommu == 'smmuv3':
        parser.error('--iommu=smmuv3 requires --arch=arm64')
    if args.iommu == 'intel' and (args.arch != 'amd64' or args.machine != 'q35'):
        parser.error('--iommu=intel requires --arch=amd64 and --machine=q35')
    if args.vtd_case is not None and args.iommu != 'intel':
        parser.error('--vtd-case requires --iommu=intel')
    if args.iommu == 'intel' and args.vtd_case is None:
        args.vtd_case = 'translated'
    if args.smmu_case is not None and args.iommu != 'smmuv3':
        parser.error('--smmu-case requires --iommu=smmuv3')
    if args.iommu == 'smmuv3' and args.smmu_case is None:
        args.smmu_case = 'translated'
    if args.iommu_testdev and (args.smmu_case or args.vtd_case) not in TESTDEV_IOMMU_CASES[args.iommu]:
        parser.error('--iommu-testdev needs --smmu-case translated, --vtd-case translated, caching-mode, '
                     'reserved-memory or reserved-memory-caching, or no --iommu')
    if args.vtd_case in VTD_RESERVED_CASES and not args.iommu_testdev:
        parser.error(f'--vtd-case {args.vtd_case} requires --iommu-testdev')
    if args.vtd_case in VTD_RESERVED_CASES and (args.xhci_devices or args.spare_pci_device or args.blank_ahci_disk
                                                or args.disk_behind):
        parser.error(f'--vtd-case {args.vtd_case} takes no other PCI device, as its DMAR table names each one')
    if args.iommu == 'smmuv3' and args.esp is not None:
        parser.error('--iommu=smmuv3 boots the whole disk, without --esp')
    if args.arch == 'arm64' and args.blank_ahci_disk:
        parser.error('--blank-ahci-disk requires AMD64')
    if args.arch == 'arm64' and args.ps2_input:
        parser.error('--ps2-input requires AMD64')
    if args.usb_input and not args.xhci_devices:
        parser.error('--usb-input requires --xhci-devices')
    if args.usb_replug and not args.usb_input:
        parser.error('--usb-replug requires --usb-input')
    if args.usb_hub_replug and not (args.usb_input and args.usb_hub):
        parser.error('--usb-hub-replug requires --usb-input and --usb-hub')
    if args.usb_hub_replug and args.usb_replug:
        parser.error('--usb-hub-replug and --usb-replug are two runs')
    if args.usb_disk_replug and not args.xhci_devices:
        parser.error('--usb-disk-replug requires --xhci-devices')
    if args.usb_disk_replug and args.usb_no_serial:
        parser.error('--usb-disk-replug gives its disks serial numbers, without --usb-no-serial')
    if args.usb_high_speed and not args.xhci_devices:
        parser.error('--usb-high-speed requires --xhci-devices')
    if args.usb_hub and not args.xhci_devices:
        parser.error('--usb-hub requires --xhci-devices')
    if args.usb_ports and not args.xhci_devices:
        parser.error('--usb-ports requires --xhci-devices')
    if args.usb_ports and args.usb_high_speed:
        parser.error('--usb-high-speed and --usb-ports both set the ports of the controller')
    if args.usb_no_serial and not args.xhci_devices:
        parser.error('--usb-no-serial requires --xhci-devices')
    if args.usb_net and not args.xhci_devices:
        parser.error('--usb-net requires --xhci-devices')
    if args.arch != 'arm64' and args.second_serial is not None:
        parser.error('--second-serial requires ARM64')
    if args.arch == 'arm64' and (args.power_button or args.acpitable or args.expect_failed_ini is not None):
        parser.error('--power-button, --acpitable and --expect-failed-ini require AMD64')
    if args.expect_waiting and not args.acpitable:
        parser.error('--expect-waiting requires --acpitable with the table of testing/acpi/input_waiting_ssdt.py')
    if args.expect_acpi_power and (args.arch != 'amd64' or not args.acpitable):
        parser.error('--expect-acpi-power requires AMD64 and --acpitable with testing/acpi/battery_ec_ssdt.py')
    if args.pci_acpi_node and (args.machine != 'q35' or args.spare_pci_device != 'root' or not args.acpitable):
        parser.error('--pci-acpi-node requires --machine q35, --spare-pci-device and --acpitable with the table of '
                     'testing/acpi/pci_node_ssdt.py')
    if args.arch == 'arm64' and (args.pci_clear or args.spare_pci_device):
        parser.error('--pci-clear and --spare-pci-device require AMD64')
    if args.expect_power_method and (not args.acpitable or
                                     not any(spec.endswith(':d3') for spec in args.pci_clear)):
        parser.error('--expect-power-method requires --acpitable and --pci-clear with a function in d3')
    if args.pci_expect is not None and not args.pci_clear:
        parser.error('--pci-expect requires --pci-clear')
    if args.spare_pci_device == 'switch' and args.machine != 'q35':
        parser.error('--spare-pci-device switch requires --machine q35')
    if args.disk_behind is not None and (args.arch != 'amd64' or args.machine != 'q35' or args.iommu != 'none'):
        parser.error('--disk-behind requires AMD64 and --machine q35, without --iommu')
    try:
        for spec in args.pci_clear:
            qemu_pci_registers.parse_spec(spec)
    except ValueError as error:
        parser.error(f'--pci-clear: {error}')
    if args.arch == 'arm64' and args.cpu is not None:
        parser.error('--cpu requires AMD64')
    if args.arch == 'arm64' and args.machine != 'pc':
        parser.error('--machine q35 requires AMD64')
    if args.machine == 'q35' and args.esp is not None:
        parser.error('--machine q35 boots the whole disk, without --esp')
    if args.screendump:
        # It reads the font from the sources of syslogd, which the other runs do not need.
        import console_picture
    out = args.output.resolve()
    esp = args.esp.resolve() if args.esp else None
    disk = args.disk.resolve()
    out.mkdir(parents=True, exist_ok=False)
    qemu = args.qemu_dir
    executable = args.qemu or qemu / ('qemu-system-aarch64.exe' if args.arch == 'arm64' else 'qemu-system-x86_64.exe')
    firmware = args.firmware or qemu / 'share/edk2-x86_64-code.fd'
    variables = args.firmware_vars or qemu / 'share/edk2-i386-vars.fd'
    if args.arch == 'arm64' and (args.firmware is None or args.firmware_vars is None):
        parser.error('ARM64 requires --firmware and --firmware-vars')
    if args.vtd_case in VTD_RESERVED_CASES:
        # Only these cases need the module, and a test runs this file from another
        # directory.
        import dmar_swap
        table = dmar_swap.build_test_table(*TESTDEV_RESERVED_MEMORY)
        (out / 'dmar.bin').write_bytes(table)
        build = disk.parent
        disk = out / 'disk.img'
        dmar_swap.build_disk(build, table, disk, out / 'mkcdk.log', args.mkcdk)
    files = [disk, firmware, variables]
    if esp is not None:
        files += [path for path in (esp / 'EFI/vali').iterdir() if path.is_file()]
    hashes = {}
    for path in files:
        with path.open('rb') as source:
            hashes[str(path)] = hashlib.file_digest(source, 'sha256').hexdigest()
    (out / 'image-hashes.json').write_text(json.dumps(hashes, indent=2))
    version = subprocess.run([str(executable), '--version'], check=True, capture_output=True, text=True).stdout
    (out / 'qemu-version.txt').write_text(version)
    shutil.copyfile(variables, out / 'vars.fd')
    events = ['virtio_blk_req_complete']
    if args.ps2_input:
        # What the guest sent to the keyboard and mouse, and what QEMU answered.
        events += ['ps2_write_keyboard', 'ps2_write_mouse', 'ps2_put_keycode',
                   'ps2_mouse_send_packet', 'ps2_read_data', 'pckbd_kbd_write_command']
    if args.iommu == 'smmuv3':
        events += SMMU_TRACE_EVENTS
    if args.iommu == 'intel':
        events += VTD_TRACE_EVENTS
    if args.iommu_testdev:
        events.append('iommu_testdev_dma_write')
        if args.iommu == 'none':
            events.append('pci_cfg_write')
    (out / 'events.txt').write_text('\n'.join(events) + '\n')
    machine = 'virt-11.1,gic-version=3' if args.arch == 'arm64' else args.machine
    if args.vtd_case == 'not-named':
        machine += ',default-bus-bypass-iommu=on'
    smmu = []
    if args.iommu == 'smmuv3':
        # The SMMU is created with -device so that its stage property applies,
        # so the unit has the stage it was given. With the machine option
        # iommu=smmuv3, QEMU 11.1 ignores it and builds a nested unit. The
        # kernel only starts units with stage 2, so unsupported-unit gives the
        # unit stage 1 alone and nothing else changes.
        stage = 1 if args.smmu_case == 'unsupported-unit' else 2
        smmu = ['-device', f'arm-smmuv3,id=smmu0,primary-bus=pcie.0,stage={stage}']
        # The VM keeps its ITS. QEMU 11.1.3 gave the ITS and SMMUv3 nodes of
        # the IORT the same identifier, which the kernel refuses. QEMU 11.1.4
        # gives them different identifiers, and check_iort_identifiers checks
        # the captured table of every run. A root port also needs the ITS,
        # because it uses MSI-X.
    command = [str(executable), '-machine', machine, '-accel', 'tcg',
               '-smp', '4', '-m', str(args.memory), '-display', 'none', '-monitor', 'none',
               '-net', 'none', '-no-reboot', '-serial', f'file:{out.as_posix()}/serial.log']
    if args.second_serial is not None:
        # The second -serial becomes the second PL011 of QEMU virt. QEMU
        # lists it only without TrustZone, which this machine has.
        command += ['-serial', f'file:{args.second_serial.resolve().as_posix()}']
    if args.cpu is not None:
        command += ['-cpu', args.cpu]
    for table in args.acpitable:
        command += ['-acpitable', f'file={table.resolve().as_posix()}']
    command += ['-qmp', 'stdio', '-trace', f'events={out.as_posix()}/events.txt,file={out.as_posix()}/trace.log',
               '-drive', f'if=pflash,format=raw,readonly=on,file={firmware.resolve()}',
               '-drive', f'if=pflash,format=raw,file={out.as_posix()}/vars.fd']
    if args.arch == 'arm64':
        command += ['-cpu', 'cortex-a57', '-d', 'guest_errors', '-D', f'{out.as_posix()}/guest-errors.log'] + smmu
        if args.screendump:
            # QEMU virt has no display. ramfb gives UEFI a GOP framebuffer in
            # reserved memory (BGR, 32 bit), which the loader passes on. syslogd
            # draws on it through fb-display. virtio-gpu only has a BLT-only GOP.
            command += ['-device', 'ramfb']
    if args.iommu == 'intel':
        # QEMU only puts a unit in front of the devices that come after it on
        # the command line.
        command += ['-device', 'intel-iommu' + VTD_UNIT_PROPERTIES.get(args.vtd_case, '')]
    if esp is not None:
        command += ['-drive', f'if=none,id=esp,format=raw,snapshot=on,file=fat:ro:{esp.as_posix()}',
                    '-device', ('virtio-blk-pci' if args.arch == 'arm64' else 'ide-hd') + ',drive=esp,bootindex=1']
    disk_device = 'virtio-blk-pci,drive=storage' + (',bootindex=1' if esp is None else '')
    # The cases with a second, blank disk next to the system disk.
    smmu_group = args.smmu_case == 'function-group'
    blank_disk = args.blank_ahci_disk or smmu_group
    if args.vtd_case == 'function-group':
        # ide.0 is the first port of the AHCI controller that q35 has.
        disk_device = 'ide-hd,bus=ide.0,drive=storage,bootindex=1'
    elif args.smmu_case == 'root-port' or args.vtd_case == 'root-port':
        # A device behind a PCIe root port is a PCIe endpoint, which QEMU
        # creates without the legacy virtio interface.
        command += ['-device', 'pcie-root-port,id=rp0,bus=pcie.0,chassis=1']
        disk_device += ',bus=rp0,iommu_platform=on'
    elif args.disk_behind is not None:
        bus = 'rp0'
        command += ['-device', 'pcie-root-port,id=rp0,bus=pcie.0,addr=02.0,chassis=1']
        if args.disk_behind == 'switch':
            switch, bus = build_pci_switch('rp0', 2)
            command += switch
        disk_device += f',bus={bus}'
    elif args.iommu != 'none':
        # On pcie.0 the disk is a transitional device, and QEMU only accepts
        # iommu_platform=on (ACCESS_PLATFORM) once the legacy interface is
        # turned off. no-access-platform keeps the same device without it.
        disk_device += ',disable-legacy=on'
        if 'no-access-platform' not in (args.smmu_case, args.vtd_case):
            disk_device += ',iommu_platform=on'
        if smmu_group:
            disk_device += ',addr=05.0,multifunction=on'
    command += ['-drive', f'if=none,id=storage,format=raw,snapshot=on,file={disk.as_posix()}',
                '-device', disk_device]
    if args.iommu_testdev:
        # The table of the reserved memory cases names the device by its address.
        address = ',addr=03.0' if args.vtd_case in VTD_RESERVED_CASES else ''
        command += ['-device', 'iommu-testdev' + address]
    if args.spare_pci_device in ('bridge', 'bridge-small', 'bridge-large'):
        # A root port has one slot. Slot 0 of a pci-bridge belongs to its
        # hot-plug controller.
        q35 = args.machine == 'q35'
        size = {'bridge': ',membar=1M', 'bridge-small': '', 'bridge-large': ',membar=4M'}[args.spare_pci_device]
        command += ['-device', 'pcie-root-port,id=spare,addr=06.0,chassis=16' if q35
                    else 'pci-bridge,id=spare,addr=06.0,chassis_nr=16',
                    '-device', f'pci-testdev,bus=spare,addr={"00" if q35 else "01"}.0{size}']
    elif args.spare_pci_device == 'switch':
        switch, bus = build_pci_switch('spare', 17)
        command += ['-device', 'pcie-root-port,id=spare,addr=06.0,chassis=16', *switch,
                    '-device', f'pci-testdev,bus={bus},membar=1M']
    elif args.spare_pci_device:
        command += ['-device', 'pci-testdev,addr=06.0,membar=1M']
    # Preserve the original AMD64 device exercise when using a separate ESP.
    # Whole-disk boots exercise storage without additional network/USB devices.
    legacy_devices = args.arch == 'amd64' and esp is not None
    if legacy_devices:
        command += ['-netdev', 'hubport,id=net0,hubid=0', '-device', 'virtio-net-pci,netdev=net0',
                    '-device', 'qemu-xhci,id=xhci', '-device', 'usb-kbd,bus=xhci.0,port=1']
    if args.xhci_devices:
        # The storage device supports SuperSpeed, so QEMU puts it on a USB 3
        # port, as the boot stick of the Asus laptop is.
        # The disks of --usb-disk-replug are block nodes of their own. QEMU deletes
        # the disk of a -drive option together with the device that used it.
        usb_disk_port = '1.3' if args.usb_disk_replug and args.usb_hub else '2'
        if args.usb_disk_replug:
            usb_disks = build_usb_disks(out, args.mkcdk)
            usb_disk = []
            for name, image in usb_disks.items():
                usb_disk += ['-blockdev', f'driver=raw,node-name=usbdisk-{name},file.driver=file,'
                             f'file.filename={image.as_posix()}']
            usb_disk += ['-device', f'usb-storage,id=usbstick,bus=usbxhci.0,port={usb_disk_port},'
                         f'drive=usbdisk-{USB_DISKS[0][0]},serial={USB_DISKS[0][1]}']
        else:
            with (out / 'usb.raw').open('wb') as blank:
                blank.truncate(16 * 1024 * 1024)
            usb_disk = ['-drive', f'if=none,id=usbdisk,format=raw,snapshot=on,file={out.as_posix()}/usb.raw',
                        '-device', 'usb-storage,bus=usbxhci.0,port=2,drive=usbdisk' +
                        (',serial=' if args.usb_no_serial else '')]
        # Without USB 3 ports (p3=0) the storage device attaches at high speed.
        controller = 'qemu-xhci,id=usbxhci' + (',p3=0' if args.usb_high_speed else '')
        if args.usb_ports:
            controller += ',p2=%d,p3=%d' % args.usb_ports
        # With --usb-hub the keyboard and the mouse sit on ports 1 and 2 of a
        # hub on root port 1. The storage device stays on a root port.
        command += ['-device', controller]
        if args.usb_hub:
            command += ['-device', 'usb-hub,id=usbhub,bus=usbxhci.0,port=1',
                        '-device', 'usb-kbd,id=usbkbd,bus=usbxhci.0,port=1.1']
        else:
            command += ['-device', 'usb-kbd,id=usbkbd,bus=usbxhci.0,port=1']
        command += usb_disk
        if args.usb_input:
            command += ['-device', 'usb-mouse,bus=usbxhci.0,port=' + ('1.2' if args.usb_hub else '3')]
        if args.usb_net:
            # The device gets a network of its own with nobody else on it.
            command += ['-netdev', 'hubport,id=usbnet0,hubid=1',
                        '-device', 'usb-net,bus=usbxhci.0,port=4,netdev=usbnet0']
    if blank_disk:
        with (out / 'blank.raw').open('wb') as blank:
            blank.truncate(16 * 1024 * 1024)
        command += ['-drive', f'if=none,id=blank,format=raw,snapshot=on,file={out.as_posix()}/blank.raw']
    if args.blank_ahci_disk:
        command += ['-device', 'ich9-ahci,id=ahci', '-device', 'ide-hd,bus=ahci.0,drive=blank']
    if smmu_group:
        command += ['-device', 'virtio-blk-pci,drive=blank,addr=05.1,disable-legacy=on,iommu_platform=on']
    (out / 'command.json').write_text(json.dumps(command, indent=2))
    with (out / 'qemu.log').open('w') as log:
        # QEMU's temporary disk snapshots must be writable even when the
        # host's default /var/tmp is read-only in a restricted test environment.
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log,
                                   text=True, bufsize=1,
                                   env={**os.environ, 'TMPDIR': str(out)},
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
        replies = queue.Queue()

        def read_replies():
            for line in process.stdout:
                replies.put(line)
            replies.put(None)

        # A reader thread keeps QMP deadlines effective on both Windows pipes
        # and POSIX. It exits when QEMU closes stdout during final cleanup.
        reader = threading.Thread(target=read_replies, daemon=True)
        reader.start()

        def receive():
            line = replies.get(timeout=10)
            if line is None:
                raise RuntimeError('QMP connection closed')
            return json.loads(line)

        def qmp(execute, arguments=None):
            request = {'execute': execute}
            if arguments is not None:
                request['arguments'] = arguments
            process.stdin.write(json.dumps(request) + '\n')
            process.stdin.flush()
            while True:
                reply = receive()
                if 'error' in reply:
                    raise RuntimeError(str(reply['error']))
                if 'return' in reply:
                    return reply['return']

        def take_first_picture(log):
            # The guest runs on, so a picture can show a draw or a copy that has not
            # ended. The caller then tries again a second later.
            if not console_picture.IMAGE_SHOWN.search(log):
                return None
            picture = console_picture.dump(qmp, out / 'screen-first.ppm')
            text = (out / 'serial.log').read_text(errors='replace')
            return picture if console_picture.find_position(picture, text)[0] is not None else None

        try:
            receive()
            qmp('qmp_capabilities')
            started = time.monotonic()
            pci_cleared = []
            if args.pci_clear:
                serial = out / 'serial.log'
                pci_cleared = qemu_pci_registers.stop_and_clear(
                    qmp, lambda: serial.read_text(errors='replace') if serial.exists() else '', args.pci_clear,
                    args.timeout)
                (out / 'pci-cleared.json').write_text(json.dumps(pci_cleared, indent=2))
            ready_at = None
            first_picture = last_picture = None
            failures = []
            services = ('process', 'file', 'device', 'net', 'usb', 'serve')
            text = ''
            # Negative runs expect the disk to be refused, so the virtio
            # driver's warning and error lines are not failures there.
            iommu_case = args.smmu_case or args.vtd_case
            negative = iommu_case in NEGATIVE_CASES[args.iommu]
            # The DMA policy that deviced must log. Behind a unit that the
            # kernel starts it describes the root as translated. An SMMU that
            # is left alone gives no policy, a VT-d unit direct DMA.
            expect_translated = args.iommu != 'none' and iommu_case != 'unsupported-unit'
            boot_mounted = data_mounted = direct_policy = translated_policy = dma_rejected = False
            while time.monotonic() - started < args.timeout:
                if process.poll() is not None:
                    raise RuntimeError('QEMU exited early')
                text = (out / 'serial.log').read_text(errors='replace')
                swap_failed = DMAR_SWAP_FAILED.search(text)
                if swap_failed is not None:
                    raise RuntimeError(f'The UEFI program did not start the loader: {swap_failed[1]}')
                if args.screendump and first_picture is None:
                    first_picture = take_first_picture(text)
                failures = [line for line in text.splitlines() if any(marker in line for marker in
                            ('DebugPanic(', 'MSSync timeout', 'did not complete startup',
                             'Crashed in module', 'FATAL EXCEPTION OCCURRED', 'Received signal', 'CapabilityVerify missing'))
                            or (not negative and re.search(r'\[(?:warn|error)-\d+-virtio-(?:blk|net)\.dll\]', line))]
                if not negative:
                    failures += [line for line in text.splitlines()
                                 if 'Failed to initialize Virtio block device:' in line]
                boot_mounted = '__OnStorageReady(path=/boot)' in text
                data_mounted = '__OnStorageReady(path=/data)' in text
                direct_policy = 'direct' in ROOT_DMA_LINE.findall(text)
                translated_policy = 'translated' in ROOT_DMA_LINE.findall(text)
                dma_rejected = find_dma_refusal(args.iommu, iommu_case, text)
                if failures:
                    break
                ready = all(f'path=/service/{service})' in text for service in services)
                if negative:
                    ready &= dma_rejected and not direct_policy and not boot_mounted and not data_mounted
                    ready &= translated_policy == expect_translated
                else:
                    ready &= data_mounted and 'InstallBundledApplications no bundled apps!' in text
                    if args.arch == 'arm64':
                        # The ARM64 recipe has EFI FAT and MFS /data partitions.
                        # Only the AMD64 recipe includes an MFS /boot partition.
                        ready &= translated_policy if expect_translated else direct_policy
                    else:
                        ready &= boot_mounted
                        if args.iommu == 'intel':
                            ready &= translated_policy if expect_translated else direct_policy
                    if legacy_devices:
                        ready &= 'virtio-net ready device=' in text
                    if args.iommu_testdev:
                        ready &= TESTDEV_FINAL_LINE.search(text) is not None
                    if args.xhci_devices:
                        ready &= not check_xhci_devices(text, args.usb_high_speed)
                    if args.usb_net:
                        ready &= not check_usb_net(text)
                    if args.usb_hub:
                        ready &= not check_usb_hub(text, args.usb_input)
                if not ready:
                    ready_at = None
                if ready and ready_at is None:
                    ready_at = time.monotonic()
                    print(f'VirtIO: {args.arch}/{args.iommu} checkpoints reached; observing {args.observe_seconds}s', flush=True)
                if ready_at is not None and time.monotonic() - ready_at >= args.observe_seconds:
                    break
                time.sleep(1)
            observed = time.monotonic() - ready_at if ready_at else 0
            ps2_input = exercise_ps2_input(qmp, out / 'serial.log') if args.ps2_input and ready_at else []
            usb_input = exercise_usb_input(qmp, out / 'serial.log') if args.usb_input and ready_at else None
            usb_replug = exercise_usb_replug(qmp, out / 'serial.log', '1.1' if args.usb_hub else '1') \
                if args.usb_replug and ready_at else None
            usb_hub_replug = exercise_usb_hub_replug(qmp, out / 'serial.log') \
                if args.usb_hub_replug and ready_at else None
            usb_disk_replug = exercise_usb_disk_replug(qmp, out / 'serial.log', usb_disk_port, usb_disks) \
                if args.usb_disk_replug and ready_at else None
            power_button = press_power_button(qmp, out / 'serial.log', process) \
                if args.power_button and ready_at else None
            text = (out / 'serial.log').read_text(errors='replace')
            qmp('stop')
            if args.screendump:
                last_picture = console_picture.dump(qmp, out / 'screen.ppm')
            if args.arch == 'arm64':
                capture_acpi(qmp, text, out)
            blocks = qmp('query-blockstats')
            (out / 'block-stats.json').write_text(json.dumps(blocks, indent=2))
            storage = next(block['stats'] for block in blocks if block.get('device') == 'storage')
            trace = (out / 'trace.log').read_text(errors='replace')
            result = {'boot_complete': ready_at is not None, 'observed_seconds': observed,
                      'arch': args.arch, 'machine': machine, 'iommu': args.iommu,
                      'boot_mounted': boot_mounted, 'data_mounted': data_mounted,
                      'direct_policy': direct_policy, 'translated_policy': translated_policy,
                      'dma_rejected': dma_rejected,
                      'cpus_online': 1 + len(set(re.findall(r'CpuCoreStart (\d+) is online', text))),
                      'failures': failures,
                      'virtio_completions': trace.count('virtio_blk_req_complete '),
                      'virtio_errors': re.findall(r'virtio_blk_req_complete .* status ([1-9][0-9]*)', trace),
                      'storage_reads': storage['rd_operations'], 'storage_writes': storage['wr_operations'],
                      'storage_read_bytes': storage['rd_bytes'], 'storage_write_bytes': storage['wr_bytes'],
                      # MFS logs this only after MfsCreateRecord succeeds. The
                      # entry trace alone also appears when a write fails.
                      'guest_created_directories': re.search(
                          r'FsCreate returned 0 \(0x[0-9a-fA-F]+\) apps\r?$', text, re.MULTILINE) is not None}
            # The VT-d case function-group has no virtio disk.
            virtio_used = result['virtio_completions'] > 0 or args.vtd_case == 'function-group'
            result['pass'] = (result['boot_complete'] and observed >= args.observe_seconds
                              and result['cpus_online'] == 4 and not failures
                              and not result['virtio_errors'] and virtio_used
                              and result['storage_reads'] > 0 and result['storage_writes'] > 0
                              and result['guest_created_directories'])
            if negative:
                # UEFI uses block I/O to load the OS. Its trace is not evidence
                # that a production driver obtained a DMA context.
                result['pass'] = (result['boot_complete'] and observed >= args.observe_seconds
                                  and result['cpus_online'] == 4 and not failures and dma_rejected
                                  and not direct_policy and not boot_mounted and not data_mounted)
            if args.arch == 'arm64':
                result['guest_errors'] = check_guest_errors(out / 'guest-errors.log')
                result['pass'] &= not result['guest_errors']['problems']
                result['acpi'] = {'problems': check_acpi_arm64(text, args.smmu_case if args.iommu == 'smmuv3'
                                                               else None, args.second_serial is not None)}
                result['pass'] &= not result['acpi']['problems']
                if not negative:
                    result['message_interrupts'] = check_message_interrupts(args.iommu, text)
                    result['pass'] &= not result['message_interrupts']['problems']
            if args.iommu == 'smmuv3':
                result['smmu'] = evaluate_smmu_case(args.smmu_case, text, trace, qmp, out, result,
                                                    args.iommu_testdev)
                result['pass'] &= not result['smmu']['problems']
            if args.iommu == 'intel':
                result['vtd'] = evaluate_vtd_case(args.vtd_case, text, trace, qmp, out, result,
                                                  args.iommu_testdev)
                result['pass'] &= not result['vtd']['problems']
            if args.iommu_testdev and args.iommu == 'none':
                result['testdev'] = check_direct_testdev(text, trace)
                result['pass'] &= not result['testdev']['problems']
            if args.arch == 'amd64':
                result['acpi'] = {'problems': check_acpi_x86(text, args.machine, bool(args.acpitable),
                                                             args.expect_failed_ini,
                                                             'translated' if expect_translated else 'direct')}
                result['pass'] &= not result['acpi']['problems']
            if args.expect_acpi_power:
                has_ecdt = any(t.read_bytes()[:4] == b'ECDT' for t in args.acpitable)
                result['acpi_power'] = {'problems': check_acpi_power(text, has_ecdt)}
                result['pass'] &= not result['acpi_power']['problems']
            if args.xhci_devices:
                result['xhci'] = {'problems': check_xhci_devices(text, args.usb_high_speed)}
                result['pass'] &= not result['xhci']['problems']
            if args.usb_ports:
                result['usb_ports'] = {'problems': check_usb_ports(text, args.usb_ports)}
                result['pass'] &= not result['usb_ports']['problems']
            if args.usb_net:
                result['usb_net'] = {'problems': check_usb_net(text)}
                result['pass'] &= not result['usb_net']['problems']
            if args.usb_hub:
                result['usb_hub'] = {'problems': check_usb_hub(text, args.usb_input)}
                result['pass'] &= not result['usb_hub']['problems']
            if args.expect_failed_ini is not None:
                result['namespace'] = {'problems': check_namespace_failures(text, args.expect_failed_ini)}
                result['pass'] &= not result['namespace']['problems']
            if args.pci_clear:
                result['pci_clear'] = {'registers': pci_cleared,
                                       'problems': qemu_pci_registers.check_log(text, args.pci_clear, args.pci_expect,
                                                                               args.expect_power_method)}
                result['pass'] &= not result['pci_clear']['problems']
            if args.screendump:
                problems, found = console_picture.check_console(first_picture, last_picture, text)
                result['console'] = {'problems': problems, **found}
                result['pass'] &= not problems
            if args.expect_waiting:
                result['waiting'] = {'problems': check_waiting_device(text)}
                result['pass'] &= not result['waiting']['problems']
            if args.pci_acpi_node:
                result['pci_acpi_node'] = {'problems': check_pci_acpi_node(text)}
                result['pass'] &= not result['pci_acpi_node']['problems']
            if args.power_button:
                result['power_button'] = power_button
                result['pass'] &= (power_button is not None and power_button['logged_after_seconds'] is not None
                                   and power_button['still_running'])
            if args.ps2_input:
                result['ps2_input'] = ps2_input
                result['pass'] &= (len(ps2_input) == len(PS2_INPUT_STEPS) and
                                   all(step['reported_seconds'] is not None for step in ps2_input))
            if args.usb_input:
                result['usb_input'] = usb_input
                result['pass'] &= usb_input is not None and not usb_input['problems']
            if args.usb_replug:
                result['usb_replug'] = usb_replug
                result['pass'] &= usb_replug is not None and not usb_replug['problems']
            if args.usb_disk_replug:
                result['usb_disk_replug'] = usb_disk_replug
                result['pass'] &= usb_disk_replug is not None and not usb_disk_replug['problems']
            if args.usb_hub_replug:
                result['usb_hub_replug'] = usb_hub_replug
                result['pass'] &= usb_hub_replug is not None and not usb_hub_replug['problems']
            if blank_disk:
                blank = next(block['stats'] for block in blocks if block.get('device') == 'blank')
                result['blank_disk_reads'] = blank['rd_operations']
                result['blank_disk_writes'] = blank['wr_operations']
                result['unknown_filesystem_reported'] = 'Unknown filesystem detected' in text
                result['pass'] &= (result['unknown_filesystem_reported']
                                   and result['blank_disk_reads'] >= 3
                                   and result['blank_disk_writes'] == 0)
            (out / 'results.json').write_text(json.dumps(result, indent=2))
            print(json.dumps(result), flush=True)
            if not result['pass']:
                raise RuntimeError('VirtIO boot acceptance failed; inspect artifacts')
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            reader.join(timeout=5)
            if args.vtd_case in VTD_RESERVED_CASES:
                # The next run builds its disk again, and this one has 4 GB.
                disk.unlink(missing_ok=True)


if __name__ == '__main__':
    main()
