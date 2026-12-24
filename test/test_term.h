/*
 * test_term.h - part of test_sh.c: the line editor on a terminal that the test plays. What it writes is
 * drawn on a grid of cells, what it reads comes from a text, so that nothing depends on time.
 *
 * In a text of keys PAUSE says that nothing more is typed for now: the screen is compared with the next
 * one that is expected. SIZE is followed by two bytes, the columns and rows the terminal has from then on.
 */

#define PAUSE "\377"
#define SIZE "\376"
#define UP "\x1b[A"
#define DOWN "\x1b[B"
#define RIGHT "\x1b[C"
#define LEFT "\x1b[D"
#define HOME "\x1b[H"
#define TO_END "\x1b[F"
#define DEL "\x1b[3~"

enum { VT_COLS = 200, VT_ROWS = 60 };
typedef struct cell_t {
    uint32_t c; /* 0: blank; 1: the right half of the one before */
    char how;   /* the color as a letter */
} cell_t;
typedef struct vt {
    cell_t g[VT_ROWS][VT_COLS];
    uint8_t soft[VT_ROWS]; /* the next row goes on with it */
    int cols, rows, x, y, full, paste, raw, bad, draws;
    char how, part[8];
    int part_n;
    const char *in;
    size_t n, at;
    const char *const *want;
    int line;
    ash_shell *sh;
} vt;

