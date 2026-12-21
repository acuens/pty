/* apty_cli.c - acuens-pty: run, exec, render, info, --selftest, --bench. Not in the library. */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <signal.h>
#else
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _DEFAULT_SOURCE 1
#define _XOPEN_SOURCE 700
#endif
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apty_internal.h"

#define C_SELFTEST 1u
#define C_BENCH 2u
#define C_INFO 4u
#define C_RUN 8u
#define C_EXEC 16u
#define C_RENDER 32u
#define C_ALL 63u

enum { OPT_JSON, OPT_COLS, OPT_ROWS, OPT_CWD, OPT_ENV, OPT_TIMEOUT, OPT_LOG, OPT_RAW, OPT_SEND, OPT_WAIT, OPT_IN };

static const struct {
    const char *name;
    unsigned char id, value, cmds;
} OPTS[] = {
    {"--json", OPT_JSON, 0, C_ALL},
    {"--cols", OPT_COLS, 1, C_RUN | C_EXEC | C_RENDER},
    {"--rows", OPT_ROWS, 1, C_RUN | C_EXEC | C_RENDER},
    {"--cwd", OPT_CWD, 1, C_RUN | C_EXEC},
    {"--env", OPT_ENV, 1, C_RUN | C_EXEC},
    {"--timeout-ms", OPT_TIMEOUT, 1, C_RUN | C_EXEC},
    {"--log", OPT_LOG, 1, C_RUN},
    {"--raw", OPT_RAW, 0, C_RUN},
    {"--send", OPT_SEND, 1, C_EXEC},
    {"--wait", OPT_WAIT, 1, C_EXEC},
    {"--in", OPT_IN, 1, C_RENDER},
};

static const struct {
    const char *name;
    unsigned cmd;
} CMDS[] = {{"--selftest", C_SELFTEST}, {"--bench", C_BENCH}, {"info", C_INFO}, {"run", C_RUN}, {"exec", C_EXEC}, {"render", C_RENDER}};

static const char *const HELP[] = {
    "acuens-pty " APTY_VERSION ": programs on a pseudo terminal, and a VT100 / xterm screen\n\n",
    "  acuens-pty --version | --help | --selftest [--json] | --bench [--json]\n",
    "  acuens-pty info   [--json]\n",
    "  acuens-pty run    [--cols <w>] [--rows <h>] [--cwd <dir>] [--env K=V]... [--timeout-ms <n>] [--log <path>] [--raw] -- <cmd> [args...]\n",
    "  acuens-pty exec   [--cols <w>] [--rows <h>] [--cwd <dir>] [--env K=V]... [--timeout-ms <n>] [--send <str>] [--wait <substr>] [--json]\n"
    "                    -- <cmd> [args...]\n",
    "  acuens-pty render [--cols <w>] [--rows <h>] [--in <path>] [--json]\n\n",
    "run     the program on a terminal of this size, its output passed through (--raw: this terminal in raw mode,\n"
    "        every key to the program); exits with its exit code (124 after --timeout-ms); --log keeps the bytes\n",
    "exec    headless: answers the program's terminal queries, sends --send (escapes \\r \\n \\t \\e \\a \\b \\\\ \\xHH),\n"
    "        stops when --wait shows up on the screen, the program ends, or --timeout-ms (default 30000) passes;\n"
    "        prints the screen as text (the whole process tree is ended when it stops)\n",
    "render  a byte stream (--in, else stdin) through the screen (default 80 x 24): its text\n\n",
    "--cols / --rows 1..1000; --timeout-ms 1..86400000; --json: one JSON object on stdout, schema acuens-pty/1.\n",
    "Exit status: 0 done, 1 failed (or a timeout), 2 bad arguments.\n",
};

typedef struct args {
    unsigned cmd;
    const char *cmd_name;
    int json, raw;
    unsigned seen;
    long cols, rows, timeout;
    const char *cwd, *log, *send, *wait, *in;
    const char **env;
    int nenv;
    char **argv;
    int argc;
    char *send_bytes;
    size_t send_len;
} args;

/* ------------------------------------------------------------------ output */

typedef struct buf {
    char *p;
    size_t n, cap;
} buf;

static void bput(buf *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        char *q;
        while (cap < b->n + n + 1) cap *= 2;
        q = (char *)realloc(b->p, cap);
        if (!q) {
            fputs("acuens-pty: out of memory\n", stderr);
            exit(1);
        }
        b->p = q;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}

static void bstr(buf *b, const char *s) { bput(b, s, strlen(s)); }

static void bnum(buf *b, long long v)
{
    char t[32];
    snprintf(t, sizeof t, "%lld", v);
    bstr(b, t);
}

/* a JSON string: escapes, and U+FFFD for malformed UTF-8 */
static void bjson(buf *b, const char *s, size_t n)
{
    const unsigned char *u = (const unsigned char *)s;
    size_t i = 0;
    bput(b, "\"", 1);
    while (i < n) {
        unsigned c = u[i];
        if (c < 0x80) {
            char t[8];
            if (c == '"' || c == '\\') {
                t[0] = '\\';
                t[1] = (char)c;
                bput(b, t, 2);
            } else if (c == '\n') {
                bput(b, "\\n", 2);
            } else if (c == '\r') {
                bput(b, "\\r", 2);
            } else if (c == '\t') {
                bput(b, "\\t", 2);
            } else if (c < 0x20 || c == 0x7F) {
                snprintf(t, sizeof t, "\\u%04x", c);
                bput(b, t, 6);
            } else {
                t[0] = (char)c;
                bput(b, t, 1);
            }
            i++;
            continue;
        }
        {
            size_t need = c >= 0xF0 && c <= 0xF4 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 && c <= 0xDF ? 1 : 0, k;
            unsigned lo = c == 0xE0 ? 0xA0 : c == 0xF0 ? 0x90 : 0x80, hi = c == 0xED ? 0x9F : c == 0xF4 ? 0x8F : 0xBF;
            if (c > 0xF4) need = 0;
            for (k = 1; need && k <= need; k++) {
                if (i + k >= n || u[i + k] < lo || u[i + k] > hi) break;
                lo = 0x80;
                hi = 0xBF;
            }
            if (need && k > need) {
                bput(b, s + i, need + 1);
                i += need + 1;
            } else {
                bput(b, "\xef\xbf\xbd", 3);
                i += need ? k : 1;
            }
        }
    }
    bput(b, "\"", 1);
}

