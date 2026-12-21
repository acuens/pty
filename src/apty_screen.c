/* apty_screen.c - an xterm-compatible virtual screen on the parser of apty_vt.c. Rows are pointers
 * into one block allocated with the geometry: scrolling moves pointers, and a row that leaves the
 * top of the main screen swaps buffers with the oldest scrollback row, so nothing is copied or
 * allocated while bytes are fed. Freestanding. */
#include "apty_internal.h"

#define LEAD APTY_ATTR_WIDE_LEAD
#define TRAIL APTY_ATTR_WIDE_TRAIL
#define WIDE (APTY_ATTR_WIDE_LEAD | APTY_ATTR_WIDE_TRAIL)
#define NLINKS APTY_SCREEN_LINKS
#define LINK_MAX 512
#define TEXT_MAX 1024

typedef struct saved_cursor {
    uint16_t x, y;
    uint8_t valid, wrap, origin, gl, cs[2];
    apty_cell pen;
} saved_cursor;

struct apty_screen {
    uint16_t cols, rows;
    uint32_t sb_cap, sb_count, sb_head;
    apty_cell **line;       /* the active grid: main_line or alt_line */
    apty_cell **main_line, **alt_line, **sb;
    uint32_t *rgen;
    uint8_t *dirty, *tabs;
    void *block;            /* the one allocation behind the arrays above */
    uint32_t gen;
    uint16_t x, y, top, bot; /* cursor; scrolling region, inclusive */
    uint8_t wrap;           /* DECAWM: the next character goes to the next row first */
    uint8_t gl, cs[2];      /* GL is G0 or G1; each 'B' (ASCII) or '0' (DEC special graphics) */
    uint8_t cursor_style;
    uint32_t modes;
    uint32_t last_cp;       /* for REP */
    apty_cell pen;
    saved_cursor save_main, save_alt;
    apty_reply_fn reply;
    apty_osc_fn osc;
    apty_bell_fn bell;
    void *user;
    uint16_t link_next;
    uint32_t link_ref[NLINKS]; /* cells of the screens and the live scrollback holding each link */
    uint32_t link_cells;       /* all of them: 0 keeps the printing paths free of link work */
    char title[TEXT_MAX], cwd[TEXT_MAX];
    char links[NLINKS][LINK_MAX];
    apty__parser parser;
};

/* DEC special graphics, 0x5F..0x7E */
static const uint16_t dec_graphics[32] = {
    0x0020, 0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C,
    0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534, 0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7};

/* ------------------------------------------------------------------ geometry */

typedef struct geom {
    void *block;
    apty_cell **main_line, **alt_line, **sb;
    uint32_t *rgen;
    uint8_t *dirty, *tabs;
} geom;

static int geom_alloc(geom *g, unsigned cols, unsigned rows, uint32_t sb_cap)
{
    uint64_t nptr = (uint64_t)rows * 2u + sb_cap, ncell = nptr * cols;
    uint64_t bytes = nptr * sizeof(apty_cell *) + (uint64_t)rows * 4u + ncell * sizeof(apty_cell) + rows + cols;
    unsigned char *b;
    apty_cell *pool;
    uint64_t i;
    if (bytes > (uint64_t)(SIZE_MAX / 2)) return APTY_ERR_LIMIT;
    b = (unsigned char *)apty__alloc((size_t)bytes);
    if (!b) return APTY_ERR_NOMEM;
    g->block = b;
    g->main_line = (apty_cell **)(void *)b;
    g->alt_line = g->main_line + rows;
    g->sb = g->alt_line + rows;
    g->rgen = (uint32_t *)(void *)(g->sb + sb_cap);
    pool = (apty_cell *)(void *)(g->rgen + rows);
    g->dirty = (uint8_t *)(void *)(pool + ncell);
    g->tabs = g->dirty + rows;
    APTY_MEMSET(pool, 0, (size_t)(ncell * sizeof(apty_cell)));
    for (i = 0; i < rows; i++) {
        g->main_line[i] = pool + i * cols;
        g->alt_line[i] = pool + (rows + i) * cols;
        g->rgen[i] = 0;
        g->dirty[i] = 1;
    }
    for (i = 0; i < sb_cap; i++) g->sb[i] = pool + (2u * rows + i) * cols;
    return APTY_OK;
}

/* ------------------------------------------------------------------ cells and rows */

static void mark(apty_screen *s, unsigned y)
{
    s->dirty[y] = 1;
    s->rgen[y] = ++s->gen;
}

static void mark_all(apty_screen *s)
{
    unsigned y;
    for (y = 0; y < s->rows; y++) mark(s, y);
}

static apty_cell blank(const apty_screen *s)
{
    apty_cell c;
    c.cp = 0;
    c.fg = 0;
    c.bg = s->pen.bg;
    c.attrs = 0;
    c.link_id = 0;
    return c;
}

static void fill(apty_cell *c, unsigned n, apty_cell v)
{
    while (n--) *c++ = v;
}

/* OSC 8 link counts: cells about to be overwritten or dropped give theirs back (a blank holds none) */
static void unref(apty_screen *s, const apty_cell *c, unsigned n)
{
    if (!s->link_cells) return;
    for (; n--; c++)
        if (c->link_id) {
            s->link_ref[c->link_id - 1u]--;
            s->link_cells--;
        }
}

/* n cells about to be overwritten with link id (0 none); the printing paths call it only when a
 * link is about (link_cells or the pen's) */
static void relink(apty_screen *s, const apty_cell *c, unsigned n, unsigned id)
{
    unref(s, c, n);
    if (id) {
        s->link_ref[id - 1u] += n;
        s->link_cells += n;
    }
}

/* writes one cell of a live row, keeping the link counts */
static void put_cell(apty_screen *s, apty_cell *dst, apty_cell v)
{
    if (s->link_cells | v.link_id) relink(s, dst, 1, v.link_id);
    *dst = v;
}

/* erases cells a..b of row y (b < cols); a wide character cut in half loses its other half too */
static void erase(apty_screen *s, unsigned y, unsigned a, unsigned b)
{
    apty_cell *r = s->line[y], v = blank(s);
    if (a > 0 && (r[a].attrs & TRAIL)) put_cell(s, &r[a - 1], v);
    if (b + 1u < s->cols && (r[b].attrs & LEAD)) put_cell(s, &r[b + 1], v);
    unref(s, r + a, b - a + 1u);
    fill(r + a, b - a + 1u, v);
    mark(s, y);
}

static void erase_rows(apty_screen *s, unsigned from, unsigned to)
{
    unsigned y;
    for (y = from; y < to; y++) erase(s, y, 0, s->cols - 1u);
}

