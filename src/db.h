#ifndef DB_H
#define DB_H

#include <libpq-fe.h>
#include <stdbool.h>
#include <stddef.h>

#include "config.h"
#include "feed.h"

typedef struct {
    const config *cfg;
    PGconn *conn;
    char feed_id[16];
    bool lock_held;
} db;

/* Connects if needed, creates the tables and tries to become the only active
 * bot for this feed and chat (see lock_held). Keeps retrying while the
 * database is unavailable; returns false only when asked to stop. */
bool db_wait(db *d);
void db_close(db *d);

/* On the very first run marks every item after the first keep as published.
 * Later calls change nothing. */
bool db_seed(db *d, const feed *f, long keep);

/* Returns the indexes of the unpublished items, last in the feed (normally the
 * oldest) first. Free *indexes. */
bool db_find_new(db *d, const feed *f, size_t **indexes, size_t *count);

/* Marks one item as published. */
bool db_record(db *d, const char *item_id);

/* Refreshes the items still in the feed, then forgets the ones that left it
 * more than RETENTION_DAYS ago. */
bool db_prune(db *d, const feed *f);

#endif
