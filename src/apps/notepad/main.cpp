// velocity-notepad: Notepad, a plain text editor. One document per window (File ▸ New opens another window).
// Files are read as UTF-8, or in the encoding they came in (UTF-16, Thai TIS-620, Windows-1252), and written
// back that way, Windows line ends kept (textfile.cpp). Lines wrap at the window's edge (View ▸ Wrap Lines);
// a monospaced font or the system's, bigger and smaller; line numbers in a gutter. Find and Replace in a bar
// under the toolbar, Go to Line, undo back to the file as it was opened. Opens the files it is given, files
// dropped on the window and those chosen with Open… (the desktop's file chooser); Save As… asks the same
// chooser where. Closing with changes not saved asks first. A file changed by another program is read again
// while there are no changes here.
//
// The text is one string (a TextEdit, so the right-click menu works on it as on any field), with where each
// line starts and, per line, where its wrapped rows start. An edit updates only the lines it touched.
#include "textfile.h"

#include "sphere/app.h"
#include "sphere/system.h"
#include "sphere/sysinfo.h"

#include <glib.h>
#include <linux/input-event-codes.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <sstream>
#include <unordered_map>

using namespace sphere;
using namespace text;
namespace fs = std::filesystem;

namespace {

enum {
    ActNew = 1, ActOpen, ActSave, ActSaveAs, ActRevert,
    ActUndo, ActRedo, ActCut, ActCopy, ActPaste, ActDelete, ActSelectAll,
    ActFind, ActReplace, ActFindNext, ActFindPrev, ActUseSelection, ActGoTo, ActDateTime,
    ActWrap, ActNumbers, ActMono, ActBigger, ActSmaller, ActActualSize, ActCrlf,
    ActEncoding = 100   // + the index in notepad::encodings()
};

constexpr float kToolbarH = 52, kStatusH = 28, kFindRowH = 40, kPadX = 14, kPadY = 8, kBarW = 6;
constexpr float kDefaultSize = 13, kMinSize = 9, kMaxSize = 40;
constexpr int kTabStop = 4;   // spaces a tab is wide
const Color kRed = Color::rgb(255, 69, 58), kOrange = Color::rgb(255, 159, 10);
const Color kMatch = Color::rgb(255, 214, 10);

// what joins the character before it (one caret step, one width): combining marks (Thai vowels and tone marks
// above and below), joiners, variation selectors, skin tones and the tags of flags
bool joins(uint32_t cp) {
    return g_unichar_ismark(cp) || cp == 0x200D || (cp >= 0xFE00 && cp <= 0xFE0F) || cp == 0x20E3 ||
           (cp >= 0x1F3FB && cp <= 0x1F3FF) || (cp >= 0xE0020 && cp <= 0xE007F);
}

// a flag is two of these, one picture
bool regional(uint32_t cp) { return cp >= 0x1F1E6 && cp <= 0x1F1FF; }

uint32_t cpAt(const std::string& s, size_t i) {
    if (i >= s.size()) return 0;
    return text::nextCodepoint(s, i);
}

// a word's characters (letters, digits, _) or not
int charClass(uint32_t cp) {
    if (cp == ' ' || cp == '\t' || cp == '\n') return 0;
    if (cp == '_' || g_unichar_isalnum(cp) || g_unichar_ismark(cp)) return 1;
    return 2;
}

unsigned char lowerAscii(unsigned char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

struct Undo {
    size_t at = 0;
    std::string removed, inserted;
    size_t caret = 0, anchor = 0;   // the selection before it
    int kind = 0;                   // Typing / Backspace / ForwardDelete: one after another, one step
    float t = 0;
    unsigned id = 0;
};
enum { Other = 0, Typing, Backspace, ForwardDelete };

// a line's rows when it wraps: where (bytes into the line) the second and later begin, and the widest
struct Lay {
    bool ok = false;
    std::vector<uint32_t> rows;
    float w = 0;
};

class Notepad : public App {
public:
    Notepad() : App(*findApp("notepad"), 760, 560) { setMinSize(380, 240); }

protected:
    void started(const std::vector<std::string>& args) override;
    void languageChanged() override { updateTitle(true); }
    void settingsChanged() override { fontChanged(); }
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void drag(float x, float y) override;
    void release() override { selecting_ = false; }
    void scroll(const std::string& hit, float dy) override;
    bool pointer(const platform::InputEvent& e) override;
    bool key(const platform::InputEvent& e) override;
    void tick() override;
    std::vector<Menu> menus() override;
    void action(int id) override;
    bool mayClose(Closing why) override;
    platform::DropAnswer dragOver(const platform::DragOffer& o) override {
        if (o.fromUs) return {};
        for (auto& m : o.mimes)
            if (m == "text/uri-list") return {platform::DndCopy, platform::DndCopy, "text/uri-list"};
        return {};
    }
    void drop(float, float, uint32_t, const std::string&, const std::string& data) override;

private:
    // ---- the document
    TextEdit doc_;                       // the text, the caret and the selection
    std::vector<size_t> ls_{0};          // where each line starts
    std::vector<Lay> lay_{Lay{}};
    std::vector<size_t> rowStart_{0, 1};  // the first row of each line (and the rows in all, last)
    bool rowsDirty_ = true;
    float maxW_ = 0;                     // the widest row
    unsigned version_ = 0;               // changes with every edit
    std::vector<Undo> undo_, redo_;
    unsigned nextId_ = 0, savedId_ = 0;  // the edit the file on disk has (0: none: as opened)
    std::string path_;                   // "" until saved
    notepad::TextFile file_;             // its encoding and line ends (the text is doc_'s)
    time_t mtime_ = 0;
    off_t fsize_ = -1;
    bool diskChanged_ = false;           // changed by another program while there are changes here
    float lastCheck_ = 0;

    // ---- how it is shown
    bool wrap_ = true, numbers_ = false, mono_ = true;
    float size_ = kDefaultSize;
    float rowH_ = 18, spaceW_ = 8, tabW_ = 32, ascii_[128] = {};
    std::unordered_map<std::string, float> wide_;   // the widths of other characters (with their marks)
    float layW_ = -2;                    // the width rows were wrapped at (-1: none)
    float scrollY_ = 0, scrollX_ = 0;
    float goalX_ = -1;                   // ↑ ↓: the column it keeps to
    float caretT0_ = 0;
    bool caretPhase_ = true;
    bool selecting_ = false;
    float lastClickT_ = -10;
    int clicks_ = 0;
    float scrolledAt_ = -10;
    std::string shownTitle_;
    std::string notice_;                 // a word in the status bar for a while (saved as UTF-8...)
    float noticeAt_ = -10;

    // ---- Find and Replace
    bool findOpen_ = false, replaceOpen_ = false;
    int field_ = 0;                      // where the keys go: 0 the text, 1 Find, 2 Replace
    TextEdit query_, with_;
    std::vector<size_t> matches_;
    std::string matchedQuery_;
    unsigned matchedVersion_ = ~0u;
    size_t findFrom_ = 0;                // where typing in Find searches from

    // the menu's snapshot: what the right-click menu's Cut / Paste changed is undone like any edit
    std::string before_;
    size_t beforeCaret_ = 0, beforeAnchor_ = 0;

    struct {
        bool open = false, unsaved = false;
        int then = 0;   // ActClose / ActQuit after Save or Don't Save
        std::string title, msg;
    } alert_;
    bool closeAnyway_ = false;

    // ---- the document
    size_t lines() const { return ls_.size(); }
    size_t lineAt(size_t off) const {
        return (size_t)(std::upper_bound(ls_.begin(), ls_.end(), off) - ls_.begin()) - 1;
    }
    size_t lineEnd(size_t i) const { return i + 1 < ls_.size() ? ls_[i + 1] - 1 : doc_.text.size(); }
    std::string_view lineText(size_t i) const {
        return std::string_view(doc_.text).substr(ls_[i], lineEnd(i) - ls_[i]);
    }
    unsigned topId() const { return undo_.empty() ? 0 : undo_.back().id; }
    bool dirty() const { return topId() != savedId_; }
    void setText(std::string t);
    void rawReplace(size_t a, size_t b, const std::string& s);
    void edit(size_t a, size_t b, const std::string& s, int kind = Other);
    void type(const std::string& s);
    void afterEdit();
    void undo();
    void redo();
    void menuChanged();
    size_t nextCluster(size_t p) const;
    size_t prevCluster(size_t p) const;
    size_t wordLeft(size_t p) const;
    size_t wordRight(size_t p) const;

    // ---- layout
    Font font() const { return mono_ ? Mono : Regular; }
    void fontChanged();
    float gutterW();
    Rect editorRect() const;
    Rect textRect();
    float advance(std::string_view s, size_t i, size_t& next, float x);
    void layoutLine(size_t i);
    void ensureLayout();
    size_t totalRows() const { return rowStart_.back(); }
    size_t lineOfRow(size_t row) const {
        return (size_t)(std::upper_bound(rowStart_.begin(), rowStart_.end() - 1, row) - rowStart_.begin()) - 1;
    }
    void rowBounds(size_t line, size_t r, size_t& from, size_t& to) const {
        const Lay& L = lay_[line];
        from = r == 0 ? 0 : L.rows[r - 1];
        to = r < L.rows.size() ? L.rows[r] : lineEnd(line) - ls_[line];
    }
    float xIn(std::string_view s, size_t from, size_t to);
    struct Vis { size_t row; float x; };
    Vis visOf(size_t off);
    size_t offsetAt(size_t row, float x);
    size_t posAt(float wx, float wy);
    void reveal(bool centre = false);
    void clampScroll();
    void paintText(const Rect& f, bool focused);

    // ---- moving the caret
    void moveTo(size_t p, bool extend, bool keepGoal = false);
    void moveRows(int d, bool extend);

    // ---- files
    std::string displayName() const;
    void updateTitle(bool force = false);
    void stamp();
    bool load(const std::string& path, bool keepView = false);
    void openPaths(const std::vector<std::string>& paths);
    void open();
    void save(int then = 0);
    void saveAs(int then = 0);
    void say(const std::string& s) {
        notice_ = s;
        noticeAt_ = now();
    }
    void showAlert(const std::string& title, const std::string& msg) {
        alert_ = {};
        alert_.open = true;
        alert_.title = title;
        alert_.msg = msg;
        redraw();
    }

    // ---- Find
    void openFind(bool replace);
    void closeFind();
    void findMatches();
    void findNext(bool back);
    void findTyped();
    void replaceOne();
    void replaceAll();
    bool selectionMatches();
    void goToLine();

    ui::Node& pill(const std::string& label, const std::string& hit, bool on);
    void buildFind(ui::Node& root, float width);
    void buildStatus(ui::Node& root);
};

// ======================================================================================== the document

void Notepad::setText(std::string t) {
    doc_.text = std::move(t);
    doc_.caret = doc_.anchor = 0;
    ls_.assign(1, 0);
    for (size_t i = 0; i < doc_.text.size(); i++)
        if (doc_.text[i] == '\n') ls_.push_back(i + 1);
    lay_.assign(ls_.size(), Lay{});
    rowsDirty_ = true;
    version_++;
    undo_.clear();
    redo_.clear();
    savedId_ = 0;
    scrollX_ = scrollY_ = 0;
    goalX_ = -1;
}

// the text between a and b (bytes) becomes s; the lines it touched are laid out again, the others move
void Notepad::rawReplace(size_t a, size_t b, const std::string& s) {
    size_t fl = lineAt(a), ll = lineAt(b);
    long long delta = (long long)s.size() - (long long)(b - a);
    doc_.text.replace(a, b - a, s);
    std::vector<size_t> added;
    for (size_t i = 0; i < s.size(); i++)
        if (s[i] == '\n') added.push_back(a + i + 1);
    ls_.erase(ls_.begin() + (long)fl + 1, ls_.begin() + (long)ll + 1);
    for (size_t i = fl + 1; i < ls_.size(); i++) ls_[i] = (size_t)((long long)ls_[i] + delta);
    ls_.insert(ls_.begin() + (long)fl + 1, added.begin(), added.end());
    lay_.erase(lay_.begin() + (long)fl + 1, lay_.begin() + (long)ll + 1);
    lay_.insert(lay_.begin() + (long)fl + 1, added.size(), Lay{});
    lay_[fl].ok = false;
    rowsDirty_ = true;
    version_++;
}

void Notepad::edit(size_t a, size_t b, const std::string& s, int kind) {
    a = std::min(a, doc_.text.size());
    b = std::clamp(b, a, doc_.text.size());
    if (a == b && s.empty()) return;
    Undo u{a, doc_.text.substr(a, b - a), s, doc_.caret, doc_.anchor, kind, now(), 0};
    bool merged = false;
    // typing, one Backspace after another: one step to undo (not past a save, not after a pause)
    if (kind != Other && !undo_.empty() && undo_.back().id != savedId_ && now() - undo_.back().t < 3) {
        Undo& l = undo_.back();
        if (kind == Typing && l.kind == Typing && a == b && a == l.at + l.inserted.size()) {
            l.inserted += s;
            merged = true;
        } else if (kind == Backspace && l.kind == Backspace && s.empty() && b == l.at) {
            l.at = a;
            l.removed = u.removed + l.removed;
            merged = true;
        } else if (kind == ForwardDelete && l.kind == ForwardDelete && s.empty() && a == l.at) {
            l.removed += u.removed;
            merged = true;
        }
        if (merged) l.t = now();
    }
    if (!merged) {
        u.id = ++nextId_;
        undo_.push_back(std::move(u));
        if (undo_.size() > 2000) undo_.erase(undo_.begin());
    }
    redo_.clear();
    rawReplace(a, b, s);
    doc_.caret = doc_.anchor = a + s.size();
    afterEdit();
}

void Notepad::type(const std::string& s) {
    edit(doc_.a(), doc_.b(), s, doc_.hasSelection() ? Other : Typing);
}

void Notepad::afterEdit() {
    goalX_ = -1;
    diskChanged_ = diskChanged_ && dirty();
    updateTitle();
    reveal();
    caretT0_ = now();
    redraw();
}

void Notepad::undo() {
    if (undo_.empty()) return;
    Undo u = std::move(undo_.back());
    undo_.pop_back();
    rawReplace(u.at, u.at + u.inserted.size(), u.removed);
    doc_.caret = std::min(u.caret, doc_.text.size());
    doc_.anchor = std::min(u.anchor, doc_.text.size());
    redo_.push_back(std::move(u));
    afterEdit();
}

void Notepad::redo() {
    if (redo_.empty()) return;
    Undo u = std::move(redo_.back());
    redo_.pop_back();
    rawReplace(u.at, u.at + u.removed.size(), u.inserted);
    doc_.caret = doc_.anchor = u.at + u.inserted.size();
    u.kind = Other;   // (typing after it starts a step of its own)
    undo_.push_back(std::move(u));
    afterEdit();
}

// the right-click menu changed doc_ by itself: put the old text back and make the same change as an edit
void Notepad::menuChanged() {
    std::string now = std::move(doc_.text);
    const std::string& was = before_;
    size_t p = 0, n = std::min(was.size(), now.size());
    while (p < n && was[p] == now[p]) p++;
    size_t q = 0;
    while (q < n - p && was[was.size() - 1 - q] == now[now.size() - 1 - q]) q++;
    std::string inserted = now.substr(p, now.size() - p - q);
    doc_.text = before_;
    doc_.caret = beforeCaret_;
    doc_.anchor = beforeAnchor_;
    // a paste's Windows line ends
    inserted.erase(std::remove(inserted.begin(), inserted.end(), '\r'), inserted.end());
    edit(p, was.size() - q, inserted);
    before_ = doc_.text;
    beforeCaret_ = doc_.caret;
    beforeAnchor_ = doc_.anchor;
}

size_t Notepad::nextCluster(size_t p) const {
    size_t j = doc_.next(p);
    if (regional(cpAt(doc_.text, p)) && regional(cpAt(doc_.text, j))) j = doc_.next(j);
    while (j < doc_.text.size() && joins(cpAt(doc_.text, j))) j = doc_.next(j);
    return j;
}

size_t Notepad::prevCluster(size_t p) const {
    size_t j = doc_.prev(p);
    while (j > 0 && joins(cpAt(doc_.text, j))) j = doc_.prev(j);
    if (j > 0 && regional(cpAt(doc_.text, j)) && regional(cpAt(doc_.text, doc_.prev(j)))) j = doc_.prev(j);
    return j;
}

size_t Notepad::wordLeft(size_t p) const {
    while (p > 0 && charClass(cpAt(doc_.text, doc_.prev(p))) == 0) p = doc_.prev(p);
    if (p == 0) return 0;
    int c = charClass(cpAt(doc_.text, doc_.prev(p)));
    while (p > 0 && charClass(cpAt(doc_.text, doc_.prev(p))) == c) p = doc_.prev(p);
    return p;
}

size_t Notepad::wordRight(size_t p) const {
    const size_t n = doc_.text.size();
    while (p < n && charClass(cpAt(doc_.text, p)) == 0) p = doc_.next(p);
    if (p >= n) return n;
    int c = charClass(cpAt(doc_.text, p));
    while (p < n && charClass(cpAt(doc_.text, p)) == c) p = doc_.next(p);
    return p;
}

// ============================================================================================ layout

void Notepad::fontChanged() {
    rowH_ = std::ceil(ts().lineHeight(font(), size_) * 1.18f);
    for (int c = 0x20; c < 0x7F; c++) ascii_[c] = ts().measure(font(), size_, std::string(1, (char)c));
    spaceW_ = ascii_[(int)' '];
    tabW_ = std::max(1.f, spaceW_ * kTabStop);
    wide_.clear();
    layW_ = -2;   // every line again
    redraw();
}

float Notepad::gutterW() {
    if (!numbers_) return 0;
    std::string digits(std::max<size_t>(2, std::to_string(lines()).size()), '0');
    return std::ceil(ts().measure(font(), size_ * 0.85f, digits)) + 22;
}

Rect Notepad::editorRect() const {
    // (window coordinates, as the paint boxes and the pointer have them: the shadow's margin included)
    const Rect W = window();
    float top = kToolbarH + (findOpen_ ? kFindRowH * (replaceOpen_ ? 2 : 1) : 0);
    return {W.x, W.y + top, W.w, std::max(0.f, W.h - top - kStatusH)};
}

Rect Notepad::textRect() {
    Rect e = editorRect();
    float g = gutterW();
    return {e.x + g + kPadX, e.y + kPadY, std::max(40.f, e.w - g - 2 * kPadX - kBarW), e.h - 2 * kPadY};
}

// the width of the character at i (with the marks on it) when it is at x in its row; next: the one after it
float Notepad::advance(std::string_view s, size_t i, size_t& next, float x) {
    unsigned char c = (unsigned char)s[i];
    if (c == '\t') {
        next = i + 1;
        float to = (std::floor(x / tabW_) + 1) * tabW_;
        if (to - x < spaceW_ * 0.5f) to += tabW_;
        return to - x;
    }
    if (c < 0x80) {
        next = i + 1;
        return c < 0x20 || c == 0x7F ? 0 : ascii_[c];
    }
    size_t j = i;
    uint32_t first = text::nextCodepoint(s, j);
    if (regional(first) && j < s.size()) {
        size_t k = j;
        if (regional(text::nextCodepoint(s, k))) j = k;
    }
    bool afterJoiner = false;
    while (j < s.size()) {
        size_t k = j;
        uint32_t n = text::nextCodepoint(s, k);
        if (!afterJoiner && !joins(n)) break;
        afterJoiner = n == 0x200D;
        j = k;
    }
    next = j;
    std::string key(s.substr(i, j - i));
    if (auto it = wide_.find(key); it != wide_.end()) return it->second;
    if (wide_.size() > 30000) wide_.clear();
    float w = ts().measure(font(), size_, key);
    wide_.emplace(std::move(key), w);
    return w;
}

// a line's rows: broken after the last space that fits, else where the row is full (Thai has no spaces
// between words: anywhere between its characters)
void Notepad::layoutLine(size_t i) {
    Lay& L = lay_[i];
    L.rows.clear();
    L.w = 0;
    L.ok = true;
    std::string_view s = lineText(i);
    float x = 0, xBrk = 0;
    size_t rowStart = 0, brk = 0;
    for (size_t p = 0; p < s.size();) {
        size_t n = p;
        float a = advance(s, p, n, x);
        bool space = s[p] == ' ' || s[p] == '\t';
        if (layW_ > 0 && !space && x + a > layW_ && p > rowStart) {
            bool atSpace = brk > rowStart;
            size_t at = atSpace ? brk : p;
            L.rows.push_back((uint32_t)at);
            L.w = std::max(L.w, atSpace ? xBrk : x);
            x = atSpace ? x - xBrk : 0;
            rowStart = brk = at;
            if (s[p] == '\t') a = advance(s, p, n, x);
        }
        x += a;
        p = n;
        if (space) {
            brk = p;
            xBrk = x;
        }
    }
    L.w = std::max(L.w, x);
}

void Notepad::ensureLayout() {
    float want = wrap_ ? textRect().w : -1;
    if (std::fabs(want - layW_) > 0.5f) {
        layW_ = want;
        for (Lay& l : lay_) l.ok = false;
    }
    bool any = false;
    for (size_t i = 0; i < lay_.size(); i++)
        if (!lay_[i].ok) {
            layoutLine(i);
            any = true;
        }
    if (!any && !rowsDirty_) return;
    rowStart_.resize(lay_.size() + 1);
    size_t r = 0;
    float w = 0;
    for (size_t i = 0; i < lay_.size(); i++) {
        rowStart_[i] = r;
        r += lay_[i].rows.size() + 1;
        w = std::max(w, lay_[i].w);
    }
    rowStart_[lay_.size()] = r;
    maxW_ = w;
    rowsDirty_ = false;
}

float Notepad::xIn(std::string_view s, size_t from, size_t to) {
    float x = 0;
    for (size_t p = from; p < to && p < s.size();) {
        size_t n = p;
        x += advance(s, p, n, x);
        p = n;
    }
    return x;
}

Notepad::Vis Notepad::visOf(size_t off) {
    off = std::min(off, doc_.text.size());
    size_t line = lineAt(off), col = off - ls_[line];
    const Lay& L = lay_[line];
    size_t r = (size_t)(std::upper_bound(L.rows.begin(), L.rows.end(), (uint32_t)col) - L.rows.begin());
    size_t from, to;
    rowBounds(line, r, from, to);
    return {rowStart_[line] + r, xIn(lineText(line), from, col)};
}

// the place in `row` nearest x (text coordinates)
size_t Notepad::offsetAt(size_t row, float x) {
    if (row >= totalRows()) return doc_.text.size();
    size_t line = lineOfRow(row), r = row - rowStart_[line];
    size_t from, to;
    rowBounds(line, r, from, to);
    std::string_view s = lineText(line);
    float cx = 0;
    size_t p = from;
    while (p < to) {
        size_t n = p;
        float a = advance(s, p, n, cx);
        if (x < cx + a / 2) break;
        cx += a;
        p = n;
    }
    // past the end of a wrapped row: before its last character (its end is the next row's start)
    if (p == to && r < lay_[line].rows.size() && p > from) {
        size_t q = from;
        for (size_t n = from; n < to;) {
            q = n;
            float dummy = 0;
            advance(s, n, n, dummy);
        }
        p = q;
    }
    return ls_[line] + p;
}

size_t Notepad::posAt(float wx, float wy) {
    Rect t = textRect();
    float y = wy - t.y + scrollY_;
    if (y < 0) return offsetAt(0, wx - t.x + scrollX_);
    size_t row = (size_t)(y / rowH_);
    if (row >= totalRows()) return doc_.text.size();
    return offsetAt(row, wx - t.x + scrollX_);
}

void Notepad::clampScroll() {
    Rect t = textRect();
    float maxY = std::max(0.f, totalRows() * rowH_ - t.h);
    scrollY_ = std::clamp(scrollY_, 0.f, maxY);
    float maxX = wrap_ ? 0 : std::max(0.f, maxW_ + spaceW_ * 2 - t.w);
    scrollX_ = std::clamp(scrollX_, 0.f, maxX);
}

// the caret in view (centre: in the middle of it, for Find and Go to Line)
void Notepad::reveal(bool centre) {
    ensureLayout();
    Rect t = textRect();
    Vis v = visOf(doc_.caret);
    float y = v.row * rowH_;
    if (centre && (y < scrollY_ || y + rowH_ > scrollY_ + t.h)) scrollY_ = y - (t.h - rowH_) / 2;
    else if (y < scrollY_) scrollY_ = y;
    else if (y + rowH_ > scrollY_ + t.h) scrollY_ = y + rowH_ - t.h;
    if (!wrap_) {
        if (v.x < scrollX_) scrollX_ = std::max(0.f, v.x - t.w / 3);
        else if (v.x > scrollX_ + t.w - spaceW_) scrollX_ = v.x - t.w * 2 / 3;
    }
    clampScroll();
}

void Notepad::paintText(const Rect& f, bool focused) {
    auto& R = r();
    Rect t = textRect();
    float g = gutterW();
    const size_t total = totalRows();
    if (!total) return;
    size_t first = (size_t)std::max(0.f, std::floor((scrollY_ - kPadY) / rowH_));
    size_t last = std::min(total, (size_t)std::ceil((scrollY_ + f.h) / rowH_) + 1);
    const float y0 = t.y - scrollY_, x0 = t.x - scrollX_;
    const float th = ts().lineHeight(font(), size_), dy = (rowH_ - th) / 2;
    const size_t sa = doc_.a(), sb = doc_.b();
    const bool sel = sa != sb, active = focused && field_ == 0;
    const size_t caretLine = lineAt(doc_.caret);
    findMatches();
    const size_t qlen = findOpen_ ? query_.text.size() : 0;
    Color selC = active ? kAccent.alpha(0.42f) : fg(0.16f);

    R.pushClip({f.x + g, f.y, f.w - g, f.h});
    size_t line = lineOfRow(first);
    for (size_t row = first; row < last; row++) {
        while (line + 1 < lines() && rowStart_[line + 1] <= row) line++;
        size_t r = row - rowStart_[line], from, to;
        rowBounds(line, r, from, to);
        std::string_view s = lineText(line);
        const size_t base = ls_[line];
        const float y = y0 + row * rowH_;
        const bool lastRow = r == lay_[line].rows.size();
        // the caret's line, faintly
        if (!sel && line == caretLine && active) R.rect({f.x + g, y, f.w - g, rowH_}, 0, fg(0.035f));
        // Find's matches
        if (qlen && !matches_.empty()) {
            size_t lo = base + from >= qlen ? base + from - qlen + 1 : 0;   // (one that began before the row)
            auto it = std::lower_bound(matches_.begin(), matches_.end(), lo);
            for (; it != matches_.end() && *it < base + to; ++it) {
                size_t a = std::max(*it, base + from) - base, b = std::min(*it + qlen, base + to) - base;
                float xa = xIn(s, from, a), xb = xIn(s, from, b);
                R.rect({x0 + xa - 1, y + 1, xb - xa + 2, rowH_ - 2}, 3, kMatch.alpha(0.32f));
            }
        }
        // the selection (and the line end in it)
        if (sel && sa <= base + to && sb >= base + from) {
            size_t a = std::max(sa, base + from) - base, b = std::min(sb, base + to) - base;
            float xa = xIn(s, from, a), xb = xIn(s, from, b);
            if (sb > base + to && lastRow) xb += spaceW_ * 0.6f;
            if (xb > xa) R.rect({x0 + xa, y, xb - xa, rowH_}, 0, selC);
        }
        // the text: in runs between tabs and other control characters, only what can be seen
        const float visL = scrollX_ - 2 * spaceW_, visR = scrollX_ + t.w + kPadX + 2 * spaceW_;
        float x = 0, runX = 0;
        size_t runFrom = std::string::npos;
        auto flush = [&](size_t end) {
            if (runFrom != std::string::npos && end > runFrom)
                ts().draw(R, font(), size_, x0 + runX, y + dy, s.substr(runFrom, end - runFrom), kInk);
            runFrom = std::string::npos;
        };
        for (size_t p = from; p < to;) {
            size_t n = p;
            float a = advance(s, p, n, x);
            unsigned char c = (unsigned char)s[p];
            bool draws = !(c < 0x20 || c == 0x7F) && x + a >= visL && x <= visR;
            if (!draws) flush(p);
            else if (runFrom == std::string::npos) {
                runFrom = p;
                runX = x;
            }
            x += a;
            p = n;
            if (x > visR) break;
        }
        flush(std::min(to, s.size()));
    }
    // the caret
    if (active && !sel && caretPhase_) {
        Vis v = visOf(doc_.caret);
        R.rect({std::round(x0 + v.x) - 0.75f, y0 + v.row * rowH_ + 1, 1.5f, rowH_ - 2}, 0, kAccent);
    }
    R.popClip();

    // line numbers, the first row of each line
    if (g > 0) {
        R.pushClip({f.x, f.y, g, f.h});
        float ns = size_ * 0.85f, nh = ts().lineHeight(font(), ns);
        size_t ln = lineOfRow(first);
        for (; ln < lines() && rowStart_[ln] < last; ln++) {
            if (rowStart_[ln] < first) continue;
            std::string num = std::to_string(ln + 1);
            float w = ts().measure(font(), ns, num);
            float y = y0 + rowStart_[ln] * rowH_ + (rowH_ - nh) / 2;
            ts().draw(R, font(), ns, f.x + g - 12 - w, y, num, fg(ln == caretLine ? 0.7f : 0.3f));
        }
        R.popClip();
        R.rect({f.x + g - 1, f.y, 1, f.h}, 0, kLine);
    }

    // the scroll bar, while scrolling and when the pointer is near it
    float content = total * rowH_;
    if (content > t.h) {
        float seen = now() - scrolledAt_;
        bool near = mouseX() > f.right() - 16 && mouseY() > f.y && mouseY() < f.bottom();
        float a = near ? 1.f : std::clamp(1.2f - seen, 0.f, 1.f);
        if (a > 0) {
            float h = std::max(30.f, f.h * t.h / content);
            float y = f.y + 2 + (f.h - 4 - h) * (scrollY_ / std::max(1.f, content - t.h));
            R.rect({f.right() - kBarW - 2, y, kBarW, h}, kBarW / 2, fg(0.28f * a));
        }
    }
}

// ============================================================================================ files

std::string Notepad::displayName() const {
    return path_.empty() ? tr("Untitled") : fs::path(path_).filename().string();
}

void Notepad::updateTitle(bool force) {
    std::string t = displayName();
    if (t != shownTitle_ || force) {
        shownTitle_ = t;
        setTitle(t);
    }
}

void Notepad::stamp() {
    struct stat st {};
    if (!path_.empty() && stat(path_.c_str(), &st) == 0) {
        mtime_ = st.st_mtime;
        fsize_ = st.st_size;
    } else {
        mtime_ = 0;
        fsize_ = -1;
    }
}

bool Notepad::load(const std::string& path, bool keepView) {
    notepad::TextFile tf;
    std::string err = notepad::load(path, tf);
    if (!err.empty()) {
        showAlert(tr("The document couldn't be opened."), err);
        return false;
    }
    size_t caret = doc_.caret;
    float sy = scrollY_;
    std::string text = std::move(tf.text);
    file_ = std::move(tf);
    path_ = fs::absolute(path).lexically_normal().string();
    setText(std::move(text));
    if (keepView) {
        doc_.caret = doc_.anchor = std::min(caret, doc_.text.size());
        while (doc_.caret > 0 && doc_.caret < doc_.text.size() &&
               ((unsigned char)doc_.text[doc_.caret] & 0xC0) == 0x80)
            doc_.caret = doc_.anchor = doc_.caret - 1;
        scrollY_ = sy;
    }
    stamp();
    diskChanged_ = false;
    updateTitle();
    redraw();
    return true;
}

void Notepad::openPaths(const std::vector<std::string>& paths) {
    bool here = path_.empty() && !dirty() && doc_.text.empty();
    for (const auto& p : paths) {
        if (here) {
            here = false;
            if (load(p)) continue;
            here = true;
            continue;
        }
        withToken([p](std::string token) { launch("notepad", {p}, token); });
    }
}

void Notepad::open() {
    std::string folder = path_.empty() ? sysinfo::homeDir() : fs::path(path_).parent_path().string();
    bool ok = sys::pickFiles(tr("Open"), {}, folder, true, [this](std::vector<std::string> files) {
        if (!files.empty()) openPaths(files);
    });
    if (ok) return;
    // no file chooser (xdg-desktop-portal): the path, typed
    TextQuestion q;
    q.title = tr("Open");
    q.message = tr("The file to open:");
    q.initial = folder + "/";
    q.ok = tr("Open");
    q.check = [](const std::string& s) {
        return s.empty() || access(s.c_str(), R_OK) == 0 ? std::string() : tr("There's no such file.");
    };
    q.done = [this](const std::string& s) { openPaths({s}); };
    askText(q);
}

void Notepad::save(int then) {
    if (path_.empty()) {
        saveAs(then);
        return;
    }
    notepad::TextFile f = file_;
    f.text = doc_.text;
    bool unencodable = false;
    std::string err = notepad::save(path_, f, &unencodable);
    if (unencodable) {
        // the file's own encoding has no place for some character typed here: UTF-8, which has
        f.encoding = "UTF-8";
        f.bom = false;
        err = notepad::save(path_, f);
        if (err.empty()) {
            say(trf("Saved as UTF-8: some characters have no place in %1.", file_.encoding));
            file_.encoding = "UTF-8";
            file_.bom = false;
        }
    }
    if (!err.empty()) {
        showAlert(tr("The document couldn't be saved."), err);
        return;
    }
    savedId_ = topId();
    stamp();
    diskChanged_ = false;
    updateTitle();
    redraw();
    if (then) {
        closeAnyway_ = true;
        baseAction(then);
    }
}

void Notepad::saveAs(int then) {
    std::string name = path_.empty() ? tr("Untitled") + ".txt" : fs::path(path_).filename().string();
    std::string folder = path_.empty() ? sysinfo::homeDir() : fs::path(path_).parent_path().string();
    if (path_.empty()) {
        std::error_code ec;
        std::string docs = sysinfo::homeDir() + "/Documents";
        if (fs::is_directory(docs, ec)) folder = docs;
    }
    auto saveTo = [this, then](const std::string& p) {
        if (p.empty()) return;
        path_ = fs::absolute(p).lexically_normal().string();
        save(then);
    };
    if (sys::saveFile(tr("Save As"), name, folder, saveTo)) return;
    TextQuestion q;
    q.title = tr("Save As");
    q.message = tr("Where to save the document:");
    q.initial = folder + "/" + name;
    q.ok = tr("Save");
    q.check = [](const std::string& s) {
        std::error_code ec;
        fs::path p(s);
        if (s.empty() || s.back() == '/') return std::string(" ");
        return fs::is_directory(p.parent_path().empty() ? "." : p.parent_path(), ec) ? std::string()
                                                                                     : tr("There's no such folder.");
    };
    q.done = saveTo;
    askText(q);
}

void Notepad::drop(float, float, uint32_t, const std::string&, const std::string& data) {
    std::istringstream in(data);
    std::vector<std::string> paths;
    for (std::string l; std::getline(in, l);) {
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (l.rfind("file://", 0) != 0) continue;
        if (gchar* p = g_filename_from_uri(l.c_str(), nullptr, nullptr)) {
            paths.push_back(p);
            g_free(p);
        }
    }
    if (!paths.empty()) openPaths(paths);
}

// ============================================================================================ Find

void Notepad::openFind(bool replace) {
    bool was = findOpen_;
    findOpen_ = true;
    replaceOpen_ = replace || (was && replaceOpen_);
    // the selection, if it is a few words on one line, is what to look for
    if (doc_.hasSelection() && doc_.b() - doc_.a() < 200 && doc_.selection().find('\n') == std::string::npos)
        query_.set(doc_.selection(), 0, doc_.selection().size());
    else query_.selectAll();
    field_ = replace && !query_.text.empty() && was ? 2 : 1;
    if (field_ == 2) with_.selectAll();
    findFrom_ = doc_.a();
    caretT0_ = now();
    redraw();
}

void Notepad::closeFind() {
    findOpen_ = replaceOpen_ = false;
    field_ = 0;
    caretT0_ = now();
    redraw();
}

// every place the query is (letters A-Z as a-z: the offsets stay those of the text)
void Notepad::findMatches() {
    if (matchedQuery_ == query_.text && matchedVersion_ == version_) return;
    matchedQuery_ = query_.text;
    matchedVersion_ = version_;
    matches_.clear();
    const std::string& q = query_.text;
    const std::string& s = doc_.text;
    if (q.empty() || q.size() > s.size()) return;
    std::string lq(q);
    for (auto& c : lq) c = (char)lowerAscii((unsigned char)c);
    const unsigned char f0 = (unsigned char)lq[0];
    const unsigned char f1 = f0 >= 'a' && f0 <= 'z' ? f0 - 32 : f0;
    for (size_t i = 0; i + q.size() <= s.size() && matches_.size() < 100000; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c != f0 && c != f1) continue;
        size_t k = 1;
        while (k < q.size() && lowerAscii((unsigned char)s[i + k]) == (unsigned char)lq[k]) k++;
        if (k == q.size()) {
            matches_.push_back(i);
            i += q.size() - 1;
        }
    }
}

bool Notepad::selectionMatches() {
    findMatches();
    return doc_.hasSelection() && doc_.b() - doc_.a() == query_.text.size() &&
           std::binary_search(matches_.begin(), matches_.end(), doc_.a());
}

void Notepad::findNext(bool back) {
    findMatches();
    if (matches_.empty()) return;
    size_t m;
    if (!back) {
        auto it = std::lower_bound(matches_.begin(), matches_.end(), selectionMatches() ? doc_.a() + 1 : doc_.b());
        m = it == matches_.end() ? matches_.front() : *it;
    } else {
        auto it = std::lower_bound(matches_.begin(), matches_.end(), doc_.a());
        m = it == matches_.begin() ? matches_.back() : *(it - 1);
    }
    doc_.anchor = m;
    doc_.caret = m + query_.text.size();
    goalX_ = -1;
    reveal(true);
    redraw();
}

// typing in Find: the first place from where it began
void Notepad::findTyped() {
    findMatches();
    if (matches_.empty()) {
        doc_.caret = doc_.anchor = std::min(findFrom_, doc_.text.size());
        redraw();
        return;
    }
    auto it = std::lower_bound(matches_.begin(), matches_.end(), findFrom_);
    size_t m = it == matches_.end() ? matches_.front() : *it;
    doc_.anchor = m;
    doc_.caret = m + query_.text.size();
    reveal(true);
    redraw();
}

void Notepad::replaceOne() {
    if (query_.text.empty()) return;
    if (selectionMatches()) edit(doc_.a(), doc_.b(), with_.text);
    findNext(false);
}

void Notepad::replaceAll() {
    findMatches();
    if (matches_.empty()) return;
    size_t n = matches_.size(), from = matches_.front(), to = matches_.back() + query_.text.size();
    std::string out;
    out.reserve(to - from);
    size_t p = from;
    for (size_t m : matches_) {
        out.append(doc_.text, p, m - p);
        out += with_.text;
        p = m + query_.text.size();
    }
    edit(from, to, out);
    say(trn("%1 replaced", "%1 replaced", (long long)n));
}

void Notepad::goToLine() {
    TextQuestion q;
    q.title = tr("Go to Line");
    q.message = trf("A line from 1 to %1:", lines());
    q.initial = std::to_string(lineAt(doc_.caret) + 1);
    q.ok = tr("Go");
    size_t n = lines();
    q.check = [n](const std::string& s) {
        if (s.empty()) return std::string(" ");
        for (char c : s)
            if (c < '0' || c > '9') return tr("Type a line number.");
        unsigned long long v = s.size() > 12 ? 0 : std::stoull(s);
        return v >= 1 && v <= n ? std::string() : tr("There's no such line.");
    };
    q.done = [this](const std::string& s) {
        size_t l = std::min<size_t>(std::stoull(s), lines()) - 1;
        field_ = 0;
        moveTo(ls_[l], false);
        reveal(true);
    };
    askText(q);
}

// ======================================================================================= the caret

void Notepad::moveTo(size_t p, bool extend, bool keepGoal) {
    doc_.caret = std::min(p, doc_.text.size());
    if (!extend) doc_.anchor = doc_.caret;
    if (!keepGoal) goalX_ = -1;
    caretT0_ = now();
    reveal();
    redraw();
}

void Notepad::moveRows(int d, bool extend) {
    ensureLayout();
    // with a selection and no Shift: from its start (up) or end (down)
    size_t from = !extend && doc_.hasSelection() ? (d < 0 ? doc_.a() : doc_.b()) : doc_.caret;
    Vis v = visOf(from);
    if (goalX_ < 0) goalX_ = v.x;
    long long row = (long long)v.row + d;
    size_t p;
    if (row < 0) p = 0;
    else if (row >= (long long)totalRows()) p = doc_.text.size();
    else p = offsetAt((size_t)row, goalX_);
    moveTo(p, extend, true);
}

// ============================================================================================ building

ui::Node& Notepad::pill(const std::string& label, const std::string& hit, bool on) {
    auto& L = layout();
    auto& R = r();
    float w = std::ceil(ts().measure(Regular, 12, label)) + 24;
    ui::Node& n = L.box().size(w, 26);
    if (on) n.hit(hit);
    bool hot = on && hover() == hit;
    n.onPaint([this, &R, label, hot, on](const Rect& f) {
        R.rect(f, 13, fg(hot ? 0.16f : 0.1f));
        ts().drawIn(R, Regular, 12, f, label, fg(on ? 0.92f : 0.35f), 1);
    });
    return n;
}

void Notepad::buildFind(ui::Node& root, float width) {
    auto& L = layout();
    auto& R = r();
    findMatches();
    float h = kFindRowH * (replaceOpen_ ? 2 : 1);
    ui::Node& bar = L.box().absolute(0, kToolbarH).size(width, h).column();
    bar.onPaint([&R, width](const Rect& f) {
        R.rect(f, 0, fg(0.03f));
        R.rect({f.x, f.y, width, 1}, 0, kLine);
        R.rect({f.x, f.bottom() - 1, width, 1}, 0, kLine);
    });
    // how many, and which one is selected
    std::string count;
    if (!query_.text.empty()) {
        if (matches_.empty()) count = tr("Not found");
        else if (selectionMatches()) {
            size_t i = (size_t)(std::lower_bound(matches_.begin(), matches_.end(), doc_.a()) - matches_.begin());
            count = trf("%1 of %2", i + 1, matches_.size());
        } else count = trn("%1 match", "%1 matches", (long long)matches_.size());
    }
    bool none = !query_.text.empty() && matches_.empty();
    auto field = [&](TextEdit& t, const std::string& hit, int which, const std::string& placeholder,
                     const std::string& right) -> ui::Node& {
        ui::Node& n = L.box().grow().shrink(1).h(26).hit(hit);
        bool on = field_ == which;
        n.onPaint([this, &R, &t, on, placeholder, right, none, which](const Rect& f) {
            float rw = right.empty() ? 0 : ts().measure(Regular, 11.5f, right) + 12;
            drawTextField(t, f, 12.5f, 0, caretT0_, on);
            if (!on) R.rectBorder(f, 5, Color::black(0), 1, fg(0.14f));
            if (t.text.empty() && !on) ts().draw(R, Regular, 12.5f, f.x + 7, f.cy() - 8, placeholder, fg(0.35f));
            if (!right.empty())
                ts().draw(R, Regular, 11.5f, f.right() - rw, f.cy() - 7.5f, right,
                          none && which == 1 ? kRed : fg(0.45f));
        });
        return n;
    };
    ui::Node& r1 = L.box().row().h(kFindRowH).pad(12, 0).gap(8).align(YGAlignCenter);
    r1.add(field(query_, "find:field", 1, tr("Find"), count));
    for (auto [hit, sym] : {std::pair{"find:prev", "chevron.left"}, std::pair{"find:next", "chevron.right"}}) {
        std::string h = hit, s = sym;
        bool on = !matches_.empty(), hot = on && hover() == h;
        ui::Node& b = L.box().size(30, 26);
        if (on) b.hit(h);
        b.onPaint([this, &R, s, on, hot](const Rect& f) {
            R.rect(f, 13, fg(hot ? 0.16f : 0.1f));
            symbol(f.inset(9, 7), s, fg(on ? 0.9f : 0.3f), 0);
        });
        r1.add(b);
    }
    r1.add(pill(tr("Done"), "find:done", true));
    bar.add(r1);
    if (replaceOpen_) {
        ui::Node& r2 = L.box().row().h(kFindRowH).pad(12, 0).gap(8).align(YGAlignCenter).padEdge(YGEdgeTop, 0);
        r2.add(field(with_, "find:with", 2, tr("Replace With"), ""));
        r2.add(pill(tr("Replace"), "find:replace", !matches_.empty()));
        r2.add(pill(tr("Replace All"), "find:all", !matches_.empty()));
        bar.add(r2);
    }
    root.add(bar);
}

void Notepad::buildStatus(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    size_t line = lineAt(doc_.caret);
    size_t col = (size_t)g_utf8_strlen(doc_.text.data() + ls_[line], (gssize)(doc_.caret - ls_[line])) + 1;
    std::string left = trf("Line %1, Column %2", line + 1, col);
    if (doc_.hasSelection()) {
        long long n = g_utf8_strlen(doc_.text.data() + doc_.a(), (gssize)(doc_.b() - doc_.a()));
        left += "   " + trn("%1 character selected", "%1 characters selected", n);
    }
    std::string enc = file_.encoding, right;
    int count = 0;
    const notepad::Encoding* es = notepad::encodings(&count);
    for (int i = 0; i < count; i++)
        if (file_.encoding == es[i].name) enc = tr(es[i].label);
    right = enc + "  ·  " + (file_.crlf ? "Windows (CRLF)" : "Unix (LF)");
    std::string middle;
    Color mc = kInk2;
    if (diskChanged_) {
        middle = tr("Changed by another app");
        mc = kOrange;
    } else if (!notice_.empty() && now() - noticeAt_ < 6) {
        middle = notice_;
    }
    ui::Node& bar = L.box().absolute(0, W.h - kStatusH).size(W.w, kStatusH);
    bar.onPaint([this, &R, left, right, middle, mc](const Rect& f) {
        R.rect({f.x, f.y, f.w, 1}, 0, kLine);
        float rw = ts().measure(Regular, 11.5f, right);
        float lw = ts().measure(Regular, 11.5f, left);
        ts().draw(R, Regular, 11.5f, f.x + 16, f.cy() - 7.5f, left, kInk2);
        ts().draw(R, Regular, 11.5f, f.right() - 16 - rw, f.cy() - 7.5f, right, kInk2);
        if (!middle.empty()) {
            float room = f.w - lw - rw - 80;
            std::string m = ts().ellipsize(Regular, 11.5f, middle, room);
            ts().draw(R, Regular, 11.5f, f.x + 16 + lw + 30, f.cy() - 7.5f, m, mc);
        }
    });
    root.add(bar);
}

void Notepad::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    ensureLayout();
    clampScroll();
    root.onPaint([&R](const Rect& f) { R.rect(f, kWinR, kContent); });

