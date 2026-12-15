// Quick Look's Markdown, read into blocks and styled pieces (markdown.h).
#include "markdown.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace finder::md {

namespace {

constexpr size_t npos = std::string::npos;

int indentOf(const std::string& s) {
    int n = 0;
    for (char c : s) {
        if (c == ' ') n++;
        else break;
    }
    return n;
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == npos ? "" : s.substr(a, b - a + 1);
}

bool blank(const std::string& s) { return s.find_first_not_of(" \t") == npos; }

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// ---, ***, ___ (spaces between allowed), three or more
bool isRule(const std::string& s) {
    std::string t = trim(s);
    if (t.size() < 3 || indentOf(s) > 3) return false;
    char m = t[0];
    if (m != '-' && m != '*' && m != '_') return false;
    int n = 0;
    for (char c : t) {
        if (c == m) n++;
        else if (c != ' ') return false;
    }
    return n >= 3;
}

// "## Title ##": 2, "Title"
int atxHeading(const std::string& s, std::string& text) {
    if (indentOf(s) > 3) return 0;
    std::string t = trim(s);
    int n = 0;
    while (n < (int)t.size() && t[n] == '#') n++;
    if (n < 1 || n > 6 || (n < (int)t.size() && t[n] != ' ')) return 0;
    text = trim(t.substr(n));
    size_t e = text.find_last_not_of('#');   // closing #s
    if (e == npos) text.clear();
    else if (e + 1 < text.size() && text[e] == ' ') text = trim(text.substr(0, e + 1));
    return n;
}

// "  - [x] text": indent 2, marker "-", task 1, rest "text"
bool listItem(const std::string& s, int& indent, std::string& marker, int& task, std::string& rest) {
    indent = indentOf(s);
    size_t k = (size_t)indent;
    if (k >= s.size()) return false;
    size_t after;
    if ((s[k] == '-' || s[k] == '*' || s[k] == '+') && k + 1 < s.size() && s[k + 1] == ' ') {
        marker = "•";
        after = k + 2;
    } else {
        size_t d = k;
        while (d < s.size() && d - k < 9 && std::isdigit((unsigned char)s[d])) d++;
        if (d == k || d + 1 >= s.size() || (s[d] != '.' && s[d] != ')') || s[d + 1] != ' ') return false;
        marker = s.substr(k, d - k) + ".";
        after = d + 2;
    }
    rest = s.substr(std::min(after, s.size()));
    while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
    task = -1;
    if (rest.size() >= 3 && rest[0] == '[' && rest[2] == ']' && (rest.size() == 3 || rest[3] == ' ')) {
        if (rest[1] == ' ') task = 0;
        else if (rest[1] == 'x' || rest[1] == 'X') task = 1;
        if (task >= 0) rest = trim(rest.substr(3));
    }
    return true;
}

// |---|:---:|---:|
bool tableSeparator(const std::string& s, std::vector<int>* align) {
    std::string t = trim(s);
    if (t.find('-') == npos || t.find_first_not_of("|-: ") != npos || t.find('|') == npos) return false;
    if (align) {
        align->clear();
        if (!t.empty() && t[0] == '|') t.erase(0, 1);
        if (!t.empty() && t.back() == '|') t.pop_back();
        size_t p = 0;
        while (p <= t.size()) {
            size_t e = t.find('|', p);
            std::string c = trim(t.substr(p, e == npos ? npos : e - p));
            bool l = !c.empty() && c.front() == ':', r = !c.empty() && c.back() == ':';
            align->push_back(l && r ? 1 : r ? 2 : 0);
            if (e == npos) break;
            p = e + 1;
        }
    }
    return true;
}

// a table row's cells: split at | (not \| or inside `code`)
std::vector<std::string> cellsOf(const std::string& s) {
    std::string t = trim(s);
    if (!t.empty() && t[0] == '|') t.erase(0, 1);
    if (!t.empty() && t.back() == '|' && (t.size() < 2 || t[t.size() - 2] != '\\')) t.pop_back();
    std::vector<std::string> out;
    std::string cur;
    bool code = false;
    for (size_t i = 0; i < t.size(); i++) {
        if (t[i] == '\\' && i + 1 < t.size() && t[i + 1] == '|') {
            cur += '|';
            i++;
        } else if (t[i] == '`') {
            code = !code;
            cur += '`';
        } else if (t[i] == '|' && !code) {
            out.push_back(trim(cur));
            cur.clear();
        } else {
            cur += t[i];
        }
    }
    out.push_back(trim(cur));
    return out;
}

// <h2 ...>: 2
int htmlHeading(const std::string& s) {
    std::string t = lower(trim(s));
    if (t.size() > 3 && t[0] == '<' && t[1] == 'h' && t[2] >= '1' && t[2] <= '6' && (t[3] == '>' || t[3] == ' '))
        return t[2] - '0';
    return 0;
}

std::string attr(const std::string& tag, const char* name) {
    std::string lt = lower(tag), key = std::string(name) + "=";
    for (size_t p = lt.find(key); p != npos; p = lt.find(key, p + 1)) {
        if (p > 0 && !std::isspace((unsigned char)lt[p - 1])) continue;
        size_t v = p + key.size();
        if (v >= tag.size()) return "";
        char q = tag[v];
        if (q == '"' || q == '\'') {
            size_t e = tag.find(q, v + 1);
            return tag.substr(v + 1, e == npos ? npos : e - v - 1);
        }
        size_t e = tag.find_first_of(" />", v);
        return tag.substr(v, e == npos ? npos : e - v);
    }
    return "";
}

size_t matchBracket(const std::string& s, size_t open) {
    int depth = 0;
    for (size_t i = open; i < s.size(); i++) {
        if (s[i] == '\\') {
            i++;
            continue;
        }
        if (s[i] == '`') {   // brackets in code don't count
            size_t e = s.find('`', i + 1);
            if (e == npos) return npos;
            i = e;
            continue;
        }
        if (s[i] == '[') depth++;
        else if (s[i] == ']' && --depth == 0) return i;
    }
    return npos;
}

size_t closeParen(const std::string& s, size_t open) {
    int depth = 0;
    for (size_t i = open; i < s.size(); i++) {
        if (s[i] == '(') depth++;
        else if (s[i] == ')' && --depth == 0) return i;
    }
    return npos;
}

void add(Spans& out, std::string t, int style) {
    if (t.empty()) return;
    if (!(style & Code)) {   // runs of spaces read as one
        std::string c;
        for (char ch : t)
            if (ch != ' ' || c.empty() || c.back() != ' ') c += ch;
        if (!out.empty() && out.back().text.size() && out.back().text.back() == ' ' && c[0] == ' ') c.erase(0, 1);
        t = c;
        if (t.empty()) return;
    }
    if (!out.empty() && out.back().style == style && !(style & (Badge | Code)) && out.back().text != "\n")
        out.back().text += t;
    else out.push_back({t, style});
}

struct Entity { const char* name; const char* text; };
const Entity kEntities[] = {{"amp", "&"}, {"lt", "<"},  {"gt", ">"},  {"quot", "\""}, {"apos", "'"}, {"#39", "'"},
                            {"nbsp", " "}, {"copy", "©"}, {"reg", "®"}, {"mdash", "—"}, {"ndash", "–"}, {"hellip", "…"},
                            {"rarr", "→"}, {"larr", "←"}, {"times", "×"}, {"trade", "™"}};

void parseInline(const std::string& s, int base, Spans& out) {
    int style = base;
    std::string buf;
    auto flush = [&] {
        add(out, buf, style);
        buf.clear();
    };
    for (size_t i = 0; i < s.size();) {
        char c = s[i];
        if (c == '\n') {
            flush();
            out.push_back({"\n", style});
            i++;
            continue;
        }
        if (c == '\\' && i + 1 < s.size() && std::ispunct((unsigned char)s[i + 1])) {
            buf += s[i + 1];
            i += 2;
            continue;
        }
        if (c == '`') {
            size_t n = 0;
            while (i + n < s.size() && s[i + n] == '`') n++;
            size_t e = s.find(std::string(n, '`'), i + n);
            if (e != npos) {
                flush();
                std::string t = s.substr(i + n, e - i - n);
                if (t.size() >= 2 && t.front() == ' ' && t.back() == ' ') t = t.substr(1, t.size() - 2);
                add(out, t, style | Code);
                i = e + n;
                continue;
            }
            buf.append(n, '`');
            i += n;
            continue;
        }
        if ((c == '*' || c == '_') && i + 1 < s.size() && s[i + 1] == c &&
            (c == '*' || i == 0 || !std::isalnum((unsigned char)s[i - 1]))) {
            size_t e = s.find(std::string(2, c), i + 2);
            if (e != npos && e > i + 2) {
                flush();
                parseInline(s.substr(i + 2, e - i - 2), style | Bold, out);
                i = e + 2;
                continue;
            }
        }
        if (c == '*' && i + 1 < s.size() && s[i + 1] != ' ' && s[i + 1] != '*') {   // *emphasis*: the marks left out
            size_t e = s.find('*', i + 1);
            if (e != npos && s[e - 1] != ' ') {
                flush();
                parseInline(s.substr(i + 1, e - i - 1), style, out);
                i = e + 1;
                continue;
            }
        }
        if (c == '~' && s.compare(i, 2, "~~") == 0) {
            size_t e = s.find("~~", i + 2);
            if (e != npos) {
                flush();
                parseInline(s.substr(i + 2, e - i - 2), style | Strike, out);
                i = e + 2;
                continue;
            }
        }
        if (c == '!' && i + 1 < s.size() && s[i + 1] == '[') {   // a picture: its alt text, as a badge
            size_t b = matchBracket(s, i + 1);
            if (b != npos && b + 1 < s.size() && s[b + 1] == '(') {
                size_t p = closeParen(s, b + 1);
                if (p != npos) {
                    flush();
                    add(out, trim(s.substr(i + 2, b - i - 2)), Badge | (style & Link));
                    i = p + 1;
                    continue;
                }
            }
        }
        if (c == '[') {   // [text](url), [text][ref]: the text, as a link
            size_t b = matchBracket(s, i);
            if (b != npos && b + 1 < s.size() && (s[b + 1] == '(' || s[b + 1] == '[')) {
                size_t p = s[b + 1] == '(' ? closeParen(s, b + 1) : s.find(']', b + 2);
                if (p != npos) {
                    flush();
                    parseInline(s.substr(i + 1, b - i - 1), style | Link, out);
                    i = p + 1;
                    continue;
                }
            }
        }
        if (c == '<') {
            size_t e = s.find('>', i);
            if (e != npos) {
                std::string tag = s.substr(i + 1, e - i - 1);
                if (tag.rfind("http://", 0) == 0 || tag.rfind("https://", 0) == 0 ||
                    (tag.find('@') != npos && tag.find(' ') == npos)) {   // <https://...>, <me@example.org>
                    flush();
                    add(out, tag, style | Link);
                    i = e + 1;
                    continue;
                }
                if (!tag.empty() && (std::isalpha((unsigned char)tag[0]) || tag[0] == '/' || tag[0] == '!')) {
                    flush();
                    bool close = tag[0] == '/';
                    std::string name =
                        lower(tag.substr(close ? 1 : 0, tag.find_first_of(" />", close ? 1 : 0) - (close ? 1 : 0)));
                    if (name == "img") {
                        std::string alt = attr(tag, "alt");
                        if (!alt.empty()) add(out, alt, Badge | (style & Link));
                    } else if (name == "br") {
                        out.push_back({"\n", style});
                    } else if (name == "a") {
                        style = close ? (style & ~Link) | (base & Link) : style | Link;
                    } else if (name == "b" || name == "strong") {
                        style = close ? (style & ~Bold) | (base & Bold) : style | Bold;
                    } else if (name == "code" || name == "kbd" || name == "tt") {
                        style = close ? (style & ~Code) | (base & Code) : style | Code;
                    } else if (name == "s" || name == "del" || name == "strike") {
                        style = close ? (style & ~Strike) | (base & Strike) : style | Strike;
                    }
                    i = e + 1;
                    continue;
                }
            }
        }
        if (c == '&') {
            size_t e = s.find(';', i);
            if (e != npos && e - i <= 8) {
                std::string n = s.substr(i + 1, e - i - 1);
                bool found = false;
                for (const Entity& en : kEntities)
                    if (n == en.name) {
                        buf += en.text;
                        found = true;
                        break;
                    }
                if (found) {
                    i = e + 1;
                    continue;
                }
            }
        }
        // a bare address
        if (!(style & Link) && (s.compare(i, 8, "https://") == 0 || s.compare(i, 7, "http://") == 0)) {
            size_t e = i;
            while (e < s.size() && !std::isspace((unsigned char)s[e]) && s[e] != ')' && s[e] != '>' && s[e] != '<') e++;
            while (e > i && std::strchr(".,;:!?'\"", s[e - 1])) e--;
            flush();
            add(out, s.substr(i, e - i), style | Link);
            i = e;
            continue;
        }
        buf += c;
        i++;
    }
    flush();
}

// a line that is nothing but HTML tags (none showing anything): <p align="center">, </picture>
bool tagsOnly(const std::string& s) {
    std::string t = trim(s);
    if (t.empty() || t[0] != '<') return false;
    Spans sp;
    parseInline(t, Plain, sp);
    for (const Span& x : sp)
        if (x.text != "\n" && !blank(x.text)) return false;
    return true;
}

const struct { const char* tag; Callout kind; } kCallouts[] = {
    {"[!NOTE]", Note}, {"[!TIP]", Tip}, {"[!IMPORTANT]", Important}, {"[!WARNING]", Warning}, {"[!CAUTION]", Caution}};

} // namespace

