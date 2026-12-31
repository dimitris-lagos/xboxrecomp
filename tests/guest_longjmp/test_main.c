/*
 * recomp_setjmp_slot / recomp_guest_longjmp: which native frame a guest
 * jmp_buf stands for.
 *
 *  - a buffer armed once: longjmp lands in the frame that armed it, with the
 *    guest's registers restored;
 *  - the same buffer copied away, armed again by a deeper frame that returns,
 *    and copied back: longjmp lands in the outer frame, not the dead one;
 *  - armed over and over at other depths, more often than there are slots:
 *    the outer frame is still found;
 *  - contents no setjmp left there: returns 0 and does not jump.
 */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(_MSC_VER)
#define TLS __declspec(thread)
#else
#define TLS __thread
#endif

extern TLS uint32_t g_ebx, g_esi, g_edi, g_esp;
extern ptrdiff_t g_xbox_mem_offset;
jmp_buf *recomp_setjmp_slot(uint32_t buf_va);
int recomp_guest_longjmp(uint32_t buf_va, uint32_t value);

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#define BUF 0x100u                      /* the guest jmp_buf */
#define LEN 0x40u

static uint8_t s_mem[0x10000];
static int s_failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        s_failures++;
}

/* What the guest's setjmp stores, called with esp at its arguments. */
static void guest_setjmp(uint32_t buf)
{
    uint32_t v[5] = { 0, g_ebx, g_edi, g_esi, g_esp - 4 };
    memcpy(s_mem + buf, v, sizeof v);
}

/* A frame that arms the buffer and returns without jumping. */
static int inner(uint32_t esp)
{
    uint32_t was = g_esp;

    g_esp = esp;
    if (setjmp(*recomp_setjmp_slot(BUF)))
        return 1;                       /* landed in a frame that is gone */
    guest_setjmp(BUF);
    g_esp = was;
    return 0;
}

static void outer(int inners, const char *what)
{
    uint8_t saved[LEN];
    volatile int landed_inner = 0, i;
    int r;

    g_esp = 0x8000;
    g_esi = 0x1234;
    r = setjmp(*recomp_setjmp_slot(BUF));
    if (r == 0) {
        guest_setjmp(BUF);
        memcpy(saved, s_mem + BUF, LEN);
        for (i = 0; i < inners; i++)
            landed_inner |= inner(0x7000 + (uint32_t)i * 16);
        memcpy(s_mem + BUF, saved, LEN);
        g_esi = 0;
        g_esp = 0x6000;
        recomp_guest_longjmp(BUF, 4);
        check(0, what);
        return;
    }
    check(r == 4 && !landed_inner && g_esi == 0x1234 && g_esp == 0x8000, what);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    g_xbox_mem_offset = (ptrdiff_t)s_mem;
    outer(0, "armed once: back in the frame, registers restored");
    outer(1, "armed deeper and copied back: the outer frame");
    outer(100, "armed deeper 100 times: still the outer frame");
    memset(s_mem + BUF, 0x5A, LEN);
    check(recomp_guest_longjmp(BUF, 1) == 0, "unknown contents: no jump");
    printf(s_failures ? "guest_longjmp: %d failure(s)\n" : "guest_longjmp: ok\n",
           s_failures);
    return s_failures != 0;
}
