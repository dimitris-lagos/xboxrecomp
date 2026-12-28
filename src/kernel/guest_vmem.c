#include "guest_vmem.h"
#include "xbox_memory_layout.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VMEM_PAGE           4096u

#define MEM_COMMIT_FLAG     0x1000u
#define MEM_RESERVE_FLAG    0x2000u
#define MEM_DECOMMIT_FLAG   0x4000u
#define MEM_RELEASE_FLAG    0x8000u
#define MEM_FREE_STATE      0x10000u
#define MEM_PRIVATE_TYPE    0x20000u

/* winnt.h defines these on Windows builds; only fill in what is missing. */
#ifndef STATUS_INVALID_PARAMETER
#define STATUS_INVALID_PARAMETER       0xC000000Du
#endif
#ifndef STATUS_NO_MEMORY
#define STATUS_NO_MEMORY               0xC0000017u
#endif
#define STATUS_CONFLICTING_ADDRESSES   0xC0000018u

typedef struct {
    uint32_t owner;           /* VA of the reservation this page belongs to, 0 = free */
    uint16_t state;           /* 0 = free, MEM_RESERVE_FLAG or MEM_COMMIT_FLAG */
    uint16_t protect;
    uint32_t reserve_protect; /* protection the reservation was created with */
} guest_page_t;

static guest_page_t *s_pages;   /* one entry per page from s_lo to s_top */
static uint32_t s_mirror_lo;    /* first address that aliases low memory */
static uint32_t s_lo;           /* first tracked address: the top of the mirrors */
static uint32_t s_top;          /* end of what the host let us reserve */
static ptrdiff_t s_offset;      /* host address minus guest address */
/* The host memory is not ours to reserve or free: the identity window
 * (guest_vmem_init_identity). Commits zero pages instead. */
static int s_preowned;
static SRWLOCK s_lock = SRWLOCK_INIT;

#if defined(RECOMP_ADDR_MASK)
/* guest_vmem_init_alias: pages are heap pages seen through a RAM mirror. */
static int s_alias;
static uint32_t s_ram;          /* the mirror stride */
static uint32_t s_mirrors;      /* bit k: mirror k is mapped on the host */
#define VMEM_HOST(va) ((void *)((uintptr_t)((uint32_t)(va) & (uint32_t)(RECOMP_ADDR_MASK)) \
                                + (uintptr_t)s_offset))
#else
#define s_alias 0
#define VMEM_HOST(va) ((void *)((uintptr_t)(va) + (uintptr_t)s_offset))
#endif

static uint32_t page_index(uint32_t va) { return (va - s_lo) / VMEM_PAGE; }

int guest_vmem_active(void) { return s_pages != NULL; }

/* How far up from `host` the host address space is free, at most `limit`
 * bytes. The guest's user range and the host's are not the same thing: with the
 * guest image mapped at 0x10000, guest 0x7FFD0000 is host 0x7FFE0000, which on
 * Windows is KUSER_SHARED_DATA, so a straight reservation of the whole range
 * fails outright. */
static size_t host_free_run(uintptr_t host, size_t limit)
{
    uintptr_t cur = host;

    while (cur - host < limit) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)cur, &mbi, sizeof mbi) || mbi.State != MEM_FREE)
            break;
        cur = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return cur - host < limit ? cur - host : limit;
}

/* Reserve the host range for [s_lo, s_top). The mirrors are the last thing the
 * layout maps, so right after them is when a fixed host address is most likely
 * to still be free; asked for lazily, deep into boot, the range was taken by
 * something else nearly every run. MEM_RESERVE only: commits happen where a
 * title commits, as on the console. */
