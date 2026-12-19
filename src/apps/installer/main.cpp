// velocity-installer: Install Velocity OS, on the live medium (Arch-based, or the Debian edition). The steps go down a
// sidebar
// with their dots, beside a framed pane with Go Back and Continue. It asks for: language (install or
// try), keyboard layout, internet, applications and drivers, the disk (erase it; ext4 or Btrfs, optional
// encryption), the account, the time zone (a map of them), a review, then the installation with its
// progress and a slideshow, and Restart.
// The work is os/archiso's velocityos-install (--machine): the answers go to it on stdin (the passwords
// never touch a disk), its progress comes back line by line. It runs through sudo -n (the live user is
// an administrator without a password there), else pkexec.
// Tests: VELOCITY_FAKE_INSTALL=1 lists made-up disks and networks and runs the backend with --dry-run
// (nothing is touched); VELOCITYOS_FAKE_UEFI=0|1 pretends the firmware; VELOCITY_INSTALL_STEP=N opens on step N.
// VELOCITY_INSTALL_BACKEND: the script.
// The installer only changes this session (language, keyboard) on the live medium itself.
#include "apps/installer/common.h"
#include "sphere/app.h"
#include "sphere/keyboard.h"
#include "sphere/system.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

using namespace sphere;
using namespace text;
namespace fs = std::filesystem;

namespace {

constexpr int kW = 860, kH = 600;
constexpr float kTop = 44, kSideW = 212, kPad = 26;
const Color kGreen = Color::rgb(52, 199, 89), kRed = Color::rgb(255, 59, 48), kOrange = Color::rgb(255, 149, 0);

enum Step { SWelcome, SKeyboard, SInternet, SSoftware, SDisk, SAccount, STime, SReview, SInstall, SFinish, SCount };
const char* const kStepNames[SCount] = {N_("Introduction"), N_("Keyboard"),  N_("Internet"),  N_("Software"),
                                        N_("Destination"),  N_("Account"),   N_("Time Zone"), N_("Review"),
                                        N_("Installation"), N_("Summary")};
const char* const kStepTitles[SCount] = {N_("Welcome to Velocity OS"),     N_("Keyboard layout"),
                                         N_("Connect to the internet"), N_("Applications"),
                                         N_("Disk setup"),              N_("Create your account"),
                                         N_("Select your time zone"),   N_("Review your choices"),
                                         N_("Installing Velocity OS"),     N_("Installation complete")};

// what velocityos-install's STEP lines say (shown through tr())
[[maybe_unused]] const char* const kBackendSteps[] = {
    N_("Preparing the disk"), N_("Encrypting the disk"), N_("Formatting"),
        N_("Downloading and installing the software"),
    N_("Setting up the system"), N_("Setting up the encryption"), N_("Installing the boot loader"), N_("Finishing"),
    // the Debian edition's (os/debian)
    N_("Copying the system"), N_("Setting up the boot splash"), N_("Copying Recovery")};

bool fakeMode() { return getenv("VELOCITY_FAKE_INSTALL") != nullptr; }
// the Debian edition (os/debian): its USB stick's live system (velocity.live: /run/velocity/live), Velocity Boot
bool debianEdition() { return fs::exists("/etc/debian_version"); }
bool liveMedium() {
    return fs::exists("/run/archiso/bootmnt") || fs::exists("/opt/velocityos-repo") || fs::exists("/run/velocity/live");
}
bool uefi() {
    if (const char* f = getenv("VELOCITYOS_FAKE_UEFI")) return *f == '1';
    return fakeMode() || fs::exists("/sys/firmware/efi/efivars");
}
// The Debian edition installs for UEFI only (os/debian: GRUB for x86_64-efi); the Arch edition does BIOS too
bool firmwareOk() { return uefi() || !debianEdition(); }
bool canInstall() { return (fakeMode() || liveMedium()) && firmwareOk(); }

std::string capture(const std::string& cmd) {
    std::string out;
    if (FILE* p = popen(cmd.c_str(), "r")) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
        pclose(p);
    }
    return out;
}

std::string exeDir() {
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec).parent_path().string();
}

// velocityos-install: $VELOCITY_INSTALL_BACKEND, the live medium's, else this checkout's (build/../os/...)
std::string backendPath() {
    if (const char* b = getenv("VELOCITY_INSTALL_BACKEND")) return b;
    if (fs::exists("/usr/local/bin/velocityos-install")) return "/usr/local/bin/velocityos-install";
    // (a checkout on a Debian-like system: the Debian edition's first)
    const char* arch[] = {"/../os/archiso/airootfs/usr/local/bin/velocityos-install",
                          "/../../os/archiso/airootfs/usr/local/bin/velocityos-install"};
    const char* deb[] = {"/../os/debian/rootfs/usr/local/bin/velocityos-install",
                         "/../../os/debian/rootfs/usr/local/bin/velocityos-install"};
    std::vector<const char*> order;
    for (const char* r : debianEdition() ? deb : arch) order.push_back(r);
    for (const char* r : debianEdition() ? arch : deb) order.push_back(r);
    for (const char* rel : order) {
        std::string p = exeDir() + rel;
        if (fs::exists(p)) return fs::weakly_canonical(p).string();
    }
    return "velocityos-install";
}

// decimal units: 1 TB, 500.1 GB
std::string sizeStr(uint64_t b) {
    const char* u[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    double v = (double)b;
    int i = 0;
    while (v >= 1000 && i < 5) v /= 1000, i++;
    char buf[32];
    if (i == 0 || v >= 100 || std::fabs(v - std::round(v)) < 0.05)
        snprintf(buf, sizeof buf, "%.0f %s", std::round(v), u[i]);
    else snprintf(buf, sizeof buf, "%.1f %s", v, u[i]);
    return buf;
}

// ---------------------------------------------------------------- disks
struct Disk {
    std::string name, model, tran;
    uint64_t size = 0;
    bool removable = false, live = false;
    std::vector<std::string> parts;   // "Windows (NTFS, 451 GB)"
    bool tooSmall() const { return size < 24ull * 1000 * 1000 * 1000; }   // velocityos-install: 24 GB
    bool usable() const { return !live && !tooSmall(); }
};

// lsblk -P: KEY="value" pairs (\xNN escapes)
std::map<std::string, std::string> pairs(const std::string& line) {
    std::map<std::string, std::string> m;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && line[i] == ' ') i++;
        size_t eq = line.find("=\"", i);
        if (eq == std::string::npos) break;
        std::string k = line.substr(i, eq - i), v;
        size_t j = eq + 2;
        while (j < line.size() && line[j] != '"') {
            if (line[j] == '\\' && j + 3 < line.size() && line[j + 1] == 'x') {
                v += (char)strtol(line.substr(j + 2, 2).c_str(), nullptr, 16);
                j += 4;
            } else {
                v += line[j++];
            }
        }
        m[k] = v;
        i = j + 1;
    }
    return m;
}

std::string fsLabel(const std::string& t) {
    static const std::map<std::string, std::string> n = {{"ntfs", "NTFS"}, {"vfat", "FAT32"}, {"exfat", "ExFAT"},
                                                         {"ext4", "ext4"}, {"btrfs", "Btrfs"}, {"xfs", "XFS"},
                                                         {"crypto_LUKS", "LUKS"}, {"swap", "swap"}, {"apfs", "APFS"}};
    auto it = n.find(t);
    return it == n.end() ? t : it->second;
}

std::vector<Disk> listDisks() {
    std::vector<Disk> out;
    if (fakeMode() || getenv("VELOCITY_FAKE_DISKS")) {
        out.push_back({"nvme0n1", "NVMe SSD 1TB", "nvme", 1000204886016ull, false, false,
                       {"EFI (FAT32, 105 MB)", "Windows (NTFS, 499 GB)", "Recovery (NTFS, 650 MB)"}});
        out.push_back({"sda", "WDC WD20EZRZ-00Z5HB0", "sata", 2000398934016ull, false, false, {"Data (ext4, 2 TB)"}});
        out.push_back({"sdb", "SanDisk Ultra Fit", "usb", 30765219840ull, true, true,
                       {"VELOCITY_202612 (ISO 9660, 2.1 GB)"}});
        out.push_back({"sdc", "Kingston DataTraveler 3.0", "usb", 15502147584ull, true, false,
                       {"KINGSTON (FAT32, 15.5 GB)"}});
        return out;
    }
    // (the Debian edition's: the stick's ROOT-A, where the System is read from)
    std::string live = capture("findmnt -no SOURCE /run/archiso/bootmnt 2>/dev/null || "
                               "{ [ -f /run/velocity/live ] && readlink -f /dev/disk/by-partuuid/$(sed 's/^PARTUUID=//' "
                               "/run/velocity/system | tr A-F a-f); } 2>/dev/null");
    live = live.substr(0, live.find('\n'));
    std::istringstream ss(capture("lsblk -dnbP -e 7,11 -o NAME,SIZE,TYPE,RM,TRAN,MODEL 2>/dev/null"));
    std::string line;
    while (std::getline(ss, line)) {
        auto m = pairs(line);
        if (m["TYPE"] != "disk" || m["NAME"].rfind("zram", 0) == 0) continue;
        Disk d;
        d.name = m["NAME"];
        d.model = m["MODEL"];
        d.tran = m["TRAN"];
        d.size = strtoull(m["SIZE"].c_str(), nullptr, 10);
        d.removable = m["RM"] == "1";
        d.live = !live.empty() && live.rfind("/dev/" + d.name, 0) == 0;
        std::istringstream ps(capture("lsblk -nbP -o NAME,TYPE,FSTYPE,LABEL,PARTLABEL,SIZE /dev/" + d.name +
                                      " 2>/dev/null"));
        std::string pl;
        while (std::getline(ps, pl)) {
            auto p = pairs(pl);
            if (p["TYPE"] != "part") continue;
            std::string nm = !p["LABEL"].empty() ? p["LABEL"] : !p["PARTLABEL"].empty() ? p["PARTLABEL"] : p["NAME"];
            std::string fst = fsLabel(p["FSTYPE"]);
            std::string sz = sizeStr(strtoull(p["SIZE"].c_str(), nullptr, 10));
            d.parts.push_back(nm + " (" + (fst.empty() ? sz : fst + ", " + sz) + ")");
        }
        if (d.model.empty()) d.model = d.name;
        out.push_back(d);
    }
    return out;
}

