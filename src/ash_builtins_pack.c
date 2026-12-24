/* ash_builtins_pack.c - sha256sum; blake3sum, crc32, gzip and zstd on top of acuens/pack (-DASH_NO_PACK: without these). */
#include "ash_internal.h"
#ifndef ASH_NO_PACK
#include "acuens_pack.h"
#endif

#define FN(name) int ash_i_bi_##name##_(ash_call *c)

/* ------------------------------------------------------------------ checksums */

enum { SHA256, BLAKE3, CRC32 };
enum { B = 1, T = 2, C = 4, W = 8, Z = 16, TAG = 32, QUIET = 64, STATUS = 128, STRICT = 256, LENIENT = 512 };
typedef struct sums {
    ash_call *c;
    int kind;
    const char *tag;
    ash_in in;
    char hex[65];
    ash_sha256 sha;
#ifndef ASH_NO_PACK
    apack_blake3_state b3;
#endif
} sums;

static void close_in(void *in) { ash_i_in_close((ash_in *)in); }
static int digest(sums *s, const char *path) { /* s->hex; 0 or E_* */
    ash_in *const in = &s->in;
    uint8_t d[32];
    int i, e, n = 32;
#ifndef ASH_NO_PACK
    uint32_t crc = 0;
    apack_blake3_init(&s->b3);
#endif
    ash_i_sha256_init(&s->sha);
    if ((e = ash_i_in_open(s->c, in, path)) != 0) return e;
    for (; ash_i_fill(in); in->at = in->n) {
        const char *const p = in->buf + in->at;
        const size_t k = in->n - in->at;
        if (s->kind == SHA256) ash_i_sha256_update(&s->sha, p, k);
#ifndef ASH_NO_PACK
        else if (s->kind == BLAKE3) apack_blake3_update(&s->b3, p, k);
        else crc = apack_crc32(crc, p, k);
#endif
    }
    if (s->kind == SHA256) ash_i_sha256_final(&s->sha, d);
#ifndef ASH_NO_PACK
    else if (s->kind == BLAKE3) apack_blake3_final(&s->b3, d);
    else for (n = 0; n < 4; n++) d[n] = (uint8_t)(crc >> (24 - 8 * n));
#endif
    for (i = 0; i < 2 * n; i++) s->hex[i] = "0123456789abcdef"[d[i / 2] >> (i & 1 ? 0 : 4) & 15];
    s->hex[i] = 0;
    return in->err;
}
static const char *shown(ash_call *c, const char *s, int mark) { /* a name with \ or a newline: escaped, and marked in front */
    ash_buf *const b = ash_i_xbuf(c);
    if (!s[strcspn(s, "\\\n\r")]) return s;
    if (mark) ash_i_putc(b, '\\');
    for (; *s; s++) {
        if (*s == '\\' || *s == '\n' || *s == '\r') ash_i_putc(b, '\\');
        ash_i_putc(b, *s == '\n' ? 'n' : *s == '\r' ? 'r' : *s);
    }
    return ash_i_xstr(c, b);
}
/* HASH  name, HASH *name, \HASH  name with escapes, NAME (name) = HASH: 1 with hash and name cut out of s */
static int entry(char *s, size_t n, const char *tag, char **hash, char **name) {
    static const char HEX[] = "0123456789abcdefABCDEF";
    const size_t t = strlen(tag);
    char *p, *o;
    int escaped;
    if (n && s[n - 1] == '\r') s[--n] = 0;
    s += strspn(s, " \t");
    escaped = *s == '\\', s += escaped;
    if (!strncmp(s, tag, t)) {
        s += t, s += *s == ' ';
        if (*s != '(' || !(p = strrchr(s, ')')) || strncmp(p, ") = ", 4)) return 0;
        *p = 0, *name = s + 1, *hash = p + 4;
        if (strspn(*hash, HEX) != 64 || (*hash)[64]) return 0;
    } else {
        if (strspn(s, HEX) != 64 || s[64] != ' ' || (s[65] != ' ' && s[65] != '*') || !s[66]) return 0;
        s[64] = 0, *hash = s, *name = s + 66;
    }
    for (p = o = *name; *p; p++) {
        if (escaped && *p == '\\') {
            p++;
            if (*p != 'n' && *p != 'r' && *p != '\\') return 0;
            *o++ = *p == 'n' ? '\n' : *p == 'r' ? '\r' : '\\';
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
    return 1;
}
static void check(sums *k) { /* the list c->in */
    ash_call *const c = k->c;
    const char *const list = strcmp(c->file, "-") ? c->file : "'standard input'";
    const unsigned o = c->o;
    char *s, *hash, *name;
    size_t n;
    int good = 0, bad = 0, unread = 0, wrong = 0, seen = 0, line = 0, i, e;
    while (ash_i_line(&c->in, &s, &n)) {
        const char *say;
        line++;
        s[n] = 0;
        if (*s == '#') continue;
        if (!entry(s, n, k->tag, &hash, &name)) {
            wrong++, i = c->st;
            if (o & W) ash_i_err(c, "%s: %d: improperly formatted %s checksum line", list, line, k->tag);
            c->st = i;
            continue;
        }
        seen++;
        e = digest(k, name);
        if (e == E_NOENT && o & LENIENT) continue;
        say = shown(c, name, 1);
        for (i = 0; i < 64 && TO_LOWER(hash[i]) == k->hex[i]; i++) {
        }
        if (e) ash_i_err(c, "%s: %e", say, e), unread++;
        else i < 64 ? bad++ : good++;
        if (!(o & STATUS) && (e || i < 64 || !(o & QUIET))) ash_i_outf(c, "%s: %s\n", say, e ? "FAILED open or read" : i < 64 ? "FAILED" : "OK");
    }
    if (c->in.err) return;
    if (!seen) {
        ash_i_err(c, "%s: no properly formatted checksum lines found", list);
        return;
    }
    i = c->st | (bad || (o & STRICT && wrong) || (o & LENIENT && !good));
    if (!(o & STATUS)) {
        if (wrong) ash_i_err(c, "WARNING: %d line%s improperly formatted", wrong, wrong == 1 ? " is" : "s are");
        if (unread) ash_i_err(c, "WARNING: %d listed file%s could not be read", unread, unread == 1 ? "" : "s");
        if (bad) ash_i_err(c, "WARNING: %d computed checksum%s did NOT match", bad, bad == 1 ? "" : "s");
        if (o & LENIENT && !good) ash_i_err(c, "%s: no file was verified", list);
    }
    c->st = i;
}
static int checksums(ash_call *c, int kind) {
    sums *const s = (sums *)ash_i_xnew(c, sizeof *s);
    const unsigned o = kind == CRC32 ? ash_i_opts(c, "", "") : ash_i_opts(c, "(bt)cwz\1\2\3\4\5", "binary=b,check=c,text=t,tag=\1,warn=w,zero=z,quiet=\2,status=\3,strict=\4,ignore-missing=\5");
    int i, e;
    s->c = c, s->kind = kind, s->tag = kind == SHA256 ? "SHA256" : "BLAKE3";
    ash_i_later(c, close_in, &s->in);
    if (o & C) {
        while (ash_i_next(c)) check(s);
        return c->st;
    }
    for (i = 0; i < MAX(c->argc, 1); i++) {
        const char *const f = c->argc ? c->argv[i] : "-", *const name = o & Z ? f : shown(c, f, 0);
        if ((e = digest(s, f)) != 0) {
            ash_i_err(c, "%s: %e", f, e);
            continue;
        }
        if (name != f) ash_i_outc(c, '\\');
        if (kind == CRC32) ash_i_outf(c, c->argc > 1 ? "%s\t%s" : "%s", s->hex, f);
        else if (o & TAG) ash_i_outf(c, "%s (%s) = %s", s->tag, name, s->hex);
        else ash_i_outf(c, "%s %c%s", s->hex, o & B ? '*' : ' ', name);
        ash_i_outc(c, o & Z ? 0 : '\n');
    }
    return c->st;
}
FN(sha256sum) { return checksums(c, SHA256); }

#ifndef ASH_NO_PACK
FN(blake3sum) { return checksums(c, BLAKE3); }
FN(crc32) { return checksums(c, CRC32); }

/* ------------------------------------------------------------------ gzip, zstd */

enum { Z_c = 1, Z_d = 2, Z_f = 4, Z_k = 8, Z_q = 16, Z_t = 32, Z_v = 64, Z_n = 128, ROOM = 1 << 17 };
typedef struct job {
    ash_call *c;
    int zstd, level, check;
    const char *suffix, *into;
    uint8_t *out; /* ROOM bytes */
    uint64_t in, made;
    int ended; /* the input was over when it went wrong */
    apack_zenc *ge; /* the stream: one of the four */
    apack_zdec *gd;
    apack_zstd_enc *ze;
    apack_zstd_dec *zd;
} job;
static void close_job(void *p) {
    job *const j = (job *)p;
    apack_zenc_free(j->ge);
    apack_zdec_free(j->gd);
    apack_zstd_enc_free(j->ze);
    apack_zstd_dec_free(j->zd);
    j->ge = NULL, j->gd = NULL, j->ze = NULL, j->zd = NULL;
}
static int step(const job *j, const void *in, size_t n, size_t *used, size_t *made, int finish) {
    if (j->ge) return apack_zenc_run(j->ge, in, n, used, j->out, ROOM, made, finish);
    if (j->gd) return apack_zdec_run(j->gd, in, n, used, j->out, ROOM, made, finish);
    if (j->ze) return apack_zstd_enc_run(j->ze, in, n, used, j->out, ROOM, made, finish);
    return apack_zstd_dec_run(j->zd, in, n, used, j->out, ROOM, made, finish);
}
/* from c->in to f (NULL: standard output): 0, E_* or a negative code of acuens/pack */
static int pump(job *j, ash_file *f, uint32_t mtime, const char *name) {
    ash_call *const c = j->c;
    ash_in *const in = &c->in;
    int e, k;
    j->in = j->made = 0, j->ended = 0;
    if (c->o & Z_d) e = j->zstd ? apack_zstd_dec_new(&j->zd, NULL, 0, APACK_NO_LIMIT) : apack_zdec_new(&j->gd, APACK_GZIP, APACK_NO_LIMIT);
    else if (j->zstd) e = apack_zstd_enc_new(&j->ze, j->level, j->check, APACK_NO_LIMIT, NULL);
    else if (!(e = apack_zenc_new(&j->ge, APACK_GZIP, j->level))) e = apack_zenc_gzip_meta(j->ge, mtime, name);
    while (!e) {
        size_t used = 0, made = 0;
        if (in->at == in->n) ash_i_fill(in);
        if (in->err) return in->err;
        if (c->o & Z_d && !j->in && in->at == in->n) { /* nothing at all */
            j->ended = 1;
            return APACK_ERR_CORRUPT;
        }
        e = step(j, in->buf + in->at, in->n - in->at, &used, &made, in->eof);
        in->at += used, j->in += used, j->made += made;
        if (e < 0) j->ended = in->at == in->n && in->eof;
        if (e < 0) return e;
        if (made && !(c->o & Z_t)) {
            if (!f) ash_i_out(c, j->out, made);
            else if ((k = ash_i_write(c->sh, f, j->out, made)) != 0) return k;
        }
        if (ash_i_tick(c->sh, 1 + (unsigned)(made >> 14))) ash_i_quit(c, 1);
    }
    return e < 0 ? e : 0;
}
/* gzip's own idea: 1 an error, 2 a warning */
static void warn(job *j, const char *f, const char *s) {
    ash_call *const c = j->c;
    const int was = c->st;
    if (c->o & Z_q) return;
    ash_i_err(c, f, s);
    c->st = was == 1 || j->zstd ? 1 : 2;
}
static void say(job *j, const char *name, int e) {
    ash_call *const c = j->c;
    const char *why = apack_strerror(e);
    if (e > 0) {
        ash_i_err(c, "%s: %e", name, e);
        return;
    }
    if (j->zstd) {
        if (e == APACK_ERR_CORRUPT && !j->in) why = "unsupported format";
    } else {
        ash_i_flush(c);
        if (c->o & Z_d && c->sh->fd[2]) (void)ash_i_write(c->sh, c->sh->fd[2], "\n", 1); /* there might be progress on that line */
        if (e == APACK_ERR_CORRUPT) why = j->ended ? "unexpected end of file" : !j->made ? "not in gzip format" : "invalid compressed data--format violated";
        if (e == APACK_ERR_CHECKSUM) why = "invalid compressed data--crc error";
    }
    ash_i_err(c, "%s: %s", name, why);
}
static void one(job *j, const char *path) {
    ash_call *const c = j->c;
    ash_shell *const sh = c->sh;
    const unsigned o = c->o;
    const int std = !strcmp(path, "-"), dec = (o & Z_d) != 0;
    const size_t sn = strlen(j->suffix);
    const char *to = std || !(o & (Z_c | Z_t)) ? j->into : NULL;
    size_t n;
    ash_stat st, there;
    ash_new *w = NULL;
    int e;
    memset(&st, 0, sizeof st);
    st.mode = 0666 & ~sh->mask;
    if (!std) {
        e = ash_i_stat(sh, path, 1, &st);
        if (e == E_NOENT && dec && !j->zstd) path = ash_i_xfmt(c, "%s%s", path, j->suffix), e = ash_i_stat(sh, path, 1, &st); /* gunzip x: x.gz */
        if (e) {
            ash_i_err(c, "%s: %e", path, e);
            return;
        }
        if (st.type == 'd') {
            warn(j, "%s is a directory -- ignored", path);
            return;
        }
        n = strlen(path);
        if (!(o & (Z_c | Z_t)) && !to) { /* the name of what comes out */
            const int has = n > sn && !strcmp(path + n - sn, j->suffix);
            if (!dec && has && !(o & Z_f)) {
                e = c->st;
                warn(j, j->zstd ? "%s already has .zst suffix -- unchanged" : "%s already has .gz suffix -- unchanged", path);
                c->st = e;
                return;
            }
            if (!dec) to = ash_i_xfmt(c, "%s%s", path, j->suffix);
            else if (has) to = ash_i_xdup(c, path, n - sn);
            else if (n > 4 && !strcmp(path + n - 4, ".tgz")) to = ash_i_xfmt(c, "%star", ash_i_xdup(c, path, n - 3));
            if (!to) {
                warn(j, j->zstd ? "%s: unknown suffix (.zst expected); give the name of the output with -o" : "%s: unknown suffix -- ignored", path);
                return;
            }
        }
    }
    if (to && !(o & Z_f) && !ash_i_stat(sh, to, 0, &there)) {
        warn(j, j->zstd ? "%s already exists; not overwritten" : "%s already exists;\tnot overwritten", to);
        return;
    }
    if (!to && !dec && !(o & Z_f) && sh->fd[1] && IS_TTY(sh->fd[1])) ash_i_die(c, "compressed data not written to a terminal. Use -f to force compression.");
    if ((e = ash_i_in_open(c, &c->in, path)) != 0) {
        ash_i_err(c, "%s: %e", path, e);
        return;
    }
    if (to && !(w = ash_i_new_open(c, to, st.mode & 0777))) return;
    if (dec && o & Z_f && !to) { /* zcat -f: what is not compressed goes through */
        while (c->in.n < 4 && ash_i_fill(&c->in)) {
        }
        if (c->in.n && (c->in.n < 4 || memcmp(c->in.buf, j->zstd ? "\x28\xb5\x2f\xfd" : "\x1f\x8b", j->zstd ? 4 : 2))) {
            do {
                ash_i_out(c, c->in.buf, c->in.n);
                c->in.at = c->in.n;
            } while (ash_i_fill(&c->in));
            if (c->in.err) ash_i_err(c, "%s: %e", path, c->in.err);
            return;
        }
    }
    e = pump(j, w ? w->f : NULL, std || o & Z_n || st.mtime <= 0 || st.mtime / NS_IN_S > UINT32_MAX ? 0 : (uint32_t)(st.mtime / NS_IN_S), std || o & Z_n ? NULL : ash_i_base(path));
    close_job(j);
    if (e) say(j, std ? "stdin" : path, e);
    if (e) return;
    if (w) {
        ash_i_new_done(c, w);
        if (w->tmp) return;
        if (!std) ash_i_utimes(sh, to, st.atime, st.mtime);
        if (!std && !(o & Z_k) && (e = ash_i_unlink(sh, path)) != 0) ash_i_err(c, "%s: %e", path, e);
    }
}
static int each(job *j) {
    ash_call *const c = j->c;
    int i;
    j->out = (uint8_t *)ash_i_xnew(c, ROOM);
    ash_i_later(c, close_job, j);
    if (!c->argc) one(j, "-");
    for (i = 0; i < c->argc; i++) one(j, c->argv[i]);
    return c->st;
}
FN(gzip) { /* gunzip, zcat */
    job *const j = (job *)ash_i_xnew(c, sizeof *j);
    const char *const name = c->name;
    unsigned o;
    c->name = "gzip"; /* the way the scripts of those names say it */
    o = ash_i_opts(c, "cdfkqtvn#:\1\2N", "stdout=c,to-stdout=c,decompress=d,uncompress=d,force=f,keep=k,no-name=n,name=N,quiet=q,test=t,verbose=v,fast=\1,best=\2");
    j->c = c, j->suffix = ".gz";
    j->level = o & 512 ? 1 : o & 1024 ? 9 : c->oa[0] ? *c->oa[0] - '0' : 6;
    if (c->oa[0] && (c->oa[0][1] || !j->level)) ash_i_misuse(c, "invalid option -- '%s'", c->oa[0]);
    if (strcmp(name, "gzip") || o & Z_t) c->o |= Z_d;
    if (name[0] == 'z') c->o |= Z_c;
    return each(j);
}
FN(zstd) { /* unzstd, zstdcat */
    job *const j = (job *)ash_i_xnew(c, sizeof *j);
    enum { Z = 256, RM = 512, NO_CHECK = 1024, FAST = 2048 };
    const unsigned o = ash_i_opts(c, "cdfkqtvhz\1\2\3#:o:T:\4", "stdout=c,decompress=d,uncompress=d,compress=z,force=f,keep=k,rm=\1,quiet=q,test=t,verbose=v,check=\4,no-check=\2,fast=\3,ultra=\4,threads=T,no-progress=\4");
    int64_t v = 3;
    c->o = (o & 127 & ~(unsigned)Z_v) | (o & RM ? 0 : Z_k);
    if (c->oa[0]) ash_i_int(c->oa[0], &v);
    j->c = c, j->zstd = 1, j->suffix = ".zst", j->check = !(o & NO_CHECK);
    j->level = o & FAST || v < 1 ? 1 : v > 9 ? 9 : (int)v; /* 10 to 22 are taken as the best there is here */
    if (strcmp(c->name, "zstd") || o & Z_t) c->o |= Z_d;
    if (!strcmp(c->name, "zstdcat")) c->o |= Z_c | Z_f;
    if (o & Z) c->o &= ~(unsigned)Z_d;
    j->into = c->oa[1];
    if (j->into && !strcmp(j->into, "-")) j->into = NULL, c->o |= Z_c;
    if (j->into && c->argc > 1) ash_i_die(c, "-o takes one file at a time");
    return each(j);
}
#endif
