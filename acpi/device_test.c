// Reuse the page-map backend to verify the explicit device path separately.
// Arm64MapDevice and the real Arm64GetRangeContent both come from
// kernel/arch/aarch64/common/device.c.
#define main __MappingTestMain
#include "mapping_test.c"
#undef main
#include "../../kernel/arch/aarch64/common/device.h"

int main(void)
{
    enum Arm64RangeContent content = Arm64RangeOther;
    unsigned int before;

    // The lookup refuses empty, unaligned and overflowing ranges, and leaves
    // the output as it was.
    assert(Arm64GetRangeContent(0x10000, 0, &content) == OS_EINVALPARAMS);
    assert(Arm64GetRangeContent(0x10800, 0x1000, &content) == OS_EINVALPARAMS);
    assert(Arm64GetRangeContent(0x10000, 0x1800, &content) == OS_EINVALPARAMS);
    assert(Arm64GetRangeContent(UINT64_MAX & ~0xfffULL, 0x2000, &content) == OS_EINVALPARAMS);
    assert(content == Arm64RangeOther);

    g_pages[0] = MAPPING_COMMIT;
    g_pages[1] = MAPPING_COMMIT | MAPPING_NOCACHE;
    assert(Arm64MapDevice(0x9000018, 4) == 0x40000018);
    assert(g_options.PhysicalStart == 0x9000000 && g_options.Length == 4096);
    assert(g_options.Flags == (MAPPING_COMMIT | MAPPING_PERSISTENT | MAPPING_DEVICE | MAPPING_NOCACHE));
    before = g_maps;
    assert(!Arm64MapDevice(0x10000, 4)); // Cached RAM.
    assert(!Arm64MapDevice(0x11000, 4)); // Uncached RAM is still Normal, not Device.
    assert(!Arm64MapDevice(0xfffc, 8)); // Last byte crosses into RAM.
    assert(!Arm64MapDevice(UINT64_MAX - 8, 16));
    assert(!Arm64MapDevice(1ULL << 48, 4));
    assert(!Arm64MapDevice(0x9000000, 0));

    // A failed lookup refuses the mapping and is logged, whether the page
    // table call fails or answers for no page.
    g_failLookup = TestLookupError;
    assert(!Arm64MapDevice(0x9000000, 4));
    assert(g_lookupErrorsLogged == 1);
    g_failLookup = TestLookupNoPages;
    assert(!Arm64MapDevice(0x9000000, 4));
    assert(g_lookupErrorsLogged == 2);
    g_failLookup = TestLookupWorks;

    // RAM right below the identity limit is refused, also for a range that
    // only touches it. Nothing at or above the limit is RAM, so MMIO there is
    // mapped.
    g_topPage = MAPPING_COMMIT | MAPPING_NOCACHE;
    assert(!Arm64MapDevice(TEST_TOP_PAGE, 4));
    assert(!Arm64MapDevice(ARM64_BOOT_IDENTITY_LIMIT - 4, 8));
    assert(g_maps == before);
    g_topPage = 0;
    assert(Arm64MapDevice(1ULL << 40, 4));
    assert(Arm64MapDevice(ARM64_BOOT_IDENTITY_LIMIT, 4));
    assert(Arm64MapDevice(ARM64_BOOT_IDENTITY_LIMIT - 4, 8));
    g_failMap = 1;
    assert(!Arm64MapDevice(0x9000000, 4));
    puts("ARM64 Device mapping and RAM alias rejection: PASS");
    return 0;
}
