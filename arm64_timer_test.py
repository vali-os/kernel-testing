import arm64_modules
from shm_device_test import run_host_test

if __name__ == "__main__":
    run_host_test("arm64-timer-test", "../arch/aarch64/timer/utils.h",
                  ("testing/arm64_timer_test.c",),
                  extra_flags=arm64_modules.include_flags())
