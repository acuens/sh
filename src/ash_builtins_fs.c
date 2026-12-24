/* ash_builtins_fs.c - ls, cp, mv, rm, mkdir, rmdir, touch, ln, chmod, stat, mktemp and names of files. */
#include "ash_internal.h"

#define FN(name) int ash_i_bi_##name##_(ash_call *c)

/* ------------------------------------------------------------------ shared */

const char *ash_i_base(const char *path) { /* behind the last separator that something follows */
    const char *b = path + ash_i_root_len(path), *p;
    for (p = b; *p; p++)
        if ((*p == '/' || (ASH_WIN && *p == '\\')) && p[1] && p[1] != '/') b = p + 1;
    return b;
}
static int by_name(const void *a, const void *b, void *ctx) {
    (void)ctx;
    return strcmp(((const ash_ent *)a)->name, ((const ash_ent *)b)->name);
}
int ash_i_dir_list(ash_call *c, const char *path, ash_ent ***out, size_t *count) {
    ash_dir *d;
    ash_ent **v = NULL, *u;
    ash_ent x;
    size_t n = 0;
    int r, e = ash_i_dir_open(c->sh, path, &d);
    *out = NULL, *count = 0;
    if (e) return e;
    while ((r = ash_i_dir_next(d, &x)) != 0) { /* below 0: no memory for the name */
        u = r < 0 ? NULL : (ash_ent *)ash_i_anew(&c->sh->mem, sizeof *u);
        if (!u || !(u->name = ash_i_adup(&c->sh->mem, x.name, strlen(x.name))) || (!(n & (n - 1)) && !(v = (ash_ent **)ash_i_anew(&c->sh->mem, (n ? 2 * n : 1) * sizeof *v)))) {
            e = E_NOMEM;
            break;
        }
        if (!(n & (n - 1)) && n) memcpy(v, *out, n * sizeof *v);
        x.name = u->name, *u = x;
        (*out = v)[n++] = u;
    }
    ash_i_dir_close(d);
    *count = n;
    if (e || ash_i_sort((void **)v, n, by_name, NULL)) ash_i_xoom(c);
    if (ash_i_tick(c->sh, 1 + (unsigned)(n / 64))) ash_i_quit(c, 1);
    return 0;
}
void ash_i_push_name(ash_buf *b, const char *name) {
    if (b->n && b->p[b->n - 1] != '/') ash_i_putc(b, '/');
    ash_i_puts(b, name);
}
/* not inline: whoever calls it takes a off again, which GCC does not see and warns about (-Wdangling-pointer) */
__attribute__((noinline)) int ash_i_into(ash_above *a, const ash_above **top, const ash_stat *s, size_t len) {
    a->up = *top, a->len = len;
    a->dev = s ? s->dev : 0, a->ino = s ? s->ino : 0;
    a->depth = a->up ? a->up->depth + 1 : 1;
    if (a->depth > ASH_MAX_TREE_DEPTH) return E_NAMETOOLONG;
    *top = a;
    return 0;
}
const ash_above *ash_i_loop(const ash_above *a, const ash_stat *s) {
    while (a && (a->dev != s->dev || a->ino != s->ino || !(a->ino | a->dev))) a = a->up;
    return a;
}
int ash_i_each(ash_call *c, const ash_stat *s, void (*fn)(void *ctx, const ash_ent *e), void *ctx) {
    ash_buf *const b = c->path;
    const ash_mark m = ash_i_mark(&c->sh->mem);
    const struct ash_later *const later = c->later;
    const size_t len = b->n;
    ash_above a;
    ash_ent **v;
    size_t n, i;
    int e = ash_i_into(&a, &c->above, s, len);
    if (e) return e;
    e = ash_i_dir_list(c, len ? b->p : ".", &v, &n);
    for (i = 0; i < n; i++) {
        ash_i_push_name(b, v[i]->name);
        if (b->err) ash_i_xoom(c);
        fn(ctx, v[i]);
        if (b->p) b->p[b->n = len] = 0;
        ash_i_more(c);
    }
    c->above = a.up;
    if (c->later == later) ash_i_release(&c->sh->mem, m);
    return e;
}
void ash_i_set_path(ash_call *c, const char *name) {
    if (!c->path) c->path = ash_i_xbuf(c);
    c->path->n = 0;
    ash_i_puts(c->path, name);
    ash_i_xstr(c, c->path);
}
static const ash_ent NONE = {"", 0, 0, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}}; /* an operand, not an entry: nothing is known about it */
static void walk_all(ash_call *c, void (*fn)(void *, const ash_ent *), void *ctx) { /* fn for every operand */
    int i;
    for (i = 0; i < c->argc; i++) {
        ash_i_set_path(c, c->argv[i]);
        fn(ctx, &NONE);
    }
}

void ash_i_modestr(const ash_stat *st, char s[11]) {
    static const char B[] = "rwxrwxrwx";
    int i;
    s[0] = st->type == 'f' ? '-' : st->type ? st->type : '?';
    for (i = 0; i < 9; i++) s[i + 1] = st->mode >> (8 - i) & 1 ? B[i] : '-';
    if (st->mode & 04000) s[3] = s[3] == 'x' ? 's' : 'S';
    if (st->mode & 02000) s[6] = s[6] == 'x' ? 's' : 'S';
    if (st->mode & 01000) s[9] = s[9] == 'x' ? 't' : 'T';
    s[10] = 0;
}
int ash_i_mode(const char *s, unsigned old, int dir, unsigned mask, unsigned *mode) {
    static const char WHO[] = "ogua", WHAT[] = "xwrXst";
    static const unsigned OF[] = {01007, 02070, 04700, 07777}, BITS[] = {0111, 0222, 0444, 0, 06000, 01000};
    unsigned m = old & 07777;
    const char *q;
    if ((unsigned)*s - '0' < 8) {
        for (m = 0; (unsigned)*s - '0' < 8 && m < 07777; s++) m = m * 8 + (unsigned)(*s - '0');
        *mode = m;
        return *s || m > 07777;
    }
    do {
        unsigned who = 0, any;
        for (; *s && (q = strchr(WHO, *s)) != NULL; s++) who |= OF[q - WHO];
        any = who ? who : ~mask & 07777; /* without a who the umask counts */
        if (!who) who = 07777;
        if (!*s || !strchr("+-=", *s)) return 1;
        while (*s && strchr("+-=", *s)) {
            const char op = *s++;
            unsigned p = 0;
            if (*s && (q = strchr(WHO, *s)) != NULL && *s != 'a') {
                p = (m >> 3 * (q - WHO) & 7) * 0111, s++;
            } else {
                for (; *s && (q = strchr(WHAT, *s)) != NULL; s++) p |= *s == 'X' && (dir || m & 0111) ? 0111 : BITS[q - WHAT];
            }
            p &= any;
            if (op == '=') m &= ~(dir ? who & 0777 : who);
            if (op == '-') m &= ~p;
            else m |= p;
        }
    } while (*s == ',' && *++s);
    *mode = m;
    return *s != 0;
}
void ash_i_human(ash_buf *b, uint64_t v) { /* 999, 1.5K, 20M: rounded up */
    uint64_t unit = 1, tenth;
    int u = 0;
    while (u < 6 && (v + unit - 1) / unit >= 1024) unit <<= 10, u++;
    tenth = v / unit * 10 + (v % unit * 10 + unit - 1) / unit;
    if (!u) ash_i_putu(b, v);
    else if (tenth < 100) ash_i_fmt(b, "%l.%l%c", (int64_t)tenth / 10, (int64_t)tenth % 10, "BKMGTPE"[u]);
    else ash_i_fmt(b, "%l%c", (int64_t)((v + unit - 1) / unit), "BKMGTPE"[u]);
}

