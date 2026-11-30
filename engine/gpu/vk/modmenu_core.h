// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

/* The Insert menu's Mods tab, the part with no Vulkan, no ImGui and no operating system: what to say to the mod manager's core and how to
   read what it answers (the contract: C:\OOT\pc3050s-out\mod-manager-cli.md, docs/mod-manager-cli.md in the tree).

   The answers are UNTRUSTED: the names and the descriptions of a mod come from a web site. So
     - the JSON reader is strict (RFC 8259, nothing else: no comments, no trailing commas, no NaN) and bounded (bytes, depth, nodes, the length of a
       string, the items of a list); anything else is "the answer is broken", one plain line, nothing of it used;
     - every string that is drawn goes through reduce(): UTF-8 decoded, then ONLY the printable ASCII characters U+0020 to U+007E are kept (the
       menu's font draws those and nothing is assumed of the rest); a control character is a space, any other character is '?', one for a
       character; the text is cut to the room of its row ending with "...";
     - no format string is ever built from an answer (the drawing passes text as "%s" or to ImGui's text calls as data);
     - a number is read with a range (num()), a value outside it is the default.
   tests/modmenu_core_test.cpp checks it all, tests/test_modmenu_core.py runs that. */
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace modmenu {

// ---- text ----------------------------------------------------------------------------------------------------------------------------

/// One code point of UTF-8 at s[i] (n bytes in all), advancing i; an invalid or truncated sequence (overlong, a surrogate, over U+10FFFF)
/// is 0xFFFD and consumes ONE byte
inline uint32_t utf8_next(const char* s, size_t n, size_t& i) {
    const unsigned char c = (unsigned char)s[i];
    if (c < 0x80) return i++, c;
    int len = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (c > 0xF4 || !len || i + (size_t)len > n) return i++, 0xFFFD;
    uint32_t cp = c & (len == 2 ? 0x1F : len == 3 ? 0x0F : 0x07);
    for (int k = 1; k < len; k++) {
        const unsigned char d = (unsigned char)s[i + k];
        if ((d & 0xC0) != 0x80) return i++, 0xFFFD;
        cp = cp << 6 | (d & 0x3F);
    }
    if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return i++, 0xFFFD;
    i += (size_t)len;
    return cp;
}
inline void utf8_put(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += (char)cp;
    else if (cp < 0x800) out += (char)(0xC0 | cp >> 6), out += (char)(0x80 | (cp & 0x3F));
    else if (cp < 0x10000) out += (char)(0xE0 | cp >> 12), out += (char)(0x80 | (cp >> 6 & 0x3F)), out += (char)(0x80 | (cp & 0x3F));
    else out += (char)(0xF0 | cp >> 18), out += (char)(0x80 | (cp >> 12 & 0x3F)), out += (char)(0x80 | (cp >> 6 & 0x3F)), out += (char)(0x80 | (cp & 0x3F));
}
/// The text as the menu draws it: printable ASCII only (see the top), a new line or a tab a space, at most max_chars characters (the last three
/// "..." when it was cut; max_chars < 4 cuts without them)
inline std::string reduce(const char* s, size_t n, size_t max_chars) {
    std::string out;
    if (!s) return out;
    for (size_t i = 0; i < n && out.size() <= max_chars;) {
        if (s[i] == 0) break;   // (a text ends at its first NUL)
        const uint32_t cp = utf8_next(s, n, i);
        out += cp < 0x20 || cp == 0x7F ? ' ' : cp < 0x7F ? (char)cp : '?';
    }
    if (out.size() > max_chars) {
        out.resize(max_chars);
        if (max_chars >= 4) out.replace(max_chars - 3, 3, "...");
    }
    return out;
}
inline std::string reduce(const std::string& s, size_t max_chars) { return reduce(s.data(), s.size(), max_chars); }

// ---- the JSON reader ------------------------------------------------------------------------------------------------------------------

struct Limits {
    size_t bytes = 4u << 20;     // (the whole answer)
    int depth = 12;              // (nesting of lists and objects)
    size_t nodes = 120000;       // (values in all)
    size_t string_bytes = 65536; // (one string, decoded)
    size_t items = 8000;         // (one list, or the members of one object)
};
struct Json {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> a;
    // (an object's members as two lists of the same length, names and values: a vector of pairs of a type that holds itself does not
    // compile with GCC's library, the type being incomplete where the pair is made)
    std::vector<std::string> ok;
    std::vector<Json> ov;
    /// The member of an object (the first of that name), or null
    const Json* get(const char* key) const {
        if (type != Obj) return nullptr;
        for (size_t i = 0; i < ok.size() && i < ov.size(); i++)
            if (ok[i] == key) return &ov[i];
        return nullptr;
    }
};

namespace detail {
struct Reader {
    const char* p;
    const char* end;
    const Limits& lim;
    size_t nodes = 0;
    const char* err = nullptr;
    bool fail(const char* why) { return err = err ? err : why, false; }
    void ws() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    }
    static int hex(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
    bool hex4(uint32_t& v) {
        if (end - p < 4) return fail("a \\u escape is cut short");
        v = 0;
        for (int i = 0; i < 4; i++) {
            const int h = hex(p[i]);
            if (h < 0) return fail("a \\u escape is not four hex digits");
            v = v << 4 | (uint32_t)h;
        }
        p += 4;
        return true;
    }
    bool string(std::string& out) {   // (p is after the opening quote)
        out.clear();
        while (true) {
            if (p >= end) return fail("a string is not closed");
            const unsigned char c = (unsigned char)*p;
            if (c == '"') return p++, true;
            if (c < 0x20) return fail("a control character inside a string");
            if (out.size() > lim.string_bytes) return fail("a string is too long");
            if (c == '\\') {
                if (++p >= end) return fail("a string is not closed");
                const char e = *p++;
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        uint32_t v;
                        if (!hex4(v)) return false;
                        if (v >= 0xD800 && v <= 0xDBFF) {   // (a high half: its low half must follow)
                            uint32_t lo = 0;
                            if (end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                                const char* keep = p;
                                p += 2;
                                if (hex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF) v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                                else p = keep, err = nullptr, v = 0xFFFD;
                            } else v = 0xFFFD;
                        } else if (v >= 0xDC00 && v <= 0xDFFF) v = 0xFFFD;
                        utf8_put(out, v);
                        break;
                    }
                    default: return fail("an unknown escape in a string");
                }
                continue;
            }
            if (c >= 0x80) {   // (UTF-8 only: bytes as they are, but a bad sequence is refused)
                size_t i = 0;
                const size_t room = (size_t)(end - p);
                if (utf8_next(p, room < 4 ? room : 4, i) == 0xFFFD && !(i == 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBF &&
                                                                       (unsigned char)p[2] == 0xBD))
                    return fail("a string is not UTF-8");
                out.append(p, i);
                p += i;
                continue;
            }
            out += (char)c;
            p++;
        }
    }
    bool number(Json& v) {
        const char* s = p;
        if (p < end && *p == '-') p++;
        if (p >= end) return fail("a number is cut short");
        if (*p == '0') p++;
        else if (*p >= '1' && *p <= '9') while (p < end && *p >= '0' && *p <= '9') p++;
        else return fail("a number is not valid");
        if (p < end && *p == '.') {
            p++;
            if (p >= end || *p < '0' || *p > '9') return fail("a number is not valid");
            while (p < end && *p >= '0' && *p <= '9') p++;
        }
        if (p < end && (*p == 'e' || *p == 'E')) {
            p++;
            if (p < end && (*p == '+' || *p == '-')) p++;
            if (p >= end || *p < '0' || *p > '9') return fail("a number is not valid");
            while (p < end && *p >= '0' && *p <= '9') p++;
        }
        if (p - s > 40) return fail("a number is too long");
        char buf[48];
        memcpy(buf, s, (size_t)(p - s)), buf[p - s] = 0;
        v.type = Json::Num, v.n = strtod(buf, nullptr);
        return std::isfinite(v.n) ? true : fail("a number is out of range");
    }
    bool literal(const char* word) {
        const size_t k = strlen(word);
        if ((size_t)(end - p) < k || memcmp(p, word, k)) return fail("an unknown word");
        p += k;
        return true;
    }
    bool value(Json& v, int depth) {
        if (++nodes > lim.nodes) return fail("the answer has too many values");
        ws();
        if (p >= end) return fail("the answer ends early");
        switch (*p) {
            case '{': {
                if (depth >= lim.depth) return fail("the answer is nested too deep");
                p++, v.type = Json::Obj;
                ws();
                if (p < end && *p == '}') return p++, true;
                while (true) {
                    ws();
                    if (p >= end || *p != '"') return fail("an object's name is missing");
                    p++;
                    std::string key;
                    if (!string(key)) return false;
                    ws();
                    if (p >= end || *p != ':') return fail("a ':' is missing");
                    p++;
                    if (v.ok.size() >= lim.items) return fail("an object has too many members");
                    v.ok.push_back(std::move(key));
                    v.ov.emplace_back();
                    if (!value(v.ov.back(), depth + 1)) return false;
                    ws();
                    if (p < end && *p == ',') { p++; continue; }
                    if (p < end && *p == '}') return p++, true;
                    return fail("an object is not closed");
                }
            }
            case '[': {
                if (depth >= lim.depth) return fail("the answer is nested too deep");
                p++, v.type = Json::Arr;
                ws();
                if (p < end && *p == ']') return p++, true;
                while (true) {
                    if (v.a.size() >= lim.items) return fail("a list has too many items");
                    v.a.emplace_back();
                    if (!value(v.a.back(), depth + 1)) return false;
                    ws();
                    if (p < end && *p == ',') { p++; continue; }
                    if (p < end && *p == ']') return p++, true;
                    return fail("a list is not closed");
                }
            }
            case '"': p++, v.type = Json::Str; return string(v.s);
            case 't': v.type = Json::Bool, v.b = true; return literal("true");
            case 'f': v.type = Json::Bool, v.b = false; return literal("false");
            case 'n': v.type = Json::Null; return literal("null");
            default: return number(v);
        }
    }
};
}  // namespace detail

