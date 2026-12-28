#!/usr/bin/env python3
"""Check who copies to and from the memory of a program, and that each caller may do so.

MemorySpaceCopyFromUser and MemorySpaceCopyToUser can sleep, as they fill a page that was never
touched. No caller may hold a spinlock or have interrupts off. On a loaded machine such a mistake
only shows when a page is missing at the wrong moment, so this test reads the sources instead:

  - CALLERS names every function that calls one of the two, and how often. A new call fails the test
    until it has been read and added here. Before that, check that the function is only reached with
    interrupts on and without a spinlock. Check too that it takes back what it did when a write
    fails, as a failed write can leave its first part.
  - No call lies between the start and the end of a part with interrupts off or a spinlock held in
    its function.
  - LOCKED names the functions that hold a mutex during a call. The page fault handler takes the
    locks of the memory space and of shared memory, so nobody who holds one of those may wait for
    such a mutex.
  - NO_SLEEP names the callers of MemorySpaceTryCopyToUser, which run where sleeping is not allowed.
  - Every mapping in the memory of a process is one for userspace. On x86 the CPU lets the kernel
    use any other page, and a copy does not look at the page itself.

--mutation-check breaks each rule in a copy of a source text and requires the test to fail."""
import argparse
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
KERNEL = 'kernel'
COPIES = ('kernel/memory/space/usercopy.c', 'kernel/include/memoryspace.h')

# {file: {function: (calls that read, calls that write)}}
CALLERS = {
    'kernel/api/dma.c': {
        'ScDmaOpenBound': (1, 1), '__PublishMapping': (0, 1), 'ScDmaAllocate': (1, 0), 'ScDmaCreateStorage': (0, 1),
        'ScDmaMapShm': (1, 0), 'ScDmaGetSegments': (0, 2),
    },
    'kernel/api/dma_attachment.c': {
        'ScDmaManagerCreate': (0, 1), 'ScDmaAttachmentRegister': (1, 1), 'ScDmaManagerReadEvents': (0, 2),
        'ScDmaAttachmentRemove': (1, 0), 'ScDmaAttachmentBind': (1, 1), 'ScDmaAttachmentPrepareStop': (1, 1),
        'ScDmaAttachmentCompleteStop': (1, 0),
    },
    'kernel/api/dma_domain.c': {
        'ScDmaDomainCreate': (1, 1), 'ScDmaDomainDestroy': (1, 0), 'ScDmaAttachmentRegisterTranslated': (1, 1),
    },
    'kernel/api/dma_region.c': {
        'ScDmaRegionSessionOpen': (1, 1),
    },
    'kernel/api/firmware.c': {
        'ScFirmwareMemoryMap': (1, 1), 'ScFirmwareMemoryQuery': (1, 1), 'ScFirmwareDmaQuery': (1, 1),
    },
    'kernel/api/handles.c': {
        'ScCreateHandle': (0, 1), 'ScHandleRegisterProvider': (0, 1), 'ScHandleImport': (1, 1), 'ScHandleValidate': (1, 1),
        'ScGrantTokenCreate': (1, 1), 'ScListenHandleSet': (1, 0),
    },
    'kernel/api/memory.c': {
        'ScMemoryAllocate': (0, 1), 'ScMemoryProtect': (0, 1), 'ScMemoryQueryAllocation': (0, 1),
        'ScMemoryQueryAttributes': (0, 1), 'ScSHMCreate': (1, 1), 'ScSHMAttach': (0, 1), 'ScSHMAttachToken': (1, 1),
        'ScSHMDetach': (1, 1), 'ScSHMMetrics': (1, 1), 'ScSHMMap': (1, 1), 'ScSHMCommit': (1, 0), 'ScSHMUnmap': (1, 1),
        'ScCreateMemorySpace': (0, 1), 'ScGetThreadMemorySpaceHandle': (0, 1), 'ScCreateMemorySpaceMapping': (1, 2),
        'ScMapThreadMemoryRegion': (0, 2),
    },
    'kernel/api/misc.c': {
        'ScSystemDebug': (1, 0), 'ScLogRead': (1, 2),
    },
    'kernel/api/priv.c': {
        'ScInterruptMessageControllerResolve': (1, 1), 'ScInterruptLineSourceResolve': (3, 5), 'ScFirmwareQuery': (0, 1),
        '__LocateFirmwareTable': (1, 0), 'ScFirmwareTableLocate': (0, 1), 'ScFirmwareTableRead': (0, 2),
        'ScFirmwareTableMap': (0, 3), 'ScIoSpaceMap': (0, 1), 'ScInterruptAllocate': (1, 1), 'ScInterruptGetMessage': (0, 1),
        'ScInterruptBind': (1, 0), 'ScInterruptBusHandlerCreate': (0, 1), 'ScInterruptBusHandlerBind': (2, 0),
        'ScInterruptBusAttach': (2, 1),
    },
    'kernel/api/shm.c': {
        'ScShmAccessBegin': (1, 0), 'ScShmAccessCreate': (0, 1),
    },
    'kernel/api/shm_region.c': {
        'ScShmRegionsRegister': (1, 0), 'ScShmRegionSessionOpen': (0, 1),
    },
    'kernel/api/sync.c': {
        'ScFutexWait': (1, 0), 'ScAsyncQueueCreate': (0, 1), 'ScAsyncQueueWait': (1, 0),
    },
    'kernel/api/time.c': {
        'ScTimeSleep': (1, 1),
    },
    'kernel/arch/aarch64/exceptions/exceptions.c': {
        '__ReturnFromSignal': (1, 0),
    },
    'kernel/handles/provider.c': {
        'HandleProviderGetEvents': (0, 2),
    },
    'kernel/ipc.c': {
        'IpcContextSendMultiple': (1, 0),
    },
}

