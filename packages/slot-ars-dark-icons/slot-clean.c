/* SPDX-License-Identifier: MIT */
/*
 * Tachi: takes dead weight out of the pack's icons while the package is
 * built. Many of them carry hundreds of definitions that nothing in the
 * picture uses, plus notes the drawing program left for itself. Every app
 * reads all of that again for each icon it shows.
 *
 *   slot-clean FOLDER      cleans every .svg file under FOLDER
 *
 * What goes, and nothing else:
 *   - comments, <metadata>, and Inkscape's and Sodipodi's own elements and
 *     attributes (<metadata> that names an author or a licence stays);
 *   - things directly inside <defs> whose id nothing refers to;
 *   - the line break and indent in front of something that went.
 *
 * Nobody looks at 16,000 icons afterwards, so a file with anything unusual
 * in it is left exactly as it was. Each cleaned icon is read back and
 * compared with the original before it is saved; a difference in what it
 * draws stops the build. Symbolic links are never followed or replaced.
 * It runs only while building and isn't part of the package.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xmlerror.h>

#define SVG "http://www.w3.org/2000/svg"
#define INKSCAPE "http://www.inkscape.org/namespaces/inkscape"
#define SODIPODI "http://sodipodi.sourceforge.net/DTD/sodipodi-0.dtd"
#define BLANKS " \t\r\n"

/* A file with any of these is left alone: what it shows can depend on more
 * than its shapes and their ids. */
static const char *const off_limits[] = {
    "script", "foreignObject", "switch", "flowRoot", "animate", "animateColor",
    "animateMotion", "animateTransform", "set", "mpath", "discard", NULL};

/* CSS that goes by an element's place or attributes, or that comes from
 * elsewhere: taking a neighbour away could change what it picks. */
static const char *const odd_css[] = {
    "\\", "[", "+", "~", "@", ":first", ":last", ":nth", ":only", ":empty",
    ":has", NULL};

static const char *const drawn[] = {
    "path", "rect", "circle", "ellipse", "line", "polyline", "polygon",
    "text", "tspan", "image", "use", "g", NULL};

/* Inside <defs>, these show up only where their id is used. */
static const char *const by_id_only[] = {
    "linearGradient", "radialGradient", "pattern", "clipPath", "mask",
    "filter", "marker", "symbol", "path", "rect", "circle", "ellipse", "line",
    "polyline", "polygon", "text", "image", "use", "g", NULL};

/* These work without an id, so whatever holds one of them stays. */
static const char *const works_without_id[] = {
    "style", "defs", "font", "font-face", "color-profile", NULL};

/* Blanks and comments in here are part of the words or the CSS. */
static const char *const words[] = {
    "text", "tspan", "textPath", "tref", "style", "title", "desc", NULL};

/* <metadata> with one of these says who made the icon, or its licence. */
static const char *const credits[] = {
    "license", "License", "creator", "rights", "publisher", "contributor",
    NULL};

/* Text that grows as it is added to. It always ends in a zero byte. */
struct text {
    char *s;
    size_t len, room;
};

static char **paths;
static size_t path_count, path_room;

static void __attribute__((noreturn)) die(const char *path, const char *why) {
    fprintf(stderr, "slot-clean: %s: %s\n", path, why);
    exit(1);
}

static void add(struct text *t, const char *s, size_t n) {
    if (t->room - t->len <= n) {
        size_t room = t->room ? t->room : 4096;
        while (room - t->len <= n) room *= 2;
        char *bigger = realloc(t->s, room);
        if (!bigger) die("memory", strerror(errno));
        t->s = bigger;
        t->room = room;
    }
    memcpy(t->s + t->len, s, n);
    t->len += n;
    t->s[t->len] = 0;
}

static void add_string(struct text *t, const char *s) {
    add(t, s, strlen(s));
}

static void empty(struct text *t) {
    t->len = 0;
    add(t, "", 0);
}

static bool same(const struct text *a, const struct text *b) {
    return a->len == b->len && !memcmp(a->s, b->s, a->len);
}

static const char *str(const xmlChar *s) {
    return s ? (const char *)s : "";
}

static bool named(const xmlChar *name, const char *want) {
    return !strcmp(str(name), want);
}

static bool in_list(const xmlChar *name, const char *const *list) {
    for (; *list; list++)
        if (named(name, *list)) return true;
    return false;
}

/* An attribute's value. odd() has made sure that it is one piece of text. */
static const char *value(const xmlAttr *a) {
    return a->children ? str(a->children->content) : "";
}

