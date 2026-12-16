// velocity-hosts: Hosts, an editor for /etc/hosts. A table of its entries (on or off, the address, the
// host names, a comment), edited in place; Block Website… points a name and its www. at 0.0.0.0. The
// system's own entries (localhost, the IPv6 ones, this computer's name) are shown but locked. Saving goes
// through velocity-hosts-save under pkexec (an administrator) and rewrites only the lines that changed;
// a file changed meanwhile by another program is not overwritten. Opened from Launchpad and from
// System Settings > General > Advanced.
#include "hostsfile.h"

#include "sphere/app.h"

#include <glib.h>
#include <sys/stat.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace sphere;
using namespace text;

namespace {

enum {
    ActNew = 1, ActBlock, ActSave, ActRevert, ActUndo, ActRedo, ActDelete, ActToggle, ActCopy, ActFind,
    ActShowSystem
};

constexpr float kToolbarH = 52, kPadX = 20, kRowH = 30, kHeadH = 26, kStatusH = 30, kSize = 12.5f;
const Color kRed = Color::rgb(255, 69, 58);

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

class Hosts : public App {
public:
    Hosts() : App(*findApp("hosts"), 860, 560) { setMinSize(620, 380); }

protected:
    void started(const std::vector<std::string>&) override {
        updateTitle();
        reload();
    }
    void languageChanged() override { updateTitle(); }
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void scroll(const std::string& hit, float dy) override;
    bool key(const platform::InputEvent& e) override;
    void tick() override;
    std::vector<Menu> menus() override;
    void action(int id) override;
    bool mayClose(Closing why) override;

private:
    hostsfile::File file_;
    std::string savedText_;
    std::vector<hostsfile::File> undo_, redo_;
    std::vector<int> vis_;         // the lines shown, in order (entries, filtered)
    int sel_ = -1;                 // a line's index
    enum Focus { None, Search, Cell } focus_ = None;
    int editLine_ = -1, editCol_ = 0;
    bool editNew_ = false;         // the line being edited was just added (Escape takes it away)
    TextEdit edit_, search_;
    float caretT0_ = 0;
    bool caretPhase_ = true;
    bool showSystem_ = true;
    float scroll_ = 0, max_ = 0;
    bool saving_ = false;
    int afterSave_ = 0;            // ActClose / ActQuit: what to do once saved
    bool closeAnyway_ = false;
    bool diskChanged_ = false;     // changed by another program while there are changes here
    time_t mtime_ = 0;
    off_t size_ = -1;
    float lastCheck_ = 0;
    struct {
        bool open = false, unsaved = false;
        int then = 0;   // ActClose / ActQuit after Don't Save or Save
        std::string title, msg;
    } alert_;

