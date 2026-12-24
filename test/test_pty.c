/* test_pty.c - acuens/pty's tests: the parser and the screen against known answers, any split of the
 * input against all at once, mutation fuzzing with invariants, allocation failures, and real
 * pseudo terminals (ConPTY or POSIX): UTF-8 both ways, environment, working directory, exit codes,
 * missing programs, resizing, Ctrl+C, killing, no orphaned grandchild (also when the host itself
 * dies), and a flood of output that is never read closed in well under a second.
 *
 *   test_pty [--fuzz N] [--work DIR]     everything
 *   test_pty --helper MODE ...           the program the PTY tests run (this file, see helper())
 */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#else
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _DEFAULT_SOURCE 1
#define _XOPEN_SOURCE 700
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apty_internal.h"

#ifdef _WIN32
#define EXIT_ROUNDS 6 /* ConPTY: EOF only after the exit, the order cannot change */
#else
#define EXIT_ROUNDS 24
#endif

static int g_checks, g_fails;
static const char *g_self;
static char g_work[1024] = "build/test-work";

#define FEEDL(v, lit) apty_vt_feed((v), (lit), sizeof(lit) - 1)
#define WRITEL(p, lit) apty_write((p), (lit), sizeof(lit) - 1, 0)

#define CHECK(cond, what)                                                                                                        \
    do {                                                                                                                         \
        g_checks++;                                                                                                              \
        if (!(cond)) {                                                                                                           \
            g_fails++;                                                                                                           \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, what);                                                                 \
        }                                                                                                                        \
    } while (0)

/* ------------------------------------------------------------------ platform bits for the tests */

static double now_ms(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

static void nap(int ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec t;
    t.tv_sec = ms / 1000;
    t.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&t, 0);
#endif
}

/* 1 when the process is gone (or a zombie) within ms */
static int pid_gone(long pid, int ms)
{
    double end = now_ms() + ms;
#ifdef _WIN32
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    DWORD r;
    if (!h) return GetLastError() == ERROR_INVALID_PARAMETER;
    r = WaitForSingleObject(h, (DWORD)ms);
    CloseHandle(h);
    (void)end;
    return r == WAIT_OBJECT_0;
#else
    for (;;) {
        char path[64], buf[256];
        FILE *f;
        if (kill((pid_t)pid, 0) < 0 && errno == ESRCH) return 1;
        snprintf(path, sizeof path, "/proc/%ld/stat", pid);
        f = fopen(path, "r");
        if (f) {
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            char *rp;
            fclose(f);
            buf[n] = 0;
            rp = strrchr(buf, ')');
            if (rp && rp[1] == ' ' && rp[2] == 'Z') return 1;
        }
        if (now_ms() > end) return 0;
        nap(10);
    }
#endif
}

static long open_handles(void)
{
#ifdef _WIN32
    DWORD n = 0;
    GetProcessHandleCount(GetCurrentProcess(), &n);
    return (long)n;
#else
    long n = 0;
    int fd;
    for (fd = 0; fd < 1024; fd++)
        if (fcntl(fd, F_GETFD) != -1) n++;
    return n;
#endif
}

static void make_dir(const char *path)
{
#ifdef _WIN32
    wchar_t w[1024];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1024)) _wmkdir(w);
#else
    mkdir(path, 0755);
#endif
}

/* ------------------------------------------------------------------ allocations: count, fail */

static long g_live, g_total, g_fail_at;
static int g_counting;

static void *t_alloc(void *ctx, size_t n)
{
    size_t *p;
    (void)ctx;
    if (g_fail_at > 0 && --g_fail_at == 0) return 0;
    p = (size_t *)malloc(n + 16);
    if (!p) return 0;
    p[0] = n;
    g_live++;
    g_total++;
    return (char *)p + 16;
}

static void t_free(void *ctx, void *ptr)
{
    (void)ctx;
    if (!ptr) return;
    g_live--;
    free((char *)ptr - 16);
}

static void counting(int on)
{
    g_counting = on;
    if (on) apty_set_allocator(t_alloc, t_free, 0);
    else apty_set_allocator(0, 0, 0);
}

/* ------------------------------------------------------------------ screens */

typedef struct replies {
    char buf[1024];
    size_t n;
    int osc_code, bells, calls;
    char osc[256];
} replies;

static void on_reply(void *u, const char *d, size_t n)
{
    replies *r = (replies *)u;
    r->calls++;
    while (n-- && r->n + 1 < sizeof r->buf) r->buf[r->n++] = *d++;
    r->buf[r->n] = 0;
}

static void on_osc(void *u, int code, const char *d, size_t n)
{
    replies *r = (replies *)u;
    r->osc_code = code;
    if (n >= sizeof r->osc) n = sizeof r->osc - 1;
    memcpy(r->osc, d, n);
    r->osc[n] = 0;
}

static void on_bell(void *u) { ((replies *)u)->bells++; }

static apty_screen *mk(uint16_t cols, uint16_t rows, uint32_t sb, replies *r)
{
    apty_screen_opts o;
    apty_screen *s = 0;
    memset(&o, 0, sizeof o);
    o.cols = cols;
    o.rows = rows;
    o.scrollback = sb;
    o.flags = sb ? 0u : APTY_SCREEN_NO_SCROLLBACK;
    if (r) {
        memset(r, 0, sizeof *r);
        o.reply = on_reply;
        o.osc = on_osc;
        o.bell = on_bell;
        o.user = r;
    }
    if (apty_screen_new(&o, &s) != APTY_OK) return 0;
    return s;
}

static void feed(apty_screen *s, const char *str) { apty_screen_feed(s, str, strlen(str)); }

static char g_text[65536];

static const char *text(const apty_screen *s, unsigned flags)
{
    char *t = 0;
    size_t n = 0;
    g_text[0] = 0;
    if (apty_screen_dump_text(s, flags, &t, &n) == APTY_OK) {
        if (n >= sizeof g_text) n = sizeof g_text - 1;
        memcpy(g_text, t, n);
        g_text[n] = 0;
        apty_free(t);
    }
    return g_text;
}

/* screen text after input on a fresh screen */
static int shows(uint16_t cols, uint16_t rows, const char *in, const char *want)
{
    apty_screen *s = mk(cols, rows, 100, 0);
    int ok = s != 0;
    if (s) {
        feed(s, in);
        ok = !strcmp(text(s, 0), want);
        if (!ok) printf("  screen for %s:\n----\n%s----\nwant:\n%s----\n", in, g_text, want);
        apty_screen_free(s);
    }
    return ok;
}

static int cursor_is(const apty_screen *s, unsigned x, unsigned y)
{
    apty_cursor c;
    apty_screen_cursor(s, &c);
    return c.x == x && c.y == y;
}

static int same_screen(const apty_screen *a, const apty_screen *b)
{
    apty_cursor ca, cb;
    uint32_t i;
    uint16_t y;
    if (apty_screen_cols(a) != apty_screen_cols(b) || apty_screen_rows(a) != apty_screen_rows(b)) return 0;
    for (y = 0; y < apty_screen_rows(a); y++)
        if (memcmp(apty_screen_row(a, y), apty_screen_row(b, y), apty_screen_cols(a) * sizeof(apty_cell))) return 0;
    if (apty_screen_scrollback_count(a) != apty_screen_scrollback_count(b)) return 0;
    for (i = 0; i < apty_screen_scrollback_count(a); i++)
        if (memcmp(apty_screen_scrollback_row(a, i), apty_screen_scrollback_row(b, i), apty_screen_cols(a) * sizeof(apty_cell))) return 0;
    apty_screen_cursor(a, &ca);
    apty_screen_cursor(b, &cb);
    return ca.x == cb.x && ca.y == cb.y && ca.visible == cb.visible && apty_screen_modes(a) == apty_screen_modes(b) &&
           !strcmp(apty_screen_title(a), apty_screen_title(b)) && !strcmp(apty_screen_cwd(a), apty_screen_cwd(b));
}

static int valid_utf8(const char *s)
{
    const unsigned char *u = (const unsigned char *)s;
    while (*u) {
        int n = *u < 0x80 ? 0 : *u >= 0xC2 && *u <= 0xDF ? 1 : *u >= 0xE0 && *u <= 0xEF ? 2 : *u >= 0xF0 && *u <= 0xF4 ? 3 : -1, k;
        if (n < 0) return 0;
        for (k = 1; k <= n; k++)
            if ((u[k] & 0xC0) != 0x80) return 0;
        u += n + 1;
    }
    return 1;
}

static int row_ok(const apty_cell *r, unsigned cols)
{
    unsigned i;
    for (i = 0; i < cols; i++) {
        if (r[i].cp > 0x10FFFF || (r[i].cp >= 0xD800 && r[i].cp <= 0xDFFF)) return 0;
        if ((r[i].attrs & APTY_ATTR_WIDE_LEAD) && (i + 1 >= cols || !(r[i + 1].attrs & APTY_ATTR_WIDE_TRAIL))) return 0;
        if ((r[i].attrs & APTY_ATTR_WIDE_TRAIL) && (i == 0 || !(r[i - 1].attrs & APTY_ATTR_WIDE_LEAD))) return 0;
    }
    return 1;
}

/* the invariants: cursor inside, wide characters whole, text valid UTF-8, OSC 8 link counts exact */
static int screen_ok(const apty_screen *s)
{
    apty_cursor c;
    uint16_t y, cols = apty_screen_cols(s), rows = apty_screen_rows(s);
    uint32_t i;
    apty_screen_cursor(s, &c);
    if (c.x >= cols || c.y >= rows) return 0;
    for (y = 0; y < rows; y++)
        if (!row_ok(apty_screen_row(s, y), cols)) return 0;
    for (i = 0; i < apty_screen_scrollback_count(s); i++)
        if (!row_ok(apty_screen_scrollback_row(s, i), cols)) return 0;
    return valid_utf8(text(s, APTY_DUMP_SCROLLBACK)) && valid_utf8(apty_screen_title(s)) && valid_utf8(apty_screen_cwd(s)) &&
           apty__screen_links_ok(s);
}

/* ------------------------------------------------------------------ the parser's events */

typedef struct evlog {
    int n, kinds[64];
    apty_vt_event last[64];
    char osc[64][64];
    size_t osc_len[64];
    size_t dcs_bytes;
} evlog;

