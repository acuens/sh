/* ash_sed.c - sed, as GNU has it, without the commands that run programs (e). */
#include "ash_internal.h"

enum { A_NONE, A_LINE, A_LAST, A_RE, A_STEP, A_ZERO, A_PLUS, A_MULT }; /* addresses; the last two only as the second */
typedef struct addr {
    int type;
    int64_t n, step;
    ash_re *re; /* NULL: the last one used */
} addr;
typedef struct sout { /* where lines go: standard output (or the file being edited), a file of w */
    ash_file *f; /* NULL: the call's output */
    ash_buf *b;
    int missing; /* the last line had no newline: one is due before anything else */
    const char *name;
    ash_call *c;
    struct sout *next;
} sout;
typedef struct rfile {
    ash_in in;
    const char *name;
    struct rfile *next;
} rfile;
typedef struct cmd {
    addr a, b;
    char op;
    uint8_t not_, active, global, print;
    int64_t n;     /* end of the range; q, l: the number; s: the highest group in what is put in */
    int64_t nth;
    int to;        /* index: } of {, label of b */
    const char *s; /* text, name of a file or label; what s puts in, its \0-\9 \U \L \E \u \l \\ behind backslashes */
    size_t len;
    ash_re *re;
    sout *out;
    uint32_t *map; /* y: pairs */
    size_t map_n;
} cmd;
typedef struct sed {
    ash_call *c;
    const char *text, *at;
    cmd *v;
    int n;
    int ere, quiet, separate, in_place, quit, started, have_in, file, replaced, nl, hold_nl;
    char eol;
    int64_t line;
    int64_t wrap;
    const char *suffix, *name;
    sout std, *files;
    rfile *rfiles, *one; /* of R, of r */
    ash_new *neu;
    ash_buf *p, *h, *acc, *q; /* pattern and hold space; q: what a, r and R have to say at the end of the cycle */
    ash_re *last;
    ptrdiff_t cap[2 * RE_GROUPS];
} sed;

static size_t letter(const char *p, size_t n, uint32_t *cp) {
    const char *q = p;
    *cp = ash_i_char(&q, p + n);
    return (size_t)(q - p);
}

/* ------------------------------------------------------------------ the script */

