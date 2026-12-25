/* Imports the publishing history of RSS-to-Telegram-Bot (RSStT) from its SQLite
 * database, and prints the matching settings for each bot.
 *
 * RSStT remembers only the CRC32 of each item's ID, from which our hashes cannot
 * be derived. So each feed is downloaded, and the items RSStT knows are recorded. */

#include <curl/curl.h>
#include <inttypes.h>
#include <libxml/parser.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "config.h"
#include "db.h"
#include "feed.h"
#include "http.h"
#include "text.h"
#include "util.h"

/* A value of -100 means "as the user's default". Intervals are in minutes. */
static const char subs_sql[] =
    "SELECT f.id, f.link, f.title, s.user_id,"
    " CASE WHEN s.interval > 0 THEN s.interval WHEN u.interval > 0 THEN u.interval"
    "  ELSE coalesce((SELECT CAST(value AS INTEGER) FROM option"
    "   WHERE key = 'default_interval' AND CAST(value AS INTEGER) > 0), 10) END,"
    " CASE s.notify WHEN -100 THEN u.notify ELSE s.notify END,"
    " CASE s.link_preview WHEN -100 THEN u.link_preview ELSE s.link_preview END "
    "FROM sub s JOIN feed f ON f.id = s.feed_id JOIN \"user\" u ON u.id = s.user_id "
    "WHERE s.state = 1 ORDER BY f.id, s.user_id";
enum { COL_FEED, COL_LINK, COL_TITLE, COL_CHAT, COL_INTERVAL, COL_NOTIFY, COL_PREVIEW };

static const char known_sql[] = "SELECT EXISTS (SELECT 1 FROM feed f, json_each(f.entry_hashes) h"
                                " WHERE f.id = ?1 AND h.value = ?2)";

typedef struct {
    sqlite3 *old;
    sqlite3_stmt *known;
    CURL *curl;
    config cfg;
    /* The feed being imported. */
    feed feed;
    bool *is_known; /* one per item */
    size_t known_count;
} importer;

static uint32_t crc32_of(const char *s)
{
    uint32_t crc = UINT32_MAX;
    for (; *s; s++) {
        crc ^= (unsigned char)*s;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (crc & 1 ? UINT32_C(0xEDB88320) : 0);
    }
    return ~crc;
}

/* RSStT keeps its database in WAL mode, which cannot be opened in a read-only
 * folder unless declared immutable. That would ignore changes still in the
 * -wal file, so it is done only when there are none. */
static sqlite3 *open_old(const char *path)
{
    char *absolute = realpath(path, NULL);
    if (!absolute) {
        log_error("Cannot open the RSStT database: no such file, or no permission to read it");
        return NULL;
    }
    strbuf wal = {0};
    sb_puts(&wal, absolute);
    sb_puts(&wal, "-wal");
    struct stat st;
    bool pending = stat(wal.data, &st) == 0 && st.st_size > 0;
    sb_free(&wal);

    strbuf uri = {0};
    sb_puts(&uri, "file://");
    for (const char *p = absolute; *p; p++) {
        if (*p == '%' || *p == '?' || *p == '#') {
            char escaped[4];
            snprintf(escaped, sizeof escaped, "%%%02X", (unsigned)*p);
            sb_puts(&uri, escaped);
        } else {
            sb_putc(&uri, *p);
        }
    }
    sb_puts(&uri, pending ? "?mode=ro" : "?immutable=1");
    free(absolute);

    sqlite3 *old = NULL;
    if (sqlite3_open_v2(uri.data, &old, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL) !=
        SQLITE_OK) {
        log_error("Cannot open the RSStT database: %s", sqlite3_errmsg(old));
        sqlite3_close(old);
        old = NULL;
    }
    sb_free(&uri);
    return old;
}

static sqlite3_stmt *prepare(sqlite3 *old, const char *sql)
{
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(old, sql, -1, &stmt, NULL) == SQLITE_OK)
        return stmt;
    log_error("Cannot read the RSStT database: %s", sqlite3_errmsg(old));
    if (sqlite3_errcode(old) == SQLITE_ERROR)
        log_error("It must come from a recent RSStT: upgrade RSStT, start it once and stop it");
    else
        log_error("Stop RSStT, and check that its whole folder is readable");
    return NULL;
}

