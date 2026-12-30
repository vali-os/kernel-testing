"""Compile the real Virtio net driver and the common Ethernet code against a host DMA model."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = "modules/virtio/net/"
COMMON = "librt/libddk/eth/"

# Name, source file, text to replace, new text, and the check that must fail. The check
# belongs to the rule that the mutation breaks.
MUTATIONS = [
    # The layout of a slot, and what the common code checks for it.
    ("pool token scope", COMMON + "pools.c",
     "(transfer.Token.Options.Scope & scope) != scope",
     "(transfer.Token.Options.Scope & scope) == scope",
     "__ClientOpen("),
    ("TX pool without write access", COMMON + "pools.c",
     "    status = __ValidateDescription(description);\n    if (status != OS_EOK) {",
     "    status = __ValidateDescription(description);\n    if (status != OS_EOK && !(index == ETHERNET_TX && status == OS_EPERMISSIONS)) {",
     "__ClientOpenWith(&client, 0, &pools[0], &pools[1]) == OS_EPERMISSIONS"),
    ("slot across two pages", COMMON + "pools.c",
     "if (offset / pageSize != (offset + slotSize - 1) / pageSize) {", "if (offset % pageSize != 0 && slotSize > pageSize) {",
     "__ClientOpenWith(&client, 0, &pools[0], &pools[1]) == OS_EINVALPARAMS"),
    ("no headroom in GET_INFO", DRIVER + "device.c",
     ".Headroom = sizeof(VirtioNetHeader_t),", ".Headroom = 0,",
     "client.Info.required_headroom == sizeof(VirtioNetHeader_t)"),
    ("smaller headroom in the admission", COMMON + "session.c",
     "packet->data_offset < info->required_headroom ||", "packet->data_offset < 8 ||",
     # The header would begin in the slot in front.
     "slotBytes[-i] == 0xa5"),
    ("no room for the padding", COMMON + "session.c",
     "pool->Description.slot_size - packet->data_offset < ETHERNET_MIN_FRAME_SIZE",
     "pool->Description.slot_size < ETHERNET_MIN_FRAME_SIZE",
     # The padding would end in the next slot.
     "slotBytes[slotSize + i] == 0xa5"),
    ("stale header", DRIVER + "queue.c",
     "    memcpy(frame - sizeof(header), &header, sizeof(header));",
     "    if (header.Flags) {\n        memcpy(frame - sizeof(header), &header, sizeof(header));\n    }",
     "!memcmp(g_wire, &header, sizeof(header))"),
    ("stale padding", DRIVER + "queue.c",
     "        memset(frame + length, 0, ETHERNET_MIN_FRAME_SIZE - length);\n", "",
     "g_wire[i] == 0"),
    ("DMA begins at the frame", DRIVER + "queue.c",
     "EthernetPacketBeginDma(slot, sizeof(VirtioNetHeader_t), length,", "EthernetPacketBeginDma(slot, 0, length,",
     "!memcmp(g_wire, &header, sizeof(header))"),
    ("DMA begins without the 12 header bytes", DRIVER + "queue.c",
     "EthernetPacketBeginDma(slot, sizeof(VirtioNetHeader_t), length,",
     "EthernetPacketBeginDma(slot, sizeof(VirtioNetHeader_t), length - sizeof(VirtioNetHeader_t),",
     "!memcmp(g_wire + sizeof(VirtioNetHeader_t), old + client.DataOffset, length)"),
    ("DMA ends without the 12 header bytes", DRIVER + "queue.c",
     "                ? completion.Length : 0",
     "                && completion.Length >= sizeof(VirtioNetHeader_t)\n"
     "                ? completion.Length - sizeof(VirtioNetHeader_t) : 0",
     "!memcmp(__ClientFrame(&client, CTT_NETADAPTER_DIRECTION_RX, 0), frame, lengths[i])"),
    ("receive length with the header", DRIVER + "queue.c",
     "    length = completion->Length - sizeof(header);", "    length = completion->Length;",
     "record.length == lengths[i]"),
    ("two descriptors for a frame", DRIVER + "queue.c",
     "        &buffer,\n        1,\n",
     "        (VirtioQueueBuffer_t[]) {\n"
     "            { buffer.Address, sizeof(VirtioNetHeader_t), buffer.Flags },\n"
     "            { buffer.Address + sizeof(VirtioNetHeader_t), buffer.Length - sizeof(VirtioNetHeader_t), buffer.Flags }\n"
     "        },\n        2,\n",
     "count == 1"),
    # What the driver tells about the device.
    ("medium of the registration ignored", COMMON + "netadapter.c",
     ".medium = config->Medium ? config->Medium : CTT_NETADAPTER_MEDIUM_WIRED,",
     ".medium = CTT_NETADAPTER_MEDIUM_WIRED,",
     "info.medium == CTT_NETADAPTER_MEDIUM_VIRTUAL"),
    ("medium reported as wired", DRIVER + "device.c",
     ".Medium = CTT_NETADAPTER_MEDIUM_VIRTUAL", ".Medium = CTT_NETADAPTER_MEDIUM_WIRED",
     "info.medium == CTT_NETADAPTER_MEDIUM_VIRTUAL"),
    ("duplex is not full", DRIVER + "device.c",
     ".FullDuplex = 1 }", ".FullDuplex = 0 }",
     "end.Link.duplex == CTT_NETADAPTER_DUPLEX_FULL"),
    ("MAC read again after the creation", DRIVER + "device.c",
     "    if (!(device->Features & VIRTIO_NET_F_STATUS)) {\n",
     "    if (__ReadMacAddress(device) != OS_EOK) {\n        return OS_EPROTOCOL;\n    }\n"
     "    if (!(device->Features & VIRTIO_NET_F_STATUS)) {\n",
     "g_macReads == reads"),
    # Prepare, start and stop.
    ("receive ring smaller than the pool", DRIVER + "queue.c",
     "if (stats.QueueSize < pool.SlotCount) {", "if (stats.QueueSize < VIRTIO_NET_MIN_RX_SLOTS) {",
     "__ClientOpen(&client, 0) == OS_ENOTSUPPORTED"),
    ("dropped checksum feature", DRIVER + "queue.c",
     "    if (!__OffersSessionFeatures(device)) {", "    if (0) {",
     "__ClientOpen(&client, CTT_NETADAPTER_FEATURE_TX_CHECKSUM) == OS_ENOTSUPPORTED"),
    ("link not read at prepare", DRIVER + "queue.c",
     "    status = EthernetReadConfiguration(adapter);", "    status = OS_EOK;",
     "reply.Link.status == CTT_NETADAPTER_LINK_STATUS_DOWN && reply.Link.sequence == 1"),
    ("frame sent before the start", DRIVER + "queue.c",
     "        (!receive && device->QueueState != VIRTIO_NET_QUEUES_RUNNING)) {", "        0) {",
     "__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EBUSY"),
    ("packet queued after the stop", DRIVER + "queue.c",
     "    device->QueueState = VIRTIO_NET_QUEUES_STOPPED;\n", "",
     # The queue is gone by then.
     "q != NULL"),
    ("queues polled before the start", DRIVER + "queue.c",
     "        return;\n    }\n\n    __PollQueue(device, device->ReceiveQueue, true);\n",
     "        __PollQueue(device, device->ReceiveQueue, true);\n        return;\n    }\n\n"
     "    __PollQueue(device, device->ReceiveQueue, true);\n",
     "eventCount == 0 && __QueuedFrames(&g_rxQueue) == 4"),
    ("stop leaves a slot in a queue", DRIVER + "queue.c",
     "    } while (status == OS_EOK);\n", "    } while (0);\n    status = OS_ENOENT;\n",
     "!__QueuedFrames(q)"),
    ("stop leaves a queue behind", DRIVER + "queue.c",
     "    return __ReleaseQueue(device, &device->TransmitQueue);", "    return OS_EOK;",
     "!device->TransmitQueue"),
    # Notifications of the device.
    ("notification for each frame", DRIVER + "queue.c",
     "            return OS_EINPROGRESS;\n        }\n    }\n    return status;\n",
     "            return OS_EINPROGRESS;\n        }\n    }\n"
     "    if (status == OS_EOK && device->QueueState == VIRTIO_NET_QUEUES_RUNNING) {\n"
     "        status = __NotifyQueue(device, receive);\n    }\n    return status;\n",
     "g_txQueue.Notifications == 1 && g_txQueue.Announced == 5"),
    ("no notification after a batch", DRIVER + "device.c",
     "    .Poll = VirtioNetPoll,\n    .BatchEnd = VirtioNetBatchEnd\n", "    .Poll = VirtioNetPoll\n",
     "__QueuesAnnounced()"),
    ("notification before DRIVER_OK", DRIVER + "queue.c",
     "    if (device->QueueState != VIRTIO_NET_QUEUES_RUNNING) {\n        return;\n    }\n\n    // A batch has",
     "    if (device->QueueState == VIRTIO_NET_QUEUES_STOPPED) {\n        return;\n    }\n\n    // A batch has",
     "g_driverOk"),
    ("start notifies before DRIVER_OK", DRIVER + "queue.c",
     "    status = VirtioPciFinishInitialization(&device->Transport);",
     "    status = __NotifyQueue(device, true);\n    if (status != OS_EOK) {\n        return status;\n    }\n"
     "    status = VirtioPciFinishInitialization(&device->Transport);",
     "g_driverOk"),
    ("no notification after the start", DRIVER + "queue.c",
     "    return __NotifyQueue(device, true);", "    return OS_EOK;",
     "g_rxQueue.Notifications == 1 && g_rxQueue.Announced == 4"),
    ("no notification after a poll", DRIVER + "queue.c",
     "    // all of them at once.\n    status = __NotifyQueue(device, true);",
     "    // all of them at once.\n    status = OS_EOK;",
     "g_rxQueue.Notifications == 3 && g_txQueue.Notifications == 1"),
    ("failed notification of a send batch without a fault", DRIVER + "queue.c",
     "    status = __NotifyQueue(device, false);\n    if (status != OS_EOK) {",
     "    status = __NotifyQueue(device, false);\n    if (0) {",
     "g_faults == faults + i + 1"),
    ("failed notification of a receive batch without a fault", DRIVER + "queue.c",
     "    // nothing new.\n    status = __NotifyQueue(device, true);\n    if (status != OS_EOK) {",
     "    // nothing new.\n    status = __NotifyQueue(device, true);\n    if (0) {",
     "g_faults == faults + i + 1"),
    ("failed notification of a poll without a fault", DRIVER + "queue.c",
     "    // all of them at once.\n    status = __NotifyQueue(device, true);\n    if (status != OS_EOK) {",
     "    // all of them at once.\n    status = __NotifyQueue(device, true);\n    if (0) {",
     "g_faults == faults + i + 1"),
    ("failed notification of the start ignored", DRIVER + "queue.c",
     "    return __NotifyQueue(device, true);", "    (void)__NotifyQueue(device, true);\n    return OS_EOK;",
     "__ClientStart(&client) == OS_EUNKNOWN"),
    # Teardown.
    ("reset without a transport", DRIVER + "queue.c",
     "if (device->Transport.Device == NULL || device->Transport.Closing) {", "if (device->Transport.Closing) {",
     "t->Device != NULL && !t->Closing"),
    ("reset of a closing transport", DRIVER + "queue.c",
     "if (device->Transport.Device == NULL || device->Transport.Closing) {", "if (device->Transport.Device == NULL) {",
     "t->Device != NULL && !t->Closing"),
    ("teardown leaks before the registration", DRIVER + "device.c",
     "    EthernetUnregister(&device->Adapter);\n",
     "    if (device->Adapter.Common == NULL) {\n        return OS_EOK;\n    }\n    EthernetUnregister(&device->Adapter);\n",
     "g_device->Transport.Device == NULL"),
    ("adapter published after a failed teardown", DRIVER + "device.c",
     "    EthernetUnregister(&device->Adapter);\n", "",
     "!__AdapterExists()"),
    # Results.
    ("malformed frame without a completion", DRIVER + "queue.c",
     "        EthernetComplete(adapter, slot, OS_EPROTOCOL, 0);\n        return true;", "        return true;",
     "__ClientTakeResults(client, records) == 1"),
    ("filtered frame not posted again", DRIVER + "queue.c",
     "    status = VirtioNetQueuePacket(adapter, slot);", "    status = OS_EOK;",
     "__QueuedFrames(&g_rxQueue) == 4"),
    ("failed end of a transfer without a result", DRIVER + "queue.c",
     "            EthernetComplete(adapter, slot, status, 0);\n            EthernetFault(adapter, status);\n",
     "            EthernetFault(adapter, status);\n",
     "__ClientTakeResults(client, records) == 1"),
    ("no request for another pass", DRIVER + "queue.c",
     "    atomic_fetch_or(&device->InterruptResource.PendingStatus, VIRTIO_ISR_QUEUE_INTERRUPT);\n", "",
     "__DriverTakePass()"),
]
# Needs the session core of netd, so --sessions-only leaves it out.
NETD_MUTATIONS = [
    ("adjacent RX cache lines", "services/netd/adapters/session/buffers.c",
     "        slotAlignment,\n        &stride",
     "        info->buffer_alignment,\n        &stride",
     "__QueuedFrames(&g_rxQueue) == receiveSlots"),
]

def check_mutations(command, executable, directory, mutations):
    for name, path, anchor, replacement, check in mutations:
        source = (ROOT / path).read_text()
        if source.count(anchor) != 1:
            raise RuntimeError(f"Mutation {name}: its text is {source.count(anchor)} times in {path}")
        mutant = Path(directory) / ("mutant-" + Path(path).name)
        mutant.write_text(source.replace(anchor, replacement))
        subprocess.run([str(mutant) if arg == str(ROOT / path) else arg for arg in command], check=True)
        result = subprocess.run([executable], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if result.returncode == 0:
            raise RuntimeError(f"Undetected regression: {name}")
        failed = [line for line in result.stdout.splitlines()
                  if line.startswith(("virtio_test:", "DMA model:"))]
        if not failed or check not in failed[-1]:
            raise RuntimeError(f"Mutation {name} failed at the wrong check: {result.stdout}")
        print(f"Rejected {name} mutation ({failed[-1]})", flush=True)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sessions-only", action="store_true",
                        help="test open/close without the netd integration harness")
    parser.add_argument("--mutation-check", action="store_true",
                        help="verify that faults in the slot layout, the DMA ranges and the pools are detected")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="virtio-net-test-") as directory:
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/contracts/netadapter.gr"),
                        "--out", directory, "--lang-c", "--client", "--server"], check=True)
        subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                        "--service", str(ROOT / "protocols/process.gr"),
                        "--out", directory, "--lang-c"], check=True)
        includes = ["testing/netadapter/include", "testing/include", "testing", "services/netd/adapters/session",
                    "services/netd", "modules/virtio/net", "librt/libddk/virtio/include", "librt/libddk/eth/include", "librt/libddk/eth",
                    "librt/libos/include", "librt/libgracht/include", "librt/libddk/system/include", "librt/libds/include"]
        sources = ["testing/netadapter/virtio_test.c", "testing/net_shm_mock.c"]
        if not args.sessions_only:
            sources += [f"services/netd/adapters/session/{name}.c" for name in
                        ("buffers", "session", "leases", "batches", "rx", "tx", "request-scheduler", "events")]
        sources += [f"modules/virtio/net/{name}.c" for name in ("device", "queue")]
        sources += [f"librt/libddk/eth/{name}.c" for name in ("netadapter", "session", "pools", "requests", "events")]
        sources += ["librt/libds/list.c"]
        command = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-DVALI", "-DMOLLENOS", "-DTESTING",
                   "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-fms-extensions", "-Wall", "-Wextra", "-Werror",
                   "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare", "-ffunction-sections", "-fdata-sections"]
        if args.sessions_only:
            command += ["-DVIRTIO_NET_SESSION_TEST_ONLY", "-Wno-unused-variable"]
        command += ["-I" + str(ROOT / path) for path in includes] + ["-isystem", directory]
        command += ["-idirafter", str(ROOT / "librt/libc/include")]
        command += [str(ROOT / path) for path in sources]
        command += shlex.split(os.environ.get("VIRTIO_NET_TEST_CFLAGS", ""))
        executable = str(Path(directory) / "virtio-net-test")
        command += ["-Wl,--gc-sections", "-o", executable]
        subprocess.run(command, check=True)
        subprocess.run([executable], check=True)
        if args.mutation_check:
            check_mutations(command, executable, directory,
                            MUTATIONS + ([] if args.sessions_only else NETD_MUTATIONS))

if __name__ == "__main__":
    main()
