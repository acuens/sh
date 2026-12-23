/*
 * test_sh.c - the library from the inside: the API, limits, hostile input, cancelling, restricted
 * shells, arguments of other programs, many shells at once, and every single allocation failing.
 * Built with -DASH_TRACK_ALLOC, which counts allocations and lets the nth one fail.
 *   test_sh [PART]   everything, or one part of it, in a directory it makes below the current one and removes again
 *   test_sh --argv   prints its other arguments in hexadecimal, one a line (what the test itself runs)
 */
#include "ash_internal.h"

#include <stdio.h>
#include <stdlib.h>
#if ASH_WIN
#include <windows.h>

#include <shellapi.h>
#else
#include <unistd.h>
#endif

static int g_checks, g_bad;
static const char *g_part = "";
static const char *g_self;

static int check_(int ok, int line, const char *what) {
    g_checks++;
    if (ok) return 1;
    if (g_bad++ < 40) printf("FAIL %s, line %d: %s\n", g_part, line, what);
    return 0;
}
#define CHECK(x) check_((x) != 0, __LINE__, #x)

/* ------------------------------------------------------------------ running a script in memory */

static const char *const ENV[] = {"PATH=/none", "HOME=/h", NULL};
typedef struct run_t {
    int st;
    ash_mem m;
} run_t;
static const char *out_of(const run_t *r) { return r->m.out ? r->m.out : ""; }
static const char *err_of(const run_t *r) { return r->m.err ? r->m.err : ""; }

static run_t run_with(const ash_opts *o, const char *script, const char *in) {
    run_t r;
    ash_io io;
    ash_shell *sh;
    memset(&r, 0, sizeof r);
    r.m.in = in, r.m.in_n = in ? strlen(in) : 0;
    ash_io_memory(&io, &r.m);
    r.st = ash_open(&sh, o);
    if (r.st) return r;
    r.st = ash_set_io(sh, &io);
    if (!r.st) r.st = ash_eval(sh, script, ASH_NTS);
    if (r.st >= 0) r.st = ash_finish(sh);
    ash_close(sh);
    return r;
}
static ash_opts opts_of(unsigned flags) {
    ash_opts o;
    ash_opts_init(&o);
    o.flags = flags, o.env = ENV, o.arg0 = "t";
    return o;
}
static run_t run(unsigned flags, const char *script, const char *in) {
    const ash_opts o = opts_of(flags);
    return run_with(&o, script, in);
}
/* status and output as they should be; frees */
static int is_(int line, run_t r, int st, const char *out) {
    char what[600];
    const int ok = r.st == st && (!out || !strcmp(out_of(&r), out));
    snprintf(what, sizeof what, "status %d (%d wanted), output \"%.200s\", errors \"%.200s\"", r.st, st, out_of(&r), err_of(&r));
    ash_mem_free(&r.m);
    return check_(ok, line, what);
}
#define IS(r, st, out) is_(__LINE__, r, st, out)
/* the times of a checked build prove nothing but that it ends */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
enum { SLOW = 20 };
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
enum { SLOW = 20 };
#else
enum { SLOW = 1 };
#endif
#else
enum { SLOW = 1 };
#endif
static double ms_since(int64_t t) { return (double)(ash_i_mono() - t) / 1e6; }

/* ------------------------------------------------------------------ the API */

static int host_upper(ash_call *c, int argc, char **argv, void *user) { /* a stage of a pipeline */
    char b[100];
    ptrdiff_t n;
    (void)argc, (void)argv;
    ++*(int *)user;
    while ((n = ash_call_read(c, b, sizeof b)) > 0) {
        ptrdiff_t i;
        for (i = 0; i < n; i++) b[i] = (char)TO_UPPER(b[i]);
        if (ash_call_write(c, b, (size_t)n)) return 1;
    }
    return n < 0;
}
static int host_eval(ash_call *c, int argc, char **argv, void *user) { /* evaluates in the shell that called it */
    ash_shell *sh = ash_call_shell(c);
    (void)user;
    if (argc < 2) return ash_call_error(c, "nothing\n", 8), 9;
    return ash_set_var(sh, "from_host", "yes", 0) ? 1 : ash_eval(sh, argv[1], ASH_NTS);
}
static ptrdiff_t broken_read(void *ctx, void *p, size_t n) { return (void)ctx, (void)p, (void)n, -1; }
static int closed_write(void *ctx, int fd, const void *p, size_t n) { return (void)p, (void)n, fd == 1 && ++*(int *)ctx > 3; }

