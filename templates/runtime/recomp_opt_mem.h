/* Guest memory for tools.recomp.optimize and for 32-bit hosts. recomp_types.h
 * includes this after XBOX_PTR and the MEM macros, before the inline functions
 * that use them. */
#ifndef RECOMP_OPT_MEM_H
#define RECOMP_OPT_MEM_H

/* XBOXRECOMP_PRESET=xp sets RECOMP_NEEDS_OPTIMIZE_XP for the game's targets:
 * the instructions of code generated for another host are not in its processor.
 * The title's own C defines neither of the two names and is not held to it. */
#if defined(RECOMP_NEEDS_OPTIMIZE_XP) && !defined(RECOMP_OPTIMIZE_XP) && \
    (defined(RECOMP_GENERATED_CODE) || defined(RECOMP_DISPATCH_H))
#error "XBOXRECOMP_PRESET=xp needs code generated with tools.recomp.optimize --profile xp"
#endif

#if defined(RECOMP_ADDR_MASK)
/* RECOMP_ADDR_MASK (CMake XBOXRECOMP_ADDR_MASK): fold the guest address
 * before adding the base, so the host needs only the folded range, not a
 * 4 GB window -- the groundwork for a 32-bit host. With 0x8FFFFFFF the RAM
 * wrap mirrors (below 0x80000000) fold into the low 256 MB (RAM and its first
 * mirrors), and the contiguous window (0x80000000) and the tiled aperture
 * (0xF0000000, its alias) fold onto the contiguous window. Every one of those
 * already holds the same bytes as its folded address in the 64-bit window, so
 * the fold changes nothing there. Device registers (0xFD000000 up) fold into
 * the unmapped space above the contiguous window (0x8D000000 up) and fault:
 * lifted code must reach them through MEMIOn (--mmio-functions).
 * RECOMP_ADDR_MASK_CHECK counts what lifted code reaches
 * above RAM by class, and serves a device address unfolded, naming the site,
 * so a run lists the functions the MMIO list is missing. */
#undef XBOX_PTR
#define RECOMP_GUEST_FOLD(addr) ((uint32_t)(addr) & (uint32_t)(RECOMP_ADDR_MASK))
#if defined(RECOMP_ADDR_MASK_CHECK)
uintptr_t recomp_addr_mask_note(uint32_t addr);
static inline uintptr_t recomp_addr_mask_ptr(uint32_t a, uintptr_t base)
{
    if (a >= 0x08000000u)
        return recomp_addr_mask_note(a);
    return (uintptr_t)a + base;
}
#define XBOX_PTR(addr) recomp_addr_mask_ptr((uint32_t)(addr), (uintptr_t)g_xbox_mem_offset)
#else
#define XBOX_PTR(addr) ((uintptr_t)RECOMP_GUEST_FOLD(addr) + g_xbox_mem_offset)
#endif
#endif

/* Device-aware accesses, for the functions the recompiler was told drive
 * hardware registers (--mmio-functions, tools/recomp/mmio_access.py): reads
 * MEMIOn(addr), writes MEMIOn_W(addr, value). Ordinary memory takes the plain
 * pointer, as MEMn does. An address in the device window (0xFD000000 up) goes
 * to the runtime's device dispatch, which serves the models it can reach
 * directly and otherwise makes the plain access -- one that faults on a
 * trapped register page exactly as MEMn would. A device register reached
 * this way costs a call instead of a kernel trap and an exception dispatch. */
