#include "text.h"

#include <libxml/HTMLparser.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

bool is_http_url(const char *s)
{
    return (!strncasecmp(s, "http://", 7) && s[7]) || (!strncasecmp(s, "https://", 8) && s[8]);
}

void html_escape(strbuf *out, const char *s)
{
    for (;;) {
        size_t plain = strcspn(s, "&<>\"");
        sb_append(out, s, plain);
        s += plain;
        switch (*s++) {
        case '&': sb_puts(out, "&amp;"); break;
        case '<': sb_puts(out, "&lt;"); break;
        case '>': sb_puts(out, "&gt;"); break;
        case '"': sb_puts(out, "&quot;"); break;
        default: return;
        }
    }
}

/* Appends s, turning each run of whitespace, control characters and
 * no-break spaces into one space. */
static void append_collapsed(strbuf *out, const char *s)
{
    while (*s) {
        unsigned char c = (unsigned char)*s;
        bool nbsp = c == 0xC2 && (unsigned char)s[1] == 0xA0;
        if (c <= ' ' || c == 0x7F || nbsp) {
            if (out->len && out->data[out->len - 1] != ' ')
                sb_putc(out, ' ');
            s += nbsp ? 2 : 1;
        } else {
            sb_putc(out, *s++);
        }
    }
}

static bool name_in(const xmlNode *node, const char *const *names)
{
    for (; *names; names++) {
        if (!strcasecmp((const char *)node->name, *names))
            return true;
    }
    return false;
}

/* libxml2 limits nesting depth, which bounds the recursion. */
static void append_html_node(strbuf *out, const xmlNode *node)
{
    static const char *const hidden[] = {"script", "style", "template", "noscript", NULL};
    static const char *const inline_tags[] = {
        "a",      "abbr", "b",   "bdi", "bdo",  "cite", "code", "del",   "dfn",  "em",
        "font",   "i",    "ins", "kbd", "mark", "q",    "s",    "small", "span", "strike",
        "strong", "sub",  "sup", "tt",  "u",    "var",  "wbr",  NULL};

    if (node->type == XML_TEXT_NODE && node->content)
        append_collapsed(out, (const char *)node->content);
    if (node->type != XML_ELEMENT_NODE || name_in(node, hidden))
        return;
    /* Block-level elements separate words; inline ones do not. */
    bool block = !name_in(node, inline_tags);
    if (block)
        append_collapsed(out, " ");
    for (const xmlNode *child = node->children; child; child = child->next)
        append_html_node(out, child);
    if (block)
        append_collapsed(out, " ");
}

/* Some versions of libxml2 drop the text that follows a '<' that opens no tag, as
 * in "I <3 you". HTML5 takes it as text. */
static char *escape_stray_lt(const char *html)
{
    strbuf out = {0};
    for (; *html; html++) {
        unsigned char next = (unsigned char)html[1];
        bool letter = (next | 0x20) >= 'a' && (next | 0x20) <= 'z';
        if (*html == '<' && !letter && next != '/' && next != '!' && next != '?')
            sb_puts(&out, "&lt;");
        else
            sb_putc(&out, *html);
    }
    return sb_take(&out);
}

char *html_to_text(const char *html)
{
    strbuf out = {0};
    if (html && !strpbrk(html, "<&")) {
        append_collapsed(&out, html);
    } else if (html) {
        char *source = escape_stray_lt(html);
        size_t len = strlen(source);
        htmlDocPtr doc = NULL;
        if (len <= INT_MAX)
            doc = htmlReadMemory(source, (int)len, NULL, "UTF-8",
                                 HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING |
                                     HTML_PARSE_NONET);
        free(source);
        if (doc) {
            const xmlNode *root = xmlDocGetRootElement(doc);
            if (root)
                append_html_node(&out, root);
            xmlFreeDoc(doc);
        }
    }
    if (out.len && out.data[out.len - 1] == ' ')
        out.data[--out.len] = '\0';
    return sb_take(&out);
}

