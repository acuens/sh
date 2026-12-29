/*
 * ash_os.c - everything that asks the system: files by UTF-8 path, directories, programs, threads,
 * clocks. Windows: kernel32 and the UCRT, \\?\ paths of any length, every program in a job object of
 * its own. Linux, macOS: POSIX 2008, posix_spawn. The directory of the process is never changed.
 */
#include "ash_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#if ASH_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <winioctl.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

#define NS 1000000000

/* ------------------------------------------------------------------ paths, both systems */

#if ASH_WIN
static void slashes(ash_buf *b) {
    size_t i;
    for (i = 0; i < b->n; i++)
        if (b->p[i] == '\\') b->p[i] = '/';
}
#define IS_SEP(c) ((c) == '/' || (c) == '\\')
#else
#define IS_SEP(c) ((c) == '/')
#endif

static void nap(int64_t ns);
/* Whatever may wait in the system is on a list meanwhile, with what it takes to end that: see ash_i_unblock. */
static void hold(ash_shell *sh, ash_blocked *b, void *what) {
    b->what = what, b->tok = sh->tok;
    ash_i_lock(&sh->fam->m);
    b->next = sh->fam->blocked;
    sh->fam->blocked = b;
    ash_i_unlock(&sh->fam->m);
}
static void *let_go(ash_shell *sh, ash_blocked *b) {
    ash_blocked **at;
    ash_i_lock(&sh->fam->m);
    for (at = &sh->fam->blocked; *at != b; at = &(*at)->next) {
    }
    *at = b->next;
    ash_i_unlock(&sh->fam->m);
    return b->what;
}

size_t ash_i_root_len(const char *p) {
#if ASH_WIN
    if (IS_ALPHA(p[0]) && p[1] == ':') return IS_SEP(p[2]) ? 3 : 2;
    if (IS_SEP(p[0]) && IS_SEP(p[1]) && p[2] && !IS_SEP(p[2])) {
        size_t i = 2;
        while (p[i] && !IS_SEP(p[i])) i++;
        if (p[i]) i++;
        while (p[i] && !IS_SEP(p[i])) i++;
        return p[i] ? i + 1 : i;
    }
#endif
    return IS_SEP(p[0]) ? 1 : 0;
}
int ash_i_is_abs(const char *p) { return ash_i_root_len(p) > 0; }

/* n bytes of p, its components, behind what b holds; `root` bytes of b stay */
static void walk_path(ash_buf *b, size_t root, const char *p, size_t n) {
    const char *const end = p + n;
    for (; p < end; p += n) {
        while (p < end && IS_SEP(*p)) p++;
        for (n = 0; p + n < end && !IS_SEP(p[n]); n++) {
        }
        if (n == 2 && p[0] == '.' && p[1] == '.') {
            while (b->n > root && b->p[b->n - 1] != '/') b->n--;
            if (b->n > root) b->n--;
            if (b->p) b->p[b->n] = 0;
        } else if (n && !(n == 1 && p[0] == '.')) {
            if (b->n && b->p[b->n - 1] != '/') ash_i_putc(b, '/');
            ash_i_put(b, p, n);
        }
    }
}
/* where the path starts, in b: the root, or the shell's directory; *root bytes of it are no component */
static int start_of(ash_shell *sh, const char **path, ash_buf *b, size_t *root) {
    const char *p = *path;
    if (!*p) return E_NOENT;
#if ASH_WIN
    if (IS_SEP(p[0]) && IS_SEP(p[1]) && (p[2] == '?' || p[2] == '.') && IS_SEP(p[3])) p += 4;
    *root = 3;
    if ((IS_ALPHA(p[0]) && p[1] == ':') || (IS_SEP(p[0]) && IS_ALPHA(p[1]) && (!p[2] || IS_SEP(p[2])))) {
        ash_i_fmt(b, "%c:/", TO_UPPER(p[p[1] != ':']));
        p += 2;
    } else if (!strncmp(p, "/tmp", 4) && (!p[4] || IS_SEP(p[4]))) {
        const int e = ash_i_tmpdir(sh, b);
        if (e) return e;
        p += 4;
    } else if ((*root = ash_i_root_len(p)) > 1) { /* //host/share */
        ash_i_put(b, p, *root);
        slashes(b);
        p += *root;
        if (b->n && b->p[b->n - 1] == '/') b->p[--b->n] = 0, --*root;
    } else {
        const char *const cwd = sh->cwd ? sh->cwd : "C:/";
        const size_t r = ash_i_root_len(cwd);
        ash_i_put(b, cwd, *root ? r : strlen(cwd));
        *root = r;
    }
#else
    *root = 1;
    ash_i_puts(b, *p != '/' && sh->cwd ? sh->cwd : "/");
#endif
    *path = p;
    return 0;
}
int ash_i_absolute(ash_shell *sh, const char *p, ash_buf *b) {
    size_t root;
    const int e = start_of(sh, &p, b, &root);
    if (e) return e;
    walk_path(b, root, p, strlen(p));
    return b->err ? ash_i_oom(sh), E_NOMEM : 0;
}
int ash_i_realpath(ash_shell *sh, const char *path, int missing, ash_buf *b) {
    ash_buf todo = {0}, link = {0};
    const char *p = path;
    size_t root = 0;
    int e, links = 0;
    b->n = 0;
    if (*p && !ash_i_is_abs(p)) ash_i_fmt(&todo, "%s/%s", sh->cwd, p), p = ash_i_str(&todo); /* a link may be in there */
    for (e = start_of(sh, &p, b, &root); !e && !b->err && !todo.err;) {
        const size_t was = b->n;
        size_t n = 0;
        while (IS_SEP(*p)) p++;
        while (p[n] && !IS_SEP(p[n])) n++;
        if (!n) break;
        walk_path(b, root, p, n);
        p += n;
        if (b->n <= was) continue; /* . and .. */
        link.n = 0;
        e = ash_i_readlink(sh, ash_i_str(b), &link);
        if (e == E_INVAL || ((e == E_NOENT || e == E_NOTDIR) && (missing == 2 || (missing == 1 && e == E_NOENT && !p[strspn(p, "/")])))) { /* no link; not there */
            e = 0;
        } else if (!e) {
            ash_buf t = todo;
            ash_i_fmt(&link, "/%s", p);
            todo = link, link = t;
            p = ash_i_str(&todo);
            b->n = ash_i_is_abs(p) ? 0 : was;
            if (b->p) b->p[b->n] = 0;
            if (!b->n) e = start_of(sh, &p, b, &root);
            if (++links > 40) e = E_LOOP;
        }
    }
    if (b->err || todo.err || link.err) ash_i_oom(sh), e = E_NOMEM;
    ash_i_bfree(&todo);
    ash_i_bfree(&link);
    return e;
}

/* the next element of a list like $PATH: on Windows, too, colons between /d/x and D:/x, or semicolons */
const char *ash_i_list_next(const char *p, const char **s, size_t *n) {
    size_t i = ASH_WIN && IS_ALPHA(p[0]) && p[1] == ':' && IS_SEP(p[2]) ? 2 : 0;
    i += strcspn(p + i, ASH_WIN ? ":;" : ":");
    *s = p, *n = i;
    return p[i] ? p + i + 1 : NULL;
}

/* a name of /dev that a shell knows by itself: the kind of file, or -1; *fd for /dev/fd/N */
#if ASH_WIN
ASH_TABLE(char) DEV[] = "stdin\0stdout\0stderr\0null\0zero\0random\0urandom\0";
#else
ASH_TABLE(char) DEV[] = "stdin\0stdout\0stderr\0null\0"; /* the others are there */
#endif
static int dev_kind(const char *p, int *fd) {
    int k;
    *fd = -1;
#if ASH_WIN
    if ((p[0] | 32) == 'n' && (p[1] | 32) == 'u' && (p[2] | 32) == 'l' && !p[3]) return F_NULL;
#endif
    if (strncmp(p, "/dev/", 5)) return -1;
    p += 5;
    k = ash_i_index(DEV, p, strlen(p));
    if (k > 2) return k == 3 ? F_NULL : k == 4 ? F_ZERO : F_RANDOM;
    *fd = k;
    if (!strncmp(p, "fd/", 3) && IS_DIGIT(p[3]) && (!p[4] || (IS_DIGIT(p[4]) && !p[5]))) *fd = p[4] ? (p[3] - '0') * 10 + p[4] - '0' : p[3] - '0';
    return *fd >= 0 ? F_OS : -1;
}

static int open_dev(ash_shell *sh, const char *path, ash_file **f, int *e) {
    int fd;
    const int k = dev_kind(path, &fd);
    if (k < 0) return 0;
    if (fd >= 0) {
        *f = fd < ASH_NFD ? sh->fd[fd] : NULL;
        ash_i_file_ref(*f);
    } else {
        *f = ash_i_file(sh->fam, k);
    }
    *e = *f ? 0 : fd < 0 ? E_NOMEM : E_NOENT;
    return 1;
}

static int closed_off(const ash_shell *sh) { return sh->fam->flags & ASH_SANDBOX; }
static int held(const ash_shell *sh) { return sh->fam->flags & (ASH_RESTRICTED | ASH_SANDBOX); } /* nothing is changed: every way to do it asks this */

enum { U_UNLINK, U_RMDIR, U_MKDIR, U_CHMOD, U_RENAME, U_LINK, U_SYMLINK };
static int path_op(ash_shell *sh, int op, const char *a, const char *b, unsigned mode);
int ash_i_unlink(ash_shell *sh, const char *path) { return path_op(sh, U_UNLINK, path, NULL, 0); }
int ash_i_rmdir(ash_shell *sh, const char *path) { return path_op(sh, U_RMDIR, path, NULL, 0); }
int ash_i_mkdir(ash_shell *sh, const char *path, unsigned mode) { return path_op(sh, U_MKDIR, path, NULL, mode); }
int ash_i_chmod(ash_shell *sh, const char *path, unsigned mode) { return path_op(sh, U_CHMOD, path, NULL, mode); }
int ash_i_rename(ash_shell *sh, const char *from, const char *to) { return path_op(sh, U_RENAME, from, to, 0); }
int ash_i_link(ash_shell *sh, const char *from, const char *path) { return path_op(sh, U_LINK, from, path, 0); }
int ash_i_symlink(ash_shell *sh, const char *target, const char *path) { return path_op(sh, U_SYMLINK, path, target, 0); }

static void now_running(ash_shell *sh, ash_running *r, const ash_proc *p) { /* on the list; whoever stops the token ends it */
    r->p = *p, r->tok = sh->tok;
    ash_i_lock(&sh->fam->m);
    r->next = sh->fam->running;
    sh->fam->running = r;
    if (ash_i_token_why(sh->tok)) ash_i_proc_kill(p, 15);
    ash_i_unlock(&sh->fam->m);
}
static ash_running *not_running(ash_shell *sh, const ash_proc *p) {
    ash_running **at, *r;
    ash_i_lock(&sh->fam->m);
    for (at = &sh->fam->running; (r = *at) != NULL && r->p.pid != p->pid; at = &r->next) {
    }
    if (r) *at = r->next;
    ash_i_unlock(&sh->fam->m);
    return r;
}
static int survived(const ash_proc *p, int end); /* what a program that is gone has started: is there any of it? end it (2), or let go of it (1) */
static void is_gone(ash_shell *sh, ash_running *r) {
    if (r && A_GET(&sh->fam->keep) && survived(&r->p, 0)) {
        ash_i_lock(&sh->fam->m);
        r->next = sh->fam->left, sh->fam->left = r;
        ash_i_unlock(&sh->fam->m);
    } else if (r) {
        survived(&r->p, 1);
        ash_i_free(r);
    }
}
void ash_i_sweep(ash_fam *fam, int end) { /* ends what is left of programs that are gone, or lets it go on */
    ash_running *r, *next;
    ash_i_lock(&fam->m);
    r = fam->left, fam->left = NULL;
    ash_i_unlock(&fam->m);
    for (; r; r = next) {
        next = r->next;
        survived(&r->p, end ? 2 : 1);
        ash_i_free(r);
    }
}
static int code_of(const uint16_t (*t)[2], unsigned e) { /* what the system calls e; the table ends with a 0 */
    while ((*t)[0] && (*t)[0] != e) t++;
    return (*t)[1];
}

#if ASH_WIN
/* ================================================================== Windows */

