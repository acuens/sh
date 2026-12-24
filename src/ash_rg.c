/*
 * ash_rg.c - rg: lines of files that match, below directories, as ripgrep shows them. What .gitignore,
 * .ignore and .rgignore name is left out, and so are hidden and binary files. Fixed texts are looked for
 * by skipping through whole blocks; a regular expression only sees the lines that have a text it needs.
 * One thread, names in order: what `rg --sort path` prints.
 */
#include "ash_internal.h"

enum { MAX_LEVELS = 64, MAX_RULES = 4096, MAX_IGNORE = 256 << 10, MAX_GLOB = 4096, MAX_BRACES = 8 };
#define NOWHERE ((size_t)-1)

/* ------------------------------------------------------------------ options */

/* the letter, what it takes (- nothing, # a number, % a size, = a text), the long name; below space: no letter */
enum { O_FILES = 1, O_WITHOUT, O_MATCHES, O_JSON, O_TYPES, O_HEADING, O_FLAT, O_ALL, O_NOVCS, O_NOUP, O_ANYWHERE, O_COLOR, O_SIZE, O_SORT, O_MUTE, O_COLUMN, O_BINARY, O_NOTHING, O_SLASH };
ASH_TABLE(char) OPTS[] =
    "e=regexp\0" "f=file\0" "i-ignore-case\0" "s-case-sensitive\0" "S-smart-case\0" "F-fixed-strings\0" "w-word-regexp\0"
    "x-line-regexp\0" "v-invert-match\0" "n-line-number\0" "N-no-line-number\0" "H-with-filename\0" "I-no-filename\0"
    "l-files-with-matches\0" "\2-files-without-match\0" "c-count\0" "\3-count-matches\0" "\4-json\0" "o-only-matching\0"
    "q-quiet\0" "0-null\0" "A#after-context\0" "B#before-context\0" "C#context\0" "m#max-count\0" "d#max-depth\0"
    "\15%max-filesize\0" "g=glob\0" "t=type\0" "T=type-not\0" "\1-files\0" "\5-type-list\0" "\14=color\0" ".-hidden\0"
    "a-text\0" "\10-no-ignore\0" "\11-no-ignore-vcs\0" "\12-no-ignore-parent\0" "\13-no-require-git\0" "u-unrestricted\0"
    "\21-binary\0" "L-follow\0" "\6-heading\0" "\7-no-heading\0" "p-pretty\0" "\20-column\0" "\17-no-messages\0" "\16=sort\0"
    "j#threads\0" "\22-no-config\0" "\23=path-separator\0" "h-help\0" "V-version\0";
ASH_TABLE(char) GROUPS[] = "isS\0" "nN\0" "HI\0" "lc\2\3\4\0" "wx\0" "\6\7\0"; /* of each the last one counts */

ASH_TABLE(char) TYPES[] = /* as --type-list shows them */
    "c: *.[chH], *.[chH].in, *.cats\0"
    "cpp: *.[ChH], *.[ChH].in, *.[ch]pp, *.[ch]pp.in, *.[ch]xx, *.[ch]xx.in, *.cc, *.cc.in, *.hh, *.hh.in, *.inl\0"
    "css: *.css, *.scss\0" "go: *.go\0" "h: *.h, *.hh, *.hpp\0" "html: *.ejs, *.htm, *.html\0"
    "java: *.java, *.jsp, *.jspx, *.properties\0" "js: *.[cm]js, *.js, *.jsx, *.vue\0" "json: *.json, *.sarif, composer.lock\0"
    "make: *.mak, *.mk, Makefile.*, [Mm]akefile, [Mm]akefile.[ai][mn], [Gg][Nn][Uu]makefile, [Gg][Nn][Uu]makefile.[ai][mn]\0"
    "markdown,md: *.markdown, *.md, *.mdown, *.mdwn, *.mdx, *.mkd, *.mkdn\0" "py,python: *.py, *.pyi\0" "rust: *.rs\0"
    "sh: *.bash, *.[ckz]sh, *.sh, *.tcsh, *.env, *.[ck]shrc, *.bashrc, bashrc, .tcshrc, .bash_[lp]*, bash_[lp]*, .login, .logout, .profile, profile, .zlog[io]*, zlog[io]*, .zprofile, zprofile, .zsh[er]*, zsh[er]*\0"
    "toml: *.toml, Cargo.lock\0"
    "ts,typescript: *.[cm]ts, *.ts, *.tsx\0" "txt: *.txt\0" "yaml: *.yaml, *.yml\0";

typedef struct rule { /* a line of an ignore file, or -g */
    const char *p;    /* see W_* */
    size_t min;       /* bytes of what it matches, at least */
    uint8_t neg, dir, base; /* !x, x/, only the last name matters */
} rule;
typedef struct rules {
    rule *v;
    size_t n;
} rules;
typedef struct level { /* a directory and its ignore files, those that count more first */
    const struct level *up;
    size_t len; /* of its name in g->full, with the slash */
    int git;    /* a repository begins here */
    int in_git; /* here, or above */
    rules r[4];
} level;
typedef struct needle { /* a fixed text */
    const char *s;
    size_t n;
    int32_t next; /* one with the same byte at the end of the window */
} needle;
typedef struct kind {
    const char *t;
    int but; /* all but this one: -T */
} kind;

typedef struct rg { /* what is used most comes first: its offsets are short */
    ash_call *c;
    /* the file under way: s is what is held of it, with n bytes; it begins at off */
    const char *s;
    size_t n, shown, counted; /* shown: behind the last line printed; counted: up to there line is right */
    int64_t off, line, left, matches; /* left: lines to come behind a match */
    ash_buf *full, *tmp; /* the absolute path of what c->path names */
    const level *top;
    char mode;                 /* 0, l c or O_* */
    uint8_t gap, fresh, any;   /* lines were dropped since the last one printed; none was, of this file; one was, of any */
    uint8_t color, heading, names, numbers, context, icase;
    uint8_t sure;              /* a needle found is a match */
    uint8_t found, searched, upper, letters, wide;
    size_t work;               /* not yet counted as steps */
    uint8_t on[128];
    int64_t num[128];
    const char *name, *when;
    /* what is looked for */
    ash_buf *pat; /* a line each */
    size_t pats, flags; /* flags: bytes of the (?i) in front */
    ash_re *re;
    needle *need;
    size_t needs, window; /* window: bytes of the shortest one */
    /* where */
    kind *kinds;
    size_t kinds_n;
    uint8_t chosen, wanted; /* a -t, a -g without ! */
    rules over; /* -g */
    size_t rules_n, levels;
    const char *cwd;
    size_t cwd_n;
    int32_t head[256];
    uint32_t skip[256];
} rg;
#define ON(x) (g->on[(int)(x)])

