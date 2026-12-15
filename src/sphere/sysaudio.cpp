// sphere::sys: sound (PulseAudio / PipeWire, and ALSA's own devices)
#include "syscore.h"

namespace sphere::sys {

// ======================================================= PulseAudio API
// One connection on its own thread (pa_threaded_mainloop); each operation
// waits for its reply, which takes well under a millisecond locally.
namespace {
struct Pulse {
    pa_threaded_mainloop* ml = nullptr;
    pa_context* ctx = nullptr;
    bool ready = false, failed = false;
    std::string defSink, defSource;
    std::map<std::string, int> channels;   // per sink/source name

    static void stateCb(pa_context* c, void* d) {
        auto* p = (Pulse*)d;
        auto s = pa_context_get_state(c);
        if (s == PA_CONTEXT_READY || s == PA_CONTEXT_FAILED || s == PA_CONTEXT_TERMINATED)
            pa_threaded_mainloop_signal(p->ml, 0);
    }
    bool connect() {
        if (ready) {
            if (pa_context_get_state(ctx) == PA_CONTEXT_READY) return true;
            close();   // server restarted: reconnect
        }
        if (failed) return false;
        ml = pa_threaded_mainloop_new();
        ctx = pa_context_new(pa_threaded_mainloop_get_api(ml), "Velocity OS Settings");
        pa_context_set_state_callback(ctx, stateCb, this);
        pa_threaded_mainloop_lock(ml);
        pa_threaded_mainloop_start(ml);
        pa_context_connect(ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr);
        for (;;) {
            auto s = pa_context_get_state(ctx);
            if (s == PA_CONTEXT_READY) { ready = true; break; }
            if (!PA_CONTEXT_IS_GOOD(s)) { failed = true; break; }
            pa_threaded_mainloop_wait(ml);
        }
        pa_threaded_mainloop_unlock(ml);
        if (failed) {
            fprintf(stderr, "[sys] no PulseAudio/PipeWire sound server\n");
            close();
            failed = true;
        }
        return ready;
    }
    void close() {
        if (ml) pa_threaded_mainloop_stop(ml);
        if (ctx) { pa_context_disconnect(ctx); pa_context_unref(ctx); }
        if (ml) pa_threaded_mainloop_free(ml);
        ml = nullptr;
        ctx = nullptr;
        ready = false;
    }
    void wait(pa_operation* o) {
        if (!o) return;
        while (pa_operation_get_state(o) == PA_OPERATION_RUNNING) pa_threaded_mainloop_wait(ml);
        pa_operation_unref(o);
    }
    static void signal(pa_context*, int, void* d) { pa_threaded_mainloop_signal(((Pulse*)d)->ml, 0); }
};
Pulse gPulse;

struct Collect { Pulse* p; Audio* a; bool sinks; };
void serverCb(pa_context*, const pa_server_info* i, void* d) {
    auto* p = (Pulse*)d;
    if (i) {
        p->defSink = i->default_sink_name ? i->default_sink_name : "";
        p->defSource = i->default_source_name ? i->default_source_name : "";
    }
    pa_threaded_mainloop_signal(p->ml, 0);
}
void sinkCb(pa_context*, const pa_sink_info* i, int eol, void* d) {
    auto* c = (Collect*)d;
    if (eol || !i) { pa_threaded_mainloop_signal(c->p->ml, 0); return; }
    bool def = c->p->defSink == i->name;
    AudioDev dev{i->name, i->description ? i->description : i->name, def};
    // which ALSA PCM: the server's properties, or the name we gave the sinks we opened
    auto prop = [&](const char* k) { const char* v = pa_proplist_gets(i->proplist, k); return v ? v : ""; };
    std::string card = prop("alsa.card"), pcmDev = prop("alsa.device");
    dev.alsaPath = prop("api.alsa.path");
    if (card.empty()) card = prop("api.alsa.card");
    if (pcmDev.empty()) pcmDev = prop("api.alsa.pcm.device");
    if (!card.empty() && !pcmDev.empty()) {
        dev.alsaCard = atoi(card.c_str());
        dev.alsaDevice = atoi(pcmDev.c_str());
    } else {
        sscanf(i->name, "sphere_alsa_%d_%d", &dev.alsaCard, &dev.alsaDevice);
    }
    c->a->outputs.push_back(dev);
    c->p->channels[i->name] = i->volume.channels;
    if (def) {
        c->a->volume = (float)pa_cvolume_avg(&i->volume) / PA_VOLUME_NORM;
        c->a->muted = i->mute;
    }
}
void sourceCb(pa_context*, const pa_source_info* i, int eol, void* d) {
    auto* c = (Collect*)d;
    if (eol || !i) { pa_threaded_mainloop_signal(c->p->ml, 0); return; }
    if (i->monitor_of_sink != PA_INVALID_INDEX) return;   // "Monitor of ..." loopbacks
    bool def = c->p->defSource == i->name;
    AudioDev dev{i->name, i->description ? i->description : i->name, def};
    auto prop = [&](const char* k) { const char* v = pa_proplist_gets(i->proplist, k); return v ? v : ""; };
    std::string card = prop("alsa.card"), pcmDev = prop("alsa.device");
    dev.alsaPath = prop("api.alsa.path");
    if (card.empty()) card = prop("api.alsa.card");
    if (pcmDev.empty()) pcmDev = prop("api.alsa.pcm.device");
    if (!card.empty() && !pcmDev.empty()) {
        dev.alsaCard = atoi(card.c_str());
        dev.alsaDevice = atoi(pcmDev.c_str());
    } else {
        sscanf(i->name, "sphere_alsa_in_%d_%d", &dev.alsaCard, &dev.alsaDevice);
    }
    c->a->inputs.push_back(dev);
    c->p->channels[i->name] = i->volume.channels;
    if (def) {
        c->a->inputVolume = (float)pa_cvolume_avg(&i->volume) / PA_VOLUME_NORM;
        c->a->inputMuted = i->mute;
    }
}
}  // namespace

// ---- ALSA: the hardware's playback devices
namespace {
bool endsWith(const std::string& s, const char* t) {
    size_t n = strlen(t);
    return s.size() >= n && s.compare(s.size() - n, n, t) == 0;
}
// the monitor's name from an HDMI / DisplayPort PCM's ELD (byte 4: its length, from byte 20)
std::string eldMonitor(snd_ctl_t* ctl, int dev) {
    snd_ctl_elem_id_t* id;
    snd_ctl_elem_info_t* info;
    snd_ctl_elem_value_t* val;
    snd_ctl_elem_id_alloca(&id);
    snd_ctl_elem_info_alloca(&info);
    snd_ctl_elem_value_alloca(&val);
    snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_PCM);
    snd_ctl_elem_id_set_name(id, "ELD");
    snd_ctl_elem_id_set_device(id, dev);
    snd_ctl_elem_info_set_id(info, id);
    if (snd_ctl_elem_info(ctl, info) < 0 || snd_ctl_elem_info_get_type(info) != SND_CTL_ELEM_TYPE_BYTES) return "";
    unsigned n = snd_ctl_elem_info_get_count(info);
    snd_ctl_elem_value_set_id(val, id);
    if (n < 21 || snd_ctl_elem_read(ctl, val) < 0) return "";
    const auto* b = (const unsigned char*)snd_ctl_elem_value_get_bytes(val);
    unsigned len = b[4] & 0x1f;
    std::string name;
    for (unsigned k = 0; k < len && 20 + k < n; k++)
        if (b[20 + k] >= 0x20 && b[20 + k] < 0x7f) name += (char)b[20 + k];
    while (!name.empty() && name.back() == ' ') name.pop_back();
    return name;
}

std::vector<AlsaOutput> readAlsa(bool capture) {
    std::vector<AlsaOutput> out;
    int card = -1;
    while (snd_card_next(&card) == 0 && card >= 0) {
        std::string hw = "hw:" + std::to_string(card);
        snd_ctl_t* ctl = nullptr;
        if (snd_ctl_open(&ctl, hw.c_str(), SND_CTL_NONBLOCK) < 0) continue;
        snd_ctl_card_info_t* ci;
        snd_ctl_card_info_alloca(&ci);
        if (snd_ctl_card_info(ctl, ci) < 0) { snd_ctl_close(ctl); continue; }
        std::string cardId = snd_ctl_card_info_get_id(ci), cardName = snd_ctl_card_info_get_name(ci);
        std::string driver = snd_ctl_card_info_get_driver(ci);
        // jacks: "HDMI/DP,pcm=3 Jack", "Headphone Jack"
        std::map<int, bool> hdmiJack;
        int headphones = -1, mic = -1;
        snd_ctl_elem_list_t* list;
        snd_ctl_elem_list_alloca(&list);
        if (snd_ctl_elem_list(ctl, list) == 0) {
            unsigned count = snd_ctl_elem_list_get_count(list);
            if (snd_ctl_elem_list_alloc_space(list, count) == 0 && snd_ctl_elem_list(ctl, list) == 0) {
                for (unsigned k = 0; k < snd_ctl_elem_list_get_used(list); k++) {
                    std::string nm = snd_ctl_elem_list_get_name(list, k);
                    if (!endsWith(nm, " Jack")) continue;
                    snd_ctl_elem_id_t* id;
                    snd_ctl_elem_value_t* val;
                    snd_ctl_elem_id_alloca(&id);
                    snd_ctl_elem_value_alloca(&val);
                    snd_ctl_elem_list_get_id(list, k, id);
                    snd_ctl_elem_value_set_id(val, id);
                    if (snd_ctl_elem_read(ctl, val) < 0) continue;
                    bool on = snd_ctl_elem_value_get_boolean(val, 0);
                    int pcm = -1;
                    if (sscanf(nm.c_str(), "HDMI/DP,pcm=%d", &pcm) == 1) hdmiJack[pcm] = on;
                    else if (nm.find("Headphone") != std::string::npos) headphones = on;
                    else if (nm.find("Mic") != std::string::npos && nm.find("Phantom") == std::string::npos)
                        mic = std::max(mic, (int)on);   // "Mic Jack", "Headset Mic Jack"
                }
                snd_ctl_elem_list_free_space(list);
            }
        }
        int dev = -1;
        while (snd_ctl_pcm_next_device(ctl, &dev) == 0 && dev >= 0) {
            snd_pcm_info_t* pi;
            snd_pcm_info_alloca(&pi);
            snd_pcm_info_set_device(pi, dev);
            snd_pcm_info_set_subdevice(pi, 0);
            snd_pcm_info_set_stream(pi, capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK);
            if (snd_ctl_pcm_info(ctl, pi) < 0) continue;   // the other direction only
            std::string pid = snd_pcm_info_get_id(pi), pname = snd_pcm_info_get_name(pi);
            if (auto p = pid.find(" (*)"); p != std::string::npos) pid.erase(p);
            if (pid.find("Deepbuffer") != std::string::npos) continue;   // the same speakers, a low-power path
            AlsaOutput o;
            o.card = card;
            o.device = dev;
            o.capture = capture;
            o.pcm = "hw:CARD=" + cardId + ",DEV=" + std::to_string(dev);
            if (capture) {
                if (pid.find("DMIC16k") != std::string::npos) continue;   // the same microphones at 16 kHz
                if (pid.find("DMIC") != std::string::npos) {
                    o.kind = AlsaOutput::BuiltInMic;
                    o.name = N_("Built-in Microphone");   // English (also the sound server's name); shown through tr()
                } else if (driver == "USB-Audio") {
                    o.kind = AlsaOutput::Usb;
                    o.name = cardName;
                    if (dev > 0) o.name += " " + std::to_string(dev + 1);
                } else if (pid.find("HDMI") != std::string::npos) {
                    continue;
                } else if (pid.find("Analog") != std::string::npos || pid.find("ALC") != std::string::npos) {
                    o.kind = AlsaOutput::MicJack;
                    o.name = N_("External Microphone");   // the mic / headset jack
                    if (mic >= 0) o.plugged = mic > 0;
                } else {
                    o.name = pname.empty() ? pid : pname;
                    o.detail = cardName;
                }
                out.push_back(o);
                continue;
            }
            bool hdmi = pid.find("HDMI") != std::string::npos || pname.find("HDMI") != std::string::npos ||
                        pid.find("DisplayPort") != std::string::npos || hdmiJack.count(dev);
            if (hdmi) {
                o.kind = AlsaOutput::Hdmi;
                o.name = !pname.empty() && pname != pid ? pname : pid;   // "HDMI 1"
                if (hdmiJack.count(dev)) o.plugged = hdmiJack[dev];
                o.detail = o.plugged ? eldMonitor(ctl, dev) : "";
            } else if (driver == "USB-Audio") {
                o.kind = AlsaOutput::Usb;
                o.name = cardName;
                if (dev > 0) o.name += " " + std::to_string(dev + 1);
            } else if (pid.find("Analog") != std::string::npos || pid.find("ALC") != std::string::npos ||
                       pid.find("Speaker") != std::string::npos || pid.find("Headphone") != std::string::npos) {
                o.kind = headphones > 0 ? AlsaOutput::Headphones : AlsaOutput::Speaker;
                o.name = headphones > 0 ? N_("Headphones") : N_("Speakers");   // English; shown through tr()
            } else {
                o.name = pname.empty() ? pid : pname;
                o.detail = cardName;
            }
            out.push_back(o);
        }
        snd_ctl_close(ctl);
    }
    return out;
}

// the module-alsa-sink / -source instances we loaded (found again on each pick)
struct ModQuery { pa_threaded_mainloop* ml; std::set<uint32_t>* mods; bool capture; };
void moduleCb(pa_context*, const pa_module_info* i, int eol, void* d) {
    auto* q = (ModQuery*)d;
    if (eol || !i) { pa_threaded_mainloop_signal(q->ml, 0); return; }
    const char* mod = q->capture ? "module-alsa-source" : "module-alsa-sink";
    const char* tag = q->capture ? "source_name=sphere_alsa_in_" : "sink_name=sphere_alsa_";
    if (i->name && !strcmp(i->name, mod) && i->argument && strstr(i->argument, tag)) q->mods->insert(i->index);
}
void loadedCb(pa_context*, uint32_t idx, void* d) {
    auto* p = (std::pair<pa_threaded_mainloop*, uint32_t*>*)d;
    *p->second = idx;
    pa_threaded_mainloop_signal(p->first, 0);
}
}  // namespace

