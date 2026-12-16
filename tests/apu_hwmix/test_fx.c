/* The "approximate effects" path's device-independent half (apu_fx.c) on
 * synthetic data, without a sound card or an effects image:
 *   - the loader's command block and what the loader does with X and Y;
 *   - the effect list DirectSound leaves in the scratch, and the code hash
 *     every instance of one program shares;
 *   - the routing of a stock-shaped graph (splitter, two I3DL2 reverbs,
 *     mixers into the 3D bins, crosstalk, meters, voice effects), and every
 *     shape fx refuses;
 *   - the I3DL2 parameters: a forward model of DirectSound's calculation
 *     (CI3DL2Listener::CalculateI3DL2, as apu_fx.h describes it) turns
 *     listener values into state words, and the inverse gets them back;
 *   - the EFX numbers for those listener values;
 *   - the fold of one frame. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "apu_fx.h"

static int s_fail;

#define CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL fx line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); s_fail++; } } while (0)

#define NEAR(a, b, tol) (fabs((double)(a) - (double)(b)) <= (tol))

/* ---- a synthetic scratch ------------------------------------------------ */

#define SCR_WORDS 0x4000u
static uint32_t s_scr[SCR_WORDS];

static int scr_read(void *ctx, uint32_t off, uint32_t *out)
{
    (void)ctx;
    if (off % 4 || off / 4 >= SCR_WORDS)
        return 0;
    *out = s_scr[off / 4];
    return 1;
}

static const ApuFxScratch s_scratch = { NULL, scr_read };

static void put(uint32_t byte_off, uint32_t v)
{
    s_scr[byte_off / 4] = v;
}

static void loader_commands(void)
{
    static uint32_t x[0xC00], y[0x800];
    ApuFxCmd c;
    int n;

    memset(s_scr, 0, sizeof(s_scr));
    for (uint32_t i = 0; i < 0xC00; i++) x[i] = 0xABCDEF;
    for (uint32_t i = 0; i < 0x800; i++) y[i] = 0x123456;
    /* A download: 16 code words, then 8 state words. */
    put(0x800, 0);
    put(0x804, 16);
    put(0x808, 0x818 + 16 * 4);
    put(0x80C, 8);
    put(0x810, 3);
    for (uint32_t i = 0; i < 8; i++)
        put(0x818 + 16 * 4 + i * 4, 0xFF000100u + i);   /* top byte is not DSP data */
    CHECK(apu_fx_read_cmd(&s_scratch, &c) && c.bits == 3 && c.code_words == 16 &&
          c.words == 8, "command block read");
    n = apu_fx_loader_command(&s_scratch, &c, x, 0xC00, y, 0x800);
    CHECK(n == 8, "8 state words loaded, got %d", n);
    CHECK(x[0x7F] == 0xABCDEF, "X below $80 is the loader's own: kept");
    CHECK(x[0x80] == 0x000100 && x[0x87] == 0x000107, "state at X:$80, 24 bits: %06X %06X",
          x[0x80], x[0x87]);
    CHECK(x[0x88] == 0 && x[0xBFF] == 0, "the rest of X cleared");
    CHECK(y[0] == 0 && y[0x7FF] == 0, "Y cleared");

    /* An update (CommitChanges): 2 words at state offset 4. */
    x[0x88] = 0x777777;
    put(0x800, 4);
    put(0x808, 0x2000);
    put(0x80C, 2);
    put(0x2000, 0x00AAAA);
    put(0x2004, 0x00BBBB);
    apu_fx_read_cmd(&s_scratch, &c);
    c.bits = 2;
    n = apu_fx_loader_command(&s_scratch, &c, x, 0xC00, y, 0x800);
    CHECK(n == 2 && x[0x84] == 0xAAAA && x[0x85] == 0xBBBB, "update at X:$84");
    CHECK(x[0x83] == 0x000103 && x[0x86] == 0x000106 && x[0x88] == 0x777777,
          "an update clears nothing");

    /* Out of range: refused, nothing beyond X written. */
    c.dsp_off = 0xB80;
    c.words = 0x100;
    CHECK(apu_fx_loader_command(&s_scratch, &c, x, 0xC00, y, 0x800) < 0, "past X: refused");
}

