/* ash_self.c - known answers of every part, in memory: no file, no program, no thread left behind. */
#include "ash_internal.h"

typedef struct answer {
    const char *name, *script, *in, *out;
    int status;
} answer;
static const answer A[] = {
    {"expansion", "p=/a/b.c.d; echo ${p##*/} ${p%.*} ${#p} ${e:-D} ${p/b/X}; a=(1 'b c'); a+=(w); printf '<%s>' \"${a[@]}\" 'q\"$a' $'\\x41'; echo $((7/2-7%3)) $((2**10))", "", "b.c.d /a/b.c 8 D /a/X.c.d\n<1><b c><w><q\"$a><A>2 1024\n", 0},
    {"control", "f() { local v=$1; shift; echo $v $#; return 3; }; v=o; f a b; echo $? $v; for i in 1 2 3; do [ $i = 2 ] && continue; case $i in [1-2]) echo x;; *) break;; esac; done", "", "a 1\n3 o\nx\n", 0},
    {"files", "x=1; cat <<A; cat <<<$x$x; { echo o; echo e >&2; } 2>&1 >/dev/null | sed s/e/E/; echo x 2>/dev/null >/x; echo $?\n$x \\$x\nA\n", "", "1 $x\n11\nE\n1\n", 0},
    {"pipes", "seq 1 1000 | grep -v 7 | sort -rn | head -n 2; false | true; echo $? ${PIPESTATUS[0]}; set -o pipefail; false | true; echo $?", "", "1000\n999\n0 1\n1\n", 0},
    {"errexit and traps", "trap 'echo bye $?' EXIT; set -e; false || echo go; if false; then :; fi; ! true; false; echo never", "", "go\nbye 1\n", 1},
    {"read", "while IFS=: read -r a b; do echo \"$b|$a\"; done", "1:2:3\n\\a: b\n", "2:3|1\n b|\\a\n", 0},
    {"tests", "[ 2 -gt 1 ] && [[ a < b && abc =~ ^(a)(.*)$ ]] && echo ${BASH_REMATCH[2]}; printf '%5d|%-5s|%05.1f|%x\\n' 42 ab 3.14159 255", "", "bc\n   42|ab   |003.1|ff\n", 0},
    {"grep", "grep -E -B1 -A1 '^(b|f)$'", "a\nb\nc\nd\ne\nf\n", "a\nb\nc\n--\ne\nf\n", 0},
    {"sed", "sed -e ':a' -e 'N' -e '$!ba' -e 's/\\n/,/g;s/\\(.\\),2/2\\1/'", "1\n2\n3\n", "21,3\n", 0},
    {"sort and cut", "sort -t: -k2,2n -k1,1r | uniq -c | tr -s ' ' | cut -d: -f1", "a:10\nb:9\nc:10\na:10\n", " 1 b\n 1 c\n 2 a\n", 0},
    {"UTF-8", "v=$(cat); echo ${#v} ${v:1:2}; echo $v | wc -m", "\344\270\255\346\226\207!\n", "3 \346\226\207!\n4\n", 0},
    {"errors", "eval 'if true; then' 2>/dev/null; echo $?; f() { f; }; f 2>/dev/null\necho $?; ls / 2>/dev/null; [ $? != 0 ] && echo no", "", "2\n1\nno\n", 0},
};

static int text(ash_buf *b, int ok, const char *name) {
    ash_i_fmt(b, "%s %s\n", ok ? "ok  " : "FAIL", name);
    return !ok;
}
static int hashes(void) {
    static const char *const V[][2] = {{"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"}};
    static const char H[] = "0123456789abcdef";
    size_t i, k;
    for (i = 0; i < COUNT(V); i++) {
        ash_sha256 s;
        uint8_t d[32];
        ash_i_sha256_init(&s);
        for (k = 0; V[i][0][k]; k++) ash_i_sha256_update(&s, V[i][0] + k, 1);
        ash_i_sha256_final(&s, d);
        for (k = 0; k < 32; k++)
            if (H[d[k] >> 4] != V[i][1][2 * k] || H[d[k] & 15] != V[i][1][2 * k + 1]) return 0;
    }
    return 1;
}
static int patterns(void) { /* (a+)+b on fifty a: linear, or this never ends */
    static const char P[] = "(a+)+b";
    char s[50];
    const char *err;
    ash_re *re = ash_i_re_new(P, sizeof P - 1, RE_ERE, &err);
    int64_t t = ash_i_mono();
    int r;
    if (!re) return 0;
    memset(s, 'a', sizeof s);
    r = ash_i_re_exec(re, s, sizeof s, 0, NULL);
    t = ash_i_mono() - t;
    ash_i_re_free(re);
    return r == 0 && t < NS_IN_S / 20;
}
static int limits(void) { /* an endless loop ends where it was told to, and the next one starts afresh */
    ash_opts o;
    ash_shell *sh;
    int a, b;
    ash_opts_init(&o);
    o.flags = ASH_SANDBOX;
    o.max_steps = 5000;
    if (ash_open(&sh, &o)) return 0;
    ash_set_io(sh, &(ash_io){NULL, NULL, NULL});
    a = ash_eval(sh, "while :; do :; done", ASH_NTS);
    b = ash_eval(sh, "exit 7", ASH_NTS);
    ash_close(sh);
    return a == ASH_ERR_LIMIT && b == 7;
}
int ash_selftest(char *report, size_t cap) {
    ash_buf b = {0};
    size_t i;
    int bad = 0;
    for (i = 0; i < COUNT(A); i++) {
        ash_opts o;
        ash_shell *sh;
        ash_mem m;
        ash_io io;
        int st = -1, ok = 0;
        ash_opts_init(&o);
        o.flags = ASH_SANDBOX;
        o.max_steps = 1000000;
        memset(&m, 0, sizeof m);
        m.in = A[i].in, m.in_n = strlen(A[i].in);
        ash_io_memory(&io, &m);
        if (!ash_open(&sh, &o)) {
            ash_set_io(sh, &io);
            st = ash_eval(sh, A[i].script, ASH_NTS);
            if (st >= 0) st = ash_finish(sh);
            ash_close(sh);
            ok = st == A[i].status && m.out_n == strlen(A[i].out) && !memcmp(m.out ? m.out : "", A[i].out, m.out_n);
        }
        bad += text(&b, ok, A[i].name);
        if (!ok) ash_i_fmt(&b, "     status %d, output: %s\n     errors: %s\n", st, m.out ? m.out : "", m.err ? m.err : "");
        ash_mem_free(&m);
    }
    bad += text(&b, hashes(), "SHA-256");
    bad += text(&b, patterns(), "hostile regular expression");
    bad += text(&b, limits(), "steps");
    ash_i_fmt(&b, "selftest: %d of %d passed\n", (int)COUNT(A) + 3 - bad, (int)COUNT(A) + 3);
    if (b.err) bad++;
    if (report && cap) {
        const size_t n = MIN(b.n, cap - 1);
        memcpy(report, ash_i_str(&b), n);
        report[n] = 0;
    }
    ash_i_bfree(&b);
    return bad;
}
