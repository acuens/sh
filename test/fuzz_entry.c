/*
 * fuzz_entry.c - one input is [mode][text]: a script, or a pattern, a sed script, an expression, a
 * command line and what it works on. All of it runs in a sandbox (ASH_SANDBOX): no file, no program,
 * no waiting; with few steps and little memory. Whatever comes, the shell must be usable afterwards.
 * Built with -DASH_TRACK_ALLOC (./build.sh fuzz does) the mode also says which thread cannot be started or
 * which allocation fails, and nothing may be left in memory after any input.
 */
#include "acuens_sh.h"

#include <stdlib.h>
#include <string.h>

int ac_fuzz_target(const uint8_t *data, size_t size);
#ifdef ASH_TRACK_ALLOC
void ash_i_alloc_stats(int64_t *blocks, int64_t *calls);
void ash_i_alloc_fail_at(int64_t n);
void ash_i_thread_fail_at(int64_t n, int all);
#endif

static const char *const SCRIPT[] = {
    NULL, /* the text itself */
    "[[ $2 =~ $1 ]] && echo \"${BASH_REMATCH[@]}\"; grep -E -on -e \"$1\"",
    "grep -c -e \"$1\"; [[ $2 =~ $1 ]]; expr \"$2\" : \"$1\"",
    "sed -e \"$1\"",
    "sed -nE -e \"$1\"",
    "echo $(($1)); let \"$1\"; (($1)) || a[$1]=1; echo ${a[@]} $((x = $2))",
    "case $2 in $1) echo y;; esac; echo \"${2//$1/<&>}\" \"${2/#$1}\" \"${2/%$1/e}\" ${2#$1} ${2##$1} ${2%$1} ${2%%$1} ${2^^$1}",
    "printf \"$1\" \"$2\" 7 abc; echo -e \"$1\"; [ $1 ]; printf %b%q \"$1\" \"$2\"",
    "read -r cmd rest <<<\"$1\"; $cmd $rest",
    "eval \"$1\" | cat; eval \"$2\" <<<\"$1\"",
    "sort $1 | uniq -c | cut $1 | tr \"$1\" \"$2\" | head $1",
    "gunzip -c | wc -c; date -u -d \"$1\"; sleep \"$1\"; seq $1",
    "unzstd -c | sha256sum; find $1; ls $1; env $1",
    "exec < <(eval \"$1\"); read x; eval \"$2\"; echo $x; exec < <(yes)",
    "eval \"$1\" & eval \"$2\" | eval \"$1\" | cat & cat <(eval \"$2\") <(eval \"$1\"); (eval \"$1\") & wait; echo $? $!",
    "exec 3< <(yes) 4> >(eval \"$1\"); { eval \"$2\"; } <&3 >&4; [[ $1 && $2 || ! $1 ]]; unset \"$1\"; test -v \"$2\"; a=(\"$@\" [$1]=x); echo ${!a[@]} ${1:$2} ${a[@]:$1:$2}",
    "PS4=$1; set -x; x=$(echo $2); for i in 1 2; do [[ $x = $i ]]; done; ((x)); case $2 in a) ;; esac",
};

int ac_fuzz_target(const uint8_t *data, size_t size) {
    static const char *const ENV[] = {"PATH=/bin", "HOME=/h", "TZ=UTC", NULL};
    const char *arg[2], *script;
    char *text;
    ash_opts o;
    ash_shell *sh;
    ash_io io;
    ash_mem m;
    size_t n, mode = 0, how;
#ifdef ASH_TRACK_ALLOC
    int64_t before, after;
    ash_i_alloc_stats(&before, NULL);
#endif
    if (size) mode = *data++, size--;
    how = mode / (sizeof SCRIPT / sizeof *SCRIPT); /* 0 to 15 */
    if (!(text = (char *)malloc(size + 1))) abort();
    if (size) memcpy(text, data, size);
    text[size] = 0;
    ash_opts_init(&o);
    o.flags = ASH_SANDBOX, o.max_steps = 1000, o.max_expand_bytes = 65536, o.max_pipe_bytes = 262144, o.env = ENV;
    if (ash_open(&sh, &o)) abort();
    memset(&m, 0, sizeof m);
    m.in = text, m.in_n = size, m.max = 1 << 20;
    ash_io_memory(&io, &m);
    script = SCRIPT[mode % (sizeof SCRIPT / sizeof *SCRIPT)];
    n = strcspn(text, "\n"); /* the first line is $1, the rest $2 and standard input */
    if (script && n < size) text[n] = 0, m.in += n + 1, m.in_n -= n + 1;
    arg[0] = text, arg[1] = script && n < size ? text + n + 1 : "abc";
    if (ash_set_io(sh, &io) || ash_set_args(sh, 2, arg)) abort();
#ifdef ASH_TRACK_ALLOC
    if (how > 11) ash_i_alloc_fail_at((int64_t)(size * 7 % 300));
    else if (how > 5) ash_i_thread_fail_at((int64_t)(how % 3), how > 8);
#endif
    if (script ? ash_eval(sh, script, ASH_NTS) == ASH_ERR_ARG : ash_eval(sh, text, size) == ASH_ERR_ARG) abort();
#ifdef ASH_TRACK_ALLOC
    ash_i_alloc_fail_at(-1), ash_i_thread_fail_at(-1, 0);
#else
    (void)how;
#endif
    m.max = 0; /* what is left must work: a new command, and the end */
    if (ash_eval(sh, "command echo on >/dev/null", ASH_NTS) == ASH_ERR_ARG) abort(); /* a job may still use up the steps */
    ash_finish(sh);
    ash_close(sh);
    ash_mem_free(&m);
    free(text);
#ifdef ASH_TRACK_ALLOC
    ash_i_alloc_stats(&after, NULL);
    if (after != before) abort();
#endif
    return 0;
}
