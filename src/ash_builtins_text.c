/* ash_builtins_text.c - cat, head, tail, wc, grep, sort, uniq, cut, tr, tee, cmp, tac: as GNU has them. */
#include "ash_internal.h"

#define FN(name) int ash_i_bi_##name##_(ash_call *c)

static void rest(ash_call *c) { /* of the input: goes to the output */
    ash_in *const in = &c->in;
    while (in->at < in->n || ash_i_fill(in)) {
        const size_t at = in->at;
        in->at = in->n;
        ash_i_out(c, in->buf + at, in->n - at);
    }
}

/* ------------------------------------------------------------------ cat, tac, tee */

FN(cat) {
    enum { N = 1, B = 2, S = 4, A = 8, E = 16, T = 32, V = 64, VE = 128, VT = 256 };
    const unsigned o = ash_i_opts(c, "nbsAETvetu", "number=n,number-nonblank=b,squeeze-blank=s,show-all=A,show-ends=E,show-tabs=T,show-nonprinting=v");
    ash_in *const in = &c->in;
    int64_t no = 0;
    int fresh = 1, blank = 0;
    while (ash_i_next(c)) {
        if (ash_i_is_out(c, in->f)) {
            ash_i_err(c, "%s: input file is output file", c->file);
            continue;
        }
        if (!(o & 511)) rest(c);
        while (ash_i_fill(in)) {
            for (; in->at < in->n; in->at++) {
                int ch = (uint8_t)in->buf[in->at];
                if (fresh) {
                    const int was = blank;
                    blank = ch == '\n';
                    if (blank && was && o & S) continue;
                    if (o & B ? !blank : o & N) ash_i_outf(c, "%6l\t", ++no);
                }
                fresh = ch == '\n';
                if (fresh) {
                    if (o & (A | E | VE)) ash_i_outc(c, '$');
                } else if (ch == '\t') {
                    if (o & (A | T | VT)) ash_i_outc(c, '^'), ch = 'I';
                } else if (o & (A | V | VE | VT)) {
                    if (ch >= 128) ash_i_outs(c, "M-"), ch -= 128;
                    if (ch < 32 || ch == 127) ash_i_outc(c, '^'), ch ^= 64;
                }
                ash_i_outc(c, ch);
            }
        }
    }
    return c->st;
}

FN(tee) {
    const unsigned o = ash_i_opts(c, "aip", "append=a,ignore-interrupts=i");
    ash_file **const f = (ash_file **)ash_i_xnew(c, (size_t)(c->argc + 1) * sizeof *f);
    const int n = c->argc;
    int i, e;
    for (i = 0; i < n; i++) f[i] = ash_i_xopen(c, c->argv[i], HOW_WRITE | HOW_CREATE | (o & 1 ? HOW_APPEND : HOW_TRUNC));
    c->argc = 0;
    ash_i_next(c), c->file = "read error";
    while (ash_i_fill(&c->in)) {
        for (i = 0; i < n; i++)
            if (f[i] && (e = ash_i_write(c->sh, f[i], c->in.buf, c->in.n)) != 0) f[i] = NULL, ash_i_err(c, "%s: %e", c->argv[i], e);
        c->in.at = c->in.n;
        ash_i_out(c, c->in.buf, c->in.n);
    }
    return c->st;
}

/* ------------------------------------------------------------------ head, tail */

