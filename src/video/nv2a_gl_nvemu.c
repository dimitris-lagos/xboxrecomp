/*
 * NV_register_combiners(2) and NV_texture_shader(2) (plain lookups and
 * pass-through) as an ARB fragment program. See nv2a_gl_nvemu.h. Written from
 * the extensions' specifications; combinations they refuse raise an error
 * here too, so the caller's fallback is exercised as on the card.
 */
#if defined(_WIN32)
#include "nv2a_gl_nvemu.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define REGISTER_COMBINERS      0x8522
#define VARIABLE_A              0x8523  /* .. G 0x8529 */
#define CONSTANT_COLOR0         0x852A
#define CONSTANT_COLOR1         0x852B
#define PRIMARY_COLOR           0x852C
#define SECONDARY_COLOR         0x852D
#define SPARE0                  0x852E
#define SPARE1                  0x852F
#define DISCARD                 0x8530
#define E_TIMES_F               0x8531
#define SPARE0_PLUS_SECONDARY   0x8532
#define PER_STAGE_CONSTANTS     0x8535
#define UNSIGNED_IDENTITY       0x8536  /* .. SIGNED_NEGATE 0x853D */
#define SCALE_BY_TWO            0x853E
#define SCALE_BY_FOUR           0x853F
#define SCALE_BY_ONE_HALF       0x8540
#define BIAS_BY_NEGATIVE_HALF   0x8541
#define NUM_GENERAL_COMBINERS   0x854E
#define COLOR_SUM_CLAMP         0x854F
#define COMBINER0               0x8550
#define TEXTURE_SHADER          0x86DE
#define PASS_THROUGH            0x86E6
#define TEXTURE0                0x84C0
#define TEXTURE_RECT            0x84F5
#define TEXTURE_CUBE            0x8513
#define TEXTURE_3D              0x806F  /* NV_texture_shader2 */
#define FRAGMENT_PROGRAM        0x8804
#define PROGRAM_ASCII           0x8875
#define PROGRAM_ERROR_STRING    0x8874

typedef struct { GLenum reg, map, use; } In;
typedef struct { GLenum ab, cd, sum, scale, bias; GLboolean abdot, cddot, mux; } Out;
typedef struct {
    In    in[8][2][4];                  /* stage, RGB / alpha, A-D */
    Out   out[8][2];
    In    fin[7];                       /* A-G */
    GLint n, sum_clamp, per_stage, shader, op[4], fog;
} State;

static State s_st;
static GLfloat s_k[18][4];              /* stage constants 0 and 1, then the final two */
static int s_on;
static GLenum s_err;
static int s_bound;

#define PROGRAMS 1024
static struct { State st; GLuint prog; } s_prog[PROGRAMS];
static int s_nprog;

static void (APIENTRY *p_gen)(GLsizei, GLuint *);
static void (APIENTRY *p_bind)(GLenum, GLuint);
static void (APIENTRY *p_string)(GLenum, GLenum, GLsizei, const void *);
static void (APIENTRY *p_local)(GLenum, GLuint, const GLfloat *);

int nvemu_load(void)
{
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    *(PROC *)&p_gen = wglGetProcAddress("glGenProgramsARB");
    *(PROC *)&p_bind = wglGetProcAddress("glBindProgramARB");
    *(PROC *)&p_string = wglGetProcAddress("glProgramStringARB");
    *(PROC *)&p_local = wglGetProcAddress("glProgramLocalParameter4fvARB");
    memset(&s_st, 0, sizeof s_st);
    s_st.n = 1;
    return ext && strstr(ext, "GL_ARB_fragment_program") && p_gen && p_bind && p_string && p_local;
}

GLenum nvemu_error(void)
{
    GLenum e = s_err;
    s_err = GL_NO_ERROR;
    return e;
}

static void bad(GLenum e)
{
    if (!s_err)
        s_err = e;
}

void nvemu_cap(GLenum cap, int on)
{
    if (cap == REGISTER_COMBINERS) s_on = on;
    else if (cap == PER_STAGE_CONSTANTS) s_st.per_stage = on;
    else if (cap == TEXTURE_SHADER) s_st.shader = on;
    else bad(GL_INVALID_ENUM);
}

void nvemu_shader_op(int unit, GLint op) { s_st.op[unit & 3] = op; }

void APIENTRY nvemu_CombinerParameterfv(GLenum pname, const GLfloat *v)
{
    if (pname == CONSTANT_COLOR0 || pname == CONSTANT_COLOR1)
        memcpy(s_k[16 + (pname - CONSTANT_COLOR0)], v, 16);
    else
        bad(GL_INVALID_ENUM);
}

