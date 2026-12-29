/*
 * ash_awk.c - awk, as POSIX has it, over UTF-8. The program is translated in one go into instructions for
 * a machine with a stack, so that functions that call themselves do not need the stack of the thread.
 * Texts are counted and in one list with all other memory, which is given back at the end, however the
 * program ends; what may be held is limited. A record is split when a field is asked for.
 * The mathematical functions are written here: the same digits on every system.
 */
#include "ash_internal.h"

#define FN(name) int ash_i_bi_##name##_(ash_call *c)

enum { MAX_CALLS = 64, MAX_NEST = 400, MAX_WIDTH = 1000000, CACHED = 64 };

/* ------------------------------------------------------------------ mathematics */

static double from_bits(uint64_t b) {
    double d;
    memcpy(&d, &b, sizeof d);
    return d;
}
static uint64_t to_bits(double d) {
    uint64_t b;
    memcpy(&b, &d, sizeof b);
    return b;
}
#define INF from_bits(UINT64_C(0x7ff) << 52)
#define NOT_A_NUMBER from_bits(UINT64_C(0xfff8) << 48)
static int minus(double d) { return (int)(to_bits(d) >> 63); }
static double size_of(double d) { return minus(d) ? -d : d; }
static int finite(double d) { return d - d == 0; }
static double whole_part(double d) { return size_of(d) < 0x1p53 ? (double)(int64_t)d : d; }

static double scale(double v, int k) { /* v * 2^k */
    for (; k > 0; k--) v *= 2;
    for (; k < 0; k++) v /= 2;
    return v;
}
static double parts(double v, int *k) { /* v = m * 2^k, m from 1 up to 2; v is positive */
    for (*k = 0; v >= 2; ++*k) v /= 2;
    for (; v < 1; --*k) v *= 2;
    return v;
}
/* 1 + q/n' (1 + q/n'' (...)), from the end: n' is 1, 2, 3 ...; or 1 * 2, 3 * 4 ...; or 2 * 3, 4 * 5 ... */
static double terms(double q, int n, int step) {
    double s = 1;
    for (; n > 1 - (step == 1); n -= step) s = 1 + q / (step == 1 ? n : n * (n - 1)) * s;
    return s;
}
static double thirds(double q) { /* 1 + q/3 + q^2/5 ... */
    double s = 0;
    int n = 45;
    for (; n > 0; n -= 2) s = q * s + 1. / n;
    return s;
}
static double expo(double x) {
    const double k = whole_part(x * 1.4426950408889634 + (x < 0 ? -.5 : .5));
    if (x != x) return x;
    if (size_of(x) > 750) return x < 0 ? 0 : INF;
    return scale(terms(x - k * 6.93147180369123816490e-01 - k * 1.90821492927058770002e-10, 17, 1), (int)k);
}
static double ln(double v) {
    int k;
    double m;
    if (v != v || v == INF) return v;
    if (!(v > 0)) return v < 0 ? NOT_A_NUMBER : -INF;
    m = parts(v, &k);
    if (m > 1.4142135) m /= 2, k++;
    m = (m - 1) / (m + 1);
    return k * 6.93147180369123816490e-01 + (2 * m * thirds(m * m) + k * 1.90821492927058770002e-10);
}
static double root(double v) { /* digit by digit: rounded as it must be */
    uint64_t m, r = 0, q = 0;
    int k, i;
    if (v < 0) return NOT_A_NUMBER;
    if (v == 0 || !finite(v)) return v;
    m = (uint64_t)(parts(v, &k) * 0x1p52);
    if (k & 1) m <<= 1, k--;
    for (i = 26; i > -28; i--) {
        r = r << 2 | (i < 0 ? 0 : m >> (2 * i) & 3);
        q <<= 1;
        if (r > 2 * q) r -= 2 * q + 1, q++;
    }
    return scale((double)((q >> 1) + (q & 1)), k / 2 - 52);
}
static double rest(double x, double y) { /* exactly what is left of x */
    double r = size_of(x), t;
    const double b = size_of(y);
    if (!finite(x) || y != y || b == 0) return NOT_A_NUMBER;
    for (t = b; t <= r / 2;) t *= 2;
    for (; r >= b; t /= 2)
        if (r >= t) r -= t;
    return minus(x) ? -r : r;
}
static double wave(double v, int q) { /* the sine; q 1: the cosine */
    double r = finite(v) ? size_of(v) : NOT_A_NUMBER, k;
    if (r > 0x1p30) r = rest(r, 0x1.921fb54442d18p+2); /* no digit of it means much any more */
    k = whole_part(r * 0x1.45f306dc9c883p-1 + .5);
    if (r != r) return r;
    r = r - k * 1.57079632673412561417e+00 - k * 6.07710050630396597660e-11 - k * 2.02226624879595063154e-21;
    if (!q && minus(v)) q = 2;
    q += (int)k;
    r = q & 1 ? terms(-r * r, 20, 2) : r * terms(-r * r, 21, 2);
    return q & 2 ? -r : r;
}
static double angle(double y, double x) {
    const double a = size_of(y), b = size_of(x), half = 0x1.921fb54442d18p+0;
    double r = a > b ? b / a : a == b ? a != 0 : a / b;
    const int far = r > .4142;
    if (y != y || x != x) return NOT_A_NUMBER;
    if (far) r = (r - 1) / (r + 1);
    r *= thirds(-r * r);
    if (far) r += half / 2;
    if (a > b) r = half - r;
    if (minus(x)) r = 2 * half - r;
    return minus(y) ? -r : r;
}
static double power(double x, double y) { /* the whole part of y by multiplication */
    const double n = size_of(y), k = whole_part(n);
    double r = 1, z = size_of(x);
    unsigned u = k < 2048 ? (unsigned)k : 0;
    const double l = k == n && u == k ? 0 : (n - u) * ln(z);
    if (y == 0 || x == 1) return 1;
    if (x < 0 && k != n) return NOT_A_NUMBER;
    for (; u; u >>= 1, z *= z)
        if (u & 1) r *= z;
    r *= expo(l);
    if (y < 0) r = 1 / r;
    return x < 0 && rest(k, 2) == 1 ? -r : r;
}

/* ------------------------------------------------------------------ values */

typedef struct str {
    uint32_t refs, hash; /* 0: not known */
    size_t n, len;       /* len: characters and 1; 0: not known */
    char s[];
} str;
typedef struct arr arr;
enum {
    T_NUM = 1, T_STR = 2, T_MAYBE = 4 /* from the input: a number if it looks like one */, T_ARR = 8,
    T_REF = 16 /* a parameter: the variable i of the caller, which may still become an array */, T_RE = 32, T_MARK = 64
};
typedef struct val { /* T_STR | T_NUM: both */
    double d;
    union {
        str *s;
        arr *a;
        ptrdiff_t i;
    } u;
    int t;
} val;
typedef struct elem {
    struct elem *next; /* in its slot */
    str *key;
    val v;
} elem;
struct arr {
    uint32_t refs;
    size_t n, cap;
    elem **slot;
};

enum {
    I_CONST, I_GET, I_ARG, I_SET, I_POP, I_JMP, I_IF, I_TRUTH, I_ARITH, I_CMP, I_CAT, I_RE, I_MATCH, I_IN, I_DEL, I_KEYS, I_EACH, I_DONE,
    I_CALL, I_RET, I_FN, I_SPLIT, I_SUB, I_GETLINE, I_PRINT, I_PRINTF, I_STOP
};
/* where a value is: a global variable, a parameter; an element of one of these, or a field, whose name is on the stack */
enum { K_GLOBAL, K_LOCAL, K_ELEM, K_LELEM, K_FIELD, K_NONE };
typedef struct ins {
    uint8_t op, k;
    uint16_t n;
    int a; /* a jump: how far */
    int line;
} ins;
typedef struct func {
    int start, params;
} func;
typedef struct frame {
    const ins *back;
    size_t fp;
} frame;

enum { V_NF, V_NR, V_FNR, V_RSTART, V_RLENGTH, V_FS, V_OFS, V_ORS, V_RS, V_SUBSEP, V_CONVFMT, V_OFMT, V_ENVIRON, V_ARGC, V_ARGV, V_FILENAME, V_LAST };
ASH_TABLE(char) VARS[] = "NF\0NR\0FNR\0RSTART\0RLENGTH\0FS\0OFS\0ORS\0RS\0SUBSEP\0CONVFMT\0OFMT\0ENVIRON\0ARGC\0ARGV\0FILENAME\0";

typedef struct big { /* in front of all memory */
    struct big *prev, *next;
    size_t n, none;
} big;
typedef struct dyn { /* a pattern that is made while it runs */
    str *key;
    ash_re *re;
} dyn;
enum { IO_NONE, IO_FILE, IO_APPEND, IO_PIPE, IO_READ, IO_CMD };
typedef struct stream {
    struct stream *next;
    str *name;
    ash_file *f;
    int kind;
    ash_buf out;
    ash_in in;
    ash_job *job;
} stream;

typedef struct awk { /* what is used most is in front, and the tables are at the end: that makes short instructions */
    ash_call *c;
    ins *code;
    val *g, *st, *fp, *f; /* global variables; the stack, on it the parameters; the fields, 0: the record */
    const ins *at;        /* what runs */
    int n;                /* instructions */
    int tok, op, line;    /* the token; TK_SET: with what, TK_FN: which one */
    const char *s, *t;    /* what follows; the token */
    size_t tn;
    int place; /* the last instruction reads what could be given a value; else -1 */
    int no_gt; /* > and | are where print writes to */
    stream *io;
    size_t nf;
    ash_buf b;
    ash_buf num, spec;
    int nest, brk, cont, in_fn, section;
    int list; /* print: a ( may begin all of its arguments; then how many there were */
    const char *e;
    const char **params, **names, **fnames;
    int nparams, nnames, nfn, nk, nre;
    int split, stale, conv; /* conv: in the middle of CONVFMT */
    func *fn;
    val *k; /* constants */
    ash_re **re;
    size_t room, cap, fcap; /* room: of what may be held */
    val none; /* a field that is not there: an empty text */
    str *gap; /* what is between two paragraphs */
    ash_shell *base_sh;
    int argi, opened, used, code_st, parts;
    int last[3]; /* BEGIN, records, END: the jump at the end of the last part */
    double seed;
    uint64_t rnd;
    big all;
    frame fr[MAX_CALLS];
    dyn dy[CACHED];
} awk;

static int line_of(const awk *a) { return a->at ? a->at->line : a->line; }
static ASH_NORETURN void bad(awk *a, const char *what) { ash_i_die(a->c, "line %d: %s", line_of(a), what); }
static ASH_NORETURN void bad_text(awk *a, const char *what, const char *s, size_t n) { ash_i_die(a->c, "line %d: %s '%s'", line_of(a), what, ash_i_xdup(a->c, s, MIN(n, 200))); }
static ASH_NORETURN void failed(awk *a, const char *what, int e) {
    if (e == E_RESTRICTED) a->c->bad = 126;
    ash_i_die(a->c, "line %d: %s: %e", line_of(a), what, e);
}
static void spend(awk *a, size_t n) {
    ash_i_xspend(a->c, n);
}