int guest_vmem_init(ptrdiff_t offset, uint64_t mirror_lo, uint64_t mirror_top)
{
    size_t bytes;
    void *host;

    if (s_pages || !getenv("RECOMP_EXT_VMA"))
        return 0;
    if (mirror_top >= GUEST_VMEM_TOP) {
        fprintf(stderr, "  Extended VMA: the mirrors reach 0x%llX, past user space;"
                        " nothing above them to track\n",
                (unsigned long long)mirror_top);
        return 0;
    }

    s_offset = offset;
    s_mirror_lo = (uint32_t)mirror_lo;
    s_lo = (uint32_t)mirror_top;
    host = (void *)((uintptr_t)s_lo + (uintptr_t)offset);

    bytes = host_free_run((uintptr_t)host, GUEST_VMEM_TOP - s_lo) & ~(size_t)0xFFFF;
    if (bytes && !VirtualAlloc(host, bytes, MEM_RESERVE, PAGE_NOACCESS))
        bytes = 0;
    if (!bytes) {
        fprintf(stderr, "  Extended VMA: could not reserve host memory at %p (error %lu);"
                        " the tracker stays off\n", host, GetLastError());
        return 0;
    }
    s_top = s_lo + (uint32_t)bytes;
    s_pages = calloc(bytes / VMEM_PAGE, sizeof s_pages[0]);
    if (!s_pages) {
        VirtualFree(host, 0, MEM_RELEASE);
        fprintf(stderr, "  Extended VMA: out of memory for the page table\n");
        return 0;
    }
    fprintf(stderr, "  Extended VMA: reserved %u MB at %p, guest 0x%08X..0x%08X%s\n",
            (unsigned)(bytes / (1024 * 1024)), host, s_lo, s_top,
            s_top < GUEST_VMEM_TOP ? " (the host has something above that)" : "");
    return 1;
}

#if defined(RECOMP_ADDR_MASK)
int guest_vmem_init_alias(ptrdiff_t offset, uint32_t ram_size, uint32_t mirrors_mapped)
{
    if (s_pages || !getenv("RECOMP_EXT_VMA") || !ram_size || ram_size >= GUEST_VMEM_TOP)
        return 0;
    s_offset = offset;
    s_mirror_lo = s_lo = ram_size;
    s_top = GUEST_VMEM_TOP;
    s_ram = ram_size;
    s_mirrors = mirrors_mapped;
    s_pages = calloc((s_top - s_lo) / VMEM_PAGE, sizeof s_pages[0]);
    if (!s_pages) {
        fprintf(stderr, "  Extended VMA: out of memory for the page table\n");
        return 0;
    }
    s_alias = 1;
    fprintf(stderr, "  Extended VMA: folded addresses, guest 0x%08X..0x%08X; small"
                    " reservations are heap pages placed in a RAM mirror (mirrors mapped"
                    " 0x%08X)\n", s_lo, s_top, mirrors_mapped);
    return 1;
}
#endif

#if defined(RECOMP_IDENTITY_LAYOUT)
int guest_vmem_init_identity(uint32_t lo, uint32_t top)
{
    if (s_pages || !getenv("RECOMP_EXT_VMA") || lo >= top)
        return 0;
    s_offset = 0;
    s_mirror_lo = s_lo = (lo + 0xFFFFu) & ~0xFFFFu;
    s_top = top & ~0xFFFFu;
    s_pages = calloc((s_top - s_lo) / VMEM_PAGE, sizeof s_pages[0]);
    if (!s_pages) {
        fprintf(stderr, "  Extended VMA: out of memory for the page table\n");
        return 0;
    }
    s_preowned = 1;
    fprintf(stderr, "  Extended VMA: identity layout, guest pool 0x%08X..0x%08X (%u MB) in"
                    " the executable's window\n", s_lo, s_top, (s_top - s_lo) >> 20);
    return 1;
}
#endif

void guest_vmem_shutdown(void)
{
    if (s_pages && !s_alias && !s_preowned)
        VirtualFree((void *)((uintptr_t)s_lo + (uintptr_t)s_offset), 0, MEM_RELEASE);
    free(s_pages);
    s_pages = NULL;
    s_preowned = 0;
#if defined(RECOMP_ADDR_MASK)
    s_alias = 0;
#endif
}

/* Commits [start, end) of the host reservation. Zeroes the pages, as
 * VirtualAlloc does. */
