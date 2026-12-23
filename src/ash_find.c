/* ash_find.c - find and du: whole trees of directories. Names come in order, so that two runs say the same. */
#include "ash_internal.h"

#define FN(name) int ash_i_bi_##name##_(ash_call *c)

/* first those with an argument */
static const char NAMES[] = "-name\0-iname\0-path\0-ipath\0-wholename\0-regex\0-iregex\0-type\0-size\0-mtime\0-mmin\0-newer\0-newermt\0-perm\0-maxdepth\0-mindepth\0-regextype\0"
                            "-readable\0-writable\0-executable\0-empty\0-true\0-false\0-prune\0-quit\0-print\0-print0\0-delete\0-depth\0-xdev\0-exec\0-execdir\0";
enum {
    P_NAME, P_INAME, P_PATH, P_IPATH, P_WHOLENAME, P_REGEX, P_IREGEX, P_TYPE, P_SIZE, P_MTIME, P_MMIN, P_NEWER, P_NEWERMT, P_PERM, P_MAXDEPTH, P_MINDEPTH, P_REGEXTYPE,
    P_READABLE, P_WRITABLE, P_EXECUTABLE, P_EMPTY, P_TRUE, P_FALSE, P_PRUNE, P_QUIT, P_PRINT, P_PRINT0, P_DELETE, P_DEPTH, P_XDEV, P_EXEC, P_EXECDIR,
    P_AND, P_OR, P_COMMA, P_NOT, P_HAS_ARG = P_REGEXTYPE + 1
};
typedef struct pred {
    int type;
    char sign; /* + - / or 0 */
    int64_t n;
    unsigned mode;
    const char *s;
    char **argv; /* -exec */
    int argc;
    ash_re *re;
    struct pred *a, *next; /* !: of what; and, or, comma: the first of a list */
    ash_buf *names;        /* -exec ... +: what was found, each with a NUL; b: the next of these */
    struct pred *b;
} pred;
typedef struct find {
    ash_call *c;
    pred *root, *plus;
    int level, min, max, depth, follow, one_fs, acts, prune, ere;
    int64_t now;
    uint64_t dev;
    char type;      /* of what is looked at, and its stat when it was needed */
    int have;
    ash_stat stat;
} find;

/* ------------------------------------------------------------------ parsing */

