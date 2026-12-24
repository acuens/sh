/*
 * ash_parse.c - text to a tree. One complete command (what a newline ends) at a time, as shells do it:
 * the next line may depend on what this one did. Nothing is expanded here but {a,b} and {1..3}.
 * An error says what is wrong and leaves for ash_i_parse at once; all memory belongs to the program
 * that is being made, so nothing is lost on the way.
 */
#include "ash_internal.h"

enum { K_EOF, K_NL, K_WORD, K_AND, K_OR, K_AMP, K_SEMI, K_DSEMI, K_SEMIAMP, K_DSEMIAMP, K_PIPE, K_PIPEAMP, K_LP, K_RP, K_REDIR };
enum { W_WORD, W_RE, W_DQ, W_HERE, W_ARG, W_PAT, W_SUBSTR, W_INDEX, W_ARITH, W_ARITH1 };
enum { MAX_BRACE = 100000, MAX_BRACE_ATOMS = 1 << 22, MAX_WASTE = 1 << 22 };
/* reserved words: those that begin a command, those that end a list, the others */
ASH_TABLE(char) WORDS[] = "{\0if\0for\0case\0while\0until\0[[\0function\0then\0elif\0else\0fi\0do\0done\0esac\0}\0!\0]]\0in\0time\0-p\0";
enum { R_LBRACE, R_IF, R_FOR, R_CASE, R_WHILE, R_UNTIL, R_COND, R_FUNCTION, R_THEN, R_ELIF, R_ELSE, R_FI, R_DO, R_DONE, R_ESAC, R_RBRACE, R_NOT, R_CONDEND, R_INTO, R_TIME, R_POSIX };

#define AT(k) at(p, k)
static int at(const ash_parser *p, size_t k) { return k < p->n ? p->s[k] : 0; }

static void next(ash_parser *p);
static int alias(ash_parser *p);
static const char *source(ash_parser *p, size_t from, size_t to);
static ash_word *word(ash_parser *p, int mode, int q);
static ash_node *list(ash_parser *p, int nl);
static ash_node *command(ash_parser *p);

void ash_i_prog_unref(ash_prog *p) {
    if (!p || A_DEC(&p->refs)) return;
    ash_i_bfree(&p->text);
    ash_i_bfree(&p->atoms);
    ash_i_afree(&p->mem);
    ash_i_free(p);
}

/* ------------------------------------------------------------------ errors */

static ASH_NORETURN void fail(ash_parser *p) {
    p->err = 1;
    ASH_THROW(*p->out);
}
static ASH_NORETURN void nomem(ash_parser *p) {
    ash_i_oom(p->sh);
    fail(p);
}
static void tell(ash_parser *p, int line, const char *fmt, ...) {
    ash_shell *const sh = p->sh;
    const int l = sh->line;
    ash_buf t = {0};
    va_list ap;
    if (p->quiet) return;
    va_start(ap, fmt);
    ash_i_vfmt(&t, fmt, ap);
    va_end(ap);
    sh->line = line;
    if (sh->what && !sh->interactive) ash_i_say(sh, "%s: %s: line %d: %s", sh->file ? sh->file : sh->arg0, sh->what, line, ash_i_str(&t));
    else ash_i_warn(sh, "%s", ash_i_str(&t));
    sh->line = l;
    ash_i_bfree(&t);
}
static ASH_NORETURN void at_end(ash_parser *p, int line, int close) {
    p->incomplete = 1;
    tell(p, line, close ? "unexpected EOF while looking for matching `%c'" : "syntax error: unexpected end of file", close);
    fail(p);
}
static const char *adup(ash_parser *p, const char *s, size_t n);
static int ends(const ash_parser *p) { /* 1: the text ends with a line. When it ends with an alias it does not, whatever that stands for */
    const ash_shell *const sh = p->sh;
    return p->n && (sh->act_n == p->act0 || sh->act[p->act0].rest) && p->s[p->n - 1] == '\n';
}
/* A line ends at i. All that an alias stands for is on the line of its name: the text of the outermost one ends where as
 * many bytes are left as there were behind it. */
static void line_end(ash_parser *p, size_t i) {
    const ash_shell *const sh = p->sh;
    p->line += sh->act_n == p->act0 || p->n - i <= sh->act[p->act0].rest;
}
static ASH_NORETURN void unexpected(ash_parser *p) {
    size_t a = p->tok_at, e = a;
    const char *s;
    if (p->tok == K_EOF) at_end(p, p->line + !ends(p), 0); /* as if it were on a line of its own */
    while (e < p->n && p->s[e] != '\n') e++;
    tell(p, p->tok_line, "syntax error near unexpected token `%s'", p->tok == K_NL ? "newline" : adup(p, p->s + p->tok_at, p->i - p->tok_at));
    for (s = source(p, 0, e); a && s[a - 1] != '\n'; a--) {
    }
    tell(p, p->tok_line, "`%s'", s + a);
    fail(p);
}
/* Text read twice, or searched for what was not there: bounded, or 64 times $(( would take for ever. */
static void limit(ash_parser *p) { p->quiet = 0, p->prog->waste = MAX_WASTE + 1; } /* no other way to read it will do: said at once */
static void waste(ash_parser *p, size_t n) {
    if ((p->prog->waste += n) <= MAX_WASTE) return;
    limit(p);
    tell(p, p->line, "syntax error: too complex");
    fail(p);
}
static void enter(ash_parser *p) {
    if (p->depth++ < ASH_MAX_PARSE_DEPTH) return;
    limit(p);
    tell(p, p->line, "syntax error: more than %d commands and substitutions inside each other", ASH_MAX_PARSE_DEPTH);
    fail(p);
}

/* ------------------------------------------------------------------ pieces of a tree */

static void *anew(ash_parser *p, size_t n) {
    void *const r = ash_i_anew(&p->prog->mem, n);
    if (!r) nomem(p);
    return r;
}
static const char *adup(ash_parser *p, const char *s, size_t n) {
    char *const r = (char *)anew(p, n + 1);
    if (n) memcpy(r, s, n);
    return r;
}
static ash_node *node(ash_parser *p, int type) {
    ash_node *const n = (ash_node *)anew(p, sizeof *n);
    n->type = (uint8_t)type, n->line = p->tok_line;
    return n;
}

