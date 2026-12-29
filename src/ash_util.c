/* ash_util.c - memory, buffers, sorting, numbers, UTF-8, SHA-256, formats. No system calls. */
#include "ash_internal.h"

#include <stdlib.h>

const char *ash_version(void) { return ASH_VERSION; }

const char *ash_strerror(int code) {
    return code > 0 || code < ASH_ERR_IO ? "unknown error" : ash_i_nth("ok\0error\0bad argument\0out of memory\0over the limit of steps\0cancelled\0cannot read the script", -code);
}
const char *ash_i_errstr(int e) {
    return e < 0 || e >= E_COUNT ? "Unknown error" : ash_i_nth(
        "Success\0Operation not permitted\0No such file or directory\0Interrupted system call\0Input/output error\0"
        "Bad file descriptor\0Resource temporarily unavailable\0Cannot allocate memory\0Permission denied\0"
        "Device or resource busy\0File exists\0Invalid cross-device link\0Not a directory\0Is a directory\0"
        "Invalid argument\0Too many open files\0Text file busy\0File too large\0No space left on device\0Illegal seek\0"
        "Read-only file system\0Too many links\0Broken pipe\0File name too long\0Directory not empty\0"
        "Too many levels of symbolic links\0Exec format error\0Operation not supported\0restricted", e);
}

/* ------------------------------------------------------------------ memory */

#ifdef ASH_TRACK_ALLOC
static int64_t g_blocks, g_calls, g_fail = -1;

void ash_i_alloc_stats(int64_t *blocks, int64_t *calls) {
    if (blocks) *blocks = A_GET(&g_blocks);
    if (calls) *calls = A_GET(&g_calls);
}
void ash_i_alloc_fail_at(int64_t n) { A_SET(&g_fail, n); }
static __attribute__((noinline)) void failed(void) { A_INC(&g_calls); } /* a place for a breakpoint */
static int fails(void) {
    A_INC(&g_calls);
    if (A_GET(&g_fail) < 0 || A_ADD(&g_fail, -1) != -1) return 0;
    failed();
    return 1;
}
void *ash_i_alloc(size_t n) {
    void *p;
    if (n > ASH_ALLOC_MAX || fails() || !(p = malloc(n ? n : 1))) return NULL;
    memset(p, 0xa5, n ? n : 1); /* what is read before it was written shows up */
    A_INC(&g_blocks);
    return p;
}
void *ash_i_realloc(void *q, size_t n) {
    if (!q) return ash_i_alloc(n);
    return n > ASH_ALLOC_MAX || fails() ? NULL : realloc(q, n ? n : 1);
}
void ash_i_free(void *p) {
    if (p) (void)A_TALLY(&g_blocks, -1);
    free(p);
}
#else
void *ash_i_alloc(size_t n) { return n > ASH_ALLOC_MAX ? NULL : malloc(n ? n : 1); }
void *ash_i_realloc(void *p, size_t n) { return n > ASH_ALLOC_MAX ? NULL : realloc(p, n ? n : 1); }
void ash_i_free(void *p) { free(p); }
#endif

void *ash_i_zalloc(size_t n) {
    void *p = ash_i_alloc(n);
    if (p) memset(p, 0, n);
    return p;
}

