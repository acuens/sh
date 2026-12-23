/*
 * ash_pipe.c - what commands read from and write to: files, the rings between the stages of a
 * pipeline that stays in the process, memory, the host's functions. And who may be stopped: tokens.
 *
 * A ring starts with 64 KiB and doubles up to 1 MiB while its reader is slower, as long as all rings
 * of a shell together stay under max_pipe_bytes; then the writer waits. A reader that goes away makes
 * writes fail with E_PIPE, a writer that goes away ends the data: as with the pipes of the system.
 */
#include "ash_internal.h"

enum { RING_FIRST = 65536, RING_LAST = 1 << 20, RING_LEAST = 4096, PUMP = 65536, MAX_THREADS = 256 };

/* ------------------------------------------------------------------ files */

ash_file *ash_i_file(ash_fam *fam, int kind) {
    ash_file *f = (ash_file *)ash_i_zalloc(sizeof *f);
    if (!f) return NULL;
    f->refs = 1, f->kind = kind, f->os = ASH_NO_OS, f->fam = fam;
    ash_i_mutex_init(&f->m);
    ash_i_cond_init(&f->c);
    return f;
}
ash_file *ash_i_file_os(ash_fam *fam, ash_os os, int own) {
    ash_file *f = ash_i_file(fam, F_OS);
    if (!f) {
        if (own) ash_i_os_close(os);
        return NULL;
    }
    f->os = os, f->own = (uint8_t)own;
    ash_i_os_kind(f);
    return f;
}
ash_file *ash_i_file_mem(ash_fam *fam, const char *p, size_t n) {
    ash_file *f = ash_i_file(fam, F_MEM);
    if (f && ash_i_put(&f->mem, p, n)) {
        ash_i_file_unref(f);
        return NULL;
    }
    return f;
}
void ash_i_file_ref(ash_file *f) {
    if (f) A_INC(&f->refs);
}

static void ring_free(ash_ring *r) {
    (void)__atomic_sub_fetch(&r->fam->pipe_bytes, r->cap, __ATOMIC_ACQ_REL);
    ash_i_mutex_free(&r->m);
    ash_i_cond_free(&r->can_read);
    ash_i_cond_free(&r->can_write);
    ash_i_free(r->p);
    ash_i_free(r);
}
static void ring_leave(ash_ring *r, int writer) {
    int last;
    ash_i_lock(&r->m);
    if (writer) r->no_writer = 1;
    else r->no_reader = 1;
    last = r->no_writer && r->no_reader;
    ash_i_wake(&r->can_read);
    ash_i_wake(&r->can_write);
    ash_i_unlock(&r->m);
    if (last) ring_free(r);
}

void ash_i_file_unref(ash_file *f) {
    int last;
    if (!f) return;
    if (f->kind == F_CAPTURE || f->kind == F_LINK) { /* somebody may wait to be the last one: ash_i_alone */
        ash_i_lock(&f->m);
        last = !A_DEC(&f->refs);
        if (!last) ash_i_wake(&f->c);
        ash_i_unlock(&f->m);
    } else {
        last = !A_DEC(&f->refs);
    }
    if (!last) return;
    if (f->ring) ring_leave(f->ring, f->kind == F_RING_W);
    ash_i_file_unref(f->link);
    if (f->own && f->os != ASH_NO_OS) ash_i_os_close(f->os);
    ash_i_bfree(&f->mem);
    ash_i_mutex_free(&f->m);
    ash_i_cond_free(&f->c);
    ash_i_free(f);
}

void ash_i_alone(ash_shell *sh, ash_file *f) {
    ash_i_lock(&f->m);
    while (A_GET(&f->refs) > 1 && !ash_i_token_why(sh->tok)) ash_i_wait(&f->c, &f->m);
    ash_i_unlock(&f->m);
}

/* ------------------------------------------------------------------ rings */