static void spend(rg *g, size_t n) {
    if ((g->work += n) < 65536) return;
    if (ash_i_spend(g->c->sh, g->work)) ash_i_quit(g->c, 1);
    g->work = 0;
}
static void trouble(rg *g, const char *name, const char *why) {
    if (ON(O_MUTE)) g->c->st = 2;
    else ash_i_err(g->c, "%s: %s", name, why);
}
static void cannot(rg *g, const char *name, int e) { trouble(g, name, ash_i_errstr(e)); }

/* ------------------------------------------------------------------ globs, as in .gitignore */

/* A glob made ready: * inside a name, ** in front of a slash (any directories, or none), ** at the end, ?.
 * Then [ begins a set, and \ takes the next byte as it is. */
enum { W_STAR = 1, W_DEEP, W_ALL, W_ONE };

static int wild(rg *g, const rule *r, const char *s, const char *e) {
    const char *p = r->p, *const end = strchr(p, 0);
    const char *star = NULL, *from = NULL, *deep = NULL, *dir = NULL; /* to try again: behind the last one of each, and where in s */
    for (;;) {
        const char k = *p;
        spend(g, k == '[' ? strlen(p) : 8);
        if (k == W_ALL || (!k && s == e)) return 1;
        if (k == W_STAR) {
            star = ++p, from = s;
            continue;
        }
        if (k == W_DEEP) {
            deep = ++p, dir = s, star = NULL;
            continue;
        }
        if (k && s < e) {
            const char *t = p + 1;
            const uint8_t c = (uint8_t)*s;
            int ok = c != '/';
            if (k == '[') {
                ok = ok && ash_i_bracket(&t, end, c < 128 ? c : ASH_BAD_CHAR + c, M_GLOB) > 0; /* bytes, as in Git */
            } else if (k != W_ONE) {
                if (k == '\\') p = t++;
                ok = *p == *s;
            }
            if (ok) {
                if (*s == '/') star = NULL; /* the names in front are settled */
                p = t, s++;
                continue;
            }
        }
        if (star && from < e && *from != '/') {
            p = star, s = ++from;
        } else if (deep && (dir = (const char *)memchr(dir, '/', (size_t)(e - dir))) != NULL) {
            p = deep, s = ++dir, star = NULL;
        } else {
            return 0;
        }
    }
}
/* 0: nothing is said of this path, 1: it is left out, 2: it is not (!x) */
static int says(rg *g, const rules *rs, const char *path, int is_dir) {
    const char *const base = ash_i_base(path), *const e = strchr(base, 0);
    size_t i;
    for (i = rs->n; i-- > 0;) { /* the last one that matches */
        const rule *const r = &rs->v[i];
        const char *const s = r->base ? base : path;
        spend(g, 4);
        if ((is_dir || !r->dir) && (size_t)(e - s) >= r->min && wild(g, r, s, e)) return 1 + r->neg;
    }
    return 0;
}

static const char *join(rg *g, const char *a, size_t an, const char *b, size_t bn, const char *z, size_t zn) {
    char *const s = (char *)ash_i_xnew(g->c, an + bn + zn + 1);
    memcpy(s, a, an), memcpy(s + an, b, bn), memcpy(s + an + bn, z, zn);
    return s;
}
/* These give NULL, or what is wrong with it. */
static const char *element(const char **s, const char *e) { /* past one of it */
    const char *q = *s + 1;
    const char ch = **s;
    if (ch == '\\' && q++ >= e) return "dangling '\\'";
    if (ch == '[' && ash_i_bracket(&q, e, 'a', M_GLOB) < 0) return "unclosed character class; missing ']'";
    *s = q;
    return NULL;
}
static void add_rule(rg *g, rules *rs, rule r, const char *s, const char *e) {
    char *const code = (char *)ash_i_xnew(g->c, (size_t)(e - s) * 2 + 1), *d = code;
    char last = '/'; /* what is in front: so are the beginning and a W_DEEP */
    r.min = 0;
    while (s < e) {
        const char *const at = s;
        if (*s == '*') {
            while (s < e && *s == '*') s++;
            if (s - at == 2 && last == '/' && (s == e || *s == '/')) {
                if (s++ == e) *d++ = W_ALL, s = e;
                else if (d == code || d[-1] != W_DEEP) *d++ = W_DEEP;
            } else {
                *d++ = last = W_STAR;
            }
            continue;
        }
        element(&s, e);
        r.min++, last = 0;
        if (*at == '?') {
            *d++ = W_ONE;
        } else if (*at == '[') {
            memcpy(d, at, (size_t)(s - at));
            d += s - at;
        } else {
            last = s[-1];
            if ((uint8_t)last <= W_ONE || last == '[' || last == '\\') *d++ = '\\';
            *d++ = last;
        }
    }
    r.p = code;
    if (*code == W_DEEP && !strpbrk(code + 1, "/\2\3")) r.base = 1, r.p++;
    if (g->rules_n >= MAX_RULES) return;
    g->rules_n++;
    ash_i_xgrow(g->c, &rs->v, rs->n, sizeof r);
    rs->v[rs->n++] = r;
}
static const char *braces(rg *g, rules *rs, rule how, const char *s, const char *e, int depth) { /* {a,b}: a rule for each */
    const char *open = s, *part, *i, *close, *why;
    int in = 0;
    while (open < e && *open != '{') {
        if (*open == '}') return "unopened alternate group; missing '{'";
        if ((why = element(&open, e)) != NULL) return why;
    }
    if (open >= e) return add_rule(g, rs, how, s, e), (const char *)NULL;
    if (depth > MAX_BRACES) return "too many alternate groups";
    for (i = open;;) {
        if (i >= e) return "unclosed alternate group; missing '}'";
        if (*i == '{') in++;
        if (*i == '}' && !--in) break;
        if ((why = element(&i, e)) != NULL) return why;
    }
    for (close = i, i = part = open + 1; i <= close && g->rules_n < MAX_RULES; element(&i, e)) {
        if (*i == '{') in++;
        if (*i == '}' && i < close) in--;
        if (i == close || (*i == ',' && !in)) {
            const char *const t = join(g, s, (size_t)(open - s), part, (size_t)(i - part), close + 1, (size_t)(e - close - 1));
            if ((why = braces(g, rs, how, t, strchr(t, 0), depth + 1)) != NULL) return why;
            part = i + 1;
        }
    }
    return NULL;
}
static const char *add_glob(rg *g, rules *rs, const char *s, size_t n) { /* a line of an ignore file */
    rule r;
    const char *t;
    int here = 0;
    memset(&r, 0, sizeof r);
    if (!n || *s == '#') return NULL;
    if (n < 2 || s[n - 1] != ' ' || s[n - 2] != '\\')
        while (n && IS_SPACE(s[n - 1])) n--;
    if (n > 1 && *s == '\\' && (s[1] == '!' || s[1] == '#')) {
        s++, n--;
    } else {
        if (n && *s == '!') r.neg = 1, s++, n--;
        if (n && *s == '/') here = 1, s++, n--;
    }
    if (n && s[n - 1] == '/') {
        r.dir = 1, n--;
        if (n && s[n - 1] == '\\') n--;
    }
    if (!n) return NULL;
    if (n > MAX_GLOB) return "too long";
    t = here || memchr(s, '/', n) || (n == 2 && !memcmp(s, "**", 2)) ? "" : "**/"; /* a name is one in any directory */
    t = join(g, t, strlen(t), s, n, n > 2 && !memcmp(s + n - 3, "/**", 3) ? "/*" : "", n > 2 && !memcmp(s + n - 3, "/**", 3) ? 2 : 0); /* what is in it, not the directory */
    return braces(g, rs, r, t, strchr(t, 0), 0);
}

