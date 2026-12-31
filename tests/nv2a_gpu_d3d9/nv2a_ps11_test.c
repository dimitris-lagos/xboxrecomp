/*
 * The ps_1_1 .. ps_1_3 compiler (src/video/nv2a_d3d9_ps11.c) without a GPU:
 * its tokens are run by an interpreter of that shader model and compared with
 * the combiners' evaluator on random inputs, passes added up and Direct3D's
 * fog applied as the target would see them.
 *
 *   nv2a-ps11-test                 the built-in programs and random ones
 *   nv2a-ps11-test FILE [verbose]  records of 32 + 54 words, a draw's state and
 *                                  its Nv2aCombiner (a survey of a title)
 */
#include "nv2a_d3d9_ps11.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t s_rand = 1;
static uint32_t rnd(void)
{
    s_rand = s_rand * 1664525u + 1013904223u;
    return s_rand >> 8;
}
static float unit(void)
{
    uint32_t r = rnd() % 10;
    return r == 0 ? 0.0f : r == 1 ? 1.0f : (float)(rnd() & 255) / 255.0f;
}

static float clampf(float x, float lo, float hi) { return x < lo ? lo : x > hi ? hi : x; }

/* Run one shader; wide: registers hold [-8, 8] as a later GPU's do, else the
 * GeForce3/4's [-1, 1]. Returns 0 at a rule of the shader model broken. */
