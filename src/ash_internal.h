/* ash_internal.h - shared by the library's sources. Every internal global symbol starts with ash_i_. */
#ifndef ASH_INTERNAL_H
#define ASH_INTERNAL_H

#if !defined(_WIN32)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#define _DEFAULT_SOURCE 1 /* posix_spawn_file_actions_addchdir_np, tm_zone; never _GNU_SOURCE */
#define _FILE_OFFSET_BITS 64
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif
#endif

#include "acuens_sh.h"

#include <setjmp.h>
#include <stdarg.h>
#include <string.h>

#if !defined(_WIN32)
#include <pthread.h>
#endif

#if defined(_WIN32)
#define ASH_WIN 1
#else
#define ASH_WIN 0
#endif

#if defined(__GNUC__) || defined(__clang__)
#define ASH_COLD __attribute__((noinline, cold))
#define ASH_NOINLINE __attribute__((noinline))
#define ASH_NORETURN __attribute__((noreturn))
/* a table, as short as it is: without this, each of 16 bytes and more is put at a multiple of 16 */
#define ASH_TABLE(type) static const __attribute__((aligned(sizeof(type)))) type
#else
#define ASH_COLD
#define ASH_NOINLINE
#define ASH_NORETURN
#define ASH_TABLE(type) static const type
#endif

#define A_INC(p) ((void)__atomic_add_fetch(p, 1, __ATOMIC_RELAXED))
#define A_TALLY(p, v) __atomic_add_fetch(p, v, __ATOMIC_RELAXED) /* only a number: tells nobody what else was done, so TSan sees who relies on it */
#define A_DEC(p) __atomic_sub_fetch(p, 1, __ATOMIC_ACQ_REL)
#define A_ADD(p, v) __atomic_add_fetch(p, v, __ATOMIC_ACQ_REL)
#define A_GET(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)
#define A_SET(p, v) __atomic_store_n(p, v, __ATOMIC_RELEASE)
#define A_SWAP(p, v) __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL)

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define MIN(a, b) ((a) < (b) ? (a) : (b)) /* of what has no effects */
#define MAX(a, b) ((a) > (b) ? (a) : (b))

/* ------------------------------------------------------------------ memory, buffers (ash_util.c) */

#define ASH_ALLOC_MAX (SIZE_MAX / 2 - 65536)
enum { ASH_STACK = 4 << 20 }; /* of every thread the library starts; of the main one the CLI asks for as much */
void *ash_i_alloc(size_t n); /* NULL: out of memory */
void *ash_i_zalloc(size_t n);
void *ash_i_realloc(void *p, size_t n);
void ash_i_free(void *p);
char *ash_i_dup(const char *s, size_t n); /* n bytes and a NUL */
char *ash_i_sdup(const char *s);

#ifdef ASH_TRACK_ALLOC /* test builds: count, and make the nth allocation fail */
void ash_i_alloc_stats(int64_t *blocks, int64_t *calls);
void ash_i_alloc_fail_at(int64_t n); /* n more succeed, then one fails; negative: never */
void ash_i_thread_fail_at(int64_t n, int all); /* the same for threads; all: from then on every one */
#endif

/* a growing text; always ends in a NUL that is not counted. An error stays: check it once at the end. */
typedef struct ash_buf {
    char *p;
    size_t n, cap, max; /* max 0: no limit */
    int err;
} ash_buf;
int ash_i_room(ash_buf *b, size_t n); /* 0, or not */
int ash_i_put(ash_buf *b, const void *p, size_t n);
int ash_i_putc(ash_buf *b, int c);
int ash_i_puts(ash_buf *b, const char *s);
int ash_i_putu(ash_buf *b, uint64_t v);
int ash_i_puti(ash_buf *b, int64_t v);
const char *ash_i_str(const ash_buf *b); /* never NULL; "" for n 0, whatever is in p. Who makes n less and reads on sets p[n] */
void ash_i_bfree(ash_buf *b);

/* memory given back all at once, or back to a mark */
typedef struct ash_block {
    struct ash_block *prev;
    size_t n, cap;
} ash_block;
typedef struct ash_arena {
    ash_block *top;
} ash_arena;
typedef struct ash_mark {
    ash_block *top;
    size_t n;
} ash_mark;
void *ash_i_anew(ash_arena *a, size_t n); /* zeroed; NULL: out of memory */
char *ash_i_adup(ash_arena *a, const char *s, size_t n);
ash_mark ash_i_mark(const ash_arena *a);
void ash_i_release(ash_arena *a, ash_mark m);
void ash_i_afree(ash_arena *a);

/* stable merge sort of pointers; 0, or out of memory */
int ash_i_sort(void **v, size_t n, int (*cmp)(const void *a, const void *b, void *ctx), void *ctx);

uint64_t ash_i_hash(const void *p, size_t n); /* for tables */

/* text */
int ash_i_utf8(const char *s, size_t n, uint32_t *cp); /* bytes of the character at s; 0: not UTF-8 (cp: the byte) */
uint32_t ash_i_char(const char **s, const char *e);    /* the next one; a byte that is not UTF-8 is one of its own, above all others */
#define ASH_BAD_CHAR 0x110000u
int ash_i_put_char(ash_buf *b, uint32_t c);            /* back again */
size_t ash_i_back(const char *s, size_t i);            /* where the character in front of s[i] starts */
size_t ash_i_utf8_len(const char *s, size_t n);        /* characters, a bad byte counting as one */
int ash_i_width(uint32_t cp);                          /* columns on a terminal: 0, 1, 2 */
int64_t ash_i_widths(const char *s, size_t n);
int ash_i_int(const char *s, int64_t *v);              /* a whole decimal number with sign: 1, else 0 */
int ash_i_size(const char *s, uint64_t *v);            /* a number with an optional k M G ...: 1, else 0 */
int ash_i_duration(const char *s, int64_t *ns);        /* 1.5, 2m, 3h: 1, else 0 */
int ash_i_isname(const char *s, size_t n);
int ash_i_splits(const char *ifs, char c); /* c is in $IFS; 2: as a blank */
#define IS_DIGIT(c) ((unsigned)(c) - '0' < 10u)
#define IS_LOWER(c) ((unsigned)(c) - 'a' < 26u)
#define IS_UPPER(c) ((unsigned)(c) - 'A' < 26u)
#define IS_ALPHA(c) (((unsigned)(c) | 32u) - 'a' < 26u)
#define IS_ALNUM(c) (IS_ALPHA(c) || IS_DIGIT(c))
#define IS_NAME1(c) (IS_ALPHA(c) || (c) == '_')
#define SPACE_HERE(c) ((c) == ' ' || (unsigned)(c) - 9u < 5u) /* for every byte of what is read; else functions do */
#define UPPER_HERE(c) (IS_LOWER(c) ? (c) - 32 : (c))
#define IS_NAME(c) ash_i_in_name((unsigned)(c))
#define IS_SPACE(c) ash_i_is_space((unsigned)(c))
#define TO_LOWER(c) ash_i_down(c)
#define TO_UPPER(c) ash_i_up(c)
int ash_i_in_name(unsigned c);
int ash_i_is_space(unsigned c);
int ash_i_down(int c);
int ash_i_up(int c);

void ash_i_civil(int64_t days, int *y, int *m, int *d);
int64_t ash_i_days(int64_t y, int m, int d);

typedef struct ash_sha256 {
    uint32_t h[8];
    uint64_t total;
    uint8_t buf[64];
} ash_sha256;
void ash_i_sha256_init(ash_sha256 *s);
void ash_i_sha256_update(ash_sha256 *s, const void *p, size_t n);
void ash_i_sha256_final(ash_sha256 *s, uint8_t out[32]);

/* ------------------------------------------------------------------ errors of the system, the same everywhere */

