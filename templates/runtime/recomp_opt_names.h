/* recomp_opt_math.h has a cheaper version of these functions of recomp_types.h.
 * The cheaper one has the name, so recomp_types.h includes this first and its
 * own version gets another. Not the other way round: a compiler's profile is
 * kept by function name, and a build with an earlier profile would take the
 * renamed function for one that never ran. */
#ifndef RECOMP_OPT_NAMES_H
#define RECOMP_OPT_NAMES_H

#if defined(_MSC_VER) && defined(_M_IX86) && _M_IX86_FP < 2 && !defined(RECOMP_PORTABLE_MATH)
#define recomp_atan2 recomp_general_atan2
#define recomp_log2 recomp_general_log2
#define recomp_x87_sin recomp_general_x87_sin
#define recomp_x87_cos recomp_general_x87_cos
#define recomp_x87_sincos recomp_general_x87_sincos
#endif
#define recomp_frndint recomp_general_frndint
#define recomp_fist recomp_general_fist

#endif /* RECOMP_OPT_NAMES_H */