    Rect er = editorRect();
    ui::Node& ed = L.box().absolute(er.x - W.x, er.y - W.y).size(er.w, er.h).clip().hit("editor");
    ed.onPaint([this, focused](const Rect& f) { paintText(f, focused); });
    root.add(ed);

    // the toolbar: the document's name and where it is, New, Open, Find
    ui::Node& tb = L.box().absolute(0, 0).size(W.w, kToolbarH).row().padEdge(YGEdgeLeft, titleX())
                       .padEdge(YGEdgeRight, 12).gap(10).align(YGAlignCenter).hit("title");
    ui::Node& title = L.box().column().grow().shrink(1).justify(YGJustifyCenter);
    title.add(L.label(displayName(), kTitleFont, 15, kInk).shrink(1));
    std::string sub;
    if (!path_.empty()) {
        sub = fs::path(path_).parent_path().string();
        std::string home = sysinfo::homeDir();
        if (!home.empty() && sub.rfind(home, 0) == 0) sub = "~" + sub.substr(home.size());
    }
    if (dirty()) sub += (sub.empty() ? "" : " — ") + tr("Edited");
    if (!sub.empty()) title.add(L.label(sub, Regular, 11, kInk2).shrink(1));
    tb.add(title);
    ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
    c.onPaint([&R](const Rect& f) { capsule(R, f); });
    for (auto [hit, sym] : {std::pair{"tb:new", "square.and.pencil"}, std::pair{"tb:open", "folder"},
                            std::pair{"tb:find", "magnifyingglass"}}) {
        std::string h = hit, s = sym;
        bool hot = hover() == h, lit = h == "tb:find" && findOpen_;
        ui::Node& n = L.box().size(40, 30).center().hit(h);
        n.onPaint([this, &R, s, hot, lit](const Rect& f) {
            if (hot || lit) R.rect(f, 15, fg(lit ? 0.14f : 0.09f));
            symbol(f.inset(12, 8), s, fg(0.92f), 0);
        });
        c.add(n);
    }
    tb.add(c);
    root.add(tb);
    if (!findOpen_) {
        ui::Node& line = L.box().absolute(0, kToolbarH).size(W.w, 1);
        line.onPaint([this, &R](const Rect& f) {
            if (scrollY_ > 0) R.rect(f, 0, kLine);
        });
        root.add(line);
    }
    if (findOpen_) buildFind(root, W.w);
    buildStatus(root);

