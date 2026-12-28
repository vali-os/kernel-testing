#!/usr/bin/env python3
"""Map logical x86 kernel modules to their current paths in the repository."""

import argparse
from pathlib import Path
import sys


ROOT = Path(__file__).resolve().parents[1]
ARCH_ROOT = Path("kernel/arch/x86")

MODULES = {
    "cpu": {"dir": "cpu", "public_include": "cpu/include"},
    "memory": {"dir": "memory", "public_include": "memory/include"},
    "descriptors": {"dir": "descriptors", "public_include": "descriptors/include"},
    "firmware-mp": {"dir": "firmware/mp", "public_include": "firmware/mp/include"},
    "firmware-smbios": {"dir": "firmware/smbios", "public_include": "firmware/smbios/include"},
    "firmware-acpi": {"dir": "firmware/acpi", "public_include": None},
    "console": {"dir": "console", "public_include": "console/include"},
    "power": {"dir": "power", "public_include": None},
    "interrupts": {"dir": "interrupts", "public_include": "interrupts/include"},
    "interrupt-lock": {"dir": "interrupts/lock", "public_include": "interrupts/lock/include"},
    "apic": {"dir": "interrupts/apic", "public_include": "interrupts/apic/include"},
    "pic": {"dir": "interrupts/pic", "public_include": "interrupts/pic/include"},
    "iommu": {"dir": "iommu", "public_include": "iommu/include"},
    "vtd": {"dir": "iommu/vtd", "public_include": "iommu/vtd/include"},
    "timer": {"dir": "timer", "public_include": None},
    "exceptions": {"dir": "exceptions", "public_include": None},
    "thread": {"dir": "thread", "public_include": None},
    "smp": {"dir": "smp", "public_include": None},
    "boot": {"dir": "boot", "public_include": None},
}

FILES = {
    ("cpu", "mmio.h"): "cpu/include/x86/mmio.h",
    ("interrupt-lock", "interrupt_lines.h"): "interrupts/lock/include/x86/interrupt_lines.h",
    ("iommu", "iommu-units.h"): "iommu/include/x86/iommu-units.h",
    ("vtd", "vtd.h"): "iommu/vtd/include/x86/vtd.h",
}


def _require_module(module: str) -> dict[str, str | None]:
    if module not in MODULES:
        raise KeyError(f"Unknown x86 module: {module}")
    return MODULES[module]


def _format_path(rel_path: Path, absolute: bool, root: Path) -> str:
    if absolute:
        return str((root / rel_path).resolve())
    return rel_path.as_posix()


def module_dir(module: str, *, absolute: bool = False, root: Path = ROOT) -> str:
    """Return the repo-relative or absolute directory for one module."""
    info = _require_module(module)
    return _format_path(ARCH_ROOT / str(info["dir"]), absolute, root)


def source(module: str, filename: str, *, absolute: bool = False, root: Path = ROOT) -> str:
    """Return the repo-relative or absolute path to one file in a module."""
    info = _require_module(module)
    override = FILES.get((module, filename))
    rel = ARCH_ROOT / (override if override is not None else f"{info['dir']}/{filename}")
    return _format_path(rel, absolute, root)


def sources(module: str, *filenames: str, absolute: bool = False, root: Path = ROOT) -> list[str]:
    """Return paths for multiple files belonging to one module."""
    return [source(module, name, absolute=absolute, root=root) for name in filenames]


def public_include_dirs(*modules: str, absolute: bool = False, root: Path = ROOT) -> list[str]:
    """Return public include directories for the selected or all modules."""
    selected = modules if modules else tuple(MODULES.keys())
    seen: list[str] = []
    for mod in selected:
        inc = _require_module(mod)["public_include"]
        if inc is None:
            continue
        rel = ARCH_ROOT / inc
        if not (root / rel).is_dir():
            continue
        formatted = _format_path(rel, absolute, root)
        if formatted not in seen:
            seen.append(formatted)
    return seen


def private_include_dirs(*modules: str, absolute: bool = False, root: Path = ROOT) -> list[str]:
    """Return private source directories for the selected modules."""
    seen: list[str] = []
    for mod in modules:
        formatted = module_dir(mod, absolute=absolute, root=root)
        if formatted not in seen:
            seen.append(formatted)
    return seen


def include_flags(*modules: str, private: tuple[str, ...] = (), root: Path = ROOT) -> list[str]:
    """Return compiler -I flags for public and optional private module headers."""
    dirs = public_include_dirs(*modules, absolute=True, root=root)
    for priv in private_include_dirs(*private, absolute=True, root=root):
        if priv not in dirs:
            dirs.append(priv)
    return [f"-I{d}" for d in dirs]


def check_paths(root: Path = ROOT) -> list[str]:
    """Verify every configured module directory and file override exists on disk."""
    errors: list[str] = []
    for mod, info in MODULES.items():
        mod_path = root / ARCH_ROOT / str(info["dir"])
        if not mod_path.is_dir():
            errors.append(f"missing module directory for {mod}: {mod_path}")
        inc = info["public_include"]
        if inc is not None:
            inc_path = root / ARCH_ROOT / inc
            if not inc_path.is_dir():
                errors.append(f"missing public include directory for {mod}: {inc_path}")
    for (mod, filename), override in FILES.items():
        if mod not in MODULES:
            errors.append(f"override references unknown module {mod}: {filename}")
        file_path = root / ARCH_ROOT / override
        if not file_path.is_file():
            errors.append(f"missing override file for ({mod}, {filename}): {file_path}")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)

    subparsers.add_parser("check", help="Verify all configured paths exist")

    src_parser = subparsers.add_parser("source", help="Print path to one module file")
    src_parser.add_argument("module")
    src_parser.add_argument("filename")
    src_parser.add_argument("--absolute", action="store_true")

    srcs_parser = subparsers.add_parser("sources", help="Print paths for module:file pairs")
    srcs_parser.add_argument("items", nargs="+")
    srcs_parser.add_argument("--absolute", action="store_true")

    inc_parser = subparsers.add_parser("include-flags", help="Print -I flags for modules")
    inc_parser.add_argument("modules", nargs="*")

    args = parser.parse_args()
    if args.command == "check":
        errors = check_paths()
        if errors:
            for error in errors:
                print(error, file=sys.stderr)
            return 1
        print(f"x86_modules: {len(MODULES)} modules and {len(FILES)} file mappings verified")
        return 0
    if args.command == "source":
        print(source(args.module, args.filename, absolute=args.absolute))
        return 0
    if args.command == "sources":
        for item in args.items:
            mod, _, filename = item.partition(":")
            if not filename:
                parser.error(f"expected module:filename, got {item!r}")
            print(source(mod, filename, absolute=args.absolute))
        return 0
    if args.command == "include-flags":
        for flag in include_flags(*args.modules):
            print(flag)
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
