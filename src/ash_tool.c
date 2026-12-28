/*
 * ash_tool.c - what the built-in commands have in common: a call and its end, options, input, output,
 * messages. A tool is written as if nothing could fail: ash_i_die, ash_i_quit and every x function
 * jump back to ash_i_call, which releases what was registered with ash_i_later.
 */
#include "ash_internal.h"

/* ------------------------------------------------------------------ a call and its end */

struct ash_later {
    void (*fn)(void *);
    void *p;
    struct ash_later *next;
};
void ash_i_later(ash_call *c, void (*fn)(void *), void *p) {
    struct ash_later *l = (struct ash_later *)ash_i_anew(&c->sh->mem, sizeof *l);
    if (!l) {
        fn(p);
        ash_i_xoom(c);
    }
    l->fn = fn, l->p = p, l->next = c->later;
    c->later = l;
}
void ash_i_quit(ash_call *c, int st) {
    c->st = st;
    ASH_THROW(c->env);
}
void ash_i_xtick(ash_call *c, unsigned n) {
    if (ash_i_tick(c->sh, n)) ash_i_quit(c, 1);
}
void ash_i_xspend(ash_call *c, size_t n) {
    if (ash_i_spend(c->sh, n)) ash_i_quit(c, 1);
}
void ash_i_xoom(ash_call *c) {
    ash_i_oom(c->sh);
    ash_i_quit(c, 1);
}
static void ended(ash_call *c) { /* what ash_i_next opened; the others say it themselves */
    ash_in *const in = &c->in;
    if (c->at && in->f && in->err) ash_i_err(c, c->cannot[0] == '%' ? c->cannot : "error reading '%s': %e", c->file, in->err);
    ash_i_in_close(in);
}
int ash_i_enter(ash_call *c, ash_shell *sh, const ash_bi *b, const ash_host_bi *h, int argc, char **argv) {
    c->sh = sh, c->name = b ? ash_i_bi_name(b) : h->name, c->to = NULL, c->path = NULL, c->above = NULL;
    c->argc = argc, c->argv = argv, c->bad = 1, c->in.f = c->copy = NULL, c->in.buf = NULL;
    c->st = c->oerr = c->at = c->utc = 0, c->later = NULL, c->cannot = "%s: %e";
    memset(&c->out, 0, sizeof c->out), memset(c->oa, 0, sizeof c->oa);
    if (!b) A_INC(&sh->fam->hosting);
    if (!ASH_CATCH(c->env)) c->st = b ? ash_i_bi_run(b, c) : h->fn(c, argc, argv, h->user);
    if (!b) (void)A_DEC(&sh->fam->hosting);
    ended(c);
    ash_i_flush(c);
    ash_i_file_unref(c->copy);
    for (; c->later; c->later = c->later->next) c->later->fn(c->later->p);
    ash_i_bfree(&c->out);
    if (!c->oerr) return c->st;
    if (c->oerr == E_PIPE && !(sh->trap[T_PIPE] && !*sh->trap[T_PIPE])) { /* what SIGPIPE does: the process is gone */
        if (sh->sub || sh->fam->owner) sh->jump = J_EXIT, sh->finished |= sh->sub > 0;
        return 141;
    }
    if (c->oerr != E_INTR) ash_i_err_line(c, "write error: %e", c->oerr);
    return c->st ? c->st : 1;
}

void *ash_i_xnew(ash_call *c, size_t n) {
    void *p = ash_i_anew(&c->sh->mem, n);
    if (!p) ash_i_xoom(c);
    return p;
}
char *ash_i_xdup(ash_call *c, const char *s, size_t n) { return (char *)memcpy(ash_i_xnew(c, n + 1), s, n); }
char *ash_i_xfmt(ash_call *c, const char *fmt, ...) {
    va_list ap;
    char *s;
    va_start(ap, fmt);
    s = ash_i_vafmt(c->sh, fmt, ap);
    va_end(ap);
    if (!s) ash_i_xoom(c);
    return s;
}
char *ash_i_xcopy(ash_call *c, const char *s) { return ash_i_xdup(c, s, strlen(s)); }
static void bfree(void *b) { ash_i_bfree((ash_buf *)b); }
ash_buf *ash_i_xbuf(ash_call *c) {
    ash_buf *b = (ash_buf *)ash_i_xnew(c, sizeof *b);
    ash_i_later(c, bfree, b);
    return b;
}
char *ash_i_xstr(ash_call *c, ash_buf *b) { /* its text, once it is complete */
    if (b->err) ash_i_xoom(c);
    if (b->p) b->p[b->n] = 0;
    return b->p && b->n ? b->p : ash_i_xdup(c, "", 0);
}
void ash_i_xgrow(ash_call *c, void *v, size_t n, size_t each) { /* room for one more in an array of n; v: its address */
    void *p, **a = (void **)v;
    if (n & (n - 1)) return; /* it doubles at 1, 2, 4, ... */
    if (n * each > c->sh->fam->max_expand * 4) ash_i_die(c, "%e", E_FBIG); /* `yes | sort` */
    p = ash_i_xnew(c, (n ? 2 * n : 1) * each);
    if (n) memcpy(p, *a, n * each);
    *a = p;
}

