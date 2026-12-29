/* ash_cli.c - the program: arguments, signals, the terminal. What it does with a line of it is in ash_edit.c. */
#include "ash_internal.h"

#include <stdlib.h>

#if ASH_WIN
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
/* What MinGW's start-up code calls to patch references to the data of a DLL, with 4 KB behind it. There
 * are none here, and cannot be: build.sh links with --disable-auto-import, which makes one an error. */
void _pei386_runtime_relocator(void);
void _pei386_runtime_relocator(void) {}
#define NAP(ms) Sleep(ms)
#else
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#define NAP(ms) (void)poll(NULL, 0, ms)
#endif

ASH_TABLE(char) USAGE[] =
    "acuens-sh " ASH_VERSION " - a POSIX shell with its tools built in\n"
    "\n"
    "  acuens-sh [OPTION]... -c COMMAND [NAME [ARGUMENT]...]\n"
    "  acuens-sh [OPTION]... SCRIPT [ARGUMENT]...\n"
    "  acuens-sh [OPTION]... < SCRIPT\n"
    "  acuens-sh                          commands from the terminal\n"
    "  acuens-sh --bench [--json] | --selftest | --version | --help\n"
    "\n"
    "  -e -u -x -f -C -n, -o pipefail     as `set` has them\n"
    "  -l, --login                        etc/profile of a portable root and ~/.profile first\n"
    "  -i                                 ~/.ashrc first, as when there is a terminal\n"
    "  --noprofile, --norc                without these\n"
    "  --restricted                       no files written, only built-in commands\n"
    "  --allow=NAME[,NAME]...             programs that may run in a restricted shell\n"
    "  --max-steps=N                      end after that many commands and blocks of data\n"
    "  --exec-json                        what it did as one line of JSON, with\n"
    "    --max-output=BYTES               that much of stdout and of stderr (1M, at most 16M)\n"
    "    --timeout=MS                     and an end after so many milliseconds\n"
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

/* What the editor asks of it. Between two lines it is always as it was before: a program finds the modes it
 * expects. Only as much is read as belongs to the line, the rest is there for whatever that line starts. */
typedef struct term {
    ash_shell *sh;
    ash_file *out; /* standard error, or else output, when that is one */
    int told; /* fam->sigs when the last ^C was made a key: it is told once */
    int cut;  /* a signal came while a job had it: it counts like ^C */
    int known; /* how it was: that is what it gets back, at the end in any case */
#if ASH_WIN
    ash_buf in; /* keys read and not yet asked for */
    size_t at;
    WCHAR high; /* the first half of a character */
    DWORD mode[3]; /* 0: no console, or one that does not tell */
    UINT cp[2];
#else
    struct termios mode;
#endif
} term;

static void term_show(void *ctx, const char *s, size_t n) {
    term *const t = (term *)ctx;
    if (t->out) (void)ash_i_write(t->sh, t->out, s, n);
}
/* A signal as a key: 3, its trap runs then, or KEY_END; KEY_NONE. TERM does not wait for the end of the line; others that have a
 * trap do, as in Bash, but not (any) while there is no line yet. */
static int heard(const term *t, int any) {
    const int sig = A_GET(&t->sh->fam->sig);
    return sig == T_HUP ? KEY_END : sig == T_INT || (sig && t->sh->trap[sig] && (any || sig == T_TERM)) ? 3 : ASH_WIN && sig == T_TERM ? KEY_END : KEY_NONE;
}
/* It is the editor's while it reads a line and nobody else's: neither takes for the terminal as it was what the other has
 * made of it for a while. A `read` of a job may have it for long: it is asked to give it back when there is a signal. */
