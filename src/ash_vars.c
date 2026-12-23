/*
 * ash_vars.c - variables, arrays, functions, positional parameters. A subshell gets the same table
 * entries as its parent; whoever changes one first makes a copy of it, so that a stage of a pipeline
 * costs one table of pointers and no lock.
 */
#include "ash_internal.h"

/* ------------------------------------------------------------------ entries */

void ash_i_item_unref(ash_item *it) {
    size_t i;
    if (!it || A_DEC(&it->refs)) return;
    for (i = 0; i < it->arr_n; i++) ash_i_free(it->arr[i].s);
    ash_i_free(it->arr);
    ash_i_free(it->val);
    ash_i_free(it->name);
    ash_i_free(it->file);
    if (it->prog) ash_i_prog_unref(it->prog);
    ash_i_free(it);
}
static uint32_t hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}
static ash_item *item_new(const char *name) {
    ash_item *it = (ash_item *)ash_i_zalloc(sizeof *it);
    if (!it) return NULL;
    it->refs = 1;
    it->hash = hash(name);
    it->flags = V_UNSET;
    if ((it->name = ash_i_sdup(name)) != NULL) return it;
    ash_i_free(it);
    return NULL;
}
static ash_item *item_copy(const ash_item *o) {
    ash_item *it = item_new(o->name);
    size_t i;
    if (!it) return NULL;
    it->flags = o->flags;
    if (o->val && !(it->val = ash_i_sdup(o->val))) goto fail;
    if (o->arr_n) {
        if (!(it->arr = (ash_elem *)ash_i_alloc(o->arr_n * sizeof *it->arr))) goto fail;
        it->arr_cap = o->arr_n;
        for (i = 0; i < o->arr_n; i++) {
            it->arr[i].i = o->arr[i].i;
            if (!(it->arr[i].s = ash_i_sdup(o->arr[i].s))) goto fail;
            it->arr_n++;
        }
    }
    return it;
fail:
    ash_i_item_unref(it);
    return NULL;
}

static uint32_t slot(const ash_tab *t, const char *name, uint32_t h) {
    uint32_t i = h & (t->cap - 1);
    while (t->s[i] && (t->s[i]->hash != h || strcmp(t->s[i]->name, name))) i = (i + 1) & (t->cap - 1);
    return i;
}
ash_item *ash_i_find(const ash_tab *t, const char *name) { return t->cap ? t->s[slot(t, name, hash(name))] : NULL; }

/* takes it (one reference), in place of one of the same name; not 0: no memory, and it is gone */
static int tab_put(ash_tab *t, ash_item *it) {
    uint32_t i;
    if ((t->n + 1) * 4 > t->cap * 3) {
        ash_tab b;
        b.cap = t->cap ? t->cap * 2 : 64, b.n = t->n;
        if (!(b.s = (ash_item **)ash_i_zalloc(b.cap * sizeof *b.s))) {
            ash_i_item_unref(it);
            return -1;
        }
        for (i = 0; i < t->cap; i++)
            if (t->s[i]) b.s[slot(&b, t->s[i]->name, t->s[i]->hash)] = t->s[i];
        ash_i_free(t->s);
        *t = b;
    }
    i = slot(t, it->name, it->hash);
    if (t->s[i]) ash_i_item_unref(t->s[i]);
    else t->n++;
    t->s[i] = it;
    return 0;
}
static void tab_del(ash_tab *t, const char *name) {
    uint32_t i, j;
    if (!t->cap) return;
    i = slot(t, name, hash(name));
    if (!t->s[i]) return;
    ash_i_item_unref(t->s[i]);
    t->s[i] = NULL;
    t->n--;
    for (j = (i + 1) & (t->cap - 1); t->s[j]; j = (j + 1) & (t->cap - 1)) { /* close the gap */
        const uint32_t home = t->s[j]->hash & (t->cap - 1);
        if (((j - home) & (t->cap - 1)) >= ((j - i) & (t->cap - 1))) {
            t->s[i] = t->s[j];
            t->s[j] = NULL;
            i = j;
        }
    }
}
int ash_i_tab_copy(ash_tab *d, const ash_tab *s) {
    uint32_t i;
    *d = *s;
    if (!s->cap) return 0;
    if (!(d->s = (ash_item **)ash_i_alloc(s->cap * sizeof *d->s))) {
        d->cap = d->n = 0;
        return -1;
    }
    for (i = 0; i < s->cap; i++) {
        d->s[i] = s->s[i];
        if (d->s[i]) A_INC(&d->s[i]->refs);
    }
    return 0;
}
void ash_i_tab_free(ash_tab *t) {
    uint32_t i;
    for (i = 0; i < t->cap; i++) ash_i_item_unref(t->s[i]);
    ash_i_free(t->s);
    memset(t, 0, sizeof *t);
}
static int by_item(const void *a, const void *b, void *ctx) {
    (void)ctx;
    return strcmp(((const ash_item *)a)->name, ((const ash_item *)b)->name);
}
ash_item **ash_i_sorted(ash_shell *sh, const ash_tab *t, size_t *n) {
    ash_item **v = (ash_item **)ash_i_anew(&sh->mem, (t->n + 1) * sizeof *v);
    uint32_t i;
    *n = 0;
    (void)ash_i_spend(sh, t->n * (size_t)16);
    for (i = 0; v && i < t->cap; i++)
        if (t->s[i]) v[(*n)++] = t->s[i];
    if (v && !ash_i_sort((void **)v, *n, by_item, NULL)) return v;
    ash_i_oom(sh);
    return NULL;
}

