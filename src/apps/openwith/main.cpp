// velocity-openwith: "How do you want to open this?" The app chooser, for a file no app says it opens, for
// a kind of file several apps can open before one was chosen for it (the first time it is opened), and for
// Open With ▸ Choose Another App… in Files. The apps that say they open it come first (the default and the
// one used last at the top), the rest of the installed apps under More Apps; a search narrows both.
// "Always use this app" makes the choice the default for that kind of file (GIO's mimeapps.list, the
// same as System Settings ▸ Default Apps), so the next file of the kind opens at once. A file of no known
// kind with an extension gets a kind of its own for that extension (~/.local/share/mime), as the
// extension is what tells such files apart. Look for Another App… takes any program on the computer.
//
//   velocity-openwith [--always] [--] FILE...      (--always: the checkbox starts ticked)
#include "sphere/app.h"
#include "sphere/appindex.h"
#include "sphere/system.h"
#include "sphere/sysinfo.h"

#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>

using namespace sphere;
using namespace text;
namespace fs = std::filesystem;

namespace {

constexpr int kW = 460, kH = 600;
constexpr float kTop = 40, kPad = 22, kRowH = 44, kHeadH = 30;

bool gAlways = false;   // --always

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// the extension a kind of its own may be made for: letters, digits, + - _, short ("" if none fits)
std::string extensionOf(const std::string& path) {
    std::string name = fs::path(path).filename().string();
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= name.size()) return "";
    std::string ext = lower(name.substr(dot + 1));
    if (ext.size() > 16) return "";
    for (char c : ext)
        if (!isalnum((unsigned char)c) && c != '+' && c != '-' && c != '_') return "";
    return ext;
}

bool unknownType(const std::string& t) {
    return t == "application/octet-stream" || t == "application/x-zerosize" || t.empty();
}

// A kind of file of its own for *.ext (shared-mime-info in ~/.local/share/mime), so a default app can be
// chosen for it as for any other kind. The new kind, or "" if update-mime-database couldn't run.
std::string defineType(const std::string& ext) {
    const char* dh = getenv("XDG_DATA_HOME");
    std::string mime = (dh && *dh ? std::string(dh) : sysinfo::homeDir() + "/.local/share") + "/mime";
    std::error_code ec;
    fs::create_directories(mime + "/packages", ec);
    std::string type = "application/x-velocityos-ext-" + ext;
    std::string up = ext;
    for (auto& c : up) c = (char)toupper((unsigned char)c);
    {
        std::ofstream out(mime + "/packages/velocityos-ext-" + ext + ".xml");
        out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
               "<!-- made by Velocity OS's app chooser: files ending in ." << ext << " -->\n"
               "<mime-info xmlns=\"http://www.freedesktop.org/standards/shared-mime-info\">\n"
               "  <mime-type type=\"" << type << "\">\n"
               "    <comment>" << up << " file</comment>\n"
               "    <glob pattern=\"*." << ext << "\"/>\n"
               "  </mime-type>\n"
               "</mime-info>\n";
        if (!out) return "";
    }
    gchar* argv[] = {(gchar*)"update-mime-database", (gchar*)mime.c_str(), nullptr};
    gint status = 0;
    if (!g_spawn_sync(nullptr, argv, nullptr, G_SPAWN_SEARCH_PATH, nullptr, nullptr, nullptr, nullptr, &status,
                      nullptr) || !g_spawn_check_wait_status(status, nullptr))
        return "";
    return type;
}

class Chooser : public App {
public:
    Chooser() : App(*findApp("openwith"), kW, kH) {}
    ~Chooser() override {
        for (auto& e : entries_)
            if (e.info) g_object_unref(e.info);
    }

protected:
    bool toolbarWindow() const override { return false; }
    float titleBarH() const override { return kTop; }
    bool resizable() const override { return false; }