    auto p = presence("alert", alert_.open, 0.96f);
    if (p.visible) {
        ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("alert:dim");
        dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
        std::vector<AlertButton> btns;
        if (alert_.unsaved)
            btns = {{tr("Save"), "alert:save", true},
                    {tr("Don't Save"), "alert:discard", false, false, true, true},
                    {tr("Cancel"), "alert:cancel", false, true}};
        else btns = {{tr("OK"), "alert:cancel", true}};
        dim.add(alertCard(alert_.title, alert_.msg, btns, {}, alert_.unsaved ? 300 : 280));
        root.add(pop(dim, p));
    }
}

// ============================================================================================ input

void Notepad::started(const std::vector<std::string>& args) {
    auto& s = settings();
    // (unset settings read as 0: the keys say what isn't the default)
    wrap_ = !s.flag("notepad.nowrap");
    mono_ = !s.flag("notepad.proportional");
    numbers_ = s.flag("notepad.numbers");
    if (s.num("notepad.size") > 0) size_ = std::clamp(s.num("notepad.size"), kMinSize, kMaxSize);
    fontChanged();
    std::vector<std::string> files;
    for (const auto& a : args)
        if (!a.empty() && a[0] != '-') files.push_back(a.rfind("file://", 0) == 0 ? a.substr(7) : a);
    updateTitle(true);
    if (!files.empty()) openPaths(files);
}

