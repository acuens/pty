/* apty_vt.c - the DEC VT500 parser of Paul Williams with a strict streaming UTF-8 decoder, and the
 * public event interface on top of it. One byte at a time is O(1); any split of the input gives the
 * same calls; no allocation and no system call. Freestanding. */
#include "apty_internal.h"

void apty__parser_init(apty__parser *p, const apty__sink *sink, void *ctx)
{
    APTY_MEMSET(p, 0, sizeof *p);
    p->sink = sink;
    p->ctx = ctx;
    p->state = APTY__GROUND;
}

int32_t apty__param(const apty__parser *p, unsigned i, int32_t def)
{
    if (i >= p->nparams || p->params[i] < 0) return def;
    return p->params[i];
}

static void clear_seq(apty__parser *p)
{
    p->marker = 0;
    p->ninter = 0;
    p->nparams = 0;
    p->ignore = 0;
    p->over = 0;
    p->subparams = 0;
}

static void collect(apty__parser *p, uint8_t b)
{
    if (p->ninter < 2) p->inter[p->ninter++] = b;
    else p->ignore = 1;
}

static void param_first(apty__parser *p)
{
    if (p->nparams == 0) {
        p->nparams = 1;
        p->params[0] = -1;
    }
}

static void param_digit(apty__parser *p, uint8_t b)
{
    int32_t *v;
    param_first(p);
    if (p->over) return;
    v = &p->params[p->nparams - 1];
    if (*v < 0) *v = 0;
    *v = *v * 10 + (b - '0');
    if (*v > 65535) *v = 65535;
}

static void param_sep(apty__parser *p, uint8_t b)
{
    param_first(p);
    if (p->over) return;
    if (p->nparams >= APTY_VT_MAX_PARAMS) {
        p->over = 1;
        return;
    }
    if (b == ':') p->subparams = (uint16_t)(p->subparams | (1u << p->nparams));
    p->params[p->nparams++] = -1;
}

/* a pending UTF-8 sequence cut short: one U+FFFD for it */
static void utf8_flush(apty__parser *p)
{
    if (p->u_need) {
        p->u_need = 0;
        p->sink->print(p->ctx, 0xFFFDu);
    }
}

/* b >= 0x80 in GROUND (Unicode table 3-7, maximal subparts replaced by U+FFFD) */
static void utf8_byte(apty__parser *p, uint8_t b)
{
    if (p->u_need) {
        if (b >= p->u_lo && b <= p->u_hi) {
            p->u_cp = (p->u_cp << 6) | (b & 0x3Fu);
            p->u_lo = 0x80;
            p->u_hi = 0xBF;
            if (--p->u_need == 0) p->sink->print(p->ctx, p->u_cp);
            return;
        }
        utf8_flush(p);
    }
    p->u_lo = 0x80;
    p->u_hi = 0xBF;
    if (b >= 0xC2 && b <= 0xDF) {
        p->u_need = 1;
        p->u_cp = b & 0x1Fu;
    } else if (b >= 0xE0 && b <= 0xEF) {
        p->u_need = 2;
        p->u_cp = b & 0x0Fu;
        if (b == 0xE0) p->u_lo = 0xA0;
        if (b == 0xED) p->u_hi = 0x9F;
    } else if (b >= 0xF0 && b <= 0xF4) {
        p->u_need = 3;
        p->u_cp = b & 0x07u;
        if (b == 0xF0) p->u_lo = 0x90;
        if (b == 0xF4) p->u_hi = 0x8F;
    } else {
        p->sink->print(p->ctx, 0xFFFDu);
    }
}

static void osc_end(apty__parser *p)
{
    if (!p->str_over) p->sink->osc(p->ctx, p->sbuf, p->slen);
    p->slen = 0;
    p->str_over = 0;
}

static void dcs_hook(apty__parser *p, uint8_t b)
{
    if (p->ignore) {
        p->state = APTY__DCS_IGNORE;
        return;
    }
    p->final = b;
    p->slen = 0;
    p->state = APTY__DCS_PASS;
    p->sink->dcs(p->ctx, p, APTY_VT_DCS_HOOK, 0, 0);
}

static void dcs_put(apty__parser *p, uint8_t b)
{
    if (p->slen == sizeof p->sbuf) {
        p->sink->dcs(p->ctx, p, APTY_VT_DCS_PUT, p->sbuf, p->slen);
        p->slen = 0;
    }
    p->sbuf[p->slen++] = b;
}