// layouts whose letters aren't Latin: English (US) goes with them, first (logins and the console)
bool nonLatin(const std::string& layout) {
    static const std::set<std::string> s = {"th", "ru", "ua", "bg", "by", "mk", "rs", "gr", "il", "ara", "ir", "af",
                                            "in", "bd", "lk", "np", "kh", "la", "mm", "ge", "am", "mn", "kz", "kg",
                                            "tj", "pk", "iq", "sy", "cn", "tw", "jp", "kr", "et", "mv"};
    return s.count(layout) > 0;
}

std::string login(const std::string& full) {
    std::string out;
    for (char c : full.substr(0, full.find(' '))) {
        c = (char)tolower((unsigned char)c);
        if (isalnum((unsigned char)c) || c == '-' || c == '_') out += c;
    }
    while (!out.empty() && (isdigit((unsigned char)out[0]) || out[0] == '-')) out.erase(0, 1);
    return out.substr(0, 32);
}

bool validLogin(const std::string& u) {
    if (u.empty() || u.size() > 32 || u == "root") return false;
    if (!(islower((unsigned char)u[0]) || u[0] == '_')) return false;
    for (char c : u)
        if (!(islower((unsigned char)c) || isdigit((unsigned char)c) || c == '-' || c == '_')) return false;
    static const std::set<std::string> taken = {"bin", "daemon", "mail", "ftp", "http", "nobody", "dbus", "greeter",
                                                "systemd-network", "polkitd", "avahi", "git", "sys", "adm", "wheel"};
    return !taken.count(u);
}

bool validHost(const std::string& h) {
    if (h.empty() || h.size() > 63 || h.front() == '-' || h.back() == '-') return false;
    for (char c : h)
        if (!(isalnum((unsigned char)c) || c == '-')) return false;
    return true;
}

// ---------------------------------------------------------------- the app
class Installer : public App {
public:
    Installer() : App(*findApp("installer"), kW, kH) { setMinSize(800, 560); }

protected:
    bool toolbarWindow() const override { return false; }
    float titleBarH() const override { return kTop; }

    void started(const std::vector<std::string>&) override {
        signal(SIGPIPE, SIG_IGN);
        setTitle(tr("Install Velocity OS"));
        lang_ = i18n::lang();
        disks_ = listDisks();
        for (size_t i = 0; i < disks_.size(); i++)
            if (disks_[i].usable() && !disks_[i].removable) { disk_ = (int)i; break; }
        if (disk_ < 0)
            for (size_t i = 0; i < disks_.size(); i++)
                if (disks_[i].usable()) { disk_ = (int)i; break; }
        zone_ = inst::currentZone();
        if (zone_.empty() || zone_ == "UTC" || zone_ == "Etc/UTC") zone_ = "Asia/Bangkok";
        setLanguageDefaults();
        for (auto& l : kbd::layouts())
            if (l.id.find('+') == std::string::npos && l.id != "custom") baseLayouts_.push_back(&l);
        std::sort(baseLayouts_.begin(), baseLayouts_.end(), [](auto* a, auto* b) { return a->name < b->name; });
        if (!fakeMode()) {
            sys::refreshNetwork();
            sys::wifiScan();
        }
        if (const char* s = getenv("VELOCITY_INSTALL_STEP"); s && fakeMode())   // screenshots of a page
            step_ = reached_ = std::clamp(atoi(s), 0, (int)SFinish);
    }
    void languageChanged() override { setTitle(tr("Install Velocity OS")); }

    void tick() override {
        if (!fakeMode()) {
            sys::pump();
            if (step_ == SInternet && now() - netAt_ > 3) {
                netAt_ = now();
                sys::refreshNetwork();
                redraw();
            }
        } else if (fakeJoin_ >= 0 && now() - fakeJoin_ > 1.2f) {
            fakeJoin_ = -1;
            fakeWifi_ = joining_;
            joining_.clear();
            redraw();
        }
        if (step_ == SInstall && now() - slideAt_ > 7) {
            slideAt_ = now();
            slide_ = (slide_ + 1) % 5;
            redraw();
        }
    }

    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    bool key(const platform::InputEvent& e) override;
    void scroll(const std::string& hit, float dy) override;

private:
    // ---- answers
    int step_ = SWelcome, reached_ = SWelcome;
    i18n::Lang lang_ = i18n::Lang::En;
    bool tryOnly_ = false;
    std::vector<const kbd::Layout*> baseLayouts_;
    std::string layout_ = "us", variant_;
    bool addUS_ = false;
    int software_ = 0;   // 0 default, 1 extended, 2 minimal
    bool drivers_ = true, codecs_ = true;
    std::vector<Disk> disks_;
    int disk_ = -1;
    bool btrfs_ = false, encrypt_ = false;
    TextEdit name_, host_, user_, pass_, pass2_, crypt_, crypt2_, kbTest_, tzSearch_, wifiPass_;
    bool hostEdited_ = false, userEdited_ = false, requirePass_ = true;
    std::string zone_;

    // ---- the page
    TextEdit* focus_ = nullptr;
    float caretT0_ = 0;
    float scrollA_ = 0, scrollB_ = 0, maxA_ = 0, maxB_ = 0;   // the two lists of a page
    std::map<std::string, Rect> rects_;                       // where things were painted (the map)
    bool confirm_ = false;
    Presence confirmShown_;

    // ---- the network
    std::string wifiSel_, joining_, fakeWifi_, wifiError_;
    float netAt_ = 0, fakeJoin_ = -1;

    // ---- the installation
    pid_t child_ = -1;
    int outFd_ = -1;
    std::string outBuf_, stepText_, error_;
    std::deque<std::string> log_;
    float progress_ = 0, slideAt_ = 0;
    int slide_ = 0;
    bool done_ = false, failed_ = false, details_ = false;
    float logScroll_ = 0;

    // ---- helpers
    std::string layoutId() const { return variant_.empty() ? layout_ : layout_ + "+" + variant_; }
    std::string keyboardList() const {
        std::string id = layoutId();
        if (!addUS_ || layout_ == "us") return id;
        return nonLatin(layout_) ? "us," + id : id + ",us";
    }
    void setLanguageDefaults() {
        if (lang_ == i18n::Lang::Th) {
            if (layout_ == "us") layout_ = "th", variant_.clear(), addUS_ = true;
        } else if (layout_ == "th" && variant_.empty()) {
            layout_ = "us", addUS_ = false;
        }
    }
    void setFocus(TextEdit* t) {
        focus_ = t;
        if (t) t->selectAll();
        caretT0_ = now();
    }
    bool online() const {
        if (fakeMode()) return true;
        for (auto& d : sys::netDevices())
            if (d.connected && d.kind != "loopback" && d.kind != "bridge") return true;
        return false;
    }
    bool hasWired() const {
        if (fakeMode()) return true;
        for (auto& d : sys::netDevices())
            if (d.connected && d.kind == "Ethernet") return true;
        return false;
    }
    std::vector<sys::WifiNet> nets() const {
        if (!fakeMode()) return sys::wifi().nets;
        std::vector<sys::WifiNet> v = {{"Home", 92, true}, {"Office 5G", 71, true}, {"Coffee Shop", 48, false},
                                       {"Neighbour", 22, true}};
        for (auto& n : v) n.active = n.ssid == fakeWifi_;
        return v;
    }
    std::string accountError() const;
    std::string cryptError() const {
        if (!encrypt_) return "";
        if (crypt_.text.empty()) return tr("Choose a passphrase.");
        if (crypt_.text.size() < 8) return tr("Use at least 8 characters.");
        if (crypt_.text != crypt2_.text) return tr("The passphrases don't match.");
        return "";
    }
    bool canContinue() const;
    void next();
    void back();
    void startInstall();
    void readOutput();
    void finished(int status);
    std::string config() const;
    void addLog(const std::string& s) {
        log_.push_back(s);
        while (log_.size() > 400) log_.pop_front();
    }
    std::vector<const kbd::Layout*> variants() const {
        std::vector<const kbd::Layout*> v;
        for (auto& l : kbd::layouts())
            if (l.id.rfind(layout_ + "+", 0) == 0) v.push_back(&l);
        std::sort(v.begin(), v.end(), [](auto* a, auto* b) { return a->name < b->name; });
        return v;
    }
    std::vector<const inst::Zone*> zoneMatches() const {
        std::vector<const inst::Zone*> out;
        std::string q = tzSearch_.text;
        std::transform(q.begin(), q.end(), q.begin(), ::tolower);
        if (q.empty()) return out;
        for (auto& z : inst::zones()) {
            std::string hay = z.city + " " + z.id + " " + kbd::countryName(z.cc);
            std::transform(hay.begin(), hay.end(), hay.begin(), ::tolower);
            if (hay.find(q) != std::string::npos) out.push_back(&z);
        }
        return out;
    }

    // ---- painting
    void text(Font f, float size, float x, float y, const std::string& s, Color c) {
        ts().draw(r(), f, size, x, y, s, c);
    }
    float para(Font f, float size, float x, float y, float w, const std::string& s, Color c, float lh = 0) {
        return inst::paragraph(r(), ts(), f, size, x, y, w, s, c, lh);
    }
    Color paneColor() const { return isDark() ? Color::rgb(30, 30, 32) : Color::white(); }
    ui::Node& node(ui::Node& root, const Rect& f, const std::string& hit = "") {
        ui::Node& n = layout().box().absolute(f.x, f.y).size(f.w, f.h);
        if (!hit.empty()) n.hit(hit);
        root.add(n);
        return n;
    }
    void button(ui::Node& root, const Rect& f, const std::string& label, const std::string& hit, bool primary,
                bool enabled,
                bool destructive = false);
    void field(ui::Node& root, const Rect& f, TextEdit& t, const std::string& hit, bool secure = false,
               const std::string& placeholder = "");
    void option(ui::Node& root, float x, float y, float w, const std::string& hit, bool on, bool isRadio,
                const std::string& title, const std::string& sub, bool enabled = true);

    void buildSidebar(ui::Node& root, const Rect& W, bool focused);
    void buildWelcome(ui::Node& root, const Rect& P);
    void buildKeyboard(ui::Node& root, const Rect& P);
    void buildInternet(ui::Node& root, const Rect& P);
    void buildSoftware(ui::Node& root, const Rect& P);
    void buildDisk(ui::Node& root, const Rect& P);
    void buildAccount(ui::Node& root, const Rect& P);
    void buildTime(ui::Node& root, const Rect& P);
    void buildReview(ui::Node& root, const Rect& P);
    void buildInstall(ui::Node& root, const Rect& P);
    void buildFinish(ui::Node& root, const Rect& P);
    void buildConfirm(ui::Node& root, const Rect& W);
    void buildLog(ui::Node& root, const Rect& f);
    void list(ui::Node& root, const Rect& f, const std::string& id, int n, float rowH, float& scroll, float& maxScroll,
              const std::function<void(int, const Rect&)>& paint);
};

