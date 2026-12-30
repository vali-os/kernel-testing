"""Exercise SHM creation validation, anonymous mmap and munmap using target headers."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# Each mutation takes one kind of mapping down the path of the other.
UNMAP_MUTATIONS = (
    ("every nonzero descriptor is a file, also -1", "    if (mi->OriginalIOD != -1) {", "    if (mi->OriginalIOD) {"),
    ("every mapping is a file view", "    if (mi->OriginalIOD != -1) {", "    if (true) {"),
    ("every mapping is anonymous", "    if (mi->OriginalIOD != -1) {", "    if (false) {"),
    ("memory of an anonymous mapping kept", "        OSHandleDestroy(&mi->OSHandle);\n", ""),
    ("a part of a mapping ends it", "    if (oserr != OS_EOK) {\n        usched_mtx_unlock(&g_mmapsLock);",
     "    if (oserr != OS_EOK && oserr != OS_EINCOMPLETE) {\n        usched_mtx_unlock(&g_mmapsLock);"),
    ("msync of an unknown address keeps the lock", "        usched_mtx_unlock(&g_mmapsLock);\n        errno = ENOENT;",
     "        errno = ENOENT;"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="vali-shm-client-") as directory:
        for service in ("file", "process"):
            subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                            "--service", str(ROOT / "protocols" / (service + ".gr")),
                            "--out", directory, "--lang-c", "--client"], check=True)
        flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-DVALI", "-DTESTING",
                 "-DMOLLENOS", "-D__time64_t=int64_t", "-DNDEBUG", "-fms-extensions",
                 "-Wno-macro-redefined", "-ffunction-sections", "-fdata-sections",
                 "-Wl,--gc-sections", "-fsanitize=address,undefined", "-g", "-I" + directory]
        flags += ["-I" + str(ROOT / path) for path in
                  ("librt/libc/include", "librt/libos/include", "librt/libds/include",
                   "librt/libddk/system/include", "librt/libgracht/include")]
        cases = {
            "shm_release_test": ["librt/libos/syscalls.c"],
            "mmap_shm_test": ["librt/libds/list.c"],
            "mmap_unmap_test": ["librt/libds/list.c"],
        }
        environment = dict(os.environ)
        environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"

        def build(name, support, extra=()):
            binary = str(Path(directory) / name)
            sources = ["testing/" + name + ".c"] + support
            subprocess.run(flags + list(extra) + [str(ROOT / path) for path in sources] + ["-o", binary],
                           check=True)
            return binary

        for name, support in cases.items():
            subprocess.run([build(name, support)], check=True, env=environment, timeout=30)

        if not args.mutation_check:
            return
        original = (ROOT / "librt/libc/compat/mman.c").read_text()
        for name, before, after in UNMAP_MUTATIONS:
            assert original.count(before) == 1, name
            mutant = Path(directory) / "mman-mutant.c"
            mutant.write_text(original.replace(before, after))
            binary = build("mmap_unmap_test", cases["mmap_unmap_test"], [f'-DMMAN_SOURCE="{mutant}"'])
            result = subprocess.run([binary], env=environment, capture_output=True, text=True, timeout=30)
            if result.returncode == 0:
                raise AssertionError("Undetected mutation: " + name)
            print("Rejected mutation: %s (%s)" % (name, result.stdout.strip().splitlines()[-1]))


if __name__ == "__main__":
    main()
