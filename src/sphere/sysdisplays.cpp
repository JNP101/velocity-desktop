// sphere::sys: displays (Mutter's, Velocity OS's own session) and graphics
#include "syscore.h"

namespace sphere::sys {

// ======================================================= Mutter displays
static const char* MDC = "org.gnome.Mutter.DisplayConfig";
static const char* MDCP = "/org/gnome/Mutter/DisplayConfig";
static uint32_t gDisplaySerial = 0, gLayoutMode = 1;
static bool gCanChangeLayout = false, gHaveMutter = false;

static double childDouble(GVariant* t, gsize i) {
    GVariant* v = g_variant_get_child_value(t, i);
    double d = g_variant_get_double(v);
    g_variant_unref(v);
    return d;
}
static int childInt(GVariant* t, gsize i) {
    GVariant* v = g_variant_get_child_value(t, i);
    int d = g_variant_get_int32(v);
    g_variant_unref(v);
    return d;
}

static void refreshSessionMonitors();

void refreshMonitors() {
    gMonitors.clear();
    gHaveMutter = false;
    GVariant* r = call(sesbus(), MDC, MDCP, MDC, "GetCurrentState", nullptr, nullptr, true);
    if (!r) { refreshSessionMonitors(); return; }
    gHaveMutter = true;
    GVariant* sv = g_variant_get_child_value(r, 0);
    gDisplaySerial = g_variant_get_uint32(sv);
    g_variant_unref(sv);
    GVariant* mons = g_variant_get_child_value(r, 1);
    GVariant* logical = g_variant_get_child_value(r, 2);
    GVariant* gprops = g_variant_get_child_value(r, 3);
    gLayoutMode = (uint32_t)vNum(gprops, "layout-mode", 1);
    gCanChangeLayout = vBool(gprops, "supports-changing-layout-mode");
    g_variant_unref(gprops);
    for (gsize i = 0; i < g_variant_n_children(mons); i++) {
        GVariant* m = g_variant_get_child_value(mons, i);
        Monitor mo;
        const char *con, *ven, *prod, *ser;
        GVariant* spec = g_variant_get_child_value(m, 0);
        g_variant_get(spec, "(&s&s&s&s)", &con, &ven, &prod, &ser);
        mo.connector = con;
        mo.vendor = ven;
        mo.product = prod;
        mo.serial = ser;
        g_variant_unref(spec);
        GVariant* modes = g_variant_get_child_value(m, 1);
        for (gsize k = 0; k < g_variant_n_children(modes); k++) {
            GVariant* md = g_variant_get_child_value(modes, k);
            DisplayMode dm;
            GVariant* idv = g_variant_get_child_value(md, 0);
            dm.id = g_variant_get_string(idv, nullptr);
            g_variant_unref(idv);
            dm.width = childInt(md, 1);
            dm.height = childInt(md, 2);
            dm.refresh = childDouble(md, 3);
            dm.preferredScale = childDouble(md, 4);
            GVariant* sc = g_variant_get_child_value(md, 5);
            gsize n = 0;
            const double* d = (const double*)g_variant_get_fixed_array(sc, &n, sizeof(double));
            dm.scales.assign(d, d + n);
            g_variant_unref(sc);
            GVariant* mp = g_variant_get_child_value(md, 6);
            dm.current = vBool(mp, "is-current");
            dm.preferred = vBool(mp, "is-preferred");
            dm.variable = vStr(mp, "refresh-rate-mode") == "variable";
            g_variant_unref(mp);
            g_variant_unref(md);
            if (dm.current) {
                mo.mode = dm.id;
                mo.width = dm.width;
                mo.height = dm.height;
                mo.refresh = dm.refresh;
                mo.active = true;
            }
            mo.modes.push_back(dm);
        }
        g_variant_unref(modes);
        GVariant* mprops = g_variant_get_child_value(m, 2);
        mo.builtin = vBool(mprops, "is-builtin");
        std::string dn = vStr(mprops, "display-name");
        if (!dn.empty()) mo.product = dn;
        g_variant_unref(mprops);
        g_variant_unref(m);
        gMonitors.push_back(mo);
    }
    for (gsize i = 0; i < g_variant_n_children(logical); i++) {
        GVariant* lm = g_variant_get_child_value(logical, i);
        int x = childInt(lm, 0), y = childInt(lm, 1);
        double sc = childDouble(lm, 2);
        GVariant* t = g_variant_get_child_value(lm, 3);
        unsigned tr = g_variant_get_uint32(t);
        g_variant_unref(t);
        t = g_variant_get_child_value(lm, 4);
        bool prim = g_variant_get_boolean(t);
        g_variant_unref(t);
        GVariant* ms = g_variant_get_child_value(lm, 5);
        for (gsize k = 0; k < g_variant_n_children(ms); k++) {
            GVariant* spec = g_variant_get_child_value(ms, k);
            const char *con, *a, *b, *c;
            g_variant_get(spec, "(&s&s&s&s)", &con, &a, &b, &c);
            for (auto& mo : gMonitors)
                if (mo.connector == con) { mo.scale = sc; mo.primary = prim; mo.x = x; mo.y = y; mo.transform = tr; }
            g_variant_unref(spec);
        }
        g_variant_unref(ms);
        g_variant_unref(lm);
    }
    g_variant_unref(logical);
    g_variant_unref(mons);
    g_variant_unref(r);
    // active monitors first, built-in first
    std::stable_sort(gMonitors.begin(), gMonitors.end(), [](const Monitor& a, const Monitor& b) {
        if (a.active != b.active) return a.active;
        return a.builtin > b.builtin;
    });
}

// ================================================ Velocity OS session displays
// Without Mutter (the Velocity OS session on Weston) monitors come straight from
// the kernel (DRM, read-only: no master needed) and changes are saved to
// ~/.config/velocityos/displays.conf, which velocityos-session turns into Weston's
// [output] sections at the next login (Weston can't switch modes while running).
static bool gSessionDisplays = false;
// velocity-compositor: velocity-displays applies changes right away, fractional scales included
static bool liveDisplays() {
    const char* c = getenv("VELOCITYOS_COMPOSITOR");
    return c && !strcmp(c, "velocity");
}
static double gnomeScale(const std::string& connector) {   // the scale GNOME used (~/.config/monitors.xml)
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string dir = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    std::ifstream f(dir + "/monitors.xml");
    std::string xml((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    for (size_t pos = 0; (pos = xml.find("<logicalmonitor>", pos)) != std::string::npos;) {
        size_t end = xml.find("</logicalmonitor>", pos);
        std::string lm = xml.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end;
        if (lm.find("<connector>" + connector + "</connector>") == std::string::npos) continue;
        size_t sc = lm.find("<scale>");
        if (sc != std::string::npos) return atof(lm.c_str() + sc + 7);
    }
    return 0;
}
static std::vector<double> sessionScales(int width, int height) {
    std::vector<double> out;
    int longSide = std::max(width, height);
    const double whole[] = {1, 2, 3}, fractional[] = {1, 1.25, 1.5, 1.75, 2, 2.25, 2.5, 3};
    if (liveDisplays()) { for (double s : fractional) if (s == 1 || longSide / s >= 800) out.push_back(s); }
    else for (double s : whole) if (s == 1 || longSide / s >= 800) out.push_back(s);
    return out;
}

static std::string displaysConfPath() {
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    return base + "/velocityos/displays.conf";
}
// main: the main display (menu bar and Dock on velocity-compositor); pos "X,Y" and enabled are kept as
// written by hand (velocity-displays reads them)
struct OutputConf { std::string mode,
                   modeline; double scale = 0; int transform = -1; bool main = false; std::string pos, enabled; };
// modes we made up for built-in panels (the GPU's panel fitter scales them), id -> Weston modeline
static std::map<std::string, std::string> gSynthModes;

// CVT reduced-blanking timings (VESA CVT 1.2, RB v1) as a Weston modeline:
// "clockMHz hdisp hsyncstart hsyncend htotal vdisp vsyncstart vsyncend vtotal +hsync -vsync"
static std::string cvtReducedModeline(int w, int h, int hz) {
    const double minVblankUs = 460;
    const int hBlank = 160, hSync = 32, hFront = 48, vFront = 3, vBackMin = 6;
    double ar = (double)w / h;
    int vSync = std::fabs(ar - 4.0 / 3) < 0.01 ? 4 : std::fabs(ar - 16.0 / 9) < 0.01 ? 5
        : std::fabs(ar - 16.0 / 10) < 0.01 ? 6 : 10;
    double hPeriodUs = (1e6 / hz - minVblankUs) / h;
    int vbi = (int)std::ceil(minVblankUs / hPeriodUs);
    int vBlank = std::max(vbi, vFront + vSync + vBackMin);
    int hTotal = w + hBlank, vTotal = h + vBlank;
    double clock = std::floor(hz * (double)hTotal * vTotal / 1e6 / 0.25) * 0.25;
    char b[160];
    snprintf(b, sizeof b, "%.2f %d %d %d %d %d %d %d %d +hsync -vsync", clock, w, w + hFront, w + hFront + hSync,
             hTotal, h,
             h + vFront, h + vFront + vSync, vTotal);
    return b;
}
static const char* kTransforms[] = {"normal", "rotate-90", "rotate-180", "rotate-270"};
static int transformFromName(const std::string& n) {
    for (int i = 0; i < 4; i++)
        if (n == kTransforms[i]) return i;
    return -1;
}
// displays.conf: one line per connector, "eDP-1 mode=2880x1800@120 scale=2 transform=normal"
static std::map<std::string, OutputConf> readDisplaysConf() {
    std::map<std::string, OutputConf> out;
    std::ifstream f(displaysConfPath());
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        std::string con, kv;
        ss >> con;
        OutputConf& c = out[con];
        while (ss >> kv) {
            auto eq = kv.find('=');
            if (eq == std::string::npos) continue;
            std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
            if (k == "mode") c.mode = v;
            else if (k == "modeline") c.modeline = v;
            else if (k == "scale") c.scale = atof(v.c_str());
            else if (k == "transform") c.transform = transformFromName(v);
            else if (k == "main" || k == "primary") c.main = v == "yes" || v == "1" || v == "true";
            else if (k == "pos") c.pos = v;
            else if (k == "enabled") c.enabled = v;
        }
    }
    return out;
}
// what the running session was started with ($XDG_RUNTIME_DIR/velocityos/weston.ini)
static std::map<std::string, OutputConf> readSessionIni() {
    std::map<std::string, OutputConf> out;
    const char* rt = getenv("XDG_RUNTIME_DIR");
    if (!rt) return out;
    std::ifstream f(std::string(rt) + "/velocityos/weston.ini");
    std::string line, sec, name;
    OutputConf cur;
    auto flush = [&] { if (sec == "output" && !name.empty()) out[name] = cur; };
    while (std::getline(f, line)) {
        if (!line.empty() && line[0] == '[') {
            flush();
            sec = line.substr(1, line.find(']') - 1);
            name.clear();
            cur = {};
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos || sec != "output") continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "name") name = v;
        else if (k == "mode") cur.mode = v;
        else if (k == "scale") cur.scale = atof(v.c_str());
        else if (k == "transform") cur.transform = transformFromName(v);
    }
    flush();
    return out;
}
// EDID: manufacturer (PNP id) and the monitor name descriptor
static void edidNames(const std::string& path, std::string& vendor, std::string& product) {
    std::ifstream f(path, std::ios::binary);
    std::vector<unsigned char> e((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (e.size() < 128) return;
    unsigned id = (e[8] << 8) | e[9];
    vendor = {char('A' - 1 + ((id >> 10) & 31)), char('A' - 1 + ((id >> 5) & 31)), char('A' - 1 + (id & 31))};
    for (int d = 54; d <= 108; d += 18)
        if (e[d] == 0 && e[d + 1] == 0 && e[d + 3] == 0xFC) {
            std::string n(e.begin() + d + 5, e.begin() + d + 18);
            n = n.substr(0, n.find('\n'));
            while (!n.empty() && n.back() == ' ') n.pop_back();
            product = n;
        }
}

// velocity-displays next to this program, else on PATH
static std::string displaysTool() {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    std::string dir = n > 0 ? std::filesystem::path(std::string(exe, n)).parent_path().string() : "";
    return !dir.empty() && access((dir + "/velocity-displays").c_str(), X_OK) == 0 ? dir + "/velocity-displays"
        : "velocity-displays";
}
struct LiveMode { int w = 0, h = 0; double refresh = 0; bool preferred = false, current = false; };
struct LivePlace {
    std::string description;
    int x = 0, y = 0, transform = 0;
    double scale = 0;
    bool on = false;
    std::vector<LiveMode> modes;
};
// what the compositor has now (velocity-displays list):
//   NAME "description" on|off scale S transform T at X,Y
//      WxH@R.RRR [preferred] [current]
static std::map<std::string, LivePlace> livePlaces() {
    std::map<std::string, LivePlace> out;
    std::string tool = displaysTool();
    gchar* text = nullptr;
    gint status = 0;
    const gchar* argv[] = {tool.c_str(), "list", nullptr};
    if (!g_spawn_sync(nullptr, (gchar**)argv, nullptr, (GSpawnFlags)(G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL),
                      nullptr,
                      nullptr, &text, nullptr, &status, nullptr))
        return out;
    std::istringstream in(text ? text : "");
    g_free(text);
    std::string line;
    LivePlace* cur = nullptr;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        if (line[0] == ' ') {   // a mode of the screen above
            LiveMode m;
            if (cur && sscanf(line.c_str(), " %dx%d@%lf", &m.w, &m.h, &m.refresh) == 3) {
                m.preferred = line.find(" preferred") != std::string::npos;
                m.current = line.find(" current") != std::string::npos;
                cur->modes.push_back(m);
            }
            continue;
        }
        cur = nullptr;
        std::string name = line.substr(0, line.find(' '));
        size_t at = line.rfind(" at "), sc = line.rfind(" scale "), tr = line.rfind(" transform ");
        size_t q0 = line.find('"'), q = line.rfind('"');
        if (at == std::string::npos || q0 == std::string::npos || q == q0) continue;
        LivePlace p;
        if (sscanf(line.c_str() + at + 4, "%d,%d", &p.x, &p.y) != 2) continue;
        p.description = line.substr(q0 + 1, q - q0 - 1);
        if (sc != std::string::npos) p.scale = atof(line.c_str() + sc + 7);
        if (tr != std::string::npos) p.transform = atoi(line.c_str() + tr + 11) & 3;
        p.on = line.compare(q + 1, 4, " on ") == 0;
        cur = &(out[name] = p);
    }
    return out;
}

static void refreshSessionMonitors() {
    const char* desk = getenv("XDG_CURRENT_DESKTOP");
    gSessionDisplays = desk && !strncmp(desk, "Velocity OS", 8);
    auto saved = readDisplaysConf(), running = readSessionIni();
    for (int card = 0; card < 8; card++) {
        std::string dev = "/dev/dri/card" + std::to_string(card);
        int fd = open(dev.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        drmModeRes* res = drmModeGetResources(fd);
        for (int i = 0; res && i < res->count_connectors; i++) {
            drmModeConnector* c = drmModeGetConnector(fd, res->connectors[i]);
            if (!c) continue;
            if (c->connection != DRM_MODE_CONNECTED || c->count_modes == 0) { drmModeFreeConnector(c); continue; }
            Monitor mo;
            const char* tn = drmModeGetConnectorTypeName(c->connector_type);
            mo.connector = std::string(tn ? tn : "Unknown") + "-" + std::to_string(c->connector_type_id);
            mo.builtin = c->connector_type == DRM_MODE_CONNECTOR_eDP || c->connector_type == DRM_MODE_CONNECTOR_LVDS ||
                         c->connector_type == DRM_MODE_CONNECTOR_DSI;
            edidNames("/sys/class/drm/card" + std::to_string(card) + "-" + mo.connector + "/edid", mo.vendor,
                      mo.product);
            if (mo.product.empty()) mo.product = mo.builtin ? "Built-in Display" : mo.connector;
            // what the CRTC shows now
            drmModeModeInfo now{};
            bool haveNow = false;
            if (drmModeEncoder* enc = c->encoder_id ? drmModeGetEncoder(fd, c->encoder_id) : nullptr) {
                if (drmModeCrtc* crtc = enc->crtc_id ? drmModeGetCrtc(fd, enc->crtc_id) : nullptr) {
                    if (crtc->mode_valid) { now = crtc->mode; haveNow = true; }
                    drmModeFreeCrtc(crtc);
                }
                drmModeFreeEncoder(enc);
            }
            OutputConf want = running.count(mo.connector) ? running[mo.connector] : OutputConf{};
            if (saved.count(mo.connector)) {   // a saved change shows as chosen (it applies at the next login)
                const OutputConf& sv = saved[mo.connector];
                if (!sv.mode.empty()) want.mode = sv.mode;
                if (sv.scale > 0) want.scale = sv.scale;
                if (sv.transform >= 0) want.transform = sv.transform;
            }
            for (int k = 0; k < c->count_modes; k++) {
                const drmModeModeInfo& m = c->modes[k];
                DisplayMode dm;
                dm.width = m.hdisplay;
                dm.height = m.vdisplay;
                dm.refresh = m.htotal && m.vtotal ? m.clock * 1000.0 / (m.htotal * (double)m.vtotal) : m.vrefresh;
                if (m.flags & DRM_MODE_FLAG_INTERLACE) dm.refresh *= 2;
                dm.id = std::to_string(m.hdisplay) + "x" + std::to_string(m.vdisplay) + "@" +
                    std::to_string(m.vrefresh);
                bool dup = false;
                for (auto& o : mo.modes) dup |= o.id == dm.id;
                if (dup) continue;
                dm.preferred = m.type & DRM_MODE_TYPE_PREFERRED;
                dm.scales = sessionScales(dm.width, dm.height);   // keep the desktop >= 1024 px wide
                dm.preferredScale = dm.width >= 2560 && dm.scales.size() > 1 ? 2 : 1;
                mo.modes.push_back(dm);
            }
            // built-in panels only have their native timings; like Mutter, offer the common smaller
            // sizes of the same shape (the panel fitter scales them up to the panel)
            if (mo.builtin && !mo.modes.empty()) {
                const DisplayMode nat = *std::max_element(mo.modes.begin(), mo.modes.end(), [](auto& a, auto& b) {
                    return a.width * a.height != b.width * b.height ? a.width * a.height < b.width * b.height
                        : a.refresh < b.refresh;
                });
                static const int common[][2] =
                    {{3840, 2400}, {3840, 2160}, {3200, 2000}, {3200, 1800}, {3000, 2000}, {2880, 1800},
                                                {2560, 1600}, {2560, 1440}, {2304, 1440}, {2256, 1504}, {2048, 1280},
                                                {1920, 1280},
                                                {1920, 1200}, {1920, 1080}, {1680, 1050}, {1600, 1000}, {1600, 900},
                                                {1440, 960},
                                                {1440, 900}, {1366, 768}, {1280, 800}, {1280, 720}};
                double natAr = (double)nat.width / nat.height;
                std::vector<int> rates = {(int)std::lround(nat.refresh)};
                if (rates[0] != 60) rates.push_back(60);
                for (auto& cm : common) {
                    if (cm[0] >= nat.width || cm[1] >= nat.height || cm[0] < 1024) continue;
                    if (std::fabs((double)cm[0] / cm[1] - natAr) > 0.02) continue;
                    for (int hz : rates) {
                        DisplayMode dm;
                        dm.width = cm[0];
                        dm.height = cm[1];
                        dm.refresh = hz;
                        dm.id = std::to_string(cm[0]) + "x" + std::to_string(cm[1]) + "@" + std::to_string(hz);
                        dm.scales = sessionScales(dm.width, dm.height);
                        dm.preferredScale = 1;
                        gSynthModes[dm.id] = cvtReducedModeline(cm[0], cm[1], hz);
                        mo.modes.push_back(dm);
                    }
                }
            }
            // the chosen mode: saved/configured, else what the screen shows, else the preferred one
            DisplayMode* cur = nullptr;
            for (auto& dm : mo.modes) if (!want.mode.empty() && dm.id == want.mode) cur = &dm;
            if (!cur && haveNow)
                for (auto& dm : mo.modes)
                    if (dm.width == now.hdisplay && dm.height == now.vdisplay && (int)std::lround(dm.refresh) == (int)now.vrefresh) {
                        cur = &dm;
                        break;
                    }
            if (!cur)
                for (auto& dm : mo.modes) if (dm.preferred) { cur = &dm; break; }
            if (!cur) cur = &mo.modes[0];
            cur->current = true;
            mo.mode = cur->id;
            mo.width = cur->width;
            mo.height = cur->height;
            mo.refresh = cur->refresh;
            double gs = want.scale > 0 || !liveDisplays() ? 0 : gnomeScale(mo.connector);
            mo.scale = want.scale > 0 ? want.scale : gs > 0 ? gs : cur->preferredScale;
            mo.transform = want.transform >= 0 ? (unsigned)want.transform : 0;
            mo.active = true;
            mo.primary = gMonitors.empty();
            gMonitors.push_back(mo);
            drmModeFreeConnector(c);
        }
        if (res) drmModeFreeResources(res);
        close(fd);
    }
    // screens the compositor has that the kernel doesn't show us (nested in another desktop, headless
    // tests, a card we can't open): as velocity-displays lists them
    auto live = liveDisplays() ? livePlaces() : std::map<std::string, LivePlace>{};
    for (auto& [name, lp] : live) {
        if (!lp.on || lp.modes.empty() ||
            std::any_of(gMonitors.begin(), gMonitors.end(), [&](const Monitor& m) { return m.connector == name; }))
            continue;
        Monitor mo;
        mo.connector = name;
        mo.product = lp.description.empty() ? name : lp.description;
        for (auto& lm : lp.modes) {
            DisplayMode dm;
            dm.width = lm.w;
            dm.height = lm.h;
            dm.refresh = lm.refresh;
            dm.id = std::to_string(lm.w) + "x" + std::to_string(lm.h) + "@" +
                std::to_string((int)std::lround(lm.refresh));
            if (std::any_of(mo.modes.begin(), mo.modes.end(), [&](const DisplayMode& o) { return o.id == dm.id; }))
                continue;
            dm.preferred = lm.preferred;
            dm.current = lm.current;
            dm.scales = sessionScales(dm.width, dm.height);
            dm.preferredScale = 1;
            if (dm.current) {
                mo.mode = dm.id;
                mo.width = dm.width;
                mo.height = dm.height;
                mo.refresh = dm.refresh;
            }
            mo.modes.push_back(dm);
        }
        if (mo.mode.empty()) {
            mo.modes[0].current = true;
            mo.mode = mo.modes[0].id;
            mo.width = mo.modes[0].width;
            mo.height = mo.modes[0].height;
            mo.refresh = mo.modes[0].refresh;
        }
        mo.scale = lp.scale > 0 ? lp.scale : 1;
        mo.transform = (unsigned)lp.transform;
        mo.active = true;
        gMonitors.push_back(mo);
    }
    // the compositor drives these: a connector it doesn't list isn't ours (nested), one it turned off is off
    if (!live.empty()) {
        gMonitors.erase(std::remove_if(gMonitors.begin(), gMonitors.end(), [&](const Monitor& m) {
            return !live.count(m.connector);
        }),
                        gMonitors.end());
        for (auto& m : gMonitors) m.active = live[m.connector].on;
    }
    std::stable_sort(gMonitors.begin(), gMonitors.end(), [](const Monitor& a, const Monitor& b) {
        if (a.active != b.active) return a.active;
        return a.builtin > b.builtin;
    });
    // the main display: the one saved as such (Use as: Main display), else the built-in one / the first
    std::string mainCon;
    for (auto& [con, c] : saved)
        if (c.main) mainCon = con;
    if (mainCon.empty() && liveDisplays()) {   // none saved: the one velocity-shell has its menu bar on
        const char* rt = getenv("XDG_RUNTIME_DIR");
        const char* wd = getenv("WAYLAND_DISPLAY");
        if (rt) std::ifstream(std::string(rt) + "/velocityos/main-display-" + (wd ? wd : "wayland-0")) >> mainCon;
    }
    bool found = false;
    for (auto& mo : gMonitors) found |= mo.connector == mainCon && mo.active;
    for (size_t i = 0; i < gMonitors.size(); i++)
        gMonitors[i].primary = found ? gMonitors[i].connector == mainCon : i == 0;
    // where they are: what the compositor has now (live), else as velocity-displays places them (saved
    // pos= first, then the main display, then the others, side by side)
    std::vector<Monitor*> order;
    for (auto& mo : gMonitors)
        if (saved.count(mo.connector) && !saved[mo.connector].pos.empty()) order.push_back(&mo);
    for (auto& mo : gMonitors)
        if (mo.primary && std::find(order.begin(), order.end(), &mo) == order.end()) order.push_back(&mo);
    for (auto& mo : gMonitors)
        if (std::find(order.begin(), order.end(), &mo) == order.end()) order.push_back(&mo);
    int x = 0;
    for (Monitor* mo : order) {
        int px = 0, py = 0;
        if (live.count(mo->connector) && live[mo->connector].on) {
            mo->x = live[mo->connector].x;
            mo->y = live[mo->connector].y;
        } else if (saved.count(mo->connector) && sscanf(saved[mo->connector].pos.c_str(), "%d,%d", &px, &py) == 2) {
            mo->x = px;
            mo->y = py;
        } else {
            mo->x = x;
            mo->y = 0;
        }
        x = std::max(x, mo->x + layoutWidth(*mo));
    }
}

int layoutWidth(const Monitor& m) {
    int w = m.transform % 2 ? m.height : m.width;
    bool physical = gHaveMutter && gLayoutMode == 2;
    return physical || m.scale <= 0 ? w : (int)std::lround(w / m.scale);
}
int layoutHeight(const Monitor& m) {
    int h = m.transform % 2 ? m.width : m.height;
    bool physical = gHaveMutter && gLayoutMode == 2;
    return physical || m.scale <= 0 ? h : (int)std::lround(h / m.scale);
}

bool displaysApplyAtLogin() { return !gHaveMutter && gSessionDisplays && !gMonitors.empty() && !liveDisplays(); }
bool displaysLive() { return !gHaveMutter && gSessionDisplays && !gMonitors.empty() && liveDisplays(); }

// ---------------------------------------------------------------------------- graphics
static std::string compositorFile(const char* ext) {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    if (!rt || !*rt || !wd || !*wd || wd[0] == '/') return "";
    return std::string(rt) + "/velocity-compositor-" + wd + ext;
}

static bool compositorCtl(const std::string& line) {
    std::string path = compositorFile(".ctl");
    if (path.empty()) return false;
    int fd = open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    std::string l = line + "\n";
    bool ok = write(fd, l.data(), l.size()) == (ssize_t)l.size();
    close(fd);
    return ok;
}

GraphicsInfo graphicsInfo() {
    GraphicsInfo g;
    std::string path = compositorFile(".graphics");
    std::ifstream f(path);
    if (path.empty() || !f) return g;
    std::string line;
    while (std::getline(f, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "mode") g.mode = v;
        else if (k == "want") g.want = v;
        else if (k == "why") g.why = v;
        else if (k == "gpu") g.gpu = v;
        else if (k == "driver") g.driver = v;
        else if (k == "renderer") g.renderer = v;
        else if (k == "blur-ms") g.blurMs = (float)atof(v.c_str());
        else if (k == "budget-ms") g.budgetMs = (float)atof(v.c_str());
    }
    g.known = !g.mode.empty();
    return g;
}

static std::string sessionConfPath() {
    const char* c = getenv("XDG_CONFIG_HOME");
    std::string base = c && *c ? c : std::string(getenv("HOME") ? getenv("HOME") : "/tmp") + "/.config";
    return base + "/velocityos/session.conf";
}

std::string sessionConf(const std::string& key) {
    std::ifstream f(sessionConfPath());
    std::string line, val;
    while (std::getline(f, line)) {
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos || line[a] == '#') continue;
        std::string l = line.substr(a);
        if (l.rfind("export ", 0) == 0) l = l.substr(7);
        if (l.rfind(key + "=", 0) != 0) continue;
        val = l.substr(key.size() + 1);
        if (val.size() >= 2 && (val[0] == '"' || val[0] == '\'') && val.back() == val[0])
            val = val.substr(1, val.size() - 2);
    }
    return val;   // the last one wins, as in the shell
}

// session.conf is a shell file the user may have written: only KEY's lines change, the rest is kept
bool setSessionConf(const std::string& key, const std::string& value) {
    std::string path = sessionConfPath();
    std::ifstream in(path);
    std::string line, out;
    bool put = false;
    while (std::getline(in, line)) {
        size_t a = line.find_first_not_of(" \t");
        std::string l = a == std::string::npos ? "" : line.substr(a);
        if (l.rfind("export ", 0) == 0) l = l.substr(7);
        if (l.rfind(key + "=", 0) == 0) {
            if (!value.empty() && !put) out += key + "=" + value + "\n";
            put = true;
            continue;
        }
        out += line + "\n";
    }
    if (!value.empty() && !put) out += key + "=" + value + "\n";
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::string tmp = path + ".new";
    {
        std::ofstream f(tmp);
        if (!f) return false;
        f << out;
        if (!f) return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool setNightShift(int kelvin) {
    return compositorCtl("night-shift " + std::to_string(std::clamp(kelvin, 1700, 6500)));
}

bool setGraphicsMode(const std::string& want) {
    bool saved = setSessionConf("VELOCITY_GRAPHICS", want == "auto" ? "" : want);
    compositorCtl("graphics " + want);
    return saved;
}

bool measureGraphicsAgain() {
    const char* c = getenv("XDG_CACHE_HOME");
    std::string base = c && *c ? c : std::string(getenv("HOME") ? getenv("HOME") : "/tmp") + "/.cache";
    std::error_code ec;
    fs::remove(base + "/velocityos/graphics-lite", ec);
    setSessionConf("VELOCITY_GRAPHICS", "");
    return compositorCtl("graphics measure");
}

static bool writeSessionDisplays(const std::map<std::string, OutputConf>& all, std::string* error);

static bool saveSessionDisplay(const DisplayChange& c, bool verify, std::string* error) {
    const Monitor* m = nullptr;
    for (auto& mo : gMonitors) if (mo.connector == c.connector) m = &mo;
    if (!m) { if (error) *error = trf("Display %1 is not connected.", c.connector); return false; }
    OutputConf oc;
    oc.mode = m->mode;
    oc.scale = m->scale;
    oc.transform = (int)m->transform;
    if (!c.mode.empty()) {
        bool ok = false;
        for (auto& md : m->modes) ok |= md.id == c.mode;
        if (!ok) { if (error) *error = trf("The display doesn't offer %1.", c.mode); return false; }
        oc.mode = c.mode;
    }
    auto syn = gSynthModes.find(oc.mode);
    oc.modeline = syn != gSynthModes.end() ? syn->second : "";
    for (char& ch : oc.modeline) if (ch == ' ') ch = ',';   // one word in displays.conf
    if (c.scale > 0) oc.scale = liveDisplays() ? c.scale : std::max(1.0, std::round(c.scale));
    if (c.transform >= 0) oc.transform = c.transform & 3;
    for (auto& md : m->modes)   // the scale must suit the (new) mode
        if (md.id == oc.mode && !md.scales.empty() &&
            std::find(md.scales.begin(), md.scales.end(), oc.scale) == md.scales.end())
            oc.scale = c.scale > 0 ? md.scales.back() : md.scales.front() == 1 && md.scales.size() == 1 ? 1
                : md.preferredScale;
    if (verify) return true;
    auto all = readDisplaysConf();
    if (all.count(c.connector)) {   // what Settings doesn't change stays
        oc.main = all[c.connector].main;
        oc.pos = all[c.connector].pos;
        oc.enabled = all[c.connector].enabled;
    }
    if (c.makePrimary) {   // one main display; velocity-compositor moves the menu bar and the Dock there
        for (auto& [con, o] : all) o.main = false;
        for (auto& mo : gMonitors)   // screens never changed get a line, so the main one is the only main=yes
            if (!all.count(mo.connector)) {
                OutputConf k;
                k.mode = mo.mode;
                k.scale = mo.scale;
                k.transform = (int)mo.transform;
                all[mo.connector] = k;
            }
        oc.main = true;
    }
    all[c.connector] = oc;
    return writeSessionDisplays(all, error);
}

static bool writeSessionDisplays(const std::map<std::string, OutputConf>& all, std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(displaysConfPath()).parent_path(), ec);
    std::ofstream f(displaysConfPath(), std::ios::trunc);
    if (!f) { if (error) *error = trf("Couldn't write %1.", displaysConfPath()); return false; }
    f << "# Velocity OS displays (System Settings > Displays); applied at login by velocityos-session\n";
    for (auto& [con, o] : all) {
        f << con;
        if (!o.mode.empty()) f << " mode=" << o.mode;
        if (!o.modeline.empty()) f << " modeline=" << o.modeline;
        if (o.scale > 0) { char b[32]; snprintf(b, sizeof b, "%g", o.scale); f << " scale=" << b; }
        if (o.transform >= 0) f << " transform=" << kTransforms[o.transform & 3];
        if (!o.pos.empty()) f << " pos=" << o.pos;
        if (!o.enabled.empty()) f << " enabled=" << o.enabled;
        if (o.main) f << " main=yes";
        f << "\n";
    }
    f.close();
    if (liveDisplays()) {   // apply now
        std::string tool = displaysTool();
        gchar* errOut = nullptr;
        gint status = 0;
        const gchar* argv[] = {tool.c_str(), "apply", nullptr};
        bool ran = g_spawn_sync(nullptr, (gchar**)argv, nullptr, G_SPAWN_SEARCH_PATH, nullptr, nullptr, nullptr,
                                &errOut,
                                &status, nullptr);
        bool ok = ran && g_spawn_check_wait_status(status, nullptr);
        if (!ok && error) {
            std::string e = errOut ? errOut : "";
            auto p = e.rfind("[displays] ");
            *error = !ran ? trf("%1 isn't installed.", "velocity-displays")
                     : p != std::string::npos ? trf("The screen: %1", e.substr(p + 11))
                         : tr("The screen refused the setting.");
            while (!error->empty() && error->back() == '\n') error->pop_back();
        }
        g_free(errOut);
        refreshMonitors();
        return ok;
    }
    refreshMonitors();
    return true;
}

bool canConfigureDisplays() {
    if (displaysApplyAtLogin() || displaysLive()) return true;
    if (!gHaveMutter) return false;
    GVariant* p = props(sesbus(), MDC, MDCP, MDC);
    bool ok = vBool(p, "ApplyMonitorsConfigAllowed", true);
    if (p) g_variant_unref(p);
    return ok;
}

// one logical monitor per active monitor (mirroring is not handled here)
struct MutterLM { const Monitor* m; std::string mode; int w, h; double scale; unsigned tr; bool primary; int x, y; };

static bool mutterApply(const std::vector<MutterLM>& lms, bool verify, std::string* error) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiduba(ssa{sv}))"));
    for (auto& l : lms) {
        GVariantBuilder mb;
        g_variant_builder_init(&mb, G_VARIANT_TYPE("a(ssa{sv})"));
        g_variant_builder_add(&mb, "(ss@a{sv})", l.m->connector.c_str(), l.mode.c_str(),
                              g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0));
        g_variant_builder_add(&b, "(iidub@a(ssa{sv}))", l.x, l.y, l.scale, l.tr, l.primary, g_variant_builder_end(&mb));
    }
    GVariantBuilder pb;
    g_variant_builder_init(&pb, G_VARIANT_TYPE("a{sv}"));
    if (gCanChangeLayout) g_variant_builder_add(&pb, "{sv}", "layout-mode", g_variant_new_uint32(gLayoutMode));
    GError* e = nullptr;
    GVariant* r = sesbus() ? g_dbus_connection_call_sync(sesbus(), MDC, MDCP, MDC, "ApplyMonitorsConfig",
                                                         g_variant_new("(uua(iiduba(ssa{sv}))a{sv})", gDisplaySerial,
                                                                       verify ? 0u : 2u, &b, &pb),
                                                         nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &e)
                           : nullptr;
    bool ok = r != nullptr;
    if (r) g_variant_unref(r);
    if (e) {
        if (error) {
            *error = e->message;
            if (auto p = error->find(": "); g_dbus_error_is_remote_error(e) && p != std::string::npos)
                *error = error->substr(p + 2);
        }
        g_error_free(e);
    }
    if (!verify) refreshMonitors();
    return ok;
}