/* ------------------------------------------------------------------ variables */

ash_item *ash_i_var(ash_shell *sh, const char *name) { return ash_i_find(&sh->vars, name); }

const char *ash_i_elem(const ash_item *v, int64_t i) {
    size_t lo = 0, hi = v->arr_n;
    if (i < 0) i += ash_i_top(v);
    if (!(v->flags & V_ARRAY)) return i == 0 ? v->val : NULL;
    if (hi && i >= 0 && (uint64_t)i < hi && v->arr[i].i == i) return v->arr[i].s; /* no holes */
    while (lo < hi) {
        const size_t m = (lo + hi) / 2;
        if (v->arr[m].i < i) lo = m + 1;
        else hi = m;
    }
    return lo < v->arr_n && v->arr[lo].i == i ? v->arr[lo].s : NULL;
}

int64_t ash_i_top(const ash_item *v) { return !(v->flags & V_ARRAY) ? v->val != NULL : v->arr_n ? v->arr[v->arr_n - 1].i + 1 : 0; }

static const char *dynamic(ash_shell *sh, const ash_item *v) {
    int64_t r = 0;
    switch (v->name[0]) {
        case 'R':
            if (!sh->rnd) sh->rnd = (uint32_t)ash_i_mono() | 1;
            sh->rnd ^= sh->rnd << 13, sh->rnd ^= sh->rnd >> 17, sh->rnd ^= sh->rnd << 5;
            r = sh->rnd >> 8 & 32767;
            break;
        case 'S':
            if (v->val) ash_i_int(v->val, &r);
            r += (ash_i_mono() - sh->fam->t0) / NS_IN_S;
            break;
        case 'L': r = sh->line; break;
        case 'B': r = sh->sub; break;
        default: r = ash_i_now() / NS_IN_S; break;
    }
    return ash_i_num(sh, r);
}
/* element i of PIPESTATUS, BASH_SOURCE, FUNCNAME (the innermost comes first), which are kept elsewhere */
static const char *special(ash_shell *sh, const char *name, int i) {
    const int src = name[0] == 'B', at = sh->frames_n - 2 * i - 2 + src;
    if (!strcmp(name, "PIPESTATUS")) return i < sh->pipe_n ? ash_i_num(sh, sh->pipe_status[i]) : NULL;
    return at >= 0 && !strcmp(name, src ? "BASH_SOURCE" : "FUNCNAME") && (src || sh->fn_calls) ? sh->frames[at] : NULL;
}
const char *ash_i_get(ash_shell *sh, const char *name) {
    const ash_item *v = ash_i_find(&sh->vars, name);
    if (!v) return special(sh, name, 0);
    if (v->flags & V_DYN) return dynamic(sh, v);
    return ash_i_elem(v, 0);
}

