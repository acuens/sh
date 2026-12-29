/*
 * ash_edit.c - lines from a terminal: editing, history, what is suggested, colors, completion, the prompt;
 * and the commands that belong to it: clear, history, z. A terminal is what ash_term says: the program's
 * own, or one that a test plays. No control character that comes from outside (the name of a file, an
 * earlier line, a branch) reaches it, and what the prompt shows of them is never expanded.
 */
#include "ash_internal.h"

#define FN(name) int ash_i_bi_##name##_(ash_call *c)

enum { HIST_USUAL = 10000, HIST_MOST = 100000, HIST_ENTRY = 65536, HIST_FILE = 1 << 24, LINE_MOST = 1 << 20, Z_MOST = 2000, Z_FILE = 1 << 24, GIT_UP = 16, FOUND_MOST = 5000, NAMES_MOST = 100000 };
enum { X_PLAIN, X_CMD, X_BAD, X_STR, X_OPT, X_OP, X_VAR, X_NOTE, X_DIR, X_DIM, X_PICK };
ASH_TABLE(char) SGR[][10] = {"\x1b[0m", "\x1b[0;32m", "\x1b[0;31m", "\x1b[0;33m", "\x1b[0;36m", "\x1b[0;35m", "\x1b[0;96m", "\x1b[0;90m", "\x1b[0;1;34m", "\x1b[0;2m", "\x1b[0;7m"};
enum { K_ESC = 0x100, K_UP, K_DOWN, K_RIGHT, K_LEFT, K_HOME, K_END, K_BACKTAB, K_DEL, K_PASTE, K_WRIGHT, K_WLEFT, K_WDEL, K_WBACK, K_NEWLINE, K_OTHER_KEY };
#define CTRL(c) ((c) & 31)

typedef struct hist {
    char **v;
    size_t n, cap;
} hist;
typedef struct found { /* by completion */
    const char *s;
    int w;
    char type;
} found;
struct ash_edit {
    ash_shell *sh;
    ash_term t;
    ash_mutex m; /* of h: `history &` reads it, the shell itself changes it */
    hist h;
    size_t fresh; /* the last ones are not in the file yet */
    int kept;     /* the last one is the command under way */
    ash_buf b;    /* the line */
    ash_buf mine, cut;
    ash_buf ps, ps2, right; /* the prompts as they are shown: \1 and \2 around what takes no room */
    ash_buf was;  /* the rows of the terminal up to the cursor. All that are to be freed are between b and at. */
    size_t at;    /* the cursor */
    size_t hi;    /* which one of h is shown; h.n: none */
    int ahead;    /* a key that was looked at */
    int color;
    int cols, rows;
    int row;      /* of the cursor, below where the prompt begins */
    int64_t began;
    int ran;
    ash_arena names_mem; /* programs on PATH */
    char **names, *names_path;
    size_t names_n;
    int64_t names_t;
    struct {
        uint64_t h;
        int known;
    } seen[64];
    int loaded;    /* the history is */
    ash_arena tmp; /* the menu's */
    found **f;
    size_t fn, fcap;
    ptrdiff_t pick; /* -1: none */
    int down;       /* rows of the menu */
};

static void again(ash_buf *b) { /* empty, for ash_i_str as well */
    b->n = 0;
    if (b->p) *b->p = 0;
}

/* ------------------------------------------------------------------ files of one's own */

/* the end of a file, at most so much of it: 0 or E_* */
static int load(ash_shell *sh, const char *path, size_t most, ash_buf *b) {
    ash_file *f;
    ash_stat st;
    ptrdiff_t n = 0;
    int64_t at;
    int e = ash_i_stat(sh, path, 1, &st);
    if (!e && st.type != 'f') e = E_INVAL;
    if (e || (e = ash_i_open(sh, path, HOW_READ, 0, &f)) != 0) return e;
    if (st.size > most) (void)ash_i_os_seek(f->os, (int64_t)(st.size - most), 0, &at);
    while (b->n < most && !ash_i_room(b, 65536) && (n = ash_i_read(sh, f, b->p + b->n, 65536)) > 0) b->n += (size_t)n;
    if (b->p) b->p[b->n] = 0;
    ash_i_file_unref(f);
    return b->err ? b->err : n < 0 ? (int)-n : 0;
}
int ash_i_mkdirs(ash_shell *sh, const char *path, unsigned mode) {
    ash_stat st;
    char *p, *q, end;
    int e;
    if (!ash_i_stat(sh, path, 1, &st)) return st.type == 'd' ? 0 : E_NOTDIR;
    if (!(p = ash_i_sdup(path))) return E_NOMEM;
    for (q = p + ash_i_root_len(p);; *q++ = end) {
        q += strcspn(q, "/");
        end = *q, *q = 0;
        e = ash_i_mkdir(sh, p, mode);
        if (e && !ash_i_stat(sh, p, 1, &st) && st.type == 'd') e = 0;
        if (e || !end) break;
    }
    ash_i_free(p);
    return e;
}
/* the whole file at once: whoever looks sees it as it was or as it is now. 0 or E_* */
static int store(ash_shell *sh, const char *path, const ash_buf *b) {
    ash_buf t = {0}, tmp = {0}, real = {0};
    ash_file *f;
    const char *base;
    int e = b->err;
    if (!e && !ash_i_realpath(sh, path, 1, &real) && !real.err) path = real.p; /* a link stays one */
    base = ash_i_base(path);
    if (base > path + 1 && !e) {
        ash_i_put(&t, path, (size_t)(base - path) - 1);
        e = t.err ? t.err : ash_i_mkdirs(sh, t.p, 0700);
        t.n = 0;
    }
    ash_i_put(&t, path, (size_t)(base - path));
    ash_i_fmt(&t, ".%s.XXXXXX", base);
    if (!e) e = t.err ? t.err : ash_i_mktemp(sh, t.p, 0, 0, &tmp);
    if (!e) {
        if (!(e = ash_i_open(sh, tmp.p, HOW_WRITE | HOW_TRUNC, 0600, &f))) {
            if (b->n) e = ash_i_write(sh, f, b->p, b->n);
            ash_i_file_unref(f);
        }
        if (!e) e = ash_i_rename(sh, tmp.p, path);
        if (e) ash_i_unlink(sh, tmp.p);
    }
    ash_i_bfree(&t);
    ash_i_bfree(&tmp);
    ash_i_bfree(&real);
    return e;
}
static const char *data_file(ash_shell *sh, const char *name, ash_buf *b) { /* NULL: nowhere */
    const char *const x = ash_i_get(sh, "XDG_DATA_HOME"), *const h = ash_i_get(sh, "HOME");
    if (x && *x) ash_i_fmt(b, "%s/acuens/%s", x, name);
    else if (h && *h) ash_i_fmt(b, "%s/.local/share/acuens/%s", h, name);
    return b->err ? NULL : b->p;
}
static const char *hist_file(ash_shell *sh, ash_buf *b) {
    const char *const s = ash_i_get(sh, "HISTFILE"), *const x = ash_i_get(sh, "XDG_DATA_HOME"), *const h = ash_i_get(sh, "HOME");
    if (s) return *s ? s : NULL;
    if (x && *x) return data_file(sh, "history", b);
    if (!h || !*h) return NULL;
    ash_i_fmt(b, "%s/.ash_history", h);
    return b->err ? NULL : b->p;
}

/* ------------------------------------------------------------------ history */

