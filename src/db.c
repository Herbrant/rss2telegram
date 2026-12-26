#include "db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

/* Arbitrary constants that keep our advisory locks apart from other users'. */
#define LOCK_SCHEMA "7311"
#define LOCK_FEED "7312"

#define HASH(expr) "sha256(convert_to(" expr ", 'UTF8'))"

/* The lock is needed because concurrent CREATE ... IF NOT EXISTS can fail when
 * several bots start together on a new database. */
static const char schema_sql[] =
    "BEGIN;"
    "SELECT pg_advisory_xact_lock(" LOCK_SCHEMA ");"
    "CREATE SCHEMA IF NOT EXISTS rss2telegram;"
    "CREATE TABLE IF NOT EXISTS rss2telegram.feeds ("
    "  id integer GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
    "  feed_url text NOT NULL,"
    "  chat_id text NOT NULL,"
    "  initialized_at timestamptz,"
    "  UNIQUE (feed_url, chat_id));"
    "CREATE TABLE IF NOT EXISTS rss2telegram.items ("
    "  feed_id integer NOT NULL REFERENCES rss2telegram.feeds ON DELETE CASCADE,"
    "  item_hash bytea NOT NULL,"
    "  last_seen_at timestamptz NOT NULL DEFAULT now(),"
    "  PRIMARY KEY (feed_id, item_hash));"
    "COMMIT";

/* Lets the server notice within a minute that this host is gone, and release the
 * lock; its defaults take hours. */
static const char keepalive_sql[] = "SET tcp_keepalives_idle = 30;"
                                    "SET tcp_keepalives_interval = 10;"
                                    "SET tcp_keepalives_count = 3";

static void ignore_notice(void *arg, const char *message)
{
    (void)arg, (void)message;
}

/* Runs a query; returns NULL after logging any error. */
static PGresult *query(db *d, const char *sql, int count, const char *const *params)
{
    PGresult *res = PQexecParams(d->conn, sql, count, NULL, params, NULL, NULL, 0);
    ExecStatusType status = PQresultStatus(res);
    if (status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK)
        return res;
    log_error("Database error: %s", PQerrorMessage(d->conn));
    PQclear(res);
    return NULL;
}

static bool run(db *d, const char *sql, int count, const char *const *params)
{
    PGresult *res = query(d, sql, count, params);
    bool ok = res != NULL;
    PQclear(res);
    return ok;
}

void db_close(db *d)
{
    PQfinish(d->conn);
    d->conn = NULL;
    d->lock_held = false;
}

static bool db_connect(db *d)
{
    /* DATABASE_URL overrides what comes before "dbname". The timeouts detect a
     * server that disappeared, instead of waiting for it for many minutes. */
    const char *const keys[] = {"connect_timeout",  "keepalives_idle",  "keepalives_interval",
                                "keepalives_count", "tcp_user_timeout", "application_name",
                                "dbname",           "client_encoding",  NULL};
    const char *const values[] = {
        "5", "30", "10", "3", "30000", "rss2telegram", d->cfg->database_url, "UTF8", NULL};
    d->conn = PQconnectdbParams(keys, values, 1);
    if (PQstatus(d->conn) != CONNECTION_OK) {
        log_error("Cannot connect to the database: %s", PQerrorMessage(d->conn));
        return false;
    }
    PQsetNoticeProcessor(d->conn, ignore_notice, NULL);

    PQclear(PQexec(d->conn, keepalive_sql)); /* useful, but not essential */

    PGresult *res = PQexec(d->conn, schema_sql);
    bool ok = PQresultStatus(res) == PGRES_COMMAND_OK;
    PQclear(res);
    if (!ok) {
        log_error("Cannot create the tables: %s", PQerrorMessage(d->conn));
        return false;
    }

    const char *const params[] = {d->cfg->feed_url, d->cfg->chat_id};
    if (!run(d,
             "INSERT INTO rss2telegram.feeds (feed_url, chat_id) VALUES ($1, $2) "
             "ON CONFLICT DO NOTHING",
             2, params))
        return false;
    res = query(d, "SELECT id FROM rss2telegram.feeds WHERE feed_url = $1 AND chat_id = $2", 2,
                params);
    ok = res && PQntuples(res) == 1;
    if (ok)
        snprintf(d->feed_id, sizeof d->feed_id, "%s", PQgetvalue(res, 0, 0));
    PQclear(res);
    return ok;
}

/* The lock belongs to the session: it goes away with the connection. */
static bool db_lock(db *d)
{
    if (d->lock_held)
        return run(d, "SELECT 1", 0, NULL); /* detects dead connections */
    const char *const params[] = {d->feed_id};
    PGresult *res = query(d, "SELECT pg_try_advisory_lock(" LOCK_FEED ", $1::int)", 1, params);
    if (!res)
        return false;
    d->lock_held = PQgetvalue(res, 0, 0)[0] == 't';
    PQclear(res);
    return true;
}

