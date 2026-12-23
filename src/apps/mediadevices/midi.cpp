// velocity-mediadevices: the MIDI tab. The ALSA sequencer's clients (a MIDI interface or keyboard is a
// kernel client of its sound card; Midi Through and the programs that make ports are the others), each
// with its ports and who they are connected to, the card's raw MIDI devices, and a monitor of what the
// selected device plays.
#include "devices.h"
#include "hw.h"

#include "sphere/i18n.h"

#include <alsa/asoundlib.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <cstring>
#include <map>
#include <set>

namespace mdev {

using namespace hw;

void cardIdentity(int card, std::string& brand, std::string& model, int& section, std::string& line);

namespace {

int gMonitorClient = -1;   // ours: not in the list

snd_seq_t* scanner() {
    static snd_seq_t* seq = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK) < 0) seq = nullptr;
        else snd_seq_set_client_name(seq, "Media Device Manager (scan)");
    }
    return seq;
}

struct Port {
    int client = 0, port = 0;
    std::string name;
    unsigned caps = 0, type = 0;
};
struct Client {
    int id = 0;
    std::string name;
    bool kernel = false;
    int card = -1, pid = -1, midiVersion = 0;
    std::vector<Port> ports;
};

std::vector<Client> clients() {
    std::vector<Client> v;
    snd_seq_t* seq = scanner();
    if (!seq) return v;
    snd_seq_client_info_t* ci;
    snd_seq_port_info_t* pi;
    snd_seq_client_info_alloca(&ci);
    snd_seq_port_info_alloca(&pi);
    snd_seq_client_info_set_client(ci, -1);
    int self = snd_seq_client_id(seq);
    while (snd_seq_query_next_client(seq, ci) >= 0) {
        Client c;
        c.id = snd_seq_client_info_get_client(ci);
        if (c.id == SND_SEQ_CLIENT_SYSTEM || c.id == self || c.id == gMonitorClient) continue;
        c.name = snd_seq_client_info_get_name(ci);
        c.kernel = snd_seq_client_info_get_type(ci) == SND_SEQ_KERNEL_CLIENT;
        c.card = snd_seq_client_info_get_card(ci);
        c.pid = snd_seq_client_info_get_pid(ci);
#if SND_LIB_VERSION >= 0x01020a
        c.midiVersion = snd_seq_client_info_get_midi_version(ci);
#endif
        snd_seq_port_info_set_client(pi, c.id);
        snd_seq_port_info_set_port(pi, -1);
        while (snd_seq_query_next_port(seq, pi) >= 0) {
            Port p;
            p.client = c.id;
            p.port = snd_seq_port_info_get_port(pi);
            p.name = snd_seq_port_info_get_name(pi);
            p.caps = snd_seq_port_info_get_capability(pi);
            p.type = snd_seq_port_info_get_type(pi);
            if (p.caps & SND_SEQ_PORT_CAP_NO_EXPORT) continue;
            c.ports.push_back(p);
        }
        v.push_back(c);
    }
    return v;
}

std::string clientName(int client) {
    snd_seq_t* seq = scanner();
    snd_seq_client_info_t* ci;
    snd_seq_client_info_alloca(&ci);
    if (seq && snd_seq_get_any_client_info(seq, client, ci) >= 0) return snd_seq_client_info_get_name(ci);
    return std::to_string(client);
}

// who reads from (READ) or writes to (WRITE) the port
struct Link {
    int client = 0, port = 0;
    std::string name;   // "PipeWire-System 144:0"
};
std::vector<Link> connections(const Port& p, snd_seq_query_subs_type_t type) {
    std::vector<Link> v;
    snd_seq_t* seq = scanner();
    if (!seq) return v;
    snd_seq_query_subscribe_t* qs;
    snd_seq_query_subscribe_alloca(&qs);
    snd_seq_addr_t root{(unsigned char)p.client, (unsigned char)p.port};
    snd_seq_query_subscribe_set_root(qs, &root);
    snd_seq_query_subscribe_set_type(qs, type);
    snd_seq_query_subscribe_set_index(qs, 0);
    while (snd_seq_query_port_subscribers(seq, qs) >= 0) {
        const snd_seq_addr_t* a = snd_seq_query_subscribe_get_addr(qs);
        if (a->client != gMonitorClient)
            v.push_back({a->client, a->port,
                         clientName(a->client) + " " + std::to_string(a->client) + ":" + std::to_string(a->port)});
        snd_seq_query_subscribe_set_index(qs, snd_seq_query_subscribe_get_index(qs) + 1);
    }
    return v;
}