static void hist_free(hist *h) {
    while (h->n) ash_i_free(h->v[--h->n]);
    ash_i_free(h->v);
    h->v = NULL, h->cap = 0;
}
static size_t hist_most(ash_shell *sh) {
    const char *const s = ash_i_get(sh, "HISTSIZE");
    int64_t v = HIST_USUAL;
    if (s && !ash_i_int(s, &v)) v = HIST_USUAL;
    return v < 0 || v > HIST_MOST ? HIST_MOST : (size_t)v;
}
static int hist_add(hist *h, const char *s, size_t n, size_t most) { /* 1: there it is */
    size_t k;
    while (n && (s[n - 1] == '\n' || (s[n - 1] == ' ' && !(n > 1 && s[n - 2] == '\\')))) n--;
    if (!n || n > HIST_ENTRY || memchr(s, 0, n) || !most) return 0;
    if (h->n && strlen(h->v[h->n - 1]) == n && !memcmp(h->v[h->n - 1], s, n)) return 0;
    if (h->n >= most) {
        const size_t gone = h->n - most + 1 + most / 16 * (most > 64); /* not one by one */
        for (k = 0; k < gone && k < h->n; k++) ash_i_free(h->v[k]);
        memmove(h->v, h->v + k, (h->n - k) * sizeof *h->v);
        h->n -= k;
    }
    if (h->n == h->cap) {
        const size_t cap = h->cap ? h->cap * 2 : 64;
        char **const v = (char **)ash_i_realloc(h->v, cap * sizeof *v);
        if (!v) return 0;
        h->v = v, h->cap = cap;
    }
    if (!(h->v[h->n] = ash_i_dup(s, n))) return 0;
    h->n++;
    return 1;
}
/* one entry a line; a line that ends in a backslash goes on in the next one. What is damaged is left out. */
static void hist_parse(hist *h, const char *s, size_t n, size_t most) {
    const char *const end = s + n;
    ash_buf b = {0};
    b.max = HIST_ENTRY + 1;
    while (s < end) {
        const char *q = (const char *)memchr(s, '\n', (size_t)(end - s));
        size_t k;
        if (!q) q = end;
        k = (size_t)(q - s);
        if (k && s[k - 1] == '\r') k--;
        if (k && s[k - 1] == '\\' && q < end) {
            ash_i_put(&b, s, k - 1);
            ash_i_putc(&b, '\n');
        } else {
            ash_i_put(&b, s, k);
            if (!b.err) hist_add(h, ash_i_str(&b), b.n, most);
            again(&b), b.err = 0;
        }
        s = q + 1;
    }
    ash_i_bfree(&b);
}
static void hist_put(ash_buf *b, const char *s) {
    for (; *s; s++) {
        if (*s == '\n') ash_i_putc(b, '\\');
        ash_i_putc(b, *s);
    }
    ash_i_puts(b, b->n && b->p[b->n - 1] == '\\' ? " \n" : "\n");
}
static void hist_load(ash_edit *e) {
    ash_buf name = {0}, b = {0};
    hist h = {0};
    const char *const path = hist_file(e->sh, &name);
    if (path && !load(e->sh, path, HIST_FILE, &b)) hist_parse(&h, ash_i_str(&b), b.n, hist_most(e->sh));
    ash_i_lock(&e->m); /* a `history` in the background may be looking; there was nothing in it yet */
    e->h = h;
    ash_i_unlock(&e->m);
    ash_i_bfree(&b);
    ash_i_bfree(&name);
}
/* What other sessions wrote meanwhile stays. */
static void hist_save(ash_edit *e) {
    ash_buf name = {0}, b = {0};
    hist h = {0};
    const char *const path = hist_file(e->sh, &name);
    const size_t most = hist_most(e->sh);
    size_t i;
    if (e->fresh > e->h.n) e->fresh = e->h.n;
    if (path && e->fresh) {
        const int r = load(e->sh, path, HIST_FILE, &b);
        if (!r || r == E_NOENT) {
            hist_parse(&h, ash_i_str(&b), b.n, most);
            for (i = e->h.n - e->fresh; i < e->h.n; i++) hist_add(&h, e->h.v[i], strlen(e->h.v[i]), most);
            b.n = 0;
            for (i = 0; i < h.n; i++) hist_put(&b, h.v[i]);
            (void)store(e->sh, path, &b);
        }
    }
    e->fresh = 0;
    hist_free(&h);
    ash_i_bfree(&b);
    ash_i_bfree(&name);
}
/* a line that was accepted; more: it belongs to the command of the last one */
static void hist_line(ash_edit *e, const char *s, size_t n, int more) {
    const size_t most = hist_most(e->sh);
    ash_i_lock(&e->m);
    if (!more) {
        e->kept = n && *s != ' ' && *s != '\t' && hist_add(&e->h, s, n, most);
        e->fresh += (size_t)e->kept;
    } else if (e->kept && e->h.n) {
        ash_buf b = {0};
        char **const last = &e->h.v[e->h.n - 1];
        ash_i_fmt(&b, "%s\n", *last);
        ash_i_put(&b, s, n);
        if (!b.err && b.n <= HIST_ENTRY && !memchr(b.p, 0, b.n)) {
            ash_i_free(*last);
            *last = b.p;
        } else {
            ash_i_bfree(&b);
        }
    }
    ash_i_unlock(&e->m);
}
FN(history) {
    ash_shell *const sh = c->sh;
    ash_edit *const e = sh->fam->edit;
    ash_buf *const b = ash_i_xbuf(c);
    const unsigned o = (c->bad = 2, ash_i_opts(c, "^c", ""));
    int64_t n = INT64_MAX;
    size_t i;
    c->bad = 1;
    if (o) {
        ash_buf *const name = ash_i_xbuf(c);
        const char *const path = e && sh->top ? hist_file(sh, name) : NULL;
        if (e && sh->top) {
            ash_i_lock(&e->m);
            hist_free(&e->h);
            e->fresh = 0, e->kept = 0;
            ash_i_unlock(&e->m);
        }
        if (path && (i = (size_t)store(sh, path, b)) != 0) ash_i_err_at(c, path, (int)i);
        return c->st;
    }
    if (c->argc > 1) return ash_i_err_line(c, "too many arguments");
    if (c->argc && (!ash_i_int(c->argv[0], &n) || n < 0)) return ash_i_err_line(c, "%s: numeric argument required", c->argv[0]);
    if (!e) return 0;
    ash_i_lock(&e->m); /* nothing in here may end the call */
    for (i = (uint64_t)n < e->h.n ? e->h.n - (size_t)n : 0; i < e->h.n; i++) ash_i_fmt(b, "%5l  %s\n", (int64_t)i + 1, e->h.v[i]);
    ash_i_unlock(&e->m);
    ash_i_out(c, ash_i_xstr(c, b), b->n);
    return 0;
}
FN(clear) {
    const unsigned o = ash_i_opts(c, "x", "");
    ash_i_outs(c, o ? "\x1b[2J\x1b[H" : "\x1b[2J\x1b[3J\x1b[H");
    return 0;
}

/* ------------------------------------------------------------------ z: directories by how often and how lately */

typedef struct place {
    int64_t rank, t; /* hundredths; seconds since 1970 */
    const char *path;
    int64_t score;
} place;
typedef struct places {
    ash_arena mem;
    place **v;
    size_t n;
} places;
static int64_t score(const place *p, int64_t now) {
    const int64_t age = now - p->t;
    return age < 3600 ? p->rank * 4 : age < 86400 ? p->rank * 2 : age < 604800 ? p->rank / 2 : p->rank / 4;
}
static int by_score(const void *a, const void *b, void *ctx) {
    const place *const x = (const place *)a, *const y = (const place *)b;
    (void)ctx;
    return x->score != y->score ? x->score < y->score ? 1 : -1 : strcmp(x->path, y->path);
}
static int same_path(const char *a, const char *b) {
    for (; *a && (ASH_WIN ? TO_LOWER(*a) == TO_LOWER(*b) : *a == *b); a++) b++;
    return !*a && !*b;
}
/* RANK TAB TIME TAB PATH; what is no such line is left out. 0 or E_NOMEM */
static int places_load(ash_shell *sh, const char *path, places *p, int64_t now) {
    ash_buf b = {0};
    const char *s, *end;
    size_t k = 1;
    int e = load(sh, path, Z_FILE, &b);
    if (e == E_NOMEM) return ash_i_bfree(&b), e;
    for (s = ash_i_str(&b), end = s + b.n; s < end; s++) k += *s == '\n';
    if (!(p->v = (place **)ash_i_anew(&p->mem, (k + 2) * sizeof *p->v))) return ash_i_bfree(&b), E_NOMEM;
    for (s = ash_i_str(&b), e = 0; s < end && !e; s++) {
        const char *q = (const char *)memchr(s, '\n', (size_t)(end - s));
        int64_t v[2] = {0, 0};
        int i, ok = 1;
        if (!q) q = end;
        for (i = 0; i < 2; i++) {
            const char *const from = s;
            v[i] = (int64_t)ash_i_digits(&s, 15, 10);
            ok &= s > from && *s == '\t';
            if (ok) s++;
        }
        for (i = 0; ok && s + i < q; i++) ok = (uint8_t)s[i] >= 32 && i < 32768;
        if (ok && i) {
            place *const x = (place *)ash_i_anew(&p->mem, sizeof *x);
            if (!x || !(x->path = ash_i_adup(&p->mem, s, (size_t)i))) e = E_NOMEM;
            else x->rank = v[0], x->t = MIN(v[1], now), x->score = score(x, now), p->v[p->n++] = x;
        }
        s = q;
    }
    ash_i_bfree(&b);
    if (!e && ash_i_sort((void **)p->v, p->n, by_score, NULL)) e = E_NOMEM;
    return e;
}
static int places_store(ash_shell *sh, const char *path, const places *p) {
    ash_buf b = {0};
    size_t i;
    int e;
    for (i = 0; i < p->n && i < Z_MOST; i++) ash_i_fmt(&b, "%l\t%l\t%s\n", p->v[i]->rank, p->v[i]->t, p->v[i]->path);
    e = store(sh, path, &b);
    ash_i_bfree(&b);
    return e;
}
void ash_i_visit(ash_shell *sh) { /* when it cannot be noted, it is not */
    const char *const home = ash_i_get(sh, "HOME"), *s;
    const int64_t now = ash_i_now() / NS_IN_S;
    ash_buf name = {0};
    const char *const path = data_file(sh, "z.tsv", &name);
    places p = {0};
    size_t i;
    int64_t sum = 0;
    for (s = sh->cwd; (uint8_t)*s >= 32; s++) {
    }
    if (path && !*s && strlen(sh->cwd) > ash_i_root_len(sh->cwd) && !(home && same_path(home, sh->cwd)) && !places_load(sh, path, &p, now)) {
        place *x = NULL;
        for (i = 0; i < p.n; i++) {
            sum += p.v[i]->rank;
            if (!x && same_path(p.v[i]->path, sh->cwd)) x = p.v[i];
        }
        if (!x && (x = (place *)ash_i_anew(&p.mem, sizeof *x)) != NULL) {
            x->path = sh->cwd;
            if (p.n >= Z_MOST) p.n = Z_MOST - 1;
            p.v[p.n++] = x;
        }
        if (x) {
            x->rank += 100, x->t = now;
            for (i = 0; sum > 900000 && i < p.n; i++) p.v[i]->rank = p.v[i]->rank * 9 / 10 + 1;
            (void)places_store(sh, path, &p);
        }
    }
    ash_i_afree(&p.mem);
    ash_i_bfree(&name);
}
static void lower(ash_buf *b, const char *s) { /* in place of what b has */
    const char *const e = s + strlen(s);
    again(b);
    while (s < e) ash_i_put_char(b, ash_i_lower(ash_i_char(&s, e)));
}
/* every word of `words` (small letters, blanks between) is somewhere in s; b: for s in small letters */
static int has_all(const char *s, char *const *words, int n, ash_buf *b) {
    int i;
    lower(b, s);
    if (b->err) return 0;
    for (i = 0; i < n && strstr(ash_i_str(b), words[i]); i++) {
    }
    return i == n;
}
static void places_free(void *p) { ash_i_afree(&((places *)p)->mem); }
FN(z) {
    ash_shell *const sh = c->sh;
    const unsigned o = (c->bad = 2, ash_i_opts(c, "^lc", ""));
    const int64_t now = ash_i_now() / NS_IN_S;
    places *const p = (places *)ash_i_xnew(c, sizeof *p);
    ash_buf *const name = ash_i_xbuf(c), *const b = ash_i_xbuf(c);
    const char *const path = data_file(sh, "z.tsv", name);
    const char *to = NULL;
    ash_stat st;
    size_t i, k;
    int j, here = 0;
    c->bad = 1;
    if (!path) return ash_i_err(c, "neither HOME nor XDG_DATA_HOME is set");
    if (!o && c->argc == 1 && !ash_i_stat(sh, c->argv[0], 1, &st) && st.type == 'd') to = c->argv[0];
    ash_i_later(c, places_free, p);
    if (!to && places_load(sh, path, p, now)) ash_i_xoom(c);
    if (o & 2) {
        for (i = k = 0; i < p->n; i++)
            if (!ash_i_stat(sh, p->v[i]->path, 1, &st) && st.type == 'd') p->v[k++] = p->v[i];
        if (k == p->n) return 0;
        p->n = k;
        if ((j = places_store(sh, path, p)) != 0) ash_i_err_at(c, path, j);
        return c->st;
    }
    for (j = 0; j < c->argc; j++) {
        lower(b, c->argv[j]);
        c->argv[j] = ash_i_xdup(c, ash_i_xstr(c, b), b->n);
    }
    for (i = 0; !to && i < p->n; i++) {
        const char *const s = p->v[i]->path;
        ash_i_tick(sh, 1);
        ash_i_more(c);
        if (!has_all(s, c->argv, c->argc, b)) continue;
        if (o & 1 || !c->argc) ash_i_outf(c, "%-10l %s\n", p->v[i]->score / 100, s), here = 1;
        else if (!same_path(s, sh->cwd)) to = ash_i_stat(sh, s, 1, &st) || st.type != 'd' ? NULL : s;
        else here = 1;
    }
    if (b->err) ash_i_xoom(c);
    if (to) {
        char cd[] = "cd", dash[] = "--", *v[4];
        v[0] = cd, v[1] = dash, v[2] = ash_i_xcopy(c, to), v[3] = NULL;
        return ash_i_command(sh, 3, v, 1);
    }
    return o || !c->argc || here ? 0 : ash_i_err(c, "no directory for it");
}

