/*
 * dsp56k.h -- an instruction-set interpreter for the Motorola/NXP DSP56300
 * core, as used by the MCPX audio processor's Global Processor and Encode
 * Processor.
 *
 * Written from the DSP56300 Family Manual (Rev. 5) only. One call of
 * dsp56k_run executes whole instructions; there is no cycle model and no
 * pipeline model (address-register and SR pipeline hazards are ignored:
 * every instruction sees the results of the one before it).
 *
 * Memory: each space (X, Y, P) has an internal RAM of a configured size at
 * address 0. Accesses inside it use the array directly; every other access
 * (external memory and the X/Y peripheral space $FFFF80-$FFFFFF) goes
 * through the bus callbacks. Values are 24-bit, kept in the low bits of a
 * uint32_t; reads mask the upper 8 bits away, so the host may leave anything
 * there.
 *
 * Not modelled (see dsp56k.c for details): the instruction cache (PFLUSH and
 * friends trap as the manual says when SR.CE is clear, else act as NOP),
 * the stack extension (OMR.SEN), Sixteen-bit Arithmetic mode (SR.SA),
 * Double-Precision Multiply mode (SR.DM), the eight-MSB clearing of
 * Sixteen-bit Compatibility mode (SR.SC; its loop-count rule is modelled),
 * OnCE/DEBUG (DEBUG and DEBUGcc act as NOP) and the external bus timing.
 */
#ifndef DSP56K_H
#define DSP56K_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Dsp56k Dsp56k;

enum {
    DSP56K_SPACE_X = 0,
    DSP56K_SPACE_Y = 1,
    DSP56K_SPACE_P = 2
};

typedef struct {
    void *opaque;
    /* X/Y/P accesses outside the core's RAM arrays, and all X/Y peripherals
     * ($FFFF80-$FFFFFF). Either callback may be NULL: reads then return 0
     * and writes are dropped. */
    uint32_t (*read)(void *opaque, int space /*0=X,1=Y,2=P*/, uint32_t addr);
    void (*write)(void *opaque, int space, uint32_t addr, uint32_t value);
} Dsp56kBus;

typedef struct {
    /* Internal RAM words at address 0 of each space (GP: 0x1000, 0x800,
     * 0x1000). */
    uint32_t x_size, y_size, p_size;
    /* Optional host-owned arrays of x_size/y_size/p_size words. When NULL
     * the core allocates (and zeroes) its own. The host may write them
     * between dsp56k_run calls; after writing P memory call
     * dsp56k_invalidate_code for the words written. */
    uint32_t *x_mem, *y_mem, *p_mem;
} Dsp56kConfig;

/* Register ids for dsp56k_get_reg / dsp56k_set_reg. */
enum Dsp56kReg {
    DSP56K_X0, DSP56K_X1, DSP56K_Y0, DSP56K_Y1,
    DSP56K_A0, DSP56K_A1, DSP56K_A2,
    DSP56K_B0, DSP56K_B1, DSP56K_B2,
    DSP56K_R0, DSP56K_R1, DSP56K_R2, DSP56K_R3,
    DSP56K_R4, DSP56K_R5, DSP56K_R6, DSP56K_R7,
    DSP56K_N0, DSP56K_N1, DSP56K_N2, DSP56K_N3,
    DSP56K_N4, DSP56K_N5, DSP56K_N6, DSP56K_N7,
    DSP56K_M0, DSP56K_M1, DSP56K_M2, DSP56K_M3,
    DSP56K_M4, DSP56K_M5, DSP56K_M6, DSP56K_M7,
    DSP56K_PC, DSP56K_SR, DSP56K_OMR, DSP56K_SP,
    DSP56K_SSH, DSP56K_SSL, DSP56K_LA, DSP56K_LC,
    DSP56K_VBA, DSP56K_SC, DSP56K_SZ, DSP56K_EP,
    DSP56K_REG_COUNT
};

/* Status register bits (SR = EMR:MR:CCR). */
#define DSP56K_SR_C   (1u << 0)
#define DSP56K_SR_V   (1u << 1)
#define DSP56K_SR_Z   (1u << 2)
#define DSP56K_SR_N   (1u << 3)
#define DSP56K_SR_U   (1u << 4)
#define DSP56K_SR_E   (1u << 5)
#define DSP56K_SR_L   (1u << 6)
#define DSP56K_SR_S   (1u << 7)
#define DSP56K_SR_I0  (1u << 8)
#define DSP56K_SR_I1  (1u << 9)
#define DSP56K_SR_S0  (1u << 10)
#define DSP56K_SR_S1  (1u << 11)
#define DSP56K_SR_SC  (1u << 13)
#define DSP56K_SR_DM  (1u << 14)
#define DSP56K_SR_LF  (1u << 15)
#define DSP56K_SR_FV  (1u << 16)
#define DSP56K_SR_SA  (1u << 17)
#define DSP56K_SR_CE  (1u << 19)
#define DSP56K_SR_SM  (1u << 20)
#define DSP56K_SR_RM  (1u << 21)

/* Core interrupt vector offsets (from VBA). */
#define DSP56K_VEC_RESET        0x00
#define DSP56K_VEC_STACK_ERROR  0x02
#define DSP56K_VEC_ILLEGAL      0x04
#define DSP56K_VEC_DEBUG        0x06
#define DSP56K_VEC_TRAP         0x08
#define DSP56K_VEC_NMI          0x0A

Dsp56k *dsp56k_create(const Dsp56kConfig *cfg, const Dsp56kBus *bus);
void dsp56k_destroy(Dsp56k *d);

