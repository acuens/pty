/* apty_wasm.c - the parser and the screen as a WebAssembly module with no import: a small heap on
 * memory.grow, and a flat interface of numbers and pointers into the exported memory. A row is
 * cols apty_cell records of four little-endian uint32 (cp, fg, bg, attrs | link_id << 16), read
 * in place with a Uint32Array. Built only for wasm32 (./build.sh wasm). */
#include "apty_internal.h"

#if defined(__wasm__)

extern unsigned char __heap_base;

/* ------------------------------------------------------------------ heap: first fit, coalescing */

typedef struct blk {
    size_t size; /* the whole block, this header included, a multiple of 16 */
    struct blk *next;
    size_t pad[2];
} blk;

static blk *free_list;
static uintptr_t brk_now, brk_end;

static void *grow(size_t n)
{
    uintptr_t p;
    if (!brk_now) {
        brk_now = ((uintptr_t)&__heap_base + 15u) & ~(uintptr_t)15u;
        brk_end = (uintptr_t)__builtin_wasm_memory_size(0) * 65536u;
    }
    if (brk_end - brk_now < n) {
        size_t pages = (n - (brk_end - brk_now) + 65535u) / 65536u;
        if (__builtin_wasm_memory_grow(0, pages) == (size_t)-1) return 0;
        brk_end += pages * 65536u;
    }
    p = brk_now;
    brk_now += n;
    return (void *)p;
}

void *apty__sys_alloc(size_t n)
{
    blk **pp, *b;
    size_t total;
    if (n > ((size_t)-1) / 2) return 0;
    total = (n + sizeof(blk) + 15u) & ~(size_t)15u;
    for (pp = &free_list; *pp; pp = &(*pp)->next) {
        b = *pp;
        if (b->size < total) continue;
        if (b->size - total >= 64u) { /* split: the tail stays free */
            blk *rest = (blk *)(void *)((unsigned char *)b + total);
            rest->size = b->size - total;
            rest->next = b->next;
            *pp = rest;
            b->size = total;
        } else {
            *pp = b->next;
        }
        return b + 1;
    }
    b = (blk *)grow(total);
    if (!b) return 0;
    b->size = total;
    return b + 1;
}

void apty__sys_free(void *p)
{
    blk *b = (blk *)p - 1, *prev = 0, *cur = free_list;
    while (cur && cur < b) {
        prev = cur;
        cur = cur->next;
    }
    b->next = cur;
    if (prev) prev->next = b;
    else free_list = b;
    if (cur && (unsigned char *)b + b->size == (unsigned char *)cur) {
        b->size += cur->size;
        b->next = cur->next;
    }
    if (prev && (unsigned char *)prev + prev->size == (unsigned char *)b) {
        prev->size += b->size;
        prev->next = b->next;
    }
}

/* ------------------------------------------------------------------ the interface */

typedef struct wscreen {
    apty_screen *s;
    uint32_t rlen;
    char reply[1024];
} wscreen;

static void on_reply(void *user, const char *d, size_t n)
{
    wscreen *w = (wscreen *)user;
    while (n-- && w->rlen < sizeof w->reply) w->reply[w->rlen++] = *d++;
}

const char *apty_wasm_version(void) { return APTY_VERSION; }
void *apty_wasm_alloc(uint32_t n) { return apty__alloc(n); }
void apty_wasm_free(void *p) { apty__free(p); }

/* scrollback 0: none */
wscreen *apty_wasm_screen_new(uint32_t cols, uint32_t rows, uint32_t scrollback)
{
    apty_screen_opts o;
    wscreen *w;
    if (cols > 0xFFFFu || rows > 0xFFFFu) return 0;
    w = (wscreen *)apty__alloc(sizeof *w);
    if (!w) return 0;
    APTY_MEMSET(&o, 0, sizeof o);
    o.cols = (uint16_t)cols;
    o.rows = (uint16_t)rows;
    o.scrollback = scrollback;
    o.flags = scrollback ? 0u : APTY_SCREEN_NO_SCROLLBACK;
    o.reply = on_reply;
    o.user = w;
    w->rlen = 0;
    if (apty_screen_new(&o, &w->s) != APTY_OK) {
        apty__free(w);
        return 0;
    }
    return w;
}

void apty_wasm_screen_free(wscreen *w)
{
    if (!w) return;
    apty_screen_free(w->s);
    apty__free(w);
}

int32_t apty_wasm_feed(wscreen *w, const uint8_t *data, uint32_t len)
{
    if (!w) return APTY_ERR_ARG;
    apty_screen_feed(w->s, data, len);
    return APTY_OK;
}

int32_t apty_wasm_resize(wscreen *w, uint32_t cols, uint32_t rows)
{
    if (!w || cols > 0xFFFFu || rows > 0xFFFFu) return APTY_ERR_ARG;
    return apty_screen_resize(w->s, (uint16_t)cols, (uint16_t)rows);
}

uint32_t apty_wasm_cols(const wscreen *w) { return w ? apty_screen_cols(w->s) : 0; }
uint32_t apty_wasm_rows(const wscreen *w) { return w ? apty_screen_rows(w->s) : 0; }

uint32_t apty_wasm_cursor_x(const wscreen *w)
{
    apty_cursor c;
    if (!w) return 0;
    apty_screen_cursor(w->s, &c);
    return c.x;
}

uint32_t apty_wasm_cursor_y(const wscreen *w)
{
    apty_cursor c;
    if (!w) return 0;
    apty_screen_cursor(w->s, &c);
    return c.y;
}

uint32_t apty_wasm_modes(const wscreen *w) { return w ? apty_screen_modes(w->s) : 0; }
const char *apty_wasm_title(const wscreen *w) { return w ? apty_screen_title(w->s) : ""; }
const apty_cell *apty_wasm_row_ptr(const wscreen *w, uint32_t row) { return w && row <= 0xFFFFu ? apty_screen_row(w->s, (uint16_t)row) : 0; }
uint32_t apty_wasm_row_dirty(const wscreen *w, uint32_t row) { return w && row <= 0xFFFFu ? (uint32_t)apty_screen_is_dirty(w->s, (uint16_t)row) : 0; }

void apty_wasm_clear_dirty(wscreen *w)
{
    if (w) apty_screen_clear_dirty(w->s);
}

/* the screen's text as UTF-8: copies up to cap bytes into buf, returns the whole length */
uint32_t apty_wasm_dump_text(const wscreen *w, char *buf, uint32_t cap)
{
    char *t = 0;
    size_t n = 0;
    if (!w || apty_screen_dump_text(w->s, 0, &t, &n) != APTY_OK) return 0;
    if (buf) APTY_MEMCPY(buf, t, n < cap ? n : cap);
    apty__free(t);
    return (uint32_t)n;
}

/* the answers the screen owes the program (DSR, DA1, ...): moves up to cap bytes into buf; with
 * cap 0, how many are waiting */
uint32_t apty_wasm_take_reply(wscreen *w, char *buf, uint32_t cap)
{
    uint32_t n;
    if (!w) return 0;
    if (!cap || !buf) return w->rlen;
    n = w->rlen < cap ? w->rlen : cap;
    APTY_MEMCPY(buf, w->reply, n);
    APTY_MEMMOVE(w->reply, w->reply + n, w->rlen - n);
    w->rlen -= n;
    return n;
}

#else
typedef int apty__wasm_unused;
#endif
