/* DSP56300 interpreter: instruction classes against the Family Manual.
 *
 * Every program is hand-assembled from the opcode tables of the DSP56300
 * Family Manual (Chapter 12/13); every expected value is worked out by hand
 * from the instruction definitions (fractional multiply, convergent and
 * two's-complement rounding, the shifter/limiter, the AGU modifiers, the
 * system stack). Programs start at P:0 and end with WAIT, which makes
 * dsp56k_run return. */
#include "dsp56k.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(name, cond) \
    do { checks++; if (!(cond)) { printf("FAIL: %s\n", name); failures++; } } while (0)
#define CHECKV(name, got, want) \
    do { unsigned long long g_ = (unsigned long long)(got), w_ = (unsigned long long)(want); \
         checks++; \
         if (g_ != w_) { printf("FAIL: %s: got %llX want %llX\n", name, g_, w_); failures++; } \
    } while (0)

/* ------------------------------------------------------------------ */
/* A bus with a peripheral page and an external memory pattern         */
/* ------------------------------------------------------------------ */

static uint32_t periph[2][128];     /* X/Y:$FFFF80-$FFFFFF */
static int bus_writes;
static uint32_t last_write_addr, last_write_val;

static uint32_t bus_read(void *opaque, int space, uint32_t addr)
{
    (void)opaque;
    if (space < 2 && addr >= 0xFFFF80)
        return periph[space][addr - 0xFFFF80];
    return (addr ^ 0x5A5A5A) & 0xFFFFFF;        /* external: a pattern */
}

static void bus_write(void *opaque, int space, uint32_t addr, uint32_t v)
{
    (void)opaque;
    bus_writes++;
    last_write_addr = addr;
    last_write_val = v;
    if (space < 2 && addr >= 0xFFFF80)
        periph[space][addr - 0xFFFF80] = v;
}

static Dsp56k *mk(void)
{
    Dsp56kConfig c;
    Dsp56kBus b;
    memset(&c, 0, sizeof(c));
    c.x_size = 0x1000;
    c.y_size = 0x800;
    c.p_size = 0x1000;
    b.opaque = NULL;
    b.read = bus_read;
    b.write = bus_write;
    memset(periph, 0, sizeof(periph));
    bus_writes = 0;
    return dsp56k_create(&c, &b);
}

/* ------------------------------------------------------------------ */
/* A tiny assembler buffer                                             */
/* ------------------------------------------------------------------ */

static uint32_t prog[512];
static int pn;

static void B(void) { pn = 0; }
static int E(uint32_t w) { prog[pn] = w & 0xFFFFFF; return pn++; }
static int here(void) { return pn; }

#define WAIT_W 0x000086u
#define NOP_W  0x000000u

/* Load the buffer at P:0 (plus a final WAIT) and run to the WAIT. */
static int run(Dsp56k *d)
{
    uint32_t *p = dsp56k_mem(d, DSP56K_SPACE_P);
    int i;
    E(WAIT_W);
    for (i = 0; i < pn; i++)
        p[i] = prog[i];
    dsp56k_invalidate_code(d, 0, (uint32_t)pn);
    dsp56k_set_reg(d, DSP56K_PC, 0);
    return dsp56k_run(d, 1000000);
}

/* Register codes (Table 12-13) */
enum { X0 = 4, X1, Y0, Y1, A0, B0, A2, B2, A1, B1, A, Bacc,
       R0 = 16, N0 = 24, M0 = 32 };
/* ea MMMRRR */
#define EA_POSTINC(n) (0x18 | (n))
#define EA_POSTDEC(n) (0x10 | (n))
#define EA_IND(n)     (0x20 | (n))
#define EA_PLUSN(n)   (0x08 | (n))
#define EA_MINUSN(n)  (0x00 | (n))
#define EA_IDX(n)     (0x28 | (n))
#define EA_PREDEC(n)  (0x38 | (n))
#define EA_ABS        0x30
#define EA_IMM        0x34

/* Parallel move formats (Chapter 12 / section 13 MOVE pages). */
static uint32_t p_none(uint32_t alu) { return 0x200000 | alu; }
static uint32_t p_x_ea(int space, int reg5, int w, int ea, uint32_t alu)
{
    return 0x400000 | ((uint32_t)(reg5 & 0x18) << 17) | ((uint32_t)space << 19)
         | ((uint32_t)(reg5 & 7) << 16) | ((uint32_t)w << 15) | 0x4000
         | ((uint32_t)ea << 8) | alu;
}
static uint32_t p_x_aa(int space, int reg5, int w, int aa, uint32_t alu)
{
    return 0x400000 | ((uint32_t)(reg5 & 0x18) << 17) | ((uint32_t)space << 19)
         | ((uint32_t)(reg5 & 7) << 16) | ((uint32_t)w << 15)
         | ((uint32_t)aa << 8) | alu;
}
static uint32_t p_l(int lll, int w, int ea, uint32_t alu)
{
    return 0x400000 | ((uint32_t)(lll & 4) << 17) | ((uint32_t)(lll & 3) << 16)
         | ((uint32_t)w << 15) | 0x4000 | ((uint32_t)ea << 8) | alu;
}
static uint32_t p_i(int reg5, uint32_t imm8, uint32_t alu)
{
    return 0x200000 | ((uint32_t)reg5 << 16) | ((imm8 & 0xFF) << 8) | alu;
}
static uint32_t p_r(int src, int dst, uint32_t alu)
{
    return 0x200000 | ((uint32_t)src << 13) | ((uint32_t)dst << 8) | alu;
}
static uint32_t p_u(int mm, int rn, uint32_t alu)
{
    return 0x204000 | ((uint32_t)mm << 11) | ((uint32_t)rn << 8) | alu;
}
/* X:Y: ee [X0 X1 A B], ff [Y0 Y1 A B]; modes 0 (Rn) 1 (Rn)+Nn 2 (Rn)- 3 (Rn)+ */
static uint32_t p_xy(int wx, int mx, int rx, int ee, int wy, int my, int ry, int ff,
                     uint32_t alu)
{
    return 0x800000 | ((uint32_t)wy << 22) | ((uint32_t)my << 20) | ((uint32_t)ee << 18)
         | ((uint32_t)ff << 16) | ((uint32_t)wx << 15) | ((uint32_t)(ry & 3) << 13)
         | ((uint32_t)mx << 11) | ((uint32_t)rx << 8) | alu;
}

/* ALU bytes */
enum {
    ADD_X0_A = 0x40, ADD_X0_B = 0x48, ADD_B_A = 0x10, ADD_X_A = 0x20, SUB_X0_A = 0x44,
    CMP_X0_A = 0x45, TFR_X0_A = 0x41, AND_X0_A = 0x46, OR_X0_A = 0x42, EOR_X0_A = 0x43,
    TST_A = 0x03, CLR_A = 0x13, RND_A = 0x11, NOT_A = 0x17, ASR_A = 0x22, LSR_A = 0x23,
    ABS_A = 0x26, ROR_A = 0x27, ASL_A = 0x32, LSL_A = 0x33, NEG_A = 0x36, ROL_A = 0x37,
    ADC_X_A = 0x21, SBC_X_A = 0x25, ADDL_B_A = 0x12, ADDR_B_A = 0x02, SUBL_B_A = 0x16,
    SUBR_B_A = 0x06, CMPM_X0_A = 0x47, MAX_A_B = 0x1D, MAXM_A_B = 0x15,
    MPY_X1X0_A = 0xA0, MPYR_X1X0_A = 0xA1, MAC_X1X0_A = 0xA2, MACR_X1X0_A = 0xA3,
    NMAC_X1X0_A = 0xA6
};

/* Short branch displacement field aaaa0aaaaa. */
static uint32_t disp9(int disp)
{
    uint32_t v = (uint32_t)disp & 0x1FF;
    return ((v >> 5) & 0xF) << 6 | (v & 0x1F);
}

static void set_acc(Dsp56k *d, int b, uint32_t a2, uint32_t a1, uint32_t a0)
{
    dsp56k_set_reg(d, b ? DSP56K_B2 : DSP56K_A2, a2);
    dsp56k_set_reg(d, b ? DSP56K_B1 : DSP56K_A1, a1);
    dsp56k_set_reg(d, b ? DSP56K_B0 : DSP56K_A0, a0);
}

static unsigned long long get_acc(Dsp56k *d, int b)
{
    return ((unsigned long long)dsp56k_get_reg(d, b ? DSP56K_B2 : DSP56K_A2) << 48)
         | ((unsigned long long)dsp56k_get_reg(d, b ? DSP56K_B1 : DSP56K_A1) << 24)
         | dsp56k_get_reg(d, b ? DSP56K_B0 : DSP56K_A0);
}

static uint32_t ccr(Dsp56k *d) { return dsp56k_get_reg(d, DSP56K_SR) & 0xFF; }

#define C_ 0x01
#define V_ 0x02
#define Z_ 0x04
#define N_ 0x08
#define U_ 0x10
#define E_ 0x20
#define L_ 0x40
#define S_ 0x80

/* One ALU byte on A (and X0/X1/B as set), from a clean CCR. */
static void alu1(Dsp56k *d, uint32_t op)
{
    dsp56k_set_reg(d, DSP56K_SR, dsp56k_get_reg(d, DSP56K_SR) & ~0xFFu);
    B();
    E(p_none(op));
    run(d);
}

/* ------------------------------------------------------------------ */

