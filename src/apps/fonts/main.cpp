// velocity-fonts: Fonts. Every font installed on the computer (fontconfig's, the ones every app can use), by
// family, each family's name drawn in itself. A family's styles are shown in a sample at the size chosen;
// Alphabet shows a style's letters and figures, Custom any text typed. Info tells what the font says about
// itself (version, designer, licence, its file, a variable font's axes).
//
// Fonts are installed for the person (~/.local/share/fonts: no administrator) with Install Fonts…, by
// dropping font files on the window, or by opening a font file (Files: velocity-fonts FILE shows it with
// Install Font). The person's own families can be removed (their files go to the Trash). Collections in
// the sidebar: All Fonts, My Fonts, Monospaced, Thai, Chinese, Japanese & Korean, Emoji & Colour.
#include "fontlist.h"
#include "raster.h"

#include "sphere/app.h"
#include "sphere/system.h"
#include "sphere/sysinfo.h"

#include <gio/gio.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <sstream>
#include <thread>
#include <unordered_map>

using namespace sphere;
using namespace text;
namespace fs = std::filesystem;
using namespace fontsapp;

namespace {

enum { ActInstall = 1, ActRemove, ActCopy, ActFind, ActSample, ActAlphabet, ActCustom, ActBigger, ActSmaller,
       ActInfo };
enum Coll { CollAll, CollMine, CollMono, CollThai, CollCjk, CollEmoji, CollFile, CollCount };
enum Mode { Sample, Alphabet, Custom };

constexpr float kToolbarH = 52, kSideW = 200, kListW = 250, kInfoW = 260, kPadX = 26;
const int kSizes[] = {9, 10, 11, 12, 14, 18, 24, 30, 36, 48, 64, 72, 96, 128};

const char* const kPangram = N_("The quick brown fox jumps over the lazy dog");
const char* const kLatin = "The quick brown fox jumps over the lazy dog";
const char* const kThai = "เป็นมนุษย์สุดประเสริฐเลิศคุณค่า กว่าบรรดาฝูงสัตว์เดรัจฉาน";
const char* const kJapanese = "いろはにほへと ちりぬるを 色は匂へど";
const char* const kChinese = "天地玄黄 宇宙洪荒 日月盈昃 辰宿列张";
const char* const kKorean = "다람쥐 헌 쳇바퀴에 타고파";

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

bool isFontFile(const std::string& p) {
    std::string e = lower(fs::path(p).extension().string());
    for (const char* x : {".ttf", ".otf", ".ttc", ".otc", ".woff", ".woff2", ".pfb", ".pfa", ".pcf", ".bdf"})
        if (e == x) return true;
    return false;
}

class Fonts : public App {
public:
    Fonts() : App(*findApp("fonts"), 1080, 680) { setMinSize(820, 480); }
    ~Fonts() override {
        if (worker_.joinable()) worker_.join();
    }

protected:
    void started(const std::vector<std::string>& args) override;
    void languageChanged() override {
        setTitle(tr("Fonts"));
        samples_.clear();
    }
    void settingsChanged() override { redraw(); }
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void scroll(const std::string& hit, float dy) override;
    bool key(const platform::InputEvent& e) override;
    void tick() override;
    std::vector<Menu> menus() override;
    void action(int id) override;
    platform::DropAnswer dragOver(const platform::DragOffer& o) override {
        for (auto& m : o.mimes)
            if (m == "text/uri-list") return {platform::DndCopy, platform::DndCopy, "text/uri-list"};
        return {};
    }
    void drop(float, float, uint32_t, const std::string&, const std::string& data) override;

private:
    std::vector<Family> families_;
    std::vector<int> list_;              // families in view (the collection, the search)
    int coll_ = CollAll;
    std::string famSel_;                 // the selected family's name
    int faceSel_ = -1;                   // the selected style in it (-1: its regular)
    int mode_ = Sample, size_ = 8;       // kSizes[size_]
    bool info_ = false;
    TextEdit search_, custom_;
    enum Focus { None, Search, CustomText } focus_ = None;
    float caretT0_ = 0;
    float listScroll_ = 0, listMax_ = 0, mainScroll_ = 0, mainMax_ = 0;

    // a font file opened (Files, velocity-fonts FILE): shown on its own with Install Font
    struct Opened { std::string path; Family fam; bool installed = false; } opened_;

    // pictures of text in a face (raster.h), as textures
    struct Pic { gfx::Texture tex; int w = 0, h = 0; float base = 0; bool missing = false, ok = false; float used = 0; };
    std::unordered_map<std::string, Pic> pics_;
    int budget_ = 0;                     // new pictures this frame may still make
    std::map<std::string, std::string> samples_;   // family -> the sample text it can show
    std::map<std::string, About> about_;

    // installing / removing, off the UI thread (fc-cache takes a moment)
    std::thread worker_;
    std::atomic<bool> working_{false}, workDone_{false};
    std::vector<std::string> workErrors_, workInstalled_;
    std::string workSelect_;
    int workAlready_ = 0;

    struct { bool open = false, confirm = false; std::string title, msg; } alert_;

    const Family* selected() const {
        if (coll_ == CollFile) return opened_.fam.faces.empty() ? nullptr : &opened_.fam;
        for (auto& f : families_)
            if (f.name == famSel_) return &f;
        return nullptr;
    }
    const Face* face() const {
        const Family* f = selected();
        if (!f || f->faces.empty()) return nullptr;
        return faceSel_ >= 0 && faceSel_ < (int)f->faces.size() ? &f->faces[faceSel_] : &f->regular();
    }
    float sizePt() const { return (float)kSizes[size_]; }
    void refilter();
    void selectFamily(const std::string& name);
    void moveSel(int d);
    void openFile(const std::string& path);
    void installFiles(std::vector<std::string> files);
    void removeSelected();
    void startWork(std::function<void()> work);
    void alert(const std::string& t, const std::string& m, bool confirm = false) {
        alert_ = {true, confirm, t, m};
        redraw();
    }
    std::string sampleFor(const Family& f);
    std::vector<std::string> alphabetFor(const Face& f);
    const Pic* pic(const std::string& file, int index, float size, const std::string& text, Color ink, float maxW);
    const About& aboutOf(const Face& f);
    std::vector<std::string> wrap(const std::string& s, Font f, float size, float maxW);