static void api(void) {
    ash_shell *a, *b = NULL;
    ash_opts o = opts_of(0);
    ash_io io;
    ash_mem m;
    int n = 0, i;
    const char *const args[] = {"x y", "", "z"};
    CHECK(!strcmp(ash_version(), ASH_VERSION));
    for (i = 0; i >= -6; i--) CHECK(ash_strerror(i) && *ash_strerror(i));
    CHECK(ash_open(NULL, &o) == ASH_ERR_ARG);
    o.flags = 64;
    CHECK(ash_open(&a, &o) == ASH_ERR_ARG && !a);
    o.flags = 0;
    ash_close(NULL);
    ash_cancel(NULL);
    CHECK(ash_eval(NULL, "", 0) == ASH_ERR_ARG && ash_eval_file(NULL, "x") == ASH_ERR_ARG && ash_set_io(NULL, NULL) == ASH_ERR_ARG);
    CHECK(ash_set_var(NULL, "a", "b", 0) == ASH_ERR_ARG && !ash_get_var(NULL, "a") && ash_finish(NULL) == ASH_ERR_ARG);
    CHECK(!ash_open(&a, &o) && !ash_open(&b, &o));
    memset(&m, 0, sizeof m);
    ash_io_memory(&io, &m);
    CHECK(!ash_set_io(a, &io) && !ash_set_io(b, &io));
    CHECK(ash_eval(a, NULL, 0) == ASH_ERR_ARG && ash_set_args(a, 1, NULL) == ASH_ERR_ARG && ash_set_args(a, -1, args) == ASH_ERR_ARG);
    /* what one has, the other has not */
    CHECK(ash_eval(a, "v=1; f() { echo in a; }; cd /; set -f", ASH_NTS) == 0 && ash_eval(b, "v=2; f() { echo in b; }", ASH_NTS) == 0);
    CHECK(!strcmp(ash_get_var(a, "v"), "1") && !strcmp(ash_get_var(b, "v"), "2") && !ash_get_var(a, "nosuch"));
    CHECK(ash_eval(a, "f; exit 3; echo never", ASH_NTS) == 3 && ash_exited(a) && ash_last_status(a) == 3);
    CHECK(ash_eval(b, "f; false", ASH_NTS) == 1 && !ash_exited(b));
    CHECK(m.out && !strcmp(m.out, "in a\nin b\n"));
    /* variables and arguments from outside */
    CHECK(ash_set_var(a, "1x", "v", 0) == ASH_ERR_ARG && ash_set_var(a, "", "v", 0) == ASH_ERR_ARG);
    CHECK(!ash_set_var(a, "e", "exported", 1) && !ash_set_var(a, "v", NULL, 0) && !ash_get_var(a, "v"));
    CHECK(ash_eval(a, "readonly r=1", ASH_NTS) == 0 && ash_set_var(a, "r", "2", 0) == ASH_ERR);
    CHECK(!ash_set_args(a, 3, args));
    m.out_n = 0;
    CHECK(ash_eval(a, "echo $# \"<$1>\" \"<$2>\" $3 $0; export -p | grep -c 'e=\"exp'", ASH_NTS) == 0 && !strcmp(m.out, "3 <x y> <> z t\n1\n"));
    CHECK(ash_eval(a, "echo a\0b", 8) >= 0); /* a NUL in a script does no harm */
    CHECK(ash_eval(a, "if", ASH_NTS) == 2 && ash_eval(a, ")", 1) == 2 && ash_eval(a, "", 0) == 0);
    /* the host's own commands */
    CHECK(ash_register_builtin(a, "", host_upper, &n) == ASH_ERR_ARG && ash_register_builtin(a, "up", NULL, &n) == ASH_ERR_ARG);
    CHECK(!ash_register_builtin(a, "up", host_upper, &n) && !ash_register_builtin(a, "again", host_eval, NULL));
    m.out_n = m.err_n = 0;
    CHECK(ash_eval(a, "seq 3 | sed 's/^/l/' | up | sort -r; echo x | up >&2; again 'w=5; echo $from_host'; echo $w; again; echo $?; type up; x=$(echo in | up); echo $x", ASH_NTS) == 0);
    CHECK(n == 3 && !strcmp(m.out, "L3\nL2\nL1\nyes\n5\n9\nup is a shell builtin\nIN\n") && !strcmp(m.err, "X\nnothing\n"));
    ash_close(a);
    ash_close(b);
    ash_mem_free(&m);
    /* input that cannot be read, output nobody wants */
    n = 0;
    io.ctx = &n, io.read = broken_read, io.write = closed_write;
    CHECK(!ash_open(&a, &o) && !ash_set_io(a, &io));
    CHECK(ash_eval(a, "cat", ASH_NTS) > 0);
    n = 0;
    CHECK(ash_eval(a, "yes", ASH_NTS) == 141);
    memset(&io, 0, sizeof io);
    CHECK(!ash_set_io(a, &io) && ash_eval(a, "read x || echo gone; seq 100000", ASH_NTS) == 0);
    ash_close(a);
    /* the trap on EXIT: once, by ash_finish or by ash_close */
    memset(&m, 0, sizeof m);
    ash_io_memory(&io, &m);
    for (i = 0; i < 2; i++) {
        CHECK(!ash_open(&a, &o) && !ash_set_io(a, &io) && !ash_eval(a, "trap 'echo bye; exit 5' EXIT", ASH_NTS));
        if (i) CHECK(ash_finish(a) == 5);
        ash_close(a);
    }
    CHECK(m.out && !strcmp(m.out, "bye\nbye\n"));
    ash_mem_free(&m);
    IS(run(0, "sleep 0.05 & echo a; wait; { sleep 0.02; echo late; } & echo b", NULL), 0, "a\nb\nlate\n");
}