// A device Velocity OS opened itself (module-alsa-sink on the raw PCM, when the sound server has no
// devices of its own) has no hardware mixer behind its volume: the sink's volume is software only, so
// the card's own controls would keep the sound down however high the slider goes (an HDA headphone
// output left at -28 dB). The controls on the way to this output go to 0 dB (never above) and on; the
// other analog output's switch goes off (as auto-mute would). Returns how many dB louder the path got.
// dry: only says what it would do (velocity-audio-probe).
static void pulseVolume(bool sink, float v);
float alsaHardwareGain(const AlsaOutput& o, bool dry) {
    if (o.card < 0 || o.kind == AlsaOutput::Hdmi) return 0;
    snd_mixer_t* m = nullptr;
    if (snd_mixer_open(&m, 0) < 0) return 0;
    std::string hw = "hw:" + std::to_string(o.card);
    if (snd_mixer_attach(m, hw.c_str()) < 0 || snd_mixer_selem_register(m, nullptr, nullptr) < 0 ||
        snd_mixer_load(m) < 0) {
        snd_mixer_close(m);
        return 0;
    }
    const bool hp = o.kind == AlsaOutput::Headphones, spk = o.kind == AlsaOutput::Speaker;
    float gained = 0;
    for (snd_mixer_elem_t* e = snd_mixer_first_elem(m); e; e = snd_mixer_elem_next(e)) {
        if (!snd_mixer_selem_is_active(e) || snd_mixer_selem_get_index(e) != 0) continue;
        const std::string n = snd_mixer_selem_get_name(e);
        // 1: on this output's path, 2: the other analog output
        int role = n == "Master" || n == "PCM" || n == "Front" ? 1
                 : n == "Headphone" ? (hp ? 1 : spk ? 2 : 0)
                 : n == "Speaker" || n == "Bass Speaker" ? (spk ? 1 : hp ? 2 : 0) : 0;
        if (!role) continue;
        if (role == 2) {
            if (snd_mixer_selem_has_playback_switch(e)) {
                if (dry) fprintf(stderr, "[audio] %s: switch off\n", n.c_str());
                else snd_mixer_selem_set_playback_switch_all(e, 0);
            }
            continue;
        }
        if (snd_mixer_selem_has_playback_volume(e)) {
            long lo = 0, hi = 0, before = 0, after = 0;
            bool db = snd_mixer_selem_get_playback_dB_range(e, &lo, &hi) == 0 && hi > lo &&
                      snd_mixer_selem_get_playback_dB(e, SND_MIXER_SCHN_FRONT_LEFT, &before) == 0;
            if (db) {
                long target = lo <= 0 && hi >= 0 ? 0 : hi < 0 ? hi : lo;   // 0 dB, else the nearest to it
                if (dry) {
                    fprintf(stderr, "[audio] %s: %.2f dB -> %.2f dB\n", n.c_str(), before / 100.f, target / 100.f);
                    after = target;
                } else {
                    snd_mixer_selem_set_playback_dB_all(e, target, -1);
                    snd_mixer_selem_get_playback_dB(e, SND_MIXER_SCHN_FRONT_LEFT, &after);
                }
                gained += (after - before) / 100.f;
            } else {   // no dB scale: the top of the range
                long vlo = 0, vhi = 0;
                snd_mixer_selem_get_playback_volume_range(e, &vlo, &vhi);
                if (dry) fprintf(stderr, "[audio] %s: (no dB) -> %ld\n", n.c_str(), vhi);
                else snd_mixer_selem_set_playback_volume_all(e, vhi);
            }
        }
        if (snd_mixer_selem_has_playback_switch(e)) {
            if (dry) fprintf(stderr, "[audio] %s: switch on\n", n.c_str());
            else snd_mixer_selem_set_playback_switch_all(e, 1);
        }
    }
    snd_mixer_close(m);
    return gained;
}