static void *grab(awk *a, size_t n) { /* all zero */
    big *b;
    if (n > a->room) bad(a, "too much data in memory");
    if (!(b = (big *)ash_i_zalloc(n + sizeof *b))) ash_i_xoom(a->c);
    a->room -= n;
    b->n = n, b->prev = &a->all, b->next = a->all.next;
    b->next->prev = a->all.next = b;
    spend(a, n);
    return b + 1;
}
static void give(awk *a, void *p) {
    big *const b = (big *)p - 1;
    a->room += b->n;
    b->next->prev = b->prev, b->prev->next = b->next;
    ash_i_free(b);
}
static void *more(awk *a, void *p, size_t *cap, size_t need, size_t each) { /* an array that has room for need */
    const size_t old = *cap;
    void *q;
    if (need <= old) return p;
    if (need > ASH_ALLOC_MAX / each / 2) need = ASH_ALLOC_MAX / each; /* which is too much */
    *cap = need + need / 2 + 8;
    q = grab(a, *cap * each);
    if (p) memcpy(q, p, old * each), give(a, p);
    return q;
}

static str *room_for(awk *a, size_t n) {
    str *const s = (str *)grab(a, offsetof(str, s) + n + 1);
    s->refs = 1, s->n = n;
    return s;
}
static str *text_of(awk *a, const char *p, size_t n) {
    str *const s = room_for(a, n);
    if (n) memcpy(s->s, p, n);
    return s;
}
static void sound(awk *a, const ash_buf *b) {
    if (b->err) failed(a, "a text", b->err);
}
static str *taken(awk *a, ash_buf *b) { /* what is in it, which is empty then */
    const size_t n = b->n;
    sound(a, b);
    b->n = 0;
    return text_of(a, b->p, n);
}
static int is_same(const str *s, const str *t) { return s->n == t->n && !memcmp(s->s, t->s, s->n); }
static void unref(awk *a, str *s) {
    if (!--s->refs) give(a, s);
}
static void drop(awk *a, val *v);
static void empty(awk *a, arr *r) {
    size_t i;
    spend(a, r->cap);
    for (i = 0; i < r->cap; i++) {
        elem *e;
        while ((e = r->slot[i]) != NULL) {
            r->slot[i] = e->next;
            unref(a, e->key);
            drop(a, &e->v);
            give(a, e);
        }
    }
    r->n = 0;
}
static void drop(awk *a, val *v) {
    const int t = v->t;
    v->t = 0;
    if (t & T_STR) {
        unref(a, v->u.s);
    } else if (t == T_ARR && !--v->u.a->refs) {
        empty(a, v->u.a);
        give(a, v->u.a->slot);
        give(a, v->u.a);
    }
}
static void put(awk *a, val *to, val *v) { /* v moves there */
    val old = *to;
    *to = *v, v->t = 0;
    drop(a, &old);
}
static void copy(val *to, const val *v) { /* to a place that is empty */
    *to = *v;
    if (v->t & T_STR) v->u.s->refs++;
}
static void set_num(awk *a, val *v, double d) {
    drop(a, v);
    v->d = d, v->t = T_NUM;
}
static void set_str(awk *a, val *v, str *s, int maybe) { /* takes s */
    drop(a, v);
    v->u.s = s, v->t = T_STR | maybe;
}

static const char *scan(const char *s, double *v) { /* the number at the front: where it ends; another text: there is none */
    const char *q;
    *v = 0;
    while (IS_SPACE(*s)) s++;
    q = s + (*s == '-' || *s == '+');
    if (!IS_DIGIT(q[*q == '.'])) return "";
    if (*q == '0' && (q[1] | 32) == 'x') return q + 1;
    *v = ash_i_strtod(s, &q);
    return q;
}
static void settle(val *v) { /* text of the input: is it a number? */
    const char *s;
    if (!(v->t & T_MAYBE)) return;
    v->t = T_STR;
    s = scan(v->u.s->s, &v->d);
    while (IS_SPACE(*s)) s++;
    if (s == v->u.s->s + v->u.s->n) v->t = T_STR | T_NUM;
}
static double num(const val *v) {
    double d = 0;
    if (v->t & T_NUM) return v->d;
    if (v->t & T_STR) scan(v->u.s->s, &d);
    return d;
}
static int truth(val *v) {
    settle(v);
    return v->t & T_NUM ? v->d != 0 : v->t & T_STR && v->u.s->n;
}

/* ------------------------------------------------------------------ printf, and numbers as text */

static void format(awk *a, ash_buf *b, const str *f, val *v, int n);
static int special(ash_buf *b, double d) { /* 1: it was no number to calculate with */
    if (finite(d)) return 0;
    ash_i_puts(b, d != d ? minus(d) ? "-nan" : "+nan" : d < 0 ? "-inf" : "+inf");
    return 1;
}
static void put_text(awk *a, ash_buf *b, const val *v, int how) { /* how: V_CONVFMT, V_OFMT */
    val one = *v;
    if (one.t & T_STR) ash_i_put(b, one.u.s->s, one.u.s->n), spend(a, one.u.s->n);
    if (one.t & T_STR || !(one.t & T_NUM) || special(b, one.d)) return;
    if (one.d == whole_part(one.d)) {
        if (size_of(one.d) < 0x1p63) ash_i_puti(b, (int64_t)one.d);
        else ash_i_put_real(b, "%.0f", one.d);
        return;
    }
    a->conv = 1;
    format(a, b, a->g[how].u.s, &one, 1);
    a->conv = 0;
}
static str *own(awk *a, val *v) { /* it becomes text, for as long as v is there */
    if (!(v->t & T_STR)) {
        put_text(a, &a->num, v, V_CONVFMT);
        v->u.s = taken(a, &a->num), v->t |= T_STR;
    }
    spend(a, v->u.s->n);
    return v->u.s;
}
static int low_byte(double d) { return size_of(d) < 0x1p62 ? (int)((int64_t)d & 255) : 0; }
static void format(awk *a, ash_buf *b, const str *f, val *v, int n) {
    enum { K_D = 2, K_O = 4, K_F = 8, K_G = 10 };
    ASH_TABLE(char) KINDS[] = "csdiouxXfFgGeEaA";
    const char *s = f->s, *const e = s + f->n;
    ash_buf *const t = &a->spec;
    val *const end = v + n;
    while (s < e) {
        const char *const at = s++, *p;
        int64_t w[2] = {0, -1}; /* the width, the precision */
        int i, k, how = 0;
        double d;
        if (*at != '%') {
            ash_i_putc(b, *at);
            continue;
        }
        for (; (k = ash_i_printf_flag(*s)) != 0; s++) how |= k;
        for (i = 0; i < 2; i++) {
            d = 0;
            if (i && *s++ != '.') {
                s--;
                break;
            }
            if (*s == '*' && v < end) s++, d = num(v++);
            else for (; IS_DIGIT(*s); s++) d = d * 10 + (*s - '0');
            if (!i && d < 0) d = -d, how |= P_LEFT;
            if (d > MAX_WIDTH) bad(a, "printf: a width of more than 1000000");
            w[i] = d > -1 ? (int64_t)d : -1;
        }
        s += strspn(s, "hlLqjzt");
        if (*s == '%') {
            ash_i_putc(b, *s++);
            continue;
        }
        if (!*s || !(p = strchr(KINDS, *s))) { /* no conversion */
            ash_i_put(b, at, (size_t)(s - at));
            continue;
        }
        s++, k = (int)(p - KINDS);
        if (v == end) bad_text(a, "not enough arguments for the format", f->s, f->n);
        d = num(v);
        if (a->conv && k < K_D) k = K_G;
        if (k < K_D) settle(v), own(a, v);
        t->n = 0;
        if (!k && (v->t & T_NUM || !v->u.s->n)) {
            if (d >= 0 && d < ASH_BAD_CHAR) ash_i_put_char(t, (uint32_t)d);
            else ash_i_putc(t, low_byte(d));
        } else if (k < K_D) {
            const char *q = p = v->u.s->s, *const z = q + v->u.s->n;
            if (!k) w[1] = 1;
            while (w[1]-- && q < z) (void)ash_i_char(&q, z);
            ash_i_put(t, p, (size_t)(q - p));
        }
        v++;
        if (k >= K_O && k < K_F && !(d < 0x1p64 && d > -0x1p63)) k = K_G;
        if (k >= K_D && k < K_O && size_of(d) >= 0x1p63) k = K_F, w[1] = 0;
        if (k < K_D || special(t, d)) {
            ash_i_padded(b, ash_i_str(t), t->n, w[0] + (int64_t)(t->n - ash_i_utf8_len(ash_i_str(t), t->n)), how & P_LEFT, 0);
        } else if (k < K_F) {
            const uint64_t u = d >= 0x1p63 ? (uint64_t)d : (uint64_t)(int64_t)d;
            const int down = d <= -1 && k < K_O;
            ash_i_whole(b, t, KINDS[k], down ? 0 - u : u, down, w[1] < 0 ? how : how & ~P_ZERO, w[0], w[1]);
        } else {
            ash_i_percent(t, KINDS[k], how, w[0], w[1]);
            sound(a, t);
            ash_i_put_real(b, t->p, d);
        }
        sound(a, t), sound(a, b);
    }
}

/* ------------------------------------------------------------------ patterns, variables, arrays */

