/*
 * test_sh.c - the library from the inside: the API, limits, hostile input, cancelling, restricted
 * shells, arguments of other programs, many shells at once, and every single allocation failing.
 * Built with -DASH_TRACK_ALLOC, which counts allocations and lets the nth one fail.
 *   test_sh [PART]   everything, or one part of it, in a directory it makes below the current one and removes again
 *   test_sh --argv   prints its other arguments in hexadecimal, one a line (what the test itself runs)
 *   test_sh --console  the part `hidden` on the console it was given, into the file `console`
 *   test_sh --sleep  runs for 20 seconds; --umask prints the umask it was started with
 */
#define _XOPEN_SOURCE 700 /* posix_openpt */
#include "ash_internal.h"

#include <stdio.h>
#include <stdlib.h>
#if ASH_WIN
#include <windows.h>

#include <shellapi.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* the program: what it does when there is not enough of something */
#define main cli_main
#define run cli_run
#include "../src/ash_cli.c"
#undef main
#undef run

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
            CHECK(best < (n == 50 ? 5 : 250) * SLOW);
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

/* A hundred thousand of something in a row: an answer or an error, never the end of the stack, which is that of a stage of a
 * pipeline here. And to read them counts. */
static void long_programs(void) {
    static const struct {
        const char *tool, *before, *each, *after, *out;
    } MANY[] = {
        {"jq -nf p", "null", "//null", "//7", "7\n0\n"}, {"jq -nf p", "0", "//0", "", "0\n0\n"}, {"jq -nf p", "1", "|.", "", "1\n0\n"}, {"jq -nf p", "[1", ",1", "]|length", "100001\n0\n"},
        {"jq -nf p", "1", "+1", "", "100001\n0\n"}, {"jq -nf p", "1", " and 1", "", "true\n0\n"}, {"jq -nf p", ".", "[0]", "", "null\n0\n"}, {"jq -nf p", ".a", "?", "", "null\n0\n"}, {"jq -nf p", "", "def f:1;", "f", "1\n0\n"},
        {"jq -nf p", "if 1 then 2", " elif 1 then 1", " end", "2\n0\n"}, {"jq -nf p", "0", "//(0", "", "3\n"}, {"jq -nf p", "", "(", "", "3\n"}, {"jq -nf p", "", "[", "", "3\n"}, {"jq -nf p", "", "{a:", "", "3\n"}, {"jq -nf p", "", "-", "1", "3\n"},
        {"jq -nf p", "", "try ", "1", "3\n"}, {"jq -nf p", "", "if 1 then ", "", "3\n"}, {"jq -nf p", "", "1 as $x|", "1", "3\n"}, {"jq -nf p", "", "def f:", "", "3\n"}, {"jq -nf p", "", "reduce 1 as $x(0;", "", "3\n"}, {"jq -nf p", "", ".[", "", "3\n"},
        {"jq -nf p", "", "\"\\(", "", "3\n"}, {"jq -nf p", ".", "|=(.", "", "3\n"}, {"jq -nf p", "", "map(", "", "3\n"},
        {"awk -f p", "BEGIN { print length(1", " 1", ") }", "100001\n0\n"}, {"awk -f p", "BEGIN { print 1", "+1", " }", "100001\n0\n"}, {"awk -f p", "BEGIN { print 1", "&&1", " }", "1\n0\n"}, {"awk -f p", "", ";", "BEGIN { print 1 }", "1\n0\n"},
        {"awk -f p", "BEGIN { x = ", "(", "", "2\n"}, {"awk -f p", "BEGIN { x = ", "-", "1 }", "2\n"}, {"awk -f p", "BEGIN { x = ", "!", "1 }", "2\n"}, {"awk -f p", "BEGIN { x = ", "2^", "1 }", "2\n"}, {"awk -f p", "BEGIN { ", "x = ", "1 }", "2\n"},
        {"awk -f p", "BEGIN { x = ", "1?1:", "1 }", "2\n"}, {"awk -f p", "BEGIN ", "{", "", "2\n"}, {"awk -f p", "BEGIN { ", "if (1); else ", "; }", "2\n"}, {"awk -f p", "BEGIN { ", "while (0) ", "; }", "2\n"}, {"awk -f p", "BEGIN { x = ", "$", "1 }", "2\n"},
        {"awk -f p", "BEGIN { x", "[x", "", "2\n"}, {"awk -f p", "BEGIN { ", "getline <", "\"x\" }", "2\n"}, {"awk -f p", "BEGIN { x = ", "length(", "", "2\n"}, {"awk -f p", "BEGIN { x ~ /a", "*", "/ }", "2\n"}, {"awk -f p", "BEGIN { x ~ /", "(a|", "/ }", "2\n"},
        {"grep -cEf p p", "a", "|a", "", "1\n0\n"}, {"grep -cEf p p", "a", "*", "", "2\n"}, {"grep -cEf p p", "", "(", "", "2\n"}, {"grep -cEf p p", "", "(a|", "", "2\n"},
        {"rg -cf p p", "a", "|a", "", "1\n0\n"}, {"rg -cf p p", "a", "*", "", "2\n"}, {"rg -cf p p", "", "(", "", "2\n"}, {"rg -cf p p", "", "(?:a|", "", "2\n"}};
    enum { TIMES = 100000 };
    char *const s = (char *)malloc(20 * TIMES + 100), *e, script[200];
    size_t i, k;
    ash_opts o = opts_of(0);
    if (!CHECK(s != NULL)) return;
    for (i = 0; i < COUNT(MANY); i++) {
        const size_t n = strlen(MANY[i].each);
        const int64_t t = ash_i_mono();
        run_t r;
        e = s + sprintf(s, "%s", MANY[i].before);
        for (k = 0; k < TIMES; k++, e += n) memcpy(e, MANY[i].each, n);
        strcpy(e, MANY[i].after);
        IS(run(0, "cat >p", s), 0, "");
        snprintf(script, sizeof script, "%s 2>/dev/null | cat; echo ${PIPESTATUS[0]}", MANY[i].tool);
        r = run(0, script, NULL);
        if (!CHECK(r.st == 0 && !strcmp(out_of(&r), MANY[i].out) && ms_since(t) < 5000 * SLOW)) printf("%s: %s%s...: %d, %.100s, %d ms\n", MANY[i].tool, MANY[i].before, MANY[i].each, r.st, out_of(&r), (int)ms_since(t));
        ash_mem_free(&r.m);
        if (strlen(MANY[i].out) == 2) continue; /* they end where they are too deep */
        o.max_steps = 100;
        snprintf(script, sizeof script, "%s", MANY[i].tool);
        IS(run_with(&o, script, NULL), ASH_ERR_LIMIT, NULL);
        if (*MANY[i].tool != 'j') continue;
        o.max_steps = 5000; /* reading what is wrong only at its end counts as well: it takes fewer to read the file */
        strcpy(e, ")");
        IS(run(0, "cat >p", s), 0, "");
        IS(run_with(&o, script, NULL), ASH_ERR_LIMIT, NULL);
    }
    free(s);
    /* many a [ that nothing ends: what looks for the end of each of them counts, and ends */
    for (i = 0; i < 3; i++) {
        static const char *const OPEN[] = {"$v", "[${v//[[][[]/[:}", "${v//[[]/[\\\\]}"}; /* [[[[  [[:[:  [\][\] */
        static const char *const LOOK[] = {"case $v in *$c) ;; esac", "[[ $v == *$c*x ]]", ": ${v//$c/}", ": ${v##*$c}", ": ${v%%$c*}", ": $c", "sed \"/$c/p\"", "sed \"s/$c/x/\"", "awk \"BEGIN { x ~ /$c/ }\"", "find . -name \"$c\"", "rg --files -g \"$c\""};
        for (k = 0; k < COUNT(LOOK); k++) {
            const int64_t t = ash_i_mono();
            run_t r;
            snprintf(script, sizeof script, "printf -v v %%05000d 0; v=${v//0/[}; c=%s; %s", OPEN[i], LOOK[k]);
            r = run(0, script, NULL);
            if (!CHECK(r.st >= 0 && ms_since(t) < 5000 * SLOW)) printf("%s: %d, %d ms\n", script, r.st, (int)ms_since(t));
            ash_mem_free(&r.m);
        }
    }
    o.max_steps = 20000;
    IS(run_with(&o, "printf -v v %050000d 0; v=${v//0/[}; case $v in *$v) ;; esac", NULL), ASH_ERR_LIMIT, NULL);
    IS(run_with(&o, "printf -v v %050000d 0; v=${v//0/[}; sed \"/$v/p\"", NULL), ASH_ERR_LIMIT, NULL);
    IS(run(0, "rm p", NULL), 0, "");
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
static ptrdiff_t slow_read(void *ctx, void *p, size_t n) { /* a host that waits for somebody to type */
    (void)p, (void)n;
    while (!A_GET((int32_t *)ctx)) {
    }
    return 0;
}
static int slow_write(void *ctx, int fd, const void *p, size_t n) { return (void)ctx, (void)fd, (void)p, (void)n, 0; }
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
    for (i = 0; i < 300; i++) { /* it is closed while ash_cancel has not yet returned */
        canceller c;
        if (!CHECK(!ash_open(&c.sh, &o))) return;
        c.after = 0, c.done = 0;
        if (!CHECK(!ash_i_thread(cancel_main, &c))) A_SET(&c.done, 1), ash_cancel(c.sh);
        CHECK(ash_eval(c.sh, "while :; do :; done", ASH_NTS) == ASH_ERR_CANCELLED);
        ash_close(c.sh);
        while (!A_GET(&c.done)) {
        }
    }
    for (i = 0; i < 2; i++) { /* what waits in a function of the host's is not waited for */
        int32_t typed = 0;
        ash_shell *sh;
        canceller c;
        int64_t t;
        io.ctx = &typed, io.read = slow_read, io.write = slow_write;
        if (!CHECK(!ash_open(&sh, &o))) return;
        CHECK(!ash_set_io(sh, &io) && !ash_set_var(sh, "SELF", g_self, 0));
        c.sh = sh, c.after = 60000000, c.done = 0;
        t = ash_i_mono();
        if (CHECK(!ash_i_thread(cancel_main, &c))) {
            CHECK(ash_eval(sh, i ? "cat | cat >/dev/null & sleep 100" : "\"$SELF\" --sleep", ASH_NTS) == ASH_ERR_CANCELLED);
            CHECK(ms_since(t) < 3000 * SLOW); /* a loaded Windows takes a second and more to start and end a program; one that is not told to end has three seconds more */
            while (!A_GET(&c.done)) {
            }
        }
        CHECK(ash_eval(sh, "x=$(echo on)", ASH_NTS) == 0 && !strcmp(ash_get_var(sh, "x"), "on"));
        A_SET(&typed, 1);
        ash_close(sh);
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

/* ------------------------------------------------------------------ read -s: a real terminal, on which nothing is to be seen */

#if ASH_WIN /* the console of a process of its own, which has no window: --console */
#define TTY_NAME "/dev/tty"
static HANDLE g_keys, g_screen;
static DWORD g_was;
static int tty_open(void) {
    g_keys = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    g_screen = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    return g_keys != INVALID_HANDLE_VALUE && g_screen != INVALID_HANDLE_VALUE && GetConsoleMode(g_keys, &g_was) && g_was & ENABLE_ECHO_INPUT && g_was & ENABLE_LINE_INPUT;
}
static int tty_echoes(void) {
    DWORD m = 0;
    return !GetConsoleMode(g_keys, &m) || m & ENABLE_ECHO_INPUT;
}
static int tty_as_before(void) {
    DWORD m = 0;
    return GetConsoleMode(g_keys, &m) && m == g_was;
}
static int tty_keys(const WCHAR *s, size_t len) {
    for (; len--; s++) {
        INPUT_RECORD r[2];
        DWORD n;
        memset(r, 0, sizeof r);
        r[0].EventType = r[1].EventType = KEY_EVENT;
        r[0].Event.KeyEvent.bKeyDown = TRUE;
        r[0].Event.KeyEvent.wRepeatCount = r[1].Event.KeyEvent.wRepeatCount = 1;
        r[0].Event.KeyEvent.uChar.UnicodeChar = r[1].Event.KeyEvent.uChar.UnicodeChar = *s;
        r[0].Event.KeyEvent.wVirtualKeyCode = r[1].Event.KeyEvent.wVirtualKeyCode = *s == '\r' ? VK_RETURN : *s == 30 ? '6' : 0;
        if (!WriteConsoleInputW(g_keys, r, 2, &n) || n != 2) return 0;
    }
    return 1;
}
static int tty_type(const char *s) {
    WCHAR w[200];
    size_t n = 0;
    for (; *s && n < COUNT(w); s++) w[n++] = (WCHAR)(uint8_t)*s;
    return tty_keys(w, n);
}
static int tty_seen(char *s, int max) { /* what the screen shows, without blanks; it is empty then, and nothing is typed any more */
    WCHAR w[2000];
    const COORD top = {0, 0};
    DWORD n = 0, i;
    int k = 0;
    ReadConsoleOutputCharacterW(g_screen, w, COUNT(w), top, &n);
    for (i = 0; i < n; i++)
        if (w[i] != ' ' && w[i] && k < max - 1) s[k++] = (char)w[i];
    s[k] = 0;
    FillConsoleOutputCharacterW(g_screen, ' ', COUNT(w), top, &n);
    SetConsoleCursorPosition(g_screen, top);
    FlushConsoleInputBuffer(g_keys);
    return k;
}
static void a_moment(void) { Sleep(1); }
#else
#define TTY_NAME g_tty
static char g_tty[64];
static int g_far = -1, g_near = -1; /* the end that types and sees; that of the shell */
static struct termios g_was;
static int tty_open(void) {
    const char *name;
    if (g_near >= 0) close(g_near);
    g_far = posix_openpt(O_RDWR | O_NOCTTY);
    if (g_far < 0 || grantpt(g_far) || unlockpt(g_far) || !(name = ptsname(g_far)) || strlen(name) >= sizeof g_tty) return 0;
    strcpy(g_tty, name);
    g_near = open(g_tty, O_RDWR | O_NOCTTY);
    return g_near >= 0 && !fcntl(g_far, F_SETFL, O_NONBLOCK) && !tcgetattr(g_near, &g_was) && g_was.c_lflag & ECHO && g_was.c_lflag & ICANON;
}
static int tty_echoes(void) {
    struct termios m;
    return tcgetattr(g_near, &m) || m.c_lflag & ECHO;
}
static int tty_as_before(void) {
    struct termios m;
    return !tcgetattr(g_near, &m) && (m.c_lflag & ECHO) != 0 && m.c_lflag == g_was.c_lflag && m.c_iflag == g_was.c_iflag && m.c_oflag == g_was.c_oflag && !memcmp(m.c_cc, g_was.c_cc, sizeof m.c_cc);
}
static int tty_type(const char *s) { return write(g_far, s, strlen(s)) == (ptrdiff_t)strlen(s); }
static void a_moment(void) { poll(NULL, 0, 1); }
static int tty_seen(char *s, int max) { /* all of it: the system shows what is typed in its own time, but before what is written now */
    const int64_t until = ash_i_mono() + 5000000000;
    int n = 0, end = -1;
    if (write(g_near, "\036", 1) == 1) {
        while (end < 0 && n < max - 1 && ash_i_mono() < until) {
            const ptrdiff_t k = read(g_far, s + n, (size_t)(max - 1 - n));
            if (k <= 0) a_moment();
            else if (memchr(s + n, '\036', (size_t)k)) end = (int)((char *)memchr(s + n, '\036', (size_t)k) - s);
            if (k > 0) n += (int)k;
        }
        if (CHECK(end >= 0)) n--, memmove(s + end, s + end + 1, (size_t)(n - end));
    }
    s[n] = 0;
    tcflush(g_near, TCIFLUSH);
    return n;
}
#endif

typedef struct typist {
    ash_shell *sh;
    const char *keys;
    int then;            /* 'c': cancels; 'i': interrupts; 'x': the terminal goes away; 'v': does not wait until it shows nothing */
    int32_t over, *left; /* over: it need not wait any more */
    int saw, bad;        /* the terminal showing nothing; it could not type */
} typist;
static void typist_main(void *p) {
    typist *const t = (typist *)p;
    const int64_t until = ash_i_mono() + 5000000000;
    while (t->then != 'v' && !A_GET(&t->over) && tty_echoes() && ash_i_mono() < until) a_moment();
    if (!A_GET(&t->over)) {
        t->saw = !tty_echoes();
        if (t->then != 'x') t->bad = !tty_type(t->keys);
        if (t->then == 'c' || t->then == 'i') { /* once what was typed has been read, or some of it */
            a_moment();
            if (t->then == 'c') ash_cancel(t->sh);
            else ash_i_signal(t->sh, T_INT);
        }
#if !ASH_WIN
        if (t->then == 'x') close(g_far);
#endif
    }
    A_ADD(t->left, -1);
}
static int host_as_before(ash_call *c, int argc, char **argv, void *user) { /* whether the terminal is as it was */
    (void)argc, (void)argv, (void)user;
    return ash_call_write(c, tty_as_before() ? "back " : "LEFT ", 5);
}
/* fail >= 0: that allocation of the script. How the script ended, what it printed; 1: the typist saw the terminal show nothing */
static int hidden_run(const char *script, const char *keys, int then, int64_t fail, int max_steps, int *st, char *out, size_t size, char *seen, int seen_max) {
    ash_opts o = opts_of(0);
    ash_mem m;
    ash_io io;
    typist t;
    int32_t left = 1;
    memset(&m, 0, sizeof m), memset(&t, 0, sizeof t);
    ash_io_memory(&io, &m);
    o.max_steps = max_steps;
    t.keys = keys, t.then = then, t.left = &left;
    if (!CHECK(!ash_open(&t.sh, &o) && !ash_set_io(t.sh, &io) && !ash_set_var(t.sh, "T", TTY_NAME, 0) && !ash_register_builtin(t.sh, "as_before", host_as_before, NULL))) return 0;
    if (!CHECK(!ash_i_thread(typist_main, &t))) A_SET(&left, 0);
    if (fail >= 0) ash_i_alloc_fail_at(fail);
    *st = ash_eval(t.sh, script, ASH_NTS);
    ash_i_alloc_fail_at(-1);
    A_SET(&t.over, 1);
    while (A_GET(&left)) a_moment();
    CHECK(!t.bad);
    if (then != 'x') CHECK(tty_as_before()); /* whatever happened */
    m.out_n = m.out_n < size ? m.out_n : size - 1;
    memcpy(out, m.out_n ? m.out : "", m.out_n), out[m.out_n] = 0;
    if (m.err_n && fail < 0 && then != 'x') printf("%s: %.200s\n", script, m.err);
    m.out_n = 0;
    CHECK(ash_set_io(t.sh, &io) == 0 && ash_eval(t.sh, "echo on", ASH_NTS) == 0 && m.out && !strncmp(m.out, "on\n", 3)); /* and the shell goes on */
    ash_close(t.sh);
    ash_mem_free(&m);
    tty_seen(seen, seen_max);
    return t.saw;
}
#if ASH_WIN
static int host_type(ash_call *c, int argc, char **argv, void *user) {
    (void)c, (void)argc, (void)argv, (void)user;
    return !tty_type("next\r");
}
#endif
static int host_free(ash_call *c, int argc, char **argv, void *user) { /* the editor is done with it */
    (void)c, (void)argc, (void)argv;
    A_SET(&(*(ash_shell **)user)->fam->tty_taken, 0);
    return 0;
}
static void taken(void) { /* the editor has the terminal, say: it is waited for, not longer than -t or a signal allows, and stays as it is */
    static const struct {
        const char *script, *out;
        int st;
    } T[] = {{"read -s -t 0.02 x <$T; echo $?; read -n 3 -t 0.02 x <$T; echo $?; timeout 0.02 read -s -p no x <$T; echo $?; read -s -t 0 x <$T; echo $?; as_before", "142\n142\n124\n1\nback ", 0},
             {"(trap 'read -s x <$T; echo $?' EXIT; :) & sleep 0.02; kill %1; wait %1; echo $?; as_before", "143\nback ", 0},
             {"kill -TERM $$; read -s x <$T; echo never", "", 143},
             {"read x <<< a; read -s y <<< b; echo $x$y", "ab\n", 0}, /* this one has nothing to do with it */
             {"{ sleep 0.02; free; } & read -s -t 0.1 x <$T; echo $?; wait; as_before", "142\nback ", 0}};
    ash_shell *sh;
    ash_mem m;
    ash_io io;
    int i, st;
    for (i = 0; i < (int)COUNT(T); i++) {
        const int64_t t = ash_i_mono();
        memset(&m, 0, sizeof m);
        ash_io_memory(&io, &m);
        if (!CHECK(!ash_open(&sh, NULL) && !ash_set_io(sh, &io) && !ash_set_var(sh, "T", TTY_NAME, 0) && !ash_register_builtin(sh, "as_before", host_as_before, NULL) && !ash_register_builtin(sh, "free", host_free, &sh))) return;
        A_SET(&sh->fam->tty_taken, 1);
        st = ash_eval(sh, T[i].script, ASH_NTS);
        if (!CHECK(st == T[i].st && m.out_n == strlen(T[i].out) && !memcmp(m.out_n ? m.out : "", T[i].out, m.out_n) && !m.err_n)) printf("taken: %s: %d, \"%.*s\" %.*s\n", T[i].script, st, (int)m.out_n, m.out, (int)m.err_n, m.err);
        CHECK(A_GET(&sh->fam->tty_taken) == (i != (int)COUNT(T) - 1) && tty_as_before() && ms_since(t) < 2000 * SLOW);
        ash_close(sh);
        ash_mem_free(&m);
    }
}
/* jobs that read from one terminal without -s, and one of them is told to end: that one does, and the line is the other's */
static void several(void) {
    static const char *const S[] = {
#if ASH_WIN /* there the screen and what is typed are left to who reads, and so when it is ended before its turn; elsewhere it is as with Bash */
                                    "exec 3<$T; read -r -u 3 a && [ $a = line ] & sleep 0.03; read -r -s -u 3 b & sleep 0.03; as_before; kill %2; wait %2; echo $?", "wait %1; echo $?; as_before",
#endif
                                    "exec 3<$T; read -r -u 3 a && [ $a = line ] & sleep 0.03; read -r -u 3 b & sleep 0.03; kill %2; wait %2; echo $?", "wait %1; echo $?; as_before",
                                    "exec 3<$T; read -r -u 3 a & sleep 0.03; read -r -u 3 b && [ $b = line ] & sleep 0.03; read -r -t 0.03 -u 3 c; echo $?; kill %1; wait %1; echo $?", "wait %2; echo $?; as_before"};
    char seen[400];
    int i;
    for (i = 0; i < (int)COUNT(S); i += 2) {
        const int64_t t = ash_i_mono();
        ash_shell *sh;
        ash_mem m;
        ash_io io;
        memset(&m, 0, sizeof m);
        ash_io_memory(&io, &m);
        if (!CHECK(!ash_open(&sh, NULL) && !ash_set_io(sh, &io) && !ash_set_var(sh, "T", TTY_NAME, 0) && !ash_register_builtin(sh, "as_before", host_as_before, NULL))) return;
        CHECK(!ash_eval(sh, S[i], ASH_NTS) && tty_type("line\r") && !ash_eval(sh, S[i + 1], ASH_NTS));
        if (!CHECK(m.out && !strcmp(m.out, i == COUNT(S) - 2 ? "142\n143\n0\nback " : i == COUNT(S) - 4 ? "143\n0\nback " : "back 143\n0\nback ") && ms_since(t) < 3000 * SLOW)) printf("several %d: %s\n", i, m.out ? m.out : "");
        ash_close(sh);
        ash_mem_free(&m);
        tty_seen(seen, sizeof seen);
    }
}
/* a program starts while something that was read is given back to the terminal: that stays one, before a `read -s` and during it */
static void programs(void) {
    static const struct {
        int pad; /* so many letters are typed first */
        const char *keys, *script, *out;
    } P[] = {{0, "al:rest\r", "read -r -d : -u 3 u; \"$SELF\" --argv && [ -t 3 ]; echo $?; read -r -u 3 v; echo $u.$v; as_before", "0\nal.rest\nback "},
             {0, "al:rest\r", "u=$(head -c 2 <&3); \"$SELF\" --argv </dev/null && [ -t 3 ]; echo $?; read -r -u 3 v; echo $u.$v; as_before", "0\nal.:rest\nback "},
             /* 128 KiB of a prompt wait until the program was there; the end of the line is still in the console of Windows, for whoever has it */
             {512, "b\r", "head -c 1 <&3 >/dev/null; read -r -s -t 15 -p \"$P\" -u 3 v 2> >(sleep 0.03; \"$SELF\" --argv <&3 || echo never; cat >/dev/null); echo $?.${#v}; as_before; [ -t 3 ]; echo $?", "0.512\nback 0\n"},
#if !ASH_WIN /* where one key can be read: what is behind it is there for a program, too */
             {0, "al:rest\r", "read -r -d : -u 3 u; timeout 5 /usr/bin/head -n 1 <&3; echo $u; as_before", "rest\nal\nback "},
             {0, "al:rest\r", "read -r -n 2 -u 3 u; timeout 5 /usr/bin/head -n 1 <&3; echo $u; as_before", ":rest\nal\nback "},
             {0, "al:rest\r", "read -r -N 3 -u 3 u; timeout 5 /usr/bin/head -n 1 <&3; echo $u; as_before", "rest\nal:\nback "},
#endif
    };
    char *const big = (char *)malloc((1 << 17) + 1);
    char seen[1000];
    size_t i, k;
    if (!CHECK(big)) return;
    memset(big, 'p', 1 << 17), big[1 << 17] = 0;
    for (i = 0; i < COUNT(P); i++) {
        int32_t left = 1;
        typist t;
        ash_mem m;
        ash_io io;
        memset(&m, 0, sizeof m), memset(&t, 0, sizeof t);
        ash_io_memory(&io, &m);
        t.keys = "TopSecret123\r", t.left = &left;
        if (!CHECK(!ash_open(&t.sh, NULL) && !ash_set_io(t.sh, &io) && !ash_set_var(t.sh, "T", TTY_NAME, 0) && !ash_set_var(t.sh, "SELF", g_self, 0) && !ash_set_var(t.sh, "P", big, 0) && !ash_register_builtin(t.sh, "as_before", host_as_before, NULL))) break;
        for (k = 0; k < (size_t)P[i].pad; k++) CHECK(tty_type("a"));
        CHECK(tty_type(P[i].keys) && !ash_eval(t.sh, "exec 3<$T", ASH_NTS));
        ash_eval(t.sh, P[i].script, ASH_NTS);
        if (!CHECK(m.out && !strcmp(m.out, P[i].out))) printf("%s: \"%s\" %.200s\n", P[i].script, m.out ? m.out : "", m.err ? m.err : "");
        tty_seen(seen, sizeof seen);
        m.out_n = 0;
        if (!CHECK(!ash_i_thread(typist_main, &t))) A_SET(&left, 0);
        ash_eval(t.sh, "read -r -s -t 9 -u 3 x; echo $?$x; as_before", ASH_NTS);
        A_SET(&t.over, 1);
        while (A_GET(&left)) a_moment();
        CHECK(t.saw && !t.bad && m.out && !strcmp(m.out, "0TopSecret123\nback ") && !tty_seen(seen, sizeof seen));
        ash_close(t.sh);
        ash_mem_free(&m);
        tty_seen(seen, sizeof seen);
    }
    free(big);
}
#if ASH_WIN
static void late_enter(void *p) {
    Sleep((DWORD)*(int32_t *)p);
    tty_type("\r");
    A_SET((int32_t *)p, 0);
}
static void halves(void) { /* characters in two halves, one half alone, the key that ends a wait */
#define PAIR 0xd83d, 0xde00
#define LONE "\xef\xbf\xbd"
    static const struct {
        const char *script;
        int pad; /* so many letters first; below 0: characters of three bytes */
        WCHAR keys[9];
        const char *out;
    } K[] = {{"read -r -s -d : x; read -r -s y; echo $x.$y", 0, {PAIR, ':', 'o', 'k', '\r'}, "\xf0\x9f\x98\x80.ok\n"},
             {"read -r -s -d : x; read -r -s y; echo $x.$y", 0, {0xd800, 0x4e2d, ':', 'o', 'k', '\r'}, LONE "\xe4\xb8\xad.ok\n"},
             {"read -r -s -d : x; read -r -s y; echo $x.$y", 0, {0xd800, ':', '\r'}, LONE ".\n"},
             {"read -r -s -d : x; read -r -s y; echo $x.$y", 0, {0xd800, PAIR, 0xde00, ':', '\r'}, LONE "\xf0\x9f\x98\x80" LONE ".\n"},
             {"read -r -s -t 0.2 -d : x; echo $?$x", 0, {0xd800}, "142" LONE "\n"},
             {"read -r -s -n 4 x; read -r -s y; echo $x.$y", 0, {PAIR, 'o', 'k', '\r'}, "\xf0\x9f\x98\x80.ok\n"},
             {"read -r -n 4 x; read -r -s y; echo $x.$y", 0, {PAIR, 'o', 'k', '\r'}, "\xf0\x9f\x98\x80.ok\n"},
             {"read -r -n 4 x; read -r -s y; echo $x.$y", 0, {0xd800, 0x4e2d, 'o', 'k', '\r'}, "?\xe4\xb8\xad.ok\n"},
             {"read -r -s x; echo ${x: -2}.${#x}", 511, {PAIR, 'e', '\r'}, "\xf0\x9f\x98\x80" "e.513\n"},
             {"read -r -s x; echo ${x: -2}.${#x}", 511, {0xd800, 0x4e2d, '\r'}, LONE "\xe4\xb8\xad.513\n"},
             /* ^^ as somebody types it ends nothing; the one that ends a wait is never in what comes next, not even when it stood alone behind 512 letters */
             {"read -r x; echo $?$x", 0, {30, 'o', 'k', '\r'}, "0ok\n"},
             {"read -r -s -n 1 x; [ \"$x\" = $'\\x1e' ]; echo $?", 0, {30}, "0\n"},
             {"read -r -t 0.05 x; echo $?${#x}; late; read -r y; echo $?$y", 512, {0}, "142512\n0next\n"},
             /* one after the other from a line that is there */
             {"read -n 1 a; read -s -n 1 b; read -s -n 1 c; read -t 0; echo $?; read -s -n 9 d; read -s -t 0.03 e; echo $?$a$b$c$d", 0, {'a', 'b', 'c', 'd', 'e', '\r'}, "0\n142abcde\n"},
             /* the most that 1,024 bytes take, and half a character at the end of it */
             {"read -r -n 1024 x; echo $? ${#x} \"${x: -2}\"; read -r -s y; echo $y", -341, {0xd800, 0x4e2d, 'o', 'k', '\r'}, "0 342 \xe4\xb8\xad?\n\xe4\xb8\xad" "ok\n"},
             /* ^^ in the rest of a line: it is no reason to wait for the end of another, for ever */
             {"read -r -n 1 a; read -r -s -t 0.1 -n 1 b; echo $?; [ \"$a$b\" = $'a\\x1e' ]; echo $?; read -r -t 0.05 c; echo $?", 0, {'a', 30, 30}, "0\n0\n142\n"}};
    static const WCHAR WIDE = 0x4e2d;    size_t i, k;
    ash_shell *sh;
    ash_mem m;
    ash_io io;
    INPUT_RECORD r[64];
    DWORD n;
    char seen[400];
    for (i = 0; i < COUNT(K); i++) {
        const int64_t t = ash_i_mono();
        memset(&m, 0, sizeof m);
        ash_io_memory(&io, &m);
        if (!CHECK(!ash_open(&sh, NULL) && !ash_set_io(sh, &io) && !ash_register_builtin(sh, "late", host_type, NULL))) return;
        CHECK(!ash_eval(sh, "exec </dev/tty", ASH_NTS));
        for (k = 0; k < (size_t)abs(K[i].pad); k++) CHECK(K[i].pad < 0 ? tty_keys(&WIDE, 1) : tty_type("a"));
        for (k = 0; k < COUNT(K[i].keys) && K[i].keys[k]; k++) {
        }
        CHECK(tty_keys(K[i].keys, k) && !ash_eval(sh, K[i].script, ASH_NTS));
        if (!CHECK(m.out && !strcmp(m.out, K[i].out) && !m.err_n && ms_since(t) < 2000 * SLOW)) printf("%s (%d): \"%s\" %s\n", K[i].script, (int)i, m.out ? m.out : "", m.err ? m.err : "");
        CHECK(tty_as_before());
        ash_close(sh);
        ash_mem_free(&m);
        tty_seen(seen, sizeof seen);
    }
    /* what was typed for somebody else is still there when a `read -s` is ended before its turn */
    if (!CHECK(!ash_open(&sh, NULL) && !ash_eval(sh, "exec </dev/tty 3<&0", ASH_NTS))) return;
    A_SET(&sh->fam->reading, 1);
    CHECK(tty_type("keep\r") && ash_eval(sh, "read -r -s -u 3 x & sleep 0.03; kill %1; wait %1", ASH_NTS) == 143 && tty_as_before());
    A_SET(&sh->fam->reading, 0);
    CHECK(!ash_eval(sh, "read -r -t 1 x && [ $x = keep ]", ASH_NTS) && !A_GET(&sh->fam->reading) && !A_GET(&sh->fam->tty_taken));
    /* the time is over at once, but the key is there: also when it is the one that ends a wait, which nobody may take for that */
    for (i = 0; i < 40; i++) {
        static const WCHAR KEYS[] = {'a', 30, 30};
        CHECK(tty_keys(KEYS, 3) && !ash_eval(sh, "read -r -n 1 x && read -r -s -t 0.000001 -n 1 y && [ \"$x$y\" = $'a\\x1e' ]", ASH_NTS) && tty_as_before());
        tty_seen(seen, sizeof seen);
    }
    /* Enter comes when the time is over: whoever is first, nothing is left */
    for (i = 0; i < 40; i++) {
        int32_t ms = 12 + (int32_t)i % 8;
        CHECK(tty_type("A") && !ash_i_thread(late_enter, &ms));
        ash_eval(sh, "read -r -t 0.015 x", ASH_NTS);
        while (A_GET(&ms)) a_moment();
        if (PeekConsoleInputW(g_keys, r, COUNT(r), &n))
            for (k = 0; k < n; k++) CHECK(ash_i_typed(r + k) != 30);
        tty_seen(seen, sizeof seen);
    }
    ash_close(sh);
}
#endif
#define SHOW "; echo \"$? <$x>\"; as_before"
static void hidden(void) {
    /* read -s and more, what is typed, what is done then, how it ends, what comes out */
    static const struct {
        const char *read, *keys;
        int then, st;
        const char *out;
    } H[] = {{"read -r -s x <$T", "TopSecret123\r", 0, 0, "0 <TopSecret123>\nback "}, {"IFS= read -r -s x <$T", "  TopSecret123 \r", 0, 0, "0 <  TopSecret123 >\nback "},
             {"read -s -p 'Token: ' x <$T 2>/dev/null", "TopSecret123\r", 0, 0, "0 <TopSecret123>\nback "}, {"read -s x <$T", "Top\\Secret123\r", 0, 0, "0 <TopSecret123>\nback "},
             {"exec 3<$T; read -rs -u 3 x", "TopSecret123\r", 0, 0, "0 <TopSecret123>\nback "}, {"read -s -a a <$T; x=${a[1]}", "Top Secret123\r", 0, 0, "0 <Secret123>\nback "},
             {"read -s a x <$T", "Top Secret123\r", 0, 0, "0 <Secret123>\nback "}, {"read -s -t 9 x <$T", "TopSecret123\r", 0, 0, "0 <TopSecret123>\nback "},
             {"read -s -n 12 x <$T", "TopSecret123", 0, 0, "0 <TopSecret123>\nback "}, {"read -s -n 3 -t 9 x <$T", "TopSecret123", 0, 0, "0 <Top>\nback "}, {"read -s -n 99 x <$T", "TopSecret123\r", 0, 0, "0 <TopSecret123>\nback "},
             {"read -s -N 12 x <$T", "Top\rSecret12", 0, 0, "0 <Top\nSecret12>\nback "}, {"read -s -d 3 x <$T", "TopSecret123", 0, 0, "0 <TopSecret12>\nback "}, {"read -s -n 1 x <$T", "\r", 0, 0, "0 <>\nback "},
             {"exec 3<$T; read -s -n 3 y <&3; read -s -N 6 x <&3; read -s z <&3; x=$z$x$y", "TopSecret123\r", 0, 0, "0 <123SecretTop>\nback "},
             {"read -s -t 0.1 x <$T", "TopSecret123", 0, 0, "142 <>\nback "}, {"read -s -n 99 -t 0.1 x <$T", "TopSecret123", 0, 0, "142 <TopSecret123>\nback "}, {"read -s -d x -t 0.1 x <$T", "", 0, 0, "142 <>\nback "},
             {"x=$(read -s y <$T; as_before; echo $y)", "TopSecret123\r", 0, 0, "0 <back TopSecret123>\nback "}, {"{ read -s y; as_before; } <$T | { read x; }; x=", "TopSecret123\r", 0, 0, "0 <>\nback "},
             {"{ read -s -n 6 y <$T; echo $y; } >s1 & read -s -n 6 z <$T; wait; x=$(echo $z | sort - s1); rm s1", "TopSecSecTop", 0, 0, "0 <SecTop\nTopSec>\nback "}, /* one after the other */
             {"timeout 0.1 read -s x <$T", "TopSecret123", 0, 0, "124 <>\nback "},
             {"read -s x <$T", "TopSecret123", 'c', ASH_ERR_CANCELLED, ""}, {"read -s -n 99 x <$T", "TopSecret123", 'c', ASH_ERR_CANCELLED, ""}, {"read -s -t 99 x <$T", "", 'c', ASH_ERR_CANCELLED, ""},
             {"x=$(read -s y <$T)", "TopSecret123", 'c', ASH_ERR_CANCELLED, ""}, {"read -s x <$T & wait", "TopSecret123", 'c', ASH_ERR_CANCELLED, ""},
             {"read -s -n 99 x <$T", "TopSecret123", 'i', 130, ""}, {"trap 'as_before; echo trapped' INT; read -s -n 99 y <$T", "TopSecret123", 'i', 0, "back trapped\n130 <>\nback "},
             {"trap 'as_before; exit 7' INT; read -s -t 99 x <$T", "", 'i', 7, "back "},
#if !ASH_WIN /* there it is the console that ends the wait for a line when ^C is typed: test/cli_test.py does */
             {"read -s x <$T", "TopSecret123", 'i', 130, ""}, {"trap 'as_before; echo trapped' INT; read -s x <$T", "TopSecret123", 'i', 0, "back trapped\n130 <>\nback "},
             {"read -s x <$T", "\004", 0, 0, "1 <>\nback "},
#endif
             {"read -s x <$T | cat", "TopSecret123\r", 0, 0, "0 <>\nback "}};
    char out[200], seen[400], s[300];
    int st, i;
    int64_t n, before, calls, base, now;
    if (!CHECK(tty_open())) return;
    ash_i_alloc_stats(&base, NULL);
    for (i = 0; i < (int)COUNT(H); i++) {
        snprintf(s, sizeof s, "%s" SHOW, H[i].read);
        CHECK(hidden_run(s, H[i].keys, H[i].then, -1, 0, &st, out, sizeof out, seen, sizeof seen));
        if (!CHECK(st == H[i].st && !strcmp(out, H[i].out) && !*seen)) printf("%s: %d, \"%s\"; on the terminal: \"%s\"\n", s, st, out, seen);
    }
    /* it would have been seen here */
    CHECK(!hidden_run("read x <$T" SHOW, "TopSecret123\r", 'v', -1, 0, &st, out, sizeof out, seen, sizeof seen));
    if (!CHECK(!st && !strcmp(out, "0 <TopSecret123>\nback ") && strstr(seen, "TopSecret123"))) printf("read: %d, \"%s\"; on the terminal: \"%s\"\n", st, out, seen);
    /* it does not even begin */
    CHECK(!hidden_run("read -s -t 0 x <$T" SHOW, "", 0, -1, 0, &st, out, sizeof out, seen, sizeof seen) && !strcmp(out, "1 <>\nback "));
    CHECK(!hidden_run("echo Top | { read -s x; echo \"$?$x\"; }; read -s -p no x <<< Secret 2>&1; echo $x; echo 123 >s1; read -r -s -n 2 x <s1; rm s1" SHOW, "", 0, -1, 0, &st, out, sizeof out, seen, sizeof seen) && !strcmp(out, "0Top\nSecret\n0 <12>\nback "));
    /* no memory, no steps: at every place once */
    ash_i_alloc_stats(NULL, &before);
    hidden_run("read -r -s x <$T; read -s -n 3 x <$T", "TopSecret123\rTop", 0, -1, 0, &st, out, sizeof out, seen, sizeof seen);
    ash_i_alloc_stats(NULL, &calls);
    for (n = 0; n < calls - before; n++) {
        hidden_run("read -r -s x <$T; read -s -n 3 x <$T", "TopSecret123\rTop", 0, n, 0, &st, out, sizeof out, seen, sizeof seen);
        CHECK(!*seen);
    }
    for (i = 1; i < 60; i++) {
        hidden_run("x=1; read -s -N 9 x <$T; read -s x <$T", "TopSecret123\r", 0, -1, i, &st, out, sizeof out, seen, sizeof seen);
        CHECK(!*seen);
    }
    CHECK(!st);
    taken();
    several();
    programs();
#if ASH_WIN
    halves();
#endif
#if !ASH_WIN
    /* the terminal goes away while somebody types, and before: it says so, and the next one is another matter */
    for (i = 0; i < 2; i++) {
        hidden_run(i ? "exec 3<$T; read -s -n 9 x <&3; read -s x <&3" SHOW : "exec 3<$T; read -s x <&3; read -s x <&3" SHOW, "", 'x', -1, 0, &st, out, sizeof out, seen, 0 + (int)sizeof seen);
        CHECK(!strncmp(out, "1 <>\n", 5));
        CHECK(tty_open());
    }
    CHECK(hidden_run("read -s x <$T" SHOW, "TopSecret123\r", 0, -1, 0, &st, out, sizeof out, seen, sizeof seen) && !strcmp(out, "0 <TopSecret123>\nback ") && !*seen);
    close(g_far), close(g_near);
#else
    CloseHandle(g_keys), CloseHandle(g_screen);
#endif
    ash_i_alloc_stats(&now, NULL);
    CHECK(now == base);
}
#if ASH_WIN
#define HIDDEN hidden_apart
static void hidden_apart(void) { /* in a process that has a console nobody sees */
    WCHAR self[4096], line[4200];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD st = 99;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    GetModuleFileNameW(NULL, self, COUNT(self));
    line[0] = '"', line[1] = 0;
    lstrcatW(line, self), lstrcatW(line, L"\" --console");
    if (CHECK(CreateProcessW(self, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi))) {
        FILE *f;
        CHECK(WaitForSingleObject(pi.hProcess, 300000) == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &st));
        CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
        f = fopen("console", "r");
        if (CHECK(f)) {
            char s[1000];
            int n = 0;
            while (fgets(s, sizeof s, f))
                if (sscanf(s, "checks %d", &n) != 1) printf("%s", s);
            fclose(f);
            CHECK(n > 300);
            g_checks += n;
        }
        CHECK(!st && !remove("console"));
    }
}
#else
#define HIDDEN hidden
#endif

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
static int host_signal(ash_call *c, int argc, char **argv, void *user) {
    (void)user;
    ash_i_signal(ash_call_shell(c), argc > 1 ? argv[1][0] - '0' : T_INT);
    return 0;
}
static int host_raise(ash_call *c, int argc, char **argv, void *user) { /* ^C, once */
    (void)argc, (void)argv;
    if (!++*(int *)user) ash_i_signal(ash_call_shell(c), T_INT);
    return 0;
}
#if ASH_WIN
static void much(void) { /* 8 GiB are asked for: what comes is there. A small piece of memory, many times in a row, is the place for it */
    enum { PIECE = 1 << 24, N = 64 };
    const HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, PIECE, NULL);
    char *const p = (char *)VirtualAlloc(NULL, (SIZE_T)PIECE * N, MEM_RESERVE, PAGE_NOACCESS);
    ash_opts o = opts_of(0);
    ash_shell *sh;
    int i, ok = map && p && VirtualFree(p, 0, MEM_RELEASE);
    for (i = 0; i < N && ok; i++) ok = MapViewOfFileEx(map, FILE_MAP_WRITE, 0, 0, PIECE, p + (size_t)i * PIECE) != NULL;
    if (CHECK(ok) && CHECK(!ash_open(&sh, &o))) {
        ash_file *const f = ash_i_file(sh->fam, F_RANDOM);
        CHECK(f && ash_i_read(sh, f, p, ((size_t)1 << 31) * 4) == 1 << 30);
        for (i = 0; i < 64 && !p[i]; i++) {
        }
        CHECK(i < 64);
        ash_i_file_unref(f);
        ash_close(sh);
    }
    for (i = 0; i < N && ok; i++) UnmapViewOfFile(p + (size_t)i * PIECE);
    CloseHandle(map);
}
#endif
static void edges(void) {
    /* what a script does before PS4 brings a ^C, how it ends, what it says */
    static const struct {
        const char *first;
        int st;
        const char *out;
    } ENDS[] = {{"trap 'echo a; signal 2; echo never' EXIT", 130, "a\n"}, {"trap 'echo a; signal 4; echo never' EXIT", 143, "a\n"}, {"trap 'echo a; signal 1; echo never' EXIT", 129, "a\n"},
        {"trap 'echo a; (signal 2; echo never); echo never' EXIT", 130, "a\n"}, {"trap 'echo a; x=$(signal 4; echo never >&2); echo never' EXIT", 143, "a\n"}, {"trap 'echo a; signal 2 & sleep 999; echo never' EXIT", 130, "a\n"},
        {"trap 'echo a; signal 2 & wait; echo never' EXIT; exit 3", 130, "a\n"}, {"trap 'echo a; { read x < <(signal 2; sleep 999); echo never; } | cat; echo never' EXIT", 130, "a\n"},
        /* what ended the script does not cut short what it does at the end; the next one does */
        {"trap 'echo a; echo $(echo b; echo c); (echo d) | cat; sleep 0.01; echo e' EXIT; signal 4; echo never", 143, "a\nb c\nd\ne\n"}, {"trap 'echo a; signal 2; echo never' EXIT; signal 4; echo never", 130, "a\n"},
        {"trap 'echo a; signal 4; echo never' EXIT; signal 4; echo never", 143, "a\n"},
        /* one that has a trap runs it, one that is ignored is nothing */
        {"trap 'echo T' INT; trap 'echo a; signal 2; echo b' EXIT; exit 7", 7, "a\nT\nb\n"}, {"trap 'echo T; exit 5' TERM; trap 'echo a; signal 4; echo never' EXIT", 5, "a\nT\n"}, {"trap '' TERM; trap 'echo a; signal 4; echo b' EXIT", 0, "a\nb\n"},
        {"echo a & sleep 0.05; signal 4; echo never", 143, "a\n"}, /* the job looks at nothing of the end of the script: seen by TSan */
        /* and in any other trap */
        {"trap 'echo a; signal 2; echo never' TERM; signal 4; echo never", 130, "a\n"}, {"trap 'echo a; signal 2; echo b' TERM; trap 'echo T' INT; signal 4; echo c", 0, "a\nb\nT\nc\n"}},
      ASK[] = { /* somebody types: ^C ends all of the trap on EXIT, whatever runs in it and however often it comes. It is no reason to wait for a job, and the status stays */
        {"trap 'kill -INT $$' USR1; trap 'while ((i++ < 40)); do kill -USR1 $$; done; echo never' EXIT; exit 5", 5, ""}, {"trap $'while ((i++ < 40)); do signal 2; done\necho never\nsignal 2\necho never' EXIT; exit 5", 5, ""},
        {"trap 'echo b; signal 2; echo never' USR1; trap $'echo a; kill -USR1 $$; echo never\necho never' EXIT; exit 5", 5, "a\nb\n"},
        {"trap 'signal 2; echo never' USR1; trap 'kill -USR1 $$; echo c' USR2; trap 'kill -USR2 $$; echo never' EXIT; exit 5", 5, "c\n"}, /* one that has a trap waits for the end of another */
        {"trap 'sleep 9 & signal 2; echo never' EXIT; exit 5", 5, ""}, {"sleep 9 & trap 'signal 2 & sleep 9; echo never' EXIT; exit 5", 5, ""},
        {"trap 'echo T' INT; trap 'echo a; signal 2; echo b' EXIT; exit 5", 5, "a\nT\nb\n"}, {"trap 'echo b; signal 4; echo never' USR1; trap 'echo a; kill -USR1 $$; echo never' EXIT; exit 5", 143, "a\nb\n"}},
      RAISE[] = {{"", 130, ""}, {"trap 'echo T; exit 3' INT", 3, "T\n"}, {"trap 'echo T' INT", 0, "T\nafter\n"}, {"trap '' INT", 0, "after\n"}};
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
    /* a signal while a trap runs */
    for (i = 0; i < COUNT(ENDS); i++) {
        run_t r;
        o = opts_of(0);
        memset(&r, 0, sizeof r);
        ash_io_memory(&io, &r.m);
        if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io) && !ash_register_builtin(sh, "signal", host_signal, NULL))) return;
        t = ash_i_mono();
        ash_eval(sh, ENDS[i].first, ASH_NTS);
        r.st = ash_finish(sh);
        CHECK(ms_since(t) < 5000 * SLOW);
        CHECK(!sh->in_trap);
        ash_close(sh);
        if (r.st != ENDS[i].st || strcmp(out_of(&r), ENDS[i].out)) printf("%s\n", ENDS[i].first);
        IS(r, ENDS[i].st, ENDS[i].out);
    }
    for (i = 0; i < COUNT(ASK); i++) {
        run_t r;
        o = opts_of(0);
        memset(&r, 0, sizeof r);
        ash_io_memory(&io, &r.m);
        if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io) && !ash_register_builtin(sh, "signal", host_signal, NULL))) return;
        sh->interactive = 1;
        t = ash_i_mono();
        ash_eval(sh, ASK[i].first, ASH_NTS);
        r.st = ash_finish(sh);
        CHECK(ms_since(t) < 2000 * SLOW && !sh->in_trap);
        if (r.st != ASK[i].st || strcmp(out_of(&r), ASK[i].out)) printf("%s\n", ASK[i].first);
        CHECK(r.st == ASK[i].st && !strcmp(out_of(&r), ASK[i].out));
        /* the host goes on with it: another trap ends nothing */
        r.m.out_n = 0;
        CHECK(!ash_eval(sh, "trap 'echo U' USR1; kill -USR1 $$; echo on", ASH_NTS) && !strcmp(out_of(&r), "U\non\n"));
        ash_close(sh);
        ash_mem_free(&r.m);
    }
