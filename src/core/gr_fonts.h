/**
 * @file gr_fonts.h
 * @brief Installed fonts (user and system folders) and their glyphs, on macOS, Linux and Windows
 *
 * Font files are read with stb_truetype (TrueType, OpenType/CFF and collections; variable fonts show
 * their default instance; colour and bitmap fonts are left out). Glyphs are drawn as coverage masks
 * on our own raster (Pd Vanilla) or as SVG paths (PlugData 0.9.4 and later). stb_truetype does not
 * check the data: only installed fonts or files chosen by the user should be loaded.
 *
 * Include it in one translation unit per binary.
 */
#ifndef GR_FONTS_H
#define GR_FONTS_H

#include "gramsci.hpp"
#include "gr_stb.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace gramsci {
namespace fonts {

// One face of one file
struct Face {
    std::string family, style, full, postscript, path;
    uint32_t offset = 0;      // position of the face inside the file (collections)
};

// Names are compared without case, spaces, hyphens and underscores
inline std::string key(const std::string& s) {
    std::string k;
    for (char c : s) {
        if (c == ' ' || c == '-' || c == '_') continue;
        k += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    }
    return k;
}

// Font folders, the user's first: their faces win over system faces of the same name
inline std::vector<std::string> folders() {
    std::vector<std::string> out;
    auto env = [](const char* name) {
        const char* v = std::getenv(name);
        return std::string(v ? v : "");
    };
    auto add = [&out](const std::string& base, const char* sub) {
        if (!base.empty()) out.push_back(base + sub);
    };
#if defined(_WIN32)
    add(env("LOCALAPPDATA"), "\\Microsoft\\Windows\\Fonts");
    add(env("WINDIR"), "\\Fonts");
#elif defined(__APPLE__)
    add(env("HOME"), "/Library/Fonts");
    out.push_back("/Library/Fonts");
    out.push_back("/System/Library/Fonts");
#else
    const std::string data = env("XDG_DATA_HOME");
    if (!data.empty()) add(data, "/fonts");
    else add(env("HOME"), "/.local/share/fonts");
    add(env("HOME"), "/.fonts");
    out.push_back("/usr/local/share/fonts");
    out.push_back("/usr/share/fonts");
#endif
    return out;
}

namespace detail {

inline uint16_t u16(const unsigned char* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
inline uint32_t u32(const unsigned char* p) { return static_cast<uint32_t>(u16(p)) << 16 | u16(p + 2); }

inline void appendUtf8(std::string& s, uint32_t c) {
    if (c < 0x80) s += static_cast<char>(c);
    else if (c < 0x800) { s += static_cast<char>(0xC0 | c >> 6); s += static_cast<char>(0x80 | (c & 63)); }
    else if (c < 0x10000) {
        s += static_cast<char>(0xE0 | c >> 12);
        s += static_cast<char>(0x80 | (c >> 6 & 63));
        s += static_cast<char>(0x80 | (c & 63));
    } else {
        s += static_cast<char>(0xF0 | c >> 18);
        s += static_cast<char>(0x80 | (c >> 12 & 63));
        s += static_cast<char>(0x80 | (c >> 6 & 63));
        s += static_cast<char>(0x80 | (c & 63));
    }
}

inline bool readAt(FILE* f, uint32_t at, std::vector<unsigned char>& out, size_t n) {
    out.resize(n);
    return std::fseek(f, static_cast<long>(at), SEEK_SET) == 0 && std::fread(out.data(), 1, n, f) == n;
}

// Names of the face that starts at `offset`; false when it has no outlines we can draw
inline bool readFace(FILE* f, uint32_t offset, Face& face) {
    std::vector<unsigned char> head, dir, names;
    if (!readAt(f, offset, head, 12)) return false;
    const int tables = u16(&head[4]);
    if (tables < 1 || tables > 200 || !readAt(f, offset + 12, dir, static_cast<size_t>(tables) * 16)) return false;
    uint32_t at = 0, len = 0;
    bool outlines = false, bitmaps = false;
    for (int i = 0; i < tables; ++i) {
        const unsigned char* e = &dir[static_cast<size_t>(i) * 16];
        const std::string tag(reinterpret_cast<const char*>(e), 4);
        if (tag == "name") { at = u32(e + 8); len = u32(e + 12); }
        else if (tag == "glyf" || tag == "CFF ") outlines = true;
        else if (tag == "sbix" || tag == "CBDT") bitmaps = true;
    }
    if (!outlines || bitmaps || len < 6 || len > (1u << 20) || !readAt(f, at, names, len)) return false;

    const int count = u16(&names[2]);
    const size_t strings = u16(&names[4]);
    std::map<int, std::pair<int, std::string>> found;   // name id -> (preference, text)
    for (int i = 0; i < count; ++i) {
        const size_t r = 6 + static_cast<size_t>(i) * 12;
        if (r + 12 > names.size()) break;
        const int platform = u16(&names[r]), language = u16(&names[r + 4]), id = u16(&names[r + 6]);
        if (id != 1 && id != 2 && id != 4 && id != 6 && id != 16 && id != 17) continue;
        const size_t n = u16(&names[r + 8]), o = strings + u16(&names[r + 10]);
        if (o + n > names.size()) continue;
        std::string text;
        int preference = 0;
        if (platform == 3 || platform == 0) {                 // UTF-16BE
            for (size_t k = 0; k + 1 < n; k += 2) {
                uint32_t c = u16(&names[o + k]);
                if (c >= 0xD800 && c < 0xDC00 && k + 3 < n) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (u16(&names[o + k + 2]) - 0xDC00);
                    k += 2;
                }
                appendUtf8(text, c);
            }
            preference = platform == 3 && language == 0x409 ? 3 : 2;
        } else if (platform == 1 && language == 0) {          // Mac Roman: only its ASCII part
            for (size_t k = 0; k < n; ++k) if (names[o + k] < 128) text += static_cast<char>(names[o + k]);
            preference = 1;
        } else {
            continue;
        }
        auto it = found.find(id);
        if (!text.empty() && (it == found.end() || it->second.first < preference)) found[id] = {preference, text};
    }
    auto name = [&found](int id) { auto it = found.find(id); return it == found.end() ? std::string() : it->second.second; };
    face.family = name(16).empty() ? name(1) : name(16);
    face.style = name(17).empty() ? name(2) : name(17);
    face.full = name(4);
    face.postscript = name(6);
    face.offset = offset;
    if (face.style.empty()) face.style = "Regular";
    return !face.family.empty() && face.family[0] != '.';    // names with a dot are private to the system
}

}  // namespace detail

// Every face of one file
inline std::vector<Face> facesInFile(const std::string& path) {
    std::vector<Face> out;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;
    std::vector<unsigned char> head, offsets;
    std::vector<uint32_t> starts;
    if (detail::readAt(f, 0, head, 12)) {
        if (std::string(reinterpret_cast<const char*>(head.data()), 4) == "ttcf") {
            const uint32_t n = std::min<uint32_t>(detail::u32(&head[8]), 256);
            if (n && detail::readAt(f, 12, offsets, n * 4))
                for (uint32_t i = 0; i < n; ++i) starts.push_back(detail::u32(&offsets[i * 4]));
        } else {
            starts.push_back(0);
        }
    }
    for (uint32_t start : starts) {
        Face face;
        face.path = path;
        if (detail::readFace(f, start, face)) out.push_back(face);
    }
    std::fclose(f);
    return out;
}

// All installed faces; scanned on first use (rescan = true looks again)
inline std::vector<Face> catalog(bool rescan = false) {
    static std::mutex m;
    static std::vector<Face> faces;
    static bool scanned = false;
    std::lock_guard<std::mutex> lk(m);
    if (scanned && !rescan) return faces;
    faces.clear();
    namespace fs = std::filesystem;
    for (const std::string& root : folders()) {
        std::error_code ec;
        fs::recursive_directory_iterator it(fs::u8path(root), fs::directory_options::skip_permission_denied, ec), end;
        std::vector<std::string> files;
        for (; !ec && it != end; it.increment(ec)) {
            std::string ext = key(it->path().extension().string());
            if (ext == ".ttf" || ext == ".otf" || ext == ".ttc" || ext == ".otc") files.push_back(it->path().string());
        }
        std::sort(files.begin(), files.end());
        for (const std::string& file : files)
            for (Face& face : facesInFile(file)) faces.push_back(std::move(face));
    }
    scanned = true;
    return faces;
}

// Family names, sorted, without repetitions
inline std::vector<std::string> families() {
    std::map<std::string, std::string> byKey;
    for (const Face& f : catalog()) byKey.emplace(key(f.family), f.family);
    std::vector<std::string> out;
    for (const auto& p : byKey) out.push_back(p.second);
    return out;
}

// How well a face's style answers the wanted one (empty: the regular face)
inline int styleScore(const std::string& have, const std::string& wanted) {
    static const std::vector<std::vector<std::string>> same = {
        {"regular", "roman", "book", "normal", "plain"},
        {"italic", "oblique", "regularitalic"},
        {"bold"},
        {"bolditalic", "boldoblique"},
        {"semibold", "demibold"},
        {"black", "heavy"},
        {"light"},
        {"medium"},
    };
    const std::string h = key(have), w = wanted.empty() ? "regular" : key(wanted);
    if (h == w) return 100;
    for (const auto& group : same) {
        const auto wi = std::find(group.begin(), group.end(), w), hi = std::find(group.begin(), group.end(), h);
        if (wi != group.end() && hi != group.end()) return 90 - static_cast<int>(hi - group.begin());
    }
    const auto& regular = same[0];
    const auto r = std::find(regular.begin(), regular.end(), h);
    if (r != regular.end()) return 50 - static_cast<int>(r - regular.begin());
    return 0;
}

// The installed face called `name`: a family (the style picks the face), "Family Style", a full name
// or a PostScript name
inline bool find(const std::string& name, const std::string& style, Face& out, bool rescan = false) {
    const std::string wanted = key(name);
    if (wanted.empty()) return false;
    const std::vector<Face> all = catalog(rescan);
    int best = -1;
    for (const Face& f : all) {
        if (key(f.family) != wanted) continue;
        const int score = styleScore(f.style, style);
        if (score > best) { best = score; out = f; }
    }
    if (best >= 0) return true;
    for (const Face& f : all) {
        if (key(f.full) == wanted || key(f.postscript) == wanted || key(f.family + f.style) == wanted) {
            out = f;
            return true;
        }
    }
    return false;
}

// A loaded face
class Font {
public:
    // Shared between the objects that use the same face; null when the file cannot be used
    static std::shared_ptr<Font> load(const Face& face) {
        static std::mutex m;
        static std::map<std::pair<std::string, uint32_t>, std::weak_ptr<Font>> cache;
        std::lock_guard<std::mutex> lk(m);
        const auto id = std::make_pair(face.path, face.offset);
        if (auto cached = cache[id].lock()) return cached;
        std::shared_ptr<Font> font(new Font());
        FILE* f = std::fopen(face.path.c_str(), "rb");
        if (!f) return nullptr;
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        const bool read = size > 12 && size < (256L << 20) &&
                          detail::readAt(f, 0, font->data_, static_cast<size_t>(size));
        std::fclose(f);
        if (!read || face.offset >= font->data_.size() ||
            !stbtt_InitFont(&font->info_, font->data_.data(), static_cast<int>(face.offset)))
            return nullptr;
        font->face_ = face;
        int x0, y0, x1, y1;
        if (stbtt_GetCodepointBox(&font->info_, 'H', &x0, &y0, &x1, &y1) && y1 > 0) {
            font->cap_ = static_cast<float>(y1);
        } else {
            int ascent = 0, descent = 0, gap = 0;
            stbtt_GetFontVMetrics(&font->info_, &ascent, &descent, &gap);
            font->cap_ = ascent * 0.7f;
        }
        cache[id] = font;
        return font;
    }