static void bjs(buf *b, const char *s) { bjson(b, s, strlen(s)); }

static void bkey(buf *b, const char *k)
{
    bput(b, ",\"", 2);
    bstr(b, k);
    bput(b, "\":", 2);
}

static void json_head(buf *b, const char *command, int ok)
{
    bstr(b, "{\"schema\":\"" APTY_SCHEMA "\",\"version\":\"" APTY_VERSION "\",\"command\":");
    if (command) bjs(b, command);
    else bstr(b, "null");
    bstr(b, ",\"ok\":");
    bstr(b, ok ? "true" : "false");
}

static void out_bytes(const char *s, size_t n)
{
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    while (n) {
        DWORD w = 0;
        if (!WriteFile(h, s, (DWORD)(n > 65536 ? 65536 : n), &w, 0) || w == 0) return;
        s += w;
        n -= w;
    }
#else
    while (n) {
        ssize_t w = write(1, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        s += w;
        n -= (size_t)w;
    }
#endif
}

static void out_buf(buf *b)
{
    out_bytes(b->p ? b->p : "", b->n);
    free(b->p);
    b->p = 0;
    b->n = b->cap = 0;
}

static int fail(const args *a, int status, const char *msg)
{
    if (a->json) {
        buf b = {0, 0, 0};
        json_head(&b, a->cmd_name, 0);
        bkey(&b, "error");
        bjs(&b, msg);
        bstr(&b, "}\n");
        out_buf(&b);
    } else {
        fprintf(stderr, "acuens-pty: %s%s\n", msg, status == 2 ? " (acuens-pty --help)" : "");
    }
    return status;
}

/* ------------------------------------------------------------------ time, files */

static double now_s(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
#endif
}

static long long now_ms(void) { return (long long)(now_s() * 1000.0); }

static FILE *open_file(const char *path, const char *mode)
{
#ifdef _WIN32
    wchar_t wp[1024], wm[8];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wp, 1024)) return 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, mode, -1, wm, 8)) return 0;
    return _wfopen(wp, wm);
#else
    return fopen(path, mode);
#endif
}

/* ------------------------------------------------------------------ arguments */

