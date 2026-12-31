/*
 * recomp_log.c - the run log's switches (recomp_log.h).
 *
 * Built without recomp_log_gate.h, so the stdio calls here are the real ones.
 */
#include "recomp_log.h"

#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#if defined(_MSC_VER)
#define RL_TLS __declspec(thread)
#else
#define RL_TLS _Thread_local
#endif

static volatile int s_loaded;
static volatile int s_master = 1;
static volatile int s_cat[RECOMP_LOG_CATS] = { 1, 1, 1, 1 };

/* Per thread: the line being written is off, and the last write left that
 * line open (no newline at its end), so the next write continues it. */
static RL_TLS signed char t_quiet;
static RL_TLS signed char t_open;

static int value_on(const char *v)
{
    if (v[0] == '0')
        return 0;
    if ((v[0] == 'o' || v[0] == 'O') && (v[1] == 'f' || v[1] == 'F'))
        return 0;
    return 1;
}

#ifdef _WIN32
/* The settings window's ini (launcher_win32.c): RECOMP_SETTINGS, else
 * recomp_settings.ini beside the executable. */
static void ini_path(char *out, size_t n)
{
    const char *e = getenv("RECOMP_SETTINGS");
    out[0] = 0;
    if (e && *e) {
        strncpy(out, e, n - 1);
        out[n - 1] = 0;
    } else {
        char *slash;
        DWORD k = GetModuleFileNameA(NULL, out, (DWORD)n);
        if (!k || k >= n)
            out[0] = 0;
        else if ((slash = strrchr(out, '\\')) != NULL && (size_t)(slash + 1 - out) + 19 < n)
            strcpy(slash + 1, "recomp_settings.ini");
        else
            out[0] = 0;
    }
}
#endif

/* A switch: the environment, else the choice saved by the settings window
 * (so the lines written before the window, and while it is open, follow
 * the last run's choice), else on. */
static int switch_on(const char *env, const char *ini_key, const char *ini)
{
    const char *e = getenv(env);
    if (e && *e)
        return value_on(e);
#ifdef _WIN32
    if (ini && ini[0]) {
        char v[16];
        if (GetPrivateProfileStringA("graphics", ini_key, "", v, sizeof v, ini) && v[0])
            return value_on(v);
    }
#else
    (void)ini_key;
    (void)ini;
#endif
    return 1;
}

void recomp_log_reload(void)
{
    char ini[520] = "";
#ifdef _WIN32
    ini_path(ini, sizeof ini);
#endif
    s_cat[RECOMP_LOG_SYSTEM] = switch_on("RECOMP_LOG_SYSTEM", "log_system", ini);
    s_cat[RECOMP_LOG_GRAPHICS] = switch_on("RECOMP_LOG_GRAPHICS", "log_graphics", ini);
    s_cat[RECOMP_LOG_AUDIO] = switch_on("RECOMP_LOG_AUDIO", "log_audio", ini);
    s_cat[RECOMP_LOG_GAME] = switch_on("RECOMP_LOG_GAME", "log_game", ini);
    s_master = switch_on("RECOMP_LOG", "log_all", ini);
    s_loaded = 1;
}

int recomp_log_on(int cat)
{
    if (!s_loaded)
        recomp_log_reload();
    if (!s_master)
        return 0;
    if (cat < 0 || cat >= RECOMP_LOG_CATS)
        cat = RECOMP_LOG_SYSTEM;
    return s_cat[cat];
}

/* The runtime's tags by the start of the word: the renderer and the video
 * players, the frame-time collector; the APU, DirectSound and the audio
 * device. Anything else the runtime writes is system. */