/* ------------------------------------------------------------------ which commands there are */

static int same_n(const char *a, const char *b, size_t n) { /* as names of files compare here */
    for (; n && (ASH_WIN ? TO_LOWER(*a) == TO_LOWER(*b) : *a == *b); n--) a++, b++;
    return !n;
}
/* the programs on PATH, by name; looked for again when PATH is another one, or after half a minute */
static void names_load(ash_edit *e) {
    const char *path = ash_i_get(e->sh, "PATH"), *q, *s;
    size_t cap = 0, n;
    ash_buf dir = {0};
    if (!path) path = "";
    if (e->names_path && !strcmp(path, e->names_path) && ash_i_mono() - e->names_t < 30 * NS_IN_S) return;
    ash_i_free(e->names_path);
    ash_i_free(e->names);
    ash_i_afree(&e->names_mem);
    e->names = NULL, e->names_n = 0;
    if (!(e->names_path = ash_i_sdup(path))) return;
    for (q = path; q && *path && e->names_n < NAMES_MOST;) {
        ash_dir *d;
        ash_ent t;
        q = ash_i_list_next(q, &s, &n);
        dir.n = 0;
        ash_i_put(&dir, n ? s : ".", n ? n : 1);
        if (dir.err || ash_i_dir_open(e->sh, dir.p, &d)) continue;
        for (n = dir.n; e->names_n < NAMES_MOST && ash_i_dir_next(d, &t) == 1; dir.p[dir.n = n] = 0) {
            size_t k;
            ash_i_push_name(&dir, t.name);
            if (dir.err) break;
            if (!(k = ash_i_exe_name(e->sh, dir.p, &t))) continue;
            if (e->names_n == cap) {
                char **const v = (char **)ash_i_realloc(e->names, (cap = cap ? cap * 2 : 1024) * sizeof *v);
                if (!v) break;
                e->names = v;
            }
            if (!(e->names[e->names_n] = ash_i_adup(&e->names_mem, t.name, k))) break;
            e->names_n++;
        }
        ash_i_dir_close(d);
    }
    ash_i_bfree(&dir);
    e->names_t = ash_i_mono();
}
/* whole: something follows it, so that it is worth asking the system; else what is known of PATH will do */
static int known(ash_edit *e, const char *name, size_t n, int whole) {
    ash_shell *const sh = e->sh;
    const uint64_t h = ash_i_hash(name, n);
    const size_t k = (size_t)(h % COUNT(e->seen));
    ash_buf b = {0}, exe = {0};
    size_t i;
    int r;
    if (e->seen[k].h == h && e->seen[k].known) return e->seen[k].known > 1;
    ash_i_put(&b, name, n);
    if (b.err) return 1;
    r = ash_i_find(&sh->fns, b.p) || ash_i_builtin(b.p) || ash_i_host_builtin(sh, b.p) || (sh->shopts & S_ALIASES && ash_i_find(&sh->aliases, b.p));
    if (!r && !whole && !strpbrk(b.p, "/\\")) {
        names_load(e);
        for (i = 0; i < e->names_n && !r; i++) r = same_path(e->names[i], b.p);
        if (r) whole = 1;
    } else if (!r) {
        ash_stat st;
        const char *const home = *b.p == '~' && (!b.p[1] || b.p[1] == '/') ? ash_i_get(sh, "HOME") : NULL;
        if (home) b.n = 0, ash_i_puts(&b, home), ash_i_put(&b, name + 1, n - 1);
        r = !b.err && (!ash_i_which(sh, b.p, &exe) || (sh->shopts & S_AUTOCD && !ash_i_stat(sh, b.p, 1, &st) && st.type == 'd'));
        whole = 1;
    }
    if (r || whole) e->seen[k].h = h, e->seen[k].known = 1 + r;
    ash_i_bfree(&b);
    ash_i_bfree(&exe);
    return r;
}

/* ------------------------------------------------------------------ what is what in a line */

#define NO_WORD ((size_t)-1)
typedef struct place_in { /* where in a line */
    size_t word;   /* the one under way begins there, or NO_WORD */
    uint8_t plain; /* nothing in it is quoted or expanded */
    uint8_t first; /* it is a command's name */
    uint8_t file;  /* it belongs to < or > */
    uint8_t in;    /* behind `for` or `case`: so many words until `in` */
    char kind;     /* inside of ( " or ` */
} place_in;
static const place_in FRESH = {NO_WORD, 1, 1, 0, 0, 0};
typedef struct lexer {
    ash_edit *e;
    const char *s;
    size_t n;
    uint8_t *a; /* the color of every byte; NULL: only what is at the end counts */
    size_t i;
    place_in w;
    size_t cmd, cmd_n; /* the last command's name */
    char q;     /* the quote that is open at the end */
} lexer;

static void tint(lexer *x, size_t from, size_t to, int how) {
    if (x->a && from < to && to <= x->n) memset(x->a + from, how, to - from);
}
static void word_end(lexer *x) {
    ASH_TABLE(char) KW[] = "if\0then\0else\0elif\0while\0until\0do\0!\0time\0{\0for\0case\0select\0function\0fi\0done\0esac\0}\0[[\0";
    const char *w;
    size_t n, k = 0;
    int kw;
    if (x->w.word == NO_WORD) return;
    w = x->s + x->w.word, n = x->i - x->w.word;
    while (k < n && IS_NAME(w[k])) k++;
    if (x->w.file) {
        x->w.file = 0;
    } else if (x->w.in) {
        if (!--x->w.in && n == 2 && !memcmp(w, "in", 2)) tint(x, x->w.word, x->i, X_OP);
    } else if (!x->w.first) {
        if (x->w.plain && *w == '-' && n > 1) tint(x, x->w.word, x->i, X_OPT);
    } else if (k && !IS_DIGIT(*w) && k < n && (w[k] == '=' || (w[k] == '+' && k + 1 < n && w[k + 1] == '='))) {
    } else if (x->w.plain && (kw = ash_i_index(KW, w, n)) >= 0) {
        tint(x, x->w.word, x->i, X_OP);
        x->w.first = kw < 10;
        x->w.in = kw == 10 || kw == 11 || kw == 12 ? 2 : 0;
    } else {
        x->w.first = 0, x->cmd = x->w.word, x->cmd_n = n;
        if (x->w.plain && x->a && (x->i == x->n || (x->s[x->i] != '(' && x->s[x->i] != ')'))) tint(x, x->w.word, x->i, known(x->e, w, n, x->i < x->n) ? X_CMD : X_BAD);
    }
    x->w.word = NO_WORD;
}
static size_t closed(const lexer *x, size_t i, char open, char close) { /* behind what ends the one at i */
    int depth = 0;
    for (; i < x->n; i++) {
        if (x->s[i] == open) depth++;
        else if (x->s[i] == close && !--depth) return i + 1;
    }
    return i;
}
static void lex(lexer *x) {
    place_in up[64]; /* what is around it */
    int d = 0;
    const char *const s = x->s;
    const size_t n = x->n;
    x->i = 0, x->w = FRESH, x->q = 0;
    while (x->i < n) {
        const size_t i = x->i;
        const char c = s[i], next = (char)(i + 1 < n ? s[i + 1] : 0), kind = x->w.kind;
        const int dq = kind == '"';
        char push = 0;
        size_t j = i + 1;
        if (d + 2 > (int)COUNT(up)) return; /* nobody types that */
        if (c == '\\') {
            j = MIN(i + 2, n);
            if (x->w.word == NO_WORD) x->w.word = i;
            x->w.plain = 0;
            if (dq) tint(x, i, j, X_STR);
        } else if (c == '$' && next == '(' && i + 2 < n && s[i + 2] == '(') {
            j = closed(x, i + 1, '(', ')');
            tint(x, i, j, X_VAR);
        } else if (c == '$' && next == '(') {
            if (x->w.word == NO_WORD) x->w.word = i;
            j = i + 2, push = '(';
            tint(x, i, j, X_VAR);
        } else if (c == '$' && next == '{') {
            j = closed(x, i + 1, '{', '}');
            tint(x, i, j, X_VAR);
        } else if (c == '$' && (IS_NAME(next) || (next && strchr("?$!#@*-", next)))) {
            for (j = i + 2; IS_NAME1(next) && j < n && IS_NAME(s[j]); j++) {
            }
            tint(x, i, j, X_VAR);
        } else if (c == '"') {
            tint(x, i, j, X_STR);
            if (dq) x->w = up[--d];
            else push = '"';
        } else if (c == '`') {
            tint(x, i, j, X_VAR);
            if (kind == '`') {
                word_end(x);
                x->w = up[--d], x->w.plain = 0;
            } else {
                if (x->w.word == NO_WORD) x->w.word = i;
                push = '`';
            }
        } else if (dq) {
            tint(x, i, j, X_STR);
        } else if (c == '\'') {
            const char *const q = (const char *)memchr(s + j, '\'', n - j);
            j = q ? (size_t)(q - s) + 1 : n;
            if (!q) x->q = '\'';
            if (x->w.word == NO_WORD) x->w.word = i;
            x->w.plain = 0;
            tint(x, i, j, X_STR);
        } else if (c == ' ' || c == '\t') {
            word_end(x);
        } else if (c == '\n' || c == ';' || c == '|' || (c == '&' && next != '>')) {
            word_end(x);
            tint(x, i, j, X_OP);
            x->w.first = 1, x->w.file = x->w.in = 0;
        } else if (c == '#' && x->w.word == NO_WORD) {
            while (j < n && s[j] != '\n') j++;
            tint(x, i, j, X_NOTE);
        } else if (c == '<' || c == '>' || c == '&') {
            if (x->w.word != NO_WORD && i - x->w.word < 3 && IS_DIGIT(s[x->w.word]) && IS_DIGIT(s[i - 1])) tint(x, x->w.word, i, X_OP), x->w.word = NO_WORD; /* 2> */
            word_end(x);
            if (next == '(' && c != '&') {
                x->w.word = i, push = '(', j = i + 2;
            } else {
                while (j < n && j < i + 3 && strchr("<>&|", s[j])) j++;
                x->w.file = 1;
            }
            tint(x, i, j, X_OP);
        } else if (c == '(' && next == '(' && x->w.first && x->w.word == NO_WORD) {
            j = closed(x, i, '(', ')');
            tint(x, i, i + 2, X_OP);
            x->w.first = 0;
        } else if (c == '(') {
            word_end(x);
            tint(x, i, j, X_OP);
            push = '(';
        } else if (c == ')') {
            word_end(x);
            tint(x, i, j, X_OP);
            x->w.first = 1, x->w.file = x->w.in = 0; /* x) in a case */
            if (kind == '(') {
                x->w = up[--d], x->w.plain = 0;
                if (x->w.word == NO_WORD) x->w.first = 0;
            }
        } else if (x->w.word == NO_WORD) {
            x->w.word = i, x->w.plain = 1;
        }
        if (c == '$' || c == '"') {
            if (x->w.word == NO_WORD) x->w.word = i;
            x->w.plain = 0;
        }
        if (push) {
            up[d++] = x->w;
            if (push != '"') x->w = FRESH;
            x->w.kind = push;
        }
        x->i = j;
    }
    if (x->w.kind == '"') x->q = '"';
    if (x->a) {
        const size_t w = x->w.word;
        if (!x->q) word_end(x);
        x->w.word = w;
    }
}

