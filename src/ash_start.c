/*
 * ash_start.c - what the program does and the library never does by itself: the environment of a portable
 * root (a folder with bin/, etc/profile, home/ and the like), the start-up files, and --exec-json.
 */
#include "ash_internal.h"

/* ------------------------------------------------------------------ the environment */

static void give(ash_shell *sh, const char *name, const char *v) {
    if (v) (void)ash_i_set_quiet(sh, name, v, V_EXPORT);
}
static const char *value(ash_shell *sh, const char *name) { /* NULL: not set, or empty */
    const char *const v = ash_i_get(sh, name);
    return v && *v ? v : NULL;
}
static int is(ash_shell *sh, const char *path, char type) {
    ash_stat st;
    return path && !ash_i_stat(sh, path, 1, &st) && st.type == type;
}
/* with / everywhere (Windows) and none at the end; in sh->mem, NULL: no memory */
static char *plain_path(ash_shell *sh, const char *s) {
    char *const p = ash_i_keep(sh, s);
    size_t i;
    if (!p) return NULL;
    for (i = 0; ASH_WIN && p[i]; i++)
        if (p[i] == '\\') p[i] = '/';
    for (i = strlen(p); i > ash_i_root_len(p) && p[i - 1] == '/';) p[--i] = 0;
    return p;
}
static const char *root_of(ash_shell *sh) { /* the portable root, or NULL */
    const char *s = value(sh, "ACUENS_ROOT");
    ash_buf b = {0};
    char *root = NULL;
    size_t n;
    if (s) {
        if ((s = plain_path(sh, s)) != NULL) give(sh, "ACUENS_ROOT", s);
        return s;
    }
    if (!ash_i_program(&b) && (root = plain_path(sh, ash_i_str(&b))) != NULL) { /* ROOT/bin/acuens-sh */
        char *const base = root + (ash_i_base(root) - root);
        n = (size_t)(base - root);
        if (n > 5 && !strncmp(base - 5, ASH_WIN && base[-4] == 'B' ? "/Bin/" : "/bin/", 5)) root[n - 5] = 0;
        else root = NULL;
        if (root && !is(sh, s = ash_i_afmt(sh, "%s/etc/profile", root), 'f') && !is(sh, s = ash_i_afmt(sh, "%s/opt/mingw64/bin", root), 'd')) root = NULL;
        if (root && s) {
            give(sh, "ACUENS_ROOT", root);
            give(sh, "SHELL", ash_i_afmt(sh, ASH_WIN ? "%s/bin/acuens-sh.exe" : "%s/bin/acuens-sh", root));
        }
    }
    ash_i_bfree(&b);
    return root;
}
/* D:/x as /d/x behind a colon: an entry of PATH as scripts have them */
static void add_path(ash_shell *sh, ash_buf *b, const char *dir) {
    if (!dir || !is(sh, dir, 'd')) return;
    if (b->n) ash_i_putc(b, ':');
    if (IS_ALPHA(*dir) && dir[1] == ':') ash_i_fmt(b, "/%c", TO_LOWER(*dir)), dir += 2;
    ash_i_puts(b, dir);
}
static void environment(ash_shell *sh) {
    ASH_TABLE(char) XDG[] = "XDG_CONFIG_HOME\0.config\0XDG_DATA_HOME\0.local/share\0XDG_CACHE_HOME\0.cache\0";
    ASH_TABLE(char) MSYS[] = "MSYSTEM\0MSYSTEM_PREFIX\0MSYSTEM_CARCH\0MSYSTEM_CHOST\0MINGW_PREFIX\0MINGW_CHOST\0MSYS2_PATH_TYPE\0LOGINSHELL\0";
    const char *const root = root_of(sh), *host, *user, *s, *home;
    const char *const mode = value(sh, "ACUENS_HOME_MODE"), *const keep = value(sh, "ACUENS_KEEP_ENV");
    ash_buf b = {0};
    char *p;
    /* where the system thinks home is; a shell inside such a shell was told already */
    if (!ASH_WIN || !(host = value(sh, "USERPROFILE"))) {
        host = value(sh, "HOME");
        s = root ? ash_i_afmt(sh, "%s/home/", root) : NULL;
        if (s && host && !strncmp(host, s, strlen(s)) && value(sh, "HOST_HOME")) host = value(sh, "HOST_HOME");
    }
    if (host && (host = plain_path(sh, host)) != NULL) give(sh, "HOST_HOME", host);
    if (!(user = value(sh, "ACUENS_USER")) && !(user = value(sh, "USER")) && !(user = value(sh, "USERNAME")) && (ash_i_login_name(&b) || !*(user = ash_i_str(&b)))) user = "user";
    user = ash_i_keep(sh, user);
    give(sh, "USER", user);
    ash_i_bfree(&b);
    if (!root || sh->stop) return;
    if (mode && !strcmp(mode, "host")) {
        give(sh, "HOME", host);
    } else {
        if (!(p = ash_i_keep(sh, user))) return;
        for (home = p; *p; p++) /* one folder, whatever it is called */
            if ((uint8_t)*p < 32 || strchr("/\\:*?\"<>|", *p) || (*p == '.' && !p[strspn(p, ".")])) *p = '_';
        home = ash_i_afmt(sh, "%s/home/%s", root, home);
        if (!home) return;
        if (ash_i_mkdirs(sh, home, 0700)) home = host;
        give(sh, "HOME", home);
        for (s = XDG; home && *s; s = ash_i_nth(s, 2))
            if (!value(sh, s)) give(sh, s, ash_i_afmt(sh, "%s/%s", home, ash_i_nth(s, 1)));
        s = ash_i_afmt(sh, "%s/var/tmp", root);
        if (s && !ash_i_mkdirs(sh, s, 0700)) {
            give(sh, "TMPDIR", s);
            if (ASH_WIN && !ash_i_native(sh, s, &b)) {
                for (p = b.p; p && *p; p++)
                    if (*p == '/') *p = '\\';
                give(sh, "TEMP", b.p);
                give(sh, "TMP", b.p);
            }
            ash_i_bfree(&b);
        }
    }
    if (ASH_WIN && !(keep && !strcmp(keep, "1")) && (is(sh, ash_i_afmt(sh, "%s/opt/mingw64/bin", root), 'd') || is(sh, ash_i_afmt(sh, "%s/etc/profile", root), 'f')) && !sh->stop) {
        const char *win = value(sh, "SYSTEMROOT");
        for (s = MSYS; *s; s = ash_i_nth(s, 1)) ash_i_flag(sh, s, 0, V_READONLY), ash_i_unset(sh, s);
        if (!win || !(win = plain_path(sh, win)) || (strlen(win) == 10 && (*win | 32) == 'c' && (win[3] | 32) == 'w')) win = "C:/Windows";
        add_path(sh, &b, ash_i_afmt(sh, "%s/bin", root));
        add_path(sh, &b, ash_i_afmt(sh, "%s/opt/mingw64/bin", root));
        add_path(sh, &b, ash_i_afmt(sh, "%s/opt/git/cmd", root));
        add_path(sh, &b, ash_i_afmt(sh, "%s/System32", win));
        add_path(sh, &b, win);
        if (b.err) ash_i_oom(sh);
        else give(sh, "PATH", ash_i_str(&b));
        ash_i_bfree(&b);
    }
}

