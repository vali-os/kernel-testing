#!/usr/bin/env python3
"""Validate tools/check_arch_layout.py and Arm64Module.cmake against synthetic trees."""

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
CHECKER = ROOT / "tools/check_arch_layout.py"
ARM64_MODULE_CMAKE = ROOT / "kernel/arch/aarch64/Arm64Module.cmake"


def write_file(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")


def build_clean_tree(tree_root: Path) -> None:
    """Create a valid synthetic kernel/arch/aarch64 tree and CMake harness."""
    write_file(
        tree_root / "CMakeLists.txt",
        f"""cmake_minimum_required(VERSION 3.20)
project(arm64_layout_test LANGUAGES C)
macro(add_kernel_library)
    set(_srcs "${{ARGN}}")
    list(POP_FRONT _srcs)
    list(POP_FRONT _srcs)
    add_library(${{ARGV0}} STATIC ${{_srcs}})
endmacro()
add_subdirectory(kernel/arch/aarch64)
""",
    )

    arch = tree_root / "kernel/arch/aarch64"
    write_file(
        arch / "CMakeLists.txt",
        f"""include("{ARM64_MODULE_CMAKE.as_posix()}")
add_subdirectory(cpu)
add_subdirectory(platform)
add_subdirectory(interrupts)
add_subdirectory(iommu)
cmake_language(DEFER CALL _arm64_check_module_rules)
""",
    )

    write_file(
        arch / "cpu/CMakeLists.txt",
        "add_arm64_module(vali-arm64-cpu LAYER 1 SOURCES cpu.c)\n",
    )
    write_file(arch / "cpu/include/arm64/cpu.h", "#pragma once\n")
    write_file(arch / "cpu/local.h", "#pragma once\n")
    write_file(
        arch / "cpu/cpu.c",
        """/*
 * #include "../ignored-block.h"
 */
// #include "sub/ignored-line.h"
#include <arm64/cpu.h>
#include "local.h"
int arm64_cpu_stub(void) { return 0; }
""",
    )

    write_file(
        arch / "platform/CMakeLists.txt",
        "add_arm64_module(vali-arm64-platform LAYER 2 SOURCES platform.c DEPENDS vali-arm64-cpu)\n",
    )
    write_file(arch / "platform/include/arm64/platform.h", "#pragma once\n")
    write_file(
        arch / "platform/platform.c",
        "#include <arm64/cpu.h>\n#include <arm64/platform.h>\nint arm64_platform_stub(void) { return 0; }\n",
    )

    write_file(
        arch / "interrupts/CMakeLists.txt",
        """add_arm64_module(vali-arm64-interrupts LAYER 6
    SOURCES interrupts.c
    DEPENDS vali-arm64-cpu vali-arm64-platform vali-arm64-gic)
add_subdirectory(gic)
""",
    )
    write_file(arch / "interrupts/include/arm64/interrupts.h", "#pragma once\n")
    write_file(
        arch / "interrupts/interrupts.c",
        "#include <arm64/gic.h>\nint arm64_interrupts_stub(void) { return 0; }\n",
    )

    write_file(
        arch / "interrupts/gic/CMakeLists.txt",
        """add_arm64_module(vali-arm64-gic LAYER 6
    SOURCES gic.c
    DEPENDS vali-arm64-cpu vali-arm64-platform)
add_subdirectory(lpi)
add_subdirectory(its)
""",
    )
    write_file(arch / "interrupts/gic/include/arm64/gic.h", "#pragma once\n")
    write_file(
        arch / "interrupts/gic/gic.c",
        "#include <arm64/gic.h>\nint arm64_gic_stub(void) { return 0; }\n",
    )

    write_file(
        arch / "interrupts/gic/lpi/CMakeLists.txt",
        """add_arm64_module(vali-arm64-gic-lpi LAYER 6 SHARED
    SOURCES lpi.c
    DEPENDS vali-arm64-cpu)
""",
    )
    write_file(arch / "interrupts/gic/lpi/include/arm64/lpi.h", "#pragma once\n")
    write_file(
        arch / "interrupts/gic/lpi/lpi.c",
        "#include <arm64/lpi.h>\nint arm64_lpi_stub(void) { return 0; }\n",
    )

    write_file(
        arch / "interrupts/gic/its/CMakeLists.txt",
        """add_arm64_module(vali-arm64-its LAYER 6
    SOURCES its.c
    DEPENDS vali-arm64-cpu vali-arm64-gic-lpi)
""",
    )
    write_file(arch / "interrupts/gic/its/include/arm64/its.h", "#pragma once\n")
    write_file(
        arch / "interrupts/gic/its/its.c",
        "#include <arm64/lpi.h>\n#include <arm64/its.h>\nint arm64_its_stub(void) { return 0; }\n",
    )

    write_file(arch / "iommu/CMakeLists.txt", "add_subdirectory(smmu)\n")
    write_file(
        arch / "iommu/smmu/CMakeLists.txt",
        """add_arm64_module(vali-arm64-smmu LAYER 6
    SOURCES smmu.c
    DEPENDS vali-arm64-cpu vali-arm64-platform)
""",
    )
    write_file(arch / "iommu/smmu/include/arm64/smmu.h", "#pragma once\n")
    write_file(
        arch / "iommu/smmu/smmu.c",
        "#include <arm64/smmu.h>\nint arm64_smmu_stub(void) { return 0; }\n",
    )

    write_file(
        tree_root / "kernel/include/interrupts/controller.h",
        "#pragma once\n",
    )
    write_file(
        tree_root / "kernel/interrupts/controller/controller.c",
        "#include <interrupts/controller.h>\nint ic_stub(void) { return 0; }\n",
    )
    write_file(
        tree_root / "kernel/interrupts/core/internal.h",
        "#pragma once\n",
    )
    write_file(
        tree_root / "kernel/interrupts/core/table.c",
        '#include "internal.h"\nint table_stub(void) { return 0; }\n',
    )
    write_file(
        tree_root / "kernel/arch/x86/interrupts/lock/lock.c",
        "#include <x86/interrupt_lock.h>\nint lock_stub(void) { return 0; }\n",
    )
    write_file(
        tree_root / "kernel/arch/x86/interrupts/pic/pic.c",
        "#include <x86/interrupt_lock.h>\nint pic_stub(void) { return 0; }\n",
    )
    write_file(
        tree_root / "kernel/arch/x86/interrupts/apic/apichelpers.c",
        "#include <arch/x86/apic.h>\nint apic_stub(void) { return 0; }\n",
    )
    write_file(
        tree_root / "kernel/interrupts/resources/resources.c",
        "#include <interrupts_resources/resources.h>\nint res_stub(void) { return 0; }\n",
    )
    write_file(
        tree_root / "kernel/interrupts/chain/chain.c",
        "#include <interrupts_chain/chain.h>\nint chain_stub(void) { return 0; }\n",
    )


def run_python_checker(tree_root: Path, *extra_args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(CHECKER), *extra_args, "--root", str(tree_root)],
        capture_output=True,
        text=True,
    )