# Functions that hold a mutex during a call, and the mutex. The first ones are taken by the DMA
# manager when it prepares the change, and given back when the caller publishes or cancels it.
LOCKED = {
    'ScDmaAttachmentRegister': 'UpdateLock of the DMA manager',
    'ScDmaAttachmentRegisterTranslated': 'UpdateLock of the DMA manager',
    'ScDmaAttachmentBind': 'UpdateLock of the DMA manager',
    'HandleProviderGetEvents': 'g_providerLock',
}
PREPARES = ('DMAManagerPrepareAttachment(', 'DMAManagerPrepareTranslatedAttachment(', 'DMAManagerPrepareBinding(')

# {file: functions}
NO_SLEEP = {
    'kernel/arch/aarch64/thread/thread.c': ['ArchThreadContextPushInterceptor'],
    'kernel/arch/x86/thread/context-x32.c': ['ArchThreadContextPushInterceptor'],
    'kernel/arch/x86/thread/context-x64.c': ['ArchThreadContextPushInterceptor'],
}

# Places that name the memory of a process outside of a mapping call, read by hand: the allocation
# calls and the stacks of threads set MAPPING_USERSPACE with it, and the memory space compares it.
OTHER_PLACES = {
    'kernel/api/memory.c': 1,
    'kernel/arch/aarch64/thread/thread.c': 1,
    'kernel/arch/x86/thread/context-x32.c': 1,
    'kernel/arch/x86/thread/context-x64.c': 1,
    'kernel/memory/space/map.c': 6,
    'kernel/memory/space/mapping.c': 1,
}

SLEEPS = re.compile(r'\bMemorySpaceCopy(From|To)User\(')
TRIES = re.compile(r'\bMemorySpaceTryCopyToUser\(')
CLOSED = re.compile(r'\b(SpinlockAcquireIrq|SpinlockAcquire|ArchIrqStateDisable)\(')
OPEN = re.compile(r'\b(SpinlockReleaseIrq|SpinlockRelease|ArchIrqStateRestore|ArchIrqStateEnable)\(')
FUNCTION = re.compile(r'^(?:[\w\* ]+ \**)?(\w+)\((?:[^;{}]*)\)\n\{\n(.*?)^\}', re.M | re.S)
PLACEMENT = re.compile(r'\bMAPPING_VIRTUAL_(PROCESS|THREAD)\b')


def strip_comments(text):
    """The text without comments and strings, so that neither counts as code."""
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    return re.sub(r'"(?:\\.|[^"\\\n])*"', '""', re.sub(r'//[^\n]*', '', text))


def read_sources():
    """The kernel sources without the unit tests and the copy functions themselves."""
    sources = {}
    for path in sorted((ROOT / KERNEL).rglob('*.c')):
        name = path.relative_to(ROOT).as_posix()
        if not name.endswith('_test.c') and name not in COPIES:
            sources[name] = path.read_text()
    return sources


