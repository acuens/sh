/* ash_builtins_sys.c - commands about the system and about other commands: env, timeout, xargs, date, ... */
#include "ash_internal.h"

#define FN(name) int ash_i_bi_##name##_(ash_call *c)

const char *ash_i_nth(const char *list, int i) {
    while (i-- > 0) list += strlen(list) + 1;
    return list;
}
int ash_i_index(const char *list, const char *s, size_t n) { /* where s is in it, -1: nowhere */
    int i;
    for (i = 0; *list; i++) {
        const size_t k = strlen(list);
        if (k == n && !memcmp(list, s, n)) return i;
        list += k + 1;
    }
    return -1;
}

FN(which) {
    const char *const path = ash_i_get(c->sh, "PATH");
    int i;
    ash_i_opts(c, "a", "all=a");
    for (i = 0; i < c->argc; i++) {
        ash_buf *const b = ash_i_xbuf(c);
        const char *const s = c->argv[i];
        if (!ash_i_which(c->sh, s, b)) ash_i_outf(c, "%s\n", ash_i_str(b));
        else if (ash_i_builtin(s)) ash_i_outf(c, "%s: shell built-in command\n", s);
        else ash_i_err(c, "no %s in (%s)", s, path ? path : "");
    }
    return c->st;
}

/* ------------------------------------------------------------------ env, timeout */

static void unfork(void *s) { ash_i_unfork((ash_shell *)s); }
static ash_shell *context(ash_call *c) {
    ash_shell *const s = ash_i_fork(c->sh);
    if (!s) ash_i_xoom(c);
    ash_i_later(c, unfork, s);
    s->by = c->name;
    return s;
}
static int run(ash_call *c, ash_shell *s, int argc, char **argv) {
    int st;
    ash_i_flush(c);
    st = ash_i_command(s, argc, argv, 1);
    if (s->stop) c->sh->stop = s->stop;
    return st;
}
int ash_i_chdir(ash_shell *sh, const char *dir) {
    ash_buf b = {0};
    ash_stat st;
    int e = ash_i_stat(sh, dir, 1, &st);
    if (!e && st.type != 'd') e = E_NOTDIR;
    if (!e) e = ash_i_absolute(sh, dir, &b);
    if (!e && !ASH_WIN && !ash_i_access(sh, dir, 1)) e = E_ACCES;
    if (e) {
        ash_i_bfree(&b);
        return e;
    }
    ash_i_free(sh->cwd);
    sh->cwd = b.p;
    return 0;
}
int ash_i_apart(ash_call *c, const char *dir, int argc, char **argv, int no_input) {
    ash_shell *const s = ash_i_fork(c->sh);
    ash_file *none;
    int st;
    if (!s) ash_i_xoom(c);
    s->by = c->name;
    if (dir) ash_i_chdir(s, dir);
    if (no_input && (none = ash_i_file(s->fam, F_NULL)) != NULL) ash_i_set_fd(s, 0, none);
    st = run(c, s, argc, argv);
    ash_i_unfork(s);
    return st;
}
char *ash_i_replace(ash_call *c, char *s, const char *what, const char *by) {
    ash_buf b = {0};
    char *q, *d;
    if (!*what || !strstr(s, what)) return s;
    for (; (q = strstr(s, what)) != NULL; s = q + strlen(what)) ash_i_put(&b, s, (size_t)(q - s)), ash_i_puts(&b, by);
    ash_i_puts(&b, s);
    d = b.err ? NULL : ash_i_adup(&c->sh->mem, b.p, b.n);
    ash_i_bfree(&b);
    if (!d) ash_i_xoom(c);
    return d;
}
FN(env) {
    ash_shell *const s = context(c);
    unsigned o;
    int i, e;
    char *p, *q, **v;
    c->bad = 125;
    if (c->argc > 1 && !strcmp(c->argv[1], "-")) c->argv[1] = ash_i_xdup(c, "-i", 2);
    o = ash_i_opts(c, "^i0u+C:", "ignore-environment=i,null=0,unset=u,chdir=C");
    if (o & 1) {
        size_t n, k;
        ash_item **const all = ash_i_sorted(s, &s->vars, &n);
        for (k = 0; all && k < n; k++) ash_i_flag(s, all[k]->name, 0, V_EXPORT);
    }
    for (p = c->oa[0]; p; p = q) {
        if ((q = strchr(p, '\n')) != NULL) *q++ = 0;
        ash_i_flag(s, p, 0, V_EXPORT);
    }
    if (c->oa[1] && (e = ash_i_chdir(s, c->oa[1])) != 0) ash_i_die(c, "cannot change directory to '%s': %e", c->oa[1], e);
    for (i = 0; i < c->argc && (p = strchr(c->argv[i], '=')) != NULL; i++) {
        *p = 0;
        if (s->fam->flags & ASH_RESTRICTED && !strcmp(c->argv[i], "PATH")) ash_i_die(c, "PATH: %e", E_RESTRICTED); /* it tells what the names allowed mean */
        ash_i_set_quiet(s, c->argv[i], p + 1, V_EXPORT);
        *p = '=';
    }
    if (i < c->argc) {
        ash_i_clean(s);
        return run(c, s, c->argc - i, c->argv + i);
    }
    if (!(v = ash_i_environ(s))) ash_i_xoom(c);
    for (; *v; v++) ash_i_outf(c, "%s%c", *v, o & 2 ? 0 : '\n');
    return 0;
}

