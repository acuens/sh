/*
 * ash_glob.c - * ? [a-z] [[:alpha:]] against text, and against the names in directories. Characters
 * are UTF-8, a backslash takes the next one as it is. No recursion on the pattern: at worst the length
 * of the text times that of the pattern.
 */
#include "ash_internal.h"

/* a letter in its other case; what has none stays as it is */
static uint32_t fold(uint32_t c, int up) {
    ASH_TABLE(int16_t) R[][3] = {{'A', 26, 32}, {0xc0, 23, 32}, {0xd8, 7, 32}, {0x391, 17, 32}, {0x3a3, 7, 32}, {0x410, 32, 32}, {0x400, 16, 80}, {0x178, 1, 0xff - 0x178},
                                   {0x100, 56, 1}, {0x14a, 46, 1}, {0x139, 16, 1}, {0x179, 6, 1}}; /* by 1: pairs */
    size_t i;
    for (i = 0; i < COUNT(R); i++) {
        const uint32_t k = c - (uint32_t)(R[i][0] + (up && R[i][2] != 1 ? R[i][2] : 0));
        if (k < (uint32_t)R[i][1] && (R[i][2] != 1 || (int)(k & 1) == up)) return up ? c - (uint32_t)R[i][2] : c + (uint32_t)R[i][2];
    }
    return c;
}
uint32_t ash_i_lower(uint32_t c) { return fold(c, 0); }
uint32_t ash_i_upper(uint32_t c) { return fold(c, 1); }

/* letters as far as folding knows them; the rest of the planet counts as letters too */
unsigned ash_i_kind(uint32_t c) {
    if (c < 128) {
        if (IS_DIGIT(c)) return K_DIGIT;
        if (IS_ALPHA(c)) return (IS_LOWER(c) ? K_LOWER : K_UPPER) | ((c | 32) < 'g' ? K_HEX : 0);
        return c == ' ' ? K_BLANK : c == '\t' ? K_TAB : IS_SPACE(c) ? K_LINE : c < 32 || c == 127 ? K_CNTRL : K_PUNCT;
    }
    if (c < 0xa0) return K_CNTRL;
    if (c >= ASH_BAD_CHAR) return 0;
    if (c == 0x3000 || c == 0x1680 || c == 0x205f || (c >= 0x2000 && c < 0x200b && c != 0x2007)) return K_BLANK | K_OTHER;
    if (c == 0x2028 || c == 0x2029) return K_WRAP | K_OTHER;
    if (fold(c, 0) != c) return K_UPPER;
    if (fold(c, 1) != c || c == 0xdf) return K_LOWER;
    if (c == 0xaa || c == 0xb5 || c == 0xba || c >= 0xe000 || (c >= 0x2000 && c < 0x2010)) return K_OTHER;
    return c < 0xc0 || c == 0xd7 || c == 0xf7 || (c >= 0x2010 && c < 0x2e80) || (c > 0x3000 && c < 0x3021) ? K_PUNCT : K_LETTER;
}
int ash_i_class(const char *name, size_t n, uint32_t c) {
    ASH_TABLE(uint16_t) MASK[] = {
        K_UPPER | K_LOWER | K_LETTER, K_DIGIT, K_ALNUM, K_UPPER, K_LOWER, K_SPACE, K_BLANK | K_TAB, K_PUNCT, K_ALNUM | K_PUNCT | K_BLANK | K_OTHER,
        K_ALNUM | K_PUNCT | K_OTHER, K_CNTRL | K_TAB | K_LINE, K_DIGIT | K_HEX};
    const int i = ash_i_index("alpha\0digit\0alnum\0upper\0lower\0space\0blank\0punct\0print\0graph\0cntrl\0xdigit\0", name, n);
    return i < 0 ? -1 : (ash_i_kind(c) & MASK[i]) != 0;
}

