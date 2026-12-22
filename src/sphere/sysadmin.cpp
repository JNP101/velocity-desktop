// sphere::sys: time, locale and host name; services and admin rights; accounts; storage, login items, printers
#include "syscore.h"

namespace sphere::sys {

// ======================================= timedated / localed / hostnamed
static std::string unmangledDmi(const std::string& v, const char* file) {
    if (v.find('_') == std::string::npos) return v;
    std::ifstream f(std::string("/sys/class/dmi/id/") + file);
    std::string raw;
    std::getline(f, raw);
    while (!raw.empty() && (raw.back() == '\n' || raw.back() == ' ')) raw.pop_back();
    if (raw.size() != v.size()) return v;
    for (size_t i = 0; i < v.size(); i++)
        if (v[i] != raw[i] && v[i] != '_') return v;
    return raw;
}

void refreshMachine() {
    Machine m;
    m.kernel = sysinfo::kernel();
    m.hostname = sysinfo::hostname();
    if (GVariant* h = props(sysbus(), "org.freedesktop.hostname1", "/org/freedesktop/hostname1",
                            "org.freedesktop.hostname1")) {
        m.hostname = vStr(h, "StaticHostname");
        if (m.hostname.empty()) m.hostname = vStr(h, "Hostname");
        m.prettyName = vStr(h, "PrettyHostname");
        m.chassis = vStr(h, "Chassis");
        m.os = vStr(h, "OperatingSystemPrettyName");
        m.vendor = vStr(h, "HardwareVendor");
        m.model = vStr(h, "HardwareModel");
        g_variant_unref(h);
    }
    // hostnamed takes the model from udev, which turns characters such as ( ) into _ ("Standard PC _Q35 +
    // ICH9, 2009_"): the firmware's own string, where it is the same but for those
    m.vendor = unmangledDmi(m.vendor, "sys_vendor");
    m.model = unmangledDmi(m.model, "product_name");
    if (GVariant* t = props(sysbus(), "org.freedesktop.timedate1", "/org/freedesktop/timedate1",
                            "org.freedesktop.timedate1")) {
        m.timezone = vStr(t, "Timezone");
        m.ntp = vBool(t, "NTP");
        m.canNtp = vBool(t, "CanNTP");
        g_variant_unref(t);
    }
    if (GVariant* l = props(sysbus(), "org.freedesktop.locale1", "/org/freedesktop/locale1",
                            "org.freedesktop.locale1")) {
        if (GVariant* loc = g_variant_lookup_value(l, "Locale", G_VARIANT_TYPE_STRING_ARRAY)) {
            gsize n = 0;
            const gchar** a = g_variant_get_strv(loc, &n);
            for (gsize i = 0; i < n; i++)
                if (!strncmp(a[i], "LANG=", 5)) m.locale = a[i] + 5;
            g_free(a);
            g_variant_unref(loc);
        }
        m.keymap = vStr(l, "X11Layout");
        if (m.keymap.empty()) m.keymap = vStr(l, "VConsoleKeymap");
        g_variant_unref(l);
    }
    gMachine = m;
}

void setNtp(bool on) {
    callAsync(sysbus(), "org.freedesktop.timedate1", "/org/freedesktop/timedate1", "org.freedesktop.timedate1",
              "SetNTP",
              g_variant_new("(bb)", on, TRUE), [](bool, const std::string&, GVariant*) { refreshMachine(); });
}
void setTimezone(const std::string& tz) {
    callAsync(sysbus(), "org.freedesktop.timedate1", "/org/freedesktop/timedate1", "org.freedesktop.timedate1",
              "SetTimezone",
              g_variant_new("(sb)", tz.c_str(), TRUE), [](bool, const std::string&, GVariant*) { refreshMachine(); });
}
std::vector<std::string> timezones() {
    std::vector<std::string> out;
    GVariant* r = call(sysbus(), "org.freedesktop.timedate1", "/org/freedesktop/timedate1", "org.freedesktop.timedate1",
                       "ListTimezones", nullptr, "(as)", true);
    if (!r) return out;
    GVariant* a = g_variant_get_child_value(r, 0);
    gsize n = 0;
    const gchar** s = g_variant_get_strv(a, &n);
    for (gsize i = 0; i < n; i++) out.push_back(s[i]);
    g_free(s);
    g_variant_unref(a);
    g_variant_unref(r);
    return out;
}
// ------------------------------------------------------------------ services and admin rights
// VELOCITY_FAKE_SERVICES=1 (headless tests): every service installed, unlocking always works, and switching only
// changes what is shown, so that tests never ask for a password or touch the real services
static bool fakeServices() {
    static const bool f = getenv("VELOCITY_FAKE_SERVICES") != nullptr;
    return f;
}
static std::map<std::string, bool>& fakeState() {
    static std::map<std::string, bool> m;
    return m;
}
static bool gFakeUnlocked = false;

void authorize(const std::string& action, bool interactive, std::function<void(bool)> done) {
    if (fakeServices()) {
        if (interactive) gFakeUnlocked = true;
        if (done) done(gFakeUnlocked);
        return;
    }
    GDBusConnection* c = sysbus();
    const char* me = c ? g_dbus_connection_get_unique_name(c) : nullptr;
    if (!me) { if (done) done(false); return; }
    GVariantBuilder subj;
    g_variant_builder_init(&subj, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&subj, "{sv}", "name", g_variant_new_string(me));
    GVariantBuilder details;
    g_variant_builder_init(&details, G_VARIANT_TYPE("a{ss}"));
    callAsync(c, "org.freedesktop.PolicyKit1", "/org/freedesktop/PolicyKit1/Authority",
              "org.freedesktop.PolicyKit1.Authority",
              "CheckAuthorization",
              g_variant_new("((sa{sv})sa{ss}us)", "system-bus-name", &subj, action.c_str(), &details,
                            interactive ? 1u : 0u, ""),
              [done](bool ok, const std::string&, GVariant* r) {
                  gboolean yes = FALSE, challenge = FALSE;
                  if (ok && r) g_variant_get(r, "((bba{ss}))", &yes, &challenge, nullptr);
                  if (done) done(ok && yes);
              },
              10 * 60 * 1000);   // as long as the password dialog may stay open
}

void revokeAuthorizations() {
    if (fakeServices()) { gFakeUnlocked = false; return; }
    const char* sid = getenv("XDG_SESSION_ID");
    if (!sid || !*sid) return;
    GVariantBuilder subj;
    g_variant_builder_init(&subj, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&subj, "{sv}", "session-id", g_variant_new_string(sid));
    callAsync(sysbus(), "org.freedesktop.PolicyKit1", "/org/freedesktop/PolicyKit1/Authority",
              "org.freedesktop.PolicyKit1.Authority",
              "RevokeTemporaryAuthorizations", g_variant_new("((sa{sv}))", "unix-session", &subj), nullptr);
}

std::vector<Service> services(const std::vector<std::vector<std::string>>& names) {
    std::vector<Service> out(names.size());
    if (fakeServices()) {
        for (size_t i = 0; i < names.size(); i++) {
            if (names[i].empty()) continue;
            out[i].unit = names[i][0];
            out[i].installed = true;
            auto it = fakeState().find(out[i].unit);
            out[i].active = out[i].enabled = it != fakeState().end() ? it->second : i % 2 == 0;
        }
        return out;
    }
    // one systemctl for them all: each name, and the socket of the same name
    std::string cmd = "systemctl show -p Id,LoadState,ActiveState,UnitFileState --";
    for (auto& ns : names)
        for (auto& n : ns) {
            std::string base = n.substr(0, n.rfind('.'));
            cmd += " '" + n + "' '" + base + ".socket'";
        }
    std::map<std::string, std::map<std::string, std::string>> units;   // id -> properties
    {
        std::map<std::string, std::string> cur;
        auto flush = [&] {
            if (cur.count("Id")) units[cur["Id"]] = cur;
            cur.clear();
        };
        std::string text = sysinfo::runCommand("/", cmd + " 2>/dev/null");
        size_t a = 0;
        while (a <= text.size()) {
            size_t e = text.find('\n', a);
            if (e == std::string::npos) e = text.size();
            std::string line = text.substr(a, e - a);
            if (line.empty()) flush();
            else if (size_t eq = line.find('='); eq != std::string::npos) cur[line.substr(0, eq)] = line.substr(eq + 1);
            a = e + 1;
        }
        flush();
    }
    auto loaded = [&](const std::string& u) {
        auto it = units.find(u);
        return it != units.end() && it->second["LoadState"] == "loaded";
    };
    auto on = [&](const std::string& u, const char* k, std::initializer_list<const char*> vals) {
        auto it = units.find(u);
        if (it == units.end()) return false;
        for (const char* v : vals)
            if (it->second[k] == v) return true;
        return false;
    };
    for (size_t i = 0; i < names.size(); i++) {
        Service& s = out[i];
        for (auto& n : names[i]) {
            if (!loaded(n)) continue;
            s.unit = n;
            s.installed = true;
            s.active = on(n, "ActiveState", {"active", "activating", "reloading"});
            s.enabled = on(n, "UnitFileState", {"enabled", "enabled-runtime", "alias"});
            std::string sock = n.substr(0, n.rfind('.')) + ".socket";
            if (sock != n && loaded(sock)) {
                s.sockets.push_back(sock);
                s.active |= on(sock, "ActiveState", {"active", "listening"});
                s.enabled |= on(sock, "UnitFileState", {"enabled", "enabled-runtime"});
            }
            break;
        }
        if (!s.installed && !names[i].empty()) s.unit = names[i][0];
    }
    return out;
}

// stop units[i..], then disable them all
static void stopUnits(std::vector<std::string> units, size_t i, Done done) {
    const char* SD = "org.freedesktop.systemd1";
    const char* P = "/org/freedesktop/systemd1";
    const char* M = "org.freedesktop.systemd1.Manager";
    if (i == units.size()) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        for (auto& u : units) g_variant_builder_add(&b, "s", u.c_str());
        callAsync(sysbus(), SD, P, M, "DisableUnitFiles", g_variant_new("(asb)", &b, FALSE),
                  [done](bool ok, const std::string& e, GVariant*) {
                      callAsync(sysbus(), "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                                "org.freedesktop.systemd1.Manager", "Reload", nullptr, nullptr);
                      if (done) done(ok, e);
                  });
        return;
    }
    std::string u = units[i];
    callAsync(sysbus(), SD, P, M, "StopUnit", g_variant_new("(ss)", u.c_str(), "replace"),
              [units = std::move(units), i, done](bool ok, const std::string& e, GVariant*) {
                  if (!ok) { if (done) done(false, e); return; }
                  stopUnits(units, i + 1, done);
              });
}

void setService(const Service& s, bool on, Done done) {
    if (fakeServices()) {
        if (!gFakeUnlocked) { if (done) done(false, "Not authorized"); return; }
        fakeState()[s.unit] = on;
        if (done) done(true, "");
        return;
    }
    const char* SD = "org.freedesktop.systemd1";
    const char* P = "/org/freedesktop/systemd1";
    const char* M = "org.freedesktop.systemd1.Manager";
    auto files = [](const std::vector<std::string>& us) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        for (auto& u : us) g_variant_builder_add(&b, "s", u.c_str());
        return g_variant_builder_end(&b);
    };
    std::string unit = s.unit;
    if (on) {   // enable (so that it starts at boot), reload, start
        callAsync(sysbus(), SD, P, M, "EnableUnitFiles", g_variant_new("(@asbb)", files({unit}), FALSE, FALSE),
                  [=](bool ok, const std::string& e, GVariant*) {
                      if (!ok) { if (done) done(false, e); return; }
                      callAsync(sysbus(), SD, P, M, "Reload", nullptr, [=](bool, const std::string&, GVariant*) {
                          callAsync(sysbus(), SD, P, M, "StartUnit", g_variant_new("(ss)", unit.c_str(), "replace"),
                                    [=](bool ok2, const std::string& e2, GVariant*) { if (done) done(ok2, e2); });
                      });
                  });
        return;
    }
    // off: stop the sockets first (a socket would start the service again), then the service; disable them all
    std::vector<std::string> all = s.sockets;
    all.push_back(unit);
    stopUnits(all, 0, std::move(done));
}

