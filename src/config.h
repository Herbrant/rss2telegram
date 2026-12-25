#ifndef CONFIG_H
#define CONFIG_H

#include <stdbool.h>

#define URL_MAX_LENGTH 2048
#define POLL_INTERVAL_MAX 604800 /* seconds */

typedef struct {
    const char *bot_token;
    const char *chat_id;
    const char *thread_id; /* NULL when unset */
    const char *feed_url;
    const char *database_url; /* "" means libpq's PG* variables */
    char *api_url;            /* no trailing slash */
    char *template;           /* backslash escapes already decoded */
    long poll_interval;
    long initial_posts;
    long description_max;
    long retention_days;
    bool disable_preview;
    bool disable_notification;
} config;

/* Reads the environment. Logs every problem and returns false if any. */
bool config_load(config *cfg);
/* Only the database settings, for programs that do not use Telegram. */
bool config_load_database(config *cfg);
void config_free(config *cfg);

#endif