void APIENTRY nvemu_CombinerParameteri(GLenum pname, GLint v)
{
    if (pname == NUM_GENERAL_COMBINERS) {
        if (v < 1 || v > 8) bad(GL_INVALID_VALUE); else s_st.n = v;
    } else if (pname == COLOR_SUM_CLAMP) {
        s_st.sum_clamp = v != 0;
    } else {
        bad(GL_INVALID_ENUM);
    }
}

void APIENTRY nvemu_CombinerStageParameterfv(GLenum stage, GLenum pname, const GLfloat *v)
{
    uint32_t s = stage - COMBINER0;
    if (s > 7 || (pname != CONSTANT_COLOR0 && pname != CONSTANT_COLOR1)) {
        bad(GL_INVALID_ENUM);
        return;
    }
    memcpy(s_k[s * 2 + (pname - CONSTANT_COLOR0)], v, 16);
}

static int general_reg(GLenum r)
{
    return r == GL_ZERO || r == CONSTANT_COLOR0 || r == CONSTANT_COLOR1 || r == GL_FOG
        || r == PRIMARY_COLOR || r == SECONDARY_COLOR || r == SPARE0 || r == SPARE1
        || (r >= TEXTURE0 && r < TEXTURE0 + 4);
}

void APIENTRY nvemu_CombinerInput(GLenum stage, GLenum portion, GLenum var, GLenum input,
                                  GLenum mapping, GLenum usage)
{
    uint32_t s = stage - COMBINER0, v = var - VARIABLE_A;
    In *in;
    if (s > 7 || v > 3 || !general_reg(input) || mapping - UNSIGNED_IDENTITY > 7) {
        bad(GL_INVALID_ENUM);
        return;
    }
    if ((portion == GL_RGB && usage == GL_BLUE) || (portion == GL_ALPHA && usage == GL_RGB)
        || (input == GL_FOG && usage == GL_ALPHA)) {
        bad(GL_INVALID_OPERATION);
        return;
    }
    in = &s_st.in[s][portion == GL_ALPHA][v];
    in->reg = input; in->map = mapping; in->use = usage;
}

void APIENTRY nvemu_CombinerOutput(GLenum stage, GLenum portion, GLenum ab, GLenum cd, GLenum sum,
                                   GLenum scale, GLenum bias, GLboolean abdot, GLboolean cddot,
                                   GLboolean mux)
{
    uint32_t s = stage - COMBINER0;
    Out *o;
    if (s > 7) {
        bad(GL_INVALID_ENUM);
        return;
    }
    if ((portion == GL_ALPHA && (abdot || cddot)) || ((abdot || cddot) && sum != DISCARD)
        || (bias == BIAS_BY_NEGATIVE_HALF && (scale == SCALE_BY_ONE_HALF || scale == SCALE_BY_FOUR))
        || (ab != DISCARD && (ab == cd || ab == sum)) || (cd != DISCARD && cd == sum)) {
        bad(GL_INVALID_OPERATION);
        return;
    }
    o = &s_st.out[s][portion == GL_ALPHA];
    o->ab = ab; o->cd = cd; o->sum = sum; o->scale = scale; o->bias = bias;
    o->abdot = abdot; o->cddot = cddot; o->mux = mux;
}

void APIENTRY nvemu_FinalCombinerInput(GLenum var, GLenum input, GLenum mapping, GLenum usage)
{
    uint32_t v = var - VARIABLE_A;
    if (v > 6 || !(general_reg(input) || (v < 4 && (input == E_TIMES_F || input == SPARE0_PLUS_SECONDARY)))
        || mapping - UNSIGNED_IDENTITY > 1) {
        bad(GL_INVALID_ENUM);
        return;
    }
    if ((v == 6 ? usage == GL_RGB : usage == GL_BLUE)
        || (input == GL_FOG && usage == GL_ALPHA && v != 0)
        || ((input == E_TIMES_F || input == SPARE0_PLUS_SECONDARY) && usage == GL_ALPHA)) {
        bad(GL_INVALID_OPERATION);
        return;
    }
    s_st.fin[v].reg = input; s_st.fin[v].map = mapping; s_st.fin[v].use = usage;
}

/* ---- the program --------------------------------------------------------- */

static char s_text[64 * 1024];
static size_t s_len;

static void put(const char *f, ...)
{
    va_list ap;
    int w;
    va_start(ap, f);
    w = vsnprintf(s_text + s_len, sizeof s_text - s_len, f, ap);
    va_end(ap);
    if (w > 0 && s_len + (size_t)w < sizeof s_text)
        s_len += (size_t)w;
}

