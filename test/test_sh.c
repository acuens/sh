/*
 * test_sh.c - the library from the inside: the API, limits, hostile input, cancelling, restricted
 * shells, arguments of other programs, many shells at once, and every single allocation failing.
 * Built with -DASH_TRACK_ALLOC, which counts allocations and lets the nth one fail.
 *   test_sh [PART]   everything, or one part of it, in a directory it makes below the current one and removes again
 *   test_sh --argv   prints its other arguments in hexadecimal, one a line (what the test itself runs)
 *   test_sh --sleep  runs for 20 seconds; --umask prints the umask it was started with
 */
#include "ash_internal.h"

#include <stdio.h>
#include <stdlib.h>
#if ASH_WIN
#include <windows.h>

#include <shellapi.h>
#else
#include <dirent.h>
#include <sys/stat.h>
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

#if defined(__GLIBC__) && defined(__LP64__)
#define UNTYPED
static int32_t g_untyped;
struct dirent *readdir_(DIR *d) __asm__("readdir"); /* what ash_os.c calls is readdir64, the same under another name */
struct dirent *readdir(DIR *d) { /* in place of that one: some file systems do not tell what a name is */
    struct dirent *const e = readdir_(d);
    if (e && A_GET(&g_untyped)) e->d_type = DT_UNKNOWN;
    return e;
}
#endif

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

