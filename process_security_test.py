"""Build and exercise processd's actual capability authorization policy."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="vali-process-security-") as directory:
    binary = Path(directory) / "test"
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/process.gr"), "--out", directory,
                    "--lang-c", "--client", "--server"], check=True)
    (Path(directory) / "internal").mkdir()
    (Path(directory) / "internal/_io.h").write_text("""
#include <stdio.h>
#include <os/osdefs.h>
""")
    (Path(directory) / "internal/_syscalls.h").write_text("""
#include <os/types/thread.h>
#include <os/types/grants.h>
oserr_t Syscall_HandleImport(const GrantToken_t*, uuid_t, uuid_t*);
oserr_t Syscall_ThreadCreate(uintptr_t, void*, OSThreadParameters_t*, uuid_t*);
oserr_t Syscall_ThreadDetach(uuid_t);
oserr_t Syscall_ThreadSignal(uuid_t, int);
oserr_t Syscall_GetMemorySpaceForThread(uuid_t, uuid_t*);
""")
    command = [os.environ.get("CC", "clang"), "-std=c11", "-Wall", "-Wextra", "-Werror",
               "-fms-extensions", "-fasm-blocks",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g",
               "-DVALI", "-DMOLLENOS", "-DTIME_MONOTONIC=TIME_UTC",
               "-D_POSIX_C_SOURCE=200809L", "-D_In_Opt_=", "-D_Out_Opt_=",
               "-Wno-unused-parameter", "-Wno-unused-function", "-Wno-sign-compare",
               "-I" + directory,
               "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
    command += ["-I" + str(ROOT / path) for path in
                ("testing/include", "services/processd/include", "librt/libgracht/include",
                 "librt/libos/include", "librt/libddk/system/include", "librt/libds/include")]
    command += [str(ROOT / "testing/process_security_test.c"),
                str(ROOT / "services/processd/startup.c"),
                str(ROOT / "librt/libds/hashtable.c"), "-o", str(binary)]
    subprocess.run(command, check=True)
    environment = dict(os.environ)
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    subprocess.run([str(binary)], check=True, env=environment, timeout=10)