// headless tests: VELOCITY_FAKE_VOLUME=1.5 pretends a sound server at that volume (the real one is never touched)
static float fakeVolume() {
    static float v = [] {
        const char* e = getenv("VELOCITY_FAKE_VOLUME");
        return e && *e ? (float)atof(e) : -1.f;
    }();
    return v;
}

void refreshAudio() {
    if (fakeVolume() >= 0) {
        if (!gAudio.ok) {
            gAudio.ok = true;
            gAudio.volume = fakeVolume();
            gAudio.inputVolume = 0.5f;
        }
        return;
    }
    Audio a;
    a.alsa = readAlsa(false);
    a.alsaIn = readAlsa(true);
    if (gPulse.connect()) {
        pa_threaded_mainloop_lock(gPulse.ml);
        gPulse.wait(pa_context_get_server_info(gPulse.ctx, serverCb, &gPulse));
        Collect c{&gPulse, &a, true};
        gPulse.wait(pa_context_get_sink_info_list(gPulse.ctx, sinkCb, &c));
        gPulse.wait(pa_context_get_source_info_list(gPulse.ctx, sourceCb, &c));
        pa_threaded_mainloop_unlock(gPulse.ml);
        a.ok = true;
    }
    for (auto& o : a.alsa)
        for (auto& d : a.outputs)
            if ((d.alsaCard == o.card && d.alsaDevice == o.device) || (!d.alsaPath.empty() && d.alsaPath == o.pcm)) {
                if (o.sink.empty() || d.isDefault) o.sink = d.name;
                o.active = o.active || d.isDefault;
            }
    for (auto& o : a.alsaIn)
        for (auto& d : a.inputs)
            if ((d.alsaCard == o.card && d.alsaDevice == o.device) || (!d.alsaPath.empty() && d.alsaPath == o.pcm)) {
                if (o.sink.empty() || d.isDefault) o.sink = d.name;
                o.active = o.active || d.isDefault;
            }
    gAudio = a;
    // our own ALSA sink plays: the card's hardware path at 0 dB (again when headphones go in or out)
    static std::string gained;
    for (auto& o : a.alsa) {
        if (!o.active || o.sink.rfind("sphere_alsa_", 0) != 0) continue;
        std::string key = o.pcm + "#" + std::to_string((int)o.kind);
        if (key == gained) break;
        gained = key;
        float db = alsaHardwareGain(o, false);
        // as loud as before right now: the software volume takes back what the hardware gained,
        // and the slider has the whole range above it
        if (db > 0.5f && a.volume > 0) {
            double cur = pa_sw_volume_to_dB((pa_volume_t)std::lround(a.volume * PA_VOLUME_NORM));
            float v = (float)pa_sw_volume_from_dB(cur - db) / PA_VOLUME_NORM;
            fprintf(stderr, "[audio] %s: hardware +%.1f dB, volume %.0f%% -> %.0f%%\n", o.name.c_str(), db,
                    a.volume * 100, v * 100);
            pulseVolume(true, v);
        }
        break;
    }
}