/* ---- the effect list ---------------------------------------------------- */

#define WIN_X 0xFE830000u
#define WIN_P 0xFE83A000u

static void effect_list(void)
{
    /* The image as a title downloads it: a head that loads the first state
     * (P:$171, two words), then the programs back to back; each ends with a
     * two-word tail that loads the next state, except the last, whose tail
     * is a one-word return. Its length still counts two tail words, so it
     * runs one word past the image (11 words, P:$171-$17B). */
    ApuFxCmd load = { 0, 11, 0, 6, 3 };
    ApuFxImage img;
    char why[200];
    uint32_t desc = 0x818 + (11 + 6) * 4, body[3] = { 0x0AF080, 0x123456, 0x00000C };
    int ok;

    memset(s_scr, 0, sizeof(s_scr));
    put(0x818, 0x65F400);
    put(0x81C, 0x000080);
    /* Two instances of one 5-word program at P:$173 and P:$178. */
    for (uint32_t e = 0; e < 2; e++) {
        uint32_t p = 0x173 + e * 5, at = 0x818 + (p - 0x171) * 4;
        for (uint32_t k = 0; k < 3; k++)
            put(at + k * 4, body[k]);
        put(at + 12, e ? 0x00000C : 0x65F400);
        if (!e)
            put(at + 16, 0x000083);
    }
    put(desc, 2);
    put(desc + 4, 0x1000);
    for (uint32_t e = 0; e < 2; e++) {
        uint32_t ent = desc + 8 + e * 32;
        put(ent + 0, WIN_P + (0x173 + e * 5) * 4);
        put(ent + 4, 5 * 4);
        put(ent + 8, WIN_X + (0x80 + e * 3) * 4);
        put(ent + 12, 3 * 4);
    }
    ok = apu_fx_parse_image(&s_scratch, &load, &img, why, sizeof(why));
    CHECK(ok, "parse (last tail one word short): %s", why);
    CHECK(img.count == 2 && img.fx[0].x == 0x80 && img.fx[1].x == 0x83 &&
          img.fx[0].words == 3 && img.fx[1].code_p == 0x178 && img.fx[1].code_words == 5,
          "layout read");
    CHECK(img.fx[0].hash == apu_fx_hash(body, 3), "hash over the body, tail left out");
    CHECK(img.fx[0].hash == img.fx[1].hash, "two instances, one hash");
    CHECK(img.fx[0].type == APU_FXT_UNKNOWN, "a synthetic program is no known kind");

    /* Known programs by hash and length; a known hash at another length is not. */
    CHECK(apu_fx_type_of(0x6B53EF21u, 1211) == APU_FXT_I3DL2, "reverb");
    CHECK(apu_fx_type_of(0x6F58CECCu, 116) == APU_FXT_XTALK, "crosstalk");
    CHECK(apu_fx_type_of(0x6B53EF21u, 1210) == APU_FXT_UNKNOWN, "length matters");

    /* Broken lists. */
    put(desc, 0);
    CHECK(!apu_fx_parse_image(&s_scratch, &load, &img, why, sizeof(why)), "no effects");
    put(desc, 2);
    put(desc + 8, WIN_P + 0x170 * 4);
    CHECK(!apu_fx_parse_image(&s_scratch, &load, &img, why, sizeof(why)),
          "code before the image");
    put(desc + 8, WIN_P + 0x173 * 4);
    put(desc + 32 + 8, WIN_P + 0x17A * 4);
    CHECK(!apu_fx_parse_image(&s_scratch, &load, &img, why, sizeof(why)),
          "a body past the image's end");
    put(desc + 32 + 8, WIN_P + 0x178 * 4);
    put(desc + 16, 0x01000000);
    CHECK(!apu_fx_parse_image(&s_scratch, &load, &img, why, sizeof(why)),
          "state outside the window: %s", why);
}