static void dcs_end(apty__parser *p)
{
    if (p->slen) p->sink->dcs(p->ctx, p, APTY_VT_DCS_PUT, p->sbuf, p->slen);
    p->slen = 0;
    p->sink->dcs(p->ctx, p, APTY_VT_DCS_UNHOOK, 0, 0);
}

/* CSI and DCS share the parameter grammar: 1 parameter byte, 0 final, -1 nothing to do */
static void csi_byte(apty__parser *p, uint8_t b, int entry, uint8_t to_param, uint8_t to_ignore)
{
    if (b <= 0x39) {
        param_digit(p, b);
        p->state = to_param;
    } else if (b == ':' || b == ';') {
        param_sep(p, b);
        p->state = to_param;
    } else if (entry) {
        p->marker = b;
        p->state = to_param;
    } else {
        p->state = to_ignore;
    }
}

static void step(apty__parser *p, uint8_t b)
{
    const apty__sink *k = p->sink;
    if (b == 0x1B || b == 0x18 || b == 0x1A) {
        if (p->state == APTY__GROUND) utf8_flush(p);
        else if (p->state == APTY__OSC && b == 0x1B) osc_end(p); /* ESC \ (ST), or any ESC, ends it */
        else if (p->state == APTY__DCS_PASS) dcs_end(p);
        if (b == 0x1B) {
            clear_seq(p);
            p->state = APTY__ESC;
        } else {
            p->slen = 0;
            p->state = APTY__GROUND;
            k->execute(p->ctx, b);
        }
        return;
    }
    switch (p->state) {
    case APTY__GROUND:
        if (b >= 0x80) {
            utf8_byte(p, b);
            return;
        }
        utf8_flush(p);
        if (b < 0x20) k->execute(p->ctx, b);
        else if (b < 0x7F) k->print_ascii(p->ctx, &b, 1);
        return;
    case APTY__ESC:
    case APTY__ESC_INT:
        if (b < 0x20) {
            k->execute(p->ctx, b);
        } else if (b < 0x30) {
            collect(p, b);
            p->state = APTY__ESC_INT;
        } else if (b < 0x7F) {
            if (p->state == APTY__ESC && b == '[') {
                p->state = APTY__CSI_ENTRY;
            } else if (p->state == APTY__ESC && b == ']') {
                p->slen = 0;
                p->str_over = 0;
                p->state = APTY__OSC;
            } else if (p->state == APTY__ESC && b == 'P') {
                p->state = APTY__DCS_ENTRY;
            } else if (p->state == APTY__ESC && (b == 'X' || b == '^' || b == '_')) {
                p->state = APTY__SOS;
            } else {
                p->state = APTY__GROUND;
                if (!p->ignore) k->esc(p->ctx, p, b);
            }
        }
        return;
    case APTY__CSI_ENTRY:
    case APTY__CSI_PARAM:
    case APTY__CSI_INT:
        if (b < 0x20) {
            k->execute(p->ctx, b);
        } else if (b < 0x30) {
            collect(p, b);
            p->state = APTY__CSI_INT;
        } else if (b < 0x40) {
            if (p->state == APTY__CSI_INT) p->state = APTY__CSI_IGNORE;
            else csi_byte(p, b, p->state == APTY__CSI_ENTRY, APTY__CSI_PARAM, APTY__CSI_IGNORE);
        } else if (b < 0x7F) {
            p->state = APTY__GROUND;
            if (!p->ignore) k->csi(p->ctx, p, b);
        }
        return;
    case APTY__CSI_IGNORE:
        if (b < 0x20) k->execute(p->ctx, b);
        else if (b >= 0x40 && b < 0x7F) p->state = APTY__GROUND;
        return;
    case APTY__DCS_ENTRY:
    case APTY__DCS_PARAM:
    case APTY__DCS_INT:
        if (b < 0x20) return;
        if (b < 0x30) {
            collect(p, b);
            p->state = APTY__DCS_INT;
        } else if (b < 0x40) {
            if (p->state == APTY__DCS_INT) p->state = APTY__DCS_IGNORE;
            else csi_byte(p, b, p->state == APTY__DCS_ENTRY, APTY__DCS_PARAM, APTY__DCS_IGNORE);
        } else if (b < 0x7F) {
            dcs_hook(p, b);
        }
        return;
    case APTY__DCS_PASS:
        if (b != 0x7F) dcs_put(p, b);
        return;
    case APTY__OSC:
        if (b == 0x07) {
            osc_end(p);
            p->state = APTY__GROUND;
        } else if (b >= 0x20) {
            if (p->slen < sizeof p->sbuf) p->sbuf[p->slen++] = b;
            else p->str_over = 1;
        }
        return;
    default: /* DCS_IGNORE, SOS / PM / APC: wait for ESC, CAN or SUB */
        return;
    }
}

