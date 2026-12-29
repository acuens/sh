/*
 * ash_eval.c - runs the tree. What other shells do with fork() is done here with a second context: a
 * subshell, a $(...), a background job and every stage of a pipeline get their own ash_shell that
 * shares files and variables with this one until either changes them. Stages and jobs have threads.
 */
#include "ash_internal.h"

enum { MAX_DEPTH = 400, MAX_JOBS = 1024 };

static int run_fg(ash_shell *sh, const ash_node *n);
static int pure(ash_shell *sh, const ash_node *n, int depth);

int ash_i_oom(ash_shell *sh) {
    if (!sh->stop) {
        ASH_TABLE(char) M[] = "acuens-sh: out of memory\n";
        sh->stop = ASH_ERR_NOMEM;
        if (sh->fd[2]) (void)ash_i_write(sh, sh->fd[2], M, sizeof M - 1);
    }
    sh->jump = J_EXIT;
    sh->status = 2;
    return -1;
}
static int done(ash_shell *sh, int st) { return sh->jump ? sh->status : (sh->status = st); }

/* ------------------------------------------------------------------ contexts */

void ash_i_set_fd(ash_shell *sh, int fd, ash_file *f) {
    ash_file *old = sh->fd[fd];
    sh->fd[fd] = f;
    ash_i_file_unref(old);
}

int ash_i_push(ash_shell *sh, const char *name, const char *file) {
    if (sh->frames_n + 2 > sh->frames_cap) {
        const int cap = sh->frames_cap ? sh->frames_cap * 2 : 8;
        const char **p = (const char **)ash_i_realloc((void *)(uintptr_t)sh->frames, (size_t)cap * sizeof *p);
        if (!p) return ash_i_oom(sh);
        sh->frames = p, sh->frames_cap = cap;
    }
    sh->frames[sh->frames_n++] = name;
    sh->frames[sh->frames_n++] = file ? file : "environment";
    return 0;
}

ash_shell *ash_i_fork(ash_shell *sh) {
    ash_shell *s = (ash_shell *)ash_i_alloc(sizeof *s);
    ash_job *j;
    int i;
    if (!s) return ash_i_oom(sh), (ash_shell *)NULL;
    (void)ash_i_tick(sh, 16 + sh->vars.n / 64); /* more work than a command; whoever runs next looks whether it is time to stop */
    *s = *sh;
    memset(&s->mem, 0, offsetof(ash_shell, arg0) - offsetof(ash_shell, mem));
    s->sub++;
    s->rnd = sh->rnd * 1664525u + 1013904223u;
    if (sh->rnd) sh->rnd = s->rnd * 69069u + 1;
    A_INC(&s->fam->refs);
    A_INC(&s->tok->refs);
    A_INC(&s->par->refs);
    if (s->prog) A_INC(&s->prog->refs);
    for (i = 0; i < ASH_NFD; i++) ash_i_file_ref(s->fd[i]);
    for (i = 0; i < T_COUNT; i++) { /* ignored ones stay so */
        s->trap[i] = NULL;
        if (i != T_EXIT && i != T_ERR && sh->trap[i] && !*sh->trap[i] && !(s->trap[i] = ash_i_sdup(""))) ash_i_oom(s);
    }
    if (ash_i_tab_copy(&s->vars, &sh->vars) | ash_i_tab_copy(&s->fns, &sh->fns) | ash_i_tab_copy(&s->aliases, &sh->aliases)) ash_i_oom(s);
    for (i = 0, j = sh->jobs; j; j = j->next) i++;
    if (i && !(s->above = (ash_job **)ash_i_alloc((size_t)i * sizeof *s->above))) ash_i_oom(s);
    for (j = sh->jobs; j && s->above; j = j->next) A_INC(&j->refs), s->above[s->above_n++] = j;
    s->arg0 = ash_i_sdup(sh->arg0), s->cwd = ash_i_sdup(sh->cwd);
    if (!s->arg0 || !s->cwd) ash_i_oom(s);
    if (s->file) s->file = ash_i_keep(s, sh->file);
    for (i = 0; i < sh->frames_n && !s->stop; i += 2) ash_i_push(s, ash_i_keep(s, sh->frames[i]), ash_i_keep(s, sh->frames[i + 1])); /* the names must outlive the functions around */
    if (!s->stop) return s;
    sh->stop = s->stop;
    ash_i_unfork(s);
    ash_i_oom(sh);
    return NULL;
}

void ash_i_unfork(ash_shell *s) {
    ash_fam *fam;
    int i;
    if (!s) return;
    fam = s->fam;
    for (i = 0; i < ASH_NFD; i++) ash_i_file_unref(s->fd[i]);
    for (i = 0; i < T_COUNT; i++) ash_i_free(s->trap[i]);
    while (s->jobs) {
        ash_job *j = s->jobs;
        s->jobs = j->next;
        ash_i_job_unref(j);
    }
    while (s->above_n) ash_i_job_unref(s->above[--s->above_n]);
    ash_i_free(s->above);
    while (s->saved_n--) {
        ash_i_item_unref(s->saved[s->saved_n].old);
        ash_i_free(s->saved[s->saved_n].name);
    }
    ash_i_free(s->saved);
    ash_i_tab_free(&s->vars);
    ash_i_tab_free(&s->fns);
    ash_i_tab_free(&s->aliases);
    ash_i_free(s->act);
    ash_i_params_unref(s->par);
    ash_i_prog_unref(s->prog);
    ash_i_free(s->pipe_status);
    ash_i_free((void *)(uintptr_t)s->frames);
    ash_i_free(s->arg0);
    ash_i_free(s->cwd);
    ash_i_afree(&s->mem);
    ash_i_token_unref(s->tok);
    ash_i_free(s);
    ash_i_fam_unref(fam);
}
/* the end of the subshell s; its exit status */
static int finish(ash_shell *sh, ash_shell *s) {
    const int st = ash_i_finish(s, 0);
    if (s->stop) sh->stop = s->stop;
    ash_i_unfork(s);
    return st;
}

void ash_i_clean(ash_shell *sh) {
    size_t n, k;
    int i;
    ash_item **v = ash_i_sorted(sh, &sh->vars, &n);
    for (k = 0; v && k < n; k++) {
        const int stays = v[k]->flags & (V_EXPORT | V_DYN);
        if (!stays || !(sh->fam->flags & ASH_RESTRICTED)) ash_i_flag(sh, v[k]->name, 0, V_READONLY);
        if (!stays) ash_i_unset(sh, v[k]->name);
    }
    ash_i_tab_free(&sh->fns);
    ash_i_tab_free(&sh->aliases);
    for (i = 0; i < T_COUNT; i++)
        if (sh->trap[i] && *sh->trap[i]) ash_i_free(sh->trap[i]), sh->trap[i] = NULL;
    sh->opts = sh->shopts = sh->status = sh->cond = sh->calls = sh->fn_calls = sh->sub = sh->frames_n = 0;
    sh->file = sh->what = NULL;
    sh->last_bg = 0;
    ash_i_defaults(sh);
}

/* ------------------------------------------------------------------ redirections */

typedef struct saved_fd {
    int fd;
    ash_file *old;
} saved_fd;

/* f takes the place of fd; sv: what was there is kept for later */
static void use(ash_shell *sh, int fd, ash_file *f, saved_fd *sv, int *n) {
    if (!sv) {
        ash_i_set_fd(sh, fd, f);
        return;
    }
    sv[*n].fd = fd, sv[(*n)++].old = sh->fd[fd];
    sh->fd[fd] = f;
}
static void put_back(ash_shell *sh, const saved_fd *sv, int n) {
    while (n--) ash_i_set_fd(sh, sv[n].fd, sv[n].old);
}

