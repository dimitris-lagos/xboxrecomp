/**
 * Xbox Memory Layout Implementation
 *
 * Maps the XBE data sections to their expected virtual addresses on Windows.
 * This is critical for the recompiled code which references globals by
 * absolute address (e.g., mov eax, [0x004D532C]).
 *
 * Implementation:
 * 1. VirtualAlloc a contiguous region at XBOX_BASE_ADDRESS
 * 2. Copy .rdata and initialized .data from the XBE
 * 3. Zero-fill the BSS region
 * 4. Set memory protection (read-only for .rdata)
 */

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* glibc declares dladdr/Dl_info (RECOMP_WATCH) only under it */
#endif
#include "xbox_memory_layout.h"
#include "kernel.h"
#include "guest_vmem.h"
#include "guest_dirty.h"
#include "kernel_missing.h"
#include "nv2a_flip_hold.h"
#include "nv2a_cpu_read.h"
#include "../platform/host_thread_name.h"
#include "platform/host_time.h"   /* xbox_HostNowNs */
#include "platform/recomp_log.h"  /* recomp_log_on: who reads the timing */
#include "platform/recomp_settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#if !defined(_WIN32)
#include <unistd.h>   /* _exit */
#endif

/* XBE header field offsets (per xboxdevwiki.net/Xbe) */
#define XBE_MAGIC_OFFSET        0x0000
#define XBE_BASE_ADDR_OFFSET    0x0104
#define XBE_HEADER_SIZE_OFFSET  0x0108
#define XBE_SECTION_COUNT_OFFSET 0x011C
#define XBE_SECTION_HEADERS_OFFSET 0x0120
#define XBE_TLS_ADDR_OFFSET     0x012C

/* XBE section header layout (56 bytes each) */
#define SECTHDR_FLAGS       0x00
#define SECTHDR_VA          0x04
#define SECTHDR_VSIZE       0x08
#define SECTHDR_RAW_OFFSET  0x0C
#define SECTHDR_RAW_SIZE    0x10
#define SECTHDR_NAME_ADDR   0x14
#define SECTHDR_SIZE        56

static void *g_memory_base = NULL;
static size_t g_memory_size = 0;
/* Guest memory is mapped. Not g_memory_base != NULL: in the identity layout
 * (RECOMP_IDENTITY_LAYOUT) guest address 0 is host address 0. */
static int g_memory_ready = 0;
/* The XBE header's first four bytes as loaded (xbox_XbeHeaderMagic). */
static uint32_t g_xbe_magic = 0;
static ptrdiff_t g_memory_offset = 0;  /* actual_base - XBOX_BASE_ADDRESS */

/* Actual mapped RAM for this run; see the header. Default retail 64 MB. */
size_t g_xbox_total_ram = XBOX_TOTAL_RAM;
size_t g_xbox_map_size = 0;   /* 0 = same as RAM */

/* The contiguous window follows physical RAM (see kernel.h). */
uint32_t g_xbox_contig_size = 64u * 1024u * 1024u;

void xbox_SetTotalRam(size_t bytes)
{
    g_xbox_total_ram = bytes;
    g_xbox_contig_size = bytes < 64u * 1024u * 1024u ? 64u * 1024u * 1024u
                       : bytes > XBOX_CONTIG_SIZE_MAX ? XBOX_CONTIG_SIZE_MAX
                       : (uint32_t)bytes;
}


void xbox_SetMapSize(size_t bytes)
{
    g_xbox_map_size = bytes;
}

/* File mapping handle for the Xbox memory region.
 * Using CreateFileMapping + MapViewOfFileEx allows mirror views to alias
 * the same physical pages as the base region, so writes to mirror addresses
 * (which wrap modulo 64 MB on real Xbox hardware) correctly modify the
 * underlying data. */
static HANDLE g_mapping_handle = NULL;

/* Mirror view pointers for cleanup */
/* Folded addresses (RECOMP_ADDR_MASK) map the mirrors up to the contiguous
 * window whatever the RAM size: 31 of them at 64 MB. */
#if defined(RECOMP_ADDR_MASK)
#define LAYOUT_MIRRORS_MAX 31
#else
#define LAYOUT_MIRRORS_MAX XBOX_NUM_MIRRORS
#endif
static void *g_mirror_views[LAYOUT_MIRRORS_MAX] = {0};
/* Bit m: guest m * g_memory_size is a mapped mirror (bit 0: RAM itself). */
static uint32_t g_mirrors_mapped;

/* The base view and its 28 mirrors occupy one contiguous span. Reserving that
 * span up front is what makes the mirrors placeable at all: each one sits at
 * base + N * 64 MB, and on a host that chose the base for us, those addresses
 * run through whatever the loader already owns. Placing them one at a time
 * means ~3 of 28 collide, and *which* three changes with ASLR. Claiming the
 * whole range first, then carving views out of ground we hold, removes the
 * question. */
static void *g_span_base = NULL;
static size_t g_span_size = 0;
/* POSIX, RECOMP_EXT_VMA only: the span holds the whole 4 GB guest window, and
 * every fixed-address window is carved out of it (layout_map_view,
 * layout_commit_at). See the span reservation in xbox_MemoryLayoutInit. */
static int g_span_whole_window = 0;

/* POSIX: hand back the part of our span reservation a fixed-address window is
 * about to take. Only when the span holds the whole window; the stock span
 * covers RAM and the mirrors alone, whose loop frees its own slices. Not
 * atomic: the slice is unmapped, then mapped again with MAP_FIXED_NOREPLACE,
 * and another thread's mmap could land in between. The window's map then fails
 * and says so, as it did before the span held it. */
static void span_release_for(void *addr, size_t size)
{
#if !defined(_WIN32)
    uintptr_t a = (uintptr_t)addr, lo = (uintptr_t)g_span_base;
    if (g_span_whole_window && a >= lo && a + size <= lo + g_span_size)
        VirtualFree(addr, size, MEM_RELEASE);
#else
    (void)addr; (void)size;
#endif
}
static void *g_tiled_view = NULL;
static size_t g_tiled_size;          /* bytes of it mapped; 0 when it is not */

/* The tiled aperture's mapped length from XBOX_TILED_BASE, for the kernel's
 * guest-buffer checks: a title reads files straight into texture memory
 * through it (Forza Motorsport loads its first screen's image to
 * 0xF0518000), and a check that knows only RAM and the contiguous window
 * failed that read as an access violation -- which the title reports as a
 * dirty disc. 0 when the aperture could not be mapped. */
size_t xbox_GetTiledApertureSize(void)
{
    return g_tiled_view ? g_tiled_size : 0;
}

/* Contiguous / physical memory window (see MemoryLayoutInit).
 * XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE come from kernel.h - the bridges need
 * the same numbers for MmClaimGpuInstanceMemory. */
static void *g_contig_memory = NULL;

/* NV2A GPU register aperture (see MemoryLayoutInit). Backed as plain RAM so
 * that D3D8 code linked into the title can poke it without faulting. */
#define XBOX_NV2A_BASE 0xFD000000u
#define XBOX_NV2A_SIZE (16u * 1024u * 1024u)
static void *g_nv2a_memory = NULL;

/* MCPX southbridge register span: APU 0xFE800000 through NIC 0xFEF00000. */
#define XBOX_MCPX_BASE 0xFE800000u
#define XBOX_MCPX_SIZE (8u * 1024u * 1024u)
static void *g_mcpx_memory = NULL;

/* Flash ROM. The console's 256 KB flash is mirrored through the top of the
 * address space, and the MCPX span above stops one page short of it -- so a
 * title that touches it faulted on an address that is perfectly ordinary on
 * hardware.
 *
 * The Xbox Dashboard does, from two directions at once: its XIP workers hash
 * 64 KB from 0xFF000000 (it verifies archives against digests), and its render
 * path writes to 0xFF000040. Both are hard faults today, and they kill the
 * process a few dozen lines after its first frame clears.
 *
 * Plain memory, like the other two apertures, and mapped for the same stated
 * reason: a read of zero is survivable, a fault is not. Zeros are not the
 * console's BIOS, so a digest taken over this will not match one taken over
 * real flash -- that is a separate question from whether the access should
 * fault, and this is the half that has an obviously right answer. */
#define XBOX_FLASH_BASE 0xFF000000u
#define XBOX_FLASH_SIZE (1u * 1024u * 1024u)
static void *g_flash_memory = NULL;
/* The contiguous window's backing section. It is a file mapping rather than
 * plain committed memory for one reason: the tiled aperture has to be a
 * second view of the very same bytes, and only a mapping can be mapped
 * twice. See the tiled aperture below for why that matters.
 */
static HANDLE g_contig_mapping = NULL;

/* Windows: one reservation for the whole guest address space.
 *
 * Every guest window lives at host g_memory_offset + guest VA: RAM at 0, its
 * mirrors, the contiguous window at 0x80000000, the tiled aperture at
 * 0xF0000000, and the NV2A, MCPX and flash apertures near the top. Reserving
 * only RAM and its mirrors, and letting the OS pick the base, leaves the rest
 * to luck. Under Wine the base landed at host 0x7FFF0000, so the contiguous
 * window fell on host 0xFFFF0000, which was taken (error 487). The kernel page
 * inside it went with it, and the title faulted reading guest 0x8000FFF0.
 *
 * So reserve 4 GB (or base + mirrors, if that is more) as one placeholder
 * (VirtualAlloc2 + MEM_RESERVE_PLACEHOLDER). Each window is then carved out of
 * it: split the placeholder (VirtualFree MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)
 * and replace that piece with a view (MapViewOfFile3) or with private memory
 * (VirtualAlloc2), both with MEM_REPLACE_PLACEHOLDER. Nothing else in the
 * process can be placed inside the window in between. One exception, opt-in:
 * under RECOMP_EXT_VMA the range above the mirrors is released outright for
 * guest_vmem, which reserves it with a plain VirtualAlloc. Another
 * thread could take it in that gap; guest_vmem then reports the reservation
 * failed and stays off, which is detectable, not corrupting.
 *
 * Both functions are resolved at run time from kernelbase.dll: they need
 * Windows 10 1803 or later, and Wine has them too. Without them, the fallback
 * looks for a free 4 GB hole and maps into it without holding it (see
 * win_reserve_guest_window).
 *
 * POSIX hosts do not use any of this. They keep the base + mirrors span in
 * xbox_MemoryLayoutInit, which works there because munmap can release part of
 * a mapping. */
#if defined(_WIN32)
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER  0x00004000
#endif
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER  0x00040000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#define WIN_GUEST_WINDOW 0x100000000ULL   /* the guest's 32-bit address space */

/* Our own prototypes, so this does not depend on how a given SDK gates the
 * declarations (_WIN32_WINNT, API families). The extended-parameter argument is
 * always NULL here. */
typedef PVOID (WINAPI *pfn_VirtualAlloc2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                          void *, ULONG);
typedef PVOID (WINAPI *pfn_MapViewOfFile3)(HANDLE, HANDLE, PVOID, ULONG64,
                                           SIZE_T, ULONG, ULONG, void *, ULONG);
static pfn_VirtualAlloc2  s_VirtualAlloc2;
static pfn_MapViewOfFile3 s_MapViewOfFile3;

/* Non-zero while the window is held as placeholders. */
static uintptr_t g_win_window_base;
static size_t    g_win_window_size;
static const char *g_win_reserve_method = "none (fixed base list, nothing held)";

static int win_in_window(uintptr_t addr, size_t size)
{
    return g_win_window_size && addr >= g_win_window_base
        && addr + size <= g_win_window_base + g_win_window_size;
}

/* Make [addr, addr + size) a placeholder of its own. This fails when the range
 * already is exactly one placeholder, which is fine. The replace call that
 * follows reports any real problem. */
static void win_split_placeholder(uintptr_t addr, size_t size)
{
    VirtualFree((LPVOID)addr, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
}

/* Release every region still inside the window: placeholders, and the
 * reservations they were turned into. Views and committed apertures must be
 * released before this is called. */
static void win_release_window(void)
{
    uintptr_t a = g_win_window_base;
    uintptr_t end = g_win_window_base + g_win_window_size;

    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)) || !mbi.RegionSize)
            break;
        if (mbi.State == MEM_RESERVE && (uintptr_t)mbi.AllocationBase == a)
            VirtualFree((LPVOID)a, 0, MEM_RELEASE);
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    g_win_window_base = 0;
    g_win_window_size = 0;
}

/* Turn the placeholders left over after init into ordinary reservations.
 *
 * Unmapped guest ranges still fault, as before. But code that later commits
 * memory at a fixed guest address with plain VirtualAlloc(MEM_COMMIT) works
 * again; the NV2A VRAM fault hook does this. A placeholder accepts only
 * MEM_REPLACE_PLACEHOLDER calls. Best effort: a failure leaves a placeholder,
 * which is still ours and still faults. */
static void win_settle_placeholders(void)
{
    uintptr_t a = g_win_window_base;
    uintptr_t end = g_win_window_base + g_win_window_size;

    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)) || !mbi.RegionSize)
            break;
        if (mbi.State == MEM_RESERVE && (uintptr_t)mbi.AllocationBase == a)
            s_VirtualAlloc2(GetCurrentProcess(), (PVOID)a, mbi.RegionSize,
                            MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                            PAGE_NOACCESS, NULL, 0);
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
}
#endif /* _WIN32 */

/* RECOMP_EXT_VMA (guest_vmem): the guest range from the top of the
 * RAM mirrors to GUEST_VMEM_TOP, or 0 when the switch is off or the mirrors
 * already reach past it. Only when this is non-zero does the layout below
 * differ from the stock one. */
static uint64_t ext_vma_span(uint64_t mirror_top)
{
#if defined(RECOMP_ADDR_MASK)
    /* Folded addresses: guest_vmem holds no host range of its own. */
    (void)mirror_top;
    return 0;
#endif
    if (!getenv("RECOMP_EXT_VMA") || mirror_top >= GUEST_VMEM_TOP)
        return 0;
    return GUEST_VMEM_TOP - mirror_top;
}

/* How many wrap mirrors to map for `ram_size` bytes of RAM.
 *
 * XBOX_NUM_MIRRORS is the count at 64 MB, where the mirrors end at guest
 * 0x74000000 and RECOMP_EXT_VMA tracks the range above them. At the same count
 * a larger RAM (128 MB, the devkit size) pushes the top of the mirrors past
 * user space, so the tracker has no room, and with it goes the rule that a
 * small reservation gets a 64 KB granule of its own. A title whose small-block
 * allocator keeps a flag per granule (Forza Motorsport) then frees a heap block
 * as a pool page and corrupts its heap.
 *
 * So with RECOMP_EXT_VMA the mirrors stop at or below where they stop at 64 MB,
 * whatever the RAM size. Without it nothing changes. */
static int layout_num_mirrors(size_t ram_size)
{
    uint64_t top = (uint64_t)XBOX_TOTAL_RAM * (1u + XBOX_NUM_MIRRORS);
    uint64_t n;

#if defined(RECOMP_IDENTITY_LAYOUT)
    /* RAM is image memory, which cannot be mapped a second time; above it
     * lies the guest pool, not a mirror. */
    (void)ram_size; (void)top; (void)n;
    return 0;
#endif

#if defined(RECOMP_ADDR_MASK)
    /* Folded addresses: every mirror below the contiguous window, so that a
     * guest_vmem page placed in one is the same bytes folded or not. */
    n = ram_size ? XBOX_CONTIG_BASE / ram_size : 0;
    (void)top;
    return n > 1 ? (int)(n - 1 < LAYOUT_MIRRORS_MAX ? n - 1 : LAYOUT_MIRRORS_MAX) : 0;
#endif
    if (!getenv("RECOMP_EXT_VMA") || ram_size <= XBOX_TOTAL_RAM)
        return XBOX_NUM_MIRRORS;
    n = top / ram_size;
    return n > 1 ? (int)(n - 1) : 0;
}

/* Map a view of `mapping` at a fixed host address. On Windows, inside the
 * reserved window, the view replaces the placeholder there. Elsewhere this is
 * the MapViewOfFileEx call it always was. */
static void *layout_map_view(HANDLE mapping, size_t size, void *addr)
{
#if defined(_WIN32)
    if (win_in_window((uintptr_t)addr, size)) {
        win_split_placeholder((uintptr_t)addr, size);
        return s_MapViewOfFile3(mapping, GetCurrentProcess(), addr, 0, size,
                                MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                NULL, 0);
    }
#endif
    span_release_for(addr, size);
    return MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, 0, 0, size, addr);
}

/* 1 when guest VA .. VA+size maps to a host address below the top of the host space
 * (always on a 64-bit host; on a 32-bit host the top Xbox windows wrap). */
static int layout_va_fits(uint32_t va, size_t size)
{
#if defined(RECOMP_IDENTITY_LAYOUT)
    /* Only the contiguous window sits at its own address. The tiled
     * aperture and the device apertures are placed as on every 32-bit host
     * (folded, or anywhere), also where a 4 GB WOW64 user space would have
     * room for them: the PC then runs what Windows XP, with 3 GB, runs. */
    return (uint64_t)va + size <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE_MAX;
#elif UINTPTR_MAX == 0xFFFFFFFFu
    return (uint64_t)va + (uint64_t)size + (uint64_t)(uintptr_t)g_memory_offset <= (uint64_t)UINTPTR_MAX + 1;
#else
    (void)va; (void)size;
    return 1;
#endif
}

/* Commit zeroed read-write memory at a fixed host address. Same split as
 * layout_map_view. Replace the placeholder with a reservation, then commit it.
 * Two steps, because MEM_COMMIT together with MEM_REPLACE_PLACEHOLDER is not
 * documented to work. */
static void *layout_commit_at(void *addr, size_t size)
{
#if defined(_WIN32)
    if (win_in_window((uintptr_t)addr, size)) {
        win_split_placeholder((uintptr_t)addr, size);
        if (!s_VirtualAlloc2(GetCurrentProcess(), addr, size,
                             MEM_RESERVE | MEM_REPLACE_PLACEHOLDER,
                             PAGE_NOACCESS, NULL, 0))
            return NULL;
        return VirtualAlloc(addr, size, MEM_COMMIT, PAGE_READWRITE);
    }
#endif
    span_release_for(addr, size);
    return VirtualAlloc(addr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

#if defined(_WIN32) && !defined(_WIN64) && defined(RECOMP_ADDR_MASK)
/* Is [addr, addr + size) one free region of the address space? */
static int x86_range_free(uintptr_t addr, size_t size)
{
    MEMORY_BASIC_INFORMATION mbi;

    if (addr + size < addr)
        return 0;
    if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof mbi))
        return 0;
    return mbi.State == MEM_FREE
        && (uintptr_t)mbi.BaseAddress + mbi.RegionSize >= addr + size;
}

/* 32-bit host, folded addresses: map RAM at the lowest 64 KB-aligned base
 * where base + [0, 256 MB) (RAM and its folded mirrors) and base +
 * XBOX_CONTIG_BASE + [0, XBOX_CONTIG_SIZE_MAX) are both free. The folded
 * mirrors are mapped here, together with RAM: the device windows, heaps and
 * thread stacks allocated before the other mirrors go to the lowest free
 * addresses, which are the ones right above RAM, and a folded guest access
 * would then land in them. The contiguous window is not held (no placeholders
 * before Windows 10); it lies high enough to stay free this early in the
 * process. NULL if no base fits, as in a 2 GB user space; the caller then
 * falls back to the fixed list. */
static void *map_base_in_free_hole_x86(HANDLE mapping, size_t ram_size)
{
    const size_t fold = (size_t)0x10000000u;      /* 256 MB: the folded RAM range */
#if defined(RECOMP_FIXED_BASE)
    const uintptr_t first = RECOMP_FIXED_BASE;    /* compiled into the lifted code */
#else
    const uintptr_t first = 0x00010000u;
#endif
    SYSTEM_INFO si;
    uintptr_t a, top;
    void *v;

    GetSystemInfo(&si);
    top = (uintptr_t)si.lpMaximumApplicationAddress;
    for (a = first; a + XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE_MAX <= top
                          && a + XBOX_CONTIG_BASE > a; a += 0x00010000u) {
        MEMORY_BASIC_INFORMATION mbi;

        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof mbi))
            break;
        if (mbi.State != MEM_FREE || (uintptr_t)mbi.BaseAddress + mbi.RegionSize < a + fold) {
            /* Skip to the next region (aligned up to 64 KB). */
            uintptr_t next = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
            next = (next + 0xFFFFu) & ~(uintptr_t)0xFFFFu;
            if (next <= a)
                break;
            a = next - 0x00010000u;
            continue;
        }
        if (!x86_range_free(a + XBOX_CONTIG_BASE, XBOX_CONTIG_SIZE_MAX))
            continue;
        v = MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, 0, 0, ram_size, (LPVOID)a);
        if (v) {
            int m, n = (int)(fold / ram_size) - 1;

            for (m = 0; m < n; m++) {
                g_mirror_views[m] = MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, 0, 0, ram_size,
                                                    (LPVOID)(a + (uintptr_t)(m + 1) * ram_size));
                if (!g_mirror_views[m])
                    break;
            }
            if (m < n) {        /* taken since the check: try the next hole */
                while (m-- > 0) {
                    UnmapViewOfFile(g_mirror_views[m]);
                    g_mirror_views[m] = NULL;
                }
                UnmapViewOfFile(v);
                continue;
            }
            g_win_reserve_method = "x86 free-hole search (RAM + folded mirrors + contiguous window)";
            return v;
        }
    }
    return NULL;
}
#endif

#if defined(_WIN32)
/* Reserve the guest window and map RAM at its base. Returns the RAM view, or
 * NULL. On NULL the caller falls back to the fixed try_bases list.
 *
 * 1. Placeholders (see above): the whole window is ours before anything is
 *    mapped into it.
 * 2. No placeholder API, or it failed: reserve a window to find a free hole,
 *    release it, and map RAM at its base. The later windows are mapped at
 *    fixed addresses without a reservation. That is racy, but at init nothing
 *    else is likely to allocate 4 GB of address space in between. */
static void *win_reserve_guest_window(HANDLE mapping, size_t ram_size)
{
    size_t span = ram_size * (size_t)(1 + layout_num_mirrors(ram_size));
    size_t window = span > WIN_GUEST_WINDOW ? span : (size_t)WIN_GUEST_WINDOW;
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    void *ram;

    window = (window + 0xFFFF) & ~(size_t)0xFFFF;
    if (kb) {
        s_VirtualAlloc2 = (pfn_VirtualAlloc2)(void (*)(void))
            GetProcAddress(kb, "VirtualAlloc2");
        s_MapViewOfFile3 = (pfn_MapViewOfFile3)(void (*)(void))
            GetProcAddress(kb, "MapViewOfFile3");
    }

    if (s_VirtualAlloc2 && s_MapViewOfFile3) {
        void *base = s_VirtualAlloc2(GetCurrentProcess(), NULL, window,
                                     MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                     PAGE_NOACCESS, NULL, 0);
        if (base) {
            g_win_window_base = (uintptr_t)base;
            g_win_window_size = window;
            ram = layout_map_view(mapping, ram_size, base);
            if (ram == base) {
                g_win_reserve_method = "placeholder (VirtualAlloc2 + MapViewOfFile3)";
                return ram;
            }
            fprintf(stderr, "xbox_MemoryLayoutInit: placeholder reservation at %p"
                    " could not take the RAM view (error %lu); falling back\n",
                    base, GetLastError());
            if (ram)
                UnmapViewOfFile(ram);
            win_release_window();
        } else {
            fprintf(stderr, "xbox_MemoryLayoutInit: VirtualAlloc2 placeholder"
                    " reservation of %zu MB failed (error %lu); falling back\n",
                    window >> 20, GetLastError());
        }
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: VirtualAlloc2/MapViewOfFile3 not"
                " found in kernelbase.dll; falling back to an unreserved"
                " 4 GB window\n");
    }

    {
        void *probe = VirtualAlloc(NULL, window, MEM_RESERVE, PAGE_NOACCESS);
        if (probe) {
            VirtualFree(probe, 0, MEM_RELEASE);
            ram = MapViewOfFileEx(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                  ram_size, probe);
            if (ram) {
                g_win_reserve_method = "probed free window (not held; racy)";
                return ram;
            }
        }
    }
    return NULL;
}
#endif /* _WIN32 */
/* How much of the tiled aperture can exist.
 *
 * Two ceilings, both below the mapped RAM size once that is large:
 *
 *   - it starts at 0xF0000000 in a 32-bit guest address space, so it can
 *     never reach past 0x100000000; and
 *   - the NV2A register aperture sits at 0xFD000000, which is where the
 *     window really ends on hardware.
 *
 * Asking for the full RAM size overlapped both and MapViewOfFileEx failed
 * with ERROR_INVALID_ADDRESS -- a warning at startup and then a fault on the
 * title's first surface write, with nothing connecting the two. */
/* How much guest address space is mapped.
 *
 * For anything that dereferences an address it read out of guest memory --
 * a descriptor pointer a device model follows, say. Those are attacker-ish
 * input in the only sense that matters here: the title can leave one
 * uninitialised, and 0xCCCCCCCC dereferenced is a crash in the runtime
 * rather than a fault the title would have taken. */
size_t xbox_GetMappedSize(void)
{
    return g_memory_size;
}

static size_t xbox_TiledApertureSize(void)
{
    uint64_t end = XBOX_NV2A_BASE < 0x100000000ULL
                 ? XBOX_NV2A_BASE : 0x100000000ULL;
    size_t max = (size_t)(end - XBOX_TILED_BASE);
    return g_memory_size < max ? g_memory_size : max;
}

static HANDLE g_nv2a_ack_thread = NULL;
static volatile LONG g_nv2a_ack_stop = 0;
/* A flip held for its vblank (the ack thread sets it), and the kickoff
 * flush thread (nv2a_kick_ack_thread). */
static volatile LONG g_nv2a_flip_held;
static HANDLE g_nv2a_kick_thread;
/* The PFB page while it is trapped (pfb_trap_arm), NULL otherwise. */
static void *volatile s_pfb_page;

/*
 * NV2A busy-bit acknowledgement.
 *
 * D3D8 talks to the GPU through set-a-bit / wait-for-hardware-to-clear-it
 * handshakes. Against plain RAM the bit is set and nothing ever clears it, so
 * the title spins forever. Halo hangs in the push-buffer kick at 0x001EF930:
 *
 *     mov  [eax+0x100410], edx     ; set 0x10000
 *   L: test [eax+0x100410], 0x10000
 *     jne  L                       ; wait for the GPU
 *
 * Clearing those bits from a thread is not a hack around the handshake, it is
 * the handshake: on hardware the GPU clears them asynchronously, which is
 * exactly what this does. Work that would have been submitted is being done by
 * the D3D11 layer instead, so acknowledging immediately is honest.
 *
 * Only registers listed here are touched. Blanket-zeroing the aperture would
 * also wipe registers holding real state.
 *
 * ponytail: table-driven, extend as more handshakes turn up. A spin on a bit
 * that is not listed still hangs -- run the title and the watchdog sample will
 * name the register.
 */
static const struct { uint32_t offset; uint32_t busy_mask; } NV2A_ACK[] = {
    { 0x100410, 0x00010000u },  /* PFB flush kick, Halo 0x001EF930 */

    /* Interrupt status registers. These are write-1-to-clear on hardware, so
     * an ISR "clearing" one writes the pending bit back -- against plain RAM
     * that sets it instead, the interrupt stays pending forever, and the
     * service routine re-enters until the stack is gone. Halo dies exactly
     * that way: CMiniport::ServiceGrInterrupt writes 0x1000 to PGRAPH_INTR to
     * acknowledge, reads it back still pending, and recurses into a native
     * stack overflow.
     *
     * Holding them at zero is correct rather than convenient: nothing here
     * ever raises a GPU interrupt, so "none pending" is the truth. */
    { 0x000100, 0xFFFFFFFFu },  /* PMC_INTR_0    */
    { 0x001100, 0xFFFFFFFFu },  /* PBUS_INTR_0   */
    { 0x002100, 0xFFFFFFFFu },  /* PFIFO_INTR_0  */
    { 0x400100, 0xFFFFFFFFu },  /* PGRAPH_INTR   */
    { 0x600100, 0xFFFFFFFFu },  /* PCRTC_INTR_0  */
};

/*
 * Bits that must always read as SET. The mirror image of the table above:
 * where an interrupt-pending bit is false because nothing raises interrupts,
 * a queue-empty bit is true because nothing is queued.
 *
 * Halo's CMiniport::TilingUpdateIdle spins until the PFIFO caches report
 * empty (0x001F5CD1). Zeroed RAM says "not empty" forever, so tile setup
 * during CDevice::InitializeFrameBuffers never completes.
 *
 * Note 0x003220 is deliberately absent -- that one exits on the bit being
 * CLEAR, which zeroed memory already gives.
 */
static const struct { uint32_t offset; uint32_t idle_mask; } NV2A_IDLE[] = {
    { 0x002400, 0x00000010u },  /* PFIFO_RUNOUT_STATUS  LOW_MARK (empty) */
    { 0x003214, 0x00000010u },  /* PFIFO_CACHE1_STATUS  LOW_MARK (empty) */
};

/*
 * PFIFO channel DMA pointers. Software writes DMA_PUT and spins until the GPU
 * advances DMA_GET to match -- "you have consumed everything I submitted".
 * Halo's wait is at 0x001F3948:
 *
 *   L: call BusyLoop
 *      ecx = [[dev+0x2304] + 0x44]   ; DMA_GET
 *      edx = [dev]                   ; DMA_PUT
 *      test (edx ^ ecx), 0xfffffff
 *      jne L
 *
 * [dev+0x2304] is 0xFD800000, so the channel's USER area sits at aperture
 * offset 0x800000 and the two pointers are at +0x40 / +0x44. Copying PUT to
 * GET is the acknowledgement; the commands are not executed from the push
 * buffer here -- the D3D11 layer draws -- so reporting them consumed is the
 * truthful answer.
 *
 * This was written once, removed, and restored. It was removed because
 * [dev+0x2304] read as 0x0080F7FF, i.e. no register to acknowledge -- but that
 * garbage was a downstream symptom of ordinal 47 having no stdcall arg size,
 * which walked esp 8 bytes off and made D3D initialise the DMA channel with
 * `this` = 1. With that fixed the pointer is correct and so is this.
 */
#define NV2A_USER_DMA_PUT 0x800040u
#define NV2A_USER_DMA_GET 0x800044u

/*
 * The same channel's pointers on the PFIFO side of the aperture.
 *
 * The USER area above is the window software writes through; PFIFO holds the
 * engine's own copy, and D3D reads it back on the path where the USER pointer
 * is not usable. The title's channel context switch saves and restores all
 * four of these as one block (DDS9 0x002FE2xx), which is what identifies them:
 *
 *   0x3240 CACHE1_DMA_PUT          0x3248 CACHE1_REF
 *   0x3244 CACHE1_DMA_GET          0x324C CACHE1_DMA_SUBROUTINE
 *
 * DMA_SUBROUTINE matters because it is not a flag: bits 31:1 are the offset
 * the engine returns to when a pushbuffer subroutine ends, and bit 0 says
 * whether one is running. DDS9's free-space calculation (sub_002F6CC0) reads
 * the USER GET first and falls back to this register's return offset when
 * that lands outside the ring -- i.e. "the GPU is off in a subroutine, so ask
 * where it will come back to". Zeroed RAM answers 0 to both, which is below
 * the ring base, and the free-space subtraction then goes negative and is
 * clamped to zero. The reserve wants 0x2000 bytes, gets 0, and spins.
 *
 * Not acknowledged here, only reported. DDS9 reads the USER pair and never
 * reaches the fallback, so every value in this block is zero for the one
 * title that was traced -- mirroring PUT to GET would be a guess dressed as
 * a handshake. The watchdog prints them so the next title to spin here is
 * diagnosed from data instead.
 */
#define NV2A_PFIFO_DMA_PUT        0x003240u
#define NV2A_PFIFO_DMA_GET        0x003244u
#define NV2A_PFIFO_REF            0x003248u
#define NV2A_PFIFO_DMA_SUBROUTINE 0x00324Cu

/*
 * Free-running counters in the MCPX aperture.
 *
 * Some hardware registers are clocks, not flags: software reads them and waits
 * until the value passes a target. Against zeroed RAM the value never moves and
 * the wait is forever. DirectSound's CMcpxCore::SetupVoiceProcessor spins on
 * the APU sample counter at 0xFE820010 exactly this way, which is where Halo
 * stopped once input initialisation started working.
 *
 * Ticking it is the honest model: on hardware this counter advances on its own
 * whether or not anything is listening.
 *
 * ponytail: the rate is "as fast as this thread loops", not 48 kHz. Nothing
 * paces audio off it yet. Derive it from a real clock if timing starts to
 * matter.
 */
/*
 * AC'97 bus-master reset, modelled by trapping the write rather than by
 * clearing the bit afterwards.
 *
 * Each of the three DMA channels -- PCM In, PCM Out, Mic In -- has a one-byte
 * control register at NABM + 0x0B, and bit 1 is RR, "Reset Registers".
 * Software sets it and waits for the controller to clear it. DDS9 does that
 * inside DirectSoundCreate, and the wait is worth quoting because it is not a
 * poll:
 *
 *     mov  cl, [eax+0xFEC0010B]
 *     and  cl, 2
 *   L: test cl, cl
 *     jne  L
 *
 * MSVC hoisted the load out of the loop -- the pointer was not volatile -- so
 * the title reads the register exactly ONCE, a few instructions after writing
 * it, and spins forever on whatever that single read returned. On hardware
 * the reset has long completed by then.
 *
 * That rules out the NV2A_ACK approach. A thread that clears the bit
 * afterwards is racing a window a few instructions wide and gets only one
 * attempt; measured, it loses, and the title sits on a stale cl = 2 while the
 * register itself reads 0. The bit has to be clear at the moment of the read,
 * which means the write must never deposit it.
 *
 * So the page is PAGE_READONLY: reads run at full speed and see plain memory,
 * writes fault. The fault handler makes the page writable, single-steps the
 * faulting instruction, then masks RR out of the three control bytes and
 * re-protects. No instruction decoding, which matters because the write forms
 * a compiler emits here are not worth enumerating -- and being wrong about
 * one would corrupt a register rather than fail visibly.
 *
 * Only RR. Bit 0 is RPBM, run/pause bus master, which software owns.
 */
#define AC97_NABM_OFFSET  0x400000u   /* 0xFEC00000 within the MCPX aperture */
#define AC97_TRAP_BYTES   0x1000u
#define AC97_RR           0x02u

static void *g_ac97_page = NULL;      /* host address of the trapped page */
static void *g_ac97_veh  = NULL;
/* 1: no trap; xbox_MmioWrite clears RR after a write to the page. */
static int g_ac97_by_call = 0;
static RECOMP_TLS int s_ac97_stepping = 0;

static void ac97_clear_reset_bits(void)
{
    /* Every bus-master channel, not the three a PC AC'97 has.
     *
     * The generic controller has PCM In, PCM Out and Mic In at NABM +0x00,
     * +0x10 and +0x20; the MCPX has more, and DDS9 walks a table of channel
     * offsets rather than naming them. It reset the channel at +0x00 first
     * and then one at +0x60 -- which a three-entry list did not cover, so it
     * spun on the second exactly as it had on the first. Sweeping the whole
     * NABM block is both simpler and right: +0x0B is the control byte of
     * whatever channel lives there, and RR is the same bit in all of them. */
    uint32_t off;

    for (off = 0x10B; off < 0x180; off += 0x10) {
        volatile uint8_t *r = (volatile uint8_t *)((char *)g_ac97_page + off);
        if (*r & AC97_RR)
            *r = (uint8_t)(*r & ~AC97_RR);
    }
}

static LONG CALLBACK ac97_write_veh(PEXCEPTION_POINTERS ep)
{
#if defined(_WIN32)
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_ac97_page)
        return EXCEPTION_CONTINUE_SEARCH;

    /* Second half: the faulting write has now executed. Apply what the
     * controller would have done and close the page again. Thread-local,
     * because another thread must not mistake its own single-step for this
     * one -- and re-protecting from the wrong thread would strand this one
     * mid-step. */
    if (code == EXCEPTION_SINGLE_STEP && s_ac97_stepping) {
        s_ac97_stepping = 0;
        ac97_clear_reset_bits();
        VirtualProtect(g_ac97_page, AC97_TRAP_BYTES, PAGE_READONLY, &old);
        ep->ContextRecord->EFlags &= ~0x100u;   /* clear TF */
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if (fault >= (uintptr_t)g_ac97_page
                && fault < (uintptr_t)g_ac97_page + AC97_TRAP_BYTES) {
            if (!VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                                PAGE_READWRITE, &old))
                return EXCEPTION_CONTINUE_SEARCH;
            s_ac97_stepping = 1;
            ep->ContextRecord->EFlags |= 0x100u;   /* TF: step the write */
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
#else
    /* The non-Windows VEH shim never fires and EXCEPTION_POINTERS is
     * opaque there, so there is nothing to decode. */
    (void)ep;
    (void)s_ac97_stepping;
    (void)ac97_clear_reset_bits;
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

#if !defined(_WIN32) && (defined(__aarch64__) \
        || (defined(__x86_64__) && defined(__linux__)))
