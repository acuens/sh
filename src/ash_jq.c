/*
 * ash_jq.c - jq: a filter language for JSON. A program becomes a tree. What is still to be done with a
 * result is a chain of cells that never change, so to come back for the next result is to go on from a
 * fork, which has the chain of then. Neither the program nor the data make this recurse, and the
 * memory of a long loop is what can still be reached: a collector copies that when there is a lot else.
 */
#include "ash_internal.h"

#define FN(name) int ash_i_bi_##name##_(ash_call *c)

enum { DEEP = 64, WIDE = 256 /* what the parser may recurse */, LONGEST = 0x7fffffff };

/* ------------------------------------------------------------------ values */

enum { Y_NULL, Y_FALSE, Y_TRUE, Y_NUM, Y_STR, Y_ARR, Y_OBJ /* in the order of sort */, Y_GONE /* no value: here is something to be deleted */, Y_MOVED };

typedef struct hold { /* in front of bytes, elements or pairs */
    struct hold *moved; /* where the collector put it */
    uint32_t used, cap;
    uint32_t owner, pad; /* owner: the update that made it and may change it */
} hold;
typedef struct value { /* the first n of a hold: what is appended to it is not seen here */
    uint8_t t, lit, deep, fixed; /* lit: a number as it was written, a text; deep: levels, 0 for a scalar; fixed: of the program */
    uint32_t n;
    union {
        hold *h; /* never NULL if there can be one */
        double d;
        const struct value *to; /* Y_MOVED */
    } u;
} value;
typedef const value *val; /* never NULL */
typedef struct pair {
    val k, v;
    uint32_t hash;
} pair;
#define DATA(h) ((void *)((h) + 1))
#define TEXT(v) ((char *)DATA((v)->u.h))
#define ELEM(v) ((val *)DATA((v)->u.h))
#define PAIR(v) ((pair *)DATA((v)->u.h))

/* A step to come, a fork, a variable, a key of a path: a copy of the state at that time, and the state itself is one */
typedef struct cell {
    struct cell *k, *e, *p, *to; /* what to do then, or what is around it; the variables; the path to v; the last fork */
    struct cell *moved;
    const struct node *n;
    val v, w, x;
    int i, op;
} cell;

typedef struct jq {
    cell s;
    ash_call *c;
    ash_arena code, heap, old, *at;
    size_t held, base, most, limit; /* bytes in use; of the program; the most; when to collect */
    cell *gray;
    ash_buf *b, *tmp, *text; /* what is printed; a number or a string; what is read */
    const char *p, *e, *why, *word; /* JSON that is read, what is wrong with it; for raise */
    uint32_t owner;
    unsigned how, step; /* how: H_* */
    val err, named;
    const struct node *main;
    struct def *defs;
    ash_re *re;       /* the last one, */
    const hold *pat; /* and what it was made of */
    int icase;
    int64_t line, col;
    int ret, last, live, done, slurp, raw, rawout, join, tty;
    jmp_buf env; /* back to run() with j->err, while it is live */
} jq;

static const hold EMPTY[2] = {{NULL, 1, 0, 0, 0}}; /* more than there is: nobody adds to this one */
#define ONE_OF(t, deep) {t, 0, deep, 1, 0, {(hold *)(uintptr_t)EMPTY}}
static const value SOME[] = {ONE_OF(Y_NULL, 0), ONE_OF(Y_FALSE, 0), ONE_OF(Y_TRUE, 0), {Y_NUM, 0, 0, 1, 0, {NULL}} /* 0 */, ONE_OF(Y_STR, 0), ONE_OF(Y_ARR, 1), ONE_OF(Y_OBJ, 1), ONE_OF(Y_GONE, 0)};
#define NUL SOME
#define NONE(t) (SOME + (t)) /* the empty one, or 0 */
#define GONE NONE(Y_GONE) /* set_path puts it there, sweep takes it away: no filter runs in between */

ASH_NORETURN static void too_much(jq *j) {
    j->c->bad = 5;
    ash_i_die(j->c, "error: values take more than %l bytes", (int64_t)j->most);
}
static void check(jq *j, const ash_buf *b) {
    if (b->err) ash_i_xoom(j->c);
    if (b->n > j->most) too_much(j);
}
static void *take(jq *j, size_t n) {
    void *p;
    if (n > j->most || j->held + n > j->most) too_much(j);
    if (!(p = ash_i_anew(j->at, n))) ash_i_xoom(j->c);
    j->held += n;
    return p;
}
static void spend(jq *j, size_t n) {
    if (ash_i_spend(j->c->sh, n)) ash_i_quit(j->c, 1);
}
static const char *plain(jq *j, const char *s, size_t n) { /* with a NUL: behind a text there may be more of another one */
    ash_buf *const b = j->tmp;
    b->n = 0;
    ash_i_put(b, s, n);
    check(j, b);
    return ash_i_str(b);
}
static hold *fresh(jq *j, size_t used, size_t cap, size_t each) {
    hold *h;
    if (cap > LONGEST) too_much(j);
    h = (hold *)take(j, sizeof *h + cap * each);
    h->used = (uint32_t)used, h->cap = (uint32_t)cap;
    return h;
}
static value *of(jq *j, int t, size_t n, hold *h) {
    value *const v = (value *)take(j, sizeof *v);
    v->t = (uint8_t)t, v->n = (uint32_t)n, v->u.h = h, v->deep = t > Y_STR, v->fixed = j->at == &j->code;
    return v;
}
static val num(jq *j, double d) {
    value *const v = of(j, Y_NUM, 0, NULL);
    v->u.d = d;
    return v;
}
static val truth(int yes) { return NONE(yes ? Y_TRUE : Y_FALSE); }
static double real(val v) { return v->lit ? ash_i_strtod(TEXT(v), NULL) : v->u.d; }
static value *chars(jq *j, int t, const char *s, size_t n) {
    hold *const h = fresh(j, n, n + 1, 1); /* a NUL is behind it */
    memcpy(DATA(h), s, n);
    return of(j, t, n, h);
}
static val str(jq *j, const char *s, size_t n) { return chars(j, Y_STR, s, n); }
static val text(jq *j, const char *s) { return str(j, s, strlen(s)); }
static val made(jq *j, const ash_buf *b) {
    check(j, b);
    return str(j, ash_i_str(b), b->n);
}

/* v with room for more behind it: in place when nothing has been put there, other values with the same hold do not see it.
 * more 0: to be changed. owner: then the hold is one of this owner, and changed in place if it was */
static value *extend(jq *j, val v, size_t more, size_t each, uint32_t owner) {
    hold *h = v->u.h;
    const size_t n = v->n;
    value *const r = of(j, v->t, n + more, h);
    if (n + more > LONGEST) too_much(j);
    if (h->used != n || h->cap - n < more || (v->fixed && j->at != &j->code) || (owner ? h->owner != owner : !more)) {
        r->u.h = fresh(j, n, n ? (n + more) + (n + more) / 2 : more, each);
        memcpy(DATA(r->u.h), DATA(h), n * each);
        r->u.h->owner = owner;
    }
    r->u.h->used = r->n, r->deep = v->deep;
    return r;
}

/* ------------------------------------------------------------------ numbers */

static void put_num(jq *j, ash_buf *b, val v) {
    double d = real(v);
    char f[] = "%.14e", s[40] = "";
    int64_t e, i;
    int n;
    if (v->lit) {
        ash_i_put(b, TEXT(v), v->n);
        return;
    }
    if (d != d) {
        ash_i_puts(b, "null");
        return;
    }
    if (d < 1e15 && d > -1e15 && (double)(int64_t)d == d) {
        ash_i_puti(b, (int64_t)d);
        return;
    }
    if (d < 0) ash_i_putc(b, '-'), d = -d;
    if (d - d != 0) d = 1.7976931348623157e+308;
    for (;; f[3]++) { /* the fewest digits that are this number */
        const size_t at = b->n;
        ash_i_put_real(b, f, d);
        check(j, b);
        memcpy(s, b->p + at, b->n - at), b->n = at;
        if (f[3] == '6' || ash_i_strtod(s, NULL) == d) break;
    }
    n = f[3] - '0' + 11;
    ash_i_int(s + n + 2, &e);
    s[1] = *s; /* the digits are s[1..n], then there is the exponent */
    for (i = n; i > 1 && s[i] == '0'; i--) {}
    if (e < -4 || e > i + 14) {
        ash_i_putc(b, s[1]);
        if (i > 1) ash_i_putc(b, '.'), ash_i_put(b, s + 2, (size_t)i - 1);
        ash_i_puts(b, s + n + 1);
        return;
    }
    n = (int)i;
    for (i = e < 0 ? e : 0; i < n || i <= e; i++) {
        if (i == e + 1) ash_i_putc(b, '.');
        ash_i_putc(b, i >= 0 && i < n ? s[i + 1] : '0');
    }
}
/* s[0..n) as a number: as in RFC 8259, or loose: as in a program and for tonumber. NULL: it is none */
static val number(jq *j, const char *s, size_t n, int loose) {
    const char *const p = plain(j, s, n), *end, *dot;
    value *v;
    double d;
    int strict;
    if (!n || strspn(p, "+-.0123456789eE") != n) return NULL;
    d = ash_i_strtod(p, &end);
    if (end != p + n) return NULL;
    s = p + (*p == '-'), dot = strchr(p, '.');
    strict = IS_DIGIT(*s) && (*s != '0' || !IS_DIGIT(s[1])) && (!dot || IS_DIGIT(dot[1]));
    if (!strict && !loose) return NULL;
    if (!strict || (n < 16 && !strpbrk(p, ".eE") && (d != 0 || s == p))) return num(j, d);
    v = chars(j, Y_NUM, p, n), v->lit = 1;
    return v;
}

/* ------------------------------------------------------------------ order */

static int bytes(val a, val b) {
    const int r = memcmp(TEXT(a), TEXT(b), a->n < b->n ? a->n : b->n);
    return r ? r : a->n < b->n ? -1 : a->n > b->n;
}
typedef int order(jq *j, const void *a, const void *b);
static int by_key(jq *j, const void *a, const void *b) {
    (void)j;
    return bytes(((const pair *)a)->k, ((const pair *)b)->k);
}
static void sort(jq *j, const void **v, size_t n, order *by) { /* a stable merge sort; by may not come back */
    const size_t m = n / 2;
    size_t i = 0, k = m;
    const void **t;
    if (n < 2) return;
    sort(j, v, m, by), sort(j, v + m, n - m, by);
    spend(j, n * 16);
    if (by(j, v[m - 1], v[m]) <= 0) return;
    memcpy(t = (const void **)take(j, m * sizeof *t), v, m * sizeof *t);
    for (; i < m; v++) *v = k < n && by(j, t[i], v[m - i]) > 0 ? k++, v[m - i] : t[i++];
}
static const pair **pairs(jq *j, val v, int sorted) {
    const pair **const p = (const pair **)take(j, (v->n + 1) * sizeof *p);
    uint32_t i;
    for (i = 0; i < v->n; i++) p[i] = PAIR(v) + i;
    if (sorted) sort(j, (const void **)p, v->n, by_key);
    return p;
}
static val keys(jq *j, val v, int sorted);
static val look(jq *j, val o, val k);
static int cmp(jq *j, val a, val b) {
    const int more = a->n < b->n ? -1 : a->n > b->n;
    uint32_t i;
    int r = 0;
    spend(j, 8);
    if (a->t != b->t) return a->t < b->t ? -1 : 1;
    if (a->t == Y_NUM) {
        const double d = real(a), e = real(b);
        if (d == e && a->lit && b->lit && !strpbrk(TEXT(a), ".eE") && !strpbrk(TEXT(b), ".eE")) r = more ? more : bytes(a, b), r = d < 0 ? -r : r;
        else r = d != d || d < e ? -1 : d > e;
    } else if (a->t == Y_STR) {
        r = bytes(a, b);
    } else if (a->t == Y_ARR) {
        for (i = 0; !r && i < a->n && i < b->n; i++) r = cmp(j, ELEM(a)[i], ELEM(b)[i]);
        if (!r) r = more;
    } else if (a->t == Y_OBJ) {
        const size_t held = j->held;
        const ash_mark mark = ash_i_mark(j->at);
        const val k = keys(j, a, 1);
        r = cmp(j, k, keys(j, b, 1));
        for (i = 0; !r && i < k->n; i++) r = cmp(j, look(j, a, ELEM(k)[i]), look(j, b, ELEM(k)[i]));
        ash_i_release(j->at, mark), j->held = held;
    }
    return r;
}

