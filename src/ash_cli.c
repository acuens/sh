/* ash_cli.c - the program: arguments, signals, the terminal. */
#include "ash_internal.h"

#include <stdlib.h>

#if ASH_WIN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
/* What MinGW's start-up code calls to patch references to the data of a DLL, with 4 KB behind it. There
 * are none here, and cannot be: build.sh links with --disable-auto-import, which makes one an error. */
void _pei386_runtime_relocator(void);
void _pei386_runtime_relocator(void) {}
#else
#include <errno.h>
#include <signal.h>
#include <termios.h>
#include <unistd.h>
#endif

static const char USAGE[] =
    "acuens-sh " ASH_VERSION " - a POSIX shell with its tools built in\n"
    "\n"
    "  acuens-sh [OPTION]... -c COMMAND [NAME [ARGUMENT]...]\n"
    "  acuens-sh [OPTION]... SCRIPT [ARGUMENT]...\n"
    "  acuens-sh [OPTION]... < SCRIPT\n"
    "  acuens-sh                          commands from the terminal\n"
    "  acuens-sh --bench [--json] | --selftest | --version | --help\n"
    "\n"
    "  -e -u -x -f -C -n, -o pipefail     as `set` has them\n"
    "  --restricted                       no files written, only built-in commands\n"
    "  --allow=NAME[,NAME]...             programs that may run in a restricted shell\n"
    "  --max-steps=N                      end after that many commands and blocks of data\n"
    "\n"
    "`help` lists the commands that are built in.\n";

static ash_shell *g_shell; /* the one signals go to */

/* ------------------------------------------------------------------ signals */

static void got_signal(int t) {
    if (g_shell) ash_i_signal(g_shell, t);
}
#if ASH_WIN
static BOOL WINAPI on_ctrl(DWORD what) {
    got_signal(what == CTRL_C_EVENT || what == CTRL_BREAK_EVENT ? T_INT : T_TERM);
    if (what != CTRL_C_EVENT && what != CTRL_BREAK_EVENT) Sleep(3000); /* the process ends when this returns */
    return TRUE;
}
static void catch_signals(void) { SetConsoleCtrlHandler(on_ctrl, TRUE); }
#else
static void on_signal(int n) {
    int t;
    for (t = T_HUP; t < T_COUNT; t++)
        if (ash_i_signo(t) == n && n) got_signal(t);
}
static void catch_signals(void) {
    static const int S[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGUSR1, SIGUSR2};
    size_t i;
    struct sigaction a, old;
    for (i = 0; i < COUNT(S); i++) {
        memset(&a, 0, sizeof a);
        a.sa_handler = on_signal;
        sigemptyset(&a.sa_mask);
        if (!sigaction(S[i], NULL, &old) && old.sa_handler != SIG_IGN) sigaction(S[i], &a, NULL); /* nohup stays */
    }
}
#endif

/* ------------------------------------------------------------------ the terminal */

typedef struct term {
    ash_shell *sh;
    char **hist;
    int hist_n;
    char in[256];
    size_t at, n;
#if ASH_WIN
    DWORD mode;
#else
    struct termios mode;
#endif
} term;
enum { HIST_MAX = 1000 };

