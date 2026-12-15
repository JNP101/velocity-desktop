// Nearby with phones and other computers: finding them and being found (see nearbyphone.h). mDNS through
// Avahi's D-Bus API; the Bluetooth LE broadcast that wakes phones through BlueZ's. Both on the system bus,
// both optional: without them the computers of Nearby's own protocol are still found.
#include "sphere/nearbyphone.h"

#include "sphere/i18n.h"

#include <gio/gio.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

namespace sphere::nearby::phone {

namespace {
const char* const kAvahi = "org.freedesktop.Avahi";
const char* const kGroup = "org.freedesktop.Avahi.EntryGroup";
const char* const kServer = "org.freedesktop.Avahi.Server";

std::string base64url(const std::string& raw) {
    gchar* b = g_base64_encode(reinterpret_cast<const guchar*>(raw.data()), raw.size());
    std::string s = b;
    g_free(b);
    for (char& c : s) c = c == '+' ? '-' : c == '/' ? '_' : c;
    while (!s.empty() && s.back() == '=') s.pop_back();
    return s;
}
std::string unbase64url(std::string s) {
    for (char& c : s) c = c == '-' ? '+' : c == '_' ? '/' : c;
    while (s.size() % 4) s += '=';
    gsize n = 0;
    guchar* d = g_base64_decode(s.c_str(), &n);
    std::string r(reinterpret_cast<char*>(d), n);
    g_free(d);
    return r;
}
// (a service that isn't running is not started: Bluetooth that is off stays off)
GVariant* call(GDBusConnection* bus, const char* dest, const std::string& path, const char* iface, const char* method,
               GVariant* args, const char* reply, int timeoutMs = 3000) {
    return g_dbus_connection_call_sync(bus, dest, path.c_str(), iface, method, args,
                                       reply ? G_VARIANT_TYPE(reply) : nullptr,
                                       G_DBUS_CALL_FLAGS_NO_AUTO_START, timeoutMs, nullptr, nullptr);
}
} // namespace

// ================================================================ being found (the service)
Publisher::~Publisher() {
    set(false, 0);
    if (bus_) g_object_unref(static_cast<GDBusConnection*>(bus_));
}

void Publisher::set(bool on, int port) {
    auto* bus = static_cast<GDBusConnection*>(bus_);
    if (!bus) {
        if (!on) return;
        bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
        bus_ = bus;
        if (!bus) return;
    }
    if (!group_.empty()) {   // still there? (Avahi may have restarted: then a new one)
        GVariant* r = call(bus, kAvahi, group_, kGroup, "GetState", nullptr, "(i)", 1500);
        gint st = -1;
        if (r) { g_variant_get(r, "(i)", &st); g_variant_unref(r); }
        if (!r || st == 3 || st == 4) {   // (gone, a collision, failed)
            if (r) {
                GVariant* x = call(bus, kAvahi, group_, kGroup, "Free", nullptr, nullptr, 1500);
                if (x) g_variant_unref(x);
            }
            group_.clear();
            on_ = false;
        }
    }
    if (on == on_) return;
    if (!on) {
        if (!group_.empty()) {
            GVariant* x = call(bus, kAvahi, group_, kGroup, "Reset", nullptr, nullptr, 1500);
            if (x) g_variant_unref(x);
        }
        on_ = false;
        return;
    }
    if (group_.empty()) {
        GVariant* r = call(bus, kAvahi, "/", kServer, "EntryGroupNew", nullptr, "(o)");
        if (!r) return;   // (no Avahi)
        const gchar* p = nullptr;
        g_variant_get(r, "(&o)", &p);
        group_ = p;
        g_variant_unref(r);
    }
    std::string txt = "n=" + base64url(endpointInfo());
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("aay"));
    g_variant_builder_add_value(&b, g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, txt.data(), txt.size(), 1));
    GVariant* r = call(bus, kAvahi, group_, kGroup, "AddService",
                       g_variant_new("(iiussssqaay)", -1, -1, 0u, instanceName(endpointId(me().id)).c_str(), kType, "",
                                     "",
                                     guint16(port), &b),
                       nullptr);
    if (!r) return;
    g_variant_unref(r);
    r = call(bus, kAvahi, group_, kGroup, "Commit", nullptr, nullptr);
    if (r) g_variant_unref(r);
    on_ = r != nullptr;
}

