"""Replay display windows on the Raspberry Pi 4 device pool with the real allocator.

The pool sizes are read from boards/rpi/device-pool.c, so a change of a size
is replayed without a change here. The test prints the shortest sequence of
windows in which an image finds no room, with the layout of the pool.
"""
import argparse
from pathlib import Path
import re
import tempfile

import arm64_modules
from shm_device_test import ROOT, run_host_test

TEST = "testing/device_pool_replay_test.c"
MEMORY = "kernel/components/memory.c"
STACK = "kernel/utils/memory_stack.c"
SIZES = arm64_modules.source("board-rpi", "device-pool.c")


def pool_size(name):
    text = (ROOT / SIZES).read_text()
    found = re.findall(rf"^#define {name}\s+(0x[0-9A-Fa-f]+)U$", text, re.MULTILINE)
    assert len(found) == 1, name
    return int(found[0], 16)


def run(size, small, sources=(TEST, MEMORY, STACK), **options):
    run_host_test("device-pool-replay-test", "component/memory.h", sources,
                  (f"-DTEST_POOL_SIZE={size:#x}U", f"-DTEST_SMALL_POOL_SIZE={small:#x}U"), **options)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    size = pool_size("__RPI4_DEVICE_POOL_SIZE")
    small = pool_size("__RPI4_DEVICE_POOL_SMALL_SIZE")
    run(size, small)
    if not args.mutation_check:
        return

    # A pool with room for four images of 3840x2160 and not for a fifth.
    run(0x9000000, small, mutation="a pool of 144 MiB")
    print("Rejected mutation: a pool of 144 MiB", flush=True)
    # The size before the console image got its room.
    run(0xB000000, small, mutation="a pool of 176 MiB")
    print("Rejected mutation: a pool of 176 MiB", flush=True)
    # A smaller pool that cannot make a window of 1920x1080 again.
    run(size, 0x2000000, mutation="a small pool of 32 MiB")
    print("Rejected mutation: a small pool of 32 MiB", flush=True)

    mutations = (
        ("large blocks from the low end", MEMORY,
         "if (length >= __DEVICE_LARGE_ALLOCATION_BYTES) {", "if (false) {"),
        ("small blocks from the high end", MEMORY,
         "if (length >= __DEVICE_LARGE_ALLOCATION_BYTES) {", "if (true) {"),
        ("released blocks do not return", MEMORY,
         "        (int)(allocation->Length / pageSize)\n", "        1\n"),
        ("free pieces are not joined with the next one", STACK,
         "        joinNext = distance == count;", "        joinNext = false;"),
        ("free pieces are not joined with the one before", STACK,
         "        joinPrevious = distance == previous->BlockCount;", "        joinPrevious = false;"),
        ("large blocks from the low end of a free piece", STACK,
         "        candidate = item->Base + (item->BlockCount - count) * stack->block_size;",
         "        candidate = item->Base;"),
    )
    with tempfile.TemporaryDirectory(prefix="vali-device-pool-replay-") as directory:
        for index, (name, source, before, after) in enumerate(mutations):
            text = (ROOT / source).read_text()
            assert text.count(before) == 1, name
            mutant = Path(directory) / f"mutant-{index}.c"
            mutant.write_text(text.replace(before, after))
            sources = tuple(str(mutant) if path == source else path for path in (TEST, MEMORY, STACK))
            run(size, small, sources, mutation=name)
            print("Rejected mutation:", name, flush=True)


if __name__ == "__main__":
    main()
