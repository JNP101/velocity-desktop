#pragma once
// Nearby with phones and other computers: the share protocol most phones and PCs speak, so they need no
// app of ours. Found over mDNS (Avahi, through D-Bus) and sent over TCP, encrypted:
//
//   finding     the receiver publishes _FC9F5ED42C8A._tcp, its instance name 10 bytes (0x23, a 4-character
//               endpoint id, FC 9F 5E, 00 00) and a TXT "n": its endpoint info (a byte of device type,
//               16 random bytes, the name's length and the name), both base64url. Phones publish only
//               after a Bluetooth LE broadcast (service FE2C) wakes them: the Nearby window sends one.
//   frames      a 4-byte big-endian length, then a protobuf message.
//   handshake   ConnectionRequest; UKEY2 (P-256 ECDH, SHA-512 commitment) -> both sides derive AES-256-CBC
//               and HMAC-SHA256 keys and a 4-digit code (shown on both screens); ConnectionResponse both
//               ways. After that every frame is a SecureMessage (HMAC over the encrypted DeviceToDevice
//               message, a sequence number each way).
//   sharing     PairedKeyEncryption and PairedKeyResult (no certificates: "unable"), the Introduction (files,
//               texts), the receiver's Accept or Reject, then the files as payload chunks.
// Every offer is asked about before anything is written, as with Nearby's own protocol (nearby.h).
#include "sphere/nearby.h"

#include <memory>
#include <string>
#include <vector>

namespace sphere::nearby::phone {

constexpr int kPort = 47013;   // TCP: the protocol's (another, published, when something else has it)
constexpr const char* kType = "_FC9F5ED42C8A._tcp";

// 4 characters (A-Z, 0-9) standing for a Nearby id: this computer's, as phones see it
std::string endpointId(const std::string& nearbyId);
// mDNS: the instance name, and the TXT record's "n"
std::string instanceName(const std::string& endpoint);
std::string endpointInfo();   // (raw bytes: me()'s computer name and kind)

// the service: publishes this computer while it is visible (nothing without Avahi)
class Publisher {
public:
    ~Publisher();
    void set(bool on, int port);   // (again every few seconds: Avahi may have restarted)

private:
    void* bus_ = nullptr;   // GDBusConnection
    std::string group_;
    bool on_ = false;
};

// the Nearby window: phones and computers found (and phones woken with a Bluetooth LE broadcast), on a
// thread of its own; `wake` gets a byte when take() has something
class Finder {
public:
    explicit Finder(int wake);
    ~Finder();
    struct Event { bool gone; Peer peer; };   // peer.id is "p:" + its instance name
    std::vector<Event> take();
    bool bluetooth() const;   // a broadcast is on

    struct Impl;
private:
    std::unique_ptr<Impl> d_;
};

// what --incoming --phone reads on fd 3 (the handshake and the introduction: a few seconds); null: not one
std::unique_ptr<Incoming> incoming(int fd);
// sends `items` (their files: folders' files with their folder as parent) to a phone peer (a thread)
std::shared_ptr<Transfer> send(const Peer& peer, std::vector<Item> items, int wake);

} // namespace sphere::nearby::phone
