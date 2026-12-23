"""Exercise production streambuffers at counter rollover, including contention.

The test runs twice: under ASan/UBSan, and under TSan when the compiler
supports it. The TSan run leaves out the check with several packet readers,
where TSan reports a known overlap of a reader and a writer (see the test).
--mutation-check also builds copies of librt/libds/streambuffer.c
with one known mistake each, and requires every copy to fail at an assertion.
A copy that does not finish in time counts as failed as well: it was built,
so the timeout is a hang and not a build error. Build errors remain test errors.
"""
import argparse
import os
from pathlib import Path
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STREAMBUFFER = "librt/libds/streambuffer.c"
SOURCES = ("testing/streambuffer_rollover_test.c", STREAMBUFFER)
# Name, compiler flags and test arguments of each build.
SANITIZERS = (
    ("address", ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"], []),
    ("thread", ["-fsanitize=thread"], ["--no-packet-contention"]),
)
RUN_TIMEOUT = 60


# UBSan stops a read through a null options pointer before it faults, with
# this report and exit status 1. Only the null options mutations may fail
# this way. Every other mutation must fail at an assertion.
NULL_READ_REPORT = b"runtime error: member access within null pointer"
NULL_READ_MUTATIONS = set()


def __null_options_mutation(function, following):
    """Removes the null options check of one function. following is the text
    after the disabled check of that function, which tells the four apart."""
    NULL_READ_MUTATIONS.add(function + " reads null options")
    disabled = ("\n\n    // Has the streambuffer been disabled?\n"
                "    if (stream->options & STREAMBUFFER_DISABLED) {\n        return 0;\n    }\n")
    return (function + " reads null options",
            "    if (options == NULL) {\n        options = &blocking_options;\n    }" + disabled + following,
            "    (void)blocking_options;" + disabled + following)


def __null_options_flags_mutation(function, flag, before, after):
    """Gives the null options of one function a flag. before and after are the
    lines around the declaration in that function, which tell the four apart."""
    declaration = "    streambuffer_rw_options_t blocking_options = { 0 };\n"
    return ("null options of " + function + " allow " + flag,
            before + declaration + after,
            before + "    streambuffer_rw_options_t blocking_options = { .flags = " + flag + " };\n" + after)


# The upper limit of a packet length in streambuffer_read_packet_start.
PACKET_LENGTH_LIMIT = "header.packet_len > (stream->capacity - sizeof(sb_packethdr_t))"

# The ended flag must be read before the indices in streambuffer_stream_in, or
# a reader can miss bytes committed just before the end. Only the thread check
# that drains a pipe while it is ended can show this, and it needs the writer
# to commit and end between two loads of the reader, which it does too rarely
# to reject a mutant on each run. So that mutation is not in the list.
MUTATIONS = (
    ("wake does not change the number",
     "next = (int)(((unsigned int)word & ~(unsigned int)STREAMBUFFER_WAIT_SLEEPER) + (unsigned int)STREAMBUFFER_WAIT_STEP);",
     "next = (int)((unsigned int)word & ~(unsigned int)STREAMBUFFER_WAIT_SLEEPER);"),
    ("wake leaves the sleeper bit set",
     "next = (int)(((unsigned int)word & ~(unsigned int)STREAMBUFFER_WAIT_SLEEPER) + (unsigned int)STREAMBUFFER_WAIT_STEP);",
     "next = (int)((unsigned int)word + (unsigned int)STREAMBUFFER_WAIT_STEP);"),
    ("sleeper expects the word without its own bit",
     "expected = atomic_fetch_or(wait_word, STREAMBUFFER_WAIT_SLEEPER) | STREAMBUFFER_WAIT_SLEEPER;",
     "expected = atomic_fetch_or(wait_word, STREAMBUFFER_WAIT_SLEEPER);"),
    ("sleeper does not look again after it announced itself",
     "    if (atomic_load(watched_index) != seen_index || STREAMBUFFER_IS_ENDED(stream)) {\n        return OS_EOK;\n    }\n",
     "    (void)watched_index;\n    (void)seen_index;\n"),
    ("streambuffer_end wakes only readers",
     "    __WakeSleepers(stream, &stream->consumer_wait_word);\n    __WakeSleepers(stream, &stream->producer_wait_word);\n}",
     "    __WakeSleepers(stream, &stream->consumer_wait_word);\n}"),
    ("streambuffer_end does not set the flag",
     "    atomic_fetch_or(&stream->options, STREAMBUFFER_ENDED);\n",
     ""),
    ("stream_out ignores the end",
     "        // An ended stream takes no more bytes, so stop with what was written.\n        if (STREAMBUFFER_IS_ENDED(stream)) {\n            break;\n        }\n",
     ""),
    ("reader of an ended stream does not take a partial rest",
     "            !(ended && bytes_available != 0)) {",
     "            1) {"),
    ("peek_spans ignores the offset",
     "    return __RingSpans(stream, read_index, offset, length, spans);",
     "    return __RingSpans(stream, read_index, 0, length, spans);"),
    ("peek_spans range check off by one",
     "    if (length == 0 || offset > readable || length > readable - offset) {",
     "    if (length == 0 || offset > readable || length > readable - offset + 1) {"),
    ("reserve_spans uses the readable bytes as free room",
     "    size_t       room        = bytes_writable(stream->capacity, read_index, write_index);",
     "    size_t       room        = bytes_readable(stream->capacity, read_index, write_index);"),
    ("consume does not move the committed index",
     "    atomic_store(&stream->consumer_comitted_index, next_index);\n",
     ""),
    ("consume does not wake",
     "    atomic_store(&stream->consumer_comitted_index, next_index);\n    __WakeSleepers(stream, &stream->producer_wait_word);\n",
     "    atomic_store(&stream->consumer_comitted_index, next_index);\n"),
    ("commit does not wake",
     "    atomic_store(&stream->producer_comitted_index, next_index);\n    __WakeSleepers(stream, &stream->consumer_wait_word);\n",
     "    atomic_store(&stream->producer_comitted_index, next_index);\n"),
    ("partial write truncates a stream without overwrite",
     "        if (bytes_available < (length - bytes_written) && STREAMBUFFER_CAN_OVERWRITE(stream)) {",
     "        if (bytes_available < (length - bytes_written)) {"),
    ("overwrite check inverted",
     "        if (bytes_available < (length - bytes_written) && STREAMBUFFER_CAN_OVERWRITE(stream)) {",
     "        if (bytes_available < (length - bytes_written) && !STREAMBUFFER_CAN_OVERWRITE(stream)) {"),
    ("truncate decided by the partial flag instead of the overwrite option",
     "        if (bytes_available < (length - bytes_written) && STREAMBUFFER_CAN_OVERWRITE(stream)) {",
     "        if (bytes_available < (length - bytes_written) && !STREAMBUFFER_PARTIAL_OP(options->flags)) {"),
    __null_options_mutation("stream_out", "    \n    // Guard against bad lengths\n    if (!length) {"),
    __null_options_mutation("write_packet_start", "\n    // Guard against bad lengths\n    if (!length || length >"),
    __null_options_mutation("stream_in", "\n    // Make sure there are bytes to read\n    while (bytes_read < length) {"),
    __null_options_mutation("read_packet_start", "\n    // Make sure there are bytes to read\n    while (!bytes_read) {"),
    __null_options_flags_mutation("stream_in", "STREAMBUFFER_ALLOW_PARTIAL",
                                  "    size_t                    bytes_read       = 0;\n",
                                  "    oserr_t                   oserr;\n    dstrace(\"[streambuffer_stream_in]"),
    __null_options_flags_mutation("stream_out", "STREAMBUFFER_ALLOW_PARTIAL",
                                  "    size_t                    bytes_written    = 0;\n", ""),
    __null_options_flags_mutation("stream_in", "STREAMBUFFER_PEEK",
                                  "    size_t                    bytes_read       = 0;\n",
                                  "    oserr_t                   oserr;\n    dstrace(\"[streambuffer_stream_in]"),
    __null_options_flags_mutation("read_packet_start", "STREAMBUFFER_PEEK",
                                  "    size_t                    bytes_read       = 0;\n",
                                  "    sb_packethdr_t            header;\n"),
    ("commit not clamped to the free room",
     "    size_t       committed   = MIN(bytes_writable(stream->capacity, read_index, write_index), length);",
     "    size_t       committed   = length + 0 * (size_t)read_index;"),
    ("packet length without an upper limit",
     "if (header.packet_len == 0 || " + PACKET_LENGTH_LIMIT + ") {",
     "if (header.packet_len == 0) {"),
    ("packet length of zero accepted",
     "if (header.packet_len == 0 || " + PACKET_LENGTH_LIMIT + ") {",
     "if (" + PACKET_LENGTH_LIMIT + ") {"),
    ("packet length limit one byte too large",
     PACKET_LENGTH_LIMIT, "header.packet_len > (stream->capacity - sizeof(sb_packethdr_t) + 1)"),
    ("packet length limit one byte too small",
     PACKET_LENGTH_LIMIT, "header.packet_len >= (stream->capacity - sizeof(sb_packethdr_t))"),
    ("packet length checked after the header size was added",
     PACKET_LENGTH_LIMIT, "header.packet_len + sizeof(sb_packethdr_t) > stream->capacity"),
    ("refused packet waits for the writer",
     "                // The header stays where it is, so waiting would not help.\n                break;\n            }\n"
     "            length = header.packet_len + sizeof(sb_packethdr_t);",
     "                length = SIZE_MAX;\n            } else {\n"
     "                length = header.packet_len + sizeof(sb_packethdr_t);\n            }"),
    ("refused packet is taken from the stream",
     "                        &read_index, read_index)) {",
     "                        &read_index, __AdvanceIndex(stream->capacity, read_index, sizeof(sb_packethdr_t)))) {"),
    ("packet length refused without a new look at the read index",
     "                if (!atomic_compare_exchange_strong(&stream->consumer_index,\n"
     "                        &read_index, read_index)) {\n                    continue;\n                }\n",
     ""),
    ("room wait sleeps although there is room",
     "    if (bytes_writable(stream->capacity, read_index, write_index) >= length + sizeof(sb_packethdr_t)) {\n"
     "        return OS_EOK;\n    }\n",
     "    (void)write_index;\n"),
    ("room wait leaves out the packet header",
     "write_index) >= length + sizeof(sb_packethdr_t)) {",
     "write_index) >= length) {"),
    ("room wait on an ended stream",
     "    if ((stream->options & STREAMBUFFER_DISABLED) || STREAMBUFFER_IS_ENDED(stream)) {\n        return OS_EINVALPARAMS;",
     "    if (stream->options & STREAMBUFFER_DISABLED) {\n        return OS_EINVALPARAMS;"),
    ("room wait on a disabled stream",
     "    if ((stream->options & STREAMBUFFER_DISABLED) || STREAMBUFFER_IS_ENDED(stream)) {\n        return OS_EINVALPARAMS;",
     "    if (STREAMBUFFER_IS_ENDED(stream)) {\n        return OS_EINVALPARAMS;"),
    ("room wait for a packet that never fits",
     "        length > (stream->capacity - sizeof(sb_packethdr_t))) {\n        return OS_EINVALPARAMS;",
     "        length == SIZE_MAX) {\n        return OS_EINVALPARAMS;"),
    ("room wait on a ring smaller than a header",
     "    if (!length || stream->capacity < sizeof(sb_packethdr_t) ||\n",
     "    if (!length ||\n"),
    ("room wait on the word of the readers",
     "    return __WaitForOtherSide(stream, &stream->producer_wait_word,\n",
     "    return __WaitForOtherSide(stream, &stream->consumer_wait_word,\n"),
    ("room wait watches the write index",
     "    return __WaitForOtherSide(stream, &stream->producer_wait_word,\n        &stream->consumer_comitted_index, read_index, options);",
     "    return __WaitForOtherSide(stream, &stream->producer_wait_word,\n        &stream->producer_index, read_index, options);"),
    ("room wait takes the room",
     "write_index) >= length + sizeof(sb_packethdr_t)) {\n        return OS_EOK;",
     "write_index) >= length + sizeof(sb_packethdr_t)) {\n"
     "        atomic_fetch_add(&stream->producer_index, (unsigned int)length);\n        return OS_EOK;"),
    ("part of a packet header is read as a header",
     "        if (bytes_available >= sizeof(sb_packethdr_t)) {",
     "        if (bytes_available) {"),
)


def compiler():
    return os.environ.get("CC", "cc")


def build(directory, name, sources, sanitizer_flags):
    binary = str(Path(directory) / name)
    flags = [compiler(), "-std=c11", "-DVALI", "-DKERNELAPI=", "-DKERNELABI=",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter", "-Wno-sign-compare",
             "-g", "-pthread"] + sanitizer_flags
    flags += ["-I" + str(ROOT / path) for path in
              ("testing/include", "librt/libos/include", "librt/libds/include")]
    subprocess.run(flags + [str(ROOT / path) for path in sources] + ["-o", binary], check=True)
    return binary


def thread_sanitizer_supported(directory):
    """Returns whether the compiler can build and run a TSan program here."""
    source = Path(directory) / "tsan_probe.c"
    binary = Path(directory) / "tsan_probe"
    source.write_text("int main(void) { return 0; }\n")
    built = subprocess.run([compiler(), "-fsanitize=thread", str(source), "-o", str(binary)],
                           capture_output=True)
    if built.returncode != 0:
        return False
    return subprocess.run([str(binary)], capture_output=True).returncode == 0


def run_mutant(directory, name, mutant):
    sources = tuple(mutant if source == STREAMBUFFER else source for source in SOURCES)
    binary = build(directory, "mutant", sources, list(SANITIZERS[0][1]))
    try:
        result = subprocess.run([binary], timeout=RUN_TIMEOUT, capture_output=True)
    except subprocess.TimeoutExpired:
        return "timed out"
    if name in NULL_READ_MUTATIONS and result.returncode == 1 and NULL_READ_REPORT in result.stderr:
        return "null pointer read"
    if result.returncode != -signal.SIGABRT or b"Assertion" not in result.stderr:
        raise AssertionError(
            f"Mutation did not fail at an assertion: {name}\n"
            f"Exit status: {result.returncode}\n"
            + (result.stdout + result.stderr).decode(errors="replace"))
    return "assertion"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation-check", action="store_true")
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="vali-streambuffer-") as directory:
        for name, sanitizer_flags, arguments in SANITIZERS:
            if name == "thread" and not thread_sanitizer_supported(directory):
                print("TSan is not supported by", compiler(), "here, skipping the TSan run", flush=True)
                continue
            binary = build(directory, "test-" + name, SOURCES, sanitizer_flags)
            subprocess.run([binary] + arguments, check=True, timeout=RUN_TIMEOUT)

        if not args.mutation_check:
            return

        original = (ROOT / STREAMBUFFER).read_text()
        for name, old, new in MUTATIONS:
            assert original.count(old) == 1, name
            mutant = Path(directory) / "streambuffer.c"
            mutant.write_text(original.replace(old, new))
            result = run_mutant(directory, name, str(mutant))
            print("Rejected mutation:", name, "(" + result + ")", flush=True)


if __name__ == "__main__":
    main()