static void on_event(void *u, const apty_vt_event *e)
{
    evlog *l = (evlog *)u;
    if (e->kind == APTY_VT_DCS_PUT) l->dcs_bytes += e->len;
    if (l->n < 64) {
        l->kinds[l->n] = e->kind;
        l->last[l->n] = *e;
        l->osc_len[l->n] = e->len;
        if (e->kind == APTY_VT_OSC) {
            size_t k = e->len < 63 ? e->len : 63;
            memcpy(l->osc[l->n], e->data, k);
            l->osc[l->n][k] = 0;
        }
        l->n++;
    }
}

static void test_parser(void)
{
    apty_vt *v = 0;
    evlog l;
    char big[6000];
    unsigned i;
    CHECK(apty_vt_new(on_event, &l, &v) == APTY_OK, "apty_vt_new");
    if (!v) return;
    memset(&l, 0, sizeof l);
    FEEDL(v, "\x1b[38:2::1:2:3m");
    CHECK(l.n == 1 && l.kinds[0] == APTY_VT_CSI && l.last[0].final == 'm' && l.last[0].nparams == 6 && l.last[0].params[0] == 38 &&
              l.last[0].params[1] == 2 && l.last[0].params[2] == -1 && l.last[0].params[5] == 3 && l.last[0].subparams == 0x3E,
          "CSI with colon sub-parameters");
    memset(&l, 0, sizeof l);
    FEEDL(v, "\x1b[?1049h\x1b[>c\x1b[ q\x1b(0\x1b" "7");
    CHECK(l.n == 5 && l.last[0].marker == '?' && l.last[0].params[0] == 1049 && l.last[1].marker == '>' && l.last[2].ninter == 1 &&
              l.last[2].inter[0] == ' ' && l.last[3].kind == APTY_VT_ESC && l.last[3].inter[0] == '(' && l.last[3].final == '0' &&
              l.last[4].final == '7',
          "markers, intermediates, ESC sequences");
    memset(&l, 0, sizeof l);
    strcpy(big, "\x1b[");
    for (i = 0; i < 30; i++) strcat(big, "7;");
    strcat(big, "99999999m");
    apty_vt_feed(v, big, strlen(big));
    CHECK(l.n == 1 && l.last[0].nparams == APTY_VT_MAX_PARAMS && l.last[0].params[15] == 7, "more than 16 parameters: the rest dropped");
    memset(&l, 0, sizeof l);
    FEEDL(v, "\x1b[99999999999H");
    CHECK(l.n == 1 && l.last[0].params[0] == 65535, "a huge parameter stops at 65535");
    memset(&l, 0, sizeof l);
    big[0] = 0x1b;
    big[1] = ']';
    memset(big + 2, 'A', 5000);
    big[5002] = 7;
    apty_vt_feed(v, big, 5003);
    FEEDL(v, "\x1b]2;ok\x1b\\");
    CHECK(l.n == 2 && l.kinds[0] == APTY_VT_OSC && !strcmp(l.osc[0], "2;ok") && l.kinds[1] == APTY_VT_ESC && l.last[1].final == '\\',
          "an OSC over 4096 bytes is dropped whole, the next one works");
    memset(&l, 0, sizeof l);
    FEEDL(v, "\x1bP1$qm\x1b\\");
    CHECK(l.n == 4 && l.kinds[0] == APTY_VT_DCS_HOOK && l.last[0].final == 'q' && l.last[0].inter[0] == '$' && l.kinds[1] == APTY_VT_DCS_PUT &&
              l.dcs_bytes == 1 && l.kinds[2] == APTY_VT_DCS_UNHOOK,
          "DCS hook, put, unhook");
    memset(&l, 0, sizeof l);
    FEEDL(v, "\xe4");
    FEEDL(v, "\xb8");
    FEEDL(v, "\xad\x07\x1b[1;2\x18Z\x1b^hidden\x1b\\");
    CHECK(l.n == 5 && l.last[0].kind == APTY_VT_PRINT && l.last[0].cp == 0x4E2D && l.last[1].kind == APTY_VT_EXECUTE && l.last[1].cp == 7 &&
              l.last[2].kind == APTY_VT_EXECUTE && l.last[2].cp == 0x18 && l.last[3].cp == 'Z' && l.last[4].kind == APTY_VT_ESC,
          "UTF-8 across calls, CAN aborts a CSI, PM is ignored");
    apty_vt_reset(v);
    apty_vt_free(v);
}

/* ------------------------------------------------------------------ the screen */

