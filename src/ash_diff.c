/* ash_diff.c - diff: normal and unified output, whole directories too.
 * Myers, "An O(ND) Difference Algorithm and Its Variations", in linear space. */
#include "ash_internal.h"

enum { D_u = 1, D_U = 2, D_UNIFIED = 4, D_q = 8, D_s = 16, D_r = 32, D_N = 64, D_a = 128 };
typedef struct side { /* one of the two files */
    const char *name, *label;
    int gone, no_nl; /* no_nl: the last line has no newline */
    ash_buf *text;
    ash_stat st;
    size_t n;         /* lines */
    size_t *at;       /* n + 1: where they start */
    uint32_t *id;     /* the same for lines that count as equal */
    uint8_t *changed; /* n + 1 */
} side;
typedef struct hunk { /* n[0] lines at a[0] of the first became n[1] lines at a[1] */
    size_t a[2], n[2];
} hunk;
typedef struct dif {
    ash_call *c;
    size_t context;
    const char *args; /* the options, for the lines between files */
    side f[2];
    const ash_above *above[2];
    int color;
} dif;

/* ------------------------------------------------------------------ lines */

static size_t line_len(const side *s, size_t i) { return s->at[i + 1] - s->at[i] - !(s->no_nl && i + 1 == s->n); }
static uint32_t number(dif *d) { /* splits both into lines; equal ones get the same id. The highest id */
    typedef struct slot {
        uint64_t hash;
        const char *p;
        size_t n;
        uint32_t id;
    } slot;
    ash_call *const c = d->c;
    size_t cap = 64, i, n;
    slot *v;
    uint32_t next = 1;
    side *s;
    for (s = d->f; s < d->f + 2; s++) {
        const char *const p = ash_i_str(s->text), *const e = p + s->text->n, *q;
        s->no_nl = p < e && e[-1] != '\n';
        for (n = 0, q = p; q < e && (q = (const char *)memchr(q, '\n', (size_t)(e - q))) != NULL; q++) n++;
        s->n = n += (size_t)s->no_nl;
        if (n > UINT32_MAX / 4) ash_i_xoom(c);
        s->at = (size_t *)ash_i_xnew(c, (n + 1) * sizeof *s->at);
        s->id = (uint32_t *)ash_i_xnew(c, (n + 1) * sizeof *s->id);
        s->changed = (uint8_t *)ash_i_xnew(c, n + 1);
        for (i = 0, q = p; i < n; i++) {
            s->at[i] = (size_t)(q - p);
            q = (const char *)memchr(q, '\n', (size_t)(e - q));
            q = q ? q + 1 : e;
        }
        s->at[n] = s->text->n;
    }
    while (cap < (d->f[0].n + d->f[1].n) * 2) cap *= 2;
    v = (slot *)ash_i_xnew(c, cap * sizeof *v);
    for (s = d->f; s < d->f + 2; s++)
        for (i = 0; i < s->n; i++) {
            const char *const p = s->text->p + s->at[i];
            size_t h;
            uint64_t x;
            n = line_len(s, i);
            x = ash_i_hash(p, n);
            if (s->no_nl && i + 1 == s->n) x ^= UINT64_C(0x9e3779b97f4a7c15); /* is like no line that has one */
            if (!x) x = 1;
            for (h = (size_t)(x ^ x >> 32) & (cap - 1); v[h].hash && !(v[h].hash == x && v[h].n == n && !memcmp(v[h].p, p, n)); h = (h + 1) & (cap - 1)) {
            }
            if (!v[h].hash) v[h].hash = x, v[h].p = p, v[h].n = n, v[h].id = next++;
            s->id[i] = v[h].id;
        }
    return next;
}

/* ------------------------------------------------------------------ the shortest way from one to the other */

typedef struct path {
    ash_call *c;
    const uint32_t *a, *b;
    uint8_t *da, *db;       /* what is marked */
    const size_t *ia, *ib;  /* index of a line in the whole file */
    ptrdiff_t *fw, *bw;     /* furthest x on each diagonal x - y, forward and backward */
    ptrdiff_t limit;
} path;