/* ------------------------------------------------------------------ limits */

static void limits(void) {
    ash_opts o = opts_of(0);
    run_t r;
    char *deep;
    size_t i;
    int64_t t;
    ash_shell *sh;
    IS(run(0, "f() { n=$((n+1)); f; }; f 2>/dev/null\necho $? $n", NULL), 0, "1 64\n");
    IS(run(0, "f() { [ $1 = 0 ] || f $(($1-1)); }; f 60 && echo ok", NULL), 0, "ok\n");
    IS(run(0, "s='eval \"$s\"'; eval \"$s\" 2>/dev/null\necho $?", NULL), 0, "1\n");
    /* compound commands, substitutions, parentheses, words inside each other: 64 and no more */
    for (i = 0; i < 6; i++) {
        static const char *const OPEN[] = {"( ", "$(", "{ ", "$((", "${x:-", "if :; then "}, *const CLOSE[] = {" )", ")", "; }", "))", "}", "; fi"};
        const size_t k = strlen(OPEN[i]), q = strlen(CLOSE[i]);
        size_t depth, j;
        for (depth = 20; depth <= 20000; depth *= 1000) {
            if (!CHECK((deep = (char *)malloc(depth * (k + q) + 8)) != NULL)) return;
            for (j = 0; j < depth; j++) memcpy(deep + j * k, OPEN[i], k);
            memcpy(deep + depth * k, ":", 1);
            for (j = 0; j < depth; j++) memcpy(deep + depth * k + 1 + j * q, CLOSE[i], q);
            deep[depth * (k + q) + 1] = 0;
            r = run(ASH_SANDBOX, deep, NULL);
            CHECK(depth == 20 ? r.st >= 0 : r.st == 2 || r.st == 1);
            if (depth > 20) CHECK(strstr(err_of(&r), "deep") != NULL || strstr(err_of(&r), "nest") != NULL || r.st == 2);
            ash_mem_free(&r.m);
            free(deep);
        }
    }
    /* what a command may expand to */
    IS(run(0, "x=$(yes | head -c 40000000); echo $? ${#x}", NULL), 1, "");
    IS(run(0, "echo {1..100000000}; echo never", NULL), 2, ""); /* braces are part of reading a command */
    IS(run(0, "x=aaaaaaaaaaaaaaaa; while :; do x=$x$x; done", NULL), 1, "");
    IS(run(0, "printf '%2000000000d' 1 | wc -c", NULL), 0, "1048576\n");
    o.max_expand_bytes = 1000;
    IS(run_with(&o, "x=$(seq 100); echo ${#x}; x=$(seq 1000); echo never", NULL), 1, "291\n");
    /* the memory of pipes: the writer waits, however slow the reader is */
    o = opts_of(0), o.max_pipe_bytes = 100000;
    IS(run_with(&o, "yes | head -c 3000000 | { sleep 0.05; wc -c; }", NULL), 0, "3000000\n");
    IS(run_with(&o, "yes | head -c 300000 | cat | cat | cat | cat | cat | wc -c", NULL), 0, "300000\n");
    /* steps; the next call starts afresh */
    o = opts_of(ASH_SANDBOX), o.max_steps = 20000;
    if (CHECK(!ash_open(&sh, &o))) {
        static const char *const FOREVER[] = {
            "while :; do :; done", "for ((;;)); do x=$((x+1)); done", "yes >/dev/null", "while :; do (f() { f; }; f 2>/dev/null); done", "until false; do echo; done | cat",
            "cat <<< a | sed ':a; ba'", "echo a | sed ':a; s/a/aa/; ta'", "while :; do :; done & wait", "$(while :; do :; done)", "yes | while read x; do :; done", "trap 'while :; do :; done' EXIT; exit", "seq 1 999999999999"};
        ash_set_io(sh, &(ash_io){NULL, NULL, NULL});
        for (i = 0; i < COUNT(FOREVER); i++) {
            t = ash_i_mono();
            {
                int st = ash_eval(sh, FOREVER[i], ASH_NTS);
                if (strstr(FOREVER[i], "trap")) st = ash_finish(sh), st = st >= 0 ? ASH_ERR_LIMIT : st;
                if (st != ASH_ERR_LIMIT) printf("%s: %d\n", FOREVER[i], st);
                CHECK(st == ASH_ERR_LIMIT);
            }
            CHECK(ms_since(t) < 5000 * SLOW);
            if (!CHECK(ash_eval(sh, "exit 4", ASH_NTS) == 4)) printf("after %s\n", FOREVER[i]);
        }
        ash_close(sh);
    }
    IS(run(0, "a=a; echo $((a)); echo $?", NULL), 1, NULL);
    IS(run(0, "x='x+1'; echo $((x)); echo never", NULL), 1, "");
}

/* ------------------------------------------------------------------ hostile patterns */