const char* kVirtualClient = "Velocity Virtual MIDI";
std::string virtualList() { return configHome() + "/velocityos/virtual-midi"; }
std::vector<std::string> virtualPorts() {
    std::vector<std::string> v;
    for (auto& l : lines(readFile(virtualList())))
        if (!trim(l).empty()) v.push_back(trim(l));
    return v;
}

std::string portKinds(unsigned type) {
    std::vector<std::string> k;
    if (type & SND_SEQ_PORT_TYPE_HARDWARE) k.push_back(tr("hardware"));
    if (type & SND_SEQ_PORT_TYPE_SOFTWARE) k.push_back(tr("software"));
    if (type & (SND_SEQ_PORT_TYPE_SYNTHESIZER | SND_SEQ_PORT_TYPE_SYNTH)) k.push_back(tr("synthesizer"));
    if (type & SND_SEQ_PORT_TYPE_PORT) k.push_back(tr("connector"));
    if (type & SND_SEQ_PORT_TYPE_APPLICATION) k.push_back(tr("application"));
    if (type & (SND_SEQ_PORT_TYPE_MIDI_GM | SND_SEQ_PORT_TYPE_MIDI_GM2)) k.push_back("General MIDI");
    if (type & SND_SEQ_PORT_TYPE_MIDI_GS) k.push_back("GS");
    if (type & SND_SEQ_PORT_TYPE_MIDI_XG) k.push_back("XG");
#ifdef SND_SEQ_PORT_TYPE_MIDI_UMP
    if (type & SND_SEQ_PORT_TYPE_MIDI_UMP) k.push_back("MIDI 2.0 (UMP)");
#endif
    return join(k, ", ");
}

bool readable(const Port& p) {
    return (p.caps & SND_SEQ_PORT_CAP_READ) && (p.caps & SND_SEQ_PORT_CAP_SUBS_READ);
}
bool writable(const Port& p) {
    return (p.caps & SND_SEQ_PORT_CAP_WRITE) && (p.caps & SND_SEQ_PORT_CAP_SUBS_WRITE);
}

std::string keyOf(const Client& c) {
    if (c.kernel && c.card >= 0) {
        std::string id = readFile("/proc/asound/card" + std::to_string(c.card) + "/id");
        return "midi:card:" + (id.empty() ? std::to_string(c.card) : id);
    }
    return "seq:" + c.name;
}

} // namespace

std::vector<Device> midiScan() {
    std::vector<Device> out;
    std::map<std::string, size_t> at;
    std::set<int> cardsSeen;
    const std::vector<Client> all = clients();
    for (const auto& c : all) {
        std::string key = keyOf(c);
        auto it = at.find(key);
        Device* d;
        if (it == at.end()) {
            at[key] = out.size();
            out.push_back({});
            d = &out.back();
            d->key = key;
            d->card = c.kernel ? c.card : -1;
            if (d->card >= 0) {
                cardsSeen.insert(c.card);
                std::string brand, model, line;
                int section = SHardware;
                cardIdentity(c.card, brand, model, section, line);
                d->name = model.empty() ? c.name : model;
                d->vendor = brand;
                d->section = section;
                d->line = line;
                d->sym = "pianokeys";
            } else if (c.kernel) {
                d->name = c.name;
                d->vendor = "ALSA";
                d->section = SVirtual;
                d->sym = "cable.connector";
            } else if (c.name == kVirtualClient) {
                d->name = tr("Virtual MIDI Ports");
                d->vendor = "Velocity OS";
                d->section = SVirtual;
                d->sym = "cable.connector";
            } else {
                d->name = c.name;
                std::string comm = c.pid > 0 ? readFile("/proc/" + std::to_string(c.pid) + "/comm") : "";
                d->vendor = comm;
                d->section = SApps;
                d->sym = "music.note";
            }
        } else {
            d = &out[it->second];
        }
        for (const auto& p : c.ports)
            if (readable(p)) d->sources.push_back({p.client, p.port});
    }
    // MIDI the sequencer doesn't show (snd-seq-midi not loaded): the cards' raw MIDI devices
    for (const auto& c : cards()) {
        if (cardsSeen.count(c.index)) continue;
        bool rawmidi = false;
        for (const auto& f : listDir("/proc/asound/card" + std::to_string(c.index)))
            rawmidi = rawmidi || f.rfind("midi", 0) == 0;
        if (!rawmidi) continue;
        Device d;
        d.key = "midi:card:" + c.id;
        d.card = c.index;
        std::string brand, model, line;
        int section = SHardware;
        cardIdentity(c.index, brand, model, section, line);
        d.name = model.empty() ? c.shortName : model;
        d.vendor = brand;
        d.section = section;
        d.line = line;
        d.sym = "pianokeys";
        out.push_back(d);
    }
    // the sidebar's second line: how many ports each way
    for (auto& d : out) {
        int ins = 0, outs = 0;
        for (const auto& c : all)
            if (keyOf(c) == d.key)
                for (const auto& p : c.ports) {
                    if (readable(p)) ins++;
                    if ((p.caps & SND_SEQ_PORT_CAP_WRITE) && (p.caps & SND_SEQ_PORT_CAP_SUBS_WRITE)) outs++;
                }
        std::string ports = ins || outs ? trf("%1 in, %2 out", ins, outs) : "";
        d.line = join({d.line, ports}, " · ");
    }
    return out;
}

