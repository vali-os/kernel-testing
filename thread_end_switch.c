// Stack switching for thread_end_test.c. It is a file of its own because the
// host's ucontext.h cannot be included next to the kernel headers.
#include <stdlib.h>
#include <ucontext.h>

#define STACK_SIZE   (256 * 1024)
#define THREAD_COUNT 8

static ucontext_t g_contexts[THREAD_COUNT];
static void*      g_stacks[THREAD_COUNT];

// Prepares a thread to start in entry at the next switch to it. The context with
// index 0 is the caller of the first switch and needs no preparation.
void
SwitchPrepare(
    int    index,
    void (*entry)(void))
{
    if (g_stacks[index] == NULL) {
        g_stacks[index] = malloc(STACK_SIZE);
        if (g_stacks[index] == NULL) {
            abort();
        }
    }
    if (getcontext(&g_contexts[index]) != 0) {
        abort();
    }
    g_contexts[index].uc_stack.ss_sp = g_stacks[index];
    g_contexts[index].uc_stack.ss_size = STACK_SIZE;
    g_contexts[index].uc_link = NULL;
    makecontext(&g_contexts[index], entry, 0);
}

void
SwitchTo(
    int from,
    int to)
{
    if (swapcontext(&g_contexts[from], &g_contexts[to]) != 0) {
        abort();
    }
}