static int parse_num(const char *s, long lo, long hi, long *out)
{
    long v = 0;
    size_t i;
    if (!*s || strlen(s) > 9) return 0;
    for (i = 0; s[i]; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10 + (s[i] - '0');
    }
    if (v < lo || v > hi) return 0;
    *out = v;
    return 1;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* --send: \r \n \t \e \a \b \\ \xHH; anything else after a backslash is an error */
static int unescape(const char *s, char *out, size_t *len)
{
    size_t n = 0;
    while (*s) {
        char c = *s++;
        if (c == '\\') {
            c = *s++;
            switch (c) {
            case 'r': c = '\r'; break;
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'e': c = 0x1B; break;
            case 'a': c = 0x07; break;
            case 'b': c = 0x08; break;
            case '\\': break;
            case 'x':
                if (hexval(s[0]) < 0 || hexval(s[1]) < 0) return 0;
                c = (char)(hexval(s[0]) * 16 + hexval(s[1]));
                s += 2;
                break;
            default: return 0;
            }
        }
        out[n++] = c;
    }
    *len = n;
    return 1;
}

static int parse(args *a, int argc, char **argv, char *msg, size_t cap)
{
    int i, k;
    unsigned c;
    for (i = 1; i < argc && strcmp(argv[i], "--"); i++)
        if (!strcmp(argv[i], "--json")) a->json = 1;
    if (argc < 2) {
        snprintf(msg, cap, "no command");
        return 0;
    }
    for (c = 0; c < sizeof CMDS / sizeof CMDS[0]; c++)
        if (!strcmp(argv[1], CMDS[c].name)) a->cmd = CMDS[c].cmd;
    if (!a->cmd) {
        snprintf(msg, cap, "unknown command '%.64s'", argv[1]);
        return 0;
    }
    a->cmd_name = argv[1][0] == '-' ? argv[1] + 2 : argv[1];
    a->env = (const char **)calloc((size_t)argc + 1u, sizeof *a->env);
    if (!a->env) {
        snprintf(msg, cap, "out of memory");
        return 0;
    }
    a->timeout = -1;
    for (i = 2; i < argc; i++) {
        const char *s = argv[i], *v = 0;
        if (!strcmp(s, "--")) {
            if (!(a->cmd & (C_RUN | C_EXEC))) {
                snprintf(msg, cap, "'--' does not apply to %s", a->cmd_name);
                return 0;
            }
            a->argv = argv + i + 1;
            a->argc = argc - i - 1;
            break;
        }
        for (k = 0; k < (int)(sizeof OPTS / sizeof OPTS[0]); k++)
            if (!strcmp(s, OPTS[k].name)) break;
        if (k == (int)(sizeof OPTS / sizeof OPTS[0])) {
            if (s[0] == '-') snprintf(msg, cap, "unknown option '%.64s'", s);
            else snprintf(msg, cap, "unexpected argument '%.64s'%s", s, (a->cmd & (C_RUN | C_EXEC)) ? " (the program goes after --)" : "");
            return 0;
        }
        if (!(OPTS[k].cmds & a->cmd)) {
            snprintf(msg, cap, "%s does not apply to %s", s, a->cmd_name);
            return 0;
        }
        if ((a->seen & (1u << OPTS[k].id)) && OPTS[k].id != OPT_ENV) {
            snprintf(msg, cap, "%s given twice", s);
            return 0;
        }
        a->seen |= 1u << OPTS[k].id;
        if (OPTS[k].value) {
            if (i + 1 >= argc || !strncmp(argv[i + 1], "--", 2)) {
                snprintf(msg, cap, "%s needs a value", s);
                return 0;
            }
            v = argv[++i];
        }
        switch (OPTS[k].id) {
        case OPT_COLS:
        case OPT_ROWS:
            if (!parse_num(v, 1, (long)APTY_MAX_DIM, OPTS[k].id == OPT_COLS ? &a->cols : &a->rows)) {
                snprintf(msg, cap, "%s must be 1 to 1000", s);
                return 0;
            }
            break;
        case OPT_TIMEOUT:
            if (!parse_num(v, 1, 86400000L, &a->timeout)) {
                snprintf(msg, cap, "--timeout-ms must be 1 to 86400000");
                return 0;
            }
            break;
        case OPT_ENV:
            if (v[0] == '=' || !strchr(v, '=')) {
                snprintf(msg, cap, "--env needs NAME=value");
                return 0;
            }
            a->env[a->nenv++] = v;
            break;
        case OPT_CWD: a->cwd = v; break;
        case OPT_LOG: a->log = v; break;
        case OPT_IN: a->in = v; break;
        case OPT_RAW: a->raw = 1; break;
        case OPT_WAIT:
            if (!*v) {
                snprintf(msg, cap, "--wait needs text");
                return 0;
            }
            a->wait = v;
            break;
        case OPT_SEND:
            a->send = v;
            a->send_bytes = (char *)malloc(strlen(v) + 1);
            if (!a->send_bytes || !unescape(v, a->send_bytes, &a->send_len)) {
                snprintf(msg, cap, "--send: a bad escape (\\r \\n \\t \\e \\a \\b \\\\ \\xHH)");
                return 0;
            }
            break;
        default: break;
        }
    }
    if ((a->cmd & (C_RUN | C_EXEC)) && a->argc < 1) {
        snprintf(msg, cap, "%s needs a program after --", a->cmd_name);
        return 0;
    }
    if ((!!(a->seen & (1u << OPT_COLS))) != (!!(a->seen & (1u << OPT_ROWS))) && (a->cmd & (C_RUN | C_EXEC))) {
        /* one of the two: the other is the default */
        if (!a->cols) a->cols = 80;
        if (!a->rows) a->rows = 24;
    }
    return 1;
}

/* ------------------------------------------------------------------ sessions */

typedef struct sess {
    apty_proc *p;
    apty_screen *s;
    unsigned replies;
    buf answers;
} sess;

static void on_reply(void *u, const char *d, size_t n)
{
    sess *x = (sess *)u;
    x->replies++;
    if (x->p) apty_write(x->p, d, n, 0);
    else bput(&x->answers, d, n);
}

static int new_screen(sess *x, long cols, long rows)
{
    apty_screen_opts o;
    memset(&o, 0, sizeof o);
    o.cols = (uint16_t)cols;
    o.rows = (uint16_t)rows;
    o.reply = on_reply;
    o.user = x;
    return apty_screen_new(&o, &x->s);
}

static int spawn(const args *a, sess *x, long cols, long rows, char *msg, size_t cap)
{
    apty_spawn_opts o;
    int oserr = 0, rc;
    memset(&o, 0, sizeof o);
    o.argv = (const char *const *)a->argv;
    o.cwd = a->cwd;
    o.env = a->nenv ? a->env : 0;
    o.cols = (uint16_t)cols;
    o.rows = (uint16_t)rows;
    rc = apty_spawn(&o, &x->p, &oserr);
    if (rc) snprintf(msg, cap, "cannot start '%.200s': %s (os error %d)", a->argv[0], apty_strerror(rc), oserr);
    return rc;
}

static char *screen_text(const apty_screen *s, unsigned flags)
{
    char *t = 0;
    size_t n;
    if (apty_screen_dump_text(s, flags, &t, &n) != APTY_OK) return 0;
    return t;
}

static const char *const MODE_NAMES[] = {"cursor_keys", "origin", "autowrap", "cursor_visible", "alt_screen", "mouse_x10", "mouse_normal",
                                         "mouse_button", "mouse_any", "mouse_sgr", "focus", "bracketed_paste", "sync_output", "insert",
                                         "newline", "keypad_app", "reverse", "cursor_blink"};

static void json_screen(buf *b, const apty_screen *s, const char *text)
{
    apty_cursor c;
    uint32_t m = apty_screen_modes(s);
    unsigned i, first = 1;
    apty_screen_cursor(s, &c);
    bkey(b, "cols");
    bnum(b, apty_screen_cols(s));
    bkey(b, "rows");
    bnum(b, apty_screen_rows(s));
    bstr(b, ",\"cursor\":{\"x\":");
    bnum(b, c.x);
    bstr(b, ",\"y\":");
    bnum(b, c.y);
    bstr(b, c.visible ? ",\"visible\":true}" : ",\"visible\":false}");
    bkey(b, "title");
    bjs(b, apty_screen_title(s));
    bkey(b, "cwd");
    bjs(b, apty_screen_cwd(s));
    bkey(b, "modes");
    bput(b, "[", 1);
    for (i = 0; i < sizeof MODE_NAMES / sizeof MODE_NAMES[0]; i++)
        if (m & (1u << i)) {
            if (!first) bput(b, ",", 1);
            bjs(b, MODE_NAMES[i]);
            first = 0;
        }
    bput(b, "]", 1);
    bkey(b, "scrollback");
    bnum(b, apty_screen_scrollback_count(s));
    bkey(b, "text");
    bjs(b, text ? text : "");
}

/* reads what is there; *eof when the output has ended */
static size_t pump(sess *x, FILE *log, int echo, int *eof)
{
    char rbuf[16384];
    size_t got, total = 0;
    int rc;
    while ((rc = apty_read(x->p, rbuf, sizeof rbuf, &got)) == APTY_OK) {
        if (x->s) apty_screen_feed(x->s, rbuf, got);
        if (echo) out_bytes(rbuf, got);
        if (log) fwrite(rbuf, 1, got, log);
        total += got;
    }
    if (rc != APTY_WOULDBLOCK) *eof = 1;
    return total;
}

/* ------------------------------------------------------------------ exec */

static int contains(const apty_screen *s, const char *needle)
{
    char *t = screen_text(s, APTY_DUMP_SCROLLBACK);
    int found = t && strstr(t, needle) != 0;
    apty_free(t);
    return found;
}

static int cmd_exec(args *a)
{
    sess x;
    buf b = {0, 0, 0};
    char msg[512], *text;
    long long start = now_ms(), deadline, exited_at = -1;
    long timeout = a->timeout > 0 ? a->timeout : 30000;
    size_t bytes = 0;
    int eof = 0, timed_out = 0, matched = 0, exited = 0, code = -1, ok;
    unsigned ev;
    memset(&x, 0, sizeof x);
    if (new_screen(&x, a->cols ? a->cols : 80, a->rows ? a->rows : 24)) return fail(a, 1, "out of memory");
    if (spawn(a, &x, a->cols ? a->cols : 80, a->rows ? a->rows : 24, msg, sizeof msg)) {
        apty_screen_free(x.s);
        return fail(a, 1, msg);
    }
    if (a->send_len) apty_write(x.p, a->send_bytes, a->send_len, 0);
    deadline = start + timeout;
    for (;;) {
        long long now = now_ms(), until = deadline;
        int rc;
        if (exited_at >= 0 && exited_at + 2000 < until) until = exited_at + 2000;
        if (now >= until) {
            timed_out = exited_at < 0;
            break;
        }
        rc = apty_poll(x.p, (int)(until - now), &ev);
        if (rc < 0) break;
        if (rc == APTY_TIMEOUT) continue;
        if (ev & APTY_POLL_READ) {
            size_t n = pump(&x, 0, 0, &eof);
            bytes += n;
            if (n && a->wait && contains(x.s, a->wait)) {
                matched = 1;
                break;
            }
        }
        if ((ev & APTY_POLL_EXIT) && exited_at < 0) exited_at = now_ms();
        if (eof) break;
    }
    if (eof && !matched && !timed_out) {
        /* the output can end before the exit status shows (the kernel closes the terminal first; a
         * program may close it and go on): wait for the status in the time left */
        long long left = deadline - now_ms();
        if (apty_wait(x.p, left > 0 ? (int)left : 0, &code) == APTY_OK) exited = 1;
        else timed_out = 1;
    } else if (apty_wait(x.p, 0, &code) == APTY_OK) {
        exited = 1;
    }
    if (exited && code < 0) exited = 0; /* reaped elsewhere: no code to report */
    if (!exited || matched) apty_kill(x.p);
    text = screen_text(x.s, 0);
    ok = !timed_out && (a->wait ? matched : 1);
    if (a->json) {
        int i;
        json_head(&b, "exec", ok);
        if (!ok) {
            bkey(&b, "error");
            bjs(&b, timed_out ? "timed out" : "the text did not show up before the program ended");
        }
        bkey(&b, "argv");
        bput(&b, "[", 1);
        for (i = 0; i < a->argc; i++) {
            if (i) bput(&b, ",", 1);
            bjs(&b, a->argv[i]);
        }
        bput(&b, "]", 1);
        bkey(&b, "pid");
        bnum(&b, apty_pid(x.p));
        bkey(&b, "exit_code");
        if (exited) bnum(&b, code);
        else bstr(&b, "null");
        bkey(&b, "timed_out");
        bstr(&b, timed_out ? "true" : "false");
        bkey(&b, "matched");
        bstr(&b, !a->wait ? "null" : matched ? "true" : "false");
        bkey(&b, "elapsed_ms");
        bnum(&b, now_ms() - start);
        bkey(&b, "bytes");
        bnum(&b, (long long)bytes);
        bkey(&b, "replies");
        bnum(&b, x.replies);
        json_screen(&b, x.s, text);
        bstr(&b, "}\n");
    } else {
        bstr(&b, text ? text : "");
    }
    apty_close(x.p);
    apty_free(text);
    apty_screen_free(x.s);
    out_buf(&b);
    if (!ok && !a->json) fprintf(stderr, "acuens-pty: %s\n", timed_out ? "timed out" : "the text did not show up");
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ run */

static volatile sig_atomic_t g_int, g_winch;

#ifdef _WIN32
static BOOL WINAPI on_ctrl(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        g_int = 1;
        return TRUE;
    }
    return FALSE;
}

/* this console's input as bytes for the program: 0 more to come, 1 the end */
static int forward_stdin(apty_proc *p, int raw)
{
    static wchar_t high;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD n = 0, m, i;
    char out[2048];
    size_t o = 0;
    if (GetConsoleMode(in, &m)) {
        INPUT_RECORD rec[64];
        if (!GetNumberOfConsoleInputEvents(in, &n) || !n) return 0;
        if (!ReadConsoleInputW(in, rec, 64, &n)) return 1;
        for (i = 0; i < n; i++) {
            KEY_EVENT_RECORD *k = &rec[i].Event.KeyEvent;
            uint32_t cp;
            WORD r;
            if (rec[i].EventType == WINDOW_BUFFER_SIZE_EVENT) g_winch = 1;
            if (rec[i].EventType != KEY_EVENT || !k->bKeyDown || !k->uChar.UnicodeChar) continue;
            cp = k->uChar.UnicodeChar;
            if (cp >= 0xD800 && cp < 0xDC00) {
                high = (wchar_t)cp;
                continue;
            }
            if (cp >= 0xDC00 && cp < 0xE000) cp = high ? 0x10000u + (((uint32_t)high - 0xD800u) << 10) + (cp - 0xDC00u) : 0xFFFDu;
            high = 0;
            if (!raw && cp == 8) cp = 0x7F;
            for (r = 0; r < (k->wRepeatCount ? k->wRepeatCount : 1) && o + 4 <= sizeof out; r++) o += (size_t)apty__utf8_put(cp, out + o);
        }
        if (o) apty_write(p, out, o, 0);
        return 0;
    }
    if (GetFileType(in) == FILE_TYPE_PIPE) {
        if (!PeekNamedPipe(in, 0, 0, 0, &n, 0)) return 1;
        if (!n) return 0;
    }
    if (!ReadFile(in, out, sizeof out, &n, 0) || n == 0) return 1;
    apty_write(p, out, n, 0);
    return 0;
}
#else
static void on_signal(int sig)
{
    if (sig == SIGWINCH) g_winch = 1;
    else g_int = 1;
}

static int forward_stdin(apty_proc *p, int raw)
{
    char b[4096];
    ssize_t n = read(0, b, sizeof b);
    (void)raw;
    if (n > 0) {
        apty_write(p, b, (size_t)n, 0);
        return 0;
    }
    return !(n < 0 && (errno == EINTR || errno == EAGAIN));
}
#endif

static int cmd_run(args *a)
{
    sess x;
    char msg[512];
    FILE *log = 0;
    apty_tty_state saved;
    uint16_t tc = 0, tr = 0;
    long cols = a->cols, rows = a->rows;
    long long start = now_ms(), exited_at = -1;
    int raw = 0, stdin_open = 1, eof = 0, timed_out = 0, code = -1, got = 0, rc;
    size_t bytes = 0;
    unsigned ev;
#ifdef _WIN32
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE), hout = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD in_mode = 0, out_mode = 0;
    int have_in = GetConsoleMode(hin, &in_mode), have_out = GetConsoleMode(hout, &out_mode);
#else
    struct sigaction sa;
#endif
    memset(&x, 0, sizeof x);
    if (!cols && apty_tty_size(&tc, &tr) == APTY_OK) {
        cols = tc > APTY_MAX_DIM ? (long)APTY_MAX_DIM : tc;
        rows = tr > APTY_MAX_DIM ? (long)APTY_MAX_DIM : tr;
    }
    if (!cols) {
        cols = 80;
        rows = 24;
    }
    if (a->log && !(log = open_file(a->log, "wb"))) return fail(a, 1, "cannot open the --log file");
    if (spawn(a, &x, cols, rows, msg, sizeof msg)) {
        if (log) fclose(log);
        return fail(a, 1, msg);
    }
    if (a->raw && !a->json && apty_tty_isatty(0)) raw = apty_tty_enter_raw(&saved) == APTY_OK;
#ifdef _WIN32
    if (!raw) {
        if (have_out && !a->json) SetConsoleMode(hout, out_mode | 0x0004 | 0x0008);
        if (have_in) SetConsoleMode(hin, in_mode | ENABLE_WINDOW_INPUT);
        SetConsoleCtrlHandler(on_ctrl, TRUE);
    }
#else
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGWINCH, &sa, 0);
    if (!raw) sigaction(SIGINT, &sa, 0);