// ---------------------------------------------------------------- widgets
void Installer::button(ui::Node& root, const Rect& f, const std::string& label, const std::string& hit, bool primary,
                       bool enabled, bool destructive) {
    bool hot = enabled && hover() == hit;
    ui::Node& b = node(root, f, enabled ? hit : "");
    b.onPaint([this, label, primary, enabled, hot, destructive](const Rect& r0) {
        auto& R = r();
        if (primary && enabled) {
            Color c = destructive ? kRed : kAccent;
            R.shadow(r0.offset(0, 1), r0.h / 2, 5, c.alpha(0.25f));
            R.rect(r0, r0.h / 2, hot ? Color{c.r * 1.08f, c.g * 1.08f, c.b * 1.08f, 1} : c);
        } else {
            glassControl(R, r0, r0.h / 2, hot);
        }
        Color ink = primary && enabled ? Color::white() : fg(enabled ? 0.88f : 0.35f);
        float tw = ts().measure(Medium, 13, label);
        text(Medium, 13, r0.cx() - tw / 2, r0.cy() - 8.5f, label, ink);
    });
}

void Installer::field(ui::Node& root, const Rect& f, TextEdit& t, const std::string& hit, bool secure,
                      const std::string& placeholder) {
    ui::Node& n = node(root, f, hit);
    bool active = focus_ == &t;
    float t0 = caretT0_;
    TextEdit* te = &t;
    n.onPaint([this, te, active, t0, secure, placeholder](const Rect& r0) {
        drawTextField(*te, r0, 13, 0, t0, active, secure);
        if (te->text.empty() && !placeholder.empty())
            text(Regular, 13, r0.x + 7, r0.cy() - 8.5f, ts().ellipsize(Regular, 13, placeholder, r0.w - 14), fg(0.32f));
    });
    if (active) animate();
}

void Installer::option(ui::Node& root, float x, float y, float w, const std::string& hit, bool on, bool isRadio,
                       const std::string& title, const std::string& sub, bool enabled) {
    float subH = sub.empty() ? 0 : inst::wrap(ts(), Regular, 11.5f, sub, w - 30).size() * 15.f + 2;
    ui::Node& n = node(root, {x, y, w, 20 + subH}, enabled ? hit : "");
    n.onPaint([this, on, isRadio, title, sub, enabled, w](const Rect& r0) {
        Rect b{r0.x, r0.y + 2, 16, 16};
        if (isRadio) inst::radio(r(), b, on, enabled);
        else inst::checkbox(r(), b, on, enabled);
        text(Regular, 13, r0.x + 26, r0.y + 1.5f, title, fg(enabled ? 0.9f : 0.4f));
        if (!sub.empty()) para(Regular, 11.5f, r0.x + 26, r0.y + 21, w - 30, sub, fg(enabled ? 0.55f : 0.3f), 15);
    });
}

void Installer::list(ui::Node& root, const Rect& f, const std::string& id, int n, float rowH, float& scroll,
                     float& maxScroll, const std::function<void(int, const Rect&)>& paint) {
    auto& R = r();
    maxScroll = std::max(0.f, n * rowH + 8 - f.h);
    scroll = std::clamp(scroll, 0.f, maxScroll);
    ui::Node& bg = node(root, f, id);
    bool dark = isDark();
    // the rows clip to the list as painted (painted rects are the surface's, past the window's margin)
    auto clip = std::make_shared<Rect>(f);
    bg.onPaint([&R, dark, clip](const Rect& r0) {
        *clip = r0;
        R.rect(r0, 8, dark ? Color::white(0.04f) : Color::rgb(250, 250, 250));
        R.rectBorder(r0, 8, Color::black(0), 1, fg(0.12f));
    });
    float sc = scroll, maxS = maxScroll;
    int first = std::max(0, (int)((scroll - 4) / rowH)), last = std::min(n, (int)((scroll + f.h) / rowH) + 1);
    for (int i = first; i < last; i++) {
        Rect row{f.x + 4, f.y + 4 + i * rowH - sc, f.w - 8, rowH};
        ui::Node& rn = node(root, row, id + ":" + std::to_string(i));
        rn.onPaint([&R, clip, i, paint](const Rect& r0) {
            R.pushClip(clip->inset(1));
            paint(i, r0);
            R.popClip();
        });
    }
    if (maxS > 0) {   // the scroller
        ui::Node& sb = node(root, f);
        sb.onPaint([&R, sc, maxS](const Rect& r0) {
            float h = std::max(24.f, r0.h * r0.h / (r0.h + maxS));
            float y = r0.y + 3 + (r0.h - 6 - h) * (sc / maxS);
            R.rect({r0.right() - 7, y, 4, h}, 2, fg(0.25f));
        });
    }
}

// ---------------------------------------------------------------- the window
void Installer::build(ui::Node& root, bool focused) {
    auto& R = r();
    const Rect W = window();
    const bool see = seeThrough();
    root.onPaint([&R, see](const Rect& f) {
        Color bg = isDark() ? Color::rgb(36, 36, 38) : Color::rgb(236, 236, 238);
        if (see) {
            R.erase(f, kWinR);
            R.rect(f, kWinR, bg.alpha(0.9f));
        } else {
            R.rect(f, kWinR, bg);
        }
    });
    // the title bar
    ui::Node& bar = node(root, {0, 0, W.w, kTop}, "title");
    std::string title = tr("Install Velocity OS");
    bar.onPaint([this, title, focused](const Rect& f) {
        float x = titleX();
        text(Semibold, 13, f.x + x, f.y + 14, ts().ellipsize(Semibold, 13, title, f.w - x - 16), fg(focused ? 0.85f : 0.45f));
    });

    buildSidebar(root, W, focused);

    // the step's title over the pane, the pane
    const float px = kSideW, pw = W.w - kSideW - kPad;
    std::string heading = tr(kStepTitles[step_]);
    if (step_ == SFinish && failed_) heading = tr("The installation failed");
    ui::Node& head = node(root, {px, kTop + 2, pw, 28});
    head.onPaint([this, heading](const Rect& f) { text(Bold, 17, f.x + 2, f.y + 2, heading, fg(0.92f)); });
    const Rect P{px, kTop + 38, pw, W.h - kTop - 38 - 62};
    ui::Node& pane = node(root, P);
    pane.onPaint([this, &R](const Rect& f) {
        R.shadow(f.offset(0, 1), 10, 4, Color::black(isDark() ? 0.25f : 0.06f));
        R.rect(f, 10, paneColor());
        R.rectBorder(f, 10, Color::black(0), 1, fg(0.10f));
    });
    // controls refract the pane and the window, as drawn so far
    ui::Node& cap = node(root, {0, 0, 1, 1});
    cap.onPaint([&R](const Rect&) { R.captureBackdrop(); });
    const Rect C = P.inset(kPad);
    switch (step_) {
    case SWelcome: buildWelcome(root, C); break;
    case SKeyboard: buildKeyboard(root, C); break;
    case SInternet: buildInternet(root, C); break;
    case SSoftware: buildSoftware(root, C); break;
    case SDisk: buildDisk(root, C); break;
    case SAccount: buildAccount(root, C); break;
    case STime: buildTime(root, C); break;
    case SReview: buildReview(root, C); break;
    case SInstall: buildInstall(root, C); break;
    case SFinish: buildFinish(root, C); break;
    }

    // the buttons under the pane
    const float by = P.bottom() + 16, bh = 30;
    auto bwidth = [this](const std::string& s) { return std::max(96.f, ts().measure(Medium, 13, s) + 36); };
    if (step_ < SInstall) {
        std::string next = step_ == SReview ? tr("Install") : step_ == SWelcome && tryOnly_ ? tr("Close")
            : tr("Continue");
        float w1 = bwidth(next);
        button(root, {W.w - kPad - w1, by, w1, bh}, next, "next", true, canContinue());
        if (step_ > SWelcome) {
            std::string b = tr("Go Back");
            float w2 = bwidth(b);
            button(root, {W.w - kPad - w1 - 10 - w2, by, w2, bh}, b, "back", false, true);
        }
    } else if (step_ == SInstall) {
        std::string d = details_ ? tr("Hide Details") : tr("Show Details");
        float w = bwidth(d);
        button(root, {W.w - kPad - w, by, w, bh}, d, "details", false, true);
    } else {   // finished
        std::string a = failed_ ? tr("Quit") : tr("Restart");
        std::string b = failed_ ? tr("Go Back") : tr("Continue Testing");
        float w1 = bwidth(a), w2 = bwidth(b);
        button(root, {W.w - kPad - w1, by, w1, bh}, a, failed_ ? "quit" : "restart", true, true);
        button(root, {W.w - kPad - w1 - 10 - w2, by, w2, bh}, b, failed_ ? "retry" : "quit", false, true);
        std::string d = details_ ? tr("Hide Details") : tr("Show Details");
        float w3 = bwidth(d);
        button(root, {P.x, by, w3, bh}, d, "details", false, true);
    }
    if ((confirmShown_ = presence("confirm", confirm_, 0.96f)).visible) buildConfirm(root, W);
}

void Installer::buildSidebar(ui::Node& root, const Rect& W, bool focused) {
    // the installer's picture, faint, under the steps: inside the sidebar, cut off by the window's bottom
    // edge (clipped there, clear of the rounded corner, which a rectangular clip can't follow)
    ui::Node& frame = node(root, {0, 0, W.w, W.h});
    frame.clip();
    const float ms = 172;
    ui::Node& mark = node(frame, {(kSideW - ms) / 2, W.h - ms + 42, ms, ms});
    mark.fade(isDark() ? 0.10f : 0.14f);
    mark.onPaint([this](const Rect& f) { icons().appIcon(r(), f, desc().procIcon, desc().iconFile); });
    float y = kTop + 46;
    for (int i = 0; i < SCount; i++) {
        bool cur = i == step_, done = i < step_;
        bool go = i <= reached_ && i != step_ && step_ < SInstall && i < SInstall;
        std::string hid = go ? "step:" + std::to_string(i) : "";
        std::string label = tr(kStepNames[i]);
        bool hot = go && hover() == hid;
        ui::Node& n = node(root, {22, y, kSideW - 34, 26}, hid);
        n.onPaint([this, cur, done, label, hot, focused](const Rect& f) {
            auto& R = r();
            Rect dot{f.x + 2, f.cy() - 4.5f, 9, 9};
            if (cur) R.rect(dot, 4.5f, focused ? kAccent : fg(0.45f));
            else if (done) R.rect(dot, 4.5f, fg(0.40f));
            else R.rectBorder(dot, 4.5f, Color::black(0), 1.2f, fg(0.28f));
            Color ink = cur ? fg(0.92f) : done ? fg(hot ? 0.85f : 0.62f) : fg(0.40f);
            text(cur ? Semibold : Regular, 13, f.x + 22, f.cy() - 8.5f, label, ink);
        });
        y += 28;
    }
}