static int run(const uint32_t *tok, uint32_t n, const float c[8][4], const float v[2][4],
               const float t[4][4], int wide, float out[4])
{
    float r[4][6][4];                           /* by register type, number */
    int wrote[4][6][4], k, i;
    uint32_t p = 1, arith = 0, max_t = (tok[0] & 0xFF) >= 2 ? 3 : 2;
    float lim = wide ? 8.0f : 1.0f, held[4] = { 0 };
    uint32_t held_type = 0, held_num = 0, held_mask = 0, held_used[4] = { 0 };

    memset(r, 0, sizeof r);
    memset(wrote, 0, sizeof wrote);
    while (p < n && tok[p] != 0xFFFF) {
        uint32_t w = tok[p++], op = w & 0xFFFF, d = tok[p++], mask = (d >> 16) & 15, ns = 0;
        uint32_t dt = (d >> 28) & 7, dn = d & 7, co = w & 0x40000000u;
        float s[3][4], x[4], scale;
        uint32_t used[4] = { 0 };
        if (op == 64 || op == 66) {
            for (i = 0; i < 4; i++) { r[3][dn][i] = t[dn][i]; wrote[3][dn][i] = 1; }
            continue;
        }
        while (p < n && (tok[p] & 0x80000000u)) {
            uint32_t a = tok[p++], st = (a >> 28) & 7, sn = a & 7, mod = (a >> 24) & 15;
            if (st == 2 && mod) return 0;
            if (((a >> 16) & 0xFF) == 0xAA && mask != 8) return 0;
            used[st] |= 1u << sn;
            for (i = 0; i < 4; i++) {
                uint32_t comp = (a >> (16 + 2 * i)) & 3;
                float y = st == 1 ? v[sn][comp] : st == 2 ? c[sn][comp] : r[st][sn][comp];
                if (st != 1 && st != 2 && (mask & (1u << i) || op == 8) && (i < 3 || op != 8)
                    && !wrote[st][sn][comp]) {
                    printf("reads %c%u.%u unwritten\n", st ? 't' : 'r', sn, comp);
                    return 0;
                }
                switch (mod) {
                case 1: y = -y; break;
                case 2: y -= 0.5f; break;
                case 3: y = 0.5f - y; break;
                case 4: y = 2 * y - 1; break;
                case 5: y = 1 - 2 * y; break;
                case 6: y = 1 - y; break;
                default: break;
                }
                s[ns][i] = y;
            }
            ns++;
        }
        for (k = 0; k < 4; k++) {
            uint32_t m = used[k], bits = 0;
            for (; m; m &= m - 1) bits++;
            if (bits > (k == 1 ? 1u : k == 3 ? max_t : 2u)) return 0;
            for (bits = 0, m = used[k] | held_used[k]; m && co; m &= m - 1) bits++;
            if (co && bits > 3) return 0;           /* the pair together */
        }
        if (op == 80 && (tok[p - 3] & 0x70FF0007u) != 0x00FF0000u) return 0;    /* cnd: r0.a */
        for (i = 0; i < 4; i++)
            switch (op) {
            case 1:  x[i] = s[0][i]; break;
            case 2:  x[i] = s[0][i] + s[1][i]; break;
            case 4:  x[i] = s[0][i] * s[1][i] + s[2][i]; break;
            case 5:  x[i] = s[0][i] * s[1][i]; break;
            case 8:  x[i] = s[0][0] * s[1][0] + s[0][1] * s[1][1] + s[0][2] * s[1][2]; break;
            case 18: x[i] = s[0][i] * s[1][i] + (1 - s[0][i]) * s[2][i]; break;
            /* Direct3D has "> 0.5", the NV2A the top bit of 8: 128 / 255 on. An
             * exact 0.5, which only this arithmetic knows, goes with the latter. */
            case 80: x[i] = s[0][i] >= 0.5f ? s[1][i] : s[2][i]; break;
            default: return 0;
            }
        k = (int)((d >> 24) & 15);
        scale = k == 1 ? 2.0f : k == 2 ? 4.0f : k == 15 ? 0.5f : 1.0f;
        for (i = 0; i < 4; i++) {
            x[i] = clampf(x[i] * scale, -lim, lim);
            if (d & (1u << 20)) x[i] = clampf(x[i], 0, 1);
        }
        if (!co) arith++;
        /* a pair reads before either half writes */
        if (p < n && tok[p] != 0xFFFF && (tok[p] & 0x40000000u) && !co) {
            memcpy(held, x, sizeof held);
            memcpy(held_used, used, sizeof held_used);
            held_type = dt; held_num = dn; held_mask = mask;
            if (mask & 8) return 0;
            continue;
        }
        if (co) {
            if (mask != 8) return 0;
            for (i = 0; i < 4; i++)
                if (held_mask & (1u << i)) { r[held_type][held_num][i] = held[i]; wrote[held_type][held_num][i] = 1; }
        }
        for (i = 0; i < 4; i++)
            if (mask & (1u << i)) { r[dt][dn][i] = x[i]; wrote[dt][dn][i] = 1; }
    }
    for (i = 0; i < 4; i++) {
        if (!wrote[0][0][i]) { printf("r0.%d never written\n", i); return 0; }
        out[i] = clampf(r[0][0][i], 0, 1);
    }
    return arith <= 8;
}

static Nv2aPs11Graph g;
static Nv2aPs11Program prog;