#define LONG "x=a; for i in {1..18}; do x=$x$x; done; "
static void limits(void) {
    static const char *const HEAVY[] = {". /dev/zero", "read x </dev/zero", "a0=1; for i in {1..30}; do eval \"a$i=a$((i-1))+a$((i-1))\"; done; echo $((a30))",
        "x=1; for i in {1..14}; do x=$x+$x; done; while :; do ((x)); done", LONG "while :; do y=${x: -1}; done", LONG "while :; do y=$x; done", LONG "while :; do x+=a; done",
        LONG "while :; do y=${x%b}; done", LONG "for ((;;)); do : ${#x}${#x}${#x}${#x}${#x}${#x}${#x}${#x}; done", LONG "x=\"[ '$x' ]\"; while :; do eval \"$x\"; done",
        LONG "trap \": $x\" ERR; while :; do false; done", LONG "PS4='${x:+}'; set -x; while :; do :; done", LONG "while read y <<<$x; do :; done", LONG "while [[ $x != b ]]; do :; done",
        "while printf -v x %100000d 1; do :; done", "while :; do eval ': {1..99999}'; done", "while :; do : {1..50000}; done", "a=({1..50000}); while :; do : ${#a[@]}; done"};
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
    o.max_expand_bytes = 1000000;
    IS(run_with(&o, ". /dev/zero; echo $?; read x </dev/zero; echo $?", NULL), 0, "1\n1\n");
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
    /* few commands, each with a lot of text, or with values that lead to values: they count as well */
    for (i = 0; i < COUNT(HEAVY); i++) {
        o = opts_of(i > 1 ? ASH_SANDBOX : 0), o.max_steps = 5000;
        t = ash_i_mono();
        r = run_with(&o, HEAVY[i], NULL);
        if (!CHECK(r.st == ASH_ERR_LIMIT && ms_since(t) < 5000 * SLOW)) printf("%s: %d, %d ms\n", HEAVY[i], r.st, (int)ms_since(t));
        ash_mem_free(&r.m);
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
    static const char *const S[] = {"while :; do :; done", "a0=1; for i in {1..31}; do eval \"a$i=a$((i-1))+a$((i-1))\"; done; echo $((a31))", "sleep 100", "yes >/dev/null", "yes | cat | wc -c", "(sleep 100) & wait", "x=$(sleep 100)", "sleep 100 | cat", "trap '' INT TERM; sleep 100", "\"$SELF\" --sleep",
                                      "yes | \"$SELF\" --sleep", "exec < <(yes); \"$SELF\" --sleep", "\"$SELF\" --sleep < <(yes) | cat", "exec 5> >(sleep 100); yes >&5", "[[ a -nt b ]] || sleep 999999d 999999d 999999d", "read -t 999999d x < <(sleep 999999d)",
#if !ASH_WIN
                                      "cat fifo", "cat <fifo", "echo x >fifo", "cat fifo | wc", "echo $(cat fifo)", "cat <(cat fifo)", "(echo x >fifo) & wait",
                                      "umask 077; echo x >fifo", "umask 027; echo x >>fifo", "(umask 077; echo x >fifo) & wait", "umask 027; echo x | tee fifo",
#endif
    };
    size_t i;
    ash_opts o = opts_of(0);
    ash_mem m;
    ash_io io;
#if !ASH_WIN
    CHECK(!mkfifo("fifo", 0600));
#endif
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
#if !ASH_WIN /* both ends in one shell: a command in the background does not keep the one in front from opening the other */
    IS(run(0, "echo a >fifo & read x <fifo; echo $x; wait; cat <fifo & echo b >fifo; wait; echo $(cat fifo) & echo c >fifo; wait; timeout 0.05 cat fifo; echo $?; cat fifo & kill $!; wait $!; echo $?", NULL), 0, "a\nb\nc\n124\n143\n");
    for (i = 0; i < 2; i++) { /* and at once, whatever the umask */
        const int64_t t = ash_i_mono();
        IS(run(0, i ? "umask 027; echo a >fifo & read x <fifo; echo $x; timeout 0.05 tee fifo <<< b; echo $?; rm fifo" : "umask 077; echo a >fifo & read x <fifo; echo $x; timeout 0.05 tee fifo <<< b; echo $?", NULL), 0, "a\n124\n");
        CHECK(ms_since(t) < 1500 * SLOW);
    }
#endif
    IS(run(0, "echo $(sleep 0.2; echo late) & echo now; wait", NULL), 0, "now\nlate\n");
    IS(run(0, "exec 2>&1; sleep 9 | timeout 0.02 cat & timeout 0.02 yes | sleep 0.1; yes | timeout 0.02 sort >/dev/null; echo ${PIPESTATUS[1]}; kill %1", NULL), 0, "124\n"); /* what is stopped says nothing */
}

/* ------------------------------------------------------------------ closing while somebody waits, and no more threads */

static void closing(void) {
    static const char *const S[] = {
        "trap 'echo bye' EXIT; sleep 100 &", "trap 'echo bye; sleep 100 &' EXIT", "trap 'echo bye; exit 3' EXIT; yes >/dev/null & (sleep 100 | cat) &",
        "exec < <(yes)", "exec < <(yes); for ((i=0;i<600;i++)); do :; done", "exec < <(yes); read x; echo $x", "exec 3< <(yes) 4< <(seq 99999999); read x <&4; echo $x", "exec < <(yes); (read x; echo $x) | cat",
        "exec < <(cat <(yes)); read x", "exec 5> >(sleep 100); echo x >&5", "yes | sleep 100 & yes >/dev/null & sleep 0.01", "f() { exec < <(yes) 3< <(yes); }; f; read x <&3; cat <(echo $x)", "x=$(seq 2000); { read y; cat; } <<< \"$x\" | tail -n 1",
        /* from here on with another program */
        "exec < <(yes); \"$SELF\" --argv a", "yes | { read x; \"$SELF\" --argv b; read x; echo $x; }", "exec < <(yes; \"$SELF\" --argv); read x", "exec < <(\"$SELF\" --sleep); read -t 0.01 x", "\"$SELF\" --sleep | cat & sleep 0.01",
        "x=$(seq 2000); { \"$SELF\" --argv c; read y; echo $y; } <<< \"$x\"", "exec 5> >(\"$SELF\" --sleep); yes >&5 & sleep 0.01",
        /* one thread waits for what another gives to a program */
        "sleep 0.02 | { exec 3<&0; (read x) <&3 & cat <&3 & \"$SELF\" --argv d <&3; wait; }", "seq 300000 | { exec 3<&0; cat <&3 >/dev/null & \"$SELF\" --argv e <&3; wc <&3 >/dev/null; wait; }", "x=$(seq 2000); { exec 3<&0; cat <&3 >/dev/null & \"$SELF\" --argv f <&3; read -t 0 <&3; wait; } <<< \"$x\""};
    enum { FAILS = 9 }; /* no thread fails; the first, the second ... fails; from the first, the second ... on all fail */
    size_t i;
    int k, sandbox;
    int64_t base, now, t, most = 0;
    ash_i_alloc_stats(&base, NULL);
    for (sandbox = 0; sandbox < 2; sandbox++)
        for (i = 0; i < (sandbox ? 13 : COUNT(S)); i++)
            for (k = 0; k < FAILS; k++) {
                const ash_opts o = opts_of(sandbox ? ASH_SANDBOX : 0);
                ash_shell *sh;
                ash_mem m;
                ash_io io;
                int st, fd;
                memset(&m, 0, sizeof m);
                ash_io_memory(&io, &m);
                if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io) && !ash_set_var(sh, "SELF", g_self, 0))) return;
                if (k) ash_i_thread_fail_at((k - 1) % 4, k > 4);
                st = ash_eval(sh, S[i], ASH_NTS);
                ash_i_thread_fail_at(-1, 0);
                for (fd = 0; sandbox && fd < ASH_NFD; fd++) CHECK(!sh->fd[fd] || sh->fd[fd]->kind != F_OS); /* nothing of the system in there */
                CHECK(ash_eval(sh, "on=$(echo on | cat)", ASH_NTS) == 0 && ash_get_var(sh, "on") && !strcmp(ash_get_var(sh, "on"), "on"));
                t = ash_i_mono();
                ash_close(sh);
                t = ash_i_mono() - t, most = MAX(most, t);
                if (*S[i] == 't') CHECK(m.out && !strcmp(m.out, "bye\n")); /* it runs, what it leaves behind ends */
                if (!CHECK(st >= 0 && (k || !m.err_n))) printf("%s (%d): %d %s\n", S[i], k, st, m.err_n ? m.err : "");
                if (!CHECK(t < 2000000000 * (int64_t)SLOW)) printf("%s (%d): closed after %d ms\n", S[i], k, (int)(t / 1000000));
                ash_mem_free(&m);
                ash_i_alloc_stats(&now, NULL);
                if (!CHECK(now == base)) printf("%s (%d): %d blocks leaked\n", S[i], k, (int)(now - base));
            }
    printf("closing: %d ms at most\n", (int)(most / 1000000));
    { /* a program that cannot be given its input takes nothing of it away */
        const ash_opts o = opts_of(0);
        ash_shell *sh;
        ash_mem m;
        ash_io io;
        memset(&m, 0, sizeof m);
        ash_io_memory(&io, &m);
        if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io) && !ash_set_var(sh, "SELF", g_self, 0))) return;
        CHECK(!ash_eval(sh, "x=$(seq 2000)", ASH_NTS));
        ash_i_thread_fail_at(0, 1);
        CHECK(!ash_eval(sh, "{ \"$SELF\" --argv a || echo no; read y; echo $y; } <<< \"$x\"", ASH_NTS));
        ash_i_thread_fail_at(-1, 0);
        if (!CHECK(m.err_n && !strcmp(m.out, "no\n1\n"))) printf("%s%s", m.out ? m.out : "", m.err ? m.err : "");
        /* nor does one whose time is over before it starts; and what was a file is a pipe then, in every respect */
        for (k = 0; k < 2; k++) {
            ash_shell *const s = ash_i_fork(sh);
            ash_file *f = NULL, *w = NULL;
            char b[8];
            ptrdiff_t n = 0, got;
            if (!CHECK(s && (s->tok = ash_i_token(sh->tok)) != NULL)) return; /* the one it had: below */
            if (k && CHECK(!ash_i_ospipe(sh, &f, &w))) {
                CHECK(!ash_i_write(sh, w, "ne\n", 3) && !ash_i_unread(f, "li", 2));
                ash_i_file_unref(w);
                f->seek = 1;
            } else {
                f = ash_i_file_mem(sh->fam, "line\n", 5);
            }
            ash_i_token_stop(sh->fam, s->tok, 124);
            CHECK(f && !ash_i_osify(s, f) && A_GET(&f->kind) == F_OS && f->pipe && !f->seek);
            while (f && n < 5 && (got = ash_i_read(sh, f, b + n, sizeof b - (size_t)n)) > 0) n += got;
            CHECK(n == 5 && !memcmp(b, "line\n", 5));
            ash_i_file_unref(f);
            ash_i_unfork(s);
            ash_i_token_unref(sh->tok);
        }
        ash_close(sh);
        ash_mem_free(&m);
    }
}