void setHostname(const std::string& name, Done done) {
    // pretty name as typed; static name reduced to a valid host name
    std::string host;
    for (char c : name) {
        if (isalnum((unsigned char)c)) host += (char)tolower((unsigned char)c);
        else if ((c == ' ' || c == '-' || c == '_') && !host.empty() && host.back() != '-') host += '-';
    }
    while (!host.empty() && host.back() == '-') host.pop_back();
    if (host.empty()) { if (done) done(false, tr("Invalid name")); return; }
    callAsync(sysbus(), "org.freedesktop.hostname1", "/org/freedesktop/hostname1", "org.freedesktop.hostname1",
              "SetPrettyHostname",
              g_variant_new("(sb)", name.c_str(), TRUE), [host, done](bool ok, const std::string& e, GVariant*) {
                  if (!ok) { if (done) done(false, e); return; }
                  callAsync(sysbus(), "org.freedesktop.hostname1", "/org/freedesktop/hostname1",
                            "org.freedesktop.hostname1",
                            "SetStaticHostname", g_variant_new("(sb)", host.c_str(), TRUE),
                            [done](bool ok2, const std::string& e2, GVariant*) {
                                refreshMachine();
                                if (done) done(ok2, e2);
                            });
              });
}

// ======================================================= AccountsService
static bool fakeUsers() {
    static const bool f = getenv("VELOCITY_FAKE_USERS") != nullptr;
    return f;
}
static std::vector<User>& fakeUserList() {
    static std::vector<User> v = [] {
        std::vector<User> u(2);
        u[0].login = sysinfo::username();
        const char* nm = getenv("VELOCITY_FAKE_NAME");   // the README's screenshots: a neutral name
        u[0].name = nm && *nm ? nm : "Ari Kami";
        u[0].admin = u[0].current = true;
        u[0].uid = getuid();
        u[0].home = "/home/" + u[0].login;
        u[0].shell = "/bin/bash";
        u[0].lastLogin = time(nullptr) - 3600;
        u[0].path = "/fake/" + u[0].login;
        u[1].login = "somchai";
        u[1].name = "Somchai Jaidee";
        u[1].uid = 1001;
        u[1].home = "/home/somchai";
        u[1].shell = "/bin/bash";
        u[1].lastLogin = time(nullptr) - 86400 * 3;
        u[1].path = "/fake/somchai";
        return u;
    }();
    return v;
}

