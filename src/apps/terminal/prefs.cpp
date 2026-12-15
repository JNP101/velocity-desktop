// Terminal ▸ Settings… (prefs.h)
#include "prefs.h"
#include "pty.h"

using namespace sphere;

sphere::AppPrefs& terminalPrefs() {
    static AppPrefs p("terminal", {
        {"fontSize", "13"}, {"spacing", "normal"}, {"cursor", "block"}, {"cursorBlink", "1"},
        {"appearance", "system"}, {"glass", "1"}, {"bellDot", "1"},
        {"shell", ""}, {"newTabDir", "same"}, {"scrollback", "10000"}, {"onExit", "close"},
        {"useOther", "1"},
    });
    return p;
}

namespace {

std::string baseName(const std::string& p) { return p.substr(p.rfind('/') + 1); }

class TerminalSettings : public PrefsWindow {
public:
    TerminalSettings() : PrefsWindow(*findApp("terminal"), terminalPrefs()) {}

protected:
    std::vector<Pane> panes() override {
        Pane text{tr("Text"), "textformat.size", {}};
        std::vector<std::string> sizes = {"11", "12", "13", "14", "15", "16", "18", "20"}, sizeNames;
        for (auto& s : sizes) sizeNames.push_back(trf("%1 pt", s));
        text.groups.push_back({tr("Font"), tr("Text is set in the system's monospaced font."),
                               {popupRow(tr("Size"), "fontSize", sizeNames, sizes),
                                popupRow(tr("Line spacing"), "spacing", {tr("Compact"), tr("Normal"), tr("Relaxed")},
                                         {"compact", "normal", "relaxed"})}});
        text.groups.push_back({tr("Cursor"), tr("A program may ask for a cursor of its own while it runs."),
                               {popupRow(tr("Shape"), "cursor", {tr("Block"), tr("Underline"), tr("Bar")},
                                         {"block", "underline", "bar"}),
                                switchRow(tr("Blink"), "cursorBlink")}});

        Pane look{tr("Appearance"), "circle.lefthalf.filled", {}};
        look.groups.push_back({tr("Window"), "",
                               {popupRow(tr("Colors"), "appearance", {tr("Follow the System"), tr("Light"), tr("Dark")},
                                         {"system", "light", "dark"}),
                                switchRow(tr("Glass background"), "glass",
                                          tr("The desktop shows through behind the text, blurred."))}});
        look.groups.push_back({tr("Tabs"), "",
                               {switchRow(tr("Mark tabs that ring the bell"), "bellDot",
                                          tr("A dot on a tab in the background when its program rings the bell."))}});

        Pane shell{tr("Shell"), "terminal", {}};
        std::vector<std::string> shellNames = {trf("Login Shell (%1)", baseName(term::userShell()))}, shellPaths = {""};
        for (auto& s : term::installedShells()) {
            shellNames.push_back(baseName(s));
            shellPaths.push_back(s);
        }
        shell.groups.push_back({tr("New Tabs"), "",
                                {popupRow(tr("Shell"), "shell", shellNames, shellPaths),
                                 popupRow(tr("Open in"), "newTabDir", {tr("The Same Folder"), tr("Home")},
                                          {"same", "home"})}});
        shell.groups.push_back({tr("Scrollback"), "",
                                {popupRow(tr("Lines kept"), "scrollback", {"1,000", "10,000", "50,000", "100,000"},
                                          {"1000", "10000", "50000", "100000"})}});
        shell.groups.push_back({tr("When the Shell Exits"), "",
                                {popupRow(tr("The tab"), "onExit", {tr("Closes"), tr("Stays Open")},
                                          {"close", "keep"})}});
        shell.groups.push_back({tr("Other Terminals"), "",
                                {switchRow(tr("Open kitty or Console instead, when installed"), "useOther",
                                           tr("Off: Velocity's own terminal always opens."))}});
        return {text, look, shell};
    }
};

} // namespace

int runTerminalSettings(int argc, char** argv) {
    if (PrefsWindow::alreadyOpen("terminal")) return 0;
    std::vector<char*> rest = {argv[0]};
    for (int i = 2; i < argc; i++) rest.push_back(argv[i]);
    TerminalSettings w;
    return w.run((int)rest.size(), rest.data());
}