/* ------------------------------------------------------------------ printing */

enum { H_PRETTY = 1, H_COLOR = 2, H_SHORT = 4, H_SORT = 1 << 6, H_TAB = 1 << 11 }; /* two of them where the options have them */

static const char *second(const char *twos, int c) { /* what follows c in pairs of characters; NULL */
    for (; *twos; twos += 2)
        if (*twos == c) return twos + 1;
    return NULL;
}
static void quote(ash_buf *b, unsigned how, val v) {
    const char *s = TEXT(v), *const e = s + v->n, *q;
    ash_i_putc(b, '"');
    while (s < e && !(how & H_SHORT && b->n > DEEP)) {
        for (q = s; q < e && *q != '"' && *q != '\\' && *q != 127 && (uint8_t)*q > 31; q++) {}
        ash_i_put(b, s, (size_t)(q - s));
        if ((s = q) >= e) break;
        q = second("\bb\ff\nn\rr\tt\"\"\\\\", *s);
        if (q) ash_i_fmt(b, "\\%c", *q);
        else ash_i_fmt(b, "\\u00%c%c", '0' + (*s >> 4), "0123456789abcdef"[*s & 15]);
        s++;
    }
    ash_i_putc(b, '"');
}
static void paint(ash_buf *b, unsigned how, const char *color) {
    if (how & H_COLOR) ash_i_fmt(b, "\033[%sm", color);
}
static void mark(ash_buf *b, unsigned how, const char *s) {
    paint(b, how, "1;39");
    ash_i_puts(b, s);
    paint(b, how, "0");
}
static void line(ash_buf *b, unsigned how, int in) {
    if (!(how & H_PRETTY)) return;
    ash_i_putc(b, '\n');
    while (in-- > 0) ash_i_puts(b, how & H_TAB ? "\t" : "  ");
}
static void dump(jq *j, ash_buf *b, val v, unsigned how, int in) {
    const int obj = v->t == Y_OBJ;
    const pair **p = NULL;
    uint32_t i;
    spend(j, 8);
    check(j, b);
    if (v->t <= Y_STR) {
        paint(b, how, v->t ? v->t == Y_STR ? "0;32" : "0;39" : "0;90");
        if (v->t < Y_NUM) ash_i_puts(b, ash_i_nth("null\0false\0true\0", v->t));
        else if (v->t == Y_NUM) put_num(j, b, v);
        else quote(b, how, v);
        paint(b, how, "0");
        return;
    }
    if (!v->n) {
        mark(b, how, obj ? "{}" : "[]");
        return;
    }
    if (obj) p = pairs(j, v, how & H_SORT);
    mark(b, how, obj ? "{" : "[");
    for (i = 0; i < v->n && !(how & H_SHORT && b->n > DEEP); i++) {
        if (i) mark(b, how, ",");
        line(b, how, in + 1);
        if (p) {
            paint(b, how, "1;34");
            quote(b, how, p[i]->k);
            paint(b, how, "0");
            mark(b, how, ":");
            if (how & H_PRETTY) ash_i_putc(b, ' ');
        }
        dump(j, b, p ? p[i]->v : ELEM(v)[i], how, in + 1);
        if (b == &j->c->out) ash_i_more(j->c);
    }
    line(b, how, in);
    mark(b, how, obj ? "}" : "]");
}
static val json(jq *j, val v) {
    j->tmp->n = 0;
    dump(j, j->tmp, v, 0, 0);
    return made(j, j->tmp);
}

ASH_TABLE(char) KINDS[] = "null\0boolean\0boolean\0number\0string\0array\0object";
ASH_NORETURN static void throw_it(jq *j, val v) { /* for try, or for the user */
    j->err = v;
    if (!j->live) j->c->bad = 5, ash_i_die(j->c, "error: %s", plain(j, TEXT(v), v->n));
    ASH_THROW(j->env);
}
/* In fmt: \1 the kind of a and its value, \2 those of b, \3 and \4 the kinds alone, \5 j->word */
ASH_NORETURN static void raise(jq *j, const char *fmt, val a, val b) {
    ash_buf *const m = j->b, *const t = j->tmp;
    for (m->n = 0; *fmt; fmt++) {
        const val v = *fmt & 1 ? a : b;
        if (*fmt == 5) ash_i_puts(m, j->word), m->n -= m->n && IS_DIGIT(m->p[m->n - 1]);
        else if (*fmt > 5) ash_i_putc(m, *fmt);
        else ash_i_puts(m, ash_i_nth(KINDS, v->t));
        if (*fmt > 2) continue;
        t->n = 0;
        dump(j, t, v, H_SHORT, 0);
        ash_i_puts(m, " (");
        if (t->n > 29) {
            for (t->n = v->t == Y_NUM ? 26 : 25; (t->p[t->n] & 0xc0) == 0x80; t->n--) {}
            ash_i_puts(t, ash_i_nth("...\0...\"\0...]\0...}", v->t - Y_NUM));
        }
        ash_i_put(m, ash_i_str(t), t->n);
        ash_i_putc(m, ')');
    }
    throw_it(j, made(j, m));
}
ASH_NORETURN static void refuse(jq *j, const char *why, val v) { raise(j, why, v, v); }

/* ------------------------------------------------------------------ arrays and objects */

static val deeper(jq *j, value *a, val x) { /* a got x */
    if (x->deep >= DEEP) refuse(j, "Exceeds depth limit", x);
    if (x->deep >= a->deep) a->deep = (uint8_t)(x->deep + 1);
    return a;
}
static val push(jq *j, val a, val x) {
    value *const r = extend(j, a, 1, sizeof x, 0);
    ELEM(r)[a->n] = x;
    return deeper(j, r, x);
}

static uint32_t hash_of(val k) { return (uint32_t)ash_i_hash(TEXT(k), k->n); }
#define TABLE(h) ((uint32_t *)(void *)((pair *)DATA(h) + (h)->cap)) /* where a pair is, plus 1; twice as many places as pairs */
#define PAIR_SIZE (sizeof(pair) + 2 * sizeof(uint32_t))
static pair *find(jq *j, val o, val k) {
    const uint32_t hash = hash_of(k), m = 2 * o->u.h->cap - 1;
    uint32_t i = hash, at;
    while (o->n && (at = TABLE(o->u.h)[i++ & m]) != 0) {
        pair *const q = PAIR(o) + at - 1;
        if (q->hash == hash && !bytes(q->k, k)) return at <= o->n ? q : NULL;
        spend(j, 1);
    }
    return NULL;
}
static void enter(hold *h, val k, val v, uint32_t hash) {
    uint32_t *const t = TABLE(h), m = 2 * h->cap - 1, i = hash;
    pair *const q = (pair *)DATA(h) + h->used++;
    q->k = k, q->v = v, q->hash = hash;
    while (t[i & m]) i++;
    t[i & m] = h->used;
}
static hold *copy(jq *j, val o, size_t room) { /* the pairs of o that are not GONE */
    size_t cap = 4;
    uint32_t i;
    hold *h;
    while (cap < room) cap *= 2;
    h = fresh(j, 0, cap, PAIR_SIZE);
    for (i = 0; i < o->n; i++) {
        const pair *const p = PAIR(o) + i;
        if (p->v != GONE) enter(h, p->k, p->v, p->hash);
    }
    spend(j, room);
    return h;
}
/* o with k: v. own: the hold is one of this owner then, and changed in place if it was */
static val put(jq *j, val o, val k, val v, uint32_t own) {
    const pair *const q = find(j, o, k);
    const size_t i = q ? (size_t)(q - PAIR(o)) : 0;
    value *const r = of(j, Y_OBJ, o->n + !q, o->u.h);
    hold *h = o->u.h;
    r->deep = o->deep;
    if ((own ? h->owner != own : q != NULL) || (!q && (h->used != o->n || h->cap == o->n || (o->fixed && j->at != &j->code)))) r->u.h = h = copy(j, o, r->n), h->owner = own;
    if (q) PAIR(r)[i].v = v;
    else enter(h, k, v, hash_of(k));
    return deeper(j, r, v);
}
static val look(jq *j, val o, val k) {
    const pair *const p = o->t == Y_OBJ ? find(j, o, k) : NULL;
    return p ? p->v : NUL;
}