/* ------------------------------------------------------------------ messages */

static void say(ash_shell *sh, ash_buf *b) { /* what was stopped says nothing: a process would be gone */
    ash_i_putc(b, '\n');
    if (sh->fd[2] && !ash_i_stopped(sh)) (void)ash_i_write(sh, sh->fd[2], b->err ? "acuens-sh: out of memory\n" : b->p, b->err ? 25 : b->n);
    ash_i_bfree(b);
}
static void where(ash_shell *sh, ash_buf *b) {
    ash_i_puts(b, sh->file ? sh->file : sh->arg0 ? sh->arg0 : "acuens-sh");
    if (!sh->interactive) ash_i_fmt(b, ": line %d", sh->line);
    ash_i_puts(b, ": ");
}
#define TELL(line, name) \
    ash_buf b = {0}; \
    va_list ap; \
    if (line) where(sh, &b); \
    if (name) ash_i_fmt(&b, "%s: ", name); \
    va_start(ap, fmt); \
    ash_i_vfmt(&b, fmt, ap); \
    va_end(ap); \
    say(sh, &b)

static const char *const none = NULL;
void ash_i_warn(ash_shell *sh, const char *fmt, ...) {
    TELL(1, none);
}
void ash_i_say(ash_shell *sh, const char *fmt, ...) {
    TELL(0, none);
}
int ash_i_err(ash_call *c, const char *fmt, ...) {
    ash_shell *sh = c->sh;
    ash_i_flush(c);
    TELL(0, c->name);
    return c->st = c->bad;
}
int ash_i_err_at(ash_call *c, const char *what, int e) { return ash_i_err(c, "%s: %e", what, e); }
int ash_i_err_line(ash_call *c, const char *fmt, ...) {
    ash_shell *sh = c->sh;
    ash_i_flush(c);
    TELL(1, c->name);
    return c->st = c->bad;
}
void ash_i_die(ash_call *c, const char *fmt, ...) {
    ash_shell *sh = c->sh;
    ash_i_flush(c);
    TELL(0, c->name);
    ash_i_quit(c, c->bad);
}
void ash_i_fail(ash_call *c, const char *fmt, ...) {
    ash_shell *sh = c->sh;
    ash_i_flush(c);
    TELL(1, c->name);
    ash_i_quit(c, c->bad);
}
void ash_i_misuse(ash_call *c, const char *fmt, ...) {
    ash_shell *sh = c->sh;
    if (fmt) {
        TELL(0, c->name);
    }
    ash_i_say(sh, "Try '%s --help' for more information.", c->name);
    ash_i_quit(c, c->bad);
}
void ash_i_operands(ash_call *c) {
    if (!c->argc) ash_i_misuse(c, "missing operand");
}

/* ------------------------------------------------------------------ output */

static int put(ash_call *c, const void *p, size_t n) {
    ash_file *const f = c->to ? c->to : c->sh->fd[1];
    if (n >= 4096 && ash_i_tick(c->sh, (unsigned)(n >> 10))) c->oerr = E_INTR; /* stopped: nobody waits for it */
    if (n && !c->oerr) c->oerr = f ? ash_i_write(c->sh, f, p, n) : E_BADF;
    return c->oerr;
}
int ash_i_flush(ash_call *c) {
    const size_t n = c->out.n;
    c->out.n = 0;
    if (c->out.err) c->oerr = c->out.err;
    return put(c, c->out.p, n);
}
void ash_i_more(ash_call *c) {
    if (c->oerr || (c->out.n >= 4096 && ash_i_flush(c))) ash_i_quit(c, c->st);
}
void ash_i_out(ash_call *c, const void *p, size_t n) {
    if (n < 4096) {
        ash_i_put(&c->out, p, n);
    } else {
        ash_i_flush(c);
        put(c, p, n);
    }
    ash_i_more(c);
}