    void buildSidebar(ui::Node& root, bool focused);
    void buildToolbar(ui::Node& tb, bool focused);
    void buildList(ui::Node& area, float h, bool focused);
    void buildPreview(ui::Node& area, float w, float h, bool focused);
    void buildInfo(ui::Node& area, float h);
};

// ------------------------------------------------------------------------------------- data

void Fonts::started(const std::vector<std::string>& args) {
    setTitle(tr("Fonts"));
    families_ = scan();
    refilter();
    if (!list_.empty()) famSel_ = families_[list_[0]].name;
    for (auto& a : args) {
        std::string p = a;
        if (g_str_has_prefix(a.c_str(), "file://")) {
            gchar* f = g_filename_from_uri(a.c_str(), nullptr, nullptr);
            p = f ? f : "";
            g_free(f);
        }
        if (!p.empty()) {
            openFile(fs::absolute(p).lexically_normal().string());
            break;
        }
    }
}

void Fonts::openFile(const std::string& path) {
    auto faces = facesIn(path);
    if (faces.empty()) {
        alert(trf("“%1” can't be opened.", fs::path(path).filename().string()),
              tr("It isn't a font file Velocity OS can read."));
        return;
    }
    opened_ = {};
    opened_.path = path;
    opened_.fam.name = faces[0].family.empty() ? fs::path(path).stem().string() : faces[0].family;
    for (auto& ff : faces) {
        Face f;
        f.file = path;
        f.index = ff.index;
        f.style = ff.style;
        opened_.fam.faces.push_back(f);
    }
    // installed already: the same family and style from a file of the same name among the fonts
    std::string base = fs::path(path).filename().string();
    for (auto& fam : families_)
        if (fam.name == opened_.fam.name)
            for (auto& f : fam.faces)
                if (fs::path(f.file).filename().string() == base || f.file == path) opened_.installed = true;
    coll_ = CollFile;
    faceSel_ = -1;
    mainScroll_ = 0;
    refilter();
    redraw();
}

void Fonts::refilter() {
    list_.clear();
    std::string q = lower(search_.text);
    if (coll_ == CollFile) return;
    for (size_t i = 0; i < families_.size(); i++) {
        const Family& f = families_[i];
        bool in = coll_ == CollAll || (coll_ == CollMine && f.mine) || (coll_ == CollMono && f.mono) ||
                  (coll_ == CollThai && f.thai) || (coll_ == CollCjk && f.cjk) || (coll_ == CollEmoji && f.emoji);
        if (in && (q.empty() || lower(f.name).find(q) != std::string::npos)) list_.push_back((int)i);
    }
    listScroll_ = std::min(listScroll_, listMax_);
}

void Fonts::selectFamily(const std::string& name) {
    if (name != famSel_) {
        faceSel_ = -1;
        mainScroll_ = 0;
    }
    famSel_ = name;
    redraw();
}

void Fonts::moveSel(int d) {
    if (list_.empty()) return;
    int pos = -1;
    for (size_t k = 0; k < list_.size(); k++)
        if (families_[list_[k]].name == famSel_) pos = (int)k;
    pos = std::clamp(pos < 0 ? 0 : pos + d, 0, (int)list_.size() - 1);
    selectFamily(families_[list_[pos]].name);
    // in view
    const float rowH = 30, y = pos * rowH, viewH = window().h - kToolbarH - 16;
    if (y < listScroll_) listScroll_ = y;
    if (y + rowH > listScroll_ + viewH) listScroll_ = y + rowH - viewH;
}

// what a family is shown with: the sample in the person's language if the font has it, else one in a
// script it has (Thai and CJK fonts in their own), else the characters it has
std::string Fonts::sampleFor(const Family& f) {
    auto it = samples_.find(f.name);
    if (it != samples_.end()) return it->second;
    const Face& r = f.regular();
    std::vector<std::string> tries;
    if (f.thai) tries.push_back(kThai);
    if (f.cjk) {
        tries.push_back(kJapanese);
        tries.push_back(kChinese);
        tries.push_back(kKorean);
    }
    tries.push_back(tr(kPangram));
    tries.push_back(kLatin);
    tries.push_back(kThai);
    std::string s;
    for (auto& t : tries)
        if (covers(r.file, r.index, t)) {
            s = t;
            break;
        }
    if (s.empty()) s = someCharacters(r.file, r.index, 24);
    return samples_[f.name] = s;
}

std::vector<std::string> Fonts::alphabetFor(const Face& f) {
    std::vector<std::string> out;
    for (const char* l : {"ABCDEFGHIJKLM", "NOPQRSTUVWXYZ", "abcdefghijklm", "nopqrstuvwxyz", "1234567890",
                          "!?&@#$%*()[]{}<>/\\“”‘’.,:;", "กขฃคฅฆงจฉชซฌญฎฏฐฑ", "ฒณดตถทธนบปผฝพฟภมย", "รลวศษสหฬอฮ ๐๑๒๓๔๕๖๗๘๙",
                          "あいうえおかきくけこ", "アイウエオカキクケコ", "永和九年岁在癸丑", "가나다라마바사아자차"})
        if (covers(f.file, f.index, l)) out.push_back(l);
    if (out.empty()) {   // a symbol font: what it has, in rows
        std::string all = someCharacters(f.file, f.index, 60);
        std::istringstream in(all);
        std::string ch, row;
        int n = 0;
        while (in >> ch) {
            row += (row.empty() ? "" : " ") + ch;
            if (++n % 12 == 0) {
                out.push_back(row);
                row.clear();
            }
        }
        if (!row.empty()) out.push_back(row);
    }
    return out;
}

// a picture of `text` in the face, `size` logical px, no wider than maxW (logical); null while it is still
// to be made (a few are made each frame, so a long list doesn't hold the window up)
const Fonts::Pic* Fonts::pic(const std::string& file, int index, float size, const std::string& text, Color ink,
                             float maxW) {
    auto& R = r();
    float sc = R.scale();
    char inkKey[40];
    snprintf(inkKey, sizeof inkKey, "%02x%02x%02x%02x", (int)(ink.r * 255), (int)(ink.g * 255), (int)(ink.b * 255),
             (int)(ink.a * 255));
    std::string key = file + "#" + std::to_string(index) + "|" + std::to_string((int)std::lround(size * sc)) + "|" +
                      std::to_string((int)(maxW * sc)) + "|" + inkKey + "|" + text;
    auto it = pics_.find(key);
    if (it != pics_.end()) {
        it->second.used = now();
        return &it->second;
    }
    if (budget_ <= 0) {
        animate();   // more next frame
        return nullptr;
    }
    budget_--;
    Raster ras = renderLine(file, index, size * sc, text, ink, (int)(maxW * sc));
    Pic p;
    p.ok = ras.ok && ras.w > 0;
    p.missing = ras.missing;
    p.w = ras.w;
    p.h = ras.h;
    p.base = ras.baseline;
    p.used = now();
    if (p.ok) R.streamPixels(p.tex, ras.w, ras.h, ras.rgba.data());
    if (pics_.size() > 500) {   // the ones not drawn for longest go
        std::vector<std::pair<float, std::string>> byAge;
        for (auto& [k, v] : pics_) byAge.push_back({v.used, k});
        std::sort(byAge.begin(), byAge.end());
        for (size_t i = 0; i < byAge.size() / 2; i++) {
            R.dropStream(pics_[byAge[i].second].tex);
            pics_.erase(byAge[i].second);
        }
    }
    return &(pics_[key] = p);
}

const About& Fonts::aboutOf(const Face& f) {
    std::string key = f.file + "#" + std::to_string(f.index);
    auto it = about_.find(key);
    if (it == about_.end()) it = about_.emplace(key, describe(f.file, f.index)).first;
    return it->second;
}

std::vector<std::string> Fonts::wrap(const std::string& s, Font f, float size, float maxW) {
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

// ------------------------------------------------------------------------------------- install / remove

void Fonts::startWork(std::function<void()> work) {
    if (working_) return;
    if (worker_.joinable()) worker_.join();
    working_ = true;
    workDone_ = false;
    worker_ = std::thread([this, work] {
        work();
        refreshCache();
        workDone_ = true;
    });
    redraw();
}

void Fonts::installFiles(std::vector<std::string> files) {
    if (files.empty() || working_) return;
    workErrors_.clear();
    workInstalled_.clear();
    workAlready_ = 0;
    workSelect_.clear();
    startWork([this, files] {
        for (auto& f : files) {
            std::string as;
            bool already = false;
            std::string err = install(f, &as, &already);
            if (!err.empty()) workErrors_.push_back(trf("“%1”: %2", fs::path(f).filename().string(), err));
            else if (already) workAlready_++;
            else workInstalled_.push_back(as);
            if (err.empty() && workSelect_.empty()) {
                auto faces = facesIn(as.empty() ? f : as);
                if (!faces.empty()) workSelect_ = faces[0].family;
            }
        }
    });
}

void Fonts::removeSelected() {
    const Family* f = selected();
    if (!f || !f->mine || coll_ == CollFile || working_) return;
    Family copy = *f;
    workErrors_.clear();
    workInstalled_.clear();
    workAlready_ = 0;
    workSelect_.clear();
    for (auto& fc : copy.faces) forget(fc.file);
    startWork([this, copy] {
        std::string err = remove(copy);
        if (!err.empty()) workErrors_.push_back(err);
    });
}

void Fonts::tick() {
    sys::pump();
    if (r().takeDecoded()) redraw();
    if (workDone_) {
        workDone_ = false;
        working_ = false;
        if (worker_.joinable()) worker_.join();
        reload();
        families_ = scan();
        samples_.clear();
        if (!workSelect_.empty()) {
            coll_ = CollMine;
            search_.clear();
            famSel_ = workSelect_;
            faceSel_ = -1;
            mainScroll_ = 0;
        } else if (coll_ == CollFile && !opened_.path.empty()) {
            opened_.installed = false;
        }
        refilter();
        if (!selected() && !list_.empty()) famSel_ = families_[list_[0]].name;
        // in view in the list
        for (size_t k = 0; k < list_.size(); k++)
            if (families_[list_[k]].name == famSel_) listScroll_ = std::max(0.f, k * 30.f - 120);
        if (!workErrors_.empty()) {
            std::string msg;
            for (auto& e : workErrors_) msg += e + "\n";
            alert(workInstalled_.empty() ? tr("The fonts couldn't be installed.") : tr("Some fonts couldn't be installed."),
                  msg);
        } else if (!workInstalled_.empty()) {
            notify(tr("Fonts"), trn("%1 font installed", "%1 fonts installed", (long long)workInstalled_.size()));
        } else if (workAlready_ > 0) {
            alert(tr("Already installed"), tr("These fonts are installed already."));
        }
        redraw();
    }
    if (working_) animate();   // the spinner
}

void Fonts::drop(float, float, uint32_t, const std::string&, const std::string& data) {
    std::istringstream in(data);
    std::vector<std::string> files;
    for (std::string l; std::getline(in, l);) {
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (l.rfind("file://", 0) != 0) continue;
        if (gchar* p = g_filename_from_uri(l.c_str(), nullptr, nullptr)) {
            std::string path = p;
            g_free(p);
            std::error_code ec;
            if (fs::is_directory(path, ec)) {   // a folder of fonts
                for (auto& e : fs::recursive_directory_iterator(path, fs::directory_options::skip_permission_denied, ec))
                    if (e.is_regular_file(ec) && isFontFile(e.path().string())) files.push_back(e.path().string());
            } else {
                files.push_back(path);
            }
        }
    }
    installFiles(files);
}

// ------------------------------------------------------------------------------------- building

void Fonts::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    budget_ = 10;
    root.row().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kContent); });
    root.add(L.box().absolute(0, 0).size(W.w, kToolbarH).hit("title"));
    buildSidebar(root, focused);

    ui::Node& content = L.box().column().grow().shrink(1);
    ui::Node& tb = L.box().row().h(kToolbarH).padEdge(YGEdgeLeft, 14).padEdge(YGEdgeRight, 12).gap(10)
                       .align(YGAlignCenter).hit("title");
    buildToolbar(tb, focused);
    content.add(tb);
    ui::Node& body = L.box().row().grow().shrink(1);
    const float bodyH = W.h - kToolbarH;
    if (coll_ != CollFile) {
        ui::Node& listArea = L.box().w(kListW).hPct(100).clip().hit("list");
        buildList(listArea, bodyH, focused);
        body.add(listArea);
        body.add(L.box().w(1).hPct(100).onPaint([&R](const Rect& f) { R.rect(f, 0, kLine); }));
    }
    float previewW = W.w - kSideW - (coll_ != CollFile ? kListW + 1 : 0) - (info_ ? kInfoW : 0);
    ui::Node& prev = L.box().grow().shrink(1).hPct(100).clip().hit("main");
    buildPreview(prev, previewW, bodyH, focused);
    body.add(prev);
    if (info_) {
        ui::Node& inf = L.box().w(kInfoW).hPct(100).clip().hit("info");
        buildInfo(inf, bodyH);
        body.add(inf);
    }
    content.add(body);
    root.add(content);

    auto p = presence("alert", alert_.open, 0.96f);
    if (p.visible) {
        ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("alert:dim");
        dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
        std::vector<AlertButton> btns;
        if (alert_.confirm) {
            AlertButton rm{tr("Remove"), "alert:remove", true};
            rm.destructive = true;
            btns = {rm, {tr("Cancel"), "alert:cancel", false, true}};
        } else {
            btns = {{tr("OK"), "alert:cancel", true}};
        }
        dim.add(alertCard(alert_.title, alert_.msg, btns, {}, 300));
        root.add(pop(dim, p));
    }
}

