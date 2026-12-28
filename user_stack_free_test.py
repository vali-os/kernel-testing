"""Check how memory of a process is freed, a stack from MEMORY_STACK included.

Builds user_stack_free_test.c with the real memory system calls, memory space
code and page fault handler, and with the shared sanitizer flags of
shm_device_test.
With --mutation-check, mutated copies of the production sources must stop the
test at an assertion. A mutation that survives, or fails in another way, fails
the run.
"""
import argparse
from pathlib import Path
import shutil
import tempfile
from shm_device_test import run_host_test

ROOT = Path(__file__).resolve().parents[1]
HEADER = "memoryspace.h"
SOURCES = ("testing/user_stack_free_test.c", "kernel/api/memory.c", "kernel/debug.c",
           "kernel/memory/space/map.c", "kernel/memory/space/mapping.c",
           "kernel/memory/space/allocations.c", "kernel/memory/space/unmap.c",
           "kernel/memory/space/usercopy.c", "kernel/memory/space/utils.c",
           "librt/libds/list.c")

# debug.c gets these from the kernel's own C library headers. The panic code in
# it prints int and handle values with the native integer formats. The context
# of a fault is only used for tracing.
FLAGS = ("-include", "stdarg.h", '-DPRIuIN="zu"', '-DPRIiIN="zi"', "-Wno-format",
         "-Wno-unused-parameter",
         # The test replaces the copies to user memory.
         "-Wl,--wrap=MemorySpaceCopyToUser")

SYSCALLS = "kernel/api/memory.c"
ALLOCATIONS = "kernel/memory/space/allocations.c"
UNMAP = "kernel/memory/space/unmap.c"
USERCOPY = "kernel/memory/space/usercopy.c"
CHECK_PAGES = "    status = __ValidateUserCopyPages(space, address - offset, pageCount, toUser);\n"
PART_LIMIT = ("        if (count > __ATTRIBUTES_PER_PART) {\n"
              "            count = __ATTRIBUTES_PER_PART;\n"
              "        }\n")
GUARD_CHECK = "    if (bitmap_bits_clear_count(&allocation->Pages) == 1) {"
MARK_PAGES = "    bitmap_set(&allocation->Pages, (int)block, (int)count);\n"
REFUSAL = ("    if ((allocation->Flags & MAPPING_STACK) && address == allocation->Address) {\n"
           "        WARNING(\"MSAllocationFree: 0x%\" PRIxIN \" is the guard page of a stack\", address);\n"
           "        oserr = OS_EINVALPARAMS;\n"
           "        goto exit;\n"
           "    }\n")
RANGE_CHECK = "    if (!RangeContains(allocation->Address, allocation->Length, address, alignedLength)) {"
RANGE_REFUSAL = (RANGE_CHECK + "\n"
                 "        WARNING(\"MSAllocationFree: 0x%\" PRIxIN \", 0x%\" PRIxIN "
                 "\" bytes goes past the end of the allocation\",\n"
                 "                address, length);\n"
                 "        oserr = OS_EINVALPARAMS;\n"
                 "        goto exit;\n"
                 "    }\n")
LENGTH_REFUSAL = ("    if (length > SIZE_MAX - (pageSize - 1)) {\n"
                  "        return OS_EINVALPARAMS;\n"
                  "    }\n")
UNMAP_CALL = "    return MemorySpaceUnmap(GetCurrentMemorySpace(), address, length);\n"
USER_REFUSAL = ("    if (!MemorySpaceIsUserRange(address, length)) {\n"
                "        return OS_EINVALPARAMS;\n"
                "    }\n")
RULE_TYPE = ("    if (!(allocation->Flags & MAPPING_STACK)) {\n"
             "        return;\n"
             "    }\n")
LIST_SIZE = "    addresses = kmalloc(sizeof(paddr_t) * batchPages);"
CLEAR_LOOP = "    while (pagesLeft > 0 && oserr == OS_EOK) {"
SYNC = ("            // Flush stale translations on all CPUs before these pages are reused.\n"
        "            MSSync(memorySpace, address, batchSize);\n")
FREE_FRAMES = ("            if (pagesFreed) {\n"
               "                FreePhysicalMemory(pagesFreed, &addresses[0]);\n"
               "            }\n")
CLONE_CHECK = ("        if (!MemorySpaceIsUserRange((uintptr_t)hint, length)) {\n"
               "            return OS_EINVALPARAMS;\n"
               "        }\n")
