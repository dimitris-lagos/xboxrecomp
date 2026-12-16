/* recomp_log: the run log's switches (src/platform/recomp_log.h).
 *
 *   recomp_log_test <case> <file>
 *
 * Each case sends stderr to <file>, sets the switches, writes lines through
 * the gated stdio calls, then reads the file back and checks which lines
 * reached it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_log.h"

void game_write_lines(void);

static int s_fail;

static char s_msgs[2048];

/* Failures are kept and printed at the end, with the switches on again:
 * stdout is gated too. */
#define CHECK(c) do { if (!(c)) { size_t n_ = strlen(s_msgs); \
    snprintf(s_msgs + n_, sizeof s_msgs - n_, "FAIL line %d: %s\n", __LINE__, #c); \
    s_fail = 1; } } while (0)

static void set(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value)
        setenv(name, value, 1);
    else
        unsetenv(name);
#endif
}

static void all_on(void)
{
    set("RECOMP_LOG", NULL);
    set("RECOMP_LOG_GRAPHICS", NULL);
    set("RECOMP_LOG_AUDIO", NULL);
    set("RECOMP_LOG_SYSTEM", NULL);
    set("RECOMP_LOG_GAME", NULL);
    recomp_log_reload();
}

static char s_text[1 << 19];

/* stderr back to nothing, then the file's text into s_text. */
static const char *read_back(const char *path)
{
    FILE *f;
    size_t n;
    fflush(stderr);
#ifdef _WIN32
    freopen("NUL", "w", stderr);
#else
    freopen("/dev/null", "w", stderr);
#endif
    f = fopen(path, "rb");
    if (!f)
        return "";
    n = fread(s_text, 1, sizeof s_text - 1, f);
    fclose(f);
    s_text[n] = 0;
    return s_text;
}

static int has(const char *text, const char *needle)
{
    return strstr(text, needle) != NULL;
}

