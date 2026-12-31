/*
 * NV_register_combiners(2) and the part of NV_texture_shader nv2a_gl.c uses,
 * carried out by an ARB fragment program: what a GeForce3/4 draws, seen on a
 * PC without those extensions (RECOMP_NV2A_GL_NVRC=emu, diagnosis and tests).
 * The functions take the calls the extensions define; nvemu_begin writes the
 * program for the state they left and binds it, before a draw.
 */
#ifndef NV2A_GL_NVEMU_H
#define NV2A_GL_NVEMU_H

#include <windows.h>
#include <GL/gl.h>

int  nvemu_load(void);                  /* 1 when fragment programs are there */
void nvemu_cap(GLenum cap, int on);     /* glEnable / glDisable */
void nvemu_shader_op(int unit, GLint op);   /* SHADER_OPERATION_NV of a unit */
GLenum nvemu_error(void);               /* the extension's errors, as glGetError */
void nvemu_begin(void);
void nvemu_end(void);

void APIENTRY nvemu_CombinerParameterfv(GLenum pname, const GLfloat *v);
void APIENTRY nvemu_CombinerParameteri(GLenum pname, GLint v);
void APIENTRY nvemu_CombinerInput(GLenum stage, GLenum portion, GLenum var, GLenum input,
                                  GLenum mapping, GLenum usage);
void APIENTRY nvemu_CombinerOutput(GLenum stage, GLenum portion, GLenum ab, GLenum cd, GLenum sum,
                                   GLenum scale, GLenum bias, GLboolean abdot, GLboolean cddot,
                                   GLboolean mux);
void APIENTRY nvemu_FinalCombinerInput(GLenum var, GLenum input, GLenum mapping, GLenum usage);
void APIENTRY nvemu_CombinerStageParameterfv(GLenum stage, GLenum pname, const GLfloat *v);

#endif