typedef struct alarm_ {
    int32_t refs;
    ash_fam *fam;
    ash_token *tok;
    int64_t after, kill_after;
    int sig;
    int32_t over, fired;
} alarm_;
static void alarm_unref(alarm_ *a) {
    if (A_DEC(&a->refs)) return;
    ash_i_token_unref(a->tok);
    ash_i_free(a);
}
static int alarm_nap(alarm_ *a, int64_t ns) { /* 1: the command ended first */
    const int64_t end = ash_i_until(ns);
    int over;
    ash_i_lock(&a->fam->m);
    while (!(over = A_GET(&a->over) || ash_i_token_why(a->tok->up)) && ash_i_mono() < end) ash_i_wait(&a->fam->c, &a->fam->m);
    ash_i_unlock(&a->fam->m);
    return over;
}
static void alarm_main(void *arg) {
    alarm_ *const a = (alarm_ *)arg;
    ash_fam *const fam = a->fam;
    if (!alarm_nap(a, a->after)) {
        A_SET(&a->fired, 1);
        ash_i_token_stop(fam, a->tok, 128 + a->sig);
        if (a->kill_after && !alarm_nap(a, a->kill_after)) {
            A_SET(&a->fired, 2);
            ash_i_token_stop(fam, a->tok, 137);
        }
    }
    alarm_unref(a);
    ash_i_thread_end(fam);
}
static int64_t duration(ash_call *c, const char *s) {
    int64_t v;
    if (!strcmp(s, "infinity") || !strcmp(s, "inf")) return INT64_MAX / 4;
    if (!ash_i_duration(s, &v) || v < 0) ash_i_misuse(c, "invalid time interval '%s'", s);
    return v;
}
FN(timeout) {
    ash_fam *const fam = c->sh->fam;
    ash_shell *s;
    alarm_ *a;
    int64_t after, kill_after = 0, sig = 15;
    int st, fired, t;
    unsigned o;
    c->bad = 125;
    o = ash_i_opts(c, "^s:k:v\1f", "signal=s,kill-after=k,preserve-status=\1,foreground=f,verbose=v");
    if (c->oa[1]) kill_after = duration(c, c->oa[1]);
    if (c->oa[0]) {
        t = ash_i_trap_no(c->oa[0]);
        if (!strcmp(c->oa[0], "KILL")) sig = 9;
        else if (t > 0) sig = ash_i_signo(t);
        else if (!ash_i_int(c->oa[0], &sig) || sig < 1 || sig > 64) ash_i_die(c, "'%s': invalid signal", c->oa[0]);
    }
    if (c->argc < 2) ash_i_misuse(c, c->argc ? NULL : "missing operand");
    after = duration(c, c->argv[0]);
    s = context(c);
    if (!after) return run(c, s, c->argc - 1, c->argv + 1);
    a = (alarm_ *)ash_i_zalloc(sizeof *a);
    if (!a || !(a->tok = ash_i_token(s->tok))) {
        ash_i_free(a);
        ash_i_xoom(c);
    }
    ash_i_token_unref(s->tok);
    s->tok = a->tok;
    A_INC(&a->tok->refs);
    a->refs = 2, a->fam = fam, a->after = after, a->kill_after = kill_after, a->sig = (int)sig;
    if (fam->flags & ASH_SANDBOX || ash_i_spawn_thread(fam, alarm_main, a)) {
        a->refs = 1;
        alarm_unref(a);
        ash_i_die(c, "%e", E_AGAIN);
    }
    A_ADD(&fam->own_groups, 1);
    ash_i_clean(s);
    st = run(c, s, c->argc - 1, c->argv + 1);
    A_ADD(&fam->own_groups, -1);
    A_SET(&a->over, 1);
    ash_i_lock(&fam->m);
    ash_i_wake(&fam->c);
    ash_i_unlock(&fam->m);
    if ((fired = A_GET(&a->fired)) != 0 && !(o & 8)) st = fired == 2 || sig == 9 ? 137 : 124;
    alarm_unref(a);
    return st;
}
FN(sleep) {
    int64_t all = 0;
    int i;
    ash_i_opts(c, "", "");
    if (!c->argc) ash_i_misuse(c, "missing operand");
    for (i = 0; i < c->argc; i++) {
        const int64_t v = duration(c, c->argv[i]);
        all = all > INT64_MAX / 4 - v ? INT64_MAX / 4 : all + v;
    }
    return ash_i_sleep(c->sh, all) ? 130 : 0;
}

