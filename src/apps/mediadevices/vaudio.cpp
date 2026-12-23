// velocity-mediadevices: virtual sound devices and the sound server's clock (see vaudio.h)
#include "vaudio.h"
#include "hw.h"
#include "pulse.h"

#include "sphere/i18n.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace mdev::va {

using namespace hw;

namespace {

std::string listFile() { return configHome() + "/velocityos/virtual-audio"; }
std::string pulseConf() { return configHome() + "/pipewire/pipewire-pulse.conf.d/90-velocity-virtual.conf"; }
std::string clockConf() { return configHome() + "/pipewire/pipewire.conf.d/90-velocity-clock.conf"; }
std::string clockFile() { return configHome() + "/velocityos/sound-clock"; }

std::string props(const std::string& key, const Virtual& v) {
    return key + "='device.description=\"" + v.name + "\" velocity.virtual=" + std::to_string(v.id) + "'";
}

// the modules that make it, in order
std::vector<std::pair<std::string, std::string>> modulesOf(const Virtual& v) {
    std::vector<std::pair<std::string, std::string>> m;
    std::string id = std::to_string(v.id);
    if (v.type == "multi") {
        std::string a = "sink_name=" + sinkName(v.id);
        if (!v.members.empty()) a += " slaves=" + join(v.members, ",");
        m.push_back({"module-combine-sink", a + " " + props("sink_properties", v)});
    } else if (v.type == "cable") {
        m.push_back({"module-null-sink", "sink_name=" + sinkName(v.id) + " channel_map=front-left,front-right " +
                                             props("sink_properties", v)});
        m.push_back({"module-remap-source", "master=" + sinkName(v.id) + ".monitor source_name=" + sourceName(v.id) +
                                                " channel_map=front-left,front-right " + props("source_properties", v)});
    } else if (v.type == "loop" && v.on) {
        std::string a;
        if (!v.from.empty()) a += "source=" + v.from + " source_dont_move=true ";
        if (!v.to.empty()) a += "sink=" + v.to + " sink_dont_move=true ";
        a += "latency_msec=" + std::to_string(std::clamp(v.latency, 1, 2000)) + " ";
        a += "sink_input_properties='media.name=\"" + v.name + "\" velocity.virtual=" + id + "'";
        m.push_back({"module-loopback", a});
    }
    return m;
}

std::string jsonString(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        o += c;
    }
    return o + "\"";
}

void save(const std::vector<Virtual>& all) {
    std::string list, conf;
    for (const auto& v : all) {
        list += std::to_string(v.id) + "\t" + v.type + "\t" + v.name + "\t" + join(v.members, ",") + "\t" + v.from + "\t" +
                v.to + "\t" + std::to_string(v.latency) + "\t" + (v.on ? "1" : "0") + "\n";
        for (const auto& [mod, args] : modulesOf(v))
            conf += "    { cmd = \"load-module\" args = " + jsonString(mod + " " + args) + " flags = [ \"nofail\" ] }\n";
    }
    if (all.empty()) {
        unlink(listFile().c_str());
        unlink(pulseConf().c_str());
        return;
    }
    writeAtomic(listFile(), list);
    writeAtomic(pulseConf(), "# Velocity OS Media Device Manager: virtual sound devices, made again each time the\n"
                             "# sound server starts. Written by velocity-mediadevices: changes made here are lost.\n"
                             "pulse.cmd = [\n" + conf + "]\n");
}

void unloadOwned(int id) {
    const auto& s = pa::snapshot(true);
    // the remap source / loopback first: what hangs off a sink goes before the sink
    std::vector<uint32_t> idx;
    for (const auto& m : s.modules)
        if (owns(m.arg, id)) idx.push_back(m.index);
    std::sort(idx.rbegin(), idx.rend());
    for (uint32_t i : idx) pa::unloadModule(i);
}

} // namespace

std::string clean(std::string name) {
    std::string o;
    for (char c : name)
        if (c != '"' && c != '\'' && c != '\\' && c != '\n' && c != '\r' && c != '\t' && c != '=') o += c;
    o = trim(o);
    if (o.size() > 60) o.resize(60);
    return o;
}

std::string sinkName(int id) { return "velocity_v" + std::to_string(id); }
std::string sourceName(int id) { return "velocity_v" + std::to_string(id) + "_in"; }

bool owns(const std::string& arg, int id) {
    std::string key = "velocity.virtual=" + std::to_string(id);
    for (size_t p = arg.find(key); p != std::string::npos; p = arg.find(key, p + 1)) {
        size_t e = p + key.size();
        if (e >= arg.size() || !isdigit((unsigned char)arg[e])) return true;
    }
    return false;
}

bool running(int id) {
    for (const auto& m : pa::snapshot(false).modules)
        if (owns(m.arg, id)) return true;
    return false;
}

