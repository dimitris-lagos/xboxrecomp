/* How long the copy of an index list lives: from the word that names it to the
 * last draw that reads it, which with RECOMP_PB_PIPELINE=1 is on another
 * thread (nv2a_index_lists.h, nv2a_pb_exec.c list_done).
 *
 * This thread is the title and the executor: it asks for names and sends the
 * words one by one, so nothing waits for the submit thread in between. The back
 * end can be stopped inside a draw. It notes the indices of every draw as it
 * reads them, and each must be what the title had there when it drew.
 *
 * A software method too: one named to nv2a_pb_set_ordered_swmethods keeps its
 * place among the draws and holds nobody up; any other waits for all of them. */
#include "../nv2a_pb_packets/pb_path.c"
#include "guest_dirty.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fflush(stdout); \
                                  TerminateProcess(GetCurrentProcess(), 1); } } while (0)
#define WINDOW  0x400000u
#define VERTS   0x80000u
#define STUCK   10000u                  /* ms after which a wait has failed */

static uint8_t *s_base;
static int s_piped;                     /* the submit thread runs */

/* ---- the title's memory and what it sent -------------------------------- */
typedef struct { uint32_t va, count, sent, name; } List;
static uint16_t *mem_at(const List *l) { return (uint16_t *)(void *)(s_base + l->va); }

static uint32_t s_seed = 99;
static uint32_t below(uint32_t n)
{
    s_seed ^= s_seed << 13; s_seed ^= s_seed >> 17; s_seed ^= s_seed << 5;
    return s_seed % n;
}
static void fill(const List *l)
{
    uint32_t i;
    for (i = 0; i < l->count; i++)
        mem_at(l)[i] = (uint16_t)(7 + below(3000));
}
static uint32_t sum16(const uint16_t *p, uint32_t n)
{
    uint32_t s = n, i;
    for (i = 0; i < n; i++)
        s = mix(s, p[i]);
    return s;
}

/* The draws that must come, in order, and those that came. */
#define DRAWS 65536u
typedef struct { uint32_t sum, form, name, gen, from; } Drawn;
static Drawn s_want[DRAWS], s_got[DRAWS];
static uint32_t s_want_n;
static volatile LONG s_got_n;

static void want(const uint16_t *p, uint32_t n)
{
    CHECK(s_want_n < DRAWS);
    s_want[s_want_n++].sum = sum16(p, n);
}

static uint32_t ask(List *l)
{
    uint32_t name = nv2a_index_list_ask(l->va, l->count);
    if (name) {
        l->sent++;
        l->name = name;
    }
    return name;
}

static void m(uint32_t method, uint32_t v) { nv2a_pb_exec_method(0, method, v); }

/* One draw of the list, by the name asked for, or with its indices. */
static void send_draw(const List *l, uint32_t name)
{
    m(0x17FC, 5);
    if (name) {
        m(NV2A_INDEX_LIST_METHOD, name);
    } else {
        uint32_t i;
        for (i = 0; i + 1 < l->count; i += 2)
            m(0x1800, mem_at(l)[i] | (uint32_t)mem_at(l)[i + 1] << 16);
        if (l->count & 1)
            m(0x1808, mem_at(l)[i]);
    }
    want(mem_at(l), l->count);
    m(0x17FC, 0);
}
static uint32_t draw(List *l)
{
    uint32_t name = ask(l);
    send_draw(l, name);
    return name;
}

static uint32_t uses_done(const List *l)
{
    Nv2aIndexList at;
    CHECK(nv2a_index_list_get(l->name, &at));
    return *at.done;
}
static uint32_t gen_of(const List *l)
{
    Nv2aIndexList at;
    CHECK(nv2a_index_list_get(l->name, &at));
    return at.gen;
}

/* ---- the back ends ------------------------------------------------------- */
static HANDLE s_open;                   /* draws wait here while it is shut */
static volatile LONG s_inside, s_quit_in_draw;