static void take(term *t) {
    ash_fam *const fam = t->sh->fam;
    t->cut = 0;
    while (A_SWAP(&fam->tty_taken, 1)) {
        t->cut = heard(t, 1) != KEY_NONE;
        A_SET(&fam->tty_please, t->cut);
        NAP(5);
    }
    A_SET(&fam->tty_please, 0);
}
static int other_key(term *t) { /* a signal, or what a `read` did not want of a line; KEY_NONE */
    ash_file *const f = t->sh->fd[0];
    char c;
    const int now = A_GET(&t->sh->fam->sigs);
    int any = heard(t, t->cut);
    if (any == KEY_END || (any == 3 && t->told != now)) return t->told = now, any;
    any = 0;
    if (f) { /* a job may read here, too */
        ash_i_lock(&f->m);
        any = f->kind == F_OS && f->tty && f->mem.n > f->at;
        ash_i_unlock(&f->m);
    }
    return any && ash_i_read(t->sh, f, &c, 1) == 1 ? (uint8_t)c : KEY_NONE;
}
#if ASH_WIN
static HANDLE std(int i) { return GetStdHandle(STD_INPUT_HANDLE - (DWORD)i); }
static void restore(term *t) {
    int i;
    if (!t->known) return;
    for (i = 0; i < 3; i++)
        if (t->mode[i]) SetConsoleMode(std(i), t->mode[i]);
    SetConsoleCP(t->cp[0]);
    SetConsoleOutputCP(t->cp[1]);
}
static int term_raw(void *ctx, int on) {
    term *const t = (term *)ctx;
    int i, ok;
    if (on == 2) {
        for (i = 3; i--;) t->known = GetConsoleMode(std(i), &t->mode[i]);
        if (!t->known) return -1;
        t->cp[0] = GetConsoleCP(), t->cp[1] = GetConsoleOutputCP();
        SetConsoleCP(CP_UTF8);
        SetConsoleOutputCP(CP_UTF8);
        SetConsoleCtrlHandler(NULL, FALSE); /* whoever started this may have turned Ctrl+C off, for programs from here as well */
    }
    for (i = 1; i < 3 && on; i++) /* each time: a program may have left it another way */
        if (t->mode[i] && !SetConsoleMode(std(i), t->mode[i] | ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) return -1;
    if (on == 2) return 0;
    if (!t->out || !t->known) return -1;
    if (on) take(t);
    ok = SetConsoleMode(std(0), on ? ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS | (t->mode[0] & ENABLE_QUICK_EDIT_MODE) : t->mode[0]);
    if (!on || !ok) A_SET(&t->sh->fam->tty_taken, 0);
    return !ok;
}
static void term_size(void *ctx, int *cols, int *rows) {
    const term *const t = (const term *)ctx;
    CONSOLE_SCREEN_BUFFER_INFO i;
    if (!t->out || !GetConsoleScreenBufferInfo((HANDLE)t->out->os, &i)) return;
    *cols = i.dwSize.X, *rows = i.srWindow.Bottom - i.srWindow.Top + 1;
}
static int more_keys(term *t) { /* up to the end of a line; 1: there were some, 0: it has another size, -1: it is gone */
    INPUT_RECORD r[128];
    DWORD n, i;
    int size = 0, end = 0;
    if (!PeekConsoleInputW(std(0), r, COUNT(r), &n)) return -1;
    t->at = 0;
    ash_i_bfree(&t->in);
    for (i = 0; i < n && !end; i++) {
        const KEY_EVENT_RECORD *const k = &r[i].Event.KeyEvent;
        WCHAR c;
        int times;
        if (r[i].EventType == WINDOW_BUFFER_SIZE_EVENT) size = 1;
        if (!(c = (WCHAR)ash_i_typed(r + i))) continue;
        end = c == '\r';
        if (c >= 0xd800 && c < 0xdc00) {
            t->high = c;
            continue;
        }
        for (times = k->bKeyDown ? MIN(MAX(k->wRepeatCount, 1), 40) : 1; times--;)
            ash_i_put_char(&t->in, c >= 0xdc00 && c < 0xe000 ? t->high ? 0x10000 + ((uint32_t)(t->high - 0xd800) << 10) + (uint32_t)(c - 0xdc00) : 0xfffd : c);
        t->high = 0;
        if (t->in.n > 512) {
            i++;
            break;
        }
    }
    if (i) ReadConsoleInputW(std(0), r, i, &n);
    return t->in.n || !size;
}
static int term_key(void *ctx, int ms) {
    term *const t = (term *)ctx;
    int c;
    while ((c = other_key(t)) == KEY_NONE && t->at == t->in.n) {
        const int wait = ms < 0 || ms > 200 ? 200 : ms;
        const DWORD r = WaitForSingleObject(std(0), (DWORD)wait);
        if (r == WAIT_FAILED) return KEY_END;
        if (r == WAIT_OBJECT_0) {
            if ((c = more_keys(t)) < 1) return c < 0 ? KEY_END : KEY_NONE;
        } else if (ms >= 0 && (ms -= wait) <= 0) {
            return KEY_NONE;
        }
    }
    return c != KEY_NONE ? c : (uint8_t)t->in.p[t->at++];
}
#else
static volatile sig_atomic_t g_resized;
static void on_size(int n) {
    (void)n;
    g_resized = 1;
}
static int set_mode(const struct termios *m) {
    int e;
    while ((e = tcsetattr(0, TCSADRAIN, m)) != 0 && errno == EINTR) {
    }
    return e;
}
static void restore(term *t) {
    if (t->known) (void)set_mode(&t->mode);
}
static int term_raw(void *ctx, int on) {
    term *const t = (term *)ctx;
    struct termios m;
    int e;
    if (on == 2) {
        struct sigaction a;
        memset(&a, 0, sizeof a);
        a.sa_handler = on_size;
        sigemptyset(&a.sa_mask);
        sigaction(SIGWINCH, &a, NULL);
        return t->known = !tcgetattr(0, &t->mode), t->known - 1;
    }
    if (!t->out || !t->known) return -1;
    if (on) take(t);
    if (on && !tcgetattr(0, &m) && t->sh->status <= 128) t->mode = m; /* `stty` counts; what a program left behind that was killed does not */
    m = t->mode;
    if (on) {
        m.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG | IEXTEN);
        m.c_iflag &= ~(tcflag_t)(IXON | ICRNL | INLCR | IGNCR | ISTRIP | BRKINT);
        m.c_oflag |= OPOST | ONLCR;
        m.c_cc[VMIN] = 1, m.c_cc[VTIME] = 0;
    }
    e = set_mode(&m);
    if (!on || e) A_SET(&t->sh->fam->tty_taken, 0);
    return e;
}
static void term_size(void *ctx, int *cols, int *rows) {
    const term *const t = (const term *)ctx;
    struct winsize w;
    if (t->out && !ioctl((int)t->out->os, TIOCGWINSZ, &w) && w.ws_col) *cols = w.ws_col, *rows = w.ws_row;
}
static int term_key(void *ctx, int ms) {
    term *const t = (term *)ctx;
    int c;
    while ((c = other_key(t)) == KEY_NONE) {
        struct pollfd p;
        uint8_t b;
        ptrdiff_t n;
        if (g_resized) return g_resized = 0, KEY_NONE;
        p.fd = 0, p.events = POLLIN, p.revents = 0;
        c = poll(&p, 1, ms < 0 ? 250 : ms); /* a signal just before it is seen then */
        if (!c && ms >= 0) return KEY_NONE;
        if (c <= 0) {
            if (c < 0 && errno != EINTR) return KEY_END;
            continue;
        }
        n = read(0, &b, 1);
        if (n == 1) return b;
        if (!n || (errno != EINTR && errno != EAGAIN)) return KEY_END;
    }
    return c;
}
#endif
static ash_edit *term_new(term *t, ash_shell *sh) {
    ash_term e;
    int i;
    memset(t, 0, sizeof *t);
    t->sh = sh;
    for (i = 2; i && !t->out; i--)
        if (sh->fd[i] && IS_TTY(sh->fd[i])) ash_i_file_ref(t->out = sh->fd[i]);
    e.ctx = t, e.key = term_key, e.show = term_show, e.size = term_size, e.raw = term_raw;
    return ash_i_edit_new(sh, &e);
}

