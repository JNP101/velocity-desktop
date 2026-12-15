#include "sphere/textedit.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>

namespace sphere {

std::string utf8Of(uint32_t c) {
    std::string s;
    if (c < 0x80) s += (char)c;
    else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) {
        s += (char)(0xE0 | (c >> 12));
        s += (char)(0x80 | ((c >> 6) & 0x3F));
        s += (char)(0x80 | (c & 0x3F));
    }
    else {
        s += (char)(0xF0 | (c >> 18));
        s += (char)(0x80 | ((c >> 12) & 0x3F));
        s += (char)(0x80 | ((c >> 6) & 0x3F));
        s += (char)(0x80 | (c & 0x3F));
    }
    return s;
}

std::string oneLine(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r' && i + 1 < s.size() && s[i + 1] == '\n') continue;   // CRLF: one space
        if (c == '\n' || c == '\r' || c == '\t') out += ' ';
        else if (c >= 0x20 && c != 0x7F) out += (char)c;
    }
    // a single trailing line break (copied from a terminal / a list) adds nothing
    while (!out.empty() && out.back() == ' ' && !s.empty() && (s.back() == '\n' || s.back() == '\r')) {
        out.pop_back();
        break;
    }
    return out;
}

void TextEdit::set(const std::string& t, size_t selFrom, size_t selTo) {
    text = t;
    anchor = std::min(selFrom, t.size());
    caret = std::min(selTo, t.size());
}

size_t TextEdit::prev(size_t i) const {
    if (i == 0) return 0;
    do i--; while (i > 0 && ((unsigned char)text[i] & 0xC0) == 0x80);
    return i;
}

size_t TextEdit::next(size_t i) const {
    if (i >= text.size()) return text.size();
    do i++; while (i < text.size() && ((unsigned char)text[i] & 0xC0) == 0x80);
    return i;
}

void TextEdit::replace(const std::string& s) {
    size_t x = a();
    text.replace(x, b() - x, s);
    caret = anchor = x + s.size();
}

bool TextEdit::key(const platform::InputEvent& e) {
    bool cmd = e.ctrl || e.super;
    auto moveTo = [&](size_t i) {
        caret = i;
        if (!e.shift) anchor = i;
    };
    switch (e.keysym) {
    case XKB_KEY_BackSpace:
        if (caret == anchor) anchor = cmd ? 0 : prev(caret);
        replace("");
        return true;
    case XKB_KEY_Delete:
        if (caret == anchor) anchor = cmd ? text.size() : next(caret);
        replace("");
        return true;
    case XKB_KEY_Left:
        if (cmd) moveTo(0);
        else if (caret != anchor && !e.shift) caret = anchor = a();
        else moveTo(prev(caret));
        return true;
    case XKB_KEY_Right:
        if (cmd) moveTo(text.size());
        else if (caret != anchor && !e.shift) caret = anchor = b();
        else moveTo(next(caret));
        return true;
    case XKB_KEY_Home: moveTo(0); return true;
    case XKB_KEY_End: moveTo(text.size()); return true;
    case XKB_KEY_a: case XKB_KEY_A:
        if (cmd) {
            selectAll();
            return true;
        }
        break;
    }
    if (e.utf32 >= 0x20 && e.utf32 != 0x7F && !cmd) {
        replace(utf8Of(e.utf32));
        return true;
    }
    return false;
}

} // namespace sphere