static const char *peek(const ash_call *c) { return c->at < c->argc ? c->argv[c->at] : ""; }
static int is(ash_call *c, const char *a, const char *b) {
    if (c->at >= c->argc || (strcmp(peek(c), a) && strcmp(peek(c), b))) return 0;
    return ++c->at;
}
static pred *make(find *f, int type) {
    pred *const p = (pred *)ash_i_xnew(f->c, sizeof *p);
    p->type = type;
    return p;
}
static pred *parse(find *f, int level) { /* 0: , 1: -o 2: -a, written or not 3: one of them */
    static const char SEP[] = ",\0,\0-o\0-or\0-a\0-and\0", UNITS[] = "bcwkMG";
    static const int32_t UNIT[] = {512, 1, 2, 1024, 1048576, 1073741824};
    ash_call *const c = f->c;
    pred *p, *a;
    const char *o, *s, *u;
    int64_t v;
    int k, from, e;
    ash_stat st;
    if (level < 3) {
        for (a = parse(f, level + 1), p = NULL; c->at < c->argc; a = a->next = parse(f, level + 1)) {
            if (!is(c, ash_i_nth(SEP, 2 * level), ash_i_nth(SEP, 2 * level + 1)) && (level < 2 || strchr("),", *peek(c)) || !strcmp(peek(c), "-o") || !strcmp(peek(c), "-or"))) break;
            if (!p) p = make(f, level == 0 ? P_COMMA : level == 1 ? P_OR : P_AND), p->a = a;
        }
        return p ? p : a;
    }
    if (c->at >= c->argc) ash_i_die(c, "expected an expression after '%s'", c->argv[c->at - 1]);
    o = c->argv[c->at++];
    if (!strcmp(o, "(") || !strcmp(o, "!") || !strcmp(o, "-not")) {
        if (++c->utc > 200) ash_i_die(c, "expression too deep");
        if (*o == '(') {
            if (is(c, ")", ")")) ash_i_die(c, "invalid expression; empty parentheses are not allowed.");
            p = parse(f, 0);
            if (!is(c, ")", ")")) ash_i_die(c, "invalid expression; I was expecting to find a ')' somewhere but did not see one.");
        } else {
            p = make(f, P_NOT), p->a = parse(f, 3);
        }
        c->utc--;
        return p;
    }
    k = ash_i_index(NAMES, o, strlen(o));
    if (k < 0) ash_i_die(c, *o == '-' ? "unknown predicate `%s'" : "paths must precede expression: `%s'", o);
    p = make(f, k);
    if (k < P_HAS_ARG) {
        if (c->at >= c->argc) ash_i_die(c, "missing argument to `%s'", o);
        p->s = c->argv[c->at++];
    }
    s = p->s;
    switch (k) {
        case P_REGEX: case P_IREGEX: p->re = ash_i_xre(c, s, strlen(s), RE_LINE | RE_NOSUB | (k == P_IREGEX ? RE_ICASE : 0) | (f->ere ? RE_ERE : 0), NULL); break;
        case P_REGEXTYPE: f->ere = strstr(s, "ext") != NULL || strstr(s, "egrep") != NULL; break;
        case P_TYPE:
            if (!*s || s[strspn(s, "bcdpfls,")]) ash_i_die(c, "Unknown argument to %s: %s", o, s);
            break;
        case P_SIZE: case P_MTIME: case P_MMIN:
            if (*s == '+' || *s == '-') p->sign = *s++;
            for (v = 0, u = s; IS_DIGIT(*u) && v < INT64_MAX / 20; u++) v = v * 10 + *u - '0';
            p->n = v, p->mode = 512;
            if (k == P_SIZE && *u && u > s && strchr(UNITS, *u)) p->mode = (unsigned)UNIT[strchr(UNITS, *u++) - UNITS];
            if (u == s || *u) ash_i_die(c, k == P_SIZE ? "invalid %s type `%s'" : "invalid argument to `%s': `%s'", o, p->s);
            break;
        case P_NEWER:
            if ((e = ash_i_stat(c->sh, s, 1, &st)) != 0) ash_i_die(c, "'%s': %e", s, e);
            p->n = st.mtime;
            break;
        case P_NEWERMT:
            if (!ash_i_when(c->sh, s, 0, &p->n)) ash_i_die(c, "I cannot figure out how to interpret '%s' as a date or time", s);
            break;
        case P_PERM:
            if (*s == '-' || *s == '/') p->sign = *s++;
            if (ash_i_mode(s, 0, 0, 0, &p->mode)) ash_i_die(c, "invalid mode '%s'", s);
            break;
        case P_MAXDEPTH: case P_MINDEPTH:
            if (!ash_i_int(s, &v) || v < 0) ash_i_die(c, "Expected a positive decimal integer argument to %s, but got '%s'", o, s);
            *(k == P_MAXDEPTH ? &f->max : &f->min) = (int)MIN(v, INT32_MAX);
            break;
        case P_DELETE: f->depth = 1; /* fall through */
        case P_PRINT: case P_PRINT0: f->acts = 1; break;
        case P_DEPTH: f->depth = 1; break;
        case P_XDEV: f->one_fs = 1; break;
        case P_EXEC: case P_EXECDIR:
            f->acts = 1;
            for (from = c->at; !is(c, ";", ";"); c->at++) {
                if (c->at >= c->argc) ash_i_die(c, "missing argument to `%s'", o);
                if (c->at <= from || strcmp(peek(c), "+") || strcmp(c->argv[c->at - 1], "{}")) continue;
                p->names = ash_i_xbuf(c), p->b = f->plus, f->plus = p;
                c->at++;
                break;
            }
            p->argv = c->argv + from, p->argc = c->at - from - (p->names ? 2 : 1);
            if (p->argc < 1) ash_i_die(c, "invalid argument `;' to `%s'", o);
            break;
        default: break;
    }
    return p;
}

/* ------------------------------------------------------------------ looking at one */

static const ash_stat *stat_of(find *f) {
    ash_call *const c = f->c;
    int e;
    if (f->have) return &f->stat;
    f->have = 1;
    e = ash_i_stat(c->sh, c->path->p, f->follow, &f->stat);
    if (e && f->follow) e = ash_i_stat(c->sh, c->path->p, 0, &f->stat);
    if (e) {
        ash_i_err(c, "'%s': %e", c->path->p, e);
        memset(&f->stat, 0, sizeof f->stat);
    }
    return &f->stat;
}
static int compare(const pred *p, int64_t v) { return p->sign == '+' ? v > p->n : p->sign == '-' ? v < p->n : v == p->n; }