/* 0, or a message was given. sv has room for two entries each. */
static int redirect(ash_shell *sh, const ash_redir *r, saved_fd *sv, int *n) {
    for (; r; r = r->next) {
        const char *s;
        ash_file *f = NULL;
        ash_list l = {0};
        int64_t from;
        int fd = r->fd, op = r->op, e = E_BADF;
        if (fd > 9) {
            s = ash_i_num(sh, fd);
            goto failed;
        }
        if (fd < 0) fd = op != R_IN && op != R_RDWR && op != R_DUPIN && op < R_HERE;
        if (op >= R_HERE) {
            s = r->w ? ash_i_expand1(sh, r->w) : "";
            if (s && op == R_HERESTR) s = ash_i_afmt(sh, "%s\n", s);
            if (!s) return -1;
            if (!(f = ash_i_file_mem(sh->fam, s, strlen(s)))) return ash_i_oom(sh);
        } else {
            ash_stat st;
            if (op == R_DUPIN || op == R_DUPOUT) {
                if (!(s = ash_i_expand1(sh, r->w))) return -1;
                if (IS_DIGIT(*s)) {
                    if (!ash_i_int(s, &from) || from >= ASH_NFD || !sh->fd[from]) goto failed;
                    ash_i_file_ref(f = sh->fd[from]);
                }
                if (f || !strcmp(s, "-")) {
                    use(sh, fd, f, sv, n);
                    continue;
                }
                l.n = op == R_DUPOUT && fd == 1; /* >& name */
                op = R_BOTH;
            } else {
                if (ash_i_expand(sh, r->w, &l)) return -1;
                s = l.v ? *l.v : "";
            }
            if (l.n != 1) {
                ash_i_warn(sh, "%s: ambiguous redirect", r->src ? r->src : s);
                return -1;
            }
            if (op == R_OUT && sh->opts & O_NOCLOBBER && !ash_i_stat(sh, s, 1, &st) && st.type == 'f') {
                ash_i_warn(sh, "%s: cannot overwrite existing file", s);
                return -1;
            }
            e = E_NOENT;
            if (*s) e = ash_i_open(sh, s, op == R_IN ? HOW_READ : HOW_WRITE | HOW_CREATE | (op == R_RDWR ? HOW_READ : op == R_APPEND || op == R_BOTHAPPEND ? HOW_APPEND : HOW_TRUNC), 0666, &f);
            if (e) goto failed;
            if (op == R_BOTH || op == R_BOTHAPPEND) {
                ash_i_file_ref(f);
                use(sh, 2, f, sv, n);
                fd = 1;
            }
        }
        use(sh, fd, f, sv, n);
        continue;
    failed:
        ash_i_warn(sh, "%s: %e", s, e);
        return -1;
    }
    return 0;
}
static saved_fd *room_for(ash_shell *sh, const ash_redir *r) {
    size_t k = 1;
    saved_fd *sv;
    for (; r; r = r->next) k += 2;
    if (!(sv = (saved_fd *)ash_i_anew(&sh->mem, k * sizeof *sv))) ash_i_oom(sh);
    return sv;
}

/* ------------------------------------------------------------------ jobs */

void ash_i_job_unref(ash_job *j) {
    if (!j || A_DEC(&j->refs)) return;
    ash_i_token_unref(j->tok);
    ash_i_mutex_free(&j->m);
    ash_i_cond_free(&j->c);
    ash_i_free(j);
}
void ash_i_started(ash_shell *sh, int64_t pid) { /* now $! can be told; pid 0: no program, -1: not known yet */
    ash_job *j = sh->self_job;
    if (!j) return;
    ash_i_lock(&j->m);
    if (pid > 0) j->external = 1;
    if (pid > 0 && !j->started) j->pid = pid; /* the number that was told stays, and is read without the lock */
    j->started = 1;
    ash_i_wake(&j->c);
    ash_i_unlock(&j->m);
    if (pid < 0) return;
    sh->self_job = NULL;
    ash_i_job_unref(j);
}

typedef struct task { /* what a thread does: a node, or a command */
    ash_shell *sh;
    const ash_node *n;
    ash_job *job;
    int argc;
    char **argv;
} task;

static void job_main(void *arg) {
    task *t = (task *)arg;
    ash_shell *sh = t->sh;
    ash_fam *fam = sh->fam;
    ash_job *j = t->job;
    char pipe[128];
    int st, why;
    ash_i_block_pipe_signal(pipe, 1);
    if (t->n) run_fg(sh, t->n);
    else if (t->argc) ash_i_command(sh, t->argc, t->argv, 1); /* neither: <() */
    st = ash_i_finish(sh, 0);
    ash_i_started(sh, 0);
    ash_i_unfork(sh); /* closes its ends */
    why = ash_i_token_why(j->tok);
    ash_i_lock(&j->m);
    j->status = why ? why : st;
    A_SET(&j->done, 1); /* some look without the lock */
    ash_i_wake(&j->c);
    ash_i_unlock(&j->m);
    ash_i_job_unref(j);
    ash_i_free(t->argv);
    ash_i_free(t);
    ash_i_thread_end(fam);
}
/* n (or a copy of argv) on a thread of its own, in the context s, which is taken; NULL: a message was given */
static ash_job *launch(ash_shell *sh, ash_shell *s, const ash_node *n, int argc, char **argv, int id) {
    task *t = (task *)ash_i_zalloc(sizeof *t);
    ash_job *j = (ash_job *)ash_i_zalloc(sizeof *j);
    char **own = argc ? ash_i_argv(argv, argc) : NULL;
    int e = E_NOMEM;
    (void)ash_i_tick(sh, 48); /* a thread */
    if (j) {
        ash_i_mutex_init(&j->m);
        ash_i_cond_init(&j->c);
        j->refs = 1;
    }
    if (s && t && j && (own || !argc)) {
        j->refs = 2; /* one is the thread's */
        j->tok = s->tok;
        A_INC(&s->tok->refs);
        j->id = id;
        j->pid = 0x40000001 + 2 * (int64_t)id; /* no process has such a number */
        j->started = n && (n->type != N_SIMPLE || pure(sh, n, 12)); /* else it may be a program, and $! its number */
        if (!j->started) j->refs = 3, s->self_job = j;
        t->sh = s, t->n = n, t->job = j, t->argc = argc, t->argv = own;
        if (!(e = ash_i_spawn_thread(sh->fam, job_main, t))) return j;
        j->refs = 1;
        ash_i_warn(sh, "cannot start a thread: %e", e);
    }
    ash_i_unfork(s);
    ash_i_job_unref(j);
    ash_i_free(own);
    ash_i_free(t);
    if (e == E_NOMEM) ash_i_oom(sh);
    return NULL;
}
ash_job *ash_i_background(ash_shell *sh, const ash_node *n, int argc, char **argv) {
    ash_shell *s = ash_i_fork(sh);
    if (s) { /* it can be stopped alone */
        ash_token *tok = ash_i_token(sh->tok);
        ash_i_token_unref(s->tok);
        s->tok = tok;
        if (!tok) ash_i_unfork(s), s = NULL;
        else if (argc) s->by = "xargs";
    }
    return launch(sh, s, n, argc, argv, A_ADD(&sh->fam->job_seq, 1));
}
static int start(ash_shell *sh, const ash_node *n) { /* n & */
    ash_job *j, **at;
    int count = 0;
    int64_t until;
    ash_file *keep = sh->fd[0], *null = NULL;
    if (!sh->interactive) { /* it does not take the script's input away */
        if (!(null = ash_i_file(sh->fam, F_NULL))) return ash_i_oom(sh);
        sh->fd[0] = null;
    }
    j = ash_i_background(sh, n, 0, NULL);
    sh->fd[0] = keep;
    ash_i_file_unref(null);
    if (!j) return sh->status = 1;
    ash_i_lock(&j->m);
    until = ash_i_until(2 * (int64_t)1000000000); /* what is in its $( ) may take long */
    while (!j->started && !j->done && !ash_i_stopped(sh) && !A_GET(&sh->fam->sig) && ash_i_mono() < until) ash_i_wait(&j->c, &j->m);
    j->started = 1;
    sh->last_bg = j->pid;
    ash_i_unlock(&j->m);
    for (at = &sh->jobs; *at; at = &(*at)->next) count++;
    *at = j;
    for (at = &sh->jobs; count > MAX_JOBS && *at;) { /* nobody asks for these any more */
        ash_job *old = *at;
        if (!A_GET(&old->done)) {
            at = &old->next;
            continue;
        }
        *at = old->next;
        ash_i_job_unref(old);
        count--;
    }
    if (sh->interactive) ash_i_say(sh, "[%d] %l", j->id, j->pid);
    return sh->status = 0;
}
int ash_i_wait_job(ash_shell *sh, ash_job *j) {
    int st = -1;
    ash_i_lock(&j->m);
    while (!j->done) {
        const int sig = A_GET(&sh->fam->sig);
        if ((st = ash_i_stopped(sh)) != 0) break;
        if (sig && !ash_i_deaf(sh)) {
            st = 128 + ash_i_signo(sig);
            break;
        }
        ash_i_wait(&j->c, &j->m);
    }
    if (j->done) st = j->status;
    ash_i_unlock(&j->m);
    return st;
}

