// Unrelated service interfaces are outside the recovery fixture.
#include <stdlib.h>
#include <string.h>
// Warning and error lines are counted, so a test can check that each event
// prints one line. Levels 2 and 3 are OSSYSLOGLEVEL_WARNING and _ERROR.
int g_testWarningLines;
int g_testErrorLines;
void OSSysLogWrite(int level, const char* format, ...)
{
    (void)format;
    if (level == 2) {
        g_testWarningLines++;
    } else if (level == 3) {
        g_testErrorLines++;
    }
}
// A time limit for code that must come to an end. When it runs out, the
// program ends with a check line. The calls of the host C library are declared
// here, as its headers do not go together with those of Vali. 14 is SIGALRM.
extern unsigned int alarm(unsigned int);
extern void (*signal(int, void (*)(int)))(int);
extern long write(int, const void*, unsigned long);
extern void _exit(int);
static void
__LimitReached(int number)
{
    static const char line[] = "line 0: the code under test did not come to an end\n";

    (void)number;
    (void)!write(1, line, sizeof(line) - 1);
    _exit(1);
}
void TestLimitStart(unsigned int seconds) { signal(14, __LimitReached); alarm(seconds); }
void TestLimitStop(void) { alarm(0); }
void hashtable_set(void) { }
// The one lookup of the tests is the controller by its device ID. The pipe
// tests set the entry that manager.c expects.
void* g_testControllerIndex;
void* hashtable_get(void) { if (!g_testControllerIndex) { abort(); } return g_testControllerIndex; }
void hashtable_enumerate(void) { abort(); }
void hashtable_construct(void) { abort(); }
void hashtable_destroy(void) { abort(); }
void hashtable_remove(void) { abort(); }
void OSServiceWaitForUsb(void) { abort(); }
void UsbSchedulerResetInternalData(void) { abort(); }
void UsbSchedulerDestroy(void) { abort(); }
// A controller that the driver gives up is halted. The model halts at once.
int g_testHalts;
int XhciHalt(void* controller) { (void)controller; g_testHalts++; return 0; }
// The bounded wait for the command ring to stop sleeps between its checks.
// The fake clock stands still and a sleep returns at once, so the wait ends
// after its number of checks without taking real time. g_testSleeps counts
// the sleeps. A struct timespec is 16 bytes on the hosts that run this.
int g_testSleeps;
int timespec_get(void* time, int base) { memset(time, 0, 16); return base; }
void timespec_add(const void* left, const void* right, void* result) { (void)right; memmove(result, left, 16); }
int usched_job_sleep(const void* until) { (void)until; g_testSleeps++; return 0; }
void usched_job_queue(void) { abort(); }
void usched_is_cancelled(void) { abort(); }
void __errno(void) { abort(); }
void spinlock_init(void) { }
void spinlock_acquire(void) { }
void spinlock_release(void) { }
void eventd(void) { abort(); }
void __crt_get_module_server(void) { abort(); }
void gracht_server_get_aio_handle(void) { abort(); }
void ioset_ctrl(void) { abort(); }
void ioctl(void) { abort(); }
void UsbControllerRegister(void) { abort(); }
void UsbControllerUnregister(void) { abort(); }
void ctt_usbhost_reset_endpoint_response(void) { abort(); }
void ctt_usbhost_configure_hub_response(void) { abort(); }
void DeviceInterruptInitialize(void) { abort(); }
void DeviceInterruptAllocate(void) { abort(); }
void DeviceInterruptSetHandler(void) { abort(); }
void DeviceInterruptAddIoResource(void) { abort(); }
void DeviceInterruptAddMemoryResource(void) { abort(); }
void DeviceInterruptSetDescriptor(void) { abort(); }
void HCIControllerDestroy(void) { abort(); }
