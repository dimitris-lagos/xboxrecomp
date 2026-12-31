/* Generated code after the passes of tools.recomp.optimize: the registers and the
 * memory base in locals of each function, SSE as the host's own. The last thing
 * recomp_types.h includes; empty for any other file. */
#ifndef RECOMP_OPT_H
#define RECOMP_OPT_H

#if defined(RECOMP_GENERATED_CODE) && defined(RECOMP_REG_CACHE)
/* tools/recomp --reg-cache: each function keeps the registers it uses in
 * locals (r_eax ...) and copies them to and from the globals around calls and
 * returns (tools/recomp/reg_cache.py). The macros of recomp_types.h that write
 * a register on behalf of a call (the RECOMP_ICALL* failure paths) name the
 * global, so they are right in both modes. */
#undef eax
#undef ecx
#undef edx
#undef esp
#undef ebx
#undef esi
#undef edi
#define eax r_eax
#define ecx r_ecx
#define edx r_edx
#define esp r_esp
#define ebx r_ebx
#define esi r_esi
#define edi r_edi

/* --reg-cache: the SSE and MMX registers a function names live in its locals
 * too, synced with the globals at the same points as the general registers
 * (reg_cache.py). Every XMM_ / MMX_ helper takes its operands by value. */
#undef xmm0
#undef xmm1
#undef xmm2
#undef xmm3
#undef xmm4
#undef xmm5
#undef xmm6
#undef xmm7
#undef mm0
#undef mm1
#undef mm2
#undef mm3
#undef mm4
#undef mm5
#undef mm6
#undef mm7
#define xmm0 r_xmm0
#define xmm1 r_xmm1
#define xmm2 r_xmm2
#define xmm3 r_xmm3
#define xmm4 r_xmm4
#define xmm5 r_xmm5
#define xmm6 r_xmm6
#define xmm7 r_xmm7
#define mm0 r_mm0
#define mm1 r_mm1
#define mm2 r_mm2
#define mm3 r_mm3
#define mm4 r_mm4
#define mm5 r_mm5
#define mm6 r_mm6
#define mm7 r_mm7

/* --reg-cache chunks: guest addresses from the function's own copy of the
 * memory base. g_xbox_mem_offset is set once at start-up, but every guest
 * store may alias a global as far as the compiler knows, so the global form
 * reloads it after each store (59 reloads in one 47-instruction function).
 * A local whose address is never taken cannot alias, and stays in a host
 * register. tools/recomp/reg_cache.py declares RECOMP_MEMBASE_DECL first in
 * every function of such a chunk. Redefined here, so the static inline
 * helpers of recomp_types.h keep the global form they were defined with. */
#undef XBOX_PTR
#if !defined(RECOMP_ADDR_MASK)
#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + _rmb)
#elif defined(RECOMP_ADDR_MASK_CHECK)
#define XBOX_PTR(addr) recomp_addr_mask_ptr((uint32_t)(addr), _rmb)
#else
#define XBOX_PTR(addr) ((uintptr_t)RECOMP_GUEST_FOLD(addr) + _rmb)
#endif
#if defined(RECOMP_FIXED_BASE)
/* The runtime maps guest address 0 at this host address or refuses to start
 * (CMake XBOXRECOMP_FIXED_BASE). As a constant it is part of the instruction:
 * no load, and no host register held for it, of which 32-bit x86 has few. */
#define _rmb ((uintptr_t)(RECOMP_FIXED_BASE))
#define RECOMP_MEMBASE_DECL ((void)0)
#else
#define RECOMP_MEMBASE_DECL const uintptr_t _rmb = (uintptr_t)g_xbox_mem_offset; (void)_rmb
#endif
#endif

#if defined(RECOMP_GENERATED_CODE) && defined(RECOMP_HOST_SSE)
/* Chunks rewritten by tools/recomp/host_sse.py: the XMM locals are __m128 and
 * every guest SSE instruction is the host's own. SSE1 only. MOVAPS and the
 * memory operands of packed arithmetic are aligned on the console too (they
 * would fault there), so they use the aligned forms; the globals live in
 * thread-local storage, whose alignment Windows XP does not honour beyond 8. */
