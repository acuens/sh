/*
 * ash_regex.c - POSIX basic and extended regular expressions with the GNU additions, over UTF-8. The
 * pattern becomes a small program that one machine runs: it tries one way after another, and notes at
 * which fork of the program it has been at which place of the text. No way is gone twice, so the time
 * is at most the length of the text times that of the pattern, whatever the pattern. Only with \1 does
 * it matter how one got there; such patterns have a budget of steps instead.
 * Submatches are those of the C library of GNU: the longest match, inside of it the first choice first.
 */
#include "ash_internal.h"

const uint32_t ash_i_re_max_steps = 4000000;

enum { MAX_NEST = 200, MAX_REPEAT = 0x7fff, MAX_PROG = 20000, MAX_MOVED = 16000000 /* instructions, by repeat() in all */, NONE = -1 };
enum { I_CHAR, I_ANY, I_SET, I_SAVE, I_SPLIT, I_LOOP, I_MOVED, I_JMP, I_ASSERT, I_BACK, I_MATCH };
enum { A_WBEG, A_WEND, A_WB, A_NWB, A_START, A_END, A_BOL, A_EOL, A_NOWBEFORE, A_NOWAFTER }; /* odd: the end of what the one before begins */
enum { P_WORD = 1, P_NL = 2, P_EDGE = 4 }; /* a neighbour: a word character, a newline, nothing at all */

typedef struct inst {
    int op;
    int32_t a; /* a character, a set, a slot, an assertion, a group; where to go on, from here */
    int32_t b; /* I_LOOP: the slot that tells whether something was taken since; NONE: it was */
    int32_t id; /* of a fork */
} inst;
typedef struct set {
    uint32_t low[4]; /* ASCII */
    const char *s, *e; /* the text of the rest, behind [ */
} set;
struct ash_re {
    int flags, groups, marks, forks, back, whole; /* whole: the pattern is just this text: */
    ash_buf lit;                                  /* what every match begins with */
    ash_buf prog, sets, seen, stack, body;
    char *pat;
    ptrdiff_t *t;
    size_t w; /* bytes of seen for each place */
    uint64_t steps;
};
#define PROG(re) ((inst *)(void *)(re)->prog.p)

/* ------------------------------------------------------------------ the program */

typedef struct pars {
    ash_re *re;
    const char *s, *e, *err;
    int ere, lenient, depth, base, done, moved; /* done: groups that are complete, a bit each */
    size_t limit;
} pars;