static void escaped(awk *a, const char *s, const char *e, int what);
static ash_re *compile(awk *a, const char *s, size_t n) {
    const size_t at = a->b.n; /* what else is there stays */
    const char *err;
    ash_re *re;
    escaped(a, s, s + n, 2);
    sound(a, &a->b);
    re = ash_i_re_new(ash_i_str(&a->b) + at, a->b.n - at, RE_ERE | RE_LENIENT | RE_ESC, &err);
    a->b.n = at;
    spend(a, n);
    if (!re) bad_text(a, err, s, n);
    return re;
}
static uint32_t hash_of(str *s) { return s->hash ? s->hash : (s->hash = (uint32_t)ash_i_hash(s->s, s->n) | 1u << 31); }
static ash_re *pattern(awk *a, val *v) {
    str *s;
    dyn *d;
    if (v->t == T_RE) return a->re[v->u.i];
    s = own(a, v), d = &a->dy[hash_of(s) % CACHED];
    if (!d->key || !is_same(d->key, s)) {
        if (d->key) unref(a, d->key), d->key = NULL;
        ash_i_re_free(d->re);
        d->re = NULL, d->re = compile(a, s->s, s->n);
        d->key = s, s->refs++;
    }
    return d->re;
}
static int hit(awk *a, val *v, const char *s, size_t n, size_t from, ptrdiff_t *cap) { /* v: the pattern */
    ash_re *const re = pattern(a, v);
    const int r = ash_i_re_exec(re, s, n, from, cap);
    ash_i_xtick(a->c, ash_i_re_cost(re));
    if (r < 0) ash_i_xoom(a->c);
    return r;
}
static void split_record(awk *a);
static val *field(awk *a, double d);
static void set_nf(awk *a, double d);
static void grow(awk *a, arr *r, size_t cap) {
    elem **const slot = (elem **)grab(a, cap * sizeof *slot), *e;
    size_t i;
    for (i = 0; i < r->cap; i++) {
        while ((e = r->slot[i]) != NULL) {
            elem **const at = &slot[e->key->hash & (cap - 1)];
            r->slot[i] = e->next, e->next = *at, *at = e;
        }
    }
    if (r->slot) give(a, r->slot);
    r->slot = slot, r->cap = cap;
}
static val *meant(awk *a, val *v) { /* the variable that v is, or that it stands for; v is the array when that became one */
    val *w = v;
    while (w->t == T_REF) w = w->u.i < 0 ? a->st + ~w->u.i : a->g + w->u.i;
    if (v != w && w->t == T_ARR) w->u.a->refs++, *v = *w;
    return w;
}
static arr *array(awk *a, val *v) { /* the array a variable is; it becomes one when it was not used yet */
    val *const w = meant(a, v);
    if (!w->t) {
        w->u.a = (arr *)grab(a, sizeof *w->u.a), w->t = T_ARR;
        w->u.a->refs = 1;
        grow(a, w->u.a, 8);
    }
    if (w->t != T_ARR) bad(a, "a variable with a value is used as an array");
    return meant(a, v), w->u.a;
}
static elem **find(awk *a, const arr *r, val *key) { /* where it is, or would be */
    str *const k = own(a, key);
    elem **at = &r->slot[hash_of(k) & (r->cap - 1)];
    while (*at && ((*at)->key->hash != k->hash || !is_same((*at)->key, k))) at = &(*at)->next;
    return at;
}
static val *element(awk *a, arr *r, val *key) { /* it is made if it is not there */
    elem **at = find(a, r, key), *e;
    if (*at) return &(*at)->v;
    if (r->n >= r->cap) grow(a, r, 2 * r->cap), at = find(a, r, key);
    e = *at = (elem *)grab(a, sizeof *e);
    e->key = key->u.s, e->key->refs++;
    r->n++;
    return &e->v;
}
static void set_element(awk *a, val *to, str *key, double i, const char *s, size_t n) { /* of an array; without key: i */
    val k = {0};
    set_num(a, &k, i);
    if (key) set_str(a, &k, key, 0);
    set_str(a, element(a, array(a, to), &k), text_of(a, s, n), T_MAYBE);
    drop(a, &k);
}

/* ------------------------------------------------------------------ records, fields */

/* s in pieces, for the array to, or else for the fields; fs: a text as FS is, or a pattern. How many */
static size_t cut(awk *a, const str *t, val *fs, val *to) {
    const char *s = t->s, *const e = s + t->n, *q;
    const str *const f = fs->t == T_RE ? NULL : own(a, fs);
    const int one = !f || f->n > 1 ? -1 : (uint8_t)f->s[0], lines = !to && !a->g[V_RS].u.s->n; /* then a newline is between two as well */
    size_t n = 0;
    ptrdiff_t cap[2 * RE_GROUPS];
    for (; t->n; s = q) {
        const char *p;
        if (one == ' ')
            while (s < e && SPACE_HERE(*s)) s++;
        if (s == e && (one == ' ' || !one)) break;
        p = s;
        if (one < 0) {
            size_t from = (size_t)(s - t->s);
            p = e, q = e + 1;
            for (; from < t->n && hit(a, fs, t->s, t->n, from, cap) && (size_t)cap[0] < t->n; from = (size_t)cap[1] + 1) {
                if (cap[1] == cap[0]) continue;
                p = t->s + cap[0], q = t->s + cap[1];
                break;
            }
        } else if (!one) { /* every character */
            ash_i_char(&p, e);
            q = p;
        } else {
            while (p < e && (one == ' ' ? !SPACE_HERE(*p) : *p != (char)one && !(lines && *p == '\n'))) p++;
            q = p + (one != ' ');
        }
        n++;
        if (to) {
            set_element(a, to, NULL, (double)n, s, (size_t)(p - s));
        } else {
            a->f = (val *)more(a, a->f, &a->fcap, n + 1, sizeof *a->f);
            set_str(a, &a->f[n], text_of(a, s, (size_t)(p - s)), T_MAYBE);
        }
        if (q > e) break;
    }
    return n;
}
static void set_record(awk *a, val *v) { /* v moves there */
    own(a, v);
    while (a->nf) drop(a, &a->f[a->nf--]);
    a->split = a->stale = 0;
    put(a, a->f, v);
}
static void extend(awk *a, double d) { /* so many fields, new ones without a value */
    split_record(a);
    if (!(d < 0x1p31)) bad(a, "too many fields");
    a->f = (val *)more(a, a->f, &a->fcap, (size_t)d + 1, sizeof *a->f);
    while (a->nf < (size_t)d) copy(&a->f[++a->nf], &a->none);
    set_num(a, &a->g[V_NF], (double)a->nf);
    a->stale = 1;
}
static void split_record(awk *a) {
    if (a->split) return;
    a->split = 1;
    a->nf = cut(a, a->f->u.s, &a->g[V_FS], NULL);
    set_num(a, &a->g[V_NF], (double)a->nf);
}
static void set_nf(awk *a, double d) { /* the variable is set already */
    split_record(a);
    if (!(d >= 0)) bad(a, "NF is set to a negative number");
    while ((double)a->nf > d) drop(a, &a->f[a->nf--]);
    extend(a, d);
}
static val *field(awk *a, double d) { /* to look at */
    size_t i;
    if (!(d > -1)) bad(a, "a field with a negative number");
    if (d >= 1) {
        split_record(a);
        return d < (double)a->nf + 1 ? &a->f[(size_t)d] : &a->none;
    }
    if (a->stale) { /* the record out of its fields */
        a->stale = 0;
        for (i = 1; i <= a->nf; i++) {
            if (i > 1) put_text(a, &a->b, &a->g[V_OFS], 0);
            put_text(a, &a->b, &a->f[i], V_CONVFMT);
        }
        set_str(a, a->f, taken(a, &a->b), 0);
    }
    return a->f;
}
static void set_global(awk *a, int i, val *v) { /* v moves there; some of them mean something */
    if (i == V_FS || i == V_RS) split_record(a); /* this one is still split as it was read */
    if (i == V_OFS) field(a, 0);                 /* and put together as it was changed */
    if (i >= V_FS && i <= V_OFMT) own(a, v), settle(v), v->t &= ~T_MAYBE;
    put(a, &a->g[i], v);
    if (i == V_NF) set_nf(a, num(&a->g[i]));
}
static val *at_name(awk *a, const ins *i) { return (i->k & 1 ? a->fp : a->g) + i->a; }
static arr *the_array(awk *a, const ins *i) { return array(a, at_name(a, i)); }
static val *simple_name(awk *a, const ins *i) {
    val *const w = at_name(a, i);
    if (meant(a, w)->t == T_ARR) bad(a, "an array is used as a variable");
    return w;
}
static const val *look(awk *a, const ins *i, val *key) {
    static const val NIL = {0, {NULL}, 0};
    const val *v;
    if (i->k == K_FIELD) return field(a, num(key));
    if (i->k >= K_ELEM) return element(a, the_array(a, i), key);
    if (!i->k && i->a == V_NF) split_record(a);
    v = simple_name(a, i);
    return v->t == T_REF ? &NIL : v;
}
static void store(awk *a, const ins *i, val *key, val *v) { /* v moves there */
    if (i->k == K_FIELD) {
        const double d = num(key);
        if (field(a, d) == a->f) {
            set_record(a, v);
            return;
        }
        extend(a, MAX(whole_part(d), (double)a->nf));
        put(a, &a->f[(size_t)d], v);
    } else if (i->k >= K_ELEM) {
        put(a, element(a, the_array(a, i), key), v);
    } else {
        val *const w = simple_name(a, i);
        if (!i->k && i->a < V_LAST) set_global(a, i->a, v);
        else put(a, w, v);
    }
}

/* ------------------------------------------------------------------ files, commands */