void Notepad::click(const std::string& hit, bool dbl) {
    if (alert_.open) {
        if (hit == "alert:save") {
            alert_.open = false;
            save(alert_.then);
        } else if (hit == "alert:discard") {
            alert_.open = false;
            closeAnyway_ = true;
            baseAction(alert_.then);
        } else if (hit == "alert:cancel") {
            alert_.open = false;
        }
        redraw();
        return;
    }
    if (hit == "editor" || hit == "rclick:editor") {
        field_ = 0;
        size_t p = posAt(mouseX(), mouseY());
        if (hit == "rclick:editor") {
            // Cut, Copy, Paste... (a click outside the selection puts the caret there first)
            if (p < doc_.a() || p > doc_.b() || !doc_.hasSelection()) doc_.caret = doc_.anchor = p;
            before_ = doc_.text;
            beforeCaret_ = doc_.caret;
            beforeAnchor_ = doc_.anchor;
            textMenu(doc_, mouseX(), mouseY(), [this] { menuChanged(); }, false, true);
            redraw();
            return;
        }
        float t = now();
        // (the App calls a third click quickly after a double one a single click again)
        clicks_ = dbl ? 2 : clicks_ == 2 && t - lastClickT_ < 0.5f ? 3 : 1;
        lastClickT_ = t;
        if (clicks_ == 3) {   // the line
            size_t l = lineAt(p);
            doc_.anchor = ls_[l];
            doc_.caret = l + 1 < lines() ? ls_[l + 1] : doc_.text.size();
        } else if (clicks_ == 2) {   // the word
            // the word at the click, or the one it ends (a click past the end of a line)
            size_t a = p, b = p;
            bool atEnd = p >= doc_.text.size() || doc_.text[p] == '\n';
            int c = charClass(cpAt(doc_.text, atEnd && p > 0 ? doc_.prev(p) : p));
            while (a > 0 && charClass(cpAt(doc_.text, doc_.prev(a))) == c && cpAt(doc_.text, doc_.prev(a)) != '\n')
                a = doc_.prev(a);
            while (b < doc_.text.size() && charClass(cpAt(doc_.text, b)) == c && doc_.text[b] != '\n')
                b = doc_.next(b);
            doc_.anchor = a;
            doc_.caret = b;
        } else {
            doc_.caret = p;
            if (!clickShift()) doc_.anchor = p;
        }
        selecting_ = true;
        goalX_ = -1;
        caretT0_ = now();
        redraw();
        return;
    }
    if (hit == "tb:new") action(ActNew);
    else if (hit == "tb:open") action(ActOpen);
    else if (hit == "tb:find") findOpen_ ? closeFind() : openFind(false);
    else if (hit == "find:field") { field_ = 1; caretT0_ = now(); }
    else if (hit == "find:with") { field_ = 2; caretT0_ = now(); }
    else if (hit == "find:prev") findNext(true);
    else if (hit == "find:next") findNext(false);
    else if (hit == "find:done") closeFind();
    else if (hit == "find:replace") replaceOne();
    else if (hit == "find:all") replaceAll();
    else if (hit == "rclick:find:field") textMenu(query_, mouseX(), mouseY(), [this] { findTyped(); });
    else if (hit == "rclick:find:with") textMenu(with_, mouseX(), mouseY());
    redraw();
}