/* the order of versions, as ls -v and sort -V have it */
static size_t stem(const char *s, size_t n) {
    size_t i = 0, len = 0;
    while (i < n) {
        i++;
        len = i;
        while (i + 1 < n && s[i] == '.' && (IS_ALPHA(s[i + 1]) || s[i + 1] == '~'))
            for (i += 2; i < n && (IS_ALNUM(s[i]) || s[i] == '~'); i++) {
            }
    }
    return len;
}
static int order(const char *s, size_t i, size_t n) {
    if (i >= n) return -1;
    if (IS_DIGIT(s[i])) return 0;
    return IS_ALPHA(s[i]) ? s[i] : s[i] == '~' ? -2 : (uint8_t)s[i] + 256;
}
static int ver_cmp(const char *a, size_t an, const char *b, size_t bn) {
    size_t i = 0, j = 0;
    while (i < an || j < bn) {
        int diff = 0;
        while ((i < an && !IS_DIGIT(a[i])) || (j < bn && !IS_DIGIT(b[j]))) {
            const int x = order(a, i, an), y = order(b, j, bn);
            if (x != y) return x - y;
            i++, j++;
        }
        while (i < an && a[i] == '0') i++;
        while (j < bn && b[j] == '0') j++;
        for (; i < an && j < bn && IS_DIGIT(a[i]) && IS_DIGIT(b[j]); i++, j++)
            if (!diff) diff = a[i] - b[j];
        if (i < an && IS_DIGIT(a[i])) return 1;
        if (j < bn && IS_DIGIT(b[j])) return -1;
        if (diff) return diff;
    }
    return 0;
}
int ash_i_filevercmp(const char *a, size_t an, const char *b, size_t bn) {
    size_t x, y;
    int r;
    if (!an || !bn) return (an > 0) - (bn > 0);
    if (*a == '.' || *b == '.') {
        int p, q;
        if (*a != *b) return *a == '.' ? -1 : 1;
        p = an == 1 ? 0 : an == 2 && a[1] == '.' ? 1 : 2, q = bn == 1 ? 0 : bn == 2 && b[1] == '.' ? 1 : 2;
        if (p != 2 || q != 2) return p - q;
    }
    x = stem(a, an), y = stem(b, bn);
    r = ver_cmp(a, x, b, y);
    return r || (x == an && y == bn) ? r : ver_cmp(a, an, b, bn);
}

int ash_i_mktemp(ash_shell *sh, const char *tmpl, int dir, int dry, ash_buf *out) {
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    size_t n = strlen(tmpl), at, k = 0;
    int tries, e = E_EXIST;
    while (n && tmpl[n - 1] != 'X' && tmpl[n - 1] != '/' && !(ASH_WIN && tmpl[n - 1] == '\\')) n--; /* a suffix may follow */
    for (at = n; at && tmpl[at - 1] == 'X'; at--) k++;
    if (k < 3) return E_INVAL;
    for (tries = 0; tries < 200 && e == E_EXIST; tries++) {
        uint8_t r[64];
        size_t i;
        ash_file *f;
        ash_stat st;
        if (ash_i_random(r, sizeof r)) return E_IO;
        out->n = 0;
        ash_i_puts(out, tmpl);
        if (out->err) return E_NOMEM;
        for (i = 0; i < k; i++) out->p[at + i] = A[r[i % sizeof r] % 62];
        if (dry) {
            e = ash_i_stat(sh, out->p, 0, &st) ? 0 : E_EXIST;
        } else if (dir) {
            e = ash_i_mkdir(sh, out->p, 0700);
        } else if (!(e = ash_i_open(sh, out->p, HOW_WRITE | HOW_CREATE | HOW_EXCL, 0600, &f))) {
            ash_i_file_unref(f);
        }
    }
    return e;
}


/* ------------------------------------------------------------------ ls */