static void out_now(awk *a) {
    if (ash_i_flush(a->c)) ash_i_quit(a->c, a->c->st);
}
static void check_stop(awk *a, const ash_shell *s) { /* s: where something ran */
    if (s->stop) a->c->sh->stop = s->stop;
    if (a->c->sh->stop || ash_i_stopped(a->c->sh)) ash_i_quit(a->c, 1);
}
static int write_out(awk *a, stream *s) {
    const size_t n = s->out.n;
    s->out.n = 0;
    return s->out.err ? s->out.err : n ? ash_i_write(a->c->sh, s->f, s->out.p, n) : 0;
}
static void flush(awk *a, stream *s) { /* without a file: standard output */
    const int e = s->f ? write_out(a, s) : 0;
    if (!s->f && s->kind == IO_FILE) out_now(a);
    check_stop(a, a->c->sh);
    if (e) failed(a, s->name->s, e);
}
static void flush_all(awk *a) {
    stream *s;
    out_now(a);
    for (s = a->io; s; s = s->next) flush(a, s);
}
static int shut(awk *a, stream *s) { /* the status of its command */
    ash_shell *const sh = a->c->sh;
    stream **at = &a->io;
    int st = 0;
    while (*at != s) at = &(*at)->next;
    *at = s->next;
    if (s->f && write_out(a, s)) st = -1;
    ash_i_bfree(&s->out);
    ash_i_file_unref(s->f);
    if (s->in.f != sh->fd[0]) s->in.at = s->in.n; /* nobody else reads from it */
    ash_i_in_close(&s->in);
    if (s->job) {
        st = ash_i_wait_job(sh, s->job);
        ash_i_job_unref(s->job);
    }
    unref(a, s->name);
    give(a, s);
    return st;
}
static int close_(awk *a, const str *n) { /* NULL: all of them, one after the other: what they write does not mix */
    stream *s = a->io, *next;
    int st = -1;
    for (; s; s = next) {
        next = s->next;
        if (n && !is_same(s->name, n)) continue;
        flush(a, s);
        st = shut(a, s);
        check_stop(a, a->c->sh);
    }
    return st;
}
static ash_shell *shell(awk *a, const char *what) { /* where commands start from: as sh -c has it */
    ash_shell *const sh = a->c->sh;
    if (sh->fam->flags & (ASH_RESTRICTED | ASH_SANDBOX)) failed(a, what, E_RESTRICTED);
    flush_all(a);
    if (!a->base_sh) {
        if (!(a->base_sh = ash_i_fork(sh))) ash_i_xoom(a->c);
        ash_i_clean(a->base_sh);
        a->base_sh->by = NULL, a->base_sh->what = "-c", a->base_sh->line = 1;
    }
    check_stop(a, a->base_sh);
    return a->base_sh;
}
static int system_(awk *a, const str *cmd) {
    ash_shell *const s = ash_i_fork(shell(a, cmd->s));
    int st;
    if (!s) ash_i_xoom(a->c);
    ash_i_run_text(s, cmd->s, cmd->n, 1);
    st = ash_i_finish(s, 0);
    if (s->stop) a->base_sh->stop = s->stop;
    ash_i_unfork(s);
    check_stop(a, a->base_sh);
    return st;
}
static stream *stream_of(awk *a, val *name, int kind) { /* ->f is NULL for standard output, ->in.f when it cannot be opened */
    ash_shell *const sh = a->c->sh;
    const int as = kind == IO_APPEND ? IO_FILE : kind;
    str *const n = own(a, name);
    stream **at, *s;
    int e = 0;
    for (at = &a->io; (s = *at) != NULL; at = &s->next) {
        if (s->kind != as || !is_same(s->name, n)) continue;
        *at = s->next, s->next = a->io, a->io = s; /* the last one used is the first */
        return s;
    }
    s = (stream *)grab(a, sizeof *s);
    s->name = n, n->refs++, s->kind = as, s->next = a->io, a->io = s;
    if (as <= IO_READ && as != IO_PIPE) {
        const ash_mark m = ash_i_mark(&sh->mem);
        if (!n->n) e = E_NOENT;
        else if (as == IO_READ) e = ash_i_in_open(a->c, &s->in, n->s);
        else if (strcmp(n->s, "-")) e = ash_i_open(sh, n->s, HOW_WRITE | HOW_CREATE | (kind == IO_APPEND ? HOW_APPEND : HOW_TRUNC), 0666, &s->f);
        if (as == IO_READ && e != E_NOMEM) e = 0; /* it is said by getline */
        if (s->f == sh->fd[1]) ash_i_file_unref(s->f), s->f = NULL;
        ash_i_release(&sh->mem, m);
    } else {
        ash_shell *const b = shell(a, n->s);
        const int fd = as != IO_PIPE;
        ash_file *f[2], *const keep = b->fd[fd];
        char *v[3];
        if (!(e = ash_i_ospipe(sh, &f[0], &f[1]))) {
            v[0] = (char *)(uintptr_t) "eval", v[1] = (char *)(uintptr_t) "--", v[2] = n->s;
            b->fd[fd] = f[fd];
            s->job = ash_i_background(b, NULL, 3, v);
            b->fd[fd] = keep;
            ash_i_file_unref(f[fd]);
            if (fd) s->in.f = f[0], s->in.c = a->c;
            else s->f = f[1];
            if (!s->job) {
                check_stop(a, b);
                ash_i_quit(a->c, 2);
            }
        }
    }
    if (e) failed(a, n->s, e);
    return s;
}

static int record(awk *a, ash_in *in, val *to) { /* 1; 0 at the end, -1: in->err */
    const str *const rs = a->g[V_RS].u.s;
    char *s;
    size_t n;
    if (rs->n == 1) {
        in->delim = (uint8_t)rs->s[0];
        if (!ash_i_line(in, &s, &n)) return in->err ? -1 : 0;
    } else {
        val sep = a->g[V_RS];
        if (!in->buf && !ash_i_fill(in)) return in->err ? -1 : 0;
        if (!rs->n) { /* paragraphs */
            sep.u.s = a->gap;
            for (; in->at < in->n || ash_i_fill(in); in->at++)
                if (in->buf[in->at] != '\n') break;
        }
        for (;;) {
            const size_t len = in->n - in->at;
            ptrdiff_t cap[2 * RE_GROUPS] = {0};
            int r = 0;
            size_t from = 0;
            s = in->buf + in->at, n = len;
            for (; from < len && (r = hit(a, &sep, s, len, from, cap)) != 0 && cap[1] == cap[0]; from = (size_t)cap[0] + 1) r = 0;
            if (in->err) return -1;
            if (r && ((size_t)cap[1] < len || in->eof)) {
                n = (size_t)cap[0], in->at += (size_t)cap[1];
                break;
            }
            if (in->eof) {
                in->at = in->n;
                if (!len) return 0;
                n -= !rs->n && s[len - 1] == '\n';
                break;
            }
            while (ash_i_fill(in) && in->n - in->at < 2 * len && ash_i_ready(in->f)) { /* as much again, unless somebody types it */
            }
        }
    }
    set_str(a, to, text_of(a, s, n), T_MAYBE);
    return 1;
}

/* what is between quotes, to a->b. what: 1 an argument; 2 a pattern, as the engine wants it: \t \015 \x0d are characters
 * there, a \ goes on only in front of what would mean something else */
static void escaped(awk *a, const char *s, const char *e, int what) {
    ASH_TABLE(char) OPERATORS[] = "<>`'wWsSB\\^$.[]|()*+?{}-:="; /* behind the first nine: what is one without a \\ */
    ash_buf *const b = &a->b;
    int plain = 1;
    while (s < e) {
        const char *const at = s++;
        if (*at != '\\' || (s == e && what < 2)) {
            ash_i_putc(b, *at);
        } else if (!what && *s == '\n') {
            s++;
        } else {
            const uint32_t ch = s < e ? ash_i_escape(&s, e, &plain) : '\\'; /* the last of all is one itself */
            const int known = ch - 1 < 127 && strchr(what < 2 ? "\"\\/" : OPERATORS + (plain ? 0 : 9), (int)ch) != NULL;
            if (what < 2 ? plain && !known : known) ash_i_putc(b, '\\');
            ash_i_put_char(b, ch);
        }
    }
}
static int named(awk *a, const char *const *v, int n, const char *s, size_t len) { /* which of them; n: none */
    int i;
    for (i = 0; i < n && (strncmp(v[i], s, len) || v[i][len]); i++) {}
    spend(a, 16 * (size_t)i);
    return i;
}
static int global(awk *a, const char *s, size_t n) { /* its number; as many as there are: none */
    const int i = ash_i_index(VARS, s, n);
    return i < 0 ? V_LAST + named(a, a->names, a->nnames, s, n) : i;
}
static int assignment(awk *a, const char *s) { /* name=value; 0: it is not one */
    const char *const eq = strchr(s, '=');
    ins to = {0, K_GLOBAL, 0, 0, 0};
    val v = {0};
    int i;
    if (!eq || !ash_i_isname(s, (size_t)(eq - s))) return 0;
    i = global(a, s, (size_t)(eq - s));
    if (i == V_LAST + a->nnames) return 1; /* nobody asks for it */
    escaped(a, eq + 1, strchr(eq, 0), 1);
    set_str(a, &v, taken(a, &a->b), T_MAYBE);
    to.a = i;
    store(a, &to, NULL, &v);
    return 1;
}
static int next_file(awk *a) { /* 0: that was all */
    ash_call *const c = a->c;
    const char *path = "";
    int e;
    while (!*path && a->argi < num(&a->g[V_ARGC])) {
        val key = {0};
        elem *v;
        set_num(a, &key, a->argi++);
        v = *find(a, array(a, &a->g[V_ARGV]), &key);
        drop(a, &key);
        if (v && !assignment(a, own(a, &v->v)->s)) path = v->v.u.s->s;
    }
    if (!*path && a->used) return 0;
    a->used = a->opened = 1;
    set_str(a, &a->g[V_FILENAME], text_of(a, path, strlen(path)), T_MAYBE);
    set_num(a, &a->g[V_FNR], 0);
    if (!*path) path = "-";
    if ((e = ash_i_in_open(c, &c->in, path)) != 0) failed(a, path, e);
    return 1;
}
static void done_with_file(awk *a) {
    if (a->opened) ash_i_in_close(&a->c->in);
    a->opened = 0;
}
static int next_record(awk *a, val *to) {
    while (a->opened || next_file(a)) {
        const int r = record(a, &a->c->in, to);
        if (r > 0) {
            set_num(a, &a->g[V_NR], num(&a->g[V_NR]) + 1);
            set_num(a, &a->g[V_FNR], num(&a->g[V_FNR]) + 1);
            return 1;
        }
        check_stop(a, a->c->sh);
        if (r < 0) failed(a, own(a, &a->g[V_FILENAME])->s, a->c->in.err);
        done_with_file(a);
    }
    return 0;
}

/* ------------------------------------------------------------------ the program */

/* What a token is: a character that is no letter, or one of these. */
enum { TK_END = 'A', TK_NUM, TK_STR, TK_NAME, TK_CALL, TK_FN, TK_SET, TK_INC, TK_DEC, TK_AND, TK_OR, TK_LE, TK_GE, TK_EQ, TK_NE, TK_NOMATCH, TK_APPEND };
#define VALUES "BCDEFHI$!(" /* what can be joined to what was there */
#define ENDS "\n;}A"
#define PRINT_ENDS ENDS ">|Q"
enum { W_BEGIN = 'a', W_END, W_FUNCTION, W_IF, W_ELSE, W_WHILE, W_FOR, W_DO, W_BREAK, W_CONTINUE, W_NEXT, W_NEXTFILE, W_EXIT, W_RETURN, W_DELETE, W_IN, W_GETLINE, W_PRINT, W_PRINTF, W_FIRST_FN };
enum {
    F_LENGTH, F_SUBSTR, F_INDEX, F_SPLIT, F_SUB, F_GSUB, F_MATCH, F_TOLOWER, F_TOUPPER, F_SPRINTF, F_INT, F_SQRT, F_EXP, F_LOG, F_SIN, F_COS, F_ATAN2, F_RAND, F_SRAND, F_CLOSE, F_FFLUSH,
    F_SYSTEM
};
ASH_TABLE(char) WORDS[] =
    "BEGIN\0END\0function\0if\0else\0while\0for\0do\0break\0continue\0next\0nextfile\0exit\0return\0delete\0in\0getline\0print\0printf\0"
    "length\0substr\0index\0split\0sub\0gsub\0match\0tolower\0toupper\0sprintf\0int\0sqrt\0exp\0log\0sin\0cos\0atan2\0rand\0srand\0close\0fflush\0system\0";
