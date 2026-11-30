"""Test TX construction and retained RX against the real pool, queue and close implementation."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]

with tempfile.TemporaryDirectory(prefix="net-packet-test-") as directory:
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/contracts/netadapter.gr"),
                    "--out", directory, "--lang-c", "--server"], check=True)
    subprocess.run(["python3", str(ROOT / "librt/libgracht/generator/parser.py"),
                    "--service", str(ROOT / "protocols/process.gr"),
                    "--out", directory, "--lang-c"], check=True)
    # testing/netadapter/log comes first, so its ddk/utils.h replaces the one
    # of the DDK and the log lines of the session core go to the log capture.
    includes = ["testing/netadapter/log", "testing/include", "testing", "services/netd/adapters/session",
                "librt/libos/include", "librt/libgracht/include", "librt/libddk/include"]
    sources = ["testing/netadapter/packet_test.c", "testing/net_shm_mock.c", "testing/netadapter/log_capture.c"]
    sources += [f"services/netd/adapters/session/{name}.c" for name in ("session", "buffers", "leases", "batches", "rx", "tx")]
    command = [os.environ.get("CC", "clang"), "-std=c11", "-D_POSIX_C_SOURCE=200809L",
               "-DSERVICEAPI=", "-DSERVICEABI=", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
               "-isystem", directory]
    command += ["-I" + str(ROOT / path) for path in includes]
    command += [str(ROOT / path) for path in sources]
    command += shlex.split(os.environ.get("NET_PACKET_TEST_CFLAGS", ""))
    command += ["-o", str(Path(directory) / "test")]
    subprocess.run(command, check=True)
    subprocess.run([str(Path(directory) / "test")], check=True)

    core = [str(ROOT / f"services/netd/adapters/session/{name}.c") for name in
            ("session", "buffers", "leases", "batches", "rx", "tx", "request-scheduler", "events")]
    extra_flags = command[:command.index(str(ROOT / sources[0]))]
    extra_flags += ['-Wno-unused-function', '-Wno-sign-compare', '-I' + str(ROOT / 'testing')]
    for test in ('net_buffers_test.c', 'net_adapter_test.c', 'netadapter/fake_test.c'):
        executable = str(Path(directory) / Path(test).stem)
        subprocess.run(extra_flags + [str(ROOT / 'testing' / test),
                                      str(ROOT / 'testing/net_shm_mock.c'),
                                      str(ROOT / 'testing/netadapter/log_capture.c')] + core +
                       ['-o', executable], check=True)
        subprocess.run([executable], check=True)