static const char *reg_name(GLenum r)
{
    static const char *const tex[] = { "T0", "T1", "T2", "T3" };
    switch (r) {
    case CONSTANT_COLOR0: return "C0";
    case CONSTANT_COLOR1: return "C1";
    case GL_FOG:          return "FG";
    case PRIMARY_COLOR:   return "V0";
    case SECONDARY_COLOR: return "V1";
    case SPARE0:          return "S0";
    case SPARE1:          return "S1";
    case E_TIMES_F:       return "EF";
    case SPARE0_PLUS_SECONDARY: return "SS";
    default:              return r >= TEXTURE0 && r < TEXTURE0 + 4 ? tex[r - TEXTURE0] : "Z";
    }
}

static void read_in(const char *dst, const In *in)
{
    char src[16];
    snprintf(src, sizeof src, "%s%s", reg_name(in->reg),
             in->use == GL_ALPHA ? ".w" : in->use == GL_BLUE ? ".z" : "");
    switch (in->map ? in->map - UNSIGNED_IDENTITY : 0) {
    case 0:  put("MAX %s, %s, K.x;\n", dst, src); break;
    case 1:  put("MOV_SAT X, %s;\nSUB %s, K.z, X;\n", src, dst); break;
    case 2:  put("MAX X, %s, K.x;\nMAD %s, X, K.w, -K.z;\n", src, dst); break;
    case 3:  put("MAX X, %s, K.x;\nMAD %s, X, -K.w, K.z;\n", src, dst); break;
    case 4:  put("MAX X, %s, K.x;\nSUB %s, X, K.y;\n", src, dst); break;
    case 5:  put("MAX X, %s, K.x;\nSUB %s, K.y, X;\n", src, dst); break;
    case 6:  put("MOV %s, %s;\n", dst, src); break;
    default: put("MOV %s, -%s;\n", dst, src); break;
    }
}

static void scale_out(const char *v, const Out *o)
{
    if (o->bias == BIAS_BY_NEGATIVE_HALF) put("SUB %s, %s, K.y;\n", v, v);
    if (o->scale == SCALE_BY_TWO) put("ADD %s, %s, %s;\n", v, v, v);
    if (o->scale == SCALE_BY_FOUR) put("MUL %s, %s, 4;\n", v, v);
    if (o->scale == SCALE_BY_ONE_HALF) put("MUL %s, %s, K.y;\n", v, v);
    put("MAX %s, %s, -K.z;\nMIN %s, %s, K.z;\n", v, v, v, v);
}

static void portion(const In in[4], const Out *o, char p)
{
    static const char *const abcd[] = { "A", "B", "C", "D" };
    char ab[4] = { 'P', p }, cd[4] = { 'Q', p }, sum[4] = { 'U', p };
    int i;
    for (i = 0; i < 4; i++)
        read_in(abcd[i], &in[i]);
    put("%s %s, A, B;\n%s %s, C, D;\n", o->abdot ? "DP3" : "MUL", ab, o->cddot ? "DP3" : "MUL", cd);
    if (o->mux)                         /* spare0's alpha below 0.5 takes AB */
        put("SUB X, S0.w, K.y;\nCMP %s, X.x, %s, %s;\n", sum, ab, cd);
    else
        put("ADD %s, %s, %s;\n", sum, ab, cd);
    scale_out(ab, o);
    scale_out(cd, o);
    scale_out(sum, o);
}

static void write_out(const Out *o, char p)
{
    const char *m = p == 'a' ? ".w" : ".xyz";
    if (o->ab != DISCARD) put("MOV %s%s, P%c;\n", reg_name(o->ab), m, p);
    if (o->cd != DISCARD) put("MOV %s%s, Q%c;\n", reg_name(o->cd), m, p);
    if (o->sum != DISCARD) put("MOV %s%s, U%c;\n", reg_name(o->sum), m, p);
}