/* ------------------------------------------------------------------ --bench */

/* the best of three. count: what one run does; 0: how long it takes is the answer */
static int64_t run_trial(ash_shell *sh, const char *text, double count, int *bad) {
    int64_t best = INT64_MAX;
    int i;
    for (i = 0; i < 3 && !*bad; i++) {
        const int64_t t0 = ash_i_mono();
        int64_t t;
        *bad = ash_eval(sh, text, ASH_NTS) != 0;
        t = ash_i_mono() - t0 + 1; /* never 0 */
        best = MIN(best, t);
    }
    return count ? (int64_t)(count * 1e9 / (double)best) : best / 1000;
}
static int bench(int json) {
    ASH_TABLE(char) T[] = /* name, script, unit */
        "commands\0" "i=0;while [ $i -lt 100000 ];do i=$((i+1));done\0" "commands/s\0"
        "subshells\0" "for ((i=0;i<10000;i++));do (:);done\0" "subshells/s\0"
        "substitutions\0" "for ((i=0;i<10000;i++));do x=$(echo a);done\0" "substitutions/s\0"
        "pipelines\0" "for ((i=0;i<2000;i++));do echo a|cat|cat;done\0" "pipelines/s\0"
        "pipe\0" "yes 0123456789abcdef0123456789abcdef|head -c 268435456|cat|wc -c\0" "MB/s\0"
        "filter\0" "seq 1000000|grep 7|sort -rn|uniq|wc -l\0" "lines/s\0"
        /* from here on in a directory with 1,000 files in 20 others. The first is the gate */
        "tree\0" "find . -name '*.c'|grep -v test|sort|wc -l\0" "us\0"
        "rg\0" "rg -n 'int [a-z]+_9[0-9]*' d*\0" "us\0"
        "jq\0" "jq -c 'select(.n%7==0)|{id,name:.user.name}' j\0" "us\0"
        "awk\0" "awk '{n[$1]+=$2;c[$1]++}END{for(k in n)print k,n[k]/c[k]}' a\0" "us\0"
        "tar\0" "tar czf t d1 d2&&mkdir x&&tar xzf t -C x&&rm -r x\0" "us\0";
    ASH_TABLE(double) N[] = {200000, 10000, 10000, 2000, 268.435456, 1000000}; /* of those before the gate */
    enum { TREE = COUNT(N), GATE_US = 15000 };
    const char *name = T, *text, *unit;
    int64_t us = 0;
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
    for (i = 0; *name; name = unit + strlen(unit) + 1, i++) {
        int64_t v;
        text = name + strlen(name) + 1, unit = text + strlen(text) + 1;
        if (i == TREE)
            bad |= ash_eval(sh, "d=$(mktemp -d)&&[ -d \"$d\" ]&&cd \"$d\"&&mkdir d{1..20}&&for i in {1..20};do for j in {1..25};do s=\"int f_$i$j(void) {\n    return $i * $j;\n}\n\";"
                            "printf \"$s$s$s$s\" >d$i/f$j.c;printf \"$s\" >d$i/test$j.c;done;done;"
                            "seq 10000|sed 's/.*/{\"id\":&,\"n\":&,\"user\":{\"name\":\"user &\",\"tags\":[\"a\",\"b\"]},\"ok\":true}/' >j;seq 100000|sed 's/.*\\(.\\)$/key\\1 &/' >a", ASH_NTS) != 0;
        v = run_trial(sh, text, i < TREE ? N[i] : 0, &bad);
        if (i == TREE) us = v;
        ash_i_fmt(&b, json ? "%s\"%s\":{\"value\":%l,\"unit\":\"%s\"}" : "%s%s: %l %s", json && i ? "," : "", name, v, unit);
        if (!json) ash_i_fmt(&b, i == TREE ? " (at most %d)\n" : "\n", GATE_US);
        m.out_n = m.err_n = 0;
    }
    if (ash_get_var(sh, "d") && *ash_get_var(sh, "d")) bad |= ash_eval(sh, "cd /&&rm -r \"$d\"", ASH_NTS) != 0;
    if (json) ash_i_fmt(&b, "},\"tree_max_us\":%d,\"gates_met\":%s}\n", GATE_US, us <= GATE_US ? "true" : "false");
    else ash_i_puts(&b, us <= GATE_US ? "all gates met\n" : "gate missed\n");
    ash_set_io(sh, NULL);
    if (sh->fd[1] && b.p) (void)ash_i_write(sh, sh->fd[1], b.p, b.n);
    ash_i_bfree(&b);
    ash_mem_free(&m);
    ash_close(sh);
    return bad;
}