static void bad(pars *p, const char *why) { /* the first one counts; and nothing is left to read */
    if (!p->err) p->err = why;
    p->s = p->e;
}
ASH_TABLE(char) BIG[] = "Regular expression too big", CONTENT[] = "Invalid content of \\{\\}";
static int size(pars *p) { return (int)(p->re->prog.n / sizeof(inst)); }
static int add(pars *p, const void *code, size_t n) { /* where it is */
    const int at = size(p);
    if (p->re->prog.n + n > p->limit) bad(p, BIG);
    else if (ash_i_put(&p->re->prog, code, n)) bad(p, "out of memory");
    return at;
}
static int emit(pars *p, int op, int a) {
    inst i;
    i.op = op, i.a = a, i.b = NONE, i.id = 0;
    return add(p, &i, sizeof i);
}
static int set_flags(const ash_re *re) { return (re->flags & RE_ICASE ? M_NOCASE : 0) | (re->flags & RE_RUST ? M_RUST : 0) | (re->flags & RE_ESC ? M_ESC : 0); }
static void bracket(pars *p, const char *s, const char *e) { /* s behind [ */
    ASH_TABLE(char) WHY[] = "Unmatched [, [^, [:, [., or [=\0Invalid character class name\0Invalid collation character\0Invalid range end\0";
    const int how = set_flags(p->re);
    const char *q = s;
    set t;
    uint32_t c;
    int k = 0;
    memset(&t, 0, sizeof t);
    t.s = s, t.e = e;
    for (c = 0; c < 128 && k >= 0; c++) {
        q = s, k = ash_i_bracket(&q, e, c, how);
        if (k > 0) t.low[c / 32] |= 1u << (c % 32);
    }
    if (k < 0) bad(p, ash_i_nth(WHY, -1 - k));
    else if (e == p->e) p->s = q;
    emit(p, I_SET, (int)(p->re->sets.n / sizeof t));
    if (ash_i_put(&p->re->sets, &t, sizeof t)) bad(p, "out of memory");
}
static int count(pars *p, const char **s, int none) {
    int v = none;
    for (; *s < p->e && IS_DIGIT(**s); ++*s)
        if (v <= MAX_REPEAT) v = MAX(v, 0) * 10 + **s - '0';
    return v;
}
/* {n,m} behind the brace; 0: it is none */
static int interval(pars *p, int *min, int *max) {
    const char *s = p->s;
    *min = *max = count(p, &s, NONE);
    if (s < p->e && *s == ',') s++, *min = MAX(*min, 0), *max = count(p, &s, NONE);
    if (*min >= 0 && s + !p->ere < p->e && (p->ere || *s++ == '\\') && *s == '}') {
        p->s = s + 1;
        if (*max >= 0 && *max < *min) bad(p, CONTENT);
        if (MAX(*min, *max) > MAX_REPEAT) bad(p, BIG);
        return 1;
    }
    if (p->ere && p->lenient) return 0;
    bad(p, memchr(s, '}', (size_t)(p->e - s)) ? CONTENT : "Unmatched \\{");
    return 1;
}
/* what is there from atom on: min to max times (max NONE: any number); lazy: rather less often */
static void repeat(pars *p, int atom, int min, int max, int lazy) {
    ash_re *const re = p->re;
    ash_buf *const b = &re->body;
    const int n = size(p) - atom, tail = n == 1 && PROG(re)[atom].op <= I_SET ? 0 : 1;
    const uint64_t more = (uint64_t)(max < 0 ? MAX(min, 1) : max) * (unsigned)n + (max < 0 ? 2u + (unsigned)tail : (unsigned)(max - min) * (1u + 2u * (unsigned)tail)) +
                          (lazy ? (uint64_t)(unsigned)n + 3u * (max < 0 ? 1u : (unsigned)(max - min)) : 0);
    int i;
    b->n = 0;
    if (p->err) return;
    if (more > MIN(p->limit / sizeof(inst), INT32_MAX) - (unsigned)atom) { /* else an int counts it all */
        bad(p, BIG);
        return;
    }
    if ((p->moved += n) > MAX_MOVED) bad(p, BIG); /* x***: each of them moves all of x */
    if (ash_i_put(b, PROG(re) + atom, (size_t)n * sizeof(inst))) bad(p, "out of memory");
    re->prog.n = (size_t)atom * sizeof(inst);
    if (lazy) { /* a fork goes on first; what it jumps over is one more time */
        for (i = 0; i < min && !p->err; i++) add(p, b->p, b->n);
        for (i = max < 0 ? 1 : max - min; i > 0 && !p->err; i--) {
            emit(p, I_SPLIT, 2);
            emit(p, I_JMP, max < 0 ? n + 4 : (int)((int64_t)i * (n + 4) - 1));
            emit(p, I_SAVE, NONE - ++re->marks);
            add(p, b->p, b->n);
            emit(p, I_MOVED, NONE - re->marks);
            if (max < 0) emit(p, I_JMP, -n - 4);
        }
        return;
    }
    if (max < 0 && !min) emit(p, I_SPLIT, n + 2 + tail);
    for (i = max < 0; i < min && !p->err; i++) add(p, b->p, b->n);
    if (max < 0) {
        if (tail) emit(p, I_SAVE, NONE - ++re->marks);
        add(p, b->p, b->n);
        i = emit(p, I_LOOP, -n);
        if (tail && !p->err) PROG(re)[i].b = NONE - re->marks;
    }
    for (i = max - min; i > 0 && !p->err; i--) { /* only the first one may take nothing */
        const int mark = tail && (min || i < max) ? NONE - ++re->marks : 0;
        emit(p, I_SPLIT, (int)((int64_t)i * (n + 1 + 2 * tail) - (tail && !min && i == max ? 2 : 0)));
        if (mark) emit(p, I_SAVE, mark);
        add(p, b->p, b->n);
        if (mark) emit(p, I_MOVED, mark);
    }
}

