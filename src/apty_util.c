/* apty_util.c - the allocator hook, status texts, UTF-8 helpers. Freestanding. */
#include "apty_internal.h"

static apty_alloc_fn g_alloc;
static apty_free_fn g_release;
static void *g_ctx;

void apty_set_allocator(apty_alloc_fn alloc, apty_free_fn release, void *ctx)
{
    if (alloc && release) {
        g_alloc = alloc;
        g_release = release;
        g_ctx = ctx;
    } else {
        g_alloc = 0;
        g_release = 0;
        g_ctx = 0;
    }
}

void *apty__alloc(size_t n)
{
    if (n == 0) n = 1;
    return g_alloc ? g_alloc(g_ctx, n) : apty__sys_alloc(n);
}

void apty__free(void *p)
{
    if (!p) return;
    if (g_release) g_release(g_ctx, p);
    else apty__sys_free(p);
}

void apty_free(void *ptr) { apty__free(ptr); }

const char *apty_version(void) { return APTY_VERSION; }

const char *apty_strerror(int status)
{
    switch (status) {
    case APTY_OK: return "ok";
    case APTY_EOF: return "end of output";
    case APTY_WOULDBLOCK: return "no data yet";
    case APTY_TIMEOUT: return "timed out";
    case APTY_ERR_ARG: return "invalid argument";
    case APTY_ERR_NOMEM: return "out of memory";
    case APTY_ERR_IO: return "system call failed";
    case APTY_ERR_NOT_FOUND: return "no such program or directory";
    case APTY_ERR_PERM: return "permission denied";
    case APTY_ERR_SPAWN: return "cannot start the program";
    case APTY_ERR_UNSUPPORTED: return "not supported on this system";
    case APTY_ERR_STATE: return "not in this state";
    case APTY_ERR_LIMIT: return "over a size limit";
    default: return "unknown status";
    }
}

size_t apty__strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

int apty__utf8_put(uint32_t cp, char *out)
{
    unsigned char *o = (unsigned char *)out;
    if (cp >= 0xD800u && (cp <= 0xDFFFu || cp > 0x10FFFFu)) cp = 0xFFFDu;
    if (cp < 0x80u) {
        o[0] = (unsigned char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        o[0] = (unsigned char)(0xC0u | (cp >> 6));
        o[1] = (unsigned char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        o[0] = (unsigned char)(0xE0u | (cp >> 12));
        o[1] = (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu));
        o[2] = (unsigned char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    o[0] = (unsigned char)(0xF0u | (cp >> 18));
    o[1] = (unsigned char)(0x80u | ((cp >> 12) & 0x3Fu));
    o[2] = (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu));
    o[3] = (unsigned char)(0x80u | (cp & 0x3Fu));
    return 4;
}

/* one strict UTF-8 character at s (n > 0): its code point (U+FFFD for the maximal invalid subpart)
 * and its length */
static uint32_t utf8_next(const uint8_t *s, size_t n, size_t *used)
{
    uint8_t b = s[0], lo = 0x80, hi = 0xBF;
    uint32_t cp;
    size_t need, i;
    if (b < 0x80) {
        *used = 1;
        return b;
    }
    if (b >= 0xC2 && b <= 0xDF) {
        need = 1;
        cp = b & 0x1Fu;
    } else if (b >= 0xE0 && b <= 0xEF) {
        need = 2;
        cp = b & 0x0Fu;
        if (b == 0xE0) lo = 0xA0;
        if (b == 0xED) hi = 0x9F;
    } else if (b >= 0xF0 && b <= 0xF4) {
        need = 3;
        cp = b & 0x07u;
        if (b == 0xF0) lo = 0x90;
        if (b == 0xF4) hi = 0x8F;
    } else {
        *used = 1;
        return 0xFFFDu;
    }
    for (i = 1; i <= need; i++) {
        if (i >= n || s[i] < lo || s[i] > hi) {
            *used = i;
            return 0xFFFDu;
        }
        cp = (cp << 6) | (s[i] & 0x3Fu);
        lo = 0x80;
        hi = 0xBF;
    }
    *used = need + 1;
    return cp;
}

size_t apty__utf8_clean(char *dst, size_t cap, const uint8_t *src, size_t len)
{
    size_t i = 0, o = 0, used;
    char tmp[4];
    while (i < len) {
        uint32_t cp = utf8_next(src + i, len - i, &used);
        int k;
        i += used;
        if (cp < 0x20u || (cp >= 0x7Fu && cp < 0xA0u)) continue;
        k = apty__utf8_put(cp, tmp);
        if (o + (size_t)k + 1 > cap) break;
        APTY_MEMCPY(dst + o, tmp, (size_t)k);
        o += (size_t)k;
    }
    dst[o] = 0;
    return o;
}