static void test_add_sub(void)
{
    Dsp56k *d = mk();

    set_acc(d, 0, 0, 0x400000, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0x400000);
    alu1(d, ADD_X0_A);
    CHECKV("ADD 0.5+0.5", get_acc(d, 0), 0x00800000000000ull);
    CHECKV("ADD 0.5+0.5 CCR: E set, U clear", ccr(d), E_);

    set_acc(d, 0, 0, 0, 0);
    dsp56k_set_reg(d, DSP56K_X0, 1);
    alu1(d, SUB_X0_A);
    CHECKV("SUB 0-X0", get_acc(d, 0), 0xFFFFFFFF000000ull);
    CHECKV("SUB 0-X0 CCR: U N C", ccr(d), U_ | N_ | C_);

    set_acc(d, 0, 0x7F, 0xFFFFFF, 0xFFFFFF);
    dsp56k_set_reg(d, DSP56K_X0, 1);
    alu1(d, ADD_X0_A);
    CHECKV("ADD overflow result", get_acc(d, 0), 0x80000000FFFFFFull);
    CHECKV("ADD overflow CCR: L E U N V", ccr(d), L_ | E_ | U_ | N_ | V_);

    set_acc(d, 0, 0xFF, 0xFFFFFF, 0);
    dsp56k_set_reg(d, DSP56K_X0, 1);
    alu1(d, ADD_X0_A);
    CHECKV("ADD carry result", get_acc(d, 0), 0);
    CHECKV("ADD carry CCR: U Z C", ccr(d), U_ | Z_ | C_);

    set_acc(d, 0, 0, 0x100000, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0x200000);
    alu1(d, CMP_X0_A);
    CHECKV("CMP leaves A", get_acc(d, 0), 0x00100000000000ull);
    CHECKV("CMP CCR: U N C", ccr(d), U_ | N_ | C_);

    /* ADD X,A (long source) and ADC/SBC carry chain */
    set_acc(d, 0, 0, 0, 0xFFFFFF);
    dsp56k_set_reg(d, DSP56K_X1, 0);
    dsp56k_set_reg(d, DSP56K_X0, 1);
    alu1(d, ADD_X_A);
    CHECKV("ADD X,A carries into A1", get_acc(d, 0), 0x00000001000000ull);
    set_acc(d, 0, 0, 0, 0);
    dsp56k_set_reg(d, DSP56K_SR, 0x300 | C_);
    B(); E(p_none(ADC_X_A)); run(d);
    CHECKV("ADC adds C", get_acc(d, 0), 2);
    dsp56k_set_reg(d, DSP56K_SR, 0x300 | C_);
    B(); E(p_none(SBC_X_A)); run(d);
    CHECKV("SBC subtracts C", get_acc(d, 0), 0);

    /* CMPM: |A| - |X0| with A = -0.25, X0 = 0.5: negative */
    set_acc(d, 0, 0xFF, 0xE00000, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0x400000);
    alu1(d, CMPM_X0_A);
    CHECK("CMPM |A| < |X0| is negative", (ccr(d) & N_) != 0);

    /* ADDL / ADDR / SUBL / SUBR with B = 0.125, A = 0.25 */
    set_acc(d, 0, 0, 0x200000, 0); set_acc(d, 1, 0, 0x100000, 0);
    alu1(d, ADDL_B_A);
    CHECKV("ADDL B + 2A", get_acc(d, 0), 0x00500000000000ull);
    set_acc(d, 0, 0, 0x200000, 0);
    alu1(d, ADDR_B_A);
    CHECKV("ADDR B + A/2", get_acc(d, 0), 0x00200000000000ull);
    set_acc(d, 0, 0, 0x200000, 0);
    alu1(d, SUBL_B_A);
    CHECKV("SUBL 2A - B", get_acc(d, 0), 0x00300000000000ull);
    set_acc(d, 0, 0, 0x200000, 0);
    alu1(d, SUBR_B_A);
    CHECKV("SUBR A/2 - B", get_acc(d, 0), 0);

    /* INC / DEC at the LSB */
    set_acc(d, 0, 0, 0, 0xFFFFFF);
    B(); E(0x000008); run(d);
    CHECKV("INC A", get_acc(d, 0), 0x00000001000000ull);
    B(); E(0x00000A); E(0x00000A); run(d);
    CHECKV("DEC A twice", get_acc(d, 0), 0x00000000FFFFFEull);

    /* ADD #xx (right-aligned word) and #xxxx; CMP #xx */
    set_acc(d, 0, 0, 0, 0);
    B(); E(0x014080 | (5u << 8)); E(0x0140C0); E(0x000010); run(d);
    CHECKV("ADD #5 then ADD #$10 (word operands)", get_acc(d, 0), 0x00000015000000ull);
    B(); E(0x014085 | (0x15u << 8)); run(d);
    CHECK("CMP #$15,A sets Z", (ccr(d) & Z_) != 0);

    dsp56k_destroy(d);
}

static void test_multiply(void)
{
    Dsp56k *d = mk();

    dsp56k_set_reg(d, DSP56K_X1, 0x400000);
    dsp56k_set_reg(d, DSP56K_X0, 0x400000);
    alu1(d, MPY_X1X0_A);
    CHECKV("MPY 0.5*0.5", get_acc(d, 0), 0x00200000000000ull);

    dsp56k_set_reg(d, DSP56K_X1, 0x800000);
    dsp56k_set_reg(d, DSP56K_X0, 0x800000);
    alu1(d, MPY_X1X0_A);
    CHECKV("MPY -1*-1 = +1 (in the extension)", get_acc(d, 0), 0x00800000000000ull);
    CHECK("MPY -1*-1 sets E", (ccr(d) & E_) != 0);

    dsp56k_set_reg(d, DSP56K_X0, 0x400000);
    alu1(d, MPY_X1X0_A);
    CHECKV("MPY -1*0.5", get_acc(d, 0), 0xFFC00000000000ull);

    set_acc(d, 0, 0, 0x100000, 0);
    dsp56k_set_reg(d, DSP56K_X1, 0x400000);
    alu1(d, MAC_X1X0_A);
    CHECKV("MAC 0.125+0.25", get_acc(d, 0), 0x00300000000000ull);
    alu1(d, NMAC_X1X0_A);
    CHECKV("MAC - 0.25", get_acc(d, 0), 0x00100000000000ull);

    /* Rounding, convergent (RM = 0): 2^-24 * 0.5 = exactly half an LSB */
    dsp56k_set_reg(d, DSP56K_X1, 0x000001);
    dsp56k_set_reg(d, DSP56K_X0, 0x400000);
    alu1(d, MPYR_X1X0_A);
    CHECKV("MPYR convergent: half rounds to even (down)", get_acc(d, 0), 0);
    dsp56k_set_reg(d, DSP56K_X1, 0x000003);
    alu1(d, MPYR_X1X0_A);
    CHECKV("MPYR convergent: 1.5 LSB rounds to even (up)", get_acc(d, 0), 0x00000002000000ull);
    dsp56k_set_reg(d, DSP56K_X1, 0x000001);
    dsp56k_set_reg(d, DSP56K_X0, 0x600000);
    alu1(d, MPYR_X1X0_A);
    CHECKV("MPYR: 0.75 LSB rounds up", get_acc(d, 0), 0x00000001000000ull);

    /* Two's-complement rounding (RM = 1, SR bit 21): half rounds up */
    dsp56k_set_reg(d, DSP56K_SR, 0x300 | DSP56K_SR_RM);
    dsp56k_set_reg(d, DSP56K_X0, 0x400000);
    B(); E(p_none(MPYR_X1X0_A)); run(d);
    CHECKV("MPYR two's complement: half rounds up", get_acc(d, 0), 0x00000001000000ull);
    dsp56k_set_reg(d, DSP56K_SR, 0x300);

    /* MACR: 0x000001:000000 + half LSB product, convergent -> stays odd? no:
     * 1 + 0.5 -> 2 (even). */
    set_acc(d, 0, 0, 1, 0);
    dsp56k_set_reg(d, DSP56K_X1, 0x000001);
    dsp56k_set_reg(d, DSP56K_X0, 0x400000);
    alu1(d, MACR_X1X0_A);
    CHECKV("MACR convergent 1.5 -> 2", get_acc(d, 0), 0x00000002000000ull);

    /* RND */
    set_acc(d, 0, 0, 0x123456, 0x800000);
    alu1(d, RND_A);
    CHECKV("RND even half stays", get_acc(d, 0), 0x00123456000000ull);
    set_acc(d, 0, 0, 0x123457, 0x800000);
    alu1(d, RND_A);
    CHECKV("RND odd half up", get_acc(d, 0), 0x00123458000000ull);
    set_acc(d, 0, 0, 0x123456, 0x800001);
    alu1(d, RND_A);
    CHECKV("RND above half up", get_acc(d, 0), 0x00123457000000ull);

    /* RND with scale down (S1:S0 = 01): rounding at bit 24 */
    dsp56k_set_reg(d, DSP56K_SR, 0x300 | DSP56K_SR_S0);
    set_acc(d, 0, 0, 0x000001, 0);
    B(); E(p_none(RND_A)); run(d);
    CHECKV("RND scale down: half to even (0)", get_acc(d, 0), 0);
    set_acc(d, 0, 0, 0x000003, 0);
    B(); E(p_none(RND_A)); run(d);
    CHECKV("RND scale down: 1.5 to 2", get_acc(d, 0), 0x00000004000000ull);
    /* scale up (10): rounding at bit 22 */
    dsp56k_set_reg(d, DSP56K_SR, 0x300 | DSP56K_SR_S1);
    set_acc(d, 0, 0, 0, 0xC00000);
    B(); E(p_none(RND_A)); run(d);
    CHECKV("RND scale up: bit 22 half, bit 23 odd -> up", get_acc(d, 0), 0x00000001000000ull);
    dsp56k_set_reg(d, DSP56K_SR, 0x300);

    /* MPY S,#n: X0 * 2^-2 */
    dsp56k_set_reg(d, DSP56K_X0, 0x400000);
    B(); E(0x0100C0 | (2u << 8) | (1u << 4)); run(d);   /* MPY +X0,#2,A */
    CHECKV("MPY X0,#2", get_acc(d, 0), 0x00100000000000ull);
    /* MPYI #0.5,X0,B */
    B(); E(0x0141C0 | (0u << 4) | (1u << 3)); E(0x400000); run(d);
    CHECKV("MPYI #0.5,X0,B", get_acc(d, 1), 0x00200000000000ull);

    dsp56k_destroy(d);
}

