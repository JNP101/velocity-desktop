#include "undo.h"
#include "ops.h"
#include "sphere/i18n.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace files::undo {

namespace {

const size_t kKeep = 30;   // steps kept each way

std::string storePath() {
    const char* r = getenv("XDG_RUNTIME_DIR");
    return std::string(r && *r ? r : "/tmp") + "/velocity-files-undo";
}

// fields: tab-separated, with \t \n \\ escaped
std::string esc(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '\t') o += "\\t";
        else if (c == '\n') o += "\\n";
        else o += c;
    }
    return o;
}
std::string unesc(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            o += n == 't' ? '\t' : n == 'n' ? '\n' : n;
        } else o += s[i];
    }
    return o;
}
std::vector<std::string> fields(const std::string& line) {
    std::vector<std::string> f;
    size_t p = 0;
    for (;;) {
        size_t t = line.find('\t', p);
        f.push_back(unesc(line.substr(p, t == std::string::npos ? std::string::npos : t - p)));
        if (t == std::string::npos) break;
        p = t + 1;
    }
    return f;
}

struct Stacks { std::vector<Step> undo, redo; };

Stacks load(int fd) {
    Stacks s;
    std::string data;
    lseek(fd, 0, SEEK_SET);
    char buf[8192];
    for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;) data.append(buf, (size_t)n);
    std::istringstream in(data);
    std::string line;
    Step* cur = nullptr;
    while (std::getline(in, line)) {
        auto f = fields(line);
        if (f[0] == "S" && f.size() >= 3) {
            auto& st = f[1] == "R" ? s.redo : s.undo;
            st.push_back({f[2], {}, {}});
            cur = &st.back();
        } else if (cur && (f[0] == "I" || f[0] == "X") && f.size() >= 4) {
            (f[0] == "I" ? cur->items : cur->replaced).push_back({f[1], f[2], f[3]});
        }
    }
    return s;
}

void save(int fd, const Stacks& s) {
    std::string o;
    auto put = [&](const std::vector<Step>& st, const char* which) {
        size_t from = st.size() > kKeep ? st.size() - kKeep : 0;
        for (size_t k = from; k < st.size(); k++) {
            o += std::string("S\t") + which + "\t" + esc(st[k].kind) + "\n";
            for (auto& i : st[k].items) o += "I\t" + esc(i.a) + "\t" + esc(i.b) + "\t" + esc(i.c) + "\n";
            for (auto& i : st[k].replaced) o += "X\t" + esc(i.a) + "\t" + esc(i.b) + "\t" + esc(i.c) + "\n";
        }
    };
    put(s.undo, "U");
    put(s.redo, "R");
    if (ftruncate(fd, 0) != 0) return;
    lseek(fd, 0, SEEK_SET);
    for (size_t w = 0; w < o.size();) {
        ssize_t n = write(fd, o.data() + w, o.size() - w);
        if (n <= 0) break;
        w += (size_t)n;
    }
}

// the store, locked while it lives (one window at a time)
struct Locked {
    int fd = -1;
    Locked() {
        fd = ::open(storePath().c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0) flock(fd, LOCK_EX);
    }
    ~Locked() {
        if (fd >= 0) {
            flock(fd, LOCK_UN);
            ::close(fd);
        }
    }
};

bool there(const std::string& p) {
    struct stat st;
    return !p.empty() && lstat(p.c_str(), &st) == 0;
}

std::string trashOne(const std::string& p, std::string& at) {
    std::vector<std::pair<std::string, std::string>> where;
    std::string e = files::trash({p}, &where);
    if (!e.empty()) return e;
    at = where.empty() ? "" : where[0].second;
    return "";
}

std::string putBackTo(std::string& at, const std::string& to) {
    if (at.empty() || !there(at)) return trf("“%1” isn't in the Trash any more.", files::baseName(to));
    if (files::trashOrigin(at) != to) {   // its note says somewhere else: move it there ourselves
        std::string e = files::moveTo(at, to);
        if (e.empty()) at.clear();
        return e;
    }
    std::string e = files::putBack(at);
    if (e.empty()) at.clear();
    return e;
}

