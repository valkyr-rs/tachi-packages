// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Tests for tachi-snap-pac, in C, against the hook's own code.
 *
 * Build: cc $CFLAGS -Wall -Wextra -o tachi-snap-pac-test tachi-snap-pac-test.c
 * Run:   ./tachi-snap-pac-test
 *
 * Everything happens in a temporary folder. snapper is never run: for the
 * whole-hook tests this program stands in for it (run under the name
 * "snapper", it writes down its arguments and prints a made-up number).
 * No root needed, nothing outside the temporary folder is touched.
 */

#define TACHI_SNAP_PAC_TEST 1
#include "tachi-snap-pac.c"

#include <ftw.h>
#include <libgen.h>

static int checks, failures;
static const char *current;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(cond)) {                                                                             \
            failures++;                                                                            \
            fprintf(stderr, "FAIL %s (line %d): %s\n", current, __LINE__, #cond);                \
        }                                                                                          \
    } while (0)

#define CHECK_STR(a, b)                                                                            \
    do {                                                                                           \
        const char *a_ = (a), *b_ = (b);                                                           \
        checks++;                                                                                  \
        if (!((a_ == NULL && b_ == NULL) || (a_ && b_ && strcmp(a_, b_) == 0))) {                  \
            failures++;                                                                            \
            fprintf(stderr, "FAIL %s (line %d): %s is \"%s\", wanted \"%s\"\n", current, __LINE__, \
                    #a, a_ ? a_ : "(null)", b_ ? b_ : "(null)");                                   \
        }                                                                                          \
    } while (0)

static char tmpdir[PATH_MAX];

static char *tpath(const char *name)
{
    static char buf[8][PATH_MAX];
    static int n;
    char *b = buf[n++ % 8];
    size_t a = strlen(tmpdir), len = strlen(name);
    if (a + 1 + len >= PATH_MAX) {
        fprintf(stderr, "path too long\n");
        exit(2);
    }
    memcpy(b, tmpdir, a);
    b[a] = '/';
    memcpy(b + a + 1, name, len + 1);
    return b;
}

static void write_str(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        perror(path);
        exit(2);
    }
    fputs(text, f);
    fclose(f);
}

static char *slurp(const char *path)
{
    size_t len;
    char *s = read_file(path, &len);
    return s ? s : xstrdup("(missing)");
}

/* Silences stdout and stderr around noisy calls (help and usage texts). */
static int saved_out = -1, saved_err = -1;
static void quiet(void)
{
    fflush(stdout);
    fflush(stderr);
    saved_out = dup(1), saved_err = dup(2);
    int nul = open("/dev/null", O_WRONLY);
    dup2(nul, 1), dup2(nul, 2);
    close(nul);
}
static void loud(void)
{
    fflush(stdout);
    fflush(stderr);
    dup2(saved_out, 1), dup2(saved_err, 2);
    close(saved_out), close(saved_err);
}

/* ------------------------------------------------------------------------- */

static void test_text_helpers(void)
{
    current = "text helpers";
    char *s = py_strip(" \t\xC2\xA0 a b \xE2\x80\x83\n", 12);
    CHECK_STR(s, "a b");
    free(s);
    s = py_strip("   ", 3);
    CHECK_STR(s, "");
    free(s);

    slist l = {0};
    py_split("  root\thome\xC2\xA0srv  ", &l);
    CHECK(l.n == 3);
    if (l.n == 3) {
        CHECK_STR(l.v[0], "root");
        CHECK_STR(l.v[1], "home");
        CHECK_STR(l.v[2], "srv");
    }
    sl_free(&l);
    py_split("", &l);
    CHECK(l.n == 0);
    sl_free(&l);

    /* Characters, not bytes. */
    s = py_prefix("h\xC3\xA9llo w\xC3\xB6rld", 2);
    CHECK_STR(s, "h\xC3\xA9");
    free(s);
    s = py_prefix("\xF0\x9F\x98\x80\xF0\x9F\x98\x81x", 2);
    CHECK_STR(s, "\xF0\x9F\x98\x80\xF0\x9F\x98\x81");
    free(s);
    s = py_prefix("abc", 72);
    CHECK_STR(s, "abc");
    free(s);
    s = py_prefix("abc", 0);
    CHECK_STR(s, "");
    free(s);
    s = py_prefix("ab\xC3\xA9", -1);
    CHECK_STR(s, "ab");
    free(s);
    s = py_prefix("abc", -5);
    CHECK_STR(s, "");
    free(s);
    /* A broken byte counts as one character. */
    s = py_prefix("\xFF\xFE" "abc", 3);
    CHECK_STR(s, "\xFF\xFE" "a");
    free(s);

    char nl[] = "a\r\nb\rc\n";
    size_t n = universal_newlines(nl, strlen(nl));
    CHECK(n == 6 && strcmp(nl, "a\nb\nc\n") == 0);
    split_lines("a\n\nb", 4, &l);
    CHECK(l.n == 3 && strcmp(l.v[1], "") == 0 && strcmp(l.v[2], "b") == 0);
    sl_free(&l);
    split_lines("a\n", 2, &l);
    CHECK(l.n == 1);
    sl_free(&l);

    CHECK(u8_valid("h\xC3\xA9", 3));
    CHECK(!u8_valid("\xC3", 1));
    CHECK(!u8_valid("\xED\xA0\x80", 3)); /* surrogate */
    CHECK(!u8_valid("\xC0\x80", 2));     /* overlong */
}

/* ------------------------------------------------------------------------- */

static slist pkgs(const char *a, const char *b)
{
    slist l = {0};
    if (a)
        sl_push(&l, a);
    if (b)
        sl_push(&l, b);
    return l;
}