// ================================================================ finding (the window)
namespace {
// is someone listening there? (mDNS remembers devices that left without a word for a long time)
bool answers(const std::string& addr, int port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(port));
    bool ok = inet_pton(AF_INET, addr.c_str(), &a.sin_addr) == 1;
    if (ok && connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        ok = errno == EINPROGRESS;
        pollfd pf{fd, POLLOUT, 0};
        if (ok) ok = poll(&pf, 1, 1500) == 1;
        int err = 0;
        socklen_t l = sizeof err;
        if (ok) ok = getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) == 0 && err == 0;
    }
    close(fd);
    return ok;
}
// where found devices go: outlives the Finder (a check may still be running)
struct Sink {
    std::mutex m;
    std::vector<Finder::Event> events;
    int wake = -1;
    bool open = true;
    void push(Finder::Event e) {
        std::lock_guard<std::mutex> g(m);
        if (!open) return;
        events.push_back(std::move(e));
        if (wake >= 0) (void)!write(wake, "f", 1);
    }
};
} // namespace

struct Finder::Impl {
    std::shared_ptr<Sink> sink = std::make_shared<Sink>();
    GMainContext* ctx = nullptr;
    GMainLoop* loop = nullptr;
    GDBusConnection* bus = nullptr;
    std::string browser;
    guint sub = 0;
    std::thread th;
    std::string mine;   // my endpoint id

    // the Bluetooth LE broadcast
    std::string advPath, adapter;
    guint advObj = 0;
    std::atomic<bool> advertising{false};
    bool registering = false;

    void push(Event e) { sink->push(std::move(e)); }

    void run() {
        g_main_context_push_thread_default(ctx);
        bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
        if (bus) {
            sub = g_dbus_connection_signal_subscribe(bus, kAvahi, "org.freedesktop.Avahi.ServiceBrowser", nullptr,
                                                     nullptr, nullptr,
                                                     G_DBUS_SIGNAL_FLAGS_NONE, &Impl::signal, this, nullptr);
            // IPv4 only: what Nearby connects to
            GVariant* r = call(bus, kAvahi, "/", kServer, "ServiceBrowserNew",
                               g_variant_new("(iissu)", -1, 0, kType, "", 0u), "(o)");
            if (r) {
                const gchar* p = nullptr;
                g_variant_get(r, "(&o)", &p);
                browser = p;
                g_variant_unref(r);
            }
            advertise();
            GSource* s = g_timeout_source_new_seconds(10);   // (Bluetooth may be turned on later)
            g_source_set_callback(s, [](gpointer d) -> gboolean { static_cast<Impl*>(d)->advertise(); return G_SOURCE_CONTINUE; }, this, nullptr);
            g_source_attach(s, ctx);
            g_source_unref(s);
        }
        g_main_loop_run(loop);
        if (bus) {
            unadvertise();
            if (!browser.empty()) {
                GVariant* x = call(bus, kAvahi, browser, "org.freedesktop.Avahi.ServiceBrowser", "Free", nullptr,
                                   nullptr, 1000);
                if (x) g_variant_unref(x);
            }
            if (sub) g_dbus_connection_signal_unsubscribe(bus, sub);
            g_object_unref(bus);
        }
        g_main_context_pop_thread_default(ctx);
    }