static void test_screen(void)
{
    replies r;
    apty_screen *s;
    const apty_cell *c;
    unsigned y;
    uint32_t g0, g1;
    /* cursor movement */
    CHECK(shows(10, 5, "\x1b[3;4HA\x1b[2AB\x1b[5CC\x1b[2DD\x1b[BE", "    B  D C\n        E\n   A\n"), "CUP CUU CUF CUB CUD");
    CHECK(shows(10, 5, "\x1b[3;4H\x1b[EX\x1b[2FY\x1b[7GZ\x1b[4dW", "\nY     Z\n\nX      W\n"), "CNL CPL CHA VPA");
    CHECK(shows(10, 3, "\x1b[3`a\x1b[2ab\x1b[99;99Hz\x1b[0;0Hq", "q a  b\n\n         z\n"), "HPA HPR, clamping, 0 is 1");
    CHECK(shows(10, 3, "abc\x1b[5D\x1b[9A!", "!bc\n"), "moves stop at the edges");
    /* erasing */
    CHECK(shows(10, 3, "aaaa\r\nbbbb\r\ncccc\x1b[2;3H\x1b[1J", "\n   b\ncccc\n"), "ED 1");
    CHECK(shows(10, 3, "aaaa\r\nbbbb\x1b[2J", ""), "ED 2");
    CHECK(shows(10, 3, "abcdef\x1b[1;3H\x1b[1K", "   def\n"), "EL 1");
    CHECK(shows(10, 3, "abcdef\x1b[1;3H\x1b[2K", ""), "EL 2");
    CHECK(shows(10, 3, "abcdef\x1b[1;2H\x1b[99X", "a\n"), "ECH past the end");
    CHECK(shows(10, 3, "\xe4\xb8\xad\xe6\x96\x87\x1b[1;2H\x1b[K", ""), "EL from the right half of a wide character");
    CHECK(shows(10, 3, "\xe4\xb8\xad\xe6\x96\x87\x1b[1;2H\x1b[1X", "  \xe6\x96\x87\n"), "ECH on the right half clears the left half too");
    /* inserting and deleting */
    CHECK(shows(6, 3, "abcdef\x1b[1;2H\x1b[3@", "a   bc\n"), "ICH pushes cells off the edge");
    CHECK(shows(6, 3, "ab\xe4\xb8\xad\xe6\x96\x87\x1b[1;4H\x1b[P", "ab \xe6\x96\x87\n"), "DCH in a wide character");
    CHECK(shows(6, 3, "abcd\xe4\xb8\xad\x1b[1;1H\x1b[@", " abcd\n"), "ICH cuts a wide character at the edge");
    CHECK(shows(6, 4, "1\r\n2\r\n3\r\n4\x1b[2;3r\x1b[2;1H\x1b[2L", "1\n\n\n4\n"), "IL inside the region");
    CHECK(shows(6, 4, "1\r\n2\r\n3\r\n4\x1b[1;3r\x1b[1;1H\x1b[M", "2\n3\n\n4\n"), "DL inside the region");
    CHECK(shows(6, 4, "1\r\n2\r\n3\r\n4\x1b[2S", "3\n4\n"), "SU");
    CHECK(shows(6, 4, "1\r\n2\r\n3\r\n4\x1b[1T", "\n1\n2\n3\n"), "SD");
    CHECK(shows(6, 4, "1\r\n2\r\n3\r\n4\x1b[2;3r\x1b[?6h\x1b[1;1HX\x1b[5;1HY", "1\nX\nY\n4\n"), "DECOM: CUP inside the region");
    CHECK(shows(6, 4, "\x1b[2;3r\x1b[3;1Ha\x1b" "Db\x1b" "Dc", "\n b\n  c\n"), "IND scrolls the region");
    CHECK(shows(6, 4, "a\r\nb\x1b[1;1H\x1bMz", "z\na\nb\n"), "RI at the top");
    CHECK(shows(6, 4, "ab\x1b" "Ecd", "ab\ncd\n"), "NEL");
    /* tabs and repeat */
    CHECK(shows(20, 2, "\x1b[3I*\x1b[2Z+", "        +          *\n"), "CHT CBT");
    CHECK(shows(20, 2, "\x1b[5G\x1bH\x1b[1G\tx\x1b[5G\x1b[g\x1b[1G\ty", "    x   y\n"), "HTS TBC 0");
    CHECK(shows(10, 2, "\xe4\xb8\xad\x1b[2b", "\xe4\xb8\xad\xe4\xb8\xad\xe4\xb8\xad\n"), "REP of a wide character");
    /* wrapping and wide characters */
    CHECK(shows(5, 3, "abcde\r\nf", "abcde\nf\n"), "CR at the pending wrap stays on the row");
    CHECK(shows(5, 3, "abcde\bX", "abcXe\n"), "BS from the pending wrap");
    CHECK(shows(4, 3, "ab\xe4\xb8\xad\xe6\x96\x87", "ab\xe4\xb8\xad\n\xe6\x96\x87\n"), "wide characters wrap whole");
    CHECK(shows(3, 3, "a\xe4\xb8\xad\xe4\xb8\xad", "a\xe4\xb8\xad\n\xe4\xb8\xad\n"), "a wide character exactly at the edge");
    CHECK(shows(6, 2, "\xe4\xb8\xad\xe6\x96\x87\x1b[1;3Hab", "\xe4\xb8\xad" "ab\n"), "overwriting both halves");
    CHECK(shows(6, 2, "e\xcc\x81\xe2\x80\x8bx", "ex\n"), "combining marks and ZWSP take no cell");
    CHECK(shows(6, 2, "\x1b[4h" "abc\x1b[1;1HXY", "XYabc\n"), "IRM inserts");
    CHECK(shows(6, 2, "\x1b[20h" "a\nb", "a\nb\n"), "LNM: LF also returns");
    CHECK(shows(1, 2, "\xe4\xb8\xad" "ab", "a\nb\n"), "one column: wide characters dropped");
    CHECK(shows(5, 2, "\x1b#8", "EEEEE\nEEEEE\n"), "DECALN");
    /* SGR */
    s = mk(20, 2, 0, &r);
    if (s) {
        feed(s, "\x1b[1;2;3;4;5;7;8;9;53mA\x1b[22;23;24;25;27;28;29;55mB\x1b[21mC\x1b[4:0mD\x1b[4:5mE\x1b[38;5;196;48;5;21mF\x1b[39;49mG"
                "\x1b[38:5:9mH\x1b[38;2;300;0;7mI\x1b[38;2;1m\x1b[58:2::1:2:3mJ\x1b[30;47;94;103mK");
        c = apty_screen_row(s, 0);
        CHECK(c[0].attrs == (APTY_ATTR_BOLD | APTY_ATTR_DIM | APTY_ATTR_ITALIC | APTY_ATTR_UNDERLINE | (1u << APTY_ATTR_UL_SHIFT) | APTY_ATTR_BLINK |
                             APTY_ATTR_INVERSE | APTY_ATTR_HIDDEN | APTY_ATTR_STRIKE | APTY_ATTR_OVERLINE),
              "SGR every attribute on");
        CHECK(c[1].attrs == 0, "SGR every attribute off");
        CHECK(c[2].attrs == (APTY_ATTR_UNDERLINE | (2u << APTY_ATTR_UL_SHIFT)) && c[3].attrs == 0 &&
                  c[4].attrs == (APTY_ATTR_UNDERLINE | (5u << APTY_ATTR_UL_SHIFT)),
              "SGR 21, 4:0, 4:5");
        CHECK(c[5].fg == APTY_COLOR_INDEX(196) && c[5].bg == APTY_COLOR_INDEX(21) && c[6].fg == 0 && c[6].bg == 0 && c[7].fg == APTY_COLOR_INDEX(9),
              "SGR 256 colors, 39 / 49, 38:5");
        CHECK(c[8].fg == APTY_COLOR_RGB(255, 0, 7) && c[9].fg == APTY_COLOR_RGB(255, 0, 7) && c[9].attrs == (APTY_ATTR_UNDERLINE | (5u << APTY_ATTR_UL_SHIFT)),
              "SGR out-of-range components clamp, a short 38;2 and 58 change nothing");
        CHECK(c[10].fg == APTY_COLOR_INDEX(12) && c[10].bg == APTY_COLOR_INDEX(11), "SGR 16 colors, bright last wins");
        CHECK(APTY_COLOR_KIND(c[8].fg) == 1 && APTY_COLOR_KIND(c[10].fg) == 2 && APTY_COLOR_KIND(0) == 0, "color kinds");
        feed(s, "\x1b[2J\x1b[H\x1b[44m\x1b[K");
        c = apty_screen_row(s, 0);
        CHECK(c[0].bg == APTY_COLOR_INDEX(4) && c[19].bg == APTY_COLOR_INDEX(4) && c[0].cp == 0, "erasing takes the background color");
        apty_screen_free(s);
    }
    /* modes, replies, OSC */
    s = mk(20, 5, 0, &r);
    if (s) {
        uint32_t m;
        feed(s, "\x1b[?1;1000;1002;1003;1006;1004;2004;2026;12h\x1b[?25l\x1b=");
        m = apty_screen_modes(s);
        CHECK((m & (APTY_MODE_CURSOR_KEYS | APTY_MODE_MOUSE_NORMAL | APTY_MODE_MOUSE_BUTTON | APTY_MODE_MOUSE_ANY | APTY_MODE_MOUSE_SGR | APTY_MODE_FOCUS |
                    APTY_MODE_BRACKETED_PASTE | APTY_MODE_SYNC_OUTPUT | APTY_MODE_CURSOR_BLINK | APTY_MODE_KEYPAD_APP)) ==
                      (APTY_MODE_CURSOR_KEYS | APTY_MODE_MOUSE_NORMAL | APTY_MODE_MOUSE_BUTTON | APTY_MODE_MOUSE_ANY | APTY_MODE_MOUSE_SGR | APTY_MODE_FOCUS |
                       APTY_MODE_BRACKETED_PASTE | APTY_MODE_SYNC_OUTPUT | APTY_MODE_CURSOR_BLINK | APTY_MODE_KEYPAD_APP) &&
                  !(m & APTY_MODE_CURSOR_VISIBLE),
              "DEC private modes on");
        feed(s, "\x1b[?2026$p\x1b[?2026l\x1b[?2026$p\x1b[?9999$p\x1b[4$p");
        CHECK(!strcmp(r.buf, "\x1b[?2026;1$y\x1b[?2026;2$y\x1b[?9999;0$y\x1b[4;2$y") && !(apty_screen_modes(s) & APTY_MODE_SYNC_OUTPUT),
              "DECRQM for ?2026 (set, reset), an unknown mode, IRM");
        CHECK(r.calls == 4, "four DECRQM queries, four reply calls");
        r.n = 0;
        r.calls = 0;
        feed(s, "\x1b[?2026$p");
        CHECK(r.calls == 1 && !strcmp(r.buf, "\x1b[?2026;2$y"), "DECRQM: the whole ESC [ ? 2026 ; 2 $ y in one reply call");
        r.n = 0;
        r.calls = 0;
        feed(s, "\x1b[1$p\x1b[?1$p");
        CHECK(r.calls == 2 && !strcmp(r.buf, "\x1b[1;0$y\x1b[?1;1$y"), "DECRQM: an unknown ANSI mode, DECCKM, one call each");
        r.n = 0;
        r.calls = 0;
        feed(s, "\x1b[2;3r\x1b[?6h\x1b[2;4H\x1b[6n\x1b[?6n\x1b[>c\x1b[18t\x1b[0c");
        CHECK(!strcmp(r.buf, "\x1b[2;4R\x1b[?2;4R\x1b[>1;10;0c\x1b[8;5;20t\x1b[?62;22c"), "CPR with DECOM, DECXCPR, DA2, XTWINOPS 18, DA1");
        CHECK(r.calls == 5, "CPR, DECXCPR, DA2, XTWINOPS 18, DA1: one reply call each");
        feed(s, "\x1b]2;Title \xe6\xa0\x87\x01\x07\x1b]0;\xff\xfeok\x07");
        CHECK(!strcmp(apty_screen_title(s), "\xef\xbf\xbd\xef\xbf\xbdok"), "OSC 0 / 2: controls dropped, bad UTF-8 replaced");
        feed(s, "\x1b]52;c;aGVsbG8=\x07");
        CHECK(r.osc_code == 52 && !strcmp(r.osc, "c;aGVsbG8="), "OSC 52 only reaches the callback");
        feed(s, "\x07\x07");
        CHECK(r.bells == 2, "BEL");
        feed(s, "\x1b]8;id=1;file:///a\x07x\x1b]8;;file:///b\x07y\x1b]8;;file:///a\x07z\x1b]8;;\x07");
        c = apty_screen_row(s, 2);
        CHECK(c && c[3].link_id && c[4].link_id && c[3].link_id == c[5].link_id && c[3].link_id != c[4].link_id &&
                  !strcmp(apty_screen_link(s, c[4].link_id), "file:///b") && apty_screen_link(s, 0) == 0,
              "OSC 8 links, the same URI the same id");
        apty_screen_free(s);
    }
    /* ESC [ m resets the pen as ESC [ 0 m does: the OSC 8 link stays until ESC ] 8 ; ; */
    s = mk(10, 2, 0, 0);
    if (s) {
        feed(s, "\x1b]8;;http://x/\x1b\\\x1b[1;31mA\x1b[mB\x1b[0mC\x1b]8;;\x1b\\D");
        c = apty_screen_row(s, 0);
        CHECK(c && c[0].link_id && c[1].link_id == c[0].link_id && c[2].link_id == c[0].link_id && c[3].link_id == 0 &&
                  !strcmp(apty_screen_link(s, c[0].link_id), "http://x/") && c[0].attrs == APTY_ATTR_BOLD && c[0].fg == APTY_COLOR_INDEX(1) &&
                  c[1].attrs == 0 && c[1].fg == 0 && c[1].bg == 0 && c[2].attrs == 0 && c[2].fg == 0 && c[2].bg == 0 && c[3].attrs == 0,
              "ESC [ m and ESC [ 0 m keep the OSC 8 link, ESC ] 8 ; ; ends it");
        apty_screen_free(s);
    }
    /* screens */
    s = mk(10, 3, 0, &r);
    if (s) {
        feed(s, "main\x1b[?1049h");
        CHECK((apty_screen_modes(s) & APTY_MODE_ALT_SCREEN) && !strcmp(text(s, 0), ""), "?1049 enters a clear alternate screen");
        feed(s, "\x1b[1;31malt\x1b[?1049l");
        CHECK(!strcmp(text(s, 0), "main\n") && cursor_is(s, 4, 0) && !(apty_screen_modes(s) & APTY_MODE_ALT_SCREEN), "?1049 restores the main screen");
        feed(s, "\x1b[?47hx\x1b[?47l\x1b[?47h");
        CHECK(!strcmp(text(s, 0), "    xlt\n"), "?47 keeps the alternate screen");
        feed(s, "\x1b[?1047l\x1b[?1047h");
        CHECK(!strcmp(text(s, 0), ""), "?1047 clears it on leaving");
        feed(s, "\x1b[?1047l\x1b[?1048h\x1b[3;3H\x1b[?1048lQ");
        CHECK(!strcmp(text(s, 0), "main Q\n"), "?1048 saves and restores the cursor");
        apty_screen_free(s);
    }
    /* scrollback ring, dirty rows */
    s = mk(8, 3, 16, &r);
    if (s) {
        char line[16];
        int i;
        for (i = 0; i < 40; i++) {
            snprintf(line, sizeof line, "%d\r\n", i);
            feed(s, line);
        }
        c = apty_screen_scrollback_row(s, 0);
        CHECK(apty_screen_scrollback_count(s) == 16 && c && c[0].cp == '2' && c[1].cp == '2' && apty_screen_scrollback_row(s, 16) == 0,
              "the scrollback keeps the last 16 rows");
        feed(s, "\x1b[?1049hA\r\nB\r\nC\r\nD\r\n\x1b[?1049l");
        CHECK(apty_screen_scrollback_count(s) == 16, "the alternate screen adds nothing to the scrollback");
        apty_screen_clear_dirty(s);
        g0 = apty_screen_row_gen(s, 1);
        feed(s, "\x1b[2;1Hx");
        CHECK(!apty_screen_is_dirty(s, 0) && apty_screen_is_dirty(s, 1) && !apty_screen_is_dirty(s, 2), "only the changed row is dirty");
        g1 = apty_screen_row_gen(s, 1);
        CHECK(g1 > g0 && apty_screen_row_gen(s, 9) == 0, "row generations grow");
        feed(s, "\x1b[3J");
        CHECK(apty_screen_scrollback_count(s) == 0, "ED 3 clears the scrollback");
        apty_screen_free(s);
    }
    /* resizing */
    s = mk(10, 5, 10, &r);
    if (s) {
        feed(s, "\x1b[?1049hhello\xe4\xb8\xad\x1b[5;1Hlast");
        CHECK(apty_screen_resize(s, 6, 2) == APTY_OK && !strcmp(text(s, 0), "\nlast\n") && cursor_is(s, 4, 1), "resizing the alternate screen keeps the cursor row");
        feed(s, "\x1b[?1049l");
        CHECK(screen_ok(s), "the main screen after the resize");
        CHECK(apty_screen_resize(s, 0, 5) == APTY_ERR_ARG && apty_screen_resize(s, 1001, 5) == APTY_ERR_LIMIT, "resize limits");
        for (y = 1; y <= 30; y += 7) {
            CHECK(apty_screen_resize(s, (uint16_t)y, (uint16_t)(y % 5 + 1)) == APTY_OK && screen_ok(s), "resize keeps the invariants");
        }
        apty_screen_free(s);
    }
    /* arguments */
    {
        apty_screen_opts o;
        memset(&o, 0, sizeof o);
        o.cols = 0;
        o.rows = 3;
        CHECK(apty_screen_new(&o, &s) == APTY_ERR_ARG && s == 0, "apty_screen_new: one dimension");
        o.cols = 3;
        o.scrollback = 100001;
        CHECK(apty_screen_new(&o, &s) == APTY_ERR_LIMIT, "apty_screen_new: scrollback limit");
        CHECK(apty_screen_new(0, &s) == APTY_OK && apty_screen_cols(s) == 80 && apty_screen_rows(s) == 24, "apty_screen_new: defaults");
        apty_screen_free(s);
        CHECK(apty_screen_row(0, 0) == 0 && apty_screen_title(0)[0] == 0 && apty_screen_dump_text(0, 0, 0, 0) == APTY_ERR_ARG, "NULL screens");
        CHECK(!strcmp(apty_strerror(APTY_ERR_NOT_FOUND), "no such program or directory") && !strcmp(apty_version(), APTY_VERSION), "texts");
    }
}