/* ------------------------------------------------------------------ pipelines */

/* Whether nothing in it can be another program: then a ring in memory will do. A wrong yes costs
 * a copy and a thread (ash_i_osify), a wrong no a pipe of the system; neither is an error. */
static int pure(ash_shell *sh, const ash_node *n, int depth) {
    const ash_node *c;
    if (!n || !depth) return !n;
    if (n->type == N_SIMPLE) {
        const ash_item *f;
        const ash_bi *b;
        if (!n->w) return 1;
        if (!n->w->lit) return 0;
        if ((f = ash_i_find(&sh->fns, n->w->lit)) != NULL) return pure(sh, f->body, depth - 1);
        b = ash_i_builtin(n->w->lit);
        return b && !(b->flags & B_SPAWN);
    }
    if (n->type >= N_FUNC && n->type <= N_ARITH) return 1;
    if (n->type >= N_SUBSHELL && n->type != N_CASE) return pure(sh, n->a, depth - 1) && pure(sh, n->b, depth - 1) && pure(sh, n->c, depth - 1);
    for (c = n->a; c; c = c->next) /* a list of commands, of clauses */
        if (!pure(sh, n->type == N_CASE ? c->a : c, depth - 1)) return 0;
    return 1;
}

static int join(ash_shell *sh, int inside, ash_file **r, ash_file **w) { /* a sandbox has no pipe of the system */
    return inside || sh->fam->flags & ASH_SANDBOX ? ash_i_ring(sh, r, w) : ash_i_ospipe(sh, r, w);
}

static void set_pipe_status(ash_shell *sh, const int *st, int n) {
    if (n > sh->pipe_n || !sh->pipe_status) {
        int *p = (int *)ash_i_realloc(sh->pipe_status, (size_t)(n < 4 ? 4 : n) * sizeof *p);
        if (!p) {
            ash_i_oom(sh);
            return;
        }
        sh->pipe_status = p;
    }
    memcpy(sh->pipe_status, st, (size_t)n * sizeof *st);
    sh->pipe_n = n;
}

static int pipeline(ash_shell *sh, const ash_node *n) {
    const ash_node *c;
    int k = 0, i = 0, st = 1, *status;
    ash_job **jobs;
    ash_file *in = NULL;
    for (c = n->a; c; c = c->next) k++;
    if (k == 1) {
        sh->cond += n->neg;
        st = ash_i_run(sh, n->a);
        sh->cond -= n->neg;
        return done(sh, n->neg ? !st : st);
    }
    jobs = (ash_job **)ash_i_anew(&sh->mem, (size_t)k * sizeof *jobs);
    status = (int *)ash_i_anew(&sh->mem, (size_t)k * sizeof *status);
    if (!jobs || !status) return ash_i_oom(sh);
    for (c = n->a; c; c = c->next, i++) {
        ash_file *r = NULL, *o = NULL;
        ash_shell *s;
        const int e = !c->next ? 0 : join(sh, pure(sh, c, 12) && pure(sh, c->next, 12), &r, &o);
        if (e) ash_i_warn(sh, "cannot make a pipe: %e", e);
        if (e || !(s = ash_i_fork(sh))) {
            ash_i_file_unref(r);
            ash_i_file_unref(o);
            break;
        }
        s->cond += n->neg;
        if (in) ash_i_set_fd(s, 0, in);
        in = r;
        if (!o) { /* the last one runs here */
            run_fg(s, c);
            st = status[i] = finish(sh, s);
            break;
        }
        ash_i_set_fd(s, 1, o);
        if (c->both) {
            ash_i_file_ref(o);
            ash_i_set_fd(s, 2, o);
        }
        if (!(jobs[i] = launch(sh, s, c, 0, NULL, 0))) break;
    }
    ash_i_file_unref(in);
    for (i = 0; i < k; i++) {
        ash_job *j = jobs[i];
        if (!j) continue;
        ash_i_lock(&j->m);
        while (!j->done) ash_i_wait(&j->c, &j->m);
        status[i] = j->status;
        ash_i_unlock(&j->m);
        ash_i_job_unref(j);
    }
    if (sh->opts & O_PIPEFAIL)
        for (i = k - 1; i >= 0 && !st; i--) st = status[i];
    set_pipe_status(sh, status, k);
    return done(sh, n->neg ? !st : st);
}

/* <(...) and >(...) */
int ash_i_proc_subst(ash_shell *sh, const ash_node *n, int out, char name[16]) {
    ash_file *r, *w;
    ash_shell *s;
    ash_job *j;
    int fd = 10, e = E_MFILE;
    while (fd < ASH_NFD && sh->fd[fd]) fd++;
    if (fd == ASH_NFD || (e = join(sh, !out && pure(sh, n, 12), &r, &w)) != 0) { /* a program can read from a ring, not write to one */
        ash_i_warn(sh, "process substitution: %e", e);
        goto failed;
    }
    sh->fd[fd] = out ? w : r;
    sh->procs |= 1 << fd;
    if (!(s = ash_i_fork(sh))) ash_i_file_unref(out ? r : w);
    else {
        ash_i_set_fd(s, fd, NULL);
        ash_i_set_fd(s, out ? 0 : 1, out ? r : w);
    }
    if (!(j = launch(sh, s, n, 0, NULL, 0))) goto failed;
    ash_i_job_unref(j);
    memcpy(name, "/dev/fd/10", 11);
    name[9] = (char)('0' + fd - 10);
    return 0;
failed:
    if (sh->jump < J_DISCARD) sh->jump = J_DISCARD, sh->status = 1;
    return -1;
}