/// The whole text as ONE JSON value (spaces around it are fine, anything after it is not). False: why, in err
inline bool parse(const char* text, size_t n, Json& out, std::string& err, const Limits& lim = Limits()) {
    out = Json();
    if (n > lim.bytes) return err = "the answer is too big", false;
    if (n >= 3 && !memcmp(text, "\xEF\xBB\xBF", 3)) text += 3, n -= 3;   // (a byte order mark)
    detail::Reader r{text, text + n, lim};
    if (!r.value(out, 0)) return err = r.err ? r.err : "the answer is broken", out = Json(), false;
    r.ws();
    if (r.p != r.end) return err = "something follows the answer", out = Json(), false;
    return true;
}

// ---- reading values with ranges ----------------------------------------------------------------------------------------------------------

inline const Json* member(const Json& o, const char* key) { return o.get(key); }
inline std::string text_of(const Json& o, const char* key, size_t max_chars, const char* def = "") {
    const Json* v = o.get(key);
    return v && v->type == Json::Str ? reduce(v->s, max_chars) : std::string(def);
}
/// The text exactly as given (an identifier to pass back), bounded; empty when it is not text or longer than max_bytes
inline std::string exact_of(const Json& o, const char* key, size_t max_bytes = 400) {
    const Json* v = o.get(key);
    return v && v->type == Json::Str && v->s.size() <= max_bytes ? v->s : std::string();
}
inline long long num_of(const Json& o, const char* key, long long lo, long long hi, long long def = 0) {
    const Json* v = o.get(key);
    if (!v || v->type != Json::Num || !(v->n >= (double)lo) || !(v->n <= (double)hi)) return def;
    return (long long)v->n;
}
inline bool bool_of(const Json& o, const char* key, bool def = false) {
    const Json* v = o.get(key);
    return v && v->type == Json::Bool ? v->b : def;
}
inline bool is_null(const Json& o, const char* key) {
    const Json* v = o.get(key);
    return !v || v->type == Json::Null;
}