static void test_mixed_multiply(void)
{
    Dsp56k *d = mk();

    /* MPYuu X0,Y0,A (QQQQ 1101) */
    dsp56k_set_reg(d, DSP56K_X0, 0xFFFFFF);
    dsp56k_set_reg(d, DSP56K_Y0, 0x000002);
    B(); E(0x0127C0 | 0xD); run(d);
    CHECKV("MPYuu", get_acc(d, 0), 0x00000003FFFFFCull);
    /* MPYsu X0,Y0,A */
    B(); E(0x012780 | 0xD); run(d);
    CHECKV("MPYsu (-1 lsb * 2)", get_acc(d, 0), 0xFFFFFFFFFFFFFCull);

    /* Double-precision multiply (manual Figure 3-7):
     * X = $400000:000001, Y = $400000:000002, exact product
     * $200000:000001:800000:000004 in A1:A0:B1:B0. */
    dsp56k_set_reg(d, DSP56K_X1, 0x400000);
    dsp56k_set_reg(d, DSP56K_X0, 0x000001);
    dsp56k_set_reg(d, DSP56K_Y1, 0x400000);
    dsp56k_set_reg(d, DSP56K_Y0, 0x000002);
    set_acc(d, 1, 0, 0, 0);
    B();
    E(0x0127CD);            /* MPYuu X0,Y0,A */
    E(p_r(A0, B0, 0));      /* MOVE A0,B0 */
    E(0x012586);            /* DMACsu X1,Y0,A */
    E(0x01268C);            /* MACsu Y1,X0,A */
    E(p_r(A0, B1, 0));      /* MOVE A0,B1 */
    E(0x01248F);            /* DMACss X1,Y1,A */
    run(d);
    CHECKV("DP multiply high", get_acc(d, 0), 0x00200000000001ull);
    CHECKV("DP multiply B1", dsp56k_get_reg(d, DSP56K_B1), 0x800000);
    CHECKV("DP multiply B0", dsp56k_get_reg(d, DSP56K_B0), 0x000004);

    dsp56k_destroy(d);
}

static void test_saturation_and_limiter(void)
{
    Dsp56k *d = mk();
    uint32_t *x = dsp56k_mem(d, DSP56K_SPACE_X), *y = dsp56k_mem(d, DSP56K_SPACE_Y);

    dsp56k_set_reg(d, DSP56K_SR, 0x300 | DSP56K_SR_SM);
    set_acc(d, 0, 0, 0x7FFFFF, 0);
    dsp56k_set_reg(d, DSP56K_X0, 1);
    B(); E(p_none(ADD_X0_A)); run(d);
    CHECKV("SM: positive saturation", get_acc(d, 0), 0x007FFFFFFFFFFFull);
    CHECK("SM: V and L set", (ccr(d) & (V_ | L_)) == (V_ | L_));
    set_acc(d, 0, 0xFF, 0x800000, 0);
    B(); E(p_none(SUB_X0_A)); run(d);
    CHECKV("SM: negative saturation", get_acc(d, 0), 0xFF800000000000ull);
    dsp56k_set_reg(d, DSP56K_SR, 0x300);

    /* Limiter: A = 2.0 read to X memory */
    set_acc(d, 0, 0x01, 0, 0);
    B(); E(p_x_aa(0, A, 0, 0x10, 0)); run(d);
    CHECKV("limit +", x[0x10], 0x7FFFFF);
    CHECK("limit sets L", (ccr(d) & L_) != 0);
    CHECKV("limit leaves A", get_acc(d, 0), 0x01000000000000ull);
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    set_acc(d, 0, 0xFE, 0x123456, 0);
    B(); E(p_x_aa(0, A, 0, 0x10, 0)); run(d);
    CHECKV("limit -", x[0x10], 0x800000);
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    set_acc(d, 0, 0, 0x123456, 0x789ABC);
    B(); E(p_x_aa(0, A, 0, 0x10, 0)); run(d);
    CHECKV("no limit", x[0x10], 0x123456);
    CHECK("no L without limiting", (ccr(d) & L_) == 0);
    /* A1 is never limited */
    set_acc(d, 0, 0x01, 0x123456, 0);
    B(); E(p_x_aa(0, A1, 0, 0x11, 0)); run(d);
    CHECKV("A1 read unlimited", x[0x11], 0x123456);
    /* scale down on the bus */
    dsp56k_set_reg(d, DSP56K_SR, 0x300 | DSP56K_SR_S0);
    set_acc(d, 0, 0, 0x123456, 0x789ABC);
    B(); E(p_x_aa(0, A, 0, 0x10, 0)); run(d);
    CHECKV("scale down move", x[0x10], 0x091A2B);
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    /* S bit: 0.25 <= |A| < 0.75 */
    set_acc(d, 0, 0, 0x200000, 0);
    B(); E(p_x_aa(0, A, 0, 0x10, 0)); run(d);
    CHECK("S bit on data growth", (ccr(d) & S_) != 0);
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    /* L: limited 48-bit */
    set_acc(d, 0, 0x01, 0, 0);
    B(); E(p_l(4, 0, EA_ABS, 0)); E(0x20); run(d);
    CHECKV("L: A limit hi", x[0x20], 0x7FFFFF);
    CHECKV("L: A limit lo", y[0x20], 0xFFFFFF);

    dsp56k_destroy(d);
}

static void test_shifts_logic(void)
{
    Dsp56k *d = mk();

    set_acc(d, 0, 0, 0xC00000, 0);
    alu1(d, ASL_A);
    CHECKV("ASL", get_acc(d, 0), 0x01800000000000ull);
    CHECK("ASL: no C, no V", (ccr(d) & (C_ | V_)) == 0);
    set_acc(d, 0, 0x40, 0, 0);
    alu1(d, ASL_A);
    CHECK("ASL: V when bit 55 changes", (ccr(d) & (V_ | N_)) == (V_ | N_));
    set_acc(d, 0, 0x80, 0, 1);
    alu1(d, ASL_A);
    CHECKV("ASL out of bit 55", get_acc(d, 0), 2);
    CHECK("ASL: C from bit 55", (ccr(d) & C_) != 0);

    set_acc(d, 0, 0xFF, 0x000000, 0x000001);
    alu1(d, ASR_A);
    CHECKV("ASR", get_acc(d, 0), 0xFF800000000000ull);
    CHECK("ASR: C from bit 0", (ccr(d) & C_) != 0);

    set_acc(d, 0, 0x12, 0x800001, 0x345678);
    alu1(d, LSL_A);
    CHECKV("LSL touches only A1", get_acc(d, 0), 0x12000002345678ull);
    CHECK("LSL C", (ccr(d) & C_) != 0);
    set_acc(d, 0, 0x12, 0x800001, 0x345678);
    alu1(d, LSR_A);
    CHECKV("LSR", get_acc(d, 0), 0x12400000345678ull);
    CHECK("LSR C", (ccr(d) & C_) != 0);

    set_acc(d, 0, 0, 0x400000, 0);
    dsp56k_set_reg(d, DSP56K_SR, 0x300 | C_);
    B(); E(p_none(ROL_A)); run(d);
    CHECKV("ROL", dsp56k_get_reg(d, DSP56K_A1), 0x800001);
    CHECK("ROL: N, C clear", (ccr(d) & (N_ | C_)) == N_);
    set_acc(d, 0, 0, 0x000001, 0);
    alu1(d, ROR_A);
    CHECKV("ROR", dsp56k_get_reg(d, DSP56K_A1), 0);
    CHECK("ROR: C and Z", (ccr(d) & (Z_ | C_)) == (Z_ | C_));

    /* multi-bit */
    set_acc(d, 0, 0, 0x012345, 0x6789AB);
    B(); E(0x0C1D00 | (4u << 1) | 1); run(d);          /* ASL #4,A,B */
    CHECKV("ASL #4,A,B", get_acc(d, 1), 0x00123456789AB0ull);
    set_acc(d, 0, 0xFF, 0x812345, 0x6789AB);
    B(); E(0x0C1C00 | (8u << 1) | 1); run(d);          /* ASR #8,A,B */
    CHECKV("ASR #8,A,B", get_acc(d, 1), 0xFFFF8123456789ull);
    CHECK("ASR #8 C = bit 7", (ccr(d) & C_) != 0);
    set_acc(d, 0, 0, 0x123456, 0);
    B(); E(0x0C1E80 | (8u << 1)); run(d);              /* LSL #8,A */
    CHECKV("LSL #8,A", dsp56k_get_reg(d, DSP56K_A1), 0x345600);
    B(); E(0x0C1EC0 | (4u << 1)); run(d);              /* LSR #4,A */
    CHECKV("LSR #4,A", dsp56k_get_reg(d, DSP56K_A1), 0x034560);
    dsp56k_set_reg(d, DSP56K_X0, 4);
    set_acc(d, 0, 0, 0x012345, 0);
    B(); E(0x0C1E40 | (4u << 1) | 1); run(d);          /* ASL X0,A,B */
    CHECKV("ASL X0,A,B", get_acc(d, 1), 0x00123450000000ull);

    /* logic on A1 */
    set_acc(d, 0, 0x12, 0x345678, 0x9ABCDE);
    dsp56k_set_reg(d, DSP56K_X0, 0x0F0F0F);
    alu1(d, AND_X0_A);
    CHECKV("AND", get_acc(d, 0), 0x120406089ABCDEull);
    alu1(d, OR_X0_A);
    CHECKV("OR", dsp56k_get_reg(d, DSP56K_A1), 0x0F0F0F);
    alu1(d, EOR_X0_A);
    CHECKV("EOR", dsp56k_get_reg(d, DSP56K_A1), 0);
    CHECK("EOR -> Z", (ccr(d) & Z_) != 0);
    set_acc(d, 0, 0, 0x0000FF, 0);
    alu1(d, NOT_A);
    CHECKV("NOT", dsp56k_get_reg(d, DSP56K_A1), 0xFFFF00);
    CHECK("NOT -> N (bit 47)", (ccr(d) & N_) != 0);
    B(); E(0x0140C6); E(0x00FF00); run(d);             /* AND #$00FF00,A */
    CHECKV("AND #xxxx", dsp56k_get_reg(d, DSP56K_A1), 0x00FF00);

    /* NEG / ABS */
    set_acc(d, 0, 0, 0x400000, 0);
    alu1(d, NEG_A);
    CHECKV("NEG", get_acc(d, 0), 0xFFC00000000000ull);
    alu1(d, ABS_A);
    CHECKV("ABS", get_acc(d, 0), 0x00400000000000ull);
    set_acc(d, 0, 0x80, 0, 0);
    alu1(d, ABS_A);
    CHECK("ABS of the most negative value overflows", (ccr(d) & V_) != 0);

    /* TST / CLR */
    set_acc(d, 0, 0, 0, 0);
    alu1(d, TST_A);
    CHECKV("TST 0", ccr(d), U_ | Z_);
    set_acc(d, 0, 0x12, 0x345678, 0x9ABCDE);
    alu1(d, CLR_A);
    CHECKV("CLR", get_acc(d, 0), 0);
    CHECKV("CLR CCR", ccr(d), U_ | Z_);

    /* MAX / MAXM: B = max(A, B) */
    set_acc(d, 0, 0, 0x300000, 0);
    set_acc(d, 1, 0, 0x100000, 0);
    alu1(d, MAX_A_B);
    CHECKV("MAX transfers", get_acc(d, 1), 0x00300000000000ull);
    CHECK("MAX clears C on transfer", (ccr(d) & C_) == 0);
    set_acc(d, 0, 0xFF, 0x800000, 0);
    alu1(d, MAX_A_B);
    CHECKV("MAX keeps larger B", get_acc(d, 1), 0x00300000000000ull);
    CHECK("MAX sets C when kept", (ccr(d) & C_) != 0);
    alu1(d, MAXM_A_B);
    CHECKV("MAXM transfers larger magnitude", get_acc(d, 1), 0xFF800000000000ull);

    dsp56k_destroy(d);
}

