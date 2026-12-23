// velocity-mediadevices: the Cameras & Capture tab. The V4L2 nodes (/dev/video*) grouped by the device
// they belong to (a webcam has a capture node and a metadata one; Intel's IPU has dozens), told apart as
// cameras, capture cards (HDMI / analogue grabbers, TV tuners) and virtual ones (v4l2loopback), each
// with its maker, what it can capture (formats, sizes, frame rates), its inputs and controls.
#include "devices.h"
#include "hw.h"

#include "../camera/capture.h"
#include "sphere/i18n.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <map>

namespace mdev {

using namespace hw;

namespace {

int xioctl(int fd, unsigned long req, void* arg) {
    int r;
    do r = ioctl(fd, req, arg);
    while (r < 0 && errno == EINTR);
    return r;
}

struct Node {
    std::string name, dev;       // "video0", "/dev/video0"
    int index = 0;
    std::string title;           // sysfs name
    std::string card, driver, bus;
    unsigned version = 0, caps = 0;
    bool opened = false;
    bool capture() const {
        return (caps & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_CAPTURE_MPLANE)) && !(caps & V4L2_CAP_VIDEO_M2M) &&
               !(caps & V4L2_CAP_VIDEO_M2M_MPLANE);
    }
};

struct Phys {
    std::string key, path;       // the USB device / PCI function / platform device
    Bus bus;
    std::vector<Node> nodes;
    std::vector<std::string> subdevs;   // v4l-subdevN names (a MIPI camera's sensor among them)
    const Node* main() const {
        for (const auto& n : nodes)
            if (n.capture()) return &n;
        return nodes.empty() ? nullptr : &nodes[0];
    }
};

std::string physOf(const std::string& sysNode) {
    std::string p = realPath(sysNode + "/device");
    if (p.empty()) return realPath(sysNode);
    if (exists(p + "/bInterfaceNumber")) p = p.substr(0, p.rfind('/'));   // a USB interface: its device
    return p;
}

std::vector<Phys> physical() {
    std::vector<Phys> v;
    std::map<std::string, size_t> at;
    const std::string cls = "/sys/class/video4linux/";
    auto entries = listDir(cls);
    std::sort(entries.begin(), entries.end(), [](const std::string& a, const std::string& b) {
        auto numOf = [](const std::string& s) {
            size_t i = s.find_first_of("0123456789");
            return i == std::string::npos ? 0 : atoi(s.c_str() + i);
        };
        // the video nodes first (they make the groups), then the sub-devices
        std::string pa = a.substr(0, a.find_first_of("0123456789")), pb = b.substr(0, b.find_first_of("0123456789"));
        return pa != pb ? pa > pb : numOf(a) < numOf(b);
    });
    for (const auto& e : entries) {
        std::string phys = physOf(cls + e);
        auto it = at.find(phys);
        if (it == at.end()) {
            if (e.rfind("video", 0) != 0) continue;   // a sub-device of something with no video node of its own
            it = at.emplace(phys, v.size()).first;
            Phys p;
            p.key = "video:" + phys;
            p.path = phys;
            p.bus = busOf(phys);
            v.push_back(p);
        }
        Phys& p = v[it->second];
        if (e.rfind("v4l-subdev", 0) == 0) {
            p.subdevs.push_back(e);
            continue;
        }
        if (e.rfind("video", 0) != 0) continue;
        Node n;
        n.name = e;
        n.dev = "/dev/" + e;
        n.title = readFile(cls + e + "/name");
        n.index = atoi(readFile(cls + e + "/index").c_str());
        int fd = open(n.dev.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            v4l2_capability cap{};
            if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
                n.opened = true;
                n.card = (const char*)cap.card;
                n.driver = (const char*)cap.driver;
                n.bus = (const char*)cap.bus_info;
                n.version = cap.version;
                n.caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
            }
            close(fd);
        }
        p.nodes.push_back(n);
    }
    // the sensors of MIPI cameras hang off I²C, not the image processor: give each to the processor
    // (on these machines there is one)
    std::vector<std::string> sensors;
    for (const auto& e : entries)
        if (e.rfind("v4l-subdev", 0) == 0 && realPath(cls + e + "/device").find("/i2c-") != std::string::npos)
            sensors.push_back(e);
    for (auto& p : v)
        if (p.main() && (p.main()->driver.find("ipu") != std::string::npos || p.main()->title.find("IPU") != std::string::npos))
            for (const auto& s : sensors)
                if (std::find(p.subdevs.begin(), p.subdevs.end(), s) == p.subdevs.end()) p.subdevs.push_back(s);
    // drop groups that only had sub-devices
    v.erase(std::remove_if(v.begin(), v.end(), [](const Phys& p) { return p.nodes.empty(); }), v.end());
    return v;
}

