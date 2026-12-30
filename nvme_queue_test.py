"""Check the NVMe queue pair (ring indexes, phase bit, doorbells) on a POSIX host with ASan/UBSan."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

import nvme_runner

ROOT = Path(__file__).resolve().parents[1]
NVME = ROOT / 'modules/storage/nvme'

# Each mutation puts a plausible mistake into queue.c and must make the test fail.
MUTATIONS = (
    ('the expected phase does not flip at the wrap',
     '        queue->CompletionHead = 0;\n        queue->ExpectedPhase ^= 1U;\n',
     '        queue->CompletionHead = 0;\n'),
    ('the first completion is expected with phase 0',
     '    queue->ExpectedPhase = 1;\n', '    queue->ExpectedPhase = 0;\n'),
    ('the ring is full one slot late',
     '    return (uint16_t)(queue->Depth - 1U - used);', '    return (uint16_t)(queue->Depth - used);'),
    ('the submission head is not taken from the completion',
     '    queue->SubmissionHead = completionOut->SubmissionHead;\n', ''),
    ('a head outside the ring is used',
     '    if (completionOut->SubmissionHead >= queue->Depth) {\n        return OS_EPROTOCOL;\n    }\n', ''),
    ('the completion doorbell is the submission doorbell',
     "(ring == NvmeRingCompletion ? 1U : 0U)", "(ring == NvmeRingCompletion ? 0U : 0U)"),
    ('the doorbell stride is ignored',
     '    return NVME_REG_DOORBELLS + (index * stride);', '    return NVME_REG_DOORBELLS + (index * 4U);'),
    ('the tail does not wrap',
     '    queue->SubmissionTail = (uint16_t)((queue->SubmissionTail + 1U) % queue->Depth);',
     '    queue->SubmissionTail = (uint16_t)(queue->SubmissionTail + 1U);'),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
with tempfile.TemporaryDirectory(prefix='vali-nvme-queue-') as directory:
    output = Path(directory)
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-DVALI', '-DTESTING', '-DSERVICEAPI=static inline',
               '-DSERVICEABI=', '-D_POSIX_C_SOURCE=200809L', '-fms-extensions',
               '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
               '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
               '-I' + str(NVME)]
    command += ['-I' + str(ROOT / path) for path in
                ('testing/include', 'librt/libos/include', 'librt/libddk/system/include', 'librt/libds/include',
                 'librt/libgracht/include')]
    # nvme.h declares functions that take the storage contract's types.
    command += ['-isystem', str(nvme_runner.generate_protocols(output))]
    command += ['-idirafter', str(ROOT / 'librt/libc/include')]
    binary = str(output / 'test')
    command += [str(ROOT / 'testing/nvme_queue_test.c'), '-o', binary]
    subprocess.run(command, check=True)
    subprocess.run([binary], check=True)
    if args.mutation_check:
        source = (NVME / 'queue.c').read_text()
        for reason, before, after in MUTATIONS:
            assert source.count(before) == 1, reason
            mutant = output / 'queue.c'
            mutant.write_text(source.replace(before, after))
            subprocess.run(command + [f'-DNVME_QUEUE_SOURCE="{mutant}"'], check=True)
            if subprocess.run([binary], capture_output=True).returncode == 0:
                raise RuntimeError('Undetected regression: ' + reason)
            print('Rejected mutation: ' + reason, flush=True)