static void note(rg *g, int line, const char *why) { /* on the ignore file g->tmp; the status stays as it is */
    const int st = g->c->st;
    trouble(g, line ? ash_i_xfmt(g->c, "%s: line %d", g->tmp->p, line) : g->tmp->p, why);
    g->c->st = st;
}
/* an ignore file, dir[0..n) in front of its name */
static void load(rg *g, rules *rs, const char *dir, size_t n, const char *name) {
    ash_call *const c = g->c;
    ash_in *const in = &c->in;
    const char *s, *e;
    int bad, line = 0;
    g->tmp->n = 0;
    ash_i_put(g->tmp, dir, n);
    ash_i_push_name(g->tmp, name);
    if ((bad = ash_i_in_open(c, in, ash_i_xstr(c, g->tmp))) != 0) {
        if (bad != E_NOENT && bad != E_NOTDIR) note(g, 0, ash_i_errstr(bad));
        return;
    }
    while (in->n <= MAX_IGNORE && ash_i_fill(in)) {
    }
    if (in->err) note(g, 0, ash_i_errstr(in->err));
    s = in->buf ? in->buf : "", e = s + in->n;
    if (in->n > MAX_IGNORE) {
        note(g, 0, "only the first 256 KiB are used");
        for (e = s + MAX_IGNORE; e > s && e[-1] != '\n'; e--) {
        }
    }
    if (g->levels >= MAX_LEVELS) note(g, 0, "not used, 64 ignore files around it are"), e = s;
    if (e - s >= 3 && !memcmp(s, "\xef\xbb\xbf", 3)) s += 3;
    while (s < e) {
        const char *const nl = (const char *)memchr(s, '\n', (size_t)(e - s)), *const t = ash_i_xdup(c, s, (size_t)((nl ? nl : e) - s));
        const char *const why = add_glob(g, rs, t, strlen(t));
        line++;
        if (why) note(g, line, ash_i_xfmt(c, "error parsing glob '%s': %s", t, why));
        s = nl ? nl + 1 : e;
        if (g->rules_n >= MAX_RULES) note(g, line, "4096 ignore rules, no more are used"), s = e;
    }
    in->at = in->n;
    ash_i_in_close(in);
}
ASH_TABLE(char) IGNORE[] = ".rgignore\0.ignore\0.gitignore\0.git\0.git/info/exclude\0";
/* l: dir[0..n), whose names are v[0..k), or have to be tried; l becomes the innermost one */
static void enter(rg *g, level *l, const char *dir, size_t n, ash_ent *const *v, size_t k) {
    size_t i;
    int has = v || ON(O_NOUP) ? 0 : 7;
    ash_stat st;
    memset(l, 0, sizeof *l);
    l->up = g->top;
    for (i = 0; i < k; i++) {
        const char *const s = v[i]->name;
        const int x = *s == '.' ? ash_i_index(IGNORE, s, strlen(s)) : -1;
        if (x >= 0) has |= 1 << x;
    }
    if (!v) {
        g->tmp->n = 0;
        ash_i_put(g->tmp, dir, n);
        ash_i_push_name(g->tmp, ".git");
        if (!ash_i_stat(g->c->sh, ash_i_xstr(g->c, g->tmp), 1, &st)) has |= 8;
    }
    if (ON(O_NOVCS)) has &= 3;
    l->git = has >> 3 && !ON(O_ANYWHERE), l->in_git = l->git || (l->up && l->up->in_git);
    if (ON(O_ALL) || (!v && ON(O_NOUP))) has = 0;
    for (i = 0; i < 4; i++)
        if (has >> i & 1) load(g, &l->r[i], dir, n, ash_i_nth(IGNORE, (int)i + (i == 3)));
    if (l->r[0].n + l->r[1].n + l->r[2].n + l->r[3].n) g->levels++;
    g->top = l;
}
static void leave(rg *g, const level *l) {
    const size_t n = l->r[0].n + l->r[1].n + l->r[2].n + l->r[3].n;
    g->rules_n -= n, g->levels -= n > 0;
    g->top = l->up;
}

static int of_kind(rg *g, const char *t, const char *base) { /* t: a line of TYPES */
    char one[64];
    size_t n;
    for (t = strchr(t, ' '); t; t = t[n] ? t + n + 1 : NULL) {
        n = strcspn(++t, ",");
        memcpy(one, t, n), one[n] = 0;
        if (ash_i_match(g->c->sh, one, base, 0)) return 1;
    }
    return 0;
}
static int left_out(rg *g, int is_dir) { /* what c->path names */
    const char *const full = g->full->p, *const base = ash_i_base(full), *rel = g->c->path->p;
    int r, keep = 0, cat;
    size_t i;
    if (g->over.n) { /* -g goes first, and only it when it says something */
        if (ash_i_is_abs(rel) && !strncmp(full, g->cwd, g->cwd_n)) rel = full + g->cwd_n;
        while (*rel == '.' && rel[1] == '/') rel += 2;
        if ((r = says(g, &g->over, rel, is_dir)) != 0) return r == 2;
        if (g->wanted && !is_dir) return 1;
    }
    for (cat = r = 0; cat < 4 && !r; cat++) { /* the kinds of files in turn, each from the innermost directory */
        const level *l = g->top;
        if (cat > 1 && !(l && l->in_git) && !ON(O_ANYWHERE)) break;
        for (; l && !r; l = l->up) {
            if (l->r[cat].n) r = says(g, &l->r[cat], full + l->len, is_dir);
            if (cat > 1 && l->git) break; /* another repository around does not matter */
        }
    }
    if (r == 1) return 1;
    keep = r;
    if (!is_dir && g->kinds_n) {
        for (i = g->kinds_n; i > 0 && !of_kind(g, g->kinds[i - 1].t, base); i--) {
        }
        if (i ? g->kinds[i - 1].but : g->chosen) return 1;
        keep |= i > 0;
    }
    return *base == '.' && !keep && !ON('.');
}

/* ------------------------------------------------------------------ patterns: those of Rust, in the words of ash_regex.c */

ASH_NORETURN static void bad_re(rg *g, const char *why) { ash_i_die(g->c, "regex parse error:\n    (?:%s)\nerror: %s", ash_i_xstr(g->c, g->pat), why); }