    void started(const std::vector<std::string>& args) override;
    void languageChanged() override { setTitle(tr("Choose an App")); }
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    bool key(const platform::InputEvent& e) override;
    void scroll(const std::string& hit, float dy) override {
        scroll_ = std::clamp(scroll_ + dy, 0.f, scrollMax_);
        redraw();
    }
    void tick() override {
        sys::pump();   // the file chooser's answer (Look for Another App…)
        if (r().takeDecoded()) redraw();
    }

private:
    struct Entry {
        GAppInfo* info = nullptr;
        std::string id, name, themeFile, iconPath, search;
        bool suggested = false, isDefault = false;
    };
    std::vector<std::string> paths_;
    std::string type_, ext_, kind_, fileIcon_;
    std::vector<Entry> entries_;
    std::vector<int> shown_;      // rows in view order: entry index, or -1 for the More Apps heading
    int sel_ = -1;                // entry index
    bool more_ = false, always_ = false;
    TextEdit search_;
    float caretT0_ = 0, scroll_ = 0, scrollMax_ = 0;
    Rect listRect_;
    struct { bool open = false; std::string title, msg; } alert_;

    bool canAlways() const { return !paths_.empty() && (!unknownType(type_) || !ext_.empty()); }
    void collect();
    void add(GAppInfo* a, bool suggested, bool isDefault);
    void refilter();
    void moveSel(int d);
    void ensureVisible();
    void openSelected();
    void lookForApp();
    void remember(GAppInfo* app, bool always);
    void alert(const std::string& title, const std::string& msg) {
        alert_ = {true, title, msg};
        redraw();
    }
    void drawAppIcon(const Entry& e, const Rect& f);
    std::vector<std::string> wrap(const std::string& s, Font f, float size, float maxW);
    std::string alwaysLabel() const;
};

void Chooser::started(const std::vector<std::string>& args) {
    setTitle(tr("Choose an App"));
    always_ = gAlways;
    for (auto& a : args) {
        std::string p = a;
        if (g_str_has_prefix(a.c_str(), "file://")) {
            gchar* f = g_filename_from_uri(a.c_str(), nullptr, nullptr);
            p = f ? f : "";
            g_free(f);
        }
        if (!p.empty()) paths_.push_back(fs::absolute(p).lexically_normal().string());
    }
    if (paths_.empty()) {
        fprintf(stderr, "usage: velocity-openwith [--always] FILE...\n");
        quit();
        return;
    }
    type_ = apps::contentTypeOf(paths_[0]);
    ext_ = extensionOf(paths_[0]);
    if (gchar* d = g_content_type_get_description(type_.c_str())) {
        kind_ = d;
        g_free(d);
    }
    // Velocity OS's own document icons (data/appicons), as Files shows the file
    auto is = [&](const char* prefix) { return type_.rfind(prefix, 0) == 0; };
    fileIcon_ = is("text/markdown") ? "file markdown" : is("text/html") ? "file html" : is("application/json") ? "file json"
        : is("text/") ? "file text" : is("image/") ? "file image" : is("audio/") ? "file audio"
        : is("video/") ? "file video" : is("font/") || type_.find("font") != std::string::npos ? "file font"
        : is("application/pdf") ? "file pdf" : "file";
    collect();
    always_ = gAlways && canAlways();
    caretT0_ = now();
}

