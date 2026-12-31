/*
 * Folded guest addresses (XBOXRECOMP_ADDR_MASK, recomp_types.h RECOMP_ADDR_MASK).
 *
 * With the option on, lifted code reaches guest address a at
 * base + (a & RECOMP_ADDR_MASK) instead of base + a. The fold is only sound
 * where both name the same bytes, and the runtime's own code (the kernel
 * bridges, the device models) still adds the base without folding. So, on the
 * synthetic XBE and the guest heap, no title and no game files:
 *   1. RAM, a RAM wrap mirror, the contiguous window and the tiled aperture
 *      read the same bytes through XBOX_PTR (folded) as through base + a.
 *   2. With RECOMP_EXT_VMA, a small "anywhere" reservation lands above RAM,
 *      its folded address is a heap page below RAM, it comes back zeroed, and
 *      a write through either address is seen through the other.
 *   3. Two such reservations never share a 64 KB granule, and neither lands
 *      in a granule of the other's folded heap page's own address either.
 *   4. A fixed-address reservation above RAM is refused
 *      (STATUS_CONFLICTING_ADDRESSES): its folded page is the heap's.
 *   5. Releasing one succeeds, and the next reservation is placed again.
 * argv[2] = "128" runs it with 128 MB of RAM (the devkit size).
 */
#include "recomp_types.h"
#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; this harness has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;

#define THUNK_VA 0x10000u
#define STACK_VA 0x20000u
#define ARG_VA   0x30000u

#ifndef MEM_COMMIT
#define MEM_COMMIT  0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_RELEASE 0x8000u
#define MEM_TOP_DOWN 0x100000u
#define PAGE_READWRITE 0x04u
#endif
#define GRANULE 0x10000u
#define CONFLICTING 0xC0000018u

enum { S_ALLOC, S_FREE, N_SLOTS };
static const uint32_t ORD[N_SLOTS] = { 184 /* NtAllocateVirtualMemory */,
                                       199 /* NtFreeVirtualMemory */ };
static uint32_t slot_va[N_SLOTS];
static int failures;

/* The host address the runtime's own code uses: base + a, not folded. */
/* The RAM page a folded address names: the fold keeps RAM's first mirrors
 * below the mask's RAM half, which are RAM again. */
#define PHYS(va) (((uint32_t)(va) & (uint32_t)RECOMP_ADDR_MASK) & (ram - 1u))
#define HOST(va) ((volatile uint32_t *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static uint32_t call(int slot, int nargs, const uint32_t *args)
{
    uint32_t *sp = (uint32_t *)HOST(STACK_VA);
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

    *HOST(ARG_VA) = *base;
    *HOST(ARG_VA + 4) = *size;
    args[0] = ARG_VA; args[1] = 0; args[2] = ARG_VA + 4; args[3] = type;
    args[4] = PAGE_READWRITE;
    st = call(S_ALLOC, 5, args);
    *base = *HOST(ARG_VA);
    *size = *HOST(ARG_VA + 4);
    return st;
}

