// velocity-mediadevices: the Audio tab. Every ALSA card (/proc/asound/cards) as the hardware it is:
// its maker and model from the bus it hangs off (USB descriptors, pci.ids / usb.ids), the HDA codecs on
// it, each PCM (hw:C,D) with what it can do and what it is doing, and the card's mixer.
#include "devices.h"
#include "hw.h"
#include "pulse.h"
#include "vaudio.h"

#include "sphere/i18n.h"
#include "sphere/system.h"

#include <alsa/asoundlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <sstream>

namespace mdev {

namespace sys = sphere::sys;
using namespace hw;

namespace {

struct Codec {
    std::string name, vendorId, subsystemId, revision, rates, bits;
    bool hdmi = false;
};
std::vector<Codec> codecs(int card) {
    std::vector<Codec> v;
    std::string dir = "/proc/asound/card" + std::to_string(card) + "/";
    for (const auto& f : listDir(dir)) {
        if (f.rfind("codec#", 0) != 0) continue;
        Codec c;
        bool inDefault = false;
        for (const auto& l : lines(readFile(dir + f, 1 << 16))) {
            auto val = [&](const char* key) -> std::string {
                return l.rfind(key, 0) == 0 ? trim(l.substr(strlen(key))) : "";
            };
            if (auto s = val("Codec:"); !s.empty()) c.name = s;
            else if (auto s = val("Vendor Id:"); !s.empty()) c.vendorId = s;
            else if (auto s = val("Subsystem Id:"); !s.empty()) c.subsystemId = s;
            else if (auto s = val("Revision Id:"); !s.empty()) c.revision = s;
            else if (l.rfind("Default PCM:", 0) == 0) inDefault = true;
            else if (inDefault && l.rfind("    rates", 0) == 0) {
                size_t col = l.find(':');
                std::vector<std::string> khz;
                std::istringstream in(l.substr(col + 1));
                for (std::string r; in >> r;) khz.push_back(num(atof(r.c_str()) / 1000, 1));
                if (!khz.empty()) c.rates = join(khz, ", ") + " kHz";
            } else if (inDefault && l.rfind("    bits", 0) == 0) {
                size_t col = l.find(':');
                std::vector<std::string> b;
                std::istringstream in(l.substr(col + 1));
                for (std::string r; in >> r;) b.push_back(r);
                if (!b.empty()) c.bits = join(b, "/") + "-bit";
            } else if (!l.empty() && l[0] != ' ') {
                inDefault = false;
            }
            if (l.rfind("Node ", 0) == 0) break;   // the widgets: nothing more about the codec itself
        }
        if (c.name.empty()) continue;
        std::string low = c.name;
        for (auto& ch : low) ch = (char)tolower((unsigned char)ch);
        c.hdmi = low.find("hdmi") != std::string::npos || low.find("displayport") != std::string::npos;
        v.push_back(c);
    }
    return v;
}
// "Realtek ALC245", the codec's vendor ID's maker when the name doesn't start with it
std::string codecTitle(const Codec& c) {
    if (c.vendorId.size() >= 6) {
        std::string vendor = shortVendor(pciVendor(c.vendorId.substr(2, 4)));
        if (!vendor.empty() && c.name.rfind(vendor, 0) != 0 && c.name.find(' ') == std::string::npos)
            return vendor + " " + c.name;
    }
    return c.name;
}

struct Pcm {
    int device = 0;
    bool capture = false;
    std::string id, name;
};
std::vector<Pcm> pcms(int card) {
    std::vector<Pcm> v;
    std::string dir = "/proc/asound/card" + std::to_string(card) + "/";
    for (const auto& f : listDir(dir)) {
        if (f.rfind("pcm", 0) != 0 || f.size() < 5) continue;
        Pcm p;
        p.device = atoi(f.c_str() + 3);
        p.capture = f.back() == 'c';
        for (const auto& l : lines(readFile(dir + f + "/info"))) {
            if (l.rfind("id: ", 0) == 0) p.id = trim(l.substr(4));
            else if (l.rfind("name: ", 0) == 0) p.name = trim(l.substr(6));
        }
        v.push_back(p);
    }
    std::sort(v.begin(), v.end(), [](const Pcm& a, const Pcm& b) { return a.device < b.device; });
    return v;
}

std::string khz(unsigned r) { return num(r / 1000.0, 1); }

// what the PCMs can do, asked once per scan (opening them again every refresh would be noise)
struct Caps {
    std::string text;
    bool busy = false;
};
std::map<std::string, Caps> gCaps;

// What the PCM can do, asked of ALSA (it is opened for a moment, without playing anything). "" with
// `busy` when someone has it open.
std::string capabilities(int card, const Pcm& p, bool& busy) {
    busy = false;
    snd_pcm_t* h = nullptr;
    std::string dev = "hw:" + std::to_string(card) + "," + std::to_string(p.device);
    int err = snd_pcm_open(&h, dev.c_str(), p.capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK,
                           SND_PCM_NONBLOCK);
    if (err < 0) {
        busy = err == -EBUSY;
        return busy ? "" : trf("Can't be opened: %1", snd_strerror(err));
    }
    snd_pcm_hw_params_t* hp;
    snd_pcm_hw_params_alloca(&hp);
    std::vector<std::string> parts;
    if (snd_pcm_hw_params_any(h, hp) >= 0) {
        unsigned cmin = 0, cmax = 0;
        snd_pcm_hw_params_get_channels_min(hp, &cmin);
        snd_pcm_hw_params_get_channels_max(hp, &cmax);
        parts.push_back(cmin == cmax ? trn("%1 channel", "%1 channels", cmin)
                                     : trf("%1–%2 channels", cmin, cmax));
        static const unsigned std[] = {8000, 11025, 16000, 22050, 32000, 44100, 48000, 64000, 88200,
                                       96000, 176400, 192000, 352800, 384000, 705600, 768000};
        std::vector<std::string> rates;
        for (unsigned r : std)
            if (snd_pcm_hw_params_test_rate(h, hp, r, 0) == 0) rates.push_back(khz(r));
        if (rates.empty()) {
            unsigned rmin = 0, rmax = 0;
            snd_pcm_hw_params_get_rate_min(hp, &rmin, nullptr);
            snd_pcm_hw_params_get_rate_max(hp, &rmax, nullptr);
            if (rmax) parts.push_back(khz(rmin) + "–" + khz(rmax) + " kHz");
        } else {
            parts.push_back(join(rates, ", ") + " kHz");
        }
        snd_pcm_format_mask_t* fm;
        snd_pcm_format_mask_alloca(&fm);
        snd_pcm_hw_params_get_format_mask(hp, fm);
        std::vector<std::string> fmts;
        for (int f = 0; f <= (int)SND_PCM_FORMAT_LAST; f++)
            if (snd_pcm_format_mask_test(fm, (snd_pcm_format_t)f))
                if (const char* n = snd_pcm_format_name((snd_pcm_format_t)f)) fmts.push_back(n);
        if (!fmts.empty()) parts.push_back(join(fmts, ", "));
    }
    snd_pcm_close(h);
    return join(parts, "\n");
}

// what it is doing now: "Playing 48 kHz · 2 ch · S32_LE (pipewire)", "" when closed
std::string running(int card, const Pcm& p) {
    std::string sub = "/proc/asound/card" + std::to_string(card) + "/pcm" + std::to_string(p.device) +
                      (p.capture ? "c" : "p") + "/sub0/";
    std::string hwp = readFile(sub + "hw_params");
    if (hwp.empty() || hwp == "closed") return "";
    std::string fmt, ch, rate;
    for (const auto& l : lines(hwp)) {
        if (l.rfind("format: ", 0) == 0) fmt = trim(l.substr(8));
        else if (l.rfind("channels: ", 0) == 0) ch = trim(l.substr(10));
        else if (l.rfind("rate: ", 0) == 0) rate = khz((unsigned)atoi(l.c_str() + 6)) + " kHz";
    }
    std::string state, owner;
    for (const auto& l : lines(readFile(sub + "status"))) {
        if (l.rfind("state:", 0) == 0) state = trim(l.substr(6));
        else if (l.rfind("owner_pid", 0) == 0) {
            int pid = atoi(l.substr(l.find(':') + 1).c_str());
            if (pid > 0) owner = readFile("/proc/" + std::to_string(pid) + "/comm");
        }
    }
    std::string what = state == "RUNNING" ? (p.capture ? tr("Recording") : tr("Playing")) : tr("Open");
    std::string s = what + ": " + join({rate, ch.empty() ? "" : ch + " ch", fmt}, " · ");
    if (!owner.empty()) s += " (" + owner + ")";
    return s;
}

// the card's mixer, one line per control
std::vector<Row> mixer(int card) {
    std::vector<Row> rows;
    snd_mixer_t* m = nullptr;
    if (snd_mixer_open(&m, 0) < 0) return rows;
    std::string hwName = "hw:" + std::to_string(card);
    if (snd_mixer_attach(m, hwName.c_str()) < 0 || snd_mixer_selem_register(m, nullptr, nullptr) < 0 ||
        snd_mixer_load(m) < 0) {
        snd_mixer_close(m);
        return rows;
    }
    auto pct = [](long v, long mn, long mx) { return mx > mn ? (int)std::lround(100.0 * (v - mn) / (mx - mn)) : 0; };
    auto db = [](long cdb) {
        if (cdb <= -9999999) return std::string("−∞ dB");
        char b[32];
        snprintf(b, sizeof b, "%+.1f dB", cdb / 100.0);
        std::string s = b;
        if (s[0] == '-') s = "−" + s.substr(1);
        return s;
    };
    const auto ch = SND_MIXER_SCHN_FRONT_LEFT;
    for (snd_mixer_elem_t* e = snd_mixer_first_elem(m); e && rows.size() < 60; e = snd_mixer_elem_next(e)) {
        if (!snd_mixer_selem_is_active(e)) continue;
        std::string name = snd_mixer_selem_get_name(e);
        if (unsigned idx = snd_mixer_selem_get_index(e)) name += " " + std::to_string(idx);
        std::vector<std::string> parts;
        if (snd_mixer_selem_has_playback_volume(e)) {
            long mn = 0, mx = 0, v = 0, d = 0;
            snd_mixer_selem_get_playback_volume_range(e, &mn, &mx);
            snd_mixer_selem_get_playback_volume(e, ch, &v);
            std::string s = std::to_string(pct(v, mn, mx)) + "%";
            if (snd_mixer_selem_get_playback_dB(e, ch, &d) == 0) s += " (" + db(d) + ")";
            parts.push_back(snd_mixer_selem_has_capture_volume(e) ? tr("Playback") + " " + s : s);
        }
        if (snd_mixer_selem_has_capture_volume(e)) {
            long mn = 0, mx = 0, v = 0, d = 0;
            snd_mixer_selem_get_capture_volume_range(e, &mn, &mx);
            snd_mixer_selem_get_capture_volume(e, ch, &v);
            std::string s = std::to_string(pct(v, mn, mx)) + "%";
            if (snd_mixer_selem_get_capture_dB(e, ch, &d) == 0) s += " (" + db(d) + ")";
            parts.push_back(tr("Capture") + " " + s);
        }
        int on = 0;
        if (snd_mixer_selem_has_playback_switch(e) && snd_mixer_selem_get_playback_switch(e, ch, &on) == 0)
            parts.push_back(on ? tr("On") : tr("Off"));
        else if (snd_mixer_selem_has_capture_switch(e) && snd_mixer_selem_get_capture_switch(e, ch, &on) == 0)
            parts.push_back(on ? tr("On") : tr("Off"));
        if (snd_mixer_selem_is_enumerated(e)) {
            unsigned item = 0;
            char buf[128] = {};
            if (snd_mixer_selem_get_enum_item(e, ch, &item) == 0 &&
                snd_mixer_selem_get_enum_item_name(e, item, sizeof buf, buf) == 0)
                parts.push_back(buf);
        }
        if (!parts.empty()) rows.push_back({name, join(parts, " · ")});
    }
    snd_mixer_close(m);
    return rows;
}

struct CardFacts {
    Card c;
    Bus bus;
    std::vector<Codec> codecs;
    std::string brand, model;
    int section = SOther;
};
CardFacts facts(const Card& c) {
    CardFacts f;
    f.c = c;
    f.bus = busOf(c.sysDevice);
    f.codecs = codecs(c.index);
    f.brand = f.bus.brand();
    f.model = f.bus.model();
    if (f.model.empty()) f.model = c.shortName;
    switch (f.bus.kind) {
    case Bus::Usb: f.section = f.bus.fixed ? SBuiltIn : SUsb; break;
    case Bus::Pci: f.section = f.bus.address.rfind("0000:00:", 0) == 0 ? SBuiltIn : SPci; break;
    case Bus::Platform: f.section = SBuiltIn; break;
    case Bus::Bluetooth: f.section = SBluetooth; break;
    case Bus::Virtual: f.section = SVirtual; break;
    default:
        // snd-dummy, snd-aloop: platform devices of no hardware
        f.section = c.driver == "Dummy" || c.driver == "Loopback" || c.id == "Loopback" ? SVirtual : SOther;
    }
    if (c.driver == "Dummy" || c.driver == "Loopback") f.section = SVirtual;
    if (f.section == SVirtual && f.brand.empty()) f.brand = "ALSA";
    return f;
}

} // namespace

// the card's maker and model for the MIDI tab too (an interface with both sound and MIDI)
void cardIdentity(int card, std::string& brand, std::string& model, int& section, std::string& line);

void cardIdentity(int card, std::string& brand, std::string& model, int& section, std::string& line) {
    for (const auto& c : cards())
        if (c.index == card) {
            CardFacts f = facts(c);
            brand = f.brand;
            model = f.model;
            section = f.section == SVirtual ? SVirtual : SHardware;
            line = f.bus.kind == Bus::Usb ? "USB" : f.bus.connection();
            return;
        }
}

// ------------------------------------------------------------------------------- the sound server

namespace {

std::string pct(float v) { return std::to_string((int)std::lround(v * 100)) + "%"; }

// "PipeWire", "1.4.2" from "PulseAudio (on PipeWire 1.4.2)"
std::pair<std::string, std::string> serverName(const pa::Snapshot& s) {
    size_t p = s.server.find("PipeWire");
    if (p != std::string::npos) {
        std::string v = s.server.substr(p + 8);
        v = trim(v.substr(0, v.find(')')));
        return {"PipeWire", v};
    }
    return {s.server.empty() ? std::string("PulseAudio") : s.server, s.version};
}

bool isDefault(const pa::Snapshot& s, const pa::Node& n) {
    return n.name == (n.source ? s.defaultSource : s.defaultSink);
}

// a sink's or source's group: whether it is the default, its port, volume (and each channel's), mute
Group nodeGroup(const pa::Snapshot& s, const pa::Node& n, const std::string& owner) {
    const std::string kind = n.source ? "source" : "sink";
    // "Meteor Lake-P HD Audio Controller Headphones" on that card's page: "Headphones"
    std::string title = n.desc;
    if (!owner.empty() && title.size() > owner.size() + 1 && title.rfind(owner + " ", 0) == 0)
        title = title.substr(owner.size() + 1);
    Group g{title, n.source ? tr("Input") : tr("Output"), {}};
    Row use{tr("Sound Server Name"), n.name};
    if (isDefault(s, n)) use.badge = tr("Default");
    else use.acts.push_back({n.source ? tr("Use for Input") : tr("Use for Output"), "setdefault:" + kind + ":" + n.name});
    if (!n.source) use.acts.push_back({tr("Test"), "test:" + n.name});
    g.rows.push_back(use);
    if (n.ports.size() > 1) {
        Row r{tr("Port"), ""};
        r.kind = Row::Choice;
        r.control = "port:" + kind + ":" + n.name;
        for (const auto& p : n.ports) {
            r.options.push_back(p.available ? p.desc : trf("%1 (not connected)", p.desc));
            r.values.push_back(p.name);
            if (p.name == n.activePort) r.chosen = (int)r.values.size() - 1;
        }
        g.rows.push_back(r);
    }
    if (!n.volumes.empty()) {
        Row v{tr("Volume"), pct(n.volume())};
        v.kind = Row::Slider;
        v.level = std::min(1.f, n.volume());
        v.control = "vol:" + kind + ":" + n.name + ":-1";
        g.rows.push_back(v);
        if (n.volumes.size() >= 2 && n.volumes.size() <= 8)
            for (size_t i = 0; i < n.volumes.size(); i++) {
                Row c{pa::channelName(n.channelNames[i]), pct(n.volumes[i])};
                c.kind = Row::Slider;
                c.level = std::min(1.f, n.volumes[i]);
                c.control = "vol:" + kind + ":" + n.name + ":" + std::to_string(i);
                g.rows.push_back(c);
            }
        Row m{tr("Mute"), ""};
        m.kind = Row::Toggle;
        m.on = n.mute;
        m.control = "mute:" + kind + ":" + n.name;
        g.rows.push_back(m);
    }
    std::string fmt = join({n.rate ? khz(n.rate) + " kHz" : "", n.channels ? std::to_string(n.channels) + " ch" : "",
                            n.format},
                           " · ");
    if (auto it = n.props.find("api.bluez5.codec"); it != n.props.end()) fmt = join({fmt, it->second}, " · ");
    if (!fmt.empty()) g.rows.push_back({tr("Format"), fmt});
    return g;
}

void nodeGroups(Device& d, const pa::Snapshot& s, const std::function<bool(const pa::Node&)>& pick) {
    for (const auto* list : {&s.sinks, &s.sources})
        for (const auto& n : *list)
            if (n.monitorOf.empty() && pick(n)) d.groups.push_back(nodeGroup(s, n, d.name));
}

Row profileRow(const pa::Card& c) {
    Row r{tr("Profile"), ""};
    r.kind = Row::Choice;
    r.control = "profile:" + c.name;
    for (const auto& p : c.profiles) {
        r.options.push_back(p.available ? p.desc : trf("%1 (unavailable)", p.desc));
        r.values.push_back(p.name);
        if (p.name == c.active) r.chosen = (int)r.values.size() - 1;
    }
    return r;
}

std::string propOr(const std::map<std::string, std::string>& m, const char* k, const std::string& dflt = "") {
    auto it = m.find(k);
    return it == m.end() || it->second.empty() ? dflt : it->second;
}

std::string virtualKind(const std::string& type) {
    return type == "multi" ? tr("Multi-Output Device") : type == "cable" ? tr("Virtual Cable") : tr("Loopback");
}

// "Meteor Lake-P HD Audio Controller Headphones": "Headphones" (the card's name, said once is enough)
std::string shortDesc(const pa::Snapshot& s, const pa::Node& n) {
    for (const auto& c : s.cards)
        if (c.index == n.card) {
            std::string card = propOr(c.props, "device.description");
            if (!card.empty() && n.desc.size() > card.size() + 1 && n.desc.rfind(card + " ", 0) == 0)
                return n.desc.substr(card.size() + 1);
        }
    return n.desc;
}

// the sinks a Multi-Output Device can play on, and a Loopback's ends: everything but our own one
std::vector<const pa::Node*> outputsFor(const pa::Snapshot& s, int id) {
    std::vector<const pa::Node*> v;
    for (const auto& n : s.sinks)
        if (n.name != va::sinkName(id) && n.name != "auto_null") v.push_back(&n);
    return v;
}

} // namespace

std::vector<Device> audioScan() {
    gCaps.clear();
    va::ensureLoaded();
    const pa::Snapshot& s = pa::snapshot(true);
    std::vector<Device> out;
    if (s.ok) {
        Device d;
        d.key = "server";
        auto [name, version] = serverName(s);
        d.name = name;
        d.vendor = tr("Sound Server");
        d.line = version;
        d.section = SServer;
        d.sym = "slider.horizontal.3";
        out.push_back(d);
    }
    for (const auto& c : cards()) {
        CardFacts f = facts(c);
        Device d;
        d.key = "card:" + c.id;
        d.card = c.index;
        d.name = f.model;
        d.vendor = f.brand;
        d.section = f.section;
        // the codecs say more than the controller ("Realtek ALC245"); HDMI ones only when that's all there is
        std::vector<std::string> cn;
        for (const auto& k : f.codecs)
            if (!k.hdmi) cn.push_back(codecTitle(k));
        bool hdmiOnly = cn.empty() && !f.codecs.empty();
        if (hdmiOnly) cn.push_back(codecTitle(f.codecs[0]));
        std::string first = cn.empty() ? (f.bus.kind == Bus::Usb ? std::string("USB") : f.bus.connection())
                                       : cn[0];
        d.line = join({first, "hw:" + std::to_string(c.index)}, " · ");
        d.sym = f.section == SVirtual ? "waveform" : hdmiOnly ? "tv" : f.bus.kind == Bus::Usb ? "hifispeaker.fill"
              : "speaker.wave.2.fill";
        out.push_back(d);
    }
    // Bluetooth headphones and speakers: the sound server's, not ALSA's
    for (const auto& c : s.cards) {
        if (c.name.rfind("bluez_card.", 0) != 0) continue;
        Device d;
        d.key = "bt:" + c.name;
        d.name = propOr(c.props, "device.description", c.name);
        d.vendor = "Bluetooth";
        d.line = propOr(c.props, "api.bluez5.address", propOr(c.props, "device.string"));
        d.section = SBluetooth;
        std::string icon = propOr(c.props, "device.icon_name");
        d.sym = icon.find("headset") != std::string::npos ? "headset" : icon.find("speaker") != std::string::npos
              ? "hifispeaker.fill" : "headphones";
        out.push_back(d);
    }
    for (const auto& v : va::load()) {
        Device d;
        d.key = "virt:" + std::to_string(v.id);
        d.name = v.name;
        d.vendor = virtualKind(v.type) == v.name ? "" : virtualKind(v.type);
        d.section = SVirtual;
        d.sym = v.type == "multi" ? "speaker.wave.3.fill" : v.type == "cable" ? "cable.connector" : "headphones";
        bool loaded = false;
        for (const auto& m : s.modules) loaded = loaded || va::owns(m.arg, v.id);
        if (v.type == "loop" && !v.on) d.line = trc("loopback", "Off");
        else if (!loaded) d.line = tr("not running");
        out.push_back(d);
    }
    return out;
}

namespace {

void describeServer(Device& d) {
    const pa::Snapshot& s = pa::snapshot(true);
    auto [name, version] = serverName(s);
    Group g{tr("Sound Server"), "", {}};
    g.rows.push_back({tr("Server"), join({name, version}, " ")});
    for (bool source : {false, true}) {
        Row r{source ? tr("Default Input") : tr("Default Output"), ""};
        r.kind = Row::Choice;
        r.control = source ? "default:source" : "default:sink";
        for (const auto& n : source ? s.sources : s.sinks) {
            if (!n.monitorOf.empty() || n.name == "auto_null") continue;
            r.options.push_back(n.desc);
            r.values.push_back(n.name);
            if (isDefault(s, n)) r.chosen = (int)r.values.size() - 1;
        }
        if (!r.values.empty()) g.rows.push_back(r);
    }
    g.rows.push_back({tr("Outputs"), std::to_string(s.sinks.size())});
    int ins = 0;
    for (const auto& n : s.sources) ins += n.monitorOf.empty();
    g.rows.push_back({tr("Inputs"), std::to_string(ins)});
    d.groups.push_back(g);

    // the clock: one sample rate and one buffer size for the whole graph (PipeWire)
    auto clk = va::clockSettings();
    if (!clk.empty()) {
        Group c{tr("Sample Rate and Buffer Size"), tr("Every device"), {}};
        unsigned rate = (unsigned)atoi((clk.count("velocity.rate") ? clk["velocity.rate"] : clk["clock.force-rate"]).c_str());
        unsigned quantum =
            (unsigned)atoi((clk.count("velocity.quantum") ? clk["velocity.quantum"] : clk["clock.force-quantum"]).c_str());
        bool follow = clk.count("velocity.follow") ? clk["velocity.follow"] == "1"
                                                   : std::count(clk["clock.allowed-rates"].begin(),
                                                                clk["clock.allowed-rates"].end(), ' ') > 2;
        unsigned baseRate = (unsigned)atoi(clk["clock.rate"].c_str());
        Row r{tr("Sample Rate"), ""};
        r.kind = Row::Choice;
        r.control = "clock:rate";
        r.options.push_back(trf("Automatic (%1 kHz)", khz(baseRate ? baseRate : 48000)));
        r.values.push_back("0");
        for (unsigned x : {44100u, 48000u, 88200u, 96000u, 176400u, 192000u}) {
            r.options.push_back(khz(x) + " kHz");
            r.values.push_back(std::to_string(x));
        }
        r.chosen = 0;
        for (size_t i = 0; i < r.values.size(); i++)
            if (r.values[i] == std::to_string(rate)) r.chosen = (int)i;
        c.rows.push_back(r);
        Row q{tr("Buffer Size"), ""};
        q.kind = Row::Choice;
        q.control = "clock:quantum";
        unsigned baseQ = (unsigned)atoi(clk["clock.quantum"].c_str());
        double sr = rate ? rate : baseRate ? baseRate : 48000;
        q.options.push_back(trf("Automatic (%1 samples)", baseQ ? baseQ : 1024));
        q.values.push_back("0");
        for (unsigned x : {32u, 64u, 128u, 256u, 512u, 1024u, 2048u}) {
            q.options.push_back(trf("%1 samples (%2 ms)", x, num(x * 1000.0 / sr, 1)));
            q.values.push_back(std::to_string(x));
        }
        q.chosen = 0;
        for (size_t i = 0; i < q.values.size(); i++)
            if (q.values[i] == std::to_string(quantum)) q.chosen = (int)i;
        c.rows.push_back(q);
        Row f{tr("Follow Each Song's Rate"), ""};
        f.kind = Row::Toggle;
        f.on = follow;
        f.control = "clock:follow";
        c.rows.push_back(f);
        c.rows.push_back({"", tr("A lower buffer size means less delay (for music apps and live monitoring) and more "
                                 "work for the processor. Following each song's rate plays 44.1 kHz music without "
                                 "resampling.")});
        d.groups.push_back(c);
    }

    Group v{tr("Virtual Devices"), "", {}};
    v.rows.push_back({tr("Multi-Output Device"), tr("Plays on several outputs at once."),
                      {{tr("Create"), "new:multi"}}});
    v.rows.push_back({tr("Virtual Cable"), tr("An output whose sound comes back as a microphone: one app's sound "
                                              "into another (streaming, recording, calls)."),
                      {{tr("Create…"), "new:cable:", tr("New Virtual Cable"), tr("Virtual Cable")}}});
    v.rows.push_back({tr("Loopback"), tr("Hear an input on an output: a capture card's or a microphone's sound "
                                         "through the speakers."),
                      {{tr("Create"), "new:loop"}}});
    d.groups.push_back(v);
}

void describeVirtual(Device& d, int id) {
    const pa::Snapshot& s = pa::snapshot(true);
    auto all = va::load();
    const va::Virtual* v = va::find(all, id);
    if (!v) {
        d.note = tr("This device is no longer there.");
        return;
    }
    Group g{tr("Virtual Device"), "", {}};
    g.rows.push_back({tr("Kind"), virtualKind(v->type)});
    g.rows.push_back({tr("Name"), v->name,
                      {{tr("Rename…"), "rename:" + std::to_string(id) + ":", tr("Rename"), v->name},
                       {tr("Remove"), "remove:" + std::to_string(id), "", "", true}}});
    bool loaded = false;
    for (const auto& m : s.modules) loaded = loaded || va::owns(m.arg, id);
    if (v->type == "loop") {
        Row on{tr("Playing"), ""};
        on.kind = Row::Toggle;
        on.on = v->on;
        on.control = "loop.on:" + std::to_string(id);
        g.rows.push_back(on);
    }
    if (!loaded && (v->type != "loop" || v->on)) g.rows.push_back({tr("State"), tr("The sound server hasn't made it (a device it needs isn't there?)"),
                                   {{tr("Try Again"), "reapply:" + std::to_string(id)}}});
    d.groups.push_back(g);

    if (v->type == "multi") {
        Group m{tr("Play On"), "", {}};
        for (const pa::Node* n : outputsFor(s, id)) {
            Row r{shortDesc(s, *n), ""};
            if (r.label != n->desc) r.value = n->desc.substr(0, n->desc.size() - r.label.size() - 1);   // the card
            r.kind = Row::Toggle;
            r.on = std::find(v->members.begin(), v->members.end(), n->name) != v->members.end();
            r.control = "multi:" + std::to_string(id) + ":" + n->name;
            m.rows.push_back(r);
        }
        // members not plugged in now
        for (const auto& name : v->members) {
            bool there = false;
            for (const auto& n : s.sinks) there = there || n.name == name;
            if (!there) {
                Row r{name, ""};
                r.kind = Row::Toggle;
                r.on = true;
                r.control = "multi:" + std::to_string(id) + ":" + name;
                r.value = tr("not connected");
                m.rows.push_back(r);
            }
        }
        d.groups.push_back(m);
    } else if (v->type == "loop") {
        Group m{tr("Route"), "", {}};
        Row from{tr("From"), ""};
        from.kind = Row::Choice;
        from.control = "loop.from:" + std::to_string(id);
        from.options.push_back(tr("Default Input"));
        from.values.push_back("");
        for (const auto& n : s.sources) {
            if (n.name == va::sourceName(id)) continue;
            from.options.push_back(n.monitorOf.empty() ? n.desc : trf("What plays on %1", n.desc.rfind("Monitor of ", 0) == 0 ? n.desc.substr(11) : n.desc));
            from.values.push_back(n.name);
        }
        Row to{tr("To"), ""};
        to.kind = Row::Choice;
        to.control = "loop.to:" + std::to_string(id);
        to.options.push_back(tr("Default Output"));
        to.values.push_back("");
        for (const pa::Node* n : outputsFor(s, id)) {
            to.options.push_back(n->desc);
            to.values.push_back(n->name);
        }
        for (Row* r : {&from, &to}) {
            const std::string& want = r == &from ? v->from : v->to;
            r->chosen = 0;
            for (size_t i = 0; i < r->values.size(); i++)
                if (r->values[i] == want) r->chosen = (int)i;
        }
        Row lat{tr("Delay"), ""};
        lat.kind = Row::Choice;
        lat.control = "loop.latency:" + std::to_string(id);
        for (int ms : {5, 10, 20, 50, 100, 200, 500}) {
            lat.options.push_back(trf("%1 ms", ms));
            lat.values.push_back(std::to_string(ms));
            if (ms == v->latency) lat.chosen = (int)lat.values.size() - 1;
        }
        m.rows.push_back(from);
        m.rows.push_back(to);
        m.rows.push_back(lat);
        d.groups.push_back(m);
        if (!v->on)
            d.note = tr("Pick what to hear and where, then turn on Playing. A microphone heard on the speakers "
                        "near it makes a loud howl: use headphones for that.");
    } else if (v->type == "cable") {
        d.note = trf("Apps that play to “%1” are heard by apps that record from “%1”, as if a cable joined them.",
                     v->name);
    }
    nodeGroups(d, s, [id](const pa::Node& n) { return propOr(n.props, "velocity.virtual") == std::to_string(id); });
}

void describeBluetooth(Device& d, const std::string& cardName) {
    const pa::Snapshot& s = pa::snapshot(true);
    const pa::Card* c = nullptr;
    for (const auto& x : s.cards)
        if (x.name == cardName) c = &x;
    if (!c) {
        d.note = tr("This device is no longer connected.");
        return;
    }
    Group g{tr("Device"), "", {}};
    g.rows.push_back({tr("Name"), propOr(c->props, "device.description", c->name)});
    if (auto a = propOr(c->props, "api.bluez5.address"); !a.empty()) g.rows.push_back({tr("Address"), a});
    g.rows.push_back({tr("Connection"), "Bluetooth"});
    if (c->profiles.size() > 1) g.rows.push_back(profileRow(*c));
    d.groups.push_back(g);
    nodeGroups(d, s, [c](const pa::Node& n) { return n.card == c->index; });
}

} // namespace

void audioDescribe(Device& d) {
    d.groups.clear();
    d.note.clear();
    if (d.key == "server") {
        describeServer(d);
        d.described = true;
        return;
    }
    if (d.key.rfind("virt:", 0) == 0) {
        describeVirtual(d, atoi(d.key.c_str() + 5));
        d.described = true;
        return;
    }
    if (d.key.rfind("bt:", 0) == 0) {
        describeBluetooth(d, d.key.substr(3));
        d.described = true;
        return;
    }
    Card card;
    bool found = false;
    for (const auto& c : cards())
        if ("card:" + c.id == d.key) card = c, found = true;
    if (!found) {
        d.note = tr("This device is no longer connected.");
        return;
    }
    CardFacts f = facts(card);
    const int n = card.index;

    Group g{tr("Device"), "", {}};
    if (!f.brand.empty()) g.rows.push_back({tr("Brand"), f.brand});
    g.rows.push_back({tr("Model"), f.model});
    const Bus& b = f.bus;
    if (b.kind == Bus::Usb) {
        // the ID list's names when the device's own strings say something else (the chip's maker)
        std::string db = join({shortVendor(b.vendorDb), b.productDb}, " · ");
        if (!db.empty() && b.productDb != f.model) g.rows.push_back({tr("USB ID Name"), db});
    } else if (b.kind == Bus::Pci && !b.productDb.empty() && marketing(b.productDb) != b.productDb) {
        g.rows.push_back({tr("Chip"), b.productDb});
    }
    if (!b.id().empty()) g.rows.push_back({tr("Vendor / Product ID"), b.id()});
    if (b.kind == Bus::Pci && !b.subVendor.empty() && b.subVendor != "0000") {
        std::string maker = shortVendor(pciVendor(b.subVendor));
        g.rows.push_back({tr("Subsystem"), join({maker, b.subVendor + ":" + b.subDevice}, " · ")});
    }
    if (std::string con = b.connection(); !con.empty()) g.rows.push_back({tr("Connection"), con});
    if (!b.address.empty()) g.rows.push_back({tr("Bus Address"), b.address});
    if (!b.serial.empty()) g.rows.push_back({tr("Serial Number"), b.serial});
    if (!b.usbVersion.empty()) g.rows.push_back({tr("USB Version"), b.usbVersion});
    std::string kdrv = b.path.empty() ? "" : linkName(b.path + "/driver");
    g.rows.push_back({tr("Driver"), join({card.driver, b.driver, kdrv != b.driver ? kdrv : ""}, " · ")});
    g.rows.push_back({tr("ALSA Card"), std::to_string(n) + " · " + card.id + "  (hw:" + std::to_string(n) +
                                           ", hw:CARD=" + card.id + ")"});
    if (!card.longName.empty() && card.longName != f.model) g.rows.push_back({tr("Full Name"), card.longName});
    // the sound server's view of it: its profile (which outputs and inputs it opens)
    const pa::Snapshot& s = pa::snapshot(true);
    for (const auto& c : s.cards)
        if (c.alsaCard() == n && c.profiles.size() > 1) g.rows.push_back(profileRow(c));
    d.groups.push_back(g);

    if (!f.codecs.empty()) {
        Group cg{tr("Codecs"), "HD Audio", {}};
        for (const auto& c : f.codecs) {
            std::vector<std::string> parts;
            if (c.vendorId.size() >= 10) {
                std::string maker = shortVendor(pciVendor(c.vendorId.substr(2, 4)));
                parts.push_back(join({maker, c.vendorId.substr(2, 4) + ":" + c.vendorId.substr(6, 4)}, " "));
            }
            if (c.subsystemId.size() >= 10) {
                std::string maker = shortVendor(pciVendor(c.subsystemId.substr(2, 4)));
                parts.push_back(tr("Subsystem") + " " +
                                join({maker, c.subsystemId.substr(2, 4) + ":" + c.subsystemId.substr(6, 4)}, " "));
            }
            std::string fmt = join({c.rates, c.bits}, " · ");
            std::string v = join(parts, " · ");
            if (!fmt.empty()) v += "\n" + fmt;
            cg.rows.push_back({codecTitle(c), v});
        }
        d.groups.push_back(cg);
    }

    // the sound server's outputs and inputs on this card: volume, mute, port, default
    nodeGroups(d, s, [n](const pa::Node& x) { return x.alsaCard() == n; });

    // the PCMs, with the names Sound settings gives them and a way to make them the default
    sys::refreshAudio();
    const sys::Audio& a = sys::audio();
    Group out{tr("Playback"), "PCM", {}}, in{tr("Recording"), "PCM", {}};
    for (const auto& p : pcms(n)) {
        const sys::AlsaOutput* known = nullptr;
        for (const auto& o : p.capture ? a.alsaIn : a.alsa)
            if (o.card == n && o.device == p.device) known = &o;
        Row r;
        std::string what = p.id;   // "HDA Analog (*)": the star marks the card's default PCM
        if (size_t star = what.find(" (*)"); star != std::string::npos) what.erase(star);
        r.label = known ? tr(known->name) : !what.empty() ? what : "PCM " + std::to_string(p.device);
        std::string head = "hw:" + std::to_string(n) + "," + std::to_string(p.device);
        if (!what.empty() && what != r.label) head += " · " + what;
        if (known && !known->detail.empty()) head += " · " + known->detail;
        if (known && !known->plugged) head += " · " + tr("not connected");
        std::string key = std::to_string(n) + "," + std::to_string(p.device) + (p.capture ? "c" : "p");
        auto it = gCaps.find(key);
        if (it == gCaps.end()) {
            Caps c;
            c.text = capabilities(n, p, c.busy);
            it = gCaps.emplace(key, c).first;
        }
        std::string now = running(n, p);
        r.value = head;
        if (!it->second.text.empty()) r.value += "\n" + it->second.text;
        if (!now.empty()) r.value += "\n" + now;
        else if (it->second.busy) r.value += "\n" + tr("In use by another program");
        if (known && a.ok) {
            if (known->active) r.badge = tr("Default");
            else if (known->plugged) r.acts.push_back({tr("Use"), std::string(p.capture ? "in:" : "out:") + known->pcm});
        }
        (p.capture ? in : out).rows.push_back(r);
    }
    if (!out.rows.empty()) d.groups.push_back(out);
    if (!in.rows.empty()) d.groups.push_back(in);

    // MIDI on the same card (the MIDI tab has the rest)
    std::vector<std::string> midi;
    for (const auto& f2 : listDir("/proc/asound/card" + std::to_string(n)))
        if (f2.rfind("midi", 0) == 0) midi.push_back("hw:" + std::to_string(n) + "," + f2.substr(4));
    if (!midi.empty()) d.groups.push_back({tr("MIDI"), "", {{tr("Ports"), join(midi, ", ") + "  — " +
                                                                              tr("see the MIDI tab")}}});

    Group mg{tr("Mixer Controls"), "ALSA", mixer(n)};
    if (!mg.rows.empty()) d.groups.push_back(mg);
    d.described = true;
}

// ------------------------------------------------------------------------------- changes

namespace {
// "vol:sink:<name>:<ch>": the parts after the prefix, the name may hold ':' (bluez_output.AA:BB...)
bool splitNodeControl(const std::string& rest, bool& source, std::string& name, int* channel) {
    size_t c = rest.find(':');
    if (c == std::string::npos) return false;
    source = rest.substr(0, c) == "source";
    name = rest.substr(c + 1);
    if (channel) {
        size_t last = name.rfind(':');
        if (last == std::string::npos) return false;
        *channel = atoi(name.c_str() + last + 1);
        name.erase(last);
    }
    return true;
}
} // namespace

// "" if not ours (another tab's control), else "ok" or the error
std::string audioChange(const std::string& control, float level, const std::string& choice) {
    auto starts = [&](const char* p) { return control.rfind(p, 0) == 0; };
    auto rest = [&](const char* p) { return control.substr(strlen(p)); };
    bool source = false;
    std::string name;
    if (starts("vol:")) {
        int ch = -1;
        if (!splitNodeControl(rest("vol:"), source, name, &ch)) return "ok";
        return pa::setVolume(source, name, ch, level) ? "ok" : tr("The volume can't be changed.");
    }
    if (starts("mute:")) {
        splitNodeControl(rest("mute:"), source, name, nullptr);
        return pa::setMute(source, name, level > 0.5f) ? "ok" : tr("It can't be muted.");
    }
    if (starts("port:")) {
        splitNodeControl(rest("port:"), source, name, nullptr);
        return pa::setPort(source, name, choice) ? "ok" : tr("The sound server didn't switch the port.");
    }
    if (starts("profile:"))
        return pa::setProfile(rest("profile:"), choice) ? "ok" : tr("The sound server didn't switch the profile.");
    if (starts("default:")) return pa::setDefault(control == "default:source", choice) ? "ok" : tr("It can't be made the default.");
    if (starts("clock:")) {
        auto clk = va::clockSettings();
        unsigned rate = (unsigned)atoi(clk["velocity.rate"].c_str()), q = (unsigned)atoi(clk["velocity.quantum"].c_str());
        bool follow = clk["velocity.follow"] == "1";
        if (control == "clock:rate") rate = (unsigned)atoi(choice.c_str());
        else if (control == "clock:quantum") q = (unsigned)atoi(choice.c_str());
        else follow = level > 0.5f;
        std::string e = va::setClock(rate, q, follow);
        return e.empty() ? "ok" : e;
    }
    if (starts("multi:") || starts("loop.")) {
        std::string r = control.substr(control.find(':') + 1);
        size_t c = r.find(':');
        int id = atoi(r.c_str());
        auto all = va::load();
        const va::Virtual* v0 = va::find(all, id);
        if (!v0) return tr("This device is no longer there.");
        va::Virtual v = *v0;
        if (starts("multi:")) {
            std::string sink = c == std::string::npos ? "" : r.substr(c + 1);
            auto it = std::find(v.members.begin(), v.members.end(), sink);
            if (level > 0.5f && it == v.members.end()) v.members.push_back(sink);
            if (level <= 0.5f && it != v.members.end()) {
                if (v.members.size() == 1) return tr("A Multi-Output Device plays on at least one output.");
                v.members.erase(it);
            }
        } else if (starts("loop.from:")) {
            v.from = choice;
        } else if (starts("loop.to:")) {
            v.to = choice;
        } else if (starts("loop.latency:")) {
            v.latency = atoi(choice.c_str());
        } else if (starts("loop.on:")) {
            v.on = level > 0.5f;
        }
        std::string e = va::apply(v);
        return e.empty() ? "ok" : e;
    }
    return "";
}

std::string audioRun(const std::string& action, std::string* select) {
    auto starts = [&](const char* p) { return action.rfind(p, 0) == 0; };
    if (starts("setdefault:")) {
        bool source = false;
        std::string name;
        splitNodeControl(action.substr(11), source, name, nullptr);
        return pa::setDefault(source, name) ? "ok" : tr("It can't be made the default.");
    }
    if (starts("test:")) {
        pa::testSound(action.substr(5));
        return "ok";
    }
    if (starts("new:")) {
        va::Virtual v;
        v.id = va::nextId();
        const pa::Snapshot& s = pa::snapshot(true);
        if (!s.ok) return tr("The sound server isn't running.");
        if (action == "new:multi") {
            v.type = "multi";
            int n = 1;
            for (const auto& x : va::load()) n += x.type == "multi";
            v.name = n > 1 ? trf("Multi-Output Device %1", n) : tr("Multi-Output Device");
            // to begin with: the outputs of the hardware there is
            for (const auto& x : s.sinks)
                if (x.alsaCard() >= 0 || x.name.rfind("bluez_output.", 0) == 0) v.members.push_back(x.name);
            if (v.members.empty() && !s.defaultSink.empty()) v.members.push_back(s.defaultSink);
        } else if (starts("new:cable:")) {
            v.type = "cable";
            v.name = va::clean(action.substr(10));
            if (v.name.empty()) v.name = tr("Virtual Cable");
        } else if (action == "new:loop") {
            v.type = "loop";
            v.name = tr("Loopback");
            v.latency = 50;
            v.on = false;   // its input and output picked first: a microphone on the speakers howls
        }
        std::string e = va::apply(v);
        if (!e.empty()) return e;
        if (select) *select = "virt:" + std::to_string(v.id);
        return "ok";
    }
    if (starts("rename:")) {
        std::string r = action.substr(7);
        int id = atoi(r.c_str());
        auto all = va::load();
        const va::Virtual* v0 = va::find(all, id);
        if (!v0) return tr("This device is no longer there.");
        va::Virtual v = *v0;
        v.name = r.substr(r.find(':') + 1);
        std::string e = va::apply(v);
        return e.empty() ? "ok" : e;
    }
    if (starts("reapply:")) {
        auto all = va::load();
        const va::Virtual* v0 = va::find(all, atoi(action.c_str() + 8));
        if (!v0) return tr("This device is no longer there.");
        std::string e = va::apply(*v0);
        return e.empty() ? "ok" : e;
    }
    if (starts("remove:")) {
        va::remove(atoi(action.c_str() + 7));
        if (select) *select = "server";
        return "ok";
    }
    return "";
}

std::vector<Act> audioAddMenu() {
    if (!pa::snapshot(false).ok) return {};
    return {{tr("New Multi-Output Device"), "new:multi"},
            {tr("New Virtual Cable…"), "new:cable:", tr("New Virtual Cable"), tr("Virtual Cable")},
            {tr("New Loopback"), "new:loop"}};
}

void audioPoll(std::string& devices, std::string& state) {
    const pa::Snapshot& s = pa::snapshot(true);
    devices = s.ok ? "1" : "0";
    state.clear();
    state += s.defaultSink + "|" + s.defaultSource + "|";
    for (const auto* list : {&s.sinks, &s.sources})
        for (const auto& n : *list) {
            devices += n.name + ";";
            state += n.name + ":" + (n.mute ? "m" : "") + n.activePort + ":";
            for (float v : n.volumes) state += std::to_string(std::lround(v * 1000)) + ",";
            state += ";";
        }
    for (const auto& c : s.cards) {
        devices += c.name + ";";
        state += c.name + "=" + c.active + ";";
    }
    for (const auto& m : s.modules) devices += std::to_string(m.index) + ",";
}

} // namespace mdev
