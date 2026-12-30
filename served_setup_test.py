"""Run served's setup job with /data failing at each step, on a POSIX host
with ASan/UBSan. testing/served_state_test.c then fails the reads of the state file
(state.c) and of the bundled applications (install.c)."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SETUP = 'services/served/server/setup.c'
STATE = 'services/served/server/state.c'
INSTALL = 'services/served/server/install.c'

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-served-setup-') as directory:
    output = Path(directory)
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-D_POSIX_C_SOURCE=200809L',
             '-DVALI', '-DTESTING', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
             '-fms-extensions', '-Wall', '-Wextra', '-Werror',
             '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-unknown-warning-option',
             '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    flags += ['-I' + str(ROOT / path) for path in
              ('testing/include', 'services/served/include', 'librt/libos/include',
               'librt/libddk/system/include', 'librt/libds/include', 'librt/libgracht/include')]
    binary = str(output / 'test')

    # setup.c is built with exit renamed to __TestExit, after stdlib.h has
    # declared the real one, so a call to exit is counted by the test instead
    # of ending the test process.
    hook = output / 'exit_hook.h'
    hook.write_text('#include <stdlib.h>\nvoid __TestExit(int);\n#define exit __TestExit\n')

    def build(setup=None):
        setupObject = str(output / 'setup.o')
        subprocess.run(flags + ['-include', str(hook), '-c', setup or str(ROOT / SETUP),
                                '-o', setupObject], check=True)
        subprocess.run(flags + [str(ROOT / 'testing/served_setup_test.c'), setupObject,
                                '-o', binary], check=True)

    # Vali's io.h holds the directory calls. The rest of its libc headers would
    # replace the host's, so the test gets the few declarations it needs.
    (output / 'libc').mkdir()
    (output / 'libc/io.h').write_text(
        '#pragma once\nstruct DIR;\nstruct dirent { char d_name[256]; };\n'
        'struct DIR* opendir(const char*);\nstruct dirent* readdir(struct DIR*);\n'
        'int closedir(struct DIR*);\nint unlink(const char*);\n')
    stateBinary = str(output / 'state-test')

    def build_state(state=None, install=None):
        subprocess.run(flags + ['-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                                '-I' + str(output / 'libc'),
                                '-I' + str(ROOT / 'services/served/libs/cjson/include'),
                                '-I' + str(ROOT / 'services/served/libs/chef/include'),
                                '-DSTATE_SOURCE="%s"' % (state or ROOT / STATE),
                                '-DINSTALL_SOURCE="%s"' % (install or ROOT / INSTALL),
                                str(ROOT / 'testing/served_state_test.c'),
                                str(ROOT / 'services/served/libs/cjson/cjson.c'),
                                str(ROOT / 'librt/libds/list.c'), '-lm', '-o', stateBinary], check=True)

    build()
    subprocess.run([binary], check=True, timeout=60)
    build_state()
    subprocess.run([stateBinary], check=True, timeout=60)
    if args.mutation_check:
        text = (ROOT / SETUP).read_text()
        for before, after, reason in (
            ('              oserr);\n        return;\n    }\n\n    // The first thing',
             '              oserr);\n        exit(-1);\n    }\n\n    // The first thing',
             'served exits when it cannot create its paths'),
            ('    oserr = StateLoad();\n    if (oserr != OS_EOK) {',
             '    oserr = StateLoad();\n    if (false) {',
             'setup goes on with a state that failed to load'),
            ('    oserr_t oserr = ServerEnsurePaths();\n    if (oserr != OS_EOK) {',
             '    oserr_t oserr = ServerEnsurePaths();\n    if (false) {',
             'setup goes on without its paths'),
            ('        if (oserr == OS_EOK) {\n            State()->FirstBoot = false;',
             '        if (true) {\n            State()->FirstBoot = false;',
             'the first boot ends with applications left to install'),
        ):
            assert text.count(before) == 1, before
            mutant = output / 'setup.c'
            mutant.write_text(text.replace(before, after))
            build(str(mutant))
            if subprocess.run([binary], capture_output=True, timeout=60).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)

        for path, before, after, reason in (
            # The first three are the old behaviour.
            (STATE, '    if (oserr == OS_ENOENT) {', '    if (oserr != OS_EOK) {',
             'every failed read of the state is a first boot'),
            (STATE, '        if (errno == ENOENT) {', '        if (true) {',
             'every failed open of the state is a first boot'),
            (INSTALL, '    if (readError != ENOENT) {', '    if (false) {',
             'a failed read of the directory is its end'),
            (STATE, '    rewind(stateFile);\n', '', 'the state is read from the end of the file'),
            (STATE, '    if (size < 0) {', '    if (false) {', 'a state without a size is read'),
            (STATE, '        free(data);\n', '', 'the buffer of a failed read is lost'),
        ):
            text = (ROOT / path).read_text()
            assert text.count(before) == 1, before
            mutant = output / ('mutant_' + Path(path).name)
            mutant.write_text(text.replace(before, after))
            build_state(**{'state' if path == STATE else 'install': str(mutant)})
            if subprocess.run([stateBinary], capture_output=True, timeout=60).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