bool isIpu(const Phys& p) {
    const Node* m = p.main();
    if (!m) return false;
    std::string d = m->driver + " " + p.bus.driver;
    return d.find("ipu") != std::string::npos || d.find("cio2") != std::string::npos ||
           m->title.find("IPU") != std::string::npos;
}

// the image sensor behind a MIPI camera: "OmniVision", "OV08X40"
bool sensorOf(const Phys& p, std::string& brand, std::string& model) {
    for (const auto& s : p.subdevs) {
        std::string name = readFile("/sys/class/video4linux/" + s + "/name");
        if (name.find("IPU") != std::string::npos || name.find("CSI") != std::string::npos ||
            realPath("/sys/class/video4linux/" + s + "/device").find("/i2c-") == std::string::npos)
            continue;
        std::string chip = name.substr(0, name.find(' '));
        std::string low = chip;
        for (auto& c : low) c = (char)tolower((unsigned char)c);
        brand = low.rfind("ov", 0) == 0 || low.rfind("og", 0) == 0 || low.rfind("os", 0) == 0 ? "OmniVision"
              : low.rfind("imx", 0) == 0 ? "Sony" : low.rfind("s5k", 0) == 0 ? "Samsung"
              : low.rfind("hi", 0) == 0 ? "SK hynix" : low.rfind("hm", 0) == 0 ? "Himax"
              : low.rfind("gc", 0) == 0 ? "GalaxyCore" : low.rfind("ar", 0) == 0 || low.rfind("mt9", 0) == 0 ? "onsemi"
              : "";
        for (auto& c : chip) c = (char)toupper((unsigned char)c);
        model = chip;
        return true;
    }
    return false;
}

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

enum Kind { KCamera, KMipi, KCapture, KVirtual, KOther };
Kind kindOf(const Phys& p) {
    const Node* m = p.main();
    if (!m) return KOther;
    if (isIpu(p)) return KMipi;
    std::string drv = lower(m->driver);
    if (p.bus.kind == Bus::Virtual || drv.find("loopback") != std::string::npos || drv == "vivid" ||
        drv == "vicodec" || drv == "vim2m" || drv == "vimc")
        return KVirtual;
    if (!m->capture()) return KOther;
    if (m->caps & (V4L2_CAP_TUNER | V4L2_CAP_RADIO)) return KCapture;
    for (const char* d : {"em28xx", "cx231xx", "cx23885", "cx88", "cx18", "ivtv", "saa7134", "saa7164", "bttv",
                          "stk1160", "usbtv", "hdpvr", "go7007", "tc358743", "tw686x", "tw5864", "solo6x10",
                          "pvrusb2", "au0828", "dt3155", "cobalt", "magewell", "smi2021"})
        if (drv.find(d) != std::string::npos) return KCapture;
    std::string text = lower(m->card + " " + p.bus.manufacturer + " " + p.bus.product + " " + p.bus.vendorDb + " " +
                             p.bus.productDb);
    for (const char* w : {"capture", "hdmi", "cam link", "camlink", "grabber", "game", "elgato", "avermedia",
                          "magewell", "ezcap", "dvi", "sdi", "hauppauge", "macrosilicon", "usb video", "video capture",
                          "easycap", "tv tuner", "live gamer", "razer ripsaw", "pengo", "genki", "shadowcast"})
        if (text.find(w) != std::string::npos) return KCapture;
    if (p.bus.kind == Bus::Pci) return KCapture;   // a PCI(e) card that captures video that isn't the IPU
    return KCamera;
}

std::string fourcc(uint32_t f) {
    std::string s;
    for (int i = 0; i < 4; i++) {
        char c = (char)((f >> (8 * i)) & 0xff);
        if (c != ' ') s += c;
    }
    return s;
}

std::string fps(const v4l2_fract& f) {   // a frame interval -> "30 fps"
    if (!f.numerator) return "";
    return num((double)f.denominator / f.numerator, 2) + " fps";
}

