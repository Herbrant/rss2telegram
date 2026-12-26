#include "feed.h"

#include <libxml/entities.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/uri.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "text.h"
#include "util.h"

#define LINK_MAX_LENGTH 2048
#define NS_ATOM "http://www.w3.org/2005/Atom"
#define NS_DC "http://purl.org/dc/elements/1.1/"
#define NS_CONTENT "http://purl.org/rss/1.0/modules/content/"

static bool named(const xmlNode *node, const char *name)
{
    return node->type == XML_ELEMENT_NODE && !strcmp((const char *)node->name, name);
}

static const char *ns_of(const xmlNode *node)
{
    return node->ns && node->ns->href ? (const char *)node->ns->href : "";
}

/* First child called name, in namespace ns. */
static xmlNode *child(const xmlNode *parent, const char *ns, const char *name)
{
    for (xmlNode *node = parent->children; node; node = node->next) {
        if (named(node, name) && !strcmp(ns_of(node), ns))
            return node;
    }
    return NULL;
}

/* References to declared entities are skipped on purpose: expanding them would
 * allow "billion laughs" documents. Undeclared ones get here only if the feed
 * names an external DTD, which is not loaded: they are HTML entities, which
 * html_to_text() decodes later. */
static void collect_text(strbuf *out, const xmlNode *parent)
{
    for (const xmlNode *node = parent->children; node; node = node->next) {
        if ((node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) && node->content)
            sb_puts(out, (const char *)node->content);
        else if (node->type == XML_ELEMENT_NODE)
            collect_text(out, node);
        else if (node->type == XML_ENTITY_REF_NODE && !xmlGetDocEntity(node->doc, node->name)) {
            sb_putc(out, '&');
            sb_puts(out, (const char *)node->name);
            sb_putc(out, ';');
        }
    }
}

/* Trims the string and turns it into NULL when nothing is left. Frees s. */
static char *trimmed(char *s)
{
    static const char space[] = " \t\r\n";
    char *start = s + strspn(s, space);
    size_t len = strlen(start);
    while (len && strchr(space, start[len - 1]))
        len--;
    if (!len) {
        free(s);
        return NULL;
    }
    memmove(s, start, len);
    s[len] = '\0';
    return s;
}

static char *node_text(const xmlNode *node)
{
    if (!node)
        return NULL;
    strbuf out = {0};
    collect_text(&out, node);
    return trimmed(sb_take(&out));
}

static char *attribute(const xmlNode *node, const char *name)
{
    xmlChar *value = xmlGetNoNsProp((xmlNode *)node, (const xmlChar *)name);
    if (!value)
        return NULL;
    char *copy = trimmed(xstrdup((const char *)value));
    xmlFree(value);
    return copy;
}

/* Atom text constructs are plain text, HTML or XHTML: always return HTML. */
static char *atom_html(const xmlNode *node)
{
    if (!node)
        return NULL;
    char *type = attribute(node, "type");
    strbuf out = {0};
    if (type && !strcmp(type, "xhtml")) {
        xmlBufferPtr buffer = xmlBufferCreate();
        for (xmlNode *n = node->children; buffer && n; n = n->next)
            xmlNodeDump(buffer, node->doc, n, 0, 0);
        if (buffer && xmlBufferContent(buffer))
            sb_puts(&out, (const char *)xmlBufferContent(buffer));
        xmlBufferFree(buffer);
    } else if (type && strstr(type, "html")) {
        collect_text(&out, node);
    } else {
        char *text = node_text(node);
        html_escape(&out, text ? text : "");
        free(text);
    }
    free(type);
    return trimmed(sb_take(&out));
}

/* libxml2 refuses spaces and non-ASCII characters in URLs, common in real links. */
static xmlChar *escape_url(const char *url)
{
    return xmlURIEscapeStr((const xmlChar *)url, (const xmlChar *)";/?:@&=+$,#[]%");
}

/* The part of the feed's URL that relative links need. The rest may hold
 * credentials, which must not end up in a published link. */
static xmlChar *public_base(const char *url)
{
    strbuf out = {0};
    const char *scheme_end = strstr(url, "://");
    if (scheme_end) {
        const char *host = scheme_end + 3;
        sb_append(&out, url, (size_t)(host - url));
        for (const char *end = host + strcspn(host, "/?#"), *p = host; p < end; p++) {
            if (*p == '@')
                host = p + 1;
        }
        url = host;
    }
    sb_append(&out, url, strcspn(url, "?#"));
    xmlChar *base = escape_url(out.data);
    sb_free(&out);
    return base;
}

