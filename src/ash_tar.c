/*
 * ash_tar.c - tar: ustar and PAX archives, through acuens/pack when they are compressed; unzip.
 *
 * An archive is not to be trusted, of either kind. Nothing in it makes, changes or links to anything outside the directory
 * it is unpacked in:
 *   - a name with a "..", a backslash or a drive is refused; on Windows also what Windows takes for a
 *     device, a stream or another name; a / in front is taken off, as GNU tar does;
 *   - every directory on the way is looked at for each member, and one that is a symbolic link is refused,
 *     whoever made it. What has the last name stays until something new is complete beside it, and that
 *     takes its place: nothing is ever written through a link, symbolic or hard;
 *   - a symbolic link may go up only at its front and not above the top, so that no directory that is
 *     replaced later takes it elsewhere; links that are there are followed to see where it ends, and each
 *     is held to the same;
 *   - a hard link needs a regular file that is reached the same careful way.
 * That refuses one member, and the status is 2 in the end. A header that does not add up, or data that ends
 * early, ends everything. The rest, messages and output, is GNU tar 1.35, and UnZip 6.00 by Info-ZIP.
 */
#include "ash_internal.h"
#ifndef ASH_NO_PACK
#include "acuens_pack.h"
#endif

enum {
    BLOCK = 512,
    RECORD = 20 * BLOCK,    /* an archive is written in whole ones */
    ROOM = 1 << 17,
    MAX_EXTENDED = 1 << 20, /* bytes of a PAX header, or of a long name */
    MAX_MEMBERS = 1 << 22,  /* headers of an archive that is read */
    MAX_NAME = 4095,        /* bytes of a name that is unpacked, and of where a link leads; directories: ASH_MAX_TREE_DEPTH */
    MAX_LINKS = 40,         /* symbolic links one after another */
    CHAINS = 4096
};
enum { T_c = 1, T_x = 2, T_t = 4, T_z = 8, T_v = 16, T_a = 32, T_O = 64, T_k = 128, T_m = 256, T_p = 512, T_f = 1024, T_C = 2048, T_ZSTD = 4096, T_NUM = 1 << 15 };
enum { K_PATH, K_LINK, K_SIZE, K_MTIME, K_UID, K_GID, K_UNAME, K_GNAME, KEYS };
ASH_TABLE(char) KEY[] = "path\0linkpath\0size\0mtime\0uid\0gid\0uname\0gname\0";

typedef struct where { /* an operand, and the directory -C had come to */
    const char *name, *dir;
    int found;
} where;
typedef struct seen { /* a file with several names that is in the archive: what comes later is a link to it */
    uint64_t dev, ino;
    size_t next, name; /* of the chain, from 1; of tar.names */
} seen;
typedef struct later { /* what a directory is to be when all is in it; its name is in front */
    const char *dir;
    int64_t mtime;
    unsigned mode;
    size_t n;
} later;
typedef struct tar {
    ash_call *c;
    unsigned o;
    int strip;
    const char *file, *dir;
    char **pats; /* --exclude */
    where *at;
    size_t pats_n, at_n;
    /* had: what was taken off in front. The rest is of the member that was read; ext: PAX, for all that follows and for the next one */
    ash_buf path, made /* the name for now of what comes to be `path` */, spare, more, text, names, seen, dirs, shown[2], had[2], name, link, user[2], ext[2][KEYS];
    unsigned has[2]; /* it stays behind the buffers: close_all */
    int side;
    char type;   /* as ls shows it; h a link, V a volume's name, S one with holes, ? not known */
    char letter; /* as it is in the header */
    unsigned mode;
    int64_t size, sec, id[2], major, minor; /* id: user and group */
    int nsec;
    uint64_t blocks;
    uint32_t members;
    /* the archive */
    ash_file *f; /* what is written: the archive, or a member */
    int partial, wide, to_err; /* f is half a member; how wide -tv has become; where -v goes */
    uint8_t *raw, *out;
    size_t raw_n, out_at, out_n;
    uint64_t total;
    ash_stat self;
    struct tar *twin; /* reads the same compressed archive once more, and knows this one: sound */
    ash_in aside;
    size_t *chain, cut;
    int64_t mtime; /* --mtime */
    int zip, ended;
#ifndef ASH_NO_PACK
    apack_zenc *ge; /* the stream: one of the four */
    apack_zdec *gd;
    apack_zstd_enc *ze;
    apack_zstd_dec *zd;
#endif
} tar;

static void close_all(void *p) {
    tar *const t = (tar *)p;
    size_t i;
    ash_i_file_unref(t->f);
    ash_i_in_close(&t->aside);
    if (t->partial) ash_i_unlink(t->c->sh, ash_i_str(&t->made)); /* half a file is none */
    for (i = offsetof(tar, path); i < offsetof(tar, has); i += sizeof(ash_buf)) ash_i_bfree((ash_buf *)(void *)((char *)p + i));
#ifndef ASH_NO_PACK
    apack_zenc_free(t->ge);
    apack_zdec_free(t->gd);
    apack_zstd_enc_free(t->ze);
    apack_zstd_dec_free(t->zd);
#endif
}
static void steps(const tar *t, size_t bytes) {
    if (ash_i_tick(t->c->sh, 1) || ash_i_spend(t->c->sh, bytes)) ash_i_quit(t->c, 1);
}
static const char *shown(tar *t, const char *s) { /* good for this one and the next */
    ASH_TABLE(char) C[] = "\a\b\t\n\v\f\r\\", E[] = "abtnvfr\\";
    ash_buf *b;
    size_t n = strlen(s), i;
    const char *p, *q;
    uint32_t cp;
    int k, bad = 0;
    for (p = s, i = 0; i < n && !bad; i++) bad = (uint8_t)p[i] < 32 || p[i] == '\\' || (uint8_t)p[i] > 126;
    if (!bad) return s;
    b = &t->shown[t->side ^= 1], b->n = 0;
    for (; n; s += k, n -= (size_t)k) {
        k = ash_i_utf8(s, n, &cp);
        if (k && cp && cp < 128 && (q = strchr(C, (int)cp)) != NULL) {
            ash_i_putc(b, '\\'), ash_i_putc(b, E[q - C]);
        } else if (!k || cp < 32 || (cp > 126 && cp < 160)) {
            if (!k) k = 1;
            for (i = 0; i < (size_t)k; i++) ash_i_fmt(b, "\\%c%c%c", '0' + ((uint8_t)s[i] >> 6), '0' + ((uint8_t)s[i] >> 3 & 7), '0' + (s[i] & 7));
        } else {
            ash_i_put(b, s, (size_t)k);
        }
    }
    return ash_i_xstr(t->c, b);
}

/* ------------------------------------------------------------------ messages */

static void finish(tar *t);
static int close_new(tar *t, int good, unsigned mode, int64_t mtime);
ASH_NORETURN static void gone(tar *t) {
    if (t->partial) close_new(t, 0, 0, 0);
    finish(t);
    if (t->twin) finish(t->twin);
    ash_i_err(t->c, "Error is not recoverable: exiting now");
    ash_i_quit(t->c, 2);
}
#define FATAL(t, ...) (ash_i_err((t)->c, __VA_ARGS__), gone(t))
#define WARN(t, ...) ash_i_say((t)->c->sh, "tar: " __VA_ARGS__) /* the status stays */
static void cannot(tar *t, const char *what, const char *name, int e) { ash_i_err(t->c, "%s: Cannot %s: %e", shown(t, name), what, e); }
static void too_short(tar *t) { FATAL(t, "Unexpected EOF in archive"); }
static void tell(tar *t, const char *name) { /* -v */
    if (!(t->o & T_v)) return;
    if (t->to_err) ash_i_say(t->c->sh, "%s", shown(t, name));
    else ash_i_outf(t->c, "%s\n", shown(t, name));
    ash_i_more(t->c);
}

/* ------------------------------------------------------------------ the bytes of an archive */

#ifndef ASH_NO_PACK
static int step(tar *t, const void *in, size_t n, size_t *used, size_t *made, int end) {
    *used = *made = 0;
    if (t->ge) return apack_zenc_run(t->ge, in, n, used, t->out, ROOM, made, end);
    if (t->gd) return apack_zdec_run(t->gd, in, n, used, t->out, ROOM, made, end);
    if (t->ze) return apack_zstd_enc_run(t->ze, in, n, used, t->out, ROOM, made, end);
    return apack_zstd_dec_run(t->zd, in, n, used, t->out, ROOM, made, end);
}
static void check(tar *t, int e) {
    if (e == APACK_ERR_NOMEM) ash_i_xoom(t->c);
    if (e < 0) FATAL(t, "%s: %s", shown(t, t->file), apack_strerror(e));
}
#endif
static void start(tar *t, int zip) { /* a stream: 1 gzip, 2 Zstandard */
    t->zip = zip;
    if (!zip) return;
#ifdef ASH_NO_PACK
    FATAL(t, "%s: neither gzip nor Zstandard is in this build", shown(t, t->file));
#else
    t->out = (uint8_t *)ash_i_xnew(t->c, ROOM);
    if (t->o & T_c) check(t, zip == 1 ? apack_zenc_new(&t->ge, APACK_GZIP, 6) : apack_zstd_enc_new(&t->ze, 3, 1, APACK_NO_LIMIT, NULL));
    else check(t, zip == 1 ? apack_zdec_new(&t->gd, APACK_GZIP, APACK_NO_LIMIT) : apack_zstd_dec_new(&t->zd, NULL, 0, APACK_NO_LIMIT));
#endif
}
static size_t some(tar *t, const char **p) { /* what is there to read; 0: the end */
    ash_in *const in = &t->c->in;
    for (;;) {
#ifndef ASH_NO_PACK
        if (t->zip && (t->out_at < t->out_n || t->ended)) return *p = (const char *)t->out + t->out_at, t->out_n - t->out_at;
#endif
        if (in->at == in->n && !in->eof) ash_i_fill(in);
        if (in->err == E_NOMEM) ash_i_xoom(t->c);
        if (in->err) cannot(t, "read", t->file, in->err), gone(t);
#ifndef ASH_NO_PACK
        if (t->zip) {
            size_t used;
            const int e = step(t, in->buf + in->at, in->n - in->at, &used, &t->out_n, in->eof);
            in->at += used, t->out_at = 0, t->ended = e > 0;
            check(t, !e && !used && !t->out_n && in->eof ? APACK_ERR_CORRUPT : e);
            steps(t, t->out_n);
            continue;
        }
#endif
        *p = in->buf + in->at;
        return in->n - in->at;
    }
}
static void open_archive(tar *t) {
    const int e = ash_i_in_open(t->c, &t->c->in, t->file);
    if (e) cannot(t, "open", t->file, e), gone(t);
}
static void use(tar *t, size_t n) { *(t->zip ? &t->out_at : &t->c->in.at) += n; }
static size_t take(tar *t, void *to, size_t n) { /* n bytes, or less at the end */
    size_t got = 0, k;
    const char *p;
    while (got < n && (k = some(t, &p)) != 0) {
        if (k > n - got) k = n - got;
        memcpy((char *)to + got, p, k);
        use(t, k), got += k;
    }
    return got;
}
/* the data of a member and what fills the last block, to f, or to standard output (out); 0, or why f does not take it */
static int data(tar *t, ash_file *f, int out) {
    int64_t left = t->size;
    size_t k, fill = (size_t)(-t->size & (BLOCK - 1));
    const char *p;
    int e = 0;
    t->blocks += (uint64_t)(left + (int64_t)fill) / BLOCK;
    while (left || fill) {
        if (!(k = some(t, &p))) too_short(t);
        if (left) {
            if ((int64_t)k > left) k = (size_t)left;
            if (f && !e) e = ash_i_write(t->c->sh, f, p, k);
            if (out) ash_i_out(t->c, p, k);
            if (t->c->oerr) ash_i_quit(t->c, 2);
            left -= (int64_t)k;
        } else {
            if (k > fill) k = fill;
            fill -= k;
        }
        use(t, k);
    }
    t->size = 0;
    return e;
}
static void sink(tar *t, const void *p, size_t n) {
    int e;
    if (!t->f) {
        ash_i_out(t->c, p, n);
        if (t->c->oerr) ash_i_quit(t->c, 2);
    } else if ((e = ash_i_write(t->c->sh, t->f, p, n)) != 0) {
        cannot(t, "write", t->file, e), gone(t);
    }
}
static void drain(tar *t, int end) { /* t->raw goes out */
    size_t n = t->raw_n;
    t->raw_n = 0, t->total += n;
    steps(t, n);
#ifndef ASH_NO_PACK
    if (t->zip) {
        const uint8_t *p = t->raw;
        size_t used, made;
        int e = 0;
        while (n || (end && !e)) {
            check(t, e = step(t, p, n, &used, &made, end));
            p += used, n -= used;
            sink(t, t->out, made);
            steps(t, made);
        }
        return;
    }
#endif
    (void)end;
    sink(t, t->raw, n);
}
static void put(tar *t, const void *p, size_t n) { /* p NULL: zeros */
    while (n) {
        size_t k = ROOM - t->raw_n;
        if (k > n) k = n;
        if (p) memcpy(t->raw + t->raw_n, p, k), p = (const char *)p + k;
        else memset(t->raw + t->raw_n, 0, k);
        t->raw_n += k, n -= k;
        if (t->raw_n == ROOM) drain(t, 0);
    }
}

