/* apty_internal.h - what the sources share. No system header: the parser, the screen and the widths
 * build freestanding (wasm32) from this file and acuens_pty.h alone. */
#ifndef APTY_INTERNAL_H
#define APTY_INTERNAL_H

#include "acuens_pty.h"

#define APTY_MEMCPY(d, s, n) __builtin_memcpy((d), (s), (n))
#define APTY_MEMMOVE(d, s, n) __builtin_memmove((d), (s), (n))
#define APTY_MEMSET(d, c, n) __builtin_memset((d), (c), (n))

#define APTY_MAX_DIM 1000u
#define APTY_SCROLLBACK_DEFAULT 1000u
#define APTY_SCROLLBACK_MAX 100000u

/* ---- memory (apty_util.c) and the platform's allocator (apty_win.c, apty_posix.c, apty_wasm.c) */
void *apty__alloc(size_t n);
void apty__free(void *p);
void *apty__sys_alloc(size_t n);
void apty__sys_free(void *p);

/* ---- the screen (apty_screen.c): 1 when every OSC 8 link count matches the cells that hold it
 * (the screens and the live scrollback) and no unused scrollback row holds one; for test_pty */
int apty__screen_links_ok(const apty_screen *s);

/* ---- small helpers (apty_util.c) */
size_t apty__strlen(const char *s);
int apty__utf8_put(uint32_t cp, char *out); /* 1..4 bytes; a surrogate or > U+10FFFF as U+FFFD */
/* copies src as valid UTF-8 without C0 / C1 controls into dst (cap > 0), NUL-terminated, cut on a
 * character boundary; returns the bytes written */
size_t apty__utf8_clean(char *dst, size_t cap, const uint8_t *src, size_t len);

/* ---- the parser (apty_vt.c), shared by apty_vt and apty_screen */
enum {
    APTY__GROUND, APTY__ESC, APTY__ESC_INT, APTY__CSI_ENTRY, APTY__CSI_PARAM, APTY__CSI_INT, APTY__CSI_IGNORE,
    APTY__DCS_ENTRY, APTY__DCS_PARAM, APTY__DCS_INT, APTY__DCS_PASS, APTY__DCS_IGNORE, APTY__OSC, APTY__SOS
};

typedef struct apty__parser apty__parser;

typedef struct apty__sink {
    void (*print)(void *ctx, uint32_t cp);
    void (*print_ascii)(void *ctx, const uint8_t *s, size_t n); /* 0x20..0x7E only */
    void (*execute)(void *ctx, uint8_t c);
    void (*esc)(void *ctx, const apty__parser *p, uint8_t final);
    void (*csi)(void *ctx, const apty__parser *p, uint8_t final);
    void (*osc)(void *ctx, const uint8_t *s, size_t n);
    void (*dcs)(void *ctx, const apty__parser *p, int kind, const uint8_t *s, size_t n); /* APTY_VT_DCS_* */
} apty__sink;

struct apty__parser {
    const apty__sink *sink;
    void *ctx;
    uint8_t state;
    uint8_t marker;
    uint8_t ninter;
    uint8_t inter[2];
    uint8_t nparams;
    uint8_t ignore;   /* too many intermediates: the sequence is dropped */
    uint8_t over;     /* too many parameters: the rest are dropped */
    uint8_t str_over; /* the OSC payload passed APTY_VT_STRING_MAX */
    uint8_t final;    /* DCS: the final byte of the hook */
    uint8_t u_need, u_lo, u_hi;
    uint16_t subparams;
    uint32_t u_cp;
    int32_t params[APTY_VT_MAX_PARAMS];
    size_t slen;
    uint8_t sbuf[APTY_VT_STRING_MAX];
};

void apty__parser_init(apty__parser *p, const apty__sink *sink, void *ctx);
void apty__parser_feed(apty__parser *p, const uint8_t *s, size_t n);
int32_t apty__param(const apty__parser *p, unsigned i, int32_t def); /* def when left out */

#endif