int ash_i_list(ash_shell *sh, const char *name, char ***out, int64_t **idx) {
    const ash_item *v = ash_i_find(&sh->vars, name);
    ash_list l = {0};
    const char *s;
    int i;
    const int n = v && v->flags & V_ARRAY ? (int)v->arr_n : v ? ash_i_get(sh, name) != NULL : 0x7fffffff;
    for (i = 0; i < n && (s = !v ? special(sh, name, i) : v->flags & V_ARRAY ? v->arr[i].s : ash_i_get(sh, name)) != NULL; i++)
        if (ash_i_add(sh, &l, ash_i_keep(sh, s))) return -1;
    *out = l.v;
    if (!idx) return i;
    *idx = (int64_t *)ash_i_anew(&sh->mem, ((size_t)i + 1) * sizeof **idx);
    if (!*idx) return ash_i_oom(sh);
    for (l.cap = 0; l.cap < i; l.cap++) (*idx)[l.cap] = v && v->flags & V_ARRAY ? v->arr[l.cap].i : l.cap;
    return i;
}

/* the entry for a change: this shell's own */
ash_item *ash_i_own(ash_shell *sh, const char *name) {
    ash_item *it = ash_i_find(&sh->vars, name), *c;
    if (it && A_GET(&it->refs) == 1) return it;
    c = it ? item_copy(it) : item_new(name);
    if (!c) return NULL;
    return tab_put(&sh->vars, c) ? NULL : c;
}
static int locked(ash_shell *sh, const char *name, const ash_item *it) {
    if (!it || !(it->flags & V_READONLY)) return 0;
    ash_i_warn(sh, "%s: readonly variable", name);
    return 1;
}
static void no_array(ash_item *it) {
    size_t i;
    for (i = 0; i < it->arr_n; i++) ash_i_free(it->arr[i].s);
    ash_i_free(it->arr);
    it->arr = NULL;
    it->arr_n = it->arr_cap = 0;
    it->flags &= (uint8_t)~V_ARRAY;
}
static int put_elem(ash_item *it, int64_t i, const char *s) {
    size_t at = it->arr_n, k;
    char *d = ash_i_sdup(s);
    if (!d) return -1;
    while (at && it->arr[at - 1].i >= i) at--;
    if (at < it->arr_n && it->arr[at].i == i) {
        ash_i_free(it->arr[at].s);
        it->arr[at].s = d;
        return 0;
    }
    if (it->arr_n == it->arr_cap) {
        const size_t cap = it->arr_cap ? it->arr_cap * 2 : 8;
        ash_elem *p = (ash_elem *)ash_i_realloc(it->arr, cap * sizeof *p);
        if (!p) {
            ash_i_free(d);
            return -1;
        }
        it->arr = p, it->arr_cap = cap;
    }
    for (k = it->arr_n++; k > at; k--) it->arr[k] = it->arr[k - 1];
    it->arr[at].i = i, it->arr[at].s = d;
    return 0;
}
/* a scalar becomes an array: its value is element 0 */
static int to_array(ash_item *it) {
    if (it->flags & V_ARRAY) return 0;
    if (it->val && put_elem(it, 0, it->val)) return -1;
    ash_i_free(it->val);
    it->val = NULL;
    it->flags |= V_ARRAY;
    return 0;
}