#endif
    for (;;) {
        long long now = now_ms(), until = -1;
        if (a->timeout > 0) until = start + a->timeout;
        if (exited_at >= 0 && (until < 0 || exited_at + 2000 < until)) until = exited_at + 2000;
        if (until >= 0 && now >= until) {
            timed_out = exited_at < 0;
            break;
        }
        rc = stdin_open ? apty_poll_stdin(x.p, until < 0 ? -1 : (int)(until - now), &ev) : apty_poll(x.p, until < 0 ? -1 : (int)(until - now), &ev);
        if (g_int) {
            g_int = 0;
            apty_signal(x.p, APTY_SIG_INT);
        }
        if (g_winch && !a->cols && apty_tty_size(&tc, &tr) == APTY_OK) apty_resize(x.p, tc > APTY_MAX_DIM ? (uint16_t)APTY_MAX_DIM : tc, tr > APTY_MAX_DIM ? (uint16_t)APTY_MAX_DIM : tr);
        g_winch = 0;
        if (rc < 0) break;
        if (rc == APTY_TIMEOUT) continue;
        if (ev & APTY_POLL_STDIN) stdin_open = !forward_stdin(x.p, raw);
        if (ev & APTY_POLL_READ) bytes += pump(&x, log, !a->json, &eof);
        if ((ev & APTY_POLL_EXIT) && exited_at < 0) exited_at = now_ms();
        if (eof) break;
    }
    if (eof && !timed_out) {
        /* the output can end before the exit status shows: wait for it (until --timeout-ms), in
         * slices so that Ctrl+C still reaches the program; with the program's terminal gone, this
         * one leaves raw mode and Ctrl+C is ours again */
        if (raw) {
            apty_tty_restore(&saved);
            raw = 0;
#ifdef _WIN32
            SetConsoleCtrlHandler(on_ctrl, TRUE);
#else
            sigaction(SIGINT, &sa, 0);
#endif
        }
        for (;;) {
            long long now = now_ms();
            int slice = 50;
            if (a->timeout > 0 && now >= start + a->timeout) {
                timed_out = 1;
                break;
            }
            if (a->timeout > 0 && start + a->timeout - now < slice) slice = (int)(start + a->timeout - now);
            if (apty_wait(x.p, slice, &code) == APTY_OK) {
                got = 1;
                break;
            }
            if (g_int) {
                g_int = 0;
                apty_signal(x.p, APTY_SIG_INT);
            }
        }
    }
    if (timed_out) apty_kill(x.p);
    if (!got) got = apty_wait(x.p, timed_out ? 5000 : 0, &code) == APTY_OK;
    if (code < 0) got = 0; /* reaped elsewhere: no code to report */
    apty_close(x.p);
    if (raw) apty_tty_restore(&saved);