ASH_NORETURN static void bad(sed *s, const char *msg) { /* s->at NULL: nowhere */
    ash_i_die(s->c, "-e expression #1, char %d: %s", s->at ? (int)(s->at - s->text) : 0, msg);
}
static int next(sed *s) { return *s->at ? (uint8_t)*s->at++ : 0; }
static void blanks(sed *s) { s->at += strspn(s->at, " \t"); }
static int64_t num(sed *s) {
    int64_t v = 0;
    for (; IS_DIGIT(*s->at); s->at++)
        if (v < INT64_MAX / 20) v = v * 10 + *s->at - '0';
    return v;
}
static void ends(sed *s) { /* a command must be over */
    int ch;
    blanks(s);
    if (!*s->at || *s->at == '}' || *s->at == '#') return;
    ch = next(s);
    if (ch != '\n' && ch != ';') bad(s, "extra characters after command");
}
static int hex(int ch) { return IS_DIGIT(ch) ? ch - '0' : IS_ALPHA(ch) ? (ch | 32) - 'a' + 10 : 99; }
static int escape(sed *s) { /* behind a backslash: \a \f \n \r \t \v \cX \dNNN \oNNN \xHH: the byte, and s->at behind it; -1: none of these */
    ASH_TABLE(char) F[] = "afnrtv", T[] = "\a\f\n\r\t\v";
    const char *const p = s->at, *q;
    const int base = *p == 'd' ? 10 : *p == 'o' ? 8 : *p == 'x' ? 16 : 0;
    int v = 0, k = 1;
    if (!*p) return -1;
    if ((q = strchr(F, *p)) != NULL) return s->at++, T[q - F];
    if (*p == 'c' && p[1]) return s->at += 2, TO_UPPER(p[1]) ^ 64;
    for (; base && k < (base == 16 ? 3 : 4) && hex(p[k]) < base; k++) v = v * base + hex(p[k]);
    return k > 1 ? s->at += k, v & 255 : -1;
}
static const char *class_end(const char *p) { /* p at [: behind its ], or NULL */
    p += p[1] == '^' ? 2 : 1;
    p += *p == ']';
    for (; *p && *p != '\n'; p++) {
        if (*p == ']') return p + 1;
        if (*p == '[' && p[1] && strchr(":.=", p[1])) {
            const char end[3] = {p[1], ']', 0}, *const q = strstr(p + 2, end);
            if (q) p = q + 1;
        }
    }
    return NULL;
}
static int delimiter(sed *s, const char *msg) {
    const int ch = next(s);
    if (!ch || ch == '\n' || ch == '\\') bad(s, msg);
    return ch;
}
static ash_buf *pattern(sed *s, int delim, const char *unterminated) { /* what is between delimiters, for ash_i_re_new */
    ash_buf *const b = ash_i_xbuf(s->c);
    for (;;) {
        const int ch = next(s);
        const char *end;
        int byte;
        if (!ch) bad(s, unterminated);
        if (ch == delim) break;
        if (ch == '[' && ash_i_spend(s->c->sh, strlen(s->at))) ash_i_quit(s->c, 1);
        if (ch == '[' && (end = class_end(s->at - 1)) != NULL) {
            ash_i_putc(b, '[');
            while (s->at < end) {
                const char *const was = s->at;
                byte = next(s);
                if (byte == '\\' && end - s->at > 1) {
                    if (*s->at == delim) byte = next(s);
                    else if ((byte = escape(s)) < 0) byte = '\\';
                    if (s->at >= end) s->at = was + 1, byte = '\\';
                }
                ash_i_putc(b, byte);
            }
            continue;
        }
        if (ch != '\\') {
            ash_i_putc(b, ch);
        } else if (*s->at == delim || *s->at == '\n') {
            ash_i_putc(b, next(s));
        } else if ((byte = escape(s)) >= 0) {
            if (byte && strchr(s->ere ? ".[*^$\\+?(){}|" : ".[*^$\\", byte)) ash_i_putc(b, '\\');
            ash_i_putc(b, byte);
        } else {
            if (!*s->at) bad(s, unterminated);
            ash_i_putc(b, '\\');
            ash_i_putc(b, next(s));
        }
    }
    ash_i_xstr(s->c, b);
    return b;
}
static ash_re *compile(sed *s, ash_buf *b, int flags) { /* an empty one: NULL */
    const char *err;
    ash_re *const re = b->n ? ash_i_xre(s->c, ash_i_xstr(s->c, b), b->n, flags | (s->ere ? RE_ERE : 0), &err) : NULL;
    if (b->n && !re) bad(s, err);
    return re;
}
static int address(sed *s, addr *a, int second) { /* 1: there is one */
    const int ch = *s->at;
    if (IS_DIGIT(ch)) {
        a->type = A_LINE;
        a->n = num(s);
        blanks(s);
        if (*s->at == '~' && !second) {
            s->at++;
            blanks(s);
            a->type = A_STEP, a->step = num(s);
        } else if (!a->n && !second) {
            a->type = A_ZERO;
        }
        return 1;
    }
    if (ch == '$') {
        s->at++;
        a->type = A_LAST;
        return 1;
    }
    if (ch == '+' || ch == '~') {
        s->at++;
        if (!IS_DIGIT(*s->at) || !second) bad(s, second ? "expected number" : "invalid usage of +N or ~N as first address");
        a->type = ch == '+' ? A_PLUS : A_MULT;
        a->n = num(s);
        return 1;
    }
    if (ch == '/' || ch == '\\') {
        ash_buf *b;
        int flags = 0;
        s->at++;
        b = pattern(s, ch == '/' ? '/' : delimiter(s, "unterminated address regex"), "unterminated address regex");
        for (; *s->at == 'I' || *s->at == 'M'; s->at++) flags |= *s->at == 'I' ? RE_ICASE : RE_MULTILINE;
        a->type = A_RE, a->re = compile(s, b, flags);
        return 1;
    }
    return 0;
}