#if defined(__aarch64__)
#include "../platform/mmio_decode_a64.h"
#else
#include "../platform/mmio_decode_x86_64.h"
#endif
#include <sys/mman.h>
static size_t g_ac97_hsize;    /* host page: 16 KB on arm64 Darwin */

static uint64_t ac97_posix_rd(void *dev, uint32_t off, int size)
{
    uint64_t v = 0;
    memcpy(&v, (char *)dev + off, size > 8 ? 8 : size);
    return v;
}

static void ac97_posix_wr(void *dev, uint32_t off, uint64_t v, int size)
{
    memcpy((char *)dev + off, &v, size > 8 ? 8 : size);
}

/* POSIX arm64 half of the AC'97 write trap: the page is PROT_READ, so a
 * write arrives as SIGBUS/SIGSEGV; the title's fault handler reaches this
 * through xbox_PosixMmioFault before reporting. The store is emulated onto
 * the page (open for the moment), the controller's reaction applied, and the
 * page closed again. Returns 1 when the fault was this trap and the access
 * was serviced. */
static volatile int g_ac97_posix_lock;

int xbox_Ac97PosixFault(void *ucv, uintptr_t fault)
{
    int ok;

    if (!g_ac97_page || fault < (uintptr_t)g_ac97_page
            || fault >= (uintptr_t)g_ac97_page + g_ac97_hsize)
        return 0;
    /* One trap at a time. The page is open process-wide while the store is
     * emulated, so a second thread trapping in that window would have its
     * page closed under it by the first thread's mprotect and fault inside
     * the emulation. Spin: the window is a few hundred instructions, and a
     * plain store from another thread while the page is open is still
     * caught by the sweep below if it lands before it; one landing between
     * the sweep and the close keeps its RR bit until the next trap. That
     * residual needs two threads resetting channels at once, which
     * DirectSound's single-threaded init never does. */
    while (__atomic_exchange_n(&g_ac97_posix_lock, 1, __ATOMIC_ACQUIRE))
        ;
    /* Not opened: the emulated store would fault again on this thread,
     * which holds the lock it would then spin on. Let it be reported. */
    if (mprotect(g_ac97_page, g_ac97_hsize, PROT_READ | PROT_WRITE) != 0) {
        __atomic_store_n(&g_ac97_posix_lock, 0, __ATOMIC_RELEASE);
        return 0;
    }
#if defined(__aarch64__)
    ok = mmio_emulate_a64((ucontext_t *)ucv,
                          (uint32_t)(fault - (uintptr_t)g_ac97_page),
                          g_ac97_page, ac97_posix_rd, ac97_posix_wr);
#else
    ok = mmio_emulate_x86_64((ucontext_t *)ucv,
                             (uint32_t)(fault - (uintptr_t)g_ac97_page),
                             g_ac97_page, ac97_posix_rd, ac97_posix_wr);
#endif
    if (ok)
        ac97_clear_reset_bits();
    mprotect(g_ac97_page, g_ac97_hsize, PROT_READ);
    __atomic_store_n(&g_ac97_posix_lock, 0, __ATOMIC_RELEASE);
    return ok;
}
#endif

/* Arm the trap. Called once the MCPX aperture exists, and only alongside the
 * rest of RECOMP_AC97_READY: a title that never gets as far as resetting a
 * channel has nothing to gain from it, and the page fault costs something. */
static void ac97_arm_write_trap(void)
{
    DWORD old;

    if (!g_mcpx_memory || g_ac97_page)
        return;
#if !defined(_WIN32) && !defined(__aarch64__) \
        && !(defined(__x86_64__) && defined(__linux__))
    /* No POSIX decoder for this host's stores: a trapped write would be a
     * fault nothing services. Leave the page writable. */
    (void)old;
    fprintf(stderr, "  AC97: bus-master write trap not available on this"
                    " host; a channel reset will spin\n");
    return;
#endif
    g_ac97_page = (char *)g_mcpx_memory + AC97_NABM_OFFSET;
#if defined(_WIN32) && !defined(_WIN64) && defined(RECOMP_ADDR_MASK)
    /* On a 32-bit host the MCPX aperture is not at base + VA: lifted code
     * reaches it only through xbox_MmioWrite (directly, or from the fold
     * handler), so the write is seen without a fault and RR is cleared
     * there. The trap cost two exceptions per write: with the title's audio
     * DMA updates, thousands a second, a large part of a single-core CPU on
     * Windows XP. */
    if (g_mcpx_memory != (void *)((uintptr_t)g_memory_offset + XBOX_MCPX_BASE)) {
        (void)old;
        g_ac97_by_call = 1;
        fprintf(stderr, "  AC97: bus-master writes seen in xbox_MmioWrite"
                        " (channel reset completes on write)\n");
        return;
    }
#endif
#if !defined(_WIN32) && defined(__aarch64__)
    (void)old;
    g_ac97_hsize = (size_t)sysconf(_SC_PAGESIZE);
    if (g_ac97_hsize < AC97_TRAP_BYTES)
        g_ac97_hsize = AC97_TRAP_BYTES;
    if (mprotect(g_ac97_page, g_ac97_hsize, PROT_READ) != 0) {
        g_ac97_page = NULL;
        fprintf(stderr, "  AC97: could not arm the bus-master write trap;"
                        " a channel reset will spin\n");
        return;
    }
    fprintf(stderr, "  AC97: bus-master writes trapped at 0x%08X"
                    " (POSIX; channel reset completes on write)\n",
            XBOX_MCPX_BASE + AC97_NABM_OFFSET);
    return;
#endif
    /* First, so it runs before the game target's own crash reporter, which
     * would otherwise print the write as an access violation. */
    g_ac97_veh = AddVectoredExceptionHandler(1, ac97_write_veh);
    if (!g_ac97_veh
            || !VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                               PAGE_READONLY, &old)) {
        if (g_ac97_veh) {
            RemoveVectoredExceptionHandler(g_ac97_veh);
            g_ac97_veh = NULL;
        }
        g_ac97_page = NULL;
        fprintf(stderr, "  AC97: could not arm the bus-master write trap;"
                        " a channel reset will spin\n");
        return;
    }
    fprintf(stderr, "  AC97: bus-master writes trapped at 0x%08X"
                    " (channel reset completes on write)\n",
            XBOX_MCPX_BASE + AC97_NABM_OFFSET);
}

/*
 * Trapped-MMIO dispatch: one call for a title's fault handler.
 *
 * Three models answer hardware registers by faulting on them -- the APU, the
 * AC'97 bus-master page and the USB OHCI controllers -- and each has its own
 * handler. A title's fault handler had to call them one by one, and one whose
 * handler missed a model died at that device's first register access. These
 * route the fault to whichever model owns the address and return 1 when it
 * was serviced, so the caller resumes the thread instead of reporting a
 * crash. They only re-route: each model's own handler does the work.
 */
#include "apu/apu.h"
#include "apu/apu_wav.h"
#include "usb/ohci.h"

#define MMIO_APU_BASE 0xFE800000u   /* what MemoryLayoutInit unmaps for the APU */
#define MMIO_APU_END  0xFE880000u
/* Of that, what is trapped once the APU is routed (g_apu_mmio_trapped): the
 * registers and the VP. The GP and EP windows above are the DSPs' memories,
 * plain RAM the DSP models read directly. */
#define MMIO_APU_TRAP_BYTES 0x00030000u

extern MCPXAPUState *g_apu_state;   /* apu_mmio_hook.c; NULL until audio is up */

/* The guest VA a host fault address names (xbox_HostGuestVa). */
static int mmio_fault_va(uintptr_t fault, uint32_t *va)
{
    return xbox_HostGuestVa(fault, va);
}

#if defined(_WIN32)
extern bool apu_hook_handle_mmio(PCONTEXT ctx, uintptr_t fault_addr,
                                 uint32_t fault_xbox_va, int is_write);

/* Win32: call from the title's VEH for an access violation; on 1, return
 * EXCEPTION_CONTINUE_EXECUTION. APU, then OHCI. The AC'97 page needs no call
 * here: its trap is a VEH of its own, installed first, because it single-steps
 * the write and so has to see the EXCEPTION_SINGLE_STEP that follows. */
int xbox_VehMmioFault(void *exception_pointers)
{
    PEXCEPTION_POINTERS ep = (PEXCEPTION_POINTERS)exception_pointers;
    uintptr_t fault;
    uint32_t va;

    if (!ep || ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return 0;
    fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    if (!mmio_fault_va(fault, &va))
        return 0;
    if (va >= MMIO_APU_BASE && va < MMIO_APU_END)
        return g_apu_state
            && apu_hook_handle_mmio(ep->ContextRecord, fault, va,
                   ep->ExceptionRecord->ExceptionInformation[0] ? 1 : 0);
    if (xbox_OhciOwnsAddress(va))
        return xbox_OhciHandleMmio(ep->ContextRecord, va);
    /* PGRAPH's register page, trapped only while a software method is
     * pending (nv2a_swmethod.c). */
    if (xbox_Nv2aSwMethodFault(ep->ContextRecord, va))
        return 1;
    return 0;
}
#else
#if defined(__aarch64__) || (defined(__x86_64__) && defined(__linux__))
extern bool apu_hook_handle_mmio_posix(void *ucv, uintptr_t fault_addr,
                                       uint32_t fault_xbox_va, int is_write);
#endif

/* POSIX: call from the title's SIGBUS/SIGSEGV handler (SA_SIGINFO) with its
 * ucontext_t * and si_addr; on 1, return from the handler and the thread
 * resumes after the emulated instruction. APU, then AC'97, then OHCI. Linux
 * arm64 and Linux x86-64 have decoders; elsewhere nothing is trapped and this
 * returns 0. */
int xbox_PosixMmioFault(void *ucv, uintptr_t fault)
{
#if defined(__aarch64__) || (defined(__x86_64__) && defined(__linux__))
    uint32_t va;

    if (!mmio_fault_va(fault, &va))
        return 0;
    /* The APU decodes the direction from the opcode; is_write is advisory. */
    if (va >= MMIO_APU_BASE && va < MMIO_APU_END)
        return g_apu_state
            && apu_hook_handle_mmio_posix(ucv, fault, va, 0);
    if (xbox_Ac97PosixFault(ucv, fault))
        return 1;
    if (xbox_OhciOwnsAddress(va))
        return xbox_OhciHandleMmio(ucv, va);
#else
    (void)ucv; (void)fault;
#endif
    return 0;
}
#endif

/* Device-aware accesses from lifted code (recomp_types.h MEMIO*, for the
 * functions the recompiler was told drive hardware: --mmio-functions). The
 * models a trapped access would reach -- the APU, the OHCI controllers -- are
 * served by a call, with the accessors their fault handlers use; anything
 * else is the plain access, which faults on a trapped page exactly as the
 * lifted MEMn would. A trap costs a kernel round trip and an exception
 * dispatch, over a microsecond; a title's audio library writing the APU's
 * command FIFO made tens of thousands a second. */
extern int apu_mmio_direct(uint32_t xbox_va, int size, int is_write, uint64_t *val);
static int g_apu_mmio_trapped;          /* defined with the APU's unmapping below */
#if defined(_WIN32)
static volatile LONG64 s_mmio_direct;   /* the [FAULTS] line: accesses served by a call */
#endif

/* Only what a fault would have reached: an untrapped APU (RECOMP_AC97_READY
 * unset) and the DSP memory windows are plain RAM, and the model drops
 * writes there -- routing them to it lost the GP's program and data. */
static int mmio_direct(uint32_t va, int size, int is_write, uint64_t *val)
{
    /* RECOMP_MMIO_DIRECT=0 (A/B, diagnosis): every access takes the plain
     * path and faults as it did before, to compare the CPU cost. */
    static int on = -1;
    int ok = 0;
    if (on < 0) {
        const char *e = getenv("RECOMP_MMIO_DIRECT");
        on = !(e && e[0] == '0');
    }
    if (!on)
        return 0;
    if (va >= MMIO_APU_BASE && va - MMIO_APU_BASE < MMIO_APU_TRAP_BYTES) {
        if (g_apu_mmio_trapped)
            ok = apu_mmio_direct(va, size, is_write, val);
    }
    else if (xbox_OhciOwnsAddress(va))
        ok = xbox_OhciDirectAccess(va, size, is_write, val);
#if defined(_WIN32)
    if (ok)
        InterlockedIncrement64(&s_mmio_direct);
#endif
    return ok;
}

/* Host pointer for a guest VA. On a 32-bit host the device apertures that did
 * not fit at base + BASE live at their own pointers (g_nv2a_memory and
 * friends); everything else folds with RECOMP_ADDR_MASK on such a host, or
 * is base + va -- exactly what base + va was before on every 64-bit build. */
uintptr_t xbox_GuestHostAddress(uint32_t va)
{
    uintptr_t base = (uintptr_t)g_memory_offset;

    if (g_nv2a_memory && va >= XBOX_NV2A_BASE
            && va - XBOX_NV2A_BASE < XBOX_NV2A_SIZE
            && g_nv2a_memory != (void *)(base + XBOX_NV2A_BASE))
        return (uintptr_t)g_nv2a_memory + (va - XBOX_NV2A_BASE);
    if (g_mcpx_memory && va >= XBOX_MCPX_BASE
            && va - XBOX_MCPX_BASE < XBOX_MCPX_SIZE
            && g_mcpx_memory != (void *)(base + XBOX_MCPX_BASE))
        return (uintptr_t)g_mcpx_memory + (va - XBOX_MCPX_BASE);
    if (g_flash_memory && va >= XBOX_FLASH_BASE
            && va - XBOX_FLASH_BASE < XBOX_FLASH_SIZE
            && g_flash_memory != (void *)(base + XBOX_FLASH_BASE))
        return (uintptr_t)g_flash_memory + (va - XBOX_FLASH_BASE);
#if defined(RECOMP_ADDR_MASK)
#if UINTPTR_MAX == 0xFFFFFFFFu
    return base + (va & (uint32_t)RECOMP_ADDR_MASK);
#endif
#endif
    return base + va;
}

/* The reverse: the guest VA a host address names, for fault handlers. The
 * relocated apertures first (a 32-bit host), then the window at base. */
static int host_block_va(uintptr_t host, const void *block, uint32_t block_va,
                         uint32_t size, uint32_t *va)
{
    if (!block || host < (uintptr_t)block || host - (uintptr_t)block >= size)
        return 0;
    *va = block_va + (uint32_t)(host - (uintptr_t)block);
    return 1;
}

int xbox_HostGuestVa(uintptr_t host, uint32_t *va)
{
    uintptr_t base = (uintptr_t)g_memory_offset;
    uint64_t rel;

    if (host_block_va(host, g_nv2a_memory, XBOX_NV2A_BASE, XBOX_NV2A_SIZE, va)
            || host_block_va(host, g_mcpx_memory, XBOX_MCPX_BASE, XBOX_MCPX_SIZE, va)
            || host_block_va(host, g_flash_memory, XBOX_FLASH_BASE, XBOX_FLASH_SIZE, va))
        return 1;
    /* Only an address inside the 4 GB guest window names one: truncating the
     * offset to 32 bits would let a host address far above it alias into a
     * device range. */
    rel = (uint64_t)host - (uint64_t)base;
    if (host < base || rel >= 0x100000000ull)
        return 0;
    *va = (uint32_t)rel;
    return 1;
}

/* A guest loop that reads one device register until it changes (D3D waiting
 * for the vblank bit in PMC_INTR) waits for a host thread to change it: the
 * clock, the GPU executor, the APU. On a single-core host it keeps the
 * processor for its whole quantum, so that thread runs only between quanta
 * (the vblank came at ~10 Hz on Windows XP, and the title's loading with it).
 * After a run of identical reads, give the processor away once per read; a
 * multi-core host returns at once. */
#ifdef _MSC_VER
#define RECOMP_TLS_MMIO __declspec(thread)
#else
#define RECOMP_TLS_MMIO _Thread_local
#endif
static void mmio_poll_yield(uint32_t va, uint64_t v)
{
#ifdef _WIN32
    static RECOMP_TLS_MMIO uint32_t last_va;
    static RECOMP_TLS_MMIO uint64_t last_v;
    static RECOMP_TLS_MMIO unsigned same;

    if (va == last_va && v == last_v) {
        if (++same >= 64)
            SwitchToThread();
    } else {
        last_va = va;
        last_v = v;
        same = 0;
    }
#else
    (void)va; (void)v;
#endif
}

uint64_t xbox_MmioRead(uint32_t va, int size)
{
    uint64_t v = 0;
    uintptr_t p;

    if (mmio_direct(va, size, 0, &v)) {
        mmio_poll_yield(va, v);
        return v;
    }
    p = xbox_GuestHostAddress(va);
    switch (size) {
    case 1:  return *(volatile uint8_t *)p;
    case 2:  return *(volatile uint16_t *)p;
    case 4:  return *(volatile uint32_t *)p;
    default: return *(volatile uint64_t *)p;
    }
}

void xbox_MmioWrite(uint32_t va, int size, uint64_t value)
{
    uintptr_t p;

    if (mmio_direct(va, size, 1, &value))
        return;
    p = xbox_GuestHostAddress(va);
    switch (size) {
    case 1:  *(volatile uint8_t *)p = (uint8_t)value; break;
    case 2:  *(volatile uint16_t *)p = (uint16_t)value; break;
    case 4:  *(volatile uint32_t *)p = (uint32_t)value; break;
    default: *(volatile uint64_t *)p = value; break;
    }
    if (va == 0xFD600100u)                  /* PCRTC_INTR_0: a vblank ack */
        xbox_VblankAckWrite();
    else if (g_ac97_by_call && p - (uintptr_t)g_ac97_page < AC97_TRAP_BYTES)
        ac97_clear_reset_bits();
}

#if defined(RECOMP_ADDR_MASK) && defined(_WIN32)
#include "../platform/mmio_decode.h"
/* Folded addresses: a device register reached by lifted code outside the
 * MMIO function list folds to 0xFD000000 & mask (0x8D000000 up with
 * 0x8FFFFFFF), above the contiguous window, where nothing is mapped. The
 * access faults; this handler recovers the register's address (the fold only
 * cleared bits 28-30, which are all set from 0xF0000000 up), services the
 * instruction through xbox_MmioRead/Write and steps over it, as the device
 * traps do. So a missing list entry costs a trap, not a crash or a write into
 * contiguous memory, and each such site is named once. */
static PVOID s_am_dev_veh;
static volatile LONG s_am_unlisted;
#define AM_UNLISTED_SITES 256
static volatile LONG64 s_am_unlisted_site[AM_UNLISTED_SITES];

static uint64_t am_dev_read(void *dev, uint32_t va, int size)
{
    (void)dev;
    return xbox_MmioRead(va, size);
}

static void am_dev_write(void *dev, uint32_t va, uint64_t val, int size)
{
    (void)dev;
    xbox_MmioWrite(va, size, val);
}

static LONG CALLBACK addr_mask_device_veh(PEXCEPTION_POINTERS ep)
{
    uintptr_t fault, lo = (uintptr_t)g_memory_offset + 0x80000000u + XBOX_CONTIG_SIZE;
    uintptr_t hi = (uintptr_t)g_memory_offset + ((uint32_t)(RECOMP_ADDR_MASK)) + 1u;
    uint32_t va;
    unsigned i, h;

    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION
            || ep->ExceptionRecord->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    if (fault < lo || fault >= hi)
        return EXCEPTION_CONTINUE_SEARCH;
    va = (uint32_t)(fault - (uintptr_t)g_memory_offset) | 0x70000000u;
    if (va < 0xFD000000u)
        return EXCEPTION_CONTINUE_SEARCH;
    InterlockedIncrement(&s_am_unlisted);
    h = (unsigned)((MMIO_CTX_IP(ep->ContextRecord) >> 2) * 2654435761u) % AM_UNLISTED_SITES;
    for (i = 0; i < 16; i++) {
        unsigned k = (h + i) % AM_UNLISTED_SITES;
        LONG64 rip = (LONG64)MMIO_CTX_IP(ep->ContextRecord);
        if (s_am_unlisted_site[k] == rip)
            break;
        if (!s_am_unlisted_site[k]
                && InterlockedCompareExchange64(&s_am_unlisted_site[k], rip, 0) == 0) {
            fprintf(stderr, "  [ADDRMASK] device register outside the MMIO list: exe+%llX"
                    " -> 0x%08X (served by a trap)\n",
                    (unsigned long long)((uintptr_t)rip - (uintptr_t)GetModuleHandleW(NULL)), va);
            break;
        }
    }
    if (mmio_emulate(ep->ContextRecord, va, NULL, am_dev_read, am_dev_write))
        return EXCEPTION_CONTINUE_EXECUTION;
    fprintf(stderr, "  [ADDRMASK] device access at 0x%08X: instruction not decodable\n", va);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void addr_mask_veh_start(void)
{
    if (!s_am_dev_veh)
        s_am_dev_veh = AddVectoredExceptionHandler(1, addr_mask_device_veh);
}

long xbox_AddrMaskUnlistedTraps(void)
{
    return s_am_unlisted;
}
#endif

/*
 * Command words the DSP stub completes instantly. A bring-up probe, not a
 * model.
 *
 * The GP and EP DSPs in src/apu are stubs -- effects bypass, encode
 * passthrough -- and a stub that never completes is worse for a title than
 * one that completes at once, because the title cannot get past it at all.
 * DDS9 posts a command and waits for the DSP to clear it:
 *
 *     mov  [ebx], 3            ; ebx = scratch + 0x810
 *   L: cmp  dword [ebx], 0
 *     jne  L
 *
 * Unlike the AC'97 reset bit, this one re-reads every iteration, so clearing
 * it from here is a race this side wins rather than loses.
 *
 * Why an environment variable rather than a registration API: the word's
 * address is reached as *(*(*(this+8)+0x10)) + 0x810 from an object with no
 * global anchor, and the APU never sees that address directly -- it reaches
 * the block through the scatter-gather descriptors the title programmed. So
 * the honest fix is for the GP stub to follow those descriptors, which is DSP
 * work. This exists to answer, in one run and without that work, whether
 * completing the command is in fact all the title is waiting for.
 *
 * RECOMP_DSP_ACK=0x804A8810[,...] -- up to 8 words, zeroed whenever non-zero.
 */
#define XBOX_MAX_DSP_ACK 8
static uint32_t g_dsp_ack[XBOX_MAX_DSP_ACK];
static int g_dsp_ack_count = 0;

static void dsp_ack_init(void)
{
    const char *spec = getenv("RECOMP_DSP_ACK");
    char buf[128], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_dsp_ack_count < XBOX_MAX_DSP_ACK; ) {
        unsigned long va = strtoul(q, &end, 0);
        if (end == q)
            break;
        g_dsp_ack[g_dsp_ack_count++] = (uint32_t)va;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_dsp_ack_count)
        fprintf(stderr, "  DSP ack: %d command word(s) will be completed"
                        " immediately\n", g_dsp_ack_count);
}

static int fence_readable(uint32_t va, uint32_t bytes);  /* defined below */

/* Hold a guest global at a value. A bring-up probe, like the DSP ack.
 *
 * There is exactly one reason this exists: to answer "is the title waiting on
 * this?" in one run, before spending a day making the thing that would set it
 * honestly. It is not a fix and must not be mistaken for one -- whatever it
 * holds, nothing in the guest is producing, so the state it fakes is
 * inconsistent with everything downstream of it by construction.
 *
 * RECOMP_POKE=0x30F234:1,0x30F238:1
 */
#define XBOX_MAX_POKE 8
static struct { uint32_t va, value; } g_poke[XBOX_MAX_POKE];
static int g_poke_count;

static void poke_init(void)
{
    const char *spec = getenv("RECOMP_POKE");
    char buf[192], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_poke_count < XBOX_MAX_POKE; ) {
        unsigned long va = strtoul(q, &end, 0);
        unsigned long val = 0;
        if (end == q)
            break;
        if (*end == ':')
            val = strtoul(end + 1, &end, 0);
        g_poke[g_poke_count].va    = (uint32_t)va;
        g_poke[g_poke_count].value = (uint32_t)val;
        g_poke_count++;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_poke_count)
        fprintf(stderr, "  POKE: holding %d guest global(s) -- bring-up probe,"
                        " not a fix\n", g_poke_count);
}

static void poke_tick(void)
{
    int i;

    for (i = 0; i < g_poke_count; i++) {
        if (!fence_readable(g_poke[i].va, 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_poke[i].va + g_memory_offset);
            if (*w != g_poke[i].value)
                *w = g_poke[i].value;
        }
    }
}

static void dsp_ack_tick(void)
{
    int i;

    for (i = 0; i < g_dsp_ack_count; i++) {
        /* fence_readable rather than a bare bounds test: these land in the
         * contiguous window, which a plain size check against the main map
         * rejects. */
        if (!fence_readable(g_dsp_ack[i], 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_dsp_ack[i] + g_memory_offset);
            if (*w)
                *w = 0;
        }
    }
}

static const uint32_t MCPX_COUNTERS[] = {
    0x020010,   /* APU GP sample counter, DirectSound SetupVoiceProcessor */
};

static void *g_mcpx_regs = NULL;
/* Set when the APU's registers are unmapped so they can be routed to the
 * emulated APU. Once that happens they are no longer plain memory, and the
 * counter ticking below must leave them alone -- writing through the pointer
 * faults, and the emulated APU owns those registers anyway. */
static int g_apu_mmio_trapped = 0;

/*
 * GPU completion fences the title waits on in guest memory rather than in the
 * aperture. See xbox_Nv2aMirrorFence in the header for why this is the same
 * acknowledgement the NV2A_ACK table makes, and why the address has to be
 * followed through the device struct instead of being a constant.
 */
#define XBOX_MAX_FENCE_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t put_off;
    uint32_t get_ptr_off;
} g_fence_mirrors[XBOX_MAX_FENCE_MIRRORS];
static int g_fence_mirror_count = 0;

int xbox_Nv2aMirrorFence(uint32_t device_ptr_va,
                         uint32_t put_off, uint32_t get_ptr_off)
{
    if (g_fence_mirror_count >= XBOX_MAX_FENCE_MIRRORS)
        return -1;
    g_fence_mirrors[g_fence_mirror_count].device_ptr_va = device_ptr_va;
    g_fence_mirrors[g_fence_mirror_count].put_off = put_off;
    g_fence_mirrors[g_fence_mirror_count].get_ptr_off = get_ptr_off;
    g_fence_mirror_count++;
    fprintf(stderr, "  NV2A fence mirror: device at 0x%08X,"
            " PUT +0x%X -> *(GET +0x%X)\n",
            device_ptr_va, put_off, get_ptr_off);
    return 0;
}
/* A guest address is usable only once the window is mapped and it lands
 * inside it; the chain is followed fresh every poll because the title may not
 * have built it yet. */
static int fence_readable(uint32_t va, uint32_t bytes)
{
    /* Page zero is unmapped, so the bound is the first mapped page rather than
     * just "not null": the device pointer is zero until the title creates the
     * device, and this thread polls from before that. Rejecting only 0 let
     * dev + get_ptr_off through as 0x34 and faulted on the very first tick. */
#if defined(RECOMP_IDENTITY_LAYOUT)
    /* Nothing below the image is mapped, and the main TIB is above RAM. */
    if (!g_memory_ready || va < XBOX_BASE_ADDRESS)
        return 0;
#else
    if (g_memory_base == NULL || va < XBOX_FS_BASE)
        return 0;
#endif
    /* The contiguous window is mapped separately and sits far above the main
     * range, so a size check against g_memory_size rejects it. The fence a
     * title waits on is exactly the kind of block that lives there --
     * MmAllocateContiguousMemory is where a GPU-written semaphore comes
     * from -- so a chain ending in that window has to be followed, not
     * discarded. */
    if (va >= XBOX_CONTIG_BASE
            && (uint64_t)va + bytes <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return g_contig_memory != NULL;
    return (size_t)va + bytes <= g_memory_size;
}

/*
 * Two counters inside the device, one of which the GPU owns.
 *
 * D3D's swap throttle is a pair: the title bumps "frames submitted" itself and
 * waits for "frames completed", which on hardware only the GPU moves. The Xbox
 * dashboard's is exactly that, at guest 0x000AF121 --
 *
 *     eax = [esi+0x2518]        ; completed
 *     ecx = [esi+0x2B60]        ; submitted
 *     ecx = ecx - eax
 *     if (ecx < 2) proceed      ; else spin on a 400-iteration delay loop
 *
 * -- and with nothing moving completed it spins there forever once two frames
 * are outstanding. That delay loop was 99.8 million of the dashboard's calls,
 * against 35 thousand for the next function down.
 *
 * This differs from xbox_Nv2aFrameCounter, which advances a counter on a 60 Hz
 * clock, in the way that matters for this pair: a free-running counter can
 * pass submitted, and then submitted - completed underflows to about four
 * billion, which is >= 2, and the spin never ends again. Mirroring cannot do
 * that, because completed is only ever whatever submitted already is.
 *
 * It is also simply true here. The pushbuffer is executed at submit, so by the
 * time the title asks whether the frame is finished, it is.
 */
#define XBOX_MAX_COUNTER_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t src_off, dst_off;
} g_counter_mirrors[XBOX_MAX_COUNTER_MIRRORS];
static int g_counter_mirror_count = 0;

int xbox_Nv2aMirrorCounter(uint32_t device_ptr_va,
                           uint32_t src_off, uint32_t dst_off)
{
    if (g_counter_mirror_count >= XBOX_MAX_COUNTER_MIRRORS)
        return -1;
    g_counter_mirrors[g_counter_mirror_count].device_ptr_va = device_ptr_va;
    g_counter_mirrors[g_counter_mirror_count].src_off = src_off;
    g_counter_mirrors[g_counter_mirror_count].dst_off = dst_off;
    g_counter_mirror_count++;
    fprintf(stderr, "  NV2A counter mirror: device at 0x%08X,"
            " +0x%X -> +0x%X\n", device_ptr_va, src_off, dst_off);
    return 0;
}

static void counter_mirrors_tick(void)
{
    for (int i = 0; i < g_counter_mirror_count; i++) {
        uint32_t dev;

        if (!fence_readable(g_counter_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_counter_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_counter_mirrors[i].src_off, 4)
                || !fence_readable(dev + g_counter_mirrors[i].dst_off, 4))
            continue;
        {
            volatile uint32_t *dst =
                (volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].dst_off)
                                      + g_memory_offset);
            uint32_t src =
                *(volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].src_off)
                                       + g_memory_offset);
            if (*dst != src)
                *dst = src;
        }
    }
}

/*
 * Frame counters the title polls to pace itself.
 *
 * D3D keeps a swap count inside the device and bumps it once per presented
 * frame; a title that wants to wait a frame reads it and spins until it moves.
 * Wreckless does exactly that at guest 0x000DC5E0 -- "loop while the counter
 * has advanced by less than 2" -- so a counter that never moves is not a
 * dropped frame, it is a hang with a full asset load behind it.
 *
 * Nothing here presents, so nothing would ever move it. Advancing it on a
 * clock is what makes the wait terminate, and 60 Hz is the rate the title
 * expects the display to run at. Followed through the device pointer for the
 * same reason the fence is: the device is allocated at runtime.
 */
#define XBOX_MAX_FRAME_COUNTERS 4
#define XBOX_FRAME_PERIOD_MS    16      /* ~60 Hz */

/* A counter can belong to the title after all. A title may register the
 * miniport's own vblank count, which D3D's vblank DPC bumps itself once
 * vblanks reach the title (RECOMP_VBLANK); bumped here per flip as well, it
 * ran at 60 Hz plus the flip rate, and video and loads timed on it played
 * several times too fast. So under the flip hold each bump first checks
 * whether something else moved the counter since the last one; one that
 * keeps moving on its own is the title's and is left alone for as long as
 * it keeps moving (nv2a_flip_hold.h). The first bump only seeds: a field
 * D3D initialised is not the title counting. */
static struct {
    uint32_t device_ptr_va;
    uint32_t counter_off;
    XboxFrameCounterBump bump;
} g_frame_counters[XBOX_MAX_FRAME_COUNTERS];
static int   g_frame_counter_count = 0;
static DWORD g_frame_counter_last_ms = 0;
static uint32_t g_frame_counters_owned;

extern int nv2a_pb_exec_flip_pacing(void);

/* Registered counters the title is moving itself right now. */
uint32_t xbox_Nv2aFrameCountersOwned(void) { return g_frame_counters_owned; }

static void frame_counter_bump(int i)
{
    uint32_t dev;
    volatile uint32_t *p;
    int r;

    if (!fence_readable(g_frame_counters[i].device_ptr_va, 4))
        return;
    dev = *(volatile uint32_t *)((uintptr_t)g_frame_counters[i].device_ptr_va
                                 + g_memory_offset);
    if (!fence_readable(dev + g_frame_counters[i].counter_off, 4))
        return;
    p = (volatile uint32_t *)((uintptr_t)(dev + g_frame_counters[i].counter_off)
                              + g_memory_offset);
    r = xbox_FrameCounterBump(&g_frame_counters[i].bump, p,
                              nv2a_pb_exec_flip_pacing(), GetTickCount());
    if (r == XBOX_FRAME_COUNTER_HANDED_OVER) {
        g_frame_counters_owned++;
        fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X keeps"
                " moving on its own (0x%08X): the title counts it, the"
                " toolkit stops\n", g_frame_counters[i].device_ptr_va,
                g_frame_counters[i].counter_off, *p);
    } else if (r == XBOX_FRAME_COUNTER_HANDED_BACK) {
        g_frame_counters_owned--;
        fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X has"
                " stopped moving on its own: the toolkit bumps it again\n",
                g_frame_counters[i].device_ptr_va,
                g_frame_counters[i].counter_off);
    }
}

int xbox_Nv2aFrameCounter(uint32_t device_ptr_va, uint32_t counter_off)
{
    if (g_frame_counter_count >= XBOX_MAX_FRAME_COUNTERS)
        return -1;
    g_frame_counters[g_frame_counter_count].device_ptr_va = device_ptr_va;
    g_frame_counters[g_frame_counter_count].counter_off   = counter_off;
    g_frame_counter_count++;
    fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X @ %d Hz\n",
            device_ptr_va, counter_off, 1000 / XBOX_FRAME_PERIOD_MS);
    return 0;
}

/* A real swap happened: advance every registered counter, and remember when.
 *
 * The timer below exists for a title nothing presents for. Once the
 * pushbuffer executor is actually running flips, the timer is the wrong
 * clock and an actively harmful one: Half-Life 2's loader paces its intro on
 * this count, so a 62 Hz timer against an executor managing a fraction of a
 * frame per second ran the video forward in virtual time far faster than it
 * could be drawn. Only every few hundredth frame was ever presented, each one
 * sampled part way through its own decode -- which looks exactly like a
 * stalling, blocky video rather than a clock running away.
 */
static DWORD g_frame_counter_flip_ms;

void xbox_Nv2aFrameCounterFlip(void)
{
    int i;

    g_frame_counter_flip_ms = GetTickCount();
    if (!g_frame_counter_flip_ms)
        g_frame_counter_flip_ms = 1;          /* 0 means "never" */
    for (i = 0; i < g_frame_counter_count; i++)
        frame_counter_bump(i);
}

static void frame_counters_tick(void)
{
    DWORD now = GetTickCount();
    int i;

    if (!g_frame_counter_count)
        return;
    if (g_frame_counter_last_ms
            && (now - g_frame_counter_last_ms) < XBOX_FRAME_PERIOD_MS)
        return;
    /* Something is presenting: let it drive the count instead. Two seconds,
     * because the executor's flips are not evenly spaced and a title that
     * genuinely stops presenting still has to be got moving again. */
    if (g_frame_counter_flip_ms && (now - g_frame_counter_flip_ms) < 2000) {
        g_frame_counter_last_ms = now;
        return;
    }
    g_frame_counter_last_ms = now;

    for (i = 0; i < g_frame_counter_count; i++)
        frame_counter_bump(i);
}

/* Guest VA of the title's GPU fence word, found through the first registered
 * mirror, or 0 when none is registered or the chain does not resolve into the
 * contiguous window (where a GPU-visible word has to be). Read-only: the
 * pushbuffer executor uses it to keep the NV2A's fence latch consistent with
 * what the mirror writes. */
uint32_t xbox_Nv2aFenceWordVa(void)
{
    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, get_ptr;

        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4))
            continue;
        get_ptr = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                         + g_memory_offset);
        if (get_ptr >= 0x80000000u && get_ptr - 0x80000000u <= XBOX_CONTIG_SIZE - 4u
                && !(get_ptr & 3u) && fence_readable(get_ptr, 4))
            return get_ptr;
    }
    return 0;
}