/* ------------------------------------------------------------------ xargs */

enum { X_0 = 1, X_r = 2, X_t = 4 };
typedef struct xargs {
    ash_call *c;
    char **v; /* the command, then arguments */
    int n, stop, running, any;
    size_t bytes, max_bytes;
    int64_t max_args, max_lines, lines, jobs;
    ash_job **job;
    ash_mark mark;
    ash_buf *b;
} xargs;

static void ended(xargs *x, int st) {
    ash_call *const c = x->c;
    if (st == 255 || st > 128) {
        ash_i_err(c, st == 255 ? "%s: exited with status 255; aborting" : "%s: terminated by signal %d", x->v[0], st - 128);
        c->st = st == 255 ? 124 : 125, x->stop = 1;
    } else if (st) {
        x->stop |= st >= 126, c->st = st >= 126 ? st : 123;
    }
}
static void reap(xargs *x, int all) { /* until one place is free, or all are */
    int i;
    while (x->running && (all || x->running >= x->jobs)) {
        for (i = 0; i < x->jobs; i++) {
            ash_job *const j = x->job[i];
            if (!j || !(all || A_GET(&j->done))) continue;
            ended(x, ash_i_wait_job(x->c->sh, j));
            ash_i_job_unref(j);
            x->job[i] = NULL;
            x->running--;
        }
        if (!all && ash_i_sleep(x->c->sh, 500000)) all = 1;
    }
}
static void reap_all(void *x) { reap((xargs *)x, 1); }
static void add(xargs *x, char *s) {
    ash_i_xgrow(x->c, &x->v, (size_t)x->n, sizeof *x->v);
    x->v[x->n++] = s;
}
static void start(xargs *x, const char *s) { /* the fixed part; s: goes in the place of -I */
    ash_call *const c = x->c;
    int i;
    ash_i_release(&c->sh->mem, x->mark);
    x->v = NULL, x->n = 0, x->bytes = 0, x->lines = 0;
    for (i = 0; i < c->argc; i++) add(x, s && i ? ash_i_replace(c, c->argv[i], c->oa[0], s) : c->argv[i]);
}
static void go(xargs *x) {
    ash_call *const c = x->c;
    ash_shell *const sh = c->sh;
    int i;
    x->any = 1;
    if (c->o & X_t) {
        x->b->n = 0;
        ash_i_quote_all(x->b, x->v, x->n);
        ash_i_putc(x->b, '\n');
        if (sh->fd[2]) (void)ash_i_write(sh, sh->fd[2], ash_i_xstr(c, x->b), x->b->n);
    }
    add(x, NULL);
    if (x->jobs > 1) {
        reap(x, 0);
        for (i = 0; !x->stop && x->job[i]; i++) {
        }
        if (!x->stop && !(x->job[i] = ash_i_background(sh, NULL, x->n - 1, x->v))) x->stop = c->st = 1;
        x->running += !x->stop;
    } else {
        ended(x, ash_i_apart(c, NULL, x->n - 1, x->v, 1)); /* the input is ours */
    }
    if (x->stop || ash_i_stopped(sh)) {
        reap(x, 1);
        ash_i_quit(c, c->st);
    }
    start(x, NULL);
}
static void item(xargs *x, char *s, size_t n) { /* s[n] may be changed */
    ash_call *const c = x->c;
    s[n] = 0;
    if (c->oa[0]) {
        start(x, s);
        go(x);
        return;
    }
    if (x->n > c->argc && x->bytes + n + 9 > x->max_bytes) go(x);
    add(x, ash_i_xdup(c, s, n));
    x->bytes += n + 9;
    if (x->n - c->argc >= x->max_args) go(x);
}
FN(xargs) {
    static char *const ECHO[] = {(char *)(uintptr_t) "echo"};
    xargs *const x = (xargs *)ash_i_xnew(c, sizeof *x);
    ash_buf *const w = ash_i_xbuf(c);
    int64_t v[4] = {INT64_MAX, 1, INT64_MAX, INT64_MAX};
    unsigned o = ash_i_opts(c, "^0rtI:n:P:L:s:d:x", "null=0,no-run-if-empty=r,verbose=t,max-args=n,replace=I,max-procs=P,delimiter=d,max-lines=L,max-chars=s,exit=x");
    int e, i, delim = o & X_0 ? 0 : -1, q = 0, open = 0;
    char *s;
    size_t n, k;
    x->c = c, x->b = ash_i_xbuf(c);
    if (c->oa[5]) {
        ash_i_ansi(w, c->oa[5], strlen(c->oa[5]), 'p');
        if (w->n != 1) ash_i_misuse(c, "Invalid input delimiter specification %s", c->oa[5]);
        delim = (uint8_t)w->p[0], w->n = 0;
    }
    for (i = 0; i < 4; i++) {
        if (!c->oa[i + 1]) continue;
        if (!ash_i_int(c->oa[i + 1], &v[i]) || v[i] < (i != 1)) ash_i_misuse(c, "invalid number \"%s\" for -%c option", c->oa[i + 1], "nPLs"[i]);
    }
    if (!c->argc) c->argc = 1, c->argv = (char **)ash_i_xdup(c, (const char *)ECHO, sizeof ECHO);
    x->max_args = v[0], x->jobs = v[1] && v[1] < 256 ? v[1] : 256, x->max_lines = v[2];
    x->max_bytes = (size_t)MIN(v[3], ASH_WIN ? 30000 : 120000);
    for (i = 0; i < c->argc; i++) n = strlen(c->argv[i]) + 9, x->max_bytes = x->max_bytes > n + 1000 ? x->max_bytes - n : 1000;
    if (x->jobs > 1) x->job = (ash_job **)ash_i_xnew(c, (size_t)x->jobs * sizeof *x->job);
    ash_i_later(c, reap_all, x);
    if ((e = ash_i_in_open(c, &c->in, "-")) != 0) ash_i_die(c, "%e", e);
    x->mark = ash_i_mark(&c->sh->mem);
    start(x, NULL);
    if (delim >= 0) c->in.delim = delim;
    while (ash_i_line(&c->in, &s, &n)) {
        if (delim >= 0 || c->oa[0]) {
            while (delim < 0 && n && (*s == ' ' || *s == '\t')) s++, n--;
            if (n || delim >= 0) item(x, s, n);
            continue;
        }
        for (k = 0; k <= n; k++) { /* words, with quotes as in no shell: they end on the line */
            const char ch = k < n ? s[k] : '\n';
            if (q == '\\' || (q && k < n && ch != q)) {
                ash_i_putc(w, ch);
                if (q == '\\') q = 0;
            } else if (q && k == n) {
                ash_i_die(c, "unmatched %s quote; by default quotes are special to xargs unless you use the -0 option", q == '"' ? "double" : "single");
            } else if (q) {
                q = 0;
            } else if (ch == '\\' || ch == '\'' || ch == '"') {
                q = ch, open = 1;
            } else if (ch != ' ' && ch != '\t' && k < n) {
                ash_i_putc(w, ch);
                open = 1;
            } else if (open) {
                item(x, ash_i_xstr(c, w), w->n);
                w->n = 0, open = 0;
            }
        }
        if (n && !q && ++x->lines >= x->max_lines) go(x);
    }
    if (c->in.err) ash_i_err(c, "%e", c->in.err);
    if (open) item(x, ash_i_xstr(c, w), w->n);
    if (!c->oa[0] && (x->n > c->argc || !(x->any || o & X_r))) go(x);
    reap(x, 1);
    return c->st;
}