int ash_i_color(ash_call *c, const char *when) {
    ASH_TABLE(char) WHEN[] = "auto\0tty\0if-tty\0never\0no\0none\0always\0yes\0force\0";
    const ash_file *const f = c->to ? c->to : c->sh->fd[1];
    const int k = when ? ash_i_index(WHEN, when, strlen(when)) : 0;
    const char *s;
    if (k < 0) ash_i_die(c, "invalid argument '%s' for '--color'", when);
    if (k > 2) return k > 5;
    if (!f || !IS_TTY(f) || ((s = ash_i_get(c->sh, "NO_COLOR")) != NULL && *s)) return 0;
    return !(s = ash_i_get(c->sh, "TERM")) || strcmp(s, "dumb");
}
void ash_i_paint(ash_call *c, const char *how, const char *s, size_t n) {
    if (how) ash_i_outf(c, "\033[%sm", how);
    ash_i_put(&c->out, s, n);
    if (how) ash_i_outs(c, "\033[0m");
}
size_t ash_i_budget(const ash_call *c) { return c->sh->fam->max_expand * 32; }

/* for the program around it: these return */
ash_shell *ash_call_shell(ash_call *c) { return c->sh; }
ptrdiff_t ash_call_read(ash_call *c, void *p, size_t n) { return ash_i_read(c->sh, c->sh->fd[0], p, n); }
int ash_call_write(ash_call *c, const void *p, size_t n) {
    ash_i_flush(c);
    return put(c, p, n);
}
int ash_call_error(ash_call *c, const void *p, size_t n) {
    ash_i_flush(c);
    return c->sh->fd[2] ? ash_i_write(c->sh, c->sh->fd[2], p, n) : 0;
}

/* ------------------------------------------------------------------ options */

/* One option is there: ch, of spec (see ash_i_opts); arg: what is attached to it, or NULL. How many
 * arguments behind it (0, 1) it took; -1: it uses arg up. */
static int option(ash_call *c, const char *spec, int ch, char *arg, char *next, const char *name) {
    unsigned bit = 1, group = 0, hit = 0;
    int slot = 0, at = 0, how = 0, took = 0, two = 0;
    for (; *spec; spec++) {
        if (*spec == '(' || *spec == ')') {
            if (*spec == ')' && hit & group) c->o &= ~group;
            group = 0;
        } else if (strchr(":+@?", *spec)) {
            slot++;
        } else if (*spec != '^' && *spec != '-') {
            if (*spec == ch) hit = bit, how = spec[1], at = slot, two = how == '+' && spec[2] == how;
            group |= bit, bit <<= 1;
        }
    }
    c->o |= hit;
    if (!hit) name ? ash_i_misuse(c, "unrecognized option '--%s'", name) : ash_i_misuse(c, "invalid option -- '%c'", ch);
    if (!how || !strchr(":+@?", how)) {
        if (arg && name) ash_i_misuse(c, "option '--%s' doesn't allow an argument", name);
        return 0;
    }
    if (arg) took = -1;
    else if (how == '?') arg = (char *)(uintptr_t) "";
    else if (next) arg = next, took = 1;
    else name ? ash_i_misuse(c, "option '--%s' requires an argument", name) : ash_i_misuse(c, "option requires an argument -- '%c'", ch);
    if (how == '@') { /* lines of a file, for the option in front of it */
        ash_buf *b = ash_i_slurp(c, arg);
        if (!b->n) return took; /* no line at all; an empty one is something else */
        if (b->p[b->n - 1] == '\n') b->p[--b->n] = 0;
        arg = b->p, at--;
    }
    if (two) {
        if (c->oa[at] && c->oa[++at]) ash_i_die(c, "too many file label options"); /* the only one of this kind */
    } else if (how != ':' && how != '?' && c->oa[at]) {
        ash_buf *b = ash_i_xbuf(c);
        ash_i_fmt(b, "%s\n%s", c->oa[at], arg);
        arg = ash_i_xstr(c, b);
    }
    c->oa[at] = arg;
    return took;
}
static int long_option(ash_call *c, const char *spec, const char *l, char *a, char *next) {
    char *eq = strchr(a, '=');
    const size_t n = eq ? (size_t)(eq - a) : strlen(a);
    int found = 0, ch = 0, took;
    if (eq) *eq++ = 0;
    while (*l) { /* a whole name, or the only one that starts so */
        const char *e = l;
        while (*e != '=') e++;
        if (!strncmp(l, a, n)) {
            if ((size_t)(e - l) == n) {
                ch = e[1], found = 1;
                break;
            }
            found += ch != e[1];
            ch = e[1];
        }
        l = e[2] ? e + 3 : "";
    }
    if (!found && (!strcmp(a, "help") || !strcmp(a, "version"))) {
        if (*a == 'h') ash_i_usage(c);
        else ash_i_outf(c, "%s (acuens-sh) %s\n", c->name, ASH_VERSION);
        ash_i_quit(c, 0);
    }
    if (found > 1) ash_i_misuse(c, "option '--%s' is ambiguous", a);
    took = option(c, spec, ch, eq, next, a) > 0;
    if (eq) eq[-1] = '=';
    return took;
}
unsigned ash_i_opts(ash_call *c, const char *spec, const char *longs) {
    char **v = c->argv;
    const int n = c->argc, digits = strchr(spec, '#') != NULL, neg = *spec == '^' && spec[1] == '-';
    int i, k = 0, stop = 0;
    c->o = 0;
    for (i = 1; i < n; i++) {
        char *a = v[i], *next = i + 1 < n ? v[i + 1] : NULL;
        if (stop || *a != '-' || !a[1] || (neg && (IS_DIGIT(a[1]) || a[1] == '.'))) {
            v[k++] = a;
            stop |= *spec == '^';
        } else if (a[1] == '-') {
            if (a[2]) i += long_option(c, spec, longs, a + 2, next);
            else stop = 1;
        } else {
            while (*++a) {
                if (digits && IS_DIGIT(*a)) { /* -19, -9c, -c9 */
                    const size_t len = strspn(a, "0123456789");
                    option(c, spec, '#', ash_i_xdup(c, a, len), NULL, NULL);
                    a += len - 1;
                    continue;
                }
                const int took = option(c, spec, (unsigned char)*a < 32 ? 1 : *a, a[1] ? a + 1 : NULL, next, NULL);
                if (took) {
                    i += took > 0;
                    break;
                }
            }
        }
    }
    c->argc = k, v[k] = NULL;
    return c->o;
}
uint64_t ash_i_xsize(ash_call *c, const char *s, const char *what) {
    uint64_t v;
    if (!ash_i_size(s, &v)) ash_i_die(c, "invalid %s: '%s'", what, s);
    return v;
}