int ash_i_letter(int c) {
    ASH_TABLE(char) L[] = ASH_LETTERS;
    const char *const p = c ? strchr(L, c) : NULL;
    return p ? (int)(p - L) + '\a' : 0;
}
unsigned ash_i_digit(int c) { return (unsigned)(IS_DIGIT(c) ? c - '0' : IS_ALPHA(c) ? (c | 32) - 'a' + 10 : 99); }
uint64_t ash_i_digits(const char **s, size_t n, unsigned base) {
    uint64_t v = 0;
    for (; n && ash_i_digit(**s) < base; n--, ++*s) v = v * base + ash_i_digit(**s);
    return v;
}
uint32_t ash_i_escape(const char **s, const char *e, int *plain) {
    const int ch = (uint8_t)**s, hex = ch == 'x';
    const char *q = *s + hex, *const from = q;
    uint32_t v = (uint32_t)ash_i_letter(ch);
    *plain = 0;
    if (v) return ++*s, v;
    v = (uint32_t)ash_i_digits(&q, (size_t)MIN(e - q, 3 - hex), hex ? 16 : 8) & 255;
    if (q > from) return *s = q, v < 128 ? v : ASH_BAD_CHAR + v;
    *plain = 1;
    return ash_i_char(s, e);
}
/* p behind [: whether c is in it (0, 1), and where it ends; below 0: it is wrong. M_RUST and M_ESC together are what jq has: of
 * [: . = only the name of a class is more than its characters */
int ash_i_bracket(const char **at, const char *e, uint32_t c, int how) {
    const char *p = *at, *q;
    const int glob = how & M_GLOB, jq = how & M_RUST && how & M_ESC, neg = p < e && (*p == '^' || (glob && *p == '!'));
    const uint32_t lo = how & M_NOCASE ? ash_i_lower(c) : c, up = how & M_NOCASE ? ash_i_upper(c) : c;
    int in = 0, k, open = 0; /* open: a bit for each of : . = that nothing ends */
    for (p += neg, q = p;;) {
        uint32_t v[2];
        int n = 0;
        if (p >= e) return -1;
        if (*p == ']' && p != q) break;
        if (how & M_RUST && *p == '\\' && p + 1 < e && IS_ALPHA(p[1]) && (!jq || strchr("dDsSwW", p[1]))) { /* \d \s \w and their opposites; \n is in no line */
            k = (p[1] | 32) == 'd' ? K_DIGIT : (p[1] | 32) == 's' ? K_SPACE : (p[1] | 32) == 'w' ? K_ALNUM : 0;
            in |= !(ash_i_kind(c) & (unsigned)k || (k == K_ALNUM && c == '_')) == IS_UPPER(p[1]);
            p += 2;
            continue;
        }
        do {
            const char kind = p + 1 < e && *p == '[' ? p[1] : 0;
            q = NULL;
            if ((kind == ':' || (!jq && (kind == '.' || kind == '='))) && !(open >> (kind & 7) & 1)) {
                for (q = p + 2; q + 1 < e && (*q != kind || q[1] != ']') && (!jq || IS_ALPHA(*q)); q++) {
                }
                if (q + 1 >= e || *q != kind || q[1] != ']') {
                    if (!glob && !jq) return -1;
                    q = NULL, open |= !jq << (kind & 7);
                }
            }
            if (q && kind == ':') {
                p += 2;
                k = ash_i_class(p, (size_t)(q - p), c);
                if (k < 0 && !glob) return -2;
                if (how & M_RUST && !jq && c > 127) k = 0; /* these are of ASCII alone */
                else if (k > 0 || ash_i_class(p, (size_t)(q - p), lo) > 0 || ash_i_class(p, (size_t)(q - p), up) > 0) in = 1;
                p = q + 2;
                if (n || (!jq && p + 1 < e && *p == '-' && p[1] != ']')) return -4;
                v[0] = 1, v[1] = 0, n = 2;
                break;
            }
            if (q) {
                p += 2;
                v[n] = ash_i_char(&p, q);
                if (p != q) return -3;
                p = q + 2;
            } else {
                const int esc = *p == '\\' && p + 1 < e;
                if (esc && how & (M_GLOB | M_RUST | M_ESC)) p++;
                k = esc && how & M_RUST;
                if (esc && how & M_ESC) v[n] = ash_i_escape(&p, e, &k), k = k && jq;
                else v[n] = ash_i_char(&p, e);
                if (k && v[n] < 128 && IS_ALNUM(v[n])) return -4;
            }
        } while (!n++ && p + 1 < e && *p == '-' && p[1] != ']' && p++);
        if (n == 1) v[1] = v[0];
        if ((v[0] <= lo && lo <= v[1]) || (v[0] <= up && up <= v[1])) in = 1;
        if (n == 2 && v[1] < v[0] && v[1] && !glob) return -4;
    }
    *at = p + 1;
    return in != neg;
}
/* the item at *p, anything but a *, in a pattern up to e: whether it takes c. *p is behind it then. */
static int one(const char **p, const char *e, uint32_t c, int nocase) {
    const char *q = *p + 1;
    int ok = **p == '?' ? 1 : **p == '[' ? ash_i_bracket(&q, e, c, nocase | M_GLOB) : -1;
    if (ok < 0) {
        uint32_t d;
        q -= **p != '\\' || q == e;
        d = ash_i_char(&q, e);
        ok = c == d || (nocase && ash_i_lower(c) == ash_i_lower(d));
    }
    *p = q;
    return ok;
}