/* The largest and mean difference of a compiled program, of 255. */
static int compare(const Nv2aCombiner *rc, uint32_t flags, int wide, int rounds, float *mean,
                   float *worst)
{
    int k, i, bad = 0;
    double sum = 0;
    *worst = 0;
    for (k = 0; k < rounds; k++) {
        float v[2][4], t[4][4], fog[4], want[4], got[4] = { 0 }, c[8][4], one[4], e = 0;
        uint32_t ps;
        for (i = 0; i < 4; i++) {
            v[0][i] = unit(); v[1][i] = unit(); fog[i] = unit();
            t[0][i] = unit(); t[1][i] = unit(); t[2][i] = unit(); t[3][i] = unit();
        }
        if (!(flags & NV2A_PS11_FOG)) { fog[0] = 64 / 255.0f; fog[1] = 96 / 255.0f; fog[2] = 128 / 255.0f; fog[3] = 1; }
        for (i = 0; i < 4; i++)
            if (!((g.textures | g.texcoords) & (1u << i)))
                memset(t[i], 0, sizeof t[i]);
        nv2a_rc_eval(rc, v[0], v[1], fog, (const float (*)[4])t, want);
        for (ps = 0; ps < prog.passes; ps++) {
            memset(c, 0, sizeof c);
            nv2a_ps11_constants(&g, &prog.pass[ps], c);
            if (!run(prog.pass[ps].tok, prog.pass[ps].ntok, (const float (*)[4])c, (const float (*)[4])v,
                     (const float (*)[4])t, wide, one))
                return -1;
            if (prog.pass[ps].fogged && (flags & NV2A_PS11_FOG)) {
                float f = g.fog_inverse ? 1 - fog[3] : fog[3];
                for (i = 0; i < 3; i++)
                    one[i] = one[i] * f + (ps ? 0 : fog[i] * (1 - f));
            }
            for (i = 0; i < 3; i++) got[i] = clampf(got[i] + one[i], 0, 1);
            if (!ps) got[3] = one[3];
            else if ((flags & NV2A_PS11_ALPHA_ADD) && fabsf(got[3] - one[3]) > 0.004f) return -2;
        }
        for (i = 0; i < ((flags & NV2A_PS11_ALPHA) ? 4 : 3); i++)
            if (fabsf(got[i] - want[i]) > e) e = fabsf(got[i] - want[i]);
        sum += e;
        if (e > *worst) *worst = e;
        if (e > 2.5f / 255.0f) bad++;
    }
    *mean = (float)(sum / rounds * 255);
    *worst *= 255;
    return bad;
}

static void show_arg(Nv2aPs11Arg a)
{
    static const char *const m[] = { "", "-", "_bias", "-_bias", "_bx2", "-_bx2", "1-" };
    printf(" %s%%%u%s", m[a.mod], a.node, a.blue ? ".b" : "");
}
static void show(void)
{
    uint32_t i, k;
    for (i = 1; i < g.n; i++) {
        const Nv2aPs11Node *n = &g.node[i];
        printf("    %%%u%s = ", i, n->scalar ? ".a" : "");
        if (n->kind == 1) printf("(%.2f %.2f %.2f)", n->v[0], n->v[1], n->v[2]);
        else if (n->kind == 2) printf("reg %u", n->reg);
        else { printf("op%u x%u%s", n->op, n->shift, n->sat ? " sat" : ""); for (k = 0; k < n->na; k++) show_arg(n->a[k]); }
        printf("  [%.1f %.1f]\n", n->lo, n->hi);
    }
    printf("    in"); for (i = 0; i < g.nin; i++) show_arg(g.in[i]);
    printf("  out"); for (i = 0; i < g.nout; i++) show_arg(g.out[i]);
    printf("  alpha"); show_arg(g.alpha); printf("\n");
}