static int extvma_commit(uint32_t start, uint32_t end)
{
    void *host = VMEM_HOST(start);

    if (s_alias || s_preowned) {
        /* Heap pages, or the identity window: zero the ones not committed
         * yet, keep the rest, as a commit over committed pages does. */
        uint32_t va;
        for (va = start; va < end; va += VMEM_PAGE)
            if (s_pages[page_index(va)].state != MEM_COMMIT_FLAG)
                memset(VMEM_HOST(va), 0, VMEM_PAGE);
        return 1;
    }
    if (!VirtualAlloc(host, (SIZE_T)(end - start), MEM_COMMIT, PAGE_READWRITE)) {
        fprintf(stderr, "guest_vmem: failed to commit %p (%u bytes, error %lu)\n",
                host, end - start, GetLastError());
        return 0;
    }
    return 1;
}

/* True when every page in [start, end) is free. */
static int range_is_free(uint32_t start, uint32_t end)
{
    uint32_t p;
    for (p = page_index(start); p < page_index(end); ++p) {
        if (s_pages[p].state != 0)
            return 0;
    }
    return 1;
}

/* True when every page in [start, end) belongs to one reservation. */
static int range_owned_by(uint32_t start, uint32_t end, uint32_t owner)
{
    uint32_t p;
    if (!owner)
        return 0;
    for (p = page_index(start); p < page_index(end); ++p) {
        if (s_pages[p].owner != owner)
            return 0;
    }
    return 1;
}

static int allocate_locked(uint32_t *base, uint32_t *size, uint32_t alloc_type,
                           uint32_t protect, uint32_t *status)
{
    uint32_t requested_base = *base;
    uint32_t requested_size = *size;
    uint32_t start, end, p, owner;
    int is_reserve = (alloc_type & MEM_RESERVE_FLAG) != 0;
    int is_commit  = (alloc_type & MEM_COMMIT_FLAG) != 0;
    uint64_t end64;

    /* Between the start of the mirrors and the top of them, every address is
     * physical RAM seen again: there is no distinct memory to hand out, and a
     * title that reserved there would zero live data at the wrapped address
     * (confirmed: it wiped .rdata). Above s_top the host would not give us the
     * range. Refuse both cleanly, so the caller's own address-mismatch retry
     * picks a real address. */
    if (requested_base < s_lo || (requested_base >= s_top && requested_base < GUEST_VMEM_TOP)) {
        *status = STATUS_CONFLICTING_ADDRESSES;
        return 1;
    }

    *status = STATUS_INVALID_PARAMETER;
    if (!requested_size || (!is_reserve && !is_commit))
        return 1;

    /* A commit's base lands on a real page; a reservation's base rounds down
     * to the 64 KiB allocation granule. */
    start = requested_base & ~(is_reserve ? 0xFFFFu : (VMEM_PAGE - 1));
    end64 = (uint64_t)requested_base + requested_size;
    end64 = (end64 + VMEM_PAGE - 1) & ~(uint64_t)(VMEM_PAGE - 1);
    if (start < s_lo || end64 > s_top || end64 <= start)
        return 1;
    end = (uint32_t)end64;

    if (is_reserve) {
        if (s_alias) {
            /* The folded page belongs to the heap: nothing distinct to give. */
            *status = STATUS_CONFLICTING_ADDRESSES;
            return 1;
        }
        if (!range_is_free(start, end)) {
            *status = STATUS_CONFLICTING_ADDRESSES;
            return 1;
        }
        if (is_commit && !extvma_commit(start, end)) {
            *status = STATUS_NO_MEMORY;
            return 1;
        }
        owner = start;
        for (p = page_index(start); p < page_index(end); ++p) {
            s_pages[p].owner = owner;
            s_pages[p].state = (uint16_t)(is_commit ? MEM_COMMIT_FLAG : MEM_RESERVE_FLAG);
            s_pages[p].reserve_protect = protect;
            s_pages[p].protect = (uint16_t)(is_commit ? protect : 0);
        }
    } else {
        /* MEM_COMMIT alone: every page must already belong to one reservation. */
        owner = s_pages[page_index(start)].owner;
        if (!range_owned_by(start, end, owner)) {
            *status = STATUS_CONFLICTING_ADDRESSES;
            return 1;
        }
        if (!extvma_commit(start, end)) {
            *status = STATUS_NO_MEMORY;
            return 1;
        }
        for (p = page_index(start); p < page_index(end); ++p) {
            s_pages[p].state = (uint16_t)MEM_COMMIT_FLAG;
            s_pages[p].protect = (uint16_t)protect;
        }
    }

    *base = start;
    *size = end - start;
    *status = 0;
    return 1;
}

