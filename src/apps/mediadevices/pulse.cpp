// velocity-mediadevices: the sound server (see pulse.h)
#include "pulse.h"

#include "sphere/i18n.h"

#include <pulse/pulseaudio.h>
#include <pulse/simple.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace mdev::pa {

namespace {

pa_mainloop* gLoop = nullptr;
pa_context* gCtx = nullptr;
Snapshot gSnap;

void disconnect() {
    if (gCtx) {
        pa_context_disconnect(gCtx);
        pa_context_unref(gCtx);
        gCtx = nullptr;
    }
    if (gLoop) {
        pa_mainloop_free(gLoop);
        gLoop = nullptr;
    }
}

// connected and ready, or false (no server: a moment's try, then give up until next time)
bool ready() {
    if (gCtx && pa_context_get_state(gCtx) == PA_CONTEXT_READY) return true;
    disconnect();
    gLoop = pa_mainloop_new();
    gCtx = pa_context_new(pa_mainloop_get_api(gLoop), "Media Device Manager");
    if (!gCtx || pa_context_connect(gCtx, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
        disconnect();
        return false;
    }
    for (int i = 0; i < 2000; i++) {
        pa_context_state_t st = pa_context_get_state(gCtx);
        if (st == PA_CONTEXT_READY) return true;
        if (!PA_CONTEXT_IS_GOOD(st)) break;
        pa_mainloop_iterate(gLoop, 1, nullptr);
    }
    disconnect();
    return false;
}

// runs the loop until the operation is done
bool wait(pa_operation* op) {
    if (!op) return false;
    while (pa_operation_get_state(op) == PA_OPERATION_RUNNING) {
        if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(gCtx))) {
            pa_operation_cancel(op);
            pa_operation_unref(op);
            return false;
        }
        pa_mainloop_iterate(gLoop, 1, nullptr);
    }
    pa_operation_unref(op);
    return true;
}

std::map<std::string, std::string> propsOf(pa_proplist* pl) {
    std::map<std::string, std::string> m;
    void* state = nullptr;
    while (const char* k = pa_proplist_iterate(pl, &state))
        if (const char* v = pa_proplist_gets(pl, k)) m[k] = v;
    return m;
}

template <class Info>
Node nodeOf(const Info* i, bool source) {
    Node n;
    n.index = i->index;
    n.name = i->name ? i->name : "";
    n.desc = i->description ? i->description : n.name;
    n.driver = i->driver ? i->driver : "";
    n.source = source;
    n.mute = i->mute;
    for (unsigned c = 0; c < i->channel_map.channels; c++) {
        n.channelNames.push_back(pa_channel_position_to_string(i->channel_map.map[c]));
        n.volumes.push_back(c < i->volume.channels ? (float)i->volume.values[c] / PA_VOLUME_NORM : 0.f);
    }
    n.format = pa_sample_format_to_string(i->sample_spec.format) ? pa_sample_format_to_string(i->sample_spec.format) : "";
    n.rate = i->sample_spec.rate;
    n.channels = i->sample_spec.channels;
    n.card = i->card;
    n.module = i->owner_module;
    n.props = propsOf(i->proplist);
    for (uint32_t p = 0; p < i->n_ports; p++)
        n.ports.push_back({i->ports[p]->name, i->ports[p]->description ? i->ports[p]->description : i->ports[p]->name,
                           i->ports[p]->available != PA_PORT_AVAILABLE_NO});
    if (i->active_port) n.activePort = i->active_port->name;
    return n;
}

int intProp(const std::map<std::string, std::string>& m, const char* k) {
    auto it = m.find(k);
    return it == m.end() || it->second.empty() ? -1 : atoi(it->second.c_str());
}

} // namespace

int Node::alsaCard() const { return intProp(props, "alsa.card"); }
int Card::alsaCard() const { return intProp(props, "alsa.card"); }
float Node::volume() const {
    float v = 0;
    for (float x : volumes) v = std::max(v, x);
    return v;
}

