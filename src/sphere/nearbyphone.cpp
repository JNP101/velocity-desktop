// Nearby with phones and other computers: the protocol (see nearbyphone.h). Finding them: nearbymdns.cpp.
#include "sphere/nearbyphone.h"

#include "sphere/i18n.h"

#include <gio/gio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace fs = std::filesystem;

namespace sphere::nearby::phone {

// ================================================================ protobuf, as little as it takes
namespace {
struct PbW {   // a message being written
    std::string b;
    void varint(uint64_t v) {
        while (v >= 0x80) { b += char((v & 0x7F) | 0x80); v >>= 7; }
        b += char(v);
    }
    PbW& u(int f, uint64_t v) { varint(uint64_t(f) << 3); varint(v); return *this; }
    PbW& i(int f, int64_t v) { return u(f, uint64_t(v)); }
    PbW& s(int f, const std::string& v) { varint((uint64_t(f) << 3) | 2); varint(v.size()); b += v; return *this; }
    PbW& m(int f, const PbW& w) { return s(f, w.b); }
};
struct PbR {   // a message read: its fields in order (numbers, and the bytes of length-delimited ones)
    struct F { int n; int wt; uint64_t v; std::string s; };
    std::vector<F> f;
    bool ok = true;
    PbR() = default;
    explicit PbR(const std::string& d) {
        size_t p = 0;
        auto varint = [&](uint64_t& v) {
            v = 0;
            for (int sh = 0; sh < 64; sh += 7) {
                if (p >= d.size()) return false;
                uint8_t c = uint8_t(d[p++]);
                v |= uint64_t(c & 0x7F) << sh;
                if (!(c & 0x80)) return true;
            }
            return false;
        };
        while (p < d.size()) {
            uint64_t key;
            if (!varint(key)) { ok = false; return; }
            F x{int(key >> 3), int(key & 7), 0, {}};
            if (x.wt == 0) { if (!varint(x.v)) { ok = false; return; } }
            else if (x.wt == 1 || x.wt == 5) {
                size_t n = x.wt == 1 ? 8 : 4;
                if (p + n > d.size()) { ok = false; return; }
                for (size_t k = 0; k < n; k++) x.v |= uint64_t(uint8_t(d[p + k])) << (8 * k);
                p += n;
            } else if (x.wt == 2) {
                uint64_t n;
                if (!varint(n) || n > d.size() - p) { ok = false; return; }
                x.s = d.substr(p, n);
                p += n;
            } else { ok = false; return; }
            f.push_back(std::move(x));
        }
    }
    const F* last(int n) const {
        for (auto it = f.rbegin(); it != f.rend(); ++it)
            if (it->n == n) return &*it;
        return nullptr;
    }
    bool has(int n) const { return last(n) != nullptr; }
    uint64_t u(int n, uint64_t def = 0) const { auto* x = last(n); return x ? x->v : def; }
    int64_t i(int n) const { return int64_t(u(n)); }
    std::string s(int n) const { auto* x = last(n); return x ? x->s : std::string(); }
    PbR m(int n) const { return PbR(s(n)); }
    std::vector<PbR> all(int n) const {
        std::vector<PbR> r;
        for (auto& x : f)
            if (x.n == n && x.wt == 2) r.emplace_back(x.s);
        return r;
    }
};

// ---- the messages' numbers (the protocol's .proto files)
// OfflineFrame: 1 version (V1 = 1), 2 v1 { 1 type, 2 connection_request, 3 connection_response,
//   4 payload_transfer, 6 keep_alive, 7 disconnection }
enum { kConnectionRequest = 1, kConnectionResponse = 2, kPayloadTransfer = 3, kKeepAlive = 5, kDisconnection = 6 };
// sharing Frame: 1 version, 2 v1 { 1 type, 2 introduction, 3 connection_response, 4 paired_key_encryption,
//   5 paired_key_result }
enum { kIntroduction = 1, kResponse = 2, kPairedKeyEncryption = 3, kPairedKeyResult = 4, kCancel = 6 };
enum { kAccept = 1, kReject = 2, kUnsupported = 4 };
enum { kBytes = 1, kFile = 2 };   // PayloadHeader.type

std::string offline(int type, int field = 0, const PbW& body = {}) {
    PbW v1;
    v1.u(1, type);
    if (field) v1.m(field, body);
    return PbW().u(1, 1).m(2, v1).b;
}
std::string sharing(int type, int field = 0, const PbW& body = {}) {
    PbW v1;
    v1.u(1, type);
    if (field) v1.m(field, body);
    return PbW().u(1, 1).m(2, v1).b;
}

// ================================================================ crypto (OpenSSL)
std::string randomBytes(size_t n) {
    std::string s(n, '\0');
    RAND_bytes(reinterpret_cast<unsigned char*>(s.data()), int(n));
    return s;
}
std::string digest(const EVP_MD* md, const std::string& d) {
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    EVP_Digest(d.data(), d.size(), out, &n, md, nullptr);
    return std::string(reinterpret_cast<char*>(out), n);
}
std::string hmac(const std::string& key, const std::string& d) {
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    HMAC(EVP_sha256(), key.data(), int(key.size()), reinterpret_cast<const unsigned char*>(d.data()), d.size(), out,
         &n);
    return std::string(reinterpret_cast<char*>(out), n);
}
std::string hkdf(const std::string& salt, const std::string& ikm, const std::string& info, size_t len) {
    std::string out(len, '\0');
    EVP_PKEY_CTX* c = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
    size_t n = len;
    bool ok = c && EVP_PKEY_derive_init(c) > 0 && EVP_PKEY_CTX_set_hkdf_md(c, EVP_sha256()) > 0 &&
              EVP_PKEY_CTX_set1_hkdf_salt(c, reinterpret_cast<const unsigned char*>(salt.data()),
                                          int(salt.size())) > 0 &&
              EVP_PKEY_CTX_set1_hkdf_key(c, reinterpret_cast<const unsigned char*>(ikm.data()), int(ikm.size())) > 0 &&
              EVP_PKEY_CTX_add1_hkdf_info(c, reinterpret_cast<const unsigned char*>(info.data()),
                                          int(info.size())) > 0 &&
              EVP_PKEY_derive(c, reinterpret_cast<unsigned char*>(out.data()), &n) > 0;
    EVP_PKEY_CTX_free(c);
    return ok ? out : std::string();
}
bool aes(bool enc, const std::string& key, const std::string& iv, const std::string& in, std::string& out) {
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    out.assign(in.size() + 32, '\0');
    int n1 = 0, n2 = 0;
    bool ok = c && EVP_CipherInit_ex(c, EVP_aes_256_cbc(), nullptr, reinterpret_cast<const unsigned char*>(key.data()),
                                     reinterpret_cast<const unsigned char*>(iv.data()), enc ? 1 : 0) > 0 &&
              EVP_CipherUpdate(c, reinterpret_cast<unsigned char*>(out.data()), &n1,
                               reinterpret_cast<const unsigned char*>(in.data()), int(in.size())) > 0 &&
              EVP_CipherFinal_ex(c, reinterpret_cast<unsigned char*>(out.data()) + n1, &n2) > 0;
    EVP_CIPHER_CTX_free(c);
    out.resize(ok ? size_t(n1 + n2) : 0);
    return ok;
}

// a P-256 key pair: its public half as the protocol writes it (x and y big-endian, as signed numbers)
struct Key {
    EVP_PKEY* k = nullptr;
    Key() { k = EVP_EC_gen("P-256"); }
    ~Key() { EVP_PKEY_free(k); }
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    static std::string coord(const BIGNUM* bn) {
        std::string s(32, '\0');
        BN_bn2binpad(bn, reinterpret_cast<unsigned char*>(s.data()), 32);
        if (uint8_t(s[0]) & 0x80) s.insert(s.begin(), '\0');   // (else it would read as negative)
        return s;
    }
    std::string genericPublic() const {   // GenericPublicKey { 1 type EC_P256 = 1, 2 { 1 x, 2 y } }
        BIGNUM *x = nullptr, *y = nullptr;
        EVP_PKEY_get_bn_param(k, OSSL_PKEY_PARAM_EC_PUB_X, &x);
        EVP_PKEY_get_bn_param(k, OSSL_PKEY_PARAM_EC_PUB_Y, &y);
        std::string r = x && y ? PbW().u(1, 1).m(2, PbW().s(1, coord(x)).s(2, coord(y))).b : std::string();
        BN_free(x);
        BN_free(y);
        return r;
    }
    // the shared secret with a GenericPublicKey's point ("": not a key on the curve)
    std::string agree(const std::string& generic) const {
        PbR g(generic);
        if (!g.ok || g.u(1) != 1) return "";
        PbR ec = g.m(2);
        auto fit = [](std::string v) {   // 32 bytes: leading zeros dropped or added
            while (v.size() > 32 && v[0] == '\0') v.erase(v.begin());
            if (v.size() > 32) return std::string();
            return std::string(32 - v.size(), '\0') + v;
        };
        std::string x = fit(ec.s(1)), y = fit(ec.s(2));
        if (x.empty() || y.empty()) return "";
        std::string pt = "\x04" + x + y;
        OSSL_PARAM_BLD* b = OSSL_PARAM_BLD_new();
        OSSL_PARAM_BLD_push_utf8_string(b, OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0);
        OSSL_PARAM_BLD_push_octet_string(b, OSSL_PKEY_PARAM_PUB_KEY, pt.data(), pt.size());
        OSSL_PARAM* ps = OSSL_PARAM_BLD_to_param(b);
        EVP_PKEY_CTX* fc = EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr);
        EVP_PKEY* peer = nullptr;
        if (fc && EVP_PKEY_fromdata_init(fc) > 0) EVP_PKEY_fromdata(fc, &peer, EVP_PKEY_PUBLIC_KEY, ps);
        EVP_PKEY_CTX_free(fc);
        OSSL_PARAM_free(ps);
        OSSL_PARAM_BLD_free(b);
        std::string out;
        if (peer) {
            EVP_PKEY_CTX* dc = EVP_PKEY_CTX_new(k, nullptr);
            size_t n = 0;
            if (dc && EVP_PKEY_derive_init(dc) > 0 && EVP_PKEY_derive_set_peer(dc, peer) > 0 &&
                EVP_PKEY_derive(dc, nullptr, &n) > 0) {
                out.assign(n, '\0');
                if (EVP_PKEY_derive(dc, reinterpret_cast<unsigned char*>(out.data()), &n) <= 0) out.clear();
                else out.resize(n);
            }
            EVP_PKEY_CTX_free(dc);
            EVP_PKEY_free(peer);
        }
        return out;
    }
};

// the 4 digits both sides show (from the UKEY2 authentication string)
std::string fourDigits(const std::string& auth) {
    int hash = 0, mult = 1;
    for (char c : auth) {
        hash = (hash + int(static_cast<signed char>(c)) * mult) % 9973;
        mult = (mult * 31) % 9973;
    }
    char b[8];
    snprintf(b, sizeof b, "%04d", hash < 0 ? -hash : hash);
    return b;
}

// ================================================================ a connection
constexpr size_t kMaxFrame = 16u << 20;
constexpr size_t kChunk = 512 * 1024;
const char* const kNextProtocol = "AES_256_CBC-HMAC_SHA256";

bool sendAll(int fd, const char* p, size_t n) {
    while (n) {
        ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= size_t(w);
    }
    return true;
}
// waits for fd to be readable: 1 yes, 0 the time is up (or cancelled), -1 broken
int waitIn(int fd, int timeoutMs, const std::atomic<bool>* cancel) {
    for (int waited = 0;;) {
        pollfd pf{fd, POLLIN, 0};
        int r = poll(&pf, 1, 200);
        if (r > 0) return 1;
        if (r < 0 && errno != EINTR) return -1;
        if (cancel && cancel->load()) return 0;
        waited += 200;
        if (timeoutMs >= 0 && waited >= timeoutMs) return 0;
    }
}
bool readAll(int fd, char* p, size_t n, const std::atomic<bool>* cancel) {
    while (n) {
        if (waitIn(fd, 30000, cancel) != 1) return false;
        ssize_t r = recv(fd, p, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r;
        n -= size_t(r);
    }
    return true;
}

struct Conn {
    int fd = -1;
    bool server = false;
    std::string encKey, decKey, sendMac, recvMac, code;
    int32_t seqOut = 0, seqIn = 0;
    bool secure = false;
    const std::atomic<bool>* cancel = nullptr;
    double lastSent = 0;

    ~Conn() { if (fd >= 0) close(fd); }

    bool sendPlain(const std::string& m) {
        uint8_t h[4] = {uint8_t(m.size() >> 24), uint8_t(m.size() >> 16), uint8_t(m.size() >> 8), uint8_t(m.size())};
        lastSent = monoNow();
        return sendAll(fd, reinterpret_cast<const char*>(h), 4) && sendAll(fd, m.data(), m.size());
    }
    // timeoutMs: for the first byte (-1: no limit but `cancel`)
    bool readPlain(std::string& m, int timeoutMs) {
        if (waitIn(fd, timeoutMs, cancel) != 1) return false;
        uint8_t h[4];
        if (!readAll(fd, reinterpret_cast<char*>(h), 4, cancel)) return false;
        size_t n = (size_t(h[0]) << 24) | (size_t(h[1]) << 16) | (size_t(h[2]) << 8) | h[3];
        if (n > kMaxFrame) return false;
        m.assign(n, '\0');
        return readAll(fd, m.data(), n, cancel);
    }
    // an OfflineFrame, encrypted: SecureMessage { 1 HeaderAndBody { 1 Header, 2 body }, 2 signature }
    bool send(const std::string& frame) {
        std::string d2d = PbW().s(1, frame).i(2, ++seqOut).b, iv = randomBytes(16), body;
        if (!aes(true, encKey, iv, d2d, body)) return false;
        PbW header;   // signature HMAC_SHA256 = 1, encryption AES_256_CBC = 2, iv, metadata: GcmMetadata
        header.u(1, 1).u(2, 2).s(5, iv).s(6, PbW().u(1, 13).u(2, 1).b);
        std::string hb = PbW().m(1, header).s(2, body).b;
        return sendPlain(PbW().s(1, hb).s(2, hmac(sendMac, hb)).b);
    }
    bool read(std::string& frame, int timeoutMs) {
        std::string raw;
        if (!readPlain(raw, timeoutMs)) return false;
        PbR sm(raw);
        std::string hb = sm.s(1), sig = sm.s(2), mac = hmac(recvMac, hb);
        if (!sm.ok || sig.size() != mac.size() || CRYPTO_memcmp(sig.data(), mac.data(), mac.size()) != 0) return false;
        PbR h(hb);
        PbR header = h.m(1);
        std::string d2d;
        if (!h.ok || header.u(2) != 2 || header.s(5).size() != 16 || !aes(false, decKey, header.s(5), h.s(2), d2d))
            return false;
        PbR m(d2d);
        if (!m.ok || int32_t(m.u(2)) != ++seqIn) return false;
        frame = m.s(1);
        return true;
    }
    // a sharing frame, as the BYTES payload it travels in (all of it, then an empty last chunk)
    bool sendSharing(const std::string& f) {
        int64_t id = randomId();
        auto payload = [&](int64_t offset, int flags, const std::string& body) {
            PbW header;
            header.i(1, id).u(2, kBytes).i(3, int64_t(f.size())).u(4, 0);
            PbW chunk;
            chunk.u(1, uint64_t(flags)).i(2, offset).s(3, body);
            return offline(kPayloadTransfer, 4, PbW().u(1, 1).m(2, header).m(3, chunk));
        };
        return send(payload(0, 0, f)) && send(payload(int64_t(f.size()), 1, ""));
    }
    bool keepAlive(bool ack) { return send(offline(kKeepAlive, 6, PbW().u(1, ack ? 1 : 0))); }
    void disconnect() {
        if (secure) send(offline(kDisconnection, 7, PbW()));
        else sendPlain(offline(kDisconnection, 7, PbW()));
    }
    static int64_t randomId() {
        int64_t v;
        RAND_bytes(reinterpret_cast<unsigned char*>(&v), sizeof v);
        return v & 0x7FFFFFFFFFFFFFFFll;
    }

    // UKEY2: the keys and the code, from both Init messages and the shared secret
    bool derive(const std::string& secret, const std::string& clientInit, const std::string& serverInit) {
        if (secret.empty()) return false;
        std::string dhs = digest(EVP_sha256(), secret), info = clientInit + serverInit;
        std::string auth = hkdf("UKEY2 v1 auth", dhs, info, 32), next = hkdf("UKEY2 v1 next", dhs, info, 32);
        std::string d2dSalt = digest(EVP_sha256(), "D2D"), smSalt = digest(EVP_sha256(), "SecureMessage");
        std::string client = hkdf(d2dSalt, next, "client", 32), srv = hkdf(d2dSalt, next, "server", 32);
        std::string cEnc = hkdf(smSalt, client, "ENC:2", 32), cSig = hkdf(smSalt, client, "SIG:1", 32);
        std::string sEnc = hkdf(smSalt, srv, "ENC:2", 32), sSig = hkdf(smSalt, srv, "SIG:1", 32);
        if (auth.empty() || cEnc.empty() || sEnc.empty()) return false;
        encKey = server ? sEnc : cEnc;
        sendMac = server ? sSig : cSig;
        decKey = server ? cEnc : sEnc;
        recvMac = server ? cSig : sSig;
        code = fourDigits(auth);
        return true;
    }
    std::string connectionResponse() const {   // accepted; os: Linux (100)
        return offline(kConnectionResponse, 3, PbW().u(1, 0).u(3, 1).m(4, PbW().u(1, 100)));
    }
};

// endpoint info: byte 0 its device type << 1 (visible), 16 random bytes, the name's length and the name
struct Info { std::string name; int type = 0; };
Info parseInfo(const std::string& e) {
    Info r;
    if (e.size() < 18) return r;
    r.type = (uint8_t(e[0]) >> 1) & 7;
    size_t n = uint8_t(e[17]);
    if (!(uint8_t(e[0]) & 0x10) && e.size() >= 18 + n) r.name = cleanName(e.substr(18, n));
    return r;
}
std::string kindText(int type) {
    switch (type) {
    case 1: case 5: return tr("Phone");
    case 2: return tr("Tablet");
    default: return tr("Computer");
    }
}

std::string mimeOf(const std::string& name) {
    gchar* ct = g_content_type_guess(name.c_str(), nullptr, 0, nullptr);
    gchar* mime = ct ? g_content_type_get_mime_type(ct) : nullptr;
    std::string r = mime ? mime : "application/octet-stream";
    g_free(mime);
    g_free(ct);
    return r;
}
int fileType(const std::string& mime) {   // FileMetadata.Type
    if (mime.rfind("image/", 0) == 0) return 1;
    if (mime.rfind("video/", 0) == 0) return 2;
    if (mime.rfind("audio/", 0) == 0) return 4;
    return 5;
}
// a name from the other side, as one part of a path here
std::string safePart(std::string s) {
    for (char& c : s)
        if (c == '/' || c == '\0' || c == '\n' || c == '\r') c = '_';
    if (s.empty() || s == "." || s == "..") s = "file";
    if (s.size() > 200) s.resize(200);
    return s;
}
} // namespace

// ================================================================ names
std::string endpointId(const std::string& nearbyId) {
    std::string h = digest(EVP_sha256(), "velocity-nearby " + nearbyId), r;
    static const char* abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (int k = 0; k < 4; k++) r += abc[uint8_t(h[size_t(k)]) % 36];
    return r;
}

std::string instanceName(const std::string& endpoint) {
    std::string raw = "\x23" + endpoint.substr(0, 4) + "\xFC\x9F\x5E" + std::string(2, '\0');
    gchar* b = g_base64_encode(reinterpret_cast<const guchar*>(raw.data()), raw.size());
    std::string s = b;
    g_free(b);
    for (char& c : s) c = c == '+' ? '-' : c == '/' ? '_' : c;
    while (!s.empty() && s.back() == '=') s.pop_back();
    return s;
}

std::string endpointInfo() {
    std::string name = me().device;
    if (name.size() > 60) {   // (not inside a character)
        size_t n = 60;
        while (n > 0 && (uint8_t(name[n]) & 0xC0) == 0x80) n--;
        name.resize(n);
    }
    return std::string(1, char(3 << 1)) + randomBytes(16) + char(name.size()) + name;   // a laptop / computer
}

// ================================================================ what comes in
namespace {
class PhoneIncoming : public Incoming {
public:
    std::unique_ptr<Conn> c;
    std::shared_ptr<Transfer> t = std::make_shared<Transfer>();
    struct File { int64_t id; std::string rel; uint64_t size; int out = -1; uint64_t got = 0; };
    std::vector<File> files;
    int64_t linkId = 0;
    std::string linkBuf;
    std::map<int64_t, std::string> bytes;   // BYTES payloads coming in
    std::mutex m;
    std::atomic<int> answer{0};   // 1 yes, 2 no
    std::string dir;
    std::atomic<bool> gone_{false};
    std::thread th;