static void write_program(void)
{
    static const char *const abcdef[] = { "A", "B", "C", "D", "E", "F", "G" };
    int i, s;
    s_len = 0;
    put("!!ARBfp1.0\nTEMP V0, V1, T0, T1, T2, T3, S0, S1, C0, C1, FG, Z, A, B, C, D, E, F, G, X, EF, SS;\n"
        "TEMP Pr, Qr, Ur, Pa, Qa, Ua;\nPARAM K = { 0, 0.5, 1, 2 };\n"
        "PARAM c[18] = { program.local[0..17] };\nPARAM fogp = state.fog.params;\nMOV Z, K.x;\n"
        "MOV V0, fragment.color.primary;\nMOV V1, fragment.color.secondary;\nMOV S0, K.x;\nMOV S1, K.x;\n"
        "MOV FG, state.fog.color;\n");
    if (s_st.fog == GL_LINEAR)
        put("SUB X, fogp.z, fragment.fogcoord.x;\nMUL_SAT FG.w, X.x, fogp.w;\n");
    else if (s_st.fog == GL_EXP2)
        put("MUL X, fogp.x, fragment.fogcoord.x;\nMUL X, X, X;\nMUL X, X, -1.442695;\nEX2_SAT FG.w, X.x;\n");
    else
        put("MUL X, fogp.x, fragment.fogcoord.x;\nMUL X, X, -1.442695;\nEX2_SAT FG.w, X.x;\n");
    for (i = 0; i < 4; i++)
        switch (s_st.shader ? s_st.op[i] : 0) {
        case GL_TEXTURE_2D: put("TXP T%d, fragment.texcoord[%d], texture[%d], 2D;\n", i, i, i); break;
        case TEXTURE_RECT:  put("TXP T%d, fragment.texcoord[%d], texture[%d], RECT;\n", i, i, i); break;
        case TEXTURE_3D:    put("TXP T%d, fragment.texcoord[%d], texture[%d], 3D;\n", i, i, i); break;
        case TEXTURE_CUBE:  put("TEX T%d, fragment.texcoord[%d], texture[%d], CUBE;\n", i, i, i); break;
        case PASS_THROUGH:  put("MOV_SAT T%d, fragment.texcoord[%d];\n", i, i); break;
        default:            put("MOV T%d, K.x;\n", i); break;
        }
    put(s_st.op[0] ? "MOV S0.w, T0.w;\n" : "MOV S0.w, K.z;\n");
    for (s = 0; s < s_st.n; s++) {
        put("MOV C0, c[%d];\nMOV C1, c[%d];\n", s_st.per_stage ? 2 * s : 16, s_st.per_stage ? 2 * s + 1 : 17);
        portion(s_st.in[s][0], &s_st.out[s][0], 'r');
        portion(s_st.in[s][1], &s_st.out[s][1], 'a');
        write_out(&s_st.out[s][0], 'r');
        write_out(&s_st.out[s][1], 'a');
    }
    put("MOV C0, c[16];\nMOV C1, c[17];\n%s SS, S0, V1;\nMOV SS.w, K.x;\n",
        s_st.sum_clamp ? "ADD_SAT" : "ADD");
    read_in("E", &s_st.fin[4]);
    read_in("F", &s_st.fin[5]);
    put("MUL EF, E, F;\nMOV EF.w, K.x;\n");
    for (i = 0; i < 7; i++)
        if (i != 4 && i != 5)
            read_in(abcdef[i], &s_st.fin[i]);
    put("LRP X, A, B, C;\nADD X.xyz, X, D;\nMOV X.w, G.w;\nMOV_SAT result.color, X;\nEND\n");
}

/* The set-up without the inputs of stages not in use and of products that go
 * nowhere: those may hold anything, and one program serves them all. */
static void plain_state(State *o)
{
    int s, p, i;
    *o = s_st;
    for (s = 0; s < 8; s++)
        for (p = 0; p < 2; p++) {
            const Out *w = &o->out[s][p];
            if (s >= o->n)
                memset(&o->out[s][p], 0, sizeof o->out[s][p]);
            for (i = 0; i < 4; i++)
                if (s >= o->n || (w->sum == DISCARD && (i < 2 ? w->ab : w->cd) == DISCARD))
                    memset(&o->in[s][p][i], 0, sizeof o->in[s][p][i]);
        }
}

void nvemu_begin(void)
{
    static State now;
    GLint mode = 0;
    int i;
    if (!s_on)
        return;
    glGetIntegerv(GL_FOG_MODE, &mode);
    s_st.fog = mode;
    plain_state(&now);
    for (i = 0; i < s_nprog; i++)
        if (!memcmp(&s_prog[i].st, &now, sizeof now))
            break;
    glEnable(FRAGMENT_PROGRAM);
    if (i == s_nprog) {
        if (s_nprog == PROGRAMS)
            s_nprog = i = 0;            /* names are few: start over */
        write_program();
        s_prog[i].st = now;
        if (!s_prog[i].prog)
            p_gen(1, &s_prog[i].prog);
        s_nprog++;
        p_bind(FRAGMENT_PROGRAM, s_prog[i].prog);
        while (glGetError() != GL_NO_ERROR)
            ;
        p_string(FRAGMENT_PROGRAM, PROGRAM_ASCII, (GLsizei)s_len, s_text);
        if (glGetError() != GL_NO_ERROR)
            fprintf(stderr, "  [NV2A-GL] emulated combiners refused: %s\n%s\n",
                    (const char *)glGetString(PROGRAM_ERROR_STRING), s_text);
    } else {
        p_bind(FRAGMENT_PROGRAM, s_prog[i].prog);
    }
    for (i = 0; i < 18; i++)
        p_local(FRAGMENT_PROGRAM, (GLuint)i, s_k[i]);
    s_bound = 1;
}

void nvemu_end(void)
{
    if (s_bound)
        glDisable(FRAGMENT_PROGRAM);
    s_bound = 0;
}
#endif