// the apps: the ones for this kind of file (the default first, then GIO's order, the one used last at the
// top), then every other app that opens files
void Chooser::collect() {
    if (GAppInfo* d = g_app_info_get_default_for_type(type_.c_str(), FALSE)) {
        // (only one someone chose is "the default": GIO otherwise just takes the first that says it opens it)
        if (apps::defaultChosen(type_)) add(d, true, true);
        g_object_unref(d);
    }
    GList* rec = g_app_info_get_all_for_type(type_.c_str());
    for (GList* l = rec; l; l = l->next) add(G_APP_INFO(l->data), true, false);
    g_list_free_full(rec, g_object_unref);
    size_t firstOther = entries_.size();
    GList* all = g_app_info_get_all();
    for (GList* l = all; l; l = l->next) {
        GAppInfo* a = G_APP_INFO(l->data);
        if (!g_app_info_supports_files(a) && !g_app_info_supports_uris(a)) continue;
        add(a, false, false);
    }
    g_list_free_full(all, g_object_unref);
    std::sort(entries_.begin() + firstOther, entries_.end(),
              [](const Entry& a, const Entry& b) { return lower(a.name) < lower(b.name); });
    // the same name twice: told apart by the entry's name
    std::vector<int> same(entries_.size(), 0);
    for (size_t i = 0; i < entries_.size(); i++)
        for (auto& o : entries_) same[i] += o.name == entries_[i].name;
    for (size_t i = 0; i < entries_.size(); i++) {
        const std::string& id = entries_[i].id;
        bool desktop = id.size() > 8 && id.compare(id.size() - 8, 8, ".desktop") == 0;
        if (same[i] > 1) entries_[i].name += " (" + (desktop ? id.substr(0, id.size() - 8) : id) + ")";
    }
    more_ = std::none_of(entries_.begin(), entries_.end(), [](const Entry& e) { return e.suggested; });
    refilter();
    for (int i : shown_)
        if (i >= 0) {
            sel_ = i;
            break;
        }
}

void Chooser::add(GAppInfo* a, bool suggested, bool isDefault) {
    const char* idc = g_app_info_get_id(a);
    if (!idc || !strcmp(idc, apps::kChooserId)) return;
    std::string id = idc;
    for (auto& e : entries_)
        if (e.id == id) return;
    if (!isDefault && !g_app_info_should_show(a)) return;   // helpers that are not apps
    Entry e;
    e.info = G_APP_INFO(g_object_ref(a));
    e.id = id;
    e.suggested = suggested;
    e.isDefault = isDefault;
    e.name = g_app_info_get_display_name(a);
    // Launchpad's name (in the person's language) and icon
    bool found = false;
    for (auto& app : apps::all()) {
        bool ours = app.sphere && id == "org.velocityos." + app.sphereAppId + ".desktop";
        if (app.id != id && !ours) continue;
        e.name = app.displayName();
        e.themeFile = app.themeFile;
        e.iconPath = app.iconPath;
        found = true;
        break;
    }
    if (!found)
        if (GIcon* ic = g_app_info_get_icon(a)) {
            if (G_IS_FILE_ICON(ic)) {
                if (gchar* p = g_file_get_path(g_file_icon_get_file(G_FILE_ICON(ic)))) {
                    e.iconPath = p;
                    g_free(p);
                }
            } else if (G_IS_THEMED_ICON(ic)) {
                for (const gchar* const* n = g_themed_icon_get_names(G_THEMED_ICON(ic)); n && *n && e.iconPath.empty();
                     n++)
                    e.iconPath = apps::findIcon(*n);
            }
        }
    e.search = lower(e.name + " " + id);
    if (const char* x = g_app_info_get_executable(a)) e.search += " " + lower(x);
    entries_.push_back(std::move(e));
}

// what the list shows: the suggested apps, then More Apps (a heading; the rest once it is open). A search
// shows whatever matches, the suggested first.
void Chooser::refilter() {
    shown_.clear();
    std::string q = lower(search_.text);
    bool searching = !q.empty();
    auto matches = [&](const Entry& e) { return !searching || e.search.find(q) != std::string::npos; };
    std::vector<int> others;
    for (size_t i = 0; i < entries_.size(); i++) {
        if (!matches(entries_[i])) continue;
        if (entries_[i].suggested) shown_.push_back((int)i);
        else others.push_back((int)i);
    }
    // the heading: always while not searching (it opens the rest); searching, only between the two kinds
    if (!others.empty() && (!searching || !shown_.empty())) shown_.push_back(-1);
    if (more_ || searching) shown_.insert(shown_.end(), others.begin(), others.end());
    if (std::find(shown_.begin(), shown_.end(), sel_) == shown_.end()) {
        sel_ = -1;
        for (int i : shown_)
            if (i >= 0) {
                sel_ = i;
                break;
            }
    }
    scroll_ = std::min(scroll_, scrollMax_);
}

