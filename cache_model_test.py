"""Check the CPU data cache contents model and uncached SHM storage.

Builds two host tests with the shared sanitizer flags of shm_device_test:
cache_model_test.c tests the model in cache_model.inc itself, and
uncached_allocation_test.c drives the real SHMCreateStorage, the SHM mapping
calls and the memory system calls with the model. It shows that reused pages
of uncached storage never show an earlier user's bytes, that every mapping of
such storage is uncached, and that ScMemoryAllocate refuses
MEMORY_UNCHACHEABLE.
With --mutation-check, mutated copies of the model, and of the production
sources that uncached storage depends on, must stop the tests at an assertion.
A mutation that survives, or fails in another way, fails the run.
"""
import argparse
from pathlib import Path
import shutil
import tempfile
from shm_device_test import run_host_test

ROOT = Path(__file__).resolve().parents[1]
MODEL = "testing/cache_model.inc"

MODEL_TEST = ("testing/cache_model_test.c",)
MODEL_TEST_HEADER = "arch/cache.h"

# run_host_test adds kernel/memory/shm/view.c and kernel/memory/space/mapping.c
# because the list names kernel/memory/shm/shm.c.
ALLOCATION_TEST = ("testing/uncached_allocation_test.c", "kernel/api/memory.c",
                   "kernel/memory/space/map.c", "kernel/memory/space/allocations.c",
                   "kernel/memory/space/unmap.c", "kernel/memory/shm/shm.c",
                   "librt/libds/list.c")
ALLOCATION_TEST_HEADER = "memoryspace.h"
# shm.c compares page counts of mixed signs. shm_memory_ownership_test passes
# the same flag for it.
ALLOCATION_TEST_FLAGS = ("-Wno-sign-compare",)

