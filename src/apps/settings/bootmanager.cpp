// System Settings: General > Boot Manager (the boot menu, kernels, modules, items)
#include "settings.h"

namespace settings {

// ---------------------------------------------------------- Boot Manager
// GRUB's menu and settings, the kernels, and the kernel's modules (boot.h). Changes go through
// velocity-boot (an administrator); they count from the next start.
static std::string sizeText(long long b) {
    char s[32];
    if (b >= 1000LL * 1000 * 1000) snprintf(s, sizeof s, "%.1f GB", b / 1e9);
    else if (b >= 1000 * 1000) snprintf(s, sizeof s, "%.0f MB", b / 1e6);
    else snprintf(s, sizeof s, "%.0f KB", std::max(1.0, b / 1e3));
    return s;
}

void SystemSettings::openBootManager() {
    push(N_("Boot Manager"), [this] { return bootManager(); });
    boot::refresh([this] { redraw(); });
}

void SystemSettings::bootChange(std::vector<std::string> args, const char* doing) {
    boot::change(std::move(args), doing, [this](bool ok, const std::string& err) {
        if (!ok) alert(tr("The change couldn't be made."), tr(err.c_str()));
        if (auto next = std::move(pendingItems_)) {
            pendingItems_ = nullptr;
            if (ok) next();
        }
        redraw();
    });
    redraw();
}

Page SystemSettings::bootManager() {
    const boot::State& st = boot::state();
    const boot::Grub& g = st.grub;
    Page p;
    p.heroTitle = tr("Boot Manager");
    p.heroText = tr("Choose what happens when this computer starts: the boot menu, the kernel and its modules. Changes count from the next restart.");
    p.heroIcon = "power";
    p.heroTile = cGray;
    if (!boot::busy().empty()) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    const bool idle = boot::busy().empty();

    // ---- the boot menu (GRUB)
    Group menu{tr("Boot Menu"), g.present ? (g.version.empty() ? std::string("GRUB") : "GRUB " + g.version) : ""};
    if (!st.read) {
        menu.rows.push_back(value(tr("Reading…"), ""));
        menu.rows.back().busy = true;
    } else if (!g.present) {
        menu.rows.push_back(value(tr("This computer doesn't start with GRUB"), ""));
    } else {
        // when the menu shows
        std::string style = g.get("GRUB_TIMEOUT_STYLE", "menu");
        int timeout = atoi(g.get("GRUB_TIMEOUT", "5").c_str());
        static const char* styles[] = {"menu", "countdown", "hidden"};
        int ss = style == "hidden" ? 2 : style == "countdown" ? 1 : 0;
        Row show = popup(tr("Show the menu"), {tr("Always"), tr("As a countdown"), tr("Only when Esc is held")}, ss,
                         [this](int i) { bootGrub({"TIMEOUT_STYLE", styles[std::clamp(i, 0, 2)]}); });
        show.enabled = idle;
        menu.rows.push_back(withIcon(show, "list.bullet", cGray));
        // how long
        std::vector<std::pair<int, std::string>> waits = {{0, tr("Start right away")}, {3, seconds(3)}, {5, seconds(5)},
                                                          {10, seconds(10)}, {30, seconds(30)},
                                                          {-1, tr("Until I choose")}};
        int ws = -1;
        std::vector<std::string> wn;
        for (size_t i = 0; i < waits.size(); i++) {
            wn.push_back(waits[i].second);
            if (waits[i].first == timeout) ws = (int)i;
        }
        if (ws < 0) {
            waits.push_back({timeout, seconds(timeout)});
            wn.push_back(waits.back().second);
            ws = (int)wn.size() - 1;
        }
        Row wait = popup(tr("Wait before starting"), wn, ws, [this, waits](int i) {
            if (i >= 0 && i < (int)waits.size()) bootGrub({"TIMEOUT", std::to_string(waits[i].first)});
        });
        wait.enabled = idle;
        menu.rows.push_back(withIcon(wait, "clock.fill", cGray));
        // what starts
        std::string def = g.get("GRUB_DEFAULT", "0");
        std::vector<std::string> opts = {tr("The first entry"), tr("The one used last time")}, values = {"0", "saved"};
        for (auto& e : g.entries) {
            if (e.submenu) continue;
            opts.push_back(e.inside ? "    " + e.title : e.title);
            values.push_back(e.value);
        }
        for (auto& it : st.items)   // yours, before the menu is read again
            if (std::find(values.begin(), values.end(), it.id) == values.end()) {
                opts.push_back(it.title);
                values.push_back(it.id);
            }
        int ds = -1;
        for (size_t i = 0; i < values.size(); i++)
            if (values[i] == def) ds = (int)i;
        if (ds < 0 && !def.empty() && def.find_first_not_of("0123456789") == std::string::npos) {
            // a number: the menu's top-level entry by position
            int n = atoi(def.c_str()), k = 0;
            for (size_t i = 0; i < g.entries.size(); i++)
                if (!g.entries[i].inside && k++ == n) {
                    for (size_t j = 2; j < values.size(); j++)
                        if (values[j] == g.entries[i].value) ds = (int)j;
                    if (n == 0) ds = 0;
                }
            if (g.entries.empty() && n == 0) ds = 0;
        }
        if (ds < 0) {   // set to something not in the menu now (an entry since removed, a title)
            opts.push_back(def);
            values.push_back(def);
            ds = (int)opts.size() - 1;
        }
        Row start = popup(tr("Start"), opts, ds, [this, values](int i) {
            if (i < 0 || i >= (int)values.size()) return;
            bootGrub({"DEFAULT", values[i], "SAVEDEFAULT", values[i] == "saved" ? "true" : "false"});
        });
        start.enabled = idle;
        if (!g.entriesKnown)
            start.detail = tr("The menu's entries can be read once Velocity OS is installed with its system files.");
        menu.rows.push_back(withIcon(start, "play.fill", cGray));
        size_t shown = st.items.size();
        for (auto& e : g.entries)
            if (!e.submenu && e.id.rfind("velocityos-", 0) != 0) shown++;
        menu.rows.push_back(withIcon(link(tr("Boot Items"), [this] {
            push(N_("Boot Items"), [this] { return bootItems(); });
        },
                                          g.entriesKnown || !st.items.empty() ? trf("%1 in the menu", shown) : ""),
                                     "list.clipboard", cGray));
        Row others = toggle(tr("Look for other systems"), g.get("GRUB_DISABLE_OS_PROBER", "true") != "true",
                            [this](bool on) { bootGrub({"DISABLE_OS_PROBER", on ? "false" : "true"}); },
                            tr("Windows or another Linux on this computer gets an entry in the menu"));
        others.enabled = idle;
        menu.rows.push_back(withIcon(others, "desktopcomputer", cGray));
    }
    p.groups.push_back(menu);

    // ---- the kernel
    Group k{tr("Kernel")};
    {
        std::string running;
        for (auto& kr : st.kernels)
            if (kr.running) running = kr.version;
        if (running.empty()) {
            struct utsname u{};
            uname(&u);
            running = u.release;
        }
        k.rows.push_back(withIcon(link(tr("Installed Kernels"), [this] {
            push(N_("Installed Kernels"), [this] { return bootKernels(); });
        },
                                       trf("%1 installed", st.kernels.size())),
                                  "cpu", cGray));
        k.rows.back().detail = trf("Running: %1", running);
        if (g.present) {
            std::string cmd = g.get("GRUB_CMDLINE_LINUX_DEFAULT");
            auto words = [](const std::string& s) {
                std::vector<std::string> w;
                std::istringstream in(s);
                std::string x;
                while (in >> x) w.push_back(x);
                return w;
            };
            auto ws = words(cmd);
            bool quiet = std::find(ws.begin(), ws.end(), "quiet") != ws.end();
            Row verbose = toggle(tr("Show messages while starting"), !quiet, [this, ws](bool on) {
                std::string out;
                for (auto& w : ws)
                    if (w != "quiet" && w != "splash") out += (out.empty() ? "" : " ") + w;
                if (!on) out = "quiet splash" + std::string(out.empty() ? "" : " ") + out;
                bootGrub({"CMDLINE_LINUX_DEFAULT", out});
            }, tr("Instead of the startup animation, what the system is doing"));
            verbose.enabled = idle;
            k.rows.push_back(withIcon(verbose, "terminal.fill", cGray));
            Row params = link(tr("Kernel Parameters"), [this, cmd] {
                ask(tr("Kernel Parameters"),
                    tr("What the kernel is told when this computer starts, separated by spaces (for example: quiet splash nvidia-drm.modeset=1). A wrong parameter can keep the computer from starting: the boot menu's other entries still work."),
                    tr("Save"), false, [this](const std::string& v) { bootGrub({"CMDLINE_LINUX_DEFAULT", v}); }, cmd,
                    [](const std::string& v) -> std::string {
                        if (v.size() > 1024) return tr("That's too long.");
                        if (v.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._,:=/+@%~-") != std::string::npos)
                            return tr("Only letters, digits, spaces and . _ , : = / + @ % ~ - can be used.");
                        return "";
                    });
            }, cmd.empty() ? tr("None") : cmd.size() > 36 ? cmd.substr(0, 33) + "…" : cmd);
            params.enabled = idle;
            k.rows.push_back(withIcon(params, "pencil", cGray));
        }
    }
    p.groups.push_back(k);

    // ---- modules
    Group m{tr("Kernel Modules"), tr("The kernel's drivers and features that load when they are needed.")};
    std::string sum = trf("%1 loaded", st.loaded.size());
    if (!st.blocked.empty()) sum += " · " + trf("%1 blocked", st.blocked.size());
    m.rows.push_back(withIcon(link(tr("Kernel Modules"),
                                   [this] { push(N_("Kernel Modules"), [this] { return bootModules(); }); }, sum),
                              "square.stack.3d.up", cGray));
    p.groups.push_back(m);

    if (g.present && !g.writes.empty()) {
        Group note{"", trf("Velocity OS keeps these choices in %1.", g.writes)};
        p.groups.push_back(note);
    }
    return p;
}

Page SystemSettings::bootKernels() {
    const boot::State& st = boot::state();
    Page p;
    Group g{tr("Installed Kernels"),
            tr("The boot menu has an entry for each. Your package manager installs and removes them.")};
    for (auto& kr : st.kernels) {
        Row r = value(kr.version, sizeText(kr.size));
        std::tm t{};
        localtime_r(&kr.installed, &t);
        r.detail = kr.running ? trf("Running now · installed %1", i18n::strftime("%-d %b %Y", t))
                              : trf("Installed %1", i18n::strftime("%-d %b %Y", t));
        if (kr.running) r.trail.push_back("checkmark");
        g.rows.push_back(withIcon(r, "cpu", kr.running ? cGreen : cGray));
    }
    if (g.rows.empty()) g.rows.push_back(value(tr("No kernels found in /boot"), ""));
    p.groups.push_back(g);
    return p;
}

Page SystemSettings::bootModules() {
    const boot::State& st = boot::state();
    Page p;
    const bool idle = boot::busy().empty();
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    auto nameCheck = [](const std::string& v) -> std::string {
        if (v.empty() || v.size() > 64 || v.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            return tr("A module's name is letters, digits, _ and -.");
        return "";
    };
    // kept from loading
    Group blocked{tr("Blocked"), tr("These don't load by themselves, at startup or when a device needs them.")};
    for (auto& name : st.blocked) {
        Row r = button(name, tr("Unblock"), [this, name] {
            bootChange({"module", "unblock", name}, N_("Updating the startup files…"));
        });
        r.enabled = idle;
        blocked.rows.push_back(r);
    }
    Row addB = button(st.blocked.empty() ? tr("No modules blocked") : "", tr("Block a Module…"), [this, nameCheck] {
        ask(tr("Block a Module"),
            tr("The module's name, as the list of loaded modules shows it (for example: nouveau)."), tr("Block"), false,
            [this](const std::string& v) { bootChange({"module", "block", v}, N_("Updating the startup files…")); }, "",
                nameCheck);
    });
    addB.enabled = idle;
    blocked.rows.push_back(addB);
    p.groups.push_back(blocked);
    // loaded at every start
    Group autoload{tr("Load at Startup"), tr("These load every time the computer starts, needed or not.")};
    for (auto& name : st.autoload) {
        Row r = button(name, tr("Remove"), [this, name] { bootChange({"module", "noautoload", name}, N_("Saving…")); });
        r.enabled = idle;
        autoload.rows.push_back(r);
    }
    Row addA = button(st.autoload.empty() ? tr("None added") : "", tr("Add a Module…"), [this, nameCheck] {
        ask(tr("Load a Module at Startup"), tr("The module's name (for example: v4l2loopback)."), tr("Add"), false,
            [this](const std::string& v) { bootChange({"module", "autoload", v}, N_("Saving…")); }, "", nameCheck);
    });
    addA.enabled = idle;
    autoload.rows.push_back(addA);
    p.groups.push_back(autoload);
    // loaded now
    Group now{trf("Loaded Now (%1)", st.loaded.size())};
    for (auto& mod : st.loaded) {
        std::string name = mod.name;
        Row r = link(name, [this, name] { push(name, [this, name] { return moduleDetail(name); }, true); },
                     sizeText(mod.size));
        if (!mod.usedBy.empty()) {
            std::string by;
            for (size_t i = 0; i < mod.usedBy.size() && i < 4; i++) by += (i ? ", " : "") + mod.usedBy[i];
            if (mod.usedBy.size() > 4) by += ", …";
            r.detail = trf("Used by %1", by);
        }
        if (st.options.count(name)) r.trail.push_back("gearshape.fill");
        now.rows.push_back(r);
    }
    p.groups.push_back(now);
    return p;
}

Page SystemSettings::moduleDetail(const std::string& name) {
    const boot::State& st = boot::state();
    const bool idle = boot::busy().empty();
    boot::ModInfo mi = boot::info(name);
    const boot::Module* loaded = nullptr;
    for (auto& m : st.loaded)
        if (m.name == name) loaded = &m;
    Page p;
    p.heroTitle = name;
    p.heroText = mi.description.empty() ? tr("A kernel module") : mi.description;
    p.heroIcon = "square.stack.3d.up";
    p.heroTile = cGray;
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    Group about;
    about.rows.push_back(value(tr("Status"), loaded ? tr("Loaded") : tr("Not loaded")));
    if (loaded) {
        about.rows.push_back(value(tr("Size in memory"), sizeText(loaded->size)));
        std::string by;
        for (auto& u : loaded->usedBy) by += (by.empty() ? "" : ", ") + u;
        about.rows.push_back(value(tr("Used by"),
                                   by.empty() ? (loaded->users ? trf("%1 users", loaded->users) : tr("Nothing")) : by));
    }
    if (!mi.version.empty()) about.rows.push_back(value(tr("Version"), mi.version));
    if (!mi.license.empty()) about.rows.push_back(value(tr("License"), mi.license));
    if (!mi.file.empty()) {
        std::string f = mi.file.size() > 48 ? "…" + mi.file.substr(mi.file.size() - 46) : mi.file;
        about.rows.push_back(value(tr("File"), f));
    }
    p.groups.push_back(about);

    Group startup{tr("At Startup")};
    bool isBlocked = std::find(st.blocked.begin(), st.blocked.end(), name) != st.blocked.end();
    bool isAuto = std::find(st.autoload.begin(), st.autoload.end(), name) != st.autoload.end();
    Row a = toggle(tr("Load at every start"), isAuto, [this, name](bool on) {
        bootChange({"module", on ? "autoload" : "noautoload", name}, N_("Saving…"));
    });
    a.enabled = idle && !isBlocked;
    startup.rows.push_back(a);
    Row b = toggle(tr("Block"), isBlocked, [this, name](bool on) {
        bootChange({"module", on ? "block" : "unblock", name}, N_("Updating the startup files…"));
    }, tr("Keeps it from loading by itself; it stays loaded until the next restart"));
    b.enabled = idle;
    startup.rows.push_back(b);
    auto opt = st.options.find(name);
    std::string cur = opt == st.options.end() ? "" : opt->second;
    Row o = link(tr("Options"), [this, name, cur] {
        ask(tr("Options"), tr("Given to the module each time it loads, separated by spaces (for example: modeset=1). Leave it empty for none."),
            tr("Save"), false,
            [this, name](const std::string& v) { bootChange({"module", "options", name, v},
                                                            N_("Updating the startup files…")); }, cur,
            [](const std::string& v) -> std::string {
                if (v.size() > 512) return tr("That's too long.");
                if (v.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.,:=+- ") != std::string::npos)
                    return tr("Only letters, digits, spaces and _ . , : = + - can be used.");
                return "";
            });
    }, cur.empty() ? tr("None") : cur);
    o.enabled = idle;
    startup.rows.push_back(o);
    p.groups.push_back(startup);

    if (!mi.params.empty()) {
        Group params{tr("Parameters"), tr("What its options can set.")};
        for (size_t i = 0; i < mi.params.size() && i < 40; i++) {
            Row r = value(mi.params[i].first, "");
            std::string d = mi.params[i].second;
            r.detail = d.size() > 110 ? d.substr(0, 107) + "…" : d;
            params.rows.push_back(r);
        }
        p.groups.push_back(params);
    }

    Group now;
    if (loaded) {
        Row u = button(tr("Unload it now"), tr("Unload"), [this, name] {
            confirm(trf("Unload “%1”?", name),
                    tr("Devices and programs using it stop working until it is loaded again. Some modules can't be unloaded while in use."),
                    tr("Unload"), [this, name] { bootChange({"module", "unload", name}, N_("Unloading…")); });
        });
        u.danger = true;
        u.enabled = idle && loaded->users == 0;
        if (loaded->users) u.detail = tr("In use: it can't be unloaded now");
        now.rows.push_back(u);
    } else {
        Row l = button(tr("Load it now"), tr("Load"), [this, name] {
            bootChange({"module", "load", name}, N_("Loading…"));
        });
        l.enabled = idle && !isBlocked;
        now.rows.push_back(l);
    }
    p.groups.push_back(now);
    return p;
}

// ---- the boot menu's items: yours (made in a page of their own) and the system's (read only, copied to edit)
static const char* kItemKinds[] = {"linux", "efi", "firmware", "reboot", "halt"};
static const char* kItemKindNames[] = {N_("A Linux kernel"), N_("Another EFI program"), N_("The firmware settings"),
                                       N_("Restart"),
                                       N_("Shut down")};
static const char* itemIcon(const std::string& kind) {
    return kind == "linux" ? "cpu" : kind == "efi" ? "internaldrive" : kind == "firmware" ? "gearshape.fill"
         : kind == "reboot" ? "arrow.clockwise" : "power";
}
// what a new item is called until it is named
static std::string itemDefaultTitle(const std::string& kind) {
    return kind == "linux" ? tr("Velocity OS (my settings)") : kind == "efi" ? tr("Windows") : kind == "firmware"
        ? tr("Firmware Settings")
         : kind == "reboot" ? tr("Restart") : tr("Shut Down");
}
static std::string itemKindName(const std::string& kind) {
    for (size_t i = 0; i < 5; i++)
        if (kind == kItemKinds[i]) return tr(kItemKindNames[i]);
    return kind;
}

void SystemSettings::editItem(boot::Item it, bool isNew) {
    itemDraft_ = std::move(it);
    itemIsNew_ = isNew;
    push(isNew ? N_("New Boot Item") : N_("Boot Item"), [this] { return bootItemEdit(); });
}

Page SystemSettings::bootItems() {
    const boot::State& st = boot::state();
    const boot::Grub& g = st.grub;
    const bool idle = boot::busy().empty();
    Page p;
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    if (!g.present) {
        Group none;
        none.rows.push_back(value(tr("This computer doesn't start with GRUB"), ""));
        p.groups.push_back(none);
        return p;
    }
    std::string def = g.get("GRUB_DEFAULT", "0");

    // yours
    Group mine{tr("Your Items"), tr("A kernel with parameters of its own, another system, the firmware settings…")};
    for (auto& it : st.items) {
        boot::Item copy = it;
        Row r = link(it.title, [this, copy] { editItem(copy, false); });
        if (it.kind == "linux")
            r.detail = it.a.substr(it.a.rfind('/') + 1) + (it.params.empty() ? "" : " · " + it.params);
        else if (it.kind == "efi") r.detail = it.a;
        else r.detail = itemKindName(it.kind);
        if (r.detail.size() > 70) r.detail = r.detail.substr(0, 67) + "…";
        if (def == it.id) r.trail.push_back("checkmark");
        mine.rows.push_back(withIcon(r, itemIcon(it.kind), cBlue));
    }
    Row add = button(st.items.empty() ? tr("None added") : "", tr("Add an Item…"), [this] {
        boot::Item it;
        it.id = boot::newItemId();
        it.kind = "linux";
        auto ks = boot::kernelFiles();
        if (!ks.empty()) {
            it.a = ks.front();
            it.b = boot::initrdFor(it.a);
        }
        it.params = boot::state().grub.get("GRUB_CMDLINE_LINUX_DEFAULT");
        it.title = itemDefaultTitle("linux");
        editItem(it, true);
    });
    add.enabled = idle;
    mine.rows.push_back(add);
    if (!st.items.empty()) {
        Row place = popup(tr("Place them"), {tr("Before the system's entries"), tr("After the system's entries")},
                          st.itemsFirst ? 0 : 1,
                          [this](int i) { saveItems(boot::state().items, i == 0, N_("Updating the boot menu…")); });
        place.enabled = idle;
        mine.rows.push_back(place);
    }
    p.groups.push_back(mine);

    // the system's
    Group sys{tr("System Entries"), tr("Made again each time the menu is made: copy one to change it.")};
    if (!g.entriesKnown) sys.rows.push_back(value(tr("The menu's entries can be read once Velocity OS is installed with its system files."), ""));
    for (auto& e : g.entries) {
        if (e.id.rfind("velocityos-", 0) == 0) continue;   // yours, above
        if (e.submenu) {
            Row r = value(e.title, tr("Submenu"));
            sys.rows.push_back(withIcon(r, "list.bullet", cGray));
            continue;
        }
        std::string v = e.value;
        Row r = link(e.inside ? "      " + e.title : e.title, [this, v] {
            push(N_("Boot Entry"), [this, v] { return bootEntry(v); });
        });
        if (def == e.value) r.trail.push_back("checkmark");
        sys.rows.push_back(e.inside ? r : withIcon(r, e.kernel.empty() ? "gearshape.fill" : "cpu", cGray));
    }
    p.groups.push_back(sys);

    // how the system lists them
    Group how{tr("How the System Lists Them")};
    Row rec = toggle(tr("Recovery mode entries"), g.get("GRUB_DISABLE_RECOVERY", "false") != "true",
                     [this](bool on) { bootGrub({"DISABLE_RECOVERY", on ? "false" : "true"}); },
                     tr("A way into a root shell for repairs, for each kernel"));
    rec.enabled = idle;
    how.rows.push_back(rec);
    std::string noSub = g.get("GRUB_DISABLE_SUBMENU", "false");
    Row sub = toggle(tr("Older kernels in a submenu"), noSub != "true" && noSub != "y" && noSub != "yes",
                     [this](bool on) { bootGrub({"DISABLE_SUBMENU", on ? "false" : "true"}); },
                     tr("Off: every kernel has an entry in the menu itself"));
    sub.enabled = idle;
    how.rows.push_back(sub);
    std::string dist = g.get("GRUB_DISTRIBUTOR");
    Row name = link(tr("System name"), [this, dist] {
        ask(tr("System Name"), tr("What the system's entries are called in the boot menu (for example: Velocity OS)."),
            tr("Save"), false,
            [this](const std::string& v) { bootGrub({"DISTRIBUTOR", v}); }, dist,
                [](const std::string& v) -> std::string {
                boot::Item t;
                t.kind = "reboot";
                t.title = v;
                std::string why = boot::itemProblem(t);
                return why.empty() ? "" : tr(why.c_str());
            });
    }, dist);
    name.enabled = idle;
    how.rows.push_back(name);
    p.groups.push_back(how);
    return p;
}

Page SystemSettings::bootEntry(const std::string& v) {
    const boot::State& st = boot::state();
    const boot::Grub& g = st.grub;
    const bool idle = boot::busy().empty();
    const boot::Entry* e = nullptr;
    for (auto& x : g.entries)
        if (x.value == v) e = &x;
    Page p;
    if (!e) {
        Group gone;
        gone.rows.push_back(value(tr("This entry isn't in the menu any more"), ""));
        p.groups.push_back(gone);
        return p;
    }
    p.heroTitle = e->title;
    p.heroText = tr("Made by the system: changes to it would be undone the next time the menu is made. Make a copy to change it.");
    p.heroIcon = e->kernel.empty() ? "gearshape.fill" : "cpu";
    p.heroTile = cGray;
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    Group about;
    if (!e->id.empty())
        about.rows.push_back(value(tr("ID"), e->id.size() > 44 ? "…" + e->id.substr(e->id.size() - 42) : e->id));
    if (!e->kernel.empty()) {
        about.rows.push_back(value(tr("Kernel"), e->kernel));
        about.rows.push_back(value(tr("Initramfs"), e->initrd.empty() ? tr("None") : e->initrd));
        Row pr = value(tr("Kernel Parameters"), "");
        pr.detail = e->params.empty() ? tr("None") : e->params;
        about.rows.push_back(pr);
    }
    p.groups.push_back(about);

    Group act;
    bool isDefault = g.get("GRUB_DEFAULT", "0") == e->value;
    Row d = button(isDefault ? tr("Starts by default") : tr("Start it by default"), tr("Use"), [this, v] {
        bootGrub({"DEFAULT", v, "SAVEDEFAULT", "false"});
    });
    d.enabled = idle && !isDefault;
    act.rows.push_back(d);
    if (!e->kernel.empty()) {
        boot::Entry copy = *e;
        Row c = button(tr("Make a copy to change"), tr("Copy…"), [this, copy] {
            boot::Item it = boot::copyOf(copy);
            it.id = boot::newItemId();
            it.title = trf("%1 (copy)", copy.title);
            if (it.title.size() > 200) it.title = it.title.substr(0, 200);
            editItem(it, true);
        });
        c.detail = tr("Starts the same kernel; its name and parameters are yours to change");
        c.enabled = idle;
        act.rows.push_back(c);
    }
    p.groups.push_back(act);
    return p;
}

Page SystemSettings::bootItemEdit() {
    const bool idle = boot::busy().empty();
    boot::Item& it = itemDraft_;
    Page p;
    p.heroTitle = it.title.empty() ? tr("New Boot Item") : it.title;
    p.heroText = itemIsNew_ ? tr("It appears in the boot menu once it is saved.")
        : tr("Changes count once they are saved.");
    p.heroIcon = itemIcon(it.kind);
    p.heroTile = cBlue;
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    auto nameCheck = [](const std::string& v) -> std::string {
        boot::Item t;
        t.kind = "reboot";
        t.title = v;
        std::string why = boot::itemProblem(t);
        return why.empty() ? "" : tr(why.c_str());
    };
    Group what;
    what.rows.push_back(link(tr("Name"), [this, nameCheck] {
        ask(tr("Name"), tr("What the boot menu shows for it."), tr("OK"), false,
            [this](const std::string& v) { itemDraft_.title = v; redraw(); }, itemDraft_.title, nameCheck);
    }, it.title.size() > 40 ? it.title.substr(0, 37) + "…" : it.title));
    std::vector<std::string> kinds;
    int ks = 0;
    for (size_t i = 0; i < 5; i++) {
        kinds.push_back(tr(kItemKindNames[i]));
        if (it.kind == kItemKinds[i]) ks = (int)i;
    }
    what.rows.push_back(popup(tr("It starts"), kinds, ks, [this](int i) {
        boot::Item& d = itemDraft_;
        std::string k = kItemKinds[std::clamp(i, 0, 4)];
        if (k == d.kind) return;
        if (d.title == itemDefaultTitle(d.kind)) d.title = itemDefaultTitle(k);
        d.kind = k;
        d.a = d.b = d.params = "";
        if (k == "linux") {
            auto files = boot::kernelFiles();
            if (!files.empty()) {
                d.a = files.front();
                d.b = boot::initrdFor(d.a);
            }
            d.params = boot::state().grub.get("GRUB_CMDLINE_LINUX_DEFAULT");
        } else if (k == "efi") d.a = "/boot/efi/EFI/Microsoft/Boot/bootmgfw.efi";
        redraw();
    }));
    p.groups.push_back(what);

    if (it.kind == "linux") {
        Group lx{tr("Linux")};
        auto files = boot::kernelFiles();
        if (!it.a.empty() && std::find(files.begin(), files.end(), it.a) == files.end()) files.push_back(it.a);
        std::vector<std::string> names;
        int sel = -1;
        for (size_t i = 0; i < files.size(); i++) {
            std::string n = files[i].substr(files[i].rfind('/') + 1);
            if (n.rfind("vmlinuz-", 0) == 0) n = n.substr(8);
            names.push_back(n);
            if (files[i] == it.a) sel = (int)i;
        }
        if (names.empty()) lx.rows.push_back(value(tr("Kernel"), tr("No kernels found in /boot")));
        else
            lx.rows.push_back(popup(tr("Kernel"), names, std::max(sel, 0), [this, files](int i) {
                if (i < 0 || i >= (int)files.size()) return;
                itemDraft_.a = files[i];
                itemDraft_.b = boot::initrdFor(files[i]);
                redraw();
            }));
        lx.rows.push_back(value(tr("Initramfs"), it.b.empty() ? tr("None") : it.b.substr(it.b.rfind('/') + 1)));
        lx.rows.push_back(link(tr("Kernel Parameters"), [this] {
            ask(tr("Kernel Parameters"),
                tr("What the kernel is told when this item starts it, separated by spaces (for example: nomodeset). Without root=, it starts this system."),
                tr("OK"), false, [this](const std::string& v) { itemDraft_.params = v; redraw(); }, itemDraft_.params,
                [](const std::string& v) -> std::string {
                    boot::Item t;
                    t.kind = "linux";
                    t.title = "x";
                    t.a = "/boot/x";
                    t.params = v;
                    std::string why = boot::itemProblem(t);
                    return why.empty() ? "" : tr(why.c_str());
                });
        }, it.params.empty() ? tr("None") : it.params.size() > 36 ? it.params.substr(0, 33) + "…" : it.params));
        p.groups.push_back(lx);
    } else if (it.kind == "efi") {
        Group efi{tr("EFI Program"), tr("On the EFI system partition, for example /boot/efi/EFI/Microsoft/Boot/bootmgfw.efi for Windows.")};
        efi.rows.push_back(link(tr("Program"), [this] {
            ask(tr("EFI Program"), tr("Its full path, ending in .efi."), tr("OK"), false,
                [this](const std::string& v) { itemDraft_.a = v; redraw(); }, itemDraft_.a,
                    [](const std::string& v) -> std::string {
                    boot::Item t;
                    t.kind = "efi";
                    t.title = "x";
                    t.a = v;
                    std::string why = boot::itemProblem(t);
                    return why.empty() ? "" : tr(why.c_str());
                });
        }, it.a.size() > 40 ? "…" + it.a.substr(it.a.size() - 38) : it.a));
        p.groups.push_back(efi);
    }

    Group save;
    std::string why = boot::itemProblem(it);
    Row s = button(why.empty() ? (itemIsNew_ ? tr("Add it to the boot menu") : tr("Save the changes"))
                   : tr(why.c_str()),
                   itemIsNew_ ? tr("Add") : tr("Save"), [this] {
        std::vector<boot::Item> items = boot::state().items;
        bool found = false;
        for (auto& x : items)
            if (x.id == itemDraft_.id) {
                x = itemDraft_;
                found = true;
            }
        if (!found) items.push_back(itemDraft_);
        saveItems(items, boot::state().itemsFirst, N_("Updating the boot menu…"));
        backToItems();
    });
    bool changed = itemIsNew_;
    for (auto& x : boot::state().items)
        if (x.id == it.id)
            changed = x.kind != it.kind || x.title != it.title || x.a != it.a || x.b != it.b || x.params != it.params;
    s.enabled = idle && why.empty() && changed;
    save.rows.push_back(s);
    p.groups.push_back(save);

    if (!itemIsNew_) {
        const auto& items = boot::state().items;
        int at = -1;
        for (size_t i = 0; i < items.size(); i++)
            if (items[i].id == it.id) at = (int)i;
        Group order;
        if (at >= 0 && items.size() > 1) {
            auto move = [this](int by) {
                std::vector<boot::Item> v = boot::state().items;
                for (size_t i = 0; i < v.size(); i++)
                    if (v[i].id == itemDraft_.id) {
                        size_t j = (size_t)((int)i + by);
                        if (j < v.size()) std::swap(v[i], v[j]);
                        break;
                    }
                saveItems(v, boot::state().itemsFirst, N_("Updating the boot menu…"));
            };
            Row up = button(tr("Move up in the menu"), tr("Move Up"), [move] { move(-1); });
            up.enabled = idle && at > 0;
            order.rows.push_back(up);
            Row down = button(tr("Move down in the menu"), tr("Move Down"), [move] { move(1); });
            down.enabled = idle && at + 1 < (int)items.size();
            order.rows.push_back(down);
        }
        bool isDefault = boot::state().grub.get("GRUB_DEFAULT") == it.id;
        Row d = button(isDefault ? tr("Starts by default") : tr("Start it by default"), tr("Use"), [this] {
            bootGrub({"DEFAULT", itemDraft_.id, "SAVEDEFAULT", "false"});
        });
        d.enabled = idle && !isDefault && at >= 0;
        order.rows.push_back(d);
        Row del = button(tr("Remove it from the boot menu"), tr("Remove…"), [this] {
            confirm(trf("Remove “%1”?", itemDraft_.title),
                    tr("It is taken out of the boot menu. The kernel or program it starts stays."),
                    tr("Remove"), [this] {
                std::vector<boot::Item> v;
                for (auto& x : boot::state().items)
                    if (x.id != itemDraft_.id) v.push_back(x);
                // starting it by default: the first entry instead
                if (boot::state().grub.get("GRUB_DEFAULT") == itemDraft_.id)
                    bootChange({"grub", "DEFAULT", "0", "SAVEDEFAULT", "false"}, N_("Updating the boot menu…"));
                // (one change at a time: the list once that is done)
                std::string id = itemDraft_.id;
                bool first = boot::state().itemsFirst;
                if (boot::busy().empty()) saveItems(v, first, N_("Updating the boot menu…"));
                else pendingItems_ = [this, v, first] { saveItems(v, first, N_("Updating the boot menu…")); };
                backToItems();
            });
        });
        del.danger = true;
        del.enabled = idle && at >= 0;
        order.rows.push_back(del);
        p.groups.push_back(order);
    }
    return p;
}

} // namespace settings
