// Velocity OS alerts for other apps' GTK 3 message dialogs ("Quit without saving?", Electron's
// dialog.showMessageBox...): loaded into every GTK 3 app of the session (GTK_MODULES, set by
// velocityos-session), it keeps a GtkMessageDialog from showing and asks the shell to show it as a
// Velocity OS alert instead - the app's icon, the question, the answer as capsule buttons - then
// answers the dialog with the button that was chosen, as if it had been clicked.
//
// Built against GLib / GObject only: GTK's functions are looked up in the process (dlsym), and the
// dialog is read through its GObject properties, so neither GTK's headers nor a GTK of a given
// version are needed to build it. In a GTK 2 or GTK 4 process it does nothing.
//
// A dialog stays GTK's own when it holds more than text and buttons (a checkbox, an entry...), when
// no Velocity OS shell is running, or with VELOCITY_GTK_DIALOGS=0.
//
// Wire (sphere/ipc.h: tab-separated, '\\', '\t', '\n' escaped, one message per line):
//   -> ask-dialog <app id> <app name> <kind> <title> <message> <default> <cancel> <button>...
//   <- ask-dialog <index>         (-1: closed without a button: Esc)
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <glib-object.h>
#include <glib-unix.h>
#include <glib.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// GTK's response ids (gtk/gtkdialog.h)
enum { RESP_NONE = -1, RESP_REJECT = -2, RESP_ACCEPT = -3, RESP_DELETE = -4, RESP_OK = -5, RESP_CANCEL = -6,
      RESP_CLOSE = -7,
       RESP_YES = -8, RESP_NO = -9 };

typedef GType (*TypeFn)(void);
typedef gpointer (*WidgetFn)(gpointer);
typedef GList* (*ChildrenFn)(gpointer);
typedef gint (*ResponseForFn)(gpointer, gpointer);
typedef void (*ResponseFn)(gpointer, gint);
typedef void (*ShowFn)(gpointer);
typedef guint (*VersionFn)(void);

static struct {
    TypeFn messageDialogType, buttonType, labelType;
    WidgetFn actionArea, messageArea;
    ChildrenFn children;
    ResponseForFn responseFor;
    ResponseFn response;
    ShowFn show;
} gtk;

typedef struct {
    gpointer dialog;   // weak: the app may destroy it while the shell asks
    int fd;
    guint watch;
    GString* in;
    GArray* ids;       // the buttons' response ids, in the order sent
} Ask;

static const char* kFallback = "velocity-gtk-dialog-fallback";
static const char* kAsking = "velocity-gtk-dialog-ask";

static void put(GString* out, const char* s, gboolean first) {
    if (!first) g_string_append_c(out, '\t');
    for (; s && *s; s++) {
        if (*s == '\\') g_string_append(out, "\\\\");
        else if (*s == '\t') g_string_append(out, "\\t");
        else if (*s == '\n') g_string_append(out, "\\n");
        else g_string_append_c(out, *s);
    }
}

// Pango markup ("<b>Save</b> changes?") -> its text
typedef gboolean (*ParseMarkupFn)(const char*, int, gunichar, gpointer*, char**, gunichar*, GError**);
static char* plain(const char* text, gboolean markup) {
    if (!text) return g_strdup("");
    static ParseMarkupFn parse = NULL;
    if (!parse) parse = (ParseMarkupFn)dlsym(RTLD_DEFAULT, "pango_parse_markup");
    char* out = NULL;
    if (markup && parse && parse(text, -1, 0, NULL, &out, NULL, NULL) && out) return out;
    return g_strdup(text);
}

static char* noMnemonic(const char* s) {
    GString* o = g_string_new(NULL);
    for (; s && *s; s++) {
        if (*s == '_') {
            if (s[1] == '_') { g_string_append_c(o, '_'); s++; }
            continue;
        }
        g_string_append_c(o, *s);
    }
    return g_string_free(o, FALSE);
}

