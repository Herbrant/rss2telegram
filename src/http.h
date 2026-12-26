#ifndef HTTP_H
#define HTTP_H

#include <curl/curl.h>
#include <stdbool.h>

#include "util.h"

typedef struct {
    long status;
    strbuf body;
    char *etag;          /* NULL when absent */
    char *last_modified; /* NULL when absent */
} http_response;

/* Both reuse the handle's connections, log transport errors (never the URL,
 * which may hold a token) and return false unless a complete reply arrived.
 * Free the response in every case.
 * A stop request ends a GET at once, but leaves a POST a moment to complete:
 * its effect may have already happened, and the caller must know. */
bool http_get(CURL *curl, const char *url, const char *etag, const char *last_modified,
              http_response *res);
bool http_post(CURL *curl, const char *url, const char *form, http_response *res);
void http_response_free(http_response *res);

#endif