static void letter(rg *g, uint32_t c) { /* for -S */
    const uint32_t low = ash_i_lower(c);
    g->upper |= low != c, g->letters |= low != c || ash_i_upper(c) != c;
}
static const char *escape(rg *g, const char *s, ash_buf *b, int set) { /* s behind \; where it goes on */
    ASH_TABLE(char) ESC[] = "a\af\fn\nr\rt\tv\v", HEX[] = "0123456789abcdef";
    const int k = (uint8_t)*s++;
    const char *q;
    uint32_t v = (uint32_t)k;
    if (!k) bad_re(g, "incomplete escape sequence");
    if (k == 'x' || k == 'u' || k == 'U') { /* \x41 \u0041 \x{41} */
        const int brace = *s == '{', most = brace ? 6 : k == 'x' ? 2 : k == 'u' ? 4 : 8;
        int i = 0;
        for (v = 0, s += brace; i < most && *s && (q = strchr(HEX, TO_LOWER(*s))) != NULL; i++, s++) v = v * 16 + (uint32_t)(q - HEX);
        if (!i || (brace ? *s++ != '}' : i < most) || v > 0x10ffff || v >> 11 == 0xd800 >> 11) bad_re(g, "invalid hexadecimal escape");
    } else if (IS_LOWER(k) && (q = strchr(ESC, k)) != NULL) {
        v = (uint8_t)q[1];
    } else if (k > 127) { /* all of it stands for itself */
        s--, v = ash_i_char(&s, strchr(s, 0));
    } else if (IS_ALNUM(k)) {
        bad_re(g, IS_DIGIT(k) ? "backreferences are not supported" : "unrecognized escape sequence");
    }
    letter(g, v);
    if (v == '\n') {
        if (!set) bad_re(g, "the literal \"\\n\" is not allowed in a regex");
        ash_i_putc(b, '\\'), v = 'n';
    } else if (v && v < 128 && strchr("\\.[](){}*+?^$|-", (int)v)) {
        ash_i_putc(b, '\\');
    }
    ash_i_put_char(b, v);
    return s;
}
static void translate(rg *g, ash_buf *b) {
    const char *s = g->pat->p + g->flags, *const e = g->pat->p + g->pat->n, *set = NULL, *q; /* set: where the [ ] we are in began */
    while (s < e) {
        const char ch = *s, next = s[1];
        q = s;
        if (ch == '\\' && next && strchr("dDsSwW", next)) {
            ash_i_fmt(b, set ? "\\%c" : "[\\%c]", next);
            s += 2;
        } else if (ch == '\\' && next && !set && strchr("bB<>Az", next)) {
            ash_i_fmt(b, "\\%c", next == 'A' ? '`' : next == 'z' ? '\'' : next);
            s += 2;
        } else if (ch == '\\') {
            s = escape(g, s + 1, b, set != NULL);
        } else if (ch == '(' && next == '?' && !set) {
            q = s + 2;
            if (*q != ':') { /* a name: letters and _, behind the first one also digits and . [ ]; it ends in this line */
                const char *const name = q += 1 + (*q == 'P');
                if (q[-1] != '<' || *q == '=' || *q == '!') bad_re(g, "look-around is not supported, flags only as (?i) in front");
                while (IS_NAME(*q) || (uint8_t)*q > 127 || (*q && q > name && strchr(".[]", *q))) q++;
                if (*q != '>' || q == name || IS_DIGIT(*name)) bad_re(g, "invalid name of a group");
            }
            ash_i_putc(b, ch);
            s = q + 1;
        } else {
            const char *const from = s;
            if (set && ch == '\n') break;
            if (!set && ch == '[') {
                set = q = s + 1 + (next == '^');
                q--;
            } else if (set && s >= set) {
                if (ch == '[' && next == ':' && (q = strstr(s, ":]")) != NULL && ash_i_class(s + 2, (size_t)(q - s - 2), 'a') >= 0) q++; /* [:alpha:] */
                else if (ch == '[' || (s > set && ch == next && strchr("&-~", ch))) bad_re(g, "set operations are not supported");
                else if (ch == ']' && s > set) set = NULL;
            }
            while (s <= q) letter(g, ash_i_char(&s, e));
            ash_i_put(b, from, (size_t)(s - from));
        }
    }
    if (set) bad_re(g, "unclosed character class");
}

/* ------------------------------------------------------------------ looking for it */

/* Horspool's way for all the texts at once: only a byte that is the last of some window lets us look closer. */
static void prepare(rg *g) {
    size_t i, k;
    g->window = SIZE_MAX;
    for (i = 0; i < g->needs; i++) g->window = MIN(g->window, MIN(g->need[i].n, 65536));
    for (i = 0; i < 256; i++) g->head[i] = -1, g->skip[i] = (uint32_t)g->window;
    for (i = g->needs; i-- > 0;) {
        needle *const w = &g->need[i];
        int end = (uint8_t)w->s[g->window - 1], twice;
        for (k = 0; k + 1 < g->window; k++) {
            const int c = (uint8_t)w->s[k];
            const uint32_t far = (uint32_t)(g->window - 1 - k);
            g->skip[c] = MIN(g->skip[c], far);
            if (g->icase && IS_LOWER(c)) g->skip[c - 32] = g->skip[c];
        }
        w->next = g->head[end], g->head[end] = (int32_t)i;
        twice = g->icase && IS_LOWER(end) ? end - 32 : end;
        g->head[twice] = (int32_t)i;
    }
}
static size_t look(rg *g, const char *s, size_t n, size_t i, size_t *len) { /* where one begins, from i on */
    const size_t m = g->window;
    const needle *w;
    if (m == 1 && g->needs == 1 && !g->icase) {
        const char *const p = i < n ? (const char *)memchr(s + i, *g->need->s, n - i) : NULL;
        if (!p || g->need->n == 1) return *len = 1, p ? (size_t)(p - s) : NOWHERE;
        i = (size_t)(p - s);
    }
    for (; m <= n && i <= n - m; i += g->skip[(uint8_t)s[i + m - 1]]) {
        int32_t k = g->head[(uint8_t)s[i + m - 1]];
        for (; k >= 0; k = w->next) {
            size_t j = 0;
            w = &g->need[k];
            spend(g, 16);
            if (w->n > n - i) continue;
            if (!g->icase) j = memcmp(s + i, w->s, w->n) ? 0 : w->n;
            else while (j < w->n && TO_LOWER(s[i + j]) == w->s[j]) j++;
            spend(g, g->icase ? j : w->n);
            if (j == w->n) return *len = j, i;
        }
    }
    return NOWHERE;
}
static int match(rg *g, const char *s, size_t n, size_t from, ptrdiff_t *cap) {
    if (!g->sure) {
        const int hit = ash_i_re_exec(g->re, s, n, from, cap);
        if (hit < 0) ash_i_xoom(g->c);
        if (ash_i_tick(g->c->sh, ash_i_re_cost(g->re))) ash_i_quit(g->c, 1);
        return hit;
    } else {
        size_t len = 0;
        const size_t at = look(g, s, n, from, &len);
        if (at == NOWHERE) return 0;
        if (cap) cap[0] = (ptrdiff_t)at, cap[1] = (ptrdiff_t)(at + len);
        return 1;
    }
}
/* the next match in a line; cap[1]: where the last one ended, -1 at first. One of nothing right behind another is none. */
static int again(rg *g, const char *s, size_t n, ptrdiff_t *cap) {
    const ptrdiff_t last = cap[1];
    size_t i = last < 0 ? 0 : (size_t)last;
    while (i <= n && match(g, s, n, i, cap)) {
        const char *p = s + i;
        if (cap[0] != cap[1] || cap[1] != last) return 1;
        if (i == n) break;
        ash_i_char(&p, s + n);
        i = (size_t)(p - s);
    }
    return 0;
}

