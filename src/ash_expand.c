/*
 * ash_expand.c - words: $x, ${x...}, $(...), $((...)), ~, then splitting at $IFS, then names of files.
 * Next to the text runs a second one that says for each byte whether it was quoted and whether it
 * came out of an expansion: the two questions that splitting and patterns ask. What goes wrong jumps
 * back to build(), which frees the buffers; all else is in sh->mem.
 */
#include "ash_internal.h"

enum { QU = 1, SP = 2, BRK = 4, EMP = 8 }; /* quoted; may be split; a new word starts here; "" was here */
/* what becomes of a word: a pattern, a regular expression, what replaces a match (quoted characters get a
 * backslash); one string as it is, the same with ~ behind : and =, words */
enum { PATTERN, REGEX, REPLACE, ONE, VALUE, WORDS };

typedef struct ex {
    ash_shell *sh;
    ash_buf t, a, b; /* the text, its attributes, for this and that */
    int split, arg;
    jmp_buf env;
} ex;
typedef struct val {
    const char *s; /* NULL: not set */
    char **v;      /* a list: @ or * */
    int64_t *at;
    int n, list;
} val;

static char *build(ash_shell *sh, const ash_word *w, int how, ash_list *l);
static void word_in(ex *x, const ash_word *w, int assign);

ASH_NORETURN static void stop(ex *x, int jump) { /* jump: J_DISCARD, J_EXIT */
    ash_shell *const sh = x->sh;
    if (sh->jump != J_EXIT) {
        sh->status = jump == J_EXIT && !sh->file ? 127 : 1;
        sh->jump = sh->interactive ? J_DISCARD : jump;
    }
    ASH_THROW(x->env);
}
ASH_NORETURN static void lost(ex *x) {
    ash_i_oom(x->sh);
    stop(x, J_EXIT);
}
ASH_NORETURN static void bad(ex *x, const char *fmt, const char *s) {
    ash_i_warn(x->sh, fmt, s);
    stop(x, J_DISCARD);
}
ASH_NORETURN static void too_big(ex *x, const char *what) {
    ash_i_warn(x->sh, "%s: more than %l bytes", what, (int64_t)x->sh->fam->max_expand);
    stop(x, J_DISCARD);
}
static char *keep(ex *x, const char *s) {
    char *const d = ash_i_keep(x->sh, s);
    if (!d) stop(x, J_EXIT);
    return d;
}
static void spend(ex *x, size_t n) {
    if (ash_i_spend(x->sh, n) && ash_i_rest(x->sh)) ASH_THROW(x->env);
}
static void put(ex *x, const char *s, size_t n, int attr) {
    const size_t max = x->sh->fam->max_expand;
    if (n > max || x->t.n > max - n) too_big(x, "expansion");
    if (ash_i_put(&x->t, s, n) || ash_i_put(&x->a, s, n)) lost(x);
    memset(x->a.p + x->a.n - n, attr, n);
}
static void mark(ex *x, int attr) { put(x, " ", 1, attr); }
static void text(ex *x, const char *s, int q) {
    if (!*s && q) mark(x, EMP);
    put(x, s, strlen(s), q ? QU : SP);
}
static void number(ex *x, int64_t v, int q) { text(x, ash_i_num(x->sh, v), q); }

static const char *str(ex *x, const ash_word *w, int how) { /* another word, by itself */
    const char *const s = w ? build(x->sh, w, how, NULL) : "";
    if (!s) ASH_THROW(x->env);
    return s;
}
static int count(ash_shell *sh, const ash_word *w, int64_t *v) {
    const char *const s = w ? ash_i_expand1(sh, w) : "";
    if (s && !ash_i_arith(sh, s, v)) return 0;
    if (sh->jump < J_DISCARD) sh->jump = J_DISCARD, sh->status = 1;
    return -1;
}
static int64_t num(ex *x, const ash_word *w) {
    int64_t v;
    if (count(x->sh, w, &v)) ASH_THROW(x->env);
    return v;
}

/* ------------------------------------------------------------------ what a name stands for */

