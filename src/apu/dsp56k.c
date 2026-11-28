/*
 * dsp56k.c -- DSP56300 instruction-set interpreter. See dsp56k.h.
 *
 * Written from the DSP56300 Family Manual (Rev. 5): Chapter 12 (encodings),
 * Chapter 13 (instructions), Chapters 3-5 (Data ALU, AGU, PCU). Where the
 * manual is inconsistent the choice made is noted at the place it applies
 * ("manual:" comments).
 *
 * Structure: classify() maps an opcode word to a form id and a length
 * (pure function of the word, cached per P address); exec_one() runs one
 * instruction of a given form, re-reading its fields from the word. A
 * parallel instruction runs in three phases, as the hardware does: the move
 * field reads its sources (and updates address registers), the Data ALU
 * operates on the old register values, then the move destinations are
 * written.
 *
 * Accumulators are kept as 56-bit values (A2:A1:A0) in the low bits of a
 * uint64_t.
 */
#include "dsp56k.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#define M24 0xFFFFFFu
#define M48 0xFFFFFFFFFFFFull
#define M56 0xFFFFFFFFFFFFFFull

#define SR_C  DSP56K_SR_C
#define SR_V  DSP56K_SR_V
#define SR_Z  DSP56K_SR_Z
#define SR_N  DSP56K_SR_N
#define SR_U  DSP56K_SR_U
#define SR_E  DSP56K_SR_E
#define SR_L  DSP56K_SR_L
#define SR_S  DSP56K_SR_S
#define SR_LF DSP56K_SR_LF
#define SR_FV DSP56K_SR_FV
#define SR_SC DSP56K_SR_SC
#define SR_SA DSP56K_SR_SA
#define SR_CE DSP56K_SR_CE
#define SR_SM DSP56K_SR_SM
#define SR_RM DSP56K_SR_RM
/* Bits 18 and 12 are reserved (read as zero). */
#define SR_WRITABLE (M24 & ~((1u << 18) | (1u << 12)))

/* Six-bit register codes (Table 12-13). The five-bit "encoding 1" codes of
 * the parallel moves are the same numbers. */
enum {
    RC_X0 = 4, RC_X1 = 5, RC_Y0 = 6, RC_Y1 = 7,
    RC_A0 = 8, RC_B0 = 9, RC_A2 = 10, RC_B2 = 11,
    RC_A1 = 12, RC_B1 = 13, RC_A = 14, RC_B = 15,
    RC_R0 = 16, RC_N0 = 24, RC_M0 = 32,
    RC_EP = 42, RC_VBA = 48, RC_SC = 49,
    RC_SZ = 56, RC_SR = 57, RC_OMR = 58, RC_SP = 59,
    RC_SSH = 60, RC_SSL = 61, RC_LA = 62, RC_LC = 63
};

/* Instruction forms. */
#define DSP56K_OPS(X) \
    X(BAD, "undefined") \
    X(PNONE, "parallel, no move") \
    X(PIF, "parallel IFcc") \
    X(PIFU, "parallel IFcc.U") \
    X(PI, "parallel I #xx,D") \
    X(PR, "parallel R S,D") \
    X(PU, "parallel U ea") \
    X(PX, "parallel X:/Y:") \
    X(PL, "parallel L:") \
    X(PXY, "parallel X: Y:") \
    X(PXR1, "parallel X:R class I") \
    X(PRY1, "parallel R:Y class I") \
    X(PXR2, "parallel X:R class II") \
    X(PRY2, "parallel R:Y class II") \
    X(NOP, "NOP") \
    X(PCACHE, "PFLUSH/PFLUSHUN/PFREE") \
    X(RTI, "RTI") \
    X(ILLEGAL, "ILLEGAL") \
    X(TRAP, "TRAP") \
    X(TRAPCC, "TRAPcc") \
    X(RTS, "RTS") \
    X(PLOCKR, "PLOCKR/PUNLOCKR") \
    X(RESET, "RESET") \
    X(WAIT, "WAIT") \
    X(STOP, "STOP") \
    X(ENDDO, "ENDDO") \
    X(INCDEC, "INC/DEC") \
    X(DEBUG, "DEBUG/DEBUGcc") \
    X(DOFOR, "DO/DOR FOREVER") \
    X(BRKCC, "BRKcc") \
    X(ANDIORI, "ANDI/ORI") \
    X(MOVEP_PQ, "MOVEP P:ea,X/Y:qq") \
    X(BITQ, "BCLR/BSET/BCHG/BTST qq") \
    X(JBITQ, "JCLR/JSET/JSCLR/JSSET qq") \
    X(MULN, "MPY/MPYR/MAC/MACR #n") \
    X(DMAC, "DMAC") \
    X(MULSU, "MACsu/MACuu/MPYsu/MPYuu") \
    X(ALUIS, "ADD/SUB/CMP/AND/OR/EOR #xx") \
    X(ALUIL, "ADD/SUB/CMP/AND/OR/EOR #xxxx") \
    X(MULI, "MPYI/MPYRI/MACI/MACRI") \
    X(DIV, "DIV") \
    X(NORM, "NORM") \
    X(TCC, "Tcc") \
    X(MOVERS, "MOVE X/Y:(Rn+xxx)") \
    X(MOVEC_R, "MOVEC reg") \
    X(MOVEP_QR, "MOVEP X/Y:qq,reg") \
    X(LUA, "LUA ea") \
    X(LUAREL, "LUA (Rn+aa)") \
    X(LRA, "LRA") \
    X(BRBITQ, "BRCLR/BRSET/BSCLR/BSSET qq") \
    X(MOVEC_M, "MOVEC X/Y:ea/aa") \
    X(MOVEC_I, "MOVEC #xx") \
    X(BSHORT, "Bcc/BRA/BSR/BScc xxx") \
    X(DO, "DO/DOR/REP") \
    X(MOVEM, "MOVEM") \
    X(MOVEP_QE, "MOVEP X/Y:qq,X/Y:ea") \
    X(MOVEP_PE, "MOVEP X/Y:pp,X/Y:ea") \
    X(MOVEP_PP, "MOVEP X/Y:pp,P:ea") \
    X(MOVEP_PR, "MOVEP X/Y:pp,reg") \
    X(BIT, "BCLR/BSET/BCHG/BTST") \
    X(JBIT, "JCLR/JSET/JSCLR/JSSET") \
    X(MOVERL, "MOVE X/Y:(Rn+xxxx)") \
    X(JEA, "JMP/Jcc/JSR/JScc ea") \
    X(PLOCK, "PLOCK/PUNLOCK") \
    X(VSL, "VSL") \
    X(JABS, "JMP/JSR/Jcc/JScc xxx") \
    X(SHIFTI, "ASL/ASR #n,S,D") \
    X(BFU1E, "ASL/ASR/LSL/LSR/NORMF reg, LSL/LSR #, CLB") \
    X(CMPU, "CMPU") \
    X(EXTRACT, "EXTRACT/EXTRACTU") \
    X(INSERT, "INSERT") \
    X(MERGE, "MERGE") \
    X(BRBIT, "BRCLR/BRSET/BSCLR/BSSET") \
    X(BLONG, "BRA/BSR/Bcc/BScc xxxx") \
    X(BREG, "BRA/BSR/Bcc/BScc Rn")

enum {
#define X_ENUM(id, name) OP_##id,
    DSP56K_OPS(X_ENUM)
#undef X_ENUM
    OP_COUNT
};

static const char *const op_names[OP_COUNT] = {
#define X_NAME(id, name) name,
    DSP56K_OPS(X_NAME)
#undef X_NAME
};

typedef struct {
    uint32_t word;   /* the opcode word this entry was decoded from */
    uint8_t op;      /* OP_*; 0 (OP_BAD) with valid == 0 means empty */
    uint8_t len;
    uint8_t valid;
    uint8_t fast;    /* FAST_*: step() runs it without exec_one */
} DecodeEntry;

/* One-word parallel instructions that make up most of an effects program,
 * which step() runs directly (see fast_kind). */
enum { FAST_NONE, FAST_MOVE_MEM, FAST_MOVE_REG, FAST_MOVE_IMM, FAST_UPDATE,
       FAST_ALU, FAST_MOVERS };

/* A move destination written after the Data ALU operation. */
typedef struct {
    uint8_t kind;    /* PW_REG, PW_MEM, PW_LONG */
    uint8_t reg;     /* register code, or LLL for PW_LONG */
    uint8_t space;
    uint32_t addr;
    uint32_t v, v2;
} PendingWrite;

enum { PW_REG, PW_MEM, PW_LONG };

struct Dsp56k {
    /* Data ALU */
    uint32_t xr[4];          /* X0, X1, Y0, Y1 */
    uint64_t acc[2];         /* A, B: 56 bits */
    /* AGU */
    uint32_t r[8], n[8], m[8];
    /* PCU */
    uint32_t pc, sr, omr, sp, la, lc, vba, sc, sz, ep;
    uint32_t ssh[16], ssl[16];

    uint32_t *mem[3];
    uint32_t size[3];
    uint8_t own[3];
    Dsp56kBus bus;
    DecodeEntry *cache;      /* one entry per internal P word */

    int8_t irq[128];         /* pending level per vector, -1 = none */
    int irq_pending;
    int waiting;

    uint32_t illegal_count, illegal_pc, illegal_op;
    uint32_t limited, overflowed;   /* dsp56k_level_counts */

    /* dsp56k_profile: executions per internal P address, and accesses that
     * went to the bus, per space and low address byte. NULL when off. */
    uint32_t *prof_pc;
    uint32_t prof_bus[3][2][256];   /* [space][write][addr & 0xFF] */
    uint32_t prof_irq_scans;        /* irq_pick passes over a pending, masked set */
    int stop_req;                   /* dsp56k_stop */
    Dsp56kCompiled compiled;        /* dsp56k_set_compiled, or NULL */

    /* Current instruction. */
    uint32_t cur;            /* its address */
    uint32_t npc;            /* next address (or a jump target) */
    int flow;                /* it changed the flow of control */
    int extra;               /* REP repetitions beyond the first */
    int in_irq;              /* executing an interrupt vector word */
    int irq_level;
    uint32_t irq_ret;        /* main-program PC during an interrupt */
};

static void exec_one(Dsp56k *d, uint32_t addr);

/* exec_op and fast_exec: inlined where code compiled ahead of time calls
 * them with constant opcodes (see dsp56k_set_compiled). */
#if defined(_MSC_VER)
#define DSP56K_INLINE __forceinline
#elif defined(__GNUC__)
#define DSP56K_INLINE inline __attribute__((always_inline))
#else
#define DSP56K_INLINE inline
#endif

/* The functions an instruction's work goes through: inlined, and so made
 * specific to the opcode, in code compiled ahead of time; ordinary calls in
 * the interpreter, which runs them with opcodes known only at run time. */
#ifdef DSP56K_INTERNALS_ONLY
#define DSP56K_HOT DSP56K_INLINE
#else
#define DSP56K_HOT
#endif

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static inline int64_t sx56(uint64_t v) { return (int64_t)(v << 8) >> 8; }
static inline int32_t sx24(uint32_t v) { return (int32_t)(v << 8) >> 8; }

/* A 24-bit word as an accumulator value: MSP = w, LSP = 0, EXT = sign. */
static inline uint64_t word56(uint32_t w)
{
    return ((uint64_t)(int64_t)sx24(w & M24) << 24) & M56;
}

/* A 48-bit long word (hi:lo) as an accumulator value. */
static inline uint64_t long56(uint32_t hi, uint32_t lo)
{
    return word56(hi) | (lo & M24);
}

static inline void flag(Dsp56k *d, uint32_t bit, int on)
{
    if (on)
        d->sr |= bit;
    else
        d->sr &= ~bit;
}

static inline int scaling(const Dsp56k *d)
{
    int s = (d->sr >> 10) & 3;
    return s == 3 ? 0 : s;   /* 11 is reserved; treat as no scaling */
}

static uint32_t rev24(uint32_t v)
{
    uint32_t r = 0;
    int i;
    for (i = 0; i < 24; i++) {
        r = (r << 1) | (v & 1);
        v >>= 1;
    }
    return r;
}

/* ------------------------------------------------------------------ */
/* Memory                                                              */
/* ------------------------------------------------------------------ */

static DSP56K_HOT uint32_t mread(Dsp56k *d, int space, uint32_t addr)
{
    addr &= M24;
    if (addr < d->size[space])
        return d->mem[space][addr] & M24;
    if (d->prof_pc)
        d->prof_bus[space][0][addr & 0xFF]++;
    if (d->bus.read)
        return d->bus.read(d->bus.opaque, space, addr) & M24;
    return 0;
}

static DSP56K_HOT void mwrite(Dsp56k *d, int space, uint32_t addr, uint32_t v)
{
    addr &= M24;
    v &= M24;
    if (addr < d->size[space]) {
        d->mem[space][addr] = v;
        if (space == DSP56K_SPACE_P)
            d->cache[addr].valid = 0;
        return;
    }
    if (d->prof_pc)
        d->prof_bus[space][1][addr & 0xFF]++;
    if (d->bus.write)
        d->bus.write(d->bus.opaque, space, addr, v);
}

static inline uint32_t pread(Dsp56k *d, uint32_t addr)
{
    return mread(d, DSP56K_SPACE_P, addr);
}

/* The extension word of the current instruction. */
static inline uint32_t ext_word(Dsp56k *d)
{
    return pread(d, d->cur + 1);
}

/* ------------------------------------------------------------------ */
/* Interrupts and the system stack                                     */
/* ------------------------------------------------------------------ */

static void raise_irq(Dsp56k *d, uint32_t vec, int level)
{
    int i = (int)((vec >> 1) & 0x7F);
    if (d->irq[i] < 0)
        d->irq_pending++;
    if (d->irq[i] < level)
        d->irq[i] = (int8_t)level;
}

static void stack_error(Dsp56k *d)
{
    raise_irq(d, DSP56K_VEC_STACK_ERROR, 3);
}

/* Non-extended mode: SP[3:0] indexes 16 entries (entry 0 unused); SP[4] is
 * the stack-error flag and SP[5] the underflow flag. A push onto a full
 * stack makes SP read $10, a pull from an empty one $3F; both raise the
 * stack error interrupt. */
static DSP56K_HOT void push(Dsp56k *d, uint32_t hi, uint32_t lo)
{
    if ((d->sp & 0xF) == 0xF)
        stack_error(d);
    d->sp = (d->sp + 1) & 0x3F;
    d->ssh[d->sp & 0xF] = hi & M24;
    d->ssl[d->sp & 0xF] = lo & M24;
}

static DSP56K_HOT void pull(Dsp56k *d)
{
    if ((d->sp & 0xF) == 0)
        stack_error(d);
    d->sp = (d->sp - 1) & 0x3F;
}

static inline uint32_t tos_h(const Dsp56k *d) { return d->ssh[d->sp & 0xF]; }
static inline uint32_t tos_l(const Dsp56k *d) { return d->ssl[d->sp & 0xF]; }

/* ------------------------------------------------------------------ */
/* AGU                                                                 */
/* ------------------------------------------------------------------ */

