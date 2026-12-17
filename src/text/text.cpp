#include "text/text.h"
#include "sphere/i18n.h"
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_TABLES_H
#include FT_DRIVER_H
#include FT_MODULE_H
#include FT_MULTIPLE_MASTERS_H
#include <harfbuzz/hb.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <filesystem>

namespace text {

static FontChoice gChoice;
bool setFontChoice(const FontChoice& c) {
    if (c == gChoice) return false;
    gChoice = c;
    return true;
}
const FontChoice& fontChoice() { return gChoice; }


uint32_t nextCodepoint(std::string_view s, size_t& i) {
    unsigned char c = s[i++];
    if (c < 0x80) return c;
    int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : 0;
    uint32_t cp = c & (0x3F >> extra);
    for (int k = 0; k < extra && i < s.size(); k++) cp = (cp << 6) | (s[i++] & 0x3F);
    return cp;
}

static std::string findFont(const char* families, int weight, int& index) {
    FcPattern* pat = FcNameParse((const FcChar8*)families);
    FcPatternAddInteger(pat, FC_WEIGHT, weight);
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res;
    FcPattern* m = FcFontMatch(nullptr, pat, &res);
    std::string path;
    index = 0;
    if (m) {
        FcChar8* file = nullptr;
        if (FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch) path = (const char*)file;
        FcPatternGetInteger(m, FC_INDEX, 0, &index);
        FcPatternDestroy(m);
    }
    FcPatternDestroy(pat);
    return path;
}

static uint16_t be16(const unsigned char* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const unsigned char* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// The font's `trak` table, horizontal data, the normal track (0.0): per-size
// tracking in font units, interpolated by point size and added after every
// glyph (a font's size-specific letter spacing, if it has one).
void TextSystem::loadTrak(FaceInfo& fi) {
    FT_ULong len = 0;
    const FT_ULong tag = FT_MAKE_TAG('t', 'r', 'a', 'k');
    if (FT_Load_Sfnt_Table(fi.face, tag, 0, nullptr, &len) || len < 12) return;
    std::vector<unsigned char> t(len);
    if (FT_Load_Sfnt_Table(fi.face, tag, 0, t.data(), &len)) return;
    uint16_t horiz = be16(&t[6]);
    if (!horiz || horiz + 8u > len) return;
    const unsigned char* h = &t[horiz];
    uint16_t nTracks = be16(h), nSizes = be16(h + 2);
    uint32_t sizeOff = be32(h + 4);
    if (sizeOff + 4u * nSizes > len || horiz + 8u + 8u * nTracks > len) return;
    for (int i = 0; i < nTracks; i++) {
        const unsigned char* e = h + 8 + 8 * i;
        if ((int32_t)be32(e) != 0) continue;              // only the normal track
        uint16_t vOff = be16(e + 6);
        if (vOff + 2u * nSizes > len) return;
        for (int k = 0; k < nSizes; k++) {
            fi.trakSizes.push_back((int32_t)be32(&t[sizeOff + 4 * k]) / 65536.f);
            fi.trakValues.push_back((int16_t)be16(&t[vOff + 2 * k]));
        }
    }
}

bool TextSystem::openFace(FaceInfo& fi, const std::string& path, int idx, int weight, float opsz) {
    // variable fonts (Inter, Google Sans): the base face, then our own weight / optical size below
    // (fontconfig's index also carries a named instance in its high bits)
    idx &= 0xFFFF;
    if (path.empty() || FT_New_Face(lib_, path.c_str(), idx, &fi.face)) {
        fi.face = nullptr;
        return false;
    }
    fi.path = path;
    fi.upm = fi.face->units_per_EM ? fi.face->units_per_EM : 1000;
    fi.color = FT_HAS_COLOR(fi.face);
    if (hb_blob_t* blob = hb_blob_create_from_file_or_fail(path.c_str())) {
        hb_face_t* hf = hb_face_create(blob, idx);
        fi.hb = hb_font_create(hf);
        hb_face_destroy(hf);
        hb_blob_destroy(blob);
    }
    if (!fi.hb) {
        fprintf(stderr, "[text] harfbuzz can't open %s\n", path.c_str());
        FT_Done_Face(fi.face);
        fi.face = nullptr;
        return false;
    }
    FT_MM_Var* mm = nullptr;
    if (FT_HAS_MULTIPLE_MASTERS(fi.face) && !FT_Get_MM_Var(fi.face, &mm)) {
        std::vector<FT_Fixed> coords(mm->num_axis);
        std::vector<hb_variation_t> vars;
        for (FT_UInt a = 0; a < mm->num_axis; a++) {
            const FT_Var_Axis& ax = mm->axis[a];
            float v = ax.def / 65536.f;
            if (ax.tag == FT_MAKE_TAG('w', 'g', 'h', 't') && weight > 0) v = (float)FcWeightToOpenType(weight);
            if (ax.tag == FT_MAKE_TAG('o', 'p', 's', 'z') && opsz > 0) v = opsz;
            v = std::clamp(v, ax.minimum / 65536.f, ax.maximum / 65536.f);
            coords[a] = (FT_Fixed)std::lround(v * 65536.f);
            vars.push_back({(hb_tag_t)ax.tag, v});
            if (ax.tag == FT_MAKE_TAG('o', 'p', 's', 'z')) fi.opsz = true;
        }
        FT_Set_Var_Design_Coordinates(fi.face, mm->num_axis, coords.data());
        hb_font_set_variations(fi.hb, vars.data(), (unsigned)vars.size());
        FT_Done_MM_Var(lib_, mm);
    }
    loadTrak(fi);
    return true;
}

// A cascade list: Velocity OS's own (Google Sans, Noto Sans Thai, Noto Sans CJK) first; else ask fontconfig
// for the fonts it would use for this character (the user's fonts.conf rules apply) and take the first
// that really has it.
// Unicode's Emoji_Presentation=Yes below U+1F000 (emoji-data.txt, Unicode 15.1): shown as emoji by default
static bool emojiPresentation(uint32_t cp) {
    static const uint32_t ranges[][2] = {
        {0x231A, 0x231B}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0}, {0x23F3, 0x23F3}, {0x25FD, 0x25FE}, {0x2614, 0x2615},
        {0x2648, 0x2653}, {0x267F, 0x267F}, {0x2693, 0x2693}, {0x26A1, 0x26A1}, {0x26AA, 0x26AB}, {0x26BD, 0x26BE},
        {0x26C4, 0x26C5}, {0x26CE, 0x26CE}, {0x26D4, 0x26D4}, {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5},
        {0x26FA, 0x26FA}, {0x26FD, 0x26FD}, {0x2705, 0x2705}, {0x270A, 0x270B}, {0x2728, 0x2728}, {0x274C, 0x274C},
        {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27B0, 0x27B0}, {0x27BF, 0x27BF},
        {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55},
    };
    if (cp < 0x231A || cp > 0x2B55) return false;
    for (const auto& r : ranges)
        if (cp >= r[0] && cp <= r[1]) return true;
    return false;
}

int TextSystem::emojiFace() {
    if (emojiFace_ != -3) return emojiFace_;
    emojiFace_ = -1;
    int idx = 0;
    // Velocity OS's own (SphereColorEmoji, data/emoji) first
    std::string path = findFont("SphereColorEmoji,Noto Color Emoji,Twemoji,Twitter Color Emoji,emoji",
                                FC_WEIGHT_REGULAR, idx);
    if (!path.empty()) {
        int n = openCached(path.c_str(), idx, FC_WEIGHT_REGULAR, "emoji", 0x1F600);
        if (n >= 0 && faces_[n].color) emojiFace_ = n;
    }
    return emojiFace_;
}

int TextSystem::fallbackFace(uint32_t cp, int weight) {
    // Han is Japanese's own when the user interface is Japanese (the glyphs differ from Chinese's)
    const bool jaUi = i18n::lang() == i18n::Lang::Ja;
    uint64_t key = (uint64_t)cp << 17 | (uint64_t)jaUi << 16 | (uint32_t)weight;
    if (auto it = fallbackFor_.find(key); it != fallbackFor_.end()) return it->second;
    int found = -1;
    // the script's language, so per-language rules (and the right Han variant...) apply
    const char* lang = cp >= 0x0E00 && cp < 0x0E80 ? "th" : cp >= 0x0E80 && cp < 0x0F00 ? "lo"
                     : cp >= 0x1780 && cp < 0x1800 ? "km" : cp >= 0x1000 && cp < 0x10A0 ? "my"
                     : cp >= 0x3040 && cp < 0x3100 ? "ja" : cp >= 0xAC00 && cp < 0xD7B0 ? "ko"
                     : (cp >= 0x4E00 && cp < 0xA000) || (cp >= 0x3400 && cp < 0x4DC0) || (cp >= 0x3000 && cp < 0x3040)
                       || (cp >= 0xFF00 && cp < 0xFFF0) ? (jaUi ? "ja" : "zh-cn") : nullptr;
    // Velocity OS's cascade: Google Sans (Thai and most other scripts), Noto Sans Thai, then
    // Noto Sans CJK for Han / kana / Hangul
    const char* cjk = !lang ? nullptr : !strcmp(lang, "ja") ? "Noto Sans CJK JP" : !strcmp(lang, "ko")
        ? "Noto Sans CJK KR"
                    : !strcmp(lang, "zh-cn") ? "Noto Sans CJK SC" : nullptr;
    const bool thai = lang && !strcmp(lang, "th");
    // the person's Thai or CJK font first
    const char* own = thai && !gChoice.thai.empty() ? gChoice.thai.c_str()
                    : cjk && !gChoice.cjk.empty() ? gChoice.cjk.c_str() : nullptr;
    std::vector<const char*> cascade;
    if (own) cascade.push_back(own);
    for (const char* fam : {cjk ? cjk : "Google Sans", thai ? "Noto Sans Thai" : "Noto Sans CJK SC",
                            "Noto Sans CJK SC"})
        cascade.push_back(fam);
    for (const char* fam : cascade) {
        FcPattern* fp = FcPatternCreate();
        FcPatternAddString(fp, FC_FAMILY, (const FcChar8*)fam);
        FcPatternAddInteger(fp, FC_WEIGHT, weight);
        FcDefaultSubstitute(fp);
        FcResult r2;
        FcPattern* m = FcFontMatch(nullptr, fp, &r2);
        FcPatternDestroy(fp);
        if (!m) continue;
        FcChar8 *file = nullptr, *got = nullptr;
        FcCharSet* has = nullptr;
        int idx = 0;
        bool ok = FcPatternGetString(m, FC_FAMILY, 0, &got) == FcResultMatch && !strcasecmp((const char*)got, fam) &&
                  FcPatternGetCharSet(m, FC_CHARSET, 0, &has) == FcResultMatch && FcCharSetHasChar(has, cp) &&
                  FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch;
        FcPatternGetInteger(m, FC_INDEX, 0, &idx);
        if (ok) found = openCached((const char*)file, idx, weight, fam, cp);
        FcPatternDestroy(m);
        if (found >= 0) {
            fallbackFor_[key] = found;
            return found;
        }
    }
    FcPattern* pat = FcNameParse((const FcChar8*)"sans-serif");
    FcPatternAddInteger(pat, FC_WEIGHT, weight);
    FcCharSet* cs = FcCharSetCreate();
    FcCharSetAddChar(cs, cp);
    FcPatternAddCharSet(pat, FC_CHARSET, cs);
    if (lang) {
        FcLangSet* ls = FcLangSetCreate();
        FcLangSetAdd(ls, (const FcChar8*)lang);
        FcPatternAddLangSet(pat, FC_LANG, ls);
        FcLangSetDestroy(ls);
    }
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res;
    FcFontSet* fonts = FcFontSort(nullptr, pat, FcFalse, nullptr, &res);
    for (int i = 0; fonts && i < fonts->nfont && found < 0; i++) {
        FcPattern* f = fonts->fonts[i];
        FcCharSet* has = nullptr;
        if (FcPatternGetCharSet(f, FC_CHARSET, 0, &has) != FcResultMatch || !FcCharSetHasChar(has, cp)) continue;
        FcChar8 *file = nullptr, *fam = nullptr;
        int idx = 0;
        if (FcPatternGetString(f, FC_FILE, 0, &file) != FcResultMatch) continue;
        FcPatternGetInteger(f, FC_INDEX, 0, &idx);
        FcPatternGetString(f, FC_FAMILY, 0, &fam);
        found = openCached((const char*)file, idx, weight, fam ? (const char*)fam : "?", cp);
        if (found == -2) { found = -1; break; }
    }
    if (fonts) FcFontSetDestroy(fonts);
    FcCharSetDestroy(cs);
    FcPatternDestroy(pat);
    fallbackFor_[key] = found;
    return found;
}

// a fallback face, opened once per file, index and weight (variable fonts get the weight set);
// -1 if it doesn't open, -2 when no more faces fit
int TextSystem::openCached(const char* file, int idx, int weight, const char* family, uint32_t cp) {
    std::string id = std::string(file) + "#" + std::to_string(idx & 0xFFFF) + "@" + std::to_string(weight);
    if (auto it = faceByFile_.find(id); it != faceByFile_.end()) return it->second;
    if (faces_.size() >= 250) return -2;   // face ids are 8 bits in the glyph cache
    FaceInfo fi;
    if (!openFace(fi, file, idx, weight, 0)) return -1;
    faces_.push_back(fi);
    int n = (int)faces_.size() - 1;
    faceByFile_[id] = n;
    fprintf(stderr, "[text] fallback for U+%04X: %s (%s)\n", cp, family, file);
    return n;
}

static std::string gAppFontsDir;
const std::string& appFontsDir() { return gAppFontsDir; }

// Velocity OS's own fonts (Inter, Google Sans: scripts/get-fonts.sh) for this process:
// $VELOCITY_FONTS, ./data/fonts, <exe>/../data/fonts or <exe>/../share/velocityos/fonts
// and its emoji font (SphereColorEmoji): ./data/emoji or <exe>/../data/emoji in a checkout (installed, it
// is in <prefix>/share/fonts/velocityos, which fontconfig knows through /etc/fonts/conf.d)
static void addAppFonts() {
    std::error_code ec;
    {
        auto exeDir = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
        for (const auto& c : {std::filesystem::path("data/emoji"), exeDir / ".." / "data" / "emoji"})
            if (std::filesystem::is_regular_file(c / "SphereColorEmoji.ttf", ec)) {
                std::string d = std::filesystem::absolute(c, ec).lexically_normal().string();
                FcConfigAppFontAddDir(nullptr, (const FcChar8*)d.c_str());
                break;
            }
    }
    std::vector<std::filesystem::path> cands;
    if (const char* e = getenv("VELOCITY_FONTS"); e && *e) cands.push_back(e);
    auto exeDir = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
    cands.push_back("data/fonts");
    cands.push_back(exeDir / ".." / "data" / "fonts");
    cands.push_back(exeDir / ".." / "share" / "velocityos" / "fonts");
    for (auto& c : cands)
        if (std::filesystem::is_directory(c, ec)) {
            std::string d = std::filesystem::absolute(c, ec).lexically_normal().string();
            gAppFontsDir = d;
            if (FcConfigAppFontAddDir(nullptr, (const FcChar8*)d.c_str()))
                fprintf(stderr, "[text] fonts: %s\n", d.c_str());
            return;
        }
}

// fontconfig family lists treat ',' as a separator: a family name with one can't be asked for
static std::string familyFirst(const std::string& chosen, const char* rest) {
    if (chosen.empty() || chosen.find(',') != std::string::npos) return rest;
    return chosen + "," + rest;
}

bool TextSystem::init(float scale) {
    scale_ = scale;
    if (FT_Init_FreeType(&lib_)) return false;
    // outlines drawn as they are: no stem darkening
    FT_Bool noDarken = 1;
    FT_Property_Set(lib_, "cff", "no-stem-darkening", &noDarken);
    FT_Property_Set(lib_, "autofitter", "no-stem-darkening", &noDarken);
    FcInit();
    addAppFonts();
    if (!loadSlots()) return false;
    buf_ = hb_buffer_create();
    fprintf(stderr, "[text] HarfBuzz %s, unhinted 1/4-px positioning; optical sizes: %s%s; trak: %s\n",
            hb_version_string(), faces_[0].face->family_name,
            faces_[kDisplay0].face ? " / Display (>= 20 pt)" : " only",
            faces_[0].trakSizes.empty() ? "none" : "yes");

    glGenTextures(1, &atlasTex_);
    glBindTexture(GL_TEXTURE_2D, atlasTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    resetAtlas();
    return true;
}

void TextSystem::dropFaces() {
    for (auto& fi : faces_) {
        if (fi.hb) hb_font_destroy(fi.hb);
        if (fi.face) FT_Done_Face(fi.face);
    }
    faces_.assign(kSlots, FaceInfo{});
    fallbackFor_.clear();
    faceByFile_.clear();
    shaped_.clear();
    emojiFace_ = -3;
}

bool TextSystem::reloadFonts() {
    if (!lib_) return false;
    dropFaces();
    if (!loadSlots()) {   // the chosen font won't open: Velocity OS's own
        dropFaces();
        gChoice = FontChoice{};
        if (!loadSlots()) return false;
    }
    fprintf(stderr, "[text] fonts again: %s\n", faces_[0].face ? faces_[0].face->family_name : "?");
    resetAtlas();
    clearColorGlyphs();
    return true;
}

bool TextSystem::loadSlots() {
    // Velocity OS: Inter (variable: weight and optical size), then per character Google Sans (Thai...) and
    // Noto Sans CJK (fallbackFace); the person's own choice before them
    std::string uiL = familyFirst(gChoice.ui, "Inter Variable,Inter,Cantarell,Ubuntu,Noto Sans,DejaVu Sans,sans-serif");
    std::string displayL = gChoice.ui.empty()
        ? std::string("Inter Display,Inter Variable,Inter,Cantarell,Ubuntu,Noto Sans,sans-serif") : uiL;
    std::string monoL = familyFirst(gChoice.mono, "JetBrains Mono,Fira Code,Ubuntu Mono,DejaVu Sans Mono,monospace");
    const char* ui = uiL.c_str();
    const char* display = displayL.c_str();
    const char* mono = monoL.c_str();
    const char* fallback = "Google Sans,Noto Sans,DejaVu Sans,Noto Sans Symbols,Noto Sans Thai,sans-serif";
    struct { const char* fam; int weight; } spec[kSlots] = {
        {ui, FC_WEIGHT_REGULAR}, {ui, FC_WEIGHT_MEDIUM}, {ui, FC_WEIGHT_DEMIBOLD},
        {ui, FC_WEIGHT_BOLD}, {display, FC_WEIGHT_BOLD}, {mono, FC_WEIGHT_REGULAR}, {mono, FC_WEIGHT_BOLD},
        {fallback, FC_WEIGHT_REGULAR},
        {display, FC_WEIGHT_REGULAR}, {display, FC_WEIGHT_MEDIUM}, {display, FC_WEIGHT_DEMIBOLD},
        {display, FC_WEIGHT_BOLD}};
    for (int i = 0; i < kSlots; i++) {
        int idx = 0;
        std::string path = findFont(spec[i].fam, spec[i].weight, idx);
        // Inter's optical sizes: opsz 14 (text) and 32 (the Display slots, from 20 pt)
        if (!openFace(faces_[i], path, idx, spec[i].weight, i >= kDisplay0 || i == Display ? 32.f : 14.f)) {
            fprintf(stderr, "[text] failed to load font for slot %d (%s)\n", i, path.c_str());
            if (i == 0) return false;
            faces_[i] = FaceInfo{};
            continue;
        }
        faceByFile_[path + "#" + std::to_string(idx)] = i;
    }
    // the Display cut is only used when it really is a separate optical size
    for (int w = 0; w < 4; w++) {
        FaceInfo& d = faces_[kDisplay0 + w];
        bool own = d.path != faces_[w].path && d.face && d.face->family_name && strstr(d.face->family_name, "Display");
        bool opsz = d.path == faces_[w].path && d.opsz;   // one variable file with an optical-size axis
        if (d.face && !own && !opsz) {
            FT_Done_Face(d.face);
            hb_font_destroy(d.hb);
            d = FaceInfo{};
        }
    }
    return true;
}

void TextSystem::resetAtlas() {
    std::vector<unsigned char> zero((size_t)atlasSize_ * atlasSize_, 0);
    glBindTexture(GL_TEXTURE_2D, atlasTex_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, atlasSize_, atlasSize_, 0, GL_RED, GL_UNSIGNED_BYTE, zero.data());
    cache_.clear();
    shelfX_ = shelfY_ = 1;
    shelfH_ = 0;
}

void TextSystem::setScale(float s) {
    if (s == scale_) return;
    scale_ = s;
    shaped_.clear();
    resetAtlas();
    clearColorGlyphs();
}

void TextSystem::clearColorGlyphs() {
    for (auto& [k, g] : colorCache_)
        if (g.tex) glDeleteTextures(1, &g.tex);
    colorCache_.clear();
}

// Emoji: the font's colour bitmap (Noto Color Emoji has one 109 px strike; COLR fonts render to colour
// too), area-averaged down to the size asked for on the CPU (sharp, no GPU minification shimmer),
// premultiplied RGBA in a texture of its own drawn with Renderer::image.
const TextSystem::ColorGlyph* TextSystem::colorGlyph(int fi, int sizeQ, uint32_t gi) {
    uint64_t key = ((uint64_t)fi << 56) | ((uint64_t)sizeQ << 24) | (gi & 0xFFFFFF);
    if (auto it = colorCache_.find(key); it != colorCache_.end()) return it->second.tex ? &it->second : nullptr;
    ColorGlyph& out = colorCache_[key];
    FaceInfo& face = faces_[fi];
    const float want = sizeQ / 64.f;   // px per em
    float strike = want;
    // bitmap strikes (CBDT, sbix): chosen by size even in a font that also has (empty) outlines, as
    // SphereColorEmoji has - a scalable size would load the outline, which draws nothing
    if (FT_HAS_FIXED_SIZES(face.face) && (!FT_IS_SCALABLE(face.face) || FT_HAS_COLOR(face.face))) {
        // the smallest strike at least as big, else the biggest
        int best = 0;
        for (int i = 0; i < face.face->num_fixed_sizes; i++) {
            float p = face.face->available_sizes[i].y_ppem / 64.f, b = face.face->available_sizes[best].y_ppem / 64.f;
            if ((p >= want && (b < want || p < b)) || (b < want && p > b)) best = i;
        }
        if (FT_Select_Size(face.face, best)) return nullptr;
        face.sizeQ = -1;
        strike = face.face->available_sizes[best].y_ppem / 64.f;
    } else {
        setSize(face, sizeQ);
    }
    if (FT_Load_Glyph(face.face, gi, FT_LOAD_COLOR)) return nullptr;
    FT_GlyphSlot g = face.face->glyph;
    if (g->format != FT_GLYPH_FORMAT_BITMAP && FT_Render_Glyph(g, FT_RENDER_MODE_NORMAL)) return nullptr;
    const FT_Bitmap& bm = g->bitmap;
    if (bm.pixel_mode != FT_PIXEL_MODE_BGRA || !bm.width || !bm.rows) return nullptr;
    const float s = want / std::max(1.f, strike);
    const int sw = (int)bm.width, sh = (int)bm.rows;
    const int dw = std::max(1, (int)std::lround(sw * s)), dh = std::max(1, (int)std::lround(sh * s));
    const float fx = (float)sw / dw, fy = (float)sh / dh;
    // area average: each output pixel is the mean of the source area it covers
    std::vector<unsigned char> px((size_t)dw * dh * 4);
    for (int y = 0; y < dh; y++) {
        float y0 = y * fy, y1 = y0 + fy;
        for (int x = 0; x < dw; x++) {
            float x0 = x * fx, x1 = x0 + fx;
            float acc[4] = {0, 0, 0, 0}, wsum = 0;
            for (int sy = (int)y0; sy < std::min(sh, (int)std::ceil(y1)); sy++) {
                float wy = std::min(y1, sy + 1.f) - std::max(y0, (float)sy);
                const unsigned char* row = bm.buffer + (ptrdiff_t)sy * bm.pitch;
                for (int sx = (int)x0; sx < std::min(sw, (int)std::ceil(x1)); sx++) {
                    float w = wy * (std::min(x1, sx + 1.f) - std::max(x0, (float)sx));
                    const unsigned char* p = row + sx * 4;   // B G R A, premultiplied
                    acc[0] += p[2] * w;
                    acc[1] += p[1] * w;
                    acc[2] += p[0] * w;
                    acc[3] += p[3] * w;
                    wsum += w;
                }
            }
            // rows bottom-up: the image shader samples with a flipped v
            unsigned char* d = &px[((size_t)(dh - 1 - y) * dw + x) * 4];
            for (int k = 0; k < 4; k++)
                d[k] = (unsigned char)std::clamp(std::lround(acc[k] / std::max(wsum, 1e-6f)), 0L, 255L);
        }
    }
    glGenTextures(1, &out.tex);
    glBindTexture(GL_TEXTURE_2D, out.tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, dw, dh, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    out.w = dw;
    out.h = dh;
    out.left = (int)std::lround(g->bitmap_left * s);
    out.top = (int)std::lround(g->bitmap_top * s);
    return &out;
}

void TextSystem::setSize(FaceInfo& fi, int sizeQ) {
    if (fi.sizeQ != sizeQ) {
        FT_Set_Char_Size(fi.face, 0, sizeQ, 72, 72);   // 1/64 px, fractional sizes allowed
        fi.sizeQ = sizeQ;
    }
}

bool TextSystem::place(int w, int h, int& x, int& y) {
    if (shelfX_ + w + 1 > atlasSize_) {
        shelfX_ = 1;
        shelfY_ += shelfH_ + 1;
        shelfH_ = 0;
    }
    if (shelfY_ + h + 1 > atlasSize_) return false;
    x = shelfX_;
    y = shelfY_;
    shelfX_ += w + 1;
    shelfH_ = std::max(shelfH_, h);
    return true;
}

int TextSystem::faceFor(Font f, float size) const {
    // optical sizes: the text cut below 20 pt, the display cut from 20 pt
    if (f <= Bold && size >= 20.f && faces_[kDisplay0 + f].face) return kDisplay0 + f;
    return f;
}

float TextSystem::tracking(int face, float size) const {
    const FaceInfo& fi = faces_[face];
    const auto& S = fi.trakSizes;
    if (S.empty()) return 0;
    float v;
    if (size <= S.front()) v = fi.trakValues.front();
    else if (size >= S.back()) v = fi.trakValues.back();
    else {
        size_t k = 1;
        while (k < S.size() && S[k] < size) k++;
        float t = (size - S[k - 1]) / std::max(1e-3f, S[k] - S[k - 1]);
        v = fi.trakValues[k - 1] + (fi.trakValues[k] - fi.trakValues[k - 1]) * t;
    }
    return v / fi.upm * size * scale_;
}

const TextSystem::Shaped& TextSystem::shape(Font f, float size, std::string_view s) {
    std::string key;
    key.reserve(s.size() + 8);
    key.push_back((char)f);
    key.append((const char*)&size, sizeof size);
    key.append(s);
    if (auto it = shaped_.find(key); it != shaped_.end()) return it->second;
    if (shaped_.size() > 8192) shaped_.clear();

    Shaped out;
    const int primary = faceFor(f, size);
    const int weight = f == Medium ? FC_WEIGHT_MEDIUM : f == Semibold || f == Display ? FC_WEIGHT_DEMIBOLD
                     : f == Bold || f == MonoBold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR;
    const int sizeQ = (int)std::lround(size * scale_ * 64);
    float pen = 0;
    // split into runs by the face that covers each character
    size_t i = 0;
    while (i < s.size()) {
        size_t start = i;
        int runFace = -1;
        while (i < s.size()) {
            size_t at = i;
            uint32_t cp = nextCodepoint(s, i);
            int fc = primary;
            size_t peek = i;
            // emoji: the colour font first (fontconfig may rank a black-and-white symbol font higher for
            // 👍 or the flag letters); other characters only with emoji presentation asked for (❤️, 1️⃣)
            // (and the characters before U+1F000 that are emoji unless asked otherwise: ⭐ ☕ ⚡ ✅ ⌛, not with VS15)
            uint32_t next = i < s.size() ? nextCodepoint(s, peek) : 0;
            bool emoji = (cp >= 0x1F000 && cp <= 0x1FAFF) || (emojiPresentation(cp) && next != 0xFE0E);
            if (emoji || next == 0xFE0F) {
                int ef = emojiFace();
                if (ef >= 0 && FT_Get_Char_Index(faces_[ef].face, cp)) fc = ef;
            }
            // Thai / CJK with a font of their own chosen: that font, even where the UI font has them
            bool ownScript = (!gChoice.thai.empty() && cp >= 0x0E00 && cp < 0x0E80) ||
                             (!gChoice.cjk.empty() && ((cp >= 0x2E80 && cp < 0xA000) || (cp >= 0xAC00 && cp < 0xD7B0) ||
                                                        (cp >= 0xF900 && cp < 0xFB00) ||
                                                            (cp >= 0xFF00 && cp < 0xFFF0)));
            if (fc == primary && cp >= 0x80 && (ownScript || !FT_Get_Char_Index(faces_[primary].face, cp))) {
                if (int fb = fallbackFace(cp, weight); fb >= 0) fc = fb;
                else if (faces_[kFallback].face && FT_Get_Char_Index(faces_[kFallback].face, cp)) fc = kFallback;
            }
            // combining marks stay with the run they belong to
            // (Thai: only the vowels / tone marks above and below; เ แ โ ใ ไ are letters of their own)
            bool mark = (cp >= 0x300 && cp < 0x370) || cp == 0xE31 || (cp >= 0xE34 && cp <= 0xE3A) ||
                (cp >= 0xE47 && cp <= 0xE4E);
            // emoji sequences too (ZWJ families, skin tones, VS16, keycaps, flag tags): the emoji font joins them
            mark = mark || cp == 0x200D || cp == 0xFE0F || cp == 0xFE0E || cp == 0x20E3 ||
                (cp >= 0x1F3FB && cp <= 0x1F3FF) ||
                   (cp >= 0xE0020 && cp <= 0xE007F);
            if (runFace < 0) runFace = fc;
            else if (fc != runFace && !mark) { i = at; break; }
        }
        FaceInfo& fi = faces_[runFace];
        hb_buffer_clear_contents(buf_);
        hb_buffer_add_utf8(buf_, s.data(), (int)s.size(), (unsigned)start, (int)(i - start));
        hb_buffer_guess_segment_properties(buf_);
        hb_font_set_scale(fi.hb, sizeQ, sizeQ);
        // monospace: no programming ligatures, the terminal keeps its cell grid
        static const hb_feature_t monoFeatures[] = {
            {HB_TAG('l', 'i', 'g', 'a'), 0, 0, (unsigned)-1},
            {HB_TAG('c', 'a', 'l', 't'), 0, 0, (unsigned)-1},
            {HB_TAG('d', 'l', 'i', 'g'), 0, 0, (unsigned)-1}};
        // emoji sequences need liga
        if ((f == Mono || f == MonoBold) && !fi.color) hb_shape(fi.hb, buf_, monoFeatures, 3);
        else hb_shape(fi.hb, buf_, nullptr, 0);
        unsigned n = 0;
        hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf_, &n);
        hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf_, &n);
        float track = tracking(runFace, size);
        for (unsigned k = 0; k < n; k++) {
            out.glyphs.push_back({runFace, info[k].codepoint, pen + pos[k].x_offset / 64.f, -pos[k].y_offset / 64.f});
            pen += pos[k].x_advance / 64.f;
            if (pos[k].x_advance) pen += track;      // marks get no tracking
        }
    }
    out.advance = pen;
    return shaped_.emplace(std::move(key), std::move(out)).first->second;
}

const TextSystem::Glyph* TextSystem::glyph(int fi, int sizeQ, int bin, uint32_t gi) {
    uint64_t key = ((uint64_t)fi << 56) | ((uint64_t)sizeQ << 24) | ((uint64_t)bin << 20) | (gi & 0xFFFFF);
    auto it = cache_.find(key);
    if (it != cache_.end()) return &it->second;

    FaceInfo& face = faces_[fi];
    setSize(face, sizeQ);
    if (FT_Load_Glyph(face.face, gi, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP | FT_LOAD_TARGET_NORMAL)) return nullptr;
    FT_GlyphSlot g = face.face->glyph;
    if (g->format == FT_GLYPH_FORMAT_OUTLINE) FT_Outline_Translate(&g->outline, bin * 16, 0);   // 1/4 px steps
    if (FT_Render_Glyph(g, FT_RENDER_MODE_NORMAL)) return nullptr;
    Glyph out{};
    out.w = g->bitmap.width;
    out.h = g->bitmap.rows;
    out.left = g->bitmap_left;
    out.top = g->bitmap_top;
    if (out.w > 0 && out.h > 0) {
        int x, y;
        if (!place(out.w, out.h, x, y)) {
            resetAtlas();          // atlas full: start over (glyphs re-rasterise lazily)
            return glyph(fi, sizeQ, bin, gi);
        }
        glBindTexture(GL_TEXTURE_2D, atlasTex_);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, std::abs(g->bitmap.pitch));
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, out.w, out.h, GL_RED, GL_UNSIGNED_BYTE, g->bitmap.buffer);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        float inv = 1.f / atlasSize_;
        out.u0 = x * inv;
        out.v0 = y * inv;
        out.u1 = (x + out.w) * inv;
        out.v1 = (y + out.h) * inv;
    }
    return &cache_.emplace(key, out).first->second;
}