int ash_i_capture(ash_shell *sh, const ash_node *n, ash_buf *out) {
    ash_file *f;
    ash_shell *s;
    int st;
    if (!n) return 0;
    if (!(f = ash_i_file(sh->fam, F_CAPTURE))) return ash_i_oom(sh);
    if (!(s = ash_i_fork(sh))) {
        ash_i_file_unref(f);
        return 2;
    }
    f->mem.max = sh->fam->max_expand;
    ash_i_file_ref(f);
    ash_i_set_fd(s, 1, f);
    s->subst++;
    if (!(s->shopts & S_INHERIT)) s->opts &= ~O_ERREXIT;
    if (n->type == N_SIMPLE && !n->w && !n->as && n->re && !n->re->next && n->re->op == R_IN && n->re->fd <= 0) { /* $(<file) */
        s->line = n->line;
        s->status = redirect(s, n->re, NULL, NULL) != 0;
        if (!s->status) {
            ash_i_file_ref(s->fd[0]);
            ash_i_file_ref(f);
            if (ash_i_pump(s, s->fd[0], f, 0, 0)) ash_i_oom(s);
        }
    } else {
        run_fg(s, n);
    }
    st = finish(sh, s);
    ash_i_alone(sh, f, out);
    ash_i_file_unref(f);
    return st;
}

/* ------------------------------------------------------------------ commands */

static int too_deep(ash_shell *sh, const char *name) {
    ash_i_warn(sh, "%s: maximum function nesting level exceeded (%d)", name, ASH_MAX_CALL_DEPTH);
    sh->jump = J_DISCARD;
    return sh->status = 1;
}

static int call_fn(ash_shell *sh, ash_item *f, int argc, char **argv) {
    ash_params *par, *old = sh->par;
    ash_prog *prog = sh->prog;
    const char *file = sh->file;
    const size_t base = sh->saved_base, from = sh->saved_n;
    const int loops = sh->loops, frames = sh->frames_n, line = sh->line, opt_at = sh->opt_at;
    if (sh->calls >= ASH_MAX_CALL_DEPTH) return too_deep(sh, f->name);
    if (!(par = ash_i_params(argv + 1, argc - 1))) return ash_i_oom(sh);
    if (ash_i_push(sh, f->name, f->file)) {
        ash_i_params_unref(par);
        return -1;
    }
    A_INC(&f->refs); /* it may define itself anew */
    sh->par = par, sh->prog = f->prog, sh->file = f->file ? f->file : sh->file;
    sh->saved_base = from, sh->loops = 0;
    sh->calls++, sh->fn_calls++;
    ash_i_run(sh, f->body);
    if (sh->jump == J_RETURN) sh->jump = J_NONE;
    ash_i_unhide(sh, from, sh->saved_n);
    sh->calls--, sh->fn_calls--;
    sh->saved_base = base, sh->loops = loops, sh->frames_n = frames, sh->line = line, sh->opt_at = opt_at;
    sh->prog = prog, sh->file = file;
    ash_i_params_unref(sh->par); /* `set` may have put others there */
    sh->par = old;
    ash_i_item_unref(f);
    return sh->status;
}

static int call(ash_shell *sh, const ash_bi *b, const ash_host_bi *h, int argc, char **argv) {
    const int spawns = !b || b->flags & B_SPAWN;
    ash_call c;
    int st;
    if (b && sh->fam->flags & ASH_RESTRICTED && b->flags & B_WRITES) {
        ash_i_warn(sh, "%s: %e", argv[0], E_RESTRICTED);
        return sh->status = 126;
    }
    if (spawns && sh->calls >= ASH_MAX_CALL_DEPTH) return too_deep(sh, argv[0]); /* eval, command, xargs ...: one inside the other */
    sh->calls += spawns;
    st = ash_i_enter(&c, sh, b, h, argc, argv);
    sh->calls -= spawns;
    if (sh->jump < J_RETURN) sh->status = st & 255;
    else if (st == 141 && sh->jump == J_EXIT) sh->status = 141;
    return sh->status;
}
int ash_i_call(ash_shell *sh, const ash_bi *b, int argc, char **argv) { return call(sh, b, NULL, argc, argv); }

static int not_run(ash_shell *sh, const char *name, int e) {
    const int slash = strchr(name, '/') != NULL;
    if (!sh->by) ash_i_warn(sh, e == E_NOENT && !slash ? "%s: command not found" : "%s: %e", name, e);
    else if (*sh->by == 'e' && sh->by[1] == 'x') ash_i_warn(sh, e == E_NOENT && !slash ? "exec: %s: not found" : "%s: %e", name, e);
    else ash_i_say(sh, *sh->by == 'x' ? "%s: %s: %e" : *sh->by == 't' ? "%s: failed to run command '%s': %e" : "%s: '%s': %e", sh->by, name, e);
    return sh->status = e == E_NOENT ? 127 : 126;
}

static int is_shell(const char *s) { /* .../bash, sh.exe */
    const char *b = ash_i_base(s);
    const size_t n = strcspn(b, ". \t");
    return (n == 2 && !strncmp(b, "sh", 2)) || (n == 4 && (!strncmp(b, "bash", 4) || !strncmp(b, "dash", 4))) || (n == 9 && !strncmp(b, "acuens-sh", 9));
}

/* a new shell for the script file (it has no program of its own), or for what argv says: sh -c ... */
static int script(ash_shell *sh, const char *file, int argc, char **argv) {
    ash_shell *s = ash_i_fork(sh);
    ash_list l = {0};
    int i;
    if (!s) return 2;
    ash_i_add(s, &l, argv[0]);
    if (file) ash_i_add(s, &l, ash_i_keep(s, file));
    for (i = 1; i < argc; i++) ash_i_add(s, &l, argv[i]);
    s->by = NULL;
    ash_i_clean(s);
    if (!s->stop) ash_i_sh(s, l.n, l.v);
    return finish(sh, s);
}
/* the program for a script by its name: /usr/bin/python3 is nowhere here */
static int interpreter(ash_shell *sh, char *s, const char *file, int argc, char **argv) {
    ash_list l = {0};
    char *arg;
    int i;
    for (;;) {
        while (IS_SPACE(*s)) s++;
        arg = s + strcspn(s, " \t");
        if (*arg) *arg++ = 0;
        while (IS_SPACE(*arg)) arg++;
        if (!*arg || strcmp(ash_i_base(s), "env")) break;
        s = arg + (!strncmp(arg, "-S ", 3) ? 3 : 0);
    }
    if (!*s || is_shell(s)) return script(sh, file, argc, argv);
    ash_i_add(sh, &l, ash_i_keep(sh, ash_i_base(s)));
    if (*arg) ash_i_add(sh, &l, ash_i_keep(sh, arg));
    ash_i_add(sh, &l, ash_i_keep(sh, file));
    for (i = 1; i < argc; i++) ash_i_add(sh, &l, argv[i]);
    if (sh->stop) return sh->status;
    return !strcmp(l.v[0], argv[0]) ? not_run(sh, argv[0], E_NOEXEC) : ash_i_command(sh, l.n, l.v, 1);
}

typedef struct outlet { /* a file that no program can write to, and the pipe that stands in for it */
    ash_file *f, *pipe, *to;
} outlet;