static void vt_scroll(vt *t) {
    memmove(t->g[0], t->g[1], sizeof t->g[0] * (VT_ROWS - 1));
    memmove(t->soft, t->soft + 1, VT_ROWS - 1);
    memset(t->g[t->rows - 1], 0, sizeof t->g[0]);
    t->soft[t->rows - 1] = 0;
}
static void vt_down(vt *t) {
    if (t->y + 1 < t->rows) t->y++;
    else vt_scroll(t);
}
static void vt_put(vt *t, uint32_t c) {
    const int w = ash_i_width(c);
    if (!w) return;
    if (t->full || t->x + w > t->cols) t->soft[t->y] = 1, t->x = 0, vt_down(t), t->soft[t->y] = 0;
    t->full = 0;
    t->g[t->y][t->x].c = c, t->g[t->y][t->x].how = t->how;
    if (w > 1) t->g[t->y][t->x + 1].c = 1, t->g[t->y][t->x + 1].how = t->how;
    t->x += w;
    if (t->x >= t->cols) t->x = t->cols - 1, t->full = 1;
}
static void vt_sgr(vt *t, const char *s) {
    static const struct {
        const char *s;
        char how;
    } HOW[] = {{"", '.'}, {"0", '.'}, {"0;32", 'g'}, {"0;31", 'r'}, {"0;33", 'y'}, {"0;36", 'c'}, {"0;35", 'm'}, {"0;96", 'v'}, {"0;90", 'k'}, {"0;1;34", 'b'}, {"0;2", 'd'}, {"0;7", 'P'}, {"7", 'P'}, {"1;34", 'b'}, {"35", 'm'}, {"31", 'r'}, {"32", 'g'}, {"90", 'k'}, {"1;31m", 'r'}};
    size_t i;
    for (i = 0; i < COUNT(HOW); i++)
        if (!strcmp(HOW[i].s, s)) {
            t->how = HOW[i].how;
            return;
        }
    t->how = '?', t->bad++;
}
/* one whole character or sequence of n bytes; 0: more of it has to come */
static int vt_one(vt *t, const char *s, size_t n) {
    uint32_t c;
    int k, i;
    if (*s == 27) {
        char p[16];
        if (n < 3 || s[1] != '[') return n < 2 || s[1] == '[' ? 0 : (t->bad++, 2);
        for (i = 2; i < (int)n && (uint8_t)s[i] < 0x40; i++) {
        }
        if (i == (int)n) return 0;
        snprintf(p, sizeof p, "%.*s", i - 2, s + 2);
        k = MAX(atoi(p), 1);
        if (s[i] != 'm') t->full = 0;
        switch (s[i]) {
            case 'A': t->bad += k > t->y, t->y = MAX(t->y - k, 0); break; /* never above the screen */
            case 'C': t->bad += t->x + k >= t->cols, t->x = MIN(t->x + k, t->cols - 1); break;
            case 'H': t->x = t->y = 0; break;
            case 'K': memset(t->g[t->y] + t->x, 0, sizeof(cell_t) * (size_t)(t->cols - t->x)); break;
            case 'J':
                if (*p == '2') memset(t->g, 0, sizeof t->g);
                else if (*p == '3') break;
                else
                    for (memset(t->g[t->y] + t->x, 0, sizeof(cell_t) * (size_t)(t->cols - t->x)), k = t->y + 1; k < t->rows; k++) memset(t->g[k], 0, sizeof t->g[k]), t->soft[k] = 0;
                break;
            case 'm': vt_sgr(t, p); break;
            case 'h': case 'l':
                if (!strcmp(p, "?2004")) t->paste = s[i] == 'h';
                else if (!strcmp(p, "?25")) t->draws += s[i] == 'l';
                else t->bad++;
                break;
            default: t->bad++;
        }
        return i + 1;
    }
    if (*s == '\r') return t->x = t->full = 0, 1;
    if (*s == '\n') return t->full = 0, vt_down(t), 1;
    if ((uint8_t)*s < 32 || *s == 127) return t->bad++, 1;
    k = ash_i_utf8(s, n, &c);
    if (!k) return n < 4 && (uint8_t)*s >= 0xc2 ? 0 : (t->bad++, 1);
    t->bad += c >= 128 && c < 160;
    vt_put(t, c);
    return k;
}
static void vt_show(void *ctx, const char *s, size_t n) {
    vt *const t = (vt *)ctx;
    size_t i = 0;
    int k;
    while (i < n && (k = vt_one(t, s + i, n - i)) != 0) i += (size_t)k;
    t->bad += i < n; /* it writes whole ones */
}
static int vt_write(void *ctx, int fd, const void *p, size_t n) { /* what commands say: a terminal makes \r\n of \n */
    const char *s = (const char *)p;
    (void)fd;
    for (; n; n--, s++) {
        vt *const t = (vt *)ctx;
        int k;
        if (*s == '\n') vt_show(t, "\r\n", 2);
        else if (t->part_n < 8 && (t->part[t->part_n++] = *s, k = vt_one(t, t->part, (size_t)t->part_n)) != 0) t->part_n = 0;
    }
    return 0;
}
static void vt_size(void *ctx, int *cols, int *rows) { *cols = ((vt *)ctx)->cols, *rows = ((vt *)ctx)->rows; }
static int vt_raw(void *ctx, int on) { return ((vt *)ctx)->raw = on, 0; }
static void vt_resize(vt *t, int cols, int rows) { /* lines that were too long are laid out anew */
    static vt was;
    int y, x, cy = 0, cx = 0, last = 0, more = 0;
    was = *t;
    for (y = 0; y < was.rows; y++)
        for (x = 0; x < was.cols; x++)
            if (was.g[y][x].c || y <= was.y) last = y;
    memset(t->g, 0, sizeof t->g);
    memset(t->soft, 0, sizeof t->soft);
    t->cols = cols, t->rows = rows, t->x = t->y = t->full = 0;
    for (y = 0; y <= last; y++) {
        int end = was.cols;
        while (end && !was.g[y][end - 1].c && !(y == was.y && end - 1 <= was.x)) end--;
        for (x = 0; x < end; x++) {
            const cell_t *const q = &was.g[y][x];
            if (y == was.y && x == was.x) {
                if (t->full) t->soft[t->y] = 1, t->x = t->full = 0, vt_down(t);
                cy = t->y, cx = t->x, more = 1;
            }
            if (q->c == 1) continue;
            t->how = q->how;
            if (q->c || x < was.x || y != was.y) vt_put(t, q->c ? q->c : ' ');
        }
        if (!was.soft[y] && y < last) t->x = t->full = 0, vt_down(t);
    }
    if (more) t->y = cy, t->x = cx;
    t->full = 0, t->how = was.how;
}
/* the screen as text, | where the cursor is, or the colors of the row it is in */
static void vt_text(const vt *t, ash_buf *b, int colors) {
    int y, x;
    for (y = colors ? t->y : 0; y < (colors ? t->y + 1 : t->rows); y++) {
        for (x = 0; x < t->cols; x++) {
            const cell_t *const c = &t->g[y][x];
            if (!colors && y == t->y && x == t->x) ash_i_putc(b, '|');
            if (c->c == 1) continue;
            if (colors) ash_i_putc(b, c->c > 32 ? c->how : ' ');
            else ash_i_put_char(b, c->c ? c->c : ' ');
        }
        while (b->n && b->p[b->n - 1] == ' ') b->p[--b->n] = 0;
        ash_i_putc(b, '\n');
    }
    while (b->n && b->p[b->n - 1] == '\n') b->p[--b->n] = 0;
}
static void vt_compare(vt *t) {
    ash_buf b = {0};
    const char *const w = t->want && *t->want ? *t->want++ : "(nothing more)";
    if (!t->want) return;
    g_checks++;
    if (*w == '-') { /* what does not matter is not said */
        g_checks--;
        return;
    }
    vt_text(t, &b, *w == '@');
    if (strcmp(ash_i_str(&b), w + (*w == '@'))) {
        g_bad++;
        printf("FAIL %s:%d: the screen is\n%s\n  and not\n%s\n", g_part, t->line, ash_i_str(&b), w);
    }
    ash_i_bfree(&b);
}
static int vt_key(void *ctx, int ms) {
    vt *const t = (vt *)ctx;
    t->bad += !t->raw;
    while (t->at < t->n && (uint8_t)t->in[t->at] >= 0xfe) {
        if (ms >= 0) return KEY_NONE;
        if (t->in[t->at] == SIZE[0]) {
            vt_resize(t, (uint8_t)t->in[t->at + 1], (uint8_t)t->in[t->at + 2]);
            t->at += 3;
            return KEY_NONE;
        }
        t->at++;
        vt_compare(t);
    }
    return t->at < t->n ? (uint8_t)t->in[t->at++] : KEY_END;
}
/* An interactive shell: what is typed, and the screens at every PAUSE. Returns the exit status. want NULL: the
 * screens do not matter, one allocation fails (g_fail) and the shell has to go on. */