    ~PhoneIncoming() override {
        if (!answer) answer = 2;
        t->cancel = true;
        if (th.joinable()) th.join();
    }
    bool gone() override { return gone_; }
    void decline() override {
        int no = 0;
        answer.compare_exchange_strong(no, 2);
    }
    std::shared_ptr<Transfer> accept(const std::string& d, int wake) override {
        {
            std::lock_guard<std::mutex> g(m);
            dir = d;
            t->wake = wake;
        }
        int no = 0;
        if (!answer.compare_exchange_strong(no, 1)) return nullptr;
        t->state = State::Moving;
        return t;
    }

    void poke() {
        int w = wake_;
        if (w >= 0) (void)!write(w, "x", 1);
    }

    // after the introduction: answers keep-alives and waits for the answer, then takes the files in
    void run() {
        auto fail = [&](State st, const std::string& why) {
            undo();
            std::lock_guard<std::mutex> g(t->m);
            t->error = why;
            t->state = st;
            t->poke();
        };
        // waiting for the answer
        while (!answer) {
            std::string f;
            int r = waitIn(c->fd, 500, nullptr);
            if (answer) break;
            if (r < 0) { gone_ = true; poke(); return; }
            if (r == 0) {
                if (monoNow() - c->lastSent > 10) c->keepAlive(false);
                continue;
            }
            if (!c->read(f, 5000) || !handle(f, false)) {
                gone_ = true;
                poke();
                return;
            }
        }
        if (answer == 2) {
            c->sendSharing(sharing(kResponse, 3, PbW().u(1, kReject)));
            c->disconnect();
            return;
        }
        // yes: the files are made now (each a new name in Downloads), then filled in as they come
        if (!open()) {
            c->sendSharing(sharing(kResponse, 3, PbW().u(1, kReject)));
            c->disconnect();
            return fail(State::Failed, tr("The files couldn't be saved in Downloads."));
        }
        if (!c->sendSharing(sharing(kResponse, 3, PbW().u(1, kAccept))))
            return fail(State::Failed, tr("The other computer stopped the transfer."));
        while (!finished()) {
            if (t->cancel) {
                c->sendSharing(sharing(kCancel));
                c->disconnect();
                return fail(State::Cancelled, tr("Cancelled"));
            }
            int r = waitIn(c->fd, 500, &t->cancel);
            if (r == 0) {
                if (monoNow() - c->lastSent > 10) c->keepAlive(false);
                continue;
            }
            std::string f;
            if (r < 0 || !c->read(f, 5000))
                return fail(t->cancel ? State::Cancelled : State::Failed,
                            tr("The other computer stopped the transfer."));
            if (!handle(f, true)) {
                std::lock_guard<std::mutex> g(t->m);
                if (t->error.empty()) t->error = tr("The other computer stopped the transfer.");
                std::string why = t->error;
                t->error.clear();
                return fail(why == tr("Cancelled") ? State::Cancelled : State::Failed, why);
            }
        }
        for (auto& fl : files)
            if (fl.out >= 0 && close(fl.out) != 0) {
                fl.out = -1;
                return fail(State::Failed, tr("The files couldn't be saved in Downloads."));
            }
            else fl.out = -1;
        c->disconnect();
        if (linkId) {
            std::lock_guard<std::mutex> g(t->m);
            t->link = linkBuf;
        }
        t->state = State::Done;
        t->poke();
    }