static void first(ash_call *c, int bytes, uint64_t n, int z, int show) { /* takes n lines or bytes from the input */
    ash_in *const in = &c->in;
    while (n && (in->at < in->n || ash_i_fill(in))) {
        const char *const p = in->buf + in->at, *q;
        size_t k = in->n - in->at;
        if (bytes) {
            if (k > n) k = (size_t)n;
            n -= k;
        } else if ((q = (const char *)memchr(p, z, k)) != NULL) {
            k = (size_t)(q - p) + 1, n--;
        }
        in->at += k;
        if (show) ash_i_out(c, p, k);
    }
}
/* reads to the end and keeps the last n in the buffer; what is in front is shown or not. Was there any? */
static int last(ash_call *c, int bytes, uint64_t n, int z, int show) {
    ash_in *const in = &c->in;
    uint64_t have = 0;
    int more, any = 0;
    do {
        size_t was = in->n - in->at, from = 0;
        const char *p, *q;
        more = ash_i_fill(in);
        if (!in->buf) return 0;
        p = in->buf + in->at;
        if (bytes) {
            if (in->n - in->at > n) from = in->n - in->at - (size_t)n;
        } else {
            for (; was < in->n - in->at; was++) have += p[was] == (char)z;
            if (!more && was && p[was - 1] != (char)z) have++; /* a last line without its end is one */
            for (; have > n; have--) {
                q = (const char *)memchr(p + from, z, was - from);
                from = q ? (size_t)(q - p) + 1 : was;
            }
        }
        in->at += from, any |= from > 0;
        if (show) ash_i_out(c, p, from);
    } while (more);
    return any;
}
static int part(ash_call *c, int tail) {
    enum { N = 1, C = 2, NUM = 4, Q = 8, V = 16, Z = 32, F = 64 | 128 };
    const unsigned o = ash_i_opts(c, tail ? "(n:c:#:)(qv)zfFs:" : "(n:c:#:)(qv)z", &"follow=f,sleep-interval=s,lines=n,bytes=c,quiet=q,silent=q,verbose=v,zero-terminated=z"[tail ? 0 : 26]);
    const int bytes = o & C ? 1 : 0, z = o & Z ? 0 : '\n';
    const char *s = c->oa[o & N ? 0 : bytes ? 1 : 2];
    ash_in *const in = &c->in;
    uint64_t n = 10;
    int heads = 0, sign = 0;
    if (s) {
        if (*s == '-' || *s == '+') sign = *s++;
        n = ash_i_xsize(c, s, bytes ? "number of bytes" : "number of lines");
    }
    c->cannot = "cannot open '%s' for reading: %e";
    while (ash_i_next(c)) {
        if (o & V || (!(o & Q) && c->argc > 1)) ash_i_outf(c, "%s==> %s <==\n", heads++ ? "\n" : "", strcmp(c->file, "-") ? c->file : "standard input");
        if (!tail) {
            if (sign != '-') {
                first(c, bytes, n, z, 1);
            } else {
                last(c, bytes, n, z, 1);
                in->at = in->n;
            }
            continue;
        }
        if (sign == '+') {
            first(c, bytes, n - (n > 0), z, 0);
        } else {
            int64_t at, end, got;
            uint64_t back = bytes ? n : 65536;
            if (A_GET(&in->f->kind) == F_OS && in->f->seek && in->f->mem.n <= in->f->at && !ash_i_os_seek(in->f->os, 0, 1, &at) && !ash_i_os_seek(in->f->os, 0, 2, &end))
                do { /* a file: only its last part, or more of it when that is not enough */
                    got = end > at && (uint64_t)(end - at) > back ? end - (int64_t)back : at;
                    ash_i_os_seek(in->f->os, got, 0, &got);
                    in->at = in->n = 0, in->eof = 0;
                    back *= 8;
                } while (!last(c, bytes, n, z, 0) && got > at && !bytes);
            else last(c, bytes, n, z, 0);
        }
        rest(c);
        while (o & F && c->at >= c->argc && (in->f->seek || IS_TTY(in->f) || strcmp(c->file, "-"))) { /* a pipe has an end */
            in->eof = 0;
            rest(c);
            ash_i_flush(c);
            if (ash_i_sleep(c->sh, 200000000)) break;
        }
    }
    return c->st;
}
FN(head) { return part(c, 0); }
FN(tail) { return part(c, 1); }

/* ------------------------------------------------------------------ wc */

enum { WC_L = 1, WC_W = 2, WC_M = 4, WC_C = 8 };
static void counts(ash_call *c, const uint64_t v[4], unsigned what, int width, const char *name) {
    int i, any = 0;
    for (i = 0; i < 4; i++)
        if (what >> i & 1) ash_i_outf(c, any++ ? " %*l" : "%*l", width, (int64_t)v[i]);
    ash_i_outf(c, name ? " %s\n" : "\n", name);
}
FN(wc) {
    unsigned o = ash_i_opts(c, "lwmc", "lines=l,words=w,chars=m,bytes=c");
    ash_in *const in = &c->in;
    uint64_t all[4] = {0}, total = 0;
    int i, width = 1, least = 1;
    if (!o) o = WC_L | WC_W | WC_C;
    if (c->argc > 1 || o & (o - 1)) { /* the columns are as wide as the sum of the sizes */
        for (i = 0; !i || i < c->argc; i++) {
            const char *name = c->argc ? c->argv[i] : "-";
            ash_file *const f = c->sh->fd[0];
            const int std = !strcmp(name, "-");
            ash_stat x;
            if (std ? f && A_GET(&f->kind) == F_OS && !ash_i_os_fstat(f, &x) : !ash_i_stat(c->sh, name, 1, &x)) {
                if (x.type == 'f') total += x.size;
                else least = 7;
            } else if (std) {
                least = 7;
            }
        }
        for (; total >= 10; total /= 10) width++;
        if (width < least) width = least;
    }
    while (ash_i_next(c)) {
        uint64_t v[4] = {0};
        int word = 0;
        while (ash_i_fill(in) || in->at < in->n) {
            const char *p = in->buf + in->at, *const end = in->buf + in->n;
            if (!(o & (WC_W | WC_M))) {
                v[3] += in->n - in->at, in->at = in->n;
                while (o & WC_L && (p = (const char *)memchr(p, '\n', (size_t)(end - p))) != NULL) v[0]++, p++;
                continue;
            }
            while (p < end) {
                uint32_t ch;
                const int k = ash_i_utf8(p, (size_t)(end - p), &ch);
                if (!k && end - p < 4 && !in->eof && !in->err) break; /* the rest of it comes with the next block */
                p += k ? k : 1;
                v[2] += k > 0;
                if (ash_i_kind(ch) & K_SPACE) word = 0;
                else if (!word) word = 1, v[1]++;
                v[0] += ch == '\n';
            }
            v[3] += (size_t)(p - in->buf) - in->at;
            in->at = (size_t)(p - in->buf);
        }
        counts(c, v, o, width, c->argc ? c->file : NULL);
        for (i = 0; i < 4; i++) all[i] += v[i];
    }
    if (c->argc > 1) counts(c, all, o, width, "total");
    return c->st;
}

/* ------------------------------------------------------------------ grep */

