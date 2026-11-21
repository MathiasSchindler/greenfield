#include "service.h"

#define W(s) append(w, STR(s))

void append(Writer *w, Str data) {
    if (w->full || data.n > w->cap - w->len) { w->full = true; return; }
    if (data.n) memcpy(w->bytes + w->len, data.p, data.n);
    w->len += data.n;
}

void number(Writer *w, u64 n) {
    char digits[20];
    usize start = sizeof digits;
    do { digits[--start] = (char)('0' + n % 10); n /= 10; } while (n);
    append(w, (Str){digits + start, sizeof digits - start});
}

static void escaped(Writer *w, Str text, bool json) {
    static const char hex[] = "0123456789abcdef";
    for (usize pos = 0; pos < text.n && !w->full;) {
        usize end = pos;
        if (json) {
            while (end < text.n) {
                u8 ch = (u8)text.p[end];
                if (ch < 32 || ch >= 128 || ch == '"' || ch == '\\') break;
                end++;
            }
        } else {
            while (end < text.n) {
                u8 ch = (u8)text.p[end];
                if (ch >= 128 || ch == '&' || ch == '<' || ch == '>' || ch == '"' || ch == '\'') break;
                end++;
            }
        }
        // The last ASCII character can compose with a following non-ASCII mark.
        if (end > pos && end < text.n && (u8)text.p[end] >= 128) end--;
        if (end > pos) {
            append(w, (Str){text.p + pos, end - pos});
            pos = end;
            continue;
        }
        u32 point = gnd_compose(text, &pos);
        if (json && (point == '"' || point == '\\')) {
            char pair[] = {'\\', (char)point};
            append(w, (Str){pair, 2});
        } else if (json && point < 32) {
            char control[] = {'\\', 'u', '0', '0', hex[point >> 4], hex[point & 15]};
            append(w, (Str){control, sizeof control});
        } else if (!json && point == '&') W("&amp;");
        else if (!json && point == '<') W("&lt;");
        else if (!json && point == '>') W("&gt;");
        else if (!json && point == '"') W("&quot;");
        else if (!json && point == '\'') W("&#39;");
        else {
            char bytes[4];
            usize len = gnd_encode(point, bytes);
            append(w, (Str){bytes, len});
        }
    }
}

void json_string(Writer *w, Str text) { W("\""); escaped(w, text, true); W("\""); }
void html_text(Writer *w, Str text) { escaped(w, text, false); }

static Str label(const Record *record, Str id) { return record->label.n ? record->label : id; }

static bool selected(Str key, Str selector) {
    return equal(key, selector) || ((equal(selector, STR("preferredNameFor")) ||
           equal(selector, STR("variantNameFor"))) && begins(key, selector));
}

static void array(Writer *w, const Record *record, Str key) {
    bool comma = false;
    W("[");
    for (u32 i = 0; i < record->count; i++) {
        const Property *field = &record->fields[i];
        if (!selected(field->key, key)) continue;
        if (comma) W(",");
        json_string(w, field->value);
        comma = true;
    }
    W("]");
}

void record_json(Writer *w, const Record *record, bool detail) {
    char id_bytes[16];
    Str id = id_write(record->id, id_bytes);
    W("{\"id\":"); json_string(w, id);
    W(",\"label\":"); json_string(w, label(record, id));
    W(",\"types\":"); array(w, record, STR("type"));
    W(",\"source\":\"https://d-nb.info/gnd/"); append(w, id); W("\"");
    if (detail) {
        W(",\"preferredNames\":"); array(w, record, STR("preferredNameFor"));
        W(",\"variantNames\":"); array(w, record, STR("variantNameFor"));
        W(",\"properties\":[");
        bool comma = false;
        for (u32 i = 0; i < record->count; i++) {
            const Property *f = &record->fields[i];
            if (equal(f->key, STR("type")) || begins(f->key, STR("preferredNameFor")) ||
                begins(f->key, STR("variantNameFor"))) continue;
            if (comma) W(",");
            comma = true;
            W("{\"key\":"); json_string(w, f->key);
            W(",\"value\":"); json_string(w, f->value);
            W(",\"resource\":"); append(w, f->resource ? STR("true") : STR("false"));
            if (f->target) {
                char target[16];
                W(",\"target\":"); json_string(w, id_write(f->target, target));
            }
            if (f->target_label.n) { W(",\"label\":"); json_string(w, f->target_label); }
            W("}");
        }
        W("]");
    }
    W("}");
}