typedef struct build { /* a word under way; its last piece is what p->prog->text has from here on */
    size_t from;
    int q, any;
    ash_part *first, **end;
} build;
static void begin(ash_parser *p, build *b) {
    memset(b, 0, sizeof *b);
    b->from = p->prog->text.n, b->end = &b->first;
}
static ash_part *part(ash_parser *p, build *b, int type, int q);
static void cut(ash_parser *p, build *b) {
    ash_buf *const t = &p->prog->text;
    ash_part *l;
    if (!b->any) return;
    if (t->err) nomem(p);
    b->any = 0;
    l = part(p, b, PT_LIT, b->q);
    l->n = (uint32_t)(t->n - b->from), l->s = adup(p, ash_i_str(t) + b->from, l->n);
    t->n = b->from;
}
static ash_part *part(ash_parser *p, build *b, int type, int q) {
    ash_part *t;
    cut(p, b);
    t = (ash_part *)anew(p, sizeof *t);
    t->type = (uint8_t)type, t->q = (uint8_t)q;
    *b->end = t;
    b->end = &t->next;
    return t;
}
static void lit(ash_parser *p, build *b, const char *s, size_t n, int q) {
    if (b->q != q) cut(p, b);
    b->q = q, b->any = 1;
    ash_i_put(&p->prog->text, s, n);
}
static ash_word *built(ash_parser *p, build *b) {
    ash_word *const w = (ash_word *)anew(p, sizeof *w);
    cut(p, b);
    w->p = b->first;
    if (w->p && !w->p->next && w->p->type == PT_LIT && !w->p->q) w->lit = w->p->s;
    return w;
}

/* ------------------------------------------------------------------ $ and ` */

/* back to k in everything but where in the text it is, which may be another one by now */
static void back_to(ash_parser *p, ash_parser *k) {
    k->i = p->i, k->line = p->line, k->s = p->s, k->n = p->n, k->own = p->own, k->seg = p->seg, k->pieces = p->pieces, k->saw = p->saw;
    *p = *k;
}
static void inner(ash_parser *k) { /* a text of its own */
    k->i = k->seg = 0, k->own = NULL, k->pieces = NULL, k->inner = 1, k->blank = 0, k->act0 = k->sh->act_n;
}
static void outer(ash_parser *p, const ash_parser *k) { p->saw |= k->saw, p->sh->act_n = k->act0; } /* that text is read */
static ash_node *subst(ash_parser *p) { /* behind $( or <( */
    ash_parser k = *p;
    ash_node *n;
    enter(p);
    p->here = NULL, p->no_as = p->re_next = 0;
    next(p);
    n = list(p, 1);
    if (p->tok == K_EOF) at_end(p, p->line, ')');
    if (p->tok != K_RP) unexpected(p);
    back_to(p, &k);
    return n;
}
static void backtick(ash_parser *p, build *b, int q, int dq) {
    ash_buf *const t = &p->prog->text;
    ash_parser k;
    ash_part *t2;
    size_t from;
    t2 = part(p, b, PT_CMD, q);
    enter(p);
    k = *p;
    for (from = t->n, p->i++;; p->i++) {
        int c = AT(p->i);
        if (p->i >= p->n) at_end(p, k.line, '`');
        if (c == '`') break;
        if (c == '\n') line_end(p, p->i);
        if (c == '\\') {
            const int d = AT(p->i + 1);
            if (d == '`' || d == '\\' || d == '$' || (dq && d == '"')) c = d, p->i++;
        }
        ash_i_putc(t, c);
    }
    p->i++, p->depth--;
    if (t->err) nomem(p);
    k.s = adup(p, ash_i_str(t) + from, k.n = t->n - from);
    inner(&k);
    t->n = from;
    k.here = NULL, k.no_as = k.re_next = 0;
    next(&k);
    t2->cmd = list(&k, 1);
    if (k.tok != K_EOF) unexpected(&k);
    outer(p, &k);
}
/* $((...)) and ((...)), at what is inside; NULL: it does not end in )), so it is something else */
static ash_word *arith(ash_parser *p, size_t skip) {
    const ash_parser k = *p;
    const size_t from = p->i + skip;
    ash_word *w = NULL;
    jmp_buf here;
    p->out = &here, p->quiet = p->dry = 1, p->saw = 0, p->i = from;
    if (!ASH_CATCH(here)) {
        enter(p);
        w = word(p, W_ARITH, 1);
        if (p->saw && !k.dry) { /* a command inside of it begins with an alias: now for good */
            *p = k;
            p->prog->text.n = p->text_n, p->i = from;
            enter(p);
            w = word(p, W_ARITH, 1);
        }
        p->out = k.out, p->quiet = k.quiet, p->dry = k.dry, p->saw |= k.saw, p->depth = k.depth;
        return w;
    }
    w = NULL;
    p->out = k.out;
    if (p->sh->stop || p->prog->waste > MAX_WASTE) fail(p);
    skip = p->i - k.i + 64; /* an attempt has its price */
    *p = k;
    p->prog->text.n = p->text_n;
    waste(p, skip);
    return w;
}