#if ASH_WIN
    much();
#endif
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
    /* a directory's name as a command: only when a script asks for it, with nothing behind it, and never in front of a command */
    IS(run(0, "mkdir -p at/echo at/-x; cd at; w=$PWD; echo; echo/; echo $?; shopt autocd; shopt -s autocd; echo; echo/; echo \"$? ${PWD##*/}\"; ..; echo/ x; echo \"$? ${PWD##*/}\"; ./-x; echo ${PWD##*/}; \"$w\"; (-x; echo \"$? ${PWD##*/}\"); echo ${PWD##*/}; nosuch; echo $?; cd ..; rm -r at", NULL), 0,
       "\n126\nautocd         \toff\n\n0 echo\n126 at\n-x\n0 -x\nat\n127\n");
}

/* ------------------------------------------------------------------ a text ends where its length says */

static void fill_and_cut(ash_buf *b, size_t n) { /* n bytes of what was longer: nothing marks the end */
    ash_i_bfree(b);
    ash_i_puts(b, "/what/was/here/before/and/is/a/good/deal/longer/than/anything/that/comes/in/its/place");
    b->n = n;
}
static int host_text(ash_call *c, int argc, char **argv, void *user) {
    ash_buf *const b = ash_i_xbuf(c);
    (void)argc, (void)argv, (void)user;
    CHECK(!*ash_i_str(b) && !*ash_i_xstr(c, b));
    fill_and_cut(b, 5);
    CHECK(!strcmp(ash_i_xstr(c, b), "/what") && !strcmp(ash_i_str(b), "/what"));
    fill_and_cut(b, 0);
    CHECK(!*ash_i_str(b) && !*ash_i_xstr(c, b));
    return 0;
}
static void texts(void) {
    /* what takes away all there is leaves nothing, wherever it stands: no byte of what the matcher had noted */
    static const char *const GONE[] = {"${v#%s}", "${v##%s}", "${v%%%s}", "${v%%%%%s}", "${v/%s/}", "${v//%s/}", "${v/#%s}", "${v/%%%s}", "${v//%s}"};
    static const char *const PAT[] = {"secret_token", "?ecret_token", "secret_toke[a-z]", "[!0-9]ecret_[[:alpha:]]oken", "secret[_]*n", "??????_?????"};
    static const struct {
        const char *script, *out;
    } USE[] = {{"x=%s; printf '<%%s>' \"$x\"; echo ${#x}", "<>0\n"}, {"x=\"%s\"; printf '<%%s>' \"$x\"; echo ${#x}", "<>0\n"},
        {"[[ -z %s ]]; echo -n $?; [[ -z \"%s\" ]]; echo $?", "00\n"}, {"[[ %s == '' ]]; echo -n $?; [ -z \"%s\" ]; echo $?", "00\n"},
        {"case %s in '') echo none;; *) echo some;; esac", "none\n"}, {"case \"%s\" in '') echo none;; *) echo some;; esac", "none\n"},
        {"echo \"%s\"", "\n"}, {"printf '<%%s>' %s", "<>"}, {"cat <<< %s", "\n"}, {"export x=\"${n:-%s}\"; echo ${#x}", "0\n"}, {"a=(\"%s\" %s); echo ${#a[@]}${#a}", "10\n"}, {"echo $((0%s))", "0\n"}};
    static const char *const PATHS[] = {"/", "//", ".", "..", "a/..", "a/../..", "./.", "/a/", "/a/b/../", "//host/share", "//host/share/", "//host/share//", "//host/share/.", "//host/share/..", "//host/share/a/..", "//host/share/a/b/", "\\\\host\\share\\", "//host/", "//host", "/tmp/..", "/c", "/c/", "c:/", "c:\\a\\", "//?/c:/a/"};
    static const char *const HERE[] = {"at/here", "at/here/", "at/here/.", "at/again", "at/here/again/here", "at/in/../here"};
    ash_opts o = opts_of(ASH_SANDBOX);
    ash_shell *sh;
    ash_buf b = {0}, u = {0};
    char pat[100], script[400];
    size_t i, j, k;
    int64_t calls[3];
    for (i = 0; i < 100000; i++) ash_i_put(&u, "a\n", 2);
    CHECK(!u.err);
    for (i = 0; i < 2; i++) { /* sed: what an empty text costs, it does not cost for every line */
        ash_i_alloc_stats(NULL, &calls[i]);
        IS(run(0, "sed -n '$p;5n'", i ? u.p : "a\na\n"), 0, "a\n");
    }
    ash_i_alloc_stats(NULL, &calls[2]);
    CHECK(calls[2] - calls[1] <= calls[1] - calls[0] + 8);
    fill_and_cut(&b, 0);
    CHECK(!*ash_i_str(&b));
    for (i = 0; i < COUNT(GONE); i++)
        for (j = 0; j < COUNT(PAT); j++) {
            snprintf(pat, sizeof pat, GONE[i], PAT[j]);
            for (k = 0; k < COUNT(USE); k++) {
                int n = snprintf(script, sizeof script, "v=secret_token; ");
                snprintf(script + n, sizeof script - (size_t)n, USE[k].script, pat, pat);
                IS(run(ASH_SANDBOX, script, NULL), 0, USE[k].out);
            }
        }
    if (!CHECK(!ash_open(&sh, &o))) return;
    CHECK(!ash_register_builtin(sh, "text", host_text, NULL) && !ash_eval(sh, "text", ASH_NTS));
    for (i = 0; i < COUNT(PATHS); i++) { /* the length is that of the text, whatever was there before */
        fill_and_cut(&b, 0);
        ash_i_bfree(&u);
        CHECK(!ash_i_absolute(sh, PATHS[i], &b) && !ash_i_absolute(sh, PATHS[i], &u) && b.n && strlen(b.p) == b.n && !strcmp(b.p, u.p));
        fill_and_cut(&b, 0);
        CHECK(ash_i_realpath(sh, PATHS[i], 2, &b) || (b.n && strlen(b.p) == b.n));
#if ASH_WIN
        if (strstr(PATHS[i], "share")) CHECK(!strcmp(u.p, strstr(PATHS[i], "b/") ? "//host/share/a/b" : "//host/share"));
#endif
    }
    ash_close(sh);
    /* a link to where it stands is that place: its own name is gone */
    o.flags = 0;
    if (!CHECK(!ash_open(&sh, &o))) return;
    if (!ash_eval(sh, "mkdir -p at/in; ln -s . at/here 2>/dev/null && ln -s ./here at/again", ASH_NTS)) { /* on Windows it is a privilege */
        CHECK(!ash_i_realpath(sh, "at", 0, &u));
        for (i = 0; i < COUNT(HERE); i++) CHECK(!ash_i_realpath(sh, HERE[i], 0, &b) && strlen(b.p) == b.n && !strcmp(b.p, u.p));
    } else {
        CHECK(ASH_WIN);
    }
    CHECK(!ash_eval(sh, "rm -r at", ASH_NTS));
    ash_close(sh);
    ash_i_bfree(&b);
    ash_i_bfree(&u);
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

/* ------------------------------------------------------------------ rg */

/* scripts for the part `memory`: every allocation in them fails once */
#define RG_MEMORY \
    "mkdir -p d/.git d/e; printf '*.o\\n!k.o\\n[ab]{1,2}/\\n' >d/.gitignore; echo foo >d/a.o; echo 'foo bar' >d/k.o; printf 'x\\nfoo\\ny\\n' >d/e/t.c; rg --files -L d; rg -n -C1 -g '*.[oc]' --color=always 'f(o|x)+' d; rg --json -e bar -e y -tc d; echo Foo | rg -S 'f\\w+?'; rm -rf d", \
    "echo 'a foo b' >s1; printf 'x\\n' >s2; rg -Fio -e A -e b s1 s2; rg -c -f s2 s1 s2; grep --color=always -n o s1; diff -u --color=always s1 s2 | tail -n 2; mkdir d; echo z >d/z.gz; ls --color=always d s1; ls -l --color=always d | wc -l; rg --type-list | head -n 1; rm -rf d s1 s2",

/* what a script prints to a terminal of ours: standard output says it is one */
static void on_terminal(int line, const char *vars, const char *script, const char *out) {
    const ash_opts o = opts_of(0);
    ash_shell *sh;
    ash_mem m;
    ash_io io;
    memset(&m, 0, sizeof m);
    ash_io_memory(&io, &m);
    if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io) && !ash_eval(sh, vars, ASH_NTS))) return;
    sh->fd[1]->tty = 1;
    ash_eval(sh, script, ASH_NTS);
    if (!check_(!strcmp(m.out_n ? m.out : "", out), line, script)) printf("printed: %s%s\n", m.out_n ? m.out : "", m.err_n ? m.err : "");
    ash_close(sh);
    ash_mem_free(&m);
}
#define TTY(vars, script, out) on_terminal(__LINE__, vars, script, out)
#define PINK "\033[35m"
#define GREEN "\033[32m"
#define CYAN "\033[36m"
#define RED "\033[1;31m"
#define END "\033[0m"

