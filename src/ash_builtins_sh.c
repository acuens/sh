/* ash_builtins_sh.c - the commands that are the shell's own: set, trap, read, export, test, printf ... */
#include "ash_internal.h"

#define FN(name) int ash_i_bi_##name##_(ash_call *c)

static unsigned opts(ash_call *c, const char *spec) {
    unsigned o;
    c->bad = 2;
    o = ash_i_opts(c, spec, "");
    c->bad = 1;
    return o;
}
static void is_name(ash_call *c, const char *s) {
    if (!ash_i_isname(s, strlen(s))) ash_i_fail(c, "`%s': not a valid identifier", s);
}

FN(true) { return 0 * c->argc; }
FN(false) { return c->bad; }

/* ------------------------------------------------------------------ leaving things */

static int number(ash_call *c, int64_t *n) { /* the argument, when there is one: 0, or it is no number */
    if (c->argc < 2 || ash_i_int(c->argv[1], n)) return 0;
    return ash_i_err_line(c, "%s: numeric argument required", c->argv[1]);
}
FN(break) { /* and continue */
    ash_shell *const sh = c->sh;
    int64_t n = 1;
    if (!sh->loops) return ash_i_err_line(c, "only meaningful in a `for', `while', or `until' loop"), 0;
    if (number(c, &n)) {
        sh->jump = J_EXIT;
        return sh->status = 128;
    }
    sh->jump = c->name[0] == 'c' && n > 0 ? J_CONTINUE : J_BREAK;
    sh->jump_n = n < 1 || n > sh->loops ? sh->loops : (int)n;
    return n < 1 ? sh->status = ash_i_err_line(c, "%s: loop count out of range", c->argv[1]) : 0;
}
FN(return) { /* and exit */
    ash_shell *const sh = c->sh;
    const int leave = c->name[0] == 'e';
    int64_t n = sh->status;
    if (!leave && !sh->fn_calls && !sh->sourcing) return ash_i_err_line(c, "can only `return' from a function or sourced script"), 2;
    if (number(c, &n)) n = 2;
    else if (leave && c->argc > 2) return ash_i_err_line(c, "too many arguments");
    sh->jump = leave ? J_EXIT : J_RETURN;
    return sh->status = (int)(n & 255);
}
FN(eval) {
    ash_shell *const sh = c->sh;
    ash_buf *const b = ash_i_xbuf(c);
    const char *const what = sh->what;
    int i, st;
    ash_i_opts(c, "^-", "");
    for (i = 0; i < c->argc; i++) ash_i_fmt(b, i ? " %s" : "%s", c->argv[i]);
    ash_i_xstr(c, b);
    sh->what = "eval";
    st = b->n ? ash_i_run_text(sh, b->p, b->n, sh->line ? sh->line : 1) : 0;
    sh->what = what;
    return st;
}
/* the first dir/name on a PATH-like list that is a file (dir: a directory); NULL */
static const char *on_path(ash_call *c, const char *list, const char *name, int dir) {
    ash_buf *const b = ash_i_xbuf(c);
    const char *s;
    size_t n;
    ash_stat st;
    while (list && *list) {
        list = ash_i_list_next(list, &s, &n);
        if (!n && dir) continue;
        b->n = 0;
        ash_i_put(b, n ? s : ".", n ? n : 1);
        ash_i_push_name(b, name);
        if (!ash_i_stat(c->sh, ash_i_xstr(c, b), 1, &st) && (st.type == 'd') == dir) return b->p;
    }
    return NULL;
}
FN(source) {
    ash_shell *const sh = c->sh;
    ash_params *const old = sh->par, *par = NULL;
    const char *const file = sh->file, *const what = sh->what, *name, *full;
    const int frames = sh->frames_n, line = sh->line;
    int e;
    ash_i_opts(c, "^", "");
    if (!c->argc) c->bad = 2, ash_i_misuse(c, "filename argument required");
    name = c->argv[0], full = strchr(name, '/') ? NULL : on_path(c, ash_i_get(sh, "PATH"), name, 0); /* a script need not be executable to be found */
    full = ash_i_xcopy(c, full ? full : name), name = ash_i_xcopy(c, name);
    if (c->argc > 1 && !(par = ash_i_params(c->argv + 1, c->argc - 1))) ash_i_xoom(c);
    if (ash_i_push(sh, "source", name)) {
        ash_i_params_unref(par);
        return 2;
    }
    if (par) sh->par = par;
    sh->file = name, sh->what = NULL;
    sh->sourcing++; /* its break may end a loop around this */
    e = ash_i_run_file(sh, full);
    sh->sourcing--;
    if (sh->jump == J_RETURN) sh->jump = J_NONE;
    if (par) {
        ash_i_params_unref(sh->par);
        sh->par = old;
    }
    sh->file = file, sh->what = what, sh->frames_n = frames, sh->line = line;
    if (e >= 0) return sh->status;
    e = sh->status;
    if (e == E_NOEXEC) return ash_i_err_line(c, "%s: cannot execute binary file", name), 126;
    ash_i_warn(sh, "%s: %e", name, e);
    return 1;
}
FN(exec) {
    ash_shell *const sh = c->sh;
    opts(c, "^cla:"); /* another argv[0] is not possible everywhere */
    if (!c->argc) return 0;
    sh->by = "exec";
    ash_i_command(sh, c->argc, c->argv, 1);
    sh->by = NULL;
    sh->finished = sh->status != 126 && sh->status != 127; /* the program took this one's place: no trap on EXIT */
    sh->jump = J_EXIT;
    return sh->status;
}

/* ------------------------------------------------------------------ variables */