static const struct { const char *prefix; unsigned char cat; } k_tags[] = {
    { "GPU", RECOMP_LOG_GRAPHICS },     { "NV2A", RECOMP_LOG_GRAPHICS },
    { "PGRAPH", RECOMP_LOG_GRAPHICS },  { "D3D", RECOMP_LOG_GRAPHICS },
    { "TEX", RECOMP_LOG_GRAPHICS },     { "VSH", RECOMP_LOG_GRAPHICS },
    { "FFP", RECOMP_LOG_GRAPHICS },     { "PB", RECOMP_LOG_GRAPHICS },
    { "SHADER", RECOMP_LOG_GRAPHICS },  { "RC-", RECOMP_LOG_GRAPHICS },
    { "ATTR-", RECOMP_LOG_GRAPHICS },   { "FB", RECOMP_LOG_GRAPHICS },
    { "VIDEO", RECOMP_LOG_GRAPHICS },   { "XRW-PVIDEO", RECOMP_LOG_GRAPHICS },
    { "OVERLAY", RECOMP_LOG_GRAPHICS }, { "SPIKE", RECOMP_LOG_GRAPHICS },
    { "PERF", RECOMP_LOG_GRAPHICS },    { "DIRTY", RECOMP_LOG_GRAPHICS },
    { "APU", RECOMP_LOG_AUDIO },        { "AUDIO", RECOMP_LOG_AUDIO },
    { "XA2", RECOMP_LOG_AUDIO },        { "DSOUND", RECOMP_LOG_AUDIO },
};

int recomp_log_classify(const char *text)
{
    const char *p = text, *tag;
    size_t n = 0, i;

    if (!p)
        return -1;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p != '[')
        return -1;
    tag = ++p;
    while ((p[n] >= 'A' && p[n] <= 'Z') || (p[n] >= '0' && p[n] <= '9') || p[n] == '-' || p[n] == '_')
        n++;
    if (n == 0 || n > 24 || p[n] != ']')
        return -1;
    for (i = 0; i < sizeof k_tags / sizeof k_tags[0]; i++) {
        size_t k = strlen(k_tags[i].prefix);
        if (k <= n && !memcmp(tag, k_tags[i].prefix, k))
            return k_tags[i].cat;
    }
    return -2;
}

/* Whether a write that starts with `text` goes out, and the thread's state
 * for the next one. ends_line: the write ends with a newline (-1: unknown,
 * keep the line open as it was). */
static int line_on(int tu_cat, const char *text, int ends_line)
{
    int on;

    if (!s_loaded)
        recomp_log_reload();
    if (!s_master)
        return 0;
    {
        int c = recomp_log_classify(text);
        if (c == -1 && (t_open || (text && (*text == ' ' || *text == '\t')))) {
            /* No tag: the rest of a line left open, or an indented line
             * under the one before. A tagged write starts a line even when
             * the last one looked open ("%s" with its newline in the
             * argument). */
            on = !t_quiet;
        } else {
            if (c < 0)
                c = tu_cat >= 0 && tu_cat < RECOMP_LOG_CATS ? tu_cat : RECOMP_LOG_SYSTEM;
            on = s_cat[c];
            t_quiet = (signed char)!on;
        }
    }
    if (ends_line >= 0)
        t_open = (signed char)!ends_line;
    return on;
}

/* The run log: stderr, and stdout, which a title's start-up messages use. */
static int is_log(FILE *f)
{
    return f == stderr || f == stdout;
}

static int ends_with_newline(const char *s)
{
    size_t n = s ? strlen(s) : 0;
    return n && s[n - 1] == '\n';
}

/* ---- the queue ---- */

static RecompLogQueue *volatile s_err_q;

#ifdef _WIN32
struct RecompLogQueue {
    CRITICAL_SECTION lock;      /* the ring's counters and bytes; never held over a file write */
    HANDLE wake;                /* auto reset: something was queued */
    FILE *f;
    char *buf;
    size_t size, head, used;    /* head: the oldest byte */
    int writing;
    unsigned long dropped;
};