/* ------------------------------------------------------------------ start-up files */

/* What goes wrong in one of them is said, and the next command follows; only `exit` ends the shell. */
static void run_file(ash_shell *sh, const char *path) {
    const char *const file = sh->file;
    const int line = sh->line;
    if (!path || sh->jump || sh->stop || !is(sh, path, 'f')) return;
    sh->file = path, sh->cond++, sh->sourcing++;
    if (!ash_i_push(sh, "source", path)) {
        if (ash_i_run_file(sh, path) < 0) ash_i_say(sh, "%s: %s: %e", sh->arg0, path, sh->status);
        sh->frames_n -= 2;
    }
    sh->file = file, sh->line = line, sh->cond--, sh->sourcing--;
    if (sh->jump != J_EXIT) sh->jump = J_NONE, sh->status = 0;
}
static int same_file(ash_shell *sh, const char *a, const char *b) {
    ash_buf x = {0}, y = {0};
    const int r = a && b && !ash_i_realpath(sh, a, 0, &x) && !ash_i_realpath(sh, b, 0, &y) && !strcmp(ash_i_str(&x), ash_i_str(&y));
    ash_i_bfree(&x);
    ash_i_bfree(&y);
    return r;
}
void ash_i_start(ash_shell *sh, int how) {
    const int login = how & START_LOGIN && !(how & START_NOPROFILE), rc = how & START_INTERACTIVE && !(how & START_NORC);
    const char *home, *env, *s, *t;
    const ash_mark m = ash_i_mark(&sh->mem);
    if (!login && !rc) return;
    environment(sh);
    home = value(sh, "HOME");
    if (login) {
        if ((s = value(sh, "ACUENS_ROOT")) != NULL) run_file(sh, ash_i_afmt(sh, "%s/etc/profile", s));
        home = value(sh, "HOME");
        if (home) run_file(sh, ash_i_afmt(sh, "%s/.profile", home));
        home = value(sh, "HOME");
    }
    if (rc) {
        s = home ? ash_i_afmt(sh, "%s/.ashrc", home) : NULL;
        run_file(sh, s);
        t = (env = value(sh, "XDG_CONFIG_HOME")) != NULL ? ash_i_afmt(sh, "%s/acuens/shrc", env) : home ? ash_i_afmt(sh, "%s/.config/acuens/shrc", home) : NULL;
        if (!same_file(sh, s, t)) run_file(sh, t);
        if ((env = value(sh, "ENV")) != NULL && (env = ash_i_expand_text(sh, env)) != NULL && !same_file(sh, env, s) && !same_file(sh, env, t)) run_file(sh, env);
    }
    if (!sh->jump) ash_i_release(&sh->mem, m);
}