static void fence_mirrors_tick(void)
{
    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, get_ptr;

        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4)
                || !fence_readable(dev + g_fence_mirrors[i].put_off, 4))
            continue;
        get_ptr = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                         + g_memory_offset);
        if (!fence_readable(get_ptr, 4))
            continue;
        {
            volatile uint32_t *fence =
                (volatile uint32_t *)((uintptr_t)get_ptr + g_memory_offset);
            uint32_t put =
                *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].put_off)
                                       + g_memory_offset);
            if (*fence != put)
                *fence = put;
        }
    }
}

static int s_nv2a_trace = 0;
/* The per-kick DMA_PUT line, only on an explicit RECOMP_NV2A_TRACE. The
 * executor sets s_nv2a_trace too, and a line plus an fflush per kick is
 * hundreds of stderr writes a second on the thread the title waits on. */
static int s_nv2a_trace_kicks = 0;

/* The display framebuffer, as reported by AvSetDisplayMode. Checksummed once a
 * second so a run can answer the only question that matters before building a
 * presenter: is the guest putting pixels anywhere at all, and do they change
 * from frame to frame. */
static uint32_t s_fb_va, s_fb_pitch, s_fb_height = 480;

void xbox_SetDisplayFramebuffer(uint32_t fb_va, uint32_t pitch)
{
    s_fb_va = fb_va;
    s_fb_pitch = pitch;
}

/* Where the title last said its framebuffer is, for anything that wants to read
 * guest pixels directly. There was only a setter, so every such reader carried
 * its own hardcoded address instead -- and a title that moves its framebuffer
 * (which is most of them, once it owns one) left that constant pointing at
 * uninitialised memory. A dump taken there is not empty, it is noise, which
 * reads as "the title drew garbage" rather than "you read the wrong page".
 *
 * This is the resolved address, not the physical one AvSetDisplayMode states:
 * the caller resolves before storing, because a physical framebuffer address
 * read directly lands in the loaded image. Getting that wrong is the same bug
 * twice over -- once in the probe below, once in a caller of this. */
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch)
{
    if (pitch)
        *pitch = s_fb_pitch;
    return s_fb_va;
}

static void framebuffer_probe_tick(void)
{
    static DWORD last_ms;
    static uint32_t last_sum;
    DWORD now = GetTickCount();
    uint32_t sum = 0, nonzero = 0, i, n;
    const uint32_t *p;

    if (!s_nv2a_trace || !s_fb_va || !s_fb_pitch)
        return;
    if (last_ms && (now - last_ms) < 1000)
        return;
    last_ms = now;
    if ((size_t)s_fb_va + s_fb_pitch * s_fb_height > g_memory_size)
        return;
    p = (const uint32_t *)((uintptr_t)s_fb_va + g_memory_offset);
    n = (s_fb_pitch * s_fb_height) / 4;
    for (i = 0; i < n; i++) {
        sum = sum * 33u + p[i];
        if (p[i]) nonzero++;
    }
    fprintf(stderr, "  [FB] 0x%08X sum=%08X nonzero=%u/%u %s\n",
            s_fb_va, sum, nonzero, n,
            sum != last_sum ? "CHANGED" : "same");
    last_sum = sum;
    fflush(stderr);
}

/* The PFB flush kick (NV2A_ACK above), which D3D's KickOff waits on. */
#define NV2A_ACK_PFB_FLUSH          0x100410u
/* The vblank's two status bits, which the vblank-ack thread owns. */
#define NV2A_ACK_PMC_INTR_0         0x000100u
#define NV2A_ACK_PMC_INTR_PCRTC     (1u << 24)
#define NV2A_ACK_PCRTC_INTR_0       0x600100u
#define NV2A_ACK_PCRTC_INTR_VBLANK  (1u << 0)
/* The software-method trap's bits (below), which its acknowledgement owns. */
#define NV2A_ACK_PGRAPH_INTR        0x400100u
#define NV2A_ACK_PMC_INTR_PGRAPH    (1u << 12)
static volatile LONG g_pgraph_trap_on = -1;   /* -1 until the first raise */

/* Clear the request bits "hardware" would clear on its own.
 *
 * Also called by the pushbuffer walker between commands. This thread executes
 * the pushbuffer below, and under RECOMP_PB_EXEC one pass can take a whole
 * rendered frame; with the bits cleared only here, every XDK D3D kickoff --
 * which sets 0x100410 bit 16 and spins until it clears -- waited that long,
 * and a level load, thousands of kickoffs long, looked frozen. Clearing them
 * from inside the walk answers the kickoff within a few hundred commands,
 * without a thread of its own spinning on a host core. */
static void nv2a_ack_busy_bits(int flip_held)
{
    volatile uint32_t *regs = (volatile uint32_t *)g_nv2a_memory;
    int held = -1;  /* xbox_VblankAckHeld(), asked for at most once */
    int own_intr;

    if (!regs)
        return;
    /* A software method in flight (nv2a_swmethod.c) owns PMC_INTR_0's
     * PGRAPH bit and the PGRAPH page, PGRAPH_INTR included, until its
     * handler acknowledges it: cleared here, the handler finds no interrupt
     * of its own and the title's fence wait never ends. Held for the whole
     * pass, so no raise can trap the page between this check and a write. */
    own_intr = xbox_Nv2aSwMethodIntrLock();
    for (size_t i = 0; i < sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]); i++) {
        volatile uint32_t *r =
            (volatile uint32_t *)((char *)regs + NV2A_ACK[i].offset);
        uint32_t mask = NV2A_ACK[i].busy_mask, vbl = 0, v;
        if ((flip_held || s_pfb_page) && NV2A_ACK[i].offset == NV2A_ACK_PFB_FLUSH)
            continue;
        /* Once the vblank is delivered its two bits belong to the
         * vblank-ack thread (kernel_bridge.c), which clears them on the
         * DPC's ack. Cleared here too, a pass that landed between the
         * vblank and the DPC's read of PMC_INTR_0 took the vblank away
         * from the DPC: no ack, no count, and the title's present at
         * vblank slipped a frame.
         *
         * Asked only when a vblank bit is up, and once per call: this runs
         * every 256 push-buffer words and on every kickoff, and the
         * question reads the performance counter. Asked for each of the
         * six registers on every call it was 11% of the executor thread
         * in a JSRF level. */
        if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0)
            vbl = NV2A_ACK_PMC_INTR_PCRTC;
        else if (NV2A_ACK[i].offset == NV2A_ACK_PCRTC_INTR_0)
            vbl = NV2A_ACK_PCRTC_INTR_VBLANK;
        v = *r;
        if (!(v & mask))
            continue;
        /* A vblank bit not up when read is left alone: if it came up since,
         * it is a new vblank, and the next call asks about it. */
        if (!(v & vbl))
            mask &= ~vbl;
        else {
            if (held < 0)
                held = xbox_VblankAckHeld();
            if (held)
                mask &= ~vbl;
        }
        /* With software-method traps on, PGRAPH_INTR is write-1-to-clear
         * and only a trap sets it: its bits are the title's to acknowledge.
         * (A write here would fault on its read-only page, too.) */
        if (g_pgraph_trap_on > 0) {
            if (NV2A_ACK[i].offset == NV2A_ACK_PGRAPH_INTR)
                continue;
            if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0)
                mask &= ~NV2A_ACK_PMC_INTR_PGRAPH;
        }
        if (!own_intr) {
            if (NV2A_ACK[i].offset == 0x400100u)              /* PGRAPH_INTR */
                continue;
            if (NV2A_ACK[i].offset == NV2A_ACK_PMC_INTR_0)
                mask &= ~(1u << 12);                           /* PGRAPH */
        }
        /* Interlocked: the vblank-ack thread and the guest change other
         * bits of the same word meanwhile. */
        if (v & mask)
            InterlockedAnd((volatile LONG *)r, (LONG)~mask);
    }
    if (own_intr)
        xbox_Nv2aSwMethodIntrUnlock();
}

void xbox_Nv2aAckBusyBits(void)
{
    nv2a_ack_busy_bits(0);
}

/* One word of the NV2A register file (offset from the register base), or NULL
 * before it is mapped. The pushbuffer executor writes what the GPU would when
 * it executes a command: PGRAPH state a title reads back, and DMA_GET. */
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    if (!g_nv2a_memory || offset + 4 > XBOX_NV2A_SIZE)
        return NULL;
    return (volatile uint32_t *)((char *)g_nv2a_memory + offset);
}

/* Software-method traps (RECOMP_PGRAPH_TRAP=1).
 *
 * D3D marks some pushbuffer points with a NO_OPERATION carrying a value. The
 * GPU stops there, latches the method and value into PGRAPH_TRAPPED_ADDR and
 * TRAPPED_DATA_LOW, and raises the graphics interrupt; D3D's handler reads
 * them back and acknowledges by writing PGRAPH_INTR's bits back, which clears
 * them. XDK 3925 flips this way: the handler queues the flip and the vblank
 * DPC shows it and counts it, and Present waits on that count.
 *
 * PGRAPH_INTR is write-1-to-clear, and the aperture is plain memory, where
 * the handler's write-back leaves the bits set: its DPC re-reads them and runs
 * the same trap again. So with traps on, the PGRAPH page is read-only and a
 * write to it single-steps, like the AC'97 page; a write to PGRAPH_INTR clears
 * the bits it wrote. When none are left, PMC_INTR_0's PGRAPH bit drops and
 * the waiting GPU thread goes on. Reads run at full speed. */
#define PGRAPH_PAGE            0x400000u
#define PGRAPH_INTR_OFF        0x100u
#define PGRAPH_NSOURCE_OFF     0x108u
#define PGRAPH_INTR_EN_OFF     0x140u
#define PGRAPH_FIFO_OFF        0x720u
#define PGRAPH_TRAPPED_ADDR    0x704u
#define PGRAPH_TRAPPED_DATA    0x708u
#define PGRAPH_INTR_NOTIFY     (1u << 0)
#define PGRAPH_INTR_ERROR      (1u << 20)
#define PGRAPH_NSOURCE_NOTIFY  (1u << 0)
#define PMC_INTR_PGRAPH        (1u << 12)

#if defined(_WIN32)
static char *g_pgraph_page;
static CRITICAL_SECTION g_pgraph_cs;          /* the page's open window */
static HANDLE g_pgraph_acked;
static RECOMP_TLS int s_pg_stepping;
static RECOMP_TLS uint32_t s_pg_intr_before;
static RECOMP_TLS int s_pg_intr_write;
static volatile LONG g_pgraph_fifo_gate;      /* the FIFO was open at the raise */

#define PG_REG(off) (*(volatile uint32_t *)(g_pgraph_page + (off)))

/* The trap is over once PGRAPH_INTR is empty and the title has let the FIFO
 * into PGRAPH again. Its handler closes NV_PGRAPH_FIFO for the whole
 * service and reads what the pushbuffer left in the registers after the
 * acknowledgement: a walker resumed at the acknowledgement overwrites them
 * with the next frame's. Read under the page's lock: while a write steps,
 * PGRAPH_INTR holds the value written, not what it leaves. */
static int pgraph_trap_over(void)
{
    int over;

    EnterCriticalSection(&g_pgraph_cs);
    over = !PG_REG(PGRAPH_INTR_OFF)
           && (!g_pgraph_fifo_gate || (PG_REG(PGRAPH_FIFO_OFF) & 1));
    LeaveCriticalSection(&g_pgraph_cs);
    return over;
}

/* PGRAPH_INTR has just changed to v: PMC_INTR_0 follows. */
static void pgraph_intr_settled(uint32_t v)
{
    volatile LONG *pmc = (volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PMC_INTR_0);

    if (!v)
        InterlockedAnd(pmc, (LONG)~PMC_INTR_PGRAPH);
}

static LONG CALLBACK pgraph_write_veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (code == EXCEPTION_SINGLE_STEP && s_pg_stepping) {
        s_pg_stepping = 0;
        if (s_pg_intr_write) {
            /* What the write left is what it wrote: those bits clear. */
            uint32_t v = s_pg_intr_before & ~PG_REG(PGRAPH_INTR_OFF);
            PG_REG(PGRAPH_INTR_OFF) = v;
            pgraph_intr_settled(v);
        }
        if (pgraph_trap_over())
            SetEvent(g_pgraph_acked);
        VirtualProtect(g_pgraph_page, 0x1000, PAGE_READONLY, &old);
        LeaveCriticalSection(&g_pgraph_cs);
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base = (uintptr_t)g_pgraph_page;

        if (fault < base || fault >= base + 0x1000)
            return EXCEPTION_CONTINUE_SEARCH;
        /* Held until the step: one write at a time, and none beside the
         * GPU thread's raise. */
        EnterCriticalSection(&g_pgraph_cs);
        if (!VirtualProtect(g_pgraph_page, 0x1000, PAGE_READWRITE, &old)) {
            LeaveCriticalSection(&g_pgraph_cs);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        s_pg_intr_write = fault + 4 > base + PGRAPH_INTR_OFF
                          && fault < base + PGRAPH_INTR_OFF + 4;
        s_pg_intr_before = PG_REG(PGRAPH_INTR_OFF);
        s_pg_stepping = 1;
        ep->ContextRecord->EFlags |= 0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void pgraph_trap_init(void)
{
    const char *e = getenv("RECOMP_PGRAPH_TRAP");
    DWORD old;
    LONG on = 0;

    if (e && *e == '1' && g_nv2a_memory) {
        g_pgraph_page = (char *)g_nv2a_memory + PGRAPH_PAGE;
        InitializeCriticalSection(&g_pgraph_cs);
        g_pgraph_acked = CreateEventW(NULL, FALSE, FALSE, NULL);
        /* First, before the title's crash reporter, as for AC'97. */
        if (g_pgraph_acked && AddVectoredExceptionHandler(1, pgraph_write_veh)
                && VirtualProtect(g_pgraph_page, 0x1000, PAGE_READONLY, &old))
            on = 1;
        fprintf(stderr, "  [GPU] software-method traps %s\n",
                on ? "on (PGRAPH_INTR write-1-to-clear)" : "could not be armed");
        fflush(stderr);
    }
    InterlockedExchange(&g_pgraph_trap_on, on);
}

int xbox_Nv2aPgraphTrapOn(void)
{
    if (g_pgraph_trap_on < 0)
        pgraph_trap_init();
    return g_pgraph_trap_on > 0;
}

int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data)
{
    static int said;
    uint32_t en, bit;
    DWORD old;

    if (!xbox_Nv2aPgraphTrapOn())
        return 0;
    en = PG_REG(PGRAPH_INTR_EN_OFF);
    bit = (en & PGRAPH_INTR_NOTIFY) ? PGRAPH_INTR_NOTIFY
        : (en & PGRAPH_INTR_ERROR) ? PGRAPH_INTR_ERROR : 0;
    if (said < 3) {
        said++;
        fprintf(stderr, "  [GPU] trap %08X data %08X: PGRAPH_INTR_EN %08X%s\n",
                trapped_addr, data, en, bit ? "" : ", not raised");
        fflush(stderr);
    }
    if (!bit)
        return 0;
    EnterCriticalSection(&g_pgraph_cs);
    VirtualProtect(g_pgraph_page, 0x1000, PAGE_READWRITE, &old);
    PG_REG(PGRAPH_TRAPPED_ADDR) = trapped_addr;
    PG_REG(PGRAPH_TRAPPED_DATA) = data;
    PG_REG(PGRAPH_NSOURCE_OFF) = PGRAPH_NSOURCE_NOTIFY;
    InterlockedExchange(&g_pgraph_fifo_gate, PG_REG(PGRAPH_FIFO_OFF) & 1);
    PG_REG(PGRAPH_INTR_OFF) |= bit;
    ResetEvent(g_pgraph_acked);
    VirtualProtect(g_pgraph_page, 0x1000, PAGE_READONLY, &old);
    LeaveCriticalSection(&g_pgraph_cs);
    InterlockedOr((volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PMC_INTR_0),
                  (LONG)PMC_INTR_PGRAPH);
    return 1;
}

int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms)
{
    static volatile LONG giveups;
    uint32_t waited;
    DWORD old;
    static int spin = -1;

    if (spin < 0) {
        const char *e = getenv("RECOMP_TRAP_SPIN");
        spin = !(e && !strcmp(e, "0"));
    }
    /* The title's handler can KickOff before it acknowledges, spinning on
     * the PFB flush that only this thread clears: answered once per 2 ms
     * wait, every trap cost milliseconds. So poll, and answer the flush as
     * it appears. RECOMP_TRAP_SPIN=0: the 2 ms waits. */
    if (spin) {
        volatile LONG *flush = (volatile LONG *)((char *)g_nv2a_memory + NV2A_ACK_PFB_FLUSH);
        uint64_t start = xbox_HostNowNs(), raised = 0, now;

        for (;;) {
            if (pgraph_trap_over()
                    || WaitForSingleObject(g_pgraph_acked, 0) == WAIT_OBJECT_0)
                return 1;
            if (*flush & (LONG)NV2A_ACK[0].busy_mask)
                InterlockedAnd(flush, ~(LONG)NV2A_ACK[0].busy_mask);
            now = xbox_HostNowNs();
            if (now - start >= (uint64_t)timeout_ms * 1000000u)
                break;
            /* Asked again every 2 ms, as below. */
            if (!raised || now - raised >= 2000000u) {
                nv2a_ack_busy_bits(0);
                xbox_Nv2aRaiseGpuIrq();
                raised = now;
            }
            /* Few cores: the title's interrupt thread needs this one. */
            if (xbox_HostSpinAllowed())
                YieldProcessor();
            else
                SwitchToThread();
        }
    }

    /* Asked again every 2 ms: a raise that found the ISR masked stays
     * latched for the DPC, which may have finished its pass just before. */
    for (waited = spin ? timeout_ms : 0; waited < timeout_ms; waited += 2) {
        if (pgraph_trap_over())
            return 1;
        /* This is the walker's thread, which answers D3D's kickoffs
         * between commands; a title kicking off meanwhile waits on it. */
        nv2a_ack_busy_bits(0);
        xbox_Nv2aRaiseGpuIrq();
        if (WaitForSingleObject(g_pgraph_acked, 2) == WAIT_OBJECT_0)
            return 1;
    }
    EnterCriticalSection(&g_pgraph_cs);
    VirtualProtect(g_pgraph_page, 0x1000, PAGE_READWRITE, &old);
    PG_REG(PGRAPH_INTR_OFF) = 0;
    VirtualProtect(g_pgraph_page, 0x1000, PAGE_READONLY, &old);
    LeaveCriticalSection(&g_pgraph_cs);
    pgraph_intr_settled(0);
    if (InterlockedIncrement(&giveups) <= 3) {
        fprintf(stderr, "  [GPU] trap not serviced in %u ms; cleared\n",
                timeout_ms);
        fflush(stderr);
    }
    return 0;
}
#else
int xbox_Nv2aPgraphTrapOn(void) { g_pgraph_trap_on = 0; return 0; }
int xbox_Nv2aPgraphRaise(uint32_t trapped_addr, uint32_t data)
{
    (void)trapped_addr; (void)data;
    return 0;
}
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
#endif

/* The PFB flush as a trapped register (RECOMP_NV2A_PFB_TRAP, on by default
 * on Windows).
 *
 * Every XDK D3D kickoff sets 0x100410 bit 16 and spins until it clears; the
 * console's flush completes at once. Against plain memory a thread has to
 * clear it, and to answer at once that thread spins a host core for as long
 * as the title runs (nv2a_kick_ack_thread, below). While a flip is held for
 * its vblank the title's KickOff spins on another core besides: at 30 frames
 * a second, two cores busy doing nothing.
 *
 * So the PFB register page (0x100000-0x100FFF) is PAGE_NOACCESS and the
 * title's accesses are emulated against a copy (mmio_decode.h). A write that
 * sets the flush bit completes the flush within the same access, unless a
 * flip is held, which leaves the bit set until the hold ends (how the title
 * feels FLIP_STALL, as before). A read that would find the bit still held
 * waits for the release, bounded, instead of answering at once: the read
 * would answer "busy" all that time, and KickOff does nothing but read again,
 * so it sleeps instead of spinning. A kickoff costs two faults (its write and
 * its first read); the other PFB registers (tiling, configuration) are rarely
 * touched, and nothing on the host writes the page meanwhile
 * (nv2a_ack_busy_bits leaves the flush to the trap). An access the decoder
 * does not cover puts the page back to plain memory and the kick-ack thread
 * takes over. The handler is a vectored one of its own, so the trap does not
 * depend on the game target's handler. */
#define PFB_PAGE            0x100000u
#define PFB_FLUSH_WORD      ((NV2A_ACK_PFB_FLUSH - PFB_PAGE) / 4u)
#define PFB_FLUSH_BIT       0x10000u
enum { PFB_HELD_READ_WAIT_MS = 20 };

static void nv2a_kick_thread_start(void);
static void nv2a_exec_kicked(void);

#if defined(_WIN32)
#include "../platform/mmio_decode.h"

static uint32_t s_pfb_copy[1024];
static void *s_pfb_veh;
static uintptr_t s_pfb_base;        /* the page, trapped or not */
static SRWLOCK s_pfb_lock = SRWLOCK_INIT;
static HANDLE s_pfb_released;       /* manual reset: set while no flush is held */
static int s_pfb_flip_held;         /* under s_pfb_lock */
static volatile LONG s_pfb_faults;

static uint64_t pfb_read(void *dev, uint32_t off, int size)
{
    uint64_t v = 0;

    (void)dev;
    if (off < sizeof s_pfb_copy && size > 0 && size <= 8)
        memcpy(&v, (const char *)s_pfb_copy + off,
               (size_t)(off + (uint32_t)size <= sizeof s_pfb_copy
                        ? size : (int)(sizeof s_pfb_copy - off)));
    return v;
}

static void pfb_write(void *dev, uint32_t off, uint64_t val, int size)
{
    (void)dev;
    if (off < sizeof s_pfb_copy && size > 0 && size <= 8)
        memcpy((char *)s_pfb_copy + off, &val,
               (size_t)(off + (uint32_t)size <= sizeof s_pfb_copy
                        ? size : (int)(sizeof s_pfb_copy - off)));
    if (s_pfb_copy[PFB_FLUSH_WORD] & PFB_FLUSH_BIT) {
        nv2a_exec_kicked();
        if (!s_pfb_flip_held)
            s_pfb_copy[PFB_FLUSH_WORD] &= ~PFB_FLUSH_BIT;  /* flushed */
        else
            ResetEvent(s_pfb_released);
    }
}

/* Back to plain memory, holding s_pfb_lock. */
static void pfb_trap_disarm_locked(void)
{
    DWORD old;
    void *page = s_pfb_page;

    if (!page)
        return;
    VirtualProtect(page, 0x1000, PAGE_READWRITE, &old);
    memcpy(page, s_pfb_copy, sizeof s_pfb_copy);
    s_pfb_page = NULL;
    SetEvent(s_pfb_released);
}

static LONG CALLBACK pfb_veh(PEXCEPTION_POINTERS ep)
{
    ULONG_PTR access;               /* 0 a read, 1 a write, 8 a jump there */
    uintptr_t fault;
    uint32_t off;
    int ok;

    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    /* Not whether the trap is on: another thread may have disarmed it since
     * this access faulted, and the fault is still the trap's. */
    access = ep->ExceptionRecord->ExceptionInformation[0];
    fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
    if (access > 1 || fault < s_pfb_base || fault >= s_pfb_base + 0x1000)
        return EXCEPTION_CONTINUE_SEARCH;
    off = (uint32_t)(fault - s_pfb_base);
    InterlockedIncrement(&s_pfb_faults);
    if (access == 0
            && off / 4u == PFB_FLUSH_WORD
            && (((volatile uint32_t *)s_pfb_copy)[PFB_FLUSH_WORD] & PFB_FLUSH_BIT))
        WaitForSingleObject(s_pfb_released, PFB_HELD_READ_WAIT_MS);
    AcquireSRWLockExclusive(&s_pfb_lock);
    if (!s_pfb_page) {
        /* Disarmed while this access was on its way: run it again against
         * the memory. */
        ReleaseSRWLockExclusive(&s_pfb_lock);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    ok = mmio_emulate(ep->ContextRecord, off, NULL, pfb_read, pfb_write);
    if (!ok)
        pfb_trap_disarm_locked();
    ReleaseSRWLockExclusive(&s_pfb_lock);
    if (!ok) {
        fprintf(stderr, "  [NV2A] PFB trap: an access at +0x%03X the decoder does"
                        " not cover; the kick-ack thread takes over\n", off);
        fflush(stderr);
        nv2a_kick_thread_start();
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* The flip hold's state, when it may have changed: the end of a hold completes
 * the flush it kept. */
static void pfb_trap_hold(int held)
{
    if (!s_pfb_page || held == s_pfb_flip_held)
        return;
    AcquireSRWLockExclusive(&s_pfb_lock);
    s_pfb_flip_held = held;
    if (!held) {
        s_pfb_copy[PFB_FLUSH_WORD] &= ~PFB_FLUSH_BIT;
        SetEvent(s_pfb_released);
    }
    ReleaseSRWLockExclusive(&s_pfb_lock);
}

static int pfb_trap_arm(void)
{
    const char *e = getenv("RECOMP_NV2A_PFB_TRAP");
    char *page;
    DWORD old;

    if ((e && e[0] == '0') || !g_nv2a_memory)
        return 0;
    page = (char *)g_nv2a_memory + PFB_PAGE;
    if (!s_pfb_released
            && !(s_pfb_released = CreateEventW(NULL, TRUE, TRUE, NULL)))
        return 0;
    memcpy(s_pfb_copy, page, sizeof s_pfb_copy);
    s_pfb_copy[PFB_FLUSH_WORD] &= ~PFB_FLUSH_BIT;
    s_pfb_flip_held = 0;
    s_pfb_base = (uintptr_t)page;
    if (!s_pfb_veh && !(s_pfb_veh = AddVectoredExceptionHandler(1, pfb_veh)))
        return 0;
    s_pfb_page = page;
    if (!VirtualProtect(page, 0x1000, PAGE_NOACCESS, &old)) {
        s_pfb_page = NULL;
        return 0;
    }
    return 1;
}

static void pfb_trap_disarm(void)
{
    AcquireSRWLockExclusive(&s_pfb_lock);
    pfb_trap_disarm_locked();
    ReleaseSRWLockExclusive(&s_pfb_lock);
    if (s_pfb_veh) {
        RemoveVectoredExceptionHandler(s_pfb_veh);
        s_pfb_veh = NULL;
    }
}

long xbox_Nv2aPfbTrapFaults(void)
{
    return s_pfb_page ? InterlockedCompareExchange(&s_pfb_faults, 0, 0) : -1;
}
#else
static void pfb_trap_hold(int held) { (void)held; }
static int pfb_trap_arm(void) { return 0; }
static void pfb_trap_disarm(void) {}
long xbox_Nv2aPfbTrapFaults(void) { return -1; }
#endif

/* XDK D3D's kickoff flush (set 0x100410 bit 16, spin until it clears) as one
 * call, for a title that replaces the idiom. With the PFB page trapped it is
 * the handshake the trap answers, without the trap's three access faults: the
 * flush completes at once and wakes the executor, unless a flip is held, when
 * it waits for the release as a held read does. Untrapped, it is the idiom
 * itself against the register, which the kick-ack thread answers. spin_va
 * names the title's spin loop for the guest CPU's preemption. */
void xbox_Nv2aPfbFlush(uint32_t spin_va)
{
    volatile uint32_t *r;

#if defined(_WIN32)
    if (s_pfb_page) {
        int armed;

        AcquireSRWLockExclusive(&s_pfb_lock);
        armed = s_pfb_page != NULL;
        if (armed) {
            s_pfb_copy[PFB_FLUSH_WORD] |= PFB_FLUSH_BIT;
            nv2a_exec_kicked();
            if (!s_pfb_flip_held)
                s_pfb_copy[PFB_FLUSH_WORD] &= ~PFB_FLUSH_BIT;   /* flushed */
            else
                ResetEvent(s_pfb_released);
        }
        ReleaseSRWLockExclusive(&s_pfb_lock);
        if (armed) {
            while ((((volatile uint32_t *)s_pfb_copy)[PFB_FLUSH_WORD] & PFB_FLUSH_BIT)
                   && s_pfb_page)
                WaitForSingleObject(s_pfb_released, PFB_HELD_READ_WAIT_MS);
            if (s_pfb_page)
                return;
            /* disarmed meanwhile: the page is plain memory again, below */
        }
    }
#endif
    r = xbox_Nv2aRegPtr(NV2A_ACK_PFB_FLUSH);
    if (!r)
        return;
#if defined(_WIN32)
    InterlockedOr((volatile LONG *)r, (LONG)PFB_FLUSH_BIT);
#else
    __atomic_fetch_or(r, PFB_FLUSH_BIT, __ATOMIC_SEQ_CST);
#endif
    while (*r & PFB_FLUSH_BIT) {
        if (*(volatile int32_t *)&g_xbox_guest_cpu_preempt)
            xbox_GuestCpuPreempt(spin_va);
#if defined(_WIN32)
        YieldProcessor();
#endif
    }
}

/* Between passes of the executor thread.
 *
 * It used to Sleep(0), which gives the core to nobody unless another thread
 * is ready on it: a whole host core polled DMA_PUT for as long as the title
 * ran. With the PFB page trapped every submission announces itself -- XDK
 * D3D's KickOff flushes before it writes DMA_PUT -- so an idle pass waits on
 * an event instead, set by that flush and by every vblank (a held flip ends
 * at one). The wait is bounded at 1 ms, because the pass also keeps
 * plain-memory registers and KeTickCount moving and covers a title that
 * writes DMA_PUT without the flush. The bound is xbox_HostWaitEventNs's: a
 * plain wait's timeout lasts up to 15.6 ms unless something in the process
 * asked for the 1 ms tick, as the paced vblank does. A woken pass
 * after a flush gives the DMA_PUT write that follows within a few
 * instructions a moment to land. A pass that executed something goes round
 * again at once, as before; without the trap nothing announces anything and
 * the old poll stays. */
static HANDLE s_exec_wake;          /* auto reset */
static volatile LONG s_exec_kicked;
static uint32_t s_exec_last_put;    /* DMA_PUT as the last pass executed it */
enum { EXEC_IDLE_WAIT_NS = 1000000, EXEC_KICK_PUT_WAIT_NS = 200000 };

void xbox_Nv2aExecWake(void)
{
    if (s_exec_wake)
        SetEvent(s_exec_wake);
}

static void nv2a_exec_kicked(void)
{
    if (s_exec_wake) {
        InterlockedExchange(&s_exec_kicked, 1);
        SetEvent(s_exec_wake);
    }
}

/* For the [EXEC-IDLE] line (xbox_FaultCensusReport): how the executor
 * thread spent its idle passes. Written by that thread only. */
static volatile LONG64 s_ei_yields, s_ei_waits, s_ei_timeouts, s_ei_kicks,
                       s_ei_spin_ns, s_ei_spin_max_ns, s_ei_spin_gaveup;

/* 1 when the event ended the wait, 0 when its bound did. */
static int nv2a_exec_wait(void)
{
#if defined(_WIN32)
    return xbox_HostWaitEventNs(s_exec_wake, EXEC_IDLE_WAIT_NS);
#else
    return WaitForSingleObject(s_exec_wake, EXEC_IDLE_WAIT_NS / 1000000) == WAIT_OBJECT_0;
#endif
}

static void nv2a_exec_idle(volatile uint32_t *regs, int worked, int held)
{
    volatile uint32_t *put = (volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
    uint64_t t0, dt;

    if (worked || !s_pfb_page || (!held && *put != s_exec_last_put)) {
        s_ei_yields++;
        Sleep(0);
        return;
    }
    if (!s_exec_wake && !(s_exec_wake = CreateEventW(NULL, FALSE, FALSE, NULL))) {
        Sleep(0);
        return;
    }
    s_ei_waits++;
    if (!nv2a_exec_wait()) {
        s_ei_timeouts++;
        return;
    }
    if (!InterlockedExchange(&s_exec_kicked, 0) || held)
        return;
    s_ei_kicks++;
    if (!xbox_HostSpinAllowed()) {
        /* Few cores: the guest thread that writes DMA_PUT needs this one. */
        SwitchToThread();
        return;
    }
    t0 = xbox_HostNowNs();
    {
        /* The clock every 64 pauses, not every one: a read on each turn
         * was ~3% of this thread in a race. */
        unsigned spin = 0;
        while (*put == s_exec_last_put) {
            YieldProcessor();
            if ((++spin & 63) == 0 && xbox_HostNowNs() - t0 >= EXEC_KICK_PUT_WAIT_NS) {
                s_ei_spin_gaveup++;
                break;
            }
        }
    }
    dt = xbox_HostNowNs() - t0;
    s_ei_spin_ns += (LONG64)dt;
    if ((LONG64)dt > s_ei_spin_max_ns)
        s_ei_spin_max_ns = (LONG64)dt;
}

/* The flip hold as it is now, told to whichever answers the title's flush: the
 * trap or the kick-ack thread. */
static int nv2a_flip_hold_tell(void)
{
    extern int nv2a_pb_exec_flip_poll(void);
    int held = nv2a_pb_exec_flip_poll();

    InterlockedExchange(&g_nv2a_flip_held, held);
    pfb_trap_hold(held);
    return held;
}

static DWORD WINAPI nv2a_ack_thread(LPVOID param)
{
    host_thread_name(GetCurrentThread(), L"nv2a-exec");
    volatile uint32_t *regs = (volatile uint32_t *)param;
    unsigned settings_seen = g_recomp_settings_number;
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        int worked = 0;
        if (recomp_settings_new(&settings_seen)) {
            /* This thread is the executor; the rest takes longer. */
            extern void nv2a_pb_exec_settings_changed(void);
            nv2a_pb_exec_settings_changed();
            xbox_DiagnosticsFollowSettings();
        }
        /* A flip held for its vblank (nv2a_flip_hold.h): this pass walks
         * nothing, leaves DMA_GET where it is and acknowledges no PFB flush,
         * which is how the title feels the console's FLIP_STALL. Nothing is
         * locked while it waits; the release depends only on the vblank
         * count and the clock.
         *
         * The hold is per submitted segment: the walk that arms it finishes
         * its segment and sets GET to PUT, and the next segment waits. A
         * D3D present kicks off right after its stall, so the stall ends
         * its segment and the two are the same; a segment carrying two
         * flips paces only the last. */
        int flip_held = nv2a_flip_hold_tell();
        nv2a_ack_busy_bits(flip_held);
        for (size_t i = 0; i < sizeof(NV2A_IDLE) / sizeof(NV2A_IDLE[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_IDLE[i].offset);
            if ((*r & NV2A_IDLE[i].idle_mask) != NV2A_IDLE[i].idle_mask) {
                *r |= NV2A_IDLE[i].idle_mask;
            }
        }
        /* DMA_GET used to be set to DMA_PUT here, at the top of the tick,
         * before the scan below had executed anything.
         *
         * GET is what tells the title how far the GPU has consumed, and D3D
         * waits on it before reusing the ring. Reporting "all consumed"
         * while the commands were still unread gave the title permission to
         * overwrite them, and it took it: the executor then read whatever
         * part of the segment had survived, so each pass drew a different
         * subset of the frame. It looks like unstable geometry and is a
         * lost-command race.
         *
         * The advance now happens after the scan, further down, which is
         * also the only ordering that gives the title real back-pressure. */
        fence_mirrors_tick();
        dsp_ack_tick();
        poke_tick();
        counter_mirrors_tick();
        frame_counters_tick();
        framebuffer_probe_tick();

        /* Which framebuffer the display would be scanning out.
         *
         * PCRTC_START holds the address the CRTC reads pixels from, so
         * whatever the title last set there is the frame it believes is on
         * screen. Nothing here scans out, so this is the one place that says
         * whether the guest is producing an image at all -- and where it is.
         * Gated, because it is a bring-up question, not a runtime one. */
        /* Not gated on the trace flag: nv2a_pb_scan is what drives the
         * executor, and it already returns unless RECOMP_PB_SCAN or
         * RECOMP_PB_EXEC asked for it. Gating the call as well meant
         * RECOMP_PB_EXEC on its own did nothing at all, and the executor
         * only ran when someone happened to also be tracing. */
        {
            /* Is the title submitting GPU work at all? PUT is where the
             * title's pushbuffer writer has got to; if it never moves, nothing
             * is being drawn and the missing piece is upstream of the GPU. */
            static DWORD  last_put_ms;
            static uint32_t last_put;
            static uint32_t get_written = 0xFFFFFFFFu;  /* GET as we last left it */
            DWORD now_ms = GetTickCount();
            /* Before PUT is read: what the title submitted before it asked is
             * executed when these are answered, below. */
            uint32_t reads = nv2a_cpu_read_pending();
            uint32_t put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
            if (!flip_held
                    && (put != last_put || (now_ms - last_put_ms) > 2000)) {
                extern double g_nv2a_pb_busy_ms;
                LARGE_INTEGER busy0, busy1, busyf;
                const int timed = recomp_log_on(RECOMP_LOG_GRAPHICS);
                if (timed)
                    QueryPerformanceCounter(&busy0);
                worked = 1;
                nv2a_cpu_read_pass();
                /* Survey the segment the title just submitted, once. */
                {
                    extern void nv2a_pb_scan(uint32_t);
                    extern void nv2a_pb_scan_report(void);
                    static DWORD last_report;

                    /* DMA_PUT holds a PHYSICAL address -- Xbox D3D writes
                     * `VA & 0x0FFFFFFF` and reads the GPU's position back as
                     * `GET | 0x80000000`. nv2a_pb_scan reads guest VAs, so
                     * handing it the raw register value pointed it at low
                     * memory: for the Xbox Dashboard, whose pushbuffer is at
                     * 0x80001000, PUT reads 0x1000 and the survey walked the
                     * fake TIB. It reported a plausible-looking inventory of
                     * nothing, which is worse than reporting none -- the
                     * conclusion drawn was "the title submits no methods"
                     * while it was submitting them the whole time.
                     *
                     * The contiguous window IS the physical-address view, so
                     * OR-ing its base is the documented round trip, not a
                     * guess. */
                    extern void nv2a_pb_resync(uint32_t);
                    extern int  nv2a_pb_dma_walk(void);
                    extern void nv2a_pb_scan_segment(uint32_t, uint32_t);

                    if (nv2a_pb_dma_walk()) {
                        uint32_t get_now = *(volatile uint32_t *)
                                           ((char *)regs + NV2A_USER_DMA_GET);
                        /* GET is ours to advance; if it is not what we last
                         * wrote, the title reset the ring. The first time, it
                         * is where D3D started the ring: walking from there
                         * rather than from the first PUT keeps the one-time
                         * device state (depth function, and so on) sent
                         * before it. */
                        if (get_written == 0xFFFFFFFFu || get_now != get_written)
                            nv2a_pb_resync(get_now);
                        if (put != last_put)
                            nv2a_pb_scan(put);
                    } else {
                        /* The segment scan, the default: the bytes between
                         * the previous PUT and this one. The pushbuffer is a
                         * ring, so PUT coming back below where it was is a
                         * wrap, not a rewind: the scan follows the JUMP the
                         * title left at the wrap. Without one, the ring is
                         * taken to start at the lowest PUT seen. */
                        static uint32_t put_lo;
                        extern int nv2a_pb_scan_wrap(uint32_t, uint32_t);
                        if (!put_lo || put < put_lo) put_lo = put;
                        if (last_put && put > last_put) {
                            nv2a_pb_scan_segment(XBOX_CONTIG_BASE | (last_put & 0x0FFFFFFFu),
                                                 XBOX_CONTIG_BASE | (put      & 0x0FFFFFFFu));
                        } else if (last_put && put < last_put
                                   && !nv2a_pb_scan_wrap(
                                          XBOX_CONTIG_BASE | (last_put & 0x0FFFFFFFu),
                                          XBOX_CONTIG_BASE | (put      & 0x0FFFFFFFu))
                                   && put > put_lo) {
                            nv2a_pb_scan_segment(XBOX_CONTIG_BASE | (put_lo & 0x0FFFFFFFu),
                                                 XBOX_CONTIG_BASE | (put    & 0x0FFFFFFFu));
                        }
                    }
                    /* Periodic, because what the title submits at init is not
                     * what it submits once it is drawing a menu, and the
                     * question the survey answers is about the latter. */
                    /* RECOMP_PB_REPORT_MS shortens it: the report is also
                     * when RECOMP_FB_DUMP writes a frame, and stepping a
                     * scripted pad through a menu needs a picture per
                     * press rather than one every ten seconds. */
                    static long report_ms = -1;
                    if (report_ms < 0) {
                        const char *e = getenv("RECOMP_PB_REPORT_MS");
                        report_ms = e ? atol(e) : 10000;
                        if (report_ms < 100) report_ms = 100;
                    }
                    if (s_nv2a_trace && now_ms - last_report > (uint64_t)report_ms) {
                        last_report = now_ms;
                        nv2a_pb_scan_report();
                    }
                }
                if (timed) {
                    QueryPerformanceCounter(&busy1);
                    QueryPerformanceFrequency(&busyf);
                    g_nv2a_pb_busy_ms += (double)(busy1.QuadPart - busy0.QuadPart) * 1000.0
                                         / (double)busyf.QuadPart;
                }
                /* A flip this walk held has to be known before the title sees
                 * GET move and kicks off again. */
                nv2a_flip_hold_tell();
                /* Consumed, now that it has actually been executed. */
                {
                    volatile uint32_t *get =
                        (volatile uint32_t *)((char *)regs
                                              + NV2A_USER_DMA_GET);
                    *get = put;
                    get_written = put;
                }
                last_put = put; last_put_ms = now_ms;
                s_exec_last_put = put;
                /* GET as well as PUT. A title that stops submitting has either
                 * finished or is spinning on the GPU catching up, and only GET
                 * tells those apart -- D3D waits for GET to reach PUT before it
                 * reuses the buffer, so GET stuck behind PUT is the shape of a
                 * pushbuffer-full hang. Also show the same pair as the Xbox
                 * Dashboard reads them: its D3D holds a register-block pointer
                 * in its device struct rather than assuming 0xFD800000, and
                 * mirroring the wrong block leaves it spinning on a GET that
                 * never moves. */
                if (s_nv2a_trace_kicks) {
                    uint32_t g = *(volatile uint32_t *)
                                 ((char *)regs + NV2A_USER_DMA_GET);
                    fprintf(stderr, "  [NV2A] DMA_PUT = 0x%08X  DMA_GET = "
                            "0x%08X%s\n", put, g,
                            g == put ? "" : "  (GPU behind)");
                    fflush(stderr);
                }
            }
            if (reads && !flip_held) {
                nv2a_cpu_read_serve(reads);
                worked = 1;
            }
        }
        if (s_nv2a_trace) {
            static uint32_t last_start = 0xFFFFFFFFu;
            uint32_t start = *(volatile uint32_t *)((char *)regs + 0x600800);
            if (start != last_start) {
                last_start = start;
                fprintf(stderr, "  [NV2A] PCRTC_START = 0x%08X\n", start);
                fflush(stderr);
            }
        }

        if (g_mcpx_regs && !g_apu_mmio_trapped) {
            for (size_t i = 0; i < sizeof(MCPX_COUNTERS) / sizeof(MCPX_COUNTERS[0]); i++) {
                volatile uint32_t *c =
                    (volatile uint32_t *)((char *)g_mcpx_regs + MCPX_COUNTERS[i]);
                *c += 1;
            }
        }

        /* Advance KeTickCount. It was written once at init and left frozen,
         * which silently breaks every timeout that polls it: Halo's DHCP setup
         * waits on a tick deadline that never arrives and spins forever bringing
         * up XNet. A live clock is also just the truth -- KeTickCount ticks on
         * hardware whether or not anyone is asleep. GetTickCount() shares the
         * millisecond unit, so the rate matches. */
        *(volatile uint32_t *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT)
                               + g_memory_offset) = GetTickCount();

        nv2a_exec_idle(regs, worked, flip_held);
    }
    return 0;
}

/* The PFB write-buffer flush (0x100410 bit 16) every XDK D3D kickoff sets
 * and spins on. On the console it completes in a moment, whatever the GPU is
 * executing; answered from the ack thread (and every 16 commands of the walk)
 * a kickoff still waited for the executor, and the title and the executor ran
 * one after the other instead of side by side. This thread answers it as soon
 * as it is set, except while a flip is held for its vblank (the hold is how
 * the title feels FLIP_STALL). It spins on its own core with a pause, so it
 * runs only where the PFB page is not trapped (pfb_trap_arm above: off with
 * RECOMP_NV2A_PFB_TRAP=0, or not on this host). RECOMP_NV2A_KICK_ACK=0
 * leaves it to the ack thread as before. */

static DWORD WINAPI nv2a_kick_ack_thread(LPVOID param)
{
    host_thread_name(GetCurrentThread(), L"nv2a-kick-ack");
    volatile LONG *pfb = (volatile LONG *)((char *)param + NV2A_ACK_PFB_FLUSH);
    unsigned idle = 0;

    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        if ((*pfb & 0x10000) && !g_nv2a_flip_held) {
            InterlockedAnd(pfb, ~0x10000L);
            idle = 0;
            continue;
        }
        YieldProcessor();
        /* Long quiet (a menu, a load): give the core back now and then. */
        if (++idle > 200000u) {
            idle = 0;
            Sleep(0);
        }
    }
    return 0;
}

static void nv2a_kick_thread_start(void)
{
    const char *e = getenv("RECOMP_NV2A_KICK_ACK");

    if (!(e && e[0] == '0') && g_nv2a_memory && !g_nv2a_kick_thread) {
        g_nv2a_kick_thread = CreateThread(NULL, 0, nv2a_kick_ack_thread,
                                          g_nv2a_memory, 0, NULL);
        if (g_nv2a_kick_thread)
            fprintf(stderr, "  NV2A kickoff flush answered at once (own thread)\n");
    }
}

static void xbox_Nv2aAckStart(void)
{
    dsp_ack_init();
    poke_init();
    nv2a_cpu_read_init();
    g_nv2a_ack_stop = 0;
    if (pfb_trap_arm())
        fprintf(stderr, "  NV2A kickoff flush answered at once (PFB page trapped)\n");
    else
        nv2a_kick_thread_start();
    g_nv2a_ack_thread = CreateThread(NULL, 0, nv2a_ack_thread,
                                     g_nv2a_memory, 0, NULL);
    if (g_nv2a_ack_thread) {
        fprintf(stderr, "  NV2A busy-bit ack: %zu register(s) acknowledged\n",
                sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]));
    }
}