static void middle(path *p, ptrdiff_t x0, ptrdiff_t x1, ptrdiff_t y0, ptrdiff_t y1, ptrdiff_t *mx, ptrdiff_t *my) {
    const ptrdiff_t lo = x0 - y1, hi = x1 - y0, fmid = x0 - y0, bmid = x1 - y1;
    const int odd = (fmid - bmid) & 1;
    ptrdiff_t fmin = fmid, fmax = fmid, bmin = bmid, bmax = bmid, k, n;
    ptrdiff_t *fw = p->fw, *bw = p->bw;
    fw[fmid] = x0, bw[bmid] = x1;
    for (n = 1;; n++) {
        if (fmin > lo) fw[--fmin - 1] = -1;
        else ++fmin;
        if (fmax < hi) fw[++fmax + 1] = -1;
        else --fmax;
        for (k = fmax; k >= fmin; k -= 2) {
            ptrdiff_t x = fw[k - 1] < fw[k + 1] ? fw[k + 1] : fw[k - 1] + 1, y = x - k;
            while (x < x1 && y < y1 && p->a[x] == p->b[y]) x++, y++;
            fw[k] = x;
            if (odd && bmin <= k && k <= bmax && bw[k] <= x) {
                *mx = x, *my = y;
                return;
            }
        }
        if (bmin > lo) bw[--bmin - 1] = PTRDIFF_MAX;
        else ++bmin;
        if (bmax < hi) bw[++bmax + 1] = PTRDIFF_MAX;
        else --bmax;
        for (k = bmax; k >= bmin; k -= 2) {
            ptrdiff_t x = bw[k - 1] < bw[k + 1] ? bw[k - 1] : bw[k + 1] - 1, y = x - k;
            while (x > x0 && y > y0 && p->a[x - 1] == p->b[y - 1]) x--, y--;
            bw[k] = x;
            if (!odd && fmin <= k && k <= fmax && x <= fw[k]) {
                *mx = x, *my = y;
                return;
            }
        }
        if (ash_i_tick(p->c->sh, 1 + (unsigned)((fmax - fmin) >> 8))) ash_i_quit(p->c, 2);
        if (n >= p->limit) { /* good enough: where most is behind us */
            ptrdiff_t best = -1;
            for (k = fmax; k >= fmin; k -= 2) {
                const ptrdiff_t x = MIN(fw[k], x1), y = x - k;
                if (y <= y1 && y >= y0 && x + y > best) best = x + y, *mx = x, *my = y;
            }
            if (best < 0 || (*mx == x0 && *my == y0)) *mx = x1, *my = y0;
            return;
        }
    }
}
static void compare(path *p, ptrdiff_t x0, ptrdiff_t x1, ptrdiff_t y0, ptrdiff_t y1) {
    for (;;) {
        ptrdiff_t x, y;
        while (x0 < x1 && y0 < y1 && p->a[x0] == p->b[y0]) x0++, y0++;
        while (x0 < x1 && y0 < y1 && p->a[x1 - 1] == p->b[y1 - 1]) x1--, y1--;
        if (x0 == x1) {
            for (; y0 < y1; y0++) p->db[p->ib[y0]] = 1;
            return;
        }
        if (y0 == y1) {
            for (; x0 < x1; x0++) p->da[p->ia[x0]] = 1;
            return;
        }
        middle(p, x0, x1, y0, y1, &x, &y);
        if ((x == x0 && y == y0) || (x == x1 && y == y1)) { /* no way to split it: all of it changed */
            for (; y0 < y1; y0++) p->db[p->ib[y0]] = 1;
            for (; x0 < x1; x0++) p->da[p->ia[x0]] = 1;
            return;
        }
        if (x - x0 + y - y0 < x1 - x + y1 - y) { /* the smaller half by recursion: the depth stays small */
            compare(p, x0, x, y0, y);
            x0 = x, y0 = y;
        } else {
            compare(p, x, x1, y, y1);
            x1 = x, y1 = y;
        }
    }
}

/* Lines the other file has not at all are changed, whatever comes. A frequent line (a brace, an empty
 * one) deep inside a stretch of those only seems to match, and would tear the stretch apart. */