void midiDescribe(Device& d) {
    d.groups.clear();
    d.note.clear();
    std::vector<Client> mine;
    for (const auto& c : clients())
        if (keyOf(c) == d.key) mine.push_back(c);

    Group g{tr("Device"), "", {}};
    if (d.card >= 0) {
        std::string brand, model, line;
        int section = SHardware;
        cardIdentity(d.card, brand, model, section, line);
        if (!brand.empty()) g.rows.push_back({tr("Brand"), brand});
        if (!model.empty()) g.rows.push_back({tr("Model"), model});
        std::string sysDev = realPath("/sys/class/sound/card" + std::to_string(d.card) + "/device");
        Bus b = busOf(sysDev);
        if (std::string con = b.connection(); !con.empty()) g.rows.push_back({tr("Connection"), con});
        if (!b.id().empty()) g.rows.push_back({tr("Vendor / Product ID"), b.id()});
        if (!b.serial.empty()) g.rows.push_back({tr("Serial Number"), b.serial});
        if (!b.driver.empty()) g.rows.push_back({tr("Driver"), b.driver});
        std::string id = readFile("/proc/asound/card" + std::to_string(d.card) + "/id");
        g.rows.push_back({tr("ALSA Card"), std::to_string(d.card) + " · " + id});
        bool ump = false;
        for (const auto& f : listDir("/proc/asound/card" + std::to_string(d.card)))
            ump = ump || f.rfind("ump", 0) == 0;
        for (const auto& c : mine) ump = ump || c.midiVersion > 0;
        g.rows.push_back({"MIDI 2.0", ump ? tr("Yes (Universal MIDI Packets)") : tr("No (MIDI 1.0)")});
    }
    for (const auto& c : mine) {
        std::string kind = c.kernel ? tr("Kernel") : tr("Program");
        g.rows.push_back({tr("Sequencer Client"), std::to_string(c.id) + " · " + c.name + " · " + kind});
        if (c.pid > 0) {
            std::string comm = readFile("/proc/" + std::to_string(c.pid) + "/comm");
            g.rows.push_back({tr("Process"), join({comm, "PID " + std::to_string(c.pid)}, " · ")});
        }
    }
    if (!g.rows.empty()) d.groups.push_back(g);

    Group pg{tr("Ports"), "", {}};
    for (const auto& c : mine) {
        bool ours = !c.kernel && c.name == kVirtualClient;
        for (const auto& p : c.ports) {
            std::vector<std::string> dir;
            if (p.caps & SND_SEQ_PORT_CAP_READ) dir.push_back(tr("sends"));
            if (p.caps & SND_SEQ_PORT_CAP_WRITE) dir.push_back(tr("receives"));
            std::string addr = std::to_string(p.client) + ":" + std::to_string(p.port);
            Row r{p.name, join({addr, join(dir, " + "), portKinds(p.type)}, " · ")};
            if (readable(p) || writable(p)) r.acts.push_back({tr("Connect…"), "menu:connect:" + addr});
            if (writable(p)) r.acts.push_back({tr("Test"), "note:" + addr});
            if (ours) {
                r.acts.push_back({tr("Rename…"), "vmidi.rename:" + std::to_string(p.port) + ":", tr("Rename"), p.name});
                r.acts.push_back({tr("Remove"), "vmidi.remove:" + std::to_string(p.port), "", "", true});
            }
            pg.rows.push_back(r);
            // its connections, each with a way to undo it
            for (const auto& l : connections(p, SND_SEQ_QUERY_SUBS_READ))
                pg.rows.push_back({"", "→ " + l.name,
                                   {{tr("Disconnect"), "disconnect:" + addr + ":" + std::to_string(l.client) + ":" +
                                                           std::to_string(l.port)}}});
            for (const auto& l : connections(p, SND_SEQ_QUERY_SUBS_WRITE))
                pg.rows.push_back({"", "← " + l.name,
                                   {{tr("Disconnect"), "disconnect:" + std::to_string(l.client) + ":" +
                                                           std::to_string(l.port) + ":" + addr}}});
        }
        if (ours)
            pg.rows.push_back({"", tr("Apps connected to a virtual port hear what other apps send to it, like a "
                                      "cable between them. The ports are made again at each login."),
                               {{tr("New Port…"), "vmidi.new:", tr("New Virtual MIDI Port"), tr("Virtual Port")}}});
    }
    if (!pg.rows.empty()) d.groups.push_back(pg);

    if (d.card >= 0) {
        Group rg{tr("Raw MIDI"), "", {}};
        std::string dir = "/proc/asound/card" + std::to_string(d.card) + "/";
        for (const auto& f : listDir(dir)) {
            if (f.rfind("midi", 0) != 0) continue;
            auto ls = lines(readFile(dir + f));
            std::string name = ls.empty() ? f : trim(ls[0]);
            std::vector<std::string> streams;
            std::string cur;
            for (size_t i = 1; i < ls.size(); i++) {
                std::string l = trim(ls[i]);
                if (l.rfind("Output ", 0) == 0 || l.rfind("Input ", 0) == 0) cur = l;
                else if (l.rfind("Tx bytes", 0) == 0 || l.rfind("Rx bytes", 0) == 0)
                    streams.push_back(cur + ": " + trim(l.substr(l.find(':') + 1)) + " " + tr("bytes"));
            }
            std::string v = "hw:" + std::to_string(d.card) + "," + f.substr(4);
            if (!streams.empty()) v += "\n" + join(streams, "\n");
            rg.rows.push_back({name, v});
        }
        if (!rg.rows.empty()) d.groups.push_back(rg);
    }
    if (d.groups.empty()) d.note = tr("This device is no longer connected.");
    if (!scanner()) d.note = tr("The ALSA sequencer isn't available (the snd-seq module isn't loaded), so ports "
                                "and activity can't be shown.");
    d.described = true;
}

