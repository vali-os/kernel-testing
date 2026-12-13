"""Mutation check of the device storage of the V3D hardware library, and of
the job forms that are tied to it.

The hardware library creates the storage of every buffer through its own
DMA context (GraphicsShmDeviceStorageCreate, called from memory.c of
modules/graphics/v3d/hardware). The host tests graphics-v3d-hardware-storage
and graphics-v3d-cache check that. Because of that storage the library also
offers session jobs: GraphicsV3dStorageSetUp sets the storage and the job
forms (backend->Forms) together, and GraphicsV3dBackendHardware reports the
forms. graphics-v3d-hardware-session, graphics-v3d-hardware-bring-up,
graphics-v3d-session, graphics-v3d-triangle and graphics-v3d-vali-hardware
check the forms and the session jobs of the library and of the board test
program. This script shows that the tests see each fault below: it builds the
harness once without a change, and once for each fault with the fault put
into a copy of the sources, and runs the tests.

The faults of the storage:
- plain-shm: the library creates storage with plain SHM again (the Create of
  GraphicsShmStorageOperations), which has the cache policy of ordinary
  memory, not the one of the GPU.
- release-before-unmap: the core destroys a buffer's storage while a mapping
  of the buffer is still bound, so the storage is released before its device
  mapping is gone (the check of BoundMappings in collection.c is removed).
- wrong-context: the library creates storage through the DMA context of the
  first backend it ever saw, not through the context of the backend it is
  called for. The DMA model hands out its two contexts in turns, so the
  second fixture of a test sees it.

The faults of the tie between the storage and the job forms:
- session-jobs-on-plain-shm: GraphicsV3dStorageSetUp keeps the plain SHM
  Create and still sets both job forms, so session jobs are offered on
  storage that is cached for the CPU.
- list-jobs-on-device-storage: GraphicsV3dStorageSetUp sets list jobs only
  on device storage.
- forms-not-reported: GraphicsV3dBackendHardware reports list jobs only,
  whatever the backend recorded.

Other faults of session jobs:
- no-device-uses: the library begins no device use for a job, also not on
  the mappings a session job names.
- unbind-during-session-job: the core unbinds a released mapping while a
  pending session job may still use it (GraphicsMappingSessionUses is no
  longer asked in mapping.c).
- program-sends-list-form: the board test program leaves the session job
  flag clear in a session run (V3dTestSetJobForm in test_run.c).
- program-ignores-bit-9: the program does not check feature bit 9 before a
  session run.
- program-busy-check-skipped: the write-while-busy test counts the first
  jobs as pending whatever the driver answers.
- program-writes-before-submit: the write-while-busy test writes the second
  list before it sends the first jobs, so it never writes while the GPU is
  busy.
- program-ignores-failed-first-job: the write-while-busy test does not look
  at the result of each first job, so a first job that a reset ended with an
  error goes unreported while the other seven clear the first target.
- program-busy-list-runs-once: the write-while-busy test builds its first
  list with one supertile run, so each first job ends about as fast as a
  submit call takes. That is the fault a Compute Module 5 run found on
  2026-12-13 (the first jobs ended before the second list was written).
- program-busy-runs-too-few: the number of supertile runs of the first list
  (V3D_SESSION_BUSY_SUPERTILE_RUNS) is set to 1.
- program-logs-in-quiet-window: the write-while-busy test logs the line of
  its first submits right after them, before the second list is written.
  On a Raspberry Pi 4 two such lines took longer than the first jobs ran
  (2026-12-13).

The faults of feature bit 3 (client views without CPU access calls), which
the storage states and the core reports from it. graphics-client-views,
graphics-v3d-hardware-storage, graphics-v3d-vali-cpu-access,
graphics-v3d-vali-hardware and graphics-v3d-clear check it:
- views-bit-on-plain-shm: the plain SHM table states that views need no
  access calls, so a service on cached memory reports bit 3.
- views-bit-not-stated: GraphicsV3dStorageSetUp leaves the value of the SHM
  table, so the hardware library's device storage gets no bit 3.
- views-bit-not-reported: GraphicsServiceFeatures never reports bit 3.
- mesa-waits-with-bit: Mesa's layer ignores the bit, and its begin of CPU
  use still waits for the jobs of the buffer.
- mesa-skips-wait-without-bit: Mesa's layer does not wait without the bit.
- program-no-calls-without-bit: the board test program's views make no CPU
  access calls without the bit.
- program-calls-with-bit: the program's views make the access calls also
  with the bit.
A missing barrier is no fault here: the host cannot see it (see the README).

The copies go to --work, and the harness options GRAPHICS_COMMON_DIR,
GRAPHICS_SHM_DIR, V3D_HARDWARE_DIR, V3D_VALI_DIR and V3D_TEST_DIR point at
them. The tree is only read. Each
build directory is new, so run it in a memory limited scope:

    systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \\
        python3 testing/graphics/device_storage_mutations.py --work build/<new directory>

The check passes when the tests pass without a change, and each fault makes
every test named for it fail. It writes results.json in --work.
"""
import argparse
import json
from pathlib import Path
import shutil
import subprocess