void Notepad::drag(float x, float y) {
    if (!selecting_) return;
    size_t p = posAt(x, y);
    if (clicks_ == 2 && doc_.anchor != p) {   // a word at a time from the one double-clicked
        size_t a = std::min(doc_.anchor, doc_.caret), b = std::max(doc_.anchor, doc_.caret);
        if (p < a) {
            doc_.anchor = b;
            doc_.caret = wordLeft(p + (p < doc_.text.size() ? 1 : 0));
        } else if (p > b) {
            doc_.anchor = a;
            doc_.caret = wordRight(p > 0 ? p - 1 : 0);
        }
    } else {
        doc_.caret = p;
    }
    caretT0_ = now();
    reveal();
    redraw();
}

void Notepad::scroll(const std::string&, float dy) {
    if (alert_.open) return;
    scrollY_ += dy;
    clampScroll();
    scrolledAt_ = now();
    redraw();
}

bool Notepad::pointer(const platform::InputEvent& e) {
    if (e.type == platform::EventType::Motion) {
        Rect er = editorRect();
        bool in = !alert_.open && !dialogOpen() && e.x >= er.x && e.x < er.right() - 14 && e.y >= er.y &&
                  e.y < er.bottom();
        setPointerCursor(in ? "text" : "default");
        if (e.x > er.right() - 16) redraw();   // (the scroll bar shows when the pointer is near)
    }
    // Shift and the wheel: sideways, when lines don't wrap
    if (e.type == platform::EventType::Scroll && e.shift && !wrap_ && !alert_.open) {
        scrollX_ += e.scroll;
        clampScroll();
        redraw();
        return true;
    }
    return false;
}