enum {
    E_OK, E_PERM, E_NOENT, E_INTR, E_IO, E_BADF, E_AGAIN, E_NOMEM, E_ACCES, E_BUSY, E_EXIST, E_XDEV, E_NOTDIR, E_ISDIR,
    E_INVAL, E_MFILE, E_TXTBSY, E_FBIG, E_NOSPC, E_SPIPE, E_ROFS, E_MLINK, E_PIPE, E_NAMETOOLONG, E_NOTEMPTY, E_LOOP,
    E_NOEXEC, E_NOTSUP, E_RESTRICTED, E_COUNT
};
const char *ash_i_errstr(int e);

/* ------------------------------------------------------------------ threads (ash_os.c) */

#if ASH_WIN
typedef struct {
    void *p;
} ash_mutex, ash_cond; /* an SRWLOCK, a CONDITION_VARIABLE */
#else
typedef pthread_mutex_t ash_mutex;
typedef pthread_cond_t ash_cond;
#endif
void ash_i_mutex_init(ash_mutex *m);
void ash_i_mutex_free(ash_mutex *m);
void ash_i_lock(ash_mutex *m);
void ash_i_unlock(ash_mutex *m);
void ash_i_cond_init(ash_cond *c);
void ash_i_cond_free(ash_cond *c);
void ash_i_wait(ash_cond *c, ash_mutex *m); /* until a signal, at most 50 ms: whoever waits looks at its cancel token too */
void ash_i_wake(ash_cond *c);               /* all */
int ash_i_thread(void (*fn)(void *), void *arg); /* detached; 0, or E_* */

/* ------------------------------------------------------------------ files and pipes (ash_pipe.c) */

typedef intptr_t ash_os; /* a HANDLE, a file descriptor */
#define ASH_NO_OS ((ash_os)-1)
enum { ASH_NFD = 20 }; /* 0 to 9 for scripts, the rest for <(...) */

typedef struct ash_fam ash_fam;

typedef struct ash_ring {
    ash_mutex m;
    ash_cond can_read, can_write;
    uint8_t *p;
    size_t cap, at, n;
    int no_writer, no_reader, r_wait, w_wait;
    ash_fam *fam;
} ash_ring;

enum { F_OS, F_RING_R, F_RING_W, F_MEM, F_CAPTURE, F_HOST, F_NULL, F_ZERO, F_RANDOM, F_LINK /* writes go to another file: see external() */ };
typedef struct ash_file {
    int32_t refs;
    struct ash_file *link; /* F_LINK: where writes go; else what this was before ash_i_osify, for whoever still reads from that */
    int32_t kind;          /* from here to m: what ash_i_osify exchanges, with the lock */
    uint8_t own, seek, tty, pipe; /* close os at the end; a regular file; a terminal; an OS pipe */
    int8_t host_fd;               /* F_HOST: 0, 1, 2 */
    ash_os os;
    ash_ring *ring;
    ash_fam *fam;
    ash_buf mem; /* F_MEM: what is read; F_CAPTURE: what was written; else: bytes given back by a reader */
    size_t at;
    ash_mutex m;
    ash_cond c;
    uint8_t part[4]; /* Windows, a terminal: the beginning of a character */
    uint8_t part_n;
    uint8_t rest; /* Windows, a console: of the line that was read there is more */
} ash_file;

#define IS_TTY(f) A_GET(&(f)->tty) /* without the lock; so is kind */
ash_file *ash_i_file(ash_fam *fam, int kind); /* refs 1, or NULL */
ash_file *ash_i_file_os(ash_fam *fam, ash_os os, int own);
ash_file *ash_i_file_mem(ash_fam *fam, const char *p, size_t n); /* a copy */
void ash_i_file_ref(ash_file *f);
void ash_i_file_unref(ash_file *f); /* NULL is fine */
/* waits until nobody else holds it: all that was going to be written is there. Or until sh is stopped: then others may still
 * be about to write. got: what was written so far, now the caller's; nothing can be written any more */
void ash_i_alone(ash_shell *sh, ash_file *f, ash_buf *got);
int ash_i_ring(ash_shell *sh, ash_file **r, ash_file **w);
int ash_i_ospipe(ash_shell *sh, ash_file **r, ash_file **w);
/* bytes, 0 at the end, -E_* on an error */
ptrdiff_t ash_i_read(ash_shell *sh, ash_file *f, void *p, size_t n);
int ash_i_write(ash_shell *sh, ash_file *f, const void *p, size_t n); /* 0 or E_* */
int ash_i_unread(ash_file *f, const void *p, size_t n);
int ash_i_osify(ash_shell *sh, ash_file *f); /* a file to read from becomes one a program can read from */
/* copies until the end and drops both references; thread: on one of its own, 2: that only the end of the first
 * shell stops. crlf: \r\n becomes \n */
int ash_i_pump(ash_shell *sh, ash_file *from, ash_file *to, int thread, int crlf);
int ash_i_spawn_thread(ash_fam *fam, void (*fn)(void *), void *arg); /* counted; fn ends with ash_i_thread_end(fam) */
void ash_i_thread_end(ash_fam *fam);
void ash_i_fam_unref(ash_fam *fam);

/* ------------------------------------------------------------------ syntax (ash_parse.c) */

typedef struct ash_part ash_part;
typedef struct ash_word ash_word;
typedef struct ash_node ash_node;

enum { PT_LIT, PT_VAR, PT_CMD, PT_ARITH, PT_PROC };
struct ash_part {
    uint8_t type;
    uint8_t q;     /* inside quotes: neither split nor a pattern */
    uint8_t op;    /* PT_VAR: 0, or one of - = ? + # L % R / A B E : ^ U , D (doubled ones as letters); PT_PROC: < or > */
    uint8_t colon; /* :- := :? :+ */
    uint8_t len;   /* ${#x} */
    uint8_t ind;   /* ${!x} */
    uint32_t n;
    const char *s;
    ash_word *idx, *arg, *arg2;
    ash_node *cmd;
    ash_part *next;
};
typedef struct ash_assign {
    const char *name;
    ash_word *idx, *val, *arr;
    uint8_t append, is_arr;
    struct ash_assign *next;
} ash_assign;
struct ash_word {
    ash_part *p;
    ash_word *next;
    ash_word *idx;  /* an element [i]=x of an array */
    ash_assign *as; /* an argument that is an assignment, of export, local, ... */
    const char *lit; /* the text when it is one unquoted literal, else NULL */
};
typedef struct ash_redir {
    int fd;
    uint8_t op;
    uint8_t quoted; /* here-documents */
    uint8_t strip;
    const char *end;
    const char *src; /* of w, for messages; NULL when it is plain */
    ash_word *w;
    struct ash_redir *next, *later; /* of the command; of the here-documents on this line */
} ash_redir;
enum { R_IN, R_OUT, R_APPEND, R_CLOBBER, R_RDWR, R_DUPIN, R_DUPOUT, R_BOTH, R_BOTHAPPEND, R_HERE, R_HERESTR };

enum {
    N_SIMPLE, N_PIPE, N_ANDOR, N_LIST, N_SUBSHELL, N_GROUP, N_IF, N_FOR, N_CFOR, N_WHILE, N_UNTIL, N_CASE, N_CLAUSE,
    N_FUNC, N_COND, N_ARITH, N_TIME,
    C_AND, C_OR, C_NOT, C_UNARY, C_BINARY, C_WORD /* inside [[ ]] */
};
struct ash_node {
    uint8_t type;
    uint8_t bg;   /* followed by & */
    uint8_t neg;  /* N_PIPE: ! */
    uint8_t op;   /* N_ANDOR: how it is joined to the one before (& or |); N_CLAUSE: the end (; & or a second ;); C_*: the operator */
    uint8_t both; /* N_PIPE: a stage followed by |& */
    uint8_t has_in; /* N_FOR: "in" was there */
    int line;
    const char *name;
    const char *src; /* N_FUNC: its text; N_FOR, N_CASE: the first line of it, for set -x */
    ash_node *a, *b, *c, *next;
    ash_word *w, *w2, *w3;
    ash_assign *as;
    ash_redir *re;
};

