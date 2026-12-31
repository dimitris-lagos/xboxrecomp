/*
 * The NV2A's fixed-function vertex unit written as an NV2A vertex program.
 *
 * The OpenGL and Direct3D 9 back ends translate the title's vertex programs
 * for the card (nv2a_d3d9_vs11.c). A batch the title leaves to the
 * fixed-function unit takes the same road: transform, lighting, generated
 * texture coordinates and texture matrices, as the executor computes them
 * (ffp_vertex() in nv2a_pb_exec.c), become a program and its constants. So
 * all four texture stages carry coordinates and the card clips.
 *
 * Pure C, no graphics API.
 */
#ifndef NV2A_FFP_VSH_H
#define NV2A_FFP_VSH_H

#include "nv2a_gpu_backend.h"

/* When `d` is a fixed-function batch, fill `out` with the same batch drawn
 * through a program (NV2A_GPU_XF_PROGRAM) and return 1; else 0. `fog` is what
 * the program leaves in oFog. The program and constants belong to this file
 * and hold until the next call; out->xf.program_gen names the program: equal
 * numbers, equal programs, none of them a title's. */
int nv2a_ffp_program(const Nv2aGpuDraw *d, float fog, Nv2aGpuDraw *out);

#endif