static void drain(void *out) { /* a file of w, when it is a lot and at the end */
    sout *const o = (sout *)out;
    const int e = o->b->err ? E_NOMEM : o->f && o->b->n ? ash_i_write(o->c->sh, o->f, o->b->p, o->b->n) : 0;
    o->b->n = 0, o->b->err = 0;
    if (e) ash_i_err(o->c, "couldn't write to %s: %e", o->name, e), o->c->st = 4;
}
static sout *file_out(sed *s, const char *name) {
    ash_call *const c = s->c;
    sout *o;
    if (!strcmp(name, "/dev/stdout")) return &s->std;
    for (o = s->files; o; o = o->next)
        if (!strcmp(o->name, name)) return o;
    o = (sout *)ash_i_xnew(c, sizeof *o);
    o->c = c, o->name = name, o->next = s->files, s->files = o;
    c->bad = 4;
    if (!strcmp(name, "/dev/stderr")) o->f = c->sh->fd[2];
    else if (!(o->f = ash_i_xopen(c, name, HOW_WRITE | HOW_CREATE | HOW_TRUNC))) ash_i_quit(c, 4);
    c->bad = 1;
    o->b = ash_i_xbuf(c);
    ash_i_later(c, drain, o);
    return o;
}
static const char *word(sed *s, const char *stop, const char *none) { /* up to one of stop; none: what to say when it is empty */
    const size_t n = (blanks(s), strcspn(s->at, stop));
    s->at += n;
    if (!n && none) bad(s, none);
    return ash_i_xdup(s->c, s->at - n, n);
}
static void keep(sed *s, cmd *c, ash_buf *b) { c->s = ash_i_xstr(s->c, b), c->len = b->n; }
static void text_of(sed *s, cmd *c) { /* a, i, c */
    ash_buf *const b = ash_i_xbuf(s->c);
    blanks(s);
    if (!*s->at || *s->at == '\n') bad(s, "expected \\ after `a', `c' or `i'");
    if (*s->at == '\\') {
        s->at++;
        if (!*s->at) return; /* $a\ : only the last newline is made sure of */
        s->at += *s->at == '\n';
    }
    for (;;) {
        int ch = next(s), byte;
        if (!ch || ch == '\n') break;
        if (ch == '\\') {
            if (!*s->at) break;
            ch = (byte = escape(s)) >= 0 ? byte : next(s);
        }
        ash_i_putc(b, ch);
    }
    ash_i_putc(b, '\n');
    keep(s, c, b);
}
static void substitute(sed *s, cmd *c) {
    ASH_TABLE(char) OPEN[] = "unterminated `s' command";
    const int delim = delimiter(s, OPEN);
    ash_buf *const re = pattern(s, delim, OPEN), *const b = ash_i_xbuf(s->c);
    int flags = 0, ch, byte;
    while ((ch = next(s)) != delim) {
        if (!ch) bad(s, OPEN);
        if (ch == '&') {
            ash_i_puts(b, "\\0");
        } else if (ch != '\\') {
            ash_i_putc(b, ch);
        } else if (IS_DIGIT(*s->at) || (*s->at && *s->at != delim && strchr("ULEul", *s->at))) {
            ch = next(s);
            if (IS_DIGIT(ch) && ch - '0' > c->n) c->n = ch - '0';
            ash_i_fmt(b, "\\%c", ch);
        } else {
            byte = *s->at == delim ? -1 : escape(s);
            if (byte < 0) byte = next(s);
            if (byte == '\\') ash_i_putc(b, '\\');
            ash_i_putc(b, byte);
        }
    }
    keep(s, c, b);
    for (;;) {
        ch = *s->at;
        if (!ch || ch == '}' || ch == '#') break;
        s->at++;
        if (ch == '\n' || ch == ';') break;
        if (ch == ' ' || ch == '\t' || ch == '\r') continue;
        if (ch == 'i' || ch == 'I') flags |= RE_ICASE;
        else if (ch == 'm' || ch == 'M') flags |= RE_MULTILINE;
        else if (ch == 'p') c->print = 1;
        else if (ch == 'g') c->global = 1;
        else if (IS_DIGIT(ch)) {
            s->at--;
            if (!(c->nth = num(s))) bad(s, "number option to `s' command may not be zero");
        } else if (ch == 'w') {
            c->out = file_out(s, word(s, "\n", "missing filename in r/R/w/W commands"));
            break;
        } else {
            bad(s, ch == 'e' ? "the `e' option of `s' is not supported here" : "unknown option to `s'");
        }
    }
    c->re = compile(s, re, flags);
    if (c->re && c->n > ash_i_re_groups(c->re)) bad(s, ash_i_xfmt(s->c, "invalid reference \\%l on `s' command's RHS", c->n));
}
static void map(sed *s, cmd *c) { /* y */
    ASH_TABLE(char) OPEN[] = "unterminated `y' command";
    const int delim = delimiter(s, OPEN);
    ash_buf *const b = ash_i_xbuf(s->c);
    size_t n[2] = {0, 0}, i;
    int side, ch, byte;
    for (side = 0; side < 2; side++) {
        b->n = 0;
        while ((ch = next(s)) != delim) {
            if (!ch) bad(s, OPEN);
            if (ch == '\\' && *s->at) byte = *s->at == delim ? -1 : escape(s), ch = byte >= 0 ? byte : next(s);
            ash_i_putc(b, ch);
        }
        ash_i_xstr(s->c, b);
        for (i = 0; i < b->n; n[side]++) {
            if (side && n[1] == n[0]) break;
            if (!side) ash_i_xgrow(s->c, &c->map, n[0], 2 * sizeof *c->map);
            i += letter(b->p + i, b->n - i, &c->map[2 * n[side] + (size_t)side]);
        }
        if (side && (i < b->n || n[1] < n[0])) bad(s, "strings for `y' command are different lengths");
    }
    c->map_n = n[0];
    ends(s);
}