/* A NULL text column reads as an empty string. */
static const char *text(sqlite3_stmt *row, int column)
{
    const unsigned char *value = sqlite3_column_text(row, column);
    return value ? (const char *)value : "";
}

static void forget_feed(importer *im)
{
    feed_free(&im->feed);
    free(im->is_known);
    im->is_known = NULL;
    im->known_count = 0;
}

static bool find_known(importer *im, sqlite3_int64 feed_id)
{
    im->is_known = xcalloc(im->feed.count, sizeof *im->is_known);
    for (size_t i = 0; i < im->feed.count; i++) {
        char hash[9]; /* not zero-padded in RSStT either */
        snprintf(hash, sizeof hash, "%" PRIx32, crc32_of(im->feed.items[i].id));
        sqlite3_bind_int64(im->known, 1, feed_id);
        sqlite3_bind_text(im->known, 2, hash, -1, SQLITE_TRANSIENT);
        bool ok = sqlite3_step(im->known) == SQLITE_ROW;
        im->is_known[i] = ok && sqlite3_column_int(im->known, 0);
        im->known_count += im->is_known[i];
        if (!ok)
            log_error("Cannot read the RSStT history: %s", sqlite3_errmsg(im->old));
        sqlite3_reset(im->known);
        if (!ok)
            return false;
    }
    return true;
}

/* Downloads a feed and looks for its items in the RSStT history. */
static bool load_feed(importer *im, sqlite3_int64 feed_id, const char *url)
{
    http_response res;
    bool ok = http_get(im->curl, url, NULL, NULL, &res);
    if (ok && res.status != 200) {
        log_error("The feed server replied %ld", res.status);
        ok = false;
    }
    ok = ok && feed_parse(res.body.data ? res.body.data : "", res.body.len, url, &im->feed) &&
         find_known(im, feed_id);
    http_response_free(&res);
    return ok;
}

/* The history counts as initialised only once complete: if the import stops
 * earlier, the bot has a normal first run and publishes nothing old. */
static bool import_history(importer *im, const char *url, const char *chat_id)
{
    im->cfg.feed_url = url;
    im->cfg.chat_id = chat_id;
    db d = {.cfg = &im->cfg};
    bool ok = db_wait(&d);
    if (ok && !d.lock_held) {
        log_error("A bot is already publishing this feed to this chat: stop it first");
        ok = false;
    }
    for (size_t i = 0; ok && i < im->feed.count; i++)
        ok = !stop_requested() && (!im->is_known[i] || db_record(&d, im->feed.items[i].id));
    ok = ok && db_seed(&d, &im->feed, (long)im->feed.count);
    db_close(&d);
    return ok;
}

/* Quotes the value only if needed, as "docker run --env-file" keeps quotes. */
static void add_setting(strbuf *out, const char *name, const char *value)
{
    bool quote = strpbrk(value, " #$'\"\\") != NULL;
    sb_puts(out, name);
    sb_puts(out, quote ? "='" : "=");
    for (const char *p = value; *p; p++) {
        if (*p == '\'')
            sb_putc(out, '\\');
        sb_putc(out, *p);
    }
    sb_puts(out, quote ? "'\n" : "\n");
}

static void add_settings(strbuf *out, sqlite3_stmt *row)
{
    sb_puts(out, "\n# RSStT feed ");
    sb_puts(out, text(row, COL_FEED));
    sb_puts(out, ": ");
    for (const char *p = text(row, COL_TITLE); *p; p++)
        sb_putc(out, (unsigned char)*p < ' ' ? ' ' : *p);
    sb_putc(out, '\n');
    add_setting(out, "TELEGRAM_CHAT_ID", text(row, COL_CHAT));
    add_setting(out, "FEED_URL", text(row, COL_LINK));
    sqlite3_int64 seconds = sqlite3_column_int64(row, COL_INTERVAL) * 60;
    char interval[24];
    snprintf(interval, sizeof interval, "%lld",
             (long long)(seconds < POLL_INTERVAL_MAX ? seconds : POLL_INTERVAL_MAX));
    add_setting(out, "POLL_INTERVAL", interval);
    if (sqlite3_column_int(row, COL_NOTIFY) == 0)
        add_setting(out, "DISABLE_NOTIFICATION", "true");
    if (sqlite3_column_int(row, COL_PREVIEW) == -1)
        add_setting(out, "DISABLE_PREVIEW", "true");
}

