// System Settings: Wi-Fi, Bluetooth, Network, VPN and Firewall
#include "settings.h"

namespace settings {

// ---------------------------------------------------------------- Wi-Fi
void SystemSettings::joinWifi(const S::WifiNet& n) {
    std::string ssid = n.ssid;
    auto done = [this, ssid](bool ok, const std::string& err) {
        if (!ok) alert(trf("Couldn't join “%1”", ssid),
                       err.empty() ? tr("The network didn't accept the connection.") : err);
        redraw();
    };
    if (n.known || !n.secure) {
        S::wifiConnect(ssid, "", done);
        return;
    }
    ask(trf("The Wi-Fi network “%1” requires a password.", ssid), tr("Enter the password to join the network."),
        tr("Join"), true,
        [ssid, done](const std::string& pw) { S::wifiConnect(ssid, pw, done); });
}

Page SystemSettings::wifiPage() {
    const S::Wifi& w = S::wifi();
    Page p;
    p.heroTitle = tr("Wi-Fi");
    p.heroText = tr("Set up Wi-Fi to wirelessly connect this computer to the internet. Turn on Wi-Fi, then choose a network to join.");
    p.heroIcon = "wifi";
    p.heroTile = cBlue;
    if (!w.present) {
        p.groups.push_back({"", "", {value(tr("Wi-Fi"), tr("No Wi-Fi hardware installed"))}});
        return p;
    }
    Group g;
    g.rows.push_back(withIcon(toggle(tr("Wi-Fi"), w.enabled, [](bool v) { S::setWifiEnabled(v); }), "wifi", cBlue));
    if (w.enabled) {
        for (auto& n : w.nets)
            if (n.active) {
                Row r = link(n.ssid, [this, s = n.ssid] { push(s, [this, s] { return wifiDetail(s); }, true); });
                r.detail = tr("Connected");
                if (n.secure) r.trail.push_back("lock.fill");
                r.trail.push_back(sys::wifiSymbol(n.strength));
                g.rows.push_back(r);
            }
        if (w.connecting && w.current.empty()) {
            g.rows.push_back(value(tr("Connecting…"), ""));
            g.rows.back().busy = true;
        }
    }
    p.groups.push_back(g);
    if (!w.enabled) return p;

    Group known{tr("Known Networks")}, other{tr("Other Networks")};
    other.busy = S::wifiScanning();   // looking for networks: a spinner by the list
    for (auto& n : w.nets) {
        if (n.active) continue;
        Row r = link(n.ssid, [this, n] { joinWifi(n); });
        if (n.secure) r.trail.push_back("lock.fill");
        r.trail.push_back(sys::wifiSymbol(n.strength));
        r.value = n.strength >= 70 ? "" : n.strength >= 40 ? tr("Fair") : tr("Weak");
        (n.known ? known : other).rows.push_back(r);
    }
    if (!known.rows.empty()) p.groups.push_back(known);
    if (other.rows.empty())
        other.rows.push_back(value(other.busy ? tr("Searching…") : tr("No other networks found"), ""));
    other.rows.push_back(button(tr("Join a hidden network"), tr("Other…"), [this] {
        ask(tr("Find and join a Wi-Fi network."), tr("Enter the name of the network you want to join."), tr("Next"),
            false,
            [this](const std::string& ssid) {
                if (ssid.empty()) return;
                S::WifiNet n;
                n.ssid = ssid;
                n.secure = true;
                joinWifi(n);
            });
    }));
    p.groups.push_back(other);
    return p;
}

Page SystemSettings::wifiDetail(const std::string& ssid) {
    Page p;
    const S::NetDev* dev = nullptr;
    for (auto& d : S::netDevices())
        if (d.iface == S::wifi().device) dev = &d;
    bool active = S::wifi().current == ssid;
    Group g;
    g.rows.push_back(withIcon(value(ssid, active ? tr("Connected") : tr("Not Connected")), "wifi", cBlue));
    if (active && dev) {
        g.rows.push_back(value(tr("IP address"), dev->ip4.empty() ? "—" : dev->ip4));
        g.rows.push_back(value(tr("Wi-Fi address"), dev->mac));
        g.rows.push_back(value(tr("Interface"), dev->iface));
    }
    p.groups.push_back(g);
    Group a;
    if (active) a.rows.push_back(button(tr("Disconnect from this network"), tr("Disconnect"), [this] {
        S::wifiDisconnect();
        back();
    }));
    Row forget = button(tr("Remove the saved password and settings"), tr("Forget This Network…"), [this, ssid] {
        S::wifiForget(ssid);
        back();
    });
    forget.danger = true;
    a.rows.push_back(forget);
    p.groups.push_back(a);
    return p;
}

// ------------------------------------------------------------ Bluetooth
std::string btSym(const std::string& icon) {
    if (icon.find("audio") != std::string::npos || icon.find("headset") != std::string::npos) return "headphones";
    if (icon.find("mouse") != std::string::npos) return "computermouse.fill";
    if (icon.find("keyboard") != std::string::npos) return "keyboard.fill";
    if (icon.find("phone") != std::string::npos) return "smartphone";
    if (icon.find("computer") != std::string::npos) return "desktopcomputer";
    if (icon.find("game") != std::string::npos) return "gamecontroller.fill";
    return "bluetooth";
}

Page SystemSettings::bluetoothPage() {
    const S::Bluetooth& b = S::bluetooth();
    Page p;
    p.heroTitle = tr("Bluetooth");
    p.heroText = tr("Connect to accessories you can use for activities such as streaming music, typing, and gaming.");
    p.heroIcon = "bluetooth";
    p.heroTile = cBlue;
    if (!b.present) {
        p.groups.push_back({"", "", {value(tr("Bluetooth"), tr("No Bluetooth adapter found"))}});
        return p;
    }
    Group g;
    g.rows.push_back(withIcon(toggle(tr("Bluetooth"), b.powered, [](bool v) {
        S::setBluetoothPowered(v);
        if (v) S::setBluetoothDiscovering(true);
    }, b.powered ? trf("Discoverable as “%1” while Bluetooth settings are open", b.alias) : ""), "bluetooth", cBlue));
    p.groups.push_back(g);
    if (!b.powered) return p;
    Group mine{tr("My Devices")}, near{tr("Nearby Devices")};
    near.busy = b.discovering;   // looking for devices: a spinner by the list
    auto failed = [this](const char* what) {   // what: English
        return [this, what](bool ok, const std::string& e) {
            if (!ok) alert(tr(what), e);
            redraw();
        };
    };
    for (auto& d : b.devices) {
        Row r;
        r.kind = Kind::Button;
        r.label = d.name;
        r.icon = btSym(d.icon);
        r.tile = d.connected ? cBlue : cGray;
        r.enabled = !d.busy;
        std::string path = d.path;
        if (d.paired) {
            r.detail = d.busy ? tr("Connecting…") : d.connected
                ? (d.battery >= 0 ? trf("Connected · %1%%", d.battery) : tr("Connected"))
                                                               : tr("Not Connected");
            r.button = d.connected ? tr("Disconnect") : tr("Connect");
            bool c = d.connected;
            r.act = [this, path, c, failed] {
                S::btConnect(path, !c, failed(c ? N_("Couldn't disconnect") : N_("Connection failed")));
                redraw();
            };
            mine.rows.push_back(r);
        } else {
            r.button = d.busy ? tr("Connecting…") : tr("Connect");
            r.act = [this, path, failed] {
                S::btPair(path, failed(N_("Pairing failed")));
                redraw();
            };
            near.rows.push_back(r);
        }
    }
    if (!mine.rows.empty()) p.groups.push_back(mine);
    if (near.rows.empty()) {
        near.rows.push_back(value(b.discovering ? tr("Searching…") : tr("No devices found"), ""));
    }
    p.groups.push_back(near);
    return p;
}

// ------------------------------------------------------------- Network
Page SystemSettings::networkPage() {
    Page p;
    Group g;
    for (auto& d : S::netDevices()) {
        std::string sym = d.kind == "Wi-Fi" ? "wifi" : d.kind == "Bluetooth" ? "bluetooth" : d.kind == "Ethernet"
            ? "cable.connector" : "globe";
        Row r = link(d.kind == "Wi-Fi" || d.kind == "Ethernet" ? tr(d.kind) : trf("%1 (%2)", tr(d.kind), d.iface),
                     [this, d] {
            push(d.kind, [d] {   // d.kind: English (sphere/system.h), translated when shown
                Page q;
                Group g;
                g.rows.push_back(value(tr("Status"), tr(d.state)));
                if (!d.connection.empty()) g.rows.push_back(value(tr("Connection"), d.connection));
                g.rows.push_back(value(tr("Interface"), d.iface));
                if (!d.ip4.empty()) g.rows.push_back(value(tr("IP address"), d.ip4));
                if (!d.mac.empty()) g.rows.push_back(value(tr("Hardware address"), d.mac));
                q.groups.push_back(g);
                return q;
            });
        });
        r.detail = d.connected ? (d.connection.empty() ? tr("Connected") : trf("Connected · %1", d.connection))
            : tr(d.state);
        r.icon = sym;
        r.tile = d.connected ? (d.kind == "Wi-Fi" ? cBlue : cGreen) : cGray;
        g.rows.push_back(r);
    }
    if (g.rows.empty()) g.rows.push_back(value(tr("No network interfaces"), ""));
    p.groups.push_back(g);
    p.groups.push_back(vpnGroup());
    Group f;
    static const bool fw = serviceActive("ufw") || serviceActive("firewalld");
    f.rows.push_back(withIcon(value(tr("Firewall"), fw ? tr("Active") : tr("Inactive")), "shield.lefthalf.filled",
                              cGray));
    f.rows.push_back(withIcon(value(tr("Local hostname"), S::machine().hostname + ".local"), "desktopcomputer", cGray));
    p.groups.push_back(f);
    return p;
}

// ----------------------------------------------------------------- VPN
// "WireGuard · vpn.example.com", or what it is doing
static std::string vpnStatus(const S::Vpn& v) {
    if (v.connecting) return tr("Connecting…");
    if (v.active) return v.kind.empty() ? tr("Connected") : trf("Connected · %1", v.kind);
    if (v.server.empty()) return v.kind;
    return v.kind.empty() ? v.server : v.kind + " · " + v.server;
}

Group SystemSettings::vpnGroup() {
    Group g{tr("VPN")};
    for (auto& v : S::vpns()) {
        S::Vpn vc = v;
        Row r = toggle(v.name, v.active || v.connecting, [this, vc](bool on) {
            if (on) connectVpn(vc);
            else S::vpnDisconnect(vc.path, [this](bool ok, const std::string& e) {
                if (!ok) alert(tr("Couldn't disconnect"), e);
                S::refreshNetwork();
                redraw();
            });
        }, vpnStatus(v));
        r.icon = "lock.fill";
        r.tile = v.active ? cBlue : cGray;
        std::string path = v.path, name = v.name;
        r.act = [this, path, name] { push(name, [this, path] { return vpnDetail(path); }, true); };   // the ⓘ button
        g.rows.push_back(r);
    }
    g.rows.push_back(withIcon(link(tr("Add VPN Configuration…"), [this] {
        push(N_("Add VPN Configuration"), [this] { return addVpnPage(); });
    }),
                              "plus", cGray));
    return g;
}

void SystemSettings::connectVpn(const S::Vpn& v) {
    // no secret agent in Velocity OS: a VPN that needs a password gets it here first, then keeps it
    if (v.needsPassword) {
        askVpnLogin(v, [this, v] {
            S::Vpn again = v;
            again.needsPassword = false;
            connectVpn(again);
        });
        return;
    }
    vpnWatch_ = v.path;
    vpnWatchT_ = now();
    vpnWatchSeen_ = false;
    std::string name = v.name;
    S::vpnConnect(v.path, [this, name](bool ok, const std::string& e) {
        if (!ok) {
            vpnWatch_.clear();
            alert(trf("Couldn't connect to “%1”", name), e);
        }
        S::refreshNetwork();
        redraw();
    });
    redraw();
}

void SystemSettings::askVpnLogin(const S::Vpn& v, std::function<void()> then) {
    std::string uuid = v.uuid, name = v.name;
    auto withPassword = [this, uuid, name, then](std::string user) {
        ask(tr("Password"), trf("The password for “%1”. It is kept with the VPN's settings.", name), tr("OK"), true,
            [this, uuid, user, then](const std::string& pw) {
                S::vpnSetPassword(uuid, user, pw, [this, then](bool ok, const std::string& e) {
                    if (!ok) { alert(tr("Couldn't save the password"), e); return; }
                    S::refreshNetwork();
                    if (then) then();
                    redraw();
                });
            });
    };
    ask(tr("User Name"), trf("Your user name on “%1”.", name), tr("Continue"), false,
        [withPassword](const std::string& user) { withPassword(user); }, v.user);
}

Page SystemSettings::vpnDetail(const std::string& path) {
    Page p;
    const S::Vpn* vp = nullptr;
    for (auto& x : S::vpns())
        if (x.path == path) vp = &x;
    if (!vp) {   // removed
        p.groups.push_back({"", "", {value(tr("This VPN configuration was removed."), "")}});
        return p;
    }
    S::Vpn v = *vp;
    Group g;
    Row head = toggle(v.name, v.active || v.connecting, [this, v](bool on) {
        if (on) connectVpn(v);
        else S::vpnDisconnect(v.path, [this](bool, const std::string&) { S::refreshNetwork(); redraw(); });
    }, v.connecting ? tr("Connecting…") : v.active ? tr("Connected") : tr("Not Connected"));
    head.icon = "lock.fill";
    head.tile = v.active ? cBlue : cGray;
    g.rows.push_back(head);
    g.rows.push_back(value(tr("Type"), v.kind.empty() ? "—" : v.kind));
    if (!v.server.empty()) g.rows.push_back(value(tr("Server"), v.server));
    if (!v.user.empty()) g.rows.push_back(value(tr("User name"), v.user));
    if (v.active)
        for (auto& d : S::netDevices())
            if (d.connection == v.name && !d.ip4.empty()) g.rows.push_back(value(tr("IP address"), d.ip4));
    p.groups.push_back(g);
    Group a;
    if (v.kind != "WireGuard" && (v.kind != "OpenVPN" || !v.user.empty() || v.needsPassword))   // password logins
        a.rows.push_back(button(tr("User name and password"), tr("Change…"), [this, v] { askVpnLogin(v, nullptr); }));
    static const bool editor = system("command -v nm-connection-editor >/dev/null 2>&1") == 0;
    if (editor) {
        std::string uuid = v.uuid;
        a.rows.push_back(button(tr("Certificates, routes and other options"), tr("Edit…"), [uuid] {
            std::string cmd = "nm-connection-editor --edit=" + uuid + " >/dev/null 2>&1 &";
            if (system(cmd.c_str()) != 0) {}
        }));
    }
    std::string name = v.name;
    Row rm = button(tr("Remove this VPN and its settings"), tr("Remove VPN…"), [this, path, name] {
        confirm(trf("Remove “%1”?", name), tr("Its settings, keys and saved password are deleted from this computer."),
                tr("Remove"),
                [this, path] {
                    S::vpnDelete(path, [this](bool ok, const std::string& e) {
                        if (!ok) alert(tr("Couldn't remove the VPN"), e);
                        S::refreshNetwork();
                        back();
                        redraw();
                    });
                });
    });
    rm.danger = true;
    a.rows.push_back(rm);
    p.groups.push_back(a);
    return p;
}

void SystemSettings::vpnCreated(bool ok, const std::string& err) {
    if (!ok) {
        alert(tr("Couldn't add the VPN"), err);
        return;
    }
    S::refreshNetwork();
    // back to Network, where it is listed
    while (stack_.size() > 1) back();
    redraw();
}

void SystemSettings::importVpn() {
    auto take = [this](std::vector<std::string> paths) {
        if (paths.empty()) return;   // cancelled
        S::vpnImport(paths[0], [this](bool ok, const std::string& e) { vpnCreated(ok, e); });
    };
    if (openFile(tr("Choose a VPN Configuration"), {}, sysinfo::homeDir() + "/Downloads",
                 "VPN | *.ovpn *.conf *.pcf *.OVPN *.CONF", take))
        return;
    alert(tr("No file chooser"), tr("Install xdg-desktop-portal-gtk (or zenity)."));
}

Page SystemSettings::addVpnPage() {
    Page p;
    p.heroTitle = tr("VPN");
    p.heroText = tr("Import the configuration file your VPN provider or administrator gave you, or enter the settings yourself.");
    p.heroIcon = "lock.fill";
    p.heroTile = cBlue;
    Group f;
    f.rows.push_back(withIcon(withDetail(link(tr("Import from File…"), [this] { importVpn(); }),
                                         tr("WireGuard (.conf), OpenVPN (.ovpn), Cisco (.pcf) and others")),
                              "document", cBlue));
    p.groups.push_back(f);
    Group m{tr("Enter Settings")};
    m.rows.push_back(withIcon(link("WireGuard", [this] {
        wgDraft_ = S::WireGuardConf{};
        wgDraft_.name = "WireGuard";
        push("WireGuard", [this] { return wireguardForm(); }, true);
    }), "lock.fill", cGray));
    auto plugins = S::vpnPlugins();
    for (auto& pl : plugins) {
        if (!S::vpnSimplePlugin(pl.name)) continue;
        std::string name = pl.name, label = pl.label;
        m.rows.push_back(withIcon(link(label, [this, name, label] {
            vpnDraft_ = S::VpnSettings{};
            vpnDraft_.plugin = name;
            vpnDraft_.name = label;
            push(label, [this, name] { return vpnForm(name); }, true);
        }), "lock.fill", cGray));
    }
    p.groups.push_back(m);
    // the rest: what is installed, and how to get more
    std::string others;
    for (auto& pl : plugins)
        if (!S::vpnSimplePlugin(pl.name)) others += (others.empty() ? "" : ", ") + pl.label;
    Group o;
    o.subtitle = others.empty()
        ? tr("Other kinds of VPN need their NetworkManager plugin, such as network-manager-openvpn.")
                                : trf("%1: import its configuration file. Other kinds need their NetworkManager plugin.", others);
    static const bool editor = system("command -v nm-connection-editor >/dev/null 2>&1") == 0;
    if (editor)
        o.rows.push_back(withIcon(link(tr("Other Settings in Connection Editor…"), [] {
            if (system("nm-connection-editor --create --type=vpn >/dev/null 2>&1 &") != 0) {}
        }), "network", cGray));
    if (!o.rows.empty() || !o.subtitle.empty()) p.groups.push_back(o);
    return p;
}

// a text field as a row: its value, edited in a sheet
static std::string shortKey(const std::string& k) {
    return k.size() > 16 ? k.substr(0, 8) + "…" + k.substr(k.size() - 6) : k;
}

Page SystemSettings::wireguardForm() {
    Page p;
    auto field = [this](std::string label, std::string* dst, std::string shown, std::string hint, bool secret = false) {
        std::string l = label;
        return link(label, [this, l, dst, hint, secret] {
            ask(l, hint, tr("OK"), secret, [this, dst](const std::string& v) {
                *dst = v;
                redraw();
            }, secret ? "" : *dst);
        }, shown);
    };
    auto& d = wgDraft_;
    Group n;
    n.rows.push_back(field(tr("Name"), &d.name, d.name, tr("The name shown in the menu bar and in Network settings.")));
    p.groups.push_back(n);
    Group me{tr("This Computer (Interface)")};
    me.rows.push_back(field(tr("Private key"), &d.privateKey, d.privateKey.empty() ? tr("Required") : "••••••••",
                            tr("Paste the private key from your configuration, or generate a new one."), true));
    std::string pub = S::wireguardPublicKey(d.privateKey);
    if (!d.privateKey.empty()) {
        Row r = value(tr("Public key"), pub.empty() ? tr("Not a valid key") : shortKey(pub));
        if (!pub.empty()) r.detail = tr("Give this one to the server's administrator");
        me.rows.push_back(r);
    }
    if (d.privateKey.empty())
        me.rows.push_back(button(tr("No key yet?"), tr("Generate Key Pair"), [this] {
            std::string k = S::wireguardGenerateKey();
            if (k.empty()) alert(tr("Couldn't make a key"), tr("Install wireguard-tools (or openssl)."));
            wgDraft_.privateKey = k;
            redraw();
        }));
    me.rows.push_back(field(tr("IP addresses"), &d.address, d.address.empty() ? tr("Required") : d.address,
                            tr("This computer's address in the VPN, such as 10.0.0.2/32 (several: separate them with commas).")));
    me.rows.push_back(field(tr("DNS servers"), &d.dns, d.dns.empty() ? tr("Automatic") : d.dns,
                            tr("Name servers to use while connected, such as 10.0.0.1 (optional).")));
    p.groups.push_back(me);
    Group peer{tr("Server (Peer)")};
    peer.rows.push_back(field(tr("Public key"), &d.publicKey,
                              d.publicKey.empty() ? tr("Required") : shortKey(d.publicKey),
                              tr("The server's public key.")));
    peer.rows.push_back(field(tr("Endpoint"), &d.endpoint, d.endpoint.empty() ? tr("Required") : d.endpoint,
                              tr("The server's address and port, such as vpn.example.com:51820.")));
    peer.rows.push_back(field(tr("Allowed IPs"), &d.allowedIps, d.allowedIps.empty() ? tr("All traffic") : d.allowedIps,
                              tr("What goes through the VPN: leave empty for all traffic (0.0.0.0/0, ::/0), or list networks "
                                 "such as 10.0.0.0/24.")));
    peer.rows.push_back(field(tr("Preshared key"), &d.presharedKey, d.presharedKey.empty() ? tr("None") : "••••••••",
                              tr("An extra shared secret, if the server uses one (optional)."), true));
    p.groups.push_back(peer);
    Group c;
    bool ready = !pub.empty() && !d.address.empty() && !d.publicKey.empty() && !d.endpoint.empty();
    Row create = button(ready ? tr("Ready to add") : tr("Fill in the required settings"), tr("Create"), [this] {
        S::vpnAddWireGuard(wgDraft_, [this](bool ok, const std::string& e) { vpnCreated(ok, e); });
    });
    create.primary = true;
    create.enabled = ready;
    c.rows.push_back(create);
    p.groups.push_back(c);
    return p;
}

Page SystemSettings::vpnForm(const std::string& plugin) {
    Page p;
    auto& d = vpnDraft_;
    auto field = [this](std::string label, std::string* dst, std::string shown, std::string hint, bool secret = false) {
        std::string l = label;
        return link(label, [this, l, dst, hint, secret] {
            ask(l, hint, tr("OK"), secret, [this, dst](const std::string& v) {
                *dst = v;
                redraw();
            }, secret ? "" : *dst);
        }, shown);
    };
    Group g;
    g.rows.push_back(field(tr("Name"), &d.name, d.name, tr("The name shown in the menu bar and in Network settings.")));
    g.rows.push_back(field(tr("Server"), &d.server, d.server.empty() ? tr("Required") : d.server,
                           tr("The VPN server's name or address, such as vpn.example.com.")));
    g.rows.push_back(field(tr("User name"), &d.user, d.user.empty() ? tr("Required") : d.user,
                           tr("Your user name on the VPN.")));
    g.rows.push_back(field(tr("Password"), &d.password, d.password.empty() ? tr("Ask when connecting") : "••••••••",
                           tr("Kept with the VPN's settings. Leave it empty to be asked when you connect."), true));
    if (plugin == "l2tp")
        g.rows.push_back(field(tr("Shared secret"), &d.sharedSecret, d.sharedSecret.empty() ? tr("None") : "••••••••",
                               tr("The IPsec pre-shared key, if the server uses L2TP over IPsec."), true));
    p.groups.push_back(g);
    if (plugin == "pptp") {
        Group w;
        w.subtitle = tr("PPTP is not secure: use it only if the server offers nothing else.");
        p.groups.push_back(w);
    }
    Group c;
    bool ready = !d.server.empty() && !d.user.empty();
    Row create = button(ready ? tr("Ready to add") : tr("Fill in the required settings"), tr("Create"), [this] {
        S::vpnAdd(vpnDraft_, [this](bool ok, const std::string& e) { vpnCreated(ok, e); });
    });
    create.primary = true;
    create.enabled = ready;
    c.rows.push_back(create);
    p.groups.push_back(c);
    return p;
}

// ------------------------------------------------------------ Firewall
// ufw through sphere::fw. Changes go through pkexec (an administrator, kept a few minutes); the rules
// are read through the status helper. The shell asks about apps that start accepting connections
// (firewall.dontAsk turns that off); their answers are listed here to forget.
namespace {
std::string protoName(const std::string& p) { return p == "udp" ? "UDP" : p == "tcp" ? "TCP" : tr("TCP and UDP"); }
// a process by the app it belongs to: the installed app whose executable it is, else its own name
std::string listenerName(const sphere::fw::Listener& l) {
    if (l.pid < 0) return tr("System Service");
    std::string base = l.exe.substr(l.exe.rfind('/') + 1);
    for (auto& a : sphere::apps::all())
        if (!a.exec.empty() && (a.exec == base || a.exec == l.comm)) return a.displayName();
    return !l.comm.empty() ? l.comm : base;
}
}

void SystemSettings::firewallDone(bool ok, const std::string& err, const std::string& what) {
    fwBusy_ = false;
    fwListenAt_ = -100;
    // pkexec's dialog was closed: nothing to say
    if (!ok && err.find("Not authorized") == std::string::npos && err.find("dismissed") == std::string::npos)
        alert(what, err);
    redraw();
}

void SystemSettings::addFirewallRule() {
    ask(tr("Allow a Port"),
        tr("Other computers can connect to this port: 8080/tcp, 53/udp, or a range such as 6000:6010/tcp."),
        tr("Allow"), false, [this](const std::string& in) {
            std::string t = in;
            while (!t.empty() && t.back() == ' ') t.pop_back();
            while (!t.empty() && t.front() == ' ') t.erase(0, 1);
            std::string port = t.substr(0, t.find(' ')),
                name = t.find(' ') == std::string::npos ? "" : t.substr(t.find(' ') + 1);
            if (port.empty()) return;
            fwBusy_ = true;
            sphere::fw::add("allow", port, name, [this, port](bool ok, const std::string& e) {
                firewallDone(ok, e.rfind("Not a port", 0) == 0
                             ? trf("“%1” isn't a port. Type a number from 1 to 65535, with /tcp or /udp if you like.",
                                   port) : e,
                             tr("Couldn't add the rule"));
            });
            redraw();
        }, "", [](const std::string& in) {
            return in.find_first_not_of(' ') == std::string::npos ? std::string(" ") : std::string();
        });
}

Page SystemSettings::firewallPage() {
    namespace fw = sphere::fw;
    const fw::State& st = fw::state();
    if (now() - fwListenAt_ > 4) {   // (every few seconds: the page is built on each redraw)
        fwListeners_ = fw::listeners(true, true);
        fw::owners(fwListeners_);
        fwListenAt_ = now();
    }
    bool on = st.installed && st.enabled, open = st.incoming == "allow";
    Page p;
    Group g;
    {   // how it stands: a shield, and what that means
        Row hero;
        hero.kind = Kind::Custom;
        hero.height = 84;
        std::string title = !st.read ? tr("Firewall") : !st.installed ? tr("Firewall Isn't Installed") : on
            ? tr("Firewall Is On") : tr("Firewall Is Off");
        std::string sub = !st.installed ? tr("Install ufw to block connections you didn't allow.")
                        : !on ? tr("Other computers can connect to any app that waits for them.")
                        : open ? tr("On, but connections get in unless a rule blocks them.")
                        : tr("Connections from other computers are blocked unless you allow them.");
        Color c = !on ? cGray : open ? cOrange : cGreen;
        std::string sym = !on ? "shield.slash.fill" : open ? "exclamationmark.shield.fill" : "checkmark.shield.fill";
        hero.custom = [this, title, sub, c, sym](ui::Node& n) {
            auto& L = layout();
            auto& R = r();
            n.row().align(YGAlignCenter).pad(16, 0).gap(16);
            ui::Node& ic = L.box().size(52, 52);
            ic.onPaint([this, &R, c, sym](const Rect& f) {
                R.shadow(f.offset(0, 2), 26, 6, c.alpha(0.35f));
                R.rectGradient(f, 26, lighter(c), c);
                symbol(f.inset(12), sym, Color::white(), 0);
            });
            n.add(ic);
            ui::Node& col = L.box().column().gap(3).grow().shrink(1);
            col.add(L.label(title, Semibold, 17, kInk));
            col.add(L.label(sub, Regular, 12.5f, kInk2));
            n.add(col);
        };
        g.rows.push_back(hero);
    }
    if (st.read && !st.installed) {
        std::string cmd = upd::detect() == upd::Pm::Pacman ? "sudo pacman -S ufw" : "sudo apt install ufw";
        g.rows.push_back(withDetail(value(tr("To install it"), cmd),
                                    tr("Type it in Terminal, then open this pane again")));
    } else {
        Row t = toggle(tr("Firewall"), on, [this](bool v) {
            fwBusy_ = true;
            fw::setEnabled(v, [this, v](bool ok, const std::string& e) {
                firewallDone(ok, e, v ? tr("Couldn't turn the firewall on") : tr("Couldn't turn the firewall off"));
            });
            redraw();
        }, tr("Changes ask for an administrator's password"));
        t.enabled = st.installed && !fwBusy_;
        t.busy = fwBusy_;
        g.rows.push_back(t);
    }
    p.groups.push_back(g);
    if (!st.installed) return p;

    Group in{tr("Incoming Connections")};
    {
        Row d = popup(tr("Connections from other computers"), {tr("Block"), tr("Allow")}, open ? 1 : 0,
                      [this, open](int i) {
            if ((i == 1) == open) return;
            fwBusy_ = true;
            fw::setIncoming(i == 1 ? "allow" : "deny", [this](bool ok, const std::string& e) {
                firewallDone(ok, e, tr("Couldn't change the firewall"));
            });
            redraw();
        });
        d.detail = open ? tr("Everything gets in except what a rule blocks") : tr("Only the ports you allow are open");
        d.enabled = on && !fwBusy_;
        in.rows.push_back(withIcon(d, "network", cBlue));
    }
    {
        Row a = toggle(tr("Ask before an app accepts connections"), !settings().flag("firewall.dontAsk"),
                       [this](bool v) {
            settings().setFlag("firewall.dontAsk", !v);
            saveSettings();   // the shell reads it
            redraw();
        }, tr("When an app starts waiting for other computers, you choose"));
        in.rows.push_back(withIcon(a, "hand.raised.fill", cBlue));
    }
    p.groups.push_back(in);

    Group rules{tr("Rules"), tr("An allowed port is open to whatever app is listening on it.")};
    if (!st.rulesKnown) {
        Row r = button(tr("Rules"), tr("Show…"), [this] { fw::refresh([this] { redraw(); }, true); });
        r.detail = !st.error.empty() ? st.error : tr("Reading them asks for an administrator's password");
        rules.rows.push_back(withIcon(r, "lock.fill", cGray));
    } else {
        for (const fw::Rule& ru : st.rules) {
            std::string svc = ru.simple() && !ru.portTo ? fw::serviceName(ru.port, ru.proto.empty() ? "tcp" : ru.proto)
                : "";
            std::string label = !ru.comment.empty() ? ru.comment : !svc.empty() ? svc : ru.text();
            if (label.rfind("velocity: ", 0) == 0) label = label.substr(10);   // the shell's (an app's name)
            std::string act = ru.action == "allow" ? tr("Allowed") : ru.action == "limit" ? tr("Allowed, limited")
                            : ru.action == "reject" ? tr("Refused") : tr("Blocked");
            std::string where = ru.simple()
                ? (ru.portTo ? trf("Ports %1–%2", ru.port, ru.portTo) : trf("Port %1", ru.port)) + " (" +
                protoName(ru.proto) + ")"
                                            : ru.text();
            // "from 192.168.1.0/24 to any port 445 proto tcp": Port 445 (TCP) · from 192.168.1.0/24
            if (!ru.simple()) {
                std::string port, proto, from;
                bool plain = true;
                for (size_t i = 0; i + 1 < ru.words.size(); i += 2) {
                    const std::string &k = ru.words[i], &v = ru.words[i + 1];
                    if (k == "port") port = v;
                    else if (k == "proto") proto = v;
                    else if (k == "from") from = v;
                    else if (!(k == "to" && v == "any")) plain = false;
                }
                if (plain && ru.words.size() % 2 == 0 && !port.empty() &&
                    port.find_first_not_of("0123456789:") == std::string::npos) {
                    auto c = port.find(':');
                    where = (c == std::string::npos ? trf("Port %1", port)
                             : trf("Ports %1–%2", port.substr(0, c), port.substr(c + 1))) +
                            " (" + protoName(proto) + ")";
                    if (!from.empty() && from != "any") where += " · " + trf("from %1", from);
                }
            }
            fw::Rule copy = ru;
            Row r = button(label, tr("Remove"), [this, copy] {
                fwBusy_ = true;
                fw::remove(copy, [this](bool ok, const std::string& e) {
                    firewallDone(ok, e, tr("Couldn't remove the rule"));
                });
                redraw();
            });
            r.detail = act + " · " + where;
            r.enabled = ru.removable() && !fwBusy_;
            bool allow = ru.action == "allow" || ru.action == "limit";
            rules.rows.push_back(withIcon(r, allow ? "checkmark.shield.fill" : "shield.slash.fill",
                                          allow ? cGreen : cRed));
        }
        if (st.rules.empty()) rules.rows.push_back(value(tr("No rules yet"), ""));
    }
    {
        Row add = button(tr("Open a port for other computers"), tr("Add Rule…"), [this] { addFirewallRule(); });
        add.enabled = !fwBusy_;
        rules.rows.push_back(withIcon(add, "plus", cBlue));
    }
    p.groups.push_back(rules);

    Group ls{tr("Waiting for Connections"),
             tr("Apps and services on this computer that other computers can try to reach.")};
    int local = 0;
    for (const fw::Listener& l : fwListeners_) {
        if (l.loopback) { local++; continue; }
        std::string name = listenerName(l);
        std::string svc = fw::serviceName(l.port, l.proto);
        std::string where = trf("Port %1", l.port) + " (" + protoName(l.proto) + ")" + (svc.empty() ? "" : " · " + svc);
        if (std::string base = l.exe.substr(l.exe.rfind('/') + 1); l.pid >= 0 && !base.empty() && base != name)
            where += " · " + base;
        bool gets = fw::allows(l.port, l.proto);
        const fw::Rule* rule = fw::ruleFor(l.port, l.proto);
        Row r;
        if (!gets && on && st.rulesKnown) {
            std::string port = std::to_string(l.port) + "/" + l.proto;
            r = button(name, tr("Allow"), [this, port, name] {
                fwBusy_ = true;
                fw::add("allow", port, "velocity: " + name, [this](bool ok, const std::string& e) {
                    firewallDone(ok, e, tr("Couldn't add the rule"));
                });
                redraw();
            });
            r.enabled = !fwBusy_;
            r.value = tr("Blocked");
        } else {
            r = value(name, !on ? tr("Firewall off") : gets ? (rule ? tr("Allowed") : tr("Open")) : tr("Blocked"));
        }
        r.detail = where;
        Color c = gets ? (on ? cGreen : cGray) : cRed;
        ls.rows.push_back(withIcon(r, l.pid < 0 ? "gearshape.fill" : "terminal.fill", c));
    }
    if (ls.rows.empty()) ls.rows.push_back(value(tr("Nothing is waiting for other computers"), ""));
    if (local > 0)
        ls.rows.push_back(withDetail(value(tr("Only on this computer"), std::to_string(local)),
                                     tr("Not reachable from other computers")));
    p.groups.push_back(ls);

    Group apps{tr("Apps You Answered"), tr("What you said when an app asked. Forget one and it asks again.")};
    for (auto& e : sphere::perms::load()) {
        if (e.kind != "firewall") continue;
        std::string id = e.id, port = id.substr(id.rfind(' ') + 1);
        Row r = button(e.label.empty() ? id : e.label, tr("Forget"), [this, id] {
            sphere::perms::forget("firewall", id);
            redraw();
        });
        std::string pn = port.substr(0, port.find('/')),
            pr = port.find('/') == std::string::npos ? "" : port.substr(port.find('/') + 1);
        r.detail = (e.allow ? tr("Allowed") : tr("Not allowed")) + " · " + trf("Port %1", pn) + " (" + protoName(pr) +
            ")";
        apps.rows.push_back(withIcon(r, e.allow ? "checkmark.shield.fill" : "shield.slash.fill",
                                     e.allow ? cGreen : cRed));
    }
    if (apps.rows.empty()) apps.rows.push_back(value(tr("No apps yet"), ""));
    p.groups.push_back(apps);
    return p;
}

} // namespace settings