/* Separate allocation for Xbox kernel address space (0x80010000+).
 * Some RenderWare code reads the kernel PE header to detect features. */
static void *g_kernel_memory = NULL;

/* Global offset accessible by recompiled code (via recomp_types.h) */
ptrdiff_t g_xbox_mem_offset = 0;

/* Bounds of the title's executable sections, from its own XBE section table.
 *
 * RECOMP_ICALL uses these to decide whether an indirect-call target is code
 * before dispatching it. This used to be a hardcoded "0x00400000..0xFE000000 is
 * not code" test, which is true for Burnout 3 -- its .text ends at 0x002CC200,
 * so everything above 0x400000 really is data -- and false for any title with
 * more code than that. Half-Life 2's .text runs to 0x005F4A6C, so the constant
 * silently discarded every indirect call into the top two thirds of the game,
 * including the one that enters its main. No log, no crash: eax = 0 and carry
 * on, which looks exactly like a function that returned early.
 *
 * Zero until the layout is initialised, which the macro treats as "allow" so
 * nothing breaks before the title is loaded. */
uint32_t g_xbox_image_lo = 0;
uint32_t g_xbox_image_hi = 0;

/* Toolkit region placement (xbox_memory_layout.h). The initial values are the
 * small-image layout; xbox_MemoryLayoutInit recomputes them from the image. */
uint32_t g_xbox_region_base = XBOX_REGION_MIN;
uint32_t g_xbox_stack_base  = XBOX_REGION_MIN + XBOX_REGION_STACK_OFF;
uint32_t g_xbox_stack_size  = 8u * 1024 * 1024;
uint32_t g_xbox_code_lo = 0;
uint32_t g_xbox_code_hi = 0;

/* Global registers for recompiled code (via recomp_types.h) */
/* Each guest thread's TIB. The first thread uses the one the loader built;
 * a spawned thread gets its own from xbox_AllocThreadTib(). */
RECOMP_TLS uint32_t g_fs_base = XBOX_TIB_MAIN;

/* The shape of the TLS block the loader built, so a new thread can be
 * given one just like it: where the initialised image data starts, how
 * big the block is, and how big the per-thread structure slot 0 points
 * at is. Zero total means the image had no TLS directory. */
static uint32_t g_tls_template_va, g_tls_total, g_tls_thread_size = 64;

RECOMP_TLS uint32_t g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
RECOMP_TLS uint32_t g_ebx = 0, g_esi = 0, g_edi = 0;

#ifdef RECOMP_ABI_CHECK
/* Report a lifted function that returned without restoring ebx/esi/edi.
 *
 * Those are callee-saved on x86, and the recompiler keeps them in globals, so
 * a function whose epilogue was never lifted corrupts its caller rather than
 * itself -- an error with no crash and no message, just less work silently
 * done. Ranked by hit count so the routine breaking a hot loop stands out from
 * the one-offs; -DRECOMP_ABI_CHECK only, since it costs three compares on
 * every indirect call.
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;

void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0)
{
    enum { SLOTS = 32 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
        fprintf(stderr, "[ABI] sub_%08X:%s%s%s%s\n"
                        "      ebx %08X->%08X esi %08X->%08X"
                        " edi %08X->%08X esp %08X->%08X\n",
                va,
                g_ebx != ebx0 ? " ebx" : "",
                g_esi != esi0 ? " esi" : "",
                g_edi != edi0 ? " edi" : "",
                g_esp < esp0 + 4 ? " esp(epilogue never ran)" : "",
                ebx0, g_ebx, esi0, g_esi, edi0, g_edi, esp0, g_esp);
        /* esp coming back too HIGH means some callee popped arguments that
         * were never pushed -- a convention mismatch the one-sided invariant
         * above cannot see. The most recent indirect targets are the usual
         * suspects, so name them. */
        {
            int t;
            fprintf(stderr, "      esp delta %+d, recent icall targets:",
                    (int)(g_esp - esp0));
            for (t = 4; t >= 1; t--)
                fprintf(stderr, " %08X",
                        g_icall_trace[(g_icall_trace_idx - t) & 15]);
            fputc('\n', stderr);
        }
        fflush(stderr);
    }
    hits[i]++;
}
#endif

/* SEH frame pointer bridge (see recomp_types.h for explanation) */
RECOMP_TLS uint32_t g_seh_ebp = 0;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top = 0;

/* Set once at startup. The generated code reads it at the ret of every
 * --force-return function, so it has to be cheap and it has to default to
 * off: a build carrying forced functions behaves normally until the
 * variable is set. */
int g_force_return = 0;
/* x87 control and status. The reset default masks every exception and
 * rounds to nearest, which is what the CRT expects before _control87. */
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80u;
RECOMP_TLS int g_fp_cmp = 0;
RECOMP_TLS uint16_t g_fp_cc = 0x4000;

/* Defined below, with the other guest registers. */
extern RECOMP_TLS uint32_t g_ebp;
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi;

/* ---- non-local jumps ---------------------------------------------------
 *
 * The native half of the guest's setjmp/longjmp. See recomp_types.h for why a
 * guest-only longjmp is not enough; in short, the recompiled frames are C
 * frames and something has to unwind them.
 *
 * Per thread, keyed by the guest buffer's address and the esp the guest's
 * setjmp saves in it. The address alone does not name the frame: a title may
 * copy a buffer away, arm the same one again deeper in the stack, and copy the
 * first contents back when it returns (a task scheduler that runs inside its
 * own tasks). The guest's next longjmp then means the outer frame, and the
 * native buffer has to be that frame's, not the last one armed.
 *
 * Buffers nest, so jumping to an outer one discards every inner entry --
 * those frames are gone.
 */
#define RECOMP_JMPBUF_SLOTS 32

typedef struct {
    uint32_t buf_va;
    uint32_t esp;                   /* as the guest's setjmp stores it */
    jmp_buf  native;
} recomp_jmp_slot;

static RECOMP_TLS recomp_jmp_slot s_jmp[RECOMP_JMPBUF_SLOTS];
static RECOMP_TLS int             s_jmp_used;

jmp_buf *recomp_setjmp_slot(uint32_t buf_va)
{
    /* Called with the arguments pushed; the call then pushes its return
     * address, and setjmp saves the esp that points at it. */
    uint32_t esp = g_esp - 4;
    int i, n = 0;

    for (i = 0; i < s_jmp_used; i++)
        if (s_jmp[i].buf_va == buf_va && s_jmp[i].esp == esp)
            return &s_jmp[i].native;      /* the same frame, re-armed */
    if (s_jmp_used >= RECOMP_JMPBUF_SLOTS) {
        /* Entries of this buffer below esp belong to frames that returned. */
        for (i = 0; i < s_jmp_used; i++) {
            if (s_jmp[i].buf_va == buf_va && s_jmp[i].esp < esp)
                continue;
            if (n != i)
                s_jmp[n] = s_jmp[i];
            n++;
        }
        s_jmp_used = n < RECOMP_JMPBUF_SLOTS ? n
                   : RECOMP_JMPBUF_SLOTS - 1;   /* give up the newest */
    }
    s_jmp[s_jmp_used].buf_va = buf_va;
    s_jmp[s_jmp_used].esp = esp;
    return &s_jmp[s_jmp_used++].native;
}

int recomp_guest_longjmp(uint32_t buf_va, uint32_t value)
{
    const uint8_t *mem = (const uint8_t *)g_xbox_mem_offset;
    int i;

    for (i = s_jmp_used - 1; i >= 0; i--) {
        if (s_jmp[i].buf_va != buf_va
            || s_jmp[i].esp != *(const uint32_t *)(mem + buf_va + 0x10))
            continue;

        /* The callee-saved registers and the stack, exactly as the CRT's
         * longjmp restores them: esp is the setjmp-time esp plus the return
         * address that setjmp's own ret would have popped. */
        g_ebx = *(const uint32_t *)(mem + buf_va + 0x04);
        g_edi = *(const uint32_t *)(mem + buf_va + 0x08);
        g_esi = *(const uint32_t *)(mem + buf_va + 0x0C);
        g_esp = *(const uint32_t *)(mem + buf_va + 0x10) + 4;

        /* ebp is a C local in every translated function, and a local modified
         * after setjmp is indeterminate once longjmp lands. Hand the resumed
         * frame its saved value back through the globals it already reads. */
        g_seh_ebp = *(const uint32_t *)(mem + buf_va + 0x00);
        g_ebp     = g_seh_ebp;

        s_jmp_used = i + 1;   /* the inner buffers died with their frames */
        longjmp(s_jmp[i].native, value ? (int)value : 1);
    }
    return 0;
}

/* Watchdog: dump the guest call stack if the title stops making progress.
 *
 * A hang gives nothing to work from -- no crash, no last log line, no native
 * stack that means anything, because the guest frames live in guest memory and
 * the native one only shows whichever translated function is spinning. Sampling
 * the guest stack from a second thread is the one view that says where the
 * title actually is. Same GS format the crash handler uses, so tools/
 * stackwalk.py reads either.
 *
 * Off unless RECOMP_WATCHDOG_SECS is set, so it costs a getenv in normal runs.
 */
/* Defined below, after the watchdog. */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

static uint32_t *s_watchdog_esp;
/* The other guest registers are thread-local too, so the watchdog has to be
 * handed the guest thread's copies rather than reading its own -- which are
 * always zero, and read as "every register is null" at exactly the moment the
 * registers are the thing being asked about. */
static uint32_t *s_watchdog_regs[6];
static unsigned  s_watchdog_secs;

/* Can RECOMP_PEEK dereference this guest address?
 *
 * It used to accept only the first 64 MB, which reads as "RAM" but is not the
 * question -- every window this file maps is mapped at va + g_memory_offset,
 * so the register apertures are just as dereferenceable as RAM is. Rejecting
 * them silently printed nothing for an address that was perfectly readable,
 * and a hang spinning on a GPU register is exactly the case where the value
 * that matters lives at 0xFD......  Peeking one is how the busy-wait in
 * DDS9's pushbuffer reserve was pinned to a DMA pointer rather than a flag.
 *
 * Every window is checked against its own pointer, because they are mapped
 * independently and any of them can be absent for this run. The 4 is the
 * width of the read below: an address one or two bytes short of the end is
 * inside the window and still faults. */
static int peek_readable(uint32_t va)
{
    struct { const void *mapped; uint32_t base; uint64_t size; } win[] = {
        { g_memory_ready ? (const void *)&g_memory_ready : NULL,
                           XBOX_BASE_ADDRESS, (uint64_t)g_memory_size },
        { g_contig_memory, XBOX_CONTIG_BASE,  XBOX_CONTIG_SIZE },
        { g_nv2a_memory,   XBOX_NV2A_BASE,    XBOX_NV2A_SIZE },
        { g_mcpx_memory,   XBOX_MCPX_BASE,    XBOX_MCPX_SIZE },
        { g_flash_memory,  XBOX_FLASH_BASE,   XBOX_FLASH_SIZE },
    };
    size_t i;

    for (i = 0; i < sizeof(win) / sizeof(win[0]); i++) {
        if (!win[i].mapped || !win[i].size)
            continue;
        if (va >= win[i].base
                && (uint64_t)va + 4 <= (uint64_t)win[i].base + win[i].size)
            return 1;
    }
    return 0;
}

/* ---- RECOMP_WATCH: name the guest code that changes a guest dword -------
 *
 * A peek says a value changed between two samples. It does not say who
 * changed it, and for a value produced deep inside a middleware layer that
 * is the only question that matters -- reading the lifted C outwards from
 * the write is guesswork, and reading it inwards from the caller is worse.
 *
 * Same mechanism as the AC'97 trap above: make the page read-only, catch the
 * write, single-step it, then report. What it adds is the guest call chain,
 * scanned off the guest stack the way the watchdog does, which turns "the
 * mask became 4" into a list of addresses to go and read.
 *
 * Off unless RECOMP_WATCH is set. Costs a page fault per write to that page,
 * so it is a bring-up tool and says so.
 */
static uint32_t g_watch_va;
static void    *g_watch_page;
static uint32_t g_watch_last;
static void    *g_watch_veh;
static RECOMP_TLS int s_watch_stepping;
static RECOMP_TLS void *s_watch_pc;   /* host instruction that wrote */

#if defined(_WIN32)
/* The lifted function that wrote, by name. The guest return addresses on the
 * guest stack are a lead; the host instruction pointer at the fault is a fact,
 * and the build's PDB names it (sub_XXXXXXXX is the guest address). dbghelp is
 * loaded on first use, so only a watched run pays for it. */
typedef struct { ULONG SizeOfStruct, TypeIndex; ULONG64 Reserved[2]; ULONG Index, Size;
                 ULONG64 ModBase; ULONG Flags; ULONG64 Value, Address;
                 ULONG Register, Scope, Tag, NameLen, MaxNameLen; CHAR Name[1]; } WatchSym;
static void watch_name_pc(void *pc)
{
    static BOOL (WINAPI *from_addr)(HANDLE, ULONG64, ULONG64 *, WatchSym *);
    static int tried;
    union { WatchSym s; char raw[sizeof(WatchSym) + 256]; } u;
    ULONG64 disp = 0;

    if (!tried) {
        HMODULE h = LoadLibraryA("dbghelp.dll");
        BOOL (WINAPI *init)(HANDLE, PCSTR, BOOL) = NULL;
        tried = 1;
        if (h) {
            init = (BOOL (WINAPI *)(HANDLE, PCSTR, BOOL))GetProcAddress(h, "SymInitialize");
            from_addr = (BOOL (WINAPI *)(HANDLE, ULONG64, ULONG64 *, WatchSym *))
                        GetProcAddress(h, "SymFromAddr");
        }
        if (!init || !init(GetCurrentProcess(), NULL, TRUE))
            from_addr = NULL;
    }
    memset(&u, 0, sizeof u);
    u.s.SizeOfStruct = sizeof(WatchSym);
    u.s.MaxNameLen = 255;
    if (from_addr && from_addr(GetCurrentProcess(), (ULONG64)(uintptr_t)pc, &disp, &u.s))
        fprintf(stderr, "         by %s+0x%llX\n", u.s.Name, (unsigned long long)disp);
    else    /* no PDB: the image offset, for the linker map */
        fprintf(stderr, "         by host %p (image+0x%llX)\n", pc,
                (unsigned long long)((uintptr_t)pc - (uintptr_t)GetModuleHandleA(NULL)));
}
#endif

/* A plausible guest code address: inside the image's executable sections,
 * as recorded from the section headers at load. */
static int watch_is_code(uint32_t va)
{
    return va >= g_xbox_code_lo && va < g_xbox_code_hi;
}

static void watch_report(void)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t now = *(const uint32_t *)(mem + g_watch_va);
    uint32_t esp = g_esp, i, shown = 0;

    if (now == g_watch_last)
        return;
    fprintf(stderr, "[WATCH] [%08X] %08X -> %08X  (esp=%08X)\n",
            g_watch_va, g_watch_last, now, esp);
    g_watch_last = now;
#if defined(_WIN32)
    watch_name_pc(s_watch_pc);
#endif

    /* Return addresses the recompiled code pushed, innermost first. Values
     * that merely look like code get printed too -- the chain is a lead, not
     * a proof, and saying so is cheaper than a stack walk that cannot be
     * done without frame information the lift does not keep. */
    for (i = 0; esp && i < 256u && shown < 12u; i++) {
        uint32_t slot = esp + i * 4u;
        uint32_t v;
        if (!peek_readable(slot))
            break;
        v = *(const uint32_t *)(mem + slot);
        if (watch_is_code(v)) {
            fprintf(stderr, "         [esp+%-4u] %08X\n", i * 4u, v);
            shown++;
        }
    }

    /* RECOMP_WATCH_RAW also prints the frame unfiltered. The filtered chain
     * answers "who wrote this"; the raw frame answers "to what object", which
     * is the next question every time -- saved registers and pointer
     * arguments live there and look nothing like code. */
    if (getenv("RECOMP_WATCH_RAW")) {
        for (i = 0; esp && i < 24u; i++) {
            uint32_t slot = esp + i * 4u;
            if (!peek_readable(slot))
                break;
            fprintf(stderr, "         raw[esp+%-4u] %08X\n", i * 4u,
                    *(const uint32_t *)(mem + slot));
        }
    }
    fflush(stderr);
}

static LONG CALLBACK watch_veh(PEXCEPTION_POINTERS ep)
{
#if defined(_WIN32)
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_watch_page)
        return EXCEPTION_CONTINUE_SEARCH;

    if (code == EXCEPTION_SINGLE_STEP && s_watch_stepping) {
        s_watch_stepping = 0;
        watch_report();
        VirtualProtect(g_watch_page, 4096, PAGE_READONLY, &old);
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if (fault >= (uintptr_t)g_watch_page
                && fault < (uintptr_t)g_watch_page + 4096) {
            if (!VirtualProtect(g_watch_page, 4096, PAGE_READWRITE, &old))
                return EXCEPTION_CONTINUE_SEARCH;
            s_watch_stepping = 1;
            s_watch_pc = ep->ExceptionRecord->ExceptionAddress;
            ep->ContextRecord->EFlags |= 0x100u;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
#else
    /* The non-Windows VEH shim never fires and EXCEPTION_POINTERS is
     * opaque there, so there is nothing to decode. POSIX arms its own
     * signal handler below and reports from it. */
    (void)ep;
    (void)watch_report;
    (void)s_watch_stepping;
#endif
    return EXCEPTION_CONTINUE_SEARCH;
}

#if !defined(_WIN32)
/* POSIX: no single-step from a signal handler on arm64, so the trap is
 * "fault, unprotect, re-protect later". The fault names the writer: lifted
 * calls are native calls, so the host stack at the fault is the guest call
 * chain (the lifted functions' frames). A helper thread re-protects the page a moment
 * later and prints which watched dwords changed in that window. A write by
 * another thread inside the window is seen in the diff but not attributed.
 *
 * RECOMP_WATCH_LEN=<bytes> (default 4, clamped to the host page) widens the range,
 * so the fields of one heap object can be watched at once. Writes through
 * the contiguous-window alias go to a different host mapping and are not
 * trapped. */
#include <signal.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <pthread.h>
#include <time.h>

static uint32_t g_watch_len = 4;
static uintptr_t g_watch_hpage, g_watch_hsize;   /* host page (16 KB on arm64 Darwin) */
static uint32_t g_watch_snap[4096];
static volatile int g_watch_open;     /* page is RW, re-protect pending */
static struct sigaction g_watch_prev_bus, g_watch_prev_segv;

static void watch_sym(void *pc, const char *tag, int n)
{
    Dl_info di;
    if (pc && dladdr(pc, &di) && di.dli_sname)
        fprintf(stderr, "         %s%-2d %s+0x%lX\n", tag, n, di.dli_sname,
                (unsigned long)((uintptr_t)pc - (uintptr_t)di.dli_saddr));
    else
        fprintf(stderr, "         %s%-2d %p\n", tag, n, pc);
}

static void watch_posix_stack(void *ucv)
{
#if defined(__APPLE__) && defined(__aarch64__)
    ucontext_t *uc = (ucontext_t *)ucv;
    uintptr_t fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
    uintptr_t prev = 0;
    int n = 0, reps = 0, depth = 0;
    watch_sym((void *)(uintptr_t)uc->uc_mcontext->__ss.__pc, "#", n++);
    watch_sym((void *)(uintptr_t)uc->uc_mcontext->__ss.__lr, "#", n++);
    /* RECOMP_WATCH_DEPTH frames (default 14); identical consecutive return
     * addresses (recursion) are folded into one line with a count. */
    {
        const char *dv = getenv("RECOMP_WATCH_DEPTH");
        depth = dv && *dv ? atoi(dv) : 14;
    }
    while (n < depth && fp && (fp & 7) == 0) {
        uintptr_t next = ((const uintptr_t *)fp)[0];
        uintptr_t ret = ((const uintptr_t *)fp)[1];
        if (ret && ret == prev) {
            reps++;
        } else if (ret) {
            if (reps)
                fprintf(stderr, "            (previous frame x%d more)\n",
                        reps);
            reps = 0;
            watch_sym((void *)ret, "#", n++);
            prev = ret;
        }
        if (next <= fp)
            break;
        fp = next;
    }
    if (reps)
        fprintf(stderr, "            (previous frame x%d more)\n", reps);
#else
    (void)ucv;
    fprintf(stderr, "         (host stack not available on this host)\n");
#endif
}

static void watch_posix_handler(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t fault = (uintptr_t)si->si_addr;
    uintptr_t page = g_watch_hpage;
    struct sigaction *prev;

    if (g_watch_page && fault >= page && fault < page + g_watch_hsize) {
        uintptr_t lo = (uintptr_t)g_memory_offset + g_watch_va;
        if (fault >= lo && fault < lo + g_watch_len) {
            fprintf(stderr, "[WATCH] write to %08X (+0x%X) esp=%08X\n",
                    (uint32_t)(fault - (uintptr_t)g_memory_offset),
                    (unsigned)(fault - lo), g_esp);
            watch_posix_stack(ucv);
            fflush(stderr);
        }
        mprotect((void *)g_watch_hpage, g_watch_hsize, PROT_READ | PROT_WRITE);
        g_watch_open = 1;
        return;   /* re-executes the store, now allowed */
    }

    prev = sig == SIGBUS ? &g_watch_prev_bus : &g_watch_prev_segv;
    if (prev->sa_flags & SA_SIGINFO) {
        if (prev->sa_sigaction) {
            prev->sa_sigaction(sig, si, ucv);
            return;
        }
    } else if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
        prev->sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);   /* returning re-faults and dies by the signal */
}

static void watch_posix_diff(void)
{
    const uint32_t *cur = (const uint32_t *)((const uint8_t *)g_memory_offset
                                             + g_watch_va);
    uint32_t i, n = (g_watch_len + 3) / 4;
    for (i = 0; i < n; i++) {
        if (cur[i] != g_watch_snap[i]) {
            fprintf(stderr, "[WATCH] [%08X] %08X -> %08X\n",
                    g_watch_va + i * 4, g_watch_snap[i], cur[i]);
            g_watch_snap[i] = cur[i];
        }
    }
    fflush(stderr);
}

static void *watch_posix_reprotect(void *unused)
{
    struct timespec ts = { 0, 200 * 1000 };   /* 200 us window */
    (void)unused;
    for (;;) {
        nanosleep(&ts, NULL);
        if (!g_watch_open)
            continue;
        mprotect((void *)g_watch_hpage, g_watch_hsize, PROT_READ);
        g_watch_open = 0;
        watch_posix_diff();
    }
    return NULL;
}

static int watch_posix_arm(void)
{
    struct sigaction sa;
    pthread_t th;
    const char *len = getenv("RECOMP_WATCH_LEN");
    uint32_t room;

    g_watch_hsize = (uintptr_t)sysconf(_SC_PAGESIZE);
    g_watch_hpage = ((uintptr_t)g_memory_offset + g_watch_va)
                    & ~(g_watch_hsize - 1);
    room = (uint32_t)(g_watch_hpage + g_watch_hsize
                      - ((uintptr_t)g_memory_offset + g_watch_va));
    if (room > sizeof g_watch_snap)
        room = sizeof g_watch_snap;
    if (len && *len)
        g_watch_len = (uint32_t)strtoul(len, NULL, 0);
    if (!g_watch_len)
        g_watch_len = 4;
    if (g_watch_len > room)
        g_watch_len = room;
    memcpy(g_watch_snap, (const uint8_t *)g_memory_offset + g_watch_va,
           (g_watch_len + 3) & ~3u);

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = watch_posix_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGBUS, &sa, &g_watch_prev_bus) != 0
            || sigaction(SIGSEGV, &sa, &g_watch_prev_segv) != 0)
        return 0;
    if (pthread_create(&th, NULL, watch_posix_reprotect, NULL) != 0)
        return 0;
    pthread_detach(th);
    if (mprotect((void *)g_watch_hpage, g_watch_hsize, PROT_READ) != 0)
        return 0;
    fprintf(stderr, "  WATCH: writes to %u bytes at 0x%08X are trapped "
                    "(POSIX, current %08X)\n", g_watch_len, g_watch_va,
            g_watch_last);
    fflush(stderr);
    return 1;
}
#endif /* !_WIN32 */

/* The target, which may be reached through pointers that do not exist yet.
 *
 * "[[0x006DF414]]+0x14" is two dereferences and an offset: the interesting
 * field of a heap object whose address changes run to run, but which is
 * always reachable from a static one. Without this the only way to watch such
 * a field is to learn its address from one run and hope the allocator repeats
 * it, which it does not. */
static unsigned g_watch_derefs;
static uint32_t g_watch_root;
static uint32_t g_watch_off;

static int watch_resolve(uint32_t *out)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t a = g_watch_root;
    unsigned k;

    for (k = 0; k < g_watch_derefs; k++) {
        if (!peek_readable(a))
            return 0;
        a = *(const uint32_t *)(mem + a);
        if (!a)
            return 0;
    }
    a += g_watch_off;
    if (!peek_readable(a))
        return 0;
    *out = a;
    return 1;
}

static int watch_arm(uint32_t va);

/* Poll until the chain resolves, then arm. Twenty milliseconds, because the
 * object appears once during bring-up and never again -- this thread exists
 * for a few seconds and then does nothing for the rest of the run. */
static DWORD WINAPI watch_resolver(LPVOID unused)
{
    unsigned tries;

    (void)unused;
    for (tries = 0; tries < 15000u && !g_watch_page; tries++) {
        uint32_t va;
        if (watch_resolve(&va) && watch_arm(va))
            return 0;
        Sleep(20);
    }
    if (!g_watch_page)
        fprintf(stderr, "  WATCH: %u-deep chain from 0x%08X never resolved\n",
                g_watch_derefs, g_watch_root);
    return 0;
}

void xbox_WatchInit(void)
{
    const char *spec = getenv("RECOMP_WATCH");
    const char *q;
    char *endp;

    if (!spec || !*spec || !g_memory_ready || g_watch_page)
        return;

    for (q = spec; *q == '['; q++)
        g_watch_derefs++;
    g_watch_root = (uint32_t)strtoul(q, &endp, 0);
    while (*endp == ']')
        endp++;
    if (*endp == '+')
        g_watch_off = (uint32_t)strtoul(endp + 1, NULL, 0);

    if (g_watch_derefs) {
        fprintf(stderr, "  WATCH: resolving %u-deep chain from 0x%08X "
                        "+0x%X\n", g_watch_derefs, g_watch_root, g_watch_off);
        CloseHandle(CreateThread(NULL, 0, watch_resolver, NULL, 0, NULL));
        return;
    }
    watch_arm(g_watch_root + g_watch_off);
}

static int watch_arm(uint32_t va)
{
    DWORD old;

    g_watch_va = va;
    if (!peek_readable(g_watch_va)) {
        fprintf(stderr, "  WATCH: 0x%08X is not in a mapped window; "
                        "not armed\n", g_watch_va);
        return 0;
    }
    g_watch_last = *(const uint32_t *)((const uint8_t *)g_memory_offset
                                       + g_watch_va);
    /* The page holding the guest dword, in host terms. */
    g_watch_page = (void *)(((uintptr_t)((const uint8_t *)g_memory_offset
                                         + g_watch_va)) & ~(uintptr_t)4095);
#if !defined(_WIN32)
    (void)old;
    if (!watch_posix_arm()) {
        g_watch_page = NULL;
        fprintf(stderr, "  WATCH: cannot trap 0x%08X; not armed\n",
                g_watch_va);
        return 0;
    }
    return 1;
#endif
    g_watch_veh = AddVectoredExceptionHandler(1, watch_veh);
    if (!g_watch_veh
            || !VirtualProtect(g_watch_page, 4096, PAGE_READONLY, &old)) {
        if (g_watch_veh) {
            RemoveVectoredExceptionHandler(g_watch_veh);
            g_watch_veh = NULL;
        }
        g_watch_page = NULL;
        fprintf(stderr, "  WATCH: cannot trap 0x%08X; not armed\n",
                g_watch_va);
        return 0;
    }
    fprintf(stderr, "  WATCH: writes to the page of 0x%08X are trapped "
                    "(current %08X)\n", g_watch_va, g_watch_last);
    fflush(stderr);
    return 1;
}

