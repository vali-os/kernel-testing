"""Generate the code of the window contract, which is protocols/vioarr.gr in the Vioarr checkout.

The contract imports the types of Vali as sys_types, and the generator finds an import next to the
file that names it. So the files are put into one directory first, as protocols/CMakeLists.txt of
Vioarr does it.
"""
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
GENERATOR = ROOT / "librt/libgracht/generator/parser.py"
VALI_TYPES = ROOT / "protocols/types.gr"
CONTRACT = "protocols/vioarr.gr"
TYPES = "protocols/types.gr"

# Far above what the generator needs. It only ends one that hangs.
HANG_SECONDS = 300


def run_generator(contract, output, sides):
    """Runs the generator for a contract. It stops with the output of the generator on a failure."""
    result = subprocess.run([sys.executable, "-B", str(GENERATOR), "--service", str(contract), "--out", str(output),
                             "--lang-c", *sides], capture_output=True, text=True, cwd=output, timeout=HANG_SECONDS)
    if result.returncode != 0:
        sys.exit("The generator refused %s:\n%s%s" % (contract, result.stdout, result.stderr))


def generate(vioarr, output, sides=("--server",)):
    """Generates the window contract of a checkout into a directory that exists."""
    directory = output / "contract"
    directory.mkdir(exist_ok=True)
    shutil.copyfile(vioarr / CONTRACT, directory / "vioarr.gr")
    shutil.copyfile(vioarr / TYPES, directory / "types.gr")
    shutil.copyfile(VALI_TYPES, directory / "sys_types.gr")
    run_generator(directory / "vioarr.gr", output, sides)


def generate_vali_types(output):
    """Generates the contract that os/convert/grants.h takes its types from."""
    run_generator(ROOT / "protocols/process.gr", output, ("--client",))
