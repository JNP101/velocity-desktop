#include "docicons.h"

#include <initializer_list>

namespace sphere {

const char* docIcon(const std::string& t) {
    auto is = [&](std::initializer_list<const char*> l) {
        for (const char* x : l)
            if (t == x) return true;
        return false;
    };
    auto starts = [&](const char* p) { return t.rfind(p, 0) == 0; };
    if (is({"text/markdown", "text/x-markdown"})) return "file markdown";
    if (is({"text/html", "application/xhtml+xml"})) return "file html";
    if (is({"application/json", "application/x-ndjson", "application/ld+json", "application/geo+json"}))
        return "file json";
    if (is({"application/pdf"})) return "file pdf";
    if (is({"application/x-shellscript", "application/x-sh", "text/x-python", "text/x-python3", "application/x-python",
            "application/x-perl", "text/x-perl", "application/x-ruby", "text/x-ruby", "text/x-lua", "application/x-php",
            "text/x-php", "application/x-powershell", "text/x-tcl", "application/x-fish"}))
        return "file script";
    if (is({"application/x-cd-image", "application/x-iso9660-image", "application/vnd.efi.iso",
            "application/x-raw-disk-image",
            "application/x-virtualbox-vdi", "application/x-qemu-disk"}))
        return "file disc image";
    if (is({"application/vnd.debian.binary-package", "application/x-deb", "application/x-rpm",
            "application/x-redhat-package-manager",
            "application/vnd.flatpak", "application/vnd.flatpak.ref", "application/vnd.snap",
            "application/vnd.appimage",
            "application/x-appimage", "application/x-arch-pkg"}))
        return "file package";
    if (starts("font/") || is({"application/x-font-ttf", "application/x-font-otf", "application/vnd.ms-opentype",
                               "application/x-font-type1", "application/font-woff"}))
        return "file font";
    if (is({"application/vnd.oasis.opendocument.text", "application/msword", "application/rtf", "text/rtf",
            "application/vnd.openxmlformats-officedocument.wordprocessingml.document", "application/x-abiword",
            "application/vnd.oasis.opendocument.text-template", "application/epub+zip"}))
        return "file document";
    if (is({"application/vnd.oasis.opendocument.spreadsheet", "application/vnd.ms-excel", "text/csv",
            "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", "text/tab-separated-values"}))
        return "file spreadsheet";
    if (is({"application/vnd.oasis.opendocument.presentation", "application/vnd.ms-powerpoint",
            "application/vnd.openxmlformats-officedocument.presentationml.presentation"}))
        return "file presentation";
    if (starts("audio/")) return "file audio";
    if (starts("video/")) return "file video";
    if (starts("image/")) return "file image";
    if (is({"text/plain", "text/x-log", "text/x-readme", "text/x-changelog", "application/x-zerosize"}))
        return "file text";
    if (starts("text/x-") || starts("text/") ||
        is({"application/javascript", "application/x-javascript", "application/xml",
                                                   "application/x-yaml", "application/toml", "application/sql",
                                                   "application/x-desktop", "application/x-ipynb+json",
                                                   "application/typescript",
                                                   "application/x-wine-extension-ini"}))
        return "file source";
    return nullptr;
}

const char* fileIcon(const std::string& t) {
    if (const char* d = docIcon(t)) return d;
    static const char* const archives[] = {"application/zip", "application/x-tar", "application/gzip",
        "application/x-gzip", "application/x-compressed-tar", "application/x-bzip2",
        "application/x-bzip-compressed-tar",
        "application/x-xz", "application/x-xz-compressed-tar", "application/zstd", "application/x-zstd-compressed-tar",
        "application/x-7z-compressed", "application/vnd.rar", "application/x-rar", "application/x-rar-compressed",
        "application/x-lzma", "application/x-lz4", "application/x-archive", "application/x-cpio"};
    for (const char* a : archives)
        if (t == a) return "archive";
    if (t == "application/x-executable" || t == "application/x-pie-executable" || t == "application/vnd.appimage" ||
        t == "application/x-appimage" || t == "application/x-iso9660-appimage" || t == "application/x-msdownload" ||
        t == "application/x-ms-dos-executable")
        return "executable";
    return "file";
}

} // namespace sphere