static void alternatives(pars *p);
static void branch(pars *p) {
    ASH_TABLE(char) SPECIAL[] = "<>bB`'wWsS", TEXT[] = "[:alnum:]_]\0^[:alnum:]_]\0[:space:]]\0^[:space:]]\0";
    const char *const from = p->s, *q;
    int atom = NONE; /* what * would repeat */
    while (p->s < p->e) {
        const char *const at = p->s;
        const int esc = *at == '\\', op = esc != p->ere; /* op: what one of the two writes with \, the other without */
        int c = (uint8_t)*at, min = 0, max = NONE, start = size(p);
        if (esc && at + 1 >= p->e) {
            bad(p, "Trailing backslash");
            return;
        }
        if (esc) c = (uint8_t)at[1];
        p->s += 1 + esc;
        if (op && (c == '|' || (c == ')' && p->depth))) {
            p->s = at;
            return;
        }
        if (op && c == ')' && !(p->ere && p->lenient)) {
            bad(p, "Unmatched ) or \\)");
        } else if ((!esc && c == '*') || (op && (c == '+' || c == '?' || c == '{'))) {
            if (c == '+') min = 1;
            if (c == '?') max = 1;
            if (atom == NONE && c != '{') {
                if (!p->ere) emit(p, I_CHAR, c);
                else if (!p->lenient) goto nothing;
                else start = NONE;
            } else if (atom == NONE && !p->lenient) {
            nothing:
                bad(p, "Invalid preceding regular expression");
            } else if (atom == NONE || (c == '{' && !interval(p, &min, &max))) {
                emit(p, I_CHAR, c);
            } else {
                const int lazy = p->re->flags & RE_RUST && p->s < p->e && *p->s == '?';
                p->s += lazy;
                repeat(p, start = atom, min, max, lazy);
            }
        } else if (op && c == '(') {
            const int k = ++p->re->groups;
            emit(p, I_SAVE, 2 * k);
            if (++p->depth > MAX_NEST) bad(p, BIG);
            alternatives(p);
            if (p->s >= p->e) bad(p, "Unmatched ( or \\(");
            else p->s += 1 + esc;
            p->depth--;
            if (k - p->base < 10) p->done |= 1 << (k - p->base);
            emit(p, I_SAVE, 2 * k + 1);
        } else if (!esc && c == '^' && (p->ere || at == from)) {
            emit(p, I_ASSERT, A_BOL), start = NONE;
        } else if (!esc && c == '$' && (p->ere || p->s == p->e || (p->s + 1 < p->e && *p->s == '\\' && (p->s[1] == '|' || p->s[1] == ')')))) {
            emit(p, I_ASSERT, A_EOL), start = NONE;
        } else if (!esc && c == '[') {
            bracket(p, p->s, p->e);
        } else if (!esc && c == '.') {
            emit(p, I_ANY, 0);
        } else if (esc && (q = strchr(SPECIAL, c)) != NULL) {
            const int k = (int)(q - SPECIAL);
            if (k > A_END) q = ash_i_nth(TEXT, k - 6), bracket(p, q, strchr(q, 0));
            else emit(p, I_ASSERT, k), start = NONE;
        } else if (esc && c >= '1' && c <= '9') {
            if (!(p->done >> (c - '0') & 1)) bad(p, "Invalid back reference");
            p->re->back = 1;
            emit(p, I_BACK, p->base + c - '0');
        } else {
            p->s = at + esc;
            emit(p, I_CHAR, (int)ash_i_char(&p->s, p->e));
        }
        atom = start;
    }
}
static void alternatives(pars *p) {
    int last = NONE, i, to;
    for (;;) {
        const int from = emit(p, I_SPLIT, 0);
        branch(p);
        if (p->err) return;
        if (p->s >= p->e || (p->ere ? *p->s != '|' : p->s[1] != '|')) { /* the last one: there is no fork */
            p->re->prog.n -= sizeof(inst);
            memmove(PROG(p->re) + from, PROG(p->re) + from + 1, (size_t)(size(p) - from) * sizeof(inst));
            break;
        }
        p->s += p->ere ? 1 : 2;
        last = emit(p, I_JMP, last); /* a chain through the jumps, resolved below */
        PROG(p->re)[from].a = last + 1 - from;
    }
    for (to = size(p); last != NONE; last = i) i = PROG(p->re)[last].a, PROG(p->re)[last].a = to - last;
}