// ------------------------------------------------------------------------------------- the monitor

namespace {
double monoNow() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
std::string noteName(int n) {
    static const char* names[] = {"C", "C♯", "D", "D♯", "E", "F", "F♯", "G", "G♯", "A", "A♯", "B"};
    return std::string(names[n % 12]) + std::to_string(n / 12 - 1);
}
std::string ccName(int cc) {
    switch (cc) {
    case 0: return "Bank Select";
    case 1: return "Modulation";
    case 2: return "Breath";
    case 4: return "Foot";
    case 5: return "Portamento Time";
    case 7: return "Volume";
    case 8: return "Balance";
    case 10: return "Pan";
    case 11: return "Expression";
    case 32: return "Bank Select LSB";
    case 64: return "Sustain";
    case 65: return "Portamento";
    case 66: return "Sostenuto";
    case 67: return "Soft Pedal";
    case 71: return "Resonance";
    case 74: return "Cutoff";
    case 91: return "Reverb";
    case 93: return "Chorus";
    case 120: return "All Sound Off";
    case 121: return "Reset All Controllers";
    case 123: return "All Notes Off";
    default: return "";
    }
}
std::string describeEvent(const snd_seq_event_t* ev) {
    char b[160];
    auto ch = [&](int c) { return " · " + trf("ch %1", c + 1); };
    switch (ev->type) {
    case SND_SEQ_EVENT_NOTEON:
        if (ev->data.note.velocity == 0) {
            snprintf(b, sizeof b, "%s", noteName(ev->data.note.note).c_str());
            return tr("Note Off") + "  " + b + " (" + std::to_string(ev->data.note.note) + ")" +
                   ch(ev->data.note.channel);
        }
        return tr("Note On") + "  " + noteName(ev->data.note.note) + " (" + std::to_string(ev->data.note.note) +
               ") · " + trf("velocity %1", (int)ev->data.note.velocity) + ch(ev->data.note.channel);
    case SND_SEQ_EVENT_NOTEOFF:
        return tr("Note Off") + "  " + noteName(ev->data.note.note) + " (" + std::to_string(ev->data.note.note) +
               ")" + ch(ev->data.note.channel);
    case SND_SEQ_EVENT_KEYPRESS:
        return tr("Aftertouch") + "  " + noteName(ev->data.note.note) + " = " +
               std::to_string(ev->data.note.velocity) + ch(ev->data.note.channel);
    case SND_SEQ_EVENT_CONTROLLER: {
        std::string n = ccName((int)ev->data.control.param);
        return tr("Control Change") + "  " + std::to_string(ev->data.control.param) + (n.empty() ? "" : " " + n) +
               " = " + std::to_string(ev->data.control.value) + ch(ev->data.control.channel);
    }
    case SND_SEQ_EVENT_PGMCHANGE:
        return tr("Program Change") + "  " + std::to_string(ev->data.control.value + 1) + ch(ev->data.control.channel);
    case SND_SEQ_EVENT_CHANPRESS:
        return tr("Channel Pressure") + "  " + std::to_string(ev->data.control.value) + ch(ev->data.control.channel);
    case SND_SEQ_EVENT_PITCHBEND:
        return tr("Pitch Bend") + "  " + std::to_string(ev->data.control.value) + ch(ev->data.control.channel);
    case SND_SEQ_EVENT_CONTROL14:
    case SND_SEQ_EVENT_NONREGPARAM:
    case SND_SEQ_EVENT_REGPARAM: {
        const char* what = ev->type == SND_SEQ_EVENT_CONTROL14 ? "CC 14-bit" : ev->type == SND_SEQ_EVENT_NONREGPARAM
                         ? "NRPN" : "RPN";
        return std::string(what) + "  " + std::to_string(ev->data.control.param) + " = " +
               std::to_string(ev->data.control.value) + ch(ev->data.control.channel);
    }
    case SND_SEQ_EVENT_SYSEX: {
        const auto* p = (const unsigned char*)ev->data.ext.ptr;
        std::string hex;
        for (unsigned i = 0; i < ev->data.ext.len && i < 16; i++) {
            snprintf(b, sizeof b, "%02X ", p[i]);
            hex += b;
        }
        if (ev->data.ext.len > 16) hex += "…";
        return tr("SysEx") + "  " + trf("%1 bytes", (int)ev->data.ext.len) + "  " + trim(hex);
    }
    case SND_SEQ_EVENT_START: return tr("Start");
    case SND_SEQ_EVENT_STOP: return tr("Stop");
    case SND_SEQ_EVENT_CONTINUE: return tr("Continue");
    case SND_SEQ_EVENT_SONGPOS: return tr("Song Position") + "  " + std::to_string(ev->data.control.value);
    case SND_SEQ_EVENT_SONGSEL: return tr("Song Select") + "  " + std::to_string(ev->data.control.value);
    case SND_SEQ_EVENT_QFRAME: return "MIDI Time Code  " + std::to_string(ev->data.control.value);
    case SND_SEQ_EVENT_TUNE_REQUEST: return tr("Tune Request");
    case SND_SEQ_EVENT_RESET: return tr("System Reset");
    default: return "";
    }
}
} // namespace