static void parse(sed *s) {
    int open[64], open_n = 0, i, k;
    if (!strncmp(s->text, "#n", 2) && (!s->text[2] || s->text[2] == '\n')) s->quiet = 1;
    for (;;) {
        cmd *c;
        int ch;
        s->at += strspn(s->at, " \t\n\r\v\f;");
        if (!*s->at) break;
        if (*s->at == '#') {
            s->at += strcspn(s->at, "\n");
            continue;
        }
        ash_i_xgrow(s->c, &s->v, (size_t)s->n, sizeof *s->v);
        c = &s->v[s->n++];
        if (address(s, &c->a, 0)) {
            blanks(s);
            if (*s->at == ',') {
                s->at++;
                blanks(s);
                if (!address(s, &c->b, 1)) next(s), bad(s, "unexpected `,'");
            }
        }
        if (c->a.type == A_ZERO) {
            if (c->b.type != A_RE) next(s), bad(s, "invalid usage of line address 0");
            c->active = 1;
        }
        blanks(s);
        while (*s->at == '!') {
            s->at++;
            if (c->not_) bad(s, "multiple `!'s");
            c->not_ = 1;
            blanks(s);
        }
        ch = next(s);
        if (!ch || ch == '\n') bad(s, "missing command");
        c->op = (char)ch;
        switch (ch) {
            case '{':
                if (open_n == (int)COUNT(open)) bad(s, "too many `{'");
                open[open_n++] = s->n - 1;
                break;
            case '}':
                if (!open_n) bad(s, "unexpected `}'");
                if (c->a.type) bad(s, "} doesn't want any addresses");
                s->v[open[--open_n]].to = s->n - 1;
                ends(s);
                break;
            case ':':
                if (c->a.type) bad(s, ": doesn't want any addresses");
                c->s = word(s, " \t\n\r;", "\":\" lacks a label");
                break;
            case 'b': case 't': case 'T':
                c->s = word(s, " \t\n\r;}", NULL);
                ends(s);
                break;
            case 'a': case 'i': case 'c': text_of(s, c); break;
            case 'r': case 'R': case 'w': case 'W':
                c->s = word(s, "\n", "missing filename in r/R/w/W commands");
                if ((ch | 32) == 'w') c->out = file_out(s, c->s);
                else if (!strcmp(c->s, "/dev/stdin")) c->s = "-";
                break;
            case 's': substitute(s, c); break;
            case 'y': map(s, c); break;
            case 'q': case 'Q': case 'l':
                if (ch != 'l' && c->b.type) bad(s, "command only uses one address");
                blanks(s);
                c->n = IS_DIGIT(*s->at) ? num(s) : ch == 'l' ? s->wrap : 0;
                ends(s);
                break;
            case 'v': s->at += strcspn(s->at, "\n;"); break;
            default:
                if (!strchr("dDgGhHnNpPxz=F", ch)) bad(s, ash_i_xfmt(s->c, ch == 'e' ? "the `e' command is not supported here" : "unknown command: `%c'", ch));
                ends(s);
                break;
        }
    }
    s->at = NULL;
    if (open_n) bad(s, "unmatched `{'");
    for (i = 0; i < s->n; i++) {
        cmd *const c = &s->v[i];
        if (!strchr("btT", c->op)) continue;
        for (k = *c->s ? 0 : s->n; k < s->n && !(s->v[k].op == ':' && !strcmp(s->v[k].s, c->s)); k++) {
        }
        if (*c->s && k == s->n) s->c->bad = 4, ash_i_die(s->c, "can't find label for jump to `%s'", c->s);
        c->to = k;
    }
}

/* ------------------------------------------------------------------ lines in and out */

static void check(sed *s, const ash_buf *b) { /* how much it has become */
    if (b->err || b->n > s->c->sh->fam->max_expand * 8) ash_i_xoom(s->c);
    if (ash_i_tick(s->c->sh, 1 + (unsigned)(b->n >> 10))) ash_i_quit(s->c, 1);
}
static void put(sed *s, sout *o, const char *p, size_t n) { /* as it is; at most the newline that is due before it */
    if (o->missing) ash_i_putc(o->b, s->eol), o->missing = 0;
    ash_i_put(o->b, p, n);
    if (o->b->n < 4096 && !o->b->err) return;
    if (o->f) drain(o);
    else ash_i_more(s->c);
}
static void put_line(sed *s, sout *o, const char *p, size_t n, int nl) {
    put(s, o, p, n);
    if (nl) ash_i_putc(o->b, s->eol);
    o->missing = !nl;
}
static void show(sed *s, sout *o) { put_line(s, o, ash_i_str(s->p), s->p->n, s->nl); }