/* ---- routing ------------------------------------------------------------ */

static uint32_t s_x[0xC00];
static ApuFxImage s_img;

#define VP(b) (0x1400u + 32u * (b))
#define GP(b) (0x0C00u + 32u * (b))
#define NOWHERE 0x06DFu
#define ONE 0x7FFFFFu

static uint32_t add_fx(ApuFxType t, uint32_t x, uint32_t words)
{
    ApuFxEffect *f = &s_img.fx[s_img.count++];
    memset(f, 0, sizeof(*f));
    f->type = t;
    f->x = x;
    f->words = words;
    return x;
}

static void splitter(uint32_t x, uint32_t in, uint32_t n, const uint32_t *outs, uint32_t gain)
{
    add_fx(APU_FXT_SPLITTER, x, 46);
    s_x[x + 5] = in;
    for (uint32_t j = 0; j < 8; j++) {
        s_x[x + 6 + j] = j < n ? outs[j] : 0x6FF;
        s_x[x + 15 + j] = gain;
    }
    s_x[x + 14] = n;
}

static void reverb(uint32_t x, uint32_t in, uint32_t first_out)
{
    add_fx(APU_FXT_I3DL2, x, 554);
    s_x[x + 5] = in;
    s_x[x + 6] = NOWHERE;
    for (uint32_t j = 0; j < 35; j++)
        s_x[x + 7 + j] = j < 4 ? GP(first_out + j) : 0x71F + 32 * j;
}

static void mixer(uint32_t x, uint32_t a, uint32_t b, uint32_t out)
{
    add_fx(APU_FXT_MIXER, x, 28);
    s_x[x + 5] = a;
    s_x[x + 6] = b;
    s_x[x + 7] = out;
    s_x[x + 8] = ONE;
    s_x[x + 9] = ONE;
}

static void stock_graph(int with_xtalk)
{
    static const uint32_t zero_outs[8] = { NOWHERE, NOWHERE, NOWHERE, NOWHERE,
                                           NOWHERE, NOWHERE, NOWHERE, NOWHERE };
    static const uint32_t send_outs[2] = { GP(11), GP(12) };

    memset(s_x, 0, sizeof(s_x));
    memset(&s_img, 0, sizeof(s_img));
    splitter(0x080, 0x0AFF, 8, zero_outs, 0x3FFED0);
    splitter(0x0AE, VP(10), 2, send_outs, ONE);
    reverb(0x0DC, VP(11), 13);
    reverb(0x306, VP(12), 17);
    add_fx(APU_FXT_METER, 0x530, 35);
    s_x[0x530 + 5] = VP(20);
    for (uint32_t b = 0; b < 4; b++)
        mixer(0x553 + b * 0x1C, VP(13 + b), VP(17 + b), GP(6 + b));
    if (with_xtalk) {
        uint32_t x = add_fx(APU_FXT_XTALK, 0x5E6, 93);
        s_x[x + 5] = VP(6); s_x[x + 6] = VP(7); s_x[x + 7] = VP(8); s_x[x + 8] = VP(9);
        s_x[x + 9] = GP(0); s_x[x + 10] = GP(1); s_x[x + 11] = GP(4); s_x[x + 12] = GP(5);
    }
    for (uint32_t v = 0; v < 4; v++) {
        uint32_t x = add_fx(APU_FXT_VOICE, 0x643 + v * 0x27, 39);
        s_x[x + 5] = VP(27 + v);
        s_x[x + 6] = GP(27 + v);
    }
}

static int route_of(ApuFxRoute *r, char *why, unsigned n)
{
    return apu_fx_route(&s_img, s_x, 0xC00, r, why, n);
}