static const char *flags(ash_shell *sh) { /* $- */
    ASH_TABLE(char) F[] = "aefhinuvxBCc";
    ASH_TABLE(uint16_t) BIT[] = {O_ALLEXPORT, O_ERREXIT, O_NOGLOB, 0, 0, O_NOEXEC, O_NOUNSET, O_VERBOSE, O_XTRACE, 0, O_NOCLOBBER, 0};
    char *o = sh->num;
    int i;
    for (i = 0; F[i]; i++)
        if (BIT[i] ? sh->opts & BIT[i] : F[i] == 'i' ? sh->interactive : F[i] == 'c' ? sh->what && !strcmp(sh->what, "-c") : 1) *o++ = F[i];
    *o = 0;
    return sh->num;
}

static int is_all(const ash_word *w) { return w && !w->p && w->lit && (w->lit[0] == '@' || w->lit[0] == '*') && !w->lit[1]; }

static void value(ex *x, const char *name, const ash_word *idx, val *o) {
    ash_shell *const sh = x->sh;
    const int c = name[0], all = is_all(idx);
    int64_t i = 0;
    memset(o, 0, sizeof *o);
    if (IS_NAME1(c)) {
        const ash_item *it;
        if (idx && !all) i = num(x, idx); /* it may change the variable */
        it = ash_i_var(sh, name);
        if (idx && (all || !it)) { /* PIPESTATUS and its like are no variables */
            o->n = ash_i_list(sh, name, &o->v, &o->at);
            if (o->n < 0) lost(x);
            spend(x, (size_t)o->n * 8);
            if (all) {
                o->list = idx->lit[0];
                return;
            }
        }
        if (!idx) {
            o->s = ash_i_get(sh, name);
        } else if (i < 0 && (i += it ? ash_i_top(it) : o->n) < 0) {
            ash_i_warn(sh, "%s: bad array subscript", name);
        } else {
            o->s = it ? ash_i_elem(it, i) : i < o->n ? o->v[i] : NULL;
        }
    } else if (IS_DIGIT(c)) {
        o->s = !ash_i_int(name, &i) || i > sh->par->n ? NULL : i ? sh->par->v[i - 1] : sh->arg0;
    } else if (c == '@' || c == '*') {
        o->list = c, o->v = sh->par->v, o->n = sh->par->n;
    } else if (c == '-') {
        o->s = flags(sh);
    } else if (c != '!' || sh->last_bg) {
        o->s = ash_i_num(sh, c == '#' ? sh->par->n : c == '?' ? sh->status : c == '!' ? sh->last_bg : ash_i_getpid(0));
    }
}

/* ------------------------------------------------------------------ # % / ^ : */

static size_t next_char(const char *s, size_t n) {
    const char *p = s;
    ash_i_char(&p, s + n);
    return (size_t)(p - s);
}
/* bytes of k characters at s, or NONE when there are fewer */
#define NONE ((size_t)-1)
static size_t chars(const char *s, size_t n, int k) {
    size_t i = 0;
    for (; k; k--) {
        if (i >= n) return NONE;
        i += next_char(s + i, n - i);
    }
    return i;
}

static void replacement(ex *x, const char *rep, const char *m, size_t n, int attr) {
    for (; *rep; rep++) {
        if (*rep == '&') {
            put(x, m, n, attr);
            continue;
        }
        rep += *rep == '\\' && (rep[1] == '&' || rep[1] == '\\');
        put(x, rep, 1, attr);
    }
}

typedef struct how { /* the operator and what belongs to it, expanded once for all elements of a list */
    int op;
    const char *pat, *rep;
    int64_t off, len;
    int has_len;
} how;

