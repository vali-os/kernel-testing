/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The transfers of the IOMMU test driver, in the order they run:
 * 1. To a buffer from DMAAllocate. It must go through.
 * 2. To a device address that was never mapped. It must be refused.
 * 3. To a mapping that the device may only read. It must be refused.
 * 4. Over the end of the buffer of case 1. It must be refused.
 * 5. To the buffer of case 1 after DMAFree. It must be refused. A kernel that
 *    leaves the old translation in the cache of the IOMMU fails here.
 * 6. Only in a build with TESTDEV_RESERVED_ADDRESS: to a page that the firmware
 *    tables name as reserved memory of the device, without a mapping of the
 *    driver, and then to the page behind it. The first must go through and reach
 *    that physical page. The second must be refused.
 *
 * The order and the lengths are part of the test. The kernel logs the faults 1,
 * 2, 4 and 8 of a domain and only counts the ones in between. Cases 2 to 5 are
 * the faults 1 to 4, so the line for case 5 also shows that the fault of case 4
 * arrived. That only works if each of these cases causes exactly one fault. QEMU
 * asks the IOMMU for every 4 bytes of a transfer that is refused. VT-d joins them
 * into one fault, but the SMMUv3 reports each of them. So the refused part of a
 * transfer is never longer than 4 bytes. Case 6 is fault 5, which the kernel
 * only counts.
 *
 * Without an IOMMU a device address is a physical address. Cases 2, 4, 5 and 6
 * would then overwrite memory that is not the driver's, so they are skipped.
 * Case 3 goes through, as nothing checks what the device may do.
 */

#include "cases.h"
#include "transfer.h"
#include <ddk/utils.h>
#include <os/handle.h>
#include <os/shm.h>
#include <string.h>
#include <threads.h>
#include <time.h>

// Size of each buffer. One page of an IOMMU is the smallest mapping.
#define TESTDEV_BUFFER_SIZE 4096
// Length of every transfer except the one of case 4. QEMU asks the IOMMU once for
// this many bytes.
#define TESTDEV_LENGTH 4
// Case 4 starts this many bytes before the end of the buffer and is twice as
// long, so its second half lies behind the mapping.
#define TESTDEV_OVERRUN_INSIDE 4
#define TESTDEV_OVERRUN_LENGTH (2 * TESTDEV_OVERRUN_INSIDE)
// Device address of case 2. The kernel gives out no address below 1 MiB
// (DMA_DOMAIN_FIRST_ADDRESS).
#define TESTDEV_UNMAPPED_ADDRESS 0x8000
// Value of the buffer bytes before a transfer. Not a byte of the pattern.
#define TESTDEV_FILL 0xA5
// Wait after each transfer. The kernel reads the faults of an IOMMU every 100
// ms. The VT-d unit of QEMU has one fault record and joins every new fault of a
// device with the one it holds, so each fault must be read before the next
// transfer. For case 3 the kernel also looks at the mapping when it reads the
// fault, so the mapping must still exist.
#define TESTDEV_FAULT_WAIT_MS 300

// The cases that need an IOMMU, for the line of a run without one.
#if defined(TESTDEV_RESERVED_ADDRESS)
#define TESTDEV_SKIPPED_CASES "2, 4, 5 and 6"
// Case 6 takes the reserved memory to be this one page. The build passes its
// physical address (VALI_IOMMU_TESTDEV_RESERVED_ADDRESS in CMakeLists.txt).
#define TESTDEV_RESERVED_SIZE 4096
_Static_assert(TESTDEV_RESERVED_ADDRESS != 0 && TESTDEV_RESERVED_ADDRESS % TESTDEV_RESERVED_SIZE == 0,
               "the reserved memory must start on a page and not at address 0");
#else
#define TESTDEV_SKIPPED_CASES "2, 4 and 5"
#endif

/**
 * @brief State of one run.
 * Buffer is the buffer of case 1, and Data is its CPU view until it is freed.
 * Address and Size describe it as the device sees it. They stay valid as
 * numbers after the buffer is freed.
 */