static int survey(const char *path, int verbose)
{
    static struct { uint64_t hash; uint32_t draws, tris, flags; Nv2aCombiner rc; } u[1024];
    uint32_t n = 0, i, w[32 + 54], split = 0, failed = 0, draws = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 2;
    while (fread(w, 4, 86, f) == 86) {
        Nv2aCombiner rc;
        uint32_t flags = NV2A_PS11_1_3;
        memcpy(&rc, w + 32, sizeof rc);
        if (w[8] || w[11]) flags |= NV2A_PS11_ALPHA | NV2A_PS11_ALPHA_ADD;
        if (w[14] >> 24) flags |= NV2A_PS11_ALPHA;
        if (w[5]) flags |= NV2A_PS11_FOG;
        nv2a_ps11_build(&rc, flags, 0x806040, &g);
        for (i = 0; i < n && (u[i].hash != g.hash || (g.fail && memcmp(&u[i].rc, &rc, sizeof rc))); i++)
            ;
        if (i == n) { u[i].hash = g.hash; u[i].rc = rc; u[i].flags = flags; n++; }
        u[i].draws++; u[i].tris += w[2]; draws++;
    }
    fclose(f);
    for (i = 0; i < n; i++) {
        float mean = 0, worst = 0, m2 = 0, w2 = 0;
        int ok = nv2a_ps11_build(&u[i].rc, u[i].flags, 0x806040, &g) && nv2a_ps11_compile(&g, &prog), bad = 0, b2 = 0;
        uint32_t k;
        if (ok) { bad = compare(&u[i].rc, u[i].flags, 0, 4000, &mean, &worst); b2 = compare(&u[i].rc, u[i].flags, 1, 4000, &m2, &w2); }
        if (!ok) failed += u[i].draws;
        else if (prog.passes > 1) split += u[i].draws;
        if (!verbose && ok && prog.passes == 1 && bad == 0 && b2 == 0) continue;
        printf("%5u draws %7u tris stages %u flags %02X nodes %3u: ", u[i].draws, u[i].tris,
               u[i].rc.control & 255, u[i].flags, g.n);
        if (!ok) { printf("FAIL %s\n", g.fail ? g.fail : prog.fail); show(); continue; }
        printf("%u passes (", prog.passes);
        for (k = 0; k < prog.passes; k++) printf("%s%u%s", k ? " " : "", prog.pass[k].instructions, prog.pass[k].fogged ? "f" : "");
        printf(") bad %d mean %.2f worst %.0f | wide bad %d mean %.2f worst %.0f\n", bad, mean, worst, b2, m2, w2);
        if (bad || prog.passes > 1) show();
    }
    printf("%u draws, %u programs; %u draws in several passes, %u draws failed\n", draws, n, split, failed);
    return 0;
}

static uint32_t input_byte(int final)
{
    static const uint8_t regs[] = { 0, 1, 2, 4, 5, 8, 9, 10, 11, 12, 12, 13, 14, 15, 3 };
    uint32_t r = regs[rnd() % (final ? 14u : 12u)];
    return r | (rnd() & 1u) << 4 | (final ? rnd() % 2u : rnd() % 8u) << 5;
}

static uint32_t four(int final)
{
    uint32_t w = 0, i;
    for (i = 0; i < 4; i++)
        w = w << 8 | input_byte(final);
    return w;
}

static void random_program(Nv2aCombiner *rc)
{
    static const uint8_t outs[] = { 0, 0, 12, 13, 12, 4, 8 };
    uint32_t stages = 1 + rnd() % 3, s;
    memset(rc, 0, sizeof *rc);
    rc->control = stages | 0x100 | (rnd() & 1u) << 12 | (rnd() & 1u) << 16;
    rc->stage_program = 0x08421;
    for (s = 0; s < stages; s++) {
        uint32_t cf = (rnd() % 4u) << 4, af = (rnd() % 4u) << 4;
        if (rnd() % 5 == 0) cf |= 1;                        /* CD is a dot product */
        if (rnd() % 5 == 0) cf |= 2;
        if (!(cf & 3) && rnd() % 6 == 0) cf |= 4;           /* mux */
        if (rnd() % 6 == 0) af |= 4;
        rc->color_icw[s] = four(0);
        rc->alpha_icw[s] = four(0);
        rc->color_ocw[s] = cf << 12 | (cf & 3 ? 0u : (uint32_t)outs[rnd() % 7] << 8)
                           | (uint32_t)outs[rnd() % 7] << 4 | outs[rnd() % 7];
        rc->alpha_ocw[s] = af << 12 | (uint32_t)outs[rnd() % 7] << 8
                           | (uint32_t)outs[rnd() % 7] << 4 | outs[rnd() % 7];
        rc->factor0[s] = rnd() ^ rnd() << 16;
        rc->factor1[s] = rnd() ^ rnd() << 16;
    }
    s = rnd() % 4;
    rc->final0 = s == 0 ? 0x130C0300u : s == 1 ? 0x13030C00u : s == 2 ? 0x0000000Cu : four(1);
    rc->final1 = 0x00001C80u;
    rc->final_c0 = rnd() ^ rnd() << 16;
    rc->final_c1 = rnd() ^ rnd() << 16;
}