ASH_TABLE(char) ARGS[] = "\1\x23\x22\x23\x23\x23\x22\x11\x11\x1f\x11\x11\x11\x11\x11\x11\x22\0\1\x11\1\x11"; /* how many: at least, at most */
/* levels: 0 ?:  1 ||  2 &&  3 in  4 ~  5 <  6 concatenation, | getline  7 + -  8 * / %  9 ^ */
ASH_TABLE(uint8_t) BIN[][5] = { /* the token, its level, that of what follows; the instruction */
    {'^', 9, 9, I_ARITH, '^'},  {'*', 8, 9, I_ARITH, '*'},  {'/', 8, 9, I_ARITH, '/'},  {'%', 8, 9, I_ARITH, '%'},  {'+', 7, 8, I_ARITH, '+'}, {'-', 7, 8, I_ARITH, '-'},
    {'<', 5, 6, I_CMP, 1},      {TK_LE, 5, 6, I_CMP, 3},    {TK_EQ, 5, 6, I_CMP, 2},    {TK_GE, 5, 6, I_CMP, 6},    {'>', 5, 6, I_CMP, 4},     {TK_NE, 5, 6, I_CMP, 5},
    {'~', 4, 5, I_MATCH, 1},    {TK_NOMATCH, 4, 5, I_MATCH, 0}, {TK_AND, 2, 3, I_IF, 2}, {TK_OR, 1, 2, I_IF, 3},    {0, 0, 0, 0, 0}};

static ASH_NORETURN void syntax(awk *a) {
    if (a->tok == TK_END) bad(a, "syntax error at the end of the program");
    if (a->tok == '\n') bad(a, "syntax error at the end of the line");
    bad_text(a, "syntax error at", a->t, a->tn);
}
static int is(const awk *a, const char *set) { return strchr(set, a->tok) != NULL; }
static void next(awk *a) {
    ASH_TABLE(char) OPS[] = "**=\0^=\0+=\0-=\0*=\0/=\0%=\0==\0!=\0<=\0>=\0++\0--\0&&\0||\0!~\0>>\0**\0", TOKS[] = "GGGGGGGNOLMHIJKPQ^";
    const char *s = a->s, *q = OPS;
    double d;
    int i = 0;
    for (;; s++) {
        if (*s == '#') s += strcspn(s, "\n");
        if (*s == '\\' && s[1 + (s[1] == '\r')] == '\n') s += 1 + (s[1] == '\r'), a->line++;
        else if (*s == '\n' || !IS_SPACE(*s)) break;
    }
    a->t = s++, a->tok = (uint8_t)*a->t, a->op = 0;
    if (a->tok == '\n') a->line++;
    if (IS_DIGIT(a->tok) || (a->tok == '.' && IS_DIGIT(*s))) {
        a->tok = TK_NUM, s = scan(a->t, &d);
    } else if (IS_NAME1(a->tok)) {
        while (IS_NAME(*s)) s++;
        i = ash_i_index(WORDS, a->t, (size_t)(s - a->t));
        a->tok = i < 0 ? *s == '(' ? TK_CALL : TK_NAME : i + W_BEGIN;
        if (a->tok >= W_FIRST_FN) a->op = a->tok - W_FIRST_FN, a->tok = TK_FN;
    } else if (a->tok == '"') {
        for (; *s != '"'; s++) {
            if (!*s || *s == '\n') bad(a, "a string without its end");
            if (*s == '\\' && s[1]) a->line += *++s == '\n';
        }
        a->tok = TK_STR, s++;
    } else if (s > a->e) {
        a->tok = TK_END, s--;
    } else {
        for (; *q && strncmp(a->t, q, strlen(q)); q += strlen(q) + 1) i++;
        if (!a->tok || !strchr("{}()[];,+-*/%^!<>|?:~$=&\n", a->tok)) a->tn = 1, syntax(a);
        if (*q) s = a->t + strlen(q), a->tok = TOKS[i], a->op = i ? *q : '^';
        if (a->tok == '=') a->tok = TK_SET;
    }
    a->tn = (size_t)(s - a->t), a->s = s;
}
static void newlines(awk *a) {
    while (a->tok == '\n') next(a);
}
static void skip(awk *a) { /* and the lines may go on behind it */
    next(a);
    newlines(a);
}
static void want(awk *a, int tok) {
    if (a->tok != tok) syntax(a);
    next(a);
}
static int on_stack(int k) { return k >= K_ELEM && k <= K_FIELD; } /* a value says where it is */
static int emit(awk *a, int op, int k, int n, int to) {
    ins i;
    i.op = (uint8_t)op, i.k = (uint8_t)k, i.n = (uint16_t)n, i.a = to, i.line = a->line;
    if (n > 0xffff) syntax(a);
    ash_i_xgrow(a->c, &a->code, (size_t)a->n, sizeof i);
    spend(a, 64);
    a->code[a->n] = i;
    a->place = -1;
    return a->n++;
}
static int add_op(awk *a, int op) { return emit(a, op, 0, 0, 0); }
static void to_here(awk *a, int jump) { a->code[jump].a = a->n - jump; }
static void back_to(awk *a, int op, int top) { emit(a, op, 0, 1, top - a->n); }
static val *constant(awk *a) { /* a new one, to be filled in */
    ash_i_xgrow(a->c, &a->k, (size_t)a->nk, sizeof *a->k);
    emit(a, I_CONST, 0, 0, a->nk);
    a->k[a->nk].t = 0;
    return &a->k[a->nk++];
}
static void number(awk *a, double d) { set_num(a, constant(a), d); }
static void nest(awk *a) {
    if (++a->nest > MAX_NEST) bad(a, "the program is nested too deeply");
}
static int add_name(awk *a, const char ***v, int n) {
    ash_i_xgrow(a->c, v, (size_t)n, sizeof **v);
    (*v)[n] = ash_i_xdup(a->c, a->t, a->tn);
    return n + 1;
}

static void expr(awk *a, int level);
static int variable(awk *a, int *i) { /* the name that is there: K_GLOBAL or K_LOCAL, and its number */
    if (a->tok != TK_NAME) syntax(a);
    *i = named(a, a->params, a->nparams, a->t, a->tn);
    if (*i < a->nparams) return next(a), K_LOCAL;
    *i = global(a, a->t, a->tn);
    if (*i == V_LAST + a->nnames) a->nnames = add_name(a, &a->names, a->nnames);
    next(a);
    return K_GLOBAL;
}
static int list(awk *a, int gt) { /* values with commas; gt: > and | are where print writes to */
    const int up = a->no_gt;
    int n = 1;
    a->no_gt = gt;
    for (expr(a, 0); a->tok == ','; n++) skip(a), expr(a, 0);
    a->no_gt = up;
    return n;
}
static void subscript(awk *a) { /* the token is [ */
    int n;
    next(a);
    n = list(a, 0);
    if (n > 1) emit(a, I_CAT, 0, n, 1);
    want(a, ']');
}
static void regex(awk *a) { /* the token is a / (or /=) where a value should be */
    const char *const s = a->t + 1, *const e = s + strcspn(s, "\n"), *q = s, *t;
    for (; q < e && *q != '/'; q++) {
        t = q + 1;
        if (*q == '[') spend(a, (size_t)(e - q));
        if (*q == '[' && ash_i_bracket(&t, e, 'a', M_ESC) >= 0) q = t - 1;
        else if (*q == '\\') q++;
    }
    if (q >= e) bad(a, "a pattern without its end");
    ash_i_xgrow(a->c, &a->re, (size_t)a->nre, sizeof *a->re);
    a->re[a->nre] = compile(a, s, (size_t)(q - s));
    emit(a, I_RE, 0, 0, a->nre++);
    a->s = q + 1;
    next(a);
    emit(a, I_MATCH, 0, 3, 0);
}
static void pattern_arg(awk *a, int level) { /* a value that is used as a pattern */
    const int start = a->n;
    expr(a, level);
    if (a->n == start + 2 && a->code[start].op == I_RE) a->n--;
}
static ins place(awk *a) { /* the instruction that reads a place, to do something else with it */
    if (a->place < 0 || a->place != a->n - 1) syntax(a);
    return a->code[--a->n];
}
static void getline_(awk *a, int from) {
    ins g = {0, K_NONE, 0, 0, 0};
    next(a);
    if (is(a, "$D")) expr(a, 10), g = place(a);
    if (!from && a->tok == '<') {
        next(a);
        expr(a, 9);
        from = IO_READ;
    }
    emit(a, I_GETLINE, g.k, from, g.a);
}
static int func_no(awk *a) { /* the function whose name is there */
    const int i = named(a, a->fnames, a->nfn, a->t, a->tn);
    if (i < a->nfn) return i;
    ash_i_xgrow(a->c, &a->fn, (size_t)i, sizeof *a->fn);
    a->fn[i].start = 0;
    a->nfn = add_name(a, &a->fnames, i);
    return i;
}
static int args(awk *a, int f, ins *to) { /* what is between ( and ), for a function: F_, or -1; to: where the array of split is */
    const int gt = a->no_gt;
    int n = 0;
    a->no_gt = 0;
    skip(a);
    while (a->tok != ')') {
        const int start = a->n;
        if (n++) want(a, ','), newlines(a);
        if (f == F_SPLIT && n == 2) to->k = (uint8_t)variable(a, &to->a);
        else if (n == (f == F_SPLIT ? 3 : f == F_MATCH ? 2 : f == F_SUB || f == F_GSUB)) pattern_arg(a, 0);
        else expr(a, 0);
        if (f <= F_LENGTH && a->place == start && a->code[start].k <= K_LOCAL) a->code[start].op = I_ARG; /* it may be an array */
        newlines(a);
    }
    if (n == 3 && (f == F_SUB || f == F_GSUB)) *to = place(a);
    a->no_gt = gt;
    next(a);
    return n;
}
static void builtin(awk *a) {
    const int f = a->op;
    int n = 0;
    ins g = {0, K_FIELD, 0, 0, 0};
    next(a);
    if (a->tok == '(') n = args(a, f, &g);
    else if (f) syntax(a); /* only length has none */
    if (n < ARGS[f] >> 4 || (n > (ARGS[f] & 15) && f != F_SPRINTF)) syntax(a);
    if (f == F_SPLIT) {
        emit(a, I_SPLIT, g.k, n, g.a);
    } else if (f == F_SUB || f == F_GSUB) {
        if (n == 2) number(a, 0);
        emit(a, I_SUB, g.k, f, g.a);
    } else {
        emit(a, I_FN, 0, n, f);
    }
}
static void operand(awk *a, int bare) { /* bare: without what may follow a place; 2: only without = */
    const int all = a->list, tok = a->tok;
    ins g;
    double d;
    int i, n;
    a->list = 0;
    nest(a);
    if (tok == TK_NUM) {
        scan(a->t, &d);
        next(a);
        number(a, d);
    } else if (tok == TK_STR) {
        escaped(a, a->t + 1, a->s - 1, 0);
        set_str(a, constant(a), taken(a, &a->b), 0);
        next(a);
    } else if (tok == '/' || (tok == TK_SET && a->op == '/')) {
        regex(a);
    } else if (tok == '!' || tok == '-' || tok == '+') {
        next(a);
        expr(a, 9);
        if (tok == '!') {
            add_op(a, I_TRUTH);
        } else {
            number(a, tok == '-' ? -1 : 1);
            emit(a, I_ARITH, 0, '*', 0);
        }
    } else if (tok == TK_INC || tok == TK_DEC) {
        next(a);
        operand(a, 1);
        g = place(a);
        number(a, 1);
        emit(a, I_SET, g.k, tok == TK_INC ? '+' : '-', g.a);
    } else if (tok == '$') {
        next(a);
        operand(a, a->tok == '$' ? 2 : 1); /* $$x++ is $($x++) */
        a->place = emit(a, I_GET, K_FIELD, 0, 0);
    } else if (tok == TK_NAME) {
        int k = variable(a, &i);
        if (a->tok == '[') subscript(a), k += K_ELEM;
        a->place = emit(a, I_GET, k, 0, i);
    } else if (tok == TK_CALL) {
        i = func_no(a);
        next(a);
        n = args(a, -1, NULL);
        emit(a, I_CALL, 0, n, i);
    } else if (tok == '(') {
        skip(a);
        n = list(a, 0);
        newlines(a);
        want(a, ')');
        a->place = -1;
        if (n > 1 && a->tok == W_IN) emit(a, I_CAT, 0, n, 1);
        else if (n > 1 && all && is(a, PRINT_ENDS)) a->list = n;
        else if (n > 1) syntax(a);
    } else if (tok == W_GETLINE) {
        getline_(a, IO_NONE);
    } else if (tok == TK_FN) {
        builtin(a);
    } else {
        syntax(a);
    }
    a->nest--;
    if (bare == 1 || a->place < 0 || a->place != a->n - 1) return;
    if (is(a, "HI")) {
        g = place(a);
        number(a, 1);
        emit(a, I_SET, g.k, a->tok == TK_INC ? '+' + 256 : '-' + 256, g.a);
        next(a);
    } else if (a->tok == TK_SET && !bare) {
        n = a->op, g = place(a);
        skip(a);
        expr(a, 0);
        emit(a, I_SET, g.k, n, g.a);
    }
}
static void expr(awk *a, int level) {
    int i, j, n;
    nest(a);
    operand(a, level > 9 ? 1 : level > 6 ? 2 : 0);
    for (;;) {
        const uint8_t *b = BIN[0];
        const int t = a->tok;
        while (*b && *b != t) b += sizeof *BIN;
        if (*b && level <= b[1] && (t != '>' || !a->no_gt)) {
            if (b[3] == I_IF) {
                emit(a, I_TRUTH, 0, 1, 0);
                j = emit(a, I_IF, 0, b[4], 0);
                skip(a);
                expr(a, b[2]);
                emit(a, I_TRUTH, 0, 1, 0);
                to_here(a, j);
                continue;
            }
            next(a);
            if (b[3] == I_MATCH) pattern_arg(a, b[2]);
            else expr(a, b[2]);
            emit(a, b[3], 0, b[4], 0);
        } else if (level <= 6 && is(a, VALUES)) {
            for (n = 1; is(a, VALUES); n++) {
                if (n == 500) emit(a, I_CAT, 0, n, 0), n = 1;
                expr(a, 7);
            }
            emit(a, I_CAT, 0, n, 0);
        } else if (level <= 6 && t == '|' && !a->no_gt) {
            next(a);
            if (a->tok != W_GETLINE) syntax(a);
            getline_(a, IO_CMD);
        } else if (level <= 3 && t == W_IN) {
            next(a);
            n = variable(a, &i);
            emit(a, I_IN, n, 0, i);
        } else if (level <= 0 && t == '?') {
            i = add_op(a, I_IF);
            skip(a);
            expr(a, 0);
            newlines(a);
            if (a->tok != ':') syntax(a);
            skip(a);
            j = add_op(a, I_JMP);
            to_here(a, i);
            expr(a, 0);
            to_here(a, j);
            a->place = -1;
        } else {
            break;
        }
    }
    a->nest--;
}

