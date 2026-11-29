/*
 * A reservation of a granule or more owns whole 64 KB granules.
 *
 * The console's kernel reserves address space the way NT does, in 64 KB
 * granules, and a title can build on that. One does: its small-block
 * allocator takes a page per VirtualAlloc, flags the page's 64 KB granule in
 * a bitmap, and its free() treats every pointer inside a flagged granule as a
 * pool page, reading a pool index from the page's last 8 bytes. The bridge
 * packed reservations at 4 KB, so the last page of a 1 MB heap segment shared
 * a granule with the first pool page, and freeing a heap block from that page
 * read garbage as a pool index (and pushed heap memory onto a pool's free
 * list, which later surfaced as a corrupted heap).
 *
 * Every reservation in its own granules would cost 64 KB of RAM per page
 * here, where it costs only address space on the console: Forza Motorsport
 * ran the 48 MB heap out that way. So the bridge keeps the guarantee the
 * allocator needs and no more: a reservation of 64 KB or more starts on a
 * granule and owns all of its granules, the last one included; a smaller
 * one stays page-aligned and never lands in a granule such a reservation
 * owns.
 *
 * Through the thunk dispatcher, the path a title's kernel calls take, on the
 * synthetic XBE and the guest heap. No title and no game files.
 *   1. A heap-segment-sized reservation that does not end on a granule
 *      starts on one, and a page reserved after it lands in none of its
 *      granules -- including the part-used last one.
 *   2. A page reserved before a large reservation is not inside it either.
 *   3. Page reservations stay page-sized: two in a row may share a granule.
 *   4. RegionSize comes back page-rounded, not granule-rounded.
 *   5. MEM_COMMIT on an existing reservation keeps the base.
 *   6. A released large reservation's granules are reused by the next large
 *      one, still aligned and still free of every live page.
 *   7. With RECOMP_EXT_VMA (the address tracker above RAM), page reservations
 *      get NT's rule outright: each owns whole granules, so two never share
 *      one, and only the page asked for is reported.
 */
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
extern ptrdiff_t g_xbox_mem_offset;

#define THUNK_VA 0x10000u
#define STACK_VA 0x20000u
#define ARG_VA   0x30000u          /* the PVOID* and PULONG the call fills */

#ifndef MEM_COMMIT                  /* winnt.h has them on Windows */
#define MEM_COMMIT  0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_RELEASE 0x8000u
#define PAGE_READWRITE 0x04u
#endif
#define GRANULE 0x10000u

enum { S_ALLOC, S_FREE, S_POOL, S_POOLFREE, N_SLOTS };
static const uint32_t ORD[N_SLOTS] = {
    184,   /* NtAllocateVirtualMemory */
    199,   /* NtFreeVirtualMemory */
    14,    /* ExAllocatePool */
    17,    /* ExFreePool */
};

static uint32_t slot_va[N_SLOTS];
static int failures;

#define G(va) ((uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static recomp_func_t resolve(int slot)
{
    return recomp_lookup_kernel(slot_va[slot]);
}

