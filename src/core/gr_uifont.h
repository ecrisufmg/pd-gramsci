/**
 * @file gr_uifont.h
 * @brief Antialiased interface text for our raster on Pd Vanilla outside macOS (which uses CoreText)
 *
 * The first system font found is used (GRAMSCI_UI_FONT=<file.ttf> chooses another); without any, the core
 * keeps its 5x7 bitmap font. Glyphs are rendered with stb_truetype and cached; the vertical scale is adjusted
 * so that the x-height falls on whole pixels, which keeps small text sharp.
 */
#ifndef GR_UIFONT_H
#define GR_UIFONT_H

#include "gr_stb.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace gramsci {
namespace uifont {

struct Glyph {
    std::vector<unsigned char> mask;     // coverage, w * h
    int w = 0, h = 0, x0 = 0, y0 = 0;    // position relative to the pen on the baseline
};

class Font {
public:
    // The interface font of this binary; null when no usable file was found. Never destroyed: quitting Pd
    // runs the static destructors while the drawing threads may still be using it
    static Font* get() {
        static Font* const font = load().release();
        return font;
    }

    float width(const std::string& text, float size) const {
        const float s = scaleX(size);
        float pen = 0.0f;
        int previous = 0;
        for (uint32_t code : utf8::codepoints(text)) {
            const int glyph = stbtt_FindGlyphIndex(&info_, static_cast<int>(code));
            pen += advance(previous, glyph, s);
            previous = glyph;
        }
        return pen;
    }

    float capHeight(float size) const { return std::round(cap_ * scaleY(size)); }

    // Calls put(glyph, x, y) with the top-left pixel of every glyph of a line starting at x on `baseline`
    template <typename F>
    void render(const std::string& text, float size, float x, int baseline, F put) {
        const float sx = scaleX(size);
        float pen = x;
        int previous = 0;
        for (uint32_t code : utf8::codepoints(text)) {
            const int glyph = stbtt_FindGlyphIndex(&info_, static_cast<int>(code));
            if (previous) pen += stbtt_GetGlyphKernAdvance(&info_, previous, glyph) * sx;
            const int quarter = static_cast<int>(std::floor(pen * 4.0f + 0.5f));    // quarter-pixel positions
            const int whole = quarter >> 2;
            const auto g = cached(glyph, size, quarter & 3);
            if (g->w > 0) put(*g, whole + g->x0, baseline + g->y0);
            int adv = 0, bearing = 0;
            stbtt_GetGlyphHMetrics(&info_, glyph, &adv, &bearing);
            pen += adv * sx;
            previous = glyph;
        }
    }

private:
    Font() = default;

    static std::unique_ptr<Font> load() {
        std::vector<std::string> files;
        if (const char* chosen = std::getenv("GRAMSCI_UI_FONT")) files.emplace_back(chosen);
#ifdef _WIN32
        const char* windir = std::getenv("WINDIR");
        const std::string fonts = std::string(windir ? windir : "C:\\Windows") + "\\Fonts\\";
        for (const char* f : {"segoeui.ttf", "arial.ttf", "tahoma.ttf"}) files.push_back(fonts + f);
#else
        for (const char* f : {"noto/NotoSans-Regular.ttf", "truetype/noto/NotoSans-Regular.ttf",
                              "google-noto/NotoSans-Regular.ttf", "TTF/DejaVuSans.ttf", "truetype/dejavu/DejaVuSans.ttf",
                              "dejavu/DejaVuSans.ttf", "dejavu-sans-fonts/DejaVuSans.ttf",
                              "liberation/LiberationSans-Regular.ttf", "truetype/liberation/LiberationSans-Regular.ttf",
                              "TTF/LiberationSans-Regular.ttf"})
            files.push_back(std::string("/usr/share/fonts/") + f);
#endif
        for (const std::string& path : files) {
            FILE* fp = std::fopen(path.c_str(), "rb");
            if (!fp) continue;
            std::unique_ptr<Font> font(new Font());
            std::fseek(fp, 0, SEEK_END);
            const long size = std::ftell(fp);
            std::fseek(fp, 0, SEEK_SET);
            bool ok = size > 12 && size < (64L << 20);
            if (ok) {
                font->data_.resize(static_cast<size_t>(size));
                ok = std::fread(font->data_.data(), 1, font->data_.size(), fp) == font->data_.size();
            }
            std::fclose(fp);
            if (!ok) continue;
            const int offset = stbtt_GetFontOffsetForIndex(font->data_.data(), 0);
            if (offset < 0 || !stbtt_InitFont(&font->info_, font->data_.data(), offset)) continue;
            int x0, y0, x1, y1;
            if (!stbtt_GetCodepointBox(&font->info_, 'H', &x0, &y0, &x1, &y1) || y1 <= 0) continue;
            font->cap_ = static_cast<float>(y1);
            font->xheight_ = stbtt_GetCodepointBox(&font->info_, 'x', &x0, &y0, &x1, &y1) && y1 > 0
                                 ? static_cast<float>(y1) : font->cap_ * 0.72f;
            return font;
        }
        return nullptr;
    }

    // the font size is the em size, as in the other text of the library
    float scaleX(float size) const { return stbtt_ScaleForMappingEmToPixels(&info_, size); }
    float scaleY(float size) const {
        const float s = scaleX(size);
        const float pixels = std::round(xheight_ * s);
        return size < 40.0f && pixels >= 1.0f ? pixels / xheight_ : s;
    }

    float advance(int previous, int glyph, float s) const {
        int adv = 0, bearing = 0;
        stbtt_GetGlyphHMetrics(&info_, glyph, &adv, &bearing);
        return (adv + (previous ? stbtt_GetGlyphKernAdvance(&info_, previous, glyph) : 0)) * s;
    }

    // shared by the drawing threads of all objects of the binary
    std::shared_ptr<const Glyph> cached(int glyph, float size, int quarter) {
        const uint64_t key = static_cast<uint64_t>(glyph) << 32 |
                             static_cast<uint64_t>(std::lround(size * 4.0f)) << 2 | static_cast<uint64_t>(quarter);
        std::lock_guard<std::mutex> lk(mutex_);
        const auto it = cache_.find(key);
        if (it != cache_.end()) return it->second;
        auto g = std::make_shared<Glyph>();
        const float sx = scaleX(size), sy = scaleY(size), shift = quarter * 0.25f;
        int x0, y0, x1, y1;
        stbtt_GetGlyphBitmapBoxSubpixel(&info_, glyph, sx, sy, shift, 0.0f, &x0, &y0, &x1, &y1);
        const int w = x1 - x0, h = y1 - y0;
        if (w > 0 && h > 0 && w <= 1024 && h <= 1024) {
            g->w = w; g->h = h; g->x0 = x0; g->y0 = y0;
            g->mask.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
            stbtt_MakeGlyphBitmapSubpixel(&info_, g->mask.data(), w, h, w, sx, sy, shift, 0.0f, glyph);
            for (unsigned char& a : g->mask)          // slightly heavier: thin strokes stay legible
                a = static_cast<unsigned char>(std::lround(255.0 * std::pow(a / 255.0, 0.85)));
        }
        if (cache_.size() >= 6000) cache_.clear();
        cache_.emplace(key, g);
        return g;
    }

    std::vector<unsigned char> data_;
    stbtt_fontinfo info_{};
    float cap_ = 0.0f, xheight_ = 0.0f;
    std::mutex mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<const Glyph>> cache_;
};

}  // namespace uifont
}  // namespace gramsci

#endif
