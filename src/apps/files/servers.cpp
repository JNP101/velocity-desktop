// Files: Connect to Server, signing in, drives, and the alert
#include "window.h"

namespace filesapp {

// ======================================================================= network
net::Handlers Files::netHandlers() {
    net::Handlers h;
    h.login = [this](const net::Login& l, std::function<void(const net::LoginAnswer&)> reply) {
        closeProgress();   // the server asks: the login card instead of "Connecting…" for now
        login_.open = true;
        login_.req = l;
        login_.reply = std::move(reply);
        std::string user = l.user.empty() ? g_get_user_name() : l.user;
        login_.user.set(user, 0, user.size());
        login_.pass.clear();
        login_.domain.set(l.domain, 0, l.domain.size());
        login_.field = l.askUser && l.user.empty() ? 0 : 1;
        login_.guest = false;
        login_.save = false;
        caretT0_ = now();
        redraw();
    };
    h.question =
        [this](const std::string& msg, const std::vector<std::string>& choices, std::function<void(int)> reply) {
        closeProgress();
        question_ = std::move(reply);
        std::vector<std::pair<std::string, int>> b;
        for (size_t i = 0; i < choices.size() && i < 20; i++) b.push_back({choices[i], ActQuestion + (int)i});
        size_t nl = msg.find('\n');
        alert(msg.substr(0, nl), nl == std::string::npos ? "" : msg.substr(nl + 1), b);
    };
    return h;
}

TextEdit* Files::loginField() {
    switch (login_.field) {
    case 0: return login_.req.askUser ? &login_.user : nullptr;
    case 1: return &login_.pass;
    default: return login_.req.askDomain ? &login_.domain : nullptr;
    }
}

void Files::answerLogin(bool ok) {
    net::LoginAnswer a;
    a.ok = ok;
    a.anonymous = login_.guest;
    a.save = login_.save;
    a.user = login_.user.text;
    a.password = login_.pass.text;
    a.domain = login_.domain.text;
    login_.open = false;
    login_.pass.clear();   // not kept in the window
    auto reply = std::move(login_.reply);
    login_.reply = nullptr;
    if (reply) reply(a);
    showConnecting();
    redraw();
}

// "Connecting to …" over the window while a server is being mounted (not while it asks something)
void Files::showConnecting() {
    if (connecting_.empty() || login_.open || question_ || progressShown()) return;
    showProgress(trf("Connecting to “%1”…", net::hostOf(connecting_)), connecting_);
}

void Files::connectTo(const std::string& uri) {
    if (net::isServerOnly(uri)) {   // smb://nas: what it shares
        net::rememberServer(uri);
        navigate(kNetPlace + uri + (uri.back() == '/' ? "" : "/"));
        return;
    }
    connecting_ = uri;
    showConnecting();
    net::mount(uri, netHandlers(), [this, uri](bool ok, const std::string& r) {
        connecting_.clear();
        closeProgress();
        login_.open = false;
        if (ok) {
            net::rememberServer(uri);
            navigate(r);
        } else if (!r.empty()) {   // "" = the login was cancelled
            alert(trf("There was a problem connecting to the server “%1”.", net::hostOf(uri)), r);
        }
        redraw();
    });
}

void Files::browseNet() {
    int gen = ++netGen_;
    std::string uri = cwd_ == kNetPlace ? "network:///" : cwd_.substr(kNetPlace.size());
    netLoading_ = netItems_.empty();   // a refresh of what is shown: quietly
    netError_.clear();
    netBrowsedAt_ = now();
    net::browse(uri, netHandlers(), [this, gen](bool ok, const std::string& err, std::vector<net::Item> items) {
        if (gen != netGen_) return;   // the window went somewhere else
        netLoading_ = false;
        netBrowsedAt_ = now();
        netItems_ = ok ? std::move(items) : std::vector<net::Item>{};
        netError_ = ok ? "" : err.empty() ? tr("The login was cancelled.") : err;
        login_.open = false;
        reload();
        redraw();
    });
}

void Files::openConnect() {
    connect_.open = true;
    connect_.recent = net::recentServers();
    std::string first = connect_.recent.empty() ? "smb://" : connect_.recent.front();
    connect_.addr.set(first, connect_.recent.empty() ? first.size() : 0, first.size());
    connect_.hot = -1;
    caretT0_ = now();
    redraw();
}

void Files::submitConnect() {
    std::string err;
    std::string uri = net::toUri(connect_.addr.text, &err);
    if (uri.empty()) {
        alert(tr("Can't connect to that address"), err);
        return;
    }
    connect_.open = false;
    connectTo(uri);
}

void Files::mountDrive(const std::string& id) {
    const drives::Drive* d = nullptr;
    for (auto& x : drives::unmounted())
        if (x.id == id) d = &x;
    if (!d) return;
    std::string name = d->name.empty() ? trf("%1 Volume", humanBytes(d->size)) : d->name;
    drives::mount(*d, [this, name](bool ok, const std::string& path, bool readOnly, const std::string& err) {
        if (!ok) {
            alert(trf("“%1” couldn't be opened.", name), err);
            return;
        }
        navigate(path);
        if (readOnly)
            alert(trf("“%1” is read-only", name),
                  tr("Windows didn't shut down fully (it was hibernated, or Fast Startup is on), so this drive was opened "
                     "read-only. Shut Windows down fully to change files on it."));
        redraw();
    });
    redraw();
}

void Files::eject(const std::string& path) {
    if (drives::fakeUnmount(path)) {   // VELOCITY_FAKE_DRIVES
        if (cwd_ == path || cwd_.rfind(path + "/", 0) == 0) navigate(sysinfo::homeDir());
        redraw();
        return;
    }
    bool share = net::isNetworkPath(path);
    if (cwd_ == path || cwd_.rfind(path + "/", 0) == 0) navigate(share ? kNetPlace : sysinfo::homeDir());
    std::string name = placeName(path);
    net::unmount(path, [this, share, name](bool ok, const std::string& err) {
        if (!ok) alert(share ? trf("“%1” couldn't be disconnected.", name) : trf("“%1” couldn't be ejected.", name),
                       err);
        redraw();
    });
}

void Files::buildConnect(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("cs:dim").fade(connectShown_.alpha)
        .inert(!connectShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
    ui::Node& card = L.box().column().w(440).pad(20, 18).gap(8);
    card.zoom(connectShown_.zoom);
    card.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    card.add(L.label(tr("Connect to Server"), Bold, 13.5f, kInk).h(18));
    ui::Node& field = L.box().h(28).hit("cs:addr");
    field.onPaint([this](const Rect& f) { drawTextField(connect_.addr, f, 13, 0, caretT0_, true); });
    card.add(field);
    for (auto& l : wrapText(Regular, 11.5f, tr("SMB, NFS, AFP, SFTP, FTP or WebDAV, such as smb://nas.local/share, "
                                                 "nfs://server/export or sftp://user@host"), 400))
        card.add(L.label(l, Regular, 11.5f, fg(0.5f)).h(15));
    if (!connect_.recent.empty()) {
        card.add(L.label(tr("Recent Servers"), Semibold, 11.5f, fg(0.5f)).h(16).margin(YGEdgeTop, 6));
        ui::Node& list = L.box().column();
        list.onPaint([&R](const Rect& f) { R.rect(f, 8, fg(0.05f)); });
        for (size_t i = 0; i < connect_.recent.size() && i < 6; i++) {
            std::string id = "cs:recent:" + std::to_string(i), fid = "cs:forget:" + std::to_string(i);
            const std::string& u = connect_.recent[i];
            bool sel = connect_.addr.text == u, hot = hover() == id || hover() == fid;
            ui::Node& row = L.box().row().h(26).pad(10, 0).gap(8).align(YGAlignCenter).hit(id);
            row.onPaint([&R, sel, hot](const Rect& f) {
                if (sel) R.rect(f.inset(2, 1), 6, Color{kAccent.r, kAccent.g, kAccent.b, 0.22f});
                else if (hot) R.rect(f.inset(2, 1), 6, kHover);
            });
            ui::Node& ic = L.box().size(14, 14);
            ic.onPaint([this](const Rect& f) { symbol(f, "server.rack", fg(0.55f), 0); });
            row.add(ic);
            row.add(L.label(ts().ellipsize(Regular, 12.5f, u, 300), Regular, 12.5f, kInk).grow().shrink(1));
            row.add(L.label(net::kindOf(u), Regular, 11, fg(0.45f)));
            bool fhot = hover() == fid;
            ui::Node& x = L.box().size(16, 16).center().hit(fid);
            x.onPaint([this, &R, fhot, hot](const Rect& f) {
                if (fhot) R.rect(f, 8, fg(0.12f));
                if (hot) symbol(f.inset(4.5f), "xmark", fg(0.55f), 0);
            });
            row.add(x);
            list.add(row);
        }
        card.add(list);
    }
    ui::Node& btns = L.box().row().gap(8).justify(YGJustifyFlexEnd).margin(YGEdgeTop, 10);
    auto button = [&](const std::string& id, const std::string& label, bool def) {
        bool hot = hover() == id;
        ui::Node& b = L.box().h(26).pad(16, 0).center().hit(id);
        b.onPaint([&R, def, hot](const Rect& f) {
            R.rect(f, f.h / 2, def ? (hot ? accentHot() : kAccent) : fg(hot ? 0.22f : 0.14f));
        });
        b.add(L.label(label, Medium, 13, def ? Color::white() : kInk));
        btns.add(b);
    };
    button("cs:cancel", tr("Cancel"), false);
    button("cs:ok", tr("Connect"), true);
    card.add(btns);
    dim.add(card);
    root.add(dim);
}

void Files::buildLogin(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const net::Login& q = login_.req;
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("ls:dim").fade(loginShown_.alpha)
        .inert(!loginShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
    ui::Node& card = L.box().column().w(400).pad(20, 18).gap(8);
    card.zoom(loginShown_.zoom);
    card.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    ui::Node& head = L.box().row().gap(12).align(YGAlignCenter);
    ui::Node& ic = L.box().size(36, 36);
    ic.onPaint([this](const Rect& f) { symbol(f, "server.rack", fg(0.6f), 0); });
    head.add(ic);
    ui::Node& txt = L.box().column().grow().shrink(1);
    txt.add(L.label(tr("Enter your name and password"), Bold, 13.5f, kInk).h(18));
    for (auto& l : wrapText(Regular, 12, q.message, 300)) txt.add(L.label(l, Regular, 12, fg(0.7f)).h(16));
    head.add(txt);
    card.add(head);
    if (q.anonymous) {   // Guest or a registered user
        ui::Node& who = L.box().row().gap(16).margin(YGEdgeTop, 4).padEdge(YGEdgeLeft, 48);
        auto radio = [&](const std::string& id, const std::string& label, bool on) {
            ui::Node& r = L.box().row().gap(6).align(YGAlignCenter).hit(id);
            ui::Node& dot = L.box().size(14, 14);
            dot.onPaint([&R, on](const Rect& f) {
                R.rect(f, 7, on ? kAccent : fg(0.12f));
                if (on) R.rect(f.inset(4.5f), 2.5f, Color::white());
            });
            r.add(dot);
            r.add(L.label(label, Regular, 13, kInk));
            who.add(r);
        };
        radio("ls:guest", tr("Guest"), login_.guest);
        radio("ls:reg", tr("Registered User"), !login_.guest);
        card.add(who);
    }
    auto field = [&](int idx, const std::string& id, const std::string& label, TextEdit& t, bool secure) {
        ui::Node& row = L.box().row().h(28).gap(8).align(YGAlignCenter);
        row.add(L.label(label, Regular, 13, login_.guest ? fg(0.35f) : kInk, 2).w(110));
        ui::Node& f = L.box().h(26).grow().hit(id);
        bool active = login_.field == idx && !login_.guest;
        bool off = login_.guest;
        f.onPaint([this, &R, &t, active, secure, off](const Rect& r) {
            drawTextField(t, r, 13, 0, caretT0_, active, secure);
            if (off) R.rect(r, 6, Color{kContent.r, kContent.g, kContent.b, 0.55f});
        });
        row.add(f);
        card.add(row);
    };
    if (q.askUser) field(0, "ls:user", tr("Name:"), login_.user, false);
    if (q.askPassword) field(1, "ls:pass", tr("Password:"), login_.pass, true);
    if (q.askDomain) field(2, "ls:domain", tr("Domain:"), login_.domain, false);
    if (q.canSave && !login_.guest) {
        bool on = login_.save;
        ui::Node& c = L.box().row().gap(6).align(YGAlignCenter).hit("ls:save").padEdge(YGEdgeLeft, 118);
        ui::Node& box = L.box().size(14, 14);
        box.onPaint([this, &R, on](const Rect& f) {
            R.rect(f, 4, on ? kAccent : fg(0.12f));
            if (on) symbol(f.inset(3), "checkmark", Color::white(), 0);
        });
        c.add(box);
        c.add(L.label(tr("Remember this password"), Regular, 12.5f, kInk));
        card.add(c);
    }
    ui::Node& btns = L.box().row().gap(8).justify(YGJustifyFlexEnd).margin(YGEdgeTop, 10);
    auto button = [&](const std::string& id, const std::string& label, bool def) {
        bool hot = hover() == id;
        ui::Node& b = L.box().h(26).pad(16, 0).center().hit(id);
        b.onPaint([&R, def, hot](const Rect& f) {
            R.rect(f, f.h / 2, def ? (hot ? accentHot() : kAccent) : fg(hot ? 0.22f : 0.14f));
        });
        b.add(L.label(label, Medium, 13, def ? Color::white() : kInk));
        btns.add(b);
    };
    button("ls:cancel", tr("Cancel"), false);
    button("ls:ok", tr("Connect"), true);
    card.add(btns);
    dim.add(card);
    root.add(dim);
}

void Files::buildAlert(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("dismiss-alert").fade(alertShown_.alpha)
        .inert(!alertShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
    // the last button is the default; deleting for good and emptying the Trash say so in red
    std::vector<AlertButton> btns;
    for (size_t i = 0; i < alert_.buttons.size(); i++) {
        const auto& [label, act] = alert_.buttons[i];
        bool def = i + 1 == alert_.buttons.size();
        btns.push_back({tr(label), "alert:" + std::to_string(i), def, label == std::string("Cancel"), true,
                        def && (act == ActDeleteNowSure || act == ActEmptyTrashNow)});
    }
    std::string check = alert_.check;
    ui::Node& card = alertCard(alert_.title, alert_.msg, btns, [&](ui::Node& c, float) {
        if (check.empty()) return;
        bool on = clashAll_, hot = hover() == "alert:check";
        ui::Node& row = L.box().row().h(22).gap(7).align(YGAlignCenter).margin(YGEdgeTop, 10).hit("alert:check");
        ui::Node& box = L.box().size(15, 15);
        box.onPaint([this, &R, on, hot](const Rect& f) {
            if (on) {
                R.rect(f, 4, kAccent);
                symbol(f.inset(3), "checkmark", Color::white(), -1);
            } else {
                R.rectBorder(f, 4, fg(hot ? 0.1f : 0.04f), 1.f, fg(0.35f));
            }
        });
        row.add(box);
        row.add(L.label(check, Regular, 12, kInk));
        c.add(row);
    }, alert_.buttons.size() > 2 ? 320 : 280);
    card.zoom(alertShown_.zoom);
    dim.add(card);
    root.add(dim);
}

} // namespace filesapp