enum {
    G_E = 1, G_F = 2, G_i = 4, G_v = 8, G_n = 16, G_c = 32, G_l = 64, G_L = 128, G_o = 256, G_q = 512, G_s = 1024, G_H = 2048, G_h = 4096,
    G_w = 8192, G_x = 16384, G_r = 32768, G_R = 65536, G_z = 131072, G_a = 262144, G_I = 524288, G_Z = 1048576, G_e = 1 << 26, G_f = 1 << 27
};
typedef struct grep {
    ash_call *c;
    ash_re *re; /* NULL: there is no pattern, nothing matches */
    ash_buf *held;
    int64_t before, after, max;
    int names, found, any, depth, color;
    char z;
} grep;

static void grep_name(grep *g, const char *name, int sep) {
    const char ch = (char)sep;
    ash_i_paint(g->c, g->color ? "35" : NULL, name, strlen(name));
    if (g->c->o & G_Z || ch == '\n') ash_i_outc(g->c, g->c->o & G_Z ? 0 : ch);
    else ash_i_paint(g->c, g->color ? "36" : NULL, &ch, 1);
}
static int grep_find(grep *g, const char *s, size_t n, size_t from, ptrdiff_t *cap) {
    const int hit = g->re ? ash_i_re_exec(g->re, s, n, from, cap) : 0;
    if (g->re && ash_i_tick(g->c->sh, ash_i_re_cost(g->re))) ash_i_quit(g->c, 1);
    return hit;
}
static void grep_line(grep *g, const char *name, int64_t no, int sep, const char *s, size_t n) {
    ash_call *c = g->c;
    const char ch = (char)sep;
    size_t at = 0, i = 0;
    ptrdiff_t cap[2 * RE_GROUPS];
    if (g->names) grep_name(g, name, sep);
    if (c->o & G_n) {
        const char *const d = ash_i_num(c->sh, no);
        ash_i_paint(c, g->color ? "32" : NULL, d, strlen(d));
        ash_i_paint(c, g->color ? "36" : NULL, &ch, 1);
    }
    while (g->color && sep == ':' && !(c->o & (G_v | G_o)) && i <= n && grep_find(g, s, n, i, cap) > 0) {
        i = (size_t)cap[1] + (cap[1] == cap[0]);
        if (cap[1] == cap[0]) continue;
        ash_i_out(c, s + at, (size_t)cap[0] - at);
        ash_i_paint(c, "1;31", s + cap[0], (size_t)(cap[1] - cap[0]));
        at = i;
    }
    ash_i_paint(c, g->color && c->o & G_o ? "1;31" : NULL, s + at, n - at);
    ash_i_outc(c, g->z);
}
static int grep_file(grep *g, const char *name) { /* was anything selected? */
    ash_call *const c = g->c;
    ash_in *const in = &c->in;
    ash_buf *const held = g->held; /* the lines in front that may still be wanted */
    const unsigned o = c->o;
    ptrdiff_t cap[2 * RE_GROUPS];
    int64_t no = 0, hits = 0, last = 0, left = 0, kept = 0;
    int binary = 0;
    char *s;
    size_t n;
    in->delim = g->z, held->n = 0;
    while (g->max && ash_i_line(in, &s, &n)) {
        int hit;
        if (!binary && g->z && !(o & G_a) && memchr(no ? s : in->buf, 0, no ? n : in->n)) {
            if (o & G_I) return 0;
            binary = 1;
        }
        hit = grep_find(g, s, n, 0, o & G_o ? cap : NULL);
        if (hit < 0) {
            ash_i_err(c, "%s: a regular expression took too many steps", name);
            break;
        }
        no++;
        if (hit == !(o & G_v) && hits < g->max) { /* behind the last one there is only context */
            hits++;
            if (o & (G_q | G_l | G_L)) break;
            if (o & G_c) {
                if (hits == g->max) break;
                continue;
            }
            if (binary) {
                ash_i_say(c->sh, "%s: %s: binary file matches", c->name, name);
                break;
            }
            if ((g->before || g->after) && g->any && no - kept > last + 1) ash_i_paint(c, g->color ? "36" : NULL, "--", 2), ash_i_outc(c, '\n');
            for (; kept; kept--) {
                const char *e = (const char *)memchr(held->p, g->z, held->n);
                const size_t k = (size_t)(e - held->p) + 1;
                grep_line(g, name, no - kept, '-', held->p, k - 1);
                memmove(held->p, held->p + k, held->n -= k);
            }
            if (!(o & G_o)) {
                grep_line(g, name, no, ':', s, n);
            } else if (hit) {
                do {
                    if (cap[1] > cap[0]) grep_line(g, name, no, ':', s + cap[0], (size_t)(cap[1] - cap[0]));
                    else cap[1]++;
                } while ((size_t)cap[1] <= n && grep_find(g, s, n, (size_t)cap[1], cap) > 0);
            }
            g->any = 1, last = no, left = g->after;
        } else if (left) {
            left--, last = no;
            grep_line(g, name, no, '-', s, n);
        } else if (g->before && !(o & (G_c | G_o))) {
            ash_i_put(held, s, n);
            ash_i_putc(held, g->z);
            if (held->err) ash_i_xoom(c);
            if (++kept > g->before) {
                const size_t k = (size_t)((const char *)memchr(held->p, g->z, held->n) - held->p) + 1;
                memmove(held->p, held->p + k, held->n -= k);
                kept--;
            }
        }
        if (hits == g->max && !left) break;
    }
    if (in->err && !(o & G_s)) ash_i_err(c, c->cannot, name, in->err);
    if (in->err) c->st = 2;
    if (o & G_c) {
        if (g->names) grep_name(g, name, ':');
        ash_i_outf(c, "%l\n", hits);
    }
    return hits > 0;
}
int ash_i_listed(ash_call *c, const char *pats, const char *name, int top) { /* one pattern a line */
    char one[256];
    for (; pats && *pats; pats += *pats == '\n') {
        size_t n = 0;
        for (; *pats && *pats != '\n'; pats++)
            if (n < sizeof one - 1) one[n++] = *pats;
        one[n] = 0;
        if (ash_i_match(c->sh, one, ash_i_base(name), 0) || (top && ash_i_match(c->sh, one, name, 0))) return 1;
    }
    return 0;
}
static void grep_path(void *ctx, const ash_ent *x) { /* c->path; x NULL: an operand */
    grep *const g = (grep *)ctx;
    ash_call *const c = g->c;
    const unsigned o = c->o;
    const char *name = c->path->p;
    const int std = !x && !strcmp(name, "-");
    ash_stat st;
    int e, hit;
    st.type = 'f';
    e = std ? 0 : ash_i_stat(c->sh, *name ? name : ".", !x || o & G_R, &st);
    if (!e && st.type == 'd' && o & (G_r | G_R)) {
        if (*name && ash_i_listed(c, c->oa[9], name, !x)) return;
        if (ash_i_loop(c->above, &st)) {
            e = c->st;
            if (!(o & G_s)) ash_i_err(c, "%s: warning: recursive directory loop", name);
            c->st = e;
            return;
        }
        if (!(e = ash_i_each(c, &st, grep_path, g))) return;
        name = c->path->p;
    } else if (!e) {
        if (x && st.type != 'f') return;
        if (!std && (ash_i_listed(c, c->oa[8], name, !x) || (c->oa[7] && !ash_i_listed(c, c->oa[7], name, !x)))) return;
        e = st.type == 'd' ? E_ISDIR : ash_i_in_open(c, &c->in, name);
    }
    if (e) {
        if (!(o & G_s)) ash_i_err(c, c->cannot, name, e);
        c->st = 2;
        return;
    }
    if (std) name = "(standard input)";
    if (ash_i_is_out(c, c->in.f) && !(o & (G_q | G_l | G_L | G_c))) {
        ash_i_err(c, "%s: input file is also the output", name);
        hit = 0;
    } else {
        hit = grep_file(g, name);
    }
    ash_i_in_close(&c->in);
    if (o & (G_l | G_L) && hit == !(o & G_L)) grep_name(g, name, '\n');
    g->found |= hit; /* with -L too: a line was selected */
    if (o & G_q && hit) ash_i_quit(c, 0);
    ash_i_more(c);
}
static void re_free(void *re) { ash_i_re_free((ash_re *)re); }
ash_re *ash_i_xre(ash_call *c, const char *pat, size_t n, int flags, const char **err) {
    const char *why;
    ash_re *const re = ash_i_re_new(pat, n, flags, err ? err : &why);
    if (!re && err) return NULL;
    if (!re) ash_i_die(c, "%s", why);
    ash_i_later(c, re_free, re);
    return re;
}
FN(grep) {
    grep g;
    unsigned o;
    int i;
    memset(&g, 0, sizeof g);
    c->bad = 2;
    o = ash_i_opts(c, "(EF)ivnc(lL)oqs(Hh)wxrRzaIZ#:A:B:C:m:e+f@\1+\2+\3+\4?",
                   "extended-regexp=E,fixed-strings=F,ignore-case=i,invert-match=v,line-number=n,count=c,files-with-matches=l,files-without-match=L,quiet=q,silent=q,"
                   "no-messages=s,only-matching=o,recursive=r,dereference-recursive=R,with-filename=H,no-filename=h,word-regexp=w,line-regexp=x,null-data=z,text=a,"
                   "null=Z,regexp=e,file=f,after-context=A,before-context=B,context=C,max-count=m,include=\1,exclude=\2,exclude-dir=\3,color=\4,colour=\4");
    if (o & G_q) o &= ~(unsigned)(G_l | G_L);
    if (o & (G_q | G_l | G_L)) o &= ~(unsigned)G_c;
    c->o = o;
    g.c = c, g.max = INT64_MAX, g.z = o & G_z ? 0 : '\n';
    g.held = ash_i_xbuf(c);
    g.color = ash_i_color(c, c->oa[10] && !*c->oa[10] ? NULL : c->oa[10]);
    for (i = 0; i < 5; i++)
        if (c->oa[i]) {
            const uint64_t n = ash_i_xsize(c, c->oa[i], i == 4 ? "max count" : "context length argument");
            if (i == 4) g.max = (int64_t)n;
            else if (i != 1) g.before = (int64_t)n;
            if (i < 4 && i != 2) g.after = (int64_t)n;
        }
    if (!(o & (G_e | G_f))) {
        if (!c->argc) ash_i_misuse(c, NULL);
        c->oa[5] = *c->argv++, c->argc--;
    }
    if (c->oa[5])
        g.re = ash_i_xre(c, c->oa[5], strlen(c->oa[5]),
                         RE_LENIENT | RE_LINES | (o & G_E ? RE_ERE : 0) | (o & G_F ? RE_LITERAL : 0) | (o & G_i ? RE_ICASE : 0) | (o & G_w ? RE_WORD : 0) | (o & G_x ? RE_LINE : 0) | (o & G_o || g.color ? 0 : RE_NOSUB), NULL);
    if ((!g.max || (!g.re && !(o & G_v))) && !(o & G_L)) return 1; /* nothing can be selected: no file is opened, no count given */
    g.names = o & G_H ? 1 : !(o & G_h) && (c->argc > 1 || o & (G_r | G_R));
    for (i = 0; !i || i < c->argc; i++) {
        ash_i_set_path(c, c->argc ? c->argv[i] : o & (G_r | G_R) ? "" : "-");
        grep_path(&g, NULL);
    }
    return c->st ? c->st : !g.found;
}