static void rg_tool(void) {
    static const char *const SLOW_RE[] = {"(a*)*b", "(a|aa)+$c", "(a?){30}a{30}b", "(x+x+)+y|(a+)+c", "a*a*a*a*a*b", "(.*)*z", "^(([a-z])+.)+[A-Z]([a-z])+$", "a.*b.*c.*d", "(?i)(A|a)*?b"};
    static const char *const SLOW_GLOB[] = {"*a*a*a*a*a*a*a*a*b", "**/**/**/**/**/**/**/a*b", "a**/*/**/*/**/b", "{a,b}{a,b}{a,b}{a,b}{a,b}{a,b}{a,b}{a,b}", "[[[[[[[[[[[[[[[", "{{{{{{{{{{{{{{{{{{{{", "\\"};
    char *big;
    size_t i;
    int64_t t;
    run_t r;
    /* which files: levels, negation, anchors, directories, hidden ones, those of the user */
    IS(run(0, "mkdir -p d/.git d/build d/src/build d/src/x d/.h; cd d; touch top a.o build/1 src/top src/a.o src/k.o src/x/k.o src/x/n.txt .h/1 src/build/2; printf '*.o\\n/top\\nbuild/\\n' >.gitignore; printf '!k.o\\n' >src/.gitignore; printf 'k.o\\n!n.txt' >src/x/.ignore; rg --files; echo; rg --files --no-ignore; echo; rg --files --hidden -g '!.git'; echo; rg --files a.o src/x; echo; cd src; rg --files", NULL),
       0, "src/k.o\nsrc/top\nsrc/x/n.txt\n\na.o\nbuild/1\nsrc/a.o\nsrc/build/2\nsrc/k.o\nsrc/top\nsrc/x/k.o\nsrc/x/n.txt\ntop\n\n.gitignore\n.h/1\nsrc/.gitignore\nsrc/k.o\nsrc/top\nsrc/x/.ignore\nsrc/x/n.txt\n\na.o\nsrc/x/n.txt\n\nk.o\ntop\nx/n.txt\n");
    IS(run(0, "cd d; printf 'foo\\nx\\0y\\n' >bin; echo foo >src/top; rg foo; rg -a foo bin; rg foo bin; rg foo ./src; rg -u foo; rg -N foo; rg -I foo; rg -H foo src/top; rg foo src/top bin; rm -rf ../d", NULL), 0,
       "src/top:1:foo\nfoo\nbinary file matches (found \"\\0\" byte around offset 5)\n./src/top:1:foo\nsrc/top:1:foo\nsrc/top:foo\nfoo\nsrc/top:foo\nsrc/top:1:foo\nbin: binary file matches (found \"\\0\" byte around offset 5)\n");
    /* the status, what stands for nothing found, nothing there */
    IS(run(0, "echo a | rg a; echo $?; echo a | rg b; echo $?; echo a | rg '('; echo $?; rg a nosuch; echo $?; rg; echo $?; rg -q a - nosuch <<<a; echo $?; rg -P a; echo $?", NULL), 0, "a\n0\n1\n2\n2\n2\n0\n2\n");
    /* links: not followed, or once */
    r = run(0, "ln -s nosuch sl && rm sl", NULL);
    ash_mem_free(&r.m);
    if (r.st == 0) {
        IS(run(0, "mkdir -p d/e; echo foo >d/f; ln -s .. d/e/up; ln -s f d/g; ln -s nosuch d/no; ln -s ../d d/self; rg -l foo d; rg -L -l foo d; echo $?; rg -l foo d/g; ls --color=always d; ls -l --color=always d | grep -c 'nosuch'; rm -r d", NULL), 0,
           "d/f\nd/f\nd/g\n2\nd/g\n\033[1;34me" END "\nf\n\033[1;36mg" END "\n\033[1;37;41mno" END "\n\033[1;36mself" END "\n1\n");
    }
    /* a character behind \ is itself, all of its bytes; what breaks off is an error, and no pattern goes on in the next line */
    IS(run(0, "f=$(printf 'caf\\303\\251 \\303\\250'); rg -o '\\\303\251' <<<$f; echo $?; rg -o '[\\\303\251x]' <<<$f; echo $?; rg -o '\\\303\251 \\\303\250' <<<$f; echo $?; rg '\\\303\251\\' <<<$f 2>/dev/null; echo $?; rg '\\' <<<$f; echo $?", NULL), 0, "\303\251\n0\n\303\251\n0\n\303\251 \303\250\n0\n2\n2\n");
    IS(run(0, "for p in '(?<a\\n>XYZ)' '(?P<a\\n>XYZ)' '(?<a' '(?<' 'a\\\\\\nXYZ' 'XYZ\\\\'; do printf \"$p\" >p; rg -f p <<<XYZ 2>/dev/null; echo $?; done; printf '(?<a>XYZ)\\n(?<b>c)\\n' >p; rg -f p <<<XYZ; rm p", NULL), 0, "2\n2\n2\n2\n2\n2\nXYZ\n");
    /* limits of ignore files: told, and the search goes on */
    r = run(0, "mkdir -p d/.git; cd d; touch a b c; seq 5000 >.gitignore; echo a >>.gitignore; rg --files; echo $?; { yes x | head -n 200000; echo b; } >.gitignore; rg --files; { head -c 5000 /dev/zero | tr '\\0' x; printf '\\nb\\n'; } >.gitignore; rg --files; cd ..; rm -r d", NULL);
    CHECK(strstr(err_of(&r), "4096") && strstr(err_of(&r), "256 KiB") && strstr(err_of(&r), "too long"));
    IS(r, 0, "a\nb\nc\n0\na\nb\nc\na\nc\n");
    r = run(0, "p=d; for ((i = 0; i < 70; i++)); do p=$p/d; done; mkdir -p $p; touch $p/a $p/b; q=$p; while [ $q != . ]; do echo a >$q/.ignore; q=$(dirname $q); done; rg --files d | tail -c 4; rm -r d", NULL);
    CHECK(strstr(err_of(&r), "64") != NULL);
    IS(r, 0, "d/b\n");
    /* nothing takes exponential time */
    big = (char *)malloc(200002);
    if (!CHECK(big != NULL)) return;
    memset(big, 'a', 200001), big[200000] = '\n', big[200001] = 0;
    for (i = 0; i < COUNT(SLOW_RE); i++) {
        char script[200];
        snprintf(script, sizeof script, "rg -c '%s'; rg -on '%s' <<<aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa; :", SLOW_RE[i], SLOW_RE[i]);
        t = ash_i_mono();
        r = run(0, script, big);
        if (!CHECK(r.st == 0 && ms_since(t) < 5000 * SLOW)) printf("%s: %d, %d ms\n", SLOW_RE[i], r.st, (int)ms_since(t));
        ash_mem_free(&r.m);
    }
    free(big);
    for (i = 0; i < COUNT(SLOW_GLOB); i++) {
        char script[400];
        snprintf(script, sizeof script, "mkdir -p d/a/a/a/a/a/a/a/a/a/a/a/a/a/a; touch d/a/a/a/a/a/a/a/a/a/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa; echo '%s' >d/.ignore; rg --files d >/dev/null; rg --files -g '%s' d; rm -r d", SLOW_GLOB[i], SLOW_GLOB[i]);
        t = ash_i_mono();
        r = run(0, script, NULL);
        if (!CHECK(r.st == 0 && ms_since(t) < 2000 * SLOW)) printf("%s: %d, %d ms\n", SLOW_GLOB[i], r.st, (int)ms_since(t));
        ash_mem_free(&r.m);
    }
    { /* bytes and rules are steps */
        ash_opts o = opts_of(0);
        o.max_steps = 20000;
        IS(run_with(&o, "yes aaaaaaaaaaaaaaaaaaaa | rg -c b", NULL), ASH_ERR_LIMIT, NULL);
        IS(run_with(&o, "yes aaaaaaaaaaaaaaaaaaaa | rg -c '(a|b)c'", NULL), ASH_ERR_LIMIT, NULL);
    }
    /* what a shell with fewer rights may do */
    IS(run(0, "mkdir -p d/.git; echo foo >d/a; echo a >d/.gitignore; echo foo >d/b", NULL), 0, "");
    IS(run(ASH_RESTRICTED, "rg -n foo d; rg --files -uu -g '!.git' d", NULL), 0, "d/b:1:foo\nd/.gitignore\nd/a\nd/b\n");
    IS(run(ASH_SANDBOX, "echo a foo | rg -o foo; rg foo d; echo $?; rg foo; echo $?; rg --files; echo $?", "x\nfoo 2\n"), 0, "foo\n2\nfoo 2\n0\n2\n");
    /* colors: with always, and on a terminal unless NO_COLOR or TERM=dumb say no */
    IS(run(0, "rg --color=always -n foo d d/b; rg foo d; rg --color=auto foo d; grep --color=always -rn o d/b; grep --color -r foo d/b; grep --color=always -o o d/b; ls --color=auto d; ls -G d", NULL), 0,
       PINK "d/b" END CYAN ":" END GREEN "1" END CYAN ":" END RED "foo" END "\n" PINK "d/b" END CYAN ":" END GREEN "1" END CYAN ":" END RED "foo" END "\nd/b:1:foo\nd/b:1:foo\n"
       PINK "d/b" END CYAN ":" END GREEN "1" END CYAN ":" END "f" RED "o" END RED "o" END "\nd/b:foo\n" RED "o" END "\n" RED "o" END "\na\nb\na\nb\n");
    TTY("", "rg fo d", PINK "d/b" END "\n" GREEN "1" END CYAN ":" END RED "fo" END "o\n");
    TTY("", "rg fo d/b; rg -N fo d/b; rg --no-heading fo d; echo foo | rg fo; rg -c fo d", GREEN "1" END CYAN ":" END RED "fo" END "o\n" RED "fo" END "o\n" PINK "d/b" END CYAN ":" END GREEN "1" END CYAN ":" END RED "fo" END "o\n" RED "fo" END "o\n" PINK "d/b" END CYAN ":" END "1\n");
    TTY("export NO_COLOR=1", "rg fo d; grep fo d/b; ls -d d; diff d/b d/.gitignore", "d/b\n1:foo\nfoo\nd\n1c1\n< foo\n---\n> a\n");
    TTY("export TERM=dumb", "rg fo d; rg --color=always -N fo d/b", "d/b\n1:foo\n" RED "fo" END "o\n");
    TTY("export NO_COLOR=", "grep fo d/b; grep --color=never fo d/b; grep fo d/b | cat; x=$(grep fo d/b); echo $x; diff d/b d/.gitignore", RED "fo" END "o\nfoo\nfoo\nfoo\n" CYAN "1c1" END "\n\033[31m< foo" END "\n---\n" GREEN "> a" END "\n");
    IS(run(0, "cd d; touch x.gz x.sh; chmod +x x.sh; mkdir s; ls --color -1; diff -u --color=always --label a --label b b .gitignore; cd ..; rm -r d", NULL), 0,
       "a\nb\n\033[1;34ms" END "\n" RED "x.gz" END "\n\033[1;32mx.sh" END "\n\033[1m--- a" END "\n\033[1m+++ b" END "\n" CYAN "@@ -1 +1 @@" END "\n\033[31m-foo" END "\n" GREEN "+a" END "\n");
}

