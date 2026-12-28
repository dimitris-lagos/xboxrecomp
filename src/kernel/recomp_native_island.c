/*
 * recomp_native_island.c - bridges between lifted code and the title's
 * original x86 code. See recomp_native_island.h.
 *
 * Only for a 32-bit x86 host built with MSVC: the register switches are
 * inline assembly, and the native code is the host CPU's own.
 *
 * Per-thread state lives in a dynamic TLS slot. The assembly reads it as
 * fs:[0xE10 + 4 * slot] (TEB TlsSlots, x86), which needs a slot below 64;
 * the lifted register globals are __declspec(thread) and are touched only
 * from C.
 *
 * x87 depth: the lifted model (g_fp_stack/g_fp_top) has no tag word, so the
 * bridges count values by the hardware TOP field instead: the activation
 * records TOP when it starts with an empty host stack, and the number of
 * values on the native stack at any later point is the difference.
 */
#if defined(RECOMP_NATIVE_ISLANDS) && defined(_MSC_VER) && defined(_M_IX86)

#include "recomp_native_island.h"
#include <windows.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define RECOMP_TLS __declspec(thread)
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern RECOMP_TLS uint32_t g_ebp, g_seh_ebp;
extern RECOMP_TLS double g_fp_stack[8];
extern RECOMP_TLS int g_fp_top;
extern RECOMP_TLS uint16_t g_fp_control_word;
extern RECOMP_TLS uint32_t g_mxcsr;

/* One activation of native code entered from lifted code. The assembly uses
 * the numeric offsets below; the asserts keep them in step. */
typedef struct island_frame {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t target;           /* native entry */
    uint32_t host_esp;         /* host esp inside island_switch */
    uint16_t guest_cw, host_cw;
    uint32_t guest_mxcsr, host_mxcsr;
    uint16_t sw_in, sw_out;    /* x87 status word at entry (empty stack) and at return */
    double   st[8];            /* x87 values in (st_in), then out (st_n) */
    int      st_n;
    struct island_frame *prev;
} island_frame;

#define F_EAX 0
#define F_ECX 4
#define F_EDX 8
#define F_EBX 12
#define F_ESP 16
#define F_EBP 20
#define F_ESI 24
#define F_EDI 28
#define F_TARGET 32
#define F_HOST_ESP 36
#define F_GUEST_CW 40
#define F_HOST_CW 42
#define F_GUEST_MXCSR 44
#define F_HOST_MXCSR 48
#define F_SW_IN 52
#define F_SW_OUT 54
#define F_ST 56
#define F_ST_N 120

/* A call from native code to a function outside the island, on the host
 * stack below the activation that made it. */
typedef struct island_exit {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t fn;               /* lifted function to run */
    uint32_t ret;              /* native return address */
    uint16_t cw, sw;
    uint32_t mxcsr;
    double   st[8];
    int      depth;            /* x87 values on the native stack */
    uint32_t pad[3];
} island_exit;

#define X_FN 32
#define X_RET 36
#define X_CW 40
#define X_SW 42
#define X_MXCSR 44
#define X_ST 48
#define X_DEPTH 112
#define X_SIZE 128

typedef struct island_thread {
    island_frame *top;         /* innermost activation; first field (asm) */
    uint64_t calls_in, calls_out;
} island_thread;

#define CHECK_OFF(t, f, o) typedef char chk_##t##_##f[(offsetof(t, f) == (o)) ? 1 : -1]
CHECK_OFF(island_frame, ecx, F_ECX);
CHECK_OFF(island_frame, esp, F_ESP);
CHECK_OFF(island_frame, edi, F_EDI);
CHECK_OFF(island_frame, target, F_TARGET);
CHECK_OFF(island_frame, host_esp, F_HOST_ESP);
CHECK_OFF(island_frame, guest_cw, F_GUEST_CW);
CHECK_OFF(island_frame, host_cw, F_HOST_CW);
CHECK_OFF(island_frame, guest_mxcsr, F_GUEST_MXCSR);
CHECK_OFF(island_frame, host_mxcsr, F_HOST_MXCSR);
CHECK_OFF(island_frame, sw_in, F_SW_IN);
CHECK_OFF(island_frame, sw_out, F_SW_OUT);
CHECK_OFF(island_frame, st, F_ST);
CHECK_OFF(island_frame, st_n, F_ST_N);
CHECK_OFF(island_exit, fn, X_FN);
CHECK_OFF(island_exit, ret, X_RET);
CHECK_OFF(island_exit, cw, X_CW);
CHECK_OFF(island_exit, sw, X_SW);
CHECK_OFF(island_exit, mxcsr, X_MXCSR);
CHECK_OFF(island_exit, st, X_ST);
CHECK_OFF(island_exit, depth, X_DEPTH);
typedef char chk_exit_size[(sizeof(island_exit) == X_SIZE) ? 1 : -1];
CHECK_OFF(island_thread, top, 0);