# Each mutation breaks one rule of the model. The name says which rule.
# Every entry replaces text that occurs exactly once in the model.
MUTATIONS = (
    ("a clean drops the line instead of keeping it clean",
     "                memcpy(ram, line->Data, CACHE_MODEL_LINE_SIZE);\n"
     "                line->State = CacheModelLineClean;",
     "                memcpy(ram, line->Data, CACHE_MODEL_LINE_SIZE);\n"
     "                line->State = CacheModelLineAbsent;"),
    ("a clean does not write the dirty line to RAM",
     "        case CacheModelLineCleanOperation: {\n"
     "            if (line->State == CacheModelLineDirty) {\n"
     "                memcpy(ram, line->Data, CACHE_MODEL_LINE_SIZE);",
     "        case CacheModelLineCleanOperation: {\n"
     "            if (line->State == CacheModelLineDirty) {\n"),
    ("an invalidate writes a dirty line to RAM",
     "        case CacheModelLineInvalidateOperation: {\n"
     "            line->State = CacheModelLineAbsent;\n"
     "        } break;\n\n"
     "        case CacheModelLineCleanInvalidateOperation:",
     "        case CacheModelLineInvalidateOperation:\n"
     "        case CacheModelLineCleanInvalidateOperation:"),
    ("an eviction or a clean and invalidate drops a dirty line without writing it to RAM",
     "            if (line->State == CacheModelLineDirty) {\n"
     "                memcpy(ram, line->Data, CACHE_MODEL_LINE_SIZE);\n"
     "            }\n"
     "            line->State = CacheModelLineAbsent;",
     "            line->State = CacheModelLineAbsent;"),
    ("a fill replaces a dirty line with RAM",
     "            if (line->State == CacheModelLineAbsent) {\n"
     "                memcpy(line->Data, ram, CACHE_MODEL_LINE_SIZE);",
     "            if (line->State != CacheModelLineClean) {\n"
     "                memcpy(line->Data, ram, CACHE_MODEL_LINE_SIZE);"),
    ("a fill writes a dirty line to RAM",
     "        case CacheModelLineFillOperation: {\n",
     "        case CacheModelLineFillOperation: {\n"
     "            if (line->State == CacheModelLineDirty) {\n"
     "                memcpy(ram, line->Data, CACHE_MODEL_LINE_SIZE);\n"
     "            }\n"),
    ("a non-cacheable CPU read looks up the cache",
     "    if (access == CacheModelAccessCacheable && line->State != CacheModelLineAbsent) {",
     "    if (access != CacheModelAccessDevice && line->State != CacheModelLineAbsent) {"),
    ("a cacheable write goes straight to RAM",
     "    if (access != CacheModelAccessCacheable) {\n        page->Ram[offset] = value;",
     "    (void)access;\n    if (1) {\n        page->Ram[offset] = value;"),
    ("a non-cacheable write also changes the line",
     "    if (access != CacheModelAccessCacheable) {\n        page->Ram[offset] = value;\n        return;",
     "    if (access != CacheModelAccessCacheable) {\n        page->Ram[offset] = value;\n"
     "        if (line->State != CacheModelLineAbsent) {\n"
     "            line->Data[offset % CACHE_MODEL_LINE_SIZE] = value;\n"
     "        }\n        return;"),
    ("maintenance skips a line the range covers only in part",
     "    address = physical & ~(uintptr_t)(CACHE_MODEL_LINE_SIZE - 1);\n"
     "    end = physical + length;\n"
     "    for (; address < end; address += CACHE_MODEL_LINE_SIZE) {\n"
     "        page = __CacheModelFindPage(address);\n"
     "        if (page == NULL) {\n"
     "            continue;\n"
     "        }\n"
     "        __CacheModelLineApply(",
     "    address = (physical + CACHE_MODEL_LINE_SIZE - 1) & ~(uintptr_t)(CACHE_MODEL_LINE_SIZE - 1);\n"
     "    end = physical + length;\n"
     "    for (; address < end; address += CACHE_MODEL_LINE_SIZE) {\n"
     "        page = __CacheModelFindPage(address);\n"
     "        if (page == NULL) {\n"
     "            continue;\n"
     "        }\n"
     "        __CacheModelLineApply("),
    ("writes through views are ignored",
     "                __CacheModelPoke(view->Page, offset, view->Access, view->Window[offset]);",
     "                (void)0;"),
    ("every write through a view is cacheable",
     "                __CacheModelPoke(view->Page, offset, view->Access, view->Window[offset]);",
     "                __CacheModelPoke(view->Page, offset, CacheModelAccessCacheable, view->Window[offset]);"),
    ("views are not refreshed after a model call",
     "            view->Snapshot[offset] = __CacheModelPeek(view->Page, offset, view->Access);\n"
     "        }\n"
     "        memcpy(view->Window, view->Snapshot, CACHE_MODEL_PAGE_SIZE);",
     "            view->Snapshot[offset] = view->Window[offset];\n"
     "        }"),
    ("the random schedule never evicts",
     "(value & 0x100) ? CacheModelLineEvictOperation : CacheModelLineFillOperation",
     "CacheModelLineFillOperation"),
    ("the random schedule never fills",
     "(value & 0x100) ? CacheModelLineEvictOperation : CacheModelLineFillOperation",
     "CacheModelLineEvictOperation"),
    ("a cacheable write to an absent line does not fill it from RAM first",
     "        memcpy(line->Data, &page->Ram[lineStart], CACHE_MODEL_LINE_SIZE);",
     "        memset(line->Data, 0, CACHE_MODEL_LINE_SIZE);\n        (void)lineStart;"),
    ("an eviction keeps a clean line",
     "        case CacheModelLineCleanInvalidateOperation:\n"
     "        case CacheModelLineEvictOperation: {\n",
     "        case CacheModelLineEvictOperation:\n"
     "            if (line->State == CacheModelLineClean) {\n"
     "                break;\n"
     "            }\n"
     "            __attribute__((fallthrough));\n"
     "        case CacheModelLineCleanInvalidateOperation: {\n"),
    ("evicting everything covers only the first page",
     "    for (int i = 0; i < g_cacheModelPageCount; i++) {\n"
     "        for (int line = 0; line < CACHE_MODEL_LINES_PER_PAGE; line++) {\n"
     "            __CacheModelLineApply(&g_cacheModelPages[i], line, CacheModelLineEvictOperation);",
     "    for (int i = 0; i < 1; i++) {\n"
     "        for (int line = 0; line < CACHE_MODEL_LINES_PER_PAGE; line++) {\n"
     "            __CacheModelLineApply(&g_cacheModelPages[i], line, CacheModelLineEvictOperation);"),
    ("filling everything covers only the first page",
     "    for (int i = 0; i < g_cacheModelPageCount; i++) {\n"
     "        for (int line = 0; line < CACHE_MODEL_LINES_PER_PAGE; line++) {\n"
     "            __CacheModelLineApply(&g_cacheModelPages[i], line, CacheModelLineFillOperation);",
     "    for (int i = 0; i < 1; i++) {\n"
     "        for (int line = 0; line < CACHE_MODEL_LINES_PER_PAGE; line++) {\n"
     "            __CacheModelLineApply(&g_cacheModelPages[i], line, CacheModelLineFillOperation);"),
    ("the random schedule ignores its seed",
     "    g_cacheModelRandom = seed;",
     "    g_cacheModelRandom = 7;"),
)