static size_t skip(const char *s, size_t n, size_t many) { /* bytes of that many characters */
    size_t i = 0;
    while (many-- && i < n)
        for (i++; i < n && (s[i] & 0xc0) == 0x80; i++) {}
    return i;
}
static double entire(double d) { /* towards 0 */
    return d < 9e15 && d > -9e15 ? (double)(int64_t)d : d;
}
static size_t bound(jq *j, val k, const char *name, size_t n) { /* a place in n things; "end" or "start" */
    const pair *const p = find(j, k, text(j, name));
    const val x = p ? p->v : k;
    const int end = *name == 'e';
    double d = end && !x->t ? (double)n : 0;
    if (x->t == Y_NUM) d = real(x);
    else if (x->t) refuse(j, "Array/string slice indices must be integers", k);
    if (d < 0) d += (double)n;
    if (!(d > 0)) d = 0;
    if (d > (double)n) return n;
    return (size_t)d + (end && (double)(size_t)d < d);
}
static size_t slice(jq *j, val t, val k, size_t *to) { /* where it begins */
    const size_t n = t->t == Y_STR ? ash_i_utf8_len(TEXT(t), t->n) : t->n, a = bound(j, k, "start", n);
    *to = bound(j, k, "end", n);
    return a < *to ? a : *to;
}
static val keys(jq *j, val v, int sorted) {
    const pair **const p = v->t == Y_OBJ ? pairs(j, v, sorted) : NULL;
    val r = NONE(Y_ARR);
    uint32_t i;
    for (i = 0; i < v->n; i++) r = push(j, r, p ? p[i]->k : num(j, i));
    return r;
}
static double spot(val t, val k) { /* the place in t that a number says */
    const double d = entire(real(k));
    return d < 0 ? d + t->n : d;
}
static void shared(jq *j, val v) { /* nothing in it is changed in place any more. What an update owns is in what it owns, too */
    uint32_t i;
    if (v->t < Y_ARR || !v->u.h->owner) return;
    v->u.h->owner = 0;
    spend(j, v->n);
    for (i = 0; i < v->n; i++) shared(j, v->t == Y_ARR ? ELEM(v)[i] : PAIR(v)[i].v);
}
static val get(jq *j, val t, val k) { /* t[k] */
    const int in = t->t, by = k->t;
    size_t a, b;
    if (by == Y_STR && (in == Y_OBJ || !in)) return look(j, t, k);
    if (by == Y_NUM && (in == Y_ARR || !in)) {
        const double d = spot(t, k);
        return d >= 0 && d < t->n ? ELEM(t)[(size_t)d] : NUL;
    }
    if (by != Y_OBJ || (in && in != Y_ARR && in != Y_STR)) raise(j, "Cannot index \3 with \2", t, k);
    if (!in) return t;
    a = slice(j, t, k, &b);
    spend(j, t->n);
    if (in == Y_STR) return b = skip(TEXT(t), t->n, b), a = skip(TEXT(t), t->n, a), str(j, TEXT(t) + a, b - a);
    for (k = t, t = NONE(Y_ARR); a < b; a++) shared(j, ELEM(k)[a]), t = push(j, t, ELEM(k)[a]);
    return t;
}
static int is_of(val v, uint32_t own) { return v->t > Y_STR && v->u.h->owner == own; }
static val set(jq *j, val t, val k, val v, uint32_t own) { /* t with v at k; GONE is not put where nothing was */
    const int all = is_of(v, own) || is_of(t, own); /* else what is only added needs no owner, and no copy */
    size_t a, b, n = t->n;
    const int by = k->t;
    value *r;
    if (v == GONE && !t->t) return t;
    if (by == Y_STR && (t->t == Y_OBJ || !t->t)) {
        const int there = find(j, t = t->t ? t : NONE(Y_OBJ), k) != NULL;
        return v == GONE && !there ? t : put(j, t, k, v, all || there ? own : 0);
    }
    if (t->t && t->t != Y_ARR) raise(j, "Cannot index \3 with \2", t, k);
    if (by == Y_NUM) {
        const double d = spot(t, k);
        if (v == GONE && !(d >= 0 && d < (double)n)) return t;
        if (!(d >= 0 && d < 536870911)) refuse(j, "Out of bounds array index", k);
        a = (size_t)d, b = a + 1;
    } else {
        if (v != GONE) raise(j, "Cannot update \3 with \2", t, k);
        a = slice(j, t, k, &b);
    }
    r = extend(j, t->t ? t : NONE(Y_ARR), b > n ? b - n : 0, sizeof v, all || a < n ? own : 0);
    while (n < a) ELEM(r)[n++] = NUL;
    while (a < b) ELEM(r)[a++] = v;
    return deeper(j, r, v);
}
/* own: the holds that belong to it are changed in place */
static val set_path(jq *j, val t, val p, uint32_t i, val v, uint32_t own) {
    val x;
    if (i == p->n) return v;
    if (t == GONE) return t;
    if (v == GONE && i + 1 == p->n && t->t && t->t < Y_ARR) refuse(j, "Cannot delete fields from \3", t);
    x = get(j, t, ELEM(p)[i]);
    if (v == GONE && i + 1 < p->n && !x->t) return t;
    return set(j, t, ELEM(p)[i], set_path(j, x, p, i + 1, v, own), own);
}
static val get_path(jq *j, val t, val p) {
    uint32_t i;
    if (p->t != Y_ARR || p->n > WIDE /* slices do not go down */) refuse(j, "Path must be specified as an array", p);
    for (i = 0; i < p->n; i++) t = get(j, t, ELEM(p)[i]);
    return t;
}
static val sweep(jq *j, val v, uint32_t own) { /* less what is GONE, which only what is of own can have */
    value *r;
    uint32_t i, n = 0;
    if (!is_of(v, own)) return v;
    r = of(j, v->t, 0, v->u.h), r->deep = v->deep;
    for (i = 0; i < v->n; i++) {
        val *const at = v->t == Y_ARR ? ELEM(v) + i : &PAIR(v)[i].v, x = sweep(j, *at, own);
        *at = x;
        if (v->t == Y_ARR && x != GONE) ELEM(v)[n++] = x;
    }
    spend(j, v->n);
    if (v->t == Y_ARR) r->u.h->used = n;
    else r->u.h = copy(j, v, v->n);
    r->n = r->u.h->used;
    return r;
}

/* ------------------------------------------------------------------ reading JSON */

static val bad(jq *j, const char *why) { return j->why = why, (val)NULL; }
static uint32_t hex(const char **s, const char *e) { /* four digits; or more than any character */
    uint32_t c = 0;
    int k;
    for (k = 0; k < 4; k++, ++*s) {
        const int x = *s < e ? **s : 0, d = IS_DIGIT(x) ? x - '0' : IS_ALPHA(x) ? (x | 32) - 'a' + 10 : 16;
        if (d > 15) return UINT32_MAX;
        c = c << 4 | (uint32_t)d;
    }
    return c;
}
/* The bytes of a string. What is not UTF-8 becomes U+FFFD. json: with escapes, 2: of a program; NULL then: j->why */
static val string(jq *j, const char *s, size_t n, int json) {
    const char *const e = s + n, *q;
    ash_buf *const b = j->tmp;
    b->n = 0;
    while (s < e) {
        uint32_t c, low;
        for (q = s; q < e && (uint8_t)*q > 31 && (uint8_t)*q < 128 && *q != '\\'; q++) {}
        ash_i_put(b, s, (size_t)(q - s));
        if ((s = q) == e) break;
        c = ash_i_char(&s, e);
        if (json && c == '\\') {
            c = s < e ? (uint8_t)*s++ : 0;
            if ((q = second("\"\"\\\\//b\bf\fn\nr\rt\t", (int)c)) != NULL) {
                c = (uint8_t)*q;
            } else {
                c = c == 'u' ? hex(&s, e) : UINT32_MAX;
                if (c >> 10 == 0xd800 >> 10 && e - s > 5 && *s == '\\' && s[1] == 'u') {
                    s += 2, low = hex(&s, e);
                    if (low >> 10 == 0xdc00 >> 10) c = 0x10000 + ((c & 1023) << 10 | (low & 1023));
                }
                if (c > 0x10ffff || c >> 11 == 0xd800 >> 11) return bad(j, c > 0x10ffff ? "Invalid escape" : "Invalid \\uXXXX\\uXXXX surrogate pair escape");
            }
        } else if (json == 1 && c < 32) {
            return bad(j, "Invalid string: control character");
        }
        ash_i_put_char(b, c < ASH_BAD_CHAR ? c : 0xfffd);
    }
    return made(j, b);
}
static val outside(jq *j, const char *s, size_t n) { return string(j, s, n, 0); }

static int among(const char *set, int c) { return c && strchr(set, c) != NULL; }
ASH_TABLE(char) SPACES[] = " \t\r\n", APART[] = " \t\r\n\",:[]{}";
static int gap(jq *j) { /* what is next behind white space; 0: nothing */
    while (j->p < j->e && among(SPACES, *j->p)) j->p++;
    return j->p < j->e ? *j->p : 0;
}
static val read_value(jq *j, int deep) { /* at j->p; NULL: j->why */
    int c = gap(j);
    const int end = c + 2 /* as in ASCII */, obj = c == '{';
    const char *const s = j->p;
    val v = NONE(obj ? Y_OBJ : Y_ARR), k = v, x;
    if (c == '"') {
        while (++j->p < j->e && *j->p != '"') j->p += *j->p == '\\';
        if (j->p >= j->e) return bad(j, "Unfinished string");
        return string(j, s + 1, (size_t)(j->p++ - s - 1), 1);
    }
    if (c != '[' && !obj) {
        while (j->p < j->e && !among(APART, *j->p)) j->p++;
        c = ash_i_index("null\0false\0true\0", s, (size_t)(j->p - s));
        x = c < 0 ? number(j, s, (size_t)(j->p - s), 0) : NONE(c);
        return x ? x : bad(j, j->p > s ? "Invalid numeric literal" : "Expected JSON value");
    }
    if (deep >= DEEP) return bad(j, "Exceeds depth limit");
    j->p++;
    if (gap(j) == end) return j->p++, v;
    for (;;) {
        if (obj) {
            if (!(k = read_value(j, deep + 1))) return k;
            if (gap(j) != ':' || k->t != Y_STR) return bad(j, "Objects must consist of key:value pairs");
            j->p++;
        }
        if (!(x = read_value(j, deep + 1))) return x;
        v = obj ? put(j, v, k, x, 0) : push(j, v, x);
        c = gap(j);
        if (c != end && c != ',') return bad(j, "Expected separator between values");
        j->p++;
        if (c == end) return v;
    }
}
static val parse(jq *j, const char *s, size_t n) { /* all of a text, which is one value */
    val v;
    j->p = s, j->e = s + n;
    v = read_value(j, 0);
    return v && gap(j) ? bad(j, "Unexpected extra JSON values") : v;
}

/* ------------------------------------------------------------------ the program */

enum { /* a node of the program; and a cell: what to do with a result of a part of one, or with none (a fork) */
    Q_ID, Q_CONST, Q_EMPTY, Q_PIPE, Q_COMMA, Q_INDEX, Q_EACH, Q_NATIVE, Q_BIND, Q_VAR, Q_PARAM, Q_CALL, Q_ARG, Q_IF, Q_ALT, Q_ARRAY,
    Q_OBJECT, Q_ENTRY, Q_TRY, Q_REDUCE, Q_FOREACH, Q_PATH, Q_LIMIT, Q_UPDATE, Q_OF, Q_FROM, Q_STEP, Q_CAUGHT, Q_ONE, Q_NEW,
    Q_BACK, /* cells from here on go on with the v and p they have */
    Q_KEY = Q_BACK, Q_ARG1, Q_ARG2, Q_AS, Q_TEST, Q_NAME, Q_VALUE, Q_FIRST
};
typedef struct node {
    int op, i; /* i: a native, how far out a variable is, or: errors are nothing (Q_INDEX, Q_EACH) */
    const struct node *a, *b, *c, *d;
    val v;
    const struct def *f;
} node;
typedef struct def { /* of the program, or of LIB */
    struct def *next;
    const char *s;
    size_t n;
    int args, at;
    const node *body;
} def;
typedef struct name { /* what is known at a place */
    struct name *up;
    const char *s;
    size_t n;
    int args, at; /* args: or IS_VAR; at: which variable it is, from the outside */
    const def *f; /* NULL: a parameter without $ */
} name;
enum { IS_VAR = -1 };

/* What is written in C: the name, with the number of arguments; and the type of the input, 5: a string as the argument */
#define NATIVES(X) \
    X(LENGTH, "length0", " ") X(BYTES, "utf8bytelength0", "4") X(KEYS, "keys0", " ") X(KEYS_UNSORTED, "keys_unsorted0", " ") X(HAS, "has1", " ") \
    X(CONTAINS, "contains1", " ") X(TYPE, "type0", " ") X(SORT, "_sort1", " ") X(GROUP, "_group1", " ") X(SPLIT, "split1", "5") \
    X(STARTS, "startswith1", "5") X(ENDS, "endswith1", "5") \
    X(DOWN, "ascii_downcase0", "4") X(UP, "ascii_upcase0", "4") X(TONUMBER, "tonumber0", " ") X(TOSTRING, "tostring0", " ") X(TOJSON, "tojson0", " ") \
    X(FROMJSON, "fromjson0", "4") X(FLOOR, "floor0", "3") X(CEIL, "ceil0", "3") X(ROUND, "round0", "3") \
    X(GETPATH, "getpath1", " ") X(ERROR, "error1", " ") X(INPUT, "input0", " ") X(TEST, "test1", "5") X(TEST2, "test2", "5")
#define AS_ENUM(id, s, t) F_##id,
#define AS_TEXT(id, s, t) s "\0"
#define AS_TYPE(id, s, t) t
enum { NATIVES(AS_ENUM) F_FORMAT, F_OP /* those in OPS follow */ };
ASH_TABLE(char) NAMES[] = NATIVES(AS_TEXT), TYPES[] = NATIVES(AS_TYPE) " ";