void Chooser::moveSel(int d) {
    int pos = -1;
    for (size_t k = 0; k < shown_.size(); k++)
        if (shown_[k] == sel_) pos = (int)k;
    for (int k = pos + d; k >= 0 && k < (int)shown_.size(); k += d)
        if (shown_[k] >= 0) {
            sel_ = shown_[k];
            ensureVisible();
            break;
        }
    redraw();
}

void Chooser::ensureVisible() {
    float y = 0;
    for (int i : shown_) {
        float h = i < 0 ? kHeadH : kRowH;
        if (i == sel_ && i >= 0) {
            if (y < scroll_) scroll_ = y;
            if (y + h > scroll_ + listRect_.h - 8) scroll_ = y + h - listRect_.h + 8;
            break;
        }
        y += h;
    }
    scroll_ = std::clamp(scroll_, 0.f, std::max(scrollMax_, scroll_));
}

std::string Chooser::alwaysLabel() const {
    if (!ext_.empty()) return trf("Always use this app to open .%1 files", ext_);
    return trf("Always use this app to open “%1” files", kind_);
}

std::vector<std::string> Chooser::wrap(const std::string& s, Font f, float size, float maxW) {
    std::vector<std::string> lines;
    std::string cur;
    size_t i = 0;
    while (i < s.size()) {
        size_t sp = s.find(' ', i);
        std::string word = s.substr(i, sp == std::string::npos ? std::string::npos : sp - i);
        std::string trial = cur.empty() ? word : cur + " " + word;
        if (!cur.empty() && ts().measure(f, size, trial) > maxW) {
            lines.push_back(cur);
            cur = word;
        } else {
            cur = trial;
        }
        if (sp == std::string::npos) break;
        i = sp + 1;
    }
    if (!cur.empty()) lines.push_back(cur);
    for (auto& l : lines) l = ts().ellipsize(f, size, l, maxW);
    return lines;
}