# Mutations that the uncached storage test must also reject, because its
# result depends on the rule they break.
ALLOCATION_MUTATIONS = (
    "an eviction or a clean and invalidate drops a dirty line without writing it to RAM",
    "a cacheable write goes straight to RAM",
    "writes through views are ignored",
)


# Each mutation breaks one rule of uncached storage in a production source. The
# name says which rule. Every replacement text occurs exactly once in its file.
PRODUCTION_MUTATIONS = (
    ("handover removed", "kernel/memory/shm/shm.c",
     (("        __CleanInvalidatePages(buffer);\n        flags |= MAPPING_NOCACHE;",
       "        flags |= MAPPING_NOCACHE;"),)),
    ("handover after the zeroing", "kernel/memory/shm/shm.c",
     (("        __CleanInvalidatePages(buffer);\n        flags |= MAPPING_NOCACHE;",
       "        flags |= MAPPING_NOCACHE;"),
      ("    TRACE(\"SHMCreateStorage: published",
       "    if (cpuCache == SHMCpuCacheUncached) {\n"
       "        __CleanInvalidatePages(buffer);\n"
       "    }\n"
       "    TRACE(\"SHMCreateStorage: published"))),
    ("cached creator mapping", "kernel/memory/shm/shm.c",
     (("        __CleanInvalidatePages(buffer);\n        flags |= MAPPING_NOCACHE;",
       "        __CleanInvalidatePages(buffer);"),)),
    ("release without cache work", "kernel/memory/shm/shm.c",
     (("        if (shmBuffer->CpuCache == SHMCpuCacheUncached) {\n"
       "            __CleanInvalidatePages(shmBuffer);\n"
       "        }\n",
       ""),)),
    ("release cache work after the pages are freed", "kernel/memory/shm/shm.c",
     (("        if (shmBuffer->CpuCache == SHMCpuCacheUncached) {\n"
       "            __CleanInvalidatePages(shmBuffer);\n"
       "        }\n"
       "        FreePhysicalMemory(shmBuffer->PageCount, &shmBuffer->Pages[0]);",
       "        FreePhysicalMemory(shmBuffer->PageCount, &shmBuffer->Pages[0]);\n"
       "        if (shmBuffer->CpuCache == SHMCpuCacheUncached) {\n"
       "            __CleanInvalidatePages(shmBuffer);\n"
       "        }"),)),
    ("lazy commit allowed", "kernel/memory/shm/shm.c",
     (("    if (SHMBufferUncached(buffer)) {\n        ERROR(\"__AllocateSHMPage:",
       "    if (false) {\n        ERROR(\"__AllocateSHMPage:"),)),
    ("views ignore the buffer's policy", "kernel/memory/shm/backing.c",
     (("    if (buffer->CpuCache == SHMCpuCacheUncached) {\n        return true;",
       "    if (false) {\n        return true;"),)),
    ("pages of a failed creation given back by the mapping and by the buffer", "kernel/memory/space/map.c",
     (("            memset(&options->Pages[0], 0, (size_t)pageCount * sizeof(paddr_t));\n", ""),)),
    ("clone left cacheable", "kernel/memory/space/map.c",
     (("        cloneFlags = (memoryFlags & ~__MEMORY_TYPE_FLAGS) | sourceTypeFlags;",
       "        cloneFlags = memoryFlags;"),)),
    ("clone accepts mixed memory types", "kernel/memory/space/map.c",
     (("        } else if ((attributes & __MEMORY_TYPE_FLAGS) != typeFlags) {",
       "        } else if (false) {"),)),
    ("clone drops the device type", "kernel/memory/space/map.c",
     (("        cloneFlags = (memoryFlags & ~__MEMORY_TYPE_FLAGS) | sourceTypeFlags;",
       "        cloneFlags = (memoryFlags & ~__MEMORY_TYPE_FLAGS) | (sourceTypeFlags & MAPPING_NOCACHE);"),)),
    ("the flag accepted again", "kernel/api/memory.c",
     (("    if (flags & MEMORY_UNCHACHEABLE) {\n        WARNING(",
       "    if (false) {\n        WARNING("),)),
)