/* Print the RECOMP_PEEK globals. Shared, because the two moments worth
 * sampling are a hang and an early exit, and only the first had it: a title
 * whose main() returns during init never reaches the watchdog, so the one
 * question that mattered -- which of its init calls failed -- was the one the
 * tooling could not answer. Silent unless RECOMP_PEEK is set. */
void xbox_PeekSample(const char *label)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    const char *spec = getenv("RECOMP_PEEK");
    char buf[256], *q, *end;

    if (!spec || !*spec || !g_memory_ready)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    fprintf(stderr, "  %s:", label ? label : "peek");
    for (q = buf; *q; ) {
        /* "[[0x006DF414]]+0x14" follows two pointers and adds an offset.
         * The fields worth watching during bring-up are usually inside heap
         * objects whose addresses change run to run but which are always
         * reachable from a static one, and a peek that cannot follow a
         * pointer cannot see them at all. */
        unsigned derefs = 0, k;
        unsigned long va;
        uint32_t a;
        int ok = 1;

        while (*q == '[') { derefs++; q++; }
        va = strtoul(q, &end, 0);
        if (end == q)
            break;
        while (*end == ']')
            end++;
        a = (uint32_t)va;
        for (k = 0; k < derefs && ok; k++) {
            if (!peek_readable(a) || !(a = *(const uint32_t *)(mem + a)))
                ok = 0;
        }
        if (*end == '+')
            a += (uint32_t)strtoul(end + 1, &end, 0);
        if (ok && peek_readable(a))
            fprintf(stderr, " [%08X]=%08X", a, *(const uint32_t *)(mem + a));
        else
            fprintf(stderr, " [%08X]=??", a);
        q = (*end == ',') ? end + 1 : end;
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}

static DWORD WINAPI xbox_watchdog_thread(LPVOID unused)
{
    host_thread_name(GetCurrentThread(), L"watchdog");
    const uint8_t *mem;
    uint32_t esp, i;

    (void)unused;
    Sleep(s_watchdog_secs * 1000u);

    mem = (const uint8_t *)g_memory_offset;
    esp = s_watchdog_esp ? *s_watchdog_esp : 0;
    fprintf(stderr, "[WATCHDOG] no exit after %us; guest esp=0x%08X\n"
            "  regs: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X\n",
            s_watchdog_secs, esp,
            s_watchdog_regs[0] ? *s_watchdog_regs[0] : 0,
            s_watchdog_regs[1] ? *s_watchdog_regs[1] : 0,
            s_watchdog_regs[2] ? *s_watchdog_regs[2] : 0,
            s_watchdog_regs[3] ? *s_watchdog_regs[3] : 0,
            s_watchdog_regs[4] ? *s_watchdog_regs[4] : 0,
            s_watchdog_regs[5] ? *s_watchdog_regs[5] : 0);
    /* The recent indirect-call targets name whatever is spinning: a stuck loop
     * inside a function reached through a pointer leaves no clue on the stack
     * beyond the return address of the call that entered it. */
    {
        uint32_t k;
        /* The running indirect-call total separates a hang from mere
         * slowness. Kernel calls cannot: a pure CPU loop makes none, so
         * "same count at 20s and 60s" proves nothing about it. */
        fprintf(stderr, "  icalls so far: %llu\n",
                (unsigned long long)g_icall_count);
        fprintf(stderr, "  recent ICALL targets:");
        for (k = 0; k < 16; k++)
            fprintf(stderr, " %08X",
                    g_icall_trace[(g_icall_trace_idx + k) & 15]);
        fprintf(stderr, "\n");
    }
    /* Guest globals worth seeing at the moment of the hang.
     *
     * RECOMP_PEEK is otherwise only sampled by the pushbuffer reporter, which
     * a title that hangs before rendering never reaches -- and a spin that
     * makes no kernel calls is invisible to RECOMP_KERNEL_WATCH too. A pure
     * CPU loop polling a global is exactly the case neither of those covers.
     */
    xbox_PeekSample("peek");
    /* The pushbuffer pointers, unconditionally.
     *
     * "Extend the table as more handshakes turn up -- run the title and the
     * watchdog sample will name the register" is only true if the sample
     * actually shows them. It did not: a title spinning on a DMA pointer made
     * no kernel calls and no indirect calls, so every other line the watchdog
     * prints was identical between two samples taken 40 seconds apart, and the
     * register that was stuck did not appear at all.
     *
     * Both sides of the channel, because which one the title consults is a
     * property of its D3D and not of the hardware: Halo waits on the USER
     * pair, DDS9 reads USER first and falls back to PFIFO's DMA_SUBROUTINE.
     * Printing only the pair that some other title used is how this stayed
     * invisible. */
    if (g_nv2a_memory) {
        const char *r = (const char *)g_nv2a_memory;
#define WD_NV2A(off) (*(const volatile uint32_t *)(r + (off)))
        fprintf(stderr, "  NV2A USER  PUT=%08X GET=%08X\n"
                        "  NV2A PFIFO PUT=%08X GET=%08X REF=%08X SUBR=%08X\n",
                WD_NV2A(NV2A_USER_DMA_PUT), WD_NV2A(NV2A_USER_DMA_GET),
                WD_NV2A(NV2A_PFIFO_DMA_PUT), WD_NV2A(NV2A_PFIFO_DMA_GET),
                WD_NV2A(NV2A_PFIFO_REF), WD_NV2A(NV2A_PFIFO_DMA_SUBROUTINE));
#undef WD_NV2A
    }

    for (i = 0; i < 400 && esp; i++) {
        uint32_t a = esp + i * 4;
        if (a < XBOX_STACK_BASE || a >= XBOX_STACK_TOP) break;
        fprintf(stderr, "    GS %08X %08X\n", a,
                *(const uint32_t *)(mem + a));
    }
    fflush(stderr);
    /* Counts only, without the report's lock: the thread being reported
     * on may be wedged anywhere, inside that lock included. */
    {
        uint32_t hi, lo;
        xbox_missing_counts(&hi, &lo, NULL);
        if (hi + lo)
            fprintf(stderr, "  [FILE] missing at watchdog: %u high, %u low\n",
                    (unsigned)hi, (unsigned)lo);
        fflush(stderr);
    }
    /* _exit skips atexit: finalise a RECOMP_AUDIO_WAV dump here, or up to
     * its last second is past the header. Bounded, in case the frame
     * thread is wedged inside a write. */
    apu_wav_close_nowait(500);
    _exit(3);
    return 0;
}

void xbox_WatchdogStart(void)
{
    const char *secs = getenv("RECOMP_WATCHDOG_SECS");
    HANDLE h;

    if (!secs || !*secs)
        return;
    s_watchdog_secs = (unsigned)atoi(secs);
    if (!s_watchdog_secs)
        return;

    /* Taken on the guest thread: g_esp is thread-local, so the watchdog has to
     * be handed the address of the one that matters rather than reading its
     * own, which is always zero. */
    s_watchdog_esp = &g_esp;
    s_watchdog_regs[0] = &g_eax; s_watchdog_regs[1] = &g_ecx;
    s_watchdog_regs[2] = &g_edx; s_watchdog_regs[3] = &g_ebx;
    s_watchdog_regs[4] = &g_esi; s_watchdog_regs[5] = &g_edi;
    h = CreateThread(NULL, 0, xbox_watchdog_thread, NULL, 0, NULL);
    if (h)
        CloseHandle(h);
}

/* SSE. 128 bits of architectural state, per-thread like the rest. */
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
/* Last frame established by `mov ebp, esp`. Read by frameless functions
 * that address their caller's frame through ebp. */
RECOMP_TLS uint32_t g_ebp = 0;

/* EFLAGS.DF. Zero means the string instructions walk forwards, which is the
 * ABI's resting state and what almost every one of them does -- so this is
 * almost always 0 and costs a predictable branch. The exceptions are the ones
 * that matter: MSVC's strrchr/wcsrchr scan backwards from the terminator with
 * `std; repne scasb`, and memmove goes backwards when its regions overlap the
 * wrong way. Thread-local, because `std` and the `cld` that undoes it can land
 * in different lifted bodies of the same guest routine. */
RECOMP_TLS int g_df = 0;
/* EFLAGS: the image pushfd and popfd use (see recomp_types.h). Bit 1 is
 * always set and IF is on, as in any guest thread the kernel schedules. */
RECOMP_TLS uint32_t g_eflags = 0x00000202u;

/* ICALL trace ring buffer */
volatile uint32_t g_icall_trace[16] = {0};
volatile uint32_t g_icall_trace_idx = 0;
volatile uint64_t g_icall_count = 0;

/* ---- Exception census (always on) ---------------------------------------
 *
 * Every hardware exception costs a kernel trap and a user-mode dispatch:
 * microseconds each. A profile shows that time only as samples at the
 * dispatcher's entry, with nothing that says which access raised it, so the
 * port counts them: by kind, by where an access violation pointed (the
 * trapped device pages, guest memory, host memory), and by the code that
 * raised it (the executable's RVA, the most frequent few). The [FAULTS] line
 * (xbox_FaultCensusReport, with the 10 s vblank line) lists them; the trapped
 * pages that a handler registered after this one serves (PFB, dirty pages)
 * have counters of their own, printed on the same line.
 *
 * The handler only counts and passes the exception on. */
#if defined(_WIN32)
enum { FC_AV_READ, FC_AV_WRITE, FC_AV_EXEC, FC_STEP, FC_BREAK, FC_PRIV, FC_ILLEGAL,
       FC_OTHER, FC_KINDS };
static const char *const s_fc_kind[FC_KINDS] = {
    "read", "write", "exec", "single-step", "breakpoint", "privileged", "illegal", "other"
};
enum { FC_R_APU, FC_R_NV2A, FC_R_OHCI, FC_R_GUEST, FC_R_HOST, FC_REGIONS };
static const char *const s_fc_region[FC_REGIONS] = { "apu", "nv2a", "usb", "guest", "host" };
#define FC_SITES 512
static volatile LONG s_fc_kinds[FC_KINDS], s_fc_regions[FC_REGIONS];
/* Three small tallies: the raising code (any module), the guest address an
 * access violation named, and the raising thread. */
typedef struct { volatile LONG64 key[FC_SITES]; volatile LONG n[FC_SITES]; } FcTally;
static FcTally s_fc_sites, s_fc_targets, s_fc_threads;
static volatile LONG s_fc_other_code;

/* Open addressing; a full neighbourhood drops the key (totals stay right). */
static void fc_note(FcTally *t, uint64_t key)
{
    unsigned h = (unsigned)((key >> 2) * 2654435761u) % FC_SITES, i;
    if (!key)
        return;
    for (i = 0; i < 8; i++) {
        unsigned k = (h + i) % FC_SITES;
        if (!t->key[k])
            InterlockedCompareExchange64(&t->key[k], (LONG64)key, 0);
        if (t->key[k] == (LONG64)key) {
            InterlockedIncrement(&t->n[k]);
            return;
        }
    }
}

/* The four most frequent keys since the last call; the counts restart. */
static int fc_top(FcTally *t, uint64_t key[4], long n[4])
{
    int i, j, have = 0;
    for (j = 0; j < 4; j++) { key[j] = 0; n[j] = 0; }
    for (i = 0; i < FC_SITES; i++) {
        long c = InterlockedExchange(&t->n[i], 0);
        if (!c)
            continue;
        for (j = 0; j < 4; j++)
            if (c > n[j]) {
                memmove(&key[j + 1], &key[j], (3 - (size_t)j) * sizeof key[0]);
                memmove(&n[j + 1], &n[j], (3 - (size_t)j) * sizeof n[0]);
                key[j] = (uint64_t)t->key[i];
                n[j] = c;
                break;
            }
    }
    for (j = 0; j < 4; j++)
        have += n[j] != 0;
    /* Empty the table for the next period: keys that stayed from an earlier
     * phase (the menus' USB sites) would otherwise fill it and turn away
     * the keys of the next one. */
    for (i = 0; i < FC_SITES; i++)
        InterlockedExchange64(&t->key[i], 0);
    return have;
}
static uintptr_t s_fc_exe_lo, s_fc_exe_hi;
static PVOID s_fc_veh;

static LONG CALLBACK fault_census_veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    uintptr_t rip = (uintptr_t)MMIO_CTX_IP(ep->ContextRecord);
    int kind;

    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: {
        ULONG_PTR how = ep->ExceptionRecord->ExceptionInformation[0];
        uintptr_t fault = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];
        uint32_t va;
        int region = FC_R_HOST;
        kind = how == 1 ? FC_AV_WRITE : how == 8 ? FC_AV_EXEC : FC_AV_READ;
        if (mmio_fault_va(fault, &va)) {
            if (va >= MMIO_APU_BASE && va < MMIO_APU_END)
                region = FC_R_APU;
            else if (va >= 0xFD000000u && va < 0xFE000000u)
                region = FC_R_NV2A;
            else if (xbox_OhciOwnsAddress(va))
                region = FC_R_OHCI;
            else
                region = FC_R_GUEST;
        }
        InterlockedIncrement(&s_fc_regions[region]);
        if (region != FC_R_HOST)
            fc_note(&s_fc_targets, (uint64_t)va | 1ull << 32);   /* 0 is "empty" */
        break;
    }
    case EXCEPTION_SINGLE_STEP:          kind = FC_STEP; break;
    case EXCEPTION_BREAKPOINT:           kind = FC_BREAK; break;
    case EXCEPTION_PRIV_INSTRUCTION:     kind = FC_PRIV; break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:  kind = FC_ILLEGAL; break;
    default:
        /* Software exceptions (C++ throw, RaiseException, debug strings)
         * are not traps; the last code is kept for the line. */
        kind = FC_OTHER;
        InterlockedExchange(&s_fc_other_code, (LONG)code);
        break;
    }
    InterlockedIncrement(&s_fc_kinds[kind]);
    fc_note(&s_fc_sites, rip);
    fc_note(&s_fc_threads, GetCurrentThreadId());
    return EXCEPTION_CONTINUE_SEARCH;
}

static void fault_census_start(void)
{
    HMODULE exe = GetModuleHandleW(NULL);
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)exe;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const char *)exe + dos->e_lfanew);

    if (s_fc_veh)
        return;
    s_fc_exe_lo = (uintptr_t)exe;
    s_fc_exe_hi = s_fc_exe_lo + nt->OptionalHeader.SizeOfImage;
    s_fc_veh = AddVectoredExceptionHandler(1, fault_census_veh);
}
#if defined(RECOMP_ADDR_MASK) && defined(RECOMP_ADDR_MASK_CHECK)
/* RECOMP_ADDR_MASK_CHECK: lifted code calls this for every address at or
 * above 0x08000000 (recomp_types.h recomp_addr_mask_ptr). It counts the
 * address by class, names the first access of each device site, and returns
 * the pointer the folded build would use -- except for a device register,
 * which gets the unfolded one, so the run stays correct while it lists what
 * the MMIO function list still lacks. The [ADDRMASK] line comes with the
 * [FAULTS] line. */
enum { AM_MIRROR, AM_VMEM, AM_CONTIG, AM_TILED, AM_DEVICE, AM_OTHER, AM_CLASSES };
static const char *const s_am_class[AM_CLASSES] = {
    "ram-mirror", "vmem", "contiguous", "tiled", "device", "other"
};
static volatile LONG64 s_am_n[AM_CLASSES], s_am_total[AM_CLASSES];
static FcTally s_am_sites[AM_CLASSES];
#define AM_DEV_SITES 4096
static volatile LONG64 s_am_dev_site[AM_DEV_SITES];
static volatile LONG s_am_dev_sites;

static void am_device_site(uintptr_t site, uint32_t va)
{
    unsigned h = (unsigned)((site >> 2) * 2654435761u) % AM_DEV_SITES, i;
    for (i = 0; i < 64; i++) {
        unsigned k = (h + i) % AM_DEV_SITES;
        LONG64 was = s_am_dev_site[k];
        if (was == (LONG64)site)
            return;
        if (!was && InterlockedCompareExchange64(&s_am_dev_site[k], (LONG64)site, 0) == 0) {
            LONG n = InterlockedIncrement(&s_am_dev_sites);
            fprintf(stderr, "  [ADDRMASK] device site #%ld: exe+%llX -> 0x%08X\n", (long)n,
                    (unsigned long long)(site - s_fc_exe_lo), va);
            return;
        }
        if (s_am_dev_site[k] == (LONG64)site)
            return;
    }
}

__declspec(noinline) uintptr_t recomp_addr_mask_note(uint32_t a)
{
    uintptr_t site = (uintptr_t)_ReturnAddress();
    int c;

    if (a >= 0xFD000000u)
        c = AM_DEVICE;
    else if (a >= XBOX_TILED_BASE)
        c = a - XBOX_TILED_BASE < XBOX_CONTIG_SIZE ? AM_TILED : AM_OTHER;
    else if (a >= XBOX_CONTIG_BASE)
        c = a - XBOX_CONTIG_BASE < XBOX_CONTIG_SIZE ? AM_CONTIG : AM_OTHER;
    else if (a >= g_memory_size)
        c = guest_vmem_committed(a, 1) ? AM_VMEM : AM_MIRROR;
    else
        return (uintptr_t)a + g_memory_offset;      /* RAM: a mapped size above 128 MB */
    InterlockedIncrement64(&s_am_n[c]);
    fc_note(&s_am_sites[c], site);
    if (c == AM_DEVICE) {
        am_device_site(site, a);
        return (uintptr_t)a + g_memory_offset;
    }
    return (uintptr_t)(a & (uint32_t)(RECOMP_ADDR_MASK)) + g_memory_offset;
}

static void addr_mask_report(void)
{
    char line[1024];
    int len = 0, c, j, k;
    uint64_t key[4];
    long n4[4];
    long long any = 0;

    for (c = 0; c < AM_CLASSES; c++) {
        long long n = (long long)InterlockedExchange64(&s_am_n[c], 0);
        s_am_total[c] += n;
        any += n;
        len += snprintf(line + len, sizeof line - (size_t)len, "%s %s %lld",
                        c ? "," : "", s_am_class[c], n);
    }
    for (c = 0; c < AM_CLASSES; c++) {
        if ((k = fc_top(&s_am_sites[c], key, n4)) <= 0)
            continue;
        len += snprintf(line + len, sizeof line - (size_t)len, "; %s from:", s_am_class[c]);
        for (j = 0; j < k && len < (int)sizeof line - 40; j++)
            len += snprintf(line + len, sizeof line - (size_t)len, " exe+%llX x%ld",
                            (unsigned long long)((uintptr_t)key[j] - s_fc_exe_lo), n4[j]);
    }
    fprintf(stderr, "  [ADDRMASK] since the last line:%s; device sites so far %ld;"
            " heap high-water 0x%08X; run totals: mirror %lld vmem %lld contiguous %lld"
            " tiled %lld device %lld other %lld%s\n", line, (long)s_am_dev_sites,
            xbox_HeapHighWater(), s_am_total[AM_MIRROR], s_am_total[AM_VMEM],
            s_am_total[AM_CONTIG], s_am_total[AM_TILED], s_am_total[AM_DEVICE],
            s_am_total[AM_OTHER], any ? "" : " (nothing above RAM)");
}
#endif

/* The [FAULTS] line: what was counted since the last one. */
void xbox_FaultCensusReport(void)
{
    static long pfb_last;
    static uint64_t dirty_last;
    char line[1280];
    int len = 0, i, j, total = 0;
    long pfb = xbox_Nv2aPfbTrapFaults();
    uint64_t dirty = guest_dirty_faults();
    long long direct;
    uint64_t key[4];
    long n4[4];
    int k;

#if defined(RECOMP_ADDR_MASK) && defined(RECOMP_ADDR_MASK_CHECK)
    addr_mask_report();
#endif
#if defined(RECOMP_ADDR_MASK)
    {
        static long am_last;
        long am = xbox_AddrMaskUnlistedTraps();
        if (am != am_last)
            fprintf(stderr, "  [ADDRMASK] device registers outside the MMIO list since the last line: %ld traps\n", am - am_last);
        am_last = am;
    }
#endif
    for (i = 0; i < FC_KINDS; i++) {
        LONG n = InterlockedExchange(&s_fc_kinds[i], 0);
        total += n;
        if (n)
            len += snprintf(line + len, sizeof line - (size_t)len, " %s %ld", s_fc_kind[i], (long)n);
        if (i == FC_OTHER && n)
            len += snprintf(line + len, sizeof line - (size_t)len, " (last code 0x%08lX)",
                            (unsigned long)s_fc_other_code);
    }
    len += snprintf(line + len, sizeof line - (size_t)len, ";");
    for (i = 0; i < FC_REGIONS; i++) {
        LONG n = InterlockedExchange(&s_fc_regions[i], 0);
        if (n)
            len += snprintf(line + len, sizeof line - (size_t)len, " %s %ld", s_fc_region[i], (long)n);
    }
    if ((k = fc_top(&s_fc_sites, key, n4)) > 0) {
        /* exe+RVA for our code (map it with the linker map), else the
         * module's file name and offset. */
        len += snprintf(line + len, sizeof line - (size_t)len, "; most from:");
        for (j = 0; j < k; j++) {
            uintptr_t rip = (uintptr_t)key[j];
            HMODULE m = NULL;
            char name[MAX_PATH] = "?";
            const char *base = name;
            if (rip >= s_fc_exe_lo && rip < s_fc_exe_hi) {
                len += snprintf(line + len, sizeof line - (size_t)len, " exe+%llX x%ld",
                                (unsigned long long)(rip - s_fc_exe_lo), n4[j]);
                continue;
            }
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                   | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)rip, &m) && m
                    && GetModuleFileNameA(m, name, sizeof name)) {
                const char *s = strrchr(name, '\\');
                base = s ? s + 1 : name;
            }
            len += snprintf(line + len, sizeof line - (size_t)len, " %s+%llX x%ld", base,
                            (unsigned long long)(m ? rip - (uintptr_t)m : rip), n4[j]);
        }
    }
    if ((k = fc_top(&s_fc_targets, key, n4)) > 0) {
        len += snprintf(line + len, sizeof line - (size_t)len, "; most at:");
        for (j = 0; j < k; j++)
            len += snprintf(line + len, sizeof line - (size_t)len, " %08X x%ld",
                            (unsigned)(key[j] & 0xFFFFFFFFu), n4[j]);
    }
    if ((k = fc_top(&s_fc_threads, key, n4)) > 0) {
        len += snprintf(line + len, sizeof line - (size_t)len, "; threads:");
        for (j = 0; j < k; j++)
            len += snprintf(line + len, sizeof line - (size_t)len, " %llu x%ld",
                            (unsigned long long)key[j], n4[j]);
    }
    /* First in the chain again: a handler added since (the title's own VEH,
     * a trap armed later) would otherwise serve its exceptions unseen. */
    if (s_fc_veh) {
        RemoveVectoredExceptionHandler(s_fc_veh);
        s_fc_veh = AddVectoredExceptionHandler(1, fault_census_veh);
    }
    direct = (long long)InterlockedExchange64(&s_mmio_direct, 0);
    {
        long long y = InterlockedExchange64(&s_ei_yields, 0), w = InterlockedExchange64(&s_ei_waits, 0),
                  to = InterlockedExchange64(&s_ei_timeouts, 0), kk = InterlockedExchange64(&s_ei_kicks, 0),
                  sp = InterlockedExchange64(&s_ei_spin_ns, 0), mx = InterlockedExchange64(&s_ei_spin_max_ns, 0),
                  g = InterlockedExchange64(&s_ei_spin_gaveup, 0);
        if (w || y)
            fprintf(stderr, "  [EXEC-IDLE] since the last line: %lld passes after work (Sleep 0), %lld waits"
                    " (%lld timed out), %lld woken by a kickoff: waited for DMA_PUT %.1f ms in all,"
                    " avg %.1f us, max %.1f us, %lld gave up\n", y, w, to, kk, (double)sp / 1e6,
                    kk ? (double)sp / 1e3 / (double)kk : 0.0, (double)mx / 1e3, g);
    }
    if (!total && !direct && pfb == pfb_last && dirty == dirty_last)
        return;
    fprintf(stderr, "  [FAULTS] since the last line: %d exceptions:%s; PFB trap faults %ld,"
            " dirty-page write faults %llu; device registers served by a call"
            " (no fault) %lld\n", total, len > 1 ? line : " none;",
            pfb - pfb_last, (unsigned long long)(dirty - dirty_last), direct);
    pfb_last = pfb;
    dirty_last = dirty;
}
#else
void xbox_FaultCensusReport(void) { }
#endif

static void xbox_heap_reset_base(void);

#if defined(RECOMP_IDENTITY_LAYOUT)
static BOOL identity_fail(const char *text)
{
    fprintf(stderr, "xbox_MemoryLayoutInit: identity layout: %s\n", text);
    MessageBoxA(NULL, text, "xboxrecomp", MB_OK | MB_ICONERROR);
    return FALSE;
}

/* Guest 0..0xFFFF, below the executable. The other layouts back it with
 * guest RAM, so a title's stray store through a null structure pointer (one
 * title writes field 0x14 of one during a race) lands in zeros and the title
 * goes on. Here it would be unmapped, so map it the same way: VirtualAlloc
 * refuses address 0, NtAllocateVirtualMemory takes base 1 and rounds it down
 * to 0. Windows XP allows it; Windows 8 and later refuse it for every 32-bit
 * process, so there the range stays unmapped and the log says so. */
typedef LONG (NTAPI *identity_nt_alloc_fn)(HANDLE, PVOID *, ULONG_PTR, PSIZE_T, ULONG, ULONG);

static void identity_map_low_window(void)
{
    identity_nt_alloc_fn nt_alloc = (identity_nt_alloc_fn)(void *)GetProcAddress(
        GetModuleHandleA("ntdll.dll"), "NtAllocateVirtualMemory");
    PVOID base = (PVOID)(uintptr_t)1;
    SIZE_T size = XBOX_BASE_ADDRESS - 1u;
    LONG st = nt_alloc ? nt_alloc(GetCurrentProcess(), &base, 0, &size,
                                  MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)
                       : (LONG)0xC0000001L;

    if (st >= 0 && base == NULL && size >= XBOX_BASE_ADDRESS)
        fprintf(stderr, "  [IDENTITY] guest 0x00000000..0x%08X mapped (zeros, read-write)\n",
                XBOX_BASE_ADDRESS - 1u);
    else
        fprintf(stderr, "  [IDENTITY] guest 0x00000000..0x%08X stays unmapped (status 0x%08lX):"
                " a store through a null pointer faults\n",
                XBOX_BASE_ADDRESS - 1u, (unsigned long)st);
}

/* Identity layout: guest RAM, the guest pool and the main TIB are the
 * executable's own window (identity_window.c), host 0x10000 up to
 * XBOX_IDENTITY_TOP, at their guest addresses. Check that the image really
 * owns all of it (the linker put the window first, the loader put the image
 * at 0x10000) and make it readable, writable and executable. Nothing is
 * mapped: there are no RAM mirrors and no view of a file mapping. */
static BOOL identity_layout_init(void)
{
    uintptr_t a = XBOX_BASE_ADDRESS;
    char text[256];
    DWORD old;

    if (g_memory_size > XBOX_IDENTITY_POOL_TOP - (16u << 20)) {
        snprintf(text, sizeof text, "%u MB of guest RAM leave no room for the guest pool"
                 " below 0x%08X.", (unsigned)(g_memory_size >> 20), XBOX_IDENTITY_POOL_TOP);
        return identity_fail(text);
    }
    while (a < XBOX_IDENTITY_TOP) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof mbi) || mbi.Type != MEM_IMAGE
                || (uintptr_t)mbi.AllocationBase != XBOX_BASE_ADDRESS) {
            snprintf(text, sizeof text, "the executable does not own guest address 0x%08X"
                     " (allocation %p, type 0x%lX). This build needs its image at 0x%08X"
                     " with the identity window as its first section.",
                     (unsigned)a, mbi.AllocationBase, (unsigned long)mbi.Type,
                     XBOX_BASE_ADDRESS);
            return identity_fail(text);
        }
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    if (!VirtualProtect((LPVOID)(uintptr_t)XBOX_BASE_ADDRESS,
                        XBOX_IDENTITY_TOP - XBOX_BASE_ADDRESS, PAGE_EXECUTE_READWRITE, &old)) {
        snprintf(text, sizeof text, "the window 0x%08X..0x%08X could not be made writable"
                 " (error %lu).", XBOX_BASE_ADDRESS, XBOX_IDENTITY_TOP, GetLastError());
        return identity_fail(text);
    }
    identity_map_low_window();
    g_memory_base = NULL;          /* host address of guest address 0 */
#if defined(_WIN32)
    g_win_reserve_method = "identity layout (the executable's own window)";
#endif
    fprintf(stderr, "  [IDENTITY] guest 0x%08X..0x%08X is the executable's window;"
            " RAM %u MB, guest pool 0x%08X..0x%08X, main TIB 0x%08X\n",
            XBOX_BASE_ADDRESS, XBOX_IDENTITY_TOP, (unsigned)(g_memory_size >> 20),
            (unsigned)g_memory_size, XBOX_IDENTITY_POOL_TOP, XBOX_TIB_MAIN);
    return TRUE;
}

/* Where the executable's NT headers go: the first 8-aligned run of zeros in
 * the XBE header, at or after `from` (past the old headers, which stay valid
 * until e_lfanew moves) and past the XBE's fixed fields, that holds `bytes`;
 * or the gap between the header and the first section. 0 when there is
 * none. */
static uint32_t identity_header_gap(const uint8_t *xbe, size_t xbe_size,
                                    uint32_t header_size, uint32_t bytes, uint32_t from)
{
    uint32_t i, run = 0, first_sec = 0xFFFFFFFFu, base, n, sh, end;

    for (i = from > 0x200u ? from : 0x200u; i < header_size && i < xbe_size; i++) {
        run = xbe[i] ? 0 : run + 1;
        if (run >= bytes + 8u) {
            uint32_t start = (i + 1 - run + 7u) & ~7u;
            if (start + bytes <= i + 1)
                return start;
        }
    }
    if (xbe_size < 0x124)
        return 0;
    memcpy(&base, xbe + XBE_BASE_ADDR_OFFSET, 4);
    memcpy(&n, xbe + XBE_SECTION_COUNT_OFFSET, 4);
    memcpy(&sh, xbe + XBE_SECTION_HEADERS_OFFSET, 4);
    for (i = 0; i < n && sh - base + (i + 1) * SECTHDR_SIZE <= xbe_size; i++) {
        uint32_t va;
        memcpy(&va, xbe + sh - base + i * SECTHDR_SIZE + SECTHDR_VA, 4);
        if (va < first_sec)
            first_sec = va;
    }
    end = (header_size + 7u) & ~7u;
    if (end < from)
        end = (from + 7u) & ~7u;
    if (first_sec != 0xFFFFFFFFu && first_sec >= base && end + bytes <= first_sec - base)
        return end;
    return 0;
}

/* The XBE header goes to guest 0x10000, which is the executable's PE header
 * page. Windows reads the PE header again after start (every CreateThread
 * takes its stack sizes from it, exception dispatch its SafeSEH table), so
 * two fields stay the executable's: "MZ" at 0 and e_lfanew at 0x3C. Neither
 * is read by a title (the magic is "XBEH"; 0x3C lies in the header's
 * signature). The NT headers move into a run of zeros of the XBE header
 * (identity_header_gap), and e_lfanew points there before anything of the
 * old ones is overwritten. Tested on Windows XP SP3 and Windows 10 WOW64
 * (a small test program). */
static BOOL identity_copy_header(const uint8_t *xbe, size_t xbe_size, uint32_t header_size)
{
    uint8_t *img = (uint8_t *)(uintptr_t)XBOX_BASE_ADDRESS;
    uint32_t lfanew, bytes, gap;
    const IMAGE_NT_HEADERS *nt;
    uint8_t copy[0x800];
    char text[200];

    memcpy(&lfanew, img + 0x3C, 4);
    nt = (const IMAGE_NT_HEADERS *)(img + lfanew);
    bytes = (uint32_t)(offsetof(IMAGE_NT_HEADERS, OptionalHeader)
                       + nt->FileHeader.SizeOfOptionalHeader
                       + (uint32_t)nt->FileHeader.NumberOfSections * sizeof(IMAGE_SECTION_HEADER));
    gap = bytes <= sizeof copy ? identity_header_gap(xbe, xbe_size, header_size, bytes, lfanew + bytes) : 0;
    if (!gap || gap < lfanew + bytes) {
        snprintf(text, sizeof text, "no room in the XBE header for the executable's"
                 " %u bytes of NT headers.", bytes);
        return identity_fail(text);
    }
    memcpy(copy, nt, bytes);
    memcpy(img + gap, copy, bytes);
    *(volatile uint32_t *)(img + 0x3C) = gap;           /* one aligned store */
    /* Everything else of the XBE header, around "MZ", e_lfanew and the moved
     * headers. */
    memcpy(img + 2, xbe + 2, 0x3C - 2);
    memcpy(img + 0x40, xbe + 0x40, (gap < header_size ? gap : header_size) - 0x40);
    if (header_size > gap + bytes)
        memcpy(img + gap + bytes, xbe + gap + bytes, header_size - (gap + bytes));
    fprintf(stderr, "  [IDENTITY] XBE header at 0x%08X; the executable keeps \"MZ\" and"
            " e_lfanew, its NT headers (%u bytes) moved to 0x%08X\n",
            XBOX_BASE_ADDRESS, bytes, XBOX_BASE_ADDRESS + gap);
    return TRUE;
}
#endif /* RECOMP_IDENTITY_LAYOUT */

BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size)
{
    g_force_return = getenv("RECOMP_FORCE_RETURN") != NULL;
    DWORD old_protect;
    const uint8_t *xbe = (const uint8_t *)xbe_data;

#if defined(_WIN32)
    fault_census_start();
#endif
    if (g_memory_ready) {
        fprintf(stderr, "xbox_MemoryLayoutInit: already initialized\n");
        return FALSE;
    }

    /*
     * Calculate the full range we need to map.
     * From XBOX_MAP_START (0x0) to the end of the furthest section.
     * This includes low memory (KPCR at 0x0-0xFF) which game code reads
     * from, the XBE sections, and the simulated stack.
     */
    /* Map the full Xbox address space (covers all sections + stack + heap).
     * Size is runtime-configurable: retail 64 MB, devkit debug builds 128 MB. */
    /* The mapped range, which is not necessarily RAM. Mirrors are placed
     * at multiples of this, so growing it is what stops a title's
     * above-RAM allocations from aliasing low memory. */
    g_memory_size = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;
#if defined(RECOMP_ADDR_MASK)
    /* Folded addresses: RAM must be a power of two no larger than the mask's
     * RAM half (the mirrors fold onto it), and the contiguous window no larger
     * than its other half. A larger mapped size (a title that maps past RAM)
     * cannot be folded this way. */
    {
        uint32_t half = ((uint32_t)(RECOMP_ADDR_MASK) & 0x7FFFFFFFu) + 1u;
        if (!g_memory_size || g_memory_size > half
                || (g_memory_size & (g_memory_size - 1)) || XBOX_CONTIG_SIZE > half) {
            fprintf(stderr, "xbox_MemoryLayoutInit: folded addresses (RECOMP_ADDR_MASK"
                    " 0x%08X) need RAM a power of two up to %u MB and the contiguous"
                    " window up to %u MB; this run has %zu MB and %u MB\n",
                    (unsigned)(RECOMP_ADDR_MASK), half >> 20, half >> 20,
                    g_memory_size >> 20, (unsigned)(XBOX_CONTIG_SIZE >> 20));
            return FALSE;
        }
#if defined(RECOMP_ADDR_MASK_CHECK)
        const char *census = ", with the census (RECOMP_ADDR_MASK_CHECK)";
#else
        const char *census = "";
#endif
#if defined(_WIN32)
        addr_mask_veh_start();
#endif
        fprintf(stderr, "  [ADDRMASK] folded guest addresses: base + (address & 0x%08X)%s\n",
                (unsigned)(RECOMP_ADDR_MASK), census);
    }
#endif

#if !defined(RECOMP_IDENTITY_LAYOUT)
    /*
     * Create a file mapping backed by the page file.
     *
     * Using file mapping instead of VirtualAlloc allows us to map the same
     * physical pages at multiple virtual addresses via MapViewOfFileEx.
     * This is critical for the Xbox RAM mirror: the Xbox memory controller
     * uses a 26-bit address bus, so ALL addresses wrap modulo 64 MB.
     * Code that writes to address 0x20000448 is really writing to 0x00000448.
     * With file mapping views, we create aliased mappings at 64 MB intervals
     * that all point to the same physical memory.
     */
    g_mapping_handle = CreateFileMappingA(
        INVALID_HANDLE_VALUE,   /* page file backed */
        NULL,                   /* default security */
        PAGE_READWRITE,         /* read-write access */
        0,                      /* high DWORD of size */
        (DWORD)g_memory_size,   /* low DWORD of size (64 MB) */
        NULL                    /* unnamed mapping */
    );
    if (!g_mapping_handle) {
        fprintf(stderr, "xbox_MemoryLayoutInit: CreateFileMapping failed (error %lu)\n",
                GetLastError());
        return FALSE;
    }

    /*
     * Map the base view at the desired virtual address.
     * Try the original Xbox base address first. If that fails (common on
     * Windows 11 where low addresses are often reserved), try page-aligned
     * addresses upward until we find a free region.
     */
    {
        static const uintptr_t try_bases[] = {
            XBOX_BASE_ADDRESS,      /* 0x00010000 - original Xbox address */
            0x00800000,             /* 8 MB - above typical PEB/TEB region */
            0x01000000,             /* 16 MB */
            0x02000000,             /* 32 MB */
            0x10000000,             /* 256 MB */
            0,                      /* sentinel - let OS choose */
        };

        /* Iterate the whole array, sentinel included. The old condition
         * (try_bases[i] != 0 || i == 0) stopped *at* the zero rather than
         * using it, so the "let the OS choose" fallback never ran: the loop
         * tried the fixed addresses and gave up. Invisible on Windows, where
         * one of the low bases succeeds -- fatal on arm64 macOS, where all of
         * them sit inside the 4 GB __PAGEZERO segment and none can. */
#if defined(_WIN32)
        /* RECOMP_WIN_PLACEHOLDER=1 reserves the whole guest window instead;
         * see win_reserve_guest_window. Opt-in: so far it has only been run
         * under Wine/Proton, where the OS-chosen base otherwise lands the
         * contiguous window and the tiled aperture on taken host ranges
         * (error 487). Off, the fixed base list below runs as before. The
         * POSIX span below depends on releasing part of a reservation, which
         * VirtualFree(MEM_RELEASE) refuses on Windows and on Wine: a non-zero
         * size fails with ERROR_INVALID_PARAMETER. */
        if (getenv("RECOMP_WIN_PLACEHOLDER"))
            g_memory_base = win_reserve_guest_window(g_mapping_handle,
                                                     g_memory_size);
#else
        /* Reserve base + mirrors as one range, and map the base at its head.
         * VirtualFree releases just the slice about to be used, so each view
         * replaces our own reservation rather than racing for free space.
         *
         * POSIX only. Win32 VirtualFree cannot release part of a reservation:
         * MEM_RELEASE with a nonzero size is ERROR_INVALID_PARAMETER, so both
         * frees below fail, the base view never maps, and the whole span stays
         * reserved. At a 64 MB map that is 1.8 GB the OS tends to place at
         * 0x80000000 -- exactly the host range the contiguous window (guest
         * 0x80000000) needs, which then fails with error 487 and the first
         * touch of the kernel page faults. Larger map sizes push the span
         * above 4 GB, which is why Half-Life 2 (768 MB) never saw it. Doing
         * this on Windows needs placeholder reservations (VirtualAlloc2),
         * which is what RECOMP_WIN_PLACEHOLDER above does. */
        g_span_size = g_memory_size * (size_t)(1 + layout_num_mirrors(g_memory_size));
        /* Stop below the contiguous window: at 128 MB the span would
         * otherwise run to 0xE8000000 and hold 0x80000000 against it. */
        if (g_span_size > XBOX_CONTIG_BASE)
            g_span_size = XBOX_CONTIG_BASE;
        /* RECOMP_EXT_VMA: hold the whole 4 GB guest window, as Windows does
         * with its placeholder. Linux places mappings top-down, so the host
         * range just above a fresh span is usually already taken: guest_vmem's
         * fixed reservation there failed (ENOMEM), and a span grown only to
         * GUEST_VMEM_TOP pushed the contiguous window onto the neighbour
         * instead. Each fixed window is carved out of the span as it is
         * mapped, and guest_vmem's range is handed over just before
         * guest_vmem_init. Off by default; the stock span is unchanged. */
        if (ext_vma_span(g_span_size)) {
            g_span_size = (size_t)1 << 32;
            g_span_whole_window = 1;
        }
        g_span_base = VirtualAlloc(NULL, g_span_size, MEM_RESERVE, PAGE_NOACCESS);
        if (g_span_base) {
            VirtualFree(g_span_base, g_memory_size, MEM_RELEASE);
            g_memory_base = MapViewOfFileEx(g_mapping_handle,
                                            FILE_MAP_ALL_ACCESS, 0, 0,
                                            g_memory_size, g_span_base);
            if (!g_memory_base) {
                VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
                g_span_base = NULL;
                g_span_size = 0;
                g_span_whole_window = 0;
            }
        } else {
            g_span_whole_window = 0;
        }
#endif

#if defined(_WIN32) && !defined(_WIN64) && defined(RECOMP_ADDR_MASK)
        /* 32-bit host with folded addresses: every folded RAM access lands in
         * base + [0, 256 MB) (the base view and the mirrors right above it),
         * and the contiguous window at base + 0x80000000. In a 2-3 GB user
         * space the fixed bases above are taken by the executable and the
         * OS-chosen one sits just below DLLs and heaps, so the mirrors fail
         * (error 487) and the first folded access past 64 MB faults. Look for
         * a hole that holds both ranges, before anything else fills it. */
        if (!g_memory_base)
            g_memory_base = map_base_in_free_hole_x86(g_mapping_handle, g_memory_size);
#endif
        const size_t n_bases = sizeof(try_bases) / sizeof(try_bases[0]);
        for (size_t i = 0; !g_memory_base && i < n_bases; i++) {
            LPVOID hint = try_bases[i] ? (LPVOID)try_bases[i] : NULL;
            g_memory_base = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,           /* offset into mapping */
                g_memory_size,  /* size */
                hint            /* desired base address */
            );
            if (g_memory_base) {
                if (try_bases[i] != 0 && (uintptr_t)g_memory_base != try_bases[i]) {
                    /* OS gave us a different address, retry */
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                break;
            }
        }
    }

#if defined(RECOMP_FIXED_BASE)
    if (g_memory_base && (uintptr_t)g_memory_base != (uintptr_t)(RECOMP_FIXED_BASE)) {
        char text[160];

        snprintf(text, sizeof text, "The memory range at 0x%08X is in use by another module; "
                 "the game cannot start (got 0x%p).", (unsigned)(RECOMP_FIXED_BASE), g_memory_base);
        fprintf(stderr, "xbox_MemoryLayoutInit: %s\n", text);
        MessageBoxA(NULL, text, "xboxrecomp", MB_OK | MB_ICONERROR);
        UnmapViewOfFile(g_memory_base);
        g_memory_base = NULL;
    }
#endif
    if (!g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: failed to map base view (%zu KB)\n",
                g_memory_size / 1024);
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
        return FALSE;
    }
#else
    if (!identity_layout_init())
        return FALSE;
#endif
    g_memory_ready = 1;

    g_memory_offset = (uintptr_t)g_memory_base - XBOX_MAP_START;
#if defined(_WIN32)
    fprintf(stderr, "xbox_MemoryLayoutInit: guest window reservation: %s,"
            " base %p", g_win_reserve_method, g_memory_base);
    if (g_win_window_size)
        fprintf(stderr, ", %zu MB held\n", g_win_window_size >> 20);
    else
        fprintf(stderr, "\n");
#endif

    /* Guest page zero: no access.
     *
     * Nothing legitimate lives there -- every XBE's image base is 0x00010000
     * and the TIB now sits at XBOX_FS_BASE -- so any access is a null pointer
     * the title dereferenced. Left readable it did quiet damage: a null check
     * of the form `cmp byte [ecx], 0` read whatever happened to be at 0 and
     * decided the pointer was fine, and a store through a null pointer landed
     * on real memory and surfaced as corruption somewhere unrelated. Faulting
     * here turns both into one access violation at the instruction that made
     * the mistake, which the crash handler can name.
     *
     * Opt-in through RECOMP_TRAP_NULL, because it converts a class of bug the
     * title currently survives into a hard stop: a guest that dereferences null
     * and ignores the result keeps running while page zero reads as zero, and
     * stops dead once it faults. That is the right default for hunting one of
     * these and the wrong one for making progress past the rest, so it is a
     * switch rather than a policy.
     *
     * Note this is separate from moving the TIB off page zero, which is not
     * optional: with the TIB gone, address 0 reads as plain zero, so a null
     * check written as a load through the pointer now gets the answer it
     * expects whether or not the page is trapped.
     *
     * Best-effort: failing to protect it costs only the diagnostic. */
#if defined(RECOMP_IDENTITY_LAYOUT)
    /* The identity layout maps guest page 0 itself (identity_map_low_window). */
    if (0) {
#else
    if (XBOX_MAP_START == 0 && getenv("RECOMP_TRAP_NULL")) {
#endif
        DWORD old_protect;
        /* Protection is applied at host page granularity, and the host page
         * is not always the guest's 4 KB -- Apple Silicon uses 16 KB, so this
         * 0x1000 request actually covers guest 0..0x3FFF. That is why
         * XBOX_TIB_MAIN sits at 0x4000: the widest page any supported host
         * uses fits below the TIB, so the rounding costs nothing and the
         * guard installs everywhere.
         *
         * The check below is what remains of an earlier bug rather than dead
         * code. With the TIB at 0x1000 the rounding reached it, init wrote the
         * TIB moments later, and every run that asked for the guard died at
         * startup -- so the guard disabled itself on all of Apple Silicon and
         * the diagnostic silently did nothing. It stays as a floor for a host
         * with pages wider than the TIB offset, where skipping really is
         * better than breaking the run. */
#if defined(_WIN32)
        SYSTEM_INFO si;
        long host_page;
        GetSystemInfo(&si);
        host_page = (long)si.dwPageSize;
#else
        long host_page = sysconf(_SC_PAGESIZE);
#endif
        if (host_page > 0 && (uint32_t)host_page > XBOX_TIB_MAIN) {
            fprintf(stderr, "  RECOMP_TRAP_NULL: not available -- the host page "
                    "is %ld bytes, so trapping guest page zero would also trap "
                    "the TIB at 0x%08X\n", host_page, XBOX_TIB_MAIN);
        } else {
            if (VirtualProtect(g_memory_base, 0x1000, PAGE_NOACCESS, &old_protect)) {
                fprintf(stderr, "  guest page 0 is PAGE_NOACCESS"
                                " (null dereferences fault)\n");
            }
        }
    }

    if (g_memory_offset == 0) {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%08X (original Xbox address)\n",
                g_memory_size / 1024, XBOX_MAP_START);
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%p (offset %+td from Xbox base)\n",
                g_memory_size / 1024, g_memory_base, g_memory_offset);
    }

    /*
     * Helper macro: convert Xbox VA to actual mapped address.
     * When g_memory_offset == 0 (ideal case), this is identity.
     */
    #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))

    /*
     * Copy XBE header to base address.
     * The Xbox kernel maps the XBE image header at 0x00010000.
     * Game code reads kernel thunk table, certificate data, and
     * section info from this region.
     */
    {
        /* XBE header size is at file offset 0x0108 (SizeOfImageHeader) */
        DWORD header_size = 0;
        if (xbe_size >= 0x10C) {
            header_size = *(const DWORD *)(xbe + 0x0108);
        }
        if (header_size == 0 || header_size > 0x10000)
            header_size = 0x1000;  /* fallback: 4KB */
        if (header_size > xbe_size)
            header_size = (DWORD)xbe_size;
#if defined(RECOMP_IDENTITY_LAYOUT)
        if (!identity_copy_header(xbe, xbe_size, header_size))
            return FALSE;
#else
        memcpy(XBOX_VA(XBOX_BASE_ADDRESS), xbe, header_size);
#endif
        if (xbe_size >= 4)
            memcpy(&g_xbe_magic, xbe, 4);
        fprintf(stderr, "  XBE header: %u bytes at %p (Xbox VA 0x%08X)\n",
                header_size, XBOX_VA(XBOX_BASE_ADDRESS), XBOX_BASE_ADDRESS);
        /* The utility drive's cluster size lives in the init flags; the
         * file layer reports it for the cache partitions. */
        if (xbe_size >= 0x128)
            xbox_file_set_init_flags(*(const DWORD *)(xbe + 0x0124));
    }

    /*
     * Dynamically load ALL XBE sections by parsing the section headers.
     *
     * This replaces the old approach of hardcoding section addresses for
     * a specific game (Burnout 3). By reading the section table from the
     * XBE header, any game's sections are loaded automatically.
     *
     * Every section is copied to its original Xbox VA:
     * - .text: needed because memory walkers may scan code pages
     * - .rdata: constants, vtables, kernel thunk table
     * - .data: global variables (initialized portion from XBE, BSS zeroed)
     * - XDK library sections (D3D, DSOUND, WMADEC, XPP, etc.)
     * - DOLBY, BINK, XTIMAGE, etc.
     */
    {
        DWORD base_addr = *(const DWORD *)(xbe + XBE_BASE_ADDR_OFFSET);
        DWORD num_sections = *(const DWORD *)(xbe + XBE_SECTION_COUNT_OFFSET);
        DWORD sect_headers_va = *(const DWORD *)(xbe + XBE_SECTION_HEADERS_OFFSET);
        DWORD sect_headers_off = sect_headers_va - base_addr;
        int sections_loaded = 0;
        /* The certificate's title name (UTF-16, 40 chars at +0x0C), for
         * the framebuffer window's title bar. */
        DWORD cert_off = *(const DWORD *)(xbe + 0x118) - base_addr;
        if (cert_off + 0x0C + 80 <= xbe_size) {
            extern void xbox_FramebufferWindowSetTitle(const uint16_t *, int);
            xbox_FramebufferWindowSetTitle(
                (const uint16_t *)(xbe + cert_off + 0x0C), 40);
        }
        int sections_short = 0;
        size_t total_bytes = 0;

        fprintf(stderr, "  XBE sections: %u (headers at file offset 0x%08X)\n",
                num_sections, sect_headers_off);

        for (DWORD si = 0; si < num_sections; si++) {
            if (sect_headers_off + (si + 1) * SECTHDR_SIZE > xbe_size) break;

            const uint8_t *sh = xbe + sect_headers_off + si * SECTHDR_SIZE;
            DWORD sec_va       = *(const DWORD *)(sh + SECTHDR_VA);
            DWORD sec_vsize    = *(const DWORD *)(sh + SECTHDR_VSIZE);
            DWORD sec_raw_off  = *(const DWORD *)(sh + SECTHDR_RAW_OFFSET);
            DWORD sec_raw_size = *(const DWORD *)(sh + SECTHDR_RAW_SIZE);
            DWORD sec_name_va  = *(const DWORD *)(sh + SECTHDR_NAME_ADDR);

            /* Read section name from XBE header */
            const char *sec_name = "?";
            DWORD name_off = sec_name_va - base_addr;
            if (name_off < xbe_size && name_off + 8 <= xbe_size)
                sec_name = (const char *)(xbe + name_off);

            /* Validate: section must fit within our 64MB mapped region */
            if (sec_va < XBOX_BASE_ADDRESS || sec_va + sec_vsize > XBOX_TOTAL_RAM)
                continue;

            /* Determine copy size (raw_size may exceed vsize due to alignment) */
            DWORD copy_size = (sec_raw_size < sec_vsize) ? sec_raw_size : sec_vsize;

            /* Zero the full virtual size first (handles BSS) */
            memset(XBOX_VA(sec_va), 0, sec_vsize);

            /*
             * Copy initialized data from XBE.
             *
             * A section whose raw data runs past the end of the buffer is a
             * truncated or corrupt image, not a BSS section, and it must not
             * be counted among the sections loaded. Reporting it as loaded is
             * how a 4MB title read through a 1MB buffer produced "Loaded
             * 17/17 sections" with every byte of every section still zero --
             * including the kernel thunk table, which then resolved 0 imports
             * and looked like a title that calls no kernel functions.
             */
            int have_data = (copy_size == 0) ||
                            (sec_raw_off + copy_size <= xbe_size);
            if (copy_size > 0 && have_data) {
                memcpy(XBOX_VA(sec_va), xbe + sec_raw_off, copy_size);
            } else if (!have_data) {
                fprintf(stderr,
                        "  WARNING: section %u (%s) raw data 0x%08X+%u runs past "
                        "the %zu-byte image -- left zeroed\n",
                        si, sec_name, sec_raw_off, copy_size, xbe_size);
                sections_short++;
            }

            /* Every loaded section, executable or not. Anything that writes
             * guest memory from outside the title -- the pushbuffer executor
             * clearing a surface, say -- needs to know where the title itself
             * lives, because scribbling on it is not a rendering artefact, it
             * is the title's code and globals gone. */
            if (!g_xbox_image_lo || sec_va < g_xbox_image_lo)
                g_xbox_image_lo = sec_va;
            if (sec_va + sec_vsize > g_xbox_image_hi)
                g_xbox_image_hi = sec_va + sec_vsize;

            /* Executable sections define the range indirect calls may target.
             * XBE section flag 0x04 is EXECUTABLE. */
            if (*(const DWORD *)(sh + SECTHDR_FLAGS) & 0x00000004u) {
                if (!g_xbox_code_lo || sec_va < g_xbox_code_lo)
                    g_xbox_code_lo = sec_va;
                if (sec_va + sec_vsize > g_xbox_code_hi)
                    g_xbox_code_hi = sec_va + sec_vsize;
            }

            if (have_data) {
                sections_loaded++;
                total_bytes += copy_size;
            }

            fprintf(stderr, "  [%2u] %-12s VA=0x%08X vsize=%-8u raw=0x%08X rsize=%-8u%s\n",
                    si, sec_name, sec_va, sec_vsize, sec_raw_off, sec_raw_size,
                    (sec_raw_size < sec_vsize) ? " (BSS)" : "");
        }

        fprintf(stderr, "  Loaded %d/%u sections (%zu bytes total)\n",
                sections_loaded, num_sections, total_bytes);
        if (sections_short) {
            fprintf(stderr,
                    "  ERROR: %d section(s) had no data in the image -- the XBE "
                    "is truncated or was read short; the title will not run\n",
                    sections_short);
        }
    }

    /*
     * Place the toolkit region above the image (xbox_memory_layout.h). Has to
     * come after the section loop -- that is what sets g_xbox_image_hi -- and
     * before anything below writes the scratch structures, the stack or the
     * heap.
     */
    {
        const uint32_t MB = 1024u * 1024u;
        uint32_t image_end = (g_xbox_image_hi + 0xFFFFu) & ~0xFFFFu;
        uint32_t region = image_end > XBOX_REGION_MIN ? image_end : XBOX_REGION_MIN;
        uint32_t stack_base = region + XBOX_REGION_STACK_OFF;
        uint32_t top = XBOX_HEAP_TOP;
        uint32_t avail = top > stack_base ? top - stack_base : 0;
        uint32_t stack_size = 8 * MB;

        if (avail < 2 * MB) {
            fprintf(stderr,
                    "  ERROR: the title image ends at 0x%08X; with the toolkit "
                    "region at 0x%08X that leaves %u KB below the end of RAM "
                    "(0x%08X), less than the 1 MB stack + 1 MB heap minimum\n",
                    g_xbox_image_hi, region, avail / 1024, top);
            return FALSE;
        }
        if (avail - stack_size < 16 * MB) {
            stack_size = avail > 17 * MB ? (avail - 16 * MB) & ~0xFFFFu : 1 * MB;
            if (stack_size < 1 * MB) stack_size = 1 * MB;
        }

        g_xbox_region_base = region;
        g_xbox_stack_base  = stack_base;
        g_xbox_stack_size  = stack_size;
        xbox_heap_reset_base();

        fprintf(stderr, "  Toolkit region: 0x%08X (image ends 0x%08X)%s\n",
                region, g_xbox_image_hi,
                region != XBOX_REGION_MIN ? " -- moved above the image" : "");
        if (stack_size != 8 * MB)
            fprintf(stderr, "  Stack shrunk to %u KB so the heap keeps %u MB\n",
                    stack_size / 1024, (avail - stack_size) / MB);
    }

    /*
     * Parse the kernel thunk table address from the XBE header.
     * The XBE stores KernelImageThunkAddress at offset 0x0158, XOR-encrypted.
     * The key differs between retail and debug XBEs, and there is no flag
     * saying which was used -- decode with both and keep whichever lands in
     * the mapped address range (this is what tools/xbe_parser does).
     *
     * Debug XBEs are not an edge case here: they are the builds most worth
     * recompiling, since they still carry assert strings and symbols. Halo's
     * cachebeta.xbe is one, and assuming the retail key decoded its thunk
     * table to 0xB4F98174 instead of 0x00253090, which silently fell back to
     * the compile-time default and resolved 0 of 378 kernel imports.
     */
    if (xbe_size >= 0x015C) {
        uint32_t thunk_raw = *(const uint32_t *)(xbe + 0x0158);
        uint32_t thunk_retail = thunk_raw ^ 0x5B6D40B6;  /* retail XOR key */
        uint32_t thunk_debug  = thunk_raw ^ 0xEFB1F152;  /* debug XOR key  */
        uint32_t thunk_va;

        if (thunk_retail >= XBOX_BASE_ADDRESS && thunk_retail < XBOX_TOTAL_RAM) {
            thunk_va = thunk_retail;
        } else {
            thunk_va = thunk_debug;
        }

        /* Validate: thunk VA should be within our mapped region */
        if (thunk_va >= XBOX_BASE_ADDRESS && thunk_va < XBOX_TOTAL_RAM) {
            /* Count thunk entries by scanning until we hit 0 */
            uint32_t thunk_count = 0;
            /* XBOX_KERNEL_THUNK_TABLE_SIZE, not 366: the kernel exports 378
             * slots, and kernel.h notes 366 is short by 12. A title importing
             * a high ordinal would have had its table truncated here. */
            for (uint32_t t = 0; t < XBOX_KERNEL_THUNK_TABLE_SIZE; t++) {
                uint32_t entry = *(volatile uint32_t *)((uintptr_t)(thunk_va + t * 4) + g_memory_offset);
                if (entry == 0) break;
                thunk_count++;
            }
            xbox_kernel_set_thunk_address(thunk_va, thunk_count);
            fprintf(stderr, "  Kernel thunks: %u entries at Xbox VA 0x%08X\n",
                    thunk_count, thunk_va);
        } else {
            fprintf(stderr, "  WARNING: kernel thunk VA 0x%08X out of range (raw=0x%08X)\n",
                    thunk_va, thunk_raw);
        }
    }

    /*
     * NOTE: .rdata is NOT set read-only.
     * VirtualProtect rounds to page boundaries, and the .rdata end (0x003B2454)
     * and .data start (0x003B2360) share the same 4KB page (0x003B2000-0x003B2FFF).
     * Making .rdata read-only also makes the first ~0xCA0 bytes of .data read-only,
     * which causes game initialization code to fault when writing to .data globals
     * in that overlap range.
     */
    (void)old_protect;

    #undef XBOX_VA

    /* Set the global offset for recompiled code MEM macros */
    g_xbox_mem_offset = g_memory_offset;

    /*
     * Initialize the Xbox stack for recompiled code.
     * The stack area lives at XBOX_STACK_BASE in Xbox address space.
     * g_esp is the global stack pointer shared by all translated functions.
     */
    g_esp = XBOX_STACK_TOP;
    fprintf(stderr, "  Stack: %u KB at Xbox VA 0x%08X (ESP = 0x%08X)\n",
            XBOX_STACK_SIZE / 1024, XBOX_STACK_BASE, g_esp);

    /*
     * Populate the fake Thread Information Block (TIB) at Xbox VA 0x0.
     *
     * The original Xbox code uses fs:[offset] to read per-thread data,
     * but the recompiler drops the fs: segment prefix and generates
     * MEM32(offset) instead. Since we mapped low memory (0x0-0xFFFF),
     * we populate the TIB fields that game code accesses:
     *
     *   fs:[0x00] = SEH exception list (-1 = end of chain)
     *   fs:[0x04] = stack base (top of stack)
     *   fs:[0x08] = stack limit (bottom of stack)
     *   fs:[0x18] = self pointer (TIB address)
     *   fs:[0x20] = KPCR Prcb pointer (→ fake structure)
     *   fs:[0x28] = TLS / RW engine context pointer
     *
     * We use free space in the BSS area for the fake structures.
     */
    {
        #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
        #define MEM32_INIT(va, val) (*(uint32_t *)XBOX_VA(va) = (uint32_t)(val))

        /* Fake TIB at address 0x0 */
        MEM32_INIT(XBOX_FS_BASE + 0x00, 0xFFFFFFFF);       /* SEH: end of chain */
        MEM32_INIT(XBOX_FS_BASE + 0x04, XBOX_STACK_TOP);   /* Stack base (high address) */
        MEM32_INIT(XBOX_FS_BASE + 0x08, XBOX_STACK_BASE);  /* Stack limit (low address) */
        MEM32_INIT(XBOX_FS_BASE + 0x18, XBOX_FS_BASE);     /* Self pointer */

        /*
         * fs:[0x20] - On Xbox KPCR, this is the Prcb pointer.
         * Game code reads [fs:[0x20] + 0x250] which on the real Xbox
         * accesses a D3D cache structure. We set it to 0 so the read
         * at offset 0x250 returns 0, causing the cache init to be skipped.
         */
        /* A zeroed block rather than a null pointer. The read is
         * [fs:[0x20] + 0x250], and this used to be left at 0 so that read
         * landed on guest address 0x250 and returned zero by accident -- which
         * only worked while page zero was mapped. Pointing at real zeroed
         * memory says the same thing to the title and survives that page being
         * unmapped, which is what makes a genuine null dereference visible. */
        #define FAKE_PRCB_VA (g_xbox_region_base + XBOX_REGION_PRCB_OFF)  /* zeroed KPCR Prcb stand-in */
        memset(XBOX_VA(FAKE_PRCB_VA), 0, 0x400);
        MEM32_INIT(XBOX_FS_BASE + 0x20, FAKE_PRCB_VA);
        #undef FAKE_PRCB_VA

        /*
         * fs:[0x28] - Thread local storage / RW engine context.
         * The RW engine reads [fs:[0x28] + 0x28] to get a pointer
         * to its data area. We allocate a fake structure at region+0x60000
         * and a data buffer at the region base (0x00760000 / 0x00700000 for
         * small images).
         */
        #define FAKE_TLS_VA     (g_xbox_region_base + XBOX_REGION_TLS_OFF)  /* Fake TLS structure (in BSS) */
        #define FAKE_RWDATA_VA  (g_xbox_region_base)  /* RW engine data area (in BSS) */

        MEM32_INIT(XBOX_FS_BASE + 0x28, FAKE_TLS_VA);
        /* TLS[0x28] = pointer to RW data area */
        MEM32_INIT(FAKE_TLS_VA + 0x28, FAKE_RWDATA_VA);

        /*
         * XBE TLS directory.
         *
         * An image with __declspec(thread) data carries one, and on hardware
         * the loader acts on it. Nothing here did, so thread-local access read
         * whatever memory happened to be under fs:[4].
         *
         * Xbox reaches thread-local data through NtTib.StackBase -- fs:[4] --
         * not Win32's fs:[0x2C], and the block sits BELOW that pointer: the
         * image's entry point computes its own index, negative, as
         * -(blocksize/4). Wreckless does this at guest 0x000EB57E and arrives
         * at -5 for its 20-byte block, so [fs:[4] + index*4] is the block's
         * first dword. The rounding below mirrors that arithmetic exactly,
         * because fs:[4] has to land where the title's own index says it is.
         *
         * The index itself is deliberately NOT written here: the title
         * computes and stores it. What the loader owes it is a block in the
         * right place.
         *
         * Slot 0 holds a pointer to per-thread data -- XAPI's SetLastError is
         * [[fs:[4] + index*4] + 4] = err -- so it gets a zeroed block rather
         * than being left NULL, which had SetLastError writing the error code
         * over fs:[4] itself and the next call faulting at guest 0xFFFFFFEF.
         *
         * ponytail: one block for the whole process, not one per thread.
         * Every guest thread therefore shares LastError. Give this a per-thread
         * allocation when a title is observed to care.
         */
        #define FAKE_TLS_BLOCK_VA  (g_xbox_region_base + XBOX_REGION_TLSBLK_OFF)  /* image TLS data          */
        #define FAKE_TLS_THREAD_VA (g_xbox_region_base + XBOX_REGION_TLSBLK_OFF + 0x200)  /* what slot 0 points at   */
        {
            DWORD tls_dir_va = *(const DWORD *)(xbe + XBE_TLS_ADDR_OFFSET);

            if (tls_dir_va) {
                const uint32_t *tls = (const uint32_t *)XBOX_VA(tls_dir_va);
                uint32_t data_start = tls[0];
                uint32_t data_end   = tls[1];
                uint32_t zero_fill  = tls[4];
                uint32_t init_size  = (data_end > data_start)
                                    ? data_end - data_start : 0;
                uint32_t total      = ((init_size + zero_fill + 0xF) & ~0xFu) + 4;

                memset(XBOX_VA(FAKE_TLS_BLOCK_VA), 0, total);
                memset(XBOX_VA(FAKE_TLS_THREAD_VA), 0, 64);
                if (init_size)
                    memcpy(XBOX_VA(FAKE_TLS_BLOCK_VA),
                           XBOX_VA(data_start), init_size);

                MEM32_INIT(FAKE_TLS_BLOCK_VA, FAKE_TLS_THREAD_VA);
                MEM32_INIT(XBOX_FS_BASE + 0x04, FAKE_TLS_BLOCK_VA + total);

                g_tls_template_va = FAKE_TLS_BLOCK_VA;
                g_tls_total       = total;

                fprintf(stderr, "  TLS: %u-byte block at 0x%08X,"
                        " fs:[4] = 0x%08X (index will be %d)\n",
                        total, FAKE_TLS_BLOCK_VA, FAKE_TLS_BLOCK_VA + total,
                        -(int)(total / 4));
            }
        }
        #undef FAKE_TLS_BLOCK_VA
        #undef FAKE_TLS_THREAD_VA

        fprintf(stderr, "  TIB: fake TIB at VA 0x%X, TLS at 0x%08X, RW data at 0x%08X\n",
                XBOX_FS_BASE, FAKE_TLS_VA, FAKE_RWDATA_VA);

        #undef FAKE_TLS_VA
        #undef FAKE_RWDATA_VA
        #undef MEM32_INIT
        #undef XBOX_VA
    }

    /*
     * Contiguous / physical memory window at 0x80000000.
     *
     * MmAllocateContiguousMemory hands back addresses in this window: physical
     * page P is visible at 0x80000000 + P. Titles that pin buffers at fixed
     * physical addresses then use the whole range, so it has to be backed for
     * its full length - Halo pins 3.4 MB at 0x61000 and 22 MB at 0x3A6000, and
     * with only the fake kernel page mapped here a write walked off the end of
     * it a few pages in.
     *
     * Deliberately NOT a view of the 64 MB RAM mapping. On hardware this window
     * aliases physical RAM, but we load the XBE image into the low addresses of
     * that same region, so aliasing would put a title's pinned pools on top of
     * its own code. Separate storage costs an extra mapping and behaves
     * correctly; nothing here depends on the aliasing.
     *
     * Reserved before the kernel page below, which lives inside it.
     */
    {
        uintptr_t contig_native = XBOX_CONTIG_BASE + g_memory_offset;
        g_contig_mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
            0, (DWORD)XBOX_CONTIG_SIZE, NULL);
        g_contig_memory = g_contig_mapping
            ? layout_map_view(g_contig_mapping, XBOX_CONTIG_SIZE,
                              (LPVOID)contig_native)
            : NULL;
        if (!g_contig_memory)
            g_contig_memory = layout_commit_at((LPVOID)contig_native,
                                               XBOX_CONTIG_SIZE);
        if (g_contig_memory) {
            fprintf(stderr, "  Contiguous window: %u MB at Xbox VA 0x%08X\n",
                    XBOX_CONTIG_SIZE / (1024 * 1024), XBOX_CONTIG_BASE);
        } else {
            /* Say what is in the way. Under Wine the base view lands wherever
             * the loader left room, and 0x80000000 + offset can be taken. */
            DWORD err = GetLastError();
            MEMORY_BASIC_INFORMATION mbi;
            fprintf(stderr, "  WARNING: contiguous window at 0x%08X (native %p) "
                    "failed (error %lu); pinned physical allocations will fault\n",
                    XBOX_CONTIG_BASE, (void *)contig_native, err);
            if (VirtualQuery((LPCVOID)contig_native, &mbi, sizeof(mbi)))
                fprintf(stderr, "    occupant: base %p alloc-base %p size 0x%zx "
                        "state 0x%lx type 0x%lx\n",
                        mbi.BaseAddress, mbi.AllocationBase, mbi.RegionSize,
                        (unsigned long)mbi.State, (unsigned long)mbi.Type);
        }
    }