static void hostile(void) {
    static const struct {
        const char *pat, *unit;
    } P[] = {{"(a+)+b", "a"},           {"(a*)*b", "a"},       {"(a|aa)+b", "a"},        {"(a|a?)+b", "a"},         {"((a+)*)*b", "a"},  {"(.*)(.*)(.*)(.*)(.*)b", "a"},
             {"(x+x+)+y", "x"},         {"^(([a-z])+.)+[A-Z]([a-z])+$", "a"}, {"(a?){40}a{40}b", "a"}, {"([a-c]+)*d", "abc"}, {"(ab|a|b)*c", "ab"}, {"(a{1,9}){1,9}b", "a"}};
    ash_shell *sh;
    ash_opts o = opts_of(ASH_SANDBOX);
    size_t i, k;
    char s[4001];
    int64_t t;
    if (!CHECK(!ash_open(&sh, &o))) return;
    ash_set_io(sh, &(ash_io){NULL, NULL, NULL});
    for (i = 0; i < COUNT(P); i++) {
        size_t n;
        for (n = 50; n <= 4000; n *= 80) {
            const char *const a[] = {P[i].pat, s};
            double best = 1e9;
            int again;
            for (k = 0; k < n; k++) s[k] = P[i].unit[k % strlen(P[i].unit)];
            s[n] = 0;
            ash_set_args(sh, 2, a);
            for (again = 0; again < 3; again++) {
                t = ash_i_mono();
                CHECK(ash_eval(sh, "[[ $2 =~ $1 ]]", ASH_NTS) == 1);
                best = MIN(best, ms_since(t));
            }
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
            CHECK(best < (n == 50 ? 5 : 250));
#endif
            CHECK(ash_eval(sh, "echo \"$2\" | grep -E -- \"$1\"", ASH_NTS) == 1);
            CHECK(ash_eval(sh, "echo \"$2\" | sed -E \"s/$1/x/;t e;q;:e;q3\"", ASH_NTS) == 0);
        }
    }
    memset(s, 'a', 4000), s[4000] = 0;
    {
        const char *const a[] = {"*a*a*a*a*a*a*a*a*a*a*b", s};
        ash_set_args(sh, 2, a);
        t = ash_i_mono();
        CHECK(ash_eval(sh, "case $2 in $1) echo;; *) (exit 7);; esac", ASH_NTS) == 7);
        CHECK(ash_eval(sh, "x=${2//*a*a*b/x}; x=${2%%*a*b*a}; x=${2##a*a*a*b}; [ ${#x} = 4000 ]", ASH_NTS) == 0);
        CHECK(ms_since(t) < 5000 * SLOW);
    }
    /* \1 needs backtracking, and has a budget */
    t = ash_i_mono();
    CHECK(ash_eval(sh, "echo \"$2\" | grep '\\(a*\\)*\\(a*\\)*\\1\\2b'", ASH_NTS) > 0);
    CHECK(ms_since(t) < 20000 * SLOW);
    ash_close(sh);
}

/* ------------------------------------------------------------------ cancelling */

typedef struct canceller {
    ash_shell *sh;
    int64_t after;
    int32_t done;
} canceller;
static void cancel_main(void *p) {
    canceller *const c = (canceller *)p;
    const int64_t until = ash_i_mono() + c->after;
    while (ash_i_mono() < until) {
    }
    ash_cancel(c->sh);
    A_SET(&c->done, 1);
}
static void cancelling(void) {
    static const char *const S[] = {"while :; do :; done", "sleep 100", "yes >/dev/null", "yes | cat | wc -c", "(sleep 100) & wait", "x=$(sleep 100)", "sleep 100 | cat", "trap '' INT TERM; sleep 100", "\"$SELF\" --sleep"};
    size_t i;
    ash_opts o = opts_of(0);
    ash_mem m;
    ash_io io;
    for (i = 0; i < COUNT(S); i++) {
        ash_shell *sh;
        canceller c;
        int64_t t;
        int st;
        memset(&m, 0, sizeof m);
        ash_io_memory(&io, &m);
        if (!CHECK(!ash_open(&sh, &o))) return;
        CHECK(!ash_set_io(sh, &io) && !ash_set_var(sh, "SELF", g_self, 0));
        c.sh = sh, c.after = 60000000, c.done = 0;
        t = ash_i_mono();
        if (CHECK(!ash_i_thread(cancel_main, &c))) {
            st = ash_eval(sh, S[i], ASH_NTS);
            if (st != ASH_ERR_CANCELLED) printf("%s: %d %s\n", S[i], st, m.err ? m.err : "");
            CHECK(st == ASH_ERR_CANCELLED);
            CHECK(ms_since(t) < 5000 * SLOW);
            while (!A_GET(&c.done) && ms_since(t) < 60000) {
            }
            CHECK(A_GET(&c.done));
        }
        m.out_n = 0;
        CHECK(ash_eval(sh, "echo again | cat", ASH_NTS) == 0 && m.out && !strcmp(m.out, "again\n")); /* it is usable afterwards */
        ash_close(sh);
        ash_mem_free(&m);
    }
}

/* ------------------------------------------------------------------ restricted */