def run_cmake_configure(tree_root: Path) -> subprocess.CompletedProcess[str]:
    build_dir = tree_root / "build"
    return subprocess.run(
        [
            "cmake",
            "-S",
            str(tree_root),
            "-B",
            str(build_dir),
        ],
        capture_output=True,
        text=True,
    )


def mutate_dotdot_include(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/aarch64/platform/platform.c",
        '#include "../cpu/local.h"\nint arm64_platform_stub(void) { return 0; }\n',
    )


def mutate_slash_include(tree_root: Path) -> None:
    write_file(tree_root / "kernel/arch/aarch64/cpu/sub/bad.h", "#pragma once\n")
    write_file(
        tree_root / "kernel/arch/aarch64/cpu/cpu.c",
        '#include "sub/bad.h"\nint arm64_cpu_stub(void) { return 0; }\n',
    )


def mutate_missing_cmakelists(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/aarch64/orphan/orphan.c",
        "int arm64_orphan(void) { return 0; }\n",
    )


def mutate_cmake_source_outside(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/aarch64/cpu/sub/bad.c",
        "int arm64_bad(void) { return 0; }\n",
    )
    write_file(
        tree_root / "kernel/arch/aarch64/cpu/CMakeLists.txt",
        "add_arm64_module(vali-arm64-cpu LAYER 1 SOURCES cpu.c sub/bad.c)\n",
    )