// the fastest frame rate at a size ("" if the driver doesn't say)
std::string bestRate(int fd, uint32_t fmt, uint32_t w, uint32_t h) {
    v4l2_frmivalenum iv{};
    iv.pixel_format = fmt;
    iv.width = w;
    iv.height = h;
    double best = 0;
    for (iv.index = 0; xioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &iv) == 0; iv.index++) {
        const v4l2_fract& f = iv.type == V4L2_FRMIVAL_TYPE_DISCRETE ? iv.discrete : iv.stepwise.min;
        if (f.numerator) best = std::max(best, (double)f.denominator / f.numerator);
        if (iv.type != V4L2_FRMIVAL_TYPE_DISCRETE) break;
    }
    return best > 0 ? num(best, 2) : "";
}

std::vector<Row> formats(int fd, uint32_t bufType) {
    std::vector<Row> rows;
    v4l2_fmtdesc fd_{};
    fd_.type = bufType;
    for (fd_.index = 0; xioctl(fd, VIDIOC_ENUM_FMT, &fd_) == 0 && fd_.index < 40; fd_.index++) {
        std::string desc = (const char*)fd_.description;
        std::vector<std::pair<uint64_t, std::string>> sizes;
        v4l2_frmsizeenum fs{};
        fs.pixel_format = fd_.pixelformat;
        for (fs.index = 0; xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) == 0 && fs.index < 64; fs.index++) {
            if (fs.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
                std::string r = bestRate(fd, fd_.pixelformat, fs.discrete.width, fs.discrete.height);
                std::string s = std::to_string(fs.discrete.width) + "×" + std::to_string(fs.discrete.height);
                if (!r.empty()) s += " @ " + r;
                sizes.push_back({(uint64_t)fs.discrete.width * fs.discrete.height, s});
            } else {
                auto& sw = fs.stepwise;
                std::string s = std::to_string(sw.min_width) + "×" + std::to_string(sw.min_height) + " – " +
                                std::to_string(sw.max_width) + "×" + std::to_string(sw.max_height);
                std::string r = bestRate(fd, fd_.pixelformat, sw.max_width, sw.max_height);
                if (!r.empty()) s += " @ " + r;
                sizes.push_back({(uint64_t)sw.max_width * sw.max_height, s});
                break;
            }
        }
        // largest first: what the device is bought for
        std::stable_sort(sizes.begin(), sizes.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::vector<std::string> ss;
        for (auto& s : sizes) ss.push_back(s.second);
        std::string v = fourcc(fd_.pixelformat);
        if (fd_.flags & V4L2_FMT_FLAG_COMPRESSED) v += " · " + tr("compressed");
        if (!ss.empty()) v += "\n" + join(ss, ",  ");
        rows.push_back({desc, v});
    }
    return rows;
}

std::string capsText(unsigned c) {
    std::vector<std::string> k;
    if (c & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_CAPTURE_MPLANE)) k.push_back(tr("Video Capture"));
    if (c & (V4L2_CAP_VIDEO_OUTPUT | V4L2_CAP_VIDEO_OUTPUT_MPLANE)) k.push_back(tr("Video Output"));
    if (c & (V4L2_CAP_VIDEO_M2M | V4L2_CAP_VIDEO_M2M_MPLANE)) k.push_back(tr("Memory-to-Memory"));
    if (c & V4L2_CAP_META_CAPTURE) k.push_back(tr("Metadata"));
    if (c & (V4L2_CAP_VBI_CAPTURE | V4L2_CAP_SLICED_VBI_CAPTURE)) k.push_back("VBI");
    if (c & V4L2_CAP_TUNER) k.push_back(tr("Tuner"));
    if (c & V4L2_CAP_AUDIO) k.push_back(tr("Audio"));
    if (c & V4L2_CAP_RADIO) k.push_back(tr("Radio"));
    if (c & V4L2_CAP_SDR_CAPTURE) k.push_back("SDR");
    if (c & V4L2_CAP_TOUCH) k.push_back(tr("Touch"));
    if (c & V4L2_CAP_STREAMING) k.push_back(tr("Streaming"));
    if (c & V4L2_CAP_READWRITE) k.push_back("read()");
    return join(k, " · ");
}