/* ------------------------------------------------------------------ split feeding, fuzzing */

static uint32_t g_rng = 0x2545F491u;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static void feed_split(apty_screen *s, const unsigned char *d, size_t n, int mode)
{
    size_t i = 0;
    while (i < n) {
        size_t k = mode == 1 ? 1 : 1 + rnd() % 37;
        if (k > n - i) k = n - i;
        apty_screen_feed(s, d + i, k);
        i += k;
    }
}

static const char *const SEEDS[] = {
    "\x1b[31mred\x1b[0m \xe4\xb8\xad\xe6\x96\x87 \xf0\x9f\x98\x80\r\n",
    "\x1b[2J\x1b[H\x1b[?1049h\x1b[1;24r\x1b[4l\x1b[?7h\x1b[?25l",
    "\x1b[38;2;10;20;30;48:2::1:2:3;4:3;58:5:7mX\x1b[m",
    "\x1b]0;title\x07\x1b]8;;http://x/\x1b\\link\x1b]8;;\x1b\\\x1b]7;file:///tmp\x07",
    "\x1bP1$qm\x1b\\\x1b^pm\x1b\\\x1b_apc\x1b\\\x1bXsos\x1b\\",
    "a\tb\x1b[3g\x1bH\x1b[2I\x1b[Z\x1b[5b",
    "\x1b[3;5r\x1b[?6h\x1b[2;2H\x1b[2L\x1b[3M\x1b[2@\x1b[4P\x1b[3X\x1b[2S\x1b[3T",
    "\x1b" "7\x1b[10;10H\x1b" "8\x1b[s\x1b[u\x1b" "D\x1b" "M\x1b" "E\x1b" "c",
    "\xc0\xaf\xed\xa0\x80\xf4\x90\x80\x80\xe4\xb8\x1b[m\xf0\x9f\x98",
    "\x1b[6n\x1b[5n\x1b[c\x1b[>c\x1b[18t\x1b[?2026$p\x1b[?2026h\x1b[?2026l",
    "\x1b(0lqqk\nx  x\nmqqj\x1b(B\x0e\x0f",
    "\x1b[?47h\x1b[?1047h\x1b[?1048h\x1b[?1048l\x1b[?1047l\x1b[?47l",
    "\xe4\xb8\xad\xe4\xb8\xad\xe4\xb8\xad\xe4\xb8\xad\xe4\xb8\xad\xe4\xb8\xad\b\b\b\x1b[2D\xe6\x96\x87x",
    "\x1b#8\x1b[1;1H\x1b[J\x1b[1J\x1b[2K\x1b[1K",
    "\x1b]8;;u:1\x07A\xe4\xb8\xad\x1b]8;;u:2\x07B\x1b[2@\x1b[P\x1b[3J\x1b]8;;\x07\x1b[S\x1b[2X",
};

static const unsigned char SPICE[] = {0x1b, '[', ']', 'P', ';', ':', '?', '>', 0x07, 0x18, 0x1a, 0x9c, 0xc3, 0xe4, 0xf0, 0x80, 0xbf, '0',
                                      '1', '9', 'm', 'H', 'J', 'K', 'r', 'h', 'l', '@', 'L', 'M', '\r', '\n', '\b', '\t', 0x7f, 0xff};

static size_t mutate(unsigned char *out, size_t cap)
{
    size_t n = 0, k, i;
    unsigned parts = 1 + rnd() % 4, muts = rnd() % 9;
    for (k = 0; k < parts; k++) {
        const char *sd = SEEDS[rnd() % (sizeof SEEDS / sizeof SEEDS[0])];
        size_t l = strlen(sd);
        if (n + l < cap) {
            memcpy(out + n, sd, l);
            n += l;
        }
    }
    for (k = 0; k < muts && n > 0; k++) {
        size_t at = rnd() % n;
        switch (rnd() % 7) {
        case 0: out[at] ^= (unsigned char)(1u << (rnd() % 8)); break;
        case 1:
        case 2:
            if (n + 1 < cap) {
                memmove(out + at + 1, out + at, n - at);
                out[at] = SPICE[rnd() % sizeof SPICE];
                n++;
            }
            break;
        case 3:
            memmove(out + at, out + at + 1, n - at - 1);
            n--;
            break;
        case 4: /* a long OSC, a long CSI or a long DCS */
            {
                size_t len = 100 + rnd() % 5000;
                const char *head = rnd() % 3 == 0 ? "\x1b]2;" : rnd() % 2 ? "\x1bPq" : "\x1b[";
                size_t h = strlen(head);
                if (n + len + h + 1 < cap) {
                    memmove(out + at + len + h, out + at, n - at);
                    memcpy(out + at, head, h);
                    for (i = 0; i < len; i++) out[at + h + i] = head[1] == '[' ? (unsigned char)(i % 2 ? ';' : '0' + rnd() % 10) : (unsigned char)('A' + i % 26);
                    n += len + h;
                }
            }
            break;
        case 5: n = at; break;
        default: out[at] = (unsigned char)rnd(); break;
        }
    }
    return n;
}

static void on_vt_check(void *u, const apty_vt_event *e)
{
    int *bad = (int *)u;
    if (e->nparams > APTY_VT_MAX_PARAMS || e->len > APTY_VT_STRING_MAX || e->ninter > 2 || (e->kind == APTY_VT_PRINT && e->cp > 0x10FFFF)) *bad = 1;
}

static void test_split_and_fuzz(long fuzz)
{
    static unsigned char buf[65536];
    apty_screen *a, *b, *c;
    apty_vt *v = 0;
    int vt_bad = 0, inv_bad = 0, split_bad = 0;
    long i, resizes = 0, feed_allocs = 0;
    size_t total = 0, k;
    /* every seed, then all of them: whole, one byte at a time, random pieces */
    for (k = 0; k <= sizeof SEEDS / sizeof SEEDS[0]; k++) {
        size_t n = 0, j;
        if (k < sizeof SEEDS / sizeof SEEDS[0]) {
            n = strlen(SEEDS[k]);
            memcpy(buf, SEEDS[k], n);
        } else {
            for (j = 0; j < sizeof SEEDS / sizeof SEEDS[0]; j++) {
                memcpy(buf + n, SEEDS[j], strlen(SEEDS[j]));
                n += strlen(SEEDS[j]);
            }
        }
        a = mk(30, 8, 20, 0);
        b = mk(30, 8, 20, 0);
        c = mk(30, 8, 20, 0);
        if (!a || !b || !c) return;
        apty_screen_feed(a, buf, n);
        feed_split(b, buf, n, 1);
        feed_split(c, buf, n, 2);
        CHECK(same_screen(a, b) && same_screen(a, c), "one byte at a time and random pieces give the same cells as all at once");
        apty_screen_free(a);
        apty_screen_free(b);
        apty_screen_free(c);
    }
    CHECK(apty_vt_new(on_vt_check, &vt_bad, &v) == APTY_OK, "apty_vt_new for fuzzing");
    counting(1);
    for (i = 0; i < fuzz; i++) {
        size_t n = mutate(buf, sizeof buf);
        uint16_t cols = (uint16_t)(1 + rnd() % 120), rows = (uint16_t)(1 + rnd() % 40);
        long before;
        total += n;
        a = mk(cols, rows, rnd() % 3 ? rnd() % 64 : 0, 0);
        if (!a) {
            inv_bad = 1;
            break;
        }
        if (i % 16 == 0) { /* split against whole, the same screen size */
            b = mk(cols, rows, 64, 0);
            c = mk(cols, rows, 64, 0);
            if (b && c) {
                apty_screen_feed(b, buf, n);
                feed_split(c, buf, n, 2);
                if (!same_screen(b, c)) split_bad = 1;
            }
            apty_screen_free(b);
            apty_screen_free(c);
        }
        {
            size_t off = 0;
            while (off < n) {
                size_t piece = 1 + rnd() % 257;
                if (piece > n - off) piece = n - off;
                before = g_total;
                apty_screen_feed(a, buf + off, piece);
                feed_allocs += g_total - before;
                off += piece;
                if (rnd() % 8 == 0) {
                    apty_screen_resize(a, (uint16_t)(1 + rnd() % 150), (uint16_t)(1 + rnd() % 50));
                    resizes++;
                }
            }
        }
        if (!screen_ok(a)) {
            if (!inv_bad) printf("  invariant broken by input %ld (%u x %u)\n", i, cols, rows);
            inv_bad = 1;
        }
        if (v) apty_vt_feed(v, buf, n);
        apty_screen_free(a);
    }
    counting(0);
    apty_vt_free(v);
    CHECK(g_live == 0, "no allocation left after fuzzing");
    CHECK(!inv_bad, "fuzzing: cursor inside, wide characters whole, valid UTF-8 after every input");
    CHECK(!split_bad, "fuzzing: random pieces give the same screen as all at once");
    CHECK(!vt_bad, "fuzzing: apty_vt events within their limits");
    CHECK(feed_allocs == 0, "no allocation while feeding");
    printf("fuzz: %ld inputs, %lu bytes, %ld resizes in between, every invariant held\n", fuzz, (unsigned long)total, resizes);
}

