/*
 * acuens/pty 1.0.0: pseudo terminals with process-tree control, and a VT100 / xterm parser with a
 * virtual screen, in pure C99. MIT License, Copyright (c) 2026 Acuens.
 *
 * Three layers, one header:
 *   - apty_spawn ... apty_close: a program on a pseudo terminal (Windows ConPTY with a Job Object,
 *     POSIX posix_openpt with a session and process group); killing or closing ends the whole tree.
 *   - apty_tty_*: the terminal this process runs in (raw mode, size).
 *   - apty_vt_* and apty_screen_*: a Paul Williams state machine and an xterm-compatible screen
 *     (colors, wide characters, alternate screen, scrollback, dirty rows). No system call and no
 *     heap allocation while bytes are fed; the same code builds for wasm32 with no imports.
 *
 * Text in and out is UTF-8. Every function that can fail returns an APTY_ status.
 */
#ifndef ACUENS_PTY_H
#define ACUENS_PTY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APTY_VERSION "1.0.0"
#define APTY_VERSION_MAJOR 1
#define APTY_VERSION_MINOR 0
#define APTY_VERSION_PATCH 0
#define APTY_SCHEMA "acuens-pty/1"

/* ------------------------------------------------------------------ status */

#define APTY_OK 0              /* done */
#define APTY_EOF 1             /* apty_read: the program's side of the terminal is closed, no more output */
#define APTY_WOULDBLOCK 2      /* apty_read: nothing to read now */
#define APTY_TIMEOUT 3         /* apty_poll, apty_wait: the time ran out */
#define APTY_ERR_ARG (-1)      /* a bad argument */
#define APTY_ERR_NOMEM (-2)    /* out of memory (the allocator returned NULL) */
#define APTY_ERR_IO (-3)       /* an operating system call failed */
#define APTY_ERR_NOT_FOUND (-4) /* no such program or directory */
#define APTY_ERR_PERM (-5)     /* permission denied */
#define APTY_ERR_SPAWN (-6)    /* the program could not be started for another reason */
#define APTY_ERR_UNSUPPORTED (-7) /* not on this system (Windows before 10 1809 has no ConPTY) */
#define APTY_ERR_STATE (-8)    /* not now: the program has exited, the terminal is closed */
#define APTY_ERR_LIMIT (-9)    /* a size limit (columns, rows, scrollback, command line) */

const char *apty_strerror(int status); /* a short English text, never NULL */
const char *apty_version(void);        /* APTY_VERSION */

/* Memory: every allocation of the library goes through these (NULL, NULL: malloc and free).
 * Set them before the first object is made; release must accept what alloc returned. */
typedef void *(*apty_alloc_fn)(void *ctx, size_t size);
typedef void (*apty_free_fn)(void *ctx, void *ptr);
void apty_set_allocator(apty_alloc_fn alloc, apty_free_fn release, void *ctx);
void apty_free(void *ptr); /* frees what the library handed out (apty_screen_dump_text) */

/* ------------------------------------------------------------------ processes on a pseudo terminal */

typedef struct apty_proc apty_proc;

#define APTY_ENV_MERGE 0   /* this process's environment, then env on top (same name: env wins) */
#define APTY_ENV_REPLACE 1 /* env alone */

typedef struct apty_spawn_opts {
    const char *const *argv; /* the program and its arguments, NULL-terminated; argv[0] is searched in PATH */
    const char *cwd;         /* working directory; NULL: this process's */
    const char *const *env;  /* "NAME=value" entries, NULL-terminated, or NULL */
    int env_mode;            /* APTY_ENV_MERGE or APTY_ENV_REPLACE */
    uint16_t cols, rows;     /* 1..1000; 0 and 0: 80 x 24 */
    uint32_t flags;          /* 0 */
} apty_spawn_opts;

/* Starts the program on a new pseudo terminal. TERM=xterm-256color and COLORTERM=truecolor are set
 * unless env names them. On failure *os_error (may be NULL) holds errno or GetLastError(). */
int apty_spawn(const apty_spawn_opts *opts, apty_proc **out, int *os_error);

/* Output, never blocking: APTY_OK with *got > 0, APTY_WOULDBLOCK, or APTY_EOF (*got = 0) once the
 * terminal is closed and drained; Linux's EIO after the last slave closes is APTY_EOF too. */