bool db_wait(db *d)
{
    long delay = 2;
    while (!((d->conn || db_connect(d)) && db_lock(d))) {
        db_close(d);
        log_warn("Trying the database again in %ld s", delay);
        if (!stop_sleep(delay))
            return false;
        delay = delay < 30 ? delay * 2 : 60;
    }
    return true;
}

/* All item IDs as a PostgreSQL text[] literal. */
static char *id_array(const feed *f)
{
    strbuf out = {0};
    sb_putc(&out, '{');
    for (size_t i = 0; i < f->count; i++) {
        sb_puts(&out, i ? ",\"" : "\"");
        for (const char *p = f->items[i].id; *p; p++) {
            if (*p == '"' || *p == '\\')
                sb_putc(&out, '\\');
            sb_putc(&out, *p);
        }
        sb_putc(&out, '"');
    }
    sb_putc(&out, '}');
    return sb_take(&out);
}

bool db_seed(db *d, const feed *f, long keep)
{
    char keep_text[24];
    snprintf(keep_text, sizeof keep_text, "%ld", keep);
    char *ids = id_array(f);
    const char *const params[] = {d->feed_id, ids, keep_text};
    /* One statement, so a crash cannot leave the feed half initialised. */
    PGresult *res = query(d,
                          "WITH first_run AS ("
                          "  UPDATE rss2telegram.feeds SET initialized_at = now()"
                          "  WHERE id = $1::int AND initialized_at IS NULL RETURNING id) "
                          "INSERT INTO rss2telegram.items (feed_id, item_hash) "
                          "SELECT first_run.id, " HASH("u.id")
                          " "
                          "FROM first_run, unnest($2::text[]) WITH ORDINALITY AS u(id, ord) "
                          "GROUP BY first_run.id, u.id HAVING min(u.ord) > $3::bigint "
                          "ON CONFLICT DO NOTHING",
                          3, params);
    free(ids);
    if (!res)
        return false;
    const char *marked = PQcmdTuples(res);
    if (strcmp(marked, "0") != 0)
        log_info("First run: %s existing items marked as already published", marked);
    PQclear(res);
    return true;
}

bool db_find_new(db *d, const feed *f, size_t **indexes, size_t *count)
{
    char *ids = id_array(f);
    const char *const params[] = {d->feed_id, ids};
    PGresult *res = query(d,
                          "SELECT min(u.ord) FROM unnest($2::text[]) WITH ORDINALITY AS u(id, ord) "
                          "WHERE NOT EXISTS (SELECT FROM rss2telegram.items i"
                          "  WHERE i.feed_id = $1::int AND i.item_hash = " HASH("u.id")
                          ") "
                          "GROUP BY u.id ORDER BY 1 DESC",
                          2, params);
    free(ids);
    if (!res)
        return false;
    *count = (size_t)PQntuples(res);
    *indexes = xcalloc(*count, sizeof **indexes);
    for (size_t i = 0; i < *count; i++)
        (*indexes)[i] = strtoul(PQgetvalue(res, (int)i, 0), NULL, 10) - 1;
    PQclear(res);
    return true;
}

bool db_record(db *d, const char *item_id)
{
    const char *const params[] = {d->feed_id, item_id};
    return run(d,
               "INSERT INTO rss2telegram.items (feed_id, item_hash) "
               "VALUES ($1::int, " HASH("$2::text")
               ") ON CONFLICT DO NOTHING",
               2, params);
}

bool db_prune(db *d, const feed *f)
{
    char days[24];
    snprintf(days, sizeof days, "%ld", d->cfg->retention_days);
    char *ids = id_array(f);
    const char *const refresh[] = {d->feed_id, ids};
    const char *const expire[] = {d->feed_id, days};
    /* At most one refresh every 6 hours per item, to keep writes rare. main.c has
     * a complete cycle at least every 12: together, less than the minimum
     * retention of one day. */
    bool ok =
        run(d,
            "UPDATE rss2telegram.items SET last_seen_at = now() "
            "WHERE feed_id = $1::int AND last_seen_at < now() - interval '6 hours' AND item_hash IN "
            "(SELECT " HASH("id")
            " FROM unnest($2::text[]) AS u(id))",
            2, refresh) &&
        run(d,
            "DELETE FROM rss2telegram.items WHERE feed_id = $1::int "
            "AND last_seen_at < now() - make_interval(days => $2::int)",
            2, expire);
    free(ids);
    return ok;
}
