/* Every fragment shader, and fixed.vert, is cut down to a state, whatever the state is: to a
 * function of one piece with no constants left to set. That it draws the same is
 * nv2a-vk-shrunk.*. With a folder: writes them there, for spirv-val. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_vk_shrink.h"
#include "nv2a_vk_spirv.h"

static uint32_t s_seed = 1;

static uint32_t any(void)
{
    s_seed = s_seed * 1664525u + 1013904223u;
    return s_seed >> 8 ^ s_seed << 13;
}

/* state.glsl's constants, each of what a title can set. */
static void state(uint32_t *c)
{
    static const uint32_t modes[] = { 0, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 16, 17,
                                      18 };
    uint32_t i;

    memset(c, 0, 52 * sizeof *c);
    c[0] = any() & 1;
    c[1] = 1;
    c[2] = any() % 9 | (any() & 0x11100);
    for (i = 0; i < 4; i++)
        c[3] |= modes[any() % (sizeof modes / sizeof *modes)] << 5 * i;
    c[4] = any() & 0xFF0000;
    c[5] = any() & 0xFFFF;
    c[6] = any() & 0x1D00FEFD;
    c[7] = any() & 1 ? 0x200 + any() % 8 : 0;
    c[8] = any();
    c[9] = any();
    c[10] = any() & 0x777;
    c[11] = any() & 7;
    for (i = 12; i < 44; i++)
        c[i] = any();
    for (i = 0; i < 4; i++) {
        c[44 + i] = any() & 3;
        c[48 + i] = any() & 63;
    }
}

/* fixed.vert's. */
static void fixed_state(uint32_t *c)
{
    uint32_t a, i;

    memset(c, 0, 11 * sizeof *c);
    c[0] = any() & 1;
    c[1] = any() & 0x3FFF;
    c[2] = any() & 0xFFFF;
    c[3] = any() & any() & 0xFFFF;
    c[4] = any() & 0xFFFF;
    c[5] = any() % 16 | any() % 16 << 8 | (any() & 1) << 16;
    c[6] = any() & any() & 0xFFFFFF;
    for (a = 0; a < 16; a++) {
        static const uint8_t types[] = { 0, 1, 2, 4, 5, 6 };

        i = types[any() % sizeof types] | (1 + any() % 4) << 3 | (any() & 64);
        c[7 + a / 4] |= i << a % 4 * 8;
    }
}

int main(int argc, char **argv)
{
#define SHADER(name) { #name, nv2a_vk_##name##_spv, sizeof nv2a_vk_##name##_spv / 4 }
    static const struct { const char *name; const uint32_t *words; size_t n; } shaders[] = {
        SHADER(frag), SHADER(depth_frag), SHADER(cutout_frag), SHADER(each_frag),
        SHADER(each_depth_frag), SHADER(own_fixed), SHADER(w_own_fixed) };
    uint32_t constants[52], i, j, failed = 0;

    for (i = 0; i < sizeof shaders / sizeof *shaders; i++) {
        size_t most = 0;

        for (j = 0; j < 100; j++) {
            size_t n = 0, at;
            uint32_t *made, functions = 0, set = 0;
            int vertex = strstr(shaders[i].name, "fixed") != NULL;

            if (vertex)
                fixed_state(constants);
            else
                state(constants);
            made = nv2a_vk_shrink(shaders[i].words, shaders[i].n, constants, vertex ? 11 : 52, &n);
            for (at = 5; made && at < n; at += made[at] >> 16) {
                uint32_t op = made[at] & 0xFFFF;

                functions += op == 54;
                set += op >= 48 && op <= 52;
                if (!(made[at] >> 16))
                    break;
            }
            if (!made || at != n || functions != 1 || set) {
                printf("%s, state %u: %s\n", shaders[i].name, j, made ? "malformed" : "not made");
                failed++;
            }
            if (made && argc > 1) {
                char path[512];
                FILE *f;

                snprintf(path, sizeof path, "%s/%s-%u.spv", argv[1], shaders[i].name, j);
                f = fopen(path, "wb");
                if (f) {
                    fwrite(made, 4, n, f);
                    fclose(f);
                }
            }
            most = n > most ? n : most;
            free(made);
        }
        printf("%-18s %u words, at most %u\n", shaders[i].name, (unsigned)shaders[i].n,
               (unsigned)most);
    }
    printf("%u failed\n", failed);
    return failed != 0;
}