/* Reads ini text into a fresh config with the given pacman command. */
static int load_ini(ini *c, const char *text, const char *cmd, const slist *packages)
{
    ini_init(c, cmd, packages);
    write_str(tpath("t.ini"), text);
    return ini_read(c, tpath("t.ini"));
}

static char *get(const ini *c, const char *sec, const char *key)
{
    char *v = NULL;
    if (ini_get(c, sec, key, &v) < 0)
        return xstrdup("(error)");
    return v;
}

#define CHECK_GET(c, sec, key, want)                                                               \
    do {                                                                                           \
        char *v_ = get(c, sec, key);                                                               \
        CHECK_STR(v_, want);                                                                       \
        free(v_);                                                                                  \
    } while (0)

static void test_ini(void)
{
    ini c;
    slist p = pkgs("linux", "vim");

    current = "ini defaults";
    CHECK(load_ini(&c, "", "pacman -Syu", &p) == 0);
    CHECK_GET(&c, "root", "snapshot", "True");
    CHECK_GET(&c, "home", "snapshot", "False");
    CHECK_GET(&c, "home", "desc_limit", "72");
    CHECK_GET(&c, "root", "cleanup_algorithm", "number");
    CHECK_GET(&c, "root", "pre_description", "pacman -Syu");
    CHECK_GET(&c, "root", "post_description", "linux vim");
    CHECK_GET(&c, "root", "userdata", "[]");
    ini_free(&c);

    current = "ini missing file is ignored";
    ini_init(&c, "x", &p);
    CHECK(ini_read(&c, tpath("does-not-exist.ini")) == 0);
    CHECK(ini_read(&c, tmpdir) == 0); /* a folder: also skipped */
    ini_free(&c);

    current = "ini parsing";
    CHECK(load_ini(&c,
                   "# comment\n"
                   "; other comment\n"
                   "[DEFAULT]\n"
                   "Desc_Limit = 30\n"
                   "\n"
                   "[root]\n"
                   "SNAPSHOT: no\n"
                   "pre_description = a # not a comment\n"
                   "userdata = [\"a=1\",\n"
                   "    \"b=2\"]\n"
                   "  # indented comment, not part of the value\n"
                   "post_description = first\n"
                   "\n"
                   "\tsecond\n"
                   "\n"
                   "\n"
                   "[home] trailing words\n"
                   "snapshot=True\n"
                   "key with spaces = v = w\n",
                   "pacman -S x", &p) == 0);
    CHECK_GET(&c, "root", "snapshot", "no");
    CHECK_GET(&c, "root", "desc_limit", "30");
    CHECK_GET(&c, "srv", "desc_limit", "30");
    CHECK_GET(&c, "root", "pre_description", "a # not a comment");
    CHECK_GET(&c, "root", "userdata", "[\"a=1\",\n\"b=2\"]");
    CHECK_GET(&c, "root", "post_description", "first\n\nsecond");
    CHECK_GET(&c, "home", "snapshot", "True");
    CHECK_GET(&c, "home", "key with spaces", "v = w");
    ini_free(&c);

    current = "ini CRLF";
    CHECK(load_ini(&c, "[root]\r\nsnapshot = off\r\n", "x", &p) == 0);
    CHECK_GET(&c, "root", "snapshot", "off");
    ini_free(&c);

    current = "ini [DEFAULT] twice is fine";
    CHECK(load_ini(&c, "[DEFAULT]\na=1\n[DEFAULT]\nb=2\n", "x", &p) == 0);
    ini_free(&c);

    current = "ini errors";
    CHECK(load_ini(&c, "[root]\n[root]\n", "x", &p) < 0);
    ini_free(&c);
    CHECK(load_ini(&c, "[home]\n[home]\n", "x", &p) < 0);
    ini_free(&c);
    CHECK(load_ini(&c, "[root]\na=1\nA=2\n", "x", &p) < 0);
    ini_free(&c);
    CHECK(load_ini(&c, "[DEFAULT]\na=1\n[DEFAULT]\na=2\n", "x", &p) < 0);
    ini_free(&c);
    CHECK(load_ini(&c, "snapshot = True\n", "x", &p) < 0);
    ini_free(&c);
    CHECK(load_ini(&c, "[root]\njust words\n", "x", &p) < 0);
    ini_free(&c);
    CHECK(load_ini(&c, "[root]\n= value\n", "x", &p) < 0);
    ini_free(&c);
    CHECK(load_ini(&c, "[]\n", "x", &p) < 0);
    ini_free(&c);
    CHECK(load_ini(&c, "\xEF\xBB\xBF[root]\n", "x", &p) < 0); /* BOM: no header */
    ini_free(&c);
    CHECK(load_ini(&c, "[root]\nsnapshot = \xFF\n", "x", &p) < 0);
    ini_free(&c);

    current = "ini interpolation";
    CHECK(load_ini(&c,
                   "[root]\n"
                   "a = 50%% done\n"
                   "b = %(cleanup_algorithm)s-%(a)s\n"
                   "c = %(missing)s\n"
                   "d = 50%\n"
                   "e = %(e)s\n"
                   "f = %(PRE_DESCRIPTION)s!\n"
                   "g = %(x\n",
                   "pacman -Q --print-format %n", &p) == 0);
    CHECK_GET(&c, "root", "a", "50% done");
    CHECK_GET(&c, "root", "b", "number-50% done");
    CHECK_GET(&c, "root", "c", "(error)");
    CHECK_GET(&c, "root", "d", "(error)");
    CHECK_GET(&c, "root", "e", "(error)");
    CHECK_GET(&c, "root", "g", "(error)");
    /* The pacman command is plain text: the original crashed on this '%'. */
    CHECK_GET(&c, "root", "pre_description", "pacman -Q --print-format %n");
    CHECK_GET(&c, "root", "f", "pacman -Q --print-format %n!");
    ini_free(&c);

    current = "getint and getboolean";
    long long v = 0;
    CHECK(py_int("72", &v) == 0 && v == 72);
    CHECK(py_int(" -5 ", &v) == 0 && v == -5);
    CHECK(py_int("+1_000", &v) == 0 && v == 1000);
    CHECK(py_int("007", &v) == 0 && v == 7);
    CHECK(py_int("99999999999999999999999", &v) == 0 && v > 1000000000);
    CHECK(py_int("", &v) < 0);
    CHECK(py_int("1_", &v) < 0);
    CHECK(py_int("_1", &v) < 0);
    CHECK(py_int("1__0", &v) < 0);
    CHECK(py_int("0x10", &v) < 0);
    CHECK(py_int("7.5", &v) < 0);
    bool b = false;
    CHECK(py_bool("Yes", &b) == 0 && b);
    CHECK(py_bool("ON", &b) == 0 && b);
    CHECK(py_bool("1", &b) == 0 && b);
    CHECK(py_bool("True", &b) == 0 && b);
    CHECK(py_bool("off", &b) == 0 && !b);
    CHECK(py_bool("FALSE", &b) == 0 && !b);
    CHECK(py_bool("0", &b) == 0 && !b);
    CHECK(py_bool("No", &b) == 0 && !b);
    CHECK(py_bool("y", &b) < 0);
    CHECK(py_bool("", &b) < 0);
    sl_free(&p);
}