/* ------------------------------------------------------------------ OSC 8 links under pressure */

static void link_seq(char *out, size_t cap, unsigned k) /* link "u:k", then the character U+E000 + k */
{
    char ch[5];
    int n = apty__utf8_put(0xE000u + k, ch);
    ch[n] = 0;
    snprintf(out, cap, "\x1b]8;;u:%u\x1b\\%s", k, ch);
}

/* every cell written with U+E000 + k that has a link still names u:k */
static int links_name_their_uri(const apty_screen *s)
{
    uint16_t x, cols = apty_screen_cols(s), rows = apty_screen_rows(s);
    uint32_t i, nsb = apty_screen_scrollback_count(s);
    char want[32];
    for (i = 0; i < nsb + rows; i++) {
        const apty_cell *r = i < nsb ? apty_screen_scrollback_row(s, i) : apty_screen_row(s, (uint16_t)(i - nsb));
        for (x = 0; r && x < cols; x++) {
            const char *got;
            if (!r[x].link_id || r[x].cp < 0xE000u || r[x].cp >= 0xE000u + 6400u) continue;
            got = apty_screen_link(s, r[x].link_id);
            snprintf(want, sizeof want, "u:%u", (unsigned)(r[x].cp - 0xE000u));
            if (!got || strcmp(got, want)) return 0;
        }
    }
    return 1;
}

static void test_links(void)
{
    static const char *const OPS[] = {"\r\n", "\x1b[2@", "\x1b[3P", "\x1b[2X", "\x1b[K", "\x1b[1K", "\x1b[J", "\x1b[1J", "\x1b[2J", "\x1b[3J",
                                      "\x1b[L", "\x1b[2M", "\x1b[S", "\x1b[2T", "\x1bM", "\x1b[H", "\x1b[?1049h", "\x1b[?1049l", "\x1b[?47h",
                                      "\x1b[?1047l", "\x1b#8", "\x1b" "7", "\x1b" "8", "\x1b[2;4r", "\x1b[r", "\x1b" "c", "\xe4\xb8\xad",
                                      "\x1b[4h", "\x1b[4l", "\x1b[?7l", "\x1b[?7h", "\x1b]8;;\x1b\\", "x"};
    apty_screen *s;
    const apty_cell *c;
    char seq[160], want[64];
    unsigned i, y, bad = 0, zero = 0, step, k, next = 0;
    long before, allocs;
    counting(1);
    /* more URIs than ids on one screen */
    s = mk(12, APTY_SCREEN_LINKS + 10, 0, 0);
    if (s) {
        before = g_total;
        for (i = 0; i < APTY_SCREEN_LINKS + 8u; i++) {
            snprintf(seq, sizeof seq, "\x1b]8;;https://x.example/%u\x1b\\L%u\x1b]8;;\x1b\\\r\n", i, i);
            feed(s, seq);
        }
        allocs = g_total - before;
        for (y = 0; y < APTY_SCREEN_LINKS + 8u; y++) {
            const char *got;
            c = apty_screen_row(s, (uint16_t)y);
            snprintf(want, sizeof want, "https://x.example/%u", y);
            got = c && c[0].link_id ? apty_screen_link(s, c[0].link_id) : 0;
            if (y < APTY_SCREEN_LINKS) bad += !got || strcmp(got, want) || c[1].link_id != c[0].link_id;
            else zero += !c || c[0].link_id != 0;
        }
        CHECK(!bad && !zero && allocs == 0 && apty__screen_links_ok(s),
              "OSC 8: 64 URIs on one screen keep their ids and targets; 8 more get no link (link_id 0); no allocation");
        feed(s, "\x1b[2J\x1b]8;;https://new.example/\x1b\\N\x1b]8;;\x1b\\");
        c = apty_screen_row(s, APTY_SCREEN_LINKS + 8u);
        CHECK(c && c[0].cp == 'N' && c[0].link_id && apty_screen_link(s, c[0].link_id) && !strcmp(apty_screen_link(s, c[0].link_id), "https://new.example/") &&
                  apty__screen_links_ok(s) && g_total == before,
              "OSC 8: after ED 2 the ids are free again, a new URI gets one");
        apty_screen_free(s);
    }
    /* rows that leave the scrollback give their ids back */
    s = mk(12, 4, 8, 0);
    if (s) {
        before = g_total;
        for (i = 0; i < 3u * APTY_SCREEN_LINKS; i++) {
            link_seq(seq, sizeof seq, i);
            feed(s, seq);
            feed(s, "\x1b]8;;\x1b\\\r\n");
        }
        allocs = g_total - before;
        bad = 0;
        for (i = 0; i < apty_screen_scrollback_count(s); i++) bad += apty_screen_scrollback_row(s, i)[0].link_id == 0;
        CHECK(apty_screen_scrollback_count(s) == 8 && !bad && links_name_their_uri(s) && apty__screen_links_ok(s) && allocs == 0,
              "OSC 8: 192 URIs through 4 rows and 8 of scrollback: evicted rows free their ids, every kept row still has its own");
        apty_screen_free(s);
    }
    /* random erasing, scrolling, inserting, deleting, screens, resets, resizes: targets never change */
    s = mk(20, 6, 10, 0);
    bad = 0;
    zero = 0;
    for (step = 0; s && step < 20000u; step++) {
        k = rnd() % 4;
        if (k == 0) {
            link_seq(seq, sizeof seq, next < 6400u ? next++ : rnd() % 6400u);
            feed(s, seq);
        } else if (k == 1) {
            link_seq(seq, sizeof seq, rnd() % (next ? next : 1u));
            feed(s, seq);
        } else if (k == 2 && rnd() % 64 == 0) {
            apty_screen_resize(s, (uint16_t)(1 + rnd() % 30), (uint16_t)(1 + rnd() % 9));
        } else {
            feed(s, OPS[rnd() % (sizeof OPS / sizeof OPS[0])]);
        }
        if (!links_name_their_uri(s)) bad++;
        if (!apty__screen_links_ok(s)) zero++;
    }
    CHECK(s && !bad && !zero, "OSC 8: 20000 random steps, every linked cell keeps its URI and the counts stay exact");
    apty_screen_free(s);
    counting(0);
    CHECK(g_live == 0, "OSC 8 tests: no allocation left");
}

/* ------------------------------------------------------------------ allocation failures */

static void test_alloc_failures(void)
{
    apty_screen *s = 0;
    apty_vt *v = 0;
    char *t = 0, before[4096];
    size_t n;
    long at;
    int rc, all_nomem = 1, intact = 1;
    counting(1);
    for (at = 1;; at++) {
        g_fail_at = at;
        rc = apty_screen_new(0, &s);
        g_fail_at = 0;
        if (rc == APTY_OK) break;
        if (rc != APTY_ERR_NOMEM || s || g_live) all_nomem = 0;
    }
    CHECK(all_nomem && at > 1, "apty_screen_new: every allocation failure is APTY_ERR_NOMEM, nothing leaks");
    feed(s, "keep \xe4\xb8\xad\r\nme");
    snprintf(before, sizeof before, "%s", text(s, 0));
    for (at = 1;; at++) {
        g_fail_at = at;
        rc = apty_screen_resize(s, 40, 10);
        g_fail_at = 0;
        if (rc == APTY_OK) break;
        if (rc != APTY_ERR_NOMEM) all_nomem = 0;
        if (strcmp(text(s, 0), before) || !screen_ok(s)) intact = 0;
    }
    CHECK(all_nomem && intact && at > 1, "apty_screen_resize: a failure leaves the screen as it was");
    g_fail_at = 1;
    rc = apty_screen_dump_text(s, 0, &t, &n);
    g_fail_at = 0;
    CHECK(rc == APTY_ERR_NOMEM && t == 0, "apty_screen_dump_text: APTY_ERR_NOMEM");
    apty_screen_free(s);
    g_fail_at = 1;
    rc = apty_vt_new(on_event, 0, &v);
    g_fail_at = 0;
    CHECK(rc == APTY_ERR_NOMEM && v == 0, "apty_vt_new: APTY_ERR_NOMEM");
    CHECK(g_live == 0, "allocation failures: nothing leaks");
    counting(0);
}

/* ------------------------------------------------------------------ real terminals */

typedef struct term {
    apty_proc *p;
    apty_screen *s;
    int eof;
} term;

static void term_reply(void *u, const char *d, size_t n)
{
    term *t = (term *)u;
    if (t->p) apty_write(t->p, d, n, 0);
}

static int g_env_mode = APTY_ENV_MERGE;

static int term_start(term *t, const char *const *argv, const char *cwd, const char *const *env, int *os_error)
{
    apty_spawn_opts o;
    apty_screen_opts so;
    int rc;
    memset(t, 0, sizeof *t);
    memset(&so, 0, sizeof so);
    so.cols = 80;
    so.rows = 24;
    so.reply = term_reply;
    so.user = t;
    if (apty_screen_new(&so, &t->s) != APTY_OK) return APTY_ERR_NOMEM;
    memset(&o, 0, sizeof o);
    o.argv = argv;
    o.cwd = cwd;
    o.env = env;
    o.env_mode = g_env_mode;
    rc = apty_spawn(&o, &t->p, os_error);
    if (rc) {
        apty_screen_free(t->s);
        t->s = 0;
    }
    return rc;
}