static uint32_t vm_free(uint32_t base)
{
    uint32_t args[3];

    *HOST(ARG_VA) = base;
    *HOST(ARG_VA + 4) = 0;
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

/* A word written through base + a reads back through the folded pointer,
 * and the other way round. */
static int same_bytes(uint32_t a)
{
    uint32_t v = 0x5EED0000u ^ a;

    *HOST(a) = v;
    if (MEM32(a) != v)
        return 0;
    MEM32(a) = ~v;
    return *HOST(a) == ~v;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tools/conformance/test.xbe";
    uint32_t ram = (argc > 2 && atoi(argv[2]) == 128) ? 128u << 20 : 64u << 20;
    size_t xbe_len = 0;
    unsigned char *xbe;
    char d[200];
    uint32_t a = 0, a_size = 4096, b = 0, b_size = 4096, c = 0, c_size = 4096, st;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
#if !defined(RECOMP_ADDR_MASK)
    puts("built without XBOXRECOMP_ADDR_MASK: nothing to test");
    return 0;
#endif
#if defined(_WIN32)
    _putenv("RECOMP_EXT_VMA=1");
#else
    setenv("RECOMP_EXT_VMA", "1", 1);
#endif
    xbe = load_file(path, &xbe_len);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    if (ram != (64u << 20))
        xbox_SetTotalRam(ram);
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }
    printf("RAM %u MB, mask 0x%08X\n", ram >> 20, (unsigned)(RECOMP_ADDR_MASK));

    /* 1. The views that fold. */
    snprintf(d, sizeof d, "0x%08X", 0x00200010u);
    check(same_bytes(0x00200010u), "RAM: folded and unfolded are the same bytes", d);
    snprintf(d, sizeof d, "0x%08X (RAM 0x00200020)", ram + 0x00200020u);
    check(same_bytes(ram + 0x00200020u) && *HOST(0x00200020u) == *HOST(ram + 0x00200020u),
          "a RAM wrap mirror folds onto RAM", d);
    check(same_bytes(0x80100030u), "the contiguous window folds onto itself", "0x80100030");
    if (xbox_GetTiledApertureSize() > 0x00100040u) {
        *HOST(0x80100040u) = 0x7111ED00u;
        check(MEM32(0xF0100040u) == 0x7111ED00u && same_bytes(0xF0100040u),
              "the tiled aperture folds onto the contiguous window", "0xF0100040");
    }

    snprintf(d, sizeof d, "0xFD000000 folds to 0x%08X", 0xFD000000u & (uint32_t)RECOMP_ADDR_MASK);
    check((0xFD000000u & (uint32_t)RECOMP_ADDR_MASK) >= 0x80000000u + xbox_GetTiledApertureSize()
              && (0xFD000000u & (uint32_t)RECOMP_ADDR_MASK) >= 0x88000000u,
          "device registers fold above the contiguous window", d);

    for (i = 0; i < N_SLOTS; i++)
        *HOST(THUNK_VA + 4 * i) = 0x80000000u | ORD[i];
    xbox_kernel_set_thunk_address(THUNK_VA, N_SLOTS);
    xbox_kernel_bridge_init();
    for (i = 0; i < N_SLOTS; i++) {
        slot_va[i] = *HOST(THUNK_VA + 4 * i);
        if (!recomp_lookup_kernel(slot_va[i])) {
            printf("ordinal %u did not resolve to a bridge entry point\n", ORD[i]);
            return 2;
        }
    }

    /* 2. A small reservation above RAM, backed by a heap page. */
    st = vm_alloc(&a, &a_size, MEM_COMMIT | MEM_TOP_DOWN);
    snprintf(d, sizeof d, "status 0x%08X base 0x%08X folded 0x%08X",
             st, a, PHYS(a));
    check(st == 0 && a >= ram && a < 0x80000000u, "a page reservation lands above RAM", d);
    check(PHYS(a) < ram && (a & 0xFFFu) == 0,
          "its folded address is a page of RAM", d);
    check(MEM32(a) == 0 && MEM32(a + 4092) == 0, "it comes back zeroed", d);
    MEM32(a + 8) = 0xA11A5ED0u;
    check(*HOST(a + 8) == 0xA11A5ED0u
              && *HOST(PHYS(a)) == MEM32(a),
          "folded writes are seen at base + address and at the heap page", d);

    /* 3. Granules stay owned by one reservation. */
    st = vm_alloc(&b, &b_size, MEM_COMMIT | MEM_TOP_DOWN);
    snprintf(d, sizeof d, "status 0x%08X A 0x%08X B 0x%08X", st, a, b);
    check(st == 0 && b >= ram && b != a, "a second page reservation succeeds", d);
    check((a & ~(GRANULE - 1)) != (b & ~(GRANULE - 1)), "the two never share a granule", d);
    check(PHYS(a) != PHYS(b),
          "and are distinct memory", d);

    /* 3b. More pages than one heap granule has mirrors for: every one is
     * still placed above RAM, alone in its granule (none falls back to the
     * heap, where it would share one). */
    {
        enum { MANY = 64 };
        uint32_t v[MANY], vs;
        int j, k2, ok = 1, apart = 1;
        for (j = 0; j < MANY; j++) {
            v[j] = 0; vs = 4096;
            st = vm_alloc(&v[j], &vs, MEM_COMMIT | MEM_TOP_DOWN);
            if (st != 0 || v[j] < ram || v[j] >= 0x80000000u)
                ok = 0;
            for (k2 = 0; k2 < j; k2++)
                if ((v[k2] & ~(GRANULE - 1)) == (v[j] & ~(GRANULE - 1))
                        || PHYS(v[k2]) == PHYS(v[j]))
                    apart = 0;
        }
        snprintf(d, sizeof d, "first 0x%08X last 0x%08X", v[0], v[MANY - 1]);
        check(ok, "64 page reservations in a row all land above RAM", d);
        check(apart, "each in a granule of its own, each distinct memory", d);
        for (j = 0; j < MANY; j++)
            vm_free(v[j]);
    }

    /* 4. A fixed address above RAM is refused. */
    {
        uint32_t f = 0x60000000u, f_size = 0x10000u;
        st = vm_alloc(&f, &f_size, MEM_RESERVE);
        snprintf(d, sizeof d, "status 0x%08X", st);
        check(st == CONFLICTING, "a fixed-address reservation above RAM is refused", d);
    }

    /* 5. Release, then place again. */
    st = vm_free(a);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0, "releasing the first one succeeds", d);
    st = vm_alloc(&c, &c_size, MEM_COMMIT | MEM_TOP_DOWN);
    snprintf(d, sizeof d, "status 0x%08X C 0x%08X B 0x%08X", st, c, b);
    check(st == 0 && c >= ram && (c & ~(GRANULE - 1)) != (b & ~(GRANULE - 1))
              && MEM32(c) == 0,
          "a reservation after the release is placed, zeroed, apart from B", d);

    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
