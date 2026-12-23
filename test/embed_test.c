/*
 * embed_test.c - what a program that embeds the library sees: acuens_sh.h and the two archives, nothing
 * else. cc app.c -Iinclude -Lbuild -lacuens_sh -lacuens_pack (Linux: -pthread)
 */
#include "acuens_sh.h"

#include <stdio.h>
#include <string.h>

static int g_checks, g_fails;
static void check(int ok, const char *what, int line) {
    g_checks++;
    if (!ok) g_fails++, printf("FAIL line %d: %s\n", line, what);
}
#define CHECK(x) check((x) != 0, #x, __LINE__)

/* a command of the program's own: adds up the numbers it reads, any stage of a pipeline */
static int sum(ash_call *c, int argc, char **argv, void *user) {
    char b[64], out[32];
    long n = 0, v = 0, total = 0;
    ptrdiff_t k, i;
    (void)argv;
    if (argc > 1) return ash_call_error(c, "sum: no arguments\n", 18), 2;
    while ((k = ash_call_read(c, b, sizeof b)) > 0)
        for (i = 0; i < k; i++) {
            if (b[i] == '\n') total += v, v = 0, n++;
            else v = v * 10 + (b[i] - '0');
        }
    *(long *)user += n;
    return ash_call_write(c, out, (size_t)snprintf(out, sizeof out, "%ld\n", total));
}

int main(void) {
    static const char *const ENV[] = {"PATH=/none", "GREETING=hello", NULL}, *const ARGS[] = {"first", "second one"};
    static const char *const ALLOW[] = {"git", NULL};
    ash_opts o;
    ash_shell *sh, *other;
    ash_io io;
    ash_mem m;
    char report[8192];
    long lines = 0;
    memset(&m, 0, sizeof m);
    m.in = "3\n1\n2\n", m.in_n = 6;
    ash_opts_init(&o);
    o.env = ENV, o.arg0 = "app", o.allow = ALLOW;
    CHECK(!strcmp(ash_version(), ASH_VERSION) && !strcmp(ash_version(), "1.1.0"));
    CHECK(!ash_open(&sh, &o));
    ash_io_memory(&io, &m);
    CHECK(!ash_set_io(sh, &io) && !ash_register_builtin(sh, "sum", sum, &lines) && !ash_set_args(sh, 2, ARGS));
    CHECK(ash_eval(sh, "sort | tee /dev/stderr | sum", ASH_NTS) == 0);
    CHECK(m.out && !strcmp(m.out, "6\n") && m.err && !strcmp(m.err, "1\n2\n3\n") && lines == 3);
    m.out_n = m.err_n = 0;
    CHECK(ash_eval(sh, "greet() { echo \"$GREETING, $1\"; }; greet \"$2\"; seq 100 | sum; exit 7", ASH_NTS) == 7);
    CHECK(!strcmp(m.out, "hello, second one\n5050\n") && ash_exited(sh) && ash_last_status(sh) == 7);
    CHECK(!ash_set_var(sh, "n", "41", 0) && ash_eval(sh, "n=$((n + 1)); (n=0)", ASH_NTS) == 0 && !strcmp(ash_get_var(sh, "n"), "42"));
    CHECK(ash_eval(sh, "sum too many 2>/dev/null", ASH_NTS) == 2 && ash_eval(sh, "if", ASH_NTS) == 2);
    /* a second one next to it, which may only look */
    o.flags = ASH_RESTRICTED, o.max_steps = 1000;
    CHECK(!ash_open(&other, &o) && !ash_set_io(other, &io));
    CHECK(ash_eval(other, "echo x > made_by_embed_test", ASH_NTS) != 0 && ash_eval(other, "[ -e made_by_embed_test ]", ASH_NTS) == 1);
    CHECK(ash_eval(other, "while :; do :; done", ASH_NTS) == ASH_ERR_LIMIT && ash_eval(other, "echo $n", ASH_NTS) == 0);
    CHECK(!strcmp(ash_strerror(ASH_ERR_LIMIT), "over the limit of steps"));
    ash_close(other);
    CHECK(ash_finish(sh) == 2);
    ash_close(sh);
    ash_mem_free(&m);
    if (ash_selftest(report, sizeof report)) g_fails++, printf("%s", report);
    g_checks++;
    printf("embed_test: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails != 0;
}