#ifdef _WIN32
    if (!raw) {
        if (have_out && !a->json) SetConsoleMode(hout, out_mode);
        if (have_in) SetConsoleMode(hin, in_mode);
    }
#endif
    if (log) fclose(log);
    if (a->json) {
        buf b = {0, 0, 0};
        json_head(&b, "run", !timed_out);
        if (timed_out) {
            bkey(&b, "error");
            bjs(&b, "timed out");
        }
        bkey(&b, "exit_code");
        if (timed_out || !got) bstr(&b, "null");
        else bnum(&b, code);
        bkey(&b, "timed_out");
        bstr(&b, timed_out ? "true" : "false");
        bkey(&b, "cols");
        bnum(&b, cols);
        bkey(&b, "rows");
        bnum(&b, rows);
        bkey(&b, "bytes");
        bnum(&b, (long long)bytes);
        bkey(&b, "elapsed_ms");
        bnum(&b, now_ms() - start);
        bstr(&b, "}\n");
        out_buf(&b);
        return timed_out ? 1 : 0;
    }
    return timed_out ? 124 : !got ? 1 : code;
}

/* ------------------------------------------------------------------ render */

static int cmd_render(args *a)
{
    sess x;
    buf in = {0, 0, 0}, b = {0, 0, 0};
    FILE *f = stdin;
    char chunk[65536], *text;
    size_t n;
    memset(&x, 0, sizeof x);
    if (a->in && !(f = open_file(a->in, "rb"))) return fail(a, 1, "cannot open the --in file");
#ifdef _WIN32
    if (!a->in) _setmode(_fileno(stdin), _O_BINARY);
#endif
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) bput(&in, chunk, n);
    if (ferror(f)) {
        if (a->in) fclose(f);
        free(in.p);
        return fail(a, 1, "cannot read the input");
    }
    if (a->in) fclose(f);
    if (new_screen(&x, a->cols ? a->cols : 80, a->rows ? a->rows : 24)) {
        free(in.p);
        return fail(a, 1, "out of memory");
    }
    apty_screen_feed(x.s, in.p ? in.p : "", in.n);
    text = screen_text(x.s, 0);
    if (a->json) {
        json_head(&b, "render", 1);
        bkey(&b, "bytes");
        bnum(&b, (long long)in.n);
        bkey(&b, "replies");
        bjson(&b, x.answers.p ? x.answers.p : "", x.answers.n);
        json_screen(&b, x.s, text);
        bstr(&b, "}\n");
    } else {
        bstr(&b, text ? text : "");
    }
    apty_free(text);
    apty_screen_free(x.s);
    free(in.p);
    free(x.answers.p);
    out_buf(&b);
    return 0;
}