/* what was parsed in one go; functions keep it alive */
typedef struct ash_prog {
    int32_t refs;
    ash_arena mem;
    ash_node *root;
    size_t waste; /* bytes looked at in vain while it was parsed */
    ash_buf text, atoms; /* of words under way */
} ash_prog;
void ash_i_prog_unref(ash_prog *p);

typedef struct ash_piece { /* of the text of a command: what is in front of an alias */
    const char *s;
    size_t from, n;
    const struct ash_piece *prev;
} ash_piece;
typedef struct ash_parser {
    ash_shell *sh;
    const char *s;
    size_t i, n;
    int line;
    int depth;
    int err;        /* a message was given */
    int incomplete; /* the text ended inside a command */
    int quiet;      /* no messages: interactive input, checks */
    ash_prog *prog;
    ash_redir *here; /* here-documents whose text comes after this line, linked by later */
    /* the token ahead */
    int tok;
    int tok_line;
    size_t tok_at;
    size_t prev_end;
    ash_word *word;
    ash_assign *as; /* the word is an assignment */
    int io, rop;    /* a redirection: its number or -1, R_* */
    int no_as;      /* a=(...) is no assignment here */
    int re_next;    /* the next word is a regular expression */
    int brace;      /* the word may have a {a,b} */
    int kw;         /* the reserved word that the word is, or -1 */
    jmp_buf *out;   /* where an error goes */
    size_t text_n;  /* of prog->text, to go back to */
    /* aliases, see alias(): */
    char *own;      /* where s points into once there was one */
    int inner;      /* the text is that of `...` or of a here-document: own is in prog->mem */
    int dry, saw;   /* only an attempt: none is replaced; there was one */
    int blank;      /* the last one ended in a blank: the word at `next_at` bytes before the end may be one, too */
    size_t next_at;
    size_t seg;     /* s holds what is at seg and behind it; what was in front is in pieces */
    const ash_piece *pieces;
    int act0;       /* sh->act_n when it began */
} ash_parser;
void ash_i_parse_init(ash_parser *p, ash_shell *sh, const char *s, size_t n, int line);
/* the next complete command: 1 and *out (one reference), 0 at the end, -1: p->err or p->incomplete */
int ash_i_parse(ash_parser *p, ash_prog **out);
void ash_i_parse_done(ash_parser *p);

/* ------------------------------------------------------------------ the shell */

enum { V_EXPORT = 1, V_READONLY = 2, V_ARRAY = 4, V_UNSET = 8, V_INT = 16, V_DYN = 32 /* RANDOM and the like */ };
typedef struct ash_elem {
    int64_t i;
    char *s;
} ash_elem;
/* variables and functions: shared between a shell and its subshells until one of them changes one */
typedef struct ash_item {
    int32_t refs;
    uint32_t hash;
    uint8_t is_fn;
    uint8_t flags;
    uint32_t id;   /* an alias's own number */
    char *name;
    char *val;     /* a variable's value; NULL: V_UNSET, or an array */
    ash_elem *arr; /* V_ARRAY: in order of i */
    size_t arr_n, arr_cap;
    ash_prog *prog; /* a function's */
    ash_node *body;
    char *file;     /* where it was defined */
} ash_item;
typedef struct ash_tab {
    ash_item **s;
    uint32_t cap, n;
} ash_tab;

typedef struct ash_params {
    int32_t refs;
    int n;
    char **v; /* n strings */
} ash_params;

/* who may be stopped together: the shell, a background job, what `timeout` runs */
typedef struct ash_token {
    int32_t refs;
    int32_t why; /* 0, or the exit status it gives */
    struct ash_token *up;
} ash_token;

typedef struct ash_proc {
    ash_os h;    /* Windows: the process; POSIX: the pid */
    ash_os job;  /* Windows: its job object */
    int64_t pid;
    int own_group;
} ash_proc;

typedef struct ash_running {
    ash_proc p;
    ash_token *tok;
    struct ash_running *next;
} ash_running;

typedef struct ash_job {
    int32_t refs;
    int id;
    int64_t pid;
    int started, done, status;
    int external; /* another program: it goes on when this process ends */
    ash_token *tok;
    ash_mutex m;
    ash_cond c;
    struct ash_job *next;
} ash_job;

typedef struct ash_host_bi {
    char *name;
    ash_builtin_fn fn;
    void *user;
    struct ash_host_bi *next;
} ash_host_bi;

/* blocked in a read that only another thread can end (Windows) */
typedef struct ash_blocked {
    void *what; /* Windows: the thread; else the name of what is being opened */
    ash_os tty; /* Windows: a console, or 0 */
    int64_t until;
    int32_t woken, over;
    ash_shell *sh; /* Windows: whose signals end it, too */
#if ASH_WIN
    ash_mutex m;
    ash_cond c; /* it is over */
    int32_t there; /* the key that ends a read is in the queue */
#endif
    ash_token *tok;
    struct ash_blocked *next;
} ash_blocked;

typedef int (*ash_line_fn)(ash_shell *sh, void *ctx, ash_buf *b, int more); /* see ash_i_run_lines */
typedef struct ash_edit ash_edit;
typedef struct ash_exec ash_exec;
enum { START_HERE = 1 /* this is the program itself */, START_LOGIN = 2, START_INTERACTIVE = 4, START_NOPROFILE = 8, START_NORC = 16, START_BARE = 32 /* without any argument */ };

struct ash_fam { /* one ash_open: the shell and all its subshells */
    int32_t refs;
    unsigned flags;
    int owner; /* the process is the shell's own: the CLI */
    unsigned mask0;
    ash_line_fn reader; /* commands from a terminal; NULL: as from a file */
    void *reader_ctx;
    ash_edit *edit;     /* the same, for `history` */
    int start;          /* START_*; 0 in a program that has the library in it */
    uint64_t steps, max_steps;
    size_t max_expand, max_pipe, pipe_bytes;
    int32_t threads, hosting; /* hosting: how many are in a function of the host's, or wait for their turn there */
    int32_t sig;      /* a signal not yet looked at */
    int32_t sigs;     /* how many there were */
    int32_t trapped, ignored; /* bits T_*: with a trap, with an empty one */
    int ended_by;     /* the signal that did, or 0 */
    int32_t job_seq, alias_seq;
    int32_t own_groups;
    int32_t limit;    /* max_steps was reached */
    ash_mutex m;      /* what follows */
    ash_cond c;       /* threads went down */
    ash_running *running;
    ash_running *left; /* programs that ended while what they had started goes on; only when `keep` is set (2: they are to end) */
    int32_t keep;
    ash_blocked *blocked;
    char **allow;
    ash_host_bi *host;
    ash_mutex io_m;
    ash_io io;
    int64_t t0;
    ash_buf path_key, path_val; /* the last programs found on PATH: name NUL path NUL ... */
    int32_t tty_taken; /* a terminal is changed by one at a time: a `read`, which found it as in `was`, the editor, the end of the program */
    int32_t tty_please; /* the prompt waits for it and there is a signal: a `read` gives it back */
    int32_t reading; /* Windows: somebody reads from the console, or has changed it */
    uint64_t was[16];
};

enum { O_ERREXIT = 1, O_NOUNSET = 2, O_XTRACE = 4, O_PIPEFAIL = 8, O_NOGLOB = 16, O_NOEXEC = 32, O_NOCLOBBER = 64, O_ALLEXPORT = 128, O_VERBOSE = 256 };
enum { S_NULLGLOB = 1, S_DOTGLOB = 2, S_FAILGLOB = 4, S_NOCASEGLOB = 8, S_NOCASEMATCH = 16, S_GLOBSTAR = 32, S_INHERIT = 64, S_LASTPIPE = 128, S_EXTGLOB = 256, S_ALIASES = 512, S_AUTOCD = 1024 };
enum { J_NONE, J_BREAK, J_CONTINUE, J_RETURN, J_DISCARD /* the rest of this line */, J_EXIT };
enum { IN_PROMPT = 16 };
enum { T_EXIT, T_HUP, T_INT, T_QUIT, T_TERM, T_ERR, T_USR1, T_USR2, T_PIPE, T_COUNT };

