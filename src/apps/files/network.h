#pragma once
// Files' network: servers and shares through GIO / GVFS - SMB (Windows, Samba, most NAS), NFS, AFP,
// SFTP, FTP and WebDAV - mounted for this user (no root) and opened as folders through GVFS's FUSE folder
// ($XDG_RUNTIME_DIR/gvfs). Computers on the network come from GVFS's network:/// (Avahi / Bonjour,
// WS-Discovery, SMB browsing). Everything is asynchronous: the callbacks run from the GLib main loop
// (Files::tick).
#include <functional>
#include <string>
#include <vector>

namespace finder::net {

// What the user typed as a URI: "nas.local/share" and "\\nas\share" are SMB, "ssh://" is SFTP,
// "https://" WebDAV; "" (and *err) if it isn't an address
std::string toUri(const std::string& typed, std::string* err = nullptr);
std::string kindOf(const std::string& uri);   // "SMB", "NFS", "AFP", "SFTP", "FTP", "WebDAV", ""
std::string hostOf(const std::string& uri);   // "nas.local"
// smb://host or smb://host/ (no share): the server's shares are listed, not mounted
bool isServerOnly(const std::string& uri);

// Connect to Server's recent servers (newest first), in $XDG_CONFIG_HOME/velocityos/servers
std::vector<std::string> recentServers();
void rememberServer(const std::string& uri);
void forgetServer(const std::string& uri);

// a server asks for a name and password
struct Login {
    std::string message, user, domain;
    bool askUser = true, askDomain = false, askPassword = true;
    bool anonymous = false;   // "Guest" allowed
    bool canSave = false;     // the password can be remembered (a keyring)
};
struct LoginAnswer {
    bool ok = false, anonymous = false, save = false;
    std::string user, password, domain;
};
struct Handlers {
    std::function<void(const Login&, std::function<void(const LoginAnswer&)>)> login;
    // a question (an unknown SSH host key...): the choice's index, -1 = cancelled
    std::function<void(const std::string& msg, const std::vector<std::string>& choices, std::function<void(int)>)> question;
};

// mounts uri (if it isn't yet); done(true, its local folder) or done(false, why). cancelled: no message.
void mount(const std::string& uri, const Handlers& h,
           std::function<void(bool ok, const std::string& pathOrError)> done);

struct Item {
    std::string name, uri;
    bool server = false;   // a computer (its shares are listed when opened); else a share
};
// network:/// (the computers found), or a server's shares (smb://host/): mounted first when it has to be
void browse(const std::string& uri, const Handlers& h,
            std::function<void(bool ok, const std::string& err, std::vector<Item> items)> done);

struct Mounted {
    std::string name, path, uri;
};
std::vector<Mounted> mountedShares();          // network mounts that have a local folder
bool isNetworkPath(const std::string& path);   // inside one of them (GVFS's FUSE folder)
void unmount(const std::string& path, std::function<void(bool ok, const std::string& err)> done);

}   // namespace finder::net