static void test_div_norm_bfu(void)
{
    Dsp56k *d = mk();
    int i;

    /* one DIV step: A = 0.25, X0 = 0.5 */
    set_acc(d, 0, 0, 0x200000, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0x400000);
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    B(); E(0x018040); run(d);                         /* DIV X0,A */
    CHECKV("DIV step", get_acc(d, 0), 0);
    CHECK("DIV step quotient bit in C", (ccr(d) & C_) != 0);

    /* 24 steps: 0.25 / 0.5 = 0.5 in A0 */
    set_acc(d, 0, 0, 0x200000, 0);
    B();
    E(0x0000B9 | (0xFEu << 8));                       /* ANDI #$FE,CCR */
    E(0x0600A0 | (24u << 8));                         /* REP #24 */
    E(0x018040);                                      /* DIV X0,A */
    run(d);
    CHECKV("DIV 0.25/0.5 quotient", dsp56k_get_reg(d, DSP56K_A0), 0x400000);
    CHECKV("REP restores LC", dsp56k_get_reg(d, DSP56K_LC), 0);

    /* NORM: unnormalized 0.125 -> two left shifts */
    set_acc(d, 0, 0, 0x100000, 0);
    dsp56k_set_reg(d, DSP56K_R0, 10);
    B(); E(p_none(TST_A)); E(0x01D815); E(0x01D815); E(0x01D815); run(d);
    CHECKV("NORM left", dsp56k_get_reg(d, DSP56K_A1), 0x400000);
    CHECKV("NORM R0 -2", dsp56k_get_reg(d, DSP56K_R0), 8);
    /* NORM with the extension in use -> right shifts */
    set_acc(d, 0, 0x01, 0, 0);
    B(); E(p_none(TST_A)); E(0x01D815); E(0x01D815); E(0x01D815); run(d);
    CHECKV("NORM right", get_acc(d, 0), 0x00400000000000ull);
    CHECKV("NORM R0 +2", dsp56k_get_reg(d, DSP56K_R0), 10);

    /* CLB + NORMF */
    set_acc(d, 0, 0, 0x100000, 0);
    B(); E(0x0C1E01); run(d);                         /* CLB A,B */
    CHECKV("CLB 0.125 -> -2", dsp56k_get_reg(d, DSP56K_B1), 0xFFFFFE);
    set_acc(d, 0, 0x20, 0, 0);
    B(); E(0x0C1E01); run(d);
    CHECKV("CLB $20:0:0 -> 7 (manual example)", dsp56k_get_reg(d, DSP56K_B1), 7);
    set_acc(d, 0, 0, 0x100000, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0xFFFFFE);
    B(); E(0x0C1E20 | (4u << 1)); run(d);             /* NORMF X0,A */
    CHECKV("NORMF -2 shifts left", get_acc(d, 0), 0x00400000000000ull);

    /* EXTRACTU #CO,A,B: width 8 offset 36 */
    set_acc(d, 0, 0, 0x0AB000, 0);
    B(); E(0x0C1880 | 1); E((8u << 12) | 36); run(d);
    CHECKV("EXTRACTU", get_acc(d, 1), 0xAB);
    B(); E(0x0C1800 | 1); E((8u << 12) | 36); run(d);
    CHECKV("EXTRACT sign-extends", get_acc(d, 1), 0xFFFFFFFFFFFFABull);
    /* INSERT #CO,X0,A: 4 bits of X0 at offset 24 */
    set_acc(d, 0, 0, 0, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0x00000C);
    B(); E(0x0C1900 | (4u << 4)); E((4u << 12) | 24); run(d);
    CHECKV("INSERT", get_acc(d, 0), 0x0000000C000000ull);
    /* MERGE X0,A: {X0[11:0], A[35:24]} */
    set_acc(d, 0, 0, 0x123456, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0xFFFABC);
    B(); E(0x0C1B80 | (4u << 1)); run(d);
    CHECKV("MERGE", dsp56k_get_reg(d, DSP56K_A1), 0xABC456);
    /* CMPU X0,A: unsigned */
    set_acc(d, 0, 0, 0x800000, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0x7FFFFF);
    B(); E(0x0C1FF8); run(d);
    CHECK("CMPU: $800000 > $7FFFFF unsigned (no borrow)", (ccr(d) & (C_ | Z_)) == 0);
    for (i = 0; i < 1; i++) {
        dsp56k_set_reg(d, DSP56K_X0, 0x800000);
        B(); E(0x0C1FF8); run(d);
        CHECK("CMPU equal -> Z", (ccr(d) & Z_) != 0);
    }

    dsp56k_destroy(d);
}