/* and in its own language, where names with _ are known that a program does not know: the name with the number of arguments, then what follows it behind def; no text of C99 is longer than 4095 bytes */
ASH_TABLE(char) LIB[] =
    "map1\0(f):[.[]|f];\0" "select1\0(f):if f then . else empty end;\0" "values0\0:select(.!=null);\0" "not0\0:if . then false else true end;\0"
    "recurse0\0:recurse(.[]?);\0" "recurse1\0(f):def r:.,(f|r);r;\0" "error0\0:error(.);\0" "env0\0:$ENV;\0"
    "add0\0:add(.[]);\0" "add1\0(f):reduce f as $x(null;.+$x);\0"
    "join1\0($x):reduce .[]as $i(null;(if . then .+$x else\"\"end)+($i|if type|.==\"number\"or.==\"boolean\"then tojson else . end))//\"\";\0"
    "flatten0\0:flatten(99);\0"
    "flatten1\0($n):reduce .[]as $x([];.+if($x|type)==\"array\"and $n!=0 then $x|flatten($n-1)else[$x]end);\0"
    "reverse0\0:[.[length-1-range(length)]];\0" "scalars0\0:select(type|.!=\"array\"and.!=\"object\");\0"
    "paths0\0:paths(1);\0" "paths1\0(f):path(..|select(f))|select(.[0]);\0" "del1\0(f):f|=empty;\0"
    "to_entries0\0:[keys_unsorted[]as $k|{key:$k,value:.[$k]}];\0" "with_entries1\0(f):to_entries|map(f)|from_entries;\0"
    "from_entries0\0:reduce .[]as $x({};.+{($x|.key//.name//.Name//.Key):($x|if has(\"value\")then .value else .Value end)});\0"
    "map_values1\0(f):.[]|=f;\0" "in1\0(o):. as $x|o|has($x);\0"
    "sort0\0:_sort(.);\0" "sort_by1\0(f):_sort(map([f]));\0" "group_by1\0(f):_group(map([f]));\0" "unique_by1\0(f):[group_by(f)[]|.[0]];\0"
    "min_by1\0(f):sort_by(f)|.[0];\0" "max_by1\0(f):sort_by(f)|last;\0" "min0\0:sort|.[0];\0" "max0\0:sort|last;\0" "unique0\0:[_group(.)[]|.[0]];\0"
    "any0\0:any(.);\0" "any1\0(f):[first(.[]|f|select(.))]!=[];\0" "all0\0:all(.);\0" "all1\0(f):any(f|not)|not;\0"
    "first0\0:.[0];\0" "last0\0:.[-1];\0" "first1\0(f):limit(1;f);\0" "last1\0(f):reduce f as $x([];[$x])|.[];\0"
    "limit2\0($n;f):if $n>0 then _limit(f;$n)elif $n==0 then empty else error(\"limit doesn't support negative count\")end;\0"
    "range1\0($n):range(0;$n);\0" "range2\0($a;$b):def r:if $b-.>0 then .,(.+1|r)else empty end;$a|r;\0"
    "inputs0\0:def r:input|.,r;try r catch if .==\"break\"then empty else error end;\0"
    "ltrimstr1\0($x):if startswith($x)then .[$x|length:]else . end;\0" "rtrimstr1\0($x):if endswith($x)then .[:length-($x|length)]else . end;\0"
    "index1\0($x):if type==\"array\"then . as $a|([$x]|flatten(1))as $y|first(range(length)|select($a[.:.+($y|length)]==$y))//null "
    "elif .==null then . else(split($x)|select(.[1])|.[0]|length)//null end;\0"
    "_op3\0(p;v;g):v as $v|p|=([.,$v]|g);\0"; /* p op= v */

typedef struct prog { /* a text that is parsed */
    jq *j;
    const char *text, *s, *t; /* how far it is read, the token (without the $, . or @ in front of a name) */
    size_t n;                 /* of the token */
    int k, at, deep, wide, lib; /* the kind of the token; how many variables there are; levels; it is of LIB */
    name *names;
} prog;
/* a token: a character, or */
enum { K_NUM = 256, K_FIELD, K_VAR, K_FORMAT, K_OPS };
ASH_TABLE(char) OPS[] = "//=\0==\0!=\0<=\0>=\0//\0|=\0+=\0-=\0*=\0/=\0%=\0..\0|\0,\0=\0<\0>\0+\0-\0*\0/\0%\0";
ASH_TABLE(char) WORDS[] = "and\0or\0def\0if\0then\0elif\0else\0end\0as\0reduce\0foreach\0try\0catch\0label\0import\0include\0__loc__\0";
enum { K_ALT = K_OPS + 5, K_UPDATE, K_PLUS_IS, K_DOTS = K_OPS + 12, K_PIPE, K_COMMA, K_IS, K_PLUS = K_IS + 3, K_MINUS, K_AND = K_MINUS + 4, K_OR, K_DEF, K_IF,
       K_THEN, K_ELIF, K_ELSE, K_END, K_AS, K_REDUCE, K_FOREACH, K_TRY, K_CATCH, K_NAME = K_CATCH + 5 };

ASH_NORETURN static void wrong(prog *p, const char *fmt, int n) { /* fmt: about the token, and n */
    ash_call *const c = p->j->c;
    const char *s;
    int row = 1;
    for (s = p->text; s < p->t; s++) row += *s == '\n';
    c->bad = 3;
    ash_i_die(c, "error: %s at <top-level>, line %d\njq: 1 compile error", ash_i_xfmt(c, fmt, ash_i_xdup(c, p->t, p->n), n), row);
}
static void deeper_in(prog *p) {
    if (++p->wide > WIDE || p->deep > DEEP) wrong(p, "Exceeds depth limit", 0);
}
static void next(prog *p) {
    ASH_TABLE(char) SIGNS[] = ".$@";
    const char *s = p->s, *q;
    int i = K_OPS;
    while (IS_SPACE(*s) || *s == '#') s += *s == '#' ? strcspn(s, "\n") : 1;
    p->t = s;
    q = *s && IS_NAME1(s[1]) ? strchr(SIGNS, *s) : NULL;
    if (IS_DIGIT(*s) || (*s == '.' && IS_DIGIT(s[1]))) {
        while (IS_DIGIT(*s) || *s == '.' || ((*s | 32) == 'e' && !IS_ALPHA(s[1])) || (among("+-", *s) && (s[-1] | 32) == 'e')) s++;
        i = K_NUM;
    } else if (q || IS_NAME1(*s)) {
        if (q) p->t = ++s;
        while (IS_NAME(*s)) s++;
        i = ash_i_index(WORDS, p->t, (size_t)(s - p->t));
        i = q ? K_FIELD + (int)(q - SIGNS) : i < 0 ? K_NAME : K_AND + i;
    } else {
        for (q = OPS; *q && strncmp(s, q, strlen(q)); q = strchr(q, 0) + 1) i++;
        if (!*q) i = (uint8_t)*s;
        s += *q ? strlen(q) : *s != 0;
    }
    spend(p->j, (size_t)(s - p->s) + 64);
    p->k = i, p->s = s, p->n = (size_t)(s - p->t);
}
static void expect(prog *p, int k) {
    if (p->k != k) wrong(p, "syntax error, unexpected '%s'", 0);
}
static void need(prog *p, int k) { expect(p, k), next(p); }
static node *mk(prog *p, int op, const node *a, const node *b) {
    node *const n = (node *)take(p->j, sizeof *n);
    n->op = op, n->a = a, n->b = b;
    return n;
}
static node *constant(prog *p, val v) {
    node *const n = mk(p, Q_CONST, NULL, NULL);
    n->v = v;
    return n;
}
static node *token(prog *p) { /* its text */
    node *const n = constant(p, str(p->j, p->t, p->n));
    next(p);
    return n;
}
static node *with(node *n, int i) { return n->i = i, n; }
static node *calls(prog *p, int f, const node *a, const node *b) { return with(mk(p, Q_NATIVE, a, b), f); }
static node *of_var(prog *p, int op, int at) { return with(mk(p, op, NULL, NULL), p->at - 1 - at); }
static name *known(prog *p, int args, int at) { /* the token is the name of something */
    name *const x = (name *)take(p->j, sizeof *x);
    x->up = p->names, x->s = p->t, x->n = p->n, x->args = args, x->at = at;
    return p->names = x;
}
static int named(const char *s, size_t n, const char *t, size_t m) { return n == m && !memcmp(s, t, n); }
static const name *whose(const prog *p, const char *s, size_t n, int args) {
    const name *x = p->names;
    for (; x && (x->args != args || !named(x->s, x->n, s, n)); x = x->up) spend(p->j, 8);
    return x;
}

static node *expr(prog *p, int min);
static node *term(prog *p);