/* ------------------------------------------------------------------ input */

void ash_i_in_close(ash_in *in) {
    if (in->f && in->at < in->n && ash_i_unread(in->f, in->buf + in->at, in->n - in->at)) ash_i_oom(in->c->sh);
    ash_i_file_unref(in->f);
    ash_i_free(in->buf);
    in->f = NULL, in->buf = NULL;
}
int ash_i_in_open(ash_call *c, ash_in *in, const char *path) { /* what was open in it is closed */
    ash_shell *sh = c->sh;
    ash_i_in_close(in);
    memset(in, 0, sizeof *in);
    in->c = c, in->delim = '\n';
    if (path[0] != '-' || path[1]) return ash_i_open(sh, path, HOW_READ, 0, &in->f);
    if (!(in->f = sh->fd[0])) return E_BADF;
    ash_i_file_ref(in->f);
    return 0;
}
int ash_i_next(ash_call *c) {
    ash_in *in = &c->in;
    for (;;) {
        int e;
        ended(c);
        ash_i_more(c);
        if (c->at && c->at >= c->argc) return 0;
        c->file = c->argc ? c->argv[c->at] : "-";
        c->at++;
        if (!(e = ash_i_in_open(c, in, c->file))) return 1;
        ash_i_err(c, c->cannot, c->file, e);
    }
}
int ash_i_fill(ash_in *in) {
    ash_call *c = in->c;
    ptrdiff_t n;
    if (in->eof || in->err) return 0;
    if (in->at) {
        memmove(in->buf, in->buf + in->at, in->n - in->at);
        in->n -= in->at, in->at = 0;
    }
    if (in->cap - in->n < 65536) {
        const size_t cap = in->cap ? in->cap * 2 : 65537;
        char *p;
        if (cap > c->sh->fam->max_expand * 32 + 65537) return in->err = E_FBIG, 0; /* 1 GiB of one line, or of what must be held whole */
        if (!(p = (char *)ash_i_realloc(in->buf, cap))) return in->err = E_NOMEM, 0;
        in->buf = p, in->cap = cap;
    }
    ash_i_xtick(c, 1);
    if (!ash_i_ready(in->f)) ash_i_flush(c); /* what is known is told before waiting */
    ash_i_more(c);
    n = ash_i_read(c->sh, in->f, in->buf + in->n, in->cap - in->n - 1);
    if (n < 0) return in->err = (int)-n, 0;
    in->eof = !n;
    in->n += (size_t)n;
    ash_i_xtick(c, (unsigned)(n >> 10));
    in->buf[in->n] = 0;
    return n > 0;
}
int ash_i_line(ash_in *in, char **s, size_t *n) {
    size_t from = 0;
    if (in->c->out.n >= 4096) ash_i_more(in->c);
    for (;;) {
        char *e = in->n - in->at > from ? (char *)memchr(in->buf + in->at + from, in->delim, in->n - in->at - from) : NULL;
        if (!e) {
            from = in->n - in->at;
            if (ash_i_fill(in)) continue;
            if (in->at == in->n || in->err) return 0;
            e = in->buf + in->n;
        }
        in->ended = e < in->buf + in->n;
        *s = in->buf + in->at, *n = (size_t)(e - *s);
        in->at += *n + (size_t)in->ended;
        return 1;
    }
}
int ash_i_read_all(ash_call *c, const char *path, ash_buf *b) {
    int e = ash_i_in_open(c, &c->in, path);
    if (e) return e;
    while (ash_i_fill(&c->in)) { /* the buffer grows; it is handed over */
    }
    e = c->in.err;
    b->p = c->in.buf, b->n = c->in.n, b->cap = c->in.cap;
    c->in.buf = NULL, c->in.at = c->in.n = 0;
    ash_i_in_close(&c->in);
    return e;
}
ash_buf *ash_i_slurp(ash_call *c, const char *path) {
    ash_buf *b = ash_i_xbuf(c);
    const int e = ash_i_read_all(c, path, b);
    if (e) ash_i_die(c, c->cannot, path, e);
    return b;
}