static void pulseVolume(bool sink, float v) {
    if (fakeVolume() >= 0) {
        (sink ? gAudio.volume : gAudio.inputVolume) = std::clamp(v, 0.f, sink ? 2.f : 1.f);
        return;
    }
    if (!gPulse.connect()) return;
    const std::string& n = sink ? gPulse.defSink : gPulse.defSource;
    if (n.empty()) return;
    pa_cvolume cv;
    int ch = gPulse.channels.count(n) ? gPulse.channels[n] : 2;
    v = std::clamp(v, 0.f, sink ? 2.f : 1.f);   // output: up to 200% (callers keep to 100% unless the user allows more)
    pa_cvolume_set(&cv, ch > 0 ? ch : 2, (pa_volume_t)std::lround(v * PA_VOLUME_NORM));
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(sink ? pa_context_set_sink_volume_by_name(gPulse.ctx, n.c_str(), &cv, Pulse::signal, &gPulse)
                     : pa_context_set_source_volume_by_name(gPulse.ctx, n.c_str(), &cv, Pulse::signal, &gPulse));
    pa_threaded_mainloop_unlock(gPulse.ml);
    (sink ? gAudio.volume : gAudio.inputVolume) = v;
}
static void pulseMute(bool sink, bool m) {
    if (fakeVolume() >= 0) {
        (sink ? gAudio.muted : gAudio.inputMuted) = m;
        return;
    }
    if (!gPulse.connect()) return;
    const std::string& n = sink ? gPulse.defSink : gPulse.defSource;
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(sink ? pa_context_set_sink_mute_by_name(gPulse.ctx, n.c_str(), m, Pulse::signal, &gPulse)
                     : pa_context_set_source_mute_by_name(gPulse.ctx, n.c_str(), m, Pulse::signal, &gPulse));
    pa_threaded_mainloop_unlock(gPulse.ml);
    (sink ? gAudio.muted : gAudio.inputMuted) = m;
}
void setVolume(float v) {
    if (gAudio.muted && v > 0) pulseMute(true, false);
    pulseVolume(true, v);
}
void setMuted(bool m) { pulseMute(true, m); }
void setInputVolume(float v) { pulseVolume(false, v); }
void setInputMuted(bool m) { pulseMute(false, m); }
static void pulseDefault(bool sink, const std::string& name) {
    if (!gPulse.connect()) return;
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(sink ? pa_context_set_default_sink(gPulse.ctx, name.c_str(), Pulse::signal, &gPulse)
                     : pa_context_set_default_source(gPulse.ctx, name.c_str(), Pulse::signal, &gPulse));
    pa_threaded_mainloop_unlock(gPulse.ml);
    refreshAudio();
}
void setDefaultOutput(const std::string& n) { pulseDefault(true, n); }

