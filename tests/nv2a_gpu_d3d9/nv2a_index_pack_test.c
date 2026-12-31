/* nv2a_index_pack16 against one index at a time: every length up to 70, lists
 * that start anywhere, differences at both ends of 16 bits and past them. */
#include <stdio.h>
#include <string.h>
#include "nv2a_index_pack.h"

int main(void)
{
    static const uint32_t first[] = { 0, 1, 32767, 32768, 65535, 70000 };
    uint32_t in[80], n, f, k, at, seed = 1, bad = 0;
    uint16_t out[80];
    int wide;
    for (f = 0; f < 6; f++)
        for (wide = 0; wide < 2; wide++)
            for (at = 0; at < 4; at++)
                for (n = 0; n <= 70; n++) {
                    uint32_t any = 0, got;
                    for (k = 0; k < 80; k++) {
                        uint32_t v = (seed = seed * 1103515245u + 12345u) >> 16;
                        if (k % 7 == 0) v = 65535;
                        if (k % 11 == 0) v = 32768;
                        if (wide && k == at + n / 2) v += 65536;
                        in[k] = first[f] + v;
                    }
                    memset(out, 0xEE, sizeof out);
                    got = nv2a_index_pack16(in + at, n, first[f], out + at);
                    for (k = 0; k < n; k++) {
                        any |= in[at + k] - first[f];
                        bad += out[at + k] != (uint16_t)(in[at + k] - first[f]);
                    }
                    if (!wide) {            /* the same from a 16-bit list, turned over at 16 bits */
                        uint16_t in16[80], low[80];
                        for (k = 0; k < 80; k++)
                            in16[k] = (uint16_t)in[k];
                        memset(low, 0xEE, sizeof low);
                        nv2a_index_lower16(in16 + at, n, first[f], low + at);
                        bad += memcmp(low, out, sizeof low) != 0;
                    }
                    bad += got != any || out[at + n] != 0xEEEE || (at && out[at - 1] != 0xEEEE);
                }
    printf("nv2a_index_pack16: %u wrong\n", bad);
    return bad != 0;
}
