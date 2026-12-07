// Exercise the libds sparse array: argument checks, bounds, zero-filled
// leaves, caller leaf storage, enumeration, allocation failure, leak checks
// and threads that race reserve against reserve and against lookup.
#ifndef SPARSE_ARRAY_SOURCE
#define SPARSE_ARRAY_SOURCE "../librt/libds/sparse_array.c"
#endif
#include SPARSE_ARRAY_SOURCE
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The two planned users. The interrupt table: 24-byte entries, 256 per leaf,
// 10240 entries (40 leaves) with leaf 0 in static storage. The SMMUv3 slot
// records: 32-byte records, 128 per leaf, 16384 slots.
#define IRQ_ELEMENT_SIZE   24U
#define IRQ_LEAF_ELEMENTS  256U
#define IRQ_CAPACITY       10240U
#define IRQ_LEAF_COUNT     40U
#define SMMU_ELEMENT_SIZE  32U
#define SMMU_LEAF_ELEMENTS 128U
#define SMMU_CAPACITY      16384U

#define WRITER_THREADS 6
#define READER_THREADS 2
#define RACE_ROUNDS    40
#define RACE_INDICES   64
#define TRACKED_BLOCKS 1024

// Allocation hooks. Every live block is tracked so dsfree can refuse a
// pointer libds did not get from dsalloc (a caller leaf or static storage).
// New blocks are filled with 0xA5 so a missing zero fill shows.
static pthread_mutex_t g_allocLock = PTHREAD_MUTEX_INITIALIZER;
static void*           g_blocks[TRACKED_BLOCKS];
static size_t          g_allocCount;
static size_t          g_freeCount;
static int             g_failAllocs;

void* dsalloc(size_t size)
{
    void* block = NULL;
    size_t i;

    pthread_mutex_lock(&g_allocLock);
    if (g_failAllocs > 0) {
        g_failAllocs--;
        pthread_mutex_unlock(&g_allocLock);
        return NULL;
    }
    block = malloc(size);
    CHECK(block != NULL);
    memset(block, 0xA5, size);
    for (i = 0; i < TRACKED_BLOCKS && g_blocks[i] != NULL; i++);
    CHECK(i < TRACKED_BLOCKS);
    g_blocks[i] = block;
    g_allocCount++;
    pthread_mutex_unlock(&g_allocLock);
    return block;
}

void dsfree(void* pointer)
{
    size_t i;

    pthread_mutex_lock(&g_allocLock);
    for (i = 0; i < TRACKED_BLOCKS && g_blocks[i] != pointer; i++);
    CHECK(pointer != NULL && i < TRACKED_BLOCKS);
    g_blocks[i] = NULL;
    g_freeCount++;
    pthread_mutex_unlock(&g_allocLock);
    free(pointer);
}

static size_t __Live(void)
{
    size_t live;

    pthread_mutex_lock(&g_allocLock);
    live = g_allocCount - g_freeCount;
    pthread_mutex_unlock(&g_allocLock);
    return live;
}

static bool __IsZero(const void* element, size_t size)
{
    const uint8_t* bytes = element;

    for (size_t i = 0; i < size; i++) {
        if (bytes[i] != 0) return false;
    }
    return true;
}

static void __ConstructChecks(void)
{
    sparse_array_leaf_t leaves[4];
    sparse_array_t array;
    size_t huge = (size_t)1 << (sizeof(size_t) * 8 - 3);

    CHECK(sparse_array_construct(NULL, 8, 4, 16) == -1 && errno == EINVAL);
    CHECK(sparse_array_construct(&array, 0, 4, 16) == -1 && errno == EINVAL);
    CHECK(sparse_array_construct(&array, 12, 4, 16) == -1 && errno == EINVAL);
    CHECK(sparse_array_construct(&array, 8, 0, 16) == -1 && errno == EINVAL);
    CHECK(sparse_array_construct(&array, 8, 3, 16) == -1 && errno == EINVAL);
    CHECK(sparse_array_construct(&array, 8, 4, 0) == -1 && errno == EINVAL);
    // 16 * 2^61 bytes per leaf does not fit in size_t on a 64-bit host.
    CHECK(sparse_array_construct(&array, 16, huge, 16) == -1 && errno == EINVAL);
    CHECK(sparse_array_construct_static(&array, 8, 4, 16, NULL, 4) == -1 && errno == EINVAL);
    CHECK(sparse_array_construct_static(&array, 8, 4, 17, leaves, 4) == -1 && errno == EINVAL);
    CHECK(sparse_array_construct_static(&array, 8, 4, 16, leaves, 4) == 0);
    CHECK(array.leaf_count == 4 && array.leaf_shift == 2 && array.storage == SPARSE_ARRAY_STORAGE_EXTERNAL);
    sparse_array_destroy(&array);
    CHECK(__Live() == 0);

    g_failAllocs = 1;
    CHECK(sparse_array_construct(&array, 8, 4, 16) == -1 && errno == ENOMEM);
    CHECK(__Live() == 0);
    CHECK(sparse_array_construct(&array, 8, 1, 1) == 0 && array.leaf_count == 1 && array.leaf_shift == 0);
    CHECK(array.storage == SPARSE_ARRAY_STORAGE_ALLOCATED && __Live() == 1);
    sparse_array_destroy(&array);
    CHECK(__Live() == 0);
}

