// System Settings: Notifications, Sound, Focus, Lock Screen, Privacy & Security
#include "settings.h"

namespace settings {

// -------------------------------------------------------- Notifications
Page SystemSettings::notifications() {
    Page p;
    Group g{tr("Notification Center")};
    g.rows.push_back(gsToggle(tr("Show notification banners"), NOTIF, "show-banners"));
    g.rows.push_back(gsToggle(tr("Show previews on the lock screen"), NOTIF, "show-in-lock-screen"));
    p.groups.push_back(g);
    Group a{tr("Application Notifications")};
    for (auto& id : S::notificationApps()) {
        std::string i = id;
        a.rows.push_back(toggle(S::appDisplayName(id), S::notificationsEnabled(id), [i](bool v) {
            S::setNotificationsEnabled(i, v);
        }));
    }
    if (a.rows.empty()) a.rows.push_back(value(tr("No applications have sent notifications"), ""));
    p.groups.push_back(a);
    return p;
}

// --------------------------------------------------------------- Sound
Page SystemSettings::sound() {
    const S::Audio& a = S::audio();
    Page p;
    static std::string outputError, inputError;   // the last pick that failed (a device in use...)

    // Audio Output: what the hardware has (ALSA), whether or not the sound server opened it
    Group o{tr("Audio Output")};
    o.subtitle = outputError;
    if (a.ok) {
        float mx = maxVolume();   // 200% with the switch below on: the slider covers that
        Row ov = slider(tr("Output volume"), std::min(1.f, a.volume / mx), [mx](float v) { S::setVolume(v * mx); },
                        "speaker.fill", "speaker.wave.3.fill");
        if (mx > 1) {
            ov.detail = tr("Up to 200%");
            ov.limit = 0.5f;   // 100%
        }
        o.rows.push_back(ov);
        o.rows.push_back(toggle(tr("Mute"), a.muted, [](bool v) { S::setMuted(v); }));
    }
    for (auto& d : a.alsa) {
        S::AlsaOutput copy = d;
        Row r = check(tr(d.name), d.active, [this, copy] {
            std::string err;
            if (S::setAlsaOutput(copy, &err)) {
                outputError.clear();
                settings().setStr("sound.output", copy.pcm);   // the shell reopens it after a restart
                saveSettings();
            } else {
                outputError = err;
            }
        });
        r.detail = !d.plugged ? tr("Not connected") : !d.detail.empty() ? d.detail : d.sink.empty() ? d.pcm : "";
        r.enabled = d.plugged && a.ok;
        r.icon = d.kind == S::AlsaOutput::Headphones ? "headphones" : d.kind == S::AlsaOutput::Hdmi ? "tv"
               : d.kind == S::AlsaOutput::Usb ? "hifispeaker.fill" : "speaker.wave.3.fill";
        r.tile = d.active ? cPink : cGray;
        o.rows.push_back(r);
    }
    // the server's other outputs: Bluetooth, network, virtual
    for (auto& d : a.outputs) {
        if (d.name == "auto_null" || d.alsaCard >= 0 || !d.alsaPath.empty()) continue;
        bool alsaKnown = false;
        for (auto& x : a.alsa) alsaKnown = alsaKnown || x.sink == d.name;
        if (alsaKnown) continue;
        std::string n = d.name;
        Row r = check(d.description, d.isDefault, [this, n] {
            S::setDefaultOutput(n);
            outputError.clear();
            settings().setStr("sound.output", "");
            saveSettings();
        });
        r.icon = n.find("bluez") != std::string::npos ? "earbuds" : "hifispeaker.fill";
        r.tile = d.isDefault ? cPink : cGray;
        o.rows.push_back(r);
    }
    if (a.alsa.empty() && o.rows.size() <= 2) o.rows.push_back(value(tr("Output"), tr("No sound cards found (ALSA)")));
    if (!a.ok)
        o.rows.push_back(value(tr("Sound server"),
                               tr("Not running (PipeWire or PulseAudio): outputs can't be switched")));
    p.groups.push_back(o);

    // Audio Input: the microphones ALSA has (built-in, the mic / headset jack, USB), then the server's others
    Group i{tr("Audio Input")};
    i.subtitle = inputError;
    if (a.ok) {
        i.rows.push_back(slider(tr("Input volume"), a.inputVolume, [](float v) { S::setInputVolume(v); },
                                "microphone.fill", "microphone.fill"));
        i.rows.push_back(toggle(tr("Mute input"), a.inputMuted, [](bool v) { S::setInputMuted(v); }));
    }
    for (auto& d : a.alsaIn) {
        S::AlsaInput copy = d;
        Row r = check(tr(d.name), d.active, [this, copy] {
            std::string err;
            if (S::setAlsaInput(copy, &err)) {
                inputError.clear();
                settings().setStr("sound.input", copy.pcm);   // the shell reopens it after a restart
                saveSettings();
            } else {
                inputError = err;
            }
        });
        r.detail = !d.plugged ? tr("Not connected") : !d.detail.empty() ? d.detail : d.sink.empty() ? d.pcm : "";
        r.enabled = d.plugged && a.ok;
        r.icon = d.kind == S::AlsaOutput::MicJack ? "headset" : "microphone.fill";
        r.tile = d.active ? cOrange : cGray;
        i.rows.push_back(r);
    }
    for (auto& d : a.inputs) {   // Bluetooth headsets, network and virtual sources
        if (d.alsaCard >= 0 || !d.alsaPath.empty()) continue;
        bool alsaKnown = false;
        for (auto& x : a.alsaIn) alsaKnown = alsaKnown || x.sink == d.name;
        if (alsaKnown) continue;
        std::string n = d.name;
        Row r = check(d.description, d.isDefault, [this, n] {
            S::setDefaultInput(n);
            inputError.clear();
            settings().setStr("sound.input", "");
            saveSettings();
        });
        r.icon = n.find("bluez") != std::string::npos ? "earbuds" : "microphone.fill";
        r.tile = d.isDefault ? cOrange : cGray;
        i.rows.push_back(r);
    }
    if (a.alsaIn.empty() && i.rows.size() <= 2) i.rows.push_back(value(tr("Input"), tr("No microphones found (ALSA)")));
    p.groups.push_back(i);
    if (!a.ok) return p;

    Group s{tr("Sound Effects")};
    s.rows.push_back(gsToggle(tr("Play user interface sound effects"), SOUND, "event-sounds"));
    s.rows.push_back(gsToggle(tr("Play feedback when volume is changed"), SOUND, "input-feedback-sounds"));
    s.rows.push_back(toggle(tr("Allow volume above 100%"), settings().flag("sound.overamplify"), [this](bool on) {
        if (!on) {
            setOveramplify(false);
            return;
        }
        confirm(tr("Allow volume above 100%?"),
                tr("The volume can then go up to 200%. Above 100% the sound is boosted in software: it can distort, "
                   "damage your speakers and harm your hearing, above all with headphones. Lower the volume before you "
                   "go past 100%."),
                tr("Allow"), [this] { setOveramplify(true); });
    }, tr("Up to 200%. Sound may distort and can harm your hearing.")));
    p.groups.push_back(s);
    return p;
}

// --------------------------------------------------------------- Focus
Page SystemSettings::focus() {
    Page p;
    p.heroTitle = tr("Focus");
    p.heroText = tr("Focus lets you silence notifications. Turn it on when you need to concentrate or step away.");
    p.heroIcon = "moon.fill";
    p.heroTile = cIndigo;
    bool dnd = !S::gsBool(NOTIF, "show-banners", true);
    Group g;
    g.rows.push_back(withIcon(toggle(tr("Do Not Disturb"), dnd, [this](bool v) {
        S::gsSetBool(NOTIF, "show-banners", !v);
        settings().set("focus", v ? 1 : 0);   // the shell's Control Center
        saveSettings();
    }, tr("Silences notification banners on this computer")), "moon.fill", cIndigo));
    p.groups.push_back(g);
    Group o;
    o.rows.push_back(gsToggle(tr("Show notifications on the lock screen"), NOTIF, "show-in-lock-screen"));
    p.groups.push_back(o);
    return p;
}

// --------------------------------------------------------- Lock Screen
Page SystemSettings::lockScreen() {
    Page p;
    Group g;
    g.rows.push_back(gsIntChoice(tr("Turn display off when inactive"), "org.gnome.desktop.session", "idle-delay",
                                 {{60, minutes(1)}, {120, minutes(2)}, {300, minutes(5)}, {600, minutes(10)},
                                  {900, minutes(15)}, {1800, minutes(30)}, {3600, hours(1)}, {0, tr("Never")}}));
    g.rows.push_back(gsIntChoice(tr("Sleep on power adapter when inactive"), POWER, "sleep-inactive-ac-timeout",
                                 {{900, minutes(15)}, {1200, minutes(20)}, {1800, minutes(30)}, {3600, hours(1)},
                                  {7200, hours(2)}, {0, tr("Never")}}));
    p.groups.push_back(g);
    Group l;
    l.rows.push_back(gsToggle(tr("Lock the screen when the display turns off"), SAVER, "lock-enabled"));
    l.rows.push_back(gsIntChoice(tr("Require password after the display turns off"), SAVER, "lock-delay",
                                 {{0, tr("Immediately")}, {30, seconds(30)}, {60, minutes(1)}, {300, minutes(5)},
                                  {900, minutes(15)}, {3600, hours(1)}}));
    l.rows.push_back(gsToggle(tr("Show notifications on the lock screen"), NOTIF, "show-in-lock-screen"));
    p.groups.push_back(l);
    Group u{tr("Login Window")};
    u.rows.push_back(gsToggle(tr("Allow switching users"), LOCK, "disable-user-switching", true));
    u.rows.push_back(gsToggle(tr("Allow logging out"), LOCK, "disable-log-out", true));
    u.rows.push_back(gsToggle(tr("Allow locking the screen"), LOCK, "disable-lock-screen", true));
    p.groups.push_back(u);
    return p;
}

// ---------------------------------------------------- Privacy & Security
Page SystemSettings::privacy() {
    Page p;
    Group g{tr("Privacy")};
    g.rows.push_back(withIcon(gsToggle(tr("Location Services"), "org.gnome.system.location", "enabled", false,
                                       tr("Apps may use your approximate location")), "location.fill", cBlue));
    g.rows.push_back(withIcon(gsToggle(tr("Camera"), PRIV, "disable-camera", true, tr("Allow apps to use the camera")),
                              "camera.fill", cGray));
    g.rows.push_back(withIcon(gsToggle(tr("Microphone"), PRIV, "disable-microphone", true,
                                       tr("Allow apps to use the microphone")),
                              "microphone.fill", cOrange));
    g.rows.push_back(withIcon(gsToggle(tr("Recent files"), PRIV, "remember-recent-files", false,
                                       tr("Remember recently used files")),
                              "clock.fill", cBlue));
    g.rows.push_back(withIcon(gsToggle(tr("Report technical problems"), PRIV, "report-technical-problems"),
                              "exclamationmark.bubble.fill", cGray));
    p.groups.push_back(g);

    // what was allowed in the "Allow … ?" dialogs
    Group a{tr("Allowed Access"), tr("Apps ask before they use these. Change your answers here.")};
    for (const auto& k : appaccess::kinds()) {
        auto gs = appaccess::grantsFor(k);
        int on = 0;
        for (auto& x : gs) on += x.allowed();
        std::string v = gs.empty() ? tr("None") : trf("%1 of %2", on, gs.size());
        a.rows.push_back(withIcon(link(tr(k.label), [this, k] { push(k.label, [this, k] { return accessPage(k); }); },
                                       v), k.symbol, accessTint(k.id)));
    }
    int disks = 0;
    for (auto& e : sphere::perms::load()) disks += e.kind == "disk" && e.allow;
    a.rows.push_back(withIcon(link(tr("Disks"), [this] { push(N_("Disks"), [this] { return disksPage(); }); },
                                   settings().flag("disks.allowAll") ? tr("Always allowed") : disks
                                       ? trf("%1 allowed", disks) : tr("Ask")),
                              "externaldrive", cGray));
    p.groups.push_back(a);
    Group s{tr("Security")};
    s.rows.push_back(gsToggle(tr("Protect against unknown USB devices"), PRIV, "usb-protection", false,
                              tr("Block new USB devices while the screen is locked")));
    s.rows.push_back(gsToggle(tr("Hide identity on the lock screen"), PRIV, "hide-identity"));
    static const std::string sb = sysinfo::runCommand("/", "mokutil --sb-state 2>/dev/null");
    s.rows.push_back(value(tr("Secure Boot"), sb.find("enabled") != std::string::npos ? tr("On")
                                            : sb.find("disabled") != std::string::npos ? tr("Off") : tr("Unknown")));
    static const bool fw = serviceActive("ufw") || serviceActive("firewalld");
    s.rows.push_back(value(tr("Firewall"), fw ? tr("Active") : tr("Inactive")));
    p.groups.push_back(s);
    Group t{tr("Trash and Temporary Files")};
    t.rows.push_back(gsToggle(tr("Empty Trash automatically"), PRIV, "remove-old-trash-files"));
    t.rows.push_back(gsToggle(tr("Remove old temporary files"), PRIV, "remove-old-temp-files"));
    t.rows.push_back(gsIntChoice(tr("Remove files older than"), PRIV, "old-files-age",
                                 {{1, days(1)}, {7, days(7)}, {14, days(14)}, {30, days(30)}}));
    p.groups.push_back(t);
    return p;
}

// an app by its id ("com.google.Chrome"): its name and icon file, from its desktop entry (even one
// Launchpad doesn't show)
static std::pair<std::string, std::string> appLook(const std::string& id) {
    for (auto& app : sphere::apps::all())
        if (app.id == id + ".desktop") return {app.name, app.iconPath};
    std::string name = id, icon;
    if (GDesktopAppInfo* d = g_desktop_app_info_new((id + ".desktop").c_str())) {
        name = g_app_info_get_name(G_APP_INFO(d));
        if (GIcon* gi = g_app_info_get_icon(G_APP_INFO(d))) {
            if (G_IS_THEMED_ICON(gi)) {
                const gchar* const* names = g_themed_icon_get_names(G_THEMED_ICON(gi));
                if (names && names[0]) icon = sphere::apps::findIcon(names[0]);
            } else if (G_IS_FILE_ICON(gi)) {
                if (gchar* p = g_file_get_path(g_file_icon_get_file(G_FILE_ICON(gi)))) { icon = p; g_free(p); }
            }
        }
        g_object_unref(d);
    }
    return {name, icon};
}

// one kind of access: every app that asked, on or off
Page SystemSettings::accessPage(const appaccess::Kind& k) {
    Page p;
    p.heroTitle = tr(k.label);
    p.heroIcon = k.symbol;
    p.heroTile = accessTint(k.id);
    p.heroText = tr("Apps that asked to use this. An app that is switched off is told no without asking again.");
    Group g;
    auto gs = appaccess::grantsFor(k);
    std::string err = appaccess::error();
    for (auto& x : gs) {
        auto [name, icon] = appLook(x.app);
        Row r = toggle(name, x.allowed(), [x](bool v) { appaccess::set(x, v); });
        if (name != x.app) r.detail = x.app;
        r.image = icon;
        r.icon = "@app";
        g.rows.push_back(r);
    }
    if (gs.empty()) g.rows.push_back(value(err.empty() ? tr("No apps have asked yet") : err, ""));
    p.groups.push_back(g);
    if (!gs.empty()) {
        Group r;
        r.rows.push_back(button(tr("Ask again"), tr("Reset"), [k] {
            for (auto& x : appaccess::grantsFor(k)) appaccess::remove(x);
        }));
        r.rows.back().detail = tr("Forget every answer: apps ask the next time they need it");
        p.groups.push_back(r);
    }
    return p;
}

// disks (USB sticks, SD cards) open only once allowed (velocity-shell asks)
Page SystemSettings::disksPage() {
    Page p;
    Group g;
    g.rows.push_back(toggle(tr("Ask before opening new disks"), !settings().flag("disks.allowAll"), [this](bool v) {
        settings().set("disks.allowAll", v ? 0 : 1);
        saveSettings();
    }, tr("A disk you plug in opens only after you allow it")));
    p.groups.push_back(g);
    Group d{tr("Allowed Disks")};
    for (auto& e : sphere::perms::load()) {
        if (e.kind != "disk" || !e.allow) continue;
        std::string id = e.id;
        Row r = button(e.label.empty() ? id : e.label, tr("Forget"), [id] { sphere::perms::forget("disk", id); });
        r.detail = id;
        r.icon = "externaldrive";
        r.tile = cGray;
        d.rows.push_back(r);
    }
    if (d.rows.empty()) d.rows.push_back(value(tr("No disks yet"), ""));
    p.groups.push_back(d);
    return p;
}

} // namespace settings
