// System Settings: Users & Groups, Keyboard, Mouse, Trackpad, Printers
#include "settings.h"

namespace settings {

// ----------------------------------------------------- Users & Groups
Page SystemSettings::usersPage() {
    Page p;
    const bool manage = S::usersManageable();
    if (manage && !usersAsked_) {   // still unlocked from a moment ago?
        usersAsked_ = true;
        S::authorize(S::kUserAdminAction, false, [this](bool ok) {
            if (ok != usersUnlocked_) {
                usersUnlocked_ = ok;
                redraw();
            }
        });
    }
    Group g;
    for (auto& u : S::users()) {
        std::string kind = u.admin ? tr("Admin") : trc("account", "Standard");
        if (u.locked) kind = tr("Turned off");
        std::string login = u.login, title = u.name.empty() ? u.login : u.name;
        Row r = manage ? link(title, [this, login, title] {
            push(title, [this, login] { return userDetail(login); }, true);
        }, kind) : value(u.name.empty() ? u.login : u.name, kind);
        r.detail = u.current ? trf("%1 · Current user", u.login) : u.login;
        r.image = u.icon.empty() ? "@person" : u.icon;
        g.rows.push_back(r);
    }
    if (g.rows.empty()) g.rows.push_back(value(sysinfo::username(), ""));
    p.groups.push_back(g);
    if (manage) {
        Group a;
        Row l = withIcon(button(usersUnlocked_ ? tr("Unlocked") : tr("Locked"),
                                usersUnlocked_ ? tr("Lock") : tr("Unlock…"),
                                [this] { unlockUsers(!usersUnlocked_); }),
                         usersUnlocked_ ? "lock.open.fill" : "lock.fill", usersUnlocked_ ? cOrange : cGray);
        l.detail = usersUnlocked_ ? tr("You can add, change and delete users.")
            : tr("Unlock to add, change or delete users.");
        l.primary = !usersUnlocked_;
        l.enabled = !usersBusy_;
        a.rows.push_back(l);
        Row add = button(tr("New user account"), tr("Add User…"), [this] {
            userDraft_ = {};
            push(N_("New User"), [this] { return addUserPage(); }, false);
        });
        add.enabled = usersUnlocked_ && !usersBusy_;
        a.rows.push_back(add);
        p.groups.push_back(a);
    }
    Group o;
    o.rows.push_back(gsToggle(tr("Show the user list at login"), "org.gnome.login-screen", "disable-user-list", true));
    if (manage) {   // automatic login: one user, or none
        std::vector<std::string> names{tr("Off")};
        std::vector<std::string> logins{""};
        int sel = 0;
        for (auto& u : S::users()) {
            if (u.locked) continue;
            names.push_back(u.name.empty() ? u.login : u.name);
            logins.push_back(u.login);
            if (u.autoLogin) sel = (int)logins.size() - 1;
        }
        Row al = popup(tr("Automatic login"), names, sel, [this, logins, sel](int i) {
            const auto& us = S::users();
            auto find = [&](const std::string& l) -> const S::User* {
                for (auto& u : us) if (u.login == l) return &u;
                return nullptr;
            };
            const S::User* u = find(logins[i]);
            const S::User* was = find(logins[sel]);
            if (u) S::setUserAutoLogin(*u, true, [this](bool ok, const std::string& e) {
                userDone(ok, e, tr("Couldn't change automatic login"));
            });
            else if (was) S::setUserAutoLogin(*was, false, [this](bool ok, const std::string& e) {
                userDone(ok, e, tr("Couldn't change automatic login"));
            });
        });
        al.detail = tr("Logs in without a password when the computer starts");
        al.enabled = usersUnlocked_ && !usersBusy_;
        o.rows.push_back(al);
    }
    p.groups.push_back(o);
    return p;
}

void SystemSettings::unlockUsers(bool on) {
    if (!on) {
        S::revokeAuthorizations();
        usersUnlocked_ = false;
        redraw();
        return;
    }
    usersBusy_ = true;
    redraw();
    S::authorize(S::kUserAdminAction, true, [this](bool ok) {
        usersBusy_ = false;
        usersUnlocked_ = ok;
        redraw();
    });
}

void SystemSettings::userDone(bool ok, const std::string& err, const std::string& failTitle) {
    usersBusy_ = false;
    if (!ok) {
        // a refused password prompt says "Not authorized": the lock is shut again
        S::authorize(S::kUserAdminAction, false, [this](bool still) { usersUnlocked_ = still; redraw(); });
        alert(failTitle, err.find("ot authorized") != std::string::npos
              ? tr("An administrator's password is needed for this.") : err);
    }
    redraw();
}

// one user: name, picture, password, administrator, may log in, details, delete
Page SystemSettings::userDetail(const std::string& login) {
    Page p;
    const S::User* found = nullptr;
    for (auto& u : S::users())
        if (u.login == login) found = &u;
    if (!found) {   // deleted (or renamed elsewhere): back to the list
        p.groups.push_back({"", "", {value(tr("This user no longer exists."), "")}});
        return p;
    }
    const S::User u = *found;
    // the current user changes their own name and picture without unlocking; others need the lock open
    const bool can = usersUnlocked_ && !usersBusy_;
    const bool canOwn = (u.current || usersUnlocked_) && !usersBusy_;
    const std::string shownName = u.name.empty() ? u.login : u.name;

    Group h;
    Row head = value(shownName, u.admin ? tr("Admin") : trc("account", "Standard"));
    head.detail = u.current ? trf("%1 · Current user", u.login) : u.login;
    head.image = u.icon.empty() ? "@person" : u.icon;
    h.rows.push_back(head);
    Row nm = link(tr("Full name"), [this, u] {
        ask(tr("Full name"), tr("The name shown at login and in the menu bar."), tr("OK"), false,
            [this, u](const std::string& v) {
            if (v.empty() || v == u.name) return;
            usersBusy_ = true;
            S::setUserName(u, v, [this](bool ok, const std::string& e) {
                userDone(ok, e, tr("Couldn't change the name"));
            });
        }, u.name);
    }, shownName);
    nm.enabled = canOwn;
    h.rows.push_back(nm);
    Row pic = button(tr("Picture"), tr("Choose…"), [this, u] {
        auto take = [this, u](std::vector<std::string> paths) {
            if (paths.empty()) return;
            if (!S::isPicture(paths[0])) {
                alert(tr("This file isn't a picture"), tr("Choose a JPEG, PNG, WebP, HEIC or similar image."));
                return;
            }
            usersBusy_ = true;
            S::setUserIcon(u, paths[0], [this](bool ok, const std::string& e) {
                userDone(ok, e, tr("Couldn't change the picture"));
            });
        };
        openFile(tr("Choose a Picture"), {"image/*"}, sysinfo::homeDir() + "/Pictures",
                 "Pictures | *.jpg *.jpeg *.png *.webp *.bmp *.gif *.JPG *.JPEG *.PNG", take);
    });
    pic.enabled = canOwn;
    h.rows.push_back(pic);
    p.groups.push_back(h);

    Group a{tr("Account")};
    if (u.current) {
        Row pw = button(tr("Password"), tr("Change Password…"), [this] {
            ask(tr("Change Password"), tr("Enter your current password."), tr("Next"), true,
                [this](const std::string& cur) {
                ask(tr("Change Password"), tr("Enter a new password."), tr("Next"), true,
                    [this, cur](const std::string& fresh) {
                    ask(tr("Change Password"), tr("Enter the new password again."), tr("Change Password"), true,
                        [this, cur, fresh](const std::string&) {
                            usersBusy_ = true;
                            showProgress(tr("Changing the password…"));
                            S::changeOwnPassword(cur, fresh, [this](bool ok, const std::string& e) {
                                usersBusy_ = false;
                                closeProgress();
                                if (ok) alert(tr("Password changed"),
                                              tr("Use the new password the next time you log in or unlock."));
                                else alert(tr("Couldn't change the password"), e);
                            });
                        }, "", [fresh](const std::string& again) { return sameAgain(again, fresh); });
                });
            });
        });
        pw.enabled = !usersBusy_;
        a.rows.push_back(pw);
    } else {
        Row pw = button(tr("Password"), tr("Reset Password…"), [this, u] {
            ask(tr("Reset Password"), trf("A new password for %1.", u.name.empty() ? u.login : u.name), tr("Next"),
                true,
                [this, u](const std::string& fresh) {
                    if (fresh.empty()) return;
                    ask(tr("Reset Password"), tr("Enter the new password again."), tr("Reset Password"), true,
                        [this, u, fresh](const std::string&) {
                            usersBusy_ = true;
                            S::setUserPassword(u, fresh, [this](bool ok, const std::string& e) {
                                userDone(ok, e, tr("Couldn't reset the password"));
                            });
                        }, "", [fresh](const std::string& again) { return sameAgain(again, fresh); });
                });
        });
        pw.enabled = can;
        if (u.passwordMode == 1) pw.detail = tr("Chooses a password at the next login");
        a.rows.push_back(pw);
    }
    Row adm = toggle(tr("Allow this user to administer this computer"), u.admin, [this, u](bool on) {
        usersBusy_ = true;
        S::setUserAdmin(u, on, [this](bool ok, const std::string& e) {
            userDone(ok, e, tr("Couldn't change the account type"));
        });
    }, tr("Administrators can install software, change system settings and manage users"));
    adm.enabled = can;
    a.rows.push_back(adm);
    if (!u.current) {
        Row on = toggle(tr("Allow this user to log in"), !u.locked, [this, u](bool v) {
            usersBusy_ = true;
            S::setUserLocked(u, !v, [this](bool ok, const std::string& e) {
                userDone(ok, e, tr("Couldn't change the account"));
            });
        }, u.locked ? tr("Turned off: the account and its files are kept") : "");
        on.enabled = can;
        a.rows.push_back(on);
    }
    Row auto_ = toggle(tr("Log in automatically"), u.autoLogin, [this, u](bool v) {
        usersBusy_ = true;
        S::setUserAutoLogin(u, v, [this](bool ok, const std::string& e) {
            userDone(ok, e, tr("Couldn't change automatic login"));
        });
    });
    auto_.enabled = can && !u.locked;
    a.rows.push_back(auto_);
    p.groups.push_back(a);

    Group d{tr("Details")};
    d.rows.push_back(value(tr("Account name"), u.login));
    d.rows.push_back(value(tr("User ID"), std::to_string(u.uid)));
    if (!u.home.empty()) d.rows.push_back(value(tr("Home folder"), u.home));
    if (!u.shell.empty()) d.rows.push_back(value(tr("Shell"), u.shell));
    std::string groups;
    for (auto& g : S::userGroups(u)) groups += (groups.empty() ? "" : ", ") + g;
    if (!groups.empty()) d.rows.push_back(value(tr("Groups"), groups));
    if (u.lastLogin > 0) {
        time_t t = (time_t)u.lastLogin;
        std::tm tm{};
        localtime_r(&t, &tm);
        d.rows.push_back(value(tr("Last login"), i18n::strftime(tr("%b %-d, %Y at %H:%M"), tm)));
    } else {
        d.rows.push_back(value(tr("Last login"), tr("Never")));
    }
    p.groups.push_back(d);

    if (!u.current) {
        Group x;
        x.rows.push_back(check(tr("Keep the home folder"), keepHome_, [this] { keepHome_ = !keepHome_; redraw(); }));
        x.rows.back().enabled = can;
        Row del = button(tr("Delete this user and their settings"), tr("Delete User…"), [this, u, shownName] {
            confirm(trf("Delete “%1”?", shownName),
                    keepHome_ ? trf("The account is removed; the home folder %1 stays on this computer.", u.home)
                              : trf("The account and everything in %1 are deleted. This can't be undone.", u.home),
                    tr("Delete User"), [this, u] {
                        usersBusy_ = true;
                        S::deleteUser(u, !keepHome_, [this](bool ok, const std::string& e) {
                            userDone(ok, e, tr("Couldn't delete the user"));
                            if (ok) back();
                        });
                    });
        });
        del.danger = true;
        del.enabled = can;
        x.rows.push_back(del);
        p.groups.push_back(x);
    }
    return p;
}

// New User: full name (the account name follows it until typed), password, administrator
Page SystemSettings::addUserPage() {
    Page p;
    auto& d = userDraft_;
    Group g{"", tr("The account name is the name of the home folder and can't be changed later.")};
    g.rows.push_back(link(tr("Full name"), [this] {
        ask(tr("Full name"), tr("The person's name, as shown at login."), tr("OK"), false,
            [this](const std::string& v) {
            userDraft_.name = v;
            if (!userDraft_.loginTyped) userDraft_.login = v.empty() ? "" : S::suggestLogin(v);
            redraw();
        }, userDraft_.name);
    }, d.name.empty() ? tr("Required") : d.name));
    std::string why = d.login.empty() ? "" : S::checkLogin(d.login);
    Row ln = link(tr("Account name"), [this] {
        ask(tr("Account name"), tr("Lowercase letters, digits, - and _, such as somchai."), tr("OK"), false,
            [this](const std::string& v) {
            userDraft_.login = v;
            userDraft_.loginTyped = !v.empty();
            redraw();
        }, userDraft_.login, [](const std::string& v) { return v.empty() ? std::string() : S::checkLogin(v); });
    }, d.login.empty() ? tr("Required") : d.login);
    if (!why.empty()) ln.detail = why;
    g.rows.push_back(ln);
    g.rows.push_back(link(tr("Password"), [this] {
        ask(tr("Password"), tr("Leave it empty to let them choose one when they first log in."), tr("Next"), true,
            [this](const std::string& v) {
            if (v.empty()) {
                userDraft_.password.clear();
                redraw();
                return;
            }
            ask(tr("Password"), tr("Enter the password again."), tr("OK"), true, [this, v](const std::string&) {
                userDraft_.password = v;
                redraw();
            }, "", [v](const std::string& again) { return sameAgain(again, v); });
        });
    }, d.password.empty() ? tr("Set at first login") : "••••••••"));
    g.rows.push_back(popup(tr("Account type"), {trc("account", "Standard"), tr("Administrator")}, d.admin ? 1 : 0,
                           [this](int i) { userDraft_.admin = i == 1; redraw(); }));
    p.groups.push_back(g);
    Group c;
    bool ready = !d.name.empty() && !d.login.empty() && why.empty();
    Row create = button(ready ? tr("Ready to create") : tr("Fill in the required settings"), tr("Create User"), [this] {
        usersBusy_ = true;
        showProgress(tr("Creating the account…"), trf("Setting up a home folder for %1.", userDraft_.login));
        S::createUser(userDraft_.login, userDraft_.name, userDraft_.admin, userDraft_.password,
                      [this](bool ok, const std::string& e) {
            closeProgress();
            userDone(ok, e, tr("Couldn't create the user"));
            if (ok) {
                userDraft_ = {};
                back();
            }
        });
    });
    create.primary = true;
    create.enabled = ready && usersUnlocked_ && !usersBusy_;
    c.rows.push_back(create);
    p.groups.push_back(c);
    return p;
}

// ------------------------------------------------ Keyboard, mouse, pad
Page SystemSettings::keyboard() {
    Page p;
    Group g;
    g.rows.push_back(gsToggle(tr("Key repeat"), KBD, "repeat"));
    int iv = S::gsInt(KBD, "repeat-interval", 30), dl = S::gsInt(KBD, "delay", 500);
    // "Key repeat rate" slow..fast, "Delay until repeat" long..short
    Row rate = slider(tr("Key repeat rate"), 1 - std::clamp((iv - 10) / 140.f, 0.f, 1.f),
                      [](float v) { S::gsSetInt(KBD, "repeat-interval", (int)std::lround(150 - v * 140)); },
                          "tortoise.fill", "hare.fill");
    rate.enabled = S::gsHas(KBD, "repeat-interval");
    g.rows.push_back(rate);
    Row delay = slider(tr("Delay until repeat"), 1 - std::clamp((dl - 150) / 1850.f, 0.f, 1.f),
                       [](float v) { S::gsSetInt(KBD, "delay", (int)std::lround(2000 - v * 1850)); }, "tortoise.fill",
                           "hare.fill");
    delay.enabled = S::gsHas(KBD, "delay");
    g.rows.push_back(delay);
    p.groups.push_back(g);
    Group k = inputSourcesGroup();
    k.rows.push_back(gsToggle(tr("Use a different input source for each window"), "org.gnome.desktop.input-sources",
                              "per-window"));
    p.groups.push_back(k);
    return p;
}

Page SystemSettings::mouse() {
    Page p;
    Group g;
    Row speed = slider(tr("Tracking speed"), (float)(S::gsDouble(MOUSE, "speed", 0) + 1) / 2,
                       [](float v) { S::gsSetDouble(MOUSE, "speed", v * 2 - 1); }, "tortoise.fill", "hare.fill");
    speed.enabled = S::gsHas(MOUSE, "speed");
    g.rows.push_back(speed);
    g.rows.push_back(gsToggle(tr("Natural scrolling"), MOUSE, "natural-scroll", false,
                              tr("Content tracks finger movement")));
    Row prim = popup(tr("Primary mouse button"), {tr("Left"), tr("Right")}, S::gsBool(MOUSE, "left-handed") ? 1 : 0,
                     [](int i) { S::gsSetBool(MOUSE, "left-handed", i == 1); });
    prim.enabled = S::gsHas(MOUSE, "left-handed");
    g.rows.push_back(prim);
    g.rows.push_back(gsEnum(tr("Pointer acceleration"), MOUSE, "accel-profile",
                            {{"default", tr("Default")}, {"adaptive", tr("On")}, {"flat", tr("Off")}}));
    p.groups.push_back(g);
    if (S::gsHas(MOUSE, "double-click")) {
        int dc = S::gsInt(MOUSE, "double-click", 400);
        Group d;
        d.rows.push_back(slider(tr("Double-click speed"), 1 - std::clamp((dc - 100) / 900.f, 0.f, 1.f),
                                [](float v) { S::gsSetInt(MOUSE, "double-click", (int)std::lround(1000 - v * 900)); },
                                "tortoise.fill", "hare.fill"));
        p.groups.push_back(d);
    }
    return p;
}

Page SystemSettings::trackpad() {
    Page p;
    if (!S::gsHas(TOUCH, "speed")) {
        p.groups.push_back({"", "", {value(tr("Trackpad"), tr("No trackpad settings on this system"))}});
        return p;
    }
    Group g{tr("Point & Click")};
    g.rows.push_back(slider(tr("Tracking speed"), (float)(S::gsDouble(TOUCH, "speed", 0) + 1) / 2,
                            [](float v) { S::gsSetDouble(TOUCH, "speed", v * 2 - 1); }, "tortoise.fill", "hare.fill"));
    g.rows.push_back(gsToggle(tr("Tap to click"), TOUCH, "tap-to-click", false, tr("Tap with one finger")));
    g.rows.push_back(gsEnum(tr("Secondary click"), TOUCH, "click-method",
                            {{"fingers", tr("Click with Two Fingers")}, {"areas", tr("Click in Bottom Right Corner")},
                             {"default", tr("Default")}}));
    g.rows.push_back(gsToggle(tr("Disable while typing"), TOUCH, "disable-while-typing"));
    p.groups.push_back(g);
    Group s{tr("Scroll & Zoom")};
    s.rows.push_back(gsToggle(tr("Natural scrolling"), TOUCH, "natural-scroll", false,
                              tr("Content tracks finger movement")));
    s.rows.push_back(gsToggle(tr("Two-finger scrolling"), TOUCH, "two-finger-scrolling-enabled"));
    s.rows.push_back(gsToggle(tr("Edge scrolling"), TOUCH, "edge-scrolling-enabled"));
    p.groups.push_back(s);
    // three-finger gestures (velocity-compositor's; settings.conf: the shell passes them on)
    Group ge{tr("More Gestures"), tr("Two-finger gestures, such as pinch to zoom, go to the app you are using.")};
    auto gesture = [this](const std::string& label, const std::string& key, const std::string& detail, const char* icon, Color tile) {
        Row r = toggle(label, settings().flag(key), [this, key](bool v) {
            settings().setFlag(key, v);
            saveSettings();   // the shell tells velocity-compositor
            redraw();
        }, detail);
        return withIcon(r, icon, tile);
    };
    ge.rows.push_back(gesture(tr("Mission Control"), "gesture.mission",
                              tr("Swipe up with three fingers, down to leave"), "rectangle.3.group", cBlue));
    ge.rows.push_back(gesture(tr("Switch between apps"), "gesture.apps", tr("Swipe left or right with three fingers"),
                              "rectangle.on.rectangle", cPurple));
    ge.rows.push_back(gesture(tr("Launchpad"), "gesture.launchpad",
                              tr("Pinch with your thumb and three fingers, spread to leave"), "square.grid.3x3.fill",
                              cGray));
    p.groups.push_back(ge);
    Group o;
    o.rows.push_back(gsEnum(tr("Trackpad"), TOUCH, "send-events",
                            {{"enabled", tr("On")}, {"disabled-on-external-mouse", tr("Off with an External Mouse")},
                             {"disabled", tr("Off")}}));
    p.groups.push_back(o);
    return p;
}

Page SystemSettings::printersPage() {
    Page p;
    Group g;
    for (auto& pr : S::printers()) {
        std::string n = pr.name;
        Row r = check(pr.name, pr.isDefault, [n] { S::setDefaultPrinter(n); });
        r.detail = pr.isDefault ? trf("%1 · Default", tr(pr.state)) : tr(pr.state);
        r.icon = "printer.fill";
        r.tile = cGray;
        g.rows.push_back(r);
    }
    if (g.rows.empty())
        g.rows.push_back(withIcon(value(tr("No printers"), trf("Add one in CUPS: %1", "localhost:631")), "printer.fill",
                                  cGray));
    p.groups.push_back(g);
    return p;
}

} // namespace settings
