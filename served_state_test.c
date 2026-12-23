// How served reads its state file and the directory of bundled applications, when
// the reads fail.
//
// Production code compiled here: services/served/server/state.c, with the real
// cJSON, and services/served/server/install.c. The files are memory of the test.
// The parts of served that build and store an application are doubles.
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ddk/utils.h>
#include <io.h>

#define STATE_PATH "/data/served/state.json"
#define STATE_TEXT "{ \"first-boot\": false, \"applications\": [ { \"name\": \"a/b\", \"publisher\": \"a\", " \
                   "\"package\": \"b\", \"major\": 1, \"minor\": 2, \"patch\": 3, \"revision\": 4 } ] }"

static int g_errors;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
}

// The state file. g_openError is the errno of a failed open, and 0 when the file
// can be opened.
static const char* g_text;
static int         g_openError;
static bool        g_failSeek;
static bool        g_failTell;
static bool        g_failRead;
static int         g_open;

static FILE*
__TestOpen(
    _In_ const char* path,
    _In_ const char* mode)
{
    assert(!strcmp(path, STATE_PATH) && !strcmp(mode, "r"));
    if (g_openError != 0) {
        errno = g_openError;
        return NULL;
    }
    g_open++;
    // fmemopen refuses a size of 0, so an empty file is a real one.
    return g_text[0] == '\0' ? tmpfile() : fmemopen((void*)g_text, strlen(g_text), mode);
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

static size_t
__TestRead(
    _In_ void*  buffer,
    _In_ size_t size,
    _In_ size_t count,
    _In_ FILE*  file)
{
    return g_failRead ? 0 : fread(buffer, size, count, file);
}

static int
__TestClose(
    _In_ FILE* file)
{
    g_open--;
    return fclose(file);
}

#define fopen  __TestOpen
#define fseek  __TestSeek
#define ftell  __TestTell
#define fread  __TestRead
#define fclose __TestClose
#include STATE_SOURCE
#undef fopen
#undef fseek
#undef ftell
#undef fread
#undef fclose
#include INSTALL_SOURCE

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }

// An application is only its list entry here.
static struct Application g_application;

struct Application*
ApplicationNew(
    mstring_t* name,
    mstring_t* publisher,
    mstring_t* package,
    int        major,
    int        minor,
    int        patch,
    int        revision)
{
    assert(major == 1 && minor == 2 && patch == 3 && revision == 4);
    return &g_application;
}

mstring_t* mstr_new_u8(const char* text) { return NULL; }
void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

// The test has no real package, so nothing gets past its name.
int chef_package_load(const char* path, struct chef_package** package, struct chef_version** version,
                      struct chef_command** commands, int* count) { abort(); }
void chef_package_free(struct chef_package* package) { abort(); }
void chef_version_free(struct chef_version* version) { abort(); }
void chef_commands_free(struct chef_command* commands, int count) { abort(); }
struct Command* CommandNew(struct Application* application, mstring_t* name, mstring_t* path,
                           mstring_t* arguments, int type) { abort(); }
void ApplicationDelete(struct Application* application) { abort(); }
oserr_t CopyFile(const char* source, const char* destination) { abort(); }
int mstr_cmp(mstring_t* first, mstring_t* second) { abort(); }

// The directory /data/setup: g_entries names, and then the end or an error.
static struct dirent g_entry;
static bool          g_haveDirectory;
static int           g_entries;
static int           g_readError;
static int           g_read;
static int           g_closed;
static int           g_removedDirectories;
static int           g_removedPacks;

struct DIR*
opendir(
    const char* path)
{
    assert(!strcmp(path, "/data/setup"));
    errno = ENOENT;
    return g_haveDirectory ? (struct DIR*)&g_entry : NULL;
}

struct dirent*
readdir(
    struct DIR* directory)
{
    if (g_read == g_entries) {
        errno = g_readError;
        return NULL;
    }
    g_read++;
    // Without a dot this is no package, so the install stops at its name.
    strcpy(&g_entry.d_name[0], "name");
    return &g_entry;
}

int
closedir(
    struct DIR* directory)
{
    // closedir may change errno.
    errno = EBADF;
    g_closed++;
    return 0;
}

int
unlink(
    const char* path)
{
    if (!strcmp(path, "/data/setup")) {
        g_removedDirectories++;
    } else {
        g_removedPacks++;
    }
    return 0;
}

mstring_t* mstr_fmt(const char* format, ...) { return NULL; }
char*      mstr_u8(mstring_t* string) { return strdup("/data/setup/name"); }
void       mstr_delete(mstring_t* string) { }

// Loads the state. Returns the result and checks that the file was closed.
static oserr_t
__Load(
    _In_ const char* text,
    _In_ int         errors)
{
    oserr_t oserr;

    g_text   = text;
    g_errors = 0;
    oserr = StateLoad();
    assert(g_open == 0 && g_errors == errors);
    return oserr;
}

static void
__TestState(void)
{
    // No file: the first boot.
    g_openError = ENOENT;
    assert(__Load(STATE_TEXT, 0) == OS_EOK);
    assert(State()->FirstBoot && State()->Applications.count == 0);

    // The file is there but cannot be opened. The saved applications are not
    // known, so this is no first boot.
    g_openError = EACCES;
    assert(__Load(STATE_TEXT, 1) != OS_EOK);
    g_openError = EINVAL;
    assert(__Load(STATE_TEXT, 1) != OS_EOK);
    g_openError = 0;

    g_failSeek = true;
    assert(__Load(STATE_TEXT, 1) != OS_EOK);
    g_failSeek = false;
    g_failTell = true;
    assert(__Load(STATE_TEXT, 1) != OS_EOK);
    g_failTell = false;
    g_failRead = true;
    assert(__Load(STATE_TEXT, 1) != OS_EOK);
    g_failRead = false;
    assert(__Load("", 1) != OS_EOK);

    assert(__Load(STATE_TEXT, 0) == OS_EOK);
    assert(!State()->FirstBoot && State()->Applications.count == 1);
    puts("served state: only a missing file is a first boot passed");
}

static oserr_t
__Install(
    _In_ int entries,
    _In_ int readError)
{
    g_entries = entries;
    g_readError = readError;
    g_read = g_closed = g_removedDirectories = g_removedPacks = g_errors = 0;
    return InstallBundledApplications();
}

static void
__TestInstall(void)
{
    assert(__Install(0, ENOENT) == OS_EOK && g_closed == 0);
    g_haveDirectory = true;

    // The end of the directory. The two packages are refused, and removed.
    assert(__Install(2, ENOENT) == OS_EOK);
    assert(g_closed == 1 && g_removedPacks == 2 && g_removedDirectories == 1 && g_errors == 2);

    // The directory cannot be read to its end.
    assert(__Install(1, EINVAL) != OS_EOK);
    assert(g_closed == 1 && g_removedPacks == 1 && g_removedDirectories == 0 && g_errors == 2);
    puts("served install: a failed read is not the end of the directory passed");
}

int
main(void)
{
    __TestState();
    __TestInstall();
    return 0;
}