static void changed(ex *x, const how *h, const char *s, int attr) {
    const size_t n = strlen(s), before = x->t.n;
    const int op = h->op, end = op == '%' || op == 'R' || op == 'E';
    size_t i, l, from = 0;
    if (op) spend(x, n);
    x->b.n = 0;
    switch (op) {
        case '#': case 'L': case 'B': case '%': case 'R': case 'E':
            l = (size_t)ash_i_match_part(x->sh, h->pat, s, n, end, op != '#' && op != '%', &x->b);
            i = l == NONE ? 0 : l;
            if (end) put(x, s, n - i, attr);
            if (l != NONE && (op == 'B' || op == 'E')) replacement(x, h->rep, end ? s + n - i : s, i, attr);
            if (!end) put(x, s + i, n - i, attr);
            break;
        case '/': case 'A': {
            const int plain = !strpbrk(h->pat, "\\?[*"); /* no pattern at all: bytes */
            for (i = 0; i < n && *h->pat;) {
                if (plain) {
                    const char *const f = strstr(s + i, h->pat);
                    if (!f) break;
                    i = (size_t)(f - s), l = strlen(h->pat);
                } else {
                    l = (size_t)ash_i_match_part(x->sh, h->pat, s + i, n - i, 0, 1, &x->b);
                    spend(x, 1024);
                    if (l == NONE && *h->pat == '*') break; /* nor will it further on */
                }
                if (l == NONE || !l) {
                    i += next_char(s + i, n - i);
                    continue;
                }
                put(x, s + from, i - from, attr);
                replacement(x, h->rep, s + i, l, attr);
                from = i += l;
                if (op == '/') break;
            }
            if (!n && *h->pat && ash_i_match(x->sh, h->pat, s, 0)) replacement(x, h->rep, s, 0, attr);
            put(x, s + from, n - from, attr);
            break;
        }
        case '^': case 'U': case ',': case 'D':
            for (i = 0; i < n; i += l) {
                const char *q = s + i;
                const uint32_t c = ash_i_char(&q, s + n);
                l = (size_t)(q - s) - i;
                if ((i && (op == '^' || op == ',')) || (*h->pat && !ash_i_match_n(x->sh, h->pat, s + i, l, 0))) {
                    put(x, s + i, l, attr);
                } else {
                    x->b.n = 0;
                    ash_i_put_char(&x->b, op == '^' || op == 'U' ? ash_i_upper(c) : ash_i_lower(c));
                    put(x, ash_i_str(&x->b), x->b.n, attr);
                }
            }
            break;
        case ':': {
            const int64_t len = (int64_t)ash_i_utf8_len(s, n);
            int64_t off = h->off < 0 ? h->off + len : h->off, k;
            if (off < 0 || off > len) break;
            k = !h->has_len ? len - off : h->len < 0 ? len + h->len - off : h->len;
            if (k < 0) bad(x, "%s: substring expression < 0", ash_i_num(x->sh, h->len));
            i = chars(s, n, (int)off);
            l = k > len - off ? n - i : chars(s + i, n - i, (int)k);
            put(x, s + i, l, attr);
            break;
        }
        default: put(x, s, n, attr);
    }
    if (x->b.err) lost(x);
    if (attr & QU && x->t.n == before) mark(x, EMP);
}

static void joined(ex *x, int list, int q) { /* between two elements */
    const char *ifs = list == '@' ? NULL : ash_i_get(x->sh, "IFS");
    if (x->split && (!q || list == '@')) {
        mark(x, BRK);
        return;
    }
    if (!ifs) ifs = " ";
    if (*ifs) put(x, ifs, next_char(ifs, strlen(ifs)), q ? QU : SP);
}