/* ------------------------------------------------------------------ date */

static const char WD[] = "Sunday\0Monday\0Tuesday\0Wednesday\0Thursday\0Friday\0Saturday\0";
static const char MO[] = "January\0February\0March\0April\0May\0June\0July\0August\0September\0October\0November\0December\0";

void ash_i_date(ash_buf *b, const char *f, const ash_tm *t, int64_t ns) {
    static const char LONG[] = "FTXRDxrc", *const IS = "%Y-%m-%d\0%H:%M:%S\0%H:%M:%S\0%H:%M\0%m/%d/%y\0%m/%d/%y\0%I:%M:%S %p\0%a %b %e %H:%M:%S %Y\0";
    static const char NUM[] = "YGCygmdeHkIlMSjquwUWVs", WIDTH[] = "1122222222222231112221";
    const int64_t secs = ns / NS_IN_S - (ns % NS_IN_S < 0), day = ash_i_days(t->year, t->mon, t->day) - (t->wday + 6) % 7 + 3;
    const int mon = (t->wday + 6) % 7, h = (t->hour + 11) % 12 + 1;
    int iso, m, d;
    int64_t v[sizeof NUM];
    ash_i_civil(day, &iso, &m, &d); /* the Thursday of the week tells the year of it */
    v[0] = t->year, v[1] = iso, v[2] = t->year / 100, v[3] = t->year % 100, v[4] = iso % 100, v[5] = t->mon, v[6] = v[7] = t->day, v[8] = v[9] = t->hour, v[10] = v[11] = h, v[12] = t->min;
    v[13] = t->sec, v[14] = t->yday + 1, v[15] = (t->mon + 2) / 3, v[16] = t->wday ? t->wday : 7, v[17] = t->wday, v[18] = (t->yday + 7 - t->wday) / 7, v[19] = (t->yday + 7 - mon) / 7;
    v[20] = (day - ash_i_days(iso, 1, 1)) / 7 + 1, v[21] = secs;
    for (; *f; f++) {
        const char *const from = f, *s = NULL, *p;
        int pad = 0, up = 0, colons = 0, width = 0, w;
        size_t n = 0, i;
        if (*f != '%') {
            ash_i_putc(b, *f);
            continue;
        }
        for (f++; *f && strchr("-_0^", *f); f++) *f == '^' ? (up = 1) : (pad = *f);
        while (IS_DIGIT(*f) && width < 1000) width = width * 10 + *f++ - '0';
        while (*f == ':') colons++, f++;
        if (!*f) {
            ash_i_puts(b, from);
            return;
        }
        if ((p = strchr(NUM, *f)) != NULL || *f == 'N') {
            int64_t x = p ? v[p - NUM] : ns - secs * NS_IN_S;
            w = p ? WIDTH[p - NUM] - '0' : width && width < 9 ? width : 9;
            for (i = 9; !p && i > (size_t)w; i--) x /= 10;
            if (!pad) pad = strchr("ekl", *f) ? '_' : '0';
            ash_i_fmt(b, pad == '0' ? "%0*l" : "%*l", pad == '-' ? 0 : width ? width : w, x);
            continue;
        }
        switch (*f) {
            case '%': s = "%"; break;
            case 'n': s = "\n"; break;
            case 't': s = "\t"; break;
            case 'a': s = ash_i_nth(WD, t->wday), n = 3; break;
            case 'A': s = ash_i_nth(WD, t->wday); break;
            case 'b': case 'h': s = ash_i_nth(MO, t->mon - 1), n = 3; break;
            case 'B': s = ash_i_nth(MO, t->mon - 1); break;
            case 'p': s = t->hour < 12 ? "AM" : "PM"; break;
            case 'P': s = t->hour < 12 ? "am" : "pm"; break;
            case 'Z': s = t->zone; break;
            case 'z':
                w = t->off < 0 ? -t->off : t->off;
                ash_i_fmt(b, colons ? "%c%02d:%02d" : "%c%02d%02d", t->off < 0 ? '-' : '+', w / 3600, w / 60 % 60);
                if (colons == 2) ash_i_fmt(b, ":%02d", w % 60);
                continue;
            default:
                if ((s = strchr(LONG, *f)) != NULL) ash_i_date(b, ash_i_nth(IS, (int)(s - LONG)), t, ns);
                else ash_i_put(b, from, (size_t)(f - from) + 1);
                continue;
        }
        if (!n) n = strlen(s);
        for (i = n; pad != '-' && i < (size_t)width; i++) ash_i_putc(b, pad == '0' ? '0' : ' ');
        for (i = 0; i < n; i++) ash_i_putc(b, up ? TO_UPPER(s[i]) : s[i]);
    }
}
void ash_i_date_ns(ash_call *c, ash_buf *b, const char *fmt, int64_t ns) {
    ash_tm t;
    ash_i_tm(c->sh, ns / NS_IN_S - (ns % NS_IN_S < 0), c->utc, &t);
    ash_i_date(b, fmt, &t, ns);
}

