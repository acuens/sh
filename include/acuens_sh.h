/*
 * acuens_sh.h - acuens/sh: a POSIX shell with the everyday Bash 3.2 additions and nearly seventy
 * tools (ls, find, grep, sed, sort, cp, rg, jq, awk, tar, gzip, zstd, ...) built in, in pure C99.
 * Pipelines of built-in tools run inside the process: no fork, no CreateProcess.
 *
 *     ash_shell *sh;
 *     if (!ash_open(&sh, NULL)) {
 *         int status = ash_eval(sh, "find . -name '*.c' | wc -l", ASH_NTS);
 *         ash_close(sh);
 *     }
 *
 * No global state: any number of shells may live side by side, each with its own variables,
 * functions, directory and files; the directory and the files of the process are never changed.
 * One shell is used by one thread at a time (ash_cancel: by any). The stages of a pipeline and
 * background jobs run on threads of the library, so the functions of an ash_io and built-ins added
 * by the host may be called from those: calls for one ash_io never overlap.
 *
 * MIT License. https://github.com/acuens/sh
 */
#ifndef ACUENS_SH_H
#define ACUENS_SH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ASH_VERSION "1.1.0"
#define ASH_SCHEMA "acuens-sh/1"
#define ASH_NTS ((size_t)-1) /* a length: the text ends at its NUL */

enum {
    ASH_OK = 0,
    ASH_ERR = -1,
    ASH_ERR_ARG = -2,       /* a bad argument */
    ASH_ERR_NOMEM = -3,     /* out of memory */
    ASH_ERR_LIMIT = -4,     /* max_steps was reached */
    ASH_ERR_CANCELLED = -5, /* ash_cancel */
    ASH_ERR_IO = -6         /* a script could not be read */
};

/* Limits that hold whatever the options say. */
#define ASH_MAX_CALL_DEPTH 64                       /* functions, eval and source inside each other */
#define ASH_MAX_PARSE_DEPTH 64                      /* compound commands and substitutions inside each other */
#define ASH_MAX_TREE_DEPTH 256                      /* directories inside each other, for all that walks through them */
#define ASH_MAX_EXPAND_BYTES ((size_t)32 << 20)     /* one command's expanded words, one $(...) */
#define ASH_MAX_PIPE_BYTES ((size_t)64 << 20)       /* buffered in all pipes of a shell together; then writers wait */

enum {
    ASH_RESTRICTED = 1, /* built-ins that only read, and programs on the allow list; no output to files */
    ASH_SANDBOX = 2     /* ASH_RESTRICTED, and no file system, no program, no waiting at all */
};

typedef struct ash_opts {
    unsigned flags;            /* ASH_RESTRICTED, ASH_SANDBOX */
    uint64_t max_steps;        /* commands, loop rounds and KiB of data and text; 0: no limit */
    size_t max_expand_bytes;   /* at most ASH_MAX_EXPAND_BYTES */
    size_t max_pipe_bytes;     /* at most ASH_MAX_PIPE_BYTES */
    const char *const *allow;  /* ASH_RESTRICTED: names of programs that may run all the same, NULL at the end */
    const char *const *env;    /* "NAME=value", NULL at the end; NULL: the environment of the process */
    const char *arg0;          /* $0 and the name in messages; NULL: "acuens-sh" */
    const char *cwd;           /* NULL: the directory of the process */
} ash_opts;

typedef struct ash_shell ash_shell;

const char *ash_version(void);
const char *ash_strerror(int code);

void ash_opts_init(ash_opts *o);
int ash_open(ash_shell **sh, const ash_opts *o); /* o NULL: the defaults */
void ash_close(ash_shell *sh);                   /* runs a trap on EXIT that has not run, ends background jobs */

/* Both give the exit status, 0 to 255 (a syntax error: 2), or a negative error. Variables, functions
 * and options stay for the next call. */
int ash_eval(ash_shell *sh, const char *text, size_t n);
int ash_eval_file(ash_shell *sh, const char *path);

int ash_set_args(ash_shell *sh, int argc, const char *const *argv); /* $1, $2, ... */
int ash_set_var(ash_shell *sh, const char *name, const char *value, int exported);
const char *ash_get_var(ash_shell *sh, const char *name); /* NULL: not set; good until the next call */
int ash_last_status(const ash_shell *sh);
int ash_exited(const ash_shell *sh); /* the last ash_eval ended in `exit` */
/* what the end of a script does: the trap on EXIT, then waits for background jobs that run in the
 * process; the final exit status. Once; ash_close does the first half where it was not called. */
int ash_finish(ash_shell *sh);
/* from any thread: whatever runs stops soon, background jobs and programs, too; then ash_eval gives ASH_ERR_CANCELLED */
void ash_cancel(ash_shell *sh);

/* Input and output of the host's own: memory, a socket, a window. */
typedef struct ash_io {
    void *ctx;
    ptrdiff_t (*read)(void *ctx, void *buf, size_t n);          /* standard input: bytes, 0 at the end, negative: an error; NULL: empty */
    int (*write)(void *ctx, int fd, const void *buf, size_t n); /* fd 1 or 2; not 0: the writer ends as on a closed pipe; NULL: discarded */
} ash_io;
int ash_set_io(ash_shell *sh, const ash_io *io); /* NULL: the files of the process again */

/* The usual case: input from memory, both outputs into memory. Zero it, set in and in_n, and max
 * (bytes of output, 0: 64 MiB); free the outputs with ash_mem_free. Outputs end in a NUL not counted. cut: some
 * output is missing, there was more than max or no memory for it. */
typedef struct ash_mem {
    const char *in;
    size_t in_n, in_at, max;
    char *out, *err;
    size_t out_n, err_n, out_cap, err_cap;
    int cut;
} ash_mem;
void ash_io_memory(ash_io *io, ash_mem *m);
void ash_mem_free(ash_mem *m);

/* Commands of the host's own. fn returns the exit status; argv[0] is the name. */
typedef struct ash_call ash_call;
typedef int (*ash_builtin_fn)(ash_call *c, int argc, char **argv, void *user);
int ash_register_builtin(ash_shell *sh, const char *name, ash_builtin_fn fn, void *user);
ptrdiff_t ash_call_read(ash_call *c, void *buf, size_t n);       /* standard input, pipes and redirections included; 0: the end */
int ash_call_write(ash_call *c, const void *buf, size_t n);      /* standard output; not 0: nobody reads, return */
int ash_call_error(ash_call *c, const void *buf, size_t n);      /* standard error */
ash_shell *ash_call_shell(ash_call *c);                          /* for ash_get_var, ash_set_var */

/* known answers of every part, one line each into report (may be NULL); 0: all passed */
int ash_selftest(char *report, size_t cap);

#ifdef __cplusplus
}
#endif
#endif /* ACUENS_SH_H */
