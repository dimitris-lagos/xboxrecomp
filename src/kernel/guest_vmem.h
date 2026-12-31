#pragma once
/* Page tracker for guest address space above the RAM mirrors.
 *
 * The heap (xbox_HeapAlloc, xbox_ReserveAlloc) hands out addresses inside the
 * mapped range and never honours a caller-supplied base: it gives whatever its
 * cursor is at. That is fine for a title that passes base = NULL, but one that
 * reserves a specific high address and checks it got that address back needs a
 * real answer -- the address, or a failure status its own retry logic can act
 * on -- not a different address substituted in.
 *
 * This tracks state per 4 KiB page from the top of the RAM mirrors to the top
 * of user address space, backed by host memory reserved when the layout comes
 * up and committed only where a title commits.
 *
 * Opt-in, RECOMP_EXT_VMA=1. Without it nothing here is initialised and every
 * function answers "not mine" (returns 0), so the bridge behaves as before.
 *
 * Everything below g_memory_size (RAM, or the mapped size when a title asked
 * for one) is not this file's business. What lies between there and the top of
 * the mirrors aliases low memory, and is refused or reported reserved.
 */
#include <stddef.h>
#include <stdint.h>

/* End of user address space, rounded down to a 64 KiB allocation granule. Real
 * Xbox user mode ends at 0x7FFEFFFF; the kernel and system reserve the rest. */
#define GUEST_VMEM_TOP 0x7FFE0000u

/* Called by xbox_MemoryLayoutInit once the mirrors are mapped. `offset` is
 * host address minus guest address; the mirrors occupy [mirror_lo, mirror_top).
 * Does nothing unless RECOMP_EXT_VMA is set, or when the mirrors already reach
 * the top of user space (a 128 MB map), where there is nothing above them to
 * track. Returns 1 when the tracker is live. */
int guest_vmem_init(ptrdiff_t offset, uint64_t mirror_lo, uint64_t mirror_top);
#if defined(RECOMP_ADDR_MASK)
/* Folded guest addresses (recomp_types.h RECOMP_ADDR_MASK): lifted code
 * reaches guest address a at host offset + (a & RECOMP_ADDR_MASK), so a page
 * above RAM can only be distinct memory if its folded address is. In this
 * mode the tracker covers [ram_size, GUEST_VMEM_TOP) with no host memory of
 * its own: a small "anywhere" reservation takes its pages from the guest heap
 * (RAM, as on the console) and is placed at k * ram_size + page, in a RAM
 * mirror whose 64 KB granules are otherwise unused, so the folded address is
 * the heap page and every granule still belongs to one reservation only.
 * The reservation base is page-aligned, not granule-aligned. A fixed-address
 * reservation above RAM is refused (its folded page is the heap's).
 * mirrors_mapped: bit k set when mirror k (guest k * ram_size) is mapped in
 * the host window, so host code that does not fold reaches the same bytes.
 * Does nothing unless RECOMP_EXT_VMA is set. Returns 1 when live. */
int guest_vmem_init_alias(ptrdiff_t offset, uint32_t ram_size, uint32_t mirrors_mapped);
#endif
#if defined(RECOMP_IDENTITY_LAYOUT)
/* Identity layout (xbox_memory_layout.h): guest address = host address and
 * the tracker covers [lo, top), memory of the executable's identity window
 * that is already there (committed, zero at start). Nothing is reserved or
 * mapped; a commit zeroes the pages, as a fresh commit reads. Placement is
 * the stock one (a reservation owns whole 64 KB granules), and the page's
 * address is the same folded or not, so lifted and native code agree.
 * Does nothing unless RECOMP_EXT_VMA is set. Returns 1 when live. */
int guest_vmem_init_identity(uint32_t lo, uint32_t top);
#endif
void guest_vmem_shutdown(void);

/* True once guest_vmem_init has succeeded. */
int guest_vmem_active(void);

/* Each returns 0 when the request is not the tracker's (it is not live, or the
 * address is below the mirrors' start), in which case the caller carries on
 * with its own path. Otherwise they return 1 with *status set. */
int guest_vmem_allocate(uint32_t *base, uint32_t *size, uint32_t alloc_type,
                        uint32_t protect, uint32_t *status);
int guest_vmem_free(uint32_t *base, uint32_t *size, uint32_t free_type,
                    uint32_t *status);
/* A reservation with base 0 ("anywhere"): placed on 64 KiB granules that are
 * wholly free, so it owns every granule it touches and nothing else is ever
 * placed beside it, as the console's kernel does. MEM_TOP_DOWN takes the
 * highest such range. Only the pages asked for are committed on the host.
 * Returns 0 when the tracker is not live, the request is not a reservation
 * with base 0, or there is no room; the caller then carries on. */
int guest_vmem_allocate_anywhere(uint32_t *base, uint32_t *size, uint32_t alloc_type,
                                 uint32_t protect, uint32_t *status);
/* 1 when every page of [va, va + bytes) is committed in the tracker, so a
 * bridge may touch it as guest memory. */
int guest_vmem_committed(uint32_t va, uint32_t bytes);
/* info[7] = { BaseAddress, AllocationBase, AllocationProtect, RegionSize,
 *             State, Protect, Type } -- the 28-byte guest
 *             MEMORY_BASIC_INFORMATION layout. */
int guest_vmem_query(uint32_t address, uint32_t info[7]);