/* The TLS slot, read by the assembly. */
static DWORD s_slot = TLS_OUT_OF_INDEXES;
static uint32_t s_slot_asm;
static uint8_t *s_stubs;       /* executable page(s) for the route stubs */
static size_t s_stubs_used, s_stubs_size;
static CRITICAL_SECTION s_route_lock;

static island_thread *island_self(void)
{
    island_thread *t = (island_thread *)TlsGetValue(s_slot);
    if (!t) {
        t = (island_thread *)calloc(1, sizeof *t);
        TlsSetValue(s_slot, t);
    }
    return t;
}

/* ---- lifted -> native ------------------------------------------------- */

/* Native `ret` lands here: esp is the guest esp after the ret, the registers
 * are the callee's results. Stores them into the innermost frame and goes
 * back into island_switch's caller on the host stack. Uses two dwords below
 * the guest esp, which is free stack for the guest as well. */
static __declspec(naked) void island_return(void)
{
    __asm {
        push eax
        push ecx
        mov ecx, s_slot_asm
        mov eax, fs:[0E10h + ecx*4]
        mov eax, [eax]                      ; island_thread.top
        pop ecx
        mov [eax + F_ECX], ecx
        pop ecx
        mov [eax + F_EAX], ecx
        mov [eax + F_EDX], edx
        mov [eax + F_EBX], ebx
        mov [eax + F_ESP], esp
        mov [eax + F_EBP], ebp
        mov [eax + F_ESI], esi
        mov [eax + F_EDI], edi
        fnstcw word ptr [eax + F_GUEST_CW]
        stmxcsr dword ptr [eax + F_GUEST_MXCSR]
        fnstsw word ptr [eax + F_SW_OUT]
        movzx ecx, word ptr [eax + F_SW_IN]
        shr ecx, 11
        movzx edx, word ptr [eax + F_SW_OUT]
        shr edx, 11
        sub ecx, edx
        and ecx, 7                          ; values left on the x87 stack
        mov [eax + F_ST_N], ecx
        xor edx, edx
    store_st:
        cmp edx, ecx
        jae stored
        fstp qword ptr [eax + F_ST + edx*8]
        inc edx
        jmp store_st
    stored:
        fldcw word ptr [eax + F_HOST_CW]
        ldmxcsr dword ptr [eax + F_HOST_MXCSR]
        mov esp, [eax + F_HOST_ESP]
        pop edi
        pop esi
        pop ebx
        pop ebp
        ret
    }
}

/* Enter native code with the frame's registers; returns (through
 * island_return) when it executes its ret. */
static __declspec(naked) void __cdecl island_switch(island_frame *f)
{
    __asm {
        push ebp
        push ebx
        push esi
        push edi
        mov eax, [esp + 20]
        mov [eax + F_HOST_ESP], esp
        fnstcw word ptr [eax + F_HOST_CW]
        stmxcsr dword ptr [eax + F_HOST_MXCSR]
        fnstsw word ptr [eax + F_SW_IN]
        mov ecx, [eax + F_ST_N]
    load_st:
        test ecx, ecx
        jz loaded
        dec ecx
        fld qword ptr [eax + F_ST + ecx*8]
        jmp load_st
    loaded:
        fldcw word ptr [eax + F_GUEST_CW]
        ldmxcsr dword ptr [eax + F_GUEST_MXCSR]
        mov ecx, [eax + F_ECX]
        mov edx, [eax + F_EDX]
        mov ebx, [eax + F_EBX]
        mov ebp, [eax + F_EBP]
        mov esi, [eax + F_ESI]
        mov edi, [eax + F_EDI]
        mov esp, [eax + F_ESP]
        push dword ptr [eax + F_TARGET]     ; below the guest esp
        mov eax, [eax + F_EAX]
        ret                                 ; to the target, esp = guest esp
    }
}