    bool finished() const { return doneFiles == files.size() && (!linkId || linkDone); }
    size_t doneFiles = 0;
    bool linkDone = false;

    std::map<std::string, std::string> tops;   // a top-level name -> the one here
    std::string local(const std::string& rel) {
        size_t s = rel.find('/');
        std::string top = rel.substr(0, s);
        auto it = tops.find(top);
        if (it == tops.end()) {
            it = tops.emplace(top, freeName(dir, top)).first;
            std::lock_guard<std::mutex> g(t->m);
            t->saved.push_back(dir + "/" + it->second);
        }
        return dir + "/" + it->second + (s == std::string::npos ? "" : rel.substr(s));
    }
    bool open() {
        std::lock_guard<std::mutex> g(m);
        for (auto& f : files) {
            std::string path = local(f.rel);
            std::error_code ec;
            fs::create_directories(fs::path(path).parent_path(), ec);
            f.out = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (f.out < 0) return false;
        }
        return true;
    }
    void undo() {
        for (auto& f : files)
            if (f.out >= 0) { close(f.out); f.out = -1; }
        std::error_code ec;
        std::lock_guard<std::mutex> g(t->m);
        for (auto& p : t->saved) fs::remove_all(p, ec);
        t->saved.clear();
    }

    // one decrypted OfflineFrame; false: the end (gone, cancelled, wrong)
    bool handle(const std::string& raw, bool taking) {
        PbR fr(raw);
        PbR v1 = fr.m(2);
        switch (int(v1.u(1))) {
        case kKeepAlive:
            if (!v1.m(6).u(1)) c->keepAlive(true);
            return true;
        case kDisconnection:
            return false;
        case kPayloadTransfer: {
            PbR pt = v1.m(4);
            if (pt.u(1) != 1) return true;   // (not data)
            PbR h = pt.m(2), ch = pt.m(3);
            int64_t id = h.i(1);
            bool last = ch.u(1) & 1;
            std::string body = ch.s(3);
            if (h.u(2) == kBytes) {
                if (id == linkId && taking) {
                    linkBuf += body;
                    if (linkBuf.size() > (1u << 20)) return false;
                    if (last) linkDone = true;
                    return true;
                }
                std::string& b = bytes[id];
                b += body;
                if (b.size() > (1u << 20)) return false;
                if (!last) return true;
                std::string f = std::move(b);
                bytes.erase(id);
                return sharingFrame(f);
            }
            if (h.u(2) == kFile && taking) {
                for (auto& fl : files)
                    if (fl.id == id) {
                        if (uint64_t(ch.i(2)) != fl.got || fl.got + body.size() > fl.size) {
                            std::lock_guard<std::mutex> g(t->m);
                            t->error = tr("The other computer stopped the transfer.");
                            return false;
                        }
                        if (!body.empty() && !writeFile(fl.out, body.data(), body.size())) {
                            std::lock_guard<std::mutex> g(t->m);
                            t->error = tr("The files couldn't be saved in Downloads.");
                            return false;
                        }
                        fl.got += body.size();
                        t->done += body.size();
                        if (last) doneFiles++;
                        if (monoNow() - lastPoke > 0.1 || last) { lastPoke = monoNow(); t->poke(); }
                        return true;
                    }
            }
            return true;
        }
        default:
            return true;   // (bandwidth upgrades and the like: this stays on the one connection)
        }
    }
    double lastPoke = 0;