static int in(const char *set, int c) { return c && strchr(set, c); }
static int is_special(int c) { return in("@*#?-$!", c); }
static size_t name_end(ash_parser *p, size_t i) {
    const int c = AT(i);
    if (IS_NAME1(c)) {
        while (IS_NAME(AT(i))) i++;
        return i;
    }
    return i + (IS_DIGIT(c) || is_special(c));
}
/* at ${ */
static void braces(ash_parser *p, build *b, int q) {
    ash_part *const t = part(p, b, PT_VAR, q);
    const size_t from = p->i;
    const int line = p->line;
    size_t i = from + 2;
    int c = AT(i), d = AT(i + 1), depth = 1;
    enter(p);
    if (c == '#' && d != '}' && (IS_NAME(d) || (is_special(d) && AT(i + 2) == '}'))) t->len = 1, i++;
    else if (c == '!' && IS_NAME(d)) t->ind = 1, i++;
    p->i = name_end(p, i);
    if (IS_DIGIT(AT(i)))
        while (IS_DIGIT(AT(p->i))) p->i++;
    t->s = adup(p, p->s + i, p->i - i), t->n = (uint32_t)(p->i - i);
    if (!t->n) goto bad;
    if (AT(p->i) == '[' && IS_NAME1(*t->s)) {
        c = AT(++p->i);
        if ((c == '@' || c == '*') && AT(p->i + 1) == ']') {
            t->idx = (ash_word *)anew(p, sizeof *t->idx), t->idx->lit = c == '@' ? "@" : "*";
            p->i += 2;
        } else {
            t->idx = word(p, W_INDEX, 0);
        }
    }
    if (p->i >= p->n) at_end(p, line, '}');
    c = AT(p->i++), d = AT(p->i);
    if (c == '}') goto out;
    if (t->len) goto bad;
    if (t->ind && (c == '*' || c == '@') && d == '}') { /* ${!prefix*} */
        t->op = (uint8_t)c, p->i++;
        goto out;
    }
    if (c == ':' && in("-=?+", d)) t->colon = 1, c = d, p->i++;
    t->op = (uint8_t)c;
    if (in("-=?+", c)) {
        t->arg = word(p, W_ARG, q);
    } else if (in("#%^,", c)) {
        if (d == c) t->op = (uint8_t)(c == '#' ? 'L' : c == '%' ? 'R' : c == '^' ? 'U' : 'D'), p->i++;
        t->arg = word(p, W_ARG, 0);
    } else if (c == '/') {
        if (d == '/' || d == '#' || d == '%') t->op = (uint8_t)(d == '/' ? 'A' : d == '#' ? 'B' : 'E'), p->i++;
        t->arg = word(p, W_PAT, 0);
        if (AT(p->i++) == '/') t->arg2 = word(p, W_ARG, 0);
    } else if (c == ':') {
        t->arg = word(p, W_SUBSTR, 1);
        if (AT(p->i++) == ':') {
            t->arg2 = word(p, W_SUBSTR, 1);
            if (AT(p->i++) == ':') goto bad;
        }
    } else {
        p->i--;
    bad: /* an error only if it is ever expanded */
        for (; depth; p->i++) {
            c = AT(p->i);
            if (p->i >= p->n) at_end(p, line, '}');
            if (c == '{') depth++;
            if (c == '}') depth--;
            if (c == '\n') line_end(p, p->i);
        }
        t->op = '!', t->idx = NULL;
        t->s = source(p, from, p->i);
    }
out:
    p->depth--;
}
/* to the ' that ends what began at line; how: 0, or '$' for $'...' */
static void quoted(ash_parser *p, build *b, int how) {
    const char *const s = p->s;
    const int line = p->line;
    const size_t from = ++p->i;
    for (; AT(p->i) != '\'' || p->i >= p->n; p->i++) {
        if (p->i >= p->n) at_end(p, line, '\'');
        if (how && s[p->i] == '\\' && p->i + 1 < p->n) p->i++;
        if (s[p->i] == '\n') line_end(p, p->i);
    }
    lit(p, b, "", 0, 1);
    if (how) {
        ash_buf *const t = &p->prog->text;
        const size_t at = t->n;
        ash_i_ansi(t, s + from, p->i - from, '$');
        t->n = at + strlen(ash_i_str(t) + at); /* \0 ends it */
    } else {
        lit(p, b, s + from, p->i - from, 1);
    }
    p->i++;
}
static void dollar(ash_parser *p, build *b, int q, int mode) {
    const size_t i = p->i + 1;
    const int c = AT(i);
    ash_part *t;
    ash_word *w;
    if (c == '(') {
        cut(p, b);
        p->text_n = p->prog->text.n;
        if (AT(i + 1) == '(' && (w = arith(p, 3)) != NULL) {
            t = part(p, b, PT_ARITH, q), t->arg = w;
            return;
        }
        p->i += 2;
        t = part(p, b, PT_CMD, q), t->cmd = subst(p);
    } else if (c == '{') {
        braces(p, b, q);
    } else if ((c == '\'' || c == '"') && !q && mode < W_ARITH) {
        p->i++;
        if (c == '\'') quoted(p, b, '$');
    } else if ((p->i = name_end(p, i)) == i) {
        lit(p, b, "$", 1, q);
    } else {
        t = part(p, b, PT_VAR, q), t->s = adup(p, p->s + i, p->i - i), t->n = (uint32_t)(p->i - i);
    }
}

/* ------------------------------------------------------------------ words */

static int is_meta(int c) { return in(" \t\n|&;()<>", c); }

static ash_word *word(ash_parser *p, int mode, int q) {
    ASH_TABLE(char) STOP[][12] = {" \t\n|&;()<>", " \t\n)", "\"", "", "}", "}/", "}:", "]", ")", ";)"}, CLOSE[] = "  \" }}}]))", OPEN[] = " (    ([((", TAKES[] = "0010100121";
    build b;
    int depth = 0, tern = 0;
    const int line = p->line, isarith = mode >= W_ARITH, open = OPEN[mode];
    begin(p, &b);
    for (;;) {
        const char *const s = p->s;
        const int c = AT(p->i), d = AT(p->i + 1);
        size_t j = p->i + 1;
        if (p->i >= p->n) {
            if (mode > W_RE && mode != W_HERE) at_end(p, isarith ? p->line : line, CLOSE[mode]);
            break;
        }
        if (open != ' ' && c == open) {
            depth++;
        } else if (depth && c == (open == '[' ? ']' : ')')) {
            depth--;
        } else if (!depth && in(STOP[mode], c)) {
            if (mode == W_WORD && (c == '<' || c == '>') && d == '(') {
                ash_part *const t = part(p, &b, PT_PROC, 0);
                p->i += 2;
                t->op = (uint8_t)c, t->cmd = subst(p);
                continue;
            }
            if (isarith && c == ')' && (mode == W_ARITH1 || d != ')')) {
                tell(p, p->line, "syntax error near unexpected token `)'");
                fail(p);
            }
            if (!(mode == W_SUBSTR && c == ':' && tern--) && !(mode == W_PAT && c == '/' && !b.first && !b.any)) {
                p->i += (size_t)(TAKES[mode] - '0');
                break;
            }
        } else if (!depth && c == '?') {
            tern++;
        }
        if (c == '\\') {
            p->i += 1 + (j < p->n);
            if (j >= p->n) lit(p, &b, "\\", 1, q);
            else if (d == '\n') line_end(p, j);
            else if (q && !(d == '$' || d == '`' || d == '\\' || (d == '"' && mode != W_HERE) || (d == '}' && mode == W_ARG))) lit(p, &b, s + j - 1, 2, 1);
            else if (mode == W_RE && (IS_ALNUM(d) || d == '<' || d == '>')) lit(p, &b, s + j - 1, 2, 0);
            else lit(p, &b, s + j, 1, 1);
        } else if (c == '\'' && !q && !isarith) {
            quoted(p, &b, 0);
        } else if (c == '"' && mode != W_HERE) {
            p->i++;
            if (!isarith && !q) {
                cut(p, &b);
                *b.end = word(p, W_DQ, 1)->p;
                while (*b.end) b.end = &(*b.end)->next;
            }
        } else if (c == '$') {
            dollar(p, &b, q, mode);
        } else if (c == '`') {
            backtick(p, &b, q, mode == W_DQ);
        } else {
            for (; IS_NAME(AT(j)) || (uint8_t)AT(j) >= 128 || AT(j) == '.' || AT(j) == '-'; j++) {
            }
            if (c == '\n') line_end(p, p->i);
            if (c == '{' && mode == W_WORD) p->brace = 1;
            lit(p, &b, s + p->i, j - p->i, q);
            p->i = j;
        }
    }
    if (mode == W_DQ && !b.first && !b.any) lit(p, &b, "", 0, 1);
    return built(p, &b);
}

