#include <libxml/parser.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "feed.h"
#include "text.h"
#include "util.h"

static int checks, failures;

static void check(int line, const char *what, bool ok)
{
    checks++;
    if (!ok) {
        failures++;
        printf("test_unit.c:%d: FAILED %s\n", line, what);
    }
}

static void check_string(int line, const char *what, const char *got, const char *want)
{
    bool same = got && want ? !strcmp(got, want) : got == want;
    check(line, what, same);
    if (!same)
        printf("    got:  %s\n    want: %s\n", got ? got : "(null)", want ? want : "(null)");
}

#define CHECK(cond) check(__LINE__, #cond, cond)
#define CHECK_STR(got, want) check_string(__LINE__, #got, got, want)
#define CHECK_TAKE(expr, want)                      \
    do {                                            \
        char *taken = (expr);                       \
        check_string(__LINE__, #expr, taken, want); \
        free(taken);                                \
    } while (0)

static char *truncated(const char *s, size_t max)
{
    char *copy = xstrdup(s);
    truncate_text(&copy, max);
    return copy;
}

static void test_text(void)
{
    CHECK_TAKE(html_to_text(NULL), "");
    CHECK_TAKE(html_to_text("  "), "");
    CHECK_TAKE(html_to_text("  plain \n\t text "), "plain text");
    CHECK_TAKE(html_to_text("<p>One</p><p>Two<br>Three</p>"), "One Two Three");
    CHECK_TAKE(html_to_text("wo<b>r</b>d"), "word");
    CHECK_TAKE(html_to_text("&lt;tag&gt; &amp; caff&egrave; &#8364;"),
               "<tag> & caff\xC3\xA8 \xE2\x82\xAC");
    CHECK_TAKE(html_to_text("a&nbsp;&nbsp;b"), "a b");
    CHECK_TAKE(html_to_text("x<script>alert(1)</script><style>p{}</style>y"), "xy");
    CHECK_TAKE(html_to_text("<img src='a.png'>"), "");
    CHECK_TAKE(html_to_text("AT&T"), "AT&T");

    CHECK_TAKE(truncated("short", 5), "short");
    CHECK_TAKE(truncated("one two three", 9), "one two\xE2\x80\xA6");
    CHECK_TAKE(truncated("one two three", 8), "one two\xE2\x80\xA6");
    CHECK_TAKE(truncated("abcdefghij", 5), "abcd\xE2\x80\xA6");
    CHECK_TAKE(truncated("\xC3\xA8\xC3\xA8\xC3\xA8\xC3\xA8", 3), "\xC3\xA8\xC3\xA8\xE2\x80\xA6");
    CHECK_TAKE(truncated("\xC3\xA8\xC3\xA8\xC3\xA8", 3), "\xC3\xA8\xC3\xA8\xC3\xA8");
    CHECK_TAKE(truncated("abc", 1), "\xE2\x80\xA6");
}

static void test_template(void)
{
    char unknown[8];
    CHECK(template_check("<b>{title}</b> {link} { x } {} {", unknown, sizeof unknown));
    CHECK(!template_check("{title} {titel}", unknown, sizeof unknown));
    CHECK_STR(unknown, "titel");
    CHECK(!template_check("{averylongname}", unknown, sizeof unknown));
    CHECK_STR(unknown, "averylo");

    CHECK_TAKE(template_unescape("a\\nb\\\\n\\x\\"), "a\nb\\n\\x\\");

    template_vars vars = {.title = "a<b & \"c\"", .link = "https://e.com/?a=1&b=2"};
    CHECK_TAKE(template_render("<b>{title}</b>\n<a href=\"{link}\">x</a>", &vars),
               "<b>a&lt;b &amp; &quot;c&quot;</b>\n<a href=\"https://e.com/?a=1&amp;b=2\">x</a>");
    vars.title = "{link}"; /* values are not expanded again */
    CHECK_TAKE(template_render("{title}", &vars), "{link}");
    CHECK_TAKE(template_render("T\n\n{description}\n\nL", &vars), "T\n\nL");
}

static bool parse_file(const char *path, feed *f)
{
    strbuf data = {0};
    char chunk[4096];
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        exit(1);
    }
    for (size_t n; (n = fread(chunk, 1, sizeof chunk, file)) > 0;)
        sb_append(&data, chunk, n);
    fclose(file);
    bool ok = feed_parse(data.data, data.len, "https://example.com/rss", f);
    sb_free(&data);
    return ok;
}

static bool parse_string(const char *s, feed *f)
{
    return feed_parse(s, strlen(s), "https://example.com/rss", f);
}

