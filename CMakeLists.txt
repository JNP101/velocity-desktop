cmake_minimum_required(VERSION 3.20)
project(velocity-shell-desktop VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET
  wayland-client wayland-egl wayland-cursor egl glesv2
  freetype2 harfbuzz fontconfig xkbcommon libpng gdk-pixbuf-2.0 gio-2.0 gio-unix-2.0 libpulse alsa libdrm
  libcrypto>=3.0)   # (libcrypto: Nearby's phone protocol)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
# ext-background-effect-v1 came with wayland-protocols 1.45: older systems (Debian 13 has 1.44) use the
# copy in protocols/ (MIT, from wayland-protocols)
set(EBE_XML ${WAYLAND_PROTOCOLS_DIR}/staging/ext-background-effect/ext-background-effect-v1.xml)
if(NOT EXISTS ${EBE_XML})
  set(EBE_XML ${CMAKE_SOURCE_DIR}/protocols/ext-background-effect-v1.xml)
endif()
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

# ---- Yoga layout: system package if present, otherwise fetched from GitHub ----
pkg_check_modules(YOGA QUIET IMPORTED_TARGET yoga)
if(YOGA_FOUND)
  message(STATUS "Using system Yoga ${YOGA_VERSION}")
  set(YOGA_TARGET PkgConfig::YOGA)
else()
  message(STATUS "System Yoga not found - fetching facebook/yoga v3.2.1")
  include(FetchContent)
  FetchContent_Declare(yoga
    GIT_REPOSITORY https://github.com/facebook/yoga.git
    GIT_TAG        v3.2.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  yoga)
  FetchContent_MakeAvailable(yoga)
  set(YOGA_TARGET yogacore)
endif()

# ---- Wayland protocol code generation ----
set(PROTO_DIR ${CMAKE_BINARY_DIR}/protocols)
file(MAKE_DIRECTORY ${PROTO_DIR})
set(PROTO_SRCS)
function(wl_protocol name xml)
  add_custom_command(
    OUTPUT ${PROTO_DIR}/${name}-client-protocol.h ${PROTO_DIR}/${name}-protocol.c
    COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${PROTO_DIR}/${name}-client-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code  ${xml} ${PROTO_DIR}/${name}-protocol.c
    DEPENDS ${xml} VERBATIM)
  set(PROTO_SRCS ${PROTO_SRCS} ${PROTO_DIR}/${name}-protocol.c
                 ${PROTO_DIR}/${name}-client-protocol.h PARENT_SCOPE)