FIXED_CHECK = "        if ((flags & MEMORY_FIXED) && !MemorySpaceIsUserRange(fixedAddress, length)) {"
FIXED_REFUSAL = FIXED_CHECK + "\n            return OS_EINVALPARAMS;\n        }\n"
FIXED_MAPPED = "                &allocatedAddress\n        );\n    }\n    if (oserr != OS_EOK) {"
CLONE_MAPPED = "                placementFlags\n        );\n    } else {"
REPORT_ADDRESS = "    oserr = MemorySpaceCopyToUser(memoryOut, &allocatedAddress, sizeof(allocatedAddress));\n"
REMOVE_MAPPING = "        __RemoveNewMapping(memorySpace, allocatedAddress, length, flags);\n"
QUERY_RANGE = ("    if (!MemorySpaceIsUserRange(address, length)) {\n"
               "        return OS_EINVALPARAMS;\n"
               "    }\n\n"
               "    while (done < entries) {")
COPY_PART = ("        osStatus = MemorySpaceCopyToUser(&attributesArray[done], &part[0], "
             "count * sizeof(unsigned int));\n")
THREAD_CHECK = ("    if (!MemorySpaceIsUserRange(pageAddress, GetMemorySpacePageSize())) {\n"
                "        return OS_EINVALPARAMS;\n"
                "    }\n")
REMOVE_CLONE = "        cleanupStatus = MemorySpaceUnmap(GetCurrentMemorySpace(), copiedAddress, length);\n"
PAGE_LIST_TYPE = ("    if (memoryFlags & MAPPING_COMMIT) {\n"
                  "        pageCount = DIVUP(")

# Each mutation breaks one rule. The name says which. Every replaced text occurs
# exactly once in its file.
REMOVE_SYNC = """    if (pagesCleared != 0) {
        MSSync(memorySpace, address, (size_t)pagesCleared * GetMemorySpacePageSize());
    }
"""
REMOVE = "        __RemoveInstalledPages(memorySpace, %s, %s);\n"
GIVE_BACK = """        if (__PMTYPE(options->PlacementFlags) != MAPPING_PHYSICAL_FIXED) {
            FreePhysicalMemory(pageCount, &options->Pages[0]);
            memset(&options->Pages[0], 0, (size_t)pageCount * sizeof(paddr_t));
        }
"""
FREE = "            FreePhysicalMemory(pageCount, &options->Pages[0]);\n"
CLEAR_LIST = "            memset(&options->Pages[0], 0, (size_t)pageCount * sizeof(paddr_t));\n"
ZERO_FRAMES = """    if (flags & MAPPING_CLEAN) {
        for (int i = 0; i < pageCount; i++) {
            oserr = ArchMmuZeroFrame(pages[i], flags);
            if (oserr != OS_EOK) {
                ERROR("__CommitMapping: ArchMmuZeroFrame 0x%" PRIxIN " failed: %u", pages[i], oserr);
                return oserr;
            }
        }
    }

"""
MAP = "kernel/memory/space/map.c"

STACK_CHECKS = ("    if (MemorySpaceIsUserRange(pageAbove, pageSize) &&\n        __HasMemory(memorySpace, pageAbove) &&\n"
                "        __IsSameMapping(memorySpace, pageAddress, pageAbove)) {\n")