typedef struct ash_list { /* of words, NULL behind the last; in sh->mem */
    char **v;
    int n, cap;
} ash_list;
int ash_i_add(ash_shell *sh, ash_list *l, char *s); /* -1: no memory, or s is NULL for that reason */
/* in sh->mem; NULL: no memory, and ash_i_oom was called */
char *ash_i_keep(ash_shell *sh, const char *s);
char *ash_i_vafmt(ash_shell *sh, const char *fmt, va_list ap);
char *ash_i_afmt(ash_shell *sh, const char *fmt, ...);
const char *ash_i_num(ash_shell *sh, int64_t v); /* in sh->num: good until the next */
char **ash_i_argv(char *const *v, int n); /* a copy in one piece of memory, NULL at the end; for ash_i_free */

typedef struct ash_active { /* an alias whose text is being read: until `rest` bytes are left */
    uint32_t id;
    size_t rest;
} ash_active;
typedef struct ash_saved { /* what a `local` or `x=1 cmd` hides */
    char *name;
    ash_item *old; /* NULL: it was not set */
} ash_saved;

struct ash_shell { /* what is used most comes first: its offsets are short */
    ash_fam *fam;
    int status;
    int opts, shopts;
    int line;
    int cond; /* in a condition: set -e does not apply */
    int stop; /* ASH_ERR_*: memory, a limit or ash_cancel ended it */
    unsigned spent; /* bytes gone through since the last step they made */
    int64_t until; /* Windows: a line that is being typed ends then, or 0 */
    int quiet; /* Windows: `reading` is this one's own: its `read` has changed the console */
    int seen; /* while the trap on EXIT runs: ~fam->sigs when that began, it may run because of them; 1: there was a trapped one or ^C, no job is waited for */
    char *cwd;
    ash_params *par;
    ash_token *tok;
    const char *file;
    /* from here to arg0: what a subshell starts without */
    ash_arena mem; /* words of the commands under way */
    int jump, jump_n;
    int top;   /* the shell of ash_open itself */
    int loops; /* loops around */
    int in_trap; /* how many are around; IN_PROMPT more: PS4 is expanded */
    int finished; /* 1: its trap on EXIT runs or has run; 2: ^C at the terminal ends that, with the traps in it, and the status stays */
    int interactive;
    int pipe_n;
    int *pipe_status;
    ash_job *jobs;
    ash_job **above; /* the jobs of the shell it came from, for `jobs` */
    int above_n;
    int frames_n, frames_cap;
    const char **frames; /* names of functions and files around, innermost last: name, file, name, file */
    const char *by;      /* env, xargs, timeout: who says that a program is not there */
    ash_job *self_job;   /* the job this context runs for, until it has started */
    ash_saved *saved;
    size_t saved_n, saved_cap, saved_base; /* base: where the function under way began */
    ash_active *act; /* the aliases under way, innermost last */
    int act_n, act_cap;
    const ash_word *decl; /* the words of the export, local, ... under way */
    char *arg0;
    ash_file *fd[ASH_NFD];
    ash_tab vars, fns, aliases;
    int sub;      /* how many subshells deep */
    int subst;    /* how many $(...) deep */
    int procs;    /* <(...) made so far */
    int calls;    /* functions, eval, source around */
    int fn_calls; /* functions alone */
    int depth;    /* nested evaluation */
    int sourcing; /* files around: `return` may leave them */
    int exited;   /* the last ash_eval ended in `exit` */
    int subst_status; /* of the last $(...) in the words of a command, -1: none */
    int64_t last_bg;
    char *trap[T_COUNT];
    ash_prog *prog;   /* what is running: a background job keeps it alive */
    const char *what; /* "-c", "eval": for syntax errors */
    int opt_at; /* getopts: inside an argument */
    unsigned mask;
    uint32_t rnd;
    char num[24]; /* for $? and the like */
};

ash_shell *ash_i_fork(ash_shell *sh); /* a subshell's context, or NULL */
void ash_i_clean(ash_shell *sh);       /* as a new process would start: exported variables, no functions, no options */
void ash_i_unfork(ash_shell *sub);
int ash_i_oom(ash_shell *sh); /* notes it, ends the script; always -1 */
int ash_i_tick(ash_shell *sh, unsigned n); /* 0, or it is time to stop */
int ash_i_spend(ash_shell *sh, size_t n);  /* the same for bytes, a step for each KiB; a signal that has a trap can wait */
int ash_i_rest(ash_shell *sh);             /* between two commands: 1 when it is time to stop, and jump and status say so */
int ash_i_stopped(const ash_shell *sh);    /* the exit status when cancelled, else 0 */
int ash_i_deaf(const ash_shell *sh);       /* what fam->sig says has to wait */
void ash_i_token_unref(ash_token *t);
ash_token *ash_i_token(ash_token *up);
void ash_i_token_stop(ash_fam *fam, ash_token *t, int why); /* and ends its programs */
int ash_i_token_why(const ash_token *t);
int ash_i_token_below(const ash_token *t, const ash_token *top);

/* messages: "name: line 3: ..." and "cat: ..."; %s %c %d (int) %o (unsigned) %l (int64_t) %e (E_*), with a width: %5d %-5s %05l %*s (an int in front) */
void ash_i_warn(ash_shell *sh, const char *fmt, ...);
void ash_i_say(ash_shell *sh, const char *fmt, ...); /* the same without anything in front */
void ash_i_vfmt(ash_buf *b, const char *fmt, va_list ap);
void ash_i_fmt(ash_buf *b, const char *fmt, ...);

/* variables (ash_vars.c) */
ash_item *ash_i_find(const ash_tab *t, const char *name);
ash_item *ash_i_var(ash_shell *sh, const char *name); /* set or V_UNSET, or NULL */
const char *ash_i_get(ash_shell *sh, const char *name); /* NULL: not set; element 0 of an array */
int ash_i_set(ash_shell *sh, const char *name, const char *v); /* 0; else a message was given */
int ash_i_set_quiet(ash_shell *sh, const char *name, const char *v, int flags); /* past readonly, for the shell itself */
int ash_i_set_at(ash_shell *sh, const char *name, int64_t i, const char *v);
int ash_i_set_arr(ash_shell *sh, const char *name, char *const *v, size_t n); /* a new array */
int ash_i_unset(ash_shell *sh, const char *name); /* 0; else it is read-only */
int ash_i_unset_at(ash_shell *sh, const char *name, int64_t i); /* 1: read-only; 2: i is before the first element; 3: no array */
ash_item *ash_i_own(ash_shell *sh, const char *name); /* to be changed: a copy when it was shared, V_UNSET when new; NULL: no memory */
int ash_i_flag(ash_shell *sh, const char *name, int add, int del); /* creates it V_UNSET */
int ash_i_hide(ash_shell *sh, const char *name); /* saves it for ash_i_unhide */
void ash_i_unhide(ash_shell *sh, size_t from, size_t to);
const char *ash_i_elem(const ash_item *v, int64_t i);
int64_t ash_i_top(const ash_item *v); /* the index behind the last element */
int ash_i_fn_set(ash_shell *sh, const ash_node *def, ash_prog *prog);
void ash_i_fn_unset(ash_shell *sh, const char *name);
int ash_i_alias(ash_shell *sh, const char *name, const char *v); /* NULL: no longer one; 0, or no memory */
int ash_i_tab_copy(ash_tab *d, const ash_tab *s);
void ash_i_tab_free(ash_tab *t);
void ash_i_item_unref(ash_item *it);
char **ash_i_environ(ash_shell *sh); /* in sh->mem */
/* all elements of an array, PIPESTATUS and FUNCNAME included; idx (may be NULL) in sh->mem as well. -1: no memory */
int ash_i_list(ash_shell *sh, const char *name, char ***v, int64_t **idx);
int ash_i_import_env(ash_shell *sh, const char *const *env);
ash_params *ash_i_params(char *const *v, int n);
void ash_i_params_unref(ash_params *p);
ash_item **ash_i_sorted(ash_shell *sh, const ash_tab *t, size_t *n); /* by name, in sh->mem */