MidiMonitor::~MidiMonitor() {
    if (seq_) snd_seq_close((snd_seq_t*)seq_);
}

bool MidiMonitor::open() {
    snd_seq_t* seq = nullptr;
    if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_INPUT, SND_SEQ_NONBLOCK) < 0) return false;
    snd_seq_set_client_name(seq, "Media Device Manager");
    port_ = snd_seq_create_simple_port(seq, "Monitor",
                                       SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE | SND_SEQ_PORT_CAP_NO_EXPORT,
                                       SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    if (port_ < 0) {
        snd_seq_close(seq);
        return false;
    }
    // clients and ports coming and going
    snd_seq_connect_from(seq, port_, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);
    pollfd pfd{};
    if (snd_seq_poll_descriptors(seq, &pfd, 1, POLLIN) != 1) {
        snd_seq_close(seq);
        return false;
    }
    seq_ = seq;
    fd_ = pfd.fd;
    me_ = snd_seq_client_id(seq);
    gMonitorClient = me_;
    t0_ = monoNow();
    return true;
}

void MidiMonitor::listen(const std::vector<std::pair<int, int>>& sources) {
    if (!seq_ || sources == listening_) return;
    auto* seq = (snd_seq_t*)seq_;
    for (auto [c, p] : listening_) snd_seq_disconnect_from(seq, port_, c, p);
    listening_ = sources;
    for (auto [c, p] : listening_) snd_seq_connect_from(seq, port_, c, p);
}