enum { L_a = 1, L_A = 2, L_l = 4, L_1 = 8, L_R = 16, L_S = 32, L_t = 64, L_r = 128, L_h = 256, L_d = 512, L_F = 1024, L_p = 2048, L_n = 4096 };
typedef struct ls {
    ash_call *c;
    int64_t now;
    int shown, columns, color;
} ls;
typedef struct item {
    const char *name;
    ash_stat st;
    const char *f[4]; /* links, owner, group, size */
} item;
static int item_cmp(const void *pa, const void *pb, void *ctx) {
    const unsigned o = ((const ls *)ctx)->c->o;
    const item *a = (const item *)pa, *b = (const item *)pb;
    int r = 0;
    if (o & L_S) r = (a->st.size < b->st.size) - (a->st.size > b->st.size);
    if (o & L_t) r = (a->st.mtime < b->st.mtime) - (a->st.mtime > b->st.mtime);
    if (!r) r = strcmp(a->name, b->name);
    return o & L_r ? -r : r;
}
static const char *text(ash_call *c, uint64_t v, int what) { /* 0, 1: the name of a user or group; 2: a number */
    ash_buf b = {0};
    const char *s;
    if (what == 2 && c->o & L_h) ash_i_human(&b, v);
    else if (what == 2 || c->o & L_n || ash_i_user((uint32_t)v, what, &b)) b.n = 0, ash_i_putu(&b, v);
    s = b.err ? NULL : ash_i_adup(&c->sh->mem, ash_i_str(&b), b.n);
    ash_i_bfree(&b);
    if (!s) ash_i_xoom(c);
    return s;
}
static size_t name_width(const char *s) { return (size_t)ash_i_widths(s, strlen(s)); }
static void colored(ls *l, const item *x, int in) { /* its name; in: it is in c->path */
    ash_call *const c = l->c;
    ash_buf *const p = c->path;
    const char *const name = x->name, *const dot = strrchr(name, '.'), *how = NULL;
    const size_t len = p->n;
    ash_stat st;
    if (!l->color) {
    } else if (x->st.type == 'd') {
        how = "1;34";
    } else if (x->st.type == 'l') {
        if (in) ash_i_push_name(p, name);
        how = ash_i_stat(c->sh, in ? ash_i_xstr(c, p) : name, 1, &st) ? "1;37;41" : "1;36";
        if (in) p->p[p->n = len] = 0;
    } else if (x->st.type == 'f' && x->st.mode & 0111) {
        how = "1;32";
    } else if (dot && ash_i_index("gz\0zst\0tar\0tgz\0zip\0xz\0bz2\0" "7z\0", dot + 1, strlen(dot + 1)) >= 0) {
        how = "1;31";
    }
    ash_i_paint(c, how, name, strlen(name));
}
static void show_items(ls *l, item **v, size_t n, int total) { /* c->path: the directory, when total */
    ash_call *const c = l->c;
    const unsigned o = c->o;
    size_t i, k, wide = 0;
    int w[4] = {0};
    uint64_t blocks = 0;
    for (i = 0; i < n; i++) {
        item *const x = v[i];
        const ash_stat *const s = &x->st;
        blocks += s->blocks;
        k = name_width(x->name);
        if (k > wide) wide = k;
        if (!(o & (L_l | L_n))) continue;
        x->f[0] = ash_i_xfmt(c, "%l", (int64_t)(s->nlink ? s->nlink : 1));
        x->f[1] = text(c, s->uid, 0);
        x->f[2] = text(c, s->gid, 1);
        x->f[3] = text(c, s->size, 2);
        for (k = 0; k < 4; k++) w[k] = MAX(w[k], (int)strlen(x->f[k]));
    }
    if (total && o & (L_l | L_n)) ash_i_outf(c, "total %s\n", text(c, o & L_h ? blocks * 512 : blocks / 2, 2));
    if (l->columns && n) { /* down, then across */
        const size_t cols = MAX((size_t)l->columns / (wide += 3), 1), rows = (n + cols - 1) / cols;
        for (i = 0; i < rows; i++) {
            for (k = i; k < n; k += rows) {
                const char m = o & (L_F | L_p) && v[k]->st.type == 'd' ? '/' : ' ';
                colored(l, v[k], total);
                ash_i_outc(c, m);
                ash_i_outf(c, "%*s", k + rows < n ? (int)(wide - name_width(v[k]->name)) - 1 : 0, "");
            }
            ash_i_outc(c, '\n');
        }
        return;
    }
    for (i = 0; i < n; i++) {
        const item *const x = v[i];
        const char t = x->st.type;
        if (o & (L_l | L_n)) {
            const int64_t age = l->now - x->st.mtime;
            char m[11];
            ash_i_modestr(&x->st, m);
            ash_i_outs(c, m);
            for (k = 0; k < 4; k++) ash_i_outf(c, k == 1 || k == 2 ? " %-*s" : " %*s", w[k], x->f[k]);
            ash_i_date_ns(c, &c->out, age < 0 || age > 15778476 * NS_IN_S ? " %b %e  %Y " : " %b %e %H:%M ", x->st.mtime);
        }
        colored(l, x, total);
        if (o & (L_l | L_n) && t == 'l') {
            ash_buf *const p = c->path, b = *p;
            const size_t len = b.n;
            ash_buf to = {0};
            if (total) ash_i_push_name(p, x->name);
            if (!ash_i_readlink(c->sh, total ? ash_i_xstr(c, p) : x->name, &to)) ash_i_outf(c, " -> %s", ash_i_str(&to));
            ash_i_bfree(&to);
            if (total) p->p[p->n = len] = 0;
        } else if (o & (L_F | L_p)) {
            const char k2 = t == 'd' ? '/' : o & L_p ? 0 : t == 'l' ? '@' : t == 'p' ? '|' : t == 's' ? '=' : t == 'f' && x->st.mode & 0111 ? '*' : 0;
            if (k2) ash_i_outc(c, k2);
        }
        ash_i_outc(c, '\n');
        ash_i_more(c);
    }
}
static void ls_dir(ls *l, int head) {
    ash_call *const c = l->c;
    ash_buf *const b = c->path;
    const unsigned o = c->o;
    const size_t len = b->n;
    const ash_mark m = ash_i_mark(&c->sh->mem);
    ash_above a;
    ash_ent **v;
    item **p;
    size_t n, i, k = 0;
    int e = ash_i_into(&a, &c->above, NULL, len);
    if (!e && (e = ash_i_dir_list(c, b->p, &v, &n)) != 0) c->above = a.up;
    if (e) {
        ash_i_err(c, "cannot open directory '%s': %e", b->p, e);
        return;
    }
    if (head) ash_i_outf(c, "%s%s:\n", l->shown ? "\n" : "", b->p);
    l->shown = 1;
    p = (item **)ash_i_xnew(c, (n + 2) * sizeof *p);
    for (i = o & L_a ? 0 : 2; i < n + 2; i++) {
        const char *const name = i < 2 ? &".."[1 - i] : v[i - 2]->name;
        item *x;
        if (i >= 2 && *name == '.' && !(o & (L_a | L_A))) continue;
        p[k++] = x = (item *)ash_i_xnew(c, sizeof *x);
        x->name = name;
        if (i >= 2) x->st = v[i - 2]->st, x->st.type = v[i - 2]->type;
        if (i < 2 || !x->st.type || (!v[i - 2]->has_stat && (l->color || o & (L_l | L_n | L_S | L_t | L_F)))) {
            ash_i_push_name(b, name);
            e = ash_i_stat(c->sh, ash_i_xstr(c, b), 0, &x->st);
            if (e) c->bad = 1, ash_i_err(c, "cannot access '%s': %e", b->p, e), c->bad = 2;
            b->p[b->n = len] = 0;
        }
    }
    if (ash_i_sort((void **)p, k, item_cmp, l)) ash_i_xoom(c);
    show_items(l, p, k, 1);
    for (i = 0; o & L_R && i < k; i++) {
        const char *const s = p[i]->name;
        if (p[i]->st.type != 'd' || !strcmp(s, ".") || !strcmp(s, "..")) continue;
        ash_i_push_name(b, s);
        ash_i_xstr(c, b);
        ls_dir(l, 1);
        b->p[b->n = len] = 0;
    }
    c->above = a.up;
    ash_i_release(&c->sh->mem, m);
}
FN(ls) {
    ls l;
    item **p;
    size_t files = 0, dirs = 0, i;
    unsigned o;
    memset(&l, 0, sizeof l);
    c->bad = 2, l.c = c, l.now = ash_i_now();
    o = ash_i_opts(c, "aAl1R(St)rhd(Fp)nG\1?", "all=a,almost-all=A,recursive=R,reverse=r,human-readable=h,directory=d,classify=F,file-type=p,numeric-uid-gid=n,color=\1");
    l.color = ash_i_color(c, c->oa[0] && !*c->oa[0] ? "always" : c->oa[0]);
    if (c->sh->fd[1] && IS_TTY(c->sh->fd[1]) && !(o & (L_l | L_n | L_1))) l.columns = ash_i_columns(c->sh->fd[1]);
    if (!c->argc) c->argv[c->argc++] = ash_i_xdup(c, ".", 1);
    p = (item **)ash_i_xnew(c, (size_t)c->argc * sizeof *p);
    ash_i_set_path(c, "");
    for (i = 0; i < (size_t)c->argc; i++) { /* first files, then directories */
        item *const x = (item *)ash_i_xnew(c, sizeof *x);
        int e = o & (L_l | L_n | L_d | L_F) ? 1 : ash_i_stat(c->sh, c->argv[i], 1, &x->st);
        if (e) e = ash_i_stat(c->sh, c->argv[i], 0, &x->st);
        x->name = c->argv[i];
        if (e) ash_i_err(c, "cannot access '%s': %e", x->name, e);
        else if (x->st.type == 'd' && !(o & L_d)) p[(size_t)c->argc - ++dirs] = x;
        else p[files++] = x;
    }
    if (ash_i_sort((void **)p, files, item_cmp, &l) || ash_i_sort((void **)p + c->argc - dirs, dirs, item_cmp, &l)) ash_i_xoom(c);
    show_items(&l, p, files, 0);
    l.shown = files > 0;
    for (i = (size_t)c->argc - dirs; i < (size_t)c->argc; i++) {
        ash_i_set_path(c, p[i]->name);
        ls_dir(&l, c->argc > 1 || o & L_R);
    }
    return c->st;
}

