#include "raster.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_IDS_H
#include FT_FONT_FORMATS_H
#include FT_MULTIPLE_MASTERS_H
#include <hb-ft.h>
#include <hb.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <list>
#include <map>

namespace fontsapp {

namespace {

FT_Library lib() {
    static FT_Library l = [] {
        FT_Library x = nullptr;
        FT_Init_FreeType(&x);
        return x;
    }();
    return l;
}

// open faces, the most recently used last (a preview of a family touches a dozen; the list of families
// in their own fonts touches what is in view)
struct Open { std::string key; FT_Face face; };
std::list<Open> gOpen;
constexpr size_t kMaxOpen = 48;

FT_Face face(const std::string& file, int index) {
    std::string key = file + "#" + std::to_string(index);
    for (auto it = gOpen.begin(); it != gOpen.end(); ++it)
        if (it->key == key) {
            gOpen.splice(gOpen.end(), gOpen, it);
            return it->face;
        }
    FT_Face f = nullptr;
    if (!lib() || FT_New_Face(lib(), file.c_str(), index, &f) != 0) return nullptr;
    gOpen.push_back({key, f});
    while (gOpen.size() > kMaxOpen) {
        FT_Done_Face(gOpen.front().face);
        gOpen.pop_front();
    }
    return f;
}

uint32_t nextCp(const std::string& s, size_t& i) {
    unsigned char c = (unsigned char)s[i];
    int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    uint32_t cp = n == 1 ? c : n == 2 ? (c & 0x1f) : n == 3 ? (c & 0x0f) : (c & 0x07);
    for (int k = 1; k < n && i + k < s.size(); k++) cp = cp << 6 | ((unsigned char)s[i + k] & 0x3f);
    i += n;
    return cp;
}

std::string utf8(uint32_t c) {
    std::string o;
    if (c < 0x80) o += (char)c;
    else if (c < 0x800) o += (char)(0xc0 | c >> 6), o += (char)(0x80 | (c & 0x3f));
    else if (c < 0x10000)
        o += (char)(0xe0 | c >> 12), o += (char)(0x80 | ((c >> 6) & 0x3f)), o += (char)(0x80 | (c & 0x3f));
    else
        o += (char)(0xf0 | c >> 18), o += (char)(0x80 | ((c >> 12) & 0x3f)), o += (char)(0x80 | ((c >> 6) & 0x3f)),
            o += (char)(0x80 | (c & 0x3f));
    return o;
}

// sizes the face for `px` to the em; the factor its bitmaps are drawn at (1 for outlines)
float sizeFace(FT_Face f, float px) {
    if (FT_IS_SCALABLE(f)) {
        FT_Set_Char_Size(f, 0, (FT_F26Dot6)std::lround(px * 64), 72, 72);
        return 1;
    }
    if (f->num_fixed_sizes <= 0) return 1;
    // bitmap only (colour emoji's CBDT, old bitmap fonts): the strike nearest above, scaled down
    int best = 0;
    for (int i = 0; i < f->num_fixed_sizes; i++) {
        float y = f->available_sizes[i].y_ppem / 64.f, b = f->available_sizes[best].y_ppem / 64.f;
        if ((y >= px && (b < px || y < b)) || (b < px && y > b)) best = i;
    }
    FT_Select_Size(f, best);
    float ppem = f->available_sizes[best].y_ppem / 64.f;
    return ppem > 0 ? px / ppem : 1;
}

// premultiplied `src` over the pixel
inline void over(unsigned char* d, float r, float g, float b, float a) {
    float k = 1 - a;
    d[0] = (unsigned char)std::min(255.f, r * 255 + d[0] * k);
    d[1] = (unsigned char)std::min(255.f, g * 255 + d[1] * k);
    d[2] = (unsigned char)std::min(255.f, b * 255 + d[2] * k);
    d[3] = (unsigned char)std::min(255.f, a * 255 + d[3] * k);
}

// the glyph's bitmap into the picture at (x, y) (its top-left, physical px), scaled by k
void blit(Raster& out, const FT_Bitmap& bm, float x, float y, float k, Color ink) {
    if (bm.width == 0 || bm.rows == 0) return;
    int w = (int)std::ceil(bm.width * k), h = (int)std::ceil(bm.rows * k);
    int x0 = (int)std::lround(x), y0 = (int)std::lround(y);
    for (int j = 0; j < h; j++) {
        int py = y0 + j;
        if (py < 0 || py >= out.h) continue;
        int sy = std::min((int)bm.rows - 1, (int)(j / k));
        const unsigned char* row = bm.buffer + (long)sy * bm.pitch;
        for (int i = 0; i < w; i++) {
            int px = x0 + i;
            if (px < 0 || px >= out.w) continue;
            int sx = std::min((int)bm.width - 1, (int)(i / k));
            unsigned char* d = &out.rgba[((size_t)py * out.w + px) * 4];
            switch (bm.pixel_mode) {
            case FT_PIXEL_MODE_GRAY: {
                float a = row[sx] / 255.f * ink.a;
                if (a > 0) over(d, ink.r * a, ink.g * a, ink.b * a, a);
                break;
            }
            case FT_PIXEL_MODE_MONO: {
                if (row[sx >> 3] & (0x80 >> (sx & 7))) over(d, ink.r * ink.a, ink.g * ink.a, ink.b * ink.a, ink.a);
                break;
            }
            case FT_PIXEL_MODE_BGRA: {   // (already premultiplied)
                const unsigned char* s = row + sx * 4;
                float a = s[3] / 255.f;
                if (a > 0) over(d, s[2] / 255.f, s[1] / 255.f, s[0] / 255.f, a);
                break;
            }
            default: break;
            }
        }
    }
}

std::string sfntName(FT_Face f, int nameId) {
    std::string mac;
    FT_UInt n = FT_Get_Sfnt_Name_Count(f);
    for (FT_UInt i = 0; i < n; i++) {
        FT_SfntName sn;
        if (FT_Get_Sfnt_Name(f, i, &sn) != 0 || sn.name_id != nameId) continue;
        if (sn.platform_id == TT_PLATFORM_MICROSOFT && (sn.language_id & 0x3ff) == 0x009) {   // English, UTF-16BE
            std::string o;
            for (FT_UInt k = 0; k + 1 < sn.string_len; k += 2) {
                uint32_t c = (uint32_t)sn.string[k] << 8 | sn.string[k + 1];
                if (c >= 0xd800 && c < 0xdc00 && k + 3 < sn.string_len) {   // a surrogate pair
                    uint32_t lo = (uint32_t)sn.string[k + 2] << 8 | sn.string[k + 3];
                    c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
                    k += 2;
                }
                o += utf8(c);
            }
            return o;
        }
        if (sn.platform_id == TT_PLATFORM_MACINTOSH && sn.language_id == 0 && mac.empty())
            for (FT_UInt k = 0; k < sn.string_len; k++) mac += utf8(sn.string[k]);   // (Roman: close enough for names)
    }
    return mac;
}

} // namespace

Raster renderLine(const std::string& file, int index, float px, const std::string& text, Color ink, int maxW) {
    Raster out;
    FT_Face f = face(file, index);
    if (!f || text.empty() || px <= 0) return out;
    out.ok = true;
    float k = sizeFace(f, px);
    hb_font_t* hb = hb_ft_font_create_referenced(f);
    hb_ft_font_set_load_flags(hb, FT_LOAD_DEFAULT | FT_LOAD_NO_HINTING);
    hb_buffer_t* buf = hb_buffer_create();
    hb_buffer_add_utf8(buf, text.c_str(), (int)text.size(), 0, -1);
    hb_buffer_guess_segment_properties(buf);
    hb_shape(hb, buf, nullptr, 0);
    unsigned n = 0;
    hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf, &n);
    hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &n);
    float width = 0;
    for (unsigned i = 0; i < n; i++) width += pos[i].x_advance / 64.f * k;
    // the line box: the face's ascender and descender (some fonts' glyphs reach past them: a little room)
    float asc = f->size->metrics.ascender / 64.f * k, desc = -f->size->metrics.descender / 64.f * k;
    if (asc <= 0) asc = px * 0.8f;
    if (desc <= 0) desc = px * 0.2f;
    float padY = std::ceil(px * 0.12f), padX = std::ceil(px * 0.1f);
    out.w = std::clamp((int)std::ceil(width + 2 * padX), 1, std::max(1, maxW));
    out.h = std::max(1, (int)std::ceil(asc + desc + 2 * padY));
    out.baseline = padY + asc;
    out.rgba.assign((size_t)out.w * out.h * 4, 0);
    float x = padX;
    for (unsigned i = 0; i < n && x < out.w; i++) {
        if (info[i].codepoint == 0) out.missing = true;
        FT_Int32 flags = FT_LOAD_DEFAULT | FT_LOAD_NO_HINTING | (FT_HAS_COLOR(f) ? FT_LOAD_COLOR : 0);
        if (FT_Load_Glyph(f, info[i].codepoint, flags) == 0) {
            FT_GlyphSlot g = f->glyph;
            if (g->format != FT_GLYPH_FORMAT_BITMAP) FT_Render_Glyph(g, FT_RENDER_MODE_NORMAL);
            float gx = x + pos[i].x_offset / 64.f * k + g->bitmap_left * k;
            float gy = out.baseline - pos[i].y_offset / 64.f * k - g->bitmap_top * k;
            blit(out, g->bitmap, gx, gy, k, ink);
        }
        x += pos[i].x_advance / 64.f * k;
    }
    hb_buffer_destroy(buf);
    hb_font_destroy(hb);
    // bottom row first
    std::vector<unsigned char> row((size_t)out.w * 4);
    for (int y = 0; y < out.h / 2; y++) {
        unsigned char* a = &out.rgba[(size_t)y * out.w * 4];
        unsigned char* b = &out.rgba[(size_t)(out.h - 1 - y) * out.w * 4];
        memcpy(row.data(), a, row.size());
        memcpy(a, b, row.size());
        memcpy(b, row.data(), row.size());
    }
    return out;
}