static void term_pump(term *t)
{
    char b[8192];
    size_t got;
    int rc;
    while ((rc = apty_read(t->p, b, sizeof b, &got)) == APTY_OK) apty_screen_feed(t->s, b, got);
    if (rc == APTY_EOF) t->eof = 1;
}

/* waits until the screen shows needle (NULL: until the output ends) */
static int term_wait(term *t, const char *needle, int ms)
{
    double end = now_ms() + ms;
    unsigned ev;
    while (now_ms() < end) {
        term_pump(t);
        if (needle && strstr(text(t->s, APTY_DUMP_SCROLLBACK), needle)) return 1;
        if (t->eof) return needle == 0;
        apty_poll(t->p, 50, &ev);
    }
    term_pump(t);
    return needle ? strstr(text(t->s, APTY_DUMP_SCROLLBACK), needle) != 0 : t->eof;
}

static void term_end(term *t)
{
    apty_close(t->p);
    apty_screen_free(t->s);
    t->p = 0;
    t->s = 0;
}

static int helper_run(const char *mode, const char *arg, const char *cwd, const char *const *env, const char *needle, int *code)
{
    const char *av[5];
    term t;
    int ok;
    av[0] = g_self;
    av[1] = "--helper";
    av[2] = mode;
    av[3] = arg;
    av[4] = 0;
    if (term_start(&t, av, cwd, env, 0) != APTY_OK) return 0;
    ok = term_wait(&t, needle, 15000) && term_wait(&t, 0, 15000);
    if (code) ok = ok && apty_wait(t.p, 5000, code) == APTY_OK;
    if (!ok) printf("  helper %s screen:\n%s", mode, text(t.s, APTY_DUMP_SCROLLBACK));
    term_end(&t);
    return ok;
}