int ash_i_ring(ash_shell *sh, ash_file **rf, ash_file **wf) {
    ash_fam *fam = sh->fam;
    ash_ring *r = (ash_ring *)ash_i_zalloc(sizeof *r);
    *rf = *wf = NULL;
    if (!r) return E_NOMEM;
    r->fam = fam;
    r->cap = A_GET(&fam->pipe_bytes) + RING_FIRST > fam->max_pipe ? RING_LEAST : RING_FIRST;
    ash_i_mutex_init(&r->m);
    ash_i_cond_init(&r->can_read);
    ash_i_cond_init(&r->can_write);
    A_ADD(&fam->pipe_bytes, r->cap);
    r->p = (uint8_t *)ash_i_alloc(r->cap);
    *rf = ash_i_file(fam, F_RING_R);
    *wf = ash_i_file(fam, F_RING_W);
    if (!r->p || !*rf || !*wf) {
        ash_i_file_unref(*rf);
        ash_i_file_unref(*wf);
        *rf = *wf = NULL;
        ring_free(r);
        return E_NOMEM;
    }
    (*rf)->ring = (*wf)->ring = r;
    return 0;
}

static ptrdiff_t ring_read(ash_shell *sh, ash_ring *r, void *p, size_t n) {
    size_t k;
    ash_i_lock(&r->m);
    while (!r->n && !r->no_writer) {
        if (ash_i_stopped(sh)) {
            ash_i_unlock(&r->m);
            return -E_INTR;
        }
        r->r_wait++;
        ash_i_wait(&r->can_read, &r->m);
        r->r_wait--;
    }
    k = r->n < n ? r->n : n;
    if (k) {
        const size_t first = r->cap - r->at < k ? r->cap - r->at : k;
        memcpy(p, r->p + r->at, first);
        if (k > first) memcpy((uint8_t *)p + first, r->p, k - first);
        r->n -= k;
        r->at = r->n ? (r->at + k) % r->cap : 0;
        if (r->w_wait) ash_i_wake(&r->can_write);
    }
    ash_i_unlock(&r->m);
    return (ptrdiff_t)k;
}

static void ring_grow(ash_ring *r) {
    uint8_t *p;
    const size_t more = r->cap;
    if (r->cap >= RING_LAST || A_GET(&r->fam->pipe_bytes) + more > r->fam->max_pipe || !(p = (uint8_t *)ash_i_alloc(r->cap + more))) return;
    memcpy(p, r->p + r->at, r->cap - r->at);
    memcpy(p + (r->cap - r->at), r->p, r->at);
    ash_i_free(r->p);
    r->p = p, r->at = 0;
    r->cap += more;
    A_ADD(&r->fam->pipe_bytes, more);
}

static int ring_write(ash_shell *sh, ash_ring *r, const uint8_t *p, size_t n) {
    int e = 0;
    ash_i_lock(&r->m);
    while (n) {
        size_t k, end, first;
        if (r->no_reader) {
            e = E_PIPE;
            break;
        }
        if (r->n == r->cap) {
            if (ash_i_stopped(sh)) {
                e = E_INTR;
                break;
            }
            if (!r->r_wait) ring_grow(r);
            if (r->n == r->cap) {
                r->w_wait++;
                ash_i_wait(&r->can_write, &r->m);
                r->w_wait--;
                continue;
            }
        }
        k = r->cap - r->n < n ? r->cap - r->n : n;
        end = (r->at + r->n) % r->cap;
        first = r->cap - end < k ? r->cap - end : k;
        memcpy(r->p + end, p, first);
        if (k > first) memcpy(r->p, p + first, k - first);
        r->n += k, p += k, n -= k;
        if (r->r_wait) ash_i_wake(&r->can_read);
    }
    ash_i_unlock(&r->m);
    return e;
}

int ash_i_ospipe(ash_shell *sh, ash_file **r, ash_file **w) {
    ash_os a, b;
    const int e = ash_i_os_pipe(&a, &b);
    *r = *w = NULL;
    if (e) return e;
    *r = ash_i_file_os(sh->fam, a, 1);
    *w = ash_i_file_os(sh->fam, b, 1);
    if (*r && *w) return 0;
    ash_i_file_unref(*r);
    ash_i_file_unref(*w);
    *r = *w = NULL;
    return E_NOMEM;
}