static void variable(ex *x, const ash_part *p) {
    ash_shell *const sh = x->sh;
    const char *name = p->s, *s;
    const ash_word *idx = p->idx;
    const int q = p->q, attr = q ? QU : SP, op = p->op, alt = op && strchr("-=?+", op);
    val v;
    how h;
    ash_word tmp;
    int i, n = 0, set, empty;
    size_t before;
    if (op == '!') bad(x, "%s: bad substitution", name);
    if (p->ind) {
        if (op == '@' || op == '*') { /* names that start so */
            size_t k, all;
            ash_item **const it = ash_i_sorted(sh, &sh->vars, &all);
            for (k = 0; it && k < all; k++)
                if (!strncmp(it[k]->name, name, strlen(name)) && !(it[k]->flags & V_UNSET)) {
                    if (n++) joined(x, op, q);
                    text(x, it[k]->name, q);
                }
            return;
        }
        value(x, name, idx, &v);
        if (is_all(idx)) { /* the indices */
            for (i = 0; v.at && i < v.n; i++) {
                if (i) joined(x, v.list, q);
                number(x, v.at[i], q);
            }
            return;
        }
        if (!v.s) bad(x, "%s: invalid indirect expansion", name);
        else { /* the name of another one, maybe with [...] */
            char *const t = keep(x, v.s), *const b = strchr(t, '[');
            const size_t l = strlen(t);
            idx = NULL;
            if (b && IS_NAME1(*t) && t[l - 1] == ']') {
                t[l - 1] = 0, *b = 0;
                memset(&tmp, 0, sizeof tmp);
                tmp.lit = b + 1;
                idx = &tmp;
            }
            if (!ash_i_isname(t, strlen(t)) && !(IS_DIGIT(*t) && !t[strspn(t, "0123456789")]) && !((*t == '@' || *t == '*') && !t[1])) bad(x, "%s: invalid variable name", v.s);
            name = t;
        }
    }
    memset(&h, 0, sizeof h);
    h.op = alt ? 0 : op;
    if (h.op == ':') { /* first: this may change the variable */
        h.off = num(x, p->arg);
        if (p->arg2) h.has_len = 1, h.len = num(x, p->arg2);
    } else if (h.op) {
        h.pat = str(x, p->arg, PATTERN);
        h.rep = str(x, p->arg2, REPLACE);
    }
    value(x, name, idx, &v);
    set = v.list ? v.n > 0 : v.s != NULL;
    empty = v.list ? v.n == 0 || (v.n == 1 && !*v.v[0]) : !v.s || !*v.s;
    if (!set && sh->opts & O_NOUNSET && !alt && !v.list) {
        ash_i_warn(sh, IS_NAME1(name[0]) ? "%s: unbound variable" : "$%s: unbound variable", name);
        stop(x, J_EXIT);
    }
    if (p->len) {
        s = v.s ? v.s : "";
        before = strlen(s);
        spend(x, before);
        number(x, v.list ? v.n : (int64_t)ash_i_utf8_len(s, before), q);
        return;
    }
    if (alt && (p->colon ? empty : !set) != (op == '+')) { /* the word counts */
        if (op == '-' || op == '+') {
            const int arg = x->arg;
            before = x->t.n;
            x->arg = !q;
            if (p->arg) word_in(x, p->arg, 0);
            x->arg = arg;
            if (q && x->t.n == before && (!p->arg || !p->arg->p)) mark(x, EMP);
            return;
        }
        s = str(x, p->arg, ONE);
        if (op == '?') {
            ash_i_warn(sh, "%s: %s", name, *s ? s : p->colon ? "parameter null or not set" : "parameter not set");
            stop(x, J_EXIT);
        }
        if (!IS_NAME1(name[0]) || is_all(idx)) bad(x, "$%s: cannot assign in this way", name);
        if (idx ? ash_i_set_at(sh, name, num(x, idx), s) : ash_i_set(sh, name, s)) stop(x, J_DISCARD);
        text(x, s, q);
        return;
    }
    if (!v.list) {
        if (!v.s) h.op = 0;
        changed(x, &h, v.s && op != '+' ? v.s : "", attr);
        return;
    }
    if (op == '+') {
        if (q && (v.n || v.list == '*')) mark(x, EMP);
        return;
    }
    if (h.op == ':') { /* some of them: of $@ by number, of an array by index */
        const int par = !IS_NAME1(name[0]);
        if (h.off < 0) h.off += par ? v.n + 1 : v.n ? v.at[v.n - 1] + 1 : 0;
        if (h.len < 0) bad(x, "%s: substring expression < 0", ash_i_num(sh, h.len));
        if (h.off < 0) return;
        for (i = -(par && !h.off); i < v.n && (!h.has_len || n < h.len); i++) {
            if (i >= 0 && (par ? i + 1 : v.at[i]) < h.off) continue;
            if (n++) joined(x, v.list, q);
            text(x, i < 0 ? sh->arg0 : v.v[i], q);
        }
        return;
    }
    before = x->t.n;
    for (i = 0; i < v.n; i++) {
        if (i) joined(x, v.list, q);
        if (!q || x->split || *v.v[i]) changed(x, &h, v.v[i], attr); /* no marks inside of a joined text */
    }
    if (q && v.list == '*' && x->t.n == before) mark(x, EMP);
}

/* ------------------------------------------------------------------ parts of a word */

/* ~ and ~/x: the length of what is replaced, or 0 */
static size_t tilde(ex *x, const char *s, size_t n, int last) {
    size_t k = 1;
    const char *h;
    if (!n || s[0] != '~') return 0;
    while (k < n && s[k] != '/' && s[k] != ':') k++;
    if ((k == n && !last) || k > 2 || (k == 2 && s[1] != '+' && s[1] != '-')) return 0;
    h = k == 1 ? ash_i_get(x->sh, "HOME") : s[1] == '+' ? x->sh->cwd : ash_i_get(x->sh, "OLDPWD");
    if (!h) return 0;
    text(x, h, 1);
    return k;
}