static void test_parallel_moves(void)
{
    Dsp56k *d = mk();
    uint32_t *x = dsp56k_mem(d, DSP56K_SPACE_X), *y = dsp56k_mem(d, DSP56K_SPACE_Y);

    x[0x100] = 0x123456;
    dsp56k_set_reg(d, DSP56K_R0, 0x100);
    B(); E(p_x_ea(0, X0, 1, EA_POSTINC(0), 0)); run(d);
    CHECKV("X:(R0)+,X0", dsp56k_get_reg(d, DSP56K_X0), 0x123456);
    CHECKV("R0 post-increment", dsp56k_get_reg(d, DSP56K_R0), 0x101);

    dsp56k_set_reg(d, DSP56K_R1, 0x20);
    B(); E(p_x_ea(1, X0, 0, EA_POSTDEC(1), 0)); run(d);
    CHECKV("X0,Y:(R1)-", y[0x20], 0x123456);
    CHECKV("R1 post-decrement", dsp56k_get_reg(d, DSP56K_R1), 0x1F);

    B(); E(p_x_ea(0, A, 1, EA_IMM, 0)); E(0x876543); run(d);
    CHECKV("#xxxxxx,A sign-extends", get_acc(d, 0), 0xFF876543000000ull);

    B(); E(p_i(X0, 0x80, 0)); E(p_i(R0 + 2, 0x10, 0)); E(p_i(A, 0x40, 0)); run(d);
    CHECKV("#$80,X0 is a fraction", dsp56k_get_reg(d, DSP56K_X0), 0x800000);
    CHECKV("#$10,R2 is an integer", dsp56k_get_reg(d, DSP56K_R2), 0x10);
    CHECKV("#$40,A", get_acc(d, 0), 0x00400000000000ull);

    B(); E(p_r(X0, R0 + 3, 0)); run(d);
    CHECKV("R move X0,R3", dsp56k_get_reg(d, DSP56K_R3), 0x800000);

    dsp56k_set_reg(d, DSP56K_R3, 0x10);
    dsp56k_set_reg(d, DSP56K_N3, 5);
    B(); E(p_u(1, 3, 0)); run(d);
    CHECKV("U (R3)+N3", dsp56k_get_reg(d, DSP56K_R3), 0x15);

    /* the ALU sees the old X0 while the move loads a new one */
    x[0x30] = 0x100000;
    dsp56k_set_reg(d, DSP56K_X0, 0x200000);
    dsp56k_set_reg(d, DSP56K_R0, 0x30);
    set_acc(d, 0, 0, 0, 0);
    B(); E(p_x_ea(0, X0, 1, EA_IND(0), ADD_X0_A)); run(d);
    CHECKV("ADD uses the old X0", get_acc(d, 0), 0x00200000000000ull);
    CHECKV("move loaded X0", dsp56k_get_reg(d, DSP56K_X0), 0x100000);
    /* and a store of A sees the old A */
    set_acc(d, 0, 0, 0x111111, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0x222222);
    B(); E(p_x_ea(0, A, 0, EA_IND(0), ADD_X0_A)); run(d);
    CHECKV("store sees the old A", x[0x30], 0x111111);
    CHECKV("ALU result", dsp56k_get_reg(d, DSP56K_A1), 0x333333);

    /* L: */
    x[0x40] = 0xAAAAAA; y[0x40] = 0xBBBBBB;
    B(); E(p_l(2, 1, EA_ABS, 0)); E(0x40); run(d);
    CHECKV("L:,X hi", dsp56k_get_reg(d, DSP56K_X1), 0xAAAAAA);
    CHECKV("L:,X lo", dsp56k_get_reg(d, DSP56K_X0), 0xBBBBBB);
    B(); E(p_l(4, 1, EA_ABS, 0)); E(0x40); run(d);
    CHECKV("L:,A sign-extends", get_acc(d, 0), 0xFFAAAAAABBBBBBull);
    B(); E(p_l(6, 1, EA_ABS, 0)); E(0x40); run(d);
    CHECKV("L:,AB A", get_acc(d, 0), 0xFFAAAAAA000000ull);
    CHECKV("L:,AB B", get_acc(d, 1), 0xFFBBBBBB000000ull);

    /* X:Y: X:(R0)+,X0 Y:(R4)+,Y0 */
    x[0x50] = 0x000111; y[0x60] = 0x000222;
    dsp56k_set_reg(d, DSP56K_R0, 0x50);
    dsp56k_set_reg(d, DSP56K_R4, 0x60);
    B(); E(p_xy(1, 3, 0, 0, 1, 3, 0, 0, 0)); run(d);
    CHECKV("X:Y: X0", dsp56k_get_reg(d, DSP56K_X0), 0x000111);
    CHECKV("X:Y: Y0", dsp56k_get_reg(d, DSP56K_Y0), 0x000222);
    CHECKV("X:Y: R0+", dsp56k_get_reg(d, DSP56K_R0), 0x51);
    CHECKV("X:Y: R4+ (other bank)", dsp56k_get_reg(d, DSP56K_R4), 0x61);
    /* X:Y: stores A,X:(R0) B,Y:(R4) */
    set_acc(d, 0, 0, 0x0A0A0A, 0);
    set_acc(d, 1, 0, 0x0B0B0B, 0);
    B(); E(p_xy(0, 0, 0, 2, 0, 0, 0, 3, 0)); run(d);
    CHECKV("X:Y: store A", x[0x51], 0x0A0A0A);
    CHECKV("X:Y: store B", y[0x61], 0x0B0B0B);

    /* X:R class I: X:(R0),X1  A,Y0 */
    x[0x51] = 0x515151;
    set_acc(d, 0, 0, 0x0A0A0A, 0);
    B(); E(0x100000 | (1u << 18) | (0u << 17) | (0u << 16) | (1u << 15) | ((uint32_t)EA_IND(0) << 8)); run(d);
    CHECKV("X:R I X1", dsp56k_get_reg(d, DSP56K_X1), 0x515151);
    CHECKV("X:R I Y0", dsp56k_get_reg(d, DSP56K_Y0), 0x0A0A0A);
    /* R:Y class I: B,X0  Y:(R4),Y1 */
    y[0x61] = 0x616161;
    B(); E(0x100000 | (1u << 19) | (0u << 18) | (1u << 16) | (1u << 15) | 0x4000 | ((uint32_t)EA_IND(4) << 8)); run(d);
    CHECKV("R:Y I X0", dsp56k_get_reg(d, DSP56K_X0), 0x0B0B0B);
    CHECKV("R:Y I Y1", dsp56k_get_reg(d, DSP56K_Y1), 0x616161);
    /* X:R class II: A,X:(R0) X0,A */
    B(); E(0x080000 | ((uint32_t)EA_IND(0) << 8)); run(d);
    CHECKV("class II store", x[0x51], 0x0A0A0A);
    CHECKV("class II X0->A", get_acc(d, 0), 0x000B0B0B000000ull);
    /* R:Y class II: Y0,B B,Y:(R4) */
    dsp56k_set_reg(d, DSP56K_Y0, 0x777777);
    B(); E(0x088000 | 0x10000 | ((uint32_t)EA_IND(4) << 8)); run(d);
    CHECKV("class II R:Y store", y[0x61], 0x0B0B0B);
    CHECKV("class II Y0->B", dsp56k_get_reg(d, DSP56K_B1), 0x777777);

    /* MOVE X:(R0+3),Y1 and Y:(R4+xxxx) */
    x[0x53] = 0x535353;
    dsp56k_set_reg(d, DSP56K_R0, 0x50);
    B(); E(0x020080 | ((3u >> 1) << 11) | (0u << 8) | ((3u & 1) << 6) | (1u << 4) | Y1); run(d);
    CHECKV("X:(R0+3),Y1", dsp56k_get_reg(d, DSP56K_Y1), 0x535353);
    B(); E(0x020080 | ((0x7Fu >> 1) << 11) | ((0x7Fu & 1) << 6) | (1u << 4) | Y0); run(d);
    CHECKV("X:(R0-1),Y0", dsp56k_get_reg(d, DSP56K_Y0), x[0x4F]);
    y[0x170] = 0x170170;
    dsp56k_set_reg(d, DSP56K_R4, 0x60);
    B(); E(0x0B7080 | (4u << 8) | (1u << 6) | X0); E(0x110); run(d);
    CHECKV("Y:(R4+$110),X0", dsp56k_get_reg(d, DSP56K_X0), 0x170170);

    /* IFcc: ADD only when EQ; IFcc never touches the CCR */
    set_acc(d, 0, 0, 0, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0x000100);
    dsp56k_set_reg(d, DSP56K_SR, 0x300 | Z_);
    B(); E(0x202000 | (0xAu << 8) | ADD_X0_A); run(d);
    CHECKV("IFeq taken", dsp56k_get_reg(d, DSP56K_A1), 0x000100);
    CHECKV("IFcc keeps CCR", ccr(d), Z_);
    B(); E(0x202000 | (0x2u << 8) | ADD_X0_A); run(d);
    CHECKV("IFne not taken", dsp56k_get_reg(d, DSP56K_A1), 0x000100);
    B(); E(0x203000 | (0xAu << 8) | ADD_X0_A); run(d);
    CHECK("IFeq.U updates CCR", (ccr(d) & Z_) == 0);

    /* Tcc: TGT X0,A with R0->R1 */
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    dsp56k_set_reg(d, DSP56K_X0, 0x654321);
    dsp56k_set_reg(d, DSP56K_R0, 0x123);
    B(); E(0x030000 | (0x7u << 12) | (0u << 8) | (4u << 4) | 1); run(d);
    CHECKV("TGT X0,A", get_acc(d, 0), 0x00654321000000ull);
    CHECKV("TGT R0,R1", dsp56k_get_reg(d, DSP56K_R1), 0x123);
    B(); E(0x020000 | (0xFu << 12) | (0u << 4) | 0); run(d);   /* TLE B,A not taken */
    CHECKV("TLE not taken", get_acc(d, 0), 0x00654321000000ull);

    /* LUA (R0)+N0,R1 and LUA (R2+5),N3 */
    dsp56k_set_reg(d, DSP56K_R0, 0x100);
    dsp56k_set_reg(d, DSP56K_N0, 0x20);
    B(); E(0x044800 | (0u << 8) | (R0 + 1)); run(d);
    CHECKV("LUA result", dsp56k_get_reg(d, DSP56K_R1), 0x120);
    CHECKV("LUA leaves R0", dsp56k_get_reg(d, DSP56K_R0), 0x100);
    dsp56k_set_reg(d, DSP56K_R2, 0x200);
    B(); E(0x040000 | (0u << 11) | (2u << 8) | (5u << 4) | 0x8 | 3); run(d);
    CHECKV("LUA (R2+5),N3", dsp56k_get_reg(d, DSP56K_N3), 0x205);

    /* MOVEC / MOVEM / ANDI / ORI */
    B(); E(0x0500A0 | (0x12u << 8) | 0x1E); run(d);              /* MOVEC #$12,LA */
    CHECKV("MOVEC #xx,LA", dsp56k_get_reg(d, DSP56K_LA), 0x12);
    B(); E(0x0440A0 | (1u << 15) | ((uint32_t)X0 << 8) | 0x01); run(d);   /* MOVEC X0,M1 */
    CHECKV("MOVEC X0,M1", dsp56k_get_reg(d, DSP56K_M1), dsp56k_get_reg(d, DSP56K_X0));
    B(); E(0x0440A0 | ((uint32_t)Y0 << 8) | 0x1E); run(d);       /* MOVEC LA,Y0 */
    CHECKV("MOVEC LA,Y0", dsp56k_get_reg(d, DSP56K_Y0), 0x12);
    B(); E(0x05F420 | 0x19); E(0xC00305); run(d);                /* MOVEC #$C00305,SR */
    CHECKV("MOVEC #xxxx,SR", ccr(d), 0x05);
    B(); E(0x0000B9 | (0xFEu << 8)); E(0x0000F9 | (0x08u << 8)); run(d);
    CHECKV("ANDI/ORI CCR", ccr(d), 0x0C);
    B(); E(0x0000F8 | (0x04u << 8)); run(d);                     /* ORI #$04,MR */
    CHECK("ORI MR sets S0", (dsp56k_get_reg(d, DSP56K_SR) & DSP56K_SR_S0) != 0);
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    dsp56k_mem(d, DSP56K_SPACE_P)[0x300] = 0x0ABCDE;
    dsp56k_set_reg(d, DSP56K_R5, 0x300);
    B(); E(0x078080 | ((uint32_t)EA_IND(5) << 8) | 0x4000 | Y1); run(d);   /* MOVEM P:(R5),Y1 */
    CHECKV("MOVEM P:(R5),Y1", dsp56k_get_reg(d, DSP56K_Y1), 0x0ABCDE);
    B(); E(0x070000 | (0x3Fu << 8) | Y1); run(d);                /* MOVEM Y1,P:$3F */
    CHECKV("MOVEM Y1,P:aa", dsp56k_mem(d, DSP56K_SPACE_P)[0x3F], 0x0ABCDE);

    dsp56k_destroy(d);
}

static void test_agu(void)
{
    Dsp56k *d = mk();
    uint32_t *x = dsp56k_mem(d, DSP56K_SPACE_X);
    int i;

    /* modulo 10 at base $20 */
    dsp56k_set_reg(d, DSP56K_M0, 9);
    dsp56k_set_reg(d, DSP56K_R0, 0x29);
    B(); E(p_u(3, 0, 0)); run(d);
    CHECKV("modulo (R0)+ wraps to base", dsp56k_get_reg(d, DSP56K_R0), 0x20);
    B(); E(p_u(2, 0, 0)); run(d);
    CHECKV("modulo (R0)- wraps to top", dsp56k_get_reg(d, DSP56K_R0), 0x29);
    dsp56k_set_reg(d, DSP56K_R0, 0x28);
    dsp56k_set_reg(d, DSP56K_N0, 3);
    B(); E(p_u(1, 0, 0)); run(d);
    CHECKV("modulo (R0)+N0", dsp56k_get_reg(d, DSP56K_R0), 0x21);
    dsp56k_set_reg(d, DSP56K_N0, 0x10);
    B(); E(p_u(1, 0, 0)); run(d);
    CHECKV("modulo +2^k jumps a block", dsp56k_get_reg(d, DSP56K_R0), 0x31);

    /* multiple wrap-around modulo 8 */
    dsp56k_set_reg(d, DSP56K_M1, 0x8007);
    dsp56k_set_reg(d, DSP56K_R1, 0x17);
    dsp56k_set_reg(d, DSP56K_N1, 10);
    B(); E(p_u(1, 1, 0)); run(d);
    CHECKV("multi-wrap (R1)+N1", dsp56k_get_reg(d, DSP56K_R1), 0x11);

    /* reverse carry, 8 points: 0 4 2 6 1 5 3 7 */
    dsp56k_set_reg(d, DSP56K_M2, 0);
    dsp56k_set_reg(d, DSP56K_R2, 0);
    dsp56k_set_reg(d, DSP56K_N2, 4);
    dsp56k_set_reg(d, DSP56K_R3, 0x400);
    B();
    for (i = 0; i < 8; i++) {
        E(p_x_ea(0, R0 + 2, 0, EA_POSTINC(3), 0));      /* R2,X:(R3)+ */
        E(p_u(1, 2, 0));                                /* (R2)+N2 */
    }
    run(d);
    {
        static const uint32_t want[8] = {0, 4, 2, 6, 1, 5, 3, 7};
        int ok = 1;
        for (i = 0; i < 8; i++)
            ok &= x[0x400 + i] == want[i];
        CHECK("bit-reversed sequence", ok);
    }

    /* linear 24-bit wrap, pre-decrement, indexed */
    dsp56k_set_reg(d, DSP56K_M4, 0xFFFFFF);
    dsp56k_set_reg(d, DSP56K_R4, 0xFFFFFF);
    B(); E(p_u(3, 4, 0)); run(d);
    CHECKV("linear wrap", dsp56k_get_reg(d, DSP56K_R4), 0);
    x[0x7F] = 0x7F7F7F;
    dsp56k_set_reg(d, DSP56K_R4, 0x80);
    B(); E(p_x_ea(0, X1, 1, EA_PREDEC(4), 0)); run(d);
    CHECKV("-(R4)", dsp56k_get_reg(d, DSP56K_X1), 0x7F7F7F);
    CHECKV("-(R4) updates", dsp56k_get_reg(d, DSP56K_R4), 0x7F);
    x[0x8F] = 0x8F8F8F;
    dsp56k_set_reg(d, DSP56K_N4, 0x10);
    B(); E(p_x_ea(0, X1, 1, EA_IDX(4), 0)); run(d);
    CHECKV("(R4+N4)", dsp56k_get_reg(d, DSP56K_X1), 0x8F8F8F);
    CHECKV("(R4+N4) no update", dsp56k_get_reg(d, DSP56K_R4), 0x7F);

    dsp56k_destroy(d);
}