static int spawn(ash_shell *sh, const char *exe, int argc, char **argv) {
    ash_file *fd[ASH_NFD];
    outlet o[3];
    ash_proc p;
    char **const env = ash_i_environ(sh);
    int e = 0, i, k, no = 0, st = 2;
    if (!env) return st;
    memset(fd, 0, sizeof fd);
    memset(o, 0, sizeof o);
    for (i = 0; i < ASH_NFD && !e; i++) {
        ash_file *f = sh->fd[i], *r = NULL;
        const int kind = f ? A_GET(&f->kind) : 0;
        if (!f) continue;
        if (kind != F_RING_W && kind != F_CAPTURE && (kind != F_HOST || f->host_fd <= 0)) {
            e = ash_i_osify(sh, f);
            fd[i] = f;
            continue;
        }
        if (i > 2) continue;
        for (k = 0; k < no && o[k].f != f; k++) {
        }
        if (k == no) {
            o[no].f = f;
            if ((o[no].to = ash_i_file(sh->fam, F_LINK)) != NULL) { /* to see when the last byte went through */
                ash_i_file_ref(f);
                o[no].to->link = f;
            }
            e = !o[no].to ? E_NOMEM : ash_i_ospipe(sh, &r, &o[no].pipe);
            if (!e) {
                ash_i_file_ref(o[no].to);
                e = ash_i_pump(sh, r, o[no].to, 1, ASH_WIN && kind == F_CAPTURE);
            }
            no++;
        }
        fd[i] = o[k].pipe;
    }
    if (!e) e = ash_i_spawn(sh, exe, argv, env, fd, &p);
    for (i = 0; i < no; i++) ash_i_file_unref(o[i].pipe);
    if (e == E_NOEXEC) {
        st = script(sh, exe, argc, argv);
    } else if (e) {
        st = not_run(sh, argv[0], e);
    } else {
        ash_i_started(sh, p.pid);
        ash_i_proc_wait(sh, &p, &st);
    }
    for (i = 0; i < no; i++) { /* what comes next is written behind all of this */
        if (o[i].to) ash_i_alone(sh, o[i].to, NULL);
        ash_i_file_unref(o[i].to);
    }
    return st;
}

static int external(ash_shell *sh, int argc, char **argv) {
    const char *name = argv[0];
    ash_buf exe = {0}, interp = {0};
    int e, st;
    if (sh->shopts & S_AUTOCD && argc == 1 && !sh->by) { /* a directory's name alone: go there */
        ash_stat s;
        const int no = ash_i_which(sh, name, &exe);
        ash_i_bfree(&exe);
        if (no && !ash_i_stat(sh, name, 1, &s) && s.type == 'd') {
            char cd[] = "cd", dash[] = "--", *v[4];
            v[0] = cd, v[1] = dash, v[2] = argv[0], v[3] = NULL;
            return ash_i_command(sh, 3, v, 1);
        }
    }
    if (sh->fam->flags & ASH_RESTRICTED) {
        char *const *a = sh->fam->allow;
        while (a && *a && strcmp(*a, name)) a++;
        if (sh->fam->flags & ASH_SANDBOX || !a || !*a || strpbrk(name, "/\\")) return ash_i_warn(sh, "%s: %e", name, E_RESTRICTED), sh->status = 126;
    }
    e = ash_i_which(sh, name, &exe);
    if (e == E_NOENT && (!strncmp(name, "/bin/", 5) || !strncmp(name, "/usr/bin/", 9))) { /* where scripts think they are */
        const ash_bi *b = ash_i_builtin(ash_i_base(name));
        if (b) {
            ash_i_bfree(&exe);
            return ash_i_call(sh, b, argc, argv);
        }
    }
    if (e == E_NOENT && is_shell(name)) st = script(sh, NULL, argc, argv);
    else if (e || exe.err) st = not_run(sh, name, e ? e : E_NOMEM);
    else if (ash_i_exe_script(sh, exe.p, &interp)) st = interpreter(sh, interp.p ? interp.p : (char *)(uintptr_t)"", exe.p, argc, argv);
    else st = spawn(sh, exe.p, argc, argv);
    ash_i_bfree(&interp);
    ash_i_bfree(&exe);
    return sh->status = st;
}

const ash_host_bi *ash_i_host_builtin(ash_shell *sh, const char *name) {
    const ash_host_bi *h;
    ash_i_lock(&sh->fam->m);
    for (h = sh->fam->host; h && strcmp(h->name, name); h = h->next) {
    }
    ash_i_unlock(&sh->fam->m);
    return h;
}
int ash_i_command(ash_shell *sh, int argc, char **argv, int no_fn) {
    ash_item *const f = no_fn ? NULL : ash_i_find(&sh->fns, argv[0]);
    const ash_host_bi *const h = f ? NULL : ash_i_host_builtin(sh, argv[0]);
    const ash_bi *const b = f || h ? NULL : ash_i_builtin(argv[0]);
    if (!f && !h && !b) return external(sh, argc, argv);
    if (!b || !(b->flags & B_SPAWN)) ash_i_started(sh, 0);
    if (f) return call_fn(sh, f, argc, argv);
    sh->by = NULL;
    return call(sh, b, h, argc, argv);
}

static ASH_NOINLINE int simple(ash_shell *sh, const ash_node *n) {
    ash_list l = {0};
    int k, kept = 0;
    const ash_word *w;
    const ash_assign *a;
    saved_fd *sv = NULL;
    const size_t hidden = sh->saved_n;
    size_t temps = hidden; /* x=1 command: what is put back after it; `local` hides more behind these */
    sh->subst_status = -1;
    for (w = n->w; w; w = w->next)
        if (ash_i_expand(sh, w, &l)) return sh->status;
    if (n->re && !(sv = room_for(sh, n->re))) return sh->status;
    if (!l.n) {
        for (a = n->as; a; a = a->next)
            if (ash_i_assign(sh, a)) return sh->status;
        k = redirect(sh, n->re, sv, &kept);
        put_back(sh, sv, kept);
        return done(sh, k ? 1 : sh->subst_status < 0 ? 0 : sh->subst_status);
    }
    for (a = n->as; a; a = a->next) { /* for this command only */
        if (ash_i_hide(sh, a->name)) goto out;
        temps = sh->saved_n;
        if (ash_i_assign(sh, a) || ash_i_flag(sh, a->name, V_EXPORT, 0)) goto out;
    }
    if (sh->opts & O_XTRACE) ash_i_trace(sh, l.n, l.v);
    k = !strcmp(l.v[0], "exec") && !ash_i_find(&sh->fns, "exec"); /* for good */
    if (redirect(sh, n->re, k ? NULL : sv, &kept)) {
        done(sh, 1);
    } else {
        sh->decl = n->w->next;
        ash_i_command(sh, l.n, l.v, 0);
        sh->decl = NULL;
    }
    put_back(sh, sv, kept);
out:
    ash_i_unhide(sh, hidden, temps);
    return sh->status;
}

/* ------------------------------------------------------------------ [[ ]] and (( )) */

static void trace_cond(ash_shell *sh, const char *a, const char *op, const char *b) {
    ash_buf t = {0};
    if (!(sh->opts & O_XTRACE)) return;
    ash_i_puts(&t, "[[ ");
    if (a) {
        ash_i_quote(&t, a, 0);
        ash_i_putc(&t, ' ');
    }
    ash_i_fmt(&t, "%s %s ]]", op, *b ? b : "''");
    ash_i_trace_buf(sh, &t);
}

static int matches(ash_shell *sh, const char *s, const char *pat) { /* =~ */
    const char *err;
    ptrdiff_t cap[2 * RE_GROUPS];
    char *v[RE_GROUPS];
    int i, n, r;
    ash_re *re = ash_i_re_new(pat, strlen(pat), RE_ERE | (sh->shopts & S_NOCASEMATCH ? RE_ICASE : 0), &err);
    if (!re && !strcmp(err, "out of memory")) ash_i_oom(sh);
    if (!re) return 2;
    r = ash_i_re_exec(re, s, strlen(s), 0, cap);
    n = r > 0 ? ash_i_re_groups(re) + 1 : 0;
    ash_i_re_free(re);
    if (r < 0) return ash_i_warn(sh, "[[: a regular expression took too many steps"), 2;
    if (n > RE_GROUPS) n = RE_GROUPS;
    for (i = 0; i < n; i++)
        if (!(v[i] = ash_i_adup(&sh->mem, s + (cap[2 * i] < 0 ? 0 : cap[2 * i]), (size_t)(cap[2 * i + 1] - cap[2 * i])))) return ash_i_oom(sh), 2;
    ash_i_set_arr(sh, "BASH_REMATCH", v, (size_t)n);
    return !r;
}