void Fonts::buildSidebar(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    ui::Node& outer = L.box().w(kSideW).pad(kSideInset);
    ui::Node& panel = L.box().column().grow().shrink(1).padEdge(YGEdgeTop, kToolbarH - kSideInset).pad(6, 0)
                          .padEdge(YGEdgeTop, kToolbarH - kSideInset);
    bool see = seeThrough();
    panel.onPaint([&R, focused, see](const Rect& f) { sidebarPanel(R, f, focused, see); });
    struct C { int id; const char* name; const char* sym; };
    static const C colls[] = {{CollAll, N_("All Fonts"), "textformat.size"}, {CollMine, N_("My Fonts"), "person.fill"},
                              {CollMono, N_("Monospaced"), "terminal.fill"}, {CollThai, N_("Thai"), "globe.asia.australia.fill"},
                              {CollCjk, N_("Chinese, Japanese & Korean"), "globe"},
                              {CollEmoji, N_("Emoji & Colour"), "star.fill"}};
    auto row = [&](const std::string& hid, const std::string& label, const std::string& sym, bool sel, int count) {
        bool hot = hover() == hid, white = sel && focused;
        ui::Node& n = L.box().row().h(28).pad(8, 0).gap(8).align(YGAlignCenter).hit(hid);
        n.onPaint([&R, sel, hot, focused](const Rect& f) {
            Rect r = f.inset(0, 1);
            if (sel) R.rect(r, 9, focused ? Color{kAccent.r, kAccent.g, kAccent.b, 0.9f} : fg(0.12f));
            else if (hot) R.rect(r, 9, kHover);
        });
        ui::Node& ic = L.box().size(16, 16);
        ic.onPaint([this, sym, white](const Rect& f) { symbol(f.inset(0.5f), sym, white ? Color::white() : kAccent, 0); });
        n.add(ic);
        n.add(L.label(ts().ellipsize(Medium, 13, label, kSideW - 2 * kSideInset - 80), Medium, 13,
                      white ? Color::white() : kInk).grow().shrink(1));
        if (count >= 0)
            n.add(L.label(std::to_string(count), Regular, 11, white ? Color::white(0.8f) : kInk2, 2).shrink(0));
        panel.add(n);
    };
    if (!opened_.path.empty()) {
        ui::Node& hd = L.box().h(19).padEdge(YGEdgeLeft, 8).justify(YGJustifyCenter).margin(YGEdgeTop, 2);
        hd.add(L.label(tr("Opened"), Semibold, 11, fg(0.38f)));
        panel.add(hd);
        row("coll:file", fs::path(opened_.path).filename().string(), "document", coll_ == CollFile, -1);
    }
    ui::Node& hd = L.box().h(19).padEdge(YGEdgeLeft, 8).justify(YGJustifyCenter).margin(YGEdgeTop, opened_.path.empty() ? 2 : 13);
    hd.add(L.label(tr("Collections"), Semibold, 11, fg(0.38f)));
    panel.add(hd);
    for (auto& c : colls) {
        int count = 0;
        for (auto& f : families_)
            count += c.id == CollAll || (c.id == CollMine && f.mine) || (c.id == CollMono && f.mono) ||
                     (c.id == CollThai && f.thai) || (c.id == CollCjk && f.cjk) || (c.id == CollEmoji && f.emoji);
        row("coll:" + std::to_string(c.id), tr(c.name), c.sym, coll_ == c.id, count);
    }
    outer.add(panel);
    root.add(outer);
}

