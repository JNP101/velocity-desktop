// velocity-compositor: backend, renderer, globals, startup command.
//   velocity-compositor [-s "startup command"] [--keys FILE] [--greeter] [-v]
// --greeter: the login screen's compositor (velocityos-greeter, run by greetd): no key bindings, no
// XWayland, and it ends when the startup command (velocity-greeter) does, so greetd can start the session.
// Backends follow wlroots: a TTY (DRM + libinput), a window on the current desktop (nested), or
// WLR_BACKENDS=headless (tests: tools/headless/comp-shot.sh).
#include "server.h"
#include <filesystem>
#include <csignal>
#include <sys/wait.h>

namespace sc {

void Server::spawn(const std::string& cmd) {
    pid_t pid = fork();
    if (pid == 0) {
        // the grandchild runs the command, so nothing is left for us to reap
        if (fork() == 0) {
            setsid();
            sigset_t set;
            sigemptyset(&set);
            sigprocmask(SIG_SETMASK, &set, nullptr);
            execl("/bin/sh", "/bin/sh", "-c", cmd.c_str(), (char*)nullptr);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0) waitpid(pid, nullptr, 0);
}

} // namespace sc

using namespace sc;

int main(int argc, char** argv) {
    std::string startup, keys;
    bool verbose = false, greeter = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if ((a == "-s" || a == "--startup") && i + 1 < argc) startup = argv[++i];
        else if (a == "--keys" && i + 1 < argc) keys = argv[++i];
        else if (a == "-v" || a == "--verbose") verbose = true;
        else if (a == "--greeter") greeter = true;
        else {
            fprintf(stderr, "usage: velocity-compositor [-s \"startup command\"] [--keys FILE] [--greeter] [-v]\n");
            return a == "-h" || a == "--help" ? 0 : 2;
        }
    }
    wlr_log_init(verbose ? WLR_DEBUG : WLR_ERROR, nullptr);
    if (greeter) setenv("VELOCITY_NO_XWAYLAND", "1", 1);   // the login screen has no X11 apps

    // QEMU's virtio-gpu shows a hardware cursor upside down (its GL display reads the cursor image
    // bottom-up): in such a virtual machine the cursor is drawn into the frame instead.
    // WLR_NO_HARDWARE_CURSORS=0 in the environment keeps the hardware one.
    // (a virtio-gpu card is the PCI device of vendor 0x1af4, virtio's)
    if (!getenv("WLR_NO_HARDWARE_CURSORS")) {
        std::error_code ec;
        for (auto& e : std::filesystem::directory_iterator("/sys/class/drm", ec)) {
            char vendor[16] = {};
            if (FILE* f = fopen((e.path() / "device" / "vendor").c_str(), "r")) {
                if (!fgets(vendor, sizeof vendor, f)) vendor[0] = 0;
                fclose(f);
            }
            if (!strncmp(vendor, "0x1af4", 6)) {
                setenv("WLR_NO_HARDWARE_CURSORS", "1", 1);
                break;
            }
        }
    }

    auto* s = new Server();
    const char* gt = getenv("GTK_THEME");
    s->dark = !(gt && !strstr(gt, ":dark")) && !getenv("VELOCITY_LIGHT");
    // the session's appearance at login (the shell tells each change after: "appearance dark|light")
    if (const char* d = getenv("VELOCITYOS_DARK")) s->dark = strcmp(d, "0") != 0;
    if (const char* m = getenv("VELOCITY_APPEARANCE")) s->dark = strcmp(m, "light") != 0;