Spans inlines(const std::string& s) {
    Spans out;
    parseInline(s, Plain, out);
    while (!out.empty() && (out.back().text == "\n" || blank(out.back().text))) out.pop_back();   // no trailing break
    if (!out.empty() && !(out[0].style & (Code | Badge))) {   // nor leading space
        std::string& t = out[0].text;
        t.erase(0, std::min(t.size(), t.find_first_not_of(' ')));
        if (t.empty()) out.erase(out.begin());
    }
    return out;
}

std::vector<Block> parse(const std::vector<std::string>& lines) {
    std::vector<Block> out;
    std::vector<std::string> raw;   // the text of each block, joined over its lines; spans made at the end
    int open = -1;                  // the block more text joins (a paragraph, list item or quote)
    int openLines = 0;
    bool afterBlank = true, inComment = false, inQuote = false;
    int quoteRun = 0;
    Callout callout = NoCallout;
    auto push = [&](Block b, std::string text = "") {
        out.push_back(std::move(b));
        raw.push_back(std::move(text));
        return (int)out.size() - 1;
    };
    auto join = [&](const std::string& more) {   // a line more of the open block
        std::string& r = raw[open];
        bool hard = (r.size() >= 2 && r.compare(r.size() - 2, 2, "  ") == 0) || (!r.empty() && r.back() == '\\');
        if (!r.empty() && r.back() == '\\') r.pop_back();
        r += hard ? "\n" : " ";
        r += trim(more);
        openLines++;
    };
    const size_t n = lines.size();
    for (size_t i = 0; i < n; i++) {
        const std::string& s = lines[i];
        // <!-- comments -->
        if (inComment) {
            if (s.find("-->") != npos) inComment = false;
            continue;
        }
        if (trim(s).rfind("<!--", 0) == 0) {
            if (s.find("-->") == npos) inComment = true;
            continue;
        }
        std::string t = trim(s);
        int ind = indentOf(s);
        bool quote = ind < 4 && !t.empty() && t[0] == '>';
        if (inQuote && !quote && (blank(s) || open < 0 || out[open].kind != Quote)) {   // the quote ends
            inQuote = false;
            callout = NoCallout;
        }
        // ``` code ```
        if (ind < 4 && (t.rfind("```", 0) == 0 || t.rfind("~~~", 0) == 0)) {
            char f = t[0];
            size_t fl = t.find_first_not_of(f);
            fl = fl == npos ? t.size() : fl;
            Block b;
            b.kind = CodeBlock;
            b.line = (int)i;
            b.lang = trim(t.substr(fl));
            b.lang = b.lang.substr(0, b.lang.find_first_of(" {,"));
            size_t j = i + 1;
            for (; j < n; j++) {
                std::string u = trim(lines[j]);
                if (u.size() >= fl && u.find_first_not_of(f) == npos) break;   // the closing fence
                std::string l = lines[j];
                int strip = std::min(ind, indentOf(l));
                b.code.push_back(l.substr(strip));
            }
            push(std::move(b));
            i = j;
            open = -1;
            afterBlank = false;
            continue;
        }
        if (blank(s)) {
            open = -1;
            afterBlank = true;
            continue;
        }
        // > quotes, > [!NOTE] callouts
        if (quote) {
            std::string rest = t.substr(1);
            if (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
            while (!trim(rest).empty() && trim(rest)[0] == '>') {   // nested: as one level
                rest = trim(rest).substr(1);
            }
            if (!inQuote) {
                inQuote = true;
                quoteRun++;
                callout = NoCallout;
            }
            std::string rt = trim(rest);
            bool isCallout = false;
            for (auto& c : kCallouts)
                if (lower(rt).rfind(lower(c.tag), 0) == 0) {
                    callout = c.kind;
                    Block b;
                    b.kind = Quote;
                    b.callout = callout;
                    b.title = true;
                    b.quoteRun = quoteRun;
                    b.line = (int)i;
                    push(std::move(b));
                    std::string after = trim(rt.substr(std::strlen(c.tag)));
                    open = -1;
                    if (!after.empty()) {
                        Block p;
                        p.kind = Quote;
                        p.callout = callout;
                        p.quoteRun = quoteRun;
                        p.line = (int)i;
                        open = push(std::move(p), after);
                        openLines = 1;
                    }
                    isCallout = true;
                    break;
                }
            if (isCallout) {
                afterBlank = false;
                continue;
            }
            if (rt.empty()) {   // ">": a new paragraph in the quote
                open = -1;
                continue;
            }
            std::string text = rt, hText, marker, itemRest;
            int ii, task;
            if (atxHeading(rt, hText)) text = "**" + hText + "**";
            else if (listItem(rest, ii, marker, task, itemRest))
                text = (task == 1 ? "☑ " : task == 0 ? "☐ " : marker + " ") + itemRest;
            if (open >= 0 && out[open].kind == Quote && text == rt) {
                join(text);
            } else {
                Block b;
                b.kind = Quote;
                b.callout = callout;
                b.quoteRun = quoteRun;
                b.line = (int)i;
                open = push(std::move(b), text);
                openLines = 1;
            }
            afterBlank = false;
            continue;
        }
        // a paragraph's line under it: === or --- makes it a heading
        if (open >= 0 && out[open].kind == Para && openLines == 1 && ind < 4 && !t.empty() &&
            t.find_first_not_of('=') == npos) {
            out[open].kind = Heading;
            out[open].level = 1;
            open = -1;
            continue;
        }
        if (open >= 0 && out[open].kind == Para && openLines == 1 && ind < 4 && t.size() >= 2 &&
            t.find_first_not_of('-') == npos) {
            out[open].kind = Heading;
            out[open].level = 2;
            open = -1;
            continue;
        }
        if (isRule(s)) {
            Block b;
            b.kind = Rule;
            b.line = (int)i;
            push(std::move(b));
            open = -1;
            afterBlank = false;
            continue;
        }
        std::string hText;
        if (int lv = atxHeading(s, hText)) {
            Block b;
            b.kind = Heading;
            b.level = lv;
            b.line = (int)i;
            push(std::move(b), hText);
            open = -1;
            afterBlank = false;
            continue;
        }
        if (int lv = htmlHeading(s)) {
            Block b;
            b.kind = Heading;
            b.level = lv;
            b.line = (int)i;
            std::string all = t;   // the heading may close on a later line
            size_t j = i;
            std::string close = "</h" + std::to_string(lv);
            while (lower(all).find(close) == npos && j + 1 < n && j - i < 6) all += " " + trim(lines[++j]);
            i = j;
            push(std::move(b), all);
            open = -1;
            afterBlank = false;
            continue;
        }
        // | a | b | over |---|---|: a table
        if (t.find('|') != npos && i + 1 < n && tableSeparator(lines[i + 1], nullptr)) {
            Block b;
            b.kind = Table;
            b.line = (int)i;
            tableSeparator(lines[i + 1], &b.align);
            std::vector<std::vector<std::string>> cells{cellsOf(s)};
            size_t j = i + 2;
            for (; j < n && !blank(lines[j]) && lines[j].find('|') != npos; j++) cells.push_back(cellsOf(lines[j]));
            size_t cols = b.align.size();
            for (auto& r : cells) cols = std::max(cols, r.size());
            b.align.resize(cols, 0);
            for (auto& r : cells) {
                std::vector<Spans> row;
                for (size_t c = 0; c < cols; c++) row.push_back(c < r.size() ? inlines(r[c]) : Spans{});
                b.rows.push_back(std::move(row));
            }
            push(std::move(b));
            i = j - 1;
            open = -1;
            afterBlank = false;
            continue;
        }
        // - items, 1. items, - [ ] tasks
        int lind, task;
        std::string marker, rest;
        if (listItem(s, lind, marker, task, rest) && (lind < 4 || (!out.empty() && out.back().kind == Item))) {
            Block b;
            b.kind = Item;
            b.level = std::min(lind / 2, 4);
            b.marker = marker;
            b.task = task;
            b.tight = !out.empty() && out.back().kind == Item;
            b.line = (int)i;
            open = push(std::move(b), rest);
            openLines = 1;
            afterBlank = false;
            continue;
        }
        // four spaces in: code (not in a list, nor HTML indented in HTML: <picture>'s <img>)
        bool html = t.size() > 1 && t[0] == '<' && (std::isalpha((unsigned char)t[1]) || t[1] == '/');
        if (ind >= 4 && open < 0 && !html && (out.empty() || out.back().kind != Item)) {
            Block b;
            b.kind = CodeBlock;
            b.line = (int)i;
            size_t j = i;
            for (; j < n && (blank(lines[j]) || indentOf(lines[j]) >= 4); j++)
                b.code.push_back(blank(lines[j]) ? "" : lines[j].substr(4));
            while (!b.code.empty() && b.code.back().empty()) b.code.pop_back();
            push(std::move(b));
            i = j - 1;
            afterBlank = false;
            continue;
        }
        if (tagsOnly(s)) {   // <p align="center">, </div>: they show nothing, but end a paragraph
            open = -1;
            continue;
        }
        // text: more of the open block, or a new paragraph (a list item's after a blank line: still the item's)
        if (open >= 0) {
            join(s);
        } else if (afterBlank && ind >= 2 && !out.empty() && out.back().kind == Item) {
            open = (int)out.size() - 1;
            raw[open] += "\n";
            raw[open] += t;
            openLines++;
        } else {
            Block b;
            b.kind = Para;
            b.line = (int)i;
            open = push(std::move(b), t);
            openLines = 1;
        }
        afterBlank = false;
    }
    for (size_t k = 0; k < out.size(); k++) {
        if (out[k].kind == Para || out[k].kind == Heading || out[k].kind == Item || out[k].kind == Quote) {
            if (!(out[k].kind == Quote && out[k].title)) out[k].spans = inlines(raw[k]);
        }
    }
    // paragraphs that came out empty (pictures with no alt text): gone
    out.erase(std::remove_if(out.begin(), out.end(),
                             [](const Block& b) { return (b.kind == Para || b.kind == Heading) && b.spans.empty(); }),
              out.end());
    return out;
}

} // namespace finder::md