static int shellSocket(void) {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    char path[sizeof(((struct sockaddr_un*)0)->sun_path)];
    if (snprintf(path, sizeof path, "%s/velocity-shell-%s.sock", rt ? rt : "/tmp",
                 wd ? wd : "wayland-0") >= (int)sizeof path)
        return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, path);
    if (connect(fd, (struct sockaddr*)&a, sizeof a) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void askFree(Ask* a) {
    if (a->watch) g_source_remove(a->watch);
    if (a->fd >= 0) close(a->fd);
    if (a->dialog) {
        g_object_remove_weak_pointer(G_OBJECT(a->dialog), &a->dialog);
        g_object_set_data(G_OBJECT(a->dialog), kAsking, NULL);
    }
    g_string_free(a->in, TRUE);
    g_array_free(a->ids, TRUE);
    g_free(a);
}

// the shell answered (or went away: then GTK shows its own dialog after all)
static gboolean onReply(gint fd, GIOCondition cond, gpointer data) {
    Ask* a = data;
    char buf[256];
    ssize_t n = (cond & G_IO_IN) ? read(fd, buf, sizeof buf) : 0;
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) return G_SOURCE_CONTINUE;
    if (n > 0) {
        g_string_append_len(a->in, buf, n);
        char* nl = memchr(a->in->str, '\n', a->in->len);
        if (!nl) return G_SOURCE_CONTINUE;
        *nl = 0;
        int index = -2;
        if (!strncmp(a->in->str, "ask-dialog\t", 11)) index = atoi(a->in->str + 11);
        a->watch = 0;
        gpointer dlg = a->dialog;
        int resp = RESP_DELETE;
        if (index >= 0 && index < (int)a->ids->len) resp = g_array_index(a->ids, int, index);
        if (dlg) g_object_ref(dlg);
        askFree(a);
        if (dlg) {
            if (index >= -1) gtk.response(dlg, resp);
            else {   // not understood: GTK's own dialog
                g_object_set_data(G_OBJECT(dlg), kFallback, GINT_TO_POINTER(1));
                gtk.show(dlg);
            }
            g_object_unref(dlg);
        }
        return G_SOURCE_REMOVE;
    }
    // the shell went away before answering
    a->watch = 0;
    gpointer dlg = a->dialog;
    if (dlg) g_object_ref(dlg);
    askFree(a);
    if (dlg) {
        g_object_set_data(G_OBJECT(dlg), kFallback, GINT_TO_POINTER(1));
        gtk.show(dlg);
        g_object_unref(dlg);
    }
    return G_SOURCE_REMOVE;
}

static gboolean isCancelLabel(const char* s) {
    static const char* kCancel[] = {"cancel", "close", "no", "not now", "ยกเลิก", "ปิด", "ไม่", "ไม่ใช่ตอนนี้",
                                    "abbrechen",
                                    "annuler", "cancelar", "annulla", "キャンセル", "取消", "취소", "отмена", NULL};
    char* l = g_utf8_strdown(s, -1);
    gboolean yes = FALSE;
    for (int i = 0; kCancel[i] && !yes; i++) yes = !strcmp(l, kCancel[i]);
    g_free(l);
    return yes;
}

static gboolean isLabel(gpointer w) { return G_TYPE_CHECK_INSTANCE_TYPE(w, gtk.labelType()); }