static int open_next(sed *s) { /* 1: c->in is the next file that can be read */
    ash_call *const c = s->c;
    while (s->file < MAX(c->argc, 1)) {
        const char *const name = c->argc ? c->argv[s->file] : "-", *const path = s->in_place && !strcmp(name, "-") ? "./-" : name;
        const int was = c->st;
        ash_stat st;
        int e;
        s->file++;
        c->bad = 4;
        if (s->in_place && !ash_i_stat(c->sh, path, 1, &st) && st.type != 'f') {
            ash_i_err(c, "couldn't edit %s: not a regular file", name);
            continue;
        }
        if ((e = ash_i_in_open(c, &c->in, path)) != 0) {
            ash_i_err(c, "can't read %s: %e", name, e);
            c->st = MAX(was, 2);
            continue;
        }
        if (s->in_place) {
            if (!(s->neu = ash_i_new_open(c, path, st.mode & 07777))) continue;
            ash_i_flush(c);
            c->to = s->neu->f, s->std.missing = 0;
        }
        c->in.delim = s->eol;
        s->name = path;
        return s->have_in = 1;
    }
    return 0;
}
static void close_in(sed *s) {
    ash_call *const c = s->c;
    const int e = c->in.err;
    if (!s->have_in) return;
    s->have_in = 0;
    if (e) ash_i_err(c, "read error on %s: %e", s->name, e);
    ash_i_in_close(&c->in); /* first: an open file is not replaced on Windows */
    if (!s->in_place) return;
    if (ash_i_flush(c)) ash_i_quit(c, 4);
    c->to = NULL;
    if (e) return;
    if (s->suffix) {
        const char *const base = ash_i_base(s->name), *to = ash_i_replace(c, ash_i_xdup(c, s->suffix, strlen(s->suffix)), "*", base);
        int k;
        if (!strchr(s->suffix, '*')) to = ash_i_xfmt(c, "%s%s", base, to);
        if (!strchr(s->suffix, '/')) to = ash_i_xfmt(c, "%s%s", ash_i_xdup(c, s->name, (size_t)(base - s->name)), to);
        if ((k = ash_i_rename(c->sh, s->name, to)) != 0) {
            ash_i_err(c, "cannot rename %s: %e", s->name, k);
            return;
        }
    }
    ash_i_new_done(c, s->neu);
}
static int more(sed *s) { /* another line, of this file or, unless they are separate, of the next */
    ash_call *const c = s->c;
    for (;;) {
        if (s->have_in) {
            if (c->in.at < c->in.n || ash_i_fill(&c->in)) return 1;
            if (s->separate && s->started) return 0;
            close_in(s);
        }
        if (s->quit || !open_next(s)) return 0;
        if (s->separate) s->line = 0, s->started = 1;
    }
}
static int read_line(sed *s, int add) { /* into the pattern space; 0: no more */
    char *p;
    size_t n;
    if (!more(s) || !ash_i_line(&s->c->in, &p, &n)) return 0;
    if (add) ash_i_putc(s->p, s->eol);
    else s->p->n = 0;
    ash_i_put(s->p, p, n);
    s->nl = s->c->in.ended;
    s->line++;
    check(s, s->p);
    return 1;
}
static void close_r(void *r) { ash_i_in_close(&((rfile *)r)->in); }
static rfile *open_r(sed *s, const cmd *c, rfile *r) {
    if (!r) r = (rfile *)ash_i_xnew(s->c, sizeof *r), ash_i_later(s->c, close_r, r);
    const int e = ash_i_in_open(s->c, &r->in, c->s);
    if (e == E_NOMEM || e == E_ISDIR) r->in.err = e; /* one that is not there is nothing */
    r->name = c->s, r->in.delim = s->eol;
    return r;
}
static void good(sed *s, const rfile *r) {
    if (r->in.err) s->c->bad = 4, ash_i_die(s->c, "read error on %s: %e", r->name, r->in.err);
}
static void line_of(sed *s, const cmd *c) { /* R: the line is read now, and put in the queue with its newline if it has one */
    rfile *r = s->rfiles;
    char *p;
    size_t n;
    while (r && strcmp(r->name, c->s)) r = r->next;
    if (!r) r = open_r(s, c, NULL), r->next = s->rfiles, s->rfiles = r;
    if (r->in.f && ash_i_line(&r->in, &p, &n)) {
        n += (size_t)r->in.ended;
        ash_i_put(s->q, &c, sizeof c), ash_i_put(s->q, &n, sizeof n), ash_i_put(s->q, p, n);
    }
    good(s, r);
}
static void say_later(sed *s) {
    const char *q = ash_i_str(s->q), *const end = q + s->q->n;
    if (s->q->err) ash_i_xoom(s->c);
    if (q < end) put(s, &s->std, "", 0); /* whatever it is, and be it nothing: on a line of its own */
    while (q < end) {
        const cmd *c;
        size_t n;
        memcpy(&c, q, sizeof c), q += sizeof c;
        if (c->op == 'a') {
            if (c->s) put(s, &s->std, c->s, c->len);
        } else if (c->op == 'R') {
            memcpy(&n, q, sizeof n), q += sizeof n;
            put(s, &s->std, q, n), q += n;
        } else {
            rfile *const r = s->one = open_r(s, c, s->one);
            for (; r->in.f && ash_i_fill(&r->in); r->in.at = r->in.n) put(s, &s->std, r->in.buf + r->in.at, r->in.n - r->in.at);
            good(s, r);
            ash_i_in_close(&r->in);
        }
    }
    s->q->n = 0;
}