// the module-alsa-sink (capture: -source) instances we loaded but `keep`'s
static void closeOurDevices(bool capture, const std::string& keep) {
    std::set<uint32_t> mods;
    ModQuery q{gPulse.ml, &mods, capture};
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(pa_context_get_module_info_list(gPulse.ctx, moduleCb, &q));
    pa_threaded_mainloop_unlock(gPulse.ml);
    // the kept one's module: its argument names the sink
    for (uint32_t m : mods) {
        bool isKeep = false;
        if (!keep.empty()) {
            struct K { pa_threaded_mainloop* ml; std::string keep; bool* yes; } k{gPulse.ml,
                (capture ? "source_name=" : "sink_name=") + keep, &isKeep};
            pa_threaded_mainloop_lock(gPulse.ml);
            gPulse.wait(pa_context_get_module_info(gPulse.ctx, m,
                                                   [](pa_context*, const pa_module_info* i, int eol, void* d) {
                auto* k = (K*)d;
                if (!eol && i && i->argument) {
                    std::string a = i->argument;
                    size_t p = a.find(k->keep);
                    *k->yes = p != std::string::npos &&
                        (p + k->keep.size() == a.size() || a[p + k->keep.size()] == ' ');
                }
                pa_threaded_mainloop_signal(k->ml, 0);
            }, &k));
            pa_threaded_mainloop_unlock(gPulse.ml);
        }
        if (isKeep) continue;
        pa_threaded_mainloop_lock(gPulse.ml);
        gPulse.wait(pa_context_unload_module(gPulse.ctx, m, Pulse::signal, &gPulse));
        pa_threaded_mainloop_unlock(gPulse.ml);
    }
}