// ---------------------------------------------------------------- 1 welcome: language, install or try
void Installer::buildWelcome(ui::Node& root, const Rect& C) {
    float y = C.y;
    ui::Node& intro = node(root, {C.x, y, C.w, 40});
    std::string s =
        tr("Choose your language, then install Velocity OS on this computer or keep trying it from this disk.");
    intro.onPaint([this, s](const Rect& f) { para(Regular, 13, f.x, f.y, f.w, s, fg(0.75f)); });
    y += 48;
    // the languages
    // each by its own name, in two columns
    static const char* const english[i18n::kLangCount] = {"", "Thai", "Vietnamese", "Chinese, Simplified",
                                                          "Japanese"};
    const float lw = (C.w - 14) / 2;
    for (int i = 0; i < i18n::kLangCount; i++) {
        Rect f{C.x + (i % 2) * (lw + 14), y + (i / 2) * 34, lw, 30};
        bool on = (int)lang_ == i;
        std::string hid = std::string("lang:") + i18n::code((i18n::Lang)i);
        bool hot = hover() == hid;
        std::string nm = i18n::nativeName((i18n::Lang)i);
        if (*english[i]) nm += std::string(" (") + english[i] + ")";
        ui::Node& n = node(root, f, hid);
        n.onPaint([this, on, hot, nm](const Rect& r0) {
            if (on) r().rect(r0, 7, kAccent.alpha(isDark() ? 0.28f : 0.14f));
            else if (hot) r().rect(r0, 7, fg(0.05f));
            inst::radio(r(), {r0.x + 10, r0.cy() - 8, 16, 16}, on);
            text(on ? Medium : Regular, 13.5f, r0.x + 36, r0.cy() - 9, nm, fg(0.9f));
        });
    }
    y += ((i18n::kLangCount + 1) / 2) * 34 + 16;
    // install or try
    const float cw = (C.w - 14) / 2;
    struct Card { const char* hit; const char* sym; std::string title, sub; bool on, enabled; };
    Card cards[2] = {{"mode:install", "internaldrive.fill", tr("Install Velocity OS"),
                      tr("Put Velocity OS on this computer's disk. You choose which disk next."), !tryOnly_,
                          canInstall()},
                     {"mode:try", "play.fill", tr("Try Velocity OS"),
                      tr("Keep using it from this disk. Nothing on the computer changes."), tryOnly_, true}};
    // as tall as the longer description needs (Thai wraps to more lines, and its marks hang below)
    size_t subLines = 1;
    for (auto& c : cards) subLines = std::max(subLines, inst::wrap(ts(), Regular, 11.5f, c.sub, cw - 32).size());
    const float ch = std::max(132.f, 84 + subLines * 15.f + 20);
    for (int i = 0; i < 2; i++) {
        Card c = cards[i];
        bool hot = c.enabled && hover() == c.hit;
        ui::Node& n = node(root, {C.x + i * (cw + 14), y, cw, ch}, c.enabled ? c.hit : "");
        n.onPaint([this, c, hot](const Rect& f) {
            auto& R = r();
            float a = c.enabled ? 1 : 0.4f;
            R.rect(f, 12, c.on ? kAccent.alpha(isDark() ? 0.22f : 0.10f) : fg(hot ? 0.07f : 0.04f));
            R.rectBorder(f, 12, Color::black(0), c.on ? 2.f : 1.f, c.on ? kAccent : fg(0.12f));
            Rect ic{f.x + 16, f.y + 16, 34, 34};
            R.rect(ic, 9, (c.on ? kAccent : Color::rgb(142, 142, 147)).alpha(a));
            symbol(ic.inset(8), c.sym, Color::white(a), 0);
            text(Semibold, 14, f.x + 16, f.y + 62, c.title, fg(0.92f * a));
            para(Regular, 11.5f, f.x + 16, f.y + 84, f.w - 32, c.sub, fg(0.6f * a), 15);
        });
    }
    y += ch + 14;
    if (!canInstall()) {
        std::string w = !firmwareOk()
                            ? tr("This computer started in BIOS (legacy) mode. Velocity OS installs only on computers "
                                 "that start with UEFI: turn on UEFI in the firmware settings, then start from this disk again.")
                            : tr("Installing needs the Velocity OS live medium (the USB stick or DVD it starts from).");
        ui::Node& n = node(root, {C.x, y, C.w, 34});
        n.onPaint([this, w](const Rect& f) { para(Regular, 12, f.x, f.y, f.w, w, kOrange); });
    }
}

// ---------------------------------------------------------------- 2 keyboard
void Installer::buildKeyboard(ui::Node& root, const Rect& C) {
    auto& R = r();
    ui::Node& intro = node(root, {C.x, C.y, C.w, 20});
    std::string s = tr("Choose the layout of your keyboard.");
    intro.onPaint([this, s](const Rect& f) { text(Regular, 13, f.x, f.y, s, fg(0.75f)); });
    const float lh = C.h - 132, lw = (C.w - 12) * 0.56f;
    Rect A{C.x, C.y + 28, lw, lh}, B{C.x + lw + 12, C.y + 28, C.w - lw - 12, lh};
    int nA = (int)baseLayouts_.size();
    list(root, A, "kl", nA, 26, scrollA_, maxA_, [this, &R](int i, const Rect& f) {
        bool on = baseLayouts_[i]->id == layout_;
        if (on) R.rect(f, 6, kAccent);
        else if (hover() == "kl:" + std::to_string(i)) R.rect(f, 6, fg(0.05f));
        text(Regular, 13, f.x + 10, f.cy() - 8.5f, ts().ellipsize(Regular, 13, baseLayouts_[i]->name, f.w - 20),
             on ? Color::white() : fg(0.88f));
    });
    auto vars = variants();
    std::string base = kbd::layoutName(layout_);
    list(root, B, "kv", (int)vars.size() + 1, 26, scrollB_, maxB_, [this, &R, vars, base](int i, const Rect& f) {
        bool on = i == 0 ? variant_.empty() : vars[i - 1]->id == layout_ + "+" + variant_;
        if (on) R.rect(f, 6, kAccent);
        else if (hover() == "kv:" + std::to_string(i)) R.rect(f, 6, fg(0.05f));
        std::string nm = i == 0 ? base : vars[i - 1]->name;
        text(Regular, 13, f.x + 10, f.cy() - 8.5f, ts().ellipsize(Regular, 13, nm, f.w - 20),
             on ? Color::white() : fg(0.88f));
    });
    float y = A.bottom() + 14;
    bool show = layout_ != "us";
    if (show)
        option(root, C.x, y, C.w, "addus", addUS_, false, tr("Also add English (US)"),
               nonLatin(layout_) ? tr("For typing passwords and commands. Switch layouts with Super+Space.")
                                 : tr("Switch layouts with Super+Space."));
    y += 50;
    field(root, {C.x, y, C.w, 28}, kbTest_, "f:kbtest", false, tr("Type here to test your keyboard"));
}

// ---------------------------------------------------------------- 3 internet
void Installer::buildInternet(ui::Node& root, const Rect& C) {
    auto& R = r();
    float y = C.y;
    std::string s = tr("Velocity OS downloads its software while it installs, so the computer needs to be online.");
    ui::Node& intro = node(root, {C.x, y, C.w, 36});
    intro.onPaint([this, s](const Rect& f) { para(Regular, 13, f.x, f.y, f.w, s, fg(0.75f)); });
    y += 46;
    bool on = online(), wired = hasWired();
    std::string st = on ? (wired ? tr("Connected with a cable")
                           : trf("Connected to “%1”", fakeMode() ? fakeWifi_ : sys::wifi().current))
                        : tr("Not connected");
    ui::Node& status = node(root, {C.x, y, C.w, 44});
    status.onPaint([this, &R, on, st, wired](const Rect& f) {
        R.rect(f, 10, fg(0.04f));
        Rect ic{f.x + 10, f.cy() - 13, 26, 26};
        R.rect(ic, 13, on ? kGreen : fg(0.3f));
        symbol(ic.inset(6), wired ? "cable.connector" : on ? "wifi" : "wifi.slash", Color::white(), 0);
        text(Medium, 13, f.x + 46, f.cy() - 8.5f, st, fg(0.9f));
    });
    y += 58;
    auto ns = nets();
    if (!fakeMode() && !sys::wifi().present) {
        if (!on) {
            ui::Node& n = node(root, {C.x, y, C.w, 40});
            std::string m = tr("Connect a network cable. This computer has no Wi-Fi.");
            n.onPaint([this, m](const Rect& f) { para(Regular, 12.5f, f.x, f.y, f.w, m, fg(0.6f)); });
        }
        return;
    }
    ui::Node& hd = node(root, {C.x, y, C.w, 18});
    std::string h = tr("Wi-Fi networks");
    hd.onPaint([this, h](const Rect& f) { text(Semibold, 12, f.x, f.y, h, fg(0.55f)); });
    y += 24;
    const float rowH = 34;
    const bool askPass = !wifiSel_.empty();
    float lh = C.bottom() - y - (askPass ? 46 : 0);
    list(root, {C.x, y, C.w, lh}, "wifi", (int)ns.size(), rowH, scrollA_, maxA_, [this, &R, ns](int i, const Rect& f) {
        const auto& n = ns[i];
        bool sel = n.ssid == wifiSel_;
        if (sel) R.rect(f, 6, kAccent.alpha(isDark() ? 0.3f : 0.14f));
        else if (hover() == "wifi:" + std::to_string(i)) R.rect(f, 6, fg(0.05f));
        symbol({f.x + 10, f.cy() - 8, 16, 16}, sys::wifiSymbol(n.strength), fg(0.85f), 0);
        text(Regular, 13, f.x + 36, f.cy() - 8.5f, n.ssid, fg(0.9f));
        float rx = f.right() - 12;
        if (n.secure) {
            symbol({rx - 12, f.cy() - 6, 12, 12}, "lock.fill", fg(0.45f), 0);
            rx -= 22;
        }
        if (n.active) symbol({rx - 14, f.cy() - 7, 14, 14}, "checkmark", kAccent, 0);
        else if (n.ssid == joining_) spinner({rx - 14, f.cy() - 7, 14, 14}, fg(0.6f));
    });
    if (askPass) {
        float fy = C.bottom() - 32;
        bool secure = false;
        for (auto& n : ns)
            if (n.ssid == wifiSel_) secure = n.secure;
        float bw = std::max(80.f, ts().measure(Medium, 13, tr("Join")) + 32);
        if (secure)
            field(root, {C.x, fy, C.w - bw - 10, 28}, wifiPass_, "f:wifipass", true,
                  trf("Password for “%1”", wifiSel_));
        else {
            ui::Node& n = node(root, {C.x, fy, C.w - bw - 10, 28});
            std::string m = wifiError_.empty() ? trf("“%1” is an open network.", wifiSel_) : wifiError_;
            bool err = !wifiError_.empty();
            n.onPaint([this, m, err](const Rect& f) {
                text(Regular, 12.5f, f.x, f.cy() - 8, m, err ? kOrange : fg(0.6f));
            });
        }
        button(root, {C.right() - bw, fy - 1, bw, 30}, tr("Join"), "join", true, joining_.empty());
        if (secure && !wifiError_.empty()) {
            ui::Node& n = node(root, {C.x, fy - 20, C.w, 16});
            std::string m = wifiError_;
            n.onPaint([this, m](const Rect& f) { text(Regular, 11.5f, f.x, f.y, m, kOrange); });
        }
    }
}

