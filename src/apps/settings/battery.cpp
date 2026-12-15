// System Settings: Battery (its level, the usage charts, power modes)
#include "settings.h"

namespace settings {

// ------------------------------------------------------------- Battery
// "6 h 40 min", "45 min", "3 h"
static std::string span(int64_t sec) {
    int64_t m = (sec + 30) / 60, h = m / 60;
    m %= 60;
    if (h == 0) return trf("%1 min", m);
    if (m == 0) return trf("%1 h", h);
    return trf("%1 h %2 min", h, m);
}
static std::string clockAt(int64_t t, const char* pattern = "%H:%M") {
    time_t tt = (time_t)t;
    std::tm lt{};
    localtime_r(&tt, &lt);
    return i18n::strftime(pattern, lt);
}
static int64_t localMidnight(int64_t t) {
    time_t tt = (time_t)t;
    std::tm lt{};
    localtime_r(&tt, &lt);
    lt.tm_hour = lt.tm_min = lt.tm_sec = 0;
    lt.tm_isdst = -1;
    return (int64_t)mktime(&lt);
}
// a battery level's colour: red at 10 % and under, orange to 20 %, else green
static Color levelColor(float v) { return v <= 10 ? cRed : v <= 20 ? cOrange : cGreen; }

// a bar chart in a Settings box: bars from the bottom, a dashed grid with its labels on the right,
// times along the bottom; a band under the bars marks spans (charging), and the bar under the pointer
// shows its tooltip above the chart
struct BarChart {
    std::string id, title, legend;      // legend: what the band means ("" = no band)
    std::vector<float> v;               // < 0: no data
    std::vector<Color> col;
    std::vector<bool> band;
    std::vector<std::string> tip;
    float max = 100;
    std::vector<std::pair<float, std::string>> grid;     // fraction of max, label
    std::vector<std::pair<int, std::string>> ticks;      // bar index, label (centred under it)
    bool valueOnTop = false;            // the value above each bar (a week's days)
    std::vector<std::string> top;
    std::vector<bool> strong;           // labels in the ink (today)
};

Row SystemSettings::barChart(BarChart c) {
    Row row;
    row.kind = Kind::Custom;
    const float plotH = c.valueOnTop ? 118 : 104;
    row.height = 30 + 24 + plotH + 22 + 10;
    row.custom = [this, c, plotH](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.column().align(YGAlignStretch).pad(14, 0).padEdge(YGEdgeTop, 12).padEdge(YGEdgeBottom, 10);
        ui::Node& head = L.box().row().h(18).align(YGAlignCenter).gap(6);
        head.add(L.label(c.title, Semibold, 13, kInk).grow().shrink(1));
        if (!c.legend.empty()) {
            ui::Node& dot = L.box().size(10, 4);
            dot.onPaint([&R](const Rect& f) { R.rect(f, 2, cGreen); });
            head.add(dot);
            head.add(L.label(c.legend, Regular, 11, kInk2));
        }
        n.add(head);
        // the plot: one hit box per bar (the tooltip), the axis labels in its padding
        const float axisW = c.grid.empty() ? 0 : 38, tipH = 24, labH = 22;
        const size_t count = c.v.size();
        ui::Node& plot = L.box().row().h(tipH + plotH + labH).margin(YGEdgeTop, 2)
                             .padEdge(YGEdgeTop, tipH).padEdge(YGEdgeBottom, labH).padEdge(YGEdgeRight, axisW);
        for (size_t i = 0; i < count; i++) plot.add(L.box().grow().hit("bar:" + c.id + ":" + std::to_string(i)));
        std::string pre = "bar:" + c.id + ":";
        std::string hv = hover();
        int hot = hv.rfind(pre, 0) == 0 ? std::atoi(hv.c_str() + pre.size()) : -1;
        plot.onPaint([this, &R, c, axisW, tipH, labH, count, hot](const Rect& f) {
            Rect pr{f.x, f.y + tipH, f.w - axisW, f.h - tipH - labH};
            const float bandH = c.legend.empty() ? 0 : 4;
            Rect bars{pr.x, pr.y, pr.w, pr.h - bandH - (bandH ? 3 : 0)};
            // the grid: dashed lines, the labels right of them
            for (auto& [g, label] : c.grid) {
                float y = std::round(bars.bottom() - bars.h * g) - 0.5f;
                for (float x = pr.x; x < pr.right(); x += 6)
                    R.rect({x, y, std::min(3.f, pr.right() - x), 1}, 0, fg(g == 0 ? 0.16f : 0.09f));
                ts().drawIn(R, Regular, 10, {pr.right() + 6, y - 7, axisW - 6, 14}, label, fg(0.42f), 0);
            }
            float slot = count ? pr.w / count : pr.w;
            float gapW = count > 40 ? std::max(1.f, slot * 0.22f) : slot * 0.38f;
            float bw = std::max(1.f, slot - gapW), rad = std::min(bw / 2, count > 40 ? 1.5f : 5.f);
            for (size_t i = 0; i < count; i++) {
                float x = pr.x + slot * i + gapW / 2;
                if (bandH && i < c.band.size() && c.band[i]) {
                    bool prev = i > 0 && c.band[i - 1], next = i + 1 < count && c.band[i + 1];
                    float bx = pr.x + slot * i - (prev ? 0.5f : -gapW / 2),
                        bx2 = pr.x + slot * (i + 1) + (next ? 0.5f : -gapW / 2);
                    R.rect({bx, pr.bottom() - bandH, bx2 - bx, bandH}, (prev || next) ? 0 : 2,
                           Color{cGreen.r, cGreen.g, cGreen.b, 0.85f});
                    if (!prev) R.rect({bx, pr.bottom() - bandH, 2, bandH}, 1, cGreen);
                }
                float v = c.v[i];
                if (v < 0) continue;
                float h = std::max(v > 0 ? 2.f : 0.f, bars.h * std::min(1.f, v / c.max));
                if (h <= 0) continue;
                Color cc = i < c.col.size() ? c.col[i] : cGreen;
                bool lit = (int)i == hot;
                float k = hot < 0 || lit ? 1.f : 0.62f;
                Color top = lighter(lighter(cc)), bot = cc;
                top.a *= k; bot.a *= k;
                R.rectGradient({x, bars.bottom() - h, bw, h}, rad, top, bot);
                if (c.valueOnTop && i < c.top.size())
                    ts().drawIn(R, Medium, 10.5f, {x - 12, bars.bottom() - h - 16, bw + 24, 14}, c.top[i],
                                fg(lit || hot < 0 ? 0.7f : 0.4f), 1);
            }
            // the times (or days) under the bars
            for (auto& [i, label] : c.ticks) {
                float cx = pr.x + slot * (i + 0.5f);
                bool strong = (size_t)i < c.strong.size() && c.strong[i];
                float lw = ts().measure(Regular, 10.5f, label) + 4, lx = std::clamp(cx - lw / 2, f.x, pr.right() - lw);
                ts().drawIn(R, strong ? Semibold : Regular, 10.5f, {lx, pr.bottom() + 6, lw, 14}, label,
                            strong ? kInk : fg(0.45f), 1);
            }
            // the pointer's bar: a line down to it and its tooltip above the chart
            if (hot >= 0 && (size_t)hot < count && (size_t)hot < c.tip.size() && !c.tip[hot].empty()) {
                float cx = pr.x + slot * (hot + 0.5f);
                if (count > 40) R.rect({cx - 0.5f, f.y + tipH - 4, 1, pr.h + 4}, 0, fg(0.25f));
                float tw = ts().measure(Medium, 11, c.tip[hot]) + 18;
                Rect tipR{std::clamp(cx - tw / 2, f.x, f.right() - tw), f.y + 1, tw, 20};
                R.shadow(tipR, 10, 8, Color::black(isDark() ? 0.5f : 0.14f));
                R.rect(tipR, 10, isDark() ? Color::rgb(70, 70, 76) : Color::white());
                R.rectBorder(tipR, 10, Color::black(0), 0.5f, fg(0.12f));
                ts().drawIn(R, Medium, 11, tipR.inset(9, 3), c.tip[hot], kInk, 1);
            }
        });
        n.add(plot);
    };
    return row;
}

void SystemSettings::batteryUsage(Page& page) {
    const int64_t now = time(nullptr);
    // sleep and shutdown leave no samples: a sample on battery holds for at most this long
    const int64_t kHold = 45 * 60;
    std::vector<S::PowerSample> charge = S::powerHistory("charge", 7 * 86400);
    Group g{tr("Battery Usage")};
    // Last 24 Hours | Last 7 Days
    Row seg;
    seg.kind = Kind::Custom;
    seg.height = 52;
    int range = battRange_;
    seg.custom = [this, range](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().center();
        ui::Node& cap = L.box().row().size(320, 28).pad(2, 2);
        cap.onPaint([&R](const Rect& f) { R.rect(f, 8, fg(0.07f)); });
        const char* names[2] = {N_("Last 24 Hours"), N_("Last 7 Days")};
        for (int k = 0; k < 2; k++) {
            bool sel = k == range;
            std::string hid = "batt:range:" + std::to_string(k);
            bool hot = hover() == hid;
            ui::Node& o = L.box().grow().center().hit(hid);
            o.onPaint([&R, sel, hot](const Rect& f) {
                if (sel) {
                    R.shadow(f, 6.5f, 4, Color::black(isDark() ? 0.35f : 0.12f));
                    R.rect(f, 6.5f, isDark() ? Color::white(0.2f) : Color::white());
                } else if (hot) {
                    R.rect(f, 6.5f, fg(0.05f));
                }
            });
            o.add(L.label(tr(names[k]), sel ? Semibold : Regular, 12, sel ? kInk : kInk2));
            cap.add(o);
        }
        n.add(cap);
    };
    g.rows.push_back(seg);
    if (charge.empty()) {
        g.rows.push_back(value(tr("No usage recorded yet"), ""));
        page.groups.push_back(g);
        return;
    }
    // the level at time t (the sample before it), -1 when there is none or it is too old (asleep)
    auto levelAt = [&](int64_t t, int* state) -> float {
        auto it = std::upper_bound(charge.begin(), charge.end(), t, [](int64_t x, const S::PowerSample& s) {
            return x < s.time;
        });
        if (it == charge.begin()) return -1;
        --it;
        if (it->state == 2 && t - it->time > kHold) return -1;
        if (state) *state = it->state;
        return it->value;
    };
    // battery used (drops while on battery) and time on battery between a and b, per day if asked
    auto tally = [&](int64_t a, int64_t b, float& used, int64_t& onBattery) {
        used = 0;
        onBattery = 0;
        for (size_t i = 0; i + 1 < charge.size(); i++) {
            const auto &s0 = charge[i], &s1 = charge[i + 1];
            if (s1.time <= a || s0.time >= b) continue;
            if (s0.state == 2) {
                int64_t t0 = std::max(s0.time, a), t1 = std::min({s1.time, b, s0.time + kHold});
                if (t1 > t0) onBattery += t1 - t0;
            }
            if (s1.state == 2 && s1.value < s0.value && s1.time > a && s1.time <= b) used += s0.value - s1.value;
        }
        if (!charge.empty() && charge.back().state == 2 && charge.back().time < b) {
            int64_t t0 = std::max(charge.back().time, a), t1 = std::min({now, b, charge.back().time + kHold});
            if (t1 > t0) onBattery += t1 - t0;
        }
    };
    if (battRange_ == 0) {
        // 96 quarter hours, the last one holding now
        const int64_t q = 900, end = (now / q + 1) * q, start = end - 86400;
        BarChart lv;
        lv.id = "level";
        lv.title = tr("Battery Level");
        lv.legend = tr("Charging");
        lv.grid = {{0, "0%"}, {0.5f, "50%"}, {1, "100%"}};
        for (int i = 0; i < 96; i++) {
            int64_t b0 = start + i * q, b1 = std::min(b0 + q, now);
            int st = 0;
            float v = b0 > now ? -1 : levelAt(b1, &st);
            bool chg = false;
            for (auto& s : charge)
                if (s.time >= b0 && s.time < b0 + q && (s.state == 1)) chg = true;
            if (v >= 0 && st == 1) chg = true;
            lv.v.push_back(v);
            lv.col.push_back(levelColor(v));
            lv.band.push_back(chg);
            lv.tip.push_back(v < 0 ? "" : clockAt(b0) + "–" + clockAt(b0 + q) + "  " + pct(v));
            if (b0 % (6 * 3600) == localMidnight(b0) % (6 * 3600)) lv.ticks.push_back({i, clockAt(b0)});
        }
        // the power drawn on battery, as an average per quarter hour
        std::vector<S::PowerSample> rate = S::powerHistory("rate", 86400);
        BarChart pw;
        pw.id = "rate";
        pw.title = tr("Power Draw on Battery");
        float top = 0;
        double wSum = 0, tSum = 0;
        for (int i = 0; i < 96; i++) {
            int64_t b0 = start + i * q, b1 = std::min(b0 + q, now);
            double e = 0, dt = 0;
            for (size_t k = 0; k < rate.size(); k++) {
                const auto& s = rate[k];
                if (s.state != 2) continue;
                int64_t s0 = std::max(s.time, b0);
                int64_t s1 = std::min({k + 1 < rate.size() ? rate[k + 1].time : now, b1, s.time + kHold});
                if (s1 > s0) { e += s.value * (s1 - s0); dt += s1 - s0; }
            }
            float w = dt >= 60 ? (float)(e / dt) : -1;
            wSum += e;
            tSum += dt;
            top = std::max(top, w);
            pw.v.push_back(w);
            pw.col.push_back(cBlue);
            pw.tip.push_back(w < 0 ? ""
                             : clockAt(b0) + "–" + clockAt(b0 + q) + "  " + trf("%1 W", (int)std::lround(w)));
            if (b0 % (6 * 3600) == localMidnight(b0) % (6 * 3600)) pw.ticks.push_back({i, clockAt(b0)});
        }
        float niceTop = top <= 10 ? 10 : top <= 20 ? 20 : top <= 30 ? 30 : std::ceil(top / 20) * 20;
        pw.max = niceTop;
        pw.grid = {{0, "0 W"}, {0.5f, trf("%1 W", (int)(niceTop / 2))}, {1, trf("%1 W", (int)niceTop)}};
        // the last time it came off the charger
        for (size_t i = charge.size(); i-- > 1;)
            if (charge[i].state == 2 && (charge[i - 1].state == 1 || charge[i - 1].state == 4)) {
                const auto& c = charge[i - 1];
                bool today = localMidnight(c.time) == localMidnight(now);
                std::string when = today ? trf("Today at %1", clockAt(c.time))
                                 : localMidnight(c.time) == localMidnight(now - 86400)
                                     ? trf("Yesterday at %1", clockAt(c.time))
                                 : clockAt(c.time, "%a %H:%M");
                g.rows.push_back(withIcon(value(trf("Last charged to %1", pct(c.value)), when), "bolt.fill", cGreen));
                break;
            }
        g.rows.push_back(barChart(lv));
        if (top > 0) g.rows.push_back(barChart(pw));
        float used;
        int64_t onBatt;
        tally(start, now, used, onBatt);
        page.groups.push_back(g);
        Group st;
        st.rows.push_back(value(tr("Time on Battery"), onBatt > 0 ? span(onBatt) : "—"));
        st.rows.push_back(value(tr("Battery Used"), pct(used)));
        if (tSum > 0) {
            char w[32];
            snprintf(w, sizeof w, "%.1f", wSum / tSum);
            st.rows.push_back(value(tr("Average Power Draw"), trf("%1 W", w)));
        }
        page.groups.push_back(st);
        return;
    }
    // the last 7 days, today last
    BarChart use, onb;
    use.id = "used";
    use.title = tr("Battery Used per Day");
    use.valueOnTop = true;
    onb.id = "onbatt";
    onb.title = tr("Time on Battery");
    onb.valueOnTop = true;
    float useMax = 0, hourMax = 0, useSum = 0;
    int64_t battSum = 0;
    int days = 0;
    const int64_t today = localMidnight(now);
    for (int d = 6; d >= 0; d--) {
        int64_t a = localMidnight(today - d * 86400 + 43200), b = d == 0 ? now : localMidnight(a + 86400 + 43200);
        float used;
        int64_t onBatt;
        tally(a, b, used, onBatt);
        bool any = std::any_of(charge.begin(), charge.end(),
                               [&](const S::PowerSample& s) { return s.time >= a && s.time < b; }) || onBatt > 0;
        int i = 6 - d;
        time_t tt = (time_t)a;
        std::tm lt{};
        localtime_r(&tt, &lt);
        std::string day = d == 0 ? tr("Today") : i18n::weekdayName(lt.tm_wday, true);
        std::string date = i18n::strftime(tr("%a %b %-d"), lt);
        use.v.push_back(any ? used : -1);
        use.col.push_back(d == 0 ? cGreen : Color{cGreen.r, cGreen.g, cGreen.b, 0.75f});
        use.top.push_back(any ? pct(used) : "");
        use.tip.push_back(any ? date + "  " + pct(used) : "");
        use.ticks.push_back({i, day});
        use.strong.push_back(d == 0);
        float hrs = onBatt / 3600.f;
        onb.v.push_back(any ? hrs : -1);
        onb.col.push_back(d == 0 ? cBlue : Color{cBlue.r, cBlue.g, cBlue.b, 0.75f});
        onb.top.push_back(any && onBatt > 0 ? span(onBatt) : "");
        onb.tip.push_back(any ? date + "  " + (onBatt > 0 ? span(onBatt) : tr("Plugged in")) : "");
        onb.ticks.push_back({i, day});
        onb.strong.push_back(d == 0);
        useMax = std::max(useMax, used);
        hourMax = std::max(hourMax, hrs);
        if (any) { days++; useSum += used; battSum += onBatt; }
    }
    use.max = std::max(100.f, std::ceil(useMax / 50) * 50) * 1.12f;
    onb.max = std::max(4.f, std::ceil(hourMax / 2) * 2) * 1.12f;
    g.rows.push_back(barChart(use));
    g.rows.push_back(barChart(onb));
    page.groups.push_back(g);
    if (days > 0) {
        Group st{tr("Daily Average")};
        st.rows.push_back(value(tr("Battery Used"), pct(useSum / days)));
        st.rows.push_back(value(tr("Time on Battery"), span(battSum / days)));
        page.groups.push_back(st);
    }
}

Page SystemSettings::batteryPage() {
    const S::Power& pw = S::power();
    Page p;
    Group g;
    if (pw.hasBattery) {
        // the battery as it is now: a big battery, its level and what it is doing
        Row hero;
        hero.kind = Kind::Custom;
        hero.height = 88;
        float level = pw.percent;
        bool charging = pw.charging, onAC = pw.onAC, full = pw.full;
        std::string left = duration(pw.secondsLeft);
        std::string state = charging
            ? (pw.secondsLeft > 0 ? trf("Charging · %1 until full", span(pw.secondsLeft)) : tr("Charging"))
                          : full || onAC ? tr("Power Adapter · Fully charged")
                          : pw.secondsLeft > 0 ? trf("On battery · %1 remaining", span(pw.secondsLeft))
                              : tr("On battery");
        if (onAC && !charging && !full) state = tr("Power Adapter · Not charging");
        hero.custom = [this, level, charging, onAC, state](ui::Node& n) {
            auto& L = layout();
            auto& R = r();
            n.row().align(YGAlignCenter).pad(18, 0).gap(18);
            ui::Node& bat = L.box().size(68, 34);
            bat.onPaint([this, &R, level, charging, onAC](const Rect& f) {
                Rect body{f.x, f.y, f.w - 6, f.h};
                R.rectBorder(body, 9, Color::black(0), 2, fg(0.35f));
                R.rect({body.right() + 2, f.cy() - 6, 4, 12}, 2, fg(0.35f));
                Rect in = body.inset(4.5f);
                Color c = charging || onAC ? cGreen : levelColor(level);
                float w = std::max(in.h * 0.5f, in.w * std::clamp(level / 100.f, 0.f, 1.f));
                R.rectGradient({in.x, in.y, w, in.h}, 5, lighter(c), c);
                if (charging) symbol(Rect{f.x + (f.w - 6) / 2 - 9, f.cy() - 9, 18, 18}, "bolt.fill", Color::white(), 0);
            });
            n.add(bat);
            ui::Node& col = L.box().column().gap(2).grow().shrink(1);
            col.add(L.label(pct(level), Semibold, 26, kInk));
            col.add(L.label(state, Regular, 12.5f, kInk2));
            n.add(col);
        };
        g.rows.push_back(hero);
        (void)left;
        if (pw.health >= 0) {
            g.rows.push_back(value(tr("Battery Health"), pw.health >= 80 ? tr("Normal") : tr("Service Recommended")));
            g.rows.push_back(value(tr("Maximum Capacity"), pct(pw.health)));
        }
        if (pw.cycles > 0) g.rows.push_back(value(tr("Cycle Count"), std::to_string(pw.cycles)));
    } else {
        g.rows.push_back(value(tr("Power Source"), tr("Power Adapter")));
    }
    p.groups.push_back(g);
    if (pw.hasBattery) batteryUsage(p);
    if (!pw.profiles.empty()) {
        static const std::map<std::string, std::string> names = {
            {"power-saver", N_("Low Power")}, {"balanced", N_("Automatic")}, {"performance", N_("High Power")}};
        std::vector<std::string> opts;
        int sel = -1;
        for (size_t i = 0; i < pw.profiles.size(); i++) {
            auto it = names.find(pw.profiles[i]);
            opts.push_back(it != names.end() ? tr(it->second) : cap(pw.profiles[i]));
            if (pw.profiles[i] == pw.profile) sel = (int)i;
        }
        auto profs = pw.profiles;
        Group e;
        e.rows.push_back(withDetail(popup(tr("Energy Mode"), opts, sel, [profs](int i) {
            S::setPowerProfile(profs[i]);
        }),
                                    tr("Low Power saves energy; High Power may run the fans louder")));
        p.groups.push_back(e);
    }
    Group o{tr("Options")};
    o.rows.push_back(batteryPercentRow(tr("Battery percentage in the menu bar")));
    o.rows.push_back(gsToggle(tr("Slightly dim the display when idle"), POWER, "idle-dim"));
    const std::vector<std::pair<std::string, std::string>> idle = {
        {"suspend", tr("Sleep")}, {"hibernate", tr("Hibernate")}, {"blank", tr("Turn Display Off")},
        {"nothing", tr("Do Nothing")}};
    o.rows.push_back(gsEnum(tr("When idle on battery"), POWER, "sleep-inactive-battery-type", idle));
    o.rows.push_back(gsIntChoice(tr("Sleep on battery after"), POWER, "sleep-inactive-battery-timeout",
                                 {{300, minutes(5)}, {600, minutes(10)}, {900, minutes(15)}, {1200, minutes(20)},
                                  {1800, minutes(30)}, {3600, hours(1)}}));
    o.rows.push_back(gsEnum(tr("When idle on power adapter"), POWER, "sleep-inactive-ac-type", idle));
    o.rows.push_back(gsEnum(tr("Power button"), POWER, "power-button-action",
                            {{"suspend", tr("Sleep")}, {"hibernate", tr("Hibernate")}, {"interactive", tr("Ask")},
                             {"nothing", tr("Do Nothing")}}));
    p.groups.push_back(o);
    return p;
}

} // namespace settings