static int raw(term *t, int on) {
#if ASH_WIN
    const HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (!on) return SetConsoleMode(h, t->mode) ? 0 : -1;
    return GetConsoleMode(h, &t->mode) && SetConsoleMode(h, ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_EXTENDED_FLAGS | ENABLE_QUICK_EDIT_MODE) ? 0 : -1;
#else
    struct termios m;
    if (!on) return tcsetattr(0, TCSADRAIN, &t->mode);
    if (tcgetattr(0, &t->mode)) return -1;
    m = t->mode;
    m.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
    m.c_iflag &= ~(tcflag_t)(IXON | ICRNL | INLCR);
    m.c_cc[VMIN] = 1, m.c_cc[VTIME] = 0;
    return tcsetattr(0, TCSADRAIN, &m);
#endif
}
static int key(term *t) { /* a byte, or -1 */
    if (t->at == t->n) {
        const ptrdiff_t n = ash_i_read(t->sh, t->sh->fd[0], t->in, sizeof t->in);
        if (n <= 0) return -1;
        t->at = 0, t->n = (size_t)n;
    }
    return (uint8_t)t->in[t->at++];
}
static void show(term *t, const char *s, size_t n) {
    if (t->sh->fd[2]) (void)ash_i_write(t->sh, t->sh->fd[2], s, n);
}
static int width(const char *s, size_t n) { return (int)ash_i_widths(s, n); }
static size_t left_of(const ash_buf *b, size_t at) {
    if (at) at--;
    while (at && ((uint8_t)b->p[at] & 0xc0) == 0x80) at--;
    return at;
}
static size_t right_of(const ash_buf *b, size_t at) {
    if (at < b->n) at++;
    while (at < b->n && ((uint8_t)b->p[at] & 0xc0) == 0x80) at++;
    return at;
}
static void draw(term *t, const char *prompt, const ash_buf *b, size_t at) {
    const int cols = ash_i_columns(t->sh->fd[2]), pw = width(prompt, strlen(prompt)), room = (cols > pw + 10 ? cols : pw + 80) - pw - 1;
    size_t from = 0, to;
    ash_buf o = {0};
    int w;
    while (width(ash_i_str(b) + from, at - from) > room) from = right_of(b, from); /* one line, moved sideways */
    for (to = b->n; to > at && width(ash_i_str(b) + from, to - from) > room; to = left_of(b, to)) {
    }
    ash_i_fmt(&o, "\r%s", prompt);
    ash_i_put(&o, ash_i_str(b) + from, to - from);
    ash_i_puts(&o, "\x1b[K\r");
    w = pw + width(ash_i_str(b) + from, at - from);
    if (w) ash_i_fmt(&o, "\x1b[%dC", w);
    if (!o.err) show(t, o.p, o.n);
    ash_i_bfree(&o);
}
static void cut(ash_buf *b, size_t from, size_t to) {
    memmove(b->p + from, b->p + to, b->n - to + 1);
    b->n -= to - from;
}
static void take(ash_buf *b, const char *s) {
    b->n = 0;
    ash_i_put(b, s, strlen(s));
}

/* 1 a line in b, 0 the end, -1 Ctrl-C */
static int edit(term *t, const char *prompt, ash_buf *b) {
    size_t at = 0, i;
    int h = t->hist_n;
    ash_buf mine = {0}; /* what was typed before going up */
    int r = 2;
    ash_i_room(b, 1);
    if (!b->p) return 0;
    b->p[0] = 0;
    if (raw(t, 1)) return 0;
    draw(t, prompt, b, at);
    while (r == 2 && !b->err) {
        int c = key(t), up = 0;
        if (c == 27) {
            c = key(t);
            if (c == '[' || c == 'O') {
                int num = 0;
                for (c = key(t); IS_DIGIT(c) || c == ';'; c = key(t)) num = c == ';' ? 0 : num < 100 ? num * 10 + c - '0' : num;
                c = c == 'A' ? 16 : c == 'B' ? 14 : c == 'C' ? 6 : c == 'D' ? 2 : c == 'H' ? 1 : c == 'F' ? 5 : c == '~' ? (num == 1 || num == 7 ? 1 : num == 4 || num == 8 ? 5 : num == 3 ? 256 : 0) : 0;
            } else {
                c = 0;
            }
        }
        switch (c) {
            case -1: r = 0; break;
            case 3:
                show(t, "^C", 2);
                b->n = 0;
                r = -1;
                break;
            case 4:
                if (!b->n) r = 0;
                else if (at < b->n) cut(b, at, right_of(b, at));
                break;
            case 256:
                if (at < b->n) cut(b, at, right_of(b, at));
                break;
            case '\r': case '\n': r = 1; break;
            case 8: case 127:
                i = left_of(b, at);
                cut(b, i, at);
                at = i;
                break;
            case 1: at = 0; break;
            case 5: at = b->n; break;
            case 2: at = left_of(b, at); break;
            case 6: at = right_of(b, at); break;
            case 11: cut(b, at, b->n); break;
            case 21:
                cut(b, 0, at);
                at = 0;
                break;
            case 23:
                for (i = at; i && b->p[i - 1] == ' '; i--) {
                }
                for (; i && b->p[i - 1] != ' '; i--) {
                }
                cut(b, i, at);
                at = i;
                break;
            case 12: show(t, "\x1b[H\x1b[2J", 7); break;
            case 16: up = 1; break;
            case 14: up = -1; break;
            default:
                if (c >= 32) {
                    char ch = (char)c;
                    ash_i_putc(b, 0);
                    if (b->err) break;
                    memmove(b->p + at + 1, b->p + at, b->n - 1 - at);
                    b->p[at++] = ch;
                    if (t->at < t->n || c >= 0xc0) continue; /* more of it is coming */
                }
                break;
        }
        if (up && h - up >= 0 && h - up <= t->hist_n) {
            if (h == t->hist_n) take(&mine, ash_i_str(b));
            h -= up;
            take(b, h == t->hist_n ? ash_i_str(&mine) : t->hist[h]);
            at = b->n;
        }
        if (r == 2) draw(t, prompt, b, at);
    }
    raw(t, 0);
    show(t, "\r\n", 2);
    ash_i_bfree(&mine);
    return b->err ? 0 : r;
}

