/* x87 arithmetic that costs less than the general C of recomp_types.h, with
 * the same results. recomp_types.h includes this once per section, each at the
 * place of what it replaces, and defines the section's name before.
 *
 * A function given here is also a macro of its own name; recomp_types.h leaves
 * its version of that function out when the macro exists. */

#ifdef RECOMP_OPT_LIBM
#undef RECOMP_OPT_LIBM
#if defined(_MSC_VER) && defined(_M_IX86) && _M_IX86_FP < 2
/* the instructions themselves */
static __forceinline double recomp_atan2(double y, double x) {
    double r;
    __asm { __asm fld y __asm fld x __asm fpatan __asm fstp r }
    return r;
}
static __forceinline double recomp_log2(double x) {
    double r;
    __asm { __asm fld1 __asm fld x __asm fyl2x __asm fstp r }
    return r;
}
#define recomp_atan2 recomp_atan2
#define recomp_log2 recomp_log2
#endif
#endif /* RECOMP_OPT_LIBM */

#ifdef RECOMP_OPT_X87_CONTROL
#undef RECOMP_OPT_X87_CONTROL
#if defined(RECOMP_X87_LOCALS) && defined(_MSC_VER) && defined(_M_IX86) && _M_IX86_FP < 2
/* The host does this arithmetic on its own x87, whose precision control is the
 * same two bits: it follows the guest's when the guest loads a control word
 * (tools/recomp/x87_locals.py adds the call), and no operation has to ask. */
#undef RECOMP_FP_PC
#define RECOMP_FP_PC(x) (x)
static inline void recomp_x87_control(void) {
    uint16_t host;
    uint16_t want = (g_fp_control_word & 0x300u) ? 0x0200u : 0u;
    __asm { fnstcw host }
    if ((host & 0x300u) != want) {
        host = (uint16_t)((host & ~0x300u) | want);
        __asm { fldcw host }
    }
}
#define RECOMP_X87_CONTROL() recomp_x87_control()
#else
#define RECOMP_X87_CONTROL() ((void)0)
#endif
#endif /* RECOMP_OPT_X87_CONTROL */

#ifdef RECOMP_OPT_ROUNDING
#undef RECOMP_OPT_ROUNDING
/* Less and greater are asked first: each is false for a NaN, and nearly every
 * compare ends there. */
#undef RECOMP_FCMP
#define RECOMP_FCMP(a, b)     ((a) < (b) ? -1 : (a) > (b) ? 1 : (a) == (b) ? 0 : 2)

/* 32-bit DIV and IDIV: a 64-bit dividend (edx:eax), a 32-bit divisor. As C
 * that is a 64-bit division: one slow instruction on x64, and a library call
 * (two, with the remainder) on x86. Compilers clear or sign-extend edx first
 * nearly always, and then a 32-bit division says the same; with the upper half
 * known the test folds away.
 * Not _udiv64 / _div64: in an x86 build instrumented for profiles, MSVC gave
 * the remainder for the quotient where the dividend was a constant, and a
 * title's pool allocator counted 8 cells to a page, not 340.
 * -1 goes the long way: INT_MIN / -1 does not fit an int32_t. */
static inline uint32_t recomp_udiv32(uint64_t n, uint32_t d, uint32_t *rem) {
    if ((uint32_t)(n >> 32) == 0) {
        const uint32_t q = (uint32_t)n / d;
        *rem = (uint32_t)n % d;
        return q;
    }
    *rem = (uint32_t)(n % d);
    return (uint32_t)(n / d);
}
static inline int32_t recomp_sdiv32(int64_t n, int32_t d, int32_t *rem) {
    if (n == (int64_t)(int32_t)n && d != -1) {
        const int32_t q = (int32_t)n / d;
        *rem = (int32_t)n % d;
        return q;
    }
    *rem = (int32_t)(n % d);
    return (int32_t)(n / d);
}

/* FRNDINT and FIST: what they do is said at recomp_types.h's versions.
 * Every |value| >= 2^52 is integral already. Below that, the integer
 * conversion truncates exactly and value - whole is exact, so each mode is a
 * compare on the fraction: no library call (floor and fmod were a measurable
 * share of a title's main thread), and no dependence on the host's own
 * rounding mode either. */