static void test_loops(void)
{
    Dsp56k *d = mk();
    int top, at;

    /* DO #5: A1 += X0 five times */
    set_acc(d, 0, 0, 0, 0);
    dsp56k_set_reg(d, DSP56K_X0, 1);
    dsp56k_set_reg(d, DSP56K_LC, 0x777);
    dsp56k_set_reg(d, DSP56K_LA, 0x888);
    B();
    E(0x060080 | (5u << 8)); at = E(0);
    top = E(p_none(ADD_X0_A));
    prog[at] = (uint32_t)top;                       /* LA = last instruction */
    run(d);
    CHECKV("DO #5", dsp56k_get_reg(d, DSP56K_A1), 5);
    CHECKV("DO restores LC", dsp56k_get_reg(d, DSP56K_LC), 0x777);
    CHECKV("DO restores LA", dsp56k_get_reg(d, DSP56K_LA), 0x888);
    CHECKV("DO leaves the stack empty", dsp56k_get_reg(d, DSP56K_SP), 0);
    CHECK("DO clears LF", (dsp56k_get_reg(d, DSP56K_SR) & DSP56K_SR_LF) == 0);

    /* nested: DO #3 { DO #4 { ADD } NOP } */
    set_acc(d, 0, 0, 0, 0);
    B();
    E(0x060080 | (3u << 8)); at = E(0);
    E(0x060080 | (4u << 8)); top = E(0);
    prog[top] = (uint32_t)E(p_none(ADD_X0_A));
    prog[at] = (uint32_t)E(NOP_W);
    run(d);
    CHECKV("nested DO 3x4", dsp56k_get_reg(d, DSP56K_A1), 12);
    CHECKV("nested DO stack", dsp56k_get_reg(d, DSP56K_SP), 0);

    /* loop ending in a two-word instruction: DO #3 { ADD #xxxx,A } */
    set_acc(d, 0, 0, 0, 0);
    B();
    E(0x060080 | (3u << 8)); at = E(0);
    E(0x0140C0); prog[at] = (uint32_t)E(0x000002);
    run(d);
    CHECKV("DO with 2-word last instruction", dsp56k_get_reg(d, DSP56K_A1), 6);

    /* DO X0 with X0 = 0: skipped */
    set_acc(d, 0, 0, 0, 0);
    dsp56k_set_reg(d, DSP56K_X0, 0);
    B();
    E(0x06C000 | ((uint32_t)X0 << 8)); at = E(0);
    prog[at] = (uint32_t)E(p_i(A, 0x40, 0));
    run(d);
    CHECKV("DO with LC = 0 skips", get_acc(d, 0), 0);
    CHECKV("skip leaves stack", dsp56k_get_reg(d, DSP56K_SP), 0);

    /* DOR #4 (PC-relative LA) */
    dsp56k_set_reg(d, DSP56K_X0, 2);
    B();
    E(0x060090 | (4u << 8)); E(2);                  /* LA = 0 + 2 */
    E(p_none(ADD_X0_A));
    run(d);
    CHECKV("DOR #4", dsp56k_get_reg(d, DSP56K_A1), 8);

    /* DO FOREVER with BRKcc: count until A1 == 7 */
    set_acc(d, 0, 0, 0, 0);
    dsp56k_set_reg(d, DSP56K_X0, 1);
    B();
    E(0x000203); at = E(0);                         /* DO FOREVER */
    E(p_none(ADD_X0_A));
    E(0x014085 | (7u << 8));                        /* CMP #7,A */
    E(0x000210 | 0xA);                              /* BRKEQ */
    prog[at] = (uint32_t)E(NOP_W);
    E(p_i(R0 + 7, 0x55, 0));                        /* after the loop */
    run(d);
    CHECKV("DO FOREVER + BRKcc", dsp56k_get_reg(d, DSP56K_A1), 7);
    CHECKV("BRKcc continues after LA", dsp56k_get_reg(d, DSP56K_R7), 0x55);
    CHECKV("BRKcc pops", dsp56k_get_reg(d, DSP56K_SP), 0);
    CHECK("BRKcc restores FV", (dsp56k_get_reg(d, DSP56K_SR) & (DSP56K_SR_FV | DSP56K_SR_LF)) == 0);

    /* ENDDO inside a loop */
    set_acc(d, 0, 0, 0, 0);
    B();
    E(0x060080 | (9u << 8)); at = E(0);
    E(p_none(ADD_X0_A));
    E(0x00008C);                                    /* ENDDO */
    prog[at] = (uint32_t)E(NOP_W);
    run(d);
    CHECKV("ENDDO", dsp56k_get_reg(d, DSP56K_A1), 1);
    CHECKV("ENDDO pops", dsp56k_get_reg(d, DSP56K_SP), 0);

    /* REP #10 */
    set_acc(d, 0, 0, 0, 0);
    dsp56k_set_reg(d, DSP56K_LC, 0x33);
    B(); E(0x0600A0 | (10u << 8)); E(p_none(ADD_X0_A)); run(d);
    CHECKV("REP #10", dsp56k_get_reg(d, DSP56K_A1), 10);
    CHECKV("REP restores LC", dsp56k_get_reg(d, DSP56K_LC), 0x33);

    dsp56k_destroy(d);
}

static void test_flow(void)
{
    Dsp56k *d = mk();
    int at, sub;

    /* JSR / RTS */
    B();
    at = E(0x0D0000);                               /* JSR sub */
    E(p_i(R0 + 1, 0x11, 0));
    E(WAIT_W);
    sub = E(p_i(R0 + 2, 0x22, 0));
    E(0x00000C);                                    /* RTS */
    prog[at] |= (uint32_t)sub;
    run(d);
    CHECKV("JSR ran the subroutine", dsp56k_get_reg(d, DSP56K_R2), 0x22);
    CHECKV("RTS returned", dsp56k_get_reg(d, DSP56K_R1), 0x11);
    CHECKV("stack balanced", dsp56k_get_reg(d, DSP56K_SP), 0);

    /* BSR short (+3), BRA short over a trap, Bcc */
    dsp56k_set_reg(d, DSP56K_R1, 0);
    B();
    E(0x050800 | disp9(4));                         /* 0: BSR 4 */
    E(0x050C00 | disp9(2));                         /* 1: BRA 3 */
    E(p_i(R0 + 1, 0x99, 0));                        /* 2: skipped */
    E(WAIT_W);                                      /* 3 */
    E(p_i(R0 + 2, 0x44, 0));                        /* 4: sub */
    E(0x00000C);                                    /* 5: RTS */
    run(d);
    CHECKV("BSR short", dsp56k_get_reg(d, DSP56K_R2), 0x44);
    CHECKV("BRA short skipped", dsp56k_get_reg(d, DSP56K_R1), 0);

    /* Bcc short backward: count down R3 from 3 using CMP */
    set_acc(d, 0, 0, 3, 0);
    dsp56k_set_reg(d, DSP56K_X0, 1);
    dsp56k_set_reg(d, DSP56K_R5, 0);
    B();
    E(p_none(SUB_X0_A));                            /* 0 */
    E(p_i(R0 + 6, 0x01, 0));                        /* 1 */
    E(p_u(3, 5, 0));                                /* 2: (R5)+ */
    E(0x050400 | (0x2u << 12) | disp9(-3));         /* 3: BNE 0 */
    run(d);
    CHECKV("Bcc backward loop count", dsp56k_get_reg(d, DSP56K_R5), 3);

    /* long Bcc (inferred encoding) and BRA/BSR long */
    dsp56k_set_reg(d, DSP56K_SR, 0x300 | Z_);
    dsp56k_set_reg(d, DSP56K_R1, 0);
    B();
    E(0x0D1040 | 0xA); E(4);                        /* 0: BEQ +4 */
    E(p_i(R0 + 1, 0x99, 0));                        /* 2 */
    E(WAIT_W);                                      /* 3 */
    E(0x0D10C0); E((uint32_t)-2);                   /* 4: BRA -2 -> 2 */
    run(d);
    CHECKV("long BEQ then long BRA back", dsp56k_get_reg(d, DSP56K_R1), 0x99);

    /* Jcc / JScc absolute */
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    dsp56k_set_reg(d, DSP56K_R1, 0);
    B();
    E(0x0E0000 | (0xAu << 12) | 5);                 /* 0: JEQ 5 (not taken) */
    E(0x0F0000 | (0x2u << 12) | 4);                 /* 1: JSNE 4 */
    E(WAIT_W);                                      /* 2 */
    E(WAIT_W);                                      /* 3 */
    E(p_i(R0 + 1, 0x31, 0));                        /* 4 */
    E(0x00000C);                                    /* 5: RTS */
    run(d);
    CHECKV("JScc NE", dsp56k_get_reg(d, DSP56K_R1), 0x31);
    CHECKV("JScc returned to 2 (PC after its WAIT)", dsp56k_get_reg(d, DSP56K_PC), 3);

    /* JMP (R0) */
    dsp56k_set_reg(d, DSP56K_R0, 3);
    B();
    E(0x0AC080 | ((uint32_t)EA_IND(0) << 8));       /* JMP (R0) */
    E(p_i(R0 + 1, 0x77, 0));
    E(WAIT_W);
    E(p_i(R0 + 2, 0x66, 0));
    run(d);
    CHECKV("JMP (R0)", dsp56k_get_reg(d, DSP56K_R2), 0x66);
    CHECK("JMP (R0) skipped", dsp56k_get_reg(d, DSP56K_R1) != 0x77);

    dsp56k_destroy(d);
}

