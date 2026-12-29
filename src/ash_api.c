/* ash_api.c - what include/acuens_sh.h promises: opening, closing, evaluating, the host's own files. */
#include "ash_internal.h"

void ash_opts_init(ash_opts *o) {
    if (!o) return;
    memset(o, 0, sizeof *o);
    o->max_expand_bytes = ASH_MAX_EXPAND_BYTES;
    o->max_pipe_bytes = ASH_MAX_PIPE_BYTES;
}

void ash_i_fam_unref(ash_fam *fam) {
    char **a;
    if (A_DEC(&fam->refs)) return;
    for (a = fam->allow; a && *a; a++) ash_i_free(*a);
    ash_i_free(fam->allow);
    while (fam->host) {
        ash_host_bi *h = fam->host;
        fam->host = h->next;
        ash_i_free(h->name);
        ash_i_free(h);
    }
    ash_i_sweep(fam, fam->keep > 1);
    ash_i_bfree(&fam->path_key);
    ash_i_bfree(&fam->path_val);
    ash_i_mutex_free(&fam->m);
    ash_i_mutex_free(&fam->io_m);
    ash_i_cond_free(&fam->c);
    ash_i_free(fam);
}

static int std_files(ash_shell *sh) {
    int i;
    for (i = 0; i < 3; i++) {
        ash_os h;
        ash_file *f = NULL;
        if (sh->fam->io.ctx || sh->fam->io.read || sh->fam->io.write) {
            if (!(f = ash_i_file(sh->fam, F_HOST))) return -1;
            f->host_fd = (int8_t)i;
        } else if (!ash_i_std(i, &h) && !(f = ash_i_file_os(sh->fam, h, 0))) {
            return -1;
        }
        ash_i_set_fd(sh, i, f);
    }
    return 0;
}

int ash_i_defaults(ash_shell *sh) {
    if (sh->fam->flags & ASH_RESTRICTED) ash_i_flag(sh, "PATH", V_READONLY, 0);
    sh->shopts |= S_ALIASES; /* as POSIX has it, and dash; Bash in a terminal only */
    return ash_i_set_quiet(sh, "IFS", " \t\n", 0) | ash_i_set_quiet(sh, "OPTIND", "1", 0) | ash_i_set_quiet(sh, "PS4", "+ ", 0);
}
static int give(ash_shell *sh, const char *name, ash_buf *b, int flags) {
    const int e = ash_i_set_quiet(sh, name, ash_i_str(b), flags);
    b->n = 0;
    return e;
}
static int variables(ash_shell *sh) {
    ASH_TABLE(char) DYN[] = "RANDOM\0SECONDS\0LINENO\0EPOCHSECONDS\0BASH_SUBSHELL\0";
    ASH_TABLE(char) VER[] = "3\0" "2\0" "57\0" "1\0acuens\0acuens-sh\0";
    int i = 0;
    ash_buf b = {0};
    int64_t level = 0;
    int e = 0;
    const char *s = ash_i_get(sh, "SHLVL");
    ash_stat x, y;
    if (s) ash_i_int(s, &level);
    ash_i_puti(&b, level < 0 || level > 1000 ? 1 : level + 1);
    e |= give(sh, "SHLVL", &b, V_EXPORT);
    ash_i_puti(&b, ash_i_getpid(1));
    e |= give(sh, "PPID", &b, 0);
    ash_i_puti(&b, ash_i_getpid(2));
    e |= ash_i_set_quiet(sh, "UID", ash_i_str(&b), 0) | give(sh, "EUID", &b, 0);
    e |= ash_i_set_quiet(sh, "BASH_VERSION", "3.2.57(1)-acuens", 0);
    for (s = VER; *s; s += strlen(s) + 1) e |= ash_i_set_at(sh, "BASH_VERSINFO", i++, s);
    e |= ash_i_set_quiet(sh, "ACUENS_SH", ASH_VERSION, 0);
#if ASH_WIN
    e |= ash_i_set_quiet(sh, "OSTYPE", "msys", 0);
    if (!ash_i_get(sh, "HOME") && (s = ash_i_get(sh, "USERPROFILE")) != NULL) {
        if (!ash_i_absolute(sh, s, &b)) e |= give(sh, "HOME", &b, V_EXPORT);
    }
#elif defined(__APPLE__)
    e |= ash_i_set_quiet(sh, "OSTYPE", "darwin", 0);
#else
    e |= ash_i_set_quiet(sh, "OSTYPE", "linux-gnu", 0);
#endif
    ash_i_uname('m', &b);
    e |= give(sh, "HOSTTYPE", &b, 0);
    s = ash_i_get(sh, "PWD"); /* the way it was reached, when it is the same place */
    if (!ASH_WIN && s && *s == '/' && !strstr(s, "/.") && !(sh->fam->flags & ASH_SANDBOX) && !ash_i_stat(sh, s, 1, &x) && !ash_i_stat(sh, sh->cwd, 1, &y) && x.dev == y.dev && x.ino == y.ino) {
        char *d = ash_i_dup(s, strlen(s));
        if (!d) {
            e = 1;
        } else {
            ash_i_free(sh->cwd);
            sh->cwd = d;
        }
    }
    e |= ash_i_set_quiet(sh, "PWD", sh->cwd, V_EXPORT);
    for (s = DYN; *s; s += strlen(s) + 1) e |= ash_i_flag(sh, s, V_DYN, V_UNSET | V_EXPORT);
    if (b.err) e = 1;
    ash_i_bfree(&b);
    return e | ash_i_defaults(sh);
}