/* ------------------------------------------------------------------ the prompt */

static void safe(ash_buf *b, const char *s, size_t n) { /* a text from outside, for ash_i_expand_text */
    const char *const e = s + n;
    while (s < e) {
        const char *const from = s;
        const uint32_t c = ash_i_char(&s, e);
        if (c < 32 || (c >= 127 && c < 160) || c >= ASH_BAD_CHAR) {
            ash_i_putc(b, '?');
            continue;
        }
        if (c == '\\' || c == '$' || c == '`') ash_i_putc(b, '\\');
        ash_i_put(b, from, (size_t)(s - from));
    }
}
/* the branch, or where a detached head is: read from .git/HEAD, no program is asked */
static void branch(ash_shell *sh, ash_buf *out) {
    ash_buf d = {0}, t = {0};
    ash_stat st;
    int i;
    ash_i_puts(&d, sh->cwd);
    for (i = 0; i < GIT_UP && !d.err; i++) {
        const size_t root = ash_i_root_len(ash_i_str(&d));
        size_t n = d.n;
        ash_i_push_name(&d, ".git");
        if (d.err) break;
        if (!ash_i_stat(sh, d.p, 1, &st)) {
            if (st.type == 'f') { /* another worktree of it, or a submodule */
                size_t k;
                if (load(sh, d.p, 4096, &t) || strncmp(ash_i_str(&t), "gitdir: ", 8)) break;
                k = 8 + strcspn(t.p + 8, "\r\n");
                t.p[k] = 0;
                d.n = ash_i_is_abs(t.p + 8) ? 0 : n;
                ash_i_push_name(&d, t.p + 8);
            }
            ash_i_push_name(&d, "HEAD");
            t.n = 0;
            if (d.err || ash_i_stat(sh, d.p, 1, &st) || st.size > 4096 || load(sh, d.p, 256, &t) || !t.p) break;
            t.n = strcspn(t.p, "\r\n");
            if (!strncmp(t.p, "ref: refs/heads/", 16)) ash_i_put(out, t.p + 16, t.n - 16);
            else if (strspn(t.p, "0123456789abcdef") >= 40) ash_i_put(out, t.p, 8);
            break;
        }
        if (n <= root) break;
        while (n > root && d.p[n - 1] != '/') n--;
        while (n > root && d.p[n - 1] == '/') n--;
        d.p[d.n = n] = 0;
    }
    ash_i_bfree(&d);
    ash_i_bfree(&t);
}
/* a prompt as it is shown: first the escapes, then what a here-document would expand */
static void prompt(ash_edit *e, const char *s, ash_buf *out) {
    ash_shell *const sh = e->sh;
    const ash_mark m = ash_i_mark(&sh->mem);
    ash_buf b = {0}, t = {0};
    const char *v;
    for (; *s; s++) {
        int c = *s;
        if (c != '\\' || !s[1]) {
            ash_i_putc(&b, c);
            continue;
        }
        c = *++s, t.n = 0;
        switch (c) {
            case 'u':
                if ((v = ash_i_get(sh, "USER")) != NULL && *v) ash_i_puts(&t, v);
                else (void)ash_i_user((uint32_t)ash_i_getpid(2), 0, &t);
                break;
            case 'h': case 'H':
                ash_i_uname('n', &t);
                if (c == 'h' && t.p) t.n = strcspn(t.p, ".");
                break;
            case 'w': case 'W': {
                const char *const home = ash_i_get(sh, "HOME");
                const size_t n = home ? strlen(home) : 0;
                if (n > 1 && !strncmp(sh->cwd, home, n) && (!sh->cwd[n] || sh->cwd[n] == '/')) ash_i_fmt(&t, "~%s", sh->cwd + n);
                else ash_i_puts(&t, sh->cwd);
                if (c == 'W' && t.p && t.n > ash_i_root_len(t.p)) {
                    v = ash_i_base(t.p);
                    safe(&b, v, t.n - (size_t)(v - t.p));
                    t.n = 0;
                }
                break;
            }
            case 'g': branch(sh, &t); break;
            case 't': case 'A': case 'd': {
                ash_tm tm;
                const int64_t now = ash_i_now();
                ash_i_tm(sh, now, 0, &tm);
                ash_i_date(&t, c == 't' ? "%H:%M:%S" : c == 'A' ? "%H:%M" : "%a %b %d", &tm, now);
                break;
            }
            case 's': ash_i_puts(&t, sh->arg0); break;
            case '$': ash_i_puts(&b, !ASH_WIN && !ash_i_getpid(2) ? "#" : "\\$"); break;
            case 'e': ash_i_putc(&b, 27); break;
            case 'a': ash_i_putc(&b, 7); break;
            case 'n': ash_i_putc(&b, '\n'); break;
            case 'r': break;
            case '[': ash_i_putc(&b, 1); break;
            case ']': ash_i_putc(&b, 2); break;
            case '\\': ash_i_puts(&b, "\\\\"); break;
            default:
                if (c == '0' && s[1] == '3' && s[2] == '3') ash_i_putc(&b, 27), s += 2; /* \033 */
                else ash_i_puts(&b, "\\\\"), ash_i_putc(&b, c);
        }
        if (t.n) safe(&b, t.p, t.n);
    }
    v = b.err ? NULL : ash_i_expand_text(sh, ash_i_str(&b));
    again(out);
    ash_i_puts(out, v ? v : "$ ");
    ash_i_bfree(&b);
    ash_i_bfree(&t);
    ash_i_release(&sh->mem, m);
}
static void prompts(ash_edit *e, int more) {
    ASH_TABLE(char) SHORT[] = "\\w${ASH_GIT_BRANCH:+ $ASH_GIT_BRANCH} ${ASH_LAST_STATUS:+! }\\$ ";
    ASH_TABLE(char) LONG[] = "\\[\\e[1;34m\\]\\w\\[\\e[0m\\]${ASH_GIT_BRANCH:+ \\[\\e[35m\\]$ASH_GIT_BRANCH\\[\\e[0m\\]} \\[\\e[%dm\\]\\$\\[\\e[0m\\] ";
    ash_shell *const sh = e->sh;
    const char *const ps1 = ash_i_get(sh, "PS1"), *const ps2 = ash_i_get(sh, "PS2"), *const right = ash_i_get(sh, "RPROMPT"), *s;
    ash_buf b = {0};
    s = ash_i_get(sh, "NO_COLOR");
    e->color = !(s && *s);
    if (!more) {
        ash_buf t = {0};
        const int64_t ms = e->ran ? (ash_i_mono() - e->began) / 1000000 : 0;
        ash_i_puti(&b, ms);
        ash_i_set_quiet(sh, "ASH_LAST_MS", ash_i_str(&b), 0);
        again(&b);
        if (sh->status) ash_i_puti(&b, sh->status);
        ash_i_set_quiet(sh, "ASH_LAST_STATUS", ash_i_str(&b), 0);
        again(&b);
        branch(sh, &t);
        for (s = ash_i_str(&t); s && *s; s++) ash_i_putc(&b, (uint8_t)*s < 32 || *s == 127 ? '?' : *s);
        ash_i_set_quiet(sh, "ASH_GIT_BRANCH", ash_i_str(&b), 0);
        ash_i_bfree(&t);
        again(&b);
        ash_i_fmt(&b, LONG, sh->status ? 31 : 32);
        prompt(e, ps1 ? ps1 : e->color ? ash_i_str(&b) : SHORT, &e->ps);
        again(&b);
        if (!right && !ps1) {
            if (sh->status) ash_i_fmt(&b, e->color ? "\\[\\e[31m\\]%d\\[\\e[0m\\] " : "%d ", sh->status);
            if (ms >= 1000) ash_i_fmt(&b, e->color ? "\\[\\e[90m\\]%l.%l s\\[\\e[0m\\]" : "%l.%l s", ms / 1000, ms % 1000 / 100);
        }
        prompt(e, right ? right : ash_i_str(&b), &e->right);
    } else {
        ash_i_bfree(&e->right);
    }
    prompt(e, ps2 ? ps2 : "> ", &e->ps2);
    if (more) {
        again(&e->ps);
        ash_i_put(&e->ps, ash_i_str(&e->ps2), e->ps2.n);
    }
    ash_i_bfree(&b);
}

