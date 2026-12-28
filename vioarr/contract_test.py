"""Check the two contracts of the Vioarr checkout: the windows (vioarr.gr) and the desktop (heimdall.gr).

Both must have the format of the contracts in protocols/. The code for both sides must compile. No
service may have a number of its own, and no ID that gracht makes from the names may be the ID of
another service, also not of one in protocols/. A few rules of the window contract are checked by
the text of the generated code.

--mutation-check also puts one fault at a time into a copy of a contract and checks that it is found
for the right reason.

The Vioarr checkout is only read.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

import contract

HEIMDALL = "protocols/heimdall.gr"
CHECKED = (contract.CONTRACT, contract.TYPES, HEIMDALL)
SIDES = ("--server", "--client")

FLAGS = ["-std=gnu11", "-fsyntax-only", "-Werror", "-fms-extensions"]

# A service ID that is older than the IDs from names.
NUMBER = r"^service \w+ \(\d+\)"

# The generated client has a call of its own for these two (gracht_client_subscribe and the other way),
# and a function of a contract with this name breaks its header.
RESERVED = r"^\s*func (un)?subscribe\("

# What the generated server must have.
PROTOTYPES = (
    ("wm_core_service_server.h", "int wm_core_open_response(struct gracht_message* message, oserr_t status, "
                                 "uuid_t server, struct sys_grant_token* token);"),
    ("wm_core_service_server.h", "int wm_core_event_object_single(gracht_server_t* server, const gracht_conn_t client, "
                                 "const uint32_t id, const enum wm_object_type type);"),
    ("wm_memory_service_server.h", "void wm_memory_create_pool_invocation(struct gracht_message* message, "
                                   "const uint32_t poolId, const struct sys_grant_token* token);"),
)

# What is wrong, the file, its text, the changed text, and a pattern for the message.
MUTATIONS = (
    ("number of a service", contract.CONTRACT, "service memory : message {", "service memory (82) {",
     r"vioarr.gr has a service with a number"),
    ("number in the desktop contract", HEIMDALL, "service core : message {", "service core (90) {",
     r"heimdall.gr has a service with a number"),
    ("ID of another service", contract.CONTRACT, "service buffer : message {", "service buffer (@INPUT@) {",
     r"wm_buffer and ctt_input have the same ID"),
    ("name that breaks the client", contract.CONTRACT, "func get_objects()", "func subscribe()",
     r"vioarr.gr has a function named subscribe"),
    ("other name that breaks the client", contract.CONTRACT, "func get_objects()", "func unsubscribe()",
     r"vioarr.gr has a function named unsubscribe"),
    ("global ID of an object", contract.CONTRACT, "event object : (uint32 id, object_type type)",
     "event object : (uint32 id, uint32 gid, object_type type)", r"no .*wm_core_event_object_single"),
    ("pool by a number", contract.CONTRACT, "func create_pool(uint32 poolId, grant_token token)",
     "func create_pool(uint32 poolId, ulong handle, int size)", r"no .*wm_memory_create_pool_invocation"),
    ("no handle of the server", contract.CONTRACT, "(oserr_t status, uuid_t server, grant_token token)",
     "(oserr_t status, grant_token token)", r"no .*wm_core_open_response"),
    ("types of Vali not imported", contract.CONTRACT, 'import "sys_types"\n', "", r"The generator refused|not compile"),
)


def fail(text):
    raise SystemExit(text)


def read_ids(directory):
    """Returns the name and the ID of every service that was generated into the directory."""
    ids = {}
    for path in sorted(directory.glob("*_service.h")):
        match = re.search(r"#define SERVICE_(\w+)_ID (\d+)\n", path.read_text())
        if not match:
            fail("%s has no ID" % path.name)
        ids[match.group(1).lower()] = int(match.group(2))
    return ids


def read_vali_ids(directory):
    """Generates every contract of Vali and returns its services."""
    for path in sorted((contract.ROOT / "protocols").rglob("*.gr")):
        if re.search(r"^service ", path.read_text(), re.M):
            contract.run_generator(path, directory, ("--server",))
    return read_ids(directory)


def check_text(root):
    for name in (contract.CONTRACT, HEIMDALL):
        text = (root / name).read_text()
        if re.search(NUMBER, text, re.M):
            fail("%s has a service with a number" % Path(name).name)
        match = re.search(RESERVED, text, re.M)
        if match:
            fail("%s has a function named %ssubscribe" % (Path(name).name, match.group(1) or ""))


def check_ids(services, others):
    known = {number: name for name, number in others.items()}
    for name, number in services.items():
        if number in known:
            fail("%s and %s have the same ID %d" % (name, known[number], number))
        known[number] = name


def compile_all(directory):
    """Compiles the generated code of both sides."""
    for path in sorted(directory.glob("*.c")):
        result = subprocess.run([os.environ.get("CC", "clang")] + FLAGS + [
            "-I", str(directory), "-I", str(contract.ROOT / "librt/libgracht/include"),
            "-idirafter", str(contract.ROOT / "librt/libos/include"),
            "-idirafter", str(contract.ROOT / "librt/libc/include"), str(path)],
            capture_output=True, text=True, timeout=contract.HANG_SECONDS)
        if result.returncode != 0:
            fail("%s does not compile:\n%s" % (path.name, result.stderr))


def check(root, output, vali_ids, compiled=True):
    """Checks the contracts of a checkout or a copy. Returns the IDs."""
    windows, desktop = output / "windows", output / "desktop"
    windows.mkdir(parents=True)
    desktop.mkdir()
    contract.generate(root, windows, SIDES)
    contract.run_generator(root / HEIMDALL, desktop, SIDES)

    ids = read_ids(windows)
    if len(ids) != 8:
        fail("the window contract has %d services" % len(ids))
    ids.update(read_ids(desktop))
    check_ids(ids, vali_ids)
    check_text(root)
    for name, prototype in PROTOTYPES:
        if prototype not in (windows / name).read_text():
            fail("%s has no %s" % (name, prototype))
    if compiled:
        compile_all(windows)
        compile_all(desktop)
    return ids


def check_mutation(vioarr, directory, vali_ids, mutation):
    name, file, before, after, expected = mutation
    copy = directory / "copy"
    for path in CHECKED:
        (copy / path).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(vioarr / path, copy / path)
    text = (copy / file).read_text()
    if text.count(before) != 1:
        sys.exit("Mutation '%s': its text is %d times in %s" % (name, text.count(before), file))
    (copy / file).write_text(text.replace(before, after.replace("@INPUT@", str(vali_ids["ctt_input"]))))
    try:
        check(copy, directory / "output", vali_ids, compiled=False)
    except SystemExit as error:
        if re.search(expected, str(error)):
            print("Rejected mutation: %s" % name, flush=True)
            return
        sys.exit("Mutation '%s' gave another message: %s" % (name, error))
    sys.exit("Mutation was not detected: %s" % name)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--vioarr", type=Path, default=contract.ROOT.parent / "vioarr",
                        help="the Vioarr checkout, by default the directory next to this repository")
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    vioarr = args.vioarr.resolve()
    if not (vioarr / contract.CONTRACT).is_file():
        sys.exit("There is no %s. Name the Vioarr checkout with --vioarr." % (vioarr / contract.CONTRACT))

    with tempfile.TemporaryDirectory(prefix="vali-vioarr-contract-") as name:
        root = Path(name)
        vali = root / "vali"
        vali.mkdir()
        vali_ids = read_vali_ids(vali)
        ids = check(vioarr, root / "unchanged", vali_ids)
        print("%d services with their own ID, next to %d of Vali" % (len(ids), len(vali_ids)), flush=True)
        if args.mutation_check:
            for index, mutation in enumerate(MUTATIONS):
                check_mutation(vioarr, root / ("mutation-%d" % index), vali_ids, mutation)
            print("%d mutations rejected" % len(MUTATIONS))


if __name__ == "__main__":
    main()