bool MidiMonitor::drain() {
    if (!seq_) return false;
    auto* seq = (snd_seq_t*)seq_;
    bool changed = false;
    std::map<std::pair<int, int>, std::string> names;
    snd_seq_port_info_t* pi;
    snd_seq_port_info_alloca(&pi);
    for (;;) {
        snd_seq_event_t* ev = nullptr;
        int r = snd_seq_event_input(seq, &ev);
        if (r == -ENOSPC) continue;   // overrun: some were lost, read on
        if (r < 0 || !ev) break;
        if (ev->source.client == SND_SEQ_CLIENT_SYSTEM) {
            switch (ev->type) {
            case SND_SEQ_EVENT_CLIENT_START:
            case SND_SEQ_EVENT_CLIENT_EXIT:
            case SND_SEQ_EVENT_CLIENT_CHANGE:
            case SND_SEQ_EVENT_PORT_START:
            case SND_SEQ_EVENT_PORT_EXIT:
            case SND_SEQ_EVENT_PORT_CHANGE:
                if (ev->data.addr.client != me_) changed = true;
                break;
            default: break;
            }
            continue;
        }
        if (ev->type == SND_SEQ_EVENT_SENSING || ev->type == SND_SEQ_EVENT_CLOCK) continue;   // too many to read
        std::string text = describeEvent(ev);
        if (text.empty()) continue;
        auto src = std::make_pair((int)ev->source.client, (int)ev->source.port);
        auto it = names.find(src);
        if (it == names.end()) {
            std::string n = std::to_string(src.first) + ":" + std::to_string(src.second);
            if (snd_seq_get_any_port_info(seq, src.first, src.second, pi) >= 0) n = snd_seq_port_info_get_name(pi);
            it = names.emplace(src, n).first;
        }
        events_.push_front({monoNow() - t0_, it->second, text});
        if (events_.size() > 200) events_.pop_back();
        count_++;
    }
    return changed;
}


// ------------------------------------------------------------------------------------- connections

namespace {

bool parseAddr(const std::string& s, size_t& pos, int& c, int& p) {
    char* e = nullptr;
    c = (int)strtol(s.c_str() + pos, &e, 10);
    if (!e || *e != ':') return false;
    p = (int)strtol(e + 1, &e, 10);
    pos = (size_t)(e - s.c_str());
    if (pos < s.size() && s[pos] == ':') pos++;
    return true;
}

std::string subscribe(int sc, int sp, int dc, int dp, bool on) {
    snd_seq_t* seq = scanner();
    if (!seq) return tr("The ALSA sequencer isn't available.");
    snd_seq_port_subscribe_t* sub;
    snd_seq_port_subscribe_alloca(&sub);
    snd_seq_addr_t s{(unsigned char)sc, (unsigned char)sp}, d{(unsigned char)dc, (unsigned char)dp};
    snd_seq_port_subscribe_set_sender(sub, &s);
    snd_seq_port_subscribe_set_dest(sub, &d);
    int r = on ? snd_seq_subscribe_port(seq, sub) : snd_seq_unsubscribe_port(seq, sub);
    if (r < 0 && !(on && r == -EBUSY)) return trf("The sequencer said no: %1", snd_strerror(r));
    return "ok";
}

// C, E, G, C' on the port, from a client of its own (a thread: it takes a second)
void testNotes(int c, int p) {
    std::thread([c, p] {
        snd_seq_t* seq = nullptr;
        if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_OUTPUT, 0) < 0) return;
        snd_seq_set_client_name(seq, "Media Device Manager (test)");
        int me = snd_seq_create_simple_port(seq, "Test", SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_NO_EXPORT,
                                            SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
        for (int note : {60, 64, 67, 72}) {
            for (bool on : {true, false}) {
                snd_seq_event_t ev;
                snd_seq_ev_clear(&ev);
                snd_seq_ev_set_source(&ev, me);
                snd_seq_ev_set_dest(&ev, c, p);
                snd_seq_ev_set_direct(&ev);
                if (on) snd_seq_ev_set_noteon(&ev, 0, note, 90);
                else snd_seq_ev_set_noteoff(&ev, 0, note, 0);
                snd_seq_event_output_direct(seq, &ev);
                std::this_thread::sleep_for(std::chrono::milliseconds(on ? 220 : 30));
            }
        }
        snd_seq_close(seq);
    }).detach();
}

int virtualClientId();