int ash_i_match_n(ash_shell *sh, const char *p, const char *s, size_t n, int flags) {
    const char *const e = s + n, *const end = strchr(p, 0), *star = NULL, *from = NULL;
    size_t work = 0;
    if (flags & M_PERIOD && n && *s == '.' && *p != '.' && !(*p == '\\' && p[1] == '.')) return 0;
    while (s < e) {
        const char *q = p, *t = s;
        if (*p == '*') {
            while (*p == '*') p++;
            if (!*p) return 1;
            star = p, from = s;
            continue;
        }
        work += *p == '[' ? (size_t)(end - p) : 1;
        if (work > 4095) {
            if (ash_i_spend(sh, work >> 2)) return 0;
            work = 0;
        }
        if (*p && one(&q, end, ash_i_char(&t, e), flags & M_NOCASE)) {
            p = q, s = t;
        } else if (star) {
            p = star;
            ash_i_char(&from, e);
            s = from;
        } else {
            return 0;
        }
    }
    while (*p == '*') p++;
    return !*p;
}
int ash_i_match(ash_shell *sh, const char *p, const char *s, int flags) { return ash_i_match_n(sh, p, s, strlen(s), flags); }

typedef struct item {
    const char *at, *end;
    int on; /* the items in front of this one (seen from the end: behind it) match what was read */
} item;
/* b: what p consists of, for the next call with the same p; empty in the first one */
ptrdiff_t ash_i_match_part(ash_shell *sh, const char *p, const char *s, size_t n, int end, int longest, ash_buf *b) {
    const char *const e = strchr(p, 0);
    item x, *v;
    size_t m, k, i = end ? n : 0;
    ptrdiff_t best = -1;
    int live = 1;
    if (!b->n) {
        do {
            if (*p == '[' && ash_i_spend(sh, (size_t)(e - p))) return -1;
            x.at = p;
            one(&p, e, 0, 0);
            x.end = p;
            ash_i_put(b, &x, sizeof x);
        } while (*x.at);
    }
    if (b->err) return -1;
    v = (item *)(void *)b->p;
    m = b->n / sizeof x - 1;
    for (k = 0; k <= m; k++) v[k].on = !k || (v[k - 1].on && *v[end ? m - k : k - 1].at == '*');
    for (;;) {
        const size_t from = i;
        const char *t;
        uint32_t c;
        int was = v[0].on;
        if (v[m].on) {
            best = (ptrdiff_t)(end ? n - i : i);
            if (!longest) break;
        }
        if (!live || i == (end ? 0 : n)) break;
        if (ash_i_spend(sh, (size_t)(e - v->at) / 4 + 1)) return -1;
        if (end) i = ash_i_back(s, i);
        t = s + i;
        c = ash_i_char(&t, s + (end ? from : n));
        if (!end) i = (size_t)(t - s);
        for (v[0].on = live = 0, k = 0; k < m; k++) {
            const item *const it = v + (end ? m - 1 - k : k);
            const char *q = it->at;
            const int old = v[k + 1].on;
            v[k + 1].on = *q == '*' ? v[k].on || old : was && one(&q, it->end, c, 0);
            live |= v[k + 1].on;
            was = old;
        }
    }
    return best;
}

