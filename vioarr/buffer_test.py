"""Check the regions and the client buffers of the Vioarr server on a Linux host.

The regions, the buffers and the pools of Vali of the Vioarr checkout are built with buffer_test.c,
which stands in for shared memory. token_host.h has the
grant tokens of the kernel. Each case is a run of
its own with AddressSanitizer and UndefinedBehaviorSanitizer.

--mutation-check also puts one fault at a time into copies of the files and checks that the
expected case fails, with the text of the check that must find it. A build that fails or a case that
hangs stops the runner and never counts as a found fault.

The Vioarr checkout is only read. The runner stops if one of its files changes while it runs.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

import contract

ROOT = Path(__file__).resolve().parents[2]
TEST = Path(__file__).resolve().parent / "buffer_test.c"

REGION = "core/engine/vioarr_region.c"
BUFFER = "core/engine/vioarr_buffer.c"
POOL = "core/engine/memory/vioarr_ram_vali.c"
QUOTA = "core/engine/memory/vioarr_memory_quota.c"
BUILT = (REGION, BUFFER, POOL, QUOTA)

FLAGS = ["-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-fms-extensions",
         "-pthread", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]

# Far above what a case or a compiler needs. It only ends a run that hangs.
HANG_SECONDS = 300

# What is wrong, the file, its text, the changed text, the case that must fail, and a pattern for
# its line. The text must be in the file exactly once.
MUTATIONS = (
    # regions
    ("empty region counts", REGION, "    if (region->width > 0 && region->height > 0) {\n        __merge",
     "    if (1) {\n        __merge", "region-union", r"one far from the corner"),
    ("last rectangle only", REGION, "    if (region->width > 0 && region->height > 0) {\n        __merge",
     "    if (0) {\n        __merge", "region-union", r"apart"),
    ("larger size in place of the union", REGION, "    if (other > end) {\n        end = other;\n    }\n",
     "    if (other > first && otherLength > *length) {\n        end = first + otherLength;\n    }\n", "region-union",
     r"to the right and below|apart"),
    ("end of the other range not used", REGION, "    if (other > end) {", "    if (other > end && end > INT_MAX) {", "region-union",
     r"apart"),
    ("start of the other range not used", REGION, "*start < otherStart ? *start : otherStart;",
     "*start < otherStart ? *start : *start;", "region-union", r"to the right and below"),
    ("height from the width", REGION, "__merge_range(&y, &height, region->y, region->height);",
     "__merge_range(&y, &height, region->y, region->width);", "region-union", r"wider and less high|the region is"),
    ("only x is merged", REGION, "        __merge_range(&y, &height, region->y, region->height);\n", "", "region-model",
     r"three rectangles"),
    ("rectangle without a width counts", REGION, "    if (width <= 0 || height <= 0) {\n        return;",
     "    if (height <= 0) {\n        return;", "region-union", r"nothing wide"),
    ("rectangle without a height counts", REGION, "    if (width <= 0 || height <= 0) {\n        return;",
     "    if (width <= 0) {\n        return;", "region-union", r"nothing high"),
    ("end not cut", REGION, "    __cut_range(&x, &width);\n", "", "region-union", r"past the last position"),
    ("lower end not cut", REGION, "    __cut_range(&y, &height);\n", "", "region-union", r"below the last position"),
    ("end calculated with too few bits", REGION, "    int64_t end = (int64_t)*start + *length;\n",
     "    int64_t end = *start + *length;\n", "region-union", r"signed integer overflow"),
    ("size not cut", REGION, "    *length = end - first > INT_MAX ? INT_MAX : (int)(end - first);",
     "    *length = (int)(end - first);", "region-union", r"over all positions"),
    ("sum of positions not cut", REGION, "    if (sum > INT_MAX) {\n        return INT_MAX;\n    }\n", "",
     "region-limits", r"== INT_MAX"),
    ("end of a region overflows", REGION, "        x < (int64_t)region->x + region->width &&",
     "        x < region->x + region->width &&", "region-limits", r"signed integer overflow"),
    ("overlap calculated with too few bits", REGION, "region1->x < (int64_t)region2->x + region2->width",
     "region1->x < region2->x + region2->width", "region-limits", r"signed integer overflow"),
    ("regions that touch overlap", REGION, "region2->y < (int64_t)region1->y + region1->height",
     "region2->y <= (int64_t)region1->y + region1->height", "region-limits", r"!vioarr_region_intersects"),
    # the description of a buffer
    ("width not checked", BUFFER, "    if (width <= 0 || height <= 0) {", "    if (height <= 0) {", "buffer-refused",
     r"no width was accepted"),
    ("width of 0 accepted", BUFFER, "    if (width <= 0 ||", "    if (width < 0 ||", "buffer-refused",
     r"no width was accepted"),
    ("height not checked", BUFFER, "    if (width <= 0 || height <= 0) {", "    if (width <= 0) {", "buffer-refused",
     r"no height was accepted"),
    ("height of 0 accepted", BUFFER, "height <= 0) {", "height < 0) {", "buffer-refused", r"no height was accepted"),
    ("stride below the width", BUFFER, " || stride / BYTES_PER_PIXEL < width) {", ") {", "buffer-refused",
     r"a stride below the width was accepted"),
    ("stride equal to the width refused", BUFFER, "stride / BYTES_PER_PIXEL < width) {",
     "stride / BYTES_PER_PIXEL <= width) {", "buffer-accepted", r"one pixel was refused"),
    ("part of a pixel accepted", BUFFER, "stride % BYTES_PER_PIXEL != 0 || ", "", "buffer-refused",
     r"a stride of a part of a pixel was accepted"),
    ("any format accepted", BUFFER, "        default:\n            return 0;", "        default:\n            return 1;",
     "buffer-refused", r"a format behind the list was accepted"),
    ("a format missing", BUFFER, "        case WM_PIXEL_FORMAT_X8B8G8R8:\n", "", "buffer-accepted",
     r"the fourth format was refused"),
    ("size with 32 bits", BUFFER, "    size = ((uint64_t)height - 1) * (uint64_t)stride + (uint64_t)width * "
     "BYTES_PER_PIXEL;", "    size = ((uint32_t)height - 1) * (uint32_t)stride + (uint32_t)width * BYTES_PER_PIXEL;",
     "buffer-refused", r"overflows 32 bits"),
    ("last row not counted", BUFFER, " + (uint64_t)width * BYTES_PER_PIXEL;", ";", "buffer-refused",
     r"one row too many|past the end"),
    ("gap of the last row counted", BUFFER, "((uint64_t)height - 1) * (uint64_t)stride + (uint64_t)width * "
     "BYTES_PER_PIXEL;", "(uint64_t)height * (uint64_t)stride;", "buffer-accepted",
     r"a last row without its gap was refused"),
    ("picture outside the pool", BUFFER, "poolIndex, size);", "poolIndex, 1);", "buffer-refused",
     r"past the end was accepted|was accepted"),
    ("stride not kept", BUFFER, "    buffer->stride     = stride;\n", "    buffer->stride     = width * 4;\n",
     "buffer-accepted", r"vioarr_buffer_stride"),
    ("format not kept", BUFFER, "    buffer->format     = format;\n",
     "    buffer->format     = WM_PIXEL_FORMAT_A8R8G8B8;\n", "buffer-accepted", r"vioarr_buffer_format"),
    ("refusal not logged", BUFFER, "        vioarr_utils_error(VISTR(\"[vioarr_buffer_create] a picture at %i is not "
     "inside its pool\"), poolIndex);\n", "", "buffer-refused", r"gave 0 lines"),
    ("refused buffer kept", BUFFER, "poolIndex);\n        free(buffer);\n", "poolIndex);\n", "buffer-refused",
     r"LeakSanitizer"),
    # the pool
    ("sum overflows", POOL, "(size_t)index > length || size > length - (size_t)index) {",
     "(size_t)index + size > length) {", "pool-data", r"SIZE_MAX"),
    ("start behind the end", POOL, "(size_t)index > length || size", "size", "pool-data", r"INT_MAX, 0"),
    ("negative start accepted", POOL, "    if (index < 0 || (size_t)index > length || size > length - (size_t)index) {",
     "    if (index > (int)length || (int64_t)size > (int64_t)length - index) {", "buffer-refused",
     r"a negative start was accepted"),
    ("writes allowed", POOL, "token.Options.Scope != GrantTokenScopeRead || ", "", "pool-token",
     r"a token that allows writes gave"),
    ("many uses allowed", POOL, " || token.Options.Flags != GrantTokenFlagsSingleUse", "", "pool-token",
     r"a token for many uses gave"),
    ("mapped for writing", POOL, "SHM_ACCESS_READ | SHM_ACCESS_COMMIT", "SHM_ACCESS_READ | SHM_ACCESS_WRITE | "
     "SHM_ACCESS_COMMIT", "pool-token", r"vioarr_memory_create_pool\(&token, NULL, &pool\) == 0"),
    ("pages without memory", POOL, "SHM_ACCESS_READ | SHM_ACCESS_COMMIT", "SHM_ACCESS_READ", "pool-token",
     r"flags & SHM_ACCESS_COMMIT"),
    ("attachment kept after a failure", POOL, "status);\n        __release_attachment(&pool->attachment);\n",
     "status);\n", "pool-token", r"left 1 attachments|LeakSanitizer"),
    ("error of the attachment hidden", POOL, "failed to attach to the memory of a token, status %u\"), status);\n"
     "        __free_pool(pool);\n        return OsErrToErrNoCode(status);", "failed to attach to the memory of a token, status %u\"),"
     " status);\n        __free_pool(pool);\n        return EIO;", "pool-token",
     r"a used token gave the error"),
    ("buffer does not hold its pool", BUFFER, "    vioarr_memory_pool_acquire(pool);\n", "", "pool-is-held",
     r"Sanitizer|g_attachments == 1"),
    ("pool kept by a buffer", BUFFER, "        vioarr_memory_destroy_pool(buffer->pool);\n", "", "pool-is-held",
     r"g_attachments == 0"),
    ("released after the first of two uses", BUFFER, "    if (buffer->uses == 0 && buffer->state == BUFFER_LIVE) {",
     "    if (buffer->state == BUFFER_LIVE) {", "pool-is-held", r"g_releases == 0"),
    ("release of a buffer that is gone", BUFFER, "    if (buffer->uses == 0 && buffer->state == BUFFER_LIVE) {",
     "    if (buffer->uses == 0) {", "pool-is-held", r"g_releases == 1"),
    ("buffer freed while it is in use", BUFFER, "    if (buffer->state == BUFFER_DESTROYED && buffer->uses == 0) {",
     "    if (buffer->state == BUFFER_DESTROYED) {", "pool-is-held", r"Sanitizer|g_attachments == 1"),
    ("buffer freed when the server is done", BUFFER, "    if (buffer->state == BUFFER_DESTROYED && buffer->uses == 0) {",
     "    if (buffer->uses == 0) {", "pool-is-held", r"Sanitizer|g_attachments == 1"),
)


def run(command, **options):
    """Runs a command of the build and stops with its output if it fails."""
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=HANG_SECONDS,
                            **options)
    if result.returncode != 0:
        sys.exit("%s failed:\n%s%s" % (Path(command[0]).name, result.stdout, result.stderr))


class Checkout:
    """The files that are built and their headers, as they were when the runner started."""

    def __init__(self, vioarr):
        self.root = vioarr
        names = list(BUILT) + [str(path.relative_to(vioarr)) for path in sorted((vioarr / "core").rglob("*.h"))]
        self.content = {name: (vioarr / name).read_text() for name in names}

    def require_unchanged(self):
        for name, content in self.content.items():
            if (self.root / name).read_text() != content:
                sys.exit("%s changed while the test ran. Start it again." % (self.root / name))


def build(checkout, generated, directory, changed=None):
    """Builds the test in a directory of its own. changed is a (file, text) that takes the place
    of a file of the checkout. Returns the program."""
    copy = directory / "vioarr"
    for name, content in checkout.content.items():
        path = copy / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(changed[1] if changed and changed[0] == name else content)
    flags = [os.environ.get("CC", "clang")] + FLAGS + [
        "-I", copy / "core/engine", "-isystem", generated, "-I", checkout.root / "libs/common/include/vioarr",
        "-I", checkout.root / "libs/common/include", "-I", ROOT / "librt/libgracht/include",
        "-idirafter", ROOT / "librt/libos/include", "-idirafter", ROOT / "librt/libc/include"]
    objects = []
    for source in [copy / name for name in BUILT] + [TEST]:
        objects.append(directory / (source.stem + ".o"))
        run(flags + ([] if source == TEST else ["-Dfprintf=server_log"]) + ["-c", source, "-o", objects[-1]])
    program = directory / "buffer_test"
    run(flags + objects + ["-o", program])
    return program


def execute(program, case):
    """Runs a case. One that hangs stops the runner."""
    environment = dict(os.environ, DEBUGINFOD_URLS="", ASAN_OPTIONS="detect_leaks=1:halt_on_error=1")
    try:
        return subprocess.run([str(program), case], capture_output=True, text=True, env=environment,
                              timeout=HANG_SECONDS)
    except subprocess.TimeoutExpired:
        sys.exit("The case %s hangs in %s" % (case, program))


def check_mutation(checkout, generated, directory, mutation):
    """Puts one fault into the copy. The expected case must fail with the expected text."""
    name, file, before, after, case, expected = mutation
    text = checkout.content[file]
    if text.count(before) != 1:
        sys.exit("Mutation '%s': its text is %d times in %s" % (name, text.count(before), file))
    result = execute(build(checkout, generated, directory, (file, text.replace(before, after))), case)
    output = result.stdout + result.stderr
    if result.returncode == 0 or not re.search(expected, output):
        sys.exit("Mutation was not detected: %s, expected %s in the case %s\n%s" % (name, expected, case, output))
    print("Rejected mutation: %s (%s)" % (name, case), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--vioarr", type=Path, default=ROOT.parent / "vioarr",
                        help="the Vioarr checkout, by default the directory next to this repository")
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    vioarr = args.vioarr.resolve()
    if not (vioarr / BUFFER).is_file():
        sys.exit("There is no %s. Name the Vioarr checkout with --vioarr." % (vioarr / BUFFER))
    checkout = Checkout(vioarr)

    with tempfile.TemporaryDirectory(prefix="vali-vioarr-buffer-") as name:
        root = Path(name)
        generated = root / "generated"
        generated.mkdir()
        contract.generate(vioarr, generated)
        contract.generate_vali_types(generated)

        program = build(checkout, generated, root / "unchanged")
        cases = subprocess.run([str(program)], capture_output=True, text=True, check=True,
                               timeout=HANG_SECONDS).stdout.split()
        for case in cases:
            result = execute(program, case)
            if result.returncode != 0:
                sys.exit("The case %s failed:\n%s%s" % (case, result.stdout, result.stderr))
        print("%d cases passed" % len(cases), flush=True)

        if args.mutation_check:
            for index, mutation in enumerate(MUTATIONS):
                check_mutation(checkout, generated, root / ("mutation-%d" % index), mutation)
            print("%d mutations rejected" % len(MUTATIONS))
        checkout.require_unchanged()


if __name__ == "__main__":
    main()