static void show_value(ash_call *c, const ash_item *v, int how) { /* =value, as declare -p ('"') and set (0) have it */
    ash_buf *const b = &c->out;
    size_t i;
    if (v->flags & V_ARRAY) {
        ash_i_puts(b, "=(");
        for (i = 0; i < v->arr_n; i++) {
            ash_i_fmt(b, i ? " [%l]=" : "[%l]=", v->arr[i].i);
            ash_i_quote(b, v->arr[i].s, '"');
        }
        ash_i_putc(b, ')');
    } else {
        const char *const s = v->flags & V_DYN ? ash_i_get(c->sh, v->name) : v->val;
        ash_i_putc(b, '=');
        if (how || *s) ash_i_quote(b, s, how);
    }
    ash_i_putc(b, '\n');
}
static void show(ash_call *c, const ash_item *v) {
    const int f = v->flags & (V_ARRAY | V_INT | V_READONLY | V_EXPORT);
    ash_i_outf(c, "declare -%s%s%s%s%s %s", f ? "" : "-", f & V_ARRAY ? "a" : "", f & V_INT ? "i" : "", f & V_READONLY ? "r" : "", f & V_EXPORT ? "x" : "", v->name);
    if (v->flags & V_UNSET) ash_i_outc(c, '\n');
    else show_value(c, v, '"');
    ash_i_more(c);
}
static ash_item **sorted(ash_call *c, const ash_tab *t, size_t *n) {
    ash_item **const v = ash_i_sorted(c->sh, t, n);
    if (!v) ash_i_xoom(c);
    return v;
}
static void show_fn(ash_call *c, const ash_item *f, int name, int all) {
    ash_i_outf(c, "%s%s\n", name && all ? "declare -f " : "", name || !f->val ? f->name : f->val);
    ash_i_more(c);
}
static const ash_assign *array_arg(const ash_shell *sh, int k) { /* the kth a=(...) of the command under way */
    const ash_word *w;
    for (w = sh->decl; w; w = w->next)
        if (w->as && w->as->is_arr && k-- == 0) return w->as;
    return NULL;
}
/* export, readonly, local, declare, typeset */
FN(declare) {
    ASH_TABLE(char) LETTERS[] = "airxpfFgn";
    ASH_TABLE(uint16_t) FLAG[] = {V_ARRAY, V_INT, V_READONLY, V_EXPORT, 256, 512, 1024, 2048, 4096};
    enum { PRINT = 256, FNS = 512, FNAMES = 1024, GLOBAL = 2048, NOT = 4096, ATTR = V_ARRAY | V_INT | V_READONLY | V_EXPORT };
    ash_shell *const sh = c->sh;
    const char kind = c->name[0]; /* e r l d t */
    const int decl = kind == 'd' || kind == 't';
    int i, on[2] = {0, 0}, arrays = 0, add, del, local;
    size_t n, k;
    if (kind == 'l' && !sh->fn_calls) return ash_i_err_line(c, "can only be used in a function");
    for (i = 1; i < c->argc && (c->argv[i][0] == '-' || c->argv[i][0] == '+') && c->argv[i][1]; i++) {
        const char *a = c->argv[i], *p;
        if (!strcmp(a, "--") && i++) break;
        if (a[1] == '-') ash_i_opts(c, "", ""); /* --help */
        for (k = *a++ == '+'; *a; a++) {
            p = strchr(kind == 'e' ? "pfn" : kind == 'r' ? "pfa" : "airxpfFg", *a);
            c->bad = 2;
            if (!p) ash_i_misuse(c, "invalid option -- '%c'", *a);
            c->bad = 1;
            on[k] |= FLAG[strchr(LETTERS, *a) - LETTERS];
        }
    }
    add = on[0] & ATTR, del = on[1] & ATTR, local = kind == 'l' || (decl && sh->fn_calls && !(on[0] & GLOBAL));
    if (kind == 'e') on[0] & NOT ? (del |= V_EXPORT) : (add |= V_EXPORT);
    if (kind == 'r') add |= V_READONLY;
    if (on[0] & (FNS | FNAMES)) {
        const int all = i == c->argc;
        ash_item **v = all ? sorted(c, &sh->fns, &n) : NULL;
        for (k = 0; all && decl && k < n; k++) show_fn(c, v[k], on[0] & FNAMES, 1);
        for (; i < c->argc; i++) {
            const ash_item *const f = ash_i_find(&sh->fns, c->argv[i]);
            if (!f) c->st = 1;
            else if (decl) show_fn(c, f, on[0] & FNAMES, 0);
        }
        return c->st;
    }
    if (i >= c->argc) {
        ash_item **const v = sorted(c, &sh->vars, &n);
        for (k = 0; (kind != 'l' || on[0]) && k < n; k++)
            if ((v[k]->flags & add) == add) show(c, v[k]);
        return 0;
    }
    for (; i < c->argc; i++) {
        char *const name = c->argv[i], *const eq = strchr(name, '='), *const val = eq ? eq + 1 : NULL;
        const int append = eq && eq > name && eq[-1] == '+';
        const ash_assign *arr = NULL;
        const ash_item *it;
        if (on[0] & PRINT) {
            if (!(it = ash_i_var(sh, name))) ash_i_err_line(c, "%s: not found", name);
            else show(c, it);
            continue;
        }
        if (eq) eq[-append] = 0;
        if (!ash_i_isname(name, strlen(name))) {
            if (eq) eq[-append] = append ? '+' : '=';
            ash_i_err_line(c, "`%s': not a valid identifier", name);
            continue;
        }
        if (val && !strcmp(val, "(") && (arr = array_arg(sh, arrays)) != NULL && strcmp(arr->name, name)) arr = NULL;
        arrays += arr != NULL;
        it = ash_i_var(sh, name);
        if (it && it->flags & V_READONLY && (val || local || del & V_READONLY)) {
            ash_i_warn(sh, local ? "local: %s: readonly variable" : "%s: readonly variable", name);
            c->st = 1;
            continue;
        }
        if (local) {
            for (k = sh->saved_n; k > sh->saved_base && strcmp(sh->saved[k - 1].name, name); k--) {
            }
            if (k == sh->saved_base) {
                const int exported = it ? it->flags & V_EXPORT : 0;
                if (ash_i_hide(sh, name)) return 2;
                ash_i_unset(sh, name);
                if (ash_i_flag(sh, name, exported, 0)) return 2;
            }
        }
        if (add & (V_ARRAY | V_INT) && ash_i_flag(sh, name, add & (V_ARRAY | V_INT), 0)) return 2;
        if (arr) {
            const int status = sh->subst_status;
            if (ash_i_assign(sh, arr)) return sh->status ? sh->status : 1;
            sh->subst_status = status;
        } else if (append) {
            ash_assign a;
            ash_word w;
            memset(&a, 0, sizeof a);
            memset(&w, 0, sizeof w);
            a.name = name, a.val = &w, a.append = 1, w.lit = val;
            if (ash_i_assign(sh, &a)) return 1;
        } else if (val && ash_i_set(sh, name, val)) {
            c->st = 1;
            continue;
        }
        if (ash_i_flag(sh, name, add & (V_READONLY | V_EXPORT), del)) return 2;
    }
    return c->st;
}
FN(unset) {
    ash_shell *const sh = c->sh;
    const unsigned o = opts(c, "^fv");
    int i, bad;
    for (i = 0; i < c->argc; i++) {
        char *const a = c->argv[i], *const b = strchr(a, '[');
        const size_t n = strlen(a);
        int64_t k;
        const int wrong = !ash_i_isname(a, b ? (size_t)(b - a) : n) || (b && (a[n - 1] != ']' || !b[2]));
        if (o & 1 || (!(o & 2) && !b && !ash_i_var(sh, a) && ash_i_find(&sh->fns, a))) {
            ash_i_fn_unset(sh, a);
            continue;
        }
        if (wrong) {
            ash_i_err_line(c, "`%s': not a valid identifier", a);
            continue;
        }
        if (b) {
            *b = 0, a[n - 1] = 0;
            if ((b[1] == '@' || b[1] == '*') && !b[2]) bad = ash_i_unset(sh, a);
            else if (ash_i_arith(sh, b + 1, &k)) bad = 0, c->st = 1;
            else bad = ash_i_unset_at(sh, a, k);
        } else {
            bad = ash_i_unset(sh, a);
        }
        if (bad) ash_i_err_line(c, bad == 1 ? "%s: cannot unset: readonly variable" : bad == 2 ? "[%s]: bad array subscript" : "%s: not an array variable", bad == 2 ? b + 1 : a);
    }
    return c->st;
}
static int set_params(ash_call *c, char *const *v, int n) {
    ash_params *const p = ash_i_params(v, n);
    if (!p) ash_i_xoom(c);
    ash_i_params_unref(c->sh->par);
    c->sh->par = p;
    return 0;
}
FN(shift) {
    const ash_params *const p = c->sh->par;
    int64_t n = 1;
    if (number(c, &n)) return 1;
    if (n < 0) return ash_i_err_line(c, "%s: shift count out of range", c->argv[1]);
    return n > p->n || set_params(c, p->v + n, p->n - (int)n);
}

ASH_TABLE(char) OPT[] = "allexport\0braceexpand\0errexit\0errtrace\0functrace\0hashall\0monitor\0noclobber\0noexec\0noglob\0notify\0nounset\0pipefail\0posix\0privileged\0verbose\0xtrace\0";
ASH_TABLE(char) OPT_CH[] = "aBeEThmCnfbu..pvx";
ASH_TABLE(uint16_t) OPT_BIT[] = {O_ALLEXPORT, 0xffff, O_ERREXIT, 0, 0, 0xffff, 0, O_NOCLOBBER, O_NOEXEC, O_NOGLOB, 0, O_NOUNSET, O_PIPEFAIL, 0, 0, O_VERBOSE, O_XTRACE}; /* 0: known, always off */
ASH_TABLE(char) SHOPT[] = "dotglob\0extglob\0failglob\0globstar\0inherit_errexit\0lastpipe\0nocaseglob\0nocasematch\0nullglob\0expand_aliases\0checkwinsize\0histappend\0autocd\0";
ASH_TABLE(uint16_t) SHOPT_BIT[] = {S_DOTGLOB, S_EXTGLOB, S_FAILGLOB, S_GLOBSTAR, S_INHERIT, S_LASTPIPE, S_NOCASEGLOB, S_NOCASEMATCH, S_NULLGLOB, S_ALIASES, 0, 0, S_AUTOCD};