/* ------------------------------------------------------------------ names */

static size_t part(const char *s) { return strcspn(s, "/"); }
static int up(const char *s) { return s[0] == '.' && s[1] == '.' && (!s[2] || s[2] == '/'); }
static int has_up(const char *s) {
    for (; *s; s += part(s), s += *s == '/')
        if (up(s)) return 1;
    return 0;
}
/* s without the root and any .. in front, which is told once; from: other names that must not be */
static const char *safer(tar *t, const char *s, int link) {
    const char *p = s + (t->o & T_c ? ash_i_root_len(s) : 0), *q;
    ash_buf *const had = &t->had[link];
    for (q = p; *q; q += part(q), q += *q == '/')
        if (up(q)) p = q + 2;
    while (*p == '/') p++;
    if (p > s && (had->n != (size_t)(p - s) || memcmp(had->p, s, had->n))) {
        had->n = 0;
        ash_i_put(had, s, (size_t)(p - s));
        WARN(t, "Removing leading `%s' from %s", shown(t, ash_i_xstr(t->c, had)), link ? "hard link targets" : "member names");
    }
    return *p ? p : *s ? "." : "";
}
static int matches(tar *t, const char *pat, const char *s, size_t n) { /* s, or a directory it is in; from any / on */
    size_t i, k;
    for (i = 0; i < n; i++) {
        if (i && s[i - 1] != '/') continue;
        for (k = i; k <= n; k++) {
            if (k < n && s[k] != '/') continue;
            steps(t, (k - i) * 4 + 256);
            if (ash_i_match_n(t->c->sh, pat, s + i, k - i, 0)) return 1;
        }
    }
    return 0;
}
static int excluded(tar *t, const char *s) {
    size_t i, n = strlen(s);
    while (n > 1 && s[n - 1] == '/') n--;
    for (i = 0; i < t->pats_n; i++)
        if (matches(t, t->pats[i], s, n)) return 1;
    return 0;
}
static int wanted(tar *t, const char *s) { /* it, or a directory it is in, is an operand, or there are none */
    size_t i, n;
    if (excluded(t, s)) return 0;
    for (i = 0; i < t->at_n; i++) {
        where *const w = &t->at[i];
        for (n = strlen(w->name); n > 1 && w->name[n - 1] == '/'; n--) {
        }
        if (strncmp(s, w->name, n) || (s[n] && s[n] != '/')) continue;
        w->found = 1, t->dir = w->dir;
        return 1;
    }
    steps(t, 16 * t->at_n);
    return !t->at_n;
}

/* ------------------------------------------------------------------ headers that are read */