static void test_pty(void)
{
    const char *av[6];
    const char *env[3];
    char dir[1100];
    term t;
    int rc, code = -1, oserr = 0;
    long h0, h1, pid, gpid;
    double t0, t1;
    unsigned ev;
    if (!apty_backend_available()) {
        printf("pty: %s not available on this system, skipped\n", apty_backend_name());
        return;
    }
    /* output, environment, working directory, exit codes */
    env[0] = "APTY_TEST_VAR=h\xc3\xa9llo \xe4\xb8\x96\xe7\x95\x8c";
    env[1] = "TERM=apty-test";
    env[2] = 0;
    CHECK(helper_run("env", "APTY_TEST_VAR", 0, env, "VAR=h\xc3\xa9llo \xe4\xb8\x96\xe7\x95\x8c", &code) && code == 0,
          "environment passes through (UTF-8)");
    CHECK(helper_run("env", "TERM", 0, env, "VAR=apty-test", 0), "an explicit TERM wins");
    CHECK(helper_run("env", "COLORTERM", 0, 0, "VAR=truecolor", 0) && helper_run("env", "TERM", 0, 0, "VAR=xterm-256color", 0),
          "TERM and COLORTERM by default");
    snprintf(dir, sizeof dir, "%s/\xe7\x9b\xae\xe5\xbd\x95 dir", g_work);
    make_dir(dir);
    CHECK(helper_run("cwd", "-", dir, 0, "\xe7\x9b\xae\xe5\xbd\x95 dir", &code) && code == 0, "the working directory (UTF-8, a space)");
    CHECK(helper_run("exit", "0", 0, 0, 0, &code) && code == 0, "exit code 0");
    CHECK(helper_run("exit", "7", 0, 0, 0, &code) && code == 7, "exit code 7");
    /* the end of the output and the exit come in either order (Linux closes the terminal before the
     * exit status shows; a program can close it and go on): after EOF the exit code is still there */
    {
        int i, good = 0, started = 0;
        for (i = 0; i < EXIT_ROUNDS; i++) {
            av[0] = g_self;
            av[1] = "--helper";
            av[2] = i % 2 ? "close-exit" : "exit";
            av[3] = i % 2 ? "100" : "7";
            av[4] = 0;
            if (term_start(&t, av, 0, 0, 0) != APTY_OK) continue;
            started++;
            if (term_wait(&t, 0, 15000) && apty_wait(t.p, 5000, &code) == APTY_OK && code == 7) good++;
            term_end(&t);
        }
        CHECK(started == EXIT_ROUNDS && good == EXIT_ROUNDS,
              "exit 7, and closing the terminal 100 ms before exit 7: after EOF apty_wait gets 7, every round");
        printf("pty: %d of %d programs gave exit code 7 after EOF (half closed their terminal first)\n", good, EXIT_ROUNDS);
    }
#ifdef _WIN32
    /* one variable for Windows: APTY_DEMO_\u00c9 and APTY_DEMO_\u00e9; the last one given wins, merged or alone */
    {
        static const char *const ab[3] = {"APTY_DEMO_\xc3\x89=first", "APTY_DEMO_\xc3\xa9=last", 0};
        static const char *const ba[3] = {"APTY_DEMO_\xc3\xa9=first", "APTY_DEMO_\xc3\x89=last", 0};
        int good = 0;
        good += helper_run("env", "APTY_DEMO_%C3%89", 0, ab, "VAR=last", 0);
        good += helper_run("env", "APTY_DEMO_%C3%A9", 0, ba, "VAR=last", 0);
        g_env_mode = APTY_ENV_REPLACE;
        good += helper_run("env", "APTY_DEMO_%C3%A9", 0, ab, "VAR=last", 0);
        good += helper_run("env", "APTY_DEMO_%C3%89", 0, ba, "VAR=last", 0);
        g_env_mode = APTY_ENV_MERGE;
        CHECK(good == 4, "Windows: names that differ only in non-ASCII case are one variable, the last wins (both orders, merged and alone)");
    }
#endif
    /* a program that writes a few KiB and exits at once: all of its last frame, then EOF, then 7 */
    av[0] = g_self;
    av[1] = "--helper";
    av[2] = "final-frame";
    av[3] = "200";
    av[4] = 0;
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the final-frame helper");
    if (rc == APTY_OK) {
        char b[8192];
        size_t got, bytes = 0;
        int r2 = APTY_WOULDBLOCK;
        t0 = now_ms();
        while (now_ms() - t0 < 15000.0) {
            while ((r2 = apty_read(t.p, b, sizeof b, &got)) == APTY_OK) {
                bytes += got;
                apty_screen_feed(t.s, b, got);
            }
            if (r2 != APTY_WOULDBLOCK) break;
            apty_poll(t.p, 200, &ev);
        }
        t1 = now_ms();
        code = -1;
        CHECK(r2 == APTY_EOF && strstr(text(t.s, APTY_DUMP_SCROLLBACK), "FINAL-FRAME-OK") && apty_wait(t.p, 5000, &code) == APTY_OK && code == 7 &&
                  t1 - t0 < 10000.0,
              "a program that exits right after writing: its last frame whole (the marker), then EOF, exit code 7, in time");
        printf("pty: final frame of a program that exits at once: %lu bytes, EOF after %.1f ms, exit code %d\n", (unsigned long)bytes, t1 - t0, code);
        term_end(&t);
    }
    /* waiting first and reading later: a macOS program cannot exit before its output is read */
    {
        int i, good = 0;
        for (i = 0; i < 2; i++) {
            av[0] = g_self;
            av[1] = "--helper";
            av[2] = "final-frame";
            av[3] = "5";
            av[4] = 0;
            code = -1;
            if (i > good || term_start(&t, av, 0, 0, 0) != APTY_OK) break; /* no wait without limit after a failed one */
            if (apty_wait(t.p, i ? -1 : 10000, &code) == APTY_OK && code == 7 && apty_poll(t.p, 1000, &ev) == APTY_OK && (ev & APTY_POLL_READ) &&
                term_wait(&t, 0, 5000) && strstr(text(t.s, APTY_DUMP_SCROLLBACK), "line 0000 of") && strstr(text(t.s, APTY_DUMP_SCROLLBACK), "FINAL-FRAME-OK"))
                good++;
            term_end(&t);
        }
        CHECK(good == 2, "apty_wait before any apty_read (10 s, then no limit): exit code 7, then the whole output, then EOF");
    }
    /* the exit wakes apty_poll once, then it waits for the end of the output: no spinning */
    av[0] = g_self;
    av[1] = "--helper";
    av[2] = "exit";
    av[3] = "0";
    av[4] = 0;
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the exit helper for apty_poll");
    if (rc == APTY_OK) {
        int polls = 0;
        while (!t.eof && polls < 1000) {
            apty_poll(t.p, 10000, &ev);
            term_pump(&t);
            polls++;
        }
        CHECK(t.eof && polls < 50 && apty_wait(t.p, 5000, &code) == APTY_OK && code == 0,
              "apty_poll (10 s) until EOF: a few wake-ups, no busy loop; then the exit code, the exit before or after EOF");
        printf("pty: a program's end took %d apty_poll calls to reach EOF\n", polls);
        term_end(&t);
    }
    /* arguments by the CommandLineToArgvW rules: spaces, quotes, trailing backslashes, empty */
    {
        const char *aa[10];
        aa[0] = g_self;
        aa[1] = "--helper";
        aa[2] = "argv";
        aa[3] = "a b";
        aa[4] = "say \"hi\"";
        aa[5] = "trail\\";
        aa[6] = "back\\\"q";
        aa[7] = "";
        aa[8] = "x\\\\ y\\";
        aa[9] = 0;
        rc = term_start(&t, aa, 0, 0, 0);
        CHECK(rc == APTY_OK, "term_start: the argv helper");
        if (rc == APTY_OK) {
            const char *s;
            term_wait(&t, 0, 15000);
            s = text(t.s, APTY_DUMP_SCROLLBACK);
            CHECK(strstr(s, "ARG1=[a b]") && strstr(s, "ARG2=[say \"hi\"]") && strstr(s, "ARG3=[trail\\]") && strstr(s, "ARG4=[back\\\"q]") &&
                      strstr(s, "ARG5=[]") && strstr(s, "ARG6=[x\\\\ y\\]") && strstr(s, "ARGC=6"),
                  "arguments arrive exactly: spaces, quotes, backslashes before a quote and at the end, an empty one");
            if (!strstr(s, "ARGC=6")) printf("  argv helper screen:\n%s", s);
            term_end(&t);
        }
    }
    /* errors */
    av[0] = "apty-no-such-program-0815";
    av[1] = 0;
    rc = term_start(&t, av, 0, 0, &oserr);
    CHECK(rc == APTY_ERR_NOT_FOUND && oserr != 0, "a missing program: APTY_ERR_NOT_FOUND and the OS error");
    if (rc == APTY_OK) term_end(&t);
    av[0] = g_self;
    av[1] = "--helper";
    av[2] = "exit";
    av[3] = "0";
    av[4] = 0;
    snprintf(dir, sizeof dir, "%s/no-such-dir", g_work);
    rc = term_start(&t, av, dir, 0, &oserr);
    CHECK(rc == APTY_ERR_NOT_FOUND, "a missing working directory: APTY_ERR_NOT_FOUND");
    if (rc == APTY_OK) term_end(&t);
    {
        apty_spawn_opts o;
        apty_proc *p = 0;
        memset(&o, 0, sizeof o);
        CHECK(apty_spawn(&o, &p, 0) == APTY_ERR_ARG && apty_spawn(0, &p, 0) == APTY_ERR_ARG, "apty_spawn: no program");
        o.argv = av;
        o.cols = 1001;
        o.rows = 5;
        CHECK(apty_spawn(&o, &p, 0) == APTY_ERR_LIMIT, "apty_spawn: size limit");
        o.cols = 0;
        CHECK(apty_spawn(&o, &p, 0) == APTY_ERR_ARG, "apty_spawn: one dimension");
        env[0] = "NOEQUALS";
        env[1] = 0;
        o.rows = 0;
        o.env = env;
        CHECK(apty_spawn(&o, &p, 0) == APTY_ERR_ARG, "apty_spawn: an environment entry without =");
    }
    /* UTF-8 both ways */
    av[2] = "echo";
    av[3] = 0;
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the echo helper");
    if (rc == APTY_OK) {
        CHECK(term_wait(&t, "READY", 15000), "echo helper ready");
        WRITEL(t.p, "\xe4\xbd\xa0\xe5\xa5\xbd h\xc3\xa9llo \xe2\x9c\x93\r");
        CHECK(term_wait(&t, "ECHO:\xe4\xbd\xa0\xe5\xa5\xbd h\xc3\xa9llo \xe2\x9c\x93", 15000), "UTF-8 typed in comes back");
        CHECK(term_wait(&t, 0, 15000) && apty_wait(t.p, 5000, &code) == APTY_OK && code == 0, "echo helper ends");
        term_end(&t);
    }
    /* resizing */
    av[2] = "size";
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the size helper");
    if (rc == APTY_OK) {
        CHECK(term_wait(&t, "SIZE 80x24", 15000), "the program sees 80 x 24");
        CHECK(apty_resize(t.p, 100, 30) == APTY_OK && apty_screen_resize(t.s, 100, 30) == APTY_OK, "apty_resize");
        WRITEL(t.p, "\r");
        CHECK(term_wait(&t, "SIZE 100x30", 15000), "the program sees 100 x 30");
        CHECK(apty_resize(t.p, 0, 5) == APTY_ERR_ARG, "apty_resize: no columns");
        term_end(&t);
    }
    /* Ctrl+C */
    av[2] = "wait-int";
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the wait-int helper");
    if (rc == APTY_OK) {
        CHECK(term_wait(&t, "READY", 15000), "wait-int helper ready");
        CHECK(apty_signal(t.p, APTY_SIG_INT) == APTY_OK, "APTY_SIG_INT");
        CHECK(apty_wait(t.p, 10000, &code) == APTY_OK && code == 42, "the program got Ctrl+C (exit 42)");
        term_wait(&t, 0, 5000);
        CHECK(strstr(text(t.s, APTY_DUMP_SCROLLBACK), "GOT-INT") != 0, "its handler ran");
        term_end(&t);
    }
    /* killing */
    av[2] = "sleep";
    av[3] = "60";
    av[4] = 0;
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the sleep helper");
    if (rc == APTY_OK) {
        CHECK(term_wait(&t, "SLEEPING", 15000), "sleep helper ready");
        CHECK(apty_wait(t.p, 0, &code) == APTY_TIMEOUT && apty_poll(t.p, 0, &ev) == APTY_TIMEOUT, "still running: wait and poll time out");
        t0 = now_ms();
        CHECK(apty_kill(t.p) == APTY_OK && apty_wait(t.p, 5000, &code) == APTY_OK && code == 137, "apty_kill: exit code 137");
        CHECK(apty_poll(t.p, 1000, &ev) == APTY_OK && (ev & APTY_POLL_EXIT), "apty_poll reports the exit");
        CHECK(term_wait(&t, 0, 5000), "the output ends after the kill");
        printf("pty: apty_kill to exit in %.1f ms\n", now_ms() - t0);
        term_end(&t);
    }
    /* no orphaned grandchild */
    av[2] = "grandchild";
    av[3] = 0;
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the grandchild helper");
    if (rc == APTY_OK) {
        const char *g;
        CHECK(term_wait(&t, "GRANDCHILD ", 15000), "the child started a grandchild");
        g = strstr(text(t.s, APTY_DUMP_SCROLLBACK), "GRANDCHILD ");
        gpid = g ? strtol(g + 11, 0, 10) : 0;
        pid = (long)apty_pid(t.p);
        CHECK(gpid > 0 && pid > 0 && gpid != pid && !pid_gone(gpid, 0) && !pid_gone(pid, 0), "child and grandchild alive");
        t0 = now_ms();
        apty_kill(t.p);
        term_end(&t);
        CHECK(pid_gone(pid, 3000) && pid_gone(gpid, 3000), "apty_kill + apty_close: child and grandchild are gone");
        printf("pty: child %ld and grandchild %ld gone %.1f ms after apty_kill + apty_close\n", pid, gpid, now_ms() - t0);
    }
    /* the host dies: its tree goes with it */
    av[2] = "crash-host";
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the crash-host helper");
    if (rc == APTY_OK) {
        const char *g;
        CHECK(term_wait(&t, "GRANDCHILD ", 15000), "the crashing host started its program");
        g = strstr(text(t.s, APTY_DUMP_SCROLLBACK), "GRANDCHILD ");
        gpid = g ? strtol(g + 11, 0, 10) : 0;
        CHECK(apty_wait(t.p, 10000, &code) == APTY_OK, "the host crashed");
        CHECK(gpid > 0 && pid_gone(gpid, 5000), "a host killed outright takes its program with it");
        printf("pty: host killed outright, its program %ld gone too\n", gpid);
        term_end(&t);
    }
    /* a flood nobody reads, then kill and close */
    av[2] = "flood";
    av[3] = "9437184";
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the flood helper (kill + close)");
    if (rc == APTY_OK) {
        pid = (long)apty_pid(t.p);
        nap(400);
        t0 = now_ms();
        apty_kill(t.p);
        apty_close(t.p);
        t1 = now_ms();
        apty_screen_free(t.s);
        CHECK(t1 - t0 < 1000.0, "9 MiB flood unread: apty_kill + apty_close well under 1000 ms");
        CHECK(pid_gone(pid, 3000), "the flooding program is gone");
        printf("pty: 9 MiB flood unread, apty_kill + apty_close in %.1f ms (limit 1000)\n", t1 - t0);
    }
    /* and closed without a kill while it floods */
    rc = term_start(&t, av, 0, 0, 0);
    CHECK(rc == APTY_OK, "term_start: the flood helper (close alone)");
    if (rc == APTY_OK) {
        pid = (long)apty_pid(t.p);
        nap(300);
        t0 = now_ms();
        apty_close(t.p);
        t1 = now_ms();
        apty_screen_free(t.s);
        CHECK(t1 - t0 < 1000.0 && pid_gone(pid, 3000), "9 MiB flood unread: apty_close alone, under 1000 ms, program gone");
        printf("pty: 9 MiB flood unread, apty_close alone in %.1f ms\n", t1 - t0);
    }
    /* nothing leaks across spawns */
    {
        int i, ran = helper_run("exit", "0", 0, 0, 0, 0);
        h0 = open_handles();
        for (i = 0; i < 5; i++) ran += helper_run("exit", "0", 0, 0, 0, 0);
        h1 = open_handles();
        CHECK(ran == 6 && h1 == h0, "five spawns later: no handle or descriptor left open");
    }
    /* allocation failures in apty_spawn */
    {
        long at;
        int all = 1;
        apty_proc *p = 0;
        apty_spawn_opts o;
        env[0] = "APTY_A=1";
        env[1] = "APTY_B=2";
        env[2] = 0;
        av[2] = "exit";
        av[3] = "0";
        memset(&o, 0, sizeof o);
        o.argv = av;
        o.env = env;
        o.cwd = g_work;
        counting(1);
        for (at = 1; at < 100; at++) {
            g_fail_at = at;
            rc = apty_spawn(&o, &p, 0);
            g_fail_at = 0;
            if (rc == APTY_OK) break;
            if (rc != APTY_ERR_NOMEM || p || g_live) all = 0;
        }
        CHECK(all && rc == APTY_OK && at > 1, "apty_spawn: every allocation failure is APTY_ERR_NOMEM, nothing leaks");
        if (p) {
            apty_wait(p, 10000, &code);
            apty_close(p);
        }
        CHECK(g_live == 0, "apty_spawn: no allocation left");
        counting(0);
    }
    printf("pty: %s backend\n", apty_backend_name());
}

static void test_tty(void)
{
    apty_tty_state st;
    uint16_t c = 0, r = 0;
    memset(&st, 0, sizeof st);
    CHECK(apty_tty_isatty(7) == 0 && apty_tty_isatty(-1) == 0, "apty_tty_isatty: out of range");
    CHECK(apty_tty_restore(&st) == APTY_ERR_STATE, "apty_tty_restore: nothing saved");
    CHECK(apty_tty_size(0, &r) == APTY_ERR_ARG, "apty_tty_size: arguments");
    if (!apty_tty_isatty(0) && !apty_tty_isatty(1)) CHECK(apty_tty_enter_raw(&st) == APTY_ERR_IO, "apty_tty_enter_raw: no terminal");
    (void)c;
}

/* ------------------------------------------------------------------ the helper the PTY tests run */

#ifdef _WIN32
static BOOL WINAPI on_ctrl_c(DWORD type)
{
    if (type == CTRL_C_EVENT) {
        fputs("GOT-INT\n", stdout);
        fflush(stdout);
        ExitProcess(42);
    }
    return FALSE;
}
#else
static void on_sigint(int sig)
{
    static const char m[] = "GOT-INT\n";
    (void)sig;
    if (write(1, m, sizeof m - 1) < 0) _exit(43);
    _exit(42);
}
#endif