static void b_draw(uint32_t who, const Nv2aGpuDraw *d)
{
    Drawn *g = &s_got[s_got_n];
    uint32_t i, s = d->index_count;

    CHECK(s_got_n < (LONG)DRAWS);
    InterlockedExchange(&s_inside, 1);
    CHECK(WaitForSingleObject(s_open, STUCK) == WAIT_OBJECT_0);
    InterlockedExchange(&s_inside, 0);
    CHECK(!d->indices != !d->indices16 && (d->indices16 || !d->index_list));
    for (i = 0; i < d->index_count; i++)
        s = mix(s, d->indices16 ? d->indices16[i] : d->indices[i]);
    g->sum = s;
    g->form = d->index_list ? PL_IDX_LIST : d->indices16 ? PL_IDX_NARROW : PL_IDX_WIDE;
    g->name = d->index_list;
    g->gen = d->index_gen;
    g->from = who;
    if (InterlockedExchange(&s_quit_in_draw, 0))
        nv2a_gpu_backend_register(NULL);        /* as a device that is lost does */
    InterlockedIncrement(&s_got_n);
}
static void draw_a(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d) { (void)s; b_draw(1, d); }
static void draw_b(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d) { (void)s; b_draw(2, d); }
static void draw_w(const Nv2aGpuSurface *s, const Nv2aGpuDraw *d) { (void)s; CHECK(!d->indices16); b_draw(3, d); }
static void no_clear(const Nv2aGpuSurface *s, const Nv2aRenderState *r, const Nv2aGpuClear *c) { (void)s; (void)r; (void)c; }
static void no_flip(const Nv2aGpuSurface *s) { (void)s; }
static const Nv2aGpuBackend s_a = { no_clear, draw_a, no_flip, NULL, NULL, 1, 1, 1 };
static const Nv2aGpuBackend s_b = { no_clear, draw_b, no_flip, NULL, NULL, 1, 1, 1 };
static const Nv2aGpuBackend s_wide = { no_clear, draw_w, no_flip };

static void shut(void) { ResetEvent(s_open); }
static void lift(void) { SetEvent(s_open); }
static void wait_inside(void)
{
    uint32_t t;
    for (t = 0; !s_inside && t < STUCK; t++)
        Sleep(1);
    CHECK(s_inside);
}

/* Lifts the block a while later, and tells what it saw just before. */
static volatile uint32_t *s_watched;
static volatile LONG s_seen;
static DWORD WINAPI lift_later(LPVOID ms)
{
    Sleep((DWORD)(uintptr_t)ms);
    if (s_watched)
        InterlockedExchange(&s_seen, (LONG)*s_watched);
    lift();
    return 0;
}
static HANDLE lift_in(uint32_t ms)
{
    HANDLE t = CreateThread(NULL, 0, lift_later, (LPVOID)(uintptr_t)ms, 0, NULL);
    CHECK(t);
    return t;
}
static void lifted(HANDLE t)
{
    CHECK(WaitForSingleObject(t, STUCK) == WAIT_OBJECT_0);
    CloseHandle(t);
    s_watched = NULL;
}

/* Everything sent is drawn, and as it was. */
static void drained(void)
{
    static uint32_t checked;
    if (s_piped)
        pl_drain();
    CHECK((uint32_t)s_got_n == s_want_n);
    for (; checked < s_want_n; checked++)
        if (s_got[checked].sum != s_want[checked].sum) {
            printf("draw %u (form %u, name %08X, gen %u):\n", checked, s_got[checked].form, s_got[checked].name,
                   s_got[checked].gen);
            CHECK(!"other indices than the title drew");
        }
}
static const Drawn *last(uint32_t back) { return &s_got[s_got_n - 1 - back]; }
static void named(const List *l, uint32_t back)
{
    CHECK(last(back)->form == PL_IDX_LIST && last(back)->name == l->name);
}

/* The next draw starts from a register file the draws below need. */
static void set_up(void)
{
    m(0x0208, 0x09070128u); m(0x020C, 2560u | 2560u << 16); m(0x0210, 0x200000u);
    m(0x0200, 640u << 16); m(0x0204, 480u << 16);
    m(0x1E94, 2); m(0x1760, 0x1832); m(0x1720, VERTS);
}

/* ---- what is checked ----------------------------------------------------- */
static List A = { 0x01000, 96 }, B = { 0x05000, 120 }, C = { 0x09000, 77 };

static void known(List *l)              /* so that the next ask gives a name */
{
    fill(l);
    CHECK(!draw(l));
    CHECK(draw(l));
}

/* The block: A is read after its memory changed, and no copy is made before. */
static void read_late(void)
{
    uint32_t done, gen, name = A.name;

    drained();
    CHECK(draw(&B));                    /* B is the look-up in hand */
    drained();
    CHECK(uses_done(&A) == A.sent);
    done = uses_done(&A);
    gen = gen_of(&A);
    if (s_piped)
        shut();
    CHECK(draw(&A) == name);
    if (s_piped)
        wait_inside();
    CHECK(draw(&B) && draw(&B));
    if (s_piped) {
        Sleep(20);
        CHECK(uses_done(&A) == done);   /* the draw behind it does not count it before */
        mem_at(&A)[5] ^= 0x55;
        CHECK(!ask(&A) && !ask(&A));
        send_draw(&A, 0);               /* the new content, as indices */
        lift();
    } else {
        CHECK(uses_done(&A) == done + 1);
        mem_at(&A)[5] ^= 0x55;
    }
    drained();
    CHECK(uses_done(&A) == done + 1);
    CHECK(draw(&A) && A.name != name && gen_of(&A) != gen);
    drained();
    named(&A, 0);
    CHECK(last(0)->gen == gen_of(&A));
}

