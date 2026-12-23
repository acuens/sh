/*
 * ash_arith.c - $((...)), ((...)), let, a[i]: 64-bit integers with C's operators. Sums and products
 * wrap around as in every shell; dividing by 0 and INT64_MIN / -1 are errors, never a trap.
 */
#include "ash_internal.h"

enum { A_END = 0, A_NUM = 256, A_NAME, A_POW, A_SHL, A_SHR, A_LE, A_GE, A_EQ, A_NE, A_LAND, A_LOR, A_INC2, A_DEC2, A_SET };
enum { MAX_NEST = 200, MAX_VARS = 32 };

typedef struct arith {
    ash_shell *sh;
    const char *text, *p, *last; /* last: where the token ahead starts, or the one before the end */
    int t, set;                  /* the token; A_SET: the operator in front of =, or 0 */
    int64_t num;
    const char *name;
    size_t name_n;
    int skip; /* the value is not wanted: right of 0 && */
    int nest, vars;
    int err;
    const char *lv; /* what was read last is this variable, and nothing else */
    size_t lv_n;
    int64_t lv_i;
    int lv_at; /* it has an index */
} arith;

static int64_t comma(arith *a);
static int64_t assign(arith *a);

static int64_t fail(arith *a, const char *why) {
    if (!a->err) ash_i_warn(a->sh, "%s: %s (error token is \"%s\")", a->text, why, a->last);
    a->err = 1;
    a->t = A_END;
    return 0;
}

static void number(arith *a) {
    const char *p = a->p;
    uint64_t v = 0;
    unsigned base = 10;
    if (*p == '0') {
        base = 8;
        if (p[1] == 'x' || p[1] == 'X') base = 16, p += 2;
    } else {
        const char *q = p;
        unsigned b = 0;
        while (IS_DIGIT(*q) && b < 100) b = b * 10 + (unsigned)(*q++ - '0');
        if (*q == '#') {
            base = b, p = q + 1;
            if (b < 2 || b > 64) {
                fail(a, "invalid arithmetic base");
                return;
            }
        }
    }
    for (; IS_NAME(*p) || (*p == '@' && base > 62); p++) {
        const int c = *p;
        const unsigned d = IS_DIGIT(c) ? (unsigned)(c - '0') : IS_LOWER(c) ? (unsigned)(c - 'a') + 10 : IS_UPPER(c) ? (unsigned)(c - 'A') + (base <= 36 ? 10 : 36) : c == '@' ? 62 : 63;
        if (d >= base) {
            fail(a, "value too great for base");
            return;
        }
        v = v * base + d;
    }
    a->p = p;
    a->num = (int64_t)v;
    a->t = A_NUM;
}

static void next(arith *a) {
    static const struct {
        char s[3];
        short t;
    } TWO[] = {{"**", A_POW}, {"<<", A_SHL}, {">>", A_SHR}, {"<=", A_LE}, {">=", A_GE}, {"==", A_EQ}, {"!=", A_NE}, {"&&", A_LAND}, {"||", A_LOR}, {"++", A_INC2}, {"--", A_DEC2}};
    const char *p;
    size_t i;
    if (a->err) return;
    while (IS_SPACE(*a->p)) a->p++;
    p = a->p;
    if (!*p) {
        a->t = A_END;
        return;
    }
    a->last = p;
    if (IS_DIGIT(*p)) {
        number(a);
        return;
    }
    if (IS_NAME1(*p)) {
        a->name = p;
        while (IS_NAME(*p)) p++;
        a->name_n = (size_t)(p - a->name);
        a->p = p, a->t = A_NAME;
        return;
    }
    for (i = 0; i < COUNT(TWO); i++)
        if (p[0] == TWO[i].s[0] && p[1] == TWO[i].s[1]) {
            a->t = TWO[i].t, a->p = p + 2;
            if (*a->p == '=' && (a->t == A_SHL || a->t == A_SHR)) a->set = a->t, a->t = A_SET, a->p++;
            return;
        }
    if (p[1] == '=' && strchr("*/%+-&^|", *p)) {
        a->set = *p, a->t = A_SET, a->p = p + 2;
        return;
    }
    if (*p == '=') {
        a->set = 0, a->t = A_SET, a->p = p + 1;
        return;
    }
    if (!strchr("+-*/%<>!~&|^?:,()[]", *p)) {
        fail(a, "syntax error: invalid arithmetic operator");
        return;
    }
    a->t = (unsigned char)*p, a->p = p + 1;
}