bool Notepad::key(const platform::InputEvent& e) {
    if (!e.pressed) return false;
    if (alert_.open) {
        if (e.keysym == XKB_KEY_Escape) click("alert:cancel", false);
        else if (e.keysym == XKB_KEY_Return && alert_.unsaved) click("alert:save", false);
        else if (e.keysym == XKB_KEY_Return) click("alert:cancel", false);
        return true;
    }
    const bool cmd = e.super || e.ctrl;
    uint32_t k = e.latin ? e.latin : e.keysym;
    if (k >= 'A' && k <= 'Z') k += 'a' - 'A';
    if (cmd && !e.alt) {
        switch (k) {
        case 's': action(e.shift ? ActSaveAs : ActSave); return true;
        case 'o': action(ActOpen); return true;
        case 'n': action(ActNew); return true;
        case 'f': action(ActFind); return true;
        case 'h': action(ActReplace); return true;
        case 'g': action(e.shift ? ActFindPrev : ActFindNext); return true;
        case 'e': action(ActUseSelection); return true;
        case 'l': action(ActGoTo); return true;
        case '=': case '+': action(ActBigger); return true;
        case '-': action(ActSmaller); return true;
        case '0': action(ActActualSize); return true;
        }
    }
    if (cmd && e.alt && k == 'f') {
        action(ActReplace);
        return true;
    }
    if (e.keysym == XKB_KEY_F5 && field_ == 0) {
        action(ActDateTime);
        return true;
    }

    // Find's fields
    if (field_ != 0) {
        TextEdit& t = field_ == 1 ? query_ : with_;
        switch (e.keysym) {
        case XKB_KEY_Escape: closeFind(); return true;
        case XKB_KEY_Return: case XKB_KEY_KP_Enter:
            if (field_ == 2 && !e.shift) replaceOne();
            else findNext(e.shift);
            return true;
        case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab:
            if (replaceOpen_) field_ = field_ == 1 ? 2 : 1;
            else field_ = 0;
            (field_ == 1 ? query_ : with_).selectAll();
            caretT0_ = now();
            redraw();
            return true;
        case XKB_KEY_Down:
            if (field_ == 1) {
                field_ = 0;
                redraw();
                return true;
            }
            break;
        }
        if (cmd && (k == 'z')) return true;   // (not the document's undo while typing here)
        caretT0_ = now();
        bool took = textKey(t, e, [this] {
            if (field_ == 1) findTyped();
        });
        redraw();
        return took;
    }

    // the text
    const bool sh = e.shift;
    const size_t n = doc_.text.size();
    if (cmd && !e.alt) {
        switch (k) {
        case 'z': action(e.shift ? ActRedo : ActUndo); return true;
        case 'y': action(ActRedo); return true;
        case 'x': action(ActCut); return true;
        case 'c': action(ActCopy); return true;
        case 'v': action(ActPaste); return true;
        case 'a': action(ActSelectAll); return true;
        }
    }
    auto rowEdge = [&](bool end) {
        ensureLayout();
        size_t from = doc_.caret;
        size_t line = lineAt(from);
        Vis v = visOf(from);
        size_t r = v.row - rowStart_[line], a, b;
        rowBounds(line, r, a, b);
        if (!end) {
            // Home: where the text begins (after the indent), then the row's very start
            size_t ind = a;
            std::string_view s = lineText(line);
            if (r == 0)
                while (ind < s.size() && (s[ind] == ' ' || s[ind] == '\t')) ind++;
            return ls_[line] + (from == ls_[line] + ind ? a : ind);
        }
        if (r < lay_[line].rows.size()) return ls_[line] + (b > a ? b - 1 : b);   // (before the wrap)
        return ls_[line] + b;
    };
    switch (e.keysym) {
    case XKB_KEY_Left: case XKB_KEY_KP_Left:
        if (e.super) moveTo(rowEdge(false), sh);
        else if (e.ctrl || e.alt) moveTo(wordLeft(doc_.caret), sh);
        else if (doc_.hasSelection() && !sh) moveTo(doc_.a(), false);
        else moveTo(prevCluster(doc_.caret), sh);
        return true;
    case XKB_KEY_Right: case XKB_KEY_KP_Right:
        if (e.super) moveTo(rowEdge(true), sh);
        else if (e.ctrl || e.alt) moveTo(wordRight(doc_.caret), sh);
        else if (doc_.hasSelection() && !sh) moveTo(doc_.b(), false);
        else moveTo(nextCluster(doc_.caret), sh);
        return true;
    case XKB_KEY_Up: case XKB_KEY_KP_Up:
        if (cmd) moveTo(0, sh);
        else moveRows(-1, sh);
        return true;
    case XKB_KEY_Down: case XKB_KEY_KP_Down:
        if (cmd) moveTo(n, sh);
        else moveRows(1, sh);
        return true;
    case XKB_KEY_Home: case XKB_KEY_KP_Home:
        moveTo(cmd ? 0 : rowEdge(false), sh);
        return true;
    case XKB_KEY_End: case XKB_KEY_KP_End:
        moveTo(cmd ? n : rowEdge(true), sh);
        return true;
    case XKB_KEY_Page_Up: case XKB_KEY_Page_Down: case XKB_KEY_KP_Page_Up: case XKB_KEY_KP_Page_Down: {
        int page = std::max(1, (int)(textRect().h / rowH_) - 1);
        bool up = e.keysym == XKB_KEY_Page_Up || e.keysym == XKB_KEY_KP_Page_Up;
        scrollY_ += (up ? -page : page) * rowH_;
        moveRows(up ? -page : page, sh);
        return true;
    }
    case XKB_KEY_BackSpace:
        if (doc_.hasSelection()) edit(doc_.a(), doc_.b(), "");
        else if (e.super) edit(rowEdge(false) == doc_.caret ? ls_[lineAt(doc_.caret)] : rowEdge(false), doc_.caret, "");
        else if (e.ctrl || e.alt) edit(wordLeft(doc_.caret), doc_.caret, "");
        else if (doc_.caret > 0) edit(doc_.prev(doc_.caret), doc_.caret, "", Backspace);   // (a tone mark alone)
        return true;
    case XKB_KEY_Delete: case XKB_KEY_KP_Delete:
        if (doc_.hasSelection()) edit(doc_.a(), doc_.b(), "");
        else if (e.ctrl || e.alt) edit(doc_.caret, wordRight(doc_.caret), "");
        else if (doc_.caret < n) edit(doc_.caret, nextCluster(doc_.caret), "", ForwardDelete);
        return true;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: {
        // the new line starts as indented as this one
        size_t line = lineAt(doc_.a()), i = ls_[line];
        while (i < doc_.a() && (doc_.text[i] == ' ' || doc_.text[i] == '\t')) i++;
        edit(doc_.a(), doc_.b(), "\n" + doc_.text.substr(ls_[line], i - ls_[line]));
        return true;
    }
    case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: {
        if (cmd) return false;
        // lines selected: each one in (or out, with Shift) a tab
        bool many = doc_.hasSelection() && lineAt(doc_.a()) != lineAt(doc_.b());
        if (!many && !sh) {
            type("\t");
            return true;
        }
        size_t l0 = lineAt(doc_.a()), l1 = lineAt(doc_.b());
        if (l1 > l0 && doc_.b() == ls_[l1]) l1--;   // (a selection ending at a line's start leaves it be)
        size_t from = ls_[l0], to = lineEnd(l1);
        std::string block = doc_.text.substr(from, to - from), out;
        size_t ls = 0;
        while (ls <= block.size()) {
            size_t le = block.find('\n', ls);
            if (le == std::string::npos) le = block.size();
            std::string line = block.substr(ls, le - ls);
            if (!sh) line = "\t" + line;
            else if (!line.empty() && line[0] == '\t') line.erase(0, 1);
            else {
                size_t k2 = 0;
                while (k2 < (size_t)kTabStop && k2 < line.size() && line[k2] == ' ') k2++;
                line.erase(0, k2);
            }
            out += line;
            if (le < block.size()) out += '\n';
            ls = le + 1;
        }
        if (out == block) return true;
        edit(from, to, out);
        doc_.anchor = from;
        doc_.caret = from + out.size();
        redraw();
        return true;
    }
    case XKB_KEY_Escape:
        if (findOpen_) closeFind();
        else if (doc_.hasSelection()) moveTo(doc_.caret, false);
        return true;
    }
    if (e.utf32 >= 0x20 && e.utf32 != 0x7F && !cmd) {
        type(utf8Of(e.utf32));
        return true;
    }
    return false;
}