static void send(find *f, pred *p) { /* the names collected for -exec ... + */
    ash_call *const c = f->c;
    ash_buf *const b = p->names;
    const ash_mark m = ash_i_mark(&c->sh->mem);
    char **v = NULL;
    size_t i, n;
    if (!b->n) return;
    for (n = 0; n < (size_t)p->argc; n++) ash_i_xgrow(c, &v, n, sizeof *v), v[n] = p->argv[n];
    for (i = 0; i < b->n; i += strlen(b->p + i) + 1) ash_i_xgrow(c, &v, n, sizeof *v), v[n++] = b->p + i;
    ash_i_xgrow(c, &v, n, sizeof *v);
    v[n] = NULL;
    if (ash_i_apart(c, p->type == P_EXECDIR ? p->s : NULL, (int)n, v, 0)) c->st = 1;
    b->n = 0;
    ash_i_release(&c->sh->mem, m);
}
static int run(find *f, pred *p) {
    ash_call *const c = f->c;
    const ash_mark m = ash_i_mark(&c->sh->mem);
    const char *name = c->path->p, *dir = NULL, *const base = ash_i_base(name);
    int i, st = 0;
    char **v;
    if (p->type == P_EXECDIR) { /* from its directory, as ./name */
        dir = base > name ? ash_i_xdup(c, name, (size_t)(base - name)) : ".";
        name = ash_i_xfmt(c, "./%s", base);
    }
    if (p->names && !dir) {
        if (p->names->n + strlen(name) > (ASH_WIN ? 24000 : 100000)) send(f, p);
        ash_i_put(p->names, name, strlen(name) + 1);
        ash_i_xstr(c, p->names);
    } else {
        v = (char **)ash_i_xnew(c, (size_t)(p->argc + 2) * sizeof *v);
        for (i = 0; i < p->argc; i++) v[i] = ash_i_replace(c, p->argv[i], "{}", name);
        if (p->names) v[i++] = ash_i_xdup(c, name, strlen(name)); /* -execdir ... +: one at a time is allowed */
        st = ash_i_apart(c, dir, i, v, 0);
    }
    ash_i_release(&c->sh->mem, m);
    return st;
}