int ash_i_set_quiet(ash_shell *sh, const char *name, const char *v, int flags) {
    ash_item *it;
    char *d = ash_i_sdup(v); /* v may be the old value */
    if (!d || !(it = ash_i_own(sh, name))) {
        ash_i_free(d);
        return ash_i_oom(sh);
    }
    if (it->flags & V_DYN) {
        int64_t n = 0;
        ash_i_int(d, &n);
        if (name[0] == 'R') sh->rnd = (uint32_t)n * 2654435761u | 1;
        ash_i_free(d);
        if (name[0] == 'S') {
            ash_i_free(it->val);
            it->val = ash_i_sdup(ash_i_num(sh, (int64_t)((uint64_t)n - (uint64_t)((ash_i_mono() - sh->fam->t0) / NS_IN_S))));
        }
        return 0;
    }
    if (it->flags & V_ARRAY) {
        const int e = put_elem(it, 0, d);
        ash_i_free(d);
        if (e) return ash_i_oom(sh);
    } else {
        ash_i_free(it->val);
        it->val = d;
    }
    it->flags = (uint8_t)((it->flags & ~V_UNSET) | flags | (sh->opts & O_ALLEXPORT ? V_EXPORT : 0));
    return 0;
}
int ash_i_set(ash_shell *sh, const char *name, const char *v) {
    const ash_item *it = ash_i_find(&sh->vars, name);
    int64_t n;
    if (locked(sh, name, it)) return 1;
    if (it && it->flags & V_INT) {
        if (ash_i_arith(sh, v, &n)) return 1;
        v = ash_i_num(sh, n);
    }
    if (name[0] == 'O' && !strcmp(name, "OPTIND")) sh->opt_at = 0;
    return ash_i_set_quiet(sh, name, v, 0);
}
int ash_i_set_at(ash_shell *sh, const char *name, int64_t i, const char *v) {
    ash_item *it = ash_i_find(&sh->vars, name);
    int64_t k;
    if (locked(sh, name, it)) return 1;
    k = i < 0 && it ? i + ash_i_top(it) : i;
    if (k < 0 || k == INT64_MAX) return ash_i_warn(sh, "%s[%l]: bad array subscript", name, i), 1; /* there is always one behind the last */
    if (!(it = ash_i_own(sh, name)) || to_array(it) || put_elem(it, k, v)) return ash_i_oom(sh);
    it->flags &= (uint8_t)~V_UNSET;
    return 0;
}
int ash_i_set_arr(ash_shell *sh, const char *name, char *const *v, size_t n) {
    size_t i;
    ash_item *it = ash_i_find(&sh->vars, name);
    if (locked(sh, name, it)) return 1;
    if (!(it = ash_i_own(sh, name))) return ash_i_oom(sh);
    no_array(it);
    ash_i_free(it->val);
    it->val = NULL;
    it->flags = (uint8_t)((it->flags & ~V_UNSET) | V_ARRAY);
    for (i = 0; i < n; i++)
        if (put_elem(it, (int64_t)i, v[i])) return ash_i_oom(sh);
    return 0;
}
int ash_i_unset(ash_shell *sh, const char *name) {
    const ash_item *it = ash_i_find(&sh->vars, name);
    size_t i;
    if (it && it->flags & V_READONLY) return 1;
    for (i = sh->saved_n; it && i > sh->saved_base; i--)
        if (!strcmp(sh->saved[i - 1].name, name)) { /* a local one stays hidden until the function returns */
            ash_item *e = item_new(name);
            if (!e || tab_put(&sh->vars, e)) return ash_i_oom(sh), 0;
            return 0;
        }
    tab_del(&sh->vars, name);
    return 0;
}
int ash_i_unset_at(ash_shell *sh, const char *name, int64_t i) {
    ash_item *it = ash_i_find(&sh->vars, name);
    size_t k;
    if (!it) return 0;
    if (it->flags & V_READONLY) return 1;
    if (!(it->flags & V_ARRAY)) return i ? 3 : ash_i_unset(sh, name);
    if (i < 0 && (i += ash_i_top(it)) < 0) return 2;
    for (k = 0; k < it->arr_n && it->arr[k].i != i; k++) {
    }
    if (k == it->arr_n) return 0;
    if (!(it = ash_i_own(sh, name))) return ash_i_oom(sh), 0;
    ash_i_free(it->arr[k].s);
    for (it->arr_n--; k < it->arr_n; k++) it->arr[k] = it->arr[k + 1];
    return 0;
}
int ash_i_flag(ash_shell *sh, const char *name, int add, int del) {
    ash_item *it = ash_i_find(&sh->vars, name);
    if (it && (it->flags & (add | del)) == add) return 0;
    if (!(it = ash_i_own(sh, name))) return ash_i_oom(sh);
    if (add & V_ARRAY && to_array(it)) return ash_i_oom(sh);
    it->flags = (uint8_t)((it->flags | add) & ~del);
    return 0;
}

/* ------------------------------------------------------------------ local, and x=1 command */