static int werr(DWORD e) {
    ASH_TABLE(uint16_t) T[][2] = {
        {ERROR_FILE_NOT_FOUND, E_NOENT}, {ERROR_PATH_NOT_FOUND, E_NOENT}, {ERROR_INVALID_DRIVE, E_NOENT}, {ERROR_BAD_NETPATH, E_NOENT},
        {ERROR_BAD_NET_NAME, E_NOENT}, {ERROR_INVALID_NAME, E_NOENT}, {ERROR_BAD_PATHNAME, E_NOENT}, {ERROR_NOT_READY, E_NOENT},
        {ERROR_MOD_NOT_FOUND, E_NOENT}, {ERROR_ACCESS_DENIED, E_ACCES}, {ERROR_CANNOT_MAKE, E_ACCES}, {ERROR_SHARING_VIOLATION, E_BUSY},
        {ERROR_LOCK_VIOLATION, E_BUSY}, {ERROR_BUSY, E_BUSY}, {ERROR_USER_MAPPED_FILE, E_BUSY}, {ERROR_FILE_EXISTS, E_EXIST},
        {ERROR_ALREADY_EXISTS, E_EXIST}, {ERROR_DIR_NOT_EMPTY, E_NOTEMPTY}, {ERROR_DIRECTORY, E_NOTDIR}, {ERROR_NOT_SAME_DEVICE, E_XDEV},
        {ERROR_DISK_FULL, E_NOSPC}, {ERROR_HANDLE_DISK_FULL, E_NOSPC}, {ERROR_BROKEN_PIPE, E_PIPE}, {ERROR_NO_DATA, E_PIPE},
        {ERROR_PIPE_NOT_CONNECTED, E_PIPE}, {ERROR_INVALID_HANDLE, E_BADF}, {ERROR_NOT_ENOUGH_MEMORY, E_NOMEM}, {ERROR_OUTOFMEMORY, E_NOMEM},
        {ERROR_TOO_MANY_OPEN_FILES, E_MFILE}, {ERROR_FILENAME_EXCED_RANGE, E_NAMETOOLONG}, {ERROR_WRITE_PROTECT, E_ROFS},
        {ERROR_PRIVILEGE_NOT_HELD, E_PERM}, {ERROR_BAD_EXE_FORMAT, E_NOEXEC}, {ERROR_EXE_MACHINE_TYPE_MISMATCH, E_NOEXEC},
        {ERROR_CANT_RESOLVE_FILENAME, E_LOOP}, {ERROR_TOO_MANY_LINKS, E_MLINK}, {ERROR_NOT_SUPPORTED, E_NOTSUP}, {ERROR_INVALID_FUNCTION, E_NOTSUP},
        {ERROR_INVALID_PARAMETER, E_INVAL}, {ERROR_OPERATION_ABORTED, E_INTR}, {0, E_IO}};
    return code_of(T, e);
}

static int last(void) { return werr(GetLastError()); }
static int a_dir(const char *s) { return IS_SEP(s[strlen(s) - 1]); } /* a name that ends like one */

/* UTF-8 to UTF-16, `front` characters free in front, in a or to be freed; NULL: *e says why */
static WCHAR *widen(ash_arena *a, const char *s, size_t n, size_t front, int *e) {
    WCHAR *w;
    int k = 0;
    if (n > 1 << 28 || (n && !(k = MultiByteToWideChar(CP_UTF8, 0, s, (int)n, NULL, 0)))) {
        *e = E_INVAL;
        return NULL;
    }
    w = (WCHAR *)(a ? ash_i_anew(a, (front + (size_t)k + 1) * sizeof *w) : ash_i_alloc((front + (size_t)k + 1) * sizeof *w));
    if (!w) {
        *e = E_NOMEM;
        return NULL;
    }
    if (n) MultiByteToWideChar(CP_UTF8, 0, s, (int)n, w + front, k);
    w[front + (size_t)k] = 0;
    return w;
}
static void narrow(ash_buf *b, const WCHAR *w, int n) {
    int k;
    if (n < 0) n = lstrlenW(w);
    if (!n || !(k = WideCharToMultiByte(CP_UTF8, 0, w, n, NULL, 0, NULL, NULL)) || ash_i_room(b, (size_t)k)) return;
    WideCharToMultiByte(CP_UTF8, 0, w, n, b->p + b->n, k, NULL, NULL);
    b->n += (size_t)k;
    b->p[b->n] = 0;
}
static void backslashes(WCHAR *w) {
    for (; *w; w++)
        if (*w == '/') *w = '\\';
}

/* the path as \\?\D:\x\y; tail: more to put behind it */
static WCHAR *wide_path(ash_shell *sh, const char *path, const char *tail, int *e) {
    ash_buf b = {0};
    WCHAR *w = NULL;
    if (closed_off(sh)) {
        *e = E_ACCES;
        return NULL;
    }
    *e = ash_i_absolute(sh, path, &b);
    if (!*e && tail) {
        ash_i_push_name(&b, tail);
        if (b.err) *e = E_NOMEM;
    }
    if (!*e) {
        const int unc = b.n > 1 && b.p[0] == '/' && b.p[1] == '/';
        w = widen(NULL, b.p + unc, b.n - (size_t)unc, unc ? 7 : 4, e);
        if (w) {
            backslashes(w + (unc ? 7 : 4));
            memcpy(w, unc ? L"\\\\?\\UNC" : L"\\\\?\\", (unc ? 7 : 4) * sizeof *w);
        }
    }
    ash_i_bfree(&b);
    if (*e == E_NOMEM) ash_i_oom(sh); /* no answer is not an answer: the script ends here */
    return w;
}

static int64_t from_filetime(FILETIME t) { return ((int64_t)((uint64_t)t.dwHighDateTime << 32 | t.dwLowDateTime) - 116444736000000000) * 100; }
static FILETIME to_filetime(int64_t ns) {
    FILETIME t;
    const uint64_t v = (uint64_t)(ns / 100 + 116444736000000000);
    t.dwLowDateTime = (DWORD)v, t.dwHighDateTime = (DWORD)(v >> 32);
    return t;
}

/* .exe 0, .com 1, .cmd 2, .bat 3: these run by themselves; .sh 4, .py 5; -1 */
ASH_TABLE(char) EXT[] = ".exe\0.com\0.cmd\0.bat\0.sh\0.py\0";
static int ext_of(const char *path) {
    const char *const e = strrchr(ash_i_base(path), '.');
    char t[4];
    size_t i;
    for (i = 0; e && e[i] && i < 4; i++) t[i] = (char)TO_LOWER(e[i]);
    return e && !e[i] ? ash_i_index(EXT, t, i) : -1;
}

/* a: WIN32_FILE_ATTRIBUTE_DATA, or what begins like it */
static void fill_stat(ash_stat *st, const void *a, DWORD tag, const char *name) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    memcpy(&d, a, sizeof d);
    memset(st, 0, sizeof *st);
    st->type = d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && (tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT) ? 'l' : d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? 'd' : 'f';
    st->mode = st->type == 'l' ? 0777 : 0755;
    if (st->type == 'f') {
        if (ext_of(name) < 0) st->mode = 0644;
        if (d.dwFileAttributes & FILE_ATTRIBUTE_READONLY) st->mode &= ~0222u;
        st->size = (uint64_t)d.nFileSizeHigh << 32 | d.nFileSizeLow;
        st->blocks = (st->size + 4095) / 4096 * 8;
    }
    st->nlink = 1;
    st->mtime = st->ctime = from_filetime(d.ftLastWriteTime), st->atime = from_filetime(d.ftLastAccessTime), st->btime = from_filetime(d.ftCreationTime);
}
static int open_w(const WCHAR *w, DWORD access, DWORD how, DWORD flags, HANDLE *h) {
    *h = CreateFileW(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, how, flags, NULL);
    return *h == INVALID_HANDLE_VALUE ? last() : 0;
}
static DWORD attributes(const WCHAR *w) { /* 0: none to be had */
    WIN32_FILE_ATTRIBUTE_DATA d;
    return GetFileAttributesExW(w, GetFileExInfoStandard, &d) ? d.dwFileAttributes : 0;
}
/* what is there already, for anything but its data */
static int open_there(ash_shell *sh, const char *path, DWORD access, DWORD flags, HANDLE *h) {
    int e;
    WCHAR *const w = wide_path(sh, path, NULL, &e);
    if (!w) return e;
    e = open_w(w, access, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | flags, h);
    ash_i_free(w);
    return e;
}

static int stat_handle(HANDLE h, ash_stat *st, const char *name) {
    BY_HANDLE_FILE_INFORMATION i;
    FILE_ATTRIBUTE_TAG_INFO t;
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileInformationByHandle(h, &i)) return last();
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &t, sizeof t)) t.ReparseTag = 0;
    memcpy(&d, &i, sizeof d); /* the same up to the times */
    d.nFileSizeHigh = i.nFileSizeHigh, d.nFileSizeLow = i.nFileSizeLow;
    fill_stat(st, &d, t.ReparseTag, name);
    st->dev = i.dwVolumeSerialNumber, st->ino = (uint64_t)i.nFileIndexHigh << 32 | i.nFileIndexLow, st->nlink = i.nNumberOfLinks;
    return 0;
}

static void device(ash_stat *st, char type) {
    memset(st, 0, sizeof *st);
    st->type = type, st->mode = 0666, st->nlink = 1;
}
int ash_i_stat(ash_shell *sh, const char *path, int follow, ash_stat *st) {
    HANDLE h;
    WCHAR *w;
    int e, fd;
    const int k = dev_kind(path, &fd);
    if (k >= 0) {
        if (fd >= 0) return fd < ASH_NFD && sh->fd[fd] ? ash_i_os_fstat(sh->fd[fd], st) : E_NOENT;
        device(st, 'c');
        return 0;
    }
    e = open_there(sh, path, FILE_READ_ATTRIBUTES, follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT, &h);
    if (!e) {
        e = stat_handle(h, st, path);
        CloseHandle(h);
    } else if ((e == E_ACCES || e == E_BUSY) && (w = wide_path(sh, path, NULL, &e)) != NULL) { /* it may be asked about all the same */
        WIN32_FILE_ATTRIBUTE_DATA d;
        e = GetFileAttributesExW(w, GetFileExInfoStandard, &d) ? 0 : last();
        if (!e) fill_stat(st, &d, 0, path);
        ash_i_free(w);
    }
    if (!e && st->type == 'f' && a_dir(path)) e = E_NOTDIR;
    return e;
}

int ash_i_os_fstat(ash_file *f, ash_stat *st) {
    int e = 0;
    ash_i_lock(&f->m);
    device(st, f->kind == F_NULL || f->tty ? 'c' : 'p');
    if (f->kind == F_OS && f->seek) e = stat_handle((HANDLE)f->os, st, "");
    ash_i_unlock(&f->m);
    return e;
}

int ash_i_access(ash_shell *sh, const char *path, int how) {
    ash_stat st;
    if (ash_i_stat(sh, path, 1, &st)) return 0;
    if (how == 2) return (st.mode & 0200) != 0;
    if (how == 1 && st.type == 'f' && !(st.mode & 0100)) { /* a script says so in its first line */
        ash_buf b = {0};
        const int r = ash_i_exe_script(sh, path, &b);
        const int marked = r && b.n;
        ash_i_bfree(&b);
        return marked;
    }
    return 1;
}

struct ash_dir {
    HANDLE h;
    WIN32_FIND_DATAW d;
    int first;
    ash_buf name;
};
int ash_i_dir_open(ash_shell *sh, const char *path, ash_dir **out) {
    ash_dir *d;
    int e;
    WCHAR *w = wide_path(sh, path, "*", &e);
    *out = NULL;
    if (!w) return e;
    if (!(d = (ash_dir *)ash_i_zalloc(sizeof *d))) {
        ash_i_free(w);
        ash_i_oom(sh);
        return E_NOMEM;
    }
    d->h = FindFirstFileExW(w, FindExInfoBasic, &d->d, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    e = d->h == INVALID_HANDLE_VALUE ? (int)GetLastError() : 0;
    ash_i_free(w);
    if (e && e != ERROR_FILE_NOT_FOUND) { /* that: an empty root */
        ash_stat st;
        ash_i_free(d);
        return !ash_i_stat(sh, path, 1, &st) && st.type != 'd' ? E_NOTDIR : werr((DWORD)e);
    }
    d->first = 1;
    *out = d;
    return 0;
}
int ash_i_dir_next(ash_dir *d, ash_ent *e) {
    if (d->h == INVALID_HANDLE_VALUE) return 0;
    for (;;) {
        const WCHAR *n = d->d.cFileName;
        if (!d->first && !FindNextFileW(d->h, &d->d)) return 0;
        d->first = 0;
        if (n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2]))) continue;
        d->name.n = 0;
        narrow(&d->name, n, -1);
        if (d->name.err) return -1;
        e->name = ash_i_str(&d->name);
        fill_stat(&e->st, &d->d, d->d.dwReserved0, e->name);
        e->type = e->st.type, e->has_stat = 1;
        return 1;
    }
}
void ash_i_dir_close(ash_dir *d) {
    if (!d) return;
    if (d->h != INVALID_HANDLE_VALUE) FindClose(d->h);
    ash_i_bfree(&d->name);
    ash_i_free(d);
}

int ash_i_open(ash_shell *sh, const char *path, int how, unsigned mode, ash_file **f) {
    const DWORD acc = (how & HOW_READ ? GENERIC_READ : 0) | (how & HOW_APPEND ? FILE_APPEND_DATA | SYNCHRONIZE : how & HOW_WRITE ? GENERIC_WRITE : 0);
    const DWORD disp = how & HOW_EXCL ? CREATE_NEW : how & HOW_CREATE ? (how & HOW_TRUNC ? CREATE_ALWAYS : OPEN_ALWAYS) : how & HOW_TRUNC ? TRUNCATE_EXISTING : OPEN_EXISTING;
    HANDLE h;
    WCHAR *w;
    int e, tries;
    (void)mode;
    *f = NULL;
    if (open_dev(sh, path, f, &e)) return e;
    if (how & (HOW_WRITE | HOW_APPEND | HOW_CREATE | HOW_TRUNC) && held(sh)) return E_RESTRICTED;
    if (closed_off(sh)) return E_ACCES;
    if (!strcmp(path, "/dev/tty")) {
        if (open_w(how & HOW_WRITE ? L"CONOUT$" : L"CONIN$", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0, &h)) return E_NOENT;
        return (*f = ash_i_file_os(sh->fam, (ash_os)h, 1)) ? 0 : E_NOMEM;
    }
    if (how & HOW_WRITE && *path && a_dir(path)) return E_ISDIR; /* before there is an empty file */
    if (!(w = wide_path(sh, path, NULL, &e))) return e;
    for (tries = 0;; tries++) { /* a virus scanner may hold a new file for a moment */
        e = open_w(w, acc, disp, FILE_ATTRIBUTE_NORMAL, &h);
        if (e != E_BUSY || tries > 20) break;
        Sleep(10);
    }
    if (e == E_ACCES && attributes(w) & FILE_ATTRIBUTE_DIRECTORY) e = E_ISDIR;
    ash_i_free(w);
    if (e) return e;
    if (a_dir(path)) {
        CloseHandle(h);
        return E_NOTDIR;
    }
    if ((*f = ash_i_file_os(sh->fam, (ash_os)h, 1)) != NULL) return 0;
    if (how & HOW_EXCL) ash_i_unlink(sh, path); /* nobody will know of it */
    return ash_i_oom(sh), E_NOMEM;
}