/* ------------------------------------------------------------------ info */

static int cmd_info(args *a)
{
    buf b = {0, 0, 0};
    uint16_t c = 0, r = 0;
    int tty = apty_tty_size(&c, &r) == APTY_OK;
#ifdef _WIN32
    const char *os = "windows";
#elif defined(__APPLE__)
    const char *os = "macos";
#elif defined(__linux__)
    const char *os = "linux";
#else
    const char *os = "posix";
#endif
    if (a->json) {
        json_head(&b, "info", 1);
        bkey(&b, "backend");
        bjs(&b, apty_backend_name());
        bkey(&b, "available");
        bstr(&b, apty_backend_available() ? "true" : "false");
        bkey(&b, "os");
        bjs(&b, os);
        bkey(&b, "stdin_tty");
        bstr(&b, apty_tty_isatty(0) ? "true" : "false");
        bkey(&b, "stdout_tty");
        bstr(&b, apty_tty_isatty(1) ? "true" : "false");
        bkey(&b, "tty_cols");
        if (tty) bnum(&b, c);
        else bstr(&b, "null");
        bkey(&b, "tty_rows");
        if (tty) bnum(&b, r);
        else bstr(&b, "null");
        bstr(&b, ",\"max_cols\":1000,\"max_rows\":1000,\"scrollback_default\":1000,\"scrollback_max\":100000,\"csi_params\":16,"
                 "\"osc_max\":4096}\n");
    } else {
        char t[256];
        snprintf(t, sizeof t, "acuens-pty %s\nbackend: %s (%s)\nos: %s\nstdin tty: %s, stdout tty: %s\n", APTY_VERSION, apty_backend_name(),
                 apty_backend_available() ? "available" : "not available", os, apty_tty_isatty(0) ? "yes" : "no", apty_tty_isatty(1) ? "yes" : "no");
        bstr(&b, t);
        if (tty) {
            snprintf(t, sizeof t, "terminal: %u x %u\n", (unsigned)c, (unsigned)r);
            bstr(&b, t);
        }
    }
    out_buf(&b);
    return 0;
}