/* ------------------------------------------------------------------ rm, rmdir, mkdir */

enum { RM_r = 1, RM_R = 2, RM_f = 4, RM_d = 8, RM_v = 16, RM_ROOT = 32 };

static void remove_one(void *ctx, const ash_ent *x) { /* c->path, with all that is in it */
    ash_call *const c = (ash_call *)ctx;
    const char *p = c->path->p;
    const unsigned o = c->name[0] == 'm' ? RM_r | RM_f : c->o; /* mv, to another disk */
    ash_stat s;
    int e = 0;
    s.type = x->type;
    if (!s.type) e = ash_i_stat(c->sh, p, 0, &s); /* never through a link: it is asked what the name itself is */
    if (!e && s.type == 'd') {
        if (!(o & (RM_r | RM_R | RM_d))) {
            e = E_ISDIR;
        } else {
            const int st = c->st;
            c->st = 0;
            if (!(o & RM_d) || o & (RM_r | RM_R)) e = ash_i_each(c, NULL, remove_one, c);
            if (e) c->st = 0;
            p = c->path->p;
            if (!c->st) e = ash_i_rmdir(c->sh, p) ? e ? e : ash_i_rmdir(c->sh, p) : 0;
            if (c->st) return; /* it is not empty, and why has been said */
            c->st = st;
        }
    } else if (!e) {
        e = ash_i_unlink(c->sh, p);
    }
    if (o & RM_f && (e == E_NOENT || e == E_NOTDIR || (ASH_WIN && e == E_INVAL))) return;
    if (e) ash_i_err(c, "cannot remove '%s': %e", p, e);
    else if (o & RM_v) ash_i_outf(c, s.type == 'd' ? "removed directory '%s'\n" : "removed '%s'\n", p);
}
FN(rm) {
    const unsigned o = ash_i_opts(c, "rRfdv\1", "recursive=r,force=f,dir=d,verbose=v,no-preserve-root=\1");
    int i, k = 0;
    if (!c->argc && !(o & RM_f)) ash_i_misuse(c, "missing operand");
    for (i = 0; i < c->argc; i++) {
        const char *const a = c->argv[i], *const b = ash_i_base(a);
        const size_t n = strcspn(b, "/");
        ash_buf *const r = ash_i_xbuf(c);
        if (o & (RM_r | RM_R) && n && n < 3 && !strncmp(b, "..", n)) ash_i_err(c, "refusing to remove '.' or '..' directory: skipping '%s'", a);
        else if (o & (RM_r | RM_R) && !(o & RM_ROOT) && !ash_i_realpath(c->sh, a, 0, r) && r->n <= ash_i_root_len(r->p))
            ash_i_err(c, "it is dangerous to operate recursively on '%s'; use --no-preserve-root to override this failsafe", a);
        else c->argv[k++] = c->argv[i];
    }
    c->argc = k;
    walk_all(c, remove_one, c);
    return c->st;
}
static size_t parent(const char *p) { /* length of the name without its last part; 0: there is none */
    size_t n = strlen(p);
    const size_t root = ash_i_root_len(p);
    int k;
    for (k = 0; k < 3; k++)
        while (n > root && (p[n - 1] == '/' || (ASH_WIN && p[n - 1] == '\\')) == !(k & 1)) n--;
    return n;
}
FN(rmdir) {
    const unsigned o = ash_i_opts(c, "pv\1", "parents=p,verbose=v,ignore-fail-on-non-empty=\1");
    int i, e;
    if (!c->argc) ash_i_misuse(c, "missing operand");
    for (i = 0; i < c->argc; i++) {
        char *const p = c->argv[i];
        size_t n = 1;
        for (; n; p[n] = 0) {
            if (o & 2) ash_i_outf(c, "rmdir: removing directory, '%s'\n", p);
            if ((e = ash_i_rmdir(c->sh, p)) != 0 && !(o & 4 && e == E_NOTEMPTY)) ash_i_err(c, "failed to remove '%s': %e", p, e);
            n = e || !(o & 1) ? 0 : parent(p);
            if (n <= ash_i_root_len(p)) break;
        }
    }
    return c->st;
}
FN(mkdir) {
    const unsigned o = ash_i_opts(c, "pvm:", "parents=p,verbose=v,mode=m");
    unsigned mode = 0777;
    int i, e;
    if (!c->argc) ash_i_misuse(c, "missing operand");
    if (c->oa[0] && ash_i_mode(c->oa[0], 0777, 1, c->sh->mask, &mode)) ash_i_die(c, "invalid mode '%s'", c->oa[0]);
    for (i = 0; i < c->argc; i++) {
        char *const p = c->argv[i], *q = p + (o & 1 ? ash_i_root_len(p) : strlen(p));
        ash_stat st;
        do { /* with -p: every part of the path; what is in between can be written to, whatever -m and the umask say */
            char end;
            unsigned m = mode, set = c->oa[0] != NULL;
            while (*q && *q != '/') q++;
            if (q[strspn(q, "/")]) m = (0777 & ~c->sh->mask) | 0300, set = c->sh->mask & 0300;
            end = *q, *q = 0;
            e = ash_i_mkdir(c->sh, p, m);
            if (!e && set) ash_i_chmod(c->sh, p, m);
            if (!e && o & 2) ash_i_outf(c, "mkdir: created directory '%s'\n", p);
            if (e && o & 1 && !ash_i_stat(c->sh, p, 1, &st)) e = st.type == 'd' ? 0 : end ? E_NOTDIR : E_EXIST;
            if (e) break;
            if (end) *q++ = end;
            while (*q == '/') q++;
        } while (*q);
        if (e) ash_i_err(c, "cannot create directory '%s': %e", p, e);
    }
    return c->st;
}

/* ------------------------------------------------------------------ cp, mv, ln */

enum { C_f = 1, C_n = 2, C_u = 4, C_v = 8, C_T = 16, C_t = 32, C_r = 64, C_R = 128, C_a = 256, C_d = 512, C_P = 1024, C_L = 2048, C_p = 4096, C_s = 64 };
typedef struct copy {
    ash_call *c;
    ash_buf *to; /* from: c->path */
    int rec, keep, links, have_top;
    ash_stat top; /* the directory being written: not to be copied into itself */
    char *from0, *to0;
} copy;