static int new_symlink(ash_shell *sh, const WCHAR *w, const char *path, const char *target) {
    ash_buf b = {0};
    ash_stat st;
    WCHAR *t;
    DWORD fl = 2; /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */
    int e = E_NOMEM;
    const int abs = ash_i_is_abs(target);
    ash_i_put(&b, path, abs ? 0 : (size_t)(ash_i_base(path) - path));
    ash_i_puts(&b, target);
    if (!b.err && !ash_i_stat(sh, b.p, 1, &st) && st.type == 'd') fl |= 1;
    b.n = 0;
    if (abs) ash_i_absolute(sh, target, &b);
    else ash_i_puts(&b, target);
    if ((t = b.err ? NULL : widen(NULL, b.p, b.n, 0, &e)) != NULL) {
        backslashes(t);
        e = CreateSymbolicLinkW(w, t, fl) ? 0 : last();
        ash_i_free(t);
    }
    ash_i_bfree(&b);
    return e;
}
static int path_op(ash_shell *sh, int op, const char *path, const char *other, unsigned mode) {
    WCHAR *a, *b = NULL;
    DWORD at;
    int e = E_RESTRICTED, tries, ok = 0, dir;
    if (held(sh) || !(a = wide_path(sh, path, NULL, &e))) return e;
    if (other && op != U_SYMLINK && !(b = wide_path(sh, other, NULL, &e))) goto out;
    at = attributes(a); /* none: the call itself will say it */
    dir = (at & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (op == U_SYMLINK) e = new_symlink(sh, a, path, other);
    else if (op == U_UNLINK && dir && !(at & FILE_ATTRIBUTE_REPARSE_POINT)) e = E_ISDIR; /* a link to a directory goes, a directory does not */
    else if (at && !dir && (op == U_RMDIR || (op == U_RENAME && (a_dir(path) || (*other && a_dir(other)))))) e = E_NOTDIR;
    else for (tries = 0;; tries++) { /* a scanner or an indexer may hold it for a moment */
        if (op <= U_RMDIR) {
            if (at & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(a, at & ~(DWORD)FILE_ATTRIBUTE_READONLY);
            ok = dir || op == U_RMDIR ? RemoveDirectoryW(a) : DeleteFileW(a);
        } else if (op == U_MKDIR) {
            ok = CreateDirectoryW(a, NULL);
        } else if (op == U_CHMOD) { /* all there is to a mode here: read-only or not */
            ok = dir || SetFileAttributesW(a, mode & 0200 ? at & ~(DWORD)FILE_ATTRIBUTE_READONLY : at | FILE_ATTRIBUTE_READONLY);
        } else if (op == U_LINK) {
            ok = CreateHardLinkW(b, a, NULL);
        } else {
            ok = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
        }
        e = ok ? 0 : last();
        if (e != E_BUSY && !(e == E_ACCES && (tries < 3 || op == U_RENAME)) && !(e == E_NOTEMPTY && tries < 3)) break;
        if (e == E_ACCES && op == U_RENAME && !tries) {
            const DWORD t = attributes(b);
            if (t & FILE_ATTRIBUTE_DIRECTORY && !RemoveDirectoryW(b) && GetLastError() == ERROR_DIR_NOT_EMPTY) { /* an empty one is replaced */
                e = E_NOTEMPTY;
                break;
            }
            if (!(t & FILE_ATTRIBUTE_DIRECTORY) && t & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(b, t & ~(DWORD)FILE_ATTRIBUTE_READONLY);
        }
        if (tries > 22) break;
        Sleep(tries < 5 ? 2 : 20);
    }
out:
    ash_i_free(a);
    ash_i_free(b);
    return e;
}
int ash_i_readlink(ash_shell *sh, const char *path, ash_buf *b) {
    union point {
        uint8_t b[16384];
        uint16_t h[8192];
        uint32_t w[4096];
    } *u;
    HANDLE h;
    DWORD got = 0;
    int e = open_there(sh, path, 0, FILE_FLAG_OPEN_REPARSE_POINT, &h);
    if (e) return e;
    if (!(u = (union point *)ash_i_alloc(sizeof *u))) {
        CloseHandle(h);
        return ash_i_oom(sh), E_NOMEM;
    }
    e = E_INVAL;
    if (DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, u, sizeof *u, &got, NULL) && got > 20) {
        const int sym = u->w[0] == IO_REPARSE_TAG_SYMLINK;
        const size_t base = sym ? 20 : 16;
        size_t off = u->h[6], len = u->h[7]; /* the print name, else the other */
        if (sym || u->w[0] == IO_REPARSE_TAG_MOUNT_POINT) {
            if (!len) off = u->h[4], len = u->h[5];
            if (base + off + len <= got) {
                const WCHAR *s = (const WCHAR *)(const void *)(u->b + base + off);
                len /= 2;
                if (len > 4 && !memcmp(s, L"\\??\\", 4 * sizeof *s)) s += 4, len -= 4;
                narrow(b, s, (int)len);
                slashes(b);
                e = b->err ? ash_i_oom(sh), E_NOMEM : 0;
            }
        }
    }
    CloseHandle(h);
    ash_i_free(u);
    return e;
}
int ash_i_utimes(ash_shell *sh, const char *path, int64_t at, int64_t mt) {
    HANDLE h;
    int e;
    FILETIME a = to_filetime(at == INT64_MIN ? 0 : at), m = to_filetime(mt == INT64_MIN ? 0 : mt);
    if (held(sh)) return E_RESTRICTED;
    if ((e = open_there(sh, path, FILE_WRITE_ATTRIBUTES, 0, &h)) != 0) return e;
    if (!SetFileTime(h, NULL, at == INT64_MIN ? NULL : &a, mt == INT64_MIN ? NULL : &m)) e = last();
    CloseHandle(h);
    return e;
}

static int dir_done(ash_buf *b) { /* C:/x */
    slashes(b);
    b->p[0] = (char)TO_UPPER(b->p[0]);
    return 0;
}
int ash_i_cwd(ash_buf *b) {
    WCHAR *w;
    const DWORD n = GetCurrentDirectoryW(0, NULL);
    if (!n || !(w = (WCHAR *)ash_i_alloc((n + 1) * sizeof *w))) return E_NOMEM;
    GetCurrentDirectoryW(n, w);
    narrow(b, w, -1);
    ash_i_free(w);
    if (b->err || !b->n) return E_NOMEM;
    return dir_done(b);
}
int ash_i_tmpdir(ash_shell *sh, ash_buf *b) {
    WCHAR w[MAX_PATH + 2];
    const char *t = ash_i_get(sh, "TEMP");
    if (t && IS_ALPHA(t[0]) && t[1] == ':' && t[2]) {
        ash_i_puts(b, t);
    } else {
        const DWORD n = GetTempPathW(MAX_PATH + 1, w);
        if (!n || n > MAX_PATH) return E_NOENT;
        narrow(b, w, (int)n);
    }
    if (b->err) return E_NOMEM;
    while (b->n > 3 && IS_SEP(b->p[b->n - 1])) b->p[--b->n] = 0;
    return dir_done(b);
}

/* ------------------------------------------------------------------ handles */

int ash_i_std(int i, ash_os *h) {
    HANDLE x = GetStdHandle(STD_INPUT_HANDLE - (DWORD)i); /* and output, and error */
    if (!x || x == INVALID_HANDLE_VALUE) return E_BADF;
    *h = (ash_os)x;
    return 0;
}
void ash_i_os_close(ash_os h) { CloseHandle((HANDLE)h); }
void ash_i_os_kind(ash_file *f) {
    DWORD m;
    const DWORD t = GetFileType((HANDLE)f->os);
    f->seek = t == FILE_TYPE_DISK, f->pipe = t == FILE_TYPE_PIPE;
    f->tty = t == FILE_TYPE_CHAR && GetConsoleMode((HANDLE)f->os, &m);
}
int ash_i_os_seek(ash_os h, int64_t off, int whence, int64_t *at) {
    LARGE_INTEGER o, n;
    o.QuadPart = off;
    if (!SetFilePointerEx((HANDLE)h, o, &n, whence == 0 ? FILE_BEGIN : whence == 1 ? FILE_CURRENT : FILE_END)) return E_SPIPE;
    *at = n.QuadPart;
    return 0;
}
int ash_i_os_pipe(ash_os *r, ash_os *w) {
    HANDLE a, b;
    if (!CreatePipe(&a, &b, NULL, 65536)) return last();
    *r = (ash_os)a, *w = (ash_os)b;
    return 0;
}
int ash_i_os_null(ash_os *h) {
    HANDLE x;
    const int e = open_w(L"NUL", GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, 0, &x);
    *h = (ash_os)x;
    return e;
}
int ash_i_os_peek(ash_os h, void *p, size_t n, size_t *got) {
    DWORD k = 0;
    if (!PeekNamedPipe((HANDLE)h, p, (DWORD)n, &k, NULL, NULL)) return last();
    *got = k;
    return 0;
}

/* what was typed and nobody has read: n of them, 0 as well when there is no memory */
static INPUT_RECORD *queue(const ash_file *f, DWORD *n, int take) {
    INPUT_RECORD *r = NULL;
    *n = 0;
    GetNumberOfConsoleInputEvents((HANDLE)f->os, n);
    if (*n && (r = (INPUT_RECORD *)ash_i_alloc(*n * sizeof *r)) != NULL) (take ? ReadConsoleInputW : PeekConsoleInputW)((HANDLE)f->os, r, *n, n);
    else *n = 0;
    return r;
}
static int low_half(int c) { return (c & 0xfc00) == 0xdc00; }
static int half_next(const ash_file *f) { /* whether the next key is the other half of a character; it may come a moment later */
    INPUT_RECORD r[8];
    DWORD n = 0, i;
    int c = 0, k;
    for (k = 0; k < 4 && !c; k++) {
        if (k) nap(1000000);
        PeekConsoleInputW((HANDLE)f->os, r, COUNT(r), &n);
        for (i = 0; i < n && !c; i++) c = ash_i_typed(r + i);
    }
    return low_half(c);
}
static int unwake(const ash_file *f, int take) { /* whether the key of wake is in the queue; it is taken out, and the others put back, in their order */
    DWORD n, i, k = 0;
    INPUT_RECORD *const r = queue(f, &n, take);
    for (i = 0; i < n; i++)
        if (ash_i_typed(r + i) != 30 || r[i].Event.KeyEvent.wVirtualKeyCode) r[k++] = r[i];
    if (take && k) WriteConsoleInputW((HANDLE)f->os, r, k, &i);
    ash_i_free(r);
    return k < n;
}
static int read_console(ash_file *f, const ash_blocked *b, char *p, size_t n, size_t *got) {
    WCHAR w[513];
    DWORD k = 0, j = 0, mode = 0;
    int woken, line;
    const DWORD want = (DWORD)MIN((n - (n > 3)) / 3, 512); /* four bytes: one that is in two halves */
    CONSOLE_READCONSOLE_CONTROL c = {sizeof c, 0, 1u << 30, 0}; /* wake: ^^ ends a line, too */
    if (!want) return E_INVAL;
    GetConsoleMode((HANDLE)f->os, &mode);
again:
    line = f->rest || mode & ENABLE_LINE_INPUT;
    if (!ReadConsoleW((HANDLE)f->os, w, want, &k, &c)) return last();
    if (!k) return E_INTR; /* Ctrl-C */
    if (k == want && n > 3 && (w[k - 1] & 0xfc00) == 0xd800 && (line || half_next(f)) && ReadConsoleW((HANDLE)f->os, w + k, 1, &j, NULL) && j) {
        if (!low_half(w[k]) && n < COUNT(w) * 3) w[k - 1] = '?'; /* U+FFFD and what is behind it may be too long */
        k++;
    }
    f->rest = line && k >= want && w[k - 1] != '\n' && w[k - 1] != 30;
    if (w[k - 1] == 30) {
        woken = A_GET(&b->woken);
        while (woken && !A_GET(&b->there)) nap(1000000);
        woken = woken && !unwake(f, 0); /* as long as the key of wake is there, this one is somebody's */
        if ((line || woken) && !--k) { /* one key: it may be meant */
            if (woken) return E_INTR;
            goto again;
        }
    }
    if (k && w[0] == 26) k = 0; /* Ctrl-Z in front of a line */
    *got = k ? (size_t)WideCharToMultiByte(CP_UTF8, 0, w, (int)k, p, (int)n, NULL, NULL) : 0;
    return 0;
}

static HANDLE this_thread(void) { return OpenThread(THREAD_TERMINATE, FALSE, GetCurrentThreadId()); }
/* A console goes on with a line that is given up, behind the back, and takes the next one for it. A key that ends it does not. */
static void wake(ash_blocked *b) {
    static const INPUT_RECORD R = {KEY_EVENT, {{TRUE, 1, 0, 0, {30}, 0}}};
    DWORD n;
    if (!b->tty) {
        CancelSynchronousIo((HANDLE)b->what);
    } else if (!A_SWAP(&b->woken, 1)) {
        WriteConsoleInputW((HANDLE)b->tty, &R, 1, &n);
        A_SET(&b->there, 1);
    }
}
static DWORD WINAPI too_late(void *p) { /* ends a line that is still being typed then, or when there is a signal: ^C a moment before the read does not end it */
    ash_blocked *const b = (ash_blocked *)p;
    ash_i_lock(&b->m);
    while (!A_GET(&b->over)) {
        if ((b->until && ash_i_mono() >= b->until) || ash_i_stopped(b->sh)) wake(b);
        SleepConditionVariableSRW((PCONDITION_VARIABLE)&b->c, (PSRWLOCK)&b->m, 1, 0);
    }
    return 0;
}
int ash_i_os_read(ash_shell *sh, ash_file *f, void *p, size_t n, size_t *got) {
    ash_blocked b;
    HANDLE t = NULL;
    DWORD k = 0, have = 0;
    int e = 0, at_once;
    *got = 0;
    at_once = f->seek || (f->pipe && PeekNamedPipe((HANDLE)f->os, NULL, 0, NULL, &have, NULL) && have);
    b.sh = sh, b.tty = f->tty ? f->os : 0, b.until = sh->until, b.woken = b.there = b.over = 0, b.m.p = b.c.p = NULL;
    if (!at_once) hold(sh, &b, this_thread());
    if (!at_once && ash_i_stopped(sh)) e = E_INTR;
    else if ((f->tty || (b.until && ash_i_os_ready(f) < 1)) && !(t = CreateThread(NULL, 65536, too_late, &b, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL))) e = E_AGAIN;
    else if (f->tty)
        for (e = read_console(f, &b, (char *)p, n, got); e == E_INTR && k < 100 && !A_GET(&b.woken) && !ash_i_sleep(sh, 1000000); k++) {
        } /* the thread that hears of a ^C comes later */
    else if (ReadFile((HANDLE)f->os, p, (DWORD)n, &k, NULL)) *got = k;
    else e = last();
    if (!at_once) CloseHandle(let_go(sh, &b));
    if (t) {
        A_SET(&b.over, 1);
        ash_i_wake(&b.c);
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
    if (f->tty && b.woken && unwake(f, 0)) unwake(f, 1); /* the read had ended by itself: that key is not for the next one */
    return e == E_PIPE ? 0 : e;
}

static int write_console(ash_file *f, const char *p, size_t n) { /* whatever code page it has */
    while (n) {
        char t[2048];
        WCHAR w[2048];
        size_t k = f->part_n, m = n < sizeof t - k ? n : sizeof t - k, cut, i;
        DWORD done = 0;
        int c;
        memcpy(t, f->part, k);
        memcpy(t + k, p, m);
        p += m, n -= m, k += m;
        for (cut = k, i = 1; i <= 3 && i <= k; i++) { /* a character that is not complete waits */
            const uint8_t b = (uint8_t)t[k - i];
            if (b >= 0xc0) {
                if ((b >= 0xf0 ? 4u : b >= 0xe0 ? 3u : 2u) > i) cut = k - i;
                break;
            }
            if (b < 0x80) break;
        }
        f->part_n = (uint8_t)(k - cut);
        memcpy(f->part, t + cut, k - cut);
        c = cut ? MultiByteToWideChar(CP_UTF8, 0, t, (int)cut, w, (int)COUNT(w)) : 0;
        if (c && !WriteConsoleW((HANDLE)f->os, w, (DWORD)c, &done, NULL)) return last();
    }
    return 0;
}
int ash_i_os_write(ash_shell *sh, ash_file *f, const void *data, size_t n) {
    const char *p = (const char *)data;
    ash_blocked b;
    int e = 0;
    if (f->tty) { /* what one thread writes stays together, and half a character with its other half */
        ash_i_lock(&f->m);
        e = write_console(f, p, n);
        ash_i_unlock(&f->m);
        return e;
    }
    b.tty = 0;
    if (f->pipe) hold(sh, &b, this_thread());
    while (n && !e) {
        DWORD k = 0;
        if (f->pipe && ash_i_stopped(sh)) e = E_INTR;
        else if (!WriteFile((HANDLE)f->os, p, n > 1u << 30 ? 1u << 30 : (DWORD)n, &k, NULL)) e = last();
        else if (!k) e = E_NOSPC;
        p += k, n -= k;
    }
    if (f->pipe) CloseHandle(let_go(sh, &b));
    return e;
}

/* ------------------------------------------------------------------ programs */

static int drive_there(int c) { return (int)(GetLogicalDrives() >> (TO_LOWER(c) - 'a')) & 1; }

/* a path of a script as native programs want it: /d/x is D:/x, /tmp the directory for that */
static size_t path_arg(ash_shell *sh, const char *a, ash_buf *b) {
    if (a[0] != '/' || strpbrk(a, "*?\"<>|{}$\n\t\\")) return 0;
    if (!strcmp(a, "/dev/null")) {
        ash_i_puts(b, "NUL");
        return 1;
    }
    if ((IS_ALPHA(a[1]) && a[2] == '/' && drive_there(a[1])) || (!strncmp(a, "/tmp", 4) && (!a[4] || a[4] == '/'))) {
        const size_t n = strlen(a);
        ash_i_absolute(sh, a, b);
        if (a[n - 1] == '/' && b->n && b->p[b->n - 1] != '/') ash_i_putc(b, '/');
        return 1;
    }
    return 0;
}
static void native_arg(ash_shell *sh, const char *a, int conv, ash_buf *b) {
    const char *const eq = strchr(a, '=');
    const size_t n = b->n;
    size_t k = 0;
    if (conv) {
        if (a[0] == '-' && IS_ALPHA(a[1]) && a[2] == '/') k = 2; /* -I/d/x */
        else if (eq && eq[1] == '/' && (a[0] == '-' || ash_i_isname(a, (size_t)(eq - a)))) k = (size_t)(eq - a) + 1; /* --prefix=/d/x, CC=/d/x */
        ash_i_put(b, a, k);
        if (path_arg(sh, a + k, b)) return;
        b->n = n;
    }
    ash_i_puts(b, a);
}
int ash_i_native(ash_shell *sh, const char *path, ash_buf *b) { return ash_i_absolute(sh, path, b); }

/* An argument as CommandLineToArgvW and the C runtimes take it apart again. For a batch file cmd.exe
 * reads the line first, and its rules are others: "" is a quote inside quotes for both; %%cd:~,%
 * expands to a lone % and nothing else. */
static int quote_arg(ash_buf *b, const char *a, int batch) {
    size_t slash = 0;
    if (batch ? strpbrk(a, "\r\n") != NULL : *a && !strpbrk(a, " \t\n\v\"*?[]{}~'`^&|<>()%!;,=#$@")) {
        ash_i_puts(b, a);
        return batch;
    }
    ash_i_putc(b, '"');
    for (;; a++) {
        if (*a == '\\') {
            slash++;
        } else {
            for (; slash && (*a == '"' || !*a); slash--) ash_i_putc(b, '\\');
            if (!*a) break;
            if (*a == '"') ash_i_putc(b, batch ? '"' : '\\');
            if (*a == '%' && batch) ash_i_puts(b, "%%cd:~,");
            slash = 0;
        }
        ash_i_putc(b, *a);
    }
    ash_i_putc(b, '"');
    return 0;
}

static int by_name(const void *a, const void *b, void *ctx) {
    const char *x = (const char *)a, *y = (const char *)b;
    (void)ctx;
    for (; *x && *y && *x != '=' && *y != '='; x++, y++)
        if (TO_UPPER(*x) != TO_UPPER(*y)) break;
    return (*x == '=' ? 0 : (unsigned char)TO_UPPER(*x)) - (*y == '=' ? 0 : (unsigned char)TO_UPPER(*y));
}
static void env_block(ash_shell *sh, char **env, int conv, ash_buf *b) {
    size_t n = 0, i;
    int root = 0;
    while (env[n]) n++;
    if (ash_i_sort((void **)env, n, by_name, NULL)) b->err = E_NOMEM;
    for (i = 0; i < n; i++) {
        const char *p = strncmp(env[i], "PATH=", 5) ? NULL : env[i] + 5, *s;
        size_t k;
        if (!p) native_arg(sh, env[i], conv, b);
        else ash_i_puts(b, "PATH=");
        while (p) {
            char *d;
            p = ash_i_list_next(p, &s, &k);
            if (k) {
                if (!(d = ash_i_adup(&sh->mem, s, k))) b->err = E_NOMEM;
                else if (!ash_i_is_abs(d) || ash_i_absolute(sh, d, b)) ash_i_puts(b, d);
            }
            if (p) ash_i_putc(b, ';');
        }
        if (!by_name(env[i], "SYSTEMROOT=", NULL)) root = 1;
        ash_i_putc(b, 0);
    }
    if (!root) { /* sockets and random numbers of most programs need it */
        WCHAR d[MAX_PATH];
        const UINT k = GetSystemDirectoryW(d, MAX_PATH); /* and \\system32 */
        ash_i_puts(b, "SYSTEMROOT=");
        if (k > 9 && k < MAX_PATH) narrow(b, d, (int)k - 9);
        ash_i_putc(b, 0);
    }
    ash_i_putc(b, 0);
}

static HANDLE to_inherit(ash_file *f) {
    HANDLE h = NULL;
    if (!f) return NULL;
    ash_i_lock(&f->m);
    if (f->kind != F_OS || !DuplicateHandle(GetCurrentProcess(), (HANDLE)f->os, GetCurrentProcess(), &h, 0, TRUE, DUPLICATE_SAME_ACCESS)) h = NULL;
    ash_i_unlock(&f->m);
    return h;
}

static int job_limit(HANDLE job, DWORD flags) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim;
    memset(&lim, 0, sizeof lim);
    lim.BasicLimitInformation.LimitFlags = flags;
    return SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
}
int ash_i_spawn(ash_shell *sh, const char *exe, char **argv, char **env, ash_file *const *fd, ash_proc *p) {
    ash_arena *const mem = &sh->mem;
    const ash_mark m = ash_i_mark(mem);
    const char *noconv = ash_i_get(sh, "MSYS_NO_PATHCONV");
    const int conv = !noconv || !*noconv, batch = (ext_of(exe) | 1) == 3;
    STARTUPINFOEXW si;
    PROCESS_INFORMATION pi;
    HANDLE h[3], uniq[3], job;
    ash_running *run = (ash_running *)ash_i_zalloc(sizeof *run);
    ash_buf line = {0}, t = {0};
    WCHAR *wline = NULL, *wapp = NULL, *wenv = NULL, *wdir = NULL, s[MAX_PATH];
    SIZE_T size = 0;
    int i, e, nu = 0;
    DWORD flags = CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT;
    memset(&si, 0, sizeof si);
    memset(&pi, 0, sizeof pi);
    for (i = 0; i < 3; i++)
        if ((h[i] = to_inherit(fd[i])) != NULL) uniq[nu++] = h[i];
    e = ash_i_absolute(sh, exe, &t); /* /d/x is no name for the system */
    if (!e) wapp = widen(mem, t.p, t.n, 0, &e);
    if (wapp) backslashes(wapp);
    if (batch && wapp) {
        const UINT k = GetSystemDirectoryW(s, MAX_PATH - 8);
        ash_i_puts(&line, "cmd.exe /e:ON /v:OFF /d /c \"\"");
        narrow(&line, wapp, -1);
        ash_i_putc(&line, '"');
        if (!k || k >= MAX_PATH - 8) e = E_NOENT;
        else memcpy(s + k, L"\\cmd.exe", 9 * sizeof *s);
        wapp = s;
    } else {
        quote_arg(&line, argv[0], 0);
    }
    for (i = 1; argv[i] && !e; i++) {
        t.n = 0;
        native_arg(sh, argv[i], conv, &t);
        ash_i_putc(&line, ' ');
        if (quote_arg(&line, ash_i_str(&t), batch)) e = E_INVAL;
    }
    if (batch) ash_i_putc(&line, '"');
    t.n = 0;
    env_block(sh, env, conv, &t);
    if (!e && (!run || line.err || t.err)) e = E_NOMEM;
    if (!e && (wline = widen(mem, line.p, line.n, 0, &e)) != NULL && (wenv = widen(mem, t.p, t.n, 0, &e)) != NULL && (wdir = widen(mem, sh->cwd, strlen(sh->cwd), 0, &e)) != NULL) {
        backslashes(wdir);
        if (lstrlenW(wline) > 32766) e = E_NAMETOOLONG;
    }
    if (!e) { /* only these three are inherited, whatever other threads are doing */
        InitializeProcThreadAttributeList(NULL, 1, 0, &size);
        si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)ash_i_anew(mem, size);
        if (!si.lpAttributeList) e = E_NOMEM;
        else if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) ||
                 (nu && !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, uniq, (size_t)nu * sizeof *uniq, NULL, NULL))) e = last();
    }
    if (!e) {
        si.StartupInfo.cb = sizeof si;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = h[0], si.StartupInfo.hStdOutput = h[1], si.StartupInfo.hStdError = h[2];
        if (!GetConsoleCP()) flags |= CREATE_NO_WINDOW;
        if (!CreateProcessW(wapp, wline, NULL, NULL, nu > 0, flags, wenv, wdir, &si.StartupInfo, &pi)) e = GetLastError() == ERROR_ELEVATION_REQUIRED ? E_ACCES : last();
        DeleteProcThreadAttributeList(si.lpAttributeList);
    }
    if (!e) {
        if ((job = CreateJobObjectW(NULL, NULL)) != NULL && (!job_limit(job, JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) || !AssignProcessToJobObject(job, pi.hProcess))) { /* gone when this process dies, with all it started */
            CloseHandle(job);
            job = NULL;
        }
        p->h = (ash_os)pi.hProcess, p->job = (ash_os)job, p->pid = pi.dwProcessId, p->own_group = 0;
        now_running(sh, run, p);
        run = NULL;
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
    }
    for (i = 0; i < nu; i++) CloseHandle(uniq[i]);
    ash_i_free(run);
    ash_i_bfree(&line);
    ash_i_bfree(&t);
    ash_i_release(mem, m);
    return e;
}
static int survived(const ash_proc *p, int end) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION n;
    if (!p->job) return 0;
    if (!end) return QueryInformationJobObject((HANDLE)p->job, JobObjectBasicAccountingInformation, &n, sizeof n, NULL) && n.ActiveProcesses > 0;
    if (end == 1) job_limit((HANDLE)p->job, 0); /* it goes on, as everywhere */
    CloseHandle((HANDLE)p->job);
    return 0;
}
int ash_i_proc_wait(ash_shell *sh, ash_proc *p, int *status) {
    DWORD code = 1;
    WaitForSingleObject((HANDLE)p->h, INFINITE);
    is_gone(sh, not_running(sh, p));
    GetExitCodeProcess((HANDLE)p->h, &code);
    CloseHandle((HANDLE)p->h);
    *status = code == 0xC000013A ? 130 : code == 0xC0000005 || code == 0xC00000FD ? 139 : code >= 0xC0000000 ? 134 : code > 255 && !(code & 255) ? 1 : (int)(code & 255);
    return 0;
}
void ash_i_proc_kill(const ash_proc *p, int sig) {
    if (sig == 0) return;
    if (!p->job || !TerminateJobObject((HANDLE)p->job, (UINT)(128 + sig))) TerminateProcess((HANDLE)p->h, (UINT)(128 + sig));
}
void ash_i_let_go(ash_fam *fam) {
    ash_running *r;
    ash_i_lock(&fam->m);
    for (r = fam->running; r; r = r->next)
        if (r->p.job) job_limit((HANDLE)r->p.job, 0);
    ash_i_unlock(&fam->m);
}
int ash_i_kill_pid(int64_t pid, int sig) {
    HANDLE h = pid > 0 && pid <= 0xffffffff ? OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, (DWORD)pid) : NULL;
    int e = 0;
    if (!h) return pid > 0 && GetLastError() == ERROR_ACCESS_DENIED ? E_PERM : E_NOENT;
    if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) e = E_NOENT;
    else if (sig && !TerminateProcess(h, (UINT)(128 + sig))) e = last();
    CloseHandle(h);
    return e;
}