void Fonts::buildToolbar(ui::Node& tb, bool focused) {
    auto& L = layout();
    auto& R = r();
    ui::Node& title = L.box().column().grow().shrink(1).justify(YGJustifyCenter);
    title.add(L.label(tr("Fonts"), kTitleFont, 15, kInk).shrink(1));
    std::string sub = coll_ == CollFile ? opened_.path
                                        : trn("%1 family", "%1 families", (long long)list_.size());
    title.add(L.label(ts().ellipsize(Regular, 11, sub, 220), Regular, 11, kInk2).shrink(1));
    tb.add(title);

    // Sample | Alphabet | Custom
    ui::Node& seg = L.box().row().h(32).pad(3, 0).align(YGAlignCenter);
    seg.onPaint([&R](const Rect& f) { capsule(R, f); });
    static const char* modes[] = {N_("Sample"), N_("Alphabet"), N_("Custom")};
    for (int m = 0; m < 3; m++) {
        std::string h = "mode:" + std::to_string(m), label = tr(modes[m]);
        bool on = mode_ == m, hot = hover() == h;
        float w = ts().measure(Medium, 12, label) + 24;
        ui::Node& n = L.box().size(w, 26).center().hit(h);
        n.onPaint([this, &R, on, hot, label](const Rect& f) {
            if (on) R.rect(f, 13, fg(0.16f));
            else if (hot) R.rect(f, 13, fg(0.07f));
            float tw = ts().measure(Medium, 12, label);
            ts().draw(R, Medium, 12, f.cx() - tw / 2, f.cy() - 8, label, on ? kInk : fg(0.7f));
        });
        seg.add(n);
    }
    tb.add(seg);

    // the size: − 36 pt +
    ui::Node& sz = L.box().row().h(32).pad(3, 0).align(YGAlignCenter);
    sz.onPaint([&R](const Rect& f) { capsule(R, f); });
    for (int k = 0; k < 3; k++) {
        if (k == 1) {
            std::string v = trf("%1 pt", kSizes[size_]);
            sz.add(L.label(v, Medium, 12, kInk, 1).w(std::max(46.f, ts().measure(Medium, 12, v) + 10)));
            continue;
        }
        std::string h = k == 0 ? "size:-" : "size:+";
        bool on = k == 0 ? size_ > 0 : size_ + 1 < (int)std::size(kSizes), hot = hover() == h && on;
        ui::Node& n = L.box().size(32, 26).center();
        if (on) n.hit(h);
        std::string s = k == 0 ? "minus" : "plus";
        n.onPaint([this, &R, s, on, hot](const Rect& f) {
            if (hot) R.rect(f, 13, fg(0.09f));
            symbol(f.inset(10, 7.5f), s, fg(on ? 0.92f : 0.3f), 0);
        });
        sz.add(n);
    }
    tb.add(sz);

    // install, remove, info
    const Family* sel = selected();
    ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
    c.onPaint([&R](const Rect& f) { capsule(R, f); });
    struct B { const char* hit; const char* sym; bool on; bool lit; };
    for (B b : {B{"tb:install", "plus", !working_, false},
                B{"tb:remove", "minus", sel && sel->mine && coll_ != CollFile && !working_, false},
                B{"tb:info", "info.circle", true, info_}}) {
        std::string h = b.hit, s = b.sym;
        bool hot = hover() == h && b.on, on = b.on, lit = b.lit;
        ui::Node& n = L.box().size(40, 30).center();
        if (on) n.hit(h);
        n.onPaint([this, &R, s, hot, on, lit](const Rect& f) {
            if (lit) R.rect(f, 15, kAccent.alpha(0.22f));
            else if (hot) R.rect(f, 15, fg(0.09f));
            symbol(f.inset(12, 8), s, lit ? kAccent : fg(on ? 0.92f : 0.3f), 0);
        });
        c.add(n);
    }
    tb.add(c);

    // search
    if (coll_ != CollFile) {
        ui::Node& sf = L.box().size(180, 30).hit("search");
        bool active = focus_ == Search && focused;
        sf.onPaint([this, &R, active](const Rect& f) {
            R.rect(f, 15, fg(active ? 0.1f : 0.07f));
            if (active) R.rectBorder(f, 15, Color::black(0), 2, kAccent.alpha(0.8f));
            symbol({f.x + 10, f.cy() - 6.5f, 13, 13}, "magnifyingglass", fg(0.5f), 0);
            Rect tf{f.x + 26, f.y + 4, f.w - 32, f.h - 8};
            if (active) drawTextField(search_, tf, 12.5f, 0, caretT0_, true);
            else
                ts().draw(R, Regular, 12.5f, tf.x + 6, f.cy() - 8,
                          search_.text.empty() ? tr("Search") : ts().ellipsize(Regular, 12.5f, search_.text, tf.w - 8),
                          search_.text.empty() ? fg(0.4f) : kInk);
        });
        tb.add(sf);
    }
}