/* ------------------------------------------------------------------ sort */

enum { S_b = 1, S_f = 2, S_h = 4, S_n = 8, S_r = 16, S_V = 32, S_ALL = 63, S_s = 64, S_c = 128, S_C = 256, S_u = 512, S_z = 1024 };
#define SORT_LETTERS "bfhnrV"
typedef struct key {
    uint64_t f1, c1, f2, c2; /* from field and character (from 0), to field (0: the end of the line) and character (0: the end of the field) */
    unsigned how, end_b;     /* S_*; b behind the end */
} key;
typedef struct line {
    const char *s;
    size_t n;
} line;
typedef struct sorter {
    key *k;
    int n, tab;
    unsigned o;
} sorter;

static int is_blank(char ch) { return ch == ' ' || ch == '\t' || ch == '\n'; }
static const char *skip_blank(const char *s, const char *e) {
    while (s < e && is_blank(*s)) s++;
    return s;
}
static const char *past(const sorter *o, const char *s, const char *e) { /* the end of the field at s */
    if (o->tab < 0) s = skip_blank(s, e);
    while (s < e && (o->tab < 0 ? !is_blank(*s) : *s != (char)o->tab)) s++;
    return s;
}
static const char *place(const sorter *o, const line *l, uint64_t f, uint64_t c, int blank) { /* character c of field f, both from 0 */
    const char *s = l->s, *const e = s + l->n;
    while (f-- && s < e) {
        s = past(o, s, e);
        if (o->tab >= 0 && s < e) s++;
    }
    if (blank) s = skip_blank(s, e);
    return (uint64_t)(e - s) > c ? s + c : e;
}
static line key_of(const sorter *o, const key *k, const line *l) {
    line r;
    const char *b = l->s + l->n;
    r.s = place(o, l, k->f1, k->c1, k->how & S_b);
    if (k->f2) b = k->c2 ? place(o, l, k->f2 - 1, k->c2, (int)k->end_b) : past(o, place(o, l, k->f2 - 1, 0, 0), b);
    r.n = b > r.s ? (size_t)(b - r.s) : 0;
    return r;
}
static int bytes_cmp(line a, line b) {
    const int r = memcmp(a.s, b.s, MIN(a.n, b.n));
    return r ? r : (a.n > b.n) - (a.n < b.n);
}
typedef struct number { /* of any length: the digits in front of the point without zeros at the beginning, those behind it without any at the end */
    line whole, frac;
    int neg, unit;
} number;
static number num_of(line l) {
    ASH_TABLE(char) U[] = "KMGTPEZY";
    const char *s = skip_blank(l.s, l.s + l.n), *const e = l.s + l.n, *u;
    number r;
    r.neg = s < e && *s == '-', r.unit = 0;
    s += r.neg;
    while (s < e && *s == '0') s++;
    for (r.whole.s = s; s < e && IS_DIGIT(*s);) s++;
    r.whole.n = (size_t)(s - r.whole.s);
    if (s < e && *s == '.') s++;
    for (r.frac.s = s; s < e && IS_DIGIT(*s);) s++;
    r.frac.n = (size_t)(s - r.frac.s);
    while (r.frac.n && r.frac.s[r.frac.n - 1] == '0') r.frac.n--;
    if (!r.whole.n && !r.frac.n) r.neg = 0;
    else if (s < e && *s && (u = strchr(U, TO_UPPER(*s))) != NULL) r.unit = (int)(u - U) + 1;
    return r;
}
static int num_cmp(line a, line b, int units) {
    const number x = num_of(a), y = num_of(b);
    int r = x.neg == y.neg && units ? x.unit - y.unit : 0;
    if (x.neg != y.neg) return y.neg - x.neg;
    if (!r) r = (x.whole.n > y.whole.n) - (x.whole.n < y.whole.n);
    if (!r) r = bytes_cmp(x.whole, y.whole);
    if (!r) r = bytes_cmp(x.frac, y.frac);
    return x.neg ? -r : r;
}
static int text_cmp(line a, line b, unsigned fold) {
    size_t i;
    int r = 0;
    for (i = 0; fold && !r && i < MIN(a.n, b.n); i++) r = TO_UPPER((uint8_t)a.s[i]) - TO_UPPER((uint8_t)b.s[i]);
    return !fold ? bytes_cmp(a, b) : r ? r : (a.n > b.n) - (a.n < b.n);
}
static int line_cmp(const void *pa, const void *pb, void *ctx) {
    const sorter *o = (const sorter *)ctx;
    const line *a = (const line *)pa, *b = (const line *)pb;
    int i, r = 0;
    for (i = 0; i < o->n && !r; i++) {
        const key *k = &o->k[i];
        const unsigned how = k->how;
        const line x = key_of(o, k, a), y = key_of(o, k, b);
        if (how & (S_n | S_h)) r = num_cmp(x, y, (int)(how & S_h));
        else if (how & S_V) r = ash_i_filevercmp(x.s, x.n, y.s, y.n);
        else r = text_cmp(x, y, how & S_f);
        if (how & S_r) r = -r;
    }
    if (r || (o->n && o->o & (S_s | S_u))) return r;
    r = bytes_cmp(*a, *b);
    return o->o & S_r ? -r : r;
}
static const char *key_part(const char *s, uint64_t *f, uint64_t *ch, unsigned *how) {
    const char *l;
    for (*f = 0; IS_DIGIT(*s); s++) *f = *f * 10 + (unsigned)(*s - '0');
    if (*s == '.')
        for (s++; IS_DIGIT(*s); s++) *ch = *ch * 10 + (unsigned)(*s - '0');
    for (; *s && (l = strchr(SORT_LETTERS, *s)) != NULL; s++) *how |= 1u << (l - SORT_LETTERS);
    return s;
}
FN(sort) {
    sorter s;
    const char *p;
    line **v = NULL, *l;
    size_t n = 0, i;
    int at, z;
    c->bad = 2, c->cannot = "cannot read: %s: %e";
    s.o = ash_i_opts(c, SORT_LETTERS "scCuzmk+t:o:", "ignore-leading-blanks=b,ignore-case=f,human-numeric-sort=h,"
                     "numeric-sort=n,reverse=r,version-sort=V,stable=s,check=c,unique=u,zero-terminated=z,merge=m,key=k,field-separator=t,output=o");
    s.k = NULL, s.n = 0, s.tab = -1;
    z = s.o & S_z ? 0 : '\n';
    if (c->oa[1]) {
        s.tab = strcmp(c->oa[1], "\\0") ? (uint8_t)*c->oa[1] : 0;
        if (s.tab && c->oa[1][1]) ash_i_die(c, "multi-character tab '%s'", c->oa[1]);
    }
    for (p = c->oa[0] ? c->oa[0] : s.o & (S_ALL & ~(unsigned)S_r) ? "1" : ""; *p; p += *p == '\n') {
        key *k;
        const char *const from = p;
        unsigned how = 0;
        ash_i_xgrow(c, &s.k, (size_t)s.n, sizeof *k);
        k = (key *)memset(&s.k[s.n++], 0, sizeof *k);
        p = key_part(p, &k->f1, &k->c1, &k->how);
        if (*p == ',') {
            p = key_part(p + 1, &k->f2, &k->c2, &how);
            k->end_b = how & S_b, k->how |= how & ~(unsigned)S_b;
            if (!k->f2) p = "?";
        }
        if (!k->f1-- || (*p && *p != '\n')) ash_i_die(c, "invalid key: '%s'", from);
        if (k->c1) k->c1--;
        if (!k->how && !how) k->how = s.o & S_ALL, k->end_b = s.o & S_b;
    }
    for (at = 0; !at || at < c->argc; at++) {
        const ash_buf *b = ash_i_slurp(c, c->argc ? c->argv[at] : "-");
        const char *a = b->p, *const e = a + b->n, *q;
        for (; a < e; a = q + 1) {
            if (!(q = (const char *)memchr(a, z, (size_t)(e - a)))) q = e;
            ash_i_xgrow(c, &v, n, sizeof *v);
            v[n++] = l = (line *)ash_i_xnew(c, sizeof *l);
            l->s = a, l->n = (size_t)(q - a);
        }
    }
    if (s.o & (S_c | S_C)) {
        for (i = 1; i < n; i++)
            if (line_cmp(v[i - 1], v[i], &s) + !!(s.o & S_u) > 0) {
                if (s.o & S_c) c->bad = 1, ash_i_out(c, "", 0), ash_i_err(c, "%s:%l: disorder: %s", c->argc ? c->argv[0] : "-", (int64_t)i + 1, ash_i_xdup(c, v[i]->s, v[i]->n));
                return 1;
            }
        return 0;
    }
    if (ash_i_sort((void **)v, n, line_cmp, &s)) ash_i_xoom(c);
    if (c->oa[2] && !(c->to = ash_i_xopen(c, c->oa[2], HOW_WRITE | HOW_CREATE | HOW_TRUNC))) return 2;
    for (i = 0; i < n; i++) {
        if (s.o & S_u && i && !line_cmp(v[i - 1], v[i], &s)) continue;
        ash_i_out(c, v[i]->s, v[i]->n);
        ash_i_outc(c, z);
    }
    return c->st;
}