/* Hardware reset: PC = 0, SR = $C00300, OMR = 0, SP = 0 (stack empty),
 * M0-M7 = $FFFFFF (linear), LA = LC = VBA = SC = 0, no interrupt pending,
 * not waiting. Data ALU, R and N registers are cleared. Memory is kept;
 * the decode cache is flushed. */
void dsp56k_reset(Dsp56k *d);

/* Direct access to the RAM array of a space (24-bit values in uint32_t):
 * the host's array when one was configured. */
uint32_t *dsp56k_mem(Dsp56k *d, int space);

/* Forget decoded instructions for P:[p_addr, p_addr + words). The cache
 * also checks each cached word against memory before use, so a stale entry
 * is never executed; this call only frees the entries early. */
void dsp56k_invalidate_code(Dsp56k *d, uint32_t p_addr, uint32_t words);

/* Execute up to max_instructions instructions (an instruction repeated by
 * REP counts once per repetition, so the result may exceed the limit by
 * the remainder of one REP). Interrupts are arbitrated before each
 * instruction. Returns the number executed; stops early on WAIT or STOP
 * (see dsp56k_waiting). */
int dsp56k_run(Dsp56k *d, int max_instructions);

/* Code compiled ahead of time for a known P image (a tool turns the image
 * into C that includes dsp56k.c with DSP56K_INTERNALS_ONLY defined and runs
 * the same instruction functions with constant opcodes). dsp56k_run calls
 * it between interrupts; it runs from the current PC for at most `max`
 * instructions and returns how many it ran, 0 when it has no code for that
 * PC. It must give exactly what the interpreter gives: it checks each P word
 * against memory before running it and leaves to the interpreter any word
 * that changed, an interrupt that arrives, a stop and a WAIT. NULL (the
 * default) interprets everything. */
typedef int (*Dsp56kCompiled)(Dsp56k *d, int max);
void dsp56k_set_compiled(Dsp56k *d, Dsp56kCompiled fn);

/* Request an interrupt whose two-word vector is at VBA + vector_addr
 * (an even offset, $00-$FE). level is the interrupt priority level 0-3
 * (3 is not maskable; 0-2 are taken when level >= SR I1:I0). The request is
 * latched until it is serviced (edge semantics) or cleared. A vector whose
 * two words contain a subroutine call (JSR, JScc, BSR, JSSET, ...) forms a
 * long interrupt; otherwise the two words run as a fast interrupt. */
void dsp56k_set_irq(Dsp56k *d, uint32_t vector_addr, int level);
void dsp56k_clear_irq(Dsp56k *d, uint32_t vector_addr);

/* Nonzero after WAIT or STOP while no interrupt that could end it is
 * pending. */
int dsp56k_waiting(const Dsp56k *d);

/* Register access for tests and debugging. SSH/SSL read and write the top
 * of the system stack without moving SP. A1/B1/A0/B0/A2/B2 access one
 * part; there is no whole-accumulator id (use the three parts). Writing PC
 * also ends a WAIT/STOP state (the host restarts the core there). */
uint32_t dsp56k_get_reg(const Dsp56k *d, int reg);
void dsp56k_set_reg(Dsp56k *d, int reg, uint32_t v);

/* Illegal-instruction accounting: the number of undefined opcodes executed,
 * plus cache instructions (PFLUSH, PLOCK, ...) executed with SR.CE clear,
 * which the manual also traps; each raises the illegal-instruction
 * interrupt. The ILLEGAL instruction itself raises it too but is not
 * counted. Also the address and opcode of the most recent one. */
uint32_t dsp56k_illegal_count(const Dsp56k *d);
void dsp56k_last_illegal(const Dsp56k *d, uint32_t *pc, uint32_t *opcode);

/* Signal-level accounting since creation: accumulator reads the limiter
 * clamped to full scale on their way to a bus (moves of A or B), and
 * arithmetic results that overflowed (V set). */
void dsp56k_level_counts(const Dsp56k *d, uint32_t *limited, uint32_t *overflowed);

/* Decode one instruction word without executing it. Returns nonzero when
 * the word is a defined opcode; *words receives its length (1 or 2) and
 * *form a short description of the instruction form (either may be NULL). */
int dsp56k_decode(uint32_t opcode, int *words, const char **form);

/* Ask dsp56k_run to return after the instruction in progress, as a halt
 * register written from the bus callback does on hardware. */
void dsp56k_stop(Dsp56k *d);

/* The whole programmer-visible and pending-interrupt state, for saving a
 * core between frames and running the same frames again elsewhere. */
typedef struct {
    uint32_t xr[4];
    uint64_t acc[2];
    uint32_t r[8], n[8], m[8];
    uint32_t pc, sr, omr, sp, la, lc, vba, sc, sz, ep;
    uint32_t ssh[16], ssl[16];
    int8_t irq[128];
    int32_t irq_pending, waiting;
} Dsp56kState;

void dsp56k_get_state(const Dsp56k *d, Dsp56kState *s);
void dsp56k_set_state(Dsp56k *d, const Dsp56kState *s);

/* Profiling, for finding where a program spends its instructions: with it
 * on, each internal P address counts its executions, and each access that
 * goes to the bus counts per space and low address byte. The report prints
 * the busiest addresses and bus registers per `frames` and starts over. */
void dsp56k_profile(Dsp56k *d, int on);
void dsp56k_profile_report(Dsp56k *d, void *file, unsigned frames, int top);

#ifdef __cplusplus
}
#endif

#endif /* DSP56K_H */