static const def *define(prog *p, int lib) { /* the token is its name */
    def *const f = (def *)take(p->j, sizeof *f);
    name *const names = p->names, *const x = known(p, IS_VAR - 1, p->at);
    const node **hole = &f->body;
    const char *from;
    int i = p->at;
    expect(p, K_NAME);
    f->s = p->t, f->n = p->n, f->at = i, x->f = f;
    from = p->s;
    next(p);
    if (p->k == '(') {
        do {
            next(p);
            if (p->k != K_VAR) expect(p, K_NAME);
            known(p, 0, p->at++), f->args++;
            next(p);
        } while (p->k == ';');
        expect(p, ')');
        p->s = from, next(p);
        do { /* again: $x is x as $x */
            next(p);
            if (p->k == K_VAR) {
                node *const b = mk(p, Q_BIND, of_var(p, Q_PARAM, i), NULL);
                known(p, IS_VAR, p->at++);
                *hole = b, hole = &b->b;
            }
            next(p), i++;
        } while (p->k == ';');
        next(p);
    }
    x->args = f->args;
    if (lib) f->next = p->j->defs, p->j->defs = f;
    need(p, ':');
    *hole = expr(p, 1);
    need(p, ';');
    p->names = lib ? names : x, p->at = f->at;
    return f;
}
static int listed(jq *j, const char *list, const char *s, size_t n, int args) {
    j->tmp->n = 0;
    ash_i_put(j->tmp, s, n), ash_i_putc(j->tmp, '0' + args);
    check(j, j->tmp);
    return ash_i_index(list, ash_i_str(j->tmp), n + 1);
}
static const def *library(jq *j, const char *s, size_t n, int args) {
    const int i = listed(j, LIB, s, n, args);
    const char *const l = ash_i_nth(LIB, i);
    const def *f = j->defs;
    prog p;
    if (i < 0) return NULL;
    while (f && f->s != l) f = f->next;
    if (f) return f;
    memset(&p, 0, sizeof p);
    p.lib = 1, p.j = j, p.text = p.t = l, p.n = n, p.k = K_NAME, p.s = ash_i_nth(LIB, i + 1);
    return define(&p, 1);
}
static node *to_def(prog *p, const def *f, const node *args) {
    node *const n = of_var(p, Q_CALL, f->at - 1);
    n->f = f, n->a = args;
    return n;
}
static node *call(prog *p) { /* a name, and what may be in ( ) */
    prog at = *p;
    const node *first = NULL, *second = NULL, **tail = &first;
    const name *x;
    const def *f;
    node *r;
    int args = 0, k;
    next(p);
    if (p->k == '(') {
        do {
            next(p);
            r = mk(p, Q_ARG, expr(p, 1), NULL);
            *tail = r, tail = &r->b, args++;
        } while (p->k == ';');
        need(p, ')');
    }
    if ((x = whose(p, at.t, at.n, args)) != NULL) return x->f ? to_def(p, x->f, first) : of_var(p, Q_PARAM, x->at);
    if (*at.t == '_' && !p->lib) wrong(&at, "%s/%d is not defined", args); /* what is C takes the word of LIB for its arguments */
    if ((f = library(p->j, at.t, at.n, args)) != NULL) return to_def(p, f, first);
    if (args > 1) second = first->b->a;
    if (args) first = first->a;
    if ((k = listed(p->j, "null0\0false0\0true0\0empty0\0path1\0_limit2\0", at.t, at.n, args)) >= 0)
        return k < 3 ? constant(p, NONE(k)) : mk(p, k == 3 ? Q_EMPTY : k == 4 ? Q_PATH : Q_LIMIT, first, second);
    if ((k = listed(p->j, NAMES, at.t, at.n, args)) < 0) wrong(&at, "%s/%d is not defined", args);
    return calls(p, k, first, second);
}
static node *variable(prog *p) {
    jq *const j = p->j;
    const name *const x = whose(p, p->t, p->n, IS_VAR);
    const pair *const g = x ? NULL : find(j, j->named, str(j, p->t, p->n));
    val o = g ? g->v : NONE(Y_OBJ);
    if (!x && !g) {
        char **v = ash_i_environ(j->c->sh);
        if (!named(p->t, p->n, "ENV", 3)) wrong(p, "$%s is not defined", 0);
        if (!v) ash_i_xoom(j->c);
        for (; *v; v++) {
            const char *const q = strchr(*v, '=');
            if (q) o = put(j, o, outside(j, *v, (size_t)(q - *v)), outside(j, q + 1, strlen(q + 1)), 0);
        }
    }
    next(p);
    return x ? of_var(p, Q_VAR, x->at) : constant(p, o);
}
static node *string_of(prog *p) {
    const char *s, *q;
    node *a = NULL, *b;
    expect(p, '"');
    deeper_in(p);
    for (;;) {
        for (s = q = p->s; *q && *q != '"' && !(*q == '\\' && q[1] == '('); q++) q += *q == '\\' && q[1];
        if (!*q) expect(p, 0);
        if (q > s || (!a && *q == '"')) {
            const val v = string(p->j, s, (size_t)(q - s), 2);
            if (!v) wrong(p, p->j->why, 0);
            b = constant(p, v);
            a = a ? calls(p, F_OP + K_PLUS - K_OPS, a, b) : b;
        }
        p->s = q + 1;
        if (*q == '"') break;
        p->s++;
        next(p);
        b = mk(p, Q_PIPE, expr(p, 1), calls(p, F_TOSTRING, NULL, NULL));
        expect(p, ')');
        a = a ? calls(p, F_OP + K_PLUS - K_OPS, a, b) : b;
    }
    p->wide--;
    next(p);
    return a;
}
static node *index_of(prog *p, const node *a, const node *k) { return mk(p, Q_INDEX, a, k); }
static node *entry(prog *p, const node *k, const node *v, const node *more) {
    node *const n = mk(p, Q_ENTRY, k, v);
    n->c = more;
    return n;
}
static node *bracket(prog *p, const node *a) { /* behind [ */
    const node *k = constant(p, NUL), *to = k;
    if (p->k == ']') return next(p), mk(p, Q_PIPE, a, mk(p, Q_EACH, NULL, NULL));
    if (p->k != ':') k = expr(p, 1);
    if (p->k == ':') {
        next(p);
        if (p->k != ']') to = expr(p, 1);
        k = mk(p, Q_OBJECT, entry(p, constant(p, text(p->j, "start")), k, entry(p, constant(p, text(p->j, "end")), to, NULL)), NULL);
    }
    need(p, ']');
    return index_of(p, a, k);
}
static node *object(prog *p) { /* behind { */
    const node *first = NULL, **tail = &first;
    while (p->k != '}') {
        const prog at = *p;
        node *const k = p->k == K_VAR || p->k >= K_AND ? token(p) : p->k == '(' ? term(p) : string_of(p), *v;
        if (at.k == K_VAR) {
            *p = at;
            v = variable(p);
        } else if (p->k == ':') {
            next(p);
            for (v = expr(p, 3); p->k == K_PIPE; v = mk(p, Q_PIPE, v, expr(p, 3))) next(p);
        } else {
            if (at.k == '(') expect(p, ':');
            v = index_of(p, mk(p, Q_ID, NULL, NULL), k);
        }
        v = entry(p, k, v, NULL);
        *tail = v, tail = &v->c;
        if (p->k != '}') need(p, K_COMMA);
    }
    next(p);
    return mk(p, Q_OBJECT, first, NULL);
}
static node *bound_in(prog *p, node *r) { /* r gets what is in front of `as`, or behind reduce, the token is `as`: $x is known from here on */
    need(p, K_AS);
    expect(p, K_VAR);
    known(p, IS_VAR, p->at++);
    next(p);
    return r;
}
static node *loop(prog *p) { /* reduce, foreach */
    node *const r = mk(p, p->k == K_REDUCE ? Q_REDUCE : Q_FOREACH, NULL, NULL);
    name *const names = p->names, *inner;
    next(p);
    r->a = term(p);
    bound_in(p, r);
    need(p, '(');
    inner = p->names, p->names = names, p->at--;
    r->b = expr(p, 1);
    need(p, ';');
    p->names = inner, p->at++;
    r->c = expr(p, 1);
    if (r->op == Q_FOREACH && p->k == ';') next(p), r->d = expr(p, 1);
    p->names = names, p->at--;
    need(p, ')');
    return r;
}
static node *term(prog *p) {
    node *a = NULL, *b;
    const node **hole;
    const int k = p->k;
    int fresh = 0;
    p->deep++;
    deeper_in(p);
    switch (k) {
    case '(':
        next(p);
        a = expr(p, 1);
        need(p, ')');
        break;
    case '[':
        next(p);
        a = p->k == ']' ? constant(p, NONE(Y_ARR)) : mk(p, Q_ARRAY, expr(p, 1), NULL);
        need(p, ']');
        break;
    case '{': next(p), a = object(p); break;
    case '"': a = string_of(p); break;
    case K_NUM:
        if (!(a = constant(p, number(p->j, p->t, p->n, 1)))->v) expect(p, 0);
        next(p);
        break;
    case K_DOTS: next(p), a = to_def(p, library(p->j, "recurse", 7, 0), NULL); break;
    case K_FORMAT: a = calls(p, F_FORMAT, token(p), NULL); break;
    case '.': next(p); /* FALLTHROUGH */
    case K_FIELD:
        a = mk(p, Q_ID, NULL, NULL);
        if (p->k == '"') a = index_of(p, a, string_of(p)), fresh = 1;
        break;
    case K_VAR: a = variable(p); break;
    case K_IF:
        for (hole = NULL; !hole || p->k == K_ELIF; hole = &b->c) {
            next(p);
            b = mk(p, Q_IF, expr(p, 1), NULL);
            need(p, K_THEN);
            b->b = expr(p, 1);
            if (hole) *hole = b;
            else a = b;
        }
        if (p->k == K_ELSE) next(p), *hole = expr(p, 1);
        need(p, K_END);
        break;
    case K_TRY:
        next(p);
        a = mk(p, Q_TRY, term(p), NULL);
        if (p->k == K_CATCH) next(p), a->b = term(p);
        break;
    case K_REDUCE: case K_FOREACH: a = loop(p); break;
    default:
        expect(p, K_NAME);
        a = call(p);
    }
    for (;; fresh = 1) {
        if (p->k == K_FIELD) {
            a = index_of(p, a, token(p));
        } else if (p->k == '.') {
            next(p);
            if (p->k != '[') a = index_of(p, a, string_of(p));
        } else if (p->k == '[') {
            next(p);
            a = bracket(p, a);
        } else if (p->k == '?') {
            next(p);
            b = a->op == Q_PIPE ? (node *)(uintptr_t)a->b : a; /* .[]? .a? do not try what is in front of them */
            if (fresh && (b->op == Q_INDEX || b->op == Q_EACH) && !b->i) b->i = 1;
            else a = mk(p, Q_TRY, a, NULL);
        } else {
            break;
        }
    }
    p->deep--, p->wide--;
    return a;
}
static node *operand(prog *p) {
    name *const names = p->names;
    const int at = p->at;
    node *a;
    deeper_in(p);
    if (p->k == K_MINUS) {
        next(p), p->deep++;
        if (p->k == K_NUM && p->t[-1] == '-') p->t--, p->n++, a = operand(p);
        else a = calls(p, F_OP + K_MINUS - K_OPS, constant(p, num(p->j, 0)), operand(p));
        p->deep--;
    } else if (p->k == K_DEF) {
        while (p->k == K_DEF) next(p), define(p, 0);
        a = expr(p, 1);
    } else {
        a = term(p);
        if (p->k == K_AS) {
            a = bound_in(p, mk(p, Q_BIND, a, NULL));
            need(p, K_PIPE);
            a->b = expr(p, 1);
        }
    }
    p->names = names, p->at = at, p->wide--;
    return a;
}
static node *expr(prog *p, int min) { /* operators that bind as tight as min */
    ASH_TABLE(char) LEVEL[] = "\4\7\7\7\7\3\4\4\4\4\4\4\0\1\2\4\7\7\x8\x8\x9\x9\x9\6\5", OP[] = {0, Q_PIPE, Q_COMMA, Q_ALT, Q_UPDATE};
    node *a = operand(p), *last = NULL; /* last: the last // of a // b // c, which is a // (b // c) */
    for (;;) {
        const int k = p->k, q = k >= K_OPS && k <= K_OR ? LEVEL[k - K_OPS] : 0;
        const node *b;
        if (q < min || !q) return a;
        next(p);
        b = expr(p, q + 1);
        if (last && k == K_ALT) {
            node *const t = mk(p, Q_ALT, last->b, b);
            last->b = t, last = t;
        } else if (k >= K_AND) {
            const node *const yes = constant(p, truth(1)), *const no = constant(p, truth(0));
            node *const t = mk(p, Q_IF, b, yes);
            t->c = no;
            a = mk(p, Q_IF, a, k == K_AND ? t : yes), a->c = k == K_AND ? no : t;
        } else if (q > 6) {
            a = calls(p, F_OP + k - K_OPS, a, b);
        } else if (q < 4 || k == K_UPDATE) {
            a = mk(p, OP[q], a, b);
            if (k == K_ALT) last = a;
        } else { /* what there is and the new value are in an array */
            node *const id = mk(p, Q_ID, NULL, NULL), *const y = index_of(p, id, constant(p, num(p->j, 1)));
            node *x = index_of(p, id, constant(p, num(p->j, 0)));
            x = k == K_IS ? y : k == K_OPS ? mk(p, Q_ALT, x, y) : calls(p, F_OP + k + K_PLUS - K_PLUS_IS - K_OPS, x, y);
            a = to_def(p, library(p->j, "_op", 3, 3), mk(p, Q_ARG, a, mk(p, Q_ARG, b, mk(p, Q_ARG, x, NULL))));
        }
    }
}
static const node *program(jq *j, const char *s) {
    prog p;
    const node *a;
    memset(&p, 0, sizeof p);
    p.j = j, p.text = p.s = s;
    next(&p);
    a = expr(&p, 1);
    expect(&p, 0);
    return a;
}

/* ------------------------------------------------------------------ built-in functions */