def mutate_duplicate_public_header(tree_root: Path) -> None:
    write_file(tree_root / "kernel/arch/aarch64/platform/include/arm64/dup.h", "#pragma once\n")
    write_file(tree_root / "kernel/arch/aarch64/cpu/include/arm64/dup.h", "#pragma once\n")


def mutate_nested_public_header(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/aarch64/cpu/include/arm64/nested/bad.h",
        "#pragma once\n",
    )


def mutate_higher_layer_dep(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/aarch64/cpu/CMakeLists.txt",
        "add_arm64_module(vali-arm64-cpu LAYER 1 SOURCES cpu.c DEPENDS vali-arm64-platform)\n",
    )


def mutate_child_to_parent_dep(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/aarch64/interrupts/gic/CMakeLists.txt",
        """add_arm64_module(vali-arm64-gic LAYER 6
    SOURCES gic.c
    DEPENDS vali-arm64-cpu vali-arm64-interrupts)
add_subdirectory(lpi)
add_subdirectory(its)
""",
    )


def mutate_non_shared_sibling_dep(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/aarch64/interrupts/gic/lpi/CMakeLists.txt",
        """add_arm64_module(vali-arm64-gic-lpi LAYER 6 SHARED
    SOURCES lpi.c
    DEPENDS vali-arm64-cpu vali-arm64-its)
""",
    )


def mutate_shared_outside_subtree(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/aarch64/iommu/smmu/CMakeLists.txt",
        """add_arm64_module(vali-arm64-smmu LAYER 6
    SOURCES smmu.c
    DEPENDS vali-arm64-cpu vali-arm64-platform vali-arm64-gic-lpi)
""",
    )


def mutate_shared_cycle(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/aarch64/interrupts/gic/lpi/CMakeLists.txt",
        """add_arm64_module(vali-arm64-gic-lpi LAYER 6 SHARED
    SOURCES lpi.c
    DEPENDS vali-arm64-cpu vali-arm64-its)
""",
    )
    write_file(
        tree_root / "kernel/arch/aarch64/interrupts/gic/its/CMakeLists.txt",
        """add_arm64_module(vali-arm64-its LAYER 6 SHARED
    SOURCES its.c
    DEPENDS vali-arm64-cpu vali-arm64-gic-lpi)
""",
    )


def mutate_interrupts_core_dotdot(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/interrupts/core/table.c",
        '#include "../controller/controller.h"\nint table_stub(void) { return 0; }\n',
    )


def mutate_x86_pic_includes_apic(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/x86/interrupts/pic/pic.c",
        "#include <arch/x86/apic.h>\nint pic_stub(void) { return 0; }\n",
    )


def mutate_x86_apic_includes_pic(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/x86/interrupts/apic/apichelpers.c",
        "#include <arch/x86/pic.h>\nint apic_stub(void) { return 0; }\n",
    )


def mutate_controller_includes_core(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/interrupts/controller/controller.c",
        "#include <interrupts_core/core.h>\nint ic_stub(void) { return 0; }\n",
    )


def mutate_core_includes_group(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/interrupts/core/table.c",
        "#include <interrupts/group.h>\nint table_stub(void) { return 0; }\n",
    )


def mutate_x86_lock_includes_apic(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/x86/interrupts/lock/lock.c",
        "#include <arch/x86/apic.h>\nint lock_stub(void) { return 0; }\n",
    )


def mutate_x86_pic_includes_interrupts(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/x86/interrupts/pic/pic.c",
        "#include <arch/x86/interrupts.h>\nint pic_stub(void) { return 0; }\n",
    )