std::vector<Row> inputs(int fd) {
    std::vector<Row> rows;
    int cur = -1;
    xioctl(fd, VIDIOC_G_INPUT, &cur);
    v4l2_input in{};
    for (in.index = 0; xioctl(fd, VIDIOC_ENUMINPUT, &in) == 0 && in.index < 16; in.index++) {
        std::vector<std::string> p;
        p.push_back(in.type == V4L2_INPUT_TYPE_TUNER ? tr("Tuner") : in.type == V4L2_INPUT_TYPE_TOUCH ? tr("Touch")
                                                                                                    : tr("Camera / Video"));
        if (in.status & V4L2_IN_ST_NO_POWER) p.push_back(tr("no power"));
        else if (in.status & (V4L2_IN_ST_NO_SIGNAL | V4L2_IN_ST_NO_SYNC | V4L2_IN_ST_NO_H_LOCK))
            p.push_back(tr("no signal"));
        else if (in.status & V4L2_IN_ST_NO_COLOR) p.push_back(tr("no colour"));
        if (in.capabilities & V4L2_IN_CAP_DV_TIMINGS) p.push_back("HDMI / DV");
        if (in.std) p.push_back("PAL / NTSC / SECAM");
        Row r{(const char*)in.name, join(p, " · ")};
        if ((int)in.index == cur) r.badge = tr("Selected");
        rows.push_back(r);
    }
    // what an HDMI input sees now
    v4l2_dv_timings t{};
    if (xioctl(fd, VIDIOC_QUERY_DV_TIMINGS, &t) == 0 && t.type == V4L2_DV_BT_656_1120) {
        auto& bt = t.bt;
        double tot = (double)V4L2_DV_BT_FRAME_WIDTH(&bt) * V4L2_DV_BT_FRAME_HEIGHT(&bt);
        std::string hz = tot > 0 ? num(bt.pixelclock / tot, 2) + " Hz" : "";
        rows.push_back({tr("Signal"), std::to_string(bt.width) + "×" + std::to_string(bt.height) +
                                          (bt.interlaced ? "i" : "p") + (hz.empty() ? "" : " · " + hz)});
    } else if (errno == ENOLINK || errno == ENOLCK) {
        rows.push_back({tr("Signal"), tr("No signal")});
    }
    return rows;
}

std::string currentFormat(int fd, uint32_t bufType) {
    v4l2_format f{};
    f.type = bufType;
    if (xioctl(fd, VIDIOC_G_FMT, &f) != 0) return "";
    std::string s;
    if (bufType == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
        s = std::to_string(f.fmt.pix_mp.width) + "×" + std::to_string(f.fmt.pix_mp.height) + " · " +
            fourcc(f.fmt.pix_mp.pixelformat);
    else
        s = std::to_string(f.fmt.pix.width) + "×" + std::to_string(f.fmt.pix.height) + " · " + fourcc(f.fmt.pix.pixelformat);
    v4l2_streamparm sp{};
    sp.type = bufType;
    if (xioctl(fd, VIDIOC_G_PARM, &sp) == 0 && (sp.parm.capture.capability & V4L2_CAP_TIMEPERFRAME)) {
        std::string r = fps(sp.parm.capture.timeperframe);
        if (!r.empty()) s += " · " + r;
    }
    return s;
}

// the controls (brightness, exposure, focus...) as sliders, switches and menus that change them
std::vector<Row> controls(int fd, const std::string& dev) {
    std::vector<Row> rows;
    v4l2_queryctrl q{};
    q.id = V4L2_CTRL_FLAG_NEXT_CTRL;
    while (xioctl(fd, VIDIOC_QUERYCTRL, &q) == 0 && rows.size() < 60) {
        uint32_t id = q.id;
        q.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
        if (q.flags & V4L2_CTRL_FLAG_DISABLED) continue;
        if (q.type == V4L2_CTRL_TYPE_CTRL_CLASS) continue;
        if (q.type != V4L2_CTRL_TYPE_INTEGER && q.type != V4L2_CTRL_TYPE_BOOLEAN && q.type != V4L2_CTRL_TYPE_MENU &&
            q.type != V4L2_CTRL_TYPE_INTEGER_MENU)
            continue;
        v4l2_control c{};
        c.id = id;
        bool known = xioctl(fd, VIDIOC_G_CTRL, &c) == 0;
        Row r{(const char*)q.name, known ? std::to_string(c.value) : "—"};
        r.control = "v4l:" + dev + ":" + std::to_string(id);
        bool readOnly = q.flags & V4L2_CTRL_FLAG_READ_ONLY;
        r.enabled = known && !(q.flags & (V4L2_CTRL_FLAG_INACTIVE | V4L2_CTRL_FLAG_GRABBED));
        if (!known || readOnly) {
            r.kind = Row::Text;
        } else if (q.type == V4L2_CTRL_TYPE_BOOLEAN) {
            r.kind = Row::Toggle;
            r.on = c.value != 0;
            r.value.clear();
        } else if (q.type == V4L2_CTRL_TYPE_MENU || q.type == V4L2_CTRL_TYPE_INTEGER_MENU) {
            r.kind = Row::Choice;
            for (int i = q.minimum; i <= q.maximum && i - q.minimum < 64; i++) {
                v4l2_querymenu m{};
                m.id = id;
                m.index = (uint32_t)i;
                if (xioctl(fd, VIDIOC_QUERYMENU, &m) != 0) continue;
                r.options.push_back(q.type == V4L2_CTRL_TYPE_MENU ? std::string((const char*)m.name)
                                                                  : std::to_string(m.value));
                r.values.push_back(std::to_string(i));
                if (i == c.value) r.chosen = (int)r.values.size() - 1;
            }
            r.value.clear();
        } else if (q.maximum > q.minimum) {
            r.kind = Row::Slider;
            r.level = (float)(c.value - q.minimum) / (float)(q.maximum - q.minimum);
        }
        if (!r.enabled && r.kind != Row::Text) r.value = r.value.empty() ? tr("inactive") : r.value;
        rows.push_back(r);
    }
    if (!rows.empty())
        rows.push_back({"", tr("Changes apply at once and last until the device is unplugged."),
                        {{tr("Reset to Defaults"), "v4lreset:" + dev}}});
    return rows;
}

} // namespace