    static void signal(GDBusConnection*, const gchar*, const gchar* path, const gchar*, const gchar* member,
                       GVariant* params, gpointer data) {
        auto* d = static_cast<Impl*>(data);
        if (d->browser.empty() || d->browser != path) return;
        std::string what = member;
        if (what != "ItemNew" && what != "ItemRemove") return;
        gint iface, proto;
        const gchar *name, *type, *domain;
        guint32 flags;
        g_variant_get(params, "(ii&s&s&su)", &iface, &proto, &name, &type, &domain, &flags);
        std::string raw = unbase64url(name);
        if (raw.size() < 10 || uint8_t(raw[0]) != 0x23) return;
        std::string endpoint = raw.substr(1, 4);
        if (endpoint == d->mine) return;   // (this computer)
        if (what == "ItemRemove") {
            Event e{true, {}};
            e.peer.id = std::string("p:") + name;
            e.peer.phone = true;
            e.peer.endpoint = endpoint;
            d->push(e);
            return;
        }
        struct Ask { Impl* d; std::string name, endpoint; };
        g_dbus_connection_call(d->bus, kAvahi, "/", kServer, "ResolveService",
                               g_variant_new("(iisssiu)", iface, proto, name, type, domain, 0, 0u),
                               G_VARIANT_TYPE("(iissssisqaayu)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr,
                               [](GObject* src, GAsyncResult* res, gpointer data) {
                                   std::unique_ptr<Ask> a(static_cast<Ask*>(data));
                                   GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, nullptr);
                                   if (!r) return;
                                   gint i0, p0, ap;
                                   const gchar *n0, *t0, *d0, *host, *addr;
                                   guint16 port;
                                   GVariantIter* txt = nullptr;
                                   guint32 fl;
                                   g_variant_get(r, "(ii&s&s&s&si&sqaayu)", &i0, &p0, &n0, &t0, &d0, &host, &ap, &addr,
                                                 &port, &txt, &fl);
                                   std::string info;
                                   GVariant* item;
                                   while (txt && (item = g_variant_iter_next_value(txt))) {
                                       gsize n = 0;
                                       const char* b = static_cast<const char*>(g_variant_get_fixed_array(item, &n, 1));
                                       std::string kv(b ? b : "", n);
                                       if (kv.rfind("n=", 0) == 0) info = unbase64url(kv.substr(2));
                                       g_variant_unref(item);
                                   }
                                   if (txt) g_variant_iter_free(txt);
                                   Event e{false, {}};
                                   Peer& p = e.peer;
                                   p.id = "p:" + a->name;
                                   p.phone = true;
                                   p.endpoint = a->endpoint;
                                   p.addr = addr;
                                   p.port = port;
                                   p.seen = monoNow();
                                   int type = info.size() >= 18 ? (uint8_t(info[0]) >> 1) & 7 : 0;
                                   size_t n = info.size() >= 18 ? uint8_t(info[17]) : 0;
                                   if (info.size() >= 18 && !(uint8_t(info[0]) & 0x10) && info.size() >= 18 + n)
                                       p.name = cleanName(info.substr(18, n));
                                   p.kind = type == 1 || type == 5 ? "phone" : type == 2 ? "tablet" : "laptop";
                                   p.device = type == 1 || type == 5 ? tr("Phone") : type == 2 ? tr("Tablet")
                                       : tr("Computer");
                                   if (p.name.empty()) p.name = p.device;
                                   g_variant_unref(r);
                                   if (ap != 0) return;   // (IPv4 only)
                                   std::thread([sink = a->d->sink, e] {
                                       if (answers(e.peer.addr, e.peer.port)) sink->push(e);
                                   }).detach();
                               },
                               new Ask{d, name, endpoint});
    }

