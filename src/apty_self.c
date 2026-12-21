/* apty_self.c - apty_selftest: known answers for UTF-8, widths, the parser and the screen, in
 * memory. Freestanding. */
#include "apty_internal.h"

typedef struct self {
    apty_log_fn log;
    void *user;
    int fails, checks;
    char reply[64];
    size_t rlen;
} self;

static void on_reply(void *user, const char *d, size_t n)
{
    self *t = (self *)user;
    while (n-- && t->rlen + 1 < sizeof t->reply) t->reply[t->rlen++] = *d++;
    t->reply[t->rlen] = 0;
}

static int same(const char *a, const char *b)
{
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

static void result(self *t, int ok, const char *name)
{
    char line[96];
    size_t n = 0, k = apty__strlen(name);
    const char *tag = ok ? "PASS " : "FAIL ";
    t->checks++;
    if (!ok) t->fails++;
    if (!t->log) return;
    while (*tag) line[n++] = *tag++;
    if (k > sizeof line - n - 1) k = sizeof line - n - 1;
    APTY_MEMCPY(line + n, name, k);
    line[n + k] = 0;
    t->log(t->user, line);
}

static apty_screen *screen(self *t, uint16_t cols, uint16_t rows, const char *in)
{
    apty_screen_opts o;
    apty_screen *s = 0;
    APTY_MEMSET(&o, 0, sizeof o);
    o.cols = cols;
    o.rows = rows;
    o.scrollback = 16;
    o.reply = on_reply;
    o.user = t;
    t->rlen = 0;
    t->reply[0] = 0;
    if (apty_screen_new(&o, &s) == APTY_OK && in) apty_screen_feed(s, in, apty__strlen(in));
    return s;
}

static int text_is(const apty_screen *s, unsigned flags, const char *want)
{
    char *text = 0;
    size_t len;
    int ok;
    if (!s || apty_screen_dump_text(s, flags, &text, &len) != APTY_OK) return 0;
    ok = same(text, want) && len == apty__strlen(want);
    apty_free(text);
    return ok;
}

static int cursor_at(const apty_screen *s, unsigned x, unsigned y)
{
    apty_cursor c;
    apty_screen_cursor(s, &c);
    return c.x == x && c.y == y;
}

/* screen text (and cursor) after an input */
static const struct {
    const char *name, *in, *text;
    uint16_t cols, rows, cx, cy;
} cases[] = {
    {"print and cursor", "Hello", "Hello\n", 20, 5, 5, 0},
    {"CR LF", "abc\r\ndef", "abc\ndef\n", 20, 5, 3, 1},
    {"CUP", "\x1b[2;3Hx", "\n  x\n", 20, 5, 3, 1},
    {"CUB EL", "12345\x1b[3D\x1b[K", "12\n", 20, 5, 2, 0},
    {"ICH DCH", "abcdef\x1b[1;2H\x1b[2@XY\x1b[1;6H\x1b[P", "aXYbcef\n", 20, 5, 5, 0},
    {"ED below", "aaa\r\nbbb\r\nccc\x1b[2;2H\x1b[J", "aaa\nb\n", 20, 5, 1, 1},
    {"ECH REP", "abcdef\x1b[1;2H\x1b[2Xz\x1b[3b", "azzzzf\n", 20, 5, 5, 0},
    {"autowrap", "0123456789abc", "0123456789\nabc\n", 10, 3, 3, 1},
    {"no autowrap", "\x1b[?7l0123456789abc", "012345678c\n", 10, 3, 9, 0},
    {"wide CJK", "\xe4\xb8\xad\xe6\x96\x87!", "\xe4\xb8\xad\xe6\x96\x87!\n", 10, 3, 5, 0},
    {"wide half overwrite", "\xe4\xb8\xad\xe6\x96\x87\x1b[1;2Hx", " x\xe6\x96\x87\n", 10, 3, 2, 0},
    {"wide at the edge", "123456789\xe4\xb8\xad", "123456789\n\xe4\xb8\xad\n", 10, 3, 2, 1},
    {"emoji", "\xf0\x9f\x98\x80x", "\xf0\x9f\x98\x80x\n", 10, 3, 3, 0},
    {"scroll region", "\x1b[2;3r\x1b[2;1H1\r\n2\r\n3\r\n4", "\n3\n4\n", 10, 4, 1, 2},
    {"IL DL", "a\r\nb\r\nc\x1b[2;1H\x1b[L\x1b[3;1H\x1b[M", "a\n\nc\n", 10, 4, 0, 2},
    {"alt screen 1049", "main\x1b[?1049h\x1b[2Jalt\x1b[?1049l!", "main!\n", 10, 3, 5, 0},
    {"DECSC DECRC", "ab\x1b" "7\x1b[3;3Hz\x1b" "8c", "abc\n\n  z\n", 10, 3, 3, 0},
    {"tabs", "a\tb\x1b[3gc\td", "a       bc         d\n", 20, 3, 19, 0},
    {"DEC graphics", "\x1b(0lqk\x1b(Bq", "\xe2\x94\x8c\xe2\x94\x80\xe2\x94\x90q\n", 10, 3, 4, 0},
    {"bad UTF-8", "\xc0\xaf|\xed\xa0\x80|\xf0\x9f\x98" "A", "\xef\xbf\xbd\xef\xbf\xbd|\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd|\xef\xbf\xbd" "A\n",
     20, 3, 9, 0},
    {"RIS", "junk\x1b[5;5r\x1b" "cok", "ok\n", 10, 6, 2, 0},
};

int apty_selftest(apty_log_fn log, void *user)
{
    self t;
    apty_screen *s;
    const apty_cell *r;
    unsigned i;
    APTY_MEMSET(&t, 0, sizeof t);
    t.log = log;
    t.user = user;

    result(&t, apty_wcwidth('A') == 1 && apty_wcwidth(0x4E2D) == 2 && apty_wcwidth(0x0301) == 0 && apty_wcwidth(0x1F600) == 2 &&
                   apty_wcwidth(0x3042) == 2 && apty_wcwidth(0xAC00) == 2 && apty_wcwidth(0xFF21) == 2 && apty_wcwidth(0x2500) == 1 &&
                   apty_wcwidth(0x0416) == 1 && apty_wcwidth(0x200B) == 0 && apty_wcwidth(0x00AD) == 1 && apty_wcwidth(0x1B) == 0 &&
                   apty_wcwidth(0x20000) == 2,
           "wcwidth: ASCII, CJK, kana, Hangul, fullwidth, emoji, box drawing, Cyrillic, combining, format");

    for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        s = screen(&t, cases[i].cols, cases[i].rows, cases[i].in);
        result(&t, text_is(s, 0, cases[i].text) && cursor_at(s, cases[i].cx, cases[i].cy), cases[i].name);
        apty_screen_free(s);
    }

    s = screen(&t, 10, 3, "\x1b[1;38;2;1;2;3;48:5:200mA\x1b[0;4:3;38:2::9:8:7mB\x1b[0;91;44mC\x1b[m\x1b[7mD");
    r = s ? apty_screen_row(s, 0) : 0;
    result(&t, r && r[0].fg == APTY_COLOR_RGB(1, 2, 3) && r[0].bg == APTY_COLOR_INDEX(200) && r[0].attrs == APTY_ATTR_BOLD &&
                   r[1].fg == APTY_COLOR_RGB(9, 8, 7) && r[1].attrs == (APTY_ATTR_UNDERLINE | (3u << APTY_ATTR_UL_SHIFT)) &&
                   r[2].fg == APTY_COLOR_INDEX(9) && r[2].bg == APTY_COLOR_INDEX(4) && r[3].attrs == APTY_ATTR_INVERSE && r[3].fg == 0,
           "SGR: TrueColor (; and :), 256, 16 colors, curly underline, inverse");
    apty_screen_free(s);

    s = screen(&t, 10, 3, "\xe4\xb8\xad");
    r = s ? apty_screen_row(s, 0) : 0;
    result(&t, r && r[0].cp == 0x4E2D && r[0].attrs == APTY_ATTR_WIDE_LEAD && r[1].cp == 0 && r[1].attrs == APTY_ATTR_WIDE_TRAIL,
           "wide cells: lead and trail");
    apty_screen_free(s);

    s = screen(&t, 10, 3, "\x1b[2;5H\x1b[6n\x1b[c\x1b[5n\x1b[?2026h");
    result(&t, s && same(t.reply, "\x1b[2;5R\x1b[?62;22c\x1b[0n") && (apty_screen_modes(s) & APTY_MODE_SYNC_OUTPUT),
           "replies: CPR, DA1, DSR; ?2026");
    apty_screen_free(s);

    s = screen(&t, 10, 3, "\x1b]0;\xe6\xa0\x87\xe9\xa2\x98\x07\x1b]7;file://h/tmp\x1b\\\x1b]8;;https://a.example/\x1b\\L\x1b]8;;\x1b\\N");
    r = s ? apty_screen_row(s, 0) : 0;
    result(&t, r && same(apty_screen_title(s), "\xe6\xa0\x87\xe9\xa2\x98") && same(apty_screen_cwd(s), "file://h/tmp") && r[0].link_id &&
                   same(apty_screen_link(s, r[0].link_id), "https://a.example/") && r[1].link_id == 0,
           "OSC 0, 7, 8");
    apty_screen_free(s);

    s = screen(&t, 5, 2, "1\r\n2\r\n3\r\n4");
    result(&t, s && apty_screen_scrollback_count(s) == 2 && text_is(s, APTY_DUMP_SCROLLBACK, "1\n2\n3\n4\n"), "scrollback");
    if (s) apty_screen_free(s);

    s = screen(&t, 10, 4, "ab\xe4\xb8\xad\xe6\x96\x87xyz\r\n2\r\n3\r\n4");
    result(&t, s && apty_screen_resize(s, 5, 2) == APTY_OK && text_is(s, APTY_DUMP_SCROLLBACK, "ab\xe4\xb8\xad\n2\n3\n4\n") &&
                   cursor_at(s, 1, 1) && apty_screen_resize(s, 12, 5) == APTY_OK && text_is(s, 0, "3\n4\n"),
           "resize: rows to the scrollback, a cut wide character, growing");
    apty_screen_free(s);

    {
        static const char in[] = "\x1b[31mred\x1b[0m \xe4\xb8\xad\xe6\x96\x87\x1b]2;t\x07\x1b[2;3H\x1b[1;4:3m\xf0\x9f\x98\x80\x1b[?1049hA\x1b[?1049lZ\r\n";
        apty_screen *a = screen(&t, 12, 4, in), *b = screen(&t, 12, 4, 0);
        unsigned k, y, ok = a && b;
        for (k = 0; ok && k + 1 < sizeof in; k++) apty_screen_feed(b, in + k, 1);
        for (y = 0; ok && y < 4; y++) {
            const apty_cell *x = apty_screen_row(a, (uint16_t)y), *z = apty_screen_row(b, (uint16_t)y);
            for (k = 0; k < 12; k++)
                if (x[k].cp != z[k].cp || x[k].fg != z[k].fg || x[k].bg != z[k].bg || x[k].attrs != z[k].attrs) ok = 0;
        }
        result(&t, ok && cursor_at(b, 0, 2) && same(apty_screen_title(b), "t"), "one byte at a time = all at once");
        apty_screen_free(a);
        apty_screen_free(b);
    }
    return t.fails;
}