/* words (ash_expand.c) */
int ash_i_expand(ash_shell *sh, const ash_word *w, ash_list *l);     /* split and globbed; 0, or a message was given */
char *ash_i_expand1(ash_shell *sh, const ash_word *w);               /* one string, in sh->mem; NULL: an error */
char *ash_i_expand_pat(ash_shell *sh, const ash_word *w, int regex); /* a pattern, or a regular expression: quoted characters behind backslashes */
int ash_i_assign(ash_shell *sh, const ash_assign *a);
void ash_i_trace(ash_shell *sh, int argc, char **argv); /* set -x */
void ash_i_trace_text(ash_shell *sh, const char *s);
char *ash_i_expand_text(ash_shell *sh, const char *s); /* as a here-document is, whatever goes wrong in it; in sh->mem, NULL: it did */
void ash_i_trace_buf(ash_shell *sh, ash_buf *b); /* frees it */
void ash_i_quote(ash_buf *b, const char *s, int how); /* so that the shell reads it back; how: 0 only when needed, or ' " \\ */
void ash_i_quote_all(ash_buf *b, char *const *v, int n);
int ash_i_ansi(ash_buf *b, const char *s, size_t n, int mode); /* backslash escapes: 'e'cho -e, 'p'rintf, %'b', '$'; 1: \c */

int ash_i_arith(ash_shell *sh, const char *s, int64_t *v); /* 0; else a message was given (ash_arith.c) */

/* patterns (ash_glob.c) */
enum { M_NOCASE = 1, M_PERIOD = 2, M_GLOB = 4, M_RUST = 8 /* \d \S \- in [ ] */, M_ESC = 16 /* the escapes of awk in [ ] */ };
int ash_i_match(ash_shell *sh, const char *pat, const char *s, int flags);
int ash_i_match_n(ash_shell *sh, const char *pat, const char *s, size_t n, int flags);
/* the longest (or the shortest) part of s[0..n) at its front (or its end) that matches: its length, or -1.
 * Every character is read once, however many * there are. b: room for the pattern. */
ptrdiff_t ash_i_match_part(ash_shell *sh, const char *pat, const char *s, size_t n, int end, int longest, ash_buf *b);
int ash_i_has_glob(ash_shell *sh, const char *pat);
int ash_i_glob(ash_shell *sh, const char *pat, ash_list *l); /* matches appended; how many, or -1 */
void ash_i_unescape(char *pat);
#define ASH_LETTERS "abtnvfr"            /* that mean \a and what comes after it, up to \r */
int ash_i_letter(int c);                 /* what one of these means; or 0 */
unsigned ash_i_digit(int c);             /* 0-9 a-z A-Z as in any base; or 99 */
uint64_t ash_i_digits(const char **s, size_t n, unsigned base); /* at most n of them; modulo 2^64 */
uint32_t ash_i_escape(const char **s, const char *e, int *plain); /* awk: what is behind a \\ ; *plain: only the character itself */
uint32_t ash_i_lower(uint32_t c);
uint32_t ash_i_upper(uint32_t c);
enum {
    K_UPPER = 1, K_LOWER = 2, K_LETTER = 4 /* without case */, K_DIGIT = 8, K_HEX = 16, K_BLANK = 32, K_TAB = 64, K_LINE = 128, K_WRAP = 256, K_CNTRL = 512, K_PUNCT = 1024, K_OTHER = 2048,
    K_ALNUM = K_UPPER | K_LOWER | K_LETTER | K_DIGIT, K_SPACE = K_BLANK | K_TAB | K_LINE | K_WRAP
};
unsigned ash_i_kind(uint32_t c);                         /* K_* */
int ash_i_class(const char *name, size_t n, uint32_t c); /* [:name:]: 1, 0; -1: there is no such class */
int ash_i_bracket(const char **p, const char *e, uint32_t c, int how); /* [...] */

/* running (ash_eval.c) */
int ash_i_run(ash_shell *sh, const ash_node *n);
int ash_i_run_text(ash_shell *sh, const char *s, size_t n, int line);
int ash_i_run_file(ash_shell *sh, const char *path); /* -1: it cannot be read (E_* in sh->status) */
int ash_i_command(ash_shell *sh, int argc, char **argv, int no_fn); /* runs one command by name in this context */
/* commands as they come in, from a terminal or a pipe: each runs before the next line is read. line appends
 * one line to b (more: how many are there already, the command goes on), or more: how many, 0 at the end,
 * -1: forget them. One for a terminal is called without b, too: more -1 when all begins, else a command that
 * is complete runs now. NULL: from standard input. */
int ash_i_run_lines(ash_shell *sh, ash_line_fn line, void *ctx);
int ash_i_read_to(ash_shell *sh, ash_file *f, int delim, size_t max, int64_t until, int raw, ash_buf *b);
int ash_i_sh(ash_shell *sh, int argc, char **argv); /* what `sh -c ...` and `sh file ...` do, in this context */
int ash_i_push(ash_shell *sh, const char *name, const char *file); /* a frame */
void ash_i_set_fd(ash_shell *sh, int fd, ash_file *f); /* takes the reference */
int ash_i_capture(ash_shell *sh, const ash_node *n, ash_buf *out); /* $(...) */
int ash_i_run_trap(ash_shell *sh, int t);
void ash_i_signals(ash_shell *sh);
int ash_i_wait_job(ash_shell *sh, ash_job *j);
void ash_i_job_unref(ash_job *j);
/* n (or argv, copied) in a context of its own on a thread, which may be stopped alone; NULL: a message was given */
ash_job *ash_i_background(ash_shell *sh, const ash_node *n, int argc, char **argv);
int ash_i_option(ash_shell *sh, const char *name, int letter, int on); /* set -o name, or set -x; -1: there is none */
int ash_i_defaults(ash_shell *sh); /* IFS and the like */
int ash_i_proc_subst(ash_shell *sh, const ash_node *n, int out, char name[16]);
int ash_i_cond(ash_shell *sh, const ash_node *n); /* 0 true, 1 false, 2 an error */
void ash_i_started(ash_shell *sh, int64_t pid); /* a command in the background: its number is known (0: it is no program, -1: not yet, go on) */
int ash_i_finish(ash_shell *sh, int wait); /* the trap on EXIT; the status */
void ash_i_signal(ash_shell *sh, int t); /* from a signal handler */

/* ------------------------------------------------------------------ built-in commands */

/* lines and blocks of a file */
typedef struct ash_in {
    ash_call *c;
    ash_file *f;
    char *buf;
    size_t at, n, cap;
    int eof, err; /* E_* */
    int delim;
    int ended; /* the last line had its delimiter */
} ash_in;