bool covers(const std::string& file, int index, const std::string& text) {
    FT_Face f = face(file, index);
    if (!f) return false;
    for (size_t i = 0; i < text.size();) {
        uint32_t c = nextCp(text, i);
        if (c == ' ' || c == 0x3000) continue;
        if (!FT_Get_Char_Index(f, c)) return false;
    }
    return true;
}

std::string someCharacters(const std::string& file, int index, int n) {
    FT_Face f = face(file, index);
    if (!f) return "";
    std::string out;
    FT_UInt gi = 0;
    int got = 0;
    for (FT_ULong c = FT_Get_First_Char(f, &gi); gi != 0 && got < n; c = FT_Get_Next_Char(f, c, &gi)) {
        if (c <= ' ' || (c >= 0x7f && c < 0xa0) || c == 0xad) continue;   // controls, the soft hyphen
        if (!out.empty()) out += ' ';
        out += utf8((uint32_t)c);
        got++;
    }
    return out;
}

About describe(const std::string& file, int index) {
    About a;
    FT_Face f = face(file, index);
    if (!f) return a;
    a.family = f->family_name ? f->family_name : "";
    a.style = f->style_name ? f->style_name : "";
    a.fullName = sfntName(f, TT_NAME_ID_FULL_NAME);
    a.postscript = FT_Get_Postscript_Name(f) ? FT_Get_Postscript_Name(f) : "";
    a.version = sfntName(f, TT_NAME_ID_VERSION_STRING);
    a.designer = sfntName(f, TT_NAME_ID_DESIGNER);
    a.maker = sfntName(f, TT_NAME_ID_MANUFACTURER);
    a.copyright = sfntName(f, TT_NAME_ID_COPYRIGHT);
    a.license = sfntName(f, TT_NAME_ID_LICENSE);
    if (a.license.empty()) a.license = sfntName(f, TT_NAME_ID_LICENSE_URL);
    a.format = FT_Get_Font_Format(f) ? FT_Get_Font_Format(f) : "";
    if (a.format == "CFF" && FT_IS_SFNT(f)) a.format = "OpenType (CFF)";
    a.glyphs = f->num_glyphs;
    a.color = FT_HAS_COLOR(f);
    FT_MM_Var* mm = nullptr;
    if (FT_HAS_MULTIPLE_MASTERS(f) && FT_Get_MM_Var(f, &mm) == 0 && mm) {
        a.variable = true;
        for (FT_UInt i = 0; i < mm->num_axis; i++) {
            const FT_Var_Axis& ax = mm->axis[i];
            char b[128];
            snprintf(b, sizeof b, "%s %g–%g", ax.name ? ax.name : "?", ax.minimum / 65536.0, ax.maximum / 65536.0);
            a.axes.push_back(b);
        }
        FT_Done_MM_Var(lib(), mm);
    }
    return a;
}

std::vector<FileFace> facesIn(const std::string& file) {
    std::vector<FileFace> out;
    FT_Face f = nullptr;
    if (!lib() || FT_New_Face(lib(), file.c_str(), -1, &f) != 0) return out;   // -1: how many faces
    long n = f->num_faces;
    FT_Done_Face(f);
    for (long i = 0; i < n && i < 64; i++) {
        FT_Face g = nullptr;
        if (FT_New_Face(lib(), file.c_str(), i, &g) != 0) continue;
        out.push_back({g->family_name ? g->family_name : "", g->style_name ? g->style_name : "", (int)i});
        FT_Done_Face(g);
    }
    return out;
}

void forget(const std::string& file) {
    for (auto it = gOpen.begin(); it != gOpen.end();) {
        if (it->key.rfind(file + "#", 0) == 0) {
            FT_Done_Face(it->face);
            it = gOpen.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace fontsapp
