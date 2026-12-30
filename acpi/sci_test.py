#!/usr/bin/env python3
"""Build sci_test.c with deviced's SCI register protocol
(services/deviced/firmware/acpi/sci-registers.c) and run every scenario.

The test goes through every interleaving of ACPICA's writes, the rounds of
the SCI job, the fast handler and hardware events (see sci_test.c). Each
scenario prints the number of schedules it ran.

--mutation-check builds changed copies of sci-registers.c, one per rule of
the protocol (struct AcpiSciShared in sci.h), and fails if a scenario does not
catch each change. --only <text> runs only the mutations whose reason holds
the text.

Every run of a scenario has a time limit. A plain scenario that does not
finish within PLAIN_LIMIT seconds fails the run. A mutant's scenario gets
MUTANT_MARGIN times the time the same plain scenario took, and at least
MUTANT_MIN_LIMIT seconds. A mutant whose scenario is stopped at its limit
counts as rejected, and its line names the scenario and the limit.

Set CC to the compiler (clang by default)."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
SOURCE = 'services/deviced/firmware/acpi/sci-registers.c'
TEST = 'testing/acpi/sci_test.c'
INCLUDES = ['testing/include', 'librt/libos/include', 'librt/libddk/system/include', 'services/deviced',
            'services/deviced/include']
SCENARIOS = ['enable', 'disable', 'pending', 'give-back', 'power-button', 'two-blocks', 'shared',
             'fine-enable', 'fine-disable', 'fine-give-back', 'fine-pm1']

# Each mutation breaks one rule of the protocol and must make a scenario
# fail: (text, replacement, reason). A mutation that changes several places
# gives a list of (text, replacement) pairs as text and None as replacement.
MUTATIONS = [
    # Rule 1: what the fast handler finds pending and writes.
    ('        pending = status & enable & reg->Events;',
     '        pending = status & (uint32_t)atomic_load(&reg->Shadow) & reg->Events;\n        (void)enable;',
     'pending events are found from Shadow, not hardware'),
    ('        atomic_fetch_or(&reg->Masked, (uint16_t)pending);\n', '',
     'the fast handler does not record what it masked'),
    ('        value = enable & ~pending;', '        value = enable;', 'the fast handler leaves the pending bits enabled'),
    ('    status = (uint32_t)table->EventSignal(resources->HandleResource);', '    status = OS_EOK;',
     'the fast handler does not signal'),
    ('    if (!found) {\n        atomic_fetch_add(&shared->NotHandled, 1);',
     '    if (1) {\n        atomic_fetch_add(&shared->NotHandled, 1);', 'the fast handler never answers handled'),
    # Rule 2: Active and Generation.
    ('        atomic_fetch_add(&shared->Generation, 1);\n', '', 'a fast handler does not raise Generation'),
    ([('        atomic_fetch_add(&shared->Generation, 1);\n', ''),
      ('    atomic_fetch_add(&shared->Active, 1);\n    __SCI_STEP();\n',
       '    atomic_fetch_add(&shared->Active, 1);\n    __SCI_STEP();\n    atomic_fetch_add(&shared->Generation, 1);\n')],
     None, 'a fast handler raises Generation before its writes'),
    ('    atomic_fetch_add(&shared->Active, 1);\n', '', 'a fast handler does not raise Active'),
    # Rule 3: the writers.
    ('    while (atomic_load(&shared->Active) != 0) {', '    while (0) {',
     'a writer does not wait for a running fast handler'),
    ('        if (current == generation) {', '        if (1 || current == generation) {',
     'a writer does not write again after a fast handler ran'),
    ('    value &= ~(uint32_t)atomic_load(&reg->Masked);\n', '',
     'a writer gives masked bits back to hardware'),
    # Rule 4: the round of the SCI job.
    ('        if (atomic_exchange(&state->Shared->Registers[i].Masked, 0) != 0) {',
     '        if (atomic_load(&state->Shared->Registers[i].Masked) != 0) {', 'the give-back keeps masked bits'),
    ('    round->TakeSignal(round->Context);\n    __SCI_STEP();\n    round->RunHandler(round->Context);\n'
     '    __SCI_STEP();\n    AcpiSciRegistersGiveBack(state);',
     '    round->RunHandler(round->Context);\n    __SCI_STEP();\n    AcpiSciRegistersGiveBack(state);\n'
     '    __SCI_STEP();\n    round->TakeSignal(round->Context);', 'the signal is taken after the give-back'),
    # Rule 5: ACPICA reads Shadow.
    ('        __ForEachEnableByte(state, blockIndex, offset, bytes, __ReadShadowByte, value);\n',
     '        (void)__ReadShadowByte;\n', 'ACPICA reads the masked hardware enable value'),
    ('    atomic_store(&reg->Shadow, (uint16_t)shadow);\n', '    (void)shadow;\n',
     'a write of ACPICA does not update Shadow'),
]

# The time limits, in seconds. On this workstation at a load of 15 the
# longest plain scenario (fine-pm1) takes about 30 s and the whole plain run
# about 1 minute, with four scenarios at once. A load of 40 to 60 makes that
# a few times slower. A mutant that still passes a scenario can walk more
# schedules than the plain code (about 5 times as many seen so far), so the
# margin is wide: a mutant that passes but is slow must not be counted as
# stopped.
PLAIN_LIMIT = 900
MUTANT_MARGIN = 20
MUTANT_MIN_LIMIT = 120

STEP = ['-D__SCI_STEP()=do { extern void TestStep(void); TestStep(); } while (0)',
        '-D__SCI_WAIT_STEP()=do { extern void TestWaitStep(void); TestWaitStep(); } while (0)']


# UBSan only: ASan does not follow the stack switches of the coroutines.
def compile_flags():
    flags = [os.environ.get('CC', 'clang'), '-std=gnu11', '-D_GNU_SOURCE', '-g', '-O1', '-fms-extensions',
             '-Wno-microsoft-anon-tag', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
             '-fsanitize=undefined', '-fno-sanitize-recover=all', '-pthread', '-DSERVICEAPI=static inline',
             '-DSERVICEABI='] + STEP
    return flags + ['-I' + str(ROOT / directory) for directory in INCLUDES]


def build(temporary, text):
    source = Path(temporary) / 'sci-registers.c'
    source.write_text(text)
    binary = Path(temporary) / 'sci_test'
    subprocess.run(compile_flags() + [str(source), str(ROOT / TEST), '-o', str(binary)], check=True)
    return binary


def run(binary, scenario, check, limit):
    """Runs one scenario. Returns (passed, seconds, stopped).

    A scenario that does not finish within limit seconds is stopped and
    counts as failed: a mutant can make the schedules endless.
    """
    start = time.monotonic()
    try:
        result = subprocess.run([str(binary), scenario], capture_output=True, text=True, timeout=limit)
    except subprocess.TimeoutExpired:
        if check:
            raise SystemExit(f'scenario {scenario} did not finish: stopped after {limit:.0f} s')
        return False, time.monotonic() - start, True
    seconds = time.monotonic() - start
    if check:
        print(result.stdout, end='')
        if result.returncode != 0:
            print(result.stderr, end='')
            raise SystemExit(f'scenario {scenario} failed ({result.returncode})')
    return result.returncode == 0, seconds, False


def run_all(binary, check, limits):
    """Runs every scenario, four at once. limits maps a scenario to its time
    limit. Returns (all passed, seconds of each scenario, stopped scenarios)."""
    with ThreadPoolExecutor(max_workers=4) as pool:
        results = list(pool.map(lambda scenario: run(binary, scenario, check, limits[scenario]), SCENARIOS))
    seconds = {scenario: result[1] for scenario, result in zip(SCENARIOS, results)}
    stopped = [scenario for scenario, result in zip(SCENARIOS, results) if result[2]]
    return all(result[0] for result in results), seconds, stopped


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--mutation-check', action='store_true')
    parser.add_argument('--only', help='with --mutation-check, only the mutations whose reason holds this text')
    args = parser.parse_args()

    original = (ROOT / SOURCE).read_text()
    with tempfile.TemporaryDirectory() as temporary:
        _, seconds, _ = run_all(build(temporary, original), True, {scenario: PLAIN_LIMIT for scenario in SCENARIOS})
    if not args.mutation_check:
        return

    limits = {scenario: max(MUTANT_MIN_LIMIT, MUTANT_MARGIN * seconds[scenario]) for scenario in SCENARIOS}

    survived = []
    for text, replacement, reason in MUTATIONS:
        if args.only and args.only not in reason:
            continue
        pairs = text if replacement is None else [(text, replacement)]
        mutated = original
        for old, new in pairs:
            if mutated.count(old) != 1:
                raise SystemExit(f'mutation "{reason}": the text is found {mutated.count(old)} times')
            mutated = mutated.replace(old, new)
        with tempfile.TemporaryDirectory() as temporary:
            binary = build(temporary, mutated)
            passed, _, stopped = run_all(binary, False, limits)
            if passed:
                survived.append(reason)
            elif stopped:
                print(f'mutation rejected: {reason} (stopped after the time limit: '
                      + ', '.join(f'{scenario} at {limits[scenario]:.0f} s' for scenario in stopped) + ')')
            else:
                print(f'mutation rejected: {reason}')
    if survived:
        raise SystemExit('mutations not caught: ' + '; '.join(survived))
    print(f'{len(MUTATIONS) if not args.only else "selected"} mutations rejected')


if __name__ == '__main__':
    main()