char *ash_i_dup(const char *s, size_t n) {
    char *p = n < ASH_ALLOC_MAX ? (char *)ash_i_alloc(n + 1) : NULL;
    if (!p) return NULL;
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

char *ash_i_sdup(const char *s) { return ash_i_dup(s, strlen(s)); }

int ash_i_room(ash_buf *b, size_t n) {
    size_t cap;
    char *p;
    if (b->err) return -1;
    if (n >= ASH_ALLOC_MAX - b->n || (b->max && n > b->max - (b->n < b->max ? b->n : b->max))) {
        b->err = E_FBIG;
        return -1;
    }
    if (b->n + n < b->cap) return 0;
    cap = b->cap < 48 ? 64 : b->cap > ASH_ALLOC_MAX / 2 ? ASH_ALLOC_MAX : b->cap * 2;
    if (cap <= b->n + n) cap = b->n + n + 1;
    if (!(p = (char *)ash_i_realloc(b->p, cap))) {
        b->err = E_NOMEM;
        return -1;
    }
    b->p = p, b->cap = cap;
    b->p[b->n] = 0;
    return 0;
}
int ash_i_put(ash_buf *b, const void *p, size_t n) {
    if (ash_i_room(b, n)) return -1;
    if (n) memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = 0;
    return 0;
}
int ash_i_putc(ash_buf *b, int c) {
    if (b->n + 1 >= b->cap || b->err || b->max) {
        const char ch = (char)c;
        return ash_i_put(b, &ch, 1);
    }
    b->p[b->n++] = (char)c;
    b->p[b->n] = 0;
    return 0;
}
int ash_i_puts(ash_buf *b, const char *s) { return ash_i_put(b, s, strlen(s)); }
const char *ash_i_str(const ash_buf *b) { return b->p && b->n ? b->p : ""; }
void ash_i_bfree(ash_buf *b) {
    ash_i_free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
    b->err = 0;
}

/* ------------------------------------------------------------------ arenas */

enum { BLOCK = 2048, ALIGN = 16, HEAD = (sizeof(ash_block) + ALIGN - 1) & ~(ALIGN - 1) };

void *ash_i_anew(ash_arena *a, size_t n) {
    ash_block *b = a->top;
    char *p;
    if (n > ASH_ALLOC_MAX / 2) return NULL;
    n = (n + ALIGN - 1) & ~(size_t)(ALIGN - 1);
    if (!b || b->cap - b->n < n) {
        size_t cap = b && b->cap < 65536 ? b->cap * 2 : BLOCK;
        if (b && b->cap >= 65536) cap = 65536;
        if (cap < n) cap = n;
        if (!(b = (ash_block *)ash_i_alloc(HEAD + cap))) return NULL;
        b->prev = a->top, b->n = 0, b->cap = cap;
        a->top = b;
    }
    p = (char *)b + HEAD + b->n;
    b->n += n;
    memset(p, 0, n);
    return p;
}
char *ash_i_adup(ash_arena *a, const char *s, size_t n) {
    char *p = n < ASH_ALLOC_MAX / 2 ? (char *)ash_i_anew(a, n + 1) : NULL;
    if (p && n) memcpy(p, s, n);
    return p;
}
ash_mark ash_i_mark(const ash_arena *a) {
    ash_mark m;
    m.top = a->top;
    m.n = a->top ? a->top->n : 0;
    return m;
}
void ash_i_release(ash_arena *a, ash_mark m) {
    while (a->top && a->top != m.top) {
        ash_block *b = a->top;
        if (!m.top && !b->prev && b->cap == BLOCK) { /* the first one stays for the next command */
            b->n = 0;
            return;
        }
        a->top = b->prev;
        ash_i_free(b);
    }
    if (a->top) a->top->n = m.n;
}
void ash_i_afree(ash_arena *a) {
    while (a->top) {
        ash_block *b = a->top;
        a->top = b->prev;
        ash_i_free(b);
    }
}

/* ------------------------------------------------------------------ sorting */

int ash_i_sort(void **v, size_t n, int (*cmp)(const void *, const void *, void *), void *ctx) {
    void **t, **a = v, **b;
    size_t w, i;
    for (i = 1; i < n && cmp(v[i - 1], v[i], ctx) <= 0; i++) {
    }
    if (i >= n) return 0;
    if (n > ASH_ALLOC_MAX / sizeof *t || !(t = (void **)ash_i_alloc(n * sizeof *t))) return -1;
    b = t;
    for (i = 0; i < n; i += 8) { /* runs of 8 by insertion */
        const size_t e = n - i < 8 ? n : i + 8;
        size_t j, k;
        for (j = i + 1; j < e; j++) {
            void *x = v[j];
            for (k = j; k > i && cmp(v[k - 1], x, ctx) > 0; k--) v[k] = v[k - 1];
            v[k] = x;
        }
    }
    for (w = 8; w < n; w = w > n / 2 ? n : w * 2) {
        for (i = 0; i < n; i += w > (n - i) / 2 ? n - i : 2 * w) {
            const size_t m = n - i < w ? n : i + w, e = n - m < w ? n : m + w;
            size_t l = i, r = m, o = i;
            if (m == e || cmp(a[m - 1], a[m], ctx) <= 0) {
                memcpy(b + i, a + i, (e - i) * sizeof *a);
                continue;
            }
            while (l < m && r < e) b[o++] = cmp(a[l], a[r], ctx) <= 0 ? a[l++] : a[r++];
            while (l < m) b[o++] = a[l++];
            while (r < e) b[o++] = a[r++];
        }
        { void **s = a; a = b; b = s; }
    }
    if (a != v) memcpy(v, a, n * sizeof *v);
    ash_i_free(t);
    return 0;
}

/* ------------------------------------------------------------------ text and numbers */

int ash_i_utf8(const char *str, size_t n, uint32_t *cp) {
    const uint8_t *const s = (const uint8_t *)str;
    uint32_t c = n ? s[0] : 0;
    size_t i, l = 1;
    *cp = c;
    if (c >= 0x80) {
        l = c < 0xc2 || c > 0xf4 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (!l || n < l) return 0;
        c &= 0x7fu >> l;
        for (i = 1; i < l; i++) {
            if ((s[i] & 0xc0) != 0x80) return 0;
            c = c << 6 | (s[i] & 63);
        }
        if ((l > 2 && c < (l == 3 ? 0x800u : 0x10000u)) || c - 0xd800 < 0x800 || c > 0x10ffff) return 0;
        *cp = c;
    }
    return n ? (int)l : 0;
}
uint32_t ash_i_char(const char **s, const char *e) {
    uint32_t c;
    const int k = ash_i_utf8(*s, (size_t)(e - *s), &c);
    *s += k ? k : 1;
    return k ? c : ASH_BAD_CHAR + c;
}
int ash_i_put_char(ash_buf *b, uint32_t c) {
    char d[4];
    const int bad = c >= ASH_BAD_CHAR, n = c < 0x80 || bad ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    int i;
    for (i = n; --i > 0; c >>= 6) d[i] = (char)(0x80 | (c & 63));
    d[0] = (char)(n == 1 ? c : (0xf00u >> n) | c);
    return ash_i_put(b, d, (size_t)n);
}
size_t ash_i_back(const char *s, size_t i) { /* where the character in front of i starts */
    size_t k = i - 1;
    const char *p;
    while (k && i - k < 4 && ((uint8_t)s[k] & 0xc0) == 0x80) k--;
    p = s + k, ash_i_char(&p, s + i);
    return p == s + i ? k : i - 1;
}
size_t ash_i_utf8_len(const char *s, size_t n) {
    const char *const e = s + n;
    size_t k = 0;
    for (; s < e; k++) ash_i_char(&s, e);
    return k;
}

int64_t ash_i_widths(const char *s, size_t n) {
    const char *const e = s + n;
    int64_t w = 0;
    while (s < e) w += ash_i_width(ash_i_char(&s, e));
    return w;
}
/* the columns of a terminal: none for what goes on top of another character, two for what East Asian scripts
 * use and for emoji (Unicode 16; of what combines, the scripts people type most) */
int ash_i_width(uint32_t c) {
    ASH_TABLE(uint16_t) NONE[][2] = {{0x300, 0x36f}, {0x483, 0x489}, {0x591, 0x5bd}, {0x610, 0x61a}, {0x64b, 0x65f}, {0x93a, 0x93a}, {0x93c, 0x93c}, {0x941, 0x948}, {0x94d, 0x94d}, {0xe31, 0xe31},
                                       {0xe34, 0xe3a}, {0xe47, 0xe4e}, {0x1ab0, 0x1ace}, {0x1dc0, 0x1dff}, {0x200b, 0x200f}, {0x2028, 0x202e}, {0x2060, 0x2064}, {0x20d0, 0x20f0}, {0x302a, 0x302d},
                                       {0x3099, 0x309a}, {0xfe00, 0xfe0f}, {0xfe20, 0xfe2f}, {0xfeff, 0xfeff}};
    ASH_TABLE(uint16_t) WIDE[][2] = {{0x1100, 0x115f}, {0x231a, 0x231b}, {0x2329, 0x232a}, {0x23e9, 0x23ec}, {0x23f0, 0x23f0}, {0x23f3, 0x23f3}, {0x25fd, 0x25fe}, {0x2614, 0x2615}, {0x2630, 0x2637},
                                       {0x2648, 0x2653}, {0x267f, 0x267f}, {0x268a, 0x268f}, {0x2693, 0x2693}, {0x26a1, 0x26a1}, {0x26aa, 0x26ab}, {0x26bd, 0x26be}, {0x26c4, 0x26c5}, {0x26ce, 0x26ce},
                                       {0x26d4, 0x26d4}, {0x26ea, 0x26ea}, {0x26f2, 0x26f3}, {0x26f5, 0x26f5}, {0x26fa, 0x26fa}, {0x26fd, 0x26fd}, {0x2705, 0x2705}, {0x270a, 0x270b}, {0x2728, 0x2728},
                                       {0x274c, 0x274c}, {0x274e, 0x274e}, {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27b0, 0x27b0}, {0x27bf, 0x27bf}, {0x2b1b, 0x2b1c}, {0x2b50, 0x2b50},
                                       {0x2b55, 0x2b55}, {0x2e80, 0x303e}, {0x3041, 0xa4c6}, {0xa960, 0xa97c}, {0xac00, 0xd7a3}, {0xf900, 0xfaff}, {0xfe10, 0xfe19}, {0xfe30, 0xfe6b}, {0xff01, 0xff60},
                                       {0xffe0, 0xffe6}};
    ASH_TABLE(uint16_t) HIGH[][2] = {/* less 0x10000 */ {0x6fe0, 0xb2fb}, {0xd300, 0xd376}, {0xf004, 0xf004}, {0xf0cf, 0xf0cf}, {0xf18e, 0xf18e}, {0xf191, 0xf19a}, {0xf200, 0xf265}, {0xf300, 0xf320},
                                       {0xf32d, 0xf335}, {0xf337, 0xf37c}, {0xf37e, 0xf393}, {0xf3a0, 0xf3ca}, {0xf3cf, 0xf3d3}, {0xf3e0, 0xf3f0}, {0xf3f4, 0xf3f4}, {0xf3f8, 0xf43e}, {0xf440, 0xf440},
                                       {0xf442, 0xf4fc}, {0xf4ff, 0xf53d}, {0xf54b, 0xf54e}, {0xf550, 0xf567}, {0xf57a, 0xf57a}, {0xf595, 0xf596}, {0xf5a4, 0xf5a4}, {0xf5fb, 0xf64f}, {0xf680, 0xf6c5},
                                       {0xf6cc, 0xf6cc}, {0xf6d0, 0xf6d2}, {0xf6d5, 0xf6df}, {0xf6eb, 0xf6ec}, {0xf6f4, 0xf6fc}, {0xf7e0, 0xf7f0}, {0xf90c, 0xf93a}, {0xf93c, 0xf945}, {0xf947, 0xf9ff},
                                       {0xfa70, 0xfaf8}};
    const uint16_t(*r)[2] = c < 0x10000 ? WIDE : HIGH;
    size_t i, n = c < 0x10000 ? COUNT(WIDE) : COUNT(HIGH);
    if (c < 32 || c == 127) return 0;
    if (c < 0x300) return 1;
    if (c >= 0x20000) return c < 0x40000 ? 2 : c < 0xe0000 || c >= 0xe0200;
    for (i = 0; i < COUNT(NONE) && c >= NONE[i][0]; i++)
        if (c <= NONE[i][1]) return 0;
    for (c &= 0xffff, i = 0; i < n && c >= r[i][0]; i++)
        if (c <= r[i][1]) return 2;
    return 1;
}

int ash_i_int(const char *s, int64_t *v) {
    int neg;
    uint64_t r = 0;
    while (IS_SPACE(*s)) s++;
    neg = *s == '-';
    if (*s == '-' || *s == '+') s++;
    if (!IS_DIGIT(*s)) return 0;
    for (; IS_DIGIT(*s); s++) {
        const unsigned d = (unsigned)(*s - '0');
        if (r > (UINT64_MAX - d) / 10) return 0;
        r = r * 10 + d;
    }
    while (IS_SPACE(*s)) s++;
    if (*s || r > (uint64_t)INT64_MAX + (unsigned)neg) return 0;
    *v = neg ? (int64_t)(0 - r) : (int64_t)r;
    return 1;
}

int ash_i_size(const char *s, uint64_t *v) {
    ASH_TABLE(char) U[] = "KMGTPE";
    uint64_t r = 0, f = 1;
    if (!IS_DIGIT(*s)) return 0;
    for (; IS_DIGIT(*s); s++) {
        const unsigned d = (unsigned)(*s - '0');
        if (r > (UINT64_MAX - d) / 10) return 0;
        r = r * 10 + d;
    }
    if (*s == 'b' && !s[1]) {
        f = 512, s++;
    } else if (*s) {
        const char *u = strchr(U, TO_UPPER(*s));
        const int k = u ? (int)(u - U) + 1 : 0;
        const unsigned base = s[1] == 'B' ? 1000 : 1024;
        int i;
        if (!k) return 0;
        for (i = 0; i < k; i++) f *= base;
        s += s[1] == 'i' && s[2] == 'B' ? 3 : s[1] == 'B' ? 2 : 1;
    }
    if (*s || (r && f > UINT64_MAX / r)) return 0;
    *v = r * f;
    return 1;
}

int ash_i_duration(const char *s, int64_t *ns) {
    uint64_t w = 0, frac = 0, scale = 100000000;
    int any = 0;
    unsigned mul;
    for (; IS_DIGIT(*s); s++, any = 1)
        if ((w = w * 10 + (unsigned)(*s - '0')) > 1000000000) w = 1000000000; /* thirty years are for ever */
    if (*s == '.')
        for (s++; IS_DIGIT(*s); s++, any = 1) frac += (unsigned)(*s - '0') * scale, scale /= 10;
    if (!any) return 0;
    mul = !*s || *s == 's' ? 1 : *s == 'm' ? 60 : *s == 'h' ? 3600 : *s == 'd' ? 86400 : 0;
    if (!mul || (*s && s[1])) return 0;
    if (w > 2300000000u / mul) w = 2300000000u / mul; /* less than INT64_MAX / 4 ns, as `infinity` is */
    *ns = (int64_t)(w * mul * 1000000000u + frac * mul);
    return 1;
}

int ash_i_isname(const char *s, size_t n) {
    size_t i;
    if (!n || !IS_NAME1(s[0])) return 0;
    for (i = 1; i < n; i++)
        if (!IS_NAME(s[i])) return 0;
    return 1;
}

int64_t ash_i_days(int64_t y, int m, int d) { /* since 1970-01-01 */
    int64_t era;
    unsigned yoe, doy;
    if (m <= 2) y--;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153u * (unsigned)(m > 2 ? m - 3 : m + 9) + 2) / 5 + (unsigned)d - 1;
    return era * 146097 + (int64_t)(yoe * 365 + yoe / 4 - yoe / 100 + doy) - 719468;
}
void ash_i_civil(int64_t z, int *y, int *m, int *d) {
    int64_t era;
    unsigned doe, yoe, doy, mp;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)((int64_t)yoe + era * 400 + (*m <= 2));
}