/// A size as the page shows it: "812 B", "12.5 KB", "3.2 MB"
inline std::string size_text(long long b) {
    char t[32];
    if (b < 1024) snprintf(t, sizeof t, "%lld B", b < 0 ? 0 : b);
    else if (b < 1024 * 1024) snprintf(t, sizeof t, "%.1f KB", (double)b / 1024.0);
    else snprintf(t, sizeof t, "%.1f MB", (double)b / 1048576.0);
    return t;
}
/// A Unix time as YYYY-MM-DD (UTC), "?" when it is not a plausible time
inline std::string date_text(long long t) {
    if (t <= 0 || t > 253402300799ll) return "?";
    long long z = t / 86400 + 719468;
    const long long era = z / 146097, doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = yoe + era * 400;
    const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    char b[24];
    snprintf(b, sizeof b, "%04lld-%02lld-%02lld", y, m, d);
    return b;
}

// ---- the models the tab shows -------------------------------------------------------------------------------------------------------------

constexpr size_t kTitleChars = 60, kLineChars = 160, kTextChars = 600, kMaxRows = 400;

struct Mod {
    std::string name;      // (exact: passed back to a command)
    std::string title;     // (drawn)
    bool code = false;     // (it has code patches: kind exefs or both)
    bool files = false;    // (it has RomFS files: kind romfs or both)
    bool enabled = false, locked = false;
    int order = 0;
    long long size = 0;
    int file_count = 0;
    bool has_readme = false;
    std::string author, source, conflict, warning;   // (drawn)
    long long gb_id = 0;
};
struct Status {
    std::vector<Mod> mods;
    std::vector<std::string> conflicts;   // (the core's sentences, drawn)
    bool needs_rebuild = false;
    std::string rebuild_reason, state_id;
    int changed_since = -1;   // (-1 not asked, 0 no, 1 yes)
};
/// A `status` or `list` answer. False: why
inline bool read_status(const Json& j, Status& st, std::string& err) {
    st = Status();
    if (j.type != Json::Obj) return err = "the answer is not an object", false;
    const Json* mods = j.get("mods");
    if (!mods || mods->type != Json::Arr) return err = "the answer has no list of mods", false;
    for (const Json& m : mods->a) {
        if (m.type != Json::Obj || st.mods.size() >= kMaxRows) continue;
        Mod r;
        r.name = exact_of(m, "name");
        if (r.name.empty()) continue;
        r.title = text_of(m, "title", kTitleChars);
        if (r.title.empty()) r.title = reduce(r.name, kTitleChars);
        const std::string kind = text_of(m, "kind", 10);
        r.code = kind == "exefs" || kind == "both";
        r.files = kind != "exefs";
        r.enabled = bool_of(m, "enabled"), r.locked = bool_of(m, "locked");
        r.order = (int)num_of(m, "order", 0, 100000), r.size = num_of(m, "size", 0, (1ll << 50)), r.file_count = (int)num_of(m, "files", 0, 10000000);
        r.has_readme = !text_of(m, "readme", 4).empty();
        if (const Json* man = m.get("manifest"); man && man->type == Json::Obj) r.author = text_of(*man, "author", 60);
        if (const Json* org = m.get("origin"); org && org->type == Json::Obj) {
            if (r.author.empty()) r.author = text_of(*org, "author", 60);
            r.source = "GameBanana";
            r.gb_id = num_of(*org, "mod_id", 0, 1ll << 40);
        }
        if (const Json* c = m.get("conflicts"); c && c->type == Json::Arr && !c->a.empty() && c->a[0].type == Json::Str) r.conflict = reduce(c->a[0].s, kLineChars);
        if (const Json* w = m.get("warnings"); w && w->type == Json::Arr && !w->a.empty() && w->a[0].type == Json::Str) r.warning = reduce(w->a[0].s, kLineChars);
        st.mods.push_back(std::move(r));
    }
    if (const Json* cs = j.get("conflicts"); cs && cs->type == Json::Arr)
        for (const Json& c : cs->a)
            if (c.type == Json::Obj && st.conflicts.size() < 50) st.conflicts.push_back(text_of(c, "text", kLineChars));
    st.needs_rebuild = bool_of(j, "needs_rebuild");
    if (const Json* rb = j.get("rebuild"); rb && rb->type == Json::Obj) st.rebuild_reason = text_of(*rb, "reason", kLineChars);
    st.state_id = reduce(exact_of(j, "state_id", 100), 100);
    if (const Json* cs = j.get("changed_since"); cs && cs->type == Json::Bool) st.changed_since = cs->b ? 1 : 0;
    return true;
}