static void word_in(ex *x, const ash_word *w, int assign) {
    ash_shell *const sh = x->sh;
    const ash_part *p;
    if (!w->p && w->lit) put(x, w->lit, strlen(w->lit), 0);
    for (p = w->p; p; p = p->next) {
        switch (p->type) {
            case PT_LIT: {
                const int attr = p->q ? QU : x->arg ? SP : 0;
                const size_t n = p->n;
                size_t i = 0, k;
                if (p->q) {
                    if (!n) mark(x, EMP);
                } else if (memchr(p->s, '~', n)) {
                    if (p == w->p) i = tilde(x, p->s, n, !p->next);
                    for (k = i; k + 1 < n; k++) { /* PATH=~/a:~/b, and an argument like x=~/a */
                        if (p->s[k + 1] != '~' || (assign ? p->s[k] != ':' : p->s[k] != '=' || p != w->p || !ash_i_isname(p->s, k))) continue;
                        put(x, p->s + i, k + 1 - i, attr);
                        i = k + 1;
                        i += tilde(x, p->s + i, n - i, !p->next);
                        assign = 1;
                    }
                }
                put(x, p->s + i, n - i, attr);
                break;
            }
            case PT_VAR: variable(x, p); break;
            case PT_CMD: {
                ash_buf *const b = &x->b;
                size_t i, k;
                ash_i_bfree(b);
                sh->subst_status = ash_i_capture(sh, p->cmd, b);
                if (sh->jump) ASH_THROW(x->env);
                if (b->err == E_FBIG) too_big(x, "command substitution");
                if (b->err) lost(x);
                while (b->n && b->p[b->n - 1] == '\n') b->n--;
                for (i = k = 0; i < b->n; i++) /* no text holds a NUL */
                    if (b->p[i]) b->p[k++] = b->p[i];
                if (b->p) b->p[k] = 0;
                text(x, ash_i_str(b), p->q);
                break;
            }
            case PT_ARITH: number(x, num(x, p->arg), p->q); break;
            default: {
                char name[16];
                if (ash_i_proc_subst(sh, p->cmd, p->op == '>', name)) ASH_THROW(x->env);
                text(x, name, 1);
            }
        }
    }
}

/* ------------------------------------------------------------------ words into fields */

int ash_i_add(ash_shell *sh, ash_list *l, char *s) {
    if (l->n + 1 >= l->cap) {
        const int cap = l->cap ? l->cap * 2 : 16;
        char **const t = (char **)ash_i_anew(&sh->mem, (size_t)cap * sizeof *t);
        if (!t) return ash_i_oom(sh);
        if (l->n) memcpy(t, l->v, (size_t)l->n * sizeof *t);
        l->v = t, l->cap = cap;
    }
    if (!s) return ash_i_oom(sh);
    l->v[l->n++] = s;
    l->v[l->n] = NULL;
    return 0;
}

#define AT ((char *)(uintptr_t)SPECIAL[ONE]) /* in the list of an array: the next one is an index */
ASH_TABLE(char) SPECIAL[][16] = {"*?[]\\-!^", ".[]()*+?{}^$|\\", "&\\", "", ""}; /* PATTERN, ... VALUE */

/* the text in x->b, with a backslash where the word was quoted and one of these is */
static const char *marked(ex *x, size_t n, const char *special) {
    size_t i;
    x->b.n = 0;
    if (x->b.p) *x->b.p = 0;
    for (i = 0; i < n; i++) {
        const char c = x->t.p[i];
        if (x->a.p[i] & EMP) continue;
        if (x->a.p[i] & QU && c && strchr(special, c)) ash_i_putc(&x->b, '\\');
        ash_i_putc(&x->b, c);
    }
    if (x->b.err) lost(x);
    return ash_i_str(&x->b);
}

static void field(ex *x, size_t n, ash_list *l) { /* the first n bytes of the text are one */
    ash_shell *const sh = x->sh;
    if (!(sh->opts & O_NOGLOB)) {
        const char *const pat = marked(x, n, SPECIAL[PATTERN]);
        if (ash_i_has_glob(x->sh, pat)) {
            const int r = ash_i_glob(sh, pat, l);
            if (r < 0) lost(x);
            if (r) return;
            if (sh->shopts & S_FAILGLOB) bad(x, "no match: %s", pat);
            if (sh->shopts & S_NULLGLOB) return;
        }
    }
    if (ash_i_add(sh, l, ash_i_adup(&sh->mem, ash_i_str(&x->t), n))) lost(x);
}