/* Windows: scripts written for MSYS2 say `mv dir/tool bin/tool` of a tool.exe. Only when there is no `tool`. */
static int is_exe(const char *s) {
    const size_t n = strlen(s);
    return n > 4 && s[n - 4] == '.' && (s[n - 3] | 32) == 'e' && (s[n - 2] | 32) == 'x' && (s[n - 1] | 32) == 'e';
}
static char *as_exe(ash_call *c, char *s) { /* its name with .exe, or s itself */
    const size_t n = strlen(s);
    ash_stat st;
    char *t;
    if (!ASH_WIN || !n || strchr("/\\.", s[n - 1]) || is_exe(s) || ash_i_stat(c->sh, s, 0, &st) != E_NOENT) return s;
    t = ash_i_xfmt(c, "%s.exe", s);
    return !ash_i_stat(c->sh, t, 0, &st) && st.type == 'f' ? t : s;
}
static int is_same(const ash_stat *a, const ash_stat *b) { return a->dev == b->dev && a->ino == b->ino && (a->ino || a->dev); }
static void copy_data(copy *k, const char *from, const char *to, const ash_stat *src) {
    ash_call *const c = k->c;
    ash_shell *const sh = c->sh;
    int e;
    if ((e = ash_i_in_open(c, &c->in, from)) != 0) {
        ash_i_err(c, "cannot open '%s' for reading: %e", from, e);
        return;
    }
    e = ash_i_open(sh, to, HOW_WRITE | HOW_CREATE | HOW_TRUNC, src->mode & 0777, &c->copy);
    if (e && c->o & C_f && !ash_i_unlink(sh, to)) e = ash_i_open(sh, to, HOW_WRITE | HOW_CREATE | HOW_EXCL, src->mode & 0777, &c->copy);
    if (e) {
        ash_i_err(c, "cannot create regular file '%s': %e", to, e);
        return;
    }
    while (!e && ash_i_fill(&c->in)) {
        e = ash_i_write(sh, c->copy, c->in.buf + c->in.at, c->in.n - c->in.at);
        c->in.at = c->in.n;
    }
    ash_i_file_unref(c->copy);
    c->copy = NULL;
    if (c->in.err) ash_i_err(c, "error reading '%s': %e", from, c->in.err);
    else if (e) ash_i_err(c, "error writing '%s': %e", to, e);
}
static void copy_one(void *ctx, const ash_ent *x) { /* c->path to k->to, below which x->name is new */
    copy *const k = (copy *)ctx;
    ash_call *const c = k->c;
    ash_shell *const sh = c->sh;
    ash_stat s, d, r;
    const char *const from = c->path->p, *to;
    const size_t len = k->to->n;
    const unsigned o = c->o;
    int e, there, over;
    if (*x->name) ash_i_push_name(k->to, x->name);
    to = ash_i_xstr(c, k->to);
    if ((e = ash_i_stat(sh, from, !k->links, &s)) != 0) {
        ash_i_err(c, "cannot stat '%s': %e", from, e);
        goto out;
    }
    there = !ash_i_stat(sh, to, 0, &d);
    over = there && !ash_i_stat(sh, to, s.type != 'l', &r);
    if (s.type == 'd' && !k->rec) ash_i_err(c, "-r not specified; omitting directory '%s'", from);
    else if (there && (o & C_n || (o & C_u && over && r.type != 'd' && s.type != 'd' && r.mtime >= s.mtime))) goto out;
    else if (over && is_same(&s, &r)) ash_i_err(c, "'%s' and '%s' are the same file", from, to);
    else if (over && r.type == 'd' && s.type != 'd') ash_i_err(c, "cannot overwrite directory '%s' with non-directory", to);
    else if (over && r.type != 'd' && s.type == 'd') ash_i_err(c, "cannot overwrite non-directory '%s' with directory '%s'", to, from);
    else if (s.type == 'd') {
        const int st = c->st;
        if (ash_i_loop(c->above, &s)) {
            ash_i_err(c, "cannot copy cyclic symbolic link '%s'", from);
            goto out;
        }
        if (k->have_top && is_same(&s, &k->top)) {
            ash_i_err(c, "cannot copy a directory, '%s', into itself, '%s'", k->from0, k->to0);
            goto out;
        }
        if (!over && (e = ash_i_mkdir(sh, to, (s.mode & 0777) | 0700)) != 0) {
            ash_i_err(c, "cannot create directory '%s': %e", to, e);
            goto out;
        }
        if (o & C_v) ash_i_outf(c, "'%s' -> '%s'\n", from, to);
        if (!k->have_top) k->have_top = !ash_i_stat(sh, to, 1, &k->top), k->from0 = ash_i_xdup(c, from, strlen(from)), k->to0 = ash_i_xdup(c, to, strlen(to));
        c->st = 0;
        if ((e = ash_i_each(c, &s, copy_one, k)) != 0) ash_i_err(c, "cannot access '%s': %e", c->path->p, e);
        c->st |= st;
        to = k->to->p;
        if (k->keep) ash_i_chmod(sh, to, s.mode), ash_i_utimes(sh, to, s.atime, s.mtime);
        else if (!over && (s.mode & 0700) != 0700) ash_i_chmod(sh, to, s.mode & 0777 & ~sh->mask);
    } else {
        const int st = c->st;
        c->st = 0;
        if (there && (s.type == 'l' || (d.type == 'l' && k->links && k->rec))) ash_i_unlink(sh, to); /* a link is replaced, not what it points to */
        if (s.type == 'l') {
            ash_buf t = {0};
            if (!(e = ash_i_readlink(sh, from, &t))) e = ash_i_symlink(sh, ash_i_str(&t), to);
            ash_i_bfree(&t);
            if (e) ash_i_err(c, "cannot create link '%s' to '%s': %e", to, from, e);
        } else {
            copy_data(k, from, to, &s);
            if (k->keep) ash_i_chmod(sh, to, s.mode), ash_i_utimes(sh, to, s.atime, s.mtime);
        }
        if (o & C_v && !c->st) ash_i_outf(c, "'%s' -> '%s'\n", from, to);
        c->st |= st;
    }
out:
    if (*x->name) k->to->p[k->to->n = len] = 0;
}
static void move_one(void *ctx, const ash_ent *x) {
    copy *const k = (copy *)ctx;
    ash_call *const c = k->c;
    ash_shell *const sh = c->sh;
    const char *const from = c->path->p, *const to = k->to->p;
    const unsigned o = c->o;
    ash_stat s, d;
    int e = ash_i_stat(sh, from, 0, &s);
    if (e) {
        ash_i_err(c, "cannot stat '%s': %e", from, e);
        return;
    }
    if (!ash_i_stat(sh, to, 0, &d)) {
        if (o & C_n || (o & C_u && d.mtime >= s.mtime)) return;
        if (is_same(&s, &d) && !(ASH_WIN && strcmp(ash_i_base(from), ash_i_base(to)))) e = 1; /* Windows: the case of a name may change */
        if (e) ash_i_err(c, "'%s' and '%s' are the same file", from, to);
        else if (d.type == 'd' && s.type != 'd') e = ash_i_err(c, "cannot overwrite directory '%s' with non-directory", to);
        else if (d.type != 'd' && s.type == 'd') e = ash_i_err(c, "cannot overwrite non-directory '%s' with directory '%s'", to, from);
        if (e) return;
    }
    if (s.type == 'd') { /* into itself: no system says that well */
        ash_buf *const a = ash_i_xbuf(c), *const b = ash_i_xbuf(c);
        if (!ash_i_realpath(sh, from, 0, a) && !ash_i_realpath(sh, to, 1, b) && b->n > a->n && !memcmp(a->p, b->p, a->n) && b->p[a->n] == '/') {
            ash_i_err(c, "cannot move '%s' to a subdirectory of itself, '%s'", from, to);
            return;
        }
    }
    e = ash_i_rename(sh, from, to);
    if (e == E_XDEV) { /* another disk: copy, then remove */
        const int st = c->st;
        c->st = 0, k->rec = k->keep = k->links = 1;
        copy_one(k, x);
        if (!c->st) remove_one(c, x);
        c->st |= st;
        return;
    }
    if (e == E_NOTEMPTY || e == E_EXIST) ash_i_err(c, "cannot overwrite '%s': %e", to, E_NOTEMPTY);
    else if (e) ash_i_err(c, "cannot move '%s' to '%s': %e", from, to, e);
    else if (o & C_v) ash_i_outf(c, "renamed '%s' -> '%s'\n", from, to);
}
static void link_one(void *ctx, const ash_ent *x) {
    copy *const k = (copy *)ctx;
    ash_call *const c = k->c;
    const char *const a = c->path->p, *const b = k->to->p;
    const int soft = c->o & C_s ? 1 : 0;
    ash_stat s, d;
    int e = 0;
    const int there = !ash_i_stat(c->sh, b, 0, &d);
    (void)x;
    if (!soft) {
        if ((e = ash_i_stat(c->sh, a, 0, &s)) != 0) ash_i_err(c, "failed to access '%s': %e", a, e);
        else if (s.type == 'd') e = ash_i_err(c, "%s: hard link not allowed for directory", a);
        else if (there && is_same(&s, &d) && c->o & C_f) return;
        if (e) return;
    }
    if (there && c->o & C_f) e = d.type == 'd' ? E_ISDIR : ash_i_unlink(c->sh, b);
    if (!e) e = soft ? ash_i_symlink(c->sh, a, b) : ash_i_link(c->sh, a, b);
    if (e) ash_i_err(c, "failed to create %s link '%s': %e", soft ? "symbolic" : "hard", b, e);
    else if (c->o & C_v) ash_i_outf(c, "'%s' %c> '%s'\n", b, soft ? '-' : '=', a);
}
/* what cp, mv and ln have in common: the last operand, or -t, may be a directory */
static int each(copy *k, void (*one)(void *, const ash_ent *)) {
    ash_call *const c = k->c;
    const char *dir = c->oa[0];
    ash_stat st;
    int i, e, is_dir = 0;
    if (!c->argc) ash_i_misuse(c, "missing file operand");
    if (!dir && c->argc == 1) ash_i_misuse(c, "missing destination file operand after '%s'", c->argv[0]);
    if (!dir) dir = c->argv[--c->argc];
    if (!(c->o & C_T)) {
        e = ash_i_stat(c->sh, dir, 1, &st);
        is_dir = !e && st.type == 'd';
        if (!is_dir && (c->oa[0] || c->argc > 1)) ash_i_die(c, "target '%s': %e", dir, e ? e : E_NOTDIR);
    } else if (c->argc > 1) {
        ash_i_misuse(c, "extra operand '%s'", dir);
    }
    k->to = ash_i_xbuf(c);
    for (i = 0; i < c->argc; i++) {
        char *const a = c->name[0] == 'l' ? c->argv[i] : as_exe(c, c->argv[i]);
        const char *const base = ash_i_base(a);
        size_t n = strlen(a);
        while (c->name[0] == 'm' && n > 1 && n > ash_i_root_len(a) && a[n - 1] == '/') a[--n] = 0;
        ash_i_set_path(c, a);
        k->to->n = 0, k->have_top = 0;
        ash_i_puts(k->to, dir);
        if (is_dir && strncmp(base, "..", 2)) ash_i_push_name(k->to, ash_i_xdup(c, base, strcspn(base, "/")));
        if (a != c->argv[i] && !is_dir && *dir && !is_exe(dir) && dir[strlen(dir) - 1] != '/' && (ash_i_stat(c->sh, dir, 1, &st) || st.type == 'f')) ash_i_puts(k->to, ".exe");
        ash_i_xstr(c, k->to);
        one(k, &NONE);
        ash_i_more(c);
    }
    return c->st;
}
FN(cp) {
    copy k;
    const unsigned o = ash_i_opts(c, "fnuvTt:rRadPLp\1?",
                                  "recursive=r,force=f,archive=a,dereference=L,no-dereference=P,no-target-directory=T,target-directory=t,no-clobber=n,update=u,verbose=v,"
                                  "preserve=\1");
    memset(&k, 0, sizeof k);
    k.c = c, k.rec = o & (C_r | C_R | C_a) ? 1 : 0, k.keep = o & (C_a | C_p | 1 << 13) ? 1 : 0;
    k.links = o & (C_a | C_d | C_P) ? 1 : k.rec && !(o & C_L);
    return each(&k, copy_one);
}
FN(mv) {
    copy k;
    ash_i_opts(c, "fnuvTt:", "force=f,no-clobber=n,update=u,verbose=v,no-target-directory=T,target-directory=t");
    memset(&k, 0, sizeof k);
    k.c = c;
    return each(&k, move_one);
}
FN(ln) {
    copy k;
    ash_stat st;
    unsigned o = ash_i_opts(c, "fn\1vTt:sr", "symbolic=s,force=f,no-dereference=n,no-target-directory=T,verbose=v,target-directory=t");
    if (o & 128) ash_i_die(c, "-r is not supported here");
    memset(&k, 0, sizeof k);
    k.c = c;
    if (c->argc == 1 && !c->oa[0]) c->oa[0] = ash_i_xdup(c, ".", 1);
    if (o & C_n && c->argc == 2 && !ash_i_stat(c->sh, c->argv[1], 0, &st) && st.type == 'l') c->o |= C_T; /* a link to a directory is a name like any other */
    return each(&k, link_one);
}

