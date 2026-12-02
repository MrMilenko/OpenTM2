/* The Options pages beside a running online match (ui/options.c). Online nobody pauses everyone: the game goes on, so
 * the pages (their own loop, as everywhere else) run as a coroutine. Each frame the game's VBlank resumes them for one
 * of their frames; where they would present a frame and wait (ui_vsync, rt_vblank) they hand the thread back instead.
 * Windows fibers; elsewhere (macOS, Linux) ucontext. Either way the same thread, so the window, the GPU and the sound
 * are used as ever. */
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700 /* (macOS: ucontext is only declared with it) */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE /* (MAP_ANON, which _XOPEN_SOURCE alone hides) */
#endif
#include "menu_fiber.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static void *main_fiber, *fiber;
static void (*body)(void);
static int inside, done;

static void WINAPI entry(void *arg)
{
    (void)arg;
    body();
    done = 1;
    for (;;) SwitchToFiber(main_fiber); /* (never resumed again: deleted once it is done) */
}

int menu_fiber_start(void (*fn)(void))
{
    if (fiber || !fn) return 0;
    if (!main_fiber) {
        main_fiber = ConvertThreadToFiber(NULL);
        if (!main_fiber) main_fiber = GetCurrentFiber(); /* (already one) */
        if (!main_fiber) return 0;
    }
    body = fn;
    done = 0;
    fiber = CreateFiberEx(256 * 1024, 16 * 1024 * 1024, 0, entry, NULL); /* (the pages' loop: a deep stack reserved) */
    return fiber != NULL;
}

int menu_fiber_resume(void)
{
    if (!fiber || inside) return 0;
    inside = 1;
    SwitchToFiber(fiber);
    inside = 0;
    if (done) {
        DeleteFiber(fiber);
        fiber = NULL;
        return 1;
    }
    return 0;
}

int menu_fiber_active(void) { return fiber != NULL; }
int menu_fiber_inside(void) { return inside; }
void menu_fiber_yield(void) { if (inside) SwitchToFiber(main_fiber); }
#else
#if defined(__APPLE__)
#pragma clang diagnostic ignored "-Wdeprecated-declarations" /* (ucontext: deprecated in name only, still working) */
#endif
#include <stddef.h>
#include <sys/mman.h>
#include <ucontext.h>

enum { STACK_SIZE = 16 * 1024 * 1024 }; /* (the pages' loop: a deep stack, as the Windows fiber reserves) */

static ucontext_t main_ctx, fiber_ctx;
static void *stack;
static void (*body)(void);
static int active, inside, done;

static void entry(void)
{
    body();
    done = 1;
    for (;;) swapcontext(&fiber_ctx, &main_ctx); /* (never resumed again: dropped once it is done) */
}

int menu_fiber_start(void (*fn)(void))
{
    if (active || !fn) return 0;
    if (!stack) {
        /* reserved once and kept: untouched pages cost nothing */
        stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (stack == MAP_FAILED) {
            stack = NULL;
            return 0;
        }
    }
    if (getcontext(&fiber_ctx) != 0) return 0;
    fiber_ctx.uc_stack.ss_sp = stack;
    fiber_ctx.uc_stack.ss_size = STACK_SIZE;
    fiber_ctx.uc_link = NULL;
    makecontext(&fiber_ctx, entry, 0);
    body = fn;
    done = 0;
    active = 1;
    return 1;
}

int menu_fiber_resume(void)
{
    if (!active || inside) return 0;
    inside = 1;
    swapcontext(&main_ctx, &fiber_ctx);
    inside = 0;
    if (done) {
        active = 0;
        return 1;
    }
    return 0;
}

int menu_fiber_active(void) { return active; }
int menu_fiber_inside(void) { return inside; }
void menu_fiber_yield(void) { if (inside) swapcontext(&fiber_ctx, &main_ctx); }
#endif