// the families, each named in its own font (the UI font for one that can't show its name)
void Fonts::buildList(ui::Node& area, float height, bool focused) {
    auto& L = layout();
    auto& R = r();
    const float rowH = 30;
    listMax_ = std::max(0.f, list_.size() * rowH + 16 - height);
    listScroll_ = std::clamp(listScroll_, 0.f, listMax_);
    size_t first = (size_t)std::max(0.f, (listScroll_ - 8) / rowH);
    for (size_t k = first; k < list_.size(); k++) {
        float y = 8 + k * rowH - listScroll_;
        if (y > height) break;
        int fi = list_[k];
        const Family& f = families_[fi];
        bool sel = f.name == famSel_;
        std::string hid = "fam:" + std::to_string(fi);
        bool hot = hover() == hid;
        ui::Node& n = L.box().absolute(8, y).size(kListW - 16, rowH).hit(hid);
        n.onPaint([this, &R, fi, sel, hot, focused](const Rect& fr) {
            const Family& f = families_[fi];
            if (sel) R.rect(fr.inset(0, 1), 8, focused ? kAccent : fg(0.14f));
            else if (hot) R.rect(fr.inset(0, 1), 8, kHover);
            Color ink = sel && focused ? Color::white() : kInk;
            std::string count = f.faces.size() > 1 ? std::to_string(f.faces.size()) : "";
            float cw = count.empty() ? 0 : ts().measure(Regular, 11, count) + 10;
            float maxW = fr.w - 20 - cw;
            const Face& rf = f.regular();
            const Pic* p = covers(rf.file, rf.index, f.name) ? pic(rf.file, rf.index, 14, f.name, ink, maxW) : nullptr;
            if (p && p->ok && !p->missing) {
                float sc = R.scale();
                R.image({fr.x + 10, std::round(fr.cy() - p->base / sc + 5), p->w / sc, p->h / sc}, p->tex.id, 0);
            } else {
                ts().draw(R, Regular, 13, fr.x + 10, fr.cy() - 8.5f, ts().ellipsize(Regular, 13, f.name, maxW), ink);
            }
            if (!count.empty())
                ts().draw(R, Regular, 11, fr.right() - cw, fr.cy() - 7.5f, count,
                          sel && focused ? Color::white(0.75f) : kInk2);
        });
        area.add(n);
    }
    if (list_.empty()) {
        std::string none = !search_.text.empty() ? tr("No Results")
                           : coll_ == CollMine ? tr("No fonts of your own yet. Drop font files here to install them.")
                                               : tr("No Fonts");
        auto lines = wrap(none, Regular, 12.5f, kListW - 40);
        ui::Node& n = L.box().absolute(0, 0).size(kListW, height);
        n.onPaint([this, &R, lines](const Rect& f) {
            float y = f.cy() - lines.size() * 9.f;
            for (auto& l : lines) {
                float tw = ts().measure(Regular, 12.5f, l);
                ts().draw(R, Regular, 12.5f, f.cx() - tw / 2, y, l, fg(0.45f));
                y += 18;
            }
        });
        area.add(n);
    }
}