    bool dirty() const { return hostsfile::text(file_) != savedText_; }
    bool valid(const hostsfile::Line& l) const {
        return !l.entry || (hostsfile::checkAddress(l.addr).empty() && hostsfile::checkNames(l.names).empty());
    }
    bool allValid() const {
        for (const auto& l : file_.lines)
            if (!valid(l)) return false;
        return true;
    }
    bool canSave() const { return dirty() && allValid() && !saving_ && file_.readable; }
    bool editable(int i) const {
        return i >= 0 && i < (int)file_.lines.size() && file_.lines[i].entry && !hostsfile::isSystem(file_.lines[i]);
    }
    void updateTitle() { setTitle(tr("Hosts")); }
    void stamp() {
        struct stat st {};
        if (stat(hostsfile::path().c_str(), &st) == 0) {
            mtime_ = st.st_mtime;
            size_ = st.st_size;
        } else {
            mtime_ = 0;
            size_ = -1;
        }
    }
    void reload() {
        file_ = hostsfile::read();
        savedText_ = hostsfile::text(file_);
        undo_.clear();
        redo_.clear();
        diskChanged_ = false;
        stopEdit(false);
        if (sel_ >= (int)file_.lines.size()) sel_ = -1;
        stamp();
        redraw();
    }
    void change() {   // before a change: what to go back to
        undo_.push_back(file_);
        if (undo_.size() > 200) undo_.erase(undo_.begin());
        redo_.clear();
    }
    void visible();
    void select(int i) {
        sel_ = i;
        reveal(i);
        redraw();
    }
    void reveal(int i);
    void startEdit(int line, int col);
    void stopEdit(bool keep, bool moving = false);
    void addEntry(const std::string& addr = "", const std::string& names = "");
    void removeSelected();
    void toggle(int i);
    void save(int then = 0);
    void block();
    void moveSel(int d);
    void buildToolbar(ui::Node& tb);
    void buildTable(ui::Node& view, float width, float height, bool focused);
    void buildStatus(ui::Node& root);
    void buildAlert(ui::Node& root);
    void cellText(const std::string& s, const Rect& f, Color c, Font font = Regular) {
        ts().draw(r(), font, kSize, f.x, f.cy() - 8, ts().ellipsize(font, kSize, s, f.w), c);
    }
};

// ------------------------------------------------------------------------------------- the model

void Hosts::visible() {
    vis_.clear();
    std::string q = lower(search_.text);
    for (int i = 0; i < (int)file_.lines.size(); i++) {
        const auto& l = file_.lines[i];
        if (!l.entry) continue;
        if (!showSystem_ && hostsfile::isSystem(l) && i != editLine_) continue;
        bool found = lower(l.addr + " " + l.names + " " + l.comment).find(q) != std::string::npos;
        if (!q.empty() && i != editLine_ && !found) continue;
        vis_.push_back(i);
    }
}

void Hosts::reveal(int i) {
    visible();
    auto it = std::find(vis_.begin(), vis_.end(), i);
    if (it == vis_.end()) return;
    float y = kHeadH + 4 + (it - vis_.begin()) * kRowH;
    float view = window().h - kToolbarH - kStatusH - 20;
    if (y < scroll_) scroll_ = y - 4;
    else if (y + kRowH > scroll_ + view - kHeadH) scroll_ = y + kRowH - view + kHeadH + 8;
    scroll_ = std::max(0.f, scroll_);
}

void Hosts::startEdit(int line, int col) {
    if (editLine_ >= 0) stopEdit(true);
    if (!editable(line)) return;
    sel_ = line;
    editLine_ = line;
    editCol_ = std::clamp(col, 0, 2);
    const auto& l = file_.lines[line];
    std::string v = editCol_ == 0 ? l.addr : editCol_ == 1 ? l.names : l.comment;
    edit_.set(v, 0, v.size());
    focus_ = Cell;
    caretT0_ = now();
    reveal(line);
    redraw();
}

// keep: the typed text goes into the entry, else it is left as it was. A new entry goes away when it is
// left empty or with Escape; moving: on to another cell of the same row (it stays, whatever is in it)
void Hosts::stopEdit(bool keep, bool moving) {
    if (focus_ == Cell) focus_ = None;
    int i = editLine_;
    editLine_ = -1;
    if (i < 0 || i >= (int)file_.lines.size()) return;
    auto& l = file_.lines[i];
    if (keep) {
        std::string v = oneLine(edit_.text);
        if (editCol_ == 2) v = v.substr(std::min(v.size(), v.find_first_not_of("# ")));
        size_t a = v.find_first_not_of(' '), b = v.find_last_not_of(' ');
        v = a == std::string::npos ? "" : v.substr(a, b - a + 1);
        if (editCol_ == 1) v = hostsfile::tidyNames(v);
        if (editCol_ == 0) v = v.substr(0, v.find(' '));
        std::string& field = editCol_ == 0 ? l.addr : editCol_ == 1 ? l.names : l.comment;
        if (field != v) {
            if (!editNew_) change();
            field = v;
            l.changed = true;
        }
    }
    if (!moving && editNew_) {
        if (!keep || (l.addr.empty() && l.names.empty() && l.comment.empty())) {
            file_.lines.erase(file_.lines.begin() + i);
            if (!undo_.empty()) undo_.pop_back();
            sel_ = -1;
        }
    }
    if (!moving) editNew_ = false;
    redraw();
}

void Hosts::addEntry(const std::string& addr, const std::string& names) {
    stopEdit(true);
    change();
    search_.clear();
    hostsfile::Line l;
    l.entry = true;
    l.changed = true;
    l.addr = addr;
    l.names = names;
    // after the last entry (a file's closing comments stay last)
    int at = (int)file_.lines.size();
    for (int i = (int)file_.lines.size() - 1; i >= 0; i--)
        if (file_.lines[i].entry) {
            at = i + 1;
            break;
        }
    file_.lines.insert(file_.lines.begin() + at, l);
    editLine_ = -1;
    if (addr.empty()) {
        editNew_ = true;
        startEdit(at, 0);
    } else {
        select(at);
    }
    redraw();
}

void Hosts::removeSelected() {
    if (!editable(sel_)) return;
    stopEdit(false);
    change();
    visible();
    auto it = std::find(vis_.begin(), vis_.end(), sel_);
    int pos = it == vis_.end() ? -1 : (int)(it - vis_.begin());
    file_.lines.erase(file_.lines.begin() + sel_);
    visible();
    sel_ = pos < 0 || vis_.empty() ? -1 : vis_[std::min(pos, (int)vis_.size() - 1)];
    redraw();
}

void Hosts::toggle(int i) {
    if (!editable(i)) return;
    stopEdit(true);
    change();
    file_.lines[i].on = !file_.lines[i].on;
    file_.lines[i].changed = true;
    sel_ = i;
    redraw();
}

void Hosts::moveSel(int d) {
    visible();
    if (vis_.empty()) return;
    auto it = std::find(vis_.begin(), vis_.end(), sel_);
    int pos = it == vis_.end() ? (d > 0 ? -1 : (int)vis_.size()) : (int)(it - vis_.begin());
    select(vis_[std::clamp(pos + d, 0, (int)vis_.size() - 1)]);
}

void Hosts::save(int then) {
    stopEdit(true);
    if (!canSave()) {
        if (then && !dirty()) baseAction(then);
        return;
    }
    saving_ = true;
    afterSave_ = then;
    redraw();
    hostsfile::save(file_, [this](bool ok, const std::string& err) {
        saving_ = false;
        if (ok) {
            int then = afterSave_;
            afterSave_ = 0;
            reload();
            if (then) {
                closeAnyway_ = true;
                baseAction(then);
            }
            return;
        }
        afterSave_ = 0;
        alert_ = {};
        alert_.open = true;
        alert_.title = tr("The hosts file couldn't be saved.");
        // the helper's reasons, as people say them (the rest as it said them)
        alert_.msg = err == "the hosts file was changed by another program"
                         ? tr("Another program changed the hosts file after it was opened here. Choose Revert to "
                              "Saved to see it, then make your changes again.")
                   : err == "the new file didn't arrive whole" ? tr("Try again.")
                   : tr(err.c_str());
        redraw();
    });
}

void Hosts::block() {
    stopEdit(true);
    TextQuestion q;
    q.title = tr("Block a Website");
    q.message = tr("This computer won't reach it: its name and its www. go to 0.0.0.0. Apps that look names up "
                   "on their own may still reach it.");
    q.placeholder = "example.com";
    q.ok = tr("Block");
    q.check = [](const std::string& s) -> std::string {
        std::string n = lower(s);
        for (const char* p : {"https://", "http://"})
            if (n.rfind(p, 0) == 0) n = n.substr(strlen(p));
        n = n.substr(0, n.find('/'));
        if (n.find_first_not_of(' ') == std::string::npos) return " ";
        if (hostsfile::validName(n) && n.find('.') != std::string::npos) return "";
        return tr("Type a website's name, such as example.com");
    };
    q.done = [this](const std::string& s) {
        std::string n = lower(s);
        for (const char* p : {"https://", "http://"})
            if (n.rfind(p, 0) == 0) n = n.substr(strlen(p));
        n = n.substr(0, n.find('/'));
        if (n.rfind("www.", 0) == 0) n = n.substr(4);
        addEntry("0.0.0.0", n + " www." + n);
    };
    askText(q);
}

// ------------------------------------------------------------------------------------- building

void Hosts::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    visible();
    root.onPaint([&R](const Rect& f) { R.rect(f, kWinR, kContent); });
    root.add(L.box().absolute(0, 0).size(W.w, kToolbarH).hit("title"));
    ui::Node& view = L.box().absolute(0, kToolbarH).size(W.w, W.h - kToolbarH - kStatusH).clip().hit("table");
    buildTable(view, W.w, W.h - kToolbarH - kStatusH, focused);
    root.add(view);
    ui::Node& tb = L.box().absolute(0, 0).size(W.w, kToolbarH).row().padEdge(YGEdgeLeft, 92)
                       .padEdge(YGEdgeRight, 12).gap(10).align(YGAlignCenter).hit("title");
    buildToolbar(tb);
    root.add(tb);
    buildStatus(root);
    auto p = presence("alert", alert_.open, 0.96f);
    if (p.visible) {
        ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("alert:dim");
        dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
        std::vector<AlertButton> btns;
        if (alert_.unsaved) {
            btns = {{tr("Save"), "alert:save", true, false, allValid()},
                    {tr("Don't Save"), "alert:discard", false, false, true, true},
                    {tr("Cancel"), "alert:cancel", false, true}};
        } else {
            btns = {{tr("OK"), "alert:cancel", true}};
        }
        ui::Node& card = alertCard(alert_.title, alert_.msg, btns, {}, alert_.unsaved ? 300 : 280);
        dim.add(card);
        root.add(pop(dim, p));
    }
    (void)focused;
}