int ash_i_exe_script(ash_shell *sh, const char *exe, ash_buf *interp) {
    char t[256];
    ash_file *f;
    ptrdiff_t n, i;
    if ((unsigned)ext_of(exe) < 4) return 0;
    if (ash_i_open(sh, exe, HOW_READ, 0, &f)) return 0;
    n = ash_i_read(sh, f, t, sizeof t);
    ash_i_file_unref(f);
    if (n >= 2 && t[0] == 'M' && t[1] == 'Z') return 0;
    if (n > 2 && t[0] == '#' && t[1] == '!') {
        for (i = 2; i < n && t[i] != '\n' && t[i] != '\r'; i++) {
        }
        ash_i_put(interp, t + 2, (size_t)i - 2);
    }
    return 1;
}

/* .exe and the like, unless the name says it; a file without them only when it is a script */
static int try_exe(ash_shell *sh, ash_buf *b) {
    const size_t n = b->n;
    const int bare = b->err || (unsigned)ext_of(b->p) > 3;
    int i, e;
    for (i = 0; i < 5; i++) {
        DWORD a;
        WCHAR *w;
        if (i < 4) {
            if (!bare) continue;
            ash_i_puts(b, ash_i_nth(EXT, i));
        }
        if (b->err || !(w = wide_path(sh, b->p, NULL, &e))) return E_NOMEM;
        a = attributes(w);
        ash_i_free(w);
        if (a && !(a & FILE_ATTRIBUTE_DIRECTORY)) {
            ash_buf t = {0};
            int ok = i < 4 || !bare;
            if (!ok) {
                const int r = ash_i_exe_script(sh, b->p, &t);
                ok = !r || t.n > 0;
                ash_i_bfree(&t);
            }
            if (ok) return 0;
        }
        b->n = n, b->p[n] = 0;
    }
    return E_NOENT;
}

