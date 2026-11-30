// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
// gpu/vk/modmenu_core.h: the JSON reader on hostile input, the text reduction, the row model, the argument lists, the progress lines.
#include "../gpu/vk/modmenu_core.h"
#include <cstdio>
#include <string>

using namespace modmenu;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static bool P(const std::string& s, Json& j, const Limits& l = Limits()) { std::string e; return parse(s.data(), s.size(), j, e, l); }
static bool ok(const std::string& s) { Json j; return P(s, j); }

int main() {
    // ---- the reader: what it takes
    Json j;
    CHECK(P("{\"a\": [1, -2.5e3, true, false, null, \"x\"], \"b\": {}}  \n", j) && j.type == Json::Obj && j.get("a")->a.size() == 6);
    CHECK(P("\"\\u00e9\\ud83d\\ude00\\n\"", j) && j.s == "\xC3\xA9\xF0\x9F\x98\x80\n");
    CHECK(P("\"\\ud83d\"", j) && j.s == "\xEF\xBF\xBD");               // a lone high half
    CHECK(P("\"\\ude00x\"", j) && j.s == "\xEF\xBF\xBDx");             // a lone low half
    CHECK(P("\"\\ud83d\\u0041\"", j) && j.s == "\xEF\xBF\xBD" "A");    // a high half and no low half
    CHECK(P("\xEF\xBB\xBF{}", j));                                      // a byte order mark
    CHECK(P("\"\xC3\xA9\"", j) && j.s == "\xC3\xA9");
    // ---- what it refuses
    const char* bad[] = {"", " ", "{", "[1,]", "{\"a\":1,}", "[1 2]", "{\"a\" 1}", "{a:1}", "'x'", "nul", "NaN", "Infinity", "-", "01", "1.", ".5", "1e", "+1",
                         "[1] x", "{} {}", "\"abc", "\"\\x\"", "\"\\u12\"", "\"\\u12G4\"", "\"a\nb\"", "\"a\tb\"", "// c\n1", "/* c */1", "[1,,2]", "{\"a\":}",
                         "\"\xC3\"", "\"\xC0\x80\"", "\"\xED\xA0\x80\"", "\"\xF5\x80\x80\x80\"", "\"\xFF\"", "1e999", "-1e999", "tru", "[true false]"};
    for (const char* b : bad) CHECK(!ok(b));
    CHECK(!ok(std::string("\"a\0b\"", 5)));
    // ---- the bounds
    { Limits l; l.depth = 5; CHECK(P("[[[[1]]]]", j, l)); CHECK(!P("[[[[[[1]]]]]]", j, l)); CHECK(!P(std::string(100000, '['), j)); }
    CHECK(!ok(std::string(5000, '[') + std::string(5000, ']')));
    { Limits l; l.bytes = 10; CHECK(!P("[1,2,3,4,5,6,7,8]", j, l)); }
    { Limits l; l.nodes = 5; CHECK(P("[1,2,3]", j, l)); CHECK(!P("[1,2,3,4,5,6]", j, l)); }
    { Limits l; l.items = 3; CHECK(P("[1,2,3]", j, l)); CHECK(!P("[1,2,3,4]", j, l)); CHECK(!P("{\"a\":1,\"b\":1,\"c\":1,\"d\":1}", j, l)); }
    { Limits l; l.string_bytes = 8; CHECK(P("\"12345678\"", j, l)); CHECK(!P("\"123456789012\"", j, l)); }
    CHECK(!ok("1" + std::string(100, '0')));                       // a number of 100 digits
    { std::string big = "[" ; for (int i = 0; i < 200000; i++) big += "0,"; big += "0]"; CHECK(!ok(big)); }   // over 4 MB or the node limit
    // ---- reduce
    CHECK(reduce("Hello, World", 100) == "Hello, World");
    CHECK(reduce("caf\xC3\xA9", 100) == "caf?");                    // one '?' for one character
    CHECK(reduce("\xF0\x9F\x98\x80!", 100) == "?!");                // an emoji is one character
    CHECK(reduce("a\nb\tc\x01" "d\x7F" "e", 100) == "a b c d e");
    CHECK(reduce("\xFF\xFE", 100) == "??");                         // invalid bytes
    CHECK(reduce("abcdefghij", 8) == "abcde...");
    CHECK(reduce("abcdefghij", 10) == "abcdefghij");
    CHECK(reduce("abcdefghij", 3) == "abc");
    CHECK(reduce("%s%n%d", 100) == "%s%n%d");                       // text is data: kept as it is
    CHECK(reduce("", 5).empty() && reduce(nullptr, 0, 5).empty());
    { std::string s(100000, 'x'); CHECK(reduce(s, 20).size() == 20); }
    { const std::string r = reduce("\xE2\x80\xAE" "evil \xE2\x80\xAC", 100); for (char c : r) CHECK((unsigned char)c >= 0x20 && (unsigned char)c < 0x7F); }   // bidi controls
    CHECK(date_text(1700000000) == "2023-11-14" && date_text(0) == "?" && date_text(951782400) == "2000-02-29");
    CHECK(size_text(812) == "812 B" && size_text(12800) == "12.5 KB" && size_text(3355443) == "3.2 MB" && size_text(-4) == "0 B");
    // ---- the status model
    const char* st =
        "{\"ok\":true,\"game\":\"G\",\"mods_folder\":\"M\",\"mods\":["
        "{\"name\":\"Gold -- Sword\",\"title\":\"Gold Sword\",\"folder\":\"f\",\"kind\":\"romfs\",\"enabled\":true,\"locked\":false,\"order\":1,\"size\":1234,\"files\":3,"
        "\"replaces\":[],\"replaces_total\":0,\"code_patches\":[],\"manifest\":{\"author\":\"Zed\"},\"origin\":{\"source\":\"gamebanana\",\"mod_id\":77,\"author\":\"Q\"},"
        "\"readme\":\"README.txt\",\"warnings\":[],\"conflicts\":[\"2 file(s) are in A and B\"]},"
        "{\"name\":\"-weird\",\"title\":\"caf\xC3\xA9 %s %n\",\"kind\":\"exefs\",\"enabled\":false,\"locked\":true,\"order\":2,\"size\":-5,\"files\":1e30,\"readme\":\"\","
        "\"manifest\":null,\"origin\":null,\"warnings\":[\"w\"],\"conflicts\":[]},"
        "{\"title\":\"no name\"},5,{\"name\":\"\"}],"
        "\"conflicts\":[{\"type\":\"romfs\",\"mods\":[\"A\",\"B\"],\"text\":\"A wins\"},7],\"needs_rebuild\":true,\"rebuild\":{\"reason\":\"code differs\"},"
        "\"state_id\":\"abc123\",\"changed_since\":true}";
    { Json s; std::string e; Status S; CHECK(parse(st, strlen(st), s, e) && read_status(s, S, e));
      CHECK(S.mods.size() == 2); CHECK(S.mods[0].name == "Gold -- Sword" && S.mods[0].title == "Gold Sword" && S.mods[0].files && !S.mods[0].code);
      CHECK(S.mods[0].enabled && S.mods[0].author == "Zed" && S.mods[0].source == "GameBanana" && S.mods[0].gb_id == 77 && S.mods[0].has_readme && S.mods[0].conflict.size());
      CHECK(S.mods[1].name == "-weird" && S.mods[1].title == "caf? %s %n" && S.mods[1].code && !S.mods[1].files && !S.mods[1].enabled && S.mods[1].locked);
      CHECK(S.mods[1].size == 0 && S.mods[1].file_count == 0);       // out of range: the default
      CHECK(S.conflicts.size() == 1 && S.conflicts[0] == "A wins" && S.needs_rebuild && S.rebuild_reason == "code differs" && S.state_id == "abc123" && S.changed_since == 1);
      Json bad2; CHECK(parse("[1]", 3, bad2, e) && !read_status(bad2, S, e));
      Json bad3; CHECK(parse("{\"mods\":3}", 10, bad3, e) && !read_status(bad3, S, e)); }
    // ---- search pages, categories, details, install answers
    { Json s; std::string e; Page pg; const char* t = "{\"page\":2,\"pages\":9,\"total\":130,\"mods\":[{\"id\":5,\"name\":\"N\xC3\xA9\",\"author\":\"A\",\"category\":\"C\",\"likes\":12,\"installed\":true},{\"id\":0,\"name\":\"x\"},{\"id\":\"7\"}]}";
      CHECK(parse(t, strlen(t), s, e) && read_page(s, pg, e) && pg.rows.size() == 1 && pg.page == 2 && pg.pages == 9 && pg.rows[0].name == "N?" && pg.rows[0].installed && pg.rows[0].likes == 12); }
    { Json s; std::string e; std::vector<Category> c; const char* t = "{\"categories\":[{\"id\":3,\"name\":\"Skins\"},{\"id\":-1,\"name\":\"x\"}]}";
      CHECK(parse(t, strlen(t), s, e) && read_categories(s, c, e) && c.size() == 1 && c[0].id == 3); }
    { Json s; std::string e; Detail d; const char* t = "{\"id\":9,\"name\":\"M\",\"author\":\"A\",\"license\":\"CC\",\"description\":\"line1\\nline2\",\"installed\":false,"
        "\"files\":[{\"id\":2,\"file\":\"a.zip\",\"label\":\"Main\",\"size\":2048,\"date\":1700000000,\"installable\":true,\"archived\":false,\"refusal\":\"\"},"
        "{\"id\":3,\"file\":\"b.zip\",\"label\":\"\",\"size\":9,\"date\":1,\"installable\":false,\"archived\":true,\"refusal\":\"not checked\"}]}";
      CHECK(parse(t, strlen(t), s, e) && read_detail(s, d, e) && d.files.size() == 2 && d.description == "line1 line2" && d.files[1].label == "b.zip" && !d.files[1].installable); }
    { Json s; std::string e; InstallAnswer a; const char* t = "{\"ok\":true,\"installed\":[\"Gold\"],\"needs_rebuild\":true,\"picked\":{\"label\":\"Main\"},\"others\":[{},{}],\"updated\":false}";
      CHECK(parse(t, strlen(t), s, e) && read_install(s, a, e) && a.kind == InstallAnswer::Installed && a.installed.size() == 1 && a.needs_rebuild && a.others == 2 && a.picked_label == "Main");
      const char* t2 = "{\"ok\":true,\"installed\":[],\"choose_file\":true,\"files\":[{\"id\":4,\"label\":\"x\"}]}";
      CHECK(parse(t2, strlen(t2), s, e) && read_install(s, a, e) && a.kind == InstallAnswer::ChooseFile && a.files.size() == 1); }
    { Json s; std::string e; const char* t = "{\"ok\":false,\"error\":\"refused: caf\xC3\xA9\"}";
      CHECK(parse(t, strlen(t), s, e) && error_of(s) == "refused: caf?"); const char* u = "{\"ok\":false}"; CHECK(parse(u, strlen(u), s, e) && !error_of(s).empty());
      const char* v = "{\"ok\":true}"; CHECK(parse(v, strlen(v), s, e) && error_of(s).empty()); }
    // ---- the argument lists
    { Launch l; l.prefix = {"py", "-X", "utf8", "-I", "-B", "mods.py"}; l.game = "C:\\My Game\\x y"; l.extra = {"--gb-api", "http://127.0.0.1:1/api", "--gb-host", "127.0.0.1:1"};
      auto v = a_switch(l, "-odd; rm -rf \"x\" & y", false);
      CHECK(v[0] == "py" && v[1] == "-X" && v[2] == "utf8" && v[3] == "-I" && v[4] == "-B" && v[5] == "mods.py" && v[6] == "disable");
      CHECK(v.back() == "-odd; rm -rf \"x\" & y" && v[v.size() - 2] == "--");   // one element, whatever it holds, after "--"
      bool game = false; for (auto& a : v) game |= a == "--game=C:\\My Game\\x y"; CHECK(game);
      v = a_gb_list(l, 3, 1, "  sword --game=evil\n\x01 ", 12);
      bool s1 = false, s2 = false, s3 = false, s4 = false; for (auto& a : v) { s1 |= a == "--search=  sword --game=evil "; s2 |= a == "--page=3"; s3 |= a == "--sort=Generic_MostLiked"; s4 |= a == "--category=12"; }
      CHECK(s1 && s2 && s3 && s4); CHECK(v[6] == "gb" && v[7] == "list");
      v = a_gb_list(l, -5, 99, "", 0); bool sortless = true, p1 = false; for (auto& a : v) { sortless &= a.rfind("--sort", 0) != 0 && a.rfind("--search", 0) != 0; p1 |= a == "--page=1"; } CHECK(sortless && p1);
      v = a_gb_list(l, 1, 0, std::string(500, 'a'), 0); for (auto& a : v) if (a.rfind("--search=", 0) == 0) CHECK(a.size() == 9 + 80);
      v = a_gb_install(l, 42, 0); bool auto_ = false, prog = false; for (auto& a : v) { auto_ |= a == "--file=auto"; prog |= a == "--progress"; } CHECK(auto_ && prog && v[8] == "42");
      v = a_gb_install(l, 42, 7); bool f7 = false; for (auto& a : v) f7 |= a == "--file=7"; CHECK(f7);
      v = a_status(l, "id1"); bool since = false; for (auto& a : v) since |= a == "--since=id1"; CHECK(since && v[6] == "status");
      v = a_move(l, "m", true); CHECK(v.back() == "up" && v[v.size() - 2] == "m");
      for (auto& a : a_remove(l, "r")) CHECK(a.find('\0') == std::string::npos);
      CHECK(a_gb_show(l, 5)[8] == "5" && a_gb_categories(l)[7] == "categories"); }
    // ---- where the core is
    {   static std::string env_py, env_sc, version_txt; static std::vector<std::string> present;
        Finder f; f.getenv_fn = [](const char* k) { return std::string(!strcmp(k, "HL_MODMGR_PYTHON") ? env_py : env_sc); };
        f.exists = [](const std::string& p) { for (auto& q : present) if (q == p) return true; return false; };
        f.read_text = [](const std::string&) { return version_txt; };
        std::vector<std::string> pre; std::string why;
        const std::string B = R"(C:\Users\p\HookshotBuilder)";
        version_txt = "version=x\r\nbuilder=" + B + "\\HookshotBuilder.exe\r\n";
        CHECK(!find_core(f, R"(C:\game)", true, pre, why) && !why.empty());                 // nothing there
        present = {B + "\\HookshotBuilder.exe", B + "\\tools\\python\\python.exe"};
        CHECK(!find_core(f, R"(C:\game)", true, pre, why));                                  // no script
        present.push_back(B + "\\tools\\modmgr\\mods.py");
        CHECK(find_core(f, R"(C:\game)", true, pre, why) && pre.size() == 6 && pre[0] == B + "\\tools\\python\\python.exe" && pre[5] == B + "\\tools\\modmgr\\mods.py");
        version_txt = R"(builder=\\server\share\b.exe)"; present.push_back(R"(\\server\share\b.exe)");
        CHECK(!find_core(f, R"(C:\game)", true, pre, why));                                  // a network path is refused
        version_txt = R"(builder=relative\b.exe)"; CHECK(!find_core(f, R"(C:\game)", true, pre, why));
        version_txt = "builder=/home/p/heylisten.AppImage\n"; present = {"/home/p/heylisten.AppImage"};
        CHECK(find_core(f, "/g", false, pre, why) && pre.size() == 2 && pre[1] == "--modmgr");
        env_py = R"(C:\py\python.exe)"; env_sc = R"(C:\s\mods.py)"; present = {env_py, env_sc};
        CHECK(find_core(f, R"(C:\game)", true, pre, why) && pre[0] == env_py && pre[5] == env_sc);   // the developer's switch
        env_sc = "relative.py"; CHECK(!find_core(f, R"(C:\game)", true, pre, why)); }
    // ---- progress lines
    { Progress p; read_progress("stage download\nprogress 100 2000\nprogress 5", p); CHECK(p.stage == 1 && p.done == 100 && p.total == 2000);
      read_progress("stage verify\nprogress -4 9\nprogress 99999999999999999999 1\nstage hax\nrandom\n", p); CHECK(p.stage == 2 && p.done == 100); }
    printf(failures ? "%d FAILED\n" : "ok\n", failures);
    return failures ? 1 : 0;
}
