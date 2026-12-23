// velocity-mediadevices: small readers the three tabs share (sysfs, udev's database, the ID lists),
// and what a device's bus says about who made it.
#pragma once
#include <map>
#include <string>
#include <vector>

namespace mdev::hw {

std::string trim(std::string s);
std::string readFile(const std::string& path, size_t max = 1 << 20);   // trimmed, "" if unreadable
std::vector<std::string> listDir(const std::string& dir);              // sorted, without dot files
std::vector<std::string> lines(const std::string& text);
bool exists(const std::string& path);
std::string realPath(const std::string& path);
std::string linkName(const std::string& path);   // the last part of where a symlink points
std::map<std::string, std::string> udevProps(const std::string& id);   // /run/udev/data/<id>, its E: lines
std::string hex4(std::string s);                 // "0x8086", "8086" -> "8086"
std::string num(double v, int maxDecimals);      // 2.50 -> "2.5"
std::string join(const std::vector<std::string>& v, const std::string& sep);
std::string configHome();                        // $XDG_CONFIG_HOME, ~/.config
bool writeAtomic(const std::string& path, const std::string& text);   // makes the folders too
// runs a program (no shell) and waits: its standard output; status as waitpid gives it
std::string runProgram(const std::vector<std::string>& argv, int* status = nullptr);

// names from pci.ids / usb.ids ("" when the list doesn't know it)
std::string pciVendor(const std::string& vendor);
std::pair<std::string, std::string> idNames(bool usb, const std::string& vendor, const std::string& device);
// "Intel Corporation" -> "Intel", "Realtek Semiconductor Co., Ltd." -> "Realtek"
std::string shortVendor(std::string v);
// "GA106 [GeForce RTX 3060]" -> "GeForce RTX 3060"
std::string marketing(const std::string& n);
// maker strings that say nothing ("Generic", "USB Audio", "Default string")
bool meaningless(const std::string& s);

// What a device hangs off: walks up from a sysfs device to its USB device or PCI function.
struct Bus {
    enum Kind { None, Usb, Pci, Platform, Virtual, Bluetooth } kind = None;
    std::string path;                 // the USB device / PCI function in /sys/devices
    std::string address;              // "0000:00:1f.3", "3-2"
    std::string vendorId, productId;  // 4 hex digits
    std::string vendorDb, productDb;  // pci.ids / usb.ids
    std::string manufacturer, product, serial;   // USB descriptors
    std::string speed;                // USB: "480" (Mbit/s)
    std::string usbVersion;           // "2.00"
    bool fixed = false;               // USB: soldered in (the port says "fixed": a built-in webcam)
    std::string subVendor, subDevice; // PCI: the computer maker's IDs
    std::string driver;               // the bound driver of the PCI function / USB interface
    std::string brand() const;        // the maker, as short as it goes
    std::string model() const;        // the model's name
    std::string connection() const;   // "USB 3.0 (5 Gbit/s)", "PCI Express", "Built-in"
    std::string id() const;           // "8086:7e28"
};
Bus busOf(const std::string& sysDevice);

// A sound card's own ALSA facts (/proc/asound)
struct Card {
    int index = -1;
    std::string id;          // "sofhdadsp", "USB"
    std::string driver;      // "sof-hda-dsp", "USB-Audio"
    std::string shortName, longName;
    std::string sysDevice;   // /sys/class/sound/cardN/device, resolved
};
std::vector<Card> cards();

} // namespace mdev::hw