#define RECOMP_MMIO_WINDOW 0xFD000000u
uint64_t xbox_MmioRead(uint32_t va, int size);
void     xbox_MmioWrite(uint32_t va, int size, uint64_t value);
static inline uint8_t recomp_io_r8(uint32_t a)
{ return a < RECOMP_MMIO_WINDOW ? MEM8(a) : (uint8_t)xbox_MmioRead(a, 1); }
static inline uint16_t recomp_io_r16(uint32_t a)
{ return a < RECOMP_MMIO_WINDOW ? MEM16(a) : (uint16_t)xbox_MmioRead(a, 2); }
static inline uint32_t recomp_io_r32(uint32_t a)
{ return a < RECOMP_MMIO_WINDOW ? MEM32(a) : (uint32_t)xbox_MmioRead(a, 4); }
static inline uint64_t recomp_io_r64(uint32_t a)
{ return a < RECOMP_MMIO_WINDOW ? *(volatile uint64_t *)XBOX_PTR(a) : xbox_MmioRead(a, 8); }
static inline void recomp_io_w8(uint32_t a, uint8_t v)
{ if (a < RECOMP_MMIO_WINDOW) MEM8(a) = v; else xbox_MmioWrite(a, 1, v); }
static inline void recomp_io_w16(uint32_t a, uint16_t v)
{ if (a < RECOMP_MMIO_WINDOW) MEM16(a) = v; else xbox_MmioWrite(a, 2, v); }
static inline void recomp_io_w32(uint32_t a, uint32_t v)
{ if (a < RECOMP_MMIO_WINDOW) MEM32(a) = v; else xbox_MmioWrite(a, 4, v); }
static inline void recomp_io_w64(uint32_t a, uint64_t v)
{ if (a < RECOMP_MMIO_WINDOW) *(volatile uint64_t *)XBOX_PTR(a) = v; else xbox_MmioWrite(a, 8, v); }
static inline float recomp_io_rf(uint32_t a)
{ uint32_t b = recomp_io_r32(a); float f; memcpy(&f, &b, 4); return f; }
static inline double recomp_io_rd(uint32_t a)
{ uint64_t b = recomp_io_r64(a); double d; memcpy(&d, &b, 8); return d; }
static inline void recomp_io_wf(uint32_t a, float f)
{ uint32_t b; memcpy(&b, &f, 4); recomp_io_w32(a, b); }
static inline void recomp_io_wd(uint32_t a, double d)
{ uint64_t b; memcpy(&b, &d, 8); recomp_io_w64(a, b); }
#define MEMIO8(a)      recomp_io_r8((uint32_t)(a))
#define MEMIO16(a)     recomp_io_r16((uint32_t)(a))
#define MEMIO32(a)     recomp_io_r32((uint32_t)(a))
#define MEMIO64(a)     recomp_io_r64((uint32_t)(a))
#define SMEMIO8(a)     ((int8_t)recomp_io_r8((uint32_t)(a)))
#define SMEMIO16(a)    ((int16_t)recomp_io_r16((uint32_t)(a)))
#define SMEMIO32(a)    ((int32_t)recomp_io_r32((uint32_t)(a)))
#define SMEMIO64(a)    ((int64_t)recomp_io_r64((uint32_t)(a)))
#define MEMIOF(a)      recomp_io_rf((uint32_t)(a))
#define MEMIOD(a)      recomp_io_rd((uint32_t)(a))
#define MEMIO8_W(a, v)   recomp_io_w8((uint32_t)(a), (uint8_t)(v))
#define MEMIO16_W(a, v)  recomp_io_w16((uint32_t)(a), (uint16_t)(v))
#define MEMIO32_W(a, v)  recomp_io_w32((uint32_t)(a), (uint32_t)(v))
#define MEMIO64_W(a, v)  recomp_io_w64((uint32_t)(a), (uint64_t)(v))
#define SMEMIO8_W(a, v)  recomp_io_w8((uint32_t)(a), (uint8_t)(int8_t)(v))
#define SMEMIO16_W(a, v) recomp_io_w16((uint32_t)(a), (uint16_t)(int16_t)(v))
#define SMEMIO32_W(a, v) recomp_io_w32((uint32_t)(a), (uint32_t)(int32_t)(v))
#define SMEMIO64_W(a, v) recomp_io_w64((uint32_t)(a), (uint64_t)(int64_t)(v))
#define MEMIOF_W(a, v)   recomp_io_wf((uint32_t)(a), (float)(v))
#define MEMIOD_W(a, v)   recomp_io_wd((uint32_t)(a), (double)(v))

#endif /* RECOMP_OPT_MEM_H */