def mutate_x86_apic_includes_pic_driver(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/arch/x86/interrupts/apic/apichelpers.c",
        "#include <x86/pic_driver.h>\nint apic_stub(void) { return 0; }\n",
    )


def mutate_resources_includes_core(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/interrupts/resources/resources.c",
        "#include <interrupts_core/core.h>\nint res_stub(void) { return 0; }\n",
    )


def mutate_controller_includes_resources(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/interrupts/controller/controller.c",
        "#include <interrupts_resources/resources.h>\nint ic_stub(void) { return 0; }\n",
    )


def mutate_chain_includes_interrupts(tree_root: Path) -> None:
    write_file(
        tree_root / "kernel/interrupts/chain/chain.c",
        "#include <interrupts/interrupts.h>\nint chain_stub(void) { return 0; }\n",
    )


MUTATIONS = [
    ("quoted-include-dotdot", mutate_dotdot_include, False),
    ("quoted-include-slash", mutate_slash_include, False),
    ("missing-cmakelists", mutate_missing_cmakelists, False),
    ("cmake-source-outside", mutate_cmake_source_outside, False),
    ("duplicate-public-header", mutate_duplicate_public_header, False),
    ("nested-public-header", mutate_nested_public_header, False),
    ("higher-layer-dependency", mutate_higher_layer_dep, True),
    ("child-depends-on-parent", mutate_child_to_parent_dep, True),
    ("non-shared-sibling-dependency", mutate_non_shared_sibling_dep, True),
    ("shared-outside-parent-subtree", mutate_shared_outside_subtree, True),
    ("shared-sibling-cycle", mutate_shared_cycle, True),
    ("interrupts-core-dotdot", mutate_interrupts_core_dotdot, False),
    ("x86-pic-includes-apic", mutate_x86_pic_includes_apic, False),
    ("x86-apic-includes-pic", mutate_x86_apic_includes_pic, False),
    ("controller-includes-core", mutate_controller_includes_core, False),
    ("core-includes-group", mutate_core_includes_group, False),
    ("x86-lock-includes-apic", mutate_x86_lock_includes_apic, False),
    ("x86-pic-includes-x86-interrupts", mutate_x86_pic_includes_interrupts, False),
    ("x86-apic-includes-pic-driver", mutate_x86_apic_includes_pic_driver, False),
    ("resources-includes-core", mutate_resources_includes_core, False),
    ("controller-includes-resources", mutate_controller_includes_resources, False),
    ("chain-includes-interrupts", mutate_chain_includes_interrupts, False),
]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="vali-arch-layout-") as temp_dir:
        base_tree = Path(temp_dir) / "clean"
        build_clean_tree(base_tree)

        clean_py = run_python_checker(base_tree)
        if clean_py.returncode != 0:
            raise AssertionError(f"Clean Python check failed:\n{clean_py.stdout}\n{clean_py.stderr}")

        clean_cmake = run_cmake_configure(base_tree)
        if clean_cmake.returncode != 0:
            raise AssertionError(
                f"Clean CMake configure failed:\n{clean_cmake.stdout}\n{clean_cmake.stderr}"
            )

        if args.mutation_check:
            for name, mutator, check_cmake in MUTATIONS:
                mutant_tree = Path(temp_dir) / f"mutant-{name}"
                shutil.copytree(base_tree, mutant_tree, ignore=shutil.ignore_patterns("build"))
                mutator(mutant_tree)

                py_res = run_python_checker(mutant_tree)
                if py_res.returncode == 0:
                    raise AssertionError(f"Mutation {name} unexpectedly passed Python checker")

                py_check_res = run_python_checker(mutant_tree, "--check")
                if py_check_res.returncode == 0:
                    raise AssertionError(f"Mutation {name} unexpectedly passed Python --check")

                if check_cmake:
                    cmake_res = run_cmake_configure(mutant_tree)
                    if cmake_res.returncode == 0:
                        raise AssertionError(f"Mutation {name} unexpectedly passed CMake configure")

        print(
            f"arch_layout_test: clean check passed"
            + (f" and {len(MUTATIONS)} mutations rejected" if args.mutation_check else "")
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