std::vector<Device> videoScan() {
    std::vector<Device> out;
    // VELOCITY_CAMERA_TEST=1: the Camera app's synthetic camera, to try the preview without a webcam
    if (cam::testMode()) {
        Device d;
        d.key = "video:test";
        d.name = tr("Test Camera");
        d.vendor = "Velocity OS";
        d.line = "VELOCITY_CAMERA_TEST";
        d.section = SVirtual;
        d.sym = "video";
        d.capturePath = "test:";
        d.captureName = d.name;
        out.push_back(d);
    }
    for (const auto& p : physical()) {
        const Node* m = p.main();
        if (!m) continue;
        Device d;
        d.key = p.key;
        Kind k = kindOf(p);
        std::string card = !m->card.empty() ? m->card : m->title;
        d.name = p.bus.model();
        d.vendor = p.bus.brand();
        if (d.name.empty()) d.name = card;
        switch (k) {
        case KMipi: {
            std::string brand, model;
            d.section = SCameras;
            d.sym = "camera.fill";
            if (sensorOf(p, brand, model)) {
                d.name = join({brand, model}, " ");
                d.vendor = brand;
            } else {
                d.name = tr("Built-in Camera");
            }
            std::string isp = p.bus.productDb.empty() ? "IPU" : marketing(p.bus.productDb);
            d.line = "MIPI · " + join({shortVendor(p.bus.vendorDb), isp}, " ");
            break;
        }
        case KCapture: d.section = SCapture; d.sym = "tv"; break;
        case KVirtual: d.section = SVirtual; d.sym = "video"; d.vendor = d.vendor.empty() ? m->driver : d.vendor; break;
        case KOther: d.section = SOther; d.sym = "video"; break;
        default: d.section = SCameras; d.sym = "web.camera"; break;
        }
        if (k != KMipi) {
            std::string con = p.bus.kind == Bus::Usb ? (p.bus.fixed ? tr("Built-in") + " · USB" : std::string("USB"))
                                                       : p.bus.connection();
            d.line = join({con, m->dev}, " · ");
            if (k != KOther) {
                d.capturePath = m->dev;
                d.captureName = card;
                d.captureBus = m->bus;
            }
        }
        out.push_back(d);
    }
    return out;
}