static bool utf8_start(char c)
{
    return ((unsigned char)c & 0xC0) != 0x80;
}

void truncate_text(char **s, size_t max_chars)
{
    size_t chars = 0;
    size_t cut = 0; /* byte offset after max_chars - 1 characters */
    for (size_t i = 0; (*s)[i]; i++) {
        if (!utf8_start((*s)[i]))
            continue;
        if (++chars == max_chars)
            cut = i;
        if (chars > max_chars)
            break;
    }
    if (chars <= max_chars)
        return;

    size_t end = cut;
    if ((*s)[cut] != ' ') {
        while (end && (*s)[end - 1] != ' ')
            end--;
        if (end < cut / 2) /* one very long word: cut inside it */
            end = cut;
    }
    while (end && (*s)[end - 1] == ' ')
        end--;

    strbuf out = {0};
    sb_append(&out, *s, end);
    sb_puts(&out, "\xE2\x80\xA6");
    free(*s);
    *s = sb_take(&out);
}

size_t message_length(const char *html)
{
    size_t length = 0;
    while (*html) {
        size_t skip = 0;
        if (*html == '<') {
            skip = strcspn(html, ">");
            html += skip + (html[skip] == '>');
            continue;
        }
        if (*html == '&') {
            skip = 1 + strspn(html + 1,
                              "#abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");
            if (html[skip] != ';')
                skip = 0;
        }
        /* Characters of four bytes take two units. */
        if (utf8_start(*html))
            length += (unsigned char)*html >= 0xF0 ? 2 : 1;
        html += skip + 1;
    }
    return length;
}

char *template_unescape(const char *s)
{
    strbuf out = {0};
    for (; *s; s++) {
        if (*s == '\\' && (s[1] == 'n' || s[1] == 't' || s[1] == '\\')) {
            s++;
            sb_putc(&out, *s == 'n' ? '\n' : *s == 't' ? '\t' : '\\');
        } else {
            sb_putc(&out, *s);
        }
    }
    return sb_take(&out);
}

/* Length of the name if s starts with "{name}", otherwise 0. */
static size_t placeholder_length(const char *s)
{
    if (*s != '{')
        return 0;
    size_t len = strspn(s + 1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-");
    return s[len + 1] == '}' ? len : 0;
}

static bool placeholder_value(const template_vars *vars, const char *name, size_t len,
                              const char **value)
{
    const struct {
        const char *name;
        const char *value;
    } known[] = {
        {"title", vars->title},   {"link", vars->link}, {"description", vars->description},
        {"author", vars->author}, {"date", vars->date}, {"feed", vars->feed},
    };
    for (size_t i = 0; i < sizeof known / sizeof *known; i++) {
        if (strlen(known[i].name) == len && !memcmp(known[i].name, name, len)) {
            *value = known[i].value ? known[i].value : "";
            return true;
        }
    }
    return false;
}

bool template_check(const char *template, char *unknown, size_t size)
{
    const template_vars none = {0};
    const char *value;
    for (const char *p = template; *p; p++) {
        size_t len = placeholder_length(p);
        if (len && !placeholder_value(&none, p + 1, len, &value)) {
            snprintf(unknown, size, "%.*s", (int)(len < size ? len : size - 1), p + 1);
            return false;
        }
    }
    return true;
}

char *template_render(const char *template, const template_vars *vars)
{
    strbuf raw = {0};
    const char *value;
    for (const char *p = template; *p;) {
        size_t len = placeholder_length(p);
        if (len && placeholder_value(vars, p + 1, len, &value)) {
            html_escape(&raw, value);
            p += len + 2;
        } else {
            sb_putc(&raw, *p++);
        }
    }

    strbuf out = {0};
    size_t newlines = 0;
    for (size_t i = 0; i < raw.len; i++) {
        newlines = raw.data[i] == '\n' ? newlines + 1 : 0;
        if (newlines <= 2)
            sb_putc(&out, raw.data[i]);
    }
    sb_free(&raw);
    return sb_take(&out);
}