/* ------------------------------------------------------------------ rows of a terminal */

typedef struct row {
    size_t at; /* in the bytes */
    int w;     /* columns taken */
    int soft;  /* full: the terminal goes to the next one by itself */
} row;
typedef struct page {
    ash_edit *e;
    ash_buf o, rows;
    int cols, col, tint;
    int mark;    /* the cursor is in front of what comes next */
    int row, at; /* there it is */
} page;
static row *last_row(page *p) { return (row *)(void *)p->rows.p + (p->rows.n / sizeof(row) - 1); }
static int row_no(const page *p) { return (int)(p->rows.n / sizeof(row)) - 1; }
static void next_row(page *p, int soft) {
    row r;
    if (p->rows.n) last_row(p)->w = p->col, last_row(p)->soft = soft;
    p->col = 0;
    r.at = p->o.n, r.w = r.soft = 0;
    ash_i_put(&p->rows, &r, sizeof r);
    if (p->tint) ash_i_puts(&p->o, SGR[p->tint]);
}
static void paint(page *p, int how) {
    if (!p->e->color && how != X_PICK) how = how == X_NOTE ? X_DIM : X_PLAIN;
    if (how != p->tint) ash_i_puts(&p->o, SGR[p->tint = how]);
}
static void marked(page *p) {
    if (!p->mark) return;
    if (p->col >= p->cols) next_row(p, 1);
    p->mark = 0, p->row = row_no(p), p->at = p->col;
}
static void cell(page *p, const char *s, size_t n, int w) {
    if (p->rows.err) {
        p->col += w; /* whoever waits for a column gets there */
        return;
    }
    if (p->col + w > p->cols && p->col) next_row(p, p->col == p->cols);
    marked(p);
    ash_i_put(&p->o, s, n);
    p->col += w;
}
/* one character, whatever it is, so that it takes the columns it is thought to take */
static void glyph(page *p, const char *s, size_t n, uint32_t c) {
    char t[2];
    int k;
    if (c == '\t') {
        for (k = 8 - p->col % 8; k--;) cell(p, " ", 1, 1);
    } else if (c < 32 || c == 127) {
        t[0] = '^', t[1] = (char)(c ^ 64);
        cell(p, t, 1, 1);
        cell(p, t + 1, 1, 1);
    } else if (c >= ASH_BAD_CHAR || (c >= 128 && c < 160) || (c >= 0x2028 && c < 0x202f) || (c >= 0x2066 && c < 0x206a)) {
        cell(p, "\xef\xbf\xbd", 3, 1); /* bad bytes, controls, what changes the direction */
    } else {
        cell(p, s, n, ash_i_width(c));
    }
}
static const char *sequence(const char *s) { /* behind an ESC: the end of what it begins, which takes no room */
    if (*s == ']') { /* a title: to a BEL or an ESC \\ */
        while (*s && *s != 7 && !(*s == 27 && s[1] == '\\')) s++;
        return *s ? s + 1 + (*s == 27) : s;
    }
    if (*s == '[')
        for (s++; *s && ((uint8_t)*s < 0x40 || (uint8_t)*s > 0x7e); s++) {
        }
    return *s ? s + 1 : s;
}
static void put_prompt(page *p, const char *s) {
    const char *const e = s + strlen(s);
    int quiet = 0;
    while (s < e) {
        const char *const from = s;
        const uint32_t c = ash_i_char(&s, e);
        if (c == 1 || c == 2) {
            quiet = c == 1;
        } else if (c == 27) { /* in \[ \] or not */
            s = sequence(s);
            ash_i_put(&p->o, from, (size_t)(s - from));
        } else if (c == '\n') {
            next_row(p, 0);
        } else if (quiet) {
            ash_i_put(&p->o, from, (size_t)(s - from));
        } else {
            glyph(p, from, (size_t)(s - from), c);
        }
    }
}
static void put_text(page *p, const char *s, size_t n, const uint8_t *a, size_t at) {
    const char *q = s, *const e = s + n;
    while (q < e && !p->o.err) {
        const char *const from = q;
        const size_t i = (size_t)(q - s);
        const uint32_t c = ash_i_char(&q, e);
        if (i == at) p->mark = 1;
        if (a) paint(p, a[i]);
        if (c == '\n') {
            marked(p);
            paint(p, X_PLAIN);
            next_row(p, 0);
            put_prompt(p, ash_i_str(&p->e->ps2));
        } else {
            glyph(p, from, (size_t)(q - from), c);
        }
    }
    if (at == n) p->mark = 1;
}
/* RPROMPT at the end of a row that is taken up to w, when there is room; 1: it is there */
static int put_right(ash_edit *e, ash_buf *o, int w, int cols) {
    page p;
    int ok;
    if (!e->right.n) return 0;
    memset(&p, 0, sizeof p);
    p.e = e, p.cols = 10000;
    next_row(&p, 0);
    put_prompt(&p, e->right.p);
    if ((ok = !p.o.err && !p.rows.err && !row_no(&p) && p.col && w + p.col + 2 < cols) != 0) {
        ash_i_fmt(o, "\r\x1b[%dC", cols - p.col - 1);
        ash_i_put(o, p.o.p, p.o.n);
        ash_i_puts(o, "\x1b[0m");
    }
    ash_i_bfree(&p.o);
    ash_i_bfree(&p.rows);
    return ok;
}
/* where the cursor was left, counted in rows of a terminal that is another size now: most of them let a
 * line that is too long go on in the next row */
static int rows_above(const ash_edit *e, int cols) {
    const row *const r = (const row *)(const void *)e->was.p;
    int i, sum = 0, w = 0;
    if (cols == e->cols || !r) return e->row;
    for (i = 0; i <= e->row; i++) {
        w += r[i].w;
        if (r[i].soft && i < e->row) continue;
        sum += w > 1 ? (w - (i < e->row)) / cols : 0;
        sum += i < e->row, w = 0;
    }
    return sum;
}
/* the whole of it anew, over what is there */
static void show(ash_edit *e, page *p, int from) { /* from: the row whose end has room for RPROMPT; -1: none */
    ash_buf o = {0};
    const int cols = p->cols, up = rows_above(e, cols);
    int i, n, top = 0, end;
    row *r;
    paint(p, X_PLAIN);
    marked(p);
    if (p->col >= cols) next_row(p, 0);
    if (p->rows.n) last_row(p)->w = p->col;
    r = (row *)(void *)p->rows.p, end = n = row_no(p) + 1;
    if (p->o.err || p->rows.err) goto out; /* the next time, perhaps */
    if (n > e->rows) { /* those around the cursor */
        top = MIN(MAX(p->row - e->rows / 2, 0), n - e->rows);
        end = top + e->rows;
    }
    ash_i_puts(&o, "\x1b[?25l\r");
    if (up) ash_i_fmt(&o, "\x1b[%dA", up);
    for (i = top; i < end; i++) {
        const size_t a = r[i].at, z = i + 1 < n ? r[i + 1].at : p->o.n;
        ash_i_put(&o, ash_i_str(&p->o) + a, z - a);
        if (r[i].w < cols) ash_i_puts(&o, i + 1 < end ? "\x1b[K" : "\x1b[J");
        if (i == from && put_right(e, &o, r[i].w, cols)) r[i].w = cols - 1;
        if (i + 1 < end && !(r[i].soft && r[i + 1].w && top == 0 && end == n)) ash_i_puts(&o, "\r\n");
    }
    if (end - 1 > p->row) ash_i_fmt(&o, "\x1b[%dA", end - 1 - p->row);
    ash_i_putc(&o, '\r');
    if (p->at) ash_i_fmt(&o, "\x1b[%dC", p->at);
    ash_i_puts(&o, "\x1b[?25h");
    if (o.err) goto out;
    e->t.show(e->t.ctx, o.p, o.n);
    e->row = p->row - top, e->cols = cols;
    if (top) memmove(p->rows.p, p->rows.p + (size_t)top * sizeof *r, p->rows.n - (size_t)top * sizeof *r);
    ash_i_bfree(&e->was);
    e->was = p->rows;
    memset(&p->rows, 0, sizeof p->rows);
    ((row *)(void *)e->was.p)[e->row].w = p->at;
out:
    ash_i_bfree(&o);
    ash_i_bfree(&p->o);
    ash_i_bfree(&p->rows);
}
static void put_menu(page *p) {
    ash_edit *const e = p->e;
    int wide = 0, across, down, lines, room, first, i, k;
    if (!e->fn) return;
    marked(p);
    for (i = 0; i < (int)e->fn; i++) wide = MAX(wide, e->f[i]->w);
    wide = MIN(wide + 2, p->cols - 1);
    across = MAX((p->cols - 1) / MAX(wide, 1), 1);
    e->down = down = ((int)e->fn + across - 1) / across;
    room = MAX(e->rows - row_no(p) - 1, 2);
    lines = down > room ? room - 1 : down;
    first = e->pick < 0 ? 0 : MAX(0, MIN((int)e->pick % down - lines / 2, down - lines));
    for (i = first; i < first + lines; i++) {
        next_row(p, 0);
        for (k = i; k < (int)e->fn; k += down) {
            const found *const f = e->f[k];
            const char *s = f->s, *const end = s + strlen(s);
            const int from = p->col;
            paint(p, k == e->pick ? X_PICK : f->type == 'd' ? X_DIR : X_PLAIN);
            while (s < end && p->col + 2 < p->cols) {
                const char *const at = s;
                const uint32_t c = ash_i_char(&s, end);
                glyph(p, at, (size_t)(s - at), c == '\t' ? 1 : c);
            }
            if (f->type == 'd') cell(p, "/", 1, 1);
            paint(p, X_PLAIN);
            while (k + down < (int)e->fn && p->col < from + wide) cell(p, " ", 1, 1);
        }
    }
    if (lines < down) {
        ash_buf b = {0};
        next_row(p, 0);
        ash_i_fmt(&b, "%d-%d / %d", first + 1, first + lines, down);
        paint(p, X_NOTE);
        for (i = 0; i < (int)b.n; i++) cell(p, b.p + i, 1, 1);
        ash_i_bfree(&b);
    }
}
/* the prompt, a line with its cursor, what is suggested behind it, the menu */
static void draw(ash_edit *e, const char *ps, const char *s, size_t n, size_t at, const char *more) {
    page p;
    uint8_t *a = NULL;
    int from;
    memset(&p, 0, sizeof p);
    p.e = e;
    e->t.size(e->t.ctx, &p.cols, &e->rows);
    if (p.cols < 2) p.cols = 80;
    if (e->rows < 2) e->rows = 24;
    next_row(&p, 0);
    put_prompt(&p, ps);
    from = row_no(&p);
    if (e->color && n && (a = (uint8_t *)ash_i_zalloc(n)) != NULL) {
        lexer x;
        memset(&x, 0, sizeof x);
        x.e = e, x.s = s, x.n = n, x.a = a;
        lex(&x);
    }
    put_text(&p, s, n, a, at);
    ash_i_free(a);
    if (more) {
        paint(&p, X_NOTE);
        put_text(&p, more, strcspn(more, "\n"), NULL, NO_WORD);
    }
    put_menu(&p);
    show(e, &p, from);
}