static void fields(ex *x, ash_list *l) {
    const char *ifs = ash_i_get(x->sh, "IFS");
    char *const t = x->t.p, *const a = x->a.p;
    size_t i, o = 0;
    int have = 0, pend = 0; /* pend: whitespace ended the last field, a : behind it belongs to that end */
    if (!ifs) ifs = " \t\n";
    for (i = 0; i < x->t.n; i++) { /* o never overtakes i */
        const char c = t[i];
        const int at = a[i];
        if (at & (BRK | EMP) || !(at & SP && c && strchr(ifs, c))) {
            if (at & BRK) {
                if (have) field(x, o, l);
                have = pend = 0, o = 0;
                continue;
            }
            if (!(at & EMP)) t[o] = c, a[o++] = (char)at;
            have = 1;
        } else {
            const int ws = c == ' ' || c == '\t' || c == '\n';
            if (have || (!ws && !pend)) field(x, o, l);
            if (have || !ws) pend = have && ws;
            have = 0, o = 0;
        }
    }
    if (have) field(x, o, l);
}

static char *build(ash_shell *sh, const ash_word *w, int how, ash_list *l) {
    ex x;
    char *volatile r = NULL;
    if (ash_i_spend(sh, 16) && ash_i_rest(sh)) return NULL;
    if (w->lit && !strpbrk(w->lit, how == WORDS ? "~*?[" : "~")) {
        r = ash_i_keep(sh, w->lit);
        return l && ash_i_add(sh, l, r) ? NULL : r;
    }
    memset(&x, 0, offsetof(ex, env));
    x.sh = sh, x.split = how == WORDS;
    if (!ASH_CATCH(x.env)) {
        word_in(&x, w, how == VALUE);
        spend(&x, x.t.n);
        if (l) fields(&x, l), r = AT;
        else r = keep(&x, marked(&x, x.t.n, SPECIAL[how]));
    }
    ash_i_bfree(&x.t);
    ash_i_bfree(&x.a);
    ash_i_bfree(&x.b);
    return r;
}
int ash_i_expand(ash_shell *sh, const ash_word *w, ash_list *l) {
    const ash_assign *const a = w->as;
    if (a) { /* export x=...: one word, never split */
        const char *const s = a->val ? build(sh, a->val, VALUE, NULL) : "(";
        return s ? ash_i_add(sh, l, ash_i_afmt(sh, a->append ? "%s+=%s" : "%s=%s", a->name, s)) : -1;
    }
    return build(sh, w, WORDS, l) && !sh->stop ? 0 : -1;
}
char *ash_i_expand1(ash_shell *sh, const ash_word *w) { return build(sh, w, ONE, NULL); }
char *ash_i_expand_pat(ash_shell *sh, const ash_word *w, int regex) { return build(sh, w, regex ? REGEX : PATTERN, NULL); }

/* ------------------------------------------------------------------ assignments */

char *ash_i_expand_text(ash_shell *sh, const char *s) {
    ash_buf t = {0};
    const int st = sh->status, subst = sh->subst_status, x = sh->opts & O_XTRACE;
    ash_parser p;
    ash_prog *g = NULL, *const old = sh->prog;
    char *r;
    ash_i_fmt(&t, "<<\1\n%s.\n\1\n", s); /* the full stop for a \ at its end */
    ash_i_parse_init(&p, sh, ash_i_str(&t), t.n, sh->line);
    sh->opts &= ~O_XTRACE;
    sh->in_trap++; /* a signal waits until this is over: it would end the shell here, or run a trap that does */
    r = !t.err && ash_i_parse(&p, &g) > 0 ? sh->prog = g, ash_i_expand1(sh, g->root->re->w) : NULL;
    sh->in_trap--;
    sh->opts |= x;
    sh->prog = old;
    ash_i_prog_unref(g);
    ash_i_parse_done(&p);
    ash_i_bfree(&t);
    sh->subst_status = subst;
    if (!sh->stop) sh->status = st, sh->jump = J_NONE; /* whatever happened there */
    if (r) r[MAX(strlen(r), 2) - 2] = 0; /* less: \1 was a line of it */
    return r;
}
void ash_i_trace_text(ash_shell *sh, const char *s) {
    ash_buf t = {0};
    const char *ps4 = ash_i_get(sh, "PS4");
    int i;
    if (!(sh->opts & O_XTRACE)) return;
    ps4 = ash_i_expand_text(sh, ps4 ? ps4 : "");
    if (ps4 && *ps4) {
        for (i = 0; i < sh->subst; i++) ash_i_putc(&t, *ps4);
        ash_i_puts(&t, ps4);
    }
    ash_i_fmt(&t, "%s\n", s);
    if (t.err) ash_i_oom(sh);
    else if (sh->fd[2]) (void)ash_i_write(sh, sh->fd[2], t.p, t.n);
    ash_i_bfree(&t);
}
void ash_i_trace_buf(ash_shell *sh, ash_buf *b) {
    if (b->err) ash_i_oom(sh);
    else ash_i_trace_text(sh, ash_i_str(b));
    ash_i_bfree(b);
}
void ash_i_quote_all(ash_buf *b, char *const *v, int n) {
    int i;
    for (i = 0; i < n; i++) {
        if (i) ash_i_putc(b, ' ');
        if (v[i] == AT) ash_i_fmt(b, "[%s]=", v[i + 1]), i += 2;
        ash_i_quote(b, v[i], 0);
    }
}
void ash_i_trace(ash_shell *sh, int argc, char **argv) {
    ash_buf b = {0};
    ash_i_quote_all(&b, argv, argc);
    ash_i_trace_buf(sh, &b);
}