int main(int argc, char **argv)
{
    const char *c, *path, *t;

    if (argc < 3) {
        printf("usage: recomp_log_test <case> <file>\n");
        return 2;
    }
    c = argv[1];
    path = argv[2];
    all_on();
    if (!freopen(path, "w", stderr)) {
        printf("cannot open %s\n", path);
        return 2;
    }

    if (!strcmp(c, "tags")) {
        CHECK(recomp_log_classify("  [APU-GP] levels") == RECOMP_LOG_AUDIO);
        CHECK(recomp_log_classify("[AUDIO-HOST] wav") == RECOMP_LOG_AUDIO);
        CHECK(recomp_log_classify("[XA2] underrun") == RECOMP_LOG_AUDIO);
        CHECK(recomp_log_classify("  [NV2A-D3D11] x") == RECOMP_LOG_GRAPHICS);
        CHECK(recomp_log_classify("[GPUFRAME] flip") == RECOMP_LOG_GRAPHICS);
        CHECK(recomp_log_classify("[SPIKE-DRAW] x") == RECOMP_LOG_GRAPHICS);
        CHECK(recomp_log_classify("[PERF] 60 fps") == RECOMP_LOG_GRAPHICS);
        CHECK(recomp_log_classify("[TEXPACK] x") == RECOMP_LOG_GRAPHICS);
        CHECK(recomp_log_classify("[FBWIN] window") == RECOMP_LOG_GRAPHICS);
        CHECK(recomp_log_classify("[KERNEL] summary") == -2);   /* another tag: system */
        CHECK(recomp_log_classify("[FZ-LOD] x") == -2);
        CHECK(recomp_log_classify("[PAD] x") == -2);             /* not PB */
        CHECK(recomp_log_classify("Mirror 13: FAILED") == -1);
        CHECK(recomp_log_classify("    0x0110 x9882930") == -1);
        CHECK(recomp_log_classify("[%s] x") == -1);              /* not a tag */
        CHECK(recomp_log_classify("[a] x") == -1);
        read_back(path);
    } else if (!strcmp(c, "all_on")) {
        fprintf(stderr, "  [APU-GP] audio\n");
        fprintf(stderr, "  [GPU] graphics\n");
        fprintf(stderr, "  [KERNEL] system\n");
        fprintf(stderr, "plain line\n");
        t = read_back(path);
        CHECK(has(t, "[APU-GP] audio") && has(t, "[GPU] graphics"));
        CHECK(has(t, "[KERNEL] system") && has(t, "plain line"));
    } else if (!strcmp(c, "category")) {
        /* Audio off: its lines and what follows them as theirs go; the
         * others stay. */
        set("RECOMP_LOG_AUDIO", "0");
        recomp_log_reload();
        CHECK(!recomp_log_on(RECOMP_LOG_AUDIO) && recomp_log_on(RECOMP_LOG_GRAPHICS));
        fprintf(stderr, "  [APU-GP] levels %d\n", 1);
        fprintf(stderr, "    indented under the audio line\n");
        fprintf(stderr, "[APU] started ");
        fprintf(stderr, "and finished\n");
        fprintf(stderr, "[XA2] open");
        fputc('\n', stderr);
        fputs("[AUDIO-HOST] by fputs\n", stderr);
        fwrite("[APU] by fwrite\n", 1, 16, stderr);
        fprintf(stderr, "  [GPU] kept\n");
        fprintf(stderr, "    indented under the graphics line\n");
        fprintf(stderr, "plain system line\n");
        t = read_back(path);
        CHECK(!has(t, "APU") && !has(t, "under the audio") && !has(t, "finished"));
        CHECK(!has(t, "XA2") && !has(t, "AUDIO-HOST"));
        CHECK(has(t, "[GPU] kept") && has(t, "under the graphics line"));
        CHECK(has(t, "plain system line"));
        CHECK(t[0] == ' ');                 /* no stray newline from the fputc */
    } else if (!strcmp(c, "master")) {
        set("RECOMP_LOG", "0");
        recomp_log_reload();
        fprintf(stderr, "  [GPU] graphics\n");
        fprintf(stderr, "plain line\n");
        fputs("fputs line\n", stderr);
        fputc('x', stderr);
        fwrite("fwrite\n", 1, 7, stderr);
        CHECK(printf("start-up message\n") == 0);   /* stdout too */
        CHECK(puts("puts message") == 0);
        CHECK(fprintf(stdout, "[GPU] to stdout\n") == 0);
        t = read_back(path);
        CHECK(t[0] == 0);
    } else if (!strcmp(c, "continuation")) {
        /* A "%s" line with its newline in the argument leaves the format
         * looking open; the tagged line after it is still judged on its
         * own tag. */
        set("RECOMP_LOG_GRAPHICS", "0");
        recomp_log_reload();
        fprintf(stderr, "%s", "[KERNEL] by %s\n");
        fprintf(stderr, "  [GPU] dropped\n");
        fprintf(stderr, "%s", "after the dropped line\n");
        fprintf(stderr, "  [APU] audio kept\n");
        t = read_back(path);
        CHECK(has(t, "[KERNEL] by %s") && !has(t, "  [GPU] dropped") && has(t, "audio kept"));
        CHECK(has(t, "after the dropped line"));    /* unindented, untagged: system */
    } else if (!strcmp(c, "reload")) {
        /* The settings window sets the switches after lines were written:
         * recomp_log_reload takes them. */
        fprintf(stderr, "[APU] before\n");
        set("RECOMP_LOG_AUDIO", "off");
        recomp_log_reload();
        fprintf(stderr, "[APU] after\n");
        t = read_back(path);
        CHECK(has(t, "[APU] before") && !has(t, "[APU] after"));
    } else if (!strcmp(c, "streams")) {
        /* Other streams are never gated. */
        char other[600];
        FILE *f;
        snprintf(other, sizeof other, "%s.other", path);
        set("RECOMP_LOG", "0");
        recomp_log_reload();
        f = fopen(other, "w");
        CHECK(f != NULL);
        if (f) {
            fprintf(f, "[GPU] to a file\n");
            fputs("[APU] fputs\n", f);
            fputc('!', f);
            fwrite("[KERNEL] fwrite\n", 1, 16, f);
            fclose(f);
        }
        read_back(path);
        f = fopen(other, "rb");
        if (f) {
            size_t n = fread(s_text, 1, sizeof s_text - 1, f);
            s_text[n] = 0;
            fclose(f);
        }
        CHECK(has(s_text, "[GPU] to a file") && has(s_text, "[APU] fputs"));
        CHECK(has(s_text, "!") && has(s_text, "[KERNEL] fwrite"));
        remove(other);
    } else if (!strcmp(c, "game")) {
        /* The title's own tags are game lines; the runtime's tags in its
         * code keep their categories. */
        set("RECOMP_LOG_GAME", "0");
        recomp_log_reload();
        game_write_lines();
        fprintf(stderr, "[FZ-LOD] from the runtime is system\n");
        t = read_back(path);
        CHECK(!has(t, "game line") && has(t, "runtime tag from game code"));
        CHECK(has(t, "from the runtime is system"));
    } else if (!strcmp(c, "ini")) {
#ifdef _WIN32
        /* Without the environment, the settings window's saved choices;
         * the environment wins over them. */
        char ini[600];
        FILE *f;
        snprintf(ini, sizeof ini, "%s.ini", path);
        f = fopen(ini, "w");
        CHECK(f != NULL);
        if (f) {
            fputs("[graphics]\nlog_audio=off\nlog_game=off\n", f);
            fclose(f);
        }
        set("RECOMP_SETTINGS", ini);
        recomp_log_reload();
        CHECK(!recomp_log_on(RECOMP_LOG_AUDIO) && !recomp_log_on(RECOMP_LOG_GAME));
        CHECK(recomp_log_on(RECOMP_LOG_GRAPHICS) && recomp_log_on(RECOMP_LOG_SYSTEM));
        set("RECOMP_LOG_AUDIO", "1");
        recomp_log_reload();
        CHECK(recomp_log_on(RECOMP_LOG_AUDIO) && !recomp_log_on(RECOMP_LOG_GAME));
        f = fopen(ini, "w");
        if (f) {
            fputs("[graphics]\nlog_all=off\n", f);
            fclose(f);
        }
        set("RECOMP_LOG_AUDIO", NULL);
        recomp_log_reload();
        CHECK(!recomp_log_on(RECOMP_LOG_SYSTEM) && !recomp_log_on(RECOMP_LOG_AUDIO));
        set("RECOMP_SETTINGS", NULL);
        remove(ini);
#endif
        read_back(path);
    } else if (!strcmp(c, "async")) {
        /* Through the queue: everything arrives, whole and in order. */
        int i;
        char want[40];
        recomp_log_async();
        for (i = 0; i < 20000; i++)
            fprintf(stderr, "[GPU] line %d\n", i);
        fputs("[APU] puts\n", stderr);
        fwrite("[APU] write\n", 1, 12, stderr);
        fprintf(stderr, "[GPU] %03000d end\n", 7);      /* longer than the line buffer */
        recomp_log_flush();
        t = read_back(path);
        {
            /* the text stream wrote CR LF on Windows */
            char *d = s_text;
            const char *at = t, *p;
            for (p = s_text; *p; p++)
                if (*p != '\r')
                    *d++ = *p;
            *d = 0;
            for (i = 0; i < 20000 && at; i++) {
                snprintf(want, sizeof want, "[GPU] line %d\n", i);
                if (strncmp(at, want, strlen(want)))
                    break;
                at += strlen(want);
            }
            CHECK(i == 20000);
            CHECK(at && !strncmp(at, "[APU] puts\n[APU] write\n[GPU] 000", 32));
        }
        CHECK(has(t, "0007 end"));
    } else {
        printf("unknown case %s\n", c);
        return 2;
    }
    all_on();
    fputs(s_msgs, stdout);
    printf("%s %s\n", c, s_fail ? "FAILED" : "ok");
    return s_fail;
}