/* One count for each look-up, at the next one, whatever became of it. */
static void counts(void)
{
    uint32_t a, b, n;

    CHECK(draw(&C));
    drained();
    a = uses_done(&A), b = uses_done(&B);
    CHECK(a == A.sent && b == B.sent && uses_done(&C) == C.sent - 1);

    CHECK(draw(&A) && draw(&A));                        /* twice */
    drained();
    CHECK(uses_done(&A) == a + 1);
    CHECK(draw(&B));
    drained();
    CHECK(uses_done(&A) == a + 2 && uses_done(&B) == b);

    m(0x17FC, 0); m(0x17FC, 0);                         /* ended again: nothing new */
    drained();
    CHECK(uses_done(&B) == b);

    n = s_want_n;                                       /* no such list */
    m(0x17FC, 5); m(NV2A_INDEX_LIST_METHOD, B.name ^ 0x7F000u); m(0x17FC, 0);
    m(0x17FC, 5); m(NV2A_INDEX_LIST_METHOD, 0); m(0x17FC, 0);
    drained();
    CHECK(s_want_n == n && uses_done(&B) == b);

    CHECK(ask(&A)); m(NV2A_INDEX_LIST_METHOD, A.name);  /* no batch is open: looked up only */
    CHECK(ask(&C)); m(NV2A_INDEX_LIST_METHOD, C.name);
    CHECK(ask(&A)); m(NV2A_INDEX_LIST_METHOD, A.name);
    drained();
    CHECK(uses_done(&B) == b + 1 && uses_done(&A) == a + 3 && uses_done(&C) == C.sent);

    m(0x020C, 0);                                       /* no surface: the batch is refused */
    CHECK(ask(&B)); m(0x17FC, 5); m(NV2A_INDEX_LIST_METHOD, B.name); m(0x17FC, 0);
    m(0x020C, 2560u | 2560u << 16);
    m(0x0130, 0);                                       /* a flip takes along what waits */
    drained();
    CHECK(uses_done(&A) == A.sent && uses_done(&B) == b + 1);

    /* two lists in one batch, then one with an index behind it: indices, and all count */
    {
        uint16_t all[512];
        CHECK(ask(&A) && ask(&B));
        m(0x17FC, 5); m(NV2A_INDEX_LIST_METHOD, A.name); m(NV2A_INDEX_LIST_METHOD, B.name);
        memcpy(all, mem_at(&A), A.count * 2u);
        memcpy(all + A.count, mem_at(&B), B.count * 2u);
        want(all, A.count + B.count);
        m(0x17FC, 0);
        CHECK(ask(&A));
        m(0x17FC, 5); m(NV2A_INDEX_LIST_METHOD, A.name); m(0x1808, 9);
        all[A.count] = 9;
        want(all, A.count + 1);
        m(0x17FC, 0);
        drained();
        CHECK(last(1)->form == PL_IDX_NARROW && last(0)->form == PL_IDX_WIDE);
    }
    CHECK(draw(&C));
    drained();
    CHECK(uses_done(&A) == A.sent && uses_done(&B) == B.sent);
}

/* Any order of draws, writes and flips. */
static void mixture(uint32_t rounds)
{
    static List l[40];
    uint32_t i, k;

    for (k = 0; k < 40 && !l[k].count; k++) {
        l[k].va = 0x10000u + k * 0x700u;
        l[k].count = 16 + below(800);
        fill(&l[k]);
    }
    for (i = 0; i < rounds; i++) {
        k = below(40);
        draw(&l[k]);
        if (!below(400))
            mem_at(&l[k])[below(l[k].count)] ^= 1;
        if (!below(50))
            m(0x0130, 0);
        if (!below(500))
            drained();
    }
    CHECK(draw(&C) && draw(&C));
    drained();
    for (k = 0; k < 40; k++) {
        Nv2aIndexList at;                               /* one given up has no name any more */
        if (l[k].name && nv2a_index_list_get(l[k].name, &at))
            CHECK(*at.done == l[k].sent);
    }
}