static bool is_svg(const xmlNode *n, const char *name) {
    return n && n->type == XML_ELEMENT_NODE && n->ns &&
           named(n->ns->href, SVG) && named(n->name, name);
}

static bool is_editors(const xmlNs *ns) {
    return ns && (named(ns->href, INKSCAPE) || named(ns->href, SODIPODI));
}

/* The node after n and all that is inside it, within top. */
static xmlNode *node_after(xmlNode *n, const xmlNode *top) {
    for (; n && n != top; n = n->parent)
        if (n->next) return n->next;
    return NULL;
}

/* The next node in the order of the file, within top. */
static xmlNode *next_node(xmlNode *n, const xmlNode *top) {
    if (n->type == XML_ELEMENT_NODE && n->children) return n->children;
    return node_after(n, top);
}

/* Whether an element is something the drawing program left behind. */
static bool is_leftover(xmlNode *n) {
    if (is_editors(n->ns)) return true;
    if (!is_svg(n, "metadata")) return false;
    for (xmlNode *in = n; in; in = next_node(in, n))
        if (in->type == XML_ELEMENT_NODE && in_list(in->name, credits)) return false;
    return true;
}

static bool in_words(const xmlNode *n) {
    for (; n && n->type == XML_ELEMENT_NODE; n = n->parent)
        if (in_list(n->name, words)) return true;
    return false;
}

static bool is_blank(const xmlNode *n) {
    const char *s = str(n->content);
    return !s[strspn(s, BLANKS)];
}

/* Whether a "#id" in this text is written in a way is_used() can't
 * follow: with a % code or a CSS escape. In an href, the id is all that
 * comes after the #. */
static bool odd_use(const char *s, bool href) {
    for (; (s = strchr(s, '#')); s++) {
        size_t n = href ? strlen(s) : strcspn(s, BLANKS "'\"();,{}<>");
        if (memchr(s, '%', n) || memchr(s, '\\', n)) return true;
    }
    return false;
}

static const char *odd_element(xmlNode *n) {
    if (in_list(n->name, off_limits)) return "has a script, movement or a choice of drawings";
    for (const xmlAttr *a = n->properties; a; a = a->next) {
        const xmlNode *v = a->children;
        if (v && (v->type != XML_TEXT_NODE || v->next)) return "has an attribute in pieces";
        if (named(a->name, "base")) return "sets a base address";
        if (odd_use(value(a), named(a->name, "href"))) return "writes an id in an odd way";
    }
    if (named(n->name, "style")) {
        for (const xmlNode *css = n->children; css; css = css->next) {
            if (css->type != XML_TEXT_NODE && css->type != XML_CDATA_SECTION_NODE)
                return "has more than text in its CSS";
            const char *s = str(css->content);
            for (const char *const *odd = odd_css; *odd; odd++)
                if (strstr(s, *odd)) return "has unusual CSS";
            if (odd_use(s, false)) return "writes an id in an odd way";
        }
    }
    if (is_leftover(n))
        for (xmlNode *in = n; in; in = next_node(in, n))
            if (in->type == XML_ELEMENT_NODE &&
                (in_list(in->name, drawn) || in_list(in->name, works_without_id)))
                return "has shapes or CSS in its editor's notes";
    return NULL;
}

/* A viewBox of four plain numbers, the last two above zero. */
static bool is_view_box(const char *s) {
    for (int i = 0; i < 4; i++) {
        s += strspn(s, BLANKS ",");
        char *end;
        double number = strtod(s, &end);
        if (end == s || (i >= 2 && !(number > 0))) return false;
        s = end;
    }
    return !s[strspn(s, BLANKS)];
}

/* Without a size of its own, an icon is measured by what is in it. */
static bool has_size(const xmlNode *root) {
    const char *box = NULL, *width = NULL, *height = NULL;
    for (const xmlAttr *a = root->properties; a; a = a->next) {
        if (a->ns) continue;
        if (named(a->name, "viewBox")) box = value(a);
        if (named(a->name, "width")) width = value(a);
        if (named(a->name, "height")) height = value(a);
    }
    if (box) return is_view_box(box);
    return width && height && *width && *height && !strchr(width, '%') && !strchr(height, '%');
}

