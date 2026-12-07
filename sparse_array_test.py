"""Exercise the libds sparse array: bounds, caller storage, enumeration, leaks and racing threads."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "librt/libds/sparse_array.c"

# Each mutation names the sanitizer build that must reject it. The racing
# reserve mutations are found by the address-sanitizer build through wrong
# addresses or leaked leaves. A publish without release ordering only shows
# as a data race, so that one needs the thread-sanitizer build.
MUTATIONS = (
    ("asan", "lookup bound", "if (!array || index >= array->capacity) {\n        return NULL;",
     "if (!array || index > array->capacity) {\n        return NULL;"),
    ("asan", "reserve bound", "if (index >= array->capacity) {\n        errno = ERANGE;",
     "if (index > array->capacity) {\n        errno = ERANGE;"),
    ("asan", "power-of-two leaves", "leafElements == 0 || (leafElements & (leafElements - 1)) != 0 ||",
     "leafElements == 0 ||"),
    ("asan", "aligned element size", "elementSize == 0 || (elementSize % SPARSE_ARRAY_ALIGNMENT) != 0 ||",
     "elementSize == 0 ||"),
    ("asan", "leaf size overflow", "if (leafElements > SIZE_MAX / elementSize) {", "if (0) {"),
    ("asan", "enough caller leaves", "|| leafCount < neededLeaves) {", ") {"),
    ("asan", "zero fill", "        memset(storage, 0, array->leaf_bytes);\n", ""),
    ("asan", "publish with compare-and-exchange",
     "        if (atomic_compare_exchange_strong_explicit(\n                entry,\n                &expected,\n"
     "                (uintptr_t)storage,\n                memory_order_acq_rel,\n                memory_order_acquire)) {",
     "        if ((atomic_store_explicit(entry, (uintptr_t)storage, memory_order_release), 1)) {"),
    ("asan", "loser frees its leaf", "            dsfree(storage);\n            leaf = expected;",
     "            leaf = expected;"),
    ("asan", "loser uses the published leaf", "            dsfree(storage);\n            leaf = expected;",
     "            dsfree(storage);\n            leaf = (uintptr_t)storage;"),
    ("asan", "set refused when present", "        errno = EEXIST;\n        return -1;",
     "        errno = EEXIST;\n        atomic_store(&array->leaves[leafIndex], "
     "(uintptr_t)storage | SPARSE_ARRAY_LEAF_EXTERNAL);\n        return 0;"),
    ("asan", "set leaf marked external", "(uintptr_t)storage | SPARSE_ARRAY_LEAF_EXTERNAL,",
     "(uintptr_t)storage,"),
    ("asan", "destroy skips set leaves", "if (leaf != 0 && (leaf & SPARSE_ARRAY_LEAF_EXTERNAL) == 0) {",
     "if (leaf != 0) {"),
    ("asan", "destroy frees the allocated top level",
     "if (array->storage == SPARSE_ARRAY_STORAGE_ALLOCATED) {", "if (0) {"),
    ("asan", "destroy keeps caller top level",
     "if (array->storage == SPARSE_ARRAY_STORAGE_ALLOCATED) {", "if (1) {"),
    ("asan", "enumerate order",
     "    for (size_t i = 0; i < array->leaf_count; i++) {\n        leaf = atomic_load_explicit(&array->leaves[i], "
     "memory_order_acquire);\n        if (leaf == 0) {",
     "    for (size_t j = array->leaf_count; j > 0; j--) {\n        size_t i = j - 1;\n"
     "        leaf = atomic_load_explicit(&array->leaves[i], memory_order_acquire);\n        if (leaf == 0) {"),
    ("asan", "enumerate stops at the capacity", "last  = array->capacity - first;",
     "last  = array->leaf_elements;"),
    ("asan", "enumerate stops when asked",
     "if (enumFunction(index, __sparse_array_element(array, leaf, index), context) != 0) {\n                return;",
     "if (enumFunction(index, __sparse_array_element(array, leaf, index), context) != 0) {\n                break;"),
    ("tsan", "publish with release ordering",
     "                memory_order_acq_rel,\n                memory_order_acquire)) {\n            leaf = (uintptr_t)storage;",
     "                memory_order_relaxed,\n                memory_order_relaxed)) {\n            leaf = (uintptr_t)storage;"),
)


def build(flags, output, name, source_override=None):
    binary = output / name
    command = flags[:]
    if source_override is not None:
        command += ["-DSPARSE_ARRAY_SOURCE=\"" + source_override.as_posix() + "\""]
    subprocess.run(command + [str(ROOT / "testing/sparse_array_test.c"), "-o", str(binary)], check=True)
    return binary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    common = [os.environ.get("CC", "clang"), "-std=gnu11", "-D_POSIX_C_SOURCE=200809L",
              "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-g", "-pthread"]
    common += ["-I" + str(ROOT / path) for path in ("testing/include", "librt/libds/include", "librt/libos/include")]
    flags = {
        "asan": common + ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
        "tsan": common + ["-O1", "-fsanitize=thread"],
    }
    environment = dict(os.environ)
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    environment["TSAN_OPTIONS"] = environment.get("TSAN_OPTIONS", "") + ":halt_on_error=1:exitcode=66"
    with tempfile.TemporaryDirectory(prefix="vali-sparse-array-") as directory:
        output = Path(directory)
        for kind in ("asan", "tsan"):
            subprocess.run([str(build(flags[kind], output, "sparse_array_" + kind))], check=True,
                           env=environment, timeout=120)
            print("Sparse array: " + kind + " build passed")
        if not args.mutation_check:
            return
        original = SOURCE.read_text()
        for kind, name, before, after in MUTATIONS:
            assert original.count(before) == 1, name
            mutant = output / "sparse_array_mutant.c"
            mutant.write_text(original.replace(before, after, 1))
            binary = build(flags[kind], output, "sparse_array_mutant_" + kind, mutant)
            result = subprocess.run([str(binary)], capture_output=True, text=True,
                                    env=environment, timeout=120)
            if result.returncode == 0:
                raise RuntimeError("Mutation was not detected: " + name)
            print("Sparse array: " + name + " mutation rejected")


if __name__ == "__main__":
    main()
