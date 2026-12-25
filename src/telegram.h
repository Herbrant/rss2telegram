#ifndef TELEGRAM_H
#define TELEGRAM_H

#include <curl/curl.h>
#include <stdbool.h>

#include "config.h"
#include "feed.h"

typedef enum {
    SEND_OK,
    SEND_EMPTY,  /* the item has nothing to show: do not try it again */
    SEND_FAILED, /* not published: try again at the next poll */
} send_result;

/* Checks the token and the chat. Returns false only if Telegram rejects them;
 * an unreachable server is just logged. */
bool telegram_check(CURL *curl, const config *cfg);

/* Publishes one item, waiting as long as Telegram's rate limiting asks, up to
 * one day. */
send_result telegram_send(CURL *curl, const config *cfg, const char *feed_title,
                          const feed_item *item);

#endif
