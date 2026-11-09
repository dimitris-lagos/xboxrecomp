/**
 * NV2A vertex program -> HLSL. See nv2a_vsh_hlsl.h.
 *
 * Every rule here is the interpreter's (nv2a_vsh_interp.c), restated as
 * shader text; where the two would be tempted to differ the comment says why
 * they do not. Field positions are (dword, lowest bit, width), as in the
 * interpreter's table.
 */
#include "nv2a_vsh_hlsl.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define VSH_CONSTANTS 192

static uint32_t field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

typedef struct {
    char  *buf;
    size_t size, pos;
    int    overflow;
} Out;

static void emit(Out *o, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (o->overflow)
        return;
    va_start(ap, fmt);
    n = vsnprintf(o->buf + o->pos, o->size - o->pos, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= o->size - o->pos)
        o->overflow = 1;
    else
        o->pos += (size_t)n;
}

void nv2a_vsh_hlsl_info(const uint32_t (*program)[4], uint32_t slots,
                        uint32_t start, Nv2aVshHlslInfo *info)
{
    uint32_t s, h = 2166136261u;
    int i;

    memset(info, 0, sizeof *info);
    for (s = start; s < slots; s++) {
        const uint32_t *ins = program[s];
        for (i = 0; i < 4; i++)
            h = (h ^ ins[i]) * 16777619u;
        if (field(ins, 3, 12, 4) && !field(ins, 3, 11, 1))
            info->writes_constants = 1;
        if (field(ins, 3, 0, 1)) {
            info->length = s - start + 1;
            info->hash = h;
            return;
        }
    }
}

/* Source operand A (0), B (1) or C (2) as an HLSL float4 expression. */
static void emit_src(Out *o, const uint32_t *ins, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    emit(o, "%s(", neg ? "-" : "");
    if (mux == 1) {
        /* Temp 12 is oPos; 13-15 do not exist and read R0, as the
         * interpreter reads them. */
        if (reg == 12)
            emit(o, "oPos");
        else
            emit(o, "R%u", reg < 12 ? reg : 0u);
    } else if (mux == 2) {
        emit(o, "v[%u]", field(ins, 1, 9, 4));
    } else {
        uint32_t ci = field(ins, 1, 13, 8);
        if (field(ins, 3, 1, 1))
            emit(o, "nv_c(%u + a0)", ci);          /* a0.x relative */
        else
            emit(o, "c[%u]", ci < VSH_CONSTANTS ? ci : 0u);
    }
    emit(o, ".%c%c%c%c)", sw[(swz >> 6) & 3], sw[(swz >> 4) & 3],
         sw[(swz >> 2) & 3], sw[swz & 3]);
}

/* "dst.xz = src.xz;" for write mask x=8 y=4 z=2 w=1. */
static void emit_write(Out *o, const char *dst, const char *src, uint32_t mask)
{
    char m[5];
    int n = 0;

    if (mask & 8) m[n++] = 'x';
    if (mask & 4) m[n++] = 'y';
    if (mask & 2) m[n++] = 'z';
    if (mask & 1) m[n++] = 'w';
    m[n] = 0;
    if (mask == 0xF)
        emit(o, "        %s = %s;\n", dst, src);
    else
        emit(o, "        %s.%s = %s.%s;\n", dst, m, src, m);
}

/* The register a temp-destination field names, or NULL (no such temp). */
static const char *temp_name(uint32_t t, char *tmp)
{
    if (t == 12)
        return "oPos";
    if (t >= 12)
        return NULL;
    sprintf(tmp, "R%u", t);
    return tmp;
}

static void emit_mac(Out *o, uint32_t op)
{
    switch (op) {
    case 1:  emit(o, "        M = A;\n"); break;
    case 2:  emit(o, "        M = A * B;\n"); break;
    case 3:  emit(o, "        M = A + C;\n"); break;
    case 4:  emit(o, "        M = A * B + C;\n"); break;
    case 5:  emit(o, "        M = (float4)(A.x * B.x + A.y * B.y + A.z * B.z);\n"); break;
    case 6:  emit(o, "        M = (float4)(A.x * B.x + A.y * B.y + A.z * B.z + B.w);\n"); break;
    case 7:  emit(o, "        M = (float4)(A.x * B.x + A.y * B.y + A.z * B.z + A.w * B.w);\n"); break;
    case 8:  emit(o, "        M = float4(1.0, A.y * B.y, A.z, B.w);\n"); break;
    /* Per-component selects, not min()/max(): the interpreter's
     * comparisons decide which operand a NaN takes. */
    case 9:  emit(o, "        M = (A < B) ? A : B;\n"); break;
    case 10: emit(o, "        M = (A >= B) ? A : B;\n"); break;
    case 11: emit(o, "        M = (A < B) ? (float4)1.0 : (float4)0.0;\n"); break;
    case 12: emit(o, "        M = (A >= B) ? (float4)1.0 : (float4)0.0;\n"); break;
    case 13: emit(o, "        M = A; a0 = (int)floor(A.x + 0.001);\n"); break;
    default: emit(o, "        M = A;\n"); break;     /* 14, 15: as the interpreter */
    }
}