/* Every program that compiles into one shader gives the combiners' colours,
 * and keeps the rules of the shader model; most small ones compile. */
static int random_programs(uint32_t n, int verbose)
{
    uint32_t k, made = 0, one = 0, broken = 0, wrong = 0, split_wrong = 0;
    for (k = 0; k < n; k++) {
        Nv2aCombiner rc;
        uint32_t flags = NV2A_PS11_ALPHA | (rnd() & 1u ? NV2A_PS11_FOG : 0u)
                       | (rnd() & 1u ? NV2A_PS11_1_3 : 0u) | (rnd() & 1u ? NV2A_PS11_ALPHA_ADD : 0u);
        float mean, worst;
        int bad;
        random_program(&rc);
        if (!nv2a_ps11_build(&rc, flags, 0x806040, &g) || !nv2a_ps11_compile(&g, &prog)) {
            if (verbose) printf("%u: %s\n", k, g.fail ? g.fail : prog.fail);
            continue;
        }
        made++;
        one += prog.passes == 1;
        bad = compare(&rc, flags, 0, 200, &mean, &worst);
        if (bad < 0) {
            broken++;
            printf("%u: breaks a rule of ps_1_x\n", k);
            show();
        } else if (prog.passes > 1) {
            split_wrong += bad > 0;
        } else if (bad) {
            wrong++;
            if (verbose || wrong < 4) {
                uint32_t i;
                printf("%u: flags %X, %d of 200 differ, mean %.2f worst %.0f\n", k, flags, bad, mean, worst);
                printf("    control %08X final %08X\n", rc.control, rc.final0);
                for (i = 0; i < (rc.control & 7); i++)
                    printf("    c %08X/%08X a %08X/%08X\n", rc.color_icw[i], rc.color_ocw[i],
                           rc.alpha_icw[i], rc.alpha_ocw[i]);
                show();
            }
        }
    }
    printf("%u random programs: %u compiled (%u in one shader), %u break a rule, %u of one shader differ, "
           "%u of several differ\n", n, made, one, broken, wrong, split_wrong);
    return broken || made < n * 9 / 10 || wrong || split_wrong;
}

/* A road: two textures mixed by the first one's alpha, twice the vertex
 * colour, a light map, and the fog weighing the fog colour. One shader. */
static int road(void)
{
    Nv2aCombiner rc;
    float mean, worst;
    int bad;
    memset(&rc, 0, sizeof rc);
    rc.control = 0x11102;
    rc.stage_program = 0x00421;
    rc.color_icw[0] = 0x18083809; rc.color_ocw[0] = 0x00000C00;     /* t0.a t0 + (1 - t0.a) t1 */
    rc.color_icw[1] = 0x0C040000; rc.color_ocw[1] = 0x000100C0;     /* 2 r0 v0 */
    rc.alpha_icw[1] = 0xD8301010; rc.alpha_ocw[1] = 0x000000C0;
    rc.final0 = 0x13030C00; rc.final1 = 0x00001C80;
    if (!nv2a_ps11_build(&rc, NV2A_PS11_FOG | NV2A_PS11_ALPHA, 0x806040, &g)
        || !nv2a_ps11_compile(&g, &prog)) {
        printf("FAIL road: %s\n", g.fail ? g.fail : prog.fail);
        return 1;
    }
    bad = compare(&rc, NV2A_PS11_FOG | NV2A_PS11_ALPHA, 0, 4000, &mean, &worst);
    if (bad || prog.passes != 1 || !g.fog_inverse || !prog.pass[0].fogged) {
        printf("FAIL road: %d differ, %u passes, fog %d inverse %d\n", bad, prog.passes,
               prog.pass[0].fogged, g.fog_inverse);
        show();
        return 1;
    }
    return 0;
}

