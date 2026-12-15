#include "greeter/greetd.h"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace greeter {

Greetd::~Greetd() {
    if (fd_ >= 0) close(fd_);
}

bool Greetd::connect(const std::string& path) {
    if (path.empty()) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) { close(fd); return false; }
    memcpy(a.sun_path, path.c_str(), path.size() + 1);
    if (::connect(fd, (sockaddr*)&a, sizeof a) != 0) {
        fprintf(stderr, "[greeter] greetd at %s: %s\n", path.c_str(), strerror(errno));
        close(fd);
        return false;
    }
    fd_ = fd;
    return true;
}

bool Greetd::send(Req kind, const std::string& json) {
    if (fd_ < 0) return false;
    std::string msg(4, '\0');
    uint32_t n = (uint32_t)json.size();
    memcpy(msg.data(), &n, 4);   // native byte order
    msg += json;
    size_t off = 0;
    while (off < msg.size()) {
        ssize_t w = ::send(fd_, msg.data() + off, msg.size() - off, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        off += (size_t)w;
    }
    sent_.push_back(kind);
    return true;
}

bool Greetd::createSession(const std::string& user) {
    return send(Req::Create, "{\"type\":\"create_session\",\"username\":" + jsonQuote(user) + "}");
}

bool Greetd::respond(const std::string* response) {
    if (!response) return send(Req::Respond, "{\"type\":\"post_auth_message_response\"}");
    return send(Req::Respond, "{\"type\":\"post_auth_message_response\",\"response\":" + jsonQuote(*response) + "}");
}

bool Greetd::startSession(const std::vector<std::string>& cmd, const std::vector<std::string>& env) {
    auto list = [](const std::vector<std::string>& v) {
        std::string s = "[";
        for (size_t i = 0; i < v.size(); i++) s += (i ? "," : "") + jsonQuote(v[i]);
        return s + "]";
    };
    return send(Req::Start, "{\"type\":\"start_session\",\"cmd\":" + list(cmd) + ",\"env\":" + list(env) + "}");
}

bool Greetd::cancelSession() { return send(Req::Cancel, "{\"type\":\"cancel_session\"}"); }

bool Greetd::read(std::vector<std::pair<Req, Reply>>& out) {
    if (fd_ < 0) return false;
    char buf[4096];
    for (;;) {
        ssize_t n = recv(fd_, buf, sizeof buf, MSG_DONTWAIT);
        if (n > 0) { in_.append(buf, (size_t)n); continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        close(fd_);   // closed (0) or broken
        fd_ = -1;
        break;
    }
    while (in_.size() >= 4) {
        uint32_t len;
        memcpy(&len, in_.data(), 4);
        if (in_.size() < 4 + (size_t)len) break;
        Reply r;
        if (!parseReply(in_.substr(4, len), r))
            r.type = "error", r.errorType = "error", r.description = "bad reply from greetd";
        Req kind = sent_.empty() ? Req::Cancel : sent_.front();
        if (!sent_.empty()) sent_.pop_front();
        out.push_back({kind, r});
        in_.erase(0, 4 + (size_t)len);
    }
    return fd_ >= 0;
}

// ---------------------------------------------------------------- JSON

std::string jsonQuote(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) {
                char b[8];
                snprintf(b, sizeof b, "\\u%04x", c);
                o += b;
            } else {
                o += (char)c;
            }
        }
    }
    return o + "\"";
}

namespace {

struct Parser {
    const std::string& s;
    size_t i = 0;
    void ws() { while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) i++; }
    bool eat(char c) { ws(); if (i < s.size() && s[i] == c) { i++; return true; } return false; }
    static void utf8(std::string& o, uint32_t cp) {
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) { o += (char)(0xC0 | cp >> 6); o += (char)(0x80 | (cp & 63)); }
        else if (cp < 0x10000) {
            o += (char)(0xE0 | cp >> 12);
            o += (char)(0x80 | (cp >> 6 & 63));
            o += (char)(0x80 | (cp & 63));
        }
        else {
            o += (char)(0xF0 | cp >> 18);
            o += (char)(0x80 | (cp >> 12 & 63));
            o += (char)(0x80 | (cp >> 6 & 63));
            o += (char)(0x80 | (cp & 63));
        }
    }
    bool hex4(uint32_t& v) {
        if (i + 4 > s.size()) return false;
        v = 0;
        for (int k = 0; k < 4; k++) {
            char c = s[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else return false;
        }
        return true;
    }
    bool str(std::string& o) {
        ws();
        if (i >= s.size() || s[i] != '"') return false;
        i++;
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return true;
            if (c != '\\') { o += c; continue; }
            if (i >= s.size()) return false;
            char e = s[i++];
            switch (e) {
            case 'n': o += '\n'; break;
            case 't': o += '\t'; break;
            case 'r': o += '\r'; break;
            case 'b': o += '\b'; break;
            case 'f': o += '\f'; break;
            case 'u': {
                uint32_t cp;
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                    i += 2;
                    uint32_t lo;
                    if (!hex4(lo)) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                utf8(o, cp);
                break;
            }
            default: o += e;
            }
        }
        return false;
    }
    // any value we don't keep (numbers, literals, nested objects / arrays)
    bool skip() {
        ws();
        if (i >= s.size()) return false;
        if (s[i] == '"') { std::string t; return str(t); }
        if (s[i] == '{' || s[i] == '[') {
            int depth = 0;
            while (i < s.size()) {
                char c = s[i];
                if (c == '"') { std::string t; if (!str(t)) return false; continue; }
                if (c == '{' || c == '[') depth++;
                if (c == '}' || c == ']') depth--;
                i++;
                if (depth == 0) return true;
            }
            return false;
        }
        while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']') i++;
        return true;
    }
};

} // namespace

bool parseReply(const std::string& json, Reply& r) {
    Parser p{json};
    if (!p.eat('{')) return false;
    if (p.eat('}')) return false;
    for (;;) {
        std::string key;
        if (!p.str(key) || !p.eat(':')) return false;
        std::string* into = key == "type" ? &r.type
                          : key == "error_type" ? &r.errorType
                          : key == "description" ? &r.description
                          : key == "auth_message_type" ? &r.authType
                          : key == "auth_message" ? &r.authMessage : nullptr;
        p.ws();
        if (into && p.i < json.size() && json[p.i] == '"') {
            if (!p.str(*into)) return false;
        } else if (!p.skip()) {
            return false;
        }
        if (p.eat(',')) continue;
        if (p.eat('}')) break;
        return false;
    }
    return !r.type.empty();
}

} // namespace greeter