void Chooser::drawAppIcon(const Entry& e, const Rect& f) {
    auto& R = r();
    if (!e.themeFile.empty())
        if (gfx::Texture t = themeIcon(e.themeFile)) {
            R.image(f.inset(-f.w * 0.06f), t.id, 0);
            return;
        }
    if (!e.iconPath.empty()) {
        int px = (int)std::ceil(f.w * R.scale());
        if (gfx::Texture t = R.loadImageAsync(e.iconPath, px, px, true)) {
            float k = std::min(f.w / t.w, f.h / t.h);
            R.image({f.cx() - t.w * k / 2, f.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, 0);
            return;
        }
    }
    R.rect(f.inset(2), 8, fg(0.08f));
    symbol(f.inset(f.w * 0.24f), "app", fg(0.55f), 115);
}

// ------------------------------------------------------------------------------------- building

void Chooser::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const bool see = seeThrough();
    root.onPaint([&R, see](const Rect& f) {
        Color bg = isDark() ? Color::rgb(36, 36, 38) : Color::rgb(246, 246, 246);
        if (see) {
            R.erase(f, kWinR);
            R.rect(f, kWinR, bg.alpha(0.86f));
        } else {
            R.rect(f, kWinR, bg);
        }
    });
    root.add(L.box().absolute(0, 0).size(W.w, kTop).hit("title"));

    // the file and the question
    const float textX = kPad + 52, textW = W.w - textX - kPad;
    std::string name = fs::path(paths_.empty() ? "" : paths_[0]).filename().string();
    std::string q = paths_.size() == 1 ? trf("How do you want to open “%1”?", name)
                                       : trn("How do you want to open this file?",
                                             "How do you want to open these %1 files?", (long long)paths_.size());
    auto ql = wrap(q, Semibold, 15, textW);
    if (ql.size() > 2) ql.resize(2);
    bool noneSays = std::none_of(entries_.begin(), entries_.end(), [](const Entry& e) { return e.suggested; });
    std::string sub = noneSays ? tr("No app says it opens this kind of file. Choose one to try.")
                               : kind_.empty() ? tr("Document") : kind_;
    auto sl = wrap(sub, Regular, 12, textW);
    if (sl.size() > 2) sl.resize(2);
    const float headH = std::max(44.f, ql.size() * 20.f + 4 + sl.size() * 16.f);
    ui::Node& head = L.box().absolute(kPad, kTop).size(W.w - 2 * kPad, headH);
    std::string icon = fileIcon_;
    head.onPaint([this, &R, ql, sl, icon](const Rect& f) {
        const float tx = f.x + 52;
        Rect ic{f.x, f.y, 42, 42};
        if (gfx::Texture t = themeIcon(icon)) {
            R.image(ic.inset(-3), t.id, 0);
        } else {
            symbol(ic.inset(5), "document", fg(0.55f), 116);
        }
        float y = f.y;
        for (auto& l : ql) {
            ts().draw(R, Semibold, 15, tx, y, l, kInk);
            y += 20;
        }
        y += 3;
        for (auto& l : sl) {
            ts().draw(R, Regular, 12, tx, y, l, kInk2);
            y += 16;
        }
    });
    root.add(head);

    // the search
    const float sy = kTop + headH + 14;
    ui::Node& sf = L.box().absolute(kPad, sy).size(W.w - 2 * kPad, 30).hit("search");
    sf.onPaint([this, &R, focused](const Rect& f) {
        R.rect(f, 15, fg(0.07f));
        if (focused) R.rectBorder(f, 15, Color::black(0), 2, kAccent.alpha(0.55f));
        symbol({f.x + 11, f.cy() - 6.5f, 13, 13}, "magnifyingglass", fg(0.5f), 0);
        Rect tf{f.x + 28, f.y + 4, f.w - 36, f.h - 8};
        if (search_.text.empty()) {
            ts().draw(R, Regular, 12.5f, tf.x + 6, f.cy() - 8, tr("Search Apps"), fg(0.4f));
            if (focused) {
                bool on = std::fmod(now() - caretT0_, 1.06f) < 0.53f;
                if (on) R.rect({tf.x + 5, f.cy() - 8, 1.5f, 16}, 0.5f, kAccent);
                animate();
            }
        } else {
            drawTextField(search_, tf, 12.5f, 0, caretT0_, focused);
        }
    });
    root.add(sf);

    // the list
    const float ly = sy + 30 + 12, footH = (canAlways() ? 34 : 0) + 64;
    listRect_ = {kPad, ly, W.w - 2 * kPad, std::max(80.f, W.h - ly - footH)};
    float total = 0;
    for (int i : shown_) total += i < 0 ? kHeadH : kRowH;
    scrollMax_ = std::max(0.f, total + 10 - listRect_.h);
    scroll_ = std::clamp(scroll_, 0.f, scrollMax_);
    ui::Node& list = L.box().absolute(listRect_.x, listRect_.y).size(listRect_.w, listRect_.h).hit("list");
    list.onPaint([&R](const Rect& f) {
        R.rect(f, 12, isDark() ? Color::rgb(28, 28, 30) : Color::white());
        R.rectBorder(f, 12, Color::black(0), 1, fg(0.10f));
    });
    root.add(list);
    ui::Node& rows = L.box().absolute(listRect_.x, listRect_.y).size(listRect_.w, listRect_.h).clip();
    root.add(rows);
    float y = 5 - scroll_;
    const Rect lr = listRect_;
    for (int i : shown_) {
        float h = i < 0 ? kHeadH : kRowH;
        if (y + h >= 0 && y <= lr.h) {
            if (i < 0) {   // More Apps: opens and closes the rest
                bool searching = !search_.text.empty(), open = more_ || searching;
                ui::Node& hd = L.box().absolute(5, y).size(lr.w - 10, h);
                if (!searching) hd.hit("more");
                bool hot = hover() == "more";
                hd.onPaint([this, &R, open, hot, searching](const Rect& f) {
                    if (hot) R.rect(f.inset(0, 2), 8, kHover);
                    std::string t = tr("More Apps");
                    ts().draw(R, Semibold, 12, f.x + 10, f.cy() - 8, t, fg(0.6f));
                    if (!searching) {
                        float tw = ts().measure(Semibold, 12, t);
                        symbol({f.x + 16 + tw, f.cy() - 4.5f, 9, 9}, open ? "chevron.down" : "chevron.right",
                               fg(0.5f), 0);
                    }
                });
                rows.add(hd);
            } else {
                const Entry& e = entries_[i];
                bool on = sel_ == i;
                ui::Node& row = L.box().absolute(5, y).size(lr.w - 10, h).hit("row:" + std::to_string(i));
                std::string note = e.isDefault ? tr("Current default") : "";
                row.onPaint([this, &R, i, on, focused, note](const Rect& f) {
                    const Entry& e = entries_[i];
                    if (on) R.rect(f.inset(0, 1), 8, focused ? kAccent : fg(0.16f));
                    else if (hover() == "row:" + std::to_string(i)) R.rect(f.inset(0, 1), 8, kHover);
                    drawAppIcon(e, {f.x + 8, f.cy() - 15, 30, 30});
                    Color ink = on && focused ? Color::white() : kInk;
                    float nw = note.empty() ? 0 : ts().measure(Regular, 11, note) + 12;
                    ts().draw(R, Medium, 13, f.x + 48, f.cy() - 8.5f,
                              ts().ellipsize(Medium, 13, e.name, f.w - 58 - nw), ink);
                    if (!note.empty())
                        ts().draw(R, Regular, 11, f.right() - nw, f.cy() - 7.5f, note,
                                  on && focused ? Color::white(0.8f) : kInk2);
                });
                rows.add(row);
            }
        }
        y += h;
    }
    if (std::none_of(shown_.begin(), shown_.end(), [](int i) { return i >= 0; }) &&
        (shown_.empty() || !search_.text.empty())) {
        std::string none = search_.text.empty() ? tr("No Apps") : tr("No Results");
        ui::Node& n = L.box().absolute(lr.x, lr.y).size(lr.w, lr.h);
        n.onPaint([this, none](const Rect& f) {
            float tw = ts().measure(Regular, 13, none);
            ts().draw(r(), Regular, 13, f.cx() - tw / 2, f.cy() - 8, none, fg(0.45f));
        });
        root.add(n);
    }

    // Always use this app
    float fy = lr.bottom() + 12;
    if (canAlways()) {
        std::string label = ts().ellipsize(Regular, 13, alwaysLabel(), W.w - 2 * kPad - 30);
        ui::Node& ck = L.box().absolute(kPad, fy).size(W.w - 2 * kPad, 22).hit("always");
        bool on = always_;
        ck.onPaint([this, &R, on, label](const Rect& f) {
            Rect b{f.x + 2, f.cy() - 8, 16, 16};
            if (on) {
                R.rect(b, 4, kAccent);
                symbol(b.inset(3), "checkmark", Color::white(), 0);
            } else {
                R.rect(b, 4, isDark() ? Color::white(0.08f) : Color::white());
                R.rectBorder(b, 4, Color::black(0), 1, fg(0.28f));
            }
            ts().draw(R, Regular, 13, f.x + 28, f.cy() - 8.5f, label, kInk);
        });
        root.add(ck);
        fy += 34;
    }

    // the buttons: Look for Another App… on the left, Cancel and Open on the right
    auto button = [&](const std::string& hit, const std::string& label, float x, float w, bool primary, bool enabled) {
        ui::Node& b = L.box().absolute(x, fy + 8).size(w, 30);
        if (enabled) b.hit(hit);
        bool hot = hover() == hit && enabled;
        b.onPaint([this, &R, label, primary, enabled, hot, focused](const Rect& f) {
            Color bg = !enabled ? fg(0.06f)
                : primary && focused ? (hot ? accentHot() : kAccent) : fg(hot ? 0.2f : 0.12f);
            R.rect(f, f.h / 2, bg);
            float tw = ts().measure(Medium, 13, label);
            ts().draw(R, Medium, 13, f.cx() - tw / 2, f.cy() - 8.5f, label,
                      !enabled ? fg(0.3f) : primary && focused ? Color::white() : kInk);
        });
        root.add(b);
    };
    std::string open = trc("verb", "Open"), cancel = tr("Cancel"), other = tr("Look for Another App…");
    float ow = std::max(84.f, ts().measure(Medium, 13, open) + 34), cw = std::max(84.f, ts().measure(Medium, 13, cancel) + 34);
    float xw = std::min(W.w - 2 * kPad - ow - cw - 20, ts().measure(Medium, 13, other) + 30);
    button("other", ts().ellipsize(Medium, 13, other, xw - 24), kPad, xw, false, true);
    button("cancel", cancel, W.w - kPad - ow - 8 - cw, cw, false, true);
    button("open", open, W.w - kPad - ow, ow, true, sel_ >= 0);

    // an alert over it
    auto p = presence("alert", alert_.open, 0.96f);
    if (p.visible) {
        ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("alert:dim");
        dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
        dim.add(alertCard(alert_.title, alert_.msg, {{tr("OK"), "alert:ok", true}}));
        root.add(pop(dim, p));
    }
}