static int hexd(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

static int helper(int argc, char **argv)
{
    const char *mode = argv[2], *arg = argc > 3 ? argv[3] : "";
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    if (!strcmp(mode, "exit")) return atoi(arg);
    if (!strcmp(mode, "close-exit")) { /* closes its terminal, goes on for arg ms, exits 7 */
        int ms = atoi(arg);
#ifdef _WIN32
        CloseHandle(GetStdHandle(STD_INPUT_HANDLE));
        CloseHandle(GetStdHandle(STD_OUTPUT_HANDLE));
        CloseHandle(GetStdHandle(STD_ERROR_HANDLE));
#else
        close(0);
        close(1);
        close(2);
#endif
        nap(ms);
        return 7;
    }
    if (!strcmp(mode, "final-frame")) { /* arg lines and a last one, then exit 7 at once */
        int i, n = atoi(arg);
        for (i = 0; i < n; i++) printf("line %04d of the final frame: the output of a program that exits at once\n", i);
        printf("FINAL-FRAME-OK\n");
        fflush(stdout);
        return 7;
    }
    if (!strcmp(mode, "argv")) {
        int i;
        for (i = 3; i < argc; i++) printf("ARG%d=[%s]\n", i - 2, argv[i]);
        printf("ARGC=%d\n", argc - 3);
        return 0;
    }
    if (!strcmp(mode, "env")) { /* the name may carry %XX escapes: a Windows argv is not UTF-8 */
        char nm[256];
        size_t i, k = 0;
#ifdef _WIN32
        wchar_t w[512], name[128];
        char u[1024];
#endif
        for (i = 0; arg[i] && k + 1 < sizeof nm; i++) {
            if (arg[i] == '%' && hexd(arg[i + 1]) >= 0 && hexd(arg[i + 2]) >= 0) {
                nm[k++] = (char)(hexd(arg[i + 1]) * 16 + hexd(arg[i + 2]));
                i += 2;
            } else {
                nm[k++] = arg[i];
            }
        }
        nm[k] = 0;
#ifdef _WIN32
        MultiByteToWideChar(CP_UTF8, 0, nm, -1, name, 128);
        if (!GetEnvironmentVariableW(name, w, 512)) w[0] = 0;
        WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof u, 0, 0);
        printf("VAR=%s\n", u);
#else
        {
            const char *v = getenv(nm);
            printf("VAR=%s\n", v ? v : "");
        }
#endif
        return 0;
    }
    if (!strcmp(mode, "cwd")) {
        char u[2048];
#ifdef _WIN32
        wchar_t w[1024];
        GetCurrentDirectoryW(1024, w);
        WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof u, 0, 0);
#else
        if (!getcwd(u, sizeof u)) u[0] = 0;
#endif
        printf("CWD=%s\n", u);
        return 0;
    }
    if (!strcmp(mode, "echo") || !strcmp(mode, "size")) {
        int rounds = 0;
        for (;;) {
            char line[1024];
            if (!strcmp(mode, "size")) {
                unsigned c = 0, r = 0;
#ifdef _WIN32
                CONSOLE_SCREEN_BUFFER_INFO info;
                if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
                    c = (unsigned)(info.srWindow.Right - info.srWindow.Left + 1);
                    r = (unsigned)(info.srWindow.Bottom - info.srWindow.Top + 1);
                }
#else
                struct winsize ws;
                if (ioctl(0, TIOCGWINSZ, &ws) == 0) {
                    c = ws.ws_col;
                    r = ws.ws_row;
                }
#endif
                printf("SIZE %ux%u\n", c, r);
            } else {
                printf("READY\n");
            }
            fflush(stdout);
            if (++rounds > 2) return 0;
#ifdef _WIN32
            {
                wchar_t w[512];
                DWORD n = 0;
                if (!ReadConsoleW(GetStdHandle(STD_INPUT_HANDLE), w, 511, &n, 0)) return 3;
                while (n && (w[n - 1] == L'\r' || w[n - 1] == L'\n')) n--;
                w[n] = 0;
                WideCharToMultiByte(CP_UTF8, 0, w, -1, line, sizeof line, 0, 0);
            }
#else
            if (!fgets(line, sizeof line, stdin)) return 3;
            line[strcspn(line, "\r\n")] = 0;
#endif
            if (!strcmp(mode, "echo")) {
                printf("ECHO:%s\n", line);
                fflush(stdout);
                return 0;
            }
        }
    }
    if (!strcmp(mode, "wait-int")) {
        int i;
#ifdef _WIN32
        SetConsoleCtrlHandler(0, FALSE);
        SetConsoleCtrlHandler(on_ctrl_c, TRUE);
#else
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_sigint;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, 0);
#endif
        printf("READY\n");
        fflush(stdout);
        for (i = 0; i < 300; i++) nap(100);
        return 1;
    }
    if (!strcmp(mode, "sleep")) {
        int i, n = atoi(arg) * 10;
        printf("SLEEPING\n");
        fflush(stdout);
        for (i = 0; i < n; i++) nap(100);
        return 0;
    }
    if (!strcmp(mode, "grandchild")) {
        long g;
#ifdef _WIN32
        wchar_t self[1024], cmd[1200];
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        GetModuleFileNameW(0, self, 1024);
        _snwprintf(cmd, 1200, L"\"%ls\" --helper sleep 60", self);
        cmd[1199] = 0;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        if (!CreateProcessW(0, cmd, 0, 0, FALSE, 0, 0, 0, &si, &pi)) return 5;
        g = (long)pi.dwProcessId;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
#else
        pid_t c = fork();
        if (c == 0) {
            int i;
            for (i = 0; i < 600; i++) nap(100);
            _exit(0);
        }
        g = (long)c;
#endif
        printf("GRANDCHILD %ld\n", g);
        fflush(stdout);
        nap(60000);
        return 0;
    }
    if (!strcmp(mode, "crash-host")) {
        const char *av[5];
        apty_spawn_opts o;
        apty_proc *p = 0;
        av[0] = argv[0];
        av[1] = "--helper";
        av[2] = "sleep";
        av[3] = "60";
        av[4] = 0;
#ifdef _WIN32
        {
            static char self[2048];
            wchar_t w[1024];
            GetModuleFileNameW(0, w, 1024);
            WideCharToMultiByte(CP_UTF8, 0, w, -1, self, sizeof self, 0, 0);
            av[0] = self;
        }
#endif
        memset(&o, 0, sizeof o);
        o.argv = av;
        if (apty_spawn(&o, &p, 0) != APTY_OK) return 6;
        nap(300);
        printf("GRANDCHILD %ld\n", (long)apty_pid(p));
        fflush(stdout);
        nap(200);
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), 9);
#else
        kill(getpid(), SIGKILL);
#endif
        return 7;
    }
    if (!strcmp(mode, "dsr")) { /* asks the terminal where the cursor is, in raw mode, and prints the answer */
        apty_tty_state st;
        char b[64], shown[160];
        size_t n = 0, k = 0, i;
        int raw = apty_tty_enter_raw(&st) == APTY_OK;
        fputs("\x1b[6n", stdout);
        fflush(stdout);
        while (n + 1 < sizeof b) {
            char ch;
#ifdef _WIN32
            DWORD got = 0;
            if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), &ch, 1, &got, 0) || !got) break;
#else
            if (read(0, &ch, 1) != 1) break;
#endif
            b[n++] = ch;
            if (ch == 'R') break;
        }
        if (raw) apty_tty_restore(&st);
        for (i = 0; i < n && k + 3 < sizeof shown; i++) {
            if (b[i] == 0x1b) {
                shown[k++] = '^';
                shown[k++] = '[';
            } else {
                shown[k++] = b[i];
            }
        }
        shown[k] = 0;
        printf("DSR-REPLY %s\n", shown);
        fflush(stdout);
        return raw ? 0 : 4;
    }
    if (!strcmp(mode, "flood")) {
        static char chunk[65536];
        long total = atol(arg), done = 0;
        size_t i;
        for (i = 0; i < sizeof chunk; i++) chunk[i] = i % 64 == 63 ? '\n' : (char)('a' + i % 26);
        while (done < total) {
            fwrite(chunk, 1, sizeof chunk, stdout);
            done += (long)sizeof chunk;
        }
        fflush(stdout);
        nap(60000);
        return 0;
    }
    return 99;
}

int main(int argc, char **argv)
{
    long fuzz = 10000;
    int i;
    g_self = argv[0];
    if (argc > 2 && !strcmp(argv[1], "--helper")) return helper(argc, argv);
    for (i = 1; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--fuzz")) fuzz = atol(argv[++i]);
        else if (!strcmp(argv[i], "--work")) snprintf(g_work, sizeof g_work, "%s", argv[++i]);
    }
#ifdef _WIN32
    {
        static char self[2048];
        wchar_t w[1024];
        GetModuleFileNameW(0, w, 1024);
        WideCharToMultiByte(CP_UTF8, 0, w, -1, self, sizeof self, 0, 0);
        g_self = self;
    }
    make_dir("build");
    make_dir(g_work);
    {
        wchar_t rel[1024], abs_[1024];
        if (MultiByteToWideChar(CP_UTF8, 0, g_work, -1, rel, 1024) && GetFullPathNameW(rel, 1024, abs_, 0))
            WideCharToMultiByte(CP_UTF8, 0, abs_, -1, g_work, sizeof g_work, 0, 0);
    }
#else
    signal(SIGPIPE, SIG_IGN);
    {
        static char self[4096];
        char *w;
        if (realpath(argv[0], self)) g_self = self;
        make_dir(g_work);
        w = realpath(g_work, 0);
        if (w) {
            snprintf(g_work, sizeof g_work, "%s", w);
            free(w);
        }
    }
#endif
    setvbuf(stdout, 0, _IONBF, 0);
    test_parser();
    test_screen();
    test_links();
    test_alloc_failures();
    test_split_and_fuzz(fuzz);
    test_tty();
    test_pty();
    {
        int f = apty_selftest(0, 0);
        CHECK(f == 0, "apty_selftest");
    }
    if (g_fails) {
        printf("test_pty: %d of %d checks FAILED\n", g_fails, g_checks);
        return 1;
    }
    printf("test_pty: %d checks, all PASS (%ld fuzz inputs, %s backend)\n", g_checks, fuzz, apty_backend_name());
    return 0;
}