// TRUE if the shell took the dialog
static gboolean askShell(gpointer dlg) {
    // only text: the message area holds its two labels and nothing else
    GList* parts = gtk.children(gtk.messageArea(dlg));
    gboolean simple = TRUE;
    for (GList* l = parts; l; l = l->next)
        if (!isLabel(l->data)) simple = FALSE;
    g_list_free(parts);
    if (!simple) return FALSE;

    GArray* ids = g_array_new(FALSE, FALSE, sizeof(int));
    GPtrArray* labels = g_ptr_array_new_with_free_func(g_free);
    int def = -1, cancel = -1;
    GList* buttons = gtk.children(gtk.actionArea(dlg));
    for (GList* l = buttons; l; l = l->next) {
        gpointer b = l->data;
        if (!G_TYPE_CHECK_INSTANCE_TYPE(b, gtk.buttonType())) continue;
        gboolean visible = FALSE, isDefault = FALSE;
        char* label = NULL;
        g_object_get(b, "visible", &visible, "has-default", &isDefault, "label", &label, NULL);
        if (!visible) { g_free(label); continue; }
        int id = gtk.responseFor(dlg, b);
        if (isDefault) def = (int)ids->len;
        if (cancel < 0 && (id == RESP_CANCEL || id == RESP_CLOSE || id == RESP_NO || id == RESP_REJECT))
            cancel = (int)ids->len;
        char* text = noMnemonic(label ? label : "");
        if (cancel < 0 && isCancelLabel(text)) cancel = (int)ids->len;   // Electron: response ids are indexes
        g_array_append_val(ids, id);
        g_ptr_array_add(labels, text);
        g_free(label);
    }
    g_list_free(buttons);
    if (ids->len == 0 || ids->len > 6) {   // nothing to answer with (or an odd one): GTK's
        g_array_free(ids, TRUE);
        g_ptr_array_free(labels, TRUE);
        return FALSE;
    }

    int fd = shellSocket();
    if (fd < 0) {
        g_array_free(ids, TRUE);
        g_ptr_array_free(labels, TRUE);
        return FALSE;
    }

    char *text = NULL, *secondary = NULL, *title = NULL;
    gboolean markup = FALSE, secMarkup = FALSE;
    int type = 0;
    g_object_get(dlg, "text", &text, "secondary-text", &secondary, "use-markup", &markup, "secondary-use-markup",
                 &secMarkup, "message-type", &type, "title", &title, NULL);
    char* t = plain(text, markup);
    char* m = plain(secondary, secMarkup);
    if (!*t && title) {   // no question of its own: the window title is it
        g_free(t);
        t = g_strdup(title);
    }
    static const char* kinds[] = {"info", "warning", "question", "error", "other"};
    const char* kind = type >= 0 && type <= 4 ? kinds[type] : "other";
    char defs[16], cans[16];
    snprintf(defs, sizeof defs, "%d", def);
    snprintf(cans, sizeof cans, "%d", cancel);

    GString* out = g_string_new(NULL);
    put(out, "ask-dialog", TRUE);
    put(out, g_get_prgname(), FALSE);
    put(out, g_get_application_name(), FALSE);
    put(out, kind, FALSE);
    put(out, t, FALSE);
    put(out, m, FALSE);
    put(out, defs, FALSE);
    put(out, cans, FALSE);
    for (guint i = 0; i < labels->len; i++) put(out, labels->pdata[i], FALSE);
    g_string_append_c(out, '\n');
    gboolean sent = TRUE;
    for (gsize off = 0; off < out->len;) {
        ssize_t w = send(fd, out->str + off, out->len - off, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { sent = FALSE; break; }
        off += (gsize)w;
    }
    g_string_free(out, TRUE);
    g_free(text);
    g_free(secondary);
    g_free(title);
    g_free(t);
    g_free(m);
    g_ptr_array_free(labels, TRUE);
    if (!sent) {
        close(fd);
        g_array_free(ids, TRUE);
        return FALSE;
    }

    Ask* a = g_new0(Ask, 1);
    a->dialog = dlg;
    a->fd = fd;
    a->in = g_string_new(NULL);
    a->ids = ids;
    g_object_add_weak_pointer(G_OBJECT(dlg), &a->dialog);
    // the app destroyed the dialog itself: the shell's goes too (the connection closes)
    g_object_set_data_full(G_OBJECT(dlg), kAsking, a, NULL);
    a->watch = g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, onReply, a);
    return TRUE;
}

static void onDestroy(gpointer dlg, gpointer data) {
    (void)data;
    Ask* a = g_object_get_data(G_OBJECT(dlg), kAsking);
    if (a) askFree(a);   // the shell sees the connection close and takes its alert down
}

// GtkMessageDialog's "show": the shell's alert instead, unless it can't be
static void sphereShow(GObject* dlg) {
    if (g_object_get_data(dlg, kFallback) || g_object_get_data(dlg, kAsking)) {
        if (!g_object_get_data(dlg, kAsking)) g_signal_chain_from_overridden_handler(dlg);
        return;
    }
    if (askShell(dlg)) {
        g_signal_connect(dlg, "destroy", G_CALLBACK(onDestroy), NULL);
        return;
    }
    g_object_set_data(dlg, kFallback, GINT_TO_POINTER(1));
    g_signal_chain_from_overridden_handler(dlg);
}

__attribute__((visibility("default"))) void gtk_module_init(gint* argc, gchar*** argv);
__attribute__((visibility("default"))) void gtk_module_init(gint* argc, gchar*** argv) {
    (void)argc;
    (void)argv;
    const char* off = getenv("VELOCITY_GTK_DIALOGS");
    if (off && !strcmp(off, "0")) return;
    VersionFn major = (VersionFn)dlsym(RTLD_DEFAULT, "gtk_get_major_version");
    if (!major || major() != 3) return;
#define LOOK(field, name) if (!(*(void**)&gtk.field = dlsym(RTLD_DEFAULT, name))) return
    LOOK(messageDialogType, "gtk_message_dialog_get_type");
    LOOK(buttonType, "gtk_button_get_type");
    LOOK(labelType, "gtk_label_get_type");
    LOOK(actionArea, "gtk_dialog_get_action_area");
    LOOK(messageArea, "gtk_message_dialog_get_message_area");
    LOOK(children, "gtk_container_get_children");
    LOOK(responseFor, "gtk_dialog_get_response_for_widget");
    LOOK(response, "gtk_dialog_response");
    LOOK(show, "gtk_widget_show");
#undef LOOK
    // the class (and GtkWidget's, whose signals its class_init makes) has to exist first; kept for good
    g_type_class_ref(gtk.messageDialogType());
    g_signal_override_class_handler("show", gtk.messageDialogType(), G_CALLBACK(sphereShow));
}