/* one of them; 2: an error */
static int compare(ash_shell *sh, const ash_node *n) {
    const char *a, *b, *const op = n->name;
    char op1[3] = {'-', 'n', 0};
    int r;
    if (!(a = ash_i_expand1(sh, n->w))) return 2;
    if (n->type != C_BINARY) {
        if (n->type == C_UNARY) op1[1] = (char)n->op;
        trace_cond(sh, NULL, op1, a);
        return !ash_i_test1(sh, op1[1], a);
    }
    if (op[0] == '=' || op[0] == '!') {
        r = op[1] == '~';
        if (!(b = ash_i_expand_pat(sh, n->w2, r))) return 2;
        trace_cond(sh, a, op, b);
        if (r) return matches(sh, a, b);
        return ash_i_match(sh, b, a, sh->shopts & S_NOCASEMATCH ? M_NOCASE : 0) == (op[0] == '!');
    }
    if (!(b = ash_i_expand1(sh, n->w2))) return 2;
    trace_cond(sh, a, op, b);
    if (op[0] == '-' && !strstr("-nt-ot-ef", op)) { /* expressions, not only numbers */
        int64_t x, y;
        if (ash_i_arith(sh, a, &x) || ash_i_arith(sh, b, &y)) return 1;
        if (!(a = ash_i_keep(sh, ash_i_num(sh, x)))) return 2;
        b = ash_i_num(sh, y);
    }
    r = 0;
    return !ash_i_test2(sh, op, a, b, &r) || r;
}
/* calls itself for what is in parentheses, and these the parser counts */
int ash_i_cond(ash_shell *sh, const ash_node *n) {
    int r, turn = 0;
    for (; n->type == C_NOT; n = n->a) turn ^= 1;
    if (ash_i_rest(sh)) return 2;
    if (n->type > C_NOT) {
        r = compare(sh, n);
    } else {
        const int any = n->type == C_OR;
        for (n = n->a; (r = ash_i_cond(sh, n)) == any && n->next; n = n->next) {
        }
    }
    return r > 1 ? r : r ^ turn;
}

static int arith(ash_shell *sh, const ash_word *w, int64_t *v) { /* the text of (( )); 0, or an error */
    const char *s = ash_i_expand1(sh, w);
    if (!s) return -1;
    if (sh->opts & O_XTRACE) {
        const char *const t = ash_i_afmt(sh, "(( %s ))", s + strspn(s, " \t\n"));
        if (t) ash_i_trace_text(sh, t);
    }
    return ash_i_arith(sh, s, v);
}

/* ------------------------------------------------------------------ loops and the rest */

/* after a round: 1, leave the loop */
static ASH_NOINLINE int leave(ash_shell *sh) {
    if (sh->jump == J_BREAK) {
        if (--sh->jump_n <= 0) sh->jump = J_NONE;
        return 1;
    }
    if (sh->jump == J_CONTINUE && --sh->jump_n <= 0) sh->jump = J_NONE;
    return sh->jump != J_NONE;
}
int ash_i_rest(ash_shell *sh) { /* a round is a step */
    int why;
    if (A_GET(&sh->fam->sig)) ash_i_signals(sh);
    if (sh->jump >= J_DISCARD) return 1;
    if (!(why = ash_i_tick(sh, 1))) return 0;
    sh->jump = J_EXIT;
    sh->status = why;
    return 1;
}

static int for_loop(ash_shell *sh, const ash_node *n) {
    ash_list l = {0};
    int i, st = 0;
    const ash_word *w;
    for (w = n->w; w; w = w->next)
        if (ash_i_expand(sh, w, &l)) return sh->status;
    for (i = 0; !n->has_in && i < sh->par->n; i++)
        if (ash_i_add(sh, &l, ash_i_keep(sh, sh->par->v[i]))) return sh->status;
    sh->loops++;
    for (i = 0; i < l.n && !ash_i_rest(sh); i++) {
        sh->line = n->line;
        ash_i_trace_text(sh, n->src);
        if (ash_i_set(sh, n->name, l.v[i])) {
            st = 1;
            if (!sh->jump) sh->jump = J_DISCARD, sh->status = 1;
            break;
        }
        st = ash_i_run(sh, n->a);
        if (leave(sh)) break;
    }
    sh->loops--;
    return done(sh, st);
}

static int c_for(ash_shell *sh, const ash_node *n) {
    int64_t v;
    int st = 0;
    sh->loops++;
    if (arith(sh, n->w, &v)) st = 1;
    while (!st && !ash_i_rest(sh)) {
        const ash_mark m = ash_i_mark(&sh->mem);
        v = 1;
        sh->line = n->line;
        if (n->w2->p && arith(sh, n->w2, &v)) st = 1;
        if (st || !v) break;
        sh->status = ash_i_run(sh, n->a);
        if (leave(sh)) break;
        if (arith(sh, n->w3, &v)) st = 1;
        ash_i_release(&sh->mem, m);
    }
    sh->loops--;
    if (st && !sh->jump) sh->status = 1;
    return sh->status;
}

static int while_loop(ash_shell *sh, const ash_node *n) {
    int st = 0;
    sh->loops++;
    while (!ash_i_rest(sh)) {
        int c;
        sh->cond++;
        c = ash_i_run(sh, n->a);
        sh->cond--;
        if (sh->jump) {
            if (leave(sh)) break;
            continue;
        }
        if ((c == 0) != (n->type == N_WHILE)) break;
        st = ash_i_run(sh, n->b);
        if (leave(sh)) break;
    }
    sh->loops--;
    return done(sh, st);
}

static int case_of(ash_shell *sh, const ash_node *n) {
    const char *s = ash_i_expand1(sh, n->w), *p;
    const ash_node *c;
    int st = 0, on = 0;
    if (!s) return sh->status;
    ash_i_trace_text(sh, n->src);
    for (c = n->a; c; c = c->next) {
        const ash_word *w;
        for (w = c->w; w && !on; w = w->next) {
            if (!(p = ash_i_expand_pat(sh, w, 0))) return sh->status;
            on = ash_i_match(sh, p, s, sh->shopts & S_NOCASEMATCH ? M_NOCASE : 0);
        }
        if (!on) continue;
        st = c->a ? ash_i_run(sh, c->a) : 0;
        if (sh->jump || c->op == ';') break;
        if (c->op == 'c') on = 0;
    }
    return done(sh, st);
}

static int subshell(ash_shell *sh, const ash_node *n) {
    ash_shell *s = ash_i_fork(sh);
    if (!s) return 2;
    if (redirect(s, n->re, NULL, NULL)) s->status = 1;
    else ash_i_run(s, n->a);
    return sh->status = finish(sh, s);
}