/* ------------------------------------------------------------------------- */

static void test_json(void)
{
    jvalue v;
    current = "json lists";
    CHECK(json_load(" [\"linux\", \"linux-lts\"] ", &v) == 0);
    CHECK(v.kind == J_LIST && v.n == 2 && v.nonstrings == 0);
    CHECK(v.n == 2 && strcmp(v.items[1].s, "linux-lts") == 0);
    jv_free(&v);
    CHECK(json_load("[]", &v) == 0 && v.kind == J_LIST && v.n == 0);
    jv_free(&v);
    CHECK(json_load("\n[\r\n\"a\"\t]\n", &v) == 0 && v.n == 1);
    jv_free(&v);
    CHECK(json_load("[1, -2.5e3, true, null, [\"x\"], {\"k\": \"y\"}, \"z\", NaN, -Infinity]",
                    &v) == 0);
    CHECK(v.kind == J_LIST && v.n == 1 && v.nonstrings == 8);
    CHECK(v.n == 1 && strcmp(v.items[0].s, "z") == 0);
    jv_free(&v);

    current = "json escapes";
    CHECK(json_load("[\"a\\\"b\\\\c\\/d\\n\\t\\u00e9\\ud83d\\ude00\"]", &v) == 0);
    CHECK(v.n == 1 && strcmp(v.items[0].s, "a\"b\\c/d\n\t\xC3\xA9\xF0\x9F\x98\x80") == 0);
    CHECK(v.n == 1 && !v.items[0].unencodable);
    jv_free(&v);
    CHECK(json_load("[\"\\ud800x\"]", &v) == 0 && v.n == 1 && v.items[0].unencodable);
    jv_free(&v);
    CHECK(json_load("[\"\\u0000\"]", &v) == 0 && v.n == 1 && v.items[0].unencodable &&
          v.items[0].len == 1);
    jv_free(&v);
    CHECK(json_load("[\"\\ud83d\\u0041\"]", &v) == 0 && v.n == 1 && v.items[0].len == 4);
    jv_free(&v);

    current = "json other shapes";
    CHECK(json_load("{\"linux\": 1, \"vim\": [2]}", &v) == 0 && v.kind == J_OBJECT && v.n == 2);
    jv_free(&v);
    CHECK(json_load("\"linux\"", &v) == 0 && v.kind == J_STRING && v.n == 1);
    jv_free(&v);
    CHECK(json_load("5", &v) == 0 && v.kind == J_OTHER);
    jv_free(&v);
    CHECK(json_load("null", &v) == 0 && v.kind == J_OTHER);
    jv_free(&v);

    current = "json errors";
    const char *bad[] = {"",           "[",          "[\"a\",]",   "['a']",     "[\"a\" \"b\"]",
                         "[\"a\"] x",  "[\"\t\"]",   "[\"\\x\"]",  "[\"\\u12\"]", "[01]",
                         "[1.]",       "[.5]",       "[-]",        "[1e]",      "{\"a\"}",
                         "{a: 1}",     "{\"a\":1,}", "\xEF\xBB\xBF[]", "[\"a\"",  "tru",
                         "[Infinityx]", "[\"\\ud800\\uzzzz\"]"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        int rc = json_load(bad[i], &v);
        if (rc == 0) {
            fprintf(stderr, "  (json accepted: %s)\n", bad[i]);
            jv_free(&v);
        }
        CHECK(rc < 0);
    }
    CHECK(json_load("[1e5, 0, -0.0, 2E-3]", &v) == 0 && v.nonstrings == 4);
    jv_free(&v);

    current = "json membership";
    CHECK(json_load("[\"pacman -Syu\", 3]", &v) == 0);
    CHECK(json_contains(&v, "pacman -Syu") == 1);
    CHECK(json_contains(&v, "pacman") == 0);
    CHECK(json_contains(&v, "3") == 0);
    jv_free(&v);
    CHECK(json_load("\"linux-lts\"", &v) == 0); /* a string: substring test */
    CHECK(json_contains(&v, "linux") == 1);
    CHECK(json_contains(&v, "") == 1);
    CHECK(json_contains(&v, "vim") == 0);
    jv_free(&v);
    CHECK(json_load("{\"vim\": 0}", &v) == 0);
    CHECK(json_contains(&v, "vim") == 1);
    CHECK(json_contains(&v, "0") == 0);
    jv_free(&v);
    CHECK(json_load("7", &v) == 0);
    CHECK(json_contains(&v, "x") < 0);
    jv_free(&v);
}