struct Row {   // (a GameBanana search result)
    long long id = 0;
    std::string name, author, category;
    long long likes = 0;
    bool installed = false, has_files = true, obsolete = false;
};
struct Page {
    int page = 1, pages = 1;
    long long total = 0;
    std::vector<Row> rows;
};
inline bool read_page(const Json& j, Page& pg, std::string& err) {
    pg = Page();
    const Json* mods = j.type == Json::Obj ? j.get("mods") : nullptr;
    if (!mods || mods->type != Json::Arr) return err = "the answer has no list of mods", false;
    pg.page = (int)num_of(j, "page", 1, 100000, 1), pg.pages = (int)num_of(j, "pages", 1, 100000, 1), pg.total = num_of(j, "total", 0, 1ll << 40);
    for (const Json& m : mods->a) {
        if (m.type != Json::Obj || pg.rows.size() >= 60) continue;
        Row r;
        r.id = num_of(m, "id", 1, 1ll << 40);
        if (!r.id) continue;
        r.name = text_of(m, "name", kTitleChars, "(no name)"), r.author = text_of(m, "author", 40), r.category = text_of(m, "category", 30);
        r.likes = num_of(m, "likes", 0, 1ll << 40), r.installed = bool_of(m, "installed"), r.has_files = bool_of(m, "has_files", true);
        r.obsolete = bool_of(m, "obsolete");
        pg.rows.push_back(std::move(r));
    }
    return true;
}
struct Category {
    long long id = 0;
    std::string name;
};
inline bool read_categories(const Json& j, std::vector<Category>& out, std::string& err) {
    out.clear();
    const Json* cs = j.type == Json::Obj ? j.get("categories") : nullptr;
    if (!cs || cs->type != Json::Arr) return err = "the answer has no categories", false;
    for (const Json& c : cs->a)
        if (c.type == Json::Obj && out.size() < 40)
            if (long long id = num_of(c, "id", 1, 1ll << 40)) out.push_back({id, text_of(c, "name", 30)});
    return true;
}
struct FileInfo {
    long long id = 0, size = 0, date = 0;
    std::string label;
    bool installable = false, archived = false;
    std::string refusal;
};
struct Detail {
    long long id = 0;
    std::string name, author, license, description;
    bool installed = false;
    std::vector<FileInfo> files;   // (newest first, as the core lists them)
};
inline void read_files(const Json* fs, std::vector<FileInfo>& out) {
    if (!fs || fs->type != Json::Arr) return;
    for (const Json& f : fs->a) {
        if (f.type != Json::Obj || out.size() >= 30) continue;
        FileInfo x;
        x.id = num_of(f, "id", 1, 1ll << 40);
        if (!x.id) continue;
        x.size = num_of(f, "size", 0, 1ll << 50), x.date = num_of(f, "date", 0, 1ll << 40);
        x.label = text_of(f, "label", 60);
        if (x.label.empty()) x.label = text_of(f, "file", 60);
        x.installable = bool_of(f, "installable"), x.archived = bool_of(f, "archived"), x.refusal = text_of(f, "refusal", kLineChars);
        out.push_back(std::move(x));
    }
}
inline bool read_detail(const Json& j, Detail& d, std::string& err) {
    d = Detail();
    if (j.type != Json::Obj || !j.get("files")) return err = "the answer is not a mod's page", false;
    d.id = num_of(j, "id", 1, 1ll << 40), d.name = text_of(j, "name", kTitleChars, "(no name)"), d.author = text_of(j, "author", 40);
    d.license = text_of(j, "license", kLineChars), d.description = text_of(j, "description", kTextChars), d.installed = bool_of(j, "installed");
    read_files(j.get("files"), d.files);
    return true;
}
struct InstallAnswer {
    enum Kind { Installed, ChooseFile, ChooseVariant } kind = Installed;
    std::vector<std::string> installed;   // (names, drawn)
    bool needs_rebuild = false, updated = false;
    std::string picked_label;
    int others = 0;
    std::vector<FileInfo> files;   // (ChooseFile)
};
inline bool read_install(const Json& j, InstallAnswer& a, std::string& err) {
    a = InstallAnswer();
    if (j.type != Json::Obj) return err = "the answer is not an object", false;
    if (bool_of(j, "choose_file")) a.kind = InstallAnswer::ChooseFile;
    else if (bool_of(j, "choose_variant")) a.kind = InstallAnswer::ChooseVariant;
    if (const Json* in = j.get("installed"); in && in->type == Json::Arr)
        for (const Json& n : in->a)
            if (n.type == Json::Str && a.installed.size() < 20) a.installed.push_back(reduce(n.s, kTitleChars));
    a.needs_rebuild = bool_of(j, "needs_rebuild"), a.updated = bool_of(j, "updated");
    if (const Json* p = j.get("picked"); p && p->type == Json::Obj) a.picked_label = text_of(*p, "label", 60);
    if (const Json* o = j.get("others"); o && o->type == Json::Arr) a.others = (int)(o->a.size() < 1000 ? o->a.size() : 1000);
    read_files(j.get("files"), a.files);
    return true;
}
/// {"ok": false, "error": "..."}: the sentence (drawn); "" when the answer is not an error. A failed answer with no sentence says so
inline std::string error_of(const Json& j) {
    if (j.type != Json::Obj) return "the answer is not an object";
    const Json* ok = j.get("ok");
    if (ok && ok->type == Json::Bool && ok->b) return "";
    const std::string e = text_of(j, "error", kLineChars);
    return e.empty() ? std::string("the mod manager failed without saying why") : e;
}