// Undo (back = true) or Redo of one step, in place (its Trash places change)
std::string apply(Step& s, bool back, std::vector<std::string>& select) {
    const std::string& k = s.kind;
    std::string err;
    auto note = [&](const std::string& e) { if (err.empty() && !e.empty()) err = e; };
    // what Replace put in the Trash comes back after the copies go; goes again before they come
    auto replacedOut = [&] {
        for (auto& r : s.replaced) note(trashOne(r.a, r.c));
    };
    auto replacedIn = [&] {
        for (auto& r : s.replaced) note(putBackTo(r.c, r.a));
    };
    if (k == "rename" || k == "move") {
        if (!back) replacedOut();
        for (auto it = s.items.rbegin(); it != s.items.rend(); ++it) {
            const std::string& from = back ? it->b : it->a;
            const std::string& to = back ? it->a : it->b;
            if (!there(from)) {
                note(trf("“%1” couldn't be found.", files::baseName(from)));
                continue;
            }
            std::string e = files::moveTo(from, to);
            note(e);
            if (e.empty()) select.push_back(to);
        }
        if (back) replacedIn();
    } else if (k == "newfolder") {
        for (auto& i : s.items) {
            if (back) {
                if (rmdir(i.b.c_str()) == 0) i.c.clear();
                else if (errno == ENOTEMPTY || errno == EEXIST) note(trashOne(i.b, i.c));   // something was put in it
                else note(strerror(errno));
            } else {
                std::string e = i.c.empty() ? (mkdir(i.b.c_str(), 0755) == 0 ? "" : std::string(strerror(errno)))
                    : putBackTo(i.c, i.b);
                note(e);
                if (e.empty()) select.push_back(i.b);
            }
        }
    } else if (k == "trash" || k == "putback") {
        bool toTrash = (k == "trash") != back;   // trash's Redo, Put Back's Undo
        for (auto& i : s.items) {
            if (toTrash) note(trashOne(i.b, i.c));
            else {
                std::string e = putBackTo(i.c, i.b);
                note(e);
                if (e.empty()) select.push_back(i.b);
            }
        }
    } else if (k == "copy" || k == "duplicate" || k == "alias" || k == "expand" || k == "compress") {   // what it made
        if (back) {
            for (auto& i : s.items) note(trashOne(i.b, i.c));
            replacedIn();
            for (auto& i : s.items) select.push_back(i.a);
        } else {
            replacedOut();
            for (auto& i : s.items) {
                std::string e = putBackTo(i.c, i.b);
                note(e);
                if (e.empty()) select.push_back(i.b);
            }
        }
    }
    return err;
}

} // namespace

void push(const Step& s) {
    if (s.items.empty()) return;
    Locked l;
    if (l.fd < 0) return;
    Stacks st = load(l.fd);
    st.undo.push_back(s);
    st.redo.clear();
    save(l.fd, st);
}

bool peek(bool redo, Step& s) {
    Locked l;
    if (l.fd < 0) return false;
    Stacks st = load(l.fd);
    auto& v = redo ? st.redo : st.undo;
    if (v.empty()) return false;
    s = v.back();
    return true;
}

std::string label(const Step& s, bool redo) {
    const std::string& k = s.kind;
    size_t n = s.items.size();
    std::string one = n ? files::baseName(!s.items[0].b.empty() ? s.items[0].b : s.items[0].a) : "";
    if (k == "rename") return redo ? tr("Redo Rename") : tr("Undo Rename");
    if (k == "newfolder") return redo ? tr("Redo New Folder") : tr("Undo New Folder");
    if (k == "trash") return redo ? tr("Redo Move to Trash") : tr("Undo Move to Trash");
    if (k == "putback") return redo ? tr("Redo Put Back") : tr("Undo Put Back");
    if (k == "duplicate") return redo ? tr("Redo Duplicate") : tr("Undo Duplicate");
    if (k == "alias") return redo ? tr("Redo Make Alias") : tr("Undo Make Alias");
    if (k == "expand") return redo ? tr("Redo Expand") : tr("Undo Expand");
    if (k == "compress") return redo ? tr("Redo Compress") : tr("Undo Compress");
    if (k == "move")
        return n == 1 ? (redo ? trf("Redo Move of “%1”", one) : trf("Undo Move of “%1”", one))
                      : (redo ? trf("Redo Move of %1 Items", n) : trf("Undo Move of %1 Items", n));
    if (k == "copy")
        return n == 1 ? (redo ? trf("Redo Copy of “%1”", one) : trf("Undo Copy of “%1”", one))
                      : (redo ? trf("Redo Copy of %1 Items", n) : trf("Undo Copy of %1 Items", n));
    return redo ? tr("Redo") : tr("Undo");
}

bool perform(bool redo, std::string& error, std::vector<std::string>& select) {
    Locked l;
    if (l.fd < 0) return false;
    Stacks st = load(l.fd);
    auto& from = redo ? st.redo : st.undo;
    auto& to = redo ? st.undo : st.redo;
    if (from.empty()) return false;
    Step s = from.back();
    from.pop_back();
    error = apply(s, !redo, select);
    to.push_back(s);   // even partly done: what moved is where the step now says
    save(l.fd, st);
    return true;
}

} // namespace files::undo