ASH_TABLE(char) OUT_OF_RANGE[] = "Damaged header in archive: a number is out of range";
static int64_t number(tar *t, const uint8_t *p, size_t n) { /* octal, or GNU's binary one; blank: 0 */
    int64_t v = 0;
    size_t i = 0;
    if (*p & 0x80) { /* two's complement behind the first bit */
        v = (*p & 0x40 ? -64 : 0) + (*p & 0x3f);
        for (i = 1; i < n; i++) {
            if (v > INT64_MAX >> 8 || v < -(INT64_MAX >> 8)) goto bad;
            v = v * 256 + p[i];
        }
        return v;
    }
    while (i < n && p[i] == ' ') i++;
    for (; i < n && p[i] && p[i] != ' '; i++) {
        if (p[i] < '0' || p[i] > '7') goto bad;
        v = v * 8 + (p[i] - '0');
    }
    return v;
bad:
    FATAL(t, OUT_OF_RANGE);
}
static void text(tar *t, ash_buf *b, const void *p, size_t n) { /* up to a NUL */
    const char *const z = (const char *)memchr(p, 0, n);
    b->n = 0;
    ash_i_put(b, p, z ? (size_t)(z - (const char *)p) : n);
    ash_i_xstr(t->c, b);
}
static void malformed(tar *t) { FATAL(t, "Malformed extended header"); }
static void records(tar *t, int which) { /* t->text: "LENGTH KEY=VALUE\n"... */
    char *p = t->text.p, *const end = p + t->text.n;
    while (p < end) {
        char *q = p, *eq;
        size_t n = 0;
        int k;
        for (; q < end && IS_DIGIT(*q) && n < MAX_EXTENDED; q++) n = n * 10 + (size_t)(*q - '0');
        if (q == p || q == end || *q != ' ' || n > (size_t)(end - p) || p + n < q + 3 || p[n - 1] != '\n') malformed(t);
        q++, p += n;
        if (!(eq = (char *)memchr(q, '=', (size_t)(p - q))) || eq == q) malformed(t);
        *eq++ = 0;
        k = ash_i_index(KEY, q, (size_t)(eq - 1 - q));
        if (k >= 0) {
            if (memchr(eq, 0, (size_t)(p - 1 - eq))) malformed(t);
            text(t, &t->ext[which][k], eq, (size_t)(p - 1 - eq));
            t->has[which] |= 1u << k;
        } else if (!strncmp(q, "GNU.sparse.", 11)) {
            t->has[which] |= 1u << KEYS;
        }
        steps(t, n);
    }
}
static const ash_buf *extended(const tar *t, int k) { /* what stands for a field of the header */
    int i;
    for (i = 1; i >= 0; i--)
        if (t->has[i] >> k & 1) return t->ext[i][k].n ? &t->ext[i][k] : NULL; /* an empty one takes back what was said */
    return NULL;
}
static void said(tar *t, ash_buf *to, int k, const uint8_t *p, size_t n) {
    const ash_buf *const b = extended(t, k);
    if (b) text(t, to, b->p, b->n);
    else text(t, to, p, n);
}
static int64_t field(tar *t, int k, const uint8_t *p, size_t n) {
    const ash_buf *const b = extended(t, k);
    int64_t v;
    if (!b) return number(t, p, n);
    if (!ash_i_int(b->p, &v)) malformed(t);
    return v;
}
static void when(tar *t, const uint8_t *p) {
    const ash_buf *const b = extended(t, K_MTIME);
    const int64_t far = INT64_C(1) << 40; /* the year 36812: times are shown up to there */
    const char *s;
    int neg, scale = 100000000;
    t->nsec = 0;
    if (!b) {
        t->sec = number(t, p, 12);
    } else {
        s = b->p, neg = *s == '-', s += neg;
        if (!IS_DIGIT(*s)) malformed(t);
        for (t->sec = 0; IS_DIGIT(*s); s++)
            if (t->sec <= far) t->sec = t->sec * 10 + (*s - '0');
        if (*s == '.')
            for (s++; IS_DIGIT(*s); s++, scale /= 10) t->nsec += (*s - '0') * scale;
        if (*s) malformed(t);
        if (neg) t->sec = -t->sec - (t->nsec > 0), t->nsec = t->nsec ? 1000000000 - t->nsec : 0;
    }
    t->sec = t->sec > far ? far : t->sec < -far ? -far : t->sec;
}
static int block(tar *t, uint8_t *h) { /* 1; 0: zeros; -1: the end, or not a whole one */
    const size_t n = take(t, h, BLOCK);
    size_t i;
    if (n < BLOCK) {
        if (n && t->blocks) too_short(t);
        return -1;
    }
    t->blocks++;
    for (i = 0; i < BLOCK; i++)
        if (h[i]) return 1;
    return 0;
}
static int adds_up(const uint8_t *h) { /* the checksum is the one of its bytes, unsigned or signed */
    int i, is = 0, plain = 0, sign = 0;
    for (i = 0; i < BLOCK; i++) {
        const int in = i >= 148 && i < 156 ? ' ' : h[i];
        plain += in, sign += (int8_t)in;
    }
    for (i = 148; i < 156 && h[i] == ' '; i++) {
    }
    for (; i < 156 && (h[i] & 0xf8) == '0'; i++) is = is * 8 + h[i] - '0';
    return is == plain || is == sign;
}
static int next(tar *t) { /* the header of the next member: 1, or 0 */
    uint8_t h[BLOCK];
    int i, k, extra = 0, posix;
    t->has[1] = 0;
    for (;;) {
        if ((k = block(t, h)) <= 0) {
            if (extra) too_short(t);
            if (!k && block(t, h)) WARN(t, "A lone zero block at %d", (int)t->blocks);
            if (t->blocks) return 0; /* no zeros at the end: GNU tar says nothing, either */
        }
        if (k < 0 || !adds_up(h)) {
            if (t->blocks > 1) FATAL(t, "Damaged header in archive: its checksum is wrong");
            ash_i_err(t->c, "This does not look like a tar archive");
            ash_i_err(t->c, "Exiting with failure status due to previous errors");
            ash_i_quit(t->c, 2);
        }
        if (++t->members > MAX_MEMBERS) FATAL(t, "Too many members in archive");
        steps(t, 0);
        t->letter = (char)h[156];
        k = ash_i_index("x\0g\0X\0L\0K\0", &t->letter, 1);
        if (k < 0 || !t->letter) break;
        t->size = number(t, h + 124, 12);
        if (t->size < 0 || t->size > MAX_EXTENDED || (size_t)t->size > ash_i_budget(t->c)) FATAL(t, "Extended header is too large");
        t->text.n = 0;
        if (ash_i_room(&t->text, (size_t)t->size + 1)) ash_i_xoom(t->c);
        if (take(t, t->text.p, (size_t)t->size) < (size_t)t->size) too_short(t);
        t->text.p[t->text.n = (size_t)t->size] = 0;
        t->size = -t->size & (BLOCK - 1);
        if (take(t, h, (size_t)t->size) < (size_t)t->size) too_short(t);
        t->blocks += (t->text.n + BLOCK - 1) / BLOCK;
        if (k < 3) records(t, k != 1);
        else text(t, &t->ext[1][k - 3], t->text.p, t->text.n), t->has[1] |= 1u << (k - 3);
        extra |= k != 1; /* what is said of all may be the last */
    }
    posix = !memcmp(h + 257, "ustar", 6), k = !memcmp(h + 257, "ustar", 5);
    said(t, &t->name, K_PATH, h, 100);
    if (posix && h[345] && !extended(t, K_PATH)) { /* its front */
        text(t, &t->link, h + 345, 155);
        ash_i_putc(&t->link, '/');
        ash_i_put(&t->link, t->name.p, t->name.n);
        text(t, &t->name, ash_i_xstr(t->c, &t->link), t->link.n);
    }
    said(t, &t->link, K_LINK, h + 157, 100);
    for (i = 0; i < 2; i++) said(t, &t->user[i], K_UNAME + i, h + 265 + 32 * i, k ? 32 : 0);
    t->mode = (unsigned)number(t, h + 100, 8) & 07777;
    for (i = 0; i < 2; i++) t->id[i] = field(t, K_UID + i, h + 108 + 8 * i, 8);
    t->size = field(t, K_SIZE, h + 124, 12);
    if (t->size < 0 || t->size > INT64_MAX - BLOCK) FATAL(t, OUT_OF_RANGE);
    when(t, h + 136);
    i = t->letter ? ash_i_index("0\0" "7\0" "1\0" "2\0" "3\0" "4\0" "5\0" "6\0" "D\0" "V\0" "S\0" "M\0", &t->letter, 1) : 0;
    t->type = i < 0 ? '?' : "--hlcbdpdVSS"[i];
    if (t->type == '-' && t->name.n && t->name.p[t->name.n - 1] == '/') t->type = 'd';
    if (t->type == 'h') t->size = 0;
    if (t->type == 'c' || t->type == 'b') t->major = number(t, h + 329, 8), t->minor = number(t, h + 337, 8);
    if (t->letter == 'S')
        for (i = h[482]; i; i = h[504])
            if (block(t, h) < 0) too_short(t);
    if ((t->has[0] | t->has[1]) >> KEYS & 1) t->type = 'S';
    return 1;
}
static const char *letter(tar *t) {
    char s[2];
    s[0] = t->letter, s[1] = 0;
    return shown(t, ash_i_xdup(t->c, s, 1));
}
static void list(tar *t) {
    ash_call *const c = t->c;
    ash_buf *const b = &c->out;
    ash_stat s;
    ash_tm tm;
    char m[11];
    size_t from;
    int i;
    if (!(t->o & T_v)) {
        ash_i_outf(c, "%s\n", shown(t, t->name.p));
        return;
    }
    s.type = t->type == 'S' || t->type == '-' ? 'f' : t->type, s.mode = t->mode;
    ash_i_modestr(&s, m);
    if (t->letter == '7') *m = 'C';
    ash_i_outf(c, "%s ", m);
    from = b->n;
    for (i = 0; i < 2; i++) {
        if (i) ash_i_putc(b, '/');
        if (t->user[i].n && !(t->o & T_NUM)) ash_i_puts(b, shown(t, t->user[i].p));
        else ash_i_puti(b, t->id[i]);
    }
    t->more.n = 0;
    if (t->type == 'c' || t->type == 'b') ash_i_fmt(&t->more, "%l,%l", t->major, t->minor);
    else ash_i_fmt(&t->more, "%l", t->size);
    from = b->n - from;
    if (from + 1 + t->more.n > (size_t)t->wide) t->wide = (int)(from + 1 + t->more.n);
    ash_i_fmt(b, "%*s ", t->wide - (int)from, ash_i_xstr(c, &t->more));
    ash_i_tm(c->sh, t->sec, 0, &tm);
    ash_i_date(b, "%Y-%m-%d %H:%M", &tm, 0);
    ash_i_fmt(b, " %s", shown(t, t->name.p));
    if (t->type == 'l') ash_i_fmt(b, " -> %s", shown(t, t->link.p));
    if (t->type == 'h') ash_i_fmt(b, " link to %s", shown(t, safer(t, t->link.p, 1)));
    if (t->type == 'V') ash_i_puts(b, "--Volume Header--");
    if (t->type == '?') ash_i_fmt(b, " unknown file type \342\200\230%s\342\200\231", letter(t));
    ash_i_putc(b, '\n');
}

/* ------------------------------------------------------------------ -x */

/* a part of a name that means something else than a name; before that: the whole name */
static int unsafe(const char *s) {
#if ASH_WIN
    ASH_TABLE(char) DEVICE[] = "CON\0PRN\0AUX\0NUL\0CONIN$\0CONOUT$\0COM\0LPT\0";
    char d[8];
    for (; *s; s += part(s), s += *s == '/') {
        const size_t n = part(s), k = strcspn(s, "./ ");
        size_t i;
        int dev;
        if (n && !(n == 1 && *s == '.') && (s[n - 1] == '.' || s[n - 1] == ' ')) return 1;
        for (i = 0; i < n; i++)
            if ((uint8_t)s[i] < 32 || strchr("<>:\"|?*\\", s[i])) return 1;
        for (i = 0; i < k && i < 7; i++) d[i] = (char)TO_UPPER(s[i]);
        dev = k < 8 ? ash_i_index(DEVICE, d, k) : -1;
        if (dev >= 0 && dev < 6) return 1;
        if (k > 3 && ash_i_index(DEVICE, d, 3) > 5 && ((k == 4 && IS_DIGIT(d[3])) || (k == 5 && d[3] == '\302'))) return 1; /* COM1, and COM with a small 1 */
    }
    return 0;
#else
    return (IS_ALPHA(s[0]) && s[1] == ':') || strchr(s, '\\') != NULL;
#endif
}
/* Before the first thing that is there is replaced, all of a compressed archive is read, for its checksum is at the end: when that
 * is wrong, or anything on the way, all is over now. From a pipe it can be read once only. */
