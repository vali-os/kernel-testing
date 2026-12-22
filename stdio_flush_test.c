// Exercise io_buffer_flush_all with the target headers. exit() and fflush(NULL)
// flush every descriptor in the stdio table. Only descriptors opened as a
// FILE have a stream. I/O sets, events, sockets and IPC links do not, and
// must be skipped instead of dereferenced.
//
// Also exercise io_buffer_allocate: streams on files get the larger
// FILE_STREAM_BUFFER_SIZE buffer, other streams get BUFSIZ, and unbuffered
// streams use their one-character buffer.
#ifndef FILE_STREAM_SOURCE
#define FILE_STREAM_SOURCE "../librt/libc/stdio/core/file_stream.c"
#endif
#include FILE_STREAM_SOURCE
#include "../librt/libds/hashtable.c"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

#define MAX_FLUSHES 4

static hashtable_t    g_handles;
static stdio_handle_t g_streamHandle;
static stdio_handle_t g_cleanHandle;
static stdio_handle_t g_eventHandle;
static FILE           g_stream;
static FILE           g_cleanStream;
static FILE*          g_flushed[MAX_FLUSHES];
static unsigned int   g_flushCount;
static int            g_enumerating;
static int            g_uses;

int*
__errno(void)
{
    static int error;

    return &error;
}

void
_assert_panic(const char* message)
{
    puts(message);
    abort();
}

void*
dsalloc(size_t size)
{
    return malloc(size);
}

void
dsfree(void* memory)
{
    free(memory);
}

// The real function holds the table lock while it calls match.
stdio_handle_t*
stdio_handle_find(int after, stdio_handle_matchfn match, unsigned int flags)
{
    struct stdio_object_entry* entry;
    stdio_handle_t*            handle = NULL;
    int                        iod;

    CHECK(g_uses == 0);
    g_enumerating = 1;
    for (iod = after + 1; iod < 16 && handle == NULL; iod++) {
        entry = hashtable_get(&g_handles, &(struct stdio_object_entry) { .id = iod });
        if (entry != NULL && match(entry->handle, flags)) {
            handle = entry->handle;
            g_uses++;
        }
    }
    g_enumerating = 0;
    return handle;
}

void
stdio_handle_release(stdio_handle_t* handle)
{
    if (handle == NULL) {
        return;
    }
    CHECK(g_uses == 1);
    g_uses--;
}

FILE*
stdio_handle_stream(stdio_handle_t* handle)
{
    CHECK(g_uses == 1);
    return handle->Stream;
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    (void)level;
    (void)format;
    abort();
}

int
fflush(FILE* stream)
{
    CHECK(!g_enumerating && g_uses == 1);
    CHECK(g_flushCount < MAX_FLUSHES);
    g_flushed[g_flushCount++] = stream;
    return 0;
}

// Only the buffer helpers that are not tested here use these.
int
write(int iod, const void* buffer, unsigned int length)
{
    (void)iod;
    (void)buffer;
    (void)length;
    abort();
}

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    (void)mutex;
    abort();
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    (void)mutex;
    abort();
}

int
usched_mtx_trylock(struct usched_mtx* mutex)
{
    (void)mutex;
    abort();
}

stdio_handle_t*
stdio_handle_acquire(int iod)
{
    struct stdio_object_entry* entry;

    entry = hashtable_get(&g_handles, &(struct stdio_object_entry) { .id = iod });
    if (entry == NULL) {
        return NULL;
    }
    g_uses++;
    return entry->handle;
}

unsigned int
stdio_handle_signature(stdio_handle_t* handle)
{
    return handle != NULL ? handle->Signature : 0;
}

static uint64_t
__Hash(const void* element)
{
    return (uint64_t)((const struct stdio_object_entry*)element)->id;
}

static int
__Compare(const void* element1, const void* element2)
{
    return ((const struct stdio_object_entry*)element1)->id ==
           ((const struct stdio_object_entry*)element2)->id ? 0 : -1;
}

// Allocates a buffer for a fresh stream on descriptor iod and checks its size.
static void
test_buffer_size(int iod, uint16_t mode, int expectedSize)
{
    FILE stream = { .IOD = iod, .BufferMode = mode };

    io_buffer_allocate(&stream);
    CHECK(stream.BufferSize == expectedSize);
    CHECK(stream.Current == stream.Base && stream.BytesValid == 0);
    if (mode == _IONBF) {
        CHECK(stream.Base == (char*)&stream._charbuf && !(stream.Flags & _IOMYBUF));
    } else {
        CHECK(stream.Base != NULL && (stream.Flags & _IOMYBUF));
        free(stream.Base);
    }
}

static void
test_buffer_sizes(void)
{
    static stdio_handle_t fileHandle = { .IOD = 6, .Signature = FILE_SIGNATURE };
    static stdio_handle_t pipeHandle = { .IOD = 7, .Signature = PIPE_SIGNATURE };

    hashtable_set(&g_handles, &(struct stdio_object_entry) { .id = 6, .handle = &fileHandle });
    hashtable_set(&g_handles, &(struct stdio_object_entry) { .id = 7, .handle = &pipeHandle });
    CHECK(FILE_STREAM_BUFFER_SIZE > BUFSIZ);
    test_buffer_size(6, _IOFBF, FILE_STREAM_BUFFER_SIZE);
    test_buffer_size(6, _IOLBF, FILE_STREAM_BUFFER_SIZE);
    test_buffer_size(7, _IOFBF, BUFSIZ);
    test_buffer_size(8, _IOFBF, BUFSIZ);
    test_buffer_size(-1, _IOFBF, BUFSIZ);
    test_buffer_size(6, _IONBF, sizeof(uint32_t));
}

int
main(void)
{
    CHECK(hashtable_construct(&g_handles, 0, sizeof(struct stdio_object_entry), __Hash, __Compare) == 0);

    // A modified stream, a stream without changes, and an event descriptor
    // without a stream.
    g_stream.Flags = _IOMOD;
    g_streamHandle.IOD = 3;
    g_cleanHandle.IOD = 4;
    g_eventHandle.IOD = 5;
    g_streamHandle.Stream = &g_stream;
    g_cleanHandle.Stream = &g_cleanStream;
    g_eventHandle.Stream = NULL;
    hashtable_set(&g_handles, &(struct stdio_object_entry) { .id = 3, .handle = &g_streamHandle });
    hashtable_set(&g_handles, &(struct stdio_object_entry) { .id = 4, .handle = &g_cleanHandle });
    hashtable_set(&g_handles, &(struct stdio_object_entry) { .id = 5, .handle = &g_eventHandle });

    // fflush(NULL) flushes modified streams only.
    io_buffer_flush_all(_IOMOD);
    CHECK(g_flushCount == 1 && g_flushed[0] == &g_stream);
    CHECK(g_uses == 0);

    // exit() flushes every stream with any flag set, and skips the event
    // descriptor. It used to read the flags of its NULL stream and crash the
    // exiting process.
    g_flushCount = 0;
    g_cleanStream.Flags = _IORD;
    io_buffer_flush_all(0xFFFFU);
    CHECK(g_flushCount == 2);
    CHECK((g_flushed[0] == &g_stream && g_flushed[1] == &g_cleanStream) ||
          (g_flushed[0] == &g_cleanStream && g_flushed[1] == &g_stream));

    test_buffer_sizes();
    CHECK(g_uses == 0);
    hashtable_destroy(&g_handles);
    puts("io_buffer_flush_all: streams flushed, descriptors without a stream skipped passed");
    puts("io_buffer_allocate: file streams, other streams, strange and unbuffered streams sized passed");
    return 0;
}