/* Returns true if every active subscription was handled. Feeds are named by
 * their RSStT number in the log, because a URL may hold a secret. */
static bool import_all(importer *im, sqlite3_stmt *subs, strbuf *settings)
{
    size_t total = 0, failed = 0;
    sqlite3_int64 current = -1;
    bool loaded = false;
    int step = SQLITE_DONE;
    while (!stop_requested() && (step = sqlite3_step(subs)) == SQLITE_ROW) {
        sqlite3_int64 feed_id = sqlite3_column_int64(subs, COL_FEED);
        const char *url = text(subs, COL_LINK);
        const char *chat = text(subs, COL_CHAT);
        bool usable = is_http_url(url) && strlen(url) <= URL_MAX_LENGTH;
        total++;
        if (feed_id != current) {
            current = feed_id;
            forget_feed(im);
            if (!usable)
                log_error("Feed %lld: the URL is not http(s), or is longer than %d characters",
                          (long long)feed_id, URL_MAX_LENGTH);
            loaded = usable && load_feed(im, feed_id, url);
        }
        if (usable)
            add_settings(settings, subs);
        if (!loaded) {
            log_error("Feed %lld, chat %s: not imported", (long long)feed_id, chat);
            failed++;
        } else if (!im->known_count) {
            /* Importing nothing would make the bot publish the whole feed. */
            log_warn("Feed %lld, chat %s: RSStT knows none of the %zu items in the feed; the "
                     "bot will start as new and publish only later ones",
                     (long long)feed_id, chat, im->feed.count);
        } else if (import_history(im, url, chat)) {
            log_info("Feed %lld, chat %s: %zu items already published, %zu left to publish",
                     (long long)feed_id, chat, im->known_count, im->feed.count - im->known_count);
        } else {
            log_error("Feed %lld, chat %s: not imported", (long long)feed_id, chat);
            failed++;
        }
    }
    forget_feed(im);
    if (stop_requested()) {
        log_warn("Interrupted: run the import again to complete it");
        return false;
    }
    if (step != SQLITE_DONE) {
        log_error("Cannot read the RSStT database: %s", sqlite3_errmsg(im->old));
        return false;
    }
    log_info("%zu active subscriptions, %zu not imported", total, failed);
    if (failed)
        log_info("It is safe to run the import again");
    return failed == 0;
}

int main(int argc, char **argv)
{
    if (argc != 2 || argv[1][0] == '-') {
        fprintf(stderr, "Usage: import-rsstt <RSStT's db.sqlite3>\n"
                        "The PostgreSQL database is set with DATABASE_URL or the PG* variables.\n");
        return EXIT_FAILURE;
    }
    importer im = {0};
    sqlite3_stmt *subs = NULL;
    strbuf settings = {0};
    bool ok = false;

    if (!config_load_database(&im.cfg))
        return EXIT_FAILURE;
    feed_init();
    if (!stop_init() || curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK ||
        !(im.curl = curl_easy_init()))
        log_error("Initialisation failed");
    else if ((im.old = open_old(argv[1])) && (subs = prepare(im.old, subs_sql)) &&
             (im.known = prepare(im.old, known_sql)))
        ok = import_all(&im, subs, &settings);

    if (settings.len)
        printf("# Settings for each bot, to copy into its own .env\n%s", settings.data);
    sb_free(&settings);
    sqlite3_finalize(subs);
    sqlite3_finalize(im.known);
    sqlite3_close(im.old);
    curl_easy_cleanup(im.curl);
    curl_global_cleanup();
    xmlCleanupParser();
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