static int timed(ash_shell *sh, const ash_node *n) {
    ASH_TABLE(char) NAME[3][5] = {"real", "user", "sys"};
    int64_t ns[3];
    ash_buf b = {0};
    const int posix = n->op == 'p';
    int st, i;
    ns[0] = ash_i_mono(), ns[1] = ash_i_cpu(), ns[2] = -500000;
    st = n->a ? ash_i_run(sh, n->a) : 0;
    ns[0] = ash_i_mono() - ns[0], ns[1] = ash_i_cpu() - ns[1]; /* of this process: what other programs used is not in it */
    for (i = 0; i < 3; i++) {
        const int64_t ms = (ns[i] + 500000) / 1000000;
        if (posix) ash_i_fmt(&b, "%s%s %l.%02d", i ? "\n" : "", NAME[i], ms / 1000, (int)(ms % 1000 / 10));
        else ash_i_fmt(&b, "\n%s\t%lm%l.%03ds", NAME[i], ms / 60000, ms / 1000 % 60, (int)(ms % 1000));
    }
    if (b.err) ash_i_oom(sh);
    else ash_i_say(sh, "%s", b.p);
    ash_i_bfree(&b);
    return done(sh, st);
}

static ASH_NOINLINE int compound(ash_shell *sh, const ash_node *n) {
    const ash_node *c;
    int st = 0;
    int64_t v;
    switch (n->type) {
        case N_LIST:
            for (c = n->a; c; c = c->next) {
                st = ash_i_run(sh, c);
                if (sh->jump) break;
            }
            return sh->status;
        case N_GROUP: return ash_i_run(sh, n->a);
        case N_ANDOR:
            for (c = n->a; c; c = c->next) {
                if ((c->op == '&' && st) || (c->op == '|' && !st)) continue;
                sh->cond += c->next != NULL;
                st = ash_i_run(sh, c);
                sh->cond -= c->next != NULL;
                if (sh->jump) return sh->status;
            }
            return sh->status = st;
        case N_IF:
            for (c = n; c && c->type == N_IF; c = c->c) {
                sh->cond++;
                st = ash_i_run(sh, c->a);
                sh->cond--;
                if (sh->jump) return sh->status;
                if (!st) return ash_i_run(sh, c->b);
            }
            return c ? ash_i_run(sh, c) : (sh->status = 0);
        case N_FOR: return for_loop(sh, n);
        case N_CFOR: return c_for(sh, n);
        case N_WHILE: case N_UNTIL: return while_loop(sh, n);
        case N_CASE: return case_of(sh, n);
        case N_FUNC: return ash_i_fn_set(sh, n, sh->prog) ? sh->status : (sh->status = 0);
        case N_COND:
            return done(sh, ash_i_cond(sh, n->a));
        case N_ARITH:
            st = arith(sh, n->w, &v);
            return done(sh, st || !v);
        case N_TIME: return timed(sh, n);
        default: return sh->status;
    }
}

int ash_i_run_trap(ash_shell *sh, int t) {
    const int st = sh->status, jump = sh->jump, n = sh->jump_n, cond = sh->cond, line = sh->line;
    char *s = sh->trap[t] ? ash_i_sdup(sh->trap[t]) : NULL; /* it may replace itself */
    if (!s) return sh->trap[t] && ash_i_oom(sh);
    sh->jump = J_NONE;
    sh->in_trap++;
    ash_i_run_text(sh, s, strlen(s), sh->line ? sh->line : 1);
    sh->in_trap--;
    ash_i_free(s);
    sh->line = line, sh->cond = cond;
    if (sh->jump == J_EXIT) return 1;
    sh->jump = sh->finished > 1 ? J_DISCARD : jump, sh->jump_n = n, sh->status = st;
    return 0;
}

void ash_i_signals(ash_shell *sh) {
    const int t = A_GET(&sh->fam->sig);
    if (!t || !sh->top || ash_i_deaf(sh)) return;
    A_SET(&sh->fam->sig, 0);
    if (sh->trap[t]) {
        if (sh->seen && t <= T_TERM) sh->seen = 1;
        if (*sh->trap[t]) ash_i_run_trap(sh, t);
        return;
    }
    if (sh->interactive && t == T_INT) {
        sh->jump = J_DISCARD, sh->status = 130;
        if (sh->seen) sh->finished = 2, sh->seen = 1;
        return;
    }
    if (sh->interactive && !sh->finished && t != T_HUP) return;
    if (sh->jump != J_EXIT) sh->jump = J_EXIT, sh->status = 128 + ash_i_signo(t), sh->fam->ended_by = t;
}

static int run_fg(ash_shell *sh, const ash_node *n) {
    const int procs = sh->procs, type = n->type;
    const ash_mark m = ash_i_mark(&sh->mem);
    int st, k = 0;
    if (sh->depth >= MAX_DEPTH) {
        ash_i_warn(sh, "commands nested more than %d deep", (int)MAX_DEPTH);
        sh->jump = J_EXIT;
        return sh->status = 2;
    }
    if (ash_i_rest(sh)) return sh->status;
    sh->depth++;
    if (type != N_LIST) sh->line = n->line;
    if (type == N_SIMPLE) {
        simple(sh, n);
    } else if (type == N_PIPE) {
        pipeline(sh, n);
    } else if (type == N_SUBSHELL) {
        subshell(sh, n);
    } else {
        saved_fd *sv = n->re ? room_for(sh, n->re) : NULL;
        if (!redirect(sh, sv ? n->re : NULL, sv, &k)) compound(sh, n);
        else done(sh, 1);
        put_back(sh, sv, k);
    }
    st = sh->status;
    for (k = 10; sh->procs != procs; k++) /* <(...) of this command, not of one around it */
        if ((sh->procs ^ procs) >> k & 1) sh->procs ^= 1 << k, ash_i_set_fd(sh, k, NULL);
    ash_i_release(&sh->mem, m);
    if (A_GET(&sh->fam->sig)) ash_i_signals(sh);
    if (type == N_SIMPLE || type == N_SUBSHELL || type == N_COND || type == N_ARITH) set_pipe_status(sh, &st, 1);
    else if (type != N_PIPE) st = 0;
    if (st && !sh->cond && !sh->jump && !n->neg) {
        if (sh->trap[T_ERR] && !sh->in_trap && !sh->fn_calls) ash_i_run_trap(sh, T_ERR);
        if (sh->opts & O_ERREXIT && !sh->jump) sh->jump = J_EXIT;
    }
    sh->depth--;
    return sh->status;
}
int ash_i_run(ash_shell *sh, const ash_node *n) {
    if (!n) return sh->status = 0;
    if (sh->opts & O_NOEXEC && !sh->interactive) return sh->status;
    return n->bg ? start(sh, n) : run_fg(sh, n);
}

/* ------------------------------------------------------------------ texts and files */

int ash_i_run_text(ash_shell *sh, const char *s, size_t n, int line) {
    ash_parser p;
    int st = 0, r;
    ash_prog *g, *old = sh->prog;
    ash_i_parse_init(&p, sh, s, n, line);
    while (!sh->jump && (r = ash_i_parse(&p, &g)) != 0) {
        if (r < 0) {
            if (!sh->stop) sh->status = 2;
            ash_i_parse_done(&p);
            return sh->status;
        }
        if (sh->opts & O_NOEXEC && !sh->interactive) {
            ash_i_prog_unref(g);
            continue;
        }
        sh->prog = g;
        st = ash_i_run(sh, g->root);
        sh->prog = old;
        ash_i_prog_unref(g);
        if (sh->jump == J_DISCARD && sh->finished < 2) {
            sh->jump = sh->sub ? J_EXIT : J_NONE;
            if (!sh->status) sh->status = 1;
            st = sh->status;
        }
    }
    ash_i_parse_done(&p);
    return done(sh, st);
}