static int64_t eval_text(ash_shell *sh, const char *s, int vars, int *err) {
    arith a;
    int64_t v;
    memset(&a, 0, sizeof a);
    while (IS_SPACE(*s)) s++;
    if (!*s) return 0;
    if (ash_i_spend(sh, strlen(s) + 64)) return *err = 1, 0; /* a=b+b b=c+c c=d+d ... */
    a.sh = sh, a.text = a.p = a.last = s, a.vars = vars;
    next(&a);
    v = comma(&a);
    if (!a.err && a.t != A_END) fail(&a, "syntax error in expression");
    *err |= a.err;
    return v;
}

static int64_t get(arith *a) {
    char *name = ash_i_dup(a->lv, a->lv_n);
    const char *s;
    char *copy;
    int64_t v = 0;
    if (!name) {
        a->err = 1;
        ash_i_oom(a->sh);
        return 0;
    }
    if (a->lv_at) {
        const ash_item *it = ash_i_var(a->sh, name);
        s = it ? ash_i_elem(it, a->lv_i) : NULL;
    } else {
        s = ash_i_get(a->sh, name);
    }
    if (!s && a->sh->opts & O_NOUNSET) {
        ash_i_warn(a->sh, "%s: unbound variable", name);
        a->err = 2;
    }
    ash_i_free(name);
    if (!s || !*s) return 0;
    copy = (char *)(uintptr_t)s + strspn(s, " \t\n");
    copy += *copy == '-' || *copy == '+';
    if (*copy != '0' && ash_i_int(s, &v)) return v; /* 010 is 8 */
    if (a->vars >= MAX_VARS) return fail(a, "expression recursion level exceeded");
    if (!(copy = ash_i_dup(s, strlen(s)))) { /* it may change what it is read from */
        a->err = 1;
        ash_i_oom(a->sh);
        return 0;
    }
    v = eval_text(a->sh, copy, a->vars + 1, &a->err);
    ash_i_free(copy);
    return v;
}
static void put(arith *a, const char *lv, size_t n, int at, int64_t i, int64_t v) {
    char *name = ash_i_dup(lv, n);
    ash_buf b = {0};
    ash_i_puti(&b, v);
    if (!name || b.err) ash_i_oom(a->sh), a->err = 1;
    else if (at ? ash_i_set_at(a->sh, name, i, b.p) : ash_i_set(a->sh, name, b.p)) a->err = 1;
    ash_i_free(name);
    ash_i_bfree(&b);
}

static int64_t apply(arith *a, int op, int64_t x, int64_t y) {
    const uint64_t u = (uint64_t)x, w = (uint64_t)y;
    switch (op) {
        case '+': return (int64_t)(u + w);
        case '-': return (int64_t)(u - w);
        case '*': return (int64_t)(u * w);
        case '/': case '%':
            if (a->skip) return 0;
            if (!y) return fail(a, "division by 0");
            if (y == -1) {
                if (op == '%') return 0;
                return x == INT64_MIN ? fail(a, "division overflow") : -x;
            }
            return op == '/' ? x / y : x % y;
        case A_POW: {
            uint64_t r = 1, b = u, e = w;
            if (a->skip) return 0;
            if (y < 0) return fail(a, "exponent less than 0");
            for (; e; e >>= 1, b *= b)
                if (e & 1) r *= b;
            return (int64_t)r;
        }
        case A_SHL: return (int64_t)(u << (w & 63));
        case A_SHR: return x < 0 ? (int64_t) ~(~u >> (w & 63)) : (int64_t)(u >> (w & 63));
        case '&': return (int64_t)(u & w);
        case '|': return (int64_t)(u | w);
        case '^': return (int64_t)(u ^ w);
        case '<': return x < y;
        case '>': return x > y;
        case A_LE: return x <= y;
        case A_GE: return x >= y;
        case A_EQ: return x == y;
        case A_NE: return x != y;
        default: return 0;
    }
}