// the selected family: its name, then each style in the sample (Sample, Custom) or one style's letters
// (Alphabet), at the size chosen. Laid out here; only what is in view is made into nodes.
void Fonts::buildPreview(ui::Node& view, float width, float height, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Family* fam = selected();
    if (!fam) {
        std::string none = families_.empty() ? tr("Fontconfig lists no fonts.") : tr("No Family Selected");
        ui::Node& n = L.box().absolute(0, 0).size(width, height);
        n.onPaint([this, &R, none](const Rect& f) {
            float tw = ts().measure(Regular, 14, none);
            ts().draw(R, Regular, 14, f.cx() - tw / 2, f.cy() - 10, none, fg(0.45f));
        });
        view.add(n);
        return;
    }
    const float x = kPadX, w = std::max(120.f, width - 2 * kPadX);
    mainScroll_ = std::clamp(mainScroll_, 0.f, mainMax_);
    auto place = [&](float y, float h) -> ui::Node* {
        if (y + h < mainScroll_ - 40 || y > mainScroll_ + height + 40) return nullptr;
        ui::Node& n = L.box().absolute(x, y - mainScroll_).size(w, h);
        view.add(n);
        return &n;
    };
    float y = 18;
    // the family's name and what it is
    {
        std::string name = fam->name;
        std::string what = trn("%1 style", "%1 styles", (long long)fam->faces.size());
        if (coll_ == CollFile) what += "  ·  " + (opened_.installed ? tr("Installed") : tr("Not installed"));
        else if (fam->mine) what += "  ·  " + tr("Installed by you");
        else what += "  ·  " + tr("Installed with the system");
        bool file = coll_ == CollFile, installed = opened_.installed, busy = working_;
        if (ui::Node* n = place(y, 50)) {
            n->onPaint([this, &R, name, what, file, installed, busy](const Rect& f) {
                ts().draw(R, kTitleFont, 24, f.x, f.y, ts().ellipsize(kTitleFont, 24, name, f.w - (file ? 150 : 0)), kInk);
                ts().draw(R, Regular, 12, f.x, f.y + 32, what, kInk2);
                if (busy) spinner({f.right() - 22, f.y + 6, 20, 20}, fg(0.6f));
                (void)installed;
            });
            if (file && !installed && !busy) {   // Install Font
                std::string label = tr("Install Font");
                float bw = ts().measure(Medium, 13, label) + 34;
                ui::Node& b = L.box().absolute(w - bw, 4).size(bw, 30).hit("install-opened");
                bool hot = hover() == "install-opened";
                b.onPaint([this, &R, label, hot, focused](const Rect& f) {
                    R.rect(f, f.h / 2, focused ? (hot ? accentHot() : kAccent) : fg(0.16f));
                    float tw = ts().measure(Medium, 13, label);
                    ts().draw(R, Medium, 13, f.cx() - tw / 2, f.cy() - 8.5f, label, focused ? Color::white() : kInk);
                });
                n->add(b);
            }
        }
        y += 50 + 14;
    }
    // Custom: the text to show, typed here
    if (mode_ == Custom) {
        bool active = focus_ == CustomText && focused;
        if (ui::Node* n = place(y, 34)) {
            n->hit("custom");
            n->onPaint([this, &R, active](const Rect& f) {
                R.rect(f, 10, fg(active ? 0.09f : 0.06f));
                if (active) R.rectBorder(f, 10, Color::black(0), 2, kAccent.alpha(0.8f));
                Rect tf{f.x + 8, f.y + 5, f.w - 16, f.h - 10};
                if (active) drawTextField(custom_, tf, 13, 0, caretT0_, true);
                else
                    ts().draw(R, Regular, 13, tf.x + 6, f.cy() - 8.5f,
                              custom_.text.empty() ? tr("Type text to see it in this font")
                                                   : ts().ellipsize(Regular, 13, custom_.text, tf.w - 8),
                              custom_.text.empty() ? fg(0.4f) : kInk);
            });
        }
        y += 34 + 18;
    }
    const float sc = R.scale(), size = sizePt();
    // a line of text in a face: its height comes from the picture once made (a guess until then)
    auto lineH = [&](const Face& fc, const std::string& t) {
        auto it = pics_.end();
        (void)it;
        const Pic* p = pic(fc.file, fc.index, size, t, kInk, w);
        return p && p->ok ? p->h / sc : size * 1.5f;
    };
    Color ink = kInk;
    if (mode_ == Alphabet) {
        const Face* fc = face();
        if (fc) {
            std::string label = fc->style;
            if (ui::Node* n = place(y, 18))
                n->onPaint([this, &R, label](const Rect& f) { ts().draw(R, Medium, 11, f.x, f.y, label, kInk2); });
            y += 22;
            for (auto& line : alphabetFor(*fc)) {
                float h = lineH(*fc, line);
                if (ui::Node* n = place(y, h)) {
                    std::string file = fc->file;
                    int idx = fc->index;
                    n->onPaint([this, &R, file, idx, line, size, ink, w](const Rect& f) {
                        if (const Pic* p = pic(file, idx, size, line, ink, w); p && p->ok)
                            R.image({f.x, f.y, p->w / R.scale(), p->h / R.scale()}, p->tex.id, 0);
                    });
                }
                y += h + 4;
            }
        }
    } else {
        std::string text = mode_ == Custom && !custom_.text.empty() ? custom_.text : sampleFor(*fam);
        for (size_t i = 0; i < fam->faces.size(); i++) {
            const Face& fc = fam->faces[i];
            float h = lineH(fc, text);
            bool sel = faceSel_ == (int)i;
            std::string hid = "face:" + std::to_string(i);
            if (ui::Node* n = place(y, 20 + h + 10)) {
                n->hit(hid);
                std::string file = fc.file, style = fc.style;
                int idx = fc.index;
                bool hot = hover() == hid;
                n->onPaint([this, &R, file, idx, style, text, size, ink, w, sel, hot, focused](const Rect& f) {
                    if (sel) R.rect(f.inset(-10, 0), 10, focused ? kAccent.alpha(0.14f) : fg(0.06f));
                    else if (hot) R.rect(f.inset(-10, 0), 10, fg(0.035f));
                    ts().draw(R, Medium, 11, f.x, f.y + 4, style, sel ? kAccent : kInk2);
                    if (const Pic* p = pic(file, idx, size, text, ink, w); p && p->ok)
                        R.image({f.x, f.y + 20, p->w / R.scale(), p->h / R.scale()}, p->tex.id, 0);
                });
            }
            y += 20 + h + 10 + 6;
        }
    }
    float max = std::max(0.f, y + 16 - height);
    if (max != mainMax_) {
        mainMax_ = max;
        if (mainScroll_ > mainMax_) mainScroll_ = mainMax_;
    }
}