const Snapshot& snapshot(bool refresh) {
    if (!refresh) return gSnap;
    Snapshot s;
    if (!ready()) {
        gSnap = s;
        return gSnap;
    }
    s.ok = true;
    wait(pa_context_get_server_info(gCtx, [](pa_context*, const pa_server_info* i, void* ud) {
        auto* s = (Snapshot*)ud;
        if (!i) return;
        s->server = i->server_name ? i->server_name : "";
        s->version = i->server_version ? i->server_version : "";
        s->defaultSink = i->default_sink_name ? i->default_sink_name : "";
        s->defaultSource = i->default_source_name ? i->default_source_name : "";
    }, &s));
    wait(pa_context_get_sink_info_list(gCtx, [](pa_context*, const pa_sink_info* i, int eol, void* ud) {
        if (eol > 0 || !i) return;
        ((Snapshot*)ud)->sinks.push_back(nodeOf(i, false));
    }, &s));
    wait(pa_context_get_source_info_list(gCtx, [](pa_context*, const pa_source_info* i, int eol, void* ud) {
        if (eol > 0 || !i) return;
        Node n = nodeOf(i, true);
        if (i->monitor_of_sink != PA_INVALID_INDEX && i->monitor_of_sink_name) n.monitorOf = i->monitor_of_sink_name;
        ((Snapshot*)ud)->sources.push_back(n);
    }, &s));
    wait(pa_context_get_card_info_list(gCtx, [](pa_context*, const pa_card_info* i, int eol, void* ud) {
        if (eol > 0 || !i) return;
        Card c;
        c.index = i->index;
        c.name = i->name ? i->name : "";
        c.driver = i->driver ? i->driver : "";
        c.props = propsOf(i->proplist);
        for (uint32_t p = 0; p < i->n_profiles; p++) {
            const pa_card_profile_info2* pr = i->profiles2[p];
            c.profiles.push_back({pr->name, pr->description ? pr->description : pr->name, pr->available != 0,
                                  pr->priority});
        }
        std::stable_sort(c.profiles.begin(), c.profiles.end(),
                         [](const Profile& a, const Profile& b) { return a.priority > b.priority; });
        if (i->active_profile2) c.active = i->active_profile2->name;
        ((Snapshot*)ud)->cards.push_back(c);
    }, &s));
    wait(pa_context_get_module_info_list(gCtx, [](pa_context*, const pa_module_info* i, int eol, void* ud) {
        if (eol > 0 || !i) return;
        ((Snapshot*)ud)->modules.push_back({i->index, i->name ? i->name : "", i->argument ? i->argument : ""});
    }, &s));
    gSnap = s;
    return gSnap;
}

namespace {
struct Result {
    bool ok = false;
    uint32_t index = PA_INVALID_INDEX;
};
void successCb(pa_context*, int success, void* ud) { ((Result*)ud)->ok = success != 0; }
const Node* find(bool source, const std::string& name) {
    for (const auto& n : source ? gSnap.sources : gSnap.sinks)
        if (n.name == name) return &n;
    return nullptr;
}
} // namespace

bool setVolume(bool source, const std::string& name, int channel, float v) {
    if (!ready()) return false;
    const Node* n = find(source, name);
    if (!n || n->volumes.empty()) return false;
    v = std::clamp(v, 0.f, 1.5f);
    pa_cvolume cv;
    pa_cvolume_init(&cv);
    cv.channels = (uint8_t)n->volumes.size();
    float top = n->volume();
    for (size_t i = 0; i < n->volumes.size(); i++) {
        float x = n->volumes[i];
        if (channel < 0) x = top > 0.0001f ? x / top * v : v;   // all of them, keeping the balance
        else if ((int)i == channel) x = v;
        cv.values[i] = (pa_volume_t)std::lround(x * PA_VOLUME_NORM);
    }
    Result r;
    bool done = source ? wait(pa_context_set_source_volume_by_name(gCtx, name.c_str(), &cv, successCb, &r))
                       : wait(pa_context_set_sink_volume_by_name(gCtx, name.c_str(), &cv, successCb, &r));
    if (done && r.ok) {   // what we now know without asking again
        for (auto& m : source ? gSnap.sources : gSnap.sinks)
            if (m.name == name)
                for (size_t i = 0; i < m.volumes.size(); i++) m.volumes[i] = (float)cv.values[i] / PA_VOLUME_NORM;
    }
    return done && r.ok;
}