void Hosts::buildToolbar(ui::Node& tb) {
    auto& L = layout();
    auto& R = r();
    ui::Node& title = L.box().column().grow().shrink(1).justify(YGJustifyCenter);
    title.add(L.label(tr("Hosts"), kTitleFont, 15, kInk).shrink(1));
    std::string sub = hostsfile::path();
    if (dirty()) sub += " — " + tr("Edited");
    title.add(L.label(sub, Regular, 11, kInk2).shrink(1));
    tb.add(title);

    ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
    c.onPaint([&R](const Rect& f) { capsule(R, f); });
    struct B { const char* hit; const char* sym; bool on; };
    for (B b : {B{"tb:add", "plus", file_.readable}, B{"tb:remove", "minus", editable(sel_)},
                B{"tb:block", "hand.raised.fill", file_.readable}}) {
        std::string h = b.hit, s = b.sym;
        bool hot = hover() == h && b.on, on = b.on;
        ui::Node& n = L.box().size(40, 30).center();
        if (on) n.hit(h);
        n.onPaint([this, &R, s, hot, on](const Rect& f) {
            if (hot) R.rect(f, 15, fg(0.09f));
            symbol(f.inset(12, 8), s, fg(on ? 0.92f : 0.3f), 0);
        });
        c.add(n);
    }
    tb.add(c);

    // search
    ui::Node& sf = L.box().size(190, 30).hit("search");
    bool active = focus_ == Search;
    sf.onPaint([this, &R, active](const Rect& f) {
        R.rect(f, 15, fg(active ? 0.1f : 0.07f));
        if (active) R.rectBorder(f, 15, Color::black(0), 2, kAccent.alpha(0.8f));
        symbol({f.x + 10, f.cy() - 6.5f, 13, 13}, "magnifyingglass", fg(0.5f), 0);
        Rect tf{f.x + 26, f.y + 4, f.w - 32, f.h - 8};
        if (active) {
            drawTextField(search_, tf, 12.5f, 0, caretT0_, true);
        } else if (search_.text.empty()) {
            ts().draw(R, Regular, 12.5f, tf.x + 6, f.cy() - 8, tr("Search"), fg(0.4f));
        } else {
            ts().draw(R, Regular, 12.5f, tf.x + 6, f.cy() - 8, ts().ellipsize(Regular, 12.5f, search_.text, tf.w - 8),
                      kInk);
        }
    });
    tb.add(sf);

    // Save
    bool can = canSave(), hot = hover() == "tb:save", busy = saving_;
    std::string label = busy ? tr("Saving…") : tr("Save");
    float w = std::max(72.f, ts().measure(Medium, 13, label) + (busy ? 46 : 32));
    ui::Node& sv = L.box().size(w, 30);
    if (can) sv.hit("tb:save");
    sv.onPaint([this, &R, can, hot, busy, label](const Rect& f) {
        Color hotAccent{std::min(1.f, kAccent.r * 1.12f + 0.03f), std::min(1.f, kAccent.g * 1.12f + 0.03f),
                        std::min(1.f, kAccent.b * 1.12f + 0.03f), 1};
        R.rect(f, 15, can ? (hot ? hotAccent : kAccent) : fg(0.08f));
        float x = f.x + 16;
        if (busy) {
            spinner({x - 2, f.cy() - 7, 14, 14}, fg(0.7f));
            x += 18;
        }
        ts().draw(R, Medium, 13, x, f.cy() - 8.5f, label, can ? Color::white() : fg(0.4f));
    });
    tb.add(sv);
}