void page_begin(Writer *w, const Index *idx, Str title) {
    W("<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
      "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\"><title>");
    if (title.n) { html_text(w, title); W(" · "); }
    W("GND search</title><link rel=\"stylesheet\" href=\"/style.css\"></head><body>"
      "<nav class=\"shell\"><a class=\"wordmark\" href=\"/\">GND <span>Authority search</span></a><span>");
    number(w, idx->count);
    W(" records");
    if (idx->partial) W(" (sample)");
    W("</span></nav><main class=\"shell\">");
}

void page_end(Writer *w) {
    W("</main><footer class=\"shell\"><p>Independent prototype. Data: "
      "<a href=\"https://www.dnb.de/EN/Professionell/Metadatendienste/metadatendienste_node.html\">"
      "German National Library</a> (<a href=\"https://creativecommons.org/publicdomain/zero/1.0/\">CC0</a>)."
      "</p></footer></body></html>");
}

void page_form(Writer *w, const Query *query) {
    W("<header class=\"hero search-panel\"><h1>Find an authority record</h1>"
      "<form method=\"get\" action=\"/\" class=\"search\"><label for=\"q\">Name or GND ID</label>"
      "<input id=\"q\" name=\"q\" type=\"search\" value=\"");
    html_text(w, query->text);
    W("\" maxlength=\"160\" required><button class=\"button\">Search</button>"
      "<label class=\"prefix\"><input name=\"prefix\" type=\"checkbox\" value=\"1\"");
    if (query->prefix) W(" checked");
    W("> Match a prefix on the final term</label></form></header>");
}

static Str type_label(Str type) {
    if (equal(type, STR("DifferentiatedPerson"))) return STR("Person");
    if (equal(type, STR("UndifferentiatedPerson"))) return STR("Undifferentiated person");
    if (equal(type, STR("CorporateBody"))) return STR("Organization");
    if (equal(type, STR("PlaceOrGeographicName"))) return STR("Place");
    if (equal(type, STR("SubjectHeading"))) return STR("Subject");
    if (equal(type, STR("ConferenceOrEvent"))) return STR("Event");
    return type;
}

void page_hit(Writer *w, const Record *record) {
    char bytes[16];
    Str id = id_write(record->id, bytes);
    W("<li><a href=\"/record/"); append(w, id); W("\">");
    html_text(w, label(record, id)); W("</a><small>"); append(w, id);
    for (u32 i = 0; i < record->count; i++) if (equal(record->fields[i].key, STR("type"))) {
        W(" · "); html_text(w, type_label(record->fields[i].value));
    }
    W("</small></li>");
}

static bool url_char(u8 ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~';
}

void page_next(Writer *w, const Query *query, u32 next) {
    static const char hex[] = "0123456789ABCDEF";
    W("<p><a class=\"button secondary\" href=\"/?q=");
    for (usize i = 0; i < query->text.n; i++) {
        u8 ch = (u8)query->text.p[i];
        if (url_char(ch)) append(w, (Str){query->text.p + i, 1});
        else {
            char bytes[] = {'%', hex[ch >> 4], hex[ch & 15]};
            append(w, (Str){bytes, 3});
        }
    }
    W("&amp;prefix="); number(w, query->prefix); W("&amp;after="); number(w, next);
    W("&amp;limit="); number(w, query->limit); W("\">Next page →</a></p>");
}

static bool http_url(Str value) {
    usize start = begins(value, STR("https://")) ? 8u : begins(value, STR("http://")) ? 7u : 0;
    if (!start || start == value.n || value.p[start] == '/') return false;
    bool host = true;
    for (usize i = start; i < value.n; i++) {
        u8 ch = (u8)value.p[i];
        if (ch <= 32 || ch == '\\' || (host && ch == '@')) return false;
        if (ch == '/' || ch == '?' || ch == '#') host = false;
    }
    return true;
}

static Str fragment(Str text) {
    for (usize i = text.n; i; i--) if (text.p[i - 1] == '#') return drop(text, i);
    return text;
}

