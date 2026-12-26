#ifndef FEED_H
#define FEED_H

#include <stdbool.h>
#include <stddef.h>

/* title, description and author may contain HTML. Everything except id can be
 * NULL; an item always has a title, a link or a description. */
typedef struct {
    char *id; /* guid or Atom id, else link, else title, else description */
    char *title;
    char *link; /* absolute http(s) URL */
    char *description;
    char *author;
    char *date; /* as written in the feed */
} feed_item;

typedef struct {
    char *title;
    feed_item *items; /* in document order, normally newest first */
    size_t count;
} feed;

/* Prepares libxml2. Call it once, before anything else uses the library. */
void feed_init(void);

/* Parses RSS 2.0, RSS 1.0 or Atom. Relative links are resolved against base_url,
 * without its credentials and query. Logs the reason and returns false if the
 * document is not a complete feed. */
bool feed_parse(const char *data, size_t len, const char *base_url, feed *out);
void feed_free(feed *f);

#endif