// hhea metrics, unrounded (CTFontGetAscent / Descent / Leading)
float TextSystem::lineHeight(Font f, float size) {
    const FaceInfo& fi = faces_[faceFor(f, size)];
    return fi.face->height / fi.upm * size;
}

float TextSystem::ascent(Font f, float size) {
    const FaceInfo& fi = faces_[faceFor(f, size)];
    return fi.face->ascender / fi.upm * size;
}

float TextSystem::measure(Font f, float size, std::string_view s) {
    return shape(f, size, s).advance / scale_;
}

float TextSystem::draw(gfx::Renderer& r, Font f, float size, float x, float y, std::string_view s, Color c) {
    r.setAtlas(atlasTex_);
    const Shaped& sh = shape(f, size, s);
    const int sizeQ = (int)std::lround(size * scale_ * 64);
    // the baseline sits on the pixel grid, x keeps 1/4 px
    float baseline = std::round((y + ascent(f, size)) * scale_);
    float x0 = x * scale_;
    for (const Placed& p : sh.glyphs) {
        float gx = x0 + p.x;
        float ix = std::floor(gx);
        int bin = (int)std::floor((gx - ix) * 4.f + 0.5f);
        if (bin == 4) { ix += 1; bin = 0; }
        if (faces_[p.face].color) {
            if (const ColorGlyph* cg = colorGlyph(p.face, sizeQ, p.gi)) {
                float qx = std::round(gx) + cg->left, qy = baseline + std::round(p.y) - cg->top;
                // colour glyphs keep their colours; only the text's opacity applies
                float op = r.opacity();
                if (c.a < 1) r.setOpacity(op * c.a);
                r.image({qx / scale_, qy / scale_, cg->w / scale_, cg->h / scale_}, cg->tex, 0);
                if (c.a < 1) r.setOpacity(op);
            }
            continue;
        }
        const Glyph* g = glyph(p.face, sizeQ, bin, p.gi);
        if (!g || g->w <= 0) continue;
        float qx = ix + g->left, qy = baseline + std::round(p.y) - g->top;
        r.glyphQuad(qx / scale_, qy / scale_, (qx + g->w) / scale_, (qy + g->h) / scale_,
                    g->u0, g->v0, g->u1, g->v1, c);
    }
    return sh.advance / scale_;
}