void recomp_island_call(uint32_t va, int st_in)
{
    island_thread *t = island_self();
    island_frame f;
    uint32_t *ret_slot = (uint32_t *)(uintptr_t)g_esp;   /* guest == host address */
    uint32_t guest_ret = *ret_slot;
    int i;

    f.eax = g_eax; f.ecx = g_ecx; f.edx = g_edx; f.ebx = g_ebx;
    f.esp = g_esp; f.ebp = g_ebp; f.esi = g_esi; f.edi = g_edi;
    f.target = va;
    f.guest_cw = g_fp_control_word;
    f.guest_mxcsr = g_mxcsr;
    if (st_in < 0 || st_in > 8)
        st_in = 0;
    for (i = 0; i < st_in; i++)
        f.st[i] = g_fp_stack[(g_fp_top + i) & 7];
    g_fp_top = (g_fp_top + st_in) & 7;
    f.st_n = st_in;
    f.prev = t->top;
    t->top = &f;
    t->calls_in++;

    *ret_slot = (uint32_t)(uintptr_t)island_return;
    island_switch(&f);
    *ret_slot = guest_ret;          /* below esp now; keeps a stack dump honest */

    t->top = f.prev;
    g_eax = f.eax; g_ecx = f.ecx; g_edx = f.edx; g_ebx = f.ebx;
    g_esp = f.esp; g_esi = f.esi; g_edi = f.edi;
    g_ebp = g_seh_ebp = f.ebp;
    g_fp_control_word = f.guest_cw;
    g_mxcsr = f.guest_mxcsr;
    for (i = f.st_n - 1; i >= 0; i--) {     /* st0 = st[0] ends on top */
        g_fp_top = (g_fp_top - 1) & 7;
        g_fp_stack[g_fp_top] = f.st[i];
    }
}

/* ---- native -> lifted ------------------------------------------------- */

/* Runs on the host stack: guest registers and x87 values into the lifted
 * model, the call, and the results back into the record. */
static island_exit *__cdecl island_exit_c(island_exit *x)
{
    island_thread *t = (island_thread *)TlsGetValue(s_slot);
    int i, before, delta, n;

    t->calls_out++;
    g_eax = x->eax; g_ecx = x->ecx; g_edx = x->edx; g_ebx = x->ebx;
    g_esp = x->esp; g_esi = x->esi; g_edi = x->edi;
    g_ebp = g_seh_ebp = x->ebp;
    g_fp_control_word = x->cw;
    g_mxcsr = x->mxcsr;
    for (i = x->depth - 1; i >= 0; i--) {
        g_fp_top = (g_fp_top - 1) & 7;
        g_fp_stack[g_fp_top] = x->st[i];
    }
    before = g_fp_top;

    ((recomp_island_fn)(uintptr_t)x->fn)();

    x->eax = g_eax; x->ecx = g_ecx; x->edx = g_edx; x->ebx = g_ebx;
    x->esp = g_esp; x->esi = g_esi; x->edi = g_edi;
    /* ebp is callee-saved: the native caller's value stays in the record */
    x->cw = g_fp_control_word;
    x->mxcsr = g_mxcsr;
    delta = (before - g_fp_top) & 7;        /* values pushed by the callee */
    if (delta > 4)
        delta -= 8;
    n = x->depth + delta;
    if (n < 0) n = 0;
    if (n > 8) n = 8;
    for (i = 0; i < n; i++)
        x->st[i] = g_fp_stack[(g_fp_top + i) & 7];
    g_fp_top = (g_fp_top + n) & 7;
    x->depth = n;
    return x;
}

/* Entered from a route stub: [esp] = the lifted function, [esp+4] = the
 * native return address, registers = guest registers at the call. */