int64_t ash_i_getpid(int which) { return which == 0 ? (int64_t)GetCurrentProcessId() : which == 1 ? 1 : 1000; }

char **ash_i_os_environ(ash_arena *a) {
    WCHAR *w = GetEnvironmentStringsW(), *p;
    size_t n = 0, i = 0;
    char **v;
    if (!w) return NULL;
    for (p = w; *p; p += lstrlenW(p) + 1) n++;
    if ((v = (char **)ash_i_anew(a, (n + 1) * sizeof *v)) != NULL) {
        for (p = w; *p; p += lstrlenW(p) + 1) {
            static const char *const UP[] = {"PATH=", "COMSPEC=", "SYSTEMROOT=", "SYSTEMDRIVE=", "WINDIR="};
            ash_buf b = {0};
            size_t j, k;
            if (*p == '=') continue; /* the directories of drives */
            narrow(&b, p, -1);
            for (j = 0; b.p && j < COUNT(UP); j++)
                if (!by_name(b.p, UP[j], NULL))
                    for (k = 0; b.p[k] != '='; k++) b.p[k] = (char)TO_UPPER(b.p[k]);
            if (b.p && !strncmp(b.p, "PATH=", 5)) { /* C:\x;D:\y as /c/x:/d/y */
                ash_buf t = {0};
                const char *s, *q = b.p + 5;
                size_t m;
                ash_i_puts(&t, "PATH=");
                while (q) {
                    q = ash_i_list_next(q, &s, &m);
                    if (!m) continue;
                    if (t.n > 5) ash_i_putc(&t, ':');
                    if (m > 2 && s[1] == ':') {
                        ash_i_fmt(&t, "/%c", TO_LOWER(s[0]));
                        s += 2, m -= 2;
                    }
                    ash_i_put(&t, s, m);
                }
                slashes(&t);
                ash_i_bfree(&b);
                b = t;
            }
            v[i] = b.err ? NULL : ash_i_adup(a, ash_i_str(&b), b.n);
            ash_i_bfree(&b);
            if (!v[i++]) {
                v = NULL;
                break;
            }
        }
    }
    FreeEnvironmentStringsW(w);
    return v;
}

/* ------------------------------------------------------------------ threads, clocks, the machine */

void ash_i_mutex_init(ash_mutex *m) { m->p = NULL; } /* SRWLOCK_INIT */
void ash_i_mutex_free(ash_mutex *m) { (void)m; }
void ash_i_lock(ash_mutex *m) { AcquireSRWLockExclusive((PSRWLOCK)m); }
void ash_i_unlock(ash_mutex *m) { ReleaseSRWLockExclusive((PSRWLOCK)m); }
void ash_i_cond_init(ash_cond *c) { c->p = NULL; } /* CONDITION_VARIABLE_INIT */
void ash_i_cond_free(ash_cond *c) { (void)c; }
void ash_i_wait(ash_cond *c, ash_mutex *m) { SleepConditionVariableSRW((PCONDITION_VARIABLE)c, (PSRWLOCK)m, 50, 0); }
void ash_i_wake(ash_cond *c) { WakeAllConditionVariable((PCONDITION_VARIABLE)c); }

typedef struct starter {
    void (*fn)(void *);
    void *arg;
} starter;
static DWORD WINAPI thread_main(void *p) {
    const starter s = *(starter *)p;
    ash_i_free(p);
    s.fn(s.arg);
    return 0;
}
int ash_i_thread(void (*fn)(void *), void *arg) {
    starter *s = (starter *)ash_i_alloc(sizeof *s);
    HANDLE h;
    if (!s) return E_NOMEM;
    s->fn = fn, s->arg = arg;
    if (!(h = CreateThread(NULL, ASH_STACK, thread_main, s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL))) {
        ash_i_free(s);
        return E_AGAIN;
    }
    CloseHandle(h);
    return 0;
}

