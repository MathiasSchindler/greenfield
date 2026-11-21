#include "convert.h"

enum { DEPTH = 32, NS_LIMIT = 64 };
enum { UNKNOWN, RDF, GND, OWL, FOAF, SKOS, TERMS, DESCRIBED, RELATION, DNB, DCAT };
static const char *const urls[] = {
    "", "http://www.w3.org/1999/02/22-rdf-syntax-ns#", "https://d-nb.info/standards/elementset/gnd#",
    "http://www.w3.org/2002/07/owl#", "http://xmlns.com/foaf/0.1/", "http://www.w3.org/2004/02/skos/core#",
    "http://purl.org/dc/terms/", "http://www.w3.org/2007/05/powder-s#",
    "https://d-nb.info/standards/elementset/agrelon#", "https://d-nb.info/standards/elementset/dnb#", "http://www.w3.org/ns/dcat#",
};
static u8 input_xml[128 * KiB];
static usize pos, size;
static struct Namespace { char prefix[GND_NAME]; usize len; u32 kind, depth; } namespaces[NS_LIMIT];
static u32 depth, ns_count;
static struct Element {
    char name[GND_NAME];
    char key[GND_NAME];
    u32 ns;
} stack[DEPTH];
static char value[GND_VALUE], about[GND_VALUE], resource[GND_VALUE], attr[GND_VALUE];
static usize num, value_size;
static bool root, done, record_open;

static int current(void) {
    if (pos == size) {
        size = gzip_read(input_xml, sizeof input_xml);
        pos = 0;
        if (!size) return -1;
    }
    return input_xml[pos];
}

static int get(void) {
    int ch = current();
    if (ch >= 0) pos++;
    return ch;
}