#if ASH_WIN && defined(__x86_64__)
#define ASH_CATCH(b) _setjmp(b, NULL) /* no frame: longjmp only sets the registers, no unwind tables are needed */
#define ASH_THROW(b) longjmp(b, 1)
#elif ASH_WIN
#define ASH_CATCH(b) setjmp(b)
#define ASH_THROW(b) longjmp(b, 1)
#else
#define ASH_CATCH(b) _setjmp(b)
#ifdef __linux__ /* one function by two names, and TSan knows this one: else it takes every call that was left for one still under way */
#define ASH_THROW(b) longjmp(b, 1)
#else
#define ASH_THROW(b) _longjmp(b, 1)
#endif
#endif
struct ash_later;
typedef struct ash_above { /* a directory a walk is in, and those it is in */
    const struct ash_above *up;
    uint64_t dev, ino; /* 0: links are not followed, so it does not matter */
    size_t len;        /* of its name in c->path */
    int depth;
} ash_above;
struct ash_call { /* one run of a built-in command, see ash_tool.c */
    ash_shell *sh;
    char **argv; /* the operands, once ash_i_opts has taken the options out */
    int argc;
    int st;      /* the exit status so far; ash_i_err makes it bad */
    int bad;     /* 1, or what it is for a wrong command line */
    unsigned o;  /* the options that were there: a bit for each letter of the spec */
    int at;      /* operands ash_i_next went through */
    int utc;     /* for ash_i_date_ns */
    int oerr;    /* E_* once a write to standard output failed */
    ash_buf *path; /* where a walk through a tree is, see ash_i_each */
    const ash_above *above;
    ash_buf out;
    char *oa[16]; /* arguments of options, in the order of the spec */
    ash_in in;
    ash_file *copy; /* what cp writes to */
    const char *name;
    const char *file;   /* what ash_i_next opened */
    const char *cannot; /* how it says that it cannot */
    ash_file *to;       /* where the output goes; NULL: standard output */
    struct ash_later *later;
    jmp_buf env;
};
enum {
    B_STATE = 1,  /* works on the shell itself */
    B_SPAWN = 2,  /* may run other commands */
    B_WRITES = 4, /* changes files: not in a restricted shell */
    B_DECL = 8,   /* its arguments are assignments */
    B_SPECIAL = 16, /* before functions, POSIX 2.14 */
    B_FILES = 32  /* looks at files: not in a sandbox */
};
typedef struct ash_bi { /* only its address and flags are for others */
    uint16_t name, flags;
} ash_bi;
const char *ash_i_bi_name(const ash_bi *b);
int ash_i_bi_run(const ash_bi *b, ash_call *c);
const ash_bi *ash_i_builtin(const char *name);
const ash_bi *ash_i_builtin_at(size_t i); /* NULL past the last */
int ash_i_call(ash_shell *sh, const ash_bi *b, int argc, char **argv);

int ash_i_enter(ash_call *c, ash_shell *sh, const ash_bi *b, const ash_host_bi *h, int argc, char **argv); /* runs the one that is not NULL and cleans up */
const ash_host_bi *ash_i_host_builtin(ash_shell *sh, const char *name);

/* These end the call: they do not return. */
ASH_NORETURN void ash_i_quit(ash_call *c, int st);
void ash_i_xtick(ash_call *c, unsigned n); /* ash_i_tick, ash_i_spend; and the end when sh is stopped */
void ash_i_xspend(ash_call *c, size_t n);
ASH_NORETURN void ash_i_xoom(ash_call *c); /* out of memory */
ASH_NORETURN void ash_i_die(ash_call *c, const char *fmt, ...);    /* "name: ...", the status c->bad */
ASH_NORETURN void ash_i_fail(ash_call *c, const char *fmt, ...);   /* the same behind "file: line 3: ", for the shell's own */
ASH_NORETURN void ash_i_misuse(ash_call *c, const char *fmt, ...); /* the same (fmt may be NULL), then where the help is */
void ash_i_operands(ash_call *c); /* there are some, or that is misuse */
/* And these when they fail: the ones with an x, input and output. */
void ash_i_later(ash_call *c, void (*fn)(void *), void *p); /* fn(p) when the call ends, however it does */
void *ash_i_xnew(ash_call *c, size_t n); /* zeroed, good to the end of the command */
char *ash_i_xdup(ash_call *c, const char *s, size_t n);
char *ash_i_xcopy(ash_call *c, const char *s);
char *ash_i_xfmt(ash_call *c, const char *fmt, ...);
ash_buf *ash_i_xbuf(ash_call *c); /* freed at the end of the call */
char *ash_i_xstr(ash_call *c, ash_buf *b);
void ash_i_xgrow(ash_call *c, void *v, size_t n, size_t each); /* v: the address of an array of n that gets one more */
uint64_t ash_i_xsize(ash_call *c, const char *s, const char *what); /* a number of the command line, 10k allowed */
ash_file *ash_i_xopen(ash_call *c, const char *path, int how); /* NULL: a message was given */

int ash_i_err(ash_call *c, const char *fmt, ...); /* "name: ...", newline added; always c->bad */
int ash_i_err_at(ash_call *c, const char *what, int e); /* "name: what: No such file or directory" */
int ash_i_err_line(ash_call *c, const char *fmt, ...); /* the same behind "file: line 3: ", for the shell's own */

/* what is formatted goes to c->out; ash_i_more, ash_i_line, ash_i_fill and ash_i_out pass it on when it is a lot */
#define ash_i_outs(c, s) ((void)ash_i_puts(&(c)->out, s))
#define ash_i_outc(c, ch) ((void)ash_i_putc(&(c)->out, ch))
#define ash_i_outf(c, ...) ash_i_fmt(&(c)->out, __VA_ARGS__)
void ash_i_out(ash_call *c, const void *p, size_t n);
void ash_i_more(ash_call *c);
int ash_i_flush(ash_call *c); /* all of it, now; 0 or E_* */
int ash_i_is_out(ash_call *c, ash_file *f);
int ash_i_color(ash_call *c, const char *when); /* what --color=WHEN means here (NULL: it was not given): 1 or 0 */
void ash_i_paint(ash_call *c, const char *how, const char *s, size_t n); /* s to c->out, in the color how ("1;31"; NULL: none) */
size_t ash_i_budget(const ash_call *c);         /* bytes a tool may hold at once: what max_untrusted_alloc_bytes says */

/* Options as GNU has them: anywhere among the operands, combined, long names; --help is answered. spec: a
 * letter each, its bit in the result by its place. Behind it, for its argument in c->oa (in that order):
 * x:  needs one, the last counts    x+  needs one, all are kept as lines    x?  may have one attached ("" if not)
 * x@  a file, its lines go where those of the option in front of it go      #:  -5 and the like
 * (xyz)  the last of them counts    ^  in front: options end at the first operand    -  behind that: -5 is one
 * longs: "name=x,other=y"; letters below 32 have no short form. The operands are c->argv[0..c->argc) then. */
unsigned ash_i_opts(ash_call *c, const char *spec, const char *longs);
void ash_i_usage(ash_call *c);

int ash_i_next(ash_call *c); /* opens the next operand as c->in, standard input when there is none; 0: that was all */
int ash_i_line(ash_in *in, char **s, size_t *n); /* 1 (n without the delimiter), 0 at the end or in->err */
int ash_i_fill(ash_in *in);                      /* more bytes behind in->n; 0 at the end or in->err */
int ash_i_in_open(ash_call *c, ash_in *in, const char *path); /* "-": standard input; 0 or E_* */
void ash_i_in_close(ash_in *in);                              /* gives back what was not used */
ash_in *ash_i_xin(ash_call *c, const char *path);             /* another one besides c->in */
int ash_i_read_all(ash_call *c, const char *path, ash_buf *b); /* a whole file; 0 or E_* */
ash_buf *ash_i_slurp(ash_call *c, const char *path);          /* the same, or the end */

/* a file next to its target that takes its place when complete; NULL: a message was given */
typedef struct ash_new {
    ash_shell *sh;
    ash_file *f;
    char *tmp;
    const char *path;
} ash_new;
ash_new *ash_i_new_open(ash_call *c, const char *path, unsigned mode);
void ash_i_new_done(ash_call *c, ash_new *w); /* without it: thrown away at the end of the call */

/* ------------------------------------------------------------------ regular expressions (ash_regex.c) */

enum { RE_ERE = 1, RE_ICASE = 2, RE_LITERAL = 4, RE_WORD = 8, RE_LINE = 16, RE_MULTILINE = 32, RE_NOSUB = 64, RE_LENIENT = 128 /* as grep: a{ and a) are text */, RE_LINES = 256 /* one pattern a line */, RE_START = 512 /* only where the text begins */,
       RE_RUST = 1024 /* the first way that matches, not the longest; *? the shortest first; M_RUST */, RE_ESC = 2048 /* M_ESC */ };