/* ------------------------------------------------------------------ --exec-json */

enum { FLUSH = 16384 };
struct ash_exec {
    ash_shell *sh;
    size_t max;
    int64_t until; /* 0: as long as it takes */
    int64_t began;
    ash_buf b[2]; /* what came, up to max bytes */
    ash_buf line; /* has all the room it will need */
    uint64_t n[2];
    ash_mutex m;
    ash_cond c;
    int done, watching, late;
};
static int took(void *ctx, int fd, const void *p, size_t n) {
    ash_exec *const x = (ash_exec *)ctx;
    const int i = fd == 2;
    ash_i_lock(&x->m);
    if (!x->done && x->n[i] == x->b[i].n && !x->b[i].err) ash_i_put(&x->b[i], p, MIN(n, x->max - x->b[i].n)); /* no memory: as if it had been too much */
    x->n[i] += x->done ? 0 : n;
    ash_i_unlock(&x->m);
    return 0;
}
static void watch(void *arg) {
    ash_exec *const x = (ash_exec *)arg;
    ash_i_lock(&x->m);
    while (!x->done && ash_i_mono() < x->until) ash_i_wait(&x->c, &x->m);
    if (!x->done) {
        const int64_t end = ash_i_until(NS_IN_S);
        x->late = 1;
        ash_cancel(x->sh); /* with every program it started, and those they started */
        while (!x->done && ash_i_mono() < end) ash_i_wait(&x->c, &x->m);
        ash_i_token_stop(x->sh->fam, x->sh->tok, 137); /* and for one that would rather not */
    }
    x->watching = 0;
    ash_i_wake(&x->c);
    ash_i_unlock(&x->m);
}
/* standard output and errors of sh are kept from now on, up to max bytes each; ms > 0: it ends after so long */
ash_exec *ash_i_exec_new(ash_shell *sh, size_t max, int64_t ms) {
    ash_exec *const x = (ash_exec *)ash_i_zalloc(sizeof *x);
    int i;
    if (!x) return NULL;
    x->sh = sh, x->max = MIN(max, (size_t)ASH_EXEC_OUTPUT_MOST), x->began = ash_i_mono();
    ash_i_mutex_init(&x->m);
    ash_i_cond_init(&x->c);
    if (ash_i_room(&x->line, 2 * FLUSH)) return ash_i_exec_free(x), (ash_exec *)NULL;
    ash_i_lock(&sh->fam->io_m);
    sh->fam->io.ctx = x, sh->fam->io.write = took, sh->fam->io.read = NULL;
    ash_i_unlock(&sh->fam->io_m);
    for (i = !(sh->fd[0] && IS_TTY(sh->fd[0])); i < 3; i++) { /* nobody is at a terminal, and who reads one is not in a group of its own */
        ash_file *const f = ash_i_file(sh->fam, i ? F_HOST : F_NULL);
        if (!f) break;
        f->host_fd = (int8_t)i;
        ash_i_set_fd(sh, i, f);
    }
    if (i == 3 && ms > 0) {
        x->until = ash_i_until(ms > INT64_MAX / 2000000 ? INT64_MAX / 2 : ms * 1000000), x->watching = 1;
        if (ash_i_thread(watch, x)) x->watching = 0, i = 0;
    }
    if (i == 3) {
        if (x->until) A_ADD(&sh->fam->own_groups, 1), A_SET(&sh->fam->keep, 1); /* so that all of it can be ended */
        return x;
    }
    ash_set_io(sh, NULL);
    ash_i_exec_free(x);
    return NULL;
}
static void flush_to(ash_buf *b, void (*put)(void *, const char *, size_t), void *ctx, size_t least) {
    if (b->n < least) return;
    put(ctx, ash_i_str(b), b->n);
    b->n = 0;
}
static void text(ash_buf *b, const char *s, size_t n, void (*put)(void *, const char *, size_t), void *ctx) { /* as JSON has it, whatever the bytes are */
    const char *const e = s + n;
    ash_i_putc(b, '"');
    while (s < e) {
        const char *const at = s;
        const uint32_t c = ash_i_char(&s, e);
        if (c == '"' || c == '\\') ash_i_fmt(b, "\\%c", (int)c);
        else if (c == '\n') ash_i_puts(b, "\\n");
        else if (c == '\t') ash_i_puts(b, "\\t");
        else if (c == '\r') ash_i_puts(b, "\\r");
        else if (c < 32) ash_i_fmt(b, "\\u00%c%c", c < 16 ? '0' : '1', "0123456789abcdef"[c & 15]);
        else if (c >= ASH_BAD_CHAR) ash_i_puts(b, "\\uFFFD");
        else ash_i_put(b, at, (size_t)(s - at));
        flush_to(b, put, ctx, FLUSH);
    }
    ash_i_putc(b, '"');
}
/* one line of JSON about what happened, in pieces; st: the exit status so far. The one that counts */
int ash_i_exec_end(ash_exec *x, int st, void (*put)(void *, const char *, size_t), void *ctx) {
    ASH_TABLE(char) NAME[][8] = {"stdout", "stderr"};
    ash_shell *const sh = x->sh;
    ash_buf b = x->line;
    int i, limited, stopped;
    ash_i_lock(&x->m);
    x->done = 1;
    ash_i_wake(&x->c);
    while (x->watching) ash_i_wait(&x->c, &x->m);
    ash_i_unlock(&x->m);
    if (x->until) {
        A_ADD(&sh->fam->own_groups, -1);
        A_SET(&sh->fam->keep, x->late ? 2 : 0);
        ash_i_sweep(sh->fam, x->late);
    }
    limited = !x->late && A_GET(&sh->fam->limit), stopped = !x->late && !limited && (sh->fam->ended_by || ash_i_stopped(sh));
    if (x->late || limited) st = 124;
    st &= 255;
    ash_i_fmt(&b, "{\"schema\":\"acuens-sh-exec/1\",\"exit_code\":%d,\"timed_out\":%s,\"step_limited\":%s,\"cancelled\":%s,\"duration_ms\":%l,\"cwd\":", st, x->late ? "true" : "false",
              limited ? "true" : "false", stopped ? "true" : "false", (ash_i_mono() - x->began) / 1000000);
    text(&b, sh->cwd, strlen(sh->cwd), put, ctx);
    for (i = 0; i < 2; i++) {
        const char *const s = ash_i_str(&x->b[i]);
        size_t n = x->b[i].n;
        size_t k = 1;
        if (x->n[i] > n) { /* not in the middle of a character */
            while (k < 3 && k < n && ((uint8_t)s[n - k] & 0xc0) == 0x80) k++;
            if (k <= n && k < ((uint8_t)s[n - k] >= 0xf0 ? 4u : (uint8_t)s[n - k] >= 0xe0 ? 3u : (uint8_t)s[n - k] >= 0xc2 ? 2u : 1u)) n -= k;
        }
        ash_i_fmt(&b, ",\"%s\":", NAME[i]);
        text(&b, s, n, put, ctx);
    }
    for (i = 0; i < 2; i++) ash_i_fmt(&b, ",\"%s_bytes\":%l", NAME[i], (int64_t)x->n[i]);
    for (i = 0; i < 2; i++) ash_i_fmt(&b, ",\"%s_truncated\":%s", NAME[i], x->n[i] > x->b[i].n ? "true" : "false");
    ash_i_puts(&b, "}\n");
    flush_to(&b, put, ctx, 0);
    x->line = b;
    return st;
}
void ash_i_exec_free(ash_exec *x) { /* once the shell is closed, or has another ash_io */
    if (!x) return;
    ash_i_bfree(&x->b[0]);
    ash_i_bfree(&x->b[1]);
    ash_i_bfree(&x->line);
    ash_i_mutex_free(&x->m);
    ash_i_cond_free(&x->c);
    ash_i_free(x);
}
