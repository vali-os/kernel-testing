#!/usr/bin/env python3
"""Check that the kernel stacks of AMD64 hold the deepest paths that are known.

A page fault and an interrupt run on the kernel stack of the thread, on top of the system call
that they interrupt. So the stack must hold all three. This test adds up the deepest path found
for each, and what the CPU and the entry code store, and compares the sum with
THREADING_KERNEL_STACK_SIZE (kernel/include/threading.h).

Each other core starts on a smaller stack (kernel/arch/x86/smp/smp.c), and its idle thread
keeps it. No system call runs there. The test compares three cases with its size: the start of the
core with interrupts off, a core that starts the ones of its domain when an interrupt comes, and
the idle loop with an interrupt and a page fault of the kernel on top. No page fault is known
that can come there, so that part is a margin.

The sum is a floor and no proof. The paths come from the direct calls of a built kernel. A
call through a pointer is not followed, and an array whose size is only known at run time is not
counted. The search can also miss a deeper path. A stack that is smaller than the sum is too small.
A stack that is larger may still be too small.

The depths in this file are from the kernel of 2026-12-28. With a build directory (bin/kernel.mos
and bin/kernel.map of AMD64), the test measures that kernel and checks the size against it as
well. For each path it prints "found", a real path, and "bound", which no path of direct calls
without a repeated function exceeds. --mutation-check makes the stack too small in a copy
of the header and requires that the test fails. CC names another clang."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

import kernel_registers_test

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'kernel/include/threading.h'
START = ROOT / 'kernel/arch/x86/smp/smp.c'
INCLUDES = ('kernel/include', 'boot/include', 'librt/libc/include', 'librt/libos/include', 'librt/libddk/system/include',
            'librt/libds/include', 'librt/libacpi/source/include')

# The stack of each architecture: (defines, bytes).
SIZES = {'amd64': (('-D__amd64__',), 0x8000), 'i386': (('-U__amd64__', '-U__x86_64__', '-D__i386__'), 0x4000),
         'aarch64': (('-U__amd64__', '-U__x86_64__', '-D__aarch64__'), 0x8000)}

# The deepest path found for each part, with the log lines of its errors, in bytes.
SYSTEM_CALL, PAGE_FAULT, INTERRUPT = 'system call', 'page fault', 'interrupt'
DEPTHS = {SYSTEM_CALL: 9768, PAGE_FAULT: 6224, INTERRUPT: 5344}

# What an entry stores before the first C function has its frame (kernel/arch/x86/exceptions/irq-x64.s):
# the frame of the CPU (5 values), the vector and the error code, 16 registers, the home space
# and the return address. The CPU also aligns the stack to 16 bytes when no program was
# interrupted, which can take 8 more.
FRAME = 5 * 8 + 2 * 8 + 16 * 8
ENTRY = {SYSTEM_CALL: FRAME + 0x28 + 8, PAGE_FAULT: FRAME + 0x28 + 8 + 8, INTERRUPT: FRAME + 0x28 + 8 + 8}

# The same for the start stack of a core: what is on it at the start, when the core starts others,
# and in the idle loop. The start code stores 40 bytes first (boot/bios/ap.asm).
CORE_START, CORE_STARTS_OTHERS, CORE_IDLE = 'start of a core', 'start of more cores', 'idle loop'
CORE_DEPTHS = {CORE_START: 6480, CORE_STARTS_OTHERS: 5864, CORE_IDLE: 256}
START_CODE = 0x20 + 8

# These end in a stop of the kernel, so they need not return.
LEFT_OUT = {'DebugPanic', 'HardFault'}
# Steps of the search for one function.
SEARCH_LIMIT = 200000


class Depths:
    """The stack depth of the functions of a kernel, from its direct calls."""

    def __init__(self, path):
        self.binary = kernel_registers_test.Binary(path)
        if self.binary.machine != kernel_registers_test.AMD64:
            raise SystemExit(f'x86_stack_depth_test: {path} is no AMD64 kernel')
        self.binary.disassemble()
        self.frames, self.calls, self.dynamic = {}, {}, []
        for start in self.binary.functions:
            self.__read_function(start)
        self.bounds = {}
        self.__find_bounds()
        for function in self.calls:
            self.calls[function].sort(key=lambda call: -(call[1] + self.bounds[call[0]]))
        self.known = {}

    def __read_function(self, start):
        frame, calls = 0, set()
        for instruction in self.binary.body(start):
            operands = instruction.operands.strip()
            if instruction.mnemonic.startswith('push'):
                frame += 8
            elif instruction.mnemonic.startswith('sub') and operands.endswith('%rsp'):
                match = re.match(r'\$(?:0x)?([0-9a-f]+), %rsp$', operands)
                if match:
                    frame += int(match[1], 16)
                else:
                    self.dynamic.append(self.binary.functions[start][0])
            target = self.binary.target(instruction)
            function = self.binary.start_of(target) if target is not None else None
            if function is not None and function != start and self.binary.functions[function][0] not in LEFT_OUT:
                # A call stores the return address. A jump to another function does not.
                calls.add((function, 8 if instruction.mnemonic.startswith('call') else 0))
        self.frames[start], self.calls[start] = frame, sorted(calls)

    def __find_bounds(self):
        """Functions that call each other in a circle count as one group, with all of their frames."""
        index, low, stack, grouped, count = {}, {}, [], set(), 0
        for root in self.calls:
            if root in index:
                continue
            index[root] = low[root] = count
            count += 1
            stack.append(root)
            work = [(root, iter(self.calls[root]))]
            while work:
                function, calls = work[-1]
                for callee, _ in calls:
                    if callee not in index:
                        index[callee] = low[callee] = count
                        count += 1
                        stack.append(callee)
                        work.append((callee, iter(self.calls[callee])))
                        break
                    if callee not in grouped:
                        low[function] = min(low[function], index[callee])
                else:
                    work.pop()
                    if work:
                        low[work[-1][0]] = min(low[work[-1][0]], low[function])
                    if low[function] == index[function]:
                        group = stack[stack.index(function):]
                        del stack[-len(group):]
                        grouped.update(group)
                        below = max([size + self.bounds[callee] for member in group for callee, size in self.calls[member]
                                     if callee not in group] or [0])
                        bound = sum(self.frames[member] for member in group) + 8 * (len(group) - 1) + below
                        self.bounds.update(dict.fromkeys(group, bound))

    def __search(self, function, path):
        """The deepest path found from the function, and whether something cut the search short."""
        if function in self.known:
            return self.known[function], False
        self.steps += 1
        deepest, cut = 0, False
        for callee, size in self.calls[function]:
            if callee in path:
                cut = True
                continue
            if size + self.bounds[callee] <= deepest:
                break
            if self.steps > SEARCH_LIMIT:
                cut = True
                break
            depth, was_cut = self.__search(callee, path | {callee})
            cut |= was_cut
            deepest = max(deepest, depth + size)
        # A result that was cut depends on the path to it, so it is not kept.
        if not cut:
            self.known[function] = self.frames[function] + deepest
        return self.frames[function] + deepest, cut

    def of(self, name):
        """The depth found and the bound of a function."""
        addresses = self.binary.address_of(name)
        if not addresses:
            raise SystemExit(f'x86_stack_depth_test: the kernel has no function {name}')
        self.steps = 0
        return self.__search(addresses[0], frozenset(addresses[:1]))[0], self.bounds[addresses[0]]


def measure(build):
    """The deepest paths of the kernel of a build: part -> (found, bound, function)."""
    depths = Depths(build / 'bin/kernel.mos')
    calls = sorted({name for names in depths.binary.functions.values() for name in names if re.match(r'Sc[A-Z]', name)})
    # The entry calls these through a pointer, so the callers are added by hand.
    entry = {'SyscallHandle': 0, 'ExceptionEntry': 0}
    for name in entry:
        entry[name] = depths.frames[depths.binary.address_of(name)[0]] + 8
    results = {}
    chain = ['SmpApplicationCoreEntry', 'CpuCoreStart', 'CpuCoreIdleStep', 'ArchProcessorIdle', '__sti_hlt']
    frames = [depths.frames[depths.binary.address_of(name)[0]] + 8 for name in chain]
    start, others = depths.of(chain[0]), depths.of('ArchProcessorStartCore')
    for part, below, (found, bound), function in (
            (CORE_START, START_CODE, start, chain[0]),
            (CORE_STARTS_OTHERS, START_CODE + sum(frames[:2]), others, 'ArchProcessorStartCore'),
            (CORE_IDLE, START_CODE + sum(frames) - 8, (0, 0), chain[-1])):
        results[part] = (below + found, below + bound, function)
    for part, names, caller in ((SYSTEM_CALL, calls, 'SyscallHandle'), (PAGE_FAULT, ['__HandlePageFault'], 'ExceptionEntry'),
                                (INTERRUPT, ['X86InterruptHandle'], None)):
        found = {name: depths.of(name) for name in names}
        deepest = max(found, key=lambda name: found[name][0])
        extra = entry.get(caller, 0)
        results[part] = (found[deepest][0] + extra, max(bound for _, bound in found.values()) + extra, deepest)
    return results, sorted(set(depths.dynamic))


def stack_size(architecture, header):
    """THREADING_KERNEL_STACK_SIZE of an architecture, as the preprocessor sees it."""
    # Only the lines about the size are read, as the header needs the rest of the kernel.
    lines = header.splitlines()
    first = next(number for number, line in enumerate(lines) if '__aarch64__' in line and line.startswith('#if'))
    last = next(number for number, line in enumerate(lines[first:], first) if line.startswith('#endif'))
    source = '\n'.join(lines[first:last + 1]) + '\nsize = THREADING_KERNEL_STACK_SIZE\n'
    output = subprocess.run([os.environ.get('CC', 'clang'), '-E', '-P', '-x', 'c', *SIZES[architecture][0], '-'],
                            input=source, check=True, capture_output=True, text=True, timeout=60).stdout
    return int(re.search(r'size = (\w+)', output)[1], 0)


def start_stack_size(source):
    """The size of the stack that a core starts on."""
    return int(re.search(r'^#define __CORE_START_STACK_SIZE (\w+)$', source, re.M)[1], 0)


def needed_at_start(depths):
    """The bytes that the deepest known case on the start stack of a core needs."""
    interrupt = ENTRY[INTERRUPT] + depths[INTERRUPT]
    return max(depths[CORE_START], depths[CORE_STARTS_OTHERS] + interrupt,
               depths[CORE_IDLE] + interrupt + ENTRY[PAGE_FAULT] + depths[PAGE_FAULT])


def problem_of(header, source, depths):
    """What is wrong with the sizes in the header and in the source, or None."""
    size = start_stack_size(source)
    if size % 0x1000 != 0:
        return f'the start stack of a core has {size} bytes, which are no whole pages'
    if size < needed_at_start(depths):
        return f'the start stack of a core has {size} bytes, and the known paths need {needed_at_start(depths)}'
    for architecture, (_, wanted) in SIZES.items():
        size = stack_size(architecture, header)
        if size % 0x1000 != 0:
            return f'the stack of {architecture} has {size} bytes, which are no whole pages'
        if architecture == 'amd64' and size < needed(depths):
            return f'the stack of amd64 has {size} bytes, and the known paths need {needed(depths)}'
        if size != wanted:
            return f'the stack of {architecture} has {size} bytes and not {wanted}'
    return None


def needed(depths):
    return sum(depths[part] + ENTRY[part] for part in ENTRY)


AMD64_SIZE = '#define THREADING_KERNEL_STACK_SIZE  0x8000\n#elif defined(__i386__)\n'
START_SIZE = '#define __CORE_START_STACK_SIZE 0x4000\n'
MUTATIONS = [
    ('the stack has the old size', HEADER, AMD64_SIZE, AMD64_SIZE.replace('0x8000', '0x4000'), 'the known paths need'),
    ('the stack is the largest one below the sum', HEADER, AMD64_SIZE, AMD64_SIZE.replace('0x8000', '0x5000'), 'the known paths need'),
    ('the stack is not made of whole pages', HEADER, AMD64_SIZE, AMD64_SIZE.replace('0x8000', '0x7800'), 'no whole pages'),
    ('i386 gets the size too', HEADER, '#elif defined(__i386__)\n', '#elif defined(__i386__) && 0\n', 'the stack of i386'),
    ('the start stack is the largest one below the sum', START, START_SIZE, START_SIZE.replace('0x4000', '0x3000'),
     'the start stack of a core has 12288 bytes, and the known paths need'),
    ('the start stack is not made of whole pages', START, START_SIZE, START_SIZE.replace('0x4000', '0x3800'), 'no whole pages'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('builds', nargs='*', type=Path, metavar='BUILD', help='an AMD64 build directory')
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    sys.setrecursionlimit(20000)
    header, source = HEADER.read_text(), START.read_text()

    checked = [('the depths in this file', {**DEPTHS, **CORE_DEPTHS})]
    for build in args.builds:
        results, dynamic = measure(build)
        for part, (found, bound, function) in results.items():
            print(f'{build}: {part}: found {found}, bound {bound} ({function})')
        print(f'{build}: arrays of a size that is not counted: {", ".join(dynamic) or "none"}')
        checked.append((str(build), {part: found for part, (found, _, _) in results.items()}))
    for name, depths in checked:
        problem = problem_of(header, source, depths)
        if problem is not None:
            raise SystemExit(f'x86_stack_depth_test: {name}: {problem}')
        print(f'{name}: {needed(depths)} of {stack_size("amd64", header)} bytes are known to be needed, and '
              f'{needed_at_start(depths)} of {start_stack_size(source)} on the start stack of a core')

    if args.mutation_check:
        for reason, path, before, after, expected in MUTATIONS:
            texts = {HEADER: header, START: source}
            if texts[path].count(before) != 1:
                raise SystemExit(f'x86_stack_depth_test: "{reason}" does not fit {path.name}')
            texts[path] = texts[path].replace(before, after)
            problem = problem_of(texts[HEADER], texts[START], checked[0][1])
            if problem is None or expected not in problem:
                raise SystemExit(f'x86_stack_depth_test: mutation not caught: {reason} ({problem})')
            print(f'Rejected mutation: {reason} ({problem})')
        print(f'{len(MUTATIONS)} mutations rejected')
    print('x86_stack_depth_test: PASS')


if __name__ == '__main__':
    main()