// Reserve and look up across a fixture, then check that every address stays
// the same after many more leaves were added.
static void __Addresses(size_t elementSize, size_t leafElements, size_t capacity)
{
    const size_t probes[] = { 0, 1, leafElements - 1, leafElements, 2 * leafElements - 1,
                              capacity / 2, capacity - leafElements, capacity - 1 };
    void* first[sizeof(probes) / sizeof(probes[0])];
    sparse_array_t array;
    size_t leaves;
    size_t baseline;
    void* element;
    void* again;
    unsigned int i;

    baseline = __Live();
    CHECK(sparse_array_construct(&array, elementSize, leafElements, capacity) == 0);
    for (i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        CHECK(sparse_array_lookup(&array, probes[i]) == NULL);
    }

    for (i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        CHECK(sparse_array_reserve(&array, probes[i], &first[i]) == 0);
        CHECK(((uintptr_t)first[i] % SPARSE_ARRAY_ALIGNMENT) == 0);
        CHECK(sparse_array_lookup(&array, probes[i]) == first[i]);
        CHECK(__IsZero(first[i], elementSize));
        memset(first[i], 0x5A, elementSize);
    }
    // Neighbours inside one leaf are element_size apart.
    CHECK((uint8_t*)first[1] - (uint8_t*)first[0] == (ptrdiff_t)elementSize);
    CHECK((uint8_t*)first[2] - (uint8_t*)first[0] == (ptrdiff_t)((leafElements - 1) * elementSize));

    // Every leaf, then the probes again: same addresses, contents kept.
    for (size_t index = 0; index < capacity; index += leafElements / 2) {
        CHECK(sparse_array_reserve(&array, index, &element) == 0);
    }
    leaves = capacity / leafElements;
    CHECK(__Live() == baseline + 1 + leaves);
    for (i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        CHECK(sparse_array_reserve(&array, probes[i], &again) == 0 && again == first[i]);
        CHECK(sparse_array_lookup(&array, probes[i]) == first[i]);
        CHECK(((uint8_t*)again)[elementSize - 1] == 0x5A);
    }

    // Out of range: nothing allocated, output untouched.
    element = &array;
    CHECK(sparse_array_lookup(&array, capacity) == NULL);
    CHECK(sparse_array_lookup(&array, SIZE_MAX) == NULL);
    CHECK(sparse_array_reserve(&array, capacity, &element) == -1 && errno == ERANGE && element == &array);
    CHECK(sparse_array_reserve(&array, SIZE_MAX, &element) == -1 && errno == ERANGE);
    CHECK(sparse_array_reserve(&array, 0, NULL) == -1 && errno == EINVAL);
    CHECK(__Live() == baseline + 1 + leaves);
    sparse_array_destroy(&array);
    CHECK(__Live() == baseline && array.leaves == NULL);
    CHECK(sparse_array_lookup(&array, 0) == NULL);
}

// A capacity that ends inside a leaf: indices past it return NULL even
// though their leaf exists, and enumerate stops at the capacity.
static int __CollectIndex(size_t index, void* element, void* context)
{
    size_t* state = context;

    // state[0]: count, state[1]: last index + 1 (0 before the first call).
    CHECK(state[1] == 0 || index >= state[1]);
    CHECK(__IsZero(element, 8));
    state[0]++;
    state[1] = index + 1;
    return 0;
}

