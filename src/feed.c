#include "feed.h"

#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/uri.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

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

/* Entity references are skipped on purpose: expanding them would allow
 * "billion laughs" documents. */
static void collect_text(strbuf *out, const xmlNode *parent)
{
    for (const xmlNode *node = parent->children; node; node = node->next) {
        if ((node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) && node->content)
            sb_puts(out, (const char *)node->content);
        else if (node->type == XML_ELEMENT_NODE)
            collect_text(out, node);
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

/* Makes the link absolute; drops it if it is not a usable web address. */
static char *resolve_link(const xmlNode *node, char *link)
{
    if (!link)
        return NULL;
    if (!is_http_url(link)) {
        xmlChar *base = xmlNodeGetBase(node->doc, (xmlNode *)node);
        xmlChar *absolute = base ? xmlBuildURI((const xmlChar *)link, base) : NULL;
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

static void parse_atom_entry(const xmlNode *entry, feed_item *item)
{
    item->id = node_text(child(entry, NS_ATOM, "id"));
    item->title = atom_html(child(entry, NS_ATOM, "title"));
    item->link = atom_link(entry);
    item->description = atom_html(child(entry, NS_ATOM, "summary"));
    if (!item->description)
        item->description = atom_html(child(entry, NS_ATOM, "content"));
    const xmlNode *author = child(entry, NS_ATOM, "author");
    if (author)
        author = child(author, NS_ATOM, "name");
    if (author) {
        char *name = node_text(author);
        strbuf escaped = {0};
        html_escape(&escaped, name ? name : "");
        free(name);
        item->author = trimmed(sb_take(&escaped));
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

/* Fixes the two mistakes that most often make real feeds invalid XML: HTML
 * entities or bare ampersands outside CDATA, and stray control characters.
 * "&nbsp;" becomes "&amp;nbsp;", which html_to_text() decodes later. */
static char *repair_xml(const char *s, size_t len, size_t *out_len)
{
    static const char *const valid[] = {"&amp;", "&lt;", "&gt;", "&quot;", "&apos;", "&#"};
    strbuf out = {0};
    bool cdata = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 && c != '\t' && c != '\n' && c != '\r')
            continue;
        if (!cdata && len - i >= 9 && !memcmp(s + i, "<![CDATA[", 9))
            cdata = true;
        else if (cdata && len - i >= 3 && !memcmp(s + i, "]]>", 3))
            cdata = false;
        sb_putc(&out, s[i]);
        if (c != '&' || cdata)
            continue;
        bool known = false;
        for (size_t k = 0; k < sizeof valid / sizeof *valid; k++) {
            size_t n = strlen(valid[k]);
            known = known || (len - i >= n && !memcmp(s + i, valid[k], n));
        }
        if (!known)
            sb_puts(&out, "amp;");
    }
    *out_len = out.len;
    return sb_take(&out);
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
    while (len && strchr(" \t\r\n", *data) && *data) /* illegal before <?xml, but common */
        data++, len--;
    if (!len || len > INT_MAX / 2) {
        log_error("The feed is empty or too large");
        return false;
    }

    xmlDocPtr doc = read_xml(data, len, base_url);
    if (!doc) {
        size_t repaired_len;
        char *repaired = repair_xml(data, len, &repaired_len);
        if (repaired_len <= INT_MAX)
            doc = read_xml(repaired, repaired_len, base_url);
        free(repaired);
    }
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