enum { RE_GROUPS = 32 }; /* that are told, with 0 for all of it */
typedef struct ash_re ash_re;
/* NULL: *err says why ("out of memory" too) */
ash_re *ash_i_re_new(const char *pat, size_t n, int flags, const char **err);
void ash_i_re_free(ash_re *re);
int ash_i_re_groups(const ash_re *re);
int ash_i_re_text(const ash_re *re); /* it is a fixed text: many lines may be searched at once */
/* fn gets texts, one of which is in every match. 2: a match is just one of them, the first that fits; 0: there are
 * matches without any (fn may have been called); -1: out of memory */
int ash_i_re_texts(ash_re *re, void (*fn)(void *ctx, const char *s, size_t n), void *ctx);
/* The leftmost longest match in s[0..n) from `from` on; what is before counts for ^ \b \<. cap (may be
 * NULL) takes 2 * RE_GROUPS offsets, -1 for groups not taken. 1, 0, or -1: out of memory or too many steps. */
int ash_i_re_exec(ash_re *re, const char *s, size_t n, size_t from, ptrdiff_t *cap);
uint32_t ash_i_re_cost(ash_re *re); /* what it took since this was asked last, for ash_i_tick */
ash_re *ash_i_xre(ash_call *c, const char *pat, size_t n, int flags, const char **err); /* freed at the end of the call. err NULL: a message and the end instead */
extern const uint32_t ash_i_re_max_steps; /* backtracking for \1 in a pattern, per call */

/* ------------------------------------------------------------------ the system (ash_os.c) */

typedef struct ash_stat {
    char type; /* f d l p s c b */
    uint32_t mode; /* permissions, with 07000 */
    uint64_t size, dev, ino, nlink, blocks; /* blocks of 512 bytes */
    uint32_t uid, gid;
    int64_t mtime, atime, ctime, btime; /* nanoseconds since 1970 */
} ash_stat;
typedef struct ash_dir ash_dir;
typedef struct ash_ent {
    const char *name;
    char type;    /* 0: not known */
    int has_stat; /* Windows: st came with it (no dev, ino, nlink) */
    ash_stat st;
} ash_ent;
enum { HOW_READ = 1, HOW_WRITE = 2, HOW_CREATE = 4, HOW_TRUNC = 8, HOW_APPEND = 16, HOW_EXCL = 32 };

/* paths are relative to the shell's directory; Windows: /d/x, D:/x, D:\x, /tmp, any length */
int ash_i_open(ash_shell *sh, const char *path, int how, unsigned mode, ash_file **f);
int ash_i_stat(ash_shell *sh, const char *path, int follow, ash_stat *st);
int ash_i_dir_open(ash_shell *sh, const char *path, ash_dir **d);
int ash_i_dir_next(ash_dir *d, ash_ent *e); /* 1, 0 at the end, -1: out of memory */
void ash_i_dir_close(ash_dir *d);
int ash_i_unlink(ash_shell *sh, const char *path);
int ash_i_rmdir(ash_shell *sh, const char *path);
int ash_i_mkdir(ash_shell *sh, const char *path, unsigned mode);
int ash_i_rename(ash_shell *sh, const char *from, const char *to);
int ash_i_symlink(ash_shell *sh, const char *target, const char *path);
int ash_i_link(ash_shell *sh, const char *from, const char *path);
int ash_i_readlink(ash_shell *sh, const char *path, ash_buf *b);
int ash_i_chmod(ash_shell *sh, const char *path, unsigned mode);
int ash_i_utimes(ash_shell *sh, const char *path, int64_t atime, int64_t mtime); /* INT64_MIN: leave it */
int ash_i_access(ash_shell *sh, const char *path, int how); /* 4 read, 2 write, 1 run: 1 or 0 */
int ash_i_absolute(ash_shell *sh, const char *path, ash_buf *b); /* against the shell's directory, . and .. taken out by name */
int ash_i_native(ash_shell *sh, const char *path, ash_buf *b);   /* as a program of this system wants it */
int ash_i_is_abs(const char *path);
size_t ash_i_root_len(const char *path); /* "/", "D:/", "//host/share/" in front */
int ash_i_cwd(ash_buf *b);
int ash_i_tmpdir(ash_shell *sh, ash_buf *b);

int ash_i_os_read(ash_shell *sh, ash_file *f, void *p, size_t n, size_t *got);
int ash_i_os_write(ash_shell *sh, ash_file *f, const void *p, size_t n); /* E_INTR: it would wait and sh was stopped */
void ash_i_os_close(ash_os h);
int ash_i_os_seek(ash_os h, int64_t off, int whence, int64_t *at);
int ash_i_os_pipe(ash_os *r, ash_os *w);
int ash_i_os_null(ash_os *h);
void ash_i_os_kind(ash_file *f); /* fills in seek, tty, pipe */
int ash_i_os_peek(ash_os h, void *p, size_t n, size_t *got); /* what a pipe holds, left in it; E_NOTSUP on POSIX */
int ash_i_os_fstat(ash_file *f, ash_stat *st);
int ash_i_ready(ash_file *f); /* 1: a read would not wait; -1 on Windows: a line is being typed */
int ash_i_is_pipe(ash_file *f, ash_os *os); /* of the system, with nothing given back; no more can be */
int ash_i_os_ready(ash_file *f);
int ash_i_typed(const void *event); /* Windows: what a key of a console gives */
/* A terminal for one `read` at a time, which gives it back whatever happens. how: 2 shows nothing of what is typed, | 1 has
 * it before a line is complete (Windows: only with 2); 0: as it was before; -4: that, and what was typed and not read is
 * gone, so that half a password does not turn up at the next prompt. 0 or E_*, then there is nothing to give back; E_BUSY:
 * somebody else has it */
int ash_i_quiet(ash_file *f, int how);
unsigned ash_i_umask(int set); /* of the process; negative: only tells it */
int ash_i_std(int i, ash_os *h);
int ash_i_random(void *p, size_t n);

int ash_i_which(ash_shell *sh, const char *name, ash_buf *b); /* 0; E_NOENT, E_ACCES */
/* std: what the program gets as 0, 1, 2 (NULL: nothing) */
int ash_i_spawn(ash_shell *sh, const char *exe, char **argv, char **env, ash_file *const *fd, ash_proc *p);
int ash_i_proc_wait(ash_shell *sh, ash_proc *p, int *status); /* takes it off the list ash_i_spawn put it on */
void ash_i_let_go(ash_fam *fam); /* programs in the background outlive this process */
void ash_i_proc_kill(const ash_proc *p, int sig); /* and what it started */
void ash_i_sweep(ash_fam *fam, int end);           /* what is left of programs that ended, see ash_fam: ends it, or lets it go on */
int ash_i_kill_pid(int64_t pid, int sig);
void ash_i_unblock(ash_fam *fam, ash_token *t);