/* ------------------------------------------------------------------ uniq */

FN(uniq) {
    enum { C = 1, D = 2, I = 4, U = 8, Z = 16 };
    const unsigned o = ash_i_opts(c, "cdiuz", "count=c,repeated=d,ignore-case=i,unique=u,zero-terminated=z");
    ash_buf *const old = ash_i_xbuf(c);
    int64_t count = 0;
    int more;
    if (c->argc > 1 && !(c->argc = 1, c->to = ash_i_xopen(c, c->argv[1], HOW_WRITE | HOW_CREATE | HOW_TRUNC))) return 1;
    if (!ash_i_next(c)) return c->st;
    c->in.delim = o & Z ? 0 : '\n';
    do {
        char *s;
        line x, y;
        more = ash_i_line(&c->in, &s, &x.n);
        x.s = s, y.s = old->p, y.n = old->n;
        if (more && count && !text_cmp(x, y, o & I)) {
            count++;
            continue;
        }
        if (count && (!(o & (D | U)) || (o & D && count > 1) || (o & U && count == 1))) {
            if (o & C) ash_i_outf(c, "%7l ", count);
            ash_i_out(c, old->p, old->n);
            ash_i_outc(c, c->in.delim);
        }
        old->n = 0, count = 1;
        if (more) ash_i_put(old, s, x.n);
        if (old->err) ash_i_xoom(c);
    } while (more);
    ash_i_next(c);
    return c->st;
}

