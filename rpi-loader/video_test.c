// Host test of the Raspberry Pi loader's boot framebuffer (boot/rpi/loader/video.c).
// The test supplies the mailbox registers and the counter, and plays the
// firmware: it reads each property message the loader sends, answers its
// tags the way the scenario asks, and queues the answer word. The memory
// map reservation is recorded instead of performed; test_platform.py covers
// DeviceTreeReserveMemoryWithAttributes itself.
#include "loader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\n", __LINE__, #condition); exit(1); } } while (0)

// Mailbox register offsets and the property channel, as the firmware sees them.
#define MAIL0_READ    0x00U
#define MAIL0_STATUS  0x18U
#define MAIL1_WRITE   0x20U
#define MAIL1_STATUS  0x38U
#define STATUS_FULL   0x80000000U
#define STATUS_EMPTY  0x40000000U
#define CHANNEL       8U

#define PI4_MAILBOX 0xFE00B880ULL
#define PI5_MAILBOX 0x107C013880ULL

// How the fake firmware answers. Each field is the value it writes back.
struct Scenario {
    uint32_t DisplayWidth;
    uint32_t DisplayHeight;
    uint32_t Depth;         // 0 means the requested depth.
    uint32_t PixelOrder;
    uint32_t Base;          // As the firmware reports it, alias bits included.
    uint32_t Size;          // 0 means pitch * height.
    uint32_t Pitch;         // 0 means width * bytes per pixel.
    uint32_t BufferCode;
    int      Refuse32;      // A message that asks for 32 bits is refused.
    int      NeverAnswer;   // The write mailbox stays full.
    int      StaleAnswer;   // An unrelated answer waits before the real one.
    oserr_t  ReserveStatus;
};

static struct Scenario g_scenario;
static uint64_t        g_mailboxBase;
static uint32_t        g_answers[4];
static unsigned int    g_answerCount;
static unsigned int    g_writes;
static uint32_t        g_lastRequest;
static uint32_t        g_requestedWidth;
static uint32_t        g_requestedHeight;
static uint32_t        g_requestedOrder;
static uint32_t        g_requestedDepths[4];
static unsigned int    g_depthRequests;
static uint32_t        g_answeredDepth;
static uint64_t        g_counter;

static struct {
    unsigned int Calls;
    uint64_t     Base;
    uint64_t     Length;
    uint64_t     Attributes;
} g_reserve;

// A firmware DTB header with totalsize 0x1000, read by video.c.
static unsigned char g_dtb[0x1000] __attribute__((aligned(8))) = {
    0xd0, 0x0d, 0xfe, 0xed, 0x00, 0x00, 0x10, 0x00
};

uint64_t
RpiCounterValue(void)
{
    return g_counter++;
}

uint64_t
RpiCounterFrequency(void)
{
    // A 1 kHz counter gives every wait a limit of 1000 reads.
    return 1000;
}

// Answers every tag of the message at address, the way the scenario says.
static void
__FirmwareAnswer(
    uint32_t* message)
{
    uint32_t words = message[0] / 4;
    uint32_t index = 2;
    uint32_t bufferCode = g_scenario.BufferCode;

    CHECK(message[1] == 0 && words >= 3 && message[words - 1] == 0);
    while (index < words - 1) {
        uint32_t  tag = message[index];
        uint32_t  valueWords = message[index + 1] / 4;
        uint32_t* value = &message[index + 3];
        uint32_t  pitch;

        CHECK(message[index + 2] == 0);
        switch (tag) {
            case 0x00040003:
                value[0] = g_scenario.DisplayWidth;
                value[1] = g_scenario.DisplayHeight;
                break;
            case 0x00048003:
                g_requestedWidth = value[0];
                g_requestedHeight = value[1];
                break;
            case 0x00048004:
                CHECK(value[0] == g_requestedWidth && value[1] == g_requestedHeight);
                break;
            case 0x00048009:
                CHECK(value[0] == 0 && value[1] == 0);
                break;
            case 0x00048005:
                CHECK(g_depthRequests < 4);
                g_requestedDepths[g_depthRequests++] = value[0];
                if (g_scenario.Refuse32 && value[0] == 32) {
                    bufferCode = 0x80000001U;
                }
                g_answeredDepth = g_scenario.Depth ? g_scenario.Depth : value[0];
                value[0] = g_answeredDepth;
                break;
            case 0x00048006:
                g_requestedOrder = value[0];
                value[0] = g_scenario.PixelOrder;
                break;
            case 0x00040001:
                CHECK(value[0] == 4096);
                pitch = g_scenario.Pitch ? g_scenario.Pitch : g_requestedWidth * (g_answeredDepth / 8);
                value[0] = g_scenario.Base;
                value[1] = g_scenario.Size ? g_scenario.Size : pitch * g_requestedHeight;
                break;
            case 0x00040008:
                value[0] = g_scenario.Pitch ? g_scenario.Pitch : g_requestedWidth * (g_answeredDepth / 8);
                break;
            default:
                CHECK(0);
        }
        message[index + 2] = 0x80000000U | valueWords * 4;
        index += 3 + valueWords;
    }
    message[1] = bufferCode;
}