int apty_read(apty_proc *p, void *buf, size_t cap, size_t *got);
/* Input: writes all of buf (blocks while the terminal's input buffer is full). */
int apty_write(apty_proc *p, const void *buf, size_t len, size_t *done);

#define APTY_POLL_READ 1u  /* apty_read will not return APTY_WOULDBLOCK */
#define APTY_POLL_EXIT 2u  /* the program has exited (apty_wait has its code): wakes apty_poll once, then
                            * comes with every event; the output may still be draining until APTY_EOF */
#define APTY_POLL_STDIN 4u /* apty_poll_stdin: this process's standard input has data, an event or its end */
/* Waits up to timeout_ms (< 0: no limit) for output or the program's exit. No busy loop and no
 * thread: WaitForMultipleObjects on Windows, poll() elsewhere. APTY_OK with *events, or APTY_TIMEOUT
 * (also early, with no event, when a signal handler of this process ran). */
int apty_poll(apty_proc *p, int timeout_ms, unsigned *events);
/* The same, also waiting for this process's standard input (for a relay). A Windows pipe cannot be
 * waited on: it is looked at every 10 ms; a console, a file and every POSIX input are waited on. */
int apty_poll_stdin(apty_proc *p, int timeout_ms, unsigned *events);
int apty_resize(apty_proc *p, uint16_t cols, uint16_t rows);

#define APTY_SIG_INT 1  /* Ctrl+C: 0x03 into ConPTY's input; SIGINT to the process group */
#define APTY_SIG_EOF 2  /* Ctrl+D: 0x04 into the input */
#define APTY_SIG_QUIT 3 /* SIGQUIT to the process group (POSIX only) */
#define APTY_SIG_TERM 4 /* SIGTERM to the group; Windows: TerminateJobObject(137) */
#define APTY_SIG_KILL 5 /* SIGKILL to the group; Windows: TerminateJobObject(137) */
#define APTY_SIG_HUP 6  /* SIGHUP to the group; Windows: TerminateJobObject(137) */
#define APTY_SIG_TSTP 7 /* SIGTSTP to the group (POSIX only) */
int apty_signal(apty_proc *p, int sig);

/* Waits up to timeout_ms (< 0: no limit) for the program to exit: APTY_OK and its exit code (128 +
 * the signal number when a signal ended it on POSIX), or APTY_TIMEOUT. apty_read still gives what the
 * program wrote; one that writes more than its terminal holds (some KiB) exits only once that is read. */
int apty_wait(apty_proc *p, int timeout_ms, int *exit_code);
/* Ends the program and every process it started (the Job Object, the process group); exit code 137. */
int apty_kill(apty_proc *p);
/* Releases everything; whatever still runs in the tree is ended first. Never blocks on a full pipe. */
void apty_close(apty_proc *p);
int64_t apty_pid(const apty_proc *p);
const char *apty_backend_name(void); /* "conpty" or "posix" */
int apty_backend_available(void);    /* 1 when apty_spawn can work here (ConPTY present) */

/* ------------------------------------------------------------------ this process's terminal */

typedef struct apty_tty_state {
    uint64_t opaque[40];
} apty_tty_state;

int apty_tty_isatty(int which);                       /* 0 stdin, 1 stdout, 2 stderr: 1 or 0 */
int apty_tty_size(uint16_t *cols, uint16_t *rows);    /* APTY_OK, or APTY_ERR_IO when no terminal */
/* Raw mode: no echo, no line editing, no signals from keys; Windows: VT input and output, UTF-8 code
 * pages. *saved restores everything exactly. */
int apty_tty_enter_raw(apty_tty_state *saved);
int apty_tty_restore(const apty_tty_state *saved);

/* ------------------------------------------------------------------ the VT parser (events) */

#define APTY_VT_MAX_PARAMS 16
#define APTY_VT_STRING_MAX 4096 /* OSC payload limit: a longer one is dropped whole */

#define APTY_VT_PRINT 1      /* cp: a code point to show (U+FFFD for malformed UTF-8) */
#define APTY_VT_EXECUTE 2    /* cp: a C0 control (0x00..0x1F) */
#define APTY_VT_ESC 3        /* final, intermediates */
#define APTY_VT_CSI 4        /* final, marker, intermediates, params */
#define APTY_VT_OSC 5        /* data, len: the payload without its terminator */
#define APTY_VT_DCS_HOOK 6   /* final, marker, intermediates, params */
#define APTY_VT_DCS_PUT 7    /* data, len: passthrough bytes, in pieces */
#define APTY_VT_DCS_UNHOOK 8 /* the string ended */