int64_t ash_i_now(void) {
    FILETIME t;
    GetSystemTimePreciseAsFileTime(&t);
    return from_filetime(t);
}
int64_t ash_i_mono(void) {
    LARGE_INTEGER t, f;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return t.QuadPart / f.QuadPart * NS + t.QuadPart % f.QuadPart * NS / f.QuadPart;
}
int64_t ash_i_cpu(void) {
    FILETIME a, b, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u)) return 0;
    return (int64_t)(((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) * 100;
}
static void nap(int64_t ns) { Sleep((DWORD)((ns + 999999) / 1000000)); }

static int local_fields(int64_t t, struct tm *tm) {
    const __time64_t x = t;
    return !_localtime64_s(tm, &x);
}

__declspec(dllimport) BOOLEAN NTAPI SystemFunction036(void *p, ULONG n); /* RtlGenRandom: what rand_s asks */
int ash_i_random(void *p, size_t n) { return SystemFunction036(p, (ULONG)n) ? 0 : E_IO; }

static void version(DWORD v[3]) {
    typedef LONG (WINAPI *fn_t)(OSVERSIONINFOW *);
    union {
        FARPROC p;
        fn_t f;
    } u;
    OSVERSIONINFOW o;
    HMODULE m = GetModuleHandleA("ntdll.dll");
    memset(&o, 0, sizeof o);
    o.dwOSVersionInfoSize = sizeof o;
    u.p = m ? GetProcAddress(m, "RtlGetVersion") : NULL; /* GetVersionEx tells every program what its manifest wants to hear */
    if (u.p) u.f(&o);
    v[0] = o.dwMajorVersion, v[1] = o.dwMinorVersion, v[2] = o.dwBuildNumber;
}
void ash_i_uname(char part, ash_buf *b) {
    SYSTEM_INFO si;
    DWORD v[3], n = 256;
    WCHAR w[256];
    version(v);
    switch (part) {
        case 's': case 'r': ash_i_fmt(b, part == 's' ? "MINGW64_NT-%d.%d-%d" : "%d.%d.%d", (int)v[0], (int)v[1], (int)v[2]); break;
        case 'n':
            if (GetComputerNameExW(ComputerNameDnsHostname, w, &n)) narrow(b, w, (int)n);
            break;
        case 'v': ash_i_puts(b, "acuens-sh " ASH_VERSION); break;
        case 'm':
            GetNativeSystemInfo(&si);
            ash_i_puts(b, si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "aarch64" : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x86_64" : "i686");
            break;
        default: ash_i_puts(b, "Msys");
    }
}
int ash_i_user(uint32_t id, int group, ash_buf *b) {
    WCHAR w[128];
    const DWORD n = GetEnvironmentVariableW(L"USERNAME", w, 128);
    (void)id;
    if (group || !n || n >= 128) ash_i_puts(b, group ? "None" : "user");
    else narrow(b, w, (int)n);
    return 0;
}
int ash_i_nproc(void) {
    const DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return n ? (int)n : 1;
}
int ash_i_login_name(ash_buf *b) {
    WCHAR w[257];
    DWORD n = COUNT(w);
    if (!GetUserNameW(w, &n) || !n) return last();
    narrow(b, w, -1);
    return b->err;
}
int ash_i_program(ash_buf *b) {
    DWORD n = 512, k;
    for (;; n *= 4) {
        WCHAR *const w = (WCHAR *)ash_i_alloc(n * sizeof *w);
        if (!w) return E_NOMEM;
        k = GetModuleFileNameW(NULL, w, n);
        if (k && k < n) narrow(b, w, (int)k);
        ash_i_free(w);
        if (!k || k < n || n > 32768) return !k ? last() : b->err;
    }
}
size_t ash_i_exe_name(ash_shell *sh, const char *path, const ash_ent *e) {
    const size_t n = strlen(e->name);
    (void)sh;
    (void)path;
    return e->type != 'd' && (unsigned)ext_of(e->name) < 4 && n > 4 ? n - 4 : 0;
}
int ash_i_columns(ash_file *f) {
    CONSOLE_SCREEN_BUFFER_INFO i;
    return f && A_GET(&f->kind) == F_OS && IS_TTY(f) && GetConsoleScreenBufferInfo((HANDLE)f->os, &i) ? i.srWindow.Right - i.srWindow.Left + 1 : 0;
}
int ash_i_block_pipe_signal(void *saved, int on) {
    (void)saved, (void)on;
    return 0;
}
int ash_i_quiet(ash_file *f, int how) {
    ash_fam *const fam = f->fam;
    DWORD *const was = (DWORD *)fam->was;
    int ok;
    typedef char fits[ENABLE_LINE_INPUT == 1 << 1 && ENABLE_ECHO_INPUT == 2 << 1 ? 1 : -1];
    (void)sizeof(fits);
    if (how > 0) {
        if (A_SWAP(&fam->reading, 1)) return E_BUSY; /* somebody who wants to see what is typed */
        if (A_SWAP(&fam->tty_taken, 1)) {
            A_SET(&fam->reading, 0);
            return E_BUSY;
        }
        *was = 0;
        GetConsoleMode((HANDLE)f->os, was);
    }
    if (how < 0) FlushConsoleInputBuffer((HANDLE)f->os);
    ok = SetConsoleMode((HANDLE)f->os, *was & ~(DWORD)(how & 2 ? how << 1 : 0));
    if (how <= 0 || !ok) A_SET(&fam->tty_taken, 0), A_SET(&fam->reading, 0);
    return ok ? 0 : E_IO;
}
int ash_i_typed(const void *event) { /* a character, or 0. Alt and digits: when Alt goes up */
    const INPUT_RECORD *const r = (const INPUT_RECORD *)event;
    return r->EventType == KEY_EVENT && (r->Event.KeyEvent.bKeyDown || r->Event.KeyEvent.wVirtualKeyCode == VK_MENU) ? r->Event.KeyEvent.uChar.UnicodeChar : 0;
}
int ash_i_os_ready(ash_file *f) {
    DWORD n = 0, mode = 0;
    INPUT_RECORD *r;
    int c, yes = 0;
    if (!f->tty) return !PeekNamedPipe((HANDLE)f->os, NULL, 0, NULL, &n, NULL) || n;
    /* a mouse that moves is no input, nor is a key that goes up. A line is there when it is complete, however long it is */
    GetConsoleMode((HANDLE)f->os, &mode);
    r = queue(f, &n, 0); /* no memory: it is asked again */
    while (n-- && yes < 1)
        if ((c = ash_i_typed(r + n)) != 0) yes = c == '\r' || !(mode & ENABLE_LINE_INPUT) ? 1 : -1;
    ash_i_free(r);
    return yes;
}
unsigned ash_i_umask(int set) {
    (void)set;
    return 022;
}

#else
/* ================================================================== POSIX */

#ifndef PIPE_BUF
#define PIPE_BUF 512 /* what POSIX asks for at least */
#endif

static void wake(ash_blocked *b) { /* somebody waits for the other end of a FIFO: here it is */
    const char *const p = (const char *)b->what;
    struct stat s;
    const int fd = !stat(p, &s) && S_ISFIFO(s.st_mode) ? open(p, O_RDWR | O_NONBLOCK | O_CLOEXEC) : -1;
    if (fd >= 0) close(fd);
}
/* The umask is one for the whole process: whoever changes it for a moment is alone meanwhile, among all shells there
 * are; a program that starts with it as it is may do so next to others. */
static int32_t g_mask_users;
static void mask_lock(int alone) {
    for (;; nap(1000)) {
        int32_t n = A_GET(&g_mask_users);
        if ((alone ? !n : n >= 0) && __atomic_compare_exchange_n(&g_mask_users, &n, alone ? -1 : n + 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    }
}
static void mask_unlock(int alone) { (void)A_ADD(&g_mask_users, alone ? 1 : -1); }

static int perr(int e) {
    ASH_TABLE(uint16_t) T[][2] = {
        {EPERM, E_PERM}, {ENOENT, E_NOENT}, {EINTR, E_INTR}, {EBADF, E_BADF}, {EAGAIN, E_AGAIN}, {ENOMEM, E_NOMEM}, {EACCES, E_ACCES}, {EBUSY, E_BUSY},
        {EEXIST, E_EXIST}, {EXDEV, E_XDEV}, {ENOTDIR, E_NOTDIR}, {EISDIR, E_ISDIR}, {EINVAL, E_INVAL}, {EMFILE, E_MFILE}, {ENFILE, E_MFILE},
        {ETXTBSY, E_TXTBSY}, {EFBIG, E_FBIG}, {ENOSPC, E_NOSPC}, {ESPIPE, E_SPIPE}, {EROFS, E_ROFS}, {EMLINK, E_MLINK}, {EPIPE, E_PIPE},
        {ENAMETOOLONG, E_NAMETOOLONG}, {ENOTEMPTY, E_NOTEMPTY}, {ELOOP, E_LOOP}, {ENOEXEC, E_NOEXEC}, {ENOTSUP, E_NOTSUP}, {0, E_IO}};
    return code_of(T, (unsigned)e);
}

/* the path below the shell's directory; free(*heap) after use */
static const char *os_path(ash_shell *sh, const char *path, ash_buf *heap, int *e) {
    *e = closed_off(sh) ? E_ACCES : *path ? 0 : E_NOENT;
    if (*e || *path == '/') return *e ? NULL : path;
    ash_i_puts(heap, sh->cwd ? sh->cwd : "/");
    ash_i_push_name(heap, path);
    if (!heap->err) return heap->p;
    ash_i_oom(sh); /* no answer is not an answer: the script ends here */
    *e = E_NOMEM;
    return NULL;
}

static int64_t ts(struct timespec t) { return (int64_t)t.tv_sec * NS + t.tv_nsec; }
static void conv_stat(const struct stat *s, ash_stat *st) {
    memset(st, 0, sizeof *st);
    st->type = S_ISREG(s->st_mode) ? 'f' : S_ISDIR(s->st_mode) ? 'd' : S_ISLNK(s->st_mode) ? 'l' : S_ISFIFO(s->st_mode) ? 'p' : S_ISSOCK(s->st_mode) ? 's' : S_ISCHR(s->st_mode) ? 'c' : 'b';
    st->mode = (uint32_t)s->st_mode & 07777;
    st->size = (uint64_t)s->st_size, st->dev = (uint64_t)s->st_dev, st->ino = (uint64_t)s->st_ino, st->nlink = (uint64_t)s->st_nlink;
    st->blocks = (uint64_t)s->st_blocks, st->uid = s->st_uid, st->gid = s->st_gid;
#if defined(__APPLE__)
    st->mtime = ts(s->st_mtimespec), st->atime = ts(s->st_atimespec), st->ctime = ts(s->st_ctimespec), st->btime = ts(s->st_birthtimespec);
#else
    st->mtime = ts(s->st_mtim), st->atime = ts(s->st_atim), st->ctime = ts(s->st_ctim);
#endif
}

int ash_i_stat(ash_shell *sh, const char *path, int follow, ash_stat *st) {
    ash_buf b = {0};
    struct stat s;
    int e, fd;
    const char *p;
    if (dev_kind(path, &fd) == F_OS) return fd < ASH_NFD && sh->fd[fd] ? ash_i_os_fstat(sh->fd[fd], st) : E_NOENT;
    if ((p = os_path(sh, path, &b, &e)) != NULL) {
        e = (follow ? stat(p, &s) : lstat(p, &s)) ? perr(errno) : 0;
        if (!e) conv_stat(&s, st);
    }
    ash_i_bfree(&b);
    return e;
}
int ash_i_os_fstat(ash_file *f, ash_stat *st) {
    struct stat s;
    int e = 0;
    memset(st, 0, sizeof *st);
    ash_i_lock(&f->m);
    st->type = f->kind == F_NULL ? 'c' : 'p', st->mode = 0666, st->nlink = 1;
    if (f->kind == F_OS) {
        if (fstat((int)f->os, &s)) e = perr(errno);
        else conv_stat(&s, st);
    }
    ash_i_unlock(&f->m);
    return e;
}
int ash_i_access(ash_shell *sh, const char *path, int how) {
    ash_buf b = {0};
    int e, r = 0;
    const char *p = os_path(sh, path, &b, &e);
    if (p) r = access(p, how == 4 ? R_OK : how == 2 ? W_OK : X_OK) == 0;
    ash_i_bfree(&b);
    return r;
}

struct ash_dir {
    DIR *d;
};
int ash_i_dir_open(ash_shell *sh, const char *path, ash_dir **out) {
    ash_buf b = {0};
    ash_dir *d = NULL;
    int e;
    const char *p = os_path(sh, path, &b, &e);
    *out = NULL;
    if (p) {
        if (!(d = (ash_dir *)ash_i_zalloc(sizeof *d))) {
            ash_i_oom(sh);
            e = E_NOMEM;
        } else if (!(d->d = opendir(p))) {
            e = perr(errno);
            ash_i_free(d);
        } else {
            *out = d;
        }
    }
    ash_i_bfree(&b);
    return e;
}
int ash_i_dir_next(ash_dir *d, ash_ent *e) {
    struct dirent *t;
    while ((t = readdir(d->d)) != NULL) {
        const char *n = t->d_name;
        if (n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2]))) continue;
        e->name = n;
        e->type = t->d_type == DT_REG ? 'f' : t->d_type == DT_DIR ? 'd' : t->d_type == DT_LNK ? 'l' : t->d_type == DT_FIFO ? 'p' : t->d_type == DT_SOCK ? 's' : t->d_type == DT_CHR ? 'c' : t->d_type == DT_BLK ? 'b' : 0;
        e->has_stat = 0;
        return 1;
    }
    return 0;
}
void ash_i_dir_close(ash_dir *d) {
    if (!d) return;
    closedir(d->d);
    ash_i_free(d);
}

int ash_i_open(ash_shell *sh, const char *path, int how, unsigned mode, ash_file **f) {
    ash_buf b = {0};
    int e, fd;
    const char *p;
    *f = NULL;
    if (open_dev(sh, path, f, &e)) return e;
    if (how & (HOW_WRITE | HOW_APPEND | HOW_CREATE | HOW_TRUNC) && held(sh)) return E_RESTRICTED;
    if ((p = os_path(sh, path, &b, &e)) != NULL) {
        const int fl = (how & HOW_READ ? how & HOW_WRITE ? O_RDWR : O_RDONLY : O_WRONLY) | (how & HOW_CREATE ? O_CREAT : 0) | (how & HOW_TRUNC ? O_TRUNC : 0) |
                       (how & HOW_APPEND ? O_APPEND : 0) | (how & HOW_EXCL ? O_EXCL : 0) | O_CLOEXEC | O_NOCTTY;
        fd = -1;
        if (how & HOW_CREATE && sh->mask != A_GET(&sh->fam->mask0)) { /* umask in a subshell: not the one of the process */
            fd = open(p, fl | O_EXCL, (mode_t)(mode & ~sh->mask));
            if (fd >= 0) (void)fchmod(fd, (mode_t)(mode & ~sh->mask));
        }
        if (fd < 0) { /* there already, or an error that comes again; that of a FIFO waits for the other end */
            ash_blocked w;
            struct stat s;
            if (sh->self_job && !stat(p, &s) && S_ISFIFO(s.st_mode)) ash_i_started(sh, -1); /* perhaps the shell that waits for $! is the other end */
            hold(sh, &w, (void *)(uintptr_t)p);
            do fd = ash_i_stopped(sh) ? (errno = EINTR, -1) : open(p, fl, (mode_t)(mode & ~sh->mask));
            while (fd < 0 && errno == EINTR && !ash_i_stopped(sh));
            e = errno;
            let_go(sh, &w);
            errno = e;
        }
        e = fd < 0 ? perr(errno) : 0;
        if (!e && !(how & HOW_WRITE)) { /* reading a directory fails later, and says so then */
            struct stat s;
            if (!fstat(fd, &s) && S_ISDIR(s.st_mode)) {
                close(fd);
                e = E_ISDIR;
            }
        }
        if (!e && !(*f = ash_i_file_os(sh->fam, fd, 1))) {
            ash_i_oom(sh);
            e = E_NOMEM;
            if (how & HOW_EXCL) unlink(p); /* nobody will know of it */
        }
    }
    ash_i_bfree(&b);
    return e;
}

static int path_op(ash_shell *sh, int op, const char *a, const char *b, unsigned mode) {
    if (held(sh)) return E_RESTRICTED;
    ash_buf x = {0}, y = {0};
    int e, r = 0;
    const char *p = os_path(sh, a, &x, &e), *q = b;
    if (p && b && op != U_SYMLINK) q = os_path(sh, b, &y, &e);
    if (!e) {
        switch (op) {
            case U_UNLINK: r = unlink(p); break;
            case U_RMDIR: r = rmdir(p); break;
            case U_MKDIR:
                r = mkdir(p, (mode_t)(mode & ~sh->mask));
                if (!r && sh->mask != A_GET(&sh->fam->mask0)) (void)chmod(p, (mode_t)(mode & ~sh->mask));
                break;
            case U_CHMOD: r = chmod(p, (mode_t)mode); break;
            case U_RENAME: r = rename(p, q); break;
            case U_LINK: r = linkat(AT_FDCWD, p, AT_FDCWD, q, 0); break;
            default: r = symlink(q, p); break;
        }
        if (r) e = perr(errno);
        if (op == U_UNLINK && e == E_PERM) { /* macOS and POSIX for a directory */
            struct stat s;
            if (!lstat(p, &s) && S_ISDIR(s.st_mode)) e = E_ISDIR;
        }
    }
    ash_i_bfree(&x);
    ash_i_bfree(&y);
    return e;
}
int ash_i_readlink(ash_shell *sh, const char *path, ash_buf *out) {
    ash_buf b = {0};
    int e;
    size_t cap = 256;
    const char *p = os_path(sh, path, &b, &e);
    while (p) {
        ssize_t k;
        if (ash_i_room(out, cap)) {
            ash_i_oom(sh);
            e = E_NOMEM;
            break;
        }
        k = readlink(p, out->p + out->n, cap);
        if (k < 0) {
            e = perr(errno);
            break;
        }
        if ((size_t)k < cap) {
            out->n += (size_t)k;
            out->p[out->n] = 0;
            break;
        }
        cap *= 2;
    }
    ash_i_bfree(&b);
    return e;
}
int ash_i_utimes(ash_shell *sh, const char *path, int64_t at, int64_t mt) {
    if (held(sh)) return E_RESTRICTED;
    ash_buf b = {0};
    struct timespec t[2];
    int e;
    const char *p = os_path(sh, path, &b, &e);
    if (p) {
        t[0].tv_sec = (time_t)(at / NS), t[0].tv_nsec = at == INT64_MIN ? UTIME_OMIT : (long)(at % NS);
        t[1].tv_sec = (time_t)(mt / NS), t[1].tv_nsec = mt == INT64_MIN ? UTIME_OMIT : (long)(mt % NS);
        if (at != INT64_MIN && t[0].tv_nsec < 0) t[0].tv_sec--, t[0].tv_nsec += NS;
        if (mt != INT64_MIN && t[1].tv_nsec < 0) t[1].tv_sec--, t[1].tv_nsec += NS;
        if (utimensat(AT_FDCWD, p, t, 0)) e = perr(errno);
    }
    ash_i_bfree(&b);
    return e;
}

int ash_i_cwd(ash_buf *b) {
    size_t cap = 512;
    for (;; cap *= 2) {
        if (ash_i_room(b, cap)) return E_NOMEM;
        if (getcwd(b->p + b->n, cap)) break;
        if (errno != ERANGE) return perr(errno);
    }
    b->n += strlen(b->p + b->n);
    return 0;
}
int ash_i_tmpdir(ash_shell *sh, ash_buf *b) {
    const char *t = ash_i_get(sh, "TMPDIR");
    ash_i_puts(b, t && *t ? t : "/tmp");
    return b->err ? E_NOMEM : 0;
}
int ash_i_native(ash_shell *sh, const char *path, ash_buf *b) {
    (void)sh;
    ash_i_puts(b, path);
    return b->err ? E_NOMEM : 0;
}

/* ------------------------------------------------------------------ descriptors */

int ash_i_std(int i, ash_os *h) {
    if (fcntl(i, F_GETFD) < 0) return E_BADF;
    *h = i;
    return 0;
}
void ash_i_os_close(ash_os h) { close((int)h); }
void ash_i_os_kind(ash_file *f) {
    struct stat s;
    if (fstat((int)f->os, &s)) return;
    f->seek = S_ISREG(s.st_mode), f->pipe = S_ISFIFO(s.st_mode) || S_ISSOCK(s.st_mode);
    f->tty = S_ISCHR(s.st_mode) && isatty((int)f->os);
}
int ash_i_os_seek(ash_os h, int64_t off, int whence, int64_t *at) {
    const off_t r = lseek((int)h, (off_t)off, whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END);
    if (r == (off_t)-1) return perr(errno);
    *at = r;
    return 0;
}
int ash_i_os_pipe(ash_os *r, ash_os *w) {
    int p[2], i;
    if (pipe(p)) return perr(errno);
    for (i = 0; i < 2; i++) fcntl(p[i], F_SETFD, FD_CLOEXEC);
    *r = p[0], *w = p[1];
    return 0;
}
int ash_i_os_null(ash_os *h) {
    const int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (fd < 0) return perr(errno);
    *h = fd;
    return 0;
}
int ash_i_os_peek(ash_os h, void *p, size_t n, size_t *got) {
    (void)h, (void)p, (void)n, (void)got;
    return E_NOTSUP;
}
int ash_i_os_read(ash_shell *sh, ash_file *f, void *p, size_t n, size_t *got) {
    const int fd = (int)f->os;
    *got = 0;
    for (;;) {
        ssize_t k;
        if (!f->seek) { /* never blocked for longer than a tenth of a second */
            struct pollfd q;
            q.fd = fd, q.events = POLLIN, q.revents = 0;
            if (poll(&q, 1, 100) <= 0) {
                if (ash_i_stopped(sh)) return E_INTR;
                continue;
            }
        }
        k = read(fd, p, n);
        if (k >= 0) {
            *got = (size_t)k;
            return 0;
        }
        if (errno == EINTR) {
            if (ash_i_stopped(sh)) return E_INTR;
        } else if (errno != EAGAIN) {
            return errno == EIO && f->tty ? 0 : perr(errno);
        }
    }
}
int ash_i_os_write(ash_shell *sh, ash_file *f, const void *data, size_t n) {
    const char *p = (const char *)data;
    struct pollfd q;
    q.fd = (int)f->os, q.events = POLLOUT;
    while (n) {
        ssize_t k = 0;
        int e = 0;
        if (f->seek) {
            k = write(q.fd, p, n > 1u << 30 ? 1u << 30 : n);
        } else { /* what has room takes PIPE_BUF bytes and does not wait; the lock: nobody else takes it first */
            ash_i_lock(&f->m);
            if (poll(&q, 1, 0) > 0) k = write(q.fd, p, n > PIPE_BUF ? PIPE_BUF : n);
            e = errno;
            ash_i_unlock(&f->m);
            errno = e;
        }
        if (k > 0) {
            p += k, n -= (size_t)k;
        } else {
            if (k < 0 && errno != EAGAIN && errno != EINTR) return perr(errno);
            poll(&q, 1, 100);
            if (sh && ash_i_stopped(sh)) return E_INTR;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ programs */

static int try_exe(ash_shell *sh, ash_buf *b) {
    struct stat s;
    ash_buf h = {0};
    int e;
    const char *p = b->err ? NULL : os_path(sh, b->p, &h, &e);
    if (!p) e = b->err ? E_NOMEM : e;
    else if (stat(p, &s)) e = perr(errno);
    else e = S_ISDIR(s.st_mode) ? E_ISDIR : access(p, X_OK) ? E_ACCES : 0;
    ash_i_bfree(&h);
    return e;
}

int ash_i_spawn(ash_shell *sh, const char *exe, char **argv, char **env, ash_file *const *fd, ash_proc *p) {
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    sigset_t none;
    ash_running *run = (ash_running *)ash_i_zalloc(sizeof *run);
    ash_buf b = {0};
    int hi[ASH_NFD], i, e = 0;
    short fl = POSIX_SPAWN_SETSIGMASK;
    pid_t pid = 0;
    const char *path;
    if (!run) return E_NOMEM;
    if (!(path = os_path(sh, exe, &b, &e))) {
        ash_i_free(run);
        ash_i_bfree(&b);
        return e;
    }
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    for (i = 0; i < ASH_NFD; i++) { /* copies above all targets, so that 3>&1 1>&2 2>&3 comes out right */
        hi[i] = -1;
        if (fd[i] && A_GET(&fd[i]->kind) == F_OS) {
            ash_i_lock(&fd[i]->m);
            if ((hi[i] = fcntl((int)fd[i]->os, F_DUPFD_CLOEXEC, 32)) < 0) e = perr(errno);
            ash_i_unlock(&fd[i]->m);
            if (e) continue;
            if (posix_spawn_file_actions_adddup2(&fa, hi[i], i)) e = E_NOMEM;
        } else if (i < 3) {
            if (posix_spawn_file_actions_addclose(&fa, i)) e = E_NOMEM;
        }
    }
    if (!e && posix_spawn_file_actions_addchdir_np(&fa, sh->cwd)) e = E_NOMEM;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&at, &none);
    p->own_group = A_GET(&sh->fam->keep) || ((A_GET(&sh->fam->own_groups) || !sh->fam->owner) && !(sh->fd[0] && IS_TTY(sh->fd[0]))); /* a terminal is read only by its own group */
    if (p->own_group) {
        fl |= POSIX_SPAWN_SETPGROUP;
        posix_spawnattr_setpgroup(&at, 0);
    }
    posix_spawnattr_setflags(&at, fl);
    if (!e) {
        const int other = sh->mask != A_GET(&sh->fam->mask0); /* umask in a subshell: the program inherits it, this process gives it back */
        mode_t was = 0;
        mask_lock(other);
        if (other) was = umask((mode_t)sh->mask);
#ifndef __APPLE__ /* there the name is looked up before the directory changes */
        path = exe; /* as it was given: a script sees it in $0 */
#endif
        do e = posix_spawn(&pid, path, &fa, &at, argv, env);
        while (e == EINTR);
        if (other) umask(was);
        mask_unlock(other);
        if (e) e = perr(e);
    }
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    for (i = 0; i < ASH_NFD; i++)
        if (hi[i] >= 0) close(hi[i]);
    ash_i_bfree(&b);
    if (e) {
        ash_i_free(run);
        return e;
    }
    p->h = pid, p->job = 0, p->pid = pid;
    now_running(sh, run, p);
    return 0;
}
static int survived(const ash_proc *p, int end) {
    if (!p->own_group || end == 1) return 0;
    if (end && (!kill((pid_t)p->pid, 0) || errno != ESRCH)) return 0; /* the number belongs to somebody else now */
    return !kill((pid_t)-p->pid, end ? SIGKILL : 0);
}
int ash_i_proc_wait(ash_shell *sh, ash_proc *p, int *status) {
    siginfo_t si;
    ash_running *r;
    int st = 0;
    /* first see it end, then take it off the list, then let its number go: nobody kills a stranger */
    while (waitid(P_PID, (id_t)p->pid, &si, WEXITED | WNOWAIT) && errno == EINTR) {
        const int sig = A_GET(&sh->fam->sig); /* one that ends this shell ends what it waits for */
        if (sig && !(A_GET(&sh->fam->trapped) >> sig & 1)) ash_i_proc_kill(p, ash_i_signo(sig));
    }
    r = not_running(sh, p);
    while (waitpid((pid_t)p->pid, &st, 0) < 0 && errno == EINTR) {
    }
    is_gone(sh, r);
    *status = WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st);
    return 0;
}
void ash_i_proc_kill(const ash_proc *p, int sig) {
    if (p->own_group && !kill((pid_t)-p->pid, sig)) return;
    kill((pid_t)p->pid, sig);
}
void ash_i_let_go(ash_fam *fam) { (void)fam; }
int ash_i_kill_pid(int64_t pid, int sig) { return kill((pid_t)pid, sig) ? errno == ESRCH ? E_NOENT : perr(errno) : 0; }

int ash_i_exe_script(ash_shell *sh, const char *exe, ash_buf *interp) { /* the kernel knows #! */
    (void)sh, (void)exe, (void)interp;
    return 0;
}

int64_t ash_i_getpid(int which) { return which == 0 ? getpid() : which == 1 ? getppid() : which == 2 ? (int64_t)geteuid() : (int64_t)getegid(); }

extern char **environ;
char **ash_i_os_environ(ash_arena *a) {
    (void)a;
    return environ;
}

/* ------------------------------------------------------------------ threads, clocks, the machine */

void ash_i_mutex_init(ash_mutex *m) { pthread_mutex_init(m, NULL); }
void ash_i_mutex_free(ash_mutex *m) { pthread_mutex_destroy(m); }
void ash_i_lock(ash_mutex *m) { pthread_mutex_lock(m); }
void ash_i_unlock(ash_mutex *m) { pthread_mutex_unlock(m); }
/* The time to wait until is one that nobody sets back. */
#if defined(__APPLE__)
void ash_i_cond_init(ash_cond *c) { pthread_cond_init(c, NULL); }
void ash_i_wait(ash_cond *c, ash_mutex *m) {
    const struct timespec t = {0, 50000000};
    pthread_cond_timedwait_relative_np(c, m, &t);
}
#else
void ash_i_cond_init(ash_cond *c) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}
void ash_i_wait(ash_cond *c, ash_mutex *m) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_nsec += 50000000;
    if (t.tv_nsec >= NS) t.tv_nsec -= NS, t.tv_sec++;
    pthread_cond_timedwait(c, m, &t);
}
#endif
void ash_i_cond_free(ash_cond *c) { pthread_cond_destroy(c); }
void ash_i_wake(ash_cond *c) { pthread_cond_broadcast(c); }

