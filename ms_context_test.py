"""Run the memory-context unit tests with a minimal host assertion harness.

With --mutation-check, each mutation of space/struct.c below must fail an
assertion: MemorySpaceDelete must let the interrupt layer release a process
before the root's page tables go, and only for the root of a process."""
import argparse
from pathlib import Path
import tempfile
from shm_device_test import ROOT, run_host_test

STRUCT_SOURCE = "kernel/memory/space/struct.c"
RELEASE_CALL = ("    if (memorySpace->ParentHandle == UUID_INVALID && memorySpace->GroupGlobalHandleID != UUID_INVALID) {\n"
                "        InterruptReleaseProcess(memorySpace->GroupGlobalHandleID);\n    }\n")
DESTROY_CALL = "    ArchMmuDestroyVirtualSpace(memorySpace);\n"
MUTATIONS = (
    ("interrupts not released", RELEASE_CALL, ""),
    ("interrupts released after the page tables", RELEASE_CALL + "\n    DynamicMemoryPoolDestroy(&memorySpace->ThreadMemory);\n"
     + DESTROY_CALL, "\n    DynamicMemoryPoolDestroy(&memorySpace->ThreadMemory);\n" + DESTROY_CALL + RELEASE_CALL),
    ("interrupts released for thread spaces", "if (memorySpace->ParentHandle == UUID_INVALID && memorySpace->GroupGlobalHandleID",
     "if (memorySpace->GroupGlobalHandleID"),
    ("interrupts released for kernel spaces", " && memorySpace->GroupGlobalHandleID != UUID_INVALID) {\n"
     "        InterruptReleaseProcess", ") {\n        InterruptReleaseProcess"),
)

HARNESS = r'''
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#define assert_int_equal(a,b) assert((a) == (b))
#define assert_int_not_equal(a,b) assert((a) != (b))
#define assert_ptr_equal(a,b) assert((a) == (b))
#define assert_non_null(a) assert((a) != NULL)
#define assert_null(a) assert((a) == NULL)
#define assert_true(a) assert(a)
#define fail_msg(...) abort()
#define test_malloc malloc
#define test_free free
struct CMUnitTest { void (*Run)(void**); int (*Setup)(void**); };
#define cmocka_unit_test_setup(run,setup) {run,setup}
static int run_tests(const struct CMUnitTest* tests, size_t count,
                     int (*setup)(void**), int (*teardown)(void**))
{
    void* state = NULL;
    size_t i;
    assert(setup(&state) == 0);
    for (i = 0; i < count; i++) {
        assert(tests[i].Setup(&state) == 0);
        tests[i].Run(&state);
    }
    assert(teardown(&state) == 0);
    printf("Memory contexts: %zu lifetime and cleanup tests passed\n", count);
    return 0;
}
#define cmocka_run_group_tests(t,s,d) run_tests(t,sizeof(t)/sizeof(t[0]),s,d)
'''

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-context-harness-") as directory:
        (Path(directory) / "cmocka.h").write_text(HARNESS)
        stubs = Path(directory) / "stubs.c"
        stubs.write_text(r'''
#include <debug.h>
#include <os/spinlock.h>
#include <assert.h>
#include <stdlib.h>
void DebugPanic(int scope, Context_t* context, const char* message, ...)
{
    (void)scope; (void)context; (void)message;
    abort();
}
void spinlock_init(spinlock_t* lock) { lock->current = 0; }
void spinlock_acquire(spinlock_t* lock) { assert(lock->current == 0); lock->current = 1; }
void spinlock_release(spinlock_t* lock) { lock->current = 0; }
''')
        # Existing memory-space destructors use a typed pointer through the generic
        # handle callback. Keep the address/UB checks, excluding that ABI cast.
        sources = ("kernel/memory/space/context_test.c", "kernel/memory/space/context.c",
                   "kernel/memory/space/create.c", STRUCT_SOURCE, "librt/libds/list.c", str(stubs))
        flags = ("-I" + directory, '-DPRIxIN="zx"', "-Wno-unused-parameter", "-fno-sanitize=function")
        run_host_test("ms-context", "memoryspace.h", sources, extra_flags=flags)
        if args.mutation_check:
            original = (ROOT / STRUCT_SOURCE).read_text()
            for name, before, after in MUTATIONS:
                assert original.count(before) == 1, name
                mutant = Path(directory) / "struct_mutant.c"
                mutant.write_text(original.replace(before, after, 1))
                # The mutant copy finds "private.h" through this include path.
                run_host_test("ms-context-mutant", "memoryspace.h", sources + (str(mutant),),
                              extra_flags=flags + ("-I" + str(ROOT / "kernel/memory/space"),),
                              mutation=name, replaced=STRUCT_SOURCE)
                print("Memory contexts: " + name + " mutation rejected")