HARNESS = Path(__file__).resolve().parent
ROOT = HARNESS.parents[1]

# The tests the check builds and runs.
TESTS = {
    'graphics-v3d-hardware-storage': 'graphics-v3d-hardware-storage-test',
    'graphics-v3d-cache': 'graphics-v3d-cache-test',
    'graphics-v3d-hardware-session': 'graphics-v3d-hardware-session-test',
    'graphics-v3d-hardware-bring-up': 'graphics-v3d-hardware-bring-up-test',
    'graphics-v3d-session': 'graphics-v3d-session-test',
    'graphics-v3d-triangle': 'graphics-v3d-triangle-test',
    'graphics-v3d-vali-hardware': 'graphics-v3d-vali-hardware-test',
    'graphics-client-views': 'graphics-client-view-test',
    'graphics-v3d-vali-cpu-access': 'graphics-v3d-vali-cpu-access-test',
    'graphics-v3d-clear': 'graphics-v3d-clear-test',
}

# The tests that check the job forms of the library from the outside: the
# forms it reports, describe_gpu, and the jobs Mesa's layer and the board test
# program send because of them.
FORM_TESTS = ['graphics-v3d-hardware-session', 'graphics-v3d-hardware-bring-up', 'graphics-v3d-session',
              'graphics-v3d-triangle', 'graphics-v3d-vali-hardware']