static void __PartialLastLeaf(void)
{
    sparse_array_t array;
    size_t state[2] = { 0, 0 };
    void* element;

    CHECK(sparse_array_construct(&array, IRQ_ELEMENT_SIZE, IRQ_LEAF_ELEMENTS, 1000) == 0);
    CHECK(array.leaf_count == 4);
    CHECK(sparse_array_reserve(&array, 999, &element) == 0);
    CHECK(sparse_array_lookup(&array, 999) == element && sparse_array_lookup(&array, 768) != NULL);
    CHECK(sparse_array_lookup(&array, 1000) == NULL && sparse_array_lookup(&array, 1023) == NULL);
    CHECK(sparse_array_reserve(&array, 1000, &element) == -1 && errno == ERANGE);
    CHECK(sparse_array_reserve(&array, 1023, &element) == -1 && errno == ERANGE);
    sparse_array_enumerate(&array, __CollectIndex, state);
    CHECK(state[0] == 1000 - 768 && state[1] == 1000);
    sparse_array_destroy(&array);
    CHECK(__Live() == 0);
}

// The interrupt table shape: static top level, static leaf 0.
static sparse_array_leaf_t g_staticLeaves[IRQ_LEAF_COUNT];
static uint64_t            g_staticLeaf[IRQ_LEAF_ELEMENTS * IRQ_ELEMENT_SIZE / 8];
static uint64_t            g_otherLeaf[IRQ_LEAF_ELEMENTS * IRQ_ELEMENT_SIZE / 8];

static void __CallerStorage(void)
{
    sparse_array_t array;
    void* element;

    CHECK(sparse_array_construct_static(&array, IRQ_ELEMENT_SIZE, IRQ_LEAF_ELEMENTS, IRQ_CAPACITY,
                                        g_staticLeaves, IRQ_LEAF_COUNT) == 0);
    CHECK(array.leaf_count == IRQ_LEAF_COUNT && __Live() == 0);
    CHECK(sparse_array_set(&array, 0, g_staticLeaf) == 0);
    CHECK(sparse_array_lookup(&array, 0) == (void*)g_staticLeaf);
    CHECK(sparse_array_lookup(&array, 255) == (uint8_t*)g_staticLeaf + 255 * IRQ_ELEMENT_SIZE);
    CHECK(sparse_array_reserve(&array, 5, &element) == 0);
    CHECK(element == (uint8_t*)g_staticLeaf + 5 * IRQ_ELEMENT_SIZE && __Live() == 0);

    // Refused: present, out of range, misaligned, missing.
    CHECK(sparse_array_set(&array, 0, g_otherLeaf) == -1 && errno == EEXIST);
    CHECK(sparse_array_lookup(&array, 0) == (void*)g_staticLeaf);
    CHECK(sparse_array_set(&array, IRQ_LEAF_COUNT, g_otherLeaf) == -1 && errno == ERANGE);
    CHECK(sparse_array_set(&array, 1, (uint8_t*)g_otherLeaf + 4) == -1 && errno == EINVAL);
    CHECK(sparse_array_set(&array, 1, NULL) == -1 && errno == EINVAL);
    CHECK(sparse_array_lookup(&array, 256) == NULL);

    // An allocated leaf blocks set as well.
    CHECK(sparse_array_reserve(&array, IRQ_CAPACITY - 1, &element) == 0 && __Live() == 1);
    CHECK(sparse_array_set(&array, IRQ_LEAF_COUNT - 1, g_otherLeaf) == -1 && errno == EEXIST);

    // A second caller leaf in the middle, then destroy: only the one
    // allocated leaf is freed. dsfree refuses the static blocks.
    CHECK(sparse_array_set(&array, 7, g_otherLeaf) == 0);
    CHECK(sparse_array_lookup(&array, 7 * 256 + 3) == (uint8_t*)g_otherLeaf + 3 * IRQ_ELEMENT_SIZE);
    sparse_array_destroy(&array);
    CHECK(__Live() == 0);
}

typedef struct __EnumState {
    size_t Calls;
    size_t Last;
    size_t StopAfter;
} __EnumState_t;

static int __Ordered(size_t index, void* element, void* context)
{
    __EnumState_t* state = context;

    CHECK(state->Calls == 0 || index > state->Last);
    state->Last = index;
    state->Calls++;
    return state->StopAfter != 0 && state->Calls == state->StopAfter;
}