/* The ring is full of draws while the back end stands: the executor waits,
 * and counts nothing itself. Then the records go round the ring's end. */
static void full_ring(void)
{
    List big = { 0x80000, 65536 };
    const LONG64 waits = s_pl_waits_full;
    uint32_t i, a;
    HANDLE t;

    fill(&big);
    CHECK(draw(&B));
    drained();
    a = uses_done(&A);
    shut();
    CHECK(draw(&A));
    wait_inside();
    { Nv2aIndexList at; CHECK(nv2a_index_list_get(A.name, &at)); s_watched = at.done; }
    t = lift_in(700);
    for (i = 0; i < 700; i++) {                         /* 256 KB each */
        send_draw(&big, 0);
        CHECK(draw(i & 1 ? &A : &B));
    }
    lifted(t);
    CHECK(s_pl_waits_full > waits && (uint32_t)s_seen == a);
    CHECK(s_pl_wr > PL_RING_BYTES);
    CHECK(draw(&C));
    drained();
    CHECK(uses_done(&A) == A.sent && uses_done(&B) == B.sent);
}

/* The back end changes under the executor. */
static void changes(void)
{
    uint32_t n, na, nb, a;
    HANDLE t;

    /* An open batch that is one list, and then a back end for wide indices.
     * Without the submit thread it changes at once, so only between batches. */
    CHECK(ask(&A) && ask(&B));
    m(0x17FC, 5); m(NV2A_INDEX_LIST_METHOD, A.name);
    want(mem_at(&A), A.count);
    if (!s_piped)
        m(0x17FC, 0);
    nv2a_gpu_backend_register(&s_wide);
    m(0x17FC, 0);
    drained();
    CHECK(last(0)->from == (s_piped ? 3u : 1u) && !nv2a_index_list_ask(A.va, A.count));
    m(0x17FC, 5); m(NV2A_INDEX_LIST_METHOD, B.name);    /* named before the change */
    want(mem_at(&B), B.count);
    m(0x17FC, 0);
    drained();
    CHECK(last(0)->from == 3 && uses_done(&A) == A.sent);

    /* Back, with draws waiting: each goes to the one it was made for. */
    nv2a_gpu_backend_register(&s_a);
    send_draw(&A, 0);
    CHECK(draw(&A) && draw(&B));
    drained();
    CHECK(last(0)->from == 1);
    named(&B, 0);
    if (s_piped)
        shut();
    n = s_want_n;
    CHECK(draw(&A) && draw(&B) && draw(&A));
    nv2a_gpu_backend_register(NULL);                    /* the newest wish counts */
    nv2a_gpu_backend_register(&s_b);
    t = lift_in(100);
    CHECK(draw(&C) && draw(&C));
    lifted(t);
    drained();
    CHECK(s_got[n].from == 1 && s_got[n + 1].from == 1 && s_got[n + 2].from == 1);
    CHECK(s_got[n + 3].from == 2 && s_got[n + 4].from == 2);
    CHECK(uses_done(&A) == A.sent && uses_done(&B) == B.sent);

    /* It takes itself out inside a draw, with others behind it. */
    if (s_piped)
        shut();
    s_quit_in_draw = 1;
    CHECK(draw(&A));
    if (s_piped) {
        CHECK(draw(&B) && draw(&A));
        t = lift_in(100);
        lifted(t);
        pl_drain();
    }
    drained();
    n = s_want_n;
    na = ask(&A), nb = ask(&B);
    m(0x17FC, 5); if (na) m(NV2A_INDEX_LIST_METHOD, na); m(0x17FC, 0);  /* drawn by the CPU */
    if (nb) m(NV2A_INDEX_LIST_METHOD, nb);
    drained();
    CHECK(s_want_n == n && !nv2a_gpu_backend_current() && !ask(&A));
    m(0x0130, 0);
    a = A.sent;
    CHECK(uses_done(&A) == (nb ? a : a - 1) && uses_done(&B) == (nb ? B.sent - 1 : B.sent));

    nv2a_gpu_backend_register(&s_a);
    send_draw(&A, 0);
    CHECK(draw(&A) && draw(&B));
    drained();
    CHECK(uses_done(&A) == A.sent);
}