/* ------------------------------------------------------------------ touch, chmod */

FN(touch) {
    enum { A = 1, M = 2, C = 4 };
    const unsigned o = ash_i_opts(c, "amcfhd:r:t:", "no-create=c,date=d,reference=r,no-dereference=h");
    ash_shell *const sh = c->sh;
    int64_t at = ash_i_now(), mt;
    ash_stat s;
    int i, e;
    if (!c->argc) ash_i_misuse(c, "missing file operand");
    if (c->oa[2]) { /* [[CC]YY]MMDDhhmm[.ss] */
        const char *const t = c->oa[2];
        size_t n = strspn(t, "0123456789");
        int64_t v;
        ash_tm tm;
        ash_i_tm(sh, at / NS_IN_S, 0, &tm);
        if ((n != 8 && n != 10 && n != 12) || (t[n] && (t[n] != '.' || strlen(t + n) != 3)) || !ash_i_int(ash_i_xdup(c, t, n), &v)) ash_i_die(c, "invalid date format '%s'", t);
        tm.sec = t[n] ? (t[n + 1] - '0') * 10 + t[n + 2] - '0' : 0;
        tm.min = (int)(v % 100), tm.hour = (int)(v / 100 % 100), tm.day = (int)(v / 10000 % 100), tm.mon = (int)(v / 1000000 % 100), v /= 100000000;
        if (n == 10) v += v < 69 ? 2000 : 1900;
        if (n > 8) tm.year = v;
        tm.off = 0;
        if (tm.mon < 1 || tm.mon > 12 || !ash_i_untm(sh, &tm, 0, &at)) ash_i_die(c, "invalid date format '%s'", t);
    }
    if (c->oa[0] && !ash_i_when(sh, c->oa[0], 0, &at)) ash_i_die(c, "invalid date format '%s'", c->oa[0]);
    mt = at;
    if (c->oa[1]) {
        if ((e = ash_i_stat(sh, c->oa[1], 1, &s)) != 0) ash_i_die(c, "failed to get attributes of '%s': %e", c->oa[1], e);
        at = s.atime, mt = s.mtime;
    }
    for (i = 0; i < c->argc; i++) {
        const char *const p = c->argv[i];
        if ((e = ash_i_stat(sh, p, 1, &s)) == E_NOENT) {
            ash_file *f;
            if (o & C) continue;
            if (!(e = ash_i_open(sh, p, HOW_WRITE | HOW_CREATE, 0666, &f))) ash_i_file_unref(f);
        }
        if (!e) e = ash_i_utimes(sh, p, (o & (A | M)) == M ? INT64_MIN : at, (o & (A | M)) == A ? INT64_MIN : mt);
        if (e) ash_i_err(c, "cannot touch '%s': %e", p, e);
    }
    return c->st;
}