void videoDescribe(Device& d) {
    d.groups.clear();
    d.note.clear();
    if (d.key == "video:test") {
        d.groups.push_back({tr("Device"), "", {{tr("Kind"), tr("Synthetic test camera (VELOCITY_CAMERA_TEST)")},
                                               {tr("Formats"), "YUYV 4:2:2 · 1280×720 @ 30"}}});
        d.described = true;
        return;
    }
    Phys p;
    bool found = false;
    for (auto& q : physical())
        if (q.key == d.key) p = q, found = true;
    const Node* m = found ? p.main() : nullptr;
    if (!m) {
        d.note = tr("This device is no longer connected.");
        d.capturePath.clear();
        return;
    }
    Kind k = kindOf(p);
    const Bus& b = p.bus;

    Group g{tr("Device"), "", {}};
    std::string brand = b.brand(), model = b.model();
    std::string sb, sm;
    bool sensor = k == KMipi && sensorOf(p, sb, sm);
    if (k == KMipi) {
        if (sensor) {
            g.rows.push_back({tr("Sensor"), join({sb, sm}, " ")});
        }
        g.rows.push_back({tr("Image Processor"), join({shortVendor(b.vendorDb), marketing(b.productDb)}, " ")});
    } else {
        if (!brand.empty()) g.rows.push_back({tr("Brand"), brand});
        if (!model.empty()) g.rows.push_back({tr("Model"), model});
        if (b.kind == Bus::Usb) {
            std::string db = join({shortVendor(b.vendorDb), b.productDb}, " · ");
            if (!db.empty() && b.productDb != model) g.rows.push_back({tr("USB ID Name"), db});
        }
    }
    g.rows.push_back({tr("Kind"), k == KMipi ? tr("Built-in camera (MIPI CSI-2)") : k == KCapture ? tr("Capture card")
                                  : k == KVirtual ? tr("Virtual camera") : k == KOther ? tr("Video device")
                                  : tr("Camera")});
    if (!b.id().empty()) g.rows.push_back({tr("Vendor / Product ID"), b.id()});
    if (std::string con = b.connection(); !con.empty()) g.rows.push_back({tr("Connection"), con});
    if (!b.address.empty()) g.rows.push_back({tr("Bus Address"), b.address});
    if (!b.serial.empty()) g.rows.push_back({tr("Serial Number"), b.serial});
    if (!b.usbVersion.empty()) g.rows.push_back({tr("USB Version"), b.usbVersion});
    if (m->opened) {
        char ver[32];
        snprintf(ver, sizeof ver, "%u.%u.%u", (m->version >> 16) & 0xff, (m->version >> 8) & 0xff, m->version & 0xff);
        g.rows.push_back({tr("Driver"), m->driver + " " + ver});
        g.rows.push_back({tr("Name in V4L2"), m->card});
        if (!m->bus.empty()) g.rows.push_back({tr("Bus Info"), m->bus});
    } else {
        g.rows.push_back({tr("Driver"), b.driver});
    }
    d.groups.push_back(g);

    // the nodes (many alike: one line for them)
    Group ng{tr("Device Nodes"), "", {}};
    std::map<std::string, std::vector<std::string>> byCaps;
    std::vector<std::string> order;
    for (const auto& n : p.nodes) {
        std::string c = n.opened ? capsText(n.caps) : tr("can't be opened (no permission)");
        if (!byCaps.count(c)) order.push_back(c);
        byCaps[c].push_back(n.dev);
    }
    for (const auto& c : order) {
        auto& v = byCaps[c];
        std::string label = v.size() > 3 ? v.front() + " – " + v.back().substr(5) + "  (" + std::to_string(v.size()) + ")"
                                         : join(v, ", ");
        ng.rows.push_back({label, c});
    }
    if (!p.subdevs.empty()) {
        std::vector<std::string> names;
        for (const auto& s : p.subdevs) names.push_back(readFile("/sys/class/video4linux/" + s + "/name"));
        std::string label = p.subdevs.size() > 3 ? "/dev/" + p.subdevs.front() + " – " + p.subdevs.back() + "  (" +
                                                       std::to_string(p.subdevs.size()) + ")"
                                                 : "/dev/" + join(p.subdevs, ", /dev/");
        std::vector<std::string> shown(names.begin(), names.begin() + std::min<size_t>(names.size(), 8));
        ng.rows.push_back({label, tr("Sub-devices") + ": " + join(shown, ", ") + (names.size() > 8 ? ", …" : "")});
    }
    d.groups.push_back(ng);

    if (k == KMipi) {
        d.note = tr("This camera's sensor is connected straight to the processor's image unit (IPU). Apps use it "
                    "through libcamera and PipeWire; its raw nodes give no picture by themselves, so there is no "
                    "preview here.");
        d.described = true;
        return;
    }

    if (m->capture()) {
        int fd = open(m->dev.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            uint32_t bt = (m->caps & V4L2_CAP_VIDEO_CAPTURE) ? V4L2_BUF_TYPE_VIDEO_CAPTURE
                                                            : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            auto in = inputs(fd);
            if (!in.empty()) d.groups.push_back({tr("Inputs"), "", in});
            if (std::string cur = currentFormat(fd, bt); !cur.empty())
                d.groups.push_back({tr("Current Format"), "", {{m->dev, cur}}});
            auto f = formats(fd, bt);
            if (!f.empty()) d.groups.push_back({tr("Formats"), m->dev, f});
            auto c = controls(fd, m->dev);
            if (!c.empty()) d.groups.push_back({tr("Controls"), "", c});
            close(fd);
        } else {
            d.note = trf("%1 can't be opened: %2", m->dev, strerror(errno));
        }
    }

    // sound from the same device (a webcam's microphone, a capture card's HDMI audio)
    if (!p.path.empty()) {
        Group ag{tr("Audio"), "", {}};
        for (const auto& c : cards())
            if (!c.sysDevice.empty() && c.sysDevice.rfind(p.path + "/", 0) == 0)
                ag.rows.push_back({c.shortName, "hw:" + std::to_string(c.index) + " · " + c.id + " · " +
                                                    tr("see the Audio tab")});
        if (!ag.rows.empty()) d.groups.push_back(ag);
    }
    d.described = true;
}


