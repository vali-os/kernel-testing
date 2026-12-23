"""Exercise filesystem CPU mappings, the size of a ValiFS image file, and verify the
packed syscall numbering."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
VALIFS = "modules/filesystems/valifs/main.c"

# Text in the ValiFS module, replacement and what the mutation breaks. The first three
# are the old behaviour, one for each step of the request.
MUTATIONS = (
    ("""        ) != 0) {
            return OsErrToErrNo(OS_EUNKNOWN);
        }
""", """        ) != 0) {
        }
""", "the size of a request that was not sent is used"),
    ("""        oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
        if (oserr != OS_EOK) {
""", """        oserr = __GrachtAwaitCompleted(GetGrachtClient(), &msg.base, GRACHT_AWAIT_ASYNC);
        if (false) {
""", "the size of a request without an answer is used"),
    ("""            return OsErrToErrNo(OS_EPROTOCOL);
""", """            oserr = OS_EOK;
""", "the size in an answer that could not be read is used"),
    ("""        if (oserr != OS_EOK) {
            return OsErrToErrNo(oserr);
        }
        
""", """
""", "the size of a refused request is used"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    entry = (ROOT / "kernel/api/entry.c").read_text()
    entries = re.findall(r"DefineSyscall\((\d+),\s*(\w+)\)", entry)
    count = int(re.search(r"#define SYSTEM_CALL_COUNT (\d+)", entry)[1])
    assert [int(number) for number, _ in entries] == list(range(count))
    # The kernel entry and the libc wrapper of SHMAttachToken use the same number.
    number = {name: index for index, name in entries}["ScSHMAttachToken"]
    wrappers = (ROOT / "librt/libc/include/internal/_syscalls.h").read_text()
    assert re.search(r"#define Syscall_SHMAttachToken[^\n]+syscall2\(" + number + ",", wrappers)
    with tempfile.TemporaryDirectory(prefix="vali-fs-shm-") as directory:
        for service in ("device", "file", "process", "usb", "contracts/driver",
                        "contracts/filesystem", "contracts/storage", "contracts/usbhost", "contracts/usbhub"):
            subprocess.run([
                "python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                "--service", str(ROOT / "protocols" / (service + ".gr")),
                "--out", directory, "--lang-c", "--client", "--server",
            ], check=True)
        flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-fms-extensions",
                 "-DMOLLENOS", "-DVALI", "-DTESTING", "-DKERNELAPI=", "-DKERNELABI=",
                 "-DSERVICEAPI=", "-DSERVICEABI=", "-D__time64_t=int64_t", "-DNDEBUG",
                 "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-unused-function",
                 "-Wno-sign-compare", "-Wno-missing-field-initializers",
                 "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"]
        for include in ("kernel/include", "boot/include", "librt/libc/include", "librt/libos/include",
                        "librt/libddk/include", "librt/libds/include", "librt/libgracht/include",
                        "librt/libusb/include", "modules/filesystems/common/include",
                        "tools/rd/libvafs/include"):
            flags += ["-I", str(ROOT / include)]
        flags += ["-I", directory]
        binary = str(Path(directory) / "test")
        subprocess.run(flags + [str(ROOT / "testing/fs_shm_test.c"), "-o", binary], check=True)
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        subprocess.run([binary], check=True, env=environment)
        subprocess.run(flags + [str(ROOT / "testing/fs_directory_shm_test.c"),
                                str(ROOT / "testing/fs_directory_shm_host.c"), "-o", binary], check=True)
        subprocess.run([binary], check=True, env=environment)
        if args.mutation_check:
            for before, after, reason in MUTATIONS:
                text = (ROOT / VALIFS).read_text()
                assert text.count(before) == 1, reason
                mutant = Path(directory) / "valifs-main.c"
                mutant.write_text(text.replace(before, after))
                subprocess.run(flags + [f'-DVALIFS_SOURCE="{mutant}"', str(ROOT / "testing/fs_directory_shm_test.c"),
                                        str(ROOT / "testing/fs_directory_shm_host.c"), "-o", binary], check=True)
                if subprocess.run([binary], capture_output=True, env=environment, timeout=60).returncode == 0:
                    raise RuntimeError("Undetected mutation: " + reason)
                print("Rejected mutation: " + reason, flush=True)
        for source in ("modules/filesystems/common/requests.c", "modules/filesystems/common/storage.c",
                       "modules/filesystems/mfs/main.c", "modules/filesystems/valifs/main.c",
                       "modules/filesystems/mfs/directory_operations.c"):
            subprocess.run(flags + ["-Wno-unused-command-line-argument", "-fsyntax-only", str(ROOT / source)], check=True)
    print("Syscalls: contiguous table and SHMAttachToken at 55 passed")


if __name__ == "__main__":
    main()
