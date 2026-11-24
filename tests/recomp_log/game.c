/* A title's own code: built with RECOMP_LOG_TU_CAT=3 (RECOMP_LOG_GAME), so
 * its tags that are not the runtime's are game lines. */
#include <stdio.h>

void game_write_lines(void)
{
    fprintf(stderr, "[FZ-LOD] game line\n");
    fprintf(stderr, "  [GPU] runtime tag from game code\n");
}
