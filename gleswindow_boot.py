"""Boot a Raspberry Pi 4 build on QEMU raspi4b with the GLES window test (testing/target/gleswindow).

It boots as testing/glesreadback_boot.py does, whose functions it uses, with
the program from testing/gleswindow_build.py.

QEMU's raspi4b machine has no V3D and no HDMI output, so no graphics and no
display device appears. The run passes when the program loads and starts, tries
eglInitialize for 10 seconds, writes its FAIL line as its last line and gives
back what it took, and no fatal line comes:

    gles-window: FAIL at round 1 initialize: eglInitialize failed after <n> ms and <n> tries, EGL error 0x3001 (EGL_NOT_INITIALIZED)

results.json in --output holds every line of the program and of Mesa, and the
checks.

Example:

    python3 testing/gleswindow_boot.py --build build/v3d-rpi4 \\
        --program build/gleswindow-vali/gleswindow.run \\
        --output build/boot-tests/gleswindow/rpi4
"""
import re

import glesreadback_boot
import gleswindow_build
import sdtransfer_image
import v3dtest_boot

PROGRAM = sdtransfer_image.PROGRAMS['gleswindow']

# The program gives up after 10 seconds, or after 8 tries.
START_LIMIT_MS = 10000

STARTED = 'gles-window: started, 2 rounds in the window of output 0'
SUMMARY = re.compile(r'gles-window: (?:PASS|FAIL at [^\n]*)')
EXPECTED_SUMMARY = re.compile(r'gles-window: FAIL at round 1 initialize: eglInitialize failed after (\d+) ms and '
                              r'(\d+) tries, EGL error 0x3001 \(EGL_NOT_INITIALIZED\)$')
PROGRAM_LINE = re.compile(r'[^\n]*gles-window: [^\n]*')


def main():
    args = glesreadback_boot.parse_arguments(__doc__, gleswindow_build)
    out, seen, text, facts = glesreadback_boot.boot(args, PROGRAM, gleswindow_build, SUMMARY)

    program_lines = PROGRAM_LINE.findall(text)
    summaries = [match.group(0) for match in SUMMARY.finditer(text)]
    expected = EXPECTED_SUMMARY.search(summaries[-1]) if summaries else None
    evidence = {
        'program_lines': program_lines,
        'mesa_lines': glesreadback_boot.MESA_LINE.findall(text),
        'v3d_module_lines': v3dtest_boot.V3D_MODULE_LINE.findall(text),
        'cores_online': v3dtest_boot.CORE_ONLINE.findall(text),
        'summaries': summaries,
        'initialize_ms': int(expected.group(1)) if expected else None,
        'tries': int(expected.group(2)) if expected else None,
    }
    checks = {
        'no_failures': not seen['failures'],
        'cores_online': len(evidence['cores_online']) >= v3dtest_boot.SECONDARY_CORES,
        'program_started': any(line.endswith(STARTED) for line in program_lines),
        'summary_is_initialize': len(summaries) == 1 and expected is not None,
        'tried_until_the_limit': expected is not None and int(expected.group(1)) >= START_LIMIT_MS,
        'released': any('round 1: release: done' in line for line in program_lines),
        'summary_is_last_line': bool(program_lines) and bool(summaries) and program_lines[-1].endswith(summaries[-1]),
    }
    glesreadback_boot.finish('gleswindow', out, seen, facts, evidence, checks)


if __name__ == '__main__':
    main()