static void trace(ash_shell *sh, const ash_assign *a, const char *idx, const char *s, const ash_list *l) {
    ash_buf b = {0};
    ash_i_fmt(&b, idx ? "%s[%s]" : "%s", a->name, idx);
    ash_i_puts(&b, &"+="[!a->append]);
    if (s && *s) ash_i_quote(&b, s, 0);
    if (!s) ash_i_putc(&b, '(');
    ash_i_quote_all(&b, l->v, l->n);
    if (!s) ash_i_putc(&b, ')');
    ash_i_trace_buf(sh, &b);
}

int ash_i_assign(ash_shell *sh, const ash_assign *a) {
    const int append = a->append;
    const ash_item *it;
    ash_list l = {0};
    const char *s = NULL, *old = NULL, *idx = NULL;
    char *d;
    int64_t at = 0;
    int k, e;
    if (a->is_arr) {
        const ash_word *w;
        for (w = a->arr; w; w = w->next) {
            if (!w->idx) {
                if (ash_i_expand(sh, w, &l)) return -1;
            } else if (count(sh, w->idx, &at) || ash_i_add(sh, &l, AT) || ash_i_add(sh, &l, ash_i_keep(sh, ash_i_num(sh, at))) || !(d = build(sh, w, VALUE, NULL)) ||
                       ash_i_add(sh, &l, d)) {
                return -1;
            }
        }
    } else {
        if (!(s = build(sh, a->val, VALUE, NULL))) return -1;
        if (a->idx && !(idx = ash_i_expand1(sh, a->idx))) return -1;
        if (idx && (is_all(a->idx) || ash_i_arith(sh, idx, &at))) goto failed;
    }
    if (sh->opts & O_XTRACE) trace(sh, a, idx, s, &l);
    it = ash_i_var(sh, a->name);
    if (a->is_arr) {
        at = append && it ? ash_i_top(it) : 0;
        e = !append && ash_i_set_arr(sh, a->name, NULL, 0);
        for (k = 0; k < l.n && !e; k++, at += !e) {
            if (l.v[k] == AT) ash_i_int(l.v[k + 1], &at), k += 2;
            e = ash_i_set_at(sh, a->name, at, l.v[k]);
        }
    } else {
        if (append && it) old = idx ? ash_i_elem(it, at) : ash_i_get(sh, a->name);
        if (old) {
            if (!(s = ash_i_afmt(sh, it->flags & V_INT ? "%s+%s" : "%s%s", old, s))) return -1;
            const size_t n = strlen(s);
            if (ash_i_spend(sh, n) && ash_i_rest(sh)) return -1;
            if (n > sh->fam->max_expand) {
                ash_i_warn(sh, "%s: more than %l bytes", a->name, (int64_t)sh->fam->max_expand);
                goto failed;
            }
        }
        e = idx ? ash_i_set_at(sh, a->name, at, s) : ash_i_set(sh, a->name, s);
    }
    if (!e) return 0;
failed: /* it ends the line, and a script under set -e */
    if (sh->jump < J_DISCARD) sh->jump = sh->opts & O_ERREXIT && !sh->cond ? J_EXIT : J_DISCARD, sh->status = 1;
    return -1;
}