void Notepad::tick() {
    sys::pump();   // the file chooser's answer
    float t = now();
    bool phase = std::fmod(t - caretT0_, 1.f) < 0.55f;
    if (phase != caretPhase_) {
        caretPhase_ = phase;
        redraw();
    }
    if (t - scrolledAt_ < 1.3f) animate();   // (the scroll bar fades)
    if (!notice_.empty() && t - noticeAt_ > 6) {
        notice_.clear();
        redraw();
    }
    // dragging a selection past the top or the bottom: it scrolls
    if (selecting_) {
        Rect er = editorRect();
        float my = mouseY(), d = my < er.y ? my - er.y : my > er.bottom() ? my - er.bottom() : 0;
        if (d != 0) {
            scrollY_ += std::clamp(d, -40.f, 40.f) * 0.5f;
            clampScroll();
            drag(mouseX(), std::clamp(my, er.y + 1, er.bottom() - 1));
            animate();
        }
    }
    // changed by another program: read again (with changes here: say so)
    if (!path_.empty() && t - lastCheck_ > 2) {
        lastCheck_ = t;
        struct stat st {};
        bool there = stat(path_.c_str(), &st) == 0;
        if (there && (st.st_mtime != mtime_ || st.st_size != fsize_)) {
            if (!dirty()) load(path_, true);
            else if (!diskChanged_) {
                diskChanged_ = true;
                redraw();
            }
        }
    }
}