/* ------------------------------------------------------------------ reading and writing */

ptrdiff_t ash_i_read(ash_shell *sh, ash_file *f, void *p, size_t n) {
    size_t got = 0;
    int e;
    if (!f) return -E_BADF;
    if (!n) return 0;
    ash_i_lock(&f->m);
    if (f->kind == F_CAPTURE || f->kind == F_RING_W || f->kind == F_LINK) {
        ash_i_unlock(&f->m);
        return -E_BADF;
    }
    if (f->mem.n > f->at) { /* F_MEM, or what a reader gave back */
        got = f->mem.n - f->at < n ? f->mem.n - f->at : n;
        memcpy(p, f->mem.p + f->at, got);
        f->at += got;
        ash_i_unlock(&f->m);
        return (ptrdiff_t)got;
    }
    e = f->kind;
    ash_i_unlock(&f->m);
    switch (e) {
        case F_OS:
            e = ash_i_os_read(sh, f, p, n, &got);
            return e ? -e : (ptrdiff_t)got;
        case F_RING_R: return ring_read(sh, f->ring, p, n);
        case F_ZERO: memset(p, 0, n); return (ptrdiff_t)n;
        case F_RANDOM: return ash_i_random(p, n) ? -E_IO : (ptrdiff_t)n;
        case F_HOST: {
            ptrdiff_t k = 0;
            ash_i_lock(&f->fam->io_m);
            if (f->host_fd == 0 && f->fam->io.read) k = f->fam->io.read(f->fam->io.ctx, p, n);
            ash_i_unlock(&f->fam->io_m);
            return k < 0 ? -E_IO : (size_t)k > n ? (ptrdiff_t)n : k;
        }
        default: return 0;
    }
}

int ash_i_write(ash_shell *sh, ash_file *f, const void *p, size_t n) {
    int e = 0;
    if (!f) return E_BADF;
    switch (f->kind) {
        case F_OS: return f->tty ? ash_i_tty_write(f, p, n) : ash_i_os_write(f->os, p, n);
        case F_RING_W: return ring_write(sh, f->ring, (const uint8_t *)p, n);
        case F_CAPTURE:
            ash_i_lock(&f->m);
            if (ash_i_put(&f->mem, p, n)) e = f->mem.err;
            ash_i_unlock(&f->m);
            return e;
        case F_HOST:
            ash_i_lock(&f->fam->io_m);
            if (f->fam->io.write && f->fam->io.write(f->fam->io.ctx, f->host_fd, p, n)) e = E_PIPE;
            ash_i_unlock(&f->fam->io_m);
            return e;
        case F_LINK: return ash_i_write(sh, f->link, p, n);
        case F_NULL: case F_ZERO: case F_RANDOM: return 0;
        default: return E_BADF;
    }
}

void ash_i_unread(ash_file *f, const void *p, size_t n) {
    int64_t at;
    if (!n || !f) return;
    ash_i_lock(&f->m);
    if (f->kind == F_MEM) {
        f->at -= n <= f->at ? n : f->at;
    } else if (f->kind != F_OS || !f->seek || ash_i_os_seek(f->os, -(int64_t)n, 1, &at)) {
        ash_buf b = {0};
        ash_i_put(&b, p, n);
        if (f->mem.n > f->at) ash_i_put(&b, f->mem.p + f->at, f->mem.n - f->at);
        if (!b.err) {
            ash_i_bfree(&f->mem);
            f->mem = b;
            f->at = 0;
        } else {
            ash_i_bfree(&b);
        }
    }
    ash_i_unlock(&f->m);
}

int ash_i_ready(ash_file *f) {
    int r;
    if (f->mem.n > f->at || (f->kind != F_RING_R && (f->kind != F_OS || f->seek))) return 1;
    if (f->kind == F_OS) return ash_i_os_ready(f);
    ash_i_lock(&f->ring->m);
    r = f->ring->n || f->ring->no_writer;
    ash_i_unlock(&f->ring->m);
    return r;
}