static const char *seek(jq *j, const char *s, const char *e, val by) { /* the next place of by, or NULL */
    const char *q = s;
    for (; by->n <= (size_t)(e - q) && (q = (const char *)memchr(q, *TEXT(by), (size_t)(e - q) - by->n + 1)) != NULL; q++) {
        spend(j, (size_t)(q - s) + 8), s = q;
        if (!memcmp(q, TEXT(by), by->n)) return q;
    }
    spend(j, (size_t)(e - s));
    return NULL;
}
static val split(jq *j, val v, val by) {
    const char *s = TEXT(v), *const e = s + v->n, *q;
    val r = NONE(Y_ARR);
    while (v->n) {
        q = by->n ? seek(j, s, e, by) : s + skip(s, (size_t)(e - s), 1);
        r = push(j, r, str(j, s, (size_t)((q ? q : e) - s)));
        if (!q || (!by->n && q == e)) break;
        s = q + by->n;
    }
    return r;
}
static val merge(jq *j, val a, val b, int deep) { /* objects */
    uint32_t i;
    for (i = 0; i < b->n; i++) {
        const pair *const p = PAIR(b) + i;
        const val x = look(j, a, p->k);
        a = put(j, a, p->k, deep && x->t == Y_OBJ && p->v->t == Y_OBJ ? merge(j, x, p->v, 1) : p->v, 0);
    }
    return a;
}
static int64_t whole(double d) { return d >= 9223372036854775807.0 ? INT64_MAX : d > -9223372036854775807.0 ? (int64_t)d : INT64_MIN; }
static val arith(jq *j, int f, val a, val b) { /* f: 0 + 1 - 2 * 3 / 4 % */
    const int two = a->t == b->t ? a->t : -1;
    uint32_t i, k;
    if (two == Y_NUM) {
        const double x = real(a), y = real(b);
        const int64_t w = whole(y);
        if (f < 2) return num(j, f ? x - y : x + y);
        if (f == 2) return num(j, x * y);
        if (f == 3 && y != 0) return num(j, x / y);
        if (f == 4 && w) return num(j, w == -1 ? 0 : (double)(whole(x) % w));
    } else if (!f) {
        if (!a->t || (two > Y_NUM && !a->n)) return b;
        if (!b->t || (two > Y_NUM && !b->n)) return a;
        if (two == Y_OBJ) return merge(j, a, b, 0);
        if (two >= Y_STR) {
            const size_t each = two == Y_STR ? 1 : sizeof a;
            value *const r = extend(j, a, b->n, each, 0);
            memcpy(TEXT(r) + a->n * each, TEXT(b), b->n * each);
            if (b->deep > r->deep) r->deep = b->deep;
            return spend(j, b->n), r;
        }
    } else if (f == 1 && two == Y_ARR) {
        val r = NONE(Y_ARR);
        for (i = 0; i < a->n; i++) {
            for (k = 0; k < b->n && cmp(j, ELEM(a)[i], ELEM(b)[k]); k++) {}
            if (k == b->n) r = push(j, r, ELEM(a)[i]);
        }
        return r;
    } else if (f == 2 && two == Y_OBJ) {
        return merge(j, a, b, 1);
    } else if (f == 3 && two == Y_STR) {
        return split(j, a, b);
    }
    j->word = ash_i_nth("added\0subtracted\0multiplied\0divided\0divided (remainder)", f);
    raise(j, two == Y_NUM ? "\1 and \2 cannot be \5 because the divisor is zero" : "\1 and \2 cannot be \5", a, b);
}
static int by_value(jq *j, const void *a, const void *b) { return cmp(j, *(const val *)a, *(const val *)b); } /* stands for its place in k */
static val by_order(jq *j, int group, val v, val k) { /* sorts v by the keys k */
    const val *from = NULL, **p;
    val r = NONE(Y_ARR), g = r;
    uint32_t i;
    if (v->t != Y_ARR || k->t != Y_ARR || k->n != v->n) refuse(j, "\1 cannot be sorted, as it is not an array", v);
    p = (const val **)take(j, ((size_t)k->n + 1) * sizeof *p);
    for (i = 0; i < k->n; i++) p[i] = ELEM(k) + i;
    sort(j, (const void **)p, k->n, by_value);
    for (i = 0; i < k->n; from = p[i++]) {
        if (group && from && cmp(j, *from, *p[i])) r = push(j, r, g), g = NONE(Y_ARR);
        g = push(j, g, ELEM(v)[p[i] - ELEM(k)]);
    }
    return !group ? g : i ? push(j, r, g) : r;
}
static int contains(jq *j, val a, val b) {
    uint32_t i, k;
    if (a->t != b->t || a->t < Y_STR) return !cmp(j, a, b);
    if (a->t == Y_STR) return !b->n || seek(j, TEXT(a), TEXT(a) + a->n, b) != NULL;
    for (i = 0; i < b->n; i++) {
        if (a->t == Y_OBJ) {
            const pair *const q = find(j, a, PAIR(b)[i].k);
            if (!q || !contains(j, q->v, PAIR(b)[i].v)) return 0;
        } else {
            for (k = 0; k < a->n && !contains(j, ELEM(a)[k], ELEM(b)[i]); k++) {}
            if (k == a->n) return 0;
        }
    }
    return 1;
}

static val format(jq *j, val v, val name) { /* @name */
    enum { TEXT_, JSON_, URI, BASE64, HTML, CSV, TSV, SH };
    ASH_TABLE(char) FORMATS[] = "text\0json\0uri\0base64\0html\0csv\0tsv\0sh\0",
                      A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    /* what stands for a character */
    ASH_TABLE(char) FOR[] = "<&lt;\0>&gt;\0&&amp;\0'&apos;\0\"&quot;\0\0" "\"\"\"\0\0" "\t\\t\0\n\\n\0\r\\r\0\\\\\\\0\0" "''\\''\0";
    const int f = ash_i_index(FORMATS, TEXT(name), name->n), c = f == CSV ? '"' : f == SH ? '\'' : 0;
    ash_buf *const b = j->b;
    const char *map = FOR, *q;
    uint32_t i, k, n, x = 0;
    if (f < 0) refuse(j, "\1 is not a valid format", name);
    if (f == JSON_ || (v->t != Y_STR && f < CSV)) v = json(j, v);
    if (f <= JSON_) return v;
    if (v->t != Y_ARR && (f == CSV || f == TSV)) refuse(j, "\1 cannot be formatted as a row", v);
    if (v->t != Y_ARR) v = push(j, NONE(Y_ARR), v);
    for (i = HTML; (int)i < f; i++, map++)
        while (*map) map = strchr(map, 0) + 1;
    for (b->n = 0, i = 0; i < v->n; i++) {
        const val e = ELEM(v)[i];
        if (i) ash_i_putc(b, ",\t "[f - CSV]);
        if (e->t > Y_STR) refuse(j, "\1 cannot be formatted as a row", e);
        if (e->t != Y_STR) {
            if (e->t || f == SH) dump(j, b, e, 0, 0);
            continue;
        }
        if (c) ash_i_putc(b, c);
        for (k = 0; k < e->n; k++) {
            const int h = (uint8_t)TEXT(e)[k];
            if (f == URI) {
                const char *const hex = "0123456789ABCDEF";
                if (IS_ALNUM(h) || among("-._~", h)) ash_i_putc(b, h);
                else ash_i_fmt(b, "%%%c%c", hex[h >> 4], hex[h & 15]);
            } else if (f == BASE64) {
                x = x << 8 | (uint32_t)h;
                if (k % 3 < 2 && k + 1 < e->n) continue;
                for (x <<= 8 * (2 - k % 3), n = 0; n < 4; n++) ash_i_putc(b, n > k % 3 + 1 ? '=' : A[x >> (18 - 6 * n) & 63]);
            } else {
                for (q = map; *q && *q != h; q = strchr(q, 0) + 1) {}
                if (*q) ash_i_puts(b, q + 1);
                else ash_i_putc(b, h);
            }
        }
        if (c) ash_i_putc(b, c);
    }
    return made(j, b);
}
static const char *translate(ash_buf *b, const char *s, const char *e) { /* to what the engine knows; NULL, or what it cannot do */
    const char *q, *const unknown = "unsupported \\ or (?";
    while (s < e) {
        const char c = *s++;
        if (c == '\\' && s < e) {
            const char k = *s++;
            if (among("dDsSwW", k)) ash_i_fmt(b, "[\\%c]", k);
            else if ((q = second("n\nt\tr\r", k)) != NULL) ash_i_putc(b, *q);
            else if (IS_ALNUM(k) && !(q = second("bbBBA`z'Z'", k))) return unknown;
            else ash_i_fmt(b, "\\%c", IS_ALNUM(k) ? *q : k);
            continue;
        }
        if (c == '.') ash_i_puts(b, "[^\n]");
        else ash_i_putc(b, c);
        if (c == '[') { /* as it is */
            q = s;
            if (ash_i_bracket(&s, e, 'a', M_RUST | M_ESC) < 0) s = e;
            ash_i_put(b, q, (size_t)(s - q));
        }
        if (c == '(' && *s == '?') {
            if (*++s != ':') return unknown;
            s++;
        }
    }
    return NULL;
}
static val test(jq *j, val v, val re, val flags) {
    const char *why = flags->t == Y_STR ? plain(j, TEXT(flags), flags->n) : "";
    const int icase = strchr(why, 'i') ? RE_ICASE : 0;
    int k;
    if ((flags->t && flags->t != Y_STR) || strspn(why, "gins") != flags->n) refuse(j, "\1 is not a valid modifier string", flags);
    if (!j->re || !re->fixed || re->u.h != j->pat || icase != j->icase) { /* only what is of the program stays where it is */
        ash_i_re_free(j->re);
        j->re = NULL, j->b->n = 0, j->pat = re->u.h, j->icase = icase;
        why = plain(j, TEXT(re), re->n), why = translate(j->b, why, why + re->n);
        check(j, j->b);
        if (!why) j->re = ash_i_re_new(ash_i_str(j->b), j->b->n, RE_ERE | RE_RUST | RE_ESC | RE_NOSUB | icase, &why);
        if (!j->re) refuse(j, "Regex failure: \1", text(j, why));
    }
    k = ash_i_re_exec(j->re, TEXT(v), v->n, 0, NULL);
    if (ash_i_tick(j->c->sh, ash_i_re_cost(j->re))) ash_i_quit(j->c, 1);
    if (k < 0) ash_i_xoom(j->c);
    return truth(k);
}
static val input(jq *j);