int ash_i_has_glob(ash_shell *sh, const char *p) {
    for (; *p; p++) {
        if (*p == '[' && ash_i_spend(sh, strlen(p))) break;
        const char *q = p + 1;
        if (*p == '*' || *p == '?' || (*p == '[' && ash_i_bracket(&q, strchr(q, 0), 'a', M_GLOB) >= 0)) return 1;
        if (*p == '\\' && !*++p) break;
    }
    return 0;
}
void ash_i_unescape(char *p) {
    char *d = p;
    for (; *p; p++) {
        if (*p == '\\' && p[1]) p++;
        *d++ = *p;
    }
    *d = 0;
}

/* ------------------------------------------------------------------ in directories */

typedef struct walk {
    ash_shell *sh;
    ash_buf path;
    char **v;
    int n, cap, err;
    size_t bytes;
    int inner; /* below a **: the directory itself has been named; 1: the one the pattern begins with */
    int globbed; /* there was a pattern in front */
    int depth;
    uint64_t *seen; /* where which ** has been, when there are several: each goes once through a directory */
    size_t seen_n, seen_cap;
} walk;

static void found(walk *w) {
    char *s;
    if (w->n == w->cap) {
        const int cap = w->cap ? w->cap * 2 : 32;
        char **v = (char **)ash_i_realloc(w->v, (size_t)cap * sizeof *v);
        if (!v) {
            w->err = 1;
            return;
        }
        w->v = v, w->cap = cap;
    }
    w->bytes += w->path.n + 1;
    if (w->path.err || !(s = ash_i_adup(&w->sh->mem, ash_i_str(&w->path), w->path.n))) w->err = 1;
    else w->v[w->n++] = s;
}