static void put_aside(side *s, size_t from, size_t to, const uint32_t *there, size_t other) {
    enum { EDGE = 3 };
    size_t i, limit = 5, n;
    for (n = other / 256; n; n /= 4) limit *= 2;
    for (i = from; i < to;) {
        size_t j, first, last, often = 0, lone = 0;
        if (there[s->id[i]]) {
            i++;
            continue;
        }
        for (first = last = j = i; j < to && (!there[s->id[j]] || there[s->id[j]] > limit); j++) {
            if (!there[s->id[j]]) s->changed[j] = 1, last = j, lone++;
        }
        for (i = first; i <= last; i++) often += !s->changed[i];
        if (often && often * 4 <= last - first + 1)
            for (i = first + EDGE; i + EDGE <= last; i++) s->changed[i] = 1;
        i = j;
    }
}

/* A run of changed lines may often be moved without a loss: down as far as it goes, joined to what it
 * meets, but beside a change of the other file if it comes past one. */
static void slide(side *s, const side *o, size_t from, size_t to, size_t ofrom, size_t oto, uint8_t *beside) {
    const uint32_t *id = s->id;
    uint8_t *ch = s->changed;
    size_t i, g = 0;
    memset(beside, 0, to - from + 2);
    for (i = ofrom; i < oto; i++) { /* beside[g]: the other one has changes behind its g-th unchanged line */
        if (o->changed[i]) beside[g] = 1;
        else g++;
    }
    for (i = from, g = 0; i < to;) {
        size_t a = i, e, len, mark;
        if (!ch[i]) {
            i++, g++;
            continue;
        }
        for (e = a; e < to && ch[e]; e++) {
        }
        do {
            len = e - a;
            while (a > from && id[a - 1] == id[e - 1]) {
                ch[--a] = 1, ch[--e] = 0, g--;
                while (a > from && ch[a - 1]) a--;
            }
            mark = beside[g] ? e : 0;
            while (e < to && id[a] == id[e]) {
                ch[a++] = 0, ch[e++] = 1, g++;
                while (e < to && ch[e]) e++;
                if (beside[g]) mark = e;
            }
        } while (len != e - a);
        while (mark && mark < e) ch[--a] = 1, ch[--e] = 0, g--;
        i = e;
    }
}

static hunk *solve(dif *d, size_t *count) {
    ash_call *const c = d->c;
    side *const f = d->f;
    const uint32_t ids = number(d);
    const size_t least = MIN(f[0].n, f[1].n), around = c->o & D_UNIFIED ? d->context : 0;
    size_t pre = 0, suf = 0, i, j, n = 0, most, to[2], m[2] = {0, 0};
    uint32_t *seen[2], *lines;
    size_t *idx;
    ptrdiff_t *diag;
    uint8_t *room;
    hunk *h;
    int w;
    path p;
    while (pre < least && f[0].id[pre] == f[1].id[pre]) pre++;
    while (suf < least - pre && f[0].id[f[0].n - 1 - suf] == f[1].id[f[1].n - 1 - suf]) suf++;
    pre -= MIN(pre, around), suf -= MIN(suf, around); /* what is shown around counts when runs are moved */
    for (w = 0; w < 2; w++) {
        to[w] = f[w].n - suf;
        seen[w] = (uint32_t *)ash_i_xnew(c, ids * sizeof **seen);
        for (i = pre; i < to[w]; i++) seen[w][f[w].id[i]]++;
    }
    most = to[0] + to[1] - 2 * pre;
    idx = (size_t *)ash_i_xnew(c, (most + 1) * sizeof *idx);
    lines = (uint32_t *)ash_i_xnew(c, (most + 1) * sizeof *lines);
    diag = (ptrdiff_t *)ash_i_xnew(c, (most + 6) * 2 * sizeof *diag);
    room = (uint8_t *)ash_i_xnew(c, most + 2);
    for (w = 0; w < 2; w++) {
        put_aside(&f[w], pre, to[w], seen[!w], to[!w] - pre);
        for (i = pre; i < to[w]; i++)
            if (!f[w].changed[i]) idx[n] = i, lines[n++] = f[w].id[i], m[w]++;
    }
    p.c = c;
    p.a = lines, p.b = lines + m[0];
    p.ia = idx, p.ib = idx + m[0];
    p.da = f[0].changed, p.db = f[1].changed;
    p.fw = diag + m[1] + 2, p.bw = diag + most + 6 + m[1] + 2;
    for (p.limit = 256; p.limit * p.limit < (ptrdiff_t)n; p.limit *= 2) {
    }
    compare(&p, 0, (ptrdiff_t)m[0], 0, (ptrdiff_t)m[1]);
    slide(&f[0], &f[1], pre, to[0], pre, to[1], room);
    slide(&f[1], &f[0], pre, to[1], pre, to[0], room);
    h = (hunk *)ash_i_xnew(c, (most / 2 + 2) * sizeof *h);
    for (i = j = pre, n = 0; i < to[0] || j < to[1];) {
        const size_t a = i, b = j;
        while (i < to[0] && f[0].changed[i]) i++;
        while (j < to[1] && f[1].changed[j]) j++;
        if (i > a || j > b) h[n].a[0] = a, h[n].a[1] = b, h[n].n[0] = i - a, h[n++].n[1] = j - b;
        else i++, j++;
    }
    *count = n;
    return h;
}