static void turn(tar *v) { /* to the other one of two open archives */
    char *const a = (char *)&v->c->in, *const b = (char *)&v->aside;
    size_t i;
    for (i = 0; i < sizeof v->aside; i++) {
        const char c = a[i];
        a[i] = b[i], b[i] = c;
    }
}
static void sound(tar *t) {
    tar *const v = t->twin;
    const char *p;
    size_t k;
    if (!v) return;
    t->twin = NULL;
    turn(v);
    open_archive(v);
    start(v, t->zip);
    while ((k = some(v, &p)) != 0) use(v, k);
    turn(v);
}
static int look(tar *t, ash_buf *b, ash_stat *s) { return ash_i_stat(t->c->sh, ash_i_xstr(t->c, b), 0, s); }
/* t->path: name below t->dir, its directories looked at, and made if make; 0 or E_*. How many parts there are: *parts */
static int way(tar *t, const char *name, int make, int *parts) {
    ash_buf *const b = &t->path;
    ash_stat s;
    int e;
    size_t n;
    b->n = 0, *parts = 0;
    ash_i_puts(b, t->dir);
    if (strlen(name) > MAX_NAME) return E_NAMETOOLONG;
    for (; *name; name += n, name += *name == '/') {
        n = part(name);
        if (!n || (n == 1 && *name == '.')) continue;
        if (up(name)) return E_ACCES; /* it does not come to this */
        if (*parts) {
            e = look(t, b, &s);
            if (e == E_NOENT && make) e = ash_i_mkdir(t->c->sh, b->p, 0777);
            else if (!e && s.type != 'd') e = E_NOTDIR; /* a link to one is none */
            if (e) return e;
            steps(t, 0);
            ash_i_putc(b, '/');
        }
        if (++*parts > ASH_MAX_TREE_DEPTH) return E_NAMETOOLONG;
        ash_i_put(b, name, n);
    }
    if (!b->n) ash_i_putc(b, '.');
    ash_i_xstr(t->c, b);
    return 0;
}
static int spot(tar *t, int parts) { /* t->made: t->path, or a new name beside it when something is there; 0 or E_* */
    ash_buf *const b = &t->made;
    ash_stat s;
    const int e = look(t, &t->path, &s);
    if (!parts) return E_ISDIR;
    if (e && e != E_NOENT) return e;
    if (!e && t->o & T_k) return E_EXIST;
    if (!e) sound(t);
    b->n = 0;
    ash_i_put(b, t->path.p, e ? t->path.n : (size_t)(ash_i_base(t->path.p) - t->path.p));
    if (!e) ash_i_puts(b, ".tar.XXXXXXXX");
    ash_i_xstr(t->c, b);
    return e ? 0 : ash_i_mktemp(t->c->sh, ash_i_xdup(t->c, b->p, b->n), 0, 1, b);
}
static int settle(tar *t, int dir) { /* t->made is complete, and gets its name; 0 or E_* */
    ash_shell *const sh = t->c->sh;
    ash_stat s;
    int e = 0;
    if (!strcmp(t->made.p, t->path.p)) return 0;
    if (!look(t, &t->path, &s) && s.type == 'd' && ash_i_rmdir(sh, t->path.p)) e = E_EXIST; /* an empty one goes, as with GNU tar */
    if (dir) ash_i_unlink(sh, t->path.p);
    if (!e) e = ash_i_rename(sh, t->made.p, t->path.p);
    if (e) ash_i_unlink(sh, t->made.p), ash_i_rmdir(sh, t->made.p);
    return e;
}
static int place(tar *t, int parts, int type, const char *to, unsigned mode) { /* a directory, a symbolic or a hard link; 0 or E_* */
    ash_shell *const sh = t->c->sh;
    int e = spot(t, parts);
    if (!e) e = type == 'd' ? ash_i_mkdir(sh, t->made.p, mode) : type == 'l' ? ash_i_symlink(sh, to, t->made.p) : ash_i_link(sh, to, t->made.p);
    return e ? e : settle(t, type == 'd');
}
/* A symbolic link t->path to `to`: 1 when it would lead out of t->dir, now or once directories are links */
static int leads_out(tar *t, const char *to) {
    ash_buf *const b = &t->spare, *const rest = &t->more;
    const size_t top = strlen(t->dir);
    ash_stat s;
    size_t n;
    int hops, down;
    b->n = rest->n = 0;
    ash_i_put(b, t->path.p, (size_t)(ash_i_base(t->path.p) - t->path.p));
    ash_i_puts(rest, to);
    for (hops = 0; hops < MAX_LINKS; hops++) {
        const char *p = ash_i_xstr(t->c, rest);
        if (ash_i_root_len(p) || (ASH_WIN && strpbrk(p, "\\:"))) return 1;
        for (down = 0; *p; p += n, p += *p == '/') {
            n = part(p);
            if (!n || (n == 1 && *p == '.')) continue;
            if (up(p)) {
                if (down || b->n <= top) return 1;
                for (b->n--; b->n > top && b->p[b->n - 1] != '/'; b->n--) {
                }
                continue;
            }
            down = 1;
            ash_i_put(b, p, n);
            steps(t, 0);
            if (!look(t, b, &s) && s.type == 'l') { /* go on where that one leads */
                ash_buf *const x = &t->text;
                x->n = 0;
                if (has_up(p + n) || ash_i_readlink(t->c->sh, b->p, x)) return 1; /* a .. behind a name: that depends on what the name is */
                ash_i_putc(x, '/');
                ash_i_puts(x, p + n);
                ash_i_xstr(t->c, x);
                rest->n = 0; /* p is no more */
                ash_i_put(rest, x->p, x->n);
                b->n -= n, down = -1;
                break;
            }
            ash_i_putc(b, '/');
        }
        if (down >= 0) return 0;
    }
    return 1;
}
static void attributes(tar *t, const char *path, unsigned mode, int64_t mtime) {
    ash_shell *const sh = t->c->sh;
    if (!(t->o & T_m)) ash_i_utimes(sh, path, INT64_MIN, mtime);
    if (t->o & T_p) ash_i_chmod(sh, path, mode);
    else if (ASH_WIN && !(mode & 0200)) ash_i_chmod(sh, path, mode); /* read-only is all there is */
}
static void finish(tar *t) { /* the directories, from the last to the first: nothing changes in them any more */
    later d;
    ash_stat s;
    int parts;
    while (t->dirs.n) {
        t->dirs.n -= sizeof d;
        memcpy(&d, t->dirs.p + t->dirs.n, sizeof d);
        t->dirs.n -= d.n;
        t->dir = d.dir;
        if (way(t, t->dirs.p + t->dirs.n, 0, &parts) || look(t, &t->path, &s) || s.type != 'd') continue; /* it was replaced */
        attributes(t, t->path.p, d.mode, d.mtime);
        if (!(t->o & T_p)) ash_i_chmod(t->c->sh, t->path.p, d.mode & 0777 & ~t->c->sh->mask);
    }
}
static void refuse(tar *t, const char *name, const char *to, const char *why) {
    if (to) ash_i_err(t->c, "%s: Cannot %s to '%s': %s", shown(t, name), t->type == 'l' ? "create symlink" : "hard link", shown(t, to), why);
    else ash_i_err(t->c, "%s: Cannot %s: %s", shown(t, name), t->type == 'd' ? "mkdir" : t->type == 'p' ? "mkfifo" : t->type == 'c' || t->type == 'b' ? "mknod" : "open", why);
}
static int open_new(tar *t, const char *name, unsigned mode) { /* t->f: a new file of that name; 0 or E_* */
    int parts, e = way(t, name, 1, &parts);
    if (!e) e = spot(t, parts);
    if (!e) e = ash_i_open(t->c->sh, t->made.p, HOW_WRITE | HOW_CREATE | HOW_EXCL, mode & 0777, &t->f);
    t->partial = !e;
    return e;
}
static int close_new(tar *t, int good, unsigned mode, int64_t mtime) { /* 0 or E_*; what is not good goes */
    ash_i_file_unref(t->f);
    t->f = NULL, t->partial = 0;
    if (!good) return ash_i_unlink(t->c->sh, t->made.p), 0;
    attributes(t, t->made.p, mode, mtime);
    return settle(t, 0);
}
static int new_dir(tar *t, const char *name, unsigned mode, int64_t mtime, int *made) {
    ash_stat s;
    later d;
    int parts, e = way(t, name, 1, &parts);
    *made = !e && parts && (look(t, &t->path, &s) || s.type != 'd');
    if (*made) e = place(t, parts, 'd', NULL, (mode & 0777) | 0700);
    if (e || (!*made && t->o & T_k)) return e;
    memset(&d, 0, sizeof d);
    d.dir = t->dir, d.mtime = mtime, d.mode = mode, d.n = strlen(name) + 1;
    if (t->dirs.n > ash_i_budget(t->c)) return E_NOMEM;
    ash_i_put(&t->dirs, name, d.n);
    ash_i_put(&t->dirs, &d, sizeof d);
    ash_i_xstr(t->c, &t->dirs);
    return 0;
}
ASH_TABLE(char) OUTSIDE[] = "it leads out of the directory";
static const char *new_link(tar *t, const char *name, const char *to) { /* a symbolic one: NULL, or why not */
    int parts, e = way(t, name, 1, &parts);
    if (!e && strlen(to) > MAX_NAME) e = E_NAMETOOLONG;
    if (!e && (!*to || leads_out(t, to))) return OUTSIDE;
    if (!e) e = place(t, parts, 'l', to, 0);
    if (e == E_NOMEM) ash_i_xoom(t->c);
    return e ? ash_i_errstr(e) : NULL;
}
static const char *stripped(const tar *t, const char *s) { /* "": not so many parts */
    int i;
    for (i = 0; i < t->strip && *s; i++) {
        s += part(s);
        while (*s == '/') s++;
    }
    return s;
}
static void unpack(tar *t) {
    ash_call *const c = t->c;
    const int64_t far = INT64_MAX / NS_IN_S - 1, mtime = (t->sec > far ? far : t->sec < -far ? -far : t->sec) * NS_IN_S + t->nsec;
    const char *name = stripped(t, safer(t, t->name.p, 0)), *to = NULL, *why = NULL;
    ash_stat s, was;
    int e = 0, parts = 0;
    const int file = t->type == '-' || t->type == '?';
    if (has_up(t->name.p)) {
        ash_i_err(c, "%s: Member name contains '..'", shown(t, t->name.p));
        return;
    }
    if (!t->name.n) ash_i_err(c, "Member without a name");
    if (!*name) return;
    tell(t, t->name.p);
    if (t->type == '?') WARN(t, "%s: Unknown file type '%s', extracted as normal file", shown(t, name), letter(t));
    if (t->type == 'V') return;
    if (t->type == 'S') {
        ash_i_err(c, "%s: Files with holes or in several volumes are not supported", shown(t, name));
        return;
    }
    if (t->o & T_O) {
        if (file) data(t, NULL, 1);
        return;
    }
    if (unsafe(name)) {
        ash_i_err(c, "%s: Member name is not safe", shown(t, name));
        return;
    }
    switch (t->type) {
        case 'd': e = new_dir(t, name, t->mode, mtime, &parts); break;
        case 'l': why = new_link(t, name, to = t->link.p); break;
        case 'h':
            to = stripped(t, safer(t, t->link.p, 1));
            if (has_up(t->link.p) || unsafe(to)) {
                why = OUTSIDE;
                break;
            }
            if ((e = way(t, to, 0, &parts)) != 0 || (e = look(t, &t->path, &s)) != 0) break;
            if (s.type != 'f') {
                why = "it is not a regular file";
                break;
            }
            t->names.n = 0;
            ash_i_put(&t->names, t->path.p, t->path.n);
            ash_i_xstr(c, &t->names);
            if ((e = way(t, name, 1, &parts)) != 0) break;
            if (!strcmp(t->names.p, t->path.p) || (!look(t, &t->path, &was) && was.dev == s.dev && was.ino == s.ino && s.dev | s.ino)) break; /* it is that file */
            e = place(t, parts, 'h', t->names.p, 0);
            break;
        case '-': case '?':
            if ((e = open_new(t, name, t->mode)) != 0) break;
            e = data(t, t->f, 0);
            if (e) cannot(t, "write", name, e);
            e = close_new(t, !e, t->mode, mtime);
            break;
        default: e = E_NOTSUP; break; /* devices and FIFOs are not for an archive to make */
    }
    if (e == E_NOMEM) ash_i_xoom(c);
    if (e || why) refuse(t, name, to, why ? why : ash_i_errstr(e));
}
static void read_archive(tar *t) {
    ash_call *const c = t->c;
    const char *p;
    size_t i;
    int e, zip = 0;
    open_archive(t);
    if (IS_TTY(c->in.f)) FATAL(t, "Refusing to read archive contents from terminal (missing -f option?)");
    while (c->in.n < 4 && ash_i_fill(&c->in)) {
    }
    if (c->in.n >= 4) {
        p = c->in.buf;
        zip = !memcmp(p, "\x1f\x8b", 2) ? 1 : !memcmp(p + 1, "\xb5\x2f\xfd", 3) || ((*p & 0xf0) == 0x50 && !memcmp(p + 1, "\x2a\x4d\x18", 3)) ? 2 : 0;
    }
    e = t->o & T_z ? 1 : t->o & T_ZSTD ? 2 : zip;
    if (e != zip) {
        p = e == 1 ? "gzip" : "zstd";
        FATAL(t, "%s: not in %s format", shown(t, t->file), p);
    }
    start(t, zip);
    if (zip && c->in.f->seek && strcmp(t->file, "-")) {
        t->twin = (tar *)ash_i_xnew(c, sizeof *t);
        t->twin->c = c, t->twin->o = t->o, t->twin->file = t->file, t->twin->twin = t;
        ash_i_later(c, close_all, t->twin);
    }
    while (next(t)) {
        const ash_mark m = ash_i_mark(&c->sh->mem);
        if (wanted(t, safer(t, t->name.p, 0))) t->o & T_t ? list(t) : unpack(t);
        ash_i_more(c);
        data(t, NULL, 0); /* what nobody took */
        ash_i_release(&c->sh->mem, m);
    }
    if (t->zip || !c->in.f->seek) /* the checksum of the stream is at its end; and who writes to a pipe is not cut off */
        while ((i = some(t, &p)) != 0) use(t, i);
    finish(t);
    for (i = 0; i < t->at_n; i++)
        if (!t->at[i].found) ash_i_err(c, "%s: Not found in archive", shown(t, t->at[i].name));
}