/* A car's paint: a texture with its own colour where its alpha is 1 and white
 * where the paint shows, t0 v0 - (1 - t0.a) v0 + (1 - t0.a) paint v0, and a
 * mirror image that can be negative; beside it the shine. Drawn in parts that
 * each stop at zero it loses the paint and stays white. Every paint shares the
 * shaders of the first. */
static int paint(void)
{
    static const uint32_t colour[] = { 0xFFB00808u, 0xFF102F89u, 0xFFFF0000u, 0xFFFFFF00u, 0xFFACACA9u,
                                       0xFF000000u, 0xFFFFFFFFu };
    uint64_t first = 0;
    int fail = 0;
    uint32_t k;
    for (k = 0; k < sizeof colour / sizeof *colour; k++) {
        const uint32_t flags = NV2A_PS11_FOG | NV2A_PS11_ALPHA | NV2A_PS11_1_3;
        Nv2aCombiner rc;
        float mean = 0, worst = 0;
        int bad;
        memset(&rc, 0, sizeof rc);
        rc.control = 0x11106;
        rc.stage_program = 0x08421;
        rc.color_icw[0] = 0xCBDBCB8B; rc.color_ocw[0] = 0x00010B00;     /* 2 (t3 t3.a + t3 (t3 - .5)) */
        rc.alpha_icw[0] = 0xD4D90000; rc.alpha_ocw[0] = 0x00000040;     /* v0.a t1.a */
        rc.alpha_icw[1] = 0xD5C90000; rc.alpha_ocw[1] = 0x00000050;     /* v1.a t1.b: the sun, less its shadow */
        rc.color_icw[2] = 0xD5C4C4CA; rc.color_ocw[2] = 0x00000400;     /* v0 (v1.a + t2) */
        rc.alpha_icw[2] = 0x5BDA0000; rc.alpha_ocw[2] = 0x000000C0;     /* the shine: (2 t3.a - 1) t2.a */
        rc.color_icw[3] = 0xC1C40000; rc.color_ocw[3] = 0x000000C0;     /* paint v0 */
        rc.color_icw[4] = 0xCC38D4CB; rc.color_ocw[4] = 0x00000C00;     /* r0 (1 - t0.a) + v0.a t3 */
        rc.color_icw[5] = 0xC8C438E4; rc.color_ocw[5] = 0x00000500;     /* t0 v0 - (1 - t0.a) v0 */
        rc.alpha_icw[5] = 0x1C300000; rc.alpha_ocw[5] = 0x000000C0;
        rc.factor0[3] = colour[k];
        rc.final0 = 0x13030E0B; rc.final1 = 0x00001C80;
        if (!nv2a_ps11_build(&rc, flags, 0x806040, &g) || !nv2a_ps11_compile(&g, &prog)) {
            printf("FAIL paint %08X: %s\n", colour[k], g.fail ? g.fail : prog.fail);
            fail = 1;
            continue;
        }
        if (!k) first = g.hash;
        bad = compare(&rc, flags, 0, 4000, &mean, &worst);
        if (bad < 0 || bad > 200 || prog.passes > 2 || (k == 1 && g.hash != first)) {
            printf("FAIL paint %08X: %d of 4000 differ, mean %.2f worst %.0f, %u passes\n", colour[k], bad,
                   mean, worst, prog.passes);
            fail = 1;
        }
    }
    return fail;
}

int main(int argc, char **argv)
{
    int fail;
    if (argc > 1 && strcmp(argv[1], "-v"))
        return survey(argv[1], argc > 2);
    fail = road() + paint() + random_programs(4000, argc > 1);
    printf("%s\n", fail ? "FAIL" : "PASS");
    return fail;
}