static void chmod_one(void *ctx, const ash_ent *x) {
    ash_call *const c = (ash_call *)ctx;
    const char *const p = c->path->p;
    ash_stat s;
    unsigned mode = 0;
    int e;
    if ((e = ash_i_stat(c->sh, p, !*x->name, &s)) != 0) {
        ash_i_err(c, "cannot access '%s': %e", p, e);
        return;
    }
    if (s.type == 'l') return; /* x->type may not be known */
    ash_i_mode(c->oa[0], s.mode, s.type == 'd', c->sh->mask, &mode);
    if (mode != s.mode && (e = ash_i_chmod(c->sh, p, mode)) != 0) ash_i_err(c, "changing permissions of '%s': %e", p, e);
    if (c->at && s.type == 'd' && (e = ash_i_each(c, NULL, chmod_one, c)) != 0) ash_i_err(c, "cannot read directory '%s': %e", c->path->p, e);
}
FN(chmod) {
    int i, k = 0, stop = 0;
    unsigned mode;
    for (i = 1; i < c->argc; i++) { /* -x is a mode, too */
        char *const a = c->argv[i];
        if (stop || *a != '-' || (a[1] != 'R' && a[1] != '-')) c->argv[k++] = a;
        else if (!strcmp(a, "-R") || !strcmp(a, "--recursive")) c->at = 1;
        else if (a[2]) ash_i_misuse(c, "unrecognized option '%s'", a);
        else stop = 1;
    }
    c->argc = k;
    if (!k) ash_i_misuse(c, "missing operand");
    if (k < 2) ash_i_misuse(c, "missing operand after '%s'", c->argv[0]);
    if (ash_i_mode(c->oa[0] = c->argv[0], 0, 0, 0, &mode)) ash_i_misuse(c, "invalid mode: '%s'", c->argv[0]);
    c->argv++, c->argc--;
    for (i = 0; i < c->argc; i++) c->argv[i] = as_exe(c, c->argv[i]);
    walk_all(c, chmod_one, c);
    return c->st;
}

/* ------------------------------------------------------------------ stat */

static void octal(ash_buf *b, unsigned v, int shift) { /* digits of 1 << shift */
    if (v >> shift) octal(b, v >> shift, shift);
    ash_i_putc(b, "0123456789abcdef"[v & ((1u << shift) - 1)]);
}
static void stat_fmt(ash_call *c, const char *f, const char *name, const ash_stat *s) {
    static const char TYPES[] = "fdlpsbc", *const NAMES = "regular file\0directory\0symbolic link\0fifo\0socket\0block special file\0character special file\0";
    static const uint16_t RAW[] = {0100000, 040000, 0120000, 010000, 0140000, 060000, 020000};
    const int kind = (int)(strchr(TYPES, s->type) - TYPES);
    ash_buf *const v = ash_i_xbuf(c);
    for (; *f; f++) {
        const char *const from = f;
        char m[11];
        int width = 0, num = 1;
        uint64_t n = 0;
        int64_t t = s->mtime;
        if (*f != '%') {
            ash_i_outc(c, *f);
            continue;
        }
        for (f++; *f == '-' || *f == '0'; f++) {
        }
        while (IS_DIGIT(*f) && width < 1000) width = width * 10 + *f++ - '0';
        if (!*f) return;
        v->n = 0;
        switch (*f) {
            case 's': n = s->size; break;
            case 'b': n = s->blocks; break;
            case 'B': n = 512; break;
            case 'o': n = 4096; break;
            case 'h': n = s->nlink; break;
            case 'i': n = s->ino; break;
            case 'd': n = s->dev; break;
            case 'u': n = s->uid; break;
            case 'g': n = s->gid; break;
            case 'X': case 'Y': case 'Z': case 'W': case 'x': case 'y': case 'z': case 'w':
                if ((*f | 32) == 'x') t = s->atime;
                if ((*f | 32) == 'z') t = s->ctime;
                if ((*f | 32) == 'w') t = s->btime;
                num = 0;
                if (*f == 'w' && !t) ash_i_putc(v, '-');
                else ash_i_date_ns(c, v, *f < 'a' ? "%s" : "%Y-%m-%d %H:%M:%S.%N %z", t);
                break;
            default:
                num = 0;
                if (*f == 'n') ash_i_puts(v, name);
                else if (*f == 'N') {
                    ash_buf *const l = ash_i_xbuf(c);
                    const int e = s->type != 'l' || ash_i_readlink(c->sh, name, l);
                    ash_i_fmt(v, e ? "'%s'" : "'%s' -> '%s'", name, ash_i_str(l));
                } else if (*f == 'F') ash_i_puts(v, !kind && !s->size ? "regular empty file" : ash_i_nth(NAMES, kind));
                else if (*f == 'a') octal(v, s->mode, 3);
                else if (*f == 'f') octal(v, s->mode | RAW[kind], 4);
                else if (*f == 'A') ash_i_modestr(s, m), ash_i_puts(v, m);
                else if (*f == 'U' || *f == 'G') ash_i_user(*f == 'U' ? s->uid : s->gid, *f == 'G', v);
                else ash_i_putc(v, *f == '%' ? '%' : '?');
        }
        if (num) ash_i_putu(v, n);
        if (from[1] == '0')
            for (; (size_t)width > v->n; width--) ash_i_outc(c, '0');
        ash_i_outf(c, from[1] == '-' ? "%-*s" : "%*s", width, ash_i_xstr(c, v));
    }
}
FN(stat) {
    ash_stat s;
    const char *f;
    int i, e;
    ash_i_opts(c, "Lc:\1:", "dereference=L,format=c,printf=\1");
    f = c->oa[0] ? ash_i_xfmt(c, "%s\n", c->oa[0])
        : "  File: %n\n  Size: %-10s\tBlocks: %-10b IO Block: %-6o %F\nDevice: %d\tInode: %-11i Links: %h\nAccess: (%04a/%A)  Uid: (%5u/%8U)   Gid: (%5g/%8G)\nAccess: %x\nModify: %y\nChange: %z\n Birth: %w\n";
    if (c->oa[1]) {
        ash_buf *const b = ash_i_xbuf(c);
        ash_i_ansi(b, c->oa[1], strlen(c->oa[1]), 'p');
        f = ash_i_xstr(c, b);
    }
    if (!c->argc) ash_i_misuse(c, "missing operand");
    for (i = 0; i < c->argc; i++) {
        if ((e = ash_i_stat(c->sh, c->argv[i], c->o & 1, &s)) != 0) ash_i_err(c, "cannot statx '%s': %e", c->argv[i], e);
        else stat_fmt(c, f, c->argv[i], &s);
    }
    return c->st;
}