/* ------------------------------------------------------------------ selftest */

typedef struct results {
    buf names;
    unsigned char ok[64];
    int n, fails;
} results;

static void add_result(results *r, int ok, const char *name)
{
    if (r->n < 64) {
        bput(&r->names, name, strlen(name) + 1);
        r->ok[r->n++] = (unsigned char)ok;
    }
    if (!ok) r->fails++;
}

static void on_check(void *u, const char *line) { add_result((results *)u, !strncmp(line, "PASS ", 5), line + 5); }

static int self_path(const char *argv0, char *out, size_t cap)
{
#ifdef _WIN32
    wchar_t w[1024];
    DWORD n = GetModuleFileNameW(0, w, 1024);
    (void)argv0;
    return n > 0 && n < 1024 && WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, 0, 0) > 0;
#else
    if (strlen(argv0) >= cap) return 0;
    strcpy(out, argv0);
    return 1;
#endif
}

/* a real terminal: this program's --version through apty_spawn, read back through the screen */
static int pty_check(const char *argv0)
{
    char self[4096], *text;
    const char *av[3];
    sess x;
    apty_spawn_opts o;
    long long end = now_ms() + 15000;
    int eof = 0, code = -1, ok;
    unsigned ev;
    memset(&x, 0, sizeof x);
    if (!self_path(argv0, self, sizeof self) || new_screen(&x, 80, 5)) return 0;
    av[0] = self;
    av[1] = "--version";
    av[2] = 0;
    memset(&o, 0, sizeof o);
    o.argv = av;
    if (apty_spawn(&o, &x.p, 0) != APTY_OK) {
        apty_screen_free(x.s);
        return 0;
    }
    while (!eof && now_ms() < end)
        if (apty_poll(x.p, 200, &ev) == APTY_OK && (ev & APTY_POLL_READ)) pump(&x, 0, 0, &eof);
    text = screen_text(x.s, 0);
    ok = eof && text && strstr(text, "acuens-pty " APTY_VERSION) && apty_wait(x.p, 5000, &code) == APTY_OK && code == 0;
    apty_free(text);
    apty_close(x.p);
    apty_screen_free(x.s);
    return ok;
}

static int cmd_selftest(args *a, const char *argv0)
{
    results r;
    buf b = {0, 0, 0};
    const char *name;
    int i;
    char t[160];
    memset(&r, 0, sizeof r);
    apty_selftest(on_check, &r);
    snprintf(t, sizeof t, "pty: %s runs this program and its output reaches the screen", apty_backend_name());
    add_result(&r, pty_check(argv0), t);
    if (a->json) {
        json_head(&b, "selftest", r.fails == 0);
        bkey(&b, "checks");
        bnum(&b, r.n);
        bkey(&b, "failed");
        bnum(&b, r.fails);
        bkey(&b, "results");
        bput(&b, "[", 1);
    }
    for (i = 0, name = r.names.p; i < r.n; i++, name += strlen(name) + 1) {
        if (a->json) {
            bstr(&b, i ? ",{\"name\":" : "{\"name\":");
            bjs(&b, name);
            bstr(&b, r.ok[i] ? ",\"ok\":true}" : ",\"ok\":false}");
        } else {
            bstr(&b, r.ok[i] ? "PASS " : "FAIL ");
            bstr(&b, name);
            bput(&b, "\n", 1);
        }
    }
    if (a->json) {
        bstr(&b, "]}\n");
    } else {
        snprintf(t, sizeof t, "selftest: %d checks, %s\n", r.n, r.fails ? "FAILED" : "all PASS");
        bstr(&b, t);
    }
    free(r.names.p);
    out_buf(&b);
    return r.fails ? 1 : 0;
}

/* ------------------------------------------------------------------ bench */

static size_t g_allocs;
static void *count_alloc(void *ctx, size_t n)
{
    (void)ctx;
    g_allocs++;
    return malloc(n);
}
static void count_free(void *ctx, void *p)
{
    (void)ctx;
    free(p);
}