static int64_t g_fail = -1;
static int play(int line, const char *const *env, int cols, int rows, const char *keys, size_t n, const char *const *want) {
    static vt t;
    ash_opts o;
    ash_shell *sh;
    ash_io io;
    ash_term e;
    ash_edit *ed;
    int st;
    ash_opts_init(&o);
    o.env = env;
    ash_i_alloc_fail_at(g_fail);
    if ((st = ash_open(&sh, &o)) != 0) return ash_i_alloc_fail_at(-1), CHECK(g_fail >= 0 && st == ASH_ERR_NOMEM);
    memset(&t, 0, sizeof t);
    memset(&io, 0, sizeof io);
    t.cols = cols, t.rows = rows, t.how = '.', t.in = keys, t.n = n, t.want = want, t.line = line, t.sh = sh;
    e.ctx = io.ctx = &t, io.write = vt_write;
    e.key = vt_key, e.show = vt_show, e.size = vt_size, e.raw = vt_raw;
    st = ash_set_io(sh, &io);
    ed = st ? NULL : ash_i_edit_new(sh, &e);
    if (ed) {
        sh->interactive = 1, sh->shopts |= S_AUTOCD;
        st = ash_i_run_lines(sh, sh->fam->reader, sh->fam->reader_ctx);
        sh->interactive = 0;
    } else {
        CHECK(g_fail >= 0);
    }
    ash_i_alloc_fail_at(-1);
    if (!want) CHECK(!ash_set_io(sh, &io) && ash_eval(sh, "[ $(echo on) = on ]", ASH_NTS) == 0);
    else if (*t.want) g_bad++, printf("FAIL %s:%d: a screen was never there:\n%s\n", g_part, line, *t.want);
    if (t.bad) g_bad++, printf("FAIL %s:%d: %d times what no terminal should get\n", g_part, line, t.bad);
    CHECK(!t.raw && !t.paste);
    ash_i_edit_free(ed);
    ash_close(sh);
    return st;
}
#define PLAY(env, cols, rows, keys, ...) \
    do { \
        static const char *const want_[] = {__VA_ARGS__, NULL}; \
        play(__LINE__, env, cols, rows, keys, sizeof(keys) - 1, want_); \
    } while (0)