int64_t ash_i_now(void);  /* nanoseconds since 1970 */
int64_t ash_i_mono(void); /* nanoseconds */
int64_t ash_i_until(int64_t ns); /* so much later, at most INT64_MAX / 2 */
int64_t ash_i_cpu(void);  /* nanoseconds this process has run */
int ash_i_sleep(ash_shell *sh, int64_t ns); /* 0, or stopped */
#define NS_IN_S INT64_C(1000000000)
typedef struct ash_tm {
    int64_t year;
    int mon, day, hour, min, sec, wday, yday; /* mon 1 to 12, yday from 0 */
    int off; /* seconds east */
    char zone[32];
} ash_tm;
void ash_i_tm(ash_shell *sh, int64_t t, int utc, ash_tm *tm);
int ash_i_untm(ash_shell *sh, const ash_tm *tm, int utc, int64_t *ns); /* off is taken off, too; 0: years 1678 to 2261 only */
int64_t ash_i_getpid(int which); /* 0: this process, 1: its parent, 2: the user, 3: the group */
void ash_i_uname(char part, ash_buf *b); /* s n r v m o */
int ash_i_user(uint32_t id, int group, ash_buf *b); /* 0 when there is a name */
int ash_i_nproc(void);
int ash_i_columns(ash_file *f);
int ash_i_exe_script(ash_shell *sh, const char *exe, ash_buf *interp); /* what follows #!; 1, or 0 */
char **ash_i_os_environ(ash_arena *a);
int ash_i_block_pipe_signal(void *saved, int on);
/* printf: the flags as bits; text (its first bytes, sign, stay in front of zeros), a whole number (t is for the work) */
enum { P_LEFT = 1, P_ZERO = 2, P_PLUS = 4, P_SPACE = 8, P_ALT = 16 };
int ash_i_printf_flag(int c); /* which of them; 0: it is none */
void ash_i_padded(ash_buf *o, const char *s, size_t n, int64_t width, int how, size_t sign);
void ash_i_whole(ash_buf *o, ash_buf *t, int conv, uint64_t u, int down, int how, int64_t width, int64_t prec);
void ash_i_percent(ash_buf *b, int conv, int how, int64_t width, int64_t prec); /* %-8.3f */
int ash_i_double(ash_buf *b, const char *fmt, const char *s); /* printf %f and its like; 0, or the number is bad */
double ash_i_strtod(const char *s, const char **end); /* as the C library has it; end may be NULL */
void ash_i_put_real(ash_buf *b, const char *fmt, double v); /* fmt: one conversion of the kind %.17g, checked by the caller */
int ash_i_signo(int t);
int ash_i_program(ash_buf *b);    /* the file of this program: 0 or E_* */
int ash_i_login_name(ash_buf *b); /* the user's; the same */
size_t ash_i_exe_name(ash_shell *sh, const char *path, const ash_ent *e); /* how much of e->name is a command's name, 0: it is none */

/* shared by the tools */
int ash_i_test1(ash_shell *sh, int op, const char *s);
int ash_i_test2(ash_shell *sh, const char *op, const char *a, const char *b, int *err);
void ash_i_date(ash_buf *b, const char *fmt, const ash_tm *tm, int64_t t);
int ash_i_when(ash_shell *sh, const char *s, int utc, int64_t *ns); /* what date -d takes: 1, else 0 */
void ash_i_modestr(const ash_stat *st, char s[11]);
int ash_i_mode(const char *s, unsigned old, int dir, unsigned mask, unsigned *mode); /* 0, or not a mode */
void ash_i_human(ash_buf *b, uint64_t v);
const char *ash_i_base(const char *path);
/* the entries of a directory by name, without . and .., in sh->mem; 0 or E_* */
int ash_i_dir_list(ash_call *c, const char *path, ash_ent ***v, size_t *n);
/* fn for each of them in the directory c->path ("": .), which has its name at the end meanwhile; 0 or E_*.
 * s: what it is, for ash_i_loop; NULL where no link is followed */
int ash_i_each(ash_call *c, const ash_stat *s, void (*fn)(void *ctx, const ash_ent *e), void *ctx);
int ash_i_into(ash_above *a, const ash_above **top, const ash_stat *s, size_t len); /* a goes on top; E_NAMETOOLONG: ASH_MAX_TREE_DEPTH */
const ash_above *ash_i_loop(const ash_above *a, const ash_stat *s); /* the one that s is again, or NULL */
void ash_i_set_path(ash_call *c, const char *name);
void ash_i_push_name(ash_buf *b, const char *name); /* with a / between when it is needed */
void ash_i_date_ns(ash_call *c, ash_buf *b, const char *fmt, int64_t ns); /* local time */
const char *ash_i_nth(const char *list, int i); /* of texts that each end in a NUL */
int ash_i_index(const char *list, const char *s, size_t n); /* -1: it is not one of them */
int ash_i_chdir(ash_shell *sh, const char *dir); /* 0 or E_* */
int ash_i_apart(ash_call *c, const char *dir, int argc, char **argv, int no_input); /* runs a command in a context of its own, in dir unless NULL */
char *ash_i_replace(ash_call *c, char *s, const char *what, const char *by); /* everywhere in s; s itself when it is not there */
int ash_i_trap_no(const char *name); /* T_* of TERM, SIGTERM or 15; -1 */
int ash_i_listed(ash_call *c, const char *pats, const char *name, int whole); /* it matches one of the patterns, one a line; whole: with its directory, too */
int ash_i_filevercmp(const char *a, size_t an, const char *b, size_t bn);
int ash_i_mktemp(ash_shell *sh, const char *tmpl, int dir, int dry, ash_buf *out);
int ash_i_realpath(ash_shell *sh, const char *path, int missing, ash_buf *out); /* links followed; missing 0: it must exist, 1: all but the last, 2: need not */
int ash_i_to_num(const char *s, int64_t *v); /* as printf reads it: 0x1f, 017, 'c; 0, 1 when something is behind it, 2 out of range */

/* ------------------------------------------------------------------ lines from a terminal (ash_edit.c) */

enum { KEY_END = -1, KEY_NONE = -2 };
typedef struct ash_term {
    void *ctx;
    int (*key)(void *ctx, int ms); /* the next byte; KEY_END; KEY_NONE: none in ms (negative: for ever), or it has another size now */
    void (*show)(void *ctx, const char *s, size_t n);
    void (*size)(void *ctx, int *cols, int *rows);
    int (*raw)(void *ctx, int on); /* 1: every key is ours; 0: as it was before; 2: the shell begins. 0, or it cannot */
} ash_term;
ash_edit *ash_i_edit_new(ash_shell *sh, const ash_term *t); /* it is what sh->fam->reader reads from then; NULL: no memory */
void ash_i_edit_free(ash_edit *e);
int ash_i_edit_line(ash_shell *sh, void *edit, ash_buf *b, int more);
void ash_i_visit(ash_shell *sh); /* sh->cwd is where the user went, for z */
int ash_i_mkdirs(ash_shell *sh, const char *path, unsigned mode); /* with those above it; 0 or E_* */

/* ------------------------------------------------------------------ the program (ash_start.c) */

void ash_i_start(ash_shell *sh, int how); /* START_*: the environment of a portable root, the start-up files */
enum { ASH_EXEC_OUTPUT = 1 << 20, ASH_EXEC_OUTPUT_MOST = 16 << 20 };
ash_exec *ash_i_exec_new(ash_shell *sh, size_t max, int64_t ms); /* NULL: out of memory, or no thread */
int ash_i_exec_end(ash_exec *x, int st, void (*put)(void *, const char *, size_t), void *ctx);
void ash_i_exec_free(ash_exec *x);

const char *ash_i_list_next(const char *p, const char **s, size_t *n); /* of a PATH: the entry at p; returns what is behind it, or NULL */

#define BUILTINS(X) \
    X(true) X(false) X(break) X(return) X(eval) X(source) X(exec) X(declare) X(unset) X(shift) X(set) X(shopt) X(getopts) X(let) \
    X(cd) X(pwd) X(umask) X(read) X(trap) X(wait) X(jobs) X(kill) X(times) X(command) X(builtin) X(hash) X(echo) X(printf) X(test) X(help) \
    X(which) X(env) X(timeout) X(xargs) X(sleep) X(date) X(uname) X(nproc) X(id) X(seq) X(yes) X(expr) \
    X(ls) X(find) X(cp) X(mv) X(rm) X(mkdir) X(rmdir) X(touch) X(ln) X(chmod) X(stat) X(mktemp) X(realpath) X(readlink) X(dirname) X(basename) X(du) \
    X(cat) X(head) X(tail) X(wc) X(grep) X(sed) X(sort) X(uniq) X(cut) X(tr) X(tee) X(diff) X(cmp) X(tac) \
    X(sha256sum) X(blake3sum) X(crc32) X(gzip) X(zstd) \
    X(rg) X(jq) X(awk) X(tar) X(unzip) X(clear) X(alias) X(history) X(z)
#define X(n) int ash_i_bi_##n##_(ash_call *c);
BUILTINS(X)
#undef X

#endif /* ASH_INTERNAL_H */
