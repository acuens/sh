/*
 * fuzz_entry.c - one input is [what][how][text]: a script, or a pattern, a sed script, an expression, a
 * command line and what it works on; keys for the line editor; a script whose result is asked for as JSON.
 * All of it runs in a sandbox (ASH_SANDBOX): no file, no program, no waiting; with few steps and little
 * memory. Whatever comes, the shell must be usable afterwards. Built with -DASH_TRACK_ALLOC (./build.sh fuzz
 * does) `how` also says which thread cannot be started or which allocation fails, and nothing may be left in
 * memory after any input.
 */
#include "ash_internal.h"

#include <stdlib.h>

int ac_fuzz_target(const uint8_t *data, size_t size);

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
    "shopt -s expand_aliases globstar; eval \"alias $1\"; eval \"$2\"; alias; unalias -a; echo **/$1",
    "history $1; z $1; clear $2; shopt -s autocd; $1",
    "\1", /* keys */
    "\2", /* --exec-json */
    /* rg */
    "rg -n -C1 --color=always -e \"$1\" -; rg -oi --json -- \"$1\" <<<\"$2\"; rg -g \"$1\" -g \"$2\" a <<<a; rg -wF \"$1\" <<<\"$2\"; rg -xvS -e \"$1\" -e \"$2\" <<<\"$1\"",
    /* jq */
    "jq -c \"$1\"; jq -nr --arg a \"$1\" --arg b \"$2\" '$a|fromjson?,test($b)?,@csv?,@sh'",
    "jq -S . | jq -cs 'sort,unique,[paths],tojson,(.[]|to_entries?),flatten' | wc -c; jq -n \"$2\"",
    /* awk */
    "awk \"$1\"",
    "awk -F \"$1\" -v \"x=$1\" 'BEGIN { RS = x; printf x, 1, \"a\", 2.5; print x + 0, x ~ x } $2 ~ x { n = split($0, a, x); gsub(x, \"<&>\"); sub(/./, x); $3 = n; print; print match($0, x), substr($0, n, x), toupper(x) }'",
    /* tar */
    "tar -tvf -",
    "tar -xOf - --strip-components=1 --exclude=\"$1\"",
    "unzip -l - | tail -n 3; unzip -p \"$1\"",
    "unzip -p - | sha256sum",
    /* what is behind a \\ in a pattern of awk */
    "awk \"BEGIN { FS = \\\"[$1]\\\"; RS = \\\"$1\\\" } { n = gsub(/$1/, \\\"<&>\\\"); print n, NF, sub(\\\"$1\\\", \\\"$1\\\"), match(\\$0, /[$1]($1)+/), split(\\$0, a, /[^$1]/) } \\$0 !~ \\\"[$1]\\\" || /$1$/\"",
    /* read */
    "read -s $1; echo \"$? $REPLY\"; read -rs -p \"$1\" -n 3 -t 9 a b; echo \"<$a|$b>\"; IFS=$1 read -s -a c -d \"$2\"; echo \"${c[@]}\"; read -sN 2 d; read -s -t 0 && read -s e; read -s f <<<\"$1\"; echo \"$d$e$f\"",
};

/* a terminal: every key is there at once, or only when it is waited for */
typedef struct keys {
    const char *s;
    size_t n, at, shown;
    int cols, rows, raw;
    unsigned slow;
    int any; /* it may change PS1, which is shown as it is */
} keys;
static int next_key(void *ctx, int ms) {
    keys *const k = (keys *)ctx;
    if (!k->raw) abort();
    if (k->at >= k->n) return KEY_END;
    if (ms >= 0 && k->slow >> (k->at & 7) & 1) return KEY_NONE;
    return (uint8_t)k->s[k->at++];
}
static void show(void *ctx, const char *s, size_t n) {
    keys *const k = (keys *)ctx;
    size_t i;
    for (i = 0; i < n && !k->any; i++)
        if ((uint8_t)s[i] < 32 && s[i] != 27 && s[i] != '\r' && s[i] != '\n' && s[i] != 7) abort(); /* no control character of the input gets here */
    k->shown += n;
}
static void size_of(void *ctx, int *cols, int *rows) { *cols = ((keys *)ctx)->cols, *rows = ((keys *)ctx)->rows; }
static int raw(void *ctx, int on) { return ((keys *)ctx)->raw = on == 1, 0; }
static void put(void *ctx, const char *s, size_t n) { ash_i_put((ash_buf *)ctx, s, n); }
static void check_json(const ash_buf *b) { /* one line, no control character, UTF-8 */
    size_t i;
    uint32_t c;
    int k;
    if (b->err) return;
    if (b->n < 200 || b->p[0] != '{' || strcmp(b->p + b->n - 2, "}\n")) abort();
    for (i = 0; i + 1 < b->n; i += (size_t)k)
        if (!(k = ash_i_utf8(b->p + i, b->n - i, &c)) || c < 32) abort();
}