static void terminal(void) {
    static const char *const BARE[] = {"PATH=/none", "HOME=", "PS1=$ ", "HISTFILE=", "NO_COLOR=1", NULL};
    /* the line itself */
    PLAY(BARE, 20, 5, PAUSE "ab" PAUSE LEFT PAUSE "x" PAUSE "\x01" PAUSE DEL PAUSE "\x05" PAUSE "\x7f" PAUSE, "$ |", "$ ab|", "$ a|b", "$ ax|b", "$ |axb", "$ |xb", "$ xb|", "$ x|");
    PLAY(BARE, 20, 5, "echo hi" PAUSE "\r" PAUSE, "$ echo hi|", "$ echo hi\nhi\n$ |");
    PLAY(BARE, 30, 5, "one two  three" "\x17" PAUSE "\x17" PAUSE "\x19" PAUSE HOME "\x1b" "f" PAUSE "\x0b" PAUSE "\x19" PAUSE "\x1b" "b" PAUSE "\x15" PAUSE "\x05\x19" PAUSE, "$ one two  |", "$ one |", "$ one two  |", "$ one| two", "$ one|", "$ one two  |", "$ one |two", "$ |two", "$ two  one |");
    PLAY(BARE, 30, 5, "a.b-c" "\x1b\x7f" PAUSE "\x1b\x7f" PAUSE HOME "\x1b" "d" PAUSE "\x1b[1;5C" PAUSE "xy z\x1b[1;5D" PAUSE "\x02\x02" PAUSE "\x06" PAUSE "\x04" PAUSE, "$ a.b-|", "$ a.|", "$ |.", "$ .|", "$ .xy |z", "$ .x|y z", "$ .xy| z", "$ .xy|z");
    /* columns: two for a wide character, none for what is put on top of another */
    PLAY(BARE, 20, 5, "\xe4\xb8\xad\xe6\x96\x87" "a" PAUSE LEFT LEFT PAUSE "\x7f" PAUSE DEL PAUSE "e\xcc\x81o" PAUSE LEFT LEFT PAUSE DEL PAUSE, "$ \xe4\xb8\xad\xe6\x96\x87" "a|", "$ \xe4\xb8\xad|\xe6\x96\x87" "a", "$ |\xe6\x96\x87" "a", "$ |a", "$ eo|a",
         "$ |eoa", "$ |oa");
    /* rows: one that is full, the cursor behind it, a wide character that does not fit any more */
    PLAY(BARE, 10, 5, "12345678" PAUSE "9" PAUSE "\x7f\x7f" PAUSE HOME PAUSE "abcdefghijk" PAUSE "\x0b" PAUSE, "$ 12345678\n|", "$ 12345678\n9|", "$ 1234567|", "$ |1234567", "$ abcdefgh\nijk|1234567", "$ abcdefgh\nijk|");
    PLAY(BARE, 10, 5, "1234567\xe4\xb8\xad" PAUSE LEFT PAUSE "8" PAUSE LEFT PAUSE, "$ 1234567\n\xe4\xb8\xad|", "$ 1234567\n|\xe4\xb8\xad", "$ 12345678\n|\xe4\xb8\xad", "$ 1234567|8\n\xe4\xb8\xad");
    PLAY(BARE, 10, 3, "aaaaaaaabbbbbbbbbbccccccccccdddddddddde" PAUSE HOME PAUSE TO_END "\x15" PAUSE, "cccccccccc\ndddddddddd\ne|", "$ |aaaaaaaa\nbbbbbbbbbb\ncccccccccc", "$ |");
    /* another size while a line is there */
    PLAY(BARE, 20, 6, "echo 1; echo 0123456789abc" PAUSE SIZE "\x0a\x06" PAUSE SIZE "\x0d\x06" PAUSE SIZE "\x28\x06" PAUSE "\r" PAUSE, "$ echo 1; echo 01234\n56789abc|", "$ echo 1;\necho 01234\n56789abc|", "$ echo 1; ech\no 0123456789a\nbc|", "$ echo 1; echo 0123456789abc|",
         "$ echo 1; echo 0123456789abc\n1\n0123456789abc\n$ |");
    /* what cannot be shown as it is, nothing is lost of it */
    PLAY(BARE, 30, 5, "a\x1b[200~\t|\x01\x1b[31mb\x1b[201~c" PAUSE, "$ a     |[31mbc|");
    PLAY(BARE, 30, 5, "echo '\xf8\xc3" "x\xe2\x80\xae'" PAUSE, "$ echo '\xef\xbf\xbd\xef\xbf\xbdx\xef\xbf\xbd'|");
    /* a command of several lines, typed or pasted: nothing of it runs before its end */
    PLAY(BARE, 30, 9, "for i in 1 2; do\recho $i\rdone\r" PAUSE UP PAUSE UP UP PAUSE "x" DOWN DOWN PAUSE "\x03" PAUSE, "$ for i in 1 2; do\n> echo $i\n> done\n1\n2\n$ |", "$ for i in 1 2; do\n> echo $i\n> done\n1\n2\n$ for i in 1 2; do\n> echo $i\n> done|",
         "$ for i in 1 2; do\n> echo $i\n> done\n1\n2\n$ for |i in 1 2; do\n> echo $i\n> done", "-", "-");
    PLAY(BARE, 30, 9, "\x1b[200~echo a\r\necho b\recho c\n\x1b[201~" PAUSE "\r" PAUSE, "$ echo a\n> echo b\n> echo c|", "$ echo a\n> echo b\n> echo c\na\nb\nc\n$ |");
    PLAY(BARE, 30, 9, "echo a\x1b\recho b" PAUSE UP UP PAUSE LEFT DOWN PAUSE "\r" PAUSE, "$ echo a\n> echo b|", "$ echo a|\n> echo b", "$ echo a\n> echo |b", "$ echo a\n> echo b\na\nb\n$ |");
    PLAY(BARE, 30, 9, "echo 'a\rb'\r" PAUSE "(\r" PAUSE "\x04" PAUSE "\x03" PAUSE "echo $?\r" PAUSE, "$ echo 'a\n> b'\na\nb\n$ |", "$ echo 'a\n> b'\na\nb\n$ (\n> |", "$ echo 'a\n> b'\na\nb\n$ (\n> |", "$ echo 'a\n> b'\na\nb\n$ (\n> ^C\n$ |",
         "$ echo 'a\n> b'\na\nb\n$ (\n> ^C\n$ echo $?\n130\n$ |");
    /* the end: Ctrl+D in an empty line, no more input, `exit` */
    PLAY(BARE, 30, 9, "a\x04" PAUSE "\x7f\x04", "$ a|");
    CHECK(play(__LINE__, BARE, 30, 9, "exit 7\recho no\r", 15, (const char *const[]){NULL}) == 7);
    PLAY(BARE, 30, 9, "echo a\r\x0c" PAUSE "b\x0c" PAUSE "\x7f" "clear\r" PAUSE, "$ |", "$ b|", "$ |");
    PLAY(BARE, 30, 5, "printf abc\r" PAUSE, "$ printf abc\nabc%\n$ |");
    /* history: what is suggested, up and down, looking for one, what is not kept */
    PLAY(BARE, 40, 9, "echo one\recho two; : x\r echo hidden\recho two; : x\r\x0c" "ec" PAUSE RIGHT PAUSE "\x15" "echo" PAUSE "\x1b" "f" PAUSE "\x1b[1;3C" PAUSE "\x15" "echo o" PAUSE "\x05" PAUSE UP PAUSE "\x15" UP UP UP PAUSE DOWN DOWN PAUSE, "$ ec|ho two; : x", "$ echo two; : x|",
         "$ echo| two; : x", "$ echo two;| : x", "$ echo two; :| x", "$ echo o|ne", "$ echo one|", "$ echo two; : x|", "$ echo one|", "$ echo one|");
    PLAY(BARE, 60, 9, "echo Alpha beta\recho gamma\rls\r\x0c" "zz\x12" PAUSE "BETA al" PAUSE "\x7f\x7f\x7f\x7f\x7f\x7f\x7f" "echo" PAUSE "\x12" PAUSE "\x12" PAUSE DOWN PAUSE "\x07" PAUSE "\x12" "gam\t" PAUSE "\x15\x12" "q" PAUSE "\x1b" PAUSE "\x12" "alp\r" PAUSE,
         "(reverse-i-search) '': |", "(reverse-i-search) 'BETA al': echo Alpha beta|", "(reverse-i-search) 'echo': echo gamma|", "(reverse-i-search) 'echo': echo Alpha beta|", "(reverse-i-search) 'echo': echo Alpha beta|", "(reverse-i-search) 'echo': echo gamma|", "$ zz|", "$ echo gamma|",
         "(failed reverse-i-search) 'q': |", "$ |", "$ echo Alpha beta\nAlpha beta\n$ |");
}
/* what belongs to the user: files below HOME, the prompt, colors, completion, z */
static void at_home(void) {
    static char h[1100];
    static const char *const ENV_[] = {"PATH=/none", h, "PS1=$ ", NULL}, *const PLAIN[] = {"PATH=/none", h, "PS1=$ ", "NO_COLOR=1", "HISTSIZE=3", NULL}, *const WHERE[] = {"PATH=/none", h, "PS1=\\W$ ", "NO_COLOR=1", "HISTSIZE=3", NULL}, *const GIT[] = {"PATH=/none", h, "PS1=\\[\\e[1;34m\\]\\g\\[\\e[0m\\]> ", "RPROMPT=${ASH_LAST_STATUS}$ASH_GIT_BRANCH", NULL};
    ash_shell *sh;
    if (!CHECK(!ash_open(&sh, NULL))) return;
    snprintf(h, sizeof h, "HOME=%s/h", ash_get_var(sh, "PWD"));
    CHECK(!ash_eval(sh, "mkdir -p h g/.git g/a/b g/w \"t/some dir\" t/sub; cd t; : > alpha; : > \"al'pine\"; : > beta.txt; : > 'x y.c'; : > .hid; cd ..; echo 'ref: refs/heads/fix/$(x)`y`' > g/.git/HEAD", ASH_NTS));
    /* colors, as letters for the row with the cursor */
    PLAY(ENV_, 60, 9, "echo -n \"a $x\" '$x' ${y} | nope >f 2>&1 # no" PAUSE "\x15" "if true; then x=1 ls" PAUSE "\x15" "echo $(nope a) $((1+2)) b" PAUSE "\x15" "for i in a; do cat" PAUSE "\x15" "ech" PAUSE "o" PAUSE "\x15" "\"echo\" \\q" PAUSE "\x03",
         "@. gggg cc yy vvy yyyy vvvv m rrrr m. mmm. k kk", "@. mm ggggm mmmm ... gg", "@. gggg vvrrrr .m vvvvvvvv .", "@. mmm . mm .m mm ggg", "@. rrr", "@. gggg", "@. yyyyyy ..");
    /* completion: one, several, a menu that goes away without a trace */
    PLAY(PLAIN, 40, 9, "cd t\r\x0c" "unal\t" PAUSE "\x15" "cat be\t" PAUSE "\x15" "cat al\t" PAUSE "\t" PAUSE "\t" PAUSE "\t" PAUSE "\x1b" PAUSE "\t\t\r" PAUSE "\x15" "cat \"al'\t" PAUSE "\x15" "cat 'x\t" PAUSE "\x15" "cat x\t" PAUSE "\x15" "ls so\tx" PAUSE "\x15" "cat .h\t" PAUSE, "$ unalias |", "$ cat beta.txt |",
         "$ cat al|\nal'pine  alpha", "$ cat al\\'pine|\nal'pine  alpha", "$ cat alpha|\nal'pine  alpha", "$ cat al\\'pine|\nal'pine  alpha", "$ cat al|", "$ cat al\\'pine |", "$ cat \"al'pine\" |", "$ cat 'x y.c' |", "$ cat x\\ y.c |", "$ ls some\\ dir/x|", "$ cat .hid |");
    PLAY(PLAIN, 30, 5, "cd t\r\x0c" "cat \t" PAUSE "\t\t" PAUSE "x" PAUSE "\x15" "cd \t" PAUSE "\x03\x0c" "echo $HO\t" PAUSE "\x15" "echo ~/../t/b\t" PAUSE "\x15" "x=al\t" PAUSE "\x15" "./su\t" PAUSE "\x15\t" PAUSE, "$ cat |\nal'pine    some dir/\nalpha      sub/\nbeta.txt   x y.c",
         "$ cat alpha|\nal'pine    some dir/\nalpha      sub/\nbeta.txt   x y.c", "$ cat alphax|", "$ cd s|\nsome dir/  sub/", "$ echo $HO|\nHOME      HOSTTYPE", "$ echo ~/../t/beta.txt |", "$ x=al|\nal'pine  alpha", "$ ./sub/|", "$ |");
    PLAY(PLAIN, 30, 5, " true\r\x0c" "unal\t" PAUSE "\x15" "cat t/be\t" PAUSE, "$ unalias |", "$ cat t/beta.txt |"); /* what follows is not a blank of the line before */
    PLAY(PLAIN, 12, 5, "cd t\r\x0c" "cat \t" PAUSE "\x1b[Z" PAUSE UP PAUSE DOWN DOWN DOWN PAUSE "\x07" PAUSE, "$ cat |\nal'pine\nalpha\nbeta.txt\n1-3 / 6", "$ cat x\\ y.c\n|\nsub/\nx y.c\n5-6 / 6", "$ cat sub|\nsome dir/\nsub/\nx y.c\n4-6 / 6", "$ cat alpha|\nal'pine\nalpha\nbeta.txt\n1-3 / 6", "$ cat |");
    /* the prompt: nothing that comes from outside is run, the right one makes way; a worktree, a detached head */
    PLAY(GIT, 40, 6, "cd g/a/b\r\x0c" PAUSE "aaaaaaaaaa" PAUSE "aaaaa" PAUSE "\x03\x0c" PAUSE PAUSE "echo 'gitdir: ../.git/worktrees/w' >../../w/.git; mkdir -p ../../.git/worktrees/w; echo 0123456789abcdef0123456789abcdef01234567 >../../.git/worktrees/w/HEAD\rcd ../../w\r\x0c" PAUSE,
         "fix/$(x)`y`> |               fix/$(x)`y`", "fix/$(x)`y`> aaaaaaaaaa|     fix/$(x)`y`", "fix/$(x)`y`> aaaaaaaaaaaaaaa|", "fix/$(x)`y`> |            130fix/$(x)`y`", "@bbbbbbbbbbb.             ..............", "01234567> |                     01234567");
    /* where one goes is remembered, damage is not */
    PLAY(WHERE, 60, 9, "cd t\rcd sub\rcd ../some\\ dir\rcd ../sub\rcd ../../g\r\x0c" "z SUB T\r" PAUSE "z DIR\r" PAUSE "\x0c" "z nowhere\r" PAUSE "echo garbage >$HOME/.local/share/acuens/z.tsv; printf '1\\t2\\t' >>$HOME/.local/share/acuens/z.tsv\r\x0c" "z; z dir; ../sub\r\x0c" "z -l SUB | wc -l\rz -c\rz dir | wc -l\r" PAUSE,
         "g$ z SUB T\nsub$ |", "g$ z SUB T\nsub$ z DIR\nsome dir$ |", "some dir$ z nowhere\nz: no directory for it\nsome dir$ |", "sub$ z -l SUB | wc -l\n1\nsub$ z -c\nsub$ z dir | wc -l\nz: no directory for it\n0\nsub$ |");
    PLAY(PLAIN, 40, 9, "\x0c" UP PAUSE UP UP UP UP PAUSE "\x15" "history\r" PAUSE "\x0c" "history -c\rhistory\r" PAUSE, "$ z dir | wc -l|", "$ z -l SUB | wc -l|", "$ history\n    1  z -c\n    2  z dir | wc -l\n    3  history\n$ |", "$ history -c\n$ history\n    1  history\n$ |");
    ash_eval(sh, "rm -rf h g t", ASH_NTS);
    ash_close(sh);
}