static int64_t primary(arith *a) {
    int64_t v = 0;
    a->lv = NULL;
    if (a->t == A_NUM) {
        v = a->num;
        next(a);
        return v;
    }
    if (a->t == '(') {
        next(a);
        v = comma(a);
        a->lv = NULL;
        if (a->t != ')') return fail(a, "missing `)'");
        next(a);
        return v;
    }
    if (a->t == A_NAME) {
        const char *lv = a->name;
        const size_t n = a->name_n;
        int at = 0;
        int64_t i = 0;
        if (*a->p == '[') {
            next(a);
            next(a);
            at = 1;
            i = comma(a);
            if (a->t != ']') return fail(a, "bad array subscript");
        }
        next(a);
        a->lv = lv, a->lv_n = n, a->lv_at = at, a->lv_i = i;
        if (a->skip || a->err || (a->t == A_SET && !a->set)) return 0;
        v = get(a);
        if ((a->t == A_INC2 || a->t == A_DEC2) && !a->err) {
            put(a, lv, n, at, i, apply(a, a->t == A_INC2 ? '+' : '-', v, 1));
            next(a);
            a->lv = NULL;
        }
        return v;
    }
    return fail(a, "syntax error: operand expected");
}

static int64_t unary(arith *a) {
    const int t = a->t;
    int64_t v;
    if (t != '-' && t != '+' && t != '!' && t != '~' && t != A_INC2 && t != A_DEC2) {
        v = primary(a);
        if (a->skip && (a->t == A_INC2 || a->t == A_DEC2) && a->lv) next(a);
        return v;
    }
    if (++a->nest > MAX_NEST) return fail(a, "expression recursion level exceeded");
    next(a);
    v = unary(a);
    a->nest--;
    if (a->err) return 0;
    if (t == A_INC2 || t == A_DEC2) {
        if (a->lv && !a->skip) {
            v = apply(a, t == A_INC2 ? '+' : '-', v, 1);
            put(a, a->lv, a->lv_n, a->lv_at, a->lv_i, v);
        }
    } else {
        v = t == '-' ? (int64_t)(0 - (uint64_t)v) : t == '!' ? !v : t == '~' ? (int64_t)~(uint64_t)v : v;
    }
    a->lv = NULL;
    return v;
}

static int level(int t) {
    switch (t) {
        case A_LOR: return 1;
        case A_LAND: return 2;
        case '|': return 3;
        case '^': return 4;
        case '&': return 5;
        case A_EQ: case A_NE: return 6;
        case '<': case '>': case A_LE: case A_GE: return 7;
        case A_SHL: case A_SHR: return 8;
        case '+': case '-': return 9;
        case '*': case '/': case '%': return 10;
        case A_POW: return 11;
        default: return 0;
    }
}
static int64_t binary(arith *a, int least) {
    int64_t v = unary(a);
    int t, l;
    while (!a->err && (l = level(t = a->t)) >= least && l) {
        int64_t w;
        int skip = 0;
        next(a);
        if (t == A_LAND || t == A_LOR) skip = t == A_LAND ? !v : v != 0;
        if (++a->nest > MAX_NEST) return fail(a, "expression recursion level exceeded");
        a->skip += skip;
        w = binary(a, t == A_POW ? l : l + 1);
        a->skip -= skip;
        a->nest--;
        a->lv = NULL;
        if (a->err) return 0;
        v = t == A_LAND ? v && w : t == A_LOR ? v || w : apply(a, t, v, w);
    }
    return v;
}

static int64_t assign(arith *a) {
    int64_t v;
    if (++a->nest > MAX_NEST) return fail(a, "expression recursion level exceeded");
    v = binary(a, 1);
    if (!a->err && a->t == '?') {
        const int c = v != 0;
        int64_t x, y;
        next(a);
        if (a->t == A_END || a->t == ':') return fail(a, "expression expected");
        a->skip += !c;
        x = comma(a);
        a->skip -= !c;
        if (a->err) return 0;
        if (a->t != ':') return fail(a, "`:' expected for conditional expression");
        next(a);
        a->skip += c;
        y = assign(a);
        a->skip -= c;
        a->lv = NULL;
        v = c ? x : y;
    } else if (!a->err && a->t == A_SET) {
        const char *lv = a->lv;
        const size_t n = a->lv_n;
        const int at = a->lv_at, op = a->set;
        const int64_t i = a->lv_i;
        int64_t w;
        if (!lv) return fail(a, "attempted assignment to non-variable");
        next(a);
        w = assign(a);
        if (a->err) return 0;
        v = op ? apply(a, op, v, w) : w;
        if (!a->skip && !a->err) put(a, lv, n, at, i, v);
        a->lv = NULL;
    }
    a->nest--;
    return v;
}
static int64_t comma(arith *a) {
    int64_t v = assign(a);
    while (!a->err && a->t == ',') {
        next(a);
        v = assign(a);
        a->lv = NULL;
    }
    return v;
}

int ash_i_arith(ash_shell *sh, const char *s, int64_t *v) {
    int err = 0;
    *v = eval_text(sh, s, 0, &err);
    return err;
}