/* ------------------------------------------------------------------ what is shown */

ASH_TABLE(char) NAME[] = "35", NUMBER[] = "32", MARK[] = "36", HIT[] = "1;31";
#define PAINT(g, how, s, n) ash_i_paint((g)->c, (g)->color ? (how) : NULL, s, n)

static void number(rg *g, size_t to) { /* g->line: of the line that begins there */
    const char *p = g->s + g->counted, *const e = g->s + to;
    for (; p < e && (p = (const char *)memchr(p, '\n', (size_t)(e - p))) != NULL; p++) g->line++;
    g->counted = to;
}
static void show_name(rg *g, char end) {
    PAINT(g, NAME, g->name, strlen(g->name));
    if (ON('0') || !end) ash_i_outc(g->c, 0);
    else if (end == '\n') ash_i_outc(g->c, end);
    else PAINT(g, MARK, &end, 1);
}
static void digits(rg *g, int64_t v, char end) {
    const char *const s = ash_i_num(g->c->sh, v);
    PAINT(g, NUMBER, s, strlen(s));
    PAINT(g, MARK, &end, 1);
}
static void front(rg *g, char end, ptrdiff_t column) {
    if (g->names && !g->heading) show_name(g, end);
    if (g->numbers) digits(g, g->line, end);
    if (ON(O_COLUMN) && column >= 0) digits(g, column + 1, end);
}

static void quote(rg *g, const char *s, size_t n) { /* a text of --json */
    ash_buf *const b = &g->c->out;
    const char *const e = s + n;
    ash_i_puts(b, "{\"text\":\"");
    while (s < e) {
        const char ch = *s, *const q = ch ? strchr("\"\"\\\\\bb\ff\nn\rr\tt", ch) : NULL;
        const char *const at = s;
        const uint32_t v = ash_i_char(&s, e);
        if (q && (uint8_t)ch < 97) ash_i_putc(b, '\\'), ash_i_putc(b, q[1]);
        else if (v < 32) ash_i_fmt(b, "\\u00%d%c", (int)v >> 4, "0123456789abcdef"[v & 15]);
        else if (v >= ASH_BAD_CHAR) ash_i_puts(b, "\\ufffd");
        else ash_i_put(b, at, (size_t)(s - at));
    }
    ash_i_puts(b, "\"}");
}
static void begin(rg *g, const char *type) {
    ash_i_outf(g->c, "{\"type\":\"%s\",\"data\":{\"path\":", type);
    quote(g, g->name, strlen(g->name));
}
/* the line s[a..z), without its end; sel: it was selected */
static void show_line(rg *g, size_t a, size_t z, int sel) {
    ash_call *const c = g->c;
    const char *const s = g->s + a, end = sel ? ':' : '-';
    const size_t n = z - a, next = z + (z < g->n);
    const int spans = sel != !!ON('v'), json = g->mode == O_JSON;
    ptrdiff_t cap[2 * RE_GROUPS];
    size_t at = 0;
    if (json) {
        const char *comma = "";
        if (g->fresh) begin(g, "begin"), ash_i_outs(c, "}}\n");
        number(g, a);
        begin(g, sel ? "match" : "context");
        ash_i_outs(c, ",\"lines\":"), quote(g, s, next - a);
        ash_i_outf(c, ",\"line_number\":%l,\"absolute_offset\":%l,\"submatches\":[", g->line, g->off + (int64_t)a);
        for (cap[1] = -1; spans && again(g, s, n, cap); comma = ",") {
            ash_i_outf(c, "%s{\"match\":", comma), quote(g, s + cap[0], (size_t)(cap[1] - cap[0]));
            ash_i_outf(c, ",\"start\":%l,\"end\":%l}", (int64_t)cap[0], (int64_t)cap[1]);
            g->matches++;
        }
        ash_i_outs(c, "]}}\n");
    } else {
        if (g->fresh && g->heading) {
            if (g->any) ash_i_outc(c, '\n');
            if (g->names) show_name(g, '\n');
        } else if (g->context && (g->fresh ? g->any : g->gap || a > g->shown)) {
            PAINT(g, MARK, "--", 2), ash_i_outc(c, '\n');
        }
        if (g->numbers) number(g, a);
        cap[1] = -1;
        if (spans && ON('o')) {
            for (; again(g, s, n, cap); ash_i_more(c)) {
                front(g, end, cap[0]);
                PAINT(g, HIT, s + cap[0], (size_t)(cap[1] - cap[0]));
                ash_i_outc(c, '\n');
            }
        } else {
            const int marks = spans && g->color, first = spans && (marks || ON(O_COLUMN)) && again(g, s, n, cap);
            front(g, end, first ? cap[0] : -1);
            if (first && marks) {
                do {
                    ash_i_put(&c->out, s + at, (size_t)cap[0] - at);
                    if (cap[1] > cap[0]) PAINT(g, HIT, s + cap[0], (size_t)(cap[1] - cap[0]));
                    at = (size_t)cap[1];
                } while (again(g, s, n, cap));
            }
            ash_i_put(&c->out, s + at, n - at);
            ash_i_outc(c, '\n');
        }
    }
    ash_i_more(c);
    g->fresh = g->gap = 0, g->any = 1, g->shown = next;
}
static size_t line_end(const rg *g, size_t i, size_t to) {
    const char *const p = i < to ? (const char *)memchr(g->s + i, '\n', to - i) : NULL;
    return p ? (size_t)(p - g->s) : to;
}
static size_t line_start(const rg *g, size_t i, size_t from) {
    while (i > from && g->s[i - 1] != '\n') i--;
    return i;
}

/* ------------------------------------------------------------------ files */