bool Notepad::mayClose(Closing why) {
    if (closeAnyway_ || !dirty()) return true;
    // an empty document never saved: nothing to keep
    if (path_.empty() && doc_.text.empty()) return true;
    alert_ = {};
    alert_.open = true;
    alert_.unsaved = true;
    alert_.then = why == QuitApp ? ActQuit : ActClose;
    alert_.title = trf("Do you want to save the changes to “%1”?", displayName());
    alert_.msg = tr("If you don't save, your changes are lost.");
    redraw();
    return false;
}

std::vector<Menu> Notepad::menus() {
    bool sel = doc_.hasSelection();
    int count = 0;
    const notepad::Encoding* es = notepad::encodings(&count);
    std::vector<MenuEntry> format = {
        {tr("Monospaced Font"), "", ActMono, false, false, mono_},
        separator(),
        {tr("Windows Line Endings (CRLF)"), "", ActCrlf, false, false, file_.crlf},
        separator()};
    for (int i = 0; i < count; i++)
        format.push_back({tr(es[i].label), "", ActEncoding + i, false, false, file_.encoding == es[i].name});
    return {{tr("File"),
             {{tr("New"), "⌘N", ActNew},
              {tr("Open…"), "⌘O", ActOpen},
              separator(),
              {tr("Save"), "⌘S", ActSave},
              {tr("Save As…"), "⇧⌘S", ActSaveAs},
              {tr("Revert to Saved"), "", ActRevert, false, path_.empty() || (!dirty() && !diskChanged_)}}},
            {tr("Edit"),
             {{tr("Undo"), "⌘Z", ActUndo, false, undo_.empty()},
              {tr("Redo"), "⇧⌘Z", ActRedo, false, redo_.empty()},
              separator(),
              {tr("Cut"), "⌘X", ActCut, false, !sel},
              {tr("Copy"), "⌘C", ActCopy, false, !sel},
              {tr("Paste"), "⌘V", ActPaste},
              {tr("Delete"), "", ActDelete, false, !sel},
              {tr("Select All"), "⌘A", ActSelectAll},
              separator(),
              {tr("Find…"), "⌘F", ActFind},
              {tr("Find and Replace…"), "⌥⌘F", ActReplace},
              {tr("Find Next"), "⌘G", ActFindNext, false, query_.text.empty()},
              {tr("Find Previous"), "⇧⌘G", ActFindPrev, false, query_.text.empty()},
              {tr("Use Selection for Find"), "⌘E", ActUseSelection, false, !sel},
              separator(),
              {tr("Go to Line…"), "⌘L", ActGoTo},
              {tr("Insert Date and Time"), "F5", ActDateTime}}},
            {tr("Format"), format},
            {trc("menu", "View"),
             {{tr("Wrap Lines"), "", ActWrap, false, false, wrap_},
              {tr("Show Line Numbers"), "", ActNumbers, false, false, numbers_},
              separator(),
              {tr("Bigger"), "⌘+", ActBigger, false, size_ >= kMaxSize},
              {tr("Smaller"), "⌘-", ActSmaller, false, size_ <= kMinSize},
              {tr("Actual Size"), "⌘0", ActActualSize, false, size_ == kDefaultSize}}}};
}

void Notepad::action(int id) {
    auto& s = settings();
    auto keep = [&](const char* key, float v) {
        s.set(key, v);
        saveSettings();
    };
    switch (id) {
    case ActNew: withToken([](std::string token) { launch("notepad", {}, token); }); break;
    case ActOpen: open(); break;
    case ActSave: save(); break;
    case ActSaveAs: saveAs(); break;
    case ActRevert:
        if (!path_.empty()) load(path_, true);
        break;
    case ActUndo: undo(); break;
    case ActRedo: redo(); break;
    case ActCut:
        if (doc_.hasSelection()) {
            copyText(doc_.selection());
            edit(doc_.a(), doc_.b(), "");
        }
        break;
    case ActCopy:
        if (doc_.hasSelection()) copyText(doc_.selection());
        break;
    case ActPaste:
        pasteText([this](std::string t) {
            t.erase(std::remove(t.begin(), t.end(), '\r'), t.end());
            if (!t.empty()) edit(doc_.a(), doc_.b(), t);
        });
        break;
    case ActDelete:
        if (doc_.hasSelection()) edit(doc_.a(), doc_.b(), "");
        break;
    case ActSelectAll:
        if (field_ != 0) (field_ == 1 ? query_ : with_).selectAll();
        else doc_.selectAll();
        break;
    case ActFind: openFind(false); break;
    case ActReplace: openFind(true); break;
    case ActFindNext:
    case ActFindPrev:
        if (query_.text.empty()) openFind(false);
        else findNext(id == ActFindPrev);
        break;
    case ActUseSelection:
        if (doc_.hasSelection() && doc_.selection().find('\n') == std::string::npos) {
            query_.set(doc_.selection(), 0, doc_.selection().size());
            matchedVersion_ = ~0u;
        }
        break;
    case ActGoTo: goToLine(); break;
    case ActDateTime: {
        time_t now = time(nullptr);
        char buf[64];
        strftime(buf, sizeof buf, "%H:%M %Y-%m-%d", localtime(&now));
        type(buf);
        break;
    }
    case ActWrap:
        wrap_ = !wrap_;
        scrollX_ = 0;
        keep("notepad.nowrap", !wrap_);
        reveal();
        break;
    case ActNumbers:
        numbers_ = !numbers_;
        keep("notepad.numbers", numbers_);
        break;
    case ActMono:
        mono_ = !mono_;
        keep("notepad.proportional", !mono_);
        fontChanged();
        break;
    case ActBigger:
    case ActSmaller:
    case ActActualSize:
        size_ = id == ActActualSize ? kDefaultSize
                                    : std::clamp(size_ + (id == ActBigger ? 1.f : -1.f), kMinSize, kMaxSize);
        keep("notepad.size", size_);
        fontChanged();
        reveal();
        break;
    case ActCrlf:
        file_.crlf = !file_.crlf;
        // (a change to save: an edit of nothing would be lost, so the saved state is simply not this one)
        savedId_ = ~0u;
        updateTitle();
        break;
    default:
        if (id >= ActEncoding) {
            int count = 0;
            const notepad::Encoding* es = notepad::encodings(&count);
            if (id - ActEncoding < count && file_.encoding != es[id - ActEncoding].name) {
                file_.encoding = es[id - ActEncoding].name;
                file_.bom = file_.encoding == "UTF-16LE";
                savedId_ = ~0u;
                updateTitle();
            }
        }
        break;
    }
    redraw();
}

} // namespace

int main(int argc, char** argv) {
    Notepad app;
    return app.run(argc, argv);
}