/* r +/- n under modifier m (Table 4-2). */
static DSP56K_HOT uint32_t agu_add(uint32_t r, uint32_t m, uint32_t n, int sub)
{
    uint32_t m16 = m & 0xFFFF;
    r &= M24;
    n &= M24;
    if (m16 == 0xFFFF)                       /* linear */
        return (sub ? r - n : r + n) & M24;
    if (m16 == 0) {                          /* reverse carry */
        uint32_t a = rev24(r), b = rev24(n);
        return rev24((sub ? a - b : a + b) & M24);
    }
    if (m16 <= 0x7FFF) {                     /* modulo m16 + 1 */
        int32_t mod = (int32_t)m16 + 1;
        uint32_t mask = m16;
        int32_t delta = sx24(n), off;
        mask |= mask >> 1; mask |= mask >> 2; mask |= mask >> 4;
        mask |= mask >> 8;
        if (sub)
            delta = -delta;
        /* An offset that is a multiple of the block size 2^k moves the
         * pointer to the same place in another block. */
        if ((delta & (int32_t)mask) == 0)
            return (uint32_t)((int32_t)r + delta) & M24;
        off = (int32_t)(r & mask) + delta;
        if (off >= mod)
            off -= mod;
        else if (off < 0)
            off += mod;
        return ((r & ~mask) + (uint32_t)off) & M24;
    }
    if ((m16 & 0xC000) == 0x8000) {          /* multiple wrap-around */
        uint32_t mask = m16 & 0x3FFF;
        return (r & ~mask & M24) | ((sub ? r - n : r + n) & mask);
    }
    return (sub ? r - n : r + n) & M24;      /* reserved: linear */
}

static inline uint32_t agu_step(Dsp56k *d, int rn, uint32_t n, int sub)
{
    return agu_add(d->r[rn], d->m[rn], n, sub);
}

/* Effective address of MMMRRR modes 0-5 and 7 (Table 12-13), updating Rn.
 * Mode 6 (absolute / immediate) is the caller's. */
static DSP56K_HOT uint32_t ea_addr(Dsp56k *d, int mmm, int rrr)
{
    uint32_t r = d->r[rrr];
    switch (mmm) {
    case 0: d->r[rrr] = agu_step(d, rrr, d->n[rrr], 1); return r;
    case 1: d->r[rrr] = agu_step(d, rrr, d->n[rrr], 0); return r;
    case 2: d->r[rrr] = agu_step(d, rrr, 1, 1); return r;
    case 3: d->r[rrr] = agu_step(d, rrr, 1, 0); return r;
    case 4: return r;
    case 5: return agu_step(d, rrr, d->n[rrr], 0);
    case 7: d->r[rrr] = agu_step(d, rrr, 1, 1); return d->r[rrr];
    default: return ext_word(d);     /* 110000: absolute address */
    }
}

/* MMMRRR = 110100: immediate data in the extension word. */
static inline int ea_is_imm(int mmm, int rrr) { return mmm == 6 && rrr == 4; }

/* ------------------------------------------------------------------ */
/* Data ALU: condition codes, shifter/limiter, rounding                */
/* ------------------------------------------------------------------ */

/* E, U, N, Z of a 56-bit result (Table 5-1; E and U follow the scaling
 * mode). manual: the U equation prints "bit 47 xor bit 46" but the text
 * says U is set when the two bits are equal; the text is used. */
static DSP56K_HOT uint32_t eunz_bits(uint32_t sr, uint64_t r)
{
    int sm = (int)((sr >> 10) & 3);
    int top = sm == 1 ? 48 : sm == 2 ? 46 : 47;   /* 3 (reserved): as 0 */
    int64_t t = sx56(r) >> top;
    uint32_t f = 0;
    if ((uint64_t)(t + 1) > 1)                      /* t is neither 0 nor -1 */
        f |= SR_E;
    if (!(((r >> top) ^ (r >> (top - 1))) & 1))
        f |= SR_U;
    if ((r >> 55) & 1)
        f |= SR_N;
    if ((r & M56) == 0)
        f |= SR_Z;
    return f;
}

static DSP56K_HOT void ccr_eunz(Dsp56k *d, uint64_t r)
{
    d->sr = (d->sr & ~(SR_E | SR_U | SR_N | SR_Z)) | eunz_bits(d->sr, r);
}

/* N, Z, V of a logical result in bits 47..24. */
static DSP56K_HOT void ccr_logic(Dsp56k *d, uint32_t v1)
{
    flag(d, SR_N, (v1 >> 23) & 1);
    flag(d, SR_Z, (v1 & M24) == 0);
    d->sr &= ~SR_V;
}

static inline void set_v(Dsp56k *d, int v)
{
    flag(d, SR_V, v);
    if (v) {
        d->sr |= SR_L;
        d->overflowed++;
    }
}

/* Store an arithmetic result: arithmetic saturation (SR.SM, Table 3-1)
 * when allowed, then E U N Z V (L with V) and, when c >= 0, C. A rounded
 * positive saturation constant has its LSP cleared (section 3.2.3). */
static DSP56K_HOT void acc_result(Dsp56k *d, int ab, uint64_t r, int v, int c,
                       int sat_ok, int rounded)
{
    uint32_t sr = d->sr, clear = SR_E | SR_U | SR_N | SR_Z | SR_V, set;
    r &= M56;
    if (sat_ok && (sr & SR_SM)) {
        int e7 = (int)(r >> 55) & 1, e0 = (int)(r >> 48) & 1;
        int m23 = (int)(r >> 47) & 1;
        int code = (e7 << 2) | (e0 << 1) | m23;
        if (code != 0 && code != 7) {
            r = e7 ? 0xFF800000000000ull
                   : (rounded ? 0x007FFFFF000000ull : 0x007FFFFFFFFFFFull);
            v = 1;
        }
    }
    /* As ccr_eunz, set_v and flag(SR_C) would leave SR, in one write. */
    d->acc[ab] = r;
    set = eunz_bits(sr, r);
    if (v) {
        set |= SR_V | SR_L;
        d->overflowed++;
    }
    if (c >= 0) {
        clear |= SR_C;
        if (c)
            set |= SR_C;
    }
    d->sr = (sr & ~clear) | set;
}

/* S bit: data growth of the accumulator read to a bus (Table 5-1; the
 * table is printed twice with S1/S0 swapped; the SR bit 11-10 table is
 * used: no scaling 46^45, scale down 47^46, scale up 45^44). manual: the
 * equation ORs both accumulators; only the one actually read is used. */
static DSP56K_HOT void sbit(Dsp56k *d, uint64_t v)
{
    int sm = scaling(d);
    int b = sm == 1 ? 46 : sm == 2 ? 44 : 45;
    if (((v >> (b + 1)) ^ (v >> b)) & 1)
        d->sr |= SR_S;
}

/* The accumulator as seen through the shifter (scaling mode). */
static DSP56K_HOT int64_t acc_scaled(Dsp56k *d, int ab)
{
    int64_t s = sx56(d->acc[ab]);
    int sm = scaling(d);
    sbit(d, d->acc[ab]);
    if (sm == 1)
        s >>= 1;
    else if (sm == 2)
        s *= 2;
    return s;
}

/* A or B read as a 24-bit word over XDB/YDB: scaled, then limited. */
static DSP56K_HOT uint32_t acc_bus24(Dsp56k *d, int ab)
{
    int64_t s = acc_scaled(d, ab);
    if (s > 0x7FFFFFFFFFFFll) {
        d->sr |= SR_L;
        d->limited++;
        return 0x7FFFFF;
    }
    if (s < -0x800000000000ll) {
        d->sr |= SR_L;
        d->limited++;
        return 0x800000;
    }
    return (uint32_t)(s >> 24) & M24;
}

/* A or B read as a 48-bit long word (L: moves of A/B). */
static void acc_bus48(Dsp56k *d, int ab, uint32_t *hi, uint32_t *lo)
{
    int64_t s = acc_scaled(d, ab);
    if (s > 0x7FFFFFFFFFFFll) {
        d->sr |= SR_L;
        d->limited++;
        *hi = 0x7FFFFF;
        *lo = 0xFFFFFF;
    } else if (s < -0x800000000000ll) {
        d->sr |= SR_L;
        d->limited++;
        *hi = 0x800000;
        *lo = 0;
    } else {
        *hi = (uint32_t)(s >> 24) & M24;
        *lo = (uint32_t)s & M24;
    }
}

/* Round a 56-bit value at the scaling-mode position (bit 23, 24 scaled
 * down, 22 scaled up): convergent (RM = 0) or two's complement (RM = 1).
 * Sets *ovf on a positive overflow out of bit 55. */
static DSP56K_HOT uint64_t round56(Dsp56k *d, uint64_t v, int *ovf)
{
    int sm = scaling(d);
    int pos = sm == 1 ? 24 : sm == 2 ? 22 : 23;
    uint64_t low = (2ull << pos) - 1;        /* bits pos..0 */
    uint64_t r = (v + (1ull << pos)) & M56;
    if (!((v >> 55) & 1) && ((r >> 55) & 1))
        *ovf = 1;
    if (!(d->sr & SR_RM) && (r & low) == 0)
        r &= ~(2ull << pos);                 /* exactly half: to even */
    return r & ~low;
}

/* ------------------------------------------------------------------ */
/* Registers by six-bit code                                           */
/* ------------------------------------------------------------------ */

static int reg6_ok(int c)
{
    if (c < 4)
        return 0;
    if (c < 40)
        return 1;
    return c == RC_EP || c == RC_VBA || c == RC_SC || c >= RC_SZ;
}

/* Five-bit "encoding 2" (MOVEC control registers) to six-bit code. */
static int reg5c_to6(int c5)
{
    int c = c5 | 0x20;
    if (c5 < 8 || c5 == 10 || c5 == 16 || c5 == 17 || c5 >= 24)
        return c;
    return -1;
}

static DSP56K_HOT uint32_t reg_read(Dsp56k *d, int c)
{
    uint32_t v;
    switch (c) {
    case RC_X0: case RC_X1: case RC_Y0: case RC_Y1:
        return d->xr[c - RC_X0];
    case RC_A0: return (uint32_t)d->acc[0] & M24;
    case RC_B0: return (uint32_t)d->acc[1] & M24;
    case RC_A1: return (uint32_t)(d->acc[0] >> 24) & M24;
    case RC_B1: return (uint32_t)(d->acc[1] >> 24) & M24;
    case RC_A2:                     /* sign-extended to 24 bits */
    case RC_B2:
        v = (uint32_t)(d->acc[c - RC_A2] >> 48) & 0xFF;
        return (v & 0x80) ? v | 0xFFFF00 : v;
    case RC_A: return acc_bus24(d, 0);
    case RC_B: return acc_bus24(d, 1);
    case RC_EP: return d->ep;
    case RC_VBA: return d->vba;
    case RC_SC: return d->sc;
    case RC_SZ: return d->sz;
    case RC_SR: return d->sr;
    case RC_OMR: return d->omr;
    case RC_SP: return d->sp;
    case RC_SSH:                    /* reading SSH pulls */
        v = tos_h(d);
        pull(d);
        return v;
    case RC_SSL: return tos_l(d);
    case RC_LA: return d->la;
    case RC_LC: return d->lc;
    default:
        if (c >= RC_R0 && c < RC_R0 + 8) return d->r[c - RC_R0];
        if (c >= RC_N0 && c < RC_N0 + 8) return d->n[c - RC_N0];
        if (c >= RC_M0 && c < RC_M0 + 8) return d->m[c - RC_M0];
        return 0;
    }
}