int ash_open(ash_shell **out, const ash_opts *o) {
    ash_opts d;
    ash_fam *fam;
    ash_shell *sh;
    ash_buf b = {0};
    ash_arena a = {0};
    size_t n;
    int e = 0;
    if (!out) return ASH_ERR_ARG;
    *out = NULL;
    if (!o) {
        ash_opts_init(&d);
        o = &d;
    }
    if (o->flags & ~(unsigned)(ASH_RESTRICTED | ASH_SANDBOX)) return ASH_ERR_ARG;
    fam = (ash_fam *)ash_i_zalloc(sizeof *fam);
    sh = (ash_shell *)ash_i_zalloc(sizeof *sh);
    if (!fam || !sh) {
        ash_i_free(fam);
        ash_i_free(sh);
        return ASH_ERR_NOMEM;
    }
    fam->refs = 1;
    fam->flags = o->flags | (o->flags & ASH_SANDBOX ? ASH_RESTRICTED : 0);
    fam->max_steps = o->max_steps;
    fam->max_expand = o->max_expand_bytes && o->max_expand_bytes < ASH_MAX_EXPAND_BYTES ? o->max_expand_bytes : ASH_MAX_EXPAND_BYTES;
    fam->max_pipe = o->max_pipe_bytes && o->max_pipe_bytes < ASH_MAX_PIPE_BYTES ? o->max_pipe_bytes : ASH_MAX_PIPE_BYTES;
    fam->t0 = ash_i_mono();
    fam->mask0 = ash_i_umask(-1);
    ash_i_mutex_init(&fam->m);
    ash_i_mutex_init(&fam->io_m);
    ash_i_cond_init(&fam->c);
    sh->fam = fam;
    sh->top = 1;
    sh->mask = fam->mask0;
    sh->tok = ash_i_token(NULL);
    sh->par = ash_i_params(NULL, 0);
    sh->arg0 = o->arg0 ? ash_i_dup(o->arg0, strlen(o->arg0)) : ash_i_dup("acuens-sh", 9);
    if (!o->cwd && !(o->flags & ASH_SANDBOX)) ash_i_cwd(&b);
    else ash_i_puts(&b, o->cwd ? o->cwd : "/");
    sh->cwd = b.err ? NULL : ash_i_dup(ash_i_str(&b), b.n);
    ash_i_bfree(&b);
    if (o->cwd && sh->cwd && !(o->flags & ASH_SANDBOX)) {
        if (!ash_i_absolute(sh, o->cwd, &b)) {
            ash_i_free(sh->cwd);
            sh->cwd = ash_i_dup(ash_i_str(&b), b.n);
        }
        ash_i_bfree(&b);
    }
    if (!sh->tok || !sh->par || !sh->arg0 || !sh->cwd) e = 1;
    for (n = 0; o->allow && o->allow[n]; n++) {
    }
    if (!e && n) {
        if (!(fam->allow = (char **)ash_i_zalloc((n + 1) * sizeof *fam->allow))) e = 1;
        for (n = 0; !e && o->allow[n]; n++) e = !(fam->allow[n] = ash_i_dup(o->allow[n], strlen(o->allow[n])));
    }
    if (!e) {
        const char *const *env = o->env;
        if (!env) env = (const char *const *)ash_i_os_environ(&a);
        e = !env || ash_i_import_env(sh, env);
        ash_i_afree(&a);
    }
    if (!e) e = variables(sh) || std_files(sh);
    if (e) {
        ash_close(sh);
        return ASH_ERR_NOMEM;
    }
    *out = sh;
    return ASH_OK;
}

/* waits until the threads, all told to stop, are gone; programs that ignore SIGTERM have three seconds. always: also for
 * those that do not come back from a function of the host's; else they have the fifth of a second */