/* ------------------------------------------------------------------ numbers, names and lists at the edge */

typedef struct feed {
    int reads, n;
    char err[1024];
} feed;
static ptrdiff_t breaks(void *ctx, void *p, size_t n) { /* a line, half a character, then an error */
    if (((feed *)ctx)->reads++ || n < 6) return -1;
    memcpy(p, "b\nab\342\202", 6);
    return 6;
}
static int listens(void *ctx, int fd, const void *p, size_t n) {
    feed *const f = (feed *)ctx;
    if (fd == 2 && n < sizeof f->err - (size_t)f->n) memcpy(f->err + f->n, p, n), f->n += (int)n;
    return 0;
}
static int host_raise(ash_call *c, int argc, char **argv, void *user) { /* ^C, once */
    (void)argc, (void)argv;
    if (!++*(int *)user) ash_i_signal(ash_call_shell(c), T_INT);
    return 0;
}
static void edges(void) {
    /* what a script does before PS4 brings a ^C, how it ends, what it says */
    static const struct {
        const char *first;
        int st;
        const char *out;
    } RAISE[] = {{"", 130, ""}, {"trap 'echo T; exit 3' INT", 3, "T\n"}, {"trap 'echo T' INT", 0, "T\nafter\n"}, {"trap '' INT", 0, "after\n"}};
    static const char *const READ[] = {"cat", "cat -A", "tee", "tee nosuch/a", "head -n 9", "head -c -1", "tail -n 1", "tail -c +2", "wc", "wc -m", "wc -l", "grep b", "grep -c x", "grep -r b -",
        "sort", "uniq", "cut -c 1", "tr a b", "cmp - <(printf 'b\\nab\\342\\202c')", "cmp <(printf 'b\\nab\\342\\202c') -", "diff - /dev/null", "sed p", "sed -n '$p'", "xargs echo", "sha256sum", "crc32", "gzip -c", "zstd -c", "zcat -f"};
    static const char *const TIME[] = {"999999999999999999999d", "2300000001", "9223372036", "106751d", "99999999h", "999999999999m"};
    static const char *const BIG[] = {"(a{32767}){32767}", "((a{1000}){1000}){1000}", "(a{0,32767}){0,32767}", "(((a{255}){255}){255}){255}", "((a*){32767,}){32767,}", "(a|b){32767}{32767}", "((((a{2}){200}){200}){200}){200}"};
    static const char *const JOIN[] = {" && a == a", " || a == b", " && ! a == b", " || ! a == a"};
    ash_opts o = opts_of(0);
    ash_shell *sh;
    ash_mem m;
    ash_io io;
    size_t i, k;
    int64_t ns, t;
    /* an error while reading: every tool ends, says so once and fails */
    for (i = 0; i < COUNT(READ); i++) {
        static const char WHY[] = "Input/output error";
        feed f;
        int st;
        const char *p;
        memset(&f, 0, sizeof f);
        io.ctx = &f, io.read = breaks, io.write = listens;
        CHECK(ash_open(&sh, &o) == 0 && ash_set_io(sh, &io) == 0);
        st = ash_eval(sh, READ[i], ASH_NTS);
        p = strstr(f.err, WHY);
        if (!CHECK(st > 0 && p && !strstr(p + 1, WHY))) printf("%s: %d %s\n", READ[i], st, f.err);
        ash_close(sh);
    }
    /* a time is never too long to be added to another */
    for (i = 0; i < COUNT(TIME); i++) CHECK(ash_i_duration(TIME[i], &ns) && ns > NS_IN_S && ns <= INT64_MAX / 4 && ash_i_until(ns) > ash_i_mono() + NS_IN_S);
    CHECK(ash_i_until(INT64_MAX / 2) == INT64_MAX / 2);
    IS(run(0, "timeout 0.02 sleep 999999d infinity 999999d 999999d 999999d 999999d; echo $?; read -t 999999999999d x <<< a; echo $x; timeout 999999999999d true; echo $?", NULL), 0, "124\na\n0\n");
    /* the last index an array has is INT64_MAX - 1: there is always one behind it */
    IS(run(0, "a=([9223372036854775807]=x); echo never", NULL), 1, "");
    IS(run(0, "a[9223372036854775807]=x; echo never", NULL), 1, "");
    IS(run(0, "a=([9223372036854775806]=x y); echo never", NULL), 1, "");
    IS(run(0, "a[9223372036854775806]=x; echo ${!a[@]} ${a[-1]} ${#a[@]}; a+=(y); echo never", NULL), 1, "9223372036854775806 x 1\n");
    IS(run(0, "a=(1 2 3); a[-3]=z; ((a[9223372036854775807]=1)); ((a[-4]=1)); echo ${a[@]} ${a[9223372036854775807]} $((a[-1]))", NULL), 0, "z 2 3 3\n");
    IS(run(0, "a[-1]=x; echo never", NULL), 1, "");
    /* from the end: as far as the first element and no further, wherever an index may be; the words are those of Bash */
    IS(run(0, "exec 2>&1; a=({1..16}); unset 'a[-17]'; echo $? ${#a[@]}; unset 'a[-32]' 'a[-16]' 'a[-9223372036854775807]'; echo $? ${#a[@]} ${!a[@]}", NULL), 0,
       "t: line 1: unset: [-17]: bad array subscript\n1 16\nt: line 1: unset: [-32]: bad array subscript\nt: line 1: unset: [-9223372036854775807]: bad array subscript\n1 15 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15\n");
    IS(run(0, "exec 2>&1; a=([3]=x [9]=y); for i in -2 -11 -20 -10 -4 -7; do unset \"a[$i]\"; echo $? ${!a[@]}; done; unset 'a[-1]'; echo $? ${#a[@]}", NULL), 0,
       "0 3 9\nt: line 1: unset: [-11]: bad array subscript\n1 3 9\nt: line 1: unset: [-20]: bad array subscript\n1 3 9\n0 3 9\n0 3 9\n0 9\n0 0\n");
    IS(run(0, "exec 2>&1; a=x; for i in -1 -2 1; do unset \"a[$i]\"; echo $? $a; done; unset 'a[0]'; echo $? ${a-gone}; unset 'a[-1]'; echo $?; readonly r=(1); unset 'r[-5]'", NULL), 1,
       "t: line 1: unset: a: not an array variable\n1 x\nt: line 1: unset: a: not an array variable\n1 x\nt: line 1: unset: a: not an array variable\n1 x\n0 gone\n0\nt: line 1: unset: r: cannot unset: readonly variable\n");
    IS(run(0, "a=({1..16}); for ((i=1;i<50;i++)); do [[ -v a[-$i] ]] && ((v++)); [ \"${a[-$i]}\" ] && ((g++)); ((${#a[-$i]} && l++)); (a[-$i]+=x) && ((p++)); ((a[-$i])) && ((n++)); done 2>/dev/null; echo $v $g $l $p $n ${#a[@]}", NULL), 0,
       "16 16 16 16 16 16\n");
    /* a name in a variable is one, or all digits */
    IS(run(0, "exec 2>&1; set -- one two; a=(p q); for r in '1[0]' 1junk '@[0]' 'a[1' '1[' 2 02 @ 'a[1]' 'a[-1]' 7; do (echo \"${!r-none}\"); done", NULL), 0,
       "t: line 1: 1[0]: invalid variable name\nt: line 1: 1junk: invalid variable name\nt: line 1: @[0]: invalid variable name\nt: line 1: a[1: invalid variable name\nt: line 1: 1[: invalid variable name\ntwo\ntwo\none two\nq\nq\nnone\n");
    /* PS4: what goes wrong in it is not the end; a signal meanwhile is not lost */
    IS(run(0, "PS4='${nosuch?boom} '; set -x; echo hi; set -u; PS4='$nosuch '; echo there; PS4='${a:b:c:d} '; echo end", NULL), 0, "hi\nthere\nend\n");
    for (i = 0; i < COUNT(RAISE); i++) {
        run_t r;
        int n = -1;
        o = opts_of(ASH_SANDBOX);
        memset(&r, 0, sizeof r);
        ash_io_memory(&io, &r.m);
        if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io) && !ash_register_builtin(sh, "raise", host_raise, &n) && !ash_eval(sh, RAISE[i].first, ASH_NTS))) return;
        r.st = ash_eval(sh, "pad=$(printf '%02000d' 0); PS4='$(raise)$pad '; set -x; n=1; set +x; echo after", ASH_NTS);
        CHECK(sh->fam->ended_by == (i ? 0 : T_INT) && !sh->in_trap);
        ash_close(sh);
        IS(r, RAISE[i].st, RAISE[i].out);
    }
    /* no number is that of a <( ) */
    IS(run(0, "f() { for u in bogus -1 10 19 99999999999999999999 ''; do read -u \"$u\" x 2>/dev/null; echo -n $?; done; cat ${10}; read -u 3 x 3<<< y; echo $x; }; f <(:) <(:) <(:) <(:) <(:) <(:) <(:) <(:) <(:) <(echo last)", NULL), 0, "111111last\ny\n");
    IS(run(0, "mktemp -u 'dirXXX\\no' >/dev/null 2>&1; echo $?; mktemp -u --suffix='\\evil' tXXX >/dev/null 2>&1; echo $?; mktemp -u dirXXX/no 2>/dev/null; echo $?; mktemp -u --suffix=/evil tXXX 2>/dev/null; echo $?", NULL), 0, ASH_WIN ? "1\n1\n1\n1\n" : "0\n0\n1\n1\n");
    /* links that lead back. GNU diff goes on until both sides do, du says nothing; to end there and to say so is what was asked for */
    {
        run_t r = run(0, "mkdir k; ln -s . k/self 2>/dev/null", NULL);
        const int links = !r.st;
        ash_mem_free(&r.m);
        CHECK(links || ASH_WIN);
        if (links) {
            t = ash_i_mono();
            IS(run(0, "exec 2>&1; cd k; mkdir -p a b/sub c d/x; echo same | tee a/f b/f b/sub/f c/f >/dev/null; ln -s . a/sub; ln -s x d/y; diff -r a b; echo $?; diff -r b a; echo $?; diff -rN c a; echo $?; diff -r d d; echo $?; "
                      "mkdir -p g/{0..22} l; for i in {0..21}; do ln -s ../$((i+1)) g/$i/p; ln -s ../$((i+1)) g/$i/q; done; ln -s . l/p; ln -s . l/q; diff -r l g/0; echo $?; diff -r g/0 l 2>&1 | wc -l", NULL), 0,
               "diff: a/sub: recursive directory loop\n2\ndiff: a/sub: recursive directory loop\n2\ndiff: a/sub: recursive directory loop\n2\n0\ndiff: l/p: recursive directory loop\ndiff: l/q: recursive directory loop\n2\n2\n");
            CHECK(ms_since(t) < 1500 * SLOW);
            IS(run(0, "exec 2>&1; cd k; mkdir u u/s; ln -s .. u/s/up; echo 1 >u/f; du -L u >/dev/null; echo $?; du -aL u 2>/dev/null | cut -f 2; for x in '-L d' '-L d/x d/y' u; do du $x >/dev/null; echo $?; done", NULL), 0,
               "du: u/s/up: recursive directory loop\n1\nu/f\nu/s\nu\n0\n0\n0\n");
            IS(run(0, "cd k; mkdir -p o m/s; echo 1 | tee o/f m/s/f >/dev/null; ln -s ../o m/o; ln -s nosuch m/dead; ln -s . m/me; chmod 640 o/f; chmod 750 o; chmod -R 700 m; echo $?; ln -s m n; chmod -R u-w,g=x n; echo $?; chmod -R u+w m", NULL), 0, "0\n0\n");
#ifdef UNTYPED
            A_SET(&g_untyped, 1);
            IS(run(0, "cd k; chmod -R 710 m 2>&1; echo $?; find m | wc -l; grep -r 1 m; ls -F m; cp -r m m2; find m2 -type l | wc -l; rm -r m2; ls o", NULL), 0, "0\n6\nm/s/f:1\ndead@\nme@\no@\ns/\n3\nf\n");
            A_SET(&g_untyped, 0);
#endif
#if !ASH_WIN
            IS(run(0, "cd k; stat -c '%a %n' o o/f m m/s m/s/f; (umask 077; echo x >new; ln -s to way; echo y >way); (umask 0; echo z >>way; echo z >>new); (umask 077; set -C; echo n >new) 2>/dev/null; echo $?; stat -c '%a %n' new to; cat to", NULL), 0,
               "750 o\n640 o/f\n710 m\n710 m/s\n710 m/s/f\n1\n600 new\n600 to\ny\nz\n");
#endif
        }
        IS(run(0, "rm -r k; ls", NULL), 0, "");
    }
    IS(run(0, "a=(1 2 3); echo \"<${a[@]:9223372036854775807:1}><${a[@]:1:9223372036854775807}>\"; s=abc; echo \"<${s:9223372036854775807:9223372036854775807}><${s:1:9223372036854775807}><${s: -9223372036854775807}>\"", NULL), 0, "<><2 3>\n<><bc><>\n");
    /* a repetition of repetitions: an error, and at once */
    for (i = 0; i < COUNT(BIG); i++) {
        char s[200];
        t = ash_i_mono();
        snprintf(s, sizeof s, "[[ aaa =~ %s ]]; echo $?; echo aaa | grep -cE '%s'; echo $?", BIG[i], BIG[i]);
        IS(run(ASH_SANDBOX, s, NULL), 0, "2\n2\n");
        CHECK(ms_since(t) < 1000 * SLOW);
    }
    /* [[ ]] takes no stack for what is in a row, on the small one of a pipeline either; and its parts count as steps */
    for (i = 0; i < COUNT(JOIN); i++) {
        enum { N = 40000 };
        const size_t n = strlen(JOIN[i]);
        char *const s = (char *)malloc(N * n + 100);
        if (!CHECK(s != NULL)) return;
        strcpy(s, i & 1 ? "[[ a == b" : "[[ a == a");
        for (k = 0; k < N; k++) memcpy(s + 9 + k * n, JOIN[i], n);
        strcpy(s + 9 + N * n, " ]] && echo yes | cat");
        IS(run(0, s, NULL), i & 1, i & 1 ? "" : "yes\n");
        memmove(s + 6, s, 9 + N * n);
        memcpy(s, "echo |", 6);
        strcpy(s + 15 + N * n, " ]]");
        IS(run(0, s, NULL), i & 1, "");
        o = opts_of(ASH_SANDBOX), o.max_steps = N / 2;
        IS(run_with(&o, s, NULL), ASH_ERR_LIMIT, "");
        free(s);
    }
    /* names that are none. Bash says nothing about the first three; to say so is what was asked for */
    IS(run(0, "a=(keep second); for n in 'a[]' '123[0]' '[]' 'a[0' 'a[0]x' 'a]'; do unset \"$n\" 2>/dev/null; echo -n $?; done; echo ${a[@]}; unset 'a[-1]'; echo ${a[@]}; unset 'a[@]'; echo ${#a[@]}", NULL), 0, "111111keep second\nkeep\n0\n");
    IS(run(0, "a=(1 2); for n in 'a[' 'a[@]junk' 'a[]' 'a[0]x' '123[0]' '[0]' 'a[0' 'a[5]' 'a[@' '' 'a[1]' 'a[@]' 'a[*]' 'a[-1]' 'a[1-1]'; do test -v \"$n\"; echo -n $?; [[ -v $n ]]; echo -n $?; done", NULL), 0, "11111111111111111111" "0000000000");
    /* a name that is empty is no file that is not there. GNU takes it for one with -r; to refuse it is what was asked for */
    IS(run(0, "mkdir p; echo x >p/f; for a in -r -rN -N; do diff $a '' p 2>/dev/null; echo $?; diff $a p '' 2>/dev/null; echo $?; diff $a '' '' 2>/dev/null; echo $?; done; diff -rN p q >/dev/null; echo $?; rm -r p", NULL), 0, "2\n2\n2\n2\n2\n2\n2\n2\n2\n1\n");
    /* no arguments at all, not even a name */
    {
        char *none[1] = {NULL}, **const v = ash_i_argv(none, -1);
        ash_params *const p = ash_i_params(none, -1);
        CHECK(v && !v[0] && p && !p->n && !p->v[0]);
        ash_i_free(v);
        if (p) ash_i_free(p->v);
        ash_i_free(p);
        o = opts_of(ASH_SANDBOX);
        memset(&m, 0, sizeof m);
        ash_io_memory(&io, &m);
        m.in = "echo $#", m.in_n = 7;
        if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io))) return;
        CHECK(!ash_i_sh(sh, 0, none) && !strcmp(m.out, "0\n"));
        /* what the host allows may shrink below what there is */
        m.out_n = 0, m.max = 1024;
        CHECK(!ash_eval(sh, "printf '%0512d' 0", ASH_NTS) && m.out_n == 512 && !m.cut);
        m.max = 256;
        CHECK(ash_eval(sh, "printf '%02048d' 0", ASH_NTS) && m.out_n == 512 && m.cut);
        m.out_n = m.err_n = 0, m.cut = 0;
        CHECK(!ash_eval(sh, "printf '%0256d' 0", ASH_NTS) && m.out_n == 256 && !m.cut);
        CHECK(ash_eval(sh, "echo", ASH_NTS) && m.out_n == 256 && m.cut);
        ash_close(sh);
        ash_mem_free(&m);
    }
    /* directories inside each other: 256 and no more; what is deeper is said to be, and can be reached from inside */
    IS(run(0, "d=$(printf 'd/%.0s' {1..150}); mkdir -p t/$d$d && echo made; for c in 'find t' 'ls -R t' 'grep -r x t' 'cp -r t u' 'du t' 'rm -r t' 'chmod -R 755 t' 'diff -r t t/'; do [[ $($c 2>&1 >/dev/null) = *'File name too long'* ]] || echo $c; done; cd t/$d; rm -r d; cd ../../../../..; cd - >/dev/null; pwd | wc -c", NULL), 0, NULL);
    IS(run(0, "rm -r t u && ls", NULL), 0, "");
}

