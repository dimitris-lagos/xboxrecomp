/*
 * The identity layout (XBOXRECOMP_IDENTITY_LAYOUT): guest address = host
 * address, the guest window being this executable's first section (based at
 * 0x10000, src/kernel/identity_window.c). On the synthetic XBE, no title and
 * no game files:
 *   1. The layout is ready with a null base and a zero offset, and a guest
 *      address is its own host address (RAM, the contiguous window).
 *   2. The XBE header is at 0x10000 with the executable's "MZ" and e_lfanew
 *      kept; e_lfanew leads to valid NT headers, the rest is the XBE's, and
 *      the magic as loaded is "XBEH". The XBE section is at its address.
 *   3. Threads still start after the split header (CreateThread reads the
 *      stack sizes from it), and their static TLS works.
 *   4. Page zero and the low 64 KB stay unmapped; the folded device range
 *      above the contiguous window is held; the main TIB is above RAM.
 *   5. With RECOMP_EXT_VMA, a reservation lands in the guest pool between RAM
 *      and the TIB, comes back zeroed, is the same memory at its address
 *      however it is reached, and is zeroed again after a free.
 * argv[2] = "128" runs it with 128 MB of RAM (the devkit size).
 */
#include "recomp_types.h"
#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(RECOMP_IDENTITY_LAYOUT)
int main(void)
{
    puts("built without XBOXRECOMP_IDENTITY_LAYOUT: nothing to test");
    return 0;
}
#else

/* Provided by the generated title; this harness has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

/* Scratch at the top of guest RAM, above any XBE image (a real one fills
 * RAM from 0x10000 up). */
#define SCRATCH  (ram - 0x00100000u)
#define THUNK_VA (SCRATCH + 0x0000u)
#define STACK_VA (SCRATCH + 0x8000u)
#define ARG_VA   (SCRATCH + 0x9000u)
#define WORD_VA  (SCRATCH + 0xA010u)
#define GRANULE  0x10000u

enum { S_ALLOC, S_FREE, N_SLOTS };
static const uint32_t ORD[N_SLOTS] = { 184 /* NtAllocateVirtualMemory */,
                                       199 /* NtFreeVirtualMemory */ };
static uint32_t slot_va[N_SLOTS];
static int failures;
static uint32_t ram;

/* The host pointer of a guest address is the address itself. */
#define RAW(va) ((volatile uint32_t *)(uintptr_t)(uint32_t)(va))

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static uint32_t call(int slot, int nargs, const uint32_t *args)
{
    uint32_t *sp = (uint32_t *)RAW(STACK_VA);
    int i;

    sp[0] = 0xBEEF0001u;
    for (i = 0; i < nargs; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(slot_va[slot])();
    return g_eax;
}

static uint32_t vm_alloc(uint32_t *base, uint32_t *size, uint32_t type)
{
    uint32_t args[5], st;

    *RAW(ARG_VA) = *base;
    *RAW(ARG_VA + 4) = *size;
    args[0] = ARG_VA; args[1] = 0; args[2] = ARG_VA + 4; args[3] = type;
    args[4] = PAGE_READWRITE;
    st = call(S_ALLOC, 5, args);
    *base = *RAW(ARG_VA);
    *size = *RAW(ARG_VA + 4);
    return st;
}

static uint32_t vm_free(uint32_t base)
{
    uint32_t args[3];

    *RAW(ARG_VA) = base;
    *RAW(ARG_VA + 4) = 0;
    args[0] = ARG_VA; args[1] = ARG_VA + 4; args[2] = MEM_RELEASE;
    return call(S_FREE, 3, args);
}

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long n;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

static DWORD page_state(uint32_t va)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((LPCVOID)(uintptr_t)va, &mbi, sizeof mbi))
        return 0;
    return mbi.State;
}

static __declspec(thread) uint32_t t_value = 0x7105EED0u;