/* c->in, which is open. How many lines were selected; named: by the user, so what is binary counts too */
static int64_t search(rg *g, int named) {
    ash_call *const c = g->c;
    ash_in *const in = &c->in;
    const int64_t before = g->num[ON('B') ? 'B' : 'C'];
    const int plain = !g->mode || g->mode == O_JSON;
    size_t pos = 0, end = 0, k; /* pos: the first line not looked at */
    int64_t hits = 0, binary = -1, b;
    int last = 0, done = 0;
    g->shown = g->counted = 0, g->off = g->left = g->matches = 0, g->line = g->fresh = 1, g->gap = 0;
    while (!last) {
        size_t keep = pos, old;
        char *p;
        for (b = before; plain && b && keep > g->shown; b--) keep = line_start(g, keep - 1, g->shown);
        g->s = in->buf ? in->buf + in->at : "";
        if (g->numbers || g->mode == O_JSON) number(g, keep), g->counted = 0;
        g->gap |= g->shown < keep, g->shown -= MIN(g->shown, keep);
        pos -= keep, g->off += (int64_t)keep, in->at += keep;
        old = in->n - in->at;
        last = !ash_i_fill(in);
        g->s = in->buf ? in->buf + in->at : "", g->n = in->n - in->at;
        if (in->err) {
            cannot(g, g->name, in->err);
            break;
        }
        if (g->n > old && !ON('a') && (p = (char *)memchr(in->buf + in->at + old, 0, g->n - old)) != NULL) {
            if (binary < 0) binary = g->off + (p - g->s);
            if (!named) break; /* a program, a picture */
            for (; p < g->s + g->n; p++)
                if (!*p) *p = '\n';
        }
        for (end = g->n; !last && end > old && g->s[end - 1] != '\n'; end--) {
        }
        if (!last && end == old) end = pos; /* not one whole line more */
        while (pos < end) {
            size_t a = pos, z, len;
            int sel;
            if (done && !g->left) goto out;
            if (g->needs && !ON('v') && !done) { /* only the lines with one of the texts */
                a = look(g, g->s, end, pos, &len);
                if (a == NOWHERE) break;
                a = line_start(g, a, pos);
            }
            z = line_end(g, a, end);
            sel = !g->sure || ON('v') || done ? ((!g->needs || look(g, g->s + a, z - a, 0, &len) != NOWHERE) && match(g, g->s + a, z - a, 0, NULL)) != !!ON('v') : 1;
            pos = z + (z < end);
            if (!sel && !done) continue;
            if (done) {
                g->left--;
                show_line(g, a, z, sel);
                continue;
            }
            hits++;
            if (ON('q')) ash_i_quit(c, 0);
            if (g->mode == 'l' || g->mode == O_WITHOUT) goto out;
            if (g->mode == O_MATCHES) {
                ptrdiff_t cap[2 * RE_GROUPS];
                cap[1] = -1;
                if (ON('v')) g->matches++;
                else while (again(g, g->s + a, z - a, cap)) g->matches++;
            }
            if (plain) {
                size_t from = a;
                if (binary >= 0 && !g->mode) goto out;
                for (; g->left && g->shown < a; g->left--) k = line_end(g, g->shown, a), show_line(g, g->shown, k, 0);
                for (b = before; b && from > g->shown; b--) from = line_start(g, from - 1, g->shown);
                while (from < a) k = line_end(g, from, a), show_line(g, from, k, 0), from = k + 1;
                show_line(g, a, z, 1);
                g->left = g->num[ON('A') ? 'A' : 'C'];
            }
            done = ON('m') && hits == g->num['m'];
        }
        pos = MAX(pos, end);
        for (; g->left && !done && g->shown < end; g->left--) k = line_end(g, g->shown, end), show_line(g, g->shown, k, 0);
    }
out:
    if (binary >= 0 && !named && !plain) { /* nothing is said of it */
        hits = g->mode == O_WITHOUT, g->matches = 0;
        g->found |= hits > 0;
    }
    if (binary >= 0 && hits && !g->mode) {
        if (g->names) show_name(g, 0), c->out.n--, ash_i_outs(c, ": ");
        ash_i_outf(c, "%s (found \"\\0\" byte around offset %l)\n", named ? "binary file matches" : "WARNING: stopped searching binary file after match", binary);
    }
    if (g->mode == O_JSON && !g->fresh) {
        begin(g, "end");
        ash_i_outf(c, binary < 0 ? ",\"binary_offset\":null" : ",\"binary_offset\":%l", binary);
        ash_i_outf(c, ",\"stats\":{\"matched_lines\":%l,\"matches\":%l}}}\n", hits, g->matches);
    }
    in->at = in->n; /* nothing is given back */
    return hits;
}
static void one_file(rg *g, const char *name, int named) { /* named, or found below a directory */
    ash_call *const c = g->c;
    const int std = named && !strcmp(name, "-");
    int64_t n;
    int e;
    g->name = std ? "<stdin>" : name;
    if (ON(O_FILES)) {
        g->found = 1;
        if (ON('q')) ash_i_quit(c, 0);
        show_name(g, '\n');
        return;
    }
    if ((e = ash_i_in_open(c, &c->in, name)) != 0) {
        cannot(g, name, e);
        return;
    }
    g->searched = 1;
    if (std || !ash_i_is_out(c, c->in.f)) {
        n = search(g, named || ON(O_BINARY));
        if (g->mode == 'l' ? n > 0 : g->mode == O_WITHOUT && !n) {
            show_name(g, '\n');
            g->found = 1;
        } else if ((g->mode == 'c' || g->mode == O_MATCHES) && n) {
            if (g->names) show_name(g, ':');
            ash_i_outf(c, "%l\n", g->mode == 'c' ? n : g->matches);
        }
        if (g->mode != O_WITHOUT) g->found |= n > 0;
    }
    c->in.at = c->in.n;
    ash_i_in_close(&c->in);
}
static void directory(rg *g, const ash_stat *st, int64_t depth);
static void entry(rg *g, const ash_ent *x, int64_t depth) { /* c->path, below an operand */
    ash_call *const c = g->c;
    const char *const name = c->path->p;
    char type = x->type;
    ash_stat st;
    int e = 0;
    st.size = x->has_stat ? x->st.size : 0;
    if (!type || (ON('L') && type != 'f') || (type == 'f' && ON(O_SIZE) && !x->has_stat)) {
        e = ash_i_stat(c->sh, name, ON('L'), &st);
        type = st.type;
    }
    if (e) {
        cannot(g, name, e);
        return;
    }
    if ((type != 'd' && type != 'f') || left_out(g, type == 'd')) return;
    if (type == 'f') {
        if (!ON(O_SIZE) || st.size <= (uint64_t)g->num[O_SIZE]) one_file(g, name, 0);
    } else if (ON('L') && ash_i_loop(c->above, &st)) {
        trouble(g, name, "File system loop found");
    } else if (!ON('d') || depth < g->num['d']) {
        directory(g, ON('L') ? &st : NULL, depth);
    }
}
static void directory(rg *g, const ash_stat *st, int64_t depth) {
    ash_call *const c = g->c;
    ash_buf *const b = c->path, *const full = g->full;
    const ash_mark m = ash_i_mark(&c->sh->mem);
    const size_t len = b->n, was = full->n;
    ash_above a;
    level l;
    ash_ent **v;
    size_t n, i;
    int e = ash_i_into(&a, &c->above, st, len);
    if (!e && (e = ash_i_dir_list(c, len ? b->p : ".", &v, &n)) != 0) c->above = a.up;
    if (e) {
        cannot(g, len ? b->p : ".", e);
        return;
    }
    enter(g, &l, len ? b->p : "", len, v, n);
    if (was && full->p[was - 1] != '/') ash_i_putc(full, '/');
    l.len = full->n;
    for (i = 0; i < n; i++) {
        full->n = l.len;
        ash_i_puts(full, v[i]->name), ash_i_push_name(b, v[i]->name);
        ash_i_xstr(c, full), ash_i_xstr(c, b);
        entry(g, v[i], depth + 1);
        b->n = len;
        if (b->p) b->p[len] = 0;
        ash_i_more(c);
    }
    full->n = was;
    leave(g, &l);
    c->above = a.up;
    ash_i_release(&c->sh->mem, m);
}
static void operand(rg *g, const char *name) { /* "": the directory we are in, which nobody named */
    ash_call *const c = g->c;
    ash_stat st;
    size_t i;
    int e;
    if (!strcmp(name, "-") && !ON(O_FILES)) {
        one_file(g, name, 1);
        return;
    }
    if ((e = ash_i_stat(c->sh, *name ? name : ".", 1, &st)) != 0) {
        cannot(g, name, e);
        return;
    }
    if (st.type != 'd') {
        one_file(g, name, 1);
        return;
    }
    ash_i_set_path(c, name);
    g->full->n = 0, g->top = NULL;
    if ((e = ash_i_absolute(c->sh, *name ? name : ".", g->full)) != 0) ash_i_die(c, c->cannot, name, e);
    for (i = ash_i_root_len(ash_i_xstr(c, g->full)); i <= g->full->n && !ON(O_ALL); i++) { /* the directories around */
        if (i && g->full->p[i - 1] == '/' && i < g->full->n) {
            level *const l = (level *)ash_i_xnew(c, sizeof *l);
            enter(g, l, g->full->p, i, NULL, 0);
            l->len = i;
        }
    }
    if (!ON('d') || g->num['d']) directory(g, ON('L') ? &st : NULL, 0);
    while (g->top) leave(g, g->top);
}

