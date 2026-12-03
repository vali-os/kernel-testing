"""Check the NVMe PRP builder with every segment shape it must describe or refuse, with ASan/UBSan."""
import argparse

import nvme_runner

# Each mutation puts a plausible mistake into prp.c and must make the test
# fail: (file, define that names the source, reason, text, replacement).
MUTATIONS = (
    ('prp.c', 'NVME_PRP_SOURCE', 'PRP1 off a four byte boundary accepted',
     '    if (segments[0].Address & 0x3U) {', '    if (false) {'),
    ('prp.c', 'NVME_PRP_SOURCE', 'an inner segment that starts off a page boundary accepted',
     '        if (i > 0 && __PAGE_OFFSET(start) != 0) {', '        if (false) {'),
    ('prp.c', 'NVME_PRP_SOURCE', 'a segment before the last that ends off a page boundary accepted',
     '        if (i + 1 < segmentCount && __PAGE_OFFSET(start + length) != 0) {', '        if (false) {'),
    ('prp.c', 'NVME_PRP_SOURCE', 'a list that fills its slot refused',
     '    if (pageCount - 1U > list->Capacity) {', '    if (pageCount - 1U >= list->Capacity) {'),
    ('prp.c', 'NVME_PRP_SOURCE', 'a list longer than its slot accepted',
     '    if (pageCount - 1U > list->Capacity) {', '    if (pageCount - 1U > list->Capacity + 1U) {'),
    ('prp.c', 'NVME_PRP_SOURCE', 'a list across a page boundary accepted',
     '    if (__PAGE_OFFSET(list->Address) + (pageCount - 1U) * sizeof(uint64_t) > NVME_PRP_PAGE_SIZE) {',
     '    if (false) {'),
    ('prp.c', 'NVME_PRP_SOURCE', 'a list address off an eight byte boundary accepted',
     '    if (list->Address & 0x7U) {', '    if (false) {'),
    ('prp.c', 'NVME_PRP_SOURCE', 'PRP2 of two segments taken as the page after the first',
     '            *prp2Out = segments[1].Address;',
     '            *prp2Out = segments[0].Address - __PAGE_OFFSET(segments[0].Address) + NVME_PRP_PAGE_SIZE;'),
    ('prp.c', 'NVME_PRP_SOURCE', 'the first page repeated in the list',
     '        if (i == 0) {\n            page += NVME_PRP_PAGE_SIZE;\n        }\n', ''),
    ('prp.c', 'NVME_PRP_SOURCE', 'the pages of a segment counted without its last page',
     "(start / NVME_PRP_PAGE_SIZE) + 1U;", "(start / NVME_PRP_PAGE_SIZE);"),
)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--mutation-check', action='store_true')
args = parser.parse_args()
nvme_runner.run('vali-nvme-prp-', 'testing/nvme_prp_test.c', MUTATIONS, args.mutation_check)