// ---- the argument lists --------------------------------------------------------------------------------------------------------------------

/// Where the core is and how it is started. argv is always a LIST: nothing goes through a shell and no text of an answer or of the player is
/// ever put in a command string. The text options are written --name=value so that a value that starts with '-' is a value
struct Launch {
    std::vector<std::string> prefix;   // (the program and what goes before the command: python -X utf8 -I -B <mods.py>, or the AppImage's --modmgr)
    std::string game;
    std::vector<std::string> extra;   // (HL_MODMGR_ARGS: a developer's, the test server's --gb-api and --gb-host)
    int maxlen = 400;
};
inline std::vector<std::string> argv_for(const Launch& l, const std::vector<std::string>& command, const std::vector<std::string>& options = {},
                                         const std::vector<std::string>& positional = {}, bool progress = false) {
    std::vector<std::string> v = l.prefix;
    v.insert(v.end(), command.begin(), command.end());
    v.insert(v.end(), options.begin(), options.end());
    v.push_back("--game=" + l.game);
    v.push_back("--ascii");
    v.push_back("--maxlen=" + std::to_string(l.maxlen));
    if (progress) v.push_back("--progress");
    v.insert(v.end(), l.extra.begin(), l.extra.end());
    if (!positional.empty()) {   // ("--": a name that starts with '-' is a name)
        v.push_back("--");
        v.insert(v.end(), positional.begin(), positional.end());
    }
    return v;
}
inline std::vector<std::string> a_status(const Launch& l, const std::string& since) {
    return argv_for(l, {"status"}, since.empty() ? std::vector<std::string>{} : std::vector<std::string>{"--since=" + since});
}
inline std::vector<std::string> a_switch(const Launch& l, const std::string& name, bool on) { return argv_for(l, {on ? "enable" : "disable"}, {}, {name}); }
inline std::vector<std::string> a_move(const Launch& l, const std::string& name, bool up) { return argv_for(l, {"move"}, {}, {name, up ? "up" : "down"}); }
inline std::vector<std::string> a_remove(const Launch& l, const std::string& name) { return argv_for(l, {"remove"}, {}, {name}); }
inline std::vector<std::string> a_readme(const Launch& l, const std::string& name) { return argv_for(l, {"readme"}, {}, {name}); }
inline const char* const* sorts() {
    static const char* const s[] = {"Generic_NewAndUpdated", "Generic_MostLiked", "Generic_MostDownloaded", "Generic_Newest", "Generic_Alphabetically", nullptr};
    return s;
}
inline const char* const* sort_names() {
    static const char* const s[] = {"New and updated", "Most liked", "Most downloaded", "Newest", "A to Z", nullptr};
    return s;
}
inline int sort_count() { int n = 0; while (sorts()[n]) n++; return n; }
/// A search of the library: the sort is the table's (index), the text is bounded and its control characters dropped
inline std::vector<std::string> a_gb_list(const Launch& l, int page, int sort, const std::string& search, long long category) {
    std::vector<std::string> o = {"--page=" + std::to_string(page < 1 ? 1 : page > 100000 ? 100000 : page)};
    if (sort >= 0 && sort < sort_count()) o.push_back(std::string("--sort=") + sorts()[sort]);
    std::string t;
    for (char c : search)
        if ((unsigned char)c >= 0x20 && c != 0x7F && t.size() < 80) t += c;
    if (!t.empty()) o.push_back("--search=" + t);
    if (category > 0) o.push_back("--category=" + std::to_string(category));
    return argv_for(l, {"gb", "list"}, o);
}
inline std::vector<std::string> a_gb_categories(const Launch& l) { return argv_for(l, {"gb", "categories"}); }
inline std::vector<std::string> a_gb_show(const Launch& l, long long id) { return argv_for(l, {"gb", "show", std::to_string(id)}); }
/// file 0: --file=auto (the mod's only file, or the newest that can be installed)
inline std::vector<std::string> a_gb_install(const Launch& l, long long id, long long file) {
    return argv_for(l, {"gb", "install", std::to_string(id)}, {"--file=" + (file > 0 ? std::to_string(file) : std::string("auto"))}, {}, true);
}