/* ------------------------------------------------------------------ threads of a shell */

int ash_i_spawn_thread(ash_fam *fam, void (*fn)(void *), void *arg) {
    int e;
    if (A_ADD(&fam->threads, 1) > MAX_THREADS) {
        (void)A_DEC(&fam->threads);
        return E_AGAIN;
    }
    A_INC(&fam->refs);
    if ((e = ash_i_thread(fn, arg)) != 0) {
        (void)A_DEC(&fam->threads);
        (void)A_DEC(&fam->refs);
    }
    return e;
}
void ash_i_thread_end(ash_fam *fam) {
    ash_i_lock(&fam->m);
    (void)A_DEC(&fam->threads);
    ash_i_wake(&fam->c);
    ash_i_unlock(&fam->m);
    (void)A_DEC(&fam->refs); /* the last look at it: ash_close waits for this */
}

typedef struct pump {
    ash_shell s; /* only fam and tok */
    ash_file *from, *to;
    int crlf;
} pump;

static void pump_run(pump *u) {
    char *b = (char *)ash_i_alloc(PUMP + 1);
    int cr = 0;
    while (b) {
        ptrdiff_t n = ash_i_read(&u->s, u->from, b + cr, PUMP);
        if (n <= 0) {
            if (cr) (void)ash_i_write(&u->s, u->to, b, 1);
            break;
        }
        if (u->crlf) {
            size_t i, o = 0;
            n += cr;
            cr = 0;
            for (i = 0; i < (size_t)n; i++) {
                if (b[i] == '\r') {
                    if (i + 1 == (size_t)n) {
                        cr = 1;
                        break;
                    }
                    if (b[i + 1] == '\n') continue;
                }
                b[o++] = b[i];
            }
            n = (ptrdiff_t)o;
        }
        if (n && ash_i_write(&u->s, u->to, b, (size_t)n)) break;
        if (cr) b[0] = '\r';
    }
    ash_i_free(b);
    ash_i_file_unref(u->from);
    ash_i_file_unref(u->to);
}
static void pump_main(void *arg) {
    pump *u = (pump *)arg;
    ash_fam *fam = u->s.fam;
    pump_run(u);
    ash_i_token_unref(u->s.tok);
    ash_i_free(u);
    ash_i_thread_end(fam);
}

int ash_i_pump(ash_shell *sh, ash_file *from, ash_file *to, int thread, int crlf) {
    pump *u = (pump *)ash_i_zalloc(sizeof *u);
    int e = u ? 0 : E_NOMEM;
    if (u) {
        u->s.fam = sh->fam, u->s.tok = sh->tok;
        u->from = from, u->to = to, u->crlf = crlf;
        if (!thread) {
            pump_run(u);
            ash_i_free(u);
            return 0;
        }
        A_INC(&u->s.tok->refs);
        if (!(e = ash_i_spawn_thread(sh->fam, pump_main, u))) return 0;
        ash_i_token_unref(u->s.tok);
        ash_i_free(u);
    }
    ash_i_file_unref(from);
    ash_i_file_unref(to);
    return e;
}

/* Every command that shares f sees the change: after a program took its part, the next `read` goes on
 * where the pipe is, not where memory was. At most what a pipe holds is read ahead of them. */
