// Locking the screen: velocity-greeter --lock (the lock screen, ext-session-lock-v1 in velocity-compositor).
// Started by Lock Screen in the menu, by logind's Lock for this session (loginctl lock-session, other
// programs asking), and just before the computer sleeps when "Lock the screen when the display turns off" is
// on (org.gnome.desktop.screensaver lock-enabled): a delay inhibitor holds the sleep back until it is up.
#include "shell/shell.h"
#include "sphere/syscore.h"
#include "sphere/system.h"
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <unistd.h>
#include <filesystem>

namespace shell {

namespace sys = sphere::sys;

namespace {

const char* kL1 = "org.freedesktop.login1";
int gSleepFd = -1;   // logind's delay inhibitor: closed once the lock screen is up

std::string lockerPath() {
    std::error_code ec;
    return (std::filesystem::read_symlink("/proc/self/exe", ec).parent_path() / "velocity-greeter").string();
}

void takeSleepDelay() {
    if (gSleepFd >= 0) return;
    GDBusConnection* c = sys::sysbus();
    if (!c) return;
    GUnixFDList* fds = nullptr;
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
        c, kL1, "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "Inhibit",
        g_variant_new("(ssss)", "sleep", "Velocity Shell", "Locking the screen first", "delay"),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 1500, nullptr, &fds, nullptr, &e);
    if (r && fds) {
        gint32 h = -1;
        g_variant_get(r, "(h)", &h);
        gSleepFd = g_unix_fd_list_get(fds, h, nullptr);
    } else {
        fprintf(stderr, "[lock] no sleep inhibitor: %s\n", e ? e->message : "?");
    }
    if (e) g_error_free(e);
    if (r) g_variant_unref(r);
    if (fds) g_object_unref(fds);
}

void dropSleepDelay() {
    if (gSleepFd >= 0) close(gSleepFd);
    gSleepFd = -1;
}

} // namespace

void Shell::lockScreen() {
    fprintf(stderr, "[lock] locking the screen\n");
    spawnDetached({lockerPath(), "--lock"});
}

void Shell::startLockWatch() {
    GDBusConnection* c = sys::sysbus();
    if (!c) return;
    // this session's object (signals come from its real path, not .../session/auto)
    std::string session;
    if (GVariant* r = sys::call(c, kL1, "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
                                "GetSessionByPID", g_variant_new("(u)", (guint32)getpid()), "(o)", true)) {
        const gchar* p = nullptr;
        g_variant_get(r, "(&o)", &p);
        session = p ? p : "";
        g_variant_unref(r);
    }
    if (!session.empty()) {
        g_dbus_connection_signal_subscribe(
            c, kL1, "org.freedesktop.login1.Session", "Lock", session.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant*, gpointer self) {
                static_cast<Shell*>(self)->lockScreen();
            },
            this, nullptr);
    } else {
        fprintf(stderr, "[lock] not in a logind session: Lock Screen starts the lock screen itself\n");
    }
    hasLoginSession_ = !session.empty();
    g_dbus_connection_signal_subscribe(
        c, kL1, "org.freedesktop.login1.Manager", "PrepareForSleep", "/org/freedesktop/login1", nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* p, gpointer self) {
            if (!g_variant_is_of_type(p, G_VARIANT_TYPE("(b)"))) return;
            gboolean going = FALSE;
            g_variant_get(p, "(b)", &going);
            if (!going) {   // awake again: ready for next time
                takeSleepDelay();
                return;
            }
            if (sys::gsBool("org.gnome.desktop.screensaver", "lock-enabled", true)) {
                static_cast<Shell*>(self)->lockScreen();
                // the lock screen locks within a frame or two of starting; then the computer may sleep
                g_timeout_add(1000, [](gpointer) -> gboolean { dropSleepDelay(); return G_SOURCE_REMOVE; }, nullptr);
            } else {
                dropSleepDelay();
            }
        },
        this, nullptr);
    takeSleepDelay();
}

} // namespace shell