static uint32_t rnd(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

/* about 1 MiB of: 0 plain text, 1 dense SGR with TrueColor, 2 CJK */
static void bench_data(buf *b, int kind)
{
    uint32_t s = 12345u + (uint32_t)kind;
    char t[64];
    while (b->n < 1048576u) {
        int col = 0;
        while (col < 100) {
            unsigned w = 2 + rnd(&s) % 7, i;
            if (kind == 1) {
                unsigned k = rnd(&s) % 4;
                if (k == 0) snprintf(t, sizeof t, "\x1b[38;2;%u;%u;%um", rnd(&s) % 256, rnd(&s) % 256, rnd(&s) % 256);
                else if (k == 1) snprintf(t, sizeof t, "\x1b[48:2::%u:%u:%um", rnd(&s) % 256, rnd(&s) % 256, rnd(&s) % 256);
                else if (k == 2) snprintf(t, sizeof t, "\x1b[1;38;5;%um", rnd(&s) % 256);
                else snprintf(t, sizeof t, "\x1b[0m");
                bstr(b, t);
            }
            for (i = 0; i < w; i++) {
                if (kind == 2) {
                    char u[4];
                    int k = apty__utf8_put(0x4E00u + rnd(&s) % 0x5000u, u);
                    bput(b, u, (size_t)k);
                    col += 2;
                } else {
                    t[0] = (char)('a' + rnd(&s) % 26);
                    bput(b, t, 1);
                    col++;
                }
            }
            bput(b, " ", 1);
            col++;
        }
        bput(b, "\r\n", 2);
    }
}

static double bench_case(const buf *data, size_t *feed_allocs)
{
    double best = 0;
    int r, k;
    for (r = 0; r < 3; r++) {
        apty_screen *s = 0;
        apty_screen_opts o;
        double t0, t1, mbs;
        size_t a0;
        memset(&o, 0, sizeof o);
        o.cols = 120;
        o.rows = 40;
        if (apty_screen_new(&o, &s)) return 0;
        a0 = g_allocs;
        t0 = now_s();
        for (k = 0; k < 32; k++) apty_screen_feed(s, data->p, data->n);
        t1 = now_s();
        *feed_allocs += g_allocs - a0;
        apty_screen_free(s);
        mbs = (double)data->n * 32.0 / 1e6 / (t1 - t0 > 1e-9 ? t1 - t0 : 1e-9);
        if (mbs > best) best = mbs;
    }
    return best;
}

static int cmd_bench(args *a)
{
    static const char *const names[3] = {"plain", "ansi", "cjk"};
    static const double gates[3] = {150.0, 80.0, 0.0};
    buf data[3], b = {0, 0, 0};
    double mbs[3];
    size_t feed_allocs = 0;
    int i, ok = 1;
    char t[256];
    memset(data, 0, sizeof data);
    for (i = 0; i < 3; i++) bench_data(&data[i], i);
    apty_set_allocator(count_alloc, count_free, 0);
    for (i = 0; i < 3; i++) {
        mbs[i] = bench_case(&data[i], &feed_allocs);
        if (mbs[i] < gates[i]) ok = 0;
    }
    apty_set_allocator(0, 0, 0);
    if (feed_allocs) ok = 0;
    if (a->json) {
        json_head(&b, "bench", ok);
        for (i = 0; i < 3; i++) {
            snprintf(t, sizeof t, ",\"%s_mb_s\":%.1f", names[i], mbs[i]);
            bstr(&b, t);
        }
        snprintf(t, sizeof t, ",\"gate_plain_mb_s\":150,\"gate_ansi_mb_s\":80,\"feed_allocations\":%u,\"bytes_per_case\":%u}\n",
                 (unsigned)feed_allocs, (unsigned)(data[0].n * 32u));
        bstr(&b, t);
    } else {
        for (i = 0; i < 3; i++) {
            snprintf(t, sizeof t, "bench %-5s %8.1f MB/s  (%u bytes x 32 into a 120 x 40 screen)%s\n", names[i], mbs[i], (unsigned)data[i].n,
                     gates[i] > 0 ? (mbs[i] >= gates[i] ? "  gate PASS" : "  gate FAIL") : "");
            bstr(&b, t);
        }
        snprintf(t, sizeof t, "bench: %u allocations while feeding; %s\n", (unsigned)feed_allocs, ok ? "all gates PASS" : "FAILED");
        bstr(&b, t);
    }
    for (i = 0; i < 3; i++) free(data[i].p);
    out_buf(&b);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ main */

static int cli(int argc, char **argv)
{
    args a;
    char msg[256];
    int rc, i;
    memset(&a, 0, sizeof a);
    if (argc >= 2 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "--help"))) {
        if (argc > 2) {
            for (i = 2; i < argc; i++)
                if (!strcmp(argv[i], "--json")) a.json = 1;
            a.cmd_name = argv[1] + 2;
            snprintf(msg, sizeof msg, "%s takes no other argument", argv[1]);
            return fail(&a, 2, msg);
        }
        if (argv[1][2] == 'v') {
            out_bytes("acuens-pty " APTY_VERSION "\n", strlen("acuens-pty " APTY_VERSION "\n"));
        } else {
            size_t k;
            for (k = 0; k < sizeof HELP / sizeof HELP[0]; k++) out_bytes(HELP[k], strlen(HELP[k]));
        }
        return 0;
    }
    if (!parse(&a, argc, argv, msg, sizeof msg)) {
        rc = fail(&a, 2, msg);
    } else {
        switch (a.cmd) {
        case C_SELFTEST: rc = cmd_selftest(&a, argv[0]); break;
        case C_BENCH: rc = cmd_bench(&a); break;
        case C_INFO: rc = cmd_info(&a); break;
        case C_RUN: rc = cmd_run(&a); break;
        case C_EXEC: rc = cmd_exec(&a); break;
        default: rc = cmd_render(&a); break;
        }
    }
    free((void *)a.env);
    free(a.send_bytes);
    return rc;
}

#ifdef _WIN32
int wmain(int argc, wchar_t **wargv)
{
    char **argv = (char **)calloc((size_t)argc + 1u, sizeof *argv);
    UINT cp = GetConsoleOutputCP();
    int i, rc, console = apty_tty_isatty(1);
    if (!argv) return 1;
    for (i = 0; i < argc; i++) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, 0, 0, 0, 0);
        argv[i] = (char *)malloc(n > 0 ? (size_t)n : 1u);
        if (!argv[i]) return 1;
        argv[i][0] = 0;
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, argv[i], n, 0, 0);
    }
    _setmode(_fileno(stdout), _O_BINARY);
    if (console) SetConsoleOutputCP(CP_UTF8);
    rc = cli(argc, argv);
    if (console) SetConsoleOutputCP(cp);
    for (i = 0; i < argc; i++) free(argv[i]);
    free(argv);
    return rc;
}
#else
int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    return cli(argc, argv);
}
#endif
