#pragma once
// Nearby: files sent straight to computers close by (the same local network), and taken in from them.
//
// Finding each other: UDP multicast on 239.255.77.11, port 47011, one line per packet:
//   VNEARBY1 here <id> <name> <device> <tcp port>    "I can take files" (every 2 s while visible, and
//                                                     at once when asked)
//   VNEARBY1 who  <id>                                "who is there?" (a Nearby window, every 2 s)
//   VNEARBY1 bye  <id>                                "I am no longer visible"
// (fields tab-separated, escaped as sphere/ipc.h's). A computer that isn't heard from for 7 s is gone.
//
// Sending: TCP to the port it announced (47012 unless that was taken). Lines as ipc.h's, then the files' bytes:
//   sender -> OFFER 1 <id> <name> <device> <count> <total bytes>
//             ITEM <relative path> <size> f|d          (count of them; a folder before what is in it)
//             END
//   receiver <- ACCEPT | DECLINE
//   sender -> every file's bytes, in order
//   receiver <- DONE | FAIL <why>
// Nothing is encrypted and nobody is signed in: it is meant for a network you trust, and every offer is
// asked about before anything is written (into Downloads).
//
// Phones and other computers that speak the common phone share protocol are found and sent to as well
// (nearbyphone.h: TCP 47013, mDNS, encrypted); Peer::phone says which a peer is.
#include "sphere/ipc.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sphere::nearby {

constexpr int kPort = 47011;      // UDP: finding each other
constexpr int kTcpPort = 47012;   // TCP: what is sent (another, announced, when something else has it)
constexpr const char* kGroup = "239.255.77.11";
constexpr double kPeerLife = 7.0;   // seconds without a "here"

// this computer, as others see it
struct Me {
    std::string id;       // kept in ~/.config/velocityos/nearby-id ($VELOCITY_NEARBY_ID for tests)
    std::string name;     // the person: their full name, else their login ($VELOCITY_NEARBY_NAME)
    std::string device;   // the computer: its pretty hostname, else its hostname
    std::string kind;     // "laptop" | "desktop"
};
const Me& me();
// visible to others (the "nearby.off" setting is not set)
bool visible();
void setVisible(bool on);

struct Peer {
    std::string id, name, device, kind, addr;   // kind: "laptop" | "desktop" | "phone" | "tablet"
    int port = 0;
    double seen = 0;      // monotonic seconds
    bool phone = false;   // the phone protocol (nearbyphone.h)
    std::string endpoint; // its endpoint id there (a Nearby computer's: phone::endpointId(id))
};
double monoNow();

// The multicast socket: one per process (the service, a Nearby window). Several on one computer all hear
// everything (SO_REUSEPORT), their own packets too.
class Beacon {
public:
    ~Beacon();
    bool open();
    int fd() const { return fd_; }
    void here(int tcpPort);   // announce me()
    void who();
    void bye();
    // what came in: a "here" (not mine), a "who", a "bye"
    struct Heard { enum Kind { Here, Who, Bye } kind; Peer peer; };
    std::vector<Heard> read();

private:
    int fd_ = -1;
    void send(const Msg& m);
};

// ---------------------------------------------------------------- what is sent
struct Item {
    std::string rel;       // as the receiver will name it, '/'-separated
    std::string path;      // here (the sender's side)
    uint64_t size = 0;
    bool dir = false;
};
// the files and folders (everything in them; links are left out) as items
std::vector<Item> collect(const std::vector<std::string>& paths);
uint64_t totalSize(const std::vector<Item>& items);
// "photo.jpg" | "3 items" (translated)
std::string describe(const std::vector<Item>& items);

enum class State { Connecting, Waiting, Moving, Done, Declined, Failed, Cancelled };

// One transfer, either way, run on a thread of its own; the window looks at it whenever `wake` (a pipe's
// write end, or -1) gets a byte.
struct Transfer {
    std::atomic<State> state{State::Connecting};
    std::string code;                  // the phone protocol: 4 digits both screens show (under `m`)
    std::string link;                  // the phone protocol: the link that came (under `m`)
    std::atomic<uint64_t> done{0};
    uint64_t total = 0;
    std::vector<Item> items;
    std::string error;                 // Failed: why (under `m`)
    std::vector<std::string> saved;    // the receiver's: what it made in Downloads (the top-level names)
    std::mutex m;
    int wake = -1;
    std::atomic<bool> cancel{false};
    float fraction() const {
        return total ? float(double(done.load()) / double(total)) : (state == State::Done ? 1.f : 0.f);
    }
    void poke();
};

// sends `items` to `peer` (a thread)
std::shared_ptr<Transfer> send(const Peer& peer, std::vector<Item> items, int wake);

// ---------------------------------------------------------------- what comes in
struct Offer {
    std::string fromId, fromName, fromDevice;
    std::vector<Item> items;   // rel, size, dir (path: empty)
    uint64_t total = 0;
    std::string code;          // the phone protocol: 4 digits both screens show
    std::string link;          // the phone protocol: a link (no items), opened once it has come
};
// reads the offer on a connection the service accepted (waits up to a few seconds); false: not one
bool readOffer(int fd, Offer& o);
void decline(int fd);   // and closes it
// takes the files into `dir` (a thread; closes fd when it ends)
std::shared_ptr<Transfer> accept(int fd, const Offer& o, const std::string& dir, int wake);
// where files are saved: the Downloads folder
std::string downloadsDir();

// an offer the window asks about, either protocol
class Incoming {
public:
    virtual ~Incoming() = default;
    Offer offer;
    virtual int fd() const { return -1; }   // readable: look at gone() again
    virtual bool gone() = 0;                 // the sender gave up before the answer
    virtual void decline() = 0;
    virtual std::shared_ptr<Transfer> accept(const std::string& dir, int wake) = 0;
    void setWake(int w) { wake_ = w; }
protected:
    std::atomic<int> wake_{-1};
};
// Nearby's own protocol on fd (readOffer: a few seconds); null: not an offer
std::unique_ptr<Incoming> incoming(int fd);

// ---------------------------------------------------------------- both protocols'
int connectTo(const Peer& p, const std::atomic<bool>& cancel);   // blocking once connected; -1
std::string freeName(const std::string& dir, const std::string& name);   // "name.ext" -> "name 2.ext"...
bool writeFile(int fd, const char* c, size_t n);
bool safeRel(const std::string& rel);   // below the folder it goes in: no "/x", "..", "." or empty parts
std::string cleanName(std::string s);   // one line, not too long

// the service (velocity-nearby --serve): announces this computer while it is visible and starts a window
// (velocity-nearby --incoming, the connection as fd 3) for every offer. Returns when another runs already.
int serve(const std::string& self);

} // namespace sphere::nearby