void refreshUsers() {
    gUsers.clear();
    if (fakeUsers()) {
        gUsers = fakeUserList();
        return;
    }
    const char* AS = "org.freedesktop.Accounts";
    std::vector<std::string> ps;
    if (GVariant* r = call(sysbus(), AS, "/org/freedesktop/Accounts", AS, "ListCachedUsers", nullptr, "(ao)", true)) {
        ps = paths(r);
        g_variant_unref(r);
    }
    if (GVariant* r = call(sysbus(), AS, "/org/freedesktop/Accounts", AS, "FindUserById",
                           g_variant_new("(x)", (gint64)getuid()), "(o)", true)) {
        const char* p;
        g_variant_get(r, "(&o)", &p);
        if (std::find(ps.begin(), ps.end(), p) == ps.end()) ps.insert(ps.begin(), p);
        g_variant_unref(r);
    }
    for (auto& p : ps) {
        GVariant* u = props(sysbus(), AS, p.c_str(), "org.freedesktop.Accounts.User");
        if (!u) continue;
        User x;
        x.login = vStr(u, "UserName");
        x.name = vStr(u, "RealName");
        x.icon = vStr(u, "IconFile");
        x.admin = (int)vNum(u, "AccountType") == 1;
        x.uid = (uint64_t)vNum(u, "Uid");
        x.current = x.uid == getuid();
        x.path = p;
        x.home = vStr(u, "HomeDirectory");
        x.shell = vStr(u, "Shell");
        x.locked = vBool(u, "Locked");
        x.autoLogin = vBool(u, "AutomaticLogin");
        x.passwordMode = (int)vNum(u, "PasswordMode");
        x.lastLogin = (int64_t)vNum(u, "LoginTime");
        if (vBool(u, "SystemAccount")) x.login.clear();   // not one of the people
        if (access(x.icon.c_str(), R_OK) != 0) x.icon.clear();
        g_variant_unref(u);
        if (!x.login.empty()) gUsers.push_back(x);
    }
    std::stable_sort(gUsers.begin(), gUsers.end(), [](const User& a, const User& b) { return a.current > b.current; });
}