void TextSystem::drawIn(gfx::Renderer& r, Font f, float size, const Rect& box, std::string_view s, Color c, int align) {
    float w = (align == 0) ? 0 : measure(f, size, s);
    float lh = lineHeight(f, size);
    float x = box.x;
    if (align == 1) x = box.x + (box.w - w) * 0.5f;
    if (align == 2) x = box.right() - w;
    draw(r, f, size, x, box.y + (box.h - lh) * 0.5f, s, c);
}

std::string TextSystem::ellipsize(Font f, float size, const std::string& s, float maxW) {
    if (measure(f, size, s) <= maxW) return s;
    std::string out = s;
    // a Thai vowel or tone mark above / below goes with the letter before it (never "กิ" -> "ก")
    auto popChar = [&out] {
        size_t i = out.size();
        while (i > 0 && (out[i - 1] & 0xC0) == 0x80) i--;   // continuation bytes
        if (i > 0) i--;                                       // lead / ASCII byte
        size_t k = i;
        uint32_t cp = nextCodepoint(out, k);
        out.resize(i);
        return cp == 0x0E31 || (cp >= 0x0E34 && cp <= 0x0E3A) || (cp >= 0x0E47 && cp <= 0x0E4E);
    };
    while (!out.empty()) {
        while (popChar() && !out.empty()) {}
        while (!out.empty() && out.back() == ' ') out.pop_back();
        if (measure(f, size, out + "…") <= maxW) return out + "…";
    }
    return "…";
}

} // namespace text