/* ------------------------------------------------------------------ restricted */

static void restricted(void) {
    static const char *const W[] = {"echo x >f", "echo x >>f", "echo x >|f", ": <>f", "rm keep", "rm -rf .", "mv keep k2", "cp keep k2", "ln -s keep k2", "ln keep k2", "touch f", "touch keep", "mkdir d", "rmdir empty", "chmod 000 keep",
                                      "mktemp", "echo x | tee f >/dev/null", "sed -i s/a/b/ keep", "gzip keep", "gzip -k keep", "zstd keep", "sort -o f keep", "uniq keep f", "find . -name keep -delete", "PATH=/x", "unset PATH", "PATH=/x true", "export PATH=/x", "declare +r PATH; PATH=/x", "for PATH in /x; do echo; done", "read PATH <<< /x", "read -a PATH <<< /x", "printf -v PATH /x", "((PATH=1))", "getopts a PATH -a", "unset 'PATH[0]'", "PATH=(/x)", "PATH[0]=/x", "PATH+=:/x",
                                      "env PATH=/x echo", "env -u X PATH=/x ls", "echo x | xargs env PATH=/x echo", "exec env PATH=/x echo", "\"$SELF\" --argv", "exec \"$SELF\" --argv",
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
        CHECK(!strcmp(ash_get_var(sh, "PATH"), "/none"));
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
    /* a script starts with the exported variables alone, and PATH stays what it is */
    o.allow = NULL;
    if (CHECK(!ash_open(&sh, &o) && !ash_eval(sh, "readonly r=1 PATH; v=2; export e=3", ASH_NTS))) {
        ash_shell *const s = ash_i_fork(sh);
        if (CHECK(s != NULL)) {
            ash_set_io(sh, &(ash_io){NULL, NULL, NULL});
            ash_i_clean(s);
            CHECK(!ash_i_get(s, "r") && !ash_i_get(s, "v") && !strcmp(ash_i_get(s, "e"), "3"));
            CHECK(ash_i_set(s, "PATH", "/x") && !strcmp(ash_i_get(s, "PATH"), "/none"));
            ash_i_unfork(s);
        }
        ash_close(sh);
    }
    IS(run(ASH_SANDBOX, "cat </dev/tty 2>/dev/null; echo $?; echo x 2>/dev/null >/dev/tty; echo $?; cat <CONIN$ 2>/dev/null; echo $?", NULL), 0, "1\n1\n1\n");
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
#if !ASH_WIN
/* a subshell with a umask of its own starts programs with it, whatever others do meanwhile */
static void mask_work(void *p) {
    worker *const w = (worker *)p;
    char want[20], script[600];
    int i;
    for (i = 0; i < 3; i++) {
        run_t r;
        if (w->no) snprintf(script, sizeof script, "for i in {1..15}; do (umask 0%d7; '%s' --umask); done | sort -u", w->no, g_self), snprintf(want, sizeof want, "%d7\n", w->no);
        else snprintf(script, sizeof script, "for i in {1..15}; do '%s' --umask; done | sort -u", g_self), snprintf(want, sizeof want, "22\n");
        r = run(0, script, NULL);
        if ((r.st || strcmp(out_of(&r), want)) && !w->bad++) printf("umask: %d %s %s\n", r.st, out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
    }
    A_ADD(w->left, -1);
}
#endif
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
#if !ASH_WIN
    {
        const mode_t was = umask(022);
        for (i = 0, left = N; i < N; i++) {
            w[i].no = i, w[i].left = &left, w[i].bad = 0;
            if (!CHECK(!ash_i_thread(mask_work, &w[i]))) A_ADD(&left, -1);
        }
        while (A_GET(&left)) ash_mem_free(&(ash_mem){0});
        for (i = 0; i < N; i++) CHECK(!w[i].bad);
        CHECK(umask(was) == 022);
    }
#endif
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
    "printf 'ab\\342\\202' | wc -m; printf 'one\\ntwo\\nthree four\\n' >s; grep -x -e one -e 't.*o' s; grep -wc 'four\nx' s; grep -vxF one s; echo plain | zcat -f; rm s",
    "echo b >s2; echo a >s1; v='hello World'; pre_x=1; pre_y=2; echo ${v^^} ${v^} ${!pre_*}; echo s[12]; x=$(<s1); echo $x; a=(1); [ -v 'a[0]' ] && echo set; ls s2 s1; ls -l s1 s2 | wc -l; while read x; do echo $x; done <<<$'p\\nq'; rm s1 s2",
    "echo 'a&b' >s1; sed -e 's/&/<&>/;s/a/x/' -e 'r s1' s1; stat -c '%s %F' s1; printf '%q %05d %b|' 'x y' 7 'a\\tb'; seq -w 8 10; [ $(readlink -f s1) ] && echo y; find s1 -regex '.*1'; trap 'echo E' ERR; false; echo z | tee nosuch/a; echo z | uniq; rm s1",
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
    } PARTS[] = {{"api", api}, {"limits", limits}, {"hostile", hostile}, {"cancelling", cancelling}, {"closing", closing}, {"edges", edges}, {"restricted", restricted}, {"arguments", arguments}, {"side_by_side", side_by_side}, {"interrupted", interrupted}, {"memory", memory}};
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
#if !ASH_WIN
    if (argc > 1 && !strcmp(argv[1], "--umask")) return printf("%o\n", (unsigned)umask(0)) < 0;
#endif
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