// the virtual ports' service: made when the first port is, gone with the last
std::string syncService(const std::vector<std::string>& ports) {
    std::string unit = configHome() + "/systemd/user/velocity-virtual-midi.service";
    int st = 0;
    if (ports.empty()) {
        runProgram({"systemctl", "--user", "disable", "--now", "velocity-virtual-midi.service"}, &st);
        unlink(unit.c_str());
        runProgram({"systemctl", "--user", "daemon-reload"});
        return "ok";
    }
    std::string self = realPath("/proc/self/exe");
    writeAtomic(unit, "# Velocity OS: the virtual MIDI ports of Media Device Manager (velocity-mediadevices)\n"
                      "[Unit]\nDescription=Velocity OS virtual MIDI ports\n\n"
                      "[Service]\nExecStart=" + self + " --virtual-midi\nRestart=on-failure\n\n"
                      "[Install]\nWantedBy=default.target\n");
    runProgram({"systemctl", "--user", "daemon-reload"});
    runProgram({"systemctl", "--user", "enable", "--now", "velocity-virtual-midi.service"}, &st);
    if (st != 0 && virtualClientId() < 0) {
        // no systemd user manager: run it ourselves (it lives until the session ends)
        pid_t pid = fork();
        if (pid == 0) {
            if (fork() != 0) _exit(0);
            setsid();
            execl(self.c_str(), self.c_str(), "--virtual-midi", (char*)nullptr);
            _exit(127);
        }
        if (pid > 0) waitpid(pid, nullptr, 0);
    }
    return "ok";
}

std::string portName(int client, int port) {
    snd_seq_t* seq = scanner();
    snd_seq_port_info_t* pi;
    snd_seq_port_info_alloca(&pi);
    if (seq && snd_seq_get_any_port_info(seq, client, port, pi) >= 0) return snd_seq_port_info_get_name(pi);
    return "";
}
int virtualClientId() {
    for (const auto& c : clients())
        if (!c.kernel && c.name == kVirtualClient) return c.id;
    return -1;
}

} // namespace

std::string midiRun(const std::string& action, std::string* select) {
    auto starts = [&](const char* p) { return action.rfind(p, 0) == 0; };
    if (starts("connect:") || starts("disconnect:")) {
        size_t pos = action.find(':') + 1;
        int sc, sp, dc, dp;
        if (!parseAddr(action, pos, sc, sp) || !parseAddr(action, pos, dc, dp)) return "ok";
        return subscribe(sc, sp, dc, dp, starts("connect:"));
    }
    if (starts("note:")) {
        size_t pos = 5;
        int c, p;
        if (parseAddr(action, pos, c, p)) testNotes(c, p);
        return "ok";
    }
    if (starts("vmidi.")) {
        auto ports = virtualPorts();
        if (starts("vmidi.new:")) {
            std::string name = trim(action.substr(10));
            for (char& ch : name)
                if (ch == '\n' || ch == '\r') ch = ' ';
            if (name.empty()) return tr("The name can't be empty.");
            if (std::find(ports.begin(), ports.end(), name) != ports.end())
                return trf("There is a port called “%1” already.", name);
            ports.push_back(name);
            if (select) *select = std::string("seq:") + kVirtualClient;
        } else {
            std::string r = action.substr(action.find(':') + 1);
            int port = atoi(r.c_str());
            int vc = virtualClientId();
            std::string old = vc >= 0 ? portName(vc, port) : "";
            auto it = std::find(ports.begin(), ports.end(), old);
            if (it == ports.end()) return tr("This port is no longer there.");
            if (starts("vmidi.rename:")) {
                std::string name = trim(r.substr(r.find(':') + 1));
                if (name.empty()) return tr("The name can't be empty.");
                if (std::find(ports.begin(), ports.end(), name) != ports.end() && name != old)
                    return trf("There is a port called “%1” already.", name);
                *it = name;
            } else {
                ports.erase(it);
            }
        }
        std::string text;
        for (auto& p : ports) text += p + "\n";
        if (ports.empty()) unlink(virtualList().c_str());
        else writeAtomic(virtualList(), text);
        return syncService(ports);
    }
    return "";
}

// "connect:<c>:<p>": where the port can send to, and what can send to it
std::vector<Act> midiMenu(const std::string& what) {
    std::vector<Act> items;
    if (what.rfind("connect:", 0) != 0) return items;
    size_t pos = 8;
    int c, p;
    if (!parseAddr(what, pos, c, p)) return items;
    const auto all = clients();
    const Port* me = nullptr;
    for (const auto& cl : all)
        for (const auto& x : cl.ports)
            if (x.client == c && x.port == p) me = &x;
    if (!me) return items;
    std::set<std::pair<int, int>> to, from;
    for (const auto& l : connections(*me, SND_SEQ_QUERY_SUBS_READ)) to.insert({l.client, l.port});
    for (const auto& l : connections(*me, SND_SEQ_QUERY_SUBS_WRITE)) from.insert({l.client, l.port});
    std::string addr = std::to_string(c) + ":" + std::to_string(p);
    for (int pass = 0; pass < 2; pass++)
        for (const auto& cl : all)
            for (const auto& x : cl.ports) {
                if (x.client == c) continue;
                std::string other = std::to_string(x.client) + ":" + std::to_string(x.port);
                std::string label = cl.name == x.name ? x.name : cl.name + ": " + x.name;
                if (pass == 0 && readable(*me) && writable(x) && !to.count({x.client, x.port}))
                    items.push_back({trf("Send to %1", label), "connect:" + addr + ":" + other});
                if (pass == 1 && writable(*me) && readable(x) && !from.count({x.client, x.port}))
                    items.push_back({trf("Receive from %1", label), "connect:" + other + ":" + addr});
            }
    return items;
}