// ---------------------------------------------------------------- 4 applications
void Installer::buildSoftware(ui::Node& root, const Rect& C) {
    float y = C.y;
    ui::Node& h1 = node(root, {C.x, y, C.w, 18});
    std::string a = tr("What apps would you like to install to start with?");
    h1.onPaint([this, a](const Rect& f) { text(Semibold, 13, f.x, f.y, a, fg(0.85f)); });
    y += 30;
    struct O { int v; std::string t, s; } opts[3] = {
        {0, tr("Default selection"), tr("The desktop, Firefox and Text Editor.")},
        {1, tr("Extended selection"), tr("Also LibreOffice, GIMP, VLC and Thunderbird, for working offline.")},
        {2, tr("Minimal installation"),
         debianEdition() ? tr("Only the desktop and its own apps. Add more later with apt.")
                                                        : tr("Only the desktop and its own apps. Add more later with pacman.")}};
    for (auto& o : opts) {
        option(root, C.x, y, C.w, "sw:" + std::to_string(o.v), software_ == o.v, true, o.t, o.s);
        y += 50;
    }
    y += 14;
    ui::Node& sep = node(root, {C.x, y, C.w, 1});
    sep.onPaint([this](const Rect& f) { r().rect(f, 0, fg(0.1f)); });
    y += 18;
    ui::Node& h2 = node(root, {C.x, y, C.w, 18});
    std::string b = tr("Optimize your computer");
    h2.onPaint([this, b](const Rect& f) { text(Semibold, 13, f.x, f.y, b, fg(0.85f)); });
    y += 30;
    option(root, C.x, y, C.w, "drivers", drivers_, false,
           tr("Install third-party software for graphics and Wi-Fi hardware"),
           tr("NVIDIA graphics and Broadcom Wi-Fi drivers, if the computer has them. They are not open source."));
    y += 52;
    option(root, C.x, y, C.w, "codecs", codecs_, false, tr("Download and install support for additional media formats"),
           tr("GStreamer and FFmpeg, for more kinds of video and music."));
}

// ---------------------------------------------------------------- 5 disk
void Installer::buildDisk(ui::Node& root, const Rect& C) {
    auto& R = r();
    float y = C.y;
    option(root, C.x, y, C.w, "", true, true, tr("Erase disk and install Velocity OS"),
           tr("Everything on the disk you choose is deleted: programs, documents, photos, music and other systems."));
    y += 56;
    const float rowH = 50;
    float lh = std::min((float)disks_.size() * rowH + 8, C.h - 196);
    list(root, {C.x, y, C.w, lh}, "disk", (int)disks_.size(), rowH, scrollA_, maxA_, [this, &R](int i, const Rect& f) {
        const Disk& d = disks_[i];
        bool sel = i == disk_, en = d.usable();
        float a = en ? 1 : 0.45f;
        if (sel) R.rect(f, 7, kAccent);
        else if (en && hover() == "disk:" + std::to_string(i)) R.rect(f, 7, fg(0.05f));
        Color ink = sel ? Color::white() : fg(0.9f * a), sub = sel ? Color::white(0.8f) : fg(0.55f * a);
        symbol({f.x + 10, f.cy() - 13, 26, 26}, d.removable || d.tran == "usb" ? "externaldrive" : "internaldrive", ink,
               0);
        std::string t = d.model + " — " + sizeStr(d.size);
        text(Medium, 13, f.x + 46, f.y + 8, ts().ellipsize(Medium, 13, t, f.w - 56), ink);
        std::string s;
        if (d.live) s = tr("Velocity OS is running from this disk");
        else if (d.tooSmall()) s = tr("Too small: Velocity OS needs at least 24 GB");
        else {
            std::string tr0 = d.tran == "nvme" ? "NVMe" : d.tran == "usb" ? "USB" : d.tran == "sata" ? "SATA" : d.tran;
            s = "/dev/" + d.name + (tr0.empty() ? "" : " · " + tr0) + " · ";
            if (d.parts.empty()) s += tr("Empty");
            else {
                std::string ps;
                for (auto& p : d.parts) ps += (ps.empty() ? "" : ", ") + p;
                s += ps;
            }
        }
        text(Regular, 11.5f, f.x + 46, f.y + 27, ts().ellipsize(Regular, 11.5f, s, f.w - 56), sub);
    });
    y += lh + 18;
    // the advanced part
    ui::Node& fsl = node(root, {C.x, y, 120, 26});
    std::string fl = tr("File system:");
    fsl.onPaint([this, fl](const Rect& f) { text(Regular, 13, f.x, f.cy() - 8.5f, fl, fg(0.8f)); });
    float sx = C.x + std::max(110.f, ts().measure(Regular, 13, fl) + 14);
    {   // a segmented control: ext4 | Btrfs
        Rect seg{sx, y, 200, 26};
        ui::Node& sn = node(root, seg);
        sn.onPaint([&R](const Rect& f) { glassControl(R, f, 13, false); });
        for (int i = 0; i < 2; i++) {
            Rect half{seg.x + 2 + i * 98, seg.y + 2, 98, 22};
            bool on = (i == 1) == btrfs_;
            std::string lbl = i == 0 ? "ext4" : "Btrfs";
            ui::Node& hn = node(root, half, i == 0 ? "fs:ext4" : "fs:btrfs");
            hn.onPaint([this, &R, on, lbl](const Rect& f) {
                if (on) R.rect(f, 11, isDark() ? Color::white(0.22f) : Color::white());
                float tw = ts().measure(Medium, 12.5f, lbl);
                text(Medium, 12.5f, f.cx() - tw / 2, f.cy() - 8, lbl, fg(on ? 0.92f : 0.6f));
            });
        }
        std::string note = btrfs_ ? tr("Snapshots and compression") : tr("The usual choice");
        ui::Node& nn = node(root, {seg.right() + 12, y, C.right() - seg.right() - 12, 26});
        nn.onPaint([this, note](const Rect& f) { text(Regular, 11.5f, f.x, f.cy() - 7.5f, note, fg(0.5f)); });
    }
    y += 38;
    bool can = uefi();
    option(root, C.x, y, C.w, "encrypt", encrypt_ && can, false, tr("Encrypt the disk"),
           can ? tr("A passphrase is asked for every time the computer starts.")
               : tr("Needs a computer that starts with UEFI."),
           can);
    y += 46;
    if (encrypt_ && can) {
        float fw = (C.w - 10) / 2;
        field(root, {C.x + 26, y, fw - 26, 26}, crypt_, "f:crypt", true, tr("Passphrase"));
        field(root, {C.x + fw + 10, y, fw, 26}, crypt2_, "f:crypt2", true, tr("Confirm passphrase"));
        std::string err = (crypt_.text.empty() && crypt2_.text.empty())
            ? tr("If you forget it, everything on the disk is lost.")
                                                                          : cryptError();
        bool warn = !cryptError().empty() && !(crypt_.text.empty() && crypt2_.text.empty());
        ui::Node& en = node(root, {C.x + 26, y + 32, C.w - 26, 16});
        en.onPaint([this, err, warn](const Rect& f) {
            text(Regular, 11.5f, f.x, f.y, err, warn ? kOrange : fg(0.5f));
        });
    }
}

// ---------------------------------------------------------------- 6 account
std::string Installer::accountError() const {
    if (name_.text.empty()) return tr("Enter your name.");
    if (name_.text.find(':') != std::string::npos) return tr("The name can't have a colon.");
    if (!validHost(host_.text)) return tr("The computer's name can have letters, digits and hyphens.");
    if (!validLogin(user_.text))
        return tr("The username starts with a letter and has lowercase letters, digits, - and _.");
    if (pass_.text.empty()) return tr("Choose a password.");
    if (pass_.text != pass2_.text) return tr("The passwords don't match.");
    return "";
}

