// Compile the production GICv2 backend (gicv2.c, the GIC-400 of the
// Raspberry Pi 4) against a small model of its distributor and check the
// line operations of a one-shot line (docs/interrupt-oneshot-design.md, K8
// and K13). The distributor registers are plain words here, so a write shows
// as the value that was written: Mask must write exactly the line's bit to
// ICENABLER, and Unmask exactly the line's bit to ISENABLER, and neither may
// touch another register.
#define ARM64_BOOT_IDENTITY_LIMIT (1ULL << 47)

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <arch/utils.h>
#include <component/cpu.h>
#include <machine.h>
#include <log.h>
#include "../../kernel/components/cpu_private.h"
#include <arm64/cpu.h>
#include <arm64/gic.h>
#include <arm64/gic-ids.h>
#include <arm64/memory.h>
#include <arm64/platform.h>

// 4 KiB of distributor and 8 KiB of CPU interface, as on the GIC-400.
static uint32_t        g_modelDistributor[0x1000 / 4];
static uint32_t        g_modelCpuInterface[0x2000 / 4];
static SystemCpuCore_t g_core;
struct Arm64Platform   g_arm64Platform;

SystemCpuCore_t*
CpuCoreCurrent(void)
{
    return &g_core;
}

PlatformCpuCoreBlock_t*
CpuCorePlatformBlock(
    _In_ SystemCpuCore_t* core)
{
    return &core->PlatformData;
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)level;
    (void)format;
}

uintptr_t
Arm64MapDevice(
    _In_ uint64_t physical,
    _In_ uint64_t length)
{
    if (physical == 0xff841000) {
        assert(length == sizeof(g_modelDistributor));
        return (uintptr_t)g_modelDistributor;
    }
    assert(physical == 0xff842000 && length == sizeof(g_modelCpuInterface));
    return (uintptr_t)g_modelCpuInterface;
}

// The barriers are AArch64 instructions. The model's registers are plain
// memory, so a compiler barrier is enough here.
#define GICV2_BARRIER()      __asm__ volatile("" ::: "memory")
#define GICV2_BARRIER_SYNC() __asm__ volatile("" ::: "memory")
#include "../../kernel/arch/aarch64/interrupts/gic/gicv2.c"

// Word offsets of the registers the test reads, from the GICv2 architecture
// specification (the same values as Linux's arm-gic.h).
#define MODEL_ISENABLER1 (0x104 / 4)
#define MODEL_ICENABLER1 (0x184 / 4)
#define MODEL_ICFGR2     (0xc08 / 4)

int
main(void)
{
    struct Arm64GicInterruptCounts counts;
    InterruptControllerResource_t  line = {.Line = 45, .AcpiConform = INTERRUPT_ACPICONFORM_TRIGGERMODE};
    uint32_t                       before[sizeof(g_modelDistributor) / 4];

    // The CPU target of ITARGETSR0 and 160 lines in TYPER (five blocks of 32).
    g_arm64Platform.Gic.Distributor = 0xff841000;
    g_arm64Platform.Gic.DistributorLength = sizeof(g_modelDistributor);
    g_arm64Platform.Gic.CpuInterface = 0xff842000;
    g_arm64Platform.Gic.CpuInterfaceLength = sizeof(g_modelCpuInterface);
    g_modelDistributor[0x800 / 4] = 0x01010101;
    g_modelDistributor[0x004 / 4] = 4;
    assert(g_arm64GicV2.Initialize(&counts) == OS_EOK);
    assert(counts.InterruptCount == 160);
    assert(g_arm64GicV2.Configure(&line, 1) == OS_EOK);

    // ID 45 is bit 13 of the second enable word. Mask writes that bit, and
    // only that bit, to ICENABLER. The trigger in ICFGR stays level.
    memcpy(before, g_modelDistributor, sizeof(before));
    g_modelDistributor[MODEL_ICENABLER1] = 0;
    before[MODEL_ICENABLER1] = 0;
    assert(g_arm64GicV2.Mask(45) == OS_EOK);
    assert(g_modelDistributor[MODEL_ICENABLER1] == (1U << 13));
    before[MODEL_ICENABLER1] = 1U << 13;
    assert(memcmp(before, g_modelDistributor, sizeof(before)) == 0);
    assert(!(g_modelDistributor[MODEL_ICFGR2] & (3U << 26)));

    // Unmask writes the same bit, and only that bit, to ISENABLER.
    g_modelDistributor[MODEL_ISENABLER1] = 0;
    before[MODEL_ISENABLER1] = 0;
    assert(g_arm64GicV2.Unmask(45) == OS_EOK);
    assert(g_modelDistributor[MODEL_ISENABLER1] == (1U << 13));
    before[MODEL_ISENABLER1] = 1U << 13;
    assert(memcmp(before, g_modelDistributor, sizeof(before)) == 0);

    // The last line of the GIC is the last bit of the fifth word.
    assert(g_arm64GicV2.Mask(159) == OS_EOK);
    assert(g_modelDistributor[(0x180 + 4 * 4) / 4] == (1U << 31));

    // SGIs and PPIs are banked per CPU, and IDs past the count do not exist.
    memcpy(before, g_modelDistributor, sizeof(before));
    assert(g_arm64GicV2.Mask(30) == OS_EINVALPARAMS);
    assert(g_arm64GicV2.Unmask(7) == OS_EINVALPARAMS);
    assert(g_arm64GicV2.Mask(160) == OS_EINVALPARAMS);
    assert(g_arm64GicV2.Unmask(160) == OS_EINVALPARAMS);
    assert(memcmp(before, g_modelDistributor, sizeof(before)) == 0);
    puts("GICv2 one-shot line mask and unmask: PASS");
    return 0;
}