/* ------------------------------------------------------------------ {a,b} {1..9..2} */

typedef uintptr_t atom; /* a character that is not quoted; from 256 on: any other ash_part */
typedef struct brace {
    ash_parser *p;
    ash_buf *b; /* p->prog->atoms */
    ash_word **end;
    size_t count, atoms;
} brace;
#define A(k) (((atom *)(void *)x->b->p)[k])

static void atoms(brace *x, const void *v, size_t n) {
    (void)ash_i_spend(x->p->sh, n * 4);
    if ((x->atoms += n) > MAX_BRACE_ATOMS) {
        tell(x->p, x->p->line, "brace expansion: more than %d words", (int)MAX_BRACE);
        fail(x->p);
    }
    if (ash_i_room(x->b, n * sizeof(atom))) nomem(x->p);
    if (v) memcpy(x->b->p + x->b->n, v, n * sizeof(atom)), x->b->n += n * sizeof(atom);
}
static void copy(brace *x, size_t from, size_t to) {
    atoms(x, NULL, to - from);
    atoms(x, &A(from), to - from);
}
/* a number, or a letter */
static int range_end(brace *x, size_t from, size_t to, int64_t *v, int *width) {
    char t[24];
    size_t i;
    const size_t n = to - from;
    if (!n || n >= sizeof t) return 0;
    for (i = 0; i < n; i++) t[i] = (char)(A(from + i) < 128 ? A(from + i) : 0);
    t[n] = 0;
    *width = 0, *v = t[0];
    if (n == 1 && IS_ALPHA(t[0])) return 2;
    if (t[t[0] == '-'] == '0' && n > 1u + (t[0] == '-')) *width = (int)n;
    return ash_i_int(t, v) && *v > INT64_MIN / 4 && *v < INT64_MAX / 4;
}
/* the word that atoms has from at on; in front of from there is nothing more to do */
static void brace_do(brace *x, size_t at, size_t from) {
    ash_parser *const p = x->p;
    const size_t n = x->b->n / sizeof(atom);
    size_t i, j, k;
    build b;
    enter(p);
    if (++x->count > MAX_BRACE) x->atoms = MAX_BRACE_ATOMS;
    atoms(x, NULL, 1);
    A(n) = 0;
    for (i = from; i < n; i++) {
        size_t commas = 0, dots = 0, depth = 0, s = i + 1;
        if (A(i) != '{') continue;
        for (j = s; j < n && (depth || A(j) != '}'); j++) {
            if (A(j) == '{') depth++;
            if (A(j) == '}') depth--;
            if (depth) continue;
            if (A(j) == ',') commas++;
            if (A(j) == '.' && A(j + 1) == '.' && !dots) dots = j;
        }
        waste(p, j - i);
        if (j == n) continue;
        for (k = s; commas && k <= j; k++) {
            if (A(k) == '{') depth++;
            if (k < j && (A(k) == '}' ? depth-- : depth || A(k) != ',')) continue;
            copy(x, at, i), copy(x, s, k), copy(x, j + 1, n);
            brace_do(x, n, n + i - at);
            x->b->n = n * sizeof(atom);
            s = k + 1;
        }
        if (dots && !commas) {
            int64_t u, v, step = 1;
            int wu, wv, kind;
            for (k = dots + 2; k < j && (A(k) != '.' || A(k + 1) != '.'); k++) {
            }
            if (!(kind = range_end(x, s, dots, &u, &wu)) || kind != range_end(x, dots + 2, k, &v, &wv)) continue;
            if (k < j && range_end(x, k + 2, j, &step, &(int){0}) != 1) continue;
            if (step < 0) step = -step;
            if (!step) step = 1;
            for (;; u += u <= v ? step : -step) {
                ash_buf *const t = &p->prog->text;
                const size_t text = t->n;
                if (kind == 2) ash_i_putc(t, (int)u);
                else ash_i_fmt(t, "%0*l", MAX(wu, wv), u);
                if (t->err) nomem(p);
                copy(x, at, i);
                for (k = text; k < t->n; k++) atoms(x, &(atom){(uint8_t)t->p[k]}, 1);
                t->n = text;
                copy(x, j + 1, n);
                brace_do(x, n, n + i - at);
                x->b->n = n * sizeof(atom);
                if ((u <= v ? v - u : u - v) < step) break;
            }
            commas = 1;
        }
        if (commas) goto out;
    }
    begin(p, &b);
    for (i = at; i < n; i++) {
        const char c = (char)A(i);
        ash_part *t;
        if (A(i) < 256) {
            lit(p, &b, &c, 1, 0);
        } else {
            t = part(p, &b, 0, 0);
            *t = *(const ash_part *)A(i);
            t->next = NULL;
        }
    }
    cut(p, &b);
    if (b.first) *x->end = built(p, &b), x->end = &(*x->end)->next; /* {a,} as a whole gives one word */
out:
    p->depth--;
}
/* appends w, or the words it stands for */
static ash_word **add_word(ash_parser *p, ash_word **end, ash_word *w, int may_brace) {
    brace x;
    const ash_part *t;
    size_t k;
    *end = w;
    if (!may_brace) return &w->next;
    x.p = p, x.b = &p->prog->atoms, x.end = end, x.count = x.atoms = 0, x.b->n = 0;
    for (t = w->p; t; t = t->next) {
        const int plain = t->type == PT_LIT && !t->q;
        for (k = 0; k < (plain ? t->n : 1); k++) atoms(&x, &(atom){plain ? (uint8_t)t->s[k] : (atom)t}, 1);
    }
    *end = NULL;
    brace_do(&x, 0, 0);
    return x.end;
}

/* ------------------------------------------------------------------ here-documents */