# Each fault: the harness option whose sources it changes, the source
# directory, the file, the text to replace (found exactly once), the new
# text, and the tests that must fail.
MUTATIONS = {
    'plain-shm': {
        'option': 'V3D_HARDWARE_DIR',
        'directory': 'modules/graphics/v3d/hardware',
        'file': 'memory.c',
        'old': 'status = GraphicsShmDeviceStorageCreate(backend->Dma, size, storageOut);',
        'new': '(void)backend;\n    status = GraphicsShmStorageOperations()->Create(device, size, storageOut);',
        'fails': ['graphics-v3d-hardware-storage', 'graphics-v3d-cache'],
    },
    'release-before-unmap': {
        'option': 'GRAPHICS_COMMON_DIR',
        'directory': 'modules/graphics/common',
        'file': 'collection.c',
        'old': 'if (buffer->Public || buffer->PendingJobs != 0 || buffer->BoundMappings != 0) {',
        'new': 'if (buffer->Public || buffer->PendingJobs != 0) {',
        'fails': ['graphics-v3d-hardware-storage'],
    },
    'wrong-context': {
        'option': 'V3D_HARDWARE_DIR',
        'directory': 'modules/graphics/v3d/hardware',
        'file': 'memory.c',
        'old': 'status = GraphicsShmDeviceStorageCreate(backend->Dma, size, storageOut);',
        'new': ('static struct DMAContext* firstContext;\n'
                '    if (firstContext == NULL) {\n'
                '        firstContext = backend->Dma;\n'
                '    }\n'
                '    status = GraphicsShmDeviceStorageCreate(firstContext, size, storageOut);'),
        'fails': ['graphics-v3d-hardware-storage'],
    },
    'session-jobs-on-plain-shm': {
        'option': 'V3D_HARDWARE_DIR',
        'directory': 'modules/graphics/v3d/hardware',
        'file': 'memory.c',
        'old': 'backend->Storage.Create = __CreateStorage;',
        'new': '(void)__CreateStorage;',
        'fails': ['graphics-v3d-hardware-session', 'graphics-v3d-hardware-storage', 'graphics-v3d-cache'],
    },
    'list-jobs-on-device-storage': {
        'option': 'V3D_HARDWARE_DIR',
        'directory': 'modules/graphics/v3d/hardware',
        'file': 'memory.c',
        'old': 'backend->Forms = GraphicsV3dListAndSessionJobs;',
        'new': 'backend->Forms = GraphicsV3dListJobsOnly;',
        'fails': FORM_TESTS,
    },
    'forms-not-reported': {
        'option': 'V3D_HARDWARE_DIR',
        'directory': 'modules/graphics/v3d/hardware',
        'file': 'backend.c',
        'old': '.Forms = backend->Forms',
        'new': '.Forms = GraphicsV3dListJobsOnly',
        'fails': FORM_TESTS,
    },
    'no-device-uses': {
        'option': 'V3D_HARDWARE_DIR',
        'directory': 'modules/graphics/v3d/hardware',
        'file': 'queue.c',
        'old': '            record->UseCount++;\n        }\n    }\n',
        'new': '            record->UseCount++;\n        }\n    }\n    record->UseCount = 0;\n',
        'fails': ['graphics-v3d-hardware-session', 'graphics-v3d-session', 'graphics-v3d-triangle'],
    },
    'unbind-during-session-job': {
        'option': 'GRAPHICS_COMMON_DIR',
        'directory': 'modules/graphics/common',
        'file': 'mapping.c',
        'old': 'if (mapping->PendingJobs != 0 || GraphicsMappingSessionUses(session, mapping) != 0) {',
        'new': '(void)session;\n    if (mapping->PendingJobs != 0) {',
        'fails': ['graphics-v3d-hardware-session'],
    },
    'program-sends-list-form': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'test_run.c',
        'old': 'commands->Flags = V3D_TEST_FLAG_SESSION_JOB;',
        'new': 'commands->Flags = 0;',
        'fails': ['graphics-v3d-session', 'graphics-v3d-triangle'],
    },
    'program-ignores-bit-9': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'test_run.c',
        'old': 'if ((gpu->Features & V3D_TEST_GPU_FEATURE_SESSION_JOBS) == 0) {',
        'new': 'if (0) {',
        'fails': ['graphics-v3d-session'],
    },
    'program-busy-check-skipped': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'session.c',
        'old': 'answer = __AskLastFirstJob(busy, &sinceFirstUs);',
        'new': 'answer = __AskLastFirstJob(busy, &sinceFirstUs);\n    answer = OS_ETIMEOUT;',
        'fails': ['graphics-v3d-session'],
    },
    'program-writes-before-submit': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'session.c',
        'old': ('    status = __SubmitFirstJobs(busy);\n'
                '    if (status != OS_EOK) {\n'
                '        return status;\n'
                '    }\n'
                '    status = __WriteTargetList(run, busy->Version, second);\n'),
        'new': ('    status = __WriteTargetList(run, busy->Version, second);\n'
                '    if (status != OS_EOK) {\n'
                '        return status;\n'
                '    }\n'
                '    status = __SubmitFirstJobs(busy);\n'),
        'fails': ['graphics-v3d-session'],
    },
    'program-ignores-failed-first-job': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'session.c',
        'old': 'if (result != OS_EOK) {',
        'new': 'if (0) {',
        'fails': ['graphics-v3d-session'],
    },
    'program-busy-list-runs-once': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'session.c',
        'old': '__TargetInit(&busy->Targets[0], "first", V3D_CLEAR_COLOR, V3D_SESSION_BUSY_SUPERTILE_RUNS);',
        'new': '__TargetInit(&busy->Targets[0], "first", V3D_CLEAR_COLOR, V3D_CLEAR_SUPERTILE_ONCE);',
        'fails': ['graphics-v3d-session'],
    },
    'program-busy-runs-too-few': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'session.h',
        'old': '#define V3D_SESSION_BUSY_SUPERTILE_RUNS 600U',
        'new': '#define V3D_SESSION_BUSY_SUPERTILE_RUNS 1U',
        'fails': ['graphics-v3d-session'],
    },
    'program-logs-in-quiet-window': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'session.c',
        'old': '    status = __WriteTargetList(run, busy->Version, second);\n',
        'new': '    __LogFirstJobs(busy);\n    status = __WriteTargetList(run, busy->Version, second);\n',
        'fails': ['graphics-v3d-session'],
    },
    'views-bit-on-plain-shm': {
        'option': 'GRAPHICS_SHM_DIR',
        'directory': 'modules/graphics/shm',
        'file': 'storage.c',
        'old': '.ClientViewAccessCalls = GraphicsClientViewAccessCallsNeeded',
        'new': '.ClientViewAccessCalls = GraphicsClientViewAccessCallsNotNeeded',
        'fails': ['graphics-client-views'],
    },
    'views-bit-not-stated': {
        'option': 'V3D_HARDWARE_DIR',
        'directory': 'modules/graphics/v3d/hardware',
        'file': 'memory.c',
        'old': 'backend->Storage.ClientViewAccessCalls = GraphicsClientViewAccessCallsNotNeeded;',
        'new': '',
        'fails': ['graphics-v3d-hardware-storage', 'graphics-v3d-vali-hardware', 'graphics-v3d-clear'],
    },
    'views-bit-not-reported': {
        'option': 'GRAPHICS_COMMON_DIR',
        'directory': 'modules/graphics/common',
        'file': 'service.c',
        'old': 'features |= GRAPHICS_FEATURE_CLIENT_VIEWS_ANY_TIME;',
        'new': '',
        'fails': ['graphics-client-views', 'graphics-v3d-hardware-storage', 'graphics-v3d-vali-hardware',
                  'graphics-v3d-clear'],
    },
    'mesa-waits-with-bit': {
        'option': 'V3D_VALI_DIR',
        'directory': 'librt/mesa/src/broadcom/vali',
        'file': 'v3d_vali_buffer.c',
        'old': 'if (device->view_rule == V3D_VALI_VIEWS_ANY_TIME) {',
        'new': 'if (0) {',
        'fails': ['graphics-v3d-vali-cpu-access', 'graphics-v3d-vali-hardware'],
    },
    'mesa-skips-wait-without-bit': {
        'option': 'V3D_VALI_DIR',
        'directory': 'librt/mesa/src/broadcom/vali',
        'file': 'v3d_vali_buffer.c',
        'old': 'if (device->view_rule == V3D_VALI_VIEWS_ANY_TIME) {',
        'new': 'if (1) {',
        'fails': ['graphics-v3d-vali-cpu-access', 'graphics-v3d-vali-hardware'],
    },
    'program-no-calls-without-bit': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'test_views.c',
        'old': 'if (run->Views == V3dTestViewsAnyTime) {',
        'new': 'if (1) {',
        'fails': ['graphics-v3d-clear'],
    },
    'program-calls-with-bit': {
        'option': 'V3D_TEST_DIR',
        'directory': 'testing/target/v3dtest',
        'file': 'test_views.c',
        'old': 'if (run->Views == V3dTestViewsAnyTime) {',
        'new': 'if (0) {',
        'fails': ['graphics-v3d-clear'],
    },
}

