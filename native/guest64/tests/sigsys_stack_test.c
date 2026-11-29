// Test for the SIGSYS handler's stack switch (on_sigsys / sigsys_priv in ../<api>/run64.c). Run under qemu-aarch64 or on a phone:
//   sh sigsys_stack_test.sh 37
// It compiles the REAL handler block (extracted from run64.c between the "handler stacks" banner and the end of on_sigsys),
// with trap() replaced by a stub that burns 12 KB of stack and takes a nested signal, and checks:
//   1. a thread on a tiny stack (a goroutine's) has nothing below it touched: the kernel frame went to the alternate stack
//   2. the work ran on the private stack, not on the 16 KB alternate stack
//   3. a signal arriving during the handler (Go's SIGURG preemption) does not destroy the frame the handler returns through
//   4. what the handler writes into the frame (the result in x0) reaches the interrupted code
//   5. the thread's own alternate stack is back afterwards, and the slot is free
// Built with -DOLD=1 it models the old behaviour (no SA_ONSTACK, work on the thread's stack): test 1 must FAIL there.
// Built with -DNOSWAP=1 the alternate stack is not pointed at the private stack: test 3 must FAIL there.
typedef unsigned long u64; typedef long i64; typedef unsigned int u32; typedef unsigned short u16; typedef unsigned char u8;
long sc(long nr, long a, long b, long c, long d, long e, long f);
#define S0(n) sc(n, 0, 0, 0, 0, 0, 0)
#define S1(n, a) sc(n, (long)(a), 0, 0, 0, 0, 0)
#define S2(n, a, b) sc(n, (long)(a), (long)(b), 0, 0, 0, 0)
#define S3(n, a, b, c) sc(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define S4(n, a, b, c, d) sc(n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define S6(n, a, b, c, d, e, f) sc(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))
#define NR_mmap 222
#define NR_mprotect 226
#define NR_sched_yield 124
#define NR_write 64
#define NR_exit_group 94
#define NR_kill 129
#define NR_getpid 172
struct sigctx { u64 fault; u64 regs[31]; u64 sp, pc, pstate; };
static int g_trace, g_crash;
static void trace_line(const char *w, u64 nr, const long *a) { (void)w; (void)nr; (void)a; }

static u64 g_priv_lo, g_priv_hi;            // set once the handler's private stack is known
static volatile int t_on_priv, t_nested_ok, t_regs_ok, t_usr1_on_priv, t_alt_inside_is_priv;
static struct { void *sp; int flags, pad; u64 size; } g_alt0;
#define SIGSYS_ 31
#define SIGUSR1_ 10

static long trap(long nr, long *a, void *uc) {
    (void)a;
    struct sigctx *c = (struct sigctx *)((char *)uc + 176);
    volatile char burn[12 * 1024];                        // the deepest real path needs ~11.9 KB
    for (u64 i = 0; i < sizeof burn; i += 512) burn[i] = (char)i;
    u64 here = (u64)&burn[0];
    u64 me[2] = { 0, 0 };
    t_on_priv = (here >= g_priv_lo && here < g_priv_hi);
    // the alternate stack as the kernel has it right now
    struct { void *sp; int flags, pad; u64 size; } cur;
    S2(132, 0, &cur);
    t_alt_inside_is_priv = ((u64)cur.sp >= g_priv_lo && (u64)cur.sp < g_priv_hi);
    // a signal arrives while we are in the handler
    u64 r8 = c->regs[8], pc = c->pc, sp = c->sp;
    S2(NR_kill, S0(NR_getpid), SIGUSR1_);
    t_nested_ok = 1;
    t_regs_ok = (c->regs[8] == r8 && c->pc == pc && c->sp == sp && (u64)nr == r8);
    (void)me;
    return 0x1234;
}

#include "handler_block.inc"

static void usr1(int sig, void *info, void *uc) {
    (void)sig; (void)info; (void)uc;
    u64 here = (u64)__builtin_frame_address(0);
    t_usr1_on_priv = (here >= g_priv_lo && here < g_priv_hi);
}