typedef struct starter {
    void (*fn)(void *);
    void *arg;
} starter;
static void *thread_main(void *p) {
    const starter s = *(starter *)p;
    ash_i_free(p);
    s.fn(s.arg);
    return NULL;
}
int ash_i_thread(void (*fn)(void *), void *arg) {
    starter *s = (starter *)ash_i_alloc(sizeof *s);
    pthread_attr_t at;
    pthread_t t;
    int e;
    if (!s) return E_NOMEM;
    s->fn = fn, s->arg = arg;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, ASH_STACK);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    e = pthread_create(&t, &at, thread_main, s);
    pthread_attr_destroy(&at);
    if (!e) return 0;
    ash_i_free(s);
    return E_AGAIN;
}

int64_t ash_i_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return ts(t);
}
int64_t ash_i_mono(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return ts(t);
}
int64_t ash_i_cpu(void) {
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return ts(t);
}
static void nap(int64_t ns) {
    struct timespec t;
    t.tv_sec = (time_t)(ns / NS), t.tv_nsec = (long)(ns % NS);
    nanosleep(&t, NULL);
}

static int local_fields(int64_t t, struct tm *tm) {
    const time_t x = (time_t)t;
    return localtime_r(&x, tm) != NULL;
}

int ash_i_random(void *p, size_t n) {
    uint8_t *d = (uint8_t *)p;
    const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return E_IO;
    while (n) {
        const ssize_t k = read(fd, d, n);
        if (k <= 0 && !(k < 0 && errno == EINTR)) break;
        if (k > 0) d += k, n -= (size_t)k;
    }
    close(fd);
    return n ? E_IO : 0;
}
void ash_i_uname(char part, ash_buf *b) {
    struct utsname u;
    if (uname(&u) < 0) return;
    ash_i_puts(b, part == 's' ? u.sysname : part == 'n' ? u.nodename : part == 'r' ? u.release : part == 'v' ? u.version : part == 'm' ? u.machine :
#if defined(__APPLE__)
                                                                                                                                     "Darwin"
#else
                                                                                                                                     "GNU/Linux"
#endif
    );
}
int ash_i_user(uint32_t id, int group, ash_buf *b) {
    char t[2048];
    if (group) {
        struct group g, *r = NULL;
        if (!getgrgid_r((gid_t)id, &g, t, sizeof t, &r) && r) {
            ash_i_puts(b, g.gr_name);
            return 0;
        }
    } else {
        struct passwd w, *r = NULL;
        if (!getpwuid_r((uid_t)id, &w, t, sizeof t, &r) && r) {
            ash_i_puts(b, w.pw_name);
            return 0;
        }
    }
    ash_i_putu(b, id);
    return E_NOENT;
}
int ash_i_nproc(void) {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}
int ash_i_login_name(ash_buf *b) {
    b->n = 0;
    return ash_i_user((uint32_t)getuid(), 0, b);
}
int ash_i_program(ash_buf *b) {
    char s[4096], *p;
#if defined(__APPLE__)
    uint32_t k = sizeof s;
    ptrdiff_t n = _NSGetExecutablePath(s, &k) ? -1 : (ptrdiff_t)strlen(s);
#else
    ptrdiff_t n = readlink("/proc/self/exe", s, sizeof s - 1);
#endif
    if (n <= 0) return E_NOENT;
    s[n] = 0;
    if ((p = realpath(s, NULL)) != NULL) ash_i_puts(b, p);
    else ash_i_puts(b, s);
    free(p);
    return b->err;
}
size_t ash_i_exe_name(ash_shell *sh, const char *path, const ash_ent *e) {
    ash_stat st;
    if (e->type == 'd' || ash_i_stat(sh, path, 1, &st) || st.type != 'f' || !ash_i_access(sh, path, 1)) return 0;
    return strlen(e->name);
}
int ash_i_columns(ash_file *f) {
    struct winsize w;
    return f && A_GET(&f->kind) == F_OS && IS_TTY(f) && !ioctl((int)f->os, TIOCGWINSZ, &w) ? w.ws_col : 0;
}
int ash_i_quiet(ash_file *f, int how) {
    ash_fam *const fam = f->fam;
    struct termios *const was = (struct termios *)fam->was, m;
    int e;
    typedef char fits[sizeof m <= sizeof fam->was ? 1 : -1];
    (void)sizeof(fits);
    if (how > 0 && A_SWAP(&fam->tty_taken, 1)) return E_BUSY;
    e = how > 0 ? tcgetattr((int)f->os, was) : 0;
    if (how < 0) tcflush((int)f->os, TCIFLUSH);
    m = *was;
    if (how & 2) m.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
    if (how & 1) m.c_lflag &= ~(tcflag_t)ICANON, m.c_cc[VMIN] = 1, m.c_cc[VTIME] = 0;
    while (!e && (e = tcsetattr((int)f->os, TCSANOW, &m)) != 0 && errno == EINTR) e = 0;
    if (e) e = perr(errno);
    if (how <= 0 || e) A_SET(&fam->tty_taken, 0);
    return e;
}
int ash_i_os_ready(ash_file *f) {
    struct pollfd q;
    q.fd = (int)f->os, q.events = POLLIN, q.revents = 0;
    return poll(&q, 1, 0) != 0;
}
unsigned ash_i_umask(int set) { /* it can only be read by setting it */
    mode_t was;
    mask_lock(1);
    was = umask((mode_t)(set < 0 ? 022 : set));
    if (set < 0) umask(was);
    mask_unlock(1);
    return was;
}
/* Writing to a pipe nobody reads must give an error, not end the host. saved: 128 bytes. */
int ash_i_block_pipe_signal(void *saved, int on) {
    sigset_t s;
    typedef char fits[sizeof(sigset_t) <= 128 ? 1 : -1];
    (void)sizeof(fits);
    sigemptyset(&s);
    sigaddset(&s, SIGPIPE);
    if (on) return pthread_sigmask(SIG_BLOCK, &s, (sigset_t *)saved);
    if (!sigismember((sigset_t *)saved, SIGPIPE)) {
        sigset_t p;
        int sig;
        sigemptyset(&p);
        if (!sigpending(&p) && sigismember(&p, SIGPIPE)) sigwait(&s, &sig);
    }
    return pthread_sigmask(SIG_SETMASK, (sigset_t *)saved, NULL);
}
#endif