// what the selected style says about itself
void Fonts::buildInfo(ui::Node& area, float height) {
    auto& L = layout();
    auto& R = r();
    area.onPaint([&R](const Rect& f) {
        R.rect({f.x, f.y, 1, f.h}, 0, kLine);
        R.rect({f.x + 1, f.y, f.w - 1, f.h}, 0, fg(0.025f));
    });
    const Face* fc = face();
    if (!fc) return;
    const About& a = aboutOf(*fc);
    std::vector<std::pair<std::string, std::string>> rows = {
        {tr("Font Name"), a.fullName.empty() ? a.family + " " + a.style : a.fullName},
        {tr("PostScript name"), a.postscript},
        {tr("Style"), a.style},
        {tr("Kind"), a.format + (a.variable ? " · " + tr("Variable") : "") + (a.color ? " · " + tr("Colour") : "")},
        {tr("Version"), a.version},
        {tr("Designer"), a.designer},
        {tr("Maker"), a.maker},
        {tr("Glyphs"), std::to_string(a.glyphs)},
    };
    if (a.variable) {
        std::string ax;
        for (auto& s : a.axes) ax += (ax.empty() ? "" : "\n") + s;
        rows.push_back({tr("Axes"), ax});
    }
    rows.push_back({tr("File"), fc->file});
    rows.push_back({tr("Copyright"), a.copyright});
    rows.push_back({tr("Licence"), a.license});
    float y = 16;
    const float x = 16, w = kInfoW - 32;
    ui::Node& title = L.box().absolute(x, y).size(w, 20);
    title.add(L.label(tr("Info"), Semibold, 13, kInk));
    area.add(title);
    y += 28;
    for (auto& [k, v] : rows) {
        if (v.empty()) continue;
        std::vector<std::string> lines;
        std::istringstream in(v);
        for (std::string part; std::getline(in, part);)
            for (auto& l : wrap(part, Regular, 12, w)) lines.push_back(l);
        if (lines.size() > 6) {
            lines.resize(6);
            lines.back() = ts().ellipsize(Regular, 12, lines.back() + " …", w);
        }
        float h = 16 + lines.size() * 16;
        if (y + h > height - 8) break;
        ui::Node& n = L.box().absolute(x, y).size(w, h);
        std::string key = k;
        n.onPaint([this, &R, key, lines](const Rect& f) {
            ts().draw(R, Medium, 11, f.x, f.y, key, kInk2);
            for (size_t i = 0; i < lines.size(); i++) ts().draw(R, Regular, 12, f.x, f.y + 16 + i * 16, lines[i], kInk);
        });
        area.add(n);
        y += h + 10;
    }
}

// ------------------------------------------------------------------------------------- input

void Fonts::click(const std::string& hit, bool dbl) {
    if (alert_.open) {
        if (hit == "alert:remove") {
            alert_.open = false;
            removeSelected();
        } else if (hit == "alert:cancel") {
            alert_.open = false;
        }
        redraw();
        return;
    }
    Focus was = focus_;
    focus_ = None;
    if (hit.rfind("coll:", 0) == 0) {
        std::string c = hit.substr(5);
        coll_ = c == "file" ? (int)CollFile : atoi(c.c_str());
        listScroll_ = 0;
        refilter();
        if (coll_ != CollFile) {
            bool in = std::any_of(list_.begin(), list_.end(), [&](int i) { return families_[i].name == famSel_; });
            if (!in && !list_.empty()) selectFamily(families_[list_[0]].name);
        } else {
            faceSel_ = -1;
        }
    } else if (hit.rfind("fam:", 0) == 0) {
        int i = atoi(hit.c_str() + 4);
        if (i >= 0 && i < (int)families_.size()) selectFamily(families_[i].name);
    } else if (hit.rfind("face:", 0) == 0) {
        faceSel_ = atoi(hit.c_str() + 5);
        if (dbl) action(ActAlphabet);
    } else if (hit.rfind("mode:", 0) == 0) {
        mode_ = atoi(hit.c_str() + 5);
        mainScroll_ = 0;
        if (mode_ == Custom) {
            focus_ = CustomText;
            caretT0_ = now();
        }
    } else if (hit == "size:-") {
        action(ActSmaller);
    } else if (hit == "size:+") {
        action(ActBigger);
    } else if (hit == "tb:install") {
        action(ActInstall);
    } else if (hit == "tb:remove") {
        action(ActRemove);
    } else if (hit == "tb:info") {
        action(ActInfo);
    } else if (hit == "search") {
        focus_ = Search;
        caretT0_ = now();
    } else if (hit == "custom") {
        focus_ = CustomText;
        caretT0_ = now();
    } else if (hit == "install-opened") {
        installFiles({opened_.path});
    }
    (void)was;
    redraw();
}

void Fonts::scroll(const std::string& hit, float dy) {
    if (hit == "list" || hit.rfind("fam:", 0) == 0) listScroll_ = std::clamp(listScroll_ + dy, 0.f, listMax_);
    else if (hit == "main" || hit == "custom" || hit.rfind("face:", 0) == 0) mainScroll_ = std::clamp(mainScroll_ + dy, 0.f, mainMax_);
    redraw();
}