static DWORD WINAPI thread_body(LPVOID arg)
{
    uint32_t mine = t_value;            /* the initial value: TLS is set up */
    t_value = (uint32_t)(uintptr_t)arg;
    return mine == 0x7105EED0u && t_value == (uint32_t)(uintptr_t)arg ? 0x600Du : 0xBADu;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tools/conformance/test.xbe";
    size_t xbe_len = 0;
    unsigned char *xbe;
    char d[200];
    uint32_t base, hdr_size, lfanew, a = 0, a_size = 4096, b, b_size, st;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    ram = (argc > 2 && atoi(argv[2]) == 128) ? 128u << 20 : 64u << 20;
    _putenv("RECOMP_EXT_VMA=1");
    xbe = load_file(path, &xbe_len);
    if (!xbe || xbe_len < 0x200) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    memcpy(&base, xbe + 0x104, 4);
    memcpy(&hdr_size, xbe + 0x108, 4);
    if (ram != (64u << 20))
        xbox_SetTotalRam(ram);
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }
    printf("RAM %u MB, identity layout\n", ram >> 20);

    /* 1. Guest address = host address. */
    check(xbox_MemoryLayoutReady() && xbox_GetMemoryBase() == NULL
              && xbox_GetMemoryOffset() == 0 && g_xbox_mem_offset == 0,
          "the layout is ready with a null base and a zero offset", NULL);
    *RAW(WORD_VA) = 0x1DE47171u;
    check(MEM32(WORD_VA) == 0x1DE47171u && XBOX_HOST_ADDR(WORD_VA) == WORD_VA,
          "RAM: a guest address is its host address", NULL);
    MEM32(ram - 4u) = 0x70B0F2A4u;
    check(*RAW(ram - 4u) == 0x70B0F2A4u, "the last word of RAM is writable", NULL);
    *RAW(0x80100030u) = 0xC0471600u;
    check(MEM32(0x80100030u) == 0xC0471600u
              && XBOX_HOST_ADDR(0x80100030u) == 0x80100030u,
          "the contiguous window is at its own address", "0x80100030");

    /* 2. The header: the executable's "MZ" and e_lfanew, the XBE's rest. */
    lfanew = *RAW(base + 0x3C);
    snprintf(d, sizeof d, "e_lfanew 0x%X, header 0x%X bytes", lfanew, hdr_size);
    check(*(volatile uint16_t *)(uintptr_t)base == 0x5A4D,
          "the header page keeps the executable's MZ", d);
    check(lfanew >= 0x200 && lfanew < hdr_size
              && *RAW(base + lfanew) == IMAGE_NT_SIGNATURE,
          "e_lfanew leads to the moved NT headers inside the XBE header", d);
    check(xbox_XbeHeaderMagic() == 0x48454258u, "the XBE magic as loaded is XBEH", NULL);
    check(memcmp((const void *)(uintptr_t)(base + 0x40), xbe + 0x40, 0x200 - 0x40) == 0
              && memcmp((const void *)(uintptr_t)(base + 2), xbe + 2, 0x3C - 2) == 0,
          "the XBE header's fields are at their guest addresses", NULL);
    {
        uint32_t nsec, sh, va, vsize, raw, rsize;
        memcpy(&nsec, xbe + 0x11C, 4);
        memcpy(&sh, xbe + 0x120, 4);
        memcpy(&va, xbe + sh - base + 4, 4);
        memcpy(&vsize, xbe + sh - base + 8, 4);
        memcpy(&raw, xbe + sh - base + 12, 4);
        memcpy(&rsize, xbe + sh - base + 16, 4);
        snprintf(d, sizeof d, "%u sections, first at 0x%08X", nsec, va);
        check(nsec > 0 && raw + rsize <= xbe_len
                  && memcmp((const void *)(uintptr_t)va, xbe + raw, rsize) == 0,
              "the XBE section is at its address", d);
    }

    /* 3. Threads after the split. */
    {
        HANDLE h[4];
        DWORD code, ok = 1;
        for (i = 0; i < 4; i++)
            h[i] = CreateThread(NULL, 0, thread_body, (LPVOID)(uintptr_t)(0x100 + i), 0, NULL);
        for (i = 0; i < 4; i++) {
            if (!h[i] || WaitForSingleObject(h[i], 5000) != WAIT_OBJECT_0
                    || !GetExitCodeThread(h[i], &code) || code != 0x600Du)
                ok = 0;
            if (h[i]) CloseHandle(h[i]);
        }
        check(ok && t_value == 0x7105EED0u, "threads start after the split and their TLS works", NULL);
    }

    /* 4. What stays unmapped or held. */
    check(page_state(0) == MEM_FREE && page_state(0x4000) == MEM_FREE,
          "page zero and the low 64 KB stay unmapped", NULL);
    snprintf(d, sizeof d, "state 0x%lX", (unsigned long)page_state(0x88000000u));
    check(page_state(0x88000000u) == MEM_RESERVE && page_state(0x8FFFF000u) == MEM_RESERVE,
          "the folded device range is held", d);
    snprintf(d, sizeof d, "fs 0x%08X", g_fs_base);
    check(g_fs_base == XBOX_TIB_MAIN && XBOX_TIB_MAIN >= XBOX_IDENTITY_POOL_TOP
              && MEM32(g_fs_base + 0x18) == g_fs_base,
          "the main TIB is above the guest pool", d);

    /* 5. The guest pool. */
    for (i = 0; i < N_SLOTS; i++)
        *RAW(THUNK_VA + 4 * i) = 0x80000000u | ORD[i];
    xbox_kernel_set_thunk_address(THUNK_VA, N_SLOTS);
    xbox_kernel_bridge_init();
    for (i = 0; i < N_SLOTS; i++) {
        slot_va[i] = *RAW(THUNK_VA + 4 * i);
        if (!recomp_lookup_kernel(slot_va[i])) {
            printf("ordinal %u did not resolve to a bridge entry point\n", ORD[i]);
            return 2;
        }
    }
    st = vm_alloc(&a, &a_size, MEM_COMMIT | MEM_TOP_DOWN);
    snprintf(d, sizeof d, "status 0x%08X base 0x%08X", st, a);
    check(st == 0 && a >= ram && a + a_size <= XBOX_IDENTITY_POOL_TOP,
          "a reservation lands in the guest pool", d);
    check(st == 0 && *RAW(a) == 0 && *RAW(a + 4092) == 0, "it comes back zeroed", d);
    if (st == 0) {
        *RAW(a + 8) = 0xA11A5ED0u;
        check(MEM32(a + 8) == 0xA11A5ED0u && XBOX_HOST_ADDR(a + 8) == a + 8,
              "it is the same memory at its address", d);
        check(vm_free(a) == 0, "it is released", d);
        b = 0; b_size = 4096;
        st = vm_alloc(&b, &b_size, MEM_COMMIT | MEM_TOP_DOWN);
        snprintf(d, sizeof d, "status 0x%08X base 0x%08X", st, b);
        check(st == 0 && *RAW(b + 8) == 0, "a reservation after a free is zeroed again", d);
    }
    b = ram + 0x01000000u; b_size = 2 * GRANULE;
    st = vm_alloc(&b, &b_size, MEM_RESERVE | MEM_COMMIT);
    snprintf(d, sizeof d, "status 0x%08X base 0x%08X", st, b);
    check(st == 0 && b == ram + 0x01000000u, "a reservation at a fixed pool address is placed there", d);

    printf("%s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}
#endif