std::vector<Act> midiAddMenu() {
    int n = (int)virtualPorts().size() + 1;
    return {{tr("New Virtual MIDI Port…"), "vmidi.new:", tr("New Virtual MIDI Port"),
             n > 1 ? trf("Virtual Port %1", n) : tr("Virtual Port")}};
}

// ------------------------------------------------------------------------------------- the service

int virtualMidiDaemon() {
    snd_seq_t* seq = nullptr;
    if (snd_seq_open(&seq, "default", SND_SEQ_OPEN_DUPLEX, 0) < 0) {
        fprintf(stderr, "[virtual-midi] no ALSA sequencer\n");
        return 1;
    }
    snd_seq_set_client_name(seq, kVirtualClient);
    int self = snd_seq_client_id(seq);
    std::map<std::string, int> ports;   // name -> port
    std::vector<std::string> had;       // the list as it was, in order
    auto sync = [&] {
        auto want = virtualPorts();
        // one name changed in its place: renamed (the port and its connections stay)
        if (want.size() == had.size()) {
            for (size_t i = 0; i < want.size(); i++)
                if (want[i] != had[i] && ports.count(had[i]) && !ports.count(want[i])) {
                    int p = ports[had[i]];
                    snd_seq_port_info_t* pi;
                    snd_seq_port_info_alloca(&pi);
                    if (snd_seq_get_port_info(seq, p, pi) >= 0) {
                        snd_seq_port_info_set_name(pi, want[i].c_str());
                        snd_seq_set_port_info(seq, p, pi);
                    }
                    ports.erase(had[i]);
                    ports[want[i]] = p;
                }
        }
        had = want;
        for (auto it = ports.begin(); it != ports.end();)
            if (std::find(want.begin(), want.end(), it->first) == want.end()) {
                snd_seq_delete_simple_port(seq, it->second);
                it = ports.erase(it);
            } else {
                ++it;
            }
        for (const auto& n : want)
            if (!ports.count(n)) {
                int p = snd_seq_create_simple_port(
                    seq, n.c_str(),
                    SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_READ |
                        SND_SEQ_PORT_CAP_SUBS_WRITE | SND_SEQ_PORT_CAP_DUPLEX,
                    SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_SOFTWARE | SND_SEQ_PORT_TYPE_PORT);
                if (p >= 0) ports[n] = p;
            }
        return !want.empty();
    };
    if (!sync()) return 0;
    // the list changes: its folder is watched (the file is replaced, not written in place)
    int in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    std::string dir = virtualList().substr(0, virtualList().rfind('/'));
    if (in >= 0) inotify_add_watch(in, dir.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE);
    int nfds = snd_seq_poll_descriptors_count(seq, POLLIN);
    std::vector<pollfd> fds((size_t)nfds + 1);
    snd_seq_poll_descriptors(seq, fds.data(), (unsigned)nfds, POLLIN);
    fds[(size_t)nfds] = {in, POLLIN, 0};
    for (;;) {
        if (poll(fds.data(), fds.size(), -1) < 0 && errno != EINTR) break;
        if (in >= 0 && (fds[(size_t)nfds].revents & POLLIN)) {
            char buf[4096];
            while (read(in, buf, sizeof buf) > 0) {}
            if (!sync()) break;   // no ports left: done
        }
        while (snd_seq_event_input_pending(seq, 1) > 0) {
            snd_seq_event_t* ev = nullptr;
            if (snd_seq_event_input(seq, &ev) < 0 || !ev) break;
            if (ev->source.client == self || ev->dest.client != self) continue;
            // what comes into a port goes out of the same port, to everyone connected to it
            snd_seq_ev_set_source(ev, ev->dest.port);
            snd_seq_ev_set_subs(ev);
            snd_seq_ev_set_direct(ev);
            snd_seq_event_output_direct(seq, ev);
        }
    }
    snd_seq_close(seq);
    return 0;
}

} // namespace mdev