bool Fonts::key(const platform::InputEvent& e) {
    if (!e.pressed) return false;
    if (alert_.open) {
        if (e.keysym == XKB_KEY_Escape) click("alert:cancel", false);
        else if (e.keysym == XKB_KEY_Return) click(alert_.confirm ? "alert:remove" : "alert:cancel", false);
        return true;
    }
    const bool cmd = e.super || e.ctrl;
    auto is = [&](uint32_t a, uint32_t b) { return e.keysym == a || e.keysym == b; };
    if (cmd) {
        if (is(XKB_KEY_o, XKB_KEY_O)) { action(ActInstall); return true; }
        if (is(XKB_KEY_f, XKB_KEY_F)) { action(ActFind); return true; }
        if (is(XKB_KEY_i, XKB_KEY_I)) { action(ActInfo); return true; }
        if (e.keysym == XKB_KEY_1) { action(ActSample); return true; }
        if (e.keysym == XKB_KEY_2) { action(ActAlphabet); return true; }
        if (e.keysym == XKB_KEY_3) { action(ActCustom); return true; }
        if (is(XKB_KEY_plus, XKB_KEY_equal) || e.keysym == XKB_KEY_KP_Add) { action(ActBigger); return true; }
        if (e.keysym == XKB_KEY_minus || e.keysym == XKB_KEY_KP_Subtract) { action(ActSmaller); return true; }
        if (is(XKB_KEY_c, XKB_KEY_C) && focus_ == None) { action(ActCopy); return true; }
    }
    if (focus_ != None) {
        TextEdit& t = focus_ == Search ? search_ : custom_;
        if (e.keysym == XKB_KEY_Escape) {
            if (focus_ == Search) {
                search_.clear();
                refilter();
            }
            focus_ = None;
            redraw();
            return true;
        }
        if (focus_ == Search && (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_Down)) {
            focus_ = None;
            if (!list_.empty()) selectFamily(families_[list_[0]].name);
            return true;
        }
        caretT0_ = now();
        auto changed = [this] {
            if (focus_ == Search) {
                listScroll_ = 0;
                refilter();
            }
            redraw();
        };
        if (textKey(t, e, changed)) changed();
        return true;
    }
    switch (e.keysym) {
    case XKB_KEY_Up: moveSel(-1); return true;
    case XKB_KEY_Down: moveSel(1); return true;
    case XKB_KEY_Page_Up: mainScroll_ = std::max(0.f, mainScroll_ - (window().h - 140)); redraw(); return true;
    case XKB_KEY_Page_Down: mainScroll_ = std::min(mainMax_, mainScroll_ + (window().h - 140)); redraw(); return true;
    case XKB_KEY_BackSpace: case XKB_KEY_Delete: action(ActRemove); return true;
    }
    return false;
}

std::vector<Menu> Fonts::menus() {
    const Family* f = selected();
    bool canRemove = f && f->mine && coll_ != CollFile && !working_;
    auto item = [](std::string l, std::string sc, int a, bool dis = false, bool chk = false) {
        MenuEntry e{std::move(l), std::move(sc), a};
        e.disabled = dis;
        e.checked = chk;
        return e;
    };
    return {{tr("File"),
             {item(tr("Install Fonts…"), "⌘O", ActInstall, working_),
              item(canRemove ? trf("Remove “%1” Family…", f->name) : tr("Remove Family…"), "⌫", ActRemove, !canRemove)}},
            {tr("Edit"), {item(tr("Copy Family Name"), "⌘C", ActCopy, !f), item(tr("Find"), "⌘F", ActFind)}},
            {trc("menu", "View"),
             {item(tr("Sample"), "⌘1", ActSample, false, mode_ == Sample),
              item(tr("Alphabet"), "⌘2", ActAlphabet, false, mode_ == Alphabet),
              item(tr("Custom"), "⌘3", ActCustom, false, mode_ == Custom), separator(),
              item(tr("Bigger"), "⌘+", ActBigger, size_ + 1 >= (int)std::size(kSizes)),
              item(tr("Smaller"), "⌘−", ActSmaller, size_ <= 0), separator(),
              item(info_ ? tr("Hide Info") : tr("Show Info"), "⌘I", ActInfo)}}};
}

void Fonts::action(int id) {
    switch (id) {
    case ActInstall: {
        std::string from = sysinfo::homeDir() + "/Downloads";
        bool ok = sys::pickFiles(tr("Install Fonts"),
                                 {"font/ttf", "font/otf", "font/collection", "font/woff", "font/woff2",
                                  "application/x-font-ttf", "application/x-font-otf", "application/vnd.ms-opentype",
                                  "application/x-font-type1", "application/x-font-pcf"},
                                 from, true, [this](std::vector<std::string> files) { installFiles(files); });
        if (!ok)
            alert(tr("No file chooser"),
                  tr("Install xdg-desktop-portal-gtk, or drop font files on the window to install them."));
        break;
    }
    case ActRemove: {
        const Family* f = selected();
        if (!f || coll_ == CollFile || working_) break;
        if (!f->mine) {
            alert(trf("“%1” can't be removed.", f->name), tr("Fonts that came with the system can't be removed here."));
            break;
        }
        alert(trf("Remove “%1”?", f->name),
              trn("Its file goes to the Trash. Apps that use it show another font instead.",
                  "Its %1 files go to the Trash. Apps that use it show another font instead.",
                  (long long)f->faces.size()),
              true);
        break;
    }
    case ActCopy:
        if (const Family* f = selected()) copyText(f->name);
        break;
    case ActFind:
        if (coll_ == CollFile) coll_ = CollAll, refilter();
        focus_ = Search;
        search_.selectAll();
        caretT0_ = now();
        break;
    case ActSample: mode_ = Sample; mainScroll_ = 0; break;
    case ActAlphabet: mode_ = Alphabet; mainScroll_ = 0; break;
    case ActCustom:
        mode_ = Custom;
        mainScroll_ = 0;
        focus_ = CustomText;
        caretT0_ = now();
        break;
    case ActBigger: size_ = std::min(size_ + 1, (int)std::size(kSizes) - 1); break;
    case ActSmaller: size_ = std::max(size_ - 1, 0); break;
    case ActInfo: info_ = !info_; break;
    }
    redraw();
}

} // namespace

int main(int argc, char** argv) {
    Fonts app;
    return app.run(argc, argv);
}