static val native(jq *j, int f, val v, val a, val b) {
    const int t = v->t, w = f < F_OP ? TYPES[f] - '0' : 0;
    val r = NONE(Y_ARR);
    double d = 0;
    uint32_t i;
    if (w > 0 && (t != (w == Y_ARR ? Y_STR : w) || (w == Y_ARR && a->t != Y_STR))) {
        j->word = ash_i_nth(NAMES, f);
        raise(j, w == Y_NUM ? "\1 number required" : "\5() requires string inputs", v, a);
    }
    if (t == Y_NUM) d = real(v);
    switch (f) {
    case F_LENGTH:
        if (t == Y_FALSE || t == Y_TRUE) refuse(j, "\1 has no length", v);
        if (t == Y_NUM) return d < 0 ? num(j, -d) : v;
        if (t == Y_STR) return num(j, (double)ash_i_utf8_len(TEXT(v), v->n)); /* FALLTHROUGH */
    case F_BYTES: return num(j, v->n);
    case F_KEYS: case F_KEYS_UNSORTED:
        if (t < Y_ARR) refuse(j, "\1 has no keys", v);
        return keys(j, v, f == F_KEYS);
    case F_HAS:
        if (!t || (t == Y_OBJ && a->t == Y_STR)) return truth(find(j, v, a) != NULL);
        if (t == Y_ARR && a->t == Y_NUM) return truth(real(a) >= 0 && real(a) < v->n);
        raise(j, "Cannot check whether \3 has a \4 key", v, a);
    case F_CONTAINS:
        if (t != a->t) raise(j, "\1 and \2 cannot have their containment checked", v, a);
        return truth(contains(j, v, a));
    case F_TYPE: return text(j, ash_i_nth(KINDS, t));
    case F_SORT: case F_GROUP: return by_order(j, f == F_GROUP, v, a);
    case F_SPLIT: return split(j, v, a);
    case F_STARTS: case F_ENDS: return truth(v->n >= a->n && !memcmp(TEXT(v) + (f == F_ENDS ? v->n - a->n : 0), TEXT(a), a->n));
    case F_DOWN: case F_UP: {
        char *s;
        r = str(j, TEXT(v), v->n), s = TEXT(r);
        for (i = 0; i < v->n; i++) s[i] = (char)(f == F_UP ? TO_UPPER(s[i]) : TO_LOWER(s[i]));
        return r;
    }
    case F_TONUMBER:
        r = t == Y_NUM ? v : t == Y_STR ? number(j, TEXT(v), v->n, 1) : NULL;
        if (!r) refuse(j, "\1 cannot be parsed as a number", v);
        return r;
    case F_TOSTRING: if (t == Y_STR) return v; /* FALLTHROUGH */
    case F_TOJSON: return json(j, v);
    case F_FROMJSON:
        if (!(r = parse(j, TEXT(v), v->n))) j->word = j->why, refuse(j, "\5 (while parsing \1)", v);
        return r;
    case F_FLOOR: case F_CEIL: case F_ROUND: {
        const double e = entire(d), x = d < 0 ? e - d : d - e; /* what is behind the point */
        return num(j, (f == F_ROUND ? x >= 0.5 : f == F_FLOOR ? d < e : d > e) ? d < 0 ? e - 1 : e + 1 : e);
    }
    case F_GETPATH: return get_path(j, v, a);
    case F_FORMAT: return format(j, v, a);
    case F_ERROR: throw_it(j, a);
    case F_INPUT:
        if (!(r = input(j))) refuse(j, "break", v);
        return r;
    case F_TEST: case F_TEST2: return test(j, v, a, b);
    default:
        f -= F_OP;
        if (f >= K_PLUS - K_OPS) return arith(j, f - (K_PLUS - K_OPS), a, b);
        i = (uint32_t)(f < 5 ? "\2\5\3\6"[f - 1] : f == K_IS + 1 - K_OPS ? 1 : 4), f = cmp(j, a, b);
        return truth(i >> (f < 0 ? 0 : f ? 2 : 1) & 1);
    }
}

/* ------------------------------------------------------------------ the collector */

static val keep(jq *j, val v) { /* v in the new heap */
    hold *h, *to;
    value *r;
    uint32_t i;
    if (!v || v->fixed) return v;
    if (v->t == Y_MOVED) return v->u.to;
    *(r = (value *)take(j, sizeof *r)) = *v;
    h = r->u.h, i = r->t;
    ((value *)(uintptr_t)v)->t = Y_MOVED, ((value *)(uintptr_t)v)->u.to = r;
    if (i < Y_STR && !r->lit) return r;
    if (!h->moved) {
        const size_t each = i == Y_ARR ? sizeof v : i == Y_OBJ ? PAIR_SIZE : 1;
        h->moved = to = fresh(j, h->used, h->cap, each);
        to->owner = h->owner;
        memcpy(DATA(to), DATA(h), h->cap * each);
        for (i = 0; i < h->used && r->t > Y_STR; i++) {
            pair *const p = (pair *)DATA(to) + i;
            if (r->t == Y_OBJ) p->k = keep(j, p->k), p->v = keep(j, p->v);
            else ((val *)DATA(to))[i] = keep(j, ((val *)DATA(to))[i]);
        }
    }
    r->u.h = h->moved;
    return r;
}
static cell *kept(jq *j, cell *c) {
    cell *to;
    if (!c || c->moved) return c ? c->moved : NULL;
    *(to = (cell *)take(j, sizeof *to)) = *c;
    to->moved = j->gray, j->gray = to; /* what it refers to is still to be done */
    return c->moved = to;
}
static void collect(jq *j) {
    cell *c = &j->s;
    j->old = j->heap, j->heap.top = NULL, j->held = j->base;
    for (;;) {
        c->moved = NULL;
        c->k = kept(j, c->k), c->e = kept(j, c->e), c->p = kept(j, c->p), c->to = kept(j, c->to);
        c->v = keep(j, c->v), c->w = keep(j, c->w), c->x = keep(j, c->x);
        if ((c = j->gray) == NULL) break;
        j->gray = c->moved;
    }
    ash_i_afree(&j->old);
    spend(j, j->held);
    if (j->held > j->most / 4 * 3) too_much(j); /* or there would be more and more of this for less and less */
    j->limit = 2 * j->held + (j->most >> 6);
    if (j->limit > (j->most + j->held) / 2) j->limit = (j->most + j->held) / 2;
}

/* ------------------------------------------------------------------ the machine */

static const node NOTHING = {Q_EMPTY, 0, NULL, NULL, NULL, NULL, NULL, NULL};

static cell *state(jq *j, int op) { /* as it is */
    cell *const c = (cell *)take(j, sizeof *c);
    *c = j->s, c->op = op, c->to = NULL;
    return c;
}
static void to_do(jq *j, int op) { j->s.k = state(j, op); }
static void forked(jq *j, int op) {
    cell *const c = state(j, op);
    c->to = c->k, c->k = j->s.to, j->s.to = c;
}
static void within(jq *j, int op, cell *k) { /* a fork, and a step that knows it */
    forked(j, op), j->s.k = k;
    to_do(j, op), j->s.k->to = j->s.to;
}
static void part(jq *j, int op, const node *n) { to_do(j, op), j->s.n = n, j->s.p = NULL; } /* n, apart from any path */
static cell *link(jq *j, cell *k, val v) { /* a variable, or a key; and its value */
    cell *const c = (cell *)take(j, sizeof *c);
    c->k = k, c->v = v, c->w = j->s.v;
    return c;
}
static cell *out(cell *e, int n) {
    while (n--) e = e->k;
    return e;
}
static void on_path(jq *j) { /* what a path leads to is what it is made for */
    if (j->s.p && j->s.v != j->s.p->w) refuse(j, "Invalid path expression with result \1", j->s.v);
}
static val keys_of(jq *j) { /* the path */
    const cell *q;
    value *r;
    uint32_t n = 0;
    on_path(j);
    for (q = j->s.p; q->k; q = q->k) n++;
    r = extend(j, NONE(Y_ARR), n, sizeof(val), 0);
    for (q = j->s.p; q->k; q = q->k) ELEM(r)[--n] = q->v, deeper(j, r, q->v);
    return r;
}
static void emit(jq *j, val v) {
    ash_call *const c = j->c;
    if (j->rawout && v->t == Y_STR) ash_i_put(&c->out, TEXT(v), v->n);
    else dump(j, &c->out, v, j->how, 0);
    if (!j->join) ash_i_putc(&c->out, '\n');
    j->last = v->t <= Y_FALSE;
    ash_i_more(c);
    if (j->tty) ash_i_flush(c);
}
static void beat(jq *j) {
    if (!(++j->step & 7) && ash_i_tick(j->c->sh, 1)) ash_i_quit(j->c, 1);
    if (j->held > j->limit) collect(j);
}