    const Face& face() const { return face_; }

    // The font size is the em size, as in the other text of the library
    float scale(float size) const { return stbtt_ScaleForMappingEmToPixels(&info_, size); }
    float capHeight(float size) const { return cap_ * scale(size); }

    float width(const std::string& text, float size) const {
        float end = 0.0f;
        layout(text, size, [](int, float) {}, &end);
        return end;
    }

    // Draws UTF-8 text from x, on the given baseline, in the current colour of `color`
    void draw(Graphics& g, const std::string& text, float x, float baseline, float size, const Color& color) const {
        if (g.isRaster()) drawRaster(g, text, x, baseline, size);
        else drawSvg(g, text, x, baseline, size, color);
    }

private:
    Font() = default;

    // Calls f(glyph, pen position) for each character
    template <typename F>
    void layout(const std::string& text, float size, F f, float* end = nullptr) const {
        const float s = scale(size);
        float pen = 0.0f;
        int previous = 0;
        for (uint32_t code : utf8::codepoints(text)) {
            const int glyph = stbtt_FindGlyphIndex(&info_, static_cast<int>(code));
            if (previous) pen += stbtt_GetGlyphKernAdvance(&info_, previous, glyph) * s;
            int advance = 0, bearing = 0;
            stbtt_GetGlyphHMetrics(&info_, glyph, &advance, &bearing);
            f(glyph, pen);
            pen += advance * s;
            previous = glyph;
        }
        if (end) *end = pen;
    }