/* ------------------------------------------------------------------ jq */

/* scripts for the part `memory`: every allocation in them fails once */
#define JQ_MEMORY \
    "echo '{\"a\":[3,1,{\"b\":\"x\\u00e9\\ud83d\\ude00\"}],\"n\":12345678901234567890}' >s1; jq -S --tab --arg v 1 --argjson w '{\"k\":[1.50]}' '.a[0]+=2|.new={$v,w:$w.k,(\"q\\(1+1)\"):(.a|length)}|del(.a[1])|.n' s1; jq -C . s1; rm s1", \
    "echo '[{\"k\":\"b\",\"v\":2},{\"k\":\"a\",\"v\":1},{\"k\":\"b\",\"v\":3}] 7' | jq -c 'try (group_by(.k)|map({(.[0].k):(map(.v)|add)})|add|to_entries,with_entries(.value|=tostring)) catch \"no\"'; printf 'a,b\\nc' | jq -Rr 'split(\",\")|@csv,@sh,@base64,(join(\"-\")|test(\"^[a-c]-?\";\"i\"))'", \
    "jq -nc '{p:{x:{k:1},y:{k:1}}}|(.p.x.k,.p.y.k,.p,.p.a.x.k,.p.a.y.k,.p.b)|=(if type==\"number\" then .+1 elif .a then empty else {a:.,b:.} end)|.,(\"a.\"|test(\"[[:alpha:].]\"))'", \
    "jq -nc 'def f($n): if $n>0 then $n,f($n-1) else empty end; [f(5)]|sort,unique,(reduce .[] as $x (0;.+$x)),[foreach .[] as $x (0;.+$x)],[paths],[limit(2;.[])],(tojson|fromjson),index(3),flatten,min,any'; echo '{\"a\":[1,' | jq .; jq -n '1+\"a\"'; jq -n '1+'; seq 9 | jq -s 'map(select(.%2==0))|{a:.}*{b:.}'",