/* ------------------------------------------------------------------ what the program does before and after */

static void put_all(void *ctx, const char *s, size_t n) { ash_i_put((ash_buf *)ctx, s, n); }
static void program(void) {
    static vt t;
    static const char *const ENV_[] = {"PATH=/none", "HOME=/none", "HISTFILE=hist", "PS1=$ ", NULL};
    ash_opts o = opts_of(0);
    ash_shell *sh;
    ash_term e;
    ash_edit *ed;
    ash_buf b = {0};
    int64_t before, after;
    int i;
    /* --exec-json: nobody is at the terminal that standard input is, whoever wants to read it; a file it stays */
    for (i = 0; i < 2; i++) {
        ash_exec *x;
        if (!CHECK(!ash_open(&sh, &o) && !ash_eval(sh, "echo line >f; exec <f", ASH_NTS))) return;
        A_SET(&sh->fd[0]->tty, i);
        x = ash_i_exec_new(sh, 100, 60000);
        if (CHECK(x != NULL)) {
            CHECK(sh->fd[0] && sh->fd[0]->kind == (i ? F_NULL : F_OS) && !IS_TTY(sh->fd[0]));
            CHECK(A_GET(&sh->fam->keep) && A_GET(&sh->fam->own_groups) == 1); /* what is started then can be ended with all that it starts */
            b.n = 0;
            CHECK(ash_i_exec_end(x, ash_eval(sh, "read x; echo \"$? $x\"; cat", ASH_NTS), put_all, &b) == 0);
            CHECK(strstr(ash_i_str(&b), i ? "\"stdout\":\"1 \\n\"" : "\"stdout\":\"0 line\\n\"") != NULL);
            CHECK(!ash_set_io(sh, NULL));
            ash_i_exec_free(x);
        }
        CHECK(!ash_eval(sh, "exec <&-; rm f", ASH_NTS));
        ash_close(sh);
    }
    ash_i_bfree(&b);
    /* no memory for it, first or last: the program says so (twice here), and gives back all it took */
    for (i = 0; i < 2; i++) {
        static const char *const NONE_[] = {NULL};
        char a[4][16] = {"acuens-sh", "--exec-json", "--timeout=60000", "-c"}, c[] = "echo never", *v[6] = {a[0], a[1], a[2], a[3], c, NULL};
        int64_t calls, opened, all;
        ash_exec *x;
        ash_opts_init(&o);
        o.arg0 = a[0], o.allow = NONE_;
        ash_i_alloc_stats(&before, &calls);
        if (!CHECK(!ash_open(&sh, &o))) return;
        ash_i_alloc_stats(NULL, &opened);
        CHECK((x = ash_i_exec_new(sh, ASH_EXEC_OUTPUT, 60000)) != NULL);
        ash_i_alloc_stats(NULL, &all);
        ash_i_exec_end(x, 0, put_all, &b);
        ash_i_bfree(&b);
        CHECK(!ash_set_io(sh, NULL));
        ash_i_exec_free(x);
        ash_close(sh);
        ash_i_alloc_stats(&after, NULL);
        CHECK(after == before && all > opened);
        ash_i_alloc_fail_at((i ? all - 1 : opened) - calls);
        CHECK(cli_run(5, v) == 2);
        ash_i_alloc_fail_at(-1);
        ash_i_alloc_stats(&after, NULL);
        CHECK(after == before);
    }
    /* a job looks at the history while it is read from its file */
    o = opts_of(0), o.env = ENV_;
    if (!CHECK(!ash_open(&sh, &o))) return;
    memset(&t, 0, sizeof t);
    t.cols = 80, t.rows = 5, t.how = '.', t.in = "echo\r", t.n = 5, t.sh = sh;
    e.ctx = &t, e.key = vt_key, e.show = vt_show, e.size = vt_size, e.raw = vt_raw;
    if (CHECK((ed = ash_i_edit_new(sh, &e)) != NULL)) {
        CHECK(!ash_eval(sh, "for ((i = 0; i < 9000; i++)); do echo echo $i; done >hist; while ! [ -e end ]; do history 1 >n; done & while ! [ -e n ]; do :; done", ASH_NTS));
        CHECK(ash_i_edit_line(sh, ed, &b, 0) == 1 && !strcmp(ash_i_str(&b), "echo\n"));
        CHECK(!ash_eval(sh, ": >end; wait; history 2 >n; [ \"$(<n)\" = $' 9000  echo 8999\\n 9001  echo' ]; i=$?; rm end n; (exit $i)", ASH_NTS));
        ash_i_edit_line(sh, ed, NULL, -1);
        ash_i_edit_free(ed);
        CHECK(!ash_eval(sh, "rm hist", ASH_NTS));
    }
    ash_i_bfree(&b);
    ash_close(sh);
}
static int64_t scene(int i, const char *const *env) { /* how many blocks of memory it asked for */
    static const char K0[] = "alias e='echo '\rcd t\re {a,b}\r\"x y\r\"\recho '\x1b[A" UP DOWN "\x15" "ec\t x al\t\t\r" "\x12" "ec \x12\r" "z sub\rz -l\rz -c\r\x1b[200~echo a\rcd ..\x1b[201~\rt/sub\rhistory 3\r";
    static const char K1[] = "for i in \xe4\xb8\xad 'a b'; do echo \"$i ${HOME} $(echo x | cat)\" >f; done # c\recho $i\x1b\r\xc3\xa9\x01\x05\x0b\x19\x1b" "b\x1b" "d" UP "\x0c" "history -c\recho \t\t\x07\x03" "un\tx=y z\r";
    int64_t before, after;
    ash_i_alloc_stats(NULL, &before);
    if (i == 0) play(__LINE__, env, 30, 6, K0, sizeof K0 - 1, NULL);
    else if (i == 1) play(__LINE__, env, 12, 4, K1, sizeof K1 - 1, NULL);
    else {
        ash_opts o = opts_of(0);
        ash_shell *sh;
        ash_mem m;
        ash_io io;
        int st;
        memset(&m, 0, sizeof m);
        ash_io_memory(&io, &m);
        o.env = env;
        ash_i_alloc_fail_at(g_fail);
        if (!(st = ash_open(&sh, &o))) {
            if (i == 2) { /* a root with everything */
                st = ash_set_io(sh, &io);
                if (!st) {
                    ash_i_start(sh, START_LOGIN | START_INTERACTIVE);
                    if (!sh->stop && !m.err_n) ash_eval(sh, "echo ${HOME##*/} ${ACUENS_ROOT##*/} $FROM; hi", ASH_NTS);
                    st = sh->stop;
                }
                ash_i_alloc_fail_at(-1);
                CHECK(st == ASH_ERR_NOMEM || m.err_n || m.cut || (m.out && !strcmp(m.out, "profile\nrc\nme r etc\nhi\n")) || g_fail >= 0);
                if (g_fail < 0 && strcmp(m.out ? m.out : "", "profile\nrc\nme r etc\nhi\n")) g_bad++, printf("FAIL the start-up files say %s\n", m.out);
            } else { /* --exec-json */
                ash_buf b = {0};
                ash_exec *const x = ash_i_exec_new(sh, 100, 60000);
                if (x) {
                    st = ash_eval(sh, "echo \"a\1\"; printf '%0200d\\303' 7 >&2; exit 3", ASH_NTS);
                    ash_i_alloc_fail_at(-1);
                    CHECK(ash_i_exec_end(x, 3, put_all, &b) == 3 && b.n > 200 && b.p[0] == '{' && !strcmp(b.p + b.n - 2, "}\n") && strstr(b.p, "\"exit_code\":3,\"timed_out\":false,"));
                    if (g_fail < 0) CHECK(strstr(b.p, "\"stdout\":\"a\\u0001\\n\",\"stderr\":\"0000") && strstr(b.p, "\"stdout_bytes\":3,\"stderr_bytes\":201,\"stdout_truncated\":false,\"stderr_truncated\":true}"));
                    CHECK(!ash_set_io(sh, NULL));
                    ash_i_exec_free(x);
                } else {
                    CHECK(g_fail >= 0);
                }
                ash_i_bfree(&b);
            }
            ash_i_alloc_fail_at(-1);
            CHECK(!ash_set_io(sh, &io) && ash_eval(sh, "[ $(echo on) = on ]", ASH_NTS) == 0);
            ash_close(sh);
        } else {
            ash_i_alloc_fail_at(-1);
            CHECK(g_fail >= 0 && st == ASH_ERR_NOMEM);
        }
        ash_mem_free(&m);
    }
    ash_i_alloc_stats(NULL, &after);
    return after - before;
}
static void memory_term(void) { /* as memory(): each allocation fails once */
    static char h[1100], r[1100];
    static const char *const ENV_[] = {"PATH=/none", h, r, "PS1=$(echo x)\\g ", "RPROMPT=\\t", "HISTSIZE=6", "USER=me", "USERPROFILE=/h", NULL};
    ash_shell *sh;
    const char *const only = getenv("TEST_SH_SCENE"); /* one of them: SCENE,NUMBER */
    int64_t base, now, total, runs = 0;
    int i;
    if (!CHECK(!ash_open(&sh, NULL))) return;
    snprintf(h, sizeof h, "HOME=%s/h", ash_get_var(sh, "PWD"));
    snprintf(r, sizeof r, "ACUENS_ROOT=%s/r", ash_get_var(sh, "PWD"));
    CHECK(!ash_eval(sh, "u=me; mkdir -p h r/etc r/home/$u t/sub t/.git; echo 0123456789012345678901234567890123456789 >t/.git/HEAD; : >t/al1; : >t/al2; echo 'echo profile; FROM=etc' >r/etc/profile; echo 'echo rc; alias hi=\"echo hi\"' >r/home/$u/.ashrc", ASH_NTS));
    for (i = 0; i < 4; i++) {
        ash_i_alloc_stats(&base, NULL);
        g_fail = -1;
        total = scene(i, ENV_);
        for (g_fail = 0; g_fail < total + 3; g_fail++) {
            if (only && (atoi(only) != i || (strchr(only, ',') && atoi(strchr(only, ',') + 1) != g_fail))) continue;
            scene(i, ENV_), runs++;
            ash_i_alloc_stats(&now, NULL);
            if (!CHECK(now == base)) printf("scene %d, allocation %d of %d: %d blocks leaked\n", i, (int)g_fail, (int)total, (int)(now - base)), base = now;
        }
    }
    g_fail = -1;
    /* what is kept in files is whole, whatever failed when it was written */
    CHECK(!ash_eval(sh, "for f in h/.local/share/acuens/*; do case $f in */z.tsv) ;; *) echo $f; false;; esac; done && ! grep -Ev '^[0-9]+.[0-9]+.*/test_sh[^/]*(/t(/sub)?)?$' h/.local/share/acuens/z.tsv", ASH_NTS));
    ash_eval(sh, "rm -rf h r t f", ASH_NTS);
    ash_close(sh);
    printf("memory_term: %d runs, each with another allocation failing\n", (int)runs);
}
