/*
 * guest_writes.h over guest_dirty.h: a mark is a moment, the tracker counts each
 * page's writes. So each page has the count last seen, and the mark at which it was.
 */
#include <stdlib.h>
#include "inc/guest_writes.h"
#include "inc/nv2a_backend_services.h"

#define OPEN 0xFFFFFFFFu        /* not watched: later than any mark */
#define HOT  8u                 /* found written so often, halved every COOL frames, */
#define COOL 64u                /* and a page is left alone: it counts as written */

typedef struct {
    uint32_t seen;              /* the page's count + 1; 0: none */
    uint32_t since;             /* the mark from which that holds */
    uint32_t heat;
    uint32_t wrote, wrote_at;   /* the title's own writes last seen, and a mark before them */
} Page;

static Page *s_page;
static size_t s_pages;
static uint32_t s_clock = 1;
static int s_on;

int guest_writes_start(void)
{
    size_t i;

    if (s_on)
        return 1;
    if (!s_page) {
        s_pages = guest_dirty_size() / 4096u;
        s_page = s_pages ? (Page *)calloc(s_pages, sizeof *s_page) : NULL;
        if (!s_page)
            return 0;
    }
    for (i = 0; i < s_pages; i++) {
        s_page[i].seen = 0;
        s_page[i].since = OPEN;
        s_page[i].wrote = guest_dirty_page_wrote(i);
        s_page[i].wrote_at = 0;
    }
    return s_on = 1;
}

void guest_writes_stop(void) { s_on = 0; }

static int pages_of(uint32_t va, uint32_t bytes, size_t *first, size_t *last)
{
    size_t offset;

    return s_on && bytes
        && guest_dirty_page_range((const uint8_t *)xbox_GetMemoryOffset() + va, bytes, first,
                                  last, &offset)
        && *last < s_pages;
}

uint32_t guest_writes_mark(uint32_t va, uint32_t bytes)
{
    size_t page, last, from;
    uint32_t mark = s_clock;

    if (!pages_of(va, bytes, &page, &last))
        return 0;
    for (from = page; from <= last; from++)     /* before this mark, after the older ones */
        if (s_page[from].wrote != guest_dirty_page_wrote(from)) {
            s_page[from].wrote = guest_dirty_page_wrote(from);
            s_page[from].wrote_at = mark = s_clock + 1;
        }
    while (page <= last) {
        for (from = page; page <= last; page++) {
            Page *p = &s_page[page];
            uint32_t now = guest_dirty_page_gen(page) + 1;      /* before the watch */

            if (p->seen == now)
                break;
            if (p->seen)
                p->heat++;
            if (p->heat >= HOT) {
                p->seen = 0;
                p->since = OPEN;
                break;
            }
            p->seen = now;
            p->since = s_clock + 1;
        }
        if (page > from) {
            guest_dirty_watch_pages(from, page - 1);
            mark = s_clock + 1;
        } else {
            page++;
        }
    }
    return s_clock = mark;
}

int guest_writes_since(uint32_t va, uint32_t bytes, uint32_t mark)
{
    size_t page, last;

    if (!mark || !pages_of(va, bytes, &page, &last))
        return 1;
    for (; page <= last; page++)
        if (s_page[page].since > mark || s_page[page].seen != guest_dirty_page_gen(page) + 1)
            return 1;
    return 0;
}

int guest_writes_certain(uint32_t va, uint32_t bytes, uint32_t mark)
{
    size_t page, last;

    if (!mark || !pages_of(va, bytes, &page, &last))
        return 0;
    for (; page <= last; page++) {
        Page *p = &s_page[page];
        uint32_t now = guest_dirty_page_wrote(page);

        if (p->wrote != now) {
            p->wrote = now;
            p->wrote_at = ++s_clock;
        }
        if (p->wrote_at <= mark)
            return 0;
    }
    return 1;
}

void guest_writes_own(uint32_t va, uint32_t bytes)
{
    guest_dirty_touch_own((uint8_t *)xbox_GetMemoryOffset() + va, bytes);
}

void guest_writes_alone(uint32_t va, uint32_t bytes)
{
    size_t page, last;

    if (pages_of(va, bytes, &page, &last))
        guest_dirty_alone(page, last);
}

void guest_writes_frame(void)
{
    static uint32_t frames;
    size_t i;

    if (!s_on || ++frames % COOL)
        return;
    for (i = 0; i < s_pages; i++)
        s_page[i].heat >>= 1;
}