// ------------------------------------------------------------------------------------- changes

namespace {
bool setControl(const std::string& dev, uint32_t id, float level, const std::string& choice, std::string& err) {
    int fd = open(dev.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        err = trf("%1 can't be opened: %2", dev, strerror(errno));
        return false;
    }
    v4l2_queryctrl q{};
    q.id = id;
    bool ok = xioctl(fd, VIDIOC_QUERYCTRL, &q) == 0;
    if (ok) {
        int32_t v;
        if (q.type == V4L2_CTRL_TYPE_BOOLEAN) v = level > 0.5f;
        else if (q.type == V4L2_CTRL_TYPE_MENU || q.type == V4L2_CTRL_TYPE_INTEGER_MENU) v = atoi(choice.c_str());
        else {
            double step = q.step > 0 ? q.step : 1;
            double raw = q.minimum + std::clamp(level, 0.f, 1.f) * (double)(q.maximum - q.minimum);
            v = (int32_t)(q.minimum + std::lround((raw - q.minimum) / step) * step);
            v = std::clamp(v, q.minimum, q.maximum);
        }
        v4l2_control c{id, v};
        ok = xioctl(fd, VIDIOC_S_CTRL, &c) == 0;
        if (!ok) err = trf("The device didn't take it: %1", strerror(errno));
    } else {
        err = tr("The device no longer has this control.");
    }
    close(fd);
    return ok;
}
} // namespace

std::string videoChange(const std::string& control, float level, const std::string& choice) {
    if (control.rfind("v4l:", 0) != 0) return "";
    size_t c = control.rfind(':');
    std::string dev = control.substr(4, c - 4);
    std::string err;
    return setControl(dev, (uint32_t)strtoul(control.c_str() + c + 1, nullptr, 10), level, choice, err) ? "ok" : err;
}

std::string videoRun(const std::string& action, std::string*) {
    if (action.rfind("v4lreset:", 0) != 0) return "";
    std::string dev = action.substr(9);
    int fd = open(dev.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return trf("%1 can't be opened: %2", dev, strerror(errno));
    // twice: a control that was inactive (manual exposure) may come alive once another (auto) is reset
    for (int pass = 0; pass < 2; pass++) {
        v4l2_queryctrl q{};
        q.id = V4L2_CTRL_FLAG_NEXT_CTRL;
        while (xioctl(fd, VIDIOC_QUERYCTRL, &q) == 0) {
            uint32_t id = q.id;
            q.id |= V4L2_CTRL_FLAG_NEXT_CTRL;
            if (q.flags & (V4L2_CTRL_FLAG_DISABLED | V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_INACTIVE)) continue;
            if (q.type != V4L2_CTRL_TYPE_INTEGER && q.type != V4L2_CTRL_TYPE_BOOLEAN && q.type != V4L2_CTRL_TYPE_MENU &&
                q.type != V4L2_CTRL_TYPE_INTEGER_MENU)
                continue;
            v4l2_control c{id, q.default_value};
            xioctl(fd, VIDIOC_S_CTRL, &c);
        }
    }
    close(fd);
    return "ok";
}

} // namespace mdev