def check_calls(name, text, failures, seen):
    code = strip_comments(text)
    found = 0
    for function, body in FUNCTION.findall(code):
        calls = [match for match in SLEEPS.finditer(body)]
        found += len(calls)
        if TRIES.search(body):
            seen['tries'].setdefault(name, []).append(function)
        if not calls:
            continue
        counts = tuple(sum(match[1] == direction for match in calls) for direction in ('From', 'To'))
        seen['callers'].setdefault(name, {})[function] = counts
        if re.search(r'\bMutexLock\(', body) or any(prepare in body for prepare in PREPARES):
            seen['locked'].append(function)
        for match in calls:
            before = body[:match.start()]
            closed = [part.end() for part in CLOSED.finditer(before)]
            opened = [part.end() for part in OPEN.finditer(before)]
            if closed and (not opened or opened[-1] < closed[-1]):
                failures.append(f'{name}: {function} copies while it may not sleep')
    if found != len(SLEEPS.findall(code)):
        failures.append(f'{name}: {len(SLEEPS.findall(code)) - found} calls are in no function that this test can read')


def has_user_flag(expression, body, code):
    """Whether mapping flags contain MAPPING_USERSPACE, directly or by a variable of the function."""
    if 'MAPPING_USERSPACE' in expression:
        return True
    for variable in re.findall(r'\b[a-z]\w*\b', expression):
        for value in re.findall(rf'\b{variable}\s*\|?=\s*([^;]+);', body):
            helper = re.match(r'(__\w+)\(', value)
            source = helper and re.search(rf'^{helper[1]}\([^;{{}}]*\)\n\{{\n(.*?)^\}}', code, re.M | re.S)
            if 'MAPPING_USERSPACE' in value or (source and 'MAPPING_USERSPACE' in source[1]):
                return True
    return False


def check_mappings(name, text, failures, seen):
    code = strip_comments(text)
    found = 0
    for function, body in FUNCTION.findall(code):
        flags = [re.search(r'\.Flags\s*=\s*([^,}]+)', match[1])
                 for match in re.finditer(r'struct MemorySpaceMapOptions\)? ?(?:\w+ = )?\{(.*?)\}', body, re.S) if PLACEMENT.search(match[1])]
        flags = [match[1].strip() if match else '' for match in flags]
        for match in re.finditer(r'\bMemorySpaceCloneMapping\((.*?)\);', body, re.S):
            if PLACEMENT.search(match[1]):
                flags.append(match[1].split(',')[5].strip())
        found += len(flags)
        for expression in flags:
            if not has_user_flag(expression, body, code):
                failures.append(f'{name}: {function} maps pages in a process that are not for userspace ({expression})')
    seen['mappings'][name] = found
    others = len(PLACEMENT.findall(code)) - found
    if others != OTHER_PLACES.get(name, 0):
        failures.append(f'{name}: {others} places name the memory of a process outside of a mapping call, and '
                        f'{OTHER_PLACES.get(name, 0)} are known. Read them and correct OTHER_PLACES')


def find_failures(sources):
    """The rules that these sources break."""
    failures = []
    seen = {'callers': {}, 'tries': {}, 'locked': [], 'mappings': {}}
    for name, text in sources.items():
        if SLEEPS.search(text) or TRIES.search(text):
            check_calls(name, text, failures, seen)
        if PLACEMENT.search(text):
            check_mappings(name, text, failures, seen)
    for name in sorted(set(seen['callers']) | set(CALLERS)):
        now, known = seen['callers'].get(name, {}), CALLERS.get(name, {})
        for function in sorted(set(now) | set(known)):
            if now.get(function) != known.get(function):
                failures.append(f'{name}: {function} makes {now.get(function, (0, 0))} calls that read and write, and '
                                f'{known.get(function, (0, 0))} are known. Read the call and add it to CALLERS')
    if sorted(seen['locked']) != sorted(LOCKED):
        failures.append(f'other functions hold a mutex during a copy: {sorted(set(seen["locked"]) ^ set(LOCKED))}')
    if {name: sorted(functions) for name, functions in seen['tries'].items()} != NO_SLEEP:
        failures.append(f'other functions copy without sleeping: {seen["tries"]}')
    return failures, seen