static void emit_ilu(Out *o, uint32_t op)
{
    switch (op) {
    case 1: emit(o, "        I = C;\n"); break;
    case 2: emit(o, "        I = (float4)(C.x == 0.0 ? NV_INF : 1.0 / C.x);\n"); break;
    case 3: emit(o, "        { float f = 1.0 / C.x;"
                    " float m = clamp(abs(f), 5.42101e-20, 1.884467e19);"
                    " I = (float4)(f < 0.0 ? -m : m); }\n"); break;
    case 4: emit(o, "        I = (float4)(1.0 / sqrt(abs(C.x)));\n"); break;
    case 5: emit(o, "        { float fl = floor(C.x);"
                    " I = float4(exp2(fl), C.x - fl, exp2(C.x), 1.0); }\n"); break;
    case 6: emit(o, "        { float ax = abs(C.x); float e = floor(log2(ax));"
                    " I = ax == 0.0 ? float4(-NV_INF, 1.0, -NV_INF, 1.0)"
                    " : float4(e, ax / exp2(e), log2(ax), 1.0); }\n"); break;
    case 7: emit(o, "        { float nl = C.x > 0.0 ? C.x : 0.0;"
                    " float nh = C.y > 0.0 ? C.y : 0.0;"
                    " float p = clamp(C.w, -127.9961, 127.9961);"
                    " I = float4(1.0, nl, C.x > 0.0 ? pow(nh, p) : 0.0, 1.0); }\n"); break;
    default: break;
    }
}

size_t nv2a_vsh_hlsl(const uint32_t (*program)[4], uint32_t slots,
                     uint32_t start, char *buf, size_t size,
                     Nv2aVshHlslInfo *info)
{
    Out o;
    uint32_t s;
    int r;

    nv2a_vsh_hlsl_info(program, slots, start, info);
    if (!info->length || !size)
        return 0;
    o.buf = buf; o.size = size; o.pos = 0; o.overflow = 0;
    buf[0] = 0;

    emit(&o, "#define NV_INF asfloat(0x7F800000u)\n"
             "float4 nv_c(int i) { return (i >= 0 && i < %d) ? c[i] : c[0]; }\n"
             "void nv2a_program(float4 v[16], out float4 oPos, out float4 oD0,\n"
             "                  out float4 oD1, out float4 oFog, out float4 oT0,\n"
             "                  out float4 oT1, out float4 oT2, out float4 oT3)\n"
             "{\n", VSH_CONSTANTS);
    for (r = 0; r < 12; r++)
        emit(&o, "    float4 R%d = (float4)0.0;\n", r);
    /* The interpreter's defaults: colours opaque black, texture coordinates
     * (0,0,0,1) so a projective stage does not divide by q = 0. */
    emit(&o, "    int a0 = 0;\n"
             "    oPos = (float4)0.0; oFog = (float4)0.0;\n"
             "    oD0 = float4(0, 0, 0, 1); oD1 = float4(0, 0, 0, 1);\n"
             "    oT0 = float4(0, 0, 0, 1); oT1 = float4(0, 0, 0, 1);\n"
             "    oT2 = float4(0, 0, 0, 1); oT3 = float4(0, 0, 0, 1);\n");

    for (s = start; s < start + info->length; s++) {
        const uint32_t *ins = program[s];
        uint32_t mac = field(ins, 1, 21, 4), ilu = field(ins, 1, 25, 3);
        uint32_t mac_mask = field(ins, 3, 24, 4), ilu_mask = field(ins, 3, 16, 4);
        uint32_t tdst = field(ins, 3, 20, 4);
        uint32_t omask = field(ins, 3, 12, 4), oaddr = field(ins, 3, 3, 8);
        char tmp[8];
        const char *d;

        /* Both units read their sources before either writes. */
        emit(&o, "    { /* slot %u */\n        float4 A = ", s);
        emit_src(&o, ins, 0);
        emit(&o, ", B = ");
        emit_src(&o, ins, 1);
        emit(&o, ", C = ");
        emit_src(&o, ins, 2);
        emit(&o, ";\n        float4 M = (float4)0.0, I = (float4)0.0;\n");
        if (mac)
            emit_mac(&o, mac);
        if (ilu)
            emit_ilu(&o, ilu);
        if (mac && mac != 13 && mac_mask && (d = temp_name(tdst, tmp)) != NULL)
            emit_write(&o, d, "M", mac_mask);
        /* Paired with a MAC op the ILU writes R1, whatever the temp field
         * says (see the interpreter). */
        if (ilu && ilu_mask && (d = temp_name(mac ? 1u : tdst, tmp)) != NULL)
            emit_write(&o, d, "I", ilu_mask);
        if (omask && field(ins, 3, 11, 1)) {
            const char *src = field(ins, 3, 2, 1) ? "I" : "M";
            static const char *const names[13] = {
                "oPos", NULL, NULL, "oD0", "oD1", "oFog", NULL, NULL, NULL,
                "oT0", "oT1", "oT2", "oT3"
            };
            /* o[1], o[2] and o[6..8] (point size, back colours) are not
             * outputs anything downstream reads yet; the interpreter keeps
             * and drops them the same way. */
            if (oaddr < 13 && names[oaddr])
                emit_write(&o, names[oaddr], src, omask);
        }
        /* omask with bit 11 clear writes c[]: dropped (info->writes_constants). */
        emit(&o, "    }\n");
    }
    emit(&o, "}\n");
    if (o.overflow) {
        buf[0] = 0;
        return 0;
    }
    return o.pos;
}