/* ------------------------------------------------------------------ running */

static int search(sed *s, ash_re *re, size_t from, ptrdiff_t *cap) {
    int r;
    if (!re && !(re = s->last)) s->c->bad = 1, bad(s, "no previous regular expression");
    s->last = re;
    s->c->bad = 4;
    r = ash_i_re_exec(re, ash_i_str(s->p), s->p->n, from, cap);
    if (r < 0) ash_i_die(s->c, "the regular expression takes too long or too much memory");
    if (ash_i_tick(s->c->sh, ash_i_re_cost(re))) ash_i_quit(s->c, 1);
    return r;
}
static int is(sed *s, const addr *a) {
    if (a->type == A_LINE || (a->type == A_STEP && !a->step)) return s->line == a->n;
    if (a->type == A_STEP) return s->line >= a->n && (s->line - a->n) % a->step == 0;
    if (a->type == A_LAST) return !more(s);
    return a->type == A_RE && search(s, a->re, 0, NULL);
}
static int selected(sed *s, cmd *c) {
    const int open = c->b.type == A_RE || c->b.type == A_LAST;
    if (!c->b.type) return !c->a.type || is(s, &c->a);
    if (c->active) {
        if (open) return c->active = !is(s, &c->b), 1;
        c->active = s->line < c->n;
        if (s->line <= c->n) return 1;
    }
    if (!is(s, &c->a)) return 0;
    c->n = c->b.n;
    if (c->b.type == A_PLUS) c->n = c->n > INT64_MAX - s->line ? INT64_MAX : s->line + c->n;
    if (c->b.type == A_MULT) c->n = c->n ? (s->line + c->n - 1) / c->n * c->n : s->line;
    c->active = c->b.type == A_LAST ? more(s) : open || c->n > s->line;
    return 1;
}