static void simple(awk *a) {
    const int tok = a->tok;
    int k, i, n = 0;
    if (tok == W_PRINT || tok == W_PRINTF) {
        next(a);
        if (!is(a, PRINT_ENDS)) {
            a->list = 1; /* for operand() */
            n = list(a, 1);
            if (a->list) n = a->list;
        }
        a->list = 0;
        if (tok == W_PRINTF && !n) syntax(a);
        k = a->tok == '>' ? IO_FILE : a->tok == '|' ? IO_PIPE : a->tok == TK_APPEND ? IO_APPEND : IO_NONE;
        if (k) next(a), expr(a, 6);
        emit(a, tok == W_PRINT ? I_PRINT : I_PRINTF, 0, n, k);
    } else if (tok == W_DELETE) {
        next(a);
        k = variable(a, &i);
        if (a->tok == '[') n = 1, subscript(a);
        emit(a, I_DEL, k, n, i);
    } else {
        expr(a, 0);
        add_op(a, I_POP);
    }
}
static void chain(awk *a, int list, int to) { /* the jumps of a list */
    while (list > 0) {
        const int up = a->code[list].a;
        a->code[list].a = to - list;
        list = up;
    }
}
static void statement(awk *a);
static int body(awk *a, int step) { /* of a loop; step: where it goes on, or -1: behind it. The jumps out of it */
    const int up = a->brk, up2 = a->cont;
    int r;
    a->brk = a->cont = 0;
    newlines(a);
    statement(a);
    chain(a, a->cont, step < 0 ? a->n : step);
    r = a->brk;
    a->brk = up, a->cont = up2;
    return r;
}
static void condition(awk *a) {
    next(a);
    want(a, '(');
    newlines(a);
    expr(a, 0);
    newlines(a);
    want(a, ')');
}
static void loop(awk *a) { /* while, for */
    const int tok = a->tok, start = a->n;
    int top = start, step = top, j = 0, k, each = 0;
    if (tok == W_WHILE) {
        condition(a);
        j = add_op(a, I_IF);
    } else {
        next(a);
        want(a, '(');
        if (a->tok != ';') simple(a);
        if (a->tok == ')' && a->n == start + 3 && a->code[start].op == I_GET && a->code[start + 1].op == I_IN) {
            const ins g = a->code[start], in = a->code[start + 1];
            a->n = start, each = 1;
            emit(a, I_KEYS, in.k, 0, in.a);
            j = top = step = add_op(a, I_EACH);
            emit(a, I_SET, g.k, 0, g.a);
            add_op(a, I_POP);
        } else {
            want(a, ';');
            newlines(a);
            top = a->n;
            if (a->tok != ';') expr(a, 0), j = add_op(a, I_IF);
            want(a, ';');
            newlines(a);
            k = add_op(a, I_JMP), step = a->n;
            if (a->tok != ')') simple(a);
            back_to(a, I_JMP, top);
            to_here(a, k);
        }
        want(a, ')');
    }
    k = body(a, step);
    back_to(a, I_JMP, step);
    if (j) to_here(a, j);
    chain(a, k, a->n);
    if (each) add_op(a, I_DONE);
}
enum { R_END, R_NEXT, R_NEXTFILE, R_EXIT };
static void statement(awk *a) {
    const int tok = a->tok, top = a->n;
    int j, k;
    nest(a);
    if (tok == '{') {
        next(a);
        for (;;) {
            while (is(a, "\n;")) next(a);
            if (a->tok == '}') break;
            statement(a);
        }
        next(a);
    } else if (tok == ';') {
        next(a);
    } else if (tok == W_IF) {
        condition(a);
        j = add_op(a, I_IF);
        newlines(a);
        statement(a);
        newlines(a);
        if (a->tok == W_ELSE) {
            skip(a);
            k = add_op(a, I_JMP);
            to_here(a, j);
            statement(a);
            to_here(a, k);
        } else {
            to_here(a, j);
        }
    } else if (tok == W_WHILE || tok == W_FOR) {
        loop(a);
    } else {
        if (tok == W_DO) {
            next(a);
            k = body(a, -1);
            newlines(a);
            if (a->tok != W_WHILE) syntax(a);
            condition(a);
            back_to(a, I_IF, top);
            chain(a, k, a->n);
        } else if (tok == W_BREAK || tok == W_CONTINUE) {
            int *const jumps = tok == W_BREAK ? &a->brk : &a->cont;
            if (*jumps < 0) syntax(a);
            *jumps = emit(a, I_JMP, 0, 0, *jumps);
            next(a);
        } else if (tok == W_NEXT || tok == W_NEXTFILE) {
            if (!a->in_fn && a->section != 1) syntax(a);
            emit(a, I_STOP, 0, tok - W_NEXT + R_NEXT, 0);
            next(a);
        } else if (tok == W_EXIT || tok == W_RETURN) {
            if (tok == W_RETURN && !a->in_fn) syntax(a);
            next(a);
            k = !is(a, ENDS);
            if (k) expr(a, 0);
            emit(a, tok == W_EXIT ? I_STOP : I_RET, 0, R_EXIT, k);
        } else {
            simple(a);
        }
        if (!is(a, ENDS)) syntax(a);
        if (is(a, "\n;")) next(a);
    }
    a->nest--;
}
static void function(awk *a) {
    int n = 0, i;
    next(a);
    if (!is(a, "DE")) syntax(a);
    i = func_no(a);
    if (a->fn[i].start) syntax(a); /* the second one of this name */
    next(a);
    want(a, '(');
    newlines(a);
    while (a->tok != ')') {
        int k;
        if (n) want(a, ','), newlines(a);
        if (a->tok != TK_NAME || named(a, a->params, n, a->t, a->tn) < n || named(a, a->fnames, i + 1, a->t, a->tn) == i) syntax(a);
        k = add_name(a, &a->params, n);
        n = k;
        skip(a);
    }
    skip(a);
    if (a->tok != '{') syntax(a);
    a->fn[i].start = a->n, a->fn[i].params = a->nparams = n, a->in_fn = 1;
    statement(a);
    add_op(a, I_RET);
    a->in_fn = a->nparams = 0;
}
static void range(awk *a, int v, int on) {
    number(a, on);
    emit(a, I_SET, 0, 0, v);
    add_op(a, I_POP);
}
static void program(awk *a, const char *s) {
    int i;
    a->line = 1, a->s = s, a->e = strchr(s, 0), a->brk = a->cont = -1;
    for (i = 0; i < 3; i++) a->last[i] = add_op(a, I_JMP);
    for (next(a); a->tok != TK_END;) {
        const int start = a->n;
        int j = 0;
        if (is(a, "\n;")) {
            next(a);
            continue;
        }
        if (a->tok == W_FUNCTION) {
            function(a);
            continue;
        }
        i = a->tok == W_BEGIN ? 0 : a->tok == W_END ? 2 : 1;
        a->section = i, a->parts |= 1 << i;
        to_here(a, a->last[i]);
        if (i != 1) {
            next(a);
            if (a->tok != '{') syntax(a);
        } else if (a->tok != '{') {
            emit(a, I_JMP, 0, 0, 2); /* room for what a range asks first */
            add_op(a, I_IF);
            expr(a, 0);
            if (a->tok == ',') { /* a variable without a name knows whether it goes on */
                const int v = V_LAST + a->nnames;
                a->tn = 0;
                a->nnames = add_name(a, &a->names, a->nnames);
                skip(a);
                a->code[start].op = I_GET, a->code[start].a = v;
                a->code[start + 1].n = 1;
                j = add_op(a, I_IF);
                range(a, v, 1);
                to_here(a, start + 1);
                expr(a, 0);
                i = add_op(a, I_IF);
                range(a, v, 0);
                to_here(a, i);
                i = 1;
            } else {
                j = add_op(a, I_IF);
            }
        }
        if (a->tok == '{') statement(a);
        else if (is(a, "\n;A")) add_op(a, I_PRINT);
        else syntax(a);
        if (j) to_here(a, j);
        a->last[i] = add_op(a, I_JMP);
    }
    for (i = 0; i < 3; i++) to_here(a, a->last[i]);
    add_op(a, I_STOP);
    for (i = 0; i < a->nfn; i++) {
        const char *const f = a->fnames[i];
        if (!a->fn[i].start) bad_text(a, "there is no function", f, strlen(f));
        if (global(a, f, strlen(f)) < V_LAST + a->nnames) bad_text(a, "a function is used as a variable:", f, strlen(f));
    }
    a->g = (val *)ash_i_xnew(a->c, (size_t)(V_LAST + a->nnames) * sizeof *a->g);
}