int ash_i_run_file(ash_shell *sh, const char *path) {
    ash_file *f;
    ash_buf b = {0};
    ptrdiff_t n = 0;
    size_t i, k, skip = 0;
    b.max = sh->fam->max_expand * 8; /* . /dev/zero */
    int e = ash_i_open(sh, path, HOW_READ, 0, &f);
    while (!e) {
        if (ash_i_room(&b, 65536)) e = E_NOMEM;
        else if ((n = ash_i_read(sh, f, b.p + b.n, 65536)) <= 0) break;
        else if (b.n += (size_t)n, ash_i_spend(sh, (size_t)n) && ash_i_rest(sh)) break;
    }
    if (n < 0) e = (int)-n;
    if (f) ash_i_file_unref(f);
    if (!e && b.n) {
        for (i = 0; i < b.n && i < 80 && b.p[i] && b.p[i] != '\n'; i++) {
        }
        if (i < b.n && i < 80 && !b.p[i]) e = E_NOEXEC;
        if (b.n >= 3 && !memcmp(b.p, "\xef\xbb\xbf", 3)) skip = 3;
        for (i = k = 0; i < b.n; i++) /* written on Windows */
            if (b.p[i] != '\r' || i + 1 == b.n || b.p[i + 1] != '\n') b.p[k++] = b.p[i];
        b.n = k;
    }
    if (e) sh->status = e;
    else ash_i_run_text(sh, ash_i_str(&b) + skip, b.n - skip, 1);
    ash_i_bfree(&b);
    return e ? -1 : sh->status;
}

static int from_input(ash_shell *sh, void *ctx, ash_buf *b, int more) {
    const size_t was = b->n;
    int r;
    (void)ctx, (void)more;
    if (!sh->fd[0]) return 0;
    r = ash_i_read_to(sh, sh->fd[0], '\n', 0, 0, 1, b);
    if (r < 0) return sh->status = -r == E_INTR ? sh->status : 126, 0;
    if (b->n > was && b->p[b->n - 1] == '\r') b->n--;
    if (r) ash_i_putc(b, '\n');
    return r || b->n > was;
}
int ash_i_run_lines(ash_shell *sh, ash_line_fn line, void *ctx) {
    ash_buf b = {0};
    int no = 1, lines = 0, next = 1, r = 1;
    if (!line) line = from_input;
    while (r && sh->jump != J_EXIT) {
        ash_parser p;
        ash_prog *g;
        int got;
        if ((r = line(sh, ctx, &b, lines)) < 0 || b.err) {
            b.n = 0, lines = 0, next = 1;
            if (b.err) return ash_i_bfree(&b), ash_i_oom(sh);
            continue;
        }
        lines += r;
        if (r && lines < next) continue;
        ash_i_parse_init(&p, sh, ash_i_str(&b), b.n, no);
        p.quiet = 1;
        while ((got = ash_i_parse(&p, &g)) > 0) ash_i_prog_unref(g);
        ash_i_parse_done(&p);
        if (r && ((got < 0 && p.incomplete) || (b.n > 1 && b.p[b.n - 2] == '\\'))) {
            next = lines < 64 || sh->interactive ? lines + 1 : lines + lines / 4; /* not over and over for a long one */
            continue;
        }
        if (sh->interactive && b.n) (void)line(sh, ctx, NULL, lines);
        if (b.n) ash_i_run_text(sh, b.p, b.n, no);
        if (got < 0 && !sh->interactive) break;
        if (sh->jump && sh->jump != J_EXIT) sh->jump = J_NONE;
        no += lines;
        b.n = 0, lines = 0, next = 1;
    }
    ash_i_bfree(&b);
    return sh->status;
}

int ash_i_finish(ash_shell *sh, int wait) {
    ash_job *j;
    int st = sh->status;
    if (!sh->finished) {
        sh->finished = 1;
        if (sh->trap[T_EXIT] && !sh->stop && !ash_i_token_why(sh->tok)) {
            sh->jump = J_NONE;
            sh->cond = 0;
            sh->seen = ~A_GET(&sh->fam->sigs);
            if (ash_i_run_trap(sh, T_EXIT)) st = sh->status;
            wait &= sh->seen < 1;
            sh->seen = 0, sh->finished = 1;
        }
    }
    for (j = wait && !sh->fam->ended_by ? sh->jobs : NULL; j; j = j->next) { /* threads end with the process; programs do not */
        ash_i_lock(&j->m);
        while (!j->done && !j->external && !ash_i_stopped(sh)) ash_i_wait(&j->c, &j->m);
        ash_i_unlock(&j->m);
    }
    sh->jump = J_EXIT;
    return sh->status = st;
}

/* sh [-eux] [-o name] [-c text | file] [args] */
int ash_i_sh(ash_shell *sh, int argc, char **argv) {
    int i = 1, text = 0, in = 0, tty, how = sh->top ? sh->fam->start : 0;
    const char *s = NULL, *name = NULL;
    char *old = NULL;
    ash_params *p;
    for (; i < argc && (argv[i][0] == '-' || argv[i][0] == '+') && argv[i][1]; i++) {
        const char *a = argv[i] + 1;
        const int on = argv[i][0] == '-';
        if (*a == '-') {
            if (a[1]) {
                how |= !strcmp(a, "-login") ? START_LOGIN : !strcmp(a, "-noprofile") ? START_NOPROFILE : !strcmp(a, "-norc") ? START_NORC : 0;
                continue;
            }
            i++;
            break;
        }
        for (; *a; a++) {
            if (*a == 'c') text = 1;
            else if (*a == 's') in = 1;
            else if (*a == 'o' && i + 1 < argc) ash_i_option(sh, argv[++i], 0, on);
            else if (*a == 'l') how |= START_LOGIN;
            else if (*a == 'i') how |= START_INTERACTIVE;
            else if (ash_i_option(sh, NULL, *a, on)) return ash_i_warn(sh, "-%c: invalid option", *a), sh->status = 2;
        }
    }
    if (text && i >= argc) return ash_i_warn(sh, "-c: option requires an argument"), sh->status = 2;
    if (i < argc && (text || !in)) s = name = argv[i++];
    if (text) name = i < argc ? argv[i++] : NULL;
    if (name) {
        old = sh->arg0;
        if (!(sh->arg0 = ash_i_sdup(name))) {
            sh->arg0 = old;
            return ash_i_oom(sh);
        }
    }
    if (i > argc) i = argc;
    if (!(p = ash_i_params(argv + i, argc - i))) {
        ash_i_free(old);
        return ash_i_oom(sh);
    }
    ash_i_params_unref(sh->par);
    sh->par = p;
    tty = !s && sh->top && sh->fam->reader && sh->fd[0] && IS_TTY(sh->fd[0]);
    if (how & START_HERE) {
        if (tty) {
            how |= START_INTERACTIVE | (ASH_WIN && how & START_BARE ? START_LOGIN : 0);
            sh->shopts |= S_AUTOCD;
            (void)sh->fam->reader(sh, sh->fam->reader_ctx, NULL, -1);
        }
        sh->interactive = tty;
        ash_i_start(sh, how);
    }
    if (sh->jump == J_EXIT) {
        /* one of the start-up files said so */
    } else if (text) {
        sh->what = "-c";
        ash_i_run_text(sh, s, strlen(s), 1);
    } else if (s) {
        sh->file = s;
        if (!ash_i_push(sh, "main", s) && ash_i_run_file(sh, s) < 0) {
            ash_i_say(sh, "%s: %s: %e", old, s, sh->status);
            sh->status = sh->status == E_NOENT ? 127 : 126;
        }
    } else {
        sh->interactive = tty;
        ash_i_run_lines(sh, tty ? sh->fam->reader : NULL, sh->fam->reader_ctx);
    }
    ash_i_free(old);
    return sh->status;
}