#define XMN_PTR(addr)           ((float *)XBOX_PTR(addr))
#define XMN_FROM_GLOBAL(g)      _mm_loadu_ps((g).f)
#define XMN_TO_GLOBAL(g, v)     _mm_storeu_ps((g).f, (v))
#define XMN_GET(x)              _mm_cvtss_f32(x)
#if defined(_MSC_VER) && !defined(__clang__)
#define XMN_LANE_f(x, i)        ((x).m128_f32[i])
#define XMN_LANE_u(x, i)        ((x).m128_u32[i])
#define XMN_LANE_i(x, i)        ((x).m128_i32[i])
#else
#define XMN_LANE_f(x, i)        (((float *)&(x))[i])
#define XMN_LANE_u(x, i)        (((uint32_t *)&(x))[i])
#define XMN_LANE_i(x, i)        (((int32_t *)&(x))[i])
#endif
#define XMN_LOAD(addr)          _mm_load_ps(XMN_PTR(addr))
#define XMN_LOADU(addr)         _mm_loadu_ps(XMN_PTR(addr))
#define XMN_STORE(addr, x)      _mm_store_ps(XMN_PTR(addr), (x))
#define XMN_STOREU(addr, x)     _mm_storeu_ps(XMN_PTR(addr), (x))
#define XMN_LOAD_SS(addr)       _mm_load_ss(XMN_PTR(addr))
#define XMN_STORE_SS(addr, x)   _mm_store_ss(XMN_PTR(addr), (x))
#define XMN_SCALAR(v)           _mm_set_ss(v)
#define XMN_ZERO()              _mm_setzero_ps()
#define XMN_LOAD_LOW(x, addr)   ((x) = _mm_loadl_pi((x), (const __m64 *)XMN_PTR(addr)))
#define XMN_LOAD_HIGH(x, addr)  ((x) = _mm_loadh_pi((x), (const __m64 *)XMN_PTR(addr)))
#define XMN_STORE_LOW(addr, x)  _mm_storel_pi((__m64 *)XMN_PTR(addr), (x))
#define XMN_STORE_HIGH(addr, x) _mm_storeh_pi((__m64 *)XMN_PTR(addr), (x))
#define XMN_MOVE_LOW_TO_HIGH(a, b) _mm_movelh_ps((a), (b))
#define XMN_MOVE_HIGH_TO_LOW(a, b) _mm_movehl_ps((a), (b))
#define XMN_UNPACK_LOW(a, b)    _mm_unpacklo_ps((a), (b))
#define XMN_UNPACK_HIGH(a, b)   _mm_unpackhi_ps((a), (b))
#define XMN_SHUFFLE(a, b, imm)  _mm_shuffle_ps((a), (b), (imm))
#define XMN_ADD(a, b)           _mm_add_ps((a), (b))
#define XMN_SUB(a, b)           _mm_sub_ps((a), (b))
#define XMN_MUL(a, b)           _mm_mul_ps((a), (b))
#define XMN_DIV(a, b)           _mm_div_ps((a), (b))
#define XMN_MIN(a, b)           _mm_min_ps((a), (b))
#define XMN_MAX(a, b)           _mm_max_ps((a), (b))
#define XMN_AND(a, b)           _mm_and_ps((a), (b))
#define XMN_ANDN(a, b)          _mm_andnot_ps((a), (b))
#define XMN_OR(a, b)            _mm_or_ps((a), (b))
#define XMN_XOR(a, b)           _mm_xor_ps((a), (b))
#define XMN_CMP_EQ(a, b)        _mm_cmpeq_ps((a), (b))
#define XMN_CMP_LT(a, b)        _mm_cmplt_ps((a), (b))
#define XMN_CMP_LE(a, b)        _mm_cmple_ps((a), (b))
#define XMN_CMP_NEQ(a, b)       _mm_cmpneq_ps((a), (b))
#define XMN_SQRT(a, b)          _mm_sqrt_ps(b)
#define XMN_RSQRT(a, b)         _mm_rsqrt_ps(b)
#define XMN_RCP(a, b)           _mm_rcp_ps(b)
#define XMN_MOVEMASK(a)         ((uint32_t)_mm_movemask_ps(a))
#define XMN_ADD_SS(a, b)        _mm_add_ss((a), (b))
#define XMN_SUB_SS(a, b)        _mm_sub_ss((a), (b))
#define XMN_MUL_SS(a, b)        _mm_mul_ss((a), (b))
#define XMN_DIV_SS(a, b)        _mm_div_ss((a), (b))