/* ------------------------------------------------------------------------- */

static int run_process(const char *text, const char *type, const char *cmd, const slist *p,
                       const char *section, snapdata *d)
{
    ini c;
    int rc = load_ini(&c, text, cmd, p);
    if (rc == 0)
        rc = process_config(&c, section, type, cmd, p, d);
    ini_free(&c);
    return rc;
}

static void test_process(void)
{
    snapdata d;
    slist p = pkgs("linux", "vim");

    current = "process defaults";
    CHECK(run_process("", "pre", "pacman -Syu", &p, "root", &d) == 0);
    CHECK(d.snapshot);
    CHECK_STR(d.description, "pacman -Syu");
    CHECK_STR(d.cleanup_algorithm, "number");
    CHECK_STR(d.userdata, "");
    snapdata_free(&d);
    CHECK(run_process("", "post", "pacman -Syu", &p, "home", &d) == 0);
    CHECK(!d.snapshot);
    CHECK_STR(d.description, "linux vim");
    snapdata_free(&d);

    current = "process important command";
    CHECK(run_process("[root]\nimportant_commands = [\"pacman -Syu\"]\n"
                      "important_packages = not json\n"
                      "userdata = [\"z=1\", \"a=2\", \"z=1\"]\n",
                      "pre", "pacman -Syu", &p, "root", &d) == 0);
    /* important_packages isn't even read once the command matched. */
    CHECK_STR(d.userdata, "a=2,important=yes,z=1");
    snapdata_free(&d);
    CHECK(run_process("[root]\nimportant_commands = [\"pacman -Syu\"]\n"
                      "important_packages = not json\n",
                      "pre", "pacman -S vim", &p, "root", &d) < 0);

    current = "process important package";
    CHECK(run_process("[DEFAULT]\nimportant_packages = [\"linux\", \"linux-lts\"]\n"
                      "snapshot = yes\n",
                      "post", "pacman -S linux", &p, "home", &d) == 0);
    CHECK(d.snapshot);
    CHECK_STR(d.userdata, "important=yes");
    snapdata_free(&d);
    slist none = {0};
    CHECK(run_process("[root]\nimportant_packages = 5\n", "pre", "x", &none, "root", &d) == 0);
    snapdata_free(&d);
    CHECK(run_process("[root]\nimportant_packages = 5\n", "pre", "x", &p, "root", &d) < 0);
    CHECK(run_process("[root]\nimportant_commands = 5\n", "pre", "x", &p, "root", &d) < 0);

    current = "process userdata shapes";
    CHECK(run_process("[root]\nuserdata = \"bab\"\n", "pre", "x", &p, "root", &d) == 0);
    CHECK_STR(d.userdata, "a,b");
    snapdata_free(&d);
    CHECK(run_process("[root]\nuserdata = {\"k=v\": 1}\n", "pre", "x", &p, "root", &d) == 0);
    CHECK_STR(d.userdata, "k=v");
    snapdata_free(&d);
    CHECK(run_process("[root]\nuserdata = [1]\n", "pre", "x", &p, "root", &d) < 0);
    CHECK(run_process("[root]\nuserdata = null\n", "pre", "x", &p, "root", &d) < 0);
    CHECK(run_process("[root]\nuserdata = [\"a\\u0000\"]\n", "pre", "x", &p, "root", &d) == 0);
    CHECK(d.userdata_unencodable);
    snapdata_free(&d);

    current = "process description limit";
    CHECK(run_process("[root]\ndesc_limit = 5\npre_description = h\xC3\xA9llo world\n", "pre",
                      "x", &p, "root", &d) == 0);
    CHECK_STR(d.description, "h\xC3\xA9llo");
    snapdata_free(&d);
    CHECK(run_process("[root]\ndesc_limit = 0\n", "pre", "pacman -Syu", &p, "root", &d) == 0);
    CHECK_STR(d.description, "");
    snapdata_free(&d);
    CHECK(run_process("[root]\ndesc_limit = -4\n", "pre", "pacman -Syu", &p, "root", &d) == 0);
    CHECK_STR(d.description, "pacman ");
    snapdata_free(&d);
    CHECK(run_process("[home]\ndesc_limit = lots\n", "pre", "x", &p, "home", &d) < 0);
    CHECK(run_process("[home]\nsnapshot = maybe\n", "pre", "x", &p, "home", &d) < 0);
    CHECK(run_process("[root]\ncleanup_algorithm = timeline\n", "pre", "x", &p, "root", &d) == 0);
    CHECK_STR(d.cleanup_algorithm, "timeline");
    snapdata_free(&d);
    sl_free(&p);
}

/* ------------------------------------------------------------------------- */

static int configs_of(const char *text, slist *out)
{
    write_str(tpath("snapper.conf"), text);
    *out = (slist){0};
    return get_snapper_configs(tpath("snapper.conf"), out);
}