bool applyDisplay(const DisplayChange& c, bool verify, std::string* error) {
    refreshMonitors();   // fresh serial, or Mutter refuses the config
    if (displaysApplyAtLogin() || displaysLive()) return saveSessionDisplay(c, verify, error);
    if (!gHaveMutter) {
        if (error) *error = tr("Changing displays needs GNOME's Mutter (DisplayConfig).");
        return false;
    }
    std::vector<MutterLM> lms;
    bool found = false, row = true;
    for (auto& m : gMonitors) {
        if (!m.active) continue;
        MutterLM l{&m, m.mode, m.width, m.height, m.scale, m.transform, m.primary, m.x, m.y};
        row &= m.y == 0;
        if (m.connector == c.connector) {
            found = true;
            if (!c.mode.empty()) {
                for (auto& md : m.modes)
                    if (md.id == c.mode) { l.mode = md.id; l.w = md.width; l.h = md.height; }
            }
            if (c.scale > 0) l.scale = c.scale;
            if (c.transform >= 0) l.tr = (unsigned)c.transform;
            if (c.makePrimary) l.primary = true;
        } else if (c.makePrimary) {
            l.primary = false;
        }
        // the scale must be one the (possibly new) mode supports: snap to the nearest
        for (auto& md : m.modes)
            if (md.id == l.mode && !md.scales.empty()) {
                double best = md.scales[0];
                for (double s : md.scales)
                    if (std::fabs(s - l.scale) < std::fabs(best - l.scale)) best = s;
                l.scale = best;
            }
        lms.push_back(l);
    }
    if (!found) { if (error) *error = trf("Display %1 is not active.", c.connector); return false; }
    // screens in one row: re-pack left to right in the old order so they stay adjacent after a size
    // change (an arrangement of the user's own stays as it is)
    if (row) {
        std::sort(lms.begin(), lms.end(), [](const MutterLM& a, const MutterLM& b) {
            return a.x != b.x ? a.x < b.x : a.y < b.y;
        });
        int x = 0;
        for (auto& l : lms) {
            bool rot = l.tr % 2 == 1;
            int w = rot ? l.h : l.w;
            if (gLayoutMode == 1) w = (int)std::lround(w / l.scale);   // logical layout: sizes in logical px
            l.x = x;
            l.y = 0;
            x += w;
        }
    }
    return mutterApply(lms, verify, error);
}