static int opt_on(const ash_shell *sh, int k) { return OPT_BIT[k] == 0xffff || sh->opts & OPT_BIT[k]; }
static void show_opt(ash_call *c, const char *cmd, const char *name, int on, int plus) {
    if (!plus) ash_i_outf(c, "%-15s\t%s\n", name, on ? "on" : "off");
    else ash_i_outf(c, "%s%s %s\n", cmd, *cmd == 'h' ? on ? " -s" : " -u" : on ? " -o" : " +o", name);
}
int ash_i_option(ash_shell *sh, const char *name, int letter, int on) {
    const char *const p = letter ? strchr(OPT_CH, letter) : NULL;
    const int k = p && letter != '.' ? (int)(p - OPT_CH) : name ? ash_i_index(OPT, name, strlen(name)) : -1;
    if (k < 0) return -1;
    if (OPT_BIT[k] != 0xffff) sh->opts = on ? sh->opts | OPT_BIT[k] : sh->opts & ~OPT_BIT[k];
    return 0;
}
FN(set) {
    ash_shell *const sh = c->sh;
    int i, k;
    if (c->argc == 1) {
        size_t n, j;
        ash_item **const v = sorted(c, &sh->vars, &n);
        for (j = 0; j < n; j++) {
            if (v[j]->flags & (V_UNSET | V_DYN)) continue;
            ash_i_outs(c, v[j]->name);
            show_value(c, v[j], 0);
            ash_i_more(c);
        }
        return 0;
    }
    for (i = 1; i < c->argc && (c->argv[i][0] == '-' || c->argv[i][0] == '+'); i++) {
        const char *a = c->argv[i];
        const int on = *a++ == '-';
        if (!strcmp(a, "-help")) ash_i_opts(c, "", "");
        if (!*a || !strcmp(a, "-")) { /* set - x: these are arguments; set --: even when there are none */
            if (!*a && on) sh->opts &= ~(O_XTRACE | O_VERBOSE);
            i++;
            return *a || i < c->argc ? set_params(c, c->argv + i, c->argc - i) : 0;
        }
        for (; *a; a++) {
            c->bad = 2;
            if (*a == 'o' && i + 1 >= c->argc) {
                for (k = 0; k < (int)COUNT(OPT_BIT); k++) show_opt(c, "set", ash_i_nth(OPT, k), opt_on(sh, k), !on);
                return 0;
            }
            if (*a == 'o') {
                if (ash_i_option(sh, c->argv[++i], 0, on)) ash_i_fail(c, "%s: invalid option name", c->argv[i]);
            } else if (ash_i_option(sh, NULL, *a, on)) {
                ash_i_misuse(c, "invalid option -- '%c'", *a);
            }
        }
    }
    return i < c->argc ? set_params(c, c->argv + i, c->argc - i) : 0;
}
FN(shopt) {
    ash_shell *const sh = c->sh;
    const unsigned o = opts(c, "^(su)qpo");
    int i, k;
    for (k = 0; !c->argc && !(o & 3) && k < (int)COUNT(SHOPT_BIT); k++) show_opt(c, "hopt", ash_i_nth(SHOPT, k), sh->shopts & SHOPT_BIT[k], o & 8);
    for (i = 0; i < c->argc; i++) {
        const char *const s = c->argv[i];
        if ((k = ash_i_index(SHOPT, s, strlen(s))) < 0) {
            ash_i_err_line(c, "%s: invalid shell option name", s);
        } else if (o & 3) {
            sh->shopts = o & 1 ? sh->shopts | SHOPT_BIT[k] : sh->shopts & ~SHOPT_BIT[k];
        } else {
            const int on = sh->shopts & SHOPT_BIT[k];
            c->st |= !on;
            if (!(o & 4)) show_opt(c, "hopt", s, on, o & 8);
        }
    }
    return c->st;
}
FN(getopts) {
    ash_shell *const sh = c->sh;
    const char *spec, *s, *a, *name;
    char *const *v = c->argv + 3, o[2] = {0, 0};
    int n = c->argc - 3, st = 0, ch, quiet;
    int64_t at = 1;
    if (n < 0) c->bad = 2, ash_i_misuse(c, NULL);
    spec = c->argv[1], name = c->argv[2];
    if (!n) v = sh->par->v, n = sh->par->n;
    if ((s = ash_i_get(sh, "OPTIND")) == NULL || !ash_i_int(s, &at) || at < 1) at = 1;
    quiet = *spec == ':' || ((s = ash_i_get(sh, "OPTERR")) != NULL && !strcmp(s, "0"));
    if (at > n + 1) at = n + 1, sh->opt_at = 0;
    ash_i_unset(sh, "OPTARG");
    a = at <= n ? v[at - 1] : "";
    if (!sh->opt_at && (a[0] != '-' || !a[1] || !strcmp(a, "--"))) {
        at += a[0] == '-' && a[1];
        *o = '?', st = 1;
    } else {
        if (!sh->opt_at || (size_t)sh->opt_at >= strlen(a)) sh->opt_at = 1;
        *o = (char)(ch = a[sh->opt_at++]);
        s = ch == ':' ? NULL : strchr(spec, ch);
        if (s && s[1] == ':' && a[sh->opt_at]) {
            ash_i_set(sh, "OPTARG", a + sh->opt_at);
        } else if (s && s[1] == ':' && at < n) {
            ash_i_set(sh, "OPTARG", v[at++]);
        } else if (!s || s[1] == ':') {
            if (*spec == ':') ash_i_set(sh, "OPTARG", o);
            c->name = sh->arg0;
            if (!quiet) ash_i_err(c, s ? "option requires an argument -- %c" : "illegal option -- %c", ch);
            *o = s && *spec == ':' ? ':' : '?';
        }
        if ((s && s[1] == ':') || !a[sh->opt_at]) at++, sh->opt_at = 0;
    }
    ash_i_set_quiet(sh, "OPTIND", ash_i_xfmt(c, "%l", at), 0);
    return ash_i_set(sh, name, o) ? 1 : st;
}
FN(let) {
    int i;
    int64_t v = 0;
    if (c->argc < 2) return ash_i_err_line(c, "expression expected");
    for (i = 1; i < c->argc; i++)
        if (ash_i_arith(c->sh, c->argv[i], &v)) return 1;
    return !v;
}

/* ------------------------------------------------------------------ directories, mode */

FN(cd) {
    ash_shell *const sh = c->sh;
    const unsigned o = opts(c, "^(LP)");
    const char *to = c->argc ? c->argv[0] : ash_i_get(sh, "HOME"), *full = NULL;
    char *old;
    ash_buf *const b = ash_i_xbuf(c);
    int e = 0, say = 0;
    if (c->argc > 1) return ash_i_err_line(c, "too many arguments");
    if (!to) return ash_i_err_line(c, "HOME not set");
    if (c->argc && !strcmp(to, "-")) {
        if (!(to = ash_i_get(sh, "OLDPWD"))) return ash_i_err_line(c, "OLDPWD not set");
        say = 1;
    }
    if (!*to) return 0;
    if (c->argc && !say && !ash_i_is_abs(to) && *to != '.') full = on_path(c, ash_i_get(sh, "CDPATH"), to, 1), say = full != NULL;
    if (!full) full = to;
    if (o & 2) e = ash_i_realpath(sh, full, 0, b), full = ash_i_xstr(c, b);
    old = ash_i_xcopy(c, sh->cwd);
    if (!e) e = ash_i_chdir(sh, full);
    if (e) return ash_i_err_line(c, "%s: %e", to, e);
    if (say) ash_i_outf(c, "%s\n", sh->cwd);
    if (sh->interactive) ash_i_visit(sh);
    return ash_i_set_quiet(sh, "OLDPWD", old, V_EXPORT) | ash_i_set_quiet(sh, "PWD", sh->cwd, V_EXPORT) ? 1 : 0;
}
FN(pwd) {
    ash_buf *const b = ash_i_xbuf(c);
    if (opts(c, "(LP)") & 2) ash_i_realpath(c->sh, ".", 0, b);
    ash_i_outf(c, "%s\n", b->n ? b->p : c->sh->cwd);
    return 0;
}
FN(umask) {
    ash_shell *const sh = c->sh;
    const unsigned o = opts(c, "^S");
    unsigned m;
    int i;
    if (c->argc) {
        const char *const s = c->argv[0];
        if (ash_i_mode(s, ~sh->mask & 0777, 1, 0, &m) || m > 0777) return ash_i_err_line(c, "%s: %s", s, IS_DIGIT(*s) ? "octal number out of range" : "invalid symbolic mode");
        sh->mask = IS_DIGIT(*s) ? m : ~m & 0777;
        if (sh->fam->owner && !sh->sub) ash_i_umask((int)sh->mask), A_SET(&sh->fam->mask0, sh->mask);
        return 0;
    }
    ash_i_outs(c, o ? "" : "0");
    for (i = 0; i < 3; i++) {
        const unsigned p = sh->mask >> (6 - 3 * i);
        if (o) ash_i_outf(c, "%s%c=%s%s%s", i ? "," : "", "ugo"[i], p & 4 ? "" : "r", p & 2 ? "" : "w", p & 1 ? "" : "x");
        else ash_i_outc(c, '0' + (int)(p & 7));
    }
    ash_i_outc(c, '\n');
    return 0;
}

/* ------------------------------------------------------------------ read */

/* a moment more; 2: it is too late, -E_INTR: sh is stopped */
static int linger(ash_shell *sh, int64_t until) {
    if (until && ash_i_mono() >= until) return 2;
    return ash_i_sleep(sh, 2000000) || A_GET(&sh->fam->tty_please) ? -E_INTR : 0;
}
/* Bytes up to delim (-1: none) or `max` of them (0: no limit) into b, and not one more taken from f: whoever reads it
 * next, another program even, goes on right behind. raw: 1 leaves \\ as it is; more: `how` for ash_i_quiet, twice.
 * 1: found; 0: the end came first; 2: too late; -E_*. */
int ash_i_read_to(ash_shell *sh, ash_file *f, int delim, size_t max, int64_t until, int raw, ash_buf *b) {
    const size_t console = ASH_WIN && IS_TTY(f) ? 4 : 0; /* what a character may take there */
    char t[4096];
    int esc = 0, more = 1, r;
    while (more) {
        size_t want = sizeof t, i, got = 0;
        ptrdiff_t n;
        ash_os os;
        /* nothing else ends a wait for one key; but a line is seen being typed only when it is read */
        while ((raw > 1 || until) && (r = ash_i_ready(f)) < 1 && (!r || raw > 1))
            if ((r = linger(sh, until)) != 0) return r;
        if (console && raw > 5) want = console; /* what is behind it stays there, and Enter is not \r\n */
        else if (!ASH_WIN && IS_TTY(f) && (max || delim != '\n')) want = 1; /* what is behind it is there for a program, too */
        else if (max && max < want && !(console && until)) want = max | console;
        if (ash_i_is_pipe(f, &os)) {
            if (ash_i_os_peek(os, t, want, &got) || !got) got = 1, *t = (char)delim;
            for (want = 0; want < got && (uint8_t)t[want] != delim; want++) {
            }
            want += want < got;
        }
        sh->until = until, sh->quiet = raw > 1;
        n = ash_i_read(sh, f, t, want);
        sh->until = sh->quiet = 0;
        if (n <= 0) return n && (r = linger(sh, until)) ? r : (int)n;
        if (ash_i_spend(sh, (size_t)n + 256)) return -E_INTR; /* it may be one byte at a time */
        for (i = 0; more && i < (size_t)n; i++) {
            char ch = t[i];
            if (console && ch == '\r') { /* \r\n is what ends a line there, \r what the key says */
                if (raw < 6 || A_GET(&f->rest)) continue;
                ch = '\n';
            }
            if (!esc && (uint8_t)ch == delim) {
                more = 0;
                continue;
            }
            if (esc && ch == '\n') b->n--; /* a line that goes on */
            else ash_i_putc(b, ch);
            esc = !(raw & 1) && !esc && ch == '\\';
            if (max && !--max) more = 0;
        }
        if (ash_i_unread(f, t + i, (size_t)n - i)) return -E_NOMEM;
        if (b->err || b->n > sh->fam->max_expand) return b->err == E_NOMEM ? -E_NOMEM : -E_FBIG;
    }
    return 1;
}