static void routing(void)
{
    ApuFxRoute r;
    char why[200];
    uint32_t saved;

    CHECK(apu_fx_bin_of(VP(10)) == 10 && apu_fx_bin_of(GP(31)) == 31 &&
          apu_fx_bin_of(NOWHERE) == -1 && apu_fx_bin_of(VP(1) + 3) == -1 &&
          apu_fx_bin_of(0xFF001420u) == 1, "mixbin pointers");

    stock_graph(1);
    CHECK(route_of(&r, why, sizeof(why)), "stock graph: %s", why);
    CHECK(r.reverbs == 2 && r.rv_x[0] == 0x0DC && r.rv_x[1] == 0x306, "both reverbs");
    CHECK(r.src_bin == 10, "the I3DL2 send through the splitter: bin %d", r.src_bin);
    CHECK(NEAR(r.xtalk, APU_FX_XTALK_GAIN, 1e-6), "crosstalk fold");
    CHECK(NEAR(r.rv_gain[0], APU_FX_XTALK_GAIN, 1e-5) && NEAR(r.rv_gain[1], r.rv_gain[0], 1e-7),
          "unit splitter and mixers, then the crosstalk level: %f", r.rv_gain[0]);

    /* A title crossfades the reverbs with the front mixers' gains while it
     * runs (input 0: reverb 0, input 1: reverb 1); they are read again. */
    CHECK(!apu_fx_route_gains(&r, s_x), "the gains the route read: no change");
    s_x[0x553 + 8] = 0x100000u;     /* front left, reverb 0: 0.125 */
    s_x[0x56F + 8] = 0x200000u;     /* front right, reverb 0: 0.25 */
    s_x[0x553 + 9] = 0x400000u;     /* reverb 1: 0.5 both sides */
    s_x[0x56F + 9] = 0x400000u;
    CHECK(apu_fx_route_gains(&r, s_x), "crossfade: a change");
    CHECK(NEAR(r.rv_gain[0], APU_FX_XTALK_GAIN * 0.1875f, 1e-5) &&
          NEAR(r.rv_gain[1], APU_FX_XTALK_GAIN * 0.5f, 1e-5),
          "crossfade gains: %f %f", r.rv_gain[0], r.rv_gain[1]);
    s_x[0x553 + 8] = 0x101000u;     /* well under 0.25 dB */
    CHECK(!apu_fx_route_gains(&r, s_x) && NEAR(r.rv_gain[0], APU_FX_XTALK_GAIN * 0.1875f, 1e-5),
          "a tiny change is not a change");
    s_x[0x553 + 9] = 0xC00000u;     /* a negative gain: -0.5 */
    CHECK(apu_fx_route_gains(&r, s_x) && NEAR(r.rv_gain[1], 0.0f, 1e-5),
          "signed 24-bit gains: %f", r.rv_gain[1]);

    /* Without the crosstalk effect the 3D bins reach no front speaker. */
    stock_graph(0);
    CHECK(!route_of(&r, why, sizeof(why)), "no crosstalk: refused");

    /* A program fx does not know. */
    stock_graph(1);
    s_img.fx[4].type = APU_FXT_UNKNOWN;
    CHECK(!route_of(&r, why, sizeof(why)) && strstr(why, "known"), "unknown effect: %s", why);

    /* A voice effect writing a speaker bin. */
    stock_graph(1);
    s_x[0x643 + 6] = GP(1);
    CHECK(!route_of(&r, why, sizeof(why)), "voice on bin 1: refused");

    /* A mixer adding something other than a reverb into a speaker bin. */
    stock_graph(1);
    s_x[0x553 + 6] = VP(2);
    CHECK(!route_of(&r, why, sizeof(why)), "dry bin mixed into bin 6: refused");

    /* Outputs swapped: left would come out right. */
    stock_graph(1);
    saved = s_x[0x0DC + 7];
    s_x[0x0DC + 7] = s_x[0x0DC + 8];
    s_x[0x0DC + 8] = saved;
    CHECK(!route_of(&r, why, sizeof(why)), "swapped outputs: refused");

    /* The reverbs on different bins. */
    stock_graph(1);
    s_x[0x306 + 5] = VP(13);
    CHECK(!route_of(&r, why, sizeof(why)), "different source bins: refused");

    /* A third reverb. */
    stock_graph(1);
    reverb(0x700, VP(11), 21);
    CHECK(!route_of(&r, why, sizeof(why)), "three reverbs: refused");

    /* One reverb on bin 10 directly, front outputs on 0/1: no splitter, no
     * mixer, no crosstalk needed. */
    memset(s_x, 0, sizeof(s_x));
    memset(&s_img, 0, sizeof(s_img));
    reverb(0x100, VP(10), 0);
    CHECK(route_of(&r, why, sizeof(why)) && r.reverbs == 1 && r.src_bin == 10 &&
          NEAR(r.rv_gain[0], 1.0, 1e-6) && r.xtalk == 0.0f, "direct reverb: %s", why);

    /* A state that runs past X. */
    stock_graph(1);
    s_img.fx[2].x = 0xBF0;
    CHECK(!route_of(&r, why, sizeof(why)), "state past X: refused");
}

