// Which clients see which protocols. Apps in a sandbox (Flatpak and others, which connect through
// wp-security-context-v1 with a socket of their own) see only what an ordinary window needs: not the
// protocols that read or drive the whole desktop: the clipboard of every app (data control), the screen
// (screencopy, export-dmabuf, image capture), typing and moving the pointer for you (virtual keyboard and
// pointer), the list of every window and power over it (foreign-toplevel), screens and colour (output
// management, gamma), drawing over everything (layer shell), locking the screen (a fake lock screen could ask
// for the password), nor making sandboxes of their own. Apps outside a sandbox run as you and could read your
// files and run anything anyway: they keep them all (the shell, screenshots, screen sharing's portal, clipboard
// managers need them).
#include "server.h"
#include <cstring>

namespace sc {

namespace {

wlr_security_context_manager_v1* gContexts = nullptr;

const char* const kPrivileged[] = {
    "zwlr_data_control_manager_v1",
    "ext_data_control_manager_v1",
    "zwlr_screencopy_manager_v1",
    "zwlr_export_dmabuf_manager_v1",
    "ext_image_copy_capture_manager_v1",
    "ext_output_image_capture_source_manager_v1",
    "ext_foreign_toplevel_image_capture_source_manager_v1",
    "ext_foreign_toplevel_list_v1",
    "zwlr_foreign_toplevel_manager_v1",
    "zwp_virtual_keyboard_manager_v1",
    "zwlr_virtual_pointer_manager_v1",
    "zwlr_output_manager_v1",
    "zwlr_gamma_control_manager_v1",
    "zwlr_layer_shell_v1",
    "ext_session_lock_manager_v1",
    "wp_security_context_manager_v1",
    "zwp_input_method_manager_v2",
    "zwp_virtual_keyboard_v1",
};

bool privileged(const wl_global* g) {
    const char* name = wl_global_get_interface(g)->name;
    for (const char* p : kPrivileged)
        if (!strcmp(name, p)) return true;
    return false;
}

bool filter(const wl_client* client, const wl_global* global, void*) {
    if (!gContexts || !privileged(global)) return true;
    return wlr_security_context_manager_v1_lookup_client(gContexts, client) == nullptr;
}

} // namespace

void Server::setupSecurity() {
    gContexts = wlr_security_context_manager_v1_create(dpy);
    wl_display_set_global_filter(dpy, filter, nullptr);
}

} // namespace sc