/* ------------------------------------------------------------------ names */

FN(mktemp) {
    enum { D = 1, Q = 2, U = 4, T = 8, P = 16, L = 32 };
    const unsigned o = ash_i_opts(c, "dqutp:\1?\2:", "directory=d,quiet=q,dry-run=u,tmpdir=\1,suffix=\2");
    ash_buf *const p = ash_i_xbuf(c), *const r = ash_i_xbuf(c);
    const char *const arg = c->argc ? c->argv[0] : "tmp.XXXXXXXXXX", *const x = strrchr(arg, 'X'), *t = arg, *base = c->oa[o & L ? 1 : 0], *end = c->oa[2];
    int e = 0;
    if (c->argc > 1) ash_i_misuse(c, "too many templates");
    if (end && (!x || x[1])) ash_i_die(c, "with --suffix, template '%s' must end in X", arg);
    if (!end) end = x ? x + 1 : "";
    if (strpbrk(end, ASH_WIN ? "/\\" : "/")) ash_i_die(c, "invalid suffix '%s', contains directory separator", end);
    if (!c->argc || o & (T | P | L)) {
        if (ash_i_is_abs(t)) ash_i_die(c, "invalid template, '%s'; with --tmpdir, it may not be absolute", t);
        if (!base || !*base) base = ash_i_get(c->sh, "TMPDIR");
        if (base && *base) ash_i_puts(p, base);
        else e = ash_i_tmpdir(c->sh, p);
        ash_i_push_name(p, "");
    }
    ash_i_fmt(p, "%s%s", t, c->oa[2]);
    t = ash_i_xstr(c, p);
    if (!e) e = ash_i_mktemp(c->sh, t, o & D, o & U, r);
    if (!e) ash_i_outf(c, "%s\n", ash_i_xstr(c, r));
    else if (o & Q) return 1;
    else if (e == E_INVAL) ash_i_err(c, "too few X's in template '%s'", arg);
    else ash_i_err(c, "failed to create %s via template '%s': %e", o & D ? "directory" : "file", t, e);
    return c->st;
}
static int names(ash_call *c, unsigned o, int link) { /* o: e, m, q, z; s: links stay; n */
    ash_buf *const b = ash_i_xbuf(c);
    const int how = o & 1 ? 0 : o & 2 ? 2 : 1;
    int i, e;
    if (!c->argc) ash_i_misuse(c, "missing operand");
    for (i = 0; i < c->argc; i++) {
        const char *const p = c->argv[i];
        b->n = 0;
        e = link ? ash_i_readlink(c->sh, p, b) : o & 16 ? ash_i_absolute(c->sh, p, b) : ash_i_realpath(c->sh, p, how, b);
        if (e) {
            if (!(o & 4)) ash_i_err(c, "%s: %e", p, e);
            c->st = 1;
            continue;
        }
        ash_i_outs(c, ash_i_xstr(c, b));
        if (!(o & 32) || c->argc > 1) ash_i_outc(c, o & 8 ? 0 : '\n');
    }
    return c->st;
}
FN(realpath) { return names(c, ash_i_opts(c, "emqzsLP", "canonicalize-existing=e,canonicalize-missing=m,no-symlinks=s,strip=s,quiet=q,zero=z"), 0); }
FN(readlink) {
    const unsigned o = ash_i_opts(c, "emvz\1nfqs", "canonicalize=f,canonicalize-existing=e,canonicalize-missing=m,no-newline=n,quiet=q,silent=s,verbose=v,zero=z");
    return names(c, o ^ 4, !(o & (1 | 2 | 64)));
}
FN(dirname) {
    const int z = ash_i_opts(c, "^z", "zero=z") ? 0 : '\n';
    int i;
    if (!c->argc) ash_i_misuse(c, "missing operand");
    for (i = 0; i < c->argc; i++) {
        const size_t n = parent(c->argv[i]);
        ash_i_out(c, n ? c->argv[i] : ".", n ? n : 1);
        ash_i_outc(c, z);
    }
    return 0;
}
FN(basename) {
    const unsigned o = ash_i_opts(c, "^as:z", "multiple=a,suffix=s,zero=z");
    const char *suffix = c->oa[0];
    int i;
    if (!c->argc) ash_i_misuse(c, "missing operand");
    if (!(o & 3)) {
        if (c->argc > 2) ash_i_misuse(c, "extra operand '%s'", c->argv[2]);
        if (c->argc > 1) suffix = c->argv[--c->argc];
    }
    for (i = 0; i < c->argc; i++) {
        const char *s = c->argv[i], *b = ash_i_base(s);
        size_t n = strcspn(b, ASH_WIN ? "/\\" : "/"), k;
        if (!n && *s) b = s, n = ash_i_root_len(s) == 1 ? 1 : strlen(s); /* a root is its own name */
        if (suffix && (k = strlen(suffix)) < n && !memcmp(b + n - k, suffix, k)) n -= k;
        ash_i_out(c, b, n);
        ash_i_outc(c, o & 4 ? 0 : '\n');
    }
    return 0;
}