/* Instruction selection of tools/recomp/sse_forms.py, for hosts whose scalar
 * SSE load (MOVSS from memory) is a slow instruction: Athlon XP, Pentium III.
 * Each form is on unless its switch is defined as 0, which gives the code that
 * host_sse.py alone writes; the results are the same bits either way.
 *
 * RECOMP_SSE_MEM_OPERAND: the second operand of a scalar instruction is read
 * by the instruction itself (MULSS xmm, [m32]). The compiler folds a load of
 * four floats that feeds only the low lane of one scalar intrinsic into that
 * instruction's memory operand, so four bytes are read, as on the console.
 * Never the first operand, never a packed operand, never used twice. */
#if !defined(RECOMP_SSE_MEM_OPERAND)
#define RECOMP_SSE_MEM_OPERAND 1
#endif
#if RECOMP_SSE_MEM_OPERAND
#define XMN_MEM_SS(addr)        _mm_loadu_ps(XMN_PTR(addr))
#define XMN_MEM_SS_STACK(addr)  _mm_loadu_ps((const float *)XMN_STACK_PTR(addr))
#else
#define XMN_MEM_SS(addr)        _mm_load_ss(XMN_PTR(addr))
#define XMN_MEM_SS_STACK(addr)  _mm_load_ss((const float *)XMN_STACK_PTR(addr))
#endif

/* RECOMP_SSE_COMISS: COMISS and UCOMISS compare in the SSE registers. As float
 * variables the two sides went through the x87 (store, load, store, load,
 * FCOMIP). The intrinsics give C's answers for every pair, NaN included: false
 * for an unordered pair but for "not equal". XMN_FCMP_OP is a memory operand
 * written into the one compare that follows its instruction; a flag read
 * anywhere else uses the two variables. */
#if !defined(RECOMP_SSE_COMISS)
#define RECOMP_SSE_COMISS 1
#endif
#if RECOMP_SSE_COMISS
#define XMN_FCMP_DECL           __m128 _fca = _mm_setzero_ps(), _fcb = _mm_setzero_ps()
#define XMN_FCMP_REG(x)         (x)
#define XMN_FCMP_MEM(addr)      _mm_load_ss(XMN_PTR(addr))
#define XMN_FCMP_MEM_STACK(addr) _mm_load_ss((const float *)XMN_STACK_PTR(addr))
#define XMN_FCMP_OP(addr)       XMN_MEM_SS(addr)
#define XMN_FCMP_OP_STACK(addr) XMN_MEM_SS_STACK(addr)
#define XMN_FCMP_GT(a, b)       _mm_comigt_ss((a), (b))
#define XMN_FCMP_GE(a, b)       _mm_comige_ss((a), (b))
#define XMN_FCMP_LT(a, b)       _mm_comigt_ss((b), (a))
#define XMN_FCMP_LE(a, b)       _mm_comige_ss((b), (a))
#define XMN_FCMP_EQ(a, b)       _mm_comieq_ss((a), (b))
#define XMN_FCMP_NE(a, b)       _mm_comineq_ss((a), (b))
#define XMN_FCMP_UNORD(a, b)    (!(_mm_comige_ss((a), (b)) | _mm_comige_ss((b), (a))))
#else
#define XMN_FCMP_DECL           float _fca = 0.0f, _fcb = 0.0f
#define XMN_FCMP_REG(x)         XMN_GET(x)
#define XMN_FCMP_MEM(addr)      MEMF(addr)
#define XMN_FCMP_MEM_STACK(addr) MEMF_STACK(addr)
#define XMN_FCMP_OP(addr)       MEMF(addr)
#define XMN_FCMP_OP_STACK(addr) MEMF_STACK(addr)
#define XMN_FCMP_GT(a, b)       ((a) > (b))
#define XMN_FCMP_GE(a, b)       ((a) >= (b))
#define XMN_FCMP_LT(a, b)       ((a) < (b))
#define XMN_FCMP_LE(a, b)       ((a) <= (b))
#define XMN_FCMP_EQ(a, b)       ((a) == (b))
#define XMN_FCMP_NE(a, b)       ((a) != (b))
#define XMN_FCMP_UNORD(a, b)    ((a) != (a) || (b) != (b))
#endif

/* RECOMP_SSE_INT_COPY: a float that MOVSS only carries from memory to memory
 * goes through an integer (two plain moves, any bit pattern unchanged). The
 * pass proved that nothing reads the register between the load and the last
 * of its stores, or after it. n is the register's number. */
