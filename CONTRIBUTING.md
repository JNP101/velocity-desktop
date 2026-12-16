# Contributing to Velocity Shell Desktop

Thanks for your interest. Velocity Shell Desktop and Velocity OS are **in development**: nothing is
stable yet, and large parts still change from one week to the next. Small, focused changes are the
easiest to review and merge.

## Before you start

- **Bugs:** open an issue. Say what you did, what you expected and what happened instead. Include:
  - your distribution and GPU;
  - the compositor (velocity-compositor);
  - `~/.local/state/velocityos/session.log` if the session is involved.
- **Features and larger changes:** open an issue first to talk about it. Some parts are being
  rewritten, and it saves you work to know before you build on them.
- **Security problems:** please don't open a public issue. Report them privately as
  [SECURITY.md](SECURITY.md) says.

## Building

Install the libraries in [Build](README.md#build) in the README first (Debian and Ubuntu, or Arch). In
short, on Ubuntu or Debian:

```bash
sudo apt install build-essential cmake ninja-build pkgconf git \
  libwayland-dev wayland-protocols libegl-dev libgles-dev \
  libfreetype-dev libfontconfig-dev libharfbuzz-dev libxkbcommon-dev libpng-dev \
  libgdk-pixbuf-2.0-dev libglib2.0-dev libpulse-dev libasound2-dev libdrm-dev libcrypt-dev libssl-dev \
  libwlroots-0.19-dev libseat-dev libinput-dev libxcb1-dev libpango1.0-dev libcairo2-dev libpixman-1-dev \
  libavcodec-dev libavutil-dev \
  libyoga-dev weston
```

Then:

```bash
cmake -S . -B build -G Ninja
ninja -C build
scripts/get-fonts.sh        # Inter and Google Sans into data/fonts/ (git-ignored)
```

`scripts/run-nested.sh` and `scripts/run-weston.sh` run the desktop in a window, without installing
anything. `scripts/install.sh` installs it as a session into `/opt/velocityos`.

## Making a change

1. Fork the repository and branch from `main`.
2. Keep one topic per pull request.
3. Build with **no new warnings**. The project builds with `-Wall -Wextra`.
4. Test it (see below) and look at the result. A screenshot or a short video helps for anything visible.
5. Open a pull request that says what changed, why, and how you tested it.

### Code

- **C++20**, the style of the code around you:
  - 4-space indents;
  - `sphere::` and the existing helpers (`App`, `ui::Node`, `gfx::Renderer`, `sys::`) rather than new
    libraries;
  - no new dependencies without talking about it first. One that is agreed goes in three places: the
    README's [Build](README.md#build) lists, `os/debian/pkg/velocity-shell-desktop/debian/control` and
    `os/pkg/velocity-shell-desktop/PKGBUILD` (build-time ones as `Build-Depends` / `makedepends`, run-time
    ones as `Depends` / `depends`, optional ones as `Recommends` / `optdepends`).
- The project's internal names (`libsphere`, `sphere::`, `src/sphere/`) are kept on purpose. Use
  "Velocity" for what users see.
- **Comments say why**, in plain sentences. Explain anything a reader can't see from the code: a
  workaround, a protocol detail, a measured number.
- **Nothing is simulated in the real code paths.** Settings, Control Center and the apps change the real
  system through its own APIs (NetworkManager, BlueZ, UPower, UDisks2, AccountsService, GSettings…).
  Fake data belongs behind the `VELOCITY_FAKE_*` test switches.
- Ask for privileges through **polkit** (`pkexec`, or D-Bus with interactive authorization). Never run
  the session as root or call `sudo`.
- **Animations** use `src/sphere/motion.h` (wall-clock time, the shared timings). Respect
  `VELOCITY_REDUCE_MOTION`.
- **Glyphs** come from the Velocity OS Symbols in `data/symbols/`. They are generated, so edit
  `tools/symbols/` and run it again rather than editing the SVGs by hand.

### Text and translations

Every string a user can see goes through `tr()`, `trf()`, `trn()` or `trc()` from `src/sphere/i18n.h`,
and gets a Thai translation in `po/th/`. Read [docs/i18n.md](docs/i18n.md) first: it has the rules
(whole sentences with placeholders, no logic on translated text) and the Thai glossary.

```bash
tools/i18n/extract.py                     # what is untranslated
tools/i18n/extract.py --add th settings   # append it to po/th/settings.po
```

If you don't write Thai, leave the entries untranslated and say so in the pull request.

### Testing safely

A scripted click on a switch really changes the machine it runs on, so headless tests must never touch
your real system. Use the headless kit in `tools/headless/` and the fake backends:

- `VELOCITY_FAKE_DISKS=1`, `VELOCITY_FAKE_DRIVES=1`, `VELOCITY_FAKE_NET=DIR`;
- `VELOCITY_FAKE_USERS=1`, `VELOCITY_FAKE_SERVICES=1`, `VELOCITY_FAKE_VPN=1`;
- `VELOCITY_UPDATE_FAKE=…`, `VELOCITY_CAMERA_TEST=1`, `VELOCITY_FAKE_TOUCH=1`.

Also use `GSETTINGS_BACKEND=memory` and a scratch `XDG_CONFIG_HOME` and `XDG_CACHE_HOME`.

```bash
dbus-run-session -- tools/headless/comp-shot.sh out.png "build/velocity-settings about" 4
build/velocity-vt-test     # the terminal emulator's unit tests
tools/headless/nearby-test.sh                  # Nearby: two "computers" on this machine, a file and a folder sent
ANSWER=decline tools/headless/nearby-test.sh   # ... and declined
tools/headless/nearby-phone-test.sh            # the phone protocol, against rquickshare (needs cargo, protoc)
dbus-run-session -- tools/headless/record-test.sh   # screen recordings, screenshots over Mission Control (needs ffprobe)
```

- **Real disks:** never test Disk Utility or the Velocity OS installer on a real disk. Use the fake
  disks, or a virtual machine for the ISO.
- **Screenshots:** if your change alters something the README shows, run
  `tools/headless/readme-shots.sh` and include the new pictures.

### Your own work only

Velocity is an original design. Contributions must be your own work, or come from a source whose license
allows it (say which in the pull request).

- **Names and trademarks:** don't use other companies' product names, trademarks or logos in code,
  comments, documentation or the UI. Describe a feature by what it does.
- **Assets:** don't copy icons, wallpapers, fonts, sounds or other artwork from other operating systems
  or commercial products. New artwork is made by the project; see `art/`.
- **Proprietary code:** don't copy, translate or decompile code from proprietary software.
- **Personal files:** a personal `wallpapers/` folder is git-ignored and must never be committed.

### Commits

- One logical change per commit, with a message that says what changed and why. The first line names
  the area: `Files: drag items out of the Trash`, `compositor: keep windows on a screen that moved`.
- Don't commit build output, `data/fonts/`, ISOs (`os/out/`) or anything with secrets.

## Velocity OS (the ISO)

`os/` builds the Arch Linux based ISO (`sudo os/build.sh`). It needs root and about 15 GB. Test
installer changes in a virtual machine, never on a disk you care about.

## License

Velocity Shell Desktop is licensed under the [GNU General Public License v3.0](LICENSE). By sending a
contribution, you agree that it is released under the same license.