static DSP56K_HOT void reg_write(Dsp56k *d, int c, uint32_t v)
{
    v &= M24;
    switch (c) {
    case RC_X0: case RC_X1: case RC_Y0: case RC_Y1:
        d->xr[c - RC_X0] = v;
        return;
    case RC_A0: case RC_B0:
        d->acc[c - RC_A0] = (d->acc[c - RC_A0] & ~(uint64_t)M24) | v;
        return;
    case RC_A1: case RC_B1:
        d->acc[c - RC_A1] = (d->acc[c - RC_A1] & ~((uint64_t)M24 << 24))
                          | ((uint64_t)v << 24);
        return;
    case RC_A2: case RC_B2:
        d->acc[c - RC_A2] = (d->acc[c - RC_A2] & M48)
                          | ((uint64_t)(v & 0xFF) << 48);
        return;
    case RC_A: case RC_B:
        d->acc[c - RC_A] = word56(v);
        return;
    case RC_EP: d->ep = v; return;
    case RC_VBA: d->vba = v & 0xFFFF00; return;
    case RC_SC: d->sc = v & 0x1F; return;
    case RC_SZ: d->sz = v; return;
    case RC_SR: d->sr = v & SR_WRITABLE; return;
    case RC_OMR: d->omr = v; return;
    case RC_SP: d->sp = v; return;
    case RC_SSH:                    /* writing SSH pushes */
        if ((d->sp & 0xF) == 0xF)
            stack_error(d);
        d->sp = (d->sp + 1) & 0x3F;
        d->ssh[d->sp & 0xF] = v;
        return;
    case RC_SSL: d->ssl[d->sp & 0xF] = v; return;
    case RC_LA: d->la = v; return;
    case RC_LC: d->lc = v; return;
    default:
        if (c >= RC_R0 && c < RC_R0 + 8) d->r[c - RC_R0] = v;
        else if (c >= RC_N0 && c < RC_N0 + 8) d->n[c - RC_N0] = v;
        else if (c >= RC_M0 && c < RC_M0 + 8) d->m[c - RC_M0] = v;
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Condition codes (Table 12-17)                                       */
/* ------------------------------------------------------------------ */

static DSP56K_HOT int cond(const Dsp56k *d, int cc)
{
    uint32_t sr = d->sr;
    int c = (sr & SR_C) != 0, v = (sr & SR_V) != 0, z = (sr & SR_Z) != 0;
    int n = (sr & SR_N) != 0, u = (sr & SR_U) != 0, e = (sr & SR_E) != 0;
    int l = (sr & SR_L) != 0, t;
    switch (cc & 7) {
    case 0: t = !c; break;                    /* CC */
    case 1: t = !(n ^ v); break;              /* GE */
    case 2: t = !z; break;                    /* NE */
    case 3: t = !n; break;                    /* PL */
    case 4: t = !(z | (!u & !e)); break;      /* NN */
    case 5: t = !e; break;                    /* EC */
    case 6: t = !l; break;                    /* LC */
    default: t = !(z | (n ^ v)); break;       /* GT */
    }
    return (cc & 8) ? !t : t;
}

/* ------------------------------------------------------------------ */
/* Data ALU operations                                                 */
/* ------------------------------------------------------------------ */

static const uint8_t qqq_pairs[16][2] = {
    /* indices into xr[]: X0 = 0, X1 = 1, Y0 = 2, Y1 = 3 */
    {0, 0}, {2, 2}, {1, 0}, {3, 2}, {0, 3}, {2, 0}, {1, 2}, {3, 1},
    {1, 1}, {3, 3}, {0, 1}, {2, 3}, {3, 0}, {0, 2}, {2, 1}, {1, 3}
};

/* JJJ 100..111 word sources: X0, Y0, X1, Y1. */
static const uint8_t jjj_word[4] = {0, 2, 1, 3};

static inline uint64_t xr_word(const Dsp56k *d, int i) { return word56(d->xr[i]); }

static DSP56K_HOT void op_add(Dsp56k *d, int ab, uint64_t s, int cin)
{
    uint64_t a = d->acc[ab];
    uint64_t sum = a + (s & M56) + (uint64_t)cin;
    uint64_t r = sum & M56;
    int v = (int)(((~(a ^ s) & (a ^ r)) >> 55) & 1);
    acc_result(d, ab, r, v, (int)((sum >> 56) & 1), 1, 0);
}

/* a - s - bin; stores into ab unless ab < 0 (compare: flags only). */
static DSP56K_HOT void op_sub(Dsp56k *d, int ab, uint64_t a, uint64_t s, int bin)
{
    uint64_t r;
    int v, c;
    a &= M56;
    s &= M56;
    r = (a - s - (uint64_t)bin) & M56;
    v = (int)((((a ^ s) & (a ^ r)) >> 55) & 1);
    c = a < s + (uint64_t)bin;
    if (ab >= 0) {
        acc_result(d, ab, r, v, c, 1, 0);
    } else {
        ccr_eunz(d, r);
        set_v(d, v);
        flag(d, SR_C, c);
    }
}

static inline uint64_t abs56(uint64_t v)
{
    return (v >> 55) & 1 ? (0 - v) & M56 : v;
}

/* Fractional products, aligned in a 56-bit accumulator. */
static int64_t mul_ss(uint32_t a, uint32_t b) { return (int64_t)sx24(a) * sx24(b) * 2; }
static int64_t mul_su(uint32_t a, uint32_t b) { return (int64_t)sx24(a) * (int64_t)(b & M24) * 2; }
static int64_t mul_uu(uint32_t a, uint32_t b) { return (int64_t)((uint64_t)(a & M24) * (b & M24) * 2); }

/* D = (accumulate ? base : 0) +/- p, optionally rounded. */
static DSP56K_HOT void op_mac(Dsp56k *d, int ab, uint64_t base, int64_t p, int neg,
                   int round, int sat_ok)
{
    uint64_t pv = (uint64_t)(neg ? -p : p) & M56;
    uint64_t r = (base + pv) & M56;
    int v = (int)(((~(base ^ pv) & (base ^ r)) >> 55) & 1);
    if (round)
        r = round56(d, r, &v);
    acc_result(d, ab, r, v, -1, sat_ok, round);
}

/* Shift left by n (0..56): C = last bit out (0 for n = 0), V = bit 55
 * changed at any time. update_c: whether C is written. */
static DSP56K_HOT void op_asl(Dsp56k *d, int ab, uint64_t a, int n, int update_c, int sat_ok)
{
    uint64_t r;
    int c = 0, v = 0;
    if (n > 56)
        n = 56;
    if (n > 0) {
        int64_t top = sx56(a) >> (n >= 55 ? 0 : 55 - n);
        c = (int)((a >> (56 - n)) & 1);
        v = !(top == 0 || top == -1);
        r = n == 56 ? 0 : (a << n) & M56;
    } else {
        r = a;
    }
    acc_result(d, ab, r, v, update_c ? c : -1, sat_ok, 0);
}

static DSP56K_HOT void op_asr(Dsp56k *d, int ab, uint64_t a, int n, int update_c, int sat_ok)
{
    uint64_t r;
    int c = 0;
    if (n > 56)
        n = 56;
    if (n > 0) {
        c = (int)((a >> (n - 1 > 55 ? 55 : n - 1)) & 1);
        r = (uint64_t)(sx56(a) >> (n > 55 ? 55 : n)) & M56;
    } else {
        r = a;
    }
    acc_result(d, ab, r, 0, update_c ? c : -1, sat_ok, 0);
}

static inline uint32_t acc1(const Dsp56k *d, int ab)
{
    return (uint32_t)(d->acc[ab] >> 24) & M24;
}

static DSP56K_HOT void set_acc1(Dsp56k *d, int ab, uint32_t v)
{
    d->acc[ab] = (d->acc[ab] & ~((uint64_t)M24 << 24)) | ((uint64_t)(v & M24) << 24);
    ccr_logic(d, v);
}

/* Logical shifts of bits 47..24 by n. */
static DSP56K_HOT void op_lsl(Dsp56k *d, int ab, int n)
{
    uint32_t v = acc1(d, ab);
    int c = 0;
    if (n > 0)
        c = n <= 24 ? (int)((v >> (24 - n)) & 1) : 0;
    v = n >= 24 ? 0 : (v << n) & M24;
    set_acc1(d, ab, v);
    flag(d, SR_C, c);
}

static DSP56K_HOT void op_lsr(Dsp56k *d, int ab, int n)
{
    uint32_t v = acc1(d, ab);
    int c = 0;
    if (n > 0)
        c = n <= 24 ? (int)((v >> (n - 1)) & 1) : 0;
    v = n >= 24 ? 0 : v >> n;
    set_acc1(d, ab, v);
    flag(d, SR_C, c);
}

/* The ALU byte of a parallel instruction (section 3 of Chapter 12).
 * Returns 0, or -1 for a reserved code. */
static int alu_valid(uint32_t op)
{
    op &= 0xFF;
    return !(op == 0x04 || op == 0x08 || op == 0x0C);
}

static DSP56K_HOT void alu_exec(Dsp56k *d, uint32_t op)
{
    int ab = (op >> 3) & 1, other = ab ^ 1;
    int jjj = (op >> 4) & 7, kkk = op & 7;
    uint64_t a = d->acc[ab];

    if (op & 0x80) {                         /* multiply: 1QQQ dkkk */
        const uint8_t *q = qqq_pairs[(op >> 4) & 7];
        int64_t p = mul_ss(d->xr[q[0]], d->xr[q[1]]);
        op_mac(d, ab, (op & 2) ? a : 0, p, (op >> 2) & 1, op & 1, 1);
        return;
    }
    if (jjj >= 4) {                          /* word sources X0 Y0 X1 Y1 */
        uint32_t w = d->xr[jjj_word[jjj - 4]];
        uint64_t s = word56(w);
        switch (kkk) {
        case 0: op_add(d, ab, s, 0); break;
        case 1: d->acc[ab] = s; break;       /* TFR */
        case 2: set_acc1(d, ab, acc1(d, ab) | w); break;
        case 3: set_acc1(d, ab, acc1(d, ab) ^ w); break;
        case 4: op_sub(d, ab, a, s, 0); break;
        case 5: op_sub(d, -1, a, s, 0); break;
        case 6: set_acc1(d, ab, acc1(d, ab) & w); break;
        default: op_sub(d, -1, abs56(a), abs56(s), 0); break;
        }
        return;
    }
    if (jjj >= 2) {                          /* X / Y long, or no source */
        int xy = jjj - 2;
        uint64_t s = long56(d->xr[xy * 2 + 1], d->xr[xy * 2]);
        int c = (d->sr & SR_C) != 0;
        uint32_t v1;
        switch (kkk) {
        case 0: op_add(d, ab, s, 0); break;
        case 1: op_add(d, ab, s, c); break;               /* ADC */
        case 2:                                           /* ASR / ASL */
            if (xy) op_asl(d, ab, a, 1, 1, 1);
            else op_asr(d, ab, a, 1, 1, 1);
            break;
        case 3:                                           /* LSR / LSL */
            if (xy) op_lsl(d, ab, 1);
            else op_lsr(d, ab, 1);
            break;
        case 4: op_sub(d, ab, a, s, 0); break;
        case 5: op_sub(d, ab, a, s, c); break;            /* SBC */
        case 6:
            if (xy) {                                     /* NEG */
                uint64_t r = (0 - a) & M56;
                acc_result(d, ab, r, a == 0x80000000000000ull, -1, 1, 0);
            } else {                                      /* ABS */
                acc_result(d, ab, abs56(a), a == 0x80000000000000ull, -1, 1, 0);
            }
            break;
        default:                                          /* ROR / ROL */
            v1 = acc1(d, ab);
            if (xy) {
                int out = (v1 >> 23) & 1;
                set_acc1(d, ab, ((v1 << 1) | (uint32_t)c) & M24);
                flag(d, SR_C, out);
            } else {
                int out = v1 & 1;
                set_acc1(d, ab, (v1 >> 1) | ((uint32_t)c << 23));
                flag(d, SR_C, out);
            }
            break;
        }
        return;
    }
    if (jjj == 0) {                          /* other accumulator */
        uint64_t s = d->acc[other];
        switch (kkk) {
        case 0: break;                                    /* MOVE */
        case 1: d->acc[ab] = s; break;                    /* TFR */
        case 2: {                                         /* ADDR */
            uint64_t h = (uint64_t)(sx56(a) >> 1) & M56;
            uint64_t sum = h + s, r = sum & M56;
            int v = (int)(((~(h ^ s) & (h ^ r)) >> 55) & 1);
            acc_result(d, ab, r, v, (int)((sum >> 56) & 1), 1, 0);
            break;
        }
        case 3:                                           /* TST */
            ccr_eunz(d, a);
            d->sr &= ~SR_V;
            break;
        case 5: op_sub(d, -1, a, s, 0); break;            /* CMP */
        case 6:                                           /* SUBR */
            op_sub(d, ab, (uint64_t)(sx56(a) >> 1) & M56, s, 0);
            break;
        case 7: op_sub(d, -1, abs56(a), abs56(s), 0); break;   /* CMPM */
        default: break;                                   /* reserved */
        }
        return;
    }
    /* jjj == 1 */
    {
        uint64_t s = d->acc[other];
        switch (kkk) {
        case 0: op_add(d, ab, s, 0); break;
        case 1: {                                         /* RND */
            int v = 0;
            uint64_t r = round56(d, a, &v);
            acc_result(d, ab, r, v, -1, 1, 1);
            break;
        }
        case 2: {                                         /* ADDL */
            uint64_t h = (a << 1) & M56;
            uint64_t sum = h + s, r = sum & M56;
            int v = (int)(((~(h ^ s) & (h ^ r)) >> 55) & 1);
            v |= (int)(((a >> 55) ^ (a >> 54)) & 1);
            acc_result(d, ab, r, v, (int)((sum >> 56) & 1), 1, 0);
            break;
        }
        case 3:                                           /* CLR */
            d->acc[ab] = 0;
            d->sr &= ~(SR_E | SR_N | SR_V);
            d->sr |= SR_U | SR_Z;
            break;
        case 4: op_sub(d, ab, a, s, 0); break;
        case 5: {                                         /* MAX / MAXM */
            /* Fixed operands A -> B. MAX: if B - A <= 0, A -> B.
             * MAXM: if |B| - |A| <= 0, A -> B. C clear if transferred. */
            int64_t bv = sx56(d->acc[1]), av = sx56(d->acc[0]);
            int take;
            if (ab) {
                take = bv - av <= 0;
            } else {
                int64_t ma = (int64_t)abs56(d->acc[0]), mb = (int64_t)abs56(d->acc[1]);
                take = mb - ma <= 0;
            }
            if (take)
                d->acc[1] = d->acc[0];
            flag(d, SR_C, !take);
            break;
        }
        case 6: {                                         /* SUBL */
            uint64_t h = (a << 1) & M56;
            uint64_t r = (h - s) & M56;
            int v = (int)((((h ^ s) & (h ^ r)) >> 55) & 1);
            v |= (int)(((a >> 55) ^ (a >> 54)) & 1);
            acc_result(d, ab, r, v, h < s, 1, 0);
            break;
        }
        default:                                          /* NOT */
            set_acc1(d, ab, ~acc1(d, ab) & M24);
            break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Classification                                                      */
/* ------------------------------------------------------------------ */

/* ea validity classes */
enum { EA_ALL, EA_ALT, EA_REGIND };

/* Is MMMRRR allowed in class cls? Adds the extension word to *len. */
static int ea_ok(uint32_t mmmrrr, int cls, int *len)
{
    int mmm = (mmmrrr >> 3) & 7, rrr = mmmrrr & 7;
    if (mmm != 6)
        return 1;
    if (cls == EA_REGIND)
        return 0;
    if (rrr == 0 || (rrr == 4 && cls == EA_ALL)) {
        *len = 2;
        return 1;
    }
    return 0;
}

static int classify_parallel(uint32_t w, int *len)
{
    *len = 1;
    if (!alu_valid(w))
        return OP_BAD;
    if (w & 0x800000)
        return OP_PXY;
    if ((w >> 22) == 1) {                    /* 01.. : X:, Y:, L: */
        int is_l = (w & 0x340000) == 0;
        if (w & 0x4000) {
            uint32_t ea = (w >> 8) & 0x3F;
            /* immediate only as a source (W = 1) and not for L: */
            int cls = (w & 0x8000) && !is_l ? EA_ALL : EA_ALT;
            if (!ea_ok(ea, cls, len))
                return OP_BAD;
        }
        return is_l ? OP_PL : OP_PX;
    }
    if ((w >> 21) == 1) {                    /* 001. */
        uint32_t e, dd;
        if (((w >> 16) & 0x1F) >= 4)
            return OP_PI;
        e = (w >> 13) & 0x1F;
        dd = (w >> 8) & 0x1F;
        if (e >= 4)
            return dd >= 4 ? OP_PR : OP_BAD;
        if (e == 0)
            return dd == 0 ? OP_PNONE : OP_BAD;
        if (e == 1)
            return (w & 0x1000) ? OP_PIFU : OP_PIF;
        if (e == 2)
            return OP_PU;
        return OP_BAD;
    }
    if ((w >> 20) == 1) {                    /* 0001: X:R / R:Y class I */
        int cls = (w & 0x8000) ? EA_ALL : EA_ALT;
        if (!ea_ok((w >> 8) & 0x3F, cls, len))
            return OP_BAD;
        return (w & 0x4000) ? OP_PRY1 : OP_PXR1;
    }
    /* 0000 100d x0MM MRRR: class II. manual: long absolute is excluded by
     * the text, but the diagram shows an extension box; it is accepted. */
    if (!ea_ok((w >> 8) & 0x3F, EA_ALT, len))
        return OP_BAD;
    return (w & 0x8000) ? OP_PRY2 : OP_PXR2;
}

static int classify(uint32_t w, int *len)
{
    uint32_t hi = (w >> 16) & 0xFF, mid = (w >> 8) & 0xFF, lo = w & 0xFF;
    uint32_t ea = mid & 0x3F;
    int t;

    *len = 1;
    if (hi >= 0x10 || ((hi == 0x08 || hi == 0x09) && !(mid & 0x40)))
        return classify_parallel(w, len);

    switch (hi) {
    case 0x00:
        if ((mid & 0x80) && !(lo & 0x80))
            return ea_ok(mid & 0x3F, EA_ALT, len) ? OP_MOVEP_PQ : OP_BAD;
        if ((lo & 0xFC) == 0xB8 || (lo & 0xFC) == 0xF8)
            return OP_ANDIORI;
        if (mid == 0x00) {
            switch (lo) {
            case 0x00: return OP_NOP;
            case 0x01: case 0x02: case 0x03: return OP_PCACHE;
            case 0x04: return OP_RTI;
            case 0x05: return OP_ILLEGAL;
            case 0x06: return OP_TRAP;
            case 0x08: case 0x09: case 0x0A: case 0x0B: return OP_INCDEC;
            case 0x0C: return OP_RTS;
            case 0x0E: case 0x0F: *len = 2; return OP_PLOCKR;
            case 0x84: return OP_RESET;
            case 0x86: return OP_WAIT;
            case 0x87: return OP_STOP;
            case 0x8C: return OP_ENDDO;
            default:
                return (lo & 0xF0) == 0x10 ? OP_TRAPCC : OP_BAD;
            }
        }
        if (mid == 0x02) {
            if (lo == 0x00) return OP_DEBUG;
            if (lo == 0x02 || lo == 0x03) { *len = 2; return OP_DOFOR; }
            return (lo & 0xF0) == 0x10 ? OP_BRKCC : OP_BAD;
        }
        if (mid == 0x03)
            return (lo & 0xF0) == 0x00 ? OP_DEBUG : OP_BAD;
        return OP_BAD;

    case 0x01:
        switch (mid >> 6) {
        case 0:
            if (!(lo & 0x80))
                return OP_BITQ;                       /* BCLR / BSET qq */
            if ((mid & 0xE0) == 0 && (lo & 0xC0) == 0xC0)
                return OP_MULN;
            if (mid == 0x24 || mid == 0x25)
                return ((mid & 1) == 0 && (lo & 0x40)) ? OP_BAD : OP_DMAC;
            if (mid == 0x26 || mid == 0x27)
                return OP_MULSU;
            return OP_BAD;
        case 1:
            if (!(lo & 0x80))
                return OP_BITQ;                       /* BCHG / BTST qq */
            if ((lo & 0xF0) == 0x80) {
                t = lo & 7;
                return (t == 1 || t == 7) ? OP_BAD : OP_ALUIS;
            }
            if (mid == 0x40 && (lo & 0xF0) == 0xC0) {
                t = lo & 7;
                *len = 2;
                return (t == 1 || t == 7) ? OP_BAD : OP_ALUIL;
            }
            if (mid == 0x41 && (lo & 0xC0) == 0xC0) {
                *len = 2;
                return OP_MULI;
            }
            return OP_BAD;
        case 2:
            if (lo & 0x80) { *len = 2; return OP_JBITQ; }
            return (mid == 0x80 && (lo & 0xC7) == 0x40) ? OP_DIV : OP_BAD;
        default:
            if (lo & 0x80) { *len = 2; return OP_JBITQ; }
            return ((mid & 0xF8) == 0xD8 && (lo & 0xF7) == 0x15) ? OP_NORM : OP_BAD;
        }

    case 0x02:
    case 0x03:
        if (lo & 0x80)
            return (lo & 0x0F) >= 4 ? OP_MOVERS : OP_BAD;
        if (hi == 0x02 && (mid & 0x08)) {
            return (lo & 0xF8) == 0 ? OP_TCC : OP_BAD;
        }
        t = (lo >> 4) & 7;
        if (t != 0 && t < 4)
            return OP_BAD;
        if (hi == 0x02 && ((mid & 7) || (lo & 7)))
            return OP_BAD;
        if (hi == 0x03 && (mid & 0x08))
            return OP_BAD;
        return OP_TCC;

    case 0x04:
        if (mid & 0x40) {
            switch (((lo >> 6) & 2) | ((lo >> 5) & 1)) {
            case 3:
                if (lo & 0x40) return OP_BAD;
                return (reg6_ok(mid & 0x3F) && reg5c_to6(lo & 0x1F) >= 0)
                       ? OP_MOVEC_R : OP_BAD;
            case 2:
            case 1:
                return reg6_ok(mid & 0x3F) ? OP_MOVEP_QR : OP_BAD;
            default:
                if (lo & 0x40) {
                    if (mid == 0x40 && (lo & 0xE0) == 0x40 && (lo & 0x1F) >= 4) {
                        *len = 2;
                        return OP_LRA;
                    }
                    return OP_BAD;
                }
                if ((lo & 0x1F) < 4)
                    return OP_BAD;
                if ((mid >> 5) == 2)
                    return OP_LUA;
                if ((mid >> 3) == 0x18)
                    return OP_LRA;
                return OP_BAD;
            }
        }
        if (!(mid & 0x80))
            return OP_LUAREL;
        *len = 2;
        return OP_BRBITQ;

    case 0x05:
        if (lo & 0x20) {
            if (reg5c_to6(lo & 0x1F) < 0)
                return OP_BAD;
            if (lo & 0x80)
                return (lo & 0x40) ? OP_BAD : OP_MOVEC_I;
            if (mid & 0x40) {
                int cls = (mid & 0x80) ? EA_ALL : EA_ALT;
                return ea_ok(ea, cls, len) ? OP_MOVEC_M : OP_BAD;
            }
            return OP_MOVEC_M;
        }
        t = (mid >> 2) & 3;
        if (t == 1 || t == 0)
            return OP_BSHORT;                         /* Bcc / BScc */
        return (mid & 0xF0) == 0 ? OP_BSHORT : OP_BAD; /* BRA / BSR */

    case 0x06:
        if (lo & 0x80) {
            t = (lo >> 4) & 7;
            if (t > 2)
                return OP_BAD;
            *len = t == 2 ? 1 : 2;
            return OP_DO;
        }
        if ((lo & 0x0F) || ((lo >> 4) & 3) == 3)
            return OP_BAD;
        *len = ((lo >> 4) & 3) == 2 ? 1 : 2;
        switch (mid >> 6) {
        case 0: return OP_DO;
        case 1: return ea_ok(ea, EA_REGIND, len) ? OP_DO : OP_BAD;
        case 3:
            if ((lo & 0x40) || !reg6_ok(ea) || ea == RC_SSH)
                return OP_BAD;
            return OP_DO;
        default: return OP_BAD;
        }

    case 0x07:
        if (mid & 0x40) {
            if (lo & 0x80) {
                if (lo & 0x40) return OP_BAD;
                if (!reg6_ok(lo & 0x3F)) return OP_BAD;
                return ea_ok(ea, (mid & 0x80) ? EA_ALL : EA_ALT, len) ? OP_MOVEM : OP_BAD;
            }
            return ea_ok(ea, (mid & 0x80) ? EA_ALL : EA_ALT, len) ? OP_MOVEP_QE : OP_BAD;
        }
        if (lo & 0x80)
            return ea_ok(ea, (mid & 0x80) ? EA_ALL : EA_ALT, len) ? OP_MOVEP_QE : OP_BAD;
        if ((lo & 0x40) || !reg6_ok(lo & 0x3F))
            return OP_BAD;
        return OP_MOVEM;

    case 0x08:
    case 0x09:                                        /* bit 14 set here */
        if (lo & 0x80)
            return ea_ok(ea, (mid & 0x80) ? EA_ALL : EA_ALT, len) ? OP_MOVEP_PE : OP_BAD;
        if (lo & 0x40)
            return ea_ok(ea, (mid & 0x80) ? EA_ALL : EA_ALT, len) ? OP_MOVEP_PP : OP_BAD;
        return reg6_ok(ea) ? OP_MOVEP_PR : OP_BAD;

    case 0x0A:
    case 0x0B:
        switch (mid >> 6) {
        case 3:
            if (!(lo & 0x80)) {             /* bit ops / jumps on a register */
                if (!reg6_ok(ea))
                    return OP_BAD;
                if (lo & 0x40)
                    return OP_BIT;
                *len = 2;
                return OP_JBIT;
            }
            if (lo == 0x80 || (lo & 0xF0) == 0xA0)
                return ea_ok(ea, EA_ALT, len) ? OP_JEA : OP_BAD;
            if (lo == 0x81)
                return ea_ok(ea, EA_ALT, len) ? OP_PLOCK : OP_BAD;
            if ((lo & 0xEF) == 0xC0)
                return ea_ok(ea, EA_ALT, len) ? OP_VSL : OP_BAD;
            return OP_BAD;
        case 1:
            if ((lo & 0x80) && (mid & 0x38) == 0x30) {
                *len = 2;
                return reg6_ok(lo & 0x3F) ? OP_MOVERL : OP_BAD;
            }
            if (lo & 0x80) {
                *len = 2;
                return ea_ok(ea, EA_REGIND, len) ? OP_JBIT : OP_BAD;
            }
            return ea_ok(ea, EA_ALT, len) ? OP_BIT : OP_BAD;
        default:
            if (lo & 0x80) { *len = 2; return OP_JBIT; }
            return OP_BIT;
        }

    case 0x0C:
    case 0x0D:
        if ((mid & 0xF0) == 0)
            return OP_JABS;                           /* JMP / JSR xxx */
        if (hi == 0x0C && (mid & 0xF8) == 0x18) {
            switch (mid) {
            case 0x18:
                if ((lo & 0x6E) != 0) return OP_BAD;
                *len = 2;
                return OP_EXTRACT;
            case 0x19:
                if ((lo & 0x80) || (lo & 0x0E) || ((lo >> 4) & 7) < 2) return OP_BAD;
                *len = 2;
                return OP_INSERT;
            case 0x1A:
                if ((lo & 0x60) || ((lo >> 1) & 7) < 2) return OP_BAD;
                return OP_EXTRACT;
            case 0x1B:
                if (((lo >> 1) & 7) < 2) return OP_BAD;
                if (lo & 0x80)
                    return (lo & 0x70) == 0 ? OP_MERGE : OP_BAD;
                return ((lo >> 4) & 7) < 2 ? OP_BAD : OP_INSERT;
            case 0x1C:
            case 0x1D:
                return OP_SHIFTI;
            case 0x1E:
                if ((lo & 0xFC) == 0)
                    return OP_BFU1E;                  /* CLB */
                if (lo & 0x80)
                    return OP_BFU1E;                  /* LSL / LSR # */
                if ((lo & 0xF0) == 0x00)
                    return OP_BAD;
                return ((lo >> 1) & 7) < 2 ? OP_BAD : OP_BFU1E;
            default:
                if ((lo & 0xF0) != 0xF0) return OP_BAD;
                t = (lo >> 1) & 7;
                return (t != 0 && t < 4) ? OP_BAD : OP_CMPU;
            }
        }
        if (hi == 0x0D && mid == 0x10) {
            if (lo == 0xC0 || lo == 0x80 || (lo & 0xF0) == 0x00 || (lo & 0xF0) == 0x40) {
                *len = 2;
                return OP_BLONG;
            }
            return OP_BAD;
        }
        if (hi == 0x0D && (mid & 0xF8) == 0x18) {
            if (lo == 0xC0 || lo == 0x80 || (lo & 0xF0) == 0x00 || (lo & 0xF0) == 0x40)
                return OP_BREG;
            return OP_BAD;
        }
        if ((mid >> 6) == 2) {                        /* ea / aa */
            *len = 2;
            if (lo & 0x80)
                return OP_BRBIT;
            return ea_ok(ea, EA_REGIND, len) ? OP_BRBIT : OP_BAD;
        }
        if ((mid >> 6) == 3) {                        /* pp / reg */
            *len = 2;
            if (lo & 0x80)
                return ((lo & 0x40) || !reg6_ok(ea)) ? OP_BAD : OP_BRBIT;
            return OP_BRBIT;
        }
        return OP_BAD;

    case 0x0E:
    case 0x0F:
        return OP_JABS;                               /* Jcc / JScc xxx */
    default:
        return OP_BAD;
    }
}

#ifndef DSP56K_INTERNALS_ONLY
int dsp56k_decode(uint32_t opcode, int *words, const char **form)
{
    int len, op = classify(opcode & M24, &len);
    if (words)
        *words = op == OP_BAD ? 1 : len;
    if (form)
        *form = op_names[op];
    return op != OP_BAD;
}
#endif

/* ------------------------------------------------------------------ */
/* Flow of control                                                     */
/* ------------------------------------------------------------------ */

static inline void jump(Dsp56k *d, uint32_t target)
{
    d->npc = target & M24;
    d->flow = 1;
}

/* Subroutine call. Inside an interrupt vector this forms a long interrupt
 * (section 2.3.2.5): the return address is the interrupted PC, and after
 * SR is stacked LF, S1:S0 and SA are cleared and the mask is raised above
 * the interrupt's level. */
static void call(Dsp56k *d, uint32_t target)
{
    push(d, d->in_irq ? d->irq_ret : d->npc, d->sr);
    if (d->in_irq) {
        int mask = d->irq_level + 1 > 3 ? 3 : d->irq_level + 1;
        d->sr &= ~(SR_LF | DSP56K_SR_S0 | DSP56K_SR_S1 | SR_SA | DSP56K_SR_I0 | DSP56K_SR_I1);
        d->sr |= (uint32_t)mask << 8;
    }
    jump(d, target);
}

static void illegal(Dsp56k *d, uint32_t w)
{
    d->illegal_count++;
    d->illegal_pc = d->cur;
    d->illegal_op = w;
    raise_irq(d, DSP56K_VEC_ILLEGAL, 3);
}

/* Leave the current hardware loop: restore LF and FV from the stacked SR,
 * pull the PC:SR level, restore LA and LC, pull again. */
static void loop_exit(Dsp56k *d)
{
    uint32_t l = tos_l(d);
    d->sr = (d->sr & ~(SR_LF | SR_FV)) | (l & (SR_LF | SR_FV));
    pull(d);
    d->la = tos_h(d);
    d->lc = tos_l(d);
    pull(d);
}

/* ------------------------------------------------------------------ */
/* Bit operations                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    int is_reg;
    int reg;
    int space;
    uint32_t addr;
} Loc;

enum { LK_AA, LK_EA, LK_PP, LK_REG, LK_QQ };

static void loc_make(Dsp56k *d, uint32_t w, int kind, Loc *l)
{
    uint32_t f = (w >> 8) & 0x3F;
    l->is_reg = 0;
    l->reg = 0;
    l->space = (w >> 6) & 1;
    switch (kind) {
    case LK_AA: l->addr = f; break;
    case LK_EA: l->addr = ea_addr(d, (int)(f >> 3), (int)(f & 7)); break;
    case LK_PP: l->addr = 0xFFFFC0 | f; break;
    case LK_QQ: l->addr = 0xFFFF80 | f; break;
    default: l->is_reg = 1; l->reg = (int)f; l->addr = 0; break;
    }
}

static uint32_t loc_read(Dsp56k *d, const Loc *l)
{
    return l->is_reg ? reg_read(d, l->reg) : mread(d, l->space, l->addr);
}

static void loc_write(Dsp56k *d, const Loc *l, uint32_t v)
{
    if (l->is_reg)
        reg_write(d, l->reg, v);
    else
        mwrite(d, l->space, l->addr, v);
}

/* op: 0 BCLR, 1 BSET, 2 BCHG, 3 BTST. */
static void bit_manip(Dsp56k *d, const Loc *l, int bit, int op)
{
    uint32_t v = loc_read(d, l), m = bit < 24 ? 1u << bit : 0;
    int b = (v & m) != 0;
    flag(d, SR_C, b);
    if (l->is_reg && l->reg == RC_SR)
        v = d->sr;
    if (op == 3)
        return;
    if (op == 0) v &= ~m;
    else if (op == 1) v |= m;
    else v ^= m;
    loc_write(d, l, v);
}

static int bit_test(Dsp56k *d, const Loc *l, int bit)
{
    uint32_t v = loc_read(d, l);
    return bit < 24 ? (int)((v >> bit) & 1) : 0;
}

/* ------------------------------------------------------------------ */
/* Parallel instructions                                               */
/* ------------------------------------------------------------------ */

static void pw_reg(PendingWrite *p, int reg, uint32_t v)
{
    p->kind = PW_REG;
    p->reg = (uint8_t)reg;
    p->v = v;
}

static void pw_mem(PendingWrite *p, int space, uint32_t addr, uint32_t v)
{
    p->kind = PW_MEM;
    p->space = (uint8_t)space;
    p->addr = addr;
    p->v = v;
}

/* Read the L: register pair LLL (Table 12-15). */
static void long_read(Dsp56k *d, int lll, uint32_t *hi, uint32_t *lo)
{
    switch (lll) {
    case 0: *hi = acc1(d, 0); *lo = (uint32_t)d->acc[0] & M24; break;
    case 1: *hi = acc1(d, 1); *lo = (uint32_t)d->acc[1] & M24; break;
    case 2: *hi = d->xr[1]; *lo = d->xr[0]; break;
    case 3: *hi = d->xr[3]; *lo = d->xr[2]; break;
    case 4: acc_bus48(d, 0, hi, lo); break;
    case 5: acc_bus48(d, 1, hi, lo); break;
    case 6: *hi = acc_bus24(d, 0); *lo = acc_bus24(d, 1); break;
    default: *hi = acc_bus24(d, 1); *lo = acc_bus24(d, 0); break;
    }
}

static void long_write(Dsp56k *d, int lll, uint32_t hi, uint32_t lo)
{
    switch (lll) {
    case 0:
    case 1:
        d->acc[lll] = (d->acc[lll] & ~M48) | ((uint64_t)hi << 24) | lo;
        break;
    case 2: d->xr[1] = hi; d->xr[0] = lo; break;
    case 3: d->xr[3] = hi; d->xr[2] = lo; break;
    case 4: d->acc[0] = long56(hi, lo); break;
    case 5: d->acc[1] = long56(hi, lo); break;
    case 6: d->acc[0] = word56(hi); d->acc[1] = word56(lo); break;
    default: d->acc[1] = word56(hi); d->acc[0] = word56(lo); break;
    }
}

/* X:Y: address: mode 00 (Rn), 01 (Rn)+Nn, 10 (Rn)-, 11 (Rn)+. */
static uint32_t xy_addr(Dsp56k *d, int mode, int rn)
{
    uint32_t r = d->r[rn];
    switch (mode) {
    case 0: break;
    case 1: d->r[rn] = agu_step(d, rn, d->n[rn], 0); break;
    case 2: d->r[rn] = agu_step(d, rn, 1, 1); break;
    default: d->r[rn] = agu_step(d, rn, 1, 0); break;
    }
    return r;
}

/* Encoding 4 (U move, LUA): 00 -Nn, 01 +Nn, 10 -1, 11 +1. */
static uint32_t enc4_update(Dsp56k *d, int mm, int rn)
{
    switch (mm) {
    case 0: return agu_step(d, rn, d->n[rn], 1);
    case 1: return agu_step(d, rn, d->n[rn], 0);
    case 2: return agu_step(d, rn, 1, 1);
    default: return agu_step(d, rn, 1, 0);
    }
}

static const uint8_t ee_regs[4] = {RC_X0, RC_X1, RC_A, RC_B};
static const uint8_t ff_regs[4] = {RC_Y0, RC_Y1, RC_A, RC_B};

static void exec_parallel(Dsp56k *d, int op, uint32_t w)
{
    PendingWrite pw[2];
    int np = 0, do_alu = 1, keep_ccr = 0, i;
    uint32_t mmm = (w >> 11) & 7, rrr = (w >> 8) & 7, v, hi, lo, addr;

    /* A single move with no Data ALU operation -- over half of what an
     * effects program runs -- has no ALU step between reading its source
     * and writing its destination: do both at once, in the same order as
     * below (address update, then source, then destination). */
    if (!(w & 0xFF)) {
        if (op == OP_PX && !ea_is_imm((int)mmm, (int)rrr)) {
            int reg = (int)(((w >> 17) & 0x18) | ((w >> 16) & 7));
            int space = (w >> 19) & 1;
            addr = (w & 0x4000) ? ea_addr(d, (int)mmm, (int)rrr) : (w >> 8) & 0x3F;
            if (w & 0x8000)
                reg_write(d, reg, mread(d, space, addr));
            else
                mwrite(d, space, addr, reg_read(d, reg));
            return;
        }
        if (op == OP_PR) {
            reg_write(d, (int)((w >> 8) & 0x1F), reg_read(d, (int)((w >> 13) & 0x1F)));
            return;
        }
    }

    switch (op) {
    case OP_PNONE:
        break;
    case OP_PIF:
    case OP_PIFU:
        do_alu = cond(d, (int)((w >> 8) & 0xF));
        keep_ccr = op == OP_PIF;
        break;
    case OP_PI: {
        int dd = (int)((w >> 16) & 0x1F);
        uint32_t imm = (w >> 8) & 0xFF;
        /* X0-Y1, A, B: a signed fraction in the 8 MSBs; other
         * registers: an unsigned integer in the LSBs. */
        if ((dd >= RC_X0 && dd <= RC_Y1) || dd == RC_A || dd == RC_B)
            imm <<= 16;
        pw_reg(&pw[np++], dd, imm);
        break;
    }
    case OP_PR:
        v = reg_read(d, (int)((w >> 13) & 0x1F));
        pw_reg(&pw[np++], (int)((w >> 8) & 0x1F), v);
        break;
    case OP_PU:
        d->r[rrr] = enc4_update(d, (int)((w >> 11) & 3), (int)rrr);
        break;
    case OP_PX: {
        int reg = (int)(((w >> 17) & 0x18) | ((w >> 16) & 7));
        int space = (w >> 19) & 1;
        if (w & 0x4000) {
            if (ea_is_imm((int)mmm, (int)rrr)) {
                pw_reg(&pw[np++], reg, ext_word(d));
                break;
            }
            addr = ea_addr(d, (int)mmm, (int)rrr);
        } else {
            addr = (w >> 8) & 0x3F;
        }
        if (w & 0x8000)
            pw_reg(&pw[np++], reg, mread(d, space, addr));
        else
            pw_mem(&pw[np++], space, addr, reg_read(d, reg));
        break;
    }
    case OP_PL: {
        int lll = (int)(((w >> 17) & 4) | ((w >> 16) & 3));
        addr = (w & 0x4000) ? ea_addr(d, (int)mmm, (int)rrr) : (w >> 8) & 0x3F;
        if (w & 0x8000) {
            pw[np].kind = PW_LONG;
            pw[np].reg = (uint8_t)lll;
            pw[np].v = mread(d, DSP56K_SPACE_X, addr);
            pw[np].v2 = mread(d, DSP56K_SPACE_Y, addr);
            np++;
        } else {
            long_read(d, lll, &hi, &lo);
            pw_mem(&pw[np++], DSP56K_SPACE_X, addr, hi);
            pw_mem(&pw[np++], DSP56K_SPACE_Y, addr, lo);
        }
        break;
    }
    case OP_PXY: {
        int rx = (int)rrr, ry = (int)((w >> 13) & 3) + ((rrr & 4) ? 0 : 4);
        uint32_t ax = xy_addr(d, (int)((w >> 11) & 3), rx);
        uint32_t ay = xy_addr(d, (int)((w >> 20) & 3), ry);
        int ex = ee_regs[(w >> 18) & 3], fy = ff_regs[(w >> 16) & 3];
        if (w & 0x8000)
            pw_reg(&pw[np++], ex, mread(d, DSP56K_SPACE_X, ax));
        else
            pw_mem(&pw[np++], DSP56K_SPACE_X, ax, reg_read(d, ex));
        if (w & 0x400000)
            pw_reg(&pw[np++], fy, mread(d, DSP56K_SPACE_Y, ay));
        else
            pw_mem(&pw[np++], DSP56K_SPACE_Y, ay, reg_read(d, fy));
        break;
    }
    case OP_PXR1: {
        int ff = ee_regs[(w >> 18) & 3];
        int s2 = (w >> 17) & 1, d2 = (w & 0x10000) ? RC_Y1 : RC_Y0;
        if (w & 0x8000) {
            if (ea_is_imm((int)mmm, (int)rrr))
                v = ext_word(d);
            else
                v = mread(d, DSP56K_SPACE_X, ea_addr(d, (int)mmm, (int)rrr));
            pw_reg(&pw[np++], ff, v);
        } else {
            addr = ea_addr(d, (int)mmm, (int)rrr);
            pw_mem(&pw[np++], DSP56K_SPACE_X, addr, reg_read(d, ff));
        }
        pw_reg(&pw[np++], d2, acc_bus24(d, s2));
        break;
    }
    case OP_PRY1: {
        int s1 = (w >> 19) & 1, d1 = (w & 0x40000) ? RC_X1 : RC_X0;
        int ff = ff_regs[(w >> 16) & 3];
        pw_reg(&pw[np++], d1, acc_bus24(d, s1));
        if (w & 0x8000) {
            if (ea_is_imm((int)mmm, (int)rrr))
                v = ext_word(d);
            else
                v = mread(d, DSP56K_SPACE_Y, ea_addr(d, (int)mmm, (int)rrr));
            pw_reg(&pw[np++], ff, v);
        } else {
            addr = ea_addr(d, (int)mmm, (int)rrr);
            pw_mem(&pw[np++], DSP56K_SPACE_Y, addr, reg_read(d, ff));
        }
        break;
    }
    case OP_PXR2:
    case OP_PRY2: {
        int ab = (w >> 16) & 1;
        int space = op == OP_PXR2 ? DSP56K_SPACE_X : DSP56K_SPACE_Y;
        addr = ea_addr(d, (int)mmm, (int)rrr);
        pw_mem(&pw[np++], space, addr, acc_bus24(d, ab));
        pw_reg(&pw[np++], RC_A + ab, d->xr[op == OP_PXR2 ? 0 : 2]);
        break;
    }
    default:
        break;
    }

    if (do_alu && (w & 0xFF)) {
        uint32_t ccr = d->sr & 0xFF;
        alu_exec(d, w & 0xFF);
        if (keep_ccr)
            d->sr = (d->sr & ~0xFFu) | ccr;
    }

    for (i = 0; i < np; i++) {
        if (pw[i].kind == PW_REG)
            reg_write(d, pw[i].reg, pw[i].v);
        else if (pw[i].kind == PW_MEM)
            mwrite(d, pw[i].space, pw[i].addr, pw[i].v);
        else
            long_write(d, pw[i].reg, pw[i].v & M24, pw[i].v2 & M24);
    }
}

/* ------------------------------------------------------------------ */
/* Non-parallel instructions                                           */
/* ------------------------------------------------------------------ */

/* sss / SSS control-register field: 010 A1, 011 B1, 100 X0, 101 Y0,
 * 110 X1, 111 Y1. */
static uint32_t sss_read(const Dsp56k *d, int sss)
{
    switch (sss & 7) {
    case 2: return acc1(d, 0);
    case 3: return acc1(d, 1);
    case 4: return d->xr[0];
    case 5: return d->xr[2];
    case 6: return d->xr[1];
    default: return d->xr[3];
    }
}

/* The source of DO/DOR/REP. */
static uint32_t loop_count(Dsp56k *d, uint32_t w)
{
    uint32_t mid = (w >> 8) & 0xFF;
    if (w & 0x80)
        return ((w & 0xF) << 8) | mid;
    switch (mid >> 6) {
    case 0: return mread(d, (w >> 6) & 1, mid & 0x3F);
    case 1: return mread(d, (w >> 6) & 1, ea_addr(d, (int)((mid >> 3) & 7), (int)(mid & 7)));
    default: return reg_read(d, (int)(mid & 0x3F));
    }
}

static void exec_do(Dsp56k *d, uint32_t w)
{
    int kind = (w >> 4) & 3;                 /* 0 DO, 1 DOR, 2 REP */
    uint32_t count, la;

    if (kind == 2) {                         /* REP */
        uint32_t saved = d->lc, at, i;
        count = loop_count(d, w) & M24;
        if (count == 0)
            count = 0x10000;
        at = d->npc;
        for (i = count; i >= 1; i--) {
            d->lc = i;
            exec_one(d, at);
        }
        d->lc = saved;
        d->extra += (int)count;
        return;
    }

    /* Cycle 1 stacks LA:LC before the source is read: DO SP counts
     * SP + 1, DO SSL counts the LC just stacked. */
    push(d, d->la, d->lc);
    count = loop_count(d, w) & M24;
    la = ext_word(d);
    if (kind == 1)
        la = (d->cur + la) & M24;
    if (count == 0) {
        if (d->sr & SR_SC) {
            count = 0x10000;
        } else {                             /* skip the loop */
            pull(d);
            jump(d, la + 1);
            return;
        }
    }
    d->lc = count;
    push(d, d->npc, d->sr);
    d->la = la;
    d->sr |= SR_LF;
}

static void exec_bfu1e(Dsp56k *d, uint32_t w)
{
    uint32_t lo = w & 0xFF;
    int dd = lo & 1;
    if ((lo & 0xFC) == 0) {                  /* CLB S,D */
        uint64_t a = d->acc[(lo >> 1) & 1];
        int32_t res = 0;
        if (a != 0) {
            int top = (int)((a >> 55) & 1), cnt = 0, i;
            for (i = 55; i >= 0 && (int)((a >> i) & 1) == top; i--)
                cnt++;
            res = 9 - cnt;
        }
        d->acc[dd] = word56((uint32_t)res & M24);
        ccr_logic(d, (uint32_t)res & M24);
        return;
    }
    if ((lo & 0xC0) == 0x80) {               /* LSL #ii,D */
        op_lsl(d, dd, (int)((lo >> 1) & 0x1F));
        return;
    }
    if ((lo & 0xC0) == 0xC0) {               /* LSR #ii,D */
        op_lsr(d, dd, (int)((lo >> 1) & 0x1F));
        return;
    }
    {
        uint32_t s = sss_read(d, (int)((lo >> 1) & 7));
        switch (lo >> 4) {
        case 1: op_lsl(d, dd, (int)(s & 0x3F)); break;
        case 3: op_lsr(d, dd, (int)(s & 0x3F)); break;
        case 2: {                            /* NORMF */
            int32_t n = sx24(s);
            if (n >= 0)
                op_asr(d, dd, d->acc[dd], n, 0, 0);
            else
                op_asl(d, dd, d->acc[dd], -n, 0, 0);
            break;
        }
        case 4: case 5:                      /* ASL S1,S2,D */
            op_asl(d, dd, d->acc[(lo >> 4) & 1], (int)(s & 0x3F), 1, 0);
            break;
        default:                             /* ASR S1,S2,D */
            op_asr(d, dd, d->acc[(lo >> 4) & 1], (int)(s & 0x3F), 1, 0);
            break;
        }
    }
}

static void exec_bitfield(Dsp56k *d, int op, uint32_t w)
{
    uint32_t lo = w & 0xFF, mid = (w >> 8) & 0xFF, ctl;
    int dd = lo & 1;
    if (op == OP_MERGE) {
        uint32_t s = sss_read(d, (int)((lo >> 1) & 7));
        set_acc1(d, dd, ((s & 0xFFF) << 12) | (acc1(d, dd) & 0xFFF));
        return;
    }
    ctl = (mid == 0x18 || mid == 0x19) ? ext_word(d) : sss_read(d, (int)((lo >> 1) & 7));
    {
        int off = (int)(ctl & 0x3F), width = (int)((ctl >> 12) & 0x3F);
        uint64_t mask = width >= 56 ? M56 : ((1ull << width) - 1), r;
        if (op == OP_EXTRACT) {
            uint64_t s2 = d->acc[(lo >> 4) & 1];
            r = off >= 56 ? 0 : (s2 >> off) & mask;
            if (!(lo & 0x80) && width > 0 && width < 56 && ((r >> (width - 1)) & 1))
                r |= ~mask;                  /* EXTRACT sign-extends */
        } else {
            uint64_t s2;
            switch ((lo >> 4) & 7) {
            case 2: s2 = d->acc[0] & M24; break;
            case 3: s2 = d->acc[1] & M24; break;
            case 4: s2 = d->xr[0]; break;
            case 5: s2 = d->xr[2]; break;
            case 6: s2 = d->xr[1]; break;
            default: s2 = d->xr[3]; break;
            }
            if (width > 24)
                width = 24;
            mask = (1ull << width) - 1;
            r = d->acc[dd];
            if (off < 56)
                r = (r & ~(mask << off)) | ((s2 & mask) << off);
        }
        r &= M56;
        d->acc[dd] = r;
        ccr_eunz(d, r);
        d->sr &= ~(SR_V | SR_C);
    }
}

/* DIV S,D (one non-restoring division step). */
static void exec_div(Dsp56k *d, uint32_t w)
{
    int ab = (w >> 3) & 1;
    uint32_t s = d->xr[jjj_word[(w >> 4) & 3]];
    uint64_t a = d->acc[ab], sv = word56(s), r;
    int c = (d->sr & SR_C) != 0;
    int vsh = (int)(((a >> 55) ^ (a >> 54)) & 1);
    r = ((a << 1) | (uint64_t)c) & M56;
    if (((a >> 55) ^ (s >> 23)) & 1)
        r = (r + sv) & M56;
    else
        r = (r - sv) & M56;
    d->acc[ab] = r;
    flag(d, SR_V, vsh);
    if (vsh)
        d->sr |= SR_L;
    flag(d, SR_C, !((r >> 55) & 1));
}

static void exec_norm(Dsp56k *d, uint32_t w)
{
    int ab = (w >> 3) & 1, rn = (w >> 8) & 7;
    uint32_t sr = d->sr;
    int e = (sr & SR_E) != 0, u = (sr & SR_U) != 0, z = (sr & SR_Z) != 0;
    if (!e && u && !z) {
        op_asl(d, ab, d->acc[ab], 1, 0, 0);
        d->r[rn] = agu_step(d, rn, 1, 1);
    } else if (e) {
        op_asr(d, ab, d->acc[ab], 1, 0, 0);
        d->r[rn] = agu_step(d, rn, 1, 0);
    }
}

static void exec_tcc(Dsp56k *d, uint32_t w)
{
    uint32_t hi = (w >> 16) & 0xFF, mid = (w >> 8) & 0xFF, lo = w & 0xFF;
    int acc_move = !(hi == 0x02 && (mid & 0x08));
    int r_move = hi == 0x03 || (mid & 0x08);
    if (!cond(d, (int)((mid >> 4) & 0xF)))
        return;
    if (acc_move) {
        int ab = (lo >> 3) & 1, jjj = (lo >> 4) & 7;
        d->acc[ab] = jjj == 0 ? d->acc[ab ^ 1] : xr_word(d, jjj_word[jjj - 4]);
    }
    if (r_move)
        d->r[lo & 7] = d->r[mid & 7];
}

/* Multiply forms outside the parallel set. */
static void exec_mul(Dsp56k *d, int op, uint32_t w)
{
    uint32_t mid = (w >> 8) & 0xFF, lo = w & 0xFF;
    int ab = (lo >> 3) & 1, neg = (lo >> 2) & 1;
    uint64_t base;
    int64_t p;

    switch (op) {
    case OP_MULN: {                          /* S * 2^-n */
        static const uint8_t qq[4] = {3, 0, 2, 1};      /* Y1 X0 Y0 X1 */
        int n = (int)(mid & 0x1F);
        p = ((int64_t)sx24(d->xr[qq[(lo >> 4) & 3]]) * (1ll << 24)) >> n;
        op_mac(d, ab, (lo & 2) ? d->acc[ab] : 0, p, neg, lo & 1, 1);
        return;
    }
    case OP_MULI: {                          /* #xxxx * S */
        static const uint8_t qq[4] = {0, 2, 1, 3};      /* X0 Y0 X1 Y1 */
        p = mul_ss(ext_word(d), d->xr[qq[(lo >> 4) & 3]]);
        op_mac(d, ab, (lo & 2) ? d->acc[ab] : 0, p, neg, lo & 1, 1);
        return;
    }
    default: {
        const uint8_t *q = qqq_pairs[lo & 0xF];
        uint32_t s1 = d->xr[q[0]], s2 = d->xr[q[1]];
        int uu = (lo >> 6) & 1;
        ab = (lo >> 5) & 1;
        neg = (lo >> 4) & 1;
        if (op == OP_DMAC) {
            int ss = (int)(((mid & 1) << 1) | (uint32_t)uu);
            p = ss == 0 ? mul_ss(s1, s2) : ss == 2 ? mul_su(s1, s2) : mul_uu(s1, s2);
            base = (uint64_t)(sx56(d->acc[ab]) >> 24) & M56;
            op_mac(d, ab, base, p, neg, 0, ss == 0);
        } else {
            p = uu ? mul_uu(s1, s2) : mul_su(s1, s2);
            base = (mid & 1) ? 0 : d->acc[ab];  /* $27 MPY, $26 MAC */
            op_mac(d, ab, base, p, neg, 0, 0);
        }
        return;
    }
    }
}

static DSP56K_HOT void exec_alu_imm(Dsp56k *d, int op, uint32_t w)
{
    uint32_t lo = w & 0xFF;
    int ab = (lo >> 3) & 1;
    uint32_t imm = op == OP_ALUIS ? (w >> 8) & 0x3F : ext_word(d);
    uint64_t s = word56(imm);
    switch (lo & 7) {
    case 0: op_add(d, ab, s, 0); break;
    case 2: set_acc1(d, ab, acc1(d, ab) | imm); break;
    case 3: set_acc1(d, ab, acc1(d, ab) ^ imm); break;
    case 4: op_sub(d, ab, d->acc[ab], s, 0); break;
    case 5: op_sub(d, -1, d->acc[ab], s, 0); break;
    default: set_acc1(d, ab, acc1(d, ab) & imm); break;
    }
}

/* Which instructions step() may run without exec_one: one word long, and
 * either a parallel instruction whose move is X:/Y: (not an immediate or
 * absolute address, which take a second word), R, I or U, or none, with or
 * without a Data ALU operation; or MOVE X/Y:(Rn+xxx). They do exactly what
 * exec_parallel and exec_one do for them. None of them reaches a register
 * beyond the five-bit codes (X0..N7). */
static int fast_kind(int op, uint32_t w, int len)
{
    if (len != 1)
        return FAST_NONE;
    if (op == OP_PX && !((w & 0x4000) && ((w >> 11) & 7) == 6))
        return FAST_MOVE_MEM;
    if (op == OP_PR)
        return FAST_MOVE_REG;
    if (op == OP_PI)
        return FAST_MOVE_IMM;
    if (op == OP_PU)
        return FAST_UPDATE;
    if (op == OP_PNONE && (w & 0xFF))
        return FAST_ALU;
    if (op == OP_MOVERS)
        return FAST_MOVERS;
    return FAST_NONE;
}

/* Run the instruction at addr whose opcode word w classify() made op, of
 * len words. Code compiled ahead of time calls it with constants, so that
 * only the case of op is left. */
static DSP56K_INLINE void exec_op(Dsp56k *d, uint32_t addr, uint32_t w, int op, int len)
{
    uint32_t mid, lo, hi, v, a;

    d->cur = addr;
    d->npc = (addr + (uint32_t)len) & M24;
    d->flow = 0;
    hi = (w >> 16) & 0xFF;
    mid = (w >> 8) & 0xFF;
    lo = w & 0xFF;

    switch (op) {
    case OP_PNONE: case OP_PIF: case OP_PIFU: case OP_PI: case OP_PR:
    case OP_PU: case OP_PX: case OP_PL: case OP_PXY: case OP_PXR1:
    case OP_PRY1: case OP_PXR2: case OP_PRY2:
        exec_parallel(d, op, w);
        break;

    case OP_NOP:
    case OP_RESET:
    case OP_DEBUG:
        break;
    case OP_PCACHE:
    case OP_PLOCKR:
    case OP_PLOCK:
        /* Cache control: legal only with the cache enabled; no cache is
         * modelled, so they then do nothing. */
        if (!(d->sr & SR_CE))
            illegal(d, w);
        else if (op == OP_PLOCK)
            (void)ea_addr(d, (int)((mid >> 3) & 7), (int)(mid & 7));
        break;
    case OP_RTI:
        jump(d, tos_h(d));
        d->sr = tos_l(d) & SR_WRITABLE;
        pull(d);
        break;
    case OP_RTS:
        jump(d, tos_h(d));
        pull(d);
        break;
    case OP_ILLEGAL:
        raise_irq(d, DSP56K_VEC_ILLEGAL, 3);
        break;
    case OP_TRAP:
        raise_irq(d, DSP56K_VEC_TRAP, 3);
        break;
    case OP_TRAPCC:
        if (cond(d, (int)(lo & 0xF)))
            raise_irq(d, DSP56K_VEC_TRAP, 3);
        break;
    case OP_WAIT:
    case OP_STOP:
        d->waiting = 1;
        break;
    case OP_ENDDO:
        loop_exit(d);
        break;
    case OP_INCDEC: {
        int ab = lo & 1;
        if (lo & 2)
            op_sub(d, ab, d->acc[ab], 1, 0);
        else
            op_add(d, ab, 1, 0);
        break;
    }
    case OP_DOFOR:
        push(d, d->la, d->lc);
        push(d, d->npc, d->sr);
        v = ext_word(d);
        d->la = (lo == 0x02 ? d->cur + v : v) & M24;
        d->sr |= SR_LF | SR_FV;
        break;
    case OP_BRKCC:
        if (cond(d, (int)(lo & 0xF))) {
            a = d->la + 1;
            loop_exit(d);
            jump(d, a);
        }
        break;
    case OP_ANDIORI: {
        int shift = (lo & 1) ? 0 : 8;        /* EE: MR, CCR, COM, EOM */
        uint32_t *reg = (lo & 2) ? &d->omr : &d->sr;
        if (lo & 2)
            shift = (lo & 1) ? 8 : 0;
        if ((lo & 0xFC) == 0xB8)
            *reg &= ~((uint32_t)(~mid & 0xFF) << shift);
        else
            *reg |= (uint32_t)mid << shift;
        if (reg == &d->sr)
            d->sr &= SR_WRITABLE;
        break;
    }

    case OP_MOVEP_PQ: {                      /* P:ea <-> X/Y:qq */
        uint32_t ea = ea_addr(d, (int)((mid >> 3) & 7), (int)(mid & 7));
        uint32_t pp = 0xFFFF80 | (lo & 0x3F);
        int space = (lo >> 6) & 1;
        if (mid & 0x40)
            mwrite(d, space, pp, mread(d, DSP56K_SPACE_P, ea));
        else
            mwrite(d, DSP56K_SPACE_P, ea, mread(d, space, pp));
        break;
    }
    case OP_MOVEP_QE:                        /* X/Y:qq <-> X/Y:ea */
    case OP_MOVEP_PE: {                      /* X/Y:pp <-> X/Y:ea */
        int mmm = (int)((mid >> 3) & 7), rrr = (int)(mid & 7);
        int pspace, mspace = (lo >> 6) & 1;
        uint32_t pa;
        if (op == OP_MOVEP_QE) {
            pspace = (mid & 0x40) ? 0 : 1;
            pa = 0xFFFF80 | (lo & 0x3F);
        } else {
            pspace = hi & 1;
            pa = 0xFFFFC0 | (lo & 0x3F);
        }
        if (mid & 0x80) {                    /* W = 1: write peripheral */
            v = ea_is_imm(mmm, rrr) ? ext_word(d) : mread(d, mspace, ea_addr(d, mmm, rrr));
            mwrite(d, pspace, pa, v);
        } else {
            a = ea_addr(d, mmm, rrr);
            mwrite(d, mspace, a, mread(d, pspace, pa));
        }
        break;
    }
    case OP_MOVEP_PP: {                      /* X/Y:pp <-> P:ea */
        int mmm = (int)((mid >> 3) & 7), rrr = (int)(mid & 7);
        uint32_t pa = 0xFFFFC0 | (lo & 0x3F);
        if (mid & 0x80) {
            v = ea_is_imm(mmm, rrr) ? ext_word(d) : mread(d, DSP56K_SPACE_P, ea_addr(d, mmm, rrr));
            mwrite(d, hi & 1, pa, v);
        } else {
            a = ea_addr(d, mmm, rrr);
            mwrite(d, DSP56K_SPACE_P, a, mread(d, hi & 1, pa));
        }
        break;
    }
    case OP_MOVEP_PR:                        /* X/Y:pp <-> register */
    case OP_MOVEP_QR: {                      /* X/Y:qq <-> register */
        uint32_t pa;
        int space;
        if (op == OP_MOVEP_PR) {
            pa = 0xFFFFC0 | (lo & 0x3F);
            space = hi & 1;
        } else {
            /* qqqqqq = bit 6, bits 4..0; bit 7 set selects X. */
            pa = 0xFFFF80 | ((lo >> 1) & 0x20) | (lo & 0x1F);
            space = (lo & 0x80) ? 0 : 1;
        }
        /* manual: W is "read/write peripheral"; W = 1 writes it (the
         * register is the source), as for the memory forms. */
        if (mid & 0x80)
            mwrite(d, space, pa, reg_read(d, (int)(mid & 0x3F)));
        else
            reg_write(d, (int)(mid & 0x3F), mread(d, space, pa));
        break;
    }

    case OP_MOVEC_R: {
        int c6 = reg5c_to6((int)(lo & 0x1F)), other = (int)(mid & 0x3F);
        if (mid & 0x80)
            reg_write(d, c6, reg_read(d, other));
        else
            reg_write(d, other, reg_read(d, c6));
        break;
    }
    case OP_MOVEC_I:
        reg_write(d, reg5c_to6((int)(lo & 0x1F)), mid);
        break;
    case OP_MOVEC_M: {
        int c6 = reg5c_to6((int)(lo & 0x1F)), space = (lo >> 6) & 1;
        int mmm = (int)((mid >> 3) & 7), rrr = (int)(mid & 7);
        if ((mid & 0x40) && ea_is_imm(mmm, rrr)) {
            reg_write(d, c6, ext_word(d));
            break;
        }
        a = (mid & 0x40) ? ea_addr(d, mmm, rrr) : (mid & 0x3F);
        if (mid & 0x80)
            reg_write(d, c6, mread(d, space, a));
        else
            mwrite(d, space, a, reg_read(d, c6));
        break;
    }
    case OP_MOVEM: {
        int reg = (int)(lo & 0x3F);
        int mmm = (int)((mid >> 3) & 7), rrr = (int)(mid & 7);
        if ((mid & 0x40) && ea_is_imm(mmm, rrr)) {
            reg_write(d, reg, ext_word(d));
            break;
        }
        a = (mid & 0x40) ? ea_addr(d, mmm, rrr) : (mid & 0x3F);
        if (mid & 0x80)
            reg_write(d, reg, mread(d, DSP56K_SPACE_P, a));
        else
            mwrite(d, DSP56K_SPACE_P, a, reg_read(d, reg));
        break;
    }
    case OP_MOVERS: {                        /* X/Y:(Rn+xxx) */
        int32_t disp = (int32_t)(((w >> 11) & 0x3F) << 1 | ((lo >> 6) & 1));
        int space = (lo >> 5) & 1, reg = (int)(lo & 0xF);
        if (disp & 0x40)
            disp -= 0x80;
        a = (d->r[mid & 7] + (uint32_t)disp) & M24;
        if (lo & 0x10)
            reg_write(d, reg, mread(d, space, a));
        else
            mwrite(d, space, a, reg_read(d, reg));
        break;
    }
    case OP_MOVERL: {                        /* X/Y:(Rn+xxxx) */
        int space = hi & 1, reg = (int)(lo & 0x3F);
        a = (d->r[mid & 7] + ext_word(d)) & M24;
        if (lo & 0x40)
            reg_write(d, reg, mread(d, space, a));
        else
            mwrite(d, space, a, reg_read(d, reg));
        break;
    }

    case OP_BITQ:
    case OP_BIT: {
        Loc l;
        int kind = op == OP_BITQ ? LK_QQ : (int)(mid >> 6);
        /* 0x0A / qq with bits 15..14 = 00: BCLR/BSET; 0x0B / qq 01:
         * BCHG/BTST. Bit 5 selects the second of each pair. */
        int pair = op == OP_BITQ ? (int)((mid >> 6) & 1) : (int)(hi & 1);
        loc_make(d, w, kind, &l);           /* absolute ea reads the ext word */
        bit_manip(d, &l, (int)(lo & 0x1F), pair * 2 + (int)((lo >> 5) & 1));
        break;
    }
    case OP_JBITQ:
    case OP_JBIT: {
        Loc l;
        int kind = op == OP_JBITQ ? LK_QQ : (int)(mid >> 6);
        int sub = op == OP_JBITQ ? (int)((mid >> 6) & 1) : (int)(hi & 1);
        int want = (lo >> 5) & 1;
        loc_make(d, w, kind, &l);
        if (bit_test(d, &l, (int)(lo & 0x1F)) == want) {
            if (sub)
                call(d, ext_word(d));
            else
                jump(d, ext_word(d));
        }
        break;
    }
    case OP_BRBITQ:
    case OP_BRBIT: {
        Loc l;
        int kind, sub, want = (lo >> 5) & 1;
        if (op == OP_BRBITQ) {
            kind = LK_QQ;
            sub = (lo >> 7) & 1;
        } else {
            kind = (mid >> 6) == 2 ? ((lo & 0x80) ? LK_AA : LK_EA)
                                   : ((lo & 0x80) ? LK_REG : LK_PP);
            sub = hi & 1;
        }
        loc_make(d, w, kind, &l);
        if (bit_test(d, &l, (int)(lo & 0x1F)) == want) {
            a = d->cur + ext_word(d);
            if (sub)
                call(d, a);
            else
                jump(d, a);
        }
        break;
    }

    case OP_MULN:
    case OP_MULI:
    case OP_DMAC:
    case OP_MULSU:
        exec_mul(d, op, w);
        break;
    case OP_ALUIS:
    case OP_ALUIL:
        exec_alu_imm(d, op, w);
        break;
    case OP_DIV:
        exec_div(d, w);
        break;
    case OP_NORM:
        exec_norm(d, w);
        break;
    case OP_TCC:
        exec_tcc(d, w);
        break;

    case OP_LUA:
        reg_write(d, (int)(lo & 0x1F), enc4_update(d, (int)((mid >> 3) & 3), (int)(mid & 7)));
        break;
    case OP_LUAREL: {
        int32_t aa = (int32_t)((((mid >> 3) & 7) << 4) | ((lo >> 4) & 0xF));
        int rn = (int)(mid & 7);
        if (aa & 0x40)
            aa -= 0x80;
        v = agu_step(d, rn, (uint32_t)aa & M24, 0);
        reg_write(d, (lo & 8) ? RC_N0 + (int)(lo & 7) : RC_R0 + (int)(lo & 7), v);
        break;
    }
    case OP_LRA:
        if (mid & 0x80)
            v = d->cur + d->r[mid & 7];
        else
            v = d->cur + ext_word(d);
        reg_write(d, (int)(lo & 0x1F), v & M24);
        break;

    case OP_BSHORT: {
        int32_t disp = (int32_t)((((w >> 6) & 0xF) << 5) | (w & 0x1F));
        int t = (int)((mid >> 2) & 3);
        if (disp & 0x100)
            disp -= 0x200;
        a = (d->cur + (uint32_t)disp) & M24;
        if (t == 3)
            jump(d, a);                                     /* BRA */
        else if (t == 2)
            call(d, a);                                     /* BSR */
        else if (cond(d, (int)((mid >> 4) & 0xF))) {
            if (t == 1)
                jump(d, a);                                 /* Bcc */
            else
                call(d, a);                                 /* BScc */
        }
        break;
    }
    case OP_BLONG:
    case OP_BREG: {
        uint32_t disp = op == OP_BLONG ? ext_word(d) : d->r[mid & 7];
        a = (d->cur + disp) & M24;
        if (lo == 0xC0)
            jump(d, a);
        else if (lo == 0x80)
            call(d, a);
        else if (cond(d, (int)(lo & 0xF))) {
            if (lo & 0x40)
                jump(d, a);
            else
                call(d, a);
        }
        break;
    }
    case OP_JABS:
        a = w & 0xFFF;
        if (hi == 0x0C)
            jump(d, a);
        else if (hi == 0x0D)
            call(d, a);
        else if (cond(d, (int)((w >> 12) & 0xF))) {
            if (hi == 0x0E)
                jump(d, a);
            else
                call(d, a);
        }
        break;
    case OP_JEA: {
        int mmm = (int)((mid >> 3) & 7), rrr = (int)(mid & 7);
        a = ea_addr(d, mmm, rrr);            /* updated regardless of cc */
        if (lo == 0x80 || cond(d, (int)(lo & 0xF))) {
            if (hi & 1)
                call(d, a);
            else
                jump(d, a);
        }
        break;
    }
    case OP_VSL: {
        int ab = hi & 1;
        a = ea_addr(d, (int)((mid >> 3) & 7), (int)(mid & 7));
        mwrite(d, DSP56K_SPACE_X, a, acc1(d, ab));
        mwrite(d, DSP56K_SPACE_Y, a, (((uint32_t)d->acc[ab] << 1) | ((lo >> 4) & 1)) & M24);
        break;
    }

    case OP_DO:
        exec_do(d, w);
        break;

    case OP_SHIFTI: {                        /* ASL / ASR #ii,S2,D */
        int s = (lo >> 7) & 1, dd = lo & 1, n = (int)((lo >> 1) & 0x3F);
        if (mid == 0x1D)
            op_asl(d, dd, d->acc[s], n, 1, 0);
        else
            op_asr(d, dd, d->acc[s], n, 1, 0);
        break;
    }
    case OP_BFU1E:
        exec_bfu1e(d, w);
        break;
    case OP_CMPU: {
        int ab = lo & 1, g = (int)((lo >> 1) & 7);
        uint64_t s2 = d->acc[ab] & M48, s1, r;
        s1 = g == 0 ? d->acc[ab ^ 1] & M48 : (uint64_t)d->xr[jjj_word[g - 4]] << 24;
        r = (s2 - s1) & M48;
        flag(d, SR_N, (r >> 47) & 1);
        flag(d, SR_Z, r == 0);
        flag(d, SR_C, s2 < s1);
        d->sr &= ~SR_V;
        break;
    }
    case OP_EXTRACT:
    case OP_INSERT:
    case OP_MERGE:
        exec_bitfield(d, op, w);
        break;

    default:
        illegal(d, w);
        break;
    }
}

static void exec_one(Dsp56k *d, uint32_t addr)
{
    uint32_t w;
    int op, len;

    addr &= M24;
    if (addr < d->size[DSP56K_SPACE_P]) {
        DecodeEntry *e = &d->cache[addr];
        w = d->mem[DSP56K_SPACE_P][addr] & M24;
        if (!e->valid || e->word != w) {
            e->op = (uint8_t)classify(w, &len);
            e->len = (uint8_t)len;
            e->word = w;
            e->fast = (uint8_t)fast_kind(e->op, w, len);
            e->valid = 1;
        }
        op = e->op;
        len = e->len;
    } else {
        w = pread(d, addr);
        op = classify(w, &len);
    }
    exec_op(d, addr, w, op, len);
}

/* ------------------------------------------------------------------ */
/* Run loop                                                            */
/* ------------------------------------------------------------------ */

/* The serviceable interrupt with the highest level (lowest vector first
 * within a level), or -1. */
static int irq_pick(const Dsp56k *d)
{
    int mask = (int)((d->sr >> 8) & 3), best = -1, bl = -1, i;
    if (!d->irq_pending)
        return -1;
    if (d->prof_pc)
        ((Dsp56k *)d)->prof_irq_scans++;
    for (i = 0; i < 128; i++) {
        int lv = d->irq[i];
        if (lv < 0 || (lv < 3 && lv < mask))
            continue;
        if (lv > bl) {
            best = i;
            bl = lv;
        }
    }
    return best;
}

/* Fetch and run the two vector words (section 2.3.2). */
static int take_irq(Dsp56k *d, int idx)
{
    uint32_t va = ((d->vba & 0xFFFF00) + (uint32_t)idx * 2) & M24;
    int n = 1;
    d->irq_level = d->irq[idx];
    d->irq[idx] = -1;
    d->irq_pending--;
    d->in_irq = 1;
    d->irq_ret = d->pc;
    d->extra = 0;
    exec_one(d, va);
    if (!d->flow && d->npc == ((va + 1) & M24)) {
        exec_one(d, va + 1);
        n = 2;
    }
    d->in_irq = 0;
    d->pc = d->flow ? d->npc : d->irq_ret;
    return n + d->extra;
}

/* Run a one-word instruction that fast_kind() accepted, as exec_one and
 * exec_parallel would run it. None of them can change the flow of control,
 * SR, LA or LC: their register codes are five-bit (X0..N7), and they have no
 * extension word. */
static DSP56K_INLINE void fast_exec(Dsp56k *d, int kind, uint32_t w)
{
    /* As in exec_parallel: the move reads its source (and updates the
     * address register), the Data ALU operates, then the destination is
     * written. */
    uint32_t alu = w & 0xFF;
    switch (kind) {
    case FAST_MOVE_MEM: {
        uint32_t mmm = (w >> 11) & 7, rrr = (w >> 8) & 7, addr;
        int reg = (int)(((w >> 17) & 0x18) | ((w >> 16) & 7));
        int space = (w >> 19) & 1;
        if (!(w & 0x4000)) {
            addr = (w >> 8) & 0x3F;
        } else if (mmm <= 4 && (d->m[rrr] & 0xFFFF) == 0xFFFF) {
            /* Linear (Rn)-Nn, (Rn)+Nn, (Rn)-, (Rn)+, (Rn): as
             * ea_addr and agu_add compute them. */
            static const int8_t sign[5] = { -1, 1, -1, 1, 0 };
            uint32_t step_by = mmm <= 1 ? d->n[rrr] & M24 : 1;
            addr = d->r[rrr] & M24;
            if (mmm < 4)
                d->r[rrr] = (sign[mmm] < 0 ? addr - step_by : addr + step_by) & M24;
        } else {
            addr = ea_addr(d, (int)mmm, (int)rrr);
        }
        if (w & 0x8000) {
            uint32_t v = addr < d->size[space] ? d->mem[space][addr] & M24
                                               : mread(d, space, addr);
            if (alu)
                alu_exec(d, alu);
            if (reg >= RC_X0 && reg <= RC_Y1)
                d->xr[reg - RC_X0] = v;
            else
                reg_write(d, reg, v);
        } else {
            uint32_t v = reg_read(d, reg);
            if (alu)
                alu_exec(d, alu);
            mwrite(d, space, addr, v);
        }
        break;
    }
    case FAST_MOVE_REG: {
        uint32_t v = reg_read(d, (int)((w >> 13) & 0x1F));
        if (alu)
            alu_exec(d, alu);
        reg_write(d, (int)((w >> 8) & 0x1F), v);
        break;
    }
    case FAST_MOVE_IMM: {
        int dd = (int)((w >> 16) & 0x1F);
        uint32_t imm = (w >> 8) & 0xFF;
        if ((dd >= RC_X0 && dd <= RC_Y1) || dd == RC_A || dd == RC_B)
            imm <<= 16;
        if (alu)
            alu_exec(d, alu);
        reg_write(d, dd, imm);
        break;
    }
    case FAST_UPDATE: {
        uint32_t rrr = (w >> 8) & 7;
        d->r[rrr] = enc4_update(d, (int)((w >> 11) & 3), (int)rrr);
        if (alu)
            alu_exec(d, alu);
        break;
    }
    case FAST_ALU:
        alu_exec(d, alu);
        break;
    default: {                               /* FAST_MOVERS */
        uint32_t lo = w & 0xFF, a;
        int32_t disp = (int32_t)(((w >> 11) & 0x3F) << 1 | ((lo >> 6) & 1));
        int space = (lo >> 5) & 1, reg = (int)(lo & 0xF);
        if (disp & 0x40)
            disp -= 0x80;
        a = (d->r[(w >> 8) & 7] + (uint32_t)disp) & M24;
        if (lo & 0x10)
            reg_write(d, reg, mread(d, space, a));
        else
            mwrite(d, space, a, reg_read(d, reg));
        break;
    }
    }
}

/* The end of a hardware loop after the instruction whose last word is at
 * LA: the next address. */
static DSP56K_HOT uint32_t loop_end(Dsp56k *d, uint32_t npc)
{
    if (d->sr & SR_FV) {
        d->lc = (d->lc - 1) & M24;
        return tos_h(d);
    }
    if (d->lc == 1) {
        loop_exit(d);
        return npc;
    }
    d->lc = (d->lc - 1) & M24;
    return tos_h(d);
}

static int step(Dsp56k *d)
{
    uint32_t pc = d->pc;
    d->extra = 0;
    if (d->prof_pc && pc < d->size[DSP56K_SPACE_P])
        d->prof_pc[pc]++;
    if (pc < d->size[DSP56K_SPACE_P]) {
        const DecodeEntry *e = &d->cache[pc];
        uint32_t w = d->mem[DSP56K_SPACE_P][pc] & M24;
        if (e->fast && e->valid && e->word == w) {
            d->cur = pc;
            d->npc = (pc + 1) & M24;
            d->flow = 0;
            fast_exec(d, e->fast, w);
            goto done;
        }
    }
    exec_one(d, pc);
done:
    /* End of a hardware loop: the instruction whose last word is at LA. */
    if ((d->sr & SR_LF) && !d->flow && ((d->npc - 1) & M24) == d->la)
        d->npc = loop_end(d, d->npc);
    d->pc = d->npc;
    return 1 + d->extra;
}

/* A run of fast_kind() instructions without step()'s bookkeeping: they
 * leave d->cur/npc/flow/extra alone (nothing reads them before the next
 * exec_one sets them), and since they cannot change SR, LA or LC, the loop
 * end address is read once per loop event. Returns the instructions run;
 * stops at the first other instruction (not run), at max, or when one of
 * them raised an interrupt or a stop through the bus. */
static int run_fast(Dsp56k *d, int max)
{
    const uint32_t psize = d->size[DSP56K_SPACE_P];
    const uint32_t *pmem = d->mem[DSP56K_SPACE_P];
    const DecodeEntry *cache = d->cache;
    uint32_t pc = d->pc;
    uint32_t la = (d->sr & SR_LF) ? d->la : 0xFFFFFFFFu;
    int irq0 = d->irq_pending, n = 0;

    while (n < max && pc < psize) {
        const DecodeEntry *e = &cache[pc];
        uint32_t w = pmem[pc] & M24;
        if (!(e->fast && e->valid && e->word == w))
            break;
        fast_exec(d, e->fast, w);
        n++;
        if (pc == la) {
            pc = loop_end(d, (pc + 1) & M24);
            la = (d->sr & SR_LF) ? d->la : 0xFFFFFFFFu;
        } else {
            pc = (pc + 1) & M24;
        }
        if (d->irq_pending != irq0 || d->stop_req)
            break;
    }
    d->pc = pc;
    return n;
}

/* Everything from here on is the public API. Code compiled ahead of time
 * for a P image includes this file with DSP56K_INTERNALS_ONLY defined, to
 * reach the static functions above (see dsp56k_set_compiled). */
#ifndef DSP56K_INTERNALS_ONLY

int dsp56k_run(Dsp56k *d, int max_instructions)
{
    int n = 0;
    while (n < max_instructions) {
        int i = d->irq_pending ? irq_pick(d) : -1;
        if (i >= 0) {
            d->waiting = 0;
            n += take_irq(d, i);
            if (d->stop_req)
                break;
            continue;
        }
        if (d->waiting)
            break;
        if (!d->prof_pc) {
            int k = d->compiled ? d->compiled(d, max_instructions - n) : 0;
            if (!k)
                k = run_fast(d, max_instructions - n);
            n += k;
            if (d->stop_req || d->waiting)
                break;
            if (k && (d->irq_pending || n >= max_instructions))
                continue;   /* an interrupt to look at, or done */
        }
        n += step(d);
        if (d->waiting || d->stop_req)
            break;
    }
    d->stop_req = 0;
    return n;
}

void dsp56k_stop(Dsp56k *d)
{
    d->stop_req = 1;
}

void dsp56k_get_state(const Dsp56k *d, Dsp56kState *s)
{
    memset(s, 0, sizeof(*s));
    memcpy(s->xr, d->xr, sizeof(s->xr));
    memcpy(s->acc, d->acc, sizeof(s->acc));
    memcpy(s->r, d->r, sizeof(s->r));
    memcpy(s->n, d->n, sizeof(s->n));
    memcpy(s->m, d->m, sizeof(s->m));
    s->pc = d->pc; s->sr = d->sr; s->omr = d->omr; s->sp = d->sp;
    s->la = d->la; s->lc = d->lc; s->vba = d->vba; s->sc = d->sc;
    s->sz = d->sz; s->ep = d->ep;
    memcpy(s->ssh, d->ssh, sizeof(s->ssh));
    memcpy(s->ssl, d->ssl, sizeof(s->ssl));
    memcpy(s->irq, d->irq, sizeof(s->irq));
    s->irq_pending = d->irq_pending;
    s->waiting = d->waiting;
}

void dsp56k_set_state(Dsp56k *d, const Dsp56kState *s)
{
    memcpy(d->xr, s->xr, sizeof(s->xr));
    memcpy(d->acc, s->acc, sizeof(s->acc));
    memcpy(d->r, s->r, sizeof(s->r));
    memcpy(d->n, s->n, sizeof(s->n));
    memcpy(d->m, s->m, sizeof(s->m));
    d->pc = s->pc; d->sr = s->sr; d->omr = s->omr; d->sp = s->sp;
    d->la = s->la; d->lc = s->lc; d->vba = s->vba; d->sc = s->sc;
    d->sz = s->sz; d->ep = s->ep;
    memcpy(d->ssh, s->ssh, sizeof(s->ssh));
    memcpy(d->ssl, s->ssl, sizeof(s->ssl));
    memcpy(d->irq, s->irq, sizeof(s->irq));
    d->irq_pending = s->irq_pending;
    d->waiting = s->waiting;
}

/* ------------------------------------------------------------------ */
/* API                                                                 */
/* ------------------------------------------------------------------ */

Dsp56k *dsp56k_create(const Dsp56kConfig *cfg, const Dsp56kBus *bus)
{
    Dsp56k *d = (Dsp56k *)calloc(1, sizeof(*d));
    uint32_t *ext[3];
    int s;
    if (!d)
        return NULL;
    d->size[0] = cfg->x_size;
    d->size[1] = cfg->y_size;
    d->size[2] = cfg->p_size;
    ext[0] = cfg->x_mem;
    ext[1] = cfg->y_mem;
    ext[2] = cfg->p_mem;
    for (s = 0; s < 3; s++) {
        if (ext[s]) {
            d->mem[s] = ext[s];
        } else {
            d->mem[s] = (uint32_t *)calloc(d->size[s] ? d->size[s] : 1, sizeof(uint32_t));
            d->own[s] = 1;
            if (!d->mem[s]) {
                dsp56k_destroy(d);
                return NULL;
            }
        }
    }
    d->cache = (DecodeEntry *)calloc(d->size[2] ? d->size[2] : 1, sizeof(DecodeEntry));
    if (!d->cache) {
        dsp56k_destroy(d);
        return NULL;
    }
    if (bus)
        d->bus = *bus;
    dsp56k_reset(d);
    return d;
}

void dsp56k_destroy(Dsp56k *d)
{
    int s;
    if (!d)
        return;
    for (s = 0; s < 3; s++)
        if (d->own[s])
            free(d->mem[s]);
    free(d->cache);
    free(d);
}

void dsp56k_reset(Dsp56k *d)
{
    int i;
    memset(d->xr, 0, sizeof(d->xr));
    d->acc[0] = d->acc[1] = 0;
    for (i = 0; i < 8; i++) {
        d->r[i] = 0;
        d->n[i] = 0;
        d->m[i] = M24;
    }
    d->pc = 0;
    d->sr = 0xC00300;
    d->omr = 0;
    d->sp = 0;
    d->la = d->lc = 0;
    d->vba = 0;
    d->sc = 0;
    d->sz = 0;
    d->ep = 0;
    memset(d->ssh, 0, sizeof(d->ssh));
    memset(d->ssl, 0, sizeof(d->ssl));
    memset(d->irq, -1, sizeof(d->irq));
    d->irq_pending = 0;
    d->waiting = 0;
    d->in_irq = 0;
    d->illegal_count = 0;
    d->illegal_pc = d->illegal_op = 0;
    memset(d->cache, 0, (d->size[2] ? d->size[2] : 1) * sizeof(DecodeEntry));
}

uint32_t *dsp56k_mem(Dsp56k *d, int space)
{
    return (space >= 0 && space < 3) ? d->mem[space] : NULL;
}

void dsp56k_invalidate_code(Dsp56k *d, uint32_t p_addr, uint32_t words)
{
    uint32_t i;
    for (i = 0; i < words; i++) {
        uint32_t a = p_addr + i;
        if (a >= d->size[2])
            break;
        d->cache[a].valid = 0;
    }
}

void dsp56k_set_irq(Dsp56k *d, uint32_t vector_addr, int level)
{
    if (level < 0) level = 0;
    if (level > 3) level = 3;
    raise_irq(d, vector_addr, level);
}

void dsp56k_clear_irq(Dsp56k *d, uint32_t vector_addr)
{
    int i = (int)((vector_addr >> 1) & 0x7F);
    if (d->irq[i] >= 0) {
        d->irq[i] = -1;
        d->irq_pending--;
    }
}

int dsp56k_waiting(const Dsp56k *d)
{
    return d->waiting && irq_pick(d) < 0;
}

uint32_t dsp56k_illegal_count(const Dsp56k *d)
{
    return d->illegal_count;
}

void dsp56k_profile(Dsp56k *d, int on)
{
    if (on && !d->prof_pc)
        d->prof_pc = (uint32_t *)calloc(d->size[DSP56K_SPACE_P] ? d->size[DSP56K_SPACE_P] : 1,
                                        sizeof(uint32_t));
    else if (!on && d->prof_pc) {
        free(d->prof_pc);
        d->prof_pc = NULL;
    }
}

void dsp56k_profile_report(Dsp56k *d, void *file, unsigned frames, int top)
{
    FILE *f = (FILE *)file;
    uint64_t total = 0;
    uint32_t a, n = d->size[DSP56K_SPACE_P];
    int k, s, w;

    if (!d->prof_pc || !frames)
        return;
    for (a = 0; a < n; a++)
        total += d->prof_pc[a];
    fprintf(f, "[DSP-PROF] %.0f instructions/frame over %u frames; irq_pick scans %.0f/frame\n",
            (double)total / frames, frames, (double)d->prof_irq_scans / frames);
    {
        /* By instruction form, and for parallel forms by Data ALU opcode. */
        static uint64_t by_op[OP_COUNT], by_alu[256];
        memset(by_op, 0, sizeof by_op);
        memset(by_alu, 0, sizeof by_alu);
        for (a = 0; a < n; a++)
            if (d->prof_pc[a] && d->cache[a].valid) {
                by_op[d->cache[a].op] += d->prof_pc[a];
                if (d->cache[a].op >= OP_PNONE && d->cache[a].op <= OP_PRY2)
                    by_alu[d->cache[a].word & 0xFF] += d->prof_pc[a];
            }
        for (k = 0; k < 12; k++) {
            int best = -1;
            for (s = 0; s < OP_COUNT; s++)
                if (by_op[s] && (best < 0 || by_op[s] > by_op[best]))
                    best = s;
            if (best < 0)
                break;
            fprintf(f, "[DSP-PROF]   form %-28s %5.1f%%\n", op_names[best],
                    100.0 * by_op[best] / (double)(total ? total : 1));
            by_op[best] = 0;
        }
        for (k = 0; k < 12; k++) {
            int best = -1;
            for (s = 0; s < 256; s++)
                if (by_alu[s] && (best < 0 || by_alu[s] > by_alu[best]))
                    best = s;
            if (best < 0)
                break;
            fprintf(f, "[DSP-PROF]   alu %02X %5.1f%%\n", best,
                    100.0 * by_alu[best] / (double)(total ? total : 1));
            by_alu[best] = 0;
        }
    }
    for (k = 0; k < top; k++) {
        uint32_t best = 0, at = 0;
        for (a = 0; a < n; a++)
            if (d->prof_pc[a] > best) {
                best = d->prof_pc[a];
                at = a;
            }
        if (!best)
            break;
        fprintf(f, "[DSP-PROF]   P:%04X %06X %-10s %8.1f/frame %5.1f%%\n", at,
                d->mem[DSP56K_SPACE_P][at] & M24,
                d->cache[at].valid ? op_names[d->cache[at].op] : "?",
                (double)best / frames, 100.0 * best / (double)(total ? total : 1));
        d->prof_pc[at] = 0;
    }
    for (s = 0; s < 3; s++)
        for (w = 0; w < 2; w++)
            for (a = 0; a < 256; a++)
                if (d->prof_bus[s][w][a] >= 4 * frames)
                    fprintf(f, "[DSP-PROF]   bus %s %c:..%02X %8.1f/frame\n",
                            w ? "write" : "read ", "XYP"[s], a,
                            (double)d->prof_bus[s][w][a] / frames);
    memset(d->prof_pc, 0, n * sizeof(uint32_t));
    memset(d->prof_bus, 0, sizeof(d->prof_bus));
    d->prof_irq_scans = 0;
}

void dsp56k_level_counts(const Dsp56k *d, uint32_t *limited, uint32_t *overflowed)
{
    *limited = d->limited;
    *overflowed = d->overflowed;
}

void dsp56k_last_illegal(const Dsp56k *d, uint32_t *pc, uint32_t *opcode)
{
    if (pc) *pc = d->illegal_pc;
    if (opcode) *opcode = d->illegal_op;
}

uint32_t dsp56k_get_reg(const Dsp56k *d, int reg)
{
    switch (reg) {
    case DSP56K_X0: return d->xr[0];
    case DSP56K_X1: return d->xr[1];
    case DSP56K_Y0: return d->xr[2];
    case DSP56K_Y1: return d->xr[3];
    case DSP56K_A0: return (uint32_t)d->acc[0] & M24;
    case DSP56K_A1: return (uint32_t)(d->acc[0] >> 24) & M24;
    case DSP56K_A2: return (uint32_t)(d->acc[0] >> 48) & 0xFF;
    case DSP56K_B0: return (uint32_t)d->acc[1] & M24;
    case DSP56K_B1: return (uint32_t)(d->acc[1] >> 24) & M24;
    case DSP56K_B2: return (uint32_t)(d->acc[1] >> 48) & 0xFF;
    case DSP56K_PC: return d->pc;
    case DSP56K_SR: return d->sr;
    case DSP56K_OMR: return d->omr;
    case DSP56K_SP: return d->sp;
    case DSP56K_SSH: return tos_h(d);
    case DSP56K_SSL: return tos_l(d);
    case DSP56K_LA: return d->la;
    case DSP56K_LC: return d->lc;
    case DSP56K_VBA: return d->vba;
    case DSP56K_SC: return d->sc;
    case DSP56K_SZ: return d->sz;
    case DSP56K_EP: return d->ep;
    default:
        if (reg >= DSP56K_R0 && reg <= DSP56K_R7) return d->r[reg - DSP56K_R0];
        if (reg >= DSP56K_N0 && reg <= DSP56K_N7) return d->n[reg - DSP56K_N0];
        if (reg >= DSP56K_M0 && reg <= DSP56K_M7) return d->m[reg - DSP56K_M0];
        return 0;
    }
}

void dsp56k_set_reg(Dsp56k *d, int reg, uint32_t v)
{
    v &= M24;
    switch (reg) {
    case DSP56K_X0: d->xr[0] = v; break;
    case DSP56K_X1: d->xr[1] = v; break;
    case DSP56K_Y0: d->xr[2] = v; break;
    case DSP56K_Y1: d->xr[3] = v; break;
    case DSP56K_A0: reg_write(d, RC_A0, v); break;
    case DSP56K_A1: reg_write(d, RC_A1, v); break;
    case DSP56K_A2: reg_write(d, RC_A2, v); break;
    case DSP56K_B0: reg_write(d, RC_B0, v); break;
    case DSP56K_B1: reg_write(d, RC_B1, v); break;
    case DSP56K_B2: reg_write(d, RC_B2, v); break;
    case DSP56K_PC: d->pc = v; d->waiting = 0; break;
    case DSP56K_SR: d->sr = v & SR_WRITABLE; break;
    case DSP56K_OMR: d->omr = v; break;
    case DSP56K_SP: d->sp = v; break;
    case DSP56K_SSH: d->ssh[d->sp & 0xF] = v; break;
    case DSP56K_SSL: d->ssl[d->sp & 0xF] = v; break;
    case DSP56K_LA: d->la = v; break;
    case DSP56K_LC: d->lc = v; break;
    case DSP56K_VBA: d->vba = v & 0xFFFF00; break;
    case DSP56K_SC: d->sc = v & 0x1F; break;
    case DSP56K_SZ: d->sz = v; break;
    case DSP56K_EP: d->ep = v; break;
    default:
        if (reg >= DSP56K_R0 && reg <= DSP56K_R7) d->r[reg - DSP56K_R0] = v;
        else if (reg >= DSP56K_N0 && reg <= DSP56K_N7) d->n[reg - DSP56K_N0] = v;
        else if (reg >= DSP56K_M0 && reg <= DSP56K_M7) d->m[reg - DSP56K_M0] = v;
        break;
    }
}

void dsp56k_set_compiled(Dsp56k *d, Dsp56kCompiled fn)
{
    d->compiled = fn;
}

#endif /* DSP56K_INTERNALS_ONLY */
