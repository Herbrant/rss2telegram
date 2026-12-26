#include "http.h"

#include <stdlib.h>

#define USER_AGENT "rss2telegram/1.0"
#define MAX_BODY_SIZE (16u * 1024 * 1024)
#define POST_GRACE_MS 1500 /* curl may notice its end one second late */

typedef struct {
    int64_t grace;      /* milliseconds left to the transfer after a stop request */
    int64_t stopped_at; /* 0 until the stop request is noticed */
} progress;

static size_t on_body(char *data, size_t size, size_t count, void *userdata)
{
    strbuf *body = userdata;
    size_t len = size * count;
    if (len > MAX_BODY_SIZE - body->len) {
        log_error("Response larger than %u MB", MAX_BODY_SIZE / (1024 * 1024));
        return 0; /* an error, as len > 0; CURL_WRITEFUNC_ERROR needs curl 7.87 */
    }
    sb_append(body, data, len);
    return len;
}

static int on_progress(void *userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal,
                       curl_off_t ulnow)
{
    (void)dltotal, (void)dlnow, (void)ultotal, (void)ulnow;
    progress *p = userdata;
    if (!stop_requested())
        return 0;
    if (!p->stopped_at)
        p->stopped_at = monotonic_ms();
    return monotonic_ms() - p->stopped_at >= p->grace;
}

static char *copy_header(CURL *curl, const char *name)
{
    struct curl_header *header;
    if (curl_easy_header(curl, name, 0, CURLH_HEADER, -1, &header) != CURLHE_OK || !*header->value)
        return NULL;
    return xstrdup(header->value);
}

static bool perform(CURL *curl, const char *url, struct curl_slist *headers, int64_t grace,
                    http_response *res)
{
    progress state = {.grace = grace};
    char error[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &res->body);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &state);

    CURLcode code = curl_easy_perform(curl);
    if (code == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res->status);
        res->etag = copy_header(curl, "ETag");
        res->last_modified = copy_header(curl, "Last-Modified");
    } else if (!stop_requested()) {
        log_warn("HTTP request failed: %s", *error ? error : curl_easy_strerror(code));
    }
    curl_easy_reset(curl); /* drops options, keeps live connections */
    return code == CURLE_OK;
}

static struct curl_slist *add_header(struct curl_slist *list, const char *name, const char *value)
{
    if (!value)
        return list;
    strbuf line = {0};
    sb_puts(&line, name);
    sb_puts(&line, ": ");
    sb_puts(&line, value);
    struct curl_slist *extended = curl_slist_append(list, line.data);
    sb_free(&line);
    return extended ? extended : list;
}

bool http_get(CURL *curl, const char *url, const char *etag, const char *last_modified,
              http_response *res)
{
    *res = (http_response){0};
    struct curl_slist *headers = NULL;
    headers = add_header(headers, "If-None-Match", etag);
    headers = add_header(headers, "If-Modified-Since", last_modified);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    bool ok = perform(curl, url, headers, 0, res);
    curl_slist_free_all(headers);
    return ok;
}

bool http_post(CURL *curl, const char *url, const char *form, http_response *res)
{
    *res = (http_response){0};
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, form);
    return perform(curl, url, NULL, POST_GRACE_MS, res);
}

void http_response_free(http_response *res)
{
    sb_free(&res->body);
    free(res->etag);
    free(res->last_modified);
    *res = (http_response){0};
}
