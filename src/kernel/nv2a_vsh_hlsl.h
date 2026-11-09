/**
 * NV2A vertex program -> HLSL, for GPU back ends (nv2a_gpu_backend.h).
 *
 * The CPU executor runs a title's vertex program in nv2a_vsh_interp.c; a GPU
 * back end runs the same program as a shader. This writes that shader's body
 * as HLSL text, instruction for instruction from the interpreter's decoding
 * (its field table, the R1 rule for paired ILU writes, the a0 rounding, the
 * default outputs), so the two paths cannot disagree about what a program
 * computes. The interpreter is the reference; tests/nv2a_gpu_d3d11 renders
 * the same program both ways and compares.
 *
 * Why not the D3D8 layer's translator (src/d3d/d3d8_vsh.c): it decodes the
 * instruction words with a different field layout from the one the
 * interpreter verified against real programs, and it is bound to that
 * layer's D3D8 shader handles and globals. It is left as it is for the D3D8
 * path.
 *
 * Portable C, no graphics API: the output is text, compiled by the back end.
 */
#ifndef XBOXRECOMP_NV2A_VSH_HLSL_H
#define XBOXRECOMP_NV2A_VSH_HLSL_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t length;            /* instructions from the start slot to FINAL */
    uint32_t writes_constants;  /* some instruction writes c[] (CXT_WRITE):
                                 * not modelled in HLSL, the write is dropped */
    uint32_t hash;              /* FNV-1a of the instructions: a cache key */
} Nv2aVshHlslInfo;

/* Write
 *
 *   void nv2a_program(float4 v[16], out float4 oPos, out float4 oD0,
 *                     out float4 oD1, out float4 oFog, out float4 oT0,
 *                     out float4 oT1, out float4 oT2, out float4 oT3)
 *
 * into buf (NUL-terminated), reading constants from an HLSL array `c[192]`
 * the caller declares (a cbuffer). Colours come out unclamped, as the
 * program wrote them; the caller saturates them like nv2a_vsh_run does.
 * Returns the number of characters written, or 0 when the program has no
 * FINAL instruction within program memory (the interpreter refuses such a
 * program too) or buf is too small. */
size_t nv2a_vsh_hlsl(const uint32_t (*program)[4], uint32_t slots,
                     uint32_t start, char *buf, size_t size,
                     Nv2aVshHlslInfo *info);

/* Only the length and hash of the program at `start` (0 length: no FINAL),
 * for a cache lookup that does not need the text. */
void nv2a_vsh_hlsl_info(const uint32_t (*program)[4], uint32_t slots,
                        uint32_t start, Nv2aVshHlslInfo *info);

#endif