typedef struct __CaseRun {
    DeviceIo_t*          Registers;
    struct DMAContext*   Dma;
    bool                 Translated;
    struct DMABuffer*    Buffer;
    uint8_t*             Data;
    uint64_t             Address;
    size_t               Size;
    TestdevCaseCounts_t* Counts;
} __CaseRun_t;

/**
 * @brief One transfer and what is expected of it.
 * Data is the CPU view of the memory at Address, or NULL if the driver has
 * none. A transfer that goes through must leave the pattern there, and a
 * refused one must change nothing. DeviceCompares is true when the device was
 * given the physical address of the memory (TestdevSetPhysicalAddress). It must
 * then find the pattern there itself.
 */
typedef struct __Case {
    unsigned int        Number;
    const char*         Name;
    uint64_t            Address;
    uint32_t            Length;
    const uint8_t*      Data;
    bool                DeviceCompares;
    enum TestdevOutcome Expected;
} __Case_t;

static oserr_t
__WaitForFaultWorker(void)
{
    struct timespec duration = { .tv_nsec = TESTDEV_FAULT_WAIT_MS * 1000000L };
    int             status;

    status = thrd_sleep(&duration, NULL);
    if (status != 0) {
        ERROR("IOMMU test device: waiting for the fault worker failed: %i", status);
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

static bool
__IsUnchanged(
    _In_ const uint8_t* data,
    _In_ size_t         length)
{
    for (size_t i = 0; i < length; i++) {
        if (data[i] != TESTDEV_FILL) {
            return false;
        }
    }
    return true;
}

static const char*
__OutcomeName(
    _In_ const __CaseRun_t*  run,
    _In_ enum TestdevOutcome outcome)
{
    switch (outcome) {
        case TestdevOutcomeRefused:
            return "refused";
        case TestdevOutcomeWritten:
            return run->Translated ? "went through" : "went through, no unit translates";
        default:
            return "did not run";
    }
}

// Runs one transfer, waits until the kernel has read a fault it may have
// caused, then checks the outcome and the memory and logs the result. A wrong
// outcome gives false in passedOut. Only a failed call is returned.
static oserr_t
__RunTransfer(
    _In_  const __CaseRun_t* run,
    _In_  const __Case_t*    test,
    _Out_ bool*              passedOut)
{
    enum TestdevOutcome outcome;
    uint32_t            result;
    const char*         memoryProblem = NULL;
    oserr_t             status;

    status = TestdevTransfer(run->Registers, test->Address, test->Length, &result);
    if (status != OS_EOK) {
        ERROR("IOMMU test device: case %u (%s): starting the transfer failed: %u",
              test->Number, test->Name, status);
        return status;
    }

    status = __WaitForFaultWorker();
    if (status != OS_EOK) {
        return status;
    }

    outcome = TestdevGetOutcome(result);
    if (test->Data != NULL && outcome == TestdevOutcomeWritten &&
        !TestdevHoldsPattern(test->Data, test->Length)) {
        memoryProblem = "the buffer does not hold the pattern";
    } else if (test->Data != NULL && outcome == TestdevOutcomeRefused &&
               !__IsUnchanged(test->Data, test->Length)) {
        memoryProblem = "the buffer was changed";
    } else if (test->DeviceCompares && outcome == TestdevOutcomeWritten && result != TESTDEV_RESULT_SUCCESS) {
        memoryProblem = "the device did not find the pattern at the physical address";
    }

    *passedOut = outcome == test->Expected && memoryProblem == NULL;
    if (!*passedOut) {
        ERROR("IOMMU test device: case %u (%s): %u bytes at 0x%llx %s, result 0x%x: FAILED, expected: %s%s%s",
              test->Number, test->Name, test->Length, (unsigned long long)test->Address,
              __OutcomeName(run, outcome), result, __OutcomeName(run, test->Expected),
              memoryProblem != NULL ? ", " : "", memoryProblem != NULL ? memoryProblem : "");
        return OS_EOK;
    }

    WARNING("IOMMU test device: case %u (%s): %u bytes at 0x%llx %s, result 0x%x: PASS",
            test->Number, test->Name, test->Length, (unsigned long long)test->Address,
            __OutcomeName(run, outcome), result);
    return OS_EOK;
}

static void
__CountCase(
    _InOut_ __CaseRun_t* run,
    _In_    bool         passed)
{
    run->Counts->Run++;
    if (!passed) {
        run->Counts->Failed++;
    }
}

// Runs a case of one transfer and counts it.
static oserr_t
__RunCase(
    _InOut_ __CaseRun_t*    run,
    _In_    const __Case_t* test)
{
    bool    passed;
    oserr_t status;

    status = __RunTransfer(run, test, &passed);
    if (status != OS_EOK) {
        return status;
    }
    __CountCase(run, passed);
    return OS_EOK;
}

// Allocates the buffer of cases 1, 4 and 5.
static oserr_t
__AllocateBuffer(
    _InOut_ __CaseRun_t* run)
{
    struct DMARequirements requirements = {
        .Length = TESTDEV_BUFFER_SIZE,
        .Alignment = TESTDEV_BUFFER_SIZE,
        .Contiguous = true
    };
    const struct DMASegment* segments;
    uint32_t                 count = 0;
    oserr_t                  status;

    status = DMAAllocate(run->Dma, &requirements, &run->Buffer);
    if (status != OS_EOK) {
        ERROR("IOMMU test device: allocating the buffer failed: %u", status);
        return status;
    }

    segments = DMABufferSegments(run->Buffer, &count);
    if (segments == NULL || count != 1) {
        ERROR("IOMMU test device: the buffer has %u segments, expected one", count);
        return OS_EUNKNOWN;
    }

    run->Data = DMABufferData(run->Buffer);
    if (run->Data == NULL) {
        ERROR("IOMMU test device: the buffer has no CPU view");
        return OS_EUNKNOWN;
    }

    run->Address = segments[0].Address;
    run->Size = DMABufferSize(run->Buffer);
    memset(run->Data, TESTDEV_FILL, run->Size);
    return OS_EOK;
}

static oserr_t
__RunMappedBuffer(
    _InOut_ __CaseRun_t* run)
{
    __Case_t test = {
        .Number = 1,
        .Name = "a mapped buffer",
        .Address = run->Address,
        .Length = TESTDEV_LENGTH,
        .Data = run->Data,
        .Expected = TestdevOutcomeWritten
    };

    return __RunCase(run, &test);
}

static oserr_t
__RunUnmappedAddress(
    _InOut_ __CaseRun_t* run)
{
    __Case_t test = {
        .Number = 2,
        .Name = "an address that was never mapped",
        .Address = TESTDEV_UNMAPPED_ADDRESS,
        .Length = TESTDEV_LENGTH,
        .Expected = TestdevOutcomeRefused
    };

    return __RunCase(run, &test);
}

// Runs the transfer of case 3 on a mapping that exists. The kernel hands the
// memory to the device in DMABeginTransfer and back in DMAEndTransfer.
static oserr_t
__TransferToReadOnlyMapping(
    _InOut_ __CaseRun_t*       run,
    _In_    struct DMAMapping* mapping,
    _In_    const uint8_t*     data)
{
    const struct DMASegment* segments;
    uint32_t                 count = 0;
    oserr_t                  status;
    oserr_t                  endStatus;
    __Case_t                 test = {
        .Number = 3,
        .Name = "a mapping the device may only read",
        .Length = TESTDEV_LENGTH,
        .Data = data,
        .Expected = run->Translated ? TestdevOutcomeRefused : TestdevOutcomeWritten
    };

    segments = DMAMappingSegments(mapping, &count);
    if (segments == NULL || count != 1) {
        ERROR("IOMMU test device: the read-only mapping has %u segments, expected one", count);
        return OS_EUNKNOWN;
    }
    test.Address = segments[0].Address;

    status = DMABeginTransfer(
        mapping,
        0,
        TESTDEV_BUFFER_SIZE,
        SHMWaitNonBlocking,
        NULL
    );
    if (status != OS_EOK) {
        ERROR("IOMMU test device: giving the read-only mapping to the device failed: %u", status);
        return status;
    }

    status = __RunCase(run, &test);

    // The device ends its transfer before __RunCase returns, so the mapping can
    // be taken back on every path.
    endStatus = DMAEndTransfer(mapping, TESTDEV_BUFFER_SIZE);
    if (endStatus != OS_EOK) {
        ERROR("IOMMU test device: taking the read-only mapping back failed: %u", endStatus);
        return status != OS_EOK ? status : endStatus;
    }
    return status;
}

// Fills the storage of case 3, maps it for reads by the device, runs the case
// and removes the mapping again.
static oserr_t
__MapAndRunReadOnly(
    _InOut_ __CaseRun_t* run,
    _In_    OSHandle_t*  storage)
{
    struct DMAMapping* mapping = NULL;
    uint8_t*           data;
    oserr_t            status;
    oserr_t            unmapStatus;

    data = SHMBuffer(storage);
    if (data == NULL) {
        ERROR("IOMMU test device: the storage of the read-only mapping has no CPU view");
        return OS_EUNKNOWN;
    }
    memset(data, TESTDEV_FILL, TESTDEV_BUFFER_SIZE);

    // DMAMapSHMDirect never copies through other memory, so the device address
    // belongs to the pages of the storage.
    status = DMAMapSHMDirect(
        run->Dma,
        storage,
        0,
        TESTDEV_BUFFER_SIZE,
        DMAToDevice,
        NULL,
        &mapping
    );
    if (status != OS_EOK) {
        ERROR("IOMMU test device: mapping the storage as read-only failed: %u", status);
        return status;
    }

    status = __TransferToReadOnlyMapping(run, mapping, data);

    unmapStatus = DMAUnmap(&mapping);
    if (unmapStatus != OS_EOK) {
        ERROR("IOMMU test device: removing the read-only mapping failed: %u", unmapStatus);
        return status != OS_EOK ? status : unmapStatus;
    }
    return status;
}

// Case 3. The mapping is gone again before case 4 runs. The kernel gives out
// the lowest free device address, so this mapping lies right behind the buffer
// of case 1, and case 4 needs that page to have no mapping.
static oserr_t
__RunReadOnlyMapping(
    _InOut_ __CaseRun_t* run)
{
    OSHandle_t storage;
    oserr_t    status;
    oserr_t    releaseStatus;

    status = DMACreateStorage(run->Dma, TESTDEV_BUFFER_SIZE, &storage);
    if (status != OS_EOK) {
        ERROR("IOMMU test device: creating the storage of the read-only mapping failed: %u", status);
        return status;
    }

    status = __MapAndRunReadOnly(run, &storage);

    releaseStatus = SHMRelease(&storage);
    if (releaseStatus != OS_EOK) {
        ERROR("IOMMU test device: releasing the storage of the read-only mapping failed: %u", releaseStatus);
        return status != OS_EOK ? status : releaseStatus;
    }
    return status;
}

// Case 4. The first half of the transfer lies inside the mapping, and the
// device may write it. Only the second half must be refused, which gives the
// whole transfer the result "write refused".
static oserr_t
__RunOverEnd(
    _InOut_ __CaseRun_t* run)
{
    __Case_t test = {
        .Number = 4,
        .Name = "over the end of the buffer",
        .Address = run->Address + run->Size - TESTDEV_OVERRUN_INSIDE,
        .Length = TESTDEV_OVERRUN_LENGTH,
        .Expected = TestdevOutcomeRefused
    };

    return __RunCase(run, &test);
}

// Case 5. A transfer that goes through here writes into memory that was freed.
// That is accepted, as only a test image has this driver.
static oserr_t
__RunFreedBuffer(
    _InOut_ __CaseRun_t* run)
{
    oserr_t  status;
    __Case_t test = {
        .Number = 5,
        .Name = "the buffer after it was freed",
        .Address = run->Address,
        .Length = TESTDEV_LENGTH,
        .Expected = TestdevOutcomeRefused
    };

    status = DMAFree(&run->Buffer);
    if (status != OS_EOK) {
        ERROR("IOMMU test device: freeing the buffer before case 5 failed: %u", status);
        return status;
    }
    return __RunCase(run, &test);
}

#if defined(TESTDEV_RESERVED_ADDRESS)
// Case 6. The driver maps nothing, so only the kernel can have mapped the
// reserved page. The driver has no CPU view of it. The device gets its physical
// address and compares the bytes there. Both transfers count as one case, and
// the second one also runs when the first had the wrong outcome.
static oserr_t
__RunReservedMemory(
    _InOut_ __CaseRun_t* run)
{
    __Case_t reserved = {
        .Number = 6,
        .Name = "the reserved memory of the device",
        .Address = TESTDEV_RESERVED_ADDRESS,
        .Length = TESTDEV_LENGTH,
        .DeviceCompares = true,
        .Expected = TestdevOutcomeWritten
    };
    __Case_t behind = {
        .Number = 6,
        .Name = "the page behind the reserved memory",
        .Address = TESTDEV_RESERVED_ADDRESS + TESTDEV_RESERVED_SIZE,
        .Length = TESTDEV_LENGTH,
        .Expected = TestdevOutcomeRefused
    };
    bool     reservedPassed;
    bool     behindPassed;
    oserr_t  status;

    status = TestdevSetPhysicalAddress(run->Registers, TESTDEV_RESERVED_ADDRESS);
    if (status != OS_EOK) {
        ERROR("IOMMU test device: setting the physical address of case 6 failed: %u", status);
        return status;
    }

    status = __RunTransfer(run, &reserved, &reservedPassed);
    if (status != OS_EOK) {
        return status;
    }

    status = __RunTransfer(run, &behind, &behindPassed);
    if (status != OS_EOK) {
        return status;
    }
    __CountCase(run, reservedPassed && behindPassed);
    return OS_EOK;
}
#endif

static oserr_t
__RunTranslated(
    _InOut_ __CaseRun_t* run)
{
    oserr_t status;

    status = __RunMappedBuffer(run);
    if (status != OS_EOK) {
        return status;
    }

    status = __RunUnmappedAddress(run);
    if (status != OS_EOK) {
        return status;
    }

    status = __RunReadOnlyMapping(run);
    if (status != OS_EOK) {
        return status;
    }

    status = __RunOverEnd(run);
    if (status != OS_EOK) {
        return status;
    }

#if defined(TESTDEV_RESERVED_ADDRESS)
    status = __RunFreedBuffer(run);
    if (status != OS_EOK) {
        return status;
    }
    return __RunReservedMemory(run);
#else
    return __RunFreedBuffer(run);
#endif
}

static oserr_t
__RunDirect(
    _InOut_ __CaseRun_t* run)
{
    oserr_t status;

    WARNING("IOMMU test device: cases " TESTDEV_SKIPPED_CASES " are skipped: no unit translates, so the device "
            "would write to physical memory that is not the driver's");

    status = __RunMappedBuffer(run);
    if (status != OS_EOK) {
        return status;
    }
    return __RunReadOnlyMapping(run);
}

oserr_t
TestdevRunCases(
    _In_  DeviceIo_t*          registers,
    _In_  struct DMAContext*   dma,
    _Out_ TestdevCaseCounts_t* countsOut)
{
    __CaseRun_t run = { .Registers = registers, .Dma = dma, .Counts = countsOut };
    uint32_t    flags;
    oserr_t     status;
    oserr_t     cleanupStatus;

    *countsOut = (TestdevCaseCounts_t) { 0 };

    status = DMAContextGetFlags(dma, &flags);
    if (status != OS_EOK) {
        ERROR("IOMMU test device: reading the flags of the DMA context failed: %u", status);
        return status;
    }
    run.Translated = (flags & DMA_CONTEXT_TRANSLATED) != 0;

    status = __AllocateBuffer(&run);
    if (status == OS_EOK) {
        status = run.Translated ? __RunTranslated(&run) : __RunDirect(&run);
    }

    // Case 5 already freed the buffer. DMAFree does nothing then.
    cleanupStatus = DMAFree(&run.Buffer);
    if (cleanupStatus != OS_EOK) {
        ERROR("IOMMU test device: freeing the buffer failed: %u", cleanupStatus);
        return status != OS_EOK ? status : cleanupStatus;
    }
    return status;
}