typedef struct apty_vt_event {
    int kind;
    uint32_t cp;
    uint8_t final;
    uint8_t marker;      /* '<', '=', '>' or '?' right after CSI / DCS, else 0 */
    uint8_t ninter;      /* intermediate bytes (0x20..0x2F), at most 2 */
    uint8_t inter[2];
    uint8_t nparams;
    uint16_t subparams;  /* bit i set: params[i] came after ':' (38:2::r:g:b, 4:3) */
    int32_t params[APTY_VT_MAX_PARAMS]; /* -1: left out; values stop at 65535 */
    const uint8_t *data;
    size_t len;
} apty_vt_event;

typedef void (*apty_vt_handler)(void *user, const apty_vt_event *ev);
typedef struct apty_vt apty_vt;

int apty_vt_new(apty_vt_handler handler, void *user, apty_vt **out);
void apty_vt_feed(apty_vt *vt, const void *data, size_t len); /* any split of the stream gives the same events */
void apty_vt_reset(apty_vt *vt);
void apty_vt_free(apty_vt *vt);

/* ------------------------------------------------------------------ the virtual screen */

typedef struct apty_cell {
    uint32_t cp;      /* code point; 0 blank (never written or erased); 0 also in a WIDE_TRAIL cell */
    uint32_t fg, bg;  /* APTY_COLOR_* */
    uint16_t attrs;   /* APTY_ATTR_* */
    uint16_t link_id; /* OSC 8 hyperlink (apty_screen_link), 0 none; see APTY_SCREEN_LINKS */
} apty_cell;          /* 16 bytes: four little-endian uint32 words in wasm32 */

#define APTY_COLOR_DEFAULT 0u
#define APTY_COLOR_RGB(r, g, b) (0x01000000u | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
#define APTY_COLOR_INDEX(n) (0x02000000u | (uint32_t)(n)) /* 0..15 the 16 colors, 16..255 the 256 */
#define APTY_COLOR_KIND(c) ((uint32_t)(c) >> 24)          /* 0 default, 1 RGB, 2 index */

#define APTY_ATTR_BOLD 0x0001u
#define APTY_ATTR_DIM 0x0002u
#define APTY_ATTR_ITALIC 0x0004u
#define APTY_ATTR_UNDERLINE 0x0008u
#define APTY_ATTR_BLINK 0x0010u
#define APTY_ATTR_INVERSE 0x0020u
#define APTY_ATTR_HIDDEN 0x0040u
#define APTY_ATTR_STRIKE 0x0080u
#define APTY_ATTR_WIDE_LEAD 0x0100u  /* the left half of a wide character */
#define APTY_ATTR_WIDE_TRAIL 0x0200u /* its right half (cp 0) */
#define APTY_ATTR_OVERLINE 0x0400u
#define APTY_ATTR_UL_SHIFT 12        /* underline style: 1 single, 2 double, 3 curly, 4 dotted, 5 dashed */
#define APTY_ATTR_UL_MASK 0x7000u

#define APTY_MODE_CURSOR_KEYS 0x00001u     /* ?1 DECCKM */
#define APTY_MODE_ORIGIN 0x00002u          /* ?6 DECOM */
#define APTY_MODE_AUTOWRAP 0x00004u        /* ?7 DECAWM */
#define APTY_MODE_CURSOR_VISIBLE 0x00008u  /* ?25 DECTCEM */
#define APTY_MODE_ALT_SCREEN 0x00010u      /* ?47, ?1047, ?1049 */
#define APTY_MODE_MOUSE_X10 0x00020u       /* ?9 */
#define APTY_MODE_MOUSE_NORMAL 0x00040u    /* ?1000 */
#define APTY_MODE_MOUSE_BUTTON 0x00080u    /* ?1002 */
#define APTY_MODE_MOUSE_ANY 0x00100u       /* ?1003 */
#define APTY_MODE_MOUSE_SGR 0x00200u       /* ?1006 */
#define APTY_MODE_FOCUS 0x00400u           /* ?1004 */
#define APTY_MODE_BRACKETED_PASTE 0x00800u /* ?2004 */
#define APTY_MODE_SYNC_OUTPUT 0x01000u     /* ?2026: hold painting until it is reset */
#define APTY_MODE_INSERT 0x02000u          /* 4 IRM */
#define APTY_MODE_NEWLINE 0x04000u         /* 20 LNM */
#define APTY_MODE_KEYPAD_APP 0x08000u      /* ESC = */
#define APTY_MODE_REVERSE 0x10000u         /* ?5 DECSCNM */
#define APTY_MODE_CURSOR_BLINK 0x20000u    /* ?12 */