    s->dpy = wl_display_create();
    s->loop = wl_display_get_event_loop(s->dpy);
    s->backend = wlr_backend_autocreate(s->loop, &s->session);
    if (!s->backend) {
        fprintf(stderr,
                "[compositor] no backend (run it on a TTY, inside a Wayland/X11 desktop, or WLR_BACKENDS=headless)\n");
        return 1;
    }
    // Velocity OS's quiet start keeps the text console off every screen (fbcon=map:9, Velocity Boot's, src/boot):
    // another VT would be a black screen with nothing on it, so there is nowhere to switch to. Debug mode
    // (and any other system) leaves the console on and VT switching as it is.
    if (FILE* f = fopen("/proc/cmdline", "r")) {
        char cmd[4096];
        size_t len = fread(cmd, 1, sizeof cmd - 1, f);
        fclose(f);
        cmd[len] = 0;
        for (char* t = strtok(cmd, " \t\n"); t; t = strtok(nullptr, " \t\n"))
            if (!strcmp(t, "fbcon=map:9")) s->vtSwitch = false;
    }
    // lite graphics asked for: wlroots' GLES2 renderer on EGL, which every GPU with a driver has
    // (not Vulkan, which some can't run well, nor pixman on the CPU unless EGL is missing)
    if (const char* g = getenv("VELOCITY_GRAPHICS"); g && !strcmp(g, "lite") && !getenv("WLR_RENDERER")) {
        setenv("WLR_RENDERER", "gles2", 1);
        s->renderer = wlr_renderer_autocreate(s->backend);
        unsetenv("WLR_RENDERER");
        if (!s->renderer) fprintf(stderr, "[compositor] no EGL renderer, trying the others\n");
    }
    if (!s->renderer) s->renderer = wlr_renderer_autocreate(s->backend);
    if (!s->renderer) { fprintf(stderr, "[compositor] no renderer\n"); return 1; }
    wlr_renderer_init_wl_display(s->renderer, s->dpy);
    s->allocator = wlr_allocator_autocreate(s->backend, s->renderer);
    if (!s->allocator) { fprintf(stderr, "[compositor] no allocator\n"); return 1; }

    s->compositor = wlr_compositor_create(s->dpy, 6, s->renderer);
    wlr_subcompositor_create(s->dpy);
    wlr_data_device_manager_create(s->dpy);
    wlr_primary_selection_v1_device_manager_create(s->dpy);
    wlr_data_control_manager_v1_create(s->dpy);
    wlr_viewporter_create(s->dpy);
    wlr_fractional_scale_manager_v1_create(s->dpy, 1);
    wlr_single_pixel_buffer_manager_v1_create(s->dpy);
    wlr_presentation_create(s->dpy, s->backend, 2);
    // explicit sync (linux-drm-syncobj-v1): NVIDIA's driver has no implicit sync, so without it every
    // client's eglSwapBuffers waits for its own GPU work; with it, frames are handed over with fences.
    // VELOCITY_EXPLICIT_SYNC=0 turns it off.
    if (const char* e = getenv("VELOCITY_EXPLICIT_SYNC"); !(e && *e == '0')) {
        int drmFd = wlr_renderer_get_drm_fd(s->renderer);
        if (s->renderer->features.timeline && s->backend->features.timeline && drmFd >= 0) {
            wlr_linux_drm_syncobj_manager_v1_create(s->dpy, 1, drmFd);
            fprintf(stderr, "[compositor] explicit sync: on\n");
        } else {
            fprintf(stderr, "[compositor] explicit sync: not offered (the renderer or the backend has no timelines)\n");
        }
    }
    wlr_screencopy_manager_v1_create(s->dpy);
    wlr_export_dmabuf_manager_v1_create(s->dpy);
    s->setupCapture();

    s->scene = wlr_scene_create();
    s->layout = wlr_output_layout_create(s->dpy);
    s->sceneLayout = wlr_scene_attach_output_layout(s->scene, s->layout);
    wlr_xdg_output_manager_v1_create(s->dpy, s->layout);
    for (auto** t : {&s->lBackground, &s->lBottom, &s->lScreenIn, &s->lViews, &s->lAnim, &s->lOverview, &s->lTop,
                     &s->lFull, &s->lFullBar, &s->lOverlay, &s->lPopups,
                     &s->lUnmanaged, &s->lDrag, &s->lBoot})
        *t = wlr_scene_tree_create(&s->scene->tree);

    s->setupOutputs();
    s->setupShell();
    s->setupInput();
    s->chooseGraphics();   // full, or lite (no blur) for GPUs that can't keep up
    s->setupBlur();
    s->setupLock();
    s->setupSecurity();
    s->loadBindings(keys);
    if (greeter) s->bindings.clear();   // no window switcher, screenshots or launchers at the login screen
    s->loadRules();