static void restricted(void) {
    static const char *const W[] = {"echo x >f", "echo x >>f", "echo x >|f", ": <>f", "rm keep", "rm -rf .", "mv keep k2", "cp keep k2", "ln -s keep k2", "ln keep k2", "touch f", "touch keep", "mkdir d", "rmdir empty", "chmod 000 keep",
                                      "mktemp", "echo x | tee f >/dev/null", "sed -i s/a/b/ keep", "gzip keep", "gzip -k keep", "zstd keep", "sort -o f keep", "uniq keep f", "find . -name keep -delete", "PATH=/x", "unset PATH", "\"$SELF\" --argv", "exec \"$SELF\" --argv",
                                      "env \"$SELF\" --argv", "echo x | xargs \"$SELF\" --argv", "find . -exec \"$SELF\" --argv \\;", "sed -n 'w f' keep", "cat < /dev/null >f", "(echo x >f)", "x=$(echo x >f)", "{ echo x >f; } | cat"};
    size_t i;
    ash_opts o = opts_of(ASH_RESTRICTED);
    const char *allow[] = {"nosuch", NULL, NULL};
    ash_mem m;
    ash_io io;
    ash_shell *sh;
    char name[64];
    const char *p;
    IS(run(0, "echo keep >keep; mkdir empty", NULL), 0, "");
    memset(&m, 0, sizeof m);
    ash_io_memory(&io, &m);
    for (i = 0; i < COUNT(W); i++) {
        if (!CHECK(!ash_open(&sh, &o))) return;
        CHECK(!ash_set_io(sh, &io) && !ash_set_var(sh, "SELF", g_self, 0));
        m.out_n = m.err_n = 0;
        ash_eval(sh, W[i], ASH_NTS);
        if (!CHECK(m.err_n > 0 && (!m.out || !m.out_n))) printf("%s: output \"%s\", errors \"%s\"\n", W[i], m.out_n ? m.out : "", m.err_n ? m.err : "");
        ash_close(sh);
        IS(run(0, "ls; cat keep; ls -d empty", NULL), 0, "empty\nkeep\nkeep\nempty\n");
    }
    ash_mem_free(&m);
    /* reading is allowed, and what is on the list */
    IS(run(ASH_RESTRICTED, "cat keep; find . -type f; ls | wc -l; echo x >/dev/null; echo y 2>&1", NULL), 0, "keep\n./keep\n2\ny\n");
    p = ash_i_base(g_self);
    memset(name, 0, sizeof name);
    memcpy(name, p, MIN(strlen(p), sizeof name - 1));
    if (strlen(name) > 4 && !strcmp(name + strlen(name) - 4, ".exe")) name[strlen(name) - 4] = 0;
    allow[1] = name, o.allow = allow;
    memset(&m, 0, sizeof m);
    ash_io_memory(&io, &m);
    if (CHECK(!ash_open(&sh, &o))) {
        char cmd[600];
        CHECK(!ash_set_io(sh, &io) && !ash_set_var(sh, "SELF", g_self, 0));
        snprintf(cmd, sizeof cmd, "\"$SELF\" --argv ab");
        CHECK(ash_eval(sh, cmd, ASH_NTS) != 0); /* a path is no name on the list */
        ash_close(sh);
    }
    ash_mem_free(&m);
    IS(run(ASH_SANDBOX, "cat keep 2>/dev/null || echo no; [ -e keep ] || echo no; echo *; cd / 2>/dev/null; pwd; sleep 1000; date +%s", NULL), 0, "no\nno\n*\n/\n0\n");
    IS(run(0, "rm keep; rmdir empty; ls", NULL), 0, "");
}

/* ------------------------------------------------------------------ arguments of other programs */