static void test_snapper_configs(void)
{
    slist l;
    current = "SNAPPER_CONFIGS";
    CHECK(configs_of("# conf\nSNAPPER_CONFIGS=\"root home\"\n", &l) == 0);
    CHECK(l.n == 2 && strcmp(l.v[0], "root") == 0 && strcmp(l.v[1], "home") == 0);
    sl_free(&l);
    CHECK(configs_of("SNAPPER_CONFIGS=root\r\n", &l) == 0);
    CHECK(l.n == 1 && strcmp(l.v[0], "root") == 0);
    sl_free(&l);
    CHECK(configs_of("SNAPPER_CONFIGS=\"\"\n", &l) == 0 && l.n == 0);
    sl_free(&l);
    /* The original's quote trimming, kept as is. */
    CHECK(configs_of("SNAPPER_CONFIGS=\"root\" \n", &l) == 0);
    CHECK(l.n == 1 && strcmp(l.v[0], "root\"") == 0);
    sl_free(&l);
    CHECK(configs_of("SNAPPER_CONFIGS=\"a=b c\"\n", &l) == 0);
    CHECK(l.n == 1 && strcmp(l.v[0], "a") == 0);
    sl_free(&l);
    CHECK(configs_of("SNAPPER_CONFIGS_OLD=\"x\"\nSNAPPER_CONFIGS=\"root\"\n", &l) == 0);
    CHECK(l.n == 1 && strcmp(l.v[0], "x") == 0);
    sl_free(&l);
    CHECK(configs_of(" SNAPPER_CONFIGS=\"x\"\nSNAPPER_CONFIGS=\"y\"\n", &l) == 0);
    CHECK(l.n == 1 && strcmp(l.v[0], "y") == 0);
    sl_free(&l);
    CHECK(configs_of("NOTHING=1\n", &l) < 0);
    sl_free(&l);
    CHECK(configs_of("SNAPPER_CONFIGS\n", &l) < 0);
    sl_free(&l);
    l = (slist){0};
    CHECK(get_snapper_configs(tpath("no-such-conf"), &l) < 0);
}

/* ------------------------------------------------------------------------- */

static void test_prefile(void)
{
    char *num;
    current = "prefile path";
    char *p = prefile_path("/tmp", "root");
    CHECK_STR(p, "/tmp/snap-pac-pre_root");
    free(p);
    p = prefile_path("/", "root");
    CHECK_STR(p, "/snap-pac-pre_root");
    free(p);
    p = prefile_path("/tmp", "a//./b/");
    CHECK_STR(p, "/tmp/snap-pac-pre_a/b");
    free(p);

    current = "prefile round trip";
    const char *f = tpath("snap-pac-pre_root");
    CHECK(prefile_write(f, "42") == 0);
    char *content = slurp(f);
    CHECK_STR(content, "42");
    free(content);
    struct stat st;
    CHECK(stat(f, &st) == 0 && (st.st_mode & 0777) == (0666 & ~(unsigned)umask(022)));
    CHECK(prefile_write(f, "43") == 0); /* replaces an old one */
    CHECK(prefile_read(f, &num) == 0);
    CHECK_STR(num, "43");
    free(num);
    CHECK(access(f, F_OK) < 0); /* read removes it */
    CHECK(prefile_read(f, &num) == 0 && num == NULL);

    write_str(f, "7\r\n\n");
    CHECK(prefile_read(f, &num) == 0);
    CHECK_STR(num, "7");
    free(num);

    current = "prefile symlinks";
    const char *target = tpath("precious");
    write_str(target, "keep me");
    CHECK(symlink(target, f) == 0);
    quiet();
    int rc = prefile_read(f, &num);
    loud();
    CHECK(rc == 0 && num == NULL);
    struct stat lst;
    CHECK(lstat(f, &lst) < 0); /* the planted link is gone */
    CHECK(symlink(target, f) == 0);
    CHECK(prefile_write(f, "99") == 0);
    content = slurp(target);
    CHECK_STR(content, "keep me");
    free(content);
    CHECK(lstat(f, &lst) == 0 && S_ISREG(lst.st_mode));
    unlink(f);

    current = "prefile folder";
    CHECK(mkdir(f, 0700) == 0);
    CHECK(prefile_read(f, &num) < 0);
    CHECK(prefile_write(f, "1") < 0);
    rmdir(f);
}

/* ------------------------------------------------------------------------- */