    const char* sock = wl_display_add_socket_auto(s->dpy);
    if (!sock) { fprintf(stderr, "[compositor] no socket\n"); return 1; }
    if (!wlr_backend_start(s->backend)) { fprintf(stderr, "[compositor] backend did not start\n"); return 1; }
    setenv("WAYLAND_DISPLAY", sock, 1);
    unsetenv("WAYLAND_SOCKET");
    s->setupControl(sock);
    if (s->xwayland) setenv("DISPLAY", s->xwayland->display_name, 1);
    setenv("XDG_SESSION_TYPE", "wayland", 1);
    // velocityos-shell-loop ends the session with it
    setenv("VELOCITY_COMPOSITOR_PID", std::to_string(getpid()).c_str(), 1);
    fprintf(stderr, "[compositor] WAYLAND_DISPLAY=%s DISPLAY=%s\n", sock, s->xwayland ? s->xwayland->display_name : "");

    auto quit = [](int, void* d) {
        wl_display_terminate(static_cast<wl_display*>(d));
        return 0;
    };
    wl_event_loop_add_signal(s->loop, SIGTERM, quit, s->dpy);
    wl_event_loop_add_signal(s->loop, SIGINT, quit, s->dpy);
    signal(SIGPIPE, SIG_IGN);

    // a pointer from the start, in the middle of the main display
    if (Output* o = s->mainOutput()) {
        wlr_box b{};
        wlr_output_layout_get_box(s->layout, o->out, &b);
        wlr_cursor_warp(s->cursor, nullptr, b.x + b.width / 2.0, b.y + b.height / 2.0);
    }
    s->setCursor("default");

    pid_t greeterPid = -1;
    if (greeter && !startup.empty()) {
        // our own child (not double-forked as spawn() does): when it ends, so does the compositor
        static pid_t* watched = &greeterPid;
        static wl_display* display = s->dpy;
        wl_event_loop_add_signal(s->loop, SIGCHLD, [](int, void*) {
            int st = 0;
            pid_t p;
            while ((p = waitpid(-1, &st, WNOHANG)) > 0)
                if (p == *watched) {
                    fprintf(stderr, "[compositor] greeter ended (status %d)\n",
                            WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
                    *watched = -1;
                    wl_display_terminate(display);
                }
            return 0;
        }, nullptr);
        // (watched before the fork: a greeter that fails at once still ends the compositor)
        greeterPid = fork();
        if (greeterPid == 0) {
            sigset_t set;
            sigemptyset(&set);
            sigprocmask(SIG_SETMASK, &set, nullptr);
            execl("/bin/sh", "/bin/sh", "-c", startup.c_str(), (char*)nullptr);
            _exit(127);
        }
        if (greeterPid < 0) { fprintf(stderr, "[compositor] could not start the greeter\n"); return 1; }
    } else if (!startup.empty()) {
        s->spawn(startup);
    }
    wl_display_run(s->dpy);
    if (greeterPid > 0) kill(greeterPid, SIGTERM);
    if (!s->ctlPath.empty()) unlink(s->ctlPath.c_str());
    if (!s->minimizedDir.empty()) {   // the minimised windows' pictures go with the session
        std::error_code ec;
        std::filesystem::remove_all(s->minimizedDir, ec);
    }
    if (!s->layoutFile.empty()) unlink(s->layoutFile.c_str());
    if (!s->appmenuFile.empty()) unlink(s->appmenuFile.c_str());

    fprintf(stderr, "[compositor] exiting\n");
    wl_display_destroy_clients(s->dpy);
    if (s->xwayland) wlr_xwayland_destroy(s->xwayland);
    // no wl_display_destroy: the Server's listeners are still on the globals it would take down, and
    // wlroots 0.19 aborts on any listener left (a core dump at every logout, and at every login from
    // the greeter). The process ends here; the kernel closes the devices and the seat.
    fflush(stderr);
    _exit(0);
}
