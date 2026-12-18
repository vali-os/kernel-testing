#!/usr/bin/env python3
"""Map logical AArch64 kernel modules to their current paths in the repository."""

import argparse
from pathlib import Path
import sys


ROOT = Path(__file__).resolve().parents[1]
ARCH_ROOT = Path("kernel/arch/aarch64")

MODULES = {
    "cpu": {"dir": "cpu", "public_include": "cpu/include"},
    "platform": {"dir": "platform", "public_include": "platform/include"},
    "memory": {"dir": "memory", "public_include": "memory/include"},
    "psci": {"dir": "psci", "public_include": "psci/include"},
    "firmware-acpi": {"dir": "firmware/acpi", "public_include": "firmware/acpi/include"},
    "firmware-iort": {"dir": "firmware/acpi/iort", "public_include": "firmware/acpi/iort/include"},
    "firmware-devicetree": {"dir": "firmware/devicetree", "public_include": "firmware/devicetree/include"},
    "timer": {"dir": "timer", "public_include": "timer/include"},
    "console": {"dir": "console", "public_include": None},
    "interrupts": {"dir": "interrupts", "public_include": "interrupts/include"},
    "gic": {"dir": "interrupts/gic", "public_include": "interrupts/gic/include"},
    "gic-lpi": {"dir": "interrupts/gic/lpi", "public_include": "interrupts/gic/lpi/include"},
    "its": {"dir": "interrupts/gic/its", "public_include": "interrupts/gic/its/include"},
    "smmu": {"dir": "iommu/smmu", "public_include": None},
    "smmu-discovery": {"dir": "iommu/smmu/discovery", "public_include": "iommu/smmu/discovery/include"},
    "smmu-table": {"dir": "iommu/smmu/discovery/table", "public_include": "iommu/smmu/discovery/table/include"},
    "smmu-iort": {"dir": "iommu/smmu/discovery/iort", "public_include": None},
    "smmu-devicetree": {"dir": "iommu/smmu/discovery/devicetree", "public_include": None},
    "smmu-stage2": {"dir": "iommu/smmu/stage2", "public_include": "iommu/smmu/stage2/include"},
    "smmu-v3": {"dir": "iommu/smmu/v3", "public_include": "iommu/smmu/v3/include"},
    "smmu-mmu500": {"dir": "iommu/smmu/mmu500", "public_include": "iommu/smmu/mmu500/include"},
    "bcm2712": {"dir": "iommu/bcm2712", "public_include": None},
    "exceptions": {"dir": "exceptions", "public_include": None},
    "thread": {"dir": "thread", "public_include": None},
    "smp": {"dir": "smp", "public_include": None},
    "boot": {"dir": "boot", "public_include": None},
    "board-generic": {"dir": "boards/generic", "public_include": None},
    "board-rpi": {"dir": "boards/rpi", "public_include": None},
    "board-rpi-interrupts": {"dir": "boards/rpi/interrupts", "public_include": None},
}

FILES = {
    ("cpu", "mmio.h"): "cpu/include/arm64/mmio.h",
    ("platform", "gic-ids.h"): "platform/include/arm64/gic-ids.h",
    ("platform", "smmu.h"): "platform/include/arm64/smmu.h",
    ("psci", "psci.h"): "psci/include/arm64/psci.h",
    ("smmu-stage2", "stage2.h"): "iommu/smmu/stage2/include/arm64/stage2.h",
    ("smmu-stage2", "stage2-format.h"): "iommu/smmu/stage2/include/arm64/stage2-format.h",
}


def _require_module(module: str) -> dict[str, str | None]:
    if module not in MODULES:
        raise KeyError(f"Unknown aarch64 module: {module}")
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
        print(f"arm64_modules: {len(MODULES)} modules and {len(FILES)} file mappings verified")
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