static bool argv_is(const slist *a, const char *const want[])
{
    size_t n = 0;
    while (want[n])
        n++;
    if (a->n != n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (strcmp(a->v[i], want[i]) != 0)
            return false;
    return a->v[n] == NULL;
}

static void test_argv(void)
{
    slist a = {0};
    current = "snapper arguments: pre";
    build_snapper_argv(&a, "root", "pre", "number", "pacman -Syu", false, NULL, "");
    CHECK(argv_is(&a, (const char *const[]){"snapper", "--config", "root", "create",
                                            "--cleanup-algorithm", "number", "--print-number",
                                            "--description", "pacman -Syu", "--type", "pre",
                                            NULL}));
    sl_free(&a);

    current = "snapper arguments: post";
    build_snapper_argv(&a, "home", "post", "timeline", "linux vim", true, "41",
                       "important=yes,k=v");
    CHECK(argv_is(&a, (const char *const[]){"snapper", "--no-dbus", "--config", "home",
                                            "create", "--cleanup-algorithm", "timeline",
                                            "--print-number", "--description", "linux vim",
                                            "--userdata", "important=yes,k=v", "--pre-number",
                                            "41", "--type", "post", NULL}));
    sl_free(&a);

    current = "snapper arguments: post without pre is single";
    build_snapper_argv(&a, "root", "post", "number", "", false, NULL, "");
    CHECK(argv_is(&a, (const char *const[]){"snapper", "--config", "root", "create",
                                            "--cleanup-algorithm", "number", "--print-number",
                                            "--type", "single", NULL}));
    sl_free(&a);

    current = "snapper arguments: odd characters stay whole";
    build_snapper_argv(&a, "root", "pre", "number", "it's \"$HOME\" `id` \\ ;", false, NULL, "");
    CHECK(a.n == 11 && strcmp(a.v[8], "it's \"$HOME\" `id` \\ ;") == 0);
    sl_free(&a);
    build_snapper_argv(&a, "root", "post", "number", "x", false, "", "");
    CHECK(a.n == 13 && strcmp(a.v[9], "--pre-number") == 0 && strcmp(a.v[10], "") == 0);
    sl_free(&a);

    current = "running a command";
    char *out;
    CHECK(run_capture((char *[]){"printf", "42\\r\\n\\n", NULL}, &out) == 0);
    CHECK_STR(out, "42");
    free(out);
    CHECK(run_capture((char *[]){"false", NULL}, &out) < 0);
    CHECK_STR(out, "");
    free(out);
    CHECK(run_capture((char *[]){"tachi-snap-pac-no-such-program", NULL}, &out) < 0);
    free(out);
}

/* ------------------------------------------------------------------------- */

static int args_of(args *a, bool *done, const char *const in[])
{
    char *argv[16] = {"snap-pac"};
    int argc = 1;
    for (; in[argc - 1]; argc++)
        argv[argc] = (char *)in[argc - 1];
    quiet();
    int rc = parse_args(argc, argv, a, done);
    loud();
    return rc;
}

#define ARGS(...) args_of(&a, &done, (const char *const[]){__VA_ARGS__, NULL})

static void test_args(void)
{
    args a;
    bool done;
    current = "command line";
    CHECK(ARGS("pre") == 0 && !done && strcmp(a.type, "pre") == 0);
    CHECK_STR(a.ini, "/etc/snap-pac.ini");
    CHECK_STR(a.conf, "/etc/conf.d/snapper");
    CHECK(ARGS("--ini", "/x.ini", "post", "--conf=/c") == 0 && !done);
    CHECK_STR(a.type, "post");
    CHECK_STR(a.ini, "/x.ini");
    CHECK_STR(a.conf, "/c");
    CHECK(ARGS("--i=a", "--co", "b", "pre") == 0 && !done);
    CHECK_STR(a.ini, "a");
    CHECK_STR(a.conf, "b");
    CHECK(ARGS("--", "post") == 0 && !done && strcmp(a.type, "post") == 0);
    CHECK(ARGS("--ini=", "pre") == 0 && !done && strcmp(a.ini, "") == 0);
    CHECK(ARGS("--ini", "-1", "pre") == 0 && !done && strcmp(a.ini, "-1") == 0);
    CHECK(ARGS("--ini", "-x y", "pre") == 0 && !done && strcmp(a.ini, "-x y") == 0);
    CHECK(ARGS("--conf", "-.5", "pre") == 0 && !done && strcmp(a.conf, "-.5") == 0);
    CHECK(ARGS("--ini", "-1x", "pre") == 2 && done);
    CHECK(ARGS("-5") == 2 && done); /* a value, so an invalid choice */

    CHECK(ARGS("-h") == 0 && done);
    CHECK(ARGS("pre", "--help") == 0 && done);
    CHECK(ARGS("--he") == 0 && done);
    CHECK(ARGS("-hx") == 0 && done);

    CHECK(args_of(&a, &done, (const char *const[]){NULL}) == 2 && done);
    CHECK(ARGS("foo") == 2 && done);
    CHECK(ARGS("PRE") == 2 && done);
    CHECK(ARGS("--ini") == 2 && done);
    CHECK(ARGS("pre", "--ini") == 2 && done);
    CHECK(ARGS("--ini", "--conf", "x", "pre") == 2 && done);
    CHECK(ARGS("pre", "extra") == 2 && done);
    CHECK(ARGS("pre", "post") == 2 && done);
    CHECK(ARGS("--bogus", "pre") == 2 && done);
    CHECK(ARGS("-x", "pre") == 2 && done);
    CHECK(ARGS("--help=x", "pre") == 2 && done);
    CHECK(ARGS("--", "pre", "--conf", "x") == 2 && done);
    CHECK(ARGS("--ini", "a") == 2 && done);
}

/* ------------------------------------------------------------------------- */

static void test_environment(void)
{
    current = "SNAP_PAC_SKIP";
    const char *yes[] = {"y", "Y", "yes", "YES", "true", "True", "1"};
    const char *no[] = {"", "n", "no", "0", "false", "2", "yes please", " y"};
    for (size_t i = 0; i < sizeof yes / sizeof *yes; i++) {
        setenv("SNAP_PAC_SKIP", yes[i], 1);
        CHECK(check_skip());
    }
    for (size_t i = 0; i < sizeof no / sizeof *no; i++) {
        setenv("SNAP_PAC_SKIP", no[i], 1);
        CHECK(!check_skip());
    }
    unsetenv("SNAP_PAC_SKIP");
    CHECK(!check_skip());

    current = "temporary folder";
    char *old = getenv("TMPDIR") ? xstrdup(getenv("TMPDIR")) : NULL;
    setenv("TMPDIR", tmpdir, 1);
    char *d = python_tempdir();
    CHECK_STR(d, tmpdir);
    free(d);
    setenv("TMPDIR", tpath("no/such/folder"), 1);
    unsetenv("TEMP");
    unsetenv("TMP");
    d = python_tempdir();
    CHECK(d && strcmp(d, tmpdir) != 0); /* falls back to /tmp and so on */
    free(d);
    char cwd[PATH_MAX];
    CHECK(getcwd(cwd, sizeof cwd) != NULL);
    CHECK(chdir(tmpdir) == 0);
    mkdir("rel", 0700);
    setenv("TMPDIR", "./rel/../rel/", 1);
    d = python_tempdir();
    CHECK_STR(d, tpath("rel"));
    free(d);
    CHECK(chdir(cwd) == 0);
    if (old)
        setenv("TMPDIR", old, 1);
    else
        unsetenv("TMPDIR");
    free(old);

    char *a = py_abspath("//x/./y/../z/");
    CHECK_STR(a, "//x/z");
    free(a);
    a = py_abspath("///x/..");
    CHECK_STR(a, "/");
    free(a);

    current = "pacman command line";
    char *s = ps_escape("pacman\0-S\0x\ty\0\xC3\xA9\x01\x7F\xFF\0", 20);
    CHECK_STR(s, "pacman -S x?y \xC3\xA9??? ");
    free(s);
    const char *saved = proc_dir;
    proc_dir = tmpdir;
    mkdir(tpath("4242"), 0700);
    FILE *f = fopen(tpath("4242/cmdline"), "w");
    fwrite("pacman\0-Syu\0--noconfirm\0\0", 1, 25, f);
    fclose(f);
    s = parent_cmdline(4242);
    CHECK_STR(s, "pacman -Syu --noconfirm");
    free(s);
    write_str(tpath("4242/cmdline"), "");
    write_str(tpath("4242/stat"), "4242 (kworker/0:1) I 2 0 0\n");
    s = parent_cmdline(4242);
    CHECK_STR(s, "[kworker/0:1]");
    free(s);
    s = parent_cmdline(4243);
    CHECK_STR(s, "");
    free(s);
    s = parent_cmdline(0);
    CHECK_STR(s, "");
    free(s);
    proc_dir = saved;

    current = "stdin package list";
    int fds[2];
    CHECK(pipe(fds) == 0);
    CHECK(write(fds[1], "linux\r\nvim\n\nzsh", 15) == 15);
    close(fds[1]);
    slist l = {0};
    read_packages(fds[0], &l);
    close(fds[0]);
    CHECK(l.n == 4 && strcmp(l.v[0], "linux\r") == 0 && strcmp(l.v[1], "vim") == 0 &&
          strcmp(l.v[2], "") == 0 && strcmp(l.v[3], "zsh") == 0);
    sl_free(&l);

    current = "chroot check";
    bool chroot = true;
    const char *saved_root = proc1_root;
    proc1_root = "/";
    CHECK(detect_chroot(&chroot) == 0 && !chroot);
    proc1_root = "/proc";
    CHECK(detect_chroot(&chroot) == 0 && chroot);
    proc1_root = tpath("no-such");
    CHECK(detect_chroot(&chroot) < 0);
    proc1_root = saved_root;
}

/* ------------------------------------------------------------------------- */
/* The whole hook, with this program standing in for snapper                 */

/* Run as "snapper": write the arguments down and print a number. */
static int fake_snapper(int argc, char **argv)
{
    const char *log = getenv("FAKE_SNAPPER_LOG");
    if (!log)
        return 3;
    FILE *f = fopen(log, "a");
    if (!f)
        return 3;
    fprintf(f, "CALL");
    for (int i = 1; i < argc; i++)
        fprintf(f, " <%s>", argv[i]);
    fprintf(f, "\n");
    fclose(f);
    if (getenv("FAKE_SNAPPER_FAIL")) {
        fputs("fake snapper failing\n", stderr);
        return 1;
    }
    printf("%s\n", getenv("FAKE_SNAPPER_NUM") ? getenv("FAKE_SNAPPER_NUM") : "7");
    return 0;
}

/* Runs the hook in a child with the given stdin, and returns its exit
 * status; its stderr ends up in hook.err. */
static int run_hook(const char *const argv_in[], const char *stdin_text)
{
    /* Copied first: tpath() reuses its buffers. */
    char *argv[16] = {"snap-pac"};
    int argc = 1;
    for (; argv_in[argc - 1]; argc++)
        argv[argc] = xstrdup(argv_in[argc - 1]);
    write_str(tpath("hook.in"), stdin_text);
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        int in = open(tpath("hook.in"), O_RDONLY);
        int err = open(tpath("hook.err"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int out = open(tpath("hook.out"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        dup2(in, 0), dup2(out, 1), dup2(err, 2);
        _exit(snap_pac_main(argc, argv));
    }
    for (int i = 1; i < argc; i++)
        free(argv[i]);
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

#define HOOK(stdin_text, ...) run_hook((const char *const[]){__VA_ARGS__, NULL}, stdin_text)

static void check_file(const char *name, const char *want)
{
    char *got = slurp(tpath(name));
    CHECK_STR(got, want);
    free(got);
}

static void test_whole_hook(void)
{
    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n <= 0) {
        fprintf(stderr, "FAIL whole hook: can't find /proc/self/exe\n");
        failures++;
        return;
    }
    self[n] = '\0';
    mkdir(tpath("bin"), 0700);
    mkdir(tpath("tmp"), 0700);
    unlink(tpath("bin/snapper"));
    CHECK(symlink(self, tpath("bin/snapper")) == 0);
    char path[PATH_MAX * 2];
    snprintf(path, sizeof path, "%s:%s", tpath("bin"), getenv("PATH") ? getenv("PATH") : "/usr/bin");
    setenv("PATH", path, 1);
    setenv("TMPDIR", tpath("tmp"), 1);
    setenv("FAKE_SNAPPER_LOG", tpath("snapper.log"), 1);
    unsetenv("SNAP_PAC_SKIP");
    unsetenv("FAKE_SNAPPER_FAIL");
    proc1_root = "/"; /* not in a chroot */
    proc_dir = tmpdir;
    char pdir[64];
    snprintf(pdir, sizeof pdir, "%d", (int)getpid());
    mkdir(tpath(pdir), 0700);
    char cmdfile[PATH_MAX];
    snprintf(cmdfile, sizeof cmdfile, "%s/cmdline", tpath(pdir));
    FILE *f = fopen(cmdfile, "w");
    fwrite("pacman\0-Syu\0", 1, 12, f);
    fclose(f);
    write_str(tpath("snapper.conf"), "SNAPPER_CONFIGS=\"root home\"\n");
    write_str(tpath("e2e.ini"), "[root]\nimportant_commands = [\"pacman -Syu\"]\n"
                                "[home]\nsnapshot = yes\ndesc_limit = 5\n");
    char *conf = xstrdup(tpath("snapper.conf")), *inifile = xstrdup(tpath("e2e.ini"));
    char *pre_root = xstrdup(tpath("tmp/snap-pac-pre_root"));

    current = "whole hook: pre";
    unlink(tpath("snapper.log"));
    setenv("FAKE_SNAPPER_NUM", "41", 1);
    CHECK(HOOK("linux\nvim\n", "pre", "--ini", inifile, "--conf", conf) == 0);
    check_file("snapper.log",
               "CALL <--config> <root> <create> <--cleanup-algorithm> <number> <--print-number> "
               "<--description> <pacman -Syu> <--userdata> <important=yes> <--type> <pre>\n"
               "CALL <--config> <home> <create> <--cleanup-algorithm> <number> <--print-number> "
               "<--description> <pacma> <--type> <pre>\n");
    check_file("hook.err", "==> root: 41\n==> home: 41\n");
    check_file("hook.out", "");
    check_file("tmp/snap-pac-pre_root", "41");
    check_file("tmp/snap-pac-pre_home", "41");

    current = "whole hook: post";
    unlink(tpath("snapper.log"));
    setenv("FAKE_SNAPPER_NUM", "42", 1);
    CHECK(HOOK("linux\nvim\n", "post", "--ini", inifile, "--conf", conf) == 0);
    check_file("snapper.log",
               "CALL <--config> <root> <create> <--cleanup-algorithm> <number> <--print-number> "
               "<--description> <linux vim> <--userdata> <important=yes> <--pre-number> <41> "
               "<--type> <post>\n"
               "CALL <--config> <home> <create> <--cleanup-algorithm> <number> <--print-number> "
               "<--description> <linux> <--pre-number> <41> <--type> <post>\n");
    check_file("hook.err", "==> root: 42\n==> home: 42\n");
    CHECK(access(pre_root, F_OK) < 0);

    current = "whole hook: post without pre";
    unlink(tpath("snapper.log"));
    CHECK(HOOK("vim\n", "post", "--ini", tpath("none.ini"), "--conf", conf) == 0);
    check_file("snapper.log",
               "CALL <--config> <root> <create> <--cleanup-algorithm> <number> <--print-number> "
               "<--description> <vim> <--type> <single>\n");

    current = "whole hook: chroot and odd characters";
    unlink(tpath("snapper.log"));
    proc1_root = "/proc";
    f = fopen(cmdfile, "w");
    fwrite("pacman\0-S\0it's\0\"$(id)\"\0", 1, 23, f);
    fclose(f);
    CHECK(HOOK("", "pre", "--ini", tpath("none.ini"), "--conf", conf) == 0);
    check_file("snapper.log",
               "CALL <--no-dbus> <--config> <root> <create> <--cleanup-algorithm> <number> "
               "<--print-number> <--description> <pacman -S it's \"$(id)\"> <--type> <pre>\n");
    proc1_root = "/";
    unlink(pre_root);

    current = "whole hook: snapper fails";
    unlink(tpath("snapper.log"));
    write_str(pre_root, "stale");
    setenv("FAKE_SNAPPER_FAIL", "1", 1);
    CHECK(HOOK("vim\n", "pre", "--ini", tpath("none.ini"), "--conf", conf) == 0);
    unsetenv("FAKE_SNAPPER_FAIL");
    char *err = slurp(tpath("hook.err"));
    CHECK(strncmp(err, "fake snapper failing\n==> root: \n" PROG ": snapper failed for root",
                  60) == 0);
    free(err);
    CHECK(access(pre_root, F_OK) < 0); /* no number kept, old one gone */

    current = "whole hook: skipped";
    unlink(tpath("snapper.log"));
    setenv("SNAP_PAC_SKIP", "Yes", 1);
    CHECK(HOOK("vim\n", "pre", "--ini", tpath("none.ini"), "--conf", conf) == 0);
    unsetenv("SNAP_PAC_SKIP");
    check_file("hook.err", "snapper snapshots skipped\n");
    check_file("snapper.log", "(missing)");

    current = "whole hook: bad ini stops before snapper";
    write_str(tpath("bad.ini"), "[root]\nsnapshot = sometimes\n");
    CHECK(HOOK("vim\n", "pre", "--ini", tpath("bad.ini"), "--conf", conf) == 1);
    check_file("snapper.log", "(missing)");
    CHECK(HOOK("vim\n", "pre", "--ini", tpath("none.ini"), "--conf", tpath("no-conf")) == 1);
    check_file("snapper.log", "(missing)");

    current = "whole hook: bad command line";
    CHECK(HOOK("", "sideways") == 2);
    check_file("snapper.log", "(missing)");
    free(conf), free(inifile), free(pre_root);
}

/* ------------------------------------------------------------------------- */

static int rm_entry(const char *p, const struct stat *s, int flag, struct FTW *ftw)
{
    (void)s, (void)flag, (void)ftw;
    return remove(p);
}

int main(int argc, char **argv)
{
    if (strcmp(basename(argv[0]), "snapper") == 0)
        return fake_snapper(argc, argv);

    snprintf(tmpdir, sizeof tmpdir, "%s/tachi-snap-pac-test.XXXXXX",
             getenv("TMPDIR") && *getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    char real[PATH_MAX];
    if (!mkdtemp(tmpdir) || !realpath(tmpdir, real)) {
        perror("mkdtemp");
        return 2;
    }
    snprintf(tmpdir, sizeof tmpdir, "%s", real); /* tidy, so paths compare */
    umask(022);

    test_text_helpers();
    test_ini();
    test_json();
    test_process();
    test_snapper_configs();
    test_prefile();
    test_argv();
    test_args();
    test_environment();
    test_whole_hook();

    nftw(tmpdir, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