static DWORD WINAPI queue_thread(LPVOID arg)
{
    RecompLogQueue *q = (RecompLogQueue *)arg;
    static const DWORD chunk = 65536;
    char *out = (char *)malloc(chunk);

    for (;;) {
        size_t n, first;
        EnterCriticalSection(&q->lock);
        n = q->used < chunk ? q->used : chunk;
        first = n < q->size - q->head ? n : q->size - q->head;
        memcpy(out, q->buf + q->head, first);
        memcpy(out + first, q->buf, n - first);
        q->head = (q->head + n) % q->size;
        q->used -= n;
        q->writing = n != 0;
        LeaveCriticalSection(&q->lock);
        if (n) {
            fwrite(out, 1, n, q->f);
            fflush(q->f);
        } else {
            WaitForSingleObject(q->wake, INFINITE);
        }
    }
}

RecompLogQueue *recomp_log_queue_open(FILE *f, size_t bytes)
{
    RecompLogQueue *q = (RecompLogQueue *)calloc(1, sizeof *q);
    HANDLE t;

    if (!f || !q || !(q->buf = (char *)malloc(bytes))) {
        free(q);
        return NULL;
    }
    q->f = f;
    q->size = bytes;
    InitializeCriticalSection(&q->lock);
    q->wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    t = q->wake ? CreateThread(NULL, 0, queue_thread, q, 0, NULL) : NULL;
    if (!t) {
        if (q->wake)
            CloseHandle(q->wake);
        DeleteCriticalSection(&q->lock);
        free(q->buf);
        free(q);
        return NULL;
    }
    CloseHandle(t);
    return q;
}

void recomp_log_queue_write(RecompLogQueue *q, const void *p, size_t n)
{
    int tries;

    if (!q || !n)
        return;
    for (tries = 0; tries < 1000; tries++) {
        size_t at, first;
        EnterCriticalSection(&q->lock);
        if (n <= q->size - q->used) {
            at = (q->head + q->used) % q->size;
            first = n < q->size - at ? n : q->size - at;
            memcpy(q->buf + at, p, first);
            memcpy(q->buf, (const char *)p + first, n - first);
            q->used += n;
            LeaveCriticalSection(&q->lock);
            SetEvent(q->wake);
            return;
        }
        LeaveCriticalSection(&q->lock);
        if (n > q->size)
            break;
        Sleep(1);
    }
    q->dropped++;
}

void recomp_log_queue_flush(RecompLogQueue *q, unsigned ms)
{
    DWORD t0 = GetTickCount();

    while (q) {
        int busy;
        EnterCriticalSection(&q->lock);
        busy = q->used || q->writing;
        LeaveCriticalSection(&q->lock);
        if (!busy || GetTickCount() - t0 >= ms)
            break;
        Sleep(1);
    }
}

void recomp_log_async(void)
{
    const char *e = getenv("RECOMP_LOG_ASYNC");

    if (!s_err_q && !(e && *e == '0')) {
        fflush(stderr);
        s_err_q = recomp_log_queue_open(stderr, 1u << 20);
    }
}
#else
RecompLogQueue *recomp_log_queue_open(FILE *f, size_t bytes) { (void)f; (void)bytes; return NULL; }
void recomp_log_queue_write(RecompLogQueue *q, const void *p, size_t n) { (void)q; (void)p; (void)n; }
void recomp_log_queue_flush(RecompLogQueue *q, unsigned ms) { (void)q; (void)ms; }
void recomp_log_async(void) {}
#endif

void recomp_log_flush(void)
{
    recomp_log_queue_flush(s_err_q, 2000);
}

/* The descriptor under stderr is replaced, not the stream closed and opened
 * again (freopen): the queue's thread and direct writers always find an open
 * stream, and a file that cannot be opened changes nothing. */