/* stdcall call through the dispatcher; returns eax. */
static uint32_t call(int slot, int nargs, const uint32_t *args)
{
    uint32_t *sp = G(STACK_VA);
    int i;

    sp[0] = 0xBEEF0001u;                 /* guest return address */
    for (i = 0; i < nargs; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    resolve(slot)();
    return g_eax;
}

/* NtAllocateVirtualMemory(&base, 0, &size, type, PAGE_READWRITE). Returns the
 * status; *base and *size come back as the kernel wrote them. */
static uint32_t vm_alloc(uint32_t *base, uint32_t *size, uint32_t type)
{
    uint32_t args[5], st;

    *G(ARG_VA) = *base;
    *G(ARG_VA + 4) = *size;
    args[0] = ARG_VA;
    args[1] = 0;
    args[2] = ARG_VA + 4;
    args[3] = type;
    args[4] = PAGE_READWRITE;
    st = call(S_ALLOC, 5, args);
    *base = *G(ARG_VA);
    *size = *G(ARG_VA + 4);
    return st;
}

static uint32_t vm_free(uint32_t base)
{
    uint32_t args[3];

    *G(ARG_VA) = base;
    *G(ARG_VA + 4) = 0;
    args[0] = ARG_VA;
    args[1] = ARG_VA + 4;
    args[2] = MEM_RELEASE;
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

/* The granules a reservation of size bytes at base owns: all of them, the
 * part-used last one included. */
#define granules(size) (((size) + GRANULE - 1) & ~(GRANULE - 1))
#define inside(va, base, size) ((va) >= (base) && (va) < (base) + granules(size))
#define granule_of(va) ((va) & ~(GRANULE - 1))

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "tools/conformance/test.xbe";
    size_t xbe_len = 0;
    unsigned char *xbe;
    char d[160];
    int i;
    uint32_t a = 0, a_size = 4096, b = 0, b_size = 4096;
    uint32_t seg = 0, seg_size, big = 0, big_size = 0x40000u, c = 0, c_size = 0x80000u;
    uint32_t pool, st;

    setvbuf(stdout, NULL, _IONBF, 0);
    xbe = load_file(path, &xbe_len);
    if (!xbe) {
        printf("cannot read %s -- run: python tools/conformance/mkxbe.py\n", path);
        return 2;
    }
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        puts("xbox_MemoryLayoutInit failed");
        return 2;
    }

    for (i = 0; i < N_SLOTS; i++)
        *G(THUNK_VA + 4 * i) = 0x80000000u | ORD[i];
    xbox_kernel_set_thunk_address(THUNK_VA, N_SLOTS);
    xbox_kernel_bridge_init();
    for (i = 0; i < N_SLOTS; i++) {
        slot_va[i] = *G(THUNK_VA + 4 * i);
        if (!resolve(i)) {
            printf("ordinal %u did not resolve to a bridge entry point\n", ORD[i]);
            return 2;
        }
    }

    /* 1. A heap segment, then a pool page. */
    seg_size = 0x100000u - 0x3000u;          /* does not end on a granule */
    st = vm_alloc(&seg, &seg_size, MEM_RESERVE | MEM_COMMIT);
    snprintf(d, sizeof d, "status 0x%08X base 0x%08X size 0x%X", st, seg, seg_size);
    check(st == 0 && seg != 0, "a segment-sized reservation succeeds", d);
    check((seg & (GRANULE - 1)) == 0, "it starts on a 64 KB boundary", d);
    {
        uint32_t args[2] = { 0x30, 0 };
        pool = call(S_POOL, 1, args);        /* something small in between */
    }
    st = vm_alloc(&a, &a_size, MEM_RESERVE | MEM_COMMIT);
    snprintf(d, sizeof d, "status 0x%08X page 0x%08X, segment 0x%08X-0x%08X",
             st, a, seg, seg + granules(seg_size));
    check(st == 0 && a != 0 && (a & 0xFFFu) == 0, "a page reservation after it succeeds, page-aligned", d);
    check(!inside(a, seg, seg_size), "the page lands in none of the segment's granules", d);
    snprintf(d, sizeof d, "pool block 0x%08X, segment 0x%08X", pool, seg);
    check(pool != 0 && !inside(pool, seg, seg_size),
          "a kernel pool block lands in none of them either", d);

    /* 2. A page first, then a large reservation. */
    st = vm_alloc(&big, &big_size, MEM_RESERVE | MEM_COMMIT);
    snprintf(d, sizeof d, "status 0x%08X large 0x%08X page 0x%08X", st, big, a);
    check(st == 0 && big != 0 && (big & (GRANULE - 1)) == 0,
          "a second large reservation starts on a granule", d);
    check(!inside(a, big, big_size), "an earlier page is not inside it", d);

    /* 3. Pages stay pages. */
    st = vm_alloc(&b, &b_size, MEM_RESERVE | MEM_COMMIT);
    snprintf(d, sizeof d, "status 0x%08X A 0x%08X B 0x%08X", st, a, b);
    check(st == 0 && b != 0 && b != a && (b & 0xFFFu) == 0,
          "a second page reservation succeeds, page-aligned", d);
    check(!inside(b, seg, seg_size) && !inside(b, big, big_size),
          "and lands in no large reservation's granules", d);

    /* 7. NT's rule for small reservations, when the tracker is on. */
    if (getenv("RECOMP_EXT_VMA")) {
        snprintf(d, sizeof d, "A 0x%08X B 0x%08X", a, b);
#if !defined(RECOMP_ADDR_MASK)
        check((a & (GRANULE - 1)) == 0 && (b & (GRANULE - 1)) == 0,
              "RECOMP_EXT_VMA: page reservations start on a granule", d);
#endif
        /* With the address mask, small reservations are folded: page-aligned
         * at k * RAM + P, and each lands in a granule of its own. */
        check(granule_of(a) != granule_of(b),
              "RECOMP_EXT_VMA: two page reservations never share one", d);
    }

    /* 4. Sizes come back page-rounded. */
    snprintf(d, sizeof d, "segment %u, page A %u, page B %u", seg_size, a_size, b_size);
    check(seg_size == 0x100000u - 0x3000u && a_size == 4096 && b_size == 4096,
          "RegionSize written back is the page-rounded request", d);
    {
        uint32_t odd = 0, odd_size = 5000;
        st = vm_alloc(&odd, &odd_size, MEM_RESERVE | MEM_COMMIT);
        snprintf(d, sizeof d, "status 0x%08X size %u", st, odd_size);
        check(st == 0 && odd_size == 8192, "a 5000-byte request is reported as 8192", d);
        if (st == 0) vm_free(odd);
    }

    /* 5. MEM_COMMIT on a reservation keeps its base. */
    {
        uint32_t base = a, size = 4096;
        st = vm_alloc(&base, &size, MEM_COMMIT);
        snprintf(d, sizeof d, "status 0x%08X base 0x%08X (was 0x%08X)", st, base, a);
        check(st == 0 && base == a, "MEM_COMMIT on page A keeps the base", d);
    }

    /* 6. Release the segment; the next large reservation is clean. */
    st = vm_free(seg);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0, "NtFreeVirtualMemory(segment, MEM_RELEASE) succeeds", d);
    st = vm_alloc(&c, &c_size, MEM_RESERVE | MEM_COMMIT);
    snprintf(d, sizeof d, "status 0x%08X base 0x%08X", st, c);
    check(st == 0 && c != 0 && (c & (GRANULE - 1)) == 0,
          "a large reservation after a release is granule-aligned", d);
    snprintf(d, sizeof d, "C 0x%08X A 0x%08X B 0x%08X pool 0x%08X", c, a, b, pool);
    check(!inside(a, c, c_size) && !inside(b, c, c_size) && !inside(pool, c, c_size),
          "its granules hold none of the live pages or pool blocks", d);

    vm_free(a);
    vm_free(b);
    vm_free(big);
    vm_free(c);
    {
        uint32_t args[1] = { pool };
        call(S_POOLFREE, 1, args);
    }

    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