const char* const kUserAdminAction = "org.freedesktop.accounts.user-administration";

bool usersManageable() {
    if (fakeUsers()) return true;
    GVariant* r = call(sysbus(), "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                       "NameHasOwner",
                       g_variant_new("(s)", "org.freedesktop.Accounts"), "(b)", true);
    gboolean has = FALSE;
    if (r) {
        g_variant_get(r, "(b)", &has);
        g_variant_unref(r);
    }
    return has;
}

std::string checkLogin(const std::string& login) {
    if (login.empty()) return tr("Enter an account name.");
    if (login.size() > 32) return tr("The account name is too long (32 characters at most).");
    if (!(login[0] >= 'a' && login[0] <= 'z') && login[0] != '_')
        return tr("The account name must start with a lowercase letter.");
    for (char c : login)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return tr("Use only lowercase letters, digits, - and _ in the account name.");
    bool taken = getpwnam(login.c_str()) != nullptr || getgrnam(login.c_str()) != nullptr;
    if (fakeUsers()) {
        taken = false;
        for (auto& u : fakeUserList()) taken |= u.login == login;
    }
    if (taken) return tr("This account name is already taken.");
    return "";
}

// "Somchai Jaidee" -> "somchai"; Thai or other scripts give nothing to go on: "user", then numbered
std::string suggestLogin(const std::string& fullName) {
    std::string out;
    for (char c : fullName) {
        if (c == ' ' && !out.empty()) break;
        if (c >= 'A' && c <= 'Z') out += (char)(c - 'A' + 'a');
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
    }
    if (out.empty() || !(out[0] >= 'a' && out[0] <= 'z')) out = "user" + out;
    std::string base = out;
    for (int n = 2; !checkLogin(out).empty() && n < 100; n++) out = base + std::to_string(n);
    return out;
}