static Str reference_name(Str text) {
    if (begins(text, STR("https://de.wikipedia.org/"))) return STR("Wikipedia (German)");
    if (begins(text, STR("https://isni.org/"))) return STR("ISNI");
    if (begins(text, STR("https://dbpedia.org/"))) return STR("DBpedia");
    if (begins(text, STR("http://viaf.org/")) || begins(text, STR("https://viaf.org/"))) return STR("VIAF");
    if (begins(text, STR("http://www.wikidata.org/")) ||
        begins(text, STR("https://www.wikidata.org/"))) return STR("Wikidata");
    if (begins(text, STR("http://id.loc.gov/")) || begins(text, STR("https://id.loc.gov/")))
        return STR("Library of Congress");
    return text;
}

static void value(Writer *w, const Property *field) {
    if (field->target && field->target_label.n) {
        char target[16];
        W("<a href=\"/record/"); append(w, id_write(field->target, target));
        W("\">"); html_text(w, field->target_label); W("</a>");
    } else if (equal(field->key, STR("geographicAreaCode")) ||
               equal(field->key, STR("gndSubjectCategory")) || equal(field->key, STR("gender"))) {
        html_text(w, fragment(field->value));
    } else if (field->resource && http_url(field->value)) {
        W("<a href=\""); html_text(w, field->value); W("\">");
        if (equal(field->key, STR("license")) && (equal(field->value, STR("http://creativecommons.org/publicdomain/zero/1.0/")) ||
            equal(field->value, STR("https://creativecommons.org/publicdomain/zero/1.0/")))) W("CC0 1.0");
        else if (equal(field->key, STR("sameAs")) || equal(field->key, STR("page")) ||
                 equal(field->key, STR("exactMatch")) || equal(field->key, STR("closeMatch")))
            html_text(w, reference_name(field->value));
        else html_text(w, field->value);
        W("</a>");
    } else html_text(w, field->value);
}

typedef struct Field { Str key, label; } Field;
static const Field life[] = {
    {STR("dateOfBirth"), STR("Born")}, {STR("dateOfDeath"), STR("Died")},
    {STR("placeOfBirth"), STR("Birthplace")}, {STR("placeOfDeath"), STR("Place of death")},
    {STR("professionOrOccupation"), STR("Occupation")}, {STR("functionOrRole"), STR("Role")},
    {STR("academicDegree"), STR("Academic degree")}, {STR("gender"), STR("Gender")},
    {STR("dateOfEstablishment"), STR("Established")}, {STR("dateOfTermination"), STR("Dissolved")},
    {STR("dateOfProduction"), STR("Produced")}, {STR("dateOfConferenceOrEvent"), STR("Event date")},
};
static const Field related[] = {
    {STR("affiliation"), STR("Affiliations")}, {STR("hasParent"), STR("Parents")}, {STR("hasSpouse"), STR("Spouses")},
    {STR("hasChild"), STR("Children")}, {STR("familialRelationship"), STR("Family")},
    {STR("placeOfActivity"), STR("Places of activity")}, {STR("relatedPerson"), STR("Related people")},
    {STR("author"), STR("Authors")}, {STR("broaderTermGeneric"), STR("Broader concept")},
    {STR("narrowerTermGeneric"), STR("Narrower concept")}, {STR("precedingCorporateBody"), STR("Predecessor")},
    {STR("succeedingCorporateBody"), STR("Successor")},
};
static const Field metadata[] = {
    {STR("geographicAreaCode"), STR("Geographic area")}, {STR("gndSubjectCategory"), STR("GND subject category")},
    {STR("oldAuthorityNumber"), STR("Previous identifiers")}, {STR("created"), STR("Record created")},
    {STR("modified"), STR("Last updated")}, {STR("creator"), STR("Cataloging agency")},
    {STR("maintainer"), STR("Maintainer")}, {STR("license"), STR("License")},
    {STR("descriptionLevel"), STR("Description level")},
};

static Str get(const Record *record, Str key) {
    for (u32 i = 0; i < record->count; i++)
        if (equal(record->fields[i].key, key)) return record->fields[i].value;
    return (Str){0};
}

static bool known_family(const Record *r, const Property *p) {
    if (!equal(p->key, STR("familialRelationship"))) return false;
    for (u32 i = 0; i < r->count; i++) {
        const Property *other = &r->fields[i];
        if ((equal(other->key, STR("hasParent")) || equal(other->key, STR("hasSpouse")) ||
             equal(other->key, STR("hasChild"))) && equal(p->value, other->value)) return true;
    }
    return false;
}