static void unref(void *f) { ash_i_file_unref((ash_file *)f); }
ash_file *ash_i_xopen(ash_call *c, const char *path, int how) {
    ash_file *f = NULL;
    const int e = ash_i_open(c->sh, path, how, 0666, &f);
    if (e) return ash_i_err_at(c, path, e), (ash_file *)NULL;
    ash_i_later(c, unref, f);
    return f;
}
static void in_close(void *in) { ash_i_in_close((ash_in *)in); }
ash_in *ash_i_xin(ash_call *c, const char *path) {
    ash_in *in = (ash_in *)ash_i_xnew(c, sizeof *in);
    const int e = ash_i_in_open(c, in, path);
    if (e) ash_i_die(c, c->cannot, path, e);
    ash_i_later(c, in_close, in);
    return in;
}
int ash_i_is_out(ash_call *c, ash_file *a) { /* the file the output goes to */
    ash_file *const b = c->sh->fd[1];
    ash_stat x, y;
    if (!b || A_GET(&a->kind) != F_OS || A_GET(&b->kind) != F_OS || !a->seek || !b->seek) return 0;
    return !ash_i_os_fstat(a, &x) && !ash_i_os_fstat(b, &y) && x.dev == y.dev && x.ino == y.ino;
}

/* ------------------------------------------------------------------ a file that takes another one's place */

static void forget(void *p) {
    ash_new *w = (ash_new *)p;
    ash_i_file_unref(w->f);
    if (w->tmp) ash_i_unlink(w->sh, w->tmp);
    w->tmp = NULL, w->f = NULL;
}
ash_new *ash_i_new_open(ash_call *c, const char *path, unsigned mode) {
    ash_new *w = (ash_new *)ash_i_xnew(c, sizeof *w);
    ash_buf *t = ash_i_xbuf(c), *name = ash_i_xbuf(c);
    const char *base = ash_i_base(path);
    int e;
    ash_i_put(t, path, (size_t)(base - path));
    ash_i_fmt(t, ".%s.XXXXXX", base);
    w->sh = c->sh, w->path = path;
    ash_i_later(c, forget, w);
    if (!(e = ash_i_mktemp(c->sh, ash_i_xstr(c, t), 0, 0, name))) {
        w->tmp = name->p;
        if (!(e = ash_i_open(c->sh, w->tmp, HOW_WRITE | HOW_TRUNC, 0, &w->f))) {
            if (!ASH_WIN) ash_i_chmod(c->sh, w->tmp, mode);
            return w;
        }
    }
    ash_i_err_at(c, path, e);
    return NULL;
}
void ash_i_new_done(ash_call *c, ash_new *w) {
    int e;
    ash_i_file_unref(w->f);
    w->f = NULL;
    if ((e = ash_i_rename(c->sh, w->tmp, w->path)) != 0) ash_i_err_at(c, w->path, e);
    else w->tmp = NULL;
}