/* ------------------------------------------------------------------ cut */

/* is number k in the list ("2", "2-4", "-3", "5-", with commas between)? 1, 0; -1: it is no list */
static int in_list(const char *p, uint64_t k) {
    int r = 0;
    do {
        uint64_t v[2] = {1, UINT64_MAX};
        int i, seen = 0;
        for (i = 0; i < 2; i++) {
            if (IS_DIGIT(*p))
                for (seen++, v[i] = 0; IS_DIGIT(*p); p++) v[i] = v[i] * 10 + (unsigned)(*p - '0');
            if (i || *p != '-') break;
            p++;
        }
        if (!i) v[1] = v[0];
        if (!seen || !v[0] || v[1] < v[0] || (*p && *p != ',' && *p != ' ')) return -1;
        r |= k >= v[0] && k <= v[1];
    } while (*p++);
    return r;
}
FN(cut) {
    enum { B = 1, C = 2, F = 4, S = 8, Z = 16, NOT = 32 };
    const unsigned o = ash_i_opts(c, "(b:c:f:)sz\1d:\2:", "bytes=b,characters=c,fields=f,delimiter=d,only-delimited=s,zero-terminated=z,output-delimiter=\2,complement=\1");
    const char *const list = c->oa[o & B ? 0 : o & C ? 1 : 2], *const d = c->oa[3] ? c->oa[3] : "\t", *const od = c->oa[4] ? c->oa[4] : d;
    const int z = o & Z ? 0 : '\n';
    char *s;
    size_t n;
    if (!list) ash_i_misuse(c, "you must specify a list of bytes, characters, or fields");
    if (*d && d[1]) ash_i_misuse(c, "the delimiter must be a single character");
    if (in_list(list, 0) < 0) ash_i_misuse(c, "invalid %s '%s'", o & F ? "field value" : "byte or character range", list);
    while (ash_i_next(c)) {
        c->in.delim = z;
        while (ash_i_line(&c->in, &s, &n)) {
            size_t i = 0, e;
            uint64_t k = 0;
            int any = 0;
            if (o & F && !memchr(s, *d, n)) { /* a line without a delimiter */
                if (o & S) continue;
                ash_i_out(c, s, n);
                i = n + 1;
            }
            for (; o & F ? i <= n : i < n; i = e) {
                const char *q = s + i;
                if (o & F) {
                    q = (const char *)memchr(s + i, *d, n - i);
                    e = q ? (size_t)(q - s) : n;
                } else {
                    if (o & C) ash_i_char(&q, s + n), e = (size_t)(q - s);
                    else e = i + 1;
                }
                if (in_list(list, ++k) == !(o & NOT)) {
                    if (o & F && any++) ash_i_outs(c, od);
                    ash_i_out(c, s + i, e - i);
                }
                e += !!(o & F);
            }
            ash_i_outc(c, z);
        }
    }
    return c->st;
}