static void section(Writer *w, const Record *r, Str name, const Field *fields, usize n, bool *seen) {
    bool open = false;
    for (usize k = 0; k < n; k++) {
        bool row = false;
        for (u32 i = 0; i < r->count; i++) {
            const Property *p = &r->fields[i];
            if (!equal(p->key, fields[k].key)) continue;
            seen[i] = true;
            if (known_family(r, p)) continue;
            if (!open) {
                W("<section class=\"card\"><h2>"); append(w, name); W("</h2><dl>");
                open = true;
            }
            if (!row) {
                W("<div><dt>"); append(w, fields[k].label); W("</dt><dd>");
            } else W(" <span class=\"separator\">·</span> ");
            row = true;
            value(w, p);
        }
        if (row) W("</dd></div>");
    }
    if (open) W("</dl></section>");
}

static bool external(Str key) {
    return equal(key, STR("sameAs")) || equal(key, STR("page")) ||
        equal(key, STR("exactMatch")) || equal(key, STR("closeMatch"));
}

void page_record(Writer *w, const Record *r) {
    char bytes[16];
    Str id = id_write(r->id, bytes);
    Str born = get(r, STR("dateOfBirth")), died = get(r, STR("dateOfDeath"));
    W("<p class=\"breadcrumb\"><a href=\"/\">← Back to search</a></p><article>"
      "<header class=\"hero\"><p class=\"eyebrow\">Authority record <span>GND ");
    append(w, id); W("</span></p><h1>"); html_text(w, label(r, id)); W("</h1><p class=\"meta\">");
    bool seen[MAX_PROPERTIES] = {0};
    for (u32 i = 0; i < r->count; i++) if (equal(r->fields[i].key, STR("type"))) {
        seen[i] = true;
        W("<span class=\"tag\">"); html_text(w, type_label(r->fields[i].value)); W("</span>");
    }
    if (born.n == 10 && died.n == 10 && born.p[4] == '-' && died.p[4] == '-') {
        W("<span class=\"dates\">"); html_text(w, (Str){born.p, 4}); W(" – ");
        html_text(w, (Str){died.p, 4}); W("</span>");
    }
    W("</p><div class=\"actions\"><a href=\"https://d-nb.info/gnd/");
    append(w, id); W("\">View original at DNB ↗</a><a href=\"/api/record/");
    append(w, id); W("\">JSON record</a></div></header><div class=\"record-body\">");
    bool open = false;
    for (u32 i = 0; i < r->count; i++) if (equal(r->fields[i].key, STR("biographicalOrHistoricalInformation"))) {
        seen[i] = true;
        if (!open) W("<section class=\"card overview\"><h2>Biography &amp; history</h2>");
        open = true;
        W("<p class=\"prose\">"); html_text(w, r->fields[i].value); W("</p>");
    }
    if (open) W("</section>");
    section(w, r, STR("Life and work"), life, sizeof life / sizeof life[0], seen);
    section(w, r, STR("Related authorities"), related, sizeof related / sizeof related[0], seen);
    section(w, r, STR("Record metadata"), metadata, sizeof metadata / sizeof metadata[0], seen);
    for (u32 mode = 0; mode < 2; mode++) {
        open = false;
        for (u32 i = 0; i < r->count; i++) {
            const Property *p = &r->fields[i];
            if (mode ? !external(p->key) : !begins(p->key, STR("preferredNameFor")) &&
                !begins(p->key, STR("variantNameFor"))) continue;
            seen[i] = true;
            if (!mode && equal(p->value, r->label)) continue;
            if (!open) append(w, mode ? STR("<section class=\"card\"><h2>External references</h2><ul class=\"links\">") :
                STR("<section class=\"card\"><h2>Other names</h2><ul class=\"plain\">"));
            open = true;
            W("<li>"); value(w, p); W("</li>");
        }
        if (open) W("</ul></section>");
    }
    open = false;
    for (u32 i = 0; i < r->count; i++) if (!seen[i]) {
        if (!open) W("<details class=\"card\"><summary>Additional RDF properties</summary><dl>");
        open = true;
        W("<div><dt>"); html_text(w, r->fields[i].key); W("</dt><dd>");
        value(w, &r->fields[i]); W("</dd></div>");
    }
    if (open) W("</dl></details>");
    W("</div></article>");
}