static int is_empty(find *f) {
    ash_dir *d;
    ash_ent e;
    int r;
    if (f->type == 'f') return !stat_of(f)->size;
    if (f->type != 'd' || ash_i_dir_open(f->c->sh, f->c->path->p, &d)) return 0;
    r = ash_i_dir_next(d, &e);
    ash_i_dir_close(d);
    return !r;
}
static int eval(find *f, pred *p) {
    ash_call *const c = f->c;
    const char *const path = c->path->p, *s;
    int e;
    int64_t d;
    unsigned m;
    switch (p->type) {
        case P_AND: case P_OR: case P_COMMA:
            for (e = p->type, p = p->a;; p = p->next) {
                const int r = eval(f, p);
                if (!p->next || (e != P_COMMA && !r == (e == P_AND))) return r;
            }
        case P_NOT: return !eval(f, p->a);
        case P_NAME: case P_INAME:
            s = ash_i_base(path);
            return ash_i_match_n(f->c->sh, p->s, s, *s == '/' ? 1 : strcspn(s, "/"), p->type == P_INAME ? M_NOCASE : 0);
        case P_PATH: case P_WHOLENAME: return ash_i_match(f->c->sh, p->s, path, 0);
        case P_IPATH: return ash_i_match(f->c->sh, p->s, path, M_NOCASE);
        case P_REGEX: case P_IREGEX: {
            const int r = ash_i_re_exec(p->re, path, c->path->n, 0, NULL);
            if (r < 0) ash_i_die(c, "error in regular expression matcher");
            return r;
        }
        case P_TYPE: return strchr(p->s, f->type) != NULL;
        case P_SIZE: return compare(p, (int64_t)((stat_of(f)->size + p->mode - 1) / p->mode));
        case P_NEWER: case P_NEWERMT: return stat_of(f)->mtime > p->n;
        case P_MTIME: case P_MMIN: /* whole days, or minutes begun */
            d = f->now - stat_of(f)->mtime;
            return compare(p, d < 0 ? -1 : p->type == P_MTIME ? d / (86400 * NS_IN_S) : (d + 60 * NS_IN_S - 1) / (60 * NS_IN_S));
        case P_PERM:
            m = stat_of(f)->mode & 07777;
            return p->sign == '-' ? (m & p->mode) == p->mode : p->sign == '/' ? !p->mode || (m & p->mode) : m == p->mode;
        case P_READABLE: case P_WRITABLE: case P_EXECUTABLE: return ash_i_access(c->sh, path, 4 >> (p->type - P_READABLE));
        case P_EMPTY: return is_empty(f);
        case P_FALSE: return 0;
        case P_PRUNE: f->prune = 1; return 1;
        case P_QUIT:
            for (p = f->plus; p; p = p->b) send(f, p);
            ash_i_quit(c, c->st);
        case P_PRINT: case P_PRINT0: ash_i_outf(c, "%s%c", path, p->type == P_PRINT ? '\n' : 0); return 1;
        case P_EXEC: case P_EXECDIR: return !run(f, p);
        case P_DELETE:
            if (!strcmp(path, ".")) return 1;
            e = f->type == 'd' ? ash_i_rmdir(c->sh, path) : ash_i_unlink(c->sh, path);
            if (e) ash_i_err(c, "cannot delete '%s': %e", path, e);
            return !e;
        default: return 1;
    }
}
static void walk(void *ctx, const ash_ent *x) {
    find *const f = (find *)ctx;
    ash_call *const c = f->c;
    char type = x->type;
    int dir, pass, e;
    f->have = 0;
    if (!type || (type == 'l' && f->follow)) type = stat_of(f)->type;
    else if (x->has_stat && type != 'l') f->stat = x->st, f->have = !f->one_fs && !f->follow && x->st.type;
    if (!type) return;
    dir = type == 'd';
    if (!f->level) f->dev = stat_of(f)->dev;
    if (dir && f->follow) {
        const ash_above *const a = ash_i_loop(c->above, stat_of(f));
        if (a) {
            ash_i_err(c, "File system loop detected; '%s' is part of the same file system loop as '%s'.", c->path->p, ash_i_xdup(c, c->path->p, a->len));
            return;
        }
    }
    if (dir && f->one_fs && stat_of(f)->dev != f->dev) dir = 0;
    for (pass = 0; pass < 2; pass++) {
        if (pass == (dir && f->depth) && f->level >= f->min) {
            if (pass) f->have = 0;
            f->type = type, f->prune = 0;
            if (eval(f, f->root) && !f->acts) ash_i_outf(c, "%s\n", c->path->p);
            if (f->prune && !pass) dir = 0;
        }
        if (pass || !dir || f->level >= f->max) continue;
        f->level++;
        e = ash_i_each(c, f->follow ? stat_of(f) : NULL, walk, f);
        f->level--;
        if (e) ash_i_err(c, "'%s': %e", c->path->p, e);
    }
}
FN(find) {
    find *const f = (find *)ash_i_xnew(c, sizeof *f);
    int i, n;
    char **const v = c->argv + 1, *a;
    ash_ent x;
    pred *p;
    if (c->argc > 1 && !strcmp(v[0], "--help")) ash_i_opts(c, "", "");
    f->c = c, f->max = INT32_MAX, f->now = ash_i_now();
    for (i = 0; (a = v[i]) != NULL && *a == '-' && a[1] && strchr("LPH", a[1]) && !a[2]; i++) f->follow = a[1] == 'L';
    if (v[i] && !strcmp(v[i], "--")) i++;
    for (n = i; v[n] && v[n][0] != '-' && strcmp(v[n], "(") && strcmp(v[n], "!"); n++) {
    }
    c->at = n + 1;
    f->root = c->at < c->argc ? parse(f, 0) : make(f, P_TRUE);
    if (c->at < c->argc) ash_i_die(c, *peek(c) == ')' ? "you have too many ')'" : "unexpected argument '%s'", peek(c));
    memset(&x, 0, sizeof x);
    do {
        ash_i_set_path(c, i < n ? v[i] : ".");
        walk(f, &x);
    } while (++i < n);
    for (p = f->plus; p; p = p->b) send(f, p);
    return c->st;
}

/* ------------------------------------------------------------------ du */

