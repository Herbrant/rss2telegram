#ifndef TEXT_H
#define TEXT_H

#include <stdbool.h>
#include <stddef.h>

#include "util.h"

/* Values for the template placeholders, as plain text. */
typedef struct {
    const char *title;
    const char *link;
    const char *description;
    const char *author;
    const char *date;
    const char *feed;
} template_vars;

bool is_http_url(const char *s);

/* Appends s with & < > " replaced by HTML entities. */
void html_escape(strbuf *out, const char *s);

/* Strips the markup from an HTML fragment (NULL allowed), decodes entities and
 * collapses whitespace. Returns a new string, never NULL. */
char *html_to_text(const char *html);

/* Shortens UTF-8 text in place to at most max_chars characters including the
 * ellipsis, preferably at a word boundary. */
void truncate_text(char **s, size_t max_chars);

/* Length of a message as Telegram counts it: UTF-16 units, without the markup. */
size_t message_length(const char *html);

/* Decodes \n, \t and \\ so templates fit in one-line environment variables. */
char *template_unescape(const char *s);
/* Returns false and stores the name of the first unknown {placeholder}. */
bool template_check(const char *template, char *unknown, size_t size);
/* Values are HTML-escaped. Runs of blank lines left by empty values collapse. */
char *template_render(const char *template, const template_vars *vars);

#endif