static void remember(term *t, const char *s, size_t n) {
    while (n && (s[n - 1] == '\n' || s[n - 1] == ' ')) n--;
    if (!n || (t->hist_n && strlen(t->hist[t->hist_n - 1]) == n && !memcmp(t->hist[t->hist_n - 1], s, n))) return;
    if (!t->hist && !(t->hist = (char **)ash_i_zalloc(HIST_MAX * sizeof *t->hist))) return;
    if (t->hist_n == HIST_MAX) {
        ash_i_free(t->hist[0]);
        memmove(t->hist, t->hist + 1, (HIST_MAX - 1) * sizeof *t->hist);
        t->hist_n--;
    }
    if ((t->hist[t->hist_n] = ash_i_dup(s, n)) != NULL) t->hist_n++;
}

static int from_terminal(ash_shell *sh, void *ctx, ash_buf *b, int more) {
    term *t = (term *)ctx;
    ash_buf p = {0}, l = {0};
    const char *ps = ash_i_get(sh, more ? "PS2" : "PS1");
    int r;
    A_SET(&sh->fam->sig, 0);
    if (more) {
        ash_i_puts(&p, ps ? ps : "> ");
    } else if (ps) {
        ash_i_puts(&p, ps);
    } else {
        const char *home = ash_i_get(sh, "HOME");
        const size_t n = home ? strlen(home) : 0;
        if (n > 1 && !strncmp(sh->cwd, home, n) && (!sh->cwd[n] || sh->cwd[n] == '/')) ash_i_fmt(&p, "~%s", sh->cwd + n);
        else ash_i_puts(&p, sh->cwd);
        ash_i_puts(&p, sh->status ? " ! " : " $ ");
    }
    r = edit(t, ash_i_str(&p), &l);
    if (r == 0 && !more) show(t, "exit\n", 5);
    if (r > 0) {
        remember(t, ash_i_str(&l), l.n);
        ash_i_putc(&l, '\n');
        ash_i_put(b, ash_i_str(&l), l.n);
    }
    ash_i_bfree(&p);
    ash_i_bfree(&l);
    return r;
}

/* the history of earlier sessions, when $HISTFILE names a file */
static void history_file(term *t, int save) {
    ash_shell *sh = t->sh;
    const char *path = ash_i_get(sh, "HISTFILE");
    ash_file *f;
    int i;
    if (!path || !*path || ash_i_open(sh, path, save ? HOW_WRITE | HOW_CREATE | HOW_TRUNC : HOW_READ, 0600, &f)) return;
    if (save) {
        ash_buf b = {0};
        for (i = 0; i < t->hist_n; i++) ash_i_fmt(&b, "%s\n", t->hist[i]);
        if (!b.err && b.n) (void)ash_i_write(sh, f, b.p, b.n);
        ash_i_bfree(&b);
    } else {
        ash_buf b = {0};
        while (ash_i_read_to(sh, f, '\n', 0, 0, 1, &b) == 1) {
            remember(t, ash_i_str(&b), b.n);
            b.n = 0;
        }
        ash_i_bfree(&b);
    }
    ash_i_file_unref(f);
}

/* ------------------------------------------------------------------ --bench */