// SetPassword wants it hashed: yescrypt (libxcrypt), else SHA-512
static std::string hashPassword(const std::string& pw) {
    static const char alpha[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    char salt[24] = "$6$";
    unsigned char rnd[16] = {};
    FILE* ur = fopen("/dev/urandom", "rb");
    if (!ur || fread(rnd, 1, sizeof(rnd), ur) != sizeof(rnd)) { if (ur) fclose(ur); return ""; }
    fclose(ur);
    for (int i = 0; i < 16; i++) salt[3 + i] = alpha[rnd[i] & 63];
    salt[19] = '$'; salt[20] = 0;
    struct crypt_data* cd = (struct crypt_data*)calloc(1, sizeof(struct crypt_data));
    const char* h = cd ? crypt_r(pw.c_str(), salt, cd) : nullptr;
    std::string out = h && h[0] != '*' ? h : "";
    free(cd);
    return out;
}

static User* fakeUser(const User& u) {
    for (auto& x : fakeUserList())
        if (x.login == u.login) return &x;
    return nullptr;
}

// one AccountsService call on a user; polkit asks when it has to (interactive)
static void userCall(const User& u, const char* method, GVariant* args, Done done) {
    callAsync(sysbus(), "org.freedesktop.Accounts", u.path.c_str(), "org.freedesktop.Accounts.User", method, args,
              [done](bool ok, const std::string& e, GVariant*) {
                  refreshUsers();
                  if (done) done(ok, ok ? "" : e);
              });
}

void createUser(const std::string& login, const std::string& fullName, bool admin, const std::string& password,
                Done done) {
    if (std::string why = checkLogin(login); !why.empty()) { if (done) done(false, why); return; }
    if (fakeUsers()) {
        User u;
        u.login = login;
        u.name = fullName;
        u.admin = admin;
        u.uid = 1000 + fakeUserList().size();
        u.home = "/home/" + login;
        u.shell = "/bin/bash";
        u.path = "/fake/" + login;
        u.passwordMode = password.empty() ? 1 : 0;
        fakeUserList().push_back(u);
        refreshUsers();
        if (done) done(true, "");
        return;
    }
    std::string hash = password.empty() ? "" : hashPassword(password);
    if (!password.empty() && hash.empty()) { if (done) done(false, tr("The password couldn't be encrypted.")); return; }
    callAsync(sysbus(), "org.freedesktop.Accounts", "/org/freedesktop/Accounts", "org.freedesktop.Accounts",
              "CreateUser",
              g_variant_new("(ssi)", login.c_str(), fullName.c_str(), admin ? 1 : 0),
              [hash, done](bool ok, const std::string& e, GVariant* r) {
                  if (!ok || !r) {
                      refreshUsers();
                      if (done) done(false, e);
                      return;
                  }
                  const char* p = nullptr;
                  g_variant_get(r, "(&o)", &p);
                  User u;
                  u.path = p ? p : "";
                  if (hash.empty()) {   // no password yet: they choose one when they first log in
                      userCall(u, "SetPasswordMode", g_variant_new("(i)", 1), done);
                      return;
                  }
                  userCall(u, "SetPassword", g_variant_new("(ss)", hash.c_str(), ""), done);
              });
}

void deleteUser(const User& u, bool removeHome, Done done) {
    if (u.current) { if (done) done(false, tr("You can't delete the account you are using.")); return; }
    if (fakeUsers()) {
        auto& v = fakeUserList();
        v.erase(std::remove_if(v.begin(), v.end(), [&](const User& x) { return x.login == u.login; }), v.end());
        refreshUsers();
        if (done) done(true, "");
        return;
    }
    callAsync(sysbus(), "org.freedesktop.Accounts", "/org/freedesktop/Accounts", "org.freedesktop.Accounts",
              "DeleteUser",
              g_variant_new("(xb)", (gint64)u.uid, removeHome), [done](bool ok, const std::string& e, GVariant*) {
                  refreshUsers();
                  if (done) done(ok, ok ? "" : e);
              });
}

void setUserName(const User& u, const std::string& fullName, Done done) {
    if (fakeUsers()) {
        if (User* x = fakeUser(u)) x->name = fullName;
        refreshUsers();
        if (done) done(true, "");
        return;
    }
    userCall(u, "SetRealName", g_variant_new("(s)", fullName.c_str()), done);
}

void setUserAdmin(const User& u, bool admin, Done done) {
    if (!admin) {   // someone must stay an administrator
        int admins = 0;
        for (auto& x : gUsers) admins += x.admin && !x.locked;
        if (u.admin && admins <= 1) {
            if (done) done(false, tr("This is the only administrator: make another user an administrator first."));
            return;
        }
    }
    if (fakeUsers()) { if (User* x = fakeUser(u)) x->admin = admin; refreshUsers(); if (done) done(true, ""); return; }
    userCall(u, "SetAccountType", g_variant_new("(i)", admin ? 1 : 0), done);
}

void setUserPassword(const User& u, const std::string& password, Done done) {
    if (fakeUsers()) {
        if (User* x = fakeUser(u)) x->passwordMode = 0;
        refreshUsers();
        if (done) done(true, "");
        return;
    }
    std::string hash = hashPassword(password);
    if (hash.empty()) { if (done) done(false, tr("The password couldn't be encrypted.")); return; }
    userCall(u, "SetPassword", g_variant_new("(ss)", hash.c_str(), ""), done);
}

void setUserLocked(const User& u, bool locked, Done done) {
    if (u.current && locked) { if (done) done(false, tr("You can't turn off the account you are using.")); return; }
    if (fakeUsers()) {
        if (User* x = fakeUser(u)) x->locked = locked;
        refreshUsers();
        if (done) done(true, "");
        return;
    }
    userCall(u, "SetLocked", g_variant_new("(b)", locked), done);
}

void setUserAutoLogin(const User& u, bool on, Done done) {
    if (fakeUsers()) {
        for (auto& x : fakeUserList()) x.autoLogin = on && x.login == u.login;
        refreshUsers();
        if (done) done(true, "");
        return;
    }
    userCall(u, "SetAutomaticLogin", g_variant_new("(b)", on), done);
}

void setUserIcon(const User& u, const std::string& file, Done done) {
    if (fakeUsers()) { if (User* x = fakeUser(u)) x->icon = file; refreshUsers(); if (done) done(true, ""); return; }
    userCall(u, "SetIconFile", g_variant_new("(s)", file.c_str()), done);
}

std::vector<std::string> userGroups(const User& u) {
    std::vector<std::string> out;
    if (fakeUsers()) {
        out = {u.login, "users"};
        if (u.admin) out.push_back("wheel");
        return out;
    }
    struct passwd* pw = getpwnam(u.login.c_str());
    if (!pw) return out;
    int n = 64;
    std::vector<gid_t> gs(n);
    if (getgrouplist(u.login.c_str(), pw->pw_gid, gs.data(), &n) < 0) {
        gs.resize(n);
        getgrouplist(u.login.c_str(), pw->pw_gid, gs.data(), &n);
    }
    for (int i = 0; i < n; i++)
        if (struct group* g = getgrgid(gs[i])) out.push_back(g->gr_name);
    return out;
}

// passwd on a pseudo-terminal (it reads the passwords from one), in a thread; the answer comes back on
// the UI thread (pump()). Prompts are read in the C locale.
void changeOwnPassword(const std::string& current, const std::string& fresh, Done done) {
    if (fakeUsers()) {
        bool ok = current == "old";   // tests: "old" is the current password
        if (done) done(ok, ok ? "" : tr("The current password is not correct."));
        return;
    }
    struct Job { std::string cur, fresh; Done done; bool ok = false; std::string err; };
    auto* job = new Job{current, fresh, std::move(done)};
    std::thread([job] {
        int master = -1;
        pid_t pid = forkpty(&master, nullptr, nullptr, nullptr);
        if (pid == 0) {
            setenv("LC_ALL", "C", 1);
            execlp("passwd", "passwd", (char*)nullptr);
            _exit(127);
        }
        std::string out;
        int stage = 0;   // 0 current, 1 new, 2 again
        size_t answered = 0;
        if (pid > 0) {
            char buf[512];
            for (;;) {
                pollfd pf{master, POLLIN, 0};
                if (poll(&pf, 1, 20000) <= 0) break;
                ssize_t n = read(master, buf, sizeof buf);
                if (n <= 0) break;
                out.append(buf, (size_t)n);
                // what came since the last answer, ending in "...: " = a prompt
                std::string low = out.substr(answered);
                while (!low.empty() && (low.back() == ' ' || low.back() == '\r')) low.pop_back();
                if (low.empty() || low.back() != ':') continue;
                for (char& c : low) c = (char)tolower((unsigned char)c);
                std::string line;
                if (low.find("current") != std::string::npos ||
                    (stage == 0 && low.find("password") != std::string::npos &&
                                                                 low.find("new") == std::string::npos))
                    line = job->cur, stage = 1;
                else if (low.find("retype") != std::string::npos || low.find("again") != std::string::npos)
                    line = job->fresh, stage = 3;
                else if (low.find("new") != std::string::npos)
                    line = job->fresh, stage = 2;
                else
                    continue;
                line += "\n";
                if (write(master, line.data(), line.size()) < 0) break;
                out += "\n";
                answered = out.size();
            }
            int st = 0;
            waitpid(pid, &st, 0);
            job->ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
            close(master);
        }
        if (!job->ok) {
            // the last thing passwd said that isn't a prompt
            std::istringstream in(out);
            std::string l, last;
            while (std::getline(in, l)) {
                while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
                if (!l.empty() && l.back() != ':') last = l;
            }
            std::string low = out;   // everything it said: the reason comes before "password unchanged"
            for (char& c : low) c = (char)tolower((unsigned char)c);
            if (low.find("do not match") != std::string::npos)
                job->err = tr("The new passwords don't match.");
            else if (low.find("authentication token manipulation") != std::string::npos ||
                     low.find("authentication failure") != std::string::npos)
                job->err = tr("The current password is not correct.");
            else if (low.find("bad password") != std::string::npos || low.find("too short") != std::string::npos ||
                     low.find("dictionary") != std::string::npos || low.find("palindrome") != std::string::npos ||
                     low.find("simplistic") != std::string::npos)
                job->err = tr("The new password is too simple: make it longer, or mix letters, digits and symbols.");
            else
                job->err = last.empty() ? tr("The password couldn't be changed.") : last;
        }
        g_idle_add([](gpointer d) -> gboolean {
            auto* j = static_cast<Job*>(d);
            if (j->done) j->done(j->ok, j->err);
            delete j;
            return G_SOURCE_REMOVE;
        }, job);
    }).detach();
}

// ============================================================== storage
void refreshVolumes() {
    gVolumes.clear();
    FILE* f = setmntent("/proc/self/mounts", "r");
    if (!f) return;
    std::set<std::string> seen;
    while (mntent* m = getmntent(f)) {
        std::string dev = m->mnt_fsname, dir = m->mnt_dir, type = m->mnt_type;
        if (dev.rfind("/dev/", 0) != 0 || dev.rfind("/dev/loop", 0) == 0) continue;   // real disks only (no snaps)
        if (dir.rfind("/boot", 0) == 0 || dir.rfind("/snap", 0) == 0 || dir.rfind("/var/snap", 0) == 0) continue;
        if (!seen.insert(dev).second) continue;
        struct statvfs s {};
        if (statvfs(dir.c_str(), &s) != 0 || s.f_blocks == 0) continue;
        gVolumes.push_back({dir, dev, type, (uint64_t)s.f_blocks * s.f_frsize, (uint64_t)s.f_bavail * s.f_frsize});
    }
    endmntent(f);
}

// ========================================================== login items
static std::string desktopValue(const std::string& file, const char* key) {
    std::ifstream f(file);
    std::string line, k = std::string(key) + "=";
    bool inEntry = false;
    while (std::getline(f, line)) {
        if (!line.empty() && line[0] == '[') inEntry = line == "[Desktop Entry]";
        else if (inEntry && line.rfind(k, 0) == 0) return line.substr(k.size());
    }
    return "";
}
static std::string userAutostart() {
    const char* x = getenv("XDG_CONFIG_HOME");
    return (x && *x ? std::string(x) : sysinfo::homeDir() + "/.config") + "/autostart";
}
void refreshLoginItems() {
    gLogin.clear();
    std::map<std::string, std::string> files;   // id -> winning file (user overrides system)
    std::error_code ec;
    for (const char* dir : {"/etc/xdg/autostart"})
        for (auto& e : fs::directory_iterator(dir, ec))
            if (e.path().extension() == ".desktop") files[e.path().filename()] = e.path();
    for (auto& e : fs::directory_iterator(userAutostart(), ec))
        if (e.path().extension() == ".desktop") files[e.path().filename()] = e.path();
    for (auto& [id, file] : files) {
        if (desktopValue(file, "NoDisplay") == "true") continue;
        std::string only = desktopValue(file, "OnlyShowIn");
        if (!only.empty() && only.find("GNOME") == std::string::npos) continue;
        LoginItem li;
        li.id = id;
        li.name = desktopValue(file, "Name");
        li.exec = desktopValue(file, "Exec");
        li.enabled = desktopValue(file, "Hidden") != "true" &&
            desktopValue(file, "X-GNOME-Autostart-enabled") != "false";
        if (!li.name.empty()) gLogin.push_back(li);
    }
    std::sort(gLogin.begin(), gLogin.end(), [](const LoginItem& a, const LoginItem& b) { return a.name < b.name; });
}
void setLoginItemEnabled(const std::string& id, bool on) {
    // copy the system entry into the user's autostart dir and flip Hidden
    std::string user = userAutostart() + "/" + id, src = user;
    if (access(user.c_str(), R_OK) != 0) src = "/etc/xdg/autostart/" + id;
    std::ifstream in(src);
    std::string line, out;
    bool inEntry = false, wrote = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') {
            if (inEntry && !wrote) { out += std::string("Hidden=") + (on ? "false" : "true") + "\n"; wrote = true; }
            inEntry = line == "[Desktop Entry]";
        } else if (inEntry && (line.rfind("Hidden=", 0) == 0 || line.rfind("X-GNOME-Autostart-enabled=", 0) == 0)) {
            if (line.rfind("Hidden=", 0) == 0) {
                out += std::string("Hidden=") + (on ? "false" : "true") + "\n";
                wrote = true;
            }
            continue;
        }
        out += line + "\n";
    }
    if (inEntry && !wrote) out += std::string("Hidden=") + (on ? "false" : "true") + "\n";
    std::error_code ec;
    fs::create_directories(userAutostart(), ec);
    std::ofstream(user) << out;
    refreshLoginItems();
}

