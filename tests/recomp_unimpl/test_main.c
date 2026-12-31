/*
 * recomp_unimpl(): the report of an untranslated instruction a title reached.
 *
 * The lifter leaves RECOMP_UNIMPL(text, va) where it has no translation, and
 * the instruction is a no-op. One such instruction (wbinvd) sat on a path a
 * title ran constantly. The function used to stop after 50 lines in all, so
 * the first busy site spent the report before another site was reached, and
 * it read RECOMP_UNIMPL_TRAP from the environment on every hit. It reports per
 * address now: when the site is first reached, and again at 10, 100, 1000 ...
 * hits with the count.
 *
 * Checked, with the template's own function:
 *   - one site hit 1000 times prints 4 lines, at 1, 10, 100 and 1000 hits, and
 *     only the later ones carry a count;
 *   - a second site still prints after the first has been busy;
 *   - past 64 distinct sites nothing more is listed, and that is said once;
 *   - RECOMP_UNIMPL_TRAP=1 names the site and aborts at the first hit (the
 *     "trap" mode, whose output the CTest property matches).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#if defined(_WIN32)
#include <crtdbg.h>
#endif

/* What recomp_manual.c declares extern and the runtime would define. */
volatile uint32_t g_icall_trace[16];
volatile uint32_t g_icall_trace_idx;
volatile uint64_t g_icall_count;
uint32_t g_eax;
ptrdiff_t g_xbox_mem_offset;

void recomp_unimpl(const char *text, uint32_t va);

static int failures;
static const char *g_log = "recomp_unimpl_stderr.log";

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* The captured stderr, NUL-terminated, in a static buffer. */
static const char *captured(void)
{
    static char buf[1 << 16];
    FILE *f;
    size_t n = 0;

    fflush(stderr);
    f = fopen(g_log, "rb");
    if (f) { n = fread(buf, 1, sizeof buf - 1, f); fclose(f); }
    buf[n] = '\0';
    return buf;
}

static int count(const char *s)
{
    const char *b = captured(), *p;
    int c = 0;

    for (p = b; (p = strstr(p, s)) != NULL; p += strlen(s))
        c++;
    return c;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "default";
    char detail[120];
    uint32_t i;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("mode %s\n", mode);

    if (strcmp(mode, "trap") == 0) {
#if defined(_WIN32)
        /* No crash-report dialog or dump for the abort this mode ends in. */
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
#if defined(_WIN32)
        _putenv_s("RECOMP_UNIMPL_TRAP", "1");
#else
        setenv("RECOMP_UNIMPL_TRAP", "1", 1);
#endif
        recomp_unimpl("daa", 0x00012340u);
        printf("the trap did not stop the run\n");
        return 1;
    }

    if (!freopen(g_log, "w", stderr))
        return 2;

    for (i = 1; i <= 1000; i++)
        recomp_unimpl("wbinvd", 0x00001000u);
    snprintf(detail, sizeof detail, "%d lines", count("at 0x00001000"));
    check(count("at 0x00001000") == 4,
          "one site, 1000 hits: a line at 1, 10, 100 and 1000", detail);
    check(strstr(captured(), "`wbinvd` at 0x00001000 (a no-op;") != NULL,
          "the first line has no count", NULL);
    check(strstr(captured(), "at 0x00001000, 10 times") != NULL
          && strstr(captured(), "at 0x00001000, 100 times") != NULL
          && strstr(captured(), "at 0x00001000, 1000 times") != NULL,
          "the later lines carry the count", NULL);

    recomp_unimpl("daa", 0x00002000u);
    check(count("`daa` at 0x00002000") == 1,
          "another site still prints after the first was busy", NULL);

    /* 100 more sites, one hit each, against the 64 the table holds: 62 fit
     * beside the two above. */
    for (i = 0; i < 100; i++)
        recomp_unimpl("cli", 0x00003000u + i * 4u);
    snprintf(detail, sizeof detail, "%d lines", count("`cli`"));
    check(count("`cli`") == 62, "sites past the table are not listed", detail);
    check(count("more than 64 distinct sites") == 1,
          "and that is said once", NULL);

    printf("\n%d failure(s)\n", failures);
    fclose(stderr);
    remove(g_log);
    return failures ? 1 : 0;
}