void Hosts::buildTable(ui::Node& view, float width, float height, bool focused) {
    auto& L = layout();
    auto& R = r();
    const float x = kPadX, w = std::max(300.f, width - 2 * kPadX);
    const float checkW = 40, addrW = std::clamp(w * 0.24f, 130.f, 230.f);
    const float commentW = std::clamp(w * 0.26f, 110.f, 260.f);
    const float namesW = w - checkW - addrW - commentW;
    const float colX[3] = {checkW, checkW + addrW, checkW + addrW + namesW};
    const float colW[3] = {addrW - 10, namesW - 10, commentW - 14};
    const float top = 10;

    // the column titles
    ui::Node& head = L.box().absolute(x, top - scroll_).size(w, kHeadH);
    head.onPaint([this, &R, colX](const Rect& f) {
        const char* t[3] = {N_("Address"), N_("Host Names"), N_("Comment")};
        for (int c = 0; c < 3; c++)
            ts().draw(R, Semibold, 11.5f, f.x + colX[c] + 2, f.y + 5, tr(t[c]), kInk2);
        ts().draw(R, Semibold, 11.5f, f.x + 12, f.y + 5, tr("On"), kInk2);
    });
    view.add(head);

    const float y0 = top + kHeadH;
    if (vis_.empty()) {
        std::string msg = !file_.readable ? tr("The hosts file can't be read.")
                        : !search_.text.empty() ? tr("No Results") : tr("No Entries");
        ui::Node& n = L.box().absolute(x, y0).size(w, 120);
        n.onPaint([this, &R, msg](const Rect& f) {
            float tw = ts().measure(Medium, 14, msg);
            ts().draw(R, Medium, 14, f.cx() - tw / 2, f.y + 48, msg, kInk2);
        });
        view.add(n);
    } else {
        float boxH = vis_.size() * kRowH + 8;
        ui::Node& box = L.box().absolute(x, y0 - scroll_).size(w, boxH);
        box.onPaint([&R](const Rect& f) { R.rect(f, 12, fg(0.045f)); });
        view.add(box);
    }
    for (size_t k = 0; k < vis_.size(); k++) {
        float ry = y0 + 4 + k * kRowH - scroll_;
        if (ry + kRowH < -10 || ry > height + 10) continue;
        const int i = vis_[k];
        const hostsfile::Line& l = file_.lines[i];
        const bool sys = hostsfile::isSystem(l), sel = sel_ == i, last = k + 1 == vis_.size();
        const bool hi = sel && focused && focus_ != Cell;
        ui::Node& row = L.box().absolute(x, ry).size(w, kRowH).hit("row:" + std::to_string(i));
        const bool badA = !hostsfile::checkAddress(l.addr).empty() && !(editLine_ == i && editCol_ == 0);
        const bool badN = !hostsfile::checkNames(l.names).empty() && !(editLine_ == i && editCol_ == 1);
        row.onPaint([this, &R, l, sys, sel, hi, last, focused, colX, colW, badA, badN, i](const Rect& f) {
            if (sel) R.rect(f.inset(4, 0), 8, hi ? kAccent.alpha(0.9f) : fg(focused ? 0.1f : 0.07f));
            else if (!last) R.rect({f.x + 14, f.bottom() - 0.5f, f.w - 28, 1}, 0, kLine);
            // on / off
            Rect cb{f.x + 14, f.cy() - 7.5f, 15, 15};
            if (sys) {
                symbol(cb.inset(1.5f), "lock.fill", hi ? Color::white(0.8f) : fg(0.35f), 0);
            } else if (l.on) {
                R.rect(cb, 4, hi ? Color::white() : kAccent);
                symbol(cb.inset(3), "checkmark", hi ? kAccent : Color::white(), 0);
            } else {
                R.rectBorder(cb, 4, fg(0.06f), 1.2f, hi ? Color::white(0.8f) : fg(0.3f));
            }
            Color ink = hi ? Color::white() : sys || !l.on ? kInk2 : kInk;
            Color dim = hi ? Color::white(0.8f) : kInk2;
            for (int c = 0; c < 3; c++) {
                if (editLine_ == i && editCol_ == c) continue;
                Rect cf{f.x + colX[c], f.y, colW[c], f.h};
                const std::string& s = c == 0 ? l.addr : c == 1 ? l.names : l.comment;
                bool bad = (c == 0 && badA) || (c == 1 && badN);
                if (s.empty() && bad) {
                    cellText(c == 0 ? tr("Address") : tr("Host names"), {cf.x + 2, cf.y, cf.w, cf.h},
                             hi ? Color::white(0.7f) : kRed.alpha(0.8f));
                    continue;
                }
                cellText(s, {cf.x + 2, cf.y, cf.w, cf.h}, bad ? (hi ? Color::white() : kRed) : c == 2 ? dim : ink,
                         c == 0 ? Medium : Regular);
            }
        });
        // the cells: their own hits (a click on a selected row's cell edits it)
        ui::Node& chk = L.box().absolute(0, 0).size(colX[0], kRowH).hit("check:" + std::to_string(i));
        row.add(chk);
        for (int c = 0; c < 3; c++) {
            ui::Node& cell = L.box().absolute(colX[c], 0).size(c == 2 ? w - colX[2] : colX[c + 1] - colX[c], kRowH)
                                 .hit("cell:" + std::to_string(i) + ":" + std::to_string(c));
            if (editLine_ == i && editCol_ == c) {
                float cw = colW[c] + 6;
                cell.onPaint([this, cw](const Rect& f) {
                    drawTextField(edit_, {f.x - 4, f.y + 3, cw, f.h - 6}, kSize, 0, caretT0_, true);
                });
            }
            row.add(cell);
        }
        view.add(row);
    }
    float content = y0 + 8 + vis_.size() * kRowH + 16;
    max_ = std::max(0.f, content - height);
    if (scroll_ > max_) scroll_ = max_;
}