/* ------------------------------------------------------------------ the command line */

static void add_pattern(rg *g, const char *s, size_t n) { /* or a file of them */
    if (g->pats++) ash_i_putc(g->pat, '\n');
    ash_i_put(g->pat, s, n);
    if (memchr(s, 0, n)) bad_re(g, "there is a zero byte");
}
static void given(rg *g, const char *opt, char *arg, const char *as) { /* one of OPTS */
    ash_call *const c = g->c;
    const int ch = *opt;
    const char *s;
    size_t n;
    for (s = GROUPS; *s; s = strchr(s, 0) + 1)
        if (strchr(s, ch))
            for (n = 0; s[n]; n++) ON(s[n]) = 0;
    if (ON(ch) < 9) ON(ch)++;
    if (strchr("lc\2\3\4", ch)) g->mode = (char)ch;
    if (opt[1] == '#' || opt[1] == '%') {
        uint64_t v;
        if (!ash_i_size(arg, &v) || (opt[1] == '#' && arg[strspn(arg, "0123456789")])) goto bad;
        g->num[ch] = (int64_t)MIN(v, INT64_MAX);
    }
    if (0) {
    bad:
        ash_i_die(c, "error parsing flag %s: invalid value '%s'", as, arg);
    }
    switch (ch) {
        case 'e':
            add_pattern(g, arg, strlen(arg));
            if (strchr(arg, '\n')) bad_re(g, "the literal \"\\n\" is not allowed in a regex");
            break;
        case 'f': {
            ash_buf *const b = ash_i_slurp(c, arg);
            size_t i;
            for (i = n = 0; i < b->n; i++)
                if (b->p[i] != '\r' || i + 1 == b->n || b->p[i + 1] != '\n') b->p[n++] = b->p[i];
            if (!n) break;
            b->n = n - (b->p[n - 1] == '\n');
            add_pattern(g, ash_i_xstr(c, b), b->n);
            break;
        }
        case 'g':
            if ((s = add_glob(g, &g->over, arg, strlen(arg))) != NULL) ash_i_die(c, "error parsing glob '%s': %s", arg, s);
            if (g->rules_n >= MAX_RULES) ash_i_die(c, "more than %d globs", MAX_RULES);
            if (g->over.n && !g->over.v[g->over.n - 1].neg) g->wanted = 1;
            break;
        case 't': case 'T':
            for (s = TYPES; *s; s = strchr(s, 0) + 1) {
                const char *t = s;
                while ((n = strcspn(t, ",:")) != strlen(arg) || memcmp(t, arg, n)) {
                    if (*(t += n) == ':') break;
                    t++;
                }
                if (*t != ':') break;
            }
            if (!*s) ash_i_die(c, "unrecognized file type: %s", arg);
            ash_i_xgrow(c, &g->kinds, g->kinds_n, sizeof *g->kinds);
            g->kinds[g->kinds_n].t = s, g->kinds[g->kinds_n++].but = ch == 'T';
            g->chosen |= ch == 't';
            break;
        case 'p': ON('n') = ON(O_HEADING) = 1, ON('N') = ON(O_FLAT) = 0, g->when = "always"; break;
        case 'u':
            ON(O_ALL) = 1;
            if (ON('u') > 1) ON('.') = 1;
            if (ON('u') > 2) ON(O_BINARY) = 1;
            break;
        case O_COLOR:
            g->when = strcmp(arg, "ansi") ? arg : "always";
            if (ash_i_index("auto\0never\0always\0", g->when, strlen(g->when)) < 0) goto bad;
            break;
        case O_SORT:
            if (strcmp(arg, "path") && strcmp(arg, "none")) goto bad;
            break;
        case 'h': ash_i_usage(c); ash_i_quit(c, 0);
        case 'V': ash_i_outf(c, "%s (acuens-sh) %s\n", c->name, ASH_VERSION); ash_i_quit(c, 0);
        default: break;
    }
}
static void options(rg *g) { /* as ripgrep has them: long names in full; the operands stay in c->argv */
    ash_call *const c = g->c;
    char **const v = c->argv;
    int i, k = 0, stop = 0;
    for (i = 1; i < c->argc; i++) {
        char *a = v[i], *arg = NULL;
        const char *o, *as = a;
        if (stop || *a != '-' || !a[1]) {
            v[k++] = a;
        } else if (a[1] == '-') {
            const size_t n = strcspn(a, "=") - 2;
            if (!a[2]) {
                stop = 1;
                continue;
            }
            for (o = OPTS; *o && (strlen(o + 2) != n || memcmp(o + 2, a + 2, n)); o = strchr(o, 0) + 1) {
            }
            if (a[n + 2]) a[n + 2] = 0, arg = a + n + 3;
            if (!*o) ash_i_die(c, "unrecognized flag %s", a);
            if (o[1] == '-' && arg) ash_i_die(c, "unexpected argument for option '%s': \"%s\"", a, arg);
            if (o[1] != '-' && !arg && !(arg = i + 1 < c->argc ? v[++i] : NULL)) ash_i_die(c, "missing value for flag %s", a);
            given(g, o, arg ? arg : strchr(a, 0), a);
        } else {
            while (*++a) {
                for (o = OPTS; *o && (*o != *a || *a < ' '); o = strchr(o, 0) + 1) {
                }
                as = ash_i_xfmt(c, "-%c", *a);
                if (!*o) ash_i_die(c, "unrecognized flag %s", as);
                if (o[1] != '-') {
                    arg = a[1] ? a + 1 + (a[1] == '=') : i + 1 < c->argc ? v[++i] : NULL;
                    if (!arg) ash_i_die(c, "missing value for flag %s", as);
                    given(g, o, arg, as);
                    break;
                }
                given(g, o, a + strlen(a), as);
            }
        }
    }
    c->argc = k, v[k] = NULL;
}
static void types(ash_call *c) {
    const char *s, *t;
    for (s = TYPES; *s; s = strchr(s, 0) + 1)
        for (t = s; t; t = t[strcspn(t, ",:")] == ',' ? t + strcspn(t, ",") + 1 : NULL) {
            ash_i_put(&c->out, t, strcspn(t, ",:"));
            ash_i_outf(c, "%s\n", strchr(s, ':'));
        }
}
static void add_needle(void *ctx, const char *s, size_t n) {
    rg *const g = (rg *)ctx;
    char *const t = ash_i_xdup(g->c, s, n);
    size_t i;
    for (i = 0; i < n && g->icase; i++) t[i] = (char)TO_LOWER(t[i]), g->wide |= (uint8_t)t[i] > 127;
    ash_i_xgrow(g->c, &g->need, g->needs, sizeof *g->need);
    g->need[g->needs].s = t, g->need[g->needs++].n = n;
}
static void patterns(rg *g) { /* what to look for, from all the texts */
    ash_call *const c = g->c;
    ash_buf *const b = ash_i_xbuf(c);
    const char *why, *s, *e;
    size_t i;
    int known;
    s = ash_i_xstr(c, g->pat), e = s + g->pat->n;
    if (!ON('F')) {
        if (!strncmp(s, "(?", 2) && s[i = 2 + strspn(s + 2, "imsu")] == ')' && !memchr(s, '\n', g->pat->n)) { /* m, s, u: so it is */
            if (memchr(s, 'i', i)) ON('i') = 1;
            g->flags = i + 1;
        }
        translate(g, b);
    } else {
        ash_i_put(b, s, g->pat->n);
        while (s < e) letter(g, ash_i_char(&s, e));
    }
    ash_i_xstr(c, b);
    g->icase = ON('i') || (ON('S') && g->letters && !g->upper);
    g->re = ash_i_xre(c, ash_i_str(b), b->n, (ON('F') ? RE_LITERAL : RE_ERE) | RE_LINES | RE_RUST | (g->icase ? RE_ICASE : 0) | (ON('w') ? RE_WORD : 0) | (ON('x') ? RE_LINE : 0), &why);
    if (!g->re) bad_re(g, why);
    known = ash_i_re_texts(g->re, add_needle, g);
    if (known < 0) ash_i_xoom(c);
    if (!known || g->wide) g->needs = 0; /* without case only ASCII is compared fast */
    g->sure = g->needs && known == 2;
    if (g->needs) prepare(g);
}
static int from_stdin(rg *g) { /* without a path: is there something to read? */
    ash_shell *const sh = g->c->sh;
    ash_file *const f = sh->fd[0];
    int some;
    if (ON(O_FILES)) return 0;
    if (sh->fam->flags & ASH_SANDBOX) return 1;
    if (!f || IS_TTY(f)) return 0;
    if (A_GET(&f->kind) != F_HOST) return A_GET(&f->kind) == F_OS ? f->seek || f->pipe : A_GET(&f->kind) != F_NULL;
    if (ash_i_in_open(g->c, &g->c->in, "-")) return 0;
    some = ash_i_fill(&g->c->in); /* the program around may well have nothing to say */
    ash_i_in_close(&g->c->in);
    return some;
}
int ash_i_bi_rg_(ash_call *c) {
    rg *const g = (rg *)ash_i_xnew(c, sizeof *g);
    const char *only;
    ash_stat st;
    int i, tty, many;
    c->bad = 2, g->c = c;
    g->full = ash_i_xbuf(c), g->tmp = ash_i_xbuf(c), g->pat = ash_i_xbuf(c);
    options(g);
    if (ON(O_TYPES)) return types(c), 0;
    if (!g->pats && !ON('f') && !ON(O_FILES)) {
        if (!c->argc) ash_i_die(c, "ripgrep requires at least one pattern to execute a search");
        given(g, "e=", *c->argv, *c->argv);
        c->argv++, c->argc--;
    }
    if (!ON(O_FILES)) {
        if (!g->pats) return 1;
        patterns(g);
        if (ON('m') && !g->num['m']) return 1;
    }
    if (g->mode == 'c' && ON('o')) g->mode = O_MATCHES;
    if (ON(O_FILES)) g->mode = 0;
    g->context = !g->mode && (g->num['A'] || g->num['B'] || g->num['C']);
    if (!(c->sh->fam->flags & ASH_SANDBOX) && !ash_i_absolute(c->sh, ".", g->full)) {
        if (g->full->n && g->full->p[g->full->n - 1] != '/') ash_i_putc(g->full, '/');
        g->cwd = ash_i_xdup(c, ash_i_xstr(c, g->full), g->full->n), g->cwd_n = g->full->n;
    }
    only = c->argc ? c->argv[0] : from_stdin(g) ? "-" : "";
    tty = c->sh->fd[1] && IS_TTY(c->sh->fd[1]);
    g->color = ash_i_color(c, g->when);
    g->heading = ON(O_HEADING) || (tty && !ON(O_FLAT));
    many = !ON('I') && (c->argc > 1 || !*only || (strcmp(only, "-") && !ash_i_stat(c->sh, only, 1, &st) && st.type == 'd'));
    g->names = many || ON('H');
    /* ripgrep itself has the numbers on a terminal only; here also where there are several files, for whoever reads a pipe */
    g->numbers = !g->mode && (ON('n') || (!ON('N') && (many || (tty && !(c->argc < 2 && !strcmp(only, "-"))) || ON(O_COLUMN))));
    for (i = 0; !i || i < c->argc; i++) {
        operand(g, i ? c->argv[i] : only);
        ash_i_more(c);
    }
    if (!*only && !g->searched && !ON(O_FILES)) trouble(g, "No files were searched", "a filter may have left out all of them");
    return c->st ? c->st : !g->found;
}