static void put_cased(ash_buf *b, const char *p, size_t n, char *how) { /* what \U \L (how[0]) \u \l (how[1]) make of it */
    size_t i, k;
    if (!how[0] && !how[1]) {
        ash_i_put(b, p, n);
        return;
    }
    for (i = 0; i < n; i += k) {
        uint32_t cp;
        const char h = how[1] ? how[1] : how[0];
        k = letter(p + i, n - i, &cp);
        if (cp < ASH_BAD_CHAR && h) cp = (h | 32) == 'u' ? ash_i_upper(cp) : ash_i_lower(cp);
        how[1] = 0;
        ash_i_put_char(b, cp);
    }
}
static void swap(sed *s) {
    ash_buf *const t = s->p;
    check(s, s->acc);
    s->p = s->acc, s->acc = t;
}
static void do_subst(sed *s, const cmd *c) {
    const char *const p = ash_i_str(s->p);
    const size_t n = s->p->n;
    size_t from = 0, k;
    int64_t count = 0;
    int did = 0;
    ash_buf *const o = s->acc;
    ptrdiff_t *const cap = s->cap, end = -1;
    o->n = 0;
    while (from <= n && search(s, c->re, from, cap)) {
        const size_t a = (size_t)cap[0], z = (size_t)cap[1];
        const char *t = c->s, *const stop = t + c->len;
        char how[2] = {0, 0};
        if (!c->re && c->n > ash_i_re_groups(s->last)) bad(s, ash_i_xfmt(s->c, "invalid reference \\%l on `s' command's RHS", c->n));
        ash_i_put(o, p + from, a - from);
        if (a == z && cap[0] == end) { /* nothing, right behind a match: does not count */
        } else if (++count < c->nth) {
            ash_i_put(o, p + a, z - a);
        } else {
            for (did = 1; t < stop;) {
                const char *const q = (const char *)memchr(t, '\\', (size_t)(stop - t));
                k = (size_t)((q ? q : stop) - t);
                put_cased(o, t, k, how);
                t += k;
                if (!q) break;
                if (IS_DIGIT(q[1])) {
                    const ptrdiff_t *const g = cap + 2 * (q[1] - '0');
                    if (g[0] >= 0) put_cased(o, p + g[0], (size_t)(g[1] - g[0]), how);
                } else if (q[1] == '\\') {
                    put_cased(o, q, 1, how);
                } else if (IS_LOWER(q[1])) {
                    how[1] = q[1];
                } else {
                    how[0] = q[1] == 'E' ? 0 : q[1], how[1] = 0;
                }
                t += 2;
            }
        }
        end = cap[1];
        from = z;
        if (a == z) {
            uint32_t cp;
            k = z < n ? letter(p + z, n - z, &cp) : 1;
            if (z < n) ash_i_put(o, p + z, k);
            from = z + k;
        }
        if (did && !c->global) break;
        if (o->err || o->n > s->c->sh->fam->max_expand * 8) break;
    }
    if (!did) return;
    if (from < n) ash_i_put(o, p + from, n - from);
    swap(s);
    s->replaced = 1;
    if (c->print) show(s, &s->std);
    if (c->out) show(s, c->out);
}
static void do_map(sed *s, const cmd *c) {
    size_t i, k, l;
    s->acc->n = 0;
    for (i = 0; i < s->p->n; i += l) {
        uint32_t cp;
        l = letter(s->p->p + i, s->p->n - i, &cp);
        for (k = 0; k < c->map_n && c->map[2 * k] != cp; k++) {
        }
        ash_i_put_char(s->acc, k < c->map_n ? c->map[2 * k + 1] : cp);
    }
    swap(s);
}
static void do_list(sed *s, int64_t wrap) {
    ASH_TABLE(char) F[] = "\\\a\b\f\n\r\t\v", T[] = "\\abfnrtv";
    ash_buf *const b = s->acc;
    size_t i;
    int64_t col = 0;
    b->n = 0;
    for (i = 0; i < s->p->n; i++) {
        const uint8_t ch = (uint8_t)s->p->p[i];
        const char *const q = ch ? strchr(F, ch) : NULL;
        const int k = q ? 2 : ch >= 32 && ch < 127 ? 1 : 4;
        if (wrap > 1 && col + k > wrap - 1) ash_i_puts(b, "\\\n"), col = 0;
        if (k == 4) ash_i_fmt(b, "\\%03o", (unsigned)ch);
        else ash_i_fmt(b, k == 1 ? "%c" : "\\%c", q ? T[q - F] : ch);
        col += k;
    }
    ash_i_puts(b, "$\n");
    put(s, &s->std, ash_i_str(b), b->n);
}
static void copy(sed *s, ash_buf *to, const ash_buf *from, int add) {
    if (add) ash_i_putc(to, s->eol);
    else to->n = 0;
    ash_i_put(to, ash_i_str(from), from->n);
    check(s, to);
}