/* ------------------------------------------------------------------ main */

static int say(int fd, const char *s, size_t n) { /* 0 or E_* */
    ash_file f;
    memset(&f, 0, sizeof f);
    f.seek = 1; /* as a file: written at once, there is nothing yet that could be stopped */
    return ash_i_std(fd, &f.os) ? E_BADF : ash_i_os_write(NULL, &f, s, n);
}
static void put_json(void *ctx, const char *s, size_t n) {
    int *const bad = (int *)ctx;
    if (!*bad) *bad = say(1, s, n) != 0;
}
static int selftest(void) {
    static char report[16384];
    const int bad = ash_selftest(report, sizeof report);
    say(1, report, strlen(report));
    return bad != 0;
}

static int complain(const char *s, const char *more) {
    say(2, "acuens-sh: ", 11);
    say(2, s, strlen(s));
    say(2, more, strlen(more));
    say(2, "\n", 1);
    return 2;
}
static int run(int argc, char **argv) {
    ash_opts o;
    ash_shell *sh;
    term t;
    ash_edit *edit = NULL;
    ash_exec *x = NULL;
    uint64_t most = ASH_EXEC_OUTPUT, ms = 0;
    const char *allow[65];
    char self[] = "acuens-sh", *none[2], *name, *p;
    char saved[128];
    int i, n = 0, st, own, json = 0, how = START_HERE;
    size_t k;
    if (argc < 1 || !argv || !argv[0]) argc = 1, argv = none, none[0] = self, none[1] = NULL; /* exec can do that */
    for (p = name = argv[0]; *p; p++)
        if (*p == '/' || *p == '\\') name = p + 1;
    k = strlen(name);
    if (k > 4 && !strcmp(name + k - 4, ".exe")) name[k - 4] = 0;
    if (*name == '-') name++, how |= START_LOGIN; /* as login and sshd say it */
    if (argc == 1) how |= START_BARE;
    ash_opts_init(&o);
    o.arg0 = name;
    for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1] == '-' && argv[i][2]; i++) {
        ASH_TABLE(char) OPT[] = "version\0help\0selftest\0bench\0restricted\0exec-json\0login\0norc\0noprofile\0posix\0allow=\0max-steps=\0max-output=\0timeout=\0";
        ASH_TABLE(char) V[] = "acuens-sh " ASH_VERSION "\n";
        char *const a = argv[i] + 2, *v = a + strcspn(a, "=");
        uint64_t *num = NULL;
        v += *v != 0;
        switch (ash_i_index(OPT, a, (size_t)(v - a))) {
            case 0: say(1, V, sizeof V - 1); return 0;
            case 1: say(1, USAGE, sizeof USAGE - 1); return 0;
            case 2: return selftest();
            case 3: return bench(argc > i + 1 && !strcmp(argv[i + 1], "--json"));
            case 4: o.flags |= ASH_RESTRICTED; break;
            case 5: json = 1; break;
            case 6: how |= START_LOGIN; break;
            case 7: how |= START_NORC; break;
            case 8: how |= START_NOPROFILE; break;
            case 9: break;
            case 10:
                for (p = v; p && n < 64;) {
                    char *c = strchr(p, ',');
                    if (c) *c++ = 0;
                    if (*p) allow[n++] = p;
                    p = c;
                }
                break;
            case 11: num = &o.max_steps; break;
            case 12: num = &most; break;
            case 13: num = &ms; break;
            default: return complain("no such option, see --help: ", a - 2);
        }
        if (num && !ash_i_size(v, num)) return v[-1] = 0, complain(a - 2, ": not a number");
    }
    allow[n] = NULL;
    o.allow = allow;
    if (ash_open(&sh, &o)) return complain("out of memory", "");
    sh->fam->owner = 1, sh->fam->start = how;
    if (json) x = ash_i_exec_new(sh, (size_t)MIN(most, ASH_EXEC_OUTPUT_MOST), (int64_t)MIN(ms, INT64_MAX));
    else if (sh->fd[0] && IS_TTY(sh->fd[0])) edit = term_new(&t, sh);
    if (json && !x) return ash_close(sh), complain("out of memory", "");
    g_shell = sh;
    catch_signals();
    ash_i_block_pipe_signal(saved, 1);
    argv[--i] = argv[0];
    ash_i_sh(sh, argc - i, argv + i);
    st = sh->stop && !sh->status ? 2 : A_GET(&sh->fam->limit) ? 124 : ash_i_finish(sh, 1);
    if (x) {
        i = 0;
        st = ash_i_exec_end(x, st, put_json, &i);
        if (i) st = 2;
    }
    own = !A_GET(&sh->fam->threads) && !sh->fam->running; /* in this order: a thread may be at the list */
    while (!own && A_SWAP(&sh->fam->tty_taken, 1)) { /* a `read -s` of a thread gives it back, in a trap as well, and no other gets it */
        A_SET(&sh->tok->why, 143); /* not ash_i_token_stop: programs go on */
        ash_i_unblock(sh->fam, sh->tok);
        NAP(1);
    }
    if (edit) { /* whatever was done to it last */
        restore(&t);
        if (own) ash_i_file_unref(t.out), ash_i_edit_free(edit);
#if ASH_WIN
        ash_i_bfree(&t.in);
#endif
    }
#if !ASH_WIN
    i = x ? 0 : ash_i_signo(sh->fam->ended_by);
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
        ash_i_exec_free(x);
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
    const WCHAR *w = GetCommandLineW();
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