/* after cells moved sideways: a lead without its trail, or a trail without its lead, becomes blank */
static void fix_row(apty_screen *s, unsigned y)
{
    apty_cell *r = s->line[y];
    unsigned i;
    for (i = 0; i < s->cols; i++) {
        if (r[i].attrs & LEAD) {
            if (i + 1u < s->cols && (r[i + 1].attrs & TRAIL)) {
                i++;
                continue;
            }
        } else if (!(r[i].attrs & TRAIL)) {
            continue;
        }
        r[i].cp = 0;
        r[i].attrs = (uint16_t)(r[i].attrs & ~WIDE);
    }
    mark(s, y);
}

static void scroll_up(apty_screen *s, unsigned top, unsigned bot, unsigned n, int to_sb)
{
    apty_cell v = blank(s);
    unsigned k, y;
    if (n > bot - top + 1u) n = bot - top + 1u;
    for (k = 0; k < n; k++) {
        apty_cell *gone = s->line[top];
        if (to_sb && top == 0 && s->sb_cap && s->line == s->main_line) {
            uint32_t slot;
            apty_cell *spare;
            if (s->sb_count < s->sb_cap) {
                slot = (s->sb_head + s->sb_count) % s->sb_cap;
                s->sb_count++;
            } else {
                slot = s->sb_head;
                s->sb_head = (s->sb_head + 1u) % s->sb_cap;
            }
            spare = s->sb[slot];
            s->sb[slot] = gone;
            gone = spare;
        }
        APTY_MEMMOVE(&s->line[top], &s->line[top + 1], (bot - top) * sizeof s->line[0]);
        s->line[bot] = gone;
        unref(s, gone, s->cols); /* the evicted scrollback row, or the row scrolled away; an unused row holds no link */
        fill(gone, s->cols, v);
    }
    for (y = top; y <= bot; y++) mark(s, y);
}

static void scroll_down(apty_screen *s, unsigned top, unsigned bot, unsigned n)
{
    apty_cell v = blank(s);
    unsigned k, y;
    if (n > bot - top + 1u) n = bot - top + 1u;
    for (k = 0; k < n; k++) {
        apty_cell *last = s->line[bot];
        APTY_MEMMOVE(&s->line[top + 1], &s->line[top], (bot - top) * sizeof s->line[0]);
        s->line[top] = last;
        unref(s, last, s->cols);
        fill(last, s->cols, v);
    }
    for (y = top; y <= bot; y++) mark(s, y);
}

static void linefeed(apty_screen *s)
{
    s->wrap = 0;
    if (s->y == s->bot) scroll_up(s, s->top, s->bot, 1, 1);
    else if (s->y + 1u < s->rows) s->y++;
}

static void reverse_index(apty_screen *s)
{
    s->wrap = 0;
    if (s->y == s->top) scroll_down(s, s->top, s->bot, 1);
    else if (s->y > 0) s->y--;
}

static void tab_forward(apty_screen *s)
{
    unsigned x = s->x;
    s->wrap = 0;
    while (x + 1u < s->cols) {
        x++;
        if (s->tabs[x]) break;
    }
    s->x = (uint16_t)x;
}

static void tab_back(apty_screen *s)
{
    unsigned x = s->x;
    s->wrap = 0;
    while (x > 0) {
        x--;
        if (s->tabs[x]) break;
    }
    s->x = (uint16_t)x;
}

static void tabs_default(apty_screen *s, unsigned from)
{
    unsigned i;
    for (i = from; i < s->cols; i++) s->tabs[i] = (uint8_t)(i % 8u == 0 && i > 0);
}

static void insert_cells(apty_screen *s, unsigned n)
{
    apty_cell *r = s->line[s->y];
    unsigned x = s->x;
    if (n > s->cols - x) n = s->cols - x;
    unref(s, r + s->cols - n, n); /* pushed off the right edge */
    APTY_MEMMOVE(r + x + n, r + x, (s->cols - x - n) * sizeof *r);
    fill(r + x, n, blank(s));
    fix_row(s, s->y);
}

static void delete_cells(apty_screen *s, unsigned n)
{
    apty_cell *r = s->line[s->y];
    unsigned x = s->x;
    if (n > s->cols - x) n = s->cols - x;
    unref(s, r + x, n);
    APTY_MEMMOVE(r + x, r + x + n, (s->cols - x - n) * sizeof *r);
    fill(r + s->cols - n, n, blank(s));
    fix_row(s, s->y);
}

/* ------------------------------------------------------------------ printing */

static void wrap_now(apty_screen *s)
{
    s->wrap = 0;
    if (s->modes & APTY_MODE_AUTOWRAP) {
        s->x = 0;
        linefeed(s);
    }
}

static void put(apty_screen *s, uint32_t cp)
{
    apty_cell *r, c;
    unsigned x, w;
    int cw;
    if (cp >= 0x5Fu && cp <= 0x7Eu && s->cs[s->gl] == '0') cp = dec_graphics[cp - 0x5Fu];
    cw = apty_wcwidth(cp);
    if (cw == 0) return; /* combining marks and format characters are not kept */
    w = (unsigned)cw;
    if (w == 2 && s->cols < 2) return;
    if (s->wrap) wrap_now(s);
    if (w == 2 && s->x + 1u >= s->cols) {
        if (s->modes & APTY_MODE_AUTOWRAP) {
            erase(s, s->y, s->x, s->x);
            s->x = 0;
            linefeed(s);
        } else {
            s->x = (uint16_t)(s->cols - 2u);
        }
    }
    if (s->modes & APTY_MODE_INSERT) insert_cells(s, w);
    x = s->x;
    r = s->line[s->y];
    if (x > 0 && (r[x].attrs & TRAIL)) put_cell(s, &r[x - 1], blank(s));
    if (x + w < s->cols && (r[x + w - 1u].attrs & LEAD)) put_cell(s, &r[x + w], blank(s));
    c = s->pen;
    c.cp = cp;
    if (s->link_cells | c.link_id) relink(s, r + x, w, c.link_id);
    if (w == 2) {
        c.attrs = (uint16_t)(s->pen.attrs | LEAD);
        r[x] = c;
        c.cp = 0;
        c.attrs = (uint16_t)(s->pen.attrs | TRAIL);
        r[x + 1] = c;
    } else {
        r[x] = c;
    }
    s->last_cp = cp;
    mark(s, s->y);
    if (x + w >= s->cols) {
        s->x = (uint16_t)(s->cols - 1u);
        if (s->modes & APTY_MODE_AUTOWRAP) s->wrap = 1;
    } else {
        s->x = (uint16_t)(x + w);
    }
}