/* Software methods behind a draw that hangs in the back end. */
static void methods(void)
{
    const LONG me = (LONG)GetCurrentThreadId();
    const uint32_t ordered = 8u | 3u << 5, other = 7u | 3u << 5;
    LONG n = s_raised;
    HANDLE t;

    nv2a_pb_set_ordered_swmethods(1u << 8);
    if (s_piped) {
        shut();
        CHECK(draw(&A));
        wait_inside();
        m(0x0100, ordered);             /* back at once: the draw is still inside */
        CHECK(draw(&B) && s_inside && s_raised == n);
        lift();
        drained();
        CHECK(s_raised == n + 1 && s_raised_by != me);
        shut();
    } else {
        CHECK(draw(&A));
        m(0x0100, ordered);             /* nothing to keep a place in */
        CHECK(s_raised == n + 1 && s_raised_by == me);
    }
    CHECK(draw(&A));
    s_watched = (volatile uint32_t *)&s_raised;
    t = lift_in(100);
    m(0x0100, other);
    if (s_piped)
        CHECK((uint32_t)s_got_n == s_want_n);
    CHECK(s_raised == n + 2 && s_raised_by == me);
    lifted(t);
    CHECK(!s_piped || s_seen == n + 1);

    nv2a_pb_set_ordered_swmethods(0);   /* as a title that names none */
    m(0x0100, ordered);
    CHECK(s_raised == n + 3 && s_raised_by == me);
    drained();
}

/* The end: no back end, taken up, and nothing is under way any more. */
static void the_end(void)
{
    if (s_piped)
        shut();
    CHECK(draw(&A) && draw(&B) && draw(&A) && draw(&C));
    nv2a_gpu_backend_register(NULL);
    if (s_piped) {
        HANDLE t = lift_in(100);
        m(0x1D94, 0xF0);                                /* any draw, clear or flip */
        lifted(t);
        CHECK(!s_pl_retired && (uint64_t)s_pl_rd_pub == s_pl_wr);
    } else {
        m(0x1D94, 0xF0);
    }
    CHECK(!nv2a_gpu_backend_current() && (uint32_t)s_got_n == s_want_n);
    CHECK(uses_done(&A) == A.sent && uses_done(&B) == B.sent && uses_done(&C) == C.sent - 1);
    drained();
}

int main(int argc, char **argv)
{
    const char *how = argc > 1 ? argv[1] : "piped";
    uint32_t get = 0;
    PbpHost host;
    Nv2aIndexListStats st;

    s_piped = !strcmp(how, "piped") || !strcmp(how, "alt");
    _putenv("RECOMP_PB_EXEC=1");
    _putenv("RECOMP_PB_WALK=dma");
    _putenv(!s_piped ? "RECOMP_PB_PIPELINE=0" : how[0] == 'a' ? "RECOMP_PB_PIPELINE=alt" : "RECOMP_PB_PIPELINE=1");
    s_open = CreateEventW(NULL, TRUE, TRUE, NULL);
    s_base = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)1 << 32, MEM_RESERVE, PAGE_READWRITE);
    CHECK(s_open && s_base && VirtualAlloc(s_base, WINDOW, MEM_COMMIT, PAGE_READWRITE)
          && VirtualAlloc(s_base + 0x80000000u, WINDOW, MEM_COMMIT, PAGE_READWRITE));
    CHECK(guest_dirty_init(s_base, WINDOW, NULL, 0));
    memset(&host, 0, sizeof host);
    host.base = s_base;
    host.contig_size = host.contig_used = WINDOW;
    host.user_get = &get;
    pbp_set(&host);
    if (!strcmp(how, "failed"))         /* the ring stands, the thread does not */
        CHECK((s_pl_ring = (uint8_t *)malloc(64)) != NULL);
    nv2a_gpu_backend_register(&s_a);
    CHECK(s_pl_running == s_piped);
    set_up();
    known(&A); known(&B); known(&C);

    if (how[0] == 'a') {                /* it switches every two seconds, at a flip */
        uint64_t until = GetTickCount64() + 9000;
        uint32_t turns = 0, was = 1;
        while (GetTickCount64() < until) {
            mixture(500);
            Sleep(100);
            turns += (uint32_t)pl_active() != was;
            was = (uint32_t)pl_active();
        }
        CHECK(turns >= 3);
        printf("ok alt: %u turns", turns);
    } else {
        read_late();
        counts();
        mixture(20000);
        if (s_piped)
            full_ring();
        methods();
        changes();
        the_end();
        printf("ok %s", how);
    }
    nv2a_index_list_stats(&st);
    printf(": %u draws, %u asks, %u by name, %u copies, %u given up\n", s_want_n, st.asks, st.sent, st.copied,
           st.given_up);
    CHECK(st.sent > st.asks / 2);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 0);   /* the submit thread has no end */
    return 0;
}