void Hosts::buildStatus(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    int entries = 0, off = 0;
    std::string problem;
    for (const auto& l : file_.lines) {
        if (!l.entry) continue;
        entries++;
        if (!l.on) off++;
        if (problem.empty() && !valid(l) && !(editLine_ >= 0 && &l == &file_.lines[editLine_])) {
            if (l.addr.empty()) problem = trf("“%1” has no address", l.names);
            else if (!hostsfile::checkAddress(l.addr).empty()) problem = trf("“%1” isn't an IP address", l.addr);
            else if (l.names.empty()) problem = trf("%1 has no host names", l.addr);
            else problem = trf("“%1”: a host name is letters, digits, dots and hyphens", l.names);
        }
    }
    std::string left = problem.empty() ? trf("%1 entries, %2 off", entries, off) : problem;
    std::string right = diskChanged_ ? tr("Changed by another program: Revert to Saved to see it")
                      : hostsfile::fake() ? "VELOCITY_FAKE_HOSTS" : "";
    bool bad = !problem.empty();
    ui::Node& bar = L.box().absolute(0, W.h - kStatusH).size(W.w, kStatusH);
    bar.onPaint([this, &R, left, right, bad](const Rect& f) {
        R.rect({f.x + 16, f.y, f.w - 32, 1}, 0, kLine);
        float rw = right.empty() ? 0 : std::min(f.w * 0.5f, ts().measure(Regular, 11.5f, right));
        if (bad) symbol({f.x + kPadX, f.cy() - 6.5f, 13, 13}, "exclamationmark.triangle.fill", kRed, 0);
        ts().draw(R, Regular, 11.5f, f.x + kPadX + (bad ? 18 : 0), f.cy() - 7.5f,
                  ts().ellipsize(Regular, 11.5f, left, f.w - rw - 2 * kPadX - 40), bad ? kRed : kInk2);
        if (!right.empty())
            ts().draw(R, Regular, 11.5f, f.right() - kPadX - rw, f.cy() - 7.5f,
                      ts().ellipsize(Regular, 11.5f, right, rw), diskChanged_ ? Color::rgb(255, 159, 10) : kInk2);
    });
    root.add(bar);
}