/* ------------------------------------------------------------------ quoting, escapes */

void ash_i_quote(ash_buf *b, const char *s, int how) {
    ASH_TABLE(char) E[] = "\a\b\t\n\v\f\r\033", L[] = "abtnvfrE";
    const char *p, *q;
    int meta = !*s, odd = 0;
    for (p = s; *p; p++) {
        odd |= (uint8_t)*p < 32 || *p == 127;
        meta |= strchr(" '\"\\|&;()<>!{}*[]?^$`", *p) || (p == s ? *p == '#' || *p == '~' : *p == '~' && (p[-1] == '=' || p[-1] == ':'));
    }
    if (how != '\'' && odd) how = '$';
    else if (!how && !meta) how = 1;
    else if (!how) how = s[0] == '\'' && !s[1] ? '\\' : '\'';
    if (how == '\\' && !*s) how = '\'';
    if (how == '$') ash_i_putc(b, '$');
    if (how > 1 && how != '\\') ash_i_putc(b, how == '"' ? '"' : '\'');
    for (p = s; *p; p++) {
        if (how == '$' && ((uint8_t)*p < 32 || *p == 127)) {
            if ((q = strchr(E, *p)) != NULL) ash_i_fmt(b, "\\%c", L[q - E]);
            else ash_i_fmt(b, "\\%03o", (unsigned)*p);
            continue;
        }
        if (how == '\'' && *p == '\'') ash_i_puts(b, "'\\'");
        else if (how > 1 && how != '\'' && strchr(how == '$' ? "'\\" : how == '"' ? "\"\\$`" : " '\"\\|&;()<>!{}*[]?^$`,", *p)) ash_i_putc(b, '\\');
        else if (how == '\\' && p == s && (*p == '#' || *p == '~')) ash_i_putc(b, '\\');
        ash_i_putc(b, *p);
    }
    if (how > 1 && how != '\\') ash_i_putc(b, how == '"' ? '"' : '\'');
}

static int hex(int c) { return IS_DIGIT(c) ? c - '0' : ((unsigned)c | 32) - 'a' < 6u ? (c | 32) - 'a' + 10 : -1; }

int ash_i_ansi(ash_buf *b, const char *s, size_t n, int mode) {
    size_t i = 0;
    while (i < n) {
        int c = s[i++], k, max;
        uint32_t v = 0;
        const char *e;
        ASH_TABLE(char) FROM[] = "abeEfnrtv\\", TO[] = "\a\b\033\033\f\n\r\t\v\\";
        if (c != '\\' || i >= n) {
            ash_i_putc(b, c);
            continue;
        }
        c = s[i++];
        if (c && (e = strchr(FROM, c)) != NULL) {
            ash_i_putc(b, TO[e - FROM]);
        } else if ((c == '\'' || c == '"' || c == '?') && mode != 'e' && mode != 'b') {
            ash_i_putc(b, c);
        } else if (c == 'c' && (mode == 'e' || mode == 'b')) {
            return 1;
        } else if (c == 'c' && mode == '$' && i < n) {
            c = s[i++];
            ash_i_putc(b, c == '?' ? 127 : TO_UPPER(c) & 31);
        } else if (c >= '0' && c <= '7' && (mode != 'e' || c == '0')) {
            if ((mode == 'e' || mode == 'b') && c == '0') max = 3; /* \0nnn */
            else max = 2, v = (uint32_t)(c - '0');
            for (; max && i < n && s[i] >= '0' && s[i] <= '7'; max--) v = v * 8 + (uint32_t)(s[i++] - '0');
            ash_i_putc(b, (int)(v & 255));
        } else if (c == 'x' || c == 'u' || c == 'U') {
            max = c == 'x' ? 2 : c == 'u' ? 4 : 8;
            for (k = 0; k < max && i < n && hex(s[i]) >= 0; k++) v = v * 16 + (uint32_t)hex(s[i++]);
            if (!k) {
                ash_i_putc(b, '\\');
                ash_i_putc(b, c);
            } else if (c == 'x') {
                ash_i_putc(b, (int)(v & 255));
            } else {
                ash_i_put_char(b, v > 0x10ffff ? 0xfffd : v);
            }
        } else {
            ash_i_putc(b, '\\');
            ash_i_putc(b, c);
        }
    }
    return 0;
}