static void read_here(ash_parser *p) {
    ash_redir *h;
    int at = p->tok_line; /* where the command is, or what ended the one before */
    for (h = p->here; h; h = h->later, at = p->line - 1) {
        ash_buf *const b = &p->prog->text;
        const size_t from = b->n, len = strlen(h->end);
        int found = 0, open = 0; /* open: the last line has no end */
        ash_parser k = *p;
        while (p->i < p->n && !found) {
            size_t e = p->i, s = p->i, i;
            for (;; e++) { /* a line; joined with the next one by a backslash */
                while (e < p->n && p->s[e] != '\n') e++;
                if (h->quoted || e >= p->n) break;
                for (i = e; i > s && p->s[i - 1] == '\\'; i--) {
                }
                if (((e - i) & 1) == 0) break;
                line_end(p, e);
            }
            while (h->strip && s < e && p->s[s] == '\t') s++;
            found = e - s == len && !memcmp(p->s + s, h->end, len);
            if (!found) ash_i_put(b, p->s + s, e - s), ash_i_putc(b, '\n'), open = e >= p->n;
            p->i = e + (e < p->n);
            if (e < p->n) line_end(p, e);
        }
        if (b->err) nomem(p);
        if (!found) {
            if (p->quiet) at_end(p, at, 0);
            tell(p, p->line - ends(p), "warning: here-document at line %d delimited by end-of-file (wanted `%s')", at, h->end);
            b->n -= (size_t)open;
        }
        k.s = adup(p, ash_i_str(b) + from, k.n = b->n - from);
        inner(&k);
        b->n = from;
        if (h->quoted) {
            build x;
            begin(p, &x);
            lit(p, &x, k.s, k.n, 1);
            h->w = built(p, &x);
        } else {
            h->w = word(&k, W_HERE, 1);
            outer(p, &k);
        }
    }
    p->here = NULL;
}

/* ------------------------------------------------------------------ tokens */

/* where the ] is that belongs to the [ at i, if = or += follows; 0: it is no element */
static size_t subscript(ash_parser *p, size_t i) {
    const size_t from = i;
    int depth = 0, q = 0;
    for (; i < p->n && AT(i) != '\n'; i++) {
        const int c = AT(i);
        if (c == '\\' && q != '\'') i++;
        else if (q ? c == q : c == '\'' || c == '"') q = q ? 0 : c;
        else if (!q && c == '[') depth++;
        else if (!q && c == ']' && --depth == 0) return AT(i + 1) == '=' || (AT(i + 1) == '+' && AT(i + 2) == '=') ? i : 0;
    }
    waste(p, i - from);
    return 0;
}
static int blanks(ash_parser *p) { /* what comes behind them */
    for (;; p->i++) {
        const int c = AT(p->i), d = AT(p->i + 1);
        if (c == '\\' && d == '\n') line_end(p, ++p->i);
        else if (c == '#')
            while (p->i + 1 < p->n && AT(p->i + 1) != '\n') p->i++;
        else if (c != ' ' && c != '\t' && !(c == '\r' && d == '\n')) return c;
    }
}
static int assignment(ash_parser *p) {
    const size_t from = p->i;
    size_t j = name_end(p, from), k;
    const int line = p->line;
    ash_assign *a;
    ash_word **end;
    if (AT(j) == '[' ? !subscript(p, j) : AT(j) != '=' && !(AT(j) == '+' && AT(j + 1) == '=')) return 0;
    a = (ash_assign *)anew(p, sizeof *a), p->word = (ash_word *)anew(p, sizeof *p->word);
    a->name = adup(p, p->s + from, j - from);
    p->i = j;
    if (AT(j) == '[') p->i++, a->idx = word(p, W_INDEX, 0);
    if (AT(p->i) == '+') a->append = 1, p->i++;
    p->i++; /* = */
    p->as = p->word->as = a;
    if (AT(p->i) != '(' || a->idx) {
        a->val = word(p, W_WORD, 0);
        return 1;
    }
    a->is_arr = 1, end = &a->arr;
    for (p->i++;;) {
        ash_word *w, *x = NULL;
        const int c = blanks(p);
        p->tok_at = p->i, p->tok_line = p->line;
        if (p->i >= p->n) at_end(p, line, ')');
        if (c == ')') break;
        if (c == '\n') {
            line_end(p, p->i++);
            continue;
        }
        if (c == '[' && (k = subscript(p, p->i)) != 0 && AT(k + 1) == '=') p->i++, x = word(p, W_INDEX, 0), p->i++;
        p->brace = 0;
        w = word(p, W_WORD, 0);
        if (p->i == p->tok_at) { /* a ; or the like */
            p->i++, p->tok = K_WORD;
            unexpected(p);
        }
        w->idx = x;
        end = add_word(p, end, w, p->brace && !x);
    }
    p->i++;
    return 1;
}