static __declspec(naked) void island_exit_common(void)
{
    __asm {
        push eax
        push ecx
        mov ecx, s_slot_asm
        mov eax, fs:[0E10h + ecx*4]
        mov eax, [eax]                      ; the activation running native code
        mov ecx, [eax + F_HOST_ESP]
        sub ecx, X_SIZE + 64                ; record on the free host stack
        and ecx, 0FFFFFFF0h
        mov [ecx + F_EDX], edx
        mov [ecx + F_EBX], ebx
        mov [ecx + F_EBP], ebp
        mov [ecx + F_ESI], esi
        mov [ecx + F_EDI], edi
        pop edx
        mov [ecx + F_ECX], edx
        pop edx
        mov [ecx + F_EAX], edx
        pop edx
        mov [ecx + X_FN], edx
        mov edx, [esp]
        mov [ecx + X_RET], edx
        mov [ecx + F_ESP], esp              ; guest esp at the native return address
        fnstcw word ptr [ecx + X_CW]
        fnstsw word ptr [ecx + X_SW]
        stmxcsr dword ptr [ecx + X_MXCSR]
        movzx edx, word ptr [eax + F_SW_IN]
        shr edx, 11
        movzx ebx, word ptr [ecx + X_SW]
        shr ebx, 11
        sub edx, ebx
        and edx, 7
        mov [ecx + X_DEPTH], edx
        xor ebx, ebx
    spill:
        cmp ebx, edx
        jae spilled
        fstp qword ptr [ecx + X_ST + ebx*8]
        inc ebx
        jmp spill
    spilled:
        fldcw word ptr [eax + F_HOST_CW]
        ldmxcsr dword ptr [eax + F_HOST_MXCSR]
        mov esp, ecx
        push ecx
        call island_exit_c
        add esp, 4
        mov ecx, [eax + X_DEPTH]
    reload:
        test ecx, ecx
        jz reloaded
        dec ecx
        fld qword ptr [eax + X_ST + ecx*8]
        jmp reload
    reloaded:
        fldcw word ptr [eax + X_CW]
        ldmxcsr dword ptr [eax + X_MXCSR]
        mov ecx, [eax + F_ECX]
        mov edx, [eax + F_EDX]
        mov ebx, [eax + F_EBX]
        mov ebp, [eax + F_EBP]
        mov esi, [eax + F_ESI]
        mov edi, [eax + F_EDI]
        mov esp, [eax + F_ESP]              ; after the lifted ret (and its N)
        push dword ptr [eax + X_RET]
        mov eax, [eax + F_EAX]
        ret                                 ; back into the native caller
    }
}

int recomp_island_route(uint32_t va, recomp_island_fn fn)
{
    uint8_t *stub, *site = (uint8_t *)(uintptr_t)va;
    DWORD old;
    int32_t rel;

    if (!s_stubs)
        return 0;
    EnterCriticalSection(&s_route_lock);
    if (s_stubs_used + 16 > s_stubs_size) {
        LeaveCriticalSection(&s_route_lock);
        return 0;
    }
    stub = s_stubs + s_stubs_used;
    s_stubs_used += 16;
    stub[0] = 0x68;                                     /* push imm32 (fn) */
    *(uint32_t *)(stub + 1) = (uint32_t)(uintptr_t)fn;
    stub[5] = 0xE9;                                     /* jmp island_exit_common */
    rel = (int32_t)((uintptr_t)island_exit_common - (uintptr_t)(stub + 10));
    memcpy(stub + 6, &rel, 4);
    LeaveCriticalSection(&s_route_lock);

    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old))
        return 0;
    rel = (int32_t)((uintptr_t)stub - (uintptr_t)(site + 5));
    site[0] = 0xE9;
    memcpy(site + 1, &rel, 4);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return 1;
}

int recomp_island_init(void)
{
    if (s_slot != TLS_OUT_OF_INDEXES)
        return 1;
    s_slot = TlsAlloc();
    if (s_slot == TLS_OUT_OF_INDEXES)
        return 0;
    if (s_slot >= 64) {                     /* TlsSlots in the TEB hold 64 */
        TlsFree(s_slot);
        s_slot = TLS_OUT_OF_INDEXES;
        return 0;
    }
    s_slot_asm = s_slot;
    s_stubs_size = 64 * 1024;
    s_stubs = (uint8_t *)VirtualAlloc(NULL, s_stubs_size, MEM_RESERVE | MEM_COMMIT,
                                      PAGE_EXECUTE_READWRITE);
    if (!s_stubs)
        return 0;
    InitializeCriticalSection(&s_route_lock);
    return 1;
}

void recomp_island_counts(uint64_t *in, uint64_t *out)
{
    island_thread *t = island_self();
    if (in) *in = t->calls_in;
    if (out) *out = t->calls_out;
}

#endif /* RECOMP_NATIVE_ISLANDS && _MSC_VER && _M_IX86 */