void ash_i_re_free(ash_re *re) {
    if (!re) return;
    ash_i_bfree(&re->lit);
    ash_i_bfree(&re->prog);
    ash_i_bfree(&re->sets);
    ash_i_bfree(&re->seen);
    ash_i_bfree(&re->stack);
    ash_i_bfree(&re->body);
    ash_i_free(re->pat);
    ash_i_free(re->t);
    ash_i_free(re);
}
ash_re *ash_i_re_new(const char *pat, size_t n, int flags, const char **err) {
    ash_re *const re = (ash_re *)ash_i_zalloc(sizeof *re);
    pars p;
    inst *in;
    int i, last = NONE, forks = NONE, k;
    *err = "out of memory";
    if (!re || !(re->pat = ash_i_dup(pat, n))) {
        ash_i_re_free(re);
        return NULL;
    }
    memset(&p, 0, sizeof p);
    p.re = re, p.s = p.e = re->pat, p.ere = (flags & RE_ERE) != 0, p.lenient = (flags & RE_LENIENT) != 0;
    p.limit = (n * 3 + MAX_PROG) * sizeof(inst);
    re->flags = flags;
    if (flags & (RE_LINE | RE_START)) emit(&p, I_ASSERT, A_START);
    if (flags & RE_WORD) emit(&p, I_ASSERT, A_NOWBEFORE);
    while (!p.err) { /* RE_LINES: each line is one */
        const char *const end = re->pat + n, *const nl = flags & RE_LINES ? (const char *)memchr(p.s, '\n', (size_t)(end - p.s)) : NULL;
        if (nl) forks = emit(&p, I_SPLIT, 0);
        p.e = nl ? nl : end;
        p.base = re->groups, p.done = 0;
        if (flags & RE_LITERAL)
            while (p.s < p.e) emit(&p, I_CHAR, (int)ash_i_char(&p.s, p.e));
        else alternatives(&p);
        if (!nl || p.err) break;
        last = emit(&p, I_JMP, last);
        if (!p.err) PROG(re)[forks].a = last + 1 - forks;
        p.s = nl + 1;
    }
    for (k = size(&p); last != NONE && !p.err; last = i) i = PROG(re)[last].a, PROG(re)[last].a = k - last;
    if (flags & RE_WORD) emit(&p, I_ASSERT, A_NOWAFTER);
    if (flags & RE_LINE) emit(&p, I_ASSERT, A_END);
    emit(&p, I_MATCH, 0);
    re->t = (ptrdiff_t *)ash_i_alloc(((size_t)re->groups * 2 + 2 + (size_t)re->marks) * sizeof *re->t);
    if (p.err || !re->t) {
        if (p.err) *err = p.err;
        ash_i_re_free(re);
        return NULL;
    }
    for (in = PROG(re), i = size(&p); i--; in++) {
        if (in->op == I_SPLIT || in->op == I_LOOP) in->id = re->forks++;
        if ((in->op == I_SAVE || in->op == I_MOVED) && in->a < 0) in->a = 2 * re->groups - in->a;
        if (in->op == I_LOOP && in->b < NONE) in->b = 2 * re->groups - in->b;
    }
    re->w = (size_t)re->forks / 8 + 1;
    for (in = PROG(re); in->op == I_CHAR && !(flags & RE_ICASE); in++) {
        ash_i_put_char(&re->lit, (uint32_t)in->a);
    }
    re->whole = in->op == I_MATCH && re->lit.n;
    return re;
}
int ash_i_re_groups(const ash_re *re) { return re->groups; }
int ash_i_re_text(const ash_re *re) { return re->whole && !memchr(re->lit.p, '\n', re->lit.n); }
/* From i on up to end, the ways to match one after another: each one's longest run of characters that cannot be missing. */
static int ways(ash_re *re, int i, int end, void (*fn)(void *ctx, const char *s, size_t n), void *ctx) {
    const inst *const p = PROG(re);
    ash_buf *const b = &re->body; /* fn may not come back */
    size_t from = 0, best = 0, best_n = 0;
    int all = 2, free = 0, to; /* free: what is in front of it may be jumped over */
    for (;; i = to + 1) {
        for (; p[i].op == I_ASSERT; i++) all = 1;
        to = i + p[i].a - 1;
        if (p[i].op != I_SPLIT || p[i].a <= 1 || p[to].op != I_JMP || p[to].a <= 0) break;
        if ((free = ways(re, i + 1, to, fn, ctx)) < 1) return free;
        all = MIN(all, free), free = 0;
    }
    for (b->n = 0; i <= end; i++) {
        if (i < end && p[i].op == I_SAVE) continue;
        if (i < end && p[i].op == I_CHAR && i >= free) {
            ash_i_put_char(b, (uint32_t)p[i].a);
            continue;
        }
        if (b->n - from > best_n) best = from, best_n = b->n - from;
        from = b->n;
        if (i == end) break;
        all = 1;
        if (p[i].op == I_SPLIT || p[i].op == I_JMP) free = MAX(free, i + p[i].a);
    }
    if (b->err) return -1;
    if (best_n) fn(ctx, b->p + best, best_n);
    return best_n ? all : 0;
}
int ash_i_re_texts(ash_re *re, void (*fn)(void *ctx, const char *s, size_t n), void *ctx) { return ways(re, 0, (int)(re->prog.n / sizeof(inst)) - 1, fn, ctx); }
uint32_t ash_i_re_cost(ash_re *re) {
    const uint32_t k = (uint32_t)(re->steps >> 12);
    re->steps &= 4095;
    return k;
}

