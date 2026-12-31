/*
 * native_island_test.c - the lifted <-> native bridges on synthetic code.
 *
 * Hand-assembled x86 functions in an executable page stand for a title's
 * original code; small C functions written in the lifted convention (guest
 * registers in the thread-local globals, guest stack in memory, callee pops
 * its return address) stand for lifted code. Guest addresses are host
 * addresses here, as the bridges require.
 *
 * Covers: stdcall arguments and ret N, callee-saved registers, ebp, an x87
 * result under two precision controls, a lifted callee reached directly and
 * through a pointer, an x87 value passed across that call, a native ->
 * lifted -> native nest, MXCSR flush-to-zero, and that the host control word
 * and MXCSR come back unchanged.
 */
#include "kernel/recomp_native_island.h"
#include <windows.h>
#include <float.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <xmmintrin.h>

#define RECOMP_TLS __declspec(thread)
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
RECOMP_TLS uint32_t g_ebp, g_seh_ebp;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top;
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { s_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t *s_code;          /* guest code */
static uint8_t *s_stack;         /* guest stack */
static size_t s_code_used;

/* ---- tiny assembler -------------------------------------------------- */
static uint8_t *at(size_t off) { return s_code + off; }
static uint32_t va(const uint8_t *p) { return (uint32_t)(uintptr_t)p; }
static uint8_t *emit_start(void)
{
    uint8_t *p = s_code + s_code_used;
    return p;
}
static void emit_end(uint8_t *end) { s_code_used = (size_t)(end - s_code + 15) & ~(size_t)15; }
static uint8_t *b(uint8_t *p, const char *hex)
{
    while (*hex) {
        unsigned v;
        if (*hex == ' ') { hex++; continue; }
        sscanf(hex, "%2x", &v);
        *p++ = (uint8_t)v;
        hex += 2;
    }
    return p;
}
static uint8_t *imm32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); return p + 4; }
static uint8_t *call_rel(uint8_t *p, const uint8_t *target)
{
    *p++ = 0xE8;
    return imm32(p, (uint32_t)((uintptr_t)target - (uintptr_t)(p + 4)));
}

/* ---- the lifted side's view of the guest stack ------------------------ */
#define GMEM32(a) (*(uint32_t *)(uintptr_t)(a))
static void gpush(uint32_t v) { g_esp -= 4; GMEM32(g_esp) = v; }
static const uint32_t RET_VA = 0x0BADF00Du;   /* the lifted caller's return address */

static void reset_regs(void)
{
    g_esp = va(s_stack + 0x8000);
    g_eax = 0xAAAA0001u; g_ecx = 0xAAAA0002u; g_edx = 0xAAAA0003u;
    g_ebx = 0xBBBB0001u; g_esi = 0xBBBB0002u; g_edi = 0xBBBB0003u;
    g_ebp = g_seh_ebp = 0xBBBB0004u;
    g_fp_top = 0;
    g_fp_control_word = 0x037Fu;
    g_mxcsr = 0x1F80u;
}

/* Calls a native function the way a lifted call site would. */
static void lifted_call(const uint8_t *fn, int st_in)
{
    gpush(RET_VA);
    recomp_island_call(va(fn), st_in);
}

static uint16_t host_cw(void) { uint16_t w; __asm { fnstcw w } return w; }

/* ---- lifted functions (the lifted calling convention) ----------------- */

/* int __stdcall twice(int x): returns 2x, pops 4. Clobbers ecx and edx. */
static void lifted_twice(void)
{
    g_eax = GMEM32(g_esp + 4) * 2;
    g_ecx = 0x13131313u; g_edx = 0x24242424u;
    g_esp += 8;
}

/* no arguments: returns 0x777 */
static void lifted_777(void)
{
    g_eax = 0x777;
    g_esp += 4;
}

/* takes st0, returns st0 * 2 (the value stays on the x87 stack) */
static void lifted_st_double(void)
{
    g_fp_stack[g_fp_top & 7] *= 2.0;
    g_esp += 4;
}