/* ------------------------------------------------------------------ tr */

static int tr_byte(const char **p) {
    ASH_TABLE(char) FROM[] = "abfnrtv", TO[] = "\a\b\f\n\r\t\v";
    const char *q;
    int ch = (uint8_t)*(*p)++, i;
    if (ch != '\\' || !**p) return ch;
    ch = (uint8_t)*(*p)++;
    if ((q = strchr(FROM, ch)) != NULL) return (uint8_t)TO[q - FROM];
    if ((unsigned)ch - '0' < 8)
        for (ch -= '0', i = 0; i < 2 && (unsigned)**p - '0' < 8 && ch < 32; i++) ch = ch * 8 + *(*p)++ - '0';
    return ch;
}
/* the bytes of a set in their order; [x*]: as many as it takes to have want of them */
static ash_buf *tr_set(ash_call *c, const char *p, size_t want) {
    ash_buf *const b = ash_i_xbuf(c);
    size_t star = 0;
    int fill = -1, i;
    while (*p) {
        const char *e;
        int a;
        if (*p == '[' && p[1] == ':' && (e = strstr(p + 2, ":]")) != NULL) {
            if (ash_i_class(p + 2, (size_t)(e - p) - 2, 0) < 0) ash_i_die(c, "invalid character class '%s'", ash_i_xdup(c, p + 2, (size_t)(e - p) - 2));
            for (i = 0; i < 128; i++)
                if (ash_i_class(p + 2, (size_t)(e - p) - 2, (uint32_t)i) > 0) ash_i_putc(b, i);
            p = e + 2;
            continue;
        }
        if (*p == '[' && p[1] && p[2]) {
            e = p + 1;
            a = tr_byte(&e);
            if (*e == '*') {
                size_t n = 0;
                const unsigned base = *++e == '0' ? 8 : 10;
                for (; IS_DIGIT(*e); e++) n = n * base + (unsigned)(*e - '0');
                if (*e == ']') {
                    if (!n) fill = a, star = b->n;
                    if (n > 65536) n = 65536;
                    while (n--) ash_i_putc(b, a);
                    p = e + 1;
                    continue;
                }
            }
        }
        a = tr_byte(&p);
        if (*p == '-' && p[1]) {
            p++;
            i = tr_byte(&p);
            if (i < a) ash_i_die(c, "range-endpoints of '%c-%c' are in reverse collating sequence order", a, i);
            while (a < i) ash_i_putc(b, a++);
        }
        ash_i_putc(b, a);
    }
    if (fill >= 0) {
        const size_t n = b->n < want ? want - b->n : 0;
        if (ash_i_room(b, n)) ash_i_xoom(c);
        memmove(b->p + star + n, b->p + star, b->n - star);
        memset(b->p + star, fill, n);
        b->n += n;
    }
    ash_i_xstr(c, b);
    return b;
}
FN(tr) {
    enum { C = 1, C2 = 2, D = 4, S = 8, T = 16 };
    const unsigned o = ash_i_opts(c, "^cCdst", "complement=c,delete=d,squeeze-repeats=s,truncate-set1=t");
    const int two = !(o & D) == !(o & S) || (!(o & D) && c->argc > 1);
    uint8_t to[256], in1[256] = {0}, squeeze[256] = {0};
    ash_buf *a, *b = NULL;
    size_t i;
    int prev = -1;
    if (!c->argc) ash_i_misuse(c, "missing operand");
    if (c->argc < 1 + two) ash_i_misuse(c, "missing operand after '%s'", c->argv[0]);
    if (c->argc > 1 + two) ash_i_misuse(c, "extra operand '%s'", c->argv[1 + two]);
    a = tr_set(c, c->argv[0], 0);
    for (i = 0; i < 256; i++) to[i] = (uint8_t)i;
    for (i = 0; i < a->n; i++) in1[(uint8_t)a->p[i]] = 1;
    if (o & (C | C2))
        for (i = a->n = 0; i < 256; i++)
            if ((in1[i] ^= 1) != 0) ash_i_putc(a, (int)i);
    if (two) {
        b = tr_set(c, c->argv[1], a->n);
        if (!(o & D)) {
            if (!b->n && !(o & T) && a->n) ash_i_die(c, "when not truncating set1, string2 must be non-empty");
            for (i = 0; i < a->n && (i < b->n || !(o & T)); i++) to[(uint8_t)a->p[i]] = (uint8_t)b->p[MIN(i, b->n - 1)];
        }
    }
    if (o & S)
        for (i = 0; i < (b ? b->n : a->n); i++) squeeze[(uint8_t)(b ? b : a)->p[i]] = 1;
    c->argc = 0;
    ash_i_next(c), c->file = "read error";
    while (ash_i_fill(&c->in)) {
        for (; c->in.at < c->in.n; c->in.at++) {
            int ch = (uint8_t)c->in.buf[c->in.at];
            if (o & D && in1[ch]) continue;
            ch = to[ch];
            if (ch == prev && squeeze[ch]) continue;
            ash_i_outc(c, prev = ch);
        }
    }
    return c->st;
}