/* ------------------------------------------------------------------ output */

static void hue(dif *d, const char *how) {
    if (d->color) ash_i_outf(d->c, "\033[%sm", how);
}
static void show(dif *d, int w, size_t i, const char *mark) {
    const side *const s = &d->f[w];
    if (*mark != ' ') hue(d, w ? "32" : "31");
    ash_i_outs(d->c, mark);
    ash_i_out(d->c, s->text->p + s->at[i], line_len(s, i));
    if (*mark != ' ') hue(d, "0");
    ash_i_outs(d->c, s->no_nl && i + 1 == s->n ? "\n\\ No newline at end of file\n" : "\n");
}
static void normal(dif *d, const hunk *h) {
    size_t k;
    int w;
    hue(d, "36");
    for (w = 0; w < 2; w++) { /* 3,5 or 3; in front of nothing: the line before */
        if (w) ash_i_outc(d->c, !h->n[0] ? 'a' : !h->n[1] ? 'd' : 'c');
        ash_i_outf(d->c, h->n[w] > 1 ? "%l,%l" : "%l", (int64_t)(h->a[w] + (h->n[w] > 0)), (int64_t)(h->a[w] + h->n[w]));
    }
    hue(d, "0");
    ash_i_outc(d->c, '\n');
    for (k = 0; k < h->n[0]; k++) show(d, 0, h->a[0] + k, "< ");
    if (h->n[0] && h->n[1]) ash_i_outs(d->c, "---\n");
    for (k = 0; k < h->n[1]; k++) show(d, 1, h->a[1] + k, "> ");
}
static void unified(dif *d, const hunk *h, size_t n) {
    ash_call *const c = d->c;
    const size_t ctx = d->context;
    size_t i, j, k, x;
    int w;
    for (i = 0; i < n; i = j) {
        size_t from[2], to[2];
        for (j = i + 1; j < n && h[j].a[0] - h[j - 1].a[0] - h[j - 1].n[0] <= 2 * ctx; j++) { /* those near each other go together */
        }
        for (w = 0; !i && w < 2; w++) {
            const side *const s = &d->f[w];
            hue(d, "1");
            ash_i_outf(c, "%s %s", w ? "+++" : "---", s->label ? s->label : s->name);
            if (!s->label) ash_i_date_ns(c, &c->out, "\t%Y-%m-%d %H:%M:%S.%N %z", s->gone ? 0 : s->st.mtime);
            hue(d, "0");
            ash_i_outc(c, '\n');
        }
        hue(d, "36");
        ash_i_outs(c, "@@");
        for (w = 0; w < 2; w++) {
            from[w] = h[i].a[w] - MIN(h[i].a[w], ctx);
            to[w] = MIN(h[j - 1].a[w] + h[j - 1].n[w] + ctx, d->f[w].n);
            ash_i_outf(c, to[w] - from[w] == 1 ? " %c%l" : " %c%l,%l", w ? '+' : '-', (int64_t)(from[w] + (to[w] > from[w])), (int64_t)(to[w] - from[w]));
        }
        ash_i_outs(c, " @@");
        hue(d, "0");
        ash_i_outc(c, '\n');
        for (k = i, x = from[0]; k < j; k++) {
            for (; x < h[k].a[0]; x++) show(d, 0, x, " ");
            for (; x < h[k].a[0] + h[k].n[0]; x++) show(d, 0, x, "-");
            for (x = 0; x < h[k].n[1]; x++) show(d, 1, h[k].a[1] + x, "+");
            x = h[k].a[0] + h[k].n[0];
        }
        for (; x < to[0]; x++) show(d, 0, x, " ");
    }
}