    // a sharing frame after the introduction
    bool sharingFrame(const std::string& raw) {
        PbR v1 = PbR(raw).m(2);
        switch (int(v1.u(1))) {
        case kPairedKeyEncryption: return c->sendSharing(sharing(kPairedKeyResult, 5, PbW().u(1, 3)));
        case kCancel: {
            std::lock_guard<std::mutex> g(t->m);
            t->error = tr("Cancelled");
            return false;
        }
        default: return true;
        }
    }
};
} // namespace

std::unique_ptr<Incoming> incoming(int fd) {
    auto in = std::make_unique<PhoneIncoming>();
    in->c = std::make_unique<Conn>();
    Conn& c = *in->c;
    c.fd = fd;
    c.server = true;
    std::string raw;
    // ConnectionRequest: who
    if (!c.readPlain(raw, 5000)) return nullptr;
    PbR cr = PbR(raw).m(2);
    if (cr.u(1) != kConnectionRequest) return nullptr;
    PbR req = cr.m(2);
    Info info = parseInfo(req.s(6));
    std::string endpoint = req.s(1);
    in->offer.fromName = !info.name.empty() ? info.name : cleanName(req.s(2));
    if (in->offer.fromName.empty()) in->offer.fromName = kindText(info.type);
    in->offer.fromDevice = kindText(info.type);
    in->offer.fromId = "p:" + endpoint;
    // UKEY2
    std::string clientInit;
    if (!c.readPlain(clientInit, 5000)) return nullptr;
    PbR ci(clientInit);
    if (ci.u(1) != 2) return nullptr;
    PbR init = ci.m(2);
    std::string commitment;
    for (auto& cc : init.all(3))
        if (cc.u(1) == 100) commitment = cc.s(2);   // P256_SHA512
    if (init.u(1) != 1 || init.s(2).size() != 32 || commitment.empty() || init.s(4) != kNextProtocol) return nullptr;
    Key key;
    if (!key.k) return nullptr;
    std::string serverInit = PbW().u(1, 3)
        .m(2, PbW().u(1, 1).s(2, randomBytes(32)).u(3, 100).s(4, key.genericPublic())).b;
    if (!c.sendPlain(serverInit)) return nullptr;
    std::string finish;
    if (!c.readPlain(finish, 5000)) return nullptr;
    std::string hash = digest(EVP_sha512(), finish);
    if (hash.size() != commitment.size() || CRYPTO_memcmp(hash.data(), commitment.data(), hash.size()) != 0)
        return nullptr;
    PbR cf(finish);
    if (cf.u(1) != 4 || !c.derive(key.agree(cf.m(2).s(1)), clientInit, serverInit)) return nullptr;
    // ConnectionResponse both ways, then everything encrypted
    if (!c.readPlain(raw, 5000) || PbR(raw).m(2).u(1) != kConnectionResponse) return nullptr;
    if (!c.sendPlain(c.connectionResponse())) return nullptr;
    c.secure = true;
    if (!c.sendSharing(sharing(kPairedKeyEncryption, 4, PbW().s(1, randomBytes(72)).s(2, randomBytes(6)))))
        return nullptr;
    in->offer.code = c.code;
    // up to the introduction
    for (;;) {
        std::string f;
        if (!c.read(f, 10000)) return nullptr;
        PbR v1 = PbR(f).m(2);
        if (v1.u(1) == kKeepAlive) {
            if (!v1.m(6).u(1)) c.keepAlive(true);
            continue;
        }
        if (v1.u(1) == kDisconnection) return nullptr;
        if (v1.u(1) != kPayloadTransfer) continue;
        PbR pt = v1.m(4);
        if (pt.u(1) != 1 || pt.m(2).u(2) != kBytes) continue;
        std::string& b = in->bytes[pt.m(2).i(1)];
        b += pt.m(3).s(3);
        if (b.size() > (1u << 20)) return nullptr;
        if (!(pt.m(3).u(1) & 1)) continue;
        std::string sf = b;
        in->bytes.erase(pt.m(2).i(1));
        PbR s1 = PbR(sf).m(2);
        int type = int(s1.u(1));
        if (type == kPairedKeyEncryption) {
            if (!c.sendSharing(sharing(kPairedKeyResult, 5, PbW().u(1, 3)))) return nullptr;
            continue;
        }
        if (type == kCancel) return nullptr;
        if (type != kIntroduction) continue;
        PbR intro = s1.m(2);
        std::set<std::string> dirs;
        for (auto& fm : intro.all(1)) {
            PhoneIncoming::File fl;
            fl.id = fm.i(3);
            fl.size = uint64_t(fm.i(4));
            std::string name = safePart(fm.s(1)), parent = fm.s(7);
            while (!parent.empty() && parent.back() == '/') parent.pop_back();
            fl.rel = !parent.empty() && safeRel(parent + "/" + name) ? parent + "/" + name : name;
            for (size_t p = fl.rel.find('/'); p != std::string::npos; p = fl.rel.find('/', p + 1))
                if (dirs.insert(fl.rel.substr(0, p)).second)
                    in->offer.items.push_back({fl.rel.substr(0, p), "", 0, true});
            in->offer.items.push_back({fl.rel, "", fl.size, false});
            in->offer.total += fl.size;
            in->files.push_back(fl);
        }
        // texts: a link is opened once it has come; other text is saved as a file
        for (auto& tm : intro.all(2)) {
            int ttype = int(tm.u(3));
            if (ttype == 2 && in->offer.link.empty() && in->files.empty()) {
                in->linkId = tm.i(4);
                in->offer.link = cleanName(tm.s(2));
                if (in->offer.link.empty()) in->offer.link = "…";
            }
        }
        if (in->files.empty() && in->offer.link.empty()) {   // nothing this takes (Wi-Fi networks, plain text)
            c.sendSharing(sharing(kResponse, 3, PbW().u(1, kUnsupported)));
            c.disconnect();
            return nullptr;
        }
        if (!in->files.empty()) in->linkId = 0, in->offer.link.clear();
        in->t->items = in->offer.items;
        in->t->total = in->offer.total;
        in->t->code = c.code;
        in->t->state = State::Waiting;
        break;
    }
    in->th = std::thread([p = in.get()] { p->run(); });
    return in;
}

// ================================================================ sending
std::shared_ptr<Transfer> send(const Peer& peer, std::vector<Item> items, int wake) {
    auto t = std::make_shared<Transfer>();
    t->items = std::move(items);
    t->total = totalSize(t->items);
    t->wake = wake;
    std::thread([t, peer] {
        auto end = [&](State st, const std::string& why = "") {
            std::lock_guard<std::mutex> g(t->m);
            t->error = why;
            t->state = t->cancel ? State::Cancelled : st;
            t->poke();
        };
        Conn c;
        c.cancel = &t->cancel;
        c.fd = connectTo(peer, t->cancel);
        if (c.fd < 0) return end(State::Failed, tr("The other computer can't be reached."));
        std::string me4 = endpointId(me().id);
        PbW req;
        req.s(1, me4).s(2, me().device).s(6, endpointInfo()).u(5, 5);   // mediums: WIFI_LAN
        if (!c.sendPlain(offline(kConnectionRequest, 2, req)))
            return end(State::Failed, tr("The other computer can't be reached."));
        // UKEY2: the commitment is to ClientFinished as it will be sent
        Key key;
        if (!key.k) return end(State::Failed, "");
        std::string finish = PbW().u(1, 4).m(2, PbW().s(1, key.genericPublic())).b;
        PbW commit;
        commit.u(1, 100).s(2, digest(EVP_sha512(), finish));
        std::string clientInit = PbW().u(1, 2)
            .m(2, PbW().u(1, 1).s(2, randomBytes(32)).m(3, commit).s(4, kNextProtocol)).b;
        std::string serverInit;
        if (!c.sendPlain(clientInit) || !c.readPlain(serverInit, 10000))
            return end(State::Failed, tr("The other computer stopped the transfer."));
        PbR si(serverInit);
        if (si.u(1) != 3) return end(State::Failed, tr("The other computer stopped the transfer."));
        PbR sinit = si.m(2);
        if (sinit.u(3) != 100 || !c.derive(key.agree(sinit.s(4)), clientInit, serverInit))
            return end(State::Failed, tr("The other computer stopped the transfer."));
        {
            std::lock_guard<std::mutex> g(t->m);
            t->code = c.code;
        }
        t->state = State::Waiting;
        t->poke();
        std::string raw;
        if (!c.sendPlain(finish) || !c.sendPlain(c.connectionResponse()) || !c.readPlain(raw, 10000))
            return end(State::Failed, tr("The other computer stopped the transfer."));
        PbR resp = PbR(raw).m(2);
        if (resp.u(1) != kConnectionResponse || resp.m(3).u(3, 1) != 1) return end(State::Declined);
        c.secure = true;
        if (!c.sendSharing(sharing(kPairedKeyEncryption, 4, PbW().s(1, randomBytes(72)).s(2, randomBytes(6)))))
            return end(State::Failed, tr("The other computer stopped the transfer."));

        // what is sent: the files (a folder's with the folder as their parent)
        struct Out { int64_t id; const Item* item; };
        std::vector<Out> outs;
        PbW intro;
        for (auto& i : t->items) {
            if (i.dir) continue;
            Out o{Conn::randomId(), &i};
            size_t slash = i.rel.rfind('/');
            std::string name = slash == std::string::npos ? i.rel : i.rel.substr(slash + 1);
            std::string mime = mimeOf(name);
            PbW fm;
            fm.s(1, name).u(2, uint64_t(fileType(mime))).i(3, o.id).i(4, int64_t(i.size)).s(5, mime)
                .i(6, Conn::randomId());
            if (slash != std::string::npos) fm.s(7, i.rel.substr(0, slash));
            intro.m(1, fm);
            outs.push_back(o);
        }
        intro.u(8, 1);   // (use: sharing)
        bool introduced = false, accepted = false;
        std::map<int64_t, std::string> bytes;
        auto stop = [&] {
            c.sendSharing(sharing(kCancel));
            c.disconnect();
            end(State::Cancelled);
        };
        // until the answer (no limit: someone is being asked)
        while (!accepted) {
            int r = waitIn(c.fd, 500, &t->cancel);
            if (t->cancel) return stop();
            if (r == 0) {
                if (monoNow() - c.lastSent > 10) c.keepAlive(false);
                continue;
            }
            std::string f;
            if (r < 0 || !c.read(f, 5000)) return end(State::Failed, tr("The other computer stopped the transfer."));
            PbR v1 = PbR(f).m(2);
            int ft = int(v1.u(1));
            if (ft == kKeepAlive) {
                if (!v1.m(6).u(1)) c.keepAlive(true);
                continue;
            }
            if (ft == kDisconnection)
                return end(introduced ? State::Declined : State::Failed,
                           tr("The other computer stopped the transfer."));
            if (ft != kPayloadTransfer) continue;
            PbR pt = v1.m(4);
            if (pt.u(1) != 1 || pt.m(2).u(2) != kBytes) continue;
            std::string& b = bytes[pt.m(2).i(1)];
            b += pt.m(3).s(3);
            if (!(pt.m(3).u(1) & 1)) continue;
            std::string sf = std::move(b);
            bytes.erase(pt.m(2).i(1));
            PbR s1 = PbR(sf).m(2);
            switch (int(s1.u(1))) {
            case kPairedKeyEncryption:
                if (!c.sendSharing(sharing(kPairedKeyResult, 5, PbW().u(1, 3)))) return end(State::Failed, "");
                break;
            case kPairedKeyResult:
                if (!introduced) {
                    if (!c.sendSharing(sharing(kIntroduction, 2, intro))) return end(State::Failed, "");
                    introduced = true;
                }
                break;
            case kResponse:
                if (s1.m(3).u(1) != kAccept) {
                    c.disconnect();
                    return end(State::Declined);
                }
                accepted = true;
                break;
            case kCancel: return end(State::Declined);
            default: break;
            }
        }

        // the files, a chunk at a time; what the other side says in between (keep-alives, a cancel) answered
        t->state = State::Moving;
        t->poke();
        std::vector<char> buf(kChunk);
        double lastPoke = 0;
        auto between = [&]() -> bool {   // false: it ended
            while (waitIn(c.fd, 0, nullptr) == 1) {
                std::string f;
                if (!c.read(f, 5000)) return false;
                PbR v1 = PbR(f).m(2);
                if (v1.u(1) == kKeepAlive && !v1.m(6).u(1)) c.keepAlive(true);
                if (v1.u(1) == kDisconnection) return false;
                if (v1.u(1) == kPayloadTransfer && v1.m(4).m(2).u(2) == kBytes) {
                    PbR pt = v1.m(4);
                    std::string& b = bytes[pt.m(2).i(1)];
                    b += pt.m(3).s(3);
                    if (pt.m(3).u(1) & 1) {
                        std::string sf = std::move(b);
                        bytes.erase(pt.m(2).i(1));
                        if (PbR(sf).m(2).u(1) == kCancel) return false;
                    }
                }
            }
            return true;
        };
        for (auto& o : outs) {
            int in = ::open(o.item->path.c_str(), O_RDONLY | O_CLOEXEC);
            if (in < 0) {
                c.sendSharing(sharing(kCancel));
                c.disconnect();
                return end(State::Failed, tr("A file couldn't be read."));
            }
            size_t slash = o.item->rel.rfind('/');
            std::string name = slash == std::string::npos ? o.item->rel : o.item->rel.substr(slash + 1);
            uint64_t off = 0;
            auto chunk = [&](uint64_t at, int flags, const std::string& body) {
                PbW header;
                header.i(1, o.id).u(2, kFile).i(3, int64_t(o.item->size)).u(4, 0).s(5, name);
                PbW ch;
                ch.u(1, uint64_t(flags)).i(2, int64_t(at)).s(3, body);
                return c.send(offline(kPayloadTransfer, 4, PbW().u(1, 1).m(2, header).m(3, ch)));
            };
            while (off < o.item->size) {
                if (t->cancel) { close(in); return stop(); }
                ssize_t n = ::read(in, buf.data(), size_t(std::min<uint64_t>(kChunk, o.item->size - off)));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) {
                    close(in);
                    c.sendSharing(sharing(kCancel));
                    c.disconnect();
                    return end(State::Failed, tr("A file couldn't be read."));
                }
                if (!chunk(off, 0, std::string(buf.data(), size_t(n))) || !between()) {
                    close(in);
                    return end(State::Failed, tr("The other computer stopped the transfer."));
                }
                off += uint64_t(n);
                t->done += uint64_t(n);
                if (monoNow() - lastPoke > 0.1) { lastPoke = monoNow(); t->poke(); }
            }
            close(in);
            if (!chunk(off, 1, "")) return end(State::Failed, tr("The other computer stopped the transfer."));
        }
        // the receiver says when it has everything (it disconnects); a few seconds for that
        for (double t0 = monoNow(); monoNow() - t0 < 15;) {
            int r = waitIn(c.fd, 500, nullptr);
            if (r < 0) break;
            if (r == 0) continue;
            std::string f;
            if (!c.read(f, 2000)) break;
            PbR v1 = PbR(f).m(2);
            if (v1.u(1) == kDisconnection) break;
            if (v1.u(1) == kKeepAlive && !v1.m(6).u(1)) c.keepAlive(true);
        }
        c.disconnect();
        end(State::Done);
    }).detach();
    return t;
}

} // namespace sphere::nearby::phone