/* ================================================================== both, on top of the above */

static int within(const char *s, size_t n, const char *t) { /* t in s, in any case and with either slash */
    const size_t k = strlen(t);
    size_t i, j;
    for (i = 0; i + k <= n; i++) {
        for (j = 0; j < k && (s[i + j] == '\\' ? '/' : TO_LOWER(s[i + j])) == t[j]; j++) {
        }
        if (j == k) return 1;
    }
    return 0;
}
/* name on $PATH, or as it is when it has a slash. What was found is remembered while $PATH stays. */
int ash_i_which(ash_shell *sh, const char *name, ash_buf *b) {
    ash_fam *fam = sh->fam;
    const char *path = ash_i_get(sh, "PATH"), *s, *q;
    size_t n;
    const int wsl = !strcmp(name, "bash") || !strcmp(name, "sh"); /* the bash of these folders starts another system */
    int e, found = E_NOENT;
    if (closed_off(sh) || !*name) return E_NOENT;
    if (strchr(name, '/') || (ASH_WIN && (strchr(name, '\\') || (IS_ALPHA(name[0]) && name[1] == ':')))) {
        ash_stat st;
        ash_i_puts(b, name);
        e = try_exe(sh, b);
        if (ASH_WIN && e == E_NOENT && !ash_i_stat(sh, name, 1, &st)) e = st.type == 'd' ? E_ISDIR : 0; /* ./script without a first line */
        return e;
    }
    if (!path) path = ASH_WIN ? "" : "/usr/local/bin:/usr/bin:/bin";
    ash_i_lock(&fam->m);
    if (fam->path_key.p && !strcmp(fam->path_key.p, path)) {
        for (q = fam->path_val.p, n = 0; q && n < fam->path_val.n; q = fam->path_val.p + n) {
            const char *v = q + strlen(q) + 1;
            if (!strcmp(q, name)) {
                ash_i_puts(b, v);
                break;
            }
            n += (size_t)(v - q) + strlen(v) + 1;
        }
    } else {
        fam->path_key.n = fam->path_val.n = 0;
        ash_i_puts(&fam->path_key, path);
    }
    ash_i_unlock(&fam->m);
    if (b->n) {
        ash_stat st;
        if (!ash_i_stat(sh, b->p, 1, &st) && st.type == 'f') return 0;
        b->n = 0;
        ash_i_lock(&fam->m);
        fam->path_val.n = 0;
        ash_i_unlock(&fam->m);
    }
    for (q = path; q;) {
        q = ash_i_list_next(q, &s, &n);
        if (!n && !q && ASH_WIN) break;
        if (ASH_WIN && wsl && (within(s, n, "/system32") || within(s, n, "/windowsapps"))) continue;
        b->n = 0;
        ash_i_put(b, n ? s : ".", n ? n : 1);
        ash_i_push_name(b, name);
        if (b->err) return ash_i_oom(sh), E_NOMEM;
        e = try_exe(sh, b);
        if (!e) {
            if (ash_i_is_abs(b->p)) {
                ash_i_lock(&fam->m);
                if (fam->path_val.n < 65536 && fam->path_key.p && !strcmp(fam->path_key.p, path)) {
                    ash_i_put(&fam->path_val, name, strlen(name) + 1);
                    ash_i_put(&fam->path_val, b->p, b->n + 1);
                    if (fam->path_val.err) ash_i_bfree(&fam->path_val);
                }
                ash_i_unlock(&fam->m);
            }
            return 0;
        }
        if (e == E_ACCES) found = e;
        if (e == E_NOMEM) return e;
    }
    b->n = 0;
    return found;
}

int64_t ash_i_until(int64_t ns) {
    const int64_t t = ash_i_mono();
    return t > INT64_MAX / 2 - ns ? INT64_MAX / 2 : t + ns;
}
void ash_i_unblock(ash_fam *fam, ash_token *t) {
    int i;
    for (i = 0; i < 200; i++) { /* it may be on the list and not yet where it waits */
        ash_blocked *b;
        int any = 0;
        ash_i_lock(&fam->m);
        for (b = fam->blocked; b; b = b->next)
            if (ash_i_token_below(b->tok, t)) any = 1, wake(b);
        ash_i_unlock(&fam->m);
        if (!any) return;
        nap(1000000);
    }
}
int ash_i_sleep(ash_shell *sh, int64_t ns) {
    const int64_t end = ash_i_until(ns);
    if (closed_off(sh)) return ash_i_tick(sh, 1);
    for (;;) {
        const int64_t left = end - ash_i_mono();
        if (ash_i_stopped(sh)) return 1;
        if (left <= 0) return 0;
        nap(left < 40000000 ? left : 40000000);
    }
}

void ash_i_tm(ash_shell *sh, int64_t t, int utc, ash_tm *tm) {
    int64_t days, sec;
    int y, m, d;
    struct tm l;
    const char *const tz = ash_i_get(sh, "TZ");
    memset(tm, 0, sizeof *tm);
    memcpy(tm->zone, "UTC", 4);
    if (tz && (!*tz || ash_i_index("UTC\0UTC0\0GMT\0GMT0\0", tz, strlen(tz)) >= 0)) utc = 1;
    if (!utc && local_fields(t, &l)) {
        const int off = (int)((ash_i_days(l.tm_year + 1900, l.tm_mon + 1, l.tm_mday) * 86400 + l.tm_hour * 3600 + l.tm_min * 60 + l.tm_sec) - t);
#if ASH_WIN
        int n = (off < 0 ? -off : off) / 60, k = 4; /* names here are whole phrases: it is +08 or +0530 */
        n += n / 60 * 40;
        if (n % 100 == 0) n /= 100, k = 2;
        for (*tm->zone = off < 0 ? '-' : '+'; k; n /= 10) tm->zone[k--] = (char)('0' + n % 10);
#else
        snprintf(tm->zone, sizeof tm->zone, "%.31s", l.tm_zone ? l.tm_zone : "");
#endif
        tm->off = off;
    }
    t += tm->off;
    days = t / 86400, sec = t % 86400;
    if (sec < 0) sec += 86400, days--;
    ash_i_civil(days, &y, &m, &d);
    tm->year = y, tm->mon = m, tm->day = d;
    tm->hour = (int)(sec / 3600), tm->min = (int)(sec / 60 % 60), tm->sec = (int)(sec % 60);
    tm->wday = (int)(((days + 4) % 7 + 7) % 7);
    tm->yday = (int)(days - ash_i_days(y, 1, 1));
}
int ash_i_untm(ash_shell *sh, const ash_tm *tm, int utc, int64_t *ns) {
    int64_t t = ash_i_days(tm->year, tm->mon, tm->day) * 86400 + tm->hour * 3600 + tm->min * 60 + tm->sec - tm->off;
    ash_tm a;
    if (!utc) {
        ash_i_tm(sh, t, 0, &a);
        ash_i_tm(sh, t - a.off, 0, &a);
        t -= a.off;
    }
    if (t > 9223372035 || t < -9223372035) return 0;
    *ns = t * NS;
    return 1;
}

#if ASH_WIN
ASH_TABLE(uint8_t) SIGNO[T_COUNT] = {0, 1, 2, 3, 15, 0, 10, 12, 13};
#else
ASH_TABLE(uint8_t) SIGNO[T_COUNT] = {0, SIGHUP, SIGINT, SIGQUIT, SIGTERM, 0, SIGUSR1, SIGUSR2, SIGPIPE};
#endif
int ash_i_signo(int t) { return SIGNO[t]; }

/* the one place where numbers with a fraction are printed: as the C library does it */
#if ASH_WIN
typedef double real;
#define TO_REAL strtod
#else
typedef long double real;
#define TO_REAL strtold
#endif
#ifdef _UCRT /* what its vsnprintf is; and 2.5 rounds to the even digit, as elsewhere */
#define PRINTED(s, n, fmt, a) __stdio_common_vsprintf(2 | 32, s, n, fmt, NULL, a)
#else
#define PRINTED vsnprintf
#endif
static void printed(ash_buf *b, const char *fmt, ...) {
    va_list a;
    int k;
    va_start(a, fmt);
    k = PRINTED(NULL, 0, fmt, a);
    va_end(a);
    if (k < 0 || ash_i_room(b, (size_t)k + 1)) return;
    va_start(a, fmt);
    b->n += (size_t)PRINTED(b->p + b->n, (size_t)k + 1, fmt, a);
    va_end(a);
}
int ash_i_double(ash_buf *b, const char *fmt, const char *s) {
    char f[64], *end;
    const size_t n = strlen(fmt);
    uint32_t cp;
    real v;
    if (n + 2 > sizeof f) return E_INVAL;
    memcpy(f, fmt, n + 1);
    if (!ASH_WIN) f[n] = f[n - 1], f[n - 1] = 'L', f[n + 1] = 0;
    if (*s == '\'' || *s == '"') ash_i_utf8(s + 1, strlen(s + 1), &cp), v = (real)cp, end = strchr(s, 0);
    else v = TO_REAL(s, &end);
    printed(b, f, v);
    while (IS_SPACE(*end)) end++;
    return *end || (end == s && *s) ? E_INVAL : 0;
}
double ash_i_strtod(const char *s, const char **end) {
    char *e;
    const double v = strtod(s, &e);
    if (end) *end = e;
    return v;
}
void ash_i_put_real(ash_buf *b, const char *fmt, double v) { printed(b, fmt, v); }