typedef struct trial {
    const char *name, *text, *unit;
    double count; /* what one run does */
} trial;
static double run_trial(ash_shell *sh, const trial *t, int *bad) { /* the best of three */
    double best = 0;
    int i;
    for (i = 0; i < 3 && !*bad; i++) {
        const int64_t t0 = ash_i_mono();
        const int r = ash_eval(sh, t->text, ASH_NTS);
        const double s = (double)(ash_i_mono() - t0) / 1e9;
        if (r) *bad = 1;
        if (s > 0 && t->count / s > best) best = t->count / s;
    }
    return best;
}
static int bench(int json) {
    static const trial T[] = {
        {"commands", "i=0; while [ $i -lt 100000 ]; do i=$((i+1)); done", "commands/s", 200000},
        {"subshells", "for ((i=0;i<10000;i++)); do (:); done", "subshells/s", 10000},
        {"substitutions", "for ((i=0;i<10000;i++)); do x=$(echo a); done", "substitutions/s", 10000},
        {"pipelines", "for ((i=0;i<2000;i++)); do echo a | cat | cat; done", "pipelines/s", 2000},
        {"pipe", "yes 0123456789abcdef0123456789abcdef | head -c 268435456 | cat | wc -c", "MB/s", 268.435456},
        {"filter", "seq 1 1000000 | grep 7 | sort -rn | uniq | wc -l", "lines/s", 1000000},
    };
    /* the gate: 1,000 files, four stages */
    static const trial TREE = {"tree", "find . -name '*.c' | grep -v test | sort | wc -l", "us", 1};
    enum { GATE_US = 15000 };
    int64_t us;
    ash_shell *sh;
    ash_io io;
    ash_mem m;
    size_t i;
    int bad = 0;
    ash_buf b = {0};
    memset(&m, 0, sizeof m);
    memset(&io, 0, sizeof io);
    ash_io_memory(&io, &m);
    if (ash_open(&sh, NULL) || ash_set_io(sh, &io)) return 1;
    if (json) ash_i_fmt(&b, "{\"schema\":\"%s\",\"version\":\"%s\",\"bench\":{", ASH_SCHEMA, ASH_VERSION);
    for (i = 0; i < COUNT(T); i++) {
        const double v = run_trial(sh, &T[i], &bad);
        ash_i_fmt(&b, json ? "%s\"%s\":{\"value\":%l,\"unit\":\"%s\"}" : "%s%s: %l %s\n", json && i ? "," : "", T[i].name, (int64_t)v, T[i].unit);
        m.out_n = m.err_n = 0;
    }
    bad |= ash_eval(sh, "d=$(mktemp -d) && [ -d \"$d\" ] && cd \"$d\" && mkdir d{1..20} && touch d{1..20}/{f,test}{1..25}.c", ASH_NTS) != 0;
    us = (int64_t)(1e6 / (run_trial(sh, &TREE, &bad) + 1e-9));
    if (ash_get_var(sh, "d") && *ash_get_var(sh, "d")) bad |= ash_eval(sh, "cd / && rm -r \"$d\"", ASH_NTS) != 0;
    ash_i_fmt(&b, json ? ",\"%s\":{\"value\":%l,\"unit\":\"%s\"}},\"tree_max_us\":%d,\"gates_met\":%s}\n" : "%s: %l %s (at most %d)\n%s\n", TREE.name, us, TREE.unit, GATE_US,
              json ? (us <= GATE_US ? "true" : "false") : us <= GATE_US ? "all gates met" : "gate missed");
    ash_set_io(sh, NULL);
    if (sh->fd[1] && b.p) (void)ash_i_write(sh, sh->fd[1], b.p, b.n);
    ash_i_bfree(&b);
    ash_mem_free(&m);
    ash_close(sh);
    return bad;
}

/* ------------------------------------------------------------------ main */

static void say(int fd, const char *s, size_t n) {
    ash_file f;
    memset(&f, 0, sizeof f);
    f.seek = 1; /* as a file: written at once, there is nothing yet that could be stopped */
    if (!ash_i_std(fd, &f.os)) (void)ash_i_os_write(NULL, &f, s, n);
}
static int selftest(void) {
    static char report[16384];
    const int bad = ash_selftest(report, sizeof report);
    say(1, report, strlen(report));
    return bad != 0;
}

