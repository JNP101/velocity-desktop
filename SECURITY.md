# Security Policy

Velocity Shell Desktop and Velocity OS are **in development**. There are no stable releases yet, and
security problems are taken seriously all the same. Thank you for helping keep the people who use it safe.

## Supported versions

| Version | Supported |
| --- | --- |
| `main` | Yes: fixes land here first |
| The newest Velocity OS ISOs (Arch and Debian editions) | Yes: the next build carries the fix |
| Older ISOs and commits | No: please update |

## Reporting a vulnerability

**Please don't open a public issue, discussion or pull request for a security problem.**

Report it privately through GitHub: open the repository's **Security** tab and choose
**Report a vulnerability** ([new advisory](https://github.com/velosystem/velocity-desktop/security/advisories/new)).
Only the maintainers see it.

Please include:

- what is affected (the shell, the compositor, an app, a helper in `session/`, Nearby, the ISO or installer);
- the commit or ISO date you tested;
- the steps to reproduce it, and a proof of concept if you have one;
- what an attacker gains, and from where (the local network, another program of the same user, another
  user on the computer, a web page, a file someone opens).

What happens next:

1. We confirm we have it within **7 days**.
2. We tell you whether we see it as a vulnerability, and how serious, within **14 days**.
3. We fix it on `main` and in the next ISOs, aiming for **30 days** for serious problems (sooner for
   anything that can be reached over the network).
4. We publish a GitHub security advisory once the fix is out, and credit you, unless you would rather not
   be named.

Please give us a reasonable time to fix a problem before you talk about it in public, and don't test
against computers or networks that aren't yours.

## Scope

In scope:

- the desktop: `velocity-shell`, `velocity-compositor`, the apps in `src/apps`, the shared library
  (`src/sphere`), the greeter, the GTK module and the desktop portal;
- the administrator helpers in `session/` (`velocity-boot`, `velocity-firewall`, `velocity-hosts-save`,
  `velocity-zram` and the rest) and their polkit policies;
- Nearby, both its own protocol and the phone protocol;
- the Velocity OS images and installers in `os/` (`velocityos-install`, `velocity-system`, the live medium).

Out of scope:

- problems in other projects Velocity OS uses (wlroots, GTK, GLib, NetworkManager, ufw, Arch Linux and
  Debian packages...): please report those to them; tell us too if Velocity OS makes them worse;
- anything that needs root, or an administrator's password typed on purpose, to begin with;
- the parts of Nearby's design that are documented as they are (see below), though mistakes in how it is
  built are in scope.

## How Velocity OS is built to be safe

**Administrator actions.** The desktop and its apps run as you. When something has to change the system
(the boot menu, the firewall, `/etc/hosts`, memory compression, a System update), it goes through a small
helper run by `pkexec`, each with a polkit action of its own:

| polkit action | Helper | Who may |
| --- | --- | --- |
| `org.velocityos.boot.read` | `velocity-boot-status` | the person at the computer, no password (it only reads) |
| `org.velocityos.boot.change` | `velocity-boot` | an administrator, with a password |
| `org.velocityos.firewall.read` | `velocity-firewall-status` | the person at the computer, no password (it only reads) |
| `org.velocityos.firewall.change` | `velocity-firewall` | an administrator, with a password |
| `org.velocityos.hosts.write` | `velocity-hosts-save` | an administrator, with a password |
| `org.velocityos.zram.change` | `velocity-zram` | an administrator, with a password |
| `org.velocityos.system` (Debian edition) | `velocity-system` | an administrator, with a password |

The helpers set their own `PATH` and locale and check every argument against what it may be: nothing is
passed on to a file or a command as it came. The apps pass arguments as lists, not as shell text, or quote
them where a shell can't be avoided.

**The lock screen.** Lock Screen, `loginctl lock-session` and going to sleep (when "Lock the screen when
the display turns off" is on) start `velocity-greeter --lock`, which locks through `ext-session-lock-v1`.
While locked, `velocity-compositor` covers every screen and gives the keyboard and the pointer only to the
lock screen; if the lock screen stops, the screens stay covered and it is started again. The password is
checked with PAM (the `velocity-lock` service, which follows `login`).

**What apps can see.** Apps in a sandbox (Flatpak, and others that connect through
`wp-security-context-v1`) get only what a window needs. They can't read other apps' clipboards, capture the
screen, type or move the pointer for you, list or control other windows, change screens or colours, draw
over everything, or lock the screen. Apps outside a sandbox run as you, with your files, so they are
trusted as you are.

**The live medium.** The live ISO is for trying Velocity OS and installing it. Its account (`velocity`)
has a published password, and administrators aren't asked for one, so it starts no remote login (SSH is
installed but off: set a password of your own before you turn it on). The installer doesn't carry these
over: an installed system has the account and password you chose, and asks for it as usual. Don't keep
using a live session on a network you don't trust.

**Nearby.** Nearby turns every connection away while the computer isn't visible (System Settings >
General > Sharing, or No One in the Nearby window), and every offer is asked about: nothing is written before you accept, files only go into Downloads, and an
existing file is never overwritten. The phone protocol is encrypted. Nearby's own protocol, between two
Velocity OS computers, is **not encrypted or authenticated**: anyone on the same network can see a visible
computer's name, offer it files, and read what one Velocity OS computer sends another. Use it on networks
you trust, and choose No One elsewhere. The details are in [the README](README.md#nearby).

**Your data.** Clipboard history stays in memory (copied pictures go to a folder only you can read), and
copies that password managers mark as secret aren't kept. Passwords typed into the greeter and the
administrator dialog are cleared from memory after use and never logged.