static void test_feeds(void)
{
    feed f;
    CHECK(parse_file("tests/fixtures/rss2.xml", &f));
    CHECK_STR(f.title, "Ultime & notizie");
    CHECK(f.count == 4);
    if (f.count == 4) {
        CHECK_STR(f.items[0].id, "id-3");
        CHECK_STR(f.items[0].link, "https://example.com/3?a=1&b=2");
        CHECK_STR(f.items[0].author, "Ada");
        CHECK_STR(f.items[0].date, "Fri, 25 Dec 2026 10:00:00 +0000");
        CHECK_TAKE(html_to_text(f.items[0].title), "Caff\xC3\xA8 & latte");
        CHECK_TAKE(html_to_text(f.items[0].description), "First Second part");
        CHECK_STR(f.items[1].link, "https://example.com/2");
        CHECK_STR(f.items[2].link, "https://example.com/news/1");
        CHECK_STR(f.items[2].id, "https://example.com/news/1");
        CHECK_STR(f.items[2].description, "Body");
        CHECK_STR(f.items[3].link, NULL);
    }
    feed_free(&f);

    CHECK(parse_file("tests/fixtures/atom.xml", &f));
    CHECK(f.count == 2);
    if (f.count == 2) {
        CHECK_STR(f.items[0].id, "urn:1");
        CHECK_STR(f.items[0].link, "https://example.org/blog/post-1");
        CHECK_STR(f.items[0].author, "Bob");
        CHECK_STR(f.items[0].date, "2026-12-25T10:00:00Z");
        CHECK_TAKE(html_to_text(f.items[0].title), "Use <b> wisely");
        CHECK_TAKE(html_to_text(f.items[0].description), "Bold text");
        CHECK_TAKE(html_to_text(f.items[1].title), "An xhtml title");
    }
    feed_free(&f);

    CHECK(parse_file("tests/fixtures/rss1.xml", &f));
    CHECK_STR(f.title, "RDF feed");
    CHECK(f.count == 1);
    if (f.count == 1)
        CHECK_STR(f.items[0].title, "Perch\xC3\xA9");
    feed_free(&f);
}

static void test_bad_feeds(void)
{
    feed f;
    /* Repairable mistakes. */
    CHECK(parse_string("<rss><channel><item><title>A &amp; B&nbsp;C & D\x01</title>"
                       "<link>http://e.com/?a=1&b=2</link>"
                       "<description><![CDATA[x & y]]></description></item></channel></rss>",
                       &f));
    CHECK(f.count == 1);
    if (f.count == 1) {
        CHECK_TAKE(html_to_text(f.items[0].title), "A & B C & D");
        CHECK_STR(f.items[0].link, "http://e.com/?a=1&b=2");
        CHECK_STR(f.items[0].description, "x & y");
    }
    feed_free(&f);

    CHECK(parse_string("<rss><channel></channel></rss>", &f));
    CHECK(f.count == 0);
    feed_free(&f);

    printf("(the errors below are expected)\n");
    fflush(stdout);
    /* Truncated: nothing may be accepted, or items would be lost. */
    CHECK(!parse_string("<rss><channel><item><title>A</title></item><item><tit", &f));
    feed_free(&f);
    CHECK(!parse_string("<html><body>Error</body></html>", &f));
    feed_free(&f);
    CHECK(!parse_string("  ", &f));
    feed_free(&f);

    /* Entities are never expanded, and unsafe links are dropped. */
    CHECK(parse_string(
        "<!DOCTYPE rss [<!ENTITY a \"boom\"><!ENTITY x SYSTEM \"file:///etc/passwd\">]>"
        "<rss><channel><item><title>T&a;&x;</title><link>javascript:alert(1)</link>"
        "</item></channel></rss>",
        &f));
    CHECK(f.count == 1);
    if (f.count == 1) {
        CHECK_STR(f.items[0].title, "T");
        CHECK_STR(f.items[0].link, NULL);
    }
    feed_free(&f);
}

static bool loads(const char *name, const char *value)
{
    static const char *const names[] = {"TELEGRAM_BOT_TOKEN",
                                        "TELEGRAM_CHAT_ID",
                                        "FEED_URL",
                                        "DATABASE_URL",
                                        "MESSAGE_TEMPLATE",
                                        "POLL_INTERVAL",
                                        "DISABLE_PREVIEW",
                                        "TELEGRAM_API_URL",
                                        "TELEGRAM_THREAD_ID",
                                        "INITIAL_POSTS",
                                        "DESCRIPTION_MAX_LENGTH",
                                        "RETENTION_DAYS",
                                        "DISABLE_NOTIFICATION",
                                        "PGHOST",
                                        "PGSERVICE"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        unsetenv(names[i]);
    setenv("TELEGRAM_BOT_TOKEN", "123:abc_DEF-4", 1);
    setenv("TELEGRAM_CHAT_ID", "-100123", 1);
    setenv("FEED_URL", "https://example.com/rss", 1);
    setenv("DATABASE_URL", "postgresql://u:p@h/d", 1);
    if (name)
        setenv(name, value, 1);
    config cfg;
    bool ok = config_load(&cfg);
    config_free(&cfg);
    return ok;
}

static void test_config(void)
{
    CHECK(loads(NULL, NULL));
    CHECK(loads("TELEGRAM_CHAT_ID", "@my_channel"));
    CHECK(loads("POLL_INTERVAL", "")); /* empty means default */
    CHECK(loads("DISABLE_PREVIEW", "True"));
    CHECK(!loads("TELEGRAM_BOT_TOKEN", ""));
    CHECK(!loads("TELEGRAM_BOT_TOKEN", "123:a/../b"));
    CHECK(!loads("TELEGRAM_CHAT_ID", "@"));
    CHECK(!loads("TELEGRAM_CHAT_ID", "my_channel"));
    CHECK(!loads("FEED_URL", "file:///etc/passwd"));
    CHECK(!loads("DATABASE_URL", ""));
    CHECK(!loads("DATABASE_URL", "postgres//u:secret@h/d"));
    CHECK(!loads("POLL_INTERVAL", "5m"));
    CHECK(!loads("POLL_INTERVAL", "0"));
    CHECK(!loads("DISABLE_PREVIEW", "maybe"));
    CHECK(!loads("MESSAGE_TEMPLATE", "{titel}"));
}

int main(void)
{
    test_text();
    test_template();
    test_feeds();
    test_bad_feeds();
    test_config();
    xmlCleanupParser();
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