static xmlChar *build_uri(const char *link, const xmlChar *base)
{
    xmlChar *safe_link = escape_url(link);
    xmlChar *safe_base = escape_url((const char *)base); /* may come from xml:base */
    xmlChar *absolute = safe_link && safe_base ? xmlBuildURI(safe_link, safe_base) : NULL;
    xmlFree(safe_link);
    xmlFree(safe_base);
    return absolute;
}

/* Makes the link absolute; drops it if it is not a usable web address. */
static char *resolve_link(const xmlNode *node, char *link)
{
    if (!link)
        return NULL;
    if (!is_http_url(link)) {
        xmlChar *base = xmlNodeGetBase(node->doc, (xmlNode *)node);
        xmlChar *absolute = base ? build_uri(link, base) : NULL;
        if (absolute) {
            free(link);
            link = xstrdup((const char *)absolute);
        }
        xmlFree(base);
        xmlFree(absolute);
    }
    if (!is_http_url(link) || strlen(link) > LINK_MAX_LENGTH) {
        free(link);
        return NULL;
    }
    return link;
}

static char *atom_link(const xmlNode *entry)
{
    for (const xmlNode *node = entry->children; node; node = node->next) {
        if (!named(node, "link") || strcmp(ns_of(node), NS_ATOM) != 0)
            continue;
        char *rel = attribute(node, "rel");
        bool alternate = !rel || !strcmp(rel, "alternate");
        free(rel);
        char *link = alternate ? resolve_link(node, attribute(node, "href")) : NULL;
        if (link)
            return link;
    }
    return NULL;
}

static char *atom_author(const xmlNode *parent)
{
    const xmlNode *author = child(parent, NS_ATOM, "author");
    char *name = author ? node_text(child(author, NS_ATOM, "name")) : NULL;
    if (!name)
        return NULL;
    strbuf escaped = {0};
    html_escape(&escaped, name);
    free(name);
    return sb_take(&escaped);
}

static void parse_atom_entry(const xmlNode *entry, feed_item *item)
{
    item->id = node_text(child(entry, NS_ATOM, "id"));
    item->title = atom_html(child(entry, NS_ATOM, "title"));
    item->link = atom_link(entry);
    item->description = atom_html(child(entry, NS_ATOM, "summary"));
    if (!item->description)
        item->description = atom_html(child(entry, NS_ATOM, "content"));
    item->author = atom_author(entry);
    if (!item->author) { /* then it is the author of the feed the entry comes from */
        const xmlNode *source = child(entry, NS_ATOM, "source");
        item->author = atom_author(source ? source : entry->parent);
    }
    item->date = node_text(child(entry, NS_ATOM, "published"));
    if (!item->date)
        item->date = node_text(child(entry, NS_ATOM, "updated"));
}

static void parse_rss_item(const xmlNode *node, feed_item *item)
{
    /* Same namespace as the item itself: skips media:title and the like. */
    const char *ns = ns_of(node);
    const xmlNode *guid = child(node, ns, "guid");
    const xmlNode *link = child(node, ns, "link");
    item->id = node_text(guid);
    item->title = node_text(child(node, ns, "title"));
    if (link)
        item->link = resolve_link(link, node_text(link));
    if (!item->link && item->id && is_http_url(item->id)) {
        char *permalink = attribute(guid, "isPermaLink");
        if (!permalink || strcmp(permalink, "false") != 0)
            item->link = resolve_link(guid, xstrdup(item->id));
        free(permalink);
    }
    item->description = node_text(child(node, ns, "description"));
    if (!item->description)
        item->description = node_text(child(node, NS_CONTENT, "encoded"));
    item->author = node_text(child(node, NS_DC, "creator"));
    if (!item->author)
        item->author = node_text(child(node, ns, "author"));
    item->date = node_text(child(node, ns, "pubDate"));
    if (!item->date)
        item->date = node_text(child(node, NS_DC, "date"));
}

static void item_free(feed_item *item)
{
    free(item->id);
    free(item->title);
    free(item->link);
    free(item->description);
    free(item->author);
    free(item->date);
}