static uint32_t g_seed = 12345;
static uint32_t rnd(uint32_t n) {
    g_seed = g_seed * 1103515245u + 12345u;
    return (g_seed >> 8) % n;
}
static void arguments(void) {
    static const char *const FIXED[] = {"", " ", "a b", "\"", "\\", "\\\\", "\\\"", "a\\", "a b\\", "a\\\\\"b", "%PATH%", "^", "^^", "&", "|", "a&b|c<d>e", "\"\"", "\"a\" \"b\"", "'", "`x`", "$HOME", "*", "?", "[a]", "{a,b}", "~", "#", "!x!", "(", ")", ";", "\t", "a\nb",
                                          "\xe4\xb8\xad\xe6\x96\x87", "\xc3\xa9 \xf0\x9f\x98\x80", "--x=a b", "-", "a=b", "\\\\host\\share\\", "C:\\a b\\", "trailing \\\\"};
    static const char *const PIECE[] = {" ", "\"", "\\", "\\\\", "&", "|", "%", "^", "a", "b c", "'", "\xe4\xb8\xad", "%PATH%", "\"\"", "<", ">", "!", "\n", "\t", "=", "$", "*", ";", "(", ")", ","};
    enum { ROUNDS = 12, EACH = 40 };
    ash_opts o = opts_of(0);
    ash_shell *sh;
    ash_mem m;
    ash_io io;
    int r, k;
    memset(&m, 0, sizeof m);
    ash_io_memory(&io, &m);
    o.env = NULL;
    if (!CHECK(!ash_open(&sh, &o))) return;
    CHECK(!ash_set_io(sh, &io) && !ash_set_var(sh, "SELF", g_self, 0) && !ash_set_var(sh, "MSYS_NO_PATHCONV", "1", 1));
    for (r = 0; r < ROUNDS; r++) {
        char text[EACH][256];
        const char *v[EACH];
        const char *p;
        for (k = 0; k < EACH; k++) {
            text[k][0] = 0;
            if (!r) snprintf(text[k], sizeof text[k], "%s", FIXED[k % COUNT(FIXED)]);
            else {
                int j;
                for (j = (int)rnd(12); j > 0; j--) strcat(text[k], PIECE[rnd(COUNT(PIECE))]);
            }
            v[k] = text[k];
        }
        m.out_n = m.err_n = 0;
        CHECK(!ash_set_args(sh, EACH, v));
        CHECK(ash_eval(sh, "\"$SELF\" --argv \"$@\"", ASH_NTS) == 0);
        for (k = 0, p = m.out ? m.out : ""; k < EACH; k++) {
            char want[600];
            size_t i, n = strlen(text[k]);
            for (i = 0; i < n; i++) snprintf(want + 2 * i, 3, "%02x", (uint8_t)text[k][i]);
            want[2 * n] = 0;
            if (!CHECK(!strncmp(p, want, 2 * n) && (p[2 * n] == '\n' || p[2 * n] == '\r'))) printf("argument %d <%s> came as %.*s\n", k, text[k], (int)strcspn(p, "\r\n"), p);
            p += strcspn(p, "\n");
            p += *p == '\n';
        }
        CHECK(!*p);
    }
    ash_close(sh);
    ash_mem_free(&m);
}

/* ------------------------------------------------------------------ side by side */

typedef struct worker {
    int no;
    int32_t *left;
    int bad;
} worker;
static void work(void *p) {
    worker *const w = (worker *)p;
    int i;
    for (i = 0; i < 20; i++) {
        char want[100], script[400];
        run_t r;
        snprintf(script, sizeof script, "n=%d; f() { echo $1; }; for ((i=0;i<20;i++)); do f $i | cat; done | wc -l; seq 200 | grep -v 7 | sort -n | tail -n 1 | sed \"s/$/:$n/\"; (n=0; echo $n & wait); x=$(echo $((n*2)) | tr 0-9 a-j); echo $x >f$n; cat f$n; rm f$n", w->no);
        r = run(0, script, NULL);
        snprintf(want, sizeof want, "20\n200:%d\n0\n%c\n", w->no, 'a' + w->no * 2);
        if (r.st || strcmp(out_of(&r), want)) {
            if (!w->bad++) printf("side by side: %d %s %s\n", r.st, out_of(&r), err_of(&r));
        }
        ash_mem_free(&r.m);
    }
    A_ADD(w->left, -1);
}
static void side_by_side(void) {
    enum { N = 5 };
    worker w[N];
    int32_t left = N;
    int i;
    for (i = 0; i < N; i++) {
        w[i].no = i, w[i].left = &left, w[i].bad = 0;
        if (!CHECK(!ash_i_thread(work, &w[i]))) A_ADD(&left, -1);
    }
    while (A_GET(&left)) {
        const run_t r = run(0, "sleep 0.01", NULL);
        CHECK(r.st == 0);
    }
    for (i = 0; i < N; i++) CHECK(!w[i].bad);
}

/* ------------------------------------------------------------------ every allocation fails once */