#if !defined(RECOMP_SSE_INT_COPY)
#define RECOMP_SSE_INT_COPY 1
#endif
#define XMN_COPY_DECL(n)        uint32_t _xc##n = 0; (void)_xc##n
#if RECOMP_SSE_INT_COPY
#define XMN_COPY_LOAD(n, addr)          (_xc##n = MEM32(addr))
#define XMN_COPY_LOAD_STACK(n, addr)    (_xc##n = MEM32_STACK(addr))
#define XMN_COPY_STORE(addr, n)         (MEM32(addr) = _xc##n)
#define XMN_COPY_STORE_STACK(addr, n)   (MEM32_STACK(addr) = _xc##n)
#else
#define XMN_COPY_LOAD(n, addr)          (xmm##n = XMN_LOAD_SS(addr))
#define XMN_COPY_LOAD_STACK(n, addr)    (xmm##n = XMN_LOAD_SS_STACK(addr))
#define XMN_COPY_STORE(addr, n)         XMN_STORE_SS(addr, xmm##n)
#define XMN_COPY_STORE_STACK(addr, n)   XMN_STORE_SS_STACK(addr, xmm##n)
#endif

/* RECOMP_SSE_LOW_LOAD: MOVSS from a constant of the image becomes MOVLPS, one
 * fast instruction. It reads eight bytes and leaves the register's upper half
 * as it was, where MOVSS clears three floats: the pass uses it only where
 * nothing reads those three before they are written again, and only for a
 * section the image maps read-only, so that no store of four bytes can be
 * waiting in front of the load of eight. n is the register's number. */
#if !defined(RECOMP_SSE_LOW_LOAD)
#define RECOMP_SSE_LOW_LOAD 1
#endif
#if RECOMP_SSE_LOW_LOAD
#define XMN_LOAD_SS_RO(n, addr) _mm_loadl_pi(xmm##n, (const __m64 *)XMN_PTR(addr))
#else
#define XMN_LOAD_SS_RO(n, addr) _mm_load_ss(XMN_PTR(addr))
#endif

/* ESP-relative accesses: the guest stack is ordinary RAM, below the range the
 * address fold changes. */
#define XMN_STACK_PTR(addr)     ((uintptr_t)(uint32_t)(addr) + _rmb)
#define MEM8_STACK(addr)        (*(volatile uint8_t  *)XMN_STACK_PTR(addr))
#define MEM16_STACK(addr)       (*(volatile uint16_t *)XMN_STACK_PTR(addr))
#define MEM32_STACK(addr)       (*(volatile uint32_t *)XMN_STACK_PTR(addr))
#define MEMF_STACK(addr)        (*(volatile float    *)XMN_STACK_PTR(addr))
#define MEMD_STACK(addr)        (*(volatile double   *)XMN_STACK_PTR(addr))
#define SMEM8_STACK(addr)       (*(volatile int8_t   *)XMN_STACK_PTR(addr))
#define SMEM16_STACK(addr)      (*(volatile int16_t  *)XMN_STACK_PTR(addr))
#define SMEM32_STACK(addr)      (*(volatile int32_t  *)XMN_STACK_PTR(addr))
#define SMEM64_STACK(addr)      (*(volatile int64_t  *)XMN_STACK_PTR(addr))
#define MEM64_STACK(addr)       (*(volatile uint64_t *)XMN_STACK_PTR(addr))
#define XMN_LOAD_STACK(addr)    _mm_load_ps((const float *)XMN_STACK_PTR(addr))
#define XMN_LOADU_STACK(addr)   _mm_loadu_ps((const float *)XMN_STACK_PTR(addr))
#define XMN_STORE_STACK(addr, x)  _mm_store_ps((float *)XMN_STACK_PTR(addr), (x))
#define XMN_STOREU_STACK(addr, x) _mm_storeu_ps((float *)XMN_STACK_PTR(addr), (x))
#define XMN_LOAD_SS_STACK(addr)   _mm_load_ss((const float *)XMN_STACK_PTR(addr))
#define XMN_STORE_SS_STACK(addr, x) _mm_store_ss((float *)XMN_STACK_PTR(addr), (x))
#undef PUSH32
#undef POP32
#define PUSH32(sp, val) do { uint32_t _pv = (uint32_t)(val); (sp) -= 4; MEM32_STACK(sp) = _pv; } while (0)
#define POP32(sp, dst)  do { uint32_t _pv = MEM32_STACK(sp); (sp) += 4; (dst) = _pv; } while (0)
#endif

#endif /* RECOMP_OPT_H */