endfunction()
wl_protocol(xdg-shell ${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml)
wl_protocol(xdg-activation-v1 ${WAYLAND_PROTOCOLS_DIR}/staging/xdg-activation/xdg-activation-v1.xml)
wl_protocol(ext-background-effect-v1 ${EBE_XML})
wl_protocol(xdg-output-unstable-v1 ${WAYLAND_PROTOCOLS_DIR}/unstable/xdg-output/xdg-output-unstable-v1.xml)
wl_protocol(ext-session-lock-v1 ${WAYLAND_PROTOCOLS_DIR}/staging/ext-session-lock/ext-session-lock-v1.xml)
# vendored (wlr-protocols, MIT-style licence in the files)
wl_protocol(wlr-layer-shell-unstable-v1 ${CMAKE_SOURCE_DIR}/protocols/wlr-layer-shell-unstable-v1.xml)
wl_protocol(wlr-screencopy-unstable-v1 ${CMAKE_SOURCE_DIR}/protocols/wlr-screencopy-unstable-v1.xml)
wl_protocol(wlr-output-management-unstable-v1 ${CMAKE_SOURCE_DIR}/protocols/wlr-output-management-unstable-v1.xml)
wl_protocol(wlr-foreign-toplevel-management-unstable-v1 ${CMAKE_SOURCE_DIR}/protocols/wlr-foreign-toplevel-management-unstable-v1.xml)
wl_protocol(virtual-keyboard-unstable-v1 ${CMAKE_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml)
wl_protocol(wlr-virtual-pointer-unstable-v1 ${CMAKE_SOURCE_DIR}/protocols/wlr-virtual-pointer-unstable-v1.xml)
wl_protocol(wlr-data-control-unstable-v1 ${CMAKE_SOURCE_DIR}/protocols/wlr-data-control-unstable-v1.xml)
# vendored (Weston, MIT): lets velocity-shell be Weston's desktop-shell client
wl_protocol(weston-desktop-shell ${CMAKE_SOURCE_DIR}/protocols/weston-desktop-shell.xml)

# ---- GLSL shaders embedded as C++ raw strings ----
file(GLOB SHADER_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/shaders/*.glsl)
set(SHADER_HDR ${CMAKE_BINARY_DIR}/generated/shaders_embedded.h)
add_custom_command(
  OUTPUT ${SHADER_HDR}
  COMMAND ${CMAKE_COMMAND} -DOUT=${SHADER_HDR} -DSRC_DIR=${CMAKE_SOURCE_DIR}/shaders
          -P ${CMAKE_SOURCE_DIR}/cmake/EmbedShaders.cmake
  DEPENDS ${SHADER_FILES} ${CMAKE_SOURCE_DIR}/cmake/EmbedShaders.cmake
  VERBATIM)

# ---- translations (po/<lang>/*.po) built into the programs: src/sphere/i18n.h ----
file(GLOB_RECURSE PO_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/po/*.po)
set(CATALOG_HDR ${CMAKE_BINARY_DIR}/generated/i18n_catalogs.h)
add_custom_command(
  OUTPUT ${CATALOG_HDR}
  COMMAND ${CMAKE_COMMAND} -DOUT=${CATALOG_HDR} -DSRC_DIR=${CMAKE_SOURCE_DIR}/po
          -P ${CMAKE_SOURCE_DIR}/cmake/EmbedCatalogs.cmake
  DEPENDS ${PO_FILES} ${CMAKE_SOURCE_DIR}/cmake/EmbedCatalogs.cmake
  VERBATIM)

# ---- libsphere: rendering, text, layout, Wayland client, app toolkit, IPC ----
add_library(sphere STATIC
  src/platform/wayland.cpp src/platform/toplevels.cpp src/platform/clipboard.cpp
  src/gfx/gl_util.cpp
  src/gfx/renderer.cpp
  src/text/text.cpp
  src/ui/layout.cpp
  src/sphere/app.cpp
  src/sphere/dialog.cpp
  src/sphere/prefs.cpp
  src/sphere/textedit.cpp
  src/sphere/keyboard.cpp
  src/sphere/ipc.cpp
  src/sphere/nearby.cpp
  src/sphere/nearbyphone.cpp
  src/sphere/nearbymdns.cpp
  src/sphere/settings.cpp
  src/sphere/docicons.cpp
  src/sphere/fonts.cpp
  src/sphere/sysinfo.cpp
  src/sphere/theme.cpp
  src/sphere/wallpaper.cpp
  src/sphere/system.cpp src/sphere/sysnet.cpp src/sphere/sysdevices.cpp src/sphere/sysdisplays.cpp src/sphere/sysaudio.cpp src/sphere/sysadmin.cpp
  src/sphere/appindex.cpp
  src/sphere/permissions.cpp
  src/sphere/firewall.cpp
  src/sphere/i18n.cpp
  ${PROTO_SRCS}
  ${SHADER_HDR} ${CATALOG_HDR})
target_include_directories(sphere PUBLIC
  ${CMAKE_SOURCE_DIR}/src ${PROTO_DIR} ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(sphere PUBLIC PkgConfig::DEPS ${YOGA_TARGET} m crypt util)
set(VELOCITY_WARNINGS
  $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers>)
target_compile_options(sphere PRIVATE ${VELOCITY_WARNINGS})
# the release number (project VERSION above); its name comes from src/sphere/version.h
target_compile_definitions(sphere PUBLIC VELOCITY_VERSION="${PROJECT_VERSION}")

# ---- programs ----
function(sphere_program name)
  add_executable(${name} ${ARGN})
  target_link_libraries(${name} PRIVATE sphere)
  target_compile_options(${name} PRIVATE ${VELOCITY_WARNINGS})
endfunction()
sphere_program(velocity-shell src/shell/main.cpp src/shell/shell.cpp src/shell/screens.cpp src/shell/menubar.cpp src/shell/dock.cpp src/shell/controlcenter.cpp src/shell/notifications.cpp src/shell/ipc.cpp src/shell/input.cpp src/shell/launchpad.cpp src/shell/spotlight.cpp src/shell/topbar.cpp src/shell/missioncontrol.cpp src/shell/notifyd.cpp src/shell/filemanager.cpp src/shell/appmenus.cpp src/shell/auth.cpp src/shell/screenshare.cpp src/shell/tray.cpp src/shell/access.cpp src/shell/dockpop.cpp src/shell/media.cpp src/shell/forcequit.cpp src/shell/cliphist.cpp src/shell/clipboard.cpp src/shell/lock.cpp src/shell/privacy.cpp)
sphere_program(velocity-files src/apps/files/main.cpp src/apps/files/commands.cpp src/apps/files/input.cpp src/apps/files/dragdrop.cpp
               src/apps/files/draw.cpp src/apps/files/servers.cpp src/apps/files/ops.cpp src/apps/files/undo.cpp src/apps/files/state.cpp src/apps/files/common.cpp
               src/apps/files/quicklook.cpp src/apps/files/info.cpp src/apps/files/portal.cpp src/apps/files/network.cpp
               src/apps/files/drives.cpp src/apps/files/media.cpp src/apps/files/syntax.cpp src/apps/files/markdown.cpp src/apps/files/archive.cpp src/apps/files/prefs.cpp src/apps/files/inuse.cpp)
pkg_check_modules(PULSE_SIMPLE REQUIRED IMPORTED_TARGET libpulse-simple)   # Quick Look's sound (media.h)
target_link_libraries(velocity-files PRIVATE PkgConfig::PULSE_SIMPLE ${CMAKE_DL_LIBS})   # dl: libarchive, opened when needed
sphere_program(velocity-terminal src/apps/terminal/main.cpp src/apps/terminal/vt.cpp src/apps/terminal/pty.cpp src/apps/terminal/prefs.cpp)
target_link_libraries(velocity-terminal PRIVATE util)   # forkpty
sphere_program(velocity-settings src/apps/settings/main.cpp src/apps/settings/network.cpp src/apps/settings/battery.cpp
               src/apps/settings/general.cpp src/apps/settings/bootmanager.cpp src/apps/settings/region.cpp
               src/apps/settings/appearance.cpp src/apps/settings/displays.cpp src/apps/settings/notifications.cpp
               src/apps/settings/users.cpp src/apps/settings/draw.cpp
               src/apps/settings/updates.cpp src/apps/settings/mirrors.cpp src/apps/settings/appaccess.cpp src/apps/settings/boot.cpp src/apps/settings/sysimage.cpp
               src/apps/settings/zram.cpp src/apps/settings/memory.cpp)
sphere_program(velocity-activity src/apps/activity/main.cpp src/apps/activity/procs.cpp)
sphere_program(velocity-preview src/apps/preview/main.cpp src/apps/preview/pictures.cpp)
sphere_program(velocity-calculator src/apps/calculator/main.cpp src/apps/calculator/engine.cpp)
sphere_program(velocity-camera src/apps/camera/main.cpp src/apps/camera/capture.cpp src/apps/camera/photos.cpp)
sphere_program(velocity-forcequit src/apps/forcequit/main.cpp)
sphere_program(velocity-about src/apps/about/main.cpp)   # About This Computer
sphere_program(velocity-systeminfo src/apps/systeminfo/main.cpp src/apps/systeminfo/report.cpp)
sphere_program(velocity-hosts src/apps/hosts/main.cpp src/apps/hosts/hostsfile.cpp)
sphere_program(velocity-packages src/apps/packages/main.cpp)
sphere_program(velocity-openwith src/apps/openwith/main.cpp)   # the app chooser ("How do you want to open this?")
sphere_program(velocity-fonts src/apps/fonts/main.cpp src/apps/fonts/fontlist.cpp src/apps/fonts/raster.cpp)
sphere_program(velocity-media src/apps/media/main.cpp src/apps/files/media.cpp)   # Media Player (Quick Look's player)
target_link_libraries(velocity-media PRIVATE PkgConfig::PULSE_SIMPLE)
sphere_program(velocity-notepad src/apps/notepad/main.cpp src/apps/notepad/textfile.cpp)   # Notepad (text files)
sphere_program(velocity-logs src/apps/logs/main.cpp)   # Logs (the system journal)
sphere_program(velocity-mediadevices src/apps/mediadevices/main.cpp src/apps/mediadevices/devices.cpp
               src/apps/mediadevices/hw.cpp src/apps/mediadevices/audio.cpp src/apps/mediadevices/midi.cpp
               src/apps/mediadevices/video.cpp src/apps/mediadevices/pulse.cpp src/apps/mediadevices/vaudio.cpp
               src/apps/camera/capture.cpp)   # Media Device Manager
target_link_libraries(velocity-mediadevices PRIVATE PkgConfig::PULSE_SIMPLE)   # its Test sound
sphere_program(velocity-recovery src/apps/recovery/main.cpp src/apps/installer/common.cpp)   # Velocity OS Recovery (os/debian/recovery)
sphere_program(velocity-nearby src/apps/nearby/main.cpp)   # Nearby: files to computers close by, and its service
sphere_program(velocity-diskutil src/apps/diskutil/main.cpp src/apps/diskutil/build.cpp src/apps/diskutil/partitions.cpp src/apps/diskutil/actions.cpp src/apps/diskutil/disks.cpp src/apps/diskutil/fake.cpp)
sphere_program(velocity-installer src/apps/installer/main.cpp src/apps/installer/common.cpp)   # Install Velocity OS (live medium)
sphere_program(velocity-setup src/apps/setup/main.cpp src/apps/installer/common.cpp)   # Setup Assistant (first login)
sphere_program(velocity-greeter src/greeter/main.cpp src/greeter/greetd.cpp src/greeter/users.cpp src/greeter/pam.cpp)   # the login screen (greetd), and the lock screen (--lock)
target_link_libraries(velocity-greeter PRIVATE ${CMAKE_DL_LIBS})
sphere_program(velocity-displays src/tools/displays.cpp)
sphere_program(velocity-screenshot src/tools/screenshot.cpp)
sphere_program(velocity-vinput tools/headless/vinput.cpp)
sphere_program(velocity-audio-probe tools/headless/audio_probe.cpp)   # tests only, not installed
sphere_program(velocity-dialog-demo tools/headless/dialog_demo.cpp)   # tests only, not installed
add_executable(velocity-vt-test tools/headless/vt_test.cpp src/apps/terminal/vt.cpp src/apps/terminal/pty.cpp)   # tests only
target_link_libraries(velocity-vt-test PRIVATE util)
target_compile_options(velocity-vt-test PRIVATE ${VELOCITY_WARNINGS})   # tests only: pointer / keyboard input for a headless compositor

# ---- velocity-compositor (wlroots 0.19): the session's compositor, docs/compositor-plan.md. Optional here only so
#      the apps build on machines without wlroots (to run on another desktop); scripts/install.sh needs it ----
pkg_check_modules(WLROOTS IMPORTED_TARGET wlroots-0.19 wayland-server libinput xcb pangocairo cairo pixman-1 libdrm xkbcommon egl glesv2 libpng)
if(WLROOTS_FOUND)
  set(SPROTO_DIR ${CMAKE_BINARY_DIR}/protocols-server)
  file(MAKE_DIRECTORY ${SPROTO_DIR})
  set(SPROTO_HDRS)
  # the server headers wlroots' own headers include
  foreach(p "xdg-shell|stable/xdg-shell/xdg-shell.xml" "cursor-shape-v1|staging/cursor-shape/cursor-shape-v1.xml"
            "tablet-v2|stable/tablet/tablet-v2.xml" "pointer-constraints-unstable-v1|unstable/pointer-constraints/pointer-constraints-unstable-v1.xml"
            "wlr-layer-shell-unstable-v1|@/protocols/wlr-layer-shell-unstable-v1.xml"
            "ext-image-copy-capture-v1|staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml")
    string(REPLACE "|" ";" pp "${p}")
    list(GET pp 0 name)
    list(GET pp 1 xml)
    if(xml MATCHES "^@")
      string(REPLACE "@" "${CMAKE_SOURCE_DIR}" xml "${xml}")
    else()
      set(xml ${WAYLAND_PROTOCOLS_DIR}/${xml})
    endif()
    add_custom_command(OUTPUT ${SPROTO_DIR}/${name}-protocol.h
      COMMAND ${WAYLAND_SCANNER} server-header ${xml} ${SPROTO_DIR}/${name}-protocol.h DEPENDS ${xml} VERBATIM)
    list(APPEND SPROTO_HDRS ${SPROTO_DIR}/${name}-protocol.h)
  endforeach()
  # protocols velocity-compositor implements itself (wlroots 0.19 has no helper for them)
  add_custom_command(OUTPUT ${SPROTO_DIR}/ext-background-effect-v1-protocol.h ${SPROTO_DIR}/ext-background-effect-v1-protocol.c
    COMMAND ${WAYLAND_SCANNER} server-header ${EBE_XML} ${SPROTO_DIR}/ext-background-effect-v1-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code ${EBE_XML} ${SPROTO_DIR}/ext-background-effect-v1-protocol.c
    DEPENDS ${EBE_XML} VERBATIM)
  list(APPEND SPROTO_HDRS ${SPROTO_DIR}/ext-background-effect-v1-protocol.h ${SPROTO_DIR}/ext-background-effect-v1-protocol.c)
  # screens for screen sharing, drawn upright (capture.cpp): the output source's manager
  set(EICS_XML ${WAYLAND_PROTOCOLS_DIR}/staging/ext-image-capture-source/ext-image-capture-source-v1.xml)
  add_custom_command(OUTPUT ${SPROTO_DIR}/ext-image-capture-source-v1-protocol.h ${SPROTO_DIR}/ext-image-capture-source-v1-protocol.c
    COMMAND ${WAYLAND_SCANNER} server-header ${EICS_XML} ${SPROTO_DIR}/ext-image-capture-source-v1-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code ${EICS_XML} ${SPROTO_DIR}/ext-image-capture-source-v1-protocol.c
    DEPENDS ${EICS_XML} VERBATIM)
  # (its toplevel source refers to ext-foreign-toplevel-list's handle)
  set(EFTL_XML ${WAYLAND_PROTOCOLS_DIR}/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml)
  add_custom_command(OUTPUT ${SPROTO_DIR}/ext-foreign-toplevel-list-v1-protocol.c
    COMMAND ${WAYLAND_SCANNER} private-code ${EFTL_XML} ${SPROTO_DIR}/ext-foreign-toplevel-list-v1-protocol.c
    DEPENDS ${EFTL_XML} VERBATIM)
  list(APPEND SPROTO_HDRS ${SPROTO_DIR}/ext-image-capture-source-v1-protocol.h ${SPROTO_DIR}/ext-image-capture-source-v1-protocol.c
       ${SPROTO_DIR}/ext-foreign-toplevel-list-v1-protocol.c)
  # KDE's appmenu (vendored from plasma-wayland-protocols, LGPL-2.1+): which dbusmenu belongs to a
  # window; Chrome, Brave, Electron and Firefox on Wayland announce their menu bars with it
  set(KAM_XML ${CMAKE_SOURCE_DIR}/protocols/kde-appmenu.xml)
  add_custom_command(OUTPUT ${SPROTO_DIR}/kde-appmenu-protocol.h ${SPROTO_DIR}/kde-appmenu-protocol.c
    COMMAND ${WAYLAND_SCANNER} server-header ${KAM_XML} ${SPROTO_DIR}/kde-appmenu-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code ${KAM_XML} ${SPROTO_DIR}/kde-appmenu-protocol.c
    DEPENDS ${KAM_XML} VERBATIM)
  list(APPEND SPROTO_HDRS ${SPROTO_DIR}/kde-appmenu-protocol.h ${SPROTO_DIR}/kde-appmenu-protocol.c)
  add_executable(velocity-compositor src/compositor/main.cpp src/compositor/output.cpp src/compositor/view.cpp
                 src/compositor/input.cpp src/compositor/deco.cpp src/compositor/blur.cpp src/compositor/anim.cpp src/compositor/appmenu.cpp src/compositor/overview.cpp src/compositor/screenshot.cpp src/compositor/gesture.cpp src/compositor/capture.cpp src/compositor/spaces.cpp src/compositor/screenmode.cpp src/compositor/lineup.cpp src/compositor/tiling.cpp src/compositor/winmenu.cpp
                 src/compositor/record.cpp src/compositor/lock.cpp src/compositor/security.cpp src/sphere/i18n.cpp ${CATALOG_HDR} ${SPROTO_HDRS})
  target_include_directories(velocity-compositor PRIVATE ${SPROTO_DIR} ${CMAKE_SOURCE_DIR}/src ${CMAKE_BINARY_DIR}/generated)
  target_link_libraries(velocity-compositor PRIVATE PkgConfig::WLROOTS m)
  # screen recordings (record.cpp): H.264 through libavcodec; without it the Record buttons say so
  pkg_check_modules(AVCODEC IMPORTED_TARGET libavcodec libavutil)
  if(AVCODEC_FOUND)
    target_compile_definitions(velocity-compositor PRIVATE VELOCITY_RECORD)
    target_link_libraries(velocity-compositor PRIVATE PkgConfig::AVCODEC)
  else()
    message(WARNING "libavcodec / libavutil development files not found: velocity-compositor can't record the screen")
  endif()
  target_compile_options(velocity-compositor PRIVATE ${VELOCITY_WARNINGS})
  install(TARGETS velocity-compositor RUNTIME DESTINATION bin)
else()
  message(WARNING "wlroots-0.19 / cairo / pango development files not found: velocity-compositor, which the "
                  "Velocity OS session needs, is not built (the apps and the shell are)")
endif()

# ---- other apps' GTK 3 message dialogs as Velocity OS alerts (GTK_MODULES, set by velocityos-session) ----
# GLib / GObject only: GTK is looked up at run time, so no GTK headers are needed to build it
pkg_check_modules(GOBJ REQUIRED IMPORTED_TARGET glib-2.0 gobject-2.0)
add_library(velocity-gtk-dialogs MODULE src/gtkmodule/velocity-gtk-dialogs.c)
target_link_libraries(velocity-gtk-dialogs PRIVATE PkgConfig::GOBJ ${CMAKE_DL_LIBS})
set_target_properties(velocity-gtk-dialogs PROPERTIES C_VISIBILITY_PRESET hidden)

# ---- install (scripts/install.sh; default prefix /opt/velocityos) ----
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  set(CMAKE_INSTALL_PREFIX /opt/velocityos CACHE PATH "install prefix" FORCE)
endif()
install(TARGETS velocity-shell velocity-files velocity-terminal velocity-settings velocity-activity velocity-preview velocity-calculator
                velocity-camera velocity-forcequit velocity-about velocity-systeminfo velocity-hosts velocity-packages velocity-displays velocity-screenshot velocity-diskutil
                velocity-openwith velocity-fonts velocity-media velocity-notepad velocity-logs velocity-mediadevices velocity-recovery
                velocity-installer velocity-setup velocity-greeter velocity-nearby RUNTIME DESTINATION bin)
install(PROGRAMS session/velocityos-session session/velocityos-shell-start session/velocityos-shell-loop
                 session/velocityos-recovery-session session/velocityos-recovery-start
                 session/velocityos-askpass session/velocityos-greeter session/velocity-browser scripts/uninstall.sh
        DESTINATION bin)
install(TARGETS velocity-gtk-dialogs LIBRARY DESTINATION libexec/velocityos)   # (install.sh clears lib/)
# the firewall (ufw) through pkexec: session/polkit/org.velocityos.firewall.policy names these paths
install(PROGRAMS session/velocity-firewall session/velocity-firewall-status DESTINATION libexec/velocityos)
install(FILES session/polkit/org.velocityos.firewall.policy DESTINATION share/velocityos/polkit)
# Boot Manager (GRUB, kernel modules) through pkexec: session/polkit/org.velocityos.boot.policy names these paths
install(PROGRAMS session/velocity-boot session/velocity-boot-status session/velocity-grub-entries DESTINATION libexec/velocityos)
install(FILES session/polkit/org.velocityos.boot.policy DESTINATION share/velocityos/polkit)
# Memory Compression (zram-generator's config, swappiness) through pkexec: org.velocityos.zram.policy
install(PROGRAMS session/velocity-zram DESTINATION libexec/velocityos)
install(PROGRAMS session/velocity-recovery-helper DESTINATION libexec/velocityos)   # (Recovery's, as root)
install(FILES session/polkit/org.velocityos.zram.policy DESTINATION share/velocityos/polkit)
# Hosts saving /etc/hosts through pkexec: org.velocityos.hosts.policy
install(PROGRAMS session/velocity-hosts-save DESTINATION libexec/velocityos)
install(FILES session/polkit/org.velocityos.hosts.policy DESTINATION share/velocityos/polkit)
install(FILES session/velocityos-portals.conf DESTINATION share/xdg-desktop-portal)
# folders opened from other apps (xdg-open, "Open Containing Folder") open in Files in the Velocity OS session
# (the entry names the prefix installed to, which `cmake --install --prefix` may change: written then)
install(FILES session/velocityos-mimeapps.list DESTINATION share/applications)
# every Velocity OS app's entry (session/applications): Files opens them from Applications, other desktops list them
install(CODE "
  file(GLOB entries \"${CMAKE_SOURCE_DIR}/session/applications/*.desktop.in\")
  foreach(e \${entries})
    get_filename_component(n \"\${e}\" NAME)
    string(REGEX REPLACE \"[.]in$\" \"\" n \"\${n}\")
    file(READ \"\${e}\" d)
    string(REPLACE \"@PREFIX@\" \"\${CMAKE_INSTALL_PREFIX}\" d \"\${d}\")
    file(WRITE \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/share/applications/\${n}\" \"\${d}\")
    message(STATUS \"Installing: \$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/share/applications/\${n}\")
  endforeach()")
install(DIRECTORY themes/VelocityOS themes/VelocityOS-dark DESTINATION share/themes)   # window style for other apps (GTK 3/4)
install(FILES session/window-rules DESTINATION share/velocityos)
install(FILES session/greetd/config.toml session/greetd/greeter.conf DESTINATION share/velocityos/greetd)   # login screen examples  # velocity-compositor: lights over Electron apps' buttons
install(FILES data/emoji/SphereColorEmoji.ttf DESTINATION share/fonts/velocityos)   # the colour emoji font (data/emoji/README.md)
install(DIRECTORY data/emoji/licenses DESTINATION share/fonts/velocityos)
install(DIRECTORY data/symbols DESTINATION share/velocityos)  # Velocity OS Symbols (tools/symbols/symbols.py)
install(DIRECTORY data/appicons DESTINATION share/velocityos)  # Velocity Shell Desktop's own icons (the glass-desktop set, art/icons/DESIGN.md)
install(DIRECTORY data/wallpapers DESTINATION share/velocityos)  # the default picture (data/wallpapers/CREDITS.md)
install(FILES README.md DESTINATION .)