/* Why a file had better stay as it is, or NULL if it is an ordinary icon. */
static const char *odd(const xmlDoc *doc) {
    if (doc->intSubset || doc->extSubset) return "has a DTD";
    if (doc->encoding && strcasecmp(str(doc->encoding), "UTF-8")) return "isn't in UTF-8";
    for (const xmlNode *n = doc->children; n; n = n->next)
        if (n->type != XML_ELEMENT_NODE && n->type != XML_COMMENT_NODE)
            return "has instructions outside the drawing";
    xmlNode *root = xmlDocGetRootElement(doc);
    if (!is_svg(root, "svg")) return "isn't an SVG drawing";
    for (xmlNode *n = root; n; n = next_node(n, root)) {
        if (n->type == XML_ELEMENT_NODE) {
            const char *why = odd_element(n);
            if (why) return why;
        } else if (n->type != XML_TEXT_NODE && n->type != XML_CDATA_SECTION_NODE &&
                   n->type != XML_COMMENT_NODE) {
            return "has entities or instructions in the drawing";
        }
    }
    return has_size(root) ? NULL : "doesn't say how big it is";
}

/* Takes a node out, along with the line break and indent in front of it. */
static void take_out(xmlNode *n) {
    xmlNode *before = n->prev;
    if (before && before->type == XML_TEXT_NODE && is_blank(before) &&
        xmlNodeGetSpacePreserve(n->parent) != 1 && !in_words(n->parent)) {
        xmlUnlinkNode(before);
        xmlFreeNode(before);
    }
    xmlUnlinkNode(n);
    xmlFreeNode(n);
}

static void remove_leftovers(xmlDoc *doc, const char *path) {
    xmlNode *root = xmlDocGetRootElement(doc);
    for (xmlNode *n = doc->children, *next; n; n = next) {
        next = n->next;
        if (n->type == XML_COMMENT_NODE) take_out(n);
    }
    for (xmlNode *n = root, *next; n; n = next) {
        if (n->type == XML_ELEMENT_NODE ? is_leftover(n)
                                        : n->type == XML_COMMENT_NODE && !in_words(n->parent)) {
            next = node_after(n, root);
            take_out(n);
            continue;
        }
        next = next_node(n, root);
        if (n->type != XML_ELEMENT_NODE) continue;
        for (xmlAttr *a = n->properties, *following; a; a = following) {
            following = a->next;
            if (is_editors(a->ns) && xmlRemoveProp(a) < 0) die(path, "can't take an attribute out");
        }
    }
}

/* Gathers all text an id could be used in: every attribute from its first #
 * on (url(#id), quoted or not, href="#id"), and all text, CSS included. */
static void find_uses(xmlNode *root, struct text *uses) {
    empty(uses);
    for (xmlNode *n = root; n; n = next_node(n, root)) {
        if (n->type == XML_ELEMENT_NODE) {
            for (const xmlAttr *a = n->properties; a; a = a->next) {
                const char *use = strchr(value(a), '#');
                if (!use) continue;
                add_string(uses, "\n");
                add_string(uses, use);
            }
            add_string(uses, "\n");
        } else if (n->type != XML_COMMENT_NODE) {
            add_string(uses, str(n->content));
        }
    }
}

/* Whether "#id" is in there. The id is compared as a whole, so ids with
 * spaces work, and "#path1" isn't found in "#path12". When in doubt (as with
 * "#a" in "#a.b") the answer is yes, which only keeps more. */
static bool is_used(const struct text *uses, const char *id) {
    size_t n = strlen(id);
    for (const char *p = uses->s; (p = strchr(p, '#')); p++) {
        if (strncmp(p + 1, id, n)) continue;
        unsigned char c = (unsigned char)p[1 + n];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c >= 0x80))
            return true;
    }
    return false;
}

/* Whether something directly inside <defs> can go: it is of a kind that
 * needs its id to be seen, it has one, and neither that id nor any id
 * further inside it is used. */
static bool is_unused(xmlNode *top, const struct text *uses) {
    bool own_id = false;
    if (!in_list(top->name, by_id_only) || !is_svg(top, str(top->name))) return false;
    for (xmlNode *n = top; n; n = next_node(n, top)) {
        if (n->type != XML_ELEMENT_NODE) continue;
        if (in_list(n->name, works_without_id)) return false;
        for (const xmlAttr *a = n->properties; a; a = a->next) {
            if (!named(a->name, "id")) continue;
            if (is_used(uses, value(a))) return false;
            if (n == top && !a->ns && *value(a)) own_id = true;
        }
    }
    return own_id;
}

/* One unused definition can be the only user of the next, so this goes
 * round until nothing more can go. */
