"""Host test of the Vali logger in Mesa's src/util/log.c (librt/mesa).

On Vali, Mesa's log lines (mesa_loge and the others, and EGL's _eglLog,
which calls mesa_log) go to the Vali system log through OSSysLogWrite. The
system log keeps at most 255 bytes of a message, so log.c splits a longer
Mesa message into numbered parts and cuts it after 8 parts.

mesa_vali_log_test.c includes log.c and is compiled for the Linux host as
if for Vali: __VALI__ is defined and the Linux and Unix macros are not, so
log.c takes its Vali code paths. The test checks the levels, the default
logger, a message that just fits, the split, the cut with its note, line
breaks, a long tag and UTF-8 characters at the end of a part. A stand-in
for OSSysLogWrite fails the test on any message longer than 255 bytes.

--mutation-check also runs the test against copies of log.c that each
break one rule, and expects every copy to fail.

Example:

    python3 testing/mesa_vali_log_test.py --mutation-check
"""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LOG_SOURCE = ROOT / 'librt/mesa/src/util/log.c'
TEST_SOURCE = Path(__file__).resolve().parent / 'mesa_vali_log_test.c'

# Compiled as if for Vali. The host's threads.h stands in for Vali's, and
# Mesa's own struct timespec is not needed next to the host's.
FLAGS = ['-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
         '-U__linux__', '-U__linux', '-Ulinux', '-U__gnu_linux__', '-U__unix__', '-U__unix', '-Uunix',
         '-D__VALI__', '-DHAVE_THRD_CREATE', '-DHAVE_STRUCT_TIMESPEC', '-DUTIL_ARCH_LITTLE_ENDIAN=1',
         '-DUTIL_ARCH_BIG_ENDIAN=0', '-D_GNU_SOURCE', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
         '-I' + str(ROOT / 'librt/mesa/include'), '-I' + str(ROOT / 'librt/mesa/src'),
         '-idirafter', str(ROOT / 'librt/libos/include'), '-idirafter', str(ROOT / 'librt/libc/include')]

# Each mutation breaks one rule of the Vali logger: (name, text in log.c,
# replacement).
MUTATIONS = (
    ('no room for the tag', 'size_t single_width = OSKERNELLOG_MESSAGE_MAX - tag_length - 2;',
     'size_t single_width = OSKERNELLOG_MESSAGE_MAX;'),
    ('no room for the part number', 'OSKERNELLOG_MESSAGE_MAX - tag_length -\n                       VALI_LOG_PART_PREFIX_BYTES;',
     'OSKERNELLOG_MESSAGE_MAX - tag_length;'),
    ('no cut', '#define VALI_LOG_MAX_PARTS 8', '#define VALI_LOG_MAX_PARTS 80'),
    ('UTF-8 characters split', '((unsigned char)msg[start + length] & 0xC0) == 0x80',
     '((unsigned char)msg[start + length] & 0xC0) == 0x00'),
    ('line breaks kept', 'length = strcspn(msg + start, "\\n");', 'length = strlen(msg + start);'),
    ('file is the default logger', '      mesa_log_control |= MESA_LOG_CONTROL_SYSLOG;\n#else',
     '      mesa_log_control |= MESA_LOG_CONTROL_FILE;\n#else'),
    ('tag not cut', 'strnlen(tag, VALI_LOG_TAG_MAX_BYTES)', 'strlen(tag)'),
)


def build_and_run(log_source, work, name):
    """Compile the test against one log.c and run it. Returns (passed, output)."""
    program = work / f'mesa_vali_log_test-{name}'
    compiled = subprocess.run(['cc'] + FLAGS + [f'-DLOG_SOURCE="{log_source}"', str(TEST_SOURCE), '-o',
                                                str(program)],
                              capture_output=True, text=True, timeout=300)
    if compiled.returncode != 0:
        return False, compiled.stderr
    result = subprocess.run([str(program)], capture_output=True, text=True, timeout=60)
    return result.returncode == 0, result.stdout + result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true', help='Also run against broken copies of log.c')
    parser.add_argument('--work', type=Path, help='Directory for the temporary build directory')
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix='mesa-vali-log-', dir=args.work) as directory:
        work = Path(directory)
        passed, output = build_and_run(LOG_SOURCE, work, 'log')
        print(output, end='')
        if not passed:
            raise SystemExit('mesa_vali_log_test: FAIL')

        if args.mutation_check:
            text = LOG_SOURCE.read_text()
            for index, (name, old, new) in enumerate(MUTATIONS):
                if text.count(old) != 1:
                    raise SystemExit(f'mutation "{name}": the text to replace is not in log.c exactly once')
                copy = work / f'log-mutation{index}.c'
                copy.write_text(text.replace(old, new))
                passed, output = build_and_run(copy, work, f'mutation{index}')
                if passed:
                    raise SystemExit(f'mutation "{name}": the test passed against the broken copy')
                print(f'mutation "{name}": caught')
    print('mesa_vali_log_test.py: PASS')


if __name__ == '__main__':
    sys.exit(main())