bool arrangeDisplays(const std::vector<DisplayPos>& pos, std::string* error) {
    refreshMonitors();
    if (pos.empty()) return true;
    int x0 = INT_MAX, y0 = INT_MAX;   // the layout starts at 0,0
    for (auto& p : pos) x0 = std::min(x0, p.x), y0 = std::min(y0, p.y);
    auto placeOf = [&](const std::string& con) -> const DisplayPos* {
        for (auto& p : pos)
            if (p.connector == con) return &p;
        return nullptr;
    };
    if (displaysApplyAtLogin() || displaysLive()) {
        auto all = readDisplaysConf();
        for (auto& mo : gMonitors) {
            const DisplayPos* p = placeOf(mo.connector);
            if (!p) continue;
            OutputConf& oc = all[mo.connector];
            if (oc.mode.empty()) {   // a screen never changed: what it has now
                oc.mode = mo.mode;
                oc.scale = mo.scale;
                oc.transform = (int)mo.transform;
                auto syn = gSynthModes.find(oc.mode);
                if (syn != gSynthModes.end()) {
                    oc.modeline = syn->second;
                    for (char& ch : oc.modeline) if (ch == ' ') ch = ',';
                }
            }
            oc.pos = std::to_string(p->x - x0) + "," + std::to_string(p->y - y0);
        }
        return writeSessionDisplays(all, error);
    }
    if (!gHaveMutter) {
        if (error) *error = tr("Changing displays needs GNOME's Mutter (DisplayConfig).");
        return false;
    }
    std::vector<MutterLM> lms;
    for (auto& m : gMonitors) {
        if (!m.active) continue;
        MutterLM l{&m, m.mode, m.width, m.height, m.scale, m.transform, m.primary, m.x, m.y};
        if (const DisplayPos* p = placeOf(m.connector)) l.x = p->x - x0, l.y = p->y - y0;
        lms.push_back(l);
    }
    if (!mutterApply(lms, true, error)) return false;
    return mutterApply(lms, false, error);
}

} // namespace sphere::sys