MUTATIONS = (
    ("no sync after a failed mapping (the code from before 2026-12-28)", MAP, ((REMOVE_SYNC, ""),)),
    ("sync after a failed mapping although nothing was removed", MAP,
     (("    if (pageCount == 0) {\n        return;\n    }\n", ""), (REMOVE_SYNC, REMOVE_SYNC.replace("pagesCleared != 0", "true")))),
    ("sync of one page after a failed mapping", MAP, ((REMOVE_SYNC, REMOVE_SYNC.replace("(size_t)pagesCleared * ", "")),)),
    ("sync before the pages are removed", MAP,
     ((REMOVE_SYNC, ""), ("    oserr = ArchMmuClearVirtualPages(\n", "    MSSync(memorySpace, address, (size_t)pageCount * GetMemorySpacePageSize());\n"
                                                                    "    oserr = ArchMmuClearVirtualPages(\n"))),
    ("frames of a failed mapping not given back (the code from before 2026-12-28)", MAP, ((GIVE_BACK, ""),)),
    ("frames of a failed mapping given back before the sync", MAP,
     ((GIVE_BACK, ""), (REMOVE % ("address", "pagesUpdated"),
                        "        FreePhysicalMemory(pageCount, pages);\n" + REMOVE % ("address", "pagesUpdated")))),
    ("frames that the caller supplied given back", MAP,
     ((GIVE_BACK, GIVE_BACK.replace("__PMTYPE(options->PlacementFlags) != MAPPING_PHYSICAL_FIXED", "true")),)),
    ("frames of a failed mapping given back twice", MAP, ((GIVE_BACK, GIVE_BACK.replace(FREE, FREE + FREE)),)),
    ("frames that were given back still in the list", MAP, ((GIVE_BACK, GIVE_BACK.replace(CLEAR_LIST, "")),)),
    ("a failed reservation stays", MAP, ((REMOVE % ("virtualBase", "pagesReserved"), ""),)),
    ("a failed commit stays", MAP, ((REMOVE % ("address", "pagesUpdated"), ""),)),
    ("a failed contiguous mapping stays", MAP, ((REMOVE % ("virtualStart", "pagesUpdated"), ""),)),
    ("clean pages mapped and never zeroed", MAP, ((ZERO_FRAMES, ""),)),
    ("clean pages zeroed after they are mapped", MAP,
     ((ZERO_FRAMES, ""),
      ("    }\n    return oserr;\n}\n\nstatic oserr_t\n__ContiguousMapping(",
       "    }\n" + ZERO_FRAMES + "    return oserr;\n}\n\nstatic oserr_t\n__ContiguousMapping("))),
    ("only the first clean page zeroed", MAP,
     ((ZERO_FRAMES, ZERO_FRAMES.replace("i < pageCount", "i < 1")),)),
    ("every new page zeroed", MAP, ((ZERO_FRAMES, ZERO_FRAMES.replace("(flags & MAPPING_CLEAN)", "(true)")),)),
    ("pages mapped although they could not be zeroed", MAP,
     ((ZERO_FRAMES, ZERO_FRAMES.replace("                return oserr;\n", "")),)),
    ("guard page never freed", ALLOCATIONS, ((GUARD_CHECK, "    if (false) {"),)),
    ("guard page marked as freed at creation", ALLOCATIONS,
     (("    allocation->MemorySpace = memorySpace;\n",
       "    allocation->MemorySpace = memorySpace;\n"
       "    if (flags & MAPPING_STACK) {\n        bitmap_set(&allocation->Pages, 0, 1);\n    }\n"),)),
    ("guard page freed with one usable page left", ALLOCATIONS,
     ((GUARD_CHECK, GUARD_CHECK.replace("== 1", "<= 2")),)),
    ("guard page marked with the first partial free", ALLOCATIONS,
     ((GUARD_CHECK, "    if (true) {"),)),
    ("guard page not refused", ALLOCATIONS, ((REFUSAL, ""),)),
    ("guard page refused after the pages are marked", ALLOCATIONS,
     ((REFUSAL, ""), (MARK_PAGES, MARK_PAGES + REFUSAL))),
    ("only the guard page alone refused", ALLOCATIONS,
     (("(allocation->Flags & MAPPING_STACK) && address == allocation->Address) {",
       "(allocation->Flags & MAPPING_STACK) && address == allocation->Address && alignedLength == pageSize) {"),)),
    ("first page refused for all memory", ALLOCATIONS,
     (("    if ((allocation->Flags & MAPPING_STACK) && address == allocation->Address) {",
       "    if (address == allocation->Address) {"),)),
    ("first page freed on its own for all memory", ALLOCATIONS, ((RULE_TYPE, ""),)),
    ("range freed from the caller's address", UNMAP,
     (("        startAddress = allocation->Address;\n", ""),)),
    ("guard page cleared with the usable pages", UNMAP,
     (("    oserr = cleared ? OS_EOK : __ClearPhysicalPages(memorySpace, address, length);",
       "    oserr = cleared ? OS_EOK : __ClearPhysicalPages(memorySpace, startAddress,\n"
       "        length + address - startAddress);"),)),
    ("refused range cleared", UNMAP,
     (("            if (oserr != OS_EINCOMPLETE) {",
       "            if (oserr != OS_EINCOMPLETE && oserr != OS_EINVALPARAMS) {"),)),
    ("address list for the whole range", UNMAP,
     ((LIST_SIZE, "    addresses = kmalloc(sizeof(paddr_t) * pagesLeft);"),)),
    ("address list always of the largest size", UNMAP,
     ((LIST_SIZE, "    addresses = kmalloc(sizeof(paddr_t) * __CLEAR_BATCH_PAGES);"),)),
    ("frames freed before the sync", UNMAP, ((SYNC, ""), (FREE_FRAMES, FREE_FRAMES + SYNC))),
    ("only the first batch synced", UNMAP,
     (("    // An error ends the loop.", "    vaddr_t first = address;\n    // An error ends the loop."),
      (SYNC, "            if (address == first) {\n" + SYNC + "            }\n"))),
    ("first batch synced again for every batch", UNMAP,
     (("    // An error ends the loop.", "    vaddr_t first = address;\n    // An error ends the loop."),
      (SYNC, SYNC.replace("address,", "first,")))),
    ("address not advanced", UNMAP, (("        address += batchSize;\n", ""),)),
    ("last partial batch dropped", UNMAP,
     ((CLEAR_LOOP, "    int total = pagesLeft;\n"
                   "    while ((pagesLeft >= __CLEAR_BATCH_PAGES || (pagesLeft > 0 && pagesLeft == total)) "
                   "&& oserr == OS_EOK) {"),)),
    ("clear continued after an error", UNMAP, ((CLEAR_LOOP, "    while (pagesLeft > 0) {"),)),
    ("frames of a failed batch not freed", UNMAP,
     (("        if (pagesCleared) {", "        if (pagesCleared && oserr == OS_EOK) {"),)),
    ("any address freed", SYSCALLS, ((USER_REFUSAL + UNMAP_CALL, UNMAP_CALL),)),
    ("user range checked after the unmap", SYSCALLS,
     ((USER_REFUSAL + UNMAP_CALL,
       UNMAP_CALL.replace("return", "oserr_t status =") + USER_REFUSAL + "    return status;\n"),)),
    ("only the first byte must be user memory", SYSCALLS,
     ((USER_REFUSAL + UNMAP_CALL, USER_REFUSAL.replace("length", "1") + UNMAP_CALL),)),
    ("only the last byte must be user memory", SYSCALLS,
     ((USER_REFUSAL + UNMAP_CALL, USER_REFUSAL.replace("address, length", "address + length - 1, 1") + UNMAP_CALL),)),
    ("range past the allocation freed", ALLOCATIONS, ((RANGE_REFUSAL, ""),)),
    ("range checked after the pages are marked", ALLOCATIONS,
     ((RANGE_REFUSAL, ""), (MARK_PAGES, MARK_PAGES + RANGE_REFUSAL))),
    ("one page past the allocation accepted", ALLOCATIONS,
     ((RANGE_CHECK, RANGE_CHECK.replace("allocation->Length", "allocation->Length + pageSize")),)),
    ("range up to the end refused", ALLOCATIONS,
     ((RANGE_CHECK, RANGE_CHECK.replace("allocation->Length", "allocation->Length - 1")),)),
    ("length wraps around when it is rounded up", ALLOCATIONS, ((LENGTH_REFUSAL, ""),)),
    ("any memory cloned", SYSCALLS, ((CLONE_CHECK, ""),)),
    ("clone source checked after the clone", SYSCALLS,
     ((CLONE_CHECK, ""), (CLONE_MAPPED, CLONE_MAPPED.replace("    } else {", CLONE_CHECK + "    } else {")))),
    ("only the first byte of a clone source checked", SYSCALLS,
     ((CLONE_CHECK, CLONE_CHECK.replace("length", "1")),)),
    ("only the last byte of a clone source checked", SYSCALLS,
     ((CLONE_CHECK, CLONE_CHECK.replace("hint, length", "hint + length - 1, 1")),)),
    ("any fixed address mapped", SYSCALLS, ((FIXED_CHECK, "        if (false && fixedAddress) {"),)),
    ("fixed address checked after the mapping", SYSCALLS,
     ((FIXED_REFUSAL, ""), (FIXED_MAPPED, FIXED_MAPPED.replace(");\n    }\n", ");\n" + FIXED_REFUSAL + "    }\n")))),
    ("only the first byte of a fixed mapping checked", SYSCALLS,
     ((FIXED_CHECK, FIXED_CHECK.replace("length", "1")),)),
    ("fixed mapping checked from the hint", SYSCALLS,
     ((FIXED_CHECK, FIXED_CHECK.replace("fixedAddress", "fixedAddress + ((uintptr_t)hint - fixedAddress)")),)),
    ("guard page of a fixed stack not checked", SYSCALLS,
     ((FIXED_CHECK, FIXED_CHECK.replace(
         "fixedAddress, length", "fixedAddress + ((flags & MEMORY_STACK) ? 4096 : 0), "
                                 "length - ((flags & MEMORY_STACK) ? 4096 : 0)")),)),
    ("address reported directly", SYSCALLS,
     ((REPORT_ADDRESS, "    *memoryOut = (void*)allocatedAddress;\n" + REPORT_ADDRESS),)),
    ("unreported mapping kept", SYSCALLS, ((REMOVE_MAPPING, "        (void)&__RemoveNewMapping;\n"),)),
    ("unreported stack removed from its top", SYSCALLS, (("        address -= length;\n", ""),)),
    ("guard page of a fixed stack removed too", SYSCALLS,
     (("        if (flags & MEMORY_FIXED) {\n            length -= pageSize;\n        }\n", ""),)),
    ("unreported clone of a stack removed like a stack", SYSCALLS,
     (("    if ((flags & MEMORY_STACK) && !(flags & MEMORY_CLONE)) {", "    if (flags & MEMORY_STACK) {"),)),
    ("descriptor written directly", SYSCALLS,
     (("    return MemorySpaceCopyToUser(descriptor, &result, sizeof(OSMemoryDescriptor_t));",
       "    *descriptor = result;\n    return OS_EOK;"),)),
    ("attributes of any memory", SYSCALLS, ((QUERY_RANGE, "    while (done < entries) {"),)),
    ("attributes checked for the first byte only", SYSCALLS,
     ((QUERY_RANGE, QUERY_RANGE.replace("length", "1")),)),
    ("attributes checked for the last byte only", SYSCALLS,
     ((QUERY_RANGE, QUERY_RANGE.replace("address, length", "address + length - 1, 1")),)),
    ("attributes checked after the lookup", SYSCALLS,
     ((QUERY_RANGE, "    (void)GetMemorySpaceAttributes(memorySpace, address, pageSize, &part[0]);\n" + QUERY_RANGE),)),
    ("attributes written directly", SYSCALLS,
     ((COPY_PART, "        memcpy(&attributesArray[done], &part[0], count * sizeof(unsigned int));\n"),)),
    ("parts of the attributes not advanced", SYSCALLS, (("        done += count;\n", ""),)),
    ("every part looks up the first pages", SYSCALLS,
     (("                address + done * pageSize,\n", "                address,\n"),)),
    ("every part written to the start", SYSCALLS,
     ((COPY_PART, COPY_PART.replace("&attributesArray[done]", "&attributesArray[0]")),)),
    ("last part of the attributes dropped", SYSCALLS,
     ((QUERY_RANGE, QUERY_RANGE.replace("done < entries", "done == 0 || done + __ATTRIBUTES_PER_PART <= entries")),)),
    ("a part ends at the end of a page", SYSCALLS,
     ((PART_LIMIT, PART_LIMIT +
       "        if (count > (pageSize - (uintptr_t)&attributesArray[done] % pageSize) / sizeof(unsigned int)) {\n"
       "            count = (pageSize - (uintptr_t)&attributesArray[done] % pageSize) / sizeof(unsigned int);\n"
       "        }\n"),)),
    ("parts of one page", SYSCALLS, ((PART_LIMIT, "        count = 1;\n"),)),
    ("copies inside one allocation only", USERCOPY,
     ((CHECK_PAGES,
       "    struct MSAllocation* allocation = MSAllocationLookup(context, address);\n"
       "    if (allocation != NULL && length > allocation->Length - (address - allocation->Address)) {\n"
       "        MutexUnlock(&context->UserCopyLock);\n"
       "        return OS_EINVALPARAMS;\n"
       "    }\n" + CHECK_PAGES),)),
    ("a copy without a page check", USERCOPY,
     ((CHECK_PAGES, CHECK_PAGES + "    status = OS_EOK;\n"),)),
    ("a copy checks its first page only", USERCOPY,
     ((CHECK_PAGES, CHECK_PAGES.replace("pageCount", "pageCount > 1 ? 1 : pageCount")),)),
    ("a later stop reported as a missing range", SYSCALLS,
     (("(osStatus == OS_ENOENT && done != 0) ? OS_EINCOMPLETE : osStatus;", "osStatus;"),)),
    ("any thread memory cloned", SYSCALLS, ((THREAD_CHECK, ""),)),
    ("unreported thread memory kept", SYSCALLS, ((REMOVE_CLONE, "        cleanupStatus = OS_EOK;\n"),)),
    ("thread memory reported directly", SYSCALLS,
     (("        status = MemorySpaceCopyToUser(topOfStack, &top, sizeof(void*));\n",
       "        *topOfStack = top;\n"),)),
    ("memory space of a thread written directly", SYSCALLS,
     (("    return MemorySpaceCopyToUser(handleOut, &result, sizeof(uuid_t));",
       "    *handleOut = result;\n    return OS_EOK;"),)),
    ("page list for a reservation", "kernel/api/memory.c",
     ((PAGE_LIST_TYPE, PAGE_LIST_TYPE.replace("memoryFlags & MAPPING_COMMIT", "true")),)),
    ("no page list for a committed mapping", "kernel/api/memory.c",
     ((PAGE_LIST_TYPE, PAGE_LIST_TYPE.replace("memoryFlags & MAPPING_COMMIT", "false")),)),
    ("no page list for a stack", "kernel/api/memory.c",
     ((PAGE_LIST_TYPE, PAGE_LIST_TYPE.replace("memoryFlags & MAPPING_COMMIT",
                                              "(memoryFlags & MAPPING_COMMIT) && !(memoryFlags & MAPPING_STACK)")),)),
    ("page list not freed", "kernel/api/memory.c",
     (("    kfree(pages);\n    return oserr;\n", "    return oserr;\n"),)),
    ("always two pages (the code from before 2026-12-28)", SYSCALLS,
     ((STACK_CHECKS, STACK_CHECKS.replace("if (", "if ((").replace("pageAbove)) {", "pageAbove)) || true) {")),)),
    ("always one page of a crashed stack", SYSCALLS,
     ((STACK_CHECKS, STACK_CHECKS.replace("pageAbove)) {", "pageAbove) && false) {")),)),
    ("page above a crashed stack not checked for user memory", SYSCALLS,
     (("    if (MemorySpaceIsUserRange(pageAbove, pageSize) &&\n        __HasMemory(",
       "    if (__HasMemory("),)),
    ("page above a crashed stack not checked for memory", SYSCALLS,
     (("        __HasMemory(memorySpace, pageAbove) &&\n", ""),)),
    ("page of another mapping above a crashed stack", SYSCALLS,
     (("        __IsSameMapping(memorySpace, pageAddress, pageAbove)) {",
       "        (__IsSameMapping(memorySpace, pageAddress, pageAbove) || true)) {"),)),
    ("reserved page above a crashed stack taken as memory", SYSCALLS,
     (("(attributes & MAPPING_COMMIT) != 0;", "attributes != 0;"),)),
    ("failed attribute lookup of a crashed stack taken as memory", SYSCALLS,
     (("    unsigned int attributes = 0;\n    oserr_t      status;\n\n    // An address",
       "    unsigned int attributes = MAPPING_COMMIT;\n    oserr_t      status;\n\n    // An address"),
      ("    return status == OS_EOK && (attributes",
       "    return status != OS_EOK || (attributes"))),
    ("memory without a record never the same mapping", SYSCALLS,
     (("        return firstStatus == secondStatus;\n", "        return false;\n"),)),
    ("memory with and without a record taken as one mapping", SYSCALLS,
     (("        return firstStatus == secondStatus;\n", "        return true;\n"),)),
    ("stack pointer without memory not refused first", SYSCALLS,
     (("    if (!__HasMemory(ThreadMemorySpace(thread), pageAddress)) {\n", "    if (false) {\n"),)),
    ("top of a crashed stack always two pages up", SYSCALLS,
     (("    top = (void*)(copiedAddress + length);\n",
       "    top = (void*)(copiedAddress + 2 * GetMemorySpacePageSize());\n"),)),
    ("clone of a crashed stack removed with the wrong length", SYSCALLS,
     ((REMOVE_CLONE, REMOVE_CLONE.replace("length", "2 * GetMemorySpacePageSize()")),)),
)


def _run_mutant(directory, name, path, replacements):
    # The memory sources include their neighbours by relative paths, so the
    # whole memory tree is copied and the build uses the copies of all its files.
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
    sources = [str(copy / item) if (copy / item).exists() else item for item in SOURCES]
    run_host_test("user-stack-free-mutant", HEADER, tuple(sources), FLAGS, mutation=name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    run_host_test("user-stack-free-test", HEADER, SOURCES, FLAGS)
    if not args.mutation_check:
        return

    with tempfile.TemporaryDirectory(prefix="vali-user-stack-free-mutation-") as directory:
        for name, path, replacements in MUTATIONS:
            _run_mutant(directory, name, path, replacements)
            print("Rejected mutation:", name, flush=True)
    print(f"Rejected {len(MUTATIONS)} user stack free mutations")


if __name__ == "__main__":
    main()