#define ESC(p) (!raw && *(p) == '\\' && (p)[1])
#define WS(ch) (ash_i_splits(ifs, ch) > 1)
#define SEP(ch) ash_i_splits(ifs, ch)
FN(read) {
    ash_shell *const sh = c->sh;
    const char *ifs = ash_i_get(sh, "IFS");
    const unsigned o = opts(c, "^rsed:p:a:t:u:n:N:");
    const int raw = o & 1, n = c->argc;
    const char *const arr = c->oa[2], *const count = c->oa[6] ? c->oa[6] : c->oa[5];
    const int delim = c->oa[6] ? -1 : c->oa[0] ? (uint8_t)*c->oa[0] : '\n';
    int64_t max = 0, wait = 0, fd = 0;
    ash_buf *const b = ash_i_xbuf(c);
    char *s, *a, *e, **list = NULL;
    size_t k;
    ash_file *f;
    int i, r, how;
    if (c->oa[3] && !ash_i_duration(c->oa[3], &wait)) ash_i_fail(c, "%s: invalid timeout specification", c->oa[3]);
    if (count && (!ash_i_int(count, &max) || max < 0)) ash_i_fail(c, "%s: invalid number", count);
    if (c->oa[4] && (!ash_i_int(c->oa[4], &fd) || fd > 9)) fd = -1;
    for (i = 0; i < n; i++) is_name(c, c->argv[i]);
    if (arr) is_name(c, arr);
    if (fd < 0 || !(f = sh->fd[fd])) ash_i_fail(c, "%s: invalid file descriptor: %e", c->oa[4] ? c->oa[4] : "0", E_BADF);
    if (c->oa[3] && !wait) return ash_i_ready(f) < 1;
    if (wait) wait = ash_i_until(wait);
    how = !IS_TTY(f) ? 0 : (int)(o & 2) | (max || delim != '\n');
    if (ASH_WIN && how == 1) how = 0;
    for (r = 0; how && (r = -ash_i_quiet(f, how)) == -E_BUSY && !(r = linger(sh, wait));) { /* another `read` has the terminal, or the editor */
    }
    if (!r) { /* from here on nothing leaves without giving it back */
        if (c->oa[1] && IS_TTY(f) && sh->fd[2]) (void)ash_i_write(sh, sh->fd[2], c->oa[1], strlen(c->oa[1]));
        r = ash_i_read_to(sh, f, delim, (size_t)max, wait, raw | how << 1, b);
        if (how) (void)ash_i_quiet(f, r == -E_INTR ? -4 : 0);
    }
    if (r < 0 && r != -E_INTR) ash_i_fail(c, "read error: %l: %e", fd, -r);
    for (e = s = ash_i_xdup(c, ash_i_str(b), b->n), k = 0; k < b->n; k++) /* no NULs in variables */
        if (s[k]) *e++ = s[k];
    *e = 0;
    r = r == 1 ? 0 : r == 2 ? 142 : r ? 130 : 1;
    ifs = ifs ? ash_i_xcopy(c, ifs) : " \t\n"; /* a copy: IFS may be what is read */
    if (c->oa[6] || (!n && !arr)) { /* all of it, not split */
        for (a = e = s; *a; *e++ = *a++) a += ESC(a);
        *e = 0;
        for (i = 0; i < MAX(n, 1); i++)
            if (ash_i_set(sh, n ? c->argv[i] : "REPLY", i ? "" : s)) return 1;
        return r;
    }
    while (WS(*s)) s++;
    for (i = 0; arr ? *s != 0 : i < n; i++) {
        char *const start = s, *to = s, *end;
        while (*s && !SEP(*s)) s += ESC(s), *to++ = *s++; /* one word, its backslashes taken off */
        end = to;
        if (*s) {
            const int ws = WS(*s);
            char *next = s + 1;
            while (WS(*next)) next++;
            if (ws && SEP(*next)) /* blanks around a : belong to it */
                for (next++; WS(*next); next++) {
                }
            if (!arr && i == n - 1 && *next) /* the last one takes all that is left */
                for (next = s; *next;) {
                    const int esc = ESC(next);
                    next += esc;
                    *to++ = *next++;
                    if (esc || !WS(to[-1])) end = to;
                }
            s = next;
        }
        *end = 0;
        if (arr) ash_i_xgrow(c, &list, (size_t)i, sizeof *list), list[i] = start;
        else if (ash_i_set(sh, c->argv[i], start)) return 1;
    }
    return arr && ash_i_set_arr(sh, arr, list, (size_t)i) ? 1 : r;
}

/* ------------------------------------------------------------------ jobs and signals */

ASH_TABLE(char) SIG[] = "EXIT\0HUP\0INT\0QUIT\0TERM\0ERR\0USR1\0USR2\0PIPE\0KILL\0";

int ash_i_trap_no(const char *s) {
    int i;
    int64_t n;
    if (ash_i_int(s, &n)) {
        for (i = 0; i < T_COUNT && (n != ash_i_signo(i) || i == T_ERR); i++) {
        }
        return i < T_COUNT ? i : -1;
    }
    if (!strncmp(s, "SIG", 3)) s += 3;
    i = ash_i_index(SIG, s, strlen(s));
    return i < T_COUNT ? i : -1;
}
static int signal_of(const char *s) {
    int64_t n;
    const int t = ash_i_trap_no(s);
    if (t >= 0) return ash_i_signo(t);
    if (ash_i_int(s, &n)) return n < 0 || n > 64 ? -1 : (int)n;
    return !strcmp(s, "KILL") || !strcmp(s, "SIGKILL") ? 9 : -1;
}
static int list_signals(ash_call *c) {
    int i;
    for (i = T_HUP; i <= T_COUNT; i++)
        if (i != T_ERR) ash_i_outf(c, "%2d) SIG%s\n", i < T_COUNT ? ash_i_signo(i) : 9, ash_i_nth(SIG, i));
    return 0;
}
FN(trap) {
    ASH_TABLE(uint8_t) ORDER[] = {T_EXIT, T_HUP, T_INT, T_QUIT, T_USR1, T_USR2, T_PIPE, T_TERM, T_ERR};
    ash_shell *const sh = c->sh;
    const unsigned o = opts(c, "^-pl");
    const char *act = NULL;
    int i = 0, k;
    int64_t n;
    if (o & 2) return list_signals(c);
    if (o & 1 || !c->argc) {
        for (k = 0; k < T_COUNT; k++) {
            const int t = ORDER[k];
            int on = !c->argc;
            for (i = 0; i < c->argc; i++) on |= ash_i_trap_no(c->argv[i]) == t;
            if (!on || !sh->trap[t]) continue;
            ash_i_outs(c, "trap -- ");
            ash_i_quote(&c->out, sh->trap[t], '\'');
            ash_i_outf(c, t == T_EXIT || t == T_ERR ? " %s\n" : " SIG%s\n", ash_i_nth(SIG, t));
        }
        return 0;
    }
    if (c->argc > 1 && !(ash_i_int(c->argv[0], &n) && ash_i_trap_no(c->argv[0]) >= 0)) act = c->argv[i++]; /* trap 0 and trap INT take back */
    if (act && !strcmp(act, "-")) act = NULL;
    for (; i < c->argc; i++) {
        const int t = ash_i_trap_no(c->argv[i]);
        const int32_t bit = t < 0 ? 0 : (int32_t)1 << t;
        char *d = NULL;
        if (t < 0) {
            ash_i_err_line(c, "%s: invalid signal specification", c->argv[i]);
            continue;
        }
        if (act && !(d = ash_i_dup(act, strlen(act)))) ash_i_xoom(c);
        ash_i_free(sh->trap[t]);
        sh->trap[t] = d;
        if (!sh->top) continue;
        A_SET(&sh->fam->trapped, act && *act ? sh->fam->trapped | bit : sh->fam->trapped & ~bit);
        A_SET(&sh->fam->ignored, act && !*act ? A_GET(&sh->fam->ignored) | bit : A_GET(&sh->fam->ignored) & ~bit);
    }
    return c->st;
}