uint32_t
RpiMmioRead32(
    uint64_t address)
{
    CHECK(address >= g_mailboxBase && address < g_mailboxBase + 0x40);
    switch (address - g_mailboxBase) {
        case MAIL1_STATUS:
            return g_scenario.NeverAnswer ? STATUS_FULL : 0;
        case MAIL0_STATUS:
            return g_answerCount ? 0 : STATUS_EMPTY;
        case MAIL0_READ: {
            uint32_t answer;
            CHECK(g_answerCount > 0);
            answer = g_answers[0];
            memmove(&g_answers[0], &g_answers[1], sizeof(g_answers) - sizeof(g_answers[0]));
            g_answerCount--;

            // The firmware writes its answer before it posts the answer word,
            // and not earlier. A loader that takes a stale word reads the
            // message before it is answered.
            if (answer == g_lastRequest) {
                __FirmwareAnswer((uint32_t*)(uintptr_t)(answer & 0x3FFFFFF0U));
            }
            return answer;
        }
        default:
            CHECK(0);
            return 0;
    }
}

void
RpiMmioWrite32(
    uint64_t address,
    uint32_t value)
{
    CHECK(address == g_mailboxBase + MAIL1_WRITE);
    CHECK((value & 0xF) == CHANNEL);
    g_writes++;
    g_lastRequest = value;

    // The firmware strips the alias bits to find the message in RAM. It
    // answers when the loader reads the answer word, see RpiMmioRead32.
    if (g_scenario.StaleAnswer && g_answerCount == 0) {
        g_answers[g_answerCount++] = 0x12345678;
    }
    g_answers[g_answerCount++] = value;
}

oserr_t
DeviceTreeReserveMemoryWithAttributes(
    struct RpiBootContext* context,
    uint64_t               physicalBase,
    uint64_t               length,
    uint64_t               attributes)
{
    g_reserve.Calls++;
    g_reserve.Base = physicalBase;
    g_reserve.Length = length;
    g_reserve.Attributes = attributes;
    if (g_scenario.ReserveStatus != OS_EOK) {
        context->MemoryMapCount = 0;
        return g_scenario.ReserveStatus;
    }
    context->MemoryMapCount = 7;
    return OS_EOK;
}

static struct RpiBootContext*
__Reset(
    unsigned int board)
{
    static struct RpiBootContext context;

    memset(&context, 0, sizeof(context));
    memset(&g_reserve, 0, sizeof(g_reserve));
    g_scenario = (struct Scenario) {
        .DisplayWidth = 1920, .DisplayHeight = 1080, .Depth = 32, .PixelOrder = 0,
        .Base = 0xFE400000U, .BufferCode = 0x80000000U, .ReserveStatus = OS_EOK
    };
    g_mailboxBase = board == 4 ? PI4_MAILBOX : PI5_MAILBOX;
    g_answerCount = 0;
    g_writes = 0;
    g_requestedWidth = g_requestedHeight = 0;
    g_requestedOrder = 99;
    g_depthRequests = 0;
    g_answeredDepth = 0;
    context.Board = board;
    context.DtbPhysical = (uintptr_t)g_dtb;
    context.Kernel.ImageLength = 0x21000;
    context.MemoryMapCount = 5;
    context.BootInformation.Memory.NumberOfEntries = 5;
    return &context;
}

// Checks that no framebuffer was described or reserved.
static void
__CheckNoFramebuffer(
    const struct RpiBootContext* context)
{
    const struct VBootVideo zero = { 0 };

    CHECK(!memcmp(&context->Video, &zero, sizeof(zero)));
    CHECK(g_reserve.Calls == 0);
    CHECK(context->MemoryMapCount == 5 && context->BootInformation.Memory.NumberOfEntries == 5);
}