static int number(const char **p, int64_t *v) { /* how many digits */
    int k = 0;
    for (*v = 0; IS_DIGIT(**p) && k < 15; (*p)++, k++) *v = *v * 10 + **p - '0';
    return k;
}
static int64_t fraction(const char **p) {
    int64_t v = 0;
    int k;
    if (**p != '.' && **p != ',') return 0;
    for (k = 0, ++*p; k < 9; k++) v = v * 10 + (IS_DIGIT(**p) ? *(*p)++ - '0' : 0);
    while (IS_DIGIT(**p)) ++*p;
    return v;
}
/* now, @seconds, [2024-03-01] [12:30[:05.5]] [Z|UTC|+08:00] */
int ash_i_when(ash_shell *sh, const char *s, int utc, int64_t *out) {
    const int64_t now = ash_i_now();
    int64_t v, w = 0, x = 0, frac = 0;
    int y, m, d, neg, k;
    ash_tm t;
    if (!strcmp(s, "now")) return *out = now, 1;
    if (*s == '@') {
        neg = *++s == '-', s += neg;
        if (!number(&s, &v) || v > INT64_MAX / NS_IN_S - 1) return 0;
        v = v * NS_IN_S + fraction(&s);
        *out = neg ? -v : v;
        return !*s;
    }
    ash_i_tm(sh, now / NS_IN_S, utc, &t);
    t.hour = t.min = t.sec = t.off = 0;
    while (IS_SPACE(*s)) s++;
    if (!IS_DIGIT(*s)) return 0;
    if (strcspn(s, "-") == 4) {
        if (!number(&s, &v) || *s++ != '-' || !number(&s, &w) || *s++ != '-' || !number(&s, &x) || w > 12) return 0;
        ash_i_civil(ash_i_days(v, (int)w, (int)x), &y, &m, &d);
        if (d != x || m != w) return 0; /* 30 February is none */
        t.year = y, t.mon = m, t.day = d;
        if (*s == 'T') s++;
    }
    while (IS_SPACE(*s)) s++;
    if (IS_DIGIT(*s)) {
        x = 0;
        if (!number(&s, &v) || *s++ != ':' || number(&s, &w) != 2 || (*s == ':' && (s++, number(&s, &x) != 2)) || v > 23 || w > 59 || x > 60) return 0;
        frac = fraction(&s);
        t.hour = (int)v, t.min = (int)w, t.sec = (int)x;
    }
    while (IS_SPACE(*s)) s++;
    if (*s == 'Z' || !strncmp(s, "UTC", 3)) {
        utc = 1, s += *s == 'Z' ? 1 : 3;
    } else if (*s == '+' || *s == '-') {
        neg = *s++ == '-', k = number(&s, &v), w = k == 4 ? v % 100 : 0;
        if (k == 4) v /= 100;
        if (*s == ':') s++, number(&s, &w);
        utc = 1, t.off = (int)((v % 100 * 60 + w % 100) * (neg ? -60 : 60));
    }
    if (*s || !ash_i_untm(sh, &t, utc, out)) return 0;
    *out += frac;
    return 1;
}
FN(date) {
    static const char KIND[] = "dhmsn";
    const unsigned o = ash_i_opts(c, "ud:r:I?R", "utc=u,universal=u,date=d,reference=r,iso-8601=I,rfc-email=R");
    const char *fmt = o & 16 ? "%a, %d %b %Y %H:%M:%S %z" : "%a %b %e %H:%M:%S %Z %Y", *k;
    int64_t ns = c->sh->fam->flags & ASH_SANDBOX ? 0 : ash_i_now();
    ash_stat st;
    int e;
    c->utc = o & 1;
    if (c->argc > 1) ash_i_misuse(c, "extra operand '%s'", c->argv[1]);
    if (c->oa[2]) {
        if (!(k = strchr(KIND, *c->oa[2] ? *c->oa[2] : 'd'))) ash_i_misuse(c, "invalid argument '%s' for '--iso-8601'", c->oa[2]);
        fmt = ash_i_nth("%F\0%FT%H%:z\0%FT%H:%M%:z\0%FT%T%:z\0%FT%T,%N%:z", (int)(k - KIND));
    }
    if (c->argc) {
        if (*c->argv[0] != '+') ash_i_die(c, "invalid date '%s'", c->argv[0]); /* the clock is not set here */
        fmt = c->argv[0] + 1;
    }
    if (c->oa[1]) {
        if ((e = ash_i_stat(c->sh, c->oa[1], 1, &st)) != 0) ash_i_die(c, "%s: %e", c->oa[1], e);
        ns = st.mtime;
    }
    if (c->oa[0] && !ash_i_when(c->sh, c->oa[0], c->utc, &ns)) ash_i_die(c, "invalid date '%s'", c->oa[0]);
    ash_i_date_ns(c, &c->out, fmt, ns);
    ash_i_outc(c, '\n');
    return 0;
}