static bool white(int c) { return c == 32 || c == 9 || c == 10 || c == 13; }
static bool letter(int c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
static bool digit(int c) { return c >= '0' && c <= '9'; }
static void spaces(void) { while (white(current())) pos++; }
static void expect(int ch) { if (get() != ch) conversion_error("invalid RDF/XML token"); }

static void tag_name(char out[GND_NAME]) {
    usize n = 0;
    int ch = current();
    if (!(letter(ch) || ch == '_')) conversion_error("invalid RDF/XML name");
    while (letter(ch) || digit(ch) || ch == '_' || ch == ':' || ch == '-' || ch == '.') {
        if (n + 1 == GND_NAME) conversion_error("RDF/XML name is too long");
        out[n++] = (char)get();
        ch = current();
    }
    out[n] = 0;
}

static bool begins(const char *text, const char *prefix) {
    while (*prefix) if (*text++ != *prefix++) return false;
    return true;
}

static const char *local(const char *name) {
    for (const char *p = name; *p; p++) if (*p == ':') return p + 1;
    return name;
}

static u32 ns_of(const char *name, bool attribute) {
    usize n = (usize)(local(name) - name);
    if (!n && attribute) return UNKNOWN;
    if (n) n--;
    for (u32 j = ns_count; j; j--) {
        const struct Namespace *ns = &namespaces[j - 1];
        if (ns->len == n && !memcmp(ns->prefix, name, n)) return ns->kind;
    }
    return UNKNOWN;
}

static void namespace(const char *prefix, const char *url) {
    if (ns_count == NS_LIMIT) conversion_error("too many XML namespaces");
    u32 kind = 0;
    for (u32 i = 1; i < sizeof urls / sizeof urls[0]; i++)
        if (text_equal(urls[i], url)) { kind = i; break; }
    if (text_equal(url, "http://d-nb.info/standards/elementset/gnd#")) kind = GND;
    struct Namespace *ns = &namespaces[ns_count++];
    ns->len = str_len(prefix);
    memcpy(ns->prefix, prefix, ns->len + 1);
    ns->kind = kind;
    ns->depth = depth;
}

static void append(char *out, usize *len, int ch) {
    if (*len + 1 >= GND_VALUE) conversion_error("RDF/XML field too long");
    out[(*len)++] = (char)ch;
}

static void entity(char *out, usize *len) {
    char name[16];
    usize n = 0;
    int ch;
    while ((ch = get()) != ';') {
        if (ch < 0 || n + 1 == sizeof name) conversion_error("invalid XML entity");
        name[n++] = (char)ch;
    }
    name[n] = 0;
    if (text_equal(name, "amp")) ch = '&';
    else if (text_equal(name, "lt")) ch = '<';
    else if (text_equal(name, "gt")) ch = '>';
    else if (text_equal(name, "quot")) ch = '"';
    else if (text_equal(name, "apos")) ch = '\'';
    else if (n > 1 && name[0] == '#') {
        u32 point = 0, radix = name[1] == 'x' ? 16 : 10;
        usize i = radix == 16 ? 2 : 1;
        if (i == n) conversion_error("empty numeric XML entity");
        for (; i < n; i++) {
            int c = name[i];
            u32 v = digit(c) ? (u32)(c - '0') :
                c >= 'a' && c <= 'f' ? (u32)(c - 'a' + 10) :
                c >= 'A' && c <= 'F' ? (u32)(c - 'A' + 10) : 16;
            if (v >= radix || point > (0x10ffff - v) / radix) conversion_error("invalid numeric XML entity");
            point = point * radix + v;
        }
        if ((point < 32 && !white((int)point)) || (point >= 0xd800 && point <= 0xdfff) ||
            point == 0xfffe || point == 0xffff) conversion_error("invalid XML character");
        if (point < 128) append(out, len, (int)point);
        else {
            if (point >= 0x10000) {
                append(out, len, (int)(0xf0 | (point >> 18)));
                append(out, len, (int)(0x80 | ((point >> 12) & 63)));
            } else if (point >= 0x800) append(out, len, (int)(0xe0 | (point >> 12)));
            else append(out, len, (int)(0xc0 | (point >> 6)));
            if (point >= 0x800) append(out, len, (int)(0x80 | ((point >> 6) & 63)));
            append(out, len, (int)(0x80 | (point & 63)));
        }
        return;
    } else conversion_error("unknown XML entity (DTDs are not accepted)");
    append(out, len, ch);
}

static void attribute(char *out) {
    int quote = get(), ch;
    if (quote != '"' && quote != '\'') conversion_error("unquoted XML attribute");
    usize len = 0;
    while ((ch = get()) != quote) {
        if (ch < 0 || ch == '<' || (ch < 32 && !white(ch))) conversion_error("invalid XML attribute");
        if (ch == '&') entity(out, &len);
        else append(out, &len, ch);
    }
    out[len] = 0;
}

static void property(char *key, u32 ns, const char *name) {
    if (ns == GND) memcpy(key, name, str_len(name) + 1);
    else if (ns == RDF && text_equal(name, "type")) memcpy(key, "type", 5);
    else if (ns == OWL && text_equal(name, "sameAs")) memcpy(key, "sameAs", 7);
    else if (ns == FOAF && text_equal(name, "page")) memcpy(key, "page", 5);
    else if (ns == SKOS && (text_equal(name, "exactMatch") || text_equal(name, "closeMatch")))
        memcpy(key, name, str_len(name) + 1);
    else if (ns == RELATION && begins(name, "has")) memcpy(key, name, str_len(name) + 1);
}

static bool start(void) {
    if (done || depth == DEPTH) conversion_error("invalid RDF/XML nesting");
    struct Element *element = &stack[depth];
    element->key[0] = 0;
    tag_name(element->name);
    about[0] = resource[0] = 0;
    struct Attr { char name[GND_NAME]; char value[GND_NAME * 8]; };
    static struct Attr candidates[16];
    u32 attrs = 0;
    spaces();
    while (letter(current()) || current() == '_') {
        char name[GND_NAME];
        tag_name(name);
        spaces();
        expect('=');
        spaces();
        attribute(attr);
        if (text_equal(name, "xmlns") || begins(name, "xmlns:"))
            namespace(name[5] ? name + 6 : "", attr);
        else if (text_equal(local(name), "about") || text_equal(local(name), "resource")) {
            if (attrs == 16 || str_len(attr) >= sizeof candidates[0].value)
                conversion_error("too many or too long RDF link attributes");
            memcpy(candidates[attrs].name, name, str_len(name) + 1);
            memcpy(candidates[attrs++].value, attr, str_len(attr) + 1);
        }
        spaces();
    }
    for (u32 i = 0; i < attrs; i++) {
        const struct Attr *a = &candidates[i];
        if (ns_of(a->name, true) != RDF) continue;
        char *out = text_equal(local(a->name), "about") ? about : resource;
        memcpy(out, a->value, str_len(a->value) + 1);
    }
    bool empty = current() == '/';
    if (empty) get();
    expect('>');
    const char *name = local(element->name);
    element->ns = ns_of(element->name, false);
    if (!depth) {
        if (root || element->ns != RDF || !text_equal(name, "RDF")) conversion_error("expected rdf:RDF root");
        root = true;
    } else if (depth == 1) {
        const char *id = begins(about, "https://d-nb.info/gnd/") ? about + sizeof "https://d-nb.info/gnd/" - 1 :
                         begins(about, "http://d-nb.info/gnd/") ? about + sizeof "http://d-nb.info/gnd/" - 1 : "";
        usize len = str_len(id);
        bool valid = len && len <= 16 && digit(*id);
        for (usize i = 0; valid && i < len; i++)
            if (!(digit(id[i]) || id[i] == '-' || id[i] == 'X')) valid = false;
        if (valid) {
            index_record(id);
            record_open = true;
            if (element->ns == GND) index_property("type", name, false);
        }
    } else if (record_open) {
        if (depth == 2) property(element->key, element->ns, name);
        else if (depth == 4 && stack[2].ns == DESCRIBED &&
                 (element->ns == TERMS || element->ns == DNB || element->ns == DCAT || element->ns == GND))
            memcpy(element->key, name, str_len(name) + 1);
        else if (depth == 4 && begins(local(stack[2].name), "fullerFormOfName") && element->ns == GND &&
                 (text_equal(name, "forename") || text_equal(name, "surname")))
            memcpy(element->key, name, str_len(name) + 1);
        else if (depth == 4 && element->ns == RDF && name[0] == '_' && resource[0])
            memcpy(element->key, stack[2].key, str_len(stack[2].key) + 1);
        if (element->key[0] && resource[0]) {
            index_property(element->key, resource, true);
            if (depth != 2) element->key[0] = 0;
        }
    }
    depth++;
    return empty;
}

static void finish(void) {
    struct Element *element = &stack[--depth];
    if (record_open && element->key[0] && value_size) {
        usize lo = 0;
        while (lo < value_size && white(value[lo])) lo++;
        while (value_size > lo && white(value[value_size - 1])) value_size--;
        value[value_size] = 0;
        if (value_size > lo) index_property(element->key, value + lo, false);
    }
    while (ns_count && namespaces[ns_count - 1].depth == depth) ns_count--;
    if (depth == 1 && record_open) {
        index_end_record();
        record_open = false;
        num++;
    }
    if (!depth) done = true;
}

static void skip_until(int a, int b, int c, bool capture) {
    int x = -1, y = -1, ch;
    while ((ch = get()) >= 0) {
        if (c < 0 ? y == a && ch == b : x == a && y == b && ch == c) {
            if (capture) value_size -= 2;
            return;
        }
        if (capture) append(value, &value_size, ch);
        x = y;
        y = ch;
    }
    conversion_error("unterminated XML construct");
}

void rdf_read(usize limit) {
    while (current() >= 0) {
        if (current() != '<') {
            int ch = get();
            if (!depth && !white(ch)) conversion_error("text outside RDF/XML root");
            if (depth && stack[depth - 1].key[0]) {
                if (ch == '&') entity(value, &value_size);
                else append(value, &value_size, ch);
            }
            continue;
        }
        get();
        if (current() == '?') {
            get();
            skip_until('?', '>', -1, false);
        } else if (current() == '!') {
            get();
            if (current() == '-') { expect('-'); expect('-'); skip_until('-', '-', '>', false); }
            else if (current() == '[' && depth) {
                for (const char *p = "[CDATA["; *p; p++) expect(*p);
                skip_until(']', ']', '>', stack[depth - 1].key[0] != 0);
            } else conversion_error("DTD or unsupported XML declaration");
        } else if (current() == '/') {
            get();
            char name[GND_NAME];
            tag_name(name);
            spaces();
            expect('>');
            if (!depth || !text_equal(stack[depth - 1].name, name)) conversion_error("mismatched RDF/XML end tag");
            finish();
            value_size = 0;
            if (limit && num == limit) { index_finish(true); return; }
        } else {
            value_size = 0;
            if (start()) {
                finish();
                if (limit && num == limit) { index_finish(true); return; }
            }
        }
    }
    if (!done || depth || !num) conversion_error("incomplete or empty RDF/XML");
    index_finish(false);
}