enum { D_s = 1, D_h = 2, D_b = 4, D_a = 8, D_c = 16, D_L = 32, D_k = 64, D_m = 128, D_APPARENT = 256 };
typedef struct du {
    ash_call *c;
    int level;
    int64_t max;
    uint64_t sum;
    uint64_t *seen; /* dev, ino of files with several names: counted once. Of all, where one may be come by twice */
    int all;
    size_t n, cap;
} du;
static void du_line(du *d, uint64_t v, const char *name) {
    ash_call *const c = d->c;
    const uint64_t unit = c->o & D_b ? 1 : c->o & D_m ? 1048576 : 1024;
    if (c->o & D_h) ash_i_human(&c->out, v);
    else ash_i_putu(&c->out, (v + unit - 1) / unit);
    ash_i_outf(c, "\t%s\n", name);
}
static void du_free(void *d) { ash_i_free(((du *)d)->seen); }
static int du_again(du *d, uint64_t dev, uint64_t ino) {
    uint64_t *const t = d->seen, k = ino * UINT64_C(0x9e3779b97f4a7c15) >> 32;
    size_t i;
    if (d->n * 2 >= d->cap) {
        const size_t cap = d->cap;
        d->cap = cap ? cap * 2 : 256, d->n = 0;
        if (!(d->seen = (uint64_t *)ash_i_zalloc(d->cap * 16))) {
            d->seen = t;
            ash_i_xoom(d->c);
        }
        for (i = 0; i < cap; i++)
            if (t[2 * i + 1]) du_again(d, t[2 * i], t[2 * i + 1]);
        ash_i_free(t);
        return du_again(d, dev, ino);
    }
    for (i = (size_t)k & (d->cap - 1); t[2 * i + 1]; i = (i + 1) & (d->cap - 1))
        if (t[2 * i] == dev && t[2 * i + 1] == ino) return 1;
    t[2 * i] = dev, t[2 * i + 1] = ino, d->n++;
    return 0;
}
static void du_one(void *ctx, const ash_ent *x) {
    du *const d = (du *)ctx;
    ash_call *const c = d->c;
    const uint64_t before = d->sum;
    ash_stat s = x->st;
    int e = 0;
    if (!x->has_stat || d->all) e = ash_i_stat(c->sh, c->path->p, c->o & D_L ? 1 : 0, &s);
    if (e) {
        ash_i_err(c, "cannot access '%s': %e", c->path->p, e);
        return;
    }
    if (c->o & D_L && s.type == 'd' && ash_i_loop(c->above, &s)) { /* GNU leaves it out and says nothing */
        ash_i_err(c, "%s: recursive directory loop", c->path->p);
        return;
    }
    if ((d->all || (s.type != 'd' && s.nlink > 1)) && s.ino && du_again(d, s.dev, s.ino)) return;
    d->sum = !(c->o & (D_b | D_APPARENT)) ? s.blocks * 512 : s.type == 'f' || s.type == 'l' ? s.size : 0;
    if (s.type == 'd') {
        d->level++;
        e = ash_i_each(c, c->o & D_L ? &s : NULL, du_one, d);
        d->level--;
        if (e) ash_i_err(c, "cannot read directory '%s': %e", c->path->p, e);
    }
    if (!d->level || (!(c->o & D_s) && d->level <= d->max && (s.type == 'd' || c->o & D_a))) du_line(d, d->sum, c->path->p);
    d->sum += before;
}
FN(du) {
    du *const d = (du *)ash_i_xnew(c, sizeof *d);
    ash_ent x;
    int i;
    ash_i_opts(c, "shbacLkm\1Pd:", "summarize=s,human-readable=h,bytes=b,all=a,total=c,dereference=L,max-depth=d,apparent-size=\1");
    d->c = c, d->max = INT64_MAX, d->all = c->o & D_L || c->argc > 1;
    if (c->oa[0] && (!ash_i_int(c->oa[0], &d->max) || d->max < 0)) ash_i_misuse(c, "invalid maximum depth '%s'", c->oa[0]);
    ash_i_later(c, du_free, d);
    memset(&x, 0, sizeof x);
    for (i = 0; i < MAX(c->argc, 1); i++) {
        ash_i_set_path(c, c->argc ? c->argv[i] : ".");
        du_one(d, &x);
    }
    if (c->o & D_c) du_line(d, d->sum, "total");
    return c->st;
}