/* ---- the I3DL2 parameters ----------------------------------------------- */

typedef struct Listener {
    int room, room_hf;
    double decay, hf_ratio;
    int reflections;
    double reflections_delay;
    int reverb;
    double reverb_delay, diffusion, density;
} Listener;

static double mb_lin(double mb) { return pow(10.0, mb / 2000.0); }

/* A one-pole lowpass whose power gain at f (Hz, rate fs) is 10^(hf/1000)
 * relative to DC: the pole from the quadratic (as Get1PoleLoPass solves it). */
static double pole_for(int hf, double f, double fs)
{
    const double pi = 3.14159265358979323846;
    double g2 = pow(10.0, hf / 1000.0), c = cos(2.0 * pi * f / fs);
    if (hf == 0)
        return 0.0;
    return ((1.0 - c * g2) - sqrt(2.0 * (1.0 - c) * g2 - (1.0 - c * c) * g2 * g2)) / (1.0 - g2);
}

static uint32_t w23(double v) { return (uint32_t)(int32_t)(v * 8388608.0) & 0xFFFFFF; }
static uint32_t round4(uint32_t d) { return (d + 1) & ~3u; }

/* State words for a listener, as DirectSound computes them. */
static void forward(const Listener *l, uint32_t *st)
{
    double size, k, x_lf, x_hf, a, gl;
    uint32_t refl, rev, lfb, cap = 95999;
    int lf, hf;

    memset(st, 0, APU_FX_I3DL2_WORDS * sizeof(*st));
    refl = round4((uint32_t)(l->reflections_delay * 24000.0));
    rev = round4((uint32_t)(l->reverb_delay * 24000.0));
    st[0x46] = 4 * refl;
    st[0x4B] = 4 * (rev + refl);
    st[0x63] = (uint32_t)(mb_lin(l->room + l->reflections) * 0.57 * 65536.0);
    st[0x68] = (uint32_t)(mb_lin(l->room + l->reverb) * 65536.0);
    st[0x62] = (uint32_t)(l->diffusion / 100.0 * 1677721.6);
    a = pole_for(l->room_hf, 5000.0, 48000.0);
    st[0x6B] = w23(a);
    st[0x6C] = w23(1.0 - a);
    size = (l->decay - 1.0) * 5.0 * (2.0 - l->density / 100.0);
    size = size < 1.0 ? 1.0 : size > 60.0 ? 60.0 : size;
    k = size >= 2.5 ? 1.0 : (size - 0.8) / 1.7;
    lfb = (uint32_t)(k * 24000.0);
    st[0x43] = cap;
    st[0x58] = 4 * (round4(lfb) < cap ? round4(lfb) : cap);
    x_lf = lfb / 24000.0 / l->decay * -6000.0;
    x_hf = l->hf_ratio < 1.0 ? x_lf / l->hf_ratio : x_lf;
    lf = (int)x_lf;
    hf = (int)x_hf;
    gl = mb_lin(lf);
    a = pole_for(hf - lf, 5000.0, 24000.0);
    st[0x83] = w23(a);
    st[0x84] = w23((1.0 - a) * gl);
}