static void test_bits(void)
{
    Dsp56k *d = mk();
    uint32_t *x = dsp56k_mem(d, DSP56K_SPACE_X);

    x[0x10] = 0x000001;
    B(); E(0x0A0020 | (0x10u << 8) | 3); run(d);    /* BSET #3,X:$10 */
    CHECKV("BSET", x[0x10], 0x000009);
    CHECK("BSET C = old bit (0)", (ccr(d) & C_) == 0);
    B(); E(0x0A0000 | (0x10u << 8) | 0); run(d);    /* BCLR #0,X:$10 */
    CHECKV("BCLR", x[0x10], 0x000008);
    CHECK("BCLR C = old bit (1)", (ccr(d) & C_) != 0);
    B(); E(0x0B0000 | (0x10u << 8) | 23); run(d);   /* BCHG #23,X:$10 */
    CHECKV("BCHG bit 23", x[0x10], 0x800008);
    B(); E(0x0B0020 | (0x10u << 8) | 23); run(d);   /* BTST #23,X:$10 */
    CHECK("BTST sets C", (ccr(d) & C_) != 0);
    /* bit 20 needs the fifth bit of the bit-number field */
    dsp56k_set_reg(d, DSP56K_X0, 0);
    B(); E(0x0AC060 | ((uint32_t)X0 << 8) | 20); run(d);   /* BSET #20,X0 */
    CHECKV("BSET #20,X0", dsp56k_get_reg(d, DSP56K_X0), 0x100000);
    /* BSET #n,X:(R0)+ */
    dsp56k_set_reg(d, DSP56K_R0, 0x11);
    B(); E(0x0A4020 | ((uint32_t)EA_POSTINC(0) << 8) | 1); run(d);
    CHECKV("BSET ea", x[0x11], 2);
    CHECKV("BSET ea updates R0", dsp56k_get_reg(d, DSP56K_R0), 0x12);
    /* BSET on SR: C first, then the bit */
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    B(); E(0x0AC060 | ((uint32_t)57 << 8) | 2); run(d);    /* BSET #2,SR */
    CHECKV("BSET #2,SR sets Z", ccr(d), Z_);

    /* JCLR / JSET */
    dsp56k_set_reg(d, DSP56K_R1, 0);
    B();
    E(0x0A0080 | (0x10u << 8) | 0); E(4);           /* 0: JCLR #0,X:$10,4 */
    E(p_i(R0 + 1, 0x99, 0));                        /* 2 */
    E(WAIT_W);                                      /* 3 */
    E(0x0A00A0 | (0x10u << 8) | 3); E(7);           /* 4: JSET #3,X:$10,7 */
    E(WAIT_W);                                      /* 6 */
    E(p_i(R0 + 2, 0x42, 0));                        /* 7 */
    run(d);
    CHECKV("JCLR taken, JSET taken", dsp56k_get_reg(d, DSP56K_R2), 0x42);
    CHECK("JCLR skipped the move", dsp56k_get_reg(d, DSP56K_R1) != 0x99);

    /* BRSET #4,X0 (register) and BRCLR on an absolute short */
    dsp56k_set_reg(d, DSP56K_X0, 0x10);
    dsp56k_set_reg(d, DSP56K_R2, 0);
    B();
    E(0x0CC0A0 | ((uint32_t)X0 << 8) | 4); E(3);    /* 0: BRSET #4,X0,+3 */
    E(WAIT_W);                                      /* 2 */
    E(0x0C8080 | (0x10u << 8) | 2); E(3);           /* 3: BRCLR #2,X:$10,+3 */
    E(WAIT_W);                                      /* 5 */
    E(p_i(R0 + 2, 0x24, 0));                        /* 6 */
    run(d);
    CHECKV("BRSET reg + BRCLR aa", dsp56k_get_reg(d, DSP56K_R2), 0x24);

    /* JSSET (a subroutine on a set bit) */
    B();
    E(0x0B00A0 | (0x10u << 8) | 3); E(3);           /* 0: JSSET #3,X:$10,3 */
    E(WAIT_W);                                      /* 2 */
    E(p_i(R0 + 3, 0x33, 0));                        /* 3 */
    E(0x00000C);
    run(d);
    CHECKV("JSSET", dsp56k_get_reg(d, DSP56K_R3), 0x33);
    CHECKV("JSSET returned (PC after its WAIT)", dsp56k_get_reg(d, DSP56K_PC), 3);

    dsp56k_destroy(d);
}

static void test_peripherals(void)
{
    Dsp56k *d = mk();

    /* MOVEP #$123456,X:$FFFFC4 (ea immediate -> pp) */
    B(); E(0x08F480 | 0x04); E(0x123456); run(d);
    CHECKV("MOVEP #,X:pp", periph[0][0x44], 0x123456);
    /* MOVEP A,X:$FFFFD4 (register -> pp) */
    set_acc(d, 0, 0, 0x00ABCD, 0);
    B(); E(0x08C000 | ((uint32_t)A << 8) | 0x14); run(d);
    CHECKV("MOVEP A,X:pp", periph[0][0x54], 0x00ABCD);
    /* MOVEP Y:$FFFFC8,X1 (pp -> register) */
    periph[1][0x48] = 0x654321;
    B(); E(0x094000 | ((uint32_t)X1 << 8) | 0x08); run(d);
    CHECKV("MOVEP Y:pp,X1", dsp56k_get_reg(d, DSP56K_X1), 0x654321);
    /* MOVEP X:$FFFFB2,X0 / X0,X:$FFFF85 (qq, register) */
    periph[0][0x32] = 0x00B2B2;
    B(); E(0x044080 | ((uint32_t)X0 << 8) | (0x32u & 0x1F) | ((0x32u & 0x20) << 1)); run(d);
    CHECKV("MOVEP X:qq,X0", dsp56k_get_reg(d, DSP56K_X0), 0x00B2B2);
    B(); E(0x04C080 | ((uint32_t)X0 << 8) | 0x05); run(d);
    CHECKV("MOVEP X0,X:qq", periph[0][0x05], 0x00B2B2);
    /* MOVEP X:(R0),Y:$FFFF90 (memory -> qq) */
    dsp56k_mem(d, DSP56K_SPACE_X)[0x10] = 0x101010;
    dsp56k_set_reg(d, DSP56K_R0, 0x10);
    B(); E(0x078080 | ((uint32_t)EA_IND(0) << 8) | 0x10); run(d);   /* W = 1 */
    CHECKV("MOVEP X:ea,Y:qq", periph[1][0x10], 0x101010);
    /* plain MOVE through the bus (long absolute) */
    periph[0][0x33] = 0x003333;
    B(); E(p_x_ea(0, X0, 1, EA_ABS, 0)); E(0xFFFFB3); run(d);
    CHECKV("MOVE X:$FFFFB3,X0", dsp56k_get_reg(d, DSP56K_X0), 0x003333);
    /* external memory above the internal RAM */
    B(); E(p_x_ea(1, X0, 1, EA_ABS, 0)); E(0x2000); run(d);
    CHECKV("external Y read", dsp56k_get_reg(d, DSP56K_X0), 0x2000 ^ 0x5A5A5A);
    /* bit test of a peripheral: JSET #0,X:$FFFFC4 */
    B(); E(0x0A8080 | (0x04u << 8) | 0x20 | 2); E(3); E(WAIT_W); E(p_i(R0 + 4, 0x4, 0)); run(d);
    CHECKV("JSET on pp", dsp56k_get_reg(d, DSP56K_R4), 4);

    dsp56k_destroy(d);
}