void Installer::buildAccount(ui::Node& root, const Rect& C) {
    float y = C.y;
    const float lw = std::min(180.f, C.w * 0.36f), fx = C.x + lw, fw = C.w - lw;
    struct Row { std::string label; TextEdit* t; const char* hit; bool secure; std::string hint; };
    Row rows[] = {{tr("Your name"), &name_, "f:name", false, ""},
                  {tr("Computer's name"), &host_, "f:host", false,
                   tr("The name it uses when it talks to other computers.")},
                  {tr("Username"), &user_, "f:user", false, ""},
                  {tr("Password"), &pass_, "f:pass", true, ""},
                  {tr("Confirm password"), &pass2_, "f:pass2", true, ""}};
    for (auto& rw : rows) {
        ui::Node& l = node(root, {C.x, y, lw - 12, 28});
        std::string lb = rw.label;
        l.onPaint([this, lb](const Rect& f) {
            float tw = ts().measure(Regular, 13, lb);
            text(Regular, 13, f.right() - tw, f.cy() - 8.5f, lb, fg(0.8f));
        });
        field(root, {fx, y, fw, 28}, *rw.t, rw.hit, rw.secure);
        y += 36;
        if (!rw.hint.empty()) {
            ui::Node& h = node(root, {fx, y - 4, fw, 16});
            std::string hs = rw.hint;
            h.onPaint([this, hs](const Rect& f) { text(Regular, 11, f.x + 2, f.y, hs, fg(0.5f)); });
            y += 16;
        }
        if (rw.t == &pass_ && !pass_.text.empty()) {   // how strong
            size_t n = pass_.text.size();
            int k = 0;
            bool lo = false, up = false, dg = false, ot = false;
            for (char c : pass_.text)
                (islower((unsigned char)c) ? lo : isupper((unsigned char)c) ? up : isdigit((unsigned char)c) ? dg : ot) =
                true;
            k = (n >= 8) + (n >= 12) + (lo + up + dg + ot >= 3);
            std::string sl = k == 0 ? tr("Weak password") : k == 1 ? tr("Fair password") : k == 2 ? tr("Good password")
                : tr("Strong password");
            Color sc = k == 0 ? kRed : k == 1 ? kOrange : kGreen;
            ui::Node& h = node(root, {fx, y - 4, fw, 16});
            h.onPaint([this, sl, sc, k](const Rect& f) {
                for (int i = 0; i < 3; i++)
                    r().rect({f.x + 2 + i * 34.f, f.y + 5, 30, 4}, 2,
                             i <= k - (k == 3 ? 1 : 0) && k > 0 ? sc : fg(0.12f));
                text(Regular, 11, f.x + 110, f.y, sl, sc);
            });
            y += 16;
        }
    }
    y += 8;
    option(root, fx, y, fw, "require", requirePass_, false, tr("Require my password to log in"),
           requirePass_ ? "" : tr("Velocity OS logs you in by itself when the computer starts."));
    y += requirePass_ ? 34 : 50;
    std::string err = accountError();
    bool show = !err.empty() && (!name_.text.empty() || !pass_.text.empty());
    if (show) {
        ui::Node& e = node(root, {fx, y, fw, 32});
        e.onPaint([this, err](const Rect& f) { para(Regular, 12, f.x, f.y, f.w, err, kOrange, 16); });
    }
}

// ---------------------------------------------------------------- 7 time zone
void Installer::buildTime(ui::Node& root, const Rect& C) {
    auto& R = r();
    float mw = C.w, mh = std::round(mw * 138 / 360);
    if (mh > C.h - 110) mh = C.h - 110, mw = mh * 360 / 138;
    Rect M{C.cx() - mw / 2, C.y, mw, mh};
    ui::Node& map = node(root, M, "map");
    std::string sel = zone_;
    bool dark = isDark();
    map.onPaint([this, &R, sel, dark](const Rect& f) {
        rects_["map"] = f;
        R.rect(f.inset(-6), 10, dark ? Color::white(0.03f) : Color::rgb(244, 246, 250));
        inst::zoneMap(R, f, sel, now(), fg(dark ? 0.30f : 0.24f));
    });
    animate();   // the pulse
    float y = M.bottom() + 18;
    const inst::Zone* z = inst::findZone(zone_);
    std::string city = z ? z->city : zone_, country = z ? kbd::countryName(z->cc) : "", clock = inst::timeIn(zone_);
    ui::Node& info = node(root, {C.x, y, C.w * 0.5f, 44});
    info.onPaint([this, city, country, clock](const Rect& f) {
        text(Semibold, 15, f.x, f.y, city, fg(0.92f));
        text(Regular, 12, f.x, f.y + 22, (country.empty() ? "" : country + " · ") + clock, fg(0.55f));
    });
    Rect sf{C.x + C.w * 0.5f, y + 6, C.w * 0.5f, 28};
    field(root, sf, tzSearch_, "f:tz", false, tr("Search for a city or region"));
    auto ms = zoneMatches();
    if (!ms.empty() && focus_ == &tzSearch_) {   // the matches, over the map
        float rowH = 26, lh = std::min(6.f, (float)ms.size()) * rowH + 8;
        Rect L{sf.x, sf.y - lh - 4, sf.w, lh};
        ui::Node& bg = node(root, L);
        bg.onPaint([&R](const Rect& f) { popoverGlass(R, f, 10); });
        list(root, L, "tzm", (int)ms.size(), rowH, scrollB_, maxB_, [this, &R, ms](int i, const Rect& f) {
            if (hover() == "tzm:" + std::to_string(i)) R.rect(f, 6, kAccent);
            bool hot = hover() == "tzm:" + std::to_string(i);
            std::string c = kbd::countryName(ms[i]->cc);
            text(Regular, 13, f.x + 10, f.cy() - 8.5f, ms[i]->city, hot ? Color::white() : fg(0.9f));
            float tw = ts().measure(Regular, 11.5f, c);
            text(Regular, 11.5f, f.right() - 10 - tw, f.cy() - 7.5f, c, hot ? Color::white(0.8f) : fg(0.5f));
        });
    }
}

// ---------------------------------------------------------------- 8 review
void Installer::buildReview(ui::Node& root, const Rect& C) {
    std::vector<std::pair<std::string, std::string>> rows;
    rows.push_back({tr("Language"), i18n::nativeName(lang_)});
    std::string kb;
    std::istringstream ks(keyboardList());
    for (std::string id; std::getline(ks, id, ',');) kb += (kb.empty() ? "" : ", ") + kbd::layoutName(id);
    rows.push_back({tr("Keyboard"), kb});
    std::string sw = software_ == 0 ? tr("Default selection") : software_ == 1 ? tr("Extended selection")
        : tr("Minimal installation");
    if (drivers_) sw += ", " + tr("third-party drivers");
    if (codecs_) sw += ", " + tr("media formats");
    rows.push_back({tr("Applications"), sw});
    const Disk* d = disk_ >= 0 ? &disks_[disk_] : nullptr;
    rows.push_back({tr("Disk"), d ? d->model + " (" + sizeStr(d->size) + ", /dev/" + d->name + ")" : "—"});
    rows.push_back({tr("Storage"), std::string(btrfs_ ? "Btrfs" : "ext4") +
                    (encrypt_ && uefi() ? " · " + tr("encrypted") : "") +
                                       " · " + (uefi() ? (debianEdition() ? "UEFI, GRUB" : "UEFI, systemd-boot")
                                                : "BIOS, GRUB")});
    rows.push_back({tr("Account"), name_.text + " (" + user_.text + ")"});
    rows.push_back({tr("Computer's name"), host_.text});
    const inst::Zone* z = inst::findZone(zone_);
    rows.push_back({tr("Time zone"), z ? z->city + ", " + kbd::countryName(z->cc) : zone_});
    rows.push_back({tr("Login"), requirePass_ ? tr("With a password") : tr("Automatic")});
    const float lw = std::min(170.f, C.w * 0.34f);
    float y = C.y;
    for (auto& [k, v] : rows) {
        ui::Node& n = node(root, {C.x, y, C.w, 26});
        std::string kk = k, vv = v;
        n.onPaint([this, kk, vv, lw](const Rect& f) {
            float tw = ts().measure(Regular, 13, kk);
            text(Regular, 13, f.x + lw - 12 - tw, f.y + 4, kk, fg(0.55f));
            text(Regular, 13, f.x + lw, f.y + 4, ts().ellipsize(Regular, 13, vv, f.w - lw), fg(0.9f));
            r().rect({f.x, f.bottom() - 0.5f, f.w, 0.5f}, 0, fg(0.07f));
        });
        y += 28;
    }
    y += 14;
    if (d) {
        std::string w = trf("Everything on “%1” will be erased.", d->model);
        ui::Node& n = node(root, {C.x, y, C.w, 40});
        n.onPaint([this, w](const Rect& f) {
            symbol({f.x, f.y, 18, 18}, "exclamationmark.triangle.fill", kOrange, 0);
            para(Medium, 13, f.x + 26, f.y + 1, f.w - 26, w, fg(0.9f));
        });
    }
}

// ---------------------------------------------------------------- 9 installing
void Installer::buildInstall(ui::Node& root, const Rect& C) {
    auto& R = r();
    if (details_) {
        buildLog(root, {C.x, C.y, C.w, C.h - 64});
    } else {
        struct Slide { const char* sym; const char* title; const char* body; };
        static const Slide slides[5] = {
            {"dock.rectangle", N_("Everything in the Dock"),
             N_("Your apps, folders and downloads are a click away. Drag them to put them in order.")},
            {"window", N_("Glass"), N_("Windows, menus and controls show what is behind them, softly.")},
            {"folder.fill", N_("Files"),
             N_("Your disks, network drives and phones in one place. Press Space to look at a file.")},
            {"magnifyingglass", N_("Spotlight"), N_("Press Super+Space to find apps, files and settings.")},
            {"gearshape.fill", N_("System Settings"),
             N_("Wi-Fi, displays, keyboards, accounts and more, in one place.")}};
        const Slide& s = slides[slide_];
        std::string t = tr(s.title), b = tr(s.body), sym = s.sym;
        auto sh = presence("slide" + std::to_string(slide_), true);
        ui::Node& n = node(root, {C.x, C.y, C.w, C.h - 70});
        n.fade(sh.alpha);
        n.onPaint([this, &R, t, b, sym](const Rect& f) {
            Rect ic{f.cx() - 44, f.y + 30, 88, 88};
            R.shadow(ic.offset(0, 4), 22, 14, kAccent.alpha(0.25f));
            R.rect(ic, 22, kAccent);
            symbol(ic.inset(22), sym, Color::white(), 0);
            float tw = ts().measure(Bold, 20, t);
            text(Bold, 20, f.cx() - tw / 2, ic.bottom() + 24, t, fg(0.92f));
            auto lines = inst::wrap(ts(), Regular, 13.5f, b, std::min(420.f, f.w));
            for (size_t i = 0; i < lines.size(); i++) {
                float lw = ts().measure(Regular, 13.5f, lines[i]);
                text(Regular, 13.5f, f.cx() - lw / 2, ic.bottom() + 60 + i * 20, lines[i], fg(0.62f));
            }
        });
        for (int i = 0; i < 5; i++) {
            ui::Node& d = node(root, {C.cx() - 40 + i * 16.f, C.bottom() - 84, 8, 8});
            bool on = i == slide_;
            d.onPaint([&R, on](const Rect& f) { R.rect(f, 4, fg(on ? 0.6f : 0.18f)); });
        }
    }
    // the bar and what it does
    float pr = progress_;
    std::string st = stepText_.empty() ? tr("Starting…") : stepText_;
    ui::Node& p = node(root, {C.x, C.bottom() - 52, C.w, 52});
    p.onPaint([this, &R, pr, st](const Rect& f) {
        text(Regular, 12.5f, f.x, f.y, st, fg(0.75f));
        std::string pc = std::to_string((int)std::round(pr)) + "%";
        float tw = ts().measure(Regular, 12, pc);
        text(Regular, 12, f.right() - tw, f.y, pc, fg(0.5f));
        Rect bar{f.x, f.y + 26, f.w, 8};
        R.rect(bar, 4, fg(0.10f));
        R.rect({bar.x, bar.y, std::max(8.f, bar.w * pr / 100), bar.h}, 4, kAccent);
    });
}