    // ---- Bluetooth LE: what phones listen for while they look (service FE2C, "fast initiation")
    void advertise() {
        if (advertising || registering || !bus) return;
        GVariant* r = call(bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", nullptr,
                           "(a{oa{sa{sv}}})", 2000);
        if (!r) return;   // (no BlueZ)
        adapter.clear();
        GVariantIter* objs;
        g_variant_get(r, "(a{oa{sa{sv}}})", &objs);
        const gchar* path;
        GVariant* ifaces;
        while (adapter.empty() && g_variant_iter_next(objs, "{&o@a{sa{sv}}}", &path, &ifaces)) {
            GVariant* ad = g_variant_lookup_value(ifaces, "org.bluez.Adapter1", G_VARIANT_TYPE("a{sv}"));
            GVariant* mgr = g_variant_lookup_value(ifaces, "org.bluez.LEAdvertisingManager1", G_VARIANT_TYPE("a{sv}"));
            gboolean powered = FALSE;
            if (ad) g_variant_lookup(ad, "Powered", "b", &powered);
            if (ad && mgr && powered) adapter = path;   // (Bluetooth that is off stays off)
            if (ad) g_variant_unref(ad);
            if (mgr) g_variant_unref(mgr);
            g_variant_unref(ifaces);
        }
        g_variant_iter_free(objs);
        g_variant_unref(r);
        if (adapter.empty()) return;
        static const char* xml =
            "<node><interface name='org.bluez.LEAdvertisement1'><method name='Release'/>"
            "<property name='Type' type='s' access='read'/><property name='ServiceData' type='a{sv}' access='read'/>"
            "</interface></node>";
        static GDBusNodeInfo* node = g_dbus_node_info_new_for_xml(xml, nullptr);
        static const GDBusInterfaceVTable vt = {
            [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant*, GDBusMethodInvocation* inv, gpointer d) {
                static_cast<Impl*>(d)->advertising = false;   // Release: BlueZ took it down
                g_dbus_method_invocation_return_value(inv, nullptr);
            },
            [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* prop, GError**, gpointer) -> GVariant* {
                if (!strcmp(prop, "Type")) return g_variant_new_string("broadcast");
                std::string data = std::string("\xFC\x12\x8E\x01\x42", 5) + std::string(9, '\0');
                for (int k = 0; k < 10; k++) data += char(g_random_int_range(0, 256));
                GVariantBuilder b;
                g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
                g_variant_builder_add(&b, "{sv}", "0000fe2c-0000-1000-8000-00805f9b34fb",
                                      g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, data.data(), data.size(), 1));
                return g_variant_builder_end(&b);
            },
            nullptr, {}};
        if (!advObj) {
            advPath = "/org/velocityos/nearby/advertisement" + std::to_string(getpid());
            advObj = g_dbus_connection_register_object(bus, advPath.c_str(), node->interfaces[0], &vt, this, nullptr,
                                                       nullptr);
            if (!advObj) return;
        }
        registering = true;
        g_dbus_connection_call(bus, "org.bluez", adapter.c_str(), "org.bluez.LEAdvertisingManager1",
                               "RegisterAdvertisement",
                               g_variant_new("(o@a{sv})", advPath.c_str(),
                                             g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)),
                               nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, nullptr,
                               [](GObject* src, GAsyncResult* res, gpointer d) {
                                   auto* self = static_cast<Impl*>(d);
                                   GError* err = nullptr;
                                   GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
                                   self->registering = false;
                                   if (r) { g_variant_unref(r); self->advertising = true; }
                                   else if (err) {
                                       g_message("[nearby] no Bluetooth broadcast: %s", err->message);
                                       g_error_free(err);
                                   }
                               },
                               this);
    }
    void unadvertise() {
        if (advertising && !adapter.empty()) {
            GVariant* r = call(bus, "org.bluez", adapter, "org.bluez.LEAdvertisingManager1", "UnregisterAdvertisement",
                               g_variant_new("(o)", advPath.c_str()), nullptr, 1000);
            if (r) g_variant_unref(r);
        }
        advertising = false;
        if (advObj) g_dbus_connection_unregister_object(bus, advObj);
        advObj = 0;
    }
};

Finder::Finder(int wake) : d_(std::make_unique<Impl>()) {
    d_->sink->wake = wake;
    d_->mine = endpointId(me().id);
    d_->ctx = g_main_context_new();
    d_->loop = g_main_loop_new(d_->ctx, FALSE);
    d_->th = std::thread([d = d_.get()] { d->run(); });
}

Finder::~Finder() {
    // (quit from the loop itself: it may not be running yet)
    g_main_context_invoke(d_->ctx, [](gpointer l) -> gboolean { g_main_loop_quit(static_cast<GMainLoop*>(l)); return G_SOURCE_REMOVE; }, d_->loop);
    if (d_->th.joinable()) d_->th.join();
    std::lock_guard<std::mutex> g(d_->sink->m);
    d_->sink->open = false;
    g_main_loop_unref(d_->loop);
    g_main_context_unref(d_->ctx);
}

std::vector<Finder::Event> Finder::take() {
    std::lock_guard<std::mutex> g(d_->sink->m);
    return std::move(d_->sink->events);
}

bool Finder::bluetooth() const { return d_->advertising; }

} // namespace sphere::nearby::phone