/* ------------------------------------------------------------------ the machine */

static int props(uint32_t c) { return c == '\n' ? P_NL : c == '_' || ash_i_kind(c) & K_ALNUM ? P_WORD : 0; }
static int holds(const ash_re *re, int a, const char *s, size_t n, size_t at) {
    const char *p = s + at;
    int prev = P_EDGE, next = P_EDGE, t;
    if (at < n) next = props(ash_i_char(&p, s + n));
    if (at) p = s + ash_i_back(s, at), prev = props(ash_i_char(&p, s + at));
    if (a & 1 && a != A_NWB) a--, t = prev, prev = next, next = t; /* seen from the other side */
    if (a == A_START) return prev & P_EDGE;
    if (a == A_BOL) return prev & P_EDGE || (re->flags & RE_MULTILINE && prev & P_NL);
    if (a == A_NOWBEFORE) return !(prev & P_WORD);
    if (a == A_WBEG) return !(prev & P_WORD) && next & P_WORD;
    return ((prev ^ next) & P_WORD) == (a == A_WB);
}
static int takes(const ash_re *re, const inst *in, uint32_t c) {
    const int icase = re->flags & RE_ICASE;
    const set *t;
    const char *s;
    if (in->op == I_CHAR) return (uint32_t)in->a == c || (icase && (ash_i_lower((uint32_t)in->a) == ash_i_lower(c) || ash_i_upper((uint32_t)in->a) == ash_i_upper(c)));
    if (c >= ASH_BAD_CHAR) return 0;
    if (in->op == I_ANY) return 1;
    t = (const set *)(const void *)re->sets.p + in->a;
    if (c < 128) return t->low[c / 32] >> (c % 32) & 1;
    s = t->s;
    return ash_i_bracket(&s, t->e, c, set_flags(re)) > 0;
}
static int same(const ash_re *re, const char *a, const char *b, size_t n) {
    const char *const ea = a + n, *const eb = b + n;
    if (!memcmp(a, b, n)) return 1;
    if (!(re->flags & RE_ICASE)) return 0;
    while (a < ea && b < eb)
        if (ash_i_lower(ash_i_char(&a, ea)) != ash_i_lower(ash_i_char(&b, eb))) return 0;
    return a == ea && b == eb;
}
/* whether this fork was met here before, by this search */
static int been(ash_re *re, size_t at, int id) {
    ash_buf *const b = &re->seen;
    const size_t row = at * re->w, need = row + re->w, n = b->n;
    uint8_t *p, bit = (uint8_t)(1 << (id & 7));
    if (re->back) return 0;
    if (need > n) {
        if (ash_i_room(b, need - n)) return 1;
        memset(b->p + n, 0, need - n);
        b->n = need;
    }
    p = (uint8_t *)b->p + row + id / 8;
    if (*p & bit) return 1;
    *p |= bit;
    return 0;
}
typedef struct way { /* one not tried yet; pc below 0: the slot ~pc gets its old value back */
    ptrdiff_t pc, at;
} way;
static void later(ash_re *re, ptrdiff_t pc, ptrdiff_t at) {
    way w;
    w.pc = pc, w.at = at;
    ash_i_put(&re->stack, &w, sizeof w);
}
/* a match at i, for a search that began at from */
static int run(ash_re *re, const char *s, size_t n, size_t from, size_t i, ptrdiff_t *cap) {
    const int slots = 2 * re->groups + 2, keep = cap || re->back;
    ptrdiff_t *const t = re->t, best = -1;
    uint64_t steps = 0;
    size_t at = i;
    const inst *const prog = PROG(re), *in = prog;
    int j;
    way w;
    for (j = 0; j < slots + re->marks; j++) t[j] = -1;
    re->stack.n = 0;
    for (;; in++) {
        int ok = 1;
        steps++;
        switch (in->op) {
            case I_CHAR: case I_ANY: case I_SET:
                if ((ok = at < n) != 0) {
                    const char *p = s + at;
                    const uint32_t c = (uint8_t)*p < 128 ? (uint8_t)*p++ : ash_i_char(&p, s + n);
                    ok = takes(re, in, c), at = (size_t)(p - s);
                }
                break;
            case I_SAVE:
                if (!keep && in->a < slots) break;
                later(re, ~(ptrdiff_t)in->a, t[in->a]);
                t[in->a] = (ptrdiff_t)at;
                break;
            case I_SPLIT:
                if ((ok = !been(re, at - from, in->id)) != 0) later(re, in + in->a - prog, (ptrdiff_t)at);
                break;
            case I_LOOP:
                if (in->b >= 0 && t[in->b] == (ptrdiff_t)at) break; /* it took nothing, the first time: enough */
                ok = (in->b < 0 || t[in->b] != ~(ptrdiff_t)at) && !been(re, at - from, in->id); /* later that is no way at all */
                if (!ok) break;
                later(re, in + 1 - prog, (ptrdiff_t)at);
                if (in->b >= 0) later(re, ~(ptrdiff_t)in->b, t[in->b]), t[in->b] = ~(ptrdiff_t)at;
                in += in->a - 1;
                break;
            case I_MOVED: ok = t[in->a] != (ptrdiff_t)at; break;
            case I_JMP: in += in->a - 1; break;
            case I_ASSERT: ok = holds(re, in->a, s, n, at); break;
            case I_BACK: {
                const ptrdiff_t a = t[2 * in->a], len = t[2 * in->a + 1] - a;
                ok = a >= 0 && len >= 0 && (size_t)len <= n - at && same(re, s + a, s + at, (size_t)len);
                if (ok) at += (size_t)len, steps += (size_t)len / 16;
                break;
            }
            default: /* a match: kept when it is longer */
                if ((ptrdiff_t)at > best) {
                    best = (ptrdiff_t)at;
                    for (j = 0; cap && j < 2 * RE_GROUPS; j++) cap[j] = j < slots && t[j & ~1] >= 0 && t[j | 1] >= 0 ? t[j] : -1;
                    if (cap) cap[0] = (ptrdiff_t)i, cap[1] = best;
                }
                if (at == n || !cap || re->flags & RE_RUST) re->stack.n = 0; /* there is none better */
                ok = 0;
        }
        while (!ok) { /* the last of the other ways */
            if (!re->stack.n || re->stack.err || (re->back && steps > ash_i_re_max_steps)) goto out;
            re->stack.n -= sizeof w;
            memcpy(&w, re->stack.p + re->stack.n, sizeof w);
            if (w.pc < 0) t[~w.pc] = w.at;
            else in = prog + w.pc - 1, at = (size_t)w.at, ok = 1;
        }
    }
out:
    re->steps += steps;
    if (re->stack.err || re->seen.err || re->stack.n) return -1;
    return best >= 0;
}