# (what is changed, file, text, replacement, part of the message that must come). Each text is in
# its file at least once, and the first one is changed.
MEMORY, TIME, PROVIDER, SHM = ('kernel/api/memory.c', 'kernel/api/time.c', 'kernel/handles/provider.c', 'kernel/memory/shm/shm.c')
THREAD = 'kernel/arch/x86/thread/context-x64.c'
MUTATIONS = [
    ('a new function copies', TIME, '    if (!duration) {\n', '    (void)MemorySpaceCopyFromUser(&end, duration, sizeof(end));\n    if (!duration) {\n',
     'ScTimeStall makes (1, 0)'),
    ('a known function copies once more', MEMORY, '    status = SHMDetach(&handleCopy);\n',
     '    status = SHMDetach(&handleCopy);\n    (void)MemorySpaceCopyToUser(handle, &handleCopy, sizeof(SHMHandle_t));\n',
     'ScSHMDetach makes (1, 2)'),
    ('a known function copies no more', TIME, 'statusCopy = MemorySpaceCopyToUser(remainingOut, &remaining, sizeof(OSTimestamp_t));',
     'statusCopy = OS_EOK;', 'ScTimeSleep makes (1, 0)'),
    ('a copy with a spinlock held', TIME, '    oserr = MemorySpaceCopyFromUser(', '    SpinlockAcquireIrq(&g_lock);\n    oserr = MemorySpaceCopyFromUser(',
     'ScTimeSleep copies while it may not sleep'),
    ('a copy with interrupts off', TIME, '    oserr = MemorySpaceCopyFromUser(', '    ArchIrqStateDisable();\n    oserr = MemorySpaceCopyFromUser(',
     'ScTimeSleep copies while it may not sleep'),
    ('a copy before a second spinlock is released', TIME, '    oserr = MemorySpaceCopyFromUser(',
     '    SpinlockAcquire(&g_lock);\n    SpinlockRelease(&g_lock);\n    SpinlockAcquire(&g_lock);\n    oserr = MemorySpaceCopyFromUser(',
     'ScTimeSleep copies while it may not sleep'),
    ('a copy with a mutex held', TIME, '    oserr = MemorySpaceCopyFromUser(', '    MutexLock(&g_lock);\n    oserr = MemorySpaceCopyFromUser(',
     "hold a mutex during a copy: ['ScTimeSleep']"),
    ('a function without its mutex stays on the list', PROVIDER, '    MutexLock(&g_providerLock);\n    \n    if (!__ProviderExists(provider)) {\n        status = OS_ECANCELLED;\n        goto unlock;',
     '    if (!__ProviderExists(provider)) {\n        status = OS_ECANCELLED;\n        goto unlock;', "hold a mutex during a copy: ['HandleProviderGetEvents']"),
    ('a copy that this test cannot read', TIME, 'oserr_t\nScTimeSleep(', '#define COPY MemorySpaceCopyFromUser(\noserr_t\nScTimeSleep(', '1 calls are in no function'),
    ('a signal frame is written by the copy that sleeps', THREAD, 'status = MemorySpaceTryCopyToUser((void*)frame', 'status = MemorySpaceCopyToUser((void*)frame',
     'ArchThreadContextPushInterceptor makes (0, 1)'),
    ('another function copies without sleeping', TIME, '    statusCopy = MemorySpaceCopyToUser(', '    statusCopy = MemorySpaceTryCopyToUser(',
     'other functions copy without sleeping'),
    ('a kernel page in the memory of a process', SHM, 'unsigned int flags = MAPPING_PERSISTENT | MAPPING_USERSPACE;', 'unsigned int flags = MAPPING_PERSISTENT;',
     '__CreateRegularMappedBuffer maps pages in a process that are not for userspace'),
    ('a clone without userspace rights', MEMORY, '        MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT,\n        MAPPING_VIRTUAL_PROCESS\n',
     '        MAPPING_COMMIT | MAPPING_PERSISTENT,\n        MAPPING_VIRTUAL_PROCESS\n', 'ScMapThreadMemoryRegion maps pages in a process that are not for userspace'),
    ('a placement that this test cannot read', TIME, '    if (!duration) {\n', '    unsigned int placement = MAPPING_VIRTUAL_PROCESS;\n    if (!duration) {\n',
     '1 places name the memory of a process'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    args = parser.parse_args()
    sources = read_sources()
    failures, seen = find_failures(sources)
    for failure in failures:
        print('FAIL ' + failure)
    if failures:
        raise SystemExit(1)
    calls = [counts for functions in seen['callers'].values() for counts in functions.values()]
    print(f'user copy callers: {len(calls)} functions with {sum(map(sum, calls))} calls, {len(seen["locked"])} of them with a mutex, '
          f'{sum(seen["mappings"].values())} mappings in processes')
    if args.mutation_check:
        for reason, name, before, after, message in MUTATIONS:
            if before not in sources[name]:
                raise SystemExit(f'user_copy_callers_test: "{reason}" does not fit {name}')
            changed, _ = find_failures({**sources, name: sources[name].replace(before, after, 1)})
            if not any(message in failure for failure in changed):
                raise SystemExit(f'user_copy_callers_test: mutation not caught: {reason}\n{changed}')
            print(f'Rejected mutation: {reason}')
        print(f'{len(MUTATIONS)} mutations rejected')
    print('user_copy_callers_test: PASS')


if __name__ == '__main__':
    main()
