/* The internal resolution, for the back ends whose targets have the guest's
 * coordinates and a real size of their own (OpenGL, Direct3D 9).
 *
 * RECOMP_RESOLUTION=<width>x<height> (or just <height>): a target's real size
 * is its guest size times height / 480, the console's line count; at
 * RECOMP_WIDESCREEN=1, where the present stretches the picture to 16:9, times
 * width / 640 across when that is more. Divided by the title's own
 * anti-aliasing on each axis, never below the guest's size. The same rule as
 * the Direct3D 11 back end's (scale_init there). */
#ifndef NV2A_RES_SCALE_H
#define NV2A_RES_SCALE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    float x, y;                         /* real pixels to a guest pixel */
    uint32_t max;                       /* the card's largest texture */
} Nv2aResScale;

/* From the environment; 1 when targets are to be larger than the guest's. */
static __inline int nv2a_res_scale_env(Nv2aResScale *r)
{
    const char *e = getenv("RECOMP_RESOLUTION"), *ws = getenv("RECOMP_WIDESCREEN"), *x;
    long w, h;

    r->x = r->y = 1.0f;
    if (!e || !*e)
        return 0;
    x = strchr(e, 'x');
    w = x ? strtol(e, NULL, 10) : 0;
    h = strtol(x ? x + 1 : e, NULL, 10);
    if (h > 480)
        r->x = r->y = (float)h / 480.0f;
    if (ws && ws[0] == '1' && w > 640 && (float)w / 640.0f > r->x)
        r->x = (float)w / 640.0f;
    return r->x != 1.0f || r->y != 1.0f;
}

/* `v` guest pixels on an axis of scale `scale`, of a surface the title
 * anti-aliases `aa` times on it. */
static __inline uint32_t nv2a_res_len(const Nv2aResScale *r, uint32_t v, float scale, uint32_t aa)
{
    uint32_t n;

    if (aa > 1)
        scale /= (float)aa;
    if (scale <= 1.0f)
        return v;
    n = (uint32_t)((float)v * scale + 0.5f);
    return n > r->max && r->max >= v ? r->max : n;
}

/* Guest coordinate `v` in a target of `guest` pixels that are `real` ones. */
static __inline uint32_t nv2a_res_at(uint32_t v, uint32_t real, uint32_t guest)
{
    return real == guest ? v : (uint32_t)((float)v * (float)real / (float)guest + 0.5f);
}

#endif