#if defined(RECOMP_IDENTITY_LAYOUT)
    /* The folded device range, from the end of the contiguous window to the
     * top of the mask's high half (0x88000000..0x90000000 at 128 MB): a
     * device register reached by lifted code folds here and must fault, for
     * addr_mask_device_veh to serve it. With guest = host this is host
     * address space anyone could allocate in (a 3 GB XP or a 4 GB WOW64
     * process gets there with heaps and drivers), so hold it. */
    {
        uintptr_t lo = (uintptr_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
        uintptr_t hi = (uintptr_t)(uint32_t)(RECOMP_ADDR_MASK) + 1u;
        if (VirtualAlloc((LPVOID)lo, hi - lo, MEM_RESERVE, PAGE_NOACCESS))
            fprintf(stderr, "  [IDENTITY] folded device range 0x%08X..0x%08X held"
                    " (faults go to the MMIO handler)\n", (unsigned)lo, (unsigned)hi);
        else
            fprintf(stderr, "  [IDENTITY] WARNING: folded device range 0x%08X..0x%08X"
                    " could not be held (error %lu); a device access there may land in"
                    " host memory\n", (unsigned)lo, (unsigned)hi, GetLastError());
    }
#endif

    /*
     * NV2A hardware register aperture at 0xFD000000 (16 MB).
     *
     * The GPU's registers are memory-mapped here on real hardware. A title
     * that only calls D3D never notices, but the D3D8 library is linked into
     * the XBE rather than provided by the kernel, so once execution is inside
     * it the register pokes are just loads and stores in recompiled code.
     * Halo faults reading 0xFD001804 during rasterizer_preinitialize, a few
     * instructions after Direct3DCreate8 returns.
     *
     * Backed as ordinary zeroed RAM. That is enough to get through
     * initialisation, and reads returning zero are the benign answer for the
     * status and capability registers touched here.
     *
     * ponytail: plain memory, no register semantics. A spin loop waiting for
     * a bit to *set* would hang rather than fault -- if that shows up, the fix
     * is to bridge the D3D8 entry point that owns the loop, not to start
     * emulating NV2A. Nothing has needed that yet.
     */
    {
        int nv2a_at_base = layout_va_fits(XBOX_NV2A_BASE, XBOX_NV2A_SIZE);
        uintptr_t nv2a_native = XBOX_NV2A_BASE + g_memory_offset;
        const char *nv2a_where = nv2a_at_base ? "" : " (32-bit host: not at base + VA)";
        g_nv2a_memory = nv2a_at_base
            ? layout_commit_at((LPVOID)nv2a_native, XBOX_NV2A_SIZE)
            : VirtualAlloc(NULL, XBOX_NV2A_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        /* The pushbuffer survey rides on the same poll, so either
         * variable arms it. */
        s_nv2a_trace_kicks = getenv("RECOMP_NV2A_TRACE") != NULL;
        s_nv2a_trace = getenv("RECOMP_NV2A_TRACE") != NULL
                    || getenv("RECOMP_PB_SCAN") != NULL
                    || getenv("RECOMP_PB_EXEC") != NULL;
        if (g_nv2a_memory) {
            fprintf(stderr, "  NV2A register aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, no register semantics)%s\n",
                    XBOX_NV2A_SIZE / (1024 * 1024), XBOX_NV2A_BASE, nv2a_where);
        } else {
            fprintf(stderr, "  WARNING: NV2A aperture at 0x%08X failed "
                    "(error %lu); D3D register access will fault%s\n",
                    XBOX_NV2A_BASE, GetLastError(), nv2a_where);
        }
    }

    /*
     * MCPX device apertures.
     *
     * The NV2A block above is not the only hardware the title touches
     * directly. The southbridge devices live higher up:
     *
     *   0xFE800000  APU (audio processing unit)
     *   0xFEC00000  AC97
     *   0xFED00000  USB0 / USB1
     *   0xFEF00000  NIC
     *
     * Halo faults reading 0xFED00000 during input initialisation -- the XDK's
     * USB code talks to the host controller's registers rather than going
     * through a driver. Back the whole span as plain RAM for the same reason
     * the NV2A aperture is backed: a read of zero is survivable, a fault is
     * not.
     *
     * ponytail: no register semantics anywhere in here. If something spins
     * waiting for a bit to set, extend the NV2A ack thread's table rather than
     * emulating the device.
     */
    {
        int mcpx_at_base = layout_va_fits(XBOX_MCPX_BASE, XBOX_MCPX_SIZE);
        uintptr_t mcpx_native = XBOX_MCPX_BASE + g_memory_offset;
        const char *mcpx_where = mcpx_at_base ? "" : " (32-bit host: not at base + VA)";
        g_mcpx_memory = mcpx_at_base
            ? layout_commit_at((LPVOID)mcpx_native, XBOX_MCPX_SIZE)
            : VirtualAlloc(NULL, XBOX_MCPX_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        g_mcpx_regs = g_mcpx_memory;
        if (g_mcpx_memory) {
            /* AC'97 codec ready.
             *
             * DirectSound resets the codec by setting a bit in 0xFEC0012C and
             * then polls 0xFEC00130 for bit 8 a thousand times waiting for the
             * codec to come up. On zeroed registers that bit never appears, so
             * the wait times out and DirectSoundCreate returns DSERR_NODRIVER
             * (0x88780078).
             *
             * That failure is not confined to audio. Wreckless initialises its
             * whole engine object behind `if (DirectSoundCreate() >= 0)`, so a
             * failed create skips the initialisation, leaves the object's table
             * pointer null, and the null propagates: a null-derived divisor
             * produces a NaN transform matrix, which produces a garbage index,
             * which crashes. Reporting the codec as present is what lets the
             * engine initialise at all.
             *
             * The aperture is plain memory, so setting the bit once is enough:
             * nothing clears it, and the poll reads it on the first pass. */
            #define MCPX_AC97_CODEC_STATUS 0x00400130u   /* 0xFEC00130 */
            #define MCPX_AC97_CODEC_READY  0x00000100u
            /* Opt-in, and not because it is wrong.
             *
             * Reporting the codec is the correct answer -- DSERR_NODRIVER is
             * not what hardware returns -- but it is only correct as far as it
             * goes. DirectSound then hands the audio DSP a command block in
             * RAM and spins until the DSP clears it, and there is no DSP here,
             * so the title trades a late crash for an early hang: 44 assets
             * loaded and then a fault, versus one asset and a stall in audio
             * init. Until the DSP handshake is answered, the honest default is
             * the failure that gets further, with the correct behaviour one
             * variable away. */
            if (getenv("RECOMP_AC97_READY")) {
                /* The APU's registers have to fault so they can be routed to
                 * the emulated APU, which is the half that answers the DSP
                 * handshake. Backed as plain memory the guest's writes go
                 * nowhere the APU can see, so it initialises and then waits
                 * forever. Only the APU's own 512K is unmapped: AC'97 above it
                 * stays plain memory, which is what the codec-ready bit needs.
                 *
                 * Enabled by the same variable, because neither half is any
                 * use without the other. */
                /* Registers and the VP only (0x00000-0x2FFFF). The GP and EP
                 * windows above them (0x30000-0x7FFFF) are the DSPs' own
                 * X/Y/P memories, which behave as RAM on hardware and which
                 * the APU model does not implement -- it drops writes there
                 * and reads back 0. Trapping them bought nothing, and cost a
                 * fault on any access the MMIO decoder cannot emulate:
                 * Burnout 3's DirectSound bulk-copies DSP memory with
                 * rep movsd, which the lifter lowers to a host memcpy, and
                 * that faulted at 0xFE830B78 with no way to resume. Plain
                 * memory keeps what the title writes. */
                enum { APU_TRAP_BYTES = MMIO_APU_TRAP_BYTES };
                DWORD old_protect;
                if (VirtualProtect((char *)g_mcpx_memory, APU_TRAP_BYTES,
                                   PAGE_NOACCESS, &old_protect))
                    g_apu_mmio_trapped = 1;
                if (g_apu_mmio_trapped)
                    fprintf(stderr, "  APU: 0x%08X..0x%08X trapped for MMIO"
                                    " (GP/EP DSP memory left as RAM)\n",
                            XBOX_MCPX_BASE, XBOX_MCPX_BASE + APU_TRAP_BYTES);
                *(volatile uint32_t *)((char *)g_mcpx_memory
                                       + MCPX_AC97_CODEC_STATUS)
                    |= MCPX_AC97_CODEC_READY;
                /* Before the trap is armed: this write would otherwise be
                 * the first thing to fault. */
                ac97_arm_write_trap();
                fprintf(stderr, "  AC97: codec reported ready at 0x%08X"
                                " (DirectSound will initialise)\n",
                        XBOX_MCPX_BASE + MCPX_AC97_CODEC_STATUS);
            }
            fprintf(stderr, "  MCPX device aperture: %u MB at Xbox VA "
                    "0x%08X (APU/AC97/USB/NIC, zeroed)%s\n",
                    XBOX_MCPX_SIZE / (1024 * 1024), XBOX_MCPX_BASE, mcpx_where);
        } else {
            fprintf(stderr, "  WARNING: MCPX aperture at 0x%08X failed "
                    "(error %lu); USB/audio register access will fault%s\n",
                    XBOX_MCPX_BASE, GetLastError(), mcpx_where);
        }
    }

    /* Flash ROM aperture -- see XBOX_FLASH_BASE for why. */
    {
        int flash_at_base = layout_va_fits(XBOX_FLASH_BASE, XBOX_FLASH_SIZE);
        uintptr_t flash_native = XBOX_FLASH_BASE + g_memory_offset;
        const char *flash_where = flash_at_base ? "" : " (32-bit host: not at base + VA)";
        g_flash_memory = flash_at_base
            ? layout_commit_at((LPVOID)flash_native, XBOX_FLASH_SIZE)
            : VirtualAlloc(NULL, XBOX_FLASH_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (g_flash_memory) {
            fprintf(stderr, "  Flash ROM aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, not a real BIOS image)%s\n",
                    XBOX_FLASH_SIZE / (1024 * 1024), XBOX_FLASH_BASE, flash_where);
        } else {
            fprintf(stderr, "  WARNING: flash aperture at 0x%08X failed "
                    "(error %lu); a title reading flash will fault%s\n",
                    XBOX_FLASH_BASE, GetLastError(), flash_where);
        }
    }

    if (g_nv2a_memory) {
        xbox_Nv2aAckStart();
    }

    /*
     * Allocate a page at Xbox kernel address space (0x80010000).
     *
     * RenderWare's Xbox driver code (xbcache.c) reads MEM32(0x8001003C)
     * to parse the Xbox kernel's PE header and find the INIT section for
     * CPU cache line sizing. On PC, we provide a minimal fake PE header
     * with 0 sections so the function gracefully skips the cache init.
     *
     * The actual native address is 0x80010000 + g_memory_offset.
     */
    {
        #define XBOX_KERNEL_BASE 0x80010000u
        #define KERNEL_PAGE_SIZE 4096
        /* Windows reserves at 64 KB granularity, and a placeholder piece is
         * carved at the same granularity, so ask for what the OS gives. */
#if defined(_WIN32)
        #define KERNEL_ALLOC_SIZE 0x10000
#else
        #define KERNEL_ALLOC_SIZE KERNEL_PAGE_SIZE
#endif
        uintptr_t kernel_native = XBOX_KERNEL_BASE + g_memory_offset;
        /* Already committed if the contiguous window above succeeded -
         * 0x80010000 sits inside it - so just use that storage. */
        g_kernel_memory = g_contig_memory
            ? (void *)kernel_native
            : layout_commit_at((LPVOID)kernel_native, KERNEL_ALLOC_SIZE);
        if (g_kernel_memory) {
            /* Zero-fill then set e_lfanew = 0x80 (offset to PE header).
             * With the rest zeroed, NumberOfSections = 0 and the INIT
             * section search finds nothing, which is the safe path. */
            memset(g_kernel_memory, 0, KERNEL_PAGE_SIZE);
            *(uint32_t *)((uint8_t *)g_kernel_memory + 0x3C) = 0x80;  /* e_lfanew */
            fprintf(stderr, "  Kernel: fake PE header at Xbox VA 0x%08X (native %p)\n",
                    XBOX_KERNEL_BASE, g_kernel_memory);
        } else {
            fprintf(stderr, "  WARNING: could not map Xbox kernel VA 0x%08X\n",
                    XBOX_KERNEL_BASE);
        }
        #undef XBOX_KERNEL_BASE
        #undef KERNEL_PAGE_SIZE
        #undef KERNEL_ALLOC_SIZE
    }

    /* Initialize the dynamic heap. */
    fprintf(stderr, "  Heap: %u MB at Xbox VA 0x%08X-0x%08X\n",
            (unsigned)((XBOX_HEAP_TOP - XBOX_HEAP_BASE) / (1024 * 1024)),
            XBOX_HEAP_BASE, XBOX_HEAP_TOP);

    /*
     * Map mirror views of the 64 MB region.
     *
     * On retail Xbox, physical RAM wraps at 64 MB due to the 26-bit
     * address bus. Address 0x04070000 reads the same data as 0x00070000.
     * The RenderWare engine's memory walker crosses 64 MB and accesses
     * mirrored data for an extended walk covering 256+ MB of virtual
     * addresses. Game init code also writes large data structures past
     * 64 MB that on real hardware wrap into physical RAM.
     *
     * We map additional views of the SAME file mapping section at 64 MB
     * intervals. All views alias the same physical pages, so reads and
     * writes at any mirror address correctly access the base data.
     */
    {
        int mirrors_ok = 0;
        int num_mirrors = layout_num_mirrors(g_memory_size);
        /* The tiled aperture is a specific architectural alias -- physical RAM
         * a second time at 0xF0000000, which is where titles render -- while
         * these mirrors are a generic emulation of the address wrap. When the
         * mapped size is large enough that a mirror would cover 0xF0000000,
         * the mirror wins the address and the tiled mapping fails with
         * ERROR_INVALID_ADDRESS; Half-Life 2 then faults on its first surface
         * write. The specific alias is worth more than one wrap mirror, so
         * skip any that would overlap it.
         *
         * Guest addresses, not host: mirror m covers guest
         * (m + 1) * g_memory_size. */
        uint64_t tiled_lo = XBOX_TILED_BASE;
        uint64_t tiled_hi = tiled_lo + xbox_TiledApertureSize();

        for (int m = 0; m < num_mirrors; m++) {
            uintptr_t mirror_base = (uintptr_t)g_memory_base +
                                    (uintptr_t)(m + 1) * g_memory_size;
            uint64_t guest_lo = (uint64_t)(m + 1) * g_memory_size;
            uint64_t guest_hi = guest_lo + g_memory_size;

            if (guest_lo < tiled_hi && tiled_lo < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the tiled"
                                " aperture at 0x%08X\n",
                        m + 1, (unsigned)XBOX_TILED_BASE);
                continue;
            }
            /* The same goes for the contiguous window and the device
             * apertures, which are mapped above, before the mirrors. With
             * 128 MB (devkit) the 16th mirror lands on 0x80000000 exactly. */
            if (guest_lo < (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE
                    && XBOX_CONTIG_BASE < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the contiguous"
                                " window at 0x%08X\n",
                        m + 1, (unsigned)XBOX_CONTIG_BASE);
                continue;
            }
            if (guest_lo < (uint64_t)XBOX_FLASH_BASE + XBOX_FLASH_SIZE
                    && XBOX_NV2A_BASE < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the device"
                                " apertures at 0x%08X\n",
                        m + 1, (unsigned)XBOX_NV2A_BASE);
                continue;
            }
            /* Inside the reservation this hands back the slice we are about
             * to use; outside it (no reservation) this is a no-op on an
             * address we never held. When the span holds the whole window
             * (RECOMP_EXT_VMA), layout_map_view releases the slice itself:
             * freeing it here too would unmap it twice, and the second
             * munmap could take out another thread's mapping in the gap. */
            if (g_span_base && !g_span_whole_window)
                VirtualFree((LPVOID)mirror_base, g_memory_size, MEM_RELEASE);
            if (!g_mirror_views[m])     /* else mapped together with RAM */
                g_mirror_views[m] = layout_map_view(g_mapping_handle,
                                                    g_memory_size,
                                                    (LPVOID)mirror_base);
            if (g_mirror_views[m]) {
                mirrors_ok++;
                if (m + 1 < 32)
                    g_mirrors_mapped |= 1u << (m + 1);
            } else {
                fprintf(stderr, "  Mirror %d: FAILED at %p (error %lu)\n",
                        m + 1, (void *)mirror_base, GetLastError());
            }
        }
        fprintf(stderr, "  RAM mirror: %d/%d views mapped (covers %d MB)\n",
                mirrors_ok, num_mirrors,
                (int)((mirrors_ok + 1) * g_memory_size / (1024 * 1024)));
#if defined(RECOMP_ADDR_MASK) && !defined(RECOMP_IDENTITY_LAYOUT)
        /* Folded addresses keep everything below the mask's RAM half as it
         * is, so the mirrors inside it are part of RAM's folded image (with
         * 128 MB, guest 0x08000000..0x0FFFFFFF). Without them a folded access
         * there would miss; say so loudly rather than run wrong. (The
         * identity layout has its guest pool there instead.) */
        {
            uint32_t half = ((uint32_t)(RECOMP_ADDR_MASK) & 0x7FFFFFFFu) + 1u;
            uint32_t m, need = (uint32_t)(half / g_memory_size);
            for (m = 1; m < need && m < 32; m++)
                if (!(g_mirrors_mapped >> m & 1u))
                    fprintf(stderr, "  [ADDRMASK] WARNING: mirror %u (guest 0x%08X) is inside"
                            " the folded RAM range but did not map; folded accesses there fault\n",
                            m, (unsigned)(m * g_memory_size));
        }
#endif
    }

    /* Guest address space above the mirrors, for titles that ask for a specific
     * high address. RECOMP_EXT_VMA; a no-op without it. Straight after the
     * mirrors, while a fixed host address is still likely to be free. */
    {
        uint64_t mirror_top = (uint64_t)g_memory_size
                            * (1u + (unsigned)layout_num_mirrors(g_memory_size));
        uint64_t ext = ext_vma_span(mirror_top);

        /* guest_vmem reserves its range itself, with a plain fixed-address
         * reservation, and only where the host reports it free. Our own hold
         * on that range has to go first: on Windows the 4 GB placeholder
         * window covers it, on POSIX the span above. Nothing happens here
         * with the switch off. */
        if (ext) {
            uintptr_t host = (uintptr_t)(mirror_top + (uint64_t)g_memory_offset);
#if defined(_WIN32)
            if (win_in_window(host, (size_t)ext)) {
                win_split_placeholder(host, (size_t)ext);
                VirtualFree((LPVOID)host, 0, MEM_RELEASE);
            }
#else
            if (g_span_base && host >= (uintptr_t)g_span_base
                    && host + ext <= (uintptr_t)g_span_base + g_span_size)
                VirtualFree((LPVOID)host, (SIZE_T)ext, MEM_RELEASE);
#endif
        }
#if defined(RECOMP_IDENTITY_LAYOUT)
        (void)mirror_top;
        guest_vmem_init_identity((uint32_t)g_memory_size, XBOX_IDENTITY_POOL_TOP);
#elif defined(RECOMP_ADDR_MASK)
        (void)mirror_top;
        guest_vmem_init_alias(g_memory_offset, (uint32_t)g_memory_size, g_mirrors_mapped);
#else
        guest_vmem_init(g_memory_offset, g_memory_size, mirror_top);
#endif
    }

    /*
     * Tiled / write-combined aperture at 0xF0000000.
     *
     * The NV2A exposes physical RAM a second time here and titles render
     * through it. Wreckless's first surface write goes to guest 0xF1954000 --
     * the tiled alias of physical 0x01954000, already inside our RAM -- and
     * faulted because nothing was mapped there.
     *
     * A view of the same section rather than fresh storage: the title writes a
     * surface through the tiled address and reads it back through the normal
     * one, so the two have to be the same bytes. That is the whole reason the
     * RAM lives in a file mapping.
     */
    {
        uintptr_t tiled_native = XBOX_TILED_BASE + g_memory_offset;
        size_t tiled_size = xbox_TiledApertureSize();

        /* A view of the CONTIGUOUS window, not of RAM.
         *
         * On hardware all three -- physical P, 0x80000000+P and 0xF0000000+P
         * -- are one and the same memory. Here they cannot be: the XBE image
         * is loaded at its own VA in the RAM mapping, so aliasing the
         * contiguous window onto RAM would drop a title's pinned physical
         * pools on top of its own code (Halo pins 3.4 MB at 0x61000, which is
         * inside its image). The contiguous window therefore has separate
         * storage, and the question becomes which of the two the tiled
         * aperture should be a view of.
         *
         * It is the contiguous one. A tiled address is a GPU surface address
         * by construction, and GPU surfaces come from
         * MmAllocateContiguousMemory -- so the pairing that has to hold is
         * tiled to contiguous. Against RAM instead, Half-Life 2's loader wrote
         * every decoded video frame through 0xF1C63000 while D3D sampled the
         * texture at 0x81C63000, and the sampler read zeros: 1.8 billion black
         * pixels rasterised, perfectly, from an empty texture.
         */
        if (!layout_va_fits(XBOX_TILED_BASE, tiled_size)) {
            /* On 32-bit host the top Xbox windows wrap around, so don't map
             * the tiled aperture at base + VA. Fold it onto the contiguous
             * window later. */
            g_tiled_view = NULL;
            g_tiled_size = 0;
            if (g_contig_memory == (void *)(uintptr_t)(XBOX_CONTIG_BASE + g_memory_offset))
                guest_dirty_init(g_contig_memory, XBOX_CONTIG_SIZE, NULL, 0);
            fprintf(stderr, "  Tiled aperture: not mapped on a 32-bit host"
                    " (folded onto the contiguous window)\n");
        } else {
            if (tiled_size > XBOX_CONTIG_SIZE)
                tiled_size = XBOX_CONTIG_SIZE;
            g_tiled_view = g_contig_mapping
                ? layout_map_view(g_contig_mapping, tiled_size,
                                  (LPVOID)tiled_native)
                : NULL;
            g_tiled_size = g_tiled_view ? tiled_size : 0;
            /* Write tracking for GPU back ends (guest_dirty.h) over the
             * contiguous window and this alias of it. Nothing is protected
             * until a back end watches a range. */
            if (g_contig_memory == (void *)(uintptr_t)(XBOX_CONTIG_BASE + g_memory_offset))
                guest_dirty_init(g_contig_memory, XBOX_CONTIG_SIZE, g_tiled_view, g_tiled_size);
            if (g_tiled_view) {
                /* Prove the alias rather than assert it. Everything the title
                 * renders goes through this window and is read back through the
                 * physical address, so if the two are not the same bytes the GPU
                 * sees empty buffers and the screen stays black -- with nothing
                 * anywhere to say why. One write and one read turns that into a
                 * startup line. Only when the contiguous window is where it
                 * should be: if it fell back or failed, reading it would fault. */
                if (g_contig_memory !=
                        (void *)(uintptr_t)(XBOX_CONTIG_BASE + g_memory_offset)) {
                    fprintf(stderr, "  WARNING: tiled aperture alias not checked:"
                            " contiguous window is not mapped\n");
                } else {
                    volatile uint32_t *via_tiled =
                        (volatile uint32_t *)((uintptr_t)(XBOX_TILED_BASE + 0x1000)
                                              + g_memory_offset);
                    volatile uint32_t *via_contig =
                        (volatile uint32_t *)((uintptr_t)(XBOX_CONTIG_BASE + 0x1000)
                                              + g_memory_offset);
                    uint32_t saved = *via_contig;

                    *via_tiled = 0xA5C30F17u;
                    if (*via_contig != 0xA5C30F17u)
                        fprintf(stderr, "  WARNING: tiled aperture does NOT alias"
                                " the contiguous window (wrote A5C30F17, read"
                                " %08X) -- the GPU will sample empty textures\n",
                                *via_contig);
                    else
                        fprintf(stderr, "  Tiled aperture alias verified"
                                " (tiled 0x%08X == contiguous 0x%08X)\n",
                                XBOX_TILED_BASE, XBOX_CONTIG_BASE);
                    *via_contig = saved;
                }
                fprintf(stderr, "  Tiled aperture: %u MB at Xbox VA 0x%08X"
                        " (aliases the contiguous window)\n",
                        (unsigned)(g_memory_size / (1024 * 1024)),
                        XBOX_TILED_BASE);
            } else {
                fprintf(stderr, "  WARNING: tiled aperture at 0x%08X failed"
                        " (error %lu); rendering writes will fault\n",
                        XBOX_TILED_BASE, GetLastError());
            }
        }
    }

#if defined(_WIN32)
    if (g_win_window_size)
        win_settle_placeholders();
#endif
    xbox_WatchInit();
    fprintf(stderr, "xbox_MemoryLayoutInit: complete\n");
    return TRUE;
}

/*
 * Make every RAM mirror read-only, for finding writes that reach low memory
 * through an alias.
 *
 * Xbox RAM is visible at 28 virtual addresses that alias the same pages, so a
 * store to 0x04000004 changes Xbox VA 4 without ever touching VA 4. Both a
 * page-protection watchpoint and a DR0 hardware watchpoint on VA 4 therefore
 * report nothing while the memory demonstrably changes -- which is exactly
 * what happened chasing Halo's fs:[4] corruption.
 *
 * Debug aid, not part of normal startup: a title that legitimately writes
 * through a mirror will fault here too, and the fault address names the alias
 * and the code.
 */
void xbox_ProtectMirrorsForDebug(void)
{
    int n = 0;
    for (int m = 0; m < LAYOUT_MIRRORS_MAX; m++) {
        DWORD old;
        if (g_mirror_views[m] &&
            VirtualProtect(g_mirror_views[m], g_memory_size,
                           PAGE_READONLY, &old)) {
            n++;
        }
    }
    fprintf(stderr, "  Mirrors: %d/%d made read-only (debug)\n",
            n, XBOX_NUM_MIRRORS);
}

void xbox_MemoryLayoutShutdown(void)
{
    if (g_kernel_memory) {
        VirtualFree(g_kernel_memory, 0, MEM_RELEASE);
        g_kernel_memory = NULL;
    }
    if (g_nv2a_ack_thread) {
        InterlockedExchange(&g_nv2a_ack_stop, 1);
        WaitForSingleObject(g_nv2a_ack_thread, 1000);
        CloseHandle(g_nv2a_ack_thread);
        g_nv2a_ack_thread = NULL;
    }
    if (g_nv2a_kick_thread) {
        WaitForSingleObject(g_nv2a_kick_thread, 1000);
        CloseHandle(g_nv2a_kick_thread);
        g_nv2a_kick_thread = NULL;
    }
    pfb_trap_disarm();
    if (g_nv2a_memory) {
        VirtualFree(g_nv2a_memory, 0, MEM_RELEASE);
        g_nv2a_memory = NULL;
    }
    /* Unmap mirror views first */
    for (int m = 0; m < LAYOUT_MIRRORS_MAX; m++) {
        if (g_mirror_views[m]) {
            UnmapViewOfFile(g_mirror_views[m]);
            g_mirror_views[m] = NULL;
        }
    }
    /* Unmap base view (none in the identity layout: the image stays) */
    if (g_memory_base) {
        UnmapViewOfFile(g_memory_base);
        g_memory_base = NULL;
        g_memory_size = 0;
    }
    g_memory_ready = 0;
    /* The apertures. Left mapped, a second init cannot place them: the first
     * run still owns 0x80000000, 0xFD000000, 0xFE800000, 0xFF000000 and the
     * tiled alias, and every one of those comes back as "failed" while init
     * still returns TRUE because they are best-effort. The result is a layout
     * that looks initialised and has no device apertures at all. */
    if (g_tiled_view) {
        UnmapViewOfFile(g_tiled_view);
        g_tiled_view = NULL;
    }
    if (g_contig_memory) {
#if defined(_WIN32)
        /* Usually a view of g_contig_mapping, which VirtualFree cannot
         * release. Committed memory only when that view failed. */
        if (!UnmapViewOfFile(g_contig_memory))
#endif
        VirtualFree(g_contig_memory, 0, MEM_RELEASE);
        g_contig_memory = NULL;
    }
#if defined(_WIN32)
    if (g_contig_mapping) {
        CloseHandle(g_contig_mapping);
        g_contig_mapping = NULL;
    }
#endif
    if (g_mcpx_memory) {
        VirtualFree(g_mcpx_memory, 0, MEM_RELEASE);
        g_mcpx_memory = NULL;
    }
    if (g_flash_memory) {
        VirtualFree(g_flash_memory, 0, MEM_RELEASE);
        g_flash_memory = NULL;
    }

    /* Close file mapping handle */
    if (g_mapping_handle) {
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
    }

    guest_vmem_shutdown();

    /* Whatever is left of the base+mirrors reservation. The views carved out
     * of it are already unmapped above; this releases the range itself. */
    if (g_span_base) {
        VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
        g_span_base = NULL;
        g_span_size = 0;
        g_span_whole_window = 0;
    }
#if defined(_WIN32)
    /* The rest of the Windows guest window: the leftover placeholders and
     * reservations between the windows released above. */
    if (g_win_window_size)
        win_release_window();
#endif
    fprintf(stderr, "xbox_MemoryLayoutShutdown: released\n");
}

/* Bump allocator for pure address-space reservations, above RAM.
 *
 * A MEM_RESERVE costs no memory on real hardware -- it takes address space out
 * of a 4 GB range, not pages out of the 64 MB the console has -- so titles
 * reserve far more than exists and commit a fraction. Satisfying that out of
 * the RAM heap does not work: Half-Life 2 asks for 128 MB and then 200 MB, and
 * clamping those to what the heap can back left it sub-allocating across a
 * range it believed it owned, walking past the top of RAM and aliasing low
 * memory through the mirrors.
 *
 * So reservations come from the mapped space *above* RAM instead. Those pages
 * are already backed and distinct, nothing else hands them out, and a commit
 * inside one is a no-op because it is real memory already.
 *
 * Returns 0 when the mapping is no larger than RAM -- the default for titles
 * that never call xbox_SetMapSize -- which leaves the old behaviour untouched.
 *
 * ponytail: a bump allocator with no free. A reservation is address space, the
 * range is large, and a title that reserves and releases repeatedly would need
 * a real allocator; none has yet.
 */
static uint32_t g_reserve_next;

uint32_t xbox_ReserveAlloc(uint32_t size, uint32_t align)
{
    uint32_t base;

    if (g_memory_size <= g_xbox_total_ram || size == 0)
        return 0;
    if (!align)
        align = 4096;
    if (!g_reserve_next)
        g_reserve_next = (uint32_t)g_xbox_total_ram;

    base = (g_reserve_next + align - 1) & ~(align - 1);
    if ((size_t)base + size > g_memory_size)
        return 0;
    g_reserve_next = base + size;
    return base;
}

BOOL xbox_IsXboxAddress(uintptr_t address)
{
    return (address >= XBOX_BASE_ADDRESS &&
            address < XBOX_BASE_ADDRESS + g_memory_size);
}

void *xbox_GetMemoryBase(void)
{
    return g_memory_base;
}

int xbox_MemoryLayoutReady(void)
{
    return g_memory_ready;
}

uint32_t xbox_XbeHeaderMagic(void)
{
    return g_xbe_magic;
}

ptrdiff_t xbox_GetMemoryOffset(void)
{
    return g_memory_offset;
}

/* ── Dynamic heap allocator ────────────────────────────────
 *
 * Simple bump allocator for MmAllocateContiguousMemory and similar.
 * Returns Xbox VAs within the mapped region so MEM32() works correctly.
 * No free support (bump-only for now).
 */
/* Not a static initializer: the heap base is only known once the image is
 * loaded (xbox_heap_reset_base, from xbox_MemoryLayoutInit). */
static uint32_t g_heap_next = 0;

/* The heap's bump pointer: the highest guest address it has handed out. */
uint32_t xbox_HeapHighWater(void)
{
    return g_heap_next;
}

static void xbox_heap_reset_base(void)
{
    g_heap_next = XBOX_HEAP_BASE;
}

static int g_heap_alloc_count = 0;

/* Block table backing xbox_HeapFree. A bump pointer alone never reclaims,
 * which is fine for a title that allocates once and fatal for a debug build
 * that churns. Flat array rather than an intrusive list: allocations come back
 * in bump order, so index order is address order and coalescing is a
 * neighbour check. */
#define XBOX_HEAP_MAX_BLOCKS 65536
/* `named`: MmGetPhysicalAddress was given an address inside this live block
 * (xbox_PhysNoteRamName); cleared whenever the block is handed out or freed. */
static struct { uint32_t addr; uint32_t size; uint8_t free; uint8_t named; }
    g_heap_blocks[XBOX_HEAP_MAX_BLOCKS];
static int g_heap_block_count = 0;

/* Guest threads allocate at once (audio, movie and streaming threads next to
 * the main one), and the table above is shared state. */
static SRWLOCK g_heap_lock = SRWLOCK_INIT;

/* Bumped after every change to the table (a block allocated, freed, merged
 * or named), so a reader can keep its last answer while this is unchanged
 * (xbox_PhysRamNamedAt). */
static volatile LONG g_heap_gen;

/* RECOMP_HEAP_RECLAIM: give memory back properly.
 *
 * Reuse below hands a whole freed block to whatever asks next, however small,
 * and freeing skips over the empty slots that merging leaves behind, so a
 * title that allocates and frees a lot drains the heap far faster than it
 * uses it. Fixing that changes which address every later allocation gets, in
 * every title that ever frees, so it is off unless asked for. Read once: the
 * heap is hit constantly and the answer does not change. */
int xbox_HeapReclaimEnabled(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("RECOMP_HEAP_RECLAIM") != NULL;
    return on;
}

/* Insert a free block at index `at`, keeping address order. Reuses an empty
 * slot (size 0, left behind by coalescing) when one is already there. */
static int heap_insert_free(int at, uint32_t addr, uint32_t size)
{
    if (!(at < g_heap_block_count && g_heap_blocks[at].size == 0)) {
        if (g_heap_block_count >= XBOX_HEAP_MAX_BLOCKS)
            return 0;
        memmove(&g_heap_blocks[at + 1], &g_heap_blocks[at],
                (size_t)(g_heap_block_count - at) * sizeof g_heap_blocks[0]);
        g_heap_block_count++;
    }
    g_heap_blocks[at].addr = addr;
    g_heap_blocks[at].size = size;
    g_heap_blocks[at].free = 1; g_heap_blocks[at].named = 0;
    /* The empty slots after a reused one kept addresses from inside the block
     * that was carved, which can be below `addr` now. Left there they break
     * the address order heap_block_at searches by: DOAX's replayed movie ring
     * sat at the front of such a block, lookups in its second half found the
     * free remainder (not named), and the APU read those pages from the
     * window instead of the RAM the title wrote. */
    for (int j = at + 1; j < g_heap_block_count && g_heap_blocks[j].size == 0 &&
                         g_heap_blocks[j].addr < addr; j++)
        g_heap_blocks[j].addr = addr;
    return 1;
}

/* Take exactly `size` bytes, aligned, out of free block `i`; what is left in
 * front of and behind the piece stays free. Returns 0 when the block has no
 * room for them. Caller holds g_heap_lock. */
static uint32_t heap_carve_block(int i, uint32_t size, uint32_t alignment)
{
    uint32_t a, start, end, front, back;
    if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size)
        return 0;
    a = g_heap_blocks[i].addr;
    start = (a + alignment - 1) & ~(alignment - 1);
    end = a + g_heap_blocks[i].size;
    if (start + size > end || start + size < start)
        return 0;   /* not enough room once aligned */
    front = start - a;
    back = end - (start + size);
    if (front && !heap_insert_free(i, a, front))
        return 0;   /* table full: leave this block alone */
    if (front)
        i++;        /* the taken piece moved up one slot */
    g_heap_blocks[i].addr = start;
    g_heap_blocks[i].size = size;
    g_heap_blocks[i].free = 0; g_heap_blocks[i].named = 0;
    if (back && !heap_insert_free(i + 1, start + size, back))
        g_heap_blocks[i].size += back;   /* table full: keep it attached */
    memset((void *)((uintptr_t)start + g_memory_offset), 0, size);
    return start;
}

/* The same, out of the first free block that has room. */
static uint32_t heap_carve_free(uint32_t size, uint32_t alignment)
{
    for (int i = 0; i < g_heap_block_count; i++) {
        uint32_t r = heap_carve_block(i, size, alignment);
        if (r)
            return r;
    }
    return 0;
}

/*
 * Simulated stacks for spawned threads.
 *
 * The main thread owns the top of the XBOX_STACK region and grows down; worker
 * stacks are carved from the bottom upward so the two cannot meet until the
 * whole 8 MB is gone. Xbox VAs, not host memory: recompiled code addresses its
 * stack through MEM32() like any other Xbox pointer.
 */
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

#define XBOX_THREAD_STACK_SIZE  (512 * 1024)
/* Live workers at once. The console has no such limit, only memory; this one
 * catches runaway thread creation, and a title past it stops with a message
 * (kernel_bridge.c). Eight was too few for an engine with a pool of I/O and
 * streaming workers (ten alive at boot). */
#define XBOX_MAX_THREAD_STACKS  32

static int g_thread_stacks_used = 0;

void xbox_ThreadStackCounts(int *live, int *cap)
{
    *live = g_thread_stacks_used;
    *cap = XBOX_MAX_THREAD_STACKS;
}

/* A TIB and TLS block for a newly spawned guest thread.
 *
 * A TIB is per-thread on the console and was per-process here: one address,
 * 0x1000, for everyone. Two things live in it that must not be shared. fs:[0]
 * is the SEH chain head, so two threads unwinding at once walk each other's
 * frames. fs:[4] points at the image's TLS block, whose slot 0 is the CRT's
 * per-thread data -- errno, the locale, and the bookkeeping _lock() uses to
 * decide who owns which lock.
 *
 * Half-Life 2 deadlocked on the last of those: two threads inside _lock(),
 * each holding the CRT lock the other was waiting for, because "which thread
 * am I" was a single shared answer.
 *
 * The new block is a copy of the template the loader built, so a thread starts
 * with the image's initialised thread-local data rather than zeros, and its
 * own per-thread structure behind slot 0.
 */
uint32_t xbox_AllocThreadTib(void)
{
    /* XBOX_VA is scoped to the loader; the same arithmetic, spelled here. */
    #define TIB_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
    const uint32_t tib_size = 0x40;
    uint32_t tib, block, thread_data, total;

    if (!g_tls_total)
        return 0;                    /* image has no TLS; nothing to copy */

    total = g_tls_total;
    tib = xbox_HeapAlloc(tib_size + total + g_tls_thread_size, 16);
    if (!tib)
        return 0;
    block       = tib + tib_size;
    thread_data = block + total;

    /* The TIB itself, copied so stack bounds and the fields the title filled
     * in are inherited, then the three that must not be. */
    memcpy(TIB_VA(tib), TIB_VA(XBOX_TIB_MAIN), tib_size);
    memcpy(TIB_VA(block), TIB_VA(g_tls_template_va), total);
    memset(TIB_VA(thread_data), 0, g_tls_thread_size);

    *(uint32_t *)TIB_VA(tib + 0x00) = 0xFFFFFFFFu;   /* own SEH chain    */
    *(uint32_t *)TIB_VA(block)      = thread_data;   /* slot 0           */
    *(uint32_t *)TIB_VA(tib + 0x04) = block + total; /* fs:[4], see above*/
    /* KPCR.Irql is this thread's level, not the main thread's at the copy:
     * it is only rewritten when the level changes, so a thread that never
     * raises kept a raised level and CRT checks at fs:[0x24] bug-checked. */
    *(uint8_t  *)TIB_VA(tib + 0x24) = (uint8_t)xbox_IrqlCurrent();

    return tib;
    #undef TIB_VA
}

uint32_t xbox_AllocThreadStack(void)
{
    uint32_t base;

    if (g_thread_stacks_used >= XBOX_MAX_THREAD_STACKS) {
        return 0;
    }

    /* From the heap, not from XBOX_STACK_BASE.
     *
     * The stack region begins at 0x00780000, which is fine only while the
     * title's image ends below that. Half-Life 2's image runs to 0x009B68C0,
     * so the first thread stack (0x00780000..0x00800000) landed inside its
     * .rdata and .data: the worker spawned during engine init wrote its
     * frames over the game's own static data. Nothing faults -- the pages are
     * mapped and writable -- so it shows up later as globals that were
     * correct when written and wrong when read.
     *
     * The heap already starts above the image and knows how big it is, so
     * taking slices from it is correct for any image size instead of only
     * for small ones.
     */
    base = xbox_HeapAlloc(XBOX_THREAD_STACK_SIZE, 4096);
    if (!base)
        return 0;
    g_thread_stacks_used++;

    /* Top of the slice, 16-byte aligned, growing down. */
    return base + XBOX_THREAD_STACK_SIZE - 16;
}