#define MEM_TOP_DOWN_FLAG   0x100000u
#define VMEM_GRANULE        0x10000u

#if defined(RECOMP_ADDR_MASK)
/* Folded addresses: the pages come from the heap and the address from a
 * mirror (see guest_vmem_init_alias). k runs over the mirrors, top-down for
 * MEM_TOP_DOWN; the first whose granules around k * s_ram + page are all
 * unused wins, so the reservation is alone in its granules.
 *
 * A 64 KB granule of heap holds 16 pages but there are at most 15 mirrors
 * (fewer where one failed to map), so the pages of one granule can run out
 * of places. That page is kept aside and the next one tried, then a page on
 * a granule of its own; the ones kept aside go back to the heap at the end.
 * Failing here is not harmless: the bridge then packs the page into the heap
 * at 4 KB, where it shares a granule -- the corruption this tracker exists to
 * prevent. */
#define ALIAS_TRIES 4
static int alias_place_locked(uint32_t phys, uint32_t bytes, uint32_t alloc_type,
                              uint32_t *va_out)
{
    uint32_t kmax = (s_top - 1) / s_ram, k, n, n_fold, va;
    int found = 0;

    for (n = 1; n <= kmax && !found; n++) {
        uint64_t lo, hi;
        k = (alloc_type & MEM_TOP_DOWN_FLAG) ? kmax + 1 - n : n;
        if (k >= 32 || !(s_mirrors >> k & 1u))
            continue;
        va = k * s_ram + phys;
        /* Lifted code reaches the page at its folded address, which can be in
         * another mirror: that one must be mapped, not some host memory. */
        n_fold = (va & (uint32_t)(RECOMP_ADDR_MASK)) / s_ram;
        if (n_fold && !(s_mirrors >> n_fold & 1u))
            continue;
        lo = va & ~(uint64_t)(VMEM_GRANULE - 1);
        hi = ((uint64_t)va + bytes + VMEM_GRANULE - 1) & ~(uint64_t)(VMEM_GRANULE - 1);
        if (lo < s_lo || hi > s_top)
            continue;
        found = range_is_free((uint32_t)lo, (uint32_t)hi);
        if (found)
            *va_out = va;
    }
    return found;
}

static int alias_allocate_anywhere(uint32_t *base, uint32_t *size, uint32_t alloc_type,
                                   uint32_t protect, uint32_t *status)
{
    uint32_t bytes = (*size + VMEM_PAGE - 1) & ~(VMEM_PAGE - 1);
    uint32_t phys = 0, va = 0, p, aside[ALIAS_TRIES];
    int commit = (alloc_type & MEM_COMMIT_FLAG) != 0, found = 0, tries = 0, i;

    if (!bytes || bytes >= s_ram)
        return 0;
    while (!found && tries < ALIAS_TRIES) {
        /* The last try: a page that starts a granule of its own. */
        phys = xbox_HeapAlloc(bytes, tries == ALIAS_TRIES - 1 ? VMEM_GRANULE : VMEM_PAGE);
        if (!phys)
            break;
        if (phys + bytes <= s_ram) {
            AcquireSRWLockExclusive(&s_lock);
            found = alias_place_locked(phys, bytes, alloc_type, &va);
            if (!found)
                ReleaseSRWLockExclusive(&s_lock);
        }
        if (!found)
            aside[tries++] = phys;
    }
    if (found) {
        for (p = page_index(va); p < page_index(va + bytes); ++p) {
            s_pages[p].owner = va;
            s_pages[p].state = (uint16_t)(commit ? MEM_COMMIT_FLAG : MEM_RESERVE_FLAG);
            s_pages[p].reserve_protect = protect;
            s_pages[p].protect = (uint16_t)(commit ? protect : 0);
        }
        if (commit)
            memset(VMEM_HOST(va), 0, bytes);
        ReleaseSRWLockExclusive(&s_lock);
    }
    for (i = 0; i < tries; i++)
        xbox_HeapFree(aside[i]);
    if (!found) {
        static int warned;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "  Extended VMA: no mirror left for a %u-byte reservation after"
                            " %d tries; it goes to the heap\n", bytes, tries);
        }
        *base = 0;
        return 0;
    }
    *base = va;
    *size = bytes;
    *status = 0;
    return 1;
}
#endif