static const char *const M[] = {
    "a=(1 'b c' $((2+3))); a[7]=x; for i in \"${a[@]}\"; do echo \"$i\"; done; echo ${a[@]:1:2} ${!a[@]} ${#a[@]}; declare -p a; unset 'a[0]'; echo ${a[*]/x/y}",
    "f() { local x=$1; shift; echo $x \"$@\"; return 3; }; f a b c; echo $?; case abc in a*) echo ${PWD:0:0}y;; esac; while read -r x y; do echo $y $x; done <<E\n1 2\n$HOME z\nE",
    "x=$(echo a; (echo b)); echo \"$x\" | tr a-z A-Z | cat; { echo c; echo d >&2; } 2>&1 | sort -r; echo ${PIPESTATUS[@]}; echo e | { read v; echo $v; }",
    "trap 'echo bye' EXIT; set -- p q; echo {a,b{1..3}}$1 ~; printf '%5s|%-3d|%x\\n' a 5 255 b; echo $'a\\tb' | od 2>/dev/null; type echo f; export V=1; env | grep V; eval 'echo $V'; exit 2",
    "printf 'b 2\\na 1\\nc 3\\n' | sort -k2,2nr | uniq -c | head -n 2 | cut -d' ' -f7- | sed -E 's/([a-z]) ([0-9])/\\2\\1/;$a end' | grep -n . | wc -l",
    "echo 'hello world' | sed -n 'h;s/o/0/g;p;g;y/abc/xyz/;p;x;s/\\(l*\\)/<\\1>/2p' | tail -n 2; [[ foo123 =~ ([a-z]+)([0-9]+) ]] && echo ${BASH_REMATCH[2]}; expr abc : 'a\\(.\\)c'; seq 1 3 | xargs -n 2 echo",
    "mkdir -p d/e; echo one >d/a; echo two >d/b; ls -l d >/dev/null; ls -R d; find d -name '[ab]' | sort; cat d/*; cp -r d d2; diff -r d d2; echo 3 >>d2/a; diff -u d/a d2/a | tail -n 2; grep -rn o d; mv d2/a d2/c; rm -r d d2; ls",
    "echo data | gzip -c | gunzip; echo data | zstd -c | unzstd; echo x | sha256sum; echo x | blake3sum; echo x | crc32; echo x >s; sha256sum s >l; sha256sum -c l; gzip s; gzip -d s.gz; rm s l; date -u -d @0 +%F; du . >/dev/null; stat -c %s . >/dev/null",
    "{ for i in 1 2 3; do (echo $i) & done; wait; } | sort; sleep 0 & wait $!; echo $?; cat <(echo p) <(echo q); set -o pipefail; false | true; echo $?; getopts ab: o -a; echo $o $OPTIND; let i=3+4; echo $i; echo ${i//7/8} ${#i}; shopt -s nullglob; echo x*; [ 1 -lt 2 ] && echo t",
    "echo one >sa; echo two >sb; sed -i s/o/0/ sa nosuch sb; sed -i.bak '$d' sa; cat sa sb sa.bak; cp sb sc; echo c | tee sd | tail -f; touch sd; read IFS v <<<'a b'; echo $IFS$v; echo z | timeout 9 cat; rm sa sb sa.bak sc sd",
    "PS4='$LINENO${n:+$(f() { echo $n; }; f & wait)}> '; set -x; echo a; n=1; b=(x 'y z'); for i in 1 2; do [[ $i = 1 ]]; done; case x in y) ;; esac; ((n++)); x=$(false); echo $?",
};
#define CLEAN "rm -rf d d2 l s*; ls -A; rm -f .[!.]*" /* a script may stop halfway, a tool leaves nothing half done */
static void memory(void) {
    const char *const only = getenv("TEST_SH_ALLOC"); /* one of them: SCRIPT,NUMBER */
    size_t i;
    int64_t base, blocks, calls, before, runs = 0;
    for (i = 0; i < COUNT(M); i++) {
        run_t good, r;
        int64_t n, total;
        ash_i_alloc_stats(&base, &before);
        good = run(0, M[i], NULL);
        ash_i_alloc_stats(&blocks, &calls);
        total = calls - before;
        for (n = 0; n < total + 3; n++) {
            ash_shell *sh;
            ash_io io;
            const ash_opts o = opts_of(0);
            int64_t now;
            if (only && ((size_t)atoi(only) != i || !strchr(only, ',') || atoi(strchr(only, ',') + 1) != n)) continue;
            memset(&r, 0, sizeof r);
            ash_io_memory(&io, &r.m);
            ash_i_alloc_stats(&base, &calls);
            ash_i_alloc_fail_at(n);
            r.st = ash_open(&sh, &o);
            if (!r.st) {
                r.st = ash_set_io(sh, &io);
                if (!r.st) r.st = ash_eval(sh, M[i], ASH_NTS);
                if (r.st >= 0) r.st = ash_finish(sh);
                ash_i_alloc_fail_at(-1);
                /* as it should be, or somebody was told: an error, a message */
                if (!CHECK(r.st == ASH_ERR_NOMEM || r.m.err_n || r.m.cut || r.st != good.st || strstr(out_of(&r), "memory") || !strcmp(out_of(&r), out_of(&good)))) {
                    const char *p = out_of(&r), *q = out_of(&good);
                    for (; *p && *p == *q; p++) q++;
                    printf("script %d, allocation %d of %d: no message, and output differs at \"%.60s\", which should be \"%.60s\"\n", (int)i, (int)n, (int)total, p, q);
                }
                r.m.out_n = 0; /* and the shell goes on */
                if (!CHECK(ash_set_io(sh, &io) == 0 && ash_eval(sh, "echo on", ASH_NTS) == 0 && !strcmp(out_of(&r), "on\n"))) printf("script %d, allocation %d of %d: not usable afterwards: %s %s\n", (int)i, (int)n, (int)total, out_of(&r), err_of(&r));
                ash_close(sh);
            } else {
                ash_i_alloc_fail_at(-1);
                CHECK(r.st == ASH_ERR_NOMEM);
            }
            ash_mem_free(&r.m);
            r = run(0, CLEAN, NULL);
            if (!CHECK(r.st == 0 && !*out_of(&r))) printf("script %d, allocation %d of %d: left behind: %s%s", (int)i, (int)n, (int)total, out_of(&r), err_of(&r));
            ash_mem_free(&r.m);
            ash_i_alloc_stats(&now, &calls);
            if (!CHECK(now == base)) printf("script %d, allocation %d of %d: %d blocks leaked\n", (int)i, (int)n, (int)total, (int)(now - base));
            runs++;
        }
        ash_mem_free(&good.m);
    }
    printf("memory: %d runs, each with another allocation failing\n", (int)runs);
}