// ---- where the core is ------------------------------------------------------------------------------------------------------------------------

/// What the game finds the core by, with the system's calls given in (so that a test can say what a folder holds). Resolved RELATIVE TO THE GAME,
/// never from a setting the player writes:
///   1. a developer's switch: HL_MODMGR_PYTHON and HL_MODMGR_SCRIPT, both (environment, not the options file; not for a player);
///   2. Windows: tools\python\python.exe and tools\modmgr\mods.py in the folder of the HeyListen Builder that built this game: the game folder's
///      hookshot_version.txt says it ("builder=<path>\HookshotBuilder.exe", written by the build, the line the game's updater also follows);
///   3. Linux: the same line names the builder (AppRun, or the AppImage file): it is started as `<builder> --modmgr <arguments>`, which runs the
///      AppImage's own Python and its mods.py (builder/linux/AppRun).
/// `why` says in one line what is missing and what to do.
struct Finder {
    std::string (*getenv_fn)(const char*) = nullptr;
    bool (*exists)(const std::string&) = nullptr;
    std::string (*read_text)(const std::string&) = nullptr;
};
inline bool absolute_path(const std::string& p, bool win) {
    if (p.empty() || p.size() > 480 || p.find('\0') != std::string::npos) return false;
    if (win)   // (a drive letter; not a network path)
        return p.size() > 3 && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':' && (p[2] == '\\' || p[2] == '/');
    return p[0] == '/';
}
inline std::string line_value(const std::string& text, const char* key) {
    const std::string k = std::string(key) + "=";
    size_t at = 0;
    while (at < text.size()) {
        const size_t nl = text.find('\n', at);
        std::string line = text.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        at = nl == std::string::npos ? text.size() : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.compare(0, k.size(), k) == 0) return line.substr(k.size());
    }
    return "";
}
inline bool find_core(const Finder& f, const std::string& game_dir, bool win, std::vector<std::string>& prefix, std::string& why) {
    const char sep = win ? '\\' : '/';
    const std::string py = f.getenv_fn("HL_MODMGR_PYTHON"), sc = f.getenv_fn("HL_MODMGR_SCRIPT");
    if (!py.empty() && !sc.empty()) {
        if (!absolute_path(py, win) || !absolute_path(sc, win) || !f.exists(py) || !f.exists(sc))
            return why = "HL_MODMGR_PYTHON or HL_MODMGR_SCRIPT is not a file", false;
        return prefix = {py, "-X", "utf8", "-I", "-B", sc}, true;
    }
    const std::string builder = game_dir.empty() ? "" : line_value(f.read_text(game_dir + sep + "hookshot_version.txt"), "builder");
    if (builder.empty() || !absolute_path(builder, win) || !f.exists(builder))
        return why = "The mod manager is not found: start the game from HeyListen Builder (it knows where its tools are), or use its Mods page.", false;
    if (!win) return prefix = {builder, "--modmgr"}, true;
    const size_t cut = builder.find_last_of("\\/");
    const std::string dir = builder.substr(0, cut == std::string::npos ? 0 : cut);
    const std::string py2 = dir + "\\tools\\python\\python.exe", sc2 = dir + "\\tools\\modmgr\\mods.py";
    if (!f.exists(py2) || !f.exists(sc2))
        return why = "HeyListen Builder's Python or mod manager file is missing: repair HeyListen Builder, or use its Mods page.", false;
    return prefix = {py2, "-X", "utf8", "-I", "-B", sc2}, true;
}

// ---- progress lines on stderr ----------------------------------------------------------------------------------------------------------------

struct Progress {
    int stage = 0;   // (0 none, 1 download, 2 verify, 3 unpack)
    long long done = 0, total = 0;
};
/// The lines of stderr as far as they are whole: "stage <download|verify|unpack>" and "progress <done> <total>"; anything else is ignored
inline void read_progress(const std::string& text, Progress& p) {
    size_t at = 0;
    while (at < text.size()) {
        size_t nl = text.find('\n', at);
        if (nl == std::string::npos) break;   // (a line not finished)
        const std::string line = text.substr(at, nl - at);
        at = nl + 1;
        long long d = 0, t = 0;
        char w[16] = {};
        if (sscanf(line.c_str(), "stage %15s", w) == 1) p.stage = !strcmp(w, "download") ? 1 : !strcmp(w, "verify") ? 2 : !strcmp(w, "unpack") ? 3 : p.stage;
        else if (sscanf(line.c_str(), "progress %lld %lld", &d, &t) == 2 && d >= 0 && t >= 0 && d <= (1ll << 50) && t <= (1ll << 50)) p.done = d, p.total = t;
    }
}

}  // namespace modmenu