/* ------------------------------------------------------------------ keys */

static int byte(ash_edit *e, int ms) {
    const int c = e->ahead;
    e->ahead = KEY_NONE;
    return c != KEY_NONE ? c : e->t.key(e->t.ctx, ms);
}
static int one_of(const char *s, int c, int first) { /* first for the first of s, and so on */
    const char *const q = c ? strchr(s, c) : NULL;
    return q ? first + (int)(q - s) : K_OTHER_KEY;
}
static int key(ash_edit *e) { /* a character's first byte, a control character, K_*, KEY_END or KEY_NONE */
    int c = byte(e, -1), v[2] = {0, 0}, i = 0;
    if (c != 27) return c;
    c = byte(e, 50);
    if (c < 4 || c == 27) return e->ahead = c, K_ESC; /* 3 may be a signal: it is not to be lost */
    if (c != '[' && c != 'O') {
        c = c == '\n' ? '\r' : c == 8 ? 127 : c < 128 ? TO_LOWER(c) : 0;
        return one_of("fbd\177\r", c, K_WRIGHT);
    }
    for (c = byte(e, 50); c >= 0x20 && c < 0x40; c = byte(e, 50)) {
        if (c == ';') i = 1;
        else if (IS_DIGIT(c) && v[i] < 1000) v[i] = v[i] * 10 + c - '0';
    }
    if (c < 4) return e->ahead = c, K_OTHER_KEY;
    if (c == '~') c = v[0] == 200 ? 2 : v[0] < 9 ? "\0H\0\1F\0\0HF"[v[0]] : 0;
    if (v[1] > 2 && (i = one_of("CD\1", c, K_WRIGHT)) != K_OTHER_KEY) return i; /* with Alt or Ctrl */
    return one_of("ABCDHFZ\1\2", c, K_UP);
}
static int idle(ash_edit *e) { /* nothing more has been typed: it is worth showing something */
    if (e->ahead == KEY_NONE) e->ahead = e->t.key(e->t.ctx, 0);
    return e->ahead == KEY_NONE;
}
static void tell(ash_edit *e, const char *s) { e->t.show(e->t.ctx, s, strlen(s)); }
/* the rest of a character behind its first byte c */
static size_t character(ash_edit *e, int c, char s[4]) {
    const size_t want = c < 0xc0 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    size_t n = 1;
    s[0] = (char)c;
    while (n < want) {
        c = byte(e, 50);
        if (c < 0x80 || c > 0xbf) {
            e->ahead = c;
            break;
        }
        s[n++] = (char)c;
    }
    return n;
}
/* bytes from..to of the line become these; the cursor is behind them */
static void change(ash_edit *e, size_t from, size_t to, const char *s, size_t n) {
    ash_buf *const b = &e->b;
    if (b->n - (to - from) + n > LINE_MOST || ash_i_room(b, n + 1)) return;
    memmove(b->p + from + n, b->p + to, b->n - to + 1);
    if (n) memcpy(b->p + from, s, n);
    b->n += n - (to - from), e->at = from + n;
}
static void insert(ash_edit *e, const char *s, size_t n) { change(e, e->at, e->at, s, n); }
static void take(ash_edit *e, const char *s) { change(e, 0, e->b.n, s, strlen(s)); }
static void kill(ash_edit *e, size_t from, size_t to) {
    if (from == to) return;
    again(&e->cut);
    ash_i_put(&e->cut, e->b.p + from, to - from);
    change(e, from, to, "", 0);
}
static size_t next_char(const ash_buf *b, size_t at) {
    uint32_t c;
    const int k = at < b->n ? ash_i_utf8(b->p + at, b->n - at, &c) : 0;
    at += at < b->n ? (size_t)MAX(k, 1) : 0;
    while (at < b->n && ash_i_utf8(b->p + at, b->n - at, &c) && c >= 32 && !ash_i_width(c)) at += c < 0x800 ? 2 : 3; /* what is on top of it goes with it */
    return at;
}
static size_t last_char(const ash_buf *b, size_t at) {
    uint32_t c;
    do {
        if (!at) return 0;
        at = ash_i_back(b->p, at);
        ash_i_utf8(b->p + at, b->n - at, &c);
    } while (at && c >= 0x300 && !ash_i_width(c));
    return at;
}
static int in_word(char c) { return IS_NAME(c) || (uint8_t)c >= 128; }
static size_t next_word(const ash_buf *b, size_t at) {
    while (at < b->n && !in_word(b->p[at])) at++;
    while (at < b->n && in_word(b->p[at])) at++;
    return at;
}
static size_t last_word(const ash_buf *b, size_t at, int blanks) {
#define IN_WORD(c) (blanks ? (c) != ' ' && (c) != '\n' : in_word(c))
    while (at && !IN_WORD(b->p[at - 1])) at--;
    while (at && IN_WORD(b->p[at - 1])) at--;
    return at;
}
/* What is pasted is text: no line of it runs before Enter. Newlines and tabs stay, other controls do not. KEY_NONE; or 3, ^C or a
 * signal: then nothing of it stays, nor of what is still on its way and would be typed at the next prompt. */
static int paste(ash_edit *e) {
    ASH_TABLE(char) END[] = "\x1b[201~";
    ash_buf t = {0};
    size_t i, k, m = 0, n = 0;
    int c, r = KEY_NONE;
    t.max = LINE_MOST;
    while (m < 6 && (c = byte(e, r == 3 ? 200 : -1)) != KEY_END) {
        if (c == 3) r = 3;
        else if (c != KEY_NONE) ash_i_putc(&t, c), n++, m = c == END[m] ? m + 1 : c == END[0];
        else if (r == 3) break;
    }
    if (m < 6 && c == KEY_END) e->ahead = c;
    if (r != 3 && !t.err && t.n == n) { /* all of it, or nothing */
        for (i = k = 0; i < n - m; i++) {
            c = t.p[i];
            if (c == '\r') c = i + 1 < n && t.p[i + 1] == '\n' ? 0 : '\n';
            if ((uint8_t)c >= 32 || c == '\n' || c == '\t') t.p[k++] = (char)c;
        }
        while (k && t.p[k - 1] == '\n') k--;
        insert(e, ash_i_str(&t), k);
    }
    ash_i_bfree(&t);
    return r;
}

/* ------------------------------------------------------------------ completion */

typedef struct target { /* the word that is completed */
    size_t from;  /* where in the line */
    ash_buf head; /* what stays in front of a name: directories, as they were typed */
    ash_buf lit;  /* the word without its quotes */
    size_t base;  /* where the name begins in it */
    char q, open; /* the quote around the name; it was there already in head */
} target;

