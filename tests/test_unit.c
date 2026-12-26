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
    CHECK_TAKE(html_to_text("I <3 you all"), "I <3 you all");
    CHECK_TAKE(html_to_text("<b>x</b> <= y and z <"), "x <= y and z <");
    CHECK_TAKE(html_to_text("a<!-- 1 < 2 -->b"), "ab");

    CHECK_TAKE(truncated("short", 5), "short");
    CHECK_TAKE(truncated("one two three", 9), "one two\xE2\x80\xA6");
    CHECK_TAKE(truncated("one two three", 8), "one two\xE2\x80\xA6");
    CHECK_TAKE(truncated("abcdefghij", 5), "abcd\xE2\x80\xA6");
    CHECK_TAKE(truncated("\xC3\xA8\xC3\xA8\xC3\xA8\xC3\xA8", 3), "\xC3\xA8\xC3\xA8\xE2\x80\xA6");
    CHECK_TAKE(truncated("\xC3\xA8\xC3\xA8\xC3\xA8", 3), "\xC3\xA8\xC3\xA8\xC3\xA8");
    CHECK_TAKE(truncated("abc", 1), "\xE2\x80\xA6");

    CHECK(message_length("") == 0);
    CHECK(message_length("<b>a&amp;b</b>\n<a href=\"https://e.com\">c</a>") == 5);
    CHECK(message_length("\xC3\xA8\xE2\x82\xAC\xF0\x9F\x98\x80") == 4);
    CHECK(message_length("a & b; <") == 7);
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

/* Checks the only item of a feed, or that the feed is refused if title is NULL. */
static void check_item(int line, const char *xml, const char *base, const char *title,
                       const char *link)
{
    feed f;
    bool ok = feed_parse(xml, strlen(xml), base, &f);
    check(line, "feed_parse", ok == (title != NULL));
    if (ok && title) {
        check(line, "one item", f.count == 1);
        if (f.count == 1) {
            char *text = html_to_text(f.items[0].title);
            check_string(line, "title", text, title);
            check_string(line, "link", f.items[0].link, link);
            free(text);
        }
    }
    feed_free(&f);
}

#define RSS(content) "<rss><channel><item>" content "</item></channel></rss>"
#define CHECK_TITLE(xml, title) check_item(__LINE__, xml, "https://e.com/rss", title, NULL)
#define CHECK_LINK(base, link, want) \
    check_item(__LINE__, RSS("<title>T</title><link>" link "</link>"), base, "T", want)

static void test_links(void)
{
    CHECK_LINK("https://user:p@ss@e.com/a/rss?key=SECRET#x", "/news/1", "https://e.com/news/1");
    CHECK_LINK("https://e.com/a/rss?key=SECRET", "#top", "https://e.com/a/rss#top");
    CHECK_LINK("https://e.com?user=a@b", "post", "https://e.com/post");
    CHECK_LINK("https://e.com/a/rss", "?p=1&amp;q=%20", "https://e.com/a/rss?p=1&q=%20");
    CHECK_LINK("https://e.com/rss", "/perch\xC3\xA9 no", "https://e.com/perch%C3%A9%20no");
    CHECK_LINK("https://e.com/\xC3\xA9/rss", "post", "https://e.com/%C3%A9/post");
    CHECK_LINK("https://e.com/rss", "https://x.com/\xC3\xA9", "https://x.com/\xC3\xA9");
    CHECK_LINK("https://e.com/rss", "javascript:alert(1)", NULL);
}

static void test_repairs(void)
{
    CHECK_TITLE("<?xml version='1.0' encoding='UTF-8'?>" RSS("<title>caff\xE8 \xC3\xA8 x</title>"),
                "caff\xC3\xA8 \xC3\xA8 x");
    CHECK_TITLE(RSS("<title><![CDATA[caff\xE8 \x92]]></title>"), "caff\xC3\xA8 \xEF\xBF\xBD");
    CHECK_TITLE("<?xml version='1.0' encoding='ISO-8859-1'?>" RSS("<title>caff\xE8</title>"),
                "caff\xC3\xA8");
    /* Its bytes must survive the repair of something else. */
    CHECK_TITLE("<?xml version='1.0' encoding='ISO-8859-1'?>" RSS("<title>caff\xE8 & t</title>"),
                "caff\xC3\xA8 & t");
    CHECK_TITLE(RSS("<title>a&#x1F;b&#0;c&#xFFFF;d&#99999999999;e</title>"), "abcde");
    CHECK_TITLE(RSS("<title>a&#8230 b &#x41; &</title>"), "a\xE2\x80\xA6 b A &");
    CHECK_TITLE(RSS("<title>a\xEF\xBF\xBF\xED\xA0\x80"
                    "b</title>"),
                "a\xC3\xAD \xEF\xBF\xBD"
                "b");
    CHECK_TITLE("\xEF\xBB\xBF\r\n<?xml version='1.0'?>" RSS("<title>T</title>"), "T");
    CHECK_TITLE("\xEF\xBB\xBF<?xml version='1.0'?>" RSS("<title>T</title>"), "T");
    CHECK_TITLE("<!DOCTYPE rss PUBLIC 'x' 'http://e.com/rss-0.91.dtd'>" RSS(
                    "<title>Caff&egrave; x</title>"),
                "Caff\xC3\xA8 x");
    printf("(the error below is expected)\n");
    fflush(stdout);
    CHECK_TITLE("<rss><channel><item><title>caff\xE8</title></item><item><tit", NULL);
}

static void test_atom_authors(void)
{
    feed f;
    CHECK(parse_string("<feed xmlns='http://www.w3.org/2005/Atom'><author><name>A &amp; B</name>"
                       "</author><entry><title>1</title></entry>"
                       "<entry><title>2</title><author><name>C</name></author></entry>"
                       "<entry><title>3</title><source><title>S</title></source></entry></feed>",
                       &f));
    CHECK(f.count == 3);
    if (f.count == 3) {
        CHECK_STR(f.items[0].author, "A &amp; B");
        CHECK_STR(f.items[1].author, "C");
        CHECK_STR(f.items[2].author, NULL); /* not by the author of this feed */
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
    CHECK(!loads("DATABASE_URL", "postgresql://u:p@ss@h/d"));
    CHECK(!loads("DATABASE_URL", "postgresql://u:p/ss@h/d"));
    CHECK(loads("DATABASE_URL", "postgresql://u:p%40ss@h1:5432,h2:5433/d"));
    CHECK(loads("DATABASE_URL", "postgresql://u:p@[::1]:5432/d"));
    CHECK(loads("DATABASE_URL", "postgresql:///d?host=/tmp"));
    CHECK(loads("DATABASE_URL", "host=@abstract user=u"));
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
    test_links();
    test_repairs();
    test_atom_authors();
    test_config();
    xmlCleanupParser();
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