static void all_end(ash_shell *sh, int always) {
    ash_fam *const fam = sh->fam;
    int64_t end = ash_i_until(3 * (int64_t)NS_IN_S), host = ash_i_until(NS_IN_S / 5);
    int left;
    ash_i_lock(&fam->m);
    while ((left = A_GET(&fam->threads)) != 0) {
        const int64_t now = ash_i_mono();
        if (left > A_GET(&fam->hosting)) host = now + NS_IN_S / 5;
        if (!always && now >= host) break;
        ash_i_wait(&fam->c, &fam->m);
        if (now < end) continue;
        end = INT64_MAX;
        ash_i_unlock(&fam->m);
        ash_i_token_stop(fam, sh->tok, 137);
        ash_i_lock(&fam->m);
    }
    ash_i_unlock(&fam->m);
}

static int finish(ash_shell *sh, int wait);
void ash_close(ash_shell *sh) {
    ash_fam *fam;
    int i;
    if (!sh) return;
    fam = sh->fam;
    if (sh->tok) {
        finish(sh, 0);
        ash_i_token_stop(fam, sh->tok, 143);
    }
    for (i = 0; i < ASH_NFD; i++) ash_i_set_fd(sh, i, NULL); /* whoever waits for these to be read is told that nobody will */
    all_end(sh, 1);
    while (A_GET(&fam->refs) > 1) ash_i_sleep(sh, 0);
    ash_i_unfork(sh);
}

/* ------------------------------------------------------------------ evaluating */

static int enter(ash_shell *sh) {
    if (!sh->top) return ASH_ERR_ARG;
    sh->jump = J_NONE;
    sh->stop = 0;
    sh->exited = 0;
    A_SET(&sh->fam->steps, 0); /* jobs of the last one may go on */
    return 0;
}
static int result(ash_shell *sh, int nested) {
    const int off = A_GET(&sh->tok->why), over = A_GET(&sh->fam->limit); /* in this order: ash_i_tick sets them in the other */
    int r = sh->status & 255;
    if (sh->jump == J_EXIT) sh->exited = 1;
    if (sh->stop) r = sh->stop;
    else if (over) r = ASH_ERR_LIMIT;
    else if (off) r = ASH_ERR_CANCELLED;
    if (nested) return r;
    sh->jump = J_NONE;
    if (over || off) { /* a job that did not look while these are set would go on, or find the steps used up and stop what comes next */
        all_end(sh, 0);
        A_SET(&sh->fam->limit, 0);
        A_SET(&sh->tok->why, 0);
    }
    return r;
}

int ash_eval(ash_shell *sh, const char *text, size_t n) {
    char saved[128];
    int e;
    if (!sh || !text) return ASH_ERR_ARG;
    if (n == ASH_NTS) n = strlen(text);
    if (sh->depth) { /* from a built-in of the host's */
        ash_i_run_text(sh, text, n, 1);
        return result(sh, 1);
    }
    if ((e = enter(sh)) != 0) return e;
    ash_i_block_pipe_signal(saved, 1);
    ash_i_run_text(sh, text, n, 1);
    e = result(sh, 0);
    ash_i_block_pipe_signal(saved, 0);
    return e;
}

int ash_eval_file(ash_shell *sh, const char *path) {
    char saved[128];
    const char *file;
    int e, bad;
    if (!sh || !path) return ASH_ERR_ARG;
    if (!sh->depth && (e = enter(sh)) != 0) return e;
    ash_i_block_pipe_signal(saved, 1);
    file = sh->file;
    sh->file = path;
    bad = ash_i_push(sh, "main", path);
    if (!bad) {
        sh->sourcing++;
        bad = ash_i_run_file(sh, path) < 0;
        sh->sourcing--;
        if (sh->jump == J_RETURN) sh->jump = J_NONE;
        sh->frames_n -= 2;
    }
    sh->file = file;
    if (bad && !sh->stop) sh->stop = sh->status == E_NOMEM ? ASH_ERR_NOMEM : ASH_ERR_IO, sh->status = 127;
    e = result(sh, sh->depth != 0);
    ash_i_block_pipe_signal(saved, 0);
    return e;
}

static int finish(ash_shell *sh, int wait) {
    char saved[128];
    int st;
    ash_i_block_pipe_signal(saved, 1);
    A_SET(&sh->fam->steps, 0);
    st = ash_i_finish(sh, wait);
    result(sh, 0); /* what stopped it does not stop what comes next */
    ash_i_block_pipe_signal(saved, 0);
    return st;
}
int ash_finish(ash_shell *sh) { return sh && sh->top ? finish(sh, 1) : ASH_ERR_ARG; }
void ash_cancel(ash_shell *sh) {
    ash_fam *const fam = sh ? sh->fam : NULL;
    if (!fam) return;
    A_INC(&fam->refs); /* who hears of it may close sh at once: ash_close waits for this one */
    ash_i_token_stop(fam, sh->tok, 143);
    (void)A_DEC(&fam->refs);
}
void ash_i_signal(ash_shell *sh, int t) {
    if (A_GET(&sh->fam->ignored) >> t & 1) return;
    A_INC(&sh->fam->sigs); /* first: who sees the signal knows that it is a new one */
    A_SET(&sh->fam->sig, t);
}

