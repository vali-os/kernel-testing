"""Test the buffer pool of gracht (librt/libgracht/runtime/buffer_pool.c).

The test builds testing/gracht_buffer_pool_test.c on the host, which includes the
real pool. The first build has ASan and UBSan and runs every case. malloc, calloc
and free are wrapped, so that an allocation can fail and a leak is found. The second
build has TSan and runs the case with several threads. Each case runs in a process
of its own. With --mutation-check, each mutation below is applied to a copy of the
pool in a directory of its own. It must make a case fail at a check or at a
sanitizer. A mutant that does not build, or that hangs, stops the runner.

MUTATIONS and THREAD_MUTATIONS run the cases with one thread, which give the same
result in every run. THREAD_MUTATIONS and THREAD_ONLY_MUTATIONS run the case with
several threads under TSan, which must fail THREAD_RUNS times in a row.

Run with: python3 testing/gracht_buffer_pool_test.py
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
POOL = ROOT / "librt/libgracht/runtime/buffer_pool.c"

# Seconds a case may take. This only ends a case that hangs.
CASE_TIMEOUT = 60

ADDRESS = ("-fsanitize=address,undefined",)
THREAD = ("-fsanitize=thread",)

# The case with several threads.
THREAD_CASE = "threads"

# How often the case with several threads runs for a mutation. It must fail each time.
THREAD_RUNS = 3

NEXT = "        next    = (uint32_t)atomic_load_explicit(&pool->links[first - 1], memory_order_relaxed);\n"
TAKE_HEAD = "        newHead = __pack_head(next, __head_take_count(head) + 1);\n"
TAKE_START = "    head = atomic_load_explicit(&pool->head, memory_order_acquire);\n"
TAKE_ORDER = "            memory_order_acquire, memory_order_acquire));\n"
EMPTY = "        if (!first) {\n            return NULL;\n        }\n"
STORE = "        atomic_store_explicit(&pool->links[number], __head_first(head), memory_order_relaxed);\n"
RETURN_HEAD = "        newHead = __pack_head(number + 1, __head_take_count(head));\n"
RETURN_ORDER = "            memory_order_release, memory_order_relaxed));\n"
EXCHANGE = """    } while (!atomic_compare_exchange_weak_explicit(
            &pool->head, &head, newHead,
"""
COMMENT = "\n        // A failed exchange stores the current head in head.\n"
TAKE_EXCHANGE = TAKE_HEAD + COMMENT + EXCHANGE + TAKE_ORDER
TAKE_BODY = "        first = __head_first(head);\n" + EMPTY + "\n" + NEXT + TAKE_HEAD + COMMENT + EXCHANGE
RETURN_EXCHANGE = RETURN_HEAD + COMMENT + EXCHANGE + RETURN_ORDER
READ_AGAIN = "        head = atomic_load(&pool->head);\n"
STORE_HEAD = "    } while (0);\n    atomic_store(&pool->head, newHead);\n"
OWNS = "    if (!gracht_buffer_pool_owns(pool, buffer)) {\n        return 0;\n    }\n"
INSIDE = "    if (number * pool->buffer_size != offset) {"
FREE_STORAGE = "        free(pool->storage);\n"
LINKS_FAILED = "        if (pool->owns_storage) {\n            free(pool->storage);\n        }\n        free(pool);\n"

# name, text, replacement
MUTATIONS = (
    ("the count is not raised at a take", "__head_take_count(head) + 1)", "__head_take_count(head))"),
    ("the count rises by two", "__head_take_count(head) + 1)", "__head_take_count(head) + 2)"),
    ("the count rises at a return", "__pack_head(number + 1, __head_take_count(head))",
     "__pack_head(number + 1, __head_take_count(head) + 1)"),
    ("a return clears the count", "__pack_head(number + 1, __head_take_count(head))", "__pack_head(number + 1, 0)"),
    ("the count has 16 bits", "return (uint32_t)(head >> 32);", "return (uint16_t)(head >> 32);"),
    ("the count has 31 bits", "((uint64_t)takeCount << 32)", "((uint64_t)(takeCount & 0x7FFFFFFF) << 32)"),
    ("an empty pool is not noticed", EMPTY, ""),
    ("the last free buffer never comes out", "        if (!first) {", "        if (first <= 1) {"),
    ("the empty pool is noticed only before the first exchange", EMPTY + "\n" + NEXT,
     NEXT.replace("[first - 1]", "[first ? first - 1 : 0]")),
    ("the range check of a return is gone", OWNS, "    if (!pool || !buffer) {\n        return 0;\n    }\n"),
    ("an address inside a buffer is accepted", INSIDE, "    if (0) {"),
    ("the end of the storage is accepted", "ptr < end;", "ptr <= end;"),
    ("an address below the storage is accepted", "ptr >= start && ptr < end;", "ptr < end;"),
    ("only the first buffer belongs to the pool", "(pool->buffer_size * pool->buffer_count);", "pool->buffer_size;"),
    ("a return gives the wrong answer", RETURN_ORDER + "    return 1;\n", RETURN_ORDER + "    return 0;\n"),
    ("a refused address counts as returned", OWNS, OWNS.replace("return 0;", "return pool && buffer;")),
    ("a take reads the link of the wrong buffer", "links[first - 1]", "links[first % pool->buffer_count]"),
    ("a take gives the buffer behind the right one", "(size_t)(first - 1) * pool->buffer_size",
     "(size_t)first * pool->buffer_size"),
    ("the offset of a buffer has 16 bits", "(size_t)(first - 1) * pool->buffer_size",
     "(uint16_t)((first - 1) * pool->buffer_size)"),
    ("a return puts the wrong buffer first", "__pack_head(number + 1,", "__pack_head(number ? number : 1,"),
    ("a return stores the link in the wrong place", "links[number], __head_first", "links[number / 2], __head_first"),
    ("a return stores the number of the buffer as its link", "links[number], __head_first(head)",
     "links[number], number"),
    ("a return cuts the list behind the buffer", "links[number], __head_first(head)", "links[number], 0"),
    ("a new pool has no free buffer", "__pack_head(pool->buffer_count, 0)", "__pack_head(0, 0)"),
    ("one buffer is missing in a new pool", "__pack_head(pool->buffer_count, 0)",
     "__pack_head(pool->buffer_count - 1, 0)"),
    ("the links are off by one in a new pool", "atomic_init(&pool->links[i], i);",
     "atomic_init(&pool->links[i], i + 1);"),
    ("a size above 32 bits is accepted", "bufferCount > UINT32_MAX / bufferSize",
     "bufferCount > SIZE_MAX / bufferSize"),
    ("the largest size is refused", "bufferCount > UINT32_MAX / bufferSize", "bufferCount >= UINT32_MAX / bufferSize"),
    ("a size of 0 is accepted", "if (!bufferSize || !bufferCount ||", "if (!bufferCount ||"),
    ("a count of 0 is accepted", "if (!bufferSize || !bufferCount ||", "if (!bufferSize ||"),
    ("the links are not freed", "    free(pool->links);\n", ""),
    ("the storage of the caller is freed",
     "    if (pool->owns_storage) {\n" + FREE_STORAGE + "    }\n    free(pool);\n",
     FREE_STORAGE + "    free(pool);\n"),
    ("the storage of the pool is not freed",
     "    if (pool->owns_storage) {\n" + FREE_STORAGE + "    }\n    free(pool);\n", "    free(pool);\n"),
    ("the storage is not freed when there is no memory for the links", LINKS_FAILED, "        free(pool);\n"),
    ("the storage of the caller is freed when there is no memory for the links", LINKS_FAILED,
     FREE_STORAGE + "        free(pool);\n"),
    ("missing memory for the links is not noticed", "    if (!pool->links) {", "    if (0) {"),
    ("missing memory for the storage is not noticed", "        if (!pool->storage) {", "        if (0) {"),
)

# Faults that show only when another thread uses the pool at the same time. The cases
# changed-take and changed-return find them with one thread. The case with several
# threads failed for each of them in 20 of 20 runs.
THREAD_MUTATIONS = (
    ("the link is stored after the exchange", STORE + RETURN_EXCHANGE,
     RETURN_EXCHANGE + STORE.replace("        atomic", "    atomic")),
    ("the link is read after the exchange", NEXT + TAKE_EXCHANGE,
     TAKE_EXCHANGE.replace("__pack_head(next,", "__pack_head(first,") + NEXT.replace("        next    =", "    next =")
     + """    atomic_compare_exchange_strong(&pool->head, &newHead, __pack_head(next, __head_take_count(newHead)));
"""),
    ("a take ignores a changed head", TAKE_EXCHANGE, TAKE_HEAD + STORE_HEAD),
    ("a return ignores a changed head", RETURN_EXCHANGE, RETURN_HEAD + STORE_HEAD),
)

# Faults that no case with one thread can find. TSan reports the two wrong memory
# orders as a data race on the content of a buffer. Each fault failed in 20 of 20 runs.
THREAD_ONLY_MUTATIONS = (
    ("a return does not publish the buffer", RETURN_ORDER, RETURN_ORDER.replace("release", "relaxed")),
    ("a take does not wait for the content of the buffer", TAKE_START + "    do {\n" + TAKE_BODY + TAKE_ORDER,
     (TAKE_START + "    do {\n" + TAKE_BODY + TAKE_ORDER).replace("memory_order_acquire", "memory_order_relaxed")),
    ("a take reads the head again before the exchange", TAKE_HEAD, TAKE_HEAD + READ_AGAIN),
    ("a take uses the count of a later head", TAKE_HEAD, READ_AGAIN + TAKE_HEAD),
    ("a return reads the head again before the exchange", RETURN_HEAD, RETURN_HEAD + READ_AGAIN),
)


def build(directory, pool, sanitizer):
    """Builds the test with the given pool source in directory."""
    binary = directory / "test"
    subprocess.run([os.environ.get("CC", "clang"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-pthread", *sanitizer, "-fno-sanitize-recover=all", f'-DPOOL_SOURCE="{pool}"',
                    "-I" + str(ROOT / "librt/libgracht/include"), str(ROOT / "testing/gracht_buffer_pool_test.c"),
                    "-Wl,--wrap=malloc,--wrap=calloc,--wrap=free", "-o", str(binary)], check=True)
    return binary


def run_case(binary, name):
    """Runs one case. Returns its output when it failed, or None."""
    result = subprocess.run([str(binary), name], capture_output=True, text=True, timeout=CASE_TIMEOUT)
    return None if result.returncode == 0 else result.stdout + result.stderr


def list_cases(binary):
    """Returns the names of the cases with one thread."""
    names = subprocess.run([str(binary)], check=True, capture_output=True, text=True,
                           timeout=CASE_TIMEOUT).stdout.split()
    if THREAD_CASE not in names or len(names) < 2:
        raise AssertionError("the test does not have its cases")
    names.remove(THREAD_CASE)
    return names


def run_cases(binary):
    """Runs every case with one thread. Returns the name and the output of the first that failed, or None."""
    for name in list_cases(binary):
        output = run_case(binary, name)
        if output is not None:
            return name, output
    return None


def find_reason(output):
    """Returns the line with the failed check or the report of a sanitizer."""
    for line in output.splitlines():
        if (line.startswith("line ") or "ERROR: AddressSanitizer" in line or "ERROR: LeakSanitizer" in line
                or "WARNING: ThreadSanitizer" in line or "runtime error:" in line):
            return line
    raise AssertionError("a case failed without a check or a sanitizer:\n" + output)


def write_mutant(directory, text, mutation):
    """Writes a copy of the pool with the mutation to directory."""
    reason, before, after = mutation
    if text.count(before) != 1:
        raise AssertionError("mutation text is not found exactly once: " + reason)
    directory.mkdir()
    mutant = directory / "buffer_pool.c"
    mutant.write_text(text.replace(before, after))
    return mutant


def check_mutation(directory, text, mutation):
    """Requires a case with one thread to fail."""
    failure = run_cases(build(directory, write_mutant(directory, text, mutation), ADDRESS))
    if failure is None:
        raise AssertionError("mutation was not rejected: " + mutation[0])
    print(f"mutation rejected: {mutation[0]} ({failure[0]}: {find_reason(failure[1])})", flush=True)


def check_thread_mutation(directory, text, mutation):
    """Requires the case with several threads to fail in every run."""
    binary = build(directory, write_mutant(directory, text, mutation), THREAD)
    for _ in range(THREAD_RUNS):
        output = run_case(binary, THREAD_CASE)
        if output is None:
            raise AssertionError("mutation was not rejected with several threads: " + mutation[0])
        reason = find_reason(output)
    print(f"mutation rejected {THREAD_RUNS} times: {mutation[0]} ({THREAD_CASE}: {reason})", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="vali-gracht-pool-") as temporary:
        temporary = Path(temporary)
        for name, sanitizer in (("address", ADDRESS), ("thread", THREAD)):
            directory = temporary / name
            directory.mkdir()
            binary = build(directory, POOL, sanitizer)
            failure = run_cases(binary) if sanitizer is ADDRESS else None
            if failure is None:
                output = run_case(binary, THREAD_CASE)
                failure = None if output is None else (THREAD_CASE, output)
            if failure is not None:
                raise SystemExit("case %s failed:\n%s" % failure)
        print("Gracht buffer pool: every case passed", flush=True)
        if not args.mutation_check:
            return

        text = POOL.read_text()
        for number, mutation in enumerate(MUTATIONS + THREAD_MUTATIONS):
            check_mutation(temporary / f"mutant-{number}", text, mutation)
        for number, mutation in enumerate(THREAD_MUTATIONS + THREAD_ONLY_MUTATIONS):
            check_thread_mutation(temporary / f"thread-mutant-{number}", text, mutation)
        print(f"{len(MUTATIONS) + len(THREAD_MUTATIONS) + len(THREAD_ONLY_MUTATIONS)} mutations rejected")


if __name__ == "__main__":
    main()