/* ------------------------------------------------------------------ -c */

static void octal(uint8_t *p, int n, uint64_t v) { /* n digits; 0 when it does not fit */
    if (v >> (3 * n)) v = 0;
    while (n--) p[n] = (uint8_t)('0' + (v & 7)), v >>= 3;
}
static void record(tar *t, int key, const char *v) {
    const char *const k = ash_i_nth(KEY, key);
    size_t n = strlen(k) + strlen(v) + 3, all = n + 1, x;
    for (;;) {
        size_t d = 1;
        for (x = all; x > 9; x /= 10) d++;
        if (n + d == all) break;
        all = n + d;
    }
    ash_i_fmt(&t->text, "%d %s=%s\n", (int)all, k, v);
}
static int ascii(const char *s) {
    while (*s && (uint8_t)*s < 128) s++;
    return !*s;
}
static void header(tar *t, int type, const char *name, const char *link, uint64_t size, const ash_stat *s) {
    const int64_t sec = s->mtime / NS_IN_S - (s->mtime % NS_IN_S < 0), ns = s->mtime - sec * NS_IN_S;
    const uint64_t many[3] = {size, s->uid, s->gid};
    const size_t n = strlen(name);
    ash_buf *const v = &t->spare;
    uint8_t h[BLOCK];
    size_t cut = 0;
    unsigned sum = 0;
    int i;
    memset(h, 0, sizeof h);
    if (type != 'x') {
        t->text.n = 0;
        if (n > 100) { /* the last / that leaves enough in front of it, as GNU tar cuts */
            cut = n > 156 ? 156 : name[n - 1] == '/' ? n - 1 : n;
            for (cut--; cut && name[cut] != '/'; cut--) {
            }
            if (n - cut - 1 > 100) cut = 0;
        }
        if ((n > 100 && !cut) || !ascii(name)) record(t, K_PATH, name);
        if (strlen(link) > 100 || !ascii(link)) record(t, K_LINK, link);
        for (i = 0; i < 3; i++) {
            v->n = 0, ash_i_putu(v, many[i]);
            if (many[i] >> (i ? 21 : 33)) record(t, i ? K_UID + i - 1 : K_SIZE, ash_i_xstr(t->c, v));
        }
        if (t->text.n || sec < 0 || sec >> 33) {
            v->n = 0;
            if (sec < 0) ash_i_putc(v, '-');
            ash_i_puti(v, sec < 0 ? -(sec + (ns > 0)) : sec);
            if (ns) {
                ash_i_fmt(v, ".%09l", sec < 0 ? NS_IN_S - ns : ns);
                while (v->n && v->p[v->n - 1] == '0') v->p[--v->n] = 0;
            }
            record(t, K_MTIME, ash_i_xstr(t->c, v));
        }
        ash_i_xstr(t->c, &t->text);
        if (t->text.n) {
            ash_stat x;
            memset(&x, 0, sizeof x);
            x.mode = 0644;
            header(t, 'x', "././@PaxHeader", "", t->text.n, &x);
            put(t, t->text.p, t->text.n);
            put(t, NULL, -t->text.n & (BLOCK - 1));
        }
    }
    memcpy(h, name + (cut ? cut + 1 : 0), cut ? n - cut - 1 : MIN(n, 100));
    memcpy(h + 345, name, cut);
    octal(h + 100, 7, s->mode);
    octal(h + 108, 7, s->uid), octal(h + 116, 7, s->gid);
    octal(h + 124, 11, size), octal(h + 136, 11, sec < 0 ? 0 : (uint64_t)sec);
    h[156] = (uint8_t)type;
    memcpy(h + 157, link, MIN(strlen(link), 100));
    memcpy(h + 257, "ustar\0" "00", 8);
    for (i = 0; !ASH_WIN && !(t->o & T_NUM) && type != 'x' && i < 2; i++) { /* Windows has no such numbers, and the name is nobody's business */
        ash_buf *const u = &t->user[i];
        if (!u->p || t->id[i] != (int64_t)many[i + 1]) {
            u->n = 0, t->id[i] = (int64_t)many[i + 1];
            if (ash_i_user((uint32_t)t->id[i], i, u)) u->n = 0, ash_i_putc(u, 0), u->n = 0;
            ash_i_xstr(t->c, u);
        }
        memcpy(h + 265 + 32 * i, u->p, MIN(u->n, 31));
    }
    memset(h + 148, ' ', 8);
    for (i = 0; i < BLOCK; i++) sum += h[i];
    octal(h + 148, 6, sum), h[154] = 0;
    put(t, h, BLOCK);
}
static const char *again(tar *t, const ash_stat *s, const char *name) { /* the name this file has in the archive already, or NULL */
    size_t *const head = &t->chain[(s->ino ^ s->ino >> 12 ^ s->dev) & (CHAINS - 1)], i;
    seen x;
    for (i = *head; i; i = x.next) {
        memcpy(&x, t->seen.p + (i - 1) * sizeof x, sizeof x);
        if (x.dev == s->dev && x.ino == s->ino) return t->names.p + x.name;
        steps(t, 0);
    }
    memset(&x, 0, sizeof x);
    x.dev = s->dev, x.ino = s->ino, x.next = *head, x.name = t->names.n;
    ash_i_put(&t->seen, &x, sizeof x);
    ash_i_put(&t->names, name, strlen(name) + 1);
    ash_i_xstr(t->c, &t->seen), ash_i_xstr(t->c, &t->names);
    *head = t->seen.n / sizeof x;
    if (t->seen.n + t->names.n > ash_i_budget(t->c)) FATAL(t, "Too many hard links");
    return NULL;
}
static void contents(tar *t, const char *path, uint64_t size) { /* c->copy: as much of it as was said */
    ash_call *const c = t->c;
    uint64_t left = size;
    ptrdiff_t n = 1;
    while (left && n > 0) {
        size_t k = ROOM - t->raw_n;
        if (k > left) k = (size_t)left;
        n = ash_i_read(c->sh, c->copy, t->raw + t->raw_n, k);
        if (n <= 0) break;
        left -= (uint64_t)n, t->raw_n += (size_t)n;
        if (t->raw_n == ROOM) drain(t, 0);
    }
    if (n < 0) {
        ash_i_err(c, "%s: Read error at byte %l, while reading %l bytes: %e", shown(t, path), (int64_t)(size - left), (int64_t)left, (int)-n);
    } else if (left) {
        const int st = c->st;
        ash_i_err(c, "%s: File shrank by %l bytes; padding with zeros", shown(t, path), (int64_t)left);
        c->st = st ? st : 1;
    }
    while (left) {
        const size_t k = left < ROOM ? (size_t)left : ROOM;
        put(t, NULL, k), left -= k;
    }
    put(t, NULL, -size & (BLOCK - 1));
}
static void add(void *ctx, const ash_ent *x) { /* c->path, with all that is in it */
    tar *const t = (tar *)ctx;
    ash_call *const c = t->c;
    ash_shell *const sh = c->sh;
    const char *path = c->path->p, *name = path + t->cut, *link, *in;
    ash_stat s, now;
    int e;
    (void)x;
    if (excluded(t, name)) return;
    steps(t, 0);
    if ((e = ash_i_stat(sh, path, 0, &s)) != 0) {
        cannot(t, "stat", name, e);
        return;
    }
    if (s.type != 'd' && t->self.ino | t->self.dev && s.ino == t->self.ino && s.dev == t->self.dev) {
        WARN(t, "%s: archive cannot contain itself; not dumped", shown(t, name));
        return;
    }
    if (t->mtime != INT64_MIN) s.mtime = t->mtime;
    in = safer(t, name, 0);
    if (s.type == 'd') {
        t->more.n = 0;
        ash_i_puts(&t->more, name);
        if (!t->more.n || t->more.p[t->more.n - 1] != '/') ash_i_putc(&t->more, '/');
        name = ash_i_xstr(c, &t->more);
        tell(t, name);
        in = safer(t, name, 0);
        header(t, '5', strcmp(in, ".") ? in : "./", "", 0, &s);
        if ((e = ash_i_each(c, NULL, add, t)) != 0) cannot(t, "open", c->path->p + t->cut, e);
        return;
    }
    if (s.type == 's' || !strchr("flp", s.type)) {
        if (s.type == 's') WARN(t, "%s: socket ignored", shown(t, name));
        else ash_i_err(c, "%s: Unknown file type; file ignored", shown(t, name));
        return;
    }
    if (s.nlink > 1 && s.dev | s.ino && (link = again(t, &s, in)) != NULL) {
        tell(t, name);
        header(t, '1', in, link, 0, &s);
        return;
    }
    if (s.type == 'l') {
        ash_buf *const b = &t->more;
        b->n = 0;
        if ((e = ash_i_readlink(sh, path, b)) != 0) {
            cannot(t, "readlink", name, e);
            return;
        }
        tell(t, name);
        header(t, '2', in, ash_i_xstr(c, b), 0, &s);
        return;
    }
    if (s.type == 'f') {
        if ((e = ash_i_open(sh, path, HOW_READ, 0, &c->copy)) != 0) {
            cannot(t, "open", name, e);
            return;
        }
        if (!ash_i_os_fstat(c->copy, &now)) s.size = now.size;
    }
    tell(t, name);
    header(t, s.type == 'p' ? '6' : '0', in, "", s.type == 'p' ? 0 : s.size, &s);
    if (s.type == 'p') return;
    contents(t, name, s.size);
    ash_i_file_unref(c->copy);
    c->copy = NULL;
    if (s.nlink > 1) safer(t, name, 1);
}
static void write_archive(tar *t) {
    ash_call *const c = t->c;
    ash_file *out = c->sh->fd[1];
    const int std = !strcmp(t->file, "-");
    const size_t n = strlen(t->file);
    int e, zip = t->o & T_z ? 1 : t->o & T_ZSTD ? 2 : 0;
    size_t i;
    if (!t->at_n) c->bad = 2, ash_i_misuse(c, "Cowardly refusing to create an empty archive");
    for (i = n; t->o & T_a && !zip && i && t->file[i - 1] != '/'; i--) {
        ASH_TABLE(char) SUFFIX[] = ".gz\0.tgz\0.taz\0.zst\0.tzst\0.bz2\0.tz2\0.tbz2\0.tbz\0.lz\0.lzma\0.tlz\0.lzo\0.xz\0.txz\0.Z\0.taZ\0";
        const int k = ash_i_index(SUFFIX, t->file + i - 1, n - i + 1);
        if (k > 4) FATAL(t, "%s: This compression is not supported", shown(t, t->file));
        if (k >= 0) zip = k > 2 ? 2 : 1;
    }
    if (std && out && IS_TTY(out)) FATAL(t, "Refusing to write archive contents to terminal (missing -f option?)");
    t->raw = (uint8_t *)ash_i_xnew(c, ROOM);
    t->chain = (size_t *)ash_i_xnew(c, CHAINS * sizeof *t->chain);
    start(t, zip);
    t->to_err = std;
    if (!std && (e = ash_i_open(c->sh, t->file, HOW_WRITE | HOW_CREATE | HOW_TRUNC, 0666, &out)) != 0) cannot(t, "open", t->file, e), gone(t);
    if (!std) t->f = out;
    if (!out || A_GET(&out->kind) != F_OS || ash_i_os_fstat(out, &t->self) || t->self.type != 'f') t->self.dev = t->self.ino = 0; /* /dev/null may be in it */
    for (i = 0; i < t->at_n; i++) {
        const where *const w = &t->at[i];
        const char *const dir = ash_i_is_abs(w->name) ? "" : w->dir;
        t->cut = strlen(dir);
        ash_i_set_path(c, ash_i_xfmt(c, "%s%s", dir, w->name));
        add(t, NULL);
    }
    put(t, NULL, 2 * BLOCK);
    put(t, NULL, (size_t)(RECORD - 1 - (t->total + t->raw_n + RECORD - 1) % RECORD));
    drain(t, 1);
}