/* ------------------------------------------------------------------ about this system */

FN(uname) {
    static const char ORDER[] = "snrvmo";
    unsigned o = ash_i_opts(c, "snrvmoapi", "all=a,kernel-name=s,nodename=n,kernel-release=r,kernel-version=v,machine=m,operating-system=o,processor=p,hardware-platform=i");
    int i, any = 0;
    if (c->argc) ash_i_misuse(c, "extra operand '%s'", c->argv[0]);
    if (o & 64) o = 63;
    if (!o) o = 1;
    for (i = 0; i < 9; i++) {
        if (!(o >> i & 1)) continue;
        if (any) ash_i_outc(c, ' ');
        if (i > 6) ash_i_outs(c, "unknown");
        else ash_i_uname(ORDER[i], &c->out);
        any = 1;
    }
    ash_i_outc(c, '\n');
    return 0;
}
FN(nproc) {
    ash_i_outf(c, "%d\n", ash_i_nproc());
    return 0;
}
/* ------------------------------------------------------------------ seq, yes, expr */

static int64_t decimal(ash_call *c, const char *s, int64_t unit, int *k) { /* s * unit; k: digits behind the point */
    const int neg = *s == '-';
    const char *p = s + (neg || *s == '+');
    int64_t v, f = 0;
    int i, n = number(&p, &v);
    *k = 0;
    if (*p == '.')
        for (i = 0, p++; i < 9; i++) f = f * 10 + (IS_DIGIT(*p) ? ++*k, *p++ - '0' : 0);
    if (!n + !*k > 1 || *p || v > INT64_MAX / unit / 4) ash_i_misuse(c, "invalid floating point argument: '%s'", s);
    v = v * unit + f;
    return neg ? -v : v;
}
static void put_dec(ash_buf *b, int64_t v, int64_t unit, int k, int width) {
    uint64_t u = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    int i;
    if (v < 0) ash_i_putc(b, '-');
    ash_i_fmt(b, "%0*l", width - (v < 0) - (k ? k + 1 : 0), (int64_t)(u / (uint64_t)unit));
    if (!k) return;
    for (i = k, u %= (uint64_t)NS_IN_S; i < 9; i++) u /= 10;
    ash_i_fmt(b, ".%0*l", k, (int64_t)u);
}
FN(seq) {
    const unsigned o = ash_i_opts(c, "^-ws:", "equal-width=w,separator=s");
    const char *const sep = o & 2 ? c->oa[0] : "\n", *r;
    ash_buf *const b = ash_i_xbuf(c);
    int64_t unit = 1, d[3], v; /* first, step, last */
    int k[3] = {0, 0, 0}, i, p, width = 0;
    const int n = c->argc;
    if (!n) ash_i_misuse(c, "missing operand");
    if (n > 3) ash_i_misuse(c, "extra operand '%s'", c->argv[3]);
    for (i = 0; i < n; i++)
        if (strchr(c->argv[i], '.')) unit = NS_IN_S; /* fractions: up to nine digits */
    d[0] = d[1] = unit;
    for (i = 0; i < n; i++) p = i == n - 1 ? 2 : i, d[p] = decimal(c, c->argv[i], unit, &k[p]);
    if (!d[1]) ash_i_misuse(c, "invalid Zero increment value: '%s'", c->argv[1]);
    p = MAX(k[0], k[1]);
    if (o & 1) {
        put_dec(b, d[0], unit, p, 0);
        width = (int)b->n, b->n = 0;
        put_dec(b, d[0] + (d[2] - d[0]) / d[1] * d[1], unit, p, 0);
        width = MAX(width, (int)b->n);
        ash_i_xstr(c, b);
    }
    r = "";
    for (v = d[0]; d[1] > 0 ? v <= d[2] : v >= d[2]; v += d[1]) {
        ash_i_outs(c, r);
        r = sep;
        put_dec(&c->out, v, unit, p, width);
        ash_i_more(c);
        if (d[1] > 0 ? v > INT64_MAX - d[1] : v < INT64_MIN - d[1]) break;
    }
    if (*r || r == sep) ash_i_outc(c, '\n');
    return 0;
}