static int run(int argc, char **argv) {
    ash_opts o;
    ash_shell *sh;
    term t;
    const char *allow[65];
    char self[] = "acuens-sh", *none[2], *name, *p;
    char saved[128];
    int i, n = 0, st, own;
    size_t k;
    if (argc < 1 || !argv || !argv[0]) argc = 1, argv = none, none[0] = self, none[1] = NULL; /* exec can do that */
    for (p = name = argv[0]; *p; p++)
        if (*p == '/' || *p == '\\') name = p + 1;
    k = strlen(name);
    if (k > 4 && !strcmp(name + k - 4, ".exe")) name[k - 4] = 0;
    ash_opts_init(&o);
    o.arg0 = name;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1] == '-' && argv[i][2]; i++) {
        const char *a = argv[i] + 2;
        if (!strcmp(a, "version")) {
            static const char V[] = "acuens-sh " ASH_VERSION "\n";
            say(1, V, sizeof V - 1);
            return 0;
        }
        if (!strcmp(a, "help")) {
            say(1, USAGE, sizeof USAGE - 1);
            return 0;
        }
        if (!strcmp(a, "selftest")) return selftest();
        if (!strcmp(a, "bench")) return bench(argc > i + 1 && !strcmp(argv[i + 1], "--json"));
        if (!strcmp(a, "restricted")) {
            o.flags |= ASH_RESTRICTED;
        } else if (!strncmp(a, "allow=", 6)) {
            for (p = argv[i] + 8; p && n < 64;) {
                char *c = strchr(p, ',');
                if (c) *c++ = 0;
                if (*p) allow[n++] = p;
                p = c;
            }
        } else if (!strncmp(a, "max-steps=", 10)) {
            if (!ash_i_size(a + 10, &o.max_steps)) return say(2, "acuens-sh: --max-steps: not a number\n", 37), 2;
        } else if (strcmp(a, "norc") && strcmp(a, "noprofile") && strcmp(a, "login") && strcmp(a, "posix")) {
            static const char M[] = "acuens-sh: no such option, see --help: ";
            say(2, M, sizeof M - 1);
            say(2, argv[i], strlen(argv[i]));
            say(2, "\n", 1);
            return 2;
        }
    }
    allow[n] = NULL;
    o.allow = allow;
    if (ash_open(&sh, &o)) return say(2, "acuens-sh: out of memory\n", 25), 2;
    sh->fam->owner = 1;
    memset(&t, 0, sizeof t);
    t.sh = sh;
    sh->fam->reader = from_terminal, sh->fam->reader_ctx = &t;
    g_shell = sh;
    catch_signals();
    ash_i_block_pipe_signal(saved, 1);
    if (sh->fd[0] && sh->fd[0]->tty) history_file(&t, 0);
    argv[--i] = argv[0];
    ash_i_sh(sh, argc - i, argv + i);
    if (sh->interactive) history_file(&t, 1);
    st = sh->stop && !sh->status ? 2 : A_GET(&sh->fam->limit) ? 124 : ash_i_finish(sh, 1);
    own = !sh->fam->running && !A_GET(&sh->fam->threads);
    for (i = 0; i < t.hist_n; i++) ash_i_free(t.hist[i]);
    ash_i_free(t.hist);
#if !ASH_WIN
    i = ash_i_signo(sh->fam->ended_by);
    if (i && st == 128 + i) { /* whoever started us sees what ended us */
        sigset_t s;
        signal(i, SIG_DFL);
        sigemptyset(&s);
        sigprocmask(SIG_SETMASK, &s, NULL);
        raise(i);
    }
#endif
    if (own) {
        g_shell = NULL;
        ash_close(sh);
        return st & 255;
    }
    ash_i_let_go(sh->fam); /* programs in the background go on */
#if ASH_WIN
    ExitProcess((UINT)(st & 255));
#else
    _exit(st & 255);
#endif
}

#if ASH_WIN
/* the command line as the C library splits it, in UTF-8 */
static char **split_line(int *argc) {
    const wchar_t *w = GetCommandLineW();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = (char *)malloc((size_t)n + 1), *o, *p;
    char **v = (char **)malloc(((size_t)n / 2 + 3) * sizeof *v);
    int q = 0, c = 0;
    if (!s || !v || !WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL)) {
        free(s);
        free(v);
        return NULL;
    }
    o = p = s;
    v[c++] = o;
    for (; *p && (q || (*p != ' ' && *p != '\t')); p++) { /* the program's name: no backslashes */
        if (*p == '"') q = !q;
        else *o++ = *p;
    }
    if (*p) p++;
    *o++ = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        v[c++] = o;
        for (q = 0; *p && (q || (*p != ' ' && *p != '\t'));) {
            size_t k = 0;
            while (p[k] == '\\') k++;
            if (p[k] == '"') {
                size_t i;
                for (i = 0; i < k / 2; i++) *o++ = '\\';
                p += k;
                if (k & 1) *o++ = *p++;
                else if (q && p[1] == '"') *o++ = '"', p += 2;
                else q = !q, p++;
            } else if (k) {
                memmove(o, p, k);
                o += k, p += k;
            } else {
                *o++ = *p++;
            }
        }
        if (*p) p++;
        *o++ = 0;
    }
    v[c] = NULL;
    *argc = c;
    return v;
}
#endif

int main(int argc, char **argv) {
#if ASH_WIN
    int st;
    char **v = split_line(&argc);
    (void)argv;
    if (!v) return 2;
    st = run(argc, v);
    free(v[0]);
    free(v);
    return st;
#else
    return run(argc, argv);
#endif
}