static void add_items(feed *out, const xmlNode *parent, bool atom)
{
    const char *name = atom ? "entry" : "item";
    size_t total = out->count;
    for (const xmlNode *node = parent->children; node; node = node->next)
        total += named(node, name);
    if (total == out->count)
        return;

    feed_item *items = xcalloc(total, sizeof *items);
    if (out->count)
        memcpy(items, out->items, out->count * sizeof *items);
    free(out->items);
    out->items = items;

    for (const xmlNode *node = parent->children; node; node = node->next) {
        if (!named(node, name))
            continue;
        feed_item item = {0};
        if (atom)
            parse_atom_entry(node, &item);
        else
            parse_rss_item(node, &item);
        const char *content = item.link ? item.link : item.title ? item.title : item.description;
        if (!content) {
            item_free(&item);
            continue;
        }
        if (!item.id)
            item.id = xstrdup(content);
        out->items[out->count++] = item;
    }
}

static bool is_xml_char(uint32_t c)
{
    return c == '\t' || c == '\n' || c == '\r' || (c >= 0x20 && c <= 0xD7FF) ||
           (c >= 0xE000 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0x10FFFF);
}

/* Length of the UTF-8 character at s, or 0 if it is not valid. */
static size_t utf8_char(const char *s, size_t len, uint32_t *c)
{
    static const uint32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
    unsigned char first = (unsigned char)*s;
    size_t n = first < 0x80       ? 1
               : first >> 5 == 6  ? 2
               : first >> 4 == 14 ? 3
               : first >> 3 == 30 ? 4
                                  : 0;
    if (!n || n > len)
        return 0;
    *c = n == 1 ? first : first & (0x7Fu >> n);
    for (size_t i = 1; i < n; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80)
            return 0;
        *c = *c << 6 | ((unsigned char)s[i] & 0x3F);
    }
    bool surrogate = *c >= 0xD800 && *c <= 0xDFFF;
    return *c < smallest[n] || *c > 0x10FFFF || surrogate ? 0 : n;
}

/* Length of the numeric character reference at s, or 0 if it is not one. */
static size_t char_reference(const char *s, size_t len, uint32_t *c)
{
    if (len < 4 || memcmp(s, "&#", 2) != 0)
        return 0;
    bool hex = s[2] == 'x';
    size_t start = hex ? 3 : 2;
    size_t i = start;
    *c = 0;
    for (; i < len; i++) {
        char d = s[i];
        uint32_t digit;
        if (d >= '0' && d <= '9')
            digit = (uint32_t)(d - '0');
        else if (hex && ((d >= 'a' && d <= 'f') || (d >= 'A' && d <= 'F')))
            digit = (uint32_t)((d | 0x20) - 'a' + 10);
        else
            break;
        if (*c <= 0x10FFFF) /* larger ones are illegal anyway */
            *c = *c * (hex ? 16 : 10) + digit;
    }
    return i > start && i < len && s[i] == ';' ? i + 1 : 0;
}

static bool is_utf8_document(const char *s, size_t len)
{
    if (len >= 2 && (!memcmp(s, "\xFF\xFE", 2) || !memcmp(s, "\xFE\xFF", 2)))
        return false; /* UTF-16 */
    char declaration[256];
    size_t n = len < sizeof declaration ? len : sizeof declaration - 1;
    memcpy(declaration, s, n);
    declaration[n] = '\0';
    char *end = strstr(declaration, "?>");
    if (strncmp(declaration, "<?xml", 5) != 0 || !end)
        return true;
    *end = '\0';
    const char *encoding = strstr(declaration, "encoding");
    if (!encoding)
        return true;
    encoding += strlen("encoding");
    encoding += strspn(encoding, " \t\r\n=\"'");
    return !strncasecmp(encoding, "utf-8", 5) || !strncasecmp(encoding, "utf8", 4);
}

/* Fixes the mistakes that most often make real feeds invalid XML: HTML entities
 * or bare ampersands outside CDATA, characters that XML forbids, and bytes that
 * are not UTF-8, taken as Latin-1. "&nbsp;" becomes "&amp;nbsp;", which
 * html_to_text() decodes later. */
