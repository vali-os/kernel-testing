"""Test the library service: dlopen and dlsym in the C library, and the load and export lookup in processd."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LOADER = 'services/processd/pe/loader.c'
RESOLVER = 'services/processd/pe/resolver.c'
PROCESS = 'services/processd/process.c'
CLIENT = 'librt/libos/services/shared_objects.c'
DLFCN = 'librt/libc/dl/dlfcn.c'

# The two test programs: the sources of each, and the line it prints when it passed.
CASES = {
    'server': (['testing/process_library_server_test.c', LOADER, RESOLVER,
                'services/processd/pe/imports.c', 'services/processd/pe/module.c',
                'services/processd/startup.c', 'librt/libds/hashtable.c', 'librt/libds/list.c'],
               'Library server: loads, exports that are present, missing or forwarded, '
               'unknown images and processes passed'),
    'client': (['testing/process_library_client_test.c', 'librt/libds/hashtable.c'],
               'Library client: failed and repeated loads, default and global handles, '
               'missing exports and unknown handles passed'),
}

# Each mutation must make its test program fail. name: (case, source, text, replacement)
MUTATIONS = {
    # The old behaviour: the error code of a failed lookup went out as the address.
    'a missing export is answered with its error code as address': (
        'server', LOADER,
        '    if (function == NULL) {\n        return OS_ENOENT;\n    }\n\n    // A forwarded',
        '    if (function == NULL) {\n        *functionAddressOut = OS_ENOENT;\n        return OS_EOK;\n    }\n\n'
        '    // A forwarded'),
    'an unknown image is answered with its error code as address': (
        'server', LOADER,
        '    if (imageEntry == NULL) {\n        return OS_EINVALPARAMS;\n    }\n\n    function = hashtable_get(',
        '    if (imageEntry == NULL) {\n        *functionAddressOut = OS_EINVALPARAMS;\n        return OS_EOK;\n    }\n\n'
        '    function = hashtable_get('),
    'a failed lookup keeps the old address': (
        'server', LOADER,
        '    *functionAddressOut = 0;\n    if (loadContext == NULL', '    if (loadContext == NULL'),
    'a forwarded export is answered with the image base': (
        'server', LOADER, '    if (function->ForwardName != NULL) {', '    if (false) {'),
    'an unknown process keeps the old address': (
        'server', PROCESS,
        '    *functionAddressOut = 0;\n\n    process = PmGetProcessByHandle(processHandle);',
        '    process = PmGetProcessByHandle(processHandle);'),
    'the global handle is used as an image name': (
        'server', PROCESS, '    if (libraryHandle != HANDLE_GLOBAL) {', '    if (true) {'),
    'the lookup returns with the process locked': (
        'server', PROCESS,
        '    usched_mtx_unlock(&process->mutex);\n    if (oserr != OS_EOK) {\n        // Programs look up',
        '    if (oserr != OS_EOK) {\n        // Programs look up'),
    # The old behaviour: OS_EOK and a path that was never set.
    'a file name in no load path resolves': (
        'server', RESOLVER, '    if (!found) {', '    if (false && !found) {'),
    # The old behaviour: the key and entry point of the program image.
    'a loaded library is answered with the key of the program': (
        'server', LOADER,
        '    libraryEntry = hashtable_get(\n            &loadContext->ModuleMap,\n'
        '            &(struct ModuleMapEntry) {\n                    .Name = baseName\n',
        '    libraryEntry = hashtable_get(\n            &loadContext->ModuleMap,\n'
        '            &(struct ModuleMapEntry) {\n                    .Name = loadContext->RootModule\n'),
    'a failed load keeps the old handle and entry point': (
        'server', PROCESS, '    *handleOut     = HANDLE_INVALID;\n    *entryPointOut = 0;\n', ''),
    'a failed dlopen returns the handle of the reply': (
        'client', CLIENT,
        '    if (oserr == OS_EOK) {\n        *handleOut       = (Handle_t)handle;\n'
        '        *entryAddressOut = entryAddress;\n    }\n    return oserr;',
        '    *handleOut       = (Handle_t)handle;\n    *entryAddressOut = entryAddress;\n    return OS_EOK;'),
    'a reply without a handle counts as a loaded library': (
        'client', CLIENT, '    if (oserr == OS_EOK && (Handle_t)handle == HANDLE_INVALID) {', '    if (false) {'),
    'a failed dlopen keeps the library table locked': (
        'client', CLIENT,
        '    if (oserr != OS_EOK) {\n        MutexUnlock(&g_librariesLock);\n', '    if (oserr != OS_EOK) {\n'),
    'a failed dlopen keeps the memory of its table entry': (
        'client', CLIENT,
        '        free((void*)element.path);\n        free(element.references);\n        OsErrToErrNo(oserr);',
        '        OsErrToErrNo(oserr);'),
    'the library table stays locked when the first allocation fails': (
        'client', CLIENT,
        '    if (!element.references) {\n        MutexUnlock(&g_librariesLock);\n',
        '    if (!element.references) {\n'),
    'the library table stays locked when the second allocation fails': (
        'client', CLIENT,
        '        free(element.references);\n        MutexUnlock(&g_librariesLock);\n',
        '        free(element.references);\n'),
    'an empty path is sent to processd': (
        'client', CLIENT,
        "    if (SharedObject == NULL || SharedObject[0] == '\\0') {", '    if (SharedObject == NULL) {'),
    'an unloaded library stays in the library table': (
        'client', CLIENT, '        if (requestStatus != OS_EOK || status == OS_EOK) {\n            path ',
        '        if (false) {\n            path '),
    'dlsym passes RTLD_DEFAULT on as an invalid handle': (
        'client', DLFCN, '    if (handle == RTLD_DEFAULT) {', '    if (false) {'),
    'the global handle needs a loaded library': (
        'client', CLIENT, '    if (handle != HANDLE_GLOBAL && !g_initialized) {', '    if (!g_initialized) {'),
    'the address of a failed lookup is returned': (
        'client', CLIENT,
        '    if (oserr == OS_EOK) {\n        *addressOut = address;\n    }\n    return oserr;',
        '    *addressOut = address;\n    return OS_EOK;'),
}

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()


def run(binary, environment, passed_line):
    """Returns whether the test passed, and the completed process."""
    try:
        result = subprocess.run([str(binary)], capture_output=True, text=True,
                                env=environment, timeout=30)
    except subprocess.TimeoutExpired:
        return False, subprocess.CompletedProcess([str(binary)], -1, '', 'timed out')
    return result.returncode == 0 and passed_line in result.stdout, result


def reason(result):
    """Returns the first failed assertion or sanitizer report of a failed run."""
    for line in (result.stdout + result.stderr).splitlines():
        if 'Assertion' in line or 'Sanitizer' in line or 'runtime error' in line:
            return line.strip()
    return 'exit code %d' % result.returncode


with tempfile.TemporaryDirectory(prefix='vali-process-library-') as directory:
    output = Path(directory)
    subprocess.run(['python3', str(ROOT / 'librt/libgracht/generator/parser.py'),
                    '--service', str(ROOT / 'protocols/process.gr'), '--out', directory,
                    '--lang-c', '--client', '--server'], check=True)
    # The same stand-ins for libc's internal headers as process_startup_test.
    (output / 'internal').mkdir()
    (output / 'internal/_io.h').write_text('''
#pragma once
#include <stdio.h>
#include <unistd.h>
#include <os/types/process.h>
struct InheritanceOptions { unsigned int Flags; int StdOutHandle; int StdInHandle; int StdErrHandle; };
typedef struct StdioDescriptor stdio_handle_t;
#define __IO_PRIORITY 0x8000
stdio_handle_t* stdio_handle_acquire(int);
void stdio_handle_release(stdio_handle_t*);
void stdio_handle_set_flags(stdio_handle_t*, unsigned int);
struct inheritance_export { uuid_t* controls; uint32_t count; uint32_t length; };
struct sys_process_inheritance_input;
oserr_t CRTWriteInheritanceBlock(const struct InheritanceOptions*, void*, uint32_t, struct inheritance_export*);
void CRTReleaseInheritanceBlock(struct inheritance_export*);
oserr_t CRTReadInheritanceBlock(const void*, uint32_t);
''')
    (output / 'internal/_syscalls.h').write_text('''
#include <os/types/thread.h>
#include <os/types/grants.h>
oserr_t Syscall_HandleImport(const GrantToken_t*, uuid_t, uuid_t*);
oserr_t Syscall_ThreadCreate(uintptr_t, void*, OSThreadParameters_t*, uuid_t*);
oserr_t Syscall_ThreadDetach(uuid_t);
oserr_t Syscall_ThreadSignal(uuid_t, int);
oserr_t Syscall_GetMemorySpaceForThread(uuid_t, uuid_t*);
''')
    (output / 'internal/_utils.h').write_text(
        (ROOT / 'librt/libc/include/internal/_utils.h').read_text())
    # The client test needs Vali's dlfcn.h for its RTLD_DEFAULT. A copy in a
    # directory of its own hides the host's header from that test only.
    (output / 'libc').mkdir()
    (output / 'libc/dlfcn.h').write_text((ROOT / 'librt/libc/include/dlfcn.h').read_text())
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-D_POSIX_C_SOURCE=200809L',
             '-DVALI', '-DMOLLENOS', '-DSERVICEAPI=static inline', '-DSERVICEABI=',
             '-D_In_Opt_=', '-D_Out_Opt_=', '-DTIME_MONOTONIC=TIME_UTC',
             '-fms-extensions', '-fasm-blocks', '-Wall', '-Wextra', '-Werror',
             '-Wno-unused-function', '-Wno-unused-parameter', '-Wno-sign-compare',
             '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
             '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g',
             '-I' + directory]
    # services/processd/pe holds private.h, which a copy of loader.c includes
    # by its bare name. services/processd is the same for a copy of process.c.
    flags += ['-I' + str(ROOT / path) for path in
              ('testing/include', 'services/processd/include', 'services/processd/pe',
               'services/processd', 'librt/libos/include', 'librt/libddk/system/include',
               'librt/libds/include', 'librt/libgracht/include')]
    case_flags = {'server': [], 'client': ['-I' + str(output / 'libc')]}
    environment = dict(os.environ)
    environment['ASAN_OPTIONS'] = environment.get('ASAN_OPTIONS', '') + ':detect_leaks=0'

    for name, (sources, passed_line) in CASES.items():
        binary = output / name
        subprocess.run(flags + case_flags[name] + [str(ROOT / source) for source in sources] +
                       ['-o', str(binary)], check=True)
        passed, result = run(binary, environment, passed_line)
        if not passed:
            print(result.stdout + result.stderr)
            raise RuntimeError('process library %s test failed: %s' % (name, reason(result)))
        print(result.stdout.strip())

    if args.mutation_check:
        for name, (case, path, before, after) in MUTATIONS.items():
            sources, passed_line = CASES[case]
            text = (ROOT / path).read_text()
            assert text.count(before) == 1, name
            mutant = output / ('mutant-' + Path(path).name)
            mutant.write_text(text.replace(before, after))
            mutated = flags + case_flags[case]
            if path in (LOADER, RESOLVER):
                # These are sources of their own in the server test.
                mutated += [str(mutant) if source == path else str(ROOT / source)
                            for source in sources]
            else:
                # The other sources are included by the test through a macro.
                macro = {PROCESS: 'PROCESSD_SOURCE', CLIENT: 'LIBRARY_CLIENT_SOURCE',
                         DLFCN: 'DLFCN_SOURCE'}[path]
                mutated += ['-D%s="%s"' % (macro, mutant)]
                mutated += [str(ROOT / source) for source in sources]
            binary = output / 'mutant'
            subprocess.run(mutated + ['-o', str(binary)], check=True)
            passed, result = run(binary, environment, passed_line)
            if passed:
                raise RuntimeError('Undetected mutation: ' + name)
            print('Rejected mutation: %s (%s)' % (name, reason(result)))