int ash_i_osify(ash_file *f) {
    ash_shell s;
    ash_file *src, *w;
    ash_os r, wr;
    int e;
    if (!f) return E_BADF;
    ash_i_lock(&f->m);
    if (f->kind == F_OS && f->mem.n <= f->at) {
        ash_i_unlock(&f->m);
        return 0;
    }
    if (f->kind == F_NULL) {
        if (!(e = ash_i_os_null(&f->os))) f->kind = F_OS, f->own = 1;
        ash_i_unlock(&f->m);
        return e;
    }
    if (f->kind == F_CAPTURE || f->kind == F_RING_W || f->kind == F_LINK) {
        ash_i_unlock(&f->m);
        return E_BADF;
    }
    if ((e = ash_i_os_pipe(&r, &wr)) != 0) {
        ash_i_unlock(&f->m);
        return e;
    }
    src = ash_i_file(f->fam, f->kind);
    w = ash_i_file_os(f->fam, wr, 1);
    if (!src || !w) {
        ash_i_unlock(&f->m);
        ash_i_file_unref(src);
        ash_i_file_unref(w);
        ash_i_os_close(r);
        return E_NOMEM;
    }
    src->own = f->own, src->seek = f->seek, src->tty = f->tty, src->pipe = f->pipe, src->host_fd = f->host_fd;
    src->os = f->os, src->ring = f->ring, src->mem = f->mem, src->at = f->at;
    memset(&f->mem, 0, sizeof f->mem);
    f->at = 0, f->ring = NULL;
    f->kind = F_OS, f->os = r, f->own = 1, f->seek = f->tty = 0, f->pipe = 1;
    ash_i_unlock(&f->m);
    if (src->kind == F_MEM && src->mem.n - src->at <= 4096) { /* fits in any pipe */
        e = ash_i_os_write(wr, src->mem.p + src->at, src->mem.n - src->at);
        ash_i_file_unref(src);
        ash_i_file_unref(w);
        return e;
    }
    memset(&s, 0, sizeof s);
    s.fam = f->fam;
    if (!(s.tok = ash_i_token(NULL))) {
        ash_i_file_unref(src);
        ash_i_file_unref(w);
        return E_NOMEM;
    }
    e = ash_i_pump(&s, src, w, 1, 0);
    ash_i_token_unref(s.tok);
    return e;
}

/* ------------------------------------------------------------------ tokens */

ash_token *ash_i_token(ash_token *up) {
    ash_token *t = (ash_token *)ash_i_zalloc(sizeof *t);
    if (!t) return NULL;
    t->refs = 1;
    if (up) A_INC(&up->refs);
    t->up = up;
    return t;
}
void ash_i_token_unref(ash_token *t) {
    while (t && !A_DEC(&t->refs)) {
        ash_token *up = t->up;
        ash_i_free(t);
        t = up;
    }
}
int ash_i_token_why(const ash_token *t) {
    for (; t; t = t->up) {
        const int w = A_GET(&t->why);
        if (w) return w;
    }
    return 0;
}
int ash_i_token_below(const ash_token *t, const ash_token *top) {
    for (; t; t = t->up)
        if (t == top) return 1;
    return 0;
}
void ash_i_token_stop(ash_fam *fam, ash_token *t, int why) {
    ash_running *r;
    A_SET(&t->why, why);
    ash_i_lock(&fam->m);
    for (r = fam->running; r; r = r->next)
        if (ash_i_token_below(r->tok, t)) ash_i_proc_kill(&r->p, why == 137 ? 9 : why == 130 ? 2 : 15);
    ash_i_wake(&fam->c);
    ash_i_unlock(&fam->m);
    ash_i_unblock(fam, t);
}

int ash_i_stopped(const ash_shell *sh) {
    const int why = ash_i_token_why(sh->tok);
    if (why || sh->in_trap) return why;
    switch (A_GET(&sh->fam->sig)) {
        case T_HUP: return 129;
        case T_INT: return 130;
        case T_QUIT: return 131;
        case T_TERM: return 143;
        default: return 0;
    }
}

int ash_i_tick(ash_shell *sh, unsigned n) {
    ash_fam *fam = sh->fam;
    if (fam->max_steps && A_ADD(&fam->steps, n) > fam->max_steps && !A_GET(&fam->limit)) {
        ash_token *t = sh->tok;
        while (t->up) t = t->up;
        A_SET(&fam->limit, 1);
        ash_i_token_stop(fam, t, 124);
    }
    return ash_i_stopped(sh);
}