static void __Enumerate(void)
{
    sparse_array_t array;
    __EnumState_t state = { 0 };
    void* element;

    CHECK(sparse_array_construct(&array, SMMU_ELEMENT_SIZE, SMMU_LEAF_ELEMENTS, SMMU_CAPACITY) == 0);
    sparse_array_enumerate(&array, __Ordered, &state);
    CHECK(state.Calls == 0);

    // Reserve leaves out of order: 100, 3, 127 (the last leaf), 0.
    CHECK(sparse_array_reserve(&array, 100 * 128 + 7, &element) == 0);
    CHECK(sparse_array_reserve(&array, 3 * 128, &element) == 0);
    CHECK(sparse_array_reserve(&array, SMMU_CAPACITY - 1, &element) == 0);
    CHECK(sparse_array_reserve(&array, 1, &element) == 0);
    sparse_array_enumerate(&array, __Ordered, &state);
    CHECK(state.Calls == 4 * SMMU_LEAF_ELEMENTS && state.Last == SMMU_CAPACITY - 1);

    // Stop inside the second present leaf.
    memset(&state, 0, sizeof(state));
    state.StopAfter = SMMU_LEAF_ELEMENTS + 2;
    sparse_array_enumerate(&array, __Ordered, &state);
    CHECK(state.Calls == SMMU_LEAF_ELEMENTS + 2 && state.Last == 3 * 128 + 1);

    // Stop on the very first element.
    memset(&state, 0, sizeof(state));
    state.StopAfter = 1;
    sparse_array_enumerate(&array, __Ordered, &state);
    CHECK(state.Calls == 1 && state.Last == 0);
    sparse_array_destroy(&array);
    CHECK(__Live() == 0);
}

static void __AllocationFailure(void)
{
    sparse_array_t array;
    void* element = NULL;
    void* kept;

    CHECK(sparse_array_construct(&array, SMMU_ELEMENT_SIZE, SMMU_LEAF_ELEMENTS, SMMU_CAPACITY) == 0);
    CHECK(sparse_array_reserve(&array, 10, &kept) == 0);
    g_failAllocs = 1;
    CHECK(sparse_array_reserve(&array, 5000, &element) == -1 && errno == ENOMEM && element == NULL);
    CHECK(sparse_array_lookup(&array, 5000) == NULL);
    CHECK(atomic_load(&array.leaves[5000 / 128]) == 0 && __Live() == 2);
    // A reserve inside an existing leaf needs no allocation.
    g_failAllocs = 1;
    CHECK(sparse_array_reserve(&array, 11, &element) == 0 && element == (uint8_t*)kept + 32);
    g_failAllocs = 0;
    CHECK(sparse_array_reserve(&array, 5000, &element) == 0 && __Live() == 3);
    sparse_array_destroy(&array);
    CHECK(__Live() == 0);
}

// Threads: writers race reserve on a few neighbouring leaves (several writers
// per leaf), readers spin on lookup. Afterwards every writer must have seen
// the same address per index, and exactly one leaf per present slot is live.
typedef struct __Race {
    sparse_array_t    Array;
    pthread_barrier_t Start;
    _Atomic(int)      WritersDone;
    _Atomic(int)      Stores;
    void*             Seen[WRITER_THREADS][RACE_INDICES];
} __Race_t;

typedef struct __RaceThread {
    __Race_t* Race;
    int       Number;
} __RaceThread_t;

// Indices spread over leaves 0..3 of a 128-element leaf, in an order that
// differs per writer so writers collide on the same and on different leaves.
static size_t __RaceIndex(int writer, int step)
{
    int position = (step * 7 + writer * 13) % RACE_INDICES;

    return (size_t)(position % 4) * SMMU_LEAF_ELEMENTS + (size_t)(position / 4) * 5;
}