static void next(ash_parser *p) {
    ASH_TABLE(char) OPS[] = "&&\0&>>\0&>\0&\0||\0|&\0|\0;;&\0;;\0;&\0;\0(\0)\0<<<\0<<\0<&\0<>\0<\0>>\0>&\0>|\0>\0";
    enum { RED = 32 };
    ASH_TABLE(uint8_t) WHAT[] = {K_AND, RED + R_BOTHAPPEND, RED + R_BOTH, K_AMP, K_OR, K_PIPEAMP, K_PIPE, K_DSEMIAMP, K_DSEMI, K_SEMIAMP, K_SEMI, K_LP, K_RP,
                                   RED + R_HERESTR, RED + R_HERE, RED + R_DUPIN, RED + R_RDWR, RED + R_IN, RED + R_APPEND, RED + R_DUPOUT, RED + R_CLOBBER, RED + R_OUT};
    const char *o = OPS;
    int c, k;
    size_t j;
    p->prev_end = p->i;
    p->word = NULL, p->as = NULL, p->brace = 0, p->kw = p->io = -1;
    c = blanks(p);
    p->tok_at = j = p->i, p->tok_line = p->line, p->tok = K_WORD;
    if (j >= p->n || c == '\n') {
        p->tok = j >= p->n ? K_EOF : K_NL;
        if (p->tok == K_NL) line_end(p, p->i++);
        if (p->here) read_here(p);
        return;
    }
    if (p->re_next) {
        p->re_next = 0;
        p->word = word(p, W_RE, 0);
        return;
    }
    while (IS_DIGIT(AT(j))) j++;
    if (j - p->i - 1 < 3 && (AT(j) == '<' || AT(j) == '>') && AT(j + 1) != '(')
        for (p->io = 0; p->i < j; p->i++) p->io = p->io * 10 + AT(p->i) - '0';
    c = AT(p->i);
    if (is_meta(c) && ((c != '<' && c != '>') || AT(p->i + 1) != '(')) {
        for (k = 0;; k++, o += strlen(o) + 1) {
            for (j = 0; o[j] && o[j] == AT(p->i + j); j++) {
            }
            if (!o[j]) break;
        }
        p->i += j;
        p->tok = WHAT[k] < RED ? WHAT[k] : K_REDIR, p->rop = WHAT[k] & (RED - 1);
        return;
    }
    if (!p->no_as && IS_NAME1(c) && assignment(p)) return;
    p->word = word(p, W_WORD, 0);
    if (p->word->lit) p->kw = ash_i_index(WORDS, p->word->lit, p->word->p->n);
}
static void plain_next(ash_parser *p) { /* a word that is never an assignment */
    const int no_as = p->no_as;
    p->no_as = 1;
    next(p);
    p->no_as = no_as;
}
static void expect(ash_parser *p, int kw) {
    if (p->kw != kw) unexpected(p);
    next(p);
}
static void expect_tok(ash_parser *p, int tok) {
    if (p->tok != tok) unexpected(p);
}
static void newlines(ash_parser *p) {
    while (p->tok == K_NL) next(p);
}
static const char *source(ash_parser *p, size_t from, size_t to) {
    char *r;
    const ash_piece *t;
    if (from >= p->seg) return adup(p, p->s + from, to - from);
    r = (char *)anew(p, to - from + 1);
    if (to > p->seg) memcpy(r + (p->seg - from), p->s + p->seg, to - p->seg);
    for (t = p->pieces; t && t->from + t->n > from; t = t->prev) {
        const size_t a = MAX(from, t->from), e = MIN(to, t->from + t->n);
        if (a < e) memcpy(r + (a - from), t->s + (a - t->from), e - a);
    }
    return r;
}

/* The word ahead is an alias: what it stands for is read in its place, and what follows is ahead then. The
 * text is written in front of what is left, where there is room, for all that is read already is copied into
 * a piece: a text costs its length once, however many aliases are in it. Offsets go on as if it had been
 * there from the start. An alias is not looked at inside its own text, which reaches to where as many bytes
 * are left as there were behind the word. */
static int alias(ash_parser *p) {
    ash_shell *const sh = p->sh;
    const size_t at = p->tok_at, rest = p->n - p->i, end = p->prev_end;
    const ash_item *a;
    size_t m, have;
    char *s;
    int k;
    if (!sh->aliases.n || !(sh->shopts & S_ALIASES) || p->tok != K_WORD || p->kw >= 0 || p->as || !p->word->lit) return 0;
    if (!(a = ash_i_find(&sh->aliases, p->word->lit))) return 0;
    while (sh->act_n > p->act0 && p->n - at <= sh->act[sh->act_n - 1].rest) sh->act_n--;
    for (k = p->act0; k < sh->act_n; k++)
        if (sh->act[k].id == a->id) return 0;
    if (p->dry) return p->saw = 1, 0;
    m = strlen(a->val);
    waste(p, m + 16);
    if (sh->act_n == sh->act_cap) {
        const int cap = sh->act_cap ? sh->act_cap * 2 : 8;
        ash_active *const v = (ash_active *)ash_i_realloc(sh->act, (size_t)cap * sizeof *v);
        if (!v) nomem(p);
        sh->act = v, sh->act_cap = cap;
    }
    sh->act[sh->act_n].id = a->id, sh->act[sh->act_n++].rest = rest;
    if (at > p->seg) {
        ash_piece *const t = (ash_piece *)anew(p, sizeof *t);
        t->from = p->seg, t->n = at - p->seg, t->s = adup(p, p->s + p->seg, t->n);
        t->prev = p->pieces, p->pieces = t, p->seg = at;
    }
    have = p->own ? (size_t)(p->s - p->own) + p->i : 0;
    if (!p->own || have < at + m) {
        have = at + m + rest + 256;
        if (!(s = (char *)(p->inner ? ash_i_anew(&p->prog->mem, have + rest + 1) : ash_i_alloc(have + rest + 1)))) nomem(p);
        memcpy(s + have, p->s + p->i, rest);
        if (!p->inner) ash_i_free(p->own);
        p->own = s;
    }
    memcpy(p->own + (have - m), a->val, m);
    p->s = p->own + (have - m - at), p->i = at, p->n = at + m + rest;
    if (m && (a->val[m - 1] == ' ' || a->val[m - 1] == '\t')) p->blank = 1, p->next_at = rest;
    next(p);
    p->prev_end = end;
    return 1;
}
static void aliases(ash_parser *p) {
    while (alias(p)) {
    }
}

/* ------------------------------------------------------------------ commands */

static ash_redir *redir(ash_parser *p) {
    ash_redir *const r = (ash_redir *)anew(p, sizeof *r), **h;
    const ash_part *t;
    r->fd = p->io, r->op = (uint8_t)p->rop;
    if (r->op == R_HERE && AT(p->i) == '-') r->strip = 1, p->i++;
    plain_next(p);
    expect_tok(p, K_WORD);
    r->w = p->word;
    if (r->w->p) r->src = source(p, p->tok_at, p->i);
    if (r->op == R_HERE) {
        build b;
        begin(p, &b);
        for (t = r->w->p; t; t = t->next) {
            if (t->q) r->quoted = 1;
            if (t->type != PT_LIT) { /* nothing is expanded there */
                lit(p, &b, r->src, strlen(r->src), 0);
                break;
            }
            lit(p, &b, t->s, t->n, 0);
        }
        r->end = b.any ? built(p, &b)->lit : "";
        for (h = &p->here; *h; h = &(*h)->later) {
        }
        *h = r;
    }
    next(p);
    return r;
}

/* a list that must have something in it */
static ash_node *body(ash_parser *p) {
    ash_node *const n = list(p, 1);
    if (!n) unexpected(p);
    return n;
}

static ash_node *function(ash_parser *p, const char *name, size_t from) {
    ash_node *const n = node(p, N_FUNC);
    n->name = name;
    newlines(p);
    if (p->tok != K_LP && (unsigned)p->kw >= R_FUNCTION) unexpected(p);
    n->a = command(p);
    n->src = source(p, from, p->prev_end);
    return n;
}