static void remove_unused(xmlNode *root) {
    static struct text uses;
    bool removed;
    do {
        removed = false;
        find_uses(root, &uses);
        for (xmlNode *n = root, *next; n; n = next) {
            if (n->type == XML_ELEMENT_NODE && is_svg(n->parent, "defs") && is_unused(n, &uses)) {
                next = node_after(n, root);
                take_out(n);
                removed = true;
            } else {
                next = next_node(n, root);
            }
        }
    } while (removed);
}

/* Writes down what a file holds: every element in order and how they nest,
 * with all attributes and text, but without what remove_leftovers() takes.
 * <defs> is left out unless asked for. Two files with the same record draw
 * the same shapes. Blanks count only inside words. */
static void record(xmlNode *n, bool with_defs, bool blanks, struct text *out) {
    for (; n; n = n->next) {
        if (n->type == XML_TEXT_NODE || n->type == XML_CDATA_SECTION_NODE) {
            const char *s = str(n->content);
            if (blanks) add_string(out, s);
            for (; !blanks && *s; s++)
                if (!strchr(BLANKS, *s)) add(out, s, 1);
        } else if (n->type == XML_ELEMENT_NODE && !is_leftover(n) &&
                   (with_defs || !is_svg(n, "defs"))) {
            add_string(out, "\n<");
            add_string(out, n->ns ? str(n->ns->href) : "");
            add_string(out, " ");
            add_string(out, str(n->name));
            for (const xmlAttr *a = n->properties; a; a = a->next) {
                if (is_editors(a->ns)) continue;
                add_string(out, "\n ");
                add_string(out, a->ns ? str(a->ns->href) : "");
                add_string(out, " ");
                add_string(out, str(a->name));
                add_string(out, "=");
                add_string(out, value(a));
            }
            add_string(out, "\n>");
            record(n->children, with_defs, blanks || in_list(n->name, words), out);
            add_string(out, "\n/");
        }
    }
}

/* Every id in the file, each ending in a zero byte. */
static void list_ids(xmlNode *root, struct text *ids) {
    empty(ids);
    for (xmlNode *n = root; n; n = next_node(n, root)) {
        if (n->type != XML_ELEMENT_NODE) continue;
        for (const xmlAttr *a = n->properties; a; a = a->next)
            if (named(a->name, "id")) add(ids, value(a), strlen(value(a)) + 1);
    }
}

static bool has_id(xmlNode *root, const char *id) {
    for (xmlNode *n = root; n; n = next_node(n, root)) {
        if (n->type != XML_ELEMENT_NODE) continue;
        for (const xmlAttr *a = n->properties; a; a = a->next)
            if (named(a->name, "id") && !strcmp(value(a), id)) return true;
    }
    return false;
}

/* Whether the cleaned file uses an id that only the original had. An id
 * that the original lacked too is not our doing. */
static bool misses_id(xmlNode *root, const struct text *ids) {
    static struct text uses;
    find_uses(root, &uses);
    for (const char *id = ids->s; id < ids->s + ids->len; id += strlen(id) + 1)
        if (is_used(&uses, id) && !has_id(root, id)) return true;
    return false;
}

/* NULL unless the XML is flawless: a mere warning counts as a failure. */
static xmlDoc *parse(const char *data, size_t size) {
    if (!size || size > INT_MAX) return NULL;
    xmlParserCtxt *parser = xmlNewParserCtxt();
    if (!parser) die("memory", "can't start the XML parser");
    xmlDoc *doc = xmlCtxtReadMemory(parser, data, (int)size, NULL, NULL,
                                    XML_PARSE_NONET | XML_PARSE_HUGE | XML_PARSE_NOERROR |
                                        XML_PARSE_NOWARNING);
    if (doc && xmlCtxtGetLastError(parser)) {
        xmlFreeDoc(doc);
        doc = NULL;
    }
    xmlFreeParserCtxt(parser);
    return doc;
}

static char *read_file(const char *path, struct stat *st) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 || fstat(fd, st) < 0) die(path, strerror(errno));
    if (!S_ISREG(st->st_mode)) die(path, "isn't an ordinary file");
    size_t size = (size_t)st->st_size;
    char *data = malloc(size + 1);
    if (!data) die(path, strerror(errno));
    for (size_t got = 0; got < size;) {
        ssize_t n = read(fd, data + got, size - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) die(path, n < 0 ? strerror(errno) : "ended too soon");
        got += (size_t)n;
    }
    data[size] = 0;
    close(fd);
    return data;
}

/* Puts the new contents in place in one step, with the old file's mode and
 * date. A file that shared its storage with others gets its own; the
 * recipe's hardlink step joins equal files again afterwards. */