/* ------------------------------------------------------------------ files and directories */

static void differ(ash_call *c) { c->st = MAX(c->st, 1); }
static void files(dif *d, int in_dir) { /* what d->f names */
    ash_call *const c = d->c;
    const unsigned o = c->o;
    side *const f = d->f;
    const char *const a = f[0].name, *const b = f[1].name, *say = "Files %s and %s differ\n";
    int w, e, bad = 0, same = f[0].st.ino && f[0].st.dev == f[1].st.dev && f[0].st.ino == f[1].st.ino && !f[0].gone && !f[1].gone;
    hunk *h;
    size_t n = 0, i;
    for (w = 0; w < 2; w++) {
        ash_i_bfree(f[w].text);
        if (same || f[w].gone || !(e = ash_i_read_all(c, f[w].name, f[w].text))) continue;
        ash_i_err(c, "%s: %e", f[w].name, e);
        bad = 1;
    }
    if (bad) return;
    if (!same) same = f[0].text->n == f[1].text->n && !memcmp(ash_i_str(f[0].text), ash_i_str(f[1].text), f[0].text->n);
    for (w = 0; w < 2 && !(o & (D_a | D_q)); w++)
        if (memchr(ash_i_str(f[w].text), 0, MIN(f[w].text->n, 65536))) say = "Binary files %s and %s differ\n", bad = 1;
    if (same) {
        if (o & D_s) ash_i_outf(c, "Files %s and %s are identical\n", a, b);
        return;
    }
    differ(c);
    if (o & D_q || bad) {
        ash_i_outf(c, say, a, b);
        return;
    }
    h = solve(d, &n);
    if (in_dir) ash_i_outf(c, "diff%s %s %s\n", d->args, f[0].label ? f[0].label : a, f[1].label ? f[1].label : b);
    if (o & D_UNIFIED) unified(d, h, n);
    for (i = 0; !(o & D_UNIFIED) && i < n; i++) normal(d, &h[i]);
}
static const char *kind(const ash_stat *s) { return s->type == 'd' ? "directory" : s->type != 'f' ? "special file" : s->size ? "regular file" : "regular empty file"; }
static void pair(dif *d, const char *a, const char *b, int gone, int depth) { /* gone: 1 a is not there, 2 b */
    ash_call *const c = d->c;
    ash_shell *const sh = c->sh;
    const ash_mark m = ash_i_mark(&sh->mem);
    const char *const name[2] = {a, b};
    side *const f = d->f;
    ash_ent **v[2] = {NULL, NULL};
    size_t n[2] = {0, 0}, i[2] = {0, 0};
    ash_above up[2];
    int w, e, bad = 0;
    for (w = 0; w < 2; w++) {
        f[w].name = name[w], f[w].gone = gone >> w & 1;
        memset(&f[w].st, 0, sizeof f[w].st);
        if (f[w].gone) continue;
        if (!strcmp(name[w], "-") && !depth) {
            if (sh->fd[0] && sh->fd[0]->seek) ash_i_os_fstat(sh->fd[0], &f[w].st);
            else f[w].st.mtime = ash_i_now();
            f[w].st.type = 'f';
        } else if ((e = ash_i_stat(sh, name[w], 1, &f[w].st)) != 0) {
            ash_i_err(c, "%s: %e", name[w], e);
            bad = 1;
        } else if (!bad && f[w].st.type == 'd' && ash_i_loop(d->above[w], &f[w].st)) { /* one side is enough; GNU goes on until both do */
            ash_i_err(c, "%s: recursive directory loop", name[w]);
            bad = 1;
        }
    }
    if (bad) return;
    if (gone) f[gone - 1].st.type = f[2 - gone].st.type;
    if (f[0].st.type != 'd' && f[1].st.type != 'd') {
        files(d, depth > 0);
    } else if (f[0].st.type != f[1].st.type) {
        ash_i_outf(c, "File %s is a %s while file %s is a %s\n", a, kind(&f[0].st), b, kind(&f[1].st));
        differ(c);
    } else if (depth && !(c->o & D_r)) {
        ash_i_outf(c, "Common subdirectories: %s and %s\n", a, b);
    } else {
        for (w = 0; w < 2; w++) {
            if ((e = ash_i_into(&up[w], &d->above[w], &f[w].st, 0)) == 0 && !(gone >> w & 1)) e = ash_i_dir_list(c, name[w], &v[w], &n[w]);
            if (e) ash_i_err(c, "%s: %e", name[w], e), bad = 1;
        }
        while (!bad && (i[0] < n[0] || i[1] < n[1])) {
            const int o = i[0] == n[0] ? 1 : i[1] == n[1] ? -1 : strcmp(v[0][i[0]]->name, v[1][i[1]]->name);
            const char *const base = o <= 0 ? v[0][i[0]]->name : v[1][i[1]]->name;
            i[0] += o <= 0, i[1] += o >= 0;
            if (ash_i_listed(c, c->oa[2], base, 0)) continue;
            if (o && !(c->o & D_N)) {
                ash_i_outf(c, "Only in %s: %s\n", name[o > 0], base);
                differ(c);
            } else {
                pair(d, ash_i_xfmt(c, *a && a[strlen(a) - 1] == '/' ? "%s%s" : "%s/%s", a, base), ash_i_xfmt(c, *b && b[strlen(b) - 1] == '/' ? "%s%s" : "%s/%s", b, base), o > 0 ? 1 : o < 0 ? 2 : 0, depth + 1);
            }
            ash_i_more(c);
        }
        d->above[0] = up[0].up, d->above[1] = up[1].up;
    }
    ash_i_release(&sh->mem, m);
}
int ash_i_bi_diff_(ash_call *c) {
    dif *const d = (dif *)ash_i_xnew(c, sizeof *d);
    ash_buf *const args = ash_i_xbuf(c);
    char *a, **v;
    int i, gone = 0;
    int64_t n = 3;
    ash_stat st[2];
    for (i = 1; i < c->argc && strcmp(a = c->argv[i], "--"); i++) { /* before they are taken out */
        if (a[0] != '-' || !a[1]) continue;
        ash_i_fmt(args, " %s", a);
        if ((!strcmp(a, "--label") || !strcmp(a, "--exclude") || (a[1] != '-' && strchr("xUL", a[strlen(a) - 1]))) && i + 1 < c->argc) ash_i_fmt(args, " %s", c->argv[++i]);
    }
    c->bad = 2;
    ash_i_opts(c, "uU:\1?qsrNaL+x+d\3?",
               "unified=\1,brief=q,report-identical-files=s,recursive=r,new-file=N,"
               "text=a,label=L,exclude=x,minimal=d,color=\3,normal=d");
    if (c->oa[1] && *c->oa[1]) c->oa[0] = c->oa[1];
    if (c->oa[0] && (!ash_i_int(c->oa[0], &n) || n < 0)) ash_i_misuse(c, "invalid context length '%s'", c->oa[0]);
    if (c->o & (D_u | D_U)) c->o |= D_UNIFIED;
    if (c->argc < 2) ash_i_misuse(c, c->argc ? "missing operand after '%s'" : "missing operand after 'diff'", c->argv[0]);
    if (c->argc > 2) ash_i_misuse(c, "extra operand '%s'", c->argv[2]);
    d->color = ash_i_color(c, c->oa[4] && !*c->oa[4] ? NULL : c->oa[4]);
    d->c = c, d->context = (size_t)MIN(n, INT32_MAX), d->args = ash_i_xstr(c, args);
    d->f[0].text = ash_i_xbuf(c), d->f[1].text = ash_i_xbuf(c);
    if ((a = c->oa[2]) != NULL) {
        d->f[0].label = a;
        if ((a = strchr(a, '\n')) != NULL) *a++ = 0, d->f[1].label = a;
    }
    c->oa[2] = c->oa[3];
    v = c->argv;
    for (i = 0; i < 2; i++)
        if (!strcmp(v[i], "-") || ash_i_stat(c->sh, v[i], 1, &st[i])) st[i].type = 0;
    for (i = 0; i < 2; i++) {
        if (!st[i].type && st[!i].type && *v[i] && strcmp(v[i], "-") && c->o & D_N) gone = 1 + i; /* a name that is empty is a mistake, not a file that is not there */
        if (st[i].type == 'd' && st[!i].type && st[!i].type != 'd') { /* the file of that name in it */
            v[i] = ash_i_xfmt(c, "%s/%s", v[i], ash_i_base(v[!i]));
            break;
        }
    }
    pair(d, v[0], v[1], gone, 0);
    return c->st;
}