static void
__TestPi5(void)
{
    struct RpiBootContext* context = __Reset(5);

    CHECK(RpiVideoPrepare(context) == RpiBootOk);

    // Two calls: the display size, then the mode. The Pi 5 sends the plain
    // address of the message.
    CHECK(g_writes == 2);
    CHECK((g_lastRequest & 0xC0000000U) == 0);
    CHECK(g_requestedWidth == 1920 && g_requestedHeight == 1080 && g_requestedOrder == 0);
    CHECK(g_depthRequests == 1 && g_requestedDepths[0] == 32);

    // The alias bits of the answer are cleared, and the whole buffer is
    // reserved NO_MAP in whole pages.
    CHECK(context->Video.FrameBuffer == 0x3E400000U);
    CHECK(context->Video.Width == 1920 && context->Video.Height == 1080);
    CHECK(context->Video.Pitch == 1920 * 4 && context->Video.BitsPerPixel == 32);
    CHECK(context->Video.RedPosition == 16 && context->Video.GreenPosition == 8);
    CHECK(context->Video.BluePosition == 0 && context->Video.ReservedPosition == 24);
    CHECK(context->Video.RedMask == 0xFF && context->Video.BlueMask == 0xFF);
    CHECK(g_reserve.Calls == 1 && g_reserve.Base == 0x3E400000U);
    CHECK(g_reserve.Length == 0x7E9000 && g_reserve.Attributes == VBOOT_MEMORY_NO_MAP);
    CHECK(context->BootInformation.Memory.NumberOfEntries == 7);
    printf("Pi 5 framebuffer: 1920x1080 at 0x%llx, reserved NO_MAP\n",
        (unsigned long long)context->Video.FrameBuffer);
}

static void
__TestPi4(void)
{
    struct RpiBootContext* context = __Reset(4);

    // The Pi 4 sends the message through the 0xC0000000 alias.
    g_scenario.Base = 0xFE400800U;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK((g_lastRequest & 0xC0000000U) == 0xC0000000U);
    CHECK(context->Video.FrameBuffer == 0x3E400800U);

    // The reservation covers whole pages around a buffer that starts and
    // ends in the middle of a page.
    CHECK(g_reserve.Base == 0x3E400000U && g_reserve.Length == 0x7EA000);
    printf("Pi 4 framebuffer: sent through the 0xC0000000 alias\n");
}

static void
__TestSizes(void)
{
    struct RpiBootContext* context;

    // No display size: the default mode.
    context = __Reset(5);
    g_scenario.DisplayWidth = g_scenario.DisplayHeight = 0;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(g_requestedWidth == 1280 && g_requestedHeight == 720);
    CHECK(context->Video.Width == 1280 && context->Video.Height == 720);

    // A 4K display gets the capped mode.
    context = __Reset(5);
    g_scenario.DisplayWidth = 3840;
    g_scenario.DisplayHeight = 2160;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(g_requestedWidth == 1920 && g_requestedHeight == 1080);

    // A pitch with padding is kept as the firmware gave it.
    context = __Reset(5);
    g_scenario.Pitch = 1920 * 4 + 256;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(context->Video.Pitch == 1920 * 4 + 256);
    printf("Framebuffer sizes: default, capped and padded pitch passed\n");
}

static void
__TestRgbOrder(void)
{
    struct RpiBootContext* context = __Reset(5);

    g_scenario.PixelOrder = 1;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(context->Video.RedPosition == 0 && context->Video.BluePosition == 16);
    printf("Framebuffer RGB order: red in the lowest byte\n");
}

static void
__TestDepth16(void)
{
    struct RpiBootContext* context;

    // The Pi 5 firmware keeps 16 bits per pixel and answers the 32-bit
    // request with 16. That framebuffer is taken as RGB565, without a second
    // request.
    context = __Reset(5);
    g_scenario.Depth = 16;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(g_writes == 2 && g_depthRequests == 1);
    CHECK(context->Video.FrameBuffer == 0x3E400000U && context->Video.BitsPerPixel == 16);
    CHECK(context->Video.Pitch == 1920 * 2);
    CHECK(context->Video.RedPosition == 11 && context->Video.RedMask == 0x1F);
    CHECK(context->Video.GreenPosition == 5 && context->Video.GreenMask == 0x3F);
    CHECK(context->Video.BluePosition == 0 && context->Video.BlueMask == 0x1F);
    CHECK(context->Video.ReservedMask == 0);
    CHECK(g_reserve.Base == 0x3E400000U && g_reserve.Length == 0x3F5000);

    // The firmware refuses the 32-bit request. The loader asks again for 16.
    context = __Reset(5);
    g_scenario.Depth = 0;
    g_scenario.Refuse32 = 1;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(g_writes == 3 && g_depthRequests == 2);
    CHECK(g_requestedDepths[0] == 32 && g_requestedDepths[1] == 16);
    CHECK(context->Video.BitsPerPixel == 16 && context->Video.Pitch == 1920 * 2);

    // A 16-bit pitch one pixel short of the width is refused.
    context = __Reset(5);
    g_scenario.Depth = 16;
    g_scenario.Pitch = 1920 * 2 - 2;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    __CheckNoFramebuffer(context);

    // A depth the syslog service can't draw in is refused for both requests,
    // even with a pitch wide enough for 32-bit pixels.
    context = __Reset(5);
    g_scenario.Depth = 24;
    g_scenario.Pitch = 1920 * 4;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(g_depthRequests == 2);
    __CheckNoFramebuffer(context);
    printf("Framebuffer depth: 16-bit answer taken as RGB565, 16-bit request after a refusal\n");
}