int guest_vmem_allocate_anywhere(uint32_t *base, uint32_t *size, uint32_t alloc_type,
                                 uint32_t protect, uint32_t *status)
{
    uint64_t need64;
    uint32_t need, lo, hi, g;
    int found = 0, handled = 0;

    if (!s_pages || *base != 0 || !(alloc_type & MEM_RESERVE_FLAG) || !*size)
        return 0;
#if defined(RECOMP_ADDR_MASK)
    if (s_alias)
        return alias_allocate_anywhere(base, size, alloc_type, protect, status);
#endif
    need64 = ((uint64_t)*size + VMEM_GRANULE - 1) & ~(uint64_t)(VMEM_GRANULE - 1);
    lo = (s_lo + VMEM_GRANULE - 1) & ~(VMEM_GRANULE - 1);
    hi = s_top & ~(VMEM_GRANULE - 1);
    if (hi <= lo || need64 > hi - lo)
        return 0;
    need = (uint32_t)need64;

    AcquireSRWLockExclusive(&s_lock);
    if (alloc_type & MEM_TOP_DOWN_FLAG) {
        for (g = hi - need; ; g -= VMEM_GRANULE) {
            if (range_is_free(g, g + need)) { found = 1; break; }
            if (g < lo + VMEM_GRANULE) break;
        }
    } else {
        for (g = lo; g + need <= hi; g += VMEM_GRANULE)
            if (range_is_free(g, g + need)) { found = 1; break; }
    }
    if (found) {
        *base = g;
        handled = allocate_locked(base, size, alloc_type & ~MEM_TOP_DOWN_FLAG, protect, status);
        if (handled && *status != 0)
            handled = 0;                /* leave it to the caller's own path */
    }
    ReleaseSRWLockExclusive(&s_lock);
    if (!handled)
        *base = 0;
    return handled;
}

int guest_vmem_committed(uint32_t va, uint32_t bytes)
{
    uint64_t end = (uint64_t)va + (bytes ? bytes : 1);
    uint32_t p;
    int ok = 1;

    if (!s_pages || va < s_lo || end > s_top)
        return 0;
    AcquireSRWLockShared(&s_lock);
    for (p = page_index(va); p <= page_index((uint32_t)(end - 1)); ++p)
        if (s_pages[p].state != MEM_COMMIT_FLAG) { ok = 0; break; }
    ReleaseSRWLockShared(&s_lock);
    return ok;
}

int guest_vmem_allocate(uint32_t *base, uint32_t *size, uint32_t alloc_type,
                        uint32_t protect, uint32_t *status)
{
    int handled;

    /* base = 0 means "anywhere", and anything below the mirrors is the heap's. */
    if (!s_pages || *base < s_mirror_lo)
        return 0;
    AcquireSRWLockExclusive(&s_lock);
    handled = allocate_locked(base, size, alloc_type, protect, status);
    ReleaseSRWLockExclusive(&s_lock);
    return handled;
}