static void add_name(ash_edit *e, const target *t, const char *s, char type) {
    const size_t n = strlen(s), k = t->lit.n - t->base;
    found *f;
    const char *q, *end;
    if (n < k || !same_n(s, ash_i_str(&t->lit) + t->base, k) || e->fn >= FOUND_MOST) return;
    if (e->fn == e->fcap) {
        const size_t cap = e->fcap ? e->fcap * 2 : 64;
        found **const v = (found **)ash_i_realloc(e->f, cap * sizeof *v);
        if (!v) return;
        e->f = v, e->fcap = cap;
    }
    if (!(f = (found *)ash_i_anew(&e->tmp, sizeof *f)) || !(f->s = ash_i_adup(&e->tmp, s, n))) return;
    f->type = type, f->w = type == 'd';
    for (q = f->s, end = q + n; q < end;) {
        const uint32_t c = ash_i_char(&q, end);
        f->w += c < 32 || c == 127 ? 2 : c >= ASH_BAD_CHAR ? 1 : ash_i_width(c);
    }
    e->f[e->fn++] = f;
}
static void add_table(ash_edit *e, const target *t, const ash_tab *tab) {
    uint32_t i;
    for (i = 0; i < tab->cap; i++)
        if (tab->s[i]) add_name(e, t, tab->s[i]->name, 'x');
}
static void add_files(ash_edit *e, const target *t, int only_dirs) {
    ash_shell *const sh = e->sh;
    ash_buf dir = {0};
    ash_dir *d;
    ash_ent x;
    const char *s = ash_i_str(&t->lit);
    size_t n = t->base, k;
    if (n && !t->q && t->head.p && *t->head.p == *s && (*s == '~' || *s == '$')) { /* ~/x, $HOME/x */
        const size_t skip = *s == '~' ? 1 : 1 + strspn(s + 1, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789");
        char *const name = ash_i_dup(*s == '~' ? "HOME" : s + 1, *s == '~' ? 4 : skip - 1);
        const char *const v = name && s[skip] == '/' ? ash_i_get(sh, name) : NULL;
        if (v) ash_i_puts(&dir, v), s += skip, n -= skip;
        ash_i_free(name);
    }
    ash_i_put(&dir, s, n);
    if (!dir.n) ash_i_putc(&dir, '.');
    if (!dir.err && !ash_i_dir_open(sh, dir.p, &d)) {
        for (k = dir.n; e->fn < FOUND_MOST && ash_i_dir_next(d, &x) == 1;) {
            ash_stat st;
            if (*x.name == '.' && (t->lit.n == t->base || t->lit.p[t->base] != '.')) continue;
            if (t->lit.n > t->base && !same_n(x.name, t->lit.p + t->base, MIN(t->lit.n - t->base, strlen(x.name) + 1))) continue;
            if (!x.type || x.type == 'l') {
                ash_i_push_name(&dir, x.name);
                x.type = !dir.err && !ash_i_stat(sh, dir.p, 1, &st) ? st.type : 'f';
                if (dir.p) dir.p[dir.n = k] = 0;
            }
            if (x.type == 'd' || !only_dirs) add_name(e, t, x.name, x.type);
        }
        ash_i_dir_close(d);
    }
    ash_i_bfree(&dir);
}
static int by_found(const void *a, const void *b, void *ctx) {
    (void)ctx;
    return strcmp(((const found *)a)->s, ((const found *)b)->s);
}
/* a name in place of the word at the cursor, quoted as that is; whole: that was all, something else follows */
static void put_found(ash_edit *e, const target *t, const found *f, int whole) {
    const char *s = f->s;
    ash_buf b = {0};
    ash_i_put(&b, ash_i_str(&t->head), t->head.n);
    if (t->q && !t->open) ash_i_putc(&b, t->q);
    if (f->type == '$') ash_i_puts(&b, s);
    else if (!t->q && *s) ash_i_quote(&b, s, '\\');
    else
        for (; *s; s++) {
            if (t->q == '\'' && *s == '\'') ash_i_puts(&b, "'\\'");
            else if (t->q == '"' && strchr("\"\\$`", *s)) ash_i_putc(&b, '\\');
            ash_i_putc(&b, *s);
        }
    if (whole && f->type == 'd') {
        ash_i_putc(&b, '/');
    } else if (whole) {
        if (t->q) ash_i_putc(&b, t->q);
        if (e->b.p[e->at] != ' ') ash_i_putc(&b, ' ');
    }
    if (!b.err) change(e, t->from, e->at, b.p, b.n);
    ash_i_bfree(&b);
}
static void draw_line(ash_edit *e, const char *more) { draw(e, ash_i_str(&e->ps), ash_i_str(&e->b), e->b.n, e->at, more); }
/* the menu below the line; the key that ends it, when it is for somebody else */
static int choose(ash_edit *e, const target *t) {
    ash_buf was = {0};
    const size_t at = e->at;
    const ptrdiff_t n = (ptrdiff_t)e->fn;
    int k, r = KEY_NONE;
    ash_i_put(&was, ash_i_str(&e->b), e->b.n);
    for (e->pick = -1;;) {
        ptrdiff_t p = e->pick;
        if (idle(e)) draw_line(e, NULL);
        k = key(e);
        if (k == KEY_NONE) continue;
        if (k == '\t' || k == K_DOWN) p = p + 1 < n ? p + 1 : 0;
        else if (k == K_BACKTAB || k == K_UP) p = p > 0 ? p - 1 : n - 1;
        else if (k == K_RIGHT && p >= 0) p = p + e->down < n ? p + e->down : p % e->down;
        else if (k == K_LEFT && p >= 0) p = p >= e->down ? p - e->down : p + (n - 1 - p) / e->down * e->down;
        else break;
        e->pick = p;
        put_found(e, t, e->f[p], 0);
    }
    if (k == '\r' || k == '\n') {
        if (e->pick >= 0) put_found(e, t, e->f[e->pick], 1);
        else r = k;
    } else if (k == K_ESC || k == CTRL('g')) {
        if (!was.err) take(e, ash_i_str(&was)), e->at = at;
    } else {
        r = k;
    }
    ash_i_bfree(&was);
    return r;
}
static int complete(ash_edit *e) { /* a key that is still to be looked at, or KEY_NONE */
    const char *const s = ash_i_str(&e->b);
    lexer x;
    target t;
    size_t i, k, n;
    int r = KEY_NONE, slash = 0;
    memset(&x, 0, sizeof x);
    memset(&t, 0, sizeof t);
    x.e = e, x.s = s, x.n = e->at;
    lex(&x);
    t.from = x.w.word == NO_WORD ? e->at : x.w.word;
    for (i = t.from; i < e->at; i++) /* x=FILE, --option=FILE */
        if (s[i] == '=' && x.w.plain) t.from = i + 1, x.w.first = 0;
    for (i = k = t.from; i < e->at; i++) {
        const char c = s[i];
        if (t.q != '\'' && c == '\\' && i + 1 < e->at && (!t.q || strchr("\"\\$`", s[i + 1]))) ash_i_putc(&t.lit, s[++i]);
        else if (t.q ? c == t.q : c == '\'' || c == '"') t.q = t.q ? 0 : c;
        else if (ash_i_putc(&t.lit, c), c == '/') k = i + 1, t.base = t.lit.n, t.open = t.q, slash = 1;
    }
    if (t.open && !t.q) t.q = t.open;
    ash_i_put(&t.head, s + t.from, k - t.from);
    e->fn = 0, e->pick = -1;
    if (t.lit.n && *t.lit.p == '$' && !slash && t.q != '\'' && strspn(t.lit.p + 1, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_0123456789") == t.lit.n - 1) {
        const ash_tab *const v = &e->sh->vars;
        t.base = 1;
        ash_i_putc(&t.head, '$');
        for (i = 0; i < v->cap; i++)
            if (v->s[i] && !(v->s[i]->flags & V_UNSET)) add_name(e, &t, v->s[i]->name, '$');
    } else if (x.w.first && !x.w.file && !slash) {
        const ash_bi *b;
        if (t.lit.n) {
            for (i = 0; (b = ash_i_builtin_at(i)) != NULL; i++) add_name(e, &t, ash_i_bi_name(b), 'x');
            add_table(e, &t, &e->sh->fns);
            add_table(e, &t, &e->sh->aliases);
            names_load(e);
            for (i = 0; i < e->names_n; i++) add_name(e, &t, e->names[i], 'x');
            if (e->sh->shopts & S_AUTOCD) add_files(e, &t, 1);
        }
    } else {
        add_files(e, &t, x.cmd_n == 2 && !memcmp(s + x.cmd, "cd", 2));
    }
    if (e->fn && ash_i_sort((void **)e->f, e->fn, by_found, NULL)) e->fn = 0;
    for (i = k = 0; i < e->fn; i++)
        if (!k || !same_path(e->f[k - 1]->s, e->f[i]->s)) e->f[k++] = e->f[i];
    e->fn = k;
    if (t.lit.err || t.head.err) e->fn = 0;
    if (e->fn == 1) {
        put_found(e, &t, e->f[0], 1);
    } else if (e->fn) {
        const char *const f = e->f[0]->s;
        found common;
        common.type = e->f[0]->type == '$' ? '$' : 'f', common.w = 0;
        for (i = 1, n = strlen(f); i < e->fn; i++) {
            for (k = 0; k < n && e->f[i]->s[k] && same_n(f + k, e->f[i]->s + k, 1); k++) {
            }
            n = k;
        }
        while (n && ((uint8_t)f[n] & 0xc0) == 0x80) n--;
        if (n > t.lit.n - t.base && (common.s = ash_i_adup(&e->tmp, f, n)) != NULL) put_found(e, &t, &common, 0);
        r = choose(e, &t);
    }
    e->fn = 0;
    ash_i_afree(&e->tmp);
    ash_i_bfree(&t.lit);
    ash_i_bfree(&t.head);
    return r;
}

/* ------------------------------------------------------------------ looking for an earlier line */

typedef struct query {
    ash_buf q, low; /* what was typed; the same in small letters, a NUL behind every word */
    char *word[32];
    int n;
    ash_buf tmp;
} query;
/* the first at or in front of `from` (step -1), or behind it (1), that has all words; h.n: none */
static size_t look(const ash_edit *e, query *q, size_t from, int step) {
    const hist *const h = &e->h;
    size_t i;
    for (i = from; i < h->n; i += (size_t)(ptrdiff_t)step)
        if (has_all(h->v[i], q->word, q->n, &q->tmp)) return i;
    return h->n;
}
static void split(query *q) {
    char *s;
    lower(&q->low, ash_i_str(&q->q));
    for (q->n = 0, s = q->low.p; s && *s && q->n < (int)COUNT(q->word);) {
        s += strspn(s, " ");
        if (!*s) break;
        q->word[q->n++] = s;
        s += strcspn(s, " ");
        if (*s) *s++ = 0;
    }
}
static int search(ash_edit *e) { /* the line is what was found, or as it was; a key as complete() gives it */
    query q;
    const size_t none = e->h.n;
    size_t hit = none, i;
    int k, r = KEY_NONE;
    memset(&q, 0, sizeof q);
    for (;;) {
        char s[4];
        const char *const line = hit < none ? e->h.v[hit] : "";
        if (idle(e)) {
            ash_buf p = {0};
            const size_t right = e->right.n;
            e->right.n = 0;
            ash_i_fmt(&p, "(%sreverse-i-search) '%s': ", q.q.n && hit == none ? "failed " : "", ash_i_str(&q.q));
            draw(e, ash_i_str(&p), line, strlen(line), strlen(line), NULL);
            e->right.n = right;
            ash_i_bfree(&p);
        }
        k = key(e);
        if (k == KEY_NONE) continue;
        if (k == CTRL('r') || k == K_UP) {
            for (i = hit < none ? hit - 1 : none - 1; (i = look(e, &q, i, -1)) < none && hit < none && !strcmp(e->h.v[i], line); i--) {
            }
            if (i < none) hit = i;
        } else if (k == CTRL('s') || k == K_DOWN) {
            for (i = hit + 1; hit < none && (i = look(e, &q, i, 1)) < none && !strcmp(e->h.v[i], line); i++) {
            }
            if (hit < none && i < none) hit = i;
        } else if (k == 127 || k == 8) {
            if (q.q.n) q.q.p[q.q.n = ash_i_back(q.q.p, q.q.n)] = 0;
            split(&q);
            hit = q.n ? look(e, &q, none - 1, -1) : none;
        } else if (k >= 32 && k < K_ESC) {
            const size_t n = character(e, k, s);
            uint32_t c;
            if (q.q.n < 1000 && ash_i_utf8(s, n, &c) == (int)n && (c < 127 || c >= 160)) ash_i_put(&q.q, s, n);
            split(&q);
            hit = q.n ? look(e, &q, hit < none ? hit : none - 1, -1) : none;
        } else {
            break;
        }
    }
    if (k != K_ESC && k != CTRL('g')) {
        if (hit < none) take(e, e->h.v[hit]);
        if (k != '\t' && k != K_RIGHT) r = k;
    }
    ash_i_bfree(&q.q);
    ash_i_bfree(&q.low);
    ash_i_bfree(&q.tmp);
    return r;
}

/* ------------------------------------------------------------------ a line */

/* the rest of the last line that begins as this one does */
static const char *suggest(const ash_edit *e) {
    const ash_buf *const b = &e->b;
    size_t i;
    if (!b->n || e->at < b->n || memchr(b->p, '\n', b->n)) return NULL;
    for (i = e->h.n; i--;)
        if (!strncmp(e->h.v[i], b->p, b->n) && e->h.v[i][b->n]) return e->h.v[i] + b->n;
    return NULL;
}
static void go_history(ash_edit *e, int up) {
    if (up ? !e->hi : e->hi >= e->h.n) return;
    if (e->hi >= e->h.n) {
        e->hi = e->h.n;
        again(&e->mine);
        ash_i_put(&e->mine, ash_i_str(&e->b), e->b.n);
    }
    e->hi += up ? (size_t)-1 : 1;
    take(e, e->hi < e->h.n ? e->h.v[e->hi] : ash_i_str(&e->mine));
}
static int go_row(ash_edit *e, int up) { /* in a text of several lines; 0: there is none that way */
    const ash_buf *const b = &e->b;
    size_t from = e->at, to;
    int64_t w;
    while (from && b->p[from - 1] != '\n') from--;
    w = ash_i_widths(b->p + from, e->at - from);
    if (up) {
        if (!from) return 0;
        for (from--; from && b->p[from - 1] != '\n'; from--) {
        }
    } else {
        for (from = e->at; from < b->n && b->p[from] != '\n'; from++) {
        }
        if (from == b->n) return 0;
        from++;
    }
    for (to = from; to < b->n && b->p[to] != '\n' && ash_i_widths(b->p + from, to - from) < w; to = next_char(b, to)) {
    }
    e->at = to;
    return 1;
}
static int edit(ash_edit *e, int more) { /* 1: a line, 0: that was all, -1: forget it */
    ash_buf *const b = &e->b;
    int k = KEY_NONE;
    change(e, 0, 0, "", 0);
    e->hi = e->h.n;
    for (;;) {
        const char *const hint = suggest(e);
        size_t i = hint ? strlen(hint) : 0;
        if (b->err) return 1; /* the caller sees it */
        if (k == KEY_NONE) {
            if (idle(e)) draw_line(e, hint);
            k = key(e);
        }
        switch (k) {
            case KEY_NONE: continue;
            case KEY_END: return 0;
            case CTRL('c'):
                draw_line(e, NULL);
                tell(e, "^C");
                return -1;
            case '\r': case '\n': return 1;
            case CTRL('d'):
                if (!b->n && !more) return 0;
                /* fall through */
            case K_DEL: kill(e, e->at, next_char(b, e->at)); break;
            case 8: case 127:
                i = last_char(b, e->at);
                change(e, i, e->at, "", 0);
                break;
            case CTRL('a'): case K_HOME: e->at = 0; break;
            case CTRL('e'): case K_END:
                insert(e, hint, i);
                e->at = b->n;
                break;
            case CTRL('b'): case K_LEFT: e->at = last_char(b, e->at); break;
            case CTRL('f'): case K_RIGHT:
                if (hint) insert(e, hint, i);
                else e->at = next_char(b, e->at);
                break;
            case K_WRIGHT:
                if (hint) {
                    i = strspn(hint, " ");
                    insert(e, hint, i + strcspn(hint + i, " "));
                } else {
                    e->at = next_word(b, e->at);
                }
                break;
            case K_WLEFT: e->at = last_word(b, e->at, 0); break;
            case K_WDEL: kill(e, e->at, next_word(b, e->at)); break;
            case K_WBACK: kill(e, last_word(b, e->at, 0), e->at); break;
            case CTRL('w'): kill(e, last_word(b, e->at, 1), e->at); break;
            case CTRL('k'): kill(e, e->at, b->n); break;
            case CTRL('u'): kill(e, 0, e->at); break;
            case CTRL('y'): insert(e, ash_i_str(&e->cut), e->cut.n); break;
            case CTRL('l'):
                tell(e, "\x1b[2J\x1b[H");
                e->row = 0;
                ash_i_bfree(&e->was);
                break;
            case CTRL('p'): case K_UP: case CTRL('n'): case K_DOWN:
                i = k == K_UP || k == CTRL('p');
                if (!go_row(e, (int)i)) go_history(e, (int)i);
                break;
            case CTRL('r'):
                k = search(e);
                continue;
            case '\t':
                k = complete(e);
                continue;
            case K_PASTE:
                k = paste(e);
                continue;
            case K_NEWLINE: insert(e, "\n", 1); break;
            default:
                if (k >= 32 && k < K_ESC) {
                    char s[4];
                    i = character(e, k, s);
                    insert(e, s, i);
                }
        }
        k = KEY_NONE;
    }
}
/* a terminal that knows nothing of all this */
static int plain(ash_edit *e, ash_buf *b) {
    ash_shell *const sh = e->sh;
    const char *s;
    int r;
    for (s = ash_i_str(&e->ps); *s; s++)
        if (*s != 1 && *s != 2) e->t.show(e->t.ctx, s, 1);
    r = sh->fd[0] ? ash_i_read_to(sh, sh->fd[0], '\n', 0, 0, 1, b) : 0;
    if (b->n && b->p[b->n - 1] == '\r') b->n--;
    return r > 0 || b->n;
}
int ash_i_edit_line(ash_shell *sh, void *ctx, ash_buf *out, int more) {
    ash_edit *const e = (ash_edit *)ctx;
    const char *const term = ash_i_get(sh, "TERM");
    const int dumb = term && !strcmp(term, "dumb");
    ash_buf *const b = &e->b;
    int r, i;
    size_t k;
    if (more < 0) return e->t.raw(e->t.ctx, 2);
    if (!out) { /* it is complete: it runs now */
        hist_save(e);
        e->began = ash_i_mono(), e->ran = 1;
        return 0;
    }
    if (!e->loaded) hist_load(e), e->loaded = 1;
    ash_i_signals(sh); /* one that came since: its trap runs now, and what has none is over */
    if (sh->jump == J_EXIT) return -1;
    sh->jump = J_NONE;
    memset(e->seen, 0, sizeof e->seen);
    prompts(e, more);
    e->ran = 0, e->row = 0, b->err = 0;
    again(b);
    ash_i_bfree(&e->was);
    if (dumb || e->t.raw(e->t.ctx, 1)) {
        r = plain(e, b);
    } else {
        if (!more) { /* a row of its own, wherever the last command left the cursor */
            ash_buf t = {0};
            int cols = 0, rows;
            e->t.size(e->t.ctx, &cols, &rows);
            ash_i_puts(&t, "\x1b[?2004h\x1b[7m%\x1b[0m");
            for (i = 1; i < (cols < 2 ? 80 : cols); i++) ash_i_putc(&t, ' ');
            ash_i_puts(&t, "\r\x1b[K");
            if (!t.err) e->t.show(e->t.ctx, t.p, t.n);
            ash_i_bfree(&t);
        } else {
            tell(e, "\x1b[?2004h");
        }
        r = edit(e, more);
        if (r > 0) e->at = b->n, draw_line(e, NULL);
        tell(e, r || more ? "\x1b[?2004l\r\n" : "\x1b[?2004lexit\r\n");
        e->t.raw(e->t.ctx, 0);
    }
    if (r < 0) {
        sh->status = 130;
        ash_i_signals(sh);
        if (sh->jump != J_EXIT) sh->jump = J_NONE;
    }
    if (b->err) return out->err = b->err, 0;
    if (r <= 0) return r;
    hist_line(e, ash_i_str(b), b->n, more);
    ash_i_put(out, ash_i_str(b), b->n);
    ash_i_putc(out, '\n');
    for (k = 0; k < b->n; k++) r += b->p[k] == '\n';
    return r;
}
ash_edit *ash_i_edit_new(ash_shell *sh, const ash_term *t) {
    ash_edit *const e = (ash_edit *)ash_i_zalloc(sizeof *e);
    if (!e) return NULL;
    e->sh = sh, e->t = *t, e->ahead = KEY_NONE;
    ash_i_mutex_init(&e->m);
    sh->fam->reader = ash_i_edit_line, sh->fam->reader_ctx = sh->fam->edit = e;
    return e;
}
void ash_i_edit_free(ash_edit *e) {
    size_t i;
    if (!e) return;
    if (e->loaded) hist_save(e);
    e->sh->fam->reader = NULL, e->sh->fam->reader_ctx = e->sh->fam->edit = NULL;
    hist_free(&e->h);
    for (i = offsetof(ash_edit, b); i < offsetof(ash_edit, at); i += sizeof(ash_buf)) ash_i_bfree((ash_buf *)(void *)((char *)e + i));
    ash_i_free(e->names);
    ash_i_free(e->names_path);
    ash_i_afree(&e->names_mem);
    ash_i_afree(&e->tmp);
    ash_i_free(e->f);
    ash_i_mutex_free(&e->m);
    ash_i_free(e);
}