/* ------------------------------------------------------------------ the machine */

static double arith(awk *a, int op, double x, double y) {
    double r;
    if (y == 0 && (op == '/' || op == '%')) bad(a, "division by zero");
    r = op == '+' ? x + y : op == '-' ? x - y : op == '*' ? x * y : op == '/' ? x / y : op == '%' ? rest(x, y) : power(x, y);
    return r == r ? r : x != x ? x : y != y ? y : NOT_A_NUMBER; /* its sign is not the same on every processor */
}
static int compare(awk *a, val *x, val *y, int op) { /* op: 1 less, 2 the same, 4 more */
    double c = 0, d = 0;
    settle(x), settle(y);
    if ((x->t & T_NUM || !x->t) && (y->t & T_NUM || !y->t)) {
        c = num(x), d = num(y);
    } else {
        const str *const s = own(a, x), *const t = own(a, y);
        c = memcmp(s->s, t->s, MIN(s->n, t->n));
        if (c == 0) c = (double)s->n, d = (double)t->n;
    }
    return c != c || d != d ? op == 5 : (op & (c < d ? 1 : c > d ? 4 : 2)) != 0;
}
static size_t chars(awk *a, str *s, size_t n) { /* in the first n bytes */
    if (!s->len) s->len = ash_i_utf8_len(s->s, s->n) + 1;
    if (s->len > s->n) return n;
    spend(a, n);
    return ash_i_utf8_len(s->s, n);
}
static str *join(awk *a, val *v, int n, const str *sep, const val *home) { /* home: the variable that becomes this */
    str *s = v->t & T_STR ? v->u.s : own(a, v);
    const size_t first = s->n, gap = sep ? sep->n : 0;
    const int grows = home && home->t & T_STR && home->u.s == s && s->refs == 2; /* x = x "more": it is there and here, nowhere else */
    size_t all = first;
    char *p;
    int i;
    for (i = 1; i < n; i++) {
        const size_t k = own(a, &v[i])->n + gap;
        if (k > SIZE_MAX / 2 - all) bad(a, "too much data in memory");
        all += k;
    }
    if (grows && ((big *)(void *)s - 1)->n > offsetof(str, s) + all) {
        s->refs++, s->hash = 0, s->len = 0;
    } else {
        s = room_for(a, grows ? all + all / 2 : all);
        memcpy(s->s, v->u.s->s, first);
    }
    s->n = all, s->s[all] = 0;
    for (p = s->s + first, i = 1; i < n; i++) {
        const str *const t = v[i].u.s;
        if (sep) memcpy(p, sep->s, gap), p += gap;
        memcpy(p, t->s, t->n), p += t->n;
    }
    return s;
}
static double substitute(awk *a, const ins *i, val *v) { /* v: the pattern, the new text, what says where; how many */
    const str *const by = own(a, &v[1]), *s;
    val old = {0};
    ptrdiff_t cap[2 * RE_GROUPS];
    size_t at = 0, from = 0, k, m;
    ash_buf *const b = &a->b;
    int n = 0;
    copy(&old, look(a, i, &v[2]));
    s = own(a, &old);
    while (from <= s->n && hit(a, v, s->s, s->n, from, cap)) {
        const size_t start = (size_t)cap[0], end = (size_t)cap[1];
        const char *p = s->s + end;
        from = end;
        if (start != end || !n || start != at) { /* else it is nothing, right behind the last one */
            n++;
            ash_i_put(b, s->s + at, start - at);
            for (k = 0; k < by->n; k++) {
                int all;
                for (m = 0; by->s[k] == '\\'; k++) m++;
                all = by->s[k] == '&' && !(m & 1); /* as in POSIX: \\ is a \, \& an &; a \ before anything else is one, too */
                for (m += by->s[k] != '&'; m > 1; m -= 2) ash_i_putc(b, '\\');
                if (all) ash_i_put(b, s->s + start, end - start);
                else if (k < by->n) ash_i_putc(b, by->s[k]);
            }
            spend(a, by->n + 32);
            sound(a, b);
            at = end;
            if (i->n == F_SUB) break;
        }
        if (start == end) { /* on with the next character */
            if (from >= s->n) break;
            ash_i_char(&p, s->s + s->n);
            from = (size_t)(p - s->s);
        }
    }
    if (n) {
        ash_i_put(b, s->s + at, s->n - at);
        set_str(a, &old, taken(a, b), 0);
        store(a, i, &v[2], &old);
    }
    drop(a, &old);
    return n;
}
static size_t offset(const str *s, double n) { /* of a character */
    const char *p = s->s;
    if (s->len > s->n) return (size_t)n;
    for (; n > 0; n--) ash_i_char(&p, s->s + s->n);
    return (size_t)(p - s->s);
}
static str *part(awk *a, val *v, int n) { /* substr */
    str *const s = own(a, v);
    double len = (double)chars(a, s, s->n), from = whole_part(num(&v[1])) - 1, most;
    size_t at;
    if (!(from > 0)) from = 0;
    most = len - from;
    if (n > 2) len = whole_part(num(&v[2]));
    if (len > most) len = most;
    if (!(len > 0)) return text_of(a, "", 0);
    at = offset(s, from);
    return text_of(a, s->s + at, offset(s, from + len) - at);
}
static double function_(awk *a, int f, val *v, int n, str **t) { /* v[0..n): its arguments; *t: it gives a text */
    ptrdiff_t cap[2 * RE_GROUPS];
    double d = 0, len = -1;
    str *s = NULL;
    const char *p, *e;
    ash_buf *const b = &a->b;
    if (n && v->t == T_ARR) return (double)v->u.a->n;
    if (n) d = num(v);
    else if (f == F_LENGTH) copy(v, field(a, 0));
    if (f <= F_SPRINTF || f >= F_CLOSE) s = own(a, v);
    switch (f) {
        case F_LENGTH: return (double)chars(a, s, s->n);
        case F_SUBSTR: *t = part(a, v, n); break;
        case F_INDEX: {
            const str *const what = own(a, &v[1]);
            for (p = s->s, e = p + s->n; (size_t)(e - p) >= what->n; p++) {
                spend(a, 8);
                if (!memcmp(p, what->s, what->n)) return (double)chars(a, s, (size_t)(p - s->s)) + 1;
                if (!(p = (const char *)memchr(p + 1, what->s[0], (size_t)(e - p)))) break;
                p--;
            }
            return 0;
        }
        case F_MATCH:
            d = 0;
            if (hit(a, &v[1], s->s, s->n, 0, cap)) d = (double)chars(a, s, (size_t)cap[0]), len = (double)chars(a, s, (size_t)cap[1]) - d, d++;
            set_num(a, &a->g[V_RSTART], d);
            set_num(a, &a->g[V_RLENGTH], len);
            break;
        case F_TOLOWER:
        case F_TOUPPER:
            for (p = s->s, e = p + s->n; p < e;) {
                const uint32_t ch = ash_i_char(&p, e);
                ash_i_put_char(b, ch >= ASH_BAD_CHAR ? ch : f == F_TOUPPER ? ash_i_upper(ch) : ash_i_lower(ch));
            }
            *t = taken(a, b);
            break;
        case F_SPRINTF:
            format(a, b, s, v + 1, n - 1);
            *t = taken(a, b);
            break;
        case F_INT: return whole_part(d);
        case F_SQRT: return root(d);
        case F_EXP: return expo(d);
        case F_LOG: return ln(d);
        case F_SIN:
        case F_COS: return wave(d, f == F_COS);
        case F_ATAN2: return angle(d, num(&v[1]));
        case F_RAND: { /* the same row for the same seed, everywhere */
            uint64_t z = a->rnd += UINT64_C(0x9e3779b97f4a7c15);
            z = (z ^ z >> 30) * UINT64_C(0xbf58476d1ce4e5b9);
            z = (z ^ z >> 27) * UINT64_C(0x94d049bb133111eb);
            return (double)((z ^ z >> 31) >> 11) * 0x1p-53;
        }
        case F_SRAND: {
            const double old = a->seed;
            a->seed = n ? d : (double)(ash_i_now() / NS_IN_S);
            a->rnd = to_bits(a->seed);
            return old;
        }
        case F_CLOSE: return close_(a, s);
        case F_FFLUSH: flush_all(a); return 0;
        default: return system_(a, s);
    }
    return d;
}
static int get_line(awk *a, const ins *i, val *v) { /* v: the command, what says where, the file */
    int r;
    val got = {0};
    if (!i->n) {
        r = next_record(a, &got);
    } else {
        stream *const t = stream_of(a, i->n == IO_CMD ? v : &v[on_stack(i->k)], i->n);
        r = t->in.f ? record(a, &t->in, &got) : -1;
        if (!t->in.f) (void)shut(a, t); /* the next time it may be there */
        else if (t->in.err == E_NOMEM) ash_i_xoom(a->c);
        check_stop(a, a->c->sh);
    }
    if (r > 0 && i->k == K_NONE) set_record(a, &got);
    else if (r > 0) store(a, i, &v[i->n == IO_CMD], &got);
    return r;
}
static void print_out(awk *a, const ins *i, val *v) { /* v[0..i->n), and where to */
    ash_call *const c = a->c;
    stream *const to = i->a ? stream_of(a, &v[i->n], i->a) : NULL;
    const int apart = to && to->f;
    ash_buf *const b = apart ? &to->out : &c->out;
    int k;
    if (i->op == I_PRINTF) {
        format(a, b, own(a, v), v + 1, i->n - 1);
    } else {
        for (k = 0; k < i->n || !k; k++) {
            if (k) put_text(a, b, &a->g[V_OFS], 0);
            put_text(a, b, i->n ? &v[k] : field(a, 0), V_OFMT);
        }
        put_text(a, b, &a->g[V_ORS], 0);
    }
    if (!apart) {
        ash_i_more(c);
    } else if (to->f == c->sh->fd[2]) {
        out_now(a);
        flush(a, to);
    } else if (b->n >= 16384 || b->err) {
        flush(a, to);
    }
}
static val *room(awk *a, val *sp, size_t n) { /* so many values more can be on the stack, and a few */
    const ptrdiff_t at = sp - a->st, fp = a->fp - a->st;
    a->st = (val *)more(a, a->st, &a->cap, (size_t)at + n + 4, sizeof *a->st);
    a->fp = a->st + fp;
    return a->st + at;
}
static val *pop(awk *a, val *sp, int n) {
    while (n--) drop(a, --sp);
    return sp;
}
static int run(awk *a, int part) { /* all of the stack from sp on is empty, before and after */
    const ins *i = a->code + part;
    val *sp, *w;
    frame *fr = a->fr;
    a->section = part, a->fp = a->st;
    sp = room(a, a->st, 0);
    for (;; i++) {
        const int n = i->n, k = on_stack(i->k);
        double d = 0;
        str *t = NULL;
        int gone = -1, r; /* gone: so many values make room for d, or for t */
        a->at = i;
        spend(a, 64);
        sp = room(a, sp, 0);
        w = sp - 1;
        switch (i->op) {
            case I_CONST: copy(sp++, &a->k[i->a]); break;
            case I_GET:
                copy(sp, look(a, i, w));
                if (k) put(a, w, sp);
                else sp++;
                break;
            case I_ARG:
                w = at_name(a, i);
                meant(a, w);
                if (w->t == T_ARR) w->u.a->refs++, *sp = *w;
                else if (w->t == T_REF) *sp = *w;
                else if (!w->t && (i->k || i->a >= V_LAST)) sp->u.i = i->k ? ~(w - a->st) : i->a, sp->t = T_REF;
                else copy(sp, look(a, i, NULL));
                sp++;
                break;
            case I_SET:
                if (n) d = num(look(a, i, w - 1)), set_num(a, w, arith(a, n & 255, d, num(w)));
                copy(sp, w);
                store(a, i, w - 1, sp);
                if (n >> 8) set_num(a, w, d);
                if (k) put(a, w - 1, w), sp--;
                break;
            case I_DONE:
            case I_POP:
                do r = (--sp)->t, drop(a, sp);
                while (i->op == I_DONE && r != T_MARK);
                break;
            case I_JMP: i += i->a - 1; break;
            case I_IF:
                r = truth(w) == (n & 1);
                if (r) i += i->a - 1;
                if (!r || !(n & 2)) drop(a, --sp);
                break;
            case I_TRUTH: d = truth(w) == n, gone = 1; break;
            case I_ARITH: d = arith(a, n, num(w - 1), num(w)), gone = 2; break;
            case I_CMP: d = compare(a, w - 1, w, n), gone = 2; break;
            case I_CAT:
                r = i[1].op == I_SET && !i[1].n && i[1].k <= K_LOCAL && (i[1].k || i[1].a >= V_LAST);
                gone = n, t = join(a, sp - n, n, i->a ? a->g[V_SUBSEP].u.s : NULL, r ? at_name(a, i + 1) : NULL);
                break;
            case I_RE: sp->u.i = i->a, sp++->t = T_RE; break;
            case I_MATCH: {
                const str *const s = own(a, n & 2 ? field(a, 0) : w - 1);
                d = hit(a, w, s->s, s->n, 0, NULL) == (n & 1), gone = n & 2 ? 1 : 2;
                break;
            }
            case I_IN: d = *find(a, the_array(a, i), w) != NULL, gone = 1; break;
            case I_DEL: {
                arr *const q = the_array(a, i);
                elem **const at = n ? find(a, q, w) : NULL, *const e = at ? *at : NULL;
                if (!n) empty(a, q);
                if (e) {
                    *at = e->next, q->n--;
                    unref(a, e->key);
                    drop(a, &e->v);
                    give(a, e);
                }
                sp = pop(a, sp, n);
                break;
            }
            case I_KEYS: { /* a mark, and the names there are now */
                const arr *const q = the_array(a, i);
                const elem *e;
                size_t j;
                sp = room(a, sp, q->n);
                sp++->t = T_MARK;
                for (j = 0; j < q->cap; j++)
                    for (e = q->slot[j]; e; e = e->next) sp->u.s = e->key, e->key->refs++, sp++->t = T_STR;
                break;
            }
            case I_EACH:
                if (w->t == T_MARK) i += i->a - 1;
                break;
            case I_CALL: {
                const func *const f = &a->fn[i->a];
                if (n > f->params) bad(a, "too many arguments");
                if (fr == a->fr + MAX_CALLS) bad(a, "more than 64 calls inside each other");
                fr->back = i, fr->fp = (size_t)(a->fp - a->st), fr++;
                sp = room(a, sp, (size_t)f->params);
                a->fp = sp - n;
                sp = a->fp + f->params;
                i = a->code + f->start - 1;
                break;
            }
            case I_RET: {
                val v = {0};
                if (i->a) put(a, &v, --sp);
                sp = pop(a, sp, (int)(sp - a->fp));
                *sp++ = v;
                fr--;
                a->fp = a->st + fr->fp, i = fr->back;
                break;
            }
            case I_FN: gone = n, d = function_(a, i->a, sp - n, n, &t); break;
            case I_SPLIT: {
                val *const v = sp - n + 1, *const to = at_name(a, i);
                const str *const s = own(a, v);
                empty(a, array(a, to));
                gone = n - 1, d = (double)cut(a, s, n > 2 ? w : &a->g[V_FS], to);
                break;
            }
            case I_SUB: gone = 2 + k, d = substitute(a, i, sp - gone); break;
            case I_GETLINE: gone = k + (n != IO_NONE), d = get_line(a, i, sp - gone); break;
            case I_PRINT:
            case I_PRINTF:
                r = n + (i->a != IO_NONE);
                print_out(a, i, sp - r);
                sp = pop(a, sp, r);
                break;
            default:
                if ((n == R_NEXT || n == R_NEXTFILE) && part != 1) bad(a, "next is used in BEGIN or END");
                if (i->a) a->code_st = low_byte(num(w));
                if (n == R_NEXTFILE) done_with_file(a);
                pop(a, sp, (int)(sp - a->st));
                a->at = NULL;
                return n;
        }
        if (gone < 0) continue;
        sp = pop(a, sp, gone);
        if (t) set_str(a, sp++, t, 0);
        else set_num(a, sp++, d);
    }
}