static void jq_tool(void) {
    static const char *const BAD[] = {"[1,]", "{\"a\":1,}", "{\"a\"}", "{a:1}", "[1 2]", "[1", "{", "]", "\"a", "'a'", "tru", "nulll", "01", "1.", ".5", "+1", "1e", "-", "0x1", "NaN", "nan", "Infinity", "-Infinity", "[1}", "{\"a\":1]", "\"\\x\"", "\"\\u12\"", "\"\\u12g4\"", "\"\t\"", "\"\001\"", "\"a\nb\"",
                                      "\"\\ud83d\"", "\"\\ude00\"", "\"\\ud83dx\"", "\"\\ud83d\\u0041\"", "\"\\ud83d\\ud83d\"", "\"\\ude00\\ud83d\"", "{\"\\ud83d\":1}", "1,2", "{1:2}", "[,1]", "/**/1", "[1]]"};
    static const char *const ENDLESS[] = {"jq -n 'def f: f; f'", "jq -n 'last(range(1e18))'", "jq -n '[range(1e18)]'", "jq -n 'reduce range(1e18) as $x (0;.+$x)'", "yes 1 | jq -n 'last(inputs)'", "yes '[' | jq .", "yes 'a b' | jq -R 'select(.==1)'", "yes 12 | tr -d '\\n' | jq -s ."};
    /* what LIB is made of takes the word of LIB for its arguments: no program can say these */
    static const char *const OWN[] = {"_limit(1;2)", "_limit(1,2;\"a\")", "[limit(1;_limit(1;2))]", "[]|_sort([1,2,3])", "[]|_sort(\"AAAAAAAAAAAAAAAA\")", "[1]|_sort(.[])", "[]|_group([1,2,3])", "1|_group(1)", "_op(.;1;2)", "_nosuch", "_", "def f:_sort(.);1", "def _limit(f):1;_limit(1;2)"};
    size_t i;
    int64_t t;
    run_t r;
    ash_opts o;
    for (i = 0; i < COUNT(OWN); i++) {
        char s[100];
        snprintf(s, sizeof s, "jq -nc '%s'", OWN[i]);
        r = run(0, s, NULL);
        if (!CHECK(r.st == 3 && strstr(err_of(&r), "is not defined") && !*out_of(&r))) printf("%s: %d, %s%s", s, r.st, out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
    }
    IS(run(0, "jq -nc 'def _sort(f):7; def _x:8; _sort(1),_x,([3,1]|sort,sort_by(-.),(group_by(.)|length)),[limit(2;1,2,3)]'", NULL), 0, "7\n8\n[1,3]\n[3,1]\n2\n[1,2]\n");
    /* what goes away by |= is nothing a filter could see, and nothing of where it is in memory */
    IS(run(0, "jq -c '(.a,.a)|=(if .==10 then empty else tostring end)|.,.a'; jq -nc '{a:10}|(.a,.b,.a,.a)|=(if .==10 then empty else [.] end)'", "{\"a\":10}"), 0, "{}\nnull\n{\"b\":[null]}\n");
    for (i = 0; i < COUNT(BAD); i++) { /* nothing is guessed, and the status is 5 */
        r = run(0, "jq -c .", BAD[i]);
        if (!CHECK(r.st == 5 && strstr(err_of(&r), "parse error"))) printf("%s: %d, %s", BAD[i], r.st, err_of(&r));
        ash_mem_free(&r.m);
        r = run(0, "jq -R 'try fromjson catch \"bad\"' | sort -u", BAD[i]);
        if (!strchr(BAD[i], '\n') && !CHECK(r.st == 0 && !strcmp(out_of(&r), "\"bad\"\n"))) printf("fromjson %s: %d, %s", BAD[i], r.st, out_of(&r));
        ash_mem_free(&r.m);
    }
    IS(run(0, "jq -c '.,length,utf8bytelength'", "\"\\ud83d\\ude00\\u0000\\u00e9\\uffff\""), 0, "\"\360\237\230\200\\u0000\303\251\357\277\277\"\n4\n10\n");
    IS(run(0, "jq -c .; echo $?", "1 {\"a\":[]}\n2 [3 4]\n5\n"), 0, "1\n{\"a\":[]}\n2\n5\n"); /* up to what is wrong, and no further */
    IS(run(0, "jq -nc '[inputs]'; echo $?; jq -n 'try input catch 7'; echo $?; jq -s .; echo $?", "[1 2]"), 0, "5\n7\n0\n[]\n0\n");
    /* numbers keep what was written */
    IS(run(0, "jq -c '.,(.[0]==.[1]),(.[0]<.[1]),map(.+0),(.[2]|tostring)'", "[12345678901234567890,12345678901234567891,1.000,-0,9007199254740993]"), 0,
       "[12345678901234567890,12345678901234567891,1.000,-0,9007199254740993]\nfalse\ntrue\n[12345678901234567000,12345678901234567000,1,0,9007199254740992]\n\"1.000\"\n");
    /* 64 levels and no more: of the data, of what is made, of the filter */
    IS(run(0, "n() { printf \"%0$1d\" 0 | tr 0 \"$2\"; }; { n 64 '['; n 64 ']'; } >s1; { n 65 '['; n 65 ']'; } >s2; jq -c . s1 | cmp - s1 2>/dev/null; jq -c . s1 | wc -c; jq . s2; echo $?; jq -c '[.]' s1; echo $?; jq -R fromjson s2; echo $?; rm s1 s2", NULL), 0, "129\n5\n5\n5\n");
    IS(run(0, "jq -n 'reduce range(63) as $i ([];[.])|tojson|length'; jq -n 'reduce range(64) as $i ([];[.])'; echo $?", NULL), 0, "128\n5\n");
    IS(run(0, "n() { printf \"%0$1d\" 0 | tr 0 \"$2\"; }; jq -n \"$(n 50 '(')1$(n 50 ')')\"; for k in 66 5000; do jq -n \"$(n $k '(')1$(n $k ')')\"; echo $?; jq -n \"$(n $k '[')1$(n $k ']')\"; echo $?; jq -n \"0$(n $k -)1\"; echo $?; done", NULL), 0, "1\n3\n3\n3\n3\n3\n3\n");
    /* whatever has no end is stopped by steps; what grows by memory */
    for (i = 0; i < COUNT(ENDLESS); i++) {
        o = opts_of(0), o.max_steps = 200000;
        r = run_with(&o, ENDLESS[i], NULL);
        if (!CHECK(r.st == ASH_ERR_LIMIT || (r.st == 5 && r.m.err_n))) printf("%s: %d\n", ENDLESS[i], r.st);
        ash_mem_free(&r.m);
    }
    o = opts_of(0), o.max_expand_bytes = 65536;
    r = run_with(&o, "jq -n '[range(1e9)]'; echo $?; jq -n 'reduce range(64) as $i (\"a\";.+.)'; echo $?; jq -n 'def f: 1+f; f'; echo $?; jq -n 'def f: [f]; f'; echo $?; echo on", NULL);
    CHECK(r.m.err_n && !strstr(out_of(&r), "0\n"));
    ash_mem_free(&r.m);
    /* close to that limit it does not go through its memory for every little thing, and what it does there counts */
    t = ash_i_mono();
    IS(run_with(&o, "jq -n '[range(1e9)]' 2>/dev/null; echo $?; jq -n 'reduce range(1e9) as $i (\"\";.+\"a\")' 2>/dev/null; echo $?", NULL), 0, "5\n5\n");
    CHECK(ms_since(t) < 3000 * SLOW);
    o.max_steps = 300;
    IS(run_with(&o, "jq -n '[range(1e9)]'", NULL), ASH_ERR_LIMIT, "");
    o.max_steps = 0;
    IS(run_with(&o, "seq 60000 | sed 's/.*/{\"id\":&,\"text\":\"some text that takes its place &\",\"list\":[1,2,3]}/' | jq -c 'select(.id%20000==0)|{id,n:(.list|add)}'", NULL), 0, "{\"id\":20000,\"n\":6}\n{\"id\":40000,\"n\":6}\n{\"id\":60000,\"n\":6}\n"); /* 4 MB pass where 2 fit */
    t = ash_i_mono();
    IS(run(0, "jq -n 'reduce range(60) as $i (\"\";.+\"a\")|test(\"(a*)*b\"),test(\"(a|aa)+$\"),test(\"(a?){30}a{30}$\")'; jq -n 'reduce range(20000) as $i ({};.[\"k\\($i)\"]=$i)|length'", NULL), 0, "false\ntrue\ntrue\n20000\n");
    CHECK(ms_since(t) < 5000 * SLOW);
    /* a text that grew into another one is still what it was */
    IS(run(0, "jq -nr '(\"a\"+\"b\") as $x|($x+\"c\") as $y|(\"ab\"|test($x)),(\"AB\"|test($x;\"i\"+\"\")),$x,$y,($x|error)' 2>&1; jq -n '(\"i\"+\"g\") as $f|($f+\"z\") as $y|\"AB\"|test(\"ab\";$f)'; jq -n '\"a\\u0000b\"|test(\"a\\u0000b\"),test(\"a\\u0000c\")'", NULL), 0,
       "true\ntrue\nab\nabc\njq: error (at <unknown>): ab\ntrue\ntrue\nfalse\n");
    /* what a shell with fewer rights may do */
    IS(run(0, "echo '{\"a\":1}' >s1; echo .a >s2", NULL), 0, "");
    IS(run(ASH_RESTRICTED, "jq .a s1; jq -f s2 s1; jq .a <s1", NULL), 0, "1\n1\n1\n");
    IS(run(ASH_SANDBOX, "jq .a; jq .a s1; echo $?; jq -n -f s2; echo $?", "{\"a\":2}"), 0, "2\n2\n2\n");
    IS(run(0, "rm s1 s2; jq . s1; echo $?; jq -n --arg a; echo $?; jq --nosuch .; echo $?; jq -n '-1'; jq -.a", "{\"a\":3}"), 0, "2\n2\n2\n-1\n-3\n");
    /* a mark that says UTF-8 is none of the data; lines may end as on Windows */
    IS(run(0, "jq -c .", "\357\273\277{\"a\":1}\r\n[2]\r\n"), 0, "{\"a\":1}\n[2]\n");
}

/* ------------------------------------------------------------------ awk */

/* scripts for the part `memory`: every allocation in them fails once */
#define AWK_MEMORY                                                                                                                                                              \
    "printf 'b 2\\na 1\\nb 3\\n' | awk -v 'p=x\\ty' '{ s[$1] += $2; $3 = p; n = split($0, w); t = t w[n] } function f(m, k) { m[k, 1]; return k k } END { for (k in s) print k, s[k] | \"sort\"; close(\"sort\"); print t f(fresh, 7), length(fresh) }'", \
        "awk 'BEGIN { print \"b\" > \"s1\"; print \"a c\" > \"s1\"; close(\"s1\"); while ((getline l < \"s1\") > 0) x = x l; \"echo q r\" | getline; $4 = x; gsub(/[a-c]/, \"<&>\"); sub(\"r\", \"\\\\&&\"); print; print toupper(substr($0, 2, 5)) sprintf(\"%5.1f|%s\", 2.25, x); system(\"echo z\") }'; rm s1", \
        "printf 'header\\r\\na\\tb\\r\\n' | awk 'BEGIN { RS = \"\\\\r\\n\"; p = \"\\\\x09|\\\\\" } /\\t/ { n = split($0, w, p); print n w[2] } { sub(/[\\r\\015]?r$/, \"!\"); print; print match($0, \"\\\\141\") }'",                              \
        "echo 'BEGIN { RS = \"\"; FS = \"[:;]\" } /x/, /y/ { print NR, $2; delete a; a[NR] = $2; if (match($0, \"b+\")) print RSTART }' >s1; printf 'x:b\\n\\ny;bb\\n' | awk -f s1 -; rm s1",
/* a \\ and what stands behind it in a pattern: a character, whichever way the pattern comes, and never the letter */
static void awk_escapes(void) {
    static const struct {
        const char *s;
        int ch;
    } E[] = {{"\\t", 9}, {"\\n", 10}, {"\\v", 11}, {"\\f", 12}, {"\\r", 13}, {"\\a", 7}, {"\\b", 8}, {"\\7", 7}, {"\\11", 9}, {"\\015", 13}, {"\\x0d", 13}, {"\\xD", 13}, {"\\x1F", 31}, {"\\037", 31}, {"\\177", 127}};
    static const char *const P[] = {"/%s/", "/[%s]/", "/(%s)/", "/x?%s{1,3}/", "\"%s\"", "\"[%s]\"", "\"\\%s\"", "\"[\\%s]\"", "\"\\%s+\""};
    /* there is nothing behind the last \\, or not what should be; numbers that are too big; pairs */
    static const char *const ODD[] = {"\\", "a\\", "a|\\", "(\\", "[\\", "[a\\", "\\\\\\", "\\x", "\\xZZ", "[\\x]", "\\x0", "\\777", "\\400", "\\377", "[\\377]", "\\0", "\\00", "\\000", "\\0123", "[\\0]", "\\8", "\\9a", "\\303\\251", "\\xc3", "\\r{1,100000}", "\\r{32767}", "(\\r{255}){255}", "\\r{,}", "\\r{", "[\\r-\\t]", "[\\t-\\r]", "[\\]", "[\\]]", "[^\\]", "[[:\\a:]]", "\\\n", "\\\303\251", "\\\303", "\\\377"};
    char s[700], pat[40];
    size_t i, k;
    uint32_t seed = 1;
    for (i = 0; i < COUNT(E); i++) {
        for (k = 0; k < COUNT(P); k++) {
            snprintf(pat, sizeof pat, P[k], E[i].s);
            snprintf(s, sizeof s, "awk 'BEGIN { c = sprintf(\"%%c\", %d); s = \"header cat fun off verb cab x0d 015\"; t = u = \"a\" c \"b\"; print c ~ %s, s ~ %s, c !~ %s, sub(%s, \"-\", t) t, gsub(%s, \"&&\", u) length(u), match(\"ab\" c, %s), split(\"r\" c \"t\", w, %s) w[2], sub(%s, \"\", s) }'", E[i].ch, pat, pat, pat, pat, pat, pat, pat, pat);
            if (!IS(run(0, s, NULL), 0, "1 0 0 1a-b 14 3 2t 0\n")) printf("%s\n", s);
            if (k < 4) continue; /* the same between fields and between records */
            snprintf(s, sizeof s, "printf 'r\\%03o1t\\%03o2n' | tee s1 | awk 'BEGIN { FS = %s } { print NF, $2 }'; awk 'BEGIN { RS = %s } END { print NR, $0 }' s1; rm s1", E[i].ch, E[i].ch, pat, pat);
            if (!IS(run(0, s, NULL), 0, E[i].ch == '\n' ? "1 \n1 \n1 \n3 2n\n" : "3 1t\n3 2n\n")) printf("%s\n", s); /* a line is a record */
        }
        /* four of them: one, and the letters behind it */
        snprintf(s, sizeof s, "awk 'BEGIN { c = sprintf(\"%%c\", %d); print c ~ \"\\\\\\%s\", \"a\\%s\" ~ \"a\\\\\\%s$\", \"a%s\" ~ /\\%s/ }'", E[i].ch, E[i].s, E[i].s, E[i].s, E[i].s, E[i].s);
        if (!IS(run(0, s, NULL), 0, "0 1 0\n")) printf("%s\n", s);
    }
    IS(run(0, "awk 'BEGIN { print \"\\\\\" ~ \"\\\\\", \"x\" ~ \"\\\\\", \"a/b\" ~ /\\//, \"ab\" ~ /\\//, \"\\303\\251\" ~ /^.$/, \"\\303\\251\" ~ /^\\303\\251$/, \"\\303\\251\" ~ /^\\xc3\\xa9+$/ }'", NULL), 0, "1 0 1 0 1 1 1\n");
    /* the end of a line behind one; the last of a text; in what the command line gives */
    IS(run(0, "awk 'BEGIN { print \"a\\\nb\", \"c\\\\\" }'; awk -v 'x=a\\' -v 'y=\\r\\/\\\"\\q' 'BEGIN { print x, length(x), length(y), y ~ /^\\r\\/\"\\\\q$/ }'", NULL), 0, "ab c\\\na\\ 2 5 1\n");
    for (i = 0; i < COUNT(ODD) + 3000; i++) { /* it ends, with an answer or with an error */
        static const char SOME[] = "\\\\\\\\\\\\0123789xrtbfaZ[]{},()|*+?^$.-:\303\377";
        const int listed = i < COUNT(ODD);
        run_t r;
        ash_opts o = opts_of(0);
        if (listed) {
            snprintf(pat, sizeof pat, "%s", ODD[i]);
        } else {
            size_t n;
            seed = seed * 1103515245u + 12345u;
            for (k = 0, n = 1 + (seed >> 16) % 12; k < n; k++) seed = seed * 1103515245u + 12345u, pat[k] = SOME[(seed >> 16) % (sizeof SOME - 1)];
            pat[k] = 0;
        }
        o.max_steps = 100000;
        snprintf(s, sizeof s, "p='%s'; awk '{ n += gsub($1, \"&\", $2) + split(\"a\\r\\tb\", w, $1) } END { exit 0 }' <<<\"$p rtx0\"; [ $? = 0 -o $? = 2 ] && awk 'BEGIN { x = \"a\\rb\"; exit x ~ /%s/ ? 0 : 1 }'; [ $? -lt 3 ]", pat, strchr(pat, '/') || strchr(pat, '\n') ? "\\\\" : pat);
        r = run_with(&o, s, NULL);
        if (!CHECK(!r.st)) printf("\"%s\": %d, %s\n", pat, r.st, err_of(&r));
        ash_mem_free(&r.m);
    }
}
static void awk_tool(void) {
    /* each starts a program, or writes a file */
    static const char *const W[] = {"print \"x\" > \"f\"", "print \"x\" >> \"f\"", "printf \"x\" > (\"f\" 1)", "print \"x\" | \"cat\"", "print | \"cat >f\"", "\"echo x\" | getline", "\"echo x\" | getline y", "system(\"echo x\")",
                                    "x = system(\"\")", "\"cat keep\" | getline a[1]", "print \"x\" > \"/dev/tty\"", "print \"x\" > ARGV[0]", "f = \"./f\"; print > f"};
    /* no end by themselves */
    static const char *const FOREVER[] = {"BEGIN { while (1); }", "BEGIN { for (;;) x++ }", "BEGIN { do x = 1; while (x) }", "function f() { while (1) g() } function g() { } BEGIN { f() }", "BEGIN { while (1) { a[++n % 50] = n; delete a } }",
                                          "BEGIN { while (1) { x = \"a\"; gsub(/a/, \"b\", x) } }", "BEGIN { while (1) \"x\" ~ (\"y\" ++i) }", "BEGIN { while (1) split(\"a b\", a) }", "BEGIN { while (1) $(i++ % 100) = i }",
                                          "BEGIN { while (1) x = sprintf(\"%1000d\", 1) }", "BEGIN { while (1) getline x < \"/dev/null\" }", "BEGIN { while (1) x = substr(\"abc\", 2) x == 1 }", "BEGIN { while (1) for (k in a) ; }"};
    /* little programs that ask for much: an error, or the limit, and soon */
    static const char *const HUGE_[] = {"BEGIN { x = \"abcdefgh\"; while (1) x = x x }", "BEGIN { while (1) a[++i] = i }", "BEGIN { while (1) a[++i, \"abcdefghijklmnopqrstuvwxyz\"]; }", "BEGIN { $1000000000 = 1 }", "BEGIN { NF = 1e18 }", "BEGIN { NF = -1 }",
                                        "BEGIN { $-1 = 1 }", "BEGIN { printf \"%1000001d\", 1 }", "BEGIN { printf \"%*d\", 1e300, 1 }", "BEGIN { printf \"%.99999999999999999999f\", 1 }", "BEGIN { x = \"a\"; for (;;) gsub(/a/, \"&&&&\", x) }",
                                        "function f(n) { return f(n + 1) } BEGIN { f(1) }", "function f(n) { return g(n) } function g(n) { return f(n) } BEGIN { f() }", "BEGIN { x = \"a\" ~ /((a{1,200}){1,200}){1,200}/ }", "BEGIN { while (1) print \"x\" > (\"/dev/null/\" i++) }"};
    static const char *const FORMATS[] = {"%n", "%s%s%s%s%s%s%s%s", "%", "%5", "%*", "%-", "%.*", "%hhn%lln", "%1$s", "%99999999999999999999d", "%.2147483648s", "%*.*d", "%c%c%c", "%#+- 0", "%ls%S%C%p%m%v", "%'d"};
    char s[400], out[40];
    size_t i, k;
    ash_opts o;
    int64_t t;
    awk_escapes();
    IS(run(0, "echo keep >keep", NULL), 0, "");
    for (i = 0; i < 2 * COUNT(W); i++) {
        run_t r;
        snprintf(s, sizeof s, "awk 'BEGIN { print \"before\"; %s; print \"after\" }'; echo $?%s", W[i / 2], i % 2 ? "" : "; ls");
        r = run(i % 2 ? ASH_SANDBOX : ASH_RESTRICTED, s, NULL);
        if (!CHECK(!r.st && !strcmp(out_of(&r), i % 2 ? "before\n126\n" : "before\n126\nkeep\n") && r.m.err_n)) printf("%s: \"%s\", \"%s\"\n", s, out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
    }
    IS(run(ASH_RESTRICTED, "awk 'BEGIN { print 1 > \"/dev/stdout\"; print 2 > \"/dev/stderr\"; getline x < \"keep\"; print x } END { print NR }' keep; echo $?", NULL), 0, "1\nkeep\n1\n0\n");
    IS(run(ASH_SANDBOX, "echo a b | awk '{ print $2; print (getline x < \"keep\") }'; awk -f keep; awk 1 keep; echo $?", NULL), 0, "b\n-1\n2\n");
    IS(run(0, "rm keep", NULL), 0, "");
    for (i = 0; i < COUNT(FOREVER) + COUNT(HUGE_); i++) {
        const int huge = i >= COUNT(FOREVER);
        run_t r;
        o = opts_of(0), o.max_steps = huge ? 200000 : 5000;
        snprintf(s, sizeof s, "awk '%s'", huge ? HUGE_[i - COUNT(FOREVER)] : FOREVER[i]);
        t = ash_i_mono();
        r = run_with(&o, s, NULL);
        if (!CHECK((r.st == ASH_ERR_LIMIT || (huge && r.st == 2 && r.m.err_n)) && ms_since(t) < 5000 * SLOW)) printf("%s: %d, %d ms, \"%s\"\n", s, r.st, (int)ms_since(t), err_of(&r));
        ash_mem_free(&r.m);
    }
    /* nothing piles up: ten million bytes go through a variable, where 320,000 may be there at a time */
    o = opts_of(0), o.max_expand_bytes = 10000;
    IS(run_with(&o, "awk 'function f(x) { return x \"y\" } BEGIN { for (i = 0; i < 20000; i++) { x = sprintf(\"%500d\", i); y = f(x) x; gsub(/ /, \"\", y); a[i % 10] = y; $3 = x; x ~ (\"z\" i) } print length(y), length(a) }'; echo $?", NULL), 0, "11 10\n0\n");
    IS(run_with(&o, "awk 'BEGIN { x = \"0123456789\"; while (1) x = x x }'; echo $?", NULL), 0, "2\n");
    IS(run_with(&o, "yes 0123456789 | head -c 400000 | tr -d '\\n' | awk '{ print length }'; echo $?", NULL), 0, "2\n");
    IS(run_with(&o, "awk 'BEGIN { x = sprintf(\"%1000d\", 1); while (n++ < 400) p = p \"x \"; print \"BEGIN { x = sprintf(\\\"%1000d\\\", 1); print length(\" p \") }\" }' >p; awk -f p; echo $?; rm p", NULL), 0, "2\n"); /* one join of many */
    /* an error right behind a pattern, a text, a name: what was made of them is given back (the count at the end says so) */
    IS(run(0, "for p in '/a|b/ @' '/a/ \"x' 'BEGIN { x ~ /a/ /(/ }' 'function f(a, b) { a } /b/ `' '{ \"a\" @ }' '/a/, /b/ }'; do awk \"$p\" 2>/dev/null; echo $?; done", NULL), 0, "2\n2\n2\n2\n2\n2\n");
    for (i = 0; i < COUNT(FORMATS); i++) {
        run_t r;
        snprintf(s, sizeof s, "awk 'BEGIN { x = sprintf(\"%s\", 1, 2, 3); printf \"%s\"; print length(x) < 100 }'; echo $?", FORMATS[i], FORMATS[i]);
        r = run(0, s, NULL);
        if (!CHECK(!r.st && r.m.out_n < 60 && (r.m.err_n ? strstr(out_of(&r), "2\n") : strstr(out_of(&r), "1\n0\n")))) printf("%s: \"%s\", \"%s\"\n", FORMATS[i], out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
    }
    IS(run(0, "for e in '1 / 0' '1 % 0' 'x / y' 'x /= 0' 'x %= y' '1 / \"a\"' '1 / 1e-400'; do awk \"BEGIN { print 1; $e; print 2 }\"; echo $?; done", NULL), 0, "1\n2\n1\n2\n1\n2\n1\n2\n1\n2\n1\n2\n1\n2\n");
    IS(run(0, "awk 'function f(n) { return n ? f(n - 1) + 1 : 0 } BEGIN { print f(60); print f(64) }'; echo $?", NULL), 0, "60\n2\n");
    /* rounding as in C, not as in the library of this system; whole results come out whole */
    IS(run(0, "awk 'BEGIN { printf \"%.0f %.0f %.1f %.2f %.0e %.3g\\n\", 0.5, 2.5, 0.25, 1.125, 25, 1.125; print 3 ^ 30, 10 ^ 15, 2 ^ 0.5, 5 ^ -1 == .2, exp(1), log(exp(2)), sin(1), cos(1), atan2(0, -1), sqrt(2), 2 ^ 1024, log(0) }'", NULL), 0,
       "0 2 0.2 1.12 2e+01 1.12\n205891132094649 1000000000000000 1.41421 1 2.71828 2 0.841471 0.540302 3.14159 1.41421 +inf -inf\n");
    /* the order of what comes from here and from there */
    IS(run(0, "awk 'BEGIN { printf \"a\"; system(\"printf b\"); printf \"c\"; print \"d\" | \"cat\"; close(\"cat\"); \"printf e\" | getline x; print x; system(\"exit 7\"); print system(\"exit 7\"), close(\"nothing\") }'", NULL), 0, "abcd\ne\n7 -1\n");
    IS(run(0, "awk 'BEGIN { print \"x\" > \"f\"; system(\"cat f\"); print \"y\" > \"f\"; close(\"f\"); while ((getline l < \"f\") > 0) print \"got \" l }'; v=1; awk 'BEGIN { system(\"v=2; cd /; exit\") }'; echo $v; rm f", NULL), 0, "x\ngot x\ngot y\n1\n");
    /* a line without end, one of zeros, one that is no UTF-8 */
    IS(run(0, "printf 'a\\0b\\n\\377\\342\\202' | awk '{ print length($0), NF; n += length($0) } END { print n }'; head -c 100000 /dev/zero | awk '{ print length }'", NULL), 0, "3 1\n3 1\n6\n100000\n");
    IS(run(0, "for r in ab '' '[a-c]+'; do awk -v \"RS=$r\" '{ print } END { print NR }' </dev/null; printf 'xaby\\n\\nz' | awk -v \"RS=$r\" '{ printf \"%s,\", $0 } END { print NR }'; done", NULL), 0, "0\nx,y\n\nz,2\n0\nxaby,z,2\n0\nx,y\n\nz,2\n");
    /* many fields, many elements, many patterns: not in a time that grows as their square */
    t = ash_i_mono();
    IS(run(0, "seq 100000 | tr '\\n' ' ' | awk '{ for (i = 1; i <= NF; i++) s += $i; $1 = \"x\"; print NF, s, length($0) }'; seq 100000 | awk '{ a[$1] = $1 } END { for (k in a) { n++; delete a[k] } print n, length(a) }'; awk 'BEGIN { for (i = 0; i < 3000; i++) n += \"b\" i ~ (\"^b\" i \"$\"); print n }'", NULL), 0,
       "100000 5000050000 588894\n100000 0\n3000\n");
    CHECK(ms_since(t) < 5000 * SLOW);
    /* it ends when the reader has gone, and when the host says so */
    IS(run(0, "awk 'BEGIN { while (1) print \"y\" }' | head -n 2", NULL), 0, "y\ny\n");
    for (k = 0; k < 2; k++) {
        snprintf(out, sizeof out, "%d\n", k ? 3 : 0);
        snprintf(s, sizeof s, "awk 'BEGIN { exit %d } END { %s }'; echo $?", k ? 3 : 1, k ? "" : "exit 0");
        IS(run(0, s, NULL), 0, out);
    }
}

/* ------------------------------------------------------------------ tar */

/* scripts for the part `memory`: every allocation in them fails once */
#define TAR_MEMORY \
    "mkdir -p d/e; echo 1 >d/a; ln d/a d/b; echo 22 >d/e/c; tar cf s1 --mtime=@0 d; tar tvf s1 --exclude=b; mkdir d2; tar xf s1 -C d2; tar xOf s1 d/e/c; ls d2/d; tar -xvf s1 -C d2 --strip-components=1 d/e", \
    "mkdir d; echo 1 >d/a; tar czf s1.tgz --mtime=@0 d; tar xzf s1.tgz -C d --strip-components=1; tar --zstd -cf s2 -C d a; tar tf s2; tar tf s1.tgz none", \
    "n=$(printf 'n%.0s' {1..70}); mkdir -p d/$n/$n; echo 1 >d/$n/$n/$n; tar cf - d | tar xvf - --strip-components=2 -C d; tar xf d s2; ls d", UNZIP_MEMORY
/* d/, d/a with Deflate, d/e/z with Zstandard */
#ifdef ASH_NO_PACK
#define UNZIP_MEMORY "unzip s1",
#else
#define UNZIP_MEMORY \
    "printf '" \
    "PK\\003\\004\\024\\000\\000\\000\\000\\000\\000\\220nW\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\002\\000\\000\\000d/PK\\003\\004" \
    "\\024\\000\\000\\000\\010\\000\\000\\220nWS\\374Qg\\007\\000\\000\\000\\002\\000\\000\\000\\003\\000\\000\\000d/a\\001\\002\\000\\375\\377\\061\\012PK\\003\\004" \
    "\\024\\000\\000\\000\\135\\000\\000\\220nW\\203U\\013\\325\\014\\000\\000\\000\\003\\000\\000\\000\\005\\000\\000\\000d/e/z\\050\\265/\\375\\040\\003\\031\\000" \
    "\\000\\062\\062\\012PK\\001\\002\\024\\003\\024\\000\\000\\000\\000\\000\\000\\220nW\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\002" \
    "\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\355A\\000\\000\\000\\000d/PK\\001\\002\\024\\003\\024\\000\\000\\000\\010\\000\\000\\220nWS\\374Qg" \
    "\\007\\000\\000\\000\\002\\000\\000\\000\\003\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\000\\244\\201\\040\\000\\000\\000d/aPK\\001\\002\\024" \
    "\\003\\024\\000\\000\\000\\135\\000\\000\\220nW\\203U\\013\\325\\014\\000\\000\\000\\003\\000\\000\\000\\005\\000\\000\\000\\000\\000\\000\\000\\000\\000" \
    "\\000\\000\\244\\201H\\000\\000\\000d/e/zPK\\005\\006\\000\\000\\000\\000\\003\\000\\003\\000\\224\\000\\000\\000w\\000\\000\\000\\000\\000" \
    "' >s1; unzip -l s1; unzip s1; cat d/a d/e/z; echo old >d/a; unzip -n s1; echo A | unzip s1 'd/*'; cat s1 | unzip -p - d/a; unzip -qoj s1 none d/a -d d2; ls d2",
#endif

static uint8_t g_ar[1 << 21];
static size_t g_ar_n;
static void ar_put(const void *p, size_t n) {
    if (!CHECK(g_ar_n + n <= sizeof g_ar)) return;
    if (p) memcpy(g_ar + g_ar_n, p, n);
    else memset(g_ar + g_ar_n, 0, n);
    g_ar_n += n;
}
static void ar_sum(uint8_t *h, int is_signed) {
    char s[8];
    int i, n = 0;
    memset(h + 148, ' ', 8);
    for (i = 0; i < 512; i++) n += is_signed ? (int8_t)h[i] : h[i];
    snprintf(s, sizeof s, "%06o", (unsigned)n);
    memcpy(h + 148, s, 7);
}
static uint8_t *ar_head(const char *name, int type, const char *link, size_t size) { /* the header, for changes: then ar_sum */
    uint8_t *const h = g_ar + g_ar_n;
    char s[16];
    ar_put(NULL, 512);
    memcpy(h, name, MIN(strlen(name), 100));
    memcpy(h + 100, "0000644\0" "0000001\0" "0000002", 23);
    snprintf(s, sizeof s, "%011o", (unsigned)size);
    memcpy(h + 124, s, 11);
    memcpy(h + 136, "14524770400", 11);
    h[156] = (uint8_t)type;
    memcpy(h + 157, link, MIN(strlen(link), 100));
    memcpy(h + 257, "ustar\0" "00", 8);
    ar_sum(h, 0);
    return h;
}
static void ar_data(const void *p, size_t n) {
    ar_put(p, n);
    ar_put(NULL, -n & 511);
}
static void ar_add(const char *name, int type, const char *link, const char *text) {
    ar_head(name, type, link, strlen(text));
    ar_data(text, strlen(text));
}
static run_t ar_run(const ash_opts *o, const char *script, size_t n) { /* with n bytes of the archive as standard input */
    run_t r;
    ash_io io;
    ash_shell *sh;
    memset(&r, 0, sizeof r);
    r.m.in = (const char *)g_ar, r.m.in_n = n;
    ash_io_memory(&io, &r.m);
    r.st = ash_open(&sh, o);
    if (r.st) return r;
    r.st = ash_set_io(sh, &io);
    if (!r.st) r.st = ash_eval(sh, script, ASH_NTS);
    if (r.st >= 0) r.st = ash_finish(sh);
    ash_close(sh);
    return r;
}
static run_t ar(const char *script) {
    const ash_opts o = opts_of(0);
    return ar_run(&o, script, g_ar_n);
}
/* NAME|TYPE|LINK|DATA, one a line */
static void ar_list(const char *s) {
    char f[4][300];
    g_ar_n = 0;
    while (*s) {
        int i;
        for (i = 0; i < 4; i++) {
            const size_t n = strcspn(s, "|\n");
            memcpy(f[i], s, n), f[i][n] = 0;
            s += n;
            if (*s == '|') s++;
        }
        if (*s) s++;
        ar_add(f[0], f[1][0], f[2], f[3]);
    }
    ar_put(NULL, 1024);
}
#define LET_IN "chmod -R u+rwX in 2>/dev/null; " /* the directories of these archives have mode 644: root alone gets into them */
#define NOTHING_ELSE "find . -path ./in -prune -o -print | sort | tr '\\n' ' '; cat out/secret; stat -c %Y out out/secret; " LET_IN "rm -rf in"
#define AS_BEFORE ". ./out ./out/secret secret\n1000000000\n1000000000\n"
#ifdef ASH_NO_PACK
static void zip_tool(int links) {
    run_t r = run(0, "unzip a.zip", NULL);
    (void)links;
    CHECK(r.st == 81 && strstr(err_of(&r), "acuens/pack"));
    ash_mem_free(&r.m);
    IS(run(0, "ls; rm -r out", NULL), 0, "out\n");
}
#else
/* a ZIP archive in g_ar, byte for byte: headers and data, then the central directory, which waits in g_dir */
static uint8_t g_dir[1 << 17];
static size_t g_dir_n, g_zips, g_dir_at, g_end_at;
static void set_le(uint8_t *p, uint64_t v, int n) {
    for (; n--; v >>= 8) *p++ = (uint8_t)v;
}
static uint32_t crc_of(const void *p, size_t n) {
    uint32_t c = 0xffffffff;
    size_t i;
    for (i = 0; i < 8 * n; i++) c = c >> 1 ^ (((c ^ (uint32_t)(((const uint8_t *)p)[i / 8] >> i % 8)) & 1) ? 0xedb88320 : 0);
    return ~c;
}
static void zip_new(void) { g_ar_n = g_dir_n = g_zips = 0; }
static void zip_put(const char *name, int method, unsigned mode, const void *data, size_t packed, size_t size, uint32_t crc) {
    uint8_t h[46] = "PK\1\2\x14\3\x14";
    const size_t n = strlen(name);
    set_le(h + 10, (uint64_t)method, 2), set_le(h + 12, 0x576e9000, 4), set_le(h + 16, crc, 4), set_le(h + 20, packed, 4), set_le(h + 24, size, 4);
    set_le(h + 28, n, 2), set_le(h + 40, mode, 2), set_le(h + 42, g_ar_n, 4);
    if (!CHECK(g_dir_n + 46 + n <= sizeof g_dir)) return;
    memcpy(g_dir + g_dir_n, h, 46), memcpy(g_dir + g_dir_n + 46, name, n), g_dir_n += 46 + n, g_zips++;
    ar_put("PK\3\4", 4), ar_put(h + 6, 26), ar_put(name, n), ar_put(data, packed);
}
static void zip_text(const char *name, unsigned mode, const char *s) { zip_put(name, 0, mode, s, strlen(s), strlen(s), crc_of(s, strlen(s))); }
static void zip_end(void) {
    uint8_t e[22] = "PK\5\6";
    g_dir_at = g_ar_n;
    set_le(e + 8, g_zips, 2), set_le(e + 10, g_zips, 2), set_le(e + 12, g_dir_n, 4), set_le(e + 16, g_ar_n, 4);
    ar_put(g_dir, g_dir_n);
    g_end_at = g_ar_n;
    ar_put(e, 22);
}
static void zip_list(const char *s) { /* NAME|TYPE|DATA, one a line; TYPE: 0, 2 or 5, as in a tar archive */
    char f[3][300];
    zip_new();
    while (*s) {
        int i;
        for (i = 0; i < 3; i++) {
            const size_t n = strcspn(s, "|\n");
            memcpy(f[i], s, n), f[i][n] = 0;
            s += n;
            if (*s == '|') s++;
        }
        if (*s) s++;
        zip_text(f[0], *f[1] == '5' ? 040755 : *f[1] == '2' ? 0120777 : 0100644, f[2]);
    }
    zip_end();
}
/* status and errors, with the archive as standard input; and nothing came of it */
static void zip_bad(int line, const char *how, int st, const char *err) {
    char s[200];
    run_t r;
    snprintf(s, sizeof s, "mkdir in; unzip %s -d in -", how);
    r = ar(s);
    if (!check_(r.st == st && strstr(err_of(&r), err), line, "how a bad archive is refused")) printf("status %d (%d wanted), errors \"%.200s\"\n", r.st, st, err_of(&r));
    ash_mem_free(&r.m);
    is_(line, run(0, "ls in; rm -rf in", NULL), 0, "");
}
#define BAD(how, st, err) zip_bad(__LINE__, how, st, err)
static void zip_tool(int links) {
    static const struct {
        int st; /* 3: 2 where there are links */
        const char *members, *in, *how;
    } EVIL[] = {
        {2, "../evil|0|x\nok|0|1", "ok", ""}, {2, "a/../../evil|0|x", "", ""}, {2, "..|5|\n../|5|\n../evil/|5|", "", ""}, {2, "a/..|0|x", "", ""}, {2, "../../out/secret|0|x", "", "-j"}, {2, "..|0|x", "", "-j"},
        {2, "C:\\evil|0|x\nC:evil|0|x\nc:/evil|0|x\n..\\evil|0|x\n\\evil|0|x\na\\..\\..\\evil|0|x\na/..\\..\\evil|0|x\n\\\\?\\C:\\evil|0|x\n//./C:\\evil|0|x", "", ""},
        {2, "a/C:\\evil|0|x\na/C:evil|0|x\na/..\\evil|0|x\na/\\evil|0|x", "", "-j"}, {1, "/abs|0|x\n///deep/abs|0|x", "abs deep deep/abs", ""}, {2, "/../evil|0|x\n/./../evil|0|x\n/|0|x\n//|5|", "", ""},
        {2, "s|2|/\ns/evil|0|x", NULL, ""}, {2, "s|2|../out\ns/evil|0|x", NULL, ""}, {2, "a/|5|\na/s|2|../../out\na/s/evil|0|x", NULL, ""}, {2, "a|2|.\nb|2|a/..\nb/out/evil|0|x", NULL, ""},
        {2, "d/|5|\nd/e/|5|\nl|2|d/e/../../../out\nl/evil|0|x", NULL, ""}, {50, "d/|5|\nl|2|d/..\nd|2|.\nl/out/evil|0|x", NULL, ""}, {2, "a|2|b\nb|2|c\nc|2|../out\na/evil|0|x\nb/evil|0|x", NULL, ""},
        {2, "s|2|C:\\out\nt|2|..\\out\nu|2|", ASH_WIN ? "" : NULL, ""}, {3, "l|2|t\nl/x|0|x", NULL, ""}, {3, "l|2|././././pre/", NULL, ""}, {3, "l|2|pre", NULL, ""}, {3, "pre/evil|0|x", NULL, ""}, {0, "pre|0|x", "pre", ""}, {0, "hard|0|x", "hard", ""}, {2, "d/l|2|../../out/secret\nd/l|0|x", "d d/l", ""},
        {0, "x/pre|0|x\ny/hard|0|x", "hard pre", "-j"}, {2, "f|0|x\nf/g|0|x\nf/|5|", "f", ""}, {50, "d/e|0|x\nd|0|x", "d d/e", ""}, {0, ".//a/./b|0|x\na/|5|", "a a/b", ""},
        {ASH_WIN ? 2 : 0, "CON|0|x\nnul.txt|0|x\na/aux|0|x\nCOM1|0|x\nx.|0|x\nfile:s|0|x\nq?|0|x\nd./e|0|x\nPRN/|5|", ASH_WIN ? "" : NULL, ""}
    };
    static const struct { /* one number that is a lie; where: 'l' the first header, 'c' the first of the directory, 'n' the next one there, 'e' the end */
        char where;
        int at, n;
        int64_t v;
        int st;
        const char *err;
    } LIES[] = {
        {'l', 0, 4, 0, 2, "headers do not agree"}, {'l', 6, 1, 1, 2, "headers do not agree"}, {'l', 8, 2, 8, 2, "headers do not agree"}, {'l', 14, 4, 1, 2, "headers do not agree"}, {'l', 18, 4, 4, 2, "headers do not agree"}, {'l', 22, 4, 6, 2, "headers do not agree"},
        {'l', 22, 4, 0, 2, "headers do not agree"}, {'l', 26, 2, 2, 2, "headers do not agree"}, {'l', 28, 2, 6, 12, "overlapped"}, {'l', 28, 2, 65535, 12, "overlapped"}, {'l', 30, 1, 'z', 2, "headers do not agree"},
        {'c', 0, 4, 0, 3, "directory is damaged"}, {'c', 8, 2, 1, 82, "encryption"}, {'c', 10, 2, 12, 81, "compression method 12"}, {'c', 10, 2, 8, 2, "headers do not agree"}, {'c', 16, 4, 7, 2, "headers do not agree"}, {'c', 20, 4, 4, 2, "headers do not agree"},
        {'c', 20, 4, 6, 12, "overlapped"}, {'c', 20, 4, 0xffffffff, 12, "overlapped"}, {'c', 24, 4, 4, 2, "headers do not agree"}, {'c', 24, 4, 0xffffffff, 2, "headers do not agree"}, {'c', 28, 2, 65535, 3, "directory is damaged"}, {'c', 30, 2, 1, 3, "directory is damaged"},
        {'c', 32, 2, 65535, 3, "directory is damaged"}, {'c', 42, 4, 0xffffffff, 3, "directory is damaged"}, {'c', 42, 4, 0x7fffffff, 3, "directory is damaged"}, {'c', 42, 4, 36, 12, "overlapped"}, {'n', 42, 4, 0, 12, "overlapped"}, {'n', 42, 4, 1, 12, "overlapped"}, {'n', 42, 4, 30, 12, "overlapped"},
        {'c', 46, 1, 0, 2, "not safe"}, {'c', 40, 2, 0020644, 2, "not a file"}, {'c', 40, 2, 0010644, 2, "not a file"},
        {'e', 0, 4, 0, 9, "not a zipfile"}, {'e', 4, 2, 1, 3, "one of several"}, {'e', 6, 2, 1, 3, "one of several"}, {'e', 8, 2, 1, 3, "one of several"}, {'e', 8, 4, 0x10001, 3, "directory is damaged"}, {'e', 8, 4, 0x30003, 3, "directory is damaged"}, {'e', 8, 4, 0xffffffff, 3, "directory is damaged"},
        {'e', 12, 4, 0xffffffff, 3, "directory is damaged"}, {'e', 12, 4, 0x7fffffff, 3, "directory is damaged"}, {'e', 12, 4, 93, 3, "directory is damaged"}, {'e', 16, 4, 0xffffffff, 3, "directory is damaged"}, {'e', 16, 4, 74, 3, "directory is damaged"}, {'e', 20, 2, 1, 9, "not a zipfile"}
    };
    static const char TWO[] = "a|0|hello\nb|0|world!";
    static const char *const SCRIPTS[] = {UNZIP_MEMORY};
    static const uint8_t DEFLATED[] = "\1\5\0\372\377hello", FRAME[] = "\x28\xb5\x2f\xfd\x20\5\x29\0\0hello"; /* a stored block, a raw one */
    char s[600];
    ash_opts o = opts_of(0);
    run_t r;
    size_t i, k, n;
    int64_t t;
    for (i = 0; i < COUNT(EVIL); i++) {
        zip_list(EVIL[i].members);
        snprintf(s, sizeof s, "mkdir in; ln out/secret in/hard; ln -s ../out in/pre 2>/dev/null; unzip -qo %s -d in -; st=$?; [ -L in/pre ] && rm in/pre; [ in/hard -ef out/secret ] && rm in/hard; cd in; %s find . | sed 's,^./,,;/^\\.$/d' | sort | tr '\\n' ' '; exit $st",
                 EVIL[i].how, EVIL[i].in ? "" : ":;");
        IS(run(0, "rm -rf in", NULL), 0, "");
        r = ar(s);
        snprintf(s, sizeof s, "%s%s", EVIL[i].in ? EVIL[i].in : "", EVIL[i].in && *EVIL[i].in ? " " : "");
        if (!CHECK(EVIL[i].st == 3 ? r.st == 2 || !links : r.st == EVIL[i].st) || (EVIL[i].in && !CHECK(!strcmp(out_of(&r), s)))) printf("ZIP archive %d: status %d, \"%s\", errors: %s\n", (int)i, r.st, out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
        if (!is_(__LINE__, run(0, NOTHING_ELSE, NULL), 0, AS_BEFORE)) printf("ZIP archive %d\n", (int)i);
    }
    for (i = 0; i < COUNT(LIES); i++) {
        const char at = LIES[i].where;
        zip_list(TWO);
        set_le(g_ar + (at == 'l' ? 0 : at == 'e' ? g_end_at : g_dir_at + (at == 'n' ? 47 : 0)) + LIES[i].at, (uint64_t)LIES[i].v, LIES[i].n);
        r = ar("mkdir in; unzip -q -d in -; st=$?; rm -f in/b; ls in; rm -r in; exit $st"); /* the other one may be fine */
        if (!CHECK(r.st == LIES[i].st && strstr(err_of(&r), LIES[i].err) && !*out_of(&r))) printf("lie %d: status %d, \"%s\", errors: %s\n", (int)i, r.st, out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
    }
    /* every byte changed, every length: when all is well, all of it is right */
    zip_new(), zip_put("a", 8, 0100644, DEFLATED, 10, 5, crc_of("hello", 5)), zip_put("b", 93, 0100600, FRAME, 14, 5, crc_of("hello", 5)), zip_text("c", 0100644, "world!"), zip_end();
    IS(ar("unzip -p -"), 0, "hellohelloworld!");
    IS(ar("unzip -v 2>/dev/null; echo $?; unzip -lqq -"), 0, "10\n        5  2023-11-14 18:00   a\n        5  2023-11-14 18:00   b\n        6  2023-11-14 18:00   c\n");
    for (i = 0; i < g_ar_n; i++)
        for (k = 1; k < 256; k = k * 5 + 1) {
            g_ar[i] ^= (uint8_t)k;
            r = ar("unzip -p -");
            if (!CHECK(r.st > 0 ? r.m.err_n > 0 : !strcmp(out_of(&r), "hellohelloworld!"))) printf("byte %d ^ %d: status %d, \"%s\", %s\n", (int)i, (int)k, r.st, out_of(&r), err_of(&r));
            ash_mem_free(&r.m);
            g_ar[i] ^= (uint8_t)k;
        }
    for (n = 0; n < g_ar_n; n++) {
        r = ar_run(&o, "unzip -p -", n);
        if (!CHECK(r.st == 9 && !*out_of(&r))) printf("%d bytes: status %d, \"%s\", %s\n", (int)n, r.st, out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
    }
    /* contents that are not what the directory says, and it goes: CRC-32, more, less, nothing */
    zip_new(), zip_put("a", 0, 0100644, "hello", 5, 5, 1), zip_end();
    BAD("", 2, "bad CRC 3610a686  (should be 00000001)");
    zip_new(), zip_put("a", 0, 0100644, "hello", 5, 4, crc_of("hell", 4)), zip_end();
    BAD("-q", 2, "its size is wrong");
    zip_new(), zip_put("a", 8, 0100644, DEFLATED, 10, 6, crc_of("hello", 5)), zip_end();
    BAD("-q", 2, "its size is wrong");
    zip_new(), zip_put("a", 8, 0100644, DEFLATED, 10, 4, crc_of("hell", 4)), zip_end();
    BAD("-q", 2, "its size is wrong");
    zip_new(), zip_put("a", 8, 0100644, DEFLATED, 9, 5, crc_of("hello", 5)), zip_end();
    BAD("-q", 2, "invalid compressed data");
    zip_new(), zip_put("a", 8, 0100644, "\1\5\0\372\377hello?", 11, 5, crc_of("hello", 5)), zip_end();
    BAD("-q", 2, "invalid compressed data");
    zip_new(), zip_put("a", 8, 0100644, "", 0, 0, 0), zip_end();
    BAD("-q", 2, "invalid compressed data");
    zip_new(), zip_put("a", 93, 0100644, FRAME, 13, 5, crc_of("hello", 5)), zip_end();
    BAD("-q", 2, "invalid compressed data");
    /* one member in the data of another, and many that share theirs */
    zip_new(), zip_text("in", 0100644, "x"), n = g_ar_n, memcpy(s, g_ar, n), zip_new();
    zip_put("a", 0, 0100644, s, n, n, crc_of(s, n)), memcpy(g_dir + g_dir_n, g_dir, 47), set_le(g_dir + g_dir_n + 42, 31, 4), g_dir_n += 47, g_zips++, zip_end();
    BAD("-q", 12, "overlapped");
    zip_new(), zip_text("a", 0100644, "x");
    for (i = 0; i < 1000; i++) memcpy(g_dir + g_dir_n, g_dir, 47), g_dir_n += 47, g_zips++;
    zip_end();
    BAD("-q", 12, "overlapped");
    /* ZIP64: a good one, then numbers of it that are lies or overflow */
    for (i = 0; i < 40; i++) {
        static const struct {
            int at;
            uint64_t v;
        } BIG[] = {{4, 0}, {4, UINT64_MAX}, {4, 45}, {16, 1}, {20, 1}, {24, 0}, {24, 2}, {24, UINT64_MAX}, {32, 0}, {32, 2}, {32, UINT64_MAX}, {32, UINT64_C(1) << 63}, {32, 0x590b21642c8590b3}, {40, 0}, {40, UINT64_MAX}, {40, UINT64_C(1) << 63}, {48, 1}, {48, UINT64_MAX}, {48, (uint64_t)-1 << 32}, /* the end */
                   {60, 1}, {64, UINT64_MAX}, {64, UINT64_C(1) << 63}, {72, 2}, {-24, 0}, {-24, UINT64_MAX}, {-24, UINT64_C(1) << 63}, {-16, 4}, {-16, UINT64_MAX}, {-8, 1}, {-8, UINT64_MAX}, {-8, INT64_MAX}, {-26, 23}, {-26, 65535}, {-28, 2}};
        uint8_t x[28] = "\1\0\x18", e[98] = "PK\6\6";
        zip_new(), zip_text("a", 0100644, "hello");
        set_le(x + 4, 5, 8), set_le(x + 12, 5, 8), set_le(x + 20, 0, 8);
        memset(g_dir + 20, 255, 8), memset(g_dir + 42, 255, 4), set_le(g_dir + 30, 28, 2), memcpy(g_dir + 47, x, 28);
        set_le(e + 4, 44, 8), e[12] = 45, e[14] = 45, set_le(e + 24, 1, 8), set_le(e + 32, 1, 8), set_le(e + 40, 75, 8), set_le(e + 48, g_ar_n, 8);
        memcpy(e + 56, "PK\6\7", 4), set_le(e + 64, g_ar_n + 75, 8), set_le(e + 72, 1, 4);
        memcpy(e + 76, "PK\5\6\0\0\0\0\377\377\377\377\377\377\377\377\377\377\377\377\0\0", 22);
        ar_put(g_dir, 75), n = g_ar_n;
        if (i && i <= COUNT(BIG)) {
            const int at = BIG[i - 1].at;
            if (at == 60 || at == 72 || at == 16 || at == 20 || at < -24) set_le(at < 0 ? g_ar + n + at : e + at, BIG[i - 1].v, at < 0 ? 2 : 4);
            else set_le(at < 0 ? g_ar + n + at : e + at, BIG[i - 1].v, 8);
        }
        ar_put(e, 98);
        r = ar("unzip -p -");
        if (!CHECK(!i || i > COUNT(BIG) ? r.st == 0 && !strcmp(out_of(&r), "hello") : r.st > 1 && r.m.err_n && !*out_of(&r))) printf("ZIP64 %d: status %d, \"%s\", %s\n", (int)i, r.st, out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
    }
    /* a bomb: the size it says ends it, or the steps do; and what was written of it goes */
    r = run(0, "head -c 64M /dev/zero | gzip -1 | tail -c +11 | head -c -8", NULL);
    for (i = 0; i < 2; i++) {
        zip_new(), zip_put("big", 8, 0100644, r.m.out, r.m.out_n, i ? 64 << 20 : 5, 0), zip_end();
        o.max_steps = 20000;
        t = ash_i_mono();
        IS(ar_run(&o, "mkdir in; unzip -q -d in -; echo $?", g_ar_n), i ? ASH_ERR_LIMIT : 0, i ? "" : "2\n");
        CHECK(ms_since(t) < 2000 * SLOW);
        o.max_steps = 0;
        IS(run(0, "ls in; rm -r in", NULL), 0, "");
    }
    ash_mem_free(&r.m);
    /* what the part memory goes through is a good archive */
    r = run(0, SCRIPTS[0], NULL);
    if (!CHECK(r.st == 0 && strstr(out_of(&r), "1\n22\n") && strstr(out_of(&r), "PK") == NULL && !strcmp(err_of(&r), "replace d/a? [y]es, [n]o, [A]ll, [N]one, [r]ename: caution: filename not matched:  none\n"))) printf("%s%s", out_of(&r), err_of(&r));
    ash_mem_free(&r.m);
    IS(run(0, "rm -r d d2 s1", NULL), 0, "");
    /* a file that is there stays, when nobody says what to do with it */
    zip_list("a|0|1\n/d/b|0|2\na|0|3");
    IS(ar("mkdir in; echo old >in/a; unzip -d in - 2>&1; echo $?; cat in/a; rm -r in"), 0, "Archive:  -\nreplace in/a? [y]es, [n]o, [A]ll, [N]one, [r]ename:  NULL\n(EOF or read error, treating as \"[N]one\" ...)\nwarning:  stripped absolute path spec from /d/b\n extracting: in/d/b                  \n1\nold\n");
    /* names that are no UTF-8; what is no word for a terminal */
    zip_new(), zip_text("caf\351/\033[2J\303\251", 0100644, "x"), zip_text("\303\251", 0100644, "y"), zip_end();
    IS(ar("unzip -lqq - | cut -c 31-"), 0, "caf%E9/\\033[2J%C3%A9\n\303\251\n");
    IS(ar("mkdir in; unzip -qo -d in - '\303\251' && ls in; rm -r in"), 0, "\303\251\n");
    /* who may write what */
    zip_list("a|0|hi");
    IS(ar("mkdir in; cat >in/a.zip"), 0, "");
    IS(run(ASH_RESTRICTED, "cd in; unzip -p a.zip; unzip -lqq a | cut -c 31-; unzip a.zip; echo $?; unzip -oqd d a.zip; echo $?; ls", NULL), 0, "hia\n126\n126\na.zip\n");
    o.flags = ASH_SANDBOX;
    IS(ar_run(&o, "unzip -p -; unzip -p in/a.zip; echo $?; unzip in/a.zip; echo $?", g_ar_n), 0, "hi9\n126\n");
    IS(run(0, "ls . in; rm -r in out", NULL), 0, ".:\nin\nout\n\nin:\na.zip\n");
}
#endif
/* What is there stays as it was until something new is complete, and then all of it is new at once; other names of it keep
 * what they had, and no name of a try is left. After every script: the status, what is in a and in b, what there is. */
#define AND_THEN "; st=$?; cat a b; ls -A; cd ..; rm -r in; exit $st"
#define AS_IT_WAS "old\nold\na\nb\n"
static void replacing(int links) {
    static char s[9000];
    const size_t most = ASH_WIN ? 4091 : 4095; /* NTFS: 16 KiB hold it twice in UTF-16, and 20 bytes; what is longer is ERROR_INVALID_REPARSE_DATA */
    ash_opts o = opts_of(0);
    size_t n, k;
    memset(s, 'x', 1500), s[1500] = 0;
    g_ar_n = 0, ar_add("a", '0', "", s), ar_put(NULL, 1024);
    for (n = 100; n < 2048; n += 243) IS(ar_run(&o, "mkdir in; cd in; echo old >a; ln a b; tar xf -" AND_THEN, n), 2, AS_IT_WAS); /* it breaks off */
    ar_list("a|0||new\n");
    IS(ar("mkdir in; cd in; echo old >a; ln a b; tar xf -" AND_THEN), 0, "newold\na\nb\n");
    IS(ar("mkdir in; cd in; echo old >a; ln a b; tar xkf -" AND_THEN), 2, AS_IT_WAS);
    IS(ar("mkdir -p in/a; cd in; echo old >b; tar xf -" AND_THEN), 0, "newold\na\nb\n");
    IS(ar("mkdir -p in/a; cd in; echo old >a/c; echo old >b; tar xf - 2>/dev/null; st=$?; cat a/c b; ls -A . a; cd ..; rm -r in; exit $st"), 2, "old\nold\n.:\na\nb\n\na:\nc\n");
    if (links) IS(ar("mkdir in; cd in; echo old >b; ln -s b a; tar xf -" AND_THEN), 0, "newold\na\nb\n");
    ar_list("a|1|b|\n"); /* another name for what is there; for what is not */
    IS(ar("mkdir in; cd in; echo a >a; echo b >b; tar xf -; [ a -ef b ]" AND_THEN), 0, "b\nb\na\nb\n");
    ar_list("a|1|c|\n");
    IS(ar("mkdir in; cd in; echo old >a; ln a b; tar xf -" AND_THEN), 2, AS_IT_WAS);
    ar_list("a|2|b|\n");
    IS(ar("mkdir in; cd in; echo old >a; echo old >b; tar xf -; st=$?; [ -L a ] && echo link; rm a; ls -A; cat b; cd ..; rm -r in; exit $st"), links ? 0 : 2, links ? "link\nb\nold\n" : "b\nold\n");
    ar_list("a|5||\n");
    IS(ar("mkdir in; cd in; echo old >a; echo old >b; tar xf -; st=$?; [ -d a ] && echo directory; ls -A . a; cd ..; rm -r in; exit $st"), 0, "directory\n.:\na\nb\n\na:\n");
    /* where a link leads is 4095 bytes at most: refused before anything goes */
    for (k = most - 1; k < 4098; k++) {
        n = 14 + k; /* "NNNN linkpath=" and what follows, up to the newline */
        snprintf(s, sizeof s, "%d linkpath=", (int)n + 1);
        for (n = 14; n < 14 + k; n++) s[n] = n % 2 ? '/' : 'a';
        s[13 + k] = 'a', s[14 + k] = '\n', s[15 + k] = 0;
        g_ar_n = 0, ar_head("x", 'x', "", 15 + k), ar_data(s, 15 + k), ar_add("a", '2', "a", ""), ar_put(NULL, 1024);
        IS(ar("mkdir in; cd in; echo old >a; ln a b; tar xf -; st=$?; [ -L a ] && rm a && ln b a; (exit $st)" AND_THEN), links && k <= most ? 0 : 2, AS_IT_WAS);
    }
    /* a .. behind a name depends on what that name is by then, so there is none, in no link that is on the way either */
    for (k = 0; k < 10; k++) {
        static const char *const WAYS[] = {"d|5||\nd/e|5||\nd/e/s|2|..|\na|2|d/e/s/../x|\nd/e/s|2|../..|\n", "d|5||\nd/s|2|..|\na|2|d/s/../x|\n", "d|5||\na|2|d/../x|\n", "d|5||\nd/s|2|..|\na|2|d/s/..|\n", "d|5||\nd/e|5||\nd/e/s|2|../..|\na|2|d/e/s/../out|\n", "d|5||\nd/s|2|..|\nd/t|2|s/..|\na|2|d/t|\n",
                                           "d|5||\nd/s|2|.|\na|2|d/s/../../out|\n", "d|5||\nd/s|2|..|\na|2|d/s|\n", "d|5||\nd/s|2|..|\na|2|d//./s/b|\n", "d|5||\nd/s|2|..|\nd/a|2|../d/s|\n"};
        const int fine = k > 6;
        ar_list(WAYS[k]);
        IS(ar("mkdir in; tar xf - -C in 2>/dev/null; st=$?; " LET_IN "[ -L in/a ] || [ -L in/d/a ] && echo made; exit $st"), fine && links ? 0 : 2, (fine || k == 5) && links ? "made\n" : ""); /* 5: d/t is not made, and a leads to nothing */
        IS(run(0, NOTHING_ELSE, NULL), 0, AS_BEFORE);
    }
#ifndef ASH_NO_PACK
    /* compressed: the checksum is at the end of all, and what was wrong before it is known before the first thing goes */
    memset(s, 'y', 3000), s[3000] = 0;
    g_ar_n = 0, ar_add("n", '0', "", "1"), ar_add("a", '0', "", "new"), ar_add("c", '0', "", s), ar_put(NULL, 1024);
    IS(ar("cat >s1; gzip -c s1 >s2; zstd -qc s1 >s3; { head -c -8 s2; printf '\\1\\2\\3\\4'; tail -c 4 s2; } >s4; head -c -12 s2 >s5; head -c -20 s3 >s6"), 0, "");
    for (k = 2; k < 7; k++) {
        snprintf(s, sizeof s, "mkdir in; cd in; echo old >a; ln a b; tar x%sf ../s%d; st=$?; rm -f n c; (exit $st)" AND_THEN, k == 3 || k == 6 ? " --zstd -" : "z", (int)k);
        IS(run(0, s, NULL), k < 4 ? 0 : 2, k < 4 ? "newold\na\nb\n" : AS_IT_WAS);
    }
    IS(run(0, "rm s?", NULL), 0, "");
    for (k = 0; k < 4; k++) {
        zip_new(), zip_text("n", 0100644, "1");
        if (k == 1) zip_put("a", 0, 0100644, "bad", 3, 3, 0xdeadbeef);
        else if (k == 2) zip_put("a", 8, 0100644, "\1\3\0\374\377bad", 8, 5, crc_of("bad", 3));
        else if (k == 3) zip_put("a", 8, 0100644, "\1\5\0\372\377bad", 8, 5, crc_of("bad", 3));
        else zip_text("a", 0100644, "new");
        zip_end();
        IS(ar("mkdir in; cd in; echo old >a; ln a b; unzip -oq -; st=$?; rm -f n; (exit $st)" AND_THEN), k ? 2 : 0, k ? AS_IT_WAS : "newold\na\nb\n");
    }
    for (k = most; k < 4097; k++) {
        for (n = 0; n < k; n++) s[n] = n % 2 ? '/' : 'a';
        s[k - 1] = 'a', s[k] = 0;
        zip_new(), zip_text("a", 0120777, s), zip_end();
        IS(ar("mkdir in; cd in; echo old >a; ln a b; unzip -oq -; st=$?; [ -L a ] && rm a && ln b a; (exit $st)" AND_THEN), links && k == most ? 0 : 2, AS_IT_WAS);
    }
    zip_list("d/|5|\nd/s|2|..\na|2|d/s/../x\n");
    IS(ar("mkdir in; unzip -oq -d in - 2>/dev/null; st=$?; [ -L in/a ] && echo made; exit $st"), 2, "");
    IS(run(0, NOTHING_ELSE, NULL), 0, AS_BEFORE);
#endif
}
static void tar_tool(void) {
    static const struct {
        int st; /* 3: 2 where there are links */
        const char *members, *in, *how; /* in: what is there in the end; NULL: it depends on whether there are links */
    } EVIL[] = {
        {2, "../evil|0||x\nok|0||1", "ok", ""}, {2, "a/../../evil|0||x", "", ""}, {2, "..|5||\n../evil|5||", "", ""}, {2, "a/..|5||", "", ""}, {2, "..|0||x", "", ""},
        {2, "C:\\evil|0||x\nC:evil|0||x\nc:/evil|0||x\n..\\evil|0||x\n\\evil|0||x\na\\..\\..\\evil|0||x\na/..\\..\\evil|0||x\n\\\\?\\C:\\evil|0||x\n//./C:/evil|0||x", ASH_WIN ? "" : NULL, ""},
        {0, "/abs|0||x\n///deep/abs|0||x", "abs deep deep/abs", ""}, {2, "/../evil|0||x\n/./../evil|0||x", "", ""},
        {2, "s|2|/|\ns/evil|0||x", NULL, ""}, {2, "s|2|../out|\ns/evil|0||x", NULL, ""}, {2, "a|5||\na/s|2|../../out|\na/s/evil|0||x", NULL, ""},
        {2, "a|2|.|\nb|2|a/..|\nb/out/evil|0||x", NULL, ""}, {2, "d|5||\nd/e|5||\nl|2|d/e/../../../out|\nl/evil|0||x", NULL, ""}, {2, "d|5||\nl|2|d/..|\nd|2|.|\nl/out/evil|0||x", NULL, ""},
        {2, "a|2|b|\nb|2|c|\nc|2|../out|\na/evil|0||x\nb/evil|0||x", NULL, ""}, {2, "d|5||\nd/l|2|../../out/secret|\nd/l|0||x", "d d/l", ""}, {2, "l|2|../out/secret|\nl|0||x", "l", ""},
        {2, "s|2|./.././out|\ns/evil|0||x", NULL, ""}, {2, "s|2|//out|", "", ""}, {2, "s|2||", "", ""}, {2, "s|2|s/s|\ns|2|s|\ns/evil|5||\nt|2|..|", NULL, ""},
        {3, "l|2|././././pre/|", NULL, ""}, {3, "l|2|././././pre/|\nl/evil|0||x", NULL, ""}, {3, "l|2|pre|", NULL, ""}, {3, "l|2|./././././././pre/x/y/z|", NULL, ""},
        {3, "pre/evil|0||x", NULL, ""}, {0, "pre|0||x", "pre", ""}, {0, "pre|5||\npre/evil|0||x", "pre pre/evil", ""}, {2, "n|2|pre/secret|\nn2|2|pre|\nn/evil|0||x", NULL, ""}, {2, "h|1|pre/secret|\nh|0||x", NULL, ""},
        {0, "hard|0||x", "hard", ""}, {2, "h|1|../out/secret|\nh|0||x", "h", ""}, {2, "h|1|/out/secret|\nh2|1|nowhere|", "", ""}, {2, "h|1|a/../../out/secret|", "", ""}, {2, "h|1|h|", "", ""},
        {2, "s|2|../out/secret|\nh|1|s|\nh|0||x", NULL, ""}, {2, "ok|0||1\nd|5||\nh|1|d|\nh2|1|ok/x|\nh3|1|ok|", "d h3 ok", ""}, {2, "a|0||1\na|1|a|\na/b|0||x", "a", ""},
        {2, "a/../../evil|0||x\nb/../evil|0||x", "", "--strip-components=1"}, {2, "a/b/../../evil|0||x\n../a/b/evil|0||x", "", "--strip-components=3"}, {2, "a/C:\\evil|0||x\na/C:evil|0||x\na/\\evil|0||x", "", "--strip-components=1"},
        {0, "a//evil|0||x\n/a/b|0||x\na|5||\na/|5||", "b evil", "--strip-components=1"}, {2, "a/ok|0||1\nb/h|1|../../out/secret|\nb/h2|1|a/ok|\nb/s|2|../out|", "h2 ok", "--strip-components=1"},
        {0, "a|0||x\nb/c|0||x", "", "--strip-components=2147483648"}, {2, "dev|3||\nblk|4||\npipe|6||\nok|0||1", "ok", ""}, {2, "holes|S||x\nparts|M||x\nok|0||1", "ok", ""}, {2, "|0||x\nok|0||1", "ok", ""},
        {0, ".|5||\n./|5||\n././a/./b|0||x", "a a/b", ""}, {2, ".|0||x\n./.|2|x|", "", ""}, {2, "f|0||x\nf/g|0||x", "f", ""}, {2, "d/e|0||x\nd|0||x", "d d/e", ""},
        {ASH_WIN ? 2 : 0, "CON|0||x\nnul.txt|0||x\na/aux|0||x\nCOM1|0||x\nlpt9.log|0||x\nConOut$|5||\nx.|0||x\nx |0||x\nfile:s|0||x\nq?|0||x\nd./e|0||x\nPRN .c|0||x\nCOM\302\271|0||x", ASH_WIN ? "" : NULL, ""},
        {0, "CONSOLE|0||x\ncom|0||x\ncom10|0||x\n.x|0||x\nnull|0||x\n...x|0||x", "...x .x CONSOLE com com10 null", ""}
    };
    static const char *const PAX[] = {
        "9999999 path=x\n", "5 path=x\n", "0 a=b\n", "-9 path=x\n", "9 pathxx\n", " 9 path=x\n", "9 path=xy", "99999999999999999999999 path=x\n", "x\n", "11 path=x\n", "4 =\n", "5 =x\n", "9 path=x\n1", "9 path=x\n9 path=x",
        "11 size=-1\n", "9 size=x\n", "28 size=99999999999999999999\n", "28 size=09223372036854775807\n", "12 mtime=1e\n", "10 mtime=\t\n", "12 uid=1.5\n", "9path=x\n\n", "\n", "11 size=0x\n"
    };
    static const struct {
        int st;
        const char *size;
    } SIZES[] = {{2, "\377\377\377\377\377\377\377\377\377\377\377\376"}, {2, "\200\0\0\0\200\0\0\0\0\0\0\0"}, {2, "\277\377\377\377\377\377\377\377\377\377\377\377"}, {2, "\300\0\0\0\0\0\0\0\0\0\0\0"}, {2, "00000000009\0"}, {2, "0x000000001\0"},
        {2, "-0000000001\0"}, {2, "\200\0\0\0\177\377\377\377\377\377\377\377"}, {0, "\200\0\0\0\0\0\0\0\0\0\0\1"}, {0, "          1 "}, {0, "000000000001"}, {0, "1\0zzzzzzzzzz"}};
    char s[2000];
    ash_opts o = opts_of(0);
    run_t r;
    size_t i, n;
    int links;
    IS(run(0, "mkdir out in; echo secret >out/secret; touch -d @1000000000 out/secret out", NULL), 0, "");
    r = run(0, "ln -s x out/l 2>/dev/null; echo $?; rm -f out/l; touch -d @1000000000 out", NULL);
    links = r.st == 0 && !strcmp(out_of(&r), "0\n");
    ash_mem_free(&r.m);
    for (i = 0; i < COUNT(EVIL); i++) {
        ar_list(EVIL[i].members);
        snprintf(s, sizeof s, "mkdir -p in; ln out/secret in/hard; ln -s ../out in/pre 2>/dev/null; tar xf - -C in %s; st=$?; " LET_IN "[ -L in/pre ] && rm in/pre; [ in/hard -ef out/secret ] && rm in/hard; cd in; %s find . | sed 's,^./,,;/^\\.$/d' | sort | tr '\\n' ' '; exit $st",
                 EVIL[i].how, EVIL[i].in ? "" : ":;");
        r = ar(s);
        snprintf(s, sizeof s, "%s%s", EVIL[i].in ? EVIL[i].in : "", EVIL[i].in && *EVIL[i].in ? " " : "");
        if (!CHECK(EVIL[i].st == 3 ? r.st == 2 || !links : r.st == EVIL[i].st) || (EVIL[i].in && !CHECK(!strcmp(out_of(&r), s)))) printf("archive %d: status %d, \"%s\", errors: %s\n", (int)i, r.st, out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
        if (!is_(__LINE__, run(0, NOTHING_ELSE, NULL), 0, AS_BEFORE)) printf("archive %d\n", (int)i);
    }
    /* a header is what its checksum says, unsigned or signed */
    ar_list("some/name|0||hello");
    for (i = 0; i < 512; i++) {
        if (i == 154 || i == 155) continue; /* what ends the checksum may be anything */
        g_ar[i] ^= 1;
        r = ar("tar xf -");
        if (!CHECK(r.st == 2 && strstr(err_of(&r), "does not look like a tar archive"))) printf("byte %d\n", (int)i);
        ash_mem_free(&r.m);
        g_ar[i] ^= 1;
    }
    g_ar_n = 0, ar_sum(ar_head("\303\251", '0', "", 0), 1), ar_put(NULL, 1024);
    IS(ar("tar tf -"), 0, "\303\251\n");
    ar_list("a|0||1\nb|0||2"), g_ar[1024] ^= 1;
    IS(ar("mkdir in; tar xf - -C in; echo $?; ls in; rm -r in"), 0, "2\na\n");
    /* numbers that are none, that are negative, that overflow */
    for (i = 0; i < COUNT(SIZES); i++) {
        uint8_t *h;
        g_ar_n = 0, h = ar_head("a", '0', "", 1), memcpy(h + 124, SIZES[i].size, 12), ar_sum(h, 0), ar_data("x", 1), ar_put(NULL, 1024);
        r = ar("tar xOf -");
        if (!CHECK(r.st == SIZES[i].st && !strcmp(out_of(&r), r.st ? "" : "x"))) printf("size %d: %d %s %s\n", (int)i, r.st, out_of(&r), err_of(&r));
        ash_mem_free(&r.m);
    }
    { /* 9 GiB, in binary and in a PAX record */
        uint8_t *h;
        g_ar_n = 0, h = ar_head("a", '0', "", 0), memcpy(h + 124, "\200\0\0\0\0\0\0\2\100\0\0\0", 12), ar_sum(h, 0);
        IS(ar("TZ=UTC tar tvf -"), 2, "-rw-r--r-- 1/2      9663676416 2023-11-14 22:13 a\n");
        g_ar_n = 0, ar_add("x", 'x', "", "19 size=9663676416\n"), ar_head("a", '0', "", 0);
        IS(ar("TZ=UTC tar tvf -"), 2, "-rw-r--r-- 1/2      9663676416 2023-11-14 22:13 a\n");
    }
    /* PAX records that are forged */
    for (i = 0; i < COUNT(PAX); i++) {
        g_ar_n = 0, ar_add("x", 'x', "", PAX[i]), ar_add("a", '0', "", "1"), ar_put(NULL, 1024);
        r = ar("mkdir in; tar xf - -C in; st=$?; ls in; rm -r in; exit $st");
        if (!CHECK(r.st == 2 && !*out_of(&r))) printf("record %d: %d %s\n", (int)i, r.st, out_of(&r));
        ash_mem_free(&r.m);
    }
    for (i = 0; i < 6; i++) {
        static const char *const HIDDEN[] = {"16 path=../evil\n", "17 path=in/a/..\n", "15 path=C:\\e\\f\n", "26 linkpath=../out/secret\n", "../evil", "a/../../evil"};
        n = strlen(HIDDEN[i]);
        g_ar_n = 0, ar_add("x", i < 4 ? 'x' : 'L', "", HIDDEN[i]), ar_add("a", i == 3 ? '1' : '0', "a", i == 3 ? "" : "x"), ar_put(NULL, 1024);
        IS(ar("mkdir in; tar xf - -C in; st=$?; ls in; exit $st"), 2, "");
        IS(run(0, NOTHING_ELSE, NULL), 0, AS_BEFORE);
    }
    g_ar_n = 0, ar_head("x", 'x', "", 10), ar_data("10 path=a\0\n", 10), ar_add("a", '0', "", "1"), ar_put(NULL, 1024);
    IS(ar("tar tf -"), 2, "");
    g_ar_n = 0, ar_head("x", 'x', "", 12), ar_data("12 path=a\0b\n", 12), ar_add("a", '0', "", "1"), ar_put(NULL, 1024);
    IS(ar("tar tf -"), 2, "");
    g_ar_n = 0, ar_add("x", 'x', "", "9 path=x\n"), ar_put(NULL, 1024);
    IS(ar("tar tf -"), 2, "");
    g_ar_n = 0, ar_head("x", 'x', "", (1 << 20) + 1), ar_data(NULL, (1 << 20) + 1), ar_put(NULL, 1024);
    IS(ar("tar tf - 2>&1"), 2, "tar: Extended header is too large\ntar: Error is not recoverable: exiting now\n");
    g_ar_n = 0, ar_add("g", 'g', "", "9 path=g\n9 uid=77\n"), ar_add("x", 'x', "", "8 path=\n8 uid=5\n"), ar_add("a", '0', "", "1"), ar_add("b", '0', "", "1"), ar_put(NULL, 1024);
    IS(ar("TZ=UTC tar tvf -"), 0, "-rw-r--r-- 5/2               1 2023-11-14 22:13 a\n-rw-r--r-- 77/2              1 2023-11-14 22:13 g\n");
    /* a name that is too long for a file, directories that are too deep: refused, and on */
    for (i = 0; i < 2; i++) {
        static char name[5100];
        n = i ? 1200 : 5000;
        snprintf(name, sizeof name, "%d path=", (int)n + 11);
        memset(name + 10, 'd', n);
        for (n = i ? 10 : n + 11; i && n < 1210; n += 2) name[n + 1] = '/';
        name[1210 + 3800 * !i] = '\n';
        n = i ? 1211 : 5011;
        if (i) memcpy(name, "1211 path=", 10);
        g_ar_n = 0, ar_head("x", 'x', "", n), ar_data(name, n), ar_add("a", '0', "", "x"), ar_add("ok", '0', "", "1"), ar_put(NULL, 1024);
        IS(ar("mkdir in; tar xf - -C in; st=$?; [ -f in/ok ] && echo ok; rm -rf in; exit $st"), 2, "ok\n");
    }
    /* what ends early leaves no half file, and says so */
    memset(s, 'x', 1500), s[1500] = 0;
    g_ar_n = 0, ar_add("d/a", '0', "", s), ar_add("b", '0', "", s), ar_put(NULL, 1024);
    for (n = 1; n < g_ar_n; n += 73) {
        r = ar_run(&o, "mkdir in; tar xf - -C in; st=$?; cd in; cat d/a b 2>/dev/null | wc -c; exit $st", n);
        i = n < 512 + 1536 ? 0 : n < 2 * (512 + 1536) ? 1500 : 3000;
        snprintf(s, sizeof s, "%d\n", (int)i);
        if (!CHECK((r.st == 2) == (n < 2 * (512 + 1536) || n % 512 != 0)) || !CHECK(!strcmp(out_of(&r), s))) printf("%d bytes: status %d, %s", (int)n, r.st, out_of(&r));
        ash_mem_free(&r.m);
        IS(run(0, "rm -r in", NULL), 0, "");
    }
#ifndef ASH_NO_PACK
    /* a bomb: the steps count what comes out, and what was written of it goes */
    g_ar_n = 0, ar_head("big", '0', "", 64 << 20);
    IS(ar("{ cat; head -c 64M /dev/zero; } | gzip -1 >s1"), 0, "");
    IS(ar("{ cat; head -c 64M /dev/zero; } | zstd -c >s2"), 0, "");
    for (i = 1; i < 3; i++) {
        int64_t t;
        o.max_steps = 20000;
        snprintf(s, sizeof s, "mkdir in; tar xf s%d -C in; echo never", (int)i);
        t = ash_i_mono();
        IS(ar_run(&o, s, 0), ASH_ERR_LIMIT, "");
        CHECK(ms_since(t) < 2000 * SLOW);
        o.max_steps = 0;
        IS(run(0, "ls in; rm -r in", NULL), 0, "");
    }
    IS(run(0, "tar xOf s1 | head -c 3 | wc -c; rm s1 s2", NULL), 0, "3\n");
#endif
    /* who may write what */
    ar_list("a|0||hi");
    IS(run(0, "mkdir in; echo hi >in/a; tar cf in/a.tar -C in a", NULL), 0, "");
    IS(run(ASH_RESTRICTED, "cd in; tar tf a.tar; tar xOf a.tar; tar c a | tar t; tar xf a.tar; echo $?; tar cf b.tar a; echo $?; tar cf a; echo $?; ls", NULL), 0, "a\nhi\na\n126\n126\n126\na\na.tar\n");
    o.flags = ASH_SANDBOX;
    IS(ar_run(&o, "tar tf -; tar cf - in | tr -d '\\0'; echo ${PIPESTATUS[0]}; tar xf -; echo $?; tar tf in/a.tar; echo $?; tar cf x in; echo $?; tar xf in/a.tar -O; echo $?", g_ar_n), 0, "a\n2\n126\n2\n126\n2\n");
    IS(ar_run(&o, "tar xOf - a", g_ar_n), 0, "hi");
    IS(run(0, "ls . in; rm -r in", NULL), 0, ".:\nin\nout\n\nin:\na\na.tar\n");
    replacing(links);
    zip_tool(links);
}

/* ------------------------------------------------------------------ arguments of other programs */

#include "test_term.h"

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
    "shopt -s expand_aliases globstar; alias e='echo ' w='a b' s='e \"x' l='l -a'\nmkdir -p d/a/b; e >d/a/b/f; e w w; s y\"; l() { :; }; eval 'e $(e w)'; echo d/** d/**/f **/**/b/; alias e l; unalias s; s; alias -p | wc -l; unalias -a; e; rm -r d",
    "echo 1 >s1.exe; chmod +x s1.exe s1 2>/dev/null; cp s1.exe s2; cp s1 s3 2>/dev/null || cp s1.exe s3.exe; mkdir d; mv s1 s3 d 2>/dev/null || mv s1.exe s3.exe d; ls d; z d; cd d; pwd | wc -l; history | wc -l; cd ..; rm -r d s2",
    RG_MEMORY JQ_MEMORY AWK_MEMORY TAR_MEMORY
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

/* ------------------------------------------------------------------ what threads share, while one of them is stopped */

/* late x: once all has been stopped it writes and writes, until nobody takes it any more. late: waits until four of them are there */
static int host_late(ash_call *c, int argc, char **argv, void *user) {
    int32_t *const there = (int32_t *)user;
    ash_shell *const sh = ash_call_shell(c);
    int64_t t;
    (void)argv;
    if (argc > 1) A_ADD(there, 1);
    while (!ash_i_token_why(sh->tok))
        if (argc < 2 && A_GET(there) == 4) return 0;
    t = ash_i_mono();
    while (!ash_i_write(sh, sh->fd[1], "late\n", 5) && ms_since(t) < 50) {
    }
    return 0;
}
static void together(void) {
    static const char *const S[] = {
        /* the steps run out while others still write to what $( ) collects */
        "x=$(while :; do printf %50000d 1 & done); echo ${#x}", "f() { printf %50000d 1; }; x=$(f & f & f & while :; do f; done); echo ${#x}", "x=$(yes | { cat & cat & while :; do echo b & done; }); echo ${#x}",
        "(PS4='$(while :; do echo & done)> '; set -x; echo a)", "x=$(\"$SELF\" --argv a & yes & \"$SELF\" --argv b; while :; do echo & done); echo ${#x}",
        "{ while :; do printf %50000d 1; done; } >/dev/null & { while :; do printf %50000d 1; done; } >/dev/null & while :; do :; done",
        /* programs that start at the same time get one input, and somebody else reads from it, too */
        "exec 3<<<abc; \"$SELF\" --argv a <&3 | \"$SELF\" --argv b <&3 | cat - /dev/fd/3 | \"$SELF\" --argv c <&3; wait",
        "exec 3< <(seq 50); read x <&3; \"$SELF\" --argv a <&3 | \"$SELF\" --argv b <&3 | read y <&3 | tail -n 1 <&3 | \"$SELF\" --argv c <&3; wait"};
    enum { ENDLESS = 5 }; /* up to this one */
    size_t i;
    int k;
    int64_t base, now;
    ash_shell *sh;
    ash_mem m;
    ash_io io;
    ash_opts o;
    ash_i_alloc_stats(&base, NULL);
    for (i = 0; i < COUNT(S); i++)
        for (k = 0; k < 30; k++) {
            o = opts_of(0), o.max_steps = (uint64_t)(150 + k * 58);
            memset(&m, 0, sizeof m);
            ash_io_memory(&io, &m);
            if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io) && !ash_set_var(sh, "SELF", g_self, 0))) return;
            now = ash_eval(sh, S[i], ASH_NTS);
            CHECK(now == ASH_ERR_LIMIT || (i > ENDLESS && now >= 0));
            if (now < 0) CHECK(!A_GET(&sh->fam->threads)); /* nothing goes on that would use up the steps of what comes next */
            if (!CHECK(ash_eval(sh, "on=$(echo on)", ASH_NTS) == 0 && ash_get_var(sh, "on") && !strcmp(ash_get_var(sh, "on"), "on"))) printf("%s (%d steps): %s\n", S[i], (int)o.max_steps, m.err_n ? m.err : "");
            ash_close(sh);
            ash_mem_free(&m);
            ash_i_alloc_stats(&now, NULL);
            if (!CHECK(now == base)) printf("%s (%d steps): %d blocks leaked\n", S[i], (int)o.max_steps, (int)(now - base));
        }
    /* not left to chance: while what $( ) has collected is taken, four write to it */
    for (k = 0; k < 60; k++) {
        int32_t there = 0;
        o = opts_of(0), o.max_steps = 2000;
        memset(&m, 0, sizeof m);
        ash_io_memory(&io, &m);
        if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io) && !ash_register_builtin(sh, "late", host_late, &there))) return;
        CHECK(ash_eval(sh, "x=$(echo a; late a & late b & late c & late d & late; while :; do :; done)", ASH_NTS) == ASH_ERR_LIMIT && there == 4);
        CHECK(!A_GET(&sh->fam->threads));
        CHECK(ash_eval(sh, "x=$(echo on)", ASH_NTS) == 0 && !strcmp(ash_get_var(sh, "x"), "on") && !m.out_n && !m.err_n);
        ash_close(sh);
        ash_mem_free(&m);
        ash_i_alloc_stats(&now, NULL);
        CHECK(now == base);
    }
    /* one evaluation after the other while jobs of the first go on; and the umask of the process changes */
    o = opts_of(0), o.max_steps = (uint64_t)1 << 40;
    memset(&m, 0, sizeof m);
    ash_io_memory(&io, &m);
    if (!CHECK(!ash_open(&sh, &o) && !ash_set_io(sh, &io))) return;
    sh->fam->owner = 1;
    CHECK(!ash_eval(sh, "old=$(umask); while :; do echo >s1; rm s1; done & while :; do x=$(jobs -p; trap); done &", ASH_NTS));
    for (k = 0; k < 200; k++) CHECK(!ash_eval(sh, "umask 077; jobs -p >/dev/null; umask 022; trap 'echo' USR1; trap - USR1", ASH_NTS));
    CHECK(!ash_eval(sh, "umask $old; kill %1 %2; wait; rm -f s1", ASH_NTS) && !m.err_n);
    ash_close(sh);
    ash_mem_free(&m);
    ash_i_alloc_stats(&now, NULL);
    CHECK(now == base);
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
    } PARTS[] = {{"api", api}, {"limits", limits}, {"hostile", hostile}, {"long_programs", long_programs}, {"cancelling", cancelling}, {"hidden", HIDDEN}, {"closing", closing}, {"edges", edges}, {"texts", texts}, {"restricted", restricted}, {"rg", rg_tool}, {"jq", jq_tool}, {"awk", awk_tool}, {"tar", tar_tool}, {"terminal", terminal}, {"at_home", at_home}, {"program", program}, {"arguments", arguments}, {"side_by_side", side_by_side}, {"together", together}, {"interrupted", interrupted}, {"memory_term", memory_term}, {"memory", memory}};
    ash_shell *sh;
    char dir[64], script[200];
    static char self[4096];
    int64_t blocks, calls;
    size_t i;
#if ASH_WIN
    { /* as Windows itself takes the command line apart, in UTF-8 */
        WCHAR **const w = CommandLineToArgvW(GetCommandLineW(), &argc);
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
#if ASH_WIN
    if (argc > 1 && !strcmp(argv[1], "--console")) {
        if (!freopen("console", "w", stdout)) return 2;
        g_self = argv[0];
        g_part = "hidden";
        hidden();
        printf("checks %d\n", g_checks);
        return g_bad != 0;
    }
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
        int k = argc - 1;
        while (k > 0 && strcmp(argv[k], PARTS[i].name)) k--;
        if (argc > 1 && !k == !!strcmp(argv[1], "not")) continue; /* PART..., or not PART...: all others */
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