static ash_job *find_job(ash_call *c, const char *s, int64_t *n) { /* a pid, %n, %%; NULL: *n is the pid, or -1 when a message was given */
    ash_job *j;
    const int spec = *s == '%', last = spec && (!s[1] || s[1] == '%' || s[1] == '+');
    if (!last && !ash_i_int(s + spec, n)) {
        ash_i_err_line(c, spec ? "%s: no such job" : "%s: arguments must be process or job IDs", s);
        *n = -1;
        return NULL;
    }
    for (j = c->sh->jobs; j; j = j->next)
        if (last ? !j->next : (spec ? j->id : j->pid) == *n) return j;
    if (spec) ash_i_err_line(c, "%s: no such job", s), *n = -1;
    return NULL;
}
FN(wait) {
    ash_shell *const sh = c->sh;
    const unsigned o = opts(c, "^nf");
    int i, st = 0;
    ash_job *j, **at;
    int64_t n;
    while (o & 1) { /* any one */
        if (!sh->jobs) return 127;
        for (at = &sh->jobs; (j = *at) != NULL; at = &j->next) {
            if (!A_GET(&j->done)) continue;
            st = ash_i_wait_job(sh, j);
            *at = j->next;
            ash_i_job_unref(j);
            return st;
        }
        if (ash_i_sleep(sh, 1000000) || A_GET(&sh->fam->sig)) return 130;
    }
    while (!c->argc && (j = sh->jobs) != NULL) {
        st = ash_i_wait_job(sh, j);
        if (!A_GET(&j->done)) return st;
        sh->jobs = j->next;
        ash_i_job_unref(j);
        st = 0;
    }
    for (i = 0; i < c->argc; i++) {
        if ((j = find_job(c, c->argv[i], &n)) != NULL) st = ash_i_wait_job(sh, j);
        else if (st = 127, n >= 0) ash_i_err_line(c, "pid %l is not a child of this shell", n);
    }
    return st;
}
static void show_job(ash_call *c, ash_job *j, int last) {
    const int done = A_GET(&j->done);
    if (c->o) ash_i_outf(c, "%l\n", j->pid);
    else if (!done || c->sh->interactive) ash_i_outf(c, "[%d]%c  %-24s%l\n", j->id, last ? '+' : ' ', done ? "Done" : "Running", j->pid);
}
FN(jobs) {
    ash_shell *const sh = c->sh;
    ash_job *j;
    int i;
    opts(c, "p");
    for (j = sh->jobs; j; j = j->next) show_job(c, j, !j->next);
    for (i = 0; !sh->jobs && i < sh->above_n; i++) show_job(c, sh->above[i], i == sh->above_n - 1); /* $(jobs -p) */
    return 0;
}
FN(kill) {
    ash_shell *const sh = c->sh;
    const char *s = c->argc > 1 ? c->argv[1] : NULL;
    int i = 1, sig = 15, t;
    if (!s || !strcmp(s, "--help")) c->bad = 2, ash_i_misuse(c, NULL);
    if (!strcmp(s, "-l")) return list_signals(c);
    if (*s == '-' && s[1]) {
        i = 2, s++;
        if (!strcmp(s, "s") || !strcmp(s, "n")) s = c->argc > 2 ? c->argv[2] : "", i = 3;
        if (strcmp(s, "-") && (sig = signal_of(s)) < 0) return ash_i_err_line(c, "%s: invalid signal specification", s);
    }
    for (; i < c->argc; i++) {
        int64_t pid;
        ash_job *const j = find_job(c, c->argv[i], &pid);
        int e = 0;
        if (j) {
            pid = j->pid;
            if (A_GET(&j->done)) e = E_NOENT;
            else if (sig) ash_i_token_stop(sh->fam, j->tok, 128 + sig);
        } else if (pid == -1) {
            continue;
        } else if (pid == ash_i_getpid(0)) { /* this one: as if it had come from outside */
            for (t = T_HUP; t < T_COUNT && (ash_i_signo(t) != sig || t == T_ERR); t++) {
            }
            if (sig && t < T_COUNT) ash_i_signal(sh, t);
            else if (sig && sh->fam->owner) e = ash_i_kill_pid(pid, sig);
        } else {
            e = sh->fam->flags & ASH_RESTRICTED ? E_PERM : ash_i_kill_pid(pid, sig);
        }
        if (e == E_NOENT) ash_i_err_line(c, "(%l) - No such process", pid);
        else if (e) ash_i_err_line(c, "(%l) - %e", pid, e);
    }
    return c->st;
}
/* ------------------------------------------------------------------ which command is that */

static void show_alias(ash_call *c, const ash_item *a) {
    ash_i_outf(c, "alias %s=", a->name);
    ash_i_quote(&c->out, a->val, '\'');
    ash_i_outc(c, '\n');
    ash_i_more(c);
}
FN(alias) { /* and unalias */
    ash_shell *const sh = c->sh;
    const int un = c->name[0] == 'u';
    const unsigned o = opts(c, un ? "^a" : "^p");
    size_t n, k;
    int i;
    if (un && !o && !c->argc) c->bad = 2, ash_i_misuse(c, NULL);
    if (o || (!un && !c->argc)) {
        ash_item **const v = sorted(c, &sh->aliases, &n);
        for (k = 0; k < n; k++) un ? (void)ash_i_alias(sh, v[k]->name, NULL) : show_alias(c, v[k]);
        if (un) return 0;
    }
    for (i = 0; i < c->argc; i++) {
        char *const s = c->argv[i], *const v = un || !*s ? NULL : strchr(s + 1, '=');
        const ash_item *a;
        if (v) *v = 0;
        a = ash_i_find(&sh->aliases, s);
        if (v && s[strcspn(s, " \t\n/$`\"'\\|&;()<>")]) ash_i_err_line(c, "`%s': invalid alias name", s);
        else if (v ? ash_i_alias(sh, s, v + 1) : 0) ash_i_xoom(c);
        else if (!v && !a) ash_i_err_line(c, "%s: not found", s);
        else if (!v && !un) show_alias(c, a);
        else if (un) ash_i_alias(sh, s, NULL);
    }
    return c->st;
}
static int tell(ash_call *c, const char *s, int how) { /* how: 'v' command -v, 'V' command -V and type, 't' type -t, 'p' type -p, 'P' type -P */
    ASH_TABLE(char) WORDS[] = "if\0then\0else\0elif\0fi\0case\0esac\0for\0while\0until\0do\0done\0in\0function\0time\0{\0}\0!\0[[\0]]\0";
    ash_shell *const sh = c->sh;
    const ash_item *const f = ash_i_find(&sh->fns, s), *const a = sh->shopts & S_ALIASES ? ash_i_find(&sh->aliases, s) : NULL;
    const int word = ash_i_index(WORDS, s, strlen(s)) >= 0, bi = ash_i_builtin(s) != NULL || ash_i_host_builtin(sh, s) != NULL;
    ash_buf *const p = ash_i_xbuf(c);
    if (a && how != 'P') {
        if (how == 'v') show_alias(c, a);
        else if (how == 't') ash_i_outs(c, "alias\n");
        else if (how == 'V') ash_i_outf(c, "%s is aliased to `%s'\n", s, a->val);
        return 0;
    }
    if (how != 'P' && (word || f || bi)) {
        if (how == 'v') ash_i_outf(c, "%s\n", s);
        else if (how == 't') ash_i_outs(c, word ? "keyword\n" : f ? "function\n" : "builtin\n");
        else if (how == 'V') ash_i_outf(c, word ? "%s is a shell keyword\n" : f ? "%s is a function\n" : "%s is a shell builtin\n", s);
        if (how == 'V' && f && !word) show_fn(c, f, 0, 0);
        return 0;
    }
    if (!ash_i_which(sh, s, p)) {
        if (how == 'V') ash_i_outf(c, "%s is ", s);
        ash_i_outf(c, "%s\n", how == 't' ? "file" : ash_i_str(p));
        return 0;
    }
    if (how == 'V') ash_i_err_line(c, "%s: not found", s);
    return 1;
}
FN(command) { /* and type */
    const int type = c->name[0] == 't';
    const unsigned o = opts(c, type ? "^(tpP)af" : "^(vV)p");
    const int how = type ? o & 7 ? "tp.P"[(o & 7) - 1] : 'V' : o & 1 ? 'v' : 'V';
    int i, all = 0, any = !c->argc;
    if (!type && !(o & 3)) return c->argc ? ash_i_command(c->sh, c->argc, c->argv, 1) : 0;
    for (i = 0; i < c->argc; i++) tell(c, c->argv[i], how) ? (all = 1) : (any = 1);
    return type ? all : !any;
}
FN(builtin) {
    const ash_bi *b;
    ash_i_opts(c, "^", "");
    if (!c->argc) return 0;
    if (!(b = ash_i_builtin(c->argv[0]))) return ash_i_err_line(c, "%s: not a shell builtin", c->argv[0]);
    return ash_i_call(c->sh, b, c->argc, c->argv);
}
/* ------------------------------------------------------------------ echo, printf */

FN(echo) {
    int i = 1, nl = 1, esc = 0;
    for (; i < c->argc && c->argv[i][0] == '-' && c->argv[i][1]; i++) {
        const char *a = c->argv[i] + 1;
        if (a[strspn(a, "neE")]) break;
        for (; *a; a++) *a == 'n' ? (nl = 0) : (esc = *a == 'e');
    }
    for (; i < c->argc; i++) {
        if (!esc) ash_i_outs(c, c->argv[i]);
        else if (ash_i_ansi(&c->out, c->argv[i], strlen(c->argv[i]), 'e')) return 0;
        if (i + 1 < c->argc) ash_i_outc(c, ' ');
        ash_i_more(c);
    }
    if (nl) ash_i_outc(c, '\n');
    return 0;
}

int ash_i_to_num(const char *s, int64_t *v) {
    uint64_t r = 0;
    unsigned base = 10, d;
    int neg = 0, any = 0, over = 0;
    *v = 0;
    if (*s == '\'' || *s == '"') {
        uint32_t cp = 0;
        ash_i_utf8(s + 1, strlen(s + 1), &cp);
        *v = cp;
        return 0;
    }
    while (IS_SPACE(*s)) s++;
    if (*s == '-' || *s == '+') neg = *s++ == '-';
    if (*s == '0') {
        base = 8, any = 1;
        if ((s[1] | 32) == 'x') base = 16, s += 2;
    }
    for (;; s++, any = 1) {
        d = ash_i_digit(*s);
        if (d >= base) break;
        over |= r > (UINT64_MAX - d) / base;
        r = r * base + d;
    }
    if (over) r = UINT64_MAX;
    *v = neg ? (int64_t)(0 - r) : (int64_t)r;
    return !any || *s ? 1 : over ? 2 : 0;
}