bool setAlsaOutput(const AlsaOutput& o, std::string* error) {
    if (!gPulse.connect()) {
        if (error) *error = tr("No sound server (PipeWire or PulseAudio) is running");
        return false;
    }
    if (!o.sink.empty()) {   // the server has it open already
        pulseDefault(true, o.sink);
        closeOurDevices(false, o.sink);
        refreshAudio();
        return true;
    }
    std::string sink = "sphere_alsa_" + std::to_string(o.card) + "_" + std::to_string(o.device);
    std::string desc = o.detail.empty() || o.kind != AlsaOutput::Hdmi ? o.name : o.name + " (" + o.detail + ")";
    for (char& c : desc)
        if (c == '"' || c == '\'' || c == '\\') c = ' ';
    std::string args = "device=" + o.pcm + " sink_name=" + sink + " sink_properties='device.description=\"" + desc +
                       "\" device.icon_name=" + (o.kind == AlsaOutput::Hdmi ? "video-display" : "audio-speakers") + "'";
    uint32_t idx = PA_INVALID_INDEX;
    std::pair<pa_threaded_mainloop*, uint32_t*> q{gPulse.ml, &idx};
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(pa_context_load_module(gPulse.ctx, "module-alsa-sink", args.c_str(), loadedCb, &q));
    pa_threaded_mainloop_unlock(gPulse.ml);
    if (idx == PA_INVALID_INDEX) {
        if (error) *error = trf("Couldn't open %1 (%2). Another app may be using it.", tr(o.name), o.pcm);
        return false;
    }
    // the new sink shows up a moment later
    for (int k = 0; k < 20; k++) {
        refreshAudio();
        bool there = std::any_of(gAudio.outputs.begin(), gAudio.outputs.end(), [&](const AudioDev& d) {
            return d.name == sink;
        });
        if (there) break;
        usleep(25000);
    }
    pulseDefault(true, sink);
    closeOurDevices(false, sink);
    refreshAudio();
    return true;
}