static void say(const char *s) { u64 n = 0; while (s[n]) n++; S3(NR_write, 2, s, n); }
static int fails;
static void check(int ok, const char *what) { say(ok ? "  ok   " : "  FAIL "); say(what); say("\n"); if (!ok) fails++; }

struct ksa { void *h; u64 flags; void *restorer; u64 mask; };

#define SMALL (2048)
static volatile long g_ret;
static void small_stack_body(int a, void *b, void *c, long d) {
    (void)a; (void)b; (void)c; (void)d;
    g_ret = S2(NR_kill, S0(NR_getpid), SIGSYS_);        // the kernel raises it on THIS (tiny) stack
}

long aemu_main(u64 *sp) {
    (void)sp;
    // a "bionic" alternate stack: 16 KB
    u64 alt = (u64)S6(NR_mmap, 0, 16384, 3, 0x22, -1, 0);
    struct { void *sp; int flags, pad; u64 size; } a = { (void *)alt, 0, 0, 16384 };
    S2(132, &a, &g_alt0);
    // find the private stack the handler will use: slot 0 will be made on first use; its range is learnt after the first call
    // (probe: run once with the check off)
    struct ksa s1 = { (void *)on_sigsys, 4 | 0x40000000 | (
#ifdef OLD
        0
#else
        0x08000000
#endif
        ), 0, 0 };
    struct ksa s2 = { (void *)usr1, 4 | 0x08000000, 0, 0 };
    S4(134, SIGSYS_, &s1, 0, 8);
    S4(134, SIGUSR1_, &s2, 0, 8);
    u64 unblock = 1UL << (SIGSYS_ - 1); S4(135, 1, &unblock, 0, 8);

    // the "goroutine": 2 KB of stack in the middle of a heap, canaries all around it
    u8 *heap = (u8 *)S6(NR_mmap, 0, 64 * 1024, 3, 0x22, -1, 0);
    for (int i = 0; i < 64 * 1024; i++) heap[i] = 0xAA;
    u8 *small_top = heap + 32 * 1024;                     // stack grows down from here; the 2 KB below it are "the goroutine's"
    // learn the private stack's range: the first slot is the first one made
    g_priv_lo = 0; g_priv_hi = ~0UL;                      // first pass: not checked
    on_stack(0, 0, 0, 0, small_top, small_stack_body);
    g_priv_lo = g_stk[0] + STK_GUARD; g_priv_hi = g_stk[0] + STK_SIZE;
    for (int i = 0; i < 64 * 1024; i++) heap[i] = 0xAA;
    t_on_priv = t_nested_ok = t_regs_ok = t_usr1_on_priv = t_alt_inside_is_priv = 0; g_ret = 0;

    on_stack(0, 0, 0, 0, small_top, small_stack_body);

    int canary_ok = 1;
    for (int i = 0; i < 64 * 1024; i++) {
        if (i >= 32 * 1024 - SMALL && i < 32 * 1024) continue;       // the tiny stack itself
        if (heap[i] != 0xAA) { canary_ok = 0; break; }
    }
    say("sigsys stack test:\n");
    check(canary_ok, "nothing around a 2 KB stack was written (kernel frame + handler stayed off it)");
    check(t_on_priv, "handler work ran on the private stack");
    check(t_nested_ok && t_regs_ok, "a signal during the handler left the frame we return through intact");
    check(t_usr1_on_priv, "...and was nested below the handler's sp (kernel saw us on the alternate stack)");
    check(t_alt_inside_is_priv, "alternate stack pointed at the private stack while in the handler");
    check(g_ret == 0x1234, "result written into the frame reached the interrupted code (x0)");
    struct { void *sp; int flags, pad; u64 size; } now;
    S2(132, 0, &now);
    check(now.sp == a.sp && now.size == a.size && !(now.flags & 2), "thread's own alternate stack restored");
    check(g_stkbusy[0] == 0, "slot released");
    say(fails ? "RESULT: FAIL\n" : "RESULT: PASS\n");
    S1(NR_exit_group, fails ? 1 : 0);
    return 0;
}
