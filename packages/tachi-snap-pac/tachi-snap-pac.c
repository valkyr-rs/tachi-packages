// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * tachi-snap-pac: Tachi's C version of snap-pac's pacman hook script.
 *
 * snap-pac (https://github.com/wesbarnett/snap-pac) takes a snapper snapshot
 * before and after every pacman transaction. Its hook script is Python, so
 * every update started Python twice. This is the same script in C, so updates
 * run no Python at all. It reads the same /etc/snap-pac.ini, prints the same
 * lines and runs snapper with the same options in the same order.
 *
 * Copyright (C) 2021 Wes Barnett (snap-pac 3.x, the Python original)
 * Copyright (C) 2026 Tachi contributors (this C version)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Usage (from the hooks): snap-pac pre|post [--ini PATH] [--conf PATH]
 * with the package names on standard input, one per line.
 *
 * Deliberate differences from the Python original, each because the
 * original's behaviour there was a bug:
 *
 *  1. snapper is started directly with a list of arguments, not through a
 *     shell command line. The original glued the command into one string for
 *     /bin/sh, so a description holding a quote, $, ` or \ was mangled or
 *     broke the command, and anything that ended up in that string ran as
 *     root shell code.
 *  2. The /tmp file that carries the pre snapshot number to the post hook is
 *     never followed through a symlink, is always created fresh, and is only
 *     believed if it belongs to us. A file planted there by someone else can
 *     no longer steer a root write or feed snapper a made-up number.
 *  3. If snapper fails or is not installed, this says so. The original
 *     printed an empty number and carried on. The exit status stays the same
 *     as the original's (0: the original never looked at snapper's result),
 *     so a broken snapper still doesn't block system updates through the pre
 *     hook's AbortOnFail. No pre number is kept from a failed pre snapshot,
 *     so the post hook takes a single snapshot instead of failing with an
 *     empty pre number.
 *  4. Python's ConfigParser treats '%' in values as a template sign. The
 *     original put the pacman command line in as a default value, so a
 *     pacman command containing '%' (say, --print-format %n) crashed it.
 *     Here the built-in values (the pacman command, the package list) are
 *     plain text. '%' templates written in snap-pac.ini still work exactly
 *     as before ("%%" and "%(name)s").
 *
 *  5. Tachi: nothing wrong with the settings or with snapper ever stops an
 *     update. In the original, anything it didn't expect (a malformed
 *     snap-pac.ini, bad JSON in it, a missing snapper config file) ended it
 *     with a Python traceback and exit status 1, which through the pre
 *     hook's AbortOnFail made pacman refuse every install, upgrade and
 *     removal until someone repaired the file by hand. Here every one of
 *     those cases, and snapper failing or missing, ends with exit status 0:
 *     the update goes ahead without an undo point, and that is made known
 *     three ways:
 *       - one line on stderr (so in pacman's output):
 *         "Tachi: no undo point was made before this update: <reason> The
 *         update continues."
 *       - one warning-level line in the system log, with the detail;
 *       - a lasting notice, the file /var/lib/tachi/snapshot-missed: two
 *         lines, the time (ISO 8601, UTC) and the reason in plain words. It
 *         is written under a temporary name and renamed into place, never
 *         through a symlink. The next pre hook run in which every snapshot
 *         works removes it.
 *     The post hook can't stop anything; its problems are also reported in
 *     one line with exit status 0, without the notice.
 *     No configuration to snapshot (say, the set-up at first boot failed)
 *     counts the same on a Btrfs system; the original said nothing. It
 *     stays quiet where snapshots can't be taken anyway (another
 *     filesystem, a chroot) and where snap-pac.ini switches root's off.
 *     Only a wrong command line (a mistake in the hook file itself) still
 *     ends with status 2, and SNAP_PAC_SKIP still skips quietly.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/magic.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define PROG "snap-pac"

/* Paths the tests point elsewhere. */
static const char *proc1_root = "/proc/1/root/.";
static const char *proc_dir = "/proc";
static const char *notice_dir = "/var/lib/tachi";

/* ------------------------------------------------------------------------- */
/* Errors                                                                    */

/* The message for the last thing that went wrong. Parsing functions fill it
 * and return -1; main turns it into the "no undo point" report and carries
 * on with exit status 0, so the update is never stopped. */
static char err_msg[1024];

__attribute__((format(printf, 1, 2))) static int seterr(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err_msg, sizeof err_msg, fmt, ap);
    va_end(ap);
    return -1;
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fputs(PROG ": out of memory\n", stderr);
        exit(1);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p) {
        fputs(PROG ": out of memory\n", stderr);
        exit(1);
    }
    return p;
}

static char *xstrndup(const char *s, size_t n)
{
    char *d = xmalloc(n + 1);
    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

static char *xstrdup(const char *s) { return xstrndup(s, strlen(s)); }

/* ------------------------------------------------------------------------- */
/* Growing strings and string lists                                          */

typedef struct {
    char *s;
    size_t len, cap;
} sbuf;

static void sb_addn(sbuf *b, const char *s, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        b->cap = (b->len + n + 1) * 2;
        b->s = xrealloc(b->s, b->cap);
    }
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = '\0';
}

static void sb_add(sbuf *b, const char *s) { sb_addn(b, s, strlen(s)); }
static void sb_addc(sbuf *b, char c) { sb_addn(b, &c, 1); }

/* Hands over the string (never NULL). */
static char *sb_take(sbuf *b)
{
    char *s = b->s ? b->s : xstrdup("");
    b->s = NULL;
    b->len = b->cap = 0;
    return s;
}

typedef struct {
    char **v;
    size_t n, cap;
} slist;

static void sl_push_owned(slist *l, char *s)
{
    if (l->n + 2 > l->cap) {
        l->cap = (l->n + 2) * 2;
        l->v = xrealloc(l->v, l->cap * sizeof *l->v);
    }
    l->v[l->n++] = s;
    l->v[l->n] = NULL; /* always NULL-terminated, so it can be an argv */
}

static void sl_push(slist *l, const char *s) { sl_push_owned(l, xstrdup(s)); }

static void sl_free(slist *l)
{
    for (size_t i = 0; i < l->n; i++)
        free(l->v[i]);
    free(l->v);
    l->v = NULL;
    l->n = l->cap = 0;
}

/* Python's " ".join(list) and the like. */
static char *sl_join(const slist *l, const char *sep)
{
    sbuf b = {0};
    for (size_t i = 0; i < l->n; i++) {
        if (i)
            sb_add(&b, sep);
        sb_add(&b, l->v[i]);
    }
    return sb_take(&b);
}

/* ------------------------------------------------------------------------- */
/* UTF-8 and Python's idea of whitespace                                     */

/* Decodes one character at s[i]. A byte that doesn't start valid UTF-8 counts
 * as one character on its own (as Python's surrogateescape does), so counting
 * and slicing still line up. Returns the number of bytes it used. */
static size_t u8_next(const unsigned char *s, size_t len, size_t i, uint32_t *cp)
{
    unsigned c = s[i];
    size_t need;
    uint32_t v, min;
    if (c < 0x80) {
        *cp = c;
        return 1;
    } else if (c >= 0xC2 && c <= 0xDF) {
        need = 1, v = c & 0x1F, min = 0x80;
    } else if (c >= 0xE0 && c <= 0xEF) {
        need = 2, v = c & 0x0F, min = 0x800;
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 3, v = c & 0x07, min = 0x10000;
    } else {
        goto bad;
    }
    for (size_t k = 1; k <= need; k++) {
        if (i + k >= len || (s[i + k] & 0xC0) != 0x80)
            goto bad;
        v = (v << 6) | (s[i + k] & 0x3F);
    }
    if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF))
        goto bad;
    *cp = v;
    return need + 1;
bad:
    *cp = 0xDC00 + c;
    return 1;
}

/* Strict UTF-8 check, as Python's decoder does when it opens a text file. */
static bool u8_valid(const char *s, size_t len)
{
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        size_t n = u8_next((const unsigned char *)s, len, i, &cp);
        if (n == 1 && (unsigned char)s[i] >= 0x80)
            return false;
        i += n;
    }
    return true;
}

/* str.isspace() for one character, i.e. what strip() and split() remove. */
static bool py_isspace(uint32_t c)
{
    return (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 ||
           c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

/* Byte length of the whitespace at the start of s. */
static size_t py_lspace_len(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        uint32_t cp;
        size_t n = u8_next((const unsigned char *)s, len, i, &cp);
        if (!py_isspace(cp))
            break;
        i += n;
    }
    return i;
}

/* Byte length of s without its trailing whitespace. */
static size_t py_rstrip_len(const char *s, size_t len)
{
    size_t end = 0;
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        size_t n = u8_next((const unsigned char *)s, len, i, &cp);
        i += n;
        if (!py_isspace(cp))
            end = i;
    }
    return end;
}

/* Python's s.strip(), as a new string. */
static char *py_strip(const char *s, size_t len)
{
    size_t a = py_lspace_len(s, len);
    size_t b = py_rstrip_len(s, len);
    return b > a ? xstrndup(s + a, b - a) : xstrdup("");
}

/* Python's s.split() with no arguments: words between any whitespace. */
static void py_split(const char *s, slist *out)
{
    size_t len = strlen(s), i = 0;
    while (i < len) {
        i += py_lspace_len(s + i, len - i);
        size_t start = i;
        while (i < len) {
            uint32_t cp;
            size_t n = u8_next((const unsigned char *)s, len, i, &cp);
            if (py_isspace(cp))
                break;
            i += n;
        }
        if (i > start)
            sl_push_owned(out, xstrndup(s + start, i - start));
    }
}

/* Python's s[:limit], counting characters, not bytes, so a description is
 * never cut in the middle of a letter. A negative limit drops that many
 * characters from the end, as Python does. */
static char *py_prefix(const char *s, long long limit)
{
    size_t len = strlen(s), count = 0;
    if (limit < 0) {
        for (size_t i = 0; i < len; count++) {
            uint32_t cp;
            i += u8_next((const unsigned char *)s, len, i, &cp);
        }
        long long keep = (long long)count + limit;
        if (keep <= 0)
            return xstrdup("");
        limit = keep;
    }
    size_t i = 0;
    for (long long k = 0; k < limit && i < len; k++) {
        uint32_t cp;
        i += u8_next((const unsigned char *)s, len, i, &cp);
    }
    return xstrndup(s, i);
}

/* Text files and pipes as Python reads them: "\r\n" and a lone "\r" both
 * become "\n" (universal newlines). Works in place; returns the new length. */
static size_t universal_newlines(char *s, size_t len)
{
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\r') {
            s[o++] = '\n';
            if (i + 1 < len && s[i + 1] == '\n')
                i++;
        } else {
            s[o++] = s[i];
        }
    }
    s[o] = '\0';
    return o;
}

/* Splits text into lines the way iterating over a Python file does, without
 * the "\n" on each: "a\nb" and "a\nb\n" are both ["a", "b"]. */
static void split_lines(const char *s, size_t len, slist *out)
{
    size_t start = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\n') {
            sl_push_owned(out, xstrndup(s + start, i - start));
            start = i + 1;
        }
    }
    if (start < len)
        sl_push_owned(out, xstrndup(s + start, len - start));
}

static void ascii_lower(char *s)
{
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z')
            *s = (char)(*s - 'A' + 'a');
}

/* Reads a whole file. Returns NULL with errno set if it can't. */
static char *read_file(const char *path, size_t *len_out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
        close(fd);
        errno = EISDIR; /* Python's open() refuses folders up front */
        return NULL;
    }
    sbuf b = {0};
    char tmp[8192];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof tmp);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            close(fd);
            free(b.s);
            errno = e;
            return NULL;
        }
        if (n == 0)
            break;
        sb_addn(&b, tmp, (size_t)n);
    }
    close(fd);
    *len_out = b.len;
    return sb_take(&b);
}

/* Reads a text file the way Python's read_text() does: strict UTF-8,
 * universal newlines. Returns NULL (message in err_msg) if it fails;
 * *missing is set when the failure is just "no such file". */
static char *read_text(const char *path, size_t *len_out, bool *missing)
{
    size_t len = 0;
    char *s = read_file(path, &len);
    if (missing)
        *missing = !s && errno == ENOENT;
    if (!s) {
        seterr("%s: %s", path, strerror(errno));
        return NULL;
    }
    if (!u8_valid(s, len)) {
        free(s);
        seterr("%s: not valid UTF-8 text", path);
        return NULL;
    }
    if (memchr(s, '\0', len)) {
        /* Python reads a NUL byte as a character, then fails later when it
         * reaches a file name or the snapper command. Refuse it up front. */
        free(s);
        seterr("%s: contains a NUL byte", path);
        return NULL;
    }
    *len_out = universal_newlines(s, len);
    return s;
}

/* ------------------------------------------------------------------------- */
/* snap-pac.ini, read the way Python's ConfigParser reads it                 */

typedef struct {
    char *key;
    char *val;     /* the value once the file is read */
    bool literal;  /* a built-in value: plain text, never a '%' template */
    slist lines;   /* the value's lines while the file is being read */
    bool reading;  /* lines is in use */
} ini_opt;

typedef struct {
    char *name;
    ini_opt *opts;
    size_t n, cap;
} ini_section;

typedef struct {
    ini_section defaults; /* [DEFAULT] */
    ini_section *secs;
    size_t n, cap;
} ini;

static ini_opt *sec_find(const ini_section *s, const char *key)
{
    for (size_t i = 0; i < s->n; i++)
        if (strcmp(s->opts[i].key, key) == 0)
            return &s->opts[i];
    return NULL;
}

/* Adds or replaces an option. The returned option has no value yet. */
static ini_opt *sec_slot(ini_section *s, const char *key)
{
    ini_opt *o = sec_find(s, key);
    if (o) {
        free(o->val);
        sl_free(&o->lines);
    } else {
        if (s->n == s->cap) {
            s->cap = s->cap ? s->cap * 2 : 8;
            s->opts = xrealloc(s->opts, s->cap * sizeof *s->opts);
        }
        o = &s->opts[s->n++];
        o->key = xstrdup(key);
    }
    o->val = NULL;
    o->literal = false;
    o->lines = (slist){0};
    o->reading = false;
    return o;
}

static void sec_set(ini_section *s, const char *key, const char *val, bool literal)
{
    ini_opt *o = sec_slot(s, key);
    o->val = xstrdup(val);
    o->literal = literal;
}

static ini_section *ini_find(ini *c, const char *name)
{
    for (size_t i = 0; i < c->n; i++)
        if (strcmp(c->secs[i].name, name) == 0)
            return &c->secs[i];
    return NULL;
}

static ini_section *ini_add(ini *c, const char *name)
{
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 4;
        c->secs = xrealloc(c->secs, c->cap * sizeof *c->secs);
    }
    ini_section *s = &c->secs[c->n++];
    *s = (ini_section){.name = xstrdup(name)};
    return s;
}

static void sec_free(ini_section *s)
{
    for (size_t i = 0; i < s->n; i++) {
        free(s->opts[i].key);
        free(s->opts[i].val);
        sl_free(&s->opts[i].lines);
    }
    free(s->opts);
    free(s->name);
}

static void ini_free(ini *c)
{
    sec_free(&c->defaults);
    for (size_t i = 0; i < c->n; i++)
        sec_free(&c->secs[i]);
    free(c->secs);
    *c = (ini){0};
}

/* The original's defaults, before snap-pac.ini is read: every value as the
 * string Python's str() makes of it ("False", "72", "[]"). */
static void ini_init(ini *c, const char *parent_cmd, const slist *packages)
{
    *c = (ini){0};
    c->defaults.name = xstrdup("DEFAULT");
    char *post_desc = sl_join(packages, " ");
    sec_set(&c->defaults, "snapshot", "False", false);
    sec_set(&c->defaults, "cleanup_algorithm", "number", false);
    sec_set(&c->defaults, "pre_description", parent_cmd, true);
    sec_set(&c->defaults, "post_description", post_desc, true);
    sec_set(&c->defaults, "desc_limit", "72", false);
    sec_set(&c->defaults, "important_packages", "[]", false);
    sec_set(&c->defaults, "important_commands", "[]", false);
    sec_set(&c->defaults, "userdata", "[]", false);
    free(post_desc);
    sec_set(ini_add(c, "root"), "snapshot", "True", false);
}

/* What ConfigParser remembers while reading, to refuse a section or an
 * option given twice in the same file (its "strict" mode). */
typedef struct {
    slist added; /* "S<section>" and "O<section>\n<option>" */
} added_set;

static bool added_has(const added_set *a, const char *key)
{
    for (size_t i = 0; i < a->added.n; i++)
        if (strcmp(a->added.v[i], key) == 0)
            return true;
    return false;
}

/* Parses snap-pac.ini text into c, following ConfigParser._read_inner in
 * Python 3.14: '=' or ':' between key and value, keys in any case, whole-line
 * '#' and ';' comments, values continued on more-indented lines, and errors
 * for anything it would refuse. Returns -1 with err_msg set on errors. */
static int ini_parse(ini *c, const char *path, char *text, size_t len)
{
    slist lines = {0};
    split_lines(text, len, &lines);
    added_set added = {0};
    ini_section *cur = NULL;
    const char *cursect_name = NULL;
    ini_opt *curopt = NULL; /* the option a continuation line would extend */
    size_t indent_level = 0;
    int rc = 0;

    for (size_t ln = 0; ln < lines.n && rc == 0; ln++) {
        const char *line = lines.v[ln];
        size_t llen = strlen(line);
        char *trimmed = py_strip(line, llen);
        bool comment = trimmed[0] == '#' || trimmed[0] == ';';
        const char *clean = comment ? "" : trimmed;

        if (!*clean) {
            /* A truly blank line inside a value stays part of it; a comment
             * line doesn't. Trailing blank lines are dropped at the end. */
            if (!comment && cur && curopt && curopt->reading)
                sl_push(&curopt->lines, "");
            free(trimmed);
            continue;
        }

        size_t indent = 0;
        for (size_t i = 0; i < llen; indent++) {
            uint32_t cp;
            size_t n = u8_next((const unsigned char *)line, llen, i, &cp);
            if (!py_isspace(cp))
                break;
            i += n;
        }

        if (cur && curopt && indent > indent_level) {
            sl_push(&curopt->lines, clean);
            free(trimmed);
            continue;
        }

        indent_level = indent;
        const char *rb = clean[0] == '[' ? strrchr(clean, ']') : NULL;
        if (rb && rb - clean >= 2) {
            /* "[name]" (anything after the last ']' is ignored, as Python's
             * regular expression does). */
            char *name = xstrndup(clean + 1, (size_t)(rb - clean - 1));
            ini_section *s = ini_find(c, name);
            sbuf key = {0};
            sb_add(&key, "S");
            sb_add(&key, name);
            if (s) {
                if (added_has(&added, key.s))
                    rc = seterr("While reading from '%s' [line %2zu]: section '%s' already exists",
                                path, ln + 1, name);
                else
                    sl_push(&added.added, key.s);
                cur = s;
            } else if (strcmp(name, "DEFAULT") == 0) {
                cur = &c->defaults;
            } else {
                cur = ini_add(c, name);
                sl_push(&added.added, key.s);
            }
            cursect_name = cur->name;
            curopt = NULL;
            free(key.s);
            free(name);
            free(trimmed);
            continue;
        }

        if (!cur) {
            rc = seterr("File contains no section headers: '%s', line %zu: '%s'", path,
                        ln + 1, line);
            free(trimmed);
            break;
        }

        /* "key = value": the key is everything before the first '=' or ':'. */
        size_t klen = strcspn(clean, "=:");
        if (!clean[klen] || py_rstrip_len(clean, klen) == 0) {
            rc = seterr("Source contains parsing errors: '%s' [line %zu]: '%s'", path,
                        ln + 1, line);
            free(trimmed);
            break;
        }
        char *opt = xstrndup(clean, py_rstrip_len(clean, klen));
        ascii_lower(opt);
        sbuf key = {0};
        sb_add(&key, "O");
        sb_add(&key, cursect_name);
        sb_addc(&key, '\n');
        sb_add(&key, opt);
        if (added_has(&added, key.s)) {
            rc = seterr("While reading from '%s' [line %2zu]: option '%s' in section '%s' "
                        "already exists",
                        path, ln + 1, opt, cursect_name);
        } else {
            sl_push(&added.added, key.s);
            const char *v = clean + klen + 1;
            curopt = sec_slot(cur, opt);
            curopt->reading = true;
            sl_push_owned(&curopt->lines, py_strip(v, strlen(v)));
        }
        free(key.s);
        free(opt);
        free(trimmed);
    }

    /* Python joins the lines of every value read so far, even on errors. */
    ini_section *all[1 + c->n];
    all[0] = &c->defaults;
    for (size_t i = 0; i < c->n; i++)
        all[i + 1] = &c->secs[i];
    for (size_t s = 0; s < 1 + c->n; s++) {
        for (size_t i = 0; i < all[s]->n; i++) {
            ini_opt *o = &all[s]->opts[i];
            if (!o->reading)
                continue;
            char *joined = sl_join(&o->lines, "\n");
            o->val = xstrndup(joined, py_rstrip_len(joined, strlen(joined)));
            free(joined);
            sl_free(&o->lines);
            o->reading = false;
        }
    }
    sl_free(&added.added);
    sl_free(&lines);
    return rc;
}

/* config.read(path): a file that can't be opened is skipped silently. */
static int ini_read(ini *c, const char *path)
{
    size_t len = 0;
    char *raw = read_file(path, &len);
    if (!raw)
        return 0;
    if (!u8_valid(raw, len)) {
        free(raw);
        return seterr("%s: not valid UTF-8 text", path);
    }
    if (memchr(raw, '\0', len)) {
        free(raw);
        return seterr("%s: contains a NUL byte", path);
    }
    len = universal_newlines(raw, len);
    int rc = ini_parse(c, path, raw, len);
    free(raw);
    return rc;
}

/* Looks an option up in a section, then in [DEFAULT]. */
static const ini_opt *ini_lookup(const ini *c, const char *section, const char *key)
{
    const ini_section *s = NULL;
    for (size_t i = 0; i < c->n; i++)
        if (strcmp(c->secs[i].name, section) == 0)
            s = &c->secs[i];
    const ini_opt *o = s ? sec_find(s, key) : NULL;
    return o ? o : sec_find(&c->defaults, key);
}

#define MAX_INTERPOLATION_DEPTH 10

/* ConfigParser's BasicInterpolation: "%%" is a '%', "%(name)s" is the value
 * of option name in the same section (or [DEFAULT]), anything else after a
 * '%' is an error. Built-in values are inserted as plain text. */
static int interpolate(const ini *c, const char *section, const char *option, const char *rest,
                       int depth, sbuf *acc)
{
    if (depth > MAX_INTERPOLATION_DEPTH)
        return seterr("Recursion limit exceeded in value substitution: option '%s' in section "
                      "'%s'",
                      option, section);
    while (*rest) {
        const char *p = strchr(rest, '%');
        if (!p) {
            sb_add(acc, rest);
            return 0;
        }
        sb_addn(acc, rest, (size_t)(p - rest));
        rest = p;
        if (rest[1] == '%') {
            sb_addc(acc, '%');
            rest += 2;
        } else if (rest[1] == '(') {
            const char *rp = strchr(rest + 2, ')');
            if (!rp || rp == rest + 2 || rp[1] != 's')
                return seterr("bad interpolation variable reference '%s'", rest);
            char *var = xstrndup(rest + 2, (size_t)(rp - rest - 2));
            ascii_lower(var);
            const ini_opt *o = ini_lookup(c, section, var);
            if (!o) {
                seterr("Bad value substitution: option '%s' in section '%s' contains an "
                       "interpolation key '%s' which is not a valid option name",
                       option, section, var);
                free(var);
                return -1;
            }
            free(var);
            rest = rp + 2;
            if (!o->literal && strchr(o->val, '%')) {
                if (interpolate(c, section, option, o->val, depth + 1, acc) < 0)
                    return -1;
            } else {
                sb_add(acc, o->val);
            }
        } else {
            return seterr("'%%' must be followed by '%%' or '(', found: '%s'", rest);
        }
    }
    return 0;
}

/* config.get(section, key). */
static int ini_get(const ini *c, const char *section, const char *key, char **out)
{
    const ini_opt *o = ini_lookup(c, section, key);
    if (!o)
        return seterr("No option '%s' in section: '%s'", key, section);
    if (o->literal) {
        *out = xstrdup(o->val);
        return 0;
    }
    sbuf acc = {0};
    if (interpolate(c, section, key, o->val, 1, &acc) < 0) {
        free(acc.s);
        return -1;
    }
    *out = sb_take(&acc);
    return 0;
}

/* Python's int(text): optional sign, decimal digits with single '_' between
 * them, whitespace around. Values too large to matter are capped. */
static int py_int(const char *text, long long *out)
{
    size_t len = strlen(text);
    char *t = py_strip(text, len);
    const char *p = t;
    bool neg = false;
    if (*p == '+' || *p == '-')
        neg = *p++ == '-';
    long long v = 0;
    bool digits = false, ok = *p != '\0';
    for (; *p && ok; p++) {
        if (*p >= '0' && *p <= '9') {
            if (v < LLONG_MAX / 20)
                v = v * 10 + (*p - '0');
            digits = true;
        } else if (*p == '_' && digits && p[1] >= '0' && p[1] <= '9') {
            continue;
        } else {
            ok = false;
        }
    }
    ok = ok && digits;
    free(t);
    if (!ok)
        return seterr("invalid literal for int() with base 10: '%s'", text);
    *out = neg ? -v : v;
    return 0;
}

/* config.getboolean(): 1/yes/true/on and 0/no/false/off, any case. */
static int py_bool(const char *text, bool *out)
{
    static const char *const yes[] = {"1", "yes", "true", "on"};
    static const char *const no[] = {"0", "no", "false", "off"};
    char *l = xstrdup(text);
    ascii_lower(l);
    int rc = seterr("Not a boolean: %s", text);
    for (size_t i = 0; i < 4; i++) {
        if (strcmp(l, yes[i]) == 0)
            *out = true, rc = 0;
        if (strcmp(l, no[i]) == 0)
            *out = false, rc = 0;
    }
    free(l);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* The JSON lists in snap-pac.ini (Python's json.loads)                      */

typedef enum { J_LIST, J_OBJECT, J_STRING, J_OTHER } jkind;

typedef struct {
    char *s;
    size_t len;
    bool unencodable; /* has a NUL or a lone surrogate: can't go to a command */
} jstr;

/* What the original can do with the parsed value: a list (only its strings
 * can ever match), an object (its keys), a string (it does substring
 * matches on it) or anything else (number, true, false, null). */
typedef struct {
    jkind kind;
    jstr *items;
    size_t n, cap;
    size_t nonstrings; /* list items that aren't strings */
} jvalue;

static void jv_push(jvalue *v, jstr s)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->items = xrealloc(v->items, v->cap * sizeof *v->items);
    }
    v->items[v->n++] = s;
}

static void jv_free(jvalue *v)
{
    for (size_t i = 0; i < v->n; i++)
        free(v->items[i].s);
    free(v->items);
    *v = (jvalue){0};
}

typedef struct {
    const char *s;
    size_t len, i;
    int depth;
} jparser;

#define JSON_MAX_DEPTH 10000

static void j_ws(jparser *p)
{
    while (p->i < p->len &&
           (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r'))
        p->i++;
}

static int j_err(jparser *p, const char *what)
{
    return seterr("JSON: %s: char %zu", what, p->i);
}

static int j_hex4(jparser *p, size_t at, uint32_t *out)
{
    if (at + 4 > p->len)
        return -1;
    uint32_t v = 0;
    for (size_t k = 0; k < 4; k++) {
        char c = p->s[at + k];
        int d = c >= '0' && c <= '9'   ? c - '0'
                : c >= 'a' && c <= 'f' ? c - 'a' + 10
                : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                       : -1;
        if (d < 0)
            return -1;
        v = v * 16 + (uint32_t)d;
    }
    *out = v;
    return 0;
}

/* Encodes a code point; lone surrogates as their 3-byte form, which can
 * never equal a real (valid UTF-8) package name or command. */
static void j_put_cp(sbuf *b, uint32_t c)
{
    char t[4];
    if (c < 0x80) {
        sb_addc(b, (char)c);
    } else if (c < 0x800) {
        t[0] = (char)(0xC0 | (c >> 6)), t[1] = (char)(0x80 | (c & 0x3F));
        sb_addn(b, t, 2);
    } else if (c < 0x10000) {
        t[0] = (char)(0xE0 | (c >> 12)), t[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        t[2] = (char)(0x80 | (c & 0x3F));
        sb_addn(b, t, 3);
    } else {
        t[0] = (char)(0xF0 | (c >> 18)), t[1] = (char)(0x80 | ((c >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((c >> 6) & 0x3F)), t[3] = (char)(0x80 | (c & 0x3F));
        sb_addn(b, t, 4);
    }
}

/* A string, with p->i on the opening quote. */
static int j_string(jparser *p, jstr *out)
{
    sbuf b = {0};
    bool unencodable = false;
    p->i++;
    for (;;) {
        if (p->i >= p->len) {
            free(b.s);
            return j_err(p, "Unterminated string starting at");
        }
        unsigned char c = (unsigned char)p->s[p->i];
        if (c == '"') {
            p->i++;
            break;
        }
        if (c < 0x20) {
            free(b.s);
            return j_err(p, "Invalid control character at");
        }
        if (c != '\\') {
            sb_addc(&b, (char)c);
            p->i++;
            continue;
        }
        if (p->i + 1 >= p->len) {
            free(b.s);
            return j_err(p, "Unterminated string starting at");
        }
        char e = p->s[p->i + 1];
        static const char esc_in[] = "\"\\/bfnrt", esc_out[] = "\"\\/\b\f\n\r\t";
        const char *simple = e ? strchr(esc_in, e) : NULL;
        if (simple) {
            sb_addc(&b, esc_out[simple - esc_in]);
            p->i += 2;
            continue;
        }
        if (e != 'u') {
            free(b.s);
            return j_err(p, "Invalid \\escape");
        }
        uint32_t cp;
        if (j_hex4(p, p->i + 2, &cp) < 0) {
            free(b.s);
            return j_err(p, "Invalid \\uXXXX escape");
        }
        p->i += 6;
        if (cp >= 0xD800 && cp <= 0xDBFF && p->i + 6 <= p->len && p->s[p->i] == '\\' &&
            p->s[p->i + 1] == 'u') {
            uint32_t lo;
            if (j_hex4(p, p->i + 2, &lo) < 0) {
                free(b.s);
                return j_err(p, "Invalid \\uXXXX escape");
            }
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                p->i += 6;
            }
        }
        if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF))
            unencodable = true;
        j_put_cp(&b, cp);
    }
    out->len = b.len;
    out->s = sb_take(&b);
    out->unencodable = unencodable;
    return 0;
}

static int j_value(jparser *p, jvalue *top, bool is_top);

/* A value that is only checked, not kept (inside a list or object). */
static int j_skip(jparser *p) { return j_value(p, NULL, false); }

static bool j_lit(jparser *p, const char *word)
{
    size_t n = strlen(word);
    if (p->i + n <= p->len && memcmp(p->s + p->i, word, n) == 0) {
        p->i += n;
        return true;
    }
    return false;
}

/* -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][-+]?[0-9]+)?, or NaN/Infinity/-Infinity,
 * as Python's scanner accepts. */
static bool j_number(jparser *p)
{
    size_t i = p->i;
    if (i < p->len && p->s[i] == '-')
        i++;
    if (i < p->len && p->s[i] >= '1' && p->s[i] <= '9') {
        while (i < p->len && p->s[i] >= '0' && p->s[i] <= '9')
            i++;
    } else if (i < p->len && p->s[i] == '0') {
        i++;
    } else {
        return false;
    }
    if (i + 1 < p->len && p->s[i] == '.' && p->s[i + 1] >= '0' && p->s[i + 1] <= '9') {
        i += 2;
        while (i < p->len && p->s[i] >= '0' && p->s[i] <= '9')
            i++;
    }
    if (i < p->len && (p->s[i] == 'e' || p->s[i] == 'E')) {
        size_t j = i + 1;
        if (j < p->len && (p->s[j] == '+' || p->s[j] == '-'))
            j++;
        if (j < p->len && p->s[j] >= '0' && p->s[j] <= '9') {
            while (j < p->len && p->s[j] >= '0' && p->s[j] <= '9')
                j++;
            i = j;
        }
    }
    p->i = i;
    return true;
}

/* Parses one value. With top set (the outermost value), keeps what the
 * original uses: list strings, object keys, or the string itself. */
static int j_value(jparser *p, jvalue *top, bool is_top)
{
    if (p->i >= p->len)
        return j_err(p, "Expecting value");
    char c = p->s[p->i];
    if (c == '"') {
        jstr s;
        if (j_string(p, &s) < 0)
            return -1;
        if (is_top) {
            top->kind = J_STRING;
            jv_push(top, s);
        } else if (top) {
            jv_push(top, s); /* a string in the top-level list */
        } else {
            free(s.s);
        }
        return 0;
    }
    if (c == '[' || c == '{') {
        if (++p->depth > JSON_MAX_DEPTH)
            return j_err(p, "maximum recursion depth exceeded");
        bool list = c == '[';
        jvalue *keep = is_top ? top : NULL;
        if (is_top)
            top->kind = list ? J_LIST : J_OBJECT;
        p->i++;
        j_ws(p);
        if (p->i < p->len && p->s[p->i] == (list ? ']' : '}')) {
            p->i++;
            p->depth--;
            return 0;
        }
        for (;;) {
            if (list) {
                bool is_string = p->i < p->len && p->s[p->i] == '"';
                if (j_value(p, keep, false) < 0)
                    return -1;
                if (keep && !is_string)
                    keep->nonstrings++;
            } else {
                if (p->i >= p->len || p->s[p->i] != '"')
                    return j_err(p, "Expecting property name enclosed in double quotes");
                jstr k;
                if (j_string(p, &k) < 0)
                    return -1;
                if (keep)
                    jv_push(keep, k);
                else
                    free(k.s);
                j_ws(p);
                if (p->i >= p->len || p->s[p->i] != ':')
                    return j_err(p, "Expecting ':' delimiter");
                p->i++;
                j_ws(p);
                if (j_skip(p) < 0)
                    return -1;
            }
            j_ws(p);
            if (p->i < p->len && p->s[p->i] == (list ? ']' : '}')) {
                p->i++;
                break;
            }
            if (p->i >= p->len || p->s[p->i] != ',')
                return j_err(p, "Expecting ',' delimiter");
            p->i++;
            j_ws(p);
        }
        p->depth--;
        return 0;
    }
    if (is_top)
        top->kind = J_OTHER;
    if (j_lit(p, "null") || j_lit(p, "true") || j_lit(p, "false") || j_lit(p, "NaN") ||
        j_lit(p, "Infinity") || j_lit(p, "-Infinity"))
        return 0;
    if ((c == '-' || (c >= '0' && c <= '9')) && j_number(p))
        return 0;
    return j_err(p, "Expecting value");
}

/* json.loads(text). */
static int json_load(const char *text, jvalue *out)
{
    *out = (jvalue){0};
    jparser p = {.s = text, .len = strlen(text)};
    if (p.len >= 3 && memcmp(text, "\xEF\xBB\xBF", 3) == 0)
        return seterr("JSON: Unexpected UTF-8 BOM (decode using utf-8-sig)");
    j_ws(&p);
    if (j_value(&p, out, true) < 0) {
        jv_free(out);
        return -1;
    }
    j_ws(&p);
    if (p.i != p.len) {
        jv_free(out);
        return j_err(&p, "Extra data");
    }
    return 0;
}

static const char *const jkind_name[] = {"list", "dict", "str", "int"};

/* Python's `needle in value` for a parsed value. 1 or 0, or -1 on error. */
static int json_contains(const jvalue *v, const char *needle)
{
    size_t nlen = strlen(needle);
    switch (v->kind) {
    case J_LIST:
    case J_OBJECT:
        for (size_t i = 0; i < v->n; i++)
            if (v->items[i].len == nlen && memcmp(v->items[i].s, needle, nlen) == 0)
                return 1;
        return 0;
    case J_STRING:
        return nlen == 0 || memmem(v->items[0].s, v->items[0].len, needle, nlen) != NULL;
    default:
        return seterr("argument of type '%s' is not iterable", jkind_name[v->kind]);
    }
}

/* ------------------------------------------------------------------------- */
/* What to do for one snapper config                                         */

typedef struct {
    char *description;
    char *cleanup_algorithm;
    char *userdata;
    bool userdata_unencodable;
    bool snapshot;
} snapdata;

static void snapdata_free(snapdata *d)
{
    free(d->description);
    free(d->cleanup_algorithm);
    free(d->userdata);
    *d = (snapdata){0};
}

static int get_json(const ini *c, const char *section, const char *key, jvalue *out)
{
    char *raw;
    if (ini_get(c, section, key, &raw) < 0)
        return -1;
    int rc = json_load(raw, out);
    free(raw);
    return rc;
}

/* parent_cmd in important_commands, or any package in important_packages
 * (only looked at if the commands didn't match, as the original's `or`). */
static int check_important(const ini *c, const char *section, const char *parent_cmd,
                           const slist *packages, bool *important)
{
    jvalue v;
    if (get_json(c, section, "important_commands", &v) < 0)
        return -1;
    int hit = json_contains(&v, parent_cmd);
    jv_free(&v);
    if (hit < 0)
        return -1;
    if (hit) {
        *important = true;
        return 0;
    }
    if (get_json(c, section, "important_packages", &v) < 0)
        return -1;
    hit = 0;
    for (size_t i = 0; i < packages->n && hit == 0; i++)
        hit = json_contains(&v, packages->v[i]);
    jv_free(&v);
    if (hit < 0)
        return -1;
    *important = hit;
    return 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The userdata list as a set, plus "important=yes" when it applies, sorted
 * and joined with commas. Byte order of UTF-8 is code point order, which is
 * how Python sorts. */
static int get_userdata(const ini *c, const char *section, const char *parent_cmd,
                        const slist *packages, snapdata *d)
{
    jvalue v;
    if (get_json(c, section, "userdata", &v) < 0)
        return -1;
    slist items = {0};
    bool unencodable = false;
    int rc = 0;
    if (v.kind == J_OTHER || (v.kind == J_LIST && v.nonstrings)) {
        rc = seterr("userdata in [%s] must be a list of strings", section);
    } else if (v.kind == J_STRING) {
        /* set("abc") is the set of its letters. */
        const jstr *s = &v.items[0];
        for (size_t i = 0; i < s->len;) {
            uint32_t cp;
            size_t n = u8_next((const unsigned char *)s->s, s->len, i, &cp);
            if (n == 1 && (unsigned char)s->s[i] >= 0x80) /* lone surrogate bytes */
                n = 3 <= s->len - i ? 3 : s->len - i;
            sl_push_owned(&items, xstrndup(s->s + i, n));
            i += n;
        }
        unencodable = s->unencodable;
    } else {
        for (size_t i = 0; i < v.n; i++) {
            sl_push_owned(&items, xstrndup(v.items[i].s, v.items[i].len));
            unencodable = unencodable || v.items[i].unencodable;
        }
    }
    jv_free(&v);
    bool important = false;
    if (rc == 0)
        rc = check_important(c, section, parent_cmd, packages, &important);
    if (rc == 0) {
        if (important)
            sl_push(&items, "important=yes");
        qsort(items.v, items.n, sizeof *items.v, cmp_str);
        slist uniq = {0};
        for (size_t i = 0; i < items.n; i++)
            if (i == 0 || strcmp(items.v[i], items.v[i - 1]) != 0)
                sl_push(&uniq, items.v[i]);
        d->userdata = sl_join(&uniq, ",");
        d->userdata_unencodable = unencodable;
        sl_free(&uniq);
    }
    sl_free(&items);
    return rc;
}

/* ConfigProcessor.__call__: everything is worked out for every config, in
 * the original's order, even for configs that take no snapshot, so the same
 * mistakes in snap-pac.ini are caught the same way. */
static int process_config(const ini *c, const char *section, const char *type,
                          const char *parent_cmd, const slist *packages, snapdata *d)
{
    *d = (snapdata){0};
    char *s;
    long long limit;
    if (ini_get(c, section, "desc_limit", &s) < 0)
        return -1;
    int rc = py_int(s, &limit);
    free(s);
    if (rc < 0)
        return -1;
    char key[32];
    snprintf(key, sizeof key, "%s_description", type);
    if (ini_get(c, section, key, &s) < 0)
        return -1;
    d->description = py_prefix(s, limit);
    free(s);
    if (ini_get(c, section, "cleanup_algorithm", &d->cleanup_algorithm) < 0 ||
        get_userdata(c, section, parent_cmd, packages, d) < 0 ||
        ini_get(c, section, "snapshot", &s) < 0) {
        snapdata_free(d);
        return -1;
    }
    rc = py_bool(s, &d->snapshot);
    free(s);
    if (rc < 0)
        snapdata_free(d);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* /etc/conf.d/snapper                                                       */

/* get_snapper_configs(): the first line starting with SNAPPER_CONFIGS, the
 * text between its first and second '=', quotes trimmed as the original
 * trims them, split on whitespace. */
static int get_snapper_configs(const char *path, slist *out)
{
    size_t len;
    char *text = read_text(path, &len, NULL);
    if (!text)
        return -1;
    slist lines = {0};
    /* str.split("\n") keeps a last empty piece; it never starts with the key
     * anyway, so file-style line splitting finds the same line. */
    split_lines(text, len, &lines);
    free(text);
    int rc = seterr("%s: no SNAPPER_CONFIGS line", path);
    for (size_t i = 0; i < lines.n; i++) {
        char *l = lines.v[i];
        if (strncmp(l, "SNAPPER_CONFIGS", 15) != 0)
            continue;
        size_t n = strlen(l);
        while (n > 0 && l[n - 1] == '"')
            n--;
        l[n] = '\0';
        char *eq = strchr(l, '=');
        if (!eq) {
            rc = seterr("%s: SNAPPER_CONFIGS line has no '='", path);
            break;
        }
        char *val = eq + 1;
        char *eq2 = strchr(val, '=');
        if (eq2)
            *eq2 = '\0';
        while (*val == '"')
            val++;
        py_split(val, out);
        rc = 0;
        break;
    }
    sl_free(&lines);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* The pacman command that ran the hook                                      */

/* How `ps -o args=` shows a command line (procps-ng 4): arguments joined by
 * spaces, control characters and broken UTF-8 shown as '?'. */
static char *ps_escape(const char *buf, size_t len)
{
    sbuf b = {0};
    for (size_t i = 0; i < len;) {
        uint32_t cp;
        size_t n = u8_next((const unsigned char *)buf, len, i, &cp);
        if (buf[i] == '\0')
            sb_addc(&b, ' ');
        else if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F) ||
                 (cp >= 0xDC80 && cp <= 0xDCFF && n == 1))
            sb_addc(&b, '?');
        else
            sb_addn(&b, buf + i, n);
        i += n;
    }
    return sb_take(&b);
}

/* The original runs `ps -p <parent> -o args=` and strips the result. This
 * reads the same thing from /proc without starting ps. */
static char *parent_cmdline(pid_t ppid)
{
    if (ppid <= 0)
        return xstrdup("");
    char path[PATH_MAX];
    size_t len = 0;
    snprintf(path, sizeof path, "%s/%d/cmdline", proc_dir, (int)ppid);
    char *raw = read_file(path, &len);
    if (!raw)
        return xstrdup("");
    char *shown;
    if (len > 0) {
        shown = ps_escape(raw, len);
    } else {
        /* No arguments (a kernel thread, or a process on its way out): ps
         * shows the process name in brackets. */
        free(raw);
        snprintf(path, sizeof path, "%s/%d/stat", proc_dir, (int)ppid);
        raw = read_file(path, &len);
        char *lp = raw ? memchr(raw, '(', len) : NULL;
        char *rp = raw ? memrchr(raw, ')', len) : NULL;
        if (!lp || !rp || rp < lp) {
            free(raw);
            return xstrdup("");
        }
        char *esc = ps_escape(lp + 1, (size_t)(rp - lp - 1));
        sbuf b = {0};
        sb_addc(&b, '[');
        sb_add(&b, esc);
        sb_addc(&b, ']');
        free(esc);
        shown = sb_take(&b);
    }
    free(raw);
    char *stripped = py_strip(shown, strlen(shown));
    free(shown);
    return stripped;
}

/* The package names pacman passes on standard input (NeedsTargets). Python
 * reads them with newline="\n": lines end at "\n" only, and a "\r" stays
 * part of the name. */
static void read_packages(int fd, slist *out)
{
    sbuf b = {0};
    char tmp[8192];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof tmp);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        sb_addn(&b, tmp, (size_t)n);
    }
    if (b.s)
        split_lines(b.s, b.len, out);
    free(b.s);
}

/* ------------------------------------------------------------------------- */
/* Temporary folder and the pre snapshot number file                         */

/* os.path.abspath() (with normpath) for the temp folder candidates. */
static char *py_abspath(const char *p)
{
    sbuf in = {0};
    if (p[0] != '/') {
        char *cwd = getcwd(NULL, 0);
        if (cwd) {
            sb_add(&in, cwd);
            free(cwd);
        }
        sb_addc(&in, '/');
    }
    sb_add(&in, p);
    const char *root = strncmp(in.s, "//", 2) == 0 && in.s[2] != '/' ? "//" : "/";
    slist parts = {0};
    char *save, *tok;
    for (tok = strtok_r(in.s, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        if (strcmp(tok, ".") == 0)
            continue;
        if (strcmp(tok, "..") == 0) {
            if (parts.n) {
                free(parts.v[--parts.n]);
                parts.v[parts.n] = NULL;
            }
            continue;
        }
        sl_push(&parts, tok);
    }
    free(in.s);
    sbuf out = {0};
    sb_add(&out, root);
    char *joined = sl_join(&parts, "/");
    sb_add(&out, joined);
    free(joined);
    sl_free(&parts);
    return sb_take(&out);
}

/* Python's tempfile.gettempdir(): $TMPDIR, $TEMP, $TMP, then /tmp, /var/tmp,
 * /usr/tmp, then the current folder; the first one a file can be made in.
 * Under pacman this is /tmp, the folder the removal hook clears. */
static char *python_tempdir(void)
{
    slist cands = {0};
    const char *envs[] = {"TMPDIR", "TEMP", "TMP"};
    for (size_t i = 0; i < 3; i++) {
        const char *v = getenv(envs[i]);
        if (v && *v)
            sl_push(&cands, v);
    }
    sl_push(&cands, "/tmp");
    sl_push(&cands, "/var/tmp");
    sl_push(&cands, "/usr/tmp");
    char *cwd = getcwd(NULL, 0);
    sl_push(&cands, cwd ? cwd : ".");
    free(cwd);
    char *found = NULL;
    for (size_t i = 0; i < cands.n && !found; i++) {
        char *dir = strcmp(cands.v[i], ".") == 0 ? xstrdup(".") : py_abspath(cands.v[i]);
        sbuf t = {0};
        sb_add(&t, dir);
        sb_add(&t, strcmp(dir, "/") == 0 ? "tmpXXXXXX" : "/tmpXXXXXX");
        int fd = mkostemp(t.s, O_CLOEXEC);
        if (fd >= 0) {
            bool ok = write(fd, "blat", 4) == 4;
            close(fd);
            unlink(t.s);
            if (ok)
                found = dir;
        }
        free(t.s);
        if (!found)
            free(dir);
    }
    if (!found) {
        char *list = sl_join(&cands, "', '");
        seterr("No usable temporary directory found in ['%s']", list);
        free(list);
    }
    sl_free(&cands);
    return found;
}

/* Tachi: where the pre hook leaves its note for the post hook. Run as root
 * (under pacman), a folder only root can write: in /tmp any user could
 * make a folder at the note's name, so the pre hook could never keep its
 * snapshot number. Otherwise Python's choice. */
#define TACHI_STATE_DIR "/run/snap-pac"
static char *state_dir(void)
{
    if (geteuid() != 0)
        return python_tempdir();
    if (mkdir(TACHI_STATE_DIR, 0700) < 0 && errno != EEXIST) {
        seterr("%s: %s", TACHI_STATE_DIR, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (lstat(TACHI_STATE_DIR, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != 0 ||
        (st.st_mode & 022)) {
        seterr("%s is not a folder only root can change", TACHI_STATE_DIR);
        return NULL;
    }
    return xstrdup(TACHI_STATE_DIR);
}

/* Path(tempdir) / f"snap-pac-pre_{config}", tidied as pathlib tidies it. */
static char *prefile_path(const char *tempdir, const char *config)
{
    sbuf in = {0};
    sb_add(&in, tempdir);
    if (!*tempdir || tempdir[strlen(tempdir) - 1] != '/')
        sb_addc(&in, '/');
    sb_add(&in, "snap-pac-pre_");
    sb_add(&in, config);
    const char *root = strncmp(in.s, "//", 2) == 0 && in.s[2] != '/' ? "//"
                       : in.s[0] == '/'                               ? "/"
                                                                      : "";
    sbuf out = {0};
    sb_add(&out, root);
    bool first = true;
    char *save, *tok;
    for (tok = strtok_r(in.s, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        if (strcmp(tok, ".") == 0)
            continue;
        if (!first)
            sb_addc(&out, '/');
        sb_add(&out, tok);
        first = false;
    }
    free(in.s);
    return sb_take(&out);
}

/* Post hook: the number the pre hook left, then the file is removed.
 * Returns 0 with *num NULL if there is none (a single snapshot is taken
 * instead), or -1 on errors the original would have crashed on.
 *
 * Safer than the original: the file is never opened through a symlink, and
 * one that isn't a plain file of ours is ignored and removed, because /tmp is
 * shared and anyone can put a file there. */
static int prefile_read(const char *path, char **num)
{
    *num = NULL;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT)
            return 0;
        if (errno == ELOOP) {
            fprintf(stderr, PROG ": ignoring %s: it is a symlink\n", path);
            unlink(path);
            return 0;
        }
        return seterr("%s: %s", path, strerror(errno));
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int e = errno;
        close(fd);
        return seterr("%s: %s", path, strerror(e));
    }
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        return seterr("%s: %s", path, strerror(EISDIR));
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        close(fd);
        fprintf(stderr, PROG ": ignoring %s: not a file made by this hook\n", path);
        unlink(path);
        return 0;
    }
    sbuf b = {0};
    char tmp[4096];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof tmp);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            int e = errno;
            close(fd);
            free(b.s);
            return seterr("%s: %s", path, strerror(e));
        }
        if (n == 0)
            break;
        sb_addn(&b, tmp, (size_t)n);
    }
    close(fd);
    char *s = sb_take(&b);
    size_t len = universal_newlines(s, strlen(s));
    while (len > 0 && s[len - 1] == '\n')
        s[--len] = '\0';
    if (unlink(path) < 0) {
        int e = errno;
        free(s);
        return seterr("%s: %s", path, strerror(e));
    }
    *num = s;
    return 0;
}

/* Pre hook: leaves the snapshot number for the post hook. The file is
 * always created new (an old one is removed first) and never through a
 * symlink, so a file someone planted in /tmp can't redirect a root write. */
static int prefile_write(const char *path, const char *num)
{
    for (int tries = 0; tries < 3; tries++) {
        if (unlink(path) < 0 && errno != ENOENT && errno != EISDIR)
            return seterr("%s: %s", path, strerror(errno));
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
        if (fd < 0) {
            if (errno == EEXIST)
                continue; /* someone re-created it in between; go again */
            return seterr("%s: %s", path, strerror(errno));
        }
        size_t len = strlen(num), off = 0;
        while (off < len) {
            ssize_t n = write(fd, num + off, len - off);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0) {
                int e = errno;
                close(fd);
                return seterr("%s: %s", path, strerror(e));
            }
            off += (size_t)n;
        }
        if (close(fd) < 0)
            return seterr("%s: %s", path, strerror(errno));
        return 0;
    }
    return seterr("%s: %s", path, strerror(EEXIST));
}

/* ------------------------------------------------------------------------- */
/* Running snapper                                                           */

/* SnapperCmd: the same options in the same order as the original. Each one
 * is its own argument here, so nothing in a description is ever read as
 * shell syntax. */
static void build_snapper_argv(slist *argv, const char *config, const char *type,
                               const char *cleanup_algorithm, const char *description,
                               bool nodbus, const char *pre_number, const char *userdata)
{
    sl_push(argv, "snapper");
    if (nodbus)
        sl_push(argv, "--no-dbus");
    sl_push(argv, "--config");
    sl_push(argv, config);
    sl_push(argv, "create");
    sl_push(argv, "--cleanup-algorithm");
    sl_push(argv, cleanup_algorithm);
    sl_push(argv, "--print-number");
    if (description && *description) {
        sl_push(argv, "--description");
        sl_push(argv, description);
    }
    if (userdata && *userdata) {
        sl_push(argv, "--userdata");
        sl_push(argv, userdata);
    }
    if (strcmp(type, "post") == 0) {
        if (pre_number) {
            sl_push(argv, "--pre-number");
            sl_push(argv, pre_number);
        } else {
            /* No pre number (normal when snap-pac itself was just installed):
             * a single snapshot, as the original does. */
            type = "single";
        }
    }
    sl_push(argv, "--type");
    sl_push(argv, type);
}

static bool run_not_found; /* the last run_capture: no such program */

/* Runs the command (found on PATH, like the original's shell did) with its
 * output collected and newlines as Python reads them, trailing ones removed.
 * Returns 0 if it ran and exited 0, else -1 with err_msg set; *out is always
 * set. */
static int run_capture(char *const argv[], char **out)
{
    int fds[2];
    *out = xstrdup("");
    run_not_found = false;
    if (pipe2(fds, O_CLOEXEC) < 0)
        return seterr("pipe: %s", strerror(errno));
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    pid_t pid;
    int e = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (e != 0) {
        close(fds[0]);
        run_not_found = e == ENOENT;
        return seterr("cannot run %s: %s", argv[0], strerror(e));
    }
    sbuf b = {0};
    char tmp[4096];
    for (;;) {
        ssize_t n = read(fds[0], tmp, sizeof tmp);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        sb_addn(&b, tmp, (size_t)n);
    }
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    free(*out);
    *out = sb_take(&b);
    size_t len = universal_newlines(*out, strlen(*out));
    while (len > 0 && (*out)[len - 1] == '\n')
        (*out)[--len] = '\0';
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 0;
    if (WIFEXITED(status))
        return seterr("%s exited with status %d", argv[0], WEXITSTATUS(status));
    return seterr("%s was stopped by signal %d", argv[0], WTERMSIG(status));
}

/* ------------------------------------------------------------------------- */
/* Command line                                                              */

typedef struct {
    const char *type;
    const char *ini;
    const char *conf;
} args;

static const char usage_text[] =
    "usage: snap-pac [-h] [--ini SNAP_PAC_INI] [--conf SNAPPER_CONF_FILE]\n"
    "                {pre,post}\n";

static const char help_text[] =
    "\n"
    "Script for taking pre/post snapper snapshots. Used with pacman hooks.\n"
    "\n"
    "positional arguments:\n"
    "  {pre,post}            snapper snapshot type\n"
    "\n"
    "options:\n"
    "  -h, --help            show this help message and exit\n"
    "  --ini SNAP_PAC_INI    snap-pac ini file path\n"
    "  --conf SNAPPER_CONF_FILE\n"
    "                        snapper configuration file path\n";

__attribute__((format(printf, 1, 2))) static int arg_error(const char *fmt, ...)
{
    fputs(usage_text, stderr);
    fputs(PROG ": error: ", stderr);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    return 2;
}

/* Something argparse would take as an option rather than a value. Negative
 * numbers ("-1", "-.5") and anything with a space in it are values. */
static bool looks_like_option(const char *a)
{
    if (a[0] != '-' || a[1] == '\0' || strchr(a, ' '))
        return false;
    const char *p = a + 1;
    size_t whole = strspn(p, "0123456789");
    if (p[whole] == '\0' && whole > 0)
        return false;
    if (p[whole] == '.' && p[whole + 1] && p[whole + 1 + strspn(p + whole + 1, "0123456789")] == '\0')
        return false;
    return true;
}

/* The original's argparse command line: "pre" or "post", --ini and --conf
 * (also as --ini=PATH, and shortened like --i or --co), -h/--help. Returns 0
 * to go on, or the exit status: 0 after help, 2 after an error. */
static int parse_args(int argc, char **argv, args *a, bool *done)
{
    *a = (args){.ini = "/etc/snap-pac.ini", .conf = "/etc/conf.d/snapper"};
    *done = true;
    sbuf extras = {0};
    bool dashdash = false;
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        if (!dashdash && strcmp(s, "--") == 0) {
            dashdash = true;
            continue;
        }
        if (!dashdash && strncmp(s, "--", 2) == 0) {
            const char *eq = strchr(s, '=');
            size_t nlen = eq ? (size_t)(eq - s) : strlen(s);
            const char **slot = NULL;
            const char *name = NULL;
            if (nlen > 2 && nlen <= 6 && strncmp(s, "--help", nlen) == 0) {
                if (eq) {
                    free(extras.s);
                    return arg_error("argument -h/--help: ignored explicit argument '%s'",
                                     eq + 1);
                }
                fputs(usage_text, stdout);
                fputs(help_text, stdout);
                free(extras.s);
                return 0;
            } else if (nlen > 2 && nlen <= 5 && strncmp(s, "--ini", nlen) == 0) {
                slot = &a->ini, name = "--ini";
            } else if (nlen > 2 && nlen <= 6 && strncmp(s, "--conf", nlen) == 0) {
                slot = &a->conf, name = "--conf";
            }
            if (slot) {
                if (eq) {
                    *slot = eq + 1;
                } else if (i + 1 < argc && !looks_like_option(argv[i + 1])) {
                    *slot = argv[++i];
                } else {
                    free(extras.s);
                    return arg_error("argument %s: expected one argument", name);
                }
                continue;
            }
        }
        if (!dashdash && strncmp(s, "-h", 2) == 0) {
            fputs(usage_text, stdout);
            fputs(help_text, stdout);
            free(extras.s);
            return 0;
        }
        if (!dashdash && looks_like_option(s)) {
            if (extras.len)
                sb_addc(&extras, ' ');
            sb_add(&extras, s);
            continue;
        }
        if (!a->type) {
            if (strcmp(s, "pre") != 0 && strcmp(s, "post") != 0) {
                free(extras.s);
                return arg_error(
                    "argument type: invalid choice: '%s' (choose from 'pre', 'post')", s);
            }
            a->type = s;
            continue;
        }
        if (extras.len)
            sb_addc(&extras, ' ');
        sb_add(&extras, s);
    }
    int rc = 0;
    if (!a->type)
        rc = arg_error("the following arguments are required: type");
    else if (extras.len)
        rc = arg_error("unrecognized arguments: %s", extras.s);
    else
        *done = false;
    free(extras.s);
    return rc;
}

/* SNAP_PAC_SKIP=y/yes/true/1 (any case) turns the hook off for one run. */
static bool check_skip(void)
{
    const char *v = getenv("SNAP_PAC_SKIP");
    if (!v)
        return false;
    char *l = xstrdup(v);
    ascii_lower(l);
    bool skip = !strcmp(l, "y") || !strcmp(l, "yes") || !strcmp(l, "true") || !strcmp(l, "1");
    free(l);
    return skip;
}

/* Inside a chroot (say, pacman run from an install medium), the system's
 * D-Bus isn't there, so snapper must work without it. */
static int detect_chroot(bool *chroot)
{
    struct stat a, b;
    if (stat("/", &a) < 0)
        return seterr("/: %s", strerror(errno));
    if (stat(proc1_root, &b) < 0)
        return seterr("%s: %s", proc1_root, strerror(errno));
    /* Python compares the whole stat result, times in whole seconds. */
    *chroot = !(a.st_mode == b.st_mode && a.st_ino == b.st_ino && a.st_dev == b.st_dev &&
                a.st_nlink == b.st_nlink && a.st_uid == b.st_uid && a.st_gid == b.st_gid &&
                a.st_size == b.st_size && a.st_atim.tv_sec == b.st_atim.tv_sec &&
                a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_ctim.tv_sec == b.st_ctim.tv_sec);
    return 0;
}

/* ------------------------------------------------------------------------- */

static int write_all(int fd, const char *s, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, s + off, len - off);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Tachi: telling people that an update went ahead without an undo point     */

#define NOTICE_FILE "snapshot-missed"

/* Why no undo point was made, in plain words. These go in pacman's output
 * and in the notice file, so they are whole sentences without jargon. */
#define WHY_SETTINGS_UNREADABLE "The snapshot settings file could not be read."
#define WHY_SETTINGS_WRONG "The snapshot settings file has a mistake in it."
#define WHY_TOOL_SETTINGS "The snapshot tool's own settings could not be read."
#define WHY_NOT_READY "The snapshot could not be prepared."
#define WHY_TOOL_MISSING "The snapshot tool is not installed."
#define WHY_TOOL_FAILED "The snapshot tool failed."
#define WHY_NOT_SET_UP "Snapshots are not set up on this Mac."

/* The first thing that went wrong in this run: the plain reason, and the
 * exact message behind it for the system log. */
typedef struct {
    const char *reason; /* NULL while nothing has gone wrong */
    char detail[sizeof err_msg];
} missed;

static void miss(missed *m, const char *reason)
{
    if (m->reason)
        return;
    m->reason = reason;
    memcpy(m->detail, err_msg, sizeof m->detail);
    m->detail[sizeof m->detail - 1] = '\0';
}

/* Whether the system can take snapshots at all. The tests put their own
 * answer here. */
static bool root_btrfs(void)
{
    struct statfs fs;
    return statfs("/", &fs) == 0 && fs.f_type == BTRFS_SUPER_MAGIC;
}
static bool (*root_is_btrfs)(void) = root_btrfs;

/* One warning-level line in the system log. The tests put their own
 * function here, so they never write to the real log. */
static void notice_syslog(const char *text)
{
    openlog(PROG, 0, LOG_DAEMON);
    syslog(LOG_WARNING, "%s", text);
    closelog();
}
static void (*notice_log)(const char *text) = notice_syslog;

/* The lasting notice: <notice_dir>/snapshot-missed, two lines, the time in
 * UTC and the reason. Written under a temporary name in the same folder and
 * renamed into place, so a reader never sees half a file; neither the folder
 * nor the file is opened through a symlink. Returns -1 with err_msg set. */
static int notice_write(const char *reason)
{
    bool made_dir = mkdir(notice_dir, 0755) == 0;
    if (!made_dir && errno != EEXIST)
        return seterr("%s: %s", notice_dir, strerror(errno));
    int dfd = open(notice_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0)
        return seterr("%s: %s", notice_dir, strerror(errno));
    if (made_dir)
        fchmod(dfd, 0755); /* whatever the umask was */

    char stamp[32] = "";
    time_t now = time(NULL);
    struct tm tm;
    if (!gmtime_r(&now, &tm) || !strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", &tm))
        snprintf(stamp, sizeof stamp, "1970-01-01T00:00:00Z");
    sbuf text = {0};
    sb_add(&text, stamp);
    sb_addc(&text, '\n');
    sb_add(&text, reason);
    sb_addc(&text, '\n');

    char tmp[64];
    snprintf(tmp, sizeof tmp, "." NOTICE_FILE ".%ld.tmp", (long)getpid());
    int fd = -1, e = EEXIST;
    for (int tries = 0; tries < 3 && fd < 0; tries++) {
        if (unlinkat(dfd, tmp, 0) < 0 && errno != ENOENT) {
            e = errno;
            break;
        }
        fd = openat(dfd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd < 0 && (e = errno) != EEXIST)
            break;
    }
    int rc = 0;
    if (fd < 0) {
        rc = seterr("%s/%s: %s", notice_dir, tmp, strerror(e));
    } else {
        bool ok = fchmod(fd, 0644) == 0 && write_all(fd, text.s, text.len) == 0;
        e = errno;
        if (close(fd) < 0 && ok) {
            ok = false;
            e = errno;
        }
        if (ok && renameat(dfd, tmp, dfd, NOTICE_FILE) < 0) {
            ok = false;
            e = errno;
        }
        if (!ok) {
            unlinkat(dfd, tmp, 0);
            rc = seterr("%s/%s: %s", notice_dir, NOTICE_FILE, strerror(e));
        }
    }
    free(text.s);
    close(dfd);
    return rc;
}

/* A pre snapshot worked again: the notice has had its day. */
static void notice_clear(void)
{
    int dfd = open(notice_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0)
        return;
    unlinkat(dfd, NOTICE_FILE, 0);
    close(dfd);
}

/* Says, everywhere it should be said, that this run made no snapshot. */
static void report_missed(bool pre, const missed *m)
{
    if (!pre) {
        /* The update is already done; the undo point from before it (or the
         * notice about that) stands. */
        fprintf(stderr, "Tachi: no snapshot was made after this update: %s\n", m->reason);
        return;
    }
    fprintf(stderr, "Tachi: no undo point was made before this update: %s The update continues.\n",
            m->reason);
    sbuf line = {0};
    sb_add(&line, "no undo point was made before this update: ");
    sb_add(&line, m->reason);
    if (m->detail[0]) {
        sb_add(&line, " (");
        sb_add(&line, m->detail);
        sb_addc(&line, ')');
    }
    for (size_t i = 0; i < line.len; i++) /* one line, whatever the detail */
        if ((unsigned char)line.s[i] < ' ' || line.s[i] == 0x7f)
            line.s[i] = ' ';
    notice_log(line.s);
    free(line.s);
    if (notice_write(m->reason) < 0)
        fprintf(stderr, "Tachi: a note about this could not be saved: %s\n", err_msg);
}

/* ------------------------------------------------------------------------- */

/* After the command line is understood, this always returns 0: whatever is
 * wrong with the settings or with snapper, the update must go on. */
static int snap_pac_main(int argc, char **argv)
{
    if (check_skip()) {
        fputs("snapper snapshots skipped\n", stderr);
        return 0;
    }
    args a;
    bool done;
    int rc = parse_args(argc, argv, &a, &done);
    if (done)
        return rc;

    bool pre = strcmp(a.type, "pre") == 0;
    char *parent_cmd = parent_cmdline(getppid());
    slist packages = {0};
    read_packages(STDIN_FILENO, &packages);
    ini cfg;
    ini_init(&cfg, parent_cmd, &packages);
    slist configs = {0};
    bool chroot = false;
    char *tempdir = NULL;
    missed m = {0};
    size_t made = 0; /* snapshots taken in this run */
    bool root_off = false; /* snap-pac.ini switches root's snapshots off */
    if (ini_read(&cfg, a.ini) < 0)
        miss(&m, WHY_SETTINGS_UNREADABLE);
    else if (detect_chroot(&chroot) < 0)
        miss(&m, WHY_NOT_READY);
    else if (get_snapper_configs(a.conf, &configs) < 0)
        miss(&m, WHY_TOOL_SETTINGS);
    bool stop = m.reason != NULL;

    for (size_t i = 0; i < configs.n && !stop; i++) {
        const char *config = configs.v[i];
        snapdata d;
        if (process_config(&cfg, config, a.type, parent_cmd, &packages, &d) < 0) {
            miss(&m, WHY_SETTINGS_WRONG);
            break;
        }
        if (!d.snapshot) {
            root_off |= strcmp(config, "root") == 0;
            snapdata_free(&d);
            continue;
        }
        if (!tempdir && !(tempdir = state_dir())) {
            snapdata_free(&d);
            miss(&m, WHY_NOT_READY);
            break;
        }
        char *path = prefile_path(tempdir, config);
        char *pre_number = NULL;
        if (!pre && prefile_read(path, &pre_number) < 0) {
            miss(&m, WHY_NOT_READY);
            stop = true;
        } else if (d.userdata_unencodable) {
            /* Python can't put a NUL or a lone surrogate in a command. */
            seterr("userdata for %s has a character that can't be passed to snapper", config);
            miss(&m, WHY_SETTINGS_WRONG);
            stop = true;
        } else {
            slist cmd = {0};
            build_snapper_argv(&cmd, config, a.type, d.cleanup_algorithm, d.description, chroot,
                               pre_number, d.userdata);
            char *num;
            bool ok = run_capture(cmd.v, &num) == 0;
            /* The same line as the original, even when snapper failed. */
            sbuf line = {0};
            sb_add(&line, "==> ");
            sb_add(&line, config);
            sb_add(&line, ": ");
            sb_add(&line, num);
            sb_addc(&line, '\n');
            fputs(line.s, stderr);
            free(line.s);
            if (ok) {
                made++;
            } else {
                fprintf(stderr, PROG ": snapper failed for %s: %s\n", config, err_msg);
                miss(&m, run_not_found ? WHY_TOOL_MISSING : WHY_TOOL_FAILED);
            }
            if (pre) {
                if (ok) {
                    /* The snapshot exists, so this is no missed undo point:
                     * the post hook just takes a single one. */
                    if (prefile_write(path, num) < 0)
                        fprintf(stderr, PROG ": the number of snapshot %s could not be kept: %s\n",
                                num, err_msg);
                } else {
                    /* No pre number from a failed snapshot, and no stale one
                     * from an earlier run: post then takes a single one. */
                    unlink(path);
                }
            }
            free(num);
            sl_free(&cmd);
        }
        free(pre_number);
        free(path);
        snapdata_free(&d);
    }

    if (pre && made == 0 && !m.reason && !root_off && !chroot && root_is_btrfs()) {
        seterr("%s: no configuration to snapshot", a.conf);
        miss(&m, WHY_NOT_SET_UP);
    }
    if (m.reason)
        report_missed(pre, &m);
    else if (pre && made > 0)
        notice_clear();

    free(tempdir);
    sl_free(&configs);
    ini_free(&cfg);
    sl_free(&packages);
    free(parent_cmd);
    return 0;
}

#ifndef TACHI_SNAP_PAC_TEST
int main(int argc, char **argv) { return snap_pac_main(argc, argv); }
#endif
