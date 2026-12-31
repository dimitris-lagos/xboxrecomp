/*
 * recomp_log_gate.h - included ahead of every source of a target that links
 * `platform` (src/platform/CMakeLists.txt: /FI or -include). It replaces the
 * stdio calls that write the run log with recomp_log.c's, which leave every
 * other stream alone and write a stderr line only while its switch is on
 * (recomp_log.h). Function-like macros, so a name that is not called (a
 * using-declaration, a pointer to the function) still means the real one.
 */
#ifndef RECOMP_LOG_GATE_H
#define RECOMP_LOG_GATE_H

#include <stdio.h>
#ifdef __cplusplus
#include <cstdio>
#endif
#include "recomp_log.h"

#ifndef RECOMP_LOG_TU_CAT
#define RECOMP_LOG_TU_CAT (-1)
#endif

#define fprintf(...)         recomp_log_fprintf(RECOMP_LOG_TU_CAT, __VA_ARGS__)
#define vfprintf(f, fmt, ap) recomp_log_vfprintf(RECOMP_LOG_TU_CAT, f, fmt, ap)
#define fputs(s, f)          recomp_log_fputs(RECOMP_LOG_TU_CAT, s, f)
#define fputc(c, f)          recomp_log_fputc(RECOMP_LOG_TU_CAT, c, f)
#define fwrite(p, s, n, f)   recomp_log_fwrite(RECOMP_LOG_TU_CAT, p, s, n, f)
#define printf(...)          recomp_log_printf(RECOMP_LOG_TU_CAT, __VA_ARGS__)
#define puts(s)              recomp_log_puts(RECOMP_LOG_TU_CAT, s)

#endif /* RECOMP_LOG_GATE_H */