/* ------------------------------------------------------------------ SHA-256 (FIPS 180-4) */

ASH_TABLE(uint32_t) K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))

static void sha256_blocks(uint32_t h[8], const uint8_t *p, size_t blocks) {
    for (; blocks; blocks--, p += 64) {
        uint32_t w[64], s[8], t1, t2;
        int i;
        for (i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
        for (; i < 64; i++)
            w[i] = w[i - 16] + w[i - 7] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3) +
                   (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10);
        memcpy(s, h, 32);
        for (i = 0; i < 64; i++) {
            t1 = s[7] + (ROR(s[4], 6) ^ ROR(s[4], 11) ^ ROR(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + K[i] + w[i];
            t2 = (ROR(s[0], 2) ^ ROR(s[0], 13) ^ ROR(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            s[7] = s[6], s[6] = s[5], s[5] = s[4], s[4] = s[3] + t1, s[3] = s[2], s[2] = s[1], s[1] = s[0], s[0] = t1 + t2;
        }
        for (i = 0; i < 8; i++) h[i] += s[i];
    }
}
void ash_i_sha256_init(ash_sha256 *s) {
    ASH_TABLE(uint32_t) H[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memset(s, 0, sizeof *s);
    memcpy(s->h, H, 32);
}
void ash_i_sha256_update(ash_sha256 *s, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    const size_t have = (size_t)(s->total & 63);
    s->total += n;
    if (have) {
        const size_t k = n < 64 - have ? n : 64 - have;
        if (k) memcpy(s->buf + have, p, k);
        if (have + k < 64) return;
        sha256_blocks(s->h, s->buf, 1);
        p += k, n -= k;
    }
    sha256_blocks(s->h, p, n / 64);
    if (n & 63) memcpy(s->buf, p + (n & ~(size_t)63), n & 63);
}
void ash_i_sha256_final(ash_sha256 *s, uint8_t out[32]) {
    size_t have = (size_t)(s->total & 63);
    const uint64_t bits = s->total * 8;
    int i;
    s->buf[have++] = 0x80;
    if (have > 56) {
        memset(s->buf + have, 0, 64 - have);
        sha256_blocks(s->h, s->buf, 1);
        have = 0;
    }
    memset(s->buf + have, 0, 56 - have);
    for (i = 0; i < 8; i++) s->buf[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_blocks(s->h, s->buf, 1);
    for (i = 0; i < 32; i++) out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i & 3)));
}

uint64_t ash_i_hash(const void *p, size_t n) {
    const uint8_t *s = (const uint8_t *)p;
    uint64_t h = n * UINT64_C(0x9e3779b97f4a7c15), v;
    for (; n >= 8; s += 8, n -= 8) {
        memcpy(&v, s, 8);
        h = (h ^ v) * UINT64_C(0xff51afd7ed558ccd);
        h ^= h >> 32;
    }
    for (v = 0; n; n--) v = v << 8 | *s++;
    h = (h ^ v) * UINT64_C(0xc4ceb9fe1a85ec53);
    return h ^ h >> 29;
}

/* ------------------------------------------------------------------ formats */

static void pad(ash_buf *b, int n, int fill) {
    for (; n > 0; n--) ash_i_putc(b, fill);
}
static void number(ash_buf *b, uint64_t v, unsigned base, int neg, int width, int fill) {
    char t[24];
    int i = 24;
    do t[--i] = (char)('0' + v % base);
    while (v /= base);
    width -= 24 - i + neg;
    if (fill == ' ') pad(b, width, ' ');
    if (neg) ash_i_putc(b, '-');
    if (fill == '0') pad(b, width, '0');
    ash_i_put(b, t + i, (size_t)(24 - i));
}
int ash_i_putu(ash_buf *b, uint64_t v) { return number(b, v, 10, 0, 0, 0), b->err; }
int ash_i_puti(ash_buf *b, int64_t v) { return number(b, v < 0 ? 0 - (uint64_t)v : (uint64_t)v, 10, v < 0, 0, 0), b->err; }
void ash_i_vfmt(ash_buf *b, const char *f, va_list ap) {
    for (;; f++) {
        const char *const p = f;
        int width = 0, fill = ' ', left = 0;
        f += strcspn(f, "%");
        ash_i_put(b, p, (size_t)(f - p));
        if (!*f) return;
        if (*++f == '-') left = 1, f++;
        if (*f == '0') fill = '0', f++;
        if (*f == '*') width = va_arg(ap, int), f++;
        for (; IS_DIGIT(*f); f++) width = width * 10 + *f - '0';
        switch (*f) {
            case 'e': case 's': {
                const char *s = *f == 'e' ? ash_i_errstr(va_arg(ap, int)) : va_arg(ap, const char *);
                if (!s) s = "";
                if (width && !left) pad(b, width - (int)strlen(s), ' ');
                ash_i_puts(b, s);
                if (left) pad(b, width - (int)strlen(s), ' ');
                break;
            }
            case 'c': ash_i_putc(b, va_arg(ap, int)); break;
            case 'o': number(b, va_arg(ap, unsigned), 8, 0, width, fill); break;
            case 'd': case 'l': {
                const int64_t v = *f == 'd' ? va_arg(ap, int) : va_arg(ap, int64_t);
                number(b, v < 0 ? 0 - (uint64_t)v : (uint64_t)v, 10, v < 0, width, fill);
                break;
            }
            default: ash_i_putc(b, *f);
        }
    }
}
void ash_i_fmt(ash_buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ash_i_vfmt(b, fmt, ap);
    va_end(ap);
}
char *ash_i_keep(ash_shell *sh, const char *s) {
    char *const d = ash_i_adup(&sh->mem, s, strlen(s));
    if (!d) ash_i_oom(sh);
    return d;
}
char *ash_i_vafmt(ash_shell *sh, const char *fmt, va_list ap) {
    ash_buf b = {0};
    char *s;
    ash_i_vfmt(&b, fmt, ap);
    s = b.err ? NULL : ash_i_adup(&sh->mem, ash_i_str(&b), b.n);
    ash_i_bfree(&b);
    if (!s) ash_i_oom(sh);
    return s;
}
char *ash_i_afmt(ash_shell *sh, const char *fmt, ...) {
    va_list ap;
    char *s;
    va_start(ap, fmt);
    s = ash_i_vafmt(sh, fmt, ap);
    va_end(ap);
    return s;
}
const char *ash_i_num(ash_shell *sh, int64_t v) {
    char *p = sh->num + sizeof sh->num;
    uint64_t u = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    *--p = 0;
    do *--p = (char)('0' + u % 10);
    while (u /= 10);
    if (v < 0) *--p = '-';
    return p;
}

int ash_i_in_name(unsigned c) { return IS_ALNUM(c) || c == '_'; }
int ash_i_is_space(unsigned c) { return SPACE_HERE(c); }
int ash_i_down(int c) { return IS_UPPER(c) ? c + 32 : c; }
int ash_i_up(int c) { return UPPER_HERE(c); }
