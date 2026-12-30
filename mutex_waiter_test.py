"""Exercise kernel mutex wakeups, including repeated losses to a competing thread."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

FLAG = "        __SetFlags(mutex, MUTEX_FLAG_PENDING);\n"
LOOP = "    for (;;) {\n"
RETRY = "        if (__TryQuickLock(mutex, &owner) == OS_EOK) {\n            // Nobody"
CLEAR = "            if (list_front(&mutex->BlockQueue) == NULL) {\n"
DISABLE = "    intStatus = ArchIrqStateDisable();\n"
RESTORE = "    ArchIrqStateRestore(intStatus);\n"
SLEEPS = "A waiter sleeps on a free mutex: wait %d, "


def change_in(source, function, before, after):
    """Changes the one match of before inside a function."""
    start = source.index("\n%s(\n" % function)
    end = source.index("\n}\n", start)
    body = source[start:end + 1]
    assert body.count(before) == 1, function
    return source[:start] + body.replace(before, after) + source[end + 1:]


def counted_retry(source, condition):
    """Leaves the try after the flag out for some of the waits."""
    source = source.replace(LOOP, "    int waits = 0;\n" + LOOP, 1)
    return source.replace(RETRY, RETRY.replace("if (", "if (waits++ %s 0 && " % condition), 1)


# Name, the change of the source and the output that shows the failure.
MUTATIONS = (
    ("pending flag set once before the loop",
     lambda source: source.replace(FLAG, "", 1).replace(LOOP, FLAG + LOOP, 1), "g_wakeCount == g_blockCount"),
    ("no try after the flag of the first wait", lambda source: counted_retry(source, "!="), SLEEPS % 1),
    ("no try after the flag of a later wait", lambda source: counted_retry(source, "=="), SLEEPS % 2),
    ("try before the flag",
     lambda source: source.replace(FLAG, "", 1).replace("        // block task", FLAG + "        // block task", 1),
     SLEEPS % 1),
    ("flag stays without waiters",
     lambda source: source.replace(CLEAR, CLEAR.replace("list_front(&mutex->BlockQueue) == NULL", "false"), 1),
     "!__IsPending()"),
    ("flag cleared while others wait",
     lambda source: source.replace(CLEAR, CLEAR.replace("list_front(&mutex->BlockQueue) == NULL", "true"), 1),
     "g_wakeCount == 1"),
    ("unlock takes the spinlock with interrupts on",
     lambda source: change_in(source, "MutexUnlock", DISABLE, "    intStatus = 1;\n"),
     "taken with interrupts on"),
    ("unlock leaves interrupts off",
     lambda source: change_in(source, "MutexUnlock", RESTORE, "    (void)intStatus;\n"), "g_interruptsEnabled"),
    ("destruct takes the spinlock with interrupts on",
     lambda source: change_in(source, "MutexDestruct", DISABLE, "    intStatus = 1;\n"),
     "taken with interrupts on"),
    ("destruct leaves interrupts off",
     lambda source: change_in(source, "MutexDestruct", RESTORE, "    (void)intStatus;\n"),
     "g_interruptsEnabled == state"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-D_POSIX_C_SOURCE=200809L",
             "-DVALI", "-D__LIBDS_KERNEL__", "-DKERNELAPI=", "-DKERNELABI=",
             "-DSERVICEAPI=static inline", "-DSERVICEABI=", "-Wall", "-Wextra", "-Werror",
             "-fms-extensions", "-fasm-blocks", "-ffunction-sections", "-fdata-sections",
             "-Wl,--gc-sections", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare", "-g"]
    flags += ["-I" + str(ROOT / path) for path in
              ("testing/include", "kernel/include", "librt/libos/include")]
    flags += ["-isystem" + str(ROOT / path) for path in
              ("librt/libds/include", "librt/libddk/system/include", "boot/include")]
    flags += ["-idirafter", str(ROOT / "librt/libc/include")]
    environment = dict(os.environ)
    environment["ASAN_OPTIONS"] = environment.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
    with tempfile.TemporaryDirectory(prefix="vali-mutex-waiter-") as directory:
        output = Path(directory)
        for name in ("mutex_owner_test", "mutex_waiter_test"):
            binary = output / name
            subprocess.run(flags + [str(ROOT / "testing" / (name + ".c")),
                                    "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, env=environment, timeout=10)
        if args.mutation_check:
            source = (ROOT / "kernel/sync/mutex.c").read_text()
            for anchor in (FLAG, LOOP, RETRY, CLEAR):
                assert source.count(anchor) == 1, anchor
            for name, change, expected in MUTATIONS:
                changed = change(source)
                assert changed != source, name
                mutant = output / "mutex-mutant.c"
                mutant.write_text(changed)
                subprocess.run(flags + [f'-DMUTEX_SOURCE="{mutant.as_posix()}"',
                                        str(ROOT / "testing/mutex_waiter_test.c"),
                                        "-o", str(binary)], check=True)
                result = subprocess.run([str(binary)], capture_output=True, text=True,
                                        env=environment, timeout=10)
                if result.returncode == 0 or expected not in result.stderr:
                    raise RuntimeError("Mutation was not detected: " + name + "\n" + result.stderr)
                print("Rejected mutation: %s (%s)" % (name, result.stderr.strip().splitlines()[-1]))


if __name__ == "__main__":
    main()