// ------------------------------------------------------------------------------------- input

void Hosts::click(const std::string& hit, bool dbl) {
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
    if (hit == "search") {
        stopEdit(true);
        focus_ = Search;
        search_.selectAll();
        caretT0_ = now();
        redraw();
        return;
    }
    if (focus_ == Search) focus_ = None;
    if (hit.rfind("cell:", 0) == 0) {
        int i = std::stoi(hit.substr(5));
        int c = std::stoi(hit.substr(hit.rfind(':') + 1));
        if (editLine_ == i && editCol_ == c) return;   // in the field already
        if (editLine_ == i) {   // another cell of the row being edited
            stopEdit(true, true);
            startEdit(i, c);
        } else if ((sel_ == i && focus_ != Cell) || dbl) {
            startEdit(i, c);
        } else {
            stopEdit(true);
            select(i);
        }
    } else if (hit.rfind("check:", 0) == 0) {
        toggle(std::stoi(hit.substr(6)));
    } else if (hit.rfind("row:", 0) == 0) {
        stopEdit(true);
        select(std::stoi(hit.substr(4)));
    } else if (hit == "tb:add") {
        addEntry();
    } else if (hit == "tb:remove") {
        removeSelected();
    } else if (hit == "tb:block") {
        block();
    } else if (hit == "tb:save") {
        save();
    } else if (hit == "table") {
        stopEdit(true);
        sel_ = -1;
    }
    redraw();
}

