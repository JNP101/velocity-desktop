#include "syntax.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>

namespace finder::syntax {

enum Mode { Code, Markup, Diff, Prose, Mono };

struct Lang {
    const char* name;
    Mode mode = Code;
    std::vector<const char*> exts;      // ".cpp"; also whole names ("Makefile")
    std::vector<const char*> line;      // line comments ("//", "#")
    const char* open = nullptr;         // block comment
    const char* close = nullptr;
    const char* quotes = "\"'";
    bool triple = false;                // """ and ''' strings (Python)
    bool hashPre = false;               // a line starting with # is the preprocessor's (C)
    bool dollar = false;                // $VAR / ${VAR} (shells, Makefiles)
    bool keys = false;                  // key = / key: at the start of a line (config files, YAML, JSON keys)
    bool capsTypes = true;              // Capitalised names are types
    std::set<std::string> kw, types;
};

namespace {

std::set<std::string> words(const char* s) {
    std::set<std::string> o;
    const char* p = s;
    while (*p) {
        while (*p == ' ') p++;
        const char* q = p;
        while (*q && *q != ' ') q++;
        if (q > p) o.insert(std::string(p, q));
        p = q;
    }
    return o;
}

const char* kCTypes =
    "void bool char short int long float double signed unsigned size_t ssize_t int8_t int16_t int32_t "
                      "int64_t uint8_t uint16_t uint32_t uint64_t uintptr_t intptr_t wchar_t char8_t char16_t char32_t auto";

std::vector<Lang>& langs() {
    static std::vector<Lang> v = [] {
        std::vector<Lang> l;
        auto add = [&](Lang x) { l.push_back(std::move(x)); };
        add({"C++", Code, {".cpp", ".cc", ".cxx", ".hpp", ".hh", ".hxx", ".h", ".ipp", ".inl", ".mm"}, {"//"}, "/*", "*/", "\"'", false, true, false, false, true,
             words("alignas alignof and asm break case catch class concept const consteval constexpr constinit const_cast continue "
                   "co_await co_return co_yield decltype default delete do dynamic_cast else enum explicit export extern false final "
                   "for friend goto if inline mutable namespace new noexcept not nullptr operator or override private protected "
                   "public register reinterpret_cast requires return sizeof static static_assert static_cast struct switch "
                   "template this thread_local throw true try typedef typeid typename union using virtual volatile while"),
             words(kCTypes)});
        add({"C", Code, {".c"}, {"//"}, "/*", "*/", "\"'", false, true, false, false, false,
             words("break case const continue default do else enum extern for goto if inline register restrict return sizeof "
                   "static struct switch typedef union volatile while NULL true false _Bool _Atomic _Noreturn"),
             words(kCTypes)});
        add({"GLSL", Code, {".glsl", ".vert", ".frag", ".comp", ".geom", ".hlsl", ".wgsl"}, {"//"}, "/*", "*/", "\"", false, true, false, false, false,
             words("attribute break const continue discard do else flat for highp if in inout layout lowp mediump out "
                   "precision return smooth struct switch uniform varying while true false fn let var"),
             words("void bool int uint float double vec2 vec3 vec4 ivec2 ivec3 ivec4 uvec2 uvec3 uvec4 bvec2 bvec3 bvec4 mat2 mat3 "
                   "mat4 sampler2D samplerCube f32 i32 u32 vec2f vec3f vec4f")});
        add({"Java", Code, {".java", ".kt", ".kts", ".scala", ".groovy", ".gradle"}, {"//"}, "/*", "*/", "\"'", false, false, false, false, true,
             words("abstract assert break case catch class const continue default do else enum extends final finally for goto "
                   "if implements import instanceof interface native new package private protected public return static "
                   "strictfp super switch synchronized this throw throws transient try volatile while true false null var "
                   "val fun object when is in out override data sealed companion lateinit suspend def"),
             words("boolean byte char short int long float double void String Int Long Boolean Unit Any")});
        add({"C#", Code, {".cs"}, {"//"}, "/*", "*/", "\"'", false, true, false, false, true,
             words("abstract as base break case catch checked class const continue default delegate do else enum event "
                   "explicit extern false finally fixed for foreach goto if implicit in interface internal is lock namespace "
                   "new null operator out override params private protected public readonly ref return sealed sizeof "
                   "stackalloc static struct switch this throw true try typeof unchecked unsafe using virtual volatile while "
                   "async await var get set record init"),
             words("bool byte char decimal double float int long object sbyte short string uint ulong ushort void")});
        add({"JavaScript", Code, {".js", ".mjs", ".cjs", ".jsx", ".ts", ".tsx", ".mts", ".cts", ".vue", ".svelte"}, {"//"}, "/*", "*/", "\"'`", false, false, false, false, true,
             words("async await break case catch class const continue debugger default delete do else export extends false "
                   "finally for from function if import in instanceof let new null of return static super switch this "
                   "throw true try typeof undefined var void while with yield as interface type enum implements "
                   "private protected public readonly declare namespace abstract keyof"),
             words("string number boolean any unknown never object symbol bigint")});
        add({"Rust", Code, {".rs"}, {"//"}, "/*", "*/", "\"", false, false, false, false, true,
             words("as async await break const continue crate dyn else enum extern false fn for if impl in let loop match mod "
                   "move mut pub ref return self Self static struct super trait true type unsafe use where while"),
             words("i8 i16 i32 i64 i128 isize u8 u16 u32 u64 u128 usize f32 f64 bool char str String Vec Option Result Box")});
        add({"Go", Code, {".go"}, {"//"}, "/*", "*/", "\"'`", false, false, false, false, false,
             words("break case chan const continue default defer else fallthrough for func go goto if import interface map "
                   "package range return select struct switch type var true false nil iota"),
             words("bool byte complex64 complex128 error float32 float64 int int8 int16 int32 int64 rune string uint uint8 "
                   "uint16 uint32 uint64 uintptr any")});
        add({"Swift", Code, {".swift", ".dart", ".zig"}, {"//"}, "/*", "*/", "\"'", false, false, false, false, true,
             words("associatedtype class deinit enum extension fileprivate func import init inout internal let open operator "
                   "private protocol public static struct subscript typealias var break case continue default defer do else "
                   "fallthrough for guard if in repeat return switch where while as catch false is nil rethrows super self "
                   "throw throws true try async await final late required const pub fn"),
             words("Int Double Float Bool String Character Void")});
        add({"Python", Code, {".py", ".pyw", ".pyi"}, {"#"}, nullptr, nullptr, "\"'", true, false, false, false, true,
             words("and as assert async await break class continue def del elif else except False finally for from global if "
                   "import in is lambda None nonlocal not or pass raise return True try while with yield match case self"),
             words("int float str bool list dict set tuple bytes object type")});
        add({"Ruby", Code, {".rb", ".rake", "Gemfile", "Rakefile"}, {"#"}, nullptr, nullptr, "\"'", false, false, true,
             false, true,
             words("alias and begin break case class def defined do else elsif end ensure false for if in module next nil not or "
                   "redo rescue retry return self super then true undef unless until when while yield require attr_accessor"),
             {}});
        add({"Perl", Code, {".pl", ".pm"}, {"#"}, nullptr, nullptr, "\"'", false, false, true, false, false,
             words("my our local sub if elsif else unless while until for foreach return last next use require package"), {}});
        add({"Shell", Code, {".sh", ".bash", ".zsh", ".fish", ".ksh", ".bashrc", ".profile", ".zshrc", "PKGBUILD"},
             {"#"}, nullptr, nullptr, "\"'", false, false, true, false, false,
             words("if then else elif fi case esac for while until do done in function return local export readonly declare "
                   "set unset shift exit break continue source alias echo printf cd test true false eval exec trap"),
             {}});
        add({"PowerShell", Code, {".ps1", ".psm1"}, {"#"}, "<#", "#>", "\"'", false, false, true, false, false,
             words("begin break catch class continue data do dynamicparam else elseif end exit filter finally for foreach "
                   "from function if in param process return switch throw trap try until using var while"),
             {}});
        add({"Lua", Code, {".lua"}, {"--"}, "--[[", "]]", "\"'", false, false, false, false, false,
             words("and break do else elseif end false for function goto if in local nil not or repeat return then true until while"), {}});
        add({"SQL", Code, {".sql"}, {"--"}, "/*", "*/", "'\"", false, false, false, false, false,
             words("select from where insert into values update set delete create table drop alter add column index primary key "
                   "foreign references join left right inner outer on group by order having limit offset as and or not null "
                   "is in like between union all distinct case when then else end begin commit rollback view trigger "
                   "SELECT FROM WHERE INSERT INTO VALUES UPDATE SET DELETE CREATE TABLE DROP ALTER ADD COLUMN INDEX PRIMARY KEY "
                   "FOREIGN REFERENCES JOIN LEFT RIGHT INNER OUTER ON GROUP BY ORDER HAVING LIMIT OFFSET AS AND OR NOT NULL "
                   "IS IN LIKE BETWEEN UNION ALL DISTINCT CASE WHEN THEN ELSE END BEGIN COMMIT ROLLBACK VIEW TRIGGER"),
             words("int integer text varchar char real float double boolean date timestamp blob INT INTEGER TEXT VARCHAR CHAR "
                   "REAL FLOAT DOUBLE BOOLEAN DATE TIMESTAMP BLOB")});
        add({"CMake", Code, {".cmake", "CMakeLists.txt"}, {"#"}, nullptr, nullptr, "\"", false, false, true, false,
             false,
             words("if elseif else endif foreach endforeach while endwhile function endfunction macro endmacro return set "
                   "unset option project add_executable add_library target_link_libraries target_include_directories "
                   "target_compile_options target_compile_definitions find_package pkg_check_modules include install "
                   "add_subdirectory add_custom_command add_custom_target list string message cmake_minimum_required "
                   "PRIVATE PUBLIC INTERFACE REQUIRED IMPORTED_TARGET DESTINATION"),
             {}});
        add({"Makefile", Code, {".mk", ".mak", "Makefile", "makefile", "GNUmakefile"}, {"#"}, nullptr, nullptr, "\"'",
             false, false, true, false, false,
             words("ifeq ifneq ifdef ifndef else endif include define endef export override PHONY"), {}});
        add({"Dockerfile", Code, {".dockerfile", "Dockerfile", "Containerfile"}, {"#"}, nullptr, nullptr, "\"'", false,
             false, true, false, false,
             words("FROM RUN CMD LABEL EXPOSE ENV ADD COPY ENTRYPOINT VOLUME USER WORKDIR ARG ONBUILD STOPSIGNAL HEALTHCHECK SHELL AS"), {}});
        add({"JSON", Code, {".json", ".jsonc", ".json5", ".geojson", ".ipynb", ".webmanifest"}, {"//"}, "/*", "*/", "\"", false, false, false, true, false,
             words("true false null"), {}});
        add({"YAML", Code, {".yaml", ".yml"}, {"#"}, nullptr, nullptr, "\"'", false, false, false, true, false,
             words("true false null yes no on off True False"), {}});
        add({"TOML", Code, {".toml", ".ini", ".cfg", ".conf", ".desktop", ".service", ".socket", ".timer", ".target",
                            ".properties",
                            ".editorconfig", ".gitconfig", ".env", "settings.conf"},
             {"#", ";"}, nullptr, nullptr, "\"'", false, false, true, true, false, words("true false"), {}});
        add({"CSS", Code, {".css", ".scss", ".sass", ".less"}, {"//"}, "/*", "*/", "\"'", false, false, false, true, false,
             words("important media import keyframes font-face supports from to and not only"), {}});
        add({"Gettext", Code, {".po", ".pot"}, {"#"}, nullptr, nullptr, "\"", false, false, false, false, false,
             words("msgid msgid_plural msgstr msgctxt"), {}});
        add({"HTML", Markup, {".html", ".htm", ".xhtml", ".xml", ".svg", ".plist", ".xsl", ".xslt", ".xaml", ".ui",
                              ".glade",
                              ".metainfo", ".policy", ".rss", ".atom"}});
        add({"Diff", Diff, {".diff", ".patch", ".rej"}});
        add({"Markdown", Prose, {".md", ".markdown", ".mdown", ".rst", ".adoc"}});
        add({"Text", Mono, {".log", ".csv", ".tsv", ".out", ".srt", ".vtt", ".nfo"}});
        return l;
    }();
    return v;
}

const Lang* byName(const char* n) {
    for (auto& l : langs())
        if (!strcmp(l.name, n)) return &l;
    return nullptr;
}

bool identStart(unsigned char c) { return isalpha(c) || c == '_' || c >= 0x80; }
bool identChar(unsigned char c) { return isalnum(c) || c == '_' || c >= 0x80; }
bool at(const std::string& s, size_t i, const char* w) { return w && !strncmp(s.c_str() + i, w, strlen(w)); }

} // namespace

const Lang* detect(const std::string& path, const std::string& first, const std::string& ct) {
    std::string base = path.substr(path.rfind('/') + 1);
    std::string lowerBase = base;
    std::transform(lowerBase.begin(), lowerBase.end(), lowerBase.begin(), ::tolower);
    for (auto& l : langs())
        for (const char* e : l.exts) {
            size_t n = strlen(e);
            if (e[0] != '.') {
                if (base == e) return &l;
            } else if (lowerBase.size() > n && lowerBase.compare(lowerBase.size() - n, n, e) == 0) {
                return &l;
            } else if (lowerBase == e) {   // ".bashrc", ".env"
                return &l;
            }
        }
    if (first.rfind("#!", 0) == 0) {   // a script: its interpreter
        if (first.find("python") != std::string::npos) return byName("Python");
        if (first.find("node") != std::string::npos || first.find("deno") != std::string::npos)
            return byName("JavaScript");
        if (first.find("ruby") != std::string::npos) return byName("Ruby");
        if (first.find("perl") != std::string::npos) return byName("Perl");
        if (first.find("lua") != std::string::npos) return byName("Lua");
        return byName("Shell");
    }
    if (first.rfind("<?xml", 0) == 0 || first.rfind("<!DOCTYPE", 0) == 0 || first.rfind("<html", 0) == 0)
        return byName("HTML");
    if (ct.find("shellscript") != std::string::npos) return byName("Shell");
    if (ct.find("python") != std::string::npos) return byName("Python");
    if (ct.find("javascript") != std::string::npos || ct.find("typescript") != std::string::npos)
        return byName("JavaScript");
    if (ct.find("json") != std::string::npos) return byName("JSON");
    if (ct.find("xml") != std::string::npos || ct.find("html") != std::string::npos) return byName("HTML");
    if (ct.find("yaml") != std::string::npos) return byName("YAML");
    if (ct.find("markdown") != std::string::npos) return byName("Markdown");
    if (ct.find("x-c++") != std::string::npos || ct.find("x-chdr") != std::string::npos) return byName("C++");
    if (ct.find("x-csrc") != std::string::npos) return byName("C");
    return nullptr;
}

const char* name(const Lang* l) { return l ? l->name : "Text"; }
bool prose(const Lang* l) { return !l || l->mode == Prose; }
bool monospaced(const Lang* l) { return l && l->mode == Mono; }

std::vector<std::vector<Span>> highlight(const Lang* l, const std::vector<std::string>& lines) {
    std::vector<std::vector<Span>> out(lines.size());
    if (!l || l->mode == Prose || l->mode == Mono) {
        for (size_t i = 0; i < lines.size(); i++) out[i].push_back({0, (int)lines[i].size(), Plain});
        return out;
    }
    // what runs on from the line before: a block comment, a string (its quote), a markup comment
    bool inBlock = false;
    std::string inString;   // the quote that closes it ("\"\"\"", "`")
    for (size_t li = 0; li < lines.size(); li++) {
        const std::string& s = lines[li];
        auto& sp = out[li];
        auto push = [&](size_t a, size_t b, Kind k) {
            if (b <= a) return;
            if (!sp.empty() && sp.back().kind == k && sp.back().to == (int)a) sp.back().to = (int)b;
            else sp.push_back({(int)a, (int)b, k});
        };
        size_t n = s.size(), i = 0;
        if (l->mode == Diff) {
            Kind k = Plain;
            if (s.rfind("+++", 0) == 0 || s.rfind("---", 0) == 0 || s.rfind("diff ", 0) == 0 ||
                s.rfind("index ", 0) == 0) k = Heading;
            else if (!s.empty() && s[0] == '+') k = Added;
            else if (!s.empty() && s[0] == '-') k = Removed;
            else if (s.rfind("@@", 0) == 0) k = Preproc;
            push(0, n, k);
            continue;
        }
        if (l->mode == Markup) {
            while (i < n) {
                if (inBlock) {
                    size_t e = s.find("-->", i);
                    size_t end = e == std::string::npos ? n : e + 3;
                    push(i, end, Comment);
                    i = end;
                    if (e != std::string::npos) inBlock = false;
                    continue;
                }
                if (at(s, i, "<!--")) {
                    inBlock = true;
                    continue;
                }
                if (s[i] == '<') {   // <tag attr="value">
                    size_t j = i + 1;
                    if (j < n && (s[j] == '/' || s[j] == '?' || s[j] == '!')) j++;
                    while (j < n && (identChar((unsigned char)s[j]) || s[j] == ':' || s[j] == '-' || s[j] == '.')) j++;
                    push(i, j, Tag);
                    i = j;
                    while (i < n && s[i] != '>') {
                        if (s[i] == '"' || s[i] == '\'') {
                            size_t e = s.find(s[i], i + 1);
                            size_t end = e == std::string::npos ? n : e + 1;
                            push(i, end, String);
                            i = end;
                        } else if (identStart((unsigned char)s[i])) {
                            size_t j2 = i;
                            while (j2 < n && (identChar((unsigned char)s[j2]) || s[j2] == ':' || s[j2] == '-')) j2++;
                            push(i, j2, Attr);
                            i = j2;
                        } else {
                            push(i, i + 1, Plain);
                            i++;
                        }
                    }
                    if (i < n) push(i, i + 1, Tag), i++;
                    continue;
                }
                if (s[i] == '&') {   // &amp;
                    size_t e = s.find(';', i);
                    if (e != std::string::npos && e - i < 10) {
                        push(i, e + 1, Number);
                        i = e + 1;
                        continue;
                    }
                }
                push(i, i + 1, Plain);
                i++;
            }
            continue;
        }
        // ---- code
        // the preprocessor's lines (#include, #define)
        if (l->hashPre && !inBlock && inString.empty()) {
            size_t k = s.find_first_not_of(" \t");
            if (k != std::string::npos && s[k] == '#') {
                size_t c = s.find("//", k);
                push(0, c == std::string::npos ? n : c, Preproc);
                if (c != std::string::npos) push(c, n, Comment);
                continue;
            }
        }
        bool lineStart = true;   // nothing but spaces so far (key = value)
        if (l->keys && !inBlock && inString.empty()) {   // key = / key: at the start
            size_t k = s.find_first_not_of(" \t-");
            if (k != std::string::npos && (identStart((unsigned char)s[k]) || s[k] == '[')) {
                if (s[k] == '[') {   // [section]
                    size_t e = s.find(']', k);
                    if (e != std::string::npos && l->name != std::string("CSS")) {
                        push(0, e + 1, Keyword);
                        i = e + 1;
                        lineStart = false;
                    }
                } else {
                    size_t j = k;
                    while (j < n && (identChar((unsigned char)s[j]) || s[j] == '-' || s[j] == '.' || s[j] == '[' ||
                                     s[j] == ']' ||
                                     s[j] == '@'))
                        j++;
                    size_t m = j;
                    while (m < n && s[m] == ' ') m++;
                    if (m < n && (s[m] == '=' || s[m] == ':')) {
                        push(0, k, Plain);
                        push(k, j, Attr);
                        i = j;
                        lineStart = false;
                    }
                }
            }
        }
        while (i < n) {
            if (inBlock) {
                size_t e = s.find(l->close, i);
                size_t end = e == std::string::npos ? n : e + strlen(l->close);
                push(i, end, Comment);
                i = end;
                if (e != std::string::npos) inBlock = false;
                continue;
            }
            if (!inString.empty()) {
                size_t j = i;
                bool closed = false;
                while (j < n) {
                    if (s[j] == '\\' && inString.size() == 1) {
                        j += 2;
                        continue;
                    }
                    if (at(s, j, inString.c_str())) {
                        j += inString.size();
                        closed = true;
                        break;
                    }
                    j++;
                }
                j = std::min(j, n);
                push(i, j, String);
                i = j;
                if (closed) inString.clear();
                else if (inString.size() == 1 && inString != "`") inString.clear();   // "..." ends with its line
                continue;
            }
            unsigned char c = (unsigned char)s[i];
            bool comment = false;
            for (const char* lc : l->line)
                if (at(s, i, lc) && !(lc[0] == '#' && l->dollar && i > 0 && s[i - 1] == '$')) comment = true;
            if (l->open && at(s, i, l->open)) {
                inBlock = true;
                push(i, i + strlen(l->open), Comment);
                i += strlen(l->open);
                continue;
            }
            if (comment) {
                push(i, n, Comment);
                break;
            }
            if (l->triple && (at(s, i, "\"\"\"") || at(s, i, "'''"))) {
                inString = s.substr(i, 3);
                push(i, i + 3, String);
                i += 3;
                continue;
            }
            if (strchr(l->quotes, (char)c) && c) {
                // JSON / YAML keys: a string followed by ':'
                inString = std::string(1, (char)c);
                size_t j = i + 1;
                bool closed = false;
                while (j < n) {
                    if (s[j] == '\\') {
                        j += 2;
                        continue;
                    }
                    if (s[j] == (char)c) {
                        j++;
                        closed = true;
                        break;
                    }
                    j++;
                }
                j = std::min(j, n);
                size_t m = j;
                while (m < n && s[m] == ' ') m++;
                push(i, j, l->keys && m < n && s[m] == ':' ? Attr : String);
                i = j;
                if (closed || inString != "`") inString.clear();
                lineStart = false;
                continue;
            }
            if (l->dollar && c == '$' && i + 1 < n) {   // $VAR ${VAR} $(...)
                size_t j = i + 1;
                if (s[j] == '{' || s[j] == '(') {
                    size_t e = s.find(s[j] == '{' ? '}' : ')', j);
                    j = e == std::string::npos ? n : e + 1;
                } else {
                    while (j < n && (identChar((unsigned char)s[j]) || s[j] == '@' || s[j] == '?' || s[j] == '#')) j++;
                }
                push(i, j, Type);
                i = j;
                continue;
            }
            if (isdigit(c) && (i == 0 || !identChar((unsigned char)s[i - 1]))) {
                size_t j = i + 1;
                while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '.' || s[j] == '_' || s[j] == '\'')) j++;
                push(i, j, Number);
                i = j;
                continue;
            }
            if (identStart(c) || (c == '@' && i + 1 < n && identStart((unsigned char)s[i + 1]))) {
                size_t j = i + 1;
                while (j < n && (identChar((unsigned char)s[j]) || (l->name == std::string("CSS") && s[j] == '-'))) j++;
                std::string w = s.substr(i, j - i);
                Kind k = Plain;
                if (c == '@') k = Preproc;   // decorators, attributes
                else if (l->kw.count(w)) k = Keyword;
                else if (l->types.count(w)) k = Type;
                else if (l->capsTypes && isupper(c) && w.size() > 1 && std::any_of(w.begin() + 1, w.end(), ::islower))
                    k = Type;
                else {
                    size_t m = j;
                    while (m < n && s[m] == ' ') m++;
                    if (m < n && s[m] == '(') k = Function;
                }
                push(i, j, k);
                i = j;
                lineStart = false;
                continue;
            }
            push(i, i + 1, Plain);
            if (c != ' ' && c != '\t') lineStart = false;
            i++;
        }
        (void)lineStart;
        if (sp.empty()) sp.push_back({0, 0, Plain});
    }
    return out;
}

} // namespace finder::syntax