void Installer::buildLog(ui::Node& root, const Rect& f) {
    auto& R = r();
    const float lh = 15;
    float total = log_.size() * lh + 12;
    float maxS = std::max(0.f, total - f.h);
    logScroll_ = std::clamp(logScroll_, 0.f, maxS);
    float sc = maxS - logScroll_;   // logScroll_ counts up from the bottom (it follows the end)
    std::vector<std::string> lines(log_.begin(), log_.end());
    ui::Node& n = node(root, f, "log");
    n.onPaint([this, &R, lines, sc, lh](const Rect& r0) {
        R.rect(r0, 8, isDark() ? Color::rgb(20, 20, 22) : Color::rgb(248, 248, 248));
        R.rectBorder(r0, 8, Color::black(0), 1, fg(0.12f));
        R.pushClip(r0.inset(2));
        int first = std::max(0, (int)(sc / lh) - 1);
        for (int i = first; i < (int)lines.size(); i++) {
            float y = r0.y + 6 + i * lh - sc;
            if (y > r0.bottom()) break;
            text(Mono, 10.5f, r0.x + 8, y, ts().ellipsize(Mono, 10.5f, lines[i], r0.w - 16), fg(0.75f));
        }
        R.popClip();
    });
}

// ---------------------------------------------------------------- 10 done
void Installer::buildFinish(ui::Node& root, const Rect& C) {
    auto& R = r();
    if (details_) {
        buildLog(root, C);
        return;
    }
    bool ok = !failed_;
    const Disk* d = disk_ >= 0 ? &disks_[disk_] : nullptr;
    std::string t = ok ? tr("Velocity OS is ready to use") : tr("Velocity OS couldn't be installed");
    std::string b = ok
        ? trf("It is installed on “%1”. Restart the computer and take out the installation medium when it asks.",
                             d ? d->model : "")
                       : error_ + "\n\n" + tr("The disk may be partly set up; nothing else on the computer changed.");
    ui::Node& n = node(root, C);
    n.onPaint([this, &R, ok, t, b](const Rect& f) {
        Rect ic{f.cx() - 36, f.y + 40, 72, 72};
        R.rect(ic, 36, ok ? kGreen : kRed);
        symbol(ic.inset(18), ok ? "checkmark" : "xmark", Color::white(), 0);
        float tw = ts().measure(Bold, 20, t);
        text(Bold, 20, f.cx() - tw / 2, ic.bottom() + 24, t, fg(0.92f));
        auto lines = inst::wrap(ts(), Regular, 13.5f, b, std::min(440.f, f.w));
        for (size_t i = 0; i < lines.size(); i++) {
            float lw = ts().measure(Regular, 13.5f, lines[i]);
            text(Regular, 13.5f, f.cx() - lw / 2, ic.bottom() + 60 + i * 20, lines[i], fg(0.62f));
        }
    });
}

// ---------------------------------------------------------------- the last question
void Installer::buildConfirm(ui::Node& root, const Rect& W) {
    auto& L = layout();
    auto& R = r();
    const Disk* d = disk_ >= 0 ? &disks_[disk_] : nullptr;
    if (!d) return;
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("confirm:dismiss");
    App::pop(dim, confirmShown_);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.22f)); });
    const float cw = 340;
    ui::Node& card = L.box().column().w(cw).pad(22, 20).gap(8).align(YGAlignCenter).hit("confirm:card");
    card.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    ui::Node& ic = L.box().size(56, 56).margin(YGEdgeBottom, 4);
    ic.onPaint([this](const Rect& f) { icons().appIcon(r(), f, desc().procIcon, desc().iconFile); });
    card.add(ic);
    for (auto& l : inst::wrap(ts(), Bold, 13.5f, trf("Erase “%1” and install Velocity OS?", d->model), cw - 44))
        card.add(L.label(l, Bold, 13.5f, kInk).h(18));
    for (auto& l : inst::wrap(ts(), Regular, 12, tr("Everything on the disk is deleted. This can't be undone."),
                              cw - 44))
        card.add(L.label(l, Regular, 12, fg(0.75f)).h(16));
    ui::Node& btns = L.box().row().gap(8).margin(YGEdgeTop, 12).alignSelf(YGAlignStretch);
    for (int i = 0; i < 2; i++) {
        std::string hid = i == 0 ? "confirm:cancel" : "confirm:ok";
        bool def = i == 1, hot = hover() == hid;
        ui::Node& bn = L.box().h(28).grow(1).center().hit(hid);
        bn.onPaint([&R, def, hot](const Rect& f) {
            if (def) R.rect(f, f.h / 2, hot ? Color::rgb(255, 90, 80) : kRed);
            else glassControl(R, f, f.h / 2, hot);
        });
        bn.add(L.label(i == 0 ? tr("Cancel") : tr("Erase and Install"), Medium, 13, def ? Color::white() : kInk));
        btns.add(bn);
    }
    card.add(btns);
    dim.add(card);
    root.add(dim);
}

// ---------------------------------------------------------------- moving between the steps
bool Installer::canContinue() const {
    switch (step_) {
    case SWelcome: return tryOnly_ || canInstall();
    case SKeyboard: return !layout_.empty();
    case SInternet: return online();
    case SDisk: return disk_ >= 0 && disks_[disk_].usable() && (!encrypt_ || !uefi() || cryptError().empty());
    case SAccount: return accountError().empty();
    case STime: return inst::findZone(zone_) != nullptr;
    default: return true;
    }
}

void Installer::next() {
    if (!canContinue()) return;
    if (step_ == SWelcome && tryOnly_) {
        quit();
        return;
    }
    if (step_ == SReview) {
        confirm_ = true;
        redraw();
        return;
    }
    if (step_ == SKeyboard && liveMedium() && !fakeMode()) {   // the live session types with it too
        std::vector<kbd::Source> src;
        std::istringstream ks(keyboardList());
        for (std::string id; std::getline(ks, id, ',');) src.push_back({"xkb", id});
        kbd::setSources(src);
        kbd::apply();
    }
    step_++;
    reached_ = std::max(reached_, step_);
    scrollA_ = scrollB_ = 0;
    focus_ = nullptr;
    if (step_ == SAccount && name_.text.empty()) setFocus(&name_);
    if (step_ == SKeyboard)   // the chosen layout in view
        for (size_t i = 0; i < baseLayouts_.size(); i++)
            if (baseLayouts_[i]->id == layout_) scrollA_ = std::max(0.f, i * 26.f - 80);
    if (step_ == SInternet && !fakeMode()) sys::wifiScan();
    redraw();
}

void Installer::back() {
    if (step_ <= SWelcome || step_ >= SInstall) return;
    step_--;
    scrollA_ = scrollB_ = 0;
    focus_ = nullptr;
    redraw();
}

// ---------------------------------------------------------------- the installation
std::string Installer::config() const {
    auto clean = [](std::string s) {   // one line each
        for (char& c : s)
            if (c == '\n' || c == '\r') c = ' ';
        return s;
    };
    std::string c;
    c += "DISK=" + disks_[disk_].name + "\n";
    c += "HOST=" + clean(host_.text) + "\n";
    c += "FULL=" + clean(name_.text) + "\n";
    c += "USERN=" + clean(user_.text) + "\n";
    c += "PASS=" + clean(pass_.text) + "\n";
    c += std::string("AUTOLOGIN=") + (requirePass_ ? "0" : "1") + "\n";
    c += "TZONE=" + zone_ + "\n";
    c += std::string("LANGUAGE=") + i18n::code(lang_) + "\n";
    c += "KEYBOARD=" + keyboardList() + "\n";
    c += std::string("FS=") + (btrfs_ ? "btrfs" : "ext4") + "\n";
    bool enc = encrypt_ && uefi();
    c += std::string("ENCRYPT=") + (enc ? "1" : "0") + "\n";
    if (enc) c += "CRYPTPASS=" + clean(crypt_.text) + "\n";
    c += std::string("SOFTWARE=") + (software_ == 0 ? "default" : software_ == 1 ? "extended" : "minimal") + "\n";
    c += std::string("DRIVERS=") + (drivers_ ? "1" : "0") + "\n";
    c += std::string("CODECS=") + (codecs_ ? "1" : "0") + "\n";
    return c;
}

void Installer::startInstall() {
    confirm_ = false;
    step_ = SInstall;
    reached_ = SInstall;
    progress_ = 0;
    stepText_.clear();
    log_.clear();
    error_.clear();
    failed_ = done_ = false;
    slideAt_ = now();
    slide_ = 0;
    std::string be = backendPath();
    std::vector<std::string> argv;
    if (fakeMode()) argv = {"bash", be, "--machine", "--dry-run", "--config", "-"};
    else if (access("/usr/bin/sudo", X_OK) == 0) argv = {"sudo", "-n", be, "--machine", "--config", "-"};
    else argv = {"pkexec", be, "--machine", "--config", "-"};
    addLog("$ " + [&] {
        std::string s;
        for (auto& a : argv) s += (s.empty() ? "" : " ") + a;
        return s;
    }());
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC)) {
        finished(-1);
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(out[1], 2);
        if (fakeMode() && !getenv("VELOCITYOS_FAKE_UEFI")) setenv("VELOCITYOS_FAKE_UEFI", uefi() ? "1" : "0", 1);
        std::vector<char*> av;
        for (auto& a : argv) av.push_back(const_cast<char*>(a.c_str()));
        av.push_back(nullptr);
        execvp(av[0], av.data());
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    if (pid < 0) {
        close(in[1]);
        close(out[0]);
        finished(-1);
        return;
    }
    child_ = pid;
    std::string c = config();
    (void)!write(in[1], c.data(), c.size());
    std::fill(c.begin(), c.end(), 0);
    close(in[1]);
    outFd_ = out[0];
    fcntl(outFd_, F_SETFL, O_NONBLOCK);
    watchFd(outFd_, [this] { readOutput(); });
    redraw();
}