void Hosts::scroll(const std::string&, float dy) {
    scroll_ = std::clamp(scroll_ + dy, 0.f, max_);
    redraw();
}

bool Hosts::key(const platform::InputEvent& e) {
    if (!e.pressed) return false;
    if (alert_.open) {
        if (e.keysym == XKB_KEY_Escape) click("alert:cancel", false);
        else if (e.keysym == XKB_KEY_Return && alert_.unsaved) click("alert:save", false);
        else if (e.keysym == XKB_KEY_Return) click("alert:cancel", false);
        return true;
    }
    const bool cmd = e.super || e.ctrl;
    auto is = [&](uint32_t a, uint32_t b) { return e.keysym == a || e.keysym == b; };
    if (cmd) {
        if (is(XKB_KEY_s, XKB_KEY_S)) { action(ActSave); return true; }
        if (is(XKB_KEY_n, XKB_KEY_N)) { action(ActNew); return true; }
        if (is(XKB_KEY_f, XKB_KEY_F)) { action(ActFind); return true; }
        if (is(XKB_KEY_z, XKB_KEY_Z) && focus_ != Search) { action(e.shift ? ActRedo : ActUndo); return true; }
        if (is(XKB_KEY_b, XKB_KEY_B) && e.shift) { action(ActBlock); return true; }
    }
    if (focus_ == Cell) {
        switch (e.keysym) {
        case XKB_KEY_Return: case XKB_KEY_KP_Enter: stopEdit(true); return true;
        case XKB_KEY_Escape: stopEdit(false); return true;
        case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: {
            int i = editLine_, c = editCol_ + (e.shift || e.keysym == XKB_KEY_ISO_Left_Tab ? -1 : 1);
            if (c < 0 || c > 2) {   // past the last cell: done with the row
                stopEdit(true);
                return true;
            }
            stopEdit(true, true);
            startEdit(i, c);
            return true;
        }
        }
        caretT0_ = now();
        if (textKey(edit_, e, [this] { redraw(); })) {
            redraw();
            return true;
        }
        return true;
    }
    if (focus_ == Search) {
        if (e.keysym == XKB_KEY_Escape) {
            if (search_.text.empty()) focus_ = None;
            search_.clear();
            redraw();
            return true;
        }
        if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_Down || e.keysym == XKB_KEY_Tab) {
            focus_ = None;
            visible();
            if (!vis_.empty()) select(vis_[0]);
            redraw();
            return true;
        }
        caretT0_ = now();
        if (textKey(search_, e, [this] { scroll_ = 0; redraw(); })) {
            scroll_ = 0;
            redraw();
        }
        return true;
    }
    if (cmd && is(XKB_KEY_c, XKB_KEY_C)) { action(ActCopy); return true; }
    switch (e.keysym) {
    case XKB_KEY_Up: moveSel(-1); return true;
    case XKB_KEY_Down: moveSel(1); return true;
    case XKB_KEY_Home: scroll_ = 0; redraw(); return true;
    case XKB_KEY_End: scroll_ = max_; redraw(); return true;
    case XKB_KEY_Page_Up: scroll("", -(window().h - 140)); return true;
    case XKB_KEY_Page_Down: scroll("", window().h - 140); return true;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: startEdit(sel_, 0); return true;
    case XKB_KEY_space: toggle(sel_); return true;
    case XKB_KEY_BackSpace: case XKB_KEY_Delete: removeSelected(); return true;
    case XKB_KEY_Escape:
        if (sel_ < 0) return false;
        sel_ = -1;
        redraw();
        return true;
    }
    return false;
}