static void machine(jq *j) {
    cell *const s = &j->s, *o;
    const node *n;
    val x, y;
go: /* s->n is evaluated for s->v */
    beat(j);
    n = s->n;
    switch (n->op) {
    case Q_ID: goto ret;
    case Q_CONST: s->v = n->v; goto ret;
    case Q_VAR: s->v = out(s->e, n->i)->v; goto ret;
    case Q_EMPTY: goto back;
    case Q_PIPE: to_do(j, Q_PIPE); goto first;
    case Q_COMMA: forked(j, Q_COMMA); goto first;
    case Q_INDEX: part(j, Q_KEY, n->b); goto go;
    case Q_EACH:
        on_path(j);
        if (s->v->t < Y_ARR) {
            if (!n->i) refuse(j, "Cannot iterate over \1", s->v);
            goto back;
        }
        s->i = 0;
        if (s->v->n) forked(j, Q_EACH);
        goto back;
    case Q_NATIVE:
        s->w = s->x = NUL;
        if (n->b) part(j, Q_ARG2, n->b);
        else if (n->a) part(j, Q_ARG1, n->a);
        else goto native;
        goto go;
    case Q_BIND: part(j, Q_AS, n->a); goto go;
    case Q_PARAM: o = out(s->e, n->i), s->n = o->n, s->e = o->e; goto go;
    case Q_CALL: {
        const node *a = n->a;
        cell *const from = s->e;
        for (s->e = out(from, n->i); a; a = a->b) {
            s->e = link(j, s->e, NULL), s->e->n = a->a, s->e->e = from;
            if (a->a->op == Q_PARAM) o = out(from, a->a->i), s->e->n = o->n, s->e->e = o->e; /* handed on as it is */
        }
        s->n = n->f->body;
        goto go;
    }
    case Q_IF: part(j, Q_TEST, n->a); goto go;
    case Q_LIMIT: s->x = out(s->e, n->b->i)->v; /* FALLTHROUGH */
    case Q_TRY: within(j, n->op, s->k); goto first;
    case Q_ALT: s->i = 0, within(j, Q_ALT, s->k); goto first;
    case Q_ARRAY:
        within(j, Q_ARRAY, NULL);
        s->to->v = NONE(Y_ARR);
        goto first;
    case Q_OBJECT: s->w = NONE(Y_OBJ), s->n = n->a;
    entry: /* s->w: what there is so far */
        if (s->n) {
            part(j, Q_NAME, s->n->a);
            goto go;
        }
        s->v = s->w;
        goto ret;
    case Q_REDUCE: case Q_FOREACH: to_do(j, Q_NEW), s->n = n->b; goto go;
    case Q_PATH: to_do(j, Q_PATH), s->p = link(j, NULL, NULL); goto first;
    default: /* Q_UPDATE: each path of n->a in s->v gets a new value */
        s->i = (int)++j->owner, s->x = NONE(Y_ARR); /* x: the paths that get no value */
        within(j, Q_ONE, NULL);
        s->p = link(j, NULL, NULL);
    }
first:
    s->n = n->a;
    goto go;

ret: /* s->v is a result, s->k knows for what */
    if ((o = s->k) == NULL) {
        emit(j, s->v);
        goto back;
    }
    x = s->v, n = o->n;
    s->k = o->k, s->e = o->e, s->n = n, s->w = o->w;
    if (o->op >= Q_BACK) s->v = o->v, s->p = o->p;
    switch (o->op) {
    case Q_PIPE: s->n = n->b; goto go;
    case Q_KEY: s->w = x, to_do(j, Q_OF); goto first;
    case Q_OF:
        on_path(j);
        s->n = &NOTHING;
        if (n->i) forked(j, Q_TRY);
        s->v = get(j, x, y = o->w);
        if (n->i) s->to = s->to->k;
    step: /* s->v is what is at y */
        if (s->p) s->p = link(j, s->p, y);
        goto ret;
    case Q_ARG2:
        s->w = x, part(j, Q_ARG1, n->a);
        goto go;
    case Q_ARG1: s->x = x;
    native:
        s->v = native(j, n->i, s->v, s->x, s->w);
        goto ret;
    case Q_AS: s->e = link(j, s->e, x), s->n = n->b; goto go;
    case Q_TEST:
        s->n = x->t > Y_FALSE ? n->b : n->c;
        if (s->n) goto go;
        goto ret;
    case Q_ALT:
        if (x->t <= Y_FALSE) goto back;
        o->to->i = 1;
        goto ret;
    case Q_LIMIT:
        o = o->to, o->x = y = arith(j, 1, o->x, num(j, 1));
        if (real(y) <= 0) s->to = o->k;
        goto ret;
    case Q_ARRAY: o->to->v = push(j, o->to->v, x); goto back;
    case Q_NAME:
        s->x = x, part(j, Q_VALUE, n->b);
        goto go;
    case Q_VALUE:
        if (o->x->t != Y_STR) refuse(j, "Cannot use \1 as object key", o->x);
        s->w = put(j, o->w, o->x, x, 0), s->n = n->c;
        goto entry;
    case Q_TRY: /* what comes after this is not tried */
        forked(j, Q_CAUGHT), s->to->e = o->to;
        goto ret;
    case Q_NEW: /* the first state of a reduce */
        forked(j, n->op), s->to->n = NULL;
        s->k = NULL, s->v = o->v, s->p = o->p, to_do(j, Q_FROM), s->k->to = s->to;
        goto first;
    case Q_FROM: /* one of its source */
        s->e = link(j, s->e, x), s->k = NULL, to_do(j, Q_STEP), s->k->to = o = o->to;
        s->v = o->v, s->p = o->p, o->v = NUL, s->n = n->c;
        goto go;
    case Q_STEP: /* its next state */
        o = o->to, o->v = x, o->p = s->p;
        if (o->op == Q_REDUCE) goto back;
        s->k = o->to, s->n = n->d;
        if (s->n) goto go;
        goto ret;
    case Q_PATH: s->v = keys_of(j), s->p = o->p; goto ret;
    case Q_ONE: /* one of the paths of an update */
        s->x = keys_of(j), o = o->to;
        s->v = get_path(j, o->v, s->x);
        shared(j, s->v); /* no longer ours alone */
        s->k = NULL;
        within(j, Q_FIRST, NULL);
        s->to->e = s->k->e = o, s->p = NULL, s->n = n->b;
        goto go;
    default: /* Q_FIRST: its new value; there is no second one */
        s->to = o->to->k, y = o->x, o = o->e;
        o->v = set_path(j, o->v, y, 0, x, (uint32_t)o->i);
    }

back: /* the next result of the last that may have one */
    beat(j);
    if ((o = s->to) == NULL) return;
    s->to = o->k;
    s->v = o->v, s->p = o->p, s->e = o->e, s->k = o->to, n = o->n;
    switch (o->op) {
    case Q_ALT:
        if (o->i) goto back; /* FALLTHROUGH */
    case Q_COMMA: s->n = n->b; goto go;
    case Q_EACH: {
        const uint32_t i = (uint32_t)o->i++;
        const int obj = s->v->t == Y_OBJ;
        if (i + 1 < s->v->n) s->to = o;
        y = obj ? PAIR(s->v)[i].k : s->p ? num(j, i) : NUL;
        s->v = obj ? PAIR(s->v)[i].v : ELEM(s->v)[i];
        goto step;
    }
    case Q_ARRAY: case Q_REDUCE: goto ret;
    case Q_FIRST: /* no new value: it will be deleted, when all others have theirs */
        o->e->x = push(j, o->e->x, o->x);
        goto back;
    case Q_ONE:
        for (x = o->v, y = o->x, s->i = 0; s->i < (int)y->n; s->i++) x = set_path(j, x, ELEM(y)[s->i], 0, GONE, (uint32_t)o->i);
        s->v = x == GONE ? NUL : sweep(j, x, (uint32_t)o->i);
        goto ret;
    default: goto back;
    }
}
static int caught(jq *j) { /* j->err: is there somebody who tries? */
    cell *const s = &j->s, *o;
    while ((o = s->to) != NULL) {
        s->to = o->k;
        if (o->op == Q_CAUGHT) s->to = o->e->k;
        if (o->op != Q_TRY) continue;
        s->v = j->err, s->p = o->p, s->e = o->e, s->k = o->to, s->n = o->n->b ? o->n->b : &NOTHING;
        return 1;
    }
    return 0;
}
/* All results of the program for v; 0, or 5 and an error was told */
static int run(jq *j, val v) {
    ash_call *const c = j->c;
    memset(&j->s, 0, sizeof j->s);
    j->s.n = j->main, j->s.v = v, j->live = 1;
    if (!ASH_CATCH(j->env) || caught(j)) {
        machine(j);
    } else {
        const int st = c->st, is = j->err->t == Y_STR;
        const ash_in *const in = &c->in;
        /* a line counts as soon as its beginning was read */
        const int more = c->at && !j->raw && in->at && in->at < in->n && in->buf[in->at - 1] != '\n' && memchr(in->buf + in->at, '\n', in->n - in->at);
        v = is ? j->err : json(j, j->err);
        ash_i_err(c, "error (at %s)%s: %s", !c->at ? "<unknown>" : ash_i_xfmt(c, "%s:%l", strcmp(c->file, "-") ? c->file : "<stdin>", j->line + more), is ? "" : " (not a string)",
                  plain(j, TEXT(v), v->n));
        c->st = st, j->live = 0;
        return 5;
    }
    j->live = 0;
    return 0;
}

/* ------------------------------------------------------------------ the command */

static val input(jq *j) { /* the next value; NULL: no more */
    ash_call *const c = j->c;
    ash_in *const in = &c->in;
    ash_buf *const b = j->text;
    val all = NONE(Y_ARR), v = NULL;
    while (!j->done) {
        int st = 0, deep = 0, word = 0, full = 0; /* st: in a string, 2: behind \ in it; word: in a number or the like */
        b->n = 0;
        while (!full && !j->done) {
            const char *s, *e, *q;
            if (!in->f || (in->at == in->n && !ash_i_fill(in))) {
                if (ash_i_next(c)) j->line = j->col = 0;
                else j->done = 1;
                continue;
            }
            for (s = q = in->buf + in->at, e = in->buf + in->n; q < e && !full; q++) {
                const char ch = *q;
                if (j->raw) full = ch == '\n' && !j->slurp;
                else if (st) st = st == 2 ? 1 : ch == '\\' ? 2 : ch != '"', full = !st && !deep;
                else if (word && among(APART, ch)) break;
                else if (ch == '"') st = 1;
                else if ((ch | 32) == '{') deep++; /* or [ */
                else if ((ch | 32) == '}') full = --deep < 1;
                else if (!deep) word = !among(APART, ch), full = ch == ',' || ch == ':';
            }
            full |= q < e;
            ash_i_put(b, s, (size_t)(q - s)), in->at += (size_t)(q - s);
            check(j, b);
        }
        j->p = ash_i_str(b), j->e = j->p + b->n;
        if (j->raw) {
            if (!b->n && !j->slurp) return NULL;
            j->line++, j->slurp *= 2;
            return outside(j, j->p, b->n - (full != 0));
        }
        if (!strncmp(j->p, "\357\273\277", 3)) j->p += 3;
        full = gap(j);
        v = !full ? NULL : st || deep > 0 ? j->p = j->e, bad(j, "Unfinished JSON term") : read_value(j, 0);
        if (v && gap(j)) v = bad(j, "Expected separator between values");
        st = !full;
        full = v || j->p == j->e;
        for (j->e = v ? j->e : j->p + (j->p < j->e), j->p = ash_i_str(b); j->p < j->e; j->p++) j->col = *j->p == '\n' ? j->line++, 0 : j->col + 1;
        if (st) continue; /* there was space alone */
        if (!v) {
            const char *const why = ash_i_xfmt(c, "%s%s at line %l, column %l", j->why, full ? " at EOF" : "", j->line + 1, j->col);
            j->done = 1;
            if (j->live) throw_it(j, text(j, why)); /* for input */
            st = c->st;
            ash_i_err(c, "parse error: %s", why);
            c->st = st ? st : 5;
            return v;
        }
        if (!j->slurp) return v;
        all = push(j, all, v);
    }
    return j->slurp == 1 ? j->slurp = 2, all : NULL;
}

static void release(void *p) {
    jq *const j = (jq *)p;
    ash_i_afree(&j->heap), ash_i_afree(&j->old), ash_i_afree(&j->code);
    ash_i_re_free(j->re);
}

FN(jq) {
    jq *const j = (jq *)ash_i_xnew(c, sizeof *j);
    const char *prog;
    unsigned o;
    int i, k = 1;
    ash_mark empty;
    val v;
    ash_i_later(c, release, j);
    memset(&empty, 0, sizeof empty);
    c->bad = 2, c->cannot = "error: Could not open file %s: %e";
    j->c = c, j->at = &j->code, j->most = ash_i_budget(c), j->limit = SIZE_MAX, j->last = 4;
    j->b = ash_i_xbuf(c), j->tmp = ash_i_xbuf(c), j->text = ash_i_xbuf(c);
    j->named = NONE(Y_OBJ);
    for (i = 1; i < c->argc; i++) { /* --arg and --argjson, which take two; then the others */
        char *const a = c->argv[i], **const w = c->argv + i;
        const int json = !strcmp(a, "--argjson");
        if (!json && strcmp(a, "--arg")) {
            c->argv[k++] = *a == '-' && a[1] && a[1] != '-' && !IS_ALPHA(a[1]) ? ash_i_xfmt(c, " %s", a) : a; /* -1 is a filter */
            continue;
        }
        if ((i += 2) >= c->argc) ash_i_die(c, "%s takes two parameters", a);
        if (!(v = json ? parse(j, w[2], strlen(w[2])) : outside(j, w[2], strlen(w[2])))) ash_i_die(c, "invalid JSON text passed to --argjson");
        j->named = put(j, j->named, text(j, w[1]), v, 0);
    }
    c->argc = k;
    o = ash_i_opts(c, "nRscrjSe(CM)f:\1", "null-input=n,raw-input=R,slurp=s,compact-output=c,raw-output=r,join-output=j,sort-keys=S,"
                                          "exit-status=e,color-output=C,monochrome-output=M,from-file=f,tab=\1");
#define ON(bit) (o >> (bit) & 1)
    j->raw = ON(1), j->slurp = ON(2), j->join = ON(5), j->rawout = ON(4) || ON(5);
    j->how = (o & (H_SORT | H_TAB)) | (!ON(3) || ON(11) ? H_PRETTY : 0) | (ash_i_color(c, ON(8) ? "always" : ON(9) ? "never" : NULL) ? H_COLOR : 0);
    j->tty = c->sh->fd[1] && IS_TTY(c->sh->fd[1]);
    prog = c->oa[0] ? ash_i_str(ash_i_slurp(c, c->oa[0])) : c->argc ? *c->argv++ : ".";
    c->argc -= !c->oa[0] && c->argc;
    j->main = program(j, prog);
    j->at = &j->heap, j->base = j->held;
    do {
        j->held = j->base, j->limit = j->base + (j->most >> 6) + 4096;
        v = ON(0) ? NUL : input(j);
        if (!v) break;
        j->ret = run(j, v);
        ash_i_release(&j->heap, empty);
    } while (!ON(0));
    return c->st ? c->st : j->ret ? j->ret : ON(7) ? j->last : 0;
}