static void* __Writer(void* argument)
{
    __RaceThread_t* thread = argument;
    __Race_t* race = thread->Race;
    _Atomic(uint64_t)* value;
    void* element;
    int step;

    pthread_barrier_wait(&race->Start);
    for (step = 0; step < RACE_INDICES; step++) {
        size_t index = __RaceIndex(thread->Number, step);

        CHECK(sparse_array_reserve(&race->Array, index, &element) == 0);
        race->Seen[thread->Number][(step * 7 + thread->Number * 13) % RACE_INDICES] = element;
        // Word 0 is the only field ever written, and only atomically: 0
        // before, index + 1 after. The other bytes must stay zero.
        value = element;
        atomic_store_explicit(value, index + 1, memory_order_relaxed);
        atomic_fetch_add(&race->Stores, 1);
    }
    atomic_fetch_add(&race->WritersDone, 1);
    return NULL;
}

static void* __Reader(void* argument)
{
    __RaceThread_t* thread = argument;
    __Race_t* race = thread->Race;
    _Atomic(uint64_t)* value;
    uint8_t* element;
    uint64_t seen;
    int step = 0;

    pthread_barrier_wait(&race->Start);
    while (atomic_load(&race->WritersDone) != WRITER_THREADS) {
        size_t index = __RaceIndex(thread->Number, step);

        step = (step + 1) % RACE_INDICES;
        element = sparse_array_lookup(&race->Array, index);
        if (element == NULL) continue;
        value = (_Atomic(uint64_t)*)element;
        seen = atomic_load_explicit(value, memory_order_relaxed);
        CHECK(seen == 0 || seen == index + 1);
        CHECK(__IsZero(element + 8, SMMU_ELEMENT_SIZE - 8));
    }
    return NULL;
}

static void __Concurrency(void)
{
    pthread_t threads[WRITER_THREADS + READER_THREADS];
    __RaceThread_t arguments[WRITER_THREADS + READER_THREADS];
    __Race_t* race;
    size_t allocations;
    int round;
    int i;
    int j;

    race = calloc(1, sizeof(*race));
    CHECK(race != NULL);
    for (round = 0; round < RACE_ROUNDS; round++) {
        memset(race, 0, sizeof(*race));
        CHECK(sparse_array_construct(&race->Array, SMMU_ELEMENT_SIZE, SMMU_LEAF_ELEMENTS, SMMU_CAPACITY) == 0);
        CHECK(pthread_barrier_init(&race->Start, NULL, WRITER_THREADS + READER_THREADS) == 0);
        pthread_mutex_lock(&g_allocLock);
        allocations = g_allocCount;
        pthread_mutex_unlock(&g_allocLock);
        for (i = 0; i < WRITER_THREADS + READER_THREADS; i++) {
            arguments[i].Race = race;
            arguments[i].Number = i;
            CHECK(pthread_create(&threads[i], NULL, i < WRITER_THREADS ? __Writer : __Reader, &arguments[i]) == 0);
        }
        for (i = 0; i < WRITER_THREADS + READER_THREADS; i++) {
            CHECK(pthread_join(threads[i], NULL) == 0);
        }
        CHECK(pthread_barrier_destroy(&race->Start) == 0);

        // Same address for an index in every writer, and it matches lookup.
        for (j = 0; j < RACE_INDICES; j++) {
            size_t index = (size_t)(j % 4) * SMMU_LEAF_ELEMENTS + (size_t)(j / 4) * 5;

            for (i = 0; i < WRITER_THREADS; i++) {
                CHECK(race->Seen[i][j] == race->Seen[0][j]);
            }
            CHECK(sparse_array_lookup(&race->Array, index) == race->Seen[0][j]);
        }
        CHECK(atomic_load(&race->Stores) == WRITER_THREADS * RACE_INDICES);

        // Leaves 0..3 plus the top level are live. Every extra allocation
        // lost a race and was freed by its caller.
        CHECK(__Live() == 1 + 4);
        pthread_mutex_lock(&g_allocLock);
        CHECK(g_allocCount - allocations >= 4);
        pthread_mutex_unlock(&g_allocLock);
        sparse_array_destroy(&race->Array);
        CHECK(__Live() == 0);
    }
    free(race);
}

int main(void)
{
    __ConstructChecks();
    __Addresses(IRQ_ELEMENT_SIZE, IRQ_LEAF_ELEMENTS, IRQ_CAPACITY);
    __Addresses(SMMU_ELEMENT_SIZE, SMMU_LEAF_ELEMENTS, SMMU_CAPACITY);
    __PartialLastLeaf();
    __CallerStorage();
    __Enumerate();
    __AllocationFailure();
    __Concurrency();
    printf("sparse array: all tests passed\n");
    return 0;
}