void Hosts::tick() {
    while (g_main_context_iteration(nullptr, FALSE)) {}   // the save's subprocess
    float t = now();
    if (focus_ != None) {   // the caret's blink
        bool phase = std::fmod(t - caretT0_, 1.f) < 0.55f;
        if (phase != caretPhase_) {
            caretPhase_ = phase;
            redraw();
        }
    }
    if (saving_) animate();
    // changed by another program: read again (or, with changes here, say so)
    if (t - lastCheck_ > 2) {
        lastCheck_ = t;
        struct stat st {};
        bool there = stat(hostsfile::path().c_str(), &st) == 0;
        time_t m = there ? st.st_mtime : 0;
        off_t sz = there ? st.st_size : -1;
        if ((m != mtime_ || sz != size_) && !saving_) {
            if (!dirty() && focus_ != Cell) {
                int keep = sel_;
                reload();
                sel_ = keep < (int)file_.lines.size() ? keep : -1;
            } else if (!diskChanged_) {
                diskChanged_ = true;
                redraw();
            }
        }
    }
}

bool Hosts::mayClose(Closing why) {
    if (closeAnyway_) return true;
    stopEdit(true);
    if (!dirty()) return true;
    alert_ = {};
    alert_.open = true;
    alert_.unsaved = true;
    alert_.then = why == QuitApp ? ActQuit : ActClose;
    alert_.title = tr("Save the changes to the hosts file?");
    alert_.msg = allValid() ? tr("If you don't save, your changes are lost.")
                            : tr("Some entries aren't complete: fix them to save, or close without saving.");
    redraw();
    return false;
}

std::vector<Menu> Hosts::menus() {
    bool ed = editable(sel_);
    std::string tog = ed && !file_.lines[sel_].on ? tr("Turn On") : tr("Turn Off");
    return {{tr("File"),
             {{tr("New Entry"), "⌘N", ActNew, false, !file_.readable},
              {tr("Block Website…"), "⇧⌘B", ActBlock, false, !file_.readable},
              separator(),
              {tr("Save"), "⌘S", ActSave, false, !canSave()},
              {tr("Revert to Saved"), "", ActRevert, false, !dirty() && !diskChanged_}}},
            {tr("Edit"),
             {{tr("Undo"), "⌘Z", ActUndo, false, undo_.empty()},
              {tr("Redo"), "⇧⌘Z", ActRedo, false, redo_.empty()},
              separator(),
              {tr("Copy"), "⌘C", ActCopy, false, sel_ < 0},
              {tog, "Space", ActToggle, false, !ed},
              {tr("Delete Entry"), "⌫", ActDelete, false, !ed},
              separator(),
              {tr("Find"), "⌘F", ActFind}}},
            {trc("menu", "View"),
             {{tr("Show System Entries"), "", ActShowSystem, false, false, showSystem_}}}};
}

void Hosts::action(int id) {
    switch (id) {
    case ActNew: addEntry(); break;
    case ActBlock: block(); break;
    case ActSave: save(); break;
    case ActRevert: sel_ = -1; reload(); break;
    case ActUndo:
    case ActRedo: {
        stopEdit(true);
        auto& from = id == ActUndo ? undo_ : redo_;
        auto& to = id == ActUndo ? redo_ : undo_;
        if (from.empty()) break;
        to.push_back(file_);
        file_ = from.back();
        from.pop_back();
        if (sel_ >= (int)file_.lines.size()) sel_ = -1;
        break;
    }
    case ActCopy:
        if (focus_ == Cell) break;
        if (sel_ >= 0 && sel_ < (int)file_.lines.size()) {
            hostsfile::File one;
            one.lines.push_back(file_.lines[sel_]);
            one.lines.back().changed = true;
            std::string s = hostsfile::text(one);
            if (!s.empty() && s.back() == '\n') s.pop_back();
            copyText(s);
        }
        break;
    case ActToggle: toggle(sel_); break;
    case ActDelete: removeSelected(); break;
    case ActFind:
        stopEdit(true);
        focus_ = Search;
        search_.selectAll();
        caretT0_ = now();
        break;
    case ActShowSystem: showSystem_ = !showSystem_; break;
    }
    redraw();
}

} // namespace

int main(int argc, char** argv) {
    Hosts app;
    return app.run(argc, argv);
}
