"""Run deterministic production-scheduler wake/timeout interleavings with host Clang.

Set CC to the compiler. On Windows pass --target=x86_64-pc-windows-msvc.
--mutation-check verifies wakeup, sleep-list, long-timeout, clock and far deadline report regressions.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target")
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    flags = [os.environ.get("CC", "clang"), "-std=gnu11", "-fms-extensions",
             "-DMOLLENOS", "-DVALI", "-D__LIBDS_KERNEL__", "-DKERNELAPI=",
             "-DKERNELABI=", "-DSERVICEAPI=", "-DSERVICEABI=", "-D__time64_t=int64_t",
             "-DNDEBUG", "-Wno-macro-redefined"]
    if args.target:
        flags += [f"--target={args.target}", "-fuse-ld=lld"]
    elif os.name != "nt":
        flags += ["-fsanitize=undefined", "-fno-sanitize-recover=all"]
    for include in ("kernel/include", "boot/include", "librt/libc/include",
                    "librt/libos/include", "librt/libddk/system/include", "librt/libds/include",
                    "librt/libgracht/include", "librt/libacpi/source/include"):
        flags += ["-I", str(ROOT / include)]
    if os.name == "nt":
        flags += ["-llegacy_stdio_definitions"]

    with tempfile.TemporaryDirectory(prefix="vali-scheduler-timeout-",
                                     ignore_cleanup_errors=os.name == "nt") as directory:
        out = Path(directory)
        binary = out / ("test.exe" if os.name == "nt" else "test")
        command = flags + [str(ROOT / "testing/scheduler_timeout_test.c"), "-o", str(binary)]
        subprocess.run(command, check=True)
        subprocess.run([str(binary)], check=True)
        if args.mutation_check:
            source = (ROOT / "kernel/components/scheduler.c").read_text()
            condition = "if (state == STATE_QUEUEING) {"
            assert source.count(condition) == 1
            removal = "            __RemoveFromQueue(&scheduler->SleepQueue, object);"
            assert source.count(removal) == 1
            saturation = "if (seconds > (maximum - (uint64_t)nanoseconds) / NSEC_PER_SEC) {"
            assert source.count(saturation) == 1
            now = "    SystemTimerGetMonotonicTime(&currentTime);"
            assert source.count(now) == 1
            report = "    if (!atomic_compare_exchange_strong(&g_farDeadlineReport, &expected, __FAR_DEADLINE_REPORTED)) {"
            assert source.count(report) == 1
            limit = "    if (deadline->Seconds - now.Seconds <= SCHEDULER_FAR_DEADLINE_SECONDS) {"
            assert source.count(limit) == 1
            mutations = {
                "wall-clock-now": source.replace(now, "    SystemTimerGetWallClockTime(&currentTime);"),
                "report-every-time": source.replace(report, "    if (0) {"),
                "report-near-deadline": source.replace(limit, "    if (deadline->Seconds - now.Seconds < 0) {"),
                "pending-wakeup": source.replace(condition, "if (state != STATE_QUEUEING) {"),
                "sleep-unlink": source.replace(removal, "            (void)scheduler;"),
                "timeout-overflow": source.replace(saturation, saturation.replace(" > ", " < ")),
            }
            for name, changed in mutations.items():
                mutant = out / f"{name}.c"
                mutant.write_text(changed)
                mutant_binary = out / (f"{name}.exe" if os.name == "nt" else name)
                command = flags + [f'-DSCHEDULER_SOURCE="{mutant.as_posix()}"',
                                   str(ROOT / "testing/scheduler_timeout_test.c"),
                                   "-o", str(mutant_binary)]
                subprocess.run(command, check=True)
                result = subprocess.run([str(mutant_binary)])
                if result.returncode == 0:
                    raise RuntimeError(f"{name} regression escaped detection")
                print(f"{name} mutation rejected")


if __name__ == "__main__":
    main()