static void check_inverse(const Listener *l, const char *name)
{
    uint32_t st[APU_FX_I3DL2_WORDS];
    ApuFxI3dl2 p;
    double dens = l->density;

    forward(l, st);
    apu_fx_i3dl2_from_state(st, &p);
    CHECK(NEAR(p.reflections_mb, l->room + l->reflections, 2.0),
          "%s: reflections %f mB", name, p.reflections_mb);
    CHECK(NEAR(p.reverb_mb, l->room + l->reverb, 2.0), "%s: reverb %f mB", name, p.reverb_mb);
    CHECK(NEAR(p.reflections_delay, l->reflections_delay, 0.0002),
          "%s: reflections delay %f", name, p.reflections_delay);
    CHECK(NEAR(p.reverb_delay, l->reverb_delay, 0.0002),
          "%s: reverb delay %f", name, p.reverb_delay);
    CHECK(NEAR(p.decay_time, l->decay, 0.01 * l->decay), "%s: decay %f", name, p.decay_time);
    CHECK(NEAR(p.decay_hf_ratio, l->hf_ratio < 1.0 ? l->hf_ratio : 1.0, 0.02),
          "%s: HF ratio %f", name, p.decay_hf_ratio);
    CHECK(NEAR(p.room_hf_mb, l->room_hf, 5.0), "%s: room HF %f", name, p.room_hf_mb);
    CHECK(NEAR(p.diffusion, l->diffusion, 0.1), "%s: diffusion %f", name, p.diffusion);
    CHECK(NEAR(p.density, dens, 2.0), "%s: density %f (want %f)", name, p.density, dens);
}

static void i3dl2_parameters(void)
{
    /* The I3DL2 default listener; a small damped room with a low density
     * (the delay still encodes it); a long hall (density at the cap: 100);
     * an HF ratio above 1, which DirectSound caps at 1. */
    static const Listener generic = { -1000, -100, 1.49, 0.83, -2602, 0.007, 200, 0.011, 100, 100 };
    static const Listener small   = { -300, -800, 1.20, 0.50, -1500, 0.020, -500, 0.040, 60, 50 };
    static const Listener hall    = { 0, -300, 7.50, 0.65, -2000, 0.150, 100, 0.090, 100, 100 };
    static const Listener bright  = { -500, 0, 2.00, 1.40, -1000, 0.010, -200, 0.020, 80, 100 };
    uint32_t st[APU_FX_I3DL2_WORDS], h;
    ApuFxI3dl2 p;
    ApuFxEfx e, e2;

    check_inverse(&generic, "generic");
    check_inverse(&small, "small room");
    check_inverse(&hall, "hall");
    check_inverse(&bright, "HF ratio 1.4");

    /* The EFX numbers for the default listener. */
    forward(&generic, st);
    apu_fx_i3dl2_from_state(st, &p);
    apu_fx_efx_from_i3dl2(&p, &e);
    CHECK(NEAR(e.reflections_gain, mb_lin(-3602), 0.0005), "EFX reflections %f", e.reflections_gain);
    CHECK(NEAR(e.late_gain, mb_lin(-800), 0.002), "EFX late %f", e.late_gain);
    CHECK(NEAR(e.gain_hf, mb_lin(-100), 0.002), "EFX gain HF %f", e.gain_hf);
    CHECK(e.gain == 1.0f && NEAR(e.decay_time, 1.49, 0.015) && NEAR(e.decay_hf_ratio, 0.83, 0.02) &&
          NEAR(e.reflections_delay, 0.007, 0.0002) && NEAR(e.late_delay, 0.011, 0.0002) &&
          NEAR(e.diffusion, 1.0, 0.001) && NEAR(e.density, 1.0, 0.001) &&
          e.hf_reference == 5000.0f && !e.decay_hf_limit, "EFX times and shape");

    /* EFX's ranges. */
    p.reflections_mb = 2000.0f;    p.reverb_mb = 3000.0f;
    p.reflections_delay = 0.5f;    p.reverb_delay = 0.2f;
    p.decay_time = 0.05f;          p.room_hf_mb = 100.0f;
    apu_fx_efx_from_i3dl2(&p, &e2);
    CHECK(NEAR(e2.reflections_gain, 3.16, 1e-6) && NEAR(e2.late_gain, 10.0, 1e-6) &&
          NEAR(e2.reflections_delay, 0.3, 1e-6) && NEAR(e2.late_delay, 0.1, 1e-6) &&
          NEAR(e2.decay_time, 0.1, 1e-6) && NEAR(e2.gain_hf, 1.0, 1e-6), "clamped to EFX's ranges");
    p.reflections_mb = -10000.0f;
    apu_fx_efx_from_i3dl2(&p, &e2);
    CHECK(e2.reflections_gain == 0.0f, "-10000 mB is silence");
    CHECK(apu_fx_efx_same(&e, &e) && !apu_fx_efx_same(&e, &e2), "same / different");

    /* The change hash covers what CommitI3DL2Listener writes, nothing else. */
    h = apu_fx_i3dl2_state_hash(st);
    st[0x10] ^= 1;                       /* a mixbin pointer */
    CHECK(apu_fx_i3dl2_state_hash(st) == h, "header not hashed");
    st[0x68] ^= 1;
    CHECK(apu_fx_i3dl2_state_hash(st) != h, "a level is hashed");
}