static const uint8_t *s_add;     /* native add, used by the nest */

/* no arguments: calls the native add(10, 20) and returns its result + 1 */
static void lifted_nest(void)
{
    uint32_t keep_ebx = g_ebx;
    gpush(20);
    gpush(10);
    gpush(0x0BADBEEFu);
    recomp_island_call(va(s_add), 0);
    g_eax += 1;
    g_ebx = keep_ebx;
    g_esp += 4;
}

int main(void)
{
    uint8_t *p, *f_add, *f_saved, *f_div, *f_calls, *f_twice, *f_icall, *f_777,
            *f_stpass, *f_stdbl, *f_nest, *f_nested, *f_ftz;
    uint32_t table[2];
    uint16_t cw0 = host_cw();
    unsigned int mx0 = _mm_getcsr();
    uint64_t in, out;

    if (!recomp_island_init()) {
        printf("FAIL: recomp_island_init\n");
        return 1;
    }
    s_code = (uint8_t *)VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    s_stack = (uint8_t *)VirtualAlloc(NULL, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!s_code || !s_stack) {
        printf("FAIL: VirtualAlloc\n");
        return 1;
    }
    memset(s_code, 0xCC, 0x10000);

    /* add(a, b) stdcall: mov eax,[esp+4]; add eax,[esp+8]; ret 8 */
    f_add = p = emit_start();
    p = b(p, "8B442404 03442408 C20800");
    emit_end(p);
    s_add = f_add;

    /* saved(ecx): push ebx; push esi; push ebp; mov ebx,0x11111111; mov esi,ecx;
     * mov ebp,0x22222222; lea eax,[esi+ebx]; pop ebp; pop esi; pop ebx; ret */
    f_saved = p = emit_start();
    p = b(p, "53 56 55 BB11111111 8BF1 BD22222222 8D041E 5D 5E 5B C3");
    emit_end(p);

    /* div(float a, float b) -> st0: fld dword [esp+4]; fdiv dword [esp+8]; ret 8 */
    f_div = p = emit_start();
    p = b(p, "D9442404 D8742408 C20800");
    emit_end(p);

    /* lifted callees reached from native code: entries patched by route */
    f_twice = p = emit_start(); p = b(p, "CCCCCCCC CC"); emit_end(p);
    f_777 = p = emit_start(); p = b(p, "CCCCCCCC CC"); emit_end(p);
    f_stdbl = p = emit_start(); p = b(p, "CCCCCCCC CC"); emit_end(p);
    f_nest = p = emit_start(); p = b(p, "CCCCCCCC CC"); emit_end(p);

    /* calls(x): push ebx; mov ebx,0x100; push [esp+8]; call twice; add eax,ebx;
     * pop ebx; ret 4 */
    f_calls = p = emit_start();
    p = b(p, "53 BB00010000 FF742408");
    p = call_rel(p, f_twice);
    p = b(p, "03C3 5B C20400");
    emit_end(p);

    /* icall(table): mov eax,[esp+4]; call [eax]; add eax,1; ret 4 */
    f_icall = p = emit_start();
    p = b(p, "8B442404 FF10 83C001 C20400");
    emit_end(p);

    /* stpass(float v): fld dword [esp+4]; call st_double; fadd st0,st0; ret 4
     * -> st0 = 4v; the value crosses into the lifted model and back */
    f_stpass = p = emit_start();
    p = b(p, "D9442404");
    p = call_rel(p, f_stdbl);
    p = b(p, "D8C0 C20400");
    emit_end(p);

    /* nested(): push esi; mov esi,0x5E5E5E5E; call nest; add eax,esi; pop esi; ret */
    f_nested = p = emit_start();
    p = b(p, "56 BE5E5E5E5E");
    p = call_rel(p, f_nest);
    p = b(p, "03C6 5E C3");
    emit_end(p);

    /* ftz(float a, float b) -> eax bits of a*b: movss xmm0,[esp+4];
     * mulss xmm0,[esp+8]; movss [esp+4],xmm0; mov eax,[esp+4]; ret 8 */
    f_ftz = p = emit_start();
    p = b(p, "F30F10442404 F30F59442408 F30F11442404 8B442404 C20800");
    emit_end(p);

    CHECK(recomp_island_route(va(f_twice), lifted_twice), "route twice");
    CHECK(recomp_island_route(va(f_777), lifted_777), "route 777");
    CHECK(recomp_island_route(va(f_stdbl), lifted_st_double), "route st_double");
    CHECK(recomp_island_route(va(f_nest), lifted_nest), "route nest");

    /* 1. stdcall arguments, ret 8, registers the callee does not touch */
    reset_regs();
    {
        uint32_t esp0 = g_esp;
        gpush(7); gpush(5);
        lifted_call(f_add, 0);
        CHECK(g_eax == 12, "add: eax %u", g_eax);
        CHECK(g_esp == esp0, "add: esp %08X want %08X", g_esp, esp0);
        CHECK(g_ebx == 0xBBBB0001u && g_esi == 0xBBBB0002u && g_edi == 0xBBBB0003u,
              "add: callee-saved changed");
        CHECK(g_ecx == 0xAAAA0002u && g_edx == 0xAAAA0003u, "add: ecx/edx changed");
        CHECK(g_ebp == 0xBBBB0004u, "add: ebp %08X", g_ebp);
    }

    /* 2. thiscall-style input in ecx, callee-saved registers restored */
    reset_regs();
    {
        uint32_t esp0 = g_esp;
        g_ecx = 0x01020304u;
        lifted_call(f_saved, 0);
        CHECK(g_eax == 0x01020304u + 0x11111111u, "saved: eax %08X", g_eax);
        CHECK(g_esp == esp0, "saved: esp");
        CHECK(g_ebx == 0xBBBB0001u && g_esi == 0xBBBB0002u && g_ebp == 0xBBBB0004u,
              "saved: ebx/esi/ebp not restored");
    }

    /* 3. x87 result, under the guest's precision control */
    {
        static const uint16_t cws[2] = { 0x007Fu, 0x037Fu };   /* PC=24, PC=64 */
        int k;
        for (k = 0; k < 2; k++) {
            float one = 1.0f, three = 3.0f;
            uint32_t esp0;
            double want = k == 0 ? (double)(1.0f / 3.0f) : 1.0 / 3.0;
            reset_regs();
            esp0 = g_esp;
            g_fp_control_word = cws[k];
            g_fp_top = 3;
            gpush(*(uint32_t *)&three);
            gpush(*(uint32_t *)&one);
            lifted_call(f_div, 0);
            CHECK(g_fp_top == 2, "div cw %04X: top %d", cws[k], g_fp_top);
            CHECK(g_fp_stack[2] == want, "div cw %04X: %.17g want %.17g", cws[k],
                  g_fp_stack[2], want);
            CHECK(g_fp_control_word == cws[k], "div: guest cw %04X", g_fp_control_word);
            CHECK(g_esp == esp0, "div: esp");
            CHECK(host_cw() == cw0, "div: host cw %04X want %04X", host_cw(), cw0);
        }
    }

    /* 4. native -> lifted, direct call; native ebx survives */
    reset_regs();
    {
        uint32_t esp0 = g_esp;
        gpush(21);
        lifted_call(f_calls, 0);
        CHECK(g_eax == 42 + 0x100, "calls: eax %u", g_eax);
        CHECK(g_esp == esp0, "calls: esp");
        CHECK(g_ebx == 0xBBBB0001u, "calls: ebx %08X", g_ebx);
        CHECK(g_ecx == 0x13131313u && g_edx == 0x24242424u, "calls: lifted results lost");
    }

    /* 5. native -> lifted through a pointer */
    reset_regs();
    {
        uint32_t esp0 = g_esp;
        table[0] = va(f_777);
        gpush((uint32_t)(uintptr_t)table);
        lifted_call(f_icall, 0);
        CHECK(g_eax == 0x778, "icall: eax %X", g_eax);
        CHECK(g_esp == esp0, "icall: esp");
    }

    /* 6. an x87 value across a native -> lifted call */
    reset_regs();
    {
        float v = 1.25f;
        gpush(*(uint32_t *)&v);
        g_fp_top = 5;
        lifted_call(f_stpass, 0);
        CHECK(g_fp_top == 4 && g_fp_stack[4] == 5.0, "stpass: top %d value %g", g_fp_top,
              g_fp_stack[4]);
        CHECK(host_cw() == cw0, "stpass: host cw");
    }

    /* 7. native -> lifted -> native */
    reset_regs();
    {
        uint32_t esp0 = g_esp;
        lifted_call(f_nested, 0);
        CHECK(g_eax == 31u + 0x5E5E5E5Eu, "nested: eax %08X", g_eax);
        CHECK(g_esp == esp0, "nested: esp");
        CHECK(g_esi == 0xBBBB0002u, "nested: esi");
    }

    /* 8. MXCSR flush-to-zero follows the guest, the host's comes back */
    {
        float a = 1e-30f, c = 1e-10f;
        int k;
        for (k = 0; k < 2; k++) {
            reset_regs();
            g_mxcsr = k ? 0x9F80u : 0x1F80u;
            gpush(*(uint32_t *)&c);
            gpush(*(uint32_t *)&a);
            lifted_call(f_ftz, 0);
            CHECK(k ? g_eax == 0 : g_eax != 0, "ftz %d: eax %08X", k, g_eax);
            CHECK(_mm_getcsr() == mx0, "ftz %d: host mxcsr %08X", k, _mm_getcsr());
        }
    }

    /* 9. x87 argument from the lifted model (st_in = 1): native fadd st0,st0; ret */
    {
        uint8_t *f_st2 = p = emit_start();
        p = b(p, "D8C0 C3");
        emit_end(p);
        reset_regs();
        g_fp_top = 6;
        g_fp_stack[6] = 1.5;
        lifted_call(f_st2, 1);
        CHECK(g_fp_top == 6 && g_fp_stack[6] == 3.0, "st_in: top %d value %g", g_fp_top,
              g_fp_stack[6]);
    }

    CHECK(host_cw() == cw0, "host cw at the end %04X want %04X", host_cw(), cw0);
    recomp_island_counts(&in, &out);
    printf("crossings: in %llu, out %llu\n", (unsigned long long)in, (unsigned long long)out);

    /* Cost of a round trip (lifted -> native -> lifted), native add */
    {
        LARGE_INTEGER f0, t0, t1;
        const int n = 2000000;
        int i;
        reset_regs();
        QueryPerformanceFrequency(&f0);
        QueryPerformanceCounter(&t0);
        for (i = 0; i < n; i++) {
            gpush(1); gpush(2);
            lifted_call(f_add, 0);
        }
        QueryPerformanceCounter(&t1);
        printf("lifted->native round trip: %.1f ns\n",
               (double)(t1.QuadPart - t0.QuadPart) * 1e9 / (double)f0.QuadPart / n);
        reset_regs();
        QueryPerformanceCounter(&t0);
        for (i = 0; i < n; i++) {
            gpush(21);
            lifted_call(f_calls, 0);
        }
        QueryPerformanceCounter(&t1);
        printf("lifted->native->lifted (one exit inside): %.1f ns\n",
               (double)(t1.QuadPart - t0.QuadPart) * 1e9 / (double)f0.QuadPart / n);
    }

    if (s_fail) {
        printf("%d check(s) failed\n", s_fail);
        return 1;
    }
    printf("native island bridges: all checks pass\n");
    return 0;
}