/* ------------------------------------------------------------------ the command line */

static const char *folder(tar *t, const char *dir, const char *more) { /* -C more: "", or a name with a / behind it */
    ash_stat s;
    const char *const d = ash_i_xfmt(t->c, "%s%s", ash_i_is_abs(more) ? "" : dir, more);
    int e = ash_i_stat(t->c->sh, *d ? d : ".", 1, &s);
    if (!e && s.type != 'd') e = E_NOTDIR;
    if (e) cannot(t, "open", more, e), gone(t);
    return !*d || d[strlen(d) - 1] == '/' || (ASH_WIN && d[strlen(d) - 1] == '\\') ? d : ash_i_xfmt(t->c, "%s/", d);
}
static void operand(tar *t, char *name, const char *dir) {
    where w;
    w.name = ASH_WIN ? ash_i_replace(t->c, name, "\\", "/") : name, w.dir = dir, w.found = 0;
    ash_i_xgrow(t->c, &t->at, t->at_n, sizeof w);
    t->at[t->at_n++] = w;
}
int ash_i_bi_tar_(ash_call *c) {
    ASH_TABLE(char) LONG[] = "create=c,extract=x,get=x,list=t,gzip=z,gunzip=z,ungzip=z,verbose=v,auto-compress=a,to-stdout=O,keep-old-files=k,touch=m,preserve-permissions=p,"
                               "same-permissions=p,file=f,directory=C,zstd=\1,strip-components=\2,exclude=\3,numeric-owner=\4,mtime=\5";
    tar *const t = (tar *)ash_i_xnew(c, sizeof *t);
    ash_shell *const sh = c->sh;
    char **v = c->argv, *a, *p;
    const char *dir = "";
    int n = c->argc, k = 0, i, end;
    int64_t strip = 0;
    unsigned o = 0;
    t->c = c, t->wide = 19, t->mtime = INT64_MIN, t->file = "-";
    ash_i_later(c, close_all, t);
    c->bad = 2;
    if (n > 1 && *v[1] && *v[1] != '-') { /* tar xzf FILE: letters first, then what they need, in that order */
        char **const w = (char **)ash_i_xnew(c, ((size_t)n + 2 * strlen(v[1]) + 1) * sizeof *w);
        i = 2, w[k++] = v[0];
        for (a = v[1]; *a; a++) {
            w[k++] = ash_i_xfmt(c, "-%c", *a);
            if (*a != 'f' && *a != 'C') continue;
            if (i >= n) ash_i_misuse(c, "Old option '%c' requires an argument.", *a);
            w[k++] = v[i++];
        }
        while (i < n) w[k++] = v[i++];
        v = w, n = k;
    }
    for (end = 1; end < n && strcmp(v[end], "--"); end++) {
    }
    c->argv = v, c->argc = end;
    for (;;) {
        c->bad = 64;
        o |= ash_i_opts(c, "^cxtzvaOkmpf:C+\1\2:\3+\4\5:", LONG);
        c->bad = 2;
        for (a = c->oa[1]; a; a = p) {
            if ((p = strchr(a, '\n')) != NULL) *p++ = 0;
            dir = folder(t, dir, a);
        }
        c->oa[1] = NULL;
        for (; c->argc && (c->argv[0][0] != '-' || !c->argv[0][1]); c->argv++, c->argc--) operand(t, c->argv[0], dir);
        if (!c->argc) break;
        c->argv--, c->argc++; /* options again; what is in front counts as the name of the command */
    }
    for (i = end + 1; i < n; i++) operand(t, v[i], dir);
    t->dir = dir, t->o = o;
    k = (int)(o & (T_c | T_x | T_t));
    if (!k) ash_i_misuse(c, "You must specify one of the '-c', '-t' or '-x' options");
    if (k & (k - 1)) ash_i_misuse(c, "You may not specify more than one of the '-c', '-t' and '-x' options");
    if (o & T_z && o & T_ZSTD) ash_i_misuse(c, "Conflicting compression options");
    if (c->oa[0]) t->file = c->oa[0];
    if (c->oa[2] && (!ash_i_int(c->oa[2], &strip) || strip < 0)) ash_i_misuse(c, "%s: Invalid number of elements", c->oa[2]);
    t->strip = strip > INT32_MAX ? INT32_MAX : (int)strip;
    for (a = c->oa[3]; a; a = p) {
        if ((p = strchr(a, '\n')) != NULL) *p++ = 0;
        ash_i_xgrow(c, &t->pats, t->pats_n, sizeof *t->pats);
        t->pats[t->pats_n++] = a;
    }
    if (c->oa[4] && !ash_i_when(sh, c->oa[4], 0, &t->mtime)) ash_i_misuse(c, "%s: Invalid time stamp", c->oa[4]);
    if (sh->fam->flags & (ASH_RESTRICTED | ASH_SANDBOX) && ((o & T_x && !(o & T_O)) || (o & T_c && strcmp(t->file, "-")))) {
        ash_i_warn(sh, "tar: %e", E_RESTRICTED);
        return 126;
    }
    t->to_err = (o & T_O) != 0;
    if (o & T_c) write_archive(t);
    else read_archive(t);
    if (c->st == 2) ash_i_err(c, "Exiting with failure status due to previous errors");
    return c->st;
}

/* ------------------------------------------------------------------ unzip */

#ifdef ASH_NO_PACK
int ash_i_bi_unzip_(ash_call *c) {
    c->bad = 81;
    return ash_i_err(c, "acuens/pack is not in this build: no ZIP archives");
}
#else
enum { U_o = 1, U_n = 2, U_q = 4, U_l = 8, U_p = 16, U_j = 32 };
enum { WARNED = 1, WRONG = 2, DAMAGED = 3, NO_ZIP = 9, MISUSED = 10, NOT_FOUND = 11, BOMB = 12, NO_WRITE = 50, NO_METHOD = 81, NO_KEY = 82 }; /* the status, as UnZip has it */
typedef struct entry {
    const uint8_t *h, *x; /* in the central directory: the header with the name behind it, and the extra field */
    size_t name, more;    /* bytes of the name, of x */
    uint64_t at, packed, size, end; /* all of it is in front of end */
} entry;
typedef struct zip {
    tar t; /* what unpacks: way and what builds on it */
    ash_file *f;
    ash_buf mem, dir, line; /* an archive that is no file; the central directory */
    int all, quiet;         /* all: 'A' or 'N' once that was the answer */
    unsigned o;
    uint64_t size, shift;   /* shift: bytes in front that no offset counts */
    entry *e;
    size_t n;
} zip;