static int again(walk *w, const char *rest) {
    const uint64_t h = (ash_i_hash(ash_i_str(&w->path), w->path.n) + strlen(rest) * 4 + (uint64_t)w->inner) * UINT64_C(0x9e3779b97f4a7c15) | 1;
    size_t i;
    if (!strstr(rest, "**")) return 0; /* the last one */
    if (w->seen_n * 2 >= w->seen_cap) {
        const size_t cap = w->seen_cap ? w->seen_cap * 2 : 256;
        uint64_t *const t = (uint64_t *)ash_i_zalloc(cap * sizeof *t);
        if (!t) return w->err = 1;
        for (i = 0; i < w->seen_cap; i++)
            if (w->seen[i]) {
                size_t k = (size_t)(w->seen[i] >> 32) & (cap - 1);
                while (t[k]) k = (k + 1) & (cap - 1);
                t[k] = w->seen[i];
            }
        ash_i_free(w->seen);
        w->seen = t, w->seen_cap = cap, w->bytes += cap * 4;
    }
    for (i = (size_t)(h >> 32) & (w->seen_cap - 1); w->seen[i]; i = (i + 1) & (w->seen_cap - 1))
        if (w->seen[i] == h) return 1;
    w->seen[i] = h, w->seen_n++;
    return 0;
}
static void step(walk *w, const char *pat) {
    const size_t keep = w->path.n;
    size_t n = 0;
    char *comp;
    int glob, deep;
    if (w->depth >= ASH_MAX_TREE_DEPTH) return;
    while (*pat == '/') ash_i_putc(&w->path, *pat++);
    if (!*pat) {
        if (w->path.n) found(w);
        goto out;
    }
    while (pat[n] && pat[n] != '/') n += pat[n] == '\\' && pat[n + 1] && pat[n + 1] != '/' ? 2 : 1;
    if (w->err || !(comp = ash_i_dup(pat, n))) {
        w->err = 1;
        return;
    }
    pat += n, w->depth++;
    glob = ash_i_has_glob(w->sh, comp);
    deep = w->sh->shopts & S_GLOBSTAR && !strcmp(comp, "**");
    while (deep && !strncmp(pat, "/**", 3) && (!pat[3] || pat[3] == '/')) pat += 3; /* the same as one */
    if (!glob) {
        ash_stat st;
        ash_i_unescape(comp);
        ash_i_puts(&w->path, comp);
        if (!ash_i_stat(w->sh, ash_i_str(&w->path), *pat != 0, &st) && (!*pat || st.type == 'd')) step(w, pat);
    } else {
        ash_dir *d;
        ash_buf names = {0};
        const size_t base = w->path.n;
        const int inner = w->inner, lead = inner ? inner == 1 : !base, globbed = w->globbed;
        int e = deep && again(w, pat) ? E_LOOP : ash_i_dir_open(w->sh, base ? w->path.p : ".", &d);
        w->inner = 0, w->globbed = 1;
        if (deep && !*pat && base && !inner && !e) { /* dir/, or dir when that came from a pattern */
            while (globbed && w->path.n > 1 && w->path.p[w->path.n - 1] == '/') w->path.n--;
            found(w);
            w->path.n = base;
        }
        if (e == E_LOOP) *comp = 0;
        else if (deep && *pat) step(w, !base || w->path.p[base - 1] == '/' ? pat + 1 : pat); /* no directory at all */
        if (!e) {
            ash_ent t;
            const int fl = (w->sh->shopts & S_DOTGLOB ? 0 : M_PERIOD) | (w->sh->shopts & S_NOCASEGLOB ? M_NOCASE : 0);
            while ((e = ash_i_dir_next(d, &t)) > 0 && !ash_i_tick(w->sh, 1)) {
                if (*pat && t.type && t.type != 'd' && t.type != 'l') continue;
                if (!ash_i_match(w->sh, comp, t.name, fl)) continue;
                ash_i_putc(&names, t.type ? t.type : '?');
                ash_i_put(&names, t.name, strlen(t.name) + 1);
            }
            ash_i_dir_close(d);
            if (e < 0 || names.err || names.n > w->sh->fam->max_expand) w->err = 1;
        }
        for (n = 0; n < names.n && !w->err; n += strlen(names.p + n) + 1) {
            const char type = names.p[n];
            ash_stat st;
            w->path.n = base;
            ash_i_puts(&w->path, names.p + n + 1);
            if (deep) { /* this one, and below it */
                if (type == 'd' || (type == '?' && !ash_i_stat(w->sh, ash_i_str(&w->path), 0, &st) && st.type == 'd')) {
                    ash_buf below = {0};
                    ash_i_fmt(&below, "/**%s", pat);
                    if (!*pat) found(w);
                    if (below.err || w->path.n > 8192) w->err = below.err != 0;
                    else w->inner = lead ? 1 : 2, step(w, below.p), w->inner = 0;
                    ash_i_bfree(&below);
                } else if (!*pat) {
                    found(w);
                } else if ((!lead || !pat[strspn(pat, "/")]) && !ash_i_stat(w->sh, ash_i_str(&w->path), 1, &st) && st.type == 'd') {
                    step(w, pat); /* a link to a directory: it is one, but what is below it belongs elsewhere */
                }
            } else if (!*pat) {
                found(w);
            } else if (type == 'd' || (!ash_i_stat(w->sh, ash_i_str(&w->path), 1, &st) && st.type == 'd')) {
                step(w, pat);
            }
            if (w->bytes > w->sh->fam->max_expand) w->err = 1;
        }
        w->globbed = globbed;
        ash_i_bfree(&names);
    }
    ash_i_free(comp);
    w->depth--;
out:
    w->path.n = keep;
    if (w->path.p) w->path.p[keep] = 0;
}

static int by_name(const void *a, const void *b, void *ctx) {
    (void)ctx;
    return strcmp((const char *)a, (const char *)b);
}

int ash_i_glob(ash_shell *sh, const char *pat, ash_list *l) {
    walk w;
    const int n = l->n;
    int i;
    memset(&w, 0, sizeof w);
    w.sh = sh;
    step(&w, pat);
    if (w.path.err) w.err = 1;
    ash_i_bfree(&w.path);
    ash_i_free(w.seen);
    if (!w.err) w.err = ash_i_sort((void **)w.v, (size_t)w.n, by_name, NULL);
    for (i = 0; i < w.n && !w.err; i++)
        if (!i || strcmp(w.v[i], w.v[i - 1])) w.err = ash_i_add(sh, l, w.v[i]);
    ash_i_free(w.v);
    return w.err ? -1 : l->n - n;
}
