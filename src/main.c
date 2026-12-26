#include <curl/curl.h>
#include <libxml/parser.h>
#include <stdlib.h>

#include "config.h"
#include "db.h"
#include "feed.h"
#include "http.h"
#include "telegram.h"
#include "util.h"

/* Telegram allows about 20 messages per minute in the same group. */
#define SECONDS_BETWEEN_MESSAGES 3
/* A 304 does not refresh the history (see db_prune), so an unchanged feed is
 * downloaded anyway after this time. */
#define FULL_CYCLE_MS (12 * 3600 * INT64_C(1000))

typedef struct {
    config cfg;
    db db;
    CURL *curl;
    char *etag; /* validators of the last feed version handled completely */
    char *last_modified;
    int64_t completed_at; /* when the validators were stored */
    bool standby;
} app;

/* A message that is out must be recorded before anything else is sent,
 * otherwise it would be published again. */
static bool record(app *a, const char *item_id)
{
    bool stopping = false; /* then reconnect once more, but do not linger */
    while (!db_record(&a->db, item_id)) {
        db_close(&a->db);
        bool give_up = stopping;
        stopping = !stop_sleep(2);
        if (give_up || !db_wait(&a->db)) {
            log_error("Stopped before recording an item: it may be published twice");
            return false;
        }
    }
    return a->db.lock_held;
}

static bool publish(app *a, const feed *f)
{
    size_t *indexes = NULL;
    size_t count = 0;
    if (!db_seed(&a->db, f, a->cfg.initial_posts) || !db_find_new(&a->db, f, &indexes, &count))
        return false;

    bool ok = true;
    for (size_t i = 0; ok && i < count; i++) {
        const feed_item *item = &f->items[indexes[i]];
        ok = (i == 0 || stop_sleep(SECONDS_BETWEEN_MESSAGES)) &&
             telegram_send(a->curl, &a->cfg, f->title, item) != SEND_FAILED && record(a, item->id);
    }
    free(indexes);
    return ok && db_prune(&a->db, f);
}

/* Returns true if the feed was handled completely. */
static bool handle_feed(app *a, const http_response *res)
{
    if (!db_wait(&a->db))
        return false;
    if (!a->db.lock_held) {
        if (!a->standby)
            log_warn("Another bot is publishing this feed to this chat: standing by");
        a->standby = true;
        return false;
    }
    if (a->standby)
        log_info("Taking over from the other bot");
    a->standby = false;

    feed f;
    bool ok =
        feed_parse(res->body.data ? res->body.data : "", res->body.len, a->cfg.feed_url, &f) &&
        publish(a, &f);
    feed_free(&f);
    return ok;
}

static void poll_feed(app *a)
{
    http_response res;
    bool fresh = monotonic_ms() - a->completed_at < FULL_CYCLE_MS;
    if (http_get(a->curl, a->cfg.feed_url, fresh ? a->etag : NULL, fresh ? a->last_modified : NULL,
                 &res) &&
        res.status != 304) {
        if (res.status != 200) {
            log_warn("The feed server replied %ld", res.status);
        } else if (handle_feed(a, &res)) {
            /* Only now: after a failure a 304 would hide the unsent items. */
            free(a->etag);
            free(a->last_modified);
            a->etag = res.etag;
            a->last_modified = res.last_modified;
            res.etag = res.last_modified = NULL;
            a->completed_at = monotonic_ms();
        }
    }
    http_response_free(&res);
}

int main(void)
{
    app a = {0};
    a.db.cfg = &a.cfg;
    int status = EXIT_FAILURE;

    if (!config_load(&a.cfg)) {
        config_free(&a.cfg);
        return status;
    }
    feed_init();
    if (stop_init() && curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK &&
        (a.curl = curl_easy_init())) {
        if (telegram_check(a.curl, &a.cfg)) {
            log_info("Started: checking the feed every %ld s", a.cfg.poll_interval);
            do
                poll_feed(&a);
            while (stop_sleep(a.cfg.poll_interval));
            log_info("Stopped");
            status = EXIT_SUCCESS;
        }
        curl_easy_cleanup(a.curl);
    } else {
        log_error("Initialisation failed");
    }
    db_close(&a.db);
    free(a.etag);
    free(a.last_modified);
    curl_global_cleanup();
    xmlCleanupParser();
    config_free(&a.cfg);
    return status;
}
