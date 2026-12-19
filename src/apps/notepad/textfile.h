// Notepad's files: read into UTF-8 with lone \n line ends, written back the way they came (the encoding, a
// byte order mark, Windows line ends).
#pragma once

#include <string>

namespace notepad {

struct TextFile {
    std::string text;                 // UTF-8; lines end in \n alone
    std::string encoding = "UTF-8";   // as it was read: UTF-8, UTF-16LE / BE, TIS-620, WINDOWS-1252
    bool bom = false;                 // it began with a byte order mark (kept)
    bool crlf = false;                // Windows line ends (\r\n)
};

// path into out; "" or why it can't be opened (for the person to read)
std::string load(const std::string& path, TextFile& out);

// f's text to path, safely: a new file beside it, then renamed over it (a symbolic link's target is written,
// the old file's permissions kept). "" or why not. A character the encoding has no place for: nothing is
// written and *unencodable is set (save as UTF-8 then).
std::string save(const std::string& path, const TextFile& f, bool* unencodable = nullptr);

// the encodings a file can be saved in, for the Format menu: name, label
struct Encoding { const char* name; const char* label; };
const Encoding* encodings(int* count);

} // namespace notepad