/* ------------------------------------------------------------------ the steps run out everywhere once */

static void interrupted(void) {
    size_t i;
    int64_t base, now, runs = 0;
    for (i = 0; i < COUNT(M); i++) {
        ash_opts o = opts_of(0);
        int st;
        do {
            run_t r;
            ash_i_alloc_stats(&base, NULL);
            o.max_steps++;
            r = run_with(&o, M[i], NULL);
            st = r.st;
            ash_mem_free(&r.m);
            r = run(0, CLEAN, NULL);
            if (!CHECK(r.st == 0 && !*out_of(&r))) printf("script %d, %d steps: left behind: %s%s", (int)i, (int)o.max_steps, out_of(&r), err_of(&r));
            ash_mem_free(&r.m);
            ash_i_alloc_stats(&now, NULL);
            if (!CHECK(now == base)) printf("script %d, %d steps: %d blocks leaked\n", (int)i, (int)o.max_steps, (int)(now - base));
            runs++;
        } while (st == ASH_ERR_LIMIT && o.max_steps < 5000);
        CHECK(st != ASH_ERR_LIMIT);
    }
    printf("interrupted: %d runs, each with one more step\n", (int)runs);
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv) {
    static const struct {
        const char *name;
        void (*fn)(void);
    } PARTS[] = {{"api", api}, {"limits", limits}, {"hostile", hostile}, {"cancelling", cancelling}, {"restricted", restricted}, {"arguments", arguments}, {"side_by_side", side_by_side}, {"interrupted", interrupted}, {"memory", memory}};
    ash_shell *sh;
    char dir[64], script[200];
    static char self[4096];
    int64_t blocks, calls;
    size_t i;
#if ASH_WIN
    { /* as Windows itself takes the command line apart, in UTF-8 */
        wchar_t **const w = CommandLineToArgvW(GetCommandLineW(), &argc);
        int k;
        if (!w || !(argv = (char **)calloc((size_t)argc + 1, sizeof *argv))) return 2;
        for (k = 0; k < argc; k++) {
            const int n = WideCharToMultiByte(CP_UTF8, 0, w[k], -1, NULL, 0, NULL, NULL);
            if (!(argv[k] = (char *)malloc((size_t)n))) return 2;
            WideCharToMultiByte(CP_UTF8, 0, w[k], -1, argv[k], n, NULL, NULL);
        }
        LocalFree(w);
    }
#endif
    if (argc > 1 && !strcmp(argv[1], "--argv")) {
        int k;
        for (k = 2; k < argc; k++) {
            const char *s = argv[k];
            for (; *s; s++) printf("%02x", (uint8_t)*s);
            printf("\n");
        }
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "--sleep")) {
        const int64_t until = ash_i_mono() + 20000000000;
        while (ash_i_mono() < until) {
        }
        return 0;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    /* its own path, absolute: the tests work in a directory of their own */
    if (ash_open(&sh, NULL)) return 2;
    {
        const char *const a[] = {argv[0]};
        ash_set_args(sh, 1, a);
        snprintf(script, sizeof script, "s=$1; case $s in /*|?:*) ;; *) s=$PWD/$s;; esac; [ -f \"$s\" ] || s=$s.exe; [ -f \"$s\" ]");
        if (ash_eval(sh, script, ASH_NTS)) return printf("test_sh: cannot find itself: %s\n", argv[0]), 2;
        snprintf(self, sizeof self, "%s", ash_get_var(sh, "s"));
        g_self = self;
    }
    snprintf(dir, sizeof dir, "test_sh.%d", (int)ash_i_getpid(0));
    ash_set_var(sh, "d", dir, 0);
    if (ash_eval(sh, "mkdir \"$d\"", ASH_NTS)) return 2;
#if ASH_WIN
    if (!SetCurrentDirectoryA(dir)) return 2;
#else
    if (chdir(dir)) return 2;
#endif
    for (i = 0; i < COUNT(PARTS); i++) {
        const int64_t t = ash_i_mono();
        const int bad = g_bad, checks = g_checks;
        if (argc > 1 && strcmp(argv[1], PARTS[i].name)) continue;
        g_part = PARTS[i].name;
        PARTS[i].fn();
        printf("%s %s: %d checks, %.0f ms\n", g_bad == bad ? "ok  " : "FAIL", g_part, g_checks - checks, ms_since(t));
    }
#if ASH_WIN
    SetCurrentDirectoryA("..");
#else
    if (chdir("..")) g_bad++;
#endif
    g_part = "end";
    CHECK(ash_eval(sh, "rmdir \"$d\"", ASH_NTS) == 0); /* nothing was left behind */
    ash_close(sh);
    ash_i_alloc_stats(&blocks, &calls);
    CHECK(blocks == 0);
    printf("test_sh: %d checks, %d failed, %d allocations\n", g_checks, g_bad, (int)calls);
    return g_bad != 0;
}