static void sc_print(void *ctx, uint32_t cp) { put((apty_screen *)ctx, cp); }

/* the hot path: a run of printable ASCII */
static void sc_print_ascii(void *ctx, const uint8_t *str, size_t n)
{
    apty_screen *s = (apty_screen *)ctx;
    if (s->cs[s->gl] != 'B' || (s->modes & APTY_MODE_INSERT)) {
        while (n--) put(s, *str++);
        return;
    }
    while (n > 0) {
        apty_cell *r, c = s->pen;
        unsigned x, k, i;
        if (s->wrap) wrap_now(s);
        x = s->x;
        k = s->cols - x;
        if (k > n) k = (unsigned)n;
        r = s->line[s->y];
        if (x > 0 && (r[x].attrs & TRAIL)) put_cell(s, &r[x - 1], blank(s));
        if (x + k < s->cols && (r[x + k - 1u].attrs & LEAD)) put_cell(s, &r[x + k], blank(s));
        if (s->link_cells | c.link_id) relink(s, r + x, k, c.link_id);
        for (i = 0; i < k; i++) {
            c.cp = str[i];
            r[x + i] = c;
        }
        str += k;
        n -= k;
        if (x + k >= s->cols) {
            s->x = (uint16_t)(s->cols - 1u);
            if (s->modes & APTY_MODE_AUTOWRAP) {
                s->wrap = 1;
            } else if (n > 0) { /* no wrapping: the rest overwrites the last column, the last one stays */
                r[s->cols - 1u].cp = str[n - 1u];
                str += n;
                n = 0;
            }
        } else {
            s->x = (uint16_t)(x + k);
        }
        s->last_cp = str[-1];
        mark(s, s->y);
    }
}

/* ------------------------------------------------------------------ replies */