static void end(void *p) { /* however it came to an end */
    awk *const a = (awk *)p;
    int i;
    while (a->io) (void)shut(a, a->io);
    ash_i_unfork(a->base_sh);
    for (i = 0; i < a->nre; i++) ash_i_re_free(a->re[i]);
    for (i = 0; i < CACHED; i++) ash_i_re_free(a->dy[i].re);
    ash_i_bfree(&a->b);
    ash_i_bfree(&a->num);
    ash_i_bfree(&a->spec);
    while (a->all.next != &a->all) give(a, a->all.next + 1);
}

FN(awk) {
    ASH_TABLE(char) START[] = " \0 \0\n\0\n\0\034\0%.6g\0%.6g"; /* FS and what follows it */
    awk *const a = (awk *)ash_i_xnew(c, sizeof *a);
    char **const v = c->argv, **env, **const preset = (char **)ash_i_xnew(c, (size_t)(c->argc + 1) * sizeof *preset);
    ash_buf *const text = ash_i_xbuf(c);
    const int argc = c->argc;
    int i = 1, npre = 0, r;
    c->bad = 2, a->c = c;
    for (; i < argc && *v[i] == '-' && v[i][1]; i++) {
        const int o = v[i][1];
        char *s = v[i] + 2;
        if (!strcmp(v[i], "--")) {
            i++;
            break;
        }
        if (!strchr("Fvf", o)) { /* --help, or it is wrong */
            c->argv = v + i - 1, c->argc = 2;
            ash_i_opts(c, "^", "");
        }
        if (!*s && !(s = v[++i])) ash_i_misuse(c, "option requires an argument -- '%c'", o);
        if (o == 'f') {
            const ash_buf *const f = ash_i_slurp(c, s);
            ash_i_put(text, f->p, f->n);
            ash_i_putc(text, '\n');
            a->used = 1;
        } else {
            preset[npre++] = o == 'v' ? s : ash_i_xfmt(c, "FS=%s", s);
        }
    }
    if (!a->used && i >= argc) ash_i_misuse(c, "there is no program");
    if (!a->used) ash_i_puts(text, v[i++]);
    a->used = 0;
    a->room = ash_i_budget(c);
    a->b.max = a->num.max = a->spec.max = a->room;
    a->all.next = a->all.prev = &a->all;
    ash_i_later(c, end, a);
    program(a, ash_i_xstr(c, text));
    a->f = (val *)more(a, NULL, &a->fcap, 1, sizeof *a->f);
    a->st = a->fp = room(a, NULL, 0);
    for (r = V_NF; r < V_FS; r++) set_num(a, &a->g[r], 0);
    for (r = V_FS; r <= V_OFMT; r++) {
        const char *const s = ash_i_nth(START, r - V_FS);
        set_str(a, &a->g[r], text_of(a, s, strlen(s)), 0);
    }
    set_str(a, &a->none, text_of(a, "", 0), T_MAYBE);
    a->gap = text_of(a, "\n\n+", 3);
    set_record(a, a->st);
    v[--i] = v[0];
    set_num(a, &a->g[V_ARGC], argc - i);
    for (r = 0; r < argc - i; r++) set_element(a, &a->g[V_ARGV], NULL, r, v[i + r], strlen(v[i + r]));
    if (!(env = ash_i_environ(c->sh))) ash_i_xoom(c);
    for (array(a, &a->g[V_ENVIRON]); *env; env++) {
        const char *const eq = strchr(*env, '=');
        if (eq) set_element(a, &a->g[V_ENVIRON], text_of(a, *env, (size_t)(eq - *env)), 0, eq + 1, strlen(eq + 1));
    }
    a->seed = 1, a->rnd = to_bits(1), a->argi = 1;
    for (r = 0; r < npre; r++)
        if (!assignment(a, preset[r])) bad_text(a, "no assignment", preset[r], strlen(preset[r]));
    r = run(a, 0);
    if (a->parts & 6) {
        while (r != R_EXIT && next_record(a, a->st)) {
            set_record(a, a->st);
            r = run(a, 1);
        }
    }
    run(a, 2);
    if (c->sh->fd[1] && IS_TTY(c->sh->fd[1])) out_now(a); /* else what is left of it comes last */
    close_(a, NULL);
    return a->code_st;
}