/* Give a worker's stack back when the worker ends.
 *
 * The counter used to only ever go up, so a title that creates and destroys
 * threads ran the pool dry no matter how few were alive at once. The Xbox
 * Dashboard spawns one worker per ambient WAV and terminates it before loading
 * the next; after XBOX_MAX_THREAD_STACKS files the pool was empty and
 * PsCreateSystemThreadEx fell back to running the worker inline. That fallback
 * is a deadlock here rather than a slowdown: the worker ran to completion
 * before the caller reached its wait, so the main thread then waited forever on
 * events whose only signaller had already finished. It looked like an audio
 * hang, three layers away from the cause.
 *
 * Takes the value AllocThreadStack returned, so callers never do the arithmetic.
 */
void xbox_FreeThreadStack(uint32_t stack_top)
{
    if (!stack_top)
        return;
    xbox_HeapFree(stack_top + 16 - XBOX_THREAD_STACK_SIZE);
    if (g_thread_stacks_used > 0)
        g_thread_stacks_used--;
}

/* Page allocator over the contiguous window mapped at XBOX_CONTIG_BASE.
 *
 * MmAllocateContiguousMemory hands back physical memory, and on Xbox physical
 * page P is visible at 0x80000000 + P. Drivers rely on that being an exact
 * round trip: Xbox D3D writes its pushbuffer position to the NV2A as
 * `VA & 0x0FFFFFFF` and reads the GPU's position back as `GET | 0x80000000`,
 * then compares the two. That holds for any address in this window and for
 * nothing in the general heap, whose position depends on what the title
 * reserved first -- Half-Life 2 reserves 128 MB and then 200 MB before D3D
 * allocates its pushbuffer, which put the buffer at 0x15782000 and left the
 * engine comparing 0x857844C0 against it forever.
 *
 * A first-fit page allocator: one byte of state per 4 KB page, plus the
 * length of each allocation at its first page. 16,384 pages, so a linear scan
 * is cheap next to the memset every allocation already does. Honours the
 * alignment and the physical [lowest, highest] range of
 * MmAllocateContiguousMemoryEx, which a bump pointer cannot: a request limited
 * to the low 16 MB fails once the pointer has passed it, however much below
 * it is free. XBOX_GPU_INSTANCE_DEFAULT stays carved off the top for the
 * GPU-instance bridge.
 *
 * Freed blocks are reused (contig_reclaim, below; RECOMP_CONTIG_RECLAIM=0
 * keeps every block forever, the old behaviour). Contiguous blocks are also
 * every texture and vertex buffer a D3D title creates, and those come and go
 * with the scene; a title that frees and reallocates them as each texture
 * pack loads runs the 64 MB window out when frees are ignored.
 *
 * Locked: textures are created from loader threads as well as the main one. */
#define CONTIG_PAGE       4096u
#define CONTIG_PAGES      (XBOX_CONTIG_SIZE / CONTIG_PAGE)
#define CONTIG_PAGES_MAX  (XBOX_CONTIG_SIZE_MAX / CONTIG_PAGE)   /* table sizes */
#define CONTIG_USABLE     ((XBOX_CONTIG_SIZE - XBOX_GPU_INSTANCE_DEFAULT) / CONTIG_PAGE)

/* The last megabyte below 16 MB is kept for requests that must sit there.
 *
 * Some buffers have to be below 16 MB because the GPU addresses them with a
 * 24-bit offset. XDK D3D's EndVisibilityTest allocates its report pages with
 * MmAllocateContiguousMemoryEx(0x1000, 0, 0xFFFFFF, ...), the first time each
 * page of 256 tests is used. The console kernel fills contiguous memory from
 * the top, so low memory is still free when that call comes. This arena fills
 * it from the bottom, so a few minutes into one title the low 16 MB was full (26 MB
 * in use, all of it starting at 0). Every report-page call failed, 700 to 1,900
 * times a run, EndVisibilityTest returned E_OUTOFMEMORY, and
 * GetVisibilityTestResult read its results through a NULL page.
 *
 * Allocating from the top would match the console, but it would move every
 * surface and buffer the logs and tools name by address (a title's back
 * buffers, for one). Keeping one megabyte back
 * changes nothing that is placed below 15 MB. A request whose range ends
 * below 16 MB can use the reserve; any other request skips it. */
#define CONTIG_LOW_RESERVE_START ((15u << 20) / CONTIG_PAGE)
#define CONTIG_LOW_RESERVE_END   ((16u << 20) / CONTIG_PAGE)

/* Physical page 0 is never handed out. The real kernel keeps it, and the
 * XDK's USB stack relies on that: XPP carves its host controller structures
 * from a private 0xFE0-byte arena ending at 0x80001000, with no allocation
 * call at all. Handing that page to the
 * title's first MmAllocateContiguousMemory -- XAPI's launch data page --
 * let whichever wrote last win, and the pad enumerated or not depending on
 * timing. Page 0 starts marked CONTIG_RESERVED: no allocation, claim or
 * range request (lowest=0 included) gets it, and the page map still reports
 * it as window memory, which is what a device resolving XPP's physical
 * addresses needs. */
#define CONTIG_RESERVED   2u

static uint8_t  g_contig_used[CONTIG_PAGES_MAX] = { CONTIG_RESERVED };
                                               /* 1 = page belongs to a block */
static uint32_t g_contig_len[CONTIG_PAGES_MAX];    /* pages, at a block's first page */
static uint32_t g_contig_pages_in_use;
static uint32_t g_contig_high = CONTIG_PAGE;   /* high-water mark, bytes */
static uint32_t g_contig_first_free = 1;       /* no free page below this */
static uint32_t g_contig_allocs, g_contig_frees;
static uint32_t g_contig_peak_pages;
static DWORD    g_contig_t0;
static volatile LONG g_contig_lock;

static void contig_lock(void)
{
    while (InterlockedCompareExchange(&g_contig_lock, 1, 0) != 0)
        SwitchToThread();
}

static void contig_unlock(void)
{
    InterlockedExchange(&g_contig_lock, 0);
}

/* Usage over time, at most a line per 2 MB of movement or per 1024 calls --
 * enough to see the arena breathe without a line per texture. Lock held. */
static void contig_report(const char *what, uint32_t va, uint32_t pages)
{
    static uint32_t last_pages, ops;
    uint32_t delta = g_contig_pages_in_use > last_pages
                   ? g_contig_pages_in_use - last_pages
                   : last_pages - g_contig_pages_in_use;

    if (!g_contig_t0)
        g_contig_t0 = GetTickCount();
    if (++ops > 16 && delta < 512 && (ops & 1023) != 0)
        return;
    last_pages = g_contig_pages_in_use;
    fprintf(stderr, "  [CONTIG] t=%.1fs %s 0x%08X %u KB: in use %u KB, "
            "peak %u KB, high-water %u KB (allocs=%u frees=%u)\n",
            (GetTickCount() - g_contig_t0) / 1000.0, what, va,
            pages * (CONTIG_PAGE / 1024),
            g_contig_pages_in_use * (CONTIG_PAGE / 1024),
            g_contig_peak_pages * (CONTIG_PAGE / 1024),
            g_contig_high / 1024, g_contig_allocs, g_contig_frees);
    fflush(stderr);
}

static void contig_take(uint32_t first, uint32_t n)
{
    uint32_t end = (first + n) * CONTIG_PAGE;

    memset(&g_contig_used[first], 1, n);
    g_contig_len[first] = n;
    g_contig_pages_in_use += n;
    if (g_contig_pages_in_use > g_contig_peak_pages)
        g_contig_peak_pages = g_contig_pages_in_use;
    if (end > g_contig_high)
        g_contig_high = end;
    while (g_contig_first_free < CONTIG_PAGES
           && g_contig_used[g_contig_first_free])
        g_contig_first_free++;
}

/* Whether page q may start or extend a new block.
 *
 * The first pass also keeps out of the loaded image's physical range. Here
 * the window and the RAM the image sits in are separate storage, so a block
 * placed at an image page gives one physical number two meanings, and a
 * device model holding only the number has to guess. Darkwatch's XPP lost
 * that guess both ways: a 1200 KB block at 0x0045C000 covered its .data
 * control-transfer buffer (0x004C20D4), and its OHCI descriptors, allocated
 * inside the block, resolved to the image and read back zero, so the pad
 * never enumerated. The console never has the overlap: its kernel keeps the
 * image's pages out of the pool. The second pass allows them, because an
 * image whose BSS runs past 48 MB would otherwise leave almost no window.
 *
 * Opt-in (RECOMP_CONTIG_AVOID_IMAGE=1): it moves every block above the
 * image, and game glue names some of them by address (a DSP doorbell, say). */
static int contig_avoid_image(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_CONTIG_AVOID_IMAGE");
        on = e && atoi(e) != 0;
    }
    return on;
}

static int contig_page_free(uint32_t q, int avoid_image)
{
    if (g_contig_used[q])
        return 0;
    return !(avoid_image && g_xbox_image_hi
             && q >= g_xbox_image_lo / CONTIG_PAGE
             && q < (g_xbox_image_hi + CONTIG_PAGE - 1) / CONTIG_PAGE);
}

uint32_t xbox_ContiguousAllocEx(uint32_t size, uint32_t alignment,
                                uint32_t phys_lo, uint32_t phys_hi)
{
    uint32_t n, align_pages, lo_page, limit, p, q, pass, result = 0;

    if (alignment < CONTIG_PAGE) alignment = CONTIG_PAGE;
    if (alignment & (alignment - 1)) {            /* round up to a power of 2 */
        uint32_t a = CONTIG_PAGE;
        while (a && a < alignment) a <<= 1;
        alignment = a ? a : 0x80000000u;
    }
    if (size == 0) size = 1;
    n = (uint32_t)(((uint64_t)size + CONTIG_PAGE - 1) / CONTIG_PAGE);
    align_pages = alignment / CONTIG_PAGE;

    /* Physical range -> page range. Highest is inclusive. */
    lo_page = (uint32_t)(((uint64_t)phys_lo + CONTIG_PAGE - 1) / CONTIG_PAGE);
    limit = (uint32_t)(((uint64_t)phys_hi + 1) / CONTIG_PAGE);
    if (limit > CONTIG_USABLE) limit = CONTIG_USABLE;

    contig_lock();
    if (lo_page < g_contig_first_free) lo_page = g_contig_first_free;
    for (pass = contig_avoid_image() ? 0 : 1; pass < 2 && !result; pass++) {
        int avoid = pass == 0;
        p = (lo_page + align_pages - 1) & ~(align_pages - 1);
        while ((uint64_t)p + n <= limit) {
            /* A request free to go above 16 MB steps over the low reserve. */
            if (limit > CONTIG_LOW_RESERVE_END && p < CONTIG_LOW_RESERVE_END
                    && p + n > CONTIG_LOW_RESERVE_START) {
                p = (CONTIG_LOW_RESERVE_END + align_pages - 1) & ~(align_pages - 1);
                continue;
            }
            for (q = p; q < p + n && contig_page_free(q, avoid); q++)
                ;
            if (q == p + n) {
                contig_take(p, n);
                result = XBOX_CONTIG_BASE + p * CONTIG_PAGE;
                break;
            }
            /* Skip the run that stopped us, then realign. */
            while (q < limit && !contig_page_free(q, avoid)) q++;
            p = (q + align_pages - 1) & ~(align_pages - 1);
        }
    }
    if (result) {
        g_contig_allocs++;
        contig_report("alloc", result, n);
    } else {
        uint32_t best = 0, run = 0;
        for (q = 0; q < CONTIG_USABLE; q++) {
            run = g_contig_used[q] ? 0 : run + 1;
            if (run > best) best = run;
        }
        fprintf(stderr, "  [CONTIG] arena exhausted (%u requested, align %u, "
                "phys 0x%08X..0x%08X; %u of %u KB in use, largest free run "
                "%u KB)\n", size, alignment, phys_lo, phys_hi,
                g_contig_pages_in_use * (CONTIG_PAGE / 1024),
                (unsigned)(CONTIG_USABLE * (CONTIG_PAGE / 1024)),
                best * (CONTIG_PAGE / 1024));
        fflush(stderr);
    }
    contig_unlock();

    /* Freed pages keep any protection the title gave them (MmSetAddressProtect):
     * make them writable before zeroing. Callers then apply what they asked for.
     *
     * They may also still be watched by a GPU back end (guest_dirty.h): the
     * last owner's vertices are mirrored on the GPU and the pages read-only
     * until written. Opening them here behind the tracking's back left it
     * believing they were still watched, so neither this zeroing nor the new
     * owner's data ever faulted: the GPU went on drawing the old contents.
     * Forza drew the previous car's vertices into the next one's model (a
     * spike from the roof) after a race in another car. Counting them as
     * written first unwatches them the way a fault would. */
    if (result) {
        DWORD old;
        guest_dirty_touch((void *)((uintptr_t)result + g_memory_offset), (size_t)n * CONTIG_PAGE);
        VirtualProtect((void *)((uintptr_t)result + g_memory_offset),
                       (size_t)n * CONTIG_PAGE, PAGE_READWRITE, &old);
        memset((void *)((uintptr_t)result + g_memory_offset), 0,
               (size_t)n * CONTIG_PAGE);
    }
    return result;
}

uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment)
{
    return xbox_ContiguousAllocEx(size, alignment, 0, 0xFFFFFFFFu);
}

/* A block the caller placed itself (MmAllocateContiguousMemoryEx with a range
 * exactly one allocation wide). Recorded so nothing else is handed the same
 * pages and so the matching free releases them. Pages already in use are
 * left to their owner, since the caller has been given them regardless; each
 * run of pages still free is claimed as its own block, so a partly overlapped
 * placement still keeps the rest from being handed out again. */
void xbox_ContiguousClaim(uint32_t va, uint32_t size)
{
    uint32_t first, n, q, run;

    if (va < XBOX_CONTIG_BASE || size == 0)
        return;
    first = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;
    n = (uint32_t)(((uint64_t)(va & (CONTIG_PAGE - 1)) + size + CONTIG_PAGE - 1)
                   / CONTIG_PAGE);
    if ((uint64_t)first + n > CONTIG_PAGES)
        return;
    contig_lock();
    for (q = first; q < first + n; q += run) {
        if (g_contig_used[q]) { run = 1; continue; }
        for (run = 0; q + run < first + n && !g_contig_used[q + run]; run++)
            ;
        contig_take(q, run);
        g_contig_allocs++;
        contig_report("claim", XBOX_CONTIG_BASE + q * CONTIG_PAGE, run);
    }
    contig_unlock();
}

/* Whether MmFreeContiguousMemory gives the block back: on unless
 * RECOMP_CONTIG_RECLAIM=0 (RECOMP_HEAP_RECLAIM keeps it on either way).
 *
 * The console's free returns the pages, and titles count on it for memory
 * they allocate and free all game long. XACT allocates every streamed cue's
 * buffer (36 KB, 16 KB aligned, through XMemAlloc -> XPhysicalAlloc) when
 * the cue is prepared and frees it when the stream ends; with frees ignored,
 * a racing title's music and ambience streams took 2 MB every lap until, ten
 * minutes in, the 64 MB window was full and every new stream was refused --
 * 60,000 refusals a minute and the frame rate halved. Freed pages are reused
 * by later requests only; live blocks keep their addresses. */
static int contig_reclaim(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_CONTIG_RECLAIM");
        on = xbox_HeapReclaimEnabled() || !e || atoi(e) != 0;
    }
    return on;
}

/* Release a block. Returns 1 if va is in the window, 0 if this arena never
 * handed it out -- the caller decides whether that is someone else's. */
int xbox_ContiguousFree(uint32_t va)
{
    static int warned;
    uint32_t first, n;

    if (va < XBOX_CONTIG_BASE
            || (uint64_t)va >= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return 0;
    /* Ours, but kept (RECOMP_CONTIG_RECLAIM=0): never reused, and 1 stops
     * the caller handing it to the general heap. */
    if (!contig_reclaim())
        return 1;
    first = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;

    contig_lock();
    n = (va & (CONTIG_PAGE - 1)) ? 0 : g_contig_len[first];
    if (!n) {
        contig_unlock();
        if (warned++ < 8) {
            fprintf(stderr, "  [CONTIG] free of 0x%08X: not the start of a "
                    "block, ignored\n", va);
            fflush(stderr);
        }
        return 0;
    }
    memset(&g_contig_used[first], 0, n);
    g_contig_len[first] = 0;
    g_contig_pages_in_use -= n;
    if (first < g_contig_first_free)
        g_contig_first_free = first;
    g_contig_frees++;
    contig_report("free", va, n);
    contig_unlock();
    return 1;
}

/* Bytes from va to the end of the block containing it, or 0 if va is not in
 * an allocated block -- the same convention as xbox_HeapBlockSize, and for
 * the same caller, MmQueryAllocationSize. */
uint32_t xbox_ContiguousBlockSize(uint32_t va)
{
    uint32_t page, first, result = 0;

    if (va < XBOX_CONTIG_BASE
            || (uint64_t)va >= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return 0;
    page = (va - XBOX_CONTIG_BASE) / CONTIG_PAGE;
    contig_lock();
    if (g_contig_used[page] == 1) {             /* not the reserved page 0 */
        first = page;
        while (first > 0 && !g_contig_len[first])
            first--;
        result = XBOX_CONTIG_BASE + (first + g_contig_len[first]) * CONTIG_PAGE
               - va;
    }
    contig_unlock();
    return result;
}

/* High-water mark of the window: everything below it was, at some point,
 * memory a MmAllocateContiguousMemory call returned.
 *
 * Lets a caller holding a physical address decide whether it names contiguous
 * memory this runtime allocated. The pushbuffer executor needs exactly that:
 * a surface offset is physical, and only the window makes it addressable.
 * Never decreases, so a freed-and-reused texture stays addressable. */
uint32_t xbox_ContiguousAllocatedBytes(void)
{
    return g_contig_high;
}

/* The in-use map, one byte per 4 KB page of the window: for a device model
 * (the APU) deciding whether a physical address names the window or RAM. */
const volatile uint8_t *xbox_ContiguousPageMap(void)
{
    return g_contig_used;
}

/* Bytes in use right now. */
uint32_t xbox_ContiguousInUseBytes(void)
{
    return g_contig_pages_in_use * CONTIG_PAGE;
}

/* Physical pages below 64 MB that MmGetPhysicalAddress has handed out for a
 * heap address, whose physical number is its virtual address.
 *
 * On the console a physical page is one page of RAM. Here the window and the
 * RAM below 64 MB are separate storage, and the arena above hands out
 * physical numbers that the heap and the image also use. So one number can
 * name two different pages, and a device given only the number cannot tell
 * which the title meant. A title that loads its sound effects and music
 * stream into the heap has DirectSound put each page's MmGetPhysicalAddress
 * into the voice's scatter-gather list; when those numbers fall inside a
 * block the arena has handed out, the APU read the window copy and played
 * whatever the window held there as PCM.
 *
 * MmGetPhysicalAddress is the one moment the runtime sees which copy the title
 * means, so it records RAM names here. Heap pages only: the image, its BSS and
 * the stacks are never freed, so a record there would never clear, and a
 * title's DirectSound voice array can sit at a window address whose number
 * falls inside a large image (see mcpx_apu_phys). The record is kept until the
 * heap frees the page. A window name does not clear it, because D3D names its
 * window pages all the time and the effect buffer in RAM is still live. If one
 * page holds live sound data in both copies, the APU picks RAM; this record
 * cannot tell them apart.
 *
 * Plain byte stores and loads. The APU thread may see a mark a voice-processor
 * pass late (or a cleared one a pass early); the title fills a buffer after
 * naming it and frees it after stopping the voice, so a stale read costs at
 * most one pass of one voice. */
static volatile uint8_t g_phys_ram_named[CONTIG_PAGES_MAX];

/* The heap block holding `va`, live or free, or -1 when none does. Index
 * order is address order (empty slots keep the address they had), so the
 * search finds the last slot starting at or below `va` and steps back over
 * empty ones. Caller holds g_heap_lock (shared is enough). */
static int heap_block_at(uint32_t va)
{
    int lo = 0, hi = g_heap_block_count - 1, at = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (g_heap_blocks[mid].addr <= va) {
            at = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    for (; at >= 0; at--) {
        if (!g_heap_blocks[at].size)
            continue;
        /* Both ends: an empty slot left by a merge keeps its old address,
         * so the search can land past the block that holds va. */
        return va >= g_heap_blocks[at].addr &&
               (uint64_t)va < (uint64_t)g_heap_blocks[at].addr + g_heap_blocks[at].size ? at : -1;
    }
    return -1;
}

void xbox_PhysNoteRamName(uint32_t va)
{
    if (va >= XBOX_HEAP_BASE && va < XBOX_HEAP_TOP && va < XBOX_CONTIG_SIZE) {
        int i;
        g_phys_ram_named[va / CONTIG_PAGE] = 1;
        /* The block too: a page can hold the end of a window buffer and the
         * start of a heap block the title named, and only the block says
         * which bytes the name covers (xbox_PhysRamNamedAt). A byte store
         * under the shared lock: nothing moves the table meanwhile. */
        AcquireSRWLockShared(&g_heap_lock);
        i = heap_block_at(va);
        if (i >= 0 && !g_heap_blocks[i].free && !g_heap_blocks[i].named) {
            g_heap_blocks[i].named = 1;
            InterlockedIncrement(&g_heap_gen);
        }
        ReleaseSRWLockShared(&g_heap_lock);
    }
}

/* Whether physical byte `pa` is RAM the title named, at byte precision.
 *
 * The page map says a heap page was named; a page is 4 KB and is shared.
 * Def Jam: Fight for NY's six-channel mix buffer is a window allocation
 * whose last 344 bytes share their physical page with a heap block that
 * starts after them and that the title named (MmGetPhysicalAddress), so the
 * page map sent those bytes to RAM: the last 28 frames of every lap of the
 * buffer played whatever RAM held there, a click 20 times a second in the
 * opening scene. Here a named page only counts for the bytes inside a live
 * block that was named. Bytes the heap table does not place in a block keep
 * the page's answer, as before. */
int xbox_PhysRamPageNamed(uint32_t pa)
{
    return pa < XBOX_CONTIG_SIZE && g_phys_ram_named[pa / CONTIG_PAGE];
}

int xbox_PhysRamNamedAt(uint32_t pa)
{
    /* The APU asks for every voice fetch and GP DMA block. Each thread keeps
     * the range and answer of the block it last found for a page, in a slot
     * chosen by the page, while the table is unchanged, rather than taking
     * the lock and searching (a tenth of the GP worker's time). By page, not
     * by recency: the voice processor walks forty-odd voices in as many
     * blocks every frame, in the same order, which missed a one-entry memory
     * at nearly every fetch and a small least-recent one just as often. A
     * voice stays on one page for many frames. */
#define NAMED_CACHE 64
    static RECOMP_TLS struct { LONG gen; uint32_t lo, size; int named; } seen[NAMED_CACHE];
    unsigned k;
    int i, named;
    LONG gen;
    if (pa >= XBOX_CONTIG_SIZE || !g_phys_ram_named[pa / CONTIG_PAGE])
        return 0;
    gen = g_heap_gen;
    k = (pa / CONTIG_PAGE) % NAMED_CACHE;
    /* A slot never filled has size 0 and matches nothing. */
    if (seen[k].gen == gen && pa - seen[k].lo < seen[k].size)
        return seen[k].named;
    AcquireSRWLockShared(&g_heap_lock);
    gen = g_heap_gen;
    i = heap_block_at(pa);
    named = i < 0 || (!g_heap_blocks[i].free && g_heap_blocks[i].named);
    if (i >= 0) {
        seen[k].gen = gen;
        seen[k].lo = g_heap_blocks[i].addr;
        seen[k].size = g_heap_blocks[i].size;
        seen[k].named = named;
    }
    ReleaseSRWLockShared(&g_heap_lock);
    return named;
#undef NAMED_CACHE
}

/* A heap page's physical number in the first RAM mirror.
 *
 * The record above cannot settle one case: a live heap block the title named
 * and a live window buffer on the same physical numbers. Whichever copy the
 * APU picks, one of the two plays the other's bytes. In Def Jam: Fight for NY
 * the music stream is a window buffer; a string table 21 KB larger (a
 * translation) moved a named heap page over its numbers, and the stream read
 * RAM for those pages: about 1,300 one-slice gaps a minute in the opening
 * scene, heard as crackling.
 *
 * So the heap is not given those numbers at all. A heap page below 64 MB is
 * named va + the RAM size, which is where the first mirror shows the same
 * bytes; the console's memory controller wraps such an address back onto the
 * page too. The window keeps every number below 64 MB to itself, and each
 * device reads the right copy without a guess: the APU and the OHCI wrap the
 * alias (mcpx_apu_phys, bus_resolve), and the NV2A executor, finding it above
 * the window's high-water mark, reads it as a guest address in the mirror. The
 * OHCI cannot read it there: its bounds check admits RAM only below the mapped
 * size, so without the wrap XAPI's pad report buffer (a heap block) got no
 * reports and Splinter Cell's pad was dead from the first menu. With no
 * first mirror (a map too large for one) or RECOMP_PHYS_RAM_ALIAS=0 the name
 * is the identity and the record above decides, as before. */
uint32_t xbox_PhysRamAlias(void)
{
    static int alias = -1;
    if (alias < 0) {
        const char *e = getenv("RECOMP_PHYS_RAM_ALIAS");
        alias = (e && e[0] == '0' && !e[1]) ? 0 : 1;
        if (alias)
            fprintf(stderr, "  Physical names: heap pages below 64 MB alias"
                            " into the first RAM mirror\n");
    }
    return alias && g_mirror_views[0] && g_memory_size >= XBOX_CONTIG_SIZE &&
           g_memory_size <= 2u * XBOX_CONTIG_SIZE ? (uint32_t)g_memory_size : 0;
}

uint32_t xbox_PhysRamName(uint32_t va)
{
    if (va >= XBOX_HEAP_BASE && va < XBOX_HEAP_TOP && va < XBOX_CONTIG_SIZE) {
        uint32_t alias = xbox_PhysRamAlias();
        if (alias)
            return va + alias;
        xbox_PhysNoteRamName(va);
    }
    return va;
}

/* Heap block m is free (and merged with any free neighbours): its pages name
 * nothing now, except an edge page it shares with a live block. Index order is
 * address order, so the blocks that can share an edge page are the nearest
 * ones on either side; empty slots (size 0) and free blocks are stepped over.
 * Caller holds g_heap_lock. */
static void heap_forget_ram_names(int m)
{
    uint32_t lo = g_heap_blocks[m].addr;
    int64_t first, last;

    if (!g_heap_blocks[m].size)
        return;
    first = lo / CONTIG_PAGE;
    last = ((uint64_t)lo + g_heap_blocks[m].size - 1) / CONTIG_PAGE;
    for (int j = m - 1; j >= 0; j--) {
        if (!g_heap_blocks[j].size)
            continue;
        if ((uint64_t)g_heap_blocks[j].addr + g_heap_blocks[j].size <=
                (uint64_t)first * CONTIG_PAGE)
            break;
        if (!g_heap_blocks[j].free) {
            first++;
            break;
        }
    }
    for (int j = m + 1; j < g_heap_block_count; j++) {
        if (!g_heap_blocks[j].size)
            continue;
        if ((uint64_t)g_heap_blocks[j].addr >= (uint64_t)(last + 1) * CONTIG_PAGE)
            break;
        if (!g_heap_blocks[j].free) {
            last--;
            break;
        }
    }
    if (last >= (int64_t)CONTIG_PAGES)
        last = (int64_t)CONTIG_PAGES - 1;
    for (int64_t p = first; p <= last; p++)
        g_phys_ram_named[p] = 0;
}

const volatile uint8_t *xbox_PhysRamNameMap(void)
{
    return g_phys_ram_named;
}


static uint32_t heap_alloc_locked(uint32_t size, uint32_t alignment);

uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t r;

    AcquireSRWLockExclusive(&g_heap_lock);
    r = heap_alloc_locked(size, alignment);
    InterlockedIncrement(&g_heap_gen);
    ReleaseSRWLockExclusive(&g_heap_lock);
    return r;
}

static uint32_t heap_alloc_locked(uint32_t size, uint32_t alignment)
{
    uint32_t result;

    if (alignment < 4) alignment = 4;

    /* Enforce minimum allocation size.
     * The Xbox D3D8 code sometimes computes resource sizes from GPU
     * capabilities that return 0 (since we don't have real NV2A hardware),
     * resulting in zero-size allocations. With a bump allocator, these all
     * return the same address, causing overlapping structures. Enforce a
     * minimum of 4096 bytes so each allocation gets its own memory. */
    if (size < 16) size = 16;

    /* Reuse a freed block first. Without this the heap only ever grows: Halo's
     * debug build allocates and releases heavily through init, exhausted all
     * 48 MB in 4,726 allocations, and its second D3D CreateDevice then failed
     * with E_OUTOFMEMORY -- which the title reports by clearing
     * global_d3d_device, so the rasterizer asserts and startup stops. */
    if (xbox_HeapReclaimEnabled()) {
        /* Take only what the request needs; see xbox_HeapReclaimEnabled(). */
        size = (size + 15) & ~15u;
        result = heap_carve_free(size, alignment);
        if (result)
            return result;
    } else {
        for (int i = 0; i < g_heap_block_count; i++) {
            if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size) {
                continue;
            }
            if (g_heap_blocks[i].addr & (alignment - 1)) {
                continue;   /* wrong alignment for this request */
            }
            /* A freed block far bigger than the request is split, not handed
             * out whole. Kung Fu Chaos frees a level's 6.8 MB buffers when it
             * leaves a match load with B; the next small requests each took one
             * of them whole (15 MB of slack in reused blocks), and reloading
             * the menu then found no room for its own 6.8 MB buffer: malloc
             * returned 0, the asset stayed empty and the game crashed. Small
             * slack keeps the old behaviour, so most reuse is unchanged.
             * RECOMP_HEAP_SPLIT=0 hands blocks out whole again. */
            static int split = -1;
            if (split < 0) {
                const char *e = getenv("RECOMP_HEAP_SPLIT");
                split = !(e && e[0] == '0');
            }
            if (split && g_heap_blocks[i].size - size >= 0x10000u) {
                result = heap_carve_block(i, (size + 15) & ~15u, alignment);
                if (result)
                    return result;
            }
            g_heap_blocks[i].free = 0; g_heap_blocks[i].named = 0;
            result = g_heap_blocks[i].addr;
            memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
            return result;
        }
    }

    /* Align the next pointer */
    if (!g_heap_next) xbox_heap_reset_base();
    result = (g_heap_next + alignment - 1) & ~(alignment - 1);

    if (result + size > XBOX_HEAP_TOP) {
        fprintf(stderr, "xbox_HeapAlloc: out of memory (requested %u, used %u/%u)\n",
                size, g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        /* Who ate the heap? Group live blocks by size -- an exhausted heap is
         * nearly always one request size repeated, and the count names it. */
        {
            static int dumped = 0;
            static struct { uint32_t size; int n; } hist[256];
            if (!dumped) {
                int used = 0;
                dumped = 1;
                for (int i = 0; i < g_heap_block_count; i++) {
                    int j = 0;
                    if (g_heap_blocks[i].free || !g_heap_blocks[i].size) continue;
                    while (j < used && hist[j].size != g_heap_blocks[i].size) j++;
                    if (j == used) {
                        if (used == 256) continue;   /* ponytail: 256 distinct sizes is plenty */
                        hist[used].size = g_heap_blocks[i].size;
                        hist[used++].n = 0;
                    }
                    hist[j].n++;
                }
                for (int j = 0; j < used; j++) {
                    if ((uint64_t)hist[j].n * hist[j].size < 1024 * 1024) continue;
                    fprintf(stderr, "  [HEAP] %d live blocks of %u bytes (%u KB)\n",
                            hist[j].n, hist[j].size,
                            (unsigned)((uint64_t)hist[j].n * hist[j].size / 1024));
                }
                fflush(stderr);
            }
        }
        return 0;
    }

    g_heap_next = result + size;

    /* Zero-fill the allocated block (Xbox memory is always zeroed) */
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);

    if (g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
        g_heap_blocks[g_heap_block_count].addr = result;
        g_heap_blocks[g_heap_block_count].size = size;
        g_heap_blocks[g_heap_block_count].free = 0; g_heap_blocks[g_heap_block_count].named = 0;
        g_heap_block_count++;
    }

    g_heap_alloc_count++;
    /* Rate-limited: a debug title makes thousands of these and the log is a
     * diagnostic, not a transaction record. */
    if (g_heap_alloc_count <= 32 || (g_heap_alloc_count % 512) == 0) {
        fprintf(stderr, "  [HEAP] #%d: size=%u align=%u → 0x%08X..0x%08X (used %u/%u)\n",
                g_heap_alloc_count, size, alignment, result, result + size,
                g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        fflush(stderr);
    }

    return result;
}

/* How big is the block at this guest address?
 *
 * MmQueryAllocationSize and ExQueryPoolBlockSize both ask this, and both used
 * to answer 0 -- ExQueryPoolBlockSize by returning a literal, and
 * MmQueryAllocationSize by having no bridge at all. The host cannot answer it:
 * VirtualQuery on the translated address reports the size of the whole 64 MB
 * guest mapping, which is a worse answer than none. The block table already
 * has the real one, and it is the same table xbox_HeapFree matches against.
 *
 * Interior addresses count: a title that asks about a pointer it has walked
 * forward is asking about the block that contains it. Returns 0 for an address
 * this heap never handed out, which is what "not one of mine" has to look like.
 */
uint32_t xbox_HeapBlockSize(uint32_t xbox_va)
{
    int i;
    uint32_t r = 0;

    if (!xbox_va)
        return 0;
    AcquireSRWLockShared(&g_heap_lock);
    for (i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].free)
            continue;
        if (xbox_va >= g_heap_blocks[i].addr &&
            xbox_va <  g_heap_blocks[i].addr + g_heap_blocks[i].size) {
            r = g_heap_blocks[i].size - (xbox_va - g_heap_blocks[i].addr);
            break;
        }
    }
    ReleaseSRWLockShared(&g_heap_lock);
    return r;
}

void xbox_HeapFree(uint32_t xbox_va)
{
    static int frees = 0, matched = 0;

    if (!xbox_va) {
        return;
    }
    AcquireSRWLockExclusive(&g_heap_lock);
    frees++;
    if (frees <= 8) {
        fprintf(stderr, "  [HEAP] free #%d va=0x%08X blocks=%d\n",
                frees, xbox_va, g_heap_block_count);
        fflush(stderr);
    }
    for (int i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr != xbox_va || g_heap_blocks[i].free) {
            continue;
        }
        g_heap_blocks[i].free = 1; g_heap_blocks[i].named = 0;
        if (++matched % 512 == 0) {
            fprintf(stderr, "  [HEAP] frees=%d matched=%d blocks=%d\n",
                    frees, matched, g_heap_block_count);
            fflush(stderr);
        }

        /* Coalesce with neighbours. Blocks are recorded in bump order, so
         * index order is address order and adjacency is a simple end==start
         * test. Keeps large contiguous requests satisfiable after a lot of
         * small churn. Under RECOMP_HEAP_RECLAIM the neighbour search steps
         * over the empty slots (size 0) earlier merges leave behind; without
         * that, one merge stops every later one dead.
         *
         * An emptied slot keeps its address: heap_block_at binary-searches
         * the table by address. */
        {
            int n = i + 1, p = i - 1, m = i;
            if (xbox_HeapReclaimEnabled()) {
                while (n < g_heap_block_count && g_heap_blocks[n].size == 0) n++;
                while (p >= 0 && g_heap_blocks[p].size == 0) p--;
            }
            if (n < g_heap_block_count && g_heap_blocks[n].free &&
                g_heap_blocks[i].addr + g_heap_blocks[i].size == g_heap_blocks[n].addr) {
                g_heap_blocks[i].size += g_heap_blocks[n].size;
                g_heap_blocks[n].size = 0;
            }
            if (p >= 0 && g_heap_blocks[p].free &&
                g_heap_blocks[p].addr + g_heap_blocks[p].size == g_heap_blocks[i].addr) {
                g_heap_blocks[p].size += g_heap_blocks[i].size;
                g_heap_blocks[i].size = 0;
                m = p;
            }
            /* After the merge, so a page this block shared with a neighbour
             * that is free too is forgotten. Under the lock, so a block
             * reused at once is named afresh after this, not wiped by it. */
            heap_forget_ram_names(m);
        }
        InterlockedIncrement(&g_heap_gen);
        ReleaseSRWLockExclusive(&g_heap_lock);
        return;
    }
    InterlockedIncrement(&g_heap_gen);
    ReleaseSRWLockExclusive(&g_heap_lock);
}

HANDLE xbox_GetMappingHandle(void)
{
    return g_mapping_handle;
}