/* ------------------------------------------------------------------ cmp */

FN(cmp) {
    ash_in *b;
    int64_t at = 0, line = 1;
    unsigned o;
    const char *name[2];
    char ch = 0;
    c->bad = 2;
    o = ash_i_opts(c, "s", "quiet=s,silent=s");
    if (!c->argc) ash_i_misuse(c, "missing operand after 'cmp'");
    name[0] = c->argv[0], name[1] = c->argc > 1 ? c->argv[1] : "-";
    b = ash_i_xin(c, name[1]);
    c->argc = 1;
    if (!ash_i_next(c)) return 2;
    for (;;) {
        ash_in *const a = &c->in;
        const int ma = a->at < a->n || ash_i_fill(a), mb = b->at < b->n || ash_i_fill(b);
        size_t n = MIN(a->n - a->at, b->n - b->at);
        if (a->err) return 2;
        if (b->err) ash_i_die(c, c->cannot, name[1], b->err);
        if (!ma || !mb) {
            if (ma == mb) return 0;
            if (!(o & 1)) c->bad = 1, ash_i_err(c, !at ? "EOF on %s which is empty" : ch == '\n' ? "EOF on %s after byte %l, line %l" : "EOF on %s after byte %l, in line %l", name[ma], at, line - (ch == '\n'));
            return 1;
        }
        do { /* n is at least 1: both have something */
            ch = a->buf[a->at++];
            at++;
            if (ch != b->buf[b->at++]) {
                if (!(o & 1)) ash_i_outf(c, "%s %s differ: byte %l, line %l\n", name[0], name[1], at, line);
                return 1;
            }
            line += ch == '\n';
        } while (--n);
    }
}