// ============================================================= printers
static std::string run(const std::string& cmd) {
    std::string out;
    if (FILE* p = popen(cmd.c_str(), "r")) {
        char buf[512];
        while (fgets(buf, sizeof buf, p)) out += buf;
        pclose(p);
    }
    return out;
}
void refreshPrinters() {
    gPrinters.clear();
    std::string def = run("LC_ALL=C lpstat -d 2>/dev/null");
    auto c = def.find(": ");
    std::string defName = c == std::string::npos ? "" : def.substr(c + 2);
    while (!defName.empty() && (defName.back() == '\n' || defName.back() == ' ')) defName.pop_back();
    std::string all = run("LC_ALL=C lpstat -p 2>/dev/null");
    size_t pos = 0;
    while ((pos = all.find("printer ", pos)) != std::string::npos) {
        size_t e = all.find('\n', pos);
        std::string line = all.substr(pos + 8, e - pos - 8);
        std::string name = line.substr(0, line.find(' '));
        // English (kept in Printer::state); shown through tr()
        std::string state = line.find("idle") != std::string::npos ? N_("Idle")
                          : line.find("printing") != std::string::npos ? N_("Printing")
                          : line.find("disabled") != std::string::npos ? N_("Paused") : N_("Ready");
        gPrinters.push_back({name, state, name == defName});
        pos = e == std::string::npos ? all.size() : e;
    }
}
void setDefaultPrinter(const std::string& name) {
    std::string safe;
    for (char ch : name)
        if (isalnum((unsigned char)ch) || ch == '_' || ch == '-' || ch == '.') safe += ch;
    if (safe.empty()) return;
    run("lpoptions -d '" + safe + "' >/dev/null 2>&1");
    refreshPrinters();
}

} // namespace sphere::sys
