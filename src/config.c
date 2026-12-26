#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <libpq-fe.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "text.h"
#include "util.h"

#define DEFAULT_TEMPLATE "<b>{title}</b>\\n\\n{link}"
#define DEFAULT_API_URL "https://api.telegram.org"

/* Compose passes unset variables as empty strings: treat both the same. */
static const char *env(const char *name)
{
    const char *value = getenv(name);
    return value && *value ? value : NULL;
}

static const char *env_required(const char *name, bool *ok)
{
    const char *value = env(name);
    if (!value) {
        log_error("%s is required", name);
        *ok = false;
    }
    return value;
}

static long env_long(const char *name, long fallback, long min, long max, bool *ok)
{
    const char *value = env(name);
    if (!value)
        return fallback;
    char *end;
    errno = 0;
    long n = strtol(value, &end, 10);
    if (errno || end == value || *end || n < min || n > max) {
        log_error("%s must be a whole number between %ld and %ld", name, min, max);
        *ok = false;
        return fallback;
    }
    return n;
}

static bool env_bool(const char *name, bool *ok)
{
    const char *value = env(name);
    if (!value || !strcasecmp(value, "false") || !strcasecmp(value, "no") || !strcmp(value, "0"))
        return false;
    if (!strcasecmp(value, "true") || !strcasecmp(value, "yes") || !strcmp(value, "1"))
        return true;
    log_error("%s must be true or false", name);
    *ok = false;
    return false;
}

static bool is_integer(const char *s)
{
    if (*s == '-')
        s++;
    return *s && strspn(s, "0123456789") == strlen(s);
}

static bool valid_chat_id(const char *s)
{
    if (*s != '@')
        return is_integer(s);
    for (s++; *s; s++) {
        if (!isalnum((unsigned char)*s) && *s != '_')
            return false;
    }
    return s[-1] != '@';
}

static bool valid_token(const char *s)
{
    size_t digits = strspn(s, "0123456789");
    if (!digits || s[digits] != ':' || !s[digits + 1])
        return false;
    for (s += digits + 1; *s; s++) {
        if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-')
            return false;
    }
    return true;
}

static void check_url(const char *name, const char *url, bool *ok)
{
    if (!url)
        return;
    if (!is_http_url(url) || strlen(url) > URL_MAX_LENGTH) {
        log_error("%s must be an http:// or https:// URL of at most %d characters", name,
                  URL_MAX_LENGTH);
        *ok = false;
    }
}

/* A password with an unescaped '@' or '/' still parses, but its end becomes part
 * of the host or of the port, which libpq quotes in its error messages. */
static bool plausible_server(const PQconninfoOption *options)
{
    for (const PQconninfoOption *o = options; o->keyword; o++) {
        if (!o->val)
            continue;
        if (!strcmp(o->keyword, "port") && strspn(o->val, "0123456789,") != strlen(o->val))
            return false;
        if (strcmp(o->keyword, "host") != 0)
            continue;
        /* A list; a leading '@' is an abstract Unix socket. */
        for (const char *p = o->val; (p = strchr(p, '@')); p++) {
            if (p != o->val && p[-1] != ',')
                return false;
        }
    }
    return true;
}

bool config_load_database(config *cfg)
{
    cfg->database_url = env("DATABASE_URL");
    if (!cfg->database_url) {
        cfg->database_url = "";
        if (!env("PGHOST") && !env("PGSERVICE")) {
            log_error("DATABASE_URL (or PGHOST, PGUSER, PGPASSWORD and PGDATABASE) is required");
            return false;
        }
        return true;
    }
    /* libpq's message would quote the URL, and the password with it. */
    PQconninfoOption *options = PQconninfoParse(cfg->database_url, NULL);
    bool valid = options && plausible_server(options);
    PQconninfoFree(options);
    if (!valid) {
        log_error("DATABASE_URL is not valid; expected postgresql://user:password@host/name "
                  "with special characters percent-encoded");
        return false;
    }
    return true;
}

bool config_load(config *cfg)
{
    bool ok = true;
    *cfg = (config){0};

    cfg->bot_token = env_required("TELEGRAM_BOT_TOKEN", &ok);
    if (cfg->bot_token && !valid_token(cfg->bot_token)) {
        log_error("TELEGRAM_BOT_TOKEN does not look like a bot token (123456:ABC...)");
        ok = false;
    }
    cfg->chat_id = env_required("TELEGRAM_CHAT_ID", &ok);
    if (cfg->chat_id && !valid_chat_id(cfg->chat_id)) {
        log_error("TELEGRAM_CHAT_ID must be @channelname or a numeric ID");
        ok = false;
    }
    cfg->thread_id = env("TELEGRAM_THREAD_ID");
    if (cfg->thread_id && !is_integer(cfg->thread_id)) {
        log_error("TELEGRAM_THREAD_ID must be a number");
        ok = false;
    }
    cfg->feed_url = env_required("FEED_URL", &ok);
    check_url("FEED_URL", cfg->feed_url, &ok);

    ok = config_load_database(cfg) && ok;

    const char *api_url = env("TELEGRAM_API_URL");
    cfg->api_url = xstrdup(api_url ? api_url : DEFAULT_API_URL);
    check_url("TELEGRAM_API_URL", cfg->api_url, &ok);
    for (size_t n = strlen(cfg->api_url); n && cfg->api_url[n - 1] == '/'; n--)
        cfg->api_url[n - 1] = '\0';

    const char *template = env("MESSAGE_TEMPLATE");
    cfg->template = template_unescape(template ? template : DEFAULT_TEMPLATE);
    char unknown[64];
    if (!template_check(cfg->template, unknown, sizeof unknown)) {
        log_error("MESSAGE_TEMPLATE has an unknown placeholder {%s}; use {title}, {link}, "
                  "{description}, {author}, {date} or {feed}",
                  unknown);
        ok = false;
    }

    cfg->poll_interval = env_long("POLL_INTERVAL", 300, 1, POLL_INTERVAL_MAX, &ok);
    cfg->initial_posts = env_long("INITIAL_POSTS", 0, 0, 1000, &ok);
    cfg->description_max = env_long("DESCRIPTION_MAX_LENGTH", 300, 1, 3000, &ok);
    cfg->retention_days = env_long("RETENTION_DAYS", 90, 1, 36500, &ok);
    cfg->disable_preview = env_bool("DISABLE_PREVIEW", &ok);
    cfg->disable_notification = env_bool("DISABLE_NOTIFICATION", &ok);
    return ok;
}

void config_free(config *cfg)
{
    free(cfg->api_url);
    free(cfg->template);
    *cfg = (config){0};
}