int ash_i_re_exec(ash_re *re, const char *s, size_t n, size_t i, ptrdiff_t *cap) {
    const inst *const first = PROG(re);
    const size_t from = i, m = re->lit.n;
    const int once = first->op == I_ASSERT && (first->a == A_START || (first->a == A_BOL && !(re->flags & RE_MULTILINE)));
    int r;
    re->seen.n = 0;
    re->steps += (n - MIN(from, n)) / 64;
    for (; i <= n; i++) {
        if (once && i) return 0;
        if (m) {
            const char *const p = (const char *)memchr(s + i, re->lit.p[0], n - i);
            if (!p || n - (i = (size_t)(p - s)) < m) return 0;
            if (memcmp(p, re->lit.p, m)) continue;
            if (re->whole) {
                for (r = 2; cap && r < 2 * RE_GROUPS; r++) cap[r] = -1;
                if (cap) cap[0] = (ptrdiff_t)i, cap[1] = (ptrdiff_t)(i + m);
                return 1;
            }
        }
        if ((r = run(re, s, n, from, i, cap)) != 0) return r;
        if (i < n && (uint8_t)s[i] >= 128) {
            const char *p = s + i;
            ash_i_char(&p, s + n);
            i = (size_t)(p - s) - 1;
        }
    }
    return 0;
}