// ------------------------------------------------------------------------------------- doing

void Chooser::click(const std::string& hit, bool dbl) {
    if (alert_.open) {
        if (hit == "alert:ok") alert_.open = false;
        redraw();
        return;
    }
    if (hit.rfind("row:", 0) == 0) {
        sel_ = atoi(hit.c_str() + 4);
        if (dbl) openSelected();
    } else if (hit == "more") {
        more_ = !more_;
        refilter();
    } else if (hit == "always") {
        always_ = !always_;
    } else if (hit == "open") {
        openSelected();
    } else if (hit == "cancel") {
        quit();
    } else if (hit == "other") {
        lookForApp();
    }
    redraw();
}

bool Chooser::key(const platform::InputEvent& e) {
    if (!e.pressed) return false;
    if (alert_.open) {
        if (e.keysym == XKB_KEY_Escape || e.keysym == XKB_KEY_Return) click("alert:ok", false);
        return true;
    }
    switch (e.keysym) {
    case XKB_KEY_Up: moveSel(-1); return true;
    case XKB_KEY_Down: moveSel(1); return true;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: openSelected(); return true;
    case XKB_KEY_Escape:
        if (!search_.text.empty()) {
            search_.clear();
            refilter();
            redraw();
        } else {
            quit();
        }
        return true;
    }
    caretT0_ = now();
    if (textKey(search_, e, [this] { refilter(); redraw(); })) {
        scroll_ = 0;
        refilter();
        redraw();
        return true;
    }
    return false;
}