/* ---- the fold ----------------------------------------------------------- */

static void fold(void)
{
    static float bins[APU_FX_BINS][APU_FX_FRAME];
    float out[2][APU_FX_FRAME], wet[APU_FX_FRAME];
    static float half[APU_FX_BINS][APU_FX_FRAME];
    ApuFxRoute r;
    ApuFxXtalk x;
    double mid = 0.0, side = 0.0;
    float send[APU_FX_FRAME];

    memset(&x, 0, sizeof(x));
    memset(&r, 0, sizeof(r));
    r.src_bin = 10;
    r.xtalk = APU_FX_XTALK_GAIN;
    for (int b = 0; b < APU_FX_BINS; b++)
        for (int i = 0; i < APU_FX_FRAME; i++)
            bins[b][i] = (float)(b + 1) * 0.01f + (float)i * 1e-4f;
    apu_fx_fold(&r, &x, bins, out, wet);
    CHECK(NEAR(out[0][5], bins[0][5] + bins[6][5], 1e-6) && NEAR(out[1][5], bins[1][5] + bins[7][5], 1e-6),
          "3D front bins pass at once at full level");
    CHECK(NEAR(out[0][11], bins[0][11] + bins[6][11] - 0.0585f * bins[7][0], 1e-6),
          "the other side is taken away 11 frames late");
    /* Steady levels: 1 / (1 + g) for a sound in the middle, 1 / (1 - g) for
     * one with its sides opposite, g = 0.0585 / (1 - 0.924). */
    for (int k = 0; k < 2; k++) {
        memset(&x, 0, sizeof(x));
        for (int i = 0; i < APU_FX_FRAME; i++)
            half[6][i] = 0.1f, half[7][i] = k ? -0.1f : 0.1f;
        for (int f = 0; f < 400; f++)
            apu_fx_fold(&r, &x, half, out, send);
        *(k ? &side : &mid) = out[0][APU_FX_FRAME - 1] / 0.1;
    }
    CHECK(NEAR(mid, 1.0 / (1.0 + 0.0585 / 0.076), 2e-3), "bass in the middle: %f", mid);
    CHECK(NEAR(side, 1.0 / (1.0 - 0.0585 / 0.076), 2e-2), "bass at the sides: %f", side);
    CHECK(wet[7] == bins[10][7], "send is the source bin");
    r.src_bin = -1;
    r.xtalk = 0.0f;
    apu_fx_fold(&r, &x, bins, out, wet);
    CHECK(out[0][3] == bins[0][3] && wet[3] == 0.0f, "no crosstalk, no source");
}

int apu_fx_tests(void)
{
    loader_commands();
    effect_list();
    routing();
    i3dl2_parameters();
    fold();
    return s_fail;
}