void restoreAlsaOutput(const std::string& pcm) {
    if (pcm.empty() || !gAudio.ok) return;
    bool realDefault = false;
    for (auto& d : gAudio.outputs)
        if (d.isDefault && d.name != "auto_null") realDefault = true;
    if (realDefault) return;
    for (auto& o : gAudio.alsa)
        if (o.pcm == pcm && o.sink.empty() && o.plugged) setAlsaOutput(o);
}
void setDefaultInput(const std::string& n) { pulseDefault(false, n); }

bool setAlsaInput(const AlsaInput& in, std::string* error) {
    if (!gPulse.connect()) {
        if (error) *error = tr("No sound server (PipeWire or PulseAudio) is running");
        return false;
    }
    if (!in.sink.empty()) {   // the server has it open already
        pulseDefault(false, in.sink);
        closeOurDevices(true, in.sink);
        refreshAudio();
        return true;
    }
    std::string src = "sphere_alsa_in_" + std::to_string(in.card) + "_" + std::to_string(in.device);
    std::string desc = in.name;
    for (char& c : desc)
        if (c == '"' || c == '\'' || c == '\\') c = ' ';
    std::string args = "device=" + in.pcm + " source_name=" + src + " source_properties='device.description=\"" + desc +
                       "\" device.icon_name=audio-input-microphone'";
    uint32_t idx = PA_INVALID_INDEX;
    std::pair<pa_threaded_mainloop*, uint32_t*> q{gPulse.ml, &idx};
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(pa_context_load_module(gPulse.ctx, "module-alsa-source", args.c_str(), loadedCb, &q));
    pa_threaded_mainloop_unlock(gPulse.ml);
    if (idx == PA_INVALID_INDEX) {
        if (error) *error = trf("Couldn't open %1 (%2). Another app may be using it.", tr(in.name), in.pcm);
        return false;
    }
    for (int k = 0; k < 20; k++) {   // the new source shows up a moment later
        refreshAudio();
        bool there = std::any_of(gAudio.inputs.begin(), gAudio.inputs.end(), [&](const AudioDev& d) {
            return d.name == src;
        });
        if (there) break;
        usleep(25000);
    }
    pulseDefault(false, src);
    closeOurDevices(true, src);
    refreshAudio();
    return true;
}

void restoreAlsaInput(const std::string& pcm) {
    if (pcm.empty() || !gAudio.ok) return;
    for (auto& d : gAudio.inputs)
        if (d.isDefault && d.name != "auto_null.monitor") return;   // a real input is the default already
    for (auto& i : gAudio.alsaIn)
        if (i.pcm == pcm && i.sink.empty() && i.plugged) setAlsaInput(i);
}

} // namespace sphere::sys