# run_host_test adds these for the unchanged path of shm.c. A mutant build
# names its copies, so it lists them itself.
SHM_COMPANIONS = ("kernel/memory/shm/backing.c", "kernel/memory/shm/mapping.c",
                  "kernel/memory/shm/ipc.c", "kernel/memory/shm/view.c",
                  "kernel/memory/space/mapping.c")


def _run_mutant(directory, name, old, new, sources, header, flags=()):
    original = (ROOT / MODEL).read_text()
    assert original.count(old) == 1, name
    mutant = Path(directory) / "cache_model_mutant.inc"
    mutant.write_text(original.replace(old, new))
    run_host_test("cache-model-mutant", header, sources,
                  ['-DCACHE_MODEL_SOURCE="' + str(mutant) + '"', *flags], mutation=name)


def _run_production_mutant(directory, name, path, replacements):
    # The mutated file includes its neighbours by relative paths, so the whole
    # memory tree is copied and the build uses the copies of all its files.
    copy = Path(directory) / name.replace(" ", "-")
    shutil.copytree(ROOT / "kernel/memory", copy / "kernel/memory")
    target = copy / path
    if not target.exists():
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / path, target)
    source = target.read_text()
    for old, new in replacements:
        assert source.count(old) == 1, (name, old)
        source = source.replace(old, new)
    target.write_text(source)
    sources = []
    for item in ALLOCATION_TEST + SHM_COMPANIONS:
        if item.startswith("kernel/memory/") or item == path:
            sources.append(str(copy / item))
        else:
            sources.append(item)
    run_host_test("uncached-storage-mutant", ALLOCATION_TEST_HEADER, tuple(sources),
                  ALLOCATION_TEST_FLAGS, mutation=name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    run_host_test("cache-model-test", MODEL_TEST_HEADER, MODEL_TEST)
    run_host_test("uncached-allocation-test", ALLOCATION_TEST_HEADER, ALLOCATION_TEST, ALLOCATION_TEST_FLAGS)
    if not args.mutation_check:
        return

    names = [name for name, _, _ in MUTATIONS]
    assert all(name in names for name in ALLOCATION_MUTATIONS)
    with tempfile.TemporaryDirectory(prefix="vali-cache-model-mutation-") as directory:
        for name, old, new in MUTATIONS:
            _run_mutant(directory, name, old, new, MODEL_TEST, MODEL_TEST_HEADER)
            print("Rejected mutation:", name, flush=True)
            if name in ALLOCATION_MUTATIONS:
                _run_mutant(directory, name, old, new, ALLOCATION_TEST, ALLOCATION_TEST_HEADER,
                            ALLOCATION_TEST_FLAGS)
                print("Rejected mutation in the reuse test:", name, flush=True)
        for name, path, replacements in PRODUCTION_MUTATIONS:
            _run_production_mutant(directory, name, path, replacements)
            print("Rejected production mutation:", name, flush=True)


if __name__ == "__main__":
    main()