bool setMute(bool source, const std::string& name, bool mute) {
    if (!ready()) return false;
    Result r;
    bool done = source ? wait(pa_context_set_source_mute_by_name(gCtx, name.c_str(), mute, successCb, &r))
                       : wait(pa_context_set_sink_mute_by_name(gCtx, name.c_str(), mute, successCb, &r));
    return done && r.ok;
}

bool setDefault(bool source, const std::string& name) {
    if (!ready()) return false;
    Result r;
    bool done = source ? wait(pa_context_set_default_source(gCtx, name.c_str(), successCb, &r))
                       : wait(pa_context_set_default_sink(gCtx, name.c_str(), successCb, &r));
    return done && r.ok;
}

bool setProfile(const std::string& card, const std::string& profile) {
    if (!ready()) return false;
    Result r;
    return wait(pa_context_set_card_profile_by_name(gCtx, card.c_str(), profile.c_str(), successCb, &r)) && r.ok;
}

bool setPort(bool source, const std::string& name, const std::string& port) {
    if (!ready()) return false;
    Result r;
    bool done = source ? wait(pa_context_set_source_port_by_name(gCtx, name.c_str(), port.c_str(), successCb, &r))
                       : wait(pa_context_set_sink_port_by_name(gCtx, name.c_str(), port.c_str(), successCb, &r));
    return done && r.ok;
}

int loadModule(const std::string& name, const std::string& args, std::string* error) {
    if (!ready()) {
        if (error) *error = tr("The sound server isn't running.");
        return -1;
    }
    Result r;
    wait(pa_context_load_module(gCtx, name.c_str(), args.c_str(), [](pa_context*, uint32_t idx, void* ud) {
        ((Result*)ud)->index = idx;
    }, &r));
    if (r.index == PA_INVALID_INDEX) {
        if (error) *error = pa_strerror(pa_context_errno(gCtx));
        return -1;
    }
    return (int)r.index;
}

bool unloadModule(uint32_t index) {
    if (!ready()) return false;
    Result r;
    return wait(pa_context_unload_module(gCtx, index, successCb, &r)) && r.ok;
}

void testSound(const std::string& sink) {
    std::thread([sink] {
        pa_sample_spec ss{PA_SAMPLE_S16LE, 48000, 2};
        int err = 0;
        pa_simple* s = pa_simple_new(nullptr, "Media Device Manager", PA_STREAM_PLAYBACK,
                                     sink.empty() ? nullptr : sink.c_str(), "Test Sound", &ss, nullptr, nullptr, &err);
        if (!s) return;
        // two soft chimes: the left speaker, then the right
        const int rate = 48000, len = rate * 45 / 100;
        std::vector<int16_t> buf((size_t)len * 2 * 2 + rate / 5 * 2, 0);
        for (int side = 0; side < 2; side++) {
            double f = side ? 880.0 : 659.25;
            for (int i = 0; i < len; i++) {
                double t = (double)i / rate;
                double env = std::min(1.0, t * 80) * std::exp(-t * 7.0);
                double v = env * (std::sin(2 * M_PI * f * t) + 0.3 * std::sin(4 * M_PI * f * t)) * 0.33;
                buf[((size_t)side * len + i) * 2 + side] = (int16_t)(v * 32767);
            }
        }
        pa_simple_write(s, buf.data(), buf.size() * sizeof(int16_t), &err);
        pa_simple_drain(s, &err);
        pa_simple_free(s);
    }).detach();
}

std::string channelName(const std::string& p) {
    static const std::pair<const char*, const char*> names[] = {
        {"mono", N_("Mono")}, {"front-left", N_("Front Left")}, {"front-right", N_("Front Right")},
        {"front-center", N_("Center")}, {"rear-left", N_("Rear Left")}, {"rear-right", N_("Rear Right")},
        {"rear-center", N_("Rear Center")}, {"lfe", N_("Subwoofer")}, {"side-left", N_("Side Left")},
        {"side-right", N_("Side Right")}};
    for (auto& [k, v] : names)
        if (p == k) return tr(v);
    return p;
}

} // namespace mdev::pa