static inline double recomp_frndint(double value, uint16_t control) {
    int64_t whole;
    double rounded, fraction;
#if defined(_MSC_VER) && defined(_M_IX86)
    /* Without SSE2 a C cast to an integer is a library call. FISTP rounds to
     * nearest here (the host's mode), which the fraction then corrects. */
    if (fabs(value) < 2147483647.0) {
        int32_t i;
        __asm {
            fld value
            fistp i
        }
        rounded = (double)i;
        switch ((control >> 10) & 3) {
        case 1: if (rounded > value) rounded -= 1.0; break;
        case 2: if (rounded < value) rounded += 1.0; break;
        case 3: if (value < 0.0 ? rounded < value : rounded > value)
                    rounded += value < 0.0 ? 1.0 : -1.0;
                break;
        default: break;
        }
        return rounded == 0.0 ? value * 0.0 : rounded;   /* the operand's sign */
    }
#endif
    if (!(fabs(value) < 4503599627370496.0)) return value;
    whole = (int64_t)value;
    rounded = (double)whole;
    fraction = value - rounded;           /* |fraction| < 1, sign of value */
    switch((control>>10)&3) {
    case 1: if (fraction < 0.0) rounded -= 1.0; break;
    case 2: if (fraction > 0.0) rounded += 1.0; break;
    case 3: break;
    default:                              /* nearest, halves to even */
        if (fabs(fraction) > 0.5 || (fabs(fraction) == 0.5 && (whole & 1)))
            rounded += value < 0.0 ? -1.0 : 1.0;
        break;
    }
    return rounded == 0.0 ? copysign(0.0, value) : rounded;
}
/* x87 integer stores use the guest RC bits, independently of host rounding.
 * Masked invalid conversions store the signed integer-indefinite value. */
static inline int64_t recomp_fist(double value, uint16_t control, unsigned bits) {
    double rounded;
#if defined(_MSC_VER) && defined(_M_IX86)
    /* To nearest by the host's FISTP, then corrected for the other modes. */
    if (bits >= 32 && fabs(value) < 2147483647.0) {
        const unsigned mode = (control >> 10) & 3;
        int32_t i;
        __asm {
            fld value
            fistp i
        }
        if (mode) {
            const double r = (double)i;
            if (r > value) i -= mode == 1 || (mode == 3 && value > 0.0);
            else if (r < value) i += mode == 2 || (mode == 3 && value < 0.0);
        }
        return i;
    }
#endif
    rounded = recomp_frndint(value, control);
    /* 2^(bits-1) as constants: a library call here was 4% of a title's main
     * thread (every float to integer conversion of its C runtime is a fistp). */
    double limit = bits == 64 ? 9223372036854775808.0 : bits == 32 ? 2147483648.0 : 32768.0;
    if(!isfinite(rounded) || rounded < -limit || rounded >= limit)
        return bits==64?INT64_MIN:-(INT64_C(1)<<(bits-1));
    return (int64_t)rounded;
}
#define recomp_frndint recomp_frndint
#define recomp_fist recomp_fist
#endif /* RECOMP_OPT_ROUNDING */

#ifdef RECOMP_OPT_SINCOS
#undef RECOMP_OPT_SINCOS
#if defined(_MSC_VER) && defined(_M_IX86) && _M_IX86_FP < 2 && !defined(RECOMP_PORTABLE_MATH)
/* The host's x87 is the guest's: the same reduction, with nothing to correct,
 * and one instruction where the general way takes two library calls. */
static __forceinline double recomp_x87_sin(double x) {
    double r;
    __asm { __asm fld x __asm fsin __asm fstp r }
    return r;
}
static __forceinline double recomp_x87_cos(double x) {
    double r;
    __asm { __asm fld x __asm fcos __asm fstp r }
    return r;
}
static __forceinline double recomp_x87_sincos(double x, double *c) {
    double s, k;
    __asm { __asm fld x __asm fsincos __asm fstp k __asm fstp s }
    *c = k;
    return s;
}
#define recomp_x87_sin recomp_x87_sin
#define recomp_x87_cos recomp_x87_cos
#define recomp_x87_sincos recomp_x87_sincos
#endif
#endif /* RECOMP_OPT_SINCOS */