static void
__TestRefusedAnswers(void)
{
    struct RpiBootContext* context;

    // An unknown pixel order.
    context = __Reset(5);
    g_scenario.PixelOrder = 2;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    __CheckNoFramebuffer(context);

    // The firmware refused the message.
    context = __Reset(5);
    g_scenario.BufferCode = 0x80000001U;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    __CheckNoFramebuffer(context);

    // No buffer.
    context = __Reset(5);
    g_scenario.Base = 0;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    __CheckNoFramebuffer(context);

    // A buffer smaller than pitch * height.
    context = __Reset(5);
    g_scenario.Size = 1920 * 4 * 1080 - 1;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    __CheckNoFramebuffer(context);

    // A pitch shorter than one line of pixels.
    context = __Reset(5);
    g_scenario.Pitch = 1920 * 4 - 4;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    __CheckNoFramebuffer(context);

    // A buffer that runs past the first 1 GiB.
    context = __Reset(5);
    g_scenario.Base = 0x3FF00000U;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    __CheckNoFramebuffer(context);

    // A buffer over the end of the loader image (0x80000 + 0x21000), small
    // enough to stay clear of the test's DTB.
    context = __Reset(5);
    g_scenario.DisplayWidth = g_scenario.DisplayHeight = 64;
    g_scenario.Base = 0x000A0000U;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    __CheckNoFramebuffer(context);

    // A buffer over the firmware DTB.
    context = __Reset(5);
    g_scenario.Base = (uint32_t)(uintptr_t)g_dtb & ~0xFFFU;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    __CheckNoFramebuffer(context);
    printf("Framebuffer answers: depth, order, refusal, size, pitch, range and overlaps refused\n");
}

static void
__TestMailbox(void)
{
    struct RpiBootContext* context;

    // The firmware never takes the message. Each wait ends after its limit.
    context = __Reset(5);
    g_scenario.NeverAnswer = 1;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(g_writes == 0);
    __CheckNoFramebuffer(context);

    // An answer that belongs to an older message is skipped. Taking it would
    // read the display size before the firmware wrote it, and fall back to
    // the default mode.
    context = __Reset(5);
    g_scenario.StaleAnswer = 1;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(context->Video.FrameBuffer == 0x3E400000U);
    CHECK(context->Video.Width == 1920 && context->Video.Height == 1080);

    // A board without a known mailbox never touches the registers.
    context = __Reset(5);
    context->Board = 3;
    CHECK(RpiVideoPrepare(context) == RpiBootOk);
    CHECK(g_writes == 0);
    __CheckNoFramebuffer(context);
    CHECK(RpiVideoPrepare(NULL) == RpiBootInvalidPlatform);
    printf("Mailbox: timeout, stale answer and unknown board passed\n");
}

static void
__TestReserveFailure(void)
{
    struct RpiBootContext* context = __Reset(5);

    // A failed reservation empties the map, so the boot must stop.
    g_scenario.ReserveStatus = OS_EBUFFER;
    CHECK(RpiVideoPrepare(context) == RpiBootNoMemory);
    CHECK(context->Video.FrameBuffer == 0);
    CHECK(context->MemoryMapCount == 0 && context->BootInformation.Memory.NumberOfEntries == 0);
    printf("Framebuffer reservation failure: boot stops\n");
}

int
main(void)
{
    // The firmware reaches only the first 1 GiB, and so does the message
    // buffer in this test binary (linked without PIE).
    __TestPi5();
    __TestPi4();
    __TestSizes();
    __TestRgbOrder();
    __TestDepth16();
    __TestRefusedAnswers();
    __TestMailbox();
    __TestReserveFailure();
    printf("RPi loader framebuffer passed\n");
    return 0;
}