    void drawRaster(Graphics& g, const std::string& text, float x, float baseline, float size) const {
        const float device = size * g.deviceScale(), s = scale(device);
        const float ox = g.deviceX(x), oy = std::round(g.deviceY(baseline));
        std::vector<unsigned char> mask;
        layout(text, device, [&](int glyph, float pen) {
            const float px = ox + pen, whole = std::floor(px), part = px - whole;
            int x0, y0, x1, y1;
            stbtt_GetGlyphBitmapBoxSubpixel(&info_, glyph, s, s, part, 0.0f, &x0, &y0, &x1, &y1);
            const int w = x1 - x0, h = y1 - y0;
            if (w <= 0 || h <= 0 || w > 2048 || h > 2048) return;
            mask.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
            stbtt_MakeGlyphBitmapSubpixel(&info_, mask.data(), w, h, w, s, s, part, 0.0f, glyph);
            g.blendMask(mask.data(), w, h, static_cast<int>(whole) + x0, static_cast<int>(oy) + y0);
        });
    }

    // One SVG per glyph: PlugData keeps each distinct string, and glyphs repeat
    void drawSvg(Graphics& g, const std::string& text, float x, float baseline, float size, const Color& color) const {
        const float s = scale(size);
        layout(text, size, [&](int glyph, float pen) {
            int bx0, by0, bx1, by1;
            if (!stbtt_GetGlyphBox(&info_, glyph, &bx0, &by0, &bx1, &by1) || bx1 <= bx0 || by1 <= by0) return;
            const int left = static_cast<int>(std::floor(bx0 * s)) - 1, top = static_cast<int>(std::ceil(by1 * s)) + 1;
            const int w = static_cast<int>(std::ceil(bx1 * s)) + 1 - left;
            const int h = top - static_cast<int>(std::floor(by0 * s)) + 1;
            stbtt_vertex* v = nullptr;
            const int n = stbtt_GetGlyphShape(&info_, glyph, &v);
            if (n <= 0) return;
            std::string d;
            char b[160];
            auto X = [&](int u) { return u * s - left; };
            auto Y = [&](int u) { return top - u * s; };
            for (int i = 0; i < n; ++i) {
                const stbtt_vertex& p = v[i];
                if (p.type == STBTT_vmove) std::snprintf(b, sizeof b, "%sM%.2f %.2f", i ? "Z" : "", X(p.x), Y(p.y));
                else if (p.type == STBTT_vline) std::snprintf(b, sizeof b, "L%.2f %.2f", X(p.x), Y(p.y));
                else if (p.type == STBTT_vcurve)
                    std::snprintf(b, sizeof b, "Q%.2f %.2f %.2f %.2f", X(p.cx), Y(p.cy), X(p.x), Y(p.y));
                else
                    std::snprintf(b, sizeof b, "C%.2f %.2f %.2f %.2f %.2f %.2f", X(p.cx), Y(p.cy), X(p.cx1), Y(p.cy1),
                                  X(p.x), Y(p.y));
                d += b;
            }
            stbtt_FreeShape(&info_, v);
            d += "Z";
            char open[200];
            std::snprintf(open, sizeof open,
                          "<svg width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\"><path fill=\"#%02x%02x%02x\" "
                          "fill-opacity=\"%.3f\" d=\"",
                          w, h, w, h, color.r, color.g, color.b, color.a / 255.0f);
            g.drawSvg(open + d + "\"/></svg>", x + pen + left, baseline - top);
        });
    }

    std::vector<unsigned char> data_;
    stbtt_fontinfo info_{};
    Face face_;
    float cap_ = 0.0f;
};

}  // namespace fonts
}  // namespace gramsci

#endif