static void close_zip(void *p) {
    zip *const z = (zip *)p;
    ash_i_file_unref(z->f);
    ash_i_bfree(&z->mem), ash_i_bfree(&z->dir), ash_i_bfree(&z->line);
}
static ash_shell *status(zip *z, int st) { /* the worst one stays; what was printed so far is in front of what is said */
    ash_call *const c = z->t.c;
    ash_i_flush(c);
    if (c->st < st) c->st = st;
    return c->sh;
}
#define TELL(z, st, ...) ash_i_say(status(z, st), __VA_ARGS__)
ASH_NORETURN static void broken(zip *z, int st, const char *why) {
    TELL(z, st, "error [%s]:  %s", shown(&z->t, z->t.file), why);
    finish(&z->t);
    ash_i_quit(z->t.c, z->t.c->st);
}
static uint64_t le(const uint8_t *p, int n) {
    uint64_t v = 0;
    while (n--) v = v << 8 | p[n];
    return v;
}
static unsigned le2(const uint8_t *p) { return (unsigned)le(p, 2); }
static uint32_t le4(const uint8_t *p) { return (uint32_t)le(p, 4); }
static uint64_t le8(const uint8_t *p) { return le(p, 8); }
static void fetch(zip *z, uint64_t at, void *to, size_t n) {
    int64_t now;
    ptrdiff_t k;
    k = at > z->size || n > z->size - at || (z->f && ash_i_os_seek(z->f->os, (int64_t)at, 0, &now)) ? -1 : 0;
    if (!z->f && !k && n) {
        memcpy(to, z->mem.p + at, n);
        return;
    }
    for (; n; n -= (size_t)k, to = (char *)to + k)
        if (k < 0 || (k = ash_i_read(z->t.c->sh, z->f, to, n)) <= 0) broken(z, DAMAGED, "it cannot be read");
}
static const uint8_t *extra(const uint8_t *p, size_t n, unsigned id, size_t *len) { /* that field of what comes with a name */
    while (n >= 4) {
        const size_t k = le2(p + 2);
        if (k > n - 4) break;
        if (le2(p) == id) return *len = k, p + 4;
        p += 4 + k, n -= 4 + k;
    }
    return NULL;
}
static int whole(const uint8_t *x, size_t n, uint64_t *const *v, int count) { /* numbers that are full are in the ZIP64 field; 0: they are not */
    size_t k = 0;
    const uint8_t *q = extra(x, n, 1, &k);
    int i;
    for (i = 0; i < count; i++) {
        if (*v[i] != UINT32_MAX || !q) continue;
        if (k < 8 || (*v[i] = le8(q)) > INT64_MAX) return 0;
        q += 8, k -= 8;
    }
    return 1;
}
static int by_place(const void *a, const void *b, void *ctx) {
    const uint64_t x = ((const entry *)a)->at, y = ((const entry *)b)->at;
    (void)ctx;
    return x < y ? -1 : x > y;
}
static void overlap(zip *z, const entry *e, uint64_t head) {
    if (e->end - e->at < head || e->packed > e->end - e->at - head) broken(z, BOMB, "invalid zip file with overlapped components (possible zip bomb)");
}
static void directory(zip *z) { /* the central one: z->e */
    tar *const t = &z->t;
    ash_call *const c = t->c;
    const size_t k = (size_t)MIN(z->size, 65535 + 22);
    uint8_t *const tail = (uint8_t *)ash_i_xnew(c, k + 1), l[20], r[56];
    const uint8_t *p, *end;
    uint64_t at, n, size, from;
    entry **sorted;
    char *s;
    size_t i;
    fetch(z, z->size - k, tail, k);
    steps(t, k);
    for (i = k < 22 ? 0 : k - 21; i && (le4(tail + i - 1) != 0x06054b50 || le2(tail + i + 19) > k - i - 21); i--) {
    }
    if (!i) broken(z, NO_ZIP, "it is not a zipfile, or not a whole one");
    p = tail + i - 1, at = z->size - k + i - 1;
    n = le2(p + 10), size = le4(p + 12), from = le4(p + 16);
    if (at >= 76 && (fetch(z, at - 20, l, 20), le4(l) == 0x07064b50)) {
        uint64_t to = le8(l + 8);
        const uint64_t last = at - 76;
        if (to > last) goto bad;
        fetch(z, to, r, 56);
        if (le4(r) != 0x06064b50) fetch(z, to = last, r, 56); /* bytes in front of the archive that were not counted */
        if (le4(r) != 0x06064b50 || le8(r + 4) != at - 20 - to - 12 || le4(l + 4) || le4(l + 16) > 1 || le8(r + 16) || le8(r + 24) != le8(r + 32)) goto bad;
        if ((n != 65535 && n != le8(r + 32)) || (size != UINT32_MAX && size != le8(r + 40)) || (from != UINT32_MAX && from != le8(r + 48))) goto bad;
        n = le8(r + 32), size = le8(r + 40), from = le8(r + 48), at = to;
    }
    if ((le4(p + 4) && le4(p + 4) != UINT32_MAX) || le2(p + 8) != le2(p + 10)) broken(z, DAMAGED, "it is one of several");
    if (size > at || from > at - size || n > size / 46) goto bad;
    s = (char *)tail + i + 21, s[le2(p + 20)] = 0;
    if (*s && !z->quiet) ash_i_outf(c, "%s\n", shown(t, s)); /* its comment */
    if (!n) {
        TELL(z, WARNED, "warning [%s]:  zipfile is empty", shown(t, t->file));
        ash_i_quit(c, c->st);
    }
    z->shift = at - size - from, at -= size; /* where the directory is */
    if (z->shift) TELL(z, WARNED, "warning [%s]:  %l extra byte%s at beginning or within zipfile\n  (attempting to process anyway)", shown(t, t->file), (int64_t)z->shift, z->shift == 1 ? "" : "s");
    if (n > MAX_MEMBERS || size > ash_i_budget(c) || n * (sizeof(entry) + sizeof(entry *)) > ash_i_budget(c)) broken(z, DAMAGED, "it is too large");
    if (ash_i_room(&z->dir, (size_t)size)) ash_i_xoom(c);
    fetch(z, at, z->dir.p, (size_t)size);
    z->n = (size_t)n, z->e = (entry *)ash_i_xnew(c, z->n * sizeof *z->e), sorted = (entry **)ash_i_xnew(c, z->n * sizeof *sorted);
    p = (const uint8_t *)z->dir.p, end = p + size;
    for (i = 0; i < z->n; i++) {
        entry *const e = sorted[i] = &z->e[i];
        uint64_t *const v[3] = {&e->size, &e->packed, &e->at};
        size_t all;
        if (end - p < 46 || le4(p) != 0x02014b50) goto bad;
        e->name = le2(p + 28), e->more = le2(p + 30), all = 46 + e->name + e->more + le2(p + 32);
        if ((size_t)(end - p) < all) goto bad;
        e->h = p, e->x = p + 46 + e->name, e->packed = le4(p + 20), e->size = le4(p + 24), e->at = le4(p + 42);
        p += all;
        if (!whole(e->x, e->more, v, 3)) goto bad;
        if (e->at > at - z->shift) goto bad;
        e->at += z->shift;
        steps(t, 0);
    }
    if (p != end) goto bad;
    if (ash_i_sort((void **)sorted, z->n, by_place, NULL)) ash_i_xoom(c);
    for (i = 0; i < z->n; i++) { /* data that several members share make much of little */
        entry *const e = sorted[i];
        e->end = i + 1 < z->n ? sorted[i + 1]->at : at;
        overlap(z, e, 30 + e->name);
    }
    return;
bad:
    broken(z, DAMAGED, "its central directory is damaged");
}
/* z->t.name: its name in UTF-8; bytes that are not, of a code page nobody knows, as %XX. 0: a NUL is in it */
static int name_of(zip *z, const entry *e) {
    ash_buf *const b = &z->t.name;
    const char *const s = (const char *)e->h + 46, *p;
    const size_t n = e->name;
    size_t k, i;
    uint32_t cp;
    int u;
    for (p = s, i = n; i && (u = ash_i_utf8(p, i, &cp)) != 0; i -= (size_t)u) p += u;
    b->n = 0;
    for (k = 0; k < n; k++) {
        const uint8_t ch = (uint8_t)s[k];
        if (i && ch > 127) ash_i_fmt(b, "%%%c%c", "0123456789ABCDEF"[ch >> 4], "0123456789ABCDEF"[ch & 15]);
        else ash_i_putc(b, ch);
    }
    ash_i_xstr(z->t.c, b);
    return b->n && !memchr(s, 0, n);
}
static int64_t time_of(zip *z, const entry *e, ash_tm *tm) { /* and what of it is shown; INT64_MIN: none */
    const uint8_t *const h = e->h;
    const unsigned d = le2(h + 14), m = le2(h + 12);
    size_t k = 0;
    const uint8_t *const q = extra(e->x, e->more, 0x5455, &k);
    int64_t ns;
    memset(tm, 0, sizeof *tm);
    if (q && k > 4 && *q & 1) { /* seconds since 1970 */
        const int64_t sec = (int32_t)le4(q + 1);
        ash_i_tm(z->t.c->sh, sec, 0, tm);
        return sec * NS_IN_S;
    }
    tm->year = 1980 + (d >> 9), tm->mon = (int)(d >> 5 & 15), tm->day = (int)(d & 31), tm->hour = (int)(m >> 11), tm->min = (int)(m >> 5 & 63), tm->sec = (int)(m & 31) * 2;
    return tm->mon && tm->mon < 13 && tm->day && tm->hour < 24 && tm->min < 60 && tm->sec < 60 && ash_i_untm(z->t.c->sh, tm, 0, &ns) ? ns : INT64_MIN;
}
static const char *local(zip *z, const entry *e, uint64_t *from) { /* the header in front of the data says the same: NULL, or what is wrong */
    const uint8_t *const h = e->h;
    uint8_t l[30];
    uint64_t is[3]; /* size, packed, CRC-32 */
    uint64_t *const v[2] = {&is[0], &is[1]};
    const uint64_t want[3] = {e->size, e->packed, le4(h + 16)};
    const size_t n = e->name;
    size_t x;
    int i, bad;
    fetch(z, e->at, l, 30);
    is[0] = le4(l + 22), is[1] = le4(l + 18), is[2] = le4(l + 14), x = le2(l + 28);
    bad = le4(l) != 0x04034b50 || le2(l + 26) != n || le2(l + 8) != le2(h + 10) || (l[6] ^ h[8]) & 1;
    if (!bad) {
        overlap(z, e, 30 + n + x);
        z->line.n = 0;
        if (ash_i_room(&z->line, n + x)) ash_i_xoom(z->t.c);
        fetch(z, e->at + 30, z->line.p, n + x);
        bad = memcmp(z->line.p, h + 46, n) || !whole((const uint8_t *)z->line.p + n, x, v, 2);
        for (i = 0; i < 3; i++) bad |= is[i] != want[i] && (is[i] || !(l[6] & 8)); /* bit 3: they are behind the data */
        *from = e->at + 30 + n + x;
    }
    return bad ? "its headers do not agree" : NULL;
}
static const char *hex(zip *z, uint32_t v) {
    char s[9];
    int i;
    for (i = 0; i < 8; i++) s[i] = "0123456789abcdef"[v >> (28 - 4 * i) & 15];
    return ash_i_xdup(z->t.c, s, 8);
}
/* its data to t->f, to b, or to standard output; NULL, or what is wrong */
static const char *expand(zip *z, const entry *e, ash_buf *b) {
    tar *const t = &z->t;
    const int method = (int)le2(e->h + 10);
    const uint32_t want = le4(e->h + 16);
    uint64_t left = e->packed, total = 0, from = 0;
    uint32_t crc = 0;
    size_t at = 0, n = 0, used, made;
    int r = 0, k = 0;
    const char *why = local(z, e, &from);
    if (why) return why;
    if (method) r = method == APACK_DEFLATE ? apack_zdec_new(&t->gd, APACK_RAW, APACK_NO_LIMIT) : apack_zstd_dec_new(&t->zd, NULL, 0, APACK_NO_LIMIT);
    while (!why && !r) {
        const uint8_t *p = t->raw;
        if (at == n && left) {
            at = 0, n = (size_t)MIN(left, ROOM);
            fetch(z, from, t->raw, n);
            from += n, left -= n;
        }
        if (method) {
            r = step(t, p + at, n - at, &used, &made, !left);
            at += used, p = t->out;
            if (!r && !used && !made && !left) r = APACK_ERR_CORRUPT;
        } else {
            made = n - at, at = n, r = !left;
        }
        if (r < 0) break;
        steps(t, made);
        if ((total += made) > e->size) why = "its size is wrong";
        else if (t->f) k = ash_i_write(t->c->sh, t->f, p, made);
        else if (b) ash_i_put(b, p, made);
        else ash_i_out(t->c, p, made);
        if (k) why = ash_i_errstr(k), status(z, NO_WRITE);
        if (t->c->oerr) ash_i_quit(t->c, NO_WRITE);
        crc = apack_crc32(crc, p, made);
    }
    apack_zdec_free(t->gd), apack_zstd_dec_free(t->zd);
    t->gd = NULL, t->zd = NULL;
    if (r == APACK_ERR_NOMEM) ash_i_xoom(t->c);
    if (why) return why;
    if (r < 0 || left || at < n) return "invalid compressed data";
    if (total != e->size) return "its size is wrong";
    return crc == want ? NULL : ash_i_xfmt(t->c, "bad CRC %s  (should be %s)", hex(z, crc), hex(z, want));
}
static char *answer(zip *z, const char *question, const char *name) { /* NULL: there is none */
    ash_call *const c = z->t.c;
    char *s;
    size_t n;
    status(z, 0);
    z->line.n = 0;
    ash_i_fmt(&z->line, question, name);
    ash_i_xstr(c, &z->line);
    ash_call_error(c, z->line.p, z->line.n);
    if (!c->in.f && ash_i_in_open(c, &c->in, "-")) return NULL;
    if (!ash_i_line(&c->in, &s, &n)) return NULL;
    s[n] = 0;
    return ash_i_xdup(c, s, n);
}
static void one(zip *z, const entry *e) {
    tar *const t = &z->t;
    ash_call *const c = t->c;
    const uint8_t *const h = e->h;
    const int method = (int)le2(h + 10), on_unix = h[5] == 3 || h[5] == 19;
    const unsigned attr = le4(h + 38), fmt = on_unix ? attr >> 16 & 0170000 : 0;
    unsigned mode = on_unix ? attr >> 16 & 0777 : 0;
    const char *name = t->name.p, *full = name, *why = NULL;
    ash_stat s;
    ash_tm tm;
    int64_t mtime;
    int parts, err = 0, st = WRONG, is_dir;
    char *a;
    if (!name_of(z, e)) goto unsafe_;
    full = name = t->name.p, is_dir = name[t->name.n - 1] == '/' || fmt == 0040000;
    if (h[8] & 1) why = "encryption is not supported", st = NO_KEY;
    else if (method != 0 && method != APACK_DEFLATE && method != APACK_ZSTD) why = ash_i_xfmt(c, "unsupported compression method %d", method), st = NO_METHOD;
    else if (fmt && fmt != 0100000 && fmt != 0120000 && !is_dir) why = "not a file, a directory or a link";
    if (why) {
        TELL(z, st, "   skipping: %-22s  %s", shown(t, name), why);
        return;
    }
    if (is_dir && z->o & (U_p | U_j)) return;
    if (z->o & U_p) {
        if ((why = expand(z, e, NULL)) != NULL) TELL(z, WRONG, "%-22s  %s", shown(t, name), why);
        return;
    }
    if (*name == '/') TELL(z, WARNED, "warning:  stripped absolute path spec from %s", shown(t, name));
    mtime = time_of(z, e, &tm);
    if (!mode) mode = (is_dir ? 0777 : attr & 1 && !on_unix ? 0444 : 0666) & ~c->sh->mask;
    if (z->o & U_j && !has_up(name) && !unsafe(name)) name = ash_i_base(name);
again:
    while (*name == '/') name++;
    full = ash_i_xfmt(c, "%s%s", t->dir, name);
    if (!*name || has_up(name) || unsafe(name)) goto unsafe_;
    if (is_dir) {
        if ((err = new_dir(t, name, mode, mtime, &parts)) != 0) goto bad;
        if (parts && !z->quiet) ash_i_outf(c, "   creating: %s\n", shown(t, full));
        return;
    }
    if (!way(t, name, 0, &parts) && !look(t, &t->path, &s)) { /* it is there */
        if (z->o & U_n || (z->all == 'N' && s.type != 'd')) return;
        if (s.type == 'd') {
            err = E_ISDIR, st = NO_WRITE;
            goto bad;
        }
        while (!(z->o & U_o) && z->all != 'A') {
            a = answer(z, "replace %s? [y]es, [n]o, [A]ll, [N]one, [r]ename: ", shown(t, full));
            if (!a) TELL(z, WARNED, " NULL\n(EOF or read error, treating as \"[N]one\" ...)"), a = ash_i_xdup(c, "N", 1);
            if (*a == 'A' || *a == 'N') z->all = *a;
            if (*a == 'n' || *a == 'N') return;
            if (*a == 'y' || *a == 'Y' || *a == 'A') break;
            if (*a != 'r' && *a != 'R') {
                ash_i_say(c->sh, "error:  invalid response [%s]", shown(t, a));
            } else if ((a = answer(z, "new name: ", NULL)) != NULL) {
                name = a;
                goto again;
            }
        }
    }
    if (fmt == 0120000) {
        ash_buf *const to = &t->link;
        to->n = 0;
        why = e->size > MAX_NAME ? OUTSIDE : expand(z, e, to);
        ash_i_xstr(c, to);
        if (!why) why = memchr(to->p, 0, to->n) ? OUTSIDE : new_link(t, name, to->p);
        if (why) goto bad;
        if (!z->quiet) ash_i_outf(c, "    linking: %-22s  -> %s \n", shown(t, full), shown(t, to->p));
        return;
    }
    if ((err = open_new(t, name, 0600)) != 0) goto bad;
    if (!z->quiet) ash_i_outf(c, "%s: %-22s  ", method ? "  inflating" : " extracting", shown(t, full));
    why = expand(z, e, NULL);
    if ((err = close_new(t, !why, mode, mtime)) != 0) why = ash_i_errstr(err);
    if (why && z->quiet) TELL(z, WRONG, "%-22s  %s", shown(t, full), why);
    else if (why) TELL(z, WRONG, " %s", why);
    else if (!z->quiet) ash_i_outc(c, '\n');
    return;
unsafe_:
    why = "its name is not safe";
bad:
    if (err == E_NOMEM) ash_i_xoom(c);
    TELL(z, st, "error:  cannot create %s\n        %s", shown(t, full), why ? why : ash_i_errstr(err));
}
int ash_i_bi_unzip_(ash_call *c) {
    zip *const z = (zip *)ash_i_xnew(c, sizeof *z);
    tar *const t = &z->t;
    ash_shell *const sh = c->sh;
    ash_stat s;
    const char *p;
    uint64_t total = 0;
    int64_t files = 0;
    size_t i, k;
    int e, first = 0, j;
    char *found;
    t->c = c, t->dir = "", t->mtime = INT64_MIN, t->o = T_x | T_p;
    ash_i_later(c, close_all, t);
    ash_i_later(c, close_zip, z);
    for (j = 1; j < c->argc; j++) /* -q and -qq */
        for (p = c->argv[j]; *c->argv[j] == '-' && *p && *p != 'd'; p++) z->quiet += *p == 'q';
    c->bad = MISUSED;
    z->o = ash_i_opts(c, "onqlpjd:", "");
    if (!c->argc) ash_i_misuse(c, "missing operand");
    if (sh->fam->flags & (ASH_RESTRICTED | ASH_SANDBOX) && !(z->o & (U_l | U_p))) {
        ash_i_warn(sh, "unzip: %e", E_RESTRICTED);
        return 126;
    }
    if (z->o & U_p) z->quiet = 2;
    for (j = 0; j < 3; j++) {
        t->file = ash_i_xfmt(c, "%s%s", c->argv[0], ash_i_nth("\0.zip\0.ZIP", j));
        if (!(e = ash_i_in_open(c, &c->in, t->file))) break;
        if (!j) first = e;
    }
    if (e) {
        if (first == E_NOENT) ash_i_say(sh, "unzip:  cannot find or open %s, %s.zip or %s.ZIP.", c->argv[0], c->argv[0], c->argv[0]);
        else ash_i_err(c, c->cannot, c->argv[0], first);
        return NO_ZIP;
    }
    if (!z->quiet) ash_i_outf(c, "Archive:  %s\n", shown(t, t->file));
    if (A_GET(&c->in.f->kind) == F_OS && c->in.f->seek && !ash_i_os_fstat(c->in.f, &s) && s.type == 'f') {
        ash_i_file_ref(z->f = c->in.f);
        z->size = s.size;
    } else { /* from a pipe: all of it, there is no way back in it */
        while (ash_i_fill(&c->in)) {
        }
        if (c->in.err == E_NOMEM) ash_i_xoom(c);
        if (c->in.err) broken(z, DAMAGED, ash_i_errstr(c->in.err));
        z->mem.p = c->in.buf, z->size = z->mem.n = c->in.n, z->mem.cap = c->in.cap;
        c->in.buf = NULL, c->in.n = c->in.at = c->in.cap = 0;
    }
    ash_i_in_close(&c->in);
    directory(z);
    if (c->oa[0] && !(z->o & (U_l | U_p))) {
        e = ash_i_stat(sh, c->oa[0], 1, &s) == E_NOENT ? ash_i_mkdir(sh, c->oa[0], 0777) : 0;
        if (e) {
            TELL(z, WRONG, "checkdir:  cannot create extraction directory: %s\n           %e", shown(t, c->oa[0]), e);
            return c->st;
        }
        c->bad = WRONG;
        t->dir = folder(t, "", c->oa[0]);
    }
    t->raw = (uint8_t *)ash_i_xnew(c, ROOM), t->out = (uint8_t *)ash_i_xnew(c, ROOM);
    found = (char *)ash_i_xnew(c, (size_t)c->argc);
    if (z->o & U_l && z->quiet < 2) ash_i_outs(c, "  Length      Date    Time    Name\n---------  ---------- -----   ----\n");
    for (i = 0; i < z->n; i++) {
        const ash_mark m = ash_i_mark(&sh->mem);
        const entry *const x = &z->e[i];
        ash_tm tm;
        steps(t, 0);
        name_of(z, x);
        for (j = 1, k = c->argc < 2; j < c->argc; j++) {
            steps(t, t->name.n * 4);
            if (ash_i_match(sh, c->argv[j], t->name.p, 0)) found[j] = 1, k = 1;
        }
        if (k && z->o & U_l) {
            time_of(z, x, &tm);
            ash_i_outf(c, "%9l  %04l-%02d-%02d %02d:%02d   %s\n", (int64_t)x->size, tm.year, tm.mon, tm.day, tm.hour, tm.min, shown(t, t->name.p));
            total += x->size;
        } else if (k) {
            one(z, x);
        }
        files += k != 0;
        ash_i_more(c);
        ash_i_release(&sh->mem, m);
    }
    finish(t);
    if (z->o & U_l) {
        if (z->quiet < 2) ash_i_outf(c, "---------                     -------\n%9l                     %l file%s\n", (int64_t)total, files, files == 1 ? "" : "s");
        if (!files) status(z, NOT_FOUND);
        return c->st;
    }
    for (j = 1; j < c->argc; j++)
        if (!found[j]) TELL(z, c->st > WARNED ? c->st : NOT_FOUND, "caution: filename not matched:  %s", shown(t, c->argv[j]));
    return c->st;
}
#endif