void Installer::readOutput() {
    char buf[8192];
    for (;;) {
        ssize_t n = read(outFd_, buf, sizeof buf);
        if (n > 0) {
            outBuf_.append(buf, n);
            size_t nl;
            while ((nl = outBuf_.find('\n')) != std::string::npos) {
                std::string l = outBuf_.substr(0, nl);
                outBuf_.erase(0, nl + 1);
                if (l.rfind("STEP ", 0) == 0) {
                    char* end = nullptr;
                    float p = strtof(l.c_str() + 5, &end);
                    progress_ = std::max(progress_, p);
                    std::string what = end && *end ? std::string(end + 1) : "";
                    stepText_ = tr(what);
                    addLog("==> " + what);
                } else if (l.rfind("PROGRESS ", 0) == 0) {
                    progress_ = std::max(progress_, strtof(l.c_str() + 9, nullptr));
                } else if (l.rfind("LOG ", 0) == 0) {
                    addLog(l.substr(4));
                } else if (l.rfind("ERROR ", 0) == 0) {
                    error_ = l.substr(6);
                    addLog("error: " + error_);
                } else if (l == "DONE") {
                    done_ = true;
                } else if (!l.empty()) {
                    addLog(l);   // sudo / pkexec saying something
                }
            }
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
        // the end
        unwatchFd(outFd_);
        close(outFd_);
        outFd_ = -1;
        int status = 0;
        if (child_ > 0) waitpid(child_, &status, 0);
        child_ = -1;
        finished(status);
        break;
    }
    redraw();
}

void Installer::finished(int status) {
    bool ok = status == 0 && done_;
    failed_ = !ok;
    if (failed_ && error_.empty())
        error_ = status == -1 ? tr("The installer couldn't be started.")
            : tr("The installer stopped. Show Details has what it said.");
    if (ok) progress_ = 100;
    step_ = SFinish;
    reached_ = SFinish;
    details_ = false;
    redraw();
}

// ---------------------------------------------------------------- input
void Installer::click(const std::string& hit, bool dbl) {
    if (confirm_) {
        if (hit == "confirm:ok") startInstall();
        else if (hit == "confirm:cancel" || hit == "confirm:dismiss") confirm_ = false;
        redraw();
        return;
    }
    auto idx = [&](const char* p) { return atoi(hit.c_str() + strlen(p)); };
    TextEdit* oldFocus = focus_;
    bool keepFocus = hit.rfind("f:", 0) == 0 || hit.rfind("tzm:", 0) == 0;
    if (!keepFocus) focus_ = nullptr;
    if (hit == "next") next();
    else if (hit == "back") back();
    else if (hit.rfind("step:", 0) == 0) {
        int s = idx("step:");
        if (s <= reached_ && step_ < SInstall) step_ = s, scrollA_ = scrollB_ = 0;
    } else if (i18n::Lang l; hit.rfind("lang:", 0) == 0 && i18n::parse(hit.substr(5), &l)) {
        lang_ = l;
        i18n::setLang(l);
        setLanguageDefaults();
        if (liveMedium() && !fakeMode()) {   // the live session follows
            settings().setStr("language", i18n::code(lang_));
            saveSettings();
        }
        languageChanged();
    } else if (hit == "mode:install") tryOnly_ = false;
    else if (hit == "mode:try") tryOnly_ = true;
    else if (hit.rfind("kl:", 0) == 0) {
        int i = idx("kl:");
        if (i >= 0 && i < (int)baseLayouts_.size()) {
            layout_ = baseLayouts_[i]->id;
            variant_.clear();
            addUS_ = nonLatin(layout_);
            scrollB_ = 0;
        }
    } else if (hit.rfind("kv:", 0) == 0) {
        int i = idx("kv:");
        auto v = variants();
        if (i == 0) variant_.clear();
        else if (i - 1 < (int)v.size()) variant_ = v[i - 1]->id.substr(layout_.size() + 1);
    } else if (hit == "addus") addUS_ = !addUS_;
    else if (hit.rfind("wifi:", 0) == 0) {
        auto ns = nets();
        int i = idx("wifi:");
        if (i >= 0 && i < (int)ns.size() && !ns[i].active) {
            wifiSel_ = ns[i].ssid;
            wifiPass_.clear();
            wifiError_.clear();
            if (ns[i].secure) setFocus(&wifiPass_);
        }
    } else if (hit == "join" && !wifiSel_.empty()) {
        joining_ = wifiSel_;
        wifiError_.clear();
        if (fakeMode()) fakeJoin_ = now();
        else
            sys::wifiConnect(wifiSel_, wifiPass_.text, [this](bool ok, const std::string& err) {
                if (!ok) wifiError_ = err.empty() ? tr("Couldn't join the network.") : err;
                else wifiSel_.clear();
                joining_.clear();
                sys::refreshNetwork();
                redraw();
            });
        if (fakeMode()) wifiSel_.clear();
    } else if (hit.rfind("sw:", 0) == 0) software_ = idx("sw:");
    else if (hit == "drivers") drivers_ = !drivers_;
    else if (hit == "codecs") codecs_ = !codecs_;
    else if (hit.rfind("disk:", 0) == 0) {
        int i = idx("disk:");
        if (i >= 0 && i < (int)disks_.size() && disks_[i].usable()) disk_ = i;
    } else if (hit == "fs:ext4") btrfs_ = false;
    else if (hit == "fs:btrfs") btrfs_ = true;
    else if (hit == "encrypt") {
        encrypt_ = !encrypt_;
        if (encrypt_) setFocus(&crypt_);
    } else if (hit == "require") requirePass_ = !requirePass_;
    else if (hit == "map") {
        auto it = rects_.find("map");
        if (it != rects_.end()) {
            float lat, lon;
            inst::mapLatLon(it->second, mouseX(), mouseY(), lat, lon);
            if (const inst::Zone* z = inst::nearestZone(lat, lon)) zone_ = z->id;
        }
    } else if (hit.rfind("tzm:", 0) == 0) {
        auto ms = zoneMatches();
        int i = idx("tzm:");
        if (i >= 0 && i < (int)ms.size()) {
            zone_ = ms[i]->id;
            tzSearch_.clear();
            focus_ = nullptr;
        }
    } else if (hit == "details") details_ = !details_, logScroll_ = 0;
    else if (hit == "restart") {
        if (!fakeMode()) {
            pid_t p = fork();
            if (p == 0) {
                execlp("systemctl", "systemctl", "--no-wall", "reboot", (char*)nullptr);
                _exit(127);
            }
        }
        quit();
    } else if (hit == "retry") {
        step_ = SReview;
        reached_ = SReview;
        failed_ = false;
    } else if (hit == "quit") quit();
    else if (hit.rfind("f:", 0) == 0) {
        std::string f = hit.substr(2);
        TextEdit* t = f == "name" ? &name_ : f == "host" ? &host_ : f == "user" ? &user_ : f == "pass" ? &pass_
                    : f == "pass2" ? &pass2_ : f == "crypt" ? &crypt_ : f == "crypt2" ? &crypt2_
                    : f == "kbtest" ? &kbTest_ : f == "tz" ? &tzSearch_ : f == "wifipass" ? &wifiPass_ : nullptr;
        if (t && t != oldFocus) setFocus(t);
        if (t == &tzSearch_) scrollB_ = 0;
    }
    redraw();
}

void Installer::scroll(const std::string& hit, float dy) {
    if (hit == "log" || hit.empty()) {
        if (details_) logScroll_ = std::max(0.f, logScroll_ - dy * 2.5f);
    }
    std::string base = hit.substr(0, hit.find(':'));
    if (base == "kv" || base == "tzm") scrollB_ = std::clamp(scrollB_ + dy * 2.5f, 0.f, maxB_);
    else if (base == "kl" || base == "wifi" || base == "disk") scrollA_ = std::clamp(scrollA_ + dy * 2.5f, 0.f, maxA_);
    redraw();
}

bool Installer::key(const platform::InputEvent& e) {
    if (confirm_) {
        if (e.keysym == XKB_KEY_Escape) confirm_ = false;
        else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) startInstall();
        else return false;
        redraw();
        return true;
    }
    // Tab: the next field of the page
    std::vector<TextEdit*> order;
    if (step_ == SAccount) order = {&name_, &host_, &user_, &pass_, &pass2_};
    else if (step_ == SDisk && encrypt_ && uefi()) order = {&crypt_, &crypt2_};
    else if (step_ == SKeyboard) order = {&kbTest_};
    else if (step_ == STime) order = {&tzSearch_};
    else if (step_ == SInternet && !wifiSel_.empty()) order = {&wifiPass_};
    if (e.keysym == XKB_KEY_Tab || e.keysym == XKB_KEY_ISO_Left_Tab) {
        if (order.empty()) return false;
        auto it = std::find(order.begin(), order.end(), focus_);
        int i = it == order.end() ? -1 : (int)(it - order.begin());
        bool backward = e.keysym == XKB_KEY_ISO_Left_Tab || e.shift;
        i = backward ? (i <= 0 ? (int)order.size() - 1 : i - 1) : (i + 1) % (int)order.size();
        setFocus(order[i]);
        redraw();
        return true;
    }
    if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
        if (focus_ == &wifiPass_) click("join", false);
        else if (focus_ == &tzSearch_) {
            auto ms = zoneMatches();
            if (!ms.empty()) zone_ = ms[0]->id, tzSearch_.clear(), focus_ = nullptr;
        } else if (step_ < SInstall) next();
        redraw();
        return true;
    }
    if (e.keysym == XKB_KEY_Escape && focus_) {
        if (focus_ == &tzSearch_) tzSearch_.clear();
        focus_ = nullptr;
        redraw();
        return true;
    }
    if (focus_) {
        std::string before = focus_->text;
        bool secure = focus_ == &pass_ || focus_ == &pass2_ || focus_ == &crypt_ || focus_ == &crypt2_ ||
            focus_ == &wifiPass_;
        TextEdit* t = focus_;
        bool took = textKey(*t, e, [this, t] {
            // the username and the computer's name follow the name until they are typed in themselves
            if (t == &name_) {
                std::string u = login(name_.text);
                if (!userEdited_) user_.set(u, u.size(), u.size());
                if (!hostEdited_) {
                    std::string h = (u.empty() ? std::string("velocityos") : u + "-pc");
                    host_.set(h, h.size(), h.size());
                }
            } else if (t == &user_) userEdited_ = true;
            else if (t == &host_) hostEdited_ = true;
            else if (t == &tzSearch_) scrollB_ = 0;
            caretT0_ = now();
            redraw();
        }, secure);
        (void)before;
        if (took) {
            caretT0_ = now();
            redraw();
        }
        return took;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    Installer app;
    return app.run(argc, argv);
}