int ac_fuzz_target(const uint8_t *data, size_t size) {
    static const char *const ENV[] = {"PATH=/bin", "HOME=/h", "TZ=UTC", NULL};
    const char *arg[2], *script;
    char *text;
    ash_opts o;
    ash_shell *sh;
    ash_io io;
    ash_mem m;
    size_t n, mode = 0, how = 0;
    int st;
#ifdef ASH_TRACK_ALLOC
    int64_t before, after;
    ash_i_alloc_stats(&before, NULL);
#endif
    if (size) mode = *data++ % COUNT(SCRIPT), size--;
    if (size) how = *data++, size--;
    if (!(text = (char *)malloc(size + 1))) abort();
    if (size) memcpy(text, data, size);
    text[size] = 0;
    ash_opts_init(&o);
    o.flags = ASH_SANDBOX, o.max_steps = 1000, o.max_expand_bytes = 65536, o.max_pipe_bytes = 262144, o.env = ENV;
    if (ash_open(&sh, &o)) abort();
    memset(&m, 0, sizeof m);
    m.in = text, m.in_n = size, m.max = 1 << 20;
    ash_io_memory(&io, &m);
    script = SCRIPT[mode];
    n = strcspn(text, "\n"); /* the first line is $1, the rest $2 and standard input */
    if (script && *script > 2 && n < size) text[n] = 0, m.in += n + 1, m.in_n -= n + 1;
    arg[0] = text, arg[1] = script && n < size ? text + n + 1 : "abc";
    if (ash_set_io(sh, &io) || ash_set_args(sh, 2, arg)) abort();
#ifdef ASH_TRACK_ALLOC
    if (how > 191) ash_i_alloc_fail_at((int64_t)((size * 7 + how) % 300));
    else if (how > 127) ash_i_thread_fail_at((int64_t)(how % 3), how > 160);
#endif
    if (script && *script == 1) {
        keys k;
        ash_term t;
        ash_edit *e;
        memset(&k, 0, sizeof k);
        k.any = strstr(text, "P") != NULL || strlen(text) < size;
        k.s = text, k.n = size, k.cols = (int)(how % 37) + 1, k.rows = (int)(how % 7) + 1, k.slow = (unsigned)how * 73;
        t.ctx = &k, t.key = next_key, t.show = show, t.size = size_of, t.raw = raw;
        if ((e = ash_i_edit_new(sh, &t)) != NULL) {
            sh->interactive = 1, sh->shopts |= S_AUTOCD;
            ash_i_run_lines(sh, sh->fam->reader, sh->fam->reader_ctx);
            sh->interactive = 0;
            if (k.raw) abort();
            ash_i_edit_free(e);
        }
        st = 0;
    } else if (script && *script == 2) {
        ash_exec *const x = ash_i_exec_new(sh, how % 100 * 10, 0);
        ash_buf b = {0};
        st = ash_eval(sh, text, size);
        if (x) {
#ifdef ASH_TRACK_ALLOC
            ash_i_alloc_fail_at(-1);
#endif
            ash_i_exec_end(x, st, put, &b);
            check_json(&b);
            ash_set_io(sh, &io);
            ash_i_exec_free(x);
        }
        ash_i_bfree(&b);
    } else {
        st = script ? ash_eval(sh, script, ASH_NTS) : ash_eval(sh, text, size);
    }
    if (st == ASH_ERR_ARG) abort();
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
