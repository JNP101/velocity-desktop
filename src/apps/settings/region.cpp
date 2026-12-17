// System Settings: Language & Region, input sources, Date & Time
#include "settings.h"

namespace settings {

void SystemSettings::setLanguage(const std::string& code) {
    settings().setStr("language", code);   // "" (follow the system), or i18n::code(): "en", "th", "vi", ...
    saveSettings();                        // the shell tells the other apps; not this one
    if (i18n::reload()) languageChanged();
    redraw();
}

Page SystemSettings::language() {
    const S::Machine& m = S::machine();
    Page p;
    Group g{tr("Preferred Languages"), tr("The language of menus, dialogs and apps.")};
    // each language by its own name, whatever the language of the moment
    std::string cur = i18n::setting();
    i18n::Lang curLang = i18n::Lang::En;
    bool chosen = !cur.empty() && i18n::parse(cur, &curLang);
    std::vector<std::string> names = {tr("Automatic")};
    for (int l = 0; l < i18n::kLangCount; l++) names.push_back(i18n::nativeName((i18n::Lang)l));
    int sel = chosen ? 1 + (int)curLang : 0;
    Row lr = withIcon(popup(tr("Language"), names, sel,
                            [this](int i) {
                                i = std::clamp(i, 0, i18n::kLangCount);
                                setLanguage(i == 0 ? "" : i18n::code((i18n::Lang)(i - 1)));
                            }),
                      "globe", cBlue);
    lr.detail = sel == 0 ? trf("Automatic: the system's language (%1)", i18n::nativeName(i18n::lang())) : "";
    g.rows.push_back(lr);
    const char* lang = getenv("LANG");
    g.rows.push_back(value(tr("System language"), m.locale.empty() ? (lang ? lang : "C") : m.locale));
    // apps from outside Velocity OS take the language at login (the session sets LANGUAGE, LC_MESSAGES)
    if (!cur.empty()) {
        std::string loc = i18n::locale(curLang);
        if (!kbd::localeInstalled(loc)) {
            Row in = button(trf("%1 isn't installed for other apps", i18n::nativeName(curLang)),
                            installingLocale_ ? tr("Installing…") : tr("Install…"), [this, loc] {
                installingLocale_ = true;
                redraw();
                kbd::installLocale(loc, [this](bool ok) {
                    installingLocale_ = false;
                    if (!ok) alert(tr("Couldn't install the language"),
                                   tr("Generating the locale needs an administrator's password."));
                    redraw();
                });
            });
            in.detail = tr("Velocity OS's own apps use it already. Other apps need its locale (locale-gen).");
            in.enabled = !installingLocale_;
            g.rows.push_back(withIcon(in, "exclamationmark.triangle.fill", cOrange));
        }
    }
    g.subtitle = tr("The language of menus, dialogs and apps. Velocity OS's apps change at once; other apps after you log out and back in.");
    p.groups.push_back(g);
    Group r{tr("Region"), tr("The formats of dates, times, numbers and money, and the units apps use.")};
    std::string region = kbd::region();
    r.rows.push_back(withIcon(link(tr("Region"), [this] { push(N_("Region"), [this] { return regionPicker(); }); },
                                   region.empty() ? tr("Automatic") : kbd::regionName(region)),
                              "globe.asia.australia.fill", cBlue));
    r.rows.push_back(link(tr("Time zone"), [this] { push(N_("Time Zone"), [this] { return timezonePicker(); }); },
                          m.timezone));
    r.rows.push_back(gsEnum(tr("Time format"), IFACE, "clock-format",
                            {{"24h", tr("24-Hour")}, {"12h", tr("12-Hour")}}));
    time_t t = time(nullptr);
    tm now{};
    localtime_r(&t, &now);
    Row df = value(tr("Date format"), i18n::strftime(tr("%A, %B %-d, %Y"), now));
    df.detail = i18n::strftime(tr("%b %-d, %Y"), now) + "  " + clockTime(now);
    r.rows.push_back(df);
    p.groups.push_back(r);
    if (!region.empty()) {   // the region's own formats, as apps show them
        Group f{tr("Region formats"), tr("Apps outside Velocity OS use these after you log out and back in.")};
        if (!kbd::localeInstalled(region)) {
            Row in = button(tr("Not installed on this computer"),
                            installingLocale_ ? tr("Installing…") : tr("Install…"), [this, region] {
                installingLocale_ = true;
                redraw();
                kbd::installLocale(region, [this](bool ok) {
                    installingLocale_ = false;
                    if (!ok) alert(tr("Couldn't install the region's formats"),
                                   tr("Generating the locale needs an administrator's password."));
                    redraw();
                });
            });
            in.detail = tr("Its formats need to be generated (locale-gen) before apps can use them.");
            in.enabled = !installingLocale_;
            f.rows.push_back(withIcon(in, "exclamationmark.triangle.fill", cOrange));
        } else {
            kbd::Formats x = kbd::formats(region);
            f.rows.push_back(value(tr("Date"), x.longDate));
            Row sd = value(tr("Short date"), x.date);
            f.rows.push_back(sd);
            f.rows.push_back(value(tr("Time"), x.time));
            f.rows.push_back(value(tr("Numbers"), x.number));
            f.rows.push_back(value(tr("Currency"), x.currency));
            f.rows.push_back(value(tr("Measurement units"), x.metric ? tr("Metric") : tr("US")));
            tm d{};
            d.tm_wday = x.firstDay;
            f.rows.push_back(value(tr("First day of week"), i18n::strftime("%A", d)));
        }
        p.groups.push_back(f);
    }
    p.groups.push_back(inputSourcesGroup());
    return p;
}

// ------------------------------------------------------- input sources
void SystemSettings::setSources(const std::vector<kbd::Source>& s) {
    kbd::setSources(s);
    kbd::apply();   // the running compositor types with them at once
    redraw();
}

Group SystemSettings::inputSourcesGroup() {
    Group k{tr("Input Sources"), tr("Switch between them in the menu bar or with a shortcut.")};
    auto src = kbd::sources();
    int xkbCount = 0;
    for (auto& s : src) xkbCount += s.first == "xkb";
    for (size_t i = 0; i < src.size(); i++) {
        const auto [type, id] = src[i];
        std::string name = type == "xkb" ? kbd::layoutName(id) : id;
        Row r = button(name, tr("Remove"), [this, i] {
            auto s = kbd::sources();
            if (i < s.size()) s.erase(s.begin() + (long)i);
            setSources(s);
        });
        if (src.size() == 1) r = value(name, "");   // one is always left: nothing to remove
        std::string badge;
        if (type == "xkb") {
            if (const kbd::Layout* l = kbd::findLayout(id)) {
                if (!l->languages.empty()) r.detail = kbd::languageName(l->languages[0]);
                badge = l->shortName;
            }
        } else {
            r.detail = trf("Input method (%1)", type);
        }
        if (i == 0) r.detail += std::string(r.detail.empty() ? "" : " · ") + tr("Used first");
        r = withIcon(r, "keyboard.fill", cGray);
        k.rows.push_back(r);
    }
    k.rows.push_back(withIcon(link(tr("Add Input Source…"), [this] {
        push(N_("Add Input Source"), [this] { return addSourceLanguages(); });
    }),
                              "plus", cBlue));
    if (xkbCount >= 2) {
        const auto& ch = kbd::switchChoices();
        std::vector<std::string> labels;
        int sel = 0;
        std::string cur = kbd::switchOption();
        for (size_t i = 0; i < ch.size(); i++) {
            labels.push_back(tr(ch[i].label));
            if (cur == ch[i].option) sel = (int)i;
        }
        k.rows.push_back(withIcon(popup(tr("Switch input sources with"), labels, sel, [](int i) {
                                      const auto& ch = kbd::switchChoices();
                                      if (i < 0 || i >= (int)ch.size()) return;
                                      kbd::setSwitchOption(ch[i].option);
                                      kbd::apply();
                                  }),
                                  "globe", cGray));
    }
    return k;
}

Page SystemSettings::addSourceLanguages() {
    Page p;
    auto langs = kbd::layoutLanguages();
    // first: the languages of the interface and the region, and English
    static const char* iso3[i18n::kLangCount] = {"eng", "tha", "vie", "zho", "jpn"};
    std::vector<std::string> want = {iso3[(int)i18n::lang()], "eng", "tha"};
    std::string reg = kbd::region();
    if (!reg.empty()) {
        std::string l2 = reg.substr(0, reg.find('_'));
        for (auto& l : langs)
            if (kbd::languageName(l2) == l.name) want.insert(want.begin(), l.code);
    }
    Group sug{tr("Suggested")};
    std::vector<std::string> shown;
    for (auto& code : want) {
        if (std::find(shown.begin(), shown.end(), code) != shown.end()) continue;
        for (auto& l : langs)
            if (l.code == code) {
                std::string c = l.code, n = l.name;
                sug.rows.push_back(link(n, [this, c, n] { push(n, [this, c] { return addSourceLayouts(c); }, true); }));
                shown.push_back(code);
            }
    }
    if (!sug.rows.empty()) p.groups.push_back(sug);
    Group all{tr("All Languages")};
    for (auto& l : langs) {
        std::string c = l.code, n = l.name;
        all.rows.push_back(link(n, [this, c, n] { push(n, [this, c] { return addSourceLayouts(c); }, true); }));
    }
    p.groups.push_back(all);
    return p;
}

Page SystemSettings::addSourceLayouts(const std::string& lang) {
    Page p;
    Group g{"", tr("Choose a layout. The variants type some characters on other keys.")};
    auto have = kbd::sources();
    for (const kbd::Layout* l : kbd::layoutsFor(lang)) {
        std::string id = l->id;
        bool added = std::find(have.begin(), have.end(), kbd::Source{"xkb", id}) != have.end();
        Row r = check(l->name, added, [this, id] {
            auto s = kbd::sources();
            if (std::find(s.begin(), s.end(), kbd::Source{"xkb", id}) == s.end()) s.push_back({"xkb", id});
            setSources(s);
            back();   // the layouts, then the languages
            back();
        });
        r.enabled = !added;
        r.detail = id.find('+') == std::string::npos ? "" : id;
        g.rows.push_back(r);
    }
    p.groups.push_back(g);
    return p;
}

Page SystemSettings::regionPicker() {
    Page p;
    std::string cur = kbd::region();
    auto pick = [this](const std::string& loc) {
        return [this, loc] {
            kbd::setRegion(loc);
            back();
        };
    };
    Group a;
    a.rows.push_back(check(tr("Automatic"), cur.empty(), pick("")));
    a.rows.back().detail = tr("The formats of the system's language");
    p.groups.push_back(a);
    Group inst{tr("On This Computer")}, other{tr("Other Regions"), tr("Their formats need to be generated first: after you choose one, Language & Region offers to, with an administrator's password.")};
    for (const kbd::Region& r : kbd::regions()) {
        auto norm = [](std::string x) {   // th_TH.UTF-8 = th_TH.utf8
            std::string o;
            for (char c : x)
                if (c != '-') o += (char)tolower((unsigned char)c);
            return o;
        };
        Row row = check(r.name, !cur.empty() && norm(cur) == norm(r.locale), pick(r.locale));
        row.detail = r.locale;
        (r.installed ? inst : other).rows.push_back(row);
    }
    if (!inst.rows.empty()) p.groups.push_back(inst);
    p.groups.push_back(other);
    return p;
}

Page SystemSettings::dateTime() {
    const S::Machine& m = S::machine();
    Page p;
    Group g;
    time_t t = time(nullptr);
    tm now{};
    localtime_r(&t, &now);
    std::string when = i18n::strftime(clock12() ? tr("%b %-d, %Y at %-I:%M %p") : tr("%b %-d, %Y at %H:%M"), now);
    Row ntp = toggle(tr("Set time and date automatically"), m.ntp, [](bool v) { S::setNtp(v); },
                     tr("Synchronized with network time (NTP)"));
    ntp.enabled = m.canNtp;
    g.rows.push_back(ntp);
    g.rows.push_back(value(tr("Date and time"), when));
    p.groups.push_back(g);
    Group z;
    z.rows.push_back(gsToggle(tr("Set time zone automatically"), "org.gnome.desktop.datetime", "automatic-timezone",
                              false,
                              tr("Uses your current location")));
    z.rows.push_back(link(tr("Time zone"), [this] { push(N_("Time Zone"), [this] { return timezonePicker(); }); },
                          m.timezone));
    p.groups.push_back(z);
    Group c{tr("Clock")};
    c.rows.push_back(gsEnum(tr("Time format"), IFACE, "clock-format",
                            {{"24h", tr("24-Hour")}, {"12h", tr("12-Hour")}}));
    c.rows.push_back(gsToggle(tr("Show the day of the week"), IFACE, "clock-show-weekday"));
    c.rows.push_back(gsToggle(tr("Show the date"), IFACE, "clock-show-date"));
    c.rows.push_back(gsToggle(tr("Display the time with seconds"), IFACE, "clock-show-seconds"));
    p.groups.push_back(c);
    return p;
}

Page SystemSettings::timezonePicker() {
    static const std::vector<std::string> all = S::timezones();
    Page p;
    std::string cur = S::machine().timezone;
    std::map<std::string, Group> regions;
    for (auto& tz : all) {
        auto slash = tz.find('/');
        std::string region = slash == std::string::npos ? "" : tz.substr(0, slash);   // "": UTC, GMT... last
        std::string city = slash == std::string::npos ? tz : tz.substr(slash + 1);
        for (auto& ch : city) if (ch == '_') ch = ' ';
        Group& g = regions[region];
        g.title = region.empty() ? trc("time zones", "Other") : region;
        g.rows.push_back(check(city, tz == cur, [this, tz] {
            S::setTimezone(tz);
            back();
        }));
    }
    std::string curRegion = cur.substr(0, cur.find('/'));
    if (regions.count(curRegion)) p.groups.push_back(regions[curRegion]);   // current region first
    for (auto& [k, g] : regions)
        if (k != curRegion && !k.empty()) p.groups.push_back(g);
    if (regions.count("") && !curRegion.empty()) p.groups.push_back(regions[""]);
    return p;
}

} // namespace settings
