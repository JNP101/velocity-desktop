#pragma once
// An app's own settings (⌘, in its menu: "Settings…").
//
// AppPrefs: what the app keeps, in $XDG_CONFIG_HOME/velocityos/apps/<id>.conf ("key = value" lines; a key
// not there has the app's default). The app's windows read it, its settings window writes it; watch()
// tells a window when the file changed, so every window follows at once.
//
// PrefsWindow: the settings window itself (velocity-<id> --settings, one at a time: opened again, the one
// open comes forward). Panes along the top (a symbol and a name), each a column of grouped boxes whose
// rows are bound to keys: a switch, a pop-up menu or a check box. The window fits each pane's height.
#include "sphere/app.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace sphere {

class AppPrefs {
public:
    AppPrefs(std::string appId, std::map<std::string, std::string> defaults);
    void load();
    void save() const;
    std::string path() const;

    std::string str(const std::string& key) const;
    bool flag(const std::string& key) const { return str(key) == "1" || str(key) == "true"; }
    int num(const std::string& key) const { return atoi(str(key).c_str()); }
    void set(const std::string& key, const std::string& v) { v_[key] = v; }
    void setFlag(const std::string& key, bool on) { set(key, on ? "1" : "0"); }

    // An fd readable when the file may have changed (give it to App::watchFd); on it, call changed():
    // true when the file is new since the last load (it is loaded again then).
    int watch();
    bool changed();

private:
    std::string id_;
    std::map<std::string, std::string> defaults_, v_;
    long long stamp_ = -1;
    int fd_ = -1;
};

class PrefsWindow : public App {
public:
    struct Row {
        enum Kind { Switch, Popup, Check } kind = Switch;
        std::string label, detail, key;
        std::vector<std::string> options, values;   // Popup: what it shows, what it keeps
        std::string symbol;                          // Check: a symbol before the label
        bool enabled = true;
    };
    struct Group {
        std::string title, footer;
        std::vector<Row> rows;
        bool half = false;   // two half groups in a row stand side by side (short check lists)
    };
    struct Pane {
        std::string title, symbol;
        std::vector<Group> groups;
    };
    static Row switchRow(std::string label, std::string key, std::string detail = "");
    static Row popupRow(std::string label, std::string key, std::vector<std::string> options,
                        std::vector<std::string> values);
    static Row checkRow(std::string label, std::string key, std::string symbol = "");

    PrefsWindow(const AppDesc& desc, AppPrefs& prefs);
    // Call from main() for "--settings": true when a settings window of this app is open already (it was
    // brought forward: exit). Else this process is the one, and run() follows.
    static bool alreadyOpen(const std::string& appId);

protected:
    // the panes, built again every frame (labels follow the language; rows may depend on other keys)
    virtual std::vector<Pane> panes() = 0;
    // a row changed `key` (saved already)
    virtual void prefChanged(const std::string& key) {}
    AppPrefs& prefs() { return prefs_; }

    bool toolbarWindow() const override { return true; }
    void started(const std::vector<std::string>& args) override;
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    bool key(const platform::InputEvent& e) override;
    void scroll(const std::string& hit, float dy) override;
    void languageChanged() override;
    void tick() override;   // (a subclass's own tick() calls this one)

private:
    void buildRow(ui::Node& box, const Row& r, const std::string& id, bool last);
    void buildPopup(ui::Node& root);
    void choosePane(int i);
    void fit();
    const Row* rowFor(const std::string& id);
    std::vector<std::string> wrapLines(const std::string& s, text::Font f, float size, float maxW);

    AppPrefs& prefs_;
    int pane_ = 0;
    float scroll_ = 0, maxScroll_ = 0, contentH_ = 0;
    int fittedPane_ = -1, contentPane_ = -1;
    struct {
        bool open = false;
        std::string row;
        Rect anchor;
    } popup_;
    std::map<std::string, Rect> anchors_;
    std::vector<Pane> cached_;
};

} // namespace sphere