int recomp_log_to_file(const char *path, int append)
{
    const char *mode = append ? "a" : "w";
    FILE *f;
    int ok;

#ifdef _WIN32
    if (!path)
        path = "NUL";
#else
    if (!path)
        path = "/dev/null";
#endif
    f = fopen(path, mode);
    if (!f)
        return 0;
    recomp_log_flush();
    fflush(stderr);
#ifdef _WIN32
    /* The stream's lock keeps writers out: _dup2 closes the old descriptor
     * first, and a write that finds it closed ends the process. */
    _lock_file(stderr);
    if (_fileno(stderr) >= 0)
        ok = _dup2(_fileno(f), _fileno(stderr)) == 0;
    else                                /* a window program without a console: no descriptor yet */
        ok = freopen(path, "a", stderr) != NULL;
    if (ok) {
        setvbuf(stderr, NULL, _IONBF, 0);
        SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
    }
    _unlock_file(stderr);
#else
    ok = dup2(fileno(f), fileno(stderr)) >= 0;
    if (ok)
        setvbuf(stderr, NULL, _IONBF, 0);
#endif
    fclose(f);
    return ok;
}

static int put_v(FILE *f, const char *fmt, va_list ap)
{
    RecompLogQueue *q = f == stderr ? s_err_q : NULL;
    char line[2048], *big;
    va_list again;
    int n;

    if (!q)
        return vfprintf(f, fmt, ap);
    va_copy(again, ap);
    n = vsnprintf(line, sizeof line, fmt, ap);
    if (n > 0 && (size_t)n < sizeof line) {
        recomp_log_queue_write(q, line, (size_t)n);
    } else if (n > 0 && (big = (char *)malloc((size_t)n + 1)) != NULL) {
        vsnprintf(big, (size_t)n + 1, fmt, again);
        recomp_log_queue_write(q, big, (size_t)n);
        free(big);
    }
    va_end(again);
    return n;
}

static size_t put_bytes(FILE *f, const void *p, size_t size, size_t n)
{
    RecompLogQueue *q = f == stderr ? s_err_q : NULL;

    if (!q)
        return fwrite(p, size, n, f);
    recomp_log_queue_write(q, p, size * n);
    return n;
}

int recomp_log_vfprintf(int tu_cat, FILE *f, const char *fmt, va_list ap)
{
    if (is_log(f) && !line_on(tu_cat, fmt, ends_with_newline(fmt)))
        return 0;
    return put_v(f, fmt, ap);
}

int recomp_log_fprintf(int tu_cat, FILE *f, const char *fmt, ...)
{
    va_list ap;
    int r;

    if (is_log(f) && !line_on(tu_cat, fmt, ends_with_newline(fmt)))
        return 0;
    va_start(ap, fmt);
    r = put_v(f, fmt, ap);
    va_end(ap);
    return r;
}

int recomp_log_fputs(int tu_cat, const char *s, FILE *f)
{
    if (is_log(f) && !line_on(tu_cat, s, ends_with_newline(s)))
        return 0;
    if (f != stderr)
        return fputs(s, f);
    put_bytes(f, s, 1, strlen(s));
    return 0;
}

int recomp_log_fputc(int tu_cat, int c, FILE *f)
{
    if (is_log(f)) {
        char one[2] = { (char)c, 0 };
        if (!line_on(tu_cat, one, c == '\n'))
            return c;
        if (f == stderr) {
            put_bytes(f, one, 1, 1);
            return c;
        }
    }
    return fputc(c, f);
}

size_t recomp_log_fwrite(int tu_cat, const void *p, size_t size, size_t n, FILE *f)
{
    if (is_log(f)) {
        const char *b = (const char *)p;
        size_t len = size * n, k = len < 31 ? len : 31;
        char head[32];
        if (k)
            memcpy(head, b, k);
        head[k] = 0;
        if (!line_on(tu_cat, head, len ? b[len - 1] == '\n' : -1))
            return n;
    }
    return put_bytes(f, p, size, n);
}

int recomp_log_printf(int tu_cat, const char *fmt, ...)
{
    va_list ap;
    int r;

    if (!line_on(tu_cat, fmt, ends_with_newline(fmt)))
        return 0;
    va_start(ap, fmt);
    r = vprintf(fmt, ap);
    va_end(ap);
    return r;
}

int recomp_log_puts(int tu_cat, const char *s)
{
    if (!line_on(tu_cat, s, 1))
        return 0;
    return puts(s);
}
