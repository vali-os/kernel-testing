// How processd reads a whole file: the program images (services/processd/pe/cache.c)
// and the symbol maps of its debugger (services/processd/debugger/symbol_loader.c).
// Both have a function __LoadFile. The runner builds this test once for each file.
//
// The file is memory of the test. Opening it, seeking to its end and reading its
// size can each be made to fail. A failure must never give an empty file.
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ddk/utils.h>

static char g_content[] = "contents of the file";
static bool g_failOpen;
static bool g_failSeek;
static bool g_failTell;
static int  g_open;
static int  g_errors;

static FILE*
__TestOpen(
    _In_ const char* path,
    _In_ const char* mode)
{
    (void)path;
    if (g_failOpen) {
        errno = ENOENT;
        return NULL;
    }
    g_open++;
    return fmemopen(&g_content[0], strlen(g_content), mode);
}

static int
__TestSeek(
    _In_ FILE* file,
    _In_ long  offset,
    _In_ int   origin)
{
    if (g_failSeek) {
        errno = EIO;
        return -1;
    }
    return fseek(file, offset, origin);
}

static long
__TestTell(
    _In_ FILE* file)
{
    if (g_failTell) {
        errno = EIO;
        return -1;
    }
    return ftell(file);
}

static int
__TestClose(
    _In_ FILE* file)
{
    g_open--;
    return fclose(file);
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

#define fopen  __TestOpen
#define fseek  __TestSeek
#define ftell  __TestTell
#define fclose __TestClose
#include LOADER_SOURCE
#undef fopen
#undef fseek
#undef ftell
#undef fclose

#ifdef TEST_IMAGES
// The path of an image is an mstring.
#define SOURCE_NAME "images"

char*
mstr_u8(
    _In_ mstring_t* string)
{
    (void)string;
    return strdup("/data/bin/app.run");
}

int
mstr_find_u8(
    _In_ mstring_t*  string,
    _In_ const char* text,
    _In_ int         start)
{
    (void)string;
    (void)text;
    (void)start;
    return -1;
}

oserr_t
PmBootstrapFindRamdiskFile(
    _In_  mstring_t* path,
    _Out_ void**     bufferOut,
    _Out_ size_t*    lengthOut)
{
    abort();
}

static oserr_t
__Load(
    _Out_ void** bufferOut,
    _Out_ long*  lengthOut)
{
    size_t  length = 0;
    oserr_t oserr  = __LoadFile(NULL, bufferOut, &length);

    *lengthOut = (long)length;
    return oserr;
}
#else
#define SOURCE_NAME "symbol maps"

static oserr_t
__Load(
    _Out_ void** bufferOut,
    _Out_ long*  lengthOut)
{
    return __LoadFile("/initfs/maps/app.map", bufferOut, lengthOut);
}
#endif

// Loads the file, which must fail, and leave nothing open or set.
static void
__CheckFailure(
    _In_ oserr_t expected,
    _In_ int     errors)
{
    void* buffer = NULL;
    long  length = 0;

    g_errors = 0;
    assert(__Load(&buffer, &length) == expected);
    assert(buffer == NULL && length == 0);
    assert(g_open == 0 && g_errors == errors);
}

int
main(void)
{
    void* buffer = NULL;
    long  length = 0;

    assert(__Load(&buffer, &length) == OS_EOK);
    assert(length == (long)strlen(g_content) && !memcmp(buffer, g_content, (size_t)length));
    assert(g_open == 0 && g_errors == 0);
    free(buffer);

    g_failOpen = true;
    __CheckFailure(OS_ENOENT, 0);
    g_failOpen = false;

    // The position stays at 0, which reads as the size of an empty file.
    g_failSeek = true;
    __CheckFailure(OS_EUNKNOWN, 1);
    g_failSeek = false;

    g_failTell = true;
    __CheckFailure(OS_EUNKNOWN, 1);
    puts("processd " SOURCE_NAME ": a file that cannot be opened or measured is an error passed");
    return 0;
}