static size_t fmt_u(char *o, unsigned v)
{
    char t[10];
    size_t n = 0, i;
    do {
        t[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    for (i = 0; i < n; i++) o[i] = t[n - 1 - i];
    return n;
}

/* ESC [ pre a ; b post (b < 0: left out), the whole reply in one call */
static void reply2(apty_screen *s, const char *pre, unsigned a, int b, const char *post)
{
    char buf[48];
    size_t n = 2, k = apty__strlen(pre), m = apty__strlen(post);
    if (!s->reply) return;
    buf[0] = 0x1B;
    buf[1] = '[';
    APTY_MEMCPY(buf + n, pre, k);
    n += k;
    n += fmt_u(buf + n, a);
    if (b >= 0) {
        buf[n++] = ';';
        n += fmt_u(buf + n, (unsigned)b);
    }
    APTY_MEMCPY(buf + n, post, m);
    n += m;
    s->reply(s->user, buf, n);
}

static void reply_str(apty_screen *s, const char *str)
{
    if (s->reply) s->reply(s->user, str, apty__strlen(str));
}

/* ------------------------------------------------------------------ cursor */

static void home(apty_screen *s)
{
    s->x = 0;
    s->y = (s->modes & APTY_MODE_ORIGIN) ? s->top : 0;
    s->wrap = 0;
}

static unsigned clampu(int32_t v, unsigned lo, unsigned hi)
{
    if (v < (int32_t)lo) return lo;
    if (v > (int32_t)hi) return hi;
    return (unsigned)v;
}

static void move_to(apty_screen *s, int32_t row, int32_t col) /* 1-based, origin mode applied */
{
    if (row < 1) row = 1;
    if (col < 1) col = 1;
    if (s->modes & APTY_MODE_ORIGIN) s->y = (uint16_t)clampu(row - 1 + s->top, s->top, s->bot);
    else s->y = (uint16_t)clampu(row - 1, 0, s->rows - 1u);
    s->x = (uint16_t)clampu(col - 1, 0, s->cols - 1u);
    s->wrap = 0;
}

static saved_cursor *save_slot(apty_screen *s) { return s->line == s->alt_line ? &s->save_alt : &s->save_main; }

static void save_cursor(apty_screen *s)
{
    saved_cursor *c = save_slot(s);
    c->x = s->x;
    c->y = s->y;
    c->wrap = s->wrap;
    c->origin = (uint8_t)((s->modes & APTY_MODE_ORIGIN) != 0);
    c->gl = s->gl;
    c->cs[0] = s->cs[0];
    c->cs[1] = s->cs[1];
    c->pen = s->pen;
    c->valid = 1;
}

static void restore_cursor(apty_screen *s)
{
    saved_cursor *c = save_slot(s);
    if (!c->valid) {
        APTY_MEMSET(&s->pen, 0, sizeof s->pen);
        s->modes &= ~APTY_MODE_ORIGIN;
        s->gl = 0;
        s->cs[0] = s->cs[1] = 'B';
        s->x = s->y = 0;
        s->wrap = 0;
        return;
    }
    s->x = (uint16_t)(c->x < s->cols ? c->x : s->cols - 1u);
    s->y = (uint16_t)(c->y < s->rows ? c->y : s->rows - 1u);
    s->wrap = (uint8_t)(c->wrap && s->x == s->cols - 1u);
    if (c->origin) s->modes |= APTY_MODE_ORIGIN;
    else s->modes &= ~APTY_MODE_ORIGIN;
    s->gl = c->gl;
    s->cs[0] = c->cs[0];
    s->cs[1] = c->cs[1];
    s->pen = c->pen;
}

/* ------------------------------------------------------------------ screens and modes */

static void enter_alt(apty_screen *s, int clear)
{
    if (s->line != s->alt_line) {
        s->line = s->alt_line;
        s->modes |= APTY_MODE_ALT_SCREEN;
        mark_all(s);
    }
    if (clear) erase_rows(s, 0, s->rows);
}

static void leave_alt(apty_screen *s, int clear)
{
    if (s->line != s->alt_line) return;
    if (clear) erase_rows(s, 0, s->rows);
    s->line = s->main_line;
    s->modes &= ~APTY_MODE_ALT_SCREEN;
    mark_all(s);
}

static void soft_reset(apty_screen *s)
{
    s->modes = (s->modes & APTY_MODE_ALT_SCREEN) | APTY_MODE_AUTOWRAP | APTY_MODE_CURSOR_VISIBLE;
    APTY_MEMSET(&s->pen, 0, sizeof s->pen);
    s->top = 0;
    s->bot = (uint16_t)(s->rows - 1u);
    s->gl = 0;
    s->cs[0] = s->cs[1] = 'B';
    s->wrap = 0;
    s->save_main.valid = s->save_alt.valid = 0;
}

static void full_reset(apty_screen *s)
{
    leave_alt(s, 1);
    soft_reset(s);
    s->modes = APTY_MODE_AUTOWRAP | APTY_MODE_CURSOR_VISIBLE;
    s->cursor_style = 0;
    s->x = s->y = 0;
    s->last_cp = 0;
    s->title[0] = s->cwd[0] = 0;
    tabs_default(s, 0);
    erase_rows(s, 0, s->rows);
}

static uint32_t dec_mode_bit(int32_t m)
{
    switch (m) {
    case 1: return APTY_MODE_CURSOR_KEYS;
    case 5: return APTY_MODE_REVERSE;
    case 6: return APTY_MODE_ORIGIN;
    case 7: return APTY_MODE_AUTOWRAP;
    case 9: return APTY_MODE_MOUSE_X10;
    case 12: return APTY_MODE_CURSOR_BLINK;
    case 25: return APTY_MODE_CURSOR_VISIBLE;
    case 47: case 1047: case 1049: return APTY_MODE_ALT_SCREEN;
    case 1000: return APTY_MODE_MOUSE_NORMAL;
    case 1002: return APTY_MODE_MOUSE_BUTTON;
    case 1003: return APTY_MODE_MOUSE_ANY;
    case 1004: return APTY_MODE_FOCUS;
    case 1006: return APTY_MODE_MOUSE_SGR;
    case 2004: return APTY_MODE_BRACKETED_PASTE;
    case 2026: return APTY_MODE_SYNC_OUTPUT;
    default: return 0;
    }
}

static void set_dec(apty_screen *s, int32_t m, int on)
{
    uint32_t bit = dec_mode_bit(m);
    switch (m) {
    case 47:
        if (on) enter_alt(s, 0);
        else leave_alt(s, 0);
        return;
    case 1047:
        if (on) enter_alt(s, 0);
        else leave_alt(s, 1);
        return;
    case 1048:
        if (on) save_cursor(s);
        else restore_cursor(s);
        return;
    case 1049:
        if (on) {
            if (s->line != s->alt_line) save_cursor(s);
            enter_alt(s, 1);
        } else if (s->line == s->alt_line) {
            leave_alt(s, 0);
            restore_cursor(s);
        }
        return;
    default:
        break;
    }
    if (!bit) return;
    if (on) s->modes |= bit;
    else s->modes &= ~bit;
    if (m == 6) home(s);
    if (m == 7 && !on) s->wrap = 0;
    if (m == 5) mark_all(s);
}

/* ------------------------------------------------------------------ SGR */

static uint32_t clamp8(int32_t v) { return v < 0 ? 0u : v > 255 ? 255u : (uint32_t)v; }

/* 38 / 48 / 58 at params[i]: the color and the number of parameters taken */
static unsigned ext_color(const apty__parser *p, unsigned i, uint32_t *color, int *ok)
{
    unsigned n = p->nparams, j;
    int32_t kind;
    *ok = 0;
    if (i + 1u < n && (p->subparams & (1u << (i + 1u)))) {
        /* ISO 8613-6 with colons: 38:5:n, 38:2:cs:r:g:b, 38:2:r:g:b */
        unsigned cnt = 0;
        for (j = i + 1u; j < n && (p->subparams & (1u << j)); j++) cnt++;
        kind = apty__param(p, i + 1u, -1);
        if (kind == 5 && cnt >= 2) {
            *color = APTY_COLOR_INDEX(clamp8(apty__param(p, i + 2u, 0)));
            *ok = 1;
        } else if (kind == 2 && cnt >= 4) {
            unsigned b = cnt >= 5 ? i + 3u : i + 2u;
            *color = APTY_COLOR_RGB(clamp8(apty__param(p, b, 0)), clamp8(apty__param(p, b + 1u, 0)), clamp8(apty__param(p, b + 2u, 0)));
            *ok = 1;
        }
        return cnt + 1u;
    }
    kind = apty__param(p, i + 1u, -1);
    if (kind == 5) {
        if (i + 2u < n) {
            *color = APTY_COLOR_INDEX(clamp8(apty__param(p, i + 2u, 0)));
            *ok = 1;
        }
        return 3;
    }
    if (kind == 2) {
        if (i + 4u < n) {
            *color = APTY_COLOR_RGB(clamp8(apty__param(p, i + 2u, 0)), clamp8(apty__param(p, i + 3u, 0)), clamp8(apty__param(p, i + 4u, 0)));
            *ok = 1;
        }
        return 5;
    }
    return 2;
}

static void set_ul(apty_screen *s, unsigned style)
{
    uint16_t a = (uint16_t)(s->pen.attrs & ~(APTY_ATTR_UL_MASK | APTY_ATTR_UNDERLINE));
    if (style > 5) style = 1;
    if (style) a = (uint16_t)(a | APTY_ATTR_UNDERLINE | (style << APTY_ATTR_UL_SHIFT));
    s->pen.attrs = a;
}

static void sgr(apty_screen *s, const apty__parser *p)
{
    unsigned i = 0, n = p->nparams;
    uint16_t *a = &s->pen.attrs;
    if (n == 0) { /* as 0: the OSC 8 link stays */
        s->pen.fg = s->pen.bg = 0;
        *a = 0;
        return;
    }
    while (i < n) {
        int32_t v = apty__param(p, i, 0);
        unsigned used = 1;
        uint32_t color = 0;
        int ok;
        if (v >= 30 && v <= 37) s->pen.fg = APTY_COLOR_INDEX(v - 30);
        else if (v >= 40 && v <= 47) s->pen.bg = APTY_COLOR_INDEX(v - 40);
        else if (v >= 90 && v <= 97) s->pen.fg = APTY_COLOR_INDEX(v - 90 + 8);
        else if (v >= 100 && v <= 107) s->pen.bg = APTY_COLOR_INDEX(v - 100 + 8);
        else switch (v) {
        case 0: s->pen.fg = s->pen.bg = 0; *a = 0; break;
        case 1: *a |= APTY_ATTR_BOLD; break;
        case 2: *a |= APTY_ATTR_DIM; break;
        case 3: *a |= APTY_ATTR_ITALIC; break;
        case 4:
            if (i + 1u < n && (p->subparams & (1u << (i + 1u)))) {
                set_ul(s, (unsigned)apty__param(p, i + 1u, 1));
                used = 2;
                while (i + used < n && (p->subparams & (1u << (i + used)))) used++;
            } else {
                set_ul(s, 1);
            }
            break;
        case 5: case 6: *a |= APTY_ATTR_BLINK; break;
        case 7: *a |= APTY_ATTR_INVERSE; break;
        case 8: *a |= APTY_ATTR_HIDDEN; break;
        case 9: *a |= APTY_ATTR_STRIKE; break;
        case 21: set_ul(s, 2); break;
        case 22: *a = (uint16_t)(*a & ~(APTY_ATTR_BOLD | APTY_ATTR_DIM)); break;
        case 23: *a = (uint16_t)(*a & ~APTY_ATTR_ITALIC); break;
        case 24: set_ul(s, 0); break;
        case 25: *a = (uint16_t)(*a & ~APTY_ATTR_BLINK); break;
        case 27: *a = (uint16_t)(*a & ~APTY_ATTR_INVERSE); break;
        case 28: *a = (uint16_t)(*a & ~APTY_ATTR_HIDDEN); break;
        case 29: *a = (uint16_t)(*a & ~APTY_ATTR_STRIKE); break;
        case 39: s->pen.fg = 0; break;
        case 49: s->pen.bg = 0; break;
        case 53: *a |= APTY_ATTR_OVERLINE; break;
        case 55: *a = (uint16_t)(*a & ~APTY_ATTR_OVERLINE); break;
        case 38: case 48: case 58:
            used = ext_color(p, i, &color, &ok);
            if (ok && v == 38) s->pen.fg = color;
            if (ok && v == 48) s->pen.bg = color;
            break;
        default: break;
        }
        i += used;
    }
}

/* ------------------------------------------------------------------ CSI, ESC, controls */

static void decrqm(apty_screen *s, const apty__parser *p)
{
    int32_t m = apty__param(p, 0, 0);
    unsigned state = 0;
    if (p->marker == '?') {
        uint32_t bit = dec_mode_bit(m);
        if (bit) state = (s->modes & bit) ? 1u : 2u;
        if (m == 1048) state = 2;
        reply2(s, "?", (unsigned)m, (int)state, "$y");
    } else if (!p->marker) {
        if (m == 4) state = (s->modes & APTY_MODE_INSERT) ? 1u : 2u;
        if (m == 20) state = (s->modes & APTY_MODE_NEWLINE) ? 1u : 2u;
        reply2(s, "", (unsigned)m, (int)state, "$y");
    }
}

static void sc_csi(void *ctx, const apty__parser *p, uint8_t f)
{
    apty_screen *s = (apty_screen *)ctx;
    int32_t a = apty__param(p, 0, 0);
    unsigned n = a < 1 ? 1u : (unsigned)a, i;
    if (p->ninter == 1) {
        if (p->inter[0] == ' ' && f == 'q' && !p->marker) s->cursor_style = (uint8_t)(a > 6 ? 0 : a);
        else if (p->inter[0] == '$' && f == 'p') decrqm(s, p);
        else if (p->inter[0] == '!' && f == 'p' && !p->marker) soft_reset(s);
        return;
    }
    if (p->ninter) return;
    if (p->marker == '?') {
        if (f == 'h' || f == 'l') {
            for (i = 0; i < p->nparams; i++) set_dec(s, apty__param(p, i, 0), f == 'h');
        } else if (f == 'n' && a == 6) {
            unsigned row = s->y + 1u - ((s->modes & APTY_MODE_ORIGIN) ? s->top : 0u);
            reply2(s, "?", row, (int)s->x + 1, "R");
        }
        return;
    }
    if (p->marker == '>') {
        if (f == 'c' && a == 0) reply_str(s, "\x1b[>1;10;0c");
        return;
    }
    if (p->marker) return;
    switch (f) {
    case '@': s->wrap = 0; insert_cells(s, n); break;
    case 'A':
        {
            unsigned lim = s->y >= s->top ? s->top : 0u;
            s->y = (uint16_t)(s->y < lim + n ? lim : s->y - n);
            s->wrap = 0;
        }
        break;
    case 'B': case 'e':
        {
            unsigned lim = s->y <= s->bot ? s->bot : s->rows - 1u;
            s->y = (uint16_t)(s->y + n > lim ? lim : s->y + n);
            s->wrap = 0;
        }
        break;
    case 'C': case 'a': s->x = (uint16_t)(s->x + n >= s->cols ? s->cols - 1u : s->x + n); s->wrap = 0; break;
    case 'D': s->x = (uint16_t)(n > s->x ? 0u : s->x - n); s->wrap = 0; break;
    case 'E':
        {
            unsigned lim = s->y <= s->bot ? s->bot : s->rows - 1u;
            s->y = (uint16_t)(s->y + n > lim ? lim : s->y + n);
            s->x = 0;
            s->wrap = 0;
        }
        break;
    case 'F':
        {
            unsigned lim = s->y >= s->top ? s->top : 0u;
            s->y = (uint16_t)(s->y < lim + n ? lim : s->y - n);
            s->x = 0;
            s->wrap = 0;
        }
        break;
    case 'G': case '`': s->x = (uint16_t)clampu((int32_t)n - 1, 0, s->cols - 1u); s->wrap = 0; break;
    case 'H': case 'f': move_to(s, a, apty__param(p, 1, 1)); break;
    case 'I': for (i = 0; i < n && i < s->cols; i++) tab_forward(s); break;
    case 'Z': for (i = 0; i < n && i < s->cols; i++) tab_back(s); break;
    case 'J':
        if (a == 0) {
            erase(s, s->y, s->x, s->cols - 1u);
            erase_rows(s, s->y + 1u, s->rows);
        } else if (a == 1) {
            erase_rows(s, 0, s->y);
            erase(s, s->y, 0, s->x);
        } else if (a == 2) {
            erase_rows(s, 0, s->rows);
        } else if (a == 3) { /* the rows given up hold no link: an unused scrollback row never does */
            uint32_t k;
            for (k = 0; k < s->sb_count; k++) {
                apty_cell *row = s->sb[(s->sb_head + k) % s->sb_cap];
                unref(s, row, s->cols);
                APTY_MEMSET(row, 0, s->cols * sizeof *row);
            }
            s->sb_count = 0;
            s->sb_head = 0;
        }
        break;
    case 'K':
        if (a == 0) erase(s, s->y, s->x, s->cols - 1u);
        else if (a == 1) erase(s, s->y, 0, s->x);
        else if (a == 2) erase(s, s->y, 0, s->cols - 1u);
        break;
    case 'L':
        if (s->y >= s->top && s->y <= s->bot) {
            scroll_down(s, s->y, s->bot, n);
            s->x = 0;
            s->wrap = 0;
        }
        break;
    case 'M':
        if (s->y >= s->top && s->y <= s->bot) {
            scroll_up(s, s->y, s->bot, n, 0);
            s->x = 0;
            s->wrap = 0;
        }
        break;
    case 'P': s->wrap = 0; delete_cells(s, n); break;
    case 'S': scroll_up(s, s->top, s->bot, n, 0); break;
    case 'T': if (p->nparams <= 1) scroll_down(s, s->top, s->bot, n); break;
    case 'X': erase(s, s->y, s->x, s->x + n > s->cols ? s->cols - 1u : s->x + n - 1u); break;
    case 'b':
        if (s->last_cp) {
            unsigned max = (unsigned)s->cols * s->rows;
            for (i = 0; i < n && i < max; i++) put(s, s->last_cp);
        }
        break;
    case 'c': if (a == 0) reply_str(s, "\x1b[?62;22c"); break;
    case 'd': move_to(s, a < 1 ? 1 : a, (int32_t)s->x + 1); break;
    case 'g':
        if (a == 0) s->tabs[s->x] = 0;
        else if (a == 3) APTY_MEMSET(s->tabs, 0, s->cols);
        break;
    case 'h': case 'l':
        for (i = 0; i < p->nparams; i++) {
            int32_t m = apty__param(p, i, 0);
            uint32_t bit = m == 4 ? APTY_MODE_INSERT : m == 20 ? APTY_MODE_NEWLINE : 0u;
            if (f == 'h') s->modes |= bit;
            else s->modes &= ~bit;
        }
        break;
    case 'm': sgr(s, p); break;
    case 'n':
        if (a == 5) reply_str(s, "\x1b[0n");
        else if (a == 6) reply2(s, "", s->y + 1u - ((s->modes & APTY_MODE_ORIGIN) ? s->top : 0u), (int)s->x + 1, "R");
        break;
    case 'r':
        {
            int32_t t = apty__param(p, 0, 1), b = apty__param(p, 1, s->rows);
            if (t < 1) t = 1;
            if (b < 1 || b > s->rows) b = s->rows;
            if (t < b) {
                s->top = (uint16_t)(t - 1);
                s->bot = (uint16_t)(b - 1);
                home(s);
            }
        }
        break;
    case 's': if (p->nparams == 0) save_cursor(s); break;
    case 'u': if (p->nparams == 0) restore_cursor(s); break;
    case 't':
        if (a == 18) {
            reply2(s, "8;", s->rows, s->cols, "t");
        }
        break;
    default: break;
    }
}

static void sc_esc(void *ctx, const apty__parser *p, uint8_t f)
{
    apty_screen *s = (apty_screen *)ctx;
    if (p->ninter == 1) {
        uint8_t in = p->inter[0];
        if (in == '(' || in == ')') {
            s->cs[in == ')'] = (uint8_t)(f == '0' ? '0' : 'B');
        } else if (in == '#' && f == '8') { /* DECALN */
            unsigned y, x;
            for (y = 0; y < s->rows; y++) {
                apty_cell *r = s->line[y];
                unref(s, r, s->cols);
                for (x = 0; x < s->cols; x++) {
                    APTY_MEMSET(&r[x], 0, sizeof r[x]);
                    r[x].cp = 'E';
                }
                mark(s, y);
            }
            s->top = 0;
            s->bot = (uint16_t)(s->rows - 1u);
            s->modes &= ~APTY_MODE_ORIGIN;
            home(s);
        }
        return;
    }
    if (p->ninter) return;
    switch (f) {
    case '7': save_cursor(s); break;
    case '8': restore_cursor(s); break;
    case 'D': linefeed(s); break;
    case 'E': s->x = 0; linefeed(s); break;
    case 'M': reverse_index(s); break;
    case 'c': full_reset(s); break;
    case 'H': s->tabs[s->x] = 1; break;
    case '=': s->modes |= APTY_MODE_KEYPAD_APP; break;
    case '>': s->modes &= ~APTY_MODE_KEYPAD_APP; break;
    default: break;
    }
}

static void sc_execute(void *ctx, uint8_t c)
{
    apty_screen *s = (apty_screen *)ctx;
    switch (c) {
    case 0x07: if (s->bell) s->bell(s->user); break;
    case 0x08:
        s->wrap = 0;
        if (s->x > 0) s->x--;
        break;
    case 0x09: tab_forward(s); break;
    case 0x0A: case 0x0B: case 0x0C:
        linefeed(s);
        if (s->modes & APTY_MODE_NEWLINE) s->x = 0;
        break;
    case 0x0D: s->x = 0; s->wrap = 0; break;
    case 0x0E: s->gl = 1; break;
    case 0x0F: s->gl = 0; break;
    default: break;
    }
}

/* 1 when a pen still to be used holds link id */
static int pen_holds(const apty_screen *s, unsigned id)
{
    return s->pen.link_id == id || (s->save_main.valid && s->save_main.pen.link_id == id) ||
           (s->save_alt.valid && s->save_alt.pen.link_id == id);
}

/* the id of an OSC 8 URI: the one it has, else one no cell and no pen holds (taken in turn), else
 * 0, no link: an id in use never changes its URI */
static uint16_t link_slot(apty_screen *s, const uint8_t *uri, size_t n)
{
    char tmp[LINK_MAX];
    unsigned i, k;
    apty__utf8_clean(tmp, sizeof tmp, uri, n);
    if (!tmp[0]) return 0;
    for (i = 0; i < NLINKS; i++) {
        const char *a = s->links[i], *b = tmp;
        while (*a && *a == *b) a++, b++;
        if (s->links[i][0] && *a == *b) return (uint16_t)(i + 1u);
    }
    for (i = 0; i < NLINKS; i++) {
        k = (s->link_next + i) % NLINKS;
        if (s->link_ref[k] == 0 && !pen_holds(s, k + 1u)) {
            s->link_next = (uint16_t)((k + 1u) % NLINKS);
            APTY_MEMCPY(s->links[k], tmp, sizeof tmp);
            return (uint16_t)(k + 1u);
        }
    }
    return 0;
}

static void sc_osc(void *ctx, const uint8_t *d, size_t n)
{
    apty_screen *s = (apty_screen *)ctx;
    int code = 0;
    size_t i = 0;
    while (i < n && i < 6 && d[i] >= '0' && d[i] <= '9') code = code * 10 + (d[i++] - '0');
    if (i == 0 || (i < n && d[i] != ';')) return;
    if (i < n) i++;
    d += i;
    n -= i;
    if (code == 0 || code == 2) {
        apty__utf8_clean(s->title, sizeof s->title, d, n);
    } else if (code == 7) {
        apty__utf8_clean(s->cwd, sizeof s->cwd, d, n);
    } else if (code == 8) {
        size_t j = 0;
        while (j < n && d[j] != ';') j++;
        if (j < n) { /* the pen lets go of its link first: an id no cell holds may take the new URI */
            s->pen.link_id = 0;
            if (j + 1u < n) s->pen.link_id = link_slot(s, d + j + 1, n - j - 1u);
        }
    }
    if (s->osc) s->osc(s->user, code, (const char *)d, n);
}

static void sc_dcs(void *ctx, const apty__parser *p, int kind, const uint8_t *d, size_t n)
{
    (void)ctx;
    (void)p;
    (void)kind;
    (void)d;
    (void)n;
}

static const apty__sink screen_sink = {sc_print, sc_print_ascii, sc_execute, sc_esc, sc_csi, sc_osc, sc_dcs};

/* ------------------------------------------------------------------ public */

static int dims_ok(unsigned cols, unsigned rows) { return cols >= 1 && rows >= 1 && cols <= APTY_MAX_DIM && rows <= APTY_MAX_DIM; }

static void take_geom(apty_screen *s, const geom *g, int alt)
{
    s->block = g->block;
    s->main_line = g->main_line;
    s->alt_line = g->alt_line;
    s->sb = g->sb;
    s->rgen = g->rgen;
    s->dirty = g->dirty;
    s->tabs = g->tabs;
    s->line = alt ? s->alt_line : s->main_line;
}

int apty_screen_new(const apty_screen_opts *opts, apty_screen **out)
{
    apty_screen *s;
    geom g;
    unsigned cols = 80, rows = 24;
    uint32_t sb = APTY_SCROLLBACK_DEFAULT;
    int rc;
    if (!out) return APTY_ERR_ARG;
    *out = 0;
    if (opts) {
        if (opts->cols || opts->rows) {
            cols = opts->cols;
            rows = opts->rows;
        }
        if (opts->scrollback) sb = opts->scrollback;
        if (opts->flags & APTY_SCREEN_NO_SCROLLBACK) sb = 0;
        if (opts->flags & ~APTY_SCREEN_NO_SCROLLBACK) return APTY_ERR_ARG;
    }
    if (!dims_ok(cols, rows) || sb > APTY_SCROLLBACK_MAX) return cols && rows ? APTY_ERR_LIMIT : APTY_ERR_ARG;
    s = (apty_screen *)apty__alloc(sizeof *s);
    if (!s) return APTY_ERR_NOMEM;
    APTY_MEMSET(s, 0, sizeof *s);
    s->cols = (uint16_t)cols;
    s->rows = (uint16_t)rows;
    s->sb_cap = sb;
    rc = geom_alloc(&g, cols, rows, sb);
    if (rc) {
        apty__free(s);
        return rc;
    }
    take_geom(s, &g, 0);
    if (opts) {
        s->reply = opts->reply;
        s->osc = opts->osc;
        s->bell = opts->bell;
        s->user = opts->user;
    }
    s->modes = APTY_MODE_AUTOWRAP | APTY_MODE_CURSOR_VISIBLE;
    s->bot = (uint16_t)(rows - 1u);
    s->cs[0] = s->cs[1] = 'B';
    tabs_default(s, 0);
    apty__parser_init(&s->parser, &screen_sink, s);
    *out = s;
    return APTY_OK;
}

void apty_screen_free(apty_screen *s)
{
    if (!s) return;
    apty__free(s->block);
    apty__free(s);
}

void apty_screen_feed(apty_screen *s, const void *data, size_t len)
{
    if (s && data) apty__parser_feed(&s->parser, (const uint8_t *)data, len);
}

static void copy_row(apty_cell *dst, const apty_cell *src, unsigned oldc, unsigned newc)
{
    unsigned n = oldc < newc ? oldc : newc;
    if (src) APTY_MEMCPY(dst, src, n * sizeof *dst);
    else n = 0;
    if (n > 0 && n < oldc && (dst[n - 1].attrs & LEAD)) {
        dst[n - 1].cp = 0;
        dst[n - 1].attrs = (uint16_t)(dst[n - 1].attrs & ~WIDE);
    }
    if (n < newc) APTY_MEMSET(dst + n, 0, (newc - n) * sizeof *dst);
}

/* the live rows: both screens, then the scrollback; NULL past the end */
static apty_cell *live_row(const apty_screen *s, uint32_t i)
{
    if (i < s->rows) return s->main_line[i];
    i -= s->rows;
    if (i < s->rows) return s->alt_line[i];
    i -= s->rows;
    return i < s->sb_count ? s->sb[(s->sb_head + i) % s->sb_cap] : 0;
}

static void links_recount(apty_screen *s)
{
    apty_cell *r;
    uint32_t i;
    APTY_MEMSET(s->link_ref, 0, sizeof s->link_ref);
    s->link_cells = 0;
    for (i = 0; (r = live_row(s, i)) != 0; i++) {
        unsigned x;
        for (x = 0; x < s->cols; x++)
            if (r[x].link_id) {
                s->link_ref[r[x].link_id - 1u]++;
                s->link_cells++;
            }
    }
}

int apty__screen_links_ok(const apty_screen *s)
{
    uint32_t ref[NLINKS], i, k, all = 0;
    apty_cell *r;
    if (!s) return 0;
    APTY_MEMSET(ref, 0, sizeof ref);
    for (i = 0; (r = live_row(s, i)) != 0; i++) {
        unsigned x;
        for (x = 0; x < s->cols; x++) {
            if (r[x].link_id > NLINKS) return 0;
            if (r[x].link_id) {
                ref[r[x].link_id - 1u]++;
                all++;
            }
        }
    }
    for (k = s->sb_count; k < s->sb_cap; k++) {
        unsigned x;
        r = s->sb[(s->sb_head + k) % s->sb_cap];
        for (x = 0; x < s->cols; x++)
            if (r[x].link_id) return 0;
    }
    for (k = 0; k < NLINKS; k++)
        if (ref[k] != s->link_ref[k] || (ref[k] && !s->links[k][0])) return 0;
    return all == s->link_cells;
}

static void clamp_saved(saved_cursor *c, unsigned shift, unsigned cols, unsigned rows)
{
    c->y = (uint16_t)(c->y >= shift ? c->y - shift : 0u);
    if (c->y >= rows) c->y = (uint16_t)(rows - 1u);
    if (c->x >= cols) c->x = (uint16_t)(cols - 1u);
}

int apty_screen_resize(apty_screen *s, uint16_t cols, uint16_t rows)
{
    geom g;
    unsigned oc, orows, r, shift = 0, ashift = 0, main_y;
    uint64_t total, skip, k;
    int alt, rc;
    if (!s || !cols || !rows) return APTY_ERR_ARG;
    if (!dims_ok(cols, rows)) return APTY_ERR_LIMIT;
    if (cols == s->cols && rows == s->rows) return APTY_OK;
    rc = geom_alloc(&g, cols, rows, s->sb_cap);
    if (rc) return rc;
    oc = s->cols;
    orows = s->rows;
    alt = s->line == s->alt_line;
    main_y = alt ? (s->save_main.valid ? s->save_main.y : s->y) : s->y;
    if (main_y >= rows) shift = main_y - rows + 1u;
    if (alt && s->y >= rows) ashift = s->y - rows + 1u;
    /* the scrollback, oldest first, then the rows that leave the top of the main screen */
    total = s->sb_cap ? (uint64_t)s->sb_count + shift : 0u;
    skip = total > s->sb_cap ? total - s->sb_cap : 0u;
    for (k = skip; k < total; k++) {
        const apty_cell *src = k < s->sb_count ? s->sb[(s->sb_head + k) % s->sb_cap] : s->main_line[k - s->sb_count];
        copy_row(g.sb[k - skip], src, oc, cols);
    }
    s->sb_count = (uint32_t)(total - skip);
    s->sb_head = 0;
    for (r = 0; r < rows; r++) {
        copy_row(g.main_line[r], r + shift < orows ? s->main_line[r + shift] : 0, oc, cols);
        copy_row(g.alt_line[r], r + ashift < orows ? s->alt_line[r + ashift] : 0, oc, cols);
    }
    for (r = 0; r < cols; r++) g.tabs[r] = r < oc ? s->tabs[r] : (uint8_t)(r % 8u == 0);
    apty__free(s->block);
    take_geom(s, &g, alt);
    s->cols = cols;
    s->rows = rows;
    if (alt) {
        s->y = (uint16_t)(s->y - ashift);
        clamp_saved(&s->save_main, shift, cols, rows);
        clamp_saved(&s->save_alt, ashift, cols, rows);
    } else {
        s->y = (uint16_t)(s->y - shift);
        clamp_saved(&s->save_main, shift, cols, rows);
        clamp_saved(&s->save_alt, 0, cols, rows);
    }
    if (s->y >= rows) s->y = (uint16_t)(rows - 1u);
    if (s->x >= cols) s->x = (uint16_t)(cols - 1u);
    s->top = 0;
    s->bot = (uint16_t)(rows - 1u);
    s->wrap = 0;
    links_recount(s); /* cells cut off at the right or the top give their links back */
    mark_all(s);
    return APTY_OK;
}

uint16_t apty_screen_cols(const apty_screen *s) { return s ? s->cols : 0; }
uint16_t apty_screen_rows(const apty_screen *s) { return s ? s->rows : 0; }

const apty_cell *apty_screen_row(const apty_screen *s, uint16_t row)
{
    return s && row < s->rows ? s->line[row] : 0;
}

uint32_t apty_screen_row_gen(const apty_screen *s, uint16_t row)
{
    return s && row < s->rows ? s->rgen[row] : 0;
}

uint32_t apty_screen_scrollback_count(const apty_screen *s) { return s ? s->sb_count : 0; }

const apty_cell *apty_screen_scrollback_row(const apty_screen *s, uint32_t index)
{
    if (!s || index >= s->sb_count) return 0;
    return s->sb[(s->sb_head + index) % s->sb_cap];
}

void apty_screen_cursor(const apty_screen *s, apty_cursor *c)
{
    if (!s || !c) return;
    c->x = s->x;
    c->y = s->y;
    c->visible = (s->modes & APTY_MODE_CURSOR_VISIBLE) != 0;
    c->style = s->cursor_style;
}

uint32_t apty_screen_modes(const apty_screen *s) { return s ? s->modes : 0; }
const char *apty_screen_title(const apty_screen *s) { return s ? s->title : ""; }
const char *apty_screen_cwd(const apty_screen *s) { return s ? s->cwd : ""; }

const char *apty_screen_link(const apty_screen *s, uint16_t id)
{
    if (!s || id == 0 || id > NLINKS || !s->links[id - 1u][0]) return 0;
    return s->links[id - 1u];
}

int apty_screen_is_dirty(const apty_screen *s, uint16_t row) { return s && row < s->rows ? s->dirty[row] : 0; }

void apty_screen_clear_dirty(apty_screen *s)
{
    if (s) APTY_MEMSET(s->dirty, 0, s->rows);
}

/* the length of the row as UTF-8 without trailing blanks; with out, writes exactly that many bytes */
static size_t row_text(const apty_cell *r, unsigned cols, char *out, size_t limit)
{
    size_t n = 0, keep = 0;
    unsigned i;
    char tmp[4];
    for (i = 0; i < cols; i++) {
        uint32_t cp = r[i].cp;
        int k;
        if (r[i].attrs & TRAIL) continue;
        if (cp == 0) cp = ' ';
        k = apty__utf8_put(cp, tmp);
        if (out) {
            if (n + (size_t)k > limit) break;
            APTY_MEMCPY(out + n, tmp, (size_t)k);
        }
        n += (size_t)k;
        if (cp != ' ') keep = n;
    }
    return out ? n : keep;
}

static const apty_cell *dump_row(const apty_screen *s, unsigned flags, uint32_t i)
{
    uint32_t nsb = (flags & APTY_DUMP_SCROLLBACK) ? s->sb_count : 0u;
    return i < nsb ? apty_screen_scrollback_row(s, i) : s->line[i - nsb];
}

int apty_screen_dump_text(const apty_screen *s, unsigned flags, char **out, size_t *len)
{
    uint32_t nsb, lines, last = 0, i;
    size_t total = 0, o = 0;
    char *buf;
    if (out) *out = 0;
    if (len) *len = 0;
    if (!s || !out || (flags & ~APTY_DUMP_SCROLLBACK)) return APTY_ERR_ARG;
    nsb = (flags & APTY_DUMP_SCROLLBACK) ? s->sb_count : 0u;
    lines = nsb + s->rows;
    for (i = 0; i < lines; i++) {
        size_t k = row_text(dump_row(s, flags, i), s->cols, 0, 0);
        total += k + 1u;
        if (k) last = i + 1u;
    }
    total = 0;
    for (i = 0; i < last; i++) total += row_text(dump_row(s, flags, i), s->cols, 0, 0) + 1u;
    buf = (char *)apty__alloc(total + 1u);
    if (!buf) return APTY_ERR_NOMEM;
    for (i = 0; i < last; i++) {
        const apty_cell *r = dump_row(s, flags, i);
        o += row_text(r, s->cols, buf + o, row_text(r, s->cols, 0, 0));
        buf[o++] = '\n';
    }
    buf[o] = 0;
    *out = buf;
    if (len) *len = o;
    return APTY_OK;
}