static void run(sed *s) {
    int again = 0, i, pc, print; /* again: D, the rest is gone over without a new line */
    while (!s->quit) {
        if (!again && !read_line(s, 0)) {
            if (!s->have_in || !s->separate || s->quit) break;
            close_in(s); /* on with the next file */
            s->started = 0;
            continue;
        }
        again = s->replaced = pc = 0, print = 1;
        while (pc < s->n) {
            cmd *const c = &s->v[pc++];
            const char *const nl = (const char *)(strchr("DPW", c->op) ? memchr(ash_i_str(s->p), s->eol, s->p->n) : NULL);
            if (selected(s, c) == c->not_) {
                if (c->op == '{') pc = c->to;
                continue;
            }
            switch (c->op) {
                case '=': put(s, &s->std, "", 0), ash_i_fmt(s->std.b, "%l\n", s->line); break;
                case 'F': put(s, &s->std, "", 0), ash_i_fmt(s->std.b, "%s\n", s->name); break;
                case 'R': line_of(s, c); break;
                case 'a': case 'r': ash_i_put(s->q, &c, sizeof c); break;
                case 'c':
                    print = 0, pc = s->n;
                    if (c->b.type && c->active) break;
                    /* fall through */
                case 'i':
                    if (c->s) put(s, &s->std, c->s, c->len);
                    break;
                case 'b': case 't': case 'T':
                    i = c->op == 'b' || (c->op == 't') == s->replaced;
                    if (c->op != 'b') s->replaced = 0;
                    if (!i) break;
                    if (c->to < pc) check(s, s->p);
                    pc = c->to;
                    break;
                case 'D':
                    if (nl) {
                        const size_t k = (size_t)(nl + 1 - s->p->p);
                        memmove(s->p->p, nl + 1, s->p->n - k + 1);
                        s->p->n -= k;
                        again = 1;
                        check(s, s->p);
                    }
                    /* fall through */
                case 'd': print = 0, pc = s->n; break;
                case 'g': case 'G': 
                    copy(s, s->p, s->h, c->op == 'G');
                    if (c->op == 'g') s->nl = s->hold_nl;
                    break;
                case 'h': case 'H': 
                    copy(s, s->h, s->p, c->op == 'H');
                    if (c->op == 'h') s->hold_nl = s->nl;
                    break;
                case 'x': {
                    ash_buf *const t = s->p;
                    i = s->nl, s->nl = s->hold_nl, s->hold_nl = i;
                    s->p = s->h, s->h = t;
                    break;
                }
                case 'n': case 'N':
                    if (!more(s)) { /* the rest of the script is not run */
                        pc = s->n;
                        s->quit = !s->separate;
                        break;
                    }
                    if (c->op == 'n' && !s->quiet) show(s, &s->std);
                    say_later(s);
                    read_line(s, c->op == 'N');
                    break;
                case 'l': do_list(s, c->n); break;
                case 'p': show(s, &s->std); break;
                case 'P': case 'W': put_line(s, c->op == 'P' ? &s->std : c->out, ash_i_str(s->p), nl ? (size_t)(nl - s->p->p) : s->p->n, nl ? 1 : s->nl); break;
                case 'w': show(s, c->out); break;
                case 'q': case 'Q':
                    s->quit = 1, pc = s->n;
                    s->c->st = (int)(c->n & 255);
                    if (c->op == 'Q') print = 0, s->q->n = 0;
                    break;
                case 's': do_subst(s, c); break;
                case 'y': do_map(s, c); break;
                case 'z': s->p->n = 0; break;
                default: break; /* { } : v */
            }
        }
        if (s->p->err | s->h->err | s->acc->err | s->q->err) ash_i_xoom(s->c);
        if (print && !s->quiet) show(s, &s->std);
        say_later(s);
    }
    close_in(s);
}

int ash_i_bi_sed_(ash_call *c) {
    sed *const s = (sed *)ash_i_xnew(c, sizeof *s);
    const unsigned o = ash_i_opts(c, "nErszui?e+f@l:\1", "quiet=n,silent=n,regexp-extended=E,expression=e,file=f,in-place=i,separate=s,null-data=z,zero-terminated=z,unbuffered=u,line-length=l,posix=\1,debug=\1,follow-symlinks=\1,sandbox=\1");
    char *a, *b;
    s->c = c, s->std.b = &c->out, s->hold_nl = 1, s->wrap = 70;
    s->quiet = o & 1, s->ere = (o & 6) != 0, s->in_place = (o & 64) != 0, s->separate = (o & (8 | 64)) != 0, s->eol = o & 16 ? 0 : '\n';
    s->suffix = c->oa[0] && *c->oa[0] ? c->oa[0] : NULL;
    s->p = ash_i_xbuf(c), s->h = ash_i_xbuf(c), s->acc = ash_i_xbuf(c), s->q = ash_i_xbuf(c);
    if (c->oa[3] && (!ash_i_int(c->oa[3], &s->wrap) || s->wrap < 0)) ash_i_die(c, "invalid line length: %s", c->oa[3]);
    if (!(o & (128 | 256))) {
        if (!c->argc) {
            ash_i_usage(c);
            return 1;
        }
        c->oa[1] = c->argv[0], c->argv++, c->argc--;
    }
    if (!c->oa[1]) c->oa[1] = ash_i_xdup(c, "", 0);
    for (a = b = c->oa[1]; *a; a++) /* scripts with \r\n */
        if (*a != '\r' || a[1] != '\n') *b++ = *a;
    *b = 0;
    s->text = s->at = c->oa[1];
    parse(s);
    run(s);
    return c->st;
}