static ash_node *simple(ash_parser *p) {
    ash_node *const n = node(p, N_SIMPLE);
    ash_word **we = &n->w;
    ash_assign **ae = &n->as;
    ash_redir **re = &n->re;
    const size_t from = p->tok_at;
    for (;;) {
        if (!n->w) {
            aliases(p); /* behind x=1 and >file, too */
        } else if (p->blank && p->tok == K_WORD && p->n - p->tok_at <= p->next_at) {
            p->blank = 0;
            aliases(p);
        }
        if (p->tok == K_REDIR) {
            *re = redir(p);
            re = &(*re)->next;
        } else if (p->tok == K_WORD) {
            if (p->as && !n->w) {
                *ae = p->as;
                ae = &p->as->next;
            } else {
                const char *const l = p->word->lit;
                if (!n->w) p->no_as = !l || ash_i_index("local\0export\0readonly\0declare\0typeset\0", l, strlen(l)) < 0;
                we = add_word(p, we, p->word, p->brace && !p->as);
            }
            next(p);
        } else if (p->tok == K_LP && n->w && !n->w->next && !n->as && !n->re && n->w->lit) {
            next(p);
            expect_tok(p, K_RP);
            p->no_as = 0;
            next(p);
            return function(p, n->w->lit, from);
        } else {
            break;
        }
    }
    p->no_as = 0;
    if (!n->w && !n->as && !n->re) unexpected(p);
    return n;
}

/* [[ ... ]]: 0: a || b ..., 1: a && b ..., in a list however many there are; 2: one */
static ash_node *cond(ash_parser *p, int level) {
    ASH_TABLE(char) OPS[] = "=\0==\0!=\0=~\0-eq\0-ne\0-lt\0-le\0-gt\0-ge\0-nt\0-ot\0-ef\0";
    ash_node *n, *m;
    const char *l;
    int k;
    if (level < 2) {
        for (n = cond(p, level + 1), m = NULL;; n = n->next = cond(p, level + 1)) {
            newlines(p);
            if (p->tok != (level ? K_AND : K_OR)) return m ? m : n;
            next(p);
            if (!m) m = node(p, level ? C_AND : C_OR), m->a = n;
        }
    }
    newlines(p);
    if (p->tok == K_LP || p->kw == R_NOT) {
        const int turn = p->tok != K_LP;
        next(p);
        enter(p);
        n = cond(p, turn ? 2 : 0);
        p->depth--;
        if (turn) {
            m = node(p, C_NOT), m->a = n;
            return m;
        }
        expect_tok(p, K_RP);
        next(p);
        return n;
    }
    n = node(p, C_WORD);
    if (p->tok != K_WORD || p->kw == R_CONDEND) unexpected(p);
    n->w = p->word, l = p->word->lit;
    next(p);
    if (p->kw == R_CONDEND) return n;
    if (l && l[0] == '-' && l[1] && !l[2] && strchr("abcdefghknoprstuvwxzLNOGSR", l[1]) && p->tok == K_WORD) {
        n->type = C_UNARY, n->op = (uint8_t)l[1], n->w = p->word;
    } else if (p->tok == K_REDIR || p->tok == K_WORD) {
        if (p->tok == K_WORD) {
            k = p->word->lit ? ash_i_index(OPS, p->word->lit, strlen(p->word->lit)) : -1;
            if (k < 0) unexpected(p);
            n->name = ash_i_nth(OPS, k), p->re_next = k == 3;
        } else {
            if (p->io >= 0 || (p->rop != R_IN && p->rop != R_OUT)) unexpected(p);
            n->name = p->rop == R_IN ? "<" : ">";
        }
        n->type = C_BINARY;
        next(p);
        if (p->tok != K_WORD || p->kw == R_CONDEND) unexpected(p);
        n->w2 = p->word;
    } else {
        return n;
    }
    next(p);
    return n;
}

static void separator(ash_parser *p) {
    if (p->tok == K_SEMI) next(p);
    newlines(p);
}
static void for_loop(ash_parser *p, ash_node *n) {
    const size_t from = p->tok_at;
    int end = R_RBRACE;
    plain_next(p);
    if (p->tok == K_LP && AT(p->i) == '(') {
        n->type = N_CFOR;
        p->i++;
        n->w = word(p, W_ARITH1, 1);
        n->w2 = word(p, W_ARITH1, 1);
        n->w3 = word(p, W_ARITH, 1);
        next(p);
    } else {
        n->name = p->word ? p->word->lit : NULL;
        if (!n->name || !ash_i_isname(n->name, strlen(n->name))) unexpected(p);
        n->src = "for ... in \"$@\"";
        next(p);
        newlines(p);
        if (p->kw == R_INTO) {
            ash_word **we = &n->w;
            n->has_in = 1;
            for (plain_next(p); p->tok == K_WORD; plain_next(p)) we = add_word(p, we, p->word, p->brace);
            n->src = source(p, from, p->prev_end);
            if (p->tok != K_SEMI && p->tok != K_NL) unexpected(p);
        }
    }
    separator(p);
    if (p->kw != R_LBRACE) end = R_DONE, expect(p, R_DO);
    else next(p);
    n->a = body(p);
    expect(p, end);
}
static void case_of(ash_parser *p, ash_node *n) {
    ash_node **end = &n->a, *c;
    ash_word **we;
    const size_t from = p->tok_at;
    plain_next(p);
    expect_tok(p, K_WORD);
    n->w = p->word;
    do plain_next(p);
    while (p->tok == K_NL);
    if (p->kw != R_INTO) unexpected(p);
    n->src = source(p, from, p->i);
    for (;;) {
        do plain_next(p);
        while (p->tok == K_NL);
        if (p->kw == R_ESAC) break;
        *end = c = node(p, N_CLAUSE), end = &c->next;
        if (p->tok == K_LP) plain_next(p);
        for (we = &c->w;; plain_next(p)) {
            expect_tok(p, K_WORD);
            *we = p->word, we = &p->word->next;
            plain_next(p);
            if (p->tok != K_PIPE) break;
        }
        expect_tok(p, K_RP);
        next(p);
        c->a = list(p, 1);
        c->op = p->tok == K_SEMIAMP ? '&' : p->tok == K_DSEMIAMP ? 'c' : ';';
        if (p->kw == R_ESAC) break;
        if (p->tok < K_DSEMI || p->tok > K_DSEMIAMP) unexpected(p);
    }
    next(p);
}

