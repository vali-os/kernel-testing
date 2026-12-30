#!/usr/bin/env bash
# Host test of the startup step that registers the boot framebuffer
# (services/deviced/bus/legacy/framebuffer.c). With --mutation-check, each listed
# mutation must fail a check of the test. A mutation that hangs the test or stops it in
# another way stops this script.
set -euo pipefail

mutation_check=0
if [[ ${1:-} == --mutation-check && $# == 1 ]]; then
    mutation_check=1
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--mutation-check]" >&2
    exit 2
fi

root=$(cd "$(dirname "$0")/../.." && pwd)
temporary=$(mktemp -d -t vali-boot-framebuffer-XXXXXX)
trap 'rm -rf "$temporary"' EXIT

flags=(-std=c11 -fms-extensions '-DSERVICEAPI=static inline' -DSERVICEABI= -D__time64_t=int64_t -DNDEBUG
       -DVALI -Wno-macro-redefined -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare
       -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined
       -fno-sanitize-recover=all -g)
for include in librt/libfdt/include librt/libc/include librt/libos/include librt/libddk/system/include librt/libds/include \
               librt/libgracht/include services/deviced services/deviced/include; do
    flags+=(-I "$root/$include")
done

clang "${flags[@]}" "$root/testing/firmware/boot_framebuffer_test.c" -o "$temporary/test"
"$temporary/test"

if [[ $mutation_check == 0 ]]; then
    exit 0
fi

python3 - "$root" "$temporary" "${flags[@]}" <<'PYTHON'
from pathlib import Path
import subprocess
import sys

root, output, flags = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3:]
source = (root / 'services/deviced/bus/legacy/framebuffer.c').read_text()
test = (root / 'testing/firmware/boot_framebuffer_test.c').read_text()
include = '"../../services/deviced/bus/legacy/framebuffer.c"'
assert test.count(include) == 1

# Each mutation: its name, the text to replace (found exactly once), the new text, and
# what stops the test: a failed CHECK, or the leak check.
mutations = [
    ('text-mode-gets-a-device', 'if (video.Type != OSBOOTVIDEO_FRAMEBUFFER) {',
     'if (video.Type == OSBOOTVIDEO_NONE) {', 'line '),
    ('no-framebuffer-gets-a-device', 'if (video.Type != OSBOOTVIDEO_FRAMEBUFFER) {',
     'if (video.Type == OSBOOTVIDEO_TTY) {', 'line '),
    ('bus-display-check-ignored', 'if (DmDeviceHasBusDisplayDriver()) {',
     'if (0) {', 'line '),
    ('bus-display-check-always-skips', 'if (DmDeviceHasBusDisplayDriver()) {',
     'if (1) {', 'line '),
    ('framebuffer-gets-no-device', 'if (video.Type != OSBOOTVIDEO_FRAMEBUFFER) {', 'if (1) {', 'line '),
    ('another-vendor', '= PCI_FIXED_VENDORID;', '= PCI_FIXED_VENDORID + 1;', 'line '),
    ('product-of-the-ps2-controller', '= PCI_FRAMEBUFFER_DEVICEID;', '= PCI_PS2_DEVICEID;', 'line '),
    ('no-driver-started', 'DEVICE_REGISTER_FLAG_LOADDRIVER', '0', 'line '),
    ('failed-query-not-logged',
     '        ERROR("BootFramebufferEnumerate: failed to query the boot video mode: %u", oserr);\n', '', 'line '),
    ('failed-query-tried-again',
     '    g_framebufferStartup = __FramebufferStartupDone;\n\n    oserr = BootVideoQuery(&video);\n',
     '    oserr = BootVideoQuery(&video);\n    if (oserr == OS_EOK) {\n'
     '        g_framebufferStartup = __FramebufferStartupDone;\n    }\n', 'line '),
    ('registered-on-every-attempt', 'if (g_framebufferStartup == __FramebufferStartupDone) {', 'if (0) {', 'line '),
    ('failed-registration-not-logged', '        ERROR("__InstallFramebuffer: registration failed: %u", oserr);\n',
     '', 'line '),
    ('failed-registration-not-reported', '    oserr = __InstallFramebuffer();\n',
     '    oserr = __InstallFramebuffer();\n    oserr = OS_EOK;\n', 'line '),
    ('failed-registration-makes-startup-retry',
     '        WARNING("BootFramebufferEnumerate: the system starts',
     '        __DmStartupRetryResult(oserr, result);\n        WARNING("BootFramebufferEnumerate: the system starts',
     'line '),
    ('description-of-a-refused-device-leaks', '        free(device->Base.Identification.Description);\n', '',
     'LeakSanitizer'),
    ('refused-device-leaks', '        free(device);\n        return oserr;\n', '        return oserr;\n',
     'LeakSanitizer'),
]
for name, before, after, evidence in mutations:
    if source.count(before) != 1:
        raise SystemExit(f'{name}: the text is not there exactly once')
    changed = output / 'framebuffer.c'
    changed.write_text(source.replace(before, after))
    program = output / 'mutant.c'
    program.write_text(test.replace(include, f'"{changed}"'))
    subprocess.run(['clang', *flags, '-Wno-unused-variable', str(program), '-o', str(output / 'mutant')], check=True)
    # Only a hang runs into the limit, and it stops this script.
    result = subprocess.run([str(output / 'mutant')], capture_output=True, text=True, timeout=300)
    if result.returncode == 0:
        raise SystemExit('Undetected regression: ' + name)
    if evidence not in result.stdout + result.stderr:
        raise SystemExit(f'{name}: the test stopped for another reason:\n{result.stdout}{result.stderr}')
    print('Rejected mutation: ' + name, flush=True)
print(f'All {len(mutations)} mutations rejected')
PYTHON