static void replace(const char *path, const struct stat *st, const char *data, size_t size) {
    char temp[PATH_MAX];
    const char *slash = strrchr(path, '/');
    int n = snprintf(temp, sizeof temp, "%.*s.slot-clean.XXXXXX",
                     slash ? (int)(slash + 1 - path) : 0, path);
    if (n < 0 || (size_t)n >= sizeof temp) die(path, "has too long a name");
    int fd = mkstemp(temp);
    if (fd < 0) die(path, strerror(errno));
    bool ok = true;
    for (size_t put = 0; ok && put < size;) {
        ssize_t w = write(fd, data + put, size - put);
        if (w > 0) put += (size_t)w;
        else ok = w < 0 && errno == EINTR;
    }
    const struct timespec times[2] = {st->st_atim, st->st_mtim};
    ok = ok && fchmod(fd, st->st_mode & 07777) == 0 && futimens(fd, times) == 0;
    int error = errno;
    if (close(fd) < 0 && ok) {
        ok = false;
        error = errno;
    }
    if (ok && rename(temp, path) < 0) {
        ok = false;
        error = errno;
    }
    if (ok) return;
    unlink(temp);
    die(path, strerror(error));
}

/* Cleans one icon and returns the bytes saved: 0 if it stays as it was. */
static size_t clean(const char *path) {
    static struct text picture, whole, again, ids;
    struct stat st;
    char *data = read_file(path, &st);
    size_t size = (size_t)st.st_size, saved = 0;
    xmlDoc *doc = parse(data, size);
    const char *why = doc ? odd(doc) : "isn't flawless XML";
    if (!why) {
        xmlNode *root = xmlDocGetRootElement(doc);
        empty(&picture);
        record(root, false, false, &picture);
        list_ids(root, &ids);

        remove_leftovers(doc, path);
        remove_unused(root);
        empty(&whole);
        record(root, true, false, &whole);

        xmlChar *out = NULL;
        int length = 0;
        xmlDocDumpFormatMemoryEnc(doc, &out, &length, "UTF-8", 0);
        if (!out || length <= 0) die(path, "can't be written out again");
        if ((size_t)length < size) {
            xmlDoc *result = parse((const char *)out, (size_t)length);
            if (!result) die(path, "came out as broken XML");
            root = xmlDocGetRootElement(result);
            empty(&again);
            record(root, true, false, &again);
            if (!same(&whole, &again)) {
                why = "reads differently once it is written out";
            } else {
                /* Outside <defs>, it must still be the original drawing. */
                empty(&again);
                record(root, false, false, &again);
                if (!same(&picture, &again)) die(path, "no longer draws the same shapes");
                if (misses_id(root, &ids)) why = "uses the id of something that would go";
            }
            if (!why) {
                replace(path, &st, (const char *)out, (size_t)length);
                saved = size - (size_t)length;
            }
            xmlFreeDoc(result);
        }
        xmlFree(out);
    }
    if (why) fprintf(stderr, "slot-clean: left alone: %s %s\n", path, why);
    if (doc) xmlFreeDoc(doc);
    free(data);
    return saved;
}

/* Only makes the list. Files are replaced once the walk is over, so it can't
 * trip over them. */
static int found(const char *path, const struct stat *st, int kind, struct FTW *where) {
    (void)where;
    if (kind == FTW_NS || kind == FTW_DNR) die(path, "can't be read");
    size_t n = strlen(path);
    if (kind != FTW_F || !S_ISREG(st->st_mode) || n < 4 || strcmp(path + n - 4, ".svg")) return 0;
    if (path_count == path_room) {
        path_room = path_room ? path_room * 2 : 1024;
        char **more = realloc(paths, path_room * sizeof *paths);
        if (!more) die("memory", strerror(errno));
        paths = more;
    }
    if (!(paths[path_count] = strdup(path))) die("memory", strerror(errno));
    path_count++;
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fputs("usage: slot-clean FOLDER\n", stderr);
        return 2;
    }
    if (nftw(argv[1], found, 32, FTW_PHYS) != 0) die(argv[1], strerror(errno));
    if (!path_count) die(argv[1], "has no icons in it");
    size_t cleaned = 0;
    unsigned long long saved = 0;
    for (size_t i = 0; i < path_count; i++) {
        size_t bytes = clean(paths[i]);
        if (bytes) cleaned++;
        saved += bytes;
        free(paths[i]);
    }
    free(paths);
    printf("slot-clean: %zu of %zu icons cleaned, %llu KB saved\n", cleaned, path_count,
           saved / 1024);
    return 0;
}
