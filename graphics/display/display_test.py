"""Check display-common (modules/graphics/display-common) on a Linux host.

The harness in this directory builds display-common, the real Gracht runtime
and the generated code of the display contract, with a test backend that
stands in for the hardware. The tests call the service through the generated
client code over sockets. The build uses AddressSanitizer and
UndefinedBehaviorSanitizer, and any report stops the test. The function type
check of UBSan is left out, because the Gracht runtime calls its link
functions through a pointer of another type.

When the Vali compiler exists (VALI_CLANG, default /usr/local/valicc/bin/clang),
the sources of display-common are also compiled for i386, AMD64 and AArch64.

--mutation-check puts each fault below into a copy of the sources of
display-common, builds the harness against the copy and runs the tests. Each
fault must make every test named for it fail. The tree is only read.

Run it in a memory limited scope, as the build runs several compilers:

    systemd-run --user --scope -q -p MemoryMax=8G -p MemorySwapMax=0 \\
        python3 testing/graphics/display/display_test.py --mutation-check

--work keeps the build directories in the given directory, which must not
exist. Without it they go into a temporary directory under TMPDIR.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HARNESS = Path(__file__).resolve().parent
ROOT = HARNESS.parents[2]
LIBRARY = ROOT / 'modules/graphics/display-common'

SANITIZERS = ('-fsanitize=address,undefined -fno-sanitize=function '
              '-fno-sanitize-recover=all -fno-omit-frame-pointer')

TESTS = ('display-sessions', 'display-images', 'display-states', 'display-lifetime')

# Each fault: the file of display-common, the text to replace (found exactly
# once), the new text, and the tests that must fail.
MUTATIONS = {
    'second-control-session': {
        'file': 'session.c',
        'old': '} else if (__HoldsControl(session)) {',
        'new': '} else if (false && __HoldsControl(session)) {',
        'fails': ['display-sessions', 'display-lifetime'],
    },
    'control-check-ignored': {
        'file': 'session.c',
        'old': 'status = service->Control.Check(service->Control.Context, caller);',
        'new': 'status = OS_EOK;',
        'fails': ['display-sessions'],
    },
    'capability-check-allows-all': {
        'file': 'protocol.c',
        'old': 'if ((caller->Capabilities & CAPABILITY_DISPLAY_CONTROL) != CAPABILITY_DISPLAY_CONTROL) {',
        'new': 'if (false) {',
        'fails': ['display-sessions'],
    },
    'capability-check-any-bit': {
        'file': 'protocol.c',
        'old': 'if ((caller->Capabilities & CAPABILITY_DISPLAY_CONTROL) != CAPABILITY_DISPLAY_CONTROL) {',
        'new': 'if (caller->Capabilities == 0) {',
        'fails': ['display-sessions'],
    },
    'capability-check-other-bit': {
        'file': 'protocol.c',
        'old': 'if ((caller->Capabilities & CAPABILITY_DISPLAY_CONTROL) != CAPABILITY_DISPLAY_CONTROL) {',
        'new': 'if ((caller->Capabilities & CAPABILITY_BOOT_VIDEO) != CAPABILITY_BOOT_VIDEO) {',
        'fails': ['display-sessions'],
    },
    'capability-refusal-status': {
        'file': 'protocol.c',
        'old': ('                (unsigned long long)caller->Principal);\n'
                '        return OS_EPERMISSIONS;'),
        'new': ('                (unsigned long long)caller->Principal);\n'
                '        return OS_EBUSY;'),
        'fails': ['display-sessions'],
    },
    'caller-not-checked': {
        'file': 'session.c',
        'old': '    if (!__SameCaller(&session->Caller, caller)) {\n        return OS_EPERMISSIONS;\n    }\n',
        'new': '',
        'fails': ['display-sessions'],
    },
    'generation-not-checked': {
        'file': 'session.c',
        'old': 'if (session->Generation != reference->Generation) {',
        'new': 'if (false) {',
        'fails': ['display-sessions'],
    },
    'read-only-may-change': {
        'file': 'session.c',
        'old': '    if (session->Access != DisplaySessionControl) {\n        return OS_EPERMISSIONS;\n    }\n',
        'new': '',
        'fails': ['display-sessions'],
    },
    'stride-alignment-ignored': {
        'file': 'image.c',
        'old': 'if (description->Stride % service->Info.StrideAlignment != 0) {',
        'new': 'if (false) {',
        'fails': ['display-images'],
    },
    'format-list-ignored': {
        'file': 'image.c',
        'old': 'if (!(service->Info.Formats & DISPLAY_FORMAT_BIT(description->Format))) {',
        'new': 'if (false) {',
        'fails': ['display-images'],
    },
    'tiled-layout-accepted': {
        'file': 'image.c',
        'old': 'if (description->Layout != DisplayLayoutLinear) {',
        'new': 'if (false) {',
        'fails': ['display-images'],
    },
    'size-limit-ignored': {
        'file': 'image.c',
        'old': 'pixelBytes > service->Info.MaxImageBytes - description->Offset) {',
        'new': 'false) {',
        'fails': ['display-images'],
    },
    'changed-repeat-accepted': {
        'file': 'image.c',
        'old': 'if (!__SameDescription(&image->Description, description)) {',
        'new': 'if (false && !__SameDescription(&image->Description, description)) {',
        'fails': ['display-images'],
    },
    'free-while-on-screen': {
        'file': 'image.c',
        'old': '    image->State = DisplayImageReleased;\n    if (image->ScanoutUses != 0) {\n        return;\n    }\n',
        'new': '    image->State = DisplayImageReleased;\n',
        'fails': ['display-lifetime'],
    },
    'failed-free-forgotten': {
        'file': 'image.c',
        'old': '              (uint32_t)(session - service->Sessions) + 1, status);\n        return status;\n    }\n',
        'new': '              (uint32_t)(session - service->Sessions) + 1, status);\n    }\n',
        'fails': ['display-images', 'display-lifetime'],
    },
    'released-at-presentation': {
        'file': 'state.c',
        'old': '    for (i = 0; i < taken; i++) {\n        list = &output->Lists[i];',
        'new': '    for (i = 0; i <= taken; i++) {\n        list = &output->Lists[i];',
        'fails': ['display-states'],
    },
    'presented-before-taken': {
        'file': 'state.c',
        'old': '    __AddList(slot, &list);\n    session->LastPresent.RequestId = requestId;',
        'new': ('    __AddList(slot, &list);\n'
                '    (void)DisplayServiceListTaken(service, output, list.Sequence, 0);\n'
                '    session->LastPresent.RequestId = requestId;'),
        'fails': ['display-states'],
    },
    'presented-not-sent': {
        'file': 'state.c',
        'old': 'service->Events.Presented(list->Session->Caller.Endpoint, output, &reference, sequence, time);',
        'new': '(void)time;',
        'fails': ['display-states'],
    },
    'check-reaches-hardware': {
        'file': 'state.c',
        'old': '    return __CheckState(service, caller, session, output, state, &list);\n',
        'new': '    (void)list;\n    return DisplayStateApply(service, caller, session, output, state);\n',
        'fails': ['display-states'],
    },
    'second-list-accepted': {
        'file': 'state.c',
        'old': '    if (__HasPendingList(&service->Outputs[output])) {\n        return OS_EBUSY;\n    }\n',
        'new': '',
        'fails': ['display-states', 'display-lifetime'],
    },
    'failed-apply-recorded': {
        'file': 'state.c',
        'old': '        return status;\n    }\n    __AddList(slot, list);\n',
        'new': '        __AddList(slot, list);\n        return status;\n    }\n    __AddList(slot, list);\n',
        'fails': ['display-states', 'display-lifetime'],
    },
    'changed-present-repeat-accepted': {
        'file': 'state.c',
        'old': ('    if (output != last->Output || image->Slot != last->Image.Slot ||\n'
                '        image->Generation != last->Image.Generation || image->Type != last->Image.Type) {'),
        'new': '    if (output != last->Output && image->Slot != last->Image.Slot) {',
        'fails': ['display-states'],
    },
    'presented-for-released-image': {
        'file': 'state.c',
        'old': 'if (list->Image != NULL && list->Image->State == DisplayImageHeld &&',
        'new': 'if (list->Image != NULL &&',
        'fails': ['display-lifetime'],
    },
    'size-check-needs-both': {
        'file': 'image.c',
        'old': 'if (image->Description.Width != mode->Width || image->Description.Height != mode->Height) {',
        'new': 'if (image->Description.Width != mode->Width && image->Description.Height != mode->Height) {',
        'fails': ['display-states'],
    },
    'size-check-width-only': {
        'file': 'image.c',
        'old': 'if (image->Description.Width != mode->Width || image->Description.Height != mode->Height) {',
        'new': 'if (image->Description.Width != mode->Width) {',
        'fails': ['display-states'],
    },
    'size-check-height-only': {
        'file': 'image.c',
        'old': 'if (image->Description.Width != mode->Width || image->Description.Height != mode->Height) {',
        'new': 'if (image->Description.Height != mode->Height) {',
        'fails': ['display-states'],
    },
    'outputs-stay-on-at-end': {
        'file': 'session.c',
        'old': 'status = DisplayTurnOffSessionOutputs(service, session);',
        'new': 'status = OS_EOK;',
        'fails': ['display-lifetime'],
    },
    'slot-reused-while-draining': {
        'file': 'session.c',
        'old': '    if (session->ImageCount != 0) {\n        session->State = DisplaySessionStateDraining;',
        'new': '    if (false) {\n        session->State = DisplaySessionStateDraining;',
        'fails': ['display-lifetime'],
    },
}


def run(command, log, cwd=None):
    """Runs a command with its output in log. Returns True on success."""
    with open(log, 'a') as output:
        output.write('$ ' + ' '.join(str(part) for part in command) + '\n')
        output.flush()
        result = subprocess.run([str(part) for part in command], cwd=cwd, stdout=output,
                                stderr=subprocess.STDOUT, timeout=900)
    return result.returncode == 0


def configure(build, library, log):
    command = ['cmake', '-S', HARNESS, '-B', build, '-DCMAKE_BUILD_TYPE=Debug',
               '-DCMAKE_C_COMPILER=' + os.environ.get('CC', 'clang'),
               '-DCMAKE_C_FLAGS=' + SANITIZERS, '-DDISPLAY_COMMON_DIR=' + str(library)]
    if not run(command, log):
        raise RuntimeError('configuring the harness failed, see ' + str(log))


def build_and_test(build, log):
    """Builds the harness and runs every test.
    Returns None when the build failed, otherwise the names of the failed tests."""
    if not run(['cmake', '--build', build, '-j4'], log):
        return None
    failed = []
    for test in TESTS:
        if not run(['ctest', '--test-dir', build, '-R', '^' + test + '$', '--output-on-failure'], log):
            failed.append(test)
    return failed


def generate_contracts(output):
    """Generates the display and process contracts for the cross-compilation."""
    generated = output / 'generated'
    generated.mkdir(exist_ok=True)
    for contract in (ROOT / 'protocols/contracts/display.gr', ROOT / 'protocols/process.gr'):
        subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                        '--service', str(contract), '--out', str(generated),
                        '--lang-c', '--client', '--server'], check=True, capture_output=True)
    return generated


def cross_compile(output):
    compiler = os.environ.get('VALI_CLANG', '/usr/local/valicc/bin/clang')
    if not Path(compiler).exists():
        print('Vali compiler not found, cross-compilation skipped:', compiler, flush=True)
        return
    generated = generate_contracts(output)
    includes = ['-isystem', str(generated), '-I', str(LIBRARY / 'include'), '-I', str(LIBRARY)]
    for include in ('librt/libc/include', 'librt/libos/include', 'librt/libgracht/include'):
        includes += ['-I', str(ROOT / include)]
    sources = sorted(LIBRARY.glob('*.c'))
    for arch in ('i386', 'amd64', 'aarch64'):
        flags = [compiler, '--target=' + arch + '-uml-vali', '-std=gnu11', '-fms-extensions',
                 '-ffreestanding', '-nostdlibinc', '-DMOLLENOS', '-O2', '-Wall', '-Wextra', '-Werror']
        if arch == 'aarch64':
            flags += ['-march=armv8-a', '-mno-outline-atomics']
        for source in sources:
            subprocess.run(flags + includes + ['-c', str(source), '-o', str(output / (source.stem + '.o'))],
                           check=True)
        print('display-common production compilation:', arch, 'passed', flush=True)


def mutation_check(work):
    mutant = work / 'mutant'
    build = work / 'mutant-build'
    log = work / 'mutations.log'
    shutil.copytree(LIBRARY, mutant)
    configure(build, mutant, log)
    for name, mutation in MUTATIONS.items():
        source = LIBRARY / mutation['file']
        text = source.read_text()
        assert text.count(mutation['old']) == 1, name
        # Every file is written again, so the build sees each one as changed
        # and no fault stays behind from the mutation before.
        for original in LIBRARY.iterdir():
            if original.is_file():
                shutil.copyfile(original, mutant / original.name)
        (mutant / mutation['file']).write_text(text.replace(mutation['old'], mutation['new']))
        failed = build_and_test(build, log)
        if failed is None:
            raise RuntimeError('the mutation ' + name + ' did not build, see ' + str(log))
        missed = [test for test in mutation['fails'] if test not in failed]
        if missed:
            raise RuntimeError('Undetected regression ' + name + ' in ' + ', '.join(missed))
        print('Rejected mutation:', name, '(failed: ' + ', '.join(failed) + ')', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--work', type=Path)
    args = parser.parse_args()

    if args.work is not None:
        args.work.mkdir(parents=True)
        work = args.work.resolve()
        cleanup = None
    else:
        cleanup = tempfile.TemporaryDirectory(prefix='vali-display-')
        work = Path(cleanup.name)
    try:
        cross_compile(work)
        log = work / 'tree.log'
        configure(work / 'tree-build', LIBRARY, log)
        failed = build_and_test(work / 'tree-build', log)
        if failed is None or failed:
            raise RuntimeError('display-common tests failed, see ' + str(log))
        print('display-common tests passed:', ', '.join(TESTS), flush=True)
        if args.mutation_check:
            mutation_check(work)
    finally:
        if cleanup is not None:
            cleanup.cleanup()


if __name__ == '__main__':
    main()