static char *repair_xml(const char *s, size_t len, size_t *out_len)
{
    static const char *const valid[] = {"&amp;", "&lt;", "&gt;", "&quot;", "&apos;"};
    strbuf out = {0};
    bool cdata = false;
    bool utf8 = is_utf8_document(s, len);
    for (size_t i = 0; i < len;) {
        unsigned char byte = (unsigned char)s[i];
        uint32_t c = byte;
        size_t size = utf8 ? utf8_char(s + i, len - i, &c) : 1;
        if (!size) {
            if (byte < 0xA0) { /* a control character in Latin-1 */
                sb_puts(&out, "\xEF\xBF\xBD");
            } else {
                sb_putc(&out, (char)(0xC0 | byte >> 6));
                sb_putc(&out, (char)(0x80 | (byte & 0x3F)));
            }
            i++;
            continue;
        }
        if (!is_xml_char(c)) {
            i += size;
            continue;
        }
        if (!cdata && len - i >= 9 && !memcmp(s + i, "<![CDATA[", 9))
            cdata = true;
        else if (cdata && len - i >= 3 && !memcmp(s + i, "]]>", 3))
            cdata = false;
        if (c == '&' && !cdata) {
            size_t reference = char_reference(s + i, len - i, &c);
            if (reference && !is_xml_char(c)) {
                i += reference;
                continue;
            }
            bool known = reference > 0;
            for (size_t k = 0; k < sizeof valid / sizeof *valid; k++) {
                size_t n = strlen(valid[k]);
                known = known || (len - i >= n && !memcmp(s + i, valid[k], n));
            }
            sb_puts(&out, known ? "&" : "&amp;");
        } else {
            sb_append(&out, s + i, size);
        }
        i += size;
    }
    *out_len = out.len;
    return sb_take(&out);
}

/* Whitespace is illegal before <?xml, but common, even after a byte order mark. */
static void skip_leading_space(const char **data, size_t *len)
{
    while (*len) {
        size_t n = 0;
        if (**data && strchr(" \t\r\n", **data))
            n = 1;
        else if (*len > 3 && !memcmp(*data, "\xEF\xBB\xBF", 3) && (*data)[3] != '<')
            n = 3;
        if (!n)
            return;
        *data += n;
        *len -= n;
    }
}

static xmlDocPtr read_xml(const char *data, size_t len, const char *base_url)
{
    /* No XML_PARSE_RECOVER: a truncated feed must fail, not lose items. */
    return xmlReadMemory(data, (int)len, base_url, NULL,
                         XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
}

void feed_init(void)
{
#ifndef __APPLE__ /* its libxml2 refuses custom allocators */
    /* Otherwise a failed allocation in libxml2 would look like missing content,
     * and the item would be recorded without being published. */
    xmlMemSetup(free, xmalloc, xrealloc, xstrdup);
#endif
    xmlInitParser();
}

bool feed_parse(const char *data, size_t len, const char *base_url, feed *out)
{
    *out = (feed){0};
    skip_leading_space(&data, &len);
    if (!len || len > INT_MAX / 2) {
        log_error("The feed is empty or too large");
        return false;
    }

    xmlChar *base = public_base(base_url);
    xmlDocPtr doc = read_xml(data, len, (const char *)base);
    if (!doc) {
        size_t repaired_len;
        char *repaired = repair_xml(data, len, &repaired_len);
        if (repaired_len <= INT_MAX)
            doc = read_xml(repaired, repaired_len, (const char *)base);
        free(repaired);
    }
    xmlFree(base);
    const xmlNode *root = doc ? xmlDocGetRootElement(doc) : NULL;
    bool ok = true;
    if (!root) {
        log_error("The feed is not valid XML");
        ok = false;
    } else if (named(root, "feed") && !strcmp(ns_of(root), NS_ATOM)) {
        out->title = atom_html(child(root, NS_ATOM, "title"));
        add_items(out, root, true);
    } else if (named(root, "rss") || named(root, "RDF")) {
        for (const xmlNode *node = root->children; node; node = node->next) {
            if (!named(node, "channel"))
                continue;
            if (!out->title)
                out->title = node_text(child(node, ns_of(node), "title"));
            add_items(out, node, false);
        }
        add_items(out, root, false); /* RSS 1.0 items are siblings of channel */
    } else {
        log_error("The document is not an RSS or Atom feed (root element <%s>)",
                  (const char *)root->name);
        ok = false;
    }
    xmlFreeDoc(doc);
    return ok;
}

void feed_free(feed *f)
{
    for (size_t i = 0; i < f->count; i++)
        item_free(&f->items[i]);
    free(f->items);
    free(f->title);
    *f = (feed){0};
}