static ash_node *compound(ash_parser *p) {
    ASH_TABLE(uint8_t) TYPE[] = {N_GROUP, N_IF, N_FOR, N_CASE, N_WHILE, N_UNTIL, N_COND, N_FUNC};
    const int kw = p->kw;
    const size_t from = p->tok_at;
    ash_node *const n = node(p, kw < 0 ? N_SUBSHELL : TYPE[kw]), *m;
    const char *name;
    if (kw < 0 && AT(p->i) == '(') { /* ((...)), unless it does not end so */
        p->text_n = p->prog->text.n;
        if ((n->w = arith(p, 1)) != NULL) {
            n->type = N_ARITH;
            next(p);
            return n;
        }
    }
    if (kw == R_FOR) {
        for_loop(p, n);
    } else if (kw == R_CASE) {
        case_of(p, n);
    } else if (kw == R_FUNCTION) {
        plain_next(p);
        if (!p->word || !(name = p->word->lit)) unexpected(p);
        next(p);
        if (p->tok == K_LP) {
            next(p);
            expect_tok(p, K_RP);
            next(p);
        }
        return function(p, name, from);
    } else if (kw == R_COND) {
        p->no_as = 1;
        next(p);
        n->a = cond(p, 0);
        p->no_as = 0;
        expect(p, R_CONDEND);
    } else {
        next(p);
        n->a = body(p);
        if (kw < 0) {
            expect_tok(p, K_RP);
            next(p);
        } else if (kw == R_IF) {
            for (m = n;; m = m->c) { /* elif: the same again in c, without a level more */
                expect(p, R_THEN);
                m->b = body(p);
                if (p->kw != R_ELIF) break;
                m->c = node(p, N_IF);
                next(p);
                m->c->a = body(p);
            }
            if (p->kw == R_ELSE) next(p), m->c = body(p);
            expect(p, R_FI);
        } else if (kw == R_LBRACE) {
            expect(p, R_RBRACE);
        } else {
            expect(p, R_DO);
            n->b = body(p);
            expect(p, R_DONE);
        }
    }
    return n;
}

static ash_node *command(ash_parser *p) {
    ash_node *n;
    ash_redir **end;
    aliases(p);
    if (p->tok != K_LP && (unsigned)p->kw > R_FUNCTION) return simple(p);
    enter(p);
    n = compound(p);
    p->depth--;
    for (end = &n->re; n->type != N_FUNC && p->tok == K_REDIR; end = &(*end)->next) *end = redir(p);
    return n;
}

static ash_node *pipeline(ash_parser *p) {
    ash_node *n, *t = NULL, **end;
    int neg = 0, many = 0;
    for (;; next(p)) {
        aliases(p);
        if (p->kw == R_NOT) {
            neg ^= 1, many = 1;
        } else if (!t && p->kw == R_TIME) {
            t = node(p, N_TIME);
        } else if (t && !many && !t->op && p->kw == R_POSIX) {
            t->op = 'p';
        } else {
            break;
        }
    }
    if (t && !many && (p->tok == K_NL || p->tok == K_SEMI || p->tok == K_EOF)) return t;
    n = node(p, N_PIPE);
    for (end = &n->a;; end = &(*end)->next) {
        *end = command(p);
        if (p->tok != K_PIPE && p->tok != K_PIPEAMP) break;
        (*end)->both = p->tok == K_PIPEAMP;
        many = 1;
        next(p);
        newlines(p);
    }
    if (!many) n = n->a;
    n->neg = (uint8_t)neg;
    if (!t) return n;
    t->a = n;
    return t;
}

/* nl: newlines separate commands, as they do inside of anything; 0: the first one ends it */
static ash_node *list(ash_parser *p, int nl) {
    ash_node *first = NULL, **end = &first, *l;
    for (;;) {
        ash_node *n, **more;
        if (nl) newlines(p);
        aliases(p);
        if (nl) newlines(p);
        if (p->tok == K_EOF || p->tok == K_RP || p->tok == K_NL || (p->tok >= K_DSEMI && p->tok <= K_DSEMIAMP) || (p->kw >= R_THEN && p->kw <= R_RBRACE)) break;
        n = pipeline(p);
        if (p->tok == K_AND || p->tok == K_OR) {
            l = node(p, N_ANDOR);
            l->line = n->line, l->a = n, more = &n->next, n = l;
            while (p->tok == K_AND || p->tok == K_OR) {
                const int op = p->tok == K_AND ? '&' : '|';
                next(p);
                newlines(p);
                *more = pipeline(p);
                (*more)->op = (uint8_t)op;
                more = &(*more)->next;
            }
        }
        *end = n, end = &n->next;
        if (p->tok == K_AMP) n->bg = 1;
        else if (p->tok != K_SEMI && !(nl && p->tok == K_NL)) break;
        next(p);
    }
    if (!first || !first->next) return first;
    l = node(p, N_LIST);
    l->line = first->line, l->a = first;
    return l;
}

void ash_i_parse_init(ash_parser *p, ash_shell *sh, const char *s, size_t n, int line) {
    memset(p, 0, sizeof *p);
    p->sh = sh, p->s = s, p->n = n, p->line = line, p->act0 = sh->act_n;
    (void)ash_i_spend(sh, n);
}
void ash_i_parse_done(ash_parser *p) {
    ash_i_free(p->own);
    p->own = NULL, p->sh->act_n = p->act0;
}

int ash_i_parse(ash_parser *p, ash_prog **out) {
    ash_prog *const g = (ash_prog *)ash_i_zalloc(sizeof *g);
    jmp_buf env;
    *out = NULL;
    p->err = p->incomplete = p->depth = p->no_as = p->re_next = p->blank = 0;
    p->here = NULL, p->out = &env, p->prog = g;
    p->s += p->i, p->n -= p->i, p->i = p->seg = 0, p->pieces = NULL; /* offsets are those in this command */
    if (!g) {
        ash_i_oom(p->sh);
        return p->err = 1, -1;
    }
    g->refs = 1;
    if (!ASH_CATCH(env)) {
        do {
            do next(p);
            while (p->tok == K_NL);
            if (p->tok == K_EOF) break;
            g->root = list(p, 0);
            if (p->tok != K_NL && p->tok != K_EOF) unexpected(p);
        } while (!g->root); /* an alias for nothing */
        if (g->root) {
            ash_i_bfree(&g->text);
            ash_i_bfree(&g->atoms);
            *out = g;
            return 1;
        }
    } else {
        p->err = 1; /* also when it was inside of `...` */
    }
    ash_i_prog_unref(g);
    p->prog = NULL;
    return p->err ? -1 : 0;
}