int ash_i_hide(ash_shell *sh, const char *name) {
    ash_item *it = ash_i_find(&sh->vars, name);
    ash_saved *s;
    if (sh->saved_n == sh->saved_cap) {
        const size_t cap = sh->saved_cap ? sh->saved_cap * 2 : 16;
        ash_saved *p = (ash_saved *)ash_i_realloc(sh->saved, cap * sizeof *p);
        if (!p) return ash_i_oom(sh);
        sh->saved = p, sh->saved_cap = cap;
    }
    s = &sh->saved[sh->saved_n];
    if (!(s->name = ash_i_sdup(name))) return ash_i_oom(sh);
    s->old = it;
    if (it) A_INC(&it->refs);
    sh->saved_n++;
    return 0;
}
void ash_i_unhide(ash_shell *sh, size_t from, size_t to) {
    size_t i;
    for (i = to; i-- > from;) {
        const ash_saved s = sh->saved[i];
        if (!s.old) tab_del(&sh->vars, s.name);
        else if (tab_put(&sh->vars, s.old)) ash_i_oom(sh);
        ash_i_free(s.name);
    }
    if (to > from) {
        for (i = to; i < sh->saved_n; i++) sh->saved[from + i - to] = sh->saved[i];
        sh->saved_n -= to - from;
    }
}

/* ------------------------------------------------------------------ functions, parameters, environment */

int ash_i_fn_set(ash_shell *sh, const ash_node *def, ash_prog *prog) {
    ash_item *it = item_new(def->name);
    if (!it) return ash_i_oom(sh);
    it->is_fn = 1, it->flags = 0;
    it->body = def->a;
    if ((def->src && !(it->val = ash_i_sdup(def->src))) || (sh->file && !(it->file = ash_i_sdup(sh->file)))) {
        ash_i_item_unref(it);
        return ash_i_oom(sh);
    }
    A_INC(&prog->refs);
    it->prog = prog;
    return tab_put(&sh->fns, it) ? ash_i_oom(sh) : 0;
}
void ash_i_fn_unset(ash_shell *sh, const char *name) { tab_del(&sh->fns, name); }
int ash_i_alias(ash_shell *sh, const char *name, const char *v) {
    ash_item *it;
    if (!v) return tab_del(&sh->aliases, name), 0;
    if (!(it = item_new(name)) || !(it->val = ash_i_sdup(v))) return ash_i_item_unref(it), ash_i_oom(sh);
    it->id = (uint32_t)A_ADD(&sh->fam->alias_seq, 1);
    return tab_put(&sh->aliases, it) ? ash_i_oom(sh) : 0;
}

char **ash_i_argv(char *const *v, int n) {
    size_t need;
    int i;
    char **p, *d;
    if (n < 0) n = 0;
    need = ((size_t)n + 1) * sizeof *v;
    for (i = 0; i < n; i++) need += strlen(v[i]) + 1;
    if (!(p = (char **)ash_i_alloc(need))) return NULL;
    d = (char *)(p + n + 1);
    for (i = 0; i < n; i++) {
        const size_t k = strlen(v[i]) + 1;
        p[i] = (char *)memcpy(d, v[i], k);
        d += k;
    }
    p[n] = NULL;
    return p;
}
ash_params *ash_i_params(char *const *v, int n) {
    ash_params *p = (ash_params *)ash_i_zalloc(sizeof *p);
    if (!p) return NULL;
    p->refs = 1, p->n = n < 0 ? 0 : n;
    if ((p->v = ash_i_argv(v, n)) != NULL) return p;
    ash_i_free(p);
    return NULL;
}
void ash_i_params_unref(ash_params *p) {
    if (!p || A_DEC(&p->refs)) return;
    ash_i_free(p->v);
    ash_i_free(p);
}

char **ash_i_environ(ash_shell *sh) {
    ash_list l = {0};
    uint32_t i;
    for (i = 0; i < sh->vars.cap; i++) {
        const ash_item *it = sh->vars.s[i];
        if (it && (it->flags & (V_EXPORT | V_UNSET | V_ARRAY)) == V_EXPORT && it->val && ash_i_add(sh, &l, ash_i_afmt(sh, "%s=%s", it->name, it->val))) return NULL;
    }
    return l.v ? l.v : (char **)ash_i_anew(&sh->mem, sizeof *l.v);
}
int ash_i_import_env(ash_shell *sh, const char *const *env) {
    for (; *env; env++) {
        const char *eq = strchr(*env, '=');
        char *name;
        int e;
        if (!eq || eq == *env) continue;
        if (!(name = ash_i_dup(*env, (size_t)(eq - *env)))) return -1;
        e = ash_i_set_quiet(sh, name, eq + 1, V_EXPORT);
        ash_i_free(name);
        if (e) return -1;
    }
    return 0;
}