FN(yes) {
    ash_buf *const b = ash_i_xbuf(c);
    int i;
    size_t one;
    for (i = 1; i < c->argc; i++) ash_i_fmt(b, i > 1 ? " %s" : "%s", c->argv[i]);
    ash_i_puts(b, i > 1 ? "\n" : "y\n");
    for (one = b->n; b->n < 4096;) {
        ash_i_xstr(c, b);
        for (i = 0; (size_t)i < one; i++) ash_i_putc(b, b->p[i]);
    }
    for (;;) {
        ash_i_out(c, ash_i_xstr(c, b), b->n);
    }
}

static int is_null(const char *s) { /* "" or a zero */
    if (!*s) return 1;
    s += *s == '-';
    return *s && !s[strspn(s, "0")];
}
static const char *skip(const char *s, int64_t n) { /* characters */
    for (; n > 0 && *s; n--) ash_i_char(&s, strchr(s, 0));
    return s;
}
static char *match(ash_call *c, const char *s, const char *pat) {
    ptrdiff_t cap[2 * RE_GROUPS];
    ash_re *const re = ash_i_xre(c, pat, strlen(pat), RE_START, NULL);
    const int r = ash_i_re_exec(re, s, strlen(s), 0, cap);
    if (r < 0) ash_i_die(c, "error in regular expression matcher");
    if (!ash_i_re_groups(re)) return ash_i_xfmt(c, "%l", (int64_t)(r ? ash_i_utf8_len(s, (size_t)cap[1]) : 0));
    return ash_i_xdup(c, r && cap[2] >= 0 ? s + cap[2] : "", r && cap[2] >= 0 ? (size_t)(cap[3] - cap[2]) : 0);
}
static int at(const ash_call *c, const char *w) { return c->at < c->argc && !strcmp(c->argv[c->at], w); }
static char *expr(ash_call *c, int level);
static char *operand(ash_call *c) {
    const int left = c->argc - c->at;
    const char *s;
    char *a, *b;
    int64_t p, q;
    int r;
    if (left < 1 || ash_i_tick(c->sh, 1) || c->utc > 200) ash_i_die(c, "syntax error: missing argument after '%s'", c->at ? c->argv[c->at - 1] : c->name);
    s = c->argv[c->at++];
    if (!strcmp(s, "(")) {
        a = expr(c, 1);
        if (!at(c, ")")) ash_i_die(c, c->at < c->argc ? "syntax error: expecting ')' instead of '%s'" : "syntax error: expecting ')' after '%s'", c->argv[c->at < c->argc ? c->at : c->at - 1]);
        c->at++;
        return a;
    }
    if (left > 1 && !strcmp(s, "length")) return a = expr(c, 7), ash_i_xfmt(c, "%l", (int64_t)ash_i_utf8_len(a, strlen(a)));
    if (left > 3 && !strcmp(s, "substr")) {
        a = expr(c, 7), b = expr(c, 7);
        r = ash_i_int(b, &p) & ash_i_int(expr(c, 7), &q);
        s = r && p > 0 && q > 0 ? skip(a, p - 1) : "";
        return ash_i_xdup(c, s, (size_t)(skip(s, q) - s));
    }
    if (left > 1 && !strcmp(s, "+")) s = c->argv[c->at++];
    return ash_i_xdup(c, s, strlen(s));
}
static char *expr(ash_call *c, int level) {
    static const char OPS[] = "|\0&\0<\0<=\0=\0==\0!=\0>=\0>\0+\0-\0*\0/\0%\0:\0", LEVEL[] = "\1\2\3\3\3\3\3\3\3\4\4\5\5\5\6";
    char *a, *b;
    int k, r;
    int64_t p, q, v;
    if (level == 7) {
        c->utc++; /* how deep */
        a = operand(c);
        c->utc--;
        return a;
    }
    a = expr(c, level + 1);
    while (c->at < c->argc && (k = ash_i_index(OPS, c->argv[c->at], strlen(c->argv[c->at]))) >= 0 && LEVEL[k] == level) {
        c->at++;
        b = expr(c, level + 1);
        r = ash_i_int(a, &p) & ash_i_int(b, &q);
        v = 0;
        if (level == 1) {
            if (is_null(a)) a = is_null(b) ? ash_i_xfmt(c, "0") : b;
            continue;
        }
        if (level == 2) {
            if (is_null(a) || is_null(b)) a = ash_i_xfmt(c, "0");
            continue;
        }
        if (level == 6) {
            a = match(c, a, b);
            continue;
        }
        if (level == 3) {
            r = r ? (p > q) - (p < q) : strcmp(a, b);
            v = k == 2 ? r < 0 : k == 3 ? r <= 0 : k <= 5 ? !r : k == 6 ? r != 0 : k == 7 ? r >= 0 : r > 0;
        } else if (!r) {
            ash_i_die(c, "non-integer argument");
        } else if (k >= 12 && !q) {
            ash_i_die(c, "division by zero");
        } else if (k == 9 ? __builtin_add_overflow(p, q, &v) : k == 10 ? __builtin_sub_overflow(p, q, &v) : k == 11 ? __builtin_mul_overflow(p, q, &v) : k == 12 && q == -1 ? __builtin_sub_overflow((int64_t)0, p, &v) : 0) {
            ash_i_die(c, "number out of range");
        } else if (k >= 12 && q != -1) {
            v = k == 12 ? p / q : p % q;
        }
        a = ash_i_xfmt(c, "%l", v);
    }
    return a;
}
FN(expr) {
    char *r;
    c->bad = 2;
    c->argc--, c->argv++;
    if (at(c, "--")) c->argc--, c->argv++;
    if (!c->argc) ash_i_misuse(c, "missing operand");
    r = expr(c, 1);
    if (c->at < c->argc) ash_i_die(c, "syntax error: unexpected argument '%s'", c->argv[c->at]);
    ash_i_outf(c, "%s\n", r);
    return is_null(r);
}