int ash_set_args(ash_shell *sh, int argc, const char *const *argv) {
    ash_params *p;
    if (!sh || argc < 0 || (argc && !argv)) return ASH_ERR_ARG;
    if (!(p = ash_i_params((char *const *)(uintptr_t)argv, argc))) return ASH_ERR_NOMEM;
    ash_i_params_unref(sh->par);
    sh->par = p;
    return ASH_OK;
}
int ash_set_var(ash_shell *sh, const char *name, const char *value, int exported) {
    const ash_item *it;
    if (!sh || !name || !ash_i_isname(name, strlen(name))) return ASH_ERR_ARG;
    it = ash_i_var(sh, name);
    if (it && it->flags & V_READONLY) return ASH_ERR;
    if (!value) return ash_i_unset(sh, name) ? ASH_ERR : ASH_OK;
    if (!ash_i_set_quiet(sh, name, value, exported ? V_EXPORT : 0)) return ASH_OK;
    if (!sh->depth) sh->stop = 0, sh->jump = J_NONE;
    return ASH_ERR_NOMEM;
}
const char *ash_get_var(ash_shell *sh, const char *name) { return sh && name ? ash_i_get(sh, name) : NULL; }
int ash_last_status(const ash_shell *sh) { return sh ? sh->status & 255 : 0; }
int ash_exited(const ash_shell *sh) { return sh ? sh->exited : 0; }

int ash_register_builtin(ash_shell *sh, const char *name, ash_builtin_fn fn, void *user) {
    ash_host_bi *h;
    if (!sh || !name || !*name || !fn) return ASH_ERR_ARG;
    if (!(h = (ash_host_bi *)ash_i_zalloc(sizeof *h)) || !(h->name = ash_i_dup(name, strlen(name)))) {
        ash_i_free(h);
        return ASH_ERR_NOMEM;
    }
    h->fn = fn, h->user = user;
    ash_i_lock(&sh->fam->m);
    h->next = sh->fam->host; /* the last one of a name is found first */
    sh->fam->host = h;
    ash_i_unlock(&sh->fam->m);
    return ASH_OK;
}

int ash_set_io(ash_shell *sh, const ash_io *io) {
    static const ash_io NONE = {0};
    if (!sh || !sh->top || sh->depth) return ASH_ERR_ARG;
    ash_i_lock(&sh->fam->io_m);
    sh->fam->io = io ? *io : NONE;
    if (io && !io->ctx && !io->read && !io->write) sh->fam->io.ctx = &sh->fam->io; /* all discarded: still the host's */
    ash_i_unlock(&sh->fam->io_m);
    return std_files(sh) ? ASH_ERR_NOMEM : ASH_OK;
}

static ptrdiff_t mem_read(void *ctx, void *p, size_t n) {
    ash_mem *m = (ash_mem *)ctx;
    const size_t left = m->in && m->in_n > m->in_at ? m->in_n - m->in_at : 0;
    if (n > left) n = left;
    if (n) memcpy(p, m->in + m->in_at, n);
    m->in_at += n;
    return (ptrdiff_t)n;
}
static int mem_write(void *ctx, int fd, const void *p, size_t n) {
    ash_mem *m = (ash_mem *)ctx;
    char **d = fd == 2 ? &m->err : &m->out;
    size_t *k = fd == 2 ? &m->err_n : &m->out_n, *cap = fd == 2 ? &m->err_cap : &m->out_cap;
    const size_t max = m->max ? m->max : (size_t)64 << 20, used = m->out_n + m->err_n;
    if (used > max || n > max - used || n >= ASH_ALLOC_MAX - *k) return m->cut = 1;
    if (*k + n + 1 > *cap) {
        const size_t c = *k + n < 128 ? 256 : *k + n < ASH_ALLOC_MAX / 2 ? (*k + n + 1) * 2 : ASH_ALLOC_MAX;
        char *t = (char *)ash_i_realloc(*d, c);
        if (!t) return m->cut = 1;
        *d = t, *cap = c;
    }
    if (n) memcpy(*d + *k, p, n);
    *k += n;
    (*d)[*k] = 0;
    return 0;
}
void ash_io_memory(ash_io *io, ash_mem *m) {
    io->ctx = m;
    io->read = mem_read;
    io->write = mem_write;
}
void ash_mem_free(ash_mem *m) {
    ash_i_free(m->out);
    ash_i_free(m->err);
    m->out = m->err = NULL;
    m->out_n = m->err_n = m->out_cap = m->err_cap = 0;
}