typedef struct apty_screen apty_screen;
typedef void (*apty_reply_fn)(void *user, const char *data, size_t len); /* bytes for the program, one whole answer a call */
typedef void (*apty_osc_fn)(void *user, int code, const char *data, size_t len);
typedef void (*apty_bell_fn)(void *user);

#define APTY_SCREEN_NO_SCROLLBACK 1u

typedef struct apty_screen_opts {
    uint16_t cols, rows;  /* 1..1000; 0 and 0: 80 x 24 */
    uint32_t scrollback;  /* rows kept above the screen, at most 100000; 0: 1000 */
    uint32_t flags;       /* APTY_SCREEN_NO_SCROLLBACK */
    apty_reply_fn reply;  /* answers: DSR 5n / 6n, DA1, DA2, DECRQM, XTWINOPS 18t */
    apty_osc_fn osc;      /* every OSC, after the screen took it in; OSC 52 (clipboard) only here */
    apty_bell_fn bell;
    void *user;
} apty_screen_opts;

typedef struct apty_cursor {
    uint16_t x, y;  /* 0-based */
    int visible;
    int style;      /* DECSCUSR: 0 default, 1..6 */
} apty_cursor;

int apty_screen_new(const apty_screen_opts *opts, apty_screen **out); /* opts may be NULL */
void apty_screen_free(apty_screen *s);
void apty_screen_feed(apty_screen *s, const void *data, size_t len);  /* no allocation, no system call */
int apty_screen_resize(apty_screen *s, uint16_t cols, uint16_t rows);
uint16_t apty_screen_cols(const apty_screen *s);
uint16_t apty_screen_rows(const apty_screen *s);
const apty_cell *apty_screen_row(const apty_screen *s, uint16_t row); /* cols cells; NULL past the end */
uint32_t apty_screen_row_gen(const apty_screen *s, uint16_t row);     /* grows each time the row changes */
uint32_t apty_screen_scrollback_count(const apty_screen *s);
const apty_cell *apty_screen_scrollback_row(const apty_screen *s, uint32_t index); /* 0 the oldest */
void apty_screen_cursor(const apty_screen *s, apty_cursor *cursor);
uint32_t apty_screen_modes(const apty_screen *s);
const char *apty_screen_title(const apty_screen *s);              /* OSC 0 / 2, valid UTF-8, "" none */
const char *apty_screen_cwd(const apty_screen *s);                /* OSC 7 URI, "" none */
const char *apty_screen_link(const apty_screen *s, uint16_t id);  /* OSC 8 URI, NULL none */
/* OSC 8: up to APTY_SCREEN_LINKS different URIs at a time. A link id stays with its URI while any
 * cell of the screens or the scrollback, the pen or a saved cursor holds it; an id no one holds is
 * reused. A new URI when every id is held gets no link (link_id 0): an existing cell never changes
 * its target. */
#define APTY_SCREEN_LINKS 64
int apty_screen_is_dirty(const apty_screen *s, uint16_t row);
void apty_screen_clear_dirty(apty_screen *s);

#define APTY_DUMP_SCROLLBACK 1u /* the scrollback first, then the screen */
/* The text as UTF-8: one line per row, trailing blanks and blank last rows cut, "\n" after each line.
 * *out is NUL-terminated; free it with apty_free. */
int apty_screen_dump_text(const apty_screen *s, unsigned flags, char **out, size_t *len);

/* ------------------------------------------------------------------ the rest */

int apty_wcwidth(uint32_t cp); /* 0 controls and combining marks, 2 East Asian wide and emoji, else 1 */

typedef void (*apty_log_fn)(void *user, const char *line);
/* Known answers for UTF-8, widths, the parser and the screen, in memory. Returns the number of
 * failed checks (0: all PASS); log (may be NULL) gets one line per check. */
int apty_selftest(apty_log_fn log, void *user);

#ifdef __cplusplus
}
#endif

#endif