void apty__parser_feed(apty__parser *p, const uint8_t *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        if (p->state == APTY__GROUND && p->u_need == 0 && s[i] >= 0x20 && s[i] < 0x7F) {
            size_t j = i + 1;
            while (j < n && s[j] >= 0x20 && s[j] < 0x7F) j++;
            p->sink->print_ascii(p->ctx, s + i, j - i);
            i = j;
            continue;
        }
        step(p, s[i++]);
    }
}

/* ------------------------------------------------------------------ apty_vt: events for the caller */

struct apty_vt {
    apty__parser p;
    apty_vt_handler handler;
    void *user;
};

static void emit(struct apty_vt *v, apty_vt_event *e) { v->handler(v->user, e); }

static void ev_init(apty_vt_event *e, int kind)
{
    APTY_MEMSET(e, 0, sizeof *e);
    e->kind = kind;
}

static void ev_seq(apty_vt_event *e, const apty__parser *p, uint8_t final)
{
    unsigned i;
    e->final = final;
    e->marker = p->marker;
    e->ninter = p->ninter;
    e->inter[0] = p->inter[0];
    e->inter[1] = p->inter[1];
    e->nparams = p->nparams;
    e->subparams = p->subparams;
    for (i = 0; i < p->nparams; i++) e->params[i] = p->params[i];
}

static void vt_print(void *ctx, uint32_t cp)
{
    apty_vt_event e;
    ev_init(&e, APTY_VT_PRINT);
    e.cp = cp;
    emit((struct apty_vt *)ctx, &e);
}

static void vt_print_ascii(void *ctx, const uint8_t *s, size_t n)
{
    while (n--) vt_print(ctx, *s++);
}

static void vt_execute(void *ctx, uint8_t c)
{
    apty_vt_event e;
    ev_init(&e, APTY_VT_EXECUTE);
    e.cp = c;
    emit((struct apty_vt *)ctx, &e);
}

static void vt_esc(void *ctx, const apty__parser *p, uint8_t final)
{
    apty_vt_event e;
    ev_init(&e, APTY_VT_ESC);
    e.final = final;
    e.ninter = p->ninter;
    e.inter[0] = p->inter[0];
    e.inter[1] = p->inter[1];
    emit((struct apty_vt *)ctx, &e);
}

static void vt_csi(void *ctx, const apty__parser *p, uint8_t final)
{
    apty_vt_event e;
    ev_init(&e, APTY_VT_CSI);
    ev_seq(&e, p, final);
    emit((struct apty_vt *)ctx, &e);
}

static void vt_osc(void *ctx, const uint8_t *s, size_t n)
{
    apty_vt_event e;
    ev_init(&e, APTY_VT_OSC);
    e.data = s;
    e.len = n;
    emit((struct apty_vt *)ctx, &e);
}

static void vt_dcs(void *ctx, const apty__parser *p, int kind, const uint8_t *s, size_t n)
{
    apty_vt_event e;
    ev_init(&e, kind);
    if (kind == APTY_VT_DCS_HOOK) ev_seq(&e, p, p->final);
    e.data = s;
    e.len = n;
    emit((struct apty_vt *)ctx, &e);
}

static const apty__sink vt_sink = {vt_print, vt_print_ascii, vt_execute, vt_esc, vt_csi, vt_osc, vt_dcs};

int apty_vt_new(apty_vt_handler handler, void *user, apty_vt **out)
{
    struct apty_vt *v;
    if (!out) return APTY_ERR_ARG;
    *out = 0;
    if (!handler) return APTY_ERR_ARG;
    v = (struct apty_vt *)apty__alloc(sizeof *v);
    if (!v) return APTY_ERR_NOMEM;
    v->handler = handler;
    v->user = user;
    apty__parser_init(&v->p, &vt_sink, v);
    *out = v;
    return APTY_OK;
}

void apty_vt_feed(apty_vt *vt, const void *data, size_t len)
{
    if (vt && data) apty__parser_feed(&vt->p, (const uint8_t *)data, len);
}

void apty_vt_reset(apty_vt *vt)
{
    if (vt) apty__parser_init(&vt->p, &vt_sink, vt);
}

void apty_vt_free(apty_vt *vt) { apty__free(vt); }