# Seconds each step may take.
CONFIGURE_TIMEOUT = 600
BUILD_TIMEOUT = 1800
TEST_TIMEOUT = 600


def run(command, log, timeout):
    """Run a command with its output in log. Returns the exit code."""
    with log.open('w') as handle:
        handle.write(' '.join(str(word) for word in command) + '\n')
        handle.flush()
        return subprocess.run([str(word) for word in command], stdout=handle, stderr=subprocess.STDOUT,
                              timeout=timeout).returncode


def build_and_test(work, name, options):
    """Configure and build the two tests in a new build directory, then run
    each. Returns the tests that failed, or None when the build failed."""
    build = work / name / 'build'
    if build.exists():
        shutil.rmtree(build)
    build.mkdir(parents=True)
    logs = work / name
    command = ['cmake', '-S', HARNESS, '-B', build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Debug']
    command += [f'-D{option}={path}' for option, path in options.items()]
    if run(command, logs / 'configure.log', CONFIGURE_TIMEOUT) != 0:
        return None
    if run(['cmake', '--build', build, '--target'] + list(TESTS.values()), logs / 'build.log', BUILD_TIMEOUT) != 0:
        return None
    failed = []
    for test in TESTS:
        if run(['ctest', '--test-dir', build, '-R', f'^{test}$', '--output-on-failure'], logs / f'{test}.log',
               TEST_TIMEOUT) != 0:
            failed.append(test)
    return failed


def mutate(work, name, mutation):
    """Copy the source directory and put the fault into the copy. Returns the
    harness option that names the copy."""
    copy = work / name / 'src'
    if copy.exists():
        shutil.rmtree(copy)
    shutil.copytree(ROOT / mutation['directory'], copy)
    path = copy / mutation['file']
    text = path.read_text()
    if text.count(mutation['old']) != 1:
        raise SystemExit(f'{name}: the text to change was found {text.count(mutation["old"])} times in '
                         f'{mutation["directory"]}/{mutation["file"]}, expected once. Update this script.')
    path.write_text(text.replace(mutation['old'], mutation['new']))
    return {mutation['option']: copy}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--work', type=Path, required=True, help='New directory for the copies and the builds')
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)

    results = {}
    baseline = build_and_test(work, 'baseline', {})
    results['baseline'] = {'failed': baseline, 'ok': baseline == []}
    for name, mutation in MUTATIONS.items():
        failed = build_and_test(work, name, mutate(work, name, mutation))
        caught = failed is not None and all(test in failed for test in mutation['fails'])
        results[name] = {'failed': failed, 'must_fail': mutation['fails'], 'ok': caught}

    (work / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    print(json.dumps(results, indent=2))
    if not all(result['ok'] for result in results.values()):
        raise SystemExit('the mutation check failed, see results.json')


if __name__ == '__main__':
    main()