static void test_interrupts(void)
{
    Dsp56k *d = mk();
    uint32_t *p = dsp56k_mem(d, DSP56K_SPACE_P);
    int n;

    /* main: JMP * at P:$40 */
    p[0x40] = 0x0C0040;
    /* fast vector at $20: two one-word instructions */
    p[0x20] = p_i(R0 + 5, 0x05, 0);
    p[0x21] = p_i(R0 + 6, 0x06, 0);
    dsp56k_invalidate_code(d, 0, 0x1000);
    dsp56k_set_reg(d, DSP56K_PC, 0x40);
    dsp56k_set_irq(d, 0x20, 1);                       /* masked: I = 3 */
    dsp56k_run(d, 10);
    CHECKV("masked interrupt not taken", dsp56k_get_reg(d, DSP56K_R5), 0);
    dsp56k_set_reg(d, DSP56K_SR, 0x100);               /* I = 1 */
    dsp56k_run(d, 10);
    CHECKV("fast interrupt word 1", dsp56k_get_reg(d, DSP56K_R5), 5);
    CHECKV("fast interrupt word 2", dsp56k_get_reg(d, DSP56K_R6), 6);
    CHECKV("fast interrupt returns to the loop", dsp56k_get_reg(d, DSP56K_PC), 0x40);
    CHECKV("fast interrupt stacks nothing", dsp56k_get_reg(d, DSP56K_SP), 0);

    /* long interrupt: JSR $60 at the vector, the routine runs RTI */
    p[0x22] = 0x0D0060;                                /* JSR $60 */
    p[0x23] = 0;
    p[0x60] = 0x0440A0 | ((uint32_t)(R0 + 7) << 8) | 0x19;   /* MOVEC SR,R7 */
    p[0x61] = 0x000004;                                /* RTI */
    dsp56k_set_reg(d, DSP56K_SR, 0x000);
    dsp56k_set_reg(d, DSP56K_SR, DSP56K_SR_S0);        /* scaling, cleared by the ISR */
    dsp56k_set_irq(d, 0x22, 1);
    n = dsp56k_run(d, 3);
    CHECK("long interrupt ran", n >= 3);
    CHECKV("long interrupt SR: I = 2, S0 cleared", dsp56k_get_reg(d, DSP56K_R7), 0x200);
    CHECKV("RTI restored SR", dsp56k_get_reg(d, DSP56K_SR), DSP56K_SR_S0);
    CHECKV("RTI returned to the loop", dsp56k_get_reg(d, DSP56K_PC), 0x40);
    CHECKV("RTI emptied the stack", dsp56k_get_reg(d, DSP56K_SP), 0);

    /* level 3 is never masked */
    dsp56k_set_reg(d, DSP56K_SR, 0x300);
    dsp56k_set_reg(d, DSP56K_R5, 0);
    dsp56k_set_irq(d, 0x20, 3);
    dsp56k_run(d, 4);
    CHECKV("level 3 not maskable", dsp56k_get_reg(d, DSP56K_R5), 5);

    /* clear_irq withdraws a request */
    dsp56k_set_reg(d, DSP56K_R5, 0);
    dsp56k_set_irq(d, 0x20, 0);
    dsp56k_clear_irq(d, 0x20);
    dsp56k_set_reg(d, DSP56K_SR, 0x000);
    dsp56k_run(d, 4);
    CHECKV("cleared request not taken", dsp56k_get_reg(d, DSP56K_R5), 0);

    /* WAIT ends on an interrupt */
    p[0x50] = WAIT_W;
    p[0x51] = p_i(R0 + 1, 0x51, 0);
    p[0x52] = WAIT_W;
    dsp56k_invalidate_code(d, 0x50, 3);
    dsp56k_set_reg(d, DSP56K_PC, 0x50);
    n = dsp56k_run(d, 100);
    CHECK("WAIT stops the run", n == 1 && dsp56k_waiting(d));
    dsp56k_set_irq(d, 0x20, 2);
    CHECK("pending interrupt ends waiting", !dsp56k_waiting(d));
    dsp56k_run(d, 100);
    CHECKV("after WAIT", dsp56k_get_reg(d, DSP56K_R1), 0x51);

    /* undefined opcode -> illegal-instruction vector ($04), counted */
    p[0x04] = 0x0D0070;                                /* JSR $70 */
    p[0x70] = p_i(R0 + 3, 0x0E, 0);
    p[0x71] = WAIT_W;
    p[0x80] = 0x000007;                                /* undefined */
    dsp56k_invalidate_code(d, 0, 0x1000);
    dsp56k_set_reg(d, DSP56K_PC, 0x80);
    dsp56k_run(d, 100);
    CHECKV("illegal counted", dsp56k_illegal_count(d), 1);
    CHECKV("illegal vector ran", dsp56k_get_reg(d, DSP56K_R3), 0x0E);
    CHECKV("illegal return address", dsp56k_get_reg(d, DSP56K_SSH), 0x81);

    /* VBA moves the table */
    dsp56k_reset(d);
    p[0x220] = p_i(R0 + 2, 0x0B, 0);
    p[0x221] = NOP_W;
    p[0x40] = 0x0C0040;
    dsp56k_set_reg(d, DSP56K_VBA, 0x200);
    dsp56k_set_reg(d, DSP56K_SR, 0);
    dsp56k_set_reg(d, DSP56K_PC, 0x40);
    dsp56k_set_irq(d, 0x20, 0);
    dsp56k_run(d, 4);
    CHECKV("VBA-relative vector", dsp56k_get_reg(d, DSP56K_R2), 0x0B);

    dsp56k_destroy(d);
}

/* A long interrupt in the middle of a DO loop: the ISR runs with LF clear,
 * RTI restores it and the loop finishes its count. */
static void test_interrupted_loop(void)
{
    Dsp56k *d = mk();
    uint32_t *p = dsp56k_mem(d, DSP56K_SPACE_P);
    int at;

    p[0x24] = 0x0D0070;                                /* JSR $70 */
    p[0x25] = NOP_W;
    p[0x70] = 0x0440A0 | ((uint32_t)(R0 + 7) << 8) | 0x19;   /* MOVEC SR,R7 */
    p[0x71] = 0x000004;                                /* RTI */
    set_acc(d, 0, 0, 0, 0);
    dsp56k_set_reg(d, DSP56K_X0, 1);
    dsp56k_set_reg(d, DSP56K_SR, 0);
    B();
    E(0x060080 | (100u << 8)); at = E(0);
    prog[at] = (uint32_t)E(p_none(ADD_X0_A));
    E(WAIT_W);
    {
        int i;
        for (i = 0; i < pn; i++)
            p[i] = prog[i];
    }
    dsp56k_invalidate_code(d, 0, 0x1000);
    dsp56k_set_reg(d, DSP56K_PC, 0);
    dsp56k_run(d, 20);
    dsp56k_set_irq(d, 0x24, 0);
    dsp56k_run(d, 1000);
    CHECKV("loop count survives the interrupt", dsp56k_get_reg(d, DSP56K_A1), 100);
    CHECK("ISR ran with LF clear", (dsp56k_get_reg(d, DSP56K_R7) & DSP56K_SR_LF) == 0);
    CHECKV("ISR mask raised to 1", dsp56k_get_reg(d, DSP56K_R7) & 0x300, 0x100);
    CHECKV("stack empty after the loop", dsp56k_get_reg(d, DSP56K_SP), 0);

    /* 16 pushes overflow the 15-entry stack: SP reads $10 (SE) and the
     * stack-error vector ($02) is taken. */
    dsp56k_reset(d);
    p[0x02] = p_i(R0 + 6, 0x5E, 0);
    p[0x03] = WAIT_W;
    B();
    {
        int i;
        for (i = 0; i < 16; i++)
            E(0x0440A0 | (1u << 15) | ((uint32_t)X0 << 8) | 0x1C);   /* MOVEC X0,SSH */
        for (i = 0; i < pn; i++)
            p[0x100 + i] = prog[i];
        p[0x100 + pn] = WAIT_W;
    }
    dsp56k_invalidate_code(d, 0, 0x1000);
    dsp56k_set_reg(d, DSP56K_PC, 0x100);
    dsp56k_run(d, 100);
    CHECKV("stack error vector taken", dsp56k_get_reg(d, DSP56K_R6), 0x5E);
    CHECKV("SP after overflow", dsp56k_get_reg(d, DSP56K_SP), 0x10);

    dsp56k_destroy(d);
}

static void test_stack_and_decode(void)
{
    Dsp56k *d = mk();
    int words;
    const char *form;

    /* SSH as a move destination pushes, as a source pulls */
    B();
    E(p_i(X0, 0x12, 0));
    E(0x0440A0 | (1u << 15) | ((uint32_t)X0 << 8) | 0x1C);      /* MOVEC X0,SSH */
    run(d);
    CHECKV("MOVEC to SSH pushes", dsp56k_get_reg(d, DSP56K_SP), 1);
    B(); E(0x0440A0 | ((uint32_t)Y0 << 8) | 0x1C); run(d);       /* MOVEC SSH,Y0 */
    CHECKV("MOVEC from SSH pulls", dsp56k_get_reg(d, DSP56K_SP), 0);
    CHECKV("SSH value", dsp56k_get_reg(d, DSP56K_Y0), 0x120000);
    /* RTS on an empty stack: stack error, SP reads $3F */
    B(); E(0x00000C); run(d);
    CHECKV("underflow SP", dsp56k_get_reg(d, DSP56K_SP), 0x3F);

    /* decoder spot checks */
    CHECK("decode NOP", dsp56k_decode(0x000000, &words, &form) && words == 1);
    CHECK("decode JSR ea abs (2 words)", dsp56k_decode(0x0BF080, &words, NULL) && words == 2);
    CHECK("decode MOVE #imm (2 words)", dsp56k_decode(0x62F400, &words, NULL) && words == 2);
    CHECK("decode DOR #", dsp56k_decode(0x060690, &words, NULL) && words == 2);
    CHECK("decode REP # (1 word)", dsp56k_decode(0x0600A5, &words, NULL) && words == 1);
    CHECK("decode undefined $000007", !dsp56k_decode(0x000007, &words, NULL));
    CHECK("decode undefined ALU $04", !dsp56k_decode(0x200004, &words, NULL));
    CHECK("decode X: imm store is undefined", !dsp56k_decode(0x447400, &words, NULL));

    dsp56k_destroy(d);
}

static void test_external_memory(void)
{
    static uint32_t xm[0x100], ym[0x100], pm[0x100];
    Dsp56kConfig c;
    Dsp56k *d;
    memset(&c, 0, sizeof(c));
    c.x_size = c.y_size = c.p_size = 0x100;
    c.x_mem = xm; c.y_mem = ym; c.p_mem = pm;
    d = dsp56k_create(&c, NULL);
    CHECK("host arrays used", dsp56k_mem(d, DSP56K_SPACE_P) == pm);
    xm[5] = 0xAB000123;                    /* garbage in the upper 8 bits */
    pm[0] = p_x_aa(0, X0, 1, 5, 0);
    pm[1] = WAIT_W;
    dsp56k_run(d, 10);
    CHECKV("upper bits masked", dsp56k_get_reg(d, DSP56K_X0), 0x000123);
    /* rewrite P between runs: the cache notices */
    pm[0] = p_i(X0, 0x7F, 0);
    dsp56k_set_reg(d, DSP56K_PC, 0);
    dsp56k_run(d, 10);
    CHECKV("rewritten code runs", dsp56k_get_reg(d, DSP56K_X0), 0x7F0000);
    dsp56k_destroy(d);
}

int main(void)
{
    test_add_sub();
    test_multiply();
    test_mixed_multiply();
    test_saturation_and_limiter();
    test_shifts_logic();
    test_div_norm_bfu();
    test_parallel_moves();
    test_agu();
    test_loops();
    test_flow();
    test_bits();
    test_peripherals();
    test_interrupts();
    test_interrupted_loop();
    test_stack_and_decode();
    test_external_memory();
    printf("dsp56k: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