// starts the chosen app with the files, remembers the choice and goes
void Chooser::openSelected() {
    if (sel_ < 0 || sel_ >= (int)entries_.size()) return;
    GAppInfo* app = entries_[sel_].info;
    bool always = always_ && canAlways();
    withToken([this, app, always](std::string token) {
        GAppLaunchContext* ctx = g_app_launch_context_new();
        if (!token.empty()) {
            g_app_launch_context_setenv(ctx, "XDG_ACTIVATION_TOKEN", token.c_str());
            g_app_launch_context_setenv(ctx, "DESKTOP_STARTUP_ID", token.c_str());
        }
        GList* files = nullptr;
        for (auto& p : paths_) files = g_list_append(files, g_file_new_for_path(p.c_str()));
        // an app that takes one file at a time gets each in turn (GIO starts it once per file)
        GError* err = nullptr;
        bool ok = g_app_info_launch(app, files, ctx, &err);
        g_list_free_full(files, g_object_unref);
        g_object_unref(ctx);
        if (!ok) {
            alert(trf("“%1” couldn't open the file.", entries_[sel_].name), err ? err->message : "");
            if (err) g_error_free(err);
            return;
        }
        remember(app, always);
        quit();
    });
}

// Always: the app opens this kind of file from now on (a kind of its own for an unknown extension). Else
// it goes to the top of the suggested apps next time (GIO's "last used"), and the question is asked again.
void Chooser::remember(GAppInfo* app, bool always) {
    std::string type = type_;
    if (unknownType(type)) {
        if (!always || ext_.empty()) return;
        type = defineType(ext_);
        if (type.empty()) {
            fprintf(stderr, "[openwith] update-mime-database failed: .%s keeps no app of its own\n", ext_.c_str());
            return;
        }
    }
    GError* err = nullptr;
    bool ok = always ? g_app_info_set_as_default_for_type(app, type.c_str(), &err)
                     : g_app_info_set_as_last_used_for_type(app, type.c_str(), &err);
    if (!ok && err) fprintf(stderr, "[openwith] %s: %s\n", type.c_str(), err->message);
    if (err) g_error_free(err);
}