std::vector<Virtual> load() {
    std::vector<Virtual> v;
    for (const auto& l : lines(readFile(listFile()))) {
        std::vector<std::string> f;
        std::istringstream in(l);
        for (std::string x; std::getline(in, x, '\t');) f.push_back(x);
        if (f.size() < 3) continue;
        Virtual x;
        x.id = atoi(f[0].c_str());
        x.type = f[1];
        x.name = f[2];
        if (f.size() > 3 && !f[3].empty()) {
            std::istringstream m(f[3]);
            for (std::string s; std::getline(m, s, ',');)
                if (!s.empty()) x.members.push_back(s);
        }
        if (f.size() > 4) x.from = f[4];
        if (f.size() > 5) x.to = f[5];
        if (f.size() > 6) x.latency = atoi(f[6].c_str());
        if (f.size() > 7) x.on = f[7] != "0";
        if (x.id > 0) v.push_back(x);
    }
    return v;
}

const Virtual* find(const std::vector<Virtual>& all, int id) {
    for (const auto& v : all)
        if (v.id == id) return &v;
    return nullptr;
}

int nextId() {
    int id = 1;
    for (const auto& v : load()) id = std::max(id, v.id + 1);
    return id;
}

std::string apply(Virtual v) {
    v.name = clean(v.name);
    if (v.name.empty()) return tr("The name can't be empty.");
    unloadOwned(v.id);
    std::string err;
    for (const auto& [mod, args] : modulesOf(v))
        if (pa::loadModule(mod, args, &err) < 0) {
            unloadOwned(v.id);
            return trf("The sound server couldn't make it: %1", err);
        }
    auto all = load();
    bool there = false;
    for (auto& x : all)
        if (x.id == v.id) x = v, there = true;
    if (!there) all.push_back(v);
    save(all);
    return "";
}

std::string remove(int id) {
    unloadOwned(id);
    auto all = load();
    all.erase(std::remove_if(all.begin(), all.end(), [id](const Virtual& v) { return v.id == id; }), all.end());
    save(all);
    return "";
}

void ensureLoaded() {
    static bool done = false;
    if (done) return;
    done = true;
    auto all = load();
    if (all.empty()) return;
    const auto& s = pa::snapshot(true);
    if (!s.ok) return;
    for (const auto& v : all) {
        bool loaded = false;
        for (const auto& m : s.modules) loaded = loaded || owns(m.arg, v.id);
        if (!loaded && !modulesOf(v).empty())
            for (const auto& [mod, args] : modulesOf(v)) pa::loadModule(mod, args);
    }
}

// ------------------------------------------------------------------------------------- the clock

std::map<std::string, std::string> clockSettings() {
    std::map<std::string, std::string> m;
    int st = 0;
    std::string out = runProgram({"pw-metadata", "-n", "settings", "0"}, &st);
    for (const auto& l : lines(out)) {
        size_t k = l.find("key:'"), v = l.find("value:'");
        if (k == std::string::npos || v == std::string::npos) continue;
        size_t ke = l.find('\'', k + 5), ve = l.find('\'', v + 7);
        if (ke == std::string::npos || ve == std::string::npos) continue;
        m[l.substr(k + 5, ke - k - 5)] = l.substr(v + 7, ve - v - 7);
    }
    // what was picked here (the metadata alone can't tell "automatic" from a rate written for the next start)
    std::istringstream in(readFile(clockFile()));
    unsigned rate = 0, quantum = 0, follow = 0;
    if (in >> rate >> quantum >> follow) {
        m["velocity.rate"] = std::to_string(rate);
        m["velocity.quantum"] = std::to_string(quantum);
        m["velocity.follow"] = std::to_string(follow);
    }
    return m;
}

std::string setClock(unsigned rate, unsigned quantum, bool follow) {
    static const unsigned all[] = {44100, 48000, 88200, 96000, 176400, 192000};
    std::string allowed = "[ ";
    if (follow)
        for (unsigned r : all) allowed += std::to_string(r) + " ";
    else
        allowed += std::to_string(rate ? rate : 48000) + " ";
    allowed += "]";
    int st = 0;
    runProgram({"pw-metadata", "-n", "settings", "0", "clock.allowed-rates", allowed}, &st);
    if (st != 0) return tr("PipeWire's settings can't be changed (pw-metadata didn't work).");
    runProgram({"pw-metadata", "-n", "settings", "0", "clock.force-rate", std::to_string(rate)});
    runProgram({"pw-metadata", "-n", "settings", "0", "clock.force-quantum", std::to_string(quantum)});

    if (!rate && !quantum && !follow) {
        unlink(clockConf().c_str());
        unlink(clockFile().c_str());
        return "";
    }
    std::string c = "# Velocity OS Media Device Manager: the sound server's sample rate and buffer size.\n"
                    "# Written by velocity-mediadevices: changes made here are lost.\n"
                    "context.properties = {\n";
    if (rate) c += "    default.clock.rate = " + std::to_string(rate) + "\n";
    c += "    default.clock.allowed-rates = " + allowed + "\n";
    if (quantum) {
        c += "    default.clock.quantum = " + std::to_string(quantum) + "\n";
        c += "    default.clock.min-quantum = " + std::to_string(quantum) + "\n";
    }
    c += "}\n";
    writeAtomic(clockConf(), c);
    writeAtomic(clockFile(), std::to_string(rate) + " " + std::to_string(quantum) + " " + (follow ? "1" : "0") + "\n");
    return "";
}

} // namespace mdev::va