ASH_TABLE(char) FLAGS[] = "-0+ #";
int ash_i_printf_flag(int c) {
    const char *const p = c ? strchr(FLAGS, c) : NULL;
    return p ? 1 << (p - FLAGS) : 0;
}
void ash_i_padded(ash_buf *o, const char *s, size_t n, int64_t width, int how, size_t sign) {
    int64_t pad = width - (int64_t)n;
    if ((how & (P_LEFT | P_ZERO)) == P_ZERO) {
        ash_i_put(o, s, sign);
        s += sign, n -= sign;
    }
    for (; !(how & P_LEFT) && pad > 0; pad--) ash_i_putc(o, how & P_ZERO ? '0' : ' ');
    ash_i_put(o, s, n);
    for (; pad > 0; pad--) ash_i_putc(o, ' ');
}
void ash_i_whole(ash_buf *o, ash_buf *t, int conv, uint64_t u, int down, int how, int64_t width, int64_t prec) {
    const unsigned base = conv == 'o' ? 8 : (conv | 32) == 'x' ? 16 : 10;
    char d[24];
    size_t k = sizeof d, sign;
    t->n = 0;
    if (conv == 'd' || conv == 'i') ash_i_puts(t, down ? "-" : how & P_PLUS ? "+" : how & P_SPACE ? " " : "");
    else if (how & P_ALT && base == 16 && u) ash_i_putc(t, '0'), ash_i_putc(t, conv);
    sign = t->n;
    for (; u || (k == sizeof d && prec); u /= base) d[--k] = (conv == 'X' ? "0123456789ABCDEF" : "0123456789abcdef")[u % base];
    if (how & P_ALT && base == 8 && (k == sizeof d || d[k] != '0')) d[--k] = '0';
    for (; prec > (int64_t)(sizeof d - k); prec--) ash_i_putc(t, '0');
    ash_i_put(t, d + k, sizeof d - k);
    ash_i_padded(o, ash_i_str(t), t->n, width, how, sign);
}
void ash_i_percent(ash_buf *b, int conv, int how, int64_t width, int64_t prec) {
    int k;
    b->n = 0;
    ash_i_putc(b, '%');
    for (k = 0; k < 5; k++)
        if (how >> k & 1) ash_i_putc(b, FLAGS[k]);
    if (width) ash_i_puti(b, width);
    if (prec >= 0) ash_i_fmt(b, ".%l", prec);
    ash_i_putc(b, conv);
}
static const char *next_arg(ash_call *c) { return c->at < c->argc ? c->argv[c->at++] : (c->at++, (char *)NULL); }
static int64_t field(ash_call *c, const char **f) { /* a width, a precision */
    int64_t v = 0;
    if (**f == '*') {
        const char *const s = next_arg(c);
        ++*f;
        if (s && ash_i_to_num(s, &v) == 1) c->st = 1;
    } else {
        for (; IS_DIGIT(**f); ++*f) v = v < 1000000 ? v * 10 + **f - '0' : v;
    }
    return v > 1 << 20 ? 1 << 20 : v < -(1 << 20) ? -(1 << 20) : v;
}
/* one pass over the format, taking arguments from c->at on. 1: \c, or a bad format */
static int format(ash_call *c, ash_buf *o, const char *f, ash_buf *b) {
    while (*f) {
        const char *s, *const start = f;
        int how = 0, bad;
        int64_t width, prec = -1, v = 0;
        size_t n, k;
        if (*f != '%' || *++f == '%') {
            for (n = *f == '%'; f[n] && f[n] != '%'; n++) n += f[n] == '\\' && f[n + 1];
            if (ash_i_ansi(o, f, n, 'p')) return 1;
            f += n;
            continue;
        }
        for (; (k = (size_t)ash_i_printf_flag(*f)) != 0; f++) how |= (int)k;
        width = field(c, &f);
        if (width < 0) how |= P_LEFT, width = -width;
        if (*f == '.') f++, prec = field(c, &f);
        f += strspn(f, "lhjztL");
        b->n = 0;
        switch (*f) {
            case 's': case 'b': case 'q': case 'c':
                s = next_arg(c);
                if (!s) s = "";
                bad = 0, n = strlen(s);
                if (*f == 'c') n = n > 0;
                if (*f == 'q') ash_i_quote(b, s, '\\');
                if (*f == 'b') bad = ash_i_ansi(b, s, n, 'b');
                if (*f == 'q' || *f == 'b') s = ash_i_xstr(c, b), n = b->n;
                ash_i_padded(o, s, prec >= 0 && (size_t)prec < n ? (size_t)prec : n, width, how & P_LEFT, 0);
                if (bad) return 1;
                break;
            case 'd': case 'i': case 'o': case 'u': case 'x': case 'X': {
                const int neg = *f == 'd' || *f == 'i';
                s = next_arg(c);
                bad = s && *s ? ash_i_to_num(s, &v) : 0;
                if (bad == 2) v = !neg ? -1 : *s == '-' ? INT64_MIN : INT64_MAX;
                if (bad) {
                    if (bad == 2) ash_i_warn(c->sh, "printf: warning: %s: Numerical result out of range", s);
                    else ash_i_err_line(c, *s != '0' ? "%s: invalid number" : s[1] == 'x' ? "%s: invalid hex number" : "%s: invalid octal number", s);
                }
                ash_i_whole(o, b, *f, neg && v < 0 ? 0 - (uint64_t)v : (uint64_t)v, v < 0, prec < 0 ? how : how & ~P_ZERO, width, prec);
                ash_i_xstr(c, b);
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
                ash_i_percent(b, *f, how, width, prec);
                s = next_arg(c);
                if (ash_i_double(o, ash_i_xstr(c, b), s ? s : "0")) ash_i_err_line(c, "%s: invalid number", s);
                break;
            default:
                if (*f) ash_i_err_line(c, "`%c': invalid format character", *f);
                else ash_i_err_line(c, "`%s': missing format character", start);
                return 1;
        }
        f++;
        if (o->err || o->n > c->sh->fam->max_expand) ash_i_fail(c, "%e", E_FBIG);
        if (o == &c->out) ash_i_more(c);
    }
    return 0;
}
FN(printf) {
    ash_buf *const b = ash_i_xbuf(c), *const t = ash_i_xbuf(c);
    const char *var;
    c->bad = 2;
    ash_i_opts(c, "^v:", "");
    var = c->oa[0];
    if (!c->argc) ash_i_misuse(c, NULL);
    if (var) is_name(c, var);
    c->bad = 1, c->at = 1;
    do {
        c->utc = c->at;
        if (format(c, var ? b : &c->out, c->argv[0], t)) break;
        if (!var) ash_i_more(c);
    } while (c->at < c->argc && c->at > c->utc);
    (void)ash_i_spend(c->sh, b->n);
    return var && ash_i_set(c->sh, var, ash_i_xstr(c, b)) ? 1 : c->st;
}

/* ------------------------------------------------------------------ test */

int ash_i_test1(ash_shell *sh, int op, const char *s) {
    ASH_TABLE(char) TYPE[] = "fdpbch", *t;
    ash_stat st;
    int64_t n;
    switch (op) {
        case 'n': return *s != 0;
        case 'z': return !*s;
        case 'v': {
            const char *const b = strchr(s, '[');
            const size_t len = strlen(s);
            const ash_item *it;
            char *d;
            if (IS_DIGIT(*s)) return ash_i_int(s, &n) && n <= sh->par->n;
            if (!b) return ash_i_get(sh, s) != NULL;
            if (s[len - 1] != ']' || !b[2] || !(d = ash_i_keep(sh, s))) return 0;
            d[b - s] = d[len - 1] = 0;
            it = ash_i_var(sh, d);
            if ((b[1] == '@' || b[1] == '*') && !b[3]) return it && it->arr_n;
            return it && !ash_i_arith(sh, d + (b - s) + 1, &n) && ash_i_elem(it, n);
        }
        case 'o': return (op = ash_i_index(OPT, s, strlen(s))) >= 0 && opt_on(sh, op);
        case 't': return ash_i_int(s, &n) && n >= 0 && n < ASH_NFD && sh->fd[n] && IS_TTY(sh->fd[n]);
        case 'r': return ash_i_access(sh, s, 4);
        case 'w': return ash_i_access(sh, s, 2);
        case 'x': return ash_i_access(sh, s, 1);
        default: break;
    }
    if (!*s || ash_i_stat(sh, s, op != 'L' && op != 'h', &st)) return 0;
    if ((t = strchr(TYPE, op)) != NULL) return st.type == (op == 'h' ? 'l' : op);
    switch (op) {
        case 'L': return st.type == 'l';
        case 'S': return st.type == 's';
        case 's': return st.size > 0 || st.type == 'd';
        case 'u': return st.mode >> 11 & 1;
        case 'g': return st.mode >> 10 & 1;
        case 'k': return st.mode >> 9 & 1;
        case 'O': return ASH_WIN || st.uid == (uint64_t)ash_i_getpid(2);
        case 'G': return ASH_WIN || st.gid == (uint64_t)ash_i_getpid(3);
        case 'N': return st.mtime > st.atime;
        default: return 1; /* -e, -a */
    }
}

static int op2(const char *op) {
    ASH_TABLE(char) OPS[] = "=\0==\0!=\0<\0>\0-eq\0-ne\0-lt\0-le\0-gt\0-ge\0-nt\0-ot\0-ef\0";
    return ash_i_index(OPS, op, strlen(op));
}
/* *err: 1 a is no number, 2 b is none, 3 no such operator */
int ash_i_test2(ash_shell *sh, const char *op, const char *a, const char *b, int *err) {
    const int k = op2(op);
    int64_t x, y;
    ash_stat s, t;
    if (k < 0) return *err = 3, 0;
    if (k < 5) {
        const int r = strcmp(a, b);
        return k < 2 ? !r : k == 2 ? r != 0 : k == 3 ? r < 0 : r > 0;
    }
    if (k < 11) {
        if (!ash_i_int(a, &x)) return *err = 1, 0;
        if (!ash_i_int(b, &y)) return *err = 2, 0;
        return k == 5 ? x == y : k == 6 ? x != y : k == 7 ? x < y : k == 8 ? x <= y : k == 9 ? x > y : x >= y;
    }
    s.mtime = t.mtime = INT64_MIN, s.ino = 0, t.ino = 1; /* what is not there is the oldest */
    x = ash_i_stat(sh, a, 1, &s), y = ash_i_stat(sh, b, 1, &t);
    return k == 11 ? !x && s.mtime > t.mtime : k == 12 ? !y && s.mtime < t.mtime : !x && !y && s.dev == t.dev && s.ino == t.ino;
}

static int is_op1(const char *s) { return s[0] == '-' && s[1] && !s[2] && strchr("abcdefghknoprstuvwxzLNOGS", s[1]); }
static int is(const ash_call *c, int i, const char *w) { return i < c->argc && !strcmp(c->argv[i], w); }
static int two(ash_call *c, char **v) {
    int err = 0;
    const int r = ash_i_test2(c->sh, v[1], v[0], v[2], &err);
    if (err) ash_i_fail(c, "%s: integer expression expected", v[err == 1 ? 0 : 2]);
    return r;
}
static int any_of(ash_call *c, int level);
static int one_of(ash_call *c) {
    char **const v = c->argv + c->at;
    const int left = c->argc - c->at;
    int r;
    if (left <= 0 || c->utc > 200) ash_i_fail(c, "argument expected");
    c->at++;
    if (left >= 3 && op2(v[1]) >= 0) return c->at += 2, two(c, v);
    if (!strcmp(v[0], "!") && left > 1) return !any_of(c, 2);
    if (!strcmp(v[0], "(") && left > 1) {
        r = any_of(c, 0);
        if (!is(c, c->at++, ")")) ash_i_fail(c, "`)' expected");
        return r;
    }
    if (left >= 2 && is_op1(v[0])) return c->at++, ash_i_test1(c->sh, v[0][1], v[1]);
    return *v[0] != 0;
}
static int any_of(ash_call *c, int level) { /* 0: -o, 1: -a, 2: one of them; true or false */
    int r;
    if (level > 1) {
        c->utc++; /* how deep */
        r = one_of(c);
        c->utc--;
        return r;
    }
    for (r = any_of(c, level + 1); is(c, c->at, level ? "-a" : "-o");) {
        c->at++;
        level ? (r &= any_of(c, 2)) : (r |= any_of(c, 1));
    }
    return r;
}
static int evaluate(ash_call *c, int n, char **v) { /* POSIX: what up to four words mean is fixed */
    int r;
    if (n < 2) return n && *v[0];
    if (n == 3 && op2(v[1]) >= 0) return two(c, v);
    if (n == 3 && v[1][0] == '-' && v[1][1] == 'a' && !v[1][2]) return *v[0] && *v[2];
    if (n == 3 && v[1][0] == '-' && v[1][1] == 'o' && !v[1][2]) return *v[0] || *v[2];
    if (n < 5 && !strcmp(v[0], "!")) return !evaluate(c, n - 1, v + 1);
    if ((n == 3 || n == 4) && !strcmp(v[0], "(") && !strcmp(v[n - 1], ")")) return evaluate(c, n - 2, v + 1);
    if (n == 2 && !is_op1(v[0])) ash_i_fail(c, "%s: unary operator expected", v[0]);
    if (n == 2) return ash_i_test1(c->sh, v[0][1], v[1]);
    if (n == 3) ash_i_fail(c, "%s: binary operator expected", v[1]);
    c->argv = v, c->argc = n;
    r = any_of(c, 0);
    if (c->at < n) ash_i_fail(c, "too many arguments");
    return r;
}
FN(test) {
    c->bad = 2;
    if (c->name[0] == '[' && !is(c, --c->argc, "]") && (c->argc < 1 || strcmp(c->argv[c->argc], "]"))) ash_i_fail(c, "missing `]'");
    return !evaluate(c, c->argc - 1, c->argv + 1);
}

/* ------------------------------------------------------------------ the list of all of them */

#ifdef ASH_NO_PACK
#define PACK(X)
#define PACK_B(X)
#define PACK_C(X)
#define PACK_Z(X)
#else
#define PACK_B(X) X(blake3sum, "blake3sum", blake3sum, B_FILES, "[-c] \1")
#define PACK_C(X) X(crc32, "crc32", crc32, B_FILES, "\1")
#define PACK(X) X(gunzip, "gunzip", gzip, B_FILES, "[-cfkqtv] \1") X(gzip, "gzip", gzip, B_FILES, "[-cdfklqtv1..9] \1")
#define PACK_Z(X) \
    X(zcat, "zcat", gzip, B_FILES, "\1") X(zstd, "zstd", zstd, B_FILES, "[-cdfkqtv1..19] [-o FILE] \1") X(zstdcat, "zstdcat", zstd, B_FILES, "\1")
#endif
/* by name, as strcmp has them: what is it called, the function, B_*, the usage */
#define LIST(X) \
    X(dot, ".", source, B_STATE | B_SPAWN | B_SPECIAL, "FILE \2") \
    X(colon, ":", true, B_SPECIAL, "") \
    X(bracket, "[", test, 0, "EXPRESSION ]") \
    X(alias, "alias", alias, B_STATE, "\4") \
    X(awk, "awk", awk, B_FILES | B_SPAWN, "[-F FS] [-v NAME=VALUE]... [-f FILE | PROGRAM] \1") \
    X(basename, "basename", basename, 0, "NAME [SUFFIX] | [-az] [-s SUFFIX] NAME...") \
    PACK_B(X) \
    X(break, "break", break, B_STATE | B_SPECIAL, "[N]") \
    X(builtin, "builtin", builtin, B_STATE, "[COMMAND \2]") \
    X(cat, "cat", cat, B_FILES, "[-nbsETA] \1") \
    X(cd, "cd", cd, B_STATE, "[-L|-P] [DIR|-]") \
    X(chmod, "chmod", chmod, B_WRITES, "[-R] MODE FILE...") \
    X(clear, "clear", clear, 0, "[-x]") \
    X(cmp, "cmp", cmp, B_FILES, "[-s] FILE1 [FILE2]") \
    X(command, "command", command, B_STATE | B_SPAWN, "[-pVv] NAME \2") \
    X(continue, "continue", break, B_STATE | B_SPECIAL, "[N]") \
    X(cp, "cp", cp, B_WRITES, "[-rRfpaTnuvdPL] SOURCE... DEST | -t DIR SOURCE...") \
    PACK_C(X) \
    X(cut, "cut", cut, B_FILES, "-b LIST | -c LIST | -f LIST [-d C] [-s] [--output-delimiter=S] [--complement] \1") \
    X(date, "date", date, 0, "[-uR] [-d TIME|@SECONDS] [-r FILE] [-I[date|hours|minutes|seconds|ns]] [+FORMAT]") \
    X(declare, "declare", declare, B_STATE | B_DECL, "[-aFfgirx] [-p] \4") \
    X(diff, "diff", diff, B_FILES, "[-uqrsN] [-U N] [-x GLOB] [--color[=WHEN]] FILE1 FILE2") \
    X(dirname, "dirname", dirname, 0, "[-z] NAME...") \
    X(du, "du", du, B_FILES, "[-shbkac] [-d N] \1") \
    X(echo, "echo", echo, 0, "[-neE] [TEXT]...") \
    X(env, "env", env, B_SPAWN, "[-i0] [-u NAME] [-C DIR] [NAME=VALUE]... [COMMAND \2]") \
    X(eval, "eval", eval, B_STATE | B_SPAWN | B_SPECIAL, "[TEXT]...") \
    X(exec, "exec", exec, B_STATE | B_SPAWN | B_SPECIAL, "[COMMAND \2]") \
    X(exit, "exit", return, B_STATE | B_SPECIAL, "[N]") \
    X(export, "export", declare, B_STATE | B_SPECIAL | B_DECL, "[-n] \4 | -p") \
    X(expr, "expr", expr, 0, "EXPRESSION") \
    X(false, "false", false, 0, "") \
    X(find, "find", find, B_FILES | B_SPAWN, "[PATH]... [-maxdepth N] [-mindepth N] [EXPRESSION]") \
    X(getopts, "getopts", getopts, B_STATE, "OPTIONS NAME \2") \
    X(grep, "grep", grep, B_FILES, "[-EFivnclqorRHhwxsLza] [-A N] [-B N] [-C N] [-m N] [-e PATTERN] [-f FILE] [--include=GLOB] [--exclude=GLOB] [--exclude-dir=GLOB] [--color[=WHEN]] PATTERN \1") \
    PACK(X) \
    X(hash, "hash", true, 0, "[-r]") \
    X(head, "head", head, B_FILES, "[-n [-]N] [-c [-]N] [-qv] \1") \
    X(help, "help", help, 0, "\3") \
    X(history, "history", history, B_STATE, "[-c] [N]") \
    X(jobs, "jobs", jobs, B_STATE, "[-p]") \
    X(jq, "jq", jq, B_FILES, "[-cCMejnrRsS] [--tab] [--arg NAME TEXT] [--argjson NAME JSON] [-f FILE | FILTER] \1") \
    X(kill, "kill", kill, B_STATE, "[-s SIGNAL | -SIGNAL] PID|%JOB... | -l") \
    X(let, "let", let, B_STATE, "EXPRESSION...") \
    X(ln, "ln", ln, B_WRITES, "[-sfnTv] TARGET... LINK") \
    X(local, "local", declare, B_STATE | B_DECL, "[-airx] \4") \
    X(ls, "ls", ls, B_FILES, "[-aAl1RSthrdFnpG] [--color[=WHEN]] \1") \
    X(mkdir, "mkdir", mkdir, B_WRITES, "[-pv] [-m MODE] DIR...") \
    X(mktemp, "mktemp", mktemp, B_WRITES, "[-dqut] [-p DIR] [--suffix=S] [TEMPLATE]") \
    X(mv, "mv", mv, B_WRITES, "[-fnTuv] SOURCE... DEST | -t DIR SOURCE...") \
    X(nproc, "nproc", nproc, 0, "") \
    X(printf, "printf", printf, 0, "[-v NAME] FORMAT \2") \
    X(pwd, "pwd", pwd, 0, "[-LP]") \
    X(read, "read", read, B_STATE, "[-rs] [-a ARRAY] [-d DELIM] [-n N] [-N N] [-p PROMPT] [-t SECONDS] [-u FD] \3") \
    X(readlink, "readlink", readlink, B_FILES, "[-fenmz] FILE...") \
    X(readonly, "readonly", declare, B_STATE | B_SPECIAL | B_DECL, "\4 | -p") \
    X(realpath, "realpath", realpath, B_FILES, "[-emsqz] FILE...") \
    X(return, "return", return, B_STATE | B_SPECIAL, "[N]") \
    X(rg, "rg", rg, B_FILES, "[-acFHIilLnNopqsSuvwx0.] [-A N] [-B N] [-C N] [-m N] [-d N] [-g GLOB] [-t TYPE] [-T TYPE] [-e PATTERN] [-f FILE] [--files] [--json] [--color WHEN] PATTERN [PATH]...") \
    X(rm, "rm", rm, B_WRITES, "[-rRfdv] FILE...") \
    X(rmdir, "rmdir", rmdir, B_WRITES, "[-pv] DIR...") \
    X(sed, "sed", sed, B_FILES, "[-nEirsz] [-e SCRIPT] [-f FILE] [SCRIPT] \1") \
    X(seq, "seq", seq, 0, "[-w] [-s SEPARATOR] [FIRST [STEP]] LAST") \
    X(set, "set", set, B_STATE | B_SPECIAL, "[-aefnuvxC] [-o NAME] [--] \2") \
    X(sha256sum, "sha256sum", sha256sum, B_FILES, "[-bct] [--tag] [--quiet] [--status] [--strict] [-w] \1") \
    X(shift, "shift", shift, B_STATE | B_SPECIAL, "[N]") \
    X(shopt, "shopt", shopt, B_STATE, "[-pqsu] \3") \
    X(sleep, "sleep", sleep, 0, "NUMBER[smhd]...") \
    X(sort, "sort", sort, B_FILES, "[-bcfhnrRsuVz] [-k KEY] [-t C] [-o FILE] \1") \
    X(source, "source", source, B_STATE | B_SPAWN | B_SPECIAL, "FILE \2") \
    X(stat, "stat", stat, B_FILES, "[-L] [-c FORMAT] [--printf=FORMAT] FILE...") \
    X(tail, "tail", tail, B_FILES, "[-n [+]N] [-c [+]N] [-fqv] \1") \
    X(tar, "tar", tar, B_FILES, "-c|-x|-t [-f ARCHIVE] [-C DIR] [-vzakmpO] [--zstd] [--strip-components=N] [--exclude=GLOB] [--mtime=@SECONDS] [NAME]...") \
    X(tee, "tee", tee, B_FILES, "[-a] \1") \
    X(test, "test", test, 0, "EXPRESSION") \
    X(timeout, "timeout", timeout, B_SPAWN, "[-s SIGNAL] [-k TIME] TIME COMMAND \2") \
    X(touch, "touch", touch, B_WRITES, "[-acm] [-d TIME] [-r FILE] [-t STAMP] FILE...") \
    X(tr, "tr", tr, 0, "[-cCdst] SET1 [SET2]") \
    X(trap, "trap", trap, B_STATE | B_SPECIAL, "[ACTION] [SIGNAL]... | -p | -l") \
    X(true, "true", true, 0, "") \
    X(type, "type", command, B_STATE, "[-afptP] NAME...") \
    X(typeset, "typeset", declare, B_STATE | B_DECL, "[-aFfgirx] [-p] \4") \
    X(umask, "umask", umask, B_STATE, "[-S] [MODE]") \
    X(unalias, "unalias", alias, B_STATE, "[-a] \3") \
    X(uname, "uname", uname, 0, "[-asnrvmo]") \
    X(uniq, "uniq", uniq, B_FILES, "[-cdiuz] [INPUT [OUTPUT]]") \
    X(unset, "unset", unset, B_STATE | B_SPECIAL, "[-fv] \3") \
    X(unzip, "unzip", unzip, B_FILES, "[-lnopjq] [-d DIR] ARCHIVE [MEMBER]...") \
    PACK_ZSTD(X) \
    X(wait, "wait", wait, B_STATE, "[-n] [PID|%JOB]...") \
    X(wc, "wc", wc, B_FILES, "[-clmw] \1") \
    X(which, "which", which, 0, "[-a] NAME...") \
    X(xargs, "xargs", xargs, B_SPAWN, "[-0rt] [-n N] [-I TEXT] [-P N] [-d C] [-L N] [COMMAND \2]") \
    X(yes, "yes", yes, 0, "[TEXT]...") \
    X(z, "z", z, B_STATE | B_FILES, "[-l] [WORD]... | -c") \
    PACK_Z(X)
#ifdef ASH_NO_PACK
#define PACK_ZSTD(X)
#else
#define PACK_ZSTD(X) X(unzstd, "unzstd", zstd, B_FILES, "[-cfkqt] [-o FILE] \1")
#endif

/* no pointers in here: nothing of it has to be put right when the program starts */
static const struct names {
#define X(id, name, fn, flags, usage) char id##_[sizeof name];
    LIST(X)
#undef X
} NAMES = {
#define X(id, name, fn, flags, usage) name,
    LIST(X)
#undef X
};
ASH_TABLE(char) USAGE[] =
#define X(id, name, fn, flags, usage) usage "\0"
    LIST(X)
#undef X
    ;
static const ash_bi TABLE[] = {
#define X(id, name, fn, flags, usage) {(uint16_t)offsetof(struct names, id##_), flags},
    LIST(X)
#undef X
};
enum {
#define X(id, name, fn, flags, usage) I_##id,
    LIST(X)
#undef X
    I_COUNT
};
int ash_i_bi_run(const ash_bi *b, ash_call *c) {
    switch (b - TABLE) {
#define X(id, name, fn, flags, usage) case I_##id: return ash_i_bi_##fn##_(c);
        LIST(X)
#undef X
        default: return 127;
    }
}
const char *ash_i_bi_name(const ash_bi *b) { return (const char *)&NAMES + b->name; }
const ash_bi *ash_i_builtin(const char *name) {
    size_t lo = 0, hi = I_COUNT;
    while (lo < hi) {
        const size_t m = (lo + hi) / 2;
        const int r = strcmp(ash_i_bi_name(&TABLE[m]), name);
        if (!r) return &TABLE[m];
        if (r < 0) lo = m + 1;
        else hi = m;
    }
    return NULL;
}
const ash_bi *ash_i_builtin_at(size_t i) { return i < I_COUNT ? &TABLE[i] : NULL; }
static void usage(ash_call *c, int i) { /* 1 to 4: what most of them end with */
    const char *s = ash_i_nth(USAGE, i);
    ash_i_outf(c, "%s ", ash_i_bi_name(&TABLE[i]));
    for (; *s; s++)
        if (*s < 5) ash_i_outs(c, ash_i_nth("[FILE]...\0[ARG]...\0[NAME]...\0[NAME[=VALUE]]...\0", *s - 1));
        else ash_i_outc(c, *s);
    ash_i_outc(c, '\n');
}
void ash_i_usage(ash_call *c) {
    ash_i_outs(c, "Usage: ");
    usage(c, (int)(ash_i_builtin(c->name) - TABLE));
}
FN(help) {
    int i, k;
    ash_i_opts(c, "", "");
    if (!c->argc) ash_i_outf(c, "acuens-sh %s: these commands are built in; `help name` or `name --help` for one.\n", ASH_VERSION);
    for (k = 0; k < I_COUNT; k++) {
        const char *const name = ash_i_bi_name(&TABLE[k]);
        for (i = 0; i < c->argc && strcmp(c->argv[i], name); i++) {
        }
        if (!c->argc || i < c->argc) usage(c, k);
    }
    return 0;
}
