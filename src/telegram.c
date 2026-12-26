#include "telegram.h"

#include <stdlib.h>
#include <string.h>

#include "http.h"
#include "text.h"
#include "util.h"

#define MESSAGE_MAX_LENGTH 4096
#define TITLE_MAX_CHARS 512
#define FIELD_MAX_CHARS 256 /* author, date and feed; some list thousands of authors */
#define DEFAULT_RETRY_AFTER 5
#define MAX_RETRY_AFTER 86400 /* a longer wait can only be a broken reply */

static void add_field(strbuf *form, const char *name, const char *value)
{
    if (form->len)
        sb_putc(form, '&');
    sb_puts(form, name);
    sb_putc(form, '=');
    char *escaped = curl_easy_escape(NULL, value, 0);
    if (!escaped)
        abort();
    sb_puts(form, escaped);
    curl_free(escaped);
}

static bool call(CURL *curl, const config *cfg, const char *method, const char *form,
                 http_response *res)
{
    strbuf url = {0};
    sb_puts(&url, cfg->api_url);
    sb_puts(&url, "/bot");
    sb_puts(&url, cfg->bot_token);
    sb_putc(&url, '/');
    sb_puts(&url, method);
    bool ok = http_post(curl, url.data, form, res);
    sb_free(&url);
    return ok;
}

/* Replies are small, machine-generated and use fixed keys, so looking for the
 * key is enough: quotes inside JSON strings are always escaped. */
static long json_number(const http_response *res, const char *key, long fallback)
{
    const char *p = res->body.data ? strstr(res->body.data, key) : NULL;
    if (!p)
        return fallback;
    p += strlen(key);
    p += strspn(p, " ");
    return strtol(p, NULL, 10);
}

static void log_refusal(const http_response *res)
{
    static const char key[] = "\"description\":";
    const char *text = res->body.data ? strstr(res->body.data, key) : NULL;
    size_t len = 0;
    if (text) {
        text += strlen(key);
        text += strspn(text, " ");
        text += *text == '"';
        while (text[len] && text[len] != '"')
            len += text[len] == '\\' && text[len + 1] ? 2 : 1;
    }
    log_error("Telegram replied %ld: %.*s", res->status, text ? (int)len : 14,
              text ? text : "no description");
    long moved_to = json_number(res, "\"migrate_to_chat_id\":", 0);
    if (moved_to)
        log_error("The group has a new ID: set TELEGRAM_CHAT_ID to %ld", moved_to);
}

bool telegram_check(CURL *curl, const config *cfg)
{
    strbuf form = {0};
    add_field(&form, "chat_id", cfg->chat_id);
    http_response res;
    bool valid = true;
    if (!call(curl, cfg, "getChat", form.data, &res)) {
        log_warn("Could not reach Telegram to check the configuration");
    } else if (res.status != 200) {
        log_refusal(&res);
        valid = res.status == 429 || res.status >= 500;
        if (!valid)
            log_error("Check TELEGRAM_BOT_TOKEN and TELEGRAM_CHAT_ID, and that the bot "
                      "has been added to the chat");
    }
    http_response_free(&res);
    sb_free(&form);
    return valid;
}

static char *build_form(const config *cfg, const char *text, bool html)
{
    strbuf form = {0};
    add_field(&form, "chat_id", cfg->chat_id);
    add_field(&form, "text", text);
    if (html)
        add_field(&form, "parse_mode", "HTML");
    if (cfg->thread_id)
        add_field(&form, "message_thread_id", cfg->thread_id);
    if (cfg->disable_preview)
        add_field(&form, "link_preview_options", "{\"is_disabled\":true}");
    if (cfg->disable_notification)
        add_field(&form, "disable_notification", "true");
    return sb_take(&form);
}

/* No later attempt can succeed, unlike with the other refusals. */
static bool is_empty_text(const http_response *res)
{
    const char *body = res->body.data ? res->body.data : "";
    return strstr(body, "ext is empty") || strstr(body, "ext must be non-empty");
}

static send_result send_message(CURL *curl, const config *cfg, const char *html, const char *plain)
{
    bool use_html = true;
    while (!stop_requested()) {
        char *form = build_form(cfg, use_html ? html : plain, use_html);
        http_response res;
        bool replied = call(curl, cfg, "sendMessage", form, &res);
        free(form);

        long status = replied ? res.status : 0;
        long retry_after = json_number(&res, "\"retry_after\":", DEFAULT_RETRY_AFTER);
        if (status != 200 && status != 429 && replied)
            log_refusal(&res);
        bool empty = status == 400 && is_empty_text(&res);
        http_response_free(&res);

        if (status == 200)
            return SEND_OK;
        if (status == 429) {
            if (retry_after < 1)
                retry_after = DEFAULT_RETRY_AFTER;
            if (retry_after > MAX_RETRY_AFTER)
                retry_after = MAX_RETRY_AFTER;
            log_warn("Rate limited by Telegram, waiting %ld s", retry_after);
            stop_sleep(retry_after);
        } else if (status == 400 && use_html) {
            log_warn("Trying again as plain text; check the HTML in MESSAGE_TEMPLATE");
            use_html = false;
        } else {
            return empty ? SEND_EMPTY : SEND_FAILED;
        }
    }
    return SEND_FAILED;
}

send_result telegram_send(CURL *curl, const config *cfg, const char *feed_title,
                          const feed_item *item)
{
    char *title = html_to_text(item->title);
    char *description = html_to_text(item->description);
    char *author = html_to_text(item->author);
    char *feed_name = html_to_text(feed_title);
    char *date = xstrdup(item->date ? item->date : "");
    if (!*title) { /* RSS allows items with only a description */
        free(title);
        title = xstrdup(description);
        truncate_text(&title, 100);
    }
    truncate_text(&title, TITLE_MAX_CHARS);
    truncate_text(&description, (size_t)cfg->description_max);
    truncate_text(&author, FIELD_MAX_CHARS);
    truncate_text(&feed_name, FIELD_MAX_CHARS);
    truncate_text(&date, FIELD_MAX_CHARS);

    send_result result = SEND_EMPTY;
    if (*title || item->link) {
        template_vars vars = {
            .title = title,
            .link = item->link,
            .description = description,
            .author = author,
            .date = date,
            .feed = feed_name,
        };
        char *html = template_render(cfg->template, &vars);
        for (long max = cfg->description_max / 2;
             max && *description && message_length(html) > MESSAGE_MAX_LENGTH; max /= 2) {
            truncate_text(&description, (size_t)max);
            vars.description = description;
            free(html);
            html = template_render(cfg->template, &vars);
        }
        strbuf plain = {0};
        sb_puts(&plain, title);
        if (item->link) {
            if (plain.len)
                sb_puts(&plain, "\n\n");
            sb_puts(&plain, item->link);
        }
        result = send_message(curl, cfg, html, plain.data);
        free(html);
        sb_free(&plain);
    }
    if (result == SEND_OK)
        log_info("Published: %s", *title ? title : item->link);
    else if (result == SEND_EMPTY)
        log_warn("Skipped an item without text or link: %s", item->id);

    free(title);
    free(description);
    free(author);
    free(date);
    free(feed_name);
    return result;
}