// any program on the computer: a desktop entry, or a program file run with the file after it
void Chooser::lookForApp() {
    bool ok = sys::pickFiles(tr("Choose an App"), {}, "/usr/bin", false, [this](std::vector<std::string> picked) {
        if (picked.empty()) return;
        const std::string& p = picked[0];
        GAppInfo* a = nullptr;
        if (p.size() > 8 && p.compare(p.size() - 8, 8, ".desktop") == 0) {
            a = G_APP_INFO(g_desktop_app_info_new_from_filename(p.c_str()));
        } else {
            struct stat st;
            if (stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || access(p.c_str(), X_OK) != 0) {
                alert(trf("“%1” isn't an app.", fs::path(p).filename().string()),
                      tr("Choose a program, or an app's .desktop file."));
                return;
            }
            gchar* q = g_shell_quote(p.c_str());
            a = g_app_info_create_from_commandline(q, fs::path(p).filename().c_str(), G_APP_INFO_CREATE_NONE, nullptr);
            g_free(q);
        }
        if (!a) {
            alert(tr("The app couldn't be used."), "");
            return;
        }
        // at the top of the list, chosen
        Entry e;
        e.info = a;
        e.id = g_app_info_get_id(a) ? g_app_info_get_id(a) : p;
        e.name = g_app_info_get_display_name(a);
        e.suggested = true;
        e.search = lower(e.name);
        if (GIcon* ic = g_app_info_get_icon(a))
            if (G_IS_THEMED_ICON(ic))
                for (const gchar* const* n = g_themed_icon_get_names(G_THEMED_ICON(ic)); n && *n && e.iconPath.empty();
                     n++)
                    e.iconPath = apps::findIcon(*n);
        entries_.insert(entries_.begin(), std::move(e));
        sel_ = 0;
        scroll_ = 0;
        search_.clear();
        refilter();
        sel_ = 0;
        redraw();
    });
    if (!ok) alert(tr("No file chooser"), tr("Install xdg-desktop-portal-gtk to choose another app."));
}

} // namespace

int main(int argc, char** argv) {
    // our own options, before App's: --always, and -- (what follows are files, whatever their names)
    std::vector<char*> args{argv[0]};
    bool files = false;
    for (int i = 1; i < argc; i++) {
        if (!files && !strcmp(argv[i], "--always")) gAlways = true;
        else if (!files && !strcmp(argv[i], "--")) files = true;
        else if (files && argv[i][0] == '-') args.push_back(strdup(("./" + std::string(argv[i])).c_str()));
        else args.push_back(argv[i]);
    }
    Chooser app;
    return app.run((int)args.size(), args.data());
}