static int free_locked(uint32_t *base, uint32_t *size, uint32_t free_type,
                       uint32_t *status)
{
    uint32_t start, end, p, owner;
    uint64_t end64;

    *status = STATUS_INVALID_PARAMETER;
    if (*base < s_lo || *base >= s_top)
        return 1;

    start = *base & ~(VMEM_PAGE - 1);
    owner = s_pages[page_index(start)].owner;
    if (!owner)
        return 1;

    if (free_type == MEM_RELEASE_FLAG) {
        /* Release names the exact reservation base and frees all of it; *size
         * must be 0 per the NT contract. */
        if (*size || *base != owner)
            return 1;
        end = start;
        while (end < s_top && s_pages[page_index(end)].owner == owner)
            end += VMEM_PAGE;
    } else if (free_type == MEM_DECOMMIT_FLAG) {
        if (!*size)
            return 1;
        end64 = (uint64_t)*base + *size;
        end64 = (end64 + VMEM_PAGE - 1) & ~(uint64_t)(VMEM_PAGE - 1);
        if (end64 > s_top)
            return 1;
        end = (uint32_t)end64;
        if (!range_owned_by(start, end, owner))
            return 1;
    } else {
        return 1;
    }

    for (p = page_index(start); p < page_index(end); ++p) {
        if (s_pages[p].state == MEM_COMMIT_FLAG)
            memset(VMEM_HOST(s_lo + p * VMEM_PAGE), 0, VMEM_PAGE);
        if (free_type == MEM_RELEASE_FLAG) {
            memset(&s_pages[p], 0, sizeof s_pages[p]);
        } else {
            s_pages[p].state = (uint16_t)MEM_RESERVE_FLAG;
            s_pages[p].protect = 0;
        }
    }

#if defined(RECOMP_ADDR_MASK)
    /* Folded addresses: the pages were the heap's; give them back. */
    if (s_alias && free_type == MEM_RELEASE_FLAG)
        xbox_HeapFree(owner & (s_ram - 1));
#endif
    *base = start;
    *size = end - start;
    *status = 0;
    return 1;
}

int guest_vmem_free(uint32_t *base, uint32_t *size, uint32_t free_type,
                    uint32_t *status)
{
    int handled;

    if (!s_pages || *base < s_mirror_lo)
        return 0;
    AcquireSRWLockExclusive(&s_lock);
    handled = free_locked(base, size, free_type, status);
    ReleaseSRWLockExclusive(&s_lock);
    return handled;
}

/* A region nothing can be allocated in, reported as reserved. */
static void reserved_region(uint32_t info[7], uint32_t lo, uint32_t hi)
{
    info[0] = lo;                       /* BaseAddress */
    info[1] = lo;                       /* AllocationBase */
    info[2] = 0;                        /* AllocationProtect */
    info[3] = hi - lo;                  /* RegionSize */
    info[4] = MEM_RESERVE_FLAG;         /* State */
    info[5] = 0;                        /* Protect */
    info[6] = MEM_PRIVATE_TYPE;         /* Type */
}

int guest_vmem_query(uint32_t address, uint32_t info[7])
{
    guest_page_t first;
    uint32_t start, end;

    if (!s_pages || address < s_mirror_lo || address >= GUEST_VMEM_TOP)
        return 0;

    /* The mirrors are never tracked, so left alone a query reports them as one
     * free region, and a title's own address-space scanner (which uses this
     * query to find free space) keeps proposing an address inside it, being
     * refused, and proposing it again -- forever, on the title this came from.
     * Report them as reserved and the scanner moves past the top on its very
     * next query. The same goes for anything the host would not give us. */
    if (address < s_lo) {
        reserved_region(info, s_mirror_lo, s_lo);
        return 1;
    }
    if (address >= s_top) {
        reserved_region(info, s_top, GUEST_VMEM_TOP);
        return 1;
    }

    AcquireSRWLockExclusive(&s_lock);
    start = address & ~(VMEM_PAGE - 1);
    first = s_pages[page_index(start)];
    end = start + VMEM_PAGE;
    while (end < s_top) {
        const guest_page_t *next = &s_pages[page_index(end)];
        if (next->owner != first.owner || next->state != first.state ||
            next->protect != first.protect)
            break;
        end += VMEM_PAGE;
    }
    ReleaseSRWLockExclusive(&s_lock);

    /* Folded addresses: a page nobody reserved is a heap page seen again, not
     * free address space; report it reserved, as the mirrors are. */
    if (s_alias && !first.state) {
        reserved_region(info, start, end);
        return 1;
    }
    info[0] = start;                                        /* BaseAddress */
    info[1] = first.owner;                                  /* AllocationBase */
    info[2] = first.reserve_protect;                        /* AllocationProtect */
    info[3] = end - start;                                  /* RegionSize */
    info[4] = first.state ? first.state : MEM_FREE_STATE;   /* State */
    info[5] = first.protect;                                /* Protect */
    info[6] = first.state ? MEM_PRIVATE_TYPE : 0;           /* Type */
    return 1;
}
